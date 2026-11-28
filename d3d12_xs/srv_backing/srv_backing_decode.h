#pragma once

#ifndef PC_COMPAT_SCARLETT_SRV_BACKING_CLASS_DEFINED
#include "../scarlett_srv_backing.h"
#else

namespace pc_compat {

namespace srv_backing {

enum class DecodedBufferSource : uint8_t {
    None = 0u,
    Null = 1u,
    RegisteredGpuOnly = 2u,
    RegisteredUpload = 3u,
    RegisteredCpuVisibleDefault = 4u,
    UmaSlab = 5u,
    UmaUpload = 6u,
    TaggedFallback = 7u,
};

struct DecodedBufferSourceInfo {
    DecodedBufferSource source = DecodedBufferSource::None;
    bool bypassedRegisteredDefault = false;
    bool slabIsDynamic = false;
    bool hasDigest = false;
    uint32_t slabIdx = 0u;
    uint64_t slabGen = 0ull;
    uint64_t slabOwnerEpoch = 0ull;
    UINT64 umaCpuAddr = 0ull;
    UINT64 umaCopyBytes = 0ull;
    uint64_t digestLo = 0ull;
    uint64_t digestHi = 0ull;
};

struct TrustedDecodeLocalBuffers {
    const void* resPtr = nullptr;
    SIZE_T resLen = 0u;
    const void* viewPtr = nullptr;
    SIZE_T viewLen = 0u;
    bool allowSyntheticTaggedBuffer = false;
    bool allowUmaBufferSlab = false;
    DecodedBufferSourceInfo* bufSourceOut = nullptr;
};

inline TrustedDecodeLocalBuffers& ThreadLocalTrustedDecodeBuffers() noexcept
{
    static thread_local TrustedDecodeLocalBuffers tls{};
    return tls;
}

inline HRESULT DecodeWithTrustedOption(
    ScarlettSrvBackingResolver& resolver,
    const void* resourceInfo, SIZE_T resLen,
    const void* viewInfo, SIZE_T viewLen,
    ScarlettDescriptorBridge::NativeSrv& out,
    ScarlettSrvBackingResolver::DecodedBufferMeta* outBufMeta,
    ScarlettSrvBackingResolver::DeferredUmaTextureDesc* outDeferredTex,
    bool trustedLocalBuffer = false,
    bool allowSyntheticTaggedBuffer = false,
    bool allowUmaBufferSlab = false,
    DecodedBufferSourceInfo* outBufSourceInfo = nullptr) noexcept
{
    if (outBufSourceInfo) {
        *outBufSourceInfo = {};
    }
    if (!trustedLocalBuffer && !allowSyntheticTaggedBuffer && !allowUmaBufferSlab && !outBufSourceInfo) {
        return resolver.Decode(resourceInfo, viewInfo, out, outBufMeta, outDeferredTex);
    }
    auto& tls = ThreadLocalTrustedDecodeBuffers();
    const TrustedDecodeLocalBuffers prev = tls;
    tls = TrustedDecodeLocalBuffers{
        trustedLocalBuffer ? resourceInfo : nullptr,
        trustedLocalBuffer ? resLen : 0u,
        trustedLocalBuffer ? viewInfo : nullptr,
        trustedLocalBuffer ? viewLen : 0u,
        allowSyntheticTaggedBuffer,
        allowUmaBufferSlab,
        outBufSourceInfo,
    };
    const HRESULT hr = resolver.Decode(resourceInfo, viewInfo, out, outBufMeta, outDeferredTex);
    tls = prev;
    return hr;
}

inline __declspec(noinline) bool HasNonZeroCpuBytesSeh(
    UINT64 address, UINT64 probeBytes) noexcept
{
    if (address == 0ull || probeBytes == 0ull) {
        return false;
    }
    const UINT64 maxAddress = static_cast<UINT64>((std::numeric_limits<uintptr_t>::max)());
    if (probeBytes - 1ull > maxAddress - address) {
        return false;
    }
    const auto* src = reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(address));
    bool anyNonZero = false;
    __try {
        UINT64 i = 0u;
        while (i + 8ull <= probeBytes) {
            uint64_t w = 0ull;
            std::memcpy(&w, src + i, 8u);
            if (w != 0ull) {
                anyNonZero = true;
                break;
            }
            i += 8ull;
        }
        if (!anyNonZero) {
            while (i < probeBytes) {
                if (src[i] != std::byte{0}) {
                    anyNonZero = true;
                    break;
                }
                ++i;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return anyNonZero;
}

inline bool SpanHasNonZeroUnchecked(const std::byte* ptr, UINT64 len) noexcept
{
    UINT64 i = 0ull;
    while (i + 8ull <= len) {
        uint64_t w = 0ull;
        std::memcpy(&w, ptr + i, 8u);
        if (w != 0ull) {
            return true;
        }
        i += 8ull;
    }
    while (i < len) {
        if (ptr[i] != std::byte{0}) {
            return true;
        }
        ++i;
    }
    return false;
}

// Fast SEH-guarded non-zero probe for CPU-authored UMA buffer views:
// checks up to 4 KiB at the head plus 256-byte samples at the middle and tail
// (when viewBytes > 4 KiB) instead of linearly scanning 64 KiB on every zeroed SRV.
inline __declspec(noinline) bool HasNonZeroCpuBytesFastSeh(
    UINT64 address, UINT64 viewBytes) noexcept
{
    if (address == 0ull || viewBytes == 0ull) {
        return false;
    }
    const UINT64 maxAddress = static_cast<UINT64>((std::numeric_limits<uintptr_t>::max)());
    if (viewBytes - 1ull > maxAddress - address) {
        return false;
    }
    const auto* src = reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(address));
    bool anyNonZero = false;
    __try {
        constexpr UINT64 kHeadProbeBytes = 4096ull;
        constexpr UINT64 kSampleProbeBytes = 256ull;
        const UINT64 headLen = (std::min)(viewBytes, kHeadProbeBytes);
        if (SpanHasNonZeroUnchecked(src, headLen)) {
            anyNonZero = true;
        } else if (viewBytes > kHeadProbeBytes) {
            const UINT64 midOff = (viewBytes / 2ull) & ~7ull;
            if (midOff >= kHeadProbeBytes && midOff < viewBytes) {
                const UINT64 midLen = (std::min)(kSampleProbeBytes, viewBytes - midOff);
                if (SpanHasNonZeroUnchecked(src + midOff, midLen)) {
                    anyNonZero = true;
                }
            }
            if (!anyNonZero) {
                const UINT64 tailOff = (viewBytes > kSampleProbeBytes) ? (viewBytes - kSampleProbeBytes) : 0ull;
                if (tailOff >= kHeadProbeBytes && tailOff < viewBytes) {
                    const UINT64 tailLen = viewBytes - tailOff;
                    if (SpanHasNonZeroUnchecked(src + tailOff, tailLen)) {
                        anyNonZero = true;
                    }
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return anyNonZero;
}

inline UINT64 MeasureContiguousReadableSpan(UINT64 address, UINT64 maxBytes) noexcept
{
    if (address == 0ull || maxBytes == 0ull) {
        return 0ull;
    }
    UINT64 total = 0ull;
    UINT64 cur = address;
    while (total < maxBytes) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<const void*>(static_cast<UINT_PTR>(cur)), &mbi, sizeof(mbi))) {
            break;
        }
        const DWORD prot = mbi.Protect & 0xFFu;
        const bool readableProt =
            (prot == PAGE_READONLY || prot == PAGE_READWRITE || prot == PAGE_WRITECOPY ||
             prot == PAGE_EXECUTE_READ || prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY);
        if (mbi.State != MEM_COMMIT || !readableProt || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u) {
            break;
        }
        const UINT64 regionEnd = static_cast<UINT64>(reinterpret_cast<uintptr_t>(mbi.BaseAddress)) +
                                 static_cast<UINT64>(mbi.RegionSize);
        if (regionEnd <= cur) {
            break;
        }
        const UINT64 avail = regionEnd - cur;
        const UINT64 step = (std::min)(avail, maxBytes - total);
        total += step;
        cur += step;
    }
    return total;
}

inline UINT64 ComputeGcd64(UINT64 a, UINT64 b) noexcept
{
    while (b != 0ull) {
        const UINT64 t = a % b;
        a = b;
        b = t;
    }
    return a ? a : 1ull;
}

inline UINT64 ComputeSrvBufferSlabAlign(UINT elemBytes, D3D12_BUFFER_SRV_FLAGS flags) noexcept
{
    if ((flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0u) {
        return 16ull;
    }
    const UINT64 elem = elemBytes ? static_cast<UINT64>(elemBytes) : 16ull;
    if (elem <= 64ull) {
        return (16ull / ComputeGcd64(16ull, elem)) * elem;
    }
    return elem;
}

struct UmaBoundarySamples {
    uint64_t headWord = 0ull;
    uint64_t midWord = 0ull;
    uint64_t tailWord = 0ull;
    bool valid = false;
};

inline void CaptureBoundarySamplesUnchecked(
    const std::byte* src, UINT64 copyBytes, UmaBoundarySamples& out) noexcept
{
    out = {};
    if (!src || copyBytes == 0ull) {
        return;
    }
    if (copyBytes >= 8ull) {
        std::memcpy(&out.headWord, src, 8u);
        if (copyBytes >= 24ull) {
            const UINT64 midOff = (copyBytes / 2ull) & ~7ull;
            std::memcpy(&out.midWord, src + midOff, 8u);
        }
        if (copyBytes > 8ull) {
            std::memcpy(&out.tailWord, src + (copyBytes - 8ull), 8u);
        }
    } else {
        std::memcpy(&out.headWord, src, static_cast<size_t>(copyBytes));
    }
    out.valid = true;
}

// Fast SEH-guarded boundary check before committing to a full 64 KiB digest hash.
// Returns 1 if samples match, 0 if mutated, -1 on SEH fault.
inline __declspec(noinline) int VerifyUmaBoundarySamplesSeh(
    UINT64 address, UINT64 copyBytes, const UmaBoundarySamples& expected) noexcept
{
    if (!expected.valid || address == 0ull || copyBytes == 0ull) {
        return -1;
    }
    const UINT64 maxAddress = static_cast<UINT64>((std::numeric_limits<uintptr_t>::max)());
    if (copyBytes - 1ull > maxAddress - address) {
        return -1;
    }
    const auto* src = reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(address));
    __try {
        UmaBoundarySamples cur{};
        CaptureBoundarySamplesUnchecked(src, copyBytes, cur);
        if (cur.headWord != expected.headWord ||
            cur.midWord != expected.midWord ||
            cur.tailWord != expected.tailWord) {
            return 0;
        }
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

inline uint64_t HashChunk4KUnchecked(const std::byte* p, UINT64 len) noexcept
{
    constexpr uint64_t kP0 = 0x9E3779B185EBCA87ull;
    constexpr uint64_t kP1 = 0xC2B2AE3D27D4EB4Full;
    constexpr uint64_t kP2 = 0x165667B19E3779F9ull;
    constexpr uint64_t kP3 = 0x85EBCA77C2B2AE63ull;
    uint64_t a0 = 0xCBF29CE484222325ull ^ len;
    uint64_t a1 = 0x9E3779B97F4A7C15ull ^ (len * kP0);
    uint64_t a2 = 0xBF58476D1CE4E5B9ull ^ (len * kP1);
    uint64_t a3 = 0x94D049BB133111EBull ^ (len * kP2);
    HashUmaRangeUnchecked(p, len, a0, a1, a2, a3);
    uint64_t h = (a0 ^ std::rotl(a2, 35)) ^ std::rotl(a1 ^ std::rotl(a3, 33), 19);
    h ^= h >> 33u;
    h *= kP3;
    h ^= h >> 33u;
    return h;
}

inline void CopyAndHashUmaRangeUnchecked(
    const std::byte* src, std::byte* dst, UINT64 len,
    uint64_t& a0, uint64_t& a1, uint64_t& a2, uint64_t& a3) noexcept
{
    constexpr uint64_t kP0 = 0x9E3779B185EBCA87ull;
    constexpr uint64_t kP1 = 0xC2B2AE3D27D4EB4Full;
    constexpr uint64_t kP2 = 0x165667B19E3779F9ull;
    constexpr uint64_t kP3 = 0x85EBCA77C2B2AE63ull;
    UINT64 i = 0ull;
    while (i + 64ull <= len) {
        uint64_t w0 = 0ull, w1 = 0ull, w2 = 0ull, w3 = 0ull;
        uint64_t w4 = 0ull, w5 = 0ull, w6 = 0ull, w7 = 0ull;
        std::memcpy(&w0, src + i, 8u);
        std::memcpy(&w1, src + i + 8u, 8u);
        std::memcpy(&w2, src + i + 16u, 8u);
        std::memcpy(&w3, src + i + 24u, 8u);
        std::memcpy(dst + i, &w0, 8u);
        std::memcpy(dst + i + 8u, &w1, 8u);
        std::memcpy(dst + i + 16u, &w2, 8u);
        std::memcpy(dst + i + 24u, &w3, 8u);
        HashLaneStep4(w0, w1, w2, w3, a0, a1, a2, a3);
        std::memcpy(&w4, src + i + 32u, 8u);
        std::memcpy(&w5, src + i + 40u, 8u);
        std::memcpy(&w6, src + i + 48u, 8u);
        std::memcpy(&w7, src + i + 56u, 8u);
        std::memcpy(dst + i + 32u, &w4, 8u);
        std::memcpy(dst + i + 40u, &w5, 8u);
        std::memcpy(dst + i + 48u, &w6, 8u);
        std::memcpy(dst + i + 56u, &w7, 8u);
        HashLaneStep4(w4, w5, w6, w7, a0, a1, a2, a3);
        i += 64ull;
    }
    while (i + 32ull <= len) {
        uint64_t w0 = 0ull, w1 = 0ull, w2 = 0ull, w3 = 0ull;
        std::memcpy(&w0, src + i, 8u);
        std::memcpy(&w1, src + i + 8u, 8u);
        std::memcpy(&w2, src + i + 16u, 8u);
        std::memcpy(&w3, src + i + 24u, 8u);
        std::memcpy(dst + i, &w0, 8u);
        std::memcpy(dst + i + 8u, &w1, 8u);
        std::memcpy(dst + i + 16u, &w2, 8u);
        std::memcpy(dst + i + 24u, &w3, 8u);
        HashLaneStep4(w0, w1, w2, w3, a0, a1, a2, a3);
        i += 32ull;
    }
    while (i + 8ull <= len) {
        uint64_t w = 0ull;
        std::memcpy(&w, src + i, 8u);
        std::memcpy(dst + i, &w, 8u);
        a0 = std::rotl(a0 ^ w, 27) * kP0;
        a1 = std::rotl(a1 + w, 29) * kP1;
        i += 8ull;
    }
    if (i < len) {
        uint64_t tail = 0ull;
        const size_t rem = static_cast<size_t>(len - i);
        std::memcpy(&tail, src + i, rem);
        std::memcpy(dst + i, &tail, rem);
        a2 = std::rotl(a2 ^ tail, 31) * kP2;
        a3 = std::rotl(a3 + tail, 25) * kP3;
    }
}

inline void FinalizeUmaDigest128(
    uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
    uint64_t& outLo, uint64_t& outHi) noexcept
{
    uint64_t h0 = a0 ^ std::rotl(a2, 35);
    uint64_t h1 = a1 ^ std::rotl(a3, 33);
    h0 ^= h0 >> 33u;
    h0 *= 0xFF51AFD7ED558CCDull;
    h0 ^= h0 >> 33u;
    h1 ^= h1 >> 30u;
    h1 *= 0xBF58476D1CE4E5B9ull;
    h1 ^= h1 >> 27u;
    outLo = h0 ^ (h1 >> 17u);
    outHi = h1 ^ (h0 << 13u);
}

// Single-pass SEH-guarded copy from UMA memory to mapped UPLOAD slab while
// computing the bit-for-bit identical 128-bit digest of SafeHashUmaBytes128
// (and optional 4 KiB chunk hashes for covering-span sub-range reuse).
// Never reads from write-combined dstBytes.
inline __declspec(noinline) bool CopyAndHashUmaToSlabSeh(
    UINT64 srcAddr, std::byte* dstBytes, UINT64 totalCopyBytes,
    UINT64 subRelOffset, UINT64 subCopyBytes, bool subFullHash,
    uint64_t& outSubLo, uint64_t& outSubHi,
    UmaBoundarySamples& outSubSamples,
    uint64_t* outChunkHashes, uint16_t maxChunkHashes, uint16_t& outChunkCount) noexcept
{
    outSubLo = 0ull;
    outSubHi = 0ull;
    outSubSamples = {};
    outChunkCount = 0u;
    if (srcAddr == 0ull || !dstBytes || totalCopyBytes == 0ull ||
        subCopyBytes == 0ull || subRelOffset > totalCopyBytes ||
        subCopyBytes > totalCopyBytes - subRelOffset) {
        return false;
    }
    const UINT64 maxAddress = static_cast<UINT64>((std::numeric_limits<uintptr_t>::max)());
    if (totalCopyBytes - 1ull > maxAddress - srcAddr) {
        return false;
    }
    const auto* src = reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(srcAddr));
    constexpr uint64_t kP0 = 0x9E3779B185EBCA87ull;
    constexpr uint64_t kP1 = 0xC2B2AE3D27D4EB4Full;
    constexpr uint64_t kP2 = 0x165667B19E3779F9ull;
    constexpr UINT64 kEdgeBytes = 8192ull;
    constexpr UINT64 kStripeBytes = 256ull;
    constexpr UINT64 kStripeCount = 64ull;
    constexpr UINT64 kChunkBytes = 4096ull;

    const bool exactSpan = (subRelOffset == 0ull && subCopyBytes == totalCopyBytes);
    uint64_t a0 = 0xCBF29CE484222325ull ^ subCopyBytes;
    uint64_t a1 = 0x9E3779B97F4A7C15ull ^ (subCopyBytes * kP0);
    uint64_t a2 = 0xBF58476D1CE4E5B9ull ^ (subCopyBytes * kP1);
    uint64_t a3 = 0x94D049BB133111EBull ^ (subCopyBytes * kP2);

    __try {
        if (exactSpan) {
            if (subFullHash || totalCopyBytes <= (kEdgeBytes * 2ull + kStripeCount * kStripeBytes)) {
                CopyAndHashUmaRangeUnchecked(src, dstBytes, totalCopyBytes, a0, a1, a2, a3);
            } else {
                CopyAndHashUmaRangeUnchecked(src, dstBytes, kEdgeBytes, a0, a1, a2, a3);
                UINT64 pos = kEdgeBytes;
                const UINT64 interiorStart = kEdgeBytes;
                const UINT64 interiorSpan = totalCopyBytes - kEdgeBytes * 2ull;
                if (interiorSpan >= kStripeBytes) {
                    const UINT64 step = (interiorSpan - kStripeBytes) / (kStripeCount - 1ull);
                    for (UINT64 s = 0ull; s < kStripeCount; ++s) {
                        const UINT64 off = interiorStart + s * step;
                        if (off > pos) {
                            std::memcpy(dstBytes + pos, src + pos, static_cast<size_t>(off - pos));
                            pos = off;
                        }
                        if (off == pos) {
                            CopyAndHashUmaRangeUnchecked(src + off, dstBytes + off, kStripeBytes, a0, a1, a2, a3);
                            pos = off + kStripeBytes;
                        } else {
                            HashUmaRangeUnchecked(src + off, kStripeBytes, a0, a1, a2, a3);
                        }
                    }
                }
                const UINT64 tailStart = totalCopyBytes - kEdgeBytes;
                if (tailStart > pos) {
                    std::memcpy(dstBytes + pos, src + pos, static_cast<size_t>(tailStart - pos));
                }
                CopyAndHashUmaRangeUnchecked(src + tailStart, dstBytes + tailStart, kEdgeBytes, a0, a1, a2, a3);
            }
        } else {
            std::memcpy(dstBytes, src, static_cast<size_t>(totalCopyBytes));
            const std::byte* subSrc = src + subRelOffset;
            if (subFullHash || subCopyBytes <= (kEdgeBytes * 2ull + kStripeCount * kStripeBytes)) {
                HashUmaRangeUnchecked(subSrc, subCopyBytes, a0, a1, a2, a3);
            } else {
                HashUmaRangeUnchecked(subSrc, kEdgeBytes, a0, a1, a2, a3);
                const UINT64 interiorStart = kEdgeBytes;
                const UINT64 interiorSpan = subCopyBytes - kEdgeBytes * 2ull;
                if (interiorSpan >= kStripeBytes) {
                    const UINT64 step = (interiorSpan - kStripeBytes) / (kStripeCount - 1ull);
                    for (UINT64 s = 0ull; s < kStripeCount; ++s) {
                        HashUmaRangeUnchecked(subSrc + interiorStart + s * step, kStripeBytes, a0, a1, a2, a3);
                    }
                }
                HashUmaRangeUnchecked(subSrc + (subCopyBytes - kEdgeBytes), kEdgeBytes, a0, a1, a2, a3);
            }
        }
        CaptureBoundarySamplesUnchecked(src + subRelOffset, subCopyBytes, outSubSamples);
        if (outChunkHashes && maxChunkHashes > 0u) {
            const UINT64 totalChunks = (totalCopyBytes + kChunkBytes - 1ull) / kChunkBytes;
            if (totalChunks <= maxChunkHashes) {
                for (UINT64 c = 0ull; c < totalChunks; ++c) {
                    const UINT64 cOff = c * kChunkBytes;
                    const UINT64 cLen = (std::min)(kChunkBytes, totalCopyBytes - cOff);
                    outChunkHashes[c] = HashChunk4KUnchecked(src + cOff, cLen);
                }
                outChunkCount = static_cast<uint16_t>(totalChunks);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outSubSamples = {};
        outChunkCount = 0u;
        return false;
    }

    FinalizeUmaDigest128(a0, a1, a2, a3, outSubLo, outSubHi);
    return true;
}

// Verifies covered 4 KiB chunks against a live span's recorded chunk hashes
// and computes the sub-range's 128-bit digest + boundary samples in one SEH guard.
// Returns 1 on match, 0 on content mismatch, -1 on SEH fault.
inline __declspec(noinline) int VerifySpanChunksAndHashSubSeh(
    UINT64 spanBaseAddr, UINT64 spanSizeBytes,
    const uint64_t* expectedChunkHashes, uint16_t chunkCount,
    UINT64 subRelOffset, UINT64 subCopyBytes, bool subFullHash,
    uint64_t& outSubLo, uint64_t& outSubHi,
    UmaBoundarySamples& outSubSamples) noexcept
{
    outSubLo = 0ull;
    outSubHi = 0ull;
    outSubSamples = {};
    if (spanBaseAddr == 0ull || !expectedChunkHashes || chunkCount == 0u ||
        subCopyBytes == 0ull || subRelOffset > spanSizeBytes ||
        subCopyBytes > spanSizeBytes - subRelOffset) {
        return -1;
    }
    const UINT64 maxAddress = static_cast<UINT64>((std::numeric_limits<uintptr_t>::max)());
    if (spanSizeBytes - 1ull > maxAddress - spanBaseAddr) {
        return -1;
    }
    constexpr UINT64 kChunkBytes = 4096ull;
    const UINT64 firstChunk = subRelOffset / kChunkBytes;
    const UINT64 lastChunk = (subRelOffset + subCopyBytes - 1ull) / kChunkBytes;
    if (lastChunk >= chunkCount) {
        return -1;
    }
    const auto* basePtr = reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(spanBaseAddr));
    constexpr uint64_t kP0 = 0x9E3779B185EBCA87ull;
    constexpr uint64_t kP1 = 0xC2B2AE3D27D4EB4Full;
    constexpr uint64_t kP2 = 0x165667B19E3779F9ull;
    uint64_t a0 = 0xCBF29CE484222325ull ^ subCopyBytes;
    uint64_t a1 = 0x9E3779B97F4A7C15ull ^ (subCopyBytes * kP0);
    uint64_t a2 = 0xBF58476D1CE4E5B9ull ^ (subCopyBytes * kP1);
    uint64_t a3 = 0x94D049BB133111EBull ^ (subCopyBytes * kP2);

    __try {
        for (UINT64 c = firstChunk; c <= lastChunk; ++c) {
            const UINT64 cOff = c * kChunkBytes;
            const UINT64 cLen = (std::min)(kChunkBytes, spanSizeBytes - cOff);
            if (HashChunk4KUnchecked(basePtr + cOff, cLen) != expectedChunkHashes[c]) {
                return 0;
            }
        }
        const std::byte* subSrc = basePtr + subRelOffset;
        constexpr UINT64 kEdgeBytes = 8192ull;
        constexpr UINT64 kStripeBytes = 256ull;
        constexpr UINT64 kStripeCount = 64ull;
        if (subFullHash || subCopyBytes <= (kEdgeBytes * 2ull + kStripeCount * kStripeBytes)) {
            HashUmaRangeUnchecked(subSrc, subCopyBytes, a0, a1, a2, a3);
        } else {
            HashUmaRangeUnchecked(subSrc, kEdgeBytes, a0, a1, a2, a3);
            const UINT64 interiorStart = kEdgeBytes;
            const UINT64 interiorSpan = subCopyBytes - kEdgeBytes * 2ull;
            if (interiorSpan >= kStripeBytes) {
                const UINT64 step = (interiorSpan - kStripeBytes) / (kStripeCount - 1ull);
                for (UINT64 s = 0ull; s < kStripeCount; ++s) {
                    HashUmaRangeUnchecked(subSrc + interiorStart + s * step, kStripeBytes, a0, a1, a2, a3);
                }
            }
            HashUmaRangeUnchecked(subSrc + (subCopyBytes - kEdgeBytes), kEdgeBytes, a0, a1, a2, a3);
        }
        CaptureBoundarySamplesUnchecked(subSrc, subCopyBytes, outSubSamples);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outSubSamples = {};
        return -1;
    }

    FinalizeUmaDigest128(a0, a1, a2, a3, outSubLo, outSubHi);
    return 1;
}

// Two-tier persistently-mapped UPLOAD slab pool for TranslatedOnlyMode UMA buffer SRVs.
// Avoids per-buffer CreateCommittedResource + 128 MiB umaBuffers_ thrashing during world streaming:
// - Static tier: lazily allocated 16 MiB slabs (up to 8 = 128 MiB), never overwritten in-place;
//   when full, seamlessly spills into the dynamic rotating ring instead of falling back to WDDM allocs.
// - Dynamic ring tier: up to 8 x 16 MiB lazy slabs for mutating per-frame buffers; slabs are only
//   recycled in-place when activeWriters == 0 and COM refcount == 1 (never overwriting in-flight GPU data).
// - 64-way SRWLOCK-sharded exact-key dedup + 64 KiB region dirty-interval coalescer; single-pass
//   fused copy+hash avoids double UMA reads and all CPU->UPLOAD copies run outside locks.
class UmaBufferSlabPool final {
public:
    static constexpr UINT64 kSlabBytes = 16ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxSlabBufferBytes = 4ull * 1024ull * 1024ull;
    static constexpr size_t kMaxStaticSlabs = 8u;
    static constexpr size_t kDynamicSlabCount = 8u;
    static constexpr size_t kIndexShardCount = 64u;
    static constexpr size_t kMaxShardEntries = 4096u;
    static constexpr size_t kRegionShardCount = 64u;
    static constexpr size_t kMaxRegionSpans = 8u;
    static constexpr size_t kMaxRegionDirtyIntervals = 8u;
    static constexpr UINT64 kRegionBucketBytes = 65536ull;
    static constexpr UINT64 kMaxCoalescedSpanBytes = 65536ull;
    static constexpr UINT64 kDirtyMergeGapBytes = 4096ull;
    static constexpr uint16_t kMaxTrackedChunks = 16u; // 16 x 4 KiB = 64 KiB
    static_assert((kIndexShardCount & (kIndexShardCount - 1u)) == 0u);
    static_assert((kRegionShardCount & (kRegionShardCount - 1u)) == 0u);

    static UmaBufferSlabPool& Instance() noexcept
    {
        static auto* s_instance = new UmaBufferSlabPool();
        return *s_instance;
    }

    bool IsLiveGeneration(const void* ownerResolver,
                          ID3D12Device* device,
                          UINT64 ownerEpoch,
                          bool isDynamic,
                          uint32_t slabIdx,
                          uint64_t expectedGen) const noexcept
    {
        if (expectedGen == 0ull ||
            ownerResolver_.load(std::memory_order_acquire) != ownerResolver ||
            ownerDevice_.load(std::memory_order_acquire) != device ||
            ownerEpoch_.load(std::memory_order_acquire) != ownerEpoch) {
            return false;
        }
        return IsSlabGenLive(isDynamic, slabIdx, expectedGen);
    }

    bool Acquire(const void* ownerResolver,
                 ID3D12Device* device,
                 UINT64 ownerEpoch,
                 UINT64 cpuAddr,
                 UINT64 copyBytes,
                 UINT elemBytes,
                 D3D12_BUFFER_SRV_FLAGS flags,
                 Microsoft::WRL::ComPtr<ID3D12Resource>& outResource,
                 UINT64& outFirstElement,
                 bool* outSlabIsDynamic = nullptr,
                 uint32_t* outSlabIdx = nullptr,
                 uint64_t* outSlabGen = nullptr,
                 bool* outHasDigest = nullptr,
                 uint64_t* outDigestLo = nullptr,
                 uint64_t* outDigestHi = nullptr) noexcept
    {
        outResource.Reset();
        outFirstElement = 0ull;
        if (outSlabIsDynamic) {
            *outSlabIsDynamic = false;
        }
        if (outSlabIdx) {
            *outSlabIdx = 0u;
        }
        if (outSlabGen) {
            *outSlabGen = 0ull;
        }
        if (outHasDigest) {
            *outHasDigest = false;
        }
        if (outDigestLo) {
            *outDigestLo = 0ull;
        }
        if (outDigestHi) {
            *outDigestHi = 0ull;
        }
        if (!ownerResolver || !device || cpuAddr == 0ull ||
            copyBytes == 0ull || copyBytes > kMaxSlabBufferBytes ||
            elemBytes == 0u || (copyBytes % elemBytes) != 0ull) {
            return false;
        }
        const UINT64 alignBytes = ComputeSrvBufferSlabAlign(elemBytes, flags);
        if (alignBytes == 0ull || alignBytes > kSlabBytes || copyBytes > kSlabBytes) {
            return false;
        }

        // Reset pool cleanly if resolver/device changed or Clear() bumped ownerEpoch.
        if (ownerResolver_.load(std::memory_order_acquire) != ownerResolver ||
            ownerDevice_.load(std::memory_order_acquire) != device ||
            ownerEpoch_.load(std::memory_order_acquire) != ownerEpoch) {
            EnsureOwner(ownerResolver, device, ownerEpoch);
        }

        constexpr UINT64 kFullDigestMaxBytes = 64ull * 1024ull;
        const bool fullDigest = (copyBytes <= kFullDigestMaxBytes);
        const IndexKey key{cpuAddr, copyBytes};
        const size_t shardIdx = HashIndexKey(key) & (kIndexShardCount - 1u);
        IndexShard& shard = indexShards_[shardIdx];
        bool seenBeforeWithDifferentContent = false;
        bool haveCachedEntry = false;
        IndexEntry cachedEntry{};
        {
            SharedSrwLockGuard readGuard(shard.lock);
            const auto it = shard.entries.find(key);
            if (it != shard.entries.end()) {
                cachedEntry = it->second;
                haveCachedEntry = true;
            }
        }

        // 1) Fast exact-key reuse: check boundary samples first to skip full 64 KiB hash on mutation.
        if (haveCachedEntry && cachedEntry.hasDigest) {
            const bool entryLiveAndAligned =
                (cachedEntry.byteOffset % alignBytes) == 0ull &&
                IsSlabGenLive(cachedEntry.isDynamic, cachedEntry.slabIdx, cachedEntry.slabGen);
            int sampleStatus = 1;
            if (cachedEntry.samples.valid) {
                sampleStatus = VerifyUmaBoundarySamplesSeh(cpuAddr, copyBytes, cachedEntry.samples);
            }
            if (sampleStatus == 0) {
                seenBeforeWithDifferentContent = true;
            } else if (sampleStatus > 0 && entryLiveAndAligned) {
                uint64_t dLo = 0ull;
                uint64_t dHi = 0ull;
                if (SafeHashUmaBytes128(cpuAddr, copyBytes, fullDigest, dLo, dHi)) {
                    if (cachedEntry.digestLo == dLo && cachedEntry.digestHi == dHi) {
                        Microsoft::WRL::ComPtr<ID3D12Resource> hitRes;
                        if (TryGrabLiveSlab(cachedEntry.isDynamic, cachedEntry.slabIdx,
                                            cachedEntry.slabGen, hitRes)) {
                            outResource = std::move(hitRes);
                            outFirstElement = cachedEntry.byteOffset / static_cast<UINT64>(elemBytes);
                            if (outSlabIsDynamic) {
                                *outSlabIsDynamic = cachedEntry.isDynamic;
                            }
                            if (outSlabIdx) {
                                *outSlabIdx = cachedEntry.slabIdx;
                            }
                            if (outSlabGen) {
                                *outSlabGen = cachedEntry.slabGen;
                            }
                            if (outHasDigest) {
                                *outHasDigest = true;
                            }
                            if (outDigestLo) {
                                *outDigestLo = dLo;
                            }
                            if (outDigestHi) {
                                *outDigestHi = dHi;
                            }
                            return true;
                        }
                    } else {
                        seenBeforeWithDifferentContent = true;
                    }
                }
            } else if (sampleStatus > 0 && !entryLiveAndAligned) {
                seenBeforeWithDifferentContent = cachedEntry.isDynamic;
            }
        }

        // 2) Live covering-span reuse (sub-range inside an already-uploaded static or coalesced span).
        const UINT64 regionKey = cpuAddr >> 16u;
        const bool fitsSingleRegion =
            copyBytes <= kMaxCoalescedSpanBytes &&
            ((cpuAddr + copyBytes - 1ull) >> 16u) == regionKey;
        if (fitsSingleRegion) {
            UploadedSpan cover{};
            const bool hasSkipSlice = haveCachedEntry && seenBeforeWithDifferentContent;
            if (FindLiveCoveringSpan(regionKey, cpuAddr, copyBytes, alignBytes, cover,
                                     hasSkipSlice, cachedEntry.isDynamic, cachedEntry.slabIdx,
                                     cachedEntry.slabGen, cachedEntry.byteOffset)) {
                const UINT64 relOff = cpuAddr - cover.baseAddr;
                uint64_t subLo = 0ull;
                uint64_t subHi = 0ull;
                UmaBoundarySamples subSamples{};
                const int chunkMatch = VerifySpanChunksAndHashSubSeh(
                    cover.baseAddr, cover.sizeBytes,
                    cover.chunkHashes.data(), cover.chunkCount,
                    relOff, copyBytes, fullDigest,
                    subLo, subHi, subSamples);
                if (chunkMatch == 1) {
                    Microsoft::WRL::ComPtr<ID3D12Resource> hitRes;
                    if (TryGrabLiveSlab(cover.isDynamic, cover.slabIdx, cover.slabGen, hitRes)) {
                        const UINT64 subSlabOffset = cover.slabOffset + relOff;
                        InsertIndexEntry(shard, key, IndexEntry{
                            subSlabOffset, subLo, subHi, cover.slabGen, cover.slabIdx,
                            cover.isDynamic, true, subSamples});
                        outResource = std::move(hitRes);
                        outFirstElement = subSlabOffset / static_cast<UINT64>(elemBytes);
                        if (outSlabIsDynamic) {
                            *outSlabIsDynamic = cover.isDynamic;
                        }
                        if (outSlabIdx) {
                            *outSlabIdx = cover.slabIdx;
                        }
                        if (outSlabGen) {
                            *outSlabGen = cover.slabGen;
                        }
                        if (outHasDigest) {
                            *outHasDigest = true;
                        }
                        if (outDigestLo) {
                            *outDigestLo = subLo;
                        }
                        if (outDigestHi) {
                            *outDigestHi = subHi;
                        }
                        return true;
                    }
                } else if (chunkMatch == 0) {
                    seenBeforeWithDifferentContent = true;
                }
            }
        }

        // 3) For non-shareable transient data, merge overlapping/adjacent dirty intervals in the
        //    same 64 KiB region so sibling sub-views reuse a single coalesced dynamic upload.
        UINT64 uploadAddr = cpuAddr;
        UINT64 uploadBytes = copyBytes;
        if (seenBeforeWithDifferentContent && fitsSingleRegion) {
            UINT64 mergedStart = cpuAddr;
            UINT64 mergedEnd = cpuAddr + copyBytes;
            RecordAndMergeDirtyInterval(regionKey, cpuAddr, cpuAddr + copyBytes, mergedStart, mergedEnd);
            const UINT64 mergedBytes = mergedEnd - mergedStart;
            if (mergedBytes > copyBytes &&
                mergedBytes <= kMaxCoalescedSpanBytes &&
                ((cpuAddr - mergedStart) % alignBytes) == 0ull) {
                const auto mergedProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
                    mergedStart, static_cast<size_t>(mergedBytes));
                if (mergedProbe.readable) {
                    const UINT64 resolvedStart = mergedProbe.cpuVa ? mergedProbe.cpuVa : mergedStart;
                    if (resolvedStart == mergedStart) {
                        uploadAddr = mergedStart;
                        uploadBytes = mergedBytes;
                    }
                }
            }
        }

        Microsoft::WRL::ComPtr<ID3D12Resource> slabRes;
        std::byte* slabMapped = nullptr;
        UINT64 allocOffset = 0ull;
        uint32_t allocSlabIdx = 0u;
        uint64_t allocSlabGen = 0ull;
        bool useDynamicTier = seenBeforeWithDifferentContent;
        SlabWriterGuard writerGuard;
        if (!AllocateSlice(device, uploadBytes, alignBytes, useDynamicTier,
                           slabRes, slabMapped, allocOffset, allocSlabIdx, allocSlabGen, writerGuard)) {
            return false;
        }

        const UINT64 subRelOffset = cpuAddr - uploadAddr;
        uint64_t dLo = 0ull;
        uint64_t dHi = 0ull;
        UmaBoundarySamples samples{};
        std::array<uint64_t, kMaxTrackedChunks> chunkHashes{};
        uint16_t chunkCount = 0u;
        const bool trackChunks = fitsSingleRegion && (uploadBytes <= kMaxCoalescedSpanBytes);
        const bool hasDigest = CopyAndHashUmaToSlabSeh(
            uploadAddr, slabMapped + allocOffset, uploadBytes,
            subRelOffset, copyBytes, fullDigest,
            dLo, dHi, samples,
            trackChunks ? chunkHashes.data() : nullptr,
            trackChunks ? kMaxTrackedChunks : 0u,
            chunkCount);
        if (!hasDigest) {
            CopyUmaToSlab(uploadAddr, slabMapped + allocOffset, uploadBytes);
        }
        writerGuard.Release();

        const UINT64 subSlabOffset = allocOffset + subRelOffset;
        if (hasDigest) {
            InsertIndexEntry(shard, key, IndexEntry{
                subSlabOffset, dLo, dHi, allocSlabGen, allocSlabIdx, useDynamicTier, true, samples});
            if (trackChunks && chunkCount > 0u) {
                RecordUploadedSpan(
                    regionKey, uploadAddr, uploadBytes, allocOffset,
                    allocSlabGen, allocSlabIdx, useDynamicTier, chunkHashes, chunkCount);
            }
        }

        outResource = std::move(slabRes);
        outFirstElement = subSlabOffset / static_cast<UINT64>(elemBytes);
        if (outSlabIsDynamic) {
            *outSlabIsDynamic = useDynamicTier;
        }
        if (outSlabIdx) {
            *outSlabIdx = allocSlabIdx;
        }
        if (outSlabGen) {
            *outSlabGen = allocSlabGen;
        }
        if (outHasDigest) {
            *outHasDigest = hasDigest;
        }
        if (outDigestLo) {
            *outDigestLo = dLo;
        }
        if (outDigestHi) {
            *outDigestHi = dHi;
        }
        return true;
    }

private:
    struct Slab {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        std::byte* mapped = nullptr;
        UINT64 cursor = 0ull;
        std::atomic<uint64_t> generation{0ull};
        std::atomic<uint32_t> activeWriters{0u};
    };

    class SlabWriterGuard final {
    public:
        SlabWriterGuard() noexcept = default;
        explicit SlabWriterGuard(std::atomic<uint32_t>* counter) noexcept : counter_(counter) {}
        ~SlabWriterGuard() noexcept { Release(); }
        SlabWriterGuard(const SlabWriterGuard&) = delete;
        SlabWriterGuard& operator=(const SlabWriterGuard&) = delete;
        SlabWriterGuard(SlabWriterGuard&& o) noexcept : counter_(std::exchange(o.counter_, nullptr)) {}
        SlabWriterGuard& operator=(SlabWriterGuard&& o) noexcept
        {
            if (this != &o) {
                Release();
                counter_ = std::exchange(o.counter_, nullptr);
            }
            return *this;
        }
        void Release() noexcept
        {
            if (counter_) {
                counter_->fetch_sub(1u, std::memory_order_release);
                counter_ = nullptr;
            }
        }
    private:
        std::atomic<uint32_t>* counter_ = nullptr;
    };

    struct IndexKey {
        UINT64 cpuAddr = 0ull;
        UINT64 copyBytes = 0ull;
        bool operator==(const IndexKey& o) const noexcept
        {
            return cpuAddr == o.cpuAddr && copyBytes == o.copyBytes;
        }
    };

    struct IndexKeyHash {
        size_t operator()(const IndexKey& k) const noexcept
        {
            uint64_t h = k.cpuAddr ^ (k.copyBytes * 0x9E3779B97F4A7C15ull);
            h ^= h >> 33u;
            h *= 0xFF51AFD7ED558CCDull;
            h ^= h >> 33u;
            return static_cast<size_t>(h);
        }
    };

    struct IndexEntry {
        UINT64 byteOffset = 0ull;
        uint64_t digestLo = 0ull;
        uint64_t digestHi = 0ull;
        uint64_t slabGen = 0ull;
        uint32_t slabIdx = 0u;
        bool isDynamic = false;
        bool hasDigest = false;
        UmaBoundarySamples samples{};
    };

    struct IndexShard {
        SRWLOCK lock = SRWLOCK_INIT;
        std::unordered_map<IndexKey, IndexEntry, IndexKeyHash> entries;
    };

    struct UploadedSpan {
        UINT64 regionKey = 0ull;
        UINT64 baseAddr = 0ull;
        UINT64 sizeBytes = 0ull;
        UINT64 slabOffset = 0ull;
        uint64_t slabGen = 0ull;
        uint32_t slabIdx = 0u;
        bool isDynamic = false;
        uint16_t chunkCount = 0u;
        std::array<uint64_t, kMaxTrackedChunks> chunkHashes{};
    };

    struct DirtyInterval {
        UINT64 regionKey = 0ull;
        UINT64 start = 0ull;
        UINT64 end = 0ull;
    };

    struct RegionCoalesceShard {
        SRWLOCK lock = SRWLOCK_INIT;
        std::array<UploadedSpan, kMaxRegionSpans> spans{};
        uint32_t nextSpanSlot = 0u;
        std::array<DirtyInterval, kMaxRegionDirtyIntervals> dirty{};
        uint32_t dirtyCount = 0u;
    };

    static size_t HashIndexKey(const IndexKey& k) noexcept
    {
        return IndexKeyHash{}(k);
    }

    void InsertIndexEntry(IndexShard& shard, const IndexKey& key, const IndexEntry& entry) noexcept
    {
        ExclusiveSrwLockGuard writeGuard(shard.lock);
        try {
            if (shard.entries.size() >= kMaxShardEntries) {
                for (auto it = shard.entries.begin(); it != shard.entries.end(); ) {
                    if (!IsSlabGenLive(it->second.isDynamic, it->second.slabIdx, it->second.slabGen)) {
                        it = shard.entries.erase(it);
                    } else {
                        ++it;
                    }
                }
                if (shard.entries.size() >= kMaxShardEntries) {
                    for (auto it = shard.entries.begin(); it != shard.entries.end(); ) {
                        if (it->second.isDynamic) {
                            it = shard.entries.erase(it);
                        } else {
                            ++it;
                        }
                    }
                }
                if (shard.entries.size() >= kMaxShardEntries) {
                    const size_t targetEvict = shard.entries.size() / 2u;
                    size_t evicted = 0u;
                    for (auto it = shard.entries.begin();
                         it != shard.entries.end() && evicted < targetEvict;
                         ++evicted) {
                        it = shard.entries.erase(it);
                    }
                }
            }
            shard.entries[key] = entry;
        } catch (...) {
        }
    }

    bool FindLiveCoveringSpan(UINT64 regionKey, UINT64 cpuAddr, UINT64 copyBytes,
                              UINT64 alignBytes, UploadedSpan& outSpan,
                              bool hasSkipSlice = false, bool skipIsDynamic = false,
                              uint32_t skipSlabIdx = 0u, uint64_t skipSlabGen = 0ull,
                              UINT64 skipByteOffset = 0ull) const noexcept
    {
        const RegionCoalesceShard& rShard = regionShards_[regionKey & (kRegionShardCount - 1u)];
        SharedSrwLockGuard readGuard(const_cast<SRWLOCK&>(rShard.lock));
        for (size_t step = 0u; step < kMaxRegionSpans; ++step) {
            const size_t slotIdx =
                (static_cast<size_t>(rShard.nextSpanSlot) + kMaxRegionSpans - 1u - step) % kMaxRegionSpans;
            const UploadedSpan& sp = rShard.spans[slotIdx];
            if (sp.chunkCount == 0u || sp.regionKey != regionKey || sp.sizeBytes < copyBytes) {
                continue;
            }
            if (cpuAddr < sp.baseAddr || (cpuAddr - sp.baseAddr) > (sp.sizeBytes - copyBytes)) {
                continue;
            }
            const UINT64 relOff = cpuAddr - sp.baseAddr;
            if (hasSkipSlice &&
                sp.isDynamic == skipIsDynamic &&
                sp.slabIdx == skipSlabIdx &&
                sp.slabGen == skipSlabGen &&
                (sp.slabOffset + relOff) == skipByteOffset) {
                continue;
            }
            if (((sp.slabOffset + relOff) % alignBytes) != 0ull) {
                continue;
            }
            if (!IsSlabGenLive(sp.isDynamic, sp.slabIdx, sp.slabGen)) {
                continue;
            }
            constexpr UINT64 kChunkBytes = 4096ull;
            const UINT64 firstChunk = relOff / kChunkBytes;
            const UINT64 lastChunk = (relOff + copyBytes - 1ull) / kChunkBytes;
            const UINT64 checkEnd = (std::min)((lastChunk + 1ull) * kChunkBytes, sp.sizeBytes);
            const UINT64 checkBytes = checkEnd - (firstChunk * kChunkBytes);
            if (checkBytes > (std::max)(copyBytes * 2ull, kChunkBytes)) {
                continue;
            }
            outSpan = sp;
            return true;
        }
        return false;
    }

    void RecordUploadedSpan(UINT64 regionKey, UINT64 baseAddr, UINT64 sizeBytes,
                            UINT64 slabOffset, uint64_t slabGen, uint32_t slabIdx,
                            bool isDynamic,
                            const std::array<uint64_t, kMaxTrackedChunks>& chunkHashes,
                            uint16_t chunkCount) noexcept
    {
        RegionCoalesceShard& rShard = regionShards_[regionKey & (kRegionShardCount - 1u)];
        ExclusiveSrwLockGuard writeGuard(rShard.lock);
        if (isDynamic) {
            const UINT64 newEnd = baseAddr + sizeBytes;
            for (size_t i = 0u; i < kMaxRegionSpans; ++i) {
                UploadedSpan& existing = rShard.spans[i];
                if (existing.chunkCount == 0u || existing.regionKey != regionKey) {
                    continue;
                }
                const UINT64 exEnd = existing.baseAddr + existing.sizeBytes;
                if (existing.baseAddr < newEnd && baseAddr < exEnd) {
                    existing.chunkCount = 0u;
                }
            }
        }
        size_t targetSlot = static_cast<size_t>(rShard.nextSpanSlot % kMaxRegionSpans);
        for (size_t i = 0u; i < kMaxRegionSpans; ++i) {
            const UploadedSpan& existing = rShard.spans[i];
            if (existing.chunkCount == 0u ||
                (existing.regionKey == regionKey && existing.baseAddr == baseAddr && existing.sizeBytes == sizeBytes) ||
                !IsSlabGenLive(existing.isDynamic, existing.slabIdx, existing.slabGen)) {
                targetSlot = i;
                break;
            }
        }
        rShard.spans[targetSlot] = UploadedSpan{
            regionKey, baseAddr, sizeBytes, slabOffset, slabGen, slabIdx, isDynamic, chunkCount, chunkHashes};
        rShard.nextSpanSlot = static_cast<uint32_t>((targetSlot + 1u) % kMaxRegionSpans);
    }

    void RecordAndMergeDirtyInterval(UINT64 regionKey, UINT64 reqStart, UINT64 reqEnd,
                                     UINT64& outMergedStart, UINT64& outMergedEnd) noexcept
    {
        outMergedStart = reqStart;
        outMergedEnd = reqEnd;
        RegionCoalesceShard& rShard = regionShards_[regionKey & (kRegionShardCount - 1u)];
        ExclusiveSrwLockGuard writeGuard(rShard.lock);
        UINT64 mStart = reqStart;
        UINT64 mEnd = reqEnd;
        uint32_t writePos = 0u;
        for (uint32_t i = 0u; i < rShard.dirtyCount && i < kMaxRegionDirtyIntervals; ++i) {
            const DirtyInterval cur = rShard.dirty[i];
            if (cur.regionKey == regionKey &&
                cur.start <= mEnd + kDirtyMergeGapBytes &&
                mStart <= cur.end + kDirtyMergeGapBytes) {
                const UINT64 candStart = (std::min)(mStart, cur.start);
                const UINT64 candEnd = (std::max)(mEnd, cur.end);
                if ((candEnd - candStart) <= kMaxCoalescedSpanBytes) {
                    mStart = candStart;
                    mEnd = candEnd;
                    continue;
                }
            }
            if (writePos != i) {
                rShard.dirty[writePos] = cur;
            }
            ++writePos;
        }
        if (writePos >= kMaxRegionDirtyIntervals) {
            for (uint32_t i = 1u; i < kMaxRegionDirtyIntervals; ++i) {
                rShard.dirty[i - 1u] = rShard.dirty[i];
            }
            writePos = static_cast<uint32_t>(kMaxRegionDirtyIntervals - 1u);
        }
        rShard.dirty[writePos++] = DirtyInterval{regionKey, mStart, mEnd};
        rShard.dirtyCount = writePos;
        outMergedStart = mStart;
        outMergedEnd = mEnd;
    }
    static void CopyUmaToSlab(UINT64 cpuAddr, std::byte* dstBytes, UINT64 copyBytes) noexcept
    {
        if (SafeSehReadAddress(cpuAddr, dstBytes, static_cast<size_t>(copyBytes))) {
            return;
        }
        UINT64 copied = 0ull;
        constexpr UINT64 kPageChunk = 4096ull;
        while (copied < copyBytes) {
            const UINT64 curAddr = cpuAddr + copied;
            const UINT64 toPageEnd = kPageChunk - (curAddr & (kPageChunk - 1ull));
            const UINT64 chunk = (std::min)(copyBytes - copied, toPageEnd);
            if (!SafeSehReadAddress(curAddr, dstBytes + copied, static_cast<size_t>(chunk))) {
                break;
            }
            copied += chunk;
        }
        if (copied < copyBytes) {
            std::memset(dstBytes + copied, 0, static_cast<size_t>(copyBytes - copied));
        }
    }

    static HRESULT CreateMappedSlab(ID3D12Device* device,
                                    Microsoft::WRL::ComPtr<ID3D12Resource>& outRes,
                                    std::byte*& outMapped) noexcept
    {
        outRes.Reset();
        outMapped = nullptr;
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                         D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, kSlabBytes, 1, 1, 1,
                                       DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                       D3D12_RESOURCE_FLAG_NONE};
        Microsoft::WRL::ComPtr<ID3D12Resource> created;
        const HRESULT hr = device->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
            IID_PPV_ARGS(created.GetAddressOf()));
        if (FAILED(hr) || !created) {
            return FAILED(hr) ? hr : E_FAIL;
        }
        const D3D12_RANGE noRead{0, 0};
        void* mapped = nullptr;
        const HRESULT mapHr = created->Map(0, &noRead, &mapped);
        if (FAILED(mapHr) || !mapped) {
            return FAILED(mapHr) ? mapHr : E_FAIL;
        }
        outRes = std::move(created);
        outMapped = static_cast<std::byte*>(mapped);
        return S_OK;
    }

    void EnsureOwner(const void* ownerResolver, ID3D12Device* device, UINT64 ownerEpoch) noexcept
    {
        ExclusiveSrwLockGuard lock(allocLock_);
        if (ownerResolver_.load(std::memory_order_relaxed) == ownerResolver &&
            ownerDevice_.load(std::memory_order_relaxed) == device &&
            ownerEpoch_.load(std::memory_order_relaxed) == ownerEpoch) {
            return;
        }
        for (auto& shard : indexShards_) {
            ExclusiveSrwLockGuard writeGuard(shard.lock);
            shard.entries.clear();
        }
        for (auto& rShard : regionShards_) {
            ExclusiveSrwLockGuard writeGuard(rShard.lock);
            rShard.spans = {};
            rShard.nextSpanSlot = 0u;
            rShard.dirty = {};
            rShard.dirtyCount = 0u;
        }
        for (auto& s : staticSlabs_) {
            s.generation.fetch_add(1ull, std::memory_order_release);
            s.resource.Reset();
            s.mapped = nullptr;
            s.cursor = 0ull;
        }
        for (auto& s : dynamicSlabs_) {
            s.generation.fetch_add(1ull, std::memory_order_release);
            s.resource.Reset();
            s.mapped = nullptr;
            s.cursor = 0ull;
        }
        activeStaticSlab_ = 0u;
        activeDynamicSlab_ = 0u;
        ownerResolver_.store(ownerResolver, std::memory_order_relaxed);
        ownerDevice_.store(device, std::memory_order_relaxed);
        ownerEpoch_.store(ownerEpoch, std::memory_order_release);
    }

    bool IsSlabGenLive(bool isDynamic, uint32_t slabIdx, uint64_t expectedGen) const noexcept
    {
        if (expectedGen == 0ull) {
            return false;
        }
        if (isDynamic) {
            return slabIdx < kDynamicSlabCount &&
                   dynamicSlabs_[slabIdx].generation.load(std::memory_order_acquire) == expectedGen;
        }
        return slabIdx < kMaxStaticSlabs &&
               staticSlabs_[slabIdx].generation.load(std::memory_order_acquire) == expectedGen;
    }

    bool TryGrabLiveSlab(bool isDynamic, uint32_t slabIdx, uint64_t expectedGen,
                         Microsoft::WRL::ComPtr<ID3D12Resource>& outRes) noexcept
    {
        if (!IsSlabGenLive(isDynamic, slabIdx, expectedGen)) {
            return false;
        }
        SharedSrwLockGuard lock(allocLock_);
        if (!IsSlabGenLive(isDynamic, slabIdx, expectedGen)) {
            return false;
        }
        const Slab& s = isDynamic ? dynamicSlabs_[slabIdx] : staticSlabs_[slabIdx];
        if (!s.resource) {
            return false;
        }
        outRes = s.resource;
        return true;
    }

    bool AllocateSlice(ID3D12Device* device,
                       UINT64 copyBytes,
                       UINT64 alignBytes,
                       bool& inOutIsDynamic,
                       Microsoft::WRL::ComPtr<ID3D12Resource>& outRes,
                       std::byte*& outMapped,
                       UINT64& outOffset,
                       uint32_t& outSlabIdx,
                       uint64_t& outSlabGen,
                       SlabWriterGuard& outWriterGuard) noexcept
    {
        auto alignUp = [](UINT64 v, UINT64 align) noexcept -> UINT64 {
            const UINT64 rem = v % align;
            return rem ? (v + (align - rem)) : v;
        };

        struct UniqueExclusiveSrwLock {
            SRWLOCK* srw_ = nullptr;
            bool owned = false;
            explicit UniqueExclusiveSrwLock(SRWLOCK& l) noexcept : srw_(&l), owned(true)
            {
                AcquireSRWLockExclusive(srw_);
            }
            void Unlock() noexcept
            {
                if (owned) {
                    owned = false;
                    ReleaseSRWLockExclusive(srw_);
                }
            }
            void Lock() noexcept
            {
                if (!owned) {
                    AcquireSRWLockExclusive(srw_);
                    owned = true;
                }
            }
            ~UniqueExclusiveSrwLock() noexcept
            {
                Unlock();
            }
        } lock(allocLock_);

        if (!inOutIsDynamic) {
            while (activeStaticSlab_ < kMaxStaticSlabs) {
                Slab& s = staticSlabs_[activeStaticSlab_];
                if (!s.resource) {
                    const size_t targetIdx = activeStaticSlab_;
                    lock.Unlock();
                    Microsoft::WRL::ComPtr<ID3D12Resource> created;
                    std::byte* mapped = nullptr;
                    if (FAILED(CreateMappedSlab(device, created, mapped)) || !created || !mapped) {
                        return false;
                    }
                    lock.Lock();
                    if (ownerDevice_.load(std::memory_order_relaxed) != device) {
                        return false;
                    }
                    if (activeStaticSlab_ != targetIdx) {
                        continue;
                    }
                    Slab& sAfter = staticSlabs_[targetIdx];
                    if (!sAfter.resource) {
                        sAfter.resource = std::move(created);
                        sAfter.mapped = mapped;
                        sAfter.cursor = 0ull;
                        sAfter.generation.fetch_add(1ull, std::memory_order_release);
                    }
                }
                Slab& cur = staticSlabs_[activeStaticSlab_];
                const UINT64 off = alignUp(cur.cursor, alignBytes);
                if (off <= kSlabBytes && copyBytes <= kSlabBytes - off) {
                    cur.cursor = off + copyBytes;
                    cur.activeWriters.fetch_add(1u, std::memory_order_acq_rel);
                    outWriterGuard = SlabWriterGuard(&cur.activeWriters);
                    outRes = cur.resource;
                    outMapped = cur.mapped;
                    outOffset = off;
                    outSlabIdx = static_cast<uint32_t>(activeStaticSlab_);
                    outSlabGen = cur.generation.load(std::memory_order_acquire);
                    return true;
                }
                ++activeStaticSlab_;
            }
            // Static slabs full: seamlessly spill into the dynamic rotating ring
            // instead of returning false and thrashing per-buffer WDDM allocations.
            inOutIsDynamic = true;
        }

        for (size_t attempt = 0u; attempt < 2u; ++attempt) {
            const size_t idx = activeDynamicSlab_ % kDynamicSlabCount;
            Slab& s = dynamicSlabs_[idx];
            if (!s.resource) {
                lock.Unlock();
                Microsoft::WRL::ComPtr<ID3D12Resource> created;
                std::byte* mapped = nullptr;
                if (FAILED(CreateMappedSlab(device, created, mapped)) || !created || !mapped) {
                    return false;
                }
                lock.Lock();
                if (ownerDevice_.load(std::memory_order_relaxed) != device) {
                    return false;
                }
                Slab& sAfter = dynamicSlabs_[idx];
                if (!sAfter.resource) {
                    sAfter.resource = std::move(created);
                    sAfter.mapped = mapped;
                    sAfter.cursor = 0ull;
                    sAfter.generation.fetch_add(1ull, std::memory_order_release);
                }
            }
            Slab& cur = dynamicSlabs_[idx];
            const UINT64 off = alignUp(cur.cursor, alignBytes);
            if (off <= kSlabBytes && copyBytes <= kSlabBytes - off) {
                cur.cursor = off + copyBytes;
                cur.activeWriters.fetch_add(1u, std::memory_order_acq_rel);
                outWriterGuard = SlabWriterGuard(&cur.activeWriters);
                outRes = cur.resource;
                outMapped = cur.mapped;
                outOffset = off;
                outSlabIdx = static_cast<uint32_t>(idx);
                outSlabGen = cur.generation.load(std::memory_order_acquire);
                return true;
            }
            // Only recycle a dynamic slab in-place when zero CPU writers and zero GPU/descriptor
            // holders remain (activeWriters == 0 && COM refcount == 1). Otherwise detach an idle-writer
            // slot safely and allocate a fresh mapped slab so in-flight GPU reads are never overwritten.
            size_t reusableIdx = kDynamicSlabCount;
            size_t detachableIdx = kDynamicSlabCount;
            for (size_t step = 1u; step < kDynamicSlabCount; ++step) {
                const size_t cand = (idx + step) % kDynamicSlabCount;
                const Slab& cs = dynamicSlabs_[cand];
                if (cs.activeWriters.load(std::memory_order_acquire) != 0u) {
                    continue;
                }
                if (!cs.resource || ProbeUploadComRefCount(cs.resource.Get()) == 1u) {
                    reusableIdx = cand;
                    break;
                }
                if (detachableIdx == kDynamicSlabCount) {
                    detachableIdx = cand;
                }
            }
            if (reusableIdx < kDynamicSlabCount) {
                activeDynamicSlab_ = reusableIdx;
                Slab& next = dynamicSlabs_[activeDynamicSlab_];
                next.cursor = 0ull;
                next.generation.fetch_add(1ull, std::memory_order_release);
            } else if (detachableIdx < kDynamicSlabCount) {
                activeDynamicSlab_ = detachableIdx;
                Slab& next = dynamicSlabs_[activeDynamicSlab_];
                Microsoft::WRL::ComPtr<ID3D12Resource> busyOld = std::move(next.resource);
                next.mapped = nullptr;
                next.cursor = 0ull;
                next.generation.fetch_add(1ull, std::memory_order_release);
                lock.Unlock();
                if (busyOld) {
                    busyOld->Unmap(0, nullptr);
                    busyOld.Reset();
                }
                lock.Lock();
            } else {
                return false;
            }
        }
        return false;
    }

    std::atomic<const void*> ownerResolver_{nullptr};
    std::atomic<ID3D12Device*> ownerDevice_{nullptr};
    std::atomic<UINT64> ownerEpoch_{0ull};
    SRWLOCK allocLock_ = SRWLOCK_INIT;
    std::array<Slab, kMaxStaticSlabs> staticSlabs_{};
    std::array<Slab, kDynamicSlabCount> dynamicSlabs_{};
    size_t activeStaticSlab_ = 0u;
    size_t activeDynamicSlab_ = 0u;
    std::array<IndexShard, kIndexShardCount> indexShards_{};
    std::array<RegionCoalesceShard, kRegionShardCount> regionShards_{};
};

} // namespace srv_backing

inline HRESULT ScarlettSrvBackingResolver::Decode(
    const void* resourceInfo, const void* viewInfo,
    ScarlettDescriptorBridge::NativeSrv& out) noexcept
{
    return Decode(resourceInfo, viewInfo, out, nullptr, nullptr);
}

inline HRESULT ScarlettSrvBackingResolver::Decode(
    const void* resourceInfo, const void* viewInfo,
    ScarlettDescriptorBridge::NativeSrv& out,
    DecodedBufferMeta* outBufMeta,
    DeferredUmaTextureDesc* outDeferredTex) noexcept
{
    out = {};
    if (outBufMeta) {
        *outBufMeta = {};
    }
    if (outDeferredTex) {
        *outDeferredTex = {};
    }
    if (!resourceInfo || !viewInfo) {
        RecordFailure();
        return E_POINTER;
    }
    if (!device_) {
        RecordFailure();
        return E_NOTIMPL;
    }

    std::array<std::byte, 64> resBuf{};
    std::array<std::byte, 64> viewBuf{};
    const auto& trusted = srv_backing::ThreadLocalTrustedDecodeBuffers();
    const bool useTrustedRes = (trusted.resPtr != nullptr && trusted.resPtr == resourceInfo &&
                                (trusted.resLen == 56u || trusted.resLen == 24u));
    const bool useTrustedView = (trusted.viewPtr != nullptr && trusted.viewPtr == viewInfo &&
                                 (trusted.viewLen == 64u || trusted.viewLen == 0x30u));
    const std::byte* resPtr = nullptr;
    const std::byte* viewPtr = nullptr;
    SIZE_T resRead = 0;
    if (useTrustedRes) {
        resPtr = static_cast<const std::byte*>(resourceInfo);
        resRead = trusted.resLen;
    } else if (srv_backing::SafeSehCopyMemory(resBuf.data(), resourceInfo, 56u)) {
        resPtr = resBuf.data();
        resRead = 56u;
    } else if (srv_backing::SafeSehCopyMemory(resBuf.data(), resourceInfo, 24u)) {
        resPtr = resBuf.data();
        resRead = 24u;
    } else {
        RecordFailure();
        return HRESULT_FROM_WIN32(ERROR_NOACCESS);
    }
    if (useTrustedView) {
        if (trusted.viewLen == 64u) {
            viewPtr = static_cast<const std::byte*>(viewInfo);
        } else {
            std::memcpy(viewBuf.data(), viewInfo, trusted.viewLen);
            viewPtr = viewBuf.data();
        }
    } else if (srv_backing::SafeSehCopyMemory(viewBuf.data(), viewInfo, 64u) ||
               srv_backing::SafeSehCopyMemory(viewBuf.data(), viewInfo, 0x30u)) {
        viewPtr = viewBuf.data();
    } else {
        RecordFailure();
        return HRESULT_FROM_WIN32(ERROR_NOACCESS);
    }

    const auto rawViewFmt = static_cast<DXGI_FORMAT>(srv_backing::ReadU32(viewPtr, 0x00));
    const auto viewDim = static_cast<D3D12_SRV_DIMENSION>(srv_backing::ReadU32(viewPtr, 0x04));
    const UINT rawMapping = srv_backing::ReadU32(viewPtr, 0x08);
    const UINT mapping = srv_backing::SanitizeComponentMapping(rawMapping);
    const UINT64 titleAddr = srv_backing::ReadU64(viewPtr, 0x28);
    if (!titleAddr) {
        if (viewDim == D3D12_SRV_DIMENSION_BUFFER) {
            const HRESULT hr = DecodeNullBufferSrv(viewPtr, rawViewFmt, mapping, out);
            if (FAILED(hr)) {
                RecordFailure();
            }
            return hr;
        }
        if (viewDim >= D3D12_SRV_DIMENSION_TEXTURE1D && viewDim <= D3D12_SRV_DIMENSION_TEXTURECUBEARRAY) {
            const HRESULT hr = DecodeNullTextureSrv(resPtr, resRead, viewPtr,
                                                    rawViewFmt, viewDim, mapping, out);
            if (FAILED(hr)) {
                RecordFailure();
            }
            return hr;
        }
        RecordFailure();
        return E_NOTIMPL;
    }

    if (viewDim == D3D12_SRV_DIMENSION_BUFFER) {
        const HRESULT hr = DecodeBufferSrv(resPtr, resRead, viewPtr, rawViewFmt,
                                           mapping, titleAddr, out, outBufMeta);
        if (FAILED(hr)) {
            RecordFailure();
        }
        return hr;
    }

    if (viewDim >= D3D12_SRV_DIMENSION_TEXTURE1D && viewDim <= D3D12_SRV_DIMENSION_TEXTURECUBEARRAY) {
        const HRESULT hr = DecodeTextureSrv(resPtr, resRead, viewPtr, rawViewFmt,
                                            viewDim, mapping, titleAddr, out, outDeferredTex);
        if (FAILED(hr)) {
            RecordFailure();
        }
        return hr;
    }

    RecordFailure();
    return E_NOTIMPL;
}

inline HRESULT ScarlettSrvBackingResolver::DecodeNullBufferSrv(
    const std::byte* viewBuf, DXGI_FORMAT rawViewFmt, UINT mapping,
    ScarlettDescriptorBridge::NativeSrv& out) noexcept
{
    const UINT numElements = srv_backing::ReadU32(viewBuf, 0x18);
    const UINT stride = srv_backing::ReadU32(viewBuf, 0x1C);
    const auto flags = static_cast<D3D12_BUFFER_SRV_FLAGS>(srv_backing::ReadU32(viewBuf, 0x20));
    DXGI_FORMAT viewFmt = srv_backing::TranslateScarlettSrvFormat(rawViewFmt);

    if ((flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0u) {
        // Desktop D3D12 allows R32_TYPELESS + RAW on a null resource or fallback buffer;
        // bind the zeroed fallback buffer to keep RAW ByteAddressBuffer reads valid on all tiers.
        Microsoft::WRL::ComPtr<ID3D12Resource> fallback;
        const HRESULT fbHr = GetOrCreateFallbackBuffer(fallback);
        if (FAILED(fbHr) || !fallback) {
            return FAILED(fbHr) ? fbHr : E_FAIL;
        }
        const UINT maxElems = static_cast<UINT>(kFallbackBufferBytes / 4ull);
        out.resource = std::move(fallback);
        out.useDefaultDesc = false;
        out.desc.Format = DXGI_FORMAT_R32_TYPELESS;
        out.desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        out.desc.Shader4ComponentMapping = mapping;
        out.desc.Buffer = {0ull, (std::max)(1u, (std::min)(numElements ? numElements : 1u, maxElems)),
                           0u, D3D12_BUFFER_SRV_FLAG_RAW};
        bufNullDesc_.fetch_add(1u, std::memory_order_relaxed);
        if (auto* srcOut = srv_backing::ThreadLocalTrustedDecodeBuffers().bufSourceOut) {
            srcOut->source = srv_backing::DecodedBufferSource::Null;
        }
        return S_OK;
    }

    if (viewFmt == DXGI_FORMAT_UNKNOWN) {
        // Desktop D3D12 Debug Layer forbids Format == DXGI_FORMAT_UNKNOWN with pResource == nullptr.
        if (stride > 0u && stride <= D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES &&
            stride <= kFallbackBufferBytes) {
            Microsoft::WRL::ComPtr<ID3D12Resource> fallback;
            const HRESULT fbHr = GetOrCreateFallbackBuffer(fallback);
            if (SUCCEEDED(fbHr) && fallback) {
                const UINT maxElems = static_cast<UINT>((std::max)(1ull, kFallbackBufferBytes / stride));
                out.resource = std::move(fallback);
                out.useDefaultDesc = false;
                out.desc.Format = DXGI_FORMAT_UNKNOWN;
                out.desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                out.desc.Shader4ComponentMapping = mapping;
                out.desc.Buffer = {0ull, (std::max)(1u, (std::min)(numElements ? numElements : 1u, maxElems)),
                                   stride, D3D12_BUFFER_SRV_FLAG_NONE};
                bufNullDesc_.fetch_add(1u, std::memory_order_relaxed);
                if (auto* srcOut = srv_backing::ThreadLocalTrustedDecodeBuffers().bufSourceOut) {
                    srcOut->source = srv_backing::DecodedBufferSource::Null;
                }
                return S_OK;
            }
        }
        out.resource.Reset();
        out.useDefaultDesc = false;
        out.desc.Format = DXGI_FORMAT_R32_UINT;
        out.desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        out.desc.Shader4ComponentMapping = mapping;
        out.desc.Buffer = {0ull, 1u, 0u, D3D12_BUFFER_SRV_FLAG_NONE};
        bufNullDesc_.fetch_add(1u, std::memory_order_relaxed);
        if (auto* srcOut = srv_backing::ThreadLocalTrustedDecodeBuffers().bufSourceOut) {
            srcOut->source = srv_backing::DecodedBufferSource::Null;
        }
        return S_OK;
    }

    if (srv_backing::IsTypelessFormat(viewFmt)) {
        viewFmt = srv_backing::DefaultTypedSrvForTypeless(viewFmt);
    }
    if (!srv_backing::TypedBufferElementBytes(viewFmt) || !SupportsTypedBufferSrv(viewFmt)) {
        viewFmt = DXGI_FORMAT_R32_UINT;
    }
    constexpr UINT kMaxNullTypedBufferElements = 1u << 27u;
    const UINT clampedElems = (std::max)(1u, (std::min)(numElements ? numElements : 1u, kMaxNullTypedBufferElements));
    out.resource.Reset();
    out.useDefaultDesc = false;
    out.desc.Format = viewFmt;
    out.desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    out.desc.Shader4ComponentMapping = mapping;
    out.desc.Buffer = {0ull, clampedElems, 0u, D3D12_BUFFER_SRV_FLAG_NONE};
    bufNullDesc_.fetch_add(1u, std::memory_order_relaxed);
    if (auto* srcOut = srv_backing::ThreadLocalTrustedDecodeBuffers().bufSourceOut) {
        srcOut->source = srv_backing::DecodedBufferSource::Null;
    }
    return S_OK;
}

inline HRESULT ScarlettSrvBackingResolver::DecodeNullTextureSrv(
    const std::byte* resBuf, SIZE_T resRead, const std::byte* viewBuf,
    DXGI_FORMAT rawViewFmt, D3D12_SRV_DIMENSION viewDim, UINT mapping,
    ScarlettDescriptorBridge::NativeSrv& out) noexcept
{
    const D3D12_RESOURCE_DIMENSION expectedDim = srv_backing::ExpectedResourceDim(viewDim);
    if (expectedDim == D3D12_RESOURCE_DIMENSION_UNKNOWN) {
        return E_NOTIMPL;
    }
    DXGI_FORMAT finalFmt = srv_backing::TranslateScarlettSrvFormat(rawViewFmt);
    if (finalFmt == DXGI_FORMAT_UNKNOWN && resRead >= 0x24u) {
        finalFmt = srv_backing::TranslateScarlettSrvFormat(static_cast<DXGI_FORMAT>(srv_backing::ReadU32(resBuf, 0x20)));
    }
    if (srv_backing::IsTypelessFormat(finalFmt)) {
        finalFmt = srv_backing::DefaultTypedSrvForTypeless(finalFmt);
    }
    if (finalFmt == DXGI_FORMAT_UNKNOWN || !SupportsTextureSrv(expectedDim, finalFmt)) {
        finalFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    if ((viewDim == D3D12_SRV_DIMENSION_TEXTURE2DMS || viewDim == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY) &&
        !SupportsMsaaTextureSrv(finalFmt)) {
        finalFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    if (srv_backing::StencilPlaneSlice(finalFmt) != 0u &&
        viewDim != D3D12_SRV_DIMENSION_TEXTURE2D &&
        viewDim != D3D12_SRV_DIMENSION_TEXTURE2DARRAY) {
        finalFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    }

    const UINT reqField14 = srv_backing::ReadU32(viewBuf, 0x14);
    const UINT reqField1C = srv_backing::ReadU32(viewBuf, 0x1C);
    const UINT reqResDepthOrArray = (resRead >= 0x1Eu) ? static_cast<UINT>(srv_backing::ReadU16(resBuf, 0x1C)) : 1u;
    const UINT planeSlice = srv_backing::StencilPlaneSlice(finalFmt);

    out.resource.Reset();
    out.useDefaultDesc = false;
    out.desc = {};
    out.desc.Format = finalFmt;
    out.desc.ViewDimension = viewDim;
    out.desc.Shader4ComponentMapping = mapping;

    switch (viewDim) {
    case D3D12_SRV_DIMENSION_TEXTURE1D:
        out.desc.Texture1D.MostDetailedMip = 0u;
        out.desc.Texture1D.MipLevels = 1u;
        out.desc.Texture1D.ResourceMinLODClamp = 0.0f;
        break;
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: {
        const UINT arr = reqField1C ? reqField1C : (reqResDepthOrArray ? reqResDepthOrArray : 1u);
        out.desc.Texture1DArray.MostDetailedMip = 0u;
        out.desc.Texture1DArray.MipLevels = 1u;
        out.desc.Texture1DArray.FirstArraySlice = 0u;
        out.desc.Texture1DArray.ArraySize = (std::max)(1u, (std::min)(arr, static_cast<UINT>(D3D12_REQ_TEXTURE1D_ARRAY_AXIS_DIMENSION)));
        out.desc.Texture1DArray.ResourceMinLODClamp = 0.0f;
        break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE2D:
        out.desc.Texture2D.MostDetailedMip = 0u;
        out.desc.Texture2D.MipLevels = 1u;
        out.desc.Texture2D.PlaneSlice = planeSlice;
        out.desc.Texture2D.ResourceMinLODClamp = 0.0f;
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: {
        const UINT arr = reqField1C ? reqField1C : (reqResDepthOrArray ? reqResDepthOrArray : 1u);
        out.desc.Texture2DArray.MostDetailedMip = 0u;
        out.desc.Texture2DArray.MipLevels = 1u;
        out.desc.Texture2DArray.FirstArraySlice = 0u;
        out.desc.Texture2DArray.ArraySize = (std::max)(1u, (std::min)(arr, static_cast<UINT>(D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION)));
        out.desc.Texture2DArray.PlaneSlice = planeSlice;
        out.desc.Texture2DArray.ResourceMinLODClamp = 0.0f;
        break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE2DMS:
        out.desc.Texture2DMS.UnusedField_NothingToDefine = 0u;
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: {
        const UINT arr = reqField14 ? reqField14 : (reqResDepthOrArray ? reqResDepthOrArray : 1u);
        out.desc.Texture2DMSArray.FirstArraySlice = 0u;
        out.desc.Texture2DMSArray.ArraySize = (std::max)(1u, (std::min)(arr, static_cast<UINT>(D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION)));
        break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE3D:
        out.desc.Texture3D.MostDetailedMip = 0u;
        out.desc.Texture3D.MipLevels = 1u;
        out.desc.Texture3D.ResourceMinLODClamp = 0.0f;
        break;
    case D3D12_SRV_DIMENSION_TEXTURECUBE:
        out.desc.TextureCube.MostDetailedMip = 0u;
        out.desc.TextureCube.MipLevels = 1u;
        out.desc.TextureCube.ResourceMinLODClamp = 0.0f;
        break;
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: {
        const UINT cubes = reqField1C ? reqField1C : (reqResDepthOrArray >= 6u ? (reqResDepthOrArray / 6u) : 1u);
        out.desc.TextureCubeArray.MostDetailedMip = 0u;
        out.desc.TextureCubeArray.MipLevels = 1u;
        out.desc.TextureCubeArray.First2DArrayFace = 0u;
        out.desc.TextureCubeArray.NumCubes = (std::max)(1u, (std::min)(cubes, static_cast<UINT>(D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION / 6u)));
        out.desc.TextureCubeArray.ResourceMinLODClamp = 0.0f;
        break;
    }
    default:
        return E_NOTIMPL;
    }

    texNullDesc_.fetch_add(1u, std::memory_order_relaxed);
    return S_OK;
}

inline uint32_t ScarlettSrvBackingResolver::GetOrAssignTagBufId(
    const TagBufKey& key, UINT64 maxSlots, Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept
{
    out.Reset();
    if (maxSlots <= 1ull) {
        return 0u;
    }
    static srv_backing::ShardedTagLookupCache<TagBufKey, TagBufKeyHash> s_tagBufShards;
    const size_t keyHash = TagBufKeyHash{}(key);
    ID3D12Resource* curTagBuf =
        std::atomic_ref<ID3D12Resource*>(*tagBuffer_.GetAddressOf()).load(std::memory_order_acquire);
    uint64_t curEpoch = srv_backing::g_tagBufCreationEpoch.load(std::memory_order_acquire);
    uint32_t cachedSlot = 0u;
    if (curTagBuf &&
        s_tagBufShards.Lookup(this, curTagBuf, curEpoch, key, keyHash, cachedSlot) &&
        cachedSlot != 0u &&
        static_cast<UINT64>(cachedSlot) < maxSlots) {
        out = curTagBuf;
        return cachedSlot;
    }

    bool shouldLogWrap = false;
    uint32_t wrappedRawId = 0u;
    uint32_t wrappedSlot = 0u;
    uint32_t slot = 0u;
    std::vector<TagBufKey> evictedKeys;
    if (!curTagBuf) {
        Microsoft::WRL::ComPtr<ID3D12Resource> ensuredTagBuf;
        if (FAILED(GetOrCreateTagBuffer(ensuredTagBuf)) || !ensuredTagBuf) {
            return 0u;
        }
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!tagBuffer_) {
            if (FAILED(EnsureTagBufferLocked()) || !tagBuffer_) {
                return 0u;
            }
        }
        curTagBuf = tagBuffer_.Get();
        curEpoch = srv_backing::g_tagBufCreationEpoch.load(std::memory_order_acquire);
        const auto it = tagBufIds_.find(key);
        if (it != tagBufIds_.end()) {
            uint32_t existing = it->second;
            if (existing == 0u || static_cast<UINT64>(existing) >= maxSlots) {
                existing = static_cast<uint32_t>(
                    1ull + (static_cast<UINT64>(existing ? (existing - 1u) : 0u) % (maxSlots - 1ull)));
                it->second = existing;
            }
            slot = existing;
            out = tagBuffer_;
        } else {
            uint32_t& counter = SelectTagBufCounterLocked(key);
            uint32_t rawId = counter++;
            if (rawId == 0u) {
                rawId = counter++;
            }
            const bool wrapped = (static_cast<UINT64>(rawId) >= maxSlots);
            slot = wrapped
                ? static_cast<uint32_t>(1ull + (static_cast<UINT64>(rawId - 1u) % (maxSlots - 1ull)))
                : rawId;
            if (wrapped) {
                tagBufWraparounds_.fetch_add(1u, std::memory_order_relaxed);
                if (!tagBufWrapLogged_.exchange(true, std::memory_order_relaxed)) {
                    shouldLogWrap = true;
                    wrappedRawId = rawId;
                    wrappedSlot = slot;
                }
            }
            try {
                while (tagBufIds_.size() >= kMaxTagBufEntries && !tagBufOrder_.empty()) {
                    const TagBufKey evicted = tagBufOrder_.front();
                    tagBufIds_.erase(evicted);
                    tagBufOrder_.pop_front();
                    evictedKeys.push_back(evicted);
                }
                const auto [insertedIt, inserted] = tagBufIds_.emplace(key, slot);
                if (inserted) {
                    try {
                        tagBufOrder_.push_back(key);
                    } catch (...) {
                        tagBufIds_.erase(insertedIt);
                    }
                }
            } catch (...) {
            }
            out = tagBuffer_;
        }
    }
    if (curTagBuf && slot != 0u) {
        for (const auto& evicted : evictedKeys) {
            s_tagBufShards.EraseIfMatch(
                this, curTagBuf, curEpoch, evicted, TagBufKeyHash{}(evicted));
        }
        s_tagBufShards.Insert(this, curTagBuf, curEpoch, key, keyHash, slot);
    }
    if (shouldLogWrap) {
        char msg[256]{};
        std::snprintf(
            msg, sizeof(msg),
            "[pc_compat][srv_backing] TagBufKey wraparound detected: rawId=%u slot=%u maxSlots=%llu "
            "stride=%u flags=0x%X fmt=%u resBytes=%llu\n",
            static_cast<unsigned>(wrappedRawId),
            static_cast<unsigned>(wrappedSlot),
            static_cast<unsigned long long>(maxSlots),
            static_cast<unsigned>(key.stride),
            static_cast<unsigned>(key.flags),
            static_cast<unsigned>(key.format),
            static_cast<unsigned long long>(key.resByteSize));
        OutputDebugStringA(msg);
    }
    return slot;
}

inline HRESULT ScarlettSrvBackingResolver::DecodeBufferSrv(
    const std::byte* resBuf, SIZE_T resRead, const std::byte* viewBuf,
    DXGI_FORMAT rawViewFmt, UINT mapping, UINT64 titleAddr,
    ScarlettDescriptorBridge::NativeSrv& out,
    DecodedBufferMeta* outBufMeta) noexcept
{
    if (resRead < 0x18 || srv_backing::ReadU32(resBuf, 0x00) != D3D12_RESOURCE_DIMENSION_BUFFER) {
        return E_NOTIMPL;
    }

    const UINT64 resByteSize = srv_backing::ReadU64(resBuf, 0x10);
    const UINT64 firstElement = srv_backing::ReadU64(viewBuf, 0x10);
    const UINT numElements = srv_backing::ReadU32(viewBuf, 0x18);
    const UINT stride = srv_backing::ReadU32(viewBuf, 0x1C);
    const auto flags = static_cast<D3D12_BUFFER_SRV_FLAGS>(srv_backing::ReadU32(viewBuf, 0x20));
    if (!numElements) {
        return E_INVALIDARG;
    }

    DXGI_FORMAT viewFmt = srv_backing::TranslateScarlettSrvFormat(rawViewFmt);
    UINT elemBytes = 0u;
    UINT effectiveStride = 0u;
    D3D12_BUFFER_SRV_FLAGS effectiveFlags = D3D12_BUFFER_SRV_FLAG_NONE;

    if ((flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0u) {
        if (viewFmt != DXGI_FORMAT_R32_TYPELESS || stride != 0u) {
            return E_INVALIDARG;
        }
        elemBytes = 4u;
        effectiveStride = 0u;
        effectiveFlags = D3D12_BUFFER_SRV_FLAG_RAW;
    } else if (viewFmt == DXGI_FORMAT_UNKNOWN) {
        if (!stride || stride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES) {
            return E_INVALIDARG;
        }
        elemBytes = stride;
        effectiveStride = stride;
        effectiveFlags = D3D12_BUFFER_SRV_FLAG_NONE;
    } else {
        if (stride != 0u) {
            return E_INVALIDARG;
        }
        if (srv_backing::IsTypelessFormat(viewFmt)) {
            viewFmt = srv_backing::DefaultTypedSrvForTypeless(viewFmt);
        }
        elemBytes = srv_backing::TypedBufferElementBytes(viewFmt);
        if (!elemBytes || !SupportsTypedBufferSrv(viewFmt)) {
            return E_NOTIMPL;
        }
        effectiveStride = 0u;
        effectiveFlags = D3D12_BUFFER_SRV_FLAG_NONE;
    }

    if (firstElement > UINT64_MAX - static_cast<UINT64>(numElements)) {
        return E_INVALIDARG;
    }
    const UINT64 endElement = firstElement + static_cast<UINT64>(numElements);
    if (endElement > UINT64_MAX / elemBytes) {
        return E_INVALIDARG;
    }
    const UINT64 viewRequiredBytes = endElement * static_cast<UINT64>(elemBytes);
    const UINT64 neededBytes = (std::max)(resByteSize, viewRequiredBytes);
    const UINT64 viewByteSpan = static_cast<UINT64>(numElements) * static_cast<UINT64>(elemBytes);

    UINT64 cachedCpuViewVa = 0ull;
    const auto isCpuAuthoredBufferView = [&](const D3D12_RESOURCE_DESC& resDesc,
                                             const D3D12_RESOURCE_DESC& origScarlettDesc,
                                             bool exactBase, UINT64 resolvedOffset) noexcept -> bool {
        constexpr UINT64 kMaxCpuAuthoredBufferViewBytes = 4ull * 1024ull * 1024ull;
        if (viewByteSpan == 0ull || viewByteSpan > kMaxCpuAuthoredBufferViewBytes) {
            return false;
        }
        if (((origScarlettDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) &&
            resDesc.Width <= kMaxSingleUmaBufferBytes) {
            return false;
        }
        const bool isEnclosingOrArenaView =
            !exactBase || resolvedOffset > 0ull || firstElement > 0ull || resDesc.Width > kMaxSingleUmaBufferBytes;
        const bool isNonUavBuffer = (origScarlettDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0;
        if (!isEnclosingOrArenaView && !isNonUavBuffer) {
            return false;
        }
        const UINT64 viewStartBytes = firstElement * static_cast<UINT64>(elemBytes);
        if (viewStartBytes > UINT64_MAX - titleAddr) {
            return false;
        }
        const UINT64 rawViewAddr = titleAddr + viewStartBytes;
        const auto headProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(rawViewAddr, 1u);
        if (headProbe.readable) {
            const UINT64 probeVa = headProbe.cpuVa ? headProbe.cpuVa : rawViewAddr;
            if (srv_backing::HasNonZeroCpuBytesFastSeh(probeVa, viewByteSpan)) {
                cachedCpuViewVa = probeVa;
                return true;
            }
            return false;
        }
        const UINT64 aliased = TranslateScarlettUmaAlias(rawViewAddr);
        if (aliased != 0ull && aliased != rawViewAddr) {
            const auto aliasProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(aliased, 1u);
            if (aliasProbe.readable) {
                const UINT64 probeVa = aliasProbe.cpuVa ? aliasProbe.cpuVa : aliased;
                if (srv_backing::HasNonZeroCpuBytesFastSeh(probeVa, viewByteSpan)) {
                    cachedCpuViewVa = probeVa;
                    return true;
                }
                return false;
            }
        }
        return false;
    };

    bool matchedUnmaterializedLazyBuffer = false;
    bool bypassedRegisteredDefault = false;
    // 1) Try registered native BUFFER at exact base or element-aligned enclosing offset.
    if (registry_) {
        ScarlettResourceAddressRegistry::ResolvedEntry resolved{};
        ScarlettResourceAddressRegistry::SpanMetadata peekMeta{};
        UINT64 lookupBufAddr = titleAddr;
        bool peekHit = registry_->TryPeekAnyMetadata(titleAddr, peekMeta, D3D12_RESOURCE_DIMENSION_BUFFER);
        if (!peekHit) {
            const UINT64 aliasedAddr = TranslateScarlettUmaAlias(titleAddr);
            if (aliasedAddr != 0ull && aliasedAddr != titleAddr &&
                registry_->TryPeekAnyMetadata(aliasedAddr, peekMeta, D3D12_RESOURCE_DIMENSION_BUFFER)) {
                lookupBufAddr = aliasedAddr;
                peekHit = true;
            }
        }
        bool resolvedHit = false;
        if (peekHit) {
            ScarlettResourceAddressRegistry::ResolveOptions resolveOpts{};
            resolveOpts.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            resolveOpts.includeProxy = !peekMeta.hasNative;
            resolveOpts.includeNative = true;
            resolvedHit = registry_->ResolveAny(lookupBufAddr, resolved, resolveOpts);
            if (!resolvedHit && lookupBufAddr == titleAddr) {
                const UINT64 aliasedAddr = TranslateScarlettUmaAlias(titleAddr);
                if (aliasedAddr != 0ull && aliasedAddr != titleAddr) {
                    resolvedHit = registry_->ResolveAny(aliasedAddr, resolved, resolveOpts);
                }
            }
        }
        if (resolvedHit) {
            if (resolved.native) {
                if (resolved.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                    !(resolved.desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) &&
                    (resolved.offset % elemBytes) == 0ull &&
                    resolved.offset <= resolved.desc.Width &&
                    viewRequiredBytes <= resolved.desc.Width - resolved.offset) {
                    const D3D12_GPU_VIRTUAL_ADDRESS nativeGpuVa = resolved.native->GetGPUVirtualAddress();
                    const bool registeredAtNativeGpuVa =
                        (nativeGpuVa != 0ull && resolved.baseAddress == nativeGpuVa);
                    D3D12_HEAP_PROPERTIES heapProps{};
                    const bool gotHeapProps =
                        SUCCEEDED(resolved.native->GetHeapProperties(&heapProps, nullptr));
                    const bool isUploadHeap = gotHeapProps && heapProps.Type == D3D12_HEAP_TYPE_UPLOAD;
                    const bool isDirectCpuAccessibleNative =
                        isUploadHeap ||
                        (gotHeapProps && registeredAtNativeGpuVa &&
                         (heapProps.Type == D3D12_HEAP_TYPE_READBACK ||
                          (heapProps.Type == D3D12_HEAP_TYPE_CUSTOM &&
                           (heapProps.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE ||
                            heapProps.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK))));
                    const bool isPureNativeGpuBuffer =
                        registeredAtNativeGpuVa && !peekMeta.hasProxy && !resolved.proxy;
                    const bool cpuAuthoredView =
                        !LazyBufferSrvs() && !isDirectCpuAccessibleNative && !isPureNativeGpuBuffer &&
                        isCpuAuthoredBufferView(resolved.desc, resolved.scarlettDesc,
                                                resolved.exactBase, resolved.offset);
                    if (cpuAuthoredView) {
                        bypassedRegisteredDefault = true;
                    }
                    if (!cpuAuthoredView) {
                    const UINT64 adjustedFirst = firstElement + (resolved.offset / elemBytes);
                    out.resource = std::move(resolved.native);
                    out.useDefaultDesc = false;
                    out.desc.Format = viewFmt;
                    out.desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                    out.desc.Shader4ComponentMapping = mapping;
                    out.desc.Buffer = {adjustedFirst, numElements, effectiveStride, effectiveFlags};
                    if (outBufMeta) {
                        outBufMeta->titleAddr = titleAddr;
                        outBufMeta->resByteSize = resByteSize;
                        outBufMeta->firstElement = firstElement;
                        outBufMeta->numElements = numElements;
                        outBufMeta->stride = effectiveStride;
                        outBufMeta->flags = static_cast<UINT>(effectiveFlags);
                        outBufMeta->resolvedOffset = resolved.offset;
                        outBufMeta->isTaggedFallback = false;
                    }
                    if (resolved.exactBase) {
                        bufExact_.fetch_add(1u, std::memory_order_relaxed);
                    } else {
                        bufInterval_.fetch_add(1u, std::memory_order_relaxed);
                    }
                    if (auto* srcOut = srv_backing::ThreadLocalTrustedDecodeBuffers().bufSourceOut) {
                        if (isDirectCpuAccessibleNative) {
                            srcOut->source = srv_backing::DecodedBufferSource::RegisteredUpload;
                        } else if (isPureNativeGpuBuffer ||
                                   (((resolved.scarlettDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) &&
                                    resolved.desc.Width <= kMaxSingleUmaBufferBytes)) {
                            srcOut->source = srv_backing::DecodedBufferSource::RegisteredGpuOnly;
                        } else {
                            const bool canEverBypass =
                                !LazyBufferSrvs() && viewByteSpan > 0ull &&
                                viewByteSpan <= (4ull * 1024ull * 1024ull) &&
                                ((!resolved.exactBase || resolved.offset > 0ull || firstElement > 0ull ||
                                  resolved.desc.Width > kMaxSingleUmaBufferBytes) ||
                                 (resolved.scarlettDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0);
                            srcOut->source = canEverBypass
                                ? srv_backing::DecodedBufferSource::RegisteredCpuVisibleDefault
                                : srv_backing::DecodedBufferSource::RegisteredGpuOnly;
                        }
                    }
                    return S_OK;
                    }
                }
            } else if (resolved.proxy &&
                       resolved.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                if (LazyBufferSrvs()) {
                    // Unmaterialized lazy ScarlettResource buffer in lazy mode: NEVER materialize.
                    // Route through the zero-VRAM lazy-buffer-SRV tag path instead of allocating UPLOAD copies.
                    matchedUnmaterializedLazyBuffer = true;
                } else if (auto sr = ScarlettResource::AcquireFromResource(resolved.proxy.Get())) {
                    // Real-backing mode (!LazyBufferSrvs): materialize GPU/UAV-flagged or
                    // non-CPU-readable lazy buffers directly; CPU-readable UMA buffers fall
                    // through to GetOrCreateUploadBuffer (with view slicing and live coherency).
                    const D3D12_RESOURCE_DESC planned = sr->PlannedNativeDesc();
                    const D3D12_RESOURCE_DESC origDesc = sr->ScarlettDesc();
                    const bool layoutEligible =
                        !(planned.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) &&
                        (resolved.offset % elemBytes) == 0ull &&
                        resolved.offset <= planned.Width &&
                        viewRequiredBytes <= planned.Width - resolved.offset;
                    if (layoutEligible) {
                        const bool isDedicatedUavBuf =
                            ((origDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) &&
                            planned.Width <= kMaxSingleUmaBufferBytes;
                        const bool lazyCpuAuthored =
                            !isDedicatedUavBuf &&
                            ((origDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) &&
                            isCpuAuthoredBufferView(planned, origDesc, resolved.exactBase, resolved.offset);
                        if (lazyCpuAuthored) {
                            bypassedRegisteredDefault = true;
                        }
                        bool gpuWrittenOrUnreadable =
                            (((origDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) && !lazyCpuAuthored);
                        if (!gpuWrittenOrUnreadable && !lazyCpuAuthored) {
                            const auto lazyHeadProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(titleAddr, 1u);
                            bool cpuReadable = lazyHeadProbe.readable;
                            if (!cpuReadable) {
                                const UINT64 aliased = TranslateScarlettUmaAlias(titleAddr);
                                if (aliased != 0ull && aliased != titleAddr) {
                                    cpuReadable = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(aliased, 1u).readable;
                                }
                            }
                            gpuWrittenOrUnreadable = !cpuReadable;
                        }
                        if (gpuWrittenOrUnreadable) {
                        if (ID3D12Resource* nat = sr->EnsureNative()) {
                            const D3D12_RESOURCE_DESC natDesc = nat->GetDesc();
                            if (natDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                                !(natDesc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) &&
                                resolved.offset <= natDesc.Width &&
                                viewRequiredBytes <= natDesc.Width - resolved.offset) {
                                const UINT64 adjustedFirst = firstElement + (resolved.offset / elemBytes);
                                out.resource = nat;
                                out.useDefaultDesc = false;
                                out.desc.Format = viewFmt;
                                out.desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                                out.desc.Shader4ComponentMapping = mapping;
                                out.desc.Buffer = {adjustedFirst, numElements, effectiveStride, effectiveFlags};
                                if (outBufMeta) {
                                    outBufMeta->titleAddr = titleAddr;
                                    outBufMeta->resByteSize = resByteSize;
                                    outBufMeta->firstElement = firstElement;
                                    outBufMeta->numElements = numElements;
                                    outBufMeta->stride = effectiveStride;
                                    outBufMeta->flags = static_cast<UINT>(effectiveFlags);
                                    outBufMeta->resolvedOffset = resolved.offset;
                                    outBufMeta->isTaggedFallback = false;
                                }
                                if (resolved.exactBase) {
                                    bufExact_.fetch_add(1u, std::memory_order_relaxed);
                                } else {
                                    bufInterval_.fetch_add(1u, std::memory_order_relaxed);
                                }
                                if (auto* srcOut = srv_backing::ThreadLocalTrustedDecodeBuffers().bufSourceOut) {
                                    srcOut->source = srv_backing::DecodedBufferSource::RegisteredGpuOnly;
                                }
                                return S_OK;
                            }
                        }
                        }
                    }
                }
            }
        }
    }

    const auto& trustedOpts = srv_backing::ThreadLocalTrustedDecodeBuffers();
    const bool allowSyntheticTagged = trustedOpts.allowSyntheticTaggedBuffer;
    const bool allowUmaBufferSlab = trustedOpts.allowUmaBufferSlab;
    const auto tryTaggedBuffer = [&]() noexcept {
        if (allowSyntheticTagged) {
            out.resource.Reset();
            out.useDefaultDesc = false;
            out.desc.Format = viewFmt;
            out.desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            out.desc.Shader4ComponentMapping = mapping;
            out.desc.Buffer = {firstElement, numElements, effectiveStride, effectiveFlags};
            if (outBufMeta) {
                *outBufMeta = {titleAddr, resByteSize, firstElement, numElements, effectiveStride,
                               static_cast<UINT>(effectiveFlags), 0ull, true};
            }
            return true;
        }
        // RAW FirstElement is counted in DWORDs and its byte offset must be 16-byte aligned.
        const bool isRawTag = effectiveFlags == D3D12_BUFFER_SRV_FLAG_RAW;
        const UINT tagElemBytes = isRawTag ? 16u : elemBytes;
        if (tagElemBytes == 0u || tagElemBytes > kTagBufferBytes) {
            return false;
        }
        const UINT64 maxSlots = kTagBufferBytes / tagElemBytes;
        const uint32_t tagId = GetOrAssignTagBufId(TagBufKey{
            titleAddr,
            resByteSize,
            firstElement,
            numElements,
            effectiveStride,
            static_cast<UINT>(effectiveFlags),
            static_cast<UINT>(viewFmt),
        }, maxSlots, out.resource);
        if (tagId == 0u) {
            return false;
        }
        const UINT64 taggedFirstElement = static_cast<UINT64>(tagId) * (isRawTag ? 4u : 1u);
        out.useDefaultDesc = false;
        out.desc.Format = viewFmt;
        out.desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        out.desc.Shader4ComponentMapping = mapping;
        out.desc.Buffer = {taggedFirstElement, 1u, effectiveStride, effectiveFlags};
        if (outBufMeta) {
            *outBufMeta = {titleAddr, resByteSize, firstElement, numElements, effectiveStride,
                           static_cast<UINT>(effectiveFlags), 0ull, true};
        }
        return true;
    };

    // Mock graphics uses the title metadata to read UMA directly.
    if ((LazyBufferSrvs() || matchedUnmaterializedLazyBuffer) && tryTaggedBuffer()) {
        bufLazyTagged_.fetch_add(1u, std::memory_order_relaxed);
        return S_OK;
    }

    // 2a) Fast persistently-mapped slab pool path for TranslatedOnlyMode UMA buffer SRVs
    //     (<= 4 MiB view span): windows strictly to [firstElement, firstElement + numElements)
    //     and suballocates from 16 MiB UPLOAD slabs with 64-way sharded digest dedup,
    //     eliminating per-buffer CreateCommittedResource and 128 MiB umaBuffers_ thrashing.
    if (allowUmaBufferSlab && !LazyBufferSrvs() &&
        viewByteSpan > 0ull && viewByteSpan <= srv_backing::UmaBufferSlabPool::kMaxSlabBufferBytes) {
        const UINT64 viewStartBytes = firstElement * static_cast<UINT64>(elemBytes);
        if (viewStartBytes <= UINT64_MAX - titleAddr) {
            const UINT64 rawWindowAddr = titleAddr + viewStartBytes;
            UINT effectiveNumElems = numElements;
            UINT64 sliceBytes = viewByteSpan;
            UINT64 cpuWindowAddr = cachedCpuViewVa ? cachedCpuViewVa : rawWindowAddr;
            bool readable = (cachedCpuViewVa != 0ull);
            bool fullRangeReadable = false;
            const auto fullProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
                cpuWindowAddr, static_cast<size_t>(sliceBytes));
            if (fullProbe.readable) {
                cpuWindowAddr = fullProbe.cpuVa ? fullProbe.cpuVa : cpuWindowAddr;
                readable = true;
                fullRangeReadable = true;
            } else if (!readable) {
                const UINT64 aliased = TranslateScarlettUmaAlias(rawWindowAddr);
                if (aliased != 0ull && aliased != rawWindowAddr) {
                    const auto aliasFullProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
                        aliased, static_cast<size_t>(sliceBytes));
                    if (aliasFullProbe.readable) {
                        cpuWindowAddr = aliasFullProbe.cpuVa ? aliasFullProbe.cpuVa : aliased;
                        readable = true;
                        fullRangeReadable = true;
                    }
                }
                if (!fullRangeReadable) {
                    const auto headProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(rawWindowAddr, 1u);
                    if (headProbe.readable) {
                        cpuWindowAddr = headProbe.cpuVa ? headProbe.cpuVa : rawWindowAddr;
                        readable = true;
                    } else if (aliased != 0ull && aliased != rawWindowAddr) {
                        const auto aliasHead = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(aliased, 1u);
                        if (aliasHead.readable) {
                            cpuWindowAddr = aliasHead.cpuVa ? aliasHead.cpuVa : aliased;
                            readable = true;
                        }
                    }
                }
            }
            if (readable) {
                if (!fullRangeReadable) {
                    const UINT64 readableSpan = srv_backing::MeasureContiguousReadableSpan(cpuWindowAddr, sliceBytes);
                    if (readableSpan >= static_cast<UINT64>(elemBytes) && readableSpan < sliceBytes) {
                        effectiveNumElems = static_cast<UINT>(readableSpan / static_cast<UINT64>(elemBytes));
                        sliceBytes = static_cast<UINT64>(effectiveNumElems) * static_cast<UINT64>(elemBytes);
                    }
                }
                Microsoft::WRL::ComPtr<ID3D12Resource> slabBuf;
                UINT64 slabFirstElem = 0ull;
                bool slabIsDynamic = false;
                uint32_t slabIdx = 0u;
                uint64_t slabGen = 0ull;
                bool slabHasDigest = false;
                uint64_t slabDigestLo = 0ull;
                uint64_t slabDigestHi = 0ull;
                const UINT64 slabOwnerEpoch = umaTextureResolverEpoch_.load(std::memory_order_acquire);
                if (effectiveNumElems > 0u && sliceBytes > 0ull &&
                    srv_backing::UmaBufferSlabPool::Instance().Acquire(
                        this, device_.Get(), slabOwnerEpoch,
                        cpuWindowAddr, sliceBytes, elemBytes, effectiveFlags, slabBuf, slabFirstElem,
                        &slabIsDynamic, &slabIdx, &slabGen, &slabHasDigest, &slabDigestLo, &slabDigestHi) &&
                    slabBuf) {
                    out.resource = std::move(slabBuf);
                    out.useDefaultDesc = false;
                    out.desc.Format = viewFmt;
                    out.desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                    out.desc.Shader4ComponentMapping = mapping;
                    out.desc.Buffer = {slabFirstElem, effectiveNumElems, effectiveStride, effectiveFlags};
                    if (outBufMeta) {
                        *outBufMeta = {titleAddr, resByteSize, firstElement, effectiveNumElems,
                                       effectiveStride, static_cast<UINT>(effectiveFlags), 0ull, false};
                    }
                    if (auto* srcOut = trustedOpts.bufSourceOut) {
                        srcOut->source = srv_backing::DecodedBufferSource::UmaSlab;
                        srcOut->bypassedRegisteredDefault = bypassedRegisteredDefault;
                        srcOut->slabIsDynamic = slabIsDynamic;
                        srcOut->slabIdx = slabIdx;
                        srcOut->slabGen = slabGen;
                        srcOut->slabOwnerEpoch = slabOwnerEpoch;
                        srcOut->umaCpuAddr = cpuWindowAddr;
                        srcOut->umaCopyBytes = sliceBytes;
                        srcOut->hasDigest = slabHasDigest;
                        srcOut->digestLo = slabDigestLo;
                        srcOut->digestHi = slabDigestHi;
                    }
                    bufUmaUpload_.fetch_add(1u, std::memory_order_relaxed);
                    return S_OK;
                }
            }
        }
    }

    // 2) Upload committed UMA CPU memory into a cached Desktop UPLOAD buffer (with
    //    view-range windowing when the enclosing title buffer exceeds kMaxSingleUmaBufferBytes).
    const bool preferWindowedUpload =
        !LazyBufferSrvs() && viewByteSpan > 0ull && neededBytes > viewByteSpan &&
        (bypassedRegisteredDefault ? (neededBytes > 64ull * 1024ull)
                                   : (allowUmaBufferSlab && neededBytes > 64ull * 1024ull));
    if (!preferWindowedUpload && neededBytes <= kMaxSingleUmaBufferBytes) {
        UINT64 cpuBaseAddr = titleAddr;
        const auto baseProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(cpuBaseAddr, 1u);
        bool readable = baseProbe.readable;
        if (readable && baseProbe.cpuVa != 0ull) {
            cpuBaseAddr = baseProbe.cpuVa;
        }
        if (!readable) {
            const UINT64 aliased = TranslateScarlettUmaAlias(titleAddr);
            if (aliased != 0ull && aliased != titleAddr) {
                const auto aliasProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(aliased, 1u);
                if (aliasProbe.readable) {
                    cpuBaseAddr = aliasProbe.cpuVa ? aliasProbe.cpuVa : aliased;
                    readable = true;
                }
            }
        }
        if (readable) {
            Microsoft::WRL::ComPtr<ID3D12Resource> uploadBuf;
            if (SUCCEEDED(GetOrCreateUploadBuffer(cpuBaseAddr, neededBytes, uploadBuf)) && uploadBuf) {
                out.resource = std::move(uploadBuf);
                out.useDefaultDesc = false;
                out.desc.Format = viewFmt;
                out.desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                out.desc.Shader4ComponentMapping = mapping;
                out.desc.Buffer = {firstElement, numElements, effectiveStride, effectiveFlags};
                if (outBufMeta) {
                    outBufMeta->titleAddr = titleAddr;
                    outBufMeta->resByteSize = resByteSize;
                    outBufMeta->firstElement = firstElement;
                    outBufMeta->numElements = numElements;
                    outBufMeta->stride = effectiveStride;
                    outBufMeta->flags = static_cast<UINT>(effectiveFlags);
                    outBufMeta->resolvedOffset = 0ull;
                    outBufMeta->isTaggedFallback = false;
                }
                bufUmaUpload_.fetch_add(1u, std::memory_order_relaxed);
                if (auto* srcOut = trustedOpts.bufSourceOut) {
                    srcOut->source = srv_backing::DecodedBufferSource::UmaUpload;
                    srcOut->bypassedRegisteredDefault = bypassedRegisteredDefault;
                    srcOut->umaCpuAddr = cpuBaseAddr;
                    srcOut->umaCopyBytes = neededBytes;
                }
                return S_OK;
            }
        }
    } else if (!LazyBufferSrvs()) {
        // Large enclosing UMA ring/pool buffer (> kMaxSingleUmaBufferBytes) or bypassed
        // sub-view inside a large DEFAULT buffer: window the upload strictly around
        // [firstElement, firstElement + numElements) with FirstElement = 0.
        const UINT64 viewStartBytes = firstElement * static_cast<UINT64>(elemBytes);
        if (viewStartBytes <= UINT64_MAX - titleAddr) {
            const UINT64 rawWindowAddr = titleAddr + viewStartBytes;
            const UINT64 maxSliceElems = kMaxSingleUmaBufferBytes / static_cast<UINT64>(elemBytes);
            UINT effectiveNumElems = (static_cast<UINT64>(numElements) <= maxSliceElems)
                ? numElements
                : static_cast<UINT>(maxSliceElems);
            UINT64 sliceBytes =
                static_cast<UINT64>(effectiveNumElems) * static_cast<UINT64>(elemBytes);
            UINT64 cpuWindowAddr = rawWindowAddr;
            bool readable = false;
            bool fullRangeReadable = false;
            if (sliceBytes > 0ull) {
                const auto fullProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
                    rawWindowAddr, static_cast<size_t>(sliceBytes));
                if (fullProbe.readable) {
                    cpuWindowAddr = fullProbe.cpuVa ? fullProbe.cpuVa : rawWindowAddr;
                    readable = true;
                    fullRangeReadable = true;
                }
            }
            if (!fullRangeReadable) {
                const UINT64 aliased = TranslateScarlettUmaAlias(rawWindowAddr);
                if (sliceBytes > 0ull && aliased != 0ull && aliased != rawWindowAddr) {
                    const auto aliasFullProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
                        aliased, static_cast<size_t>(sliceBytes));
                    if (aliasFullProbe.readable) {
                        cpuWindowAddr = aliasFullProbe.cpuVa ? aliasFullProbe.cpuVa : aliased;
                        readable = true;
                        fullRangeReadable = true;
                    }
                }
                if (!fullRangeReadable) {
                    const auto headProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(rawWindowAddr, 1u);
                    if (headProbe.readable) {
                        cpuWindowAddr = headProbe.cpuVa ? headProbe.cpuVa : rawWindowAddr;
                        readable = true;
                    } else if (aliased != 0ull && aliased != rawWindowAddr) {
                        const auto aliasHead = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(aliased, 1u);
                        if (aliasHead.readable) {
                            cpuWindowAddr = aliasHead.cpuVa ? aliasHead.cpuVa : aliased;
                            readable = true;
                        }
                    }
                }
            }
            if (readable && sliceBytes > 0ull) {
                if (!fullRangeReadable) {
                    const UINT64 readableSpan = srv_backing::MeasureContiguousReadableSpan(cpuWindowAddr, sliceBytes);
                    if (readableSpan >= static_cast<UINT64>(elemBytes) && readableSpan < sliceBytes) {
                        effectiveNumElems = static_cast<UINT>(readableSpan / static_cast<UINT64>(elemBytes));
                        sliceBytes = static_cast<UINT64>(effectiveNumElems) * static_cast<UINT64>(elemBytes);
                    }
                }
                if (effectiveNumElems > 0u && sliceBytes > 0ull && sliceBytes <= kMaxSingleUmaBufferBytes) {
                    Microsoft::WRL::ComPtr<ID3D12Resource> uploadBuf;
                    if (SUCCEEDED(GetOrCreateUploadBuffer(cpuWindowAddr, sliceBytes, uploadBuf)) && uploadBuf) {
                        out.resource = std::move(uploadBuf);
                        out.useDefaultDesc = false;
                        out.desc.Format = viewFmt;
                        out.desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                        out.desc.Shader4ComponentMapping = mapping;
                        out.desc.Buffer = {0ull, effectiveNumElems, effectiveStride, effectiveFlags};
                        if (outBufMeta) {
                            outBufMeta->titleAddr = titleAddr;
                            outBufMeta->resByteSize = resByteSize;
                            outBufMeta->firstElement = firstElement;
                            outBufMeta->numElements = effectiveNumElems;
                            outBufMeta->stride = effectiveStride;
                            outBufMeta->flags = static_cast<UINT>(effectiveFlags);
                            outBufMeta->resolvedOffset = 0ull;
                            outBufMeta->isTaggedFallback = false;
                        }
                        bufUmaUpload_.fetch_add(1u, std::memory_order_relaxed);
                        if (auto* srcOut = trustedOpts.bufSourceOut) {
                            srcOut->source = srv_backing::DecodedBufferSource::UmaUpload;
                            srcOut->bypassedRegisteredDefault = bypassedRegisteredDefault;
                            srcOut->umaCpuAddr = cpuWindowAddr;
                            srcOut->umaCopyBytes = sliceBytes;
                        }
                        return S_OK;
                    }
                }
            }
        }
    }

    // 3) Shared tag buffer for UMA aliases that cannot be uploaded.
    if (allowSyntheticTagged && tryTaggedBuffer()) {
        bufFallback_.fetch_add(1u, std::memory_order_relaxed);
        return S_OK;
    }
    if (tryTaggedBuffer()) {
        bufFallback_.fetch_add(1u, std::memory_order_relaxed);
        return S_OK;
    }

    // Emergency fallback if the tag buffer is unavailable or has no suitable slot.
    Microsoft::WRL::ComPtr<ID3D12Resource> fallback;
    const HRESULT fbHr = GetOrCreateFallbackBuffer(fallback);
    if (FAILED(fbHr) || !fallback) {
        return FAILED(fbHr) ? fbHr : E_FAIL;
    }
    const UINT maxElems = static_cast<UINT>((std::max)(1ull, kFallbackBufferBytes / elemBytes));
    out.resource = std::move(fallback);
    out.useDefaultDesc = false;
    out.desc.Format = viewFmt;
    out.desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    out.desc.Shader4ComponentMapping = mapping;
    out.desc.Buffer = {0ull, (std::min)(numElements, maxElems), effectiveStride, effectiveFlags};
    if (outBufMeta) {
        outBufMeta->titleAddr = titleAddr;
        outBufMeta->resByteSize = resByteSize;
        outBufMeta->firstElement = firstElement;
        outBufMeta->numElements = numElements;
        outBufMeta->stride = effectiveStride;
        outBufMeta->flags = static_cast<UINT>(effectiveFlags);
        outBufMeta->resolvedOffset = 0ull;
        outBufMeta->isTaggedFallback = true;
    }
    bufFallback_.fetch_add(1u, std::memory_order_relaxed);
    return S_OK;
}

inline HRESULT ScarlettSrvBackingResolver::DecodeTextureSrv(
    const std::byte* resBuf, SIZE_T resRead, const std::byte* viewBuf,
    DXGI_FORMAT rawViewFmt, D3D12_SRV_DIMENSION reqViewDim, UINT mapping,
    UINT64 titleAddr, ScarlettDescriptorBridge::NativeSrv& out,
    DeferredUmaTextureDesc* outDeferredTex) noexcept
{
    const D3D12_RESOURCE_DIMENSION expectedDim = srv_backing::ExpectedResourceDim(reqViewDim);
    if (expectedDim == D3D12_RESOURCE_DIMENSION_UNKNOWN) {
        return E_NOTIMPL;
    }
    DXGI_FORMAT desiredFmt = srv_backing::TranslateScarlettSrvFormat(rawViewFmt);
    if (desiredFmt == DXGI_FORMAT_UNKNOWN && resRead >= 0x24) {
        desiredFmt = srv_backing::TranslateScarlettSrvFormat(static_cast<DXGI_FORMAT>(srv_backing::ReadU32(resBuf, 0x20)));
    }
    if (srv_backing::IsTypelessFormat(desiredFmt)) {
        desiredFmt = srv_backing::DefaultTypedSrvForTypeless(desiredFmt);
    }
    if (desiredFmt == DXGI_FORMAT_UNKNOWN) {
        desiredFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    }

    // Extract view subresource fields from standard D3D12_SHADER_RESOURCE_VIEW_DESC layout.
    const UINT reqMostDetailedMip = srv_backing::ReadU32(viewBuf, 0x10);
    const UINT reqMipLevels = srv_backing::ReadU32(viewBuf, 0x14);
    const UINT reqField18 = srv_backing::ReadU32(viewBuf, 0x18);
    const UINT reqField1C = srv_backing::ReadU32(viewBuf, 0x1C);
    const UINT reqResDepthOrArray = (resRead >= 0x1E) ? static_cast<UINT>(srv_backing::ReadU16(resBuf, 0x1C)) : 1u;
    float reqMinLodClamp = 0.0f;
    switch (reqViewDim) {
    case D3D12_SRV_DIMENSION_TEXTURE1D:
    case D3D12_SRV_DIMENSION_TEXTURE3D:
    case D3D12_SRV_DIMENSION_TEXTURECUBE:
        reqMinLodClamp = srv_backing::SanitizeMinLod(srv_backing::ReadF32(viewBuf, 0x18));
        break;
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
        reqMinLodClamp = srv_backing::SanitizeMinLod(srv_backing::ReadF32(viewBuf, 0x20));
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2D:
        reqMinLodClamp = srv_backing::SanitizeMinLod(srv_backing::ReadF32(viewBuf, 0x1C));
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
        reqMinLodClamp = srv_backing::SanitizeMinLod(srv_backing::ReadF32(viewBuf, 0x24));
        break;
    default:
        reqMinLodClamp = 0.0f;
        break;
    }

    bool skipUmaMaterializeForActiveRtDsUav = false;
    constexpr D3D12_RESOURCE_FLAGS kRtDsUavFlags =
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    // 1) Exact-base match in ScarlettResourceAddressRegistry ONLY (never interval-alias textures).
    if (registry_) {
        ScarlettResourceAddressRegistry::ResolvedEntry resolved{};
        ScarlettResourceAddressRegistry::SpanMetadata peekMeta{};
        UINT64 lookupTexAddr = titleAddr;
        bool texPeekHit = registry_->TryPeekAnyMetadata(titleAddr, peekMeta, expectedDim);
        const bool primaryExactDim =
            (texPeekHit && peekMeta.exactBase && peekMeta.desc.Dimension == expectedDim);
        if (!primaryExactDim) {
            const UINT64 aliasedAddr = TranslateScarlettUmaAlias(titleAddr);
            ScarlettResourceAddressRegistry::SpanMetadata aliasMeta{};
            if (aliasedAddr != 0ull && aliasedAddr != titleAddr &&
                registry_->TryPeekAnyMetadata(aliasedAddr, aliasMeta, expectedDim)) {
                const bool aliasExactDim = (aliasMeta.exactBase && aliasMeta.desc.Dimension == expectedDim);
                const bool aliasExactRtDsUav =
                    (aliasMeta.exactBase && (aliasMeta.desc.Flags & kRtDsUavFlags) != 0);
                const bool primaryExactRtDsUav =
                    (texPeekHit && peekMeta.exactBase && (peekMeta.desc.Flags & kRtDsUavFlags) != 0);
                if (aliasExactDim || (!primaryExactRtDsUav && aliasExactRtDsUav) || !texPeekHit) {
                    peekMeta = aliasMeta;
                    lookupTexAddr = aliasedAddr;
                    texPeekHit = true;
                }
            }
        }
        if (texPeekHit && peekMeta.exactBase && (peekMeta.desc.Flags & kRtDsUavFlags) != 0) {
            // NEVER fall through to CPU-RAM TryMaterializeUmaTexture when an active GPU
            // RT/DSV/UAV claims this exact VA (would upload zeroed CPU RAM over a live target).
            skipUmaMaterializeForActiveRtDsUav = true;
        }
        bool texResolvedHit = false;
        if (texPeekHit && peekMeta.exactBase && peekMeta.desc.Dimension == expectedDim) {
            ScarlettResourceAddressRegistry::ResolveOptions texOpts{};
            texOpts.preferredDimension = expectedDim;
            texOpts.includeProxy = !peekMeta.hasNative;
            texOpts.includeNative = true;
            texResolvedHit = registry_->ResolveAny(lookupTexAddr, resolved, texOpts);
            if (texResolvedHit && !resolved.native && !resolved.proxy && !texOpts.includeProxy) {
                texOpts.includeProxy = true;
                texResolvedHit = registry_->ResolveAny(lookupTexAddr, resolved, texOpts);
            }
            if (!texResolvedHit && lookupTexAddr == titleAddr) {
                const UINT64 aliasedAddr = TranslateScarlettUmaAlias(titleAddr);
                if (aliasedAddr != 0ull && aliasedAddr != titleAddr) {
                    texResolvedHit = registry_->ResolveAny(aliasedAddr, resolved, texOpts);
                }
            }
        }
        if (texResolvedHit &&
            resolved.exactBase &&
            resolved.desc.Dimension == expectedDim) {
            const bool isActiveRtDsUav = (resolved.desc.Flags & kRtDsUavFlags) != 0;
            if (isActiveRtDsUav) {
                skipUmaMaterializeForActiveRtDsUav = true;
            }
            // Native exact-base resources (including live RT/DSV/UAV) bind directly;
            // unmaterialized lazy RT/DSV/UAV proxies bind as LazySRV (never call EnsureNative()).
            // Non-RT/DS/UAV lazy proxies flow into TryMaterializeUmaTexture below.
            const bool canBindResolved =
                (resolved.native != nullptr) || (resolved.proxy != nullptr && isActiveRtDsUav);
            if (canBindResolved && !(resolved.desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) {
                // Cross-format same-address GPU texture aliasing (e.g., R32_UINT / R32_TYPELESS UAV
                // sampled via R9G9B9E5_SHAREDEXP SRV): bind a cached typed alias twin texture and
                // bit-copy via buffer-mediated CopyTextureRegion before draw/dispatch.
                // Strictly require a genuine GPU-written target (title-declared RT/UAV or tracked
                // in GpuWrittenResourceTracker), never ordinary CPU-uploaded/UI textures that only
                // carry synthetic TranslatedOnly ALLOW_UNORDERED_ACCESS.
                constexpr D3D12_RESOURCE_FLAGS kTitleAliasGpuTargetFlags =
                    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                const bool isTitleGpuTarget =
                    (resolved.scarlettDesc.Flags & kTitleAliasGpuTargetFlags) != 0;
                const bool isGpuWrittenTarget =
                    isTitleGpuTarget ||
                    (resolved.native != nullptr &&
                     GpuWrittenResourceTracker::Instance().IsRangeWritten(
                         resolved.native.Get(), 0ull, UINT64_MAX));
                if (device_ &&
                    isGpuWrittenTarget &&
                    srv_backing::NeedsCrossFormatGpuAliasTwin(
                        resolved.desc.Format, desiredFmt,
                        resolved.scarlettDesc.Format, resolved.desc.SampleDesc.Count,
                        isGpuWrittenTarget) &&
                    SupportsTextureSrv(expectedDim, desiredFmt)) {
                    ID3D12Resource* srcNativeForTwin = resolved.native.Get();
                    if (!srcNativeForTwin && resolved.proxy && isTitleGpuTarget) {
                        if (auto* sr = ScarlettResource::TryFromResource(resolved.proxy.Get())) {
                            srcNativeForTwin = sr->EnsureNative();
                        }
                    }
                    if (srcNativeForTwin) {
                        const D3D12_RESOURCE_DESC srcNativeDesc = srcNativeForTwin->GetDesc();
                        if (srv_backing::NeedsCrossFormatGpuAliasTwin(
                                srcNativeDesc.Format, desiredFmt,
                                resolved.scarlettDesc.Format, srcNativeDesc.SampleDesc.Count,
                                isGpuWrittenTarget)) {
                            Microsoft::WRL::ComPtr<ID3D12Resource> twinRes;
                            D3D12_RESOURCE_DESC twinDesc{};
                            if (srv_backing::CrossFormatAliasTwinRegistry::Instance().GetOrCreateTwin(
                                    device_.Get(), srcNativeForTwin, srcNativeDesc,
                                    desiredFmt, twinRes, twinDesc)) {
                                srv_backing::BuildTextureSrvDesc(
                                    twinDesc, desiredFmt, reqViewDim, mapping,
                                    reqMostDetailedMip, reqMipLevels, reqField18, reqField1C,
                                    viewBuf, out.desc);
                                out.resource = std::move(twinRes);
                                out.useDefaultDesc = false;
                                texExact_.fetch_add(1u, std::memory_order_relaxed);
                                return S_OK;
                            }
                        }
                    }
                }
                // Reconcile depth/stencil (D24S8/D32S8X24 -> R24X8/X24G8/R32X8X24/X32G8X24),
                // typeless, stand-in RT/UAV (B5G5R5A1/B4G4R4A4/R9G9B9E5), and same-family formats;
                // BuildTextureSrvDesc handles compatible dimension aliasing
                // (TEXTURE2D <-> TEXTURE2DARRAY <-> TEXTURECUBE/CUBEARRAY, TEXTURE1D <-> TEXTURE1DARRAY).
                const DXGI_FORMAT finalFmt = srv_backing::ReconcileTextureSrvFormat(resolved.desc.Format, desiredFmt);
                const bool fmtSupported = (resolved.desc.SampleDesc.Count > 1u)
                    ? (SupportsTextureSrv(expectedDim, finalFmt) && SupportsMsaaTextureSrv(finalFmt))
                    : SupportsTextureSrv(expectedDim, finalFmt);
                if (fmtSupported) {
                    srv_backing::BuildTextureSrvDesc(resolved.desc, finalFmt, reqViewDim, mapping,
                                                     reqMostDetailedMip, reqMipLevels, reqField18, reqField1C,
                                                     viewBuf, out.desc);
                    out.resource = resolved.native ? std::move(resolved.native) : std::move(resolved.proxy);
                    out.useDefaultDesc = false;
                    texExact_.fetch_add(1u, std::memory_order_relaxed);
                    return S_OK;
                }
            }
        }
    }

    // 2) Real committed UMA texture materialization + RDNA2 detile/upload (bounded LRU cache).
    if (!skipUmaMaterializeForActiveRtDsUav &&
        TryMaterializeUmaTexture(resBuf, resRead, viewBuf, rawViewFmt, desiredFmt,
                                 reqViewDim, expectedDim, mapping, titleAddr,
                                 reqMostDetailedMip, reqMipLevels, reqField18, reqField1C,
                                 out, reqMinLodClamp, outDeferredTex)) {
        return S_OK;
    }

    // 3) Canonical shared placeholder texture (tiny VRAM, 0 Debug errors).
    UINT desiredSlices = 1u;
    D3D12_SRV_DIMENSION placeholderDim = reqViewDim;
    if (placeholderDim == D3D12_SRV_DIMENSION_TEXTURE2DMS) {
        placeholderDim = D3D12_SRV_DIMENSION_TEXTURE2D;
    } else if (placeholderDim == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY) {
        placeholderDim = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    }
    switch (placeholderDim) {
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
        desiredSlices = (std::max)(1u, (std::min)(
            reqField1C ? reqField1C : (reqResDepthOrArray ? reqResDepthOrArray : 1u),
            kMaxPlaceholderArraySlices));
        break;
    case D3D12_SRV_DIMENSION_TEXTURECUBE:
        desiredSlices = 6u;
        break;
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: {
        const UINT cubes = (std::max)(1u, (std::min)(
            reqField1C ? reqField1C : (reqResDepthOrArray >= 6u ? reqResDepthOrArray / 6u : 1u),
            kMaxPlaceholderCubeCount));
        desiredSlices = cubes * 6u;
        break;
    }
    default:
        desiredSlices = 1u;
        break;
    }

    Microsoft::WRL::ComPtr<ID3D12Resource> placeholder;
    DXGI_FORMAT actualFmt = desiredFmt;
    if (srv_backing::StencilPlaneSlice(actualFmt) != 0u &&
        placeholderDim != D3D12_SRV_DIMENSION_TEXTURE2D &&
        placeholderDim != D3D12_SRV_DIMENSION_TEXTURE2DARRAY) {
        actualFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    const HRESULT phHr = GetOrCreatePlaceholderTexture(expectedDim, actualFmt, desiredSlices,
                                                       placeholder, actualFmt);
    if (FAILED(phHr) || !placeholder) {
        return FAILED(phHr) ? phHr : E_FAIL;
    }
    const D3D12_RESOURCE_DESC phDesc = placeholder->GetDesc();
    srv_backing::BuildTextureSrvDesc(phDesc, actualFmt, placeholderDim, mapping,
                                     0u, 1u, 0u,
                                     (placeholderDim == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY)
                                         ? (phDesc.DepthOrArraySize / 6u)
                                         : static_cast<UINT>(phDesc.DepthOrArraySize),
                                     nullptr, out.desc);
    out.resource = std::move(placeholder);
    out.useDefaultDesc = false;
    static std::atomic<size_t> s_nextTexPlaceholderShard{0u};
    static thread_local const size_t tlTexPlaceholderShard =
        s_nextTexPlaceholderShard.fetch_add(1u, std::memory_order_relaxed) &
        (srv_backing::kFormatSupportHitShardCount - 1u);
    texPlaceholderShards_[tlTexPlaceholderShard].count.fetch_add(1u, std::memory_order_relaxed);
    return S_OK;
}

} // namespace pc_compat
#endif
