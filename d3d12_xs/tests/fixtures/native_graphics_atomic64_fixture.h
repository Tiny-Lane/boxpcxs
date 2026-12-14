#pragma once

#include "native_graphics_fixture.h"

namespace pc_compat::test_fixtures {

// A paired 64-bit image maximum inside a CMPX-selected pixel arm. The
// predicated form has no EXECZ edge; the ExecZ form skips the atomic
// through its join. Both derive EXEC from Covered, so only covered
// lanes selected by the compare may update the UAV. QuadSelected first
// expands to whole quads and must remain rejected.
enum class Atomic64Case { Predicated, ExecZ, QuadSelected, SurvivorIntersection, QuadIntersection,
                          LivePartition, EscapedPartition, RevivedHelpers, SharedVote, StaleVote };

// The VS and the PS export patch, descriptor prefix, atomic encoding
// and GLC result encoding are reused from the straight-line
// ImageMax64-shaped program. Only the compare, the optional EXECZ
// edge and the quad expansion differ.
inline std::vector<uint8_t> NativeGraphicsAtomic64Shader(bool vertex, Atomic64Case mode)
{
    constexpr UINT record = 112, code = 4096;
    constexpr auto mov = [](UINT dest, UINT src) { return 0x7e000200u | (dest << 17) | src; };
    constexpr auto fma = [](UINT v, UINT scale, UINT offset) {
        return (256u + v) | (scale << 9) | (offset << 18);
    };
    const std::vector<UINT> vs{
        0x34020081, 0x36020282, 0x36000082,
        0x7e020d01, 0x7e000d00,
        0xd54b0008, fma(1, 244, 243), 0xd54b0009, fma(0, 245, 242),
        mov(10, 128), mov(11, 242), 0xf80008cf, 0x0b0a0908, 0xbf810000
    };
    std::vector<UINT> ps{
        // Position-derived gradient in v4/v5, as in the position-only
        // program. The atomic result later overwrites only v6/v7.
        0x0e0800ff, 0x3e000000, 0x0e0a02ff, 0x3e000000,
        0x060808ff, 0xbe800000, 0xd5078004, 0x208f4,
        // Table descriptor prefix for the R32G32_UINT UAV at u3.
        0xbe890380, 0xf40c0004, 0xfa000000, 0xbf8cc07f,
        mov(8, 129), mov(9, 130), mov(10, 128), mov(11, 128),
        mov(12, 243) // v12 = -1.0f, the compare operand
    };
    const bool partition = mode == Atomic64Case::LivePartition || mode == Atomic64Case::EscapedPartition;
    const bool shared = mode == Atomic64Case::SharedVote || mode == Atomic64Case::StaleVote;
    const bool intersect = partition || shared || mode == Atomic64Case::RevivedHelpers ||
                           mode == Atomic64Case::SurvivorIntersection || mode == Atomic64Case::QuadIntersection;
    size_t emptyBranch = 0;
    if (intersect) {
        // Save Covered before WQM. The false 0 < -1 kill leaves all
        // covered pixels alive. WQM(s12) includes their helper lanes.
        ps.insert(ps.begin(), {0xbe8c047e, 0xbefe0a7e});
        ps.insert(ps.end(), {0xbe90047e, 0x7c221880, 0x8a8c7e0c, 0xbf840000,
                            0xbe920a0c, 0x87fe1210});
        emptyBranch = ps.size() - 3;
        if (partition) {
            // The uniform scalar path splits live quads around red=.25.
            // Both EXEC partitions must restore the low half of the UAV
            // input. Jumping into the local EXEC restore is invalid.
            // s22 already holds a dead copy when the arm reuses it.
            ps.insert(ps.end(), {0xbe96047e, 0xbf068080,
                                 mode == Atomic64Case::LivePartition ? 0xbf84000au : 0xbf840009u,
                                 mov(8, 128), 0xbe96047e, 0x7c2208ff, 0x3e800000, 0xbf880001, mov(8, 129),
                                 0x8afe7e16, 0xbf880001, mov(8, 129), 0xbefe0416});
        }
    }
    if (mode == Atomic64Case::QuadSelected) ps.push_back(0xbefe0a7e); // S_WQM_EXEC
    ps.push_back(0xbe90047e); // save EXEC in s16:s17
    // V_CMPX_GT_F32 EXEC, imm0, v12. Imm0 (0.0f) is greater than -1.0f
    // on every covered lane, so the selected arm is the whole covered
    // wave; the readback still proves exactly one selected lane
    // receives the original GLC pair through the selected path.
    ps.push_back(0x7c281880);
    if (intersect) {
        // Both EXECZ edges share the same restore. Only s12 removes
        // helpers. The otherwise identical saved quad s16 must fail.
        if (shared) {
            // The scalar vote, outer EXECZ and inner EXECZ share the
            // restore. s20 is local to the inner edge and unavailable
            // on either bypass. The true vote executes the atomic.
            ps.insert(ps.end(), {0xbf880007, 0x7d841081, 0x87ea6a7e, 0xbf860004});
        } else ps.push_back(0xbf880004);
        ps.insert(ps.end(), {mode != Atomic64Case::QuadIntersection ?
                            0xbe94240cu : 0xbe942410u, 0xbf880002});
    }
    if (mode == Atomic64Case::ExecZ) ps.push_back(0xbf880002); // skip atomic and its argument
    ps.insert(ps.end(), {
        0xf05c3308, 0x0000080a, // IMAGE_ATOMIC_MAX_X2, GLC, data v8/v9, coords v10/v11
        mode == Atomic64Case::StaleVote ? 0xbefe0414u : 0xbefe0410u,
        0xbf8c3f70, 0x7e0c0d08, 0x7e0e0d09,
        0x0e0c0cff, 0x3c800000, 0x0e0e0eff, 0x3e000000,
        0xffffffff, 0xffffffff, 0xbf810000
    });

    // Reusing the survivor slot is valid only after EXEC has been
    // narrowed to coverage. Saving first would bring back helpers.
    if (mode == Atomic64Case::RevivedHelpers) ps.insert(ps.end()-10, {0xbe8c047e, 0x87fe0c7e});
    else if (intersect) ps.insert(ps.end()-10, {0x87fe0c7e, 0xbe8c047e});
    const auto exportWord = static_cast<UINT>(ps.size()) - 3;
    if (intersect) {
        ps[emptyBranch] |= static_cast<UINT>(ps.size() - emptyBranch - 1);
        ps.insert(ps.end(), {0x87fe0c7e, 0xbefe040c, 0xf8001890, 0u, 0xbf810000});
    }
    const auto& words = vertex ? vs : ps;
    std::vector<UINT> raw((16 + code) / 4 + words.size() + (vertex ? 0u : 10u));
    raw[0] = 0x4d535346; raw[1] = 0x101; raw[2] = static_cast<UINT>(raw.size() * 4 - 16);
    auto* p = raw.data() + 4;
    p[0] = 6;
    std::fill(p + 2, p + 26, 0xdeadbeefu);
    const UINT slot = vertex ? 10 : 12;
    p[slot] = record; p[slot + 1] = 0;
    auto* r = p + record / 4;
    r[0] = code; r[2] = static_cast<UINT>(words.size() * 4); r[20] = 12;
    auto* io = r + 21;
    if (!vertex) {
        r[5] |= 10u << 16; // s0:s9 are the reserved user words
        io[0x134 / 4] = 0x300;
        io[0x13c / 4] = 15;
        io[0x148 / 4] = 2;
        auto* patches = io + 0x14c / 4;
        for (UINT i = 1; i < 8; ++i) patches[i * 101] = UINT_MAX;
        patches[0] = exportWord;
        patches[91] = 0xf800180f;
        patches[92] = 0x07060504;
    }
    std::memcpy(p + code / 4, words.data(), words.size() * 4);
    if (vertex) return PackNativeShader(raw, 1);

    // Same u3 binding and PSV atomic64 flag as the straight-line case,
    // plus the SFI0 integer and typed-atomic capability bits.
    r[10] = code + r[2]; r[12] = r[10] + 20; r[14] = r[15] = 1;
    const UINT binding[]{3, 0, 1, 3, 8, 0x303, 0, 3, 4, 0x808};
    std::memcpy(p + r[10] / 4, binding, sizeof(binding));
    const UINT psv[]{0x30565350, 88, 52, 0, 0, 0, 0, 0, UINT32_MAX, 0, 0, 0, 0, 0, 0, 0,
                     1, 24, 6, 1, 3, 3, 2u, 1u};
    return AttachNativeFeatures(PackNativeShader(raw, 0), psv, 0x00408000u);
}

// Create the PSO through the guest stream ABI for each case. Helper-free
// selections must link and produce the ImageMax64 readback
// (counter pair (1, 2) and exactly one winning GLC pair in the color
// output). Quad-derived selections without a coverage intersection must fail.
inline bool CheckNativeGraphicsAtomic64(void* device, auto create, ID3D12RootSignature* root,
                                        std::array<unsigned char, 0x2b0> bytes,
                                        auto createRoot, auto serialize)
{
    using Microsoft::WRL::ComPtr;
    ComPtr<ID3D12Device> adapter;
    if (!root || FAILED(root->GetDevice(IID_PPV_ARGS(&adapter)))) return false;
    D3D12_FEATURE_DATA_D3D12_OPTIONS9 typed{};
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 integer{};
    D3D12_FEATURE_DATA_SHADER_MODEL model{D3D_SHADER_MODEL_6_6};
    const bool atomic64 = SUCCEEDED(adapter->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS9, &typed, sizeof(typed))) &&
        typed.AtomicInt64OnTypedResourceSupported &&
        SUCCEEDED(adapter->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &integer, sizeof(integer))) &&
        integer.Int64ShaderOps &&
        SUCCEEDED(adapter->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model, sizeof(model))) &&
        model.HighestShaderModel >= D3D_SHADER_MODEL_6_6;

    const D3D12_DESCRIPTOR_RANGE uav{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 3, 1, 0};
    D3D12_ROOT_PARAMETER table{};
    table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    table.DescriptorTable = {1, &uav};
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{};
    desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    desc.Desc_1_0 = {1, &table, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3D12RootSignature> counterRoot;
    ComPtr<ID3DBlob> blob;
    ID3D12RootSignature* selectedRoot = nullptr;
    if (FAILED(serialize(&desc, blob.GetAddressOf(), nullptr)) ||
        FAILED(createRoot(device, 0, blob->GetBufferPointer(), blob->GetBufferSize(),
                          IID_PPV_ARGS(&counterRoot)))) return false;
    selectedRoot = counterRoot.Get();

    for (auto mode : {Atomic64Case::Predicated, Atomic64Case::ExecZ, Atomic64Case::QuadSelected,
                      Atomic64Case::SurvivorIntersection, Atomic64Case::QuadIntersection,
                      Atomic64Case::LivePartition, Atomic64Case::EscapedPartition, Atomic64Case::RevivedHelpers,
                      Atomic64Case::SharedVote, Atomic64Case::StaleVote}) {
        auto caseBytes = bytes;
        const auto vs = NativeGraphicsAtomic64Shader(true, mode);
        const auto ps = NativeGraphicsAtomic64Shader(false, mode);
        if (vs.empty() || ps.empty()) return false;
        std::memcpy(caseBytes.data() + 8, &selectedRoot, sizeof(selectedRoot));
        const D3D12_SHADER_BYTECODE vertex{vs.data(), vs.size()};
        const D3D12_SHADER_BYTECODE pixel{ps.data(), ps.size()};
        std::memcpy(caseBytes.data() + 0x18, &vertex, sizeof(vertex));
        std::memcpy(caseBytes.data() + 0x30, &pixel, sizeof(pixel));
        const D3D12_PIPELINE_STATE_STREAM_DESC stream{caseBytes.size(), caseBytes.data()};
        ComPtr<ID3D12PipelineState> pipeline;
        const HRESULT hr = create(device, &stream, IID_PPV_ARGS(&pipeline));
        const bool valid = mode != Atomic64Case::QuadSelected && mode != Atomic64Case::QuadIntersection &&
                           mode != Atomic64Case::EscapedPartition && mode != Atomic64Case::RevivedHelpers &&
                           mode != Atomic64Case::StaleVote && atomic64;
        if (valid ? (FAILED(hr) || !pipeline ||
                     !CheckNativeColor(pipeline.Get(), counterRoot.Get(), 0,
                                       NativeLinkCase::ImageMax64, device)) :
                    (hr != DXGI_ERROR_UNSUPPORTED || pipeline)) {
            std::fprintf(stderr, "FAIL: selected atomic64 case %u hr=0x%08lX\n", UINT(mode), hr);
            return false;
        }
    }
    std::puts("PASS: predicated, EXECZ and survivor-intersected PS 64-bit image maximum, quad rejection");
    return true;
}

} // namespace pc_compat::test_fixtures
