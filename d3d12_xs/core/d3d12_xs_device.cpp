#include "device/device_internal.h"
#include "../scarlett_command_allocator.h"
#include "../scarlett_fence.h"
#include "../scarlett_resource_bridge.h"
#include "uma/uma_buffer_refresh.h"
#include "../../xg_xs/xg_xs_abi.h"

#include <limits>

namespace pc_compat::d3d12_internal {

namespace {

// Signature layouts are immutable and belong to the native D3D12 object.
constexpr GUID kCommandSignatureMetaGuid{
    0x3e40bd20, 0xa865, 0x4275, {0xa9, 0x1f, 0xe8, 0x39, 0x54, 0xb9, 0x22, 0x6c}};

UINT IndirectArgumentByteSize(const D3D12_INDIRECT_ARGUMENT_DESC& arg) noexcept
{
    switch (static_cast<UINT>(arg.Type)) {
    case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW:
        return static_cast<UINT>(sizeof(D3D12_DRAW_ARGUMENTS));
    case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED:
        return static_cast<UINT>(sizeof(D3D12_DRAW_INDEXED_ARGUMENTS));
    case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH:
        return static_cast<UINT>(sizeof(D3D12_DISPATCH_ARGUMENTS));
    case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW:
        return static_cast<UINT>(sizeof(D3D12_VERTEX_BUFFER_VIEW));
    case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW:
        return static_cast<UINT>(sizeof(D3D12_INDEX_BUFFER_VIEW));
    case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT:
        return arg.Constant.Num32BitValuesToSet * static_cast<UINT>(sizeof(UINT32));
    case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
    case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
    case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW:
        return static_cast<UINT>(sizeof(D3D12_GPU_VIRTUAL_ADDRESS));
    case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS:
        return static_cast<UINT>(sizeof(D3D12_DISPATCH_RAYS_DESC));
    case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH:
        return static_cast<UINT>(sizeof(D3D12_DISPATCH_MESH_ARGUMENTS));
    case D3D12_INDIRECT_ARGUMENT_TYPE_INCREMENTING_CONSTANT:
        return static_cast<UINT>(sizeof(UINT32));
    case 0x64u: // D3D12XBOX_INDIRECT_ARGUMENT_TYPE_PADDING
        return arg.VertexBuffer.Slot; // Padding.SizeInBytes shares offset 0 of the union
    case 0x68u: // D3D12XBOX_DISPATCH_ARGUMENTS includes per-record Flags.
        return static_cast<UINT>(sizeof(D3D12_DISPATCH_ARGUMENTS) + sizeof(UINT));
    case 0x69u: // DISPATCH_L2: flags live in the signature descriptor.
        return static_cast<UINT>(sizeof(D3D12_DISPATCH_ARGUMENTS));
    case 0x6Bu: // D3D12XBOX_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH_X
        return pc_compat::ScarlettIndirectClampPass::kXboxMeshXArgumentBytes;
    default:
        return 12u;
    }
}

} // namespace

void RegisterCommandSignatureMeta(
    const void* cmdSigPtr,
    const D3D12_COMMAND_SIGNATURE_DESC& desc) noexcept
{
    if (!cmdSigPtr || desc.NumArgumentDescs == 0u || !desc.pArgumentDescs) {
        return;
    }
    CommandSignatureMeta meta{};
    meta.byteStride = desc.ByteStride;
    // Padding occupies source bytes but is not an executable argument.
    meta.numArguments = 0u;
    meta.hasRootArgs = false;
    UINT byteOff = 0u;
    UINT primaryType = static_cast<UINT>(desc.pArgumentDescs[desc.NumArgumentDescs - 1u].Type);
    bool foundNonPaddingPrimary = false;
    for (UINT i = 0u; i < desc.NumArgumentDescs; ++i) {
        const auto& arg = desc.pArgumentDescs[i];
        const UINT argType = static_cast<UINT>(arg.Type);
        if (argType != 0x64u) {
            ++meta.numArguments;
            primaryType = argType;
            meta.primaryArgumentByteOffset = byteOff;
            // The desktop header exposes the same union offset via VertexBuffer.Slot.
            meta.staticDispatchFlags = argType == 0x69u ? arg.VertexBuffer.Slot : 0u;
            foundNonPaddingPrimary = true;
        } else {
            if (!foundNonPaddingPrimary && IndirectArgumentByteSize(arg) > 0u) {
                meta.hasLeadingPadding = true;
            }
            if (!foundNonPaddingPrimary && i + 1u == desc.NumArgumentDescs) {
                meta.primaryArgumentByteOffset = byteOff;
            }
        }
        switch (argType) {
        case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT:
            meta.hasRootArgs = true;
            if (arg.Constant.Num32BitValuesToSet > 0u &&
                meta.constantArgCount < CommandSignatureMeta::kMaxConstantArgs) {
                meta.constantArgs[meta.constantArgCount++] = CommandSignatureMeta::ConstantArg{
                    byteOff,
                    arg.Constant.RootParameterIndex,
                    arg.Constant.DestOffsetIn32BitValues,
                    arg.Constant.Num32BitValuesToSet,
                };
            } else {
                meta.hasUnsupportedRootArgs = true;
            }
            break;
        case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
        case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
        case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW:
        case D3D12_INDIRECT_ARGUMENT_TYPE_INCREMENTING_CONSTANT:
            meta.hasRootArgs = true;
            meta.hasUnsupportedRootArgs = true;
            break;
        default:
            break;
        }
        if (arg.Type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED && !meta.hasDrawIndexed) {
            meta.hasDrawIndexed = true;
            meta.drawIndexedByteOffset = byteOff;
        }
        byteOff += IndirectArgumentByteSize(arg);
    }
    meta.primaryArgumentType = primaryType;
    meta.isDrawInstanced = (primaryType == static_cast<UINT>(D3D12_INDIRECT_ARGUMENT_TYPE_DRAW));
    meta.isDispatch = (primaryType == static_cast<UINT>(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH));
    meta.isDispatchMesh = (primaryType == static_cast<UINT>(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH) ||
                           primaryType == 0x6Bu);
    meta.isXboxExtendedDispatch = (primaryType == 0x68u || primaryType == 0x69u);
    ComPtr<ID3D12CommandSignature> signature;
    if (SUCCEEDED(static_cast<IUnknown*>(const_cast<void*>(cmdSigPtr))->QueryInterface(
            IID_PPV_ARGS(signature.GetAddressOf())))) {
        static_cast<void>(signature->SetPrivateData(kCommandSignatureMetaGuid, sizeof(meta), &meta));
    }
}

bool LookupCommandSignatureMeta(
    UINT64 cmdSigPtrValue,
    CommandSignatureMeta& outMeta) noexcept
{
    outMeta = {};
    if (cmdSigPtrValue == 0ull) {
        return false;
    }
    auto* signature = reinterpret_cast<ID3D12CommandSignature*>(
        static_cast<UINT_PTR>(cmdSigPtrValue));
    UINT size = sizeof(outMeta);
    return SUCCEEDED(signature->GetPrivateData(kCommandSignatureMetaGuid, &size, &outMeta)) &&
        size == sizeof(outMeta);
}

namespace {

bool QueryScarlettTiledAllocation(const D3D12_RESOURCE_DESC& desc,
                                  D3D12_RESOURCE_ALLOCATION_INFO& out) noexcept
{
    if (desc.SampleDesc.Count != 1u || desc.SampleDesc.Quality != 0u) {
        return false;
    }
    const UINT encodedLayout = static_cast<UINT>(desc.Layout);
    const bool nonRtDs =
        (desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                       D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) == 0u;

    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        if (desc.MipLevels != 1u) {
            return false;
        }
        const rdna2::Format fmt = rdna2::describe(desc.Format);
        if (fmt.bytes == 0u || !std::has_single_bit(fmt.bytes) || fmt.bytes > 16u || fmt.texels != 1u) {
            return false;
        }
        const UINT64 rawBytes = desc.Width * static_cast<UINT64>(desc.Height) *
            static_cast<UINT64>(desc.DepthOrArraySize) * static_cast<UINT64>(fmt.bytes);
        const bool explicit64KiB =
            (encodedLayout >= (0x100u | XG_SWIZZLE_MODE_64KB_Z) &&
             encodedLayout <= (0x100u | XG_SWIZZLE_MODE_64KB_R_X) &&
             !(encodedLayout >= (0x100u | XG_SWIZZLE_MODE_4KB_Z_X) &&
               encodedLayout <= (0x100u | XG_SWIZZLE_MODE_4KB_R_X))) ||
            desc.Layout == D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE;
        // Title callers may force Layout=0x105 (4KB_S) on TEXTURE3D before querying
        // GetResourceAllocationInfo, even when Alignment=0 (>64 KiB) promotes to 64 KiB 3D tiling.
        const bool promoted3dLayout =
            desc.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN ||
            (encodedLayout >= (0x100u | XG_SWIZZLE_MODE_4KB_Z) &&
             encodedLayout <= (0x100u | XG_SWIZZLE_MODE_4KB_R)) ||
            (encodedLayout >= (0x100u | XG_SWIZZLE_MODE_4KB_Z_X) &&
             encodedLayout <= (0x100u | XG_SWIZZLE_MODE_4KB_R_X));
        const bool implicit64KiB =
            promoted3dLayout &&
            (desc.Alignment == 0u ||
             desc.Alignment == D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT ||
             (desc.Alignment == D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT &&
              rawBytes > D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)) &&
            nonRtDs;
        if (!explicit64KiB && !implicit64KiB) {
            return false;
        }
        // D3D12 Standard Swizzle / ttdb_graphics 64 KiB 3D tile shapes (width x height x depth)
        // for 1/2/4/8/16 B/elem. Explicit 64KB_S / 64KB_S_X uses RDNA2 tile64KiB_3D (2B = 32x32x32).
        const bool explicit64kS =
            encodedLayout == (0x100u | XG_SWIZZLE_MODE_64KB_S) ||
            encodedLayout == (0x100u | XG_SWIZZLE_MODE_64KB_S_X);
        const UINT idx = static_cast<UINT>(std::countr_zero(fmt.bytes));
        constexpr UINT kTileW[5] = {64u, 64u, 32u, 32u, 16u};
        constexpr UINT kTileH[5] = {32u, 32u, 32u, 16u, 16u};
        constexpr UINT kTileD[5] = {32u, 16u, 16u, 16u, 16u};
        const UINT tileW = explicit64kS ? rdna2::tile64KiB_3D[idx].width() : kTileW[idx];
        const UINT tileH = explicit64kS ? rdna2::tile64KiB_3D[idx].height() : kTileH[idx];
        const UINT tileD = explicit64kS ? rdna2::tile64KiB_3D[idx].depth() : kTileD[idx];
        const UINT64 pw = rdna2::align(static_cast<size_t>(desc.Width), tileW);
        const UINT64 ph = rdna2::align(static_cast<size_t>(desc.Height), tileH);
        const UINT64 pd = rdna2::align(static_cast<size_t>(desc.DepthOrArraySize), tileD);
        const UINT64 bytes = pw * ph * pd * static_cast<UINT64>(fmt.bytes);
        if (bytes == 0u || bytes % D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT != 0u) {
            return false;
        }
        out = {bytes, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT};
        return true;
    }

    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        desc.Alignment != D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT) {
        return false;
    }

    const bool explicit4KiB =
        (encodedLayout >= (0x100u | XG_SWIZZLE_MODE_4KB_Z) &&
         encodedLayout <= (0x100u | XG_SWIZZLE_MODE_4KB_R)) ||
        (encodedLayout >= (0x100u | XG_SWIZZLE_MODE_4KB_Z_X) &&
         encodedLayout <= (0x100u | XG_SWIZZLE_MODE_4KB_R_X));
    const bool implicit4KiB =
        desc.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN &&
        nonRtDs;
    if (!explicit4KiB && !implicit4KiB) {
        return false;
    }
    if (pc_compat::uma_upload_detail::IsDepthOrMultiPlaneFormat(desc.Format) ||
        desc.Width == 0ull || desc.Width > pc_compat::uma_upload_detail::kMaxTextureDimension ||
        desc.Height == 0u || desc.Height > pc_compat::uma_upload_detail::kMaxTextureDimension ||
        desc.DepthOrArraySize == 0u || desc.DepthOrArraySize > pc_compat::uma_upload_detail::kMaxTextureArrayOrDepth) {
        return false;
    }

    const rdna2::Format fmt = rdna2::describe(desc.Format);
    if (fmt.bytes == 0u || !std::has_single_bit(fmt.bytes) || fmt.bytes > 16u || fmt.texels == 0u) {
        return false;
    }

    const UINT width = static_cast<UINT>(desc.Width);
    const UINT height = desc.Height;
    const UINT slices = static_cast<UINT>(desc.DepthOrArraySize);
    const UINT maxMips = static_cast<UINT>(std::bit_width((std::max)(width, height)));
    const UINT mipLevels = desc.MipLevels ? static_cast<UINT>(desc.MipLevels) : maxMips;
    if (mipLevels == 0u || mipLevels > maxMips || mipLevels > XG_MAX_MIPS) {
        return false;
    }

    const rdna2::Pattern& pattern = rdna2::tile4KiB[static_cast<UINT>(std::countr_zero(fmt.bytes))];
    const XG_SWIZZLE_MODE swizzleMode = explicit4KiB
        ? static_cast<XG_SWIZZLE_MODE>(encodedLayout & 0xFFu)
        : XG_SWIZZLE_MODE_4KB_S;
    const auto chain = rdna2::planTiledMipChain(
        mipLevels, width, height, fmt,
        pattern.pitchWidth, pattern.pitchHeight, 1u,
        /*thick=*/false, /*volume=*/false, swizzleMode);
    if (!chain.valid) {
        return false;
    }
    const UINT64 sliceBytes = static_cast<UINT64>(chain.slabStrideBytes);
    const UINT64 bytes = sliceBytes * static_cast<UINT64>(slices);
    if (bytes == 0ull || bytes % D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT != 0ull) {
        return false;
    }
    out = {bytes, D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT};
    return true;
}

} // namespace

void RegisterPrimaryDesktopDeviceForCrashForensics(ID3D12Device* device) noexcept;
void UnregisterPrimaryDesktopDeviceForCrashForensics(ID3D12Device* device) noexcept;
void DrainOrderedAsyncSubmitLaneForGlobalSync() noexcept;

HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateFenceX(ScarlettDevice* self, UINT64 initial, D3D12_FENCE_FLAGS flags,
                                                       REFIID iid, void** out)
{
    // Scarlett fence creation via device vtable slot 0x60.
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (initial == pc_compat::ScarlettFence::kRemoved) {
        return E_INVALIDARG;
    }
    const D3D12_FENCE_FLAGS desktopFlags = static_cast<D3D12_FENCE_FLAGS>(
        static_cast<UINT>(flags) & ~device_detail::kScarlettFenceFlagDstorageDebugUseAfterFree);
    ComPtr<ID3D12Fence> native;
    const HRESULT hr = device_detail::CreateWithOomRetry(
        self, "CreateFenceX", _ReturnAddress(),
        [&]() {
            native.Reset();
            return self->desktop->CreateFence(initial, desktopFlags, IID_PPV_ARGS(native.GetAddressOf()));
        });
    return FAILED(hr) ? hr : pc_compat::ScarlettFence::Wrap(native.Get(), iid, out);
}

UINT STDMETHODCALLTYPE ScarlettDevice::GetDescriptorIncrementX(ScarlettDevice* self, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    const D3D12_DESCRIPTOR_HEAP_TYPE desktopType = device_detail::TranslateScarlettDescriptorHeapType(type);
    const UINT typeIndex = static_cast<UINT>(desktopType);
    if (typeIndex < 4u && self && self->desktop) {
        if (device_detail::DeviceFastState* fast = device_detail::GetOrCreateDeviceFastState(self)) {
            const UINT cached = fast->descriptorIncrements[typeIndex].load(std::memory_order_relaxed);
            if (cached != 0u) {
                return cached;
            }
            const UINT queried = self->desktop->GetDescriptorHandleIncrementSize(desktopType);
            if (queried != 0u) {
                fast->descriptorIncrements[typeIndex].store(queried, std::memory_order_relaxed);
            }
            return queried;
        }
    }
    return self && self->desktop && typeIndex < D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES
        ? self->desktop->GetDescriptorHandleIncrementSize(desktopType) : 0u;
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::QueryInterface(void* device, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (IsEqualIID(iid, pc_compat::kScarlettNativeDeviceUnwrapIid)) {
        const auto self = static_cast<ScarlettDevice*>(device);
        if (!self || !self->desktop) {
            return E_FAIL;
        }
        *out = self->desktop.Get();
        self->desktop->AddRef();
        return S_OK;
    }
    if (!IsEqualIID(iid, __uuidof(IUnknown)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Object)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Device)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Device1)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Device2)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Device3)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Device4)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Device5)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Device6)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Device7)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Device8)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Device9)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Device10)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Device11))) {
        return E_NOINTERFACE;
    }
    AddRef(device);
    *out = device;
    return S_OK;
}

ULONG STDMETHODCALLTYPE ScarlettDevice::AddRef(void* device)
{
    const auto self = static_cast<ScarlettDevice*>(device);
    return self->refs.fetch_add(1u, std::memory_order_relaxed) + 1u;
}

ULONG STDMETHODCALLTYPE ScarlettDevice::Release(void* device)
{
    const auto self = static_cast<ScarlettDevice*>(device);
    const ULONG remaining = self->refs.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
    if (remaining == 0u) {
        DrainOrderedAsyncSubmitLaneForGlobalSync();
        UnregisterPrimaryDesktopDeviceForCrashForensics(self->desktop.Get());
        pc_compat::translated_shader_cache::LazyComputePsoRegistry::Global().ClearForDevice(self->desktop.Get());
        device_detail::DestroyDeviceFastState(self);
        if (self->vramBudget) {
            self->vramBudget->RegisterReclaimCallback(nullptr, nullptr);
        }
        if (self->srvBacking) {
            self->srvBacking->SetTextureEvictionCallback(nullptr, nullptr);
        }
        if (self->resourceRegistry) {
            self->resourceRegistry->SetVaMutationCallback(nullptr, nullptr);
        }
        if (self->descriptors) {
            self->descriptors->SetCbvRestageCallback(nullptr, nullptr);
            self->descriptors->SetDeferredUmaTexMaterializeCallback(nullptr, nullptr);
            self->descriptors->SetPendingRawMaterializeCallback(nullptr, nullptr);
            self->descriptors->SetBindlessBufferUmaFilterCallback(nullptr, nullptr);
        }
        if (self->activePassShared) {
            self->activePassShared->Clear();
        }
        if (self->computeRegistry) {
            self->computeRegistry->Clear();
        }
        if (self->rootSignatureCatalog) {
            self->rootSignatureCatalog->Clear();
        }
        ForgetUmaBufferPrologueDevice(self->desktop.Get());
        delete self;
    }
    return remaining;
}

namespace {

void SanitizeScarlettResourceDescBase(D3D12_RESOURCE_DESC& desktopDesc) noexcept
{
    desktopDesc.Format = TranslateScarlettFormatToDesktop(desktopDesc.Format, ScarlettFormatUse::Resource);
    constexpr UINT supportedFlags =
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE);
    const D3D12_RESOURCE_FLAGS translatedFlags =
        pc_compat::TranslateScarlettResourceFlagsToDesktop(desktopDesc.Flags, desktopDesc.Dimension);
    desktopDesc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(static_cast<UINT>(translatedFlags) & supportedFlags);
    // Desktop D3D12 forbids depth-stencil on TEXTURE3D and DENY_SHADER_RESOURCE without depth-stencil.
    if (desktopDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        desktopDesc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
            desktopDesc.Flags & ~(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                  D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE));
    }
    // Desktop D3D12 forbids render-target and UAV access on depth-stencil allocations.
    if (desktopDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) {
        desktopDesc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
            desktopDesc.Flags & ~(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
    } else {
        desktopDesc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
            desktopDesc.Flags & ~D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
    }
    if (desktopDesc.Layout > D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE) {
        desktopDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    }
}

D3D12_RESOURCE_ALLOCATION_INFO ComputeSingleScarlettAllocationInfo(
    ScarlettDevice* self,
    UINT visibleMask,
    const D3D12_RESOURCE_DESC& requestedDesc) noexcept
{
    // Streamed archive reads use this size before creating a desktop resource.
    D3D12_RESOURCE_ALLOCATION_INFO tiledAllocation{};
    const bool hasTiledAllocation = QueryScarlettTiledAllocation(requestedDesc, tiledAllocation);

    auto desktopDesc = requestedDesc;
    SanitizeScarlettResourceDescBase(desktopDesc);
    const auto originalFlags = desktopDesc.Flags;
    if (desktopDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
        (originalFlags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                          D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))) {
        UINT flags = static_cast<UINT>(desktopDesc.Flags);
        const auto querySupport = [&](DXGI_FORMAT fmt, D3D12_FEATURE_DATA_FORMAT_SUPPORT& outSupport) noexcept {
            return pc_compat::scarlett_format_policy_detail::QueryFormatSupport(
                *self->desktop.Get(), fmt, outSupport);
        };
        if (flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) {
            D3D12_FEATURE_DATA_FORMAT_SUPPORT dsSupport{};
            const DXGI_FORMAT dsFormat = ResolveMockQueryFormat(desktopDesc.Format, true, false);
            if (!querySupport(dsFormat, dsSupport) || !(dsSupport.Support1 & D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL)) {
                flags &= ~static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
            }
        }
        if (flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) {
            D3D12_FEATURE_DATA_FORMAT_SUPPORT rtSupport{};
            const DXGI_FORMAT rtFormat = ResolveMockQueryFormat(desktopDesc.Format, false, false);
            if (!querySupport(rtFormat, rtSupport) || !(rtSupport.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET)) {
                flags &= ~static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
            }
        }
        if (flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) {
            D3D12_FEATURE_DATA_FORMAT_SUPPORT uavSupport{};
            const DXGI_FORMAT uavFormat = ResolveMockQueryFormat(desktopDesc.Format, false, true);
            if (!querySupport(uavFormat, uavSupport) ||
                !(uavSupport.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) ||
                !(uavSupport.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)) {
                flags &= ~static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            }
        }
        desktopDesc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(flags);
    }
    D3D12_RESOURCE_ALLOCATION_INFO result =
        self->desktop->GetResourceAllocationInfo(visibleMask, 1, &desktopDesc);
    if (result.SizeInBytes == UINT64_MAX && desktopDesc.Alignment != 0) {
        desktopDesc.Alignment = 0;
        result = self->desktop->GetResourceAllocationInfo(visibleMask, 1, &desktopDesc);
    }
    if (result.SizeInBytes == UINT64_MAX && desktopDesc.SampleDesc.Count > 1u) {
        desktopDesc.SampleDesc = {1u, 0u};
        result = self->desktop->GetResourceAllocationInfo(visibleMask, 1, &desktopDesc);
    }
    if (result.SizeInBytes == UINT64_MAX && desktopDesc.Flags != D3D12_RESOURCE_FLAG_NONE) {
        desktopDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
        result = self->desktop->GetResourceAllocationInfo(visibleMask, 1, &desktopDesc);
    }
    if (hasTiledAllocation && result.SizeInBytes != UINT64_MAX) {
        if (requestedDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
            requestedDesc.Alignment == D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT) {
            // Streamed 4 KiB tiled 2D textures must match Scarlett RDNA2 exact page counts
            // (e.g. 128x128 BC1 mips=8 = 0x3000 vs desktop 0x4000) so RDS5 chunk reads never overrun.
            if (result.SizeInBytes != tiledAllocation.SizeInBytes ||
                result.Alignment != tiledAllocation.Alignment) {
                static std::atomic<UINT> s_tiledAllocTraceCount{0u};
                const UINT traceIndex = s_tiledAllocTraceCount.fetch_add(1u, std::memory_order_relaxed);
                if (traceIndex < 64u) {
                    pc_compat::Trace("[pc_compat] Scarlett tiled allocation #%u width=%llu height=%u depth=%u mips=%u "
                                     "format=%u layout=0x%X req_align=%llu desktop=(%llu,%llu) -> (%llu,%llu)",
                                     traceIndex + 1u,
                                     static_cast<unsigned long long>(requestedDesc.Width),
                                     requestedDesc.Height,
                                     static_cast<UINT>(requestedDesc.DepthOrArraySize),
                                     static_cast<UINT>(requestedDesc.MipLevels),
                                     static_cast<UINT>(requestedDesc.Format),
                                     static_cast<UINT>(requestedDesc.Layout),
                                     static_cast<unsigned long long>(requestedDesc.Alignment),
                                     static_cast<unsigned long long>(result.SizeInBytes),
                                     static_cast<unsigned long long>(result.Alignment),
                                     static_cast<unsigned long long>(tiledAllocation.SizeInBytes),
                                     static_cast<unsigned long long>(tiledAllocation.Alignment));
                }
                result.Alignment = tiledAllocation.Alignment;
                result.SizeInBytes = tiledAllocation.SizeInBytes;
            }
        } else {
            const UINT64 effectiveAlignment = (std::max)(result.Alignment, tiledAllocation.Alignment);
            const UINT64 minBytes = effectiveAlignment
                ? ((tiledAllocation.SizeInBytes + effectiveAlignment - 1ull) & ~(effectiveAlignment - 1ull))
                : tiledAllocation.SizeInBytes;
            if (result.SizeInBytes < minBytes || result.Alignment < effectiveAlignment) {
                static std::atomic<UINT> s_tiledAlloc3dTraceCount{0u};
                const UINT traceIndex = s_tiledAlloc3dTraceCount.fetch_add(1u, std::memory_order_relaxed);
                if (traceIndex < 64u || requestedDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
                    pc_compat::Trace("[pc_compat] Scarlett tiled allocation #%u width=%llu height=%u depth=%u mips=%u "
                                     "format=%u layout=0x%X req_align=%llu desktop=(%llu,%llu) -> (%llu,%llu)",
                                     traceIndex + 1u,
                                     static_cast<unsigned long long>(requestedDesc.Width),
                                     requestedDesc.Height,
                                     static_cast<UINT>(requestedDesc.DepthOrArraySize),
                                     static_cast<UINT>(requestedDesc.MipLevels),
                                     static_cast<UINT>(requestedDesc.Format),
                                     static_cast<UINT>(requestedDesc.Layout),
                                     static_cast<unsigned long long>(requestedDesc.Alignment),
                                     static_cast<unsigned long long>(result.SizeInBytes),
                                     static_cast<unsigned long long>(result.Alignment),
                                     static_cast<unsigned long long>((std::max)(result.SizeInBytes, minBytes)),
                                     static_cast<unsigned long long>(effectiveAlignment));
                }
                result.Alignment = effectiveAlignment;
                result.SizeInBytes = (std::max)(result.SizeInBytes, minBytes);
            }
        }
    }
    if (desktopDesc.Flags != originalFlags) {
        static std::atomic<uint64_t> s_allocFlagStripTrace{0};
        if (pc_compat::ShouldSampleHotTrace(s_allocFlagStripTrace)) {
            pc_compat::Trace("[pc_compat] Scarlett mock allocation flags adjusted fmt=%u orig=%08X -> %08X bytes=%llu",
                             static_cast<UINT>(desktopDesc.Format), static_cast<UINT>(originalFlags),
                             static_cast<UINT>(desktopDesc.Flags), static_cast<unsigned long long>(result.SizeInBytes));
        }
    }
    if (result.SizeInBytes == UINT64_MAX) {
        pc_compat::Trace("[pc_compat] Scarlett allocation query unsupported dimension=%u width=%llu height=%u format=%u layout=%u flags=%08X",
            static_cast<UINT>(requestedDesc.Dimension), static_cast<unsigned long long>(requestedDesc.Width),
            requestedDesc.Height, static_cast<UINT>(requestedDesc.Format), static_cast<UINT>(requestedDesc.Layout),
            static_cast<UINT>(requestedDesc.Flags));
    }
    return result;
}

} // namespace

namespace {

// Common packing and overflow handling for Device, Device4 and Device8.
// Preserve the result-first MSVC x64 structure-return convention.
template<class Desc>
D3D12_RESOURCE_ALLOCATION_INFO* GetScarlettAllocationInfo(
    D3D12_RESOURCE_ALLOCATION_INFO* out, void* device, UINT visibleMask,
    UINT count, const Desc* descs, D3D12_RESOURCE_ALLOCATION_INFO1* details)
{
    static_assert(sizeof(D3D12_RESOURCE_DESC) == 56u);
    static_assert(sizeof(D3D12_RESOURCE_DESC1) == 64u);
    if (!out) return nullptr;
    const auto self = static_cast<ScarlettDevice*>(device);
    const auto fail = [&]() {
        *out = {UINT64_MAX, 0ull};
        if (details) {
            for (UINT i = 0; i < count; ++i)
                details[i] = {UINT64_MAX, 0ull, UINT64_MAX};
        }
        return out;
    };
    if (!self || !self->desktop || (count && !descs)) return fail();
    if (!count) {
        *out = self->desktop->GetResourceAllocationInfo(visibleMask, 0u, nullptr);
        return out;
    }
    UINT64 totalSize = 0ull;
    UINT64 maxAlign = count == 1u ? 0ull : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    for (UINT i = 0; i < count; ++i) {
        D3D12_RESOURCE_DESC baseDesc{};
        if constexpr (std::is_same_v<Desc, D3D12_RESOURCE_DESC1>) {
            const auto& region = descs[i].SamplerFeedbackMipRegion;
            if (region.Width || region.Height || region.Depth) return fail();
            std::memcpy(&baseDesc, &descs[i], sizeof(baseDesc));
        } else {
            baseDesc = descs[i];
        }
        const auto one = ComputeSingleScarlettAllocationInfo(self, visibleMask, baseDesc);
        if (one.SizeInBytes == UINT64_MAX) return fail();
        const UINT64 align = one.Alignment ? one.Alignment : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        const UINT64 rem = totalSize % align;
        const UINT64 pad = rem ? align - rem : 0ull;
        if (totalSize > UINT64_MAX - pad || one.SizeInBytes > UINT64_MAX - (totalSize + pad))
            return fail();
        const UINT64 offset = totalSize + pad;
        if (details) details[i] = {offset, count == 1u ? one.Alignment : align, one.SizeInBytes};
        totalSize = offset + one.SizeInBytes;
        maxAlign = (std::max)(maxAlign, count == 1u ? one.Alignment : align);
    }
    *out = {totalSize, maxAlign};
    return out;
}

D3D12_RESOURCE_ALLOCATION_INFO* STDMETHODCALLTYPE ScarlettGetResourceAllocationInfo1(
    D3D12_RESOURCE_ALLOCATION_INFO* out, void* device, UINT visibleMask,
    UINT count, const D3D12_RESOURCE_DESC* descs, D3D12_RESOURCE_ALLOCATION_INFO1* details)
{
    return GetScarlettAllocationInfo(out, device, visibleMask, count, descs, details);
}

} // namespace

D3D12_RESOURCE_ALLOCATION_INFO* STDMETHODCALLTYPE ScarlettDevice::GetResourceAllocationInfo(
    D3D12_RESOURCE_ALLOCATION_INFO* out, void* device, UINT visibleMask,
    UINT count, const D3D12_RESOURCE_DESC* descs)
{
    return GetScarlettAllocationInfo(out, device, visibleMask, count, descs, nullptr);
}

D3D12_HEAP_PROPERTIES* STDMETHODCALLTYPE ScarlettDevice::GetCustomHeapProperties(
    D3D12_HEAP_PROPERTIES* out, void* device, UINT nodeMask, D3D12_HEAP_TYPE type)
{
    const auto self = static_cast<ScarlettDevice*>(device);
    *out = self->desktop->GetCustomHeapProperties(nodeMask, type);
    static std::atomic<uint64_t> s_customHeapTrace{0};
    if (pc_compat::ShouldSampleHotTrace(s_customHeapTrace)) {
        pc_compat::Trace("[pc_compat] Scarlett GetCustomHeapProperties mask=%u type=%u -> page=%u pool=%u",
                         nodeMask, static_cast<UINT>(type), static_cast<UINT>(out->CPUPageProperty),
                         static_cast<UINT>(out->MemoryPoolPreference));
    }
    return out;
}

D3D12_RESOURCE_ALLOCATION_INFO* STDMETHODCALLTYPE ScarlettDevice::GetResourceAllocationInfoX(
    D3D12_RESOURCE_ALLOCATION_INFO* out, void* device, UINT visibleMask,
    UINT count, const D3D12_RESOURCE_DESC1* descs, D3D12_RESOURCE_ALLOCATION_INFO1* details)
{
    return GetScarlettAllocationInfo(out, device, visibleMask, count, descs, details);
}

LUID STDMETHODCALLTYPE ScarlettDevice::GetAdapterLuid(ScarlettDevice* self) noexcept
{
    static_assert(sizeof(LUID) == 8u);
    if (!self || !self->desktop) {
        return LUID{0u, 0};
    }
    return self->desktop->GetAdapterLuid();
}

// Depth/colour twin publication can require a graphics draw between two
// dispatches. Give title compute queues a direct backing so that the
// publication is inserted at the exact producer/consumer boundary.
static constexpr D3D12_COMMAND_LIST_TYPE NativeTitleCommandType(D3D12_COMMAND_LIST_TYPE type) noexcept
{
    return type == D3D12_COMMAND_LIST_TYPE_COMPUTE ? D3D12_COMMAND_LIST_TYPE_DIRECT : type;
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateCommandQueue(
    ScarlettDevice* self, const D3D12_COMMAND_QUEUE_DESC* desc, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!self || !self->desktop) return E_POINTER;
    if (!desc) {
        return E_INVALIDARG;
    }
    D3D12_COMMAND_QUEUE_DESC nativeDesc = *desc;
    const auto titleType = device_detail::TranslateScarlettCommandListType(desc->Type);
    nativeDesc.Type = NativeTitleCommandType(titleType);
    nativeDesc.Flags = device_detail::SanitizeScarlettCommandQueueFlags(desc->Flags);
    const HRESULT priorityHr = pc_compat::MapScarlettQueuePriority(
        static_cast<UINT>(desc->Flags), desc->Priority, nativeDesc.Priority);
    if (FAILED(priorityHr)) return priorityHr;
    if (static_cast<UINT>(desc->Flags) & pc_compat::kScarlettCommandQueueFlagPriorityMask) {
        pc_compat::Trace("[pc_compat] Xbox queue priority code=0x%X mapped to WDDM priority=%d (coarse classes)",
            (static_cast<UINT>(desc->Flags) & pc_compat::kScarlettCommandQueueFlagPriorityMask) >> 24u,
            nativeDesc.Priority);
    }
    RegisterPrimaryDesktopDeviceForCrashForensics(self->desktop.Get());
    ComPtr<ID3D12CommandQueue> native;
    const HRESULT hr = device_detail::CreateWithOomRetry(
        self, "CreateCommandQueue", _ReturnAddress(),
        [&]() {
            native.Reset();
            return self->desktop->CreateCommandQueue(&nativeDesc, IID_PPV_ARGS(native.GetAddressOf()));
        });
    if (FAILED(hr)) {
        return hr;
    }
    if (native) {
        const wchar_t* typeTag = (nativeDesc.Type == D3D12_COMMAND_LIST_TYPE_DIRECT) ? L"Direct" :
                                 (nativeDesc.Type == D3D12_COMMAND_LIST_TYPE_COMPUTE) ? L"Compute" :
                                 (nativeDesc.Type == D3D12_COMMAND_LIST_TYPE_COPY) ? L"Copy" : L"Other";
        wchar_t qName[96]{};
        std::swprintf(qName, std::size(qName), L"ScarlettQueue_%ls_%p", typeTag, static_cast<void*>(native.Get()));
        static_cast<void>(native->SetName(qName));
    }
    auto* queue = new (std::nothrow) ScarlettCommandQueue{
        GetScarlettCommandQueueVTable(), 0u, 1u, desc->Type, std::move(native), self->activePassShared};
    if (!queue) {
        return E_OUTOFMEMORY;
    }
    queue->frameTiming = self->frameTiming;
    queue->gdkxQueueFlags = desc->Flags;
    queue->vramBudget = self->vramBudget;
    queue->srvBacking = self->srvBacking;
    queue->descriptors = self->descriptors;
    const HRESULT query = ScarlettCommandQueue::QueryInterface(queue, iid, out);
    ScarlettCommandQueue::Release(queue);
    return query;
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateCommandQueueX(
    void* device, const ScarlettCommandQueueDesc* desc, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!desc) {
        return E_INVALIDARG;
    }

    // Xbox selects a physical engine and queue. On Windows each request
    // creates its own queue and WDDM schedules it on the adapter.
    D3D12_COMMAND_QUEUE_DESC native{};
    native.Type = desc->type;
    native.Flags = desc->flags;
    native.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    const auto self = static_cast<ScarlettDevice*>(device);
    const HRESULT hr = CreateCommandQueue(self, &native, iid, out);
    pc_compat::Trace("[pc_compat] Scarlett CreateCommandQueueX type=%u flags=0x%X pipe=%u queue=%u -> 0x%08lX",
                     static_cast<UINT>(desc->type), static_cast<UINT>(desc->flags),
                     desc->engineOrPipeIndex, desc->queueIndex, static_cast<DWORD>(hr));
    return hr;
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateDescriptorHeap(
    ScarlettDevice* self, const D3D12_DESCRIPTOR_HEAP_DESC* desc, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!desc) {
        return E_INVALIDARG;
    }
    D3D12_DESCRIPTOR_HEAP_DESC nativeDesc = *desc;
    nativeDesc.Type = device_detail::TranslateScarlettDescriptorHeapType(desc->Type);
    D3D12_DESCRIPTOR_HEAP_DESC bridgeDesc = *desc;
    bridgeDesc.Type = nativeDesc.Type;
    SIZE_T mockCpuStart = 0;
    const UINT cachedIncrement = GetDescriptorIncrementX(self, nativeDesc.Type);
    if ((nativeDesc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) &&
        (nativeDesc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
         nativeDesc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) &&
        nativeDesc.NumDescriptors > 0u &&
        cachedIncrement > 0u) {
        if (nativeDesc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
            nativeDesc.NumDescriptors > D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_2) {
            nativeDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        } else if (nativeDesc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER &&
                   nativeDesc.NumDescriptors > D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE) {
            nativeDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        }
        // Xbox placed shader-visible descriptor heaps can pass {address, byteSize} after desc.
        const UINT64 expectedBytes64 =
            static_cast<UINT64>(desc->NumDescriptors) * static_cast<UINT64>(cachedIncrement);
        SIZE_T range[2]{};
        SIZE_T bytesRead = 0u;
        MEMORY_BASIC_INFORMATION backing{};
        if (expectedBytes64 > 0ull &&
            expectedBytes64 <= static_cast<UINT64>((std::numeric_limits<SIZE_T>::max)()) &&
            ReadProcessMemory(GetCurrentProcess(), desc + 1, range, sizeof(range), &bytesRead) &&
            bytesRead == sizeof(range) &&
            range[0] >= 0x10000u &&
            (range[0] & 0x3Fu) == 0u &&
            range[1] == static_cast<SIZE_T>(expectedBytes64) &&
            range[0] <= (std::numeric_limits<SIZE_T>::max)() - range[1]) {
            // Placed physical descriptor heaps can span multiple contiguous VirtualQuery segments
            // (e.g. 10 MiB + 1 MiB + 27 MiB). Walk adjacent committed RW segments up to range[1].
            SIZE_T cursor = range[0];
            const SIZE_T endAddr = range[0] + range[1];
            bool allCommittedRw = true;
            while (cursor < endAddr) {
                if (VirtualQuery(reinterpret_cast<const void*>(cursor), &backing, sizeof(backing)) != sizeof(backing) ||
                    backing.State != MEM_COMMIT ||
                    (backing.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) == 0u ||
                    (backing.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u ||
                    backing.RegionSize == 0u) {
                    allCommittedRw = false;
                    break;
                }
                const SIZE_T baseAddr = reinterpret_cast<SIZE_T>(backing.BaseAddress);
                if (baseAddr > cursor || backing.RegionSize <= (cursor - baseAddr)) {
                    allCommittedRw = false;
                    break;
                }
                const SIZE_T nextCursor = baseAddr + backing.RegionSize;
                if (nextCursor <= cursor) {
                    allCommittedRw = false;
                    break;
                }
                cursor = nextCursor;
            }
            if (allCommittedRw) {
                mockCpuStart = range[0];
            }
        }
    }

    if (self->descriptors) {
        auto& translatedPack = pc_compat::translated_shader_cache::PackCache::DefaultInstance();
        if (translatedPack.IsLoaded()) {
            self->descriptors->SetTranslatedHeapLayout(
                translatedPack.Header().viewHeapLimit,
                translatedPack.Header().rawViewsBase);
        }
        pc_compat::ScarlettDescriptorBridge::HeapOptions options{};
        std::shared_ptr<device_detail::DeviceFastState> fastOwner =
            device_detail::GetOrCreateDeviceFastStateShared(self);
        device_detail::DeviceFastState* fast = fastOwner.get();
        if (fast && self->desktop) {
            fast->EnsureDetilePsoWarmupStarted(self->desktop.Get());
        }
        std::shared_ptr<void> syntheticMirrorGuard;
        const auto applyVisiblePrefixOptions = [&]() noexcept {
            if (bridgeDesc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
                bridgeDesc.NumDescriptors > D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_2) {
                options.visiblePrefixOnFailure = D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_2;
            } else if (bridgeDesc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER &&
                       bridgeDesc.NumDescriptors > D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE) {
                options.visiblePrefixOnFailure = D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE;
            }
            if (bridgeDesc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
                const UINT rawBase = self->descriptors->TranslatedRawViewsBase();
                if (rawBase != 0u) {
                    const UINT cfgLimit = self->descriptors->TranslatedViewHeapLimit();
                    const UINT effLimit = (cfgLimit != 0u && cfgLimit < rawBase) ? cfgLimit : (rawBase - 1u);
                    const UINT64 reqVisible = UINT64{rawBase} + UINT64{effLimit} + 1ull;
                    if (reqVisible <= UINT64{UINT_MAX} &&
                        static_cast<UINT>(reqVisible) > options.visiblePrefixOnFailure) {
                        options.visiblePrefixOnFailure = static_cast<UINT>(reqVisible);
                    }
                }
            }
        };
        if (mockCpuStart) {
            options.xboxCpu = options.xboxGpu = {mockCpuStart, cachedIncrement};
            options.mirrorXboxCpu = true;
            applyVisiblePrefixOptions();
        } else if (fast &&
                   (bridgeDesc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
                    bridgeDesc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) &&
                   (bridgeDesc.Flags == D3D12_DESCRIPTOR_HEAP_FLAG_NONE ||
                    bridgeDesc.Flags == D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) &&
                   cachedIncrement >= pc_compat::synthetic_descriptor::kMinSyntheticBytes &&
                   cachedIncrement <= pc_compat::kMaxTrackedDescriptorBytes &&
                   bridgeDesc.NumDescriptors > 0u) {
            const UINT64 mirrorBytes64 = UINT64{desc->NumDescriptors} * UINT64{cachedIncrement};
            if (mirrorBytes64 <= device_detail::DeviceFastState::kMaxSingleCpuMirrorBytes) {
                const size_t syntheticCpuMirrorBytes = static_cast<size_t>(mirrorBytes64);
                void* syntheticCpuMirror = fast->AllocateCpuStagingMirror(syntheticCpuMirrorBytes);
                if (syntheticCpuMirror) {
                    std::weak_ptr<device_detail::DeviceFastState> weakFast = fastOwner;
                    try {
                        syntheticMirrorGuard = std::shared_ptr<void>(
                            syntheticCpuMirror,
                            [weakFast, syntheticCpuMirrorBytes](void* ptr) noexcept {
                                if (auto owner = weakFast.lock()) {
                                    owner->ReleaseCpuStagingMirror(ptr, syntheticCpuMirrorBytes);
                                }
                            });
                        options.xboxCpu = {reinterpret_cast<SIZE_T>(syntheticCpuMirror), cachedIncrement};
                        if (bridgeDesc.Flags == D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) {
                            // Mirror standard shader-visible heaps into a CPU-readable token alias
                            // matching Xbox unified descriptor heap handles so lazy view
                            // materialization, UMA coherency, and texture transitions stay active.
                            options.xboxGpu = options.xboxCpu;
                            applyVisiblePrefixOptions();
                        }
                        options.mirrorXboxCpu = true;
                    } catch (...) {
                        fast->ReleaseCpuStagingMirror(syntheticCpuMirror, syntheticCpuMirrorBytes);
                    }
                }
            }
        }
        std::unique_ptr<pc_compat::ScarlettDescriptorBridge::Heap> translated;
        HRESULT hr = device_detail::CreateWithOomRetry(
            self, "CreateDescriptorHeap(bridge)", _ReturnAddress(),
            [&]() {
                translated.reset();
                return self->descriptors->CreateHeap(bridgeDesc, options, translated);
            });
        if (hr == E_INVALIDARG && syntheticMirrorGuard) {
            // Fallback cleanly if the synthetic alias collides with a native heap range.
            syntheticMirrorGuard.reset();
            options.xboxCpu = {};
            options.xboxGpu = {};
            options.mirrorXboxCpu = false;
            hr = device_detail::CreateWithOomRetry(
                self, "CreateDescriptorHeap(bridge_nomirror)", _ReturnAddress(),
                [&]() {
                    translated.reset();
                    return self->descriptors->CreateHeap(bridgeDesc, options, translated);
                });
        }
        pc_compat::Trace("[pc_compat] Scarlett descriptor bridge type=%u logical=%u visible=%u -> 0x%08lX",
                         static_cast<UINT>(desc->Type), desc->NumDescriptors,
                         translated ? translated->VisibleCount() : 0, static_cast<DWORD>(hr));
        if (translated && (bridgeDesc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV ||
                           bridgeDesc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV)) {
            pc_compat::Trace("[pc_compat] Scarlett attachment heap type=%u base=0x%llX stride=%u count=%u",
                static_cast<UINT>(desc->Type), translated->CpuStart(),
                cachedIncrement, desc->NumDescriptors);
        }
        if (FAILED(hr)) {
            return hr;
        }
        auto* view = new (std::nothrow) ScarlettDescriptorHeap{
            GetScarlettDescriptorHeapVTable(), {}, 0, 1,
            std::move(syntheticMirrorGuard), self->descriptors, std::move(translated)};
        if (!view) {
            return E_OUTOFMEMORY;
        }
        const HRESULT result = ScarlettDescriptorHeap::QueryInterface(view, iid, out);
        ScarlettDescriptorHeap::Release(view);
        return result;
    }

    ComPtr<ID3D12DescriptorHeap> native;
    const HRESULT hr = device_detail::CreateWithOomRetry(
        self, "CreateDescriptorHeap(desktop)", _ReturnAddress(),
        [&]() {
            native.Reset();
            return self->desktop->CreateDescriptorHeap(&nativeDesc, IID_PPV_ARGS(native.GetAddressOf()));
        });
    pc_compat::Trace("[pc_compat] Scarlett CreateDescriptorHeap type=%u count=%u flags=%u desktopFlags=%u -> 0x%08lX",
                     static_cast<UINT>(desc->Type), desc->NumDescriptors, static_cast<UINT>(desc->Flags),
                     static_cast<UINT>(nativeDesc.Flags), static_cast<DWORD>(hr));
    if (FAILED(hr)) {
        return hr;
    }
    auto* view = new (std::nothrow) ScarlettDescriptorHeap{
        GetScarlettDescriptorHeapVTable(), std::move(native), mockCpuStart, 1, {}, {}, {}};
    if (!view) {
        return E_OUTOFMEMORY;
    }
    const HRESULT result = ScarlettDescriptorHeap::QueryInterface(view, iid, out);
    ScarlettDescriptorHeap::Release(view);
    return result;
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateCommandAllocator(
    ScarlettDevice* self, D3D12_COMMAND_LIST_TYPE type, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    const D3D12_COMMAND_LIST_TYPE desktopType = NativeTitleCommandType(device_detail::TranslateScarlettCommandListType(type));
    ComPtr<ID3D12CommandAllocator> native;
    const HRESULT hr = device_detail::CreateWithOomRetry(
        self, "CreateCommandAllocator", _ReturnAddress(),
        [&]() {
            native.Reset();
            return self->desktop->CreateCommandAllocator(desktopType, IID_PPV_ARGS(native.GetAddressOf()));
        });
    return FAILED(hr) ? hr : pc_compat::ScarlettCommandAllocator::Wrap(native.Get(), desktopType, iid, out);
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateCommandList(
    ScarlettDevice* self, UINT nodeMask, D3D12_COMMAND_LIST_TYPE type, ID3D12CommandAllocator* allocator,
    ID3D12PipelineState* initialState, REFIID iid, void** out)
{
    // The GDKX standard inline also dispatches to CreateCommandListX with a zero-flags descriptor.
    const ScarlettCommandListDesc desc{type, 0u, nodeMask, 0u};
    return CreateCommandListX(self, &desc, allocator, initialState, iid, out);
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateCommandListX(
    void* device, const ScarlettCommandListDesc* desc, ID3D12CommandAllocator* allocator,
    ID3D12PipelineState* initialState, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!desc || !allocator) {
        return E_INVALIDARG;
    }

    void* const callerAddr = _ReturnAddress();
    const auto self = static_cast<ScarlettDevice*>(device);
    const D3D12_COMMAND_LIST_TYPE desktopType = device_detail::TranslateScarlettCommandListType(desc->type);
    const bool privateIid = IsEqualIID(iid, kScarlettGraphicsCommandListIid);
    ComPtr<ID3D12GraphicsCommandList> native;
    // Standard lists need the Xbox ABI even when no console recording flags were requested.
    // In particular, Reset receives a Scarlett allocator from the application.
    const bool startupType = desktopType == D3D12_COMMAND_LIST_TYPE_DIRECT ||
                             desktopType == D3D12_COMMAND_LIST_TYPE_COMPUTE;
    const bool standardView = desc->flags == 0u &&
        (startupType || desktopType == D3D12_COMMAND_LIST_TYPE_COPY || desktopType == D3D12_COMMAND_LIST_TYPE_BUNDLE);
    const bool mockPoolFlags =
        IsEqualIID(iid, __uuidof(ID3D12GraphicsCommandList)) && desc->flags == 6;
    const bool standardBinding = standardView && startupType;
    const bool poolView = mockPoolFlags || standardBinding;
    const bool graphicsBinding = self->pipelineRegistry && poolView && desktopType == D3D12_COMMAND_LIST_TYPE_DIRECT;
    const bool computeBinding = self->computeRegistry && poolView &&
        (desktopType == D3D12_COMMAND_LIST_TYPE_COMPUTE || graphicsBinding);
    const bool needsScarlettView = standardView || privateIid || poolView;
    const bool deferInitialStateBinding = (graphicsBinding || computeBinding) && initialState != nullptr;
    const bool startupFlags = startupType && ((privateIid && desc->flags == 2) || mockPoolFlags);
    if (desc->resourceBarrierBatchSize != 0 || (desc->flags != 0 && !startupFlags)) {
        return E_NOTIMPL;
    }
    if (standardView && !IsScarlettStandardCommandListIid(iid)) {
        return E_NOINTERFACE;
    }
    if (mockPoolFlags && graphicsBinding && initialState) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    pc_compat::ScarlettCommandAllocator::CloseDeferredOpenLists(allocator);
    ID3D12CommandAllocator* const nativeAllocator = pc_compat::ScarlettCommandAllocator::Unwrap(allocator);
    ID3D12Pageable* graphicsNative = nullptr;
    ID3D12PipelineState* const nativeInitialState = deferInitialStateBinding
        ? nullptr
        : (pipeline_binding::GraphicsPipelineView::TryUnwrapPageable(initialState, graphicsNative)
               ? static_cast<ID3D12PipelineState*>(graphicsNative)
               : UnwrapComputePipelineProxy(initialState));
    if (!deferInitialStateBinding && initialState && !nativeInitialState) {
        return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
    }
    const char* const listMethodTag = (desktopType == D3D12_COMMAND_LIST_TYPE_COPY)
        ? "CreateCommandListX(copy)"
        : "CreateCommandListX";
    const HRESULT hr = device_detail::CreateWithOomRetry(
        self, listMethodTag, callerAddr,
        [&]() {
            if (needsScarlettView) {
                native.Reset();
            } else {
                *out = nullptr;
            }
            return self->desktop->CreateCommandList(
                desc->nodeMask, NativeTitleCommandType(desktopType), nativeAllocator, nativeInitialState,
                needsScarlettView ? __uuidof(ID3D12GraphicsCommandList) : iid,
                needsScarlettView ? reinterpret_cast<void**>(native.GetAddressOf()) : out);
        });
    pc_compat::Trace("[pc_compat] Scarlett CreateCommandListX type=%u flags=0x%X nodeMask=%u -> 0x%08lX",
                     static_cast<UINT>(desc->type), desc->flags, desc->nodeMask, static_cast<DWORD>(hr));
    if (FAILED(hr) || !needsScarlettView) {
        return hr;
    }

    auto* view = new (std::nothrow) ScarlettCommandList(std::move(native), allocator, poolView, self->descriptors);
    if (!view) {
        device_detail::MaybeLogDeviceFatalFailure(self, "CreateCommandListX(wrap)", E_OUTOFMEMORY, callerAddr, false);
        return E_OUTOFMEMORY;
    }
    view->nativeNodeMask = desc->nodeMask;
    view->titleListType = desktopType;
    view->standardView = standardView;
    if (initialState != nullptr) {
        view->lastPipelineWasCompute =
            (desktopType == D3D12_COMMAND_LIST_TYPE_COMPUTE) || (graphicsNative == nullptr);
    }
    view->resourceRegistry = self->resourceRegistry;
    view->umaUploader = self->umaUploader;
    view->srvBacking = self->srvBacking;
    if (self->indirectClampPass) {
        view->indirectClampPass = self->indirectClampPass;
    } else if (poolView && self->desktop) {
        if (device_detail::DeviceFastState* fastState = device_detail::GetOrCreateDeviceFastState(self)) {
            view->indirectClampPass = fastState->EnsureIndirectClampPass(self->desktop.Get());
        }
    }
    if (graphicsBinding || computeBinding) {
        view->computeRegistry = self->computeRegistry;
        view->rootSignatureCatalog = self->rootSignatureCatalog;
    }
    if ((graphicsBinding || computeBinding || desktopType == D3D12_COMMAND_LIST_TYPE_COMPUTE) &&
        (pc_compat::translated_shader_cache::SlotMemoryOptInEnabledByEnv() ||
         IsTranslatedBvhRaytracingEnabled())) {
        if (device_detail::DeviceFastState* fastState = device_detail::GetOrCreateDeviceFastState(self)) {
            view->translatedPageDirectory = fastState->EnsureTranslatedPageDirectory(self);
            view->bvhRaytracingActive =
                IsTranslatedBvhRaytracingEnabled() && (view->translatedPageDirectory != nullptr);
        }
    }
    if (view->desktop) {
        const wchar_t* typeTag = (desktopType == D3D12_COMMAND_LIST_TYPE_DIRECT) ? L"Direct" :
                                 (desktopType == D3D12_COMMAND_LIST_TYPE_COMPUTE) ? L"Compute" :
                                 (desktopType == D3D12_COMMAND_LIST_TYPE_COPY) ? L"Copy" : L"Other";
        wchar_t lName[96]{};
        std::swprintf(lName, std::size(lName), L"ScarlettList_%ls_%p", typeTag, static_cast<void*>(view));
        static_cast<void>(view->desktop->SetName(lName));
    }
    if (graphicsBinding || computeBinding || desktopType == D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        view->activePassShared = self->activePassShared;
    }
    if (graphicsBinding) {
        view->pipelineRegistry = self->pipelineRegistry;
    }
    view->cachedFeatures = self->cachedFeatures;
    constexpr size_t capacityDwords = 256 * 1024;
    const auto* vtable = GetScarlettCommandListVTable(graphicsBinding, computeBinding, standardView);
    if (!view->stream.Initialize(vtable, capacityDwords)) {
        delete view;
        device_detail::MaybeLogDeviceFatalFailure(self, "CreateCommandListX(stream)", E_OUTOFMEMORY, callerAddr, false);
        return E_OUTOFMEMORY;
    }
    if (deferInitialStateBinding) {
        ApplyInitialPipelineState(view, desktopType, initialState);
        if (FAILED(view->recordingStatus)) {
            const HRESULT bindHr = view->recordingStatus;
            delete view;
            return bindHr;
        }
    }
    view->TraceIdentity("create");
    *out = view;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::SetFrameIntervalX(ScarlettDevice* self, IDXGIOutput* output,
                                                            UINT intervalUs, UINT period, UINT flags)
{
    const HRESULT hr = self->frameTiming->SetFrameIntervalX(output, intervalUs, period, flags);
    pc_compat::Trace("[pc_compat] Scarlett SetFrameIntervalX intervalUs=%u period=%u flags=%u -> 0x%08lX",
                     intervalUs, period, flags, static_cast<DWORD>(hr));
    return hr;
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::ScheduleFrameEventX(ScarlettDevice* self, UINT event, UINT offsetUs,
                                                              const void* parameters, UINT flags)
{
    const HRESULT hr = self->frameTiming->ScheduleFrameEventX(event, offsetUs, parameters, flags);
    pc_compat::Trace("[pc_compat] Scarlett ScheduleFrameEventX event=%u offsetUs=%u flags=%u -> 0x%08lX",
                     event, offsetUs, flags, static_cast<DWORD>(hr));
    return hr;
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateCommandSignature(
    ScarlettDevice* self, const D3D12_COMMAND_SIGNATURE_DESC* desc, ID3D12RootSignature* root,
    REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!desc || (desc->NumArgumentDescs && !desc->pArgumentDescs)) {
        return E_INVALIDARG;
    }
    D3D12_COMMAND_SIGNATURE_DESC native = *desc;
    std::vector<D3D12_INDIRECT_ARGUMENT_DESC> translatedArgs;
    D3D12_INDIRECT_ARGUMENT_DESC inlineArgs[8]{};
    bool hasXboxExtendedArg = false;
    bool hasXboxExtendedDispatch = false;
    bool hasXboxExtendedDispatchMesh = false;
    UINT64 xboxRecordBytes = 0u;
    bool hasLeadingOrInteriorPadding = false;
    bool sawPadding = false;
    UINT nonPaddingCount = 0u;
    bool hasRootArgChanges = false;
    if (desc->NumArgumentDescs > 0u && desc->pArgumentDescs) {
        for (UINT i = 0u; i < desc->NumArgumentDescs; ++i) {
            const auto& arg = desc->pArgumentDescs[i];
            const UINT argType = static_cast<UINT>(arg.Type);
            const UINT bytes = IndirectArgumentByteSize(arg);
            xboxRecordBytes += bytes;
            if (argType == 0x64u) {
                if ((bytes & 3u) != 0u) {
                    return E_INVALIDARG;
                }
                sawPadding = sawPadding || bytes != 0u;
            } else if (sawPadding) {
                hasLeadingOrInteriorPadding = true;
            }
            if (argType == 0x68u || argType == 0x69u) {
                hasXboxExtendedArg = true;
                hasXboxExtendedDispatch = true;
                ++nonPaddingCount;
            } else if (argType == 0x6Bu) {
                hasXboxExtendedArg = true;
                hasXboxExtendedDispatchMesh = true;
                ++nonPaddingCount;
            } else if (argType == 0x64u) {
                hasXboxExtendedArg = true;
            } else {
                ++nonPaddingCount;
                if (argType == static_cast<UINT>(D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT) ||
                    argType == static_cast<UINT>(D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW) ||
                    argType == static_cast<UINT>(D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW) ||
                    argType == static_cast<UINT>(D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW) ||
                    argType == static_cast<UINT>(D3D12_INDIRECT_ARGUMENT_TYPE_INCREMENTING_CONSTANT)) {
                    hasRootArgChanges = true;
                }
            }
        }
    }
    const UINT type = desc->NumArgumentDescs > 0u && desc->pArgumentDescs
        ? static_cast<UINT>(desc->pArgumentDescs[desc->NumArgumentDescs - 1u].Type)
        : UINT_MAX;
    // Translate Xbox extended indirect arguments (GDKX 261000 gen9/d3d12_xs.h:17220-17231):
    //   0x64 (PADDING)         -> omit from Desktop arg list while keeping ByteStride
    //   0x68 (DISPATCHX)       -> D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH
    //   0x69 (DISPATCH_L2/SGL) -> D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH
    //   0x6B (DISPATCH_MESH_X) -> D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH
    const bool dispatchStrideOk = !hasXboxExtendedDispatch ||
                                  native.ByteStride >= sizeof(D3D12_DISPATCH_ARGUMENTS);
    const bool meshStrideOk = !hasXboxExtendedDispatchMesh ||
                              native.ByteStride >= pc_compat::ScarlettIndirectClampPass::kXboxMeshXArgumentBytes;
    if (hasXboxExtendedArg) {
        if (nonPaddingCount == 0u || (native.ByteStride & 3u) != 0u ||
            xboxRecordBytes > native.ByteStride || !dispatchStrideOk || !meshStrideOk) {
            return E_INVALIDARG;
        }
        // Only the single-operation clamp path repacks leading Xbox padding.
        // A native multi-argument signature cannot express interior padding.
        if (hasLeadingOrInteriorPadding && nonPaddingCount != 1u) {
            return E_NOTIMPL;
        }
    }
    if (hasXboxExtendedArg) {
        D3D12_INDIRECT_ARGUMENT_DESC* dstArgs = nullptr;
        if (nonPaddingCount <= ARRAYSIZE(inlineArgs)) {
            dstArgs = inlineArgs;
        } else {
            try {
                translatedArgs.resize(nonPaddingCount);
                dstArgs = translatedArgs.data();
            } catch (...) {
                return E_OUTOFMEMORY;
            }
        }
        UINT outIdx = 0u;
        for (UINT i = 0u; i < desc->NumArgumentDescs; ++i) {
            const UINT argType = static_cast<UINT>(desc->pArgumentDescs[i].Type);
            if (argType == 0x64u) {
                continue;
            }
            if (argType == 0x68u || argType == 0x69u) {
                dstArgs[outIdx] = {};
                dstArgs[outIdx].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
            } else if (argType == 0x6Bu) {
                dstArgs[outIdx] = {};
                dstArgs[outIdx].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
            } else {
                dstArgs[outIdx] = desc->pArgumentDescs[i];
            }
            ++outIdx;
        }
        native.NumArgumentDescs = outIdx;
        native.pArgumentDescs = dstArgs;
    }
    ID3D12RootSignature* effectiveRoot =
        (!hasRootArgChanges) ? nullptr : root;
    HRESULT hr = device_detail::CreateWithOomRetry(
        self, "CreateCommandSignature", _ReturnAddress(),
        [&]() {
            *out = nullptr;
            return self->desktop->CreateCommandSignature(&native, effectiveRoot, iid, out);
        });
    if (SUCCEEDED(hr) && *out) {
        RegisterCommandSignatureMeta(*out, *desc);
        ComPtr<ID3D12CommandSignature> signature;
        CommandSignatureMeta meta{};
        if (FAILED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(signature.GetAddressOf()))) ||
            !LookupCommandSignatureMeta(
                static_cast<UINT64>(reinterpret_cast<UINT_PTR>(signature.Get())), meta)) {
            static_cast<IUnknown*>(*out)->Release();
            *out = nullptr;
            hr = E_FAIL;
        }
    }
    static std::atomic<uint64_t> s_cmdSigTrace{0};
    if (pc_compat::ShouldSampleHotTrace(s_cmdSigTrace, FAILED(hr))) {
        pc_compat::Trace("[pc_compat] Scarlett command signature type=0x%X stride=%u -> 0x%08lX",
                         type, desc->ByteStride, static_cast<DWORD>(hr));
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::WaitFrameEventX(ScarlettDevice* self, UINT event, UINT timeoutMs,
                                                          const void* parameters, UINT flags, UINT64* token)
{
    const HRESULT hr = self->frameTiming->WaitFrameEventX(event, timeoutMs, parameters, flags, token);
    static std::atomic<uint64_t> s_waitFrameTrace{0};
    if (pc_compat::ShouldSampleHotTrace(s_waitFrameTrace, FAILED(hr))) {
        pc_compat::Trace("[pc_compat] Scarlett WaitFrameEventX event=%u timeout=%u flags=%u -> 0x%08lX",
                         event, timeoutMs, flags, static_cast<DWORD>(hr));
    }
    return hr;
}

// GDKX GetFrameStatisticsX at slot 0x288.
HRESULT STDMETHODCALLTYPE ScarlettDevice::GetFrameStatisticsX(
    ScarlettDevice* self, UINT64 frameToken, UINT typeSet,
    UINT* count, pc_compat::ScarlettFrameStatistics* out)
{
    if (!count) return E_POINTER;
    if (!self || !self->frameTiming) {
        *count = 0;
        return E_POINTER;
    }
    const UINT capacity = *count;
    const HRESULT hr = self->frameTiming->GetFrameStatisticsX(frameToken, typeSet, count, out);
    static std::atomic<uint64_t> calls{0};
    if (pc_compat::ShouldSampleHotTrace(calls, FAILED(hr))) {
        pc_compat::Trace("[pc_compat] GetFrameStatisticsX token=%llu types=0x%X capacity=%u written=%u -> 0x%08lX",
                         frameToken, typeSet, capacity, *count, static_cast<DWORD>(hr));
    }
    return hr;
}

namespace {

inline void PrepareDesktopResourceDescAndClear(
    ID3D12Device& desktop,
    const D3D12_RESOURCE_DESC* pDesc,
    const D3D12_CLEAR_VALUE* pOptimizedClearValue,
    D3D12_RESOURCE_DESC& outDescStorage,
    const D3D12_RESOURCE_DESC*& outEffectiveDesc,
    D3D12_CLEAR_VALUE& outClearStorage,
    const D3D12_CLEAR_VALUE*& outEffectiveClear,
    bool& outSynthesizedClear,
    bool allowImplicitColorUav = false,
    bool* outAddedImplicitUav = nullptr) noexcept
{
    outEffectiveDesc = pDesc;
    outEffectiveClear = pOptimizedClearValue;
    outSynthesizedClear = false;
    if (outAddedImplicitUav) {
        *outAddedImplicitUav = false;
    }
    if (!pDesc) {
        return;
    }
    constexpr UINT kValidDesktopFlagsMask =
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_VIDEO_DECODE_REFERENCE_ONLY);
    const DXGI_FORMAT translatedResFmt =
        pc_compat::TranslateScarlettFormatToDesktop(pDesc->Format, pc_compat::ScarlettFormatUse::Resource);
    const bool hasScarlettFormat = (translatedResFmt != pDesc->Format);
    const bool hasScarlettLayout = pDesc->Layout > D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE;
    const bool hasExtraFlags = (static_cast<UINT>(pDesc->Flags) & ~kValidDesktopFlagsMask) != 0u;
    const bool hasInvalid3dDs =
        pDesc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D &&
        (pDesc->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    const bool hasInvalidDenySrv =
        (pDesc->Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0 &&
        (pDesc->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) == 0;
    auto isShaderReadableDepthFamily = [](DXGI_FORMAT fmt) noexcept -> bool {
        return fmt == DXGI_FORMAT_R32_TYPELESS ||
               fmt == DXGI_FORMAT_R16_TYPELESS ||
               fmt == DXGI_FORMAT_R24G8_TYPELESS ||
               fmt == DXGI_FORMAT_R32G8X24_TYPELESS ||
               pc_compat::IsDepthStencilDxgiFormat(fmt);
    };
    const bool hasStrippableDepthDenySrv =
        (pDesc->Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0 &&
        (pDesc->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 &&
        isShaderReadableDepthFamily(translatedResFmt);
    const bool isNonBufferTex = (pDesc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER);
    const bool hasPromotableDepthFmt =
        isNonBufferTex &&
        (pDesc->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 &&
        pc_compat::scarlett_format_policy_detail::PromoteDepthFormatToTypeless(translatedResFmt) != DXGI_FORMAT_UNKNOWN &&
        pc_compat::scarlett_format_policy_detail::PromoteDepthFormatToTypeless(translatedResFmt) != translatedResFmt;
    const bool hasPromotableColorRtUavFmt =
        isNonBufferTex &&
        (pDesc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) != 0 &&
        (pc_compat::scarlett_format_policy_detail::PromoteColorRtUavFormatToTypeless(translatedResFmt) != DXGI_FORMAT_UNKNOWN ||
         translatedResFmt == DXGI_FORMAT_B4G4R4A4_UNORM ||
         translatedResFmt == DXGI_FORMAT_B5G5R5A1_UNORM ||
         translatedResFmt == DXGI_FORMAT_R9G9B9E5_SHAREDEXP);
    const bool wantsImplicitColorUav =
        allowImplicitColorUav &&
        isNonBufferTex &&
        pDesc->SampleDesc.Count <= 1u &&
        !(pDesc->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) &&
        !(pDesc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) &&
        (pDesc->Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0 &&
        !pc_compat::IsBlockCompressedDxgiFormat(translatedResFmt);
    if (hasScarlettFormat || hasScarlettLayout || hasExtraFlags ||
        hasInvalid3dDs || hasInvalidDenySrv || hasStrippableDepthDenySrv ||
        hasPromotableDepthFmt || hasPromotableColorRtUavFmt || wantsImplicitColorUav) {
        if (pDesc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            outDescStorage = *pDesc;
            outDescStorage.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
                static_cast<UINT>(pc_compat::TranslateScarlettResourceFlagsToDesktop(
                    pDesc->Flags, D3D12_RESOURCE_DIMENSION_BUFFER)) &
                ~static_cast<UINT>(D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE));
            if (hasScarlettLayout) {
                outDescStorage.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            }
        } else {
            outDescStorage = pc_compat::SanitizeScarlettResourceDesc(desktop, *pDesc);
            if (hasStrippableDepthDenySrv ||
                ((outDescStorage.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0 &&
                 (outDescStorage.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 &&
                 isShaderReadableDepthFamily(outDescStorage.Format))) {
                outDescStorage.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
                    static_cast<UINT>(outDescStorage.Flags) &
                    ~static_cast<UINT>(D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE));
            }
            if (wantsImplicitColorUav &&
                outDescStorage.SampleDesc.Count <= 1u &&
                !(outDescStorage.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) &&
                !(outDescStorage.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) &&
                !pc_compat::IsBlockCompressedDxgiFormat(outDescStorage.Format)) {
                const DXGI_FORMAT uavQueryFmt = pc_compat::ResolveScarlettQueryFormat(
                    outDescStorage.Format, /*forDepthStencil=*/false, /*forUav=*/true);
                D3D12_FEATURE_DATA_FORMAT_SUPPORT uavSupport{};
                if (pc_compat::scarlett_format_policy_detail::QueryFormatSupport(
                        desktop, uavQueryFmt, uavSupport) &&
                    pc_compat::scarlett_format_policy_detail::SupportsTypedUavStore(uavSupport)) {
                    outDescStorage.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
                        static_cast<UINT>(outDescStorage.Flags) |
                        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
                    if (outAddedImplicitUav) {
                        *outAddedImplicitUav = true;
                    }
                }
            }
            if (pDesc->Alignment != 0ull && outDescStorage.Alignment == 0ull) {
                outDescStorage.Alignment = pDesc->Alignment;
            }
        }
        outEffectiveDesc = &outDescStorage;
    }

    const D3D12_RESOURCE_DESC& eff = *outEffectiveDesc;
    const bool isBuffer = (eff.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
    const bool hasRt = (eff.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0;
    const bool hasDs = (eff.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    if (isBuffer || hasRt == hasDs) {
        // Desktop D3D12 forbids non-null pOptimizedClearValue on buffers or non-RT/non-DS textures.
        outEffectiveClear = nullptr;
        return;
    }
    if (!pOptimizedClearValue) {
        DXGI_FORMAT preferredViewFmt = DXGI_FORMAT_UNKNOWN;
        if (pDesc->Format != DXGI_FORMAT_UNKNOWN) {
            preferredViewFmt = pc_compat::TranslateScarlettFormatToDesktop(
                pDesc->Format,
                hasDs ? pc_compat::ScarlettFormatUse::DepthStencil : pc_compat::ScarlettFormatUse::RenderTarget);
        }
        outEffectiveClear = pc_compat::ResolveScarlettOptimizedClearValue(
            eff, nullptr, outClearStorage, preferredViewFmt);
        outSynthesizedClear = (outEffectiveClear != nullptr);
    } else {
        D3D12_CLEAR_VALUE snap{};
        if (FastSehCopyCurrentProcessMemory(&snap, pOptimizedClearValue, sizeof(snap))) {
            const DXGI_FORMAT mappedClearFmt = pc_compat::TranslateScarlettFormatToDesktop(
                snap.Format,
                hasDs ? pc_compat::ScarlettFormatUse::DepthStencil : pc_compat::ScarlettFormatUse::RenderTarget);
            if (mappedClearFmt != snap.Format || outEffectiveDesc != pDesc) {
                snap.Format = mappedClearFmt;
                outEffectiveClear = pc_compat::ResolveScarlettOptimizedClearValue(
                    eff, &snap, outClearStorage, mappedClearFmt);
                outSynthesizedClear = (outEffectiveClear != nullptr);
            }
        }
    }
}

inline bool HeapTypeAllowsManagedAttachment(D3D12_HEAP_TYPE heapType) noexcept
{
    return heapType != D3D12_HEAP_TYPE_UPLOAD &&
           heapType != D3D12_HEAP_TYPE_GPU_UPLOAD &&
           heapType != D3D12_HEAP_TYPE_READBACK;
}

inline bool IsManagedAttachmentDesc(
    bool heapAllowsImplicitUav,
    const D3D12_RESOURCE_DESC* effectiveDesc) noexcept
{
    return heapAllowsImplicitUav && effectiveDesc != nullptr &&
           effectiveDesc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
           (effectiveDesc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                    D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0;
}

// Apply COMMON clear-restore tagging and ScarlettResource wrapping for newly created
// committed and placed resources so RTV/DSV clears, typeless view reconciliation,
// and destruction-time cache purging behave identically across both paths.
inline void FinalizeCreatedDesktopResource(
    ScarlettDevice* self,
    const D3D12_RESOURCE_DESC* pRequestedDesc,
    bool managedAttachment,
    bool accountVram,
    REFIID riid,
    void** ppvResource) noexcept
{
    if (!self || !ppvResource || !*ppvResource) {
        return;
    }
    ComPtr<ID3D12Resource> nativeRes;
    if (FAILED(static_cast<IUnknown*>(*ppvResource)->QueryInterface(
            IID_PPV_ARGS(nativeRes.GetAddressOf()))) || !nativeRes) {
        return;
    }
    const D3D12_RESOURCE_DESC nativeDesc = nativeRes->GetDesc();
    if (managedAttachment) {
        MarkScarlettClearResource(nativeRes.Get());
    }
    const D3D12_RESOURCE_DESC& requestedDesc = pRequestedDesc ? *pRequestedDesc : nativeDesc;
    const UINT64 backingBytes = ScarlettDevice::ComputeMockBackingBytes(
        *self->desktop.Get(), requestedDesc, nativeDesc);
    D3D12_HEAP_PROPERTIES nativeHeap{};
    bool isDefaultHeap = true;
    const bool hasNativeHeap = SUCCEEDED(nativeRes->GetHeapProperties(&nativeHeap, nullptr));
    if (hasNativeHeap) {
        if (nativeHeap.Type == D3D12_HEAP_TYPE_UPLOAD ||
            nativeHeap.Type == D3D12_HEAP_TYPE_GPU_UPLOAD ||
            nativeHeap.Type == D3D12_HEAP_TYPE_READBACK ||
            (nativeHeap.Type == D3D12_HEAP_TYPE_CUSTOM &&
             nativeHeap.CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE)) {
            isDefaultHeap = false;
        }
    }
    UINT64 accountedBytes = 0ull;
    bool placedInL1 = false;
    if (accountVram) {
        if (nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            accountedBytes = nativeDesc.Width;
        } else {
            const auto allocInfo = self->desktop->GetResourceAllocationInfo(0u, 1u, &nativeDesc);
            accountedBytes = (allocInfo.SizeInBytes != 0ull && allocInfo.SizeInBytes != UINT64_MAX)
                ? allocInfo.SizeInBytes
                : backingBytes;
        }
        if (hasNativeHeap) {
            placedInL1 =
                nativeHeap.Type == D3D12_HEAP_TYPE_DEFAULT ||
                nativeHeap.Type == D3D12_HEAP_TYPE_GPU_UPLOAD ||
                (nativeHeap.Type == D3D12_HEAP_TYPE_CUSTOM &&
                 nativeHeap.MemoryPoolPreference == D3D12_MEMORY_POOL_L1);
        }
    }
    pc_compat::ScarlettResourceDestroyHook destroyHook{};
    if (self->lifecycleState) {
        // Placed resources alias memory already owned by pHeap (accountVram == false ->
        // 0 accountedBytes), while committed resources account their own allocation.
        destroyHook = pc_compat::ScarlettResourceDestroyHook{
            &ScarlettDevice::OnScarlettResourceDestroyed, self->lifecycleState, nullptr,
            accountedBytes, placedInL1};
    }
    void* wrapped = nullptr;
    bool wasWrapped = false;
    if (SUCCEEDED(ScarlettDevice::WrapScarlettResource(
            self, nativeRes.Get(), nullptr, backingBytes, riid, &wrapped,
            &requestedDesc, isDefaultHeap, std::move(destroyHook), &wasWrapped)) &&
        wrapped) {
        if (accountVram && wasWrapped && self->vramBudget) {
            self->vramBudget->RecordUmaAlloc(accountedBytes, placedInL1);
        }
        static_cast<IUnknown*>(*ppvResource)->Release();
        *ppvResource = wrapped;
    }
}

HRESULT STDMETHODCALLTYPE CreateCommittedResourceWithClear(
    ScarlettDevice* self,
    const D3D12_HEAP_PROPERTIES* pHeapProperties,
    D3D12_HEAP_FLAGS HeapFlags,
    const D3D12_RESOURCE_DESC* pDesc,
    D3D12_RESOURCE_STATES InitialResourceState,
    const D3D12_CLEAR_VALUE* pOptimizedClearValue,
    REFIID riidResource,
    void** ppvResource)
{
    void* const callerAddr = _ReturnAddress();
    D3D12_RESOURCE_DESC sanitizedDesc{};
    const D3D12_RESOURCE_DESC* effectiveDesc = pDesc;
    D3D12_CLEAR_VALUE synthClear{};
    const D3D12_CLEAR_VALUE* effectiveClear = pOptimizedClearValue;
    bool synthesized = false;
    const bool heapAllowsImplicitUav =
        pHeapProperties != nullptr && HeapTypeAllowsManagedAttachment(pHeapProperties->Type);
    bool addedImplicitUav = false;
    PrepareDesktopResourceDescAndClear(
        *self->desktop.Get(), pDesc, pOptimizedClearValue,
        sanitizedDesc, effectiveDesc, synthClear, effectiveClear, synthesized,
        heapAllowsImplicitUav, &addedImplicitUav);
    const D3D12_HEAP_FLAGS sanitizedHeapFlags = pc_compat::SanitizeScarlettHeapFlags(HeapFlags);
    const bool managedAttachment = IsManagedAttachmentDesc(heapAllowsImplicitUav, effectiveDesc);
    // Managed RT/DS attachments always start in COMMON and carry the restore-common tag
    // so ClearRenderTargetView/ClearDepthStencilView and CommandListTextureStates stay coherent.
    const D3D12_RESOURCE_STATES sanitizedInitialState = managedAttachment
        ? D3D12_RESOURCE_STATE_COMMON
        : pc_compat::SanitizeScarlettInitialResourceState(InitialResourceState);
    const auto createCommitted = [&](const D3D12_CLEAR_VALUE* clearVal) noexcept -> HRESULT {
        if (pHeapProperties && pDesc && effectiveDesc) {
            return pc_compat::CreateCommittedResourcePreferPackedHdrCast(
                *self->desktop.Get(), *pHeapProperties, sanitizedHeapFlags, *effectiveDesc,
                sanitizedInitialState, clearVal, pDesc->Format, riidResource, ppvResource);
        }
        return self->desktop->CreateCommittedResource(
            pHeapProperties, sanitizedHeapFlags, effectiveDesc, sanitizedInitialState,
            clearVal, riidResource, ppvResource);
    };
    HRESULT hr = createCommitted(effectiveClear);
    bool retriedOom = false;
    if (hr == E_OUTOFMEMORY && device_detail::TryReclaimVramOnOom(self)) [[unlikely]] {
        retriedOom = true;
        if (ppvResource) {
            *ppvResource = nullptr;
        }
        hr = createCommitted(effectiveClear);
    }
    if (FAILED(hr) && addedImplicitUav && effectiveDesc == &sanitizedDesc) {
        sanitizedDesc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
            static_cast<UINT>(sanitizedDesc.Flags) &
            ~static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
        if (ppvResource) {
            *ppvResource = nullptr;
        }
        hr = createCommitted(effectiveClear);
    }
    if (FAILED(hr) && synthesized) {
        if (ppvResource) {
            *ppvResource = nullptr;
        }
        hr = createCommitted(nullptr);
        if (hr == E_OUTOFMEMORY && !retriedOom && device_detail::TryReclaimVramOnOom(self)) [[unlikely]] {
            retriedOom = true;
            if (ppvResource) {
                *ppvResource = nullptr;
            }
            hr = createCommitted(nullptr);
        }
    }
    if (SUCCEEDED(hr) && ppvResource && *ppvResource) {
        FinalizeCreatedDesktopResource(
            self, pDesc, managedAttachment, /*accountVram=*/true, riidResource, ppvResource);
    }
    device_detail::MaybeLogDeviceFatalFailure(self, "CreateCommittedResource", hr, callerAddr, retriedOom);
    return hr;
}

// Private-data lifetime tag attached to title-created ID3D12Heap objects so
// placed-resource backing heaps are accurately accounted in ScarlettVramBudget.
class TitleHeapVramBudgetTag final : public IUnknown {
public:
    TitleHeapVramBudgetTag(
        std::shared_ptr<pc_compat::ScarlettVramBudget> budget,
        UINT64 bytes,
        bool isL1) noexcept
        : budget_(std::move(budget)), bytes_(bytes), isL1_(isL1) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) noexcept override
    {
        if (!out) {
            return E_POINTER;
        }
        *out = nullptr;
        if (!IsEqualIID(iid, __uuidof(IUnknown))) {
            return E_NOINTERFACE;
        }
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
        if (remaining == 0u) {
            delete this;
        }
        return remaining;
    }

    void Activate() noexcept { active_ = true; }

private:
    ~TitleHeapVramBudgetTag() noexcept
    {
        if (active_ && budget_ && bytes_ > 0ull) {
            budget_->RecordUmaFree(bytes_, isL1_);
        }
    }

    std::atomic<ULONG> refs_{1u};
    std::shared_ptr<pc_compat::ScarlettVramBudget> budget_;
    UINT64 bytes_ = 0ull;
    bool isL1_ = false;
    bool active_ = false;
};

HRESULT STDMETHODCALLTYPE CreateHeapWithOomRecovery(
    ScarlettDevice* self,
    const D3D12_HEAP_DESC* pDesc,
    REFIID riid,
    void** ppvHeap)
{
    D3D12_HEAP_DESC sanitizedDesc{};
    const D3D12_HEAP_DESC* effectiveDesc = pDesc;
    if (pDesc) {
        const D3D12_HEAP_FLAGS sanitizedFlags = pc_compat::SanitizeScarlettHeapFlags(pDesc->Flags);
        if (sanitizedFlags != pDesc->Flags) {
            sanitizedDesc = *pDesc;
            sanitizedDesc.Flags = sanitizedFlags;
            effectiveDesc = &sanitizedDesc;
        }
    }
    const HRESULT hr = device_detail::CreateWithOomRetry(
        self, "CreateHeap", _ReturnAddress(),
        [&]() {
            if (ppvHeap) {
                *ppvHeap = nullptr;
            }
            return self->desktop->CreateHeap(effectiveDesc, riid, ppvHeap);
        });
    if (SUCCEEDED(hr) && ppvHeap && *ppvHeap && self && self->vramBudget) {
        ComPtr<ID3D12Heap> heapObj;
        if (SUCCEEDED(static_cast<IUnknown*>(*ppvHeap)->QueryInterface(
                IID_PPV_ARGS(heapObj.GetAddressOf()))) && heapObj) {
            const D3D12_HEAP_DESC actualDesc = heapObj->GetDesc();
            if (actualDesc.SizeInBytes > 0ull) {
                const bool placedInL1 =
                    actualDesc.Properties.Type == D3D12_HEAP_TYPE_DEFAULT ||
                    actualDesc.Properties.Type == D3D12_HEAP_TYPE_GPU_UPLOAD ||
                    (actualDesc.Properties.Type == D3D12_HEAP_TYPE_CUSTOM &&
                     actualDesc.Properties.MemoryPoolPreference == D3D12_MEMORY_POOL_L1);
                constexpr GUID kTitleHeapBudgetGuid{
                    0x7a4e91c3u, 0x2f61u, 0x4b8du,
                    {0x91u, 0x5cu, 0x38u, 0x6au, 0x0du, 0xe4u, 0x72u, 0x1bu}};
                ComPtr<TitleHeapVramBudgetTag> tag;
                tag.Attach(new (std::nothrow) TitleHeapVramBudgetTag(
                    self->vramBudget, actualDesc.SizeInBytes, placedInL1));
                if (tag && SUCCEEDED(heapObj->SetPrivateDataInterface(
                        kTitleHeapBudgetGuid, tag.Get()))) {
                    tag->Activate();
                    self->vramBudget->RecordUmaAlloc(actualDesc.SizeInBytes, placedInL1);
                }
            }
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE CreateQueryHeapSafe(
    ScarlettDevice* self,
    const D3D12_QUERY_HEAP_DESC* pDesc,
    REFIID riid,
    void** ppvHeap)
{
    D3D12_QUERY_HEAP_DESC sanitizedDesc{};
    const D3D12_QUERY_HEAP_DESC* effectiveDesc = pDesc;
    if (pDesc) {
        const D3D12_QUERY_HEAP_TYPE desktopType = device_detail::TranslateScarlettQueryHeapType(pDesc->Type);
        if (desktopType != pDesc->Type) {
            sanitizedDesc = *pDesc;
            sanitizedDesc.Type = desktopType;
            effectiveDesc = &sanitizedDesc;
        }
    }
    return device_detail::CreateWithOomRetry(
        self, "CreateQueryHeap", _ReturnAddress(),
        [&]() {
            if (ppvHeap) {
                *ppvHeap = nullptr;
            }
            return self->desktop->CreateQueryHeap(effectiveDesc, riid, ppvHeap);
        });
}

HRESULT STDMETHODCALLTYPE CreatePlacedResourceWithClear(
    ScarlettDevice* self,
    ID3D12Heap* pHeap,
    UINT64 HeapOffset,
    const D3D12_RESOURCE_DESC* pDesc,
    D3D12_RESOURCE_STATES InitialState,
    const D3D12_CLEAR_VALUE* pOptimizedClearValue,
    REFIID riid,
    void** ppvResource)
{
    void* const callerAddr = _ReturnAddress();
    D3D12_RESOURCE_DESC sanitizedDesc{};
    const D3D12_RESOURCE_DESC* effectiveDesc = pDesc;
    D3D12_CLEAR_VALUE synthClear{};
    const D3D12_CLEAR_VALUE* effectiveClear = pOptimizedClearValue;
    bool synthesized = false;
    bool heapAllowsImplicitUav = false;
    if (pHeap != nullptr) {
        const D3D12_HEAP_DESC heapDesc = pHeap->GetDesc();
        heapAllowsImplicitUav = HeapTypeAllowsManagedAttachment(heapDesc.Properties.Type);
    }
    bool addedImplicitUav = false;
    PrepareDesktopResourceDescAndClear(
        *self->desktop.Get(), pDesc, pOptimizedClearValue,
        sanitizedDesc, effectiveDesc, synthClear, effectiveClear, synthesized,
        heapAllowsImplicitUav, &addedImplicitUav);
    const bool managedAttachment = IsManagedAttachmentDesc(heapAllowsImplicitUav, effectiveDesc);
    const D3D12_RESOURCE_STATES sanitizedInitialState = managedAttachment
        ? D3D12_RESOURCE_STATE_COMMON
        : pc_compat::SanitizeScarlettInitialResourceState(InitialState);
    const auto createPlaced = [&](const D3D12_CLEAR_VALUE* clearVal) noexcept -> HRESULT {
        if (pHeap && pDesc && effectiveDesc) {
            return pc_compat::CreatePlacedResourcePreferPackedHdrCast(
                *self->desktop.Get(), *pHeap, HeapOffset, *effectiveDesc,
                sanitizedInitialState, clearVal, pDesc->Format, riid, ppvResource);
        }
        return self->desktop->CreatePlacedResource(
            pHeap, HeapOffset, effectiveDesc, sanitizedInitialState, clearVal, riid, ppvResource);
    };
    HRESULT hr = createPlaced(effectiveClear);
    bool retriedOom = false;
    if (hr == E_OUTOFMEMORY && device_detail::TryReclaimVramOnOom(self)) [[unlikely]] {
        retriedOom = true;
        if (ppvResource) {
            *ppvResource = nullptr;
        }
        hr = createPlaced(effectiveClear);
    }
    if (FAILED(hr) && addedImplicitUav && effectiveDesc == &sanitizedDesc) {
        sanitizedDesc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
            static_cast<UINT>(sanitizedDesc.Flags) &
            ~static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
        if (ppvResource) {
            *ppvResource = nullptr;
        }
        hr = createPlaced(effectiveClear);
    }
    if (FAILED(hr) && synthesized) {
        if (ppvResource) {
            *ppvResource = nullptr;
        }
        hr = createPlaced(nullptr);
        if (hr == E_OUTOFMEMORY && !retriedOom && device_detail::TryReclaimVramOnOom(self)) [[unlikely]] {
            retriedOom = true;
            if (ppvResource) {
                *ppvResource = nullptr;
            }
            hr = createPlaced(nullptr);
        }
    }
    if (SUCCEEDED(hr) && ppvResource && *ppvResource) {
        FinalizeCreatedDesktopResource(
            self, pDesc, managedAttachment, /*accountVram=*/false, riid, ppvResource);
    }
    device_detail::MaybeLogDeviceFatalFailure(self, "CreatePlacedResource", hr, callerAddr, retriedOom);
    return hr;
}

HRESULT STDMETHODCALLTYPE CreateReservedResourceWithClear(
    ScarlettDevice* self,
    const D3D12_RESOURCE_DESC* pDesc,
    D3D12_RESOURCE_STATES InitialState,
    const D3D12_CLEAR_VALUE* pOptimizedClearValue,
    REFIID riid,
    void** ppvResource)
{
    void* const callerAddr = _ReturnAddress();
    D3D12_RESOURCE_DESC sanitizedDesc{};
    const D3D12_RESOURCE_DESC* effectiveDesc = pDesc;
    D3D12_CLEAR_VALUE synthClear{};
    const D3D12_CLEAR_VALUE* effectiveClear = pOptimizedClearValue;
    bool synthesized = false;
    PrepareDesktopResourceDescAndClear(
        *self->desktop.Get(), pDesc, pOptimizedClearValue,
        sanitizedDesc, effectiveDesc, synthClear, effectiveClear, synthesized);
    const D3D12_RESOURCE_STATES sanitizedInitialState =
        pc_compat::SanitizeScarlettInitialResourceState(InitialState);
    HRESULT hr = self->desktop->CreateReservedResource(
        effectiveDesc, sanitizedInitialState, effectiveClear, riid, ppvResource);
    bool retriedOom = false;
    if (hr == E_OUTOFMEMORY && device_detail::TryReclaimVramOnOom(self)) [[unlikely]] {
        retriedOom = true;
        if (ppvResource) {
            *ppvResource = nullptr;
        }
        hr = self->desktop->CreateReservedResource(
            effectiveDesc, sanitizedInitialState, effectiveClear, riid, ppvResource);
    }
    if (FAILED(hr) && synthesized) {
        if (ppvResource) {
            *ppvResource = nullptr;
        }
        hr = self->desktop->CreateReservedResource(
            effectiveDesc, sanitizedInitialState, nullptr, riid, ppvResource);
        if (hr == E_OUTOFMEMORY && !retriedOom && device_detail::TryReclaimVramOnOom(self)) [[unlikely]] {
            retriedOom = true;
            if (ppvResource) {
                *ppvResource = nullptr;
            }
            hr = self->desktop->CreateReservedResource(
                effectiveDesc, sanitizedInitialState, nullptr, riid, ppvResource);
        }
    }
    device_detail::MaybeLogDeviceFatalFailure(self, "CreateReservedResource", hr, callerAddr, retriedOom);
    return hr;
}

// Scarlett slot 0x428 (ID3D12Device11::CreatePlacedResourceX1):
// GDKX 261000 signature takes D3D12_GPU_VIRTUAL_ADDRESS ResourceLocation,
// const D3D12_RESOURCE_DESC1* pDesc, D3D12_BARRIER_LAYOUT InitialLayout
// (Enhanced Barriers layout enum, NOT legacy D3D12_RESOURCE_STATES bitmask),
// and pOptimizedClearValue. Forward the leading D3D12_RESOURCE_DESC prefix and
// pOptimizedClearValue into ScarlettDevice::CreateUmaResource, normalize
// InitialLayout to desktop D3D12_BARRIER_LAYOUT / legacy D3D12_RESOURCE_STATES,
// and record the translated initial layout on the ScarlettResource proxy.
HRESULT STDMETHODCALLTYPE CreatePlacedResourceX1(
    void* device,
    D3D12_GPU_VIRTUAL_ADDRESS resourceLocation,
    const D3D12_RESOURCE_DESC1* desc1,
    D3D12_BARRIER_LAYOUT initialLayout,
    const D3D12_CLEAR_VALUE* optimizedClearValue,
    REFIID iid,
    void** out)
{
    static_assert(offsetof(D3D12_RESOURCE_DESC1, Dimension) == offsetof(D3D12_RESOURCE_DESC, Dimension));
    static_assert(offsetof(D3D12_RESOURCE_DESC1, Alignment) == offsetof(D3D12_RESOURCE_DESC, Alignment));
    static_assert(offsetof(D3D12_RESOURCE_DESC1, Width) == offsetof(D3D12_RESOURCE_DESC, Width));
    static_assert(offsetof(D3D12_RESOURCE_DESC1, Height) == offsetof(D3D12_RESOURCE_DESC, Height));
    static_assert(offsetof(D3D12_RESOURCE_DESC1, DepthOrArraySize) == offsetof(D3D12_RESOURCE_DESC, DepthOrArraySize));
    static_assert(offsetof(D3D12_RESOURCE_DESC1, MipLevels) == offsetof(D3D12_RESOURCE_DESC, MipLevels));
    static_assert(offsetof(D3D12_RESOURCE_DESC1, Format) == offsetof(D3D12_RESOURCE_DESC, Format));
    static_assert(offsetof(D3D12_RESOURCE_DESC1, SampleDesc) == offsetof(D3D12_RESOURCE_DESC, SampleDesc));
    static_assert(offsetof(D3D12_RESOURCE_DESC1, Layout) == offsetof(D3D12_RESOURCE_DESC, Layout));
    static_assert(offsetof(D3D12_RESOURCE_DESC1, Flags) == offsetof(D3D12_RESOURCE_DESC, Flags));

    static_cast<void>(initialLayout);
    const auto* const titleAddress =
        reinterpret_cast<const void*>(static_cast<UINT_PTR>(resourceLocation));
    const auto* const baseDesc =
        desc1 ? reinterpret_cast<const D3D12_RESOURCE_DESC*>(desc1) : nullptr;
    return ScarlettDevice::CreateUmaResource(
        device, titleAddress, baseDesc, iid, out, "0x428", nullptr,
        optimizedClearValue);
}

// Scarlett slot 0x160 (ID3D12Device::CreatePlacedResourceX):
// Legacy Xbox placed resource creation by GPU virtual address with D3D12_RESOURCE_STATES.
HRESULT STDMETHODCALLTYPE CreatePlacedResourceX0x160(
    void* device,
    D3D12_GPU_VIRTUAL_ADDRESS resourceLocation,
    const D3D12_RESOURCE_DESC* desc,
    D3D12_RESOURCE_STATES initialState,
    const D3D12_CLEAR_VALUE* optimizedClearValue,
    REFIID iid,
    void** out)
{
    static_cast<void>(initialState);
    const auto* const titleAddress =
        reinterpret_cast<const void*>(static_cast<UINT_PTR>(resourceLocation));
    return ScarlettDevice::CreateUmaResource(
        device, titleAddress, desc, iid, out, "0x160", nullptr, optimizedClearValue);
}

// Scarlett slot 0x260 (ID3D12Device::CreateCommittedResourceX):
// Legacy Xbox committed resource creation; route display targets through 0x3F8 display path
// and standard resources through CreateCommittedResourceWithClear.
HRESULT STDMETHODCALLTYPE CreateCommittedResourceX0x260(
    ScarlettDevice* self,
    const D3D12_HEAP_PROPERTIES* heapProperties,
    D3D12_HEAP_FLAGS heapFlags,
    const D3D12_RESOURCE_DESC* desc,
    D3D12_RESOURCE_STATES initialState,
    const D3D12_CLEAR_VALUE* optimizedClearValue,
    REFIID iid,
    void** out)
{
    if ((static_cast<UINT>(heapFlags) & 0x8u) != 0u) {
        return ScarlettDevice::CreateCommittedResourceX(
            self, heapProperties, static_cast<UINT>(heapFlags), desc,
            static_cast<UINT>(initialState), optimizedClearValue,
            nullptr, 0u, nullptr, iid, out);
    }
    return CreateCommittedResourceWithClear(
        self, heapProperties, heapFlags, desc, initialState, optimizedClearValue, iid, out);
}

HRESULT STDMETHODCALLTYPE ScarlettCheckFeatureSupport(
    ScarlettDevice* self,
    D3D12_FEATURE feature,
    void* data,
    UINT size) noexcept
{
    if (!self || !self->desktop) {
        return E_FAIL;
    }
    if (!data) {
        return E_INVALIDARG;
    }

    const UINT featureId = static_cast<UINT>(feature);
    HRESULT hr = E_FAIL;

    if (feature == D3D12_FEATURE_D3D12_OPTIONS) {
        static_assert(sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS) == 60u);
        constexpr UINT kScarlettOptionsBytes = 64u;
        if (size == kScarlettOptionsBytes) {
            D3D12_FEATURE_DATA_D3D12_OPTIONS desktopOpts{};
            hr = self->desktop->CheckFeatureSupport(
                D3D12_FEATURE_D3D12_OPTIONS, &desktopOpts, sizeof(desktopOpts));
            if (SUCCEEDED(hr)) {
                UINT32 src[15]{};
                std::memcpy(src, &desktopOpts, sizeof(src));
                UINT32 dst[16]{};
                std::memcpy(dst, src, 11u * sizeof(UINT32));
                // Scarlett inserts a console-only DWORD at index 11 before CrossNodeSharingTier.
                dst[11] = 0u;
                std::memcpy(dst + 12, src + 11, 4u * sizeof(UINT32));
                std::memcpy(data, dst, sizeof(dst));
            }
        } else {
            hr = self->desktop->CheckFeatureSupport(feature, data, size);
        }
    } else if (feature == D3D12_FEATURE_FORMAT_SUPPORT &&
               size == sizeof(D3D12_FEATURE_DATA_FORMAT_SUPPORT)) {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT query{};
        std::memcpy(&query, data, sizeof(query));
        const DXGI_FORMAT origFmt = query.Format;
        query.Format = TranslateScarlettFormatToDesktop(origFmt, ScarlettFormatUse::DepthStencil);
        hr = self->desktop->CheckFeatureSupport(
            D3D12_FEATURE_FORMAT_SUPPORT, &query, sizeof(query));
        query.Format = origFmt;
        std::memcpy(data, &query, sizeof(query));
    } else if (feature == D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS &&
               size == sizeof(D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS)) {
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS query{};
        std::memcpy(&query, data, sizeof(query));
        const DXGI_FORMAT origFmt = query.Format;
        query.Format = TranslateScarlettFormatToDesktop(origFmt, ScarlettFormatUse::DepthStencil);
        hr = self->desktop->CheckFeatureSupport(
            D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &query, sizeof(query));
        query.Format = origFmt;
        std::memcpy(data, &query, sizeof(query));
    } else if (feature == D3D12_FEATURE_D3D12_OPTIONS12 &&
               size == sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS12)) {
        D3D12_FEATURE_DATA_D3D12_OPTIONS12 query{};
        hr = self->desktop->CheckFeatureSupport(feature, &query, sizeof(query));
        if (SUCCEEDED(hr)) {
            // The Scarlett barrier shim supports legacy barriers and UAV ordering only.
            query.EnhancedBarriersSupported = FALSE;
            std::memcpy(data, &query, sizeof(query));
        }
    } else if (feature == D3D12_FEATURE_FORMAT_INFO &&
               size == sizeof(D3D12_FEATURE_DATA_FORMAT_INFO)) {
        D3D12_FEATURE_DATA_FORMAT_INFO query{};
        std::memcpy(&query, data, sizeof(query));
        const DXGI_FORMAT origFmt = query.Format;
        query.Format = TranslateScarlettFormatToDesktop(origFmt, ScarlettFormatUse::DepthStencil);
        hr = self->desktop->CheckFeatureSupport(
            D3D12_FEATURE_FORMAT_INFO, &query, sizeof(query));
        query.Format = origFmt;
        std::memcpy(data, &query, sizeof(query));
    } else if (feature == D3D12_FEATURE_SHADER_MODEL &&
               size == sizeof(D3D12_FEATURE_DATA_SHADER_MODEL)) {
        D3D12_FEATURE_DATA_SHADER_MODEL query{};
        std::memcpy(&query, data, sizeof(query));
        const D3D_SHADER_MODEL requested = query.HighestShaderModel;
        hr = self->desktop->CheckFeatureSupport(
            D3D12_FEATURE_SHADER_MODEL, &query, sizeof(query));
        if (hr == E_INVALIDARG) {
            static constexpr D3D_SHADER_MODEL kFallbackModels[] = {
                D3D_SHADER_MODEL_6_8,
                D3D_SHADER_MODEL_6_7,
                D3D_SHADER_MODEL_6_6,
                D3D_SHADER_MODEL_6_5,
                D3D_SHADER_MODEL_6_4,
                D3D_SHADER_MODEL_6_3,
                D3D_SHADER_MODEL_6_2,
                D3D_SHADER_MODEL_6_1,
                D3D_SHADER_MODEL_6_0,
                D3D_SHADER_MODEL_5_1,
            };
            for (const D3D_SHADER_MODEL candidate : kFallbackModels) {
                if (requested != D3D_SHADER_MODEL_NONE &&
                    static_cast<UINT>(candidate) > static_cast<UINT>(requested)) {
                    continue;
                }
                query.HighestShaderModel = candidate;
                hr = self->desktop->CheckFeatureSupport(
                    D3D12_FEATURE_SHADER_MODEL, &query, sizeof(query));
                if (hr != E_INVALIDARG) {
                    break;
                }
            }
        }
        if (SUCCEEDED(hr)) {
            std::memcpy(data, &query, sizeof(query));
        }
    } else {
        hr = self->desktop->CheckFeatureSupport(feature, data, size);
    }

    if (FAILED(hr)) {
        static std::atomic<UINT> s_featureFailTrace{0u};
        const UINT traceIdx = s_featureFailTrace.fetch_add(1u, std::memory_order_relaxed);
        if (traceIdx < 32u) {
            pc_compat::Trace("[pc_compat] Scarlett CheckFeatureSupport feature=%u size=%u -> 0x%08lX",
                             featureId, size, static_cast<DWORD>(hr));
        }
    }
    return hr;
}

void STDMETHODCALLTYPE ScarlettGetCopyableFootprints(
    ScarlettDevice* self,
    const D3D12_RESOURCE_DESC* pResourceDesc,
    UINT FirstSubresource,
    UINT NumSubresources,
    UINT64 BaseOffset,
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT* pLayouts,
    UINT* pNumRows,
    UINT64* pRowSizeInBytes,
    UINT64* pTotalBytes) noexcept
{
    if (!self || !self->desktop) {
        for (UINT i = 0u; i < NumSubresources; ++i) {
            if (pLayouts) {
                pLayouts[i] = {};
            }
            if (pNumRows) {
                pNumRows[i] = UINT_MAX;
            }
            if (pRowSizeInBytes) {
                pRowSizeInBytes[i] = UINT64_MAX;
            }
        }
        if (pTotalBytes) {
            *pTotalBytes = UINT64_MAX;
        }
        return;
    }
    if (!pResourceDesc) {
        self->desktop->GetCopyableFootprints(
            pResourceDesc, FirstSubresource, NumSubresources, BaseOffset,
            pLayouts, pNumRows, pRowSizeInBytes, pTotalBytes);
        return;
    }

    D3D12_RESOURCE_DESC desktopDesc = *pResourceDesc;
    SanitizeScarlettResourceDescBase(desktopDesc);
    UINT64 totalBytes = 0ull;
    self->desktop->GetCopyableFootprints(
        &desktopDesc, FirstSubresource, NumSubresources, BaseOffset,
        pLayouts, pNumRows, pRowSizeInBytes, &totalBytes);

    if (NumSubresources > 0u && totalBytes == UINT64_MAX) {
        if (desktopDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
            desktopDesc.Layout != D3D12_TEXTURE_LAYOUT_ROW_MAJOR) {
            desktopDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            self->desktop->GetCopyableFootprints(
                &desktopDesc, FirstSubresource, NumSubresources, BaseOffset,
                pLayouts, pNumRows, pRowSizeInBytes, &totalBytes);
        }
        if (totalBytes == UINT64_MAX && desktopDesc.Alignment != 0ull) {
            desktopDesc.Alignment = 0ull;
            self->desktop->GetCopyableFootprints(
                &desktopDesc, FirstSubresource, NumSubresources, BaseOffset,
                pLayouts, pNumRows, pRowSizeInBytes, &totalBytes);
        }
        if (totalBytes == UINT64_MAX && desktopDesc.SampleDesc.Count > 1u) {
            desktopDesc.SampleDesc = {1u, 0u};
            self->desktop->GetCopyableFootprints(
                &desktopDesc, FirstSubresource, NumSubresources, BaseOffset,
                pLayouts, pNumRows, pRowSizeInBytes, &totalBytes);
        }
        if (totalBytes == UINT64_MAX && desktopDesc.Flags != D3D12_RESOURCE_FLAG_NONE) {
            desktopDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
            self->desktop->GetCopyableFootprints(
                &desktopDesc, FirstSubresource, NumSubresources, BaseOffset,
                pLayouts, pNumRows, pRowSizeInBytes, &totalBytes);
        }
        if (totalBytes == UINT64_MAX) {
            static std::atomic<UINT> s_footprintFailTrace{0u};
            const UINT traceIdx = s_footprintFailTrace.fetch_add(1u, std::memory_order_relaxed);
            if (traceIdx < 32u) {
                pc_compat::Trace(
                    "[pc_compat] Scarlett GetCopyableFootprints unsupported dim=%u w=%llu h=%u d=%u "
                    "mips=%u fmt=%u layout=0x%X flags=0x%X first=%u count=%u",
                    static_cast<UINT>(pResourceDesc->Dimension),
                    static_cast<unsigned long long>(pResourceDesc->Width),
                    pResourceDesc->Height,
                    static_cast<UINT>(pResourceDesc->DepthOrArraySize),
                    static_cast<UINT>(pResourceDesc->MipLevels),
                    static_cast<UINT>(pResourceDesc->Format),
                    static_cast<UINT>(pResourceDesc->Layout),
                    static_cast<UINT>(pResourceDesc->Flags),
                    FirstSubresource,
                    NumSubresources);
            }
        }
    }
    if (pTotalBytes) {
        *pTotalBytes = totalBytes;
    }
}

HRESULT STDMETHODCALLTYPE ScarlettSetEventOnMultipleFenceCompletion(
    ScarlettDevice* self, ID3D12Fence* const* fences, const UINT64* values, UINT count,
    D3D12_MULTIPLE_FENCE_WAIT_FLAGS flags, HANDLE event)
{
    if (!self || !self->desktop || !fences || !values) return E_POINTER;
    if (!count || (flags != D3D12_MULTIPLE_FENCE_WAIT_FLAG_ALL &&
                   flags != D3D12_MULTIPLE_FENCE_WAIT_FLAG_ANY)) return E_INVALIDARG;
    ComPtr<ID3D12Device1> nativeDevice;
    HRESULT hr = self->desktop.As(&nativeDevice);
    if (FAILED(hr)) return hr;

    // The normal small fence set needs no heap allocation. Retain native
    // references until registration (or a synchronous NULL-event wait) ends.
    constexpr UINT kStackFences = 8u;
    std::array<ComPtr<ID3D12Fence>, kStackFences> stackRefs{};
    std::array<ID3D12Fence*, kStackFences> stackPointers{};
    std::vector<ComPtr<ID3D12Fence>> heapRefs;
    std::vector<ID3D12Fence*> heapPointers;
    auto* refs = stackRefs.data();
    auto* pointers = stackPointers.data();
    if (count > kStackFences) {
        try {
            heapRefs.resize(count);
            heapPointers.resize(count);
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        } catch (const std::length_error&) {
            return E_OUTOFMEMORY;
        }
        refs = heapRefs.data();
        pointers = heapPointers.data();
    }
    for (UINT i = 0; i < count; ++i) {
        if (!fences[i] || values[i] == pc_compat::ScarlettFence::kRemoved) return E_INVALIDARG;
        refs[i] = pc_compat::ScarlettFence::NativeReference(fences[i]);
        if (!refs[i]) return E_INVALIDARG;
        pointers[i] = refs[i].Get();
    }
    return nativeDevice->SetEventOnMultipleFenceCompletion(pointers, values, count, flags, event);
}

// Preserve a typed ABI for missing methods and clear object outputs. For
// void/unsigned-return console methods there is no HRESULT channel; emit a
// diagnostic and return no usable object/value instead of a fabricated handle.
template<class T>
void ClearRejectedDeviceOutput(T value) noexcept
{
    if constexpr (std::is_same_v<T, void**>) {
        if (value) *value = nullptr;
    }
}

template<UINT Slot, class Result, class... Args>
Result STDMETHODCALLTYPE RejectScarlettDeviceSlot(ScarlettDevice* self, Args... args)
{
    (ClearRejectedDeviceOutput(args), ...);
    pc_compat::Trace("[pc_compat] Unsupported GDKX device slot=0x%X device=%p", Slot, self);
    if constexpr (std::is_same_v<Result, HRESULT>) {
        return self ? E_NOTIMPL : E_POINTER;
    } else if constexpr (!std::is_void_v<Result>) {
        return Result{};
    }
}

// These output-only records have independently checked SDK sizes. They contain
// no retained input, and clearing them on E_NOTIMPL avoids leaking stale data.
template<UINT Slot, size_t Bytes>
HRESULT STDMETHODCALLTYPE RejectSerializePipeline(ScarlettDevice* self, const void*, UINT, void* out)
{
    if (out) std::memset(out, 0, Bytes);
    return RejectScarlettDeviceSlot<Slot, HRESULT>(self);
}

struct ScarlettGpuHardwareConfiguration {
    UINT64 frequency;
    UINT version;
};
static_assert(sizeof(ScarlettGpuHardwareConfiguration) == 16);
void STDMETHODCALLTYPE RejectGpuHardwareConfiguration(ScarlettDevice* self, ScarlettGpuHardwareConfiguration* out)
{
    if (out) *out = {0, UINT_MAX}; // No measured Xbox hardware clock/version.
    RejectScarlettDeviceSlot<0x220, void>(self);
}

HRESULT STDMETHODCALLTYPE RejectEnumerateMetaCommands(ScarlettDevice* self, UINT* count, void*)
{
    if (count) *count = 0;
    return RejectScarlettDeviceSlot<0x310, HRESULT>(self);
}

HRESULT STDMETHODCALLTYPE RejectEnumerateMetaCommandParameters(
    ScarlettDevice* self, REFGUID, UINT, UINT* bytes, UINT* count, void*)
{
    if (bytes) *bytes = 0;
    if (count) *count = 0;
    return RejectScarlettDeviceSlot<0x318, HRESULT>(self);
}

void STDMETHODCALLTYPE RejectRaytracingPrebuildInfo(
    ScarlettDevice* self, const void*, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO* out)
{
    if (out) *out = {};
    RejectScarlettDeviceSlot<0x330, void>(self);
}

void STDMETHODCALLTYPE RejectRaytracingPrebuildInfoX(
    ScarlettDevice* self, const void*, const void*, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO* out)
{
    if (out) *out = {};
    RejectScarlettDeviceSlot<0x3A0, void>(self);
}

D3D12_DRIVER_MATCHING_IDENTIFIER_STATUS STDMETHODCALLTYPE RejectDriverMatchingIdentifier(
    ScarlettDevice* self, D3D12_SERIALIZED_DATA_TYPE, const D3D12_SERIALIZED_DATA_DRIVER_MATCHING_IDENTIFIER*)
{
    RejectScarlettDeviceSlot<0x338, void>(self);
    return D3D12_DRIVER_MATCHING_IDENTIFIER_UNSUPPORTED_TYPE;
}

HRESULT STDMETHODCALLTYPE RejectBackgroundProcessingMode(
    ScarlettDevice* self, UINT, UINT, HANDLE, BOOL* furtherMeasurements)
{
    if (furtherMeasurements) *furtherMeasurements = FALSE;
    return RejectScarlettDeviceSlot<0x348, HRESULT>(self);
}

void STDMETHODCALLTYPE ScarlettGetCopyableFootprints1(
    ScarlettDevice* self, const D3D12_RESOURCE_DESC1* desc, UINT first, UINT count, UINT64 base,
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT* layouts, UINT* rows, UINT64* rowBytes, UINT64* total)
{
    if (!desc || desc->SamplerFeedbackMipRegion.Width ||
        desc->SamplerFeedbackMipRegion.Height || desc->SamplerFeedbackMipRegion.Depth) {
        if (total) *total = UINT64_MAX;
        RejectScarlettDeviceSlot<0x380, void>(self);
        return;
    }
    D3D12_RESOURCE_DESC plain{};
    std::memcpy(&plain, desc, sizeof(plain));
    ScarlettGetCopyableFootprints(self, &plain, first, count, base, layouts, rows, rowBytes, total);
}

HRESULT STDMETHODCALLTYPE RejectQueryBVHStats(ScarlettDevice* self, const void*, void* out)
{
    if (out) std::memset(out, 0, 28u);
    return RejectScarlettDeviceSlot<0x450, HRESULT>(self);
}

const auto kScarlettDeviceVTable = [] {
    std::array<FARPROC, 139> table{
        std::bit_cast<FARPROC>(&ScarlettDevice::QueryInterface),
        std::bit_cast<FARPROC>(&ScarlettDevice::AddRef),
        std::bit_cast<FARPROC>(&ScarlettDevice::Release),
        ScarlettEntry<&ID3D12Device::GetPrivateData>(),
        ScarlettEntry<&ID3D12Device::SetPrivateData>(),
        ScarlettEntry<&ID3D12Device::SetPrivateDataInterface>(),
        ScarlettEntry<&ID3D12Device::SetName>(),
        ScarlettEntry<&ID3D12Device::GetNodeCount>(),
        std::bit_cast<FARPROC>(&ScarlettDevice::CreateCommandQueue),
        std::bit_cast<FARPROC>(&ScarlettDevice::CreateCommandAllocator),
        std::bit_cast<FARPROC>(&device_detail::CreateGraphicsPipelineStateWithOomRecovery),
        std::bit_cast<FARPROC>(&ScarlettDevice::CreateComputePipelineState),
        std::bit_cast<FARPROC>(&ScarlettDevice::CreateCommandList),
        std::bit_cast<FARPROC>(&ScarlettCheckFeatureSupport),
        std::bit_cast<FARPROC>(&ScarlettDevice::CreateDescriptorHeap),
        std::bit_cast<FARPROC>(&ScarlettDevice::GetDescriptorIncrementX),
        std::bit_cast<FARPROC>(&ScarlettDevice::CreateRootSignature),
        ScarlettDescriptorEntry<&ID3D12Device::CreateConstantBufferView, &pc_compat::ScarlettDescriptorBridge::CreateConstantBufferView>(),
        std::bit_cast<FARPROC>(&device_detail::CreateShaderResourceViewFast),
        std::bit_cast<FARPROC>(&device_detail::CreateUnorderedAccessViewFast),
        std::bit_cast<FARPROC>(&device_detail::CreateRenderTargetViewSafe),
        std::bit_cast<FARPROC>(&device_detail::CreateDepthStencilViewSafe),
        ScarlettDescriptorEntry<&ID3D12Device::CreateSampler, &pc_compat::ScarlettDescriptorBridge::CreateSampler>(),
        ScarlettDescriptorEntry<&ID3D12Device::CopyDescriptors, &pc_compat::ScarlettDescriptorBridge::CopyDescriptors>(),
        ScarlettDescriptorEntry<&ID3D12Device::CopyDescriptorsSimple, &pc_compat::ScarlettDescriptorBridge::CopyDescriptorsSimple>(),
        std::bit_cast<FARPROC>(&ScarlettDevice::GetResourceAllocationInfo), // 0xC8
        std::bit_cast<FARPROC>(&ScarlettDevice::GetCustomHeapProperties), // 0xD0
        std::bit_cast<FARPROC>(&CreateCommittedResourceWithClear),
        std::bit_cast<FARPROC>(&CreateHeapWithOomRecovery),
        std::bit_cast<FARPROC>(&CreatePlacedResourceWithClear),
        std::bit_cast<FARPROC>(&CreateReservedResourceWithClear),
        std::bit_cast<FARPROC>(&ScarlettDevice::CreateSharedHandle),
        ScarlettEntry<&ID3D12Device::OpenSharedHandle>(),
        ScarlettEntry<&ID3D12Device::OpenSharedHandleByName>(),
        std::bit_cast<FARPROC>(&ScarlettDevice::MakeResident),
        std::bit_cast<FARPROC>(&ScarlettDevice::Evict),
        std::bit_cast<FARPROC>(&ScarlettDevice::CreateFenceX),
        ScarlettEntry<&ID3D12Device::GetDeviceRemovedReason>(),
        std::bit_cast<FARPROC>(&ScarlettGetCopyableFootprints),
        std::bit_cast<FARPROC>(&CreateQueryHeapSafe),
        ScarlettEntry<&ID3D12Device::SetStablePowerState>(),
        std::bit_cast<FARPROC>(&ScarlettDevice::CreateCommandSignature),
        ScarlettEntry<&ID3D12Device::GetResourceTiling>(),
        std::bit_cast<FARPROC>(&ScarlettDevice::GetAdapterLuid),
    };
    table[0x160 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&CreatePlacedResourceX0x160);
    table[0x180 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::CreateCommandQueueX);
    table[0x1B8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::CreateDerivedGraphicsPipelineX);
    table[0x1C8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::DeserializeGraphicsPipelineStateX);
    table[0x1E0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&device_detail::CreateGraphicsPipelineStateX0x1E0);
    table[0x1F0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::CreateComputePipelineStateX);
    table[0x218 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::DeserializeComputePipelineStateX);
    table[0x1E8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::WriteSamplerX);
    table[0xC0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::FlushDescriptorWritesX);
    table[0x230 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::WriteShaderResourceViewX);
    table[0x238 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::WriteUnorderedAccessViewX);
    table[0x248 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::CreateCommandListX);
    table[0x250 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::RegisterPagePoolX);
    table[0x258 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::UnregisterPagePoolX);
    table[0x260 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&CreateCommittedResourceX0x260);
    table[0x270 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::SetFrameIntervalX);
    table[0x278 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::ScheduleFrameEventX);
    table[0x280 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::WaitFrameEventX);
    table[0x288 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::GetFrameStatisticsX);
    table[0x2A0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettSetEventOnMultipleFenceCompletion);
    table[0x2B0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::CreateGraphicsStreamX);
    table[0x360 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::GetResourceAllocationInfoX);
    table[0x3F8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::CreateCommittedResourceX);
    table[0x428 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&CreatePlacedResourceX1);
    table[0x1C0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&RejectSerializePipeline<0x1C0, 128>);
    table[0x210 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&RejectSerializePipeline<0x210, 32>);
    table[0x220 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&RejectGpuHardwareConfiguration);
    table[0x2F8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettGetResourceAllocationInfo1);
    table[0x310 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&RejectEnumerateMetaCommands);
    table[0x318 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&RejectEnumerateMetaCommandParameters);
    table[0x330 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&RejectRaytracingPrebuildInfo);
    table[0x338 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&RejectDriverMatchingIdentifier);
    table[0x348 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&RejectBackgroundProcessingMode);
    table[0x380 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettGetCopyableFootprints1);
    table[0x3A0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&RejectRaytracingPrebuildInfoX);
    table[0x450 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&RejectQueryBVHStats);
#define SCARLETT_DEVICE_FALLBACK(Slot, SdkTable, Name, ...) \
    if (!table[Slot / sizeof(FARPROC)]) table[Slot / sizeof(FARPROC)] = \
        std::bit_cast<FARPROC>(&RejectScarlettDeviceSlot<Slot, __VA_ARGS__>);
#include "../scarlett_device_fallback_slots.inl"
#undef SCARLETT_DEVICE_FALLBACK
    for (const auto entry : table) {
        if (!entry) std::terminate();
    }
    return table;
}();

} // namespace

const FARPROC* GetScarlettDeviceVTable() noexcept
{
    return kScarlettDeviceVTable.data();
}

} // namespace pc_compat::d3d12_internal
