#include "scarlett_texture_readback.h"
#include "scarlett_mapped_identity.h"

#include "scarlett_write_watch_journal.h"
#include "../scarlett_resource_proxy.h"
#include "../uma_upload/uma_upload_memory.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <limits>

namespace pc_compat {
namespace {

struct PlacedReadbackFormatInfo {
    UINT pixelBytes = 0u;
    DXGI_FORMAT family = DXGI_FORMAT_UNKNOWN;
    UINT planeCount = 1u;
    UINT requiredPlane = 0u;
    bool isTypeless = false;
    bool isPlaneView = false;
};

bool ClassifyPlacedReadbackFormat(DXGI_FORMAT fmt, PlacedReadbackFormatInfo& out) noexcept
{
    out = {};
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        out = {16u, DXGI_FORMAT_R32G32B32A32_TYPELESS, 1u, 0u, true, false};
        return true;
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
        out = {16u, DXGI_FORMAT_R32G32B32A32_TYPELESS, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_R32G32B32_TYPELESS:
        out = {12u, DXGI_FORMAT_R32G32B32_TYPELESS, 1u, 0u, true, false};
        return true;
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:
        out = {12u, DXGI_FORMAT_R32G32B32_TYPELESS, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        out = {8u, DXGI_FORMAT_R16G16B16A16_TYPELESS, 1u, 0u, true, false};
        return true;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_SINT:
        out = {8u, DXGI_FORMAT_R16G16B16A16_TYPELESS, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_R32G32_TYPELESS:
        out = {8u, DXGI_FORMAT_R32G32_TYPELESS, 1u, 0u, true, false};
        return true;
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
        out = {8u, DXGI_FORMAT_R32G32_TYPELESS, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
        out = {4u, DXGI_FORMAT_R32G8X24_TYPELESS, 2u, 0u, true, false};
        return true;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        out = {4u, DXGI_FORMAT_R32G8X24_TYPELESS, 2u, 0u, false, false};
        return true;
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        out = {4u, DXGI_FORMAT_R32G8X24_TYPELESS, 2u, 0u, false, true};
        return true;
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
        out = {1u, DXGI_FORMAT_R32G8X24_TYPELESS, 2u, 1u, false, true};
        return true;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        out = {4u, DXGI_FORMAT_R10G10B10A2_TYPELESS, 1u, 0u, true, false};
        return true;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UINT:
        out = {4u, DXGI_FORMAT_R10G10B10A2_TYPELESS, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_R11G11B10_FLOAT:
        out = {4u, DXGI_FORMAT_R11G11B10_FLOAT, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
        out = {4u, DXGI_FORMAT_R9G9B9E5_SHAREDEXP, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        out = {4u, DXGI_FORMAT_R8G8B8A8_TYPELESS, 1u, 0u, true, false};
        return true;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8B8A8_SINT:
        out = {4u, DXGI_FORMAT_R8G8B8A8_TYPELESS, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        out = {4u, DXGI_FORMAT_B8G8R8A8_TYPELESS, 1u, 0u, true, false};
        return true;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        out = {4u, DXGI_FORMAT_B8G8R8A8_TYPELESS, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        out = {4u, DXGI_FORMAT_B8G8R8X8_TYPELESS, 1u, 0u, true, false};
        return true;
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        out = {4u, DXGI_FORMAT_B8G8R8X8_TYPELESS, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_R16G16_TYPELESS:
        out = {4u, DXGI_FORMAT_R16G16_TYPELESS, 1u, 0u, true, false};
        return true;
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_SINT:
        out = {4u, DXGI_FORMAT_R16G16_TYPELESS, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_R32_TYPELESS:
        out = {4u, DXGI_FORMAT_R32_TYPELESS, 1u, 0u, true, false};
        return true;
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
        out = {4u, DXGI_FORMAT_R32_TYPELESS, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_R24G8_TYPELESS:
        out = {4u, DXGI_FORMAT_R24G8_TYPELESS, 2u, 0u, true, false};
        return true;
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
        out = {4u, DXGI_FORMAT_R24G8_TYPELESS, 2u, 0u, false, false};
        return true;
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        out = {4u, DXGI_FORMAT_R24G8_TYPELESS, 2u, 0u, false, true};
        return true;
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
        out = {1u, DXGI_FORMAT_R24G8_TYPELESS, 2u, 1u, false, true};
        return true;
    case DXGI_FORMAT_R8G8_TYPELESS:
        out = {2u, DXGI_FORMAT_R8G8_TYPELESS, 1u, 0u, true, false};
        return true;
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT:
        out = {2u, DXGI_FORMAT_R8G8_TYPELESS, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_R16_TYPELESS:
        out = {2u, DXGI_FORMAT_R16_TYPELESS, 1u, 0u, true, false};
        return true;
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_SINT:
        out = {2u, DXGI_FORMAT_R16_TYPELESS, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_B5G6R5_UNORM:
        out = {2u, DXGI_FORMAT_B5G6R5_UNORM, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_B5G5R5A1_UNORM:
        out = {2u, DXGI_FORMAT_B5G5R5A1_UNORM, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_B4G4R4A4_UNORM:
        out = {2u, DXGI_FORMAT_B4G4R4A4_UNORM, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_R8_TYPELESS:
        out = {1u, DXGI_FORMAT_R8_TYPELESS, 1u, 0u, true, false};
        return true;
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT:
        out = {1u, DXGI_FORMAT_R8_TYPELESS, 1u, 0u, false, false};
        return true;
    case DXGI_FORMAT_A8_UNORM:
        out = {1u, DXGI_FORMAT_A8_UNORM, 1u, 0u, false, false};
        return true;
    default:
        return false;
    }
}

UINT64 QueryXMemMapGenForReadback() noexcept
{
    using Fn = UINT64(WINAPI*)();
    static std::atomic<Fn> s_fn{nullptr};
    static std::atomic<HMODULE> s_checkedModule{nullptr};
    Fn fn = s_fn.load(std::memory_order_acquire);
    if (!fn) {
        HMODULE hXmem = ::GetModuleHandleW(L"xmem.dll");
        if (hXmem && hXmem != s_checkedModule.load(std::memory_order_acquire)) {
            fn = reinterpret_cast<Fn>(::GetProcAddress(hXmem, "XMemCompatGetMappingGeneration"));
            if (fn) s_fn.store(fn, std::memory_order_release);
            s_checkedModule.store(hXmem, std::memory_order_release);
        }
    }
    return fn ? fn() : 0ull;
}

struct ReadbackTelemetryAtomics {
    std::atomic<UINT64> queued{0ull};
    std::atomic<UINT64> published{0ull};
    std::atomic<UINT64> publishedBytes{0ull};
    std::atomic<UINT64> droppedRemap{0ull};
    std::atomic<UINT64> failed{0ull};
    std::atomic<UINT64> rejectedTooLarge{0ull};
};

ReadbackTelemetryAtomics& GlobalReadbackTelemetry() noexcept
{
    static ReadbackTelemetryAtomics s_stats{};
    return s_stats;
}

UINT64 ResolveReadbackDestFirstPageCpuVa(UINT64 rawStart, UINT64 spanBytes) noexcept
{
    if (rawStart < 0x10000ull || spanBytes == 0ull) {
        return 0ull;
    }
    const UINT64 firstChunk = (std::min)(spanBytes, 0x10000ull - (rawStart & 0xFFFFull));
    // Resolve the guest range once, directly through xmem. Resolving a
    // previously translated CPU VA could follow an unrelated peer after a
    // remap and lose the original guest mapping's precedence.
    // Publication must not trust the upload path's TLS readable-region cache.
    UINT64 target = rawStart;
    const auto api = uma_upload_detail::ResolveXMemUmaApi();
    if (api.queryUmaRange) {
        const DWORD state = api.queryUmaRange(rawStart, static_cast<SIZE_T>(firstChunk), &target);
        if (state == MEM_RESERVE) return 0ull;
        if (state != MEM_COMMIT) target = rawStart;
        else if (!target) return 0ull;
    }
    if (target < 0x10000ull || firstChunk > UINTPTR_MAX - target) return 0ull;
    const UINT64 end = target + firstChunk;
    for (UINT64 cur = target; cur < end;) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!::VirtualQuery(reinterpret_cast<const void*>(static_cast<UINT_PTR>(cur)), &mbi, sizeof(mbi)) ||
            mbi.State != MEM_COMMIT || !uma_upload_detail::IsReadableProtect(mbi.Protect)) return 0ull;
        const UINT64 base = reinterpret_cast<UINT_PTR>(mbi.BaseAddress);
        if (mbi.RegionSize > UINTPTR_MAX - base || base + mbi.RegionSize <= cur) return 0ull;
        cur = (std::min)(end, base + mbi.RegionSize);
    }
    return target;
}

bool CapturePhysicalIdentity(UINT64 raw, UINT64 cpu, UINT64 bytes, UINT64& pfn) noexcept {
    pfn = 0;
    const auto api = mapped_identity::Resolve();
    if (!api.query || !api.write) {
        // An older xmem cannot promise physical lifetime safety.
        return !GetModuleHandleW(L"xmem.dll");
    }
    return api.query(raw, cpu, static_cast<SIZE_T>(bytes), &pfn) >= 0;
}

bool IsMemoryProtectionWritable(DWORD protect) noexcept
{
    if ((protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0u) {
        return false;
    }
    const DWORD base = protect & 0xFFu;
    return base == PAGE_READWRITE ||
           base == PAGE_WRITECOPY ||
           base == PAGE_EXECUTE_READWRITE ||
           base == PAGE_EXECUTE_WRITECOPY;
}

bool VerifyReadbackDestStillMappedWritable(
    UINT64 rawStart,
    UINT64 spanBytes,
    std::span<const ReadbackPageSnapshot> expectedCpuPages) noexcept
{
    if (rawStart < 0x10000ull || spanBytes == 0ull || spanBytes - 1ull > UINTPTR_MAX - rawStart) {
        return false;
    }
    size_t pageIndex = 0u;
    UINT64 cur = rawStart;
    UINT64 rem = spanBytes;
    while (rem > 0ull) {
        const UINT64 chunk = (std::min)(rem, 0x10000ull - (cur & 0xFFFFull));
        const UINT64 targetVa = ResolveReadbackDestFirstPageCpuVa(cur, chunk);
        if (!targetVa || pageIndex >= expectedCpuPages.size()) return false;
        const auto& saved = expectedCpuPages[pageIndex++];
        UINT64 pfn = 0;
        if (targetVa != saved.cpuVa || !CapturePhysicalIdentity(cur, targetVa, chunk, pfn) || pfn != saved.physicalPfn) return false;
        // A 64 KiB title page may contain multiple differently protected 4 KiB
        // Windows pages. Check every region before touching any destination.
        const UINT64 end = targetVa + chunk;
        for (UINT64 at = targetVa; at < end;) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (!::VirtualQuery(reinterpret_cast<const void*>(static_cast<UINT_PTR>(at)), &mbi, sizeof(mbi)) ||
                mbi.State != MEM_COMMIT) return false;
            if (!IsMemoryProtectionWritable(mbi.Protect)) return false;
            const UINT64 base = reinterpret_cast<UINT_PTR>(mbi.BaseAddress);
            if (mbi.RegionSize > UINTPTR_MAX - base || base + mbi.RegionSize <= at) return false;
            at = (std::min)(end, base + mbi.RegionSize);
        }
        cur += chunk;
        rem -= chunk;
    }
    return pageIndex == expectedCpuPages.size();
}

} // namespace

void NotePlacedBufferReadbackQueued() noexcept
{
    GlobalReadbackTelemetry().queued.fetch_add(1ull, std::memory_order_relaxed);
}

void NotePlacedBufferReadbackRejectedTooLarge() noexcept
{
    GlobalReadbackTelemetry().rejectedTooLarge.fetch_add(1ull, std::memory_order_relaxed);
}

PlacedBufferReadbackStats SnapshotPlacedBufferReadbackStats() noexcept
{
    const auto& s = GlobalReadbackTelemetry();
    PlacedBufferReadbackStats out{};
    out.queued = s.queued.load(std::memory_order_relaxed);
    out.published = s.published.load(std::memory_order_relaxed);
    out.publishedBytes = s.publishedBytes.load(std::memory_order_relaxed);
    out.droppedRemap = s.droppedRemap.load(std::memory_order_relaxed);
    out.failed = s.failed.load(std::memory_order_relaxed);
    out.rejectedTooLarge = s.rejectedTooLarge.load(std::memory_order_relaxed);
    return out;
}

bool PlacedBufferReadback::CaptureMappingGeneration() noexcept
try
{
    resolvedCpuPages_.reset();
    const UINT64 mappingGeneration = QueryXMemMapGenForReadback();
    const auto backing = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(titleBacking));
    const UINT64 span = DestinationSpan();
    if (!backing || !span || destinationOffset > UINTPTR_MAX - backing ||
        span > UINTPTR_MAX - backing - destinationOffset) {
        return false;
    }
    auto pages = std::make_shared<std::vector<ReadbackPageSnapshot>>();
    UINT64 cur = backing + destinationOffset;
    UINT64 remaining = span;
    while (remaining) {
        const UINT64 chunk = (std::min)(remaining, 0x10000ull - (cur & 0xffffull));
        const UINT64 resolved = ResolveReadbackDestFirstPageCpuVa(cur, chunk);
        UINT64 pfn = 0;
        if (!resolved || !CapturePhysicalIdentity(cur, resolved, chunk, pfn)) return false;
        pages->push_back({resolved, pfn});
        cur += chunk;
        remaining -= chunk;
    }
    // Streaming can advance the global generation for an unrelated VA
    // while we capture this range. Reject only a changed destination, not
    // unrelated mapping work. Publication validates these identities again.
    if (mappingGeneration != QueryXMemMapGenForReadback()) {
        cur = backing + destinationOffset;
        remaining = span;
        for (const auto& saved : *pages) {
            const UINT64 chunk = (std::min)(remaining, 0x10000ull - (cur & 0xffffull));
            const UINT64 resolved = ResolveReadbackDestFirstPageCpuVa(cur, chunk);
            UINT64 pfn = 0;
            if (!resolved || resolved != saved.cpuVa ||
                !CapturePhysicalIdentity(cur, resolved, chunk, pfn) || pfn != saved.physicalPfn)
                return false;
            cur += chunk;
            remaining -= chunk;
        }
    }
    resolvedCpuPages_ = std::move(pages);
    return true;
}
catch (...) { return false; }

bool PlacedBufferReadback::ValidateRawArenaPhysicalPage(UINT64 pfn, UINT64 revision) const noexcept
{
    if (rawArenaBackingBytes && rawArenaMappingRevision == revision &&
        resolvedCpuPages_ && resolvedCpuPages_->size() == 1u &&
        resolvedCpuPages_->front().physicalPfn == pfn) return true;
    GlobalReadbackTelemetry().droppedRemap.fetch_add(1ull, std::memory_order_relaxed);
    return false;
}

UINT64 PlacedBufferReadback::DestinationSpan() const noexcept
{
    if (hostFootprint.Footprint.Height == 0u) {
        return 0ull;
    }
    return static_cast<UINT64>(hostFootprint.Footprint.Height - 1u) * titlePitch + rowBytes;
}

UINT64 PlacedBufferReadback::HostSpan() const noexcept
{
    if (hostFootprint.Footprint.Height == 0u) {
        return 0ull;
    }
    return static_cast<UINT64>(hostFootprint.Footprint.Height - 1u) *
        hostFootprint.Footprint.RowPitch + rowBytes;
}

HRESULT PreparePlacedBufferReadback(
    ID3D12Device& device,
    ScarlettResource& titleBuffer,
    ID3D12Resource& nativeDestination,
    ID3D12Resource& nativeSource,
    const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& destination,
    UINT dstX, UINT dstY, UINT dstZ,
    UINT sourceSubresource, const D3D12_BOX* sourceBox,
    PlacedBufferReadback& out) noexcept
{
    const auto& dst = destination.Footprint;
    PlacedReadbackFormatInfo dstFmtInfo{};
    if (!ClassifyPlacedReadbackFormat(dst.Format, dstFmtInfo) || dstFmtInfo.isTypeless) {
        return S_FALSE;
    }
    const UINT pixelBytes = dstFmtInfo.pixelBytes;

    const auto src = nativeSource.GetDesc();
    const auto nativeDst = nativeDestination.GetDesc();
    PlacedReadbackFormatInfo srcFmtInfo{};
    if (!ClassifyPlacedReadbackFormat(src.Format, srcFmtInfo) ||
        srcFmtInfo.family != dstFmtInfo.family ||
        (src.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
         src.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)) {
        return S_FALSE;
    }
    const UINT subresourcesPerPlane = static_cast<UINT>(src.MipLevels) * src.DepthOrArraySize;
    const UINT maxSubresources = subresourcesPerPlane * srcFmtInfo.planeCount;
    if (src.SampleDesc.Count != 1u || src.MipLevels == 0u ||
        subresourcesPerPlane == 0u || sourceSubresource >= maxSubresources ||
        nativeDst.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        dstZ != 0u || dst.Depth != 1u || dstX >= dst.Width || dstY >= dst.Height ||
        static_cast<UINT64>(dst.Width) * pixelBytes > dst.RowPitch) {
        return E_INVALIDARG;
    }
    const UINT planeSlice = sourceSubresource / subresourcesPerPlane;
    if (srcFmtInfo.planeCount > 1u) {
        if (dstFmtInfo.isPlaneView) {
            if (planeSlice != dstFmtInfo.requiredPlane) {
                return S_FALSE;
            }
        } else if (planeSlice != 0u) {
            return S_FALSE;
        }
    } else if (dstFmtInfo.isPlaneView) {
        return S_FALSE;
    }

    const UINT planeLocalSub = sourceSubresource % subresourcesPerPlane;
    const UINT mip = planeLocalSub % src.MipLevels;
    const auto width = static_cast<UINT>((std::max)(1ull, src.Width >> mip));
    const UINT height = (std::max)(1u, src.Height >> mip);
    const D3D12_BOX box = sourceBox ? *sourceBox : D3D12_BOX{0, 0, 0, width, height, 1};
    if (box.left >= box.right || box.top >= box.bottom ||
        box.right > width || box.bottom > height || box.front != 0u || box.back != 1u) {
        return E_INVALIDARG;
    }
    const UINT copyWidth = box.right - box.left;
    const UINT copyHeight = box.bottom - box.top;
    if (copyWidth > dst.Width - dstX || copyHeight > dst.Height - dstY) {
        return E_INVALIDARG;
    }
    const UINT64 copyRowBytes64 = static_cast<UINT64>(copyWidth) * pixelBytes;
    if (copyRowBytes64 == 0ull ||
        copyRowBytes64 > (std::numeric_limits<UINT>::max)() - D3D12_TEXTURE_DATA_PITCH_ALIGNMENT) {
        return E_INVALIDARG;
    }

    out.sourceBox = box;
    out.titlePitch = dst.RowPitch;
    out.rowBytes = static_cast<UINT>(copyRowBytes64);
    const UINT hostPitch = (out.rowBytes + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u) &
        ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u);
    out.hostFootprint = {0, {dst.Format, copyWidth, copyHeight, 1, hostPitch}};

    const UINT64 dstLimit = (std::min)({titleBuffer.ActiveCpuBytes(),
                                       titleBuffer.ScarlettDesc().Width, nativeDst.Width});
    const UINT64 firstByte = static_cast<UINT64>(dstY) * dst.RowPitch +
        static_cast<UINT64>(dstX) * pixelBytes;
    if (destination.Offset > dstLimit || firstByte > dstLimit - destination.Offset ||
        out.DestinationSpan() > dstLimit - destination.Offset - firstByte) {
        return E_INVALIDARG;
    }

    out.destinationOffset = destination.Offset + firstByte;
    out.titleBacking = titleBuffer.ActiveCpuAddress();
    if (!out.titleBacking) {
        return S_FALSE;
    }

    const bool nativeFootprintFits =
        destination.Offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT == 0u &&
        dst.RowPitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT == 0u &&
        static_cast<UINT64>(dst.Height - 1u) * dst.RowPitch +
            static_cast<UINT64>(dst.Width) * pixelBytes <= nativeDst.Width - destination.Offset;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = out.HostSpan();
    buffer.Height = 1u;
    buffer.DepthOrArraySize = 1u;
    buffer.MipLevels = 1u;
    buffer.SampleDesc.Count = 1u;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    heap.CreationNodeMask = 1u;
    heap.VisibleNodeMask = 1u;
    HRESULT hr = device.CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, IID_PPV_ARGS(out.readback.GetAddressOf()));
    if (FAILED(hr)) {
        return hr;
    }
    if (!nativeFootprintFits) {
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        hr = device.CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(out.scratch.GetAddressOf()));
        if (FAILED(hr)) {
            return hr;
        }
    }
    out.source = &nativeSource;
    out.destination = &nativeDestination;
    out.titleBuffer = &titleBuffer;
    return S_OK;
}

void RecordPlacedBufferReadback(
    ID3D12GraphicsCommandList& list,
    const PlacedBufferReadback& readback,
    const D3D12_TEXTURE_COPY_LOCATION& destination,
    UINT dstX, UINT dstY, UINT sourceSubresource) noexcept
{
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = readback.source.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = sourceSubresource;
    D3D12_TEXTURE_COPY_LOCATION staging{};
    staging.pResource = readback.readback.Get();
    staging.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    staging.PlacedFootprint = readback.hostFootprint;

    if (!readback.scratch) {
        list.CopyTextureRegion(&destination, dstX, dstY, 0, &src, &readback.sourceBox);
        list.CopyTextureRegion(&staging, 0, 0, 0, &src, &readback.sourceBox);
        return;
    }

    // Repack when the title pitch or offset cannot be expressed as a desktop
    // footprint. Keep the native destination coherent for GPU consumers.
    staging.pResource = readback.scratch.Get();
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {staging.pResource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
    list.ResourceBarrier(1, &barrier);
    list.CopyTextureRegion(&staging, 0, 0, 0, &src, &readback.sourceBox);
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    list.ResourceBarrier(1, &barrier);
    list.CopyBufferRegion(readback.readback.Get(), 0, staging.pResource, 0, readback.HostSpan());
    for (UINT row = 0; row < staging.PlacedFootprint.Footprint.Height; ++row) {
        list.CopyBufferRegion(
            readback.destination.Get(), readback.destinationOffset + static_cast<UINT64>(row) * readback.titlePitch,
            staging.pResource, static_cast<UINT64>(row) * staging.PlacedFootprint.Footprint.RowPitch,
            readback.rowBytes);
    }
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    list.ResourceBarrier(1, &barrier);
}

void PlacedBufferReadback::AppendPublicationRanges(std::vector<ReadbackPublicationRange>& out) const
{
    const UINT64 backing = reinterpret_cast<UINT_PTR>(titleBacking);
    const UINT64 span = DestinationSpan();
    if (!backing || !span || destinationOffset > UINTPTR_MAX - backing ||
        span > UINTPTR_MAX - backing - destinationOffset) return;
    UINT64 raw = backing + destinationOffset;
    UINT64 remaining = span;
    out.push_back({raw, raw + span});
    if (!resolvedCpuPages_) return;
    for (const auto& page : *resolvedCpuPages_) {
        const UINT64 resolved = page.cpuVa;
        if (!remaining) break;
        const UINT64 chunk = (std::min)(remaining, 0x10000ull - (raw & 0xffffull));
        if (resolved != raw && resolved && chunk <= UINTPTR_MAX - resolved)
            out.push_back({resolved, resolved + chunk});
        // Distinct mapped VAs can name the same section/PFN. VA-only hazard
        // tracking lets independent retire workers overwrite one another.
        AppendReadbackPhysicalRange(out, page.physicalPfn, resolved, chunk);
        raw += chunk;
        remaining -= chunk;
    }
}

HRESULT PlacedBufferReadback::Publish(WriteObserver observer, void* context) const noexcept
{
    auto* const proxy = ScarlettResource::TryFromResource(titleBuffer.Get());
    const auto backing = reinterpret_cast<UINT_PTR>(titleBacking);
    const bool rawArena = !proxy && rawArenaLease && rawArenaBackingBytes &&
        compareBeforeOffset != UINT64_MAX;
    const UINT64 backingBytes = proxy ? proxy->ActiveCpuBytes() :
        (rawArena ? rawArenaBackingBytes : 0ull);
    const UINT64 destSpan = DestinationSpan();
    const UINT64 hostSpan = HostSpan();
    const UINT64 mapOffset = hostFootprint.Offset;
    if ((!proxy && !rawArena) || !backing || !readback ||
        (proxy && proxy->ActiveCpuAddress() != titleBacking) ||
        destSpan == 0ull || hostSpan == 0ull ||
        destinationOffset > backingBytes || destSpan > backingBytes - destinationOffset ||
        destinationOffset > UINTPTR_MAX - backing ||
        destSpan > UINTPTR_MAX - backing - destinationOffset ||
        mapOffset > (std::numeric_limits<SIZE_T>::max)() ||
        hostSpan > (std::numeric_limits<SIZE_T>::max)() - mapOffset) {
        GlobalReadbackTelemetry().failed.fetch_add(1ull, std::memory_order_relaxed);
        return E_INVALIDARG;
    }
    // Global xmem mapping generation advances continuously during background streaming
    // of unrelated textures. Only drop this readback if this specific destination range
    // was actually unmapped, remapped to a different backing, or became non-writable.
    const UINT64 destRawStart = static_cast<UINT64>(backing) + destinationOffset;
    // VirtualProtect/VirtualFree outside xmem do not necessarily bump its
    // generation. Always validate the destination, even on the fast path.
    if (ScarlettReadOnlyPageGuard::IsEnabled()) {
        ScarlettReadOnlyPageGuard::SharedInstance().DisarmRange(destRawStart, destSpan);
    }
    if (!resolvedCpuPages_ ||
        !VerifyReadbackDestStillMappedWritable(destRawStart, destSpan, *resolvedCpuPages_)) {
        GlobalReadbackTelemetry().droppedRemap.fetch_add(1ull, std::memory_order_relaxed);
        return S_FALSE;
    }

    const auto stagingDesc = readback->GetDesc();
    if (stagingDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        mapOffset > stagingDesc.Width || hostSpan > stagingDesc.Width - mapOffset ||
        rowBytes > titlePitch || rowBytes > hostFootprint.Footprint.RowPitch) {
        GlobalReadbackTelemetry().failed.fetch_add(1ull, std::memory_order_relaxed);
        return E_INVALIDARG;
    }
    const bool differential = compareBeforeOffset != UINT64_MAX;
    if (differential && (hostFootprint.Footprint.Height != 1u || (rowBytes & 3u) != 0u ||
        compareBeforeOffset > mapOffset || hostSpan > mapOffset - compareBeforeOffset)) {
        GlobalReadbackTelemetry().failed.fetch_add(1ull, std::memory_order_relaxed);
        return E_INVALIDARG;
    }
    void* mapped = nullptr;
    const D3D12_RANGE readRange{static_cast<SIZE_T>(differential ? compareBeforeOffset : mapOffset),
        static_cast<SIZE_T>(mapOffset + hostSpan)};
    const HRESULT hr = readback->Map(0, &readRange, &mapped);
    if (FAILED(hr)) {
        GlobalReadbackTelemetry().failed.fetch_add(1ull, std::memory_order_relaxed);
        return hr;
    }
    const D3D12_RANGE noCpuWrites{0, 0};
    if (!mapped) {
        readback->Unmap(0, &noCpuWrites);
        GlobalReadbackTelemetry().failed.fetch_add(1ull, std::memory_order_relaxed);
        return E_POINTER;
    }

    const auto* const data = static_cast<const std::byte*>(mapped) + static_cast<size_t>(mapOffset);
    UINT64 copiedBytes = 0ull;
    const auto copyRun = [&](UINT64 raw, const std::byte* src, UINT64 remaining) noexcept {
        while (remaining > 0u) {
            const UINT64 chunk = (std::min)(remaining, 0x10000ull - (raw & 0xffffull));
            const UINT64 pageIndex = ((raw >> 16u) - (destRawStart >> 16u));
            const UINT64 pageStart = (std::max)(destRawStart, raw & ~0xffffull);
            if (pageIndex >= resolvedCpuPages_->size()) return false;
            const auto& saved = (*resolvedCpuPages_)[static_cast<size_t>(pageIndex)];
            const UINT64 expected = saved.cpuVa + (raw - pageStart);
            const UINT64 address = ResolveReadbackDestFirstPageCpuVa(raw, chunk);
            if (!address || address != expected) return false;
            if (saved.physicalPfn) {
                const auto api = mapped_identity::Resolve();
                const UINT64 pfn = saved.physicalPfn + ((raw >> 12u) - (pageStart >> 12u));
                if (!api.write || !api.write(raw, address, pfn, src, static_cast<SIZE_T>(chunk))) return false;
            } else {
                UINT64 pfn = 0;
                if (!CapturePhysicalIdentity(raw, address, chunk, pfn) || pfn ||
                    !uma_upload_detail::CopyUmaBytesGuarded(src,
                        reinterpret_cast<void*>(static_cast<UINT_PTR>(address)), static_cast<size_t>(chunk))) return false;
            }
            if (observer) observer(context, raw, src, static_cast<size_t>(chunk));
            copiedBytes += chunk;
            raw += chunk;
            src += chunk;
            remaining -= chunk;
        }
        return true;
    };
    bool copied = true;
    if (differential) {
        const auto* before = static_cast<const std::byte*>(mapped) + static_cast<size_t>(compareBeforeOffset);
        UINT pos = 0u;
        while (copied && pos < rowBytes) {
            if (std::memcmp(before + pos, data + pos, 4u) == 0) { pos += 4u; continue; }
            const UINT start = pos;
            do { pos += 4u; } while (pos < rowBytes && std::memcmp(before + pos, data + pos, 4u) != 0);
            copied = copyRun(destRawStart + start, data + start, pos - start);
        }
    } else {
        for (UINT row = 0; copied && row < hostFootprint.Footprint.Height; ++row) {
            copied = copyRun(destRawStart + static_cast<UINT64>(row) * titlePitch,
                data + static_cast<size_t>(row) * hostFootprint.Footprint.RowPitch, rowBytes);
        }
    }
    readback->Unmap(0, &noCpuWrites);
    if (copiedBytes && proxy) proxy->MarkCpuDirty();
    if (copied) {
        GlobalReadbackTelemetry().published.fetch_add(1ull, std::memory_order_relaxed);
        GlobalReadbackTelemetry().publishedBytes.fetch_add(copiedBytes, std::memory_order_relaxed);
    } else {
        GlobalReadbackTelemetry().failed.fetch_add(1ull, std::memory_order_relaxed);
    }
    return copied ? S_OK : HRESULT_FROM_WIN32(ERROR_NOACCESS);
}

} // namespace pc_compat
