#pragma once

#include "translated_graphics_bridge.h"
#include "../scarlett_descriptor_bridge.h"
#include "../scarlett_present_capture.h"
#include "../scarlett_sha256.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <vector>

namespace pc_compat::translated_gfx::terrain_mesh_gpu_capture {

using Microsoft::WRL::ComPtr;

inline constexpr UINT64 kShader = 0x1971e58dde7de4f1ull;
inline constexpr UINT64 kVariant = 0x7436903e9f9ea283ull;
inline constexpr UINT64 kPackFingerprint = 0x82cf555750a57b7bull;
inline constexpr UINT kRecordBytes = 64u;
inline constexpr UINT kRecordCount = 8u * 128u;
inline constexpr UINT64 kBufferBytes = UINT64{kRecordCount} * kRecordBytes;
inline constexpr UINT kMagic = 1413829202u;

// These data are attached to native objects and never enter the PSO library.
inline constexpr GUID kSiblingGuid{0xbc63bb15, 0xb796, 0x43e9, {0xa6, 0x8b, 0x02, 0x04, 0xb5, 0x3b, 0x60, 0xa8}};
inline constexpr GUID kPsoIdentityGuid{0x8b9514fe, 0x9412, 0x4c75, {0xab, 0xef, 0xd9, 0x21, 0x83, 0x3a, 0xf0, 0x31}};
inline constexpr GUID kReadbackGuid{0xd1419a4b, 0xb8b8, 0x4482, {0xb1, 0xc3, 0x6d, 0xd1, 0x65, 0xf0, 0xf7, 0xe2}};

struct Settings {
    std::array<wchar_t, 512u> directory{};
    UINT operation = UINT_MAX;
    UINT perShader = 64u;
    D3D12_RECT roi{980, 500, 1120, 650};
    bool valid = false;
};

inline const Settings& Configuration() noexcept
{
    static const auto settings = []() noexcept {
        Settings out{};
        wchar_t op[12u]{};
        const DWORD pathLength = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_INDIRECT_MESH_PROBE_GPU_DIR",
            out.directory.data(), static_cast<DWORD>(out.directory.size()));
        if (!pathLength || pathLength >= out.directory.size()) return out;
        const DWORD opLength = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_INDIRECT_MESH_PROBE_GPU_OP",
            op, static_cast<DWORD>(std::size(op)));
        if (opLength) {
            if (opLength >= std::size(op) || std::wcsspn(op, L"0123456789") != opLength) return out;
            const auto n = std::wcstoull(op, nullptr, 10);
            if (n >= UINT_MAX) return out;
            out.operation = static_cast<UINT>(n);
        }
        wchar_t perShader[5u]{};
        const DWORD perShaderLength = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_INDIRECT_MESH_PROBE_GPU_PER_SHADER",
            perShader, static_cast<DWORD>(std::size(perShader)));
        if (perShaderLength) {
            if (perShaderLength >= std::size(perShader) ||
                std::wcsspn(perShader, L"0123456789") != perShaderLength) return out;
            const auto n = std::wcstoul(perShader, nullptr, 10);
            if (!n || n > 128u) return out;
            out.perShader = n;
        }
        wchar_t roi[96u]{}, extra[2u]{};
        const DWORD roiLength = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_INDIRECT_MESH_PROBE_GPU_ROI",
            roi, static_cast<DWORD>(std::size(roi)));
        if (roiLength && (roiLength >= std::size(roi) ||
            swscanf_s(roi, L"%ld,%ld,%ld,%ld%lc", &out.roi.left, &out.roi.top, &out.roi.right,
                &out.roi.bottom, extra, static_cast<unsigned>(std::size(extra))) != 4 ||
            out.roi.left >= out.roi.right || out.roi.top >= out.roi.bottom)) return out;
        out.valid = true;
        return out;
    }();
    return settings;
}

inline bool Enabled() noexcept
{
    return Configuration().valid && ScarlettGbufferCapture::IsEnabled();
}

inline bool SnapshotEnabled() noexcept
{
    static const bool enabled = []() noexcept {
        wchar_t value[2u]{};
        return GetEnvironmentVariableW(L"PC_COMPAT_D3D12_INDIRECT_MESH_PROBE_RASTER", value, 2u) == 1u &&
            value[0] == L'1' && ScarlettGbufferCapture::IsEnabled();
    }();
    return enabled;
}

inline UINT64 ShaderPrefix(const uint8_t* sha) noexcept
{
    UINT64 prefix = 0;
    if (sha) std::memcpy(&prefix, sha, sizeof(prefix));
    return prefix;
}

inline bool MatchesShader(UINT64 shader) noexcept { return shader == kShader || shader == kVariant; }

inline bool MatchesOperation(UINT op) noexcept
{
    return Configuration().operation == UINT_MAX || Configuration().operation == op;
}

inline const char* SelectRaster(const TranslatedDrawContext& ctx, UINT64 shader,
                                ScarlettCaptureFrame frame, UINT64 generation) noexcept
{
    const auto* cache = ctx.stateCache;
    if (!cache || cache->cmdList != ctx.cmdList || cache->recordingGeneration != generation ||
        !cache->viewportValid || !cache->scissorValid || !cache->boundViewportCount ||
        !cache->boundScissorCount) return "raster-unavailable";
    const auto& vp = cache->boundViewports[0];
    const auto& sc = cache->boundScissors[0];
    const auto& roi = Configuration().roi;
    if (!std::isfinite(vp.TopLeftX) || !std::isfinite(vp.TopLeftY) ||
        !std::isfinite(vp.Width) || !std::isfinite(vp.Height) || vp.Width <= 0.f || vp.Height <= 0.f) {
        return "raster-unavailable";
    }
    // The two validated Mesh programs use viewport/scissor slot zero.
    const auto left = (std::max)({static_cast<double>(sc.left), static_cast<double>(roi.left),
        static_cast<double>(vp.TopLeftX)});
    const auto top = (std::max)({static_cast<double>(sc.top), static_cast<double>(roi.top),
        static_cast<double>(vp.TopLeftY)});
    const auto right = (std::min)({static_cast<double>(sc.right), static_cast<double>(roi.right),
        static_cast<double>(vp.TopLeftX) + vp.Width});
    const auto bottom = (std::min)({static_cast<double>(sc.bottom), static_cast<double>(roi.bottom),
        static_cast<double>(vp.TopLeftY) + vp.Height});
    if (!(left < right && top < bottom)) return "outside-roi";

    // Draw recording is concurrent. Each scene and variant has its own cap.
    static std::array<std::array<std::atomic<UINT>, 2u>, capture_frames::kMaxTargets> sceneSamples{};
    const UINT sceneIndex = capture_frames::Index(frame.scene);
    if (sceneIndex >= sceneSamples.size()) return "scene-unavailable";
    auto& counter = sceneSamples[sceneIndex][shader == kVariant ? 1u : 0u];
    UINT count = counter.load(std::memory_order_relaxed);
    do {
        if (count >= Configuration().perShader) return "quota";
    } while (!counter.compare_exchange_weak(count, count + 1u, std::memory_order_relaxed));
    return nullptr;
}

inline void NoteSelection(ScarlettCaptureFrame frame, ID3D12GraphicsCommandList* list, UINT64 generation,
                          UINT operation, UINT64 shader, const char* status) noexcept
{
    const auto& roi = Configuration().roi;
    present_capture_detail::WriteCaptureEvent(ScarlettGbufferCapture::OutputDir(), frame.scene,
        "mesh-gpu-select list=%p recording=%llu op=%u ms=%016llx present=%llu status=%s "
        "roi=%ld,%ld,%ld,%ld per-shader-limit=%u",
        static_cast<void*>(list), generation, operation, shader, frame.present, status,
        roi.left, roi.top, roi.right, roi.bottom, Configuration().perShader);
}

inline bool HasHash(const D3D12_SHADER_BYTECODE& bytes, const char* expected) noexcept
{
    if (!bytes.pShaderBytecode || !bytes.BytecodeLength) return false;
    const auto hash = ComputeSha256Array(bytes.pShaderBytecode, bytes.BytecodeLength);
    constexpr char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < hash.size(); ++i) {
        if (digits[hash[i] >> 4] != expected[2u * i] || digits[hash[i] & 15u] != expected[2u * i + 1u]) {
            return false;
        }
    }
    return true;
}

inline std::vector<uint8_t> ReadDiagnosticBlob(const wchar_t* fileName, size_t size, const char* hash) noexcept
try
{
    const auto file = std::filesystem::path(Configuration().directory.data()) / fileName;
    std::ifstream input(file, std::ios::binary | std::ios::ate);
    if (!input || input.tellg() != static_cast<std::streamoff>(size)) return {};
    std::vector<uint8_t> bytes(size);
    input.seekg(0);
    if (!input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size)) ||
        !HasHash({bytes.data(), bytes.size()}, hash)) return {};
    return bytes;
}
catch (...) { return {}; }

inline D3D12_SHADER_BYTECODE DiagnosticBytecode(UINT64 shader, const D3D12_SHADER_BYTECODE& original) noexcept
{
    // Source IDs identify Xbox input. Verify the exact translated program too,
    // since a new translator can emit different code for the same source ID.
    if (shader == kShader && HasHash(original, "efe3bfa1981672db9f075e58a249f027ea66d77bf19c87078b19d678c4a84b50")) {
        static const auto blob = ReadDiagnosticBlob(L"1971e58dde7de4f1-terrain-gpu-diagnostic.dxil", 48999u,
            "8c91c88efdd663fc097380d170beab9252e0f309e9d22a142a7f79d9a1347548");
        return {blob.data(), blob.size()};
    }
    if (shader == kVariant && HasHash(original, "72a6b4bd8f5d1b64ae26657a873f8cdbb55aa770745b13ad9c4e8de11899854d")) {
        static const auto blob = ReadDiagnosticBlob(L"7436903e9f9ea283-terrain-gpu-diagnostic.dxil", 68611u,
            "26b3384e8d4e2591ca2200fc7d7e670e62df2c0159e22fa71baf2660ffec0893");
        return {blob.data(), blob.size()};
    }
    return {};
}

struct PsoIdentity {
    UINT64 descriptorFingerprint = 0u;
    std::array<uint8_t, 32u> warmRecordSha{};
    HRESULT siblingStatus = E_PENDING;
};

inline PsoIdentity ReadPsoIdentity(ID3D12PipelineState* pso) noexcept
{
    PsoIdentity identity{};
    UINT size = sizeof(identity);
    if (!pso || FAILED(pso->GetPrivateData(kPsoIdentityGuid, &size, &identity)) || size != sizeof(identity)) {
        return {};
    }
    return identity;
}

struct ReadbackIdentity {
    UINT64 present = 0u;
    UINT64 psoFingerprint = 0u;
    UINT64 shader = 0u;
    UINT scene = 0u;
    UINT operation = 0u;
    bool payloadCopied = false;
    bool staticStatistics = false;
    bool staticInputDump = false;
    UINT staticInputMask = 0u;
    UINT64 staticRootTitleVa = 0u;
    UINT64 staticRootOffset = 0u;
    UINT64 staticT1S2Offset = 0u;
    UINT staticCompactFirstElem = 0u;
};

struct DrawCapture {
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12Resource> gpu;
    ComPtr<ScarlettDescriptorBridge::DynamicTableLease> lease;
    ID3D12Resource* readback = nullptr;
    UINT64 readbackOffset = 0u;
    UINT heapIndex = UINT_MAX;
    // The caller owns this synchronous context until native ExecuteIndirect returns.
    HRESULT (*beforeDraw)(void*) noexcept = nullptr;
    void* beforeDrawContext = nullptr;
    HRESULT beforeDrawStatus = S_FALSE;
    bool copied = false;
};

template <typename Retain>
inline HRESULT Arm(const TranslatedDrawContext& ctx, ID3D12Device& device, ScarlettDescriptorBridge& descriptors,
                   ID3D12Resource& readback, UINT64 readbackOffset, Retain&& retain, DrawCapture& capture) noexcept
{
    if (!ctx.plan || !ctx.plan->hasMs || !ctx.meshStages.empty() || !ctx.desktopPso || !ctx.translatedRoot ||
        !ctx.viewHeap || !ctx.cmdList || ctx.cmdList->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return E_INVALIDARG;

    DrawCapture armed{};
    UINT pointerBytes = sizeof(void*);
    const HRESULT sibling = ctx.desktopPso->GetPrivateData(kSiblingGuid, &pointerBytes, armed.pso.GetAddressOf());
    if (FAILED(sibling) || !armed.pso || armed.pso.Get() == ctx.desktopPso) return FAILED(sibling) ? sibling : E_FAIL;

    const auto heap = ctx.viewHeap->GetDesc();
    const UINT increment = device.GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT64 start = ctx.viewHeap->GetGPUDescriptorHandleForHeapStart().ptr;
    const auto readbackSize = readback.GetDesc().Width;
    if (heap.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !start || !increment ||
        (heap.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) == 0u ||
        readbackOffset > readbackSize || kBufferBytes > readbackSize - readbackOffset) return E_INVALIDARG;

    const D3D12_HEAP_PROPERTIES bufferHeap{D3D12_HEAP_TYPE_DEFAULT,
        D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = kBufferBytes;
    buffer.Height = 1u;
    buffer.DepthOrArraySize = 1u;
    buffer.MipLevels = 1u;
    buffer.SampleDesc.Count = 1u;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    buffer.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    HRESULT hr = device.CreateCommittedResource(&bufferHeap, D3D12_HEAP_FLAG_NONE, &buffer,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(armed.gpu.GetAddressOf()));
    if (FAILED(hr)) return hr;

    D3D12_GPU_DESCRIPTOR_HANDLE handle{};
    UINT bias = 0u;
    hr = descriptors.CreateTranslatedRawRootView(ctx.viewHeap, armed.gpu.Get(), 0u, kBufferBytes, true,
        handle, armed.lease, &bias, false);
    if (FAILED(hr)) return hr;
    if (!armed.lease || handle.ptr < start || bias != 0u) return E_FAIL;
    const UINT64 delta = handle.ptr - start;
    if (delta % increment != 0u || delta / increment >= heap.NumDescriptors || armed.lease->Count() != 1u ||
        delta / increment != armed.lease->BaseIndex()) return E_FAIL;
    armed.heapIndex = static_cast<UINT>(delta / increment);
    if (!retain(armed.gpu.Get()) || !retain(armed.lease.Get()) || !retain(armed.pso.Get())) return E_OUTOFMEMORY;

    armed.readback = &readback;
    armed.readbackOffset = readbackOffset;
    capture = std::move(armed);
    return S_OK;
}

inline bool Bind(const TranslatedDrawContext& ctx, const DrawCapture& capture, UINT& originalWord) noexcept
{
    const auto* cache = ctx.stateCache;
    if (!cache || cache->cmdList != ctx.cmdList || !cache->rootSigValid || cache->boundRootSig != ctx.translatedRoot ||
        !cache->psoValid || cache->boundPso != ctx.desktopPso || !cache->heapsValid ||
        cache->boundHeaps[0] != ctx.viewHeap) return false;
    const auto& ms = cache->stageConsts.front();
    if (!ms.valid || ms.count != 16u || ms.param != ctx.plan->ms.desktopUserDataParamIndex) return false;
    originalWord = ms.data[15];
    ctx.cmdList->SetGraphicsRoot32BitConstant(ms.param, capture.heapIndex, 15u);
    ctx.cmdList->SetPipelineState(capture.pso.Get());
    return true;
}

inline void RestoreAndCopy(const TranslatedDrawContext& ctx, DrawCapture& capture, UINT originalWord) noexcept
{
    ctx.cmdList->SetPipelineState(ctx.desktopPso);
    ctx.cmdList->SetGraphicsRoot32BitConstant(ctx.plan->ms.desktopUserDataParamIndex, originalWord, 15u);
    // No title resource changes state. The private UAV is only used once.
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {capture.gpu.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    ctx.cmdList->ResourceBarrier(1u, &barrier);
    ctx.cmdList->CopyBufferRegion(capture.readback, capture.readbackOffset, capture.gpu.Get(), 0u, kBufferBytes);
    capture.copied = true;
}

inline bool GetProbeIdentity(ID3D12Resource& resource, ReadbackIdentity& identity) noexcept
{
    UINT size = sizeof(identity);
    return SUCCEEDED(resource.GetPrivateData(kReadbackGuid, &size, &identity)) && size == sizeof(identity);
}

inline void NoteRetirement(const ReadbackIdentity& identity, UINT64 list, UINT64 generation,
                           UINT64 frameToken, UINT64 fence, const char* status, HRESULT hr) noexcept
{
    present_capture_detail::WriteCaptureEvent(ScarlettGbufferCapture::OutputDir(), identity.scene,
        "%s-gpu-retire list=%p recording=%llu op=%u ms=%016llx present=%llu submit-token=%llu "
        "fence=%llu status=%s hr=0x%08lX",
        identity.staticStatistics ? "static-mesh" : "mesh",
        reinterpret_cast<void*>(static_cast<UINT_PTR>(list)), generation, identity.operation, identity.shader,
        identity.present, frameToken, fence, status, static_cast<DWORD>(hr));
}

inline void PublishReadback(const ReadbackIdentity& identity, const std::byte* payload, UINT64 list,
                            UINT64 generation, UINT64 frameToken, UINT64 fence,
                            const std::array<UINT32, 6u>& words,
                            const D3D12_QUERY_DATA_PIPELINE_STATISTICS1& stats) noexcept
{
    const auto* dir = ScarlettGbufferCapture::OutputDir();
    UINT writtenRecords = 0u;
    wchar_t path[680u]{};
    DWORD written = 0u;
    HRESULT saveStatus = S_FALSE;
    if (payload && identity.staticStatistics && identity.staticInputDump) {
        std::array<UINT32, 32u> rootWords{};
        std::array<UINT32, 16u> t1s2Words{};
        std::array<UINT32, 16u> t1s4Words{};
        std::array<UINT32, 8u> clWords{};
        if ((identity.staticInputMask & 1u) != 0u) std::memcpy(rootWords.data(), payload + 0u, 128u);
        if ((identity.staticInputMask & 2u) != 0u) std::memcpy(t1s2Words.data(), payload + 128u, 64u);
        if ((identity.staticInputMask & 4u) != 0u) std::memcpy(t1s4Words.data(), payload + 192u, 64u);
        if ((identity.staticInputMask & 8u) != 0u) std::memcpy(clWords.data(), payload + 256u, 32u);
        present_capture_detail::WriteCaptureEvent(dir, identity.scene,
            "static-mesh-gpu-inputs list=%p recording=%llu op=%u ms=%016llx present=%llu "
            "mask=0x%x root-va=0x%llx root-off=0x%llx root-dw0=%08x "
            "root-dw24_30=%08x,%08x,%08x,%08x,%08x,%08x,%08x "
            "t1s2-off=0x%llx t1s2-dw0_7=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x "
            "t1s4-dw0_7=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x "
            "cl-fe=%u cl-dw0_7=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x",
            reinterpret_cast<void*>(static_cast<UINT_PTR>(list)), generation, identity.operation,
            identity.shader, identity.present, identity.staticInputMask,
            identity.staticRootTitleVa, identity.staticRootOffset, rootWords[0],
            rootWords[24], rootWords[25], rootWords[26], rootWords[27],
            rootWords[28], rootWords[29], rootWords[30],
            identity.staticT1S2Offset,
            t1s2Words[0], t1s2Words[1], t1s2Words[2], t1s2Words[3],
            t1s2Words[4], t1s2Words[5], t1s2Words[6], t1s2Words[7],
            t1s4Words[0], t1s4Words[1], t1s4Words[2], t1s4Words[3],
            t1s4Words[4], t1s4Words[5], t1s4Words[6], t1s4Words[7],
            identity.staticCompactFirstElem,
            clWords[0], clWords[1], clWords[2], clWords[3],
            clWords[4], clWords[5], clWords[6], clWords[7]);
    } else if (payload) {
        for (UINT i = 0u; i < kRecordCount; ++i) {
            UINT cookie = 0u;
            std::memcpy(&cookie, payload + i * kRecordBytes + 15u * sizeof(UINT), sizeof(cookie));
            if (cookie == kMagic) ++writtenRecords;
        }
        saveStatus = E_INVALIDARG;
        if (dir && swprintf_s(path, L"%ls\\mesh_f%04u_p%llu_l%016llx_g%llu_op%u.bin", dir, identity.scene,
                identity.present, list, generation, identity.operation) > 0) {
            const auto file = CreateFileW(path, GENERIC_WRITE, 0u, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file == INVALID_HANDLE_VALUE) {
                saveStatus = HRESULT_FROM_WIN32(GetLastError());
            } else {
                const BOOL saved = WriteFile(file, payload, static_cast<DWORD>(kBufferBytes), &written, nullptr);
                saveStatus = !saved ? HRESULT_FROM_WIN32(GetLastError())
                    : written != kBufferBytes ? HRESULT_FROM_WIN32(ERROR_WRITE_FAULT) : S_OK;
                CloseHandle(file);
                if (FAILED(saveStatus)) {
                    DeleteFileW(path);
                    written = 0u;
                }
            }
        }
    }
    constexpr UINT lanesPerGroup = 128u;
    constexpr UINT groupLimit = kRecordCount / lanesPerGroup;
    const UINT expectedRecords = (std::min)(words[3], groupLimit) * lanesPerGroup;
    const char* state = "complete";
    if (!payload || identity.staticInputDump) state = "statistics-only";
    else if (FAILED(saveStatus)) state = "save-failed";
    else if (words[3] == 0u && writtenRecords == 0u) state = "zero-groups";
    else if (words[4] != 1u || words[5] != 1u || writtenRecords != expectedRecords) state = "incomplete";
    else if (words[3] > groupLimit) state = "group-cap";
    present_capture_detail::WriteCaptureEvent(dir, identity.scene,
        "%s-gpu-readback list=%p recording=%llu op=%u ms=%016llx present=%llu submit-token=%llu "
        "fence=%llu pso-fingerprint=%016llx groups=%u group-limit=%u valid-records=%u written-bytes=%u "
        "input-x=%u native-x=%u native-y=%u native-z=%u budget-cost=%u budget-clamped=%u "
        "ms-invocations=%llu ms-primitives=%llu as-invocations=%llu c-invocations=%llu "
        "c-primitives=%llu ps-invocations=%llu save-hr=0x%08lX expected-records=%u sample-state=%s",
        identity.staticStatistics ? "static-mesh" : "mesh",
        reinterpret_cast<void*>(static_cast<UINT_PTR>(list)), generation, identity.operation, identity.shader,
        identity.present, frameToken, fence, identity.psoFingerprint, words[3], groupLimit,
        writtenRecords, written, words[2], words[3], words[4], words[5], words[0], words[1],
        stats.MSInvocations, stats.MSPrimitives, stats.ASInvocations, stats.CInvocations, stats.CPrimitives,
        stats.PSInvocations, static_cast<DWORD>(saveStatus), expectedRecords, state);
}

} // namespace pc_compat::translated_gfx::terrain_mesh_gpu_capture
