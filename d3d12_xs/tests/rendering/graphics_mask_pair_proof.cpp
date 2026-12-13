#include "graphics_mask_pair_artifacts.h"
#include "graphics_mask_pair_draw.h"

#include "../fixtures/device_fixture.h"
#include "../../translated/compute_shader_compiler.h"
#include "../../translated/translated_pipeline_library.h"
#include "../../translated/translated_root_signature_cache.h"
#include "../../translated/translated_runtime_helpers.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if !defined(PC_COMPAT_ENABLE_OWNED_GRAPHICS_MASK_PROOF)
#error This is the private native graphics mask-pair proof.
#endif

namespace {

namespace cache = pc_compat::translated_shader_cache;
namespace owned = cache::owned_cpp_compute;
namespace fx = pc_compat::test_fixtures;
namespace gfx = fx::graphics_mask_pair;
using Microsoft::WRL::ComPtr;
using Library = cache::TranslatedPipelineLibrary;

constexpr LUID kRtxLuid{0xC8ED7BB5ul, 0l};
constexpr UINT kRtxVendor = 0x10DEu;
constexpr UINT kRtxDevice = 0x2820u;
constexpr std::size_t kAll = 0u;
constexpr std::size_t kRed = 1u;

struct Pair {
    std::array<D3D12_GRAPHICS_PIPELINE_STATE_DESC, 2> desc{};
    std::array<std::wstring, 2> keys;
};
using NativePsos = std::array<ComPtr<ID3D12PipelineState>, 2>;

struct Counts {
    std::uint32_t sourcePairs = 0u;
    std::uint32_t dxc = 0u;
    std::uint32_t validate = 0u;
    std::uint32_t nativeCreate = 0u;
    std::uint32_t nativeLoad = 0u;
    std::uint32_t nativeStore = 0u;
    std::uint32_t publish = 0u;
};

int Fail(const char* phase, HRESULT hr) noexcept
{
    std::fprintf(stderr, "GRAPHICS_MASK_PAIR_FAIL phase=%s hr=0x%08lX\n", phase, static_cast<unsigned long>(hr));
    return 1;
}

HRESULT NativeRtx(ComPtr<ID3D12Device>& device, cache::StablePipelineAdapterIdentity& identity) noexcept
{
    constexpr wchar_t name[] = L"\\dxgi.dll";
    HMODULE dxgi = nullptr;
    HRESULT hr = pc_compat::LoadPinnedSystem32Module(name, std::size(name), dxgi);
    if (hr != S_OK) return hr;
    const auto factoryProc = std::bit_cast<decltype(&CreateDXGIFactory1)>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
    if (!factoryProc) return E_NOINTERFACE;
    ComPtr<IDXGIFactory4> factory;
    hr = factoryProc(IID_PPV_ARGS(factory.GetAddressOf()));
    if (hr != S_OK || !factory) return FAILED(hr) ? hr : E_FAIL;
    ComPtr<IDXGIAdapter1> adapter;
    hr = factory->EnumAdapterByLuid(kRtxLuid, IID_PPV_ARGS(adapter.GetAddressOf()));
    if (hr != S_OK || !adapter) return FAILED(hr) ? hr : E_FAIL;
    DXGI_ADAPTER_DESC1 desc{};
    hr = adapter->GetDesc1(&desc);
    if (hr != S_OK) return hr;
    if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u || desc.VendorId != kRtxVendor ||
        desc.DeviceId != kRtxDevice) return DXGI_ERROR_UNSUPPORTED;
    hr = fx::CreateD3D12DeviceOnAdapter(adapter.Get(), device);
    if (hr != S_OK || !device) return FAILED(hr) ? hr : E_FAIL;
    const LUID actual = device->GetAdapterLuid();
    if (actual.LowPart != kRtxLuid.LowPart || actual.HighPart != kRtxLuid.HighPart)
        return DXGI_ERROR_UNSUPPORTED;
    identity = cache::QueryStablePipelineAdapterIdentity(actual);
    if (!identity.hasHardwareIds || identity.vendorId != kRtxVendor || identity.deviceId != kRtxDevice ||
        identity.driverVersion == 0ull || identity.moduleContentHash == 0ull)
        return DXGI_ERROR_UNSUPPORTED;
    return S_OK;
}

HRESULT PrepareRoot(ID3D12Device& device, bool warm, std::vector<std::uint8_t>& bytes,
                    ComPtr<ID3D12RootSignature>& root)
{
    const D3D12_ROOT_SIGNATURE_DESC desc{0u, nullptr, 0u, nullptr,
        D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    const auto& system = pc_compat::translated_detail::GetSystemD3D12Serialize();
    if (!system.serializeV1) return FAILED(system.status) ? system.status : E_NOINTERFACE;
    ComPtr<ID3DBlob> canonical;
    const HRESULT hr = system.serializeV1(&desc, D3D_ROOT_SIGNATURE_VERSION_1_0, canonical.GetAddressOf(), nullptr);
    if (hr != S_OK || !canonical || !canonical->GetBufferPointer() || canonical->GetBufferSize() == 0u)
        return FAILED(hr) ? hr : E_FAIL;
    const auto* first = static_cast<const std::uint8_t*>(canonical->GetBufferPointer());
    const std::span<const std::uint8_t> exact{first, canonical->GetBufferSize()};
    if (!warm) {
        bytes.assign(exact.begin(), exact.end());
    } else if (bytes.size() != exact.size() || !std::equal(bytes.begin(), bytes.end(), exact.begin())) {
        return E_INVALIDARG;
    }
    // Both variants use one COM root, recreated from the same exact serialized bytes on warm.
    return device.CreateRootSignature(0u, bytes.data(), bytes.size(), IID_PPV_ARGS(root.GetAddressOf()));
}

bool EmptyShader(const D3D12_SHADER_BYTECODE& bytes) noexcept
{
    return !bytes.pShaderBytecode && bytes.BytecodeLength == 0u;
}

HRESULT PreparePair(const std::shared_ptr<gfx::DiskEvidence>& disk, ID3D12RootSignature& root, Pair& pair)
{
    auto& all = pair.desc[kAll];
    const HRESULT hr = gfx::MakeGraphicsMaskDesc(
        &root, disk->vertex, disk->pixel, static_cast<UINT8>(D3D12_COLOR_WRITE_ENABLE_ALL), all);
    if (hr != S_OK) return hr;
    // This fixture uses the existing stable-key subset, not unchecked extra
    // state. Only VS/PS are active; neither stream output nor CachedPSO is used.
    if (all.pRootSignature != &root || all.VS.pShaderBytecode != disk->vertex.data() ||
        all.VS.BytecodeLength != disk->vertex.size() || all.PS.pShaderBytecode != disk->pixel.data() ||
        all.PS.BytecodeLength != disk->pixel.size() || !EmptyShader(all.HS) ||
        !EmptyShader(all.DS) || !EmptyShader(all.GS) || all.StreamOutput.pSODeclaration ||
        all.StreamOutput.NumEntries || all.StreamOutput.pBufferStrides || all.StreamOutput.NumStrides ||
        all.StreamOutput.RasterizedStream || all.CachedPSO.pCachedBlob || all.CachedPSO.CachedBlobSizeInBytes ||
        all.NumRenderTargets != 1u ||
        all.BlendState.RenderTarget[0].RenderTargetWriteMask != D3D12_COLOR_WRITE_ENABLE_ALL) {
        return E_INVALIDARG;
    }
    auto& red = pair.desc[kRed];
    red = all;
    red.BlendState.RenderTarget[0].RenderTargetWriteMask = static_cast<UINT8>(D3D12_COLOR_WRITE_ENABLE_RED);

    cache::TranslatedShaderRecord vs{}, ps{};
    vs.stage = cache::Stage::Vertex;
    ps.stage = cache::Stage::Pixel;
    vs.dxil = cache::DxilBytecode(disk, disk->vertex);
    ps.dxil = cache::DxilBytecode(disk, disk->pixel);
    const cache::StageSynthesisInput stages[]{
        {&vs, D3D12_SHADER_VISIBILITY_VERTEX}, {&ps, D3D12_SHADER_VISIBILITY_PIXEL}};
    const auto hostId = cache::HostPipelineIdentity(disk->root.data(), disk->root.size(), stages);
    if (hostId == std::array<std::uint8_t, 32>{}) return E_FAIL;

    for (std::size_t i = 0u; i < pair.desc.size(); ++i) {
        pair.keys[i] = cache::BuildUnifiedGraphicsPsoCacheKey(L'G', hostId,
            cache::detail::HashGraphicsFixedState(pair.desc[i], false),
            false, 0ull, false, &root, false);
    }
    // The persistent name excludes this process's COM address. The separate
    // runtime fingerprint is supplied to Store only for ordinary in-memory dedup.
    return !pair.keys[kAll].empty() && !pair.keys[kRed].empty() && pair.keys[kAll] != pair.keys[kRed]
        ? S_OK : E_FAIL;
}

HRESULT ColdCreateAndStore(ID3D12Device& device, Library& library, const Pair& pair,
                           NativePsos& psos, Counts& calls) noexcept
{
    for (std::size_t i : {kAll, kRed}) {
        ++calls.nativeCreate;
        HRESULT hr = device.CreateGraphicsPipelineState(&pair.desc[i], IID_PPV_ARGS(psos[i].GetAddressOf()));
        if (hr != S_OK || !psos[i]) return FAILED(hr) ? hr : E_FAIL;
        hr = library.StorePipelineWithFingerprint(pair.keys[i].c_str(), psos[i].Get(),
            Library::FingerprintGraphicsDesc(pair.desc[i]));
        if (hr != S_OK) return hr;
    }
    return S_OK;
}

HRESULT WarmLoadOnly(Library& library, const Pair& pair, NativePsos& psos, Counts& calls) noexcept
{
    // Deliberately reverse requests across processes. There are no concurrent
    // Load requests, dedup hits, retries on misses, or native creates in this path.
    for (std::size_t i : {kRed, kAll}) {
        bool dedup = true;
        const HRESULT hr = library.TryLoadGraphics(
            pair.keys[i].c_str(), pair.desc[i], IID_PPV_ARGS(psos[i].GetAddressOf()), &dedup);
        if (hr != S_OK || !psos[i] || dedup) return FAILED(hr) ? hr : E_FAIL;
        ++calls.nativeLoad;
    }
    return S_OK;
}

int Run(int argc, wchar_t** argv)
{
    const bool cold = argc == 3 && std::wstring_view(argv[1]) == L"--cold";
    const bool warm = argc == 7 && std::wstring_view(argv[1]) == L"--warm";
    if (!cold && !warm) {
        std::fputs("usage: graphics-mask-pair-proof --cold ABS_CASE_DIR | --warm ABS_CASE_DIR VS_SHA PS_SHA ROOT_SHA PCPL_SHA\n",
            stderr);
        return 2;
    }

    auto disk = std::make_shared<gfx::DiskEvidence>();
    HRESULT hr = warm ? gfx::PrepareWarmDisk(argv[2], std::span<wchar_t* const, 4>{argv + 3, 4u}, *disk)
                      : gfx::PrepareColdDisk(argv[2], *disk);
    if (hr != S_OK) return Fail("disk-input", hr);

    Counts calls{};
    if (cold) {
        std::string vs, ps;
        hr = gfx::BuildGraphicsMaskSources(vs, ps);
        if (hr != S_OK || vs.empty() || ps.empty()) return Fail("lower", FAILED(hr) ? hr : E_FAIL);
        ++calls.sourcePairs;
        owned::SignedGraphicsMaskStages signedStages{};
        hr = owned::CompileGraphicsMaskStages(vs, ps, signedStages);
        if (hr != S_OK) return Fail("compile-and-sign", hr);
        calls.dxc = signedStages.compileCalls;
        calls.validate = signedStages.validateCalls;
        if (calls.dxc != 2u || calls.validate != 2u || signedStages.vertex.empty() || signedStages.pixel.empty())
            return Fail("compiler-contract", E_FAIL);
        disk->vertex = std::move(signedStages.vertex);
        disk->pixel = std::move(signedStages.pixel);
    } else {
        hr = owned::ValidateGraphicsMaskStages(disk->vertex, disk->pixel, calls.validate);
        if (hr != S_OK || calls.validate != 2u) return Fail("warm-signature", FAILED(hr) ? hr : E_FAIL);
    }

    ComPtr<ID3D12Device> device;
    cache::StablePipelineAdapterIdentity adapter{};
    hr = NativeRtx(device, adapter);
    if (hr != S_OK) return Fail("exact-rtx-luid", hr);
    ComPtr<ID3D12RootSignature> root;
    hr = PrepareRoot(*device.Get(), warm, disk->root, root);
    if (hr != S_OK || !root) return Fail("canonical-ia-root", FAILED(hr) ? hr : E_FAIL);

    Pair pair{};
    hr = PreparePair(disk, *root.Get(), pair);
    if (hr != S_OK) return Fail("stable-distinct-keys", hr);

    gfx::MaskPairEvidence draw{};
    std::filesystem::path published;
    {
        Library library(device.Get(), disk->cacheDirectory, adapter.driverVersion, 0u, warm,
            warm ? Library::DiskMode::ReadOnly : Library::DiskMode::DeferredPublish);
        if (library.Status() != S_OK) return Fail("pcpl-open", library.Status());
        // Release both external PSO references before their library owner, even on failure.
        NativePsos psos{};
        if (warm) {
            if (library.CanPersistToDisk() || !library.IsWarmLibrary() || !gfx::SamePcplPath(*disk, library.Path()))
                return Fail("verified-readonly-snapshot", E_FAIL);
            hr = WarmLoadOnly(library, pair, psos, calls);
        } else {
            if (!library.CanPersistToDisk() || library.IsWarmLibrary())
                return Fail("fresh-deferred-snapshot", E_FAIL);
            hr = ColdCreateAndStore(*device.Get(), library, pair, psos, calls);
        }
        if (hr != S_OK) return Fail(warm ? "native-load" : "native-create-store", hr);

        hr = gfx::DrawGraphicsMaskPair(device.Get(), root.Get(), psos[kAll].Get(), psos[kRed].Get(), draw);
        if (hr != S_OK || draw.drawCalls != 4u || draw.checkedVisibleSamples != 6u ||
            draw.checkedClearPixels != 2048u || draw.completedFence != 1u) {
            return Fail("fenced-pixels", FAILED(hr) ? hr : E_FAIL);
        }

        if (cold) {
            hr = library.PublishPrewarmSnapshot();
            if (hr != S_OK) return Fail("publish-once", hr);
            ++calls.publish;
            published = library.Path();
        }
        const auto tel = library.Telemetry();
        if (tel.lazyDedupHitCount != 0ull || tel.compileMissCount != 0ull || tel.pendingStoreFailureCount != 0ull ||
            tel.loadedCount != (warm ? 2ull : 0ull) || tel.storedCount != (cold ? 2ull : 0ull) ||
            tel.saveCount != (cold ? 1ull : 0ull) || tel.blobBytes == 0ull) {
            return Fail("library-native-counters", E_FAIL);
        }
        calls.nativeStore = static_cast<std::uint32_t>(tel.storedCount);
    }
    // The existing PCPL owner (and writer lease for cold) is gone before final verification.
    hr = cold ? gfx::SealColdDisk(*disk, published) : gfx::VerifyWarmDisk(*disk);
    if (hr != S_OK) return Fail(cold ? "seal-owned-inputs" : "readonly-unchanged", hr);

    std::printf("GRAPHICS_MASK_PAIR_PASS mode=%s pid=%lu PCI=%04X:%04X LUID=%08lX:%08lX "
                "driver=%016llX module_fnv=%016llX pcpl_version=%u source_pairs=%u compiler=%u validate=%u "
                "native_create=%u native_load=%u native_store=%u publish=%u dedup=0 "
                "draws=%u tested_visible=%u tested_clear=%u fence=%llu\n",
        warm ? "warm" : "cold", static_cast<unsigned long>(GetCurrentProcessId()), kRtxVendor, kRtxDevice,
        static_cast<unsigned long>(kRtxLuid.HighPart), static_cast<unsigned long>(kRtxLuid.LowPart),
        static_cast<unsigned long long>(adapter.driverVersion), static_cast<unsigned long long>(adapter.moduleContentHash),
        cache::kPipelineCacheVersion, calls.sourcePairs, calls.dxc, calls.validate,
        calls.nativeCreate, calls.nativeLoad, calls.nativeStore, calls.publish,
        draw.drawCalls, draw.checkedVisibleSamples, draw.checkedClearPixels, static_cast<unsigned long long>(draw.completedFence));
    std::printf("GRAPHICS_MASK_PAIR_KEYS all=%ls red=%ls\n", pair.keys[kAll].c_str(), pair.keys[kRed].c_str());
    std::printf("GRAPHICS_MASK_PAIR_SHA256 vs=%s ps=%s root=%s pcpl=%s\n",
        disk->sha256[0].data(), disk->sha256[1].data(), disk->sha256[2].data(), disk->sha256[3].data());
    return 0;
}

} // namespace

int wmain(int argc, wchar_t** argv)
try {
    return Run(argc, argv);
} catch (const std::bad_alloc&) {
    return Fail("allocation", E_OUTOFMEMORY);
} catch (...) {
    return Fail("unexpected-cxx-error", E_FAIL);
}
