#if !defined(PC_COMPAT_ENABLE_EXEC_MASKED_UAV)
#error This is an explicit private production-path candidate object, never default.
#endif

#include "exec_masked_uav_binding.h"
#include "translated/exec_masked_uav_pipeline.h"

// Single opt-in replacement for the ordinary command-list core object. This keeps
// the real selected named ABI thunks (including their dirty/restore semantics)
// local without creating an export or using a manually indexed vtable.
// Do not link this and another copy of the command-list core.
#include "core/d3d12_xs_cmdlist_core.cpp"

#include <cstring>
#include <limits>
#include <new>
#include <utility>

namespace pc_compat::d3d12_internal::owned_exec_masked_uav_binding {
namespace {
using Microsoft::WRL::ComPtr;
using translated_shader_cache::owned_wave64_exec::Pipeline;

constexpr UINT64 kUploadBytes = kInputBytes + kPhysicalBytes;
constexpr D3D12_RESOURCE_FLAGS kUav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
constexpr D3D12_RESOURCE_FLAGS kNone = D3D12_RESOURCE_FLAG_NONE;
constexpr auto kCommon = D3D12_RESOURCE_STATE_COMMON;
constexpr auto kCopyDest = D3D12_RESOURCE_STATE_COPY_DEST;
constexpr auto kCopySource = D3D12_RESOURCE_STATE_COPY_SOURCE;
constexpr auto kShaderRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr auto kShaderWrite = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
constexpr std::uint8_t kGuardValue = 0xA5;
static_assert(kInputBytes == 8u + 64u * 4u && kOutputBytes == 2u * 64u * 4u);
static_assert(kGuardBytes % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT == 0u);

HRESULT Failure(HRESULT hr) noexcept { return FAILED(hr) ? hr : E_FAIL; }

bool SameNativeDevice(ID3D12DeviceChild& child, IUnknown* controllingIdentity) noexcept {
    ComPtr<ID3D12Device> owner;
    ComPtr<IUnknown> identity;
    return child.GetDevice(IID_PPV_ARGS(owner.GetAddressOf())) == S_OK && owner &&
           owner.As(&identity) == S_OK && identity.Get() == controllingIdentity;
}

D3D12_HEAP_PROPERTIES Heap(D3D12_HEAP_TYPE type) noexcept {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = type;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1u;
    return heap;
}

D3D12_RESOURCE_DESC Buffer(UINT64 bytes, D3D12_RESOURCE_FLAGS flags) noexcept {
    D3D12_RESOURCE_DESC result{};
    result.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    result.Width = bytes;
    result.Height = 1u;
    result.DepthOrArraySize = 1u;
    result.MipLevels = 1u;
    result.SampleDesc.Count = 1u;
    result.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    result.Flags = flags;
    return result;
}

bool ExactBuffer(ID3D12Resource& native, IUnknown* device, UINT64 bytes,
                 D3D12_HEAP_TYPE heapType, D3D12_RESOURCE_FLAGS required) noexcept {
    const auto desc = native.GetDesc();
    const auto allowed = heapType == D3D12_HEAP_TYPE_DEFAULT ? kUav : kNone;
    const auto flags = static_cast<UINT>(desc.Flags);
    D3D12_HEAP_PROPERTIES heap{};
    return desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && desc.Width == bytes &&
           desc.Height == 1u && desc.DepthOrArraySize == 1u && desc.MipLevels == 1u &&
           desc.Format == DXGI_FORMAT_UNKNOWN && desc.Layout == D3D12_TEXTURE_LAYOUT_ROW_MAJOR &&
           desc.SampleDesc.Count == 1u && desc.SampleDesc.Quality == 0u &&
           (flags & ~static_cast<UINT>(allowed)) == 0u &&
           (flags & static_cast<UINT>(required)) == static_cast<UINT>(required) &&
           native.GetHeapProperties(&heap, nullptr) == S_OK && heap.Type == heapType &&
           SameNativeDevice(native, device);
}

HRESULT CreateDefault(ScarlettDevice& device, IUnknown* identity, UINT64 bytes,
                      D3D12_RESOURCE_FLAGS flags, ComPtr<ID3D12Resource>& owned) {
    const auto heap = Heap(D3D12_HEAP_TYPE_DEFAULT);
    const auto desc = Buffer(bytes, flags);
    // The ordinary no-title committed DEFAULT buffer path actually starts in COMMON.
    const HRESULT hr = ScarlettDevice::CreateCommittedResourceX(
        &device, &heap, D3D12_HEAP_FLAG_NONE, &desc, kCommon, nullptr, nullptr,
        0u, nullptr, IID_PPV_ARGS(owned.GetAddressOf()));
    if (hr != S_OK || !owned) return Failure(hr);
    auto* native = ScarlettResource::Unwrap(owned.Get());
    return ScarlettResource::TryFromResource(owned.Get()) && native && native != owned.Get() &&
           ExactBuffer(*native, identity, bytes, D3D12_HEAP_TYPE_DEFAULT, flags) ? S_OK : E_FAIL;
}

bool ExactRange(ScarlettDevice& device, ID3D12Resource& wrapper, UINT64 base,
                UINT64 offset, UINT64 required) noexcept {
    // Caller checks nonzero addresses and bounded base+offset first. The real
    // wrapper's GetGPUVirtualAddress already naturally enrolled its allocation.
    auto* native = ScarlettResource::Unwrap(&wrapper);
    ScarlettResourceAddressRegistry::ResolveOptions opts{};
    opts.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    opts.includeProxy = false;
    ScarlettResourceAddressRegistry::ResolvedEntry actual{};
    return native && native != &wrapper && native->GetGPUVirtualAddress() == base &&
           device.resourceRegistry->ResolveAny(base + offset, actual, opts) &&
           actual.native.Get() == native && actual.token != 0u && !actual.isProjectedBuffer &&
           actual.baseAddress == base && actual.nativeBaseOffset == 0u && actual.offset == offset &&
           actual.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
           offset <= actual.desc.Width && required <= actual.desc.Width - offset &&
           offset <= actual.backingBytes && required <= actual.backingBytes - offset;
}

HRESULT MakeUpload(ID3D12Device& device, IUnknown* identity,
                   std::span<const std::uint8_t> input,
                   std::span<const std::uint8_t> initial,
                   ComPtr<ID3D12Resource>& upload) noexcept {
    const auto heap = Heap(D3D12_HEAP_TYPE_UPLOAD);
    const auto desc = Buffer(kUploadBytes, kNone);
    HRESULT hr = device.CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
        nullptr, IID_PPV_ARGS(upload.GetAddressOf()));
    if (hr != S_OK || !upload) return Failure(hr);
    if (!ExactBuffer(*upload.Get(), identity, kUploadBytes, D3D12_HEAP_TYPE_UPLOAD, kNone))
        return E_FAIL;
    const D3D12_RANGE noRead{0u, 0u};
    void* data = nullptr;
    hr = upload->Map(0u, &noRead, &data);
    if (hr != S_OK || !data) return Failure(hr);
    auto* bytes = static_cast<std::uint8_t*>(data);
    std::memcpy(bytes, input.data(), kInputBytes);
    bytes += kInputBytes;
    std::memset(bytes, kGuardValue, kGuardBytes);
    std::memcpy(bytes + kGuardBytes, initial.data(), kOutputBytes);
    std::memset(bytes + kGuardBytes + kOutputBytes, kGuardValue, kGuardBytes);
    const D3D12_RANGE written{0u, kUploadBytes};
    upload->Unmap(0u, &written);
    return S_OK;
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource,
                                  D3D12_RESOURCE_STATES before,
                                  D3D12_RESOURCE_STATES after) noexcept {
    D3D12_RESOURCE_BARRIER result{};
    result.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    result.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    return result;
}

HRESULT RejectRecording(ScarlettCommandList& list, HRESULT hr) noexcept {
    if (list.recordingStatus != S_OK) return Failure(list.recordingStatus);
    list.RecordFailure("OwnedExecMaskedUav", 0x70u, _ReturnAddress(), Failure(hr));
    return Failure(hr);
}
} // namespace

HRESULT RecordOwnedExecMaskedUav(
    ScarlettDevice& device, ScarlettCommandList& list, const Pipeline& pipeline,
    const std::array<std::uint32_t, 2>& entryExec, std::span<const std::uint8_t> input,
    std::span<const std::uint8_t> initialOutput, ComPtr<ID3D12Resource>& copySource) noexcept {
    bool recordingStarted = false;
    try {
        if (copySource || input.size() != kInputBytes || initialOutput.size() != kOutputBytes ||
            !input.data() || !initialOutput.data()) return E_INVALIDARG;
        if (!pipeline.BelongsTo(device) || !pipeline.Provenance() ||
            !pipeline.Root() || !pipeline.WrappedPso() || !device.desktop || !list.desktop ||
            !device.resourceRegistry || !device.computeRegistry || !device.pipelineRegistry ||
            !device.rootSignatureCatalog || list.closed || list.recordingStatus != S_OK ||
            !list.standardView || list.recentOpTotal != 0u ||
            list.titleListType != D3D12_COMMAND_LIST_TYPE_DIRECT ||
            static_cast<const void*>(list.guestDevice.Get()) != &device ||
            list.resourceRegistry.get() != device.resourceRegistry.get() ||
            list.computeRegistry.get() != device.computeRegistry.get() ||
            list.pipelineRegistry.get() != device.pipelineRegistry.get() ||
            list.rootSignatureCatalog.get() != device.rootSignatureCatalog.get() ||
            list.stream.Prefix().vtable != GetScarlettCommandListVTable(true, true, true)) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        // New ordinary lists may not have allocated side state; they start unpredicated.
        const auto* side = cmdlist_core_detail::FindSideState(&list);
        if (side && side->predicationBuffer) return DXGI_ERROR_UNSUPPORTED;

        ComPtr<IUnknown> identity;
        auto& nativeDevice = *device.desktop.Get();
        HRESULT hr = device.desktop.As(&identity);
        auto* const root = pipeline.Root();
        auto* const pso = pipeline.WrappedPso();
        if (hr != S_OK || !identity || !SameNativeDevice(*list.desktop.Get(), identity.Get()) ||
            !SameNativeDevice(*root, identity.Get()) || !SameNativeDevice(*pso, identity.Get())) return Failure(hr);
        const auto rootEntry = device.rootSignatureCatalog->Find(root);
        const auto psoEntry = device.computeRegistry->Find(pso);
        if (!rootEntry || rootEntry->root.Get() != root || !psoEntry || !psoEntry->pipeline ||
            psoEntry->root.Get() != root || psoEntry->creationSlot != 0x1f0u ||
            psoEntry->disposition != ComputeTranslationDisposition::NativeDesktopPassthrough ||
            psoEntry->pendingTranslation || psoEntry->unavailableTranslation || psoEntry->dropOnly ||
            psoEntry->hasSynthesizedRoot || psoEntry->translatedRoot || psoEntry->translatedPlan) {
            return DXGI_ERROR_UNSUPPORTED;
        }

        ComPtr<ID3D12Resource> t0, u0, upload;
        hr = CreateDefault(device, identity.Get(), kInputBytes, kNone, t0);
        if (hr != S_OK) return hr;
        hr = CreateDefault(device, identity.Get(), kPhysicalBytes, kUav, u0);
        if (hr != S_OK) return hr;
        const auto t0Va = t0->GetGPUVirtualAddress();
        const auto outBase = u0->GetGPUVirtualAddress();
        constexpr auto kLimit = (std::numeric_limits<UINT64>::max)();
        constexpr auto kAlignment = D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT;
        if (!t0Va || !outBase || t0Va % kAlignment || outBase % kAlignment ||
            t0Va > kLimit - kInputBytes || outBase > kLimit - kPhysicalBytes ||
            (t0Va < outBase + kPhysicalBytes && outBase < t0Va + kInputBytes) ||
            ScarlettResource::Unwrap(t0.Get()) == ScarlettResource::Unwrap(u0.Get()) ||
            !ExactRange(device, *t0.Get(), t0Va, 0u, kInputBytes) ||
            !ExactRange(device, *u0.Get(), outBase, kGuardBytes, kOutputBytes + kGuardBytes)) return E_FAIL;

        hr = MakeUpload(nativeDevice, identity.Get(), input, initialOutput, upload);
        if (hr != S_OK) return hr;

        // The actual copy/barrier paths retain their real resources in the existing
        // list generation. This path opens no queue, fence, registry or readback.
        const D3D12_RESOURCE_BARRIER prepare[] = {
            Transition(t0.Get(), kCommon, kCopyDest), Transition(u0.Get(), kCommon, kCopyDest)
        };
        recordingStarted = true;
        (void)VTableLegacyResourceBarrierX(&list, 2u, prepare);
        ScarlettCommandList::CopyBufferRegionX(&list, t0.Get(), 0u, upload.Get(), 0u, kInputBytes);
        ScarlettCommandList::CopyBufferRegionX(&list, u0.Get(), 0u, upload.Get(), kInputBytes, kPhysicalBytes);
        const D3D12_RESOURCE_BARRIER ready[] = {
            Transition(t0.Get(), kCopyDest, kShaderRead), Transition(u0.Get(), kCopyDest, kShaderWrite)
        };
        (void)VTableLegacyResourceBarrierX(&list, 2u, ready);
        if (list.recordingStatus != S_OK) return Failure(list.recordingStatus);

        const auto outputVa = outBase + kGuardBytes;
        VTableSetGraphicsPipelineX(&list, pso);
        VTableSetComputeRootSignatureX(&list, root);
        VTableSetComputeRoot32BitConstantsX(&list, 0u, 2u, entryExec.data(), 0u);
        VTableSetComputeRootSrvX(&list, 1u, t0Va);
        VTableSetComputeRootUavX(&list, 2u, outputVa);

        const auto& active = list.computeRecording;
        const auto boundIn = active.GetStagedRootDescriptor(1u);
        const auto boundOut = active.GetStagedRootDescriptor(2u);
        const UINT32* words = nullptr;
        UINT count = 0u;
        if (list.recordingStatus != S_OK || !list.lastPipelineWasCompute ||
            active.ActiveTitlePso() != pso || active.ActivePso().get() != psoEntry.get() ||
            active.ActiveTitleRoot() != root || active.ActiveRoot().get() != rootEntry.get() ||
            !active.TryGetStagedConstantsPadded(0u, words, count) || !words || count < 2u ||
            words[0] != entryExec[0] || words[1] != entryExec[1] ||
            !boundIn.bound || boundIn.type != D3D12_ROOT_PARAMETER_TYPE_SRV || boundIn.titleVa != t0Va ||
            !boundOut.bound || boundOut.type != D3D12_ROOT_PARAMETER_TYPE_UAV || boundOut.titleVa != outputVa) {
            return RejectRecording(list, E_FAIL);
        }

        const UINT32 observed = list.recentOpTotal;
        VTableDispatchX(&list, 1u, 1u, 1u);
        if (list.recordingStatus != S_OK || list.recentOpTotal - observed != 1u)
            return RejectRecording(list, E_FAIL);
        const auto consume = Transition(u0.Get(), kShaderWrite, kCopySource);
        (void)VTableLegacyResourceBarrierX(&list, 1u, &consume);
        if (list.recordingStatus != S_OK) return Failure(list.recordingStatus);
        copySource = std::move(u0);
        return S_OK;
    } catch (const std::bad_alloc&) {
      return recordingStarted ? RejectRecording(list, E_OUTOFMEMORY) : E_OUTOFMEMORY;
    } catch (...) {
      return recordingStarted ? RejectRecording(list, E_FAIL) : E_FAIL;
    }
}

} // namespace pc_compat::d3d12_internal::owned_exec_masked_uav_binding
