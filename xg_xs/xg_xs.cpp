#include "../common/rdna2_layout_core.h"
#include "../debug_trace.h"
#include "rdna2_fast_transfer.h"
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <new>

namespace {
constexpr UINT MaxDimension = rdna2::kMaxTextureDimension;
constexpr UINT MaxArray = rdna2::kMaxTextureArrayOrDepth;
constexpr UINT LinearAlignment = rdna2::kLinearAlignment;
constexpr UINT DepthStencilBind = 0x40;
constexpr UINT ExplicitSwizzle = rdna2::kExplicitSwizzleFlag;

// Gen9 PC tools expose separate luma and chroma storage planes. P016 and
// NV11 use full-size chroma storage in XG, unlike conventional DXGI YUV planes.
constexpr bool isSubsampledVideoFormat(DXGI_FORMAT format) noexcept {
    return format == DXGI_FORMAT_NV12 || format == DXGI_FORMAT_P010;
}

constexpr bool isLinearVideoFormat(DXGI_FORMAT format) noexcept {
    return isSubsampledVideoFormat(format) || format == DXGI_FORMAT_P016 ||
           format == DXGI_FORMAT_NV11;
}

constexpr rdna2::Format describeXgPlane(DXGI_FORMAT format, UINT plane) noexcept {
    if (isLinearVideoFormat(format)) {
        const UINT componentBytes = (format == DXGI_FORMAT_NV12 || format == DXGI_FORMAT_NV11) ? 1u : 2u;
        return plane < 2u ? rdna2::Format{componentBytes * (plane + 1u), 1u} : rdna2::Format{};
    }
    return rdna2::describePlane(format, plane);
}

constexpr size_t kTexturePoolSlots = 16u;
struct TexturePoolSlot {
    std::atomic<void*> ptr{nullptr};
    uint8_t pad[64u - sizeof(std::atomic<void*>)]{};
};
static_assert(sizeof(TexturePoolSlot) == 64u);
TexturePoolSlot g_texturePool[kTexturePoolSlots]{};

struct TexturePoolCleanup {
    ~TexturePoolCleanup() noexcept {
        for (auto& slot : g_texturePool) {
            if (void* p = slot.ptr.exchange(nullptr, std::memory_order_acq_rel)) {
                ::operator delete(p);
            }
        }
    }
} g_texturePoolCleanup;

inline size_t texturePoolSlotIndex() noexcept {
    const DWORD tid = ::GetCurrentThreadId();
    return static_cast<size_t>((tid * 0x9E3779B1u) >> 28u) & (kTexturePoolSlots - 1u);
}

__declspec(noinline) bool copyBytesSafeSeh(void* dst, const void* src, SIZE_T bytes) noexcept {
    if (bytes == 0u) return true;
    if (!dst || !src) return false;
    const auto addr = reinterpret_cast<UINT_PTR>(src);
    constexpr UINT_PTR kMinValidPtr = static_cast<UINT_PTR>(0x10000u);
    constexpr UINT_PTR kMaxPtr = ~static_cast<UINT_PTR>(0);
    if (addr < kMinValidPtr || bytes > kMaxPtr - addr) return false;
    __try {
        std::memcpy(dst, src, bytes);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool shouldEmitFirst8OrPowerOf2(uint64_t count) noexcept {
    return (count <= 8u) || ((count & (count - 1u)) == 0u);
}

HRESULT traceFactory(const XG_RESOURCE_DESC* desc, IXGTextureAddressComputer** out,
                     IXGTextureAddressComputer* computer, HRESULT hr, const char* reason) {
    using pc_compat::Trace;
    if (!pc_compat::TraceEnabled()) return hr;
    if (SUCCEEDED(hr)) {
        static std::atomic<uint64_t> successTraceCount{0};
        const uint64_t sampleIndex = successTraceCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (!shouldEmitFirst8OrPowerOf2(sampleIndex)) {
            return hr;
        }
    }
    DWORD words[sizeof(XG_RESOURCE_DESC) / sizeof(DWORD)]{};
    if (desc && copyBytesSafeSeh(words, desc, sizeof(words))) {
        Trace("[pc_compat] XGCreateTextureComputer hr=%08lX reason=%s desc=%p out=%p computer=%p "
              "words=%08lX %08lX %08lX %08lX %08lX %08lX %08lX %08lX %08lX %08lX %08lX %08lX %08lX %08lX",
              static_cast<DWORD>(hr), reason, desc, out, computer, words[0], words[1], words[2], words[3],
              words[4], words[5], words[6], words[7], words[8], words[9], words[10], words[11], words[12], words[13]);
    } else {
        Trace("[pc_compat] XGCreateTextureComputer hr=%08lX reason=%s desc=%p out=%p computer=%p descriptor=%s",
              static_cast<DWORD>(hr), reason, desc, out, computer, desc ? "unreadable" : "null");
    }
    return hr;
}

constexpr XG_PLANE_USAGE planeUsageFor(DXGI_FORMAT format, UINT planeIndex) noexcept {
    const UINT raw = static_cast<UINT>(format);
    if (raw >= 118u && raw <= 120u) {
        return (planeIndex == 0u) ? XG_PLANE_USAGE_DEPTH : XG_PLANE_USAGE_STENCIL;
    }
    switch (format) {
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_D16_UNORM:
        return (planeIndex == 0u) ? XG_PLANE_USAGE_DEPTH : XG_PLANE_USAGE_UNUSED;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
        return (planeIndex == 0u) ? XG_PLANE_USAGE_DEPTH : XG_PLANE_USAGE_STENCIL;
    case DXGI_FORMAT_NV12:
    case DXGI_FORMAT_P010:
    case DXGI_FORMAT_P016:
    case DXGI_FORMAT_NV11:
        return (planeIndex == 0u) ? XG_PLANE_USAGE_LUMA : XG_PLANE_USAGE_CHROMA;
    default:
        return (planeIndex == 0u) ? XG_PLANE_USAGE_DEFAULT : XG_PLANE_USAGE_UNUSED;
    }
}

XG_SWIZZLE_MODE suggest(const XG_RESOURCE_DESC& desc, rdna2::Format format,
                        UINT flags = XG_SUGGEST_SWIZZLE_MODE_FLAG_NONE) {
    if (!format.bytes || !desc.Width || !desc.Height ||
        desc.Width > MaxDimension || desc.Height > MaxDimension ||
        !desc.ArraySize || desc.ArraySize > MaxArray ||
        desc.SampleCount != 1u || (desc.BindFlags & DepthStencilBind)) {
        return XG_SWIZZLE_MODE_LINEAR;
    }

    const bool optimizeMemory = (flags == XG_SUGGEST_SWIZZLE_MODE_FLAG_OPTIMIZE_FOR_MEMORY_FOOTPRINT);
    const bool isTiledLayout =
        (desc.EncodedSwizzle == XG_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE ||
         desc.EncodedSwizzle == XG_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE);

    if (desc.Dimension == XG_RESOURCE_DIMENSION_TEXTURE3D) {
        if (isTiledLayout) {
            return XG_SWIZZLE_MODE_64KB_S;
        }
        const auto elementsWide = (desc.Width + format.texels - 1u) / format.texels;
        const auto elementsHigh = (desc.Height + format.texels - 1u) / format.texels;
        const auto bytes = elementsWide * elementsHigh * desc.ArraySize * format.bytes;
        if (optimizeMemory) {
            if (bytes >= 262144u) return XG_SWIZZLE_MODE_64KB_S;
            if (bytes >= 4096u) return XG_SWIZZLE_MODE_4KB_S;
            if (bytes >= 256u) return XG_SWIZZLE_MODE_256B_S;
            return XG_SWIZZLE_MODE_LINEAR;
        }
        if (bytes >= 65536u) return XG_SWIZZLE_MODE_64KB_S;
        if (bytes >= 4096u) return XG_SWIZZLE_MODE_4KB_S;
        return XG_SWIZZLE_MODE_LINEAR;
    }

    if (desc.Dimension != XG_RESOURCE_DIMENSION_TEXTURE2D) {
        return XG_SWIZZLE_MODE_LINEAR;
    }

    const bool depthStencil =
        ((desc.BindFlags & XG12_RESOURCE_MISC_ALLOW_DEPTH_STENCIL) != 0u) || rdna2::isDepthFormat(desc.Format);
    if (isTiledLayout) {
        // A D32 format alone does not request depth-target layout: the SDK
        // uses ordinary 64KB_D for D32 reserved textures without depth flags.
        const bool depthTarget = depthStencil && (desc.Format != DXGI_FORMAT_D32_FLOAT ||
            (desc.BindFlags & XG12_RESOURCE_MISC_ALLOW_DEPTH_STENCIL));
        if (depthTarget) return XG_SWIZZLE_MODE_64KB_Z;
        return (desc.EncodedSwizzle == XG_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE)
            ? XG_SWIZZLE_MODE_64KB_S
            : XG_SWIZZLE_MODE_64KB_D;
    }

    const auto elementsWide = (desc.Width + format.texels - 1u) / format.texels;
    const auto elementsHigh = (desc.Height + format.texels - 1u) / format.texels;
    const auto bytes = elementsWide * elementsHigh * format.bytes;
    if (depthStencil) {
        if (optimizeMemory) {
            return (bytes >= 262144u) ? XG_SWIZZLE_MODE_64KB_Z : XG_SWIZZLE_MODE_4KB_Z;
        }
        return (bytes >= 65536u) ? XG_SWIZZLE_MODE_64KB_Z : XG_SWIZZLE_MODE_4KB_Z;
    }
    if (optimizeMemory) {
        if (bytes >= 262144u) return XG_SWIZZLE_MODE_64KB_D;
        if (bytes >= 4096u || format.texels > 1u) return XG_SWIZZLE_MODE_4KB_S;
        if (bytes >= 256u) return XG_SWIZZLE_MODE_256B_D;
        return XG_SWIZZLE_MODE_LINEAR;
    }
    if (bytes >= 65536u) return XG_SWIZZLE_MODE_64KB_D;
    if (bytes >= 4096u || format.texels > 1u) return XG_SWIZZLE_MODE_4KB_S;
    return XG_SWIZZLE_MODE_LINEAR;
}
class Texture final : public IXGTextureAddressComputer {
public:
    struct PlaneState {
        rdna2::Format format{};
        UINT bpeShift{};
        UINT bpeMask{};
        const rdna2::FastPattern2D* fast2d{};
        const rdna2::FastPattern3D* fast3d{};
        const rdna2::Pattern* pattern{};
        const rdna2::Pattern3D* pattern3d{};
        UINT baseAlignmentBytes{};
        UINT tail{};
        UINT mipTailX[XG_MAX_MIPS]{};
        UINT mipTailY[XG_MAX_MIPS]{};
        UINT mipTilesX[XG_MAX_MIPS]{};
        UINT mipTilesY[XG_MAX_MIPS]{};
        // Geometry alone does not authorize texture reads/writes.
        rdna2::SwizzleAddressKind addressKind{rdna2::SwizzleAddressKind::Unavailable};
        const rdna2::XorEquation* xorEq{};
        rdna2::XorInverse xorInv{};
        XG_PLANE_LAYOUT layout{};
    };

    static void* operator new(size_t size, const std::nothrow_t&) noexcept {
        if (size == sizeof(Texture)) {
            const size_t idx = texturePoolSlotIndex();
            if (void* reused = g_texturePool[idx].ptr.exchange(nullptr, std::memory_order_acquire)) {
                return reused;
            }
        }
        return ::operator new(size, std::nothrow);
    }

    static void operator delete(void* ptr) noexcept {
        if (!ptr) return;
        const size_t idx = texturePoolSlotIndex();
        void* expected = nullptr;
        if (g_texturePool[idx].ptr.compare_exchange_strong(
                expected, ptr, std::memory_order_release, std::memory_order_relaxed)) {
            return;
        }
        ::operator delete(ptr);
    }

    static void operator delete(void* ptr, const std::nothrow_t&) noexcept {
        Texture::operator delete(ptr);
    }

    Texture(const XG_TEXTURE2D_DESC& desc, rdna2::Format format0, bool volume,
            XG_RESOURCE_DIMENSION dimension, bool tiledResource,
            const rdna2::SwizzlePlan& plan0, const rdna2::SwizzlePlan* plan1) noexcept
        : slices_(volume ? 1u : desc.ArraySize),
          volume_(volume),
          dimension_(dimension),
          format_(desc.Format),
          swizzleMode_(desc.SwizzleMode),
          tiledResource_(tiledResource),
          mipLevels_(desc.MipLevels),
          planesCount_(volume ? 1u : (isLinearVideoFormat(desc.Format) ? 2u : rdna2::planeCount(desc.Format))) {
        for (UINT level = 0; level < desc.MipLevels; ++level) {
            mipDepth_[level] = volume_ ? (std::max)(1u, desc.ArraySize >> level) : slices_;
        }
        initPlane(planes_[0], 0u, desc, format0, plan0, 0u);
        baseAlignmentBytes_ = planes_[0].baseAlignmentBytes;
        sizeBytes_ = planes_[0].layout.SizeBytes;
        if (planesCount_ == 2u && plan1) {
            const rdna2::Format format1 = describeXgPlane(desc.Format, 1u);
            const size_t plane1BaseAlign = plan1->baseAlignmentBytes;
            const size_t plane1Offset = rdna2::align(planes_[0].layout.SizeBytes, plane1BaseAlign);
            auto plane1Desc = desc;
            if (isSubsampledVideoFormat(desc.Format)) {
                plane1Desc.Width /= 2u;
                plane1Desc.Height /= 2u;
            }
            initPlane(planes_[1], 1u, plane1Desc, format1, *plan1, plane1Offset);
            sizeBytes_ = plane1Offset + planes_[1].layout.SizeBytes;
        }
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return references_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG remaining = references_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (!remaining) delete this;
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE GetResourceLayout(XG_RESOURCE_LAYOUT* out) override {
        if (!out) return E_POINTER;
        out->SizeBytes = sizeBytes_;
        out->BaseAlignmentBytes = baseAlignmentBytes_;
        out->MipLevels = mipLevels_;
        out->Planes = planesCount_;
        for (UINT p = 0u; p < planesCount_; ++p) {
            out->Plane[p] = planes_[p].layout;
        }
        if (planesCount_ < 4u) {
            std::memset(&out->Plane[planesCount_], 0, (4u - planesCount_) * sizeof(XG_PLANE_LAYOUT));
        }
        out->Dimension = dimension_;
        return S_OK;
    }
    UINT64 STDMETHODCALLTYPE GetResourceSizeBytes() override { return sizeBytes_; }
    UINT64 STDMETHODCALLTYPE GetResourceBaseAlignmentBytes() override { return baseAlignmentBytes_; }

    UINT64 STDMETHODCALLTYPE GetMipLevelOffsetBytes(UINT32 plane, UINT32 mip) override {
        if (plane >= planesCount_ || mip >= mipLevels_) return XG_INVALID_OFFSET;
        const auto& ps = planes_[plane];
        const auto& info = ps.layout.MipLayout[mip];
        // Thick 3D packed mips expose their shared tail base. Individual
        // voxel addresses still include the tail's X/Y coordinates.
        return ps.layout.BaseOffsetBytes + info.OffsetBytes;
    }

    UINT64 STDMETHODCALLTYPE GetTexelElementOffsetBytes(
        UINT32 plane, UINT32 mip, UINT64 x, UINT32 y, UINT32 slice, UINT32 sample, UINT32* bitPosition) override {
        if (plane >= planesCount_ || sample || mip >= mipLevels_) return XG_INVALID_OFFSET;
        const auto& ps = planes_[plane];
        const auto& info = ps.layout.MipLayout[mip];
        if (slice >= mipDepth_[mip] || x >= info.WidthElements || y >= info.HeightElements) return XG_INVALID_OFFSET;
        if (bitPosition) *bitPosition = 0;
        const UINT x32 = static_cast<UINT>(x);
        if (ps.addressKind == rdna2::SwizzleAddressKind::Unavailable) return XG_INVALID_OFFSET;
        if (ps.addressKind == rdna2::SwizzleAddressKind::Xor) return xorOffset(ps, mip, x32, y, slice);
        if (ps.fast3d) {
            const UINT slab = slice / ps.fast3d->tileD;
            const UINT lz = slice % ps.fast3d->tileD;
            const size_t base = ps.layout.BaseOffsetBytes + size_t(slab) * ps.layout.SliceSizeBytes;
            if (info.IsMipTail != 0u) {
                return base + ps.fast3d->encodeByte(x32 + ps.mipTailX[mip], y + ps.mipTailY[mip], lz);
            }
            return base + info.OffsetBytes + offsetWithinMip3D(ps, mip, x32, y, lz);
        }
        const auto stride = ps.layout.SliceSizeBytes;
        const auto base = ps.layout.BaseOffsetBytes + size_t(slice) * stride;
        if (ps.fast2d && info.IsMipTail != 0u) {
            return base + ps.fast2d->encodeByte(x32 + ps.mipTailX[mip], y + ps.mipTailY[mip]);
        }
        return base + info.OffsetBytes + offsetWithinMip(ps, mip, info, x32, y);
    }

    HRESULT STDMETHODCALLTYPE GetTexelCoordinate(
        UINT64 offset, UINT32* planeOut, UINT32* mipOut, UINT64* xOut,
        UINT32* yOut, UINT32* sliceOut, UINT32* sampleOut) override {
        const auto writeResult = [&](UINT32 planeVal, UINT32 mipVal, UINT64 xVal,
                                     UINT32 yVal, UINT32 sliceVal) noexcept {
            if (planeOut) *planeOut = planeVal;
            if (mipOut) *mipOut = mipVal;
            if (xOut) *xOut = xVal;
            if (yOut) *yOut = yVal;
            if (sliceOut) *sliceOut = sliceVal;
            if (sampleOut) *sampleOut = 0u;
        };
        UINT32 planeIdx = 0u;
        const PlaneState* targetPlane = &planes_[0];
        size_t relOffset = offset;
        if (planesCount_ == 2u && offset >= planes_[1].layout.BaseOffsetBytes) {
            planeIdx = 1u;
            targetPlane = &planes_[1];
            relOffset = offset - planes_[1].layout.BaseOffsetBytes;
        }
        const auto& ps = *targetPlane;
        if (offset >= sizeBytes_ || relOffset >= ps.layout.SizeBytes || (relOffset & ps.bpeMask) != 0u) {
            return E_INVALIDARG;
        }
        const auto stride = ps.layout.SliceSizeBytes;
        const size_t arraySlice = (stride == 0u || (!volume_ && slices_ == 1u)) ? 0u : (relOffset / stride);
        const size_t withinSlice = (stride == 0u || (!volume_ && slices_ == 1u)) ? relOffset : (relOffset - arraySlice * stride);

        if (ps.addressKind == rdna2::SwizzleAddressKind::Unavailable) return E_NOTIMPL;
        if (ps.addressKind == rdna2::SwizzleAddressKind::Xor) {
            const UINT sx = ps.xorInv.xBits, sy = ps.xorInv.yBits, sz = ps.xorInv.zBits;
            const UINT mask = ps.baseAlignmentBytes - 1u;
            for (UINT level=0; level<mipLevels_; ++level) {
                const auto& info=ps.layout.MipLayout[level];
                const bool tail=info.IsMipTail!=0u;
                const size_t start=tail?0u:info.OffsetBytes;
                const size_t bytes=tail?ps.baseAlignmentBytes:info.Slice2DSizeBytes*(size_t(1u)<<sz);
                if (withinSlice<start || withinSlice-start>=bytes) continue;
                const size_t rel=withinSlice-start;
                const size_t tile=rel/ps.baseAlignmentBytes;
                const UINT ox=tail?0u:static_cast<UINT>(tile%ps.mipTilesX[level])<<sx;
                const UINT oy=tail?0u:static_cast<UINT>(tile/ps.mipTilesX[level])<<sy;
                const UINT oz=static_cast<UINT>(arraySlice)<<sz;
                const UINT inner=static_cast<UINT>(rel)&mask;
                const UINT packed=ps.xorInv.decodePacked(inner^ps.xorEq->encode(ox,oy,oz),ps.bpeShift);
                const UINT tx=ox+(packed&((1u<<sx)-1u));
                const UINT ty=oy+((packed>>sx)&((1u<<sy)-1u));
                const UINT tz=oz+(packed>>(sx+sy));
                const UINT tailX=tail?ps.mipTailX[level]:0u, tailY=tail?ps.mipTailY[level]:0u;
                if (tx<tailX || ty<tailY || tx-tailX>=info.WidthElements ||
                    ty-tailY>=info.HeightElements || tz>=mipDepth_[level]) continue;
                if (xorOffset(ps,level,tx-tailX,ty-tailY,tz)!=offset) continue;
                writeResult(planeIdx,level,tx-tailX,ty-tailY,tz); return S_OK;
            }
            return E_INVALIDARG;
        }
        if (ps.fast3d) {
            const auto& p3 = *ps.fast3d;
            const UINT baseZ = static_cast<UINT>(arraySlice) * p3.tileD;
            if (ps.tail < mipLevels_ && withinSlice < ps.baseAlignmentBytes) {
                const UINT elemInTile = static_cast<UINT>((withinSlice & p3.tileBytesMask) >> ps.bpeShift);
                UINT tx = 0u, ty = 0u, lz = 0u;
                p3.decodeFast(elemInTile, tx, ty, lz);
                const UINT elementZ = baseZ + lz;
                for (UINT level = ps.tail; level < mipLevels_; ++level) {
                    const auto& info = ps.layout.MipLayout[level];
                    if (tx >= ps.mipTailX[level] && ty >= ps.mipTailY[level]) {
                        const UINT elementX = tx - ps.mipTailX[level];
                        const UINT elementY = ty - ps.mipTailY[level];
                        if (elementX < info.WidthElements && elementY < info.HeightElements &&
                            elementZ < mipDepth_[level]) {
                            writeResult(planeIdx, level, elementX, elementY, elementZ);
                            return S_OK;
                        }
                    }
                }
                return E_INVALIDARG;
            }
            for (UINT level = 0u; level < ps.tail; ++level) {
                const auto& info = ps.layout.MipLayout[level];
                const size_t mipSlabBytes = info.Slice2DSizeBytes * p3.tileD;
                if (withinSlice < info.OffsetBytes || withinSlice >= info.OffsetBytes + mipSlabBytes) continue;
                const size_t withinMip = withinSlice - info.OffsetBytes;
                const UINT elemInTile = static_cast<UINT>((withinMip & p3.tileBytesMask) >> ps.bpeShift);
                UINT elementX = 0u, elementY = 0u, lz = 0u;
                p3.decodeFast(elemInTile, elementX, elementY, lz);
                const size_t tilesX = ps.mipTilesX[level];
                const size_t tile = withinMip >> p3.tileBytesShift;
                const size_t ty = tile / tilesX;
                const size_t tx = tile - ty * tilesX;
                elementX += static_cast<UINT>(tx) << p3.xShift;
                elementY += static_cast<UINT>(ty) << p3.yShift;
                const UINT elementZ = baseZ + lz;
                if (elementX >= info.WidthElements || elementY >= info.HeightElements ||
                    elementZ >= mipDepth_[level]) {
                    return E_INVALIDARG;
                }
                writeResult(planeIdx, level, elementX, elementY, elementZ);
                return S_OK;
            }
            return E_INVALIDARG;
        }

        for (UINT level = 0; level < mipLevels_; ++level) {
            const auto& info = ps.layout.MipLayout[level];
            const auto mipBytes = info.Slice2DSizeBytes;
            if (volume_ && arraySlice >= mipDepth_[level]) continue;
            if (withinSlice < info.OffsetBytes || withinSlice >= info.OffsetBytes + mipBytes) continue;
            if (ps.fast2d && info.IsMipTail != 0u) {
                const auto& p2 = *ps.fast2d;
                const UINT elemInTile = static_cast<UINT>((withinSlice & p2.tileBytesMask) >> ps.bpeShift);
                UINT tileX = 0u, tileY = 0u;
                p2.decodeFast(elemInTile, tileX, tileY);
                if (tileX < ps.mipTailX[level] || tileY < ps.mipTailY[level]) {
                    return E_INVALIDARG;
                }
                const UINT elementX = tileX - ps.mipTailX[level];
                const UINT elementY = tileY - ps.mipTailY[level];
                if (elementX >= info.WidthElements || elementY >= info.HeightElements) {
                    continue;
                }
                writeResult(planeIdx, level, elementX, elementY, static_cast<UINT>(arraySlice));
                return S_OK;
            }
            const auto withinMip = withinSlice - info.OffsetBytes;
            const size_t within2d = withinMip;
            UINT elementX = 0u, elementY = 0u;
            if (ps.fast2d) {
                const auto& p2 = *ps.fast2d;
                const UINT elemInTile = static_cast<UINT>((within2d & p2.tileBytesMask) >> ps.bpeShift);
                p2.decodeFast(elemInTile, elementX, elementY);
                const size_t tilesPerRow = ps.mipTilesX[level];
                const size_t tile = within2d >> p2.tileBytesShift;
                const size_t ty = tile / tilesPerRow;
                const size_t tx = tile - ty * tilesPerRow;
                elementX += static_cast<UINT>(tx) << p2.xShift;
                elementY += static_cast<UINT>(ty) << p2.yShift;
            } else {
                const size_t index = within2d >> ps.bpeShift;
                elementX = static_cast<UINT>(index % info.PaddedWidthElements);
                elementY = static_cast<UINT>(index / info.PaddedWidthElements);
            }
            if (elementX >= info.WidthElements || elementY >= info.HeightElements) return E_INVALIDARG;
            writeResult(planeIdx, level, elementX, elementY, static_cast<UINT>(arraySlice));
            return S_OK;
        }
        return E_INVALIDARG;
    }

    HRESULT STDMETHODCALLTYPE CopyIntoSubresource(
        void* tiled, UINT32 plane, UINT32 subresource, const void* linear, UINT32 rowPitch, UINT32 slicePitch) override {
        return copy<true>(tiled, linear, plane, subresource, rowPitch, slicePitch);
    }

    HRESULT STDMETHODCALLTYPE CopyFromSubresource(
        void* linear, UINT32 plane, UINT32 subresource, UINT32 sample, const void* tiled, UINT32 rowPitch, UINT32 slicePitch) override {
        return copy<false>(linear, tiled, plane, subresource, rowPitch, slicePitch, sample);
    }

    HRESULT STDMETHODCALLTYPE GetResourceTiling(
        UINT32* tileCount, XG_PACKED_MIP_DESC* packedOut, XG_TILE_SHAPE* shapeOut,
        UINT32* rangeCount, UINT32 firstRange, XG_SUBRESOURCE_TILING* rangesOut) override {
        constexpr size_t kTileBytes = 65536u;
        const auto& ps = planes_[0];

        if (tileCount) *tileCount = 0u;
        if (packedOut) *packedOut = {};
        if (shapeOut) *shapeOut = {};

        const bool is64k2D = (!volume_ && ps.pattern && ps.baseAlignmentBytes == kTileBytes);
        const bool is64k3D = (volume_ && ps.pattern3d && ps.baseAlignmentBytes == kTileBytes);
        if (!is64k2D && !is64k3D) {
            if (rangeCount) *rangeCount = 0u;
            return E_INVALIDARG;
        }

        const UINT totalSubresources = mipLevels_ * slices_;
        const UINT tilesPerSlice = static_cast<UINT>(ps.layout.SliceSizeBytes / kTileBytes);
        const UINT totalTiles = is64k3D
            ? static_cast<UINT>(ps.layout.SizeBytes / kTileBytes)
            : (tilesPerSlice * slices_);
        if (tileCount) *tileCount = totalTiles;

        const UINT numStandardMips = ps.tail;
        const UINT numPackedMips = mipLevels_ - numStandardMips;
        if (packedOut) {
            packedOut->NumStandardMips = static_cast<uint8_t>(numStandardMips);
            packedOut->NumPackedMips = static_cast<uint8_t>(numPackedMips);
            packedOut->Reserved = 0u;
            packedOut->NumTilesForPackedMips = (numPackedMips > 0u)
                ? (is64k3D ? static_cast<UINT>(ps.layout.SizeBytes / ps.layout.SliceSizeBytes) : 1u)
                : 0u;
            packedOut->StartTileIndexInOverallResource = 0u;
        }
        if (shapeOut) {
            if (is64k3D) {
                shapeOut->WidthInTexels = ps.pattern3d->width() * ps.format.texels;
                shapeOut->HeightInTexels = ps.pattern3d->height() * ps.format.texels;
                shapeOut->DepthInTexels = ps.pattern3d->depth();
            } else {
                shapeOut->WidthInTexels = ps.pattern->pitchWidth * ps.format.texels;
                shapeOut->HeightInTexels = ps.pattern->pitchHeight * ps.format.texels;
                shapeOut->DepthInTexels = 1u;
            }
        }

        if (rangeCount) {
            const UINT avail = (firstRange < totalSubresources) ? (totalSubresources - firstRange) : 0u;
            // Gen9 XG uses the requested subresource window, leaves packed
            // mip positions untouched and counts only the standard mip writes.
            const UINT requested = rangesOut ? (std::min)(*rangeCount, avail) : 0u;
            *rangeCount = 0u;
            if (rangesOut) {
                for (UINT i = 0u; i < requested; ++i) {
                    const UINT sub = firstRange + i;
                    const UINT slice = sub / mipLevels_;
                    const UINT mipIdx = sub % mipLevels_;
                    if (mipIdx >= numStandardMips) continue;
                    auto& out = rangesOut[i];
                    ++*rangeCount;
                    const auto& mip = ps.layout.MipLayout[mipIdx];
                    if (is64k3D) {
                        out.WidthInTiles = mip.PaddedWidthElements / ps.pattern3d->width();
                        out.HeightInTiles = static_cast<uint16_t>(mip.PaddedHeightElements / ps.pattern3d->height());
                        out.DepthInTiles = static_cast<uint16_t>(mip.PaddedDepthOrArraySize / ps.pattern3d->depth());
                        out.StartTileIndexInOverallResource = static_cast<UINT>(mip.OffsetBytes / kTileBytes);
                    } else {
                        out.WidthInTiles = mip.PaddedWidthElements / ps.pattern->pitchWidth;
                        out.HeightInTiles = static_cast<uint16_t>(mip.PaddedHeightElements / ps.pattern->pitchHeight);
                        out.DepthInTiles = 1u;
                        out.StartTileIndexInOverallResource =
                            static_cast<UINT>(slice * tilesPerSlice + mip.OffsetBytes / kTileBytes);
                    }
                }
            }
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetTextureViewDescriptor(
        UINT32 planeIndex, XG_DESCRIPTOR_TEXTURE_VIEW* descriptor) override {
        if (!descriptor) return E_POINTER;
        *descriptor = {};
        if (planeIndex >= planesCount_) return E_INVALIDARG;
        // Only generate the Gen9 descriptor encodings verified against the
        // PC tools DLL. The base address is intentionally zero: XG returns
        // a view template, not a descriptor for an allocated resource.
        if (dimension_ == XG_RESOURCE_DIMENSION_TEXTURE1D && swizzleMode_ != XG_SWIZZLE_MODE_LINEAR) return E_NOTIMPL;
        const bool verifiedXor = planes_[planeIndex].xorEq != nullptr ||
            (volume_ && swizzleMode_ == XG_SWIZZLE_MODE_64KB_D_X && planes_[planeIndex].format.bytes >= 8u);
        if (volume_ && !verifiedXor && swizzleMode_ != XG_SWIZZLE_MODE_LINEAR && swizzleMode_ != XG_SWIZZLE_MODE_4KB_S &&
            swizzleMode_ != XG_SWIZZLE_MODE_64KB_S) return E_NOTIMPL;
        switch (swizzleMode_) {
        case XG_SWIZZLE_MODE_LINEAR: case XG_SWIZZLE_MODE_256B_S:
        case XG_SWIZZLE_MODE_4KB_S: case XG_SWIZZLE_MODE_4KB_D:
        case XG_SWIZZLE_MODE_64KB_S: case XG_SWIZZLE_MODE_64KB_D: break;
        default: if (!verifiedXor) return E_NOTIMPL; break;
        }
        UINT formatBits = 0u, selectors = 0x204u;
        if (isLinearVideoFormat(format_)) {
            const bool wide = format_ == DXGI_FORMAT_P010 || format_ == DXGI_FORMAT_P016;
            formatBits = planeIndex == 0u ? (wide ? 0x00700000u : 0x00100000u)
                                          : (wide ? 0x01700000u : 0x00E00000u);
            selectors = planeIndex == 0u ? 0x204u : 0x22Cu;
        } else {
            // Gen9 combined format and destination-select encodings, verified
            // with the PC tools for both linear and explicit tiled layouts.
            switch (format_) {
            case DXGI_FORMAT_R8_UNORM: formatBits = 0x00100000u; break;
            case DXGI_FORMAT_R8G8_UNORM: formatBits = 0x00E00000u; selectors = 0x22Cu; break;
            case DXGI_FORMAT_R16_FLOAT: formatBits = 0x00D00000u; break;
            case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_D32_FLOAT: formatBits = 0x01600000u; break;
            case DXGI_FORMAT_R8G8B8A8_UNORM: formatBits = 0x03800000u; selectors = 0xFACu; break;
            case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: formatBits = 0x08200000u; selectors = 0xFACu; break;
            case DXGI_FORMAT_B8G8R8A8_UNORM: formatBits = 0x03800000u; selectors = 0xF2Eu; break;
            case DXGI_FORMAT_R16G16B16A16_FLOAT: formatBits = 0x04700000u; selectors = 0xFACu; break;
            case DXGI_FORMAT_BC1_UNORM: formatBits = 0x0A900000u; selectors = 0xFACu; break;
            case DXGI_FORMAT_BC3_UNORM: formatBits = 0x0AD00000u; selectors = 0xFACu; break;
            case DXGI_FORMAT_BC4_UNORM: formatBits = 0x0AF00000u; break;
            case DXGI_FORMAT_BC5_UNORM: formatBits = 0x0B100000u; selectors = 0x22Cu; break;
            case DXGI_FORMAT_BC6H_UF16: formatBits = 0x0B300000u; selectors = 0x3ACu; break;
            case DXGI_FORMAT_BC7_UNORM: formatBits = 0x0B500000u; selectors = 0xFACu; break;
            case DXGI_FORMAT_D24_UNORM_S8_UINT: formatBits = planeIndex ? 0x00500000u : 0x08D00000u; break;
            case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_UINT:
                formatBits = 0x04B00000u; selectors = 0xFACu; break;
            case DXGI_FORMAT_R32G32B32A32_FLOAT:
                formatBits = 0x04D00000u; selectors = 0xFACu; break;
            case DXGI_FORMAT_R32G32B32A32_SINT:
                formatBits = 0x04C00000u; selectors = 0xFACu; break;
            case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_UINT:
                formatBits = 0x04500000u; selectors = 0xFACu; break;
            case DXGI_FORMAT_R16G16B16A16_UNORM:
                formatBits = 0x04100000u; selectors = 0xFACu; break;
            case DXGI_FORMAT_R16G16B16A16_SNORM:
                formatBits = 0x04200000u; selectors = 0xFACu; break;
            case DXGI_FORMAT_R16G16B16A16_SINT:
                formatBits = 0x04600000u; selectors = 0xFACu; break;
            case DXGI_FORMAT_R32G32_TYPELESS: case DXGI_FORMAT_R32G32_UINT:
                formatBits = 0x03E00000u; selectors = 0x22Cu; break;
            case DXGI_FORMAT_R32G32_FLOAT:
                formatBits = 0x04000000u; selectors = 0x22Cu; break;
            case DXGI_FORMAT_R32G32_SINT:
                formatBits = 0x03F00000u; selectors = 0x22Cu; break;
            case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UINT:
                formatBits = 0x03600000u; selectors = 0xFACu; break;
            case DXGI_FORMAT_R10G10B10A2_UNORM:
                formatBits = 0x03200000u; selectors = 0xFACu; break;
            case DXGI_FORMAT_R11G11B10_FLOAT:
                formatBits = 0x02400000u; selectors = 0x3ACu; break;
            case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UINT:
                formatBits = 0x03C00000u; selectors = 0xFACu; break;
            case DXGI_FORMAT_R8G8B8A8_SNORM:
                formatBits = 0x03900000u; selectors = 0xFACu; break;
            case DXGI_FORMAT_R8G8B8A8_SINT:
                formatBits = 0x03D00000u; selectors = 0xFACu; break;
            case DXGI_FORMAT_R16G16_TYPELESS: case DXGI_FORMAT_R16G16_UINT:
                formatBits = 0x01B00000u; selectors = 0x22Cu; break;
            case DXGI_FORMAT_R16G16_FLOAT:
                formatBits = 0x01D00000u; selectors = 0x22Cu; break;
            case DXGI_FORMAT_R16G16_UNORM:
                formatBits = 0x01700000u; selectors = 0x22Cu; break;
            case DXGI_FORMAT_R16G16_SNORM:
                formatBits = 0x01800000u; selectors = 0x22Cu; break;
            case DXGI_FORMAT_R16G16_SINT:
                formatBits = 0x01C00000u; selectors = 0x22Cu; break;
            case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_R32_UINT:
                formatBits = 0x01400000u; selectors = 0x204u; break;
            case DXGI_FORMAT_R32_SINT:
                formatBits = 0x01500000u; selectors = 0x204u; break;
            case DXGI_FORMAT_R8G8_TYPELESS: case DXGI_FORMAT_R8G8_UINT:
                formatBits = 0x01200000u; selectors = 0x22Cu; break;
            case DXGI_FORMAT_R8G8_SNORM:
                formatBits = 0x00F00000u; selectors = 0x22Cu; break;
            case DXGI_FORMAT_R8G8_SINT:
                formatBits = 0x01300000u; selectors = 0x22Cu; break;
            case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_R16_UINT:
                formatBits = 0x00B00000u; selectors = 0x204u; break;
            case DXGI_FORMAT_D16_UNORM: case DXGI_FORMAT_R16_UNORM:
                formatBits = 0x00700000u; selectors = 0x204u; break;
            case DXGI_FORMAT_R16_SNORM:
                formatBits = 0x00800000u; selectors = 0x204u; break;
            case DXGI_FORMAT_R16_SINT:
                formatBits = 0x00C00000u; selectors = 0x204u; break;
            case DXGI_FORMAT_R8_TYPELESS: case DXGI_FORMAT_R8_UINT:
                formatBits = 0x00500000u; selectors = 0x204u; break;
            case DXGI_FORMAT_R8_SNORM:
                formatBits = 0x00200000u; selectors = 0x204u; break;
            case DXGI_FORMAT_R8_SINT:
                formatBits = 0x00600000u; selectors = 0x204u; break;
            case DXGI_FORMAT_A8_UNORM:
                formatBits = 0x00100000u; selectors = 0x800u; break;
            case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
                formatBits = 0x08400000u; selectors = 0x3ACu; break;
            case DXGI_FORMAT_BC1_TYPELESS:
                formatBits = 0x0A900000u; selectors = 0xFACu; break;
            case DXGI_FORMAT_BC1_UNORM_SRGB:
                formatBits = 0x0AA00000u; selectors = 0xFACu; break;
            case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC2_UNORM:
                formatBits = 0x0AB00000u; selectors = 0xFACu; break;
            case DXGI_FORMAT_BC2_UNORM_SRGB:
                formatBits = 0x0AC00000u; selectors = 0xFACu; break;
            case DXGI_FORMAT_BC3_TYPELESS:
                formatBits = 0x0AD00000u; selectors = 0xFACu; break;
            case DXGI_FORMAT_BC3_UNORM_SRGB:
                formatBits = 0x0AE00000u; selectors = 0xFACu; break;
            case DXGI_FORMAT_BC4_TYPELESS:
                formatBits = 0x0AF00000u; selectors = 0x204u; break;
            case DXGI_FORMAT_BC4_SNORM:
                formatBits = 0x0B000000u; selectors = 0x204u; break;
            case DXGI_FORMAT_BC5_TYPELESS:
                formatBits = 0x0B100000u; selectors = 0x22Cu; break;
            case DXGI_FORMAT_BC5_SNORM:
                formatBits = 0x0B200000u; selectors = 0x22Cu; break;
            case DXGI_FORMAT_B5G6R5_UNORM:
                formatBits = 0x08500000u; selectors = 0x32Eu; break;
            case DXGI_FORMAT_B5G5R5A1_UNORM:
                formatBits = 0x08600000u; selectors = 0xF2Eu; break;
            case DXGI_FORMAT_B8G8R8X8_UNORM:
                formatBits = 0x03800000u; selectors = 0x32Eu; break;
            case DXGI_FORMAT_B8G8R8A8_TYPELESS:
                formatBits = 0x03C00000u; selectors = 0xF2Eu; break;
            case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
                formatBits = 0x08200000u; selectors = 0xF2Eu; break;
            case DXGI_FORMAT_B8G8R8X8_TYPELESS:
                formatBits = 0x03C00000u; selectors = 0x32Eu; break;
            case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
                formatBits = 0x08200000u; selectors = 0x32Eu; break;
            case DXGI_FORMAT_BC6H_TYPELESS:
                formatBits = 0x0B300000u; selectors = 0x3ACu; break;
            case DXGI_FORMAT_BC6H_SF16:
                formatBits = 0x0B400000u; selectors = 0x3ACu; break;
            case DXGI_FORMAT_BC7_TYPELESS:
                formatBits = 0x0B500000u; selectors = 0xFACu; break;
            case DXGI_FORMAT_BC7_UNORM_SRGB:
                formatBits = 0x0B600000u; selectors = 0xFACu; break;
            case DXGI_FORMAT_B4G4R4A4_UNORM:
                formatBits = 0x08800000u; selectors = 0xF2Eu; break;
            default: return E_NOTIMPL;
            }
        }
        const auto& mip = planes_[planeIndex].layout.MipLayout[0];
        const UINT width = mip.WidthPixels - 1u, height = mip.HeightPixels - 1u;
        const UINT lastMip = mipLevels_ - 1u;
        descriptor->Dword[1] = formatBits | ((width & 3u) << 30u);
        descriptor->Dword[2] = 0x80000000u | (height << 14u) | (width >> 2u);
        const UINT resourceType = volume_ ? 0xA0000000u :
            (dimension_ == XG_RESOURCE_DIMENSION_TEXTURE1D ? 0xC0000000u : 0xD0000000u);
        descriptor->Dword[3] = resourceType | (static_cast<UINT>(swizzleMode_) << 20u) | (lastMip << 16u) | selectors;
        descriptor->Dword[4] = mipDepth_[0] - 1u;
        descriptor->Dword[5] = 0x80400000u | (lastMip << 4u);
        return S_OK;
    }

    bool STDMETHODCALLTYPE IsTiledResource() const override {
        return tiledResource_;
    }

    HRESULT STDMETHODCALLTYPE GetSwizzlePatternInfo(
        UINT32 planeIndex, XG_SWIZZLE_PATTERN_INFO* info) const override {
        if (!info) return E_POINTER;
        *info = {};
        if (planeIndex >= planesCount_) return E_INVALIDARG;
        const auto& ps = planes_[planeIndex];
        info->EquationIndex = rdna2::swizzleEquationIndex(dimension_, swizzleMode_, ps.bpeShift);
        if (ps.fast3d) {
            info->BlockWidth = ps.fast3d->tileW;
            info->BlockHeight = ps.fast3d->tileH;
            info->BlockSlices = ps.fast3d->tileD;
        } else if (ps.pattern) {
            info->BlockWidth = ps.pattern->pitchWidth;
            info->BlockHeight = ps.pattern->pitchHeight;
            info->BlockSlices = 1u;
        } else {
            info->BlockWidth = LinearAlignment / ps.format.bytes;
            info->BlockHeight = 1u;
            info->BlockSlices = 1u;
        }
        return S_OK;
    }

private:
    static rdna2::XorTileRow xorRow(const PlaneState& ps, UINT level, UINT y, UINT z) noexcept {
        return rdna2::xorTileRow(*ps.xorEq, ps.xorInv.xBits, ps.xorInv.yBits,
            ps.mipTilesX[level], ps.baseAlignmentBytes, ps.layout.MipLayout[level].IsMipTail != 0u,
            ps.mipTailX[level], ps.mipTailY[level], y, z);
    }
    static size_t xorMipBase(const PlaneState& ps, UINT level, UINT z) noexcept {
        const auto& m = ps.layout.MipLayout[level];
        return ps.layout.BaseOffsetBytes + size_t(z >> ps.xorInv.zBits) * ps.layout.SliceSizeBytes +
            (m.IsMipTail ? 0u : m.OffsetBytes);
    }
    static UINT64 xorOffset(const PlaneState& ps, UINT level, UINT x, UINT y, UINT z) noexcept {
        return xorMipBase(ps, level, z) + xorRow(ps, level, y, z).offset(*ps.xorEq, x);
    }

    void initPlane(PlaneState& ps, UINT planeIndex, const XG_TEXTURE2D_DESC& desc, rdna2::Format fmt,
                   const rdna2::SwizzlePlan& swizzlePlan, size_t planeOffsetBytes) noexcept {
        ps.format = fmt;
        ps.bpeShift = static_cast<UINT>(std::countr_zero(fmt.bytes));
        ps.bpeMask = fmt.bytes - 1u;
        ps.fast2d = swizzlePlan.fast2d;
        ps.fast3d = swizzlePlan.fast3d;
        ps.pattern = swizzlePlan.pattern2d;
        ps.pattern3d = swizzlePlan.pattern3d;
        ps.baseAlignmentBytes = swizzlePlan.baseAlignmentBytes;
        ps.addressKind = swizzlePlan.addressKind;
        ps.xorEq = swizzlePlan.xorEq;
        ps.xorInv = {};
        if (ps.addressKind == rdna2::SwizzleAddressKind::Xor) {
            const UINT xBits = ps.fast3d ? ps.fast3d->xShift : ps.fast2d->xShift;
            const UINT yBits = ps.fast3d ? ps.fast3d->yShift : ps.fast2d->yShift;
            const UINT zBits = ps.fast3d ? ps.fast3d->zShift : 0u;
            if (!ps.xorEq || !rdna2::buildXorInverse(*ps.xorEq, ps.bpeShift, xBits, yBits, zBits, ps.xorInv)) {
                ps.addressKind = rdna2::SwizzleAddressKind::Unavailable;
                ps.xorEq = nullptr;
            }
        }
        ps.tail = mipLevels_;
        ps.layout = {};
        ps.layout.Usage = planeUsageFor(desc.Format, planeIndex);
        ps.layout.BaseOffsetBytes = planeOffsetBytes;
        ps.layout.BaseAlignmentBytes = ps.baseAlignmentBytes;
        ps.layout.BytesPerElement = fmt.bytes;

        for (UINT level = 0; level < mipLevels_; ++level) {
            auto& mip = ps.layout.MipLayout[level];
            mip.WidthElements = rdna2::mipElements(desc.Width, level, fmt.texels);
            mip.HeightElements = rdna2::mipElements(desc.Height, level, fmt.texels);
            mip.WidthPixels = (std::max)(1u, desc.Width >> level);
            mip.HeightPixels = (std::max)(1u, desc.Height >> level);
            mip.DepthOrArraySize = mipDepth_[level];
            mip.SampleCount = desc.SampleDesc.Count;
            mip.SwizzleMode = desc.SwizzleMode;
            const bool bankRotated = rdna2::isBankRotatedMode(desc.SwizzleMode);
            mip.BankRotationAddressBitMask = bankRotated ? 32768u : 0u;
            mip.BankRotationBytesPerSlice = bankRotated ? 32768u : 0u;
            mip.SliceDepthElements = ps.fast3d ? ps.fast3d->tileD : 1u;
            const UINT realDepth = mipDepth_[level];
            const UINT ceilDepth = rdna2::paddedMipElements(desc.ArraySize, level, 1u);
            mip.PaddedDepthOrArraySize = ps.fast3d
                ? static_cast<UINT>(rdna2::align(ceilDepth, ps.fast3d->tileD))
                : (volume_ && ps.fast2d ? 1u : realDepth);
        }

        size_t cursor = 0u;
        if (swizzlePlan.tiled) {
            const size_t tileSize = ps.baseAlignmentBytes;
            const UINT blockW = swizzlePlan.blockW;
            const UINT blockH = swizzlePlan.blockH;
            const UINT blockD = swizzlePlan.blockD;

            const auto chain = rdna2::planTiledMipChain(mipLevels_, desc.Width, desc.Height, fmt,
                blockW, blockH, blockD, ps.fast3d != nullptr, volume_, desc.SwizzleMode);
            const auto& plan = chain.tail;
            ps.tail = plan.first;
            cursor = chain.slabStrideBytes;
            if (ps.tail < mipLevels_) {
                for (UINT level = ps.tail; level < mipLevels_; ++level) {
                    auto& mip = ps.layout.MipLayout[level];
                    const auto& storage = chain.mips[level];
                    const auto& location = storage.tailLocation;
                    const UINT pw = storage.pitchElements, ph = storage.paddedHeight;
                    ps.mipTailX[level] = location.x;
                    ps.mipTailY[level] = location.y;
                    mip.IsMipTail = 1u;
                    mip.MipTailOffsetElementsX = ps.mipTailX[level] & 0x7FFu;
                    mip.MipTailOffsetElementsY = ps.mipTailY[level] & 0x7FFu;
                    mip.MipTailOffsetElementsZ = 0u;
                    mip.AlignmentBytes = static_cast<UINT>(tileSize);
                    mip.PaddedWidthElements = pw;
                    mip.PaddedHeightElements = ph;
                    mip.OffsetBytes = volume_ ? 0u : location.offsetBytes;
                    // Thick 3D mip tails report Slice2DSizeBytes == tileSize / blockD
                    // (e.g., 2048B for 64KB 1B/2B, 4096B for 64KB 4B/8B/16B), and
                    // thin 3D tails report tileSize, matching GDKX 261000 XG.
                    mip.Slice2DSizeBytes = ps.fast3d
                        ? (tileSize / blockD)
                        : (volume_ && ps.fast2d ? tileSize : storage.nominalSliceBytes);
                    mip.PitchPixels = pw * fmt.texels;
                    mip.PitchBytes = pw << ps.bpeShift;
                    // Thin 3D volume swizzles (64KB_Z_X / 64KB_R_X) report PaddedDepthOrArraySize == 1
                    // for both standard and tail mips; thick 3D aligns ceil-divided mip depth to microD.
                    const UINT ceilDepth = rdna2::paddedMipElements(desc.ArraySize, level, 1u);
                    mip.PaddedDepthOrArraySize = ps.fast3d
                        ? static_cast<UINT>(rdna2::align(ceilDepth, plan.microD))
                        : (volume_ && ps.fast2d ? 1u : mipDepth_[level]);
                    // Per GDKX xg_xs.h, XG_MIPLEVEL_LAYOUT::SizeBytes covers contiguous slices
                    // for volume textures only; 1D/2D array mips report a single slice.
                    mip.SizeBytes = volume_ ? (mip.Slice2DSizeBytes * mip.PaddedDepthOrArraySize) : mip.Slice2DSizeBytes;
                    ps.mipTilesX[level] = 1u;
                    ps.mipTilesY[level] = 1u;
                }
            }

            for (UINT i = ps.tail; i > 0u; --i) {
                const UINT level = i - 1u;
                auto& mip = ps.layout.MipLayout[level];
                mip.IsMipTail = 0u;
                mip.MipTailOffsetElementsX = 0u;
                mip.MipTailOffsetElementsY = 0u;
                mip.MipTailOffsetElementsZ = 0u;
                mip.AlignmentBytes = ps.baseAlignmentBytes;
                const auto& storage = chain.mips[level];
                mip.PaddedWidthElements = storage.pitchElements;
                mip.PaddedHeightElements = storage.paddedHeight;
                mip.OffsetBytes = storage.offsetBytes;
                mip.Slice2DSizeBytes = storage.nominalSliceBytes;
                mip.PitchPixels = mip.PaddedWidthElements * fmt.texels;
                mip.PitchBytes = mip.PaddedWidthElements << ps.bpeShift;
                mip.SizeBytes = volume_ ? (mip.Slice2DSizeBytes * mip.PaddedDepthOrArraySize) : mip.Slice2DSizeBytes;
                if (ps.fast3d) {
                    ps.mipTilesX[level] = mip.PaddedWidthElements >> ps.fast3d->xShift;
                    ps.mipTilesY[level] = mip.PaddedHeightElements >> ps.fast3d->yShift;
                } else {
                    ps.mipTilesX[level] = mip.PaddedWidthElements >> ps.fast2d->xShift;
                }
            }
        } else {
            // Unified Gen9 linear mip chain (smallest mip first, 256B row alignment).
            const auto chain = rdna2::planLinearMipChain(mipLevels_, desc.Width, desc.Height, fmt, desc.Pitch);
            cursor = chain.sliceStrideBytes;
            for (UINT level = 0; level < mipLevels_; ++level) {
                auto& mip = ps.layout.MipLayout[level];
                const auto& storage = chain.mips[level];
                mip.IsMipTail = 0u;
                mip.MipTailOffsetElementsX = 0u;
                mip.MipTailOffsetElementsY = 0u;
                mip.MipTailOffsetElementsZ = 0u;
                mip.AlignmentBytes = ps.baseAlignmentBytes;
                mip.PaddedWidthElements = storage.pitchElements;
                mip.PaddedHeightElements = storage.paddedHeight;
                if (volume_) mip.PaddedDepthOrArraySize = desc.ArraySize;
                mip.OffsetBytes = storage.offsetBytes;
                mip.Slice2DSizeBytes = storage.sliceBytes;
                mip.PitchPixels = mip.PaddedWidthElements * fmt.texels;
                mip.PitchBytes = mip.PaddedWidthElements << ps.bpeShift;
                mip.SizeBytes = volume_ ? (mip.Slice2DSizeBytes * mip.PaddedDepthOrArraySize) : mip.Slice2DSizeBytes;
            }
        }
        ps.layout.StandardMipCount = ps.tail;
        ps.layout.MipTailMipCount = mipLevels_ - ps.tail;
        ps.layout.SliceSizeBytes = cursor;
        const size_t totalSlabs = rdna2::computeTotalSlabs(desc.ArraySize, swizzlePlan.blockD);
        size_t totalPlaneBytes = 0u;
        (void)rdna2::computeTotalSizeBytes(cursor, totalSlabs, totalPlaneBytes);
        ps.layout.SizeBytes = totalPlaneBytes;
    }

    static size_t offsetWithinMip(const PlaneState& ps, UINT level, const XG_MIPLEVEL_LAYOUT& mip,
                                  UINT x, UINT y) noexcept {
        if (!ps.fast2d) return size_t(y) * mip.PitchBytes + (size_t(x) << ps.bpeShift);
        const auto& p2 = *ps.fast2d;
        const size_t tile = size_t(y >> p2.yShift) * ps.mipTilesX[level] + size_t(x >> p2.xShift);
        return (tile << p2.tileBytesShift) + p2.encodeByte(x & p2.xMask, y & p2.yMask);
    }

    static size_t offsetWithinMip3D(const PlaneState& ps, UINT level, UINT x, UINT y, UINT lz) noexcept {
        const auto& p3 = *ps.fast3d;
        const size_t tile = size_t(y >> p3.yShift) * ps.mipTilesX[level] + size_t(x >> p3.xShift);
        return (tile << p3.tileBytesShift) + p3.encodeByte(x & p3.xMask, y & p3.yMask, lz);
    }

    template<bool Into>
    HRESULT copy(void* destination, const void* source, UINT plane, UINT subresource, UINT pitch, UINT slicePitch,
                 UINT unused = 0) const {
        const auto reject = [&](HRESULT hr, const char* reason, UINT rowBytes = 0, UINT rows = 0) {
            pc_compat::Trace("[pc_compat] XG Copy%sSubresource hr=%08lX reason=%s computer=%p dst=%p src=%p "
                             "plane=%u subresource=%u rowPitch=%u slicePitch=%u rowBytes=%u rows=%u "
                             "mips=%u slices=%u unused=%u",
                             Into ? "Into" : "From", static_cast<DWORD>(hr), reason, this, destination, source,
                             plane, subresource, pitch, slicePitch, rowBytes, rows, mipLevels_, slices_, unused);
            return hr;
        };
        if (unused) return reject(E_INVALIDARG, "reserved-argument");
        if (!destination || !source) return reject(E_POINTER, "null-buffer");
        const UINT level = subresource % mipLevels_;
        const UINT slice = subresource / mipLevels_;
        if (plane >= planesCount_ || slice >= slices_) return reject(E_INVALIDARG, "plane-or-subresource");
        const auto& ps = planes_[plane];
        const auto& mip = ps.layout.MipLayout[level];
        const UINT rowBytes = mip.WidthElements << ps.bpeShift;
        const UINT depth = volume_ ? mipDepth_[level] : 1;
        const auto minSlicePitch = size_t(pitch) * (mip.HeightElements - 1) + rowBytes;
        if (pitch < rowBytes || ((slicePitch || depth > 1) && slicePitch < minSlicePitch))
            return reject(E_INVALIDARG, "pitch-too-small", rowBytes, mip.HeightElements);
        const size_t planeBase = ps.layout.BaseOffsetBytes + size_t(slice) * ps.layout.SliceSizeBytes;
        if (ps.addressKind == rdna2::SwizzleAddressKind::Unavailable)
            return reject(E_NOTIMPL, "no-supported-address-equation");
        rdna2::TiledBytePtr<Into> tiledBuf = nullptr;
        rdna2::LinearBytePtr<Into> linearBuf = nullptr;
        if constexpr (Into) {
            tiledBuf = static_cast<std::byte*>(destination);
            linearBuf = static_cast<const std::byte*>(source);
        } else {
            tiledBuf = static_cast<const std::byte*>(source);
            linearBuf = static_cast<std::byte*>(destination);
        }
        if (ps.addressKind == rdna2::SwizzleAddressKind::Xor) {
            // Delegate GF(2) XOR addressing to the shared transfer core.
            const size_t base = ps.layout.BaseOffsetBytes +
                (volume_ ? 0u : size_t(slice) * ps.layout.SliceSizeBytes) +
                (mip.IsMipTail != 0u ? 0u : mip.OffsetBytes);
            rdna2::XorTransferDesc td{};
            td.widthElements = mip.WidthElements;
            td.heightElements = mip.HeightElements;
            td.depthSlices = depth;
            td.pitchElements = mip.PaddedWidthElements;
            td.tileW = ps.fast3d ? ps.fast3d->tileW : ps.fast2d->tileW;
            td.tileH = ps.fast3d ? ps.fast3d->tileH : ps.fast2d->tileH;
            td.tileD = ps.fast3d ? ps.fast3d->tileD : 1u;
            td.tileBytes = ps.baseAlignmentBytes;
            td.srcElemBytes = ps.format.bytes;
            td.linearElemBytes = ps.format.bytes;
            td.tiledSlabStrideBytes = volume_ ? ps.layout.SliceSizeBytes : 0u;
            td.linearRowPitchBytes = pitch;
            td.linearSlicePitchBytes = slicePitch;
            td.arraySlice = volume_ ? 0u : slice;
            td.tailX = ps.mipTailX[level];
            td.tailY = ps.mipTailY[level];
            td.volume = volume_;
            td.inMipTail = (mip.IsMipTail != 0u);
            return rdna2::fast_transfer::transferXorFast<Into>(*ps.xorEq, td, tiledBuf + base, linearBuf)
                ? S_OK : reject(E_INVALIDARG, "xor-transfer-failed");
        }
        if (ps.fast3d) {
            const size_t base = ps.layout.BaseOffsetBytes + (mip.IsMipTail != 0u ? 0u : mip.OffsetBytes);
            rdna2::Tiled3DTransferDesc td{};
            td.widthElements = mip.WidthElements;
            td.heightElements = mip.HeightElements;
            td.depthSlices = depth;
            td.pitchElements = mip.PaddedWidthElements;
            td.paddedHeightElements = mip.PaddedHeightElements;
            td.paddedDepth = mip.PaddedDepthOrArraySize;
            td.linearElemBytes = ps.format.bytes;
            td.tiledSlabStrideBytes = ps.layout.SliceSizeBytes;
            td.linearRowPitchBytes = pitch;
            td.linearSlicePitchBytes = slicePitch;
            td.tailX = ps.mipTailX[level];
            td.tailY = ps.mipTailY[level];
            td.inMipTail = (mip.IsMipTail != 0u);
            return rdna2::fast_transfer::transferTiled3DFast<Into>(*ps.fast3d, td, tiledBuf + base, linearBuf)
                ? S_OK : reject(E_INVALIDARG, "tiled-3d-transfer-failed");
        }
        if (!ps.fast2d) {
            rdna2::LinearTransferDesc td{};
            td.widthElements = mip.WidthElements;
            td.heightElements = mip.HeightElements;
            td.depthSlices = depth;
            td.srcElemBytes = ps.format.bytes;
            td.linearElemBytes = ps.format.bytes;
            td.tiledRowPitchBytes = mip.PitchBytes;
            td.tiledSliceStrideBytes = ps.layout.SliceSizeBytes;
            td.linearRowPitchBytes = pitch;
            td.linearSlicePitchBytes = slicePitch;
            return rdna2::transferLinearSubresource<Into>(td, tiledBuf + planeBase + mip.OffsetBytes, linearBuf)
                ? S_OK : reject(E_INVALIDARG, "linear-transfer-failed");
        }
        const size_t base = (mip.IsMipTail != 0u) ? planeBase : (planeBase + mip.OffsetBytes);
        rdna2::Tiled2DTransferDesc td{};
        td.widthElements = mip.WidthElements;
        td.heightElements = mip.HeightElements;
        td.depthSlices = 1u;
        td.pitchElements = mip.PaddedWidthElements;
        td.paddedHeightElements = mip.PaddedHeightElements;
        td.linearElemBytes = ps.format.bytes;
        td.linearRowPitchBytes = pitch;
        td.linearSlicePitchBytes = slicePitch;
        td.tailX = ps.mipTailX[level];
        td.tailY = ps.mipTailY[level];
        td.inMipTail = (mip.IsMipTail != 0u);
        return rdna2::fast_transfer::transferTiled2DFast<Into>(*ps.fast2d, td, tiledBuf + base, linearBuf)
            ? S_OK : reject(E_INVALIDARG, "tiled-2d-transfer-failed");
    }

    std::atomic<ULONG> references_{1};
    UINT slices_;
    bool volume_;
    XG_RESOURCE_DIMENSION dimension_;
    DXGI_FORMAT format_;
    XG_SWIZZLE_MODE swizzleMode_;
    bool tiledResource_;
    UINT mipLevels_{};
    UINT planesCount_{1u};
    UINT mipDepth_[XG_MAX_MIPS]{};
    size_t sizeBytes_{};
    UINT baseAlignmentBytes_{};
    PlaneState planes_[2]{};
};
}

HRESULT WINAPI XGCreateTextureComputer(const XG_RESOURCE_DESC* desc, IXGTextureAddressComputer** out) {
    const auto reject = [&](HRESULT hr, const char* reason) { return traceFactory(desc, out, nullptr, hr, reason); };
    if (!out) return reject(E_POINTER, "null-out");
    *out = nullptr;
    if (!desc) return reject(E_POINTER, "null-descriptor");
    const bool oneDimensional = desc->Dimension == XG_RESOURCE_DIMENSION_TEXTURE1D;
    const bool volume = desc->Dimension == XG_RESOURCE_DIMENSION_TEXTURE3D;
    if (!oneDimensional && !volume && desc->Dimension != XG_RESOURCE_DIMENSION_TEXTURE2D)
        return reject(E_NOTIMPL, "unsupported-dimension");
    if (!desc->Width || desc->Width > MaxDimension) return reject(E_INVALIDARG, "width");
    const bool linearVideo = isLinearVideoFormat(desc->Format);
    const auto format = describeXgPlane(desc->Format, 0u);
    XG_SWIZZLE_MODE mode = XG_SWIZZLE_MODE_LINEAR;
    bool tiledResource = false;
    const UINT rawLayout = desc->EncodedSwizzle;
    if (rawLayout == XG_TEXTURE_LAYOUT_UNKNOWN) {
        mode = linearVideo ? XG_SWIZZLE_MODE_LINEAR : suggest(*desc, format, XG_SUGGEST_SWIZZLE_MODE_FLAG_NONE);
    } else if (rawLayout == XG_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE) {
        tiledResource = true;
        mode = suggest(*desc, format, XG_SUGGEST_SWIZZLE_MODE_FLAG_NONE);
    } else {
        mode = rdna2::decodeExplicitTextureLayout(rawLayout);
        if (mode == XG_SWIZZLE_MODE_INVALID) {
            return reject(E_INVALIDARG, "invalid-layout");
        }
        tiledResource = (rawLayout == XG_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE);
    }
    if (!format.bytes) return reject(E_INVALIDARG, "unsupported-format");
    rdna2::ValidatedTextureExtents extents{};
    const rdna2::LayoutStatus extStatus = rdna2::validateTextureExtents(
        desc->Dimension, desc->Width, desc->Height, desc->ArraySize, desc->MipLevels,
        desc->SampleCount, desc->SampleQuality, /*allowZeroSampleCount=*/false, extents);
    if (extStatus != rdna2::LayoutStatus::Ok) {
        return reject(rdna2::layoutStatusToXgHresult(extStatus),
                      rdna2::layoutStatusReason(extStatus, volume));
    }
    XG_TEXTURE2D_DESC d{extents.width, extents.height, extents.mipLevels, extents.depthOrArray,
                        desc->Format, {desc->SampleCount, desc->SampleQuality}, 0, desc->BindFlags,
                        0, 0, mode, 0};
    // SDK-validated row-major video layouts only; tiled and odd-sized
    // resources still require separate reference coverage.
    if (linearVideo && (desc->Dimension != XG_RESOURCE_DIMENSION_TEXTURE2D ||
                        mode != XG_SWIZZLE_MODE_LINEAR || tiledResource ||
                        (d.Width & 1u) || (d.Height & 1u))) {
        return reject(E_NOTIMPL, "unsupported-video-layout");
    }
    rdna2::SwizzlePlan plan0{};
    const rdna2::LayoutStatus swzStatus = rdna2::resolveSwizzlePlan(
        desc->Dimension, mode, format.bytes, /*allowMetadataOnly=*/true, plan0);
    if (swzStatus != rdna2::LayoutStatus::Ok) {
        return reject(rdna2::layoutStatusToXgHresult(swzStatus),
                      rdna2::layoutStatusReason(swzStatus, volume));
    }
    const UINT planesCount = volume ? 1u : (linearVideo ? 2u : rdna2::planeCount(desc->Format));
    rdna2::SwizzlePlan plan1{};
    const rdna2::SwizzlePlan* plan1Ptr = nullptr;
    if (planesCount == 2u) {
        const rdna2::Format format1 = describeXgPlane(desc->Format, 1u);
        const rdna2::LayoutStatus swzStatus1 = rdna2::resolveSwizzlePlan(
            desc->Dimension, mode, format1.bytes, /*allowMetadataOnly=*/true, plan1);
        if (swzStatus1 != rdna2::LayoutStatus::Ok) {
            return reject(rdna2::layoutStatusToXgHresult(swzStatus1),
                          rdna2::layoutStatusReason(swzStatus1, volume));
        }
        plan1Ptr = &plan1;
    }
    *out = new (std::nothrow) Texture(d, format, volume, desc->Dimension, tiledResource, plan0, plan1Ptr);
    return *out ? traceFactory(desc, out, *out, S_OK, "created") : reject(E_OUTOFMEMORY, "allocation");
}

HRESULT WINAPI XGSuggestSwizzleMode(const XG_RESOURCE_DESC* desc, UINT flags, UINT* mode) {
    if (!desc || !mode) return E_POINTER;
    if (flags != XG_SUGGEST_SWIZZLE_MODE_FLAG_NONE &&
        flags != XG_SUGGEST_SWIZZLE_MODE_FLAG_OPTIMIZE_FOR_PERFORMANCE &&
        flags != XG_SUGGEST_SWIZZLE_MODE_FLAG_OPTIMIZE_FOR_MEMORY_FOOTPRINT) {
        return E_INVALIDARG;
    }
    *mode = ExplicitSwizzle | (isLinearVideoFormat(desc->Format) ? XG_SWIZZLE_MODE_LINEAR :
        suggest(*desc, rdna2::describe(desc->Format), flags));
    return S_OK;
}
