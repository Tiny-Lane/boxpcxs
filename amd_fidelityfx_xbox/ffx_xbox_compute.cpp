#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <new>

#include "../common/win32_module_pinning.h"
#include "ffx_xbox_compute.h"
#include "ffx_xbox_resources.h"
#include "ffx_xbox_fallback_upscale.generated.h"
#include "ffx_xbox_depth_unpack.generated.h"
#include "ffx_xbox_hdr_unpack.generated.h"

namespace pc_compat::ffx_xbox {

using Microsoft::WRL::ComPtr;

namespace {

constexpr UINT kFallbackDescriptorPairs = 64u;

PFN_D3D12_SERIALIZE_ROOT_SIGNATURE GetRootSignatureSerializer() noexcept
{
    static const auto serialize = []() noexcept -> PFN_D3D12_SERIALIZE_ROOT_SIGNATURE {
        HMODULE module = nullptr;
        constexpr wchar_t kD3d12Suffix[] = L"\\d3d12.dll";
        if (FAILED(pc_compat::LoadPinnedSystem32Module(kD3d12Suffix, ARRAYSIZE(kD3d12Suffix), module))) {
            return nullptr;
        }
        return std::bit_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(
            ::GetProcAddress(module, "D3D12SerializeRootSignature"));
    }();
    return serialize;
}

D3D12_SHADER_BYTECODE GetInputUnpackShader(bool packedHdr) noexcept
{
    return packedHdr
        ? D3D12_SHADER_BYTECODE{kFfxHdrUnpackDxbc, sizeof(kFfxHdrUnpackDxbc)}
        : D3D12_SHADER_BYTECODE{kFfxDepthUnpackDxbc, sizeof(kFfxDepthUnpackDxbc)};
}

} // namespace

struct FallbackDescriptorPage {
    ComPtr<ID3D12DescriptorHeap> heap;
    D3D12_CPU_DESCRIPTOR_HANDLE cpuStart{};
    D3D12_GPU_DESCRIPTOR_HANDLE gpuStart{};

    UINT ClaimPair() noexcept
    {
        uint64_t used = inUse.load(std::memory_order_relaxed);
        while (used != UINT64_MAX) {
            const UINT pair = static_cast<UINT>(std::countr_zero(~used));
            if (inUse.compare_exchange_weak(
                    used, used | (1ull << pair), std::memory_order_acquire, std::memory_order_relaxed)) {
                return pair;
            }
        }
        return kFallbackDescriptorPairs;
    }

    void ReleasePair(UINT pair) noexcept
    {
        inUse.fetch_and(~(1ull << pair), std::memory_order_release);
    }

private:
    static_assert(kFallbackDescriptorPairs == 64u);
    std::atomic<uint64_t> inUse{0u};
};

// D3D12 descriptors do not own resources. Pin the slot and everything the
// commands reference until the recording and its last submission release it.
class FallbackDispatchBinding final : public IUnknown {
public:
    FallbackDispatchBinding(
        std::shared_ptr<FallbackDescriptorPage> page, UINT pair,
        ID3D12RootSignature* root, ID3D12PipelineState* pso,
        ID3D12Resource* src, ID3D12Resource* dst, ID3D12Resource* finalOutput) noexcept
        : page_(std::move(page)), pair_(pair), root_(root), pso_(pso),
          src_(src), dst_(dst), finalOutput_(finalOutput != dst ? finalOutput : nullptr)
    {
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) noexcept override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!IsEqualIID(iid, __uuidof(IUnknown))) return E_NOINTERFACE;
        *out = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override
    {
        return refs_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() noexcept override
    {
        const ULONG remaining = refs_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (remaining == 0u) delete this;
        return remaining;
    }

    ID3D12DescriptorHeap* Heap() const noexcept { return page_->heap.Get(); }
    D3D12_CPU_DESCRIPTOR_HANDLE CpuStart(UINT inc) const noexcept
    {
        return {page_->cpuStart.ptr + static_cast<SIZE_T>(pair_) * 2u * inc};
    }
    D3D12_GPU_DESCRIPTOR_HANDLE GpuStart(UINT inc) const noexcept
    {
        return {page_->gpuStart.ptr + static_cast<UINT64>(pair_) * 2u * inc};
    }

private:
    ~FallbackDispatchBinding() noexcept { page_->ReleasePair(pair_); }

    std::atomic<ULONG> refs_{1u};
    std::shared_ptr<FallbackDescriptorPage> page_;
    UINT pair_;
    ComPtr<ID3D12RootSignature> root_;
    ComPtr<ID3D12PipelineState> pso_;
    ComPtr<ID3D12Resource> src_;
    ComPtr<ID3D12Resource> dst_;
    ComPtr<ID3D12Resource> finalOutput_;
};

static HRESULT GetFallbackNativeResourceIdentity(ID3D12Resource* resource, uint64_t& identity) noexcept
{
    // Native lists expose neither submission nor reset to FFX. A private
    // resource identity lets them share immutable descriptors without pinning
    // application textures or confusing a recycled COM pointer with its predecessor.
    struct IdentityTag {
        GUID guid{};
        HRESULT hr = E_FAIL;
    };
    static const IdentityTag tag = []() noexcept {
        IdentityTag result{};
        // Use a fresh tag for each DLL instance so surviving resources cannot
        // collide with the sequence after an unload and reload.
        const HMODULE ole32 = ::LoadLibraryExW(L"ole32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!ole32) {
            result.hr = HRESULT_FROM_WIN32(::GetLastError());
            return result;
        }
        using CreateGuid = HRESULT (WINAPI*)(GUID*);
        const auto createGuid = std::bit_cast<CreateGuid>(::GetProcAddress(ole32, "CoCreateGuid"));
        if (createGuid) result.hr = createGuid(&result.guid);
        ::FreeLibrary(ole32);
        return result;
    }();
    if (FAILED(tag.hr)) return tag.hr;

    UINT size = sizeof(identity);
    if (SUCCEEDED(resource->GetPrivateData(tag.guid, &size, &identity)) &&
        size == sizeof(identity) && identity != 0ull) {
        return S_OK;
    }
    static std::atomic<uint64_t> nextIdentity{1ull};
    identity = nextIdentity.fetch_add(1ull, std::memory_order_relaxed);
    return resource->SetPrivateData(tag.guid, sizeof(identity), &identity);
}

HRESULT PinFfxRecordingLeaseModule() noexcept
{
    // A submitted or replayable Scarlett recording can release the binding
    // after the FFX caller destroys its context and unloads the loader DLL.
    static const HRESULT status = []() noexcept {
        return pc_compat::PinModuleContainingAddress(
            reinterpret_cast<const void*>(&PinFfxRecordingLeaseModule))
            ? S_OK : HRESULT_FROM_WIN32(::GetLastError());
    }();
    return status;
}

FfxNativeComputePasses::FfxNativeComputePasses() = default;
FfxNativeComputePasses::~FfxNativeComputePasses() noexcept = default;

bool FfxNativeComputePasses::EnsureComputeRootLocked(ID3D12Device* nativeDevice) noexcept
{
    if (computeRootSig) return true;
    const auto serialize = GetRootSignatureSerializer();
    if (!nativeDevice || !serialize) return false;

    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 1u;
    ranges[0].BaseShaderRegister = 0u;
    ranges[0].OffsetInDescriptorsFromTableStart = 0u;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 1u;
    ranges[1].BaseShaderRegister = 0u;
    ranges[1].OffsetInDescriptorsFromTableStart = 1u;

    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0u;
    params[0].Constants.Num32BitValues = 8u;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 2u;
    params[1].DescriptorTable.pDescriptorRanges = ranges;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_STATIC_SAMPLER_DESC linearSampler{};
    linearSampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    linearSampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    linearSampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    linearSampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    linearSampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    linearSampler.MinLOD = 0.0f;
    linearSampler.MaxLOD = D3D12_FLOAT32_MAX;
    linearSampler.ShaderRegister = 0u;
    linearSampler.RegisterSpace = 0u;
    linearSampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters = 2u;
    rsDesc.pParameters = params;
    rsDesc.NumStaticSamplers = 1u;
    rsDesc.pStaticSamplers = &linearSampler;
    ComPtr<ID3DBlob> sigBlob;
    ComPtr<ID3DBlob> errBlob;
    if (FAILED(serialize(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob)) || !sigBlob) {
        return false;
    }
    if (FAILED(nativeDevice->CreateRootSignature(
            0u, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(),
            IID_PPV_ARGS(&computeRootSig)))) {
        return false;
    }

    fallbackDescInc = nativeDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return true;
}

bool FfxNativeComputePasses::EnsureComputePipelineLocked(ID3D12Device* nativeDevice, ComPtr<ID3D12PipelineState>& pso, D3D12_SHADER_BYTECODE shader) noexcept
{
    if (pso) return true;
    if (!EnsureComputeRootLocked(nativeDevice)) return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = computeRootSig.Get();
    desc.CS = shader;
    return SUCCEEDED(nativeDevice->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pso)));
}

HRESULT FfxNativeComputePasses::AcquireComputeBindingLocked(
    ID3D12Device* nativeDevice,
    IScarlettExternalRecordingLifetime* recordingLifetime, ID3D12PipelineState* pso,
    ID3D12Resource* srcColor, DXGI_FORMAT srvFormat,
    ID3D12Resource* dstUavTarget, DXGI_FORMAT uavFormat,
    ID3D12Resource* finalOutput,
    ComPtr<FallbackDispatchBinding>& out) noexcept
try {
    std::pair<uint64_t, uint64_t> nativeKey{};
    if (recordingLifetime) {
        const HRESULT hr = PinFfxRecordingLeaseModule();
        if (FAILED(hr)) return hr;
    } else {
        HRESULT hr = GetFallbackNativeResourceIdentity(srcColor, nativeKey.first);
        if (FAILED(hr)) return hr;
        hr = GetFallbackNativeResourceIdentity(dstUavTarget, nativeKey.second);
        if (FAILED(hr)) return hr;
        // The caller keeps its native resources alive through execution.
        // Keep the descriptor pair immutable until context destruction.
        const auto existing = nativeFallbackBindings.find(nativeKey);
        if (existing != nativeFallbackBindings.end()) {
            out = existing->second;
            return S_OK;
        }
    }

    std::shared_ptr<FallbackDescriptorPage> page;
    UINT pair = kFallbackDescriptorPairs;
    if (recordingLifetime) {
        for (const auto& existing : fallbackDescriptorPages) {
            pair = existing->ClaimPair();
            if (pair != kFallbackDescriptorPairs) {
                page = existing;
                break;
            }
        }
    } else if (nativeFallbackLastPage) {
        pair = nativeFallbackLastPage->ClaimPair();
        if (pair != kFallbackDescriptorPairs) page = nativeFallbackLastPage;
    }
    if (!page) {
        page = std::make_shared<FallbackDescriptorPage>();
        D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heapDesc.NumDescriptors = kFallbackDescriptorPairs * 2u;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        const HRESULT hr = nativeDevice->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&page->heap));
        if (FAILED(hr)) return hr;
        page->cpuStart = page->heap->GetCPUDescriptorHandleForHeapStart();
        page->gpuStart = page->heap->GetGPUDescriptorHandleForHeapStart();
        if (recordingLifetime) {
            fallbackDescriptorPages.push_back(page);
        } else {
            nativeFallbackLastPage = page;
        }
        pair = page->ClaimPair();
    }

    ComPtr<FallbackDispatchBinding> binding;
    // Only wrapped recordings can outlive the shim context. The raw path
    // owns a permanent descriptor pair and retains an internal scratch
    // resource if present. Its application-owned textures stay unretained.
    binding.Attach(new (std::nothrow) FallbackDispatchBinding(
        page, pair,
        recordingLifetime ? computeRootSig.Get() : nullptr,
        recordingLifetime ? pso : nullptr,
        recordingLifetime ? srcColor : nullptr,
        recordingLifetime || dstUavTarget != finalOutput ? dstUavTarget : nullptr,
        recordingLifetime ? finalOutput : nullptr));
    if (!binding) {
        page->ReleasePair(pair);
        return E_OUTOFMEMORY;
    }
    if (recordingLifetime) {
        const HRESULT hr = recordingLifetime->RetainExternalRecordingObject(binding.Get());
        if (FAILED(hr)) return hr;
    } else {
        nativeFallbackBindings.emplace(nativeKey, binding);
    }

    const D3D12_CPU_DESCRIPTOR_HANDLE srvCpu = binding->CpuStart(fallbackDescInc);
    const D3D12_CPU_DESCRIPTOR_HANDLE uavCpu{srvCpu.ptr + fallbackDescInc};
    D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = srvFormat;
    srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDesc.Texture2D.MipLevels = 1u;
    nativeDevice->CreateShaderResourceView(srcColor, &srvDesc, srvCpu);

    D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
    uavDesc.Format = uavFormat;
    uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uavDesc.Texture2D.MipSlice = 0u;
    nativeDevice->CreateUnorderedAccessView(dstUavTarget, nullptr, &uavDesc, uavCpu);
    out = std::move(binding);
    return S_OK;
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
} catch (...) {
    return E_FAIL;
}

HRESULT FfxNativeComputePasses::RecordFallbackUpscaleLocked(
    ID3D12Device* nativeDevice,
    ID3D12GraphicsCommandList* cmdList,
    IScarlettExternalRecordingLifetime* recordingLifetime,
    ID3D12Resource* srcColor,
    const D3D12_RESOURCE_DESC& srcDesc, DXGI_FORMAT srcViewFormat,
    D3D12_RESOURCE_STATES srcRestingState,
    ID3D12Resource* dstUavTarget,
    const D3D12_RESOURCE_DESC& dstDesc,
    D3D12_RESOURCE_STATES dstRestingState,
    ID3D12Resource* finalOutput,
    uint32_t renderW,
    uint32_t renderH,
    uint32_t outputW,
    uint32_t outputH,
    bool enableSharpening,
    float sharpness,
    bool emitTrailingUavBarrier) noexcept
{
    constexpr D3D12_SHADER_BYTECODE shader{kFfxFallbackUpscaleDxbc, sizeof(kFfxFallbackUpscaleDxbc)};
    if (!cmdList || !srcColor || !dstUavTarget || !EnsureComputePipelineLocked(nativeDevice, fallbackPso, shader)) {
        return E_NOTIMPL;
    }

    ComPtr<FallbackDispatchBinding> binding;
    const HRESULT bindingHr = AcquireComputeBindingLocked(
        nativeDevice, recordingLifetime, fallbackPso.Get(), srcColor, srcViewFormat,
        dstUavTarget, ResolveUavCompatibleFormat(dstDesc.Format), finalOutput, binding);
    if (FAILED(bindingHr)) return bindingHr;

    std::array<D3D12_RESOURCE_BARRIER, 2> enterBarriers{};
    UINT enterCount = 0u;
    if (!IsD3D12StateComputeReadable(srcRestingState)) {
        enterBarriers[enterCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        enterBarriers[enterCount].Transition = {
            srcColor, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            srcRestingState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
        };
        ++enterCount;
    }
    if (dstRestingState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        enterBarriers[enterCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        enterBarriers[enterCount].Transition = {
            dstUavTarget, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            dstRestingState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        };
        ++enterCount;
    }
    if (enterCount > 0u) {
        cmdList->ResourceBarrier(enterCount, enterBarriers.data());
    }

    uint32_t sharpBits = 0u;
    const float clampedSharp = std::isfinite(sharpness) ? std::clamp(sharpness, 0.0f, 1.0f) : 0.0f;
    std::memcpy(&sharpBits, &clampedSharp, sizeof(sharpBits));
    const uint32_t consts[8] = {
        renderW,
        renderH,
        outputW,
        outputH,
        sharpBits,
        enableSharpening ? 1u : 0u,
        static_cast<uint32_t>(srcDesc.Width),
        srcDesc.Height,
    };

    ID3D12DescriptorHeap* heaps[] = {binding->Heap()};
    cmdList->SetDescriptorHeaps(1u, heaps);
    cmdList->SetComputeRootSignature(computeRootSig.Get());
    cmdList->SetPipelineState(fallbackPso.Get());
    cmdList->SetComputeRoot32BitConstants(0u, 8u, consts, 0u);
    cmdList->SetComputeRootDescriptorTable(1u, binding->GpuStart(fallbackDescInc));
    cmdList->Dispatch((outputW + 7u) / 8u, (outputH + 7u) / 8u, 1u);

    if (emitTrailingUavBarrier) {
        D3D12_RESOURCE_BARRIER uavBarrier{};
        uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uavBarrier.UAV.pResource = dstUavTarget;
        cmdList->ResourceBarrier(1u, &uavBarrier);
    }

    if (enterCount > 0u) {
        for (UINT i = 0u; i < enterCount; ++i) {
            std::swap(enterBarriers[i].Transition.StateBefore, enterBarriers[i].Transition.StateAfter);
        }
        cmdList->ResourceBarrier(enterCount, enterBarriers.data());
    }
    return S_OK;
}

HRESULT FfxNativeComputePasses::UnpackInputLocked(
    ID3D12Device* nativeDevice, PfnBoxPcXsTagUpscalerResourceV1 tagUpscalerResource,
    ID3D12GraphicsCommandList* cmdList, IScarlettExternalRecordingLifetime* recordingLifetime,
    IScarlettExternalPassResourceScope* resourceScope,
    ID3D12Resource* source, const D3D12_RESOURCE_DESC& desc,
    D3D12_RESOURCE_STATES sourceState, bool packedHdr, FfxInputScratch& scratch) noexcept
{
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.DepthOrArraySize != 1u ||
        desc.SampleDesc.Count != 1u ||
        (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0) {
        return E_INVALIDARG;
    }
    auto& pso = packedHdr ? hdrUnpackPso : depthUnpackPso;
    if (!EnsureComputePipelineLocked(nativeDevice, pso, GetInputUnpackShader(packedHdr))) return E_NOTIMPL;

    const auto width = static_cast<UINT>(desc.Width);
    const auto height = desc.Height;
    constexpr auto readState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const auto outputFormat = packedHdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R32_FLOAT;
    if (!EnsureUpscalerTexture(nativeDevice, tagUpscalerResource, scratch.texture, scratch.desc,
                               width, height, outputFormat, readState)) {
        return E_OUTOFMEMORY;
    }

    ComPtr<FallbackDispatchBinding> binding;
    // Sample D24 as normalized depth and unpack RGB9E5 numerically using its R32_UINT view.
    // Neither source can be handed to the SDK using only its native DXGI description.
    const auto inputFormat = packedHdr ? DXGI_FORMAT_R32_UINT : ResolveSrvCompatibleFormat(desc.Format);
    HRESULT hr = AcquireComputeBindingLocked(
        nativeDevice, recordingLifetime, pso.Get(), source, inputFormat,
        scratch.texture.Get(), outputFormat, nullptr, binding);
    if (FAILED(hr)) return hr;

    const pc_compat::ExternalPassResourceBinding sourceBinding{
        source, 0u, readState, sourceState, FALSE,
    };
    if (resourceScope) {
        hr = resourceScope->BeginExternalPassResources(1u, &sourceBinding);
        if (FAILED(hr)) return hr;
    }

    std::array<D3D12_RESOURCE_BARRIER, 2u> barriers{};
    UINT count = 1u;
    barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[0].Transition = {scratch.texture.Get(), 0u, readState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    if (!resourceScope && !IsD3D12StateComputeReadable(sourceState)) {
        barriers[count].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barriers[count++].Transition = {source, 0u, sourceState, readState};
    }
    cmdList->ResourceBarrier(count, barriers.data());

    ID3D12DescriptorHeap* heaps[] = {binding->Heap()};
    const UINT constants[] = {width, height};
    cmdList->SetDescriptorHeaps(1u, heaps);
    cmdList->SetComputeRootSignature(computeRootSig.Get());
    cmdList->SetPipelineState(pso.Get());
    cmdList->SetComputeRoot32BitConstants(0u, _countof(constants), constants, 0u);
    cmdList->SetComputeRootDescriptorTable(1u, binding->GpuStart(fallbackDescInc));
    cmdList->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1u);

    // The UAV-to-SRV transition makes the unpack visible to the SDK dispatch.
    for (UINT i = 0; i != count; ++i) {
        std::swap(barriers[i].Transition.StateBefore, barriers[i].Transition.StateAfter);
    }
    cmdList->ResourceBarrier(count, barriers.data());
    return resourceScope ? resourceScope->EndExternalPassResources() : S_OK;
}

} // namespace pc_compat::ffx_xbox
