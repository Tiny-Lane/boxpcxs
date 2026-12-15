#include "../../common/title_hooks_abi.h"
#include "d3d12_xs_internal.h"
#include "cmdlist_telemetry.h"
#include "gpu_pass_profiler.h"
#include "binding/binding_internal.h"
#include "binding/cmdlist_binding_internal.h"
#include "binding/native_view_access.h"
#include "binding/pre_resolved_binding.h"
#include "binding/compute_pso_demand.h"
#include "binding/uav_shadow_copy.h"
#include "cmdlist/cmdlist_core_internal.h"
#include "device/device_internal.h"
#include "translated_gfx/direct_bindless_shadow_sync.h"
#include "translated_gfx/translated_gfx_internal.h"
#include "../translated/compute_resource_access.h"
#include "../translated/translated_runtime_helpers.h"
#include "uma/uma_buffer_refresh.h"
#include "../memory/scarlett_mapped_identity.h"
#include "../memory/scarlett_texture_readback.h"
#include "../memory/scarlett_translated_page_directory.h"
#include "../memory/scarlett_writable_buffer_publication.h"
#include "../hwrt/scarlett_hwrt.h"
#include "../uma_upload/uma_upload_memory.h"
#include "../scarlett_gpu_written_tracker.h"
#include "../scarlett_present_capture.h"
#include "../scarlett_sync_diagnostics.h"
#include "../../common/reserve_for_append.h"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <shared_mutex>
#include <unordered_map>

namespace pc_compat::d3d12_internal {

void AddComputeTblUmaSubTicks(UINT64 texTicks, UINT64 bufTicks) noexcept;

namespace binding_detail {
void FormatComputeShaderHash32(
    const scarlett_compute::ComputePipelineRegistry::Entry* pso, char (&outHex)[33]) noexcept;
}

void FormatDemandedComputeFailureDetails(
    HRESULT resolveHr, const void* titlePso, const scarlett_compute::ComputePipelineRegistry::Entry* pso,
    char (&details)[192]) noexcept
{
    char sourceSha[65] = "unknown";
    const auto* source = pso && pso->translatedPlan ? &pso->translatedPlan->sourceSha256 : nullptr;
    if (source && std::any_of(source->begin(), source->end(), [](auto byte) { return byte != 0u; })) {
        device_detail::FormatSha256HexLower(source->data(), sourceSha);
    }
    char containerHash[33]{};
    binding_detail::FormatComputeShaderHash32(pso, containerHash);
    std::snprintf(details, sizeof(details),
                  "resolveHr=0x%08lX computeTitlePso=%p csSourceSha256=%s csContainerHash128=%s",
                  static_cast<DWORD>(resolveHr), const_cast<void*>(titlePso), sourceSha, containerHash);
}

using namespace binding_detail;
using namespace cmdlist_binding_detail;

namespace {

// A failed recording may release its active objects. Keep direct and
// indirect validation failures attributable to the same guest bindings.
void FormatNativeBindingFailure(
    const scarlett_compute::ComputeCommandRecording& recording,
    const scarlett_compute::ComputeCommandRecording::DispatchReport& report,
    char (&details)[224]) noexcept
{
    std::snprintf(details,sizeof(details),"%s computeTitlePso=%p root=%p param=%u",
                  report.reason,recording.ActiveTitlePso(),
                  recording.ActiveTitleRoot(),report.failedParamIndex);
}

void CaptureComputeProbeTargets(ScarlettCommandList& list,
                                const ScarlettPassProbeCapture::ShaderDigest& digest,
                                std::span<const TextureViewAccess> views) noexcept
try {
    using Probe = ScarlettPassProbeCapture;
    if (views.empty() || !list.activePassShared || !list.cachedDesktopDevice ||
        !list.textureStates.HasTrackedResources() || !Probe::WantsComputeTargets()) return;
    const auto frame = list.activePassShared->NextCaptureFrame();
    if (!Probe::IsTarget3dFrame(frame.scene) || !Probe::MatchesComputeShader(digest)) return;
    UINT64 shader = 0ull;
    std::memcpy(&shader, digest.data(), sizeof(shader));
    // Keep actual resolved SRV/UAV identities even when the resource cannot
    // be read back within the bounded capture budget.
    UINT bindingCount = 0u;
    for (const auto& view : views) {
        if (!view.resource) continue;
        if (bindingCount++ >= 64u) break;
        ScarlettResourceAddressRegistry::SpanMetadata meta{};
        if (list.resourceRegistry) (void)list.resourceRegistry->TryPeekByNativeMetadata(view.resource.Get(), meta);
        sync_diag::Note(sync_diag::ProbeComputeBinding, sync_diag::Ptr(list.desktop.Get()),
            list.recordingGeneration, shader, sync_diag::Ptr(view.resource.Get()), meta.token,
            UINT64(view.firstMip) | (UINT64(view.firstSlice) << 32u),
            UINT64(view.firstW) | (UINT64(view.write) << 32u) | (UINT64(view.plane) << 40u));
    }
    bool sampledSmall = false, sampledVolume = false;
    for (const auto& view : views) {
        ID3D12Resource* const resource = view.resource.Get();
        if (!view.write || !resource || view.plane != 0u || !list.textureStates.IsTracked(resource)) continue;
        const auto desc = resource->GetDesc();
        const bool volume = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        if ((!volume && desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) || view.firstMip >= 32u) continue;
        auto& sampled = volume ? sampledVolume : sampledSmall;
        // Permit a full-size selected 2D irradiance target, still limited
        // by RecordOneTarget's byte cap and two per-kind slots.
        const UINT maxEdge = volume ? 512u : 2048u;
        if (sampled || (desc.Width >> view.firstMip) > maxEdge || (desc.Height >> view.firstMip) > maxEdge) continue;
        const DXGI_FORMAT format = view.uavFormat == DXGI_FORMAT_UNKNOWN ? desc.Format : view.uavFormat;
        if (!Probe::IsSupportedProbeFormat(format) || format == DXGI_FORMAT_R32_TYPELESS) continue;
        const UINT subresource = view.firstMip + view.firstSlice * desc.MipLevels;
        // This is an exact subresource prepared in the current dispatch's
        // texture tracker. Never assume a resting state for shadow/opaque UAVs.
        if (list.textureStates.Lookup(resource, subresource) != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) continue;
        ScarlettResourceAddressRegistry::SpanMetadata meta{};
        if (list.resourceRegistry) (void)list.resourceRegistry->TryPeekByNativeMetadata(resource, meta);
        const UINT64 epoch = GpuWrittenResourceTracker::Instance().QueryWriteEpoch(resource);
        // Ensure the submission lease has space before recording commands that
        // reference the readback, so allocation failure cannot drop it in flight.
        if (list.gbufferDrawBeforeLeases.size() == list.gbufferDrawBeforeLeases.capacity()) {
            list.gbufferDrawBeforeLeases.reserve(list.gbufferDrawBeforeLeases.size() + 1u);
        }
        if (auto lease = Probe::TryRecordComputeTarget(*list.cachedDesktopDevice.Get(), *list.desktop.Get(),
                frame, *resource, format, subresource, view.firstW, volume, meta.token, epoch, shader,
                &digest, list.recentOpTotal)) {
            list.gbufferDrawBeforeLeases.push_back(std::move(lease));
            sampled = true;
        }
        if (sampledSmall && sampledVolume) break;
    }
} catch (...) {
    // A diagnostic allocation failure must not fail the title dispatch.
}

// One copy exists per changed TLAS/heap identity in the recording. Its address
// map is immutable, while t251 still follows the title descriptor updates.
bool ResolveDynamicTlasMap(ScarlettCommandList& list, OptComputeListState& state,
    ID3D12Device* device, bool withTrianglePositions, D3D12_GPU_VIRTUAL_ADDRESS& out) noexcept
try {
    namespace cache = pc_compat::translated_shader_cache;
    const auto* const descriptors = list.descriptors.get();
    out = 0ull;
    if (!device || !descriptors || !state.viewHeap) return false;

    const UINT64 generation = hwrt::CurrentTlasMapGeneration();
    const UINT64 ownerEpoch = list.resourceRegistry ? list.resourceRegistry->BufferMutationEpoch() : 0ull;
    UINT64 mapping = 0ull;
    const bool mappingStable = mapped_identity::TryGetStableMappingGeneration(mapping);
    if (!mappingStable && GetModuleHandleW(L"xmem.dll")) return false;
    if (state.dynamicTlasHeap == state.viewHeap && state.dynamicTlasMapVa &&
        (!withTrianglePositions || state.dynamicTlasContainsGeometry) &&
        state.dynamicTlasGeneration == generation && state.dynamicTlasMapping == mapping &&
        state.dynamicTlasOwnerEpoch == ownerEpoch) {
        out = state.dynamicTlasMapVa;
        return true;
    }

    struct Entry {
        UINT64 titleVa;
        UINT tlasIndex;
        UINT instancesIndex;
        UINT geometryBase;
        UINT reserved[3];
    };
    static_assert(sizeof(Entry) == 32u);
    struct Header {
        UINT count;
        UINT viewSlots;
        UINT reserved[2];
    };
    static_assert(sizeof(Header) == 16u);

    std::vector<hwrt::DynamicTlasBinding> snapshot;
    if (!hwrt::SnapshotDynamicTlasBindings(device, snapshot) ||
        snapshot.size() > (UINT_MAX - sizeof(Header)) / sizeof(Entry) - 1u) return false;
    std::vector<Entry> entries(1u);
    entries.reserve(snapshot.size() + 1u);
    std::vector<D3D12_GPU_VIRTUAL_ADDRESS> tlasAddresses;
    std::vector<hwrt::NativeBlasGeometryView> rawViews(1u);
    D3D12_GPU_VIRTUAL_ADDRESS empty = 0ull;
    auto& recording = list.computeRecording;
    if (!hwrt::ResolveTlasForShaderBind(device, 0ull, recording, empty)) return false;
    tlasAddresses.push_back(empty);
    // Multiple title aliases may name one native TLAS. Publish its AS and
    // sidecar descriptors once, and keep every distinct title key.
    std::unordered_map<IUnknown*, Entry> nativeEntries;
    // Reuse the contiguous BLAS descriptor range for TLASes which share
    // one immutable BLAS dependency snapshot.
    std::unordered_map<const hwrt::NativeBlasGeometryView*, UINT> sharedGeometry;
    for (const auto& row : snapshot) {
        const auto& binding = row.binding;
        auto [native, inserted] = nativeEntries.try_emplace(row.version.Get(), Entry{});
        auto& entry = native->second;
        if (inserted) {
            if (!recording.RetainExternalObject(row.version.Get())) return false;
            entry.tlasIndex = static_cast<UINT>(tlasAddresses.size());
            tlasAddresses.push_back(binding.gpuVa);
            if (withTrianglePositions && binding.triangleInstances.resource) {
                if (rawViews.size() >= UINT_MAX) return false;
                entry.instancesIndex = static_cast<UINT>(rawViews.size());
                rawViews.push_back(binding.triangleInstances);
                if (!binding.triangleBlases.empty()) {
                    const auto [base, newRange] = sharedGeometry.try_emplace(
                        binding.triangleBlases.data(), static_cast<UINT>(rawViews.size()));
                    entry.geometryBase = base->second;
                    if (newRange) {
                        if (binding.triangleBlases.size() > UINT_MAX - rawViews.size()) return false;
                        rawViews.insert(rawViews.end(), binding.triangleBlases.begin(), binding.triangleBlases.end());
                    }
                }
            }
        }
        auto alias = entry;
        alias.titleVa = row.titleVa;
        entries.push_back(alias);
    }
    // A changed map cannot mix independently observed AS versions.
    UINT64 currentMapping = 0ull;
    if (generation != hwrt::CurrentTlasMapGeneration() ||
        (mappingStable && (!mapped_identity::TryGetStableMappingGeneration(currentMapping) ||
                           currentMapping != mapping)) ||
        (list.resourceRegistry && list.resourceRegistry->BufferMutationEpoch() != ownerEpoch)) return false;

    auto tlasLease = descriptors->LeaseHwRtTlasViews(state.viewHeap, tlasAddresses);
    auto rawLease = withTrianglePositions
        ? descriptors->LeaseHwRtGeometryViews(state.viewHeap, rawViews)
        : ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease>{};
    if (!tlasLease || (withTrianglePositions && !rawLease)) return false;
    const UINT rawBase = rawLease ? rawLease->BaseIndex() : 0u;
    for (auto& entry : entries) {
        entry.tlasIndex += tlasLease->BaseIndex();
        entry.instancesIndex += rawBase;
        entry.geometryBase += rawBase;
    }

    const Header header{static_cast<UINT>(entries.size() - 1u),
        (std::min)(state.viewHeapNumDescriptors, cache::kViewAddressTableEntries), {}};
    const SIZE_T bytes = sizeof(header) + entries.size() * sizeof(Entry);
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    heap.CreationNodeMask = 1u;
    heap.VisibleNodeMask = 1u;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1u;
    desc.DepthOrArraySize = 1u;
    desc.MipLevels = 1u;
    desc.SampleDesc.Count = 1u;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> buffer;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(buffer.GetAddressOf())))) return false;
    std::byte* dst = nullptr;
    const D3D12_RANGE noRead{};
    if (FAILED(buffer->Map(0u, &noRead, reinterpret_cast<void**>(&dst))) || !dst) return false;
    std::memcpy(dst, &header, sizeof(header));
    std::memcpy(dst + sizeof(header), entries.data(), entries.size() * sizeof(Entry));
    const D3D12_RANGE written{0u, bytes};
    buffer->Unmap(0u, &written);
    const auto gpuVa = buffer->GetGPUVirtualAddress();
    if (!gpuVa || !recording.RetainExternalObject(tlasLease.Get()) ||
        (rawLease && !recording.RetainExternalObject(rawLease.Get())) ||
        !recording.RetainExternalObject(buffer.Get())) return false;

    state.dynamicTlasHeap = state.viewHeap;
    state.dynamicTlasMapVa = gpuVa;
    state.dynamicTlasContainsGeometry = withTrianglePositions;
    state.dynamicTlasGeneration = generation;
    state.dynamicTlasMapping = mapping;
    state.dynamicTlasOwnerEpoch = ownerEpoch;
    out = gpuVa;
    return true;
} catch (...) {
    return false;
}

// Publication uses a unified internal dimension while a mirror inspection
// returns a D3D12 SRV dimension. Compare the exact same kind in both paths.
struct NativeTextureSrv {
    TextureViewDimension published;
    D3D12_SRV_DIMENSION mirror;
};
static constexpr NativeTextureSrv NativeSrvShape(translated_shader_cache::NativeView::Kind kind) noexcept
{
    using Kind=translated_shader_cache::NativeView::Kind;
    switch (kind) {
    case Kind::Texture1D: return {TextureViewDimension::Texture1D,D3D12_SRV_DIMENSION_TEXTURE1D};
    case Kind::Texture2D: return {TextureViewDimension::Texture2D,D3D12_SRV_DIMENSION_TEXTURE2D};
    case Kind::Texture3D: return {TextureViewDimension::Texture3D,D3D12_SRV_DIMENSION_TEXTURE3D};
    case Kind::TextureCube: return {TextureViewDimension::TextureCube,D3D12_SRV_DIMENSION_TEXTURECUBE};
    case Kind::Texture2DArray: return {TextureViewDimension::Texture2DArray,D3D12_SRV_DIMENSION_TEXTURE2DARRAY};
    default: return {TextureViewDimension::Unknown,D3D12_SRV_DIMENSION_UNKNOWN};
    }
}

// FORMAT uses element addressing. FSSM's typed-buffer entry does not
// encode the DXGI component width. Validate the published byte stride
// against the actual format and the arity against the consuming opcode.
static bool FloatBufferFormat(DXGI_FORMAT format, UINT stride, UINT channels) noexcept
{
    const UINT width=srv_backing::TypedBufferElementBytes(format);
    if (!width || stride!=width) return false;
    switch (format) {
    case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R16_SNORM:
        return channels==1;
    case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8_SNORM:
        return channels==2;
    case DXGI_FORMAT_R32G32B32_FLOAT: case DXGI_FORMAT_R11G11B10_FLOAT:
        return channels==3;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return channels==4;
    default: return false;
    }
}

// One snapshot feeds page preparation and both user-data packers. A
// required node address must never use the nullable legacy view fallback.
struct GuestBvhBindings {
    struct Entry {
        UINT slot, dword;
        UINT64 va, bytes, offset;
        ComPtr<ID3D12Resource> resource;
        bool checked = false;
    };
    std::vector<Entry> entries;

    Entry* Find(UINT slot, UINT dword) noexcept
    {
        for (auto& e:entries) if (e.slot==slot && e.dword==dword) return &e;
        return nullptr;
    }

    bool Aliases(ID3D12Resource* resource) const noexcept
    {
        return std::any_of(entries.begin(),entries.end(),[&](const auto& e) { return e.resource.Get()==resource; });
    }

    static bool Resolve(void* context, uint8_t slot, uint32_t dword, uint64_t& va) noexcept
    {
        auto* entry=static_cast<GuestBvhBindings*>(context)->Find(slot,dword);
        if (!entry) return false;
        va=entry->va;
        return true;
    }

    bool Capture(ScarlettCommandList& list, const translated_shader_cache::TranslatedComputePlan& plan) noexcept
    try {
        using namespace translated_shader_cache;
        if (!list.resourceRegistry || !plan.memory.HasDirectory() || !plan.memory.HasFaults() ||
            !plan.memory.usesMemoryBaseUserData || !plan.memory.usesViewAddressUserData) return false;
        for (const auto& view:plan.nativeViews) {
            if (!view.guestAddress) continue;
            const auto table=list.computeRecording.GetStagedTable(view.table);
            const UINT dword=UINT(view.ordinal)*8u;
            if (view.kind!=NativeView::Kind::Bvh || !table.bound || Find(view.table,dword) ||
                table.titleHandle>UINTPTR_MAX-UINT64{dword}*4-sizeof(ScarlettDescriptorBridge::CpuMirrorToken))
                return false;
            UINT64 va=0, bytes=0;
            bool uav=false;
            ScarlettResourceAddressRegistry::ResolvedEntry binding{};
            if (!ResolveTableViewTitleVaFromHandle(&list,table.titleHandle,dword,va,&uav,&bytes) ||
                !va || uav || (va&63) || !bytes || bytes<view.bytes ||
                !list.resourceRegistry->ResolveAny(va,binding,D3D12_RESOURCE_DIMENSION_BUFFER) ||
                !binding.native || binding.desc.Dimension!=D3D12_RESOURCE_DIMENSION_BUFFER ||
                (binding.desc.Flags&D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE) ||
                binding.offset>binding.backingBytes || bytes>binding.backingBytes-binding.offset ||
                binding.nativeBaseOffset>UINT64_MAX-binding.offset) return false;
            entries.push_back({view.table,dword,va,bytes,binding.nativeBaseOffset+binding.offset,binding.native});
        }
        return !entries.empty();
    } catch (...) {
        return false;
    }
};

// A table argument can span hundreds of descriptors. Validate only the
// physical slots referenced by this shader, against this recording's lease.
// A published UAV already provides the format, resource and original stride.
bool MatchesNativeViewsImpl(
    std::span<const translated_shader_cache::NativeView> views, UINT slot, UINT count,
    const ScarlettDescriptorBridge& bridge, const ScarlettDescriptorBridge::DynamicTableLease* lease,
    UINT64 handle, ID3D12DescriptorHeap* visible, std::span<uint32_t> viewMask,
    std::vector<NativeUavBinding>* uavs,
    std::vector<NativeBufferSrvBinding>* bufferSrvs, GuestBvhBindings* guest) noexcept
{
    using Kind = translated_shader_cache::NativeView::Kind;
    using Token = ScarlettDescriptorBridge::CpuMirrorToken;
    if (handle < 0x10000ull || UINT64{count}*sizeof(Token)>UINTPTR_MAX-handle) return false;
    std::vector<ScarlettDescriptorBridge::UavShadowEntry> directShadows;
    bool matched=false;
    for (size_t viewIndex=0;viewIndex<views.size();++viewIndex) {
        const auto& view=views[viewIndex];
        if (view.table!=slot) continue;
        matched=true;
        if (!ValidNativeAtomicView(view) || (view.guestAddress && (!guest || view.kind!=Kind::Bvh))) return false;
        const UINT i=view.ordinal;
        if (i>=count) return false;
        const auto address=handle+i*sizeof(Token);
        ComPtr<ID3D12Resource> resource;
        Token token{};
        const bool bufferSrv=view.kind==Kind::Structured || view.kind==Kind::UintSrv || view.kind==Kind::Bvh;
        const auto texture=NativeSrvShape(view.kind);
        const bool textureSrv=texture.published!=TextureViewDimension::Unknown;
        if ((view.kind==Kind::Constants || bufferSrv || textureSrv) &&
            !binding_detail::CopyTitleTableBytes(&token,reinterpret_cast<const void*>(address),sizeof(token)))
            return false;
        if (view.kind == Kind::Constants) {
            if (!ScarlettDescriptorBridge::CbvMirrorCovers(token,view.bytes)) return false;
        } else if (bufferSrv) {
            // Preserve the original element size even though the physical
            // SRV is raw. Lazy slots carry the stride on the resolved token.
            auto resolved = token;
            if (ScarlettDescriptorBridge::IsPendingRawToken(token) &&
                !bridge.ResolvePendingRawTokenForExternal(token, resolved)) return false;
            D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
            if (bridge.InspectCpuMirrorBufferSrvEx(resolved, desc, resource) !=
                    ScarlettDescriptorBridge::BufferSrvInspectStatus::ResolvedBuffer ||
                !resource || desc.ViewDimension != D3D12_SRV_DIMENSION_BUFFER) return false;
            // A native TLAS has opaque contents. Software traversal can
            // only consume guest nodes in complete 64-byte units. Keep
            // GetDimensions and every byte offset representable in uint.
            if (view.kind==Kind::Bvh &&
                (view.stride!=1 || view.bytes<64 || (desc.Buffer.FirstElement&15) ||
                 (desc.Buffer.NumElements&15) || desc.Buffer.NumElements>UINT_MAX/4 ||
                 desc.Shader4ComponentMapping!=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING)) return false;
            // A DwordSrv slot consumed both ways carries one Structured
            // and one UintSrv entry for the same ordinal. The typed entry
            // is checked against the primary descriptor below; the RAW
            // entry is checked against its derived twin descriptor, never
            // against the primary format.
            const bool mixedPair=translated_shader_cache::HasNativeRawTwin(views,view);
            if (!(mixedPair && view.kind==Kind::Structured) &&
                UINT64{desc.Buffer.NumElements} * 4 < view.bytes) return false;
            if (view.kind==Kind::UintSrv) {
                // A four-byte stride alone cannot distinguish FLOAT from
                // UINT. Match the actual view and the component mapping.
                const auto encoded=resolved.view.encodedStride;
                const bool compatible=stride_layout::IsTypedSrv(encoded) && (view.floatChannels ?
                    FloatBufferFormat(desc.Format,stride_layout::WithoutTypedSrv(encoded),view.floatChannels) :
                    desc.Format==DXGI_FORMAT_R32_UINT && stride_layout::ElementBytes(encoded)==view.stride);
                if (!compatible || !desc.Buffer.NumElements || desc.Buffer.StructureByteStride ||
                    desc.Buffer.Flags!=D3D12_BUFFER_SRV_FLAG_NONE ||
                    desc.Shader4ComponentMapping!=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING) return false;
            } else if (mixedPair) {
                // The RAW entry of a mixed pair lives in the twin bank at
                // visibleSlot+rawViewsBase. The HLSL offset and the
                // plan fields set in native_compute.cpp use this base; a
                // bridge layout with any other base cannot serve it.
                const UINT rawBase=bridge.TranslatedRawViewsBase();
                if (rawBase!=stride_layout::rawTwinBase) return false;
                const UINT limit=bridge.TranslatedViewHeapLimit();
                const UINT effectiveLimit=limit!=0u ? limit : rawBase-1u;
                if (rawBase<=effectiveLimit) return false;
                const UINT visibleCount=visible ? visible->GetDesc().NumDescriptors : 0u;
                if (!visibleCount || UINT64{visibleCount} != UINT64{rawBase} + effectiveLimit + 1ull) return false;
                if (lease) {
                    if (i>=lease->Count()) return false;
                    const UINT64 visibleSlot=UINT64{lease->BaseIndex()}+i;
                    if (visibleSlot>=effectiveLimit || visibleSlot>=rawBase ||
                        visibleSlot+rawBase>=visibleCount) return false;
                } else if (!visibleCount || UINT64{rawBase}+effectiveLimit>=visibleCount) return false;
                D3D12_SHADER_RESOURCE_VIEW_DESC rawDesc{};
                UINT64 startBytes=0ull, spanBytes=0ull;
                bool needsShadow=false;
                if (!TryBuildRawTwinBufferSrvDesc(desc,rawDesc,startBytes,spanBytes,needsShadow) ||
                    needsShadow) return false;
                if (!view.stride ||
                    stride_layout::ElementBytes(resolved.view.encodedStride)!=view.stride ||
                    rawDesc.Format!=DXGI_FORMAT_R32_TYPELESS || rawDesc.Buffer.StructureByteStride ||
                    rawDesc.Buffer.Flags!=D3D12_BUFFER_SRV_FLAG_RAW || (rawDesc.Buffer.FirstElement&3) ||
                    !rawDesc.Buffer.NumElements || UINT64{rawDesc.Buffer.NumElements}*4<view.bytes ||
                    (UINT64{rawDesc.Buffer.NumElements}*4)%view.stride) return false;
            } else {
                // FirstElement is measured in DWORDs after conversion,
                // independently of the guest's structure stride. Only
                // an aligned RAW publication (or its exact shadow) can
                // back a ByteAddressBuffer. Reject a structured fallback.
                if (!binding_detail::MatchesNativeBufferStride(view,resolved.view.encodedStride,desc.Buffer.NumElements) ||
                    desc.Format!=DXGI_FORMAT_R32_TYPELESS || desc.Buffer.StructureByteStride ||
                    desc.Buffer.Flags!=D3D12_BUFFER_SRV_FLAG_RAW ||
                    ((desc.Buffer.FirstElement&3) && (lease || !bufferSrvs)))
                    return false;
            }
            if (view.guestAddress) {
                // Only the guest address is consumed. The same allocation is
                // accessed through a page UAV and cannot be bound as an SRV.
                auto* e=guest->Find(slot,i*8u);
                if (!e || e->resource.Get()!=resource.Get() || e->offset/4!=desc.Buffer.FirstElement ||
                    (e->offset&3) || e->bytes!=UINT64{desc.Buffer.NumElements}*4) return false;
                if (lease) {
                    const auto& summary=lease->ResourceAccessSummary();
                    if (!summary) return false;
                    const auto& entries=summary->bufferEntries;
                    if (std::none_of(entries.begin(),entries.end(),[&](const auto& b) {
                        return b.relativeSlot==i && b.nativeBuffer==resource.Get() &&
                            HasResourceAccessFlag(b.flags,ResourceAccessFlags::ReadSrv) &&
                            !HasResourceAccessFlag(b.flags,ResourceAccessFlags::HasShadow) &&
                            b.nativeBaseOffset<=e->offset && b.byteOffset==e->offset-b.nativeBaseOffset &&
                            b.byteLength==e->bytes;
                    })) return false;
                } else {
                    try {
                        directShadows.reserve(2u);
                        bridge.CollectUavShadowsForGpuRange({address},1u,directShadows);
                    } catch (...) { return false; }
                    if (!directShadows.empty()) return false;
                }
                e->checked=true;
                continue;
            }
            if (guest && guest->Aliases(resource.Get())) return false;
            if (lease) {
                const auto& summary = lease->ResourceAccessSummary();
                if (!summary) return false;
                const auto& entries = summary->bufferEntries;
                const auto match = std::find_if(entries.begin(), entries.end(), [&](const auto& b) {
                    return b.relativeSlot == i && b.nativeBuffer && b.byteLength >= view.bytes &&
                        HasResourceAccessFlag(b.flags, ResourceAccessFlags::ReadSrv);
                });
                if (match == entries.end() || (guest && guest->Aliases(match->nativeBuffer))) return false;
                // A shadow's source is only a copy input. Its shader-facing
                // allocation already has its own pre/post-sync transitions.
                if (!bufferSrvs || HasResourceAccessFlag(match->flags, ResourceAccessFlags::HasShadow)) continue;
                resource = match->nativeBuffer;
            }
            if (bufferSrvs) {
                try {
                    NativeBufferSrvBinding binding{};
                    binding.resource = std::move(resource);
                    if (!lease) {
                        // InspectCpuMirrorBufferSrvEx reports the *source*
                        // of a read-only shadow. Resolve this ordinal alone:
                        // another slot can read the same pool directly.
                        // At most a primary and a RAW twin per slot. Reserve
                        // here because collection returns partial results on OOM.
                        directShadows.reserve(2u);
                        bridge.CollectUavShadowsForGpuRange({address}, 1u, directShadows);
                        for (const auto& shadow : directShadows) {
                            // The primary typed descriptor is independent of
                            // an optional RAW twin. Mixed pairs above already
                            // require a directly representable RAW alias.
                            if (shadow.rawTwin && !mixedPair) continue;
                            if (shadow.rawTwin || binding.shadow || !shadow.readOnly ||
                                !shadow.shadowResource || shadow.sourceNativeResource.Get() != binding.resource.Get() ||
                                view.kind != Kind::Structured || mixedPair ||
                                shadow.srcByteOffset % 4 || shadow.srcByteOffset / 4 != desc.Buffer.FirstElement ||
                                shadow.copyByteSize != UINT64{desc.Buffer.NumElements} * 4) return false;
                            binding.shadow = shadow.shadowResource;
                            binding.offset = shadow.srcByteOffset;
                            binding.bytes = shadow.copyByteSize;
                        }
                        // An unaligned logical RAW range is valid only when
                        // the direct slot publishes a matching offset-zero copy.
                        if (!binding.shadow && view.kind == Kind::Structured && !mixedPair &&
                            (desc.Buffer.FirstElement & 3u)) return false;
                    }
                    bufferSrvs->push_back(std::move(binding));
                } catch (...) {
                    return false;
                }
            }
        } else if (textureSrv) {
            // The live title slot can still be lazy after publication.
            // Prefer the immutable view retained by this exact GPU lease.
            if (lease && lease->ResourceAccessSummary()) {
                const auto& entries = lease->ResourceAccessSummary()->textureEntries;
                const auto it = std::find_if(entries.begin(), entries.end(),
                    [i](const auto& view) { return view.slot == i; });
                if (it != entries.end() && it->viewKnown) {
                    if (!it->resource || it->isUav || it->viewDimension != texture.published ||
                        srv_backing::IsIntegerUmaSrvFormat(it->viewFormat)) return false;
                    continue;
                }
            }
            D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
            bridge.InspectCpuMirrorSrv(token, desc, resource);
            if (!resource || desc.ViewDimension != texture.mirror ||
                srv_backing::IsIntegerUmaSrvFormat(desc.Format)) return false;
        } else if (view.kind == Kind::Line || view.kind == Kind::Surface ||
                   view.kind == Kind::Volume || view.kind == Kind::SurfaceArray ||
                   view.kind == Kind::BufferUav || view.kind == Kind::UintUav) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
            UINT stride=0;
            // Selection belongs to this dispatch, including when the table
            // lease is reused. Never modify the shared descriptor or plan.
            const auto selectAlternate=[&]() {
                if (!view.alternateUav || viewIndex/32>=viewMask.size()) return false;
                viewMask[viewIndex/32]|=1u<<(viewIndex%32);
                return true;
            };
            const auto mismatch=[&](const char* reason) {
                // Capture the leased description at the point of failure.
                // A later mirror lookup may already refer to a new view.
                if (TraceEnabled()) Trace(
                    "[pc_compat][native-uav] slot=%u ordinal=%u kind=%u reason=%s "
                    "dim=%u format=%u stride=0x%X elements=%u",
                    slot,i,UINT(view.kind),reason,UINT(desc.ViewDimension),UINT(desc.Format),stride,
                    desc.ViewDimension==D3D12_UAV_DIMENSION_BUFFER ? desc.Buffer.NumElements : 0u);
                return false;
            };
            ID3D12Resource* bound=nullptr;
            if (lease) {
                if (!lease->HasPublishedUavBindings()) return mismatch("unpublished");
                const auto bindings=lease->PublishedUavBindings();
                const auto match=std::find_if(bindings.begin(),bindings.end(),
                    [i](const auto& b) { return b.slot==i; });
                if (match==bindings.end() || !match->resource || match->counter) return mismatch("binding");
                desc=match->desc;
                stride=match->encodedStride;
                bound=match->resource;
            } else {
                if (bridge.InspectStagedGpuUav(address,visible,desc,resource,&stride) !=
                    ScarlettDescriptorBridge::UavMirrorInspection::Resource || !resource) return mismatch("staging");
                bound=resource.Get();
            }
            if (guest && guest->Aliases(bound)) return mismatch("page-buffer-alias");
            // The caller consumes this snapshot only if the entire table
            // passes. Never reread a mutable mirror to select a writer.
            if (uavs) {
                try {
                    uavs->push_back({ComPtr<ID3D12Resource>{bound},desc});
                } catch (...) {
                    return false;
                }
            }
            if (view.kind==Kind::UintUav) {
                if (desc.ViewDimension==D3D12_UAV_DIMENSION_BUFFER && desc.Format==DXGI_FORMAT_R32_TYPELESS) {
                    // A fixed one-DWORD store can use the RAW view's byte
                    // zero. Indexed operations require the original stride.
                    const auto backing=bound->GetDesc();
                    if (view.variableAddress || view.stride!=4 || view.bytes!=4 || stride!=1 ||
                        desc.Buffer.StructureByteStride || desc.Buffer.CounterOffsetInBytes ||
                        desc.Buffer.Flags!=D3D12_BUFFER_UAV_FLAG_RAW || !desc.Buffer.NumElements ||
                        backing.Dimension!=D3D12_RESOURCE_DIMENSION_BUFFER ||
                        desc.Buffer.FirstElement>backing.Width/4 ||
                        desc.Buffer.NumElements>backing.Width/4-desc.Buffer.FirstElement ||
                        !selectAlternate()) return mismatch("uint-raw-store");
                    continue;
                }
                const bool compatible=view.floatChannels ?
                    FloatBufferFormat(desc.Format,stride_layout::WithoutTypedUav(stride),view.floatChannels) :
                    desc.Format==DXGI_FORMAT_R32_UINT &&
                    stride_layout::WithoutKindBitsAndTypedUav(stride)==view.stride;
                if (desc.ViewDimension!=D3D12_UAV_DIMENSION_BUFFER || !compatible ||
                    desc.Buffer.StructureByteStride || desc.Buffer.CounterOffsetInBytes ||
                    desc.Buffer.Flags!=D3D12_BUFFER_UAV_FLAG_NONE || !desc.Buffer.NumElements)
                    return mismatch("typed-buffer");
                continue;
            }
            if (view.kind==Kind::BufferUav) {
                // Without an index, vector offset or scalar offset, GFX10
                // addresses fixed bytes of element zero. A RAW alias covers
                // exactly those addresses if the full byte extent is present.
                // Still reject other structure sizes and all indexed aliases.
                const bool fixedRawAlias = stride==1 && view.stride>1 && !view.variableAddress &&
                                           view.bytes && view.bytes<=view.stride;
                if ((!fixedRawAlias && stride!=view.stride) || desc.ViewDimension!=D3D12_UAV_DIMENSION_BUFFER ||
                    desc.Buffer.StructureByteStride || desc.Buffer.CounterOffsetInBytes ||
                    desc.Format!=DXGI_FORMAT_R32_TYPELESS || desc.Buffer.Flags!=D3D12_BUFFER_UAV_FLAG_RAW ||
                    view.bytes>UINT64{desc.Buffer.NumElements}*4) return mismatch("raw-buffer");
                continue;
            }
            const auto dim = view.kind == Kind::Line ? D3D12_UAV_DIMENSION_TEXTURE1D :
                             view.kind == Kind::SurfaceArray ? D3D12_UAV_DIMENSION_TEXTURE2DARRAY :
                             view.kind == Kind::Surface ? D3D12_UAV_DIMENSION_TEXTURE2D :
                                                         D3D12_UAV_DIMENSION_TEXTURE3D;
            if (view.scalarUintUav || view.atomic64) {
                // SM 6.6 represents one uint64_t texel with two UINT words.
                const auto format=view.atomic64 ? DXGI_FORMAT_R32G32_UINT : DXGI_FORMAT_R32_UINT;
                if (desc.ViewDimension!=dim || desc.Format!=format)
                    return mismatch(view.atomic64 ? "image-uint64-atomic" : "image-uint-atomic");
                continue;
            }
            if ((view.kind==Kind::Surface || view.uint4) && desc.ViewDimension==dim &&
                desc.Format==DXGI_FORMAT_R32_UINT) {
                if (!selectAlternate()) return mismatch("image-uint-store");
                continue;
            }
            if (desc.ViewDimension != dim || (view.uint4 ?
                (desc.Format != DXGI_FORMAT_R32G32B32A32_UINT && desc.Format != DXGI_FORMAT_R32G32_UINT) :
                srv_backing::IsIntegerUmaSrvFormat(desc.Format))) return mismatch("image");
        } else return false;
    }
    return matched;
}

} // namespace

bool binding_detail::MatchesNativeViews(
    std::span<const translated_shader_cache::NativeView> views, UINT slot, UINT count,
    const ScarlettDescriptorBridge& bridge, const ScarlettDescriptorBridge::DynamicTableLease* lease,
    UINT64 handle, ID3D12DescriptorHeap* visible, std::span<uint32_t> viewMask,
    std::vector<NativeUavBinding>* uavs,
    std::vector<NativeBufferSrvBinding>* bufferSrvs) noexcept
{
    return MatchesNativeViewsImpl(views,slot,count,bridge,lease,handle,visible,viewMask,uavs,bufferSrvs,nullptr);
}

namespace {

bool IndirectSuppliesConstants(
    std::span<const CommandSignatureMeta::ConstantArg> args,
    UINT slot, UINT firstDword, UINT count) noexcept
{
    if (args.empty()) return false;
    // A fast-pack run may straddle adjacent CONSTANT arguments. Do not use
    // an overlapping range as proof for an uncovered word in the run.
    for (UINT i = 0u; i < count; ++i) {
        const UINT dword = firstDword + i;
        if (!std::any_of(args.begin(), args.end(), [&](const auto& arg) noexcept {
                return arg.rootParameterIndex == slot &&
                    dword >= arg.destOffsetIn32BitValues &&
                    dword - arg.destOffsetIn32BitValues < arg.num32BitValuesToSet;
            })) {
            return false;
        }
    }
    return true;
}

// FSSM describes the physical user-data words. A different guest root
// can stage those words for the same synthesized host root. For a rebind
// require a complete argument set, full table coverage and a unique range
// of the right kind at every used ordinal. MatchesNativeViews still checks
// the actual leased descriptors before submission.
static bool MatchesNativeArguments(
    const translated_shader_cache::TranslatedComputePlan& plan,
    const scarlett_compute::RootSignatureCatalog::Entry& root,
    const scarlett_compute::ComputeCommandRecording& recording, UINT& failedSlot,
    const scarlett_compute::RootSignatureCatalog::Entry* original,
    std::span<const CommandSignatureMeta::ConstantArg> guestConstantArgs) noexcept
{
    if (!plan.RequiresNativeViews() || plan.cs.userData.empty())
        return false;
    // Preserve the guest argument that failed, before a rejected list
    // releases its staged root and descriptor tables.
    const auto reject=[&](const char* reason,UINT slot,UINT ordinal=UINT_MAX,
                          UINT expected=UINT_MAX,UINT actual=UINT_MAX) {
        failedSlot=slot;
        if (TraceEnabled()) {
            const auto table=recording.GetStagedTable(slot);
            const auto* param=slot<root.params.size() ? &root.params[slot] : nullptr;
            Trace("[pc_compat][native-root] pso=%p root=%p reason=%s slot=%u param=%u "
                  "ranges=%u bound=%u handle=0x%llX ordinal=%u expected=%u actual=%u",
                  recording.ActiveTitlePso(),recording.ActiveTitleRoot(),reason,slot,
                  param ? UINT(param->type) : UINT_MAX,param ? UINT(param->ranges.size()) : 0u,
                  UINT(table.bound),table.titleHandle,ordinal,expected,actual);
        }
        return false;
    };
    namespace cache=translated_shader_cache;
    const bool memory=plan.memory.HasDirectory() && plan.memory.HasFaults() && plan.memory.usesMemoryBaseUserData;
    std::array<bool,cache::kMaxUserDataDwords> occupied{};
    bool memoryBase=false;
    for (const auto& arg:plan.cs.userData) {
        if (memory) {
            if (arg.index>=occupied.size() || arg.index>=plan.cs.userData.size() || occupied[arg.index])
                return reject("user-data-index",arg.slot,arg.index);
            occupied[arg.index]=true;
        }
        if (arg.rootKind==translated_shader_cache::kRootKindTable) {
            const auto table=recording.GetStagedTable(arg.slot);
            if (!root.AcceptsDescriptorTable(arg.slot)) return reject("table-type",arg.slot);
            if (!table.bound || !table.titleHandle) return reject("table-missing",arg.slot);
        } else if (arg.rootKind==translated_shader_cache::kRootKindConstants) {
            if (!root.Accepts32BitConstants(arg.slot,1,arg.dword) ||
                (!recording.HasStagedConstant(arg.slot,arg.dword) &&
                 !IndirectSuppliesConstants(guestConstantArgs,arg.slot,arg.dword,1u)))
                return reject("constant",arg.slot,arg.dword);
        } else if (memory && arg.rootKind==cache::kRootKindOther && arg.otherCode==cache::kUserMemoryBase) {
            if (memoryBase) return reject("duplicate-memory-base",arg.slot);
            memoryBase=true;
        } else if (memory && arg.rootKind==cache::kRootKindOther &&
                   (arg.otherCode==cache::kUserViewAddressLo || arg.otherCode==cache::kUserViewAddressHi)) {
            if (std::none_of(plan.nativeViews.begin(),plan.nativeViews.end(),[&](const auto& v) {
                    return v.guestAddress && v.table==arg.slot && v.ordinal*8u==arg.dword;
                })) return reject("view-address-identity",arg.slot,arg.dword);
        } else if (arg.rootKind==translated_shader_cache::kRootKindOther &&
                   arg.otherCode==translated_shader_cache::kUserViewBias) {
            // An alternate root may move a table. A directly staged VA must
            // still name exactly the original SRV register at this slot.
            if (!original || !original->AcceptsRootSrv(arg.slot) || !root.AcceptsRootSrv(arg.slot))
                return reject("root-srv-type",arg.slot);
            const auto& prior=original->params[arg.slot];
            const auto& now=root.params[arg.slot];
            const auto staged=recording.GetStagedRootDescriptor(arg.slot);
            if (now.visibility!=D3D12_SHADER_VISIBILITY_ALL || now.shaderRegister!=prior.shaderRegister ||
                now.registerSpace!=prior.registerSpace || !staged.bound || !staged.titleVa ||
                staged.type!=D3D12_ROOT_PARAMETER_TYPE_SRV)
                return reject("root-srv-identity",arg.slot);
        } else return reject("argument",arg.slot);
    }
    if (memory && !memoryBase) return reject("missing-memory-base",UINT_MAX);
    for (const auto& rd:plan.rootDescriptors) {
        if (!rd.boundedTable || rd.paramType!=D3D12_ROOT_PARAMETER_TYPE_SRV ||
            std::none_of(plan.cs.userData.begin(),plan.cs.userData.end(),[&](const auto& u) {
                return u.slot==rd.titleSlot && u.rootKind==translated_shader_cache::kRootKindOther &&
                       u.otherCode==translated_shader_cache::kUserViewBias;
            })) return reject("root-srv-plan",rd.titleSlot);
    }
    for (const auto& view:plan.nativeViews) {
        if (view.guestAddress) {
            UINT lo=0,hi=0,tables=0;
            for (const auto& u:plan.cs.userData) {
                if (u.slot!=view.table) continue;
                tables+=u.rootKind==cache::kRootKindTable;
                if (u.rootKind!=cache::kRootKindOther || u.dword!=view.ordinal*8u) continue;
                lo+=u.otherCode==cache::kUserViewAddressLo;
                hi+=u.otherCode==cache::kUserViewAddressHi;
            }
            if (!memoryBase || !tables || lo!=1 || hi!=1 || view.kind!=cache::NativeView::Kind::Bvh)
                return reject("view-address-pair",view.table,view.ordinal);
        }
        if (view.kind==translated_shader_cache::NativeView::Kind::RootSrv) continue;
        if (!root.AcceptsDescriptorTable(view.table)) return reject("view-type",view.table);
        const auto [expected,access]=binding_detail::ClassifyNativeTableView(view.kind);
        if (!access) return reject("view-kind",view.table,view.ordinal);
        UINT64 end=0;
        bool found=false;
        for (const auto& range:root.params[view.table].ranges) {
            const auto offset=range.offsetInDescriptorsFromTableStart;
            const UINT64 first=offset==D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND ? end : offset;
            end=first+range.numDescriptors;
            if (view.ordinal<first || view.ordinal>=end) continue;
            if (found || range.rangeType!=expected)
                return reject(found ? "overlap" : "range-type",view.table,view.ordinal,expected,range.rangeType);
            found=true;
        }
        if (!found) return reject("range-missing",view.table,view.ordinal,expected);
    }
    return true;
}

} // namespace

// Keep a distinct snapshot for each recording even when the heap pointer
// is unchanged. The sampler descriptors may have been rewritten in place.
UINT64 cmdlist_core_detail::UploadSamplerClasses(ScarlettCommandList& list, ID3D12DescriptorHeap* heap, bool compute) noexcept
try {
    ScarlettDescriptorBridge::SamplerClasses classes;
    if (!list.descriptors || !list.descriptors->SnapshotSamplerClasses(heap,classes)) return 0;
    pipeline_binding::VertexUploadSlice slice{};
    auto& staging=list.vertexBufferStaging;
    if (FAILED(staging.ReserveUploadSlice(list.desktop.Get(),sizeof(classes),slice))) return 0;
    auto* chunk=staging.uploads.back().Get();
    if (!(compute ? list.computeRecording.RetainExternalObject(chunk) : list.RetainTransferResource(chunk)))
        return 0;
    std::memcpy(slice.mapped,classes.data(),sizeof(classes));
    return slice.gpuVa;
} catch (...) { return 0; }

// The runtime bound can be produced on this very queue. Never inspect a
// CPU mirror while recording. A private, zero-initialized committed UAV
// accumulates the first failure until the unconditional queue after-list.
UINT64 cmdlist_core_detail::ShaderFaultAddress(ScarlettCommandList& list, ID3D12Device* device,
                                   UINT64 shader) noexcept
try {
    auto* side=cmdlist_core_detail::GetOrCreateSideState(&list);
    if (!side || !device) return 0;
    for (const auto& rb:side->placedBufferReadbacks)
        if (rb.IsRegisterFault() && rb.registerFaultShader==shader)
            return rb.source->GetGPUVirtualAddress();
    // Reuse the pooled readback and zero upload slices. This is not a
    // predicated guest copy; its reset must run even if no waves launched.
    const auto slots=cmdlist_core_detail::PreparePredicatedBufferCopyResult(list);
    PlacedBufferReadback rb{};
    if (!slots || FAILED(translated_detail::CreateDefaultBuffer(device,sizeof(UINT),true,rb.source)))
        return 0;
    const UINT64 address=rb.source->GetGPUVirtualAddress();
    if (!address) return 0;
    rb.readback=slots->readback;
    rb.hostFootprint.Offset=slots->readbackOffset;
    rb.hostFootprint.Footprint={DXGI_FORMAT_UNKNOWN,4,1,1,4};
    rb.rowBytes=sizeof(UINT);
    rb.deferAfterCopyToSubmit=true;
    rb.scratch=slots->constants;
    rb.registerFaultResetOffset=slots->constantsOffset;
    rb.registerFaultShader=shader;
    side->placedBufferReadbacks.push_back(std::move(rb));
    return address;
} catch (...) {
    return 0;
}

namespace {

bool TryRecordTranslatedComputeOptimized(
    ScarlettCommandList* self,
    std::span<ID3D12DescriptorHeap* const> activeDesktopHeaps,
    const OptTranslatedComputeExec& execIn,
    ComputeRootVaResolveContext& resolveCtx,
    const UmaBufferRefreshContext& tableRefreshCtx,
    pc_compat::scarlett_compute::ComputeCommandRecording::DispatchReport& outReport,
    bool* outMayMutateLiveBatchInputs = nullptr) noexcept
{
    using Rec = pc_compat::scarlett_compute::ComputeCommandRecording;
    using Outcome = Rec::DispatchOutcome;
    // Report why recording could not start, separately from a rejected
    // view during recording. Preserve the original failure HRESULT.
    const auto unavailable=[&](const char* reason,UINT slot=UINT_MAX) {
        outReport={Outcome::StrictRejected,E_FAIL,reason,slot};
        return true;
    };
    if (!self || !self->desktop) return unavailable("translated-no-command-list");
    // Own the entries for the full recording operation, including resource callbacks.
    const auto activePso = self->computeRecording.ActivePso();
    const auto activeRoot = self->computeRecording.ActiveRoot();
    if (!activePso || activePso->pendingTranslation || !activePso->pipeline)
        return unavailable("translated-no-pipeline");
    if (!activePso->translatedPlan || !activePso->translatedRoot || !activePso->root)
        return unavailable("translated-incomplete-plan");
    if (!activeRoot || !activeRoot->root) return unavailable("translated-no-bound-root");
    const auto& plan = *activePso->translatedPlan;
    const bool nativeMemory=plan.RequiresNativeViews() && plan.memory.Required();
    const bool guestBvh=nativeMemory && std::any_of(plan.nativeViews.begin(),plan.nativeViews.end(),
        [](const auto& v) { return v.guestAddress; });
    if (nativeMemory && (!plan.memory.HasDirectory() || !plan.memory.HasFaults() || !plan.memory.usesMemoryBaseUserData))
        return unavailable("native-memory-contract");
    if (activePso->root.Get()!=activeRoot->root.Get() || nativeMemory) {
        UINT failedSlot=UINT_MAX;
        const auto original=activePso->translatedPlan->rootDescriptors.empty() ? nullptr :
            LookupCachedRootSignature(self->rootSignatureCatalog.get(),activePso->root.Get());
        if (!MatchesNativeArguments(*activePso->translatedPlan,*activeRoot,self->computeRecording,
                                    failedSlot,original.get(),execIn.guestConstantArgs))
            return unavailable("translated-root-mismatch",failedSlot);
    }

    ID3D12GraphicsCommandList* const desktop = self->desktop.Get();
    const pc_compat::ScarlettDescriptorBridge* const descriptors = self->descriptors.get();
    const PreResolvedComputeBinding* const prep =
        AcquirePreResolvedComputeBinding(activePso->translatedPlan, activeRoot);
    const auto access = prep
        ? prep->access
        : pc_compat::scarlett_compute::ClassifyComputeResourceAccess(plan, plan.cs.psv0);
    auto& counters = pc_compat::scarlett_compute::GetComputeDispatchCounters();
    auto& translatedCounters = pc_compat::scarlett_compute::GetTranslatedComputeDispatchCounters();

    auto traceEvent = [&plan, &translatedCounters](bool recorded, const char* reason) noexcept {
        auto& count = recorded ? translatedCounters.recorded : translatedCounters.skipped;
        const auto n = count.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
        if ((n <= 16ull || std::has_single_bit(n)) && pc_compat::TraceEnabled()) {
            const auto& hash = plan.sourceSha256;
            pc_compat::Trace(
                "[pc_compat][translated-compute] %s reason=%s sha256=%02X%02X%02X%02X%02X%02X%02X%02X",
                recorded ? "exec" : "skip", reason,
                unsigned(hash[0]), unsigned(hash[1]), unsigned(hash[2]), unsigned(hash[3]),
                unsigned(hash[4]), unsigned(hash[5]), unsigned(hash[6]), unsigned(hash[7]));
        }
    };
    auto rejectDispatch = [&](
        const char* reason,
        std::atomic<UINT64>* skipCounter = nullptr,
        UINT failedParamIndex = UINT_MAX,
        D3D12_ROOT_PARAMETER_TYPE failedParamType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE,
        UINT64 failedTitleVa = 0ull) noexcept -> bool {
        traceEvent(false, reason);
        const bool isUnbound = (skipCounter == &counters.skippedUnboundParam);
        const bool isRootVa = (skipCounter == &counters.skippedUnbackedRootVa);
        if (skipCounter) {
            skipCounter->fetch_add(1ull, std::memory_order_relaxed);
        }
        counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
        outReport = Rec::DispatchReport{
            Outcome::StrictRejected, E_NOTIMPL, reason,
            failedParamIndex, failedParamType, failedTitleVa, isUnbound, isRootVa};
        return true;
    };

    std::array<UINT, 3> groups{execIn.groupsX, execIn.groupsY, execIn.groupsZ};
    auto& [groupsX, groupsY, groupsZ] = groups;
    bool convertedThreadDims = false;
    // Wide X segmentation (P04): set when the program carries the group
    // offset word and X exceeds the host per-axis limit (see plan doc).
    bool segmentedWide = false;
    UINT wideGroupOffsetUdIndex = UINT_MAX;
    if (execIn.isIndirect) {
        if (!execIn.cmdSig || !execIn.argBuffer || execIn.maxCount == 0u) {
            return rejectDispatch("translated-invalid-indirect-args", &counters.skippedUnbackedRootVa);
        }
    } else {
        convertedThreadDims =
            (execIn.dispatchFlags & pc_compat::scarlett_compute::kScarlettDispatchFlagThreadDimensions) != 0u &&
            pc_compat::scarlett_compute::DispatchThreadDimensionsEnabled();
        if (!pc_compat::scarlett_compute::ResolveTranslatedGuestDispatchGroups(
                groups, activePso->guestThreadGroupDimensions, convertedThreadDims)) {
            return rejectDispatch("translated-missing-thread-group-dimensions");
        }
        for (const auto& u : plan.cs.userData) {
            if (u.rootKind == pc_compat::translated_shader_cache::kRootKindOther &&
                u.otherCode == pc_compat::translated_shader_cache::kUserDispatchGroupOffsetX) {
                wideGroupOffsetUdIndex = u.index;
                break;
            }
        }
        if (wideGroupOffsetUdIndex != UINT_MAX) {
            segmentedWide = pc_compat::scarlett_compute::WideDispatchSegmentationApplies(
                groupsX, groupsY, groupsZ, true);
        }
        if (!segmentedWide) {
            if (const char* reason = pc_compat::scarlett_compute::ValidateTranslatedDispatchGroups(
                    groupsX, groupsY, groupsZ)) {
                return rejectDispatch(reason, &counters.skippedUnbackedRootVa);
            }
        }
    }

    OptComputeListState* const statePtr = AcquireOptComputeListState(self, desktop);
    if (!statePtr) return unavailable("translated-no-list-state");
    OptComputeListState& state = *statePtr;
    RefreshOptComputeHeapState(state, activeDesktopHeaps);
    if (!state.viewHeap) {
        translatedCounters.skipHeap.fetch_add(1ull, std::memory_order_relaxed);
        return rejectDispatch("translated-missing-bindless-heap", &counters.skippedUnresolvedTable);
    }
    if ((plan.viewHeapLimit != 0u && plan.viewHeapLimit >= state.viewHeapNumDescriptors) ||
        (plan.rawViewsBase != 0u &&
         (plan.rawViewsBase <= (plan.viewHeapLimit != 0u ? plan.viewHeapLimit : (plan.rawViewsBase - 1u)) ||
          UINT64{plan.rawViewsBase} + UINT64{plan.viewHeapLimit != 0u ? plan.viewHeapLimit : (plan.rawViewsBase - 1u)} >=
              UINT64{state.viewHeapNumDescriptors}))) {
        translatedCounters.skipHeap.fetch_add(1ull, std::memory_order_relaxed);
        return rejectDispatch("translated-incompatible-view-heap", &counters.skippedUnresolvedTable);
    }

    const bool isComputeQueueList = state.isComputeQueueList;
    const bool indexesGlobalHeap = prep
        ? prep->indexesGlobalHeap
        : pc_compat::translated_shader_cache::UsesDirectResourceHeap(plan.cs.featureMask);
    const UINT rawThreadsX = (!execIn.isIndirect && convertedThreadDims) ? execIn.groupsX : 0u;
    // CPU completion observation is only telemetry. Traversal can consume a
    // prior GPU build in the same recording and can fault in mapped nodes.
    const bool bvhTraversalEnabled = self->bvhRaytracingActive;
    UINT headerBytes = 0;
    if (!execIn.isIndirect && self->bvhRaytracingActive && self->translatedPageDirectory &&
        activePso->hasHash) {
        const auto* hooks = BoxPcXsLoadTitleHooksFromEnv();
        if (BOXPCXS_TITLE_HOOK_HAS(hooks, bvhHeaderBytes))
            headerBytes = hooks->bvhHeaderBytes(activePso->shaderHash.data());
    }
    // The page-directory decoder supports only these header layouts.
    const bool tracksBvhBuild = headerBytes == 64u || headerBytes == 128u;
    const bool needsBindlessUmaRefresh = prep
        ? prep->needsBindlessUmaRefresh
        : pc_compat::translated_shader_cache::NeedsBindlessHeapUmaRefresh(plan.cs.featureMask);

    // Always run the resource preparation and write-publication path. The
    // descriptor bridge owns immutable leases; do not replay a dispatch snapshot.
    ID3D12DescriptorHeap* fallbackSamplerHeap = nullptr;
    if (!plan.nativeSamplerSlots.empty() && (!descriptors ||
        !descriptors->PrepareDirectSamplers(state.samplerHeap,plan.nativeSamplerSlots)))
        return rejectDispatch("translated-missing-direct-sampler", &counters.skippedUnresolvedTable);
    UINT64 samplerClassesVa=0;
    if (plan.samplerClassesParam!=UINT_MAX) {
        samplerClassesVa=cmdlist_core_detail::UploadSamplerClasses(*self,state.samplerHeap,true);
        if (!samplerClassesVa)
            return rejectDispatch("translated-dynamic-sampler-upload", &counters.skippedUnresolvedTable);
    }
    if (!state.samplerHeap) {
        ID3D12Device* dev = resolveCtx.desktopDevice;
        ComPtr<ID3D12Device> fallbackDev;
        if (!dev && SUCCEEDED(desktop->GetDevice(IID_PPV_ARGS(fallbackDev.GetAddressOf())))) {
            dev = fallbackDev.Get();
        }
        if (dev) {
            fallbackSamplerHeap = self->computeRecording.AcquireFallbackSamplerHeap(dev);
        }
        if (!fallbackSamplerHeap) {
            translatedCounters.skipHeap.fetch_add(1ull, std::memory_order_relaxed);
            return rejectDispatch("translated-missing-bindless-heap", &counters.skippedUnresolvedTable);
        }
    }

    self->PrepareDynamicTableLeases();
    const size_t leasesBefore = self->dynamicTableLeases.size();
    const bool anyRootBindingStaged = self->computeRecording.HasAnyStagedRootBinding();

    enum class UdFailSubcase : UINT8 {
        None = 0u,
        Const,
        TableUnbound,
        TableResolve,
        TableHeapBound,
        TableLimit,
    };
    UdFailSubcase udFailSubcase = UdFailSubcase::None;
    std::array<uint32_t, pc_compat::translated_shader_cache::kMaxUserDataDwords> udDwords{};
    uint32_t udCount = 0u;
    // Both binding paths clear this root range before resolving tables.
    // Native user data is dense and the selector words follow all guest inputs.
    std::span<uint32_t> viewMask;
    if (plan.RequiresNativeViews()) {
        const size_t first=plan.cs.userData.size(), words=plan.cs.userDataDwords;
        if (words<first || words>udDwords.size()) return rejectDispatch("translated-invalid-native-view-mask");
        viewMask=std::span<uint32_t>(udDwords).subspan(first,words-first);
    }
    uint8_t failedUdSlot = 0u;
    const char* udFailReason = "translated-userdata-failed";
    const char* tableFailure = nullptr;
    HRESULT udTableResolveHr = S_OK;
    UINT failedRequestedCount = 0u;
    UINT failedHalfSpan = 0u;

    std::array<OptResolvedTableInfo, 16u> dispatchTables{};
    UINT dispatchTableCount = 0u;
    struct ScopedClearOptScratchRefs {
        OptComputeListState& st;
        ~ScopedClearOptScratchRefs() noexcept { st.ClearDispatchScratchRefs(); }
    } clearScratchGuard{state};
    auto& uavBarrierResources = state.scratchUavBarrierResources;
    uavBarrierResources.clear();
    auto& aliasWriters = state.scratchAliasWriters;
    aliasWriters.clear();
    bool hasUnresolvedTableUav = false;
    bool anyUnscannedViewTable = false;
    const bool traceAliasScanGap = access.mayWriteBufferUav && sync_diag::ActiveRing();
    struct AliasScanEvidence {
        AliasTableScanGap gap;
        UINT64 titleHandle = 0ull;
        UINT titleSlot = 0u;
        UINT heapIndex = 0u;
        UINT requested = 0u;
        UINT resolved = 0u;
        bool hasLease = false;
    } aliasScanEvidence;
    bool workListAllocationFailed = false;
    auto& uavShadowLeases = state.scratchUavShadowLeases;
    uavShadowLeases.clear();
    auto& directUavShadowTables = state.scratchDirectUavShadowTables;
    directUavShadowTables.clear();
    auto& dispatchBoundAliasTwins = state.scratchBoundAliasTwins;
    dispatchBoundAliasTwins.clear();
    auto& textureViews = state.scratchTextureViews;
    textureViews.clear();
    auto& aliasReg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
    auto addUavBarrierResource = [&](ID3D12Resource* res) noexcept {
        try {
            AppendUniqueResource(uavBarrierResources, res);
        } catch (...) {
            workListAllocationFailed = true;
        }
    };
    auto addAliasWriter = [&](ComputeBufferAliasWriter writer) noexcept {
        if (!writer.resource || !access.mayWriteBufferUav) return;
        try {
            aliasWriters.push_back(writer);
        } catch (...) {
            workListAllocationFailed = true;
        }
    };
    auto addUavShadowLease = [&](const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* lease) noexcept {
        if (!lease || lease->UavShadows().empty() ||
            std::find(uavShadowLeases.begin(), uavShadowLeases.end(), lease) != uavShadowLeases.end()) {
            return;
        }
        try {
            uavShadowLeases.push_back(lease);
        } catch (...) {
            workListAllocationFailed = true;
        }
    };
    auto addDirectUavShadowTable = [&](UINT64 handle, UINT count) noexcept {
        if (handle == 0ull || count == 0u) {
            return;
        }
        for (auto& table : directUavShadowTables) {
            if (table.titleHandle == handle) {
                table.count = (std::max)(table.count, count);
                return;
            }
        }
        try {
            directUavShadowTables.push_back({handle, count});
        } catch (...) {
            workListAllocationFailed = true;
        }
    };
    const auto recordViewAccess = [&](UINT64 handle, UINT count, const DescriptorTableScan& scan,
                                      std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> preTokens,
                                      const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* lease,
                                      bool wantTextures,
                                      bool wantWriters,
                                      AliasTableScanGap* gap) noexcept {
        if (!wantTextures && !wantWriters) {
            return;
        }
        try {
            auto& aliasOut = state.scratchAliasAccess;
            // Note parameter order: (scanUavs, collectSrvTextures, collectUavTextures).
            // Texture UAVs also need TextureViewAccess entries for state transitions
            // and GPU-written tracking, even when SRV textures are not wanted.
            ScanTableAliasAccessInto(
                descriptors, handle, count, &scan, wantWriters,
                wantTextures, wantTextures || wantWriters, preTokens, aliasOut, gap, lease);
            if (wantWriters) {
                anyUnscannedViewTable |= !aliasOut.complete;
            }
            for (auto* twin : aliasOut.boundTwins) {
                AppendUniqueResource(dispatchBoundAliasTwins, twin);
            }
            for (auto* writer : aliasOut.writers) {
                if (self->computeRecording.RetainExternalObject(writer)) {
                    addUavBarrierResource(writer);
                } else {
                    hasUnresolvedTableUav = true;
                }
            }
            const bool snapshotBounds = lease && lease->HasPublishedUavBindings();
            for (const auto& writer : aliasOut.writerBounds) {
                // Only the retained table snapshot binds these same view limits at dispatch.
                if (std::find(uavBarrierResources.begin(), uavBarrierResources.end(), writer.resource) !=
                        uavBarrierResources.end()) {
                    addAliasWriter(snapshotBounds ? writer : ComputeBufferAliasWriter{writer.resource});
                }
            }
            for (auto& texture : aliasOut.textures) {
                textureViews.push_back(std::move(texture));
            }
            aliasOut.textures.clear();
        } catch (...) {
            state.scratchAliasAccess.textures.clear();
            workListAllocationFailed = true;
        }
    };
    auto maybeRefreshTableUma = [&](UINT64 titleHandle, UINT resolvedCount,
                                    const DescriptorTableScan* scan,
                                    std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> preScanned,
                                    bool mayAccessBufSrv, bool mayAccessTexSrv,
                                    const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* accessLease) noexcept -> HRESULT {
        if ((!mayAccessBufSrv && !mayAccessTexSrv) || !tableRefreshCtx.resourceRegistry || !descriptors) {
            return S_OK;
        }
        const auto* accessSummary = accessLease ? accessLease->ResourceAccessSummary().get() : nullptr;
        bool summaryNoTex = false;
        pc_compat::ScarlettDescriptorBridge::MirrorMetadataVersion mirrorProof{};
        if (accessSummary &&
            accessSummary->summaryId != 0ull &&
            !accessSummary->hasDynamicOrUnresolvedSlot &&
            accessSummary->coveredSlotCount >= resolvedCount &&
            !accessSummary->hasTextureSrvOrUav) {
            // The leased descriptors prove the absence of textures. Bracket certification
            // so buffer refresh can reuse the same mirror version before materialization.
            mirrorProof = descriptors->ReadMirrorMetadataVersion();
            summaryNoTex = descriptors->IsAccessSummaryMirrorCurrent(accessLease, *accessSummary) &&
                descriptors->ReadMirrorMetadataVersion() == mirrorProof;
        }
        const bool runTexSync = mayAccessTexSrv && !summaryNoTex &&
            (!scan || !scan->valid || scan->scannedCount < resolvedCount ||
             scan->hasNonTokenNonZero || scan->lastAnySrvSlot != 0u);
        const UINT refreshCount = mayAccessBufSrv
            ? ComputeTableUmaBufferRefreshCount(scan, resolvedCount)
            : 0u;
        if (!runTexSync && refreshCount == 0u) {
            return S_OK;
        }
        ScopedPhaseTimer subTblUma(GetPhaseProfileCounters().computeSubTblUmaTicks);
        const bool profTblUma = cmdlist_telemetry::IsPhaseProfileEnabledFast();
        LARGE_INTEGER t0{};
        LARGE_INTEGER t1{};
        if (profTblUma) {
            QueryPerformanceCounter(&t0);
        }
        if (runTexSync) {
            // Sync CPU-updated UMA textures bound in this compute table (O(1) cached per
            // command list and skipped immediately when scan proves no SRV tokens exist).
            bool recordedTexUpload = false;
            translated_gfx_detail::SyncTranslatedTableUmaTextures(
                *self, titleHandle, resolvedCount, recordedTexUpload, scan, preScanned,
                accessSummary, accessLease);
            if (recordedTexUpload) {
                self->RestoreDesktopGraphicsAndHeapsAfterInternalBlit();
                self->desktopGfxCache.InvalidateAll();
                state.InvalidateBindFilter();
            }
        }
        UINT64 texTicks = 0ull;
        if (profTblUma) {
            QueryPerformanceCounter(&t1);
            if (runTexSync && t1.QuadPart > t0.QuadPart) {
                texTicks = static_cast<UINT64>(t1.QuadPart - t0.QuadPart);
            }
        }
        if (refreshCount == 0u) {
            if (profTblUma && texTicks != 0ull) {
                AddComputeTblUmaSubTicks(texTicks, 0ull);
            }
            return S_OK;
        }
        const HRESULT refreshHr = RefreshScannedTableUmaBuffers(
            tableRefreshCtx, descriptors, titleHandle, refreshCount, scan, preScanned, accessSummary, accessLease,
            summaryNoTex ? &mirrorProof : nullptr);
        if (profTblUma) {
            LARGE_INTEGER t2{};
            QueryPerformanceCounter(&t2);
            const UINT64 bufTicks =
                (t2.QuadPart > t1.QuadPart) ? static_cast<UINT64>(t2.QuadPart - t1.QuadPart) : 0ull;
            AddComputeTblUmaSubTicks(texTicks, bufTicks);
        }
        return refreshHr;
    };
    const bool hasDispatchThreadsXUd = prep
        ? prep->hasDispatchThreadsXUd
        : std::any_of(plan.cs.userData.begin(), plan.cs.userData.end(), [](const auto& u) {
            return u.rootKind == pc_compat::translated_shader_cache::kRootKindOther &&
                   u.otherCode == pc_compat::translated_shader_cache::kUserDispatchThreadsX;
        });

    OptSpecialUdHelper specialHelper{self};
    pc_compat::translated_shader_cache::SpecialUserDataContext specialCtx{};
    specialCtx.context = &specialHelper;
    specialCtx.resolveViewAddress = &OptSpecialUdHelper::ResolveViewAddress;
    specialCtx.resolveRootAddress = &OptSpecialUdHelper::ResolveRootAddress;
    GuestBvhBindings guestBindings;
    if (guestBvh) {
        if (!guestBindings.Capture(*self,plan))
            return rejectDispatch("native-bvh-view-address", &counters.skippedUnbackedRootVa);
        specialCtx.context=&guestBindings;
        specialCtx.resolveViewAddress=&GuestBvhBindings::Resolve;
        // Native plans use bounded root SRVs, never nullable root VAs.
        specialCtx.resolveRootAddress=nullptr;
    }
    specialCtx.dispatchThreadsX = rawThreadsX;
    specialCtx.bvhEmpty = pc_compat::translated_shader_cache::BvhEmptyUserData(bvhTraversalEnabled);

    pc_compat::translated_shader_cache::TranslatedPageDirectoryBinding memBinding{};
    pc_compat::ScarlettTranslatedPageDirectory::BvhBuildCompletionTicket slotMemoryBvhCompletion{};
    uint64_t smallSlotMemoryWriteVa = 0ull;
    if (plan.memory.Required()) {
        auto* pageDir = self->translatedPageDirectory.get();
        if (!pageDir || !descriptors ||
            !EnsureHeapRegisteredWithPageDirectory(pageDir, self->descriptors.get(), state.viewHeap)) {
            if (execIn.isIndirect) {
                translatedCounters.skipSlotMemoryIndirect.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                translatedCounters.skipSlotMemoryDirect.fetch_add(1ull, std::memory_order_relaxed);
            }
            return rejectDispatch("slot-memory-heap-unavailable", &counters.skippedUnbackedRootVa);
        }
        SlotMemoryAddressSet addressSet{};
        const auto appendRootAddr = [&](uint64_t va) noexcept {
            addressSet.Append(va);
        };
        const auto appendWrittenAddr = [&](uint64_t va, uint64_t viewSpanBytes) noexcept {
            addressSet.Append(va, true, ResolveWrittenAddressWindowBytes(self, va, viewSpanBytes));
        };
        auto isRootSlotUav = [&](uint8_t slot, D3D12_ROOT_PARAMETER_TYPE stagedType) noexcept -> bool {
            if (stagedType == D3D12_ROOT_PARAMETER_TYPE_UAV) {
                return true;
            }
            return activeRoot &&
                   slot < activeRoot->params.size() &&
                   activeRoot->params[slot].type == D3D12_ROOT_PARAMETER_TYPE_UAV;
        };
        for (const auto& rd : plan.rootDescriptors) {
            const auto staged = self->computeRecording.GetStagedRootDescriptor(rd.titleSlot);
            if (staged.bound && staged.titleVa != 0ull) {
                appendRootAddr(staged.titleVa);
                if (rd.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV ||
                    isRootSlotUav(rd.titleSlot, staged.type)) {
                    appendWrittenAddr(staged.titleVa, 0ull);
                }
            }
        }
        // Translated kFeatSlotMemory builders lower title root descriptors into
        // kUserRootAddressLo/Hi (and ray-traversal shaders lower table views into
        // kUserViewAddressLo/Hi), leaving plan.rootDescriptors empty. Inspect both
        // to open UAV bindings for writes and map referenced pages.
        bool hasRootAddrUd = false;
        bool hasRawRootUav = false;
        bool hasViewAddrUd = false;
        bool hasTableUd = false;
        if (prep) {
            hasTableUd = prep->hasTableUd;
            hasRootAddrUd = prep->hasRootAddrUd;
            hasViewAddrUd = prep->hasViewAddrSpecialUd;
            for (const auto& slotInfo : prep->memRootAddrSlots) {
                const auto staged = self->computeRecording.GetStagedRootDescriptor(slotInfo.slot);
                if (staged.bound && staged.titleVa != 0ull) {
                    appendRootAddr(staged.titleVa);
                    if (staged.type == D3D12_ROOT_PARAMETER_TYPE_UAV || slotInfo.rootParamIsUav) {
                        hasRawRootUav = true;
                        appendWrittenAddr(staged.titleVa, 0ull);
                    }
                }
            }
            for (const auto& viewEntry : prep->memViewAddrEntries) {
                uint64_t viewVa = 0ull;
                if (specialCtx.resolveViewAddress(specialCtx.context, viewEntry.slot, viewEntry.dword, viewVa) &&
                    viewVa != 0ull) {
                    appendRootAddr(viewVa);
                    if (specialHelper.cachedViewUav) {
                        appendWrittenAddr(viewVa, specialHelper.cachedViewSpanBytes);
                    }
                }
            }
        } else {
            uint64_t seenRootAddrSlotMask = 0ull;
            for (const auto& u : plan.cs.userData) {
                if (u.rootKind == pc_compat::translated_shader_cache::kRootKindTable) {
                    hasTableUd = true;
                } else if (u.rootKind == pc_compat::translated_shader_cache::kRootKindOther) {
                    if (u.otherCode == pc_compat::translated_shader_cache::kUserRootAddressLo ||
                        u.otherCode == pc_compat::translated_shader_cache::kUserRootAddressHi) {
                        hasRootAddrUd = true;
                        const uint64_t slotBit = (u.slot < 64u) ? (uint64_t{1} << u.slot) : 0ull;
                        if (slotBit == 0ull || (seenRootAddrSlotMask & slotBit) == 0ull) {
                            seenRootAddrSlotMask |= slotBit;
                            const auto staged = self->computeRecording.GetStagedRootDescriptor(u.slot);
                            if (staged.bound && staged.titleVa != 0ull) {
                                appendRootAddr(staged.titleVa);
                                if (isRootSlotUav(u.slot, staged.type)) {
                                    hasRawRootUav = true;
                                    appendWrittenAddr(staged.titleVa, 0ull);
                                }
                            }
                        }
                    } else if (u.otherCode == pc_compat::translated_shader_cache::kUserViewAddressLo ||
                               u.otherCode == pc_compat::translated_shader_cache::kUserViewAddressHi) {
                        hasViewAddrUd = true;
                        uint64_t viewVa = 0ull;
                        if (specialCtx.resolveViewAddress(specialCtx.context, u.slot, u.dword, viewVa) &&
                            viewVa != 0ull) {
                            appendRootAddr(viewVa);
                            if (specialHelper.cachedViewUav) {
                                appendWrittenAddr(viewVa, specialHelper.cachedViewSpanBytes);
                            }
                        }
                    }
                }
            }
        }
        pc_compat::SlotMemoryDispatchClassInput classInput{};
        classInput.isKnownBvhConstructor = tracksBvhBuild;
        classInput.usesDispatchThreadsX = hasDispatchThreadsXUd;
        classInput.usesRootAddressUserData = hasRootAddrUd;
        classInput.usesViewAddressUserData = hasViewAddrUd;
        classInput.usesDescriptorTables = hasTableUd || !plan.cs.tableSpans.empty();
        classInput.hasNativeRootDescriptors = !plan.rootDescriptors.empty();
        classInput.hasRawRootUav = hasRawRootUav;
        classInput.hasAnyWrittenAddress = (addressSet.writtenCount > 0u);
        const pc_compat::SlotMemoryDispatchKind dispatchKind =
            pc_compat::ClassifySlotMemoryDispatch(classInput);
        const bool isBuilderDispatch =
            (dispatchKind == pc_compat::SlotMemoryDispatchKind::StructureBuilder);
        if (isBuilderDispatch && activeRoot) {
            const UINT paramLimit = static_cast<UINT>((std::min)(
                activeRoot->params.size(),
                static_cast<size_t>(pc_compat::scarlett_compute::ComputeCommandRecording::kMaxTitleRootParams)));
            for (UINT slot = 0u; slot < paramLimit; ++slot) {
                const auto staged = self->computeRecording.GetStagedRootDescriptor(slot);
                if (!staged.bound || staged.titleVa == 0ull) {
                    continue;
                }
                if (addressSet.writtenCount == 0u) {
                    const bool isUav = prep
                        ? (staged.type == D3D12_ROOT_PARAMETER_TYPE_UAV ||
                           std::find(prep->memBuilderUavRootSlots.begin(), prep->memBuilderUavRootSlots.end(),
                                     static_cast<uint8_t>(slot)) != prep->memBuilderUavRootSlots.end())
                        : isRootSlotUav(static_cast<uint8_t>(slot), staged.type);
                    if (isUav) {
                        appendRootAddr(staged.titleVa);
                        appendWrittenAddr(staged.titleVa, 0ull);
                        continue;
                    }
                }
                // Include read-only root SRV/CBV buffer addresses for builder dispatches so
                // TLAS instance-descriptor upload rings get scanned for 40-bit BLAS pointers.
                if (staged.titleVa >= 0x100000000ull &&
                    (staged.type == D3D12_ROOT_PARAMETER_TYPE_SRV ||
                     staged.type == D3D12_ROOT_PARAMETER_TYPE_CBV)) {
                    appendRootAddr(staged.titleVa);
                }
            }
        }
        std::vector<uint32_t> rootConsts;
        if (addressSet.overflow || !CollectSeparatedRootConstants(
            [&](UINT slot, const UINT32*& ptr, UINT& cnt) noexcept {
                return self->computeRecording.TryGetStagedConstantsPadded(slot, ptr, cnt);
            }, rootConsts)) {
            return rejectDispatch("slot-memory-dependency-collection", &counters.skippedUnbackedRootVa);
        }
        pc_compat::ScarlettTranslatedPageDirectory::DispatchPrepareRequest memReq{};
        memReq.cmdList = desktop;
        memReq.visibleHeap = state.viewHeap;
        memReq.frameIndex = self->activePassShared
            ? (self->activePassShared->frameIndex.load(std::memory_order_relaxed) + 1ull)
            : 0ull;
        memReq.rootAddresses = addressSet.addresses.data();
        memReq.rootAddressCount = addressSet.count;
        memReq.writtenAddresses = addressSet.written.data();
        memReq.writtenAddressCount = addressSet.writtenCount;
        memReq.writtenAddressWindowBytes = addressSet.writtenWindows.data();
        memReq.rootConstants = rootConsts.data();
        memReq.rootConstantCount = rootConsts.size();
        memReq.isBuilder = isBuilderDispatch;
        memReq.dispatchKind = dispatchKind;
        memReq.recordingReferences = std::addressof(self->slotMemoryReferences);
        if (tracksBvhBuild) {
            memReq.bvhOutput = pc_compat::FindSlotMemoryBvhBuildOutput(self->computeRecording, headerBytes);
            if (memReq.bvhOutput.titleAddress != 0ull) {
                memReq.bvhCompletion = &slotMemoryBvhCompletion;
            }
        }
        {
            ScopedPhaseTimer subSlotMem(GetPhaseProfileCounters().computeSubSlotMemoryTicks);
            memBinding = pageDir->PrepareForDispatch(memReq);
        }
        const UINT viewHeapSize = state.viewHeapNumDescriptors;
        if (!memBinding.Satisfies(plan.memory, viewHeapSize)) {
            if (execIn.isIndirect) {
                translatedCounters.skipSlotMemoryIndirect.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                translatedCounters.skipSlotMemoryDirect.fetch_add(1ull, std::memory_order_relaxed);
            }
            return rejectDispatch("slot-memory-binding-unsatisfied", &counters.skippedUnbackedRootVa);
        }
        for (const auto& e:guestBindings.entries) {
            if (!pageDir->IsReadableTitleBufferRange(e.va,e.bytes,e.resource.Get(),e.offset) ||
                !self->computeRecording.RetainExternalObject(e.resource.Get()))
                return rejectDispatch("native-bvh-page-identity", &counters.skippedUnbackedRootVa);
        }
        specialCtx.memoryHeapBaseSlot = memBinding.memoryHeapBaseSlot;
        specialCtx.hasMemoryHeapBase = true;
        auto* dirRes=pageDir->DirectoryGpuResource();
        auto* faultRes=pageDir->FaultResource();
        if ((plan.memory.HasDirectory() && !dirRes) || (plan.memory.HasFaults() && !faultRes) ||
            (dirRes && !self->computeRecording.RetainExternalObject(dirRes)) ||
            (faultRes && !self->computeRecording.RetainExternalObject(faultRes)))
            return rejectDispatch("slot-memory-resource-retention", &counters.skippedUnbackedRootVa);
        self->slotMemoryUsedInList = true;
        // Size/counter kernels have a single thread and a bounded output.
        // Do not read back large builder or traversal buffers on every dispatch.
        if (!execIn.isIndirect && isBuilderDispatch && addressSet.writtenCount == 1u &&
            groupsX == 1u && groupsY == 1u && groupsZ == 1u &&
            pc_compat::scarlett_compute::ResolveTranslatedComputeThreadGroupDimensions(plan) ==
                std::array<UINT, 3>{1u, 1u, 1u}) {
            smallSlotMemoryWriteVa = addressSet.written[0];
            if (self->slotMemoryReferences) {
                self->slotMemoryReferences->hasBvhSizeQuery = true;
            }
            // Conservative pre-populate safety floor when a 1-thread postbuild
            // compacted-size query (infoType == 1) targets a zeroed 8-byte slot;
            // synchronous publication at ExecuteCommandLists then overwrites it
            // with the exact GPU-computed compacted size.
            if ((smallSlotMemoryWriteVa & 7ull) == 0ull &&
                rootConsts.size() >= 3u &&
                rootConsts[1] >= 1u && rootConsts[1] <= 0x1Fu &&
                rootConsts[2] == 1u) {
                const uint64_t srcBvhVa =
                    uint64_t{rootConsts[0]} | (uint64_t{rootConsts[1]} << 32u);
                constexpr uint64_t kMaxConservativeBvhBytes = 64ull * 1024ull * 1024ull;
                uint64_t conservativeBytes = 0ull;
                if ((srcBvhVa & 0xFFull) == 0ull && srcBvhVa >= 0x100000000ull &&
                    (srcBvhVa >> pc_compat::ScarlettTranslatedPageDirectory::kPageShift) <
                        pc_compat::ScarlettTranslatedPageDirectory::kClampSentinelPage) {
                    const uint64_t srcCpu = pc_compat::mapped_identity::ResolveDirectReadableCpuVa(srcBvhVa, 8u);
                    if (srcCpu != 0ull) {
                        uint32_t hdrWords[2]{};
                        if (pc_compat::uma_upload_detail::CopyUmaBytesGuarded(
                                reinterpret_cast<const void*>(static_cast<uintptr_t>(srcCpu)),
                                hdrWords, sizeof(hdrWords))) {
                            const auto packedHdr = pc_compat::mapped_identity::DecodePackedBvhHeader(
                                hdrWords[0], hdrWords[1], srcBvhVa,
                                0x100000000ull,
                                uint64_t{pc_compat::ScarlettTranslatedPageDirectory::kClampSentinelPage} <<
                                    pc_compat::ScarlettTranslatedPageDirectory::kPageShift);
                            if (packedHdr.valid) {
                                conservativeBytes = (packedHdr.byteLength + 255ull) & ~255ull;
                            }
                        }
                    }
                    if (conservativeBytes == 0ull && self->resourceRegistry) {
                        pc_compat::ScarlettResourceAddressRegistry::SpanMetadata bvhMeta{};
                        if (self->resourceRegistry->TryPeekAnyMetadata(
                                srcBvhVa, bvhMeta, D3D12_RESOURCE_DIMENSION_BUFFER) &&
                            bvhMeta.exactBase &&
                            bvhMeta.backingBytes >= 256ull &&
                            bvhMeta.backingBytes <= kMaxConservativeBvhBytes) {
                            conservativeBytes = (bvhMeta.backingBytes + 255ull) & ~255ull;
                        }
                    }
                }
                if (conservativeBytes >= 256ull && conservativeBytes <= kMaxConservativeBvhBytes) {
                    const uint64_t dstCpu =
                        pc_compat::mapped_identity::ResolveDirectReadableCpuVa(smallSlotMemoryWriteVa, 8u);
                    if (dstCpu != 0ull &&
                        pc_compat::mapped_identity::VerifyCpuRangeAccess(dstCpu, 8u, /*requireWritable=*/true)) {
                        uint64_t existingVal = 0ull;
                        if (pc_compat::uma_upload_detail::CopyUmaBytesGuarded(
                                reinterpret_cast<const void*>(static_cast<uintptr_t>(dstCpu)),
                                &existingVal, sizeof(existingVal)) &&
                            existingVal == 0ull) {
                            (void)pc_compat::uma_upload_detail::CopyUmaBytesGuarded(
                                &conservativeBytes,
                                reinterpret_cast<void*>(static_cast<uintptr_t>(dstCpu)),
                                sizeof(conservativeBytes));
                        }
                    }
                }
            }
            // A native resource uses the existing per-dispatch readback. Raw
            // pages are snapshotted at submission boundaries instead.
            self->slotMemoryRawWritePages.insert(smallSlotMemoryWriteVa >>
                pc_compat::ScarlettTranslatedPageDirectory::kPageShift);
        }
    }

    const bool planHasHalfViews = prep
        ? prep->planHasHalfViews
        : ((((plan.featureMask | plan.cs.featureMask) & pc_compat::translated_shader_cache::kFeatHalfViews) != 0u) ||
           plan.cs.HasHalfViews());
    bool halfViewsPreValid = true;
    if (planHasHalfViews) {
        if (prep) {
            if (!prep->halfViewsStaticValid) {
                halfViewsPreValid = false;
                udFailSubcase = prep->halfViewsFailIsLimit ? UdFailSubcase::TableLimit : UdFailSubcase::TableResolve;
                udTableResolveHr = prep->halfViewsFailIsLimit ? S_OK : E_INVALIDARG;
                udFailReason = prep->halfViewsStaticFailReason;
                failedUdSlot = prep->halfViewsStaticFailSlot;
            } else {
                for (const uint8_t reqSlot : prep->halfViewRequiredSlots) {
                    const auto staged = self->computeRecording.GetStagedTable(reqSlot);
                    if (!staged.bound || staged.titleHandle == 0ull) {
                        halfViewsPreValid = false;
                        udFailSubcase = UdFailSubcase::TableUnbound;
                        udFailReason = "translated-half-views-table-unbound";
                        failedUdSlot = reqSlot;
                        break;
                    }
                }
            }
        } else if (!plan.cs.HasHalfViews()) {
            halfViewsPreValid = false;
            udFailSubcase = UdFailSubcase::TableResolve;
            udTableResolveHr = E_INVALIDARG;
            udFailReason = "translated-half-views-missing-metadata";
        } else {
            constexpr UINT kMaxHalfViewSpan = 4096u;
            for (const auto& place : plan.cs.halfViews) {
                if (!place.IsDescriptorSlotAligned()) {
                    halfViewsPreValid = false;
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_INVALIDARG;
                    udFailReason = "translated-half-views-unaligned-place";
                    failedUdSlot = place.rootSlot;
                    break;
                }
                bool inUserDataTable = false;
                for (const auto& u : plan.cs.userData) {
                    if (u.rootKind == pc_compat::translated_shader_cache::kRootKindTable &&
                        u.slot == place.rootSlot) {
                        inUserDataTable = true;
                        break;
                    }
                }
                bool isRootDesc = false;
                for (const auto& rd : plan.rootDescriptors) {
                    if (rd.titleSlot == place.rootSlot) {
                        isRootDesc = true;
                        break;
                    }
                }
                const uint32_t relIdx = place.DescriptorIndex();
                if (place.rootSlot >= pc_compat::translated_shader_cache::kMinSyntheticRootSlot ||
                    !inUserDataTable || isRootDesc ||
                    !activeRoot->AcceptsDescriptorTable(place.rootSlot)) {
                    halfViewsPreValid = false;
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_INVALIDARG;
                    udFailReason = "translated-half-views-unsupported-slot";
                    failedUdSlot = place.rootSlot;
                    break;
                }
                if (relIdx == UINT32_MAX || relIdx + 1u > kMaxHalfViewSpan ||
                    (plan.viewHeapLimit != 0u && relIdx >= plan.viewHeapLimit)) {
                    halfViewsPreValid = false;
                    udFailSubcase = UdFailSubcase::TableLimit;
                    udFailReason = "translated-half-views-slot-oob";
                    failedUdSlot = place.rootSlot;
                    break;
                }
                const auto staged = self->computeRecording.GetStagedTable(place.rootSlot);
                if (!staged.bound || staged.titleHandle == 0ull) {
                    halfViewsPreValid = false;
                    udFailSubcase = UdFailSubcase::TableUnbound;
                    udFailReason = "translated-half-views-table-unbound";
                    failedUdSlot = place.rootSlot;
                    break;
                }
            }
        }
    }

    auto resolveTableSlot = [&](
        uint8_t titleSlot,
        const PreResolvedComputeBinding::TableSlotPlan* preTable,
        uint32_t& outHeapIndex,
        bool& outIsSampler) noexcept -> bool {
            const auto stagedTable = self->computeRecording.GetStagedTable(titleSlot);
            if (!stagedTable.bound || !descriptors) {
                udFailSubcase = UdFailSubcase::TableUnbound;
                return false;
            }
            const UINT64 titleHandle = stagedTable.titleHandle;
            std::array<uint32_t, 64u> fallbackHalfViewSlots{};
            std::span<const uint32_t> halfViewRelSlots{};
            uint32_t halfRequiredSpan = 0u;
            uint64_t halfViewSig = 0ull;
            bool boundedTable = false;
            bool shaderMayReadCbv = false;
            bool tableMayAccessBufferSrv = true;
            bool tableMayAccessTextureSrv = true;
            bool tableMayAccessUav = true;
            bool tableHasExactAccessFlags = false;
            bool reqFullSpan = false;
            bool samplerTable = false;
            bool slotHasHalfViews = false;
            UINT shaderSpanDescriptors = 0u;
            UINT tableCount = 0u;
            const auto tableSpan = plan.cs.TableSpan(titleSlot);
            if (preTable && prep) {
                if (preTable->halfViewStaticError) {
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_INVALIDARG;
                    tableFailure = preTable->halfViewStaticFailReason;
                    return false;
                }
                boundedTable = preTable->boundedTable;
                shaderMayReadCbv = preTable->shaderMayReadCbv;
                tableMayAccessBufferSrv = preTable->mayAccessBufferSrv;
                tableMayAccessTextureSrv = preTable->mayAccessTextureSrv;
                tableMayAccessUav = preTable->mayAccessUav;
                tableHasExactAccessFlags = preTable->hasExactAccessFlags;
                reqFullSpan = preTable->reqFullSpan;
                samplerTable = preTable->samplerTable;
                slotHasHalfViews = preTable->slotHasHalfViews;
                shaderSpanDescriptors = preTable->shaderSpanDescriptors;
                tableCount = preTable->baseTableCount;
                halfRequiredSpan = preTable->halfRequiredSpan;
                halfViewSig = preTable->halfViewSig;
                halfViewRelSlots = prep->HalfViewSlotsFor(*preTable);
            } else {
                boundedTable =
                    activeRoot->AcceptsDescriptorTable(titleSlot) &&
                    !activeRoot->params[titleSlot].tableHasUnboundedRange &&
                    activeRoot->params[titleSlot].tableDescriptorCount != 0u;
                const bool rootHasCbv = activeRoot->TableHasCbvRange(titleSlot);
                const auto& shaderSpan = tableSpan;
                shaderSpanDescriptors = shaderSpan.descriptors;
                constexpr UINT kMaxHalfViewSpan = 4096u;
                const UINT rawBoundedCount = boundedTable
                    ? activeRoot->params[titleSlot].tableDescriptorCount
                    : 0u;
                uint32_t halfViewCount = 0u;
                uint32_t halfUnalignedCount = 0u;
                if (planHasHalfViews) {
                    if (!pc_compat::CollectHalfViewRelativeSlotsForTable(
                            plan.cs.halfViews, titleSlot, 0u,
                            fallbackHalfViewSlots.data(), static_cast<uint32_t>(fallbackHalfViewSlots.size()),
                            halfViewCount, &halfRequiredSpan, &halfUnalignedCount) ||
                        halfUnalignedCount != 0u) {
                        udFailSubcase = UdFailSubcase::TableResolve;
                        udTableResolveHr = E_INVALIDARG;
                        tableFailure = "half-view-invalid-places";
                        return false;
                    }
                }
                halfViewRelSlots = std::span<const uint32_t>(fallbackHalfViewSlots.data(), halfViewCount);
                slotHasHalfViews = !halfViewRelSlots.empty();
                if (slotHasHalfViews && (halfRequiredSpan == 0u || halfRequiredSpan > kMaxHalfViewSpan)) {
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_INVALIDARG;
                    tableFailure = "half-view-invalid-span";
                    return false;
                }
                halfViewSig = slotHasHalfViews
                    ? pc_compat::ComputeHalfViewOverrideSignature(halfViewRelSlots)
                    : 0ull;
                if (shaderSpan.descriptors != 0u) {
                    tableCount = shaderSpan.descriptors;
                } else if (boundedTable) {
                    tableCount = rawBoundedCount;
                } else {
                    tableCount = activeRoot->EstimateTableDescriptorCount(titleSlot, 64u, UINT_MAX);
                }
                if (slotHasHalfViews) {
                    tableCount = (std::max)(tableCount, halfRequiredSpan);
                }
                tableHasExactAccessFlags = shaderSpan.HasExactAccessFlags();
                shaderMayReadCbv = tableHasExactAccessFlags
                    ? shaderSpan.MayAccessCbv()
                    : ((shaderSpan.descriptors != 0u) ? shaderSpan.hasCbv : rootHasCbv);
                tableMayAccessBufferSrv = shaderSpan.MayAccessBufferSrv();
                tableMayAccessTextureSrv = shaderSpan.MayAccessTextureSrv();
                tableMayAccessUav = shaderSpan.MayAccessAnyUav();
                reqFullSpan = slotHasHalfViews || shaderSpan.descriptors != 0u || boundedTable;
                samplerTable = activeRoot->AcceptsDescriptorTable(titleSlot) &&
                    !activeRoot->params[titleSlot].ranges.empty() &&
                    activeRoot->params[titleSlot].ranges.front().rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
            }
            const uint8_t rawUavDwordMask = !samplerTable && !slotHasHalfViews
                ? tableSpan.rawUavDwordMask : uint8_t{0u};
            // This preparation visits buffer and texture UAVs in one pass.
            constexpr uint8_t kAnyUavAccess = pc_compat::kShaderTableAccessBufferUav |
                pc_compat::kShaderTableAccessTextureUav;
            const auto requestedAccess = static_cast<uint8_t>(
                (tableMayAccessBufferSrv ? pc_compat::kShaderTableAccessBufferSrv : 0u) |
                (tableMayAccessTextureSrv ? pc_compat::kShaderTableAccessTextureSrv : 0u) |
                (tableMayAccessUav ? kAnyUavAccess : 0u));
            failedRequestedCount = tableCount;
            failedHalfSpan = halfRequiredSpan;
            OptResolvedTableInfo* reused = nullptr;
            for (UINT c = 0u; c < dispatchTableCount; ++c) {
                auto& candidate = dispatchTables[c];
                if (candidate.titleHandle == titleHandle &&
                    candidate.requestedCount == tableCount &&
                    candidate.halfViewSig == halfViewSig &&
                    candidate.rawUavDwordMask == rawUavDwordMask &&
                    (!reqFullSpan || candidate.resolvedCount >= tableCount) &&
                    (candidate.isSampler || !shaderMayReadCbv || candidate.cbvVerified)) {
                    reused = &candidate;
                    break;
                }
            }
            uint8_t pendingAccess = requestedAccess;
            if (reused != nullptr) {
                pendingAccess &= static_cast<uint8_t>(~reused->preparedAccess);
                // A second root slot may share the lease but consume different
                // ordinals. Still check its page identities and SRV/UAV aliases.
                if ((reused->isSampler || pendingAccess == 0u) && !guestBvh) {
                    outHeapIndex = reused->heapIndex;
                    outIsSampler = reused->isSampler;
                    return true;
                }
            }
            const bool prepareBufferReads = (pendingAccess & pc_compat::kShaderTableAccessBufferSrv) != 0u;
            const bool prepareTextureReads = (pendingAccess & pc_compat::kShaderTableAccessTextureSrv) != 0u;
            const bool prepareUavAccess = (pendingAccess & kAnyUavAccess) != 0u;

            auto& scan = state.scratchScan;
            std::array<pc_compat::ScarlettDescriptorBridge::CpuMirrorToken,
                       kTableScanBatchSlots> scanPrefix;
            std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens{};
            bool cbvVerified = false;

            D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle{};
            ID3D12DescriptorHeap* visibleHeap = nullptr;
            UINT heapIdx = 0u;
            D3D12_DESCRIPTOR_HEAP_TYPE heapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease> lease;
            UINT resolvedCount = 0u;

            // R116 continuation: try reuse-only fast resolve before scanning
            // only when the complete span and the access range are already
            // proven without guest bytes: a full-span request, exact shader
            // access flags with no UAV/texture access, no half views, no
            // dynamic or global-heap indexing, and a small mirrored table.
            // reuseOnly reuses an existing lease without materialization,
            // staging, or allocation; only its DXGI_ERROR_NOT_FOUND miss
            // falls through to the scan + full resolve below, and every
            // other failure propagates without being downgraded to a miss.
            constexpr UINT kFastResolveMaxTableCount = 384u;
            const bool canTryFastResolve = reused == nullptr && !samplerTable && !slotHasHalfViews &&
                halfViewRelSlots.empty() && reqFullSpan && tableCount != 0u &&
                tableCount <= kFastResolveMaxTableCount && rawUavDwordMask == 0u &&
                !indexesGlobalHeap && !tableSpan.IsDynamicSpan() &&
                descriptors->CpuCopyMirrorEnabled() && tableHasExactAccessFlags &&
                !tableMayAccessUav && !tableMayAccessTextureSrv;
            bool fastResolved = false;
            bool fastFailurePropagates = false;
            if (canTryFastResolve) {
                const bool fastRequireCbvSnapshot = shaderMayReadCbv;
                HRESULT fastHr = S_OK;
                {
                    ScopedPhaseTimer subUdRes(GetPhaseProfileCounters().computeSubUdResolveTicks);
                    fastHr = binding_detail::ResolveTranslatedTable(
                        *descriptors, titleHandle, tableCount,
                        (std::max)(1u, shaderSpanDescriptors), true, fastRequireCbvSnapshot,
                        {}, std::span<const UINT>{}, gpuHandle, visibleHeap, heapIdx, heapType,
                        lease, resolvedCount, rawUavDwordMask, {}, true);
                }
                if (SUCCEEDED(fastHr) && visibleHeap && resolvedCount == tableCount &&
                    heapType == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
                    visibleHeap == state.viewHeap &&
                    (plan.viewHeapLimit == 0u || heapIdx < plan.viewHeapLimit)) {
                    fastResolved = true;
                    udTableResolveHr = fastHr;
                    cbvVerified = fastRequireCbvSnapshot;
                } else {
                    // A miss (including a successful reuse whose heap/span
                    // does not satisfy this binding) falls through to the
                    // scan + full resolve; real failures propagate.
                    if (FAILED(fastHr) && fastHr != DXGI_ERROR_NOT_FOUND) {
                        fastFailurePropagates = true;
                        udTableResolveHr = fastHr;
                    }
                    lease.Reset();
                    gpuHandle = {};
                    visibleHeap = nullptr;
                    heapIdx = 0u;
                    heapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
                    resolvedCount = 0u;
                }
            }
            if (reused != nullptr) {
                // The earlier root slot proved the heap, span and lease, but
                // it only prepared the kinds of accesses its shader used.
                heapIdx = reused->heapIndex;
                resolvedCount = reused->resolvedCount;
                scan.ResetPreservingCapacity();
                const bool needsTokenScan = !reused->lease ||
                    (prepareUavAccess && !reused->lease->HasPublishedUavBindings());
                if (needsTokenScan && descriptors->CpuCopyMirrorEnabled()) {
                    ScanDescriptorTableTokensInto(titleHandle, resolvedCount, true, scanPrefix, scan);
                    preScannedTokens = std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken>(
                        scanPrefix.data(), scan.prefixTokenCount);
                }
            } else if (!fastResolved && !fastFailurePropagates) {
                pc_compat::ScarlettDescriptorBridge::MirrorMetadataVersion scanVersionBefore{};
                bool scanVersionCaptured = false;
                pc_compat::ScarlettDescriptorBridge::TableMutationStamp scanStampBefore{};
                bool scanStampCaptured = false;
                if (!samplerTable && descriptors->CpuCopyMirrorEnabled()) {
                    scanVersionBefore = descriptors->ReadMirrorMetadataVersion();
                    scanVersionCaptured = true;
                    // Sampled before the scan so bridge-side trust can reject
                    // tokens written between the scan and resolve.
                    scanStampCaptured = descriptors->TrySnapshotTableMutationStamp(
                        titleHandle, tableCount,
                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, scanStampBefore);
                    ScanDescriptorTableTokensInto(titleHandle, tableCount, true, scanPrefix, scan);
                } else {
                    scan.ResetPreservingCapacity();
                }
                preScannedTokens = scan.valid
                    ? std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken>(
                          scanPrefix.data(), scan.prefixTokenCount)
                    : std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken>{};
                // Only a complete scan can prove that the table has no CBVs.
                const bool cbvsAbsent = scan.valid && scan.scannedCount == tableCount &&
                    !scan.hasCbvToken && !scan.hasNonTokenNonZero;
                const bool effectiveRequireCbvSnapshot =
                    (shaderMayReadCbv || (!tableHasExactAccessFlags && shaderSpanDescriptors == 0u && scan.hasCbvToken)) && !cbvsAbsent;
                cbvVerified = cbvsAbsent || effectiveRequireCbvSnapshot;
                const bool scannedPrefix = scan.valid && !scan.hasNonTokenNonZero;
                const UINT minimumCount = (std::max)({1u, shaderSpanDescriptors, halfRequiredSpan,
                    scannedPrefix ? scan.populatedEnd : 1u});
                const UINT requestedCount = !reqFullSpan && scannedPrefix
                    ? (std::min)(tableCount, (std::max)(minimumCount, 256u)) : tableCount;
                constexpr UINT stepDownCounts[] = {256u, 64u};
                std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> resolveScanTokens{};
                if (scanVersionCaptured && scannedPrefix && scan.scannedCount >= requestedCount &&
                    preScannedTokens.size() >= requestedCount && halfViewRelSlots.empty() &&
                    descriptors->ReadMirrorMetadataVersion() == scanVersionBefore) {
                    resolveScanTokens = preScannedTokens.first(requestedCount);
                }
                {
                    ScopedPhaseTimer subUdRes(GetPhaseProfileCounters().computeSubUdResolveTicks);
                    udTableResolveHr = binding_detail::ResolveTranslatedTable(
                        *descriptors, titleHandle, requestedCount, minimumCount,
                        reqFullSpan, effectiveRequireCbvSnapshot, halfViewRelSlots,
                        scannedPrefix ? std::span<const UINT>{stepDownCounts} : std::span<const UINT>{},
                        gpuHandle, visibleHeap, heapIdx, heapType, lease, resolvedCount, rawUavDwordMask,
                        resolveScanTokens, false, scanStampCaptured ? &scanStampBefore : nullptr);
                }
            } else {
                scan.ResetPreservingCapacity();
            }
            const bool isSampler = (heapType == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
            if (reused == nullptr) {
                if (FAILED(udTableResolveHr) || !visibleHeap) {
                    udFailSubcase = UdFailSubcase::TableResolve;
                    tableFailure = udTableResolveHr == E_OUTOFMEMORY ? "descriptor-lease-oom" : "descriptor-resolve";
                    return false;
                }
                if ((heapType != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && !isSampler) ||
                    (slotHasHalfViews && isSampler)) {
                    udFailSubcase = UdFailSubcase::TableLimit;
                    return false;
                }
                if (visibleHeap != (isSampler ? state.samplerHeap : state.viewHeap)) {
                    udFailSubcase = UdFailSubcase::TableHeapBound;
                    return false;
                }
                if (!isSampler && plan.viewHeapLimit != 0u && heapIdx >= plan.viewHeapLimit) {
                    udFailSubcase = UdFailSubcase::TableLimit;
                    return false;
                }
            }
            if (plan.RequiresNativeViews() &&
                (isSampler || (reused && reused->isSampler) ||
                 !MatchesNativeViewsImpl(plan.nativeViews,titleSlot,resolvedCount,*descriptors,
                    reused ? reused->lease : lease.Get(), titleHandle, state.viewHeap, viewMask,
                    nullptr,nullptr,guestBvh ? &guestBindings : nullptr))) {
                udFailSubcase = UdFailSubcase::TableResolve;
                udTableResolveHr = E_INVALIDARG;
                tableFailure = "native-table-view";
                return false;
            }
            AliasTableScanGap* scanGap = nullptr;
            // Keep the first gap observed by the production writer scan.
            if (traceAliasScanGap && !isSampler && prepareUavAccess && !aliasScanEvidence.gap.reason) {
                scanGap = &aliasScanEvidence.gap;
                aliasScanEvidence.titleHandle = titleHandle;
                aliasScanEvidence.titleSlot = titleSlot;
                aliasScanEvidence.heapIndex = heapIdx;
                aliasScanEvidence.requested = tableCount;
                aliasScanEvidence.resolved = resolvedCount;
                aliasScanEvidence.hasLease = reused ? reused->lease != nullptr : lease != nullptr;
            }
            if (!isSampler && prepareUavAccess &&
                ((!reqFullSpan && shaderSpanDescriptors == 0u) ||
                 (resolvedCount < tableCount &&
                  (!scan.valid || scan.scannedCount < tableCount || scan.hasNonTokenNonZero ||
                   resolvedCount < scan.populatedEnd)))) {
                anyUnscannedViewTable = true;
                if (scanGap) scanGap->Note("table-span-unproven");
            }
            if (slotHasHalfViews && reused == nullptr) {
                D3D12_CPU_DESCRIPTOR_HANDLE staging{};
                const bool coversHalfViews = lease ? lease->Count() >= halfRequiredSpan :
                    descriptors->TryResolveGpuToStagingCpu(titleHandle, halfRequiredSpan, staging);
                if (resolvedCount < halfRequiredSpan || !coversHalfViews) {
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_INVALIDARG;
                    tableFailure = "half-view-truncated-range";
                    return false;
                }
                if (plan.viewHeapLimit != 0u &&
                    UINT64{heapIdx} + UINT64{halfRequiredSpan} > UINT64{plan.viewHeapLimit}) {
                    udFailSubcase = UdFailSubcase::TableLimit;
                    return false;
                }
            }

            const auto* storedLeasePtr = reused ? reused->lease : nullptr;
            if (lease) {
                storedLeasePtr = lease.Get();
                if (self->AppendDynamicTableLeaseUnique(std::move(lease)) == UINT_MAX) {
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_OUTOFMEMORY;
                    return false;
                }
                addUavShadowLease(storedLeasePtr);
            }
            if (!isSampler) {
                const bool isDirectVis = (storedLeasePtr == nullptr);
                if (isDirectVis) {
                    self->hasUnleasedDirectViewTable = true;
                }
                const bool publishedUavs = storedLeasePtr && storedLeasePtr->HasPublishedUavBindings();
                // Materialization can replace lazy/packed descriptors. A pre-resolve
                // token snapshot must not drive barriers or resource ownership after
                // the bridge has changed the slot's backing.
                const bool rescanned = reused == nullptr && scan.valid && scan.NeedsPostResolveScan();
                if (rescanned) {
                    ScanDescriptorTableTokensInto(titleHandle, resolvedCount, true, scanPrefix, scan);
                    preScannedTokens = scan.valid
                        ? std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken>(
                            scanPrefix.data(), scan.prefixTokenCount)
                        : std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken>{};
                }
                if (!scan.valid && prepareUavAccess && !publishedUavs) {
                    anyUnscannedViewTable = true;
                    // A failed bulk read has no known failing relative slot.
                    if (scanGap) scanGap->Note(rescanned ? "post-resolve-scan-invalid" : "pre-resolve-scan-invalid");
                }
                recordViewAccess(titleHandle, resolvedCount, scan, preScannedTokens, storedLeasePtr,
                    prepareTextureReads, prepareUavAccess, scanGap);
                if (publishedUavs && reused == nullptr) {
                    // Defer buffer UAV ownership to submission time (after this batch's UMA
                    // prologue) unconditionally for every dynamic lease carrying published UAVs
                    // (matching R34 full-lease submission publication without tableMayAccessUav
                    // or resolvedCount truncation).
                    RecordListDeferredLeaseUavWrites(
                        tableRefreshCtx.device, self, self->bindingIdentity,
                        self->recordingGeneration, storedLeasePtr);
                } else if (!publishedUavs && prepareUavAccess && scan.valid && !scan.uavTokens.empty()) {
                    struct DirectUavSeenEntry {
                        const void* list = nullptr;
                        UINT64 recGen = 0ull;
                        UINT64 handle = 0ull;
                        UINT count = 0u;
                        uint64_t reclaimEpoch = 0ull;
                        uint64_t mirrorEpoch = 0ull;
                    };
                    static thread_local std::array<DirectUavSeenEntry, 32u> s_directUavSeen{};
                    static thread_local uint32_t s_directUavVictim = 0u;
                    const uint64_t curReclaimEp = pc_compat::GpuWrittenResourceTracker::Instance().CpuReclaimEpoch();
                    const uint64_t curMirrorEp = descriptors ? descriptors->DirectMirrorCacheEpoch() : 0ull;
                    bool alreadyRecorded = false;
                    for (const auto& e : s_directUavSeen) {
                        if (e.list == self && e.recGen == self->recordingGeneration &&
                            e.handle == titleHandle && e.count == resolvedCount &&
                            e.reclaimEpoch == curReclaimEp && e.mirrorEpoch == curMirrorEp) {
                            alreadyRecorded = true;
                            break;
                        }
                    }
                    if (!alreadyRecorded) {
                        for (const auto& uavTok : scan.uavTokens) {
                            ComPtr<ID3D12Resource> uavRes;
                            bool isNull = false;
                            bool mayHaveCounter = false;
                            D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
                            if (pc_compat::scarlett_compute::ResolveComputeUavTokenResource(
                                    descriptors, uavTok, uavRes, isNull, &uavDesc, &mayHaveCounter) &&
                                !isNull && uavRes) {
                                const bool isBufUav =
                                    (uavDesc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) ||
                                    (uavDesc.ViewDimension == D3D12_UAV_DIMENSION_UNKNOWN &&
                                     uavRes->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
                                if (isBufUav) {
                                    RecordListDeferredGpuUavWrite(
                                        tableRefreshCtx.device, self, self->bindingIdentity,
                                        self->recordingGeneration, uavRes.Get(),
                                        uavDesc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER ? &uavDesc : nullptr);
                                }
                                if (mayHaveCounter &&
                                    pc_compat::ScarlettDescriptorBridge::IsPendingRawToken(uavTok)) {
                                    pc_compat::ScarlettDescriptorBridge::CpuMirrorToken resolved{};
                                    pc_compat::ScarlettDescriptorBridge::PendingRawMaterializeResult pendRes{};
                                    if (descriptors->ResolvePendingRawTokenForExternal(
                                            uavTok, resolved, &pendRes) &&
                                        pendRes.ok && pendRes.counter) {
                                        RecordListDeferredGpuUavWrite(
                                            tableRefreshCtx.device, self, self->bindingIdentity,
                                            self->recordingGeneration, pendRes.counter.Get(), nullptr);
                                    }
                                }
                            }
                        }
                        s_directUavSeen[s_directUavVictim++ & 31u] = DirectUavSeenEntry{
                            self, self->recordingGeneration, titleHandle, resolvedCount,
                            curReclaimEp, curMirrorEp};
                    }
                }
                if (isDirectVis && (prepareUavAccess || prepareTextureReads)) {
                    addDirectUavShadowTable(titleHandle, resolvedCount);
                }
                const HRESULT refreshHr = maybeRefreshTableUma(
                    titleHandle, resolvedCount, scan.valid ? &scan : nullptr, preScannedTokens,
                    prepareBufferReads, prepareTextureReads, storedLeasePtr);
                if (FAILED(refreshHr)) {
                    self->RecordFailure("ComputeTableUmaRefresh", 0u, nullptr, refreshHr, titleHandle, resolvedCount);
                    return false;
                }
            }
            if (reused != nullptr) {
                reused->preparedAccess |= pendingAccess;
            } else if (dispatchTableCount < dispatchTables.size()) {
                dispatchTables[dispatchTableCount++] = OptResolvedTableInfo{
                    titleHandle, tableCount, heapIdx, isSampler, halfViewSig, resolvedCount,
                    cbvVerified, rawUavDwordMask, requestedAccess, storedLeasePtr};
            }
            outHeapIndex = heapIdx;
            outIsSampler = isSampler;
            return true;
    };

    bool udOk = false;
    if (halfViewsPreValid) {
        if (prep && prep->canUseFastPack) {
            namespace cache = pc_compat::translated_shader_cache;
            udCount = prep->effectiveUdCount;
            std::memset(udDwords.data(), 0, static_cast<size_t>(udCount) * sizeof(uint32_t));
            udOk = true;
            // 1. Coalesced root-constant runs (one staged lookup per run).
            for (const auto& run : prep->constRuns) {
                const UINT32* ptr = nullptr;
                UINT stagedCount = 0u;
                if (self->computeRecording.TryGetStagedConstantsPadded(run.titleSlot, ptr, stagedCount) && ptr) {
                    for (UINT ci = 0u; ci < run.count; ++ci) {
                        const UINT src = UINT{run.srcDword} + ci;
                        udDwords[UINT{run.destUdIndex} + ci] = (src < stagedCount) ? ptr[src] : 0u;
                    }
                } else if (run.rootAllowsZeroFallback &&
                           UINT32{run.srcDword} + UINT32{run.count} <= run.rootNum32BitValues &&
                           (anyRootBindingStaged || IndirectSuppliesConstants(
                               execIn.guestConstantArgs, run.titleSlot, run.srcDword, run.count))) {
                    // Zero-initialized above; the GPU supplies any covered words.
                } else {
                    udFailSubcase = UdFailSubcase::Const;
                    failedUdSlot = run.titleSlot;
                    udFailReason = "translated-unbound-root-constant";
                    udOk = false;
                    break;
                }
            }
            // 2. Pre-resolved unique descriptor-table slots.
            if (udOk) {
                for (const auto& t : prep->tables) {
                    uint32_t heapIndex = 0u;
                    bool isSampler = false;
                    if (!resolveTableSlot(t.titleSlot, &t, heapIndex, isSampler)) {
                        failedUdSlot = t.titleSlot;
                        udFailReason = "translated-unresolved-descriptor-table";
                        udOk = false;
                        break;
                    }
                    const uint32_t offsetBytes = heapIndex * (isSampler ? 16u : 32u);
                    for (uint8_t k = 0u; k < t.udIndexCount; ++k) {
                        udDwords[t.udIndices[k]] = offsetBytes;
                    }
                }
            }
            // 3. Pre-filtered special user-data entries (empty for most shaders).
            if (udOk && !prep->specialUds.empty()) {
                bool hasCachedRootVa = false;
                uint8_t cachedRootSlot = 0u;
                uint64_t cachedRootVa = 0ull;
                for (const auto& su : prep->specialUds) {
                    switch (su.otherCode) {
                    case cache::kUserMemoryBase:
                        if (!specialCtx.hasMemoryHeapBase) {
                            failedUdSlot = su.slot;
                            udFailReason = "translated-special-memory-base-unsupported";
                            udOk = false;
                        } else {
                            udDwords[su.udIndex] = specialCtx.memoryHeapBaseSlot;
                        }
                        break;
                    case cache::kUserViewAddressLo:
                    case cache::kUserViewAddressHi: {
                        uint64_t titleVa = 0ull;
                        if (!specialCtx.resolveViewAddress(specialCtx.context, su.slot, su.dword, titleVa)) {
                            if (guestBvh) {
                                failedUdSlot=su.slot;
                                udFailReason="native-bvh-view-address";
                                udOk=false;
                                break;
                            }
                            titleVa = 0ull;
                        }
                        udDwords[su.udIndex] = (su.otherCode == cache::kUserViewAddressLo)
                            ? static_cast<uint32_t>(titleVa & 0xFFFFFFFFull)
                            : static_cast<uint32_t>(titleVa >> 32u);
                        break;
                    }
                    case cache::kUserViewBias: {
                        // Mirrors FillTranslatedUserDataDwords: a set resolver must
                        // succeed. With no resolver, the zero placeholder is
                        // overwritten after AcquireBoundedRootView when bounded
                        // root descriptors bind.
                        if (specialCtx.resolveViewBias) {
                            uint32_t biasBytes = 0u;
                            if (!specialCtx.resolveViewBias(specialCtx.context, su.slot, biasBytes)) {
                                failedUdSlot = su.slot;
                                udFailReason = "translated-unresolved-view-bias";
                                udOk = false;
                                break;
                            }
                            udDwords[su.udIndex] = biasBytes;
                        }
                        break;
                    }
                    case cache::kUserRtGeometryHeapBase:
                        // Populated when the matching native TLAS is retained.
                        break;
                    case cache::kUserRootAddressLo:
                    case cache::kUserRootAddressHi: {
                        uint64_t titleVa = 0ull;
                        if (hasCachedRootVa && cachedRootSlot == su.slot) {
                            titleVa = cachedRootVa;
                        } else {
                            // Required address, matching FillTranslatedUserDataDwords:
                            // a failed resolve or a zero result (bound slot with a
                            // zero VA) must never pack as a null root address.
                            if (!OptSpecialUdHelper::ResolveRootAddress(&specialHelper, su.slot, titleVa) ||
                                titleVa == 0ull) {
                                failedUdSlot = su.slot;
                                udFailReason = "translated-unresolved-root-address";
                                udOk = false;
                                break;
                            }
                            hasCachedRootVa = true;
                            cachedRootSlot = su.slot;
                            cachedRootVa = titleVa;
                        }
                        udDwords[su.udIndex] = (su.otherCode == cache::kUserRootAddressLo)
                            ? static_cast<uint32_t>(titleVa & 0xFFFFFFFFull)
                            : static_cast<uint32_t>(titleVa >> 32u);
                        break;
                    }
                    case cache::kUserDispatchThreadsX:
                        udDwords[su.udIndex] = specialCtx.dispatchThreadsX;
                        break;
                    case cache::kUserDispatchGroupOffsetX:
                        udDwords[su.udIndex] = specialCtx.dispatchGroupOffsetX;
                        break;
                    case cache::kUserNanSlot:
                        udDwords[su.udIndex] = 0u;
                        break;
                    case cache::kUserBvhEmpty:
                        udDwords[su.udIndex] = specialCtx.bvhEmpty ? 1u : 0u;
                        break;
                    default:
                        failedUdSlot = su.slot;
                        udFailReason = "translated-special-userdata-unsupported";
                        udOk = false;
                        break;
                    }
                    if (!udOk) {
                        break;
                    }
                }
            }
        } else {
            udOk = pc_compat::translated_shader_cache::FillTranslatedUserDataDwords(
                plan.cs,
                [&](uint8_t titleSlot, uint32_t dwordIdx, uint32_t& outVal) noexcept -> bool {
                    if (dwordIdx >= pc_compat::scarlett_compute::StagedRootConstants::kMaxDwordsPerParam) {
                        udFailSubcase = UdFailSubcase::Const;
                        return false;
                    }
                    const UINT32* ptr = nullptr;
                    UINT stagedCount = 0u;
                    if (self->computeRecording.TryGetStagedConstantsPadded(titleSlot, ptr, stagedCount) && ptr) {
                        outVal = (dwordIdx < stagedCount) ? ptr[dwordIdx] : 0u;
                        return true;
                    }
                    if (activeRoot->Accepts32BitConstants(titleSlot,1u,dwordIdx) &&
                        (anyRootBindingStaged || IndirectSuppliesConstants(
                            execIn.guestConstantArgs,titleSlot,dwordIdx,1u))) {
                        outVal = 0u;
                        return true;
                    }
                    udFailSubcase = UdFailSubcase::Const;
                    return false;
                },
                [&](uint8_t titleSlot, uint32_t& outHeapIndex, bool& outIsSampler) noexcept -> bool {
                    return resolveTableSlot(titleSlot, nullptr, outHeapIndex, outIsSampler);
                },
                udDwords, udCount, &failedUdSlot, &udFailReason, &specialCtx);
        }
    }

    if (udOk && nativeMemory) {
        // Both fast and generic paths must have checked the exact table
        // lease and packed the same address as PrepareForDispatch.
        for (const auto& u:plan.cs.userData) {
            namespace cache=translated_shader_cache;
            if (u.rootKind!=cache::kRootKindOther) continue;
            if (u.otherCode==cache::kUserMemoryBase) {
                if (u.index>=udCount || udDwords[u.index]!=memBinding.memoryHeapBaseSlot) {
                    udOk=false;
                    failedUdSlot=u.slot;
                    udFailReason="native-memory-base";
                    break;
                }
                continue;
            }
            if (u.otherCode!=cache::kUserViewAddressLo && u.otherCode!=cache::kUserViewAddressHi) continue;
            const auto* e=guestBindings.Find(u.slot,u.dword);
            if (!e || !e->checked || u.index>=udCount ||
                udDwords[u.index]!=UINT(e->va>>(u.otherCode==cache::kUserViewAddressLo ? 0 : 32))) {
                udOk=false;
                failedUdSlot=u.slot;
                udFailReason="native-bvh-unverified-view";
                break;
            }
        }
    }
    if (!udOk) {
        self->RollbackDynamicTableLeases(leasesBefore);
        if (FAILED(self->recordingStatus)) {
            outReport = {Outcome::StrictRejected, self->recordingStatus, "table-uma-refresh-failed"};
            return true;
        }
        translatedCounters.skipUserData.fetch_add(1ull, std::memory_order_relaxed);
        switch (udFailSubcase) {
        case UdFailSubcase::Const:
            translatedCounters.skipUdConst.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case UdFailSubcase::TableUnbound:
            translatedCounters.skipUdTableUnbound.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case UdFailSubcase::TableResolve: {
            const auto sample = translatedCounters.skipUdTableResolve.fetch_add(
                1ull, std::memory_order_relaxed) + 1ull;
            if ((sample <= 16ull || std::has_single_bit(sample)) && pc_compat::TraceEnabled()) {
                const auto staged = self->computeRecording.GetStagedTable(failedUdSlot);
                const auto& hash = plan.sourceSha256;
                pc_compat::Trace(
                    "[pc_compat][translated-compute] table-resolve sample=%llu cs=%02X%02X%02X%02X "
                    "slot=%u handle=0x%llX "
                    "req=%u halfSpan=%u hr=0x%08lX reason=%s indirect=%u",
                    static_cast<unsigned long long>(sample),
                    static_cast<UINT>(hash[0]), static_cast<UINT>(hash[1]),
                    static_cast<UINT>(hash[2]), static_cast<UINT>(hash[3]),
                    static_cast<UINT>(failedUdSlot),
                    static_cast<unsigned long long>(staged.titleHandle),
                    failedRequestedCount, failedHalfSpan, static_cast<DWORD>(udTableResolveHr),
                    tableFailure ? tableFailure : udFailReason, execIn.isIndirect ? 1u : 0u);
            }
            break;
        }
        case UdFailSubcase::TableHeapBound:
            translatedCounters.skipUdTableHeapBound.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case UdFailSubcase::TableLimit:
            translatedCounters.skipUdTableLimit.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case UdFailSubcase::None:
            break;
        }
        return rejectDispatch(udFailReason, &counters.skippedUnresolvedTable, failedUdSlot);
    }

    namespace cache = pc_compat::translated_shader_cache;
    constexpr size_t kMaxRootDescs = pc_compat::scarlett_compute::ComputeCommandRecording::kMaxRootTables;
    if (plan.rootDescriptors.size() > kMaxRootDescs) {
        self->RollbackDynamicTableLeases(leasesBefore);
        return rejectDispatch("translated-too-many-root-descs", &counters.skippedMissingRootOrMismatch);
    }
    std::array<pc_compat::scarlett_compute::ResolvedRootGpuVa, kMaxRootDescs> resolvedVas{};
    std::array<D3D12_GPU_DESCRIPTOR_HANDLE, kMaxRootDescs> boundedTables{};
    bool hasUmaPoolRoots = false;
    const size_t rootWriterBegin = aliasWriters.size();
    for (size_t i = 0u; i < plan.rootDescriptors.size(); ++i) {
        const auto& rd = plan.rootDescriptors[i];
        if (rd.titleSlot == pc_compat::translated_shader_cache::kSlotDynamicTlasRegister &&
            rd.paramType == D3D12_ROOT_PARAMETER_TYPE_SRV) {
            const bool withGeometry = (plan.featureMask &
                pc_compat::translated_shader_cache::kFeatHwRtTrianglePositions) != 0u;
            if (!ResolveDynamicTlasMap(*self, state, resolveCtx.desktopDevice, withGeometry,
                    resolvedVas[i].gpuVirtualAddress)) {
                self->RollbackDynamicTableLeases(leasesBefore);
                return rejectDispatch("translated-dynamic-tlas-map-unavailable",
                    &counters.skippedUnbackedRootVa, rd.titleSlot, rd.paramType);
            }
            continue;
        }
        if (cache::IsHwRtTriangleInstanceSlot(rd.titleSlot) && rd.paramType == D3D12_ROOT_PARAMETER_TYPE_SRV) {
            // The TLAS branch binds both views from one retained version.
            continue;
        }
        if (pc_compat::translated_shader_cache::IsHwRtTlasRootSlot(rd.titleSlot) &&
            rd.paramType == D3D12_ROOT_PARAMETER_TYPE_SRV) {
            const auto* tb = plan.cs.FindTlasBinding(rd.titleSlot);
            if (!tb) {
                self->RollbackDynamicTableLeases(leasesBefore);
                translatedCounters.skipRootDesc.fetch_add(1ull, std::memory_order_relaxed);
                return rejectDispatch("translated-missing-tlas-binding", &counters.skippedMissingRootOrMismatch,
                                      rd.titleSlot, rd.paramType, 0ull);
            }
            uint64_t consoleTlasVa = 0ull;
            const auto tlasTable = self->computeRecording.GetStagedTable(tb->tableSlot);
            if (!tlasTable.bound || !binding_detail::ResolveTableTlasTitleVaFromHandle(
                    self, tlasTable.titleHandle, tb->tableDword, consoleTlasVa)) {
                self->RollbackDynamicTableLeases(leasesBefore);
                translatedCounters.skipRootDesc.fetch_add(1ull, std::memory_order_relaxed);
                return rejectDispatch("translated-invalid-tlas-descriptor", &counters.skippedMissingRootOrMismatch,
                                      tb->tableSlot, D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, tlasTable.titleHandle);
            }
            ID3D12Device* dev = resolveCtx.desktopDevice;
            ComPtr<ID3D12Device> fallbackDev;
            if (!dev && SUCCEEDED(desktop->GetDevice(IID_PPV_ARGS(fallbackDev.GetAddressOf())))) {
                dev = fallbackDev.Get();
            }
            D3D12_GPU_VIRTUAL_ADDRESS hostTlasVa = 0ull;
            bool resolvedTlas = false;
            if (dev && tb->triangleGeometryUserIndex == UINT_MAX) {
                resolvedTlas = pc_compat::hwrt::ResolveTlasForShaderBind(
                    dev, consoleTlasVa, self->computeRecording, hostTlasVa);
            } else if (dev && descriptors && tb->triangleGeometryUserIndex < udCount) {
                const auto instanceSlot = rd.titleSlot - cache::kHwRtTriangleRegisterDelta;
                const auto instance = std::find_if(plan.rootDescriptors.begin(), plan.rootDescriptors.end(),
                    [instanceSlot](const auto& entry) {
                        return entry.titleSlot == instanceSlot && entry.paramType == D3D12_ROOT_PARAMETER_TYPE_SRV;
                    });
                pc_compat::hwrt::NativeTlasBinding native{};
                if (instance != plan.rootDescriptors.end() && pc_compat::hwrt::ResolveTlasForTriangleBind(
                        dev, consoleTlasVa, *descriptors, state.viewHeap, self->computeRecording, native)) {
                    hostTlasVa = native.gpuVa;
                    resolvedVas[static_cast<size_t>(instance - plan.rootDescriptors.begin())].gpuVirtualAddress =
                        native.triangleInstancesGpuVa;
                    udDwords[tb->triangleGeometryUserIndex] = native.geometryHeapBase;
                    resolvedTlas = true;
                }
            }
            if (!resolvedTlas) {
                self->RollbackDynamicTableLeases(leasesBefore);
                translatedCounters.skipRootVa.fetch_add(1ull, std::memory_order_relaxed);
                return rejectDispatch("translated-tlas-unavailable", &counters.skippedUnbackedRootVa,
                                      rd.titleSlot, rd.paramType, consoleTlasVa);
            }
            // Resolve retained the version; this SRV is not a UMA buffer.
            resolvedVas[i].gpuVirtualAddress = hostTlasVa;
            continue;
        }
        if (rd.titleSlot >= pc_compat::scarlett_compute::ComputeCommandRecording::kMaxTitleRootParams) {
            self->RollbackDynamicTableLeases(leasesBefore);
            translatedCounters.skipRootDesc.fetch_add(1ull, std::memory_order_relaxed);
            return rejectDispatch("translated-unsupported-root-slot", &counters.skippedExtendedDisabled,
                                  rd.titleSlot, rd.paramType, 0ull);
        }
        const auto staged = self->computeRecording.GetStagedRootDescriptor(rd.titleSlot);
        if (!staged.bound || staged.type != rd.paramType) {
            self->RollbackDynamicTableLeases(leasesBefore);
            translatedCounters.skipRootDesc.fetch_add(1ull, std::memory_order_relaxed);
            return rejectDispatch("translated-unbound-root-desc", &counters.skippedUnboundParam,
                                  rd.titleSlot, rd.paramType, 0ull);
        }
        if (staged.titleVa == 0ull) {
            self->RollbackDynamicTableLeases(leasesBefore);
            translatedCounters.skipRootVa.fetch_add(1ull, std::memory_order_relaxed);
            return rejectDispatch("translated-null-root-va", &counters.skippedUnbackedRootVa,
                                  rd.titleSlot, rd.paramType, 0ull);
        }
        pc_compat::scarlett_compute::ResolvedRootGpuVa resolved{};
        bool ok = ResolveComputeRootGpuVa(&resolveCtx, staged.titleVa, rd.paramType, resolved);
        if ((!ok || !IsOptComputeRootVaCompat(resolved, rd.paramType)) &&
            !resolved.hasProjectedBinding &&
            resolveCtx.umaPool != nullptr &&
            (rd.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV ||
             rd.paramType == D3D12_ROOT_PARAMETER_TYPE_SRV ||
             rd.paramType == D3D12_ROOT_PARAMETER_TYPE_CBV)) {
            ID3D12Device* dev = resolveCtx.desktopDevice;
            ComPtr<ID3D12Device> fallbackDev;
            if (!dev && SUCCEEDED(desktop->GetDevice(IID_PPV_ARGS(fallbackDev.GetAddressOf())))) {
                dev = fallbackDev.Get();
            }
            pc_compat::scarlett_compute::ResolvedRootGpuVa umaRes{};
            if (dev && resolveCtx.umaPool->Resolve(dev, staged.titleVa, rd.paramType, umaRes)) {
                resolved = std::move(umaRes);
                ok = true;
            }
        }
        if (!ok || !IsOptComputeRootVaCompat(resolved, rd.paramType)) {
            self->RollbackDynamicTableLeases(leasesBefore);
            translatedCounters.skipRootVa.fetch_add(1ull, std::memory_order_relaxed);
            return rejectDispatch("translated-unbacked-root-va", &counters.skippedUnbackedRootVa,
                                  rd.titleSlot, rd.paramType, staged.titleVa);
        }
        if (guestBvh && guestBindings.Aliases(resolved.resource.Get())) {
            self->RollbackDynamicTableLeases(leasesBefore);
            return rejectDispatch("native-bvh-root-alias", &counters.skippedUnbackedRootVa,
                                  rd.titleSlot,rd.paramType,staged.titleVa);
        }
        if (resolved.isUmaPoolBacked) {
            hasUmaPoolRoots = true;
        }
        const bool rootUav = rd.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV;
        ComputeBufferAliasWriter rootWriter{resolved.resource.Get()};
        if (rootUav) {
            hasUnresolvedTableUav |= !resolved.resource;
            addUavBarrierResource(resolved.resource.Get());
        }
        if (rd.boundedTable) {
            // Static loads must fit the original view before its alignment
            // prefix is added. Dynamic accesses check the residual size in HLSL.
            if (rd.paramType==D3D12_ROOT_PARAMETER_TYPE_SRV && plan.RequiresNativeViews()) {
                const auto it=std::find_if(plan.nativeViews.begin(),plan.nativeViews.end(),[&](const auto& v) {
                    return v.kind==cache::NativeView::Kind::RootSrv && v.table==rd.titleSlot;
                });
                const UINT64 extent=resolved.remainingBytes & ~3ull;
                if (it==plan.nativeViews.end() || it->bytes>extent ||
                    extent>UINT_MAX-(resolved.gpuVirtualAddress & 15ull)) {
                    self->RollbackDynamicTableLeases(leasesBefore);
                    return rejectDispatch("translated-root-srv-extent", &counters.skippedUnbackedRootVa,
                                          rd.titleSlot,rd.paramType,staged.titleVa);
                }
            }
            UINT byteBias = 0u;
            if (!translated_gfx_detail::AcquireBoundedRootView(
                    *self, state.viewHeap, resolved.resource.Get(), resolved.gpuVirtualAddress,
                    resolved.remainingBytes & ~3ull, rd.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV,
                    true, boundedTables[i], byteBias)) {
                self->RollbackDynamicTableLeases(leasesBefore);
                return rejectDispatch("translated-bounded-root-allocation", &counters.skippedUnbackedRootVa,
                                      rd.titleSlot, rd.paramType, staged.titleVa);
            }
            if (rootUav && resolved.resource) {
                const UINT64 offset = resolved.gpuVirtualAddress - resolved.resource->GetGPUVirtualAddress();
                rootWriter.begin = offset - byteBias;
                rootWriter.end = offset + (resolved.remainingBytes & ~3ull);
            }
            if (prep && i < prep->rootDescViewBias.size() && !prep->rootDescViewBias[i].overflowed) {
                const auto& biasMap = prep->rootDescViewBias[i];
                for (uint8_t k = 0u; k < biasMap.count; ++k) {
                    udDwords[biasMap.udIndices[k]] = byteBias;
                }
            } else {
                for (const auto& u : plan.cs.userData) {
                    if (u.rootKind == pc_compat::translated_shader_cache::kRootKindOther &&
                        u.otherCode == pc_compat::translated_shader_cache::kUserViewBias && u.slot == rd.titleSlot &&
                        u.index < udDwords.size()) {
                        udDwords[u.index] = byteBias;
                    }
                }
            }
        }
        if (rootUav) addAliasWriter(rootWriter);
        resolvedVas[i] = std::move(resolved);
    }
    const size_t rootWriterCount = aliasWriters.size() - rootWriterBegin;

    if (descriptors && state.viewHeap && (indexesGlobalHeap || needsBindlessUmaRefresh)) {
        // Only true bindless compute shaders dynamically index
        // ResourceDescriptorHeap[computed_idx] outside bound root tables; non-bindless
        // dispatches already materialize their exact bound table ranges above.
        if (indexesGlobalHeap && descriptors->HasAnyShaderVisibleDirectWork()) {
            ScopedPhaseTimer subMatDirty(GetPhaseProfileCounters().computeSubMatDirtyTicks);
            if (descriptors->MaterializeDirtyForVisibleHeap(state.viewHeap) != 0u) {
                translated_gfx_detail::NoteDirectBindlessShadowHeapMaterialized();
            }
        }
        if (needsBindlessUmaRefresh) {
            ScopedPhaseTimer subBindless(GetPhaseProfileCounters().computeSubBindlessUmaTicks);
            const UINT64 curFrame = self->activePassShared
                ? (self->activePassShared->frameIndex.load(std::memory_order_relaxed) + 1ull)
                : 0ull;
            (void)RefreshBindlessHeapUmaBuffers(
                tableRefreshCtx, descriptors, state.viewHeap, curFrame);
        }
    }

    UINT64 textureUavEpoch=0;
    if (plan.cs.featureMask & pc_compat::translated_shader_cache::kFeatDirectResourceHeapTextureUav) {
        const HRESULT hr=CollectDirectTextureWrites(*self,state.viewHeap,textureViews,textureUavEpoch);
        if (FAILED(hr) || !indexesGlobalHeap) {
            self->RollbackDynamicTableLeases(leasesBefore);
            self->RecordFailure("ComputeDirectTextureViews",0u,nullptr,FAILED(hr) ? hr : E_UNEXPECTED);
            return rejectDispatch("translated-direct-texture-views");
        }
    }
    D3D12_GPU_VIRTUAL_ADDRESS strideVa = 0ull;
    ID3D12Resource* chosenStride = nullptr;
    if (plan.strides.Required()) {
        if (descriptors && state.viewHeap) {
            if (state.strideBridge == descriptors && state.liveStride != nullptr) {
                chosenStride = state.liveStride;
            } else {
                chosenStride = descriptors->AcquireLiveStrideBufferForNativeHeap(state.viewHeap);
                if (chosenStride) {
                    state.strideBridge = descriptors;
                    state.liveStride = chosenStride;
                }
            }
        }
        if (!chosenStride) {
            self->RollbackDynamicTableLeases(leasesBefore);
            translatedCounters.skipStride.fetch_add(1ull, std::memory_order_relaxed);
            return rejectDispatch("translated-stride-buffer-unavailable", &counters.skippedUnbackedRootVa);
        }
        strideVa = chosenStride->GetGPUVirtualAddress();
        if (!strideVa ||
            (chosenStride != state.retainedStride &&
             !self->computeRecording.RetainExternalObject(chosenStride))) {
            self->RollbackDynamicTableLeases(leasesBefore);
            translatedCounters.skipStride.fetch_add(1ull, std::memory_order_relaxed);
            return rejectDispatch("translated-stride-buffer-unavailable", &counters.skippedUnbackedRootVa);
        }
        state.retainedStride = chosenStride;
    }

    D3D12_GPU_VIRTUAL_ADDRESS viewAddressVa = 0ull;
    if (plan.strides.HasViewAddresses() ||
        (plan.featureMask & pc_compat::translated_shader_cache::kFeatSlotViewAddresses) != 0u) {
        if (plan.strides.slotViewAddressesParamIndex == UINT_MAX || !descriptors || !state.viewHeap) {
            self->RollbackDynamicTableLeases(leasesBefore);
            translatedCounters.skipStride.fetch_add(1ull, std::memory_order_relaxed);
            return rejectDispatch("translated-view-address-buffer-unavailable", &counters.skippedUnbackedRootVa);
        }
        ID3D12Resource* const liveViewAddr =
            descriptors->AcquireLiveViewAddressBufferForNativeHeap(state.viewHeap);
        if (!liveViewAddr) {
            self->RollbackDynamicTableLeases(leasesBefore);
            translatedCounters.skipStride.fetch_add(1ull, std::memory_order_relaxed);
            return rejectDispatch("translated-view-address-buffer-unavailable", &counters.skippedUnbackedRootVa);
        }
        viewAddressVa = liveViewAddr->GetGPUVirtualAddress();
        if (!viewAddressVa ||
            !self->computeRecording.RetainExternalObject(liveViewAddr)) {
            self->RollbackDynamicTableLeases(leasesBefore);
            translatedCounters.skipStride.fetch_add(1ull, std::memory_order_relaxed);
            return rejectDispatch("translated-view-address-buffer-unavailable", &counters.skippedUnbackedRootVa);
        }
    }

    UINT64 registerFaultVa=0;
    if (plan.registerFaultParam!=UINT_MAX) {
        registerFaultVa=cmdlist_core_detail::ShaderFaultAddress(*self,resolveCtx.desktopDevice,
            gpu_pass_profiler::ShaPrefix64(plan.sourceSha256.data()));
        if (!registerFaultVa) {
            self->RollbackDynamicTableLeases(leasesBefore);
            return rejectDispatch("translated-register-fault-buffer-unavailable");
        }
    }
    ID3D12PipelineState* const retainPsoPtr = activePso->pipeline.Get();
    ID3D12RootSignature* const retainRootPtr = activePso->translatedRoot.Get();
    if ((retainPsoPtr != state.retainedPso && !self->computeRecording.RetainExternalObject(retainPsoPtr)) ||
        (retainRootPtr != state.retainedRoot && !self->computeRecording.RetainExternalObject(retainRootPtr)) ||
        (state.viewHeap != state.retainedViewHeap && !self->computeRecording.RetainExternalObject(state.viewHeap)) ||
        (state.samplerHeap && state.samplerHeap != state.retainedSamplerHeap &&
         !self->computeRecording.RetainExternalObject(state.samplerHeap)) ||
        (fallbackSamplerHeap && !self->computeRecording.RetainExternalObject(fallbackSamplerHeap)) ||
        (execIn.isIndirect &&
         (!self->computeRecording.RetainExternalObject(execIn.cmdSig) ||
          !self->computeRecording.RetainExternalObject(execIn.argBuffer) ||
          (execIn.countBuffer && !self->computeRecording.RetainExternalObject(execIn.countBuffer))))) {
        self->RollbackDynamicTableLeases(leasesBefore);
        counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
        outReport = {Outcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
        return true;
    }
    state.retainedPso = retainPsoPtr;
    state.retainedRoot = retainRootPtr;
    state.retainedViewHeap = state.viewHeap;
    if (state.samplerHeap) {
        state.retainedSamplerHeap = state.samplerHeap;
    }
    for (size_t i = 0u; i < plan.rootDescriptors.size(); ++i) {
        if (resolvedVas[i].resource &&
            !self->computeRecording.RetainExternalObject(resolvedVas[i].resource.Get())) {
            self->RollbackDynamicTableLeases(leasesBefore);
            counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
            outReport = {Outcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
            return true;
        }
    }

    std::array<ID3D12Resource*, kMaxRootDescs> umaRestoreResources{};
    UINT umaRestoreCount = 0u;
    if (hasUmaPoolRoots) {
        bool aliasConflict = false;
        if (!self->computeRecording.PrepareTranslatedUmaPoolBarriers(
                desktop, plan.rootDescriptors,
                std::span<const pc_compat::scarlett_compute::ResolvedRootGpuVa>(
                    resolvedVas.data(), plan.rootDescriptors.size()),
                umaRestoreResources, umaRestoreCount, aliasConflict)) {
            self->RollbackDynamicTableLeases(leasesBefore);
            if (aliasConflict) {
                translatedCounters.skipAlias.fetch_add(1ull, std::memory_order_relaxed);
                return rejectDispatch("translated-uma-srv-uav-alias", &counters.skippedUnbackedRootVa);
            }
            counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
            outReport = {Outcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
            return true;
        }
    }

    auto& syncedUavEntries = state.scratchSyncedUavEntries;
    syncedUavEntries.clear();
    {
        ScopedPhaseTimer subUavShadow(GetPhaseProfileCounters().computeSubUavShadowTicks);
        // Native table UAVs address the primary bank by physical ordinal.
        // An opaque or directly indexed write still requires both banks.
        const bool primaryUavsOnly=plan.RequiresNativeViews() && !plan.rawViewsBase &&
            !access.opaqueBufferUavAccess &&
            !translated_shader_cache::UsesDirectResourceHeapBufferUav(plan.cs.featureMask);
        const HRESULT shadowHr = workListAllocationFailed ? E_OUTOFMEMORY : CollectAndSyncOptUavShadows(
                self, desktop, tableRefreshCtx, descriptors,
                uavShadowLeases, directUavShadowTables, syncedUavEntries, primaryUavsOnly);
        if (FAILED(shadowHr)) {
            self->RollbackDynamicTableLeases(leasesBefore);
            if (umaRestoreCount > 0u) {
                self->computeRecording.RestoreTranslatedUmaPoolBarriers(
                    desktop, umaRestoreResources, umaRestoreCount);
            }
            counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
            if (shadowHr == DXGI_ERROR_UNSUPPORTED) {
                self->RecordFailure("ComputeTextureShadowPreSync", 0u, nullptr, shadowHr);
                outReport = {Outcome::StrictRejected, shadowHr,
                             "translated-texture-shadow-sync-unsupported"};
            } else {
                outReport = {Outcome::StrictRejected, E_OUTOFMEMORY, "translated-resource-tracking-oom"};
            }
            return true;
        }
        if (pc_compat::translated_shader_cache::UsesDirectResourceHeapBufferRead(plan.cs.featureMask) &&
            descriptors && state.viewHeap) {
            cmdlist_core_detail::FlushPendingBarriersIfAny(self);
            bool emittedGlobalUavBarrier = false;
            const HRESULT directShadowHr = translated_gfx_detail::SyncDirectBindlessReadOnlyBufferShadows(
                self->bindingIdentity, self->recordingGeneration, desktop, descriptors, state.viewHeap,
                [&](const pc_compat::ScarlettDescriptorBridge::UavShadowEntry& shadow, UINT64 copyBytes) noexcept {
                    (void)RefreshBufferShadowSource(
                        tableRefreshCtx, shadow, copyBytes, self->slotMemoryUsedInList,
                        /*protectUntrackedWrites=*/true);
                },
                [&](ID3D12Resource* srcRes) noexcept {
                    return self->computeRecording.UmaPoolStateBeforeCopy(srcRes);
                },
                [&](ID3D12Resource* res) noexcept {
                    return self->computeRecording.RetainExternalObject(res);
                },
                &emittedGlobalUavBarrier);
            if (FAILED(directShadowHr)) {
                self->RollbackDynamicTableLeases(leasesBefore);
                if (umaRestoreCount > 0u) {
                    self->computeRecording.RestoreTranslatedUmaPoolBarriers(
                        desktop, umaRestoreResources, umaRestoreCount);
                }
                counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
                self->RecordFailure("ComputeDirectBindlessShadow", 0u, nullptr, directShadowHr);
                outReport = {Outcome::StrictRejected, directShadowHr, "translated-direct-shadow-sync"};
                return true;
            }
            if (emittedGlobalUavBarrier && self->indirectClampScratch) {
                self->indirectClampScratch->NoteGlobalUavBarrierEmittedForGeneration(
                    self->recordingGeneration, self->indirectClampBarrierEpoch);
            }
        }
    }
    const UINT uavBarrierResCount = static_cast<UINT>(uavBarrierResources.size());
    if (access.mayWriteBufferUav) {
        for (const auto& entry : syncedUavEntries) {
            if (entry.readOnly || !entry.sourceNativeResource || !entry.shadowResource) continue;
            const auto shadowDesc = entry.shadowResource->GetDesc();
            if (shadowDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) continue;
            const auto copyBack = binding_common::PlanBufferShadowCopy(entry, shadowDesc);
            if (copyBack.bytes != 0ull) {
                addAliasWriter({entry.sourceNativeResource.Get(), entry.srcByteOffset,
                                entry.srcByteOffset + copyBack.bytes, entry.shadowResource.Get()});
            }
        }
    }
    const bool hasUnknownBufferWrites = access.HasUnknownBufferWrites(
        anyUnscannedViewTable, hasUnresolvedTableUav);
    auto& aliasCopies = state.scratchAliasCopies;
    ComputeBufferAliasFailure aliasFailure{"allocate-writers"};
    HRESULT aliasHr = workListAllocationFailed ? E_OUTOFMEMORY :
        PrepareComputeUavCrossAliasCopies(self, aliasWriters, aliasCopies, &aliasFailure);
    if (SUCCEEDED(aliasHr) && hasUnknownBufferWrites) {
        const auto unknownWriter = std::find_if(aliasCopies.begin(), aliasCopies.end(),
            [](const ComputeBufferAliasCopy& copy) {
                return (copy.destination->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0u;
            });
        if (unknownWriter != aliasCopies.end()) {
            const auto& copy = *unknownWriter;
            aliasFailure = {"untracked-writer", {copy.source, copy.srcOffset, copy.srcOffset + copy.bytes},
                            {copy.destination.Get(), copy.dstOffset, copy.dstOffset + copy.bytes}};
            aliasHr = DXGI_ERROR_UNSUPPORTED;
        }
    }
    if (FAILED(aliasHr)) {
        self->RollbackDynamicTableLeases(leasesBefore);
        if (umaRestoreCount > 0u) {
            self->computeRecording.RestoreTranslatedUmaPoolBarriers(desktop, umaRestoreResources, umaRestoreCount);
        }
        if (SUCCEEDED(self->recordingStatus)) {
            char coverage[320]{};
            if (const auto& gap = aliasScanEvidence.gap; gap.reason && anyUnscannedViewTable) {
                char slot[16] = "unknown";
                if (gap.slot != UINT_MAX) std::snprintf(slot, sizeof(slot), "%u", gap.slot);
                if (gap.publicationOrigin) {
                    char token[16] = "n/a";
                    char slotState[16] = "n/a";
                    if (gap.hasPublicationToken) std::snprintf(token, sizeof(token), "0x%08X", gap.tokenKindAndGen);
                    if (gap.hasPublicationSlotState) {
                        std::snprintf(slotState, sizeof(slotState), "%u", gap.publicationSlotState);
                    }
                    std::snprintf(coverage, sizeof(coverage),
                        " table_scan_gap(reason=%s origin=%s root=%u slot=%s title=0x%llX heapIndex=%u "
                        "requested=%u resolved=%u lease=%u kindGen=%s state=%s)",
                        gap.reason, gap.publicationOrigin, aliasScanEvidence.titleSlot, slot, aliasScanEvidence.titleHandle,
                        aliasScanEvidence.heapIndex, aliasScanEvidence.requested, aliasScanEvidence.resolved,
                        static_cast<unsigned>(aliasScanEvidence.hasLease), token, slotState);
                } else {
                    std::snprintf(coverage, sizeof(coverage),
                        " table_scan_gap(reason=%s root=%u slot=%s title=0x%llX heapIndex=%u "
                        "requested=%u resolved=%u lease=%u kindGen=0x%08X dim=%u format=%u resource=0x%llX)",
                        gap.reason, aliasScanEvidence.titleSlot, slot, aliasScanEvidence.titleHandle,
                        aliasScanEvidence.heapIndex, aliasScanEvidence.requested, aliasScanEvidence.resolved,
                        static_cast<unsigned>(aliasScanEvidence.hasLease),
                        gap.tokenKindAndGen, static_cast<UINT>(gap.dimension), static_cast<UINT>(gap.format), gap.resource);
                }
            }
            LogComputeBufferAliasFailure(*self, aliasHr, aliasFailure, activePso->shaderHash,
                aliasWriters.size(), access.opaqueBufferUavAccess, anyUnscannedViewTable, hasUnresolvedTableUav,
                coverage);
        }
        self->RecordFailure("ComputeUavCrossAlias", 0u, nullptr, aliasHr);
        counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
        outReport = {Outcome::StrictRejected, aliasHr, "translated-uav-cross-alias"};
        return true;
    }
    if (!dispatchBoundAliasTwins.empty()) {
        SyncCrossFormatAliasTwinsBeforeCompute(*self, desktop, dispatchBoundAliasTwins);
    }
    if (!textureViews.empty()) {
        const HRESULT viewHr = PrepareComputeTextureViews(*self, textureViews, syncedUavEntries);
        if (FAILED(viewHr)) {
            self->RestoreTextureStates();
            self->RecordFailure("ComputeTextureViews", 0u, nullptr, viewHr);
            return rejectDispatch("translated-texture-state-failed", nullptr,
                                  UINT_MAX, D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, 0ull);
        }
    }

    const UINT64 nativeBindEpoch = self->computeRecording.DesktopStateEpoch();
    // Payload-only ExecuteIndirect does not reset root parameters. Actual
    // clamp passes and other native pipeline changes advance the epoch.
    if (state.bindFilterEpoch != nativeBindEpoch) {
        state.InvalidateBindFilter();
    }
    size_t smallReadbackIndex = SIZE_MAX;
    const bool selectUavReadback = access.mayWriteBufferUav &&
        (!aliasWriters.empty() || !uavBarrierResources.empty());
    if (smallSlotMemoryWriteVa != 0ull || selectUavReadback) {
        ScopedPhaseTimer subUavRb(GetPhaseProfileCounters().computeSubUavReadbackTicks);
        if (smallSlotMemoryWriteVa != 0ull) {
            smallReadbackIndex = BeginSmallSlotMemoryReadback(self, smallSlotMemoryWriteVa);
        }
        if (selectUavReadback) {
            UINT64 shaderHashPrefix = 0ull;
            if (activePso && activePso->hasHash) {
                std::memcpy(&shaderHashPrefix, activePso->shaderHash.data(), sizeof(shaderHashPrefix));
            }
            PrepareSelectiveComputeUavReadbacks(self, aliasWriters, uavBarrierResources, shaderHashPrefix);
        }
    }
    ScopedPhaseTimer subNativeRec(GetPhaseProfileCounters().computeSubNativeRecTicks);
    if (indexesGlobalHeap && !self->RetainDirectlyIndexedHeap(state.viewHeap,textureUavEpoch)) {
        const HRESULT hr=FAILED(self->recordingStatus) ? self->recordingStatus : E_OUTOFMEMORY;
        self->RecordFailure("ComputeDirectHeapRetention", 0u, nullptr, hr);
        outReport = {Outcome::StrictRejected, hr, "translated-direct-heap-retention"};
        return true;
    }
    ID3D12RootSignature* const targetRoot = activePso->translatedRoot.Get();
    ID3D12PipelineState* const targetPso = activePso->pipeline.Get();
    ApplyOptComputePipelineBindings(
        desktop, state, fallbackSamplerHeap, targetRoot, targetPso,
        plan.cs.desktopUserDataParamIndex, udCount, udDwords.data());
    self->desktopGfxCache.InvalidatePso();
    if (fallbackSamplerHeap != nullptr) {
        self->desktopGfxCache.InvalidateHeapsAndRoot();
    }
    auto bindRootVaIfChanged = [&](UINT paramIdx, D3D12_ROOT_PARAMETER_TYPE ptype,
                                   D3D12_GPU_VIRTUAL_ADDRESS gpuVa) noexcept {
        BindOptComputeRootVa(desktop, state, paramIdx, ptype, gpuVa);
    };
    if (plan.registerFaultParam!=UINT_MAX)
        bindRootVaIfChanged(plan.registerFaultParam,D3D12_ROOT_PARAMETER_TYPE_UAV,registerFaultVa);
    if (plan.samplerClassesParam!=UINT_MAX)
        bindRootVaIfChanged(plan.samplerClassesParam,D3D12_ROOT_PARAMETER_TYPE_SRV,samplerClassesVa);
    if (plan.strides.slotStridesParamIndex != UINT_MAX) {
        bindRootVaIfChanged(plan.strides.slotStridesParamIndex, D3D12_ROOT_PARAMETER_TYPE_SRV, strideVa);
    }
    if (plan.strides.slotTableStridesParamIndex != UINT_MAX) {
        bindRootVaIfChanged(plan.strides.slotTableStridesParamIndex, D3D12_ROOT_PARAMETER_TYPE_SRV, strideVa);
    }
    if (plan.strides.slotViewAddressesParamIndex != UINT_MAX) {
        bindRootVaIfChanged(plan.strides.slotViewAddressesParamIndex, D3D12_ROOT_PARAMETER_TYPE_SRV, viewAddressVa);
    }
    if (plan.memory.Required()) {
        if (plan.memory.slotMemoryParamIndex != UINT_MAX) {
            bindRootVaIfChanged(plan.memory.slotMemoryParamIndex, D3D12_ROOT_PARAMETER_TYPE_SRV,
                                memBinding.pageDirectoryVa);
        }
        if (plan.memory.slotFaultsParamIndex != UINT_MAX) {
            bindRootVaIfChanged(plan.memory.slotFaultsParamIndex, D3D12_ROOT_PARAMETER_TYPE_UAV,
                                memBinding.faultBufferVa);
        }
    }
    for (size_t i = 0u; i < plan.rootDescriptors.size(); ++i) {
        const auto& rd = plan.rootDescriptors[i];
        if (rd.boundedTable) {
            desktop->SetComputeRootDescriptorTable(rd.desktopParamIndex, boundedTables[i]);
        } else {
            bindRootVaIfChanged(rd.desktopParamIndex, rd.paramType, resolvedVas[i].gpuVirtualAddress);
        }
    }
    pc_compat::gpu_pass_profiler::NoteScope(
        self->gpuPassProfileLease.Get(), desktop,
        pc_compat::gpu_pass_profiler::PassKind::ComputeSha,
        pc_compat::gpu_pass_profiler::ShaPrefix64(plan.sourceSha256.data()));
    if (execIn.isIndirect) {
        desktop->ExecuteIndirect(
            execIn.cmdSig, execIn.maxCount,
            execIn.argBuffer, execIn.argOffset,
            execIn.countBuffer, execIn.countOffset);
        if (execIn.mutatesRootConstants) {
            // ExecuteIndirect resets the affected desktop words. Invalidate the
            // upload filter; the caller applies the separate guest reset once
            // after the complete logical ExecuteIndirect.
            state.lastUdParam = UINT_MAX;
            state.lastUdCount = 0u;
        }
    } else if (segmentedWide) {
        // Wide X: host-legal segments; the group-offset word carries each
        // segment base so shader group/thread ids stay global. Bypass the
        // constants shadow per segment and invalidate it afterwards.
        const UINT segCount = pc_compat::scarlett_compute::WideDispatchSegmentCountX(groupsX);
        for (UINT seg = 0u; seg < segCount; ++seg) {
            udDwords[wideGroupOffsetUdIndex] =
                pc_compat::scarlett_compute::WideDispatchSegmentBaseX(seg);
            desktop->SetComputeRoot32BitConstants(
                plan.cs.desktopUserDataParamIndex, udCount, udDwords.data(), 0u);
            desktop->Dispatch(
                pc_compat::scarlett_compute::WideDispatchSegmentSizeX(groupsX, seg), groupsY, groupsZ);
        }
        state.lastUdParam = UINT_MAX;
        state.lastUdCount = 0u;
    } else {
        desktop->Dispatch(groupsX, groupsY, groupsZ);
    }

    subNativeRec.Stop();
    const bool hasUnknownTextureWrites = access.HasUnknownTextureWrites(
        anyUnscannedViewTable, hasUnresolvedTableUav);
    // Indirect compute dispatches only read grid dimensions (and optional root constants)
    // from argBuffer; root descriptors and descriptor tables are CPU-bound identically to
    // direct dispatches. Escalate to global UAV only if indirect constants mutate user data
    // or if shader access/table scan requires opaque/unknown ordering.
    const bool needsGlobalUavBarrier = access.NeedsGlobalBarrier(
        execIn.mutatesRootConstants, anyUnscannedViewTable, hasUnresolvedTableUav);
    auto enqueueBvhCompletion = [&](IUnknown* ticket, UINT64 address) noexcept {
        if (ticket && address != 0ull && self->computeRecording.RetainExternalObject(ticket)) {
            const pc_compat::DeferredCompletionWrite marker{address, 1ull};
            if (std::find(self->deferredCompletionWrites.begin(), self->deferredCompletionWrites.end(), marker) ==
                self->deferredCompletionWrites.end()) {
                try {
                    self->deferredCompletionWrites.push_back(marker);
                } catch (...) {
                    // The next build for this output may retry attaching the marker.
                }
            }
        }
    };
    if (slotMemoryBvhCompletion.keepAlive) {
        enqueueBvhCompletion(slotMemoryBvhCompletion.keepAlive.Get(), slotMemoryBvhCompletion.address);
    } else if (tracksBvhBuild && !plan.memory.Required()) {
        const auto output = self->computeRecording.GetStagedRootDescriptor(0u);
        if (output.bound && output.type == D3D12_ROOT_PARAMETER_TYPE_UAV) {
            for (size_t i = 0; i < plan.rootDescriptors.size(); ++i) {
                const auto& rd = plan.rootDescriptors[i];
                if (rd.titleSlot == 0u && rd.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV &&
                    !resolvedVas[i].isUmaPoolBacked) {
                    uint64_t completionAddr = 0ull;
                    const auto completion = self->translatedPageDirectory->PrepareBvhBuildCompletion(
                        resolvedVas[i].resource.Get(), output.titleVa, completionAddr);
                    static std::atomic<uint64_t> bvhBuildSamples{0ull};
                    const auto sample = bvhBuildSamples.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
                    if ((sample <= 8ull || std::has_single_bit(sample)) && pc_compat::TraceEnabled()) {
                        pc_compat::Trace(
                            "[pc_compat][translated-compute] bvh-build sample=%llu titleVa=0x%llX "
                            "completionTicket=%u alreadyCompleted=%u",
                            static_cast<unsigned long long>(sample),
                            static_cast<unsigned long long>(output.titleVa), completion ? 1u : 0u,
                            self->translatedPageDirectory->HasCompletedBvhBuild() ? 1u : 0u);
                    }
                    enqueueBvhCompletion(completion.Get(), completionAddr);
                    break;
                }
            }
        }
    }
    const bool hasWritableSyncedUav = std::any_of(
        syncedUavEntries.begin(), syncedUavEntries.end(),
        [](const auto& entry) noexcept { return !entry.readOnly; });
    const bool hasWritableTrackedTexture = self->textureStates.HasTrackedResources() &&
        (hasUnknownTextureWrites ||
         std::any_of(textureViews.begin(), textureViews.end(),
                     [](const auto& tv) noexcept { return tv.write; }));
    bool hasUmaRootUav = false;
    if (umaRestoreCount > 0u) {
        for (size_t i = 0u; i < plan.rootDescriptors.size(); ++i) {
            if (resolvedVas[i].isUmaPoolBacked &&
                plan.rootDescriptors[i].paramType == D3D12_ROOT_PARAMETER_TYPE_UAV) {
                hasUmaRootUav = true;
                break;
            }
        }
    }
    const bool deferPostDispatchUav = !hasWritableTrackedTexture &&
        !hasWritableSyncedUav && smallReadbackIndex == SIZE_MAX && !hasUmaRootUav;
    if (!deferPostDispatchUav) {
        self->EnqueuePostDispatchUavBarriers(uavBarrierResources, needsGlobalUavBarrier, /*defer=*/false);
    }
    if (access.mayWriteTextureUav) {
        for (const auto& texture : textureViews) {
            if (texture.write) {
                pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(texture.resource.Get());
                pc_compat::MappedTextureReadbackHub::NoteCandidateWrite(
                    self->mappedTexReadbackWrites, texture.resource.Get());
            }
        }
        CaptureComputeProbeTargets(*self, plan.sourceSha256, textureViews);
    }
    if (access.mayWriteBufferUav) {
        auto& gpuTracker = pc_compat::GpuWrittenResourceTracker::Instance();
        for (ID3D12Resource* const bufUav : uavBarrierResources) {
            if (bufUav) {
                gpuTracker.AdvanceWriteEpoch(bufUav);
            }
        }
        // Root UAVs use this fallback. A live direct table can need a whole-resource
        // alias check while its descriptor proves only a subrange of writes. Table
        // publication records that descriptor range, and shadow copy-back records
        // the destination range it actually copies.
        constexpr UINT64 kMaxDeferredBufUavSpan = 64ull * 1024ull * 1024ull;
        const auto rootWriters = std::span<const ComputeBufferAliasWriter>{aliasWriters}
            .subspan(rootWriterBegin, rootWriterCount);
        for (const auto& w : rootWriters) {
            if (!w.resource || w.end <= w.begin) continue;
            UINT64 end = w.end;
            if (end == UINT64_MAX || (end - w.begin) >= kMaxDeferredBufUavSpan) {
                const D3D12_RESOURCE_DESC rDesc = w.resource->GetDesc();
                if (rDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || w.begin >= rDesc.Width) {
                    continue;
                }
                end = (std::min)(end, rDesc.Width);
            }
            if (end > w.begin && (end - w.begin) < kMaxDeferredBufUavSpan) {
                RecordListDeferredGpuWriteRange(
                    tableRefreshCtx.device, self, self->bindingIdentity,
                    self->recordingGeneration, w.resource, w.begin, end);
            }
        }
        if (!uavBarrierResources.empty()) {
            translated_gfx_detail::NoteDirectBindlessKnownBufWrites(
                uavBarrierResources.data(), uavBarrierResources.size());
        }
        if (hasUnknownBufferWrites) {
            translated_gfx_detail::NoteDirectBindlessBufUavWrite();
        }
        // Do not call InvalidateUnknownWrites() for direct-bindless buffer UAVs:
        // unknownWriteEpoch_ invalidates unrelated read-only shadow copies in
        // CollectAndSyncOptUavShadows (cleanRo) and texture alias twins, causing
        // redundant GPU CopyBufferRegion traffic on every indirect compute batch.
    }
    self->RestoreTextureStates();
    if (deferPostDispatchUav) {
        self->EnqueuePostDispatchUavBarriers(uavBarrierResources, needsGlobalUavBarrier, /*defer=*/true);
    }
    bool copiedBackToLiveInput = false;
    if (!syncedUavEntries.empty() && descriptors) {
        ScopedDeferredGpuWriteList deferredWriteScope(
            tableRefreshCtx.device, self, self->bindingIdentity, self->recordingGeneration);
        bool anyDepthBlitClobbered = false;
        for (const auto& entry : syncedUavEntries) {
            if (entry.readOnly) {
                continue;
            }
            if (entry.isDepthStencil && !isComputeQueueList) {
                self->RestoreTextureStates();
            }
            auto* const source = entry.sourceNativeResource.Get();
            if (pc_compat::scarlett_compute::RecordComputeShadowCopy(
                    *descriptors, desktop, entry, self->computeRecording.UmaPoolStateBeforeCopy(source),
                    false, self->transferResources, &anyDepthBlitClobbered, {},
                    entry.isDepthStencil && cmdlist_core_detail::DepthTwinSyncRequiresCopy(*self),
                    cmdlist_core_detail::DepthTwinPipelineStatisticsConflict(*self, entry.isDepthStencil))) {
                if (outMayMutateLiveBatchInputs && self->indirectClampScratch) {
                    copiedBackToLiveInput |= self->indirectClampScratch->LiveBatchTracksResource(source);
                } else if (!outMayMutateLiveBatchInputs) {
                    self->NotifyIndirectClampBarrierOrWrite(source);
                }
                // Shadow copy-back is a real write regardless of the shader's UAV ops.
                if (!hasUnknownTextureWrites &&
                    (!access.mayWriteTextureUav ||
                     std::find(uavBarrierResources.begin(), uavBarrierResources.end(), source) ==
                        uavBarrierResources.end())) {
                    aliasReg.MarkSourceWritten(source);
                }
                TraceIndirectProducer(*self, plan.sourceSha256.data(), nullptr, 0u, &source, 1u,
                    false, execIn.isIndirect);
            } else if (entry.shadowResource->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
                self->RecordFailure("ComputeTextureShadowCopyBack", 0u, nullptr, DXGI_ERROR_UNSUPPORTED);
            }
        }
        if (anyDepthBlitClobbered) {
            self->RestoreDesktopGraphicsAndHeapsAfterInternalBlit();
            self->desktopGfxCache.InvalidateAll();
            state.InvalidateBindFilter();
        }
    }
    if (smallReadbackIndex != SIZE_MAX || !aliasCopies.empty()) {
        ScopedPhaseTimer subUavRbPost(GetPhaseProfileCounters().computeSubUavReadbackTicks);
        ScopedDeferredGpuWriteList deferredAliasScope(
            tableRefreshCtx.device, self, self->bindingIdentity, self->recordingGeneration);
        if (smallReadbackIndex != SIZE_MAX) {
            FinishSmallSlotMemoryReadback(self, smallReadbackIndex);
        }
        PropagateSelectiveComputeUavCrossAliases(self, aliasCopies);
    }
    TraceIndirectProducer(*self, plan.sourceSha256.data(), uavBarrierResources.data(),
        access.mayWriteBufferUav ? uavBarrierResCount : 0u, nullptr, 0u,
        hasUnknownBufferWrites, execIn.isIndirect);
    if (access.mayWriteTextureUav) {
        MarkCrossFormatAliasSourcesAfterCompute(uavBarrierResources, hasUnknownTextureWrites);
    }
    if (outMayMutateLiveBatchInputs) {
        const auto* scratch = self->indirectClampScratch.get();
        // Root UAVs are already in the writer set. The UMA restore list also
        // contains read-only SRVs and CBVs, whose transitions follow the clamp.
        *outMayMutateLiveBatchInputs = scratch &&
            scratch->HasOpenLiveBatch() &&
            !scratch->IsLiveBatchGpuImmutableInputsOnly() &&
            (scratch->LiveBatchInputsMayBeWritten(
                 access.mayWriteBufferUav ? std::span<ID3D12Resource* const>{uavBarrierResources} :
                     std::span<ID3D12Resource* const>{},
                 hasUnknownBufferWrites) ||
             copiedBackToLiveInput);
    }
    if (umaRestoreCount > 0u) {
        self->computeRecording.RestoreTranslatedUmaPoolBarriers(
            desktop, umaRestoreResources, umaRestoreCount);
    }
    state.bindFilterEpoch = nativeBindEpoch;
    if (self->computeRecording.DesktopStateEpoch() != nativeBindEpoch) {
        state.InvalidateBindFilter();
    }

    self->computeRecording.NotifyFastTranslatedDesktopBind();
    counters.nativeDispatches.fetch_add(1ull, std::memory_order_relaxed);
    const char* const okReason = execIn.isIndirect
        ? "translated-indirect-dispatch"
        : (plan.strides.Required() ? "zero-stride-fallback" : "translated-cache-dispatch");
    traceEvent(true, okReason);
    outReport = Rec::DispatchReport{
        Outcome::RecordedNative, S_OK, okReason,
        UINT_MAX, D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, 0ull, false, false,
        groupsX, groupsY, groupsZ, convertedThreadDims};
    return true;
}

// Keep address resolution and UMA refresh state identical for direct and indirect work.
struct ComputeDispatchContext {
    ComputeRootVaResolveContext resolve{};
    UmaBufferRefreshContext refresh{};

    explicit ComputeDispatchContext(ScarlettCommandList& list) noexcept
    {
        resolve.registry = list.resourceRegistry.get();
        resolve.desktopDevice = list.cachedDesktopDevice.Get();
        resolve.desktopList = list.desktop.Get();
        resolve.umaPool = list.computeRegistry ? &list.computeRegistry->UmaRootBuffers() : nullptr;
        resolve.ownerToken = list.computeRegistry;
        resolve.registryEpoch = resolve.registry ? resolve.registry->BufferMutationEpoch() : 0ull;

        refresh = MakeBindingUmaRefreshContext(list, resolve.desktopDevice);
    }
};

pc_compat::scarlett_compute::ComputeCommandRecording::DispatchReport RecordComputeWorkload(
    ScarlettCommandList* self,
    std::span<ID3D12DescriptorHeap* const> activeHeaps,
    const OptTranslatedComputeExec& exec,
    ComputeDispatchContext& context,
    bool* outMayMutateLiveBatchInputs = nullptr) noexcept
{
    using Rec = pc_compat::scarlett_compute::ComputeCommandRecording;
    auto& resolveCtx = context.resolve;
    auto& tableRefreshCtx = context.refresh;
    const auto& activePso = self->computeRecording.ActivePso();
    if (activePso && (activePso->translatedPlan || activePso->translatedRoot)) {
        Rec::DispatchReport report{};
        if (TryRecordTranslatedComputeOptimized(
                self, activeHeaps, exec, resolveCtx, tableRefreshCtx,
                report, outMayMutateLiveBatchInputs)) {
            return report;
        }
        return {Rec::DispatchOutcome::StrictRejected, E_FAIL, "translated-recording-unavailable"};
    }
    if (exec.isIndirect) {
        return {Rec::DispatchOutcome::StrictRejected, E_NOTIMPL, "native-indirect-compute-unsupported"};
    }

    if (outMayMutateLiveBatchInputs) {
        *outMayMutateLiveBatchInputs = true;
    }
    // Native DXIL does not use the translated binding ABI.
    const auto activeRoot = self->computeRecording.ActiveRoot();
    ScopedPhaseTimer subFallback(GetPhaseProfileCounters().computeSubFallbackTicks);
    ScopedFallbackComputeUavShadowSync fallbackShadowSync(
        self, self->descriptors.get());
    std::vector<ID3D12Resource*> nativeWriters;
    if (pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().HasActiveTwins() && activeRoot) {
        try {
            std::vector<ID3D12Resource*> boundTwins;
            for (UINT slot = 0u; slot < activeRoot->params.size(); ++slot) {
                const auto staged = self->computeRecording.GetStagedTable(slot);
                const auto& param = activeRoot->params[slot];
                if (!staged.bound || param.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ||
                    (!param.ranges.empty() && param.ranges.front().rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)) {
                    continue;
                }
                const UINT count = activeRoot->EstimateTableDescriptorCount(slot, 512u, 8192u);
                const auto access = ScanTableAliasAccess(self->descriptors.get(), staged.titleHandle, count);
                for (auto* twin : access.boundTwins) {
                    AppendUniqueResource(boundTwins, twin);
                }
                for (auto* writer : access.writers) {
                    AppendUniqueResource(nativeWriters, writer);
                }
            }
            SyncCrossFormatAliasTwinsBeforeCompute(*self, self->desktop.Get(), boundTwins);
        } catch (...) {
            return {Rec::DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "native-alias-tracking-oom"};
        }
    }
    const auto resolve = (resolveCtx.registry || resolveCtx.umaPool) ? &ResolveComputeRootGpuVa : nullptr;
    const auto refresh = (tableRefreshCtx.resourceRegistry || self->descriptors)
        ? &RefreshComputeTableUmaBuffersTrampoline : nullptr;
    self->PrepareDynamicTableLeases();
    auto& boundLeases = self->nativeComputeBoundLeasesScratch;
    struct ScopedClearBoundLeases {
        decltype(self->nativeComputeBoundLeasesScratch)& leases;
        ~ScopedClearBoundLeases() noexcept { leases.clear(); }
    } clearBoundLeasesGuard{boundLeases};
    boundLeases.clear();
    // Pre-reserve BOTH the holding vector and the reusable dispatch scratch
    // before recording so TryRecordNativeDispatch lease collection and
    // post-dispatch handoff cannot fail vector allocation afterwards.
    try {
        ReserveForAppend(self->dynamicTableLeases, Rec::kMaxRootTables);
        if (boundLeases.capacity() < Rec::kMaxRootTables) {
            boundLeases.reserve(Rec::kMaxRootTables);
        }
    } catch (...) {
        return {Rec::DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
    }
    const auto report = self->computeRecording.TryRecordNativeDispatch(
        boundLeases, self->desktop.Get(), self->descriptors.get(), activeHeaps,
        exec.groupsX, exec.groupsY, exec.groupsZ,
        resolve, &resolveCtx, resolveCtx.umaPool, refresh, &tableRefreshCtx,
        exec.dispatchFlags);
    if (FAILED(report.status) && std::strcmp(report.reason, "table-uma-refresh-failed") == 0) {
        self->RecordFailure("NativeComputeTableUmaRefresh", 0u, nullptr, report.status);
    }
    const bool recorded = report.outcome == Rec::DispatchOutcome::RecordedNative;
    fallbackShadowSync.Finish(recorded);
    if (recorded) {
        if (report.boundUnleasedDirectViewTable) {
            self->hasUnleasedDirectViewTable = true;
        }
        for (auto& boundLease : boundLeases) {
            const auto* const boundLeasePtr = boundLease.Get();
            // Deferred GPU-write registration is per actual dispatch, not per
            // newly held lease: rebinding an already-held lease still
            // registers here, and the callee dedups by summary/generation.
            RecordListDeferredLeaseUavWrites(
                tableRefreshCtx.device, self, self->bindingIdentity,
                self->recordingGeneration, boundLeasePtr);
            if (!self->AppendDynamicTableLeaseRetainingOnFailure(boundLease)) {
                // The dispatch is already recorded; failing retention must be
                // visible rather than silently dropping the keep-alive lease.
                self->RecordFailure("DispatchX", 0u, nullptr, E_OUTOFMEMORY);
            }
        }
        TraceIndirectProducer(*self, activePso ? activePso->shaderHash.data() : nullptr,
            nativeWriters.data(), static_cast<UINT>(nativeWriters.size()), nullptr, 0u, true, false);
        MarkCrossFormatAliasSourcesAfterCompute(nativeWriters, true);
    }
    return report;
}

} // namespace

void STDMETHODCALLTYPE ScarlettCommandList::SetGraphicsPipelineX(ScarlettCommandList* self, const void* titlePipeline)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetGraphicsPipelineX", 0xC8, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            TraceArgValue(titlePipeline));
        return;
    }
    // Title pipeline binds restore the baked coverage, including a rebind
    // of the same title pipeline after a dynamic coverage override.
    self->SetQuadSampleMask(std::nullopt);
    // Hot fast-path: re-binding the already-active compute PSO skips both pipelineRegistry
    // and computeRegistry mutex lookups.
    if (titlePipeline != nullptr &&
        self->lastPipelineWasCompute &&
        self->computeRecording.ActiveTitlePso() == titlePipeline &&
        self->computeRecording.ActivePso() != nullptr &&
        !self->computeRecording.ActivePso()->pendingTranslation &&
        !self->computeRecording.ActivePso()->registration.expired() &&
        !pc_compat::TraceEnabled()) {
        const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
        if (FAILED(streamHr)) {
            self->RecordFailure("SetGraphicsPipelineX", 0xC8, _ReturnAddress(), streamHr,
                                TraceArgValue(titlePipeline));
            return;
        }
        return;
    }
    HRESULT hr = E_NOINTERFACE;
    const bool isComputeQueue =
        (self->desktop != nullptr && self->desktop->GetType() == D3D12_COMMAND_LIST_TYPE_COMPUTE);
    if (self->pipelineRegistry && !isComputeQueue) {
        hr = self->graphicsRecording.RecordPipeline(self->desktop.Get(), self->stream, *self->pipelineRegistry,
                                                  titlePipeline);
        if (SUCCEEDED(hr)) {
            const void* const prevTitlePso = self->graphicsPipelineIdentity;
            self->graphicsPipelineIdentity = titlePipeline;
            self->lastPipelineWasCompute = false;
            self->computeRecording.OnGraphicsPipelineBound();
            const auto& binding = self->graphicsRecording.Active();
            if (prevTitlePso != titlePipeline || (binding && binding->pipeline != nullptr)) {
                self->desktopGfxCache.InvalidatePso();
            }
            if (binding && !binding->pipeline) {
                binding->translatedOverlay.RequestDemandPrewarm();
            }
            if (pc_compat::TraceEnabled()) {
                static std::atomic<uint64_t> s_bindC8Trace{0};
                if (pc_compat::ShouldSampleHotTrace(s_bindC8Trace, false)) {
                    pc_compat::Trace("[pc_compat] Scarlett graphics bind 0xC8 list=%p pso=%p -> 0x00000000",
                                     self, titlePipeline);
                }
            }
            return;
        }
        if (hr != E_NOINTERFACE) {
            self->RecordFailure("SetGraphicsPipelineX", 0xC8, _ReturnAddress(), hr, TraceArgValue(titlePipeline));
            return;
        }
    } else {
        const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
        if (FAILED(streamHr)) {
            self->RecordFailure("SetGraphicsPipelineX", 0xC8, _ReturnAddress(), streamHr,
                                TraceArgValue(titlePipeline));
            return;
        }
    }
    if (auto computeEntry = LookupCachedComputePipeline(self->computeRegistry.get(), titlePipeline)) {
        self->graphicsPipelineIdentity = nullptr;
        self->lastPipelineWasCompute = true;
        self->desktopGfxCache.InvalidatePso();
        self->computeRecording.BindComputePipeline(computeEntry, titlePipeline);
        if (pc_compat::TraceEnabled()) {
            static std::atomic<UINT64> computeBindCount{0};
            static std::mutex computeDistinctMutex;
            static std::array<const void*, 32> distinctComputePsos{};
            static size_t distinctComputeCount = 0;
            static std::atomic<size_t> distinctComputeCountAtomic{0};
            bool isNewDistinct = false;
            if (distinctComputeCountAtomic.load(std::memory_order_relaxed) < distinctComputePsos.size()) {
                std::lock_guard lock(computeDistinctMutex);
                const auto end = distinctComputePsos.begin() + static_cast<std::ptrdiff_t>(distinctComputeCount);
                if (std::find(distinctComputePsos.begin(), end, titlePipeline) == end &&
                    distinctComputeCount < distinctComputePsos.size()) {
                    distinctComputePsos[distinctComputeCount++] = titlePipeline;
                    distinctComputeCountAtomic.store(distinctComputeCount, std::memory_order_relaxed);
                    isNewDistinct = true;
                }
            }
            UINT64 sample = 0;
            if (ShouldSampleTrace(computeBindCount, sample) || isNewDistinct) {
                pc_compat::Trace("[pc_compat] Scarlett compute bind 0xC8 list=%p pso=%p pending=%u slot=0x%X "
                                 "distinct=%u -> 0x00000000 (sample=%llu)",
                                 self, titlePipeline, computeEntry->pendingTranslation ? 1u : 0u,
                                 computeEntry->creationSlot,
                                 isNewDistinct ? 1u : 0u, static_cast<unsigned long long>(sample));
            }
        }
        return;
    }
    self->computeRecording.ClearActivePipeline();
    if (hr == E_NOINTERFACE) {
        self->graphicsPipelineIdentity = nullptr;
        self->lastPipelineWasCompute = false;
        if (titlePipeline) {
            self->RecordFailure("SetGraphicsPipelineX", 0xC8, _ReturnAddress(),
                                DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, TraceArgValue(titlePipeline));
        }
        if (pc_compat::TraceEnabled()) {
            static std::atomic<UINT64> unregBindCount{0};
            static std::mutex distinctMutex;
            static std::array<const void*, 16> distinctPsos{};
            static size_t distinctCount = 0;
            static std::atomic<size_t> distinctCountAtomic{0};
            bool isNewDistinct = false;
            if (distinctCountAtomic.load(std::memory_order_relaxed) < distinctPsos.size()) {
                std::lock_guard lock(distinctMutex);
                const auto end = distinctPsos.begin() + static_cast<std::ptrdiff_t>(distinctCount);
                if (std::find(distinctPsos.begin(), end, titlePipeline) == end &&
                    distinctCount < distinctPsos.size()) {
                    distinctPsos[distinctCount++] = titlePipeline;
                    distinctCountAtomic.store(distinctCount, std::memory_order_relaxed);
                    isNewDistinct = true;
                }
            }
            UINT64 sample = 0;
            if (ShouldSampleTrace(unregBindCount, sample) || isNewDistinct) {
                pc_compat::Trace("[pc_compat] Scarlett pipeline bind 0xC8 unregistered list=%p pso=%p distinct=%u -> 0x%08lX (sample=%llu)",
                                 self, titlePipeline, isNewDistinct ? 1u : 0u,
                                 static_cast<DWORD>(self->recordingStatus),
                                 static_cast<unsigned long long>(sample));
            }
        }
        return;
    }
    self->RecordFailure("SetGraphicsPipelineX", 0xC8, _ReturnAddress(), hr, TraceArgValue(titlePipeline));
    static std::atomic<uint64_t> s_bindC8Trace{0};
    if (pc_compat::ShouldSampleHotTrace(s_bindC8Trace, true)) {
        pc_compat::Trace("[pc_compat] Scarlett graphics bind 0xC8 list=%p pso=%p -> 0x%08lX",
                         self, titlePipeline, static_cast<DWORD>(hr));
    }
}


void STDMETHODCALLTYPE ScarlettCommandList::SetComputeRootSignatureX(ScarlettCommandList* self, const void* titleRoot)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetComputeRootSignatureX", 0x108, _ReturnAddress(),
                            DXGI_ERROR_INVALID_CALL, TraceArgValue(titleRoot));
        return;
    }
    const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
    if (FAILED(streamHr)) {
        self->RecordFailure("SetComputeRootSignatureX", 0x108, _ReturnAddress(),
                            streamHr, TraceArgValue(titleRoot));
        return;
    }
    // Per D3D12 spec, re-binding the identical registered compute root signature is a no-op
    // that preserves staged root arguments and avoids cache/probe churn.
    if (titleRoot != nullptr &&
        titleRoot == self->computeRecording.ActiveTitleRoot() &&
        self->computeRecording.ActiveRoot() != nullptr) {
        if (self->computeRecording.ActiveTitlePso() != nullptr || self->graphicsPipelineIdentity == nullptr) {
            self->lastPipelineWasCompute = true;
        }
        return;
    }
    auto rsEntry = LookupCachedRootSignature(self->rootSignatureCatalog.get(), titleRoot);
    if (self->computeRecording.ActiveTitlePso() != nullptr || self->graphicsPipelineIdentity == nullptr) {
        self->lastPipelineWasCompute = true;
    }
    self->computeRecording.BindComputeRootSignature(titleRoot, rsEntry);
    if (!rsEntry) {
        if (pc_compat::TraceEnabled()) {
            static std::atomic<UINT64> unreg108Count{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(unreg108Count, sample)) {
                const UINT_PTR rva = ResolveCallerRva(_ReturnAddress());
                pc_compat::Trace("[pc_compat] Scarlett compute staged slot=0x108 list=%p pso=%p rva=0x%llX "
                                 "root=%p -> 0x00000000 (sample=%llu)",
                                 self, self->computeRecording.ActiveTitlePso(),
                                 static_cast<unsigned long long>(rva), titleRoot,
                                 static_cast<unsigned long long>(sample));
            }
        }
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::SetComputeRootDescriptorTableX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT64 baseDescriptor)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetComputeRootDescriptorTableX", 0x118, _ReturnAddress(),
                            DXGI_ERROR_INVALID_CALL, rootParameterIndex, baseDescriptor);
        return;
    }
    const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
    if (FAILED(streamHr)) {
        self->RecordFailure("SetComputeRootDescriptorTableX", 0x118, _ReturnAddress(),
                            streamHr, rootParameterIndex, baseDescriptor);
        return;
    }
    if (rootParameterIndex >= pc_compat::scarlett_compute::ComputeCommandRecording::kMaxTitleRootParams) {
        self->RecordFailure("SetComputeRootDescriptorTableX", 0x118, _ReturnAddress(),
                            E_INVALIDARG, rootParameterIndex, baseDescriptor);
        return;
    }
    self->computeRecording.StageDescriptorTable(rootParameterIndex, baseDescriptor);
    // Logging must not resolve and materialize pending slots before a consumer uses them.
    if (!pc_compat::TraceEnabled() || self->computeRecording.ActiveRoot()) {
        return;
    }
    static std::atomic<UINT64> staged118Count{0};
    UINT64 sample = 0;
    if (ShouldSampleTrace(staged118Count, sample)) {
        const UINT_PTR rva = ResolveCallerRva(_ReturnAddress());
        pc_compat::Trace("[pc_compat] Scarlett compute staged slot=0x118 list=%p pso=%p rva=0x%llX "
                         "p=%u desc=0x%llX root=missing (sample=%llu)",
                         self, self->computeRecording.ActiveTitlePso(),
                         static_cast<unsigned long long>(rva), rootParameterIndex,
                         static_cast<unsigned long long>(baseDescriptor),
                         static_cast<unsigned long long>(sample));
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::SetComputeRoot32BitConstantX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT srcData, UINT destOffsetIn32BitValues)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetComputeRoot32BitConstantX", 0x128, _ReturnAddress(),
                            DXGI_ERROR_INVALID_CALL, rootParameterIndex, srcData, destOffsetIn32BitValues);
        return;
    }
    const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
    if (FAILED(streamHr)) {
        self->RecordFailure("SetComputeRoot32BitConstantX", 0x128, _ReturnAddress(),
                            streamHr, rootParameterIndex, srcData, destOffsetIn32BitValues);
        return;
    }
    const HRESULT stageHr = self->computeRecording.StageRoot32BitConstant(
        rootParameterIndex, srcData, destOffsetIn32BitValues);
    if (FAILED(stageHr)) {
        self->RecordFailure("SetComputeRoot32BitConstantX", 0x128, _ReturnAddress(),
                            stageHr, rootParameterIndex, srcData, destOffsetIn32BitValues);
        return;
    }
    if (pc_compat::TraceEnabled()) {
        const auto& activeRoot = self->computeRecording.ActiveRoot();
        const bool accepted =
            activeRoot && activeRoot->Accepts32BitConstants(rootParameterIndex, 1u, destOffsetIn32BitValues);
        if (!accepted) {
            static std::atomic<UINT64> staged128Count{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(staged128Count, sample)) {
                const UINT_PTR rva = ResolveCallerRvaCached(_ReturnAddress());
                pc_compat::Trace("[pc_compat] Scarlett compute staged slot=0x128 list=%p pso=%p rva=0x%llX "
                                 "p=%u val=0x%08X off=%u -> 0x00000000 (sample=%llu)",
                                 self, self->computeRecording.ActiveTitlePso(),
                                 static_cast<unsigned long long>(rva), rootParameterIndex,
                                 srcData, destOffsetIn32BitValues,
                                 static_cast<unsigned long long>(sample));
            }
        }
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::SetComputeRoot32BitConstantsX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT num32BitValues,
    const void* pSrcData, UINT destOffsetIn32BitValues)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetComputeRoot32BitConstantsX", 0x138, _ReturnAddress(),
                            DXGI_ERROR_INVALID_CALL, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
        return;
    }
    const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
    if (FAILED(streamHr)) {
        self->RecordFailure("SetComputeRoot32BitConstantsX", 0x138, _ReturnAddress(),
                            streamHr, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
        return;
    }
    constexpr UINT kMaxDwords = pc_compat::scarlett_compute::StagedRootConstants::kMaxDwordsPerParam;
    if (num32BitValues > kMaxDwords) {
        self->RecordFailure("SetComputeRoot32BitConstantsX", 0x138, _ReturnAddress(),
                            E_INVALIDARG, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
        return;
    }
    UINT32 values[kMaxDwords];
    if (num32BitValues > 0u) {
        const SIZE_T wantBytes = static_cast<SIZE_T>(num32BitValues) * sizeof(UINT32);
        if (!pSrcData || !pc_compat::detail::SehCopyCurrentProcessMemory(values, pSrcData, wantBytes)) {
            self->RecordFailure("SetComputeRoot32BitConstantsX", 0x138, _ReturnAddress(),
                                E_INVALIDARG, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
            return;
        }
    }
    const HRESULT stageHr = self->computeRecording.StageRoot32BitConstants(
        rootParameterIndex,
        std::span<const UINT32>(values, num32BitValues),
        destOffsetIn32BitValues);
    if (FAILED(stageHr)) {
        self->RecordFailure("SetComputeRoot32BitConstantsX", 0x138, _ReturnAddress(),
                            stageHr, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
        return;
    }
    if (pc_compat::TraceEnabled()) {
        const auto& activeRoot = self->computeRecording.ActiveRoot();
        const bool accepted =
            activeRoot && activeRoot->Accepts32BitConstants(rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
        if (!accepted) {
            static std::atomic<UINT64> staged138Count{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(staged138Count, sample)) {
                const UINT_PTR rva = ResolveCallerRvaCached(_ReturnAddress());
                pc_compat::Trace("[pc_compat] Scarlett compute staged slot=0x138 list=%p pso=%p rva=0x%llX "
                                 "p=%u n=%u off=%u -> 0x00000000 (sample=%llu)",
                                 self, self->computeRecording.ActiveTitlePso(),
                                 static_cast<unsigned long long>(rva), rootParameterIndex,
                                 num32BitValues, destOffsetIn32BitValues,
                                 static_cast<unsigned long long>(sample));
            }
        }
    }
}

namespace {

template<UINT Slot, auto Stage, auto Accepts>
void SetComputeRootView(
    ScarlettCommandList* list, UINT rootParameterIndex, UINT64 bufferLocation,
    const char* operation, void* caller)
{
    if (FAILED(list->recordingStatus)) {
        return;
    }
    if (list->closed) {
        list->RecordFailure(operation, Slot, caller, DXGI_ERROR_INVALID_CALL,
                            rootParameterIndex, bufferLocation);
        return;
    }
    const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(list->stream);
    if (FAILED(streamHr)) {
        list->RecordFailure(operation, Slot, caller, streamHr, rootParameterIndex, bufferLocation);
        return;
    }
    if (rootParameterIndex >= pc_compat::scarlett_compute::ComputeCommandRecording::kMaxTitleRootParams) {
        list->RecordFailure(operation, Slot, caller, E_INVALIDARG, rootParameterIndex, bufferLocation);
        return;
    }
    (list->computeRecording.*Stage)(rootParameterIndex, bufferLocation);
    if (!pc_compat::TraceEnabled()) {
        return;
    }
    const auto& activeRoot = list->computeRecording.ActiveRoot();
    if (activeRoot && (activeRoot.get()->*Accepts)(rootParameterIndex)) {
        return;
    }
    static std::atomic<UINT64> stagedCount{0};
    UINT64 sample = 0;
    if (ShouldSampleTrace(stagedCount, sample)) {
        const UINT_PTR rva = ResolveCallerRvaCached(caller);
        pc_compat::Trace("[pc_compat] Scarlett compute staged slot=0x%X list=%p pso=%p rva=0x%llX "
                         "p=%u va=0x%llX -> 0x00000000 (sample=%llu)",
                         Slot, list, list->computeRecording.ActiveTitlePso(),
                         static_cast<unsigned long long>(rva), rootParameterIndex,
                         static_cast<unsigned long long>(bufferLocation),
                         static_cast<unsigned long long>(sample));
    }
}

} // namespace

void STDMETHODCALLTYPE ScarlettCommandList::SetComputeRootCbvX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT64 bufferLocation)
{
    SetComputeRootView<0x148,
                       &pc_compat::scarlett_compute::ComputeCommandRecording::StageRootCbv,
                       &pc_compat::scarlett_compute::RootSignatureCatalog::Entry::AcceptsRootCbv>(
        self, rootParameterIndex, bufferLocation, "SetComputeRootCbvX", _ReturnAddress());
}

void STDMETHODCALLTYPE ScarlettCommandList::SetComputeRootSrvX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT64 bufferLocation)
{
    SetComputeRootView<0x158,
                       &pc_compat::scarlett_compute::ComputeCommandRecording::StageRootSrv,
                       &pc_compat::scarlett_compute::RootSignatureCatalog::Entry::AcceptsRootSrv>(
        self, rootParameterIndex, bufferLocation, "SetComputeRootSrvX", _ReturnAddress());
}

void STDMETHODCALLTYPE ScarlettCommandList::SetComputeRootUavX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT64 bufferLocation)
{
    SetComputeRootView<0x168,
                       &pc_compat::scarlett_compute::ComputeCommandRecording::StageRootUav,
                       &pc_compat::scarlett_compute::RootSignatureCatalog::Entry::AcceptsRootUav>(
        self, rootParameterIndex, bufferLocation, "SetComputeRootUavX", _ReturnAddress());
}

template<UINT Slot>
void ScarlettCommandList::DispatchCommon(
    ScarlettCommandList* self, const char* opName,
    UINT threadGroupCountX, UINT threadGroupCountY, UINT threadGroupCountZ, UINT flags, void* caller)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure(opName, Slot, caller,
                            DXGI_ERROR_INVALID_CALL, threadGroupCountX, threadGroupCountY, threadGroupCountZ);
        return;
    }
    const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
    if (FAILED(streamHr)) {
        self->RecordFailure(opName, Slot, caller,
                            streamHr, threadGroupCountX, threadGroupCountY, threadGroupCountZ);
        return;
    }
    GetPhaseProfileCounters().computeRecordingAttempts.fetch_add(1ull);
    // A zero group count is a legal no-op, not a missing producer.
    if (threadGroupCountX == 0u || threadGroupCountY == 0u || threadGroupCountZ == 0u) {
        return;
    }
    // Pending title/post-dispatch barriers must not survive a dispatch
    // boundary: they are otherwise flushed only at graphics preparation,
    // seal, or close, leaving compute-to-compute dependencies without an
    // intervening barrier in the native stream (C05-Indoor flicker).
    cmdlist_core_detail::FlushPendingBarriersIfAny(self);
    const void* const curTitlePso = self->computeRecording.ActiveTitlePso();

    HRESULT demandPsoHr = S_FALSE;
    auto activeComputePso = self->computeRecording.ActivePso();
    if (activeComputePso && (activeComputePso->dropOnly || activeComputePso->unavailableTranslation)) {
        pc_compat::d3d12_internal::AccumulateTranslatedComputePsoDropSample(
            activeComputePso.get(), curTitlePso, /*indirect=*/false);
        self->RecordFailure("DispatchX: missing compute translation", Slot, caller,
                            E_NOTIMPL, threadGroupCountX, threadGroupCountY, threadGroupCountZ);
        return;
    }
    demandPsoHr = ResolveDemandedComputePipeline(*self);
    activeComputePso = self->computeRecording.ActivePso();
    if (activeComputePso && activeComputePso->translatedPlan &&
        activeComputePso->translatedPlan->memory.Required() &&
        !self->translatedPageDirectory) {
        auto& counters = pc_compat::scarlett_compute::GetTranslatedComputeDispatchCounters();
        counters.skipped.fetch_add(1ull, std::memory_order_relaxed);
        counters.skipSlotMemoryDirect.fetch_add(1ull, std::memory_order_relaxed);
        self->RecordFailure("DispatchX: slot-memory backing unavailable", Slot, caller,
                            E_NOTIMPL, threadGroupCountX, threadGroupCountY, threadGroupCountZ);
        return;
    }
    const bool computePipelineUnavailable =
        (!activeComputePso || activeComputePso->pendingTranslation || !activeComputePso->pipeline);
    const auto activeHeaps = std::span<ID3D12DescriptorHeap* const>(
        self->activeDesktopDescriptorHeaps.data(), self->activeDesktopDescriptorHeapCount);

    if (computePipelineUnavailable) {
        char failureDetails[192]{};
        FormatDemandedComputeFailureDetails(demandPsoHr, curTitlePso, activeComputePso.get(), failureDetails);
        const bool pendingOrTimedOut =
            (demandPsoHr == E_PENDING || demandPsoHr == HRESULT_FROM_WIN32(ERROR_TIMEOUT)) &&
            activeComputePso && activeComputePso->pendingTranslation;
        if (pendingOrTimedOut) {
            auto& counters = pc_compat::scarlett_compute::GetTranslatedComputeDispatchCounters();
            counters.skipped.fetch_add(1ull, std::memory_order_relaxed);
            static std::atomic<uint64_t> pendingSkips{0ull};
            if (pc_compat::ShouldSampleHotTrace(pendingSkips)) {
                pc_compat::Trace(
                    "[pc_compat][compute-pending] demanded PSO timed out; failing closed; list=%p pso=%p hr=0x%08X",
                    self, curTitlePso, static_cast<unsigned>(demandPsoHr));
            }
            UINT64 sha = 0;
            std::memcpy(&sha, activeComputePso->shaderHash.data(), sizeof(sha));
            sync_diag::Note(sync_diag::PendingComputeWork, sync_diag::Ptr(self->desktop.Get()),
                self->recordingGeneration, sync_diag::Ptr(curTitlePso), sha,
                threadGroupCountX, threadGroupCountY, threadGroupCountZ);
            self->RecordFailure("DispatchX: demanded compute PSO timed out", Slot, caller,
                                (demandPsoHr == E_PENDING) ? HRESULT_FROM_WIN32(ERROR_TIMEOUT) : demandPsoHr,
                                threadGroupCountX, threadGroupCountY, threadGroupCountZ, failureDetails);
            return;
        }
        self->RecordFailure("DispatchX: demanded compute PSO unavailable", Slot, caller,
                            FAILED(demandPsoHr) ? demandPsoHr : E_FAIL,
                            threadGroupCountX, threadGroupCountY, threadGroupCountZ, failureDetails);
        return;
    }

    pc_compat::scarlett_compute::ComputeCommandRecording::DispatchReport report{};
    bool mayMutateLiveBatchInputs = true;
    {
        auto& phase = GetPhaseProfileCounters();
        phase.unconditionalWorkHeartbeat.fetch_add(1ull, std::memory_order_relaxed);
        ScopedPhaseTimer timer(phase.computeDispatchTicks, &phase.computeDispatchCount);
        RecordFramewaitsDispatch();
        ComputeDispatchContext context(*self);
        ScopedActiveComputeRefreshList activeRefreshGuard(self, context.refresh.listGeneration);
        OptTranslatedComputeExec exec{};
        exec.groupsX = threadGroupCountX;
        exec.groupsY = threadGroupCountY;
        exec.groupsZ = threadGroupCountZ;
        exec.dispatchFlags = flags;
        report = RecordComputeWorkload(self, activeHeaps, exec, context, &mayMutateLiveBatchInputs);
    }
    if (report.outcome == pc_compat::scarlett_compute::ComputeCommandRecording::DispatchOutcome::RecordedNative) {
        self->desktopGraphicsRootClobbered = true;
        self->activeDesktopGraphicsRoot = nullptr;
        if (mayMutateLiveBatchInputs) {
            const auto& activePsoCheck = self->computeRecording.ActivePso();
            if (activePsoCheck && activePsoCheck->translatedPlan && self->indirectClampScratch) {
                // TryRecordTranslatedComputeOptimized already enqueued/emitted post-dispatch UAV
                // barriers covering its writes (flushed before the next clamp).
                self->hasUnrestoredDefaultWrite = true;
                self->indirectClampScratch->CloseLiveBatch();
            } else {
                self->NotifyIndirectClampBarrierOrWrite(nullptr);
            }
        }
        const UINT effectiveX = report.convertedThreadDimensions ? report.effectiveGroupsX : threadGroupCountX;
        const UINT effectiveY = report.convertedThreadDimensions ? report.effectiveGroupsY : threadGroupCountY;
        const UINT effectiveZ = report.convertedThreadDimensions ? report.effectiveGroupsZ : threadGroupCountZ;
        {
            const auto& activePso = self->computeRecording.ActivePso();
            const uint8_t* shaPtr = (activePso && activePso->translatedPlan)
                ? activePso->translatedPlan->sourceSha256.data()
                : nullptr;
            self->PushRecentOpTrace(1u, shaPtr, effectiveX, effectiveY, effectiveZ,
                                    static_cast<UINT64>(flags));
        }
        if (pc_compat::TraceEnabled()) {
            static std::atomic<UINT64> nativeCount{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(nativeCount, sample)) {
                pc_compat::Trace("[pc_compat] Scarlett compute native dispatch 0x%X list=%p pso=%p root=%p "
                                 "groups=(%u,%u,%u) threads=(%u,%u,%u) threadDims=%u flags=0x%X (sample=%llu)",
                                 Slot, self, self->computeRecording.ActiveTitlePso(),
                                 self->computeRecording.ActiveTitleRoot(),
                                 effectiveX, effectiveY, effectiveZ,
                                 threadGroupCountX, threadGroupCountY, threadGroupCountZ,
                                 report.convertedThreadDimensions ? 1u : 0u,
                                 flags, static_cast<unsigned long long>(sample));
                TraceComputeDispatchCountersSummary("native", sample);
            }
        }
        return;
    }
    if (pc_compat::TraceEnabled()) {
        TraceSampledComputeSkipDiagnostic(Slot, self, report, caller);
    }
    if (activeComputePso->translatedPlan && activeComputePso->translatedPlan->RequiresNativeViews()) {
        char details[224]{};
        FormatNativeBindingFailure(self->computeRecording,report,details);
        self->RecordFailure("DispatchX: native resource binding rejected", Slot, caller, report.status,
                            threadGroupCountX, threadGroupCountY, threadGroupCountZ, details);
        return;
    }
    // A valid compute PSO is bound; drop only this individual dispatch on transient
    // resource/descriptor rejection rather than poisoning the entire command list.
}

template void ScarlettCommandList::DispatchCommon<0x70>(
    ScarlettCommandList* self, const char* opName,
    UINT threadGroupCountX, UINT threadGroupCountY, UINT threadGroupCountZ, UINT flags, void* caller);
template void ScarlettCommandList::DispatchCommon<0x280>(
    ScarlettCommandList* self, const char* opName,
    UINT threadGroupCountX, UINT threadGroupCountY, UINT threadGroupCountZ, UINT flags, void* caller);

HRESULT ResolveDemandedComputePipeline(ScarlettCommandList& list, bool* attemptedLazyResolve) noexcept
{
    auto& recording = list.computeRecording;
    const auto& registry = list.computeRegistry;
    if (attemptedLazyResolve) {
        *attemptedLazyResolve = false;
    }
    const auto& active = recording.ActivePso();
    if (active && (active->dropOnly || active->unavailableTranslation)) {
        return E_NOTIMPL;
    }
    if (active && !active->pendingTranslation && active->pipeline) {
        active->NoteDispatch();
        return S_OK;
    }
    const void* const titlePso = recording.ActiveTitlePso();
    if (!titlePso || !registry) {
        return S_FALSE;
    }

    // Resolve the recorded generation, even if its proxy was released and
    // the allocator reused the address before Dispatch or ExecuteIndirect.
    if (active && active->pendingTranslation) {
        const auto pending = active->pending;
        if (!pending) return E_NOTIMPL;
        if (attemptedLazyResolve) *attemptedLazyResolve = true;
        const HRESULT hr = pending->Wait();
        if (FAILED(hr)) return hr;
        if (!pending->ready || !pending->ready->pipeline) return E_FAIL;
        pending->ready->NoteDispatch();
        recording.BindComputePipeline(pending->ready, titlePso);
        return S_OK;
    }
    // Resolve a binding recorded with just the title identity.
    auto latest = registry->Find(titlePso);
    if (!latest || latest->pendingTranslation || !latest->pipeline ||
        latest->dropOnly || latest->unavailableTranslation) return S_FALSE;
    latest->NoteDispatch();
    recording.BindComputePipeline(std::move(latest), titlePso);
    return S_OK;
}

bool ScarlettCommandList::TryRecordTranslatedIndirectCompute(
    ID3D12CommandSignature* cmdSig, UINT maxCount, ID3D12Resource* clampedArgs,
    UINT64 clampedArgOffset, ID3D12Resource* countBuf, UINT64 countOffset,
    bool* outMayMutateLiveBatchInputs,
    std::span<const CommandSignatureMeta::ConstantArg> guestConstantArgs,
    bool writesWideOffset) noexcept
{
    if (outMayMutateLiveBatchInputs) {
        *outMayMutateLiveBatchInputs = true;
    }
    using namespace binding_detail;
    if (FAILED(recordingStatus) || closed || !desktop || !cmdSig || !clampedArgs || maxCount == 0u) {
        return false;
    }
    const D3D12_COMMAND_LIST_TYPE listType = desktop->GetType();
    if (listType != D3D12_COMMAND_LIST_TYPE_DIRECT &&
        listType != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        return false;
    }
    if (listType == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        RestoreTextureStates();
    }
    // Same dispatch-boundary barrier rule as DispatchCommon.
    cmdlist_core_detail::FlushPendingBarriersIfAny(this);
    // The outer recorder invalidates native state when a clamp really runs.
    // Appending to an existing batch emits no clamp, so its bindings may survive.
    // The outer indirect recorder resolves demand before recording any clamp
    // or chunk. Do not wait a second time after modifying the native list.
    const auto activeComputePso = computeRecording.ActivePso();
    if (!activeComputePso || activeComputePso->pendingTranslation || !activeComputePso->pipeline ||
        !activeComputePso->translatedPlan || !activeComputePso->translatedRoot) {
        RecordFailure("ExecuteIndirectX: demanded compute PSO unavailable", 0x1E8,
                      _ReturnAddress(), E_FAIL, maxCount);
        return false;
    }
    const auto activeHeaps = std::span<ID3D12DescriptorHeap* const>(
        activeDesktopDescriptorHeaps.data(), activeDesktopDescriptorHeapCount);
    auto& phase = GetPhaseProfileCounters();
    phase.unconditionalWorkHeartbeat.fetch_add(1ull, std::memory_order_relaxed);
    ScopedPhaseTimer timer(phase.computeDispatchTicks, &phase.computeDispatchCount);
    RecordFramewaitsDispatch();
    ComputeDispatchContext context(*this);
    ScopedActiveComputeRefreshList activeRefreshGuard(this, context.refresh.listGeneration);
    OptTranslatedComputeExec exec{};
    exec.isIndirect = true;
    exec.mutatesRootConstants = writesWideOffset || !guestConstantArgs.empty();
    exec.guestConstantArgs = guestConstantArgs;
    exec.cmdSig = cmdSig;
    exec.maxCount = maxCount;
    exec.argBuffer = clampedArgs;
    exec.argOffset = clampedArgOffset;
    exec.countBuffer = countBuf;
    exec.countOffset = countOffset;
    const auto report = RecordComputeWorkload(
        this, activeHeaps, exec, context, outMayMutateLiveBatchInputs);
    if (report.outcome == pc_compat::scarlett_compute::ComputeCommandRecording::DispatchOutcome::RecordedNative) {
        {
            const uint8_t* shaPtr = (activeComputePso && activeComputePso->translatedPlan)
                ? activeComputePso->translatedPlan->sourceSha256.data()
                : nullptr;
            PushRecentOpTrace(2u, shaPtr, maxCount, static_cast<UINT32>(clampedArgOffset),
                              static_cast<UINT32>(countOffset), countBuf ? 1ull : 0ull);
        }
        desktopGraphicsRootClobbered = true;
        activeDesktopGraphicsRoot = nullptr;
        return true;
    }
    if (pc_compat::TraceEnabled()) {
        static std::atomic<UINT64> s_indirectSkipCount{0ull};
        UINT64 sample = 0ull;
        if (ShouldSampleTrace(s_indirectSkipCount, sample)) {
            pc_compat::Trace(
                "[pc_compat][translated-compute] indirect-skip reason=%s list=%p pso=%p maxCount=%u (sample=%llu)",
                report.reason ? report.reason : "unknown", this,
                computeRecording.ActiveTitlePso(), maxCount,
                static_cast<unsigned long long>(sample));
        }
    }
    if (activeComputePso->translatedPlan->RequiresNativeViews()) {
        char details[224]{};
        FormatNativeBindingFailure(computeRecording,report,details);
        RecordFailure("ExecuteIndirectX: native resource binding rejected", 0x1E8, _ReturnAddress(),
                      report.status, maxCount, 0, 0, details);
    }
    // Drop only this indirect compute workload on transient resource/descriptor
    // rejection; TryRecordTranslatedExecuteIndirect records the skip without poisoning.
    return false;
}



} // namespace pc_compat::d3d12_internal
