#include "../scarlett_srv_backing.h"
#include "../../common/pc_compat_hash.h"
#include "../../common/runtime_context.h"
#include "../memory/scarlett_resource_pool_core.h"
#include "../memory/scarlett_upload_policy.h"

#include <bit>
#include <numeric>
#include <unordered_map>

namespace pc_compat {

namespace srv_backing {

struct TrustedDecodeLocalBuffers {
    const void* resPtr = nullptr;
    SIZE_T resLen = 0u;
    const void* viewPtr = nullptr;
    SIZE_T viewLen = 0u;
    bool allowUmaBufferSlab = false;
};

inline TrustedDecodeLocalBuffers& ThreadLocalTrustedDecodeBuffers() noexcept
{
    static thread_local TrustedDecodeLocalBuffers tls{};
    return tls;
}

HRESULT DecodeWithTrustedOption(
    ScarlettSrvBackingResolver& resolver,
    const void* resourceInfo, SIZE_T resLen,
    const void* viewInfo, SIZE_T viewLen,
    ScarlettDescriptorBridge::NativeSrv& out,
    ScarlettSrvBackingResolver::DecodedBufferMeta* outBufMeta,
    ScarlettSrvBackingResolver::DeferredUmaTextureDesc* outDeferredTex,
    bool trustedLocalBuffer,
    bool allowUmaBufferSlab) noexcept
{
    if (!trustedLocalBuffer && !allowUmaBufferSlab) {
        return resolver.Decode(resourceInfo, viewInfo, out, outBufMeta, outDeferredTex);
    }
    auto& tls = ThreadLocalTrustedDecodeBuffers();
    const TrustedDecodeLocalBuffers prev = tls;
    tls = TrustedDecodeLocalBuffers{
        trustedLocalBuffer ? resourceInfo : nullptr,
        trustedLocalBuffer ? resLen : 0u,
        trustedLocalBuffer ? viewInfo : nullptr,
        trustedLocalBuffer ? viewLen : 0u,
        allowUmaBufferSlab,
    };
    const HRESULT hr = resolver.Decode(resourceInfo, viewInfo, out, outBufMeta, outDeferredTex);
    tls = prev;
    return hr;
}

inline UINT64 MeasureContiguousReadableSpan(UINT64 address, UINT64 maxBytes) noexcept
{
    if (address == 0ull || maxBytes == 0ull) {
        return 0ull;
    }
    UINT64 total = 0ull;
    UINT64 cur = address;
    while (total < maxBytes) {
        pc_compat::uma_upload_detail::UmaVirtualRegion region{};
        if (!pc_compat::uma_upload_detail::QueryUmaVirtualRegion(static_cast<uintptr_t>(cur), region) ||
            !region.readable) {
            break;
        }
        const UINT64 avail = static_cast<UINT64>(region.end) - cur;
        const UINT64 step = (std::min)(avail, maxBytes - total);
        total += step;
        cur += step;
    }
    return total;
}

inline UINT64 MeasureContiguousReadableSpanFastCached(UINT64 address, UINT64 maxBytes) noexcept
{
    if (address < 0x10000ull || maxBytes == 0ull) {
        return 0ull;
    }
    uma_page_cache_detail::PageQueryResult p0{};
    if (uma_page_cache_detail::QueryUmaPageCached(address, /*allow4kLookup=*/true, p0)) {
        if (p0.state == MEM_COMMIT) {
            // XMem-backed span: walk 64 KiB then 4 KiB cached pages with zero VirtualQuery syscalls.
            const INT64 baseDelta = p0.cpuDelta;
            UINT64 total = 0ull;
            UINT64 cur = address;
            while (total < maxBytes) {
                const UINT64 rem = maxBytes - total;
                uma_page_cache_detail::PageQueryResult p64{};
                if (uma_page_cache_detail::QueryUmaPageCached(cur, /*allow4kLookup=*/false, p64) &&
                    p64.state == MEM_COMMIT && p64.coversFull64k && p64.cpuDelta == baseDelta) {
                    const UINT64 pageEnd = (cur & ~0xFFFFull) + 0x10000ull;
                    const UINT64 step = (std::min)(pageEnd - cur, rem);
                    total += step;
                    cur += step;
                    continue;
                }
                uma_page_cache_detail::PageQueryResult p4{};
                if (uma_page_cache_detail::QueryUmaPageCached(cur, /*allow4kLookup=*/true, p4) &&
                    p4.state == MEM_COMMIT && p4.cpuDelta == baseDelta) {
                    const UINT64 pageEnd = (cur & ~0xFFFull) + 0x1000ull;
                    const UINT64 step = (std::min)(pageEnd - cur, rem);
                    total += step;
                    cur += step;
                    continue;
                }
                break;
            }
            return total;
        }
        if (p0.state == MEM_RESERVE) {
            return 0ull;
        }
        if (p0.state == 0u) {
            // Non-XMem VirtualAlloc span: cache contiguous readable end in TLS and
            // revalidate across unrelated XMem MappingGeneration bumps with lock-free
            // QueryUmaRange == 0 + zero-syscall hardware PTE readability probe.
            const uint64_t curGen = mapped_identity::MappingGeneration();
            if (curGen != 0ull) {
                struct SpanCacheEntry {
                    UINT64 baseAddr = 0ull;
                    UINT64 readableEnd = 0ull;
                    uint64_t mappingGen = 0ull;
                    uint32_t hitsRemaining = 0u;
                    bool reachedBoundary = false;
                };
                static constexpr size_t kSlots = 1024u;
                static thread_local std::array<SpanCacheEntry, kSlots> s_spanCache{};
                const size_t idx =
                    static_cast<size_t>((address >> 12u) ^ (address >> 22u)) & (kSlots - 1u);
                SpanCacheEntry& entry = s_spanCache[idx];
                if (entry.hitsRemaining > 0u &&
                    address >= entry.baseAddr &&
                    address < entry.readableEnd) {
                    const UINT64 cachedAvail = entry.readableEnd - address;
                    if (entry.reachedBoundary || cachedAvail >= maxBytes) {
                        const UINT64 retSpan = (std::min)(maxBytes, cachedAvail);
                        bool nonXmemOk = (entry.mappingGen == curGen);
                        if (!nonXmemOk) {
                            UINT64 tmpVa = address;
                            nonXmemOk = (mapped_identity::QueryUmaRange(
                                             address, static_cast<SIZE_T>(retSpan), &tmpVa) == 0u);
                        }
                        if (nonXmemOk &&
                            uma_page_cache_detail::ProbeReadablePages4kNonXmemGuarded(
                                address, address + retSpan)) {
                            --entry.hitsRemaining;
                            return retSpan;
                        }
                        entry = {};
                    }
                }
                const UINT64 measured = MeasureContiguousReadableSpan(address, maxBytes);
                if (measured > 0ull && measured <= UINT64_MAX - address &&
                    mapped_identity::MappingGeneration() == curGen) {
                    entry = SpanCacheEntry{
                        address, address + measured, curGen, 4096u, measured < maxBytes};
                }
                return measured;
            }
        }
    }
    return MeasureContiguousReadableSpan(address, maxBytes);
}

inline bool ProbeWindowedUmaBufferSpan(
    UINT64 rawWindowAddr,
    UINT elemBytes,
    UINT64 cachedCpuViewVa,
    UINT& ioNumElems,
    UINT64& outSliceBytes,
    UINT64& outCpuWindowAddr,
    UINT64 precomputedAliasAddr = 0ull) noexcept
{
    if (elemBytes == 0u || ioNumElems == 0u) {
        return false;
    }
    outSliceBytes = static_cast<UINT64>(ioNumElems) * static_cast<UINT64>(elemBytes);
    outCpuWindowAddr = cachedCpuViewVa ? cachedCpuViewVa : rawWindowAddr;
    bool readable = (cachedCpuViewVa != 0ull);
    bool fullRangeReadable = false;
    bool rawHeadKnownUnreadable = false;
    bool aliasHeadKnownUnreadable = false;
    bool rawHeadCommittedPartial = false;
    const auto isSingle4kSpan = [](UINT64 base, UINT64 len) noexcept -> bool {
        return len > 0ull && (len - 1ull) <= UINT64_MAX - base &&
               ((base >> 12u) == ((base + len - 1ull) >> 12u));
    };
    if (outSliceBytes > 0ull) {
        const auto fullProbe = QueryUmaRangeStateFastCached(
            outCpuWindowAddr, static_cast<size_t>(outSliceBytes));
        if (fullProbe.readable) {
            outCpuWindowAddr = fullProbe.cpuVa ? fullProbe.cpuVa : outCpuWindowAddr;
            readable = true;
            fullRangeReadable = true;
        } else if (cachedCpuViewVa == 0ull) {
            if (fullProbe.state == 0u || fullProbe.state == MEM_FREE ||
                isSingle4kSpan(rawWindowAddr, outSliceBytes)) {
                rawHeadKnownUnreadable = true;
            } else if (fullProbe.state == MEM_COMMIT) {
                rawHeadCommittedPartial = true;
            }
        }
    }
    if (!fullRangeReadable && !readable) {
        if (rawHeadCommittedPartial) {
            // Head is already MEM_COMMIT (partial range commit): resolve head directly via 1-byte
            // TLS probe before spending an alias translation + full-range alias probe.
            const auto headProbe = QueryUmaRangeStateFastCached(rawWindowAddr, 1u);
            if (headProbe.readable) {
                outCpuWindowAddr = headProbe.cpuVa ? headProbe.cpuVa : rawWindowAddr;
                readable = true;
            }
        }
        if (!readable) {
            const UINT64 aliased = (precomputedAliasAddr != 0ull)
                ? precomputedAliasAddr : TranslateScarlettUmaAliasCached(rawWindowAddr);
            if (outSliceBytes > 0ull && aliased != 0ull && aliased != rawWindowAddr) {
                const auto aliasFullProbe = QueryUmaRangeStateFastCached(
                    aliased, static_cast<size_t>(outSliceBytes));
                if (aliasFullProbe.readable) {
                    outCpuWindowAddr = aliasFullProbe.cpuVa ? aliasFullProbe.cpuVa : aliased;
                    readable = true;
                    fullRangeReadable = true;
                } else if (aliasFullProbe.state == 0u || aliasFullProbe.state == MEM_FREE ||
                           isSingle4kSpan(aliased, outSliceBytes)) {
                    aliasHeadKnownUnreadable = true;
                }
            }
            if (!fullRangeReadable) {
                if (!rawHeadKnownUnreadable && !rawHeadCommittedPartial) {
                    const auto headProbe = QueryUmaRangeStateFastCached(rawWindowAddr, 1u);
                    if (headProbe.readable) {
                        outCpuWindowAddr = headProbe.cpuVa ? headProbe.cpuVa : rawWindowAddr;
                        readable = true;
                    }
                }
                if (!readable && !aliasHeadKnownUnreadable &&
                    aliased != 0ull && aliased != rawWindowAddr) {
                    const auto aliasHead = QueryUmaRangeStateFastCached(aliased, 1u);
                    if (aliasHead.readable) {
                        outCpuWindowAddr = aliasHead.cpuVa ? aliasHead.cpuVa : aliased;
                        readable = true;
                    }
                }
            }
        }
    }
    if (!readable || outSliceBytes == 0ull) {
        return false;
    }
    if (!fullRangeReadable) {
        const UINT64 readableSpan = MeasureContiguousReadableSpanFastCached(outCpuWindowAddr, outSliceBytes);
        if (readableSpan >= static_cast<UINT64>(elemBytes) && readableSpan < outSliceBytes) {
            ioNumElems = static_cast<UINT>(readableSpan / static_cast<UINT64>(elemBytes));
            outSliceBytes = static_cast<UINT64>(ioNumElems) * static_cast<UINT64>(elemBytes);
        }
    }
    return ioNumElems > 0u && outSliceBytes > 0ull;
}

inline void SetDecodedBufferMeta(
    DecodedBufferMeta* outBufMeta,
    UINT64 titleAddr,
    UINT64 resByteSize,
    UINT64 firstElement,
    UINT numElements,
    UINT stride,
    D3D12_BUFFER_SRV_FLAGS flags,
    UINT64 resolvedOffset,
    bool isTaggedFallback) noexcept
{
    if (outBufMeta) {
        *outBufMeta = {titleAddr, resByteSize, firstElement, numElements,
                       stride, static_cast<UINT>(flags), resolvedOffset, isTaggedFallback};
    }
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
    // Align slab offsets to lcm(16, elem) for all D3D12 structured strides (<= 2048 B ->
    // lcm <= 32 KiB << kSlabBytes) so TryConvertStructuredBufferSrvToRaw() succeeds directly
    // without allocating unaligned DEFAULT shadow buffers in UnalignedRawBufferShadowPool.
    const UINT64 mult = 16ull / ComputeGcd64(16ull, elem);
    if (elem <= (65536ull / mult)) {
        return mult * elem;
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
    } __except (uma_upload_detail::FilterUmaAccessException(GetExceptionCode())) {
        return -1;
    }
}

inline uint64_t FinalizeChunk4KHash(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) noexcept
{
    constexpr uint64_t kP3 = 0x85EBCA77C2B2AE63ull;
    uint64_t h = (a0 ^ std::rotl(a2, 35)) ^ std::rotl(a1 ^ std::rotl(a3, 33), 19);
    h ^= h >> 33u;
    h *= kP3;
    h ^= h >> 33u;
    return h;
}

inline uint64_t HashChunk4KUnchecked(const std::byte* p, UINT64 len) noexcept
{
    uint64_t a0 = 0ull, a1 = 0ull, a2 = 0ull, a3 = 0ull;
    InitUmaDigest128State(len, a0, a1, a2, a3);
    HashUmaRangeUnchecked(p, len, a0, a1, a2, a3);
    return FinalizeChunk4KHash(a0, a1, a2, a3);
}

// Single-pass WC-friendly optional-copy + dual hash (updates running whole-span 128-bit
// digest AND computes this <= 4 KiB chunk's independent hash bit-for-bit identically
// to ProcessUmaRange128Unchecked<CopyToDst, false> + HashChunk4KUnchecked).
template <bool CopyToDst>
inline uint64_t DualHashChunk4KUnchecked(
    const std::byte* src, std::byte* dst, UINT64 len,
    uint64_t& a0, uint64_t& a1, uint64_t& a2, uint64_t& a3) noexcept
{
    if constexpr (!CopyToDst) {
        (void)dst;
    }
    uint64_t c0 = 0ull, c1 = 0ull, c2 = 0ull, c3 = 0ull;
    InitUmaDigest128State(len, c0, c1, c2, c3);
#if defined(_M_X64) || defined(__x86_64__)
    const auto dualHashVec2 = [&](__m128i va, __m128i vb) noexcept {
        const uint64_t w0 = static_cast<uint64_t>(_mm_cvtsi128_si64(va));
        const uint64_t w1 = static_cast<uint64_t>(_mm_extract_epi64(va, 1));
        const uint64_t w2 = static_cast<uint64_t>(_mm_cvtsi128_si64(vb));
        const uint64_t w3 = static_cast<uint64_t>(_mm_extract_epi64(vb, 1));
        HashLaneStep4(w0, w1, w2, w3, a0, a1, a2, a3);
        HashLaneStep4(w0, w1, w2, w3, c0, c1, c2, c3);
    };
#endif
    uma_upload_detail::ForEachWcStreamBlock(
        src,
        static_cast<SIZE_T>(len),
        [&](SIZE_T offset, auto v0, auto v1, auto v2, auto v3) noexcept {
#if defined(_M_X64) || defined(__x86_64__)
            if constexpr (CopyToDst) {
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + offset), v0);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + offset + 16u), v1);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + offset + 32u), v2);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + offset + 48u), v3);
            } else {
                (void)offset;
            }
            dualHashVec2(v0, v1);
            dualHashVec2(v2, v3);
#else
            (void)offset; (void)v0; (void)v1; (void)v2; (void)v3;
#endif
        },
        [&](SIZE_T offset, auto v0, auto v1) noexcept {
#if defined(_M_X64) || defined(__x86_64__)
            if constexpr (CopyToDst) {
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + offset), v0);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + offset + 16u), v1);
            } else {
                (void)offset;
            }
            dualHashVec2(v0, v1);
#else
            (void)offset; (void)v0; (void)v1;
#endif
        },
        [&](const std::byte* tailSrc, SIZE_T offset, SIZE_T rem) noexcept {
            std::byte* const tailDst = CopyToDst ? (dst + offset) : nullptr;
            if constexpr (!CopyToDst) {
                (void)offset;
                (void)tailDst;
            }
            SIZE_T i = 0u;
            while (rem - i >= 32u) {
                uint64_t w0 = 0ull, w1 = 0ull, w2 = 0ull, w3 = 0ull;
                std::memcpy(&w0, tailSrc + i, 8u);
                std::memcpy(&w1, tailSrc + i + 8u, 8u);
                std::memcpy(&w2, tailSrc + i + 16u, 8u);
                std::memcpy(&w3, tailSrc + i + 24u, 8u);
                if constexpr (CopyToDst) {
                    std::memcpy(tailDst + i, &w0, 8u);
                    std::memcpy(tailDst + i + 8u, &w1, 8u);
                    std::memcpy(tailDst + i + 16u, &w2, 8u);
                    std::memcpy(tailDst + i + 24u, &w3, 8u);
                }
                HashLaneStep4(w0, w1, w2, w3, a0, a1, a2, a3);
                HashLaneStep4(w0, w1, w2, w3, c0, c1, c2, c3);
                i += 32u;
            }
            while (rem - i >= 8u) {
                uint64_t w = 0ull;
                std::memcpy(&w, tailSrc + i, 8u);
                if constexpr (CopyToDst) {
                    std::memcpy(tailDst + i, &w, 8u);
                }
                a0 = std::rotl(a0 ^ w, 27) * kUmaDigestP0;
                a1 = std::rotl(a1 + w, 29) * kUmaDigestP1;
                c0 = std::rotl(c0 ^ w, 27) * kUmaDigestP0;
                c1 = std::rotl(c1 + w, 29) * kUmaDigestP1;
                i += 8u;
            }
            if (i < rem) {
                uint64_t tail = 0ull;
                const size_t tailBytes = static_cast<size_t>(rem - i);
                std::memcpy(&tail, tailSrc + i, tailBytes);
                if constexpr (CopyToDst) {
                    std::memcpy(tailDst + i, &tail, tailBytes);
                }
                a2 = std::rotl(a2 ^ tail, 31) * kUmaDigestP2;
                a3 = std::rotl(a3 + tail, 25) * kUmaDigestP3;
                c2 = std::rotl(c2 ^ tail, 31) * kUmaDigestP2;
                c3 = std::rotl(c3 + tail, 25) * kUmaDigestP3;
            }
        });
    return FinalizeChunk4KHash(c0, c1, c2, c3);
}

inline uint64_t CopyAndDualHashChunk4KUnchecked(
    const std::byte* src, std::byte* dst, UINT64 len,
    uint64_t& a0, uint64_t& a1, uint64_t& a2, uint64_t& a3) noexcept
{
    return DualHashChunk4KUnchecked<true>(src, dst, len, a0, a1, a2, a3);
}

inline uint64_t CopyAndHashChunk4KUnchecked(
    const std::byte* src, std::byte* dst, UINT64 len) noexcept
{
    uint64_t c0 = 0ull, c1 = 0ull, c2 = 0ull, c3 = 0ull;
    InitUmaDigest128State(len, c0, c1, c2, c3);
    ProcessUmaRange128Unchecked<true, false>(src, dst, len, c0, c1, c2, c3);
    return FinalizeChunk4KHash(c0, c1, c2, c3);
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
    uint64_t* outChunkHashes, uint16_t maxChunkHashes, uint16_t& outChunkCount,
    UINT64 chunkBytes = 4096ull) noexcept
{
    outSubLo = 0ull;
    outSubHi = 0ull;
    outSubSamples = {};
    outChunkCount = 0u;
    if (srcAddr == 0ull || !dstBytes || totalCopyBytes == 0ull ||
        subCopyBytes == 0ull || subRelOffset > totalCopyBytes ||
        subCopyBytes > totalCopyBytes - subRelOffset ||
        chunkBytes == 0ull || (chunkBytes & (chunkBytes - 1ull)) != 0ull) {
        return false;
    }
    const UINT64 maxAddress = static_cast<UINT64>((std::numeric_limits<uintptr_t>::max)());
    if (totalCopyBytes - 1ull > maxAddress - srcAddr) {
        return false;
    }
    const auto* src = reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(srcAddr));

    const bool exactSpan = (subRelOffset == 0ull && subCopyBytes == totalCopyBytes);
    const UINT64 totalChunks = (totalCopyBytes + chunkBytes - 1ull) / chunkBytes;
    const bool wantChunks = (outChunkHashes != nullptr && maxChunkHashes > 0u &&
                             totalChunks <= static_cast<UINT64>(maxChunkHashes));
    // Sub-range chunk-aligned full digest is bit-for-bit identical to SafeHashUmaBytes128
    // when either exactSpan holds or the sub-range starts 16-byte/chunk-aligned and ends on
    // a chunk boundary (or the end of totalCopyBytes), fusing copy + chunk hash + sub digest
    // into a single pass over WC UMA memory.
    const bool fusedChunkDualHash =
        wantChunks && subFullHash &&
        (exactSpan ||
         (((subRelOffset & (chunkBytes - 1ull)) == 0ull) &&
          (((srcAddr + subRelOffset) & 15ull) == 0ull) &&
          (((subCopyBytes & (chunkBytes - 1ull)) == 0ull) ||
           (subRelOffset + subCopyBytes == totalCopyBytes))));
    const UINT64 subFirstChunk = subRelOffset / chunkBytes;
    const UINT64 subLastChunk = (subRelOffset + subCopyBytes - 1ull) / chunkBytes;
    uint64_t a0 = 0ull, a1 = 0ull, a2 = 0ull, a3 = 0ull;
    InitUmaDigest128State(subCopyBytes, a0, a1, a2, a3);

    __try {
        if (fusedChunkDualHash && exactSpan && totalChunks == 1ull) {
            // Single-chunk exact span: sub-range and chunk share identical InitUmaDigest128State,
            // so hash ONCE and derive both the 64-bit chunk hash and 128-bit digest identically.
            ProcessUmaRange128Unchecked<true, false>(src, dstBytes, totalCopyBytes, a0, a1, a2, a3);
            outChunkHashes[0] = FinalizeChunk4KHash(a0, a1, a2, a3);
            outChunkCount = 1u;
        } else if (fusedChunkDualHash) {
            for (UINT64 c = 0ull; c < totalChunks; ++c) {
                const UINT64 cOff = c * chunkBytes;
                const UINT64 cLen = (std::min)(chunkBytes, totalCopyBytes - cOff);
                if (c >= subFirstChunk && c <= subLastChunk) {
                    outChunkHashes[c] = CopyAndDualHashChunk4KUnchecked(
                        src + cOff, dstBytes + cOff, cLen, a0, a1, a2, a3);
                } else {
                    outChunkHashes[c] = CopyAndHashChunk4KUnchecked(
                        src + cOff, dstBytes + cOff, cLen);
                }
            }
            outChunkCount = static_cast<uint16_t>(totalChunks);
        } else if (wantChunks) {
            // Fuse slab copy + chunk hashing into one pass, then hash only subCopyBytes.
            for (UINT64 c = 0ull; c < totalChunks; ++c) {
                const UINT64 cOff = c * chunkBytes;
                const UINT64 cLen = (std::min)(chunkBytes, totalCopyBytes - cOff);
                outChunkHashes[c] = CopyAndHashChunk4KUnchecked(
                    src + cOff, dstBytes + cOff, cLen);
            }
            outChunkCount = static_cast<uint16_t>(totalChunks);
            SampleOrCopyUmaDigest128Unchecked<false>(
                src + subRelOffset, nullptr, subCopyBytes, subFullHash, a0, a1, a2, a3);
        } else if (exactSpan) {
            SampleOrCopyUmaDigest128Unchecked<true>(
                src, dstBytes, totalCopyBytes, subFullHash, a0, a1, a2, a3);
        } else {
            uma_upload_detail::StreamCopyUmaUnchecked(
                dstBytes, src, static_cast<SIZE_T>(totalCopyBytes));
            SampleOrCopyUmaDigest128Unchecked<false>(
                src + subRelOffset, nullptr, subCopyBytes, subFullHash, a0, a1, a2, a3);
        }
        CaptureBoundarySamplesUnchecked(src + subRelOffset, subCopyBytes, outSubSamples);
    } __except (uma_upload_detail::FilterUmaAccessException(GetExceptionCode())) {
        outSubSamples = {};
        outChunkCount = 0u;
        return false;
    }

    FinalizeUmaDigest128(a0, a1, a2, a3, outSubLo, outSubHi);
    return true;
}

// Verifies covered chunks against a live span's recorded chunk hashes
// and computes the sub-range's 128-bit digest + boundary samples in one SEH guard.
// Returns 1 on match, 0 on content mismatch, -1 on SEH fault.
inline __declspec(noinline) int VerifySpanChunksAndHashSubSeh(
    UINT64 spanBaseAddr, UINT64 spanSizeBytes,
    const uint64_t* expectedChunkHashes, uint16_t chunkCount,
    UINT64 subRelOffset, UINT64 subCopyBytes, bool subFullHash,
    uint64_t& outSubLo, uint64_t& outSubHi,
    UmaBoundarySamples& outSubSamples,
    UINT64 chunkBytes = 4096ull) noexcept
{
    outSubLo = 0ull;
    outSubHi = 0ull;
    outSubSamples = {};
    if (spanBaseAddr == 0ull || !expectedChunkHashes || chunkCount == 0u ||
        subCopyBytes == 0ull || subRelOffset > spanSizeBytes ||
        subCopyBytes > spanSizeBytes - subRelOffset ||
        chunkBytes == 0ull || (chunkBytes & (chunkBytes - 1ull)) != 0ull) {
        return -1;
    }
    const UINT64 maxAddress = static_cast<UINT64>((std::numeric_limits<uintptr_t>::max)());
    if (spanSizeBytes - 1ull > maxAddress - spanBaseAddr) {
        return -1;
    }
    const UINT64 firstChunk = subRelOffset / chunkBytes;
    const UINT64 lastChunk = (subRelOffset + subCopyBytes - 1ull) / chunkBytes;
    if (lastChunk >= chunkCount) {
        return -1;
    }
    const auto* basePtr = reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(spanBaseAddr));
    uint64_t a0 = 0ull, a1 = 0ull, a2 = 0ull, a3 = 0ull;
    InitUmaDigest128State(subCopyBytes, a0, a1, a2, a3);

    const bool fusedExactFullHash =
        subFullHash && subRelOffset == 0ull && subCopyBytes == spanSizeBytes;
    __try {
        if (fusedExactFullHash && firstChunk == lastChunk) {
            ProcessUmaRange128Unchecked<false, false>(basePtr, nullptr, spanSizeBytes, a0, a1, a2, a3);
            if (FinalizeChunk4KHash(a0, a1, a2, a3) != expectedChunkHashes[firstChunk]) {
                return 0;
            }
        } else if (fusedExactFullHash) {
            for (UINT64 c = firstChunk; c <= lastChunk; ++c) {
                const UINT64 cOff = c * chunkBytes;
                const UINT64 cLen = (std::min)(chunkBytes, spanSizeBytes - cOff);
                if (DualHashChunk4KUnchecked<false>(
                        basePtr + cOff, nullptr, cLen, a0, a1, a2, a3) != expectedChunkHashes[c]) {
                    return 0;
                }
            }
        } else {
            for (UINT64 c = firstChunk; c <= lastChunk; ++c) {
                const UINT64 cOff = c * chunkBytes;
                const UINT64 cLen = (std::min)(chunkBytes, spanSizeBytes - cOff);
                if (HashChunk4KUnchecked(basePtr + cOff, cLen) != expectedChunkHashes[c]) {
                    return 0;
                }
            }
            SampleOrCopyUmaDigest128Unchecked<false>(
                basePtr + subRelOffset, nullptr, subCopyBytes, subFullHash, a0, a1, a2, a3);
        }
        CaptureBoundarySamplesUnchecked(basePtr + subRelOffset, subCopyBytes, outSubSamples);
    } __except (uma_upload_detail::FilterUmaAccessException(GetExceptionCode())) {
        outSubSamples = {};
        return -1;
    }

    FinalizeUmaDigest128(a0, a1, a2, a3, outSubLo, outSubHi);
    return 1;
}

// Verifies a single recorded chunk of an overlapping span inside SEH to detect
// sliding-offset or variable-size in-place mutations without full-span rehashing.
// Returns 1 on match, 0 on content mismatch, -1 on SEH fault / invalid args.
inline __declspec(noinline) int VerifySingleChunkHashSeh(
    UINT64 chunkAddr, UINT64 chunkLen, uint64_t expectedHash) noexcept
{
    if (chunkAddr == 0ull || chunkLen == 0ull) {
        return -1;
    }
    const UINT64 maxAddress = static_cast<UINT64>((std::numeric_limits<uintptr_t>::max)());
    if (chunkLen - 1ull > maxAddress - chunkAddr) {
        return -1;
    }
    const auto* ptr = reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(chunkAddr));
    __try {
        return (HashChunk4KUnchecked(ptr, chunkLen) == expectedHash) ? 1 : 0;
    } __except (uma_upload_detail::FilterUmaAccessException(GetExceptionCode())) {
        return -1;
    }
}

namespace {

thread_local uint32_t g_coldStaticEvictionDepth = 0u;

struct ScopedColdStaticEvictionGuard final {
    ScopedColdStaticEvictionGuard() noexcept { ++g_coldStaticEvictionDepth; }
    ~ScopedColdStaticEvictionGuard() noexcept { --g_coldStaticEvictionDepth; }
    ScopedColdStaticEvictionGuard(const ScopedColdStaticEvictionGuard&) = delete;
    ScopedColdStaticEvictionGuard& operator=(const ScopedColdStaticEvictionGuard&) = delete;
};

} // namespace

// Two-tier persistently-mapped UPLOAD / ReBAR GPU_UPLOAD slab pool for TranslatedOnlyMode UMA buffer SRVs.
// Avoids per-buffer CreateCommittedResource + umaBuffers_ thrashing during world streaming:
// - Static tier: lazily allocated 8 MiB slabs (up to 88 = 704 MiB, cardmem::may_place BAR-first up to
//   448 MiB steady / 512 MiB relief while local pressure < 78% / 75%, plus hard-capped <= 192 MiB L0
//   overflow gated by Non-Local headroom), never overwritten in-place; best-fit tail-hole packing
//   avoids abandoning unused slab tails on large buffers; first 12 boot/global static slabs (96 MiB)
//   are pinned so long-lived direct-bindless descriptors are never evicted; when full, rotates out
//   non-pinned cold slabs (age >= 2000 ms), prioritizing XMem-invalidated unloaded-scene slabs first,
//   then partially-dead low-live-ratio slabs, then oldest LRU/FIFO via detachedSlabs_ and recycles
//   freed BAR/L0 static slabs so late-scene static geometry never traps inside the 64 MiB dynamic ring.
// - Dynamic ring tier: up to 8 x 8 MiB lazy slabs (64 MiB) strictly for genuinely mutating per-frame
//   buffers; slabs are only recycled in-place when activeWriters == 0 and COM refcount == 1.
// - Dedup metadata uses sharded dynamic maps keyed by exact (cpuAddr, copyBytes) and exact 64 KiB
//   regionKey (zero cross-page collision or premature hash eviction), congruence-preserving alignment
//   (mod lcm(align, 768)) for promoted/large spans so 12/24/48/64/128/256 B sub-views satisfy modulo
//   alignment, and mapping-epoch tracking so XMem unmap/remap never misclassifies new static chunks.
// - Every slab carries a COM VramBudgetTag (StaticGeoGpuUpload, UmaL0, or Staging) so budget telemetry
//   matches live WDDM slabs until COM destruction, even while detached or retained by GPU keepAlive lists.
class UmaBufferSlabPool final {
public:
    using QueryEvictFn = void (*)(
        const void* ownerResolver,
        ScarlettSrvBackingResolver::TextureEvictionFn& outFn,
        void*& outCtx) noexcept;
    using QueryLiveCountsFn = void (*)(
        const void* ownerResolver,
        ScarlettSrvBackingResolver::LiveNativeViewCountsFn& outFn,
        void*& outCtx) noexcept;

    static constexpr UINT64 kSlabBytes = 4ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxSlabBufferBytes = 4ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxStaticGeoGpuUploadBytes = 448ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxStaticGeoGpuUploadReliefBytes = 512ull * 1024ull * 1024ull;
    static constexpr uint32_t kStaticGeoGpuUploadMaxLocalPercent = 78u;
    static constexpr uint32_t kStaticGeoGpuUploadReliefMaxLocalPercent = 75u;
    static constexpr uint32_t kStaticGeoGpuUploadRotateMaxLocalPercent = 85u;
    static constexpr uint32_t kStaticGeoGpuUploadCompactRotateMaxLocalPercent = 88u;
    static constexpr UINT64 kStaticGeoGpuUploadMinLocalReserveBytes = 128ull * 1024ull * 1024ull;
    static constexpr UINT64 kStaticGeoGpuUploadRotateMinLocalReserveBytes = 32ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxStaticL0Bytes = 192ull * 1024ull * 1024ull;
    static constexpr UINT64 kStaticL0NonLocalHeadroomBytes = 256ull * 1024ull * 1024ull;
    static constexpr UINT64 kStaticL0StagingWarmFloorBytes = 192ull * 1024ull * 1024ull;
    static constexpr size_t kMaxStaticSlabs = 176u;
    static constexpr size_t kPinnedBootStaticSlabs = 24u;
    static constexpr UINT64 kSmallStaticMetadataMaxBytes = 4096ull;
    static constexpr size_t kMaxPinnedSmallStaticSlabs = 8u;
    static constexpr size_t kSlabSampleVaSlots = 8u;
    static constexpr size_t kProactiveSweepMinStaticSlabs = 64u;
    static constexpr size_t kMaxProactiveZeroLivePurgePerSweep = 16u;
    static constexpr size_t kMaxOnDemandZeroLivePurge = 8u;
    static constexpr UINT64 kMinInvalidatedPriorityBytes = 256ull * 1024ull;
    static constexpr size_t kDynamicSlabCount = 16u;
    static constexpr size_t kPromotedPageShardCount = 64u;
    static constexpr size_t kMaxPromotedPagesPerShard = 512u;
    static constexpr size_t kMaxRecycledDynamicSlabs = 2u;
    static constexpr size_t kMaxRecycledStaticSlabs = 2u;
    static constexpr size_t kMaxDetachedStaticSlabs = 16u;
    static constexpr size_t kMaxDetachedStaticSlabsBurst = 24u;
    static constexpr size_t kMaxRetiringStaticL0Slabs = 4u;
    static constexpr uint32_t kDetachedStaticBurstMaxLocalPercent = 80u;
    static constexpr size_t kEarlyStaticFlushThreshold = 12u;
    static constexpr ULONGLONG kMinZeroLivePurgeAgeMs = 1000ull;
    static constexpr ULONGLONG kMinSparseStaticRotateAgeMs = 3000ull;
    static constexpr ULONGLONG kMinDenseStaticRotateAgeMs = 6000ull;
    static constexpr ULONGLONG kTestMinStaticRotateAgeMs = 2000ull;
    static constexpr uint64_t kMinZeroLivePurgeAgeFrames = 1ull;
    static constexpr uint64_t kMinSparseStaticRotateAgeFrames = 3ull;
    static constexpr uint64_t kMinDenseStaticRotateAgeFrames = 6ull;
    static constexpr ULONGLONG kDeepColdStaticAgeMs = 12000ull;
    static constexpr ULONGLONG kStaticTouchUpdateIntervalMs = 250ull;

    static ULONGLONG MinStaticRotateAgeMsForTier(uint32_t tier) noexcept
    {
        if (pc_compat::runtime_context::IsTestProcess()) {
            return kTestMinStaticRotateAgeMs;
        }
        if (tier <= 1u) {
            return kMinZeroLivePurgeAgeMs;
        }
        if (tier <= 3u) {
            return kMinSparseStaticRotateAgeMs;
        }
        return kMinDenseStaticRotateAgeMs;
    }

    static uint64_t MinStaticRotateAgeFramesForTier(uint32_t tier) noexcept
    {
        if (pc_compat::runtime_context::IsTestProcess()) {
            return 0ull;
        }
        if (tier <= 1u) {
            return kMinZeroLivePurgeAgeFrames;
        }
        if (tier <= 3u) {
            return kMinSparseStaticRotateAgeFrames;
        }
        return kMinDenseStaticRotateAgeFrames;
    }
    static constexpr uint32_t kDetachedPresentGraceCycles = 2u;
    static constexpr ULONGLONG kDetachedInitialGraceMs = 150ull;
    static constexpr ULONGLONG kDetachedReevictIntervalMs = 500ull;
    static constexpr ULONGLONG kDetachedSlowReevictIntervalMs = 4000ull;
    static constexpr uint32_t kMaxDetachedReevicts = 3u;
    static constexpr size_t kMaxGraceDetachedSlabs = 8u;
    static constexpr size_t kEmergencyDetachedCap = 16u;
    static constexpr size_t kIndexShardCount = 64u;
    static constexpr size_t kMaxIndexEntriesPerShard = 4096u; // 262,144 live exact entries
    static constexpr size_t kRegionShardCount = 64u;
    static constexpr size_t kMaxRegionsPerShard = 1024u; // 65,536 distinct 64 KiB pages (4 GiB VA)
    static constexpr size_t kMaxSpansPerRegion = 24u;
    static constexpr size_t kMaxRegionDirtyIntervals = 8u;
    static constexpr UINT64 kMaxCoalescedSpanBytes = 65536ull;
    static constexpr UINT64 kDirtyMergeGapBytes = 4096ull;
    static constexpr uint16_t kMaxTrackedChunks = 16u; // 16 x 4 KiB = 64 KiB
    static constexpr size_t kLargeSpanShardCount = 64u;
    static constexpr size_t kMaxLargeSpansPerShard = 128u; // 8,192 large (>64 KiB) spans
    static constexpr UINT64 kLargeChunkBytes = 65536ull;
    static constexpr uint16_t kMaxLargeChunks = 64u; // 64 x 64 KiB = 4 MiB
    static constexpr UINT64 kSpanCongruenceBaseBytes = 768ull; // lcm(16, 48, 256)
    static constexpr UINT64 kSpanCongruenceMaxModBytes = 12288ull; // 3 x 4096
    static_assert((kIndexShardCount & (kIndexShardCount - 1u)) == 0u);
    static_assert((kRegionShardCount & (kRegionShardCount - 1u)) == 0u);
    static_assert((kLargeSpanShardCount & (kLargeSpanShardCount - 1u)) == 0u);
    static_assert((kPromotedPageShardCount & (kPromotedPageShardCount - 1u)) == 0u);

    static UmaBufferSlabPool& Instance() noexcept
    {
        static auto* s_instance = new UmaBufferSlabPool();
        return *s_instance;
    }

    bool Acquire(const void* ownerResolver,
                 ID3D12Device* device,
                 UINT64 ownerEpoch,
                 QueryEvictFn queryEvictFn,
                 QueryLiveCountsFn queryLiveCountsFn,
                 UINT64 cpuAddr,
                 UINT64 copyBytes,
                 UINT elemBytes,
                 D3D12_BUFFER_SRV_FLAGS flags,
                 Microsoft::WRL::ComPtr<ID3D12Resource>& outResource,
                 UINT64& outFirstElement) noexcept
    {
        outResource.Reset();
        outFirstElement = 0ull;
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
            EnsureOwner(ownerResolver, device, ownerEpoch, queryEvictFn, queryLiveCountsFn);
        } else {
            if (queryEvictFn && queryEvictFn_.load(std::memory_order_relaxed) != queryEvictFn) {
                queryEvictFn_.store(queryEvictFn, std::memory_order_release);
            }
            if (queryLiveCountsFn && queryLiveCountsFn_.load(std::memory_order_relaxed) != queryLiveCountsFn) {
                queryLiveCountsFn_.store(queryLiveCountsFn, std::memory_order_release);
            }
        }

        auto& xray = GetPendDecXrayCounters();
        const bool xrayOn = xray.enabled.load(std::memory_order_relaxed);
        const INT64 tSlabStart = xrayOn ? QueryPendDecQpcNow() : 0LL;
        const uint64_t curMappingGen = CurrentMappingEpoch();

        constexpr UINT64 kFullDigestMaxBytes = 64ull * 1024ull;
        const bool fullDigest = (copyBytes <= kFullDigestMaxBytes);
        const IndexKey key{cpuAddr, copyBytes};
        const size_t keyHash = HashIndexKey(key);
        const size_t shardIdx = keyHash & (kIndexShardCount - 1u);
        IndexShard& shard = indexShards_[shardIdx];
        enum class SlabMissReason : uint8_t {
            NoEntry = 0u,
            DeadSlab = 1u,
            SampleDiff = 2u,
            DigestDiff = 3u,
        };
        SlabMissReason missReason = SlabMissReason::NoEntry;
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
            const bool mappingUnchanged = (cachedEntry.mappingGen == curMappingGen);
            const bool entryLiveAndAligned =
                (cachedEntry.byteOffset % alignBytes) == 0ull &&
                IsSlabGenLive(cachedEntry.isDynamic, cachedEntry.slabIdx, cachedEntry.slabGen);
            if (!entryLiveAndAligned && cachedEntry.contentMutated && mappingUnchanged) {
                seenBeforeWithDifferentContent = true;
                missReason = SlabMissReason::DeadSlab;
            } else {
                int sampleStatus = 1;
                if (cachedEntry.samples.valid) {
                    sampleStatus = VerifyUmaBoundarySamplesSeh(cpuAddr, copyBytes, cachedEntry.samples);
                }
                if (sampleStatus == 0) {
                    if (mappingUnchanged) {
                        seenBeforeWithDifferentContent = true;
                        missReason = SlabMissReason::SampleDiff;
                    } else {
                        missReason = SlabMissReason::NoEntry;
                    }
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
                                exactHits_.fetch_add(1ull, std::memory_order_relaxed);
                                if (xrayOn) {
                                    const INT64 dt = QueryPendDecQpcNow() - tSlabStart;
                                    xray.bufSlabCnt.fetch_add(1ull, std::memory_order_relaxed);
                                    xray.bufSlabExHitCnt.fetch_add(1ull, std::memory_order_relaxed);
                                    if (dt > 0LL) xray.bufSlabTicks.fetch_add(static_cast<UINT64>(dt), std::memory_order_relaxed);
                                }
                                return true;
                            }
                            missReason = SlabMissReason::DeadSlab;
                        } else if (mappingUnchanged) {
                            seenBeforeWithDifferentContent = true;
                            missReason = SlabMissReason::DigestDiff;
                        } else {
                            missReason = SlabMissReason::NoEntry;
                        }
                    }
                } else if (!entryLiveAndAligned) {
                    missReason = SlabMissReason::DeadSlab;
                }
            }
        }

        // 2) Live covering-span reuse (sub-range inside an already-uploaded static or coalesced span).
        const UINT64 regionKey = cpuAddr >> 16u;
        const bool fitsSingleRegion =
            copyBytes <= kMaxCoalescedSpanBytes &&
            ((cpuAddr + copyBytes - 1ull) >> 16u) == regionKey;
        bool regionProbed = false;
        bool regionHasDirty = false;
        bool regionShouldPromote = false;
        if (fitsSingleRegion) {
            UploadedSpan cover{};
            OverlapProbeChunk overlapChunk{};
            const bool hasSkipSlice = haveCachedEntry && seenBeforeWithDifferentContent;
            const bool foundPromoted =
                !seenBeforeWithDifferentContent &&
                FindPromotedStaticPage(regionKey, cpuAddr, copyBytes, alignBytes, cover);
            bool foundCover = foundPromoted;
            if (!foundPromoted) {
                const bool wantPromoteCheck =
                    !seenBeforeWithDifferentContent &&
                    !staticTierFull_.load(std::memory_order_acquire) &&
                    copyBytes < kMaxCoalescedSpanBytes &&
                    alignBytes <= kMaxCoalescedSpanBytes &&
                    (cpuAddr % alignBytes) == 0ull &&
                    !HasLivePromotedStaticPage(regionKey);
                foundCover = ProbeRegionState(
                    regionKey, cpuAddr, copyBytes, alignBytes, cover,
                    hasSkipSlice, cachedEntry.isDynamic, cachedEntry.slabIdx,
                    cachedEntry.slabGen, cachedEntry.byteOffset,
                    curMappingGen, wantPromoteCheck, regionHasDirty, regionShouldPromote,
                    overlapChunk);
                regionProbed = true;
            }
            if (foundCover) {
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
                            subSlabOffset, subLo, subHi, cover.slabGen, curMappingGen,
                            cover.slabIdx, cover.isDynamic, true, false, subSamples});
                        outResource = std::move(hitRes);
                        outFirstElement = subSlabOffset / static_cast<UINT64>(elemBytes);
                        coverHits_.fetch_add(1ull, std::memory_order_relaxed);
                        if (xrayOn) {
                            const INT64 dt = QueryPendDecQpcNow() - tSlabStart;
                            xray.bufSlabCnt.fetch_add(1ull, std::memory_order_relaxed);
                            xray.bufSlabCovHitCnt.fetch_add(1ull, std::memory_order_relaxed);
                            if (dt > 0LL) xray.bufSlabTicks.fetch_add(static_cast<UINT64>(dt), std::memory_order_relaxed);
                        }
                        return true;
                    }
                } else if (chunkMatch == 0) {
                    if (foundPromoted) InvalidatePromotedStaticPage(regionKey);
                    if (cover.mappingGen == curMappingGen) {
                        seenBeforeWithDifferentContent = true;
                    }
                }
            } else if (!seenBeforeWithDifferentContent && !regionHasDirty && overlapChunk.valid) {
                // Sliding-offset or variable-size transient ring detection: check a single
                // overlapping 4 KiB chunk at the same mappingGen; mismatch routes directly to
                // dynamicSlabs_ instead of flooding staticSlabs_ with NoEntry misses.
                if (VerifySingleChunkHashSeh(
                        overlapChunk.chunkAddr, overlapChunk.chunkLen, overlapChunk.expectedHash) == 0) {
                    seenBeforeWithDifferentContent = true;
                    regionShouldPromote = false;
                    InvalidatePromotedStaticPage(regionKey);
                }
            }
        }

        // 2b) Multi-page (<= 4 MiB) covering-span reuse (catches views > 64 KiB,
        //     cross-64KiB-boundary views, and sub-slices inside large geometry buffers,
        //     including slabs spilled into the dynamic tier once static slabs saturate).
        if (!seenBeforeWithDifferentContent &&
            totalLargeSpans_.load(std::memory_order_acquire) != 0u) {
            LargeStaticSpan largeCover{};
            OverlapProbeChunk largeOverlapChunk{};
            if (FindLiveLargeStaticSpan(
                    cpuAddr, copyBytes, alignBytes, curMappingGen,
                    /*wantOverlapProbe=*/!fitsSingleRegion, largeCover, largeOverlapChunk)) {
                const UINT64 relOff = cpuAddr - largeCover.baseAddr;
                uint64_t subLo = 0ull;
                uint64_t subHi = 0ull;
                UmaBoundarySamples subSamples{};
                const int chunkMatch = VerifySpanChunksAndHashSubSeh(
                    largeCover.baseAddr, largeCover.sizeBytes,
                    largeCover.chunkHashes.data(), largeCover.chunkCount,
                    relOff, copyBytes, fullDigest,
                    subLo, subHi, subSamples, kLargeChunkBytes);
                if (chunkMatch == 1) {
                    Microsoft::WRL::ComPtr<ID3D12Resource> hitRes;
                    if (TryGrabLiveSlab(largeCover.isDynamic, largeCover.slabIdx, largeCover.slabGen, hitRes)) {
                        const UINT64 subSlabOffset = largeCover.slabOffset + relOff;
                        InsertIndexEntry(shard, key, IndexEntry{
                            subSlabOffset, subLo, subHi, largeCover.slabGen, curMappingGen,
                            largeCover.slabIdx, largeCover.isDynamic, true, false, subSamples});
                        outResource = std::move(hitRes);
                        outFirstElement = subSlabOffset / static_cast<UINT64>(elemBytes);
                        largeCoverHits_.fetch_add(1ull, std::memory_order_relaxed);
                        if (xrayOn) {
                            const INT64 dt = QueryPendDecQpcNow() - tSlabStart;
                            xray.bufSlabCnt.fetch_add(1ull, std::memory_order_relaxed);
                            xray.bufSlabLargeCovHitCnt.fetch_add(1ull, std::memory_order_relaxed);
                            if (dt > 0LL) xray.bufSlabTicks.fetch_add(static_cast<UINT64>(dt), std::memory_order_relaxed);
                        }
                        return true;
                    }
                } else if (chunkMatch == 0) {
                    if (largeCover.mappingGen == curMappingGen) {
                        seenBeforeWithDifferentContent = true;
                    }
                }
            } else if (!fitsSingleRegion && largeOverlapChunk.valid) {
                if (VerifySingleChunkHashSeh(
                        largeOverlapChunk.chunkAddr, largeOverlapChunk.chunkLen,
                        largeOverlapChunk.expectedHash) == 0) {
                    seenBeforeWithDifferentContent = true;
                }
            }
        }

        // 3) Coalescing, congruence-preserving alignment & tier placement:
        //    (a) For transient mutating data, merge overlapping/adjacent dirty intervals in the
        //        same 64 KiB region so sibling sub-views share one coalesced dynamic upload.
        //    (b) Any sub-view inside a 64 KiB region that already has active dirty-mutation
        //        intervals is transient ring-buffer data -> route directly to dynamic tier so
        //        mutating rings never fill permanent static slabs.
        //    (c) For static data in a genuinely dense or overlapping 64 KiB region (never when
        //        static tier is full!), promote to the full 64 KiB committed page using congruence
        //        alignment mod lcm(align, 768) so 12/24/48/64/128/256 B sibling views hit covering
        //        reuse without sparse-page bloat or modulo misses.
        //    (d) For large (> 64 KiB or cross-64KiB-boundary) static spans, apply congruence
        //        alignment mod lcm(align, 768) so RAW and 12/24/48/64/128/256 B sub-views satisfy
        //        LargeStaticSpan modulo alignment.
        const bool regionHasDirtyActivity =
            !seenBeforeWithDifferentContent && fitsSingleRegion &&
            (regionProbed ? regionHasDirty : HasDirtyIntervalInRegion(regionKey));
        UINT64 uploadAddr = cpuAddr;
        UINT64 uploadBytes = copyBytes;
        UINT64 allocAlignMod = alignBytes;
        UINT64 allocAlignRem = 0ull;
        bool promotedCoarseStaticPage = false;
        const auto applyCongruenceAlignment = [&](UINT64 targetUploadAddr) noexcept {
            if (alignBytes <= 4096ull && (cpuAddr % alignBytes) == 0ull) {
                const UINT64 mod = std::lcm(alignBytes, kSpanCongruenceBaseBytes);
                if (mod > 0ull && mod <= kSpanCongruenceMaxModBytes) {
                    allocAlignMod = mod;
                    allocAlignRem = targetUploadAddr % mod;
                    return;
                }
            }
            allocAlignMod = alignBytes;
            const UINT64 rel = cpuAddr - targetUploadAddr;
            const UINT64 rem = rel % alignBytes;
            allocAlignRem = rem ? (alignBytes - rem) : 0ull;
        };
        if (seenBeforeWithDifferentContent && fitsSingleRegion) {
            UINT64 mergedStart = cpuAddr;
            UINT64 mergedEnd = cpuAddr + copyBytes;
            RecordAndMergeDirtyInterval(regionKey, cpuAddr, cpuAddr + copyBytes, mergedStart, mergedEnd);
            const UINT64 mergedBytes = mergedEnd - mergedStart;
            if (mergedBytes > copyBytes &&
                mergedBytes <= kMaxCoalescedSpanBytes &&
                ((cpuAddr - mergedStart) % alignBytes) == 0ull) {
                const auto mergedProbe = QueryUmaRangeStateFastCached(
                    mergedStart, static_cast<size_t>(mergedBytes));
                if (mergedProbe.readable) {
                    const UINT64 resolvedStart = mergedProbe.cpuVa ? mergedProbe.cpuVa : mergedStart;
                    if (resolvedStart == mergedStart) {
                        uploadAddr = mergedStart;
                        uploadBytes = mergedBytes;
                    }
                }
            }
        } else if (!seenBeforeWithDifferentContent && !regionHasDirtyActivity &&
                   fitsSingleRegion &&
                   !staticTierFull_.load(std::memory_order_acquire) &&
                   copyBytes < kMaxCoalescedSpanBytes &&
                   alignBytes <= kMaxCoalescedSpanBytes &&
                   (cpuAddr % alignBytes) == 0ull &&
                   (regionProbed ? regionShouldPromote : ShouldPromoteStaticRegion(regionKey, cpuAddr, copyBytes))) {
            const UINT64 page64k = cpuAddr & ~0xFFFFull;
            const auto pageProbe = QueryUmaRangeStateFastCached(
                page64k, static_cast<size_t>(kMaxCoalescedSpanBytes));
            if (pageProbe.readable) {
                const UINT64 resolvedPage = pageProbe.cpuVa ? pageProbe.cpuVa : page64k;
                if (resolvedPage == page64k) {
                    uploadAddr = page64k;
                    uploadBytes = kMaxCoalescedSpanBytes;
                    applyCongruenceAlignment(page64k);
                    promotedCoarseStaticPage = true;
                }
            }
        } else if (!seenBeforeWithDifferentContent && !fitsSingleRegion &&
                   copyBytes <= (kSlabBytes - kSpanCongruenceMaxModBytes)) {
            applyCongruenceAlignment(cpuAddr);
        }

        Microsoft::WRL::ComPtr<ID3D12Resource> slabRes;
        std::byte* slabMapped = nullptr;
        UINT64 allocOffset = 0ull;
        uint32_t allocSlabIdx = 0u;
        uint64_t allocSlabGen = 0ull;
        bool useDynamicTier = seenBeforeWithDifferentContent || regionHasDirtyActivity;
        SlabWriterGuard writerGuard;
        const INT64 tAlloc0 = xrayOn ? QueryPendDecQpcNow() : 0LL;
        if (!AllocateSlice(device, uploadBytes, allocAlignMod, allocAlignRem, useDynamicTier,
                           slabRes, slabMapped, allocOffset, allocSlabIdx, allocSlabGen, writerGuard)) {
            if (xrayOn) {
                const INT64 now = QueryPendDecQpcNow();
                if (now > tAlloc0) xray.bufSlabAllocTicks.fetch_add(static_cast<UINT64>(now - tAlloc0), std::memory_order_relaxed);
                if (now > tSlabStart) xray.bufSlabTicks.fetch_add(static_cast<UINT64>(now - tSlabStart), std::memory_order_relaxed);
            }
            return false;
        }
        const INT64 tCopy0 = xrayOn ? QueryPendDecQpcNow() : 0LL;
        if (xrayOn && tCopy0 > tAlloc0) {
            xray.bufSlabAllocTicks.fetch_add(static_cast<UINT64>(tCopy0 - tAlloc0), std::memory_order_relaxed);
        }

        const UINT64 subRelOffset = cpuAddr - uploadAddr;
        uint64_t dLo = 0ull;
        uint64_t dHi = 0ull;
        UmaBoundarySamples samples{};
        std::array<uint64_t, kMaxTrackedChunks> chunkHashes;
        std::array<uint64_t, kMaxLargeChunks> largeChunkHashes;
        uint16_t chunkCount = 0u;
        const bool trackSmallChunks = fitsSingleRegion && (uploadBytes <= kMaxCoalescedSpanBytes);
        const bool trackLargeChunks =
            !trackSmallChunks && !seenBeforeWithDifferentContent &&
            (uploadBytes <= kMaxSlabBufferBytes);
        const bool hasDigest = CopyAndHashUmaToSlabSeh(
            uploadAddr, slabMapped + allocOffset, uploadBytes,
            subRelOffset, copyBytes, fullDigest,
            dLo, dHi, samples,
            trackSmallChunks ? chunkHashes.data() : (trackLargeChunks ? largeChunkHashes.data() : nullptr),
            trackSmallChunks ? kMaxTrackedChunks : (trackLargeChunks ? kMaxLargeChunks : 0u),
            chunkCount,
            trackLargeChunks ? kLargeChunkBytes : 4096ull);
        if (!hasDigest) {
            CopyUmaToSlab(uploadAddr, slabMapped + allocOffset, uploadBytes);
        }
        if (!useDynamicTier && allocSlabIdx < kMaxStaticSlabs) {
            const size_t vaBucket = static_cast<size_t>((allocOffset >> 19u) & (kSlabSampleVaSlots - 1u));
            auto& vaSlot = staticSlabs_[allocSlabIdx].sampleVas[vaBucket];
            if (vaSlot.load(std::memory_order_relaxed) == 0ull) {
                vaSlot.store(uploadAddr, std::memory_order_relaxed);
            }
        }
        writerGuard.Release();
        if (useDynamicTier) {
            missDynamic_.fetch_add(1ull, std::memory_order_relaxed);
            dynamicCopiedBytes_.fetch_add(uploadBytes, std::memory_order_relaxed);
        } else {
            missStatic_.fetch_add(1ull, std::memory_order_relaxed);
            staticCopiedBytes_.fetch_add(uploadBytes, std::memory_order_relaxed);
        }
        if (promotedCoarseStaticPage && !useDynamicTier) {
            promotedPages_.fetch_add(1ull, std::memory_order_relaxed);
        }
        if (xrayOn) {
            const INT64 tCopy1 = QueryPendDecQpcNow();
            if (tCopy1 > tCopy0) {
                xray.bufSlabCopyTicks.fetch_add(static_cast<UINT64>(tCopy1 - tCopy0), std::memory_order_relaxed);
            }
            if (promotedCoarseStaticPage && !useDynamicTier) {
                xray.bufSlabCoalescePromotes.fetch_add(1ull, std::memory_order_relaxed);
            }
        }

        const UINT64 subSlabOffset = allocOffset + subRelOffset;
        if (hasDigest) {
            InsertIndexEntry(shard, key, IndexEntry{
                subSlabOffset, dLo, dHi, allocSlabGen, curMappingGen,
                allocSlabIdx, useDynamicTier, true,
                seenBeforeWithDifferentContent, samples});
            if (trackSmallChunks && chunkCount > 0u) {
                if (chunkCount < kMaxTrackedChunks) {
                    std::fill(chunkHashes.begin() + chunkCount, chunkHashes.end(), 0ull);
                }
                RecordUploadedSpan(
                    regionKey, uploadAddr, uploadBytes, allocOffset,
                    allocSlabGen, curMappingGen, allocSlabIdx, useDynamicTier, chunkHashes, chunkCount);
                if (promotedCoarseStaticPage && !useDynamicTier &&
                    uploadBytes == kMaxCoalescedSpanBytes && chunkCount == kMaxTrackedChunks) {
                    RecordPromotedStaticPage(
                        regionKey, uploadAddr, allocOffset, allocSlabGen, curMappingGen, allocSlabIdx, chunkHashes);
                } else if (useDynamicTier && seenBeforeWithDifferentContent) {
                    InvalidatePromotedStaticPage(regionKey);
                }
            } else if (trackLargeChunks && chunkCount > 0u) {
                if (chunkCount < kMaxLargeChunks) {
                    std::fill(largeChunkHashes.begin() + chunkCount, largeChunkHashes.end(), 0ull);
                }
                RecordLargeStaticSpan(
                    uploadAddr, uploadBytes, allocOffset,
                    allocSlabGen, curMappingGen, allocSlabIdx, useDynamicTier, largeChunkHashes, chunkCount);
            }
        }

        outResource = std::move(slabRes);
        outFirstElement = subSlabOffset / static_cast<UINT64>(elemBytes);
        if (xrayOn) {
            const INT64 dt = QueryPendDecQpcNow() - tSlabStart;
            xray.bufSlabCnt.fetch_add(1ull, std::memory_order_relaxed);
            xray.bufSlabMissCnt.fetch_add(1ull, std::memory_order_relaxed);
            switch (missReason) {
            case SlabMissReason::NoEntry:
                xray.bufSlabMissNoEntry.fetch_add(1ull, std::memory_order_relaxed);
                break;
            case SlabMissReason::DeadSlab:
                xray.bufSlabMissDeadSlab.fetch_add(1ull, std::memory_order_relaxed);
                break;
            case SlabMissReason::SampleDiff:
                xray.bufSlabMissSampleDiff.fetch_add(1ull, std::memory_order_relaxed);
                break;
            case SlabMissReason::DigestDiff:
                xray.bufSlabMissDigestDiff.fetch_add(1ull, std::memory_order_relaxed);
                break;
            }
            if (dt > 0LL) xray.bufSlabTicks.fetch_add(static_cast<UINT64>(dt), std::memory_order_relaxed);
        }
        return true;
    }

private:
    static ULONG QueryComExternalRefCount(IUnknown* obj) noexcept
    {
        if (!obj) return 0u;
        const ULONG refsAfterAdd = obj->AddRef();
        obj->Release();
        return (refsAfterAdd > 2u) ? (refsAfterAdd - 2u) : 0u;
    }

    struct Slab {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        std::byte* mapped = nullptr;
        bool isGpuUpload = false;
        bool pinnedBoot = false;
        bool isSmallMeta = false;
        bool mirrorPurged = false;
        std::atomic<bool> hasSpilledStatic{false};
        uint64_t allocSeq = 0ull;
        std::atomic<ULONGLONG> lastTouchMs{0ull};
        std::atomic<uint64_t> lastTouchPresentEpoch{0ull};
        std::atomic<UINT64> invalidatedBytes{0ull};
        std::atomic<uint32_t> allocSlices{0u};
        std::atomic<UINT64> maxSliceBytes{0ull};
        std::atomic<UINT64> cursor{0ull};
        std::atomic<uint64_t> generation{0ull};
        std::atomic<uint32_t> activeWriters{0u};
        std::array<std::atomic<UINT64>, kSlabSampleVaSlots> sampleVas{};
        uint64_t cachedUnmappedXmemGen = 0ull;
        uint32_t cachedUnmappedSampled = 0u;
        uint32_t cachedUnmappedCount = 0u;

        void NoteSliceBytes(UINT64 bytes) noexcept
        {
            UINT64 prev = maxSliceBytes.load(std::memory_order_relaxed);
            while (bytes > prev &&
                   !maxSliceBytes.compare_exchange_weak(prev, bytes, std::memory_order_relaxed)) {}
        }

        void ClearSampleVas() noexcept
        {
            for (auto& v : sampleVas) {
                v.store(0ull, std::memory_order_relaxed);
            }
            cachedUnmappedXmemGen = 0ull;
            cachedUnmappedSampled = 0u;
            cachedUnmappedCount = 0u;
        }

        void NoteTouch(ULONGLONG nowMs, uint64_t presentEpoch) noexcept
        {
            const ULONGLONG prev = lastTouchMs.load(std::memory_order_relaxed);
            if (nowMs >= prev + kStaticTouchUpdateIntervalMs || prev == 0ull) {
                lastTouchMs.store(nowMs, std::memory_order_relaxed);
            }
            if (presentEpoch != 0ull &&
                lastTouchPresentEpoch.load(std::memory_order_relaxed) != presentEpoch) {
                lastTouchPresentEpoch.store(presentEpoch, std::memory_order_relaxed);
            }
        }
    };

    struct StaticSlabLiveCounts {
        bool valid = false;
        uint32_t direct = 0u;
        uint32_t total = 0u;
        uint64_t generation = 0ull;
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
    };

    struct DroppedSlab {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        std::byte* mapped = nullptr;
        bool isGpuUpload = false;
    };

    struct DetachedSlab {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        std::byte* mapped = nullptr;
        uint32_t presentCycles = 0u;
        uint32_t evictCount = 0u;
        ULONGLONG detachTickMs = 0ull;
        ULONGLONG lastEvictTickMs = 0ull;
        bool evictedFromMirror = false;
        bool fromStaticTier = false;
        bool isGpuUpload = false;
        bool hasSpilledStatic = false;
    };

    static void ReleaseSingleSlab(Microsoft::WRL::ComPtr<ID3D12Resource>& resource, std::byte*& mapped) noexcept
    {
        if (!pc_compat::pool_core::IsProcessShuttingDown()) {
            pc_compat::pool_core::SafeUnmapIfSoleOwner(resource.Get(), mapped);
        }
        pc_compat::pool_core::SafeReleaseComOnTeardown(resource);
        mapped = nullptr;
    }

    static void PushDroppedOrRelease(
        Microsoft::WRL::ComPtr<ID3D12Resource>&& resource, std::byte* mapped,
        std::vector<DroppedSlab>& outDropped, bool isGpuUpload = false) noexcept
    {
        if (!resource) return;
        try {
            outDropped.push_back(DroppedSlab{std::move(resource), mapped, isGpuUpload});
        } catch (...) {
            ReleaseSingleSlab(resource, mapped);
        }
    }

    static void ReleaseDroppedSlabs(std::vector<DroppedSlab>& dropped) noexcept
    {
        for (auto& d : dropped) ReleaseSingleSlab(d.resource, d.mapped);
        dropped.clear();
    }

    static void DetachSlabLocked(Slab& s, std::vector<DroppedSlab>& outDropped) noexcept
    {
        s.generation.fetch_add(1ull, std::memory_order_release);
        PushDroppedOrRelease(std::move(s.resource), s.mapped, outDropped, s.isGpuUpload);
        s.mapped = nullptr;
        s.isGpuUpload = false;
        s.pinnedBoot = false;
        s.isSmallMeta = false;
        s.mirrorPurged = false;
        s.hasSpilledStatic.store(false, std::memory_order_relaxed);
        s.allocSeq = 0ull;
        s.lastTouchMs.store(0ull, std::memory_order_relaxed);
        s.lastTouchPresentEpoch.store(0ull, std::memory_order_relaxed);
        s.invalidatedBytes.store(0ull, std::memory_order_relaxed);
        s.allocSlices.store(0u, std::memory_order_relaxed);
        s.maxSliceBytes.store(0ull, std::memory_order_relaxed);
        s.ClearSampleVas();
        s.cursor.store(0ull, std::memory_order_release);
    }

    void UpdateLiveStaticCountLocked() noexcept
    {
        size_t live = 0u;
        for (const auto& s : staticSlabs_) {
            if (s.resource) {
                ++live;
            }
        }
        liveStaticCount_.store(live, std::memory_order_relaxed);
    }

    size_t CountLiveSmallStaticLocked() const noexcept
    {
        size_t liveSmall = 0u;
        for (const auto& s : staticSlabs_) {
            if (s.resource && s.isSmallMeta) {
                ++liveSmall;
            }
        }
        return liveSmall;
    }

    void QueueDetachedSlabLocked(Slab& s, std::vector<DroppedSlab>& outFallbackDropped,
                                 bool fromStaticTier = false) noexcept
    {
        const bool wasGpuUpload = s.isGpuUpload;
        const bool hadSpilledStatic = s.hasSpilledStatic.exchange(false, std::memory_order_acq_rel);
        s.generation.fetch_add(1ull, std::memory_order_release);
        if (s.resource) {
            try {
                detachedSlabs_.push_back(DetachedSlab{
                    std::move(s.resource), s.mapped, 0u, 0u, GetTickCount64(), 0ull,
                    false, fromStaticTier, wasGpuUpload, hadSpilledStatic});
                detachedCount_.store(detachedSlabs_.size(), std::memory_order_release);
                if (fromStaticTier) {
                    staticRotated_.fetch_add(1ull, std::memory_order_relaxed);
                } else {
                    totalDynDetached_.fetch_add(1ull, std::memory_order_relaxed);
                    auto& xray = GetPendDecXrayCounters();
                    if (xray.enabled.load(std::memory_order_relaxed)) {
                        xray.bufSlabDynDetached.fetch_add(1ull, std::memory_order_relaxed);
                    }
                }
            } catch (...) {
                PushDroppedOrRelease(std::move(s.resource), s.mapped, outFallbackDropped, wasGpuUpload);
            }
        }
        s.mapped = nullptr;
        s.isGpuUpload = false;
        s.pinnedBoot = false;
        s.isSmallMeta = false;
        s.mirrorPurged = false;
        s.hasSpilledStatic.store(false, std::memory_order_relaxed);
        s.allocSeq = 0ull;
        s.lastTouchMs.store(0ull, std::memory_order_relaxed);
        s.lastTouchPresentEpoch.store(0ull, std::memory_order_relaxed);
        s.invalidatedBytes.store(0ull, std::memory_order_relaxed);
        s.allocSlices.store(0u, std::memory_order_relaxed);
        s.maxSliceBytes.store(0ull, std::memory_order_relaxed);
        s.ClearSampleVas();
        s.cursor.store(0ull, std::memory_order_release);
        if (fromStaticTier) {
            UpdateLiveStaticCountLocked();
            if (CountLiveSmallStaticLocked() < kMaxPinnedSmallStaticSlabs) {
                smallMetaTierFull_.store(false, std::memory_order_release);
            }
        }
    }

    size_t CountUnevictedDetachedLocked() const noexcept
    {
        size_t count = 0u;
        for (const auto& d : detachedSlabs_) {
            if (d.resource && !d.evictedFromMirror) ++count;
        }
        return count;
    }

    size_t CountEmergencyEvictableDetachedLocked(ULONGLONG nowTickMs) const noexcept
    {
        size_t count = 0u;
        for (const auto& d : detachedSlabs_) {
            if (!d.resource || d.evictedFromMirror) continue;
            if (!(d.fromStaticTier || d.hasSpilledStatic) ||
                (d.presentCycles >= kDetachedPresentGraceCycles &&
                 nowTickMs >= d.detachTickMs &&
                 (nowTickMs - d.detachTickMs) >= kDetachedInitialGraceMs)) {
                ++count;
            }
        }
        return count;
    }

    size_t CountDetachedStaticLocked() const noexcept
    {
        size_t count = 0u;
        for (const auto& d : detachedSlabs_) {
            if (d.resource && d.fromStaticTier) ++count;
        }
        return count;
    }

    UINT64 RetiringStaticBarBytesLocked() const noexcept
    {
        UINT64 bytes = 0ull;
        for (const auto& d : detachedSlabs_) {
            if (d.resource && d.fromStaticTier && d.isGpuUpload) {
                bytes += kSlabBytes;
            }
        }
        return bytes;
    }

    void ReclaimExclusivelyOwnedDetachedLocked(std::vector<DroppedSlab>& outRelease,
                                               bool allowRecycle) noexcept
    {
        size_t writePos = 0u;
        for (size_t i = 0u; i < detachedSlabs_.size(); ++i) {
            auto& d = detachedSlabs_[i];
            if (!d.resource) {
                continue;
            }
            if (pc_compat::pool_core::IsComExclusivelyOwned(d.resource.Get())) {
                if (allowRecycle) {
                    if (d.fromStaticTier) {
                        auto& staticRecycle = d.isGpuUpload ? recycledStaticBarSlabs_ : recycledStaticL0Slabs_;
                        if (staticRecycle.size() < kMaxRecycledStaticSlabs) {
                            try {
                                staticRecycle.push_back(DroppedSlab{std::move(d.resource), d.mapped, d.isGpuUpload});
                                d.mapped = nullptr;
                                continue;
                            } catch (...) {
                            }
                        }
                    } else if (recycledSlabs_.size() < kMaxRecycledDynamicSlabs) {
                        try {
                            recycledSlabs_.push_back(DroppedSlab{std::move(d.resource), d.mapped, false});
                            d.mapped = nullptr;
                            continue;
                        } catch (...) {
                        }
                    }
                }
                try {
                    outRelease.push_back(DroppedSlab{std::move(d.resource), d.mapped, d.isGpuUpload});
                    d.mapped = nullptr;
                    continue;
                } catch (...) {
                }
            }
            if (writePos != i) {
                detachedSlabs_[writePos] = std::move(d);
            }
            ++writePos;
        }
        detachedSlabs_.resize(writePos);
        detachedCount_.store(detachedSlabs_.size(), std::memory_order_release);
    }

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
            return static_cast<size_t>(pc_compat::hash::SplitMix64(
                k.cpuAddr ^ (k.copyBytes * pc_compat::hash::kFibHash64Multiplier)));
        }
    };

    uint64_t CurrentMappingEpoch() const noexcept
    {
        return mapped_identity::MappingGeneration() ^
               localInvalidateEpoch_.load(std::memory_order_acquire);
    }

    struct IndexEntry {
        UINT64 byteOffset = 0ull;
        uint64_t digestLo = 0ull;
        uint64_t digestHi = 0ull;
        uint64_t slabGen = 0ull;
        uint64_t mappingGen = 0ull;
        uint32_t slabIdx = 0u;
        bool isDynamic = false;
        bool hasDigest = false;
        bool contentMutated = false;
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
        uint64_t mappingGen = 0ull;
        uint32_t slabIdx = 0u;
        bool isDynamic = false;
        uint16_t chunkCount = 0u;
        std::array<uint64_t, kMaxTrackedChunks> chunkHashes{};
    };

    struct DirtyInterval {
        UINT64 start = 0ull;
        UINT64 end = 0ull;
    };

    struct RegionState {
        std::vector<UploadedSpan> spans;
        std::array<DirtyInterval, kMaxRegionDirtyIntervals> dirty{};
        uint32_t dirtyCount = 0u;
    };

    struct RegionCoalesceShard {
        SRWLOCK lock = SRWLOCK_INIT;
        std::atomic<uint64_t> bloom{0ull};
        std::unordered_map<UINT64, RegionState> regions;
    };

    struct LargeSpanBounds {
        UINT64 baseAddr = 0ull;
        UINT64 sizeBytes = 0ull;
        UINT64 slabOffset = 0ull;
        uint64_t slabGen = 0ull;
        uint32_t slabIdx = 0u;
        uint16_t chunkCount = 0u;
        bool isDynamic = false;
    };

    struct LargeStaticSpan {
        UINT64 baseAddr = 0ull;
        UINT64 sizeBytes = 0ull;
        UINT64 slabOffset = 0ull;
        uint64_t slabGen = 0ull;
        uint64_t mappingGen = 0ull;
        uint32_t slabIdx = 0u;
        bool isDynamic = false;
        uint16_t chunkCount = 0u;
        std::array<uint64_t, kMaxLargeChunks> chunkHashes{};
    };

    struct LargeSpanShard {
        SRWLOCK lock = SRWLOCK_INIT;
        std::atomic<uint32_t> spanCount{0u};
        std::vector<LargeSpanBounds> bounds;
        std::vector<LargeStaticSpan> spans;
    };

    struct PromotedPageShard {
        SRWLOCK lock = SRWLOCK_INIT;
        std::atomic<uint64_t> bloom{0ull};
        std::unordered_map<UINT64, UploadedSpan> pages;
    };

    static constexpr uint64_t RegionKeyBloomBit(UINT64 regionKey) noexcept
    {
        const uint64_t mixed = (regionKey >> 6u) * 0x9E3779B97F4A7C15ull;
        return 1ull << (mixed >> 58u);
    }

    static void RecomputePromotedBloomLocked(PromotedPageShard& pShard) noexcept
    {
        uint64_t mask = 0ull;
        for (const auto& kv : pShard.pages) {
            mask |= RegionKeyBloomBit(kv.first);
        }
        pShard.bloom.store(mask, std::memory_order_release);
    }

    static void RecomputeRegionBloomLocked(RegionCoalesceShard& rShard) noexcept
    {
        uint64_t mask = 0ull;
        for (const auto& kv : rShard.regions) {
            mask |= RegionKeyBloomBit(kv.first);
        }
        rShard.bloom.store(mask, std::memory_order_release);
    }

    static LargeSpanBounds MakeLargeSpanBounds(const LargeStaticSpan& sp) noexcept
    {
        return LargeSpanBounds{
            sp.baseAddr, sp.sizeBytes, sp.slabOffset,
            sp.slabGen, sp.slabIdx, sp.chunkCount, sp.isDynamic};
    }

    bool FindPromotedStaticPage(UINT64 regionKey, UINT64 cpuAddr, UINT64 copyBytes,
                                UINT64 alignBytes, UploadedSpan& outSpan) const noexcept
    {
        const PromotedPageShard& pShard = promotedPageShards_[regionKey & (kPromotedPageShardCount - 1u)];
        if ((pShard.bloom.load(std::memory_order_acquire) & RegionKeyBloomBit(regionKey)) == 0ull) {
            return false;
        }
        SharedSrwLockGuard readGuard(const_cast<SRWLOCK&>(pShard.lock));
        const auto it = pShard.pages.find(regionKey);
        if (it == pShard.pages.end()) return false;
        const UploadedSpan& sp = it->second;
        if (sp.chunkCount == 0u || sp.sizeBytes < copyBytes ||
            cpuAddr < sp.baseAddr || (cpuAddr - sp.baseAddr) > (sp.sizeBytes - copyBytes)) {
            return false;
        }
        const UINT64 relOff = cpuAddr - sp.baseAddr;
        if (((sp.slabOffset + relOff) % alignBytes) != 0ull) return false;
        if (!IsSlabGenLive(false, sp.slabIdx, sp.slabGen)) return false;
        outSpan = sp;
        return true;
    }

    bool HasLivePromotedStaticPage(UINT64 regionKey) const noexcept
    {
        const PromotedPageShard& pShard = promotedPageShards_[regionKey & (kPromotedPageShardCount - 1u)];
        if ((pShard.bloom.load(std::memory_order_acquire) & RegionKeyBloomBit(regionKey)) == 0ull) {
            return false;
        }
        SharedSrwLockGuard readGuard(const_cast<SRWLOCK&>(pShard.lock));
        const auto it = pShard.pages.find(regionKey);
        return it != pShard.pages.end() && IsSlabGenLive(false, it->second.slabIdx, it->second.slabGen);
    }

    void RecordPromotedStaticPage(UINT64 regionKey, UINT64 pageBaseAddr, UINT64 slabOffset,
                                  uint64_t slabGen, uint64_t mappingGen, uint32_t slabIdx,
                                  const std::array<uint64_t, kMaxTrackedChunks>& chunkHashes) noexcept
    {
        PromotedPageShard& pShard = promotedPageShards_[regionKey & (kPromotedPageShardCount - 1u)];
        ExclusiveSrwLockGuard writeGuard(pShard.lock);
        bool erasedAny = false;
        if (pShard.pages.size() >= kMaxPromotedPagesPerShard &&
            pShard.pages.find(regionKey) == pShard.pages.end()) {
            for (auto it = pShard.pages.begin(); it != pShard.pages.end();) {
                if (!IsSlabGenLive(false, it->second.slabIdx, it->second.slabGen)) {
                    it = pShard.pages.erase(it);
                    erasedAny = true;
                } else {
                    ++it;
                }
            }
            if (erasedAny) {
                RecomputePromotedBloomLocked(pShard);
            }
            if (pShard.pages.size() >= kMaxPromotedPagesPerShard) {
                return;
            }
        }
        try {
            pShard.pages[regionKey] = UploadedSpan{
                regionKey, pageBaseAddr, kMaxCoalescedSpanBytes, slabOffset,
                slabGen, mappingGen, slabIdx, false, kMaxTrackedChunks, chunkHashes};
            pShard.bloom.fetch_or(RegionKeyBloomBit(regionKey), std::memory_order_release);
        } catch (...) {
        }
    }

    void InvalidatePromotedStaticPage(UINT64 regionKey) noexcept
    {
        PromotedPageShard& pShard = promotedPageShards_[regionKey & (kPromotedPageShardCount - 1u)];
        if ((pShard.bloom.load(std::memory_order_acquire) & RegionKeyBloomBit(regionKey)) == 0ull) {
            return;
        }
        ExclusiveSrwLockGuard writeGuard(pShard.lock);
        if (pShard.pages.erase(regionKey) != 0u) {
            RecomputePromotedBloomLocked(pShard);
        }
    }

    static size_t HashIndexKey(const IndexKey& k) noexcept
    {
        return IndexKeyHash{}(k);
    }

    void InsertIndexEntry(IndexShard& shard, const IndexKey& key, const IndexEntry& entry) noexcept
    {
        ExclusiveSrwLockGuard writeGuard(shard.lock);
        if (shard.entries.size() >= kMaxIndexEntriesPerShard &&
            shard.entries.find(key) == shard.entries.end()) {
            for (auto it = shard.entries.begin(); it != shard.entries.end();) {
                if (!IsSlabGenLive(it->second.isDynamic, it->second.slabIdx, it->second.slabGen)) {
                    it = shard.entries.erase(it);
                } else {
                    ++it;
                }
            }
            if (shard.entries.size() >= kMaxIndexEntriesPerShard) {
                size_t evicted = 0u;
                for (auto it = shard.entries.begin(); it != shard.entries.end() && evicted < 256u;) {
                    if (it->second.isDynamic) {
                        it = shard.entries.erase(it);
                        ++evicted;
                    } else {
                        ++it;
                    }
                }
            }
            if (shard.entries.size() >= kMaxIndexEntriesPerShard) {
                auto it = shard.entries.begin();
                if (it != shard.entries.end()) {
                    shard.entries.erase(it);
                }
            }
        }
        try {
            shard.entries[key] = entry;
        } catch (...) {
        }
    }

    bool EvaluatePromoteLocked(const RegionState& reg, UINT64 cpuAddr, UINT64 copyBytes) const noexcept
    {
        if (reg.dirtyCount > 0u) {
            return false;
        }
        const UINT64 reqEnd = cpuAddr + copyBytes;
        uint32_t distinctLiveStaticCount = 0u;
        UINT64 distinctLiveStaticBytes = 0ull;
        bool overlapDetected = false;
        for (const UploadedSpan& sp : reg.spans) {
            if (sp.chunkCount == 0u || sp.isDynamic) {
                continue;
            }
            if (!IsSlabGenLive(false, sp.slabIdx, sp.slabGen)) {
                continue;
            }
            // Never re-promote a 64 KiB region that already has a live full-page static cover.
            if (sp.sizeBytes >= kMaxCoalescedSpanBytes) {
                return false;
            }
            if (sp.baseAddr == cpuAddr && sp.sizeBytes == copyBytes) {
                continue;
            }
            const UINT64 spEnd = sp.baseAddr + sp.sizeBytes;
            if (!overlapDetected) {
                if (cpuAddr < spEnd && sp.baseAddr < reqEnd) {
                    overlapDetected = true;
                } else {
                    for (const UploadedSpan& other : reg.spans) {
                        if (&other == &sp) break;
                        if (other.chunkCount == 0u || other.isDynamic) continue;
                        if (!IsSlabGenLive(false, other.slabIdx, other.slabGen)) continue;
                        if (sp.baseAddr < other.baseAddr + other.sizeBytes && other.baseAddr < spEnd) {
                            overlapDetected = true;
                            break;
                        }
                    }
                }
            }
            ++distinctLiveStaticCount;
            distinctLiveStaticBytes += sp.sizeBytes;
            if (distinctLiveStaticBytes > kMaxCoalescedSpanBytes * 2ull) {
                distinctLiveStaticBytes = kMaxCoalescedSpanBytes * 2ull;
            }
        }
        constexpr uint32_t kMinViewsForOverlapPromote = 3u;
        constexpr UINT64 kOverlapPromoteBytes = 49152ull;
        return overlapDetected &&
               distinctLiveStaticCount >= kMinViewsForOverlapPromote &&
               (distinctLiveStaticBytes + copyBytes) >= kOverlapPromoteBytes;
    }

    struct OverlapProbeChunk {
        UINT64 chunkAddr = 0ull;
        UINT64 chunkLen = 0ull;
        uint64_t expectedHash = 0ull;
        bool valid = false;
    };

    // Combined single-lock probe replacing 3 separate regionShards_ lookups
    // (FindLiveCoveringSpan + HasDirtyIntervalInRegion + ShouldPromoteStaticRegion)
    // and capturing an overlapping-chunk probe for sliding/variable-size ring detection.
    bool ProbeRegionState(UINT64 regionKey, UINT64 cpuAddr, UINT64 copyBytes,
                          UINT64 alignBytes, UploadedSpan& outSpan,
                          bool hasSkipSlice, bool skipIsDynamic,
                          uint32_t skipSlabIdx, uint64_t skipSlabGen,
                          UINT64 skipByteOffset,
                          uint64_t curMappingGen,
                          bool wantPromoteCheck,
                          bool& outHasDirty,
                          bool& outShouldPromote,
                          OverlapProbeChunk& outOverlapChunk) const noexcept
    {
        outHasDirty = false;
        outShouldPromote = false;
        outOverlapChunk = {};
        const RegionCoalesceShard& rShard = regionShards_[regionKey & (kRegionShardCount - 1u)];
        if ((rShard.bloom.load(std::memory_order_acquire) & RegionKeyBloomBit(regionKey)) == 0ull) {
            return false;
        }
        SharedSrwLockGuard readGuard(const_cast<SRWLOCK&>(rShard.lock));
        const auto it = rShard.regions.find(regionKey);
        if (it == rShard.regions.end()) {
            return false;
        }
        const RegionState& reg = it->second;
        outHasDirty = (reg.dirtyCount > 0u);
        const auto& spans = reg.spans;
        const UINT64 reqEnd = cpuAddr + copyBytes;
        for (size_t idx = spans.size(); idx > 0u; --idx) {
            const UploadedSpan& sp = spans[idx - 1u];
            if (sp.chunkCount == 0u) {
                continue;
            }
            const bool covers =
                (sp.sizeBytes >= copyBytes) &&
                (cpuAddr >= sp.baseAddr) &&
                ((cpuAddr - sp.baseAddr) <= (sp.sizeBytes - copyBytes));
            if (!covers) {
                if (!outHasDirty && !outOverlapChunk.valid &&
                    sp.mappingGen == curMappingGen &&
                    sp.baseAddr < reqEnd && cpuAddr < (sp.baseAddr + sp.sizeBytes)) {
                    const UINT64 ovStart = (std::max)(sp.baseAddr, cpuAddr);
                    const UINT64 cIdx = (ovStart - sp.baseAddr) / 4096ull;
                    if (cIdx < sp.chunkCount) {
                        const UINT64 cOff = cIdx * 4096ull;
                        const UINT64 cLen = (std::min)(4096ull, sp.sizeBytes - cOff);
                        outOverlapChunk = OverlapProbeChunk{
                            sp.baseAddr + cOff, cLen, sp.chunkHashes[cIdx], true};
                    }
                }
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
                if (!outHasDirty && !outOverlapChunk.valid && sp.mappingGen == curMappingGen) {
                    const UINT64 cIdx = relOff / 4096ull;
                    if (cIdx < sp.chunkCount) {
                        const UINT64 cOff = cIdx * 4096ull;
                        const UINT64 cLen = (std::min)(4096ull, sp.sizeBytes - cOff);
                        outOverlapChunk = OverlapProbeChunk{
                            sp.baseAddr + cOff, cLen, sp.chunkHashes[cIdx], true};
                    }
                }
                continue;
            }
            constexpr UINT64 kChunkBytes = 4096ull;
            const UINT64 firstChunk = relOff / kChunkBytes;
            const UINT64 lastChunk = (relOff + copyBytes - 1ull) / kChunkBytes;
            const UINT64 checkEnd = (std::min)((lastChunk + 1ull) * kChunkBytes, sp.sizeBytes);
            const UINT64 checkBytes = checkEnd - (firstChunk * kChunkBytes);
            if (checkBytes > (std::max)(copyBytes * 2ull, kChunkBytes * 3ull)) {
                continue;
            }
            outSpan = sp;
            return true;
        }
        if (wantPromoteCheck && !outHasDirty) {
            outShouldPromote = EvaluatePromoteLocked(reg, cpuAddr, copyBytes);
        }
        return false;
    }

    bool HasDirtyIntervalInRegion(UINT64 regionKey) const noexcept
    {
        const RegionCoalesceShard& rShard = regionShards_[regionKey & (kRegionShardCount - 1u)];
        if ((rShard.bloom.load(std::memory_order_acquire) & RegionKeyBloomBit(regionKey)) == 0ull) {
            return false;
        }
        SharedSrwLockGuard readGuard(const_cast<SRWLOCK&>(rShard.lock));
        const auto it = rShard.regions.find(regionKey);
        return it != rShard.regions.end() && it->second.dirtyCount > 0u;
    }

    bool ShouldPromoteStaticRegion(UINT64 regionKey, UINT64 cpuAddr, UINT64 copyBytes) const noexcept
    {
        if (staticTierFull_.load(std::memory_order_acquire) || HasLivePromotedStaticPage(regionKey)) {
            return false;
        }
        const RegionCoalesceShard& rShard = regionShards_[regionKey & (kRegionShardCount - 1u)];
        if ((rShard.bloom.load(std::memory_order_acquire) & RegionKeyBloomBit(regionKey)) == 0ull) {
            return false;
        }
        SharedSrwLockGuard readGuard(const_cast<SRWLOCK&>(rShard.lock));
        const auto it = rShard.regions.find(regionKey);
        if (it == rShard.regions.end()) {
            return false;
        }
        return EvaluatePromoteLocked(it->second, cpuAddr, copyBytes);
    }

    bool FindLiveLargeStaticSpan(UINT64 cpuAddr, UINT64 copyBytes, UINT64 alignBytes,
                                 uint64_t curMappingGen, bool wantOverlapProbe,
                                 LargeStaticSpan& outSpan,
                                 OverlapProbeChunk& outOverlapChunk) const noexcept
    {
        outOverlapChunk = {};
        const UINT64 curBucket = cpuAddr >> 20u;
        const uint64_t activeMask = largeBucketMask_.load(std::memory_order_acquire);
        if (activeMask == 0ull) {
            return false;
        }
        const UINT64 reqEnd = cpuAddr + copyBytes;
        for (UINT64 delta = 0ull; delta <= 4ull; ++delta) {
            if (delta > curBucket) {
                break;
            }
            const UINT64 bucket = curBucket - delta;
            const size_t shardIdx = static_cast<size_t>(bucket & (kLargeSpanShardCount - 1u));
            if ((activeMask & (1ull << shardIdx)) == 0ull) {
                continue;
            }
            const LargeSpanShard& lShard = largeSpanShards_[shardIdx];
            if (lShard.spanCount.load(std::memory_order_acquire) == 0u) {
                continue;
            }
            SharedSrwLockGuard readGuard(const_cast<SRWLOCK&>(lShard.lock));
            const auto& bounds = lShard.bounds;
            for (size_t idx = bounds.size(); idx > 0u; --idx) {
                const LargeSpanBounds& b = bounds[idx - 1u];
                if (b.chunkCount == 0u) {
                    continue;
                }
                const bool covers =
                    (b.sizeBytes >= copyBytes) &&
                    (cpuAddr >= b.baseAddr) &&
                    ((cpuAddr - b.baseAddr) <= (b.sizeBytes - copyBytes));
                if (!covers) {
                    if (wantOverlapProbe && !outOverlapChunk.valid &&
                        b.baseAddr < reqEnd && cpuAddr < (b.baseAddr + b.sizeBytes)) {
                        const LargeStaticSpan& sp = lShard.spans[idx - 1u];
                        if (sp.mappingGen == curMappingGen) {
                            const UINT64 ovStart = (std::max)(sp.baseAddr, cpuAddr);
                            const UINT64 cIdx = (ovStart - sp.baseAddr) / kLargeChunkBytes;
                            if (cIdx < sp.chunkCount) {
                                const UINT64 cOff = cIdx * kLargeChunkBytes;
                                const UINT64 cLen = (std::min)(kLargeChunkBytes, sp.sizeBytes - cOff);
                                outOverlapChunk = OverlapProbeChunk{
                                    sp.baseAddr + cOff, cLen, sp.chunkHashes[cIdx], true};
                            }
                        }
                    }
                    continue;
                }
                const UINT64 relOff = cpuAddr - b.baseAddr;
                if (((b.slabOffset + relOff) % alignBytes) != 0ull) {
                    continue;
                }
                if (!IsSlabGenLive(b.isDynamic, b.slabIdx, b.slabGen)) {
                    continue;
                }
                const UINT64 firstChunk = relOff / kLargeChunkBytes;
                const UINT64 lastChunk = (relOff + copyBytes - 1ull) / kLargeChunkBytes;
                const UINT64 checkEnd = (std::min)((lastChunk + 1ull) * kLargeChunkBytes, b.sizeBytes);
                const UINT64 checkBytes = checkEnd - (firstChunk * kLargeChunkBytes);
                if (checkBytes > (std::max)(copyBytes * 4ull, kLargeChunkBytes * 2ull)) {
                    continue;
                }
                outSpan = lShard.spans[idx - 1u];
                return true;
            }
        }
        return false;
    }

    void RecordLargeStaticSpan(UINT64 baseAddr, UINT64 sizeBytes, UINT64 slabOffset,
                               uint64_t slabGen, uint64_t mappingGen, uint32_t slabIdx, bool isDynamic,
                               const std::array<uint64_t, kMaxLargeChunks>& chunkHashes,
                               uint16_t chunkCount) noexcept
    {
        const UINT64 bucket = baseAddr >> 20u;
        const size_t shardIdx = static_cast<size_t>(bucket & (kLargeSpanShardCount - 1u));
        LargeSpanShard& lShard = largeSpanShards_[shardIdx];
        ExclusiveSrwLockGuard writeGuard(lShard.lock);
        const LargeStaticSpan incoming{
            baseAddr, sizeBytes, slabOffset, slabGen, mappingGen, slabIdx, isDynamic, chunkCount, chunkHashes};
        const LargeSpanBounds incomingBounds = MakeLargeSpanBounds(incoming);
        for (size_t i = 0u; i < lShard.spans.size(); ++i) {
            if (lShard.bounds[i].baseAddr == baseAddr && lShard.bounds[i].sizeBytes == sizeBytes) {
                lShard.spans[i] = incoming;
                lShard.bounds[i] = incomingBounds;
                return;
            }
        }
        if (lShard.spans.size() >= kMaxLargeSpansPerShard) {
            const size_t prevSize = lShard.spans.size();
            size_t writePos = 0u;
            for (size_t i = 0u; i < prevSize; ++i) {
                const auto& b = lShard.bounds[i];
                if (b.chunkCount != 0u && IsSlabGenLive(b.isDynamic, b.slabIdx, b.slabGen)) {
                    if (writePos != i) {
                        lShard.spans[writePos] = lShard.spans[i];
                        lShard.bounds[writePos] = b;
                    }
                    ++writePos;
                }
            }
            if (writePos < prevSize) {
                lShard.spans.resize(writePos);
                lShard.bounds.resize(writePos);
                lShard.spanCount.store(static_cast<uint32_t>(writePos), std::memory_order_release);
                if (writePos == 0u) {
                    largeBucketMask_.fetch_and(~(1ull << shardIdx), std::memory_order_release);
                }
                totalLargeSpans_.fetch_sub(static_cast<uint32_t>(prevSize - writePos), std::memory_order_release);
            }
            if (lShard.spans.size() >= kMaxLargeSpansPerShard) {
                size_t victim = 0u;
                for (size_t i = 0u; i < lShard.bounds.size(); ++i) {
                    if (lShard.bounds[i].isDynamic) {
                        victim = i;
                        break;
                    }
                }
                lShard.spans[victim] = incoming;
                lShard.bounds[victim] = incomingBounds;
                return;
            }
        }
        try {
            lShard.spans.reserve(lShard.spans.size() + 1u);
            lShard.bounds.reserve(lShard.bounds.size() + 1u);
            lShard.spans.push_back(incoming);
            lShard.bounds.push_back(incomingBounds);
            lShard.spanCount.store(static_cast<uint32_t>(lShard.spans.size()), std::memory_order_release);
            largeBucketMask_.fetch_or(1ull << shardIdx, std::memory_order_release);
            totalLargeSpans_.fetch_add(1u, std::memory_order_release);
        } catch (...) {
            if (lShard.spans.size() > lShard.bounds.size()) {
                lShard.spans.pop_back();
            }
        }
    }

    void PruneRegionShardLocked(RegionCoalesceShard& rShard) noexcept
    {
        bool erasedAny = false;
        for (auto it = rShard.regions.begin(); it != rShard.regions.end();) {
            auto& spans = it->second.spans;
            size_t writePos = 0u;
            for (size_t i = 0u; i < spans.size(); ++i) {
                if (spans[i].chunkCount != 0u &&
                    IsSlabGenLive(spans[i].isDynamic, spans[i].slabIdx, spans[i].slabGen)) {
                    if (writePos != i) spans[writePos] = spans[i];
                    ++writePos;
                }
            }
            spans.resize(writePos);
            if (spans.empty() && it->second.dirtyCount == 0u) {
                it = rShard.regions.erase(it);
                erasedAny = true;
            } else {
                ++it;
            }
        }
        if (erasedAny) {
            RecomputeRegionBloomLocked(rShard);
        }
    }

    void RecordUploadedSpan(UINT64 regionKey, UINT64 baseAddr, UINT64 sizeBytes,
                            UINT64 slabOffset, uint64_t slabGen, uint64_t mappingGen, uint32_t slabIdx,
                            bool isDynamic,
                            const std::array<uint64_t, kMaxTrackedChunks>& chunkHashes,
                            uint16_t chunkCount) noexcept
    {
        RegionCoalesceShard& rShard = regionShards_[regionKey & (kRegionShardCount - 1u)];
        ExclusiveSrwLockGuard writeGuard(rShard.lock);
        auto it = rShard.regions.find(regionKey);
        if (it == rShard.regions.end()) {
            if (rShard.regions.size() >= kMaxRegionsPerShard) {
                PruneRegionShardLocked(rShard);
                if (rShard.regions.size() >= kMaxRegionsPerShard) {
                    return;
                }
            }
            try {
                it = rShard.regions.emplace(regionKey, RegionState{}).first;
                rShard.bloom.fetch_or(RegionKeyBloomBit(regionKey), std::memory_order_release);
            } catch (...) {
                return;
            }
        }
        auto& spans = it->second.spans;
        if (isDynamic) {
            const UINT64 newEnd = baseAddr + sizeBytes;
            for (auto& existing : spans) {
                if (existing.chunkCount == 0u) continue;
                const UINT64 exEnd = existing.baseAddr + existing.sizeBytes;
                if (existing.baseAddr < newEnd && baseAddr < exEnd) {
                    existing.chunkCount = 0u;
                }
            }
        }
        const UploadedSpan incoming{
            regionKey, baseAddr, sizeBytes, slabOffset, slabGen, mappingGen, slabIdx, isDynamic, chunkCount, chunkHashes};
        for (auto& existing : spans) {
            if (existing.baseAddr == baseAddr && existing.sizeBytes == sizeBytes) {
                existing = incoming;
                return;
            }
        }
        size_t writePos = 0u;
        for (size_t i = 0u; i < spans.size(); ++i) {
            if (spans[i].chunkCount != 0u &&
                IsSlabGenLive(spans[i].isDynamic, spans[i].slabIdx, spans[i].slabGen)) {
                if (writePos != i) spans[writePos] = spans[i];
                ++writePos;
            }
        }
        spans.resize(writePos);
        if (spans.size() >= kMaxSpansPerRegion) {
            size_t victim = 0u;
            for (size_t i = 1u; i < spans.size(); ++i) {
                if (spans[i].sizeBytes < spans[victim].sizeBytes) {
                    victim = i;
                }
            }
            spans[victim] = incoming;
            return;
        }
        try {
            spans.push_back(incoming);
        } catch (...) {
        }
    }

    void RecordAndMergeDirtyInterval(UINT64 regionKey, UINT64 reqStart, UINT64 reqEnd,
                                     UINT64& outMergedStart, UINT64& outMergedEnd) noexcept
    {
        outMergedStart = reqStart;
        outMergedEnd = reqEnd;
        RegionCoalesceShard& rShard = regionShards_[regionKey & (kRegionShardCount - 1u)];
        ExclusiveSrwLockGuard writeGuard(rShard.lock);
        auto it = rShard.regions.find(regionKey);
        if (it == rShard.regions.end()) {
            if (rShard.regions.size() >= kMaxRegionsPerShard) {
                PruneRegionShardLocked(rShard);
                if (rShard.regions.size() >= kMaxRegionsPerShard) {
                    return;
                }
            }
            try {
                it = rShard.regions.emplace(regionKey, RegionState{}).first;
                rShard.bloom.fetch_or(RegionKeyBloomBit(regionKey), std::memory_order_release);
            } catch (...) {
                return;
            }
        }
        RegionState& reg = it->second;
        UINT64 mStart = reqStart;
        UINT64 mEnd = reqEnd;
        uint32_t writePos = 0u;
        for (uint32_t i = 0u; i < reg.dirtyCount && i < kMaxRegionDirtyIntervals; ++i) {
            const DirtyInterval cur = reg.dirty[i];
            if (cur.start <= mEnd + kDirtyMergeGapBytes &&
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
                reg.dirty[writePos] = cur;
            }
            ++writePos;
        }
        if (writePos >= kMaxRegionDirtyIntervals) {
            for (uint32_t i = 1u; i < kMaxRegionDirtyIntervals; ++i) {
                reg.dirty[i - 1u] = reg.dirty[i];
            }
            writePos = static_cast<uint32_t>(kMaxRegionDirtyIntervals - 1u);
        }
        reg.dirty[writePos++] = DirtyInterval{mStart, mEnd};
        reg.dirtyCount = writePos;
        outMergedStart = mStart;
        outMergedEnd = mEnd;
    }
    static void CopyUmaToSlab(UINT64 cpuAddr, std::byte* dstBytes, UINT64 copyBytes) noexcept
    {
        CopyUmaBytesWithPageFallback(cpuAddr, dstBytes, copyBytes, copyBytes);
    }

    static HRESULT CreateMappedSlab(ID3D12Device* device,
                                    bool forStaticTier,
                                    UINT64 liveStaticL0Bytes,
                                    Microsoft::WRL::ComPtr<ID3D12Resource>& outRes,
                                    std::byte*& outMapped,
                                    bool& outUsedGpuUpload,
                                    bool* outRejectedByNonLocal = nullptr,
                                    bool isRotationReplacement = false,
                                    bool preferBarReplacement = false,
                                    UINT64 retiringBarGraceBytes = 0ull) noexcept
    {
        outRes.Reset();
        outMapped = nullptr;
        outUsedGpuUpload = false;
        if (outRejectedByNonLocal) {
            *outRejectedByNonLocal = false;
        }
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, kSlabBytes, 1, 1, 1,
                                       DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                       D3D12_RESOURCE_FLAG_NONE};
        const auto tryCreate = [&](D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES initialState,
                                   Microsoft::WRL::ComPtr<ID3D12Resource>& res,
                                   std::byte*& mappedOut) noexcept -> HRESULT {
            res.Reset();
            mappedOut = nullptr;
            const D3D12_HEAP_PROPERTIES heap{type, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                             D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
            HRESULT hr = device->CreateCommittedResource(
                &heap, D3D12_HEAP_FLAG_NONE, &desc, initialState, nullptr,
                IID_PPV_ARGS(res.GetAddressOf()));
            if (FAILED(hr) || !res) {
                res.Reset();
                return FAILED(hr) ? hr : E_FAIL;
            }
            const D3D12_RANGE noRead{0, 0};
            void* mapped = nullptr;
            const HRESULT mapHr = res->Map(0, &noRead, &mapped);
            if (FAILED(mapHr) || !mapped) {
                res.Reset();
                return FAILED(mapHr) ? mapHr : E_FAIL;
            }
            mappedOut = static_cast<std::byte*>(mapped);
            return S_OK;
        };

        Microsoft::WRL::ComPtr<ID3D12Resource> created;
        std::byte* mapped = nullptr;
        bool usedGpuUpload = false;
        const auto budget = pc_compat::ScarlettVramBudget::GetPrimaryInstance();
        if (forStaticTier && budget) {
            const auto headroom = pc_compat::QueryDynamicGpuUploadHeadroom(device, budget.get(), kSlabBytes);
            const bool netZeroBarRotate = (isRotationReplacement && preferBarReplacement);
            bool allowBarCreate = false;
            if (headroom.hardwareSupported) {
                if (netZeroBarRotate) {
                    // Net-zero BAR rotation replaces an already-retiring BAR static slab.
                    // Gate on actual DXGI Local budget (< 85% + 32 MiB raw headroom) rather
                    // than the 82% soft pressure flag / 256 MiB upload safety reserve so
                    // steady 78-84% VRAM does not deadlock rotation into dynamic ring spills.
                    const auto bStats = budget->SnapshotStats();
                    const UINT64 rawDxgiRem =
                        (bStats.dxgiLocalBudgetBytes > bStats.dxgiLocalUsageBytes)
                            ? (bStats.dxgiLocalBudgetBytes - bStats.dxgiLocalUsageBytes)
                            : 0ull;
                    const bool rawHeadroomOk = (bStats.dxgiLocalBudgetBytes == 0ull)
                        ? (headroom.availableLocalUploadHeadroomBytes >=
                           kSlabBytes + kStaticGeoGpuUploadRotateMinLocalReserveBytes)
                        : (rawDxgiRem >= kSlabBytes + kStaticGeoGpuUploadRotateMinLocalReserveBytes);
                    const uint32_t maxRotatePct = (g_coldStaticEvictionDepth != 0u)
                        ? kStaticGeoGpuUploadCompactRotateMaxLocalPercent
                        : kStaticGeoGpuUploadRotateMaxLocalPercent;
                    allowBarCreate =
                        (headroom.localPressurePercent < maxRotatePct) &&
                        rawHeadroomOk;
                } else {
                    allowBarCreate =
                        !headroom.localVramUnderPressure &&
                        headroom.localPressurePercent < kStaticGeoGpuUploadMaxLocalPercent &&
                        headroom.availableLocalUploadHeadroomBytes >=
                            kSlabBytes + kStaticGeoGpuUploadMinLocalReserveBytes;
                }
            }
            if (allowBarCreate) {
                const UINT64 liveStaticGeoBar = budget->LiveStaticGeoGpuUploadBytes();
                const UINT64 cappedGrace = (std::min)(
                    retiringBarGraceBytes,
                    static_cast<UINT64>(kMaxDetachedStaticSlabsBurst + 1u) * kSlabBytes);
                const UINT64 effectiveBarLive =
                    (liveStaticGeoBar > cappedGrace) ? (liveStaticGeoBar - cappedGrace) : 0ull;
                const bool allowBarRelief =
                    netZeroBarRotate ||
                    ((headroom.nonLocalUnderPressure || liveStaticL0Bytes >= kMaxStaticL0Bytes) &&
                     headroom.localPressurePercent < kStaticGeoGpuUploadReliefMaxLocalPercent &&
                     headroom.availableLocalUploadHeadroomBytes >= 384ull * 1024ull * 1024ull);
                const UINT64 barCap = allowBarRelief
                    ? kMaxStaticGeoGpuUploadReliefBytes
                    : kMaxStaticGeoGpuUploadBytes;
                if (effectiveBarLive + kSlabBytes <= barCap &&
                    SUCCEEDED(tryCreate(D3D12_HEAP_TYPE_GPU_UPLOAD, D3D12_RESOURCE_STATE_COMMON,
                                        created, mapped))) {
                    usedGpuUpload = true;
                }
            }
        }
        if (!usedGpuUpload) {
            if (forStaticTier) {
                if (liveStaticL0Bytes + kSlabBytes > kMaxStaticL0Bytes) {
                    if (outRejectedByNonLocal) {
                        *outRejectedByNonLocal = true;
                    }
                    return E_OUTOFMEMORY;
                }
                if (budget) {
                    if (isRotationReplacement) {
                        // Replacing a retiring L0 static slab is net-zero L0 once detached
                        // drains; require only 1 slab of immediate Non-Local headroom.
                        if (budget->IsNonLocalUnderPressure(kSlabBytes)) {
                            if (outRejectedByNonLocal) {
                                *outRejectedByNonLocal = true;
                            }
                            return E_OUTOFMEMORY;
                        }
                    } else {
                        const UINT64 liveStg = budget->StagingBytes();
                        const UINT64 stgWarmReserve = (liveStg < kStaticL0StagingWarmFloorBytes)
                            ? (kStaticL0StagingWarmFloorBytes - liveStg)
                            : 0ull;
                        const UINT64 headroomBytes = (std::max)(kStaticL0NonLocalHeadroomBytes, stgWarmReserve);
                        if (budget->IsNonLocalUnderPressure(kSlabBytes + headroomBytes)) {
                            if (outRejectedByNonLocal) {
                                *outRejectedByNonLocal = true;
                            }
                            return E_OUTOFMEMORY;
                        }
                    }
                }
            }
            const HRESULT hr = tryCreate(
                D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, created, mapped);
            if (FAILED(hr) || !created || !mapped) {
                return FAILED(hr) ? hr : E_FAIL;
            }
        }
        const auto budgetKind = usedGpuUpload
            ? pc_compat::pool_core::PoolBudgetKind::StaticGeoGpuUpload
            : (forStaticTier ? pc_compat::pool_core::PoolBudgetKind::UmaL0
                             : pc_compat::pool_core::PoolBudgetKind::Staging);
        const auto stgSub = usedGpuUpload
            ? pc_compat::ScarlettVramBudget::StagingSub::Other
            : (forStaticTier ? pc_compat::ScarlettVramBudget::StagingSub::StaticSlabL0
                             : pc_compat::ScarlettVramBudget::StagingSub::SlabPool);
        pc_compat::pool_core::AttachVramBudgetTag(created.Get(), kSlabBytes, budgetKind, stgSub);
        outRes = std::move(created);
        outMapped = mapped;
        outUsedGpuUpload = usedGpuUpload;
        return S_OK;
    }

    void ClearAllLocked(std::vector<DroppedSlab>& dropped) noexcept
    {
        for (auto& shard : indexShards_) {
            ExclusiveSrwLockGuard writeGuard(shard.lock);
            shard.entries.clear();
        }
        for (auto& rShard : regionShards_) {
            ExclusiveSrwLockGuard writeGuard(rShard.lock);
            rShard.regions.clear();
            rShard.bloom.store(0ull, std::memory_order_release);
        }
        for (auto& lShard : largeSpanShards_) {
            ExclusiveSrwLockGuard writeGuard(lShard.lock);
            const size_t prevSize = lShard.spans.size();
            lShard.spans.clear();
            lShard.bounds.clear();
            lShard.spanCount.store(0u, std::memory_order_release);
            if (prevSize > 0u) {
                totalLargeSpans_.fetch_sub(static_cast<uint32_t>(prevSize), std::memory_order_release);
            }
        }
        largeBucketMask_.store(0ull, std::memory_order_release);
        for (auto& pShard : promotedPageShards_) {
            ExclusiveSrwLockGuard writeGuard(pShard.lock);
            pShard.pages.clear();
            pShard.bloom.store(0ull, std::memory_order_release);
        }
        for (auto& s : staticSlabs_) DetachSlabLocked(s, dropped);
        for (auto& s : dynamicSlabs_) DetachSlabLocked(s, dropped);
        for (auto& r : recycledSlabs_) PushDroppedOrRelease(std::move(r.resource), r.mapped, dropped, r.isGpuUpload);
        recycledSlabs_.clear();
        for (auto& r : recycledStaticBarSlabs_) PushDroppedOrRelease(std::move(r.resource), r.mapped, dropped, true);
        recycledStaticBarSlabs_.clear();
        for (auto& r : recycledStaticL0Slabs_) PushDroppedOrRelease(std::move(r.resource), r.mapped, dropped, false);
        recycledStaticL0Slabs_.clear();
        for (auto& d : detachedSlabs_) PushDroppedOrRelease(std::move(d.resource), d.mapped, dropped, d.isGpuUpload);
        detachedSlabs_.clear();
        detachedCount_.store(0u, std::memory_order_release);
        liveStaticCount_.store(0u, std::memory_order_relaxed);
        staticTierFull_.store(false, std::memory_order_release);
        smallMetaTierFull_.store(false, std::memory_order_release);
        peakStaticSlabs_.store(0ull, std::memory_order_relaxed);
        totalDynDetached_.store(0ull, std::memory_order_relaxed);
        staticRotated_.store(0ull, std::memory_order_relaxed);
        staticRotatedLiveDirect_.store(0ull, std::memory_order_relaxed);
        staticCapSpills_.store(0ull, std::memory_order_relaxed);
        staticNonLocalRejects_.store(0ull, std::memory_order_relaxed);
        exactHits_.store(0ull, std::memory_order_relaxed);
        coverHits_.store(0ull, std::memory_order_relaxed);
        largeCoverHits_.store(0ull, std::memory_order_relaxed);
        missStatic_.store(0ull, std::memory_order_relaxed);
        missDynamic_.store(0ull, std::memory_order_relaxed);
        promotedPages_.store(0ull, std::memory_order_relaxed);
        staticReclaimed_.store(0ull, std::memory_order_relaxed);
        staticCopiedBytes_.store(0ull, std::memory_order_relaxed);
        dynamicCopiedBytes_.store(0ull, std::memory_order_relaxed);
        lastSeenXmemGen_.store(0ull, std::memory_order_relaxed);
        lastIdleStaticSweepMs_.store(0ull, std::memory_order_relaxed);
        presentFrameEpoch_.store(0ull, std::memory_order_relaxed);
        localInvalidateEpoch_.fetch_add(1ull, std::memory_order_release);
        lastOnDemandZeroPurgeMs_ = 0ull;
        nextStaticAllocSeq_ = 0ull;
        nextBootGeneralSeq_ = 0ull;
        activeStaticSlab_ = 0u;
        activeSmallStaticSlab_ = kMaxStaticSlabs;
        staticReclaimCursor_ = 0u;
        staticSpillProbeCounter_.store(0u, std::memory_order_relaxed);
        metadataPruneCursor_.store(0u, std::memory_order_relaxed);
        activeDynamicSlab_ = 0u;
    }

    void EnsureOwner(const void* ownerResolver,
                     ID3D12Device* device,
                     UINT64 ownerEpoch,
                     QueryEvictFn queryEvictFn,
                     QueryLiveCountsFn queryLiveCountsFn) noexcept
    {
        std::vector<DroppedSlab> dropped;
        {
            ExclusiveSrwLockGuard lock(allocLock_);
            if (ownerResolver_.load(std::memory_order_relaxed) == ownerResolver &&
                ownerDevice_.load(std::memory_order_relaxed) == device &&
                ownerEpoch_.load(std::memory_order_relaxed) == ownerEpoch) {
                if (queryEvictFn) queryEvictFn_.store(queryEvictFn, std::memory_order_release);
                if (queryLiveCountsFn) queryLiveCountsFn_.store(queryLiveCountsFn, std::memory_order_release);
                return;
            }
            ClearAllLocked(dropped);
            ownerResolver_.store(ownerResolver, std::memory_order_relaxed);
            ownerDevice_.store(device, std::memory_order_relaxed);
            queryEvictFn_.store(queryEvictFn, std::memory_order_relaxed);
            queryLiveCountsFn_.store(queryLiveCountsFn, std::memory_order_relaxed);
            ownerEpoch_.store(ownerEpoch, std::memory_order_release);
        }
        ReleaseDroppedSlabs(dropped);
    }

    static uint32_t CountUnmappedSampleVas(Slab& cs, uint64_t curXmemGen, uint32_t& outSampled) noexcept
    {
        outSampled = 0u;
        UINT64 vas[kSlabSampleVaSlots]{};
        for (size_t k = 0u; k < kSlabSampleVaSlots; ++k) {
            const UINT64 va = cs.sampleVas[k].load(std::memory_order_relaxed);
            if (va != 0ull) {
                vas[outSampled++] = va;
            }
        }
        if (outSampled == 0u) {
            return 0u;
        }
        if (curXmemGen != 0ull &&
            cs.cachedUnmappedXmemGen == curXmemGen &&
            cs.cachedUnmappedSampled == outSampled) {
            return cs.cachedUnmappedCount;
        }
        uint32_t unmapped = 0u;
        for (uint32_t k = 0u; k < outSampled; ++k) {
            uma_page_cache_detail::PageQueryResult pq{};
            if (uma_page_cache_detail::QueryUmaPageCached(vas[k], /*allow4kLookup=*/true, pq) &&
                pq.state == MEM_RESERVE) {
                ++unmapped;
            }
        }
        if (curXmemGen != 0ull) {
            cs.cachedUnmappedXmemGen = curXmemGen;
            cs.cachedUnmappedSampled = outSampled;
            cs.cachedUnmappedCount = unmapped;
        }
        return unmapped;
    }

    // Queries live NativeView descriptor counts for all static slabs outside allocLock_
    // so allocLock_ never nests above descriptor bridge locks or ComPtr destructors.
    bool QueryStaticSlabLiveCountsLocked(
        UniqueExclusiveSrwLock& lock,
        const void* expectedOwner,
        ID3D12Device* expectedDevice,
        std::array<StaticSlabLiveCounts, kMaxStaticSlabs>& outCounts,
        ScarlettSrvBackingResolver::LiveNativeViewCountsFn& outLiveFn,
        void*& outLiveCtx) noexcept
    {
        outCounts = {};
        outLiveFn = nullptr;
        outLiveCtx = nullptr;
        if (pc_compat::pool_core::IsProcessShuttingDown()) {
            return false;
        }
        const QueryLiveCountsFn qlFn = queryLiveCountsFn_.load(std::memory_order_acquire);
        const void* curOwner = ownerResolver_.load(std::memory_order_relaxed);
        if (!qlFn || !curOwner) {
            return false;
        }
        std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, kMaxStaticSlabs> snapRes{};
        std::array<uint64_t, kMaxStaticSlabs> snapGen{};
        bool anySlab = false;
        for (size_t i = 0u; i < kMaxStaticSlabs; ++i) {
            if (staticSlabs_[i].resource) {
                snapRes[i] = staticSlabs_[i].resource;
                snapGen[i] = staticSlabs_[i].generation.load(std::memory_order_acquire);
                anySlab = true;
            }
        }
        if (!anySlab) {
            return false;
        }
        lock.Unlock();
        qlFn(curOwner, outLiveFn, outLiveCtx);
        bool anyValid = false;
        if (outLiveFn != nullptr) {
            for (size_t i = 0u; i < kMaxStaticSlabs; ++i) {
                if (!snapRes[i]) {
                    continue;
                }
                uint32_t d = 0u;
                uint32_t t = 0u;
                if (outLiveFn(outLiveCtx, snapRes[i].Get(), d, t)) {
                    outCounts[i] = StaticSlabLiveCounts{true, d, t, snapGen[i]};
                    anyValid = true;
                }
            }
        }
        for (auto& r : snapRes) {
            r.Reset();
        }
        lock.Lock();
        if ((expectedOwner && ownerResolver_.load(std::memory_order_relaxed) != expectedOwner) ||
            (expectedDevice && ownerDevice_.load(std::memory_order_relaxed) != expectedDevice)) {
            outCounts = {};
            outLiveFn = nullptr;
            outLiveCtx = nullptr;
            return false;
        }
        return anyValid;
    }

    // Priority 0 dead-slab scrubber: for aged static slabs with 0 live NativeViews,
    // bump slab generation (blocking new index/cover hits without overwriting bytes),
    // re-verify liveTotal == 0 outside allocLock_, and run evictionFn to purge stale
    // CpuMirrorRecordStore ComPtrs (nulling 0 live GPU descriptors) so COM refcount
    // drops back to 1 for zero-allocation in-place reclamation.
    size_t PurgeZeroLiveStaticSlabsLocked(
        UniqueExclusiveSrwLock& lock,
        const void* expectedOwner,
        ID3D12Device* expectedDevice,
        std::array<StaticSlabLiveCounts, kMaxStaticSlabs>& liveCounts,
        ScarlettSrvBackingResolver::LiveNativeViewCountsFn liveFn,
        void* liveCtx,
        ULONGLONG nowTickMs,
        size_t maxToPurge,
        bool skipActiveSlab) noexcept
    {
        if (!liveFn || maxToPurge == 0u || pc_compat::pool_core::IsProcessShuttingDown()) {
            return 0u;
        }
        const QueryEvictFn qfn = queryEvictFn_.load(std::memory_order_acquire);
        const void* curOwner = ownerResolver_.load(std::memory_order_relaxed);
        if (!qfn || !curOwner) {
            return 0u;
        }
        struct Candidate {
            size_t idx = 0u;
            Microsoft::WRL::ComPtr<ID3D12Resource> res;
            uint64_t newGen = 0ull;
        };
        std::vector<Candidate> candidates;
        try {
            candidates.reserve(maxToPurge);
        } catch (...) {
            return 0u;
        }
        for (size_t i = 0u; i < kMaxStaticSlabs && candidates.size() < maxToPurge; ++i) {
            if (skipActiveSlab && (i == activeStaticSlab_ || i == activeSmallStaticSlab_)) {
                continue;
            }
            Slab& s = staticSlabs_[i];
            if (!s.resource || s.pinnedBoot || s.mirrorPurged ||
                s.activeWriters.load(std::memory_order_acquire) != 0u ||
                s.cursor.load(std::memory_order_relaxed) == 0ull) {
                continue;
            }
            if (!liveCounts[i].valid || liveCounts[i].total != 0u ||
                s.generation.load(std::memory_order_acquire) != liveCounts[i].generation) {
                continue;
            }
            const ULONGLONG touchMs = s.lastTouchMs.load(std::memory_order_relaxed);
            if (touchMs == 0ull || nowTickMs < touchMs || (nowTickMs - touchMs) < kMinZeroLivePurgeAgeMs) {
                continue;
            }
            if (pc_compat::pool_core::IsComExclusivelyOwned(s.resource.Get())) {
                continue;
            }
            const uint64_t nextGen = s.generation.fetch_add(1ull, std::memory_order_release) + 1ull;
            liveCounts[i].generation = nextGen;
            try {
                candidates.push_back(Candidate{i, s.resource, nextGen});
            } catch (...) {
                break;
            }
        }
        if (candidates.empty()) {
            return 0u;
        }
        lock.Unlock();
        ScarlettSrvBackingResolver::TextureEvictionFn evictionFn = nullptr;
        void* evictionCtx = nullptr;
        qfn(curOwner, evictionFn, evictionCtx);
        std::array<bool, kMaxStaticSlabs> purgedMask{};
        std::array<uint64_t, kMaxStaticSlabs> purgedGen{};
        size_t purgedCount = 0u;
        if (evictionFn != nullptr) {
            ScarlettDescriptorBridge::ScopedEvictionEpochBatch epochBatch;
            for (const auto& c : candidates) {
                uint32_t d = 0u;
                uint32_t t = 0u;
                if (c.res && liveFn(liveCtx, c.res.Get(), d, t) && t == 0u) {
                    evictionFn(evictionCtx, c.res.Get());
                    purgedMask[c.idx] = true;
                    purgedGen[c.idx] = c.newGen;
                    ++purgedCount;
                }
            }
        }
        candidates.clear();
        lock.Lock();
        if ((expectedOwner && ownerResolver_.load(std::memory_order_relaxed) != expectedOwner) ||
            (expectedDevice && ownerDevice_.load(std::memory_order_relaxed) != expectedDevice)) {
            return 0u;
        }
        for (size_t i = 0u; i < kMaxStaticSlabs; ++i) {
            if (purgedMask[i] && staticSlabs_[i].resource &&
                staticSlabs_[i].generation.load(std::memory_order_acquire) == purgedGen[i]) {
                staticSlabs_[i].mirrorPurged = true;
            }
        }
        return purgedCount;
    }

public:
    void InvalidateRanges(const std::pair<UINT64, UINT64>* ranges, size_t count) noexcept
    {
        if (!ranges || count == 0u || pc_compat::pool_core::IsProcessShuttingDown()) {
            return;
        }
        localInvalidateEpoch_.fetch_add(1ull, std::memory_order_release);
        const auto noteInvalidatedSpan = [&](bool isDynamic, uint32_t slabIdx, uint64_t slabGen, UINT64 sizeBytes) noexcept {
            if (!isDynamic && sizeBytes != 0ull && IsSlabGenLive(false, slabIdx, slabGen)) {
                staticSlabs_[slabIdx].invalidatedBytes.fetch_add(sizeBytes, std::memory_order_relaxed);
            }
        };
        const auto invalidateOne = [&](UINT64 startAddr, UINT64 endAddr) noexcept {
            if (startAddr >= endAddr) {
                return;
            }
            const UINT64 firstPage = startAddr >> 16u;
            const UINT64 lastPage = (endAddr - 1ull) >> 16u;
            const UINT64 pageCount = (lastPage - firstPage) + 1ull;
            if (pageCount <= 64ull) {
                for (UINT64 p = firstPage; p <= lastPage; ++p) {
                    const uint64_t pBit = RegionKeyBloomBit(p);
                    {
                        auto& pShard = promotedPageShards_[p & (kPromotedPageShardCount - 1u)];
                        if ((pShard.bloom.load(std::memory_order_acquire) & pBit) != 0ull) {
                            ExclusiveSrwLockGuard guard(pShard.lock);
                            if (pShard.pages.erase(p) != 0u) {
                                RecomputePromotedBloomLocked(pShard);
                            }
                        }
                    }
                    {
                        auto& rShard = regionShards_[p & (kRegionShardCount - 1u)];
                        if ((rShard.bloom.load(std::memory_order_acquire) & pBit) != 0ull) {
                            ExclusiveSrwLockGuard guard(rShard.lock);
                            const auto it = rShard.regions.find(p);
                            if (it != rShard.regions.end()) {
                                for (const auto& sp : it->second.spans) {
                                    if (sp.chunkCount != 0u) {
                                        noteInvalidatedSpan(sp.isDynamic, sp.slabIdx, sp.slabGen, sp.sizeBytes);
                                    }
                                }
                                rShard.regions.erase(it);
                                RecomputeRegionBloomLocked(rShard);
                            }
                        }
                    }
                }
            } else {
                for (auto& pShard : promotedPageShards_) {
                    if (pShard.bloom.load(std::memory_order_acquire) == 0ull) continue;
                    ExclusiveSrwLockGuard guard(pShard.lock);
                    bool erasedAny = false;
                    for (auto it = pShard.pages.begin(); it != pShard.pages.end();) {
                        if (it->first >= firstPage && it->first <= lastPage) {
                            it = pShard.pages.erase(it);
                            erasedAny = true;
                        } else {
                            ++it;
                        }
                    }
                    if (erasedAny) {
                        RecomputePromotedBloomLocked(pShard);
                    }
                }
                for (auto& rShard : regionShards_) {
                    if (rShard.bloom.load(std::memory_order_acquire) == 0ull) continue;
                    ExclusiveSrwLockGuard guard(rShard.lock);
                    bool erasedAny = false;
                    for (auto it = rShard.regions.begin(); it != rShard.regions.end();) {
                        if (it->first >= firstPage && it->first <= lastPage) {
                            for (const auto& sp : it->second.spans) {
                                if (sp.chunkCount != 0u) {
                                    noteInvalidatedSpan(sp.isDynamic, sp.slabIdx, sp.slabGen, sp.sizeBytes);
                                }
                            }
                            it = rShard.regions.erase(it);
                            erasedAny = true;
                        } else {
                            ++it;
                        }
                    }
                    if (erasedAny) {
                        RecomputeRegionBloomLocked(rShard);
                    }
                }
            }
            if (totalLargeSpans_.load(std::memory_order_acquire) == 0u) {
                return;
            }
            const auto invalidateLargeShard = [&](size_t shardIdx) noexcept {
                LargeSpanShard& lShard = largeSpanShards_[shardIdx];
                if (lShard.spanCount.load(std::memory_order_acquire) == 0u) return;
                ExclusiveSrwLockGuard guard(lShard.lock);
                const size_t prevSize = lShard.spans.size();
                size_t wp = 0u;
                for (size_t i = 0u; i < prevSize; ++i) {
                    const auto& b = lShard.bounds[i];
                    const bool overlaps =
                        b.baseAddr < endAddr && startAddr < (b.baseAddr + b.sizeBytes);
                    if (!overlaps) {
                        if (wp != i) {
                            lShard.spans[wp] = lShard.spans[i];
                            lShard.bounds[wp] = b;
                        }
                        ++wp;
                    } else if (b.chunkCount != 0u) {
                        noteInvalidatedSpan(b.isDynamic, b.slabIdx, b.slabGen, b.sizeBytes);
                    }
                }
                if (wp < prevSize) {
                    lShard.spans.resize(wp);
                    lShard.bounds.resize(wp);
                    lShard.spanCount.store(static_cast<uint32_t>(wp), std::memory_order_release);
                    if (wp == 0u) {
                        largeBucketMask_.fetch_and(~(1ull << shardIdx), std::memory_order_release);
                    }
                    totalLargeSpans_.fetch_sub(static_cast<uint32_t>(prevSize - wp), std::memory_order_release);
                }
            };
            const UINT64 firstBucket = (startAddr >> 20u) > 4ull ? ((startAddr >> 20u) - 4ull) : 0ull;
            const UINT64 lastBucket = (endAddr - 1ull) >> 20u;
            const bool scanAllLarge = (lastBucket - firstBucket) >= kLargeSpanShardCount;
            if (scanAllLarge) {
                for (size_t si = 0u; si < kLargeSpanShardCount; ++si) {
                    invalidateLargeShard(si);
                }
            } else {
                for (UINT64 b = firstBucket; b <= lastBucket; ++b) {
                    invalidateLargeShard(static_cast<size_t>(b & (kLargeSpanShardCount - 1u)));
                }
            }
        };
        for (size_t i = 0u; i < count; ++i) {
            const UINT64 s = ranges[i].first;
            const UINT64 e = ranges[i].second;
            if (s >= e) continue;
            invalidateOne(s, e);
            const UINT64 alias = TranslateScarlettUmaAliasCached(s);
            if (alias != 0ull && alias != s && (e - s) <= (UINT64_MAX - alias)) {
                invalidateOne(alias, alias + (e - s));
            }
        }
    }

    UmaBufferSlabPoolStats SnapshotStats() noexcept
    {
        UmaBufferSlabPoolStats stats{};
        stats.maxStaticSlabs = static_cast<uint64_t>(kMaxStaticSlabs);
        stats.peakStaticSlabs = peakStaticSlabs_.load(std::memory_order_relaxed);
        stats.totalDynDetached = totalDynDetached_.load(std::memory_order_relaxed);
        stats.staticRotated = staticRotated_.load(std::memory_order_relaxed);
        stats.staticRotatedLiveDirect = staticRotatedLiveDirect_.load(std::memory_order_relaxed);
        stats.staticCapSpills = staticCapSpills_.load(std::memory_order_relaxed);
        stats.staticNonLocalRejects = staticNonLocalRejects_.load(std::memory_order_relaxed);
        stats.exactHits = exactHits_.load(std::memory_order_relaxed);
        stats.coverHits = coverHits_.load(std::memory_order_relaxed);
        stats.largeCoverHits = largeCoverHits_.load(std::memory_order_relaxed);
        stats.missStatic = missStatic_.load(std::memory_order_relaxed);
        stats.missDynamic = missDynamic_.load(std::memory_order_relaxed);
        stats.promotedPages = promotedPages_.load(std::memory_order_relaxed);
        stats.staticReclaimed = staticReclaimed_.load(std::memory_order_relaxed);
        stats.staticCopiedBytes = staticCopiedBytes_.load(std::memory_order_relaxed);
        stats.dynamicCopiedBytes = dynamicCopiedBytes_.load(std::memory_order_relaxed);
        SharedSrwLockGuard lock(allocLock_);
        for (const auto& s : staticSlabs_) {
            if (s.resource) {
                ++stats.liveStaticSlabs;
                if (s.isGpuUpload) {
                    stats.liveStaticBarBytes += kSlabBytes;
                } else {
                    stats.liveStaticL0Bytes += kSlabBytes;
                }
            }
        }
        for (const auto& s : dynamicSlabs_) {
            if (s.resource) {
                ++stats.liveDynamicSlabs;
            }
        }
        for (const auto& d : detachedSlabs_) {
            if (!d.resource) continue;
            if (d.fromStaticTier) {
                ++stats.detachedStaticSlabs;
            } else {
                ++stats.detachedSlabs;
            }
        }
        return stats;
    }

    UINT64 TrimIdleDynamicSlabs(
        const void* ownerResolver,
        bool fullReset = false,
        bool aggressive = false,
        bool urgentDetached = false) noexcept
    {
        if (!ownerResolver || ownerResolver_.load(std::memory_order_acquire) != ownerResolver) return 0ull;
        std::vector<DroppedSlab> dropped;
        QueryEvictFn qfn = nullptr;
        {
            ExclusiveSrwLockGuard lock(allocLock_);
            if (ownerResolver_.load(std::memory_order_relaxed) != ownerResolver) return 0ull;
            qfn = queryEvictFn_.load(std::memory_order_acquire);
            if (fullReset) {
                ClearAllLocked(dropped);
                ownerResolver_.store(nullptr, std::memory_order_relaxed);
                ownerDevice_.store(nullptr, std::memory_order_relaxed);
                queryEvictFn_.store(nullptr, std::memory_order_relaxed);
                queryLiveCountsFn_.store(nullptr, std::memory_order_relaxed);
                ownerEpoch_.store(0ull, std::memory_order_release);
            } else {
                // Keep a small warm reserve of recycled slabs (<= 1 = 8 MiB on soft/urgent trim,
                // 0 only on hard ceiling trim) so dynamic rollovers avoid WDDM churn while pressure
                // trims release staging cleanly.
                const size_t keepRecycled = aggressive ? 0u : kMaxRecycledDynamicSlabs;
                while (recycledSlabs_.size() > keepRecycled) {
                    PushDroppedOrRelease(
                        std::move(recycledSlabs_.back().resource), recycledSlabs_.back().mapped, dropped, false);
                    recycledSlabs_.pop_back();
                }
                const size_t keepRecycledStaticL0 = (aggressive || urgentDetached) ? 0u : 2u;
                while (recycledStaticL0Slabs_.size() > keepRecycledStaticL0) {
                    PushDroppedOrRelease(
                        std::move(recycledStaticL0Slabs_.back().resource),
                        recycledStaticL0Slabs_.back().mapped, dropped, false);
                    recycledStaticL0Slabs_.pop_back();
                }
                if (aggressive) {
                    while (!recycledStaticBarSlabs_.empty()) {
                        PushDroppedOrRelease(
                            std::move(recycledStaticBarSlabs_.back().resource),
                            recycledStaticBarSlabs_.back().mapped, dropped, true);
                        recycledStaticBarSlabs_.pop_back();
                    }
                }
                ReclaimExclusivelyOwnedDetachedLocked(dropped, /*allowRecycle=*/!aggressive);
                for (auto& s : dynamicSlabs_) {
                    if (s.resource &&
                        s.activeWriters.load(std::memory_order_acquire) == 0u &&
                        pc_compat::pool_core::IsComExclusivelyOwned(s.resource.Get())) {
                        if (!aggressive && recycledSlabs_.size() < keepRecycled) {
                            s.generation.fetch_add(1ull, std::memory_order_release);
                            try {
                                recycledSlabs_.push_back(DroppedSlab{std::move(s.resource), s.mapped, false});
                                s.mapped = nullptr;
                                s.isGpuUpload = false;
                                s.cursor.store(0ull, std::memory_order_release);
                                continue;
                            } catch (...) {
                            }
                        }
                        DetachSlabLocked(s, dropped);
                    }
                }
                // Preserve warm static slabs during soft/urgent trims so stable slab pointers avoid
                // descriptor/shadow churn; reclaim idle static slabs only on hard ceiling trims.
                if (aggressive) {
                    for (size_t i = 0u; i < kMaxStaticSlabs; ++i) {
                        if (i == activeStaticSlab_ || i == activeSmallStaticSlab_) continue;
                        auto& s = staticSlabs_[i];
                        if (s.resource &&
                            s.activeWriters.load(std::memory_order_acquire) == 0u &&
                            pc_compat::pool_core::IsComExclusivelyOwned(s.resource.Get())) {
                            const bool wasSmall = s.isSmallMeta;
                            DetachSlabLocked(s, dropped);
                            UpdateLiveStaticCountLocked();
                            staticReclaimed_.fetch_add(1ull, std::memory_order_relaxed);
                            staticTierFull_.store(false, std::memory_order_release);
                            if (wasSmall) {
                                smallMetaTierFull_.store(false, std::memory_order_release);
                            }
                            if (activeStaticSlab_ >= kMaxStaticSlabs) {
                                activeStaticSlab_ = i;
                            }
                        }
                    }
                }
            }
        }
        if (!fullReset && !dropped.empty() && qfn != nullptr && !pc_compat::pool_core::IsProcessShuttingDown()) {
            ScarlettSrvBackingResolver::TextureEvictionFn evictionFn = nullptr;
            void* evictionCtx = nullptr;
            qfn(ownerResolver, evictionFn, evictionCtx);
            if (evictionFn != nullptr) {
                ScarlettDescriptorBridge::ScopedEvictionEpochBatch epochBatch;
                for (const auto& d : dropped) {
                    if (d.resource) evictionFn(evictionCtx, d.resource.Get());
                }
            }
        }
        UINT64 releasedBytes = static_cast<UINT64>(dropped.size()) * kSlabBytes;
        ReleaseDroppedSlabs(dropped);
        if (!fullReset && detachedCount_.load(std::memory_order_acquire) > 0u) {
            const size_t flushBatch = (aggressive || urgentDetached) ? kEmergencyDetachedCap : 0u;
            releasedBytes += FlushDetachedEvictions(
                ownerResolver, flushBatch, !aggressive, 0ull, /*fromPresentBoundary=*/false);
        }
        return releasedBytes;
    }

    // Invoked once per PresentX frame outside ResolvePendingRawToken and descriptor locks.
    // Rate-limits mirror eviction by wall-clock milliseconds so high-FPS UI/load loops
    // do not spam BumpPendingRawInvalidationEpoch(), while still releasing detached slabs
    // and opportunistically reclaiming exclusively-owned idle static slabs on XMem changes.
    UINT64 FlushDetachedEvictions(
        const void* ownerResolver,
        size_t maxEmergencyBatch = 0u,
        bool allowRecycle = true,
        UINT64 curXmemGen = 0ull,
        bool fromPresentBoundary = false) noexcept
    {
        if (pc_compat::pool_core::IsProcessShuttingDown() ||
            !ownerResolver ||
            ownerResolver_.load(std::memory_order_acquire) != ownerResolver) {
            return 0ull;
        }
        if (fromPresentBoundary && maxEmergencyBatch == 0u) {
            presentFrameEpoch_.fetch_add(1ull, std::memory_order_relaxed);
        }
        const ULONGLONG nowTickMs = GetTickCount64();
        const bool hasDetached = detachedCount_.load(std::memory_order_acquire) > 0u;
        const bool xmemChanged =
            (curXmemGen != 0ull && curXmemGen != lastSeenXmemGen_.load(std::memory_order_relaxed));
        const ULONGLONG lastSweepMs = lastIdleStaticSweepMs_.load(std::memory_order_relaxed);
        const bool sweepIdleStatic =
            fromPresentBoundary &&
            (maxEmergencyBatch == 0u) &&
            (xmemChanged ||
             (nowTickMs >= lastSweepMs && (nowTickMs - lastSweepMs) >= 500ull &&
              (staticTierFull_.load(std::memory_order_relaxed) ||
               liveStaticCount_.load(std::memory_order_relaxed) >= kProactiveSweepMinStaticSlabs)));
        if (!hasDetached && !sweepIdleStatic) {
            return 0ull;
        }
        bool nonLocalPressured = false;
        if (sweepIdleStatic) {
            if (const auto budget = pc_compat::ScarlettVramBudget::GetPrimaryInstance()) {
                nonLocalPressured = budget->IsNonLocalUnderPressure(0ull);
            }
        }
        QueryEvictFn qfn = nullptr;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> toEvictDynamic;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> toEvictStatic;
        std::vector<ID3D12Resource*> evictedDynamicRaw;
        std::vector<DroppedSlab> toRelease;
        {
            UniqueExclusiveSrwLock lock(allocLock_);
            if (ownerResolver_.load(std::memory_order_relaxed) != ownerResolver) {
                return 0ull;
            }
            if (sweepIdleStatic) {
                if (curXmemGen != 0ull) {
                    lastSeenXmemGen_.store(curXmemGen, std::memory_order_relaxed);
                }
                lastIdleStaticSweepMs_.store(nowTickMs, std::memory_order_relaxed);
                // Priority 0 proactive scrub: purge stale CpuMirrorRecordStore refs on aged
                // static slabs whose live NativeView count has dropped to 0 (0 live slots nulled),
                // so the exclusive-owner reclaim loop immediately below reuses them in-place.
                std::array<StaticSlabLiveCounts, kMaxStaticSlabs> liveCounts{};
                ScarlettSrvBackingResolver::LiveNativeViewCountsFn liveFn = nullptr;
                void* liveCtx = nullptr;
                if (QueryStaticSlabLiveCountsLocked(
                        lock, ownerResolver, nullptr, liveCounts, liveFn, liveCtx)) {
                    static_cast<void>(PurgeZeroLiveStaticSlabsLocked(
                        lock, ownerResolver, nullptr, liveCounts, liveFn, liveCtx,
                        nowTickMs, kMaxProactiveZeroLivePurgePerSweep, /*skipActiveSlab=*/true));
                }
                if (ownerResolver_.load(std::memory_order_relaxed) != ownerResolver) {
                    return 0ull;
                }
                for (size_t i = 0u; i < kMaxStaticSlabs; ++i) {
                    Slab& s = staticSlabs_[i];
                    if (!s.resource || s.activeWriters.load(std::memory_order_acquire) != 0u) {
                        continue;
                    }
                    if (!pc_compat::pool_core::IsComExclusivelyOwned(s.resource.Get())) {
                        continue;
                    }
                    if (!s.isGpuUpload && nonLocalPressured) {
                        const bool wasSmall = s.isSmallMeta;
                        if (i == activeSmallStaticSlab_) {
                            activeSmallStaticSlab_ = kMaxStaticSlabs;
                        }
                        DetachSlabLocked(s, toRelease);
                        UpdateLiveStaticCountLocked();
                        staticReclaimed_.fetch_add(1ull, std::memory_order_relaxed);
                        staticTierFull_.store(false, std::memory_order_release);
                        if (wasSmall) {
                            smallMetaTierFull_.store(false, std::memory_order_release);
                        }
                        if (activeStaticSlab_ >= kMaxStaticSlabs) {
                            activeStaticSlab_ = i;
                        }
                    } else if (i != activeStaticSlab_ && i != activeSmallStaticSlab_ &&
                               s.cursor.load(std::memory_order_relaxed) > 0ull) {
                        const bool wasSmall = s.isSmallMeta;
                        s.generation.fetch_add(1ull, std::memory_order_release);
                        s.cursor.store(0ull, std::memory_order_release);
                        const uint64_t seq = ++nextStaticAllocSeq_;
                        s.allocSeq = seq;
                        s.isSmallMeta = false;
                        s.pinnedBoot = (++nextBootGeneralSeq_ <= kPinnedBootStaticSlabs);
                        s.mirrorPurged = false;
                        s.lastTouchMs.store(nowTickMs, std::memory_order_relaxed);
                        s.lastTouchPresentEpoch.store(
                            presentFrameEpoch_.load(std::memory_order_relaxed), std::memory_order_relaxed);
                        s.invalidatedBytes.store(0ull, std::memory_order_relaxed);
                        s.allocSlices.store(0u, std::memory_order_relaxed);
                        s.maxSliceBytes.store(0ull, std::memory_order_relaxed);
                        s.ClearSampleVas();
                        staticReclaimed_.fetch_add(1ull, std::memory_order_relaxed);
                        staticTierFull_.store(false, std::memory_order_release);
                        if (wasSmall) {
                            smallMetaTierFull_.store(false, std::memory_order_release);
                        }
                        if (activeStaticSlab_ >= kMaxStaticSlabs) {
                            activeStaticSlab_ = i;
                        }
                    }
                }
            }
            if (!detachedSlabs_.empty()) {
                qfn = queryEvictFn_.load(std::memory_order_acquire);
                ReclaimExclusivelyOwnedDetachedLocked(toRelease, allowRecycle);
                if (qfn != nullptr && !detachedSlabs_.empty()) {
                    const size_t unEvictedCount = CountUnevictedDetachedLocked();
                    size_t surplusEvict =
                        (maxEmergencyBatch > 0u)
                            ? maxEmergencyBatch
                            : ((unEvictedCount > kMaxGraceDetachedSlabs)
                                   ? (unEvictedCount - kMaxGraceDetachedSlabs)
                                   : 0u);
                    const auto queueEvict = [&](DetachedSlab& d) noexcept -> bool {
                        try {
                            if (d.fromStaticTier || d.hasSpilledStatic) {
                                toEvictStatic.push_back(d.resource);
                            } else {
                                toEvictDynamic.push_back(d.resource);
                                evictedDynamicRaw.push_back(d.resource.Get());
                            }
                            return true;
                        } catch (...) {
                            return false;
                        }
                    };
                    for (auto& d : detachedSlabs_) {
                        if (!d.resource) continue;
                        if (d.evictedFromMirror) {
                            if (maxEmergencyBatch == 0u) {
                                const ULONGLONG intervalMs = (d.evictCount <= 1u)
                                    ? kDetachedReevictIntervalMs
                                    : ((d.evictCount < kMaxDetachedReevicts)
                                           ? (kDetachedReevictIntervalMs * 4ull)
                                           : kDetachedSlowReevictIntervalMs);
                                if (nowTickMs >= d.lastEvictTickMs &&
                                    (nowTickMs - d.lastEvictTickMs) >= intervalMs) {
                                    if (!queueEvict(d)) break;
                                }
                            }
                            continue;
                        }
                        const bool ageMatured =
                            (d.presentCycles >= kDetachedPresentGraceCycles) &&
                            (nowTickMs >= d.detachTickMs) &&
                            ((nowTickMs - d.detachTickMs) >= kDetachedInitialGraceMs);
                        const bool matured = (maxEmergencyBatch == 0u) && ageMatured;
                        // Never bypass GPU flight grace on live static or spilled-static geometry slabs mid-frame.
                        const bool protectStaticGeom = d.fromStaticTier || d.hasSpilledStatic;
                        const bool forceSurplus = (surplusEvict > 0u) && (!protectStaticGeom || ageMatured);
                        if (matured || forceSurplus) {
                            if (!queueEvict(d)) break;
                            if (forceSurplus) --surplusEvict;
                        } else if (fromPresentBoundary && maxEmergencyBatch == 0u) {
                            ++d.presentCycles;
                        }
                    }
                }
            }
        }
        UINT64 releasedBytes = 0ull;
        bool ranDynamicEvict = false;
        if ((!toEvictDynamic.empty() || !toEvictStatic.empty()) && qfn != nullptr) {
            ScarlettSrvBackingResolver::TextureEvictionFn evictionFn = nullptr;
            void* evictionCtx = nullptr;
            qfn(ownerResolver, evictionFn, evictionCtx);
            if (evictionFn != nullptr) {
                ScarlettDescriptorBridge::ScopedEvictionEpochBatch epochBatch;
                if (!toEvictDynamic.empty()) {
                    for (const auto& res : toEvictDynamic) {
                        if (res) evictionFn(evictionCtx, res.Get());
                    }
                    ranDynamicEvict = true;
                }
                if (!toEvictStatic.empty()) {
                    // Evict static slabs one at a time and immediately recycle each
                    // exclusively-owned slab back into recycledStatic*Slabs_ so live-view
                    // compaction for subsequent slabs never deadlocks on sDet == cap or
                    // spills static meshes into dynamicSlabs_.
                    ScopedColdStaticEvictionGuard coldGuard;
                    for (auto& res : toEvictStatic) {
                        if (!res) continue;
                        ID3D12Resource* const rawPtr = res.Get();
                        evictionFn(evictionCtx, rawPtr);
                        res.Reset();
                        std::vector<DroppedSlab> stepRelease;
                        {
                            ExclusiveSrwLockGuard lock(allocLock_);
                            if (ownerResolver_.load(std::memory_order_relaxed) == ownerResolver) {
                                for (auto& d : detachedSlabs_) {
                                    if (d.resource && d.resource.Get() == rawPtr) {
                                        d.evictedFromMirror = true;
                                        d.lastEvictTickMs = nowTickMs;
                                        ++d.evictCount;
                                        break;
                                    }
                                }
                                const size_t detachedBefore = detachedSlabs_.size();
                                ReclaimExclusivelyOwnedDetachedLocked(stepRelease, allowRecycle);
                                if (detachedSlabs_.size() < detachedBefore ||
                                    !recycledStaticBarSlabs_.empty() ||
                                    !recycledStaticL0Slabs_.empty()) {
                                    staticTierFull_.store(false, std::memory_order_release);
                                }
                            }
                        }
                        releasedBytes += static_cast<UINT64>(stepRelease.size()) * kSlabBytes;
                        ReleaseDroppedSlabs(stepRelease);
                    }
                }
            }
        }
        toEvictDynamic.clear();
        toEvictStatic.clear();
        if (ranDynamicEvict) {
            ExclusiveSrwLockGuard lock(allocLock_);
            if (ownerResolver_.load(std::memory_order_relaxed) == ownerResolver) {
                for (auto& d : detachedSlabs_) {
                    if (!d.resource) continue;
                    if (std::find(evictedDynamicRaw.begin(), evictedDynamicRaw.end(), d.resource.Get()) !=
                        evictedDynamicRaw.end()) {
                        d.evictedFromMirror = true;
                        d.lastEvictTickMs = nowTickMs;
                        ++d.evictCount;
                    }
                }
                ReclaimExclusivelyOwnedDetachedLocked(toRelease, allowRecycle);
                if (!recycledStaticBarSlabs_.empty() || !recycledStaticL0Slabs_.empty()) {
                    staticTierFull_.store(false, std::memory_order_release);
                }
            }
        }
        releasedBytes += static_cast<UINT64>(toRelease.size()) * kSlabBytes;
        ReleaseDroppedSlabs(toRelease);
        if (sweepIdleStatic) {
            // Incremental O(1/32) dead-slab metadata pruning outside allocLock_ to keep
            // host unordered_map/vector private commit bounded after static/dynamic rotations.
            for (size_t pass = 0u; pass < 2u; ++pass) {
                const size_t si = static_cast<size_t>(
                    metadataPruneCursor_.fetch_add(1u, std::memory_order_relaxed)) & (kIndexShardCount - 1u);
                {
                    auto& shard = indexShards_[si];
                    ExclusiveSrwLockGuard guard(shard.lock);
                    for (auto it = shard.entries.begin(); it != shard.entries.end();) {
                        if (!IsSlabGenLive(it->second.isDynamic, it->second.slabIdx, it->second.slabGen)) {
                            it = shard.entries.erase(it);
                        } else {
                            ++it;
                        }
                    }
                }
                {
                    auto& rShard = regionShards_[si & (kRegionShardCount - 1u)];
                    if (rShard.bloom.load(std::memory_order_acquire) != 0ull) {
                        ExclusiveSrwLockGuard guard(rShard.lock);
                        PruneRegionShardLocked(rShard);
                    }
                }
                {
                    auto& pShard = promotedPageShards_[si & (kPromotedPageShardCount - 1u)];
                    if (pShard.bloom.load(std::memory_order_acquire) != 0ull) {
                        ExclusiveSrwLockGuard guard(pShard.lock);
                        bool erasedAny = false;
                        for (auto it = pShard.pages.begin(); it != pShard.pages.end();) {
                            if (!IsSlabGenLive(false, it->second.slabIdx, it->second.slabGen)) {
                                it = pShard.pages.erase(it);
                                erasedAny = true;
                            } else {
                                ++it;
                            }
                        }
                        if (erasedAny) {
                            RecomputePromotedBloomLocked(pShard);
                        }
                    }
                }
            }
        }
        return releasedBytes;
    }

private:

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
        Slab& s = isDynamic ? dynamicSlabs_[slabIdx] : staticSlabs_[slabIdx];
        if (!s.resource) {
            return false;
        }
        if (!isDynamic) {
            s.NoteTouch(GetTickCount64(), presentFrameEpoch_.load(std::memory_order_relaxed));
        }
        outRes = s.resource;
        return true;
    }

    bool AllocateSlice(ID3D12Device* device,
                       UINT64 copyBytes,
                       UINT64 alignMod,
                       UINT64 alignRem,
                       bool& inOutIsDynamic,
                       Microsoft::WRL::ComPtr<ID3D12Resource>& outRes,
                       std::byte*& outMapped,
                       UINT64& outOffset,
                       uint32_t& outSlabIdx,
                       uint64_t& outSlabGen,
                       SlabWriterGuard& outWriterGuard) noexcept
    {
        if (alignMod == 0ull) {
            return false;
        }
        alignRem %= alignMod;
        auto alignUpCongruent = [&](UINT64 v, UINT64& outOff) noexcept -> bool {
            const UINT64 curRem = v % alignMod;
            const UINT64 delta = (alignRem >= curRem) ? (alignRem - curRem) : (alignMod - (curRem - alignRem));
            if (delta > kSlabBytes || v > kSlabBytes - delta) {
                return false;
            }
            outOff = v + delta;
            return true;
        };

        const bool wantSmallMeta = !inOutIsDynamic && (copyBytes <= kSmallStaticMetadataMaxBytes);

        // Shared-lock atomic CAS bump-allocation fast path: allows parallel recording
        // workers to claim disjoint slices from the active static or dynamic slab with
        // zero exclusive lock contention; falls through to exclusive lock only when a
        // slab needs creation, rollover, best-fit hole packing, or recycling.
        {
            SharedSrwLockGuard readLock(allocLock_);
            if (ownerDevice_.load(std::memory_order_relaxed) == device) {
                auto tryClaimShared = [&](Slab& cur, size_t slotIdx, bool isStaticSlot) noexcept -> bool {
                    if (!cur.resource || !cur.mapped) {
                        return false;
                    }
                    UINT64 curPos = cur.cursor.load(std::memory_order_relaxed);
                    for (;;) {
                        UINT64 off = 0ull;
                        if (!alignUpCongruent(curPos, off) || copyBytes > kSlabBytes - off) {
                            return false;
                        }
                        if (cur.cursor.compare_exchange_weak(
                                curPos, off + copyBytes,
                                std::memory_order_acq_rel, std::memory_order_relaxed)) {
                            if (isStaticSlot) {
                                cur.NoteTouch(GetTickCount64(), presentFrameEpoch_.load(std::memory_order_relaxed));
                                cur.allocSlices.fetch_add(1u, std::memory_order_relaxed);
                                cur.NoteSliceBytes(copyBytes);
                            }
                            cur.activeWriters.fetch_add(1u, std::memory_order_acq_rel);
                            outWriterGuard = SlabWriterGuard(&cur.activeWriters);
                            outRes = cur.resource;
                            outMapped = cur.mapped;
                            outOffset = off;
                            outSlabIdx = static_cast<uint32_t>(slotIdx);
                            outSlabGen = cur.generation.load(std::memory_order_acquire);
                            return true;
                        }
                    }
                };
                if (!inOutIsDynamic) {
                    if (wantSmallMeta) {
                        if (activeSmallStaticSlab_ < kMaxStaticSlabs &&
                            staticSlabs_[activeSmallStaticSlab_].isSmallMeta &&
                            tryClaimShared(staticSlabs_[activeSmallStaticSlab_], activeSmallStaticSlab_, true)) {
                            return true;
                        }
                    }
                    if (!wantSmallMeta || smallMetaTierFull_.load(std::memory_order_acquire)) {
                        if (activeStaticSlab_ < kMaxStaticSlabs &&
                            !staticSlabs_[activeStaticSlab_].isSmallMeta &&
                            tryClaimShared(staticSlabs_[activeStaticSlab_], activeStaticSlab_, true)) {
                            return true;
                        }
                        if (g_coldStaticEvictionDepth == 0u &&
                            staticTierFull_.load(std::memory_order_acquire) &&
                            ((staticSpillProbeCounter_.fetch_add(1u, std::memory_order_relaxed) & 255u) != 0u)) {
                            const size_t dynIdx = activeDynamicSlab_ % kDynamicSlabCount;
                            if (tryClaimShared(dynamicSlabs_[dynIdx], dynIdx, false)) {
                                dynamicSlabs_[dynIdx].hasSpilledStatic.store(true, std::memory_order_release);
                                staticCapSpills_.fetch_add(1ull, std::memory_order_relaxed);
                                inOutIsDynamic = true;
                                return true;
                            }
                        }
                    }
                } else {
                    const size_t dynIdx = activeDynamicSlab_ % kDynamicSlabCount;
                    if (tryClaimShared(dynamicSlabs_[dynIdx], dynIdx, false)) {
                        return true;
                    }
                }
            }
        }

        UniqueExclusiveSrwLock lock(allocLock_);
        const bool originallyStatic = !inOutIsDynamic;

        auto unmapUnusedCreated = [&](Microsoft::WRL::ComPtr<ID3D12Resource>& created,
                                      std::byte* mapped) noexcept {
            if (created) {
                lock.Unlock();
                pc_compat::pool_core::SafeUnmapIfSoleOwner(created.Get(), mapped);
                created.Reset();
                lock.Lock();
            }
        };

        auto installOrRecycleCreated = [&](Slab& slot,
                                           Microsoft::WRL::ComPtr<ID3D12Resource>& created,
                                           std::byte* mapped,
                                           bool isGpuUpload,
                                           bool allowRecycleDynamic,
                                           bool isStaticTier,
                                           bool isSmallMetaTier = false) noexcept {
            if (!slot.resource) {
                slot.resource = std::move(created);
                slot.mapped = mapped;
                slot.isGpuUpload = isGpuUpload;
                if (isStaticTier) {
                    const uint64_t seq = ++nextStaticAllocSeq_;
                    slot.allocSeq = seq;
                    slot.isSmallMeta = isSmallMetaTier;
                    slot.pinnedBoot = (!isSmallMetaTier && (++nextBootGeneralSeq_ <= kPinnedBootStaticSlabs));
                    slot.mirrorPurged = false;
                    slot.lastTouchMs.store(GetTickCount64(), std::memory_order_relaxed);
                    slot.lastTouchPresentEpoch.store(
                        presentFrameEpoch_.load(std::memory_order_relaxed), std::memory_order_relaxed);
                    slot.invalidatedBytes.store(0ull, std::memory_order_relaxed);
                    slot.allocSlices.store(0u, std::memory_order_relaxed);
                    slot.maxSliceBytes.store(0ull, std::memory_order_relaxed);
                    slot.ClearSampleVas();
                } else {
                    slot.pinnedBoot = false;
                    slot.isSmallMeta = false;
                    slot.mirrorPurged = false;
                    slot.hasSpilledStatic.store(false, std::memory_order_relaxed);
                }
                slot.cursor.store(0ull, std::memory_order_release);
                slot.generation.fetch_add(1ull, std::memory_order_release);
                if (isStaticTier) {
                    UpdateLiveStaticCountLocked();
                }
            } else if (isStaticTier) {
                auto& staticRecycle = isGpuUpload ? recycledStaticBarSlabs_ : recycledStaticL0Slabs_;
                if (staticRecycle.size() < kMaxRecycledStaticSlabs) {
                    try {
                        staticRecycle.push_back(DroppedSlab{std::move(created), mapped, isGpuUpload});
                    } catch (...) {
                        unmapUnusedCreated(created, mapped);
                    }
                } else {
                    unmapUnusedCreated(created, mapped);
                }
            } else if (allowRecycleDynamic && recycledSlabs_.size() < kMaxRecycledDynamicSlabs) {
                try {
                    recycledSlabs_.push_back(DroppedSlab{std::move(created), mapped, false});
                } catch (...) {
                    unmapUnusedCreated(created, mapped);
                }
            } else {
                unmapUnusedCreated(created, mapped);
            }
        };
        auto claimSlice = [&](Slab& cur, size_t slotIdx, bool isStaticSlot) noexcept -> bool {
            const UINT64 curPos = cur.cursor.load(std::memory_order_relaxed);
            UINT64 off = 0ull;
            if (!alignUpCongruent(curPos, off) || copyBytes > kSlabBytes - off) {
                return false;
            }
            cur.cursor.store(off + copyBytes, std::memory_order_release);
            if (isStaticSlot) {
                cur.NoteTouch(GetTickCount64(), presentFrameEpoch_.load(std::memory_order_relaxed));
                cur.allocSlices.fetch_add(1u, std::memory_order_relaxed);
                cur.NoteSliceBytes(copyBytes);
            }
            cur.activeWriters.fetch_add(1u, std::memory_order_acq_rel);
            outWriterGuard = SlabWriterGuard(&cur.activeWriters);
            outRes = cur.resource;
            outMapped = cur.mapped;
            outOffset = off;
            outSlabIdx = static_cast<uint32_t>(slotIdx);
            outSlabGen = cur.generation.load(std::memory_order_acquire);
            return true;
        };

        if (!inOutIsDynamic) {
            bool targetSmallMeta = wantSmallMeta;
            auto tryClaimBestExistingStaticHoleLocked = [&](bool matchSmallMeta) noexcept -> bool {
                const size_t skipActive = matchSmallMeta ? activeSmallStaticSlab_ : activeStaticSlab_;
                size_t bestIdx = kMaxStaticSlabs;
                UINT64 bestSlack = UINT64_MAX;
                for (size_t i = 0u; i < kMaxStaticSlabs; ++i) {
                    if (i == skipActive) continue;
                    Slab& cs = staticSlabs_[i];
                    if (!cs.resource || !cs.mapped || cs.isSmallMeta != matchSmallMeta) continue;
                    const UINT64 curPos = cs.cursor.load(std::memory_order_relaxed);
                    UINT64 off = 0ull;
                    if (!alignUpCongruent(curPos, off) || copyBytes > kSlabBytes - off) {
                        continue;
                    }
                    const UINT64 slack = kSlabBytes - (off + copyBytes);
                    if (slack < bestSlack) {
                        bestSlack = slack;
                        bestIdx = i;
                    }
                }
                if (bestIdx >= kMaxStaticSlabs) {
                    return false;
                }
                if (!claimSlice(staticSlabs_[bestIdx], bestIdx, true)) {
                    return false;
                }
                const UINT64 bestFree = kSlabBytes - staticSlabs_[bestIdx].cursor.load(std::memory_order_relaxed);
                if (matchSmallMeta) {
                    const UINT64 activeFree =
                        (activeSmallStaticSlab_ < kMaxStaticSlabs &&
                         staticSlabs_[activeSmallStaticSlab_].resource &&
                         staticSlabs_[activeSmallStaticSlab_].isSmallMeta)
                            ? (kSlabBytes - staticSlabs_[activeSmallStaticSlab_].cursor.load(std::memory_order_relaxed))
                            : 0ull;
                    if (bestFree > activeFree || activeFree < 4096ull) {
                        activeSmallStaticSlab_ = bestIdx;
                    }
                } else {
                    const UINT64 activeFree =
                        (activeStaticSlab_ < kMaxStaticSlabs &&
                         staticSlabs_[activeStaticSlab_].resource &&
                         !staticSlabs_[activeStaticSlab_].isSmallMeta)
                            ? (kSlabBytes - staticSlabs_[activeStaticSlab_].cursor.load(std::memory_order_relaxed))
                            : 0ull;
                    if (bestFree > activeFree || activeFree < 4096ull) {
                        activeStaticSlab_ = bestIdx;
                    }
                }
                return true;
            };
            auto tryReclaimExclusivelyOwnedStaticLocked = [&](bool onlySmallMeta, bool asSmallMeta) noexcept -> bool {
                for (size_t step = 0u; step < kMaxStaticSlabs; ++step) {
                    const size_t cand = (staticReclaimCursor_ + step) % kMaxStaticSlabs;
                    Slab& cs = staticSlabs_[cand];
                    if (onlySmallMeta && !cs.isSmallMeta) continue;
                    if (cs.resource &&
                        cs.cursor.load(std::memory_order_relaxed) > 0ull &&
                        cs.activeWriters.load(std::memory_order_acquire) == 0u &&
                        pc_compat::pool_core::IsComExclusivelyOwned(cs.resource.Get())) {
                        const bool wasSmall = cs.isSmallMeta;
                        cs.generation.fetch_add(1ull, std::memory_order_release);
                        cs.cursor.store(0ull, std::memory_order_release);
                        const uint64_t seq = ++nextStaticAllocSeq_;
                        cs.allocSeq = seq;
                        cs.isSmallMeta = asSmallMeta;
                        cs.pinnedBoot = (!asSmallMeta && (++nextBootGeneralSeq_ <= kPinnedBootStaticSlabs));
                        cs.mirrorPurged = false;
                        cs.lastTouchMs.store(GetTickCount64(), std::memory_order_relaxed);
                        cs.lastTouchPresentEpoch.store(
                            presentFrameEpoch_.load(std::memory_order_relaxed), std::memory_order_relaxed);
                        cs.invalidatedBytes.store(0ull, std::memory_order_relaxed);
                        cs.allocSlices.store(0u, std::memory_order_relaxed);
                        cs.maxSliceBytes.store(0ull, std::memory_order_relaxed);
                        cs.ClearSampleVas();
                        if (asSmallMeta) {
                            if (activeStaticSlab_ == cand) activeStaticSlab_ = kMaxStaticSlabs;
                            activeSmallStaticSlab_ = cand;
                            smallMetaTierFull_.store(false, std::memory_order_release);
                        } else {
                            if (activeSmallStaticSlab_ == cand) activeSmallStaticSlab_ = kMaxStaticSlabs;
                            activeStaticSlab_ = cand;
                            staticTierFull_.store(false, std::memory_order_release);
                        }
                        if (wasSmall && !asSmallMeta) {
                            smallMetaTierFull_.store(false, std::memory_order_release);
                        }
                        staticReclaimCursor_ = (cand + 1u) % kMaxStaticSlabs;
                        staticReclaimed_.fetch_add(1ull, std::memory_order_relaxed);
                        return true;
                    }
                }
                return false;
            };
            auto findEmptyStaticSlotLocked = [&]() noexcept -> size_t {
                for (size_t i = 0u; i < kMaxStaticSlabs; ++i) {
                    if (!staticSlabs_[i].resource) {
                        return i;
                    }
                }
                return kMaxStaticSlabs;
            };
            auto computeLiveStaticL0BytesLocked = [&]() noexcept -> UINT64 {
                UINT64 bytes = 0ull;
                for (const auto& s : staticSlabs_) {
                    if (s.resource && !s.isGpuUpload) {
                        bytes += kSlabBytes;
                    }
                }
                return bytes;
            };
            auto popRecycledStaticSlabLocked = [&](bool preferBar, UINT64 liveL0Bytes, DroppedSlab& outReused) noexcept -> bool {
                if (preferBar && !recycledStaticBarSlabs_.empty()) {
                    outReused = std::move(recycledStaticBarSlabs_.back());
                    recycledStaticBarSlabs_.pop_back();
                    return true;
                }
                if (!preferBar && !recycledStaticL0Slabs_.empty() &&
                    liveL0Bytes + kSlabBytes <= kMaxStaticL0Bytes) {
                    outReused = std::move(recycledStaticL0Slabs_.back());
                    recycledStaticL0Slabs_.pop_back();
                    return true;
                }
                if (!recycledStaticBarSlabs_.empty()) {
                    outReused = std::move(recycledStaticBarSlabs_.back());
                    recycledStaticBarSlabs_.pop_back();
                    return true;
                }
                if (!recycledStaticL0Slabs_.empty() &&
                    liveL0Bytes + kSlabBytes <= kMaxStaticL0Bytes) {
                    outReused = std::move(recycledStaticL0Slabs_.back());
                    recycledStaticL0Slabs_.pop_back();
                    return true;
                }
                return false;
            };
            enum class VictimHeapFilter { Any, BarOnly, L0Only };
            std::array<StaticSlabLiveCounts, kMaxStaticSlabs> liveCounts{};
            bool hasLiveCounts = false;
            auto findColdStaticVictimLocked = [&](VictimHeapFilter filter) noexcept -> size_t {
                const ULONGLONG nowMs = GetTickCount64();
                const uint64_t curXmemGen = mapped_identity::MappingGeneration();
                size_t victimIdx = kMaxStaticSlabs;
                uint32_t bestTier = 7u;
                bool bestMirrorPurged = false;
                bool bestDeepCold = false;
                uint32_t bestLiveDirect = (std::numeric_limits<uint32_t>::max)();
                uint32_t bestLiveTotal = (std::numeric_limits<uint32_t>::max)();
                uint32_t bestDirectPct = 101u;
                UINT64 bestEstLiveBucket = (std::numeric_limits<UINT64>::max)();
                UINT64 bestInvBucket = 0ull;
                uint32_t bestDeadTier = 6u;
                ULONGLONG bestTouchMs = (std::numeric_limits<ULONGLONG>::max)();
                uint64_t bestSeq = (std::numeric_limits<uint64_t>::max)();
                for (size_t i = 0u; i < kMaxStaticSlabs; ++i) {
                    Slab& cs = staticSlabs_[i];
                    if (!cs.resource || cs.pinnedBoot ||
                        cs.activeWriters.load(std::memory_order_acquire) != 0u) {
                        continue;
                    }
                    const bool entryHasCounts =
                        hasLiveCounts && liveCounts[i].valid &&
                        liveCounts[i].generation == cs.generation.load(std::memory_order_acquire);
                    // Dedicated small-metadata static slabs (<= 4 KiB raw/constant SRVs) are
                    // pinned while ANY direct-bindless view remains live on them so critical
                    // tiny descriptor buffers are never rotated/nulled out of bindless heaps.
                    if (cs.isSmallMeta && (!entryHasCounts || liveCounts[i].direct > 0u)) {
                        continue;
                    }
                    if (filter == VictimHeapFilter::BarOnly && !cs.isGpuUpload) {
                        continue;
                    }
                    if (filter == VictimHeapFilter::L0Only && cs.isGpuUpload) {
                        continue;
                    }
                    const ULONGLONG touchMs = cs.lastTouchMs.load(std::memory_order_relaxed);
                    if (touchMs == 0ull || nowMs < touchMs) {
                        continue;
                    }
                    const ULONGLONG ageMs = nowMs - touchMs;
                    if (ageMs < kMinZeroLivePurgeAgeMs) {
                        continue;
                    }
                    const bool isDeepCold = ageMs >= kDeepColdStaticAgeMs;
                    const UINT64 invBytes = cs.invalidatedBytes.load(std::memory_order_relaxed);
                    UINT64 invBucket = (invBytes >= kMinInvalidatedPriorityBytes) ? (invBytes >> 18u) : 0ull;
                    if (invBucket == 0ull) {
                        uint32_t sampled = 0u;
                        const uint32_t unmapped = CountUnmappedSampleVas(cs, curXmemGen, sampled);
                        if (sampled > 0u && unmapped * 2u >= sampled) {
                            invBucket = static_cast<UINT64>(unmapped);
                        }
                    }
                    const uint32_t slices = (std::max)(1u, cs.allocSlices.load(std::memory_order_relaxed));
                    uint32_t tier = 6u;
                    uint32_t liveDirect = 0u;
                    uint32_t liveTotal = 0u;
                    uint32_t directPct = 100u;
                    UINT64 estLiveBucket = (kSlabBytes + 65535ull) >> 16u;
                    uint32_t deadTier = 5u;
                    if (entryHasCounts) {
                        liveDirect = liveCounts[i].direct;
                        liveTotal = liveCounts[i].total;
                        directPct = (liveDirect >= slices)
                            ? 100u
                            : static_cast<uint32_t>((static_cast<uint64_t>(liveDirect) * 100ull) / slices);
                        const UINT64 usedBytes = (std::min)(kSlabBytes, cs.cursor.load(std::memory_order_relaxed));
                        const UINT64 maxSlice = cs.maxSliceBytes.load(std::memory_order_relaxed);
                        const UINT64 avgLiveBytes = (liveDirect >= slices)
                            ? usedBytes
                            : ((usedBytes * static_cast<UINT64>(liveDirect)) / static_cast<UINT64>(slices));
                        // Proven-compactable upper bound: every live direct view on this slab
                        // has size <= maxSlice, so sum(liveDirect view bytes) <= maxBoundLiveBytes.
                        // Keeping compactableSparse <= 2 MiB guarantees hero mesh/hair slabs with
                        // a > 2 MiB slice or > 2 MiB combined live direct views are never rotated
                        // ahead of genuinely sparse slabs and never nulled during compaction.
                        const UINT64 maxBoundLiveBytes = (liveDirect == 0u)
                            ? 0ull
                            : ((maxSlice > 0ull && static_cast<UINT64>(liveDirect) <= (kSlabBytes / maxSlice))
                                   ? (std::min)(usedBytes, static_cast<UINT64>(liveDirect) * maxSlice)
                                   : usedBytes);
                        const UINT64 estLiveDirectBytes = (liveDirect == 0u)
                            ? 0ull
                            : (std::min)(kSlabBytes, (std::max)(avgLiveBytes, maxSlice));
                        const bool compactableSparse = (maxBoundLiveBytes <= (kSlabBytes >> 1u));
                        estLiveBucket = (estLiveDirectBytes + 65535ull) >> 16u;
                        if (liveTotal == 0u) {
                            tier = 0u;
                        } else if (liveDirect == 0u) {
                            tier = 1u;
                        } else if (compactableSparse && invBucket > 0ull) {
                            tier = 2u;
                        } else if (compactableSparse) {
                            tier = 3u;
                        } else if (invBucket > 0ull) {
                            tier = 4u;
                        } else {
                            tier = 5u;
                        }
                    } else {
                        const ULONG extRefs = QueryComExternalRefCount(cs.resource.Get());
                        const uint32_t livePct = (extRefs >= slices)
                            ? 100u
                            : static_cast<uint32_t>((static_cast<uint64_t>(extRefs) * 100ull) / slices);
                        deadTier = (livePct < 50u) ? (livePct / 10u) : 5u;
                    }
                    // Tier-aware age + present-frame floors: dead slabs (tier 0/1) reclaim after
                    // 1s/1f, lossless compactable-sparse slabs (tier 2/3) rotate after 3s/3f, and
                    // dense live-direct hero/room slabs (tier 4/5) stay protected for 6s/6f.
                    if (ageMs < MinStaticRotateAgeMsForTier(tier)) {
                        continue;
                    }
                    const uint64_t minFrames = MinStaticRotateAgeFramesForTier(tier);
                    const uint64_t curEpoch = presentFrameEpoch_.load(std::memory_order_relaxed);
                    const uint64_t touchEpoch = cs.lastTouchPresentEpoch.load(std::memory_order_relaxed);
                    if (minFrames != 0ull && curEpoch != 0ull && curEpoch < touchEpoch + minFrames) {
                        continue;
                    }
                    bool better = (victimIdx >= kMaxStaticSlabs);
                    if (!better) {
                        if (tier != bestTier) {
                            better = (tier < bestTier);
                        } else if (tier == 0u) {
                            if (cs.mirrorPurged != bestMirrorPurged) {
                                better = cs.mirrorPurged;
                            } else if (invBucket != bestInvBucket) {
                                better = (invBucket > bestInvBucket);
                            } else if (touchMs != bestTouchMs) {
                                better = (touchMs < bestTouchMs);
                            } else {
                                better = (cs.allocSeq < bestSeq);
                            }
                        } else if (tier == 1u) {
                            if (liveTotal != bestLiveTotal) {
                                better = (liveTotal < bestLiveTotal);
                            } else if (invBucket != bestInvBucket) {
                                better = (invBucket > bestInvBucket);
                            } else if (touchMs != bestTouchMs) {
                                better = (touchMs < bestTouchMs);
                            } else {
                                better = (cs.allocSeq < bestSeq);
                            }
                        } else if (tier == 2u) {
                            if (estLiveBucket != bestEstLiveBucket) {
                                better = (estLiveBucket < bestEstLiveBucket);
                            } else if (liveDirect != bestLiveDirect) {
                                better = (liveDirect < bestLiveDirect);
                            } else if (invBucket != bestInvBucket) {
                                better = (invBucket > bestInvBucket);
                            } else if (touchMs != bestTouchMs) {
                                better = (touchMs < bestTouchMs);
                            } else {
                                better = (cs.allocSeq < bestSeq);
                            }
                        } else if (tier == 3u) {
                            if (isDeepCold != bestDeepCold) {
                                better = isDeepCold;
                            } else if (estLiveBucket != bestEstLiveBucket) {
                                better = (estLiveBucket < bestEstLiveBucket);
                            } else if (liveDirect != bestLiveDirect) {
                                better = (liveDirect < bestLiveDirect);
                            } else if (directPct != bestDirectPct) {
                                better = (directPct < bestDirectPct);
                            } else if (touchMs != bestTouchMs) {
                                better = (touchMs < bestTouchMs);
                            } else {
                                better = (cs.allocSeq < bestSeq);
                            }
                        } else if (tier == 5u) {
                            if (estLiveBucket != bestEstLiveBucket) {
                                better = (estLiveBucket < bestEstLiveBucket);
                            } else if (liveDirect != bestLiveDirect) {
                                better = (liveDirect < bestLiveDirect);
                            } else if (directPct != bestDirectPct) {
                                better = (directPct < bestDirectPct);
                            } else if (touchMs != bestTouchMs) {
                                better = (touchMs < bestTouchMs);
                            } else {
                                better = (cs.allocSeq < bestSeq);
                            }
                        } else if (tier == 4u) {
                            if (liveDirect != bestLiveDirect) {
                                better = (liveDirect < bestLiveDirect);
                            } else if (invBucket != bestInvBucket) {
                                better = (invBucket > bestInvBucket);
                            } else if (touchMs != bestTouchMs) {
                                better = (touchMs < bestTouchMs);
                            } else {
                                better = (cs.allocSeq < bestSeq);
                            }
                        } else {
                            if (invBucket != bestInvBucket) {
                                better = (invBucket > bestInvBucket);
                            } else if (deadTier != bestDeadTier) {
                                better = (deadTier < bestDeadTier);
                            } else if (touchMs != bestTouchMs) {
                                better = (touchMs < bestTouchMs);
                            } else {
                                better = (cs.allocSeq < bestSeq);
                            }
                        }
                    }
                    if (better) {
                        bestTier = tier;
                        bestMirrorPurged = cs.mirrorPurged;
                        bestDeepCold = isDeepCold;
                        bestLiveDirect = liveDirect;
                        bestLiveTotal = liveTotal;
                        bestDirectPct = directPct;
                        bestEstLiveBucket = estLiveBucket;
                        bestInvBucket = invBucket;
                        bestDeadTier = deadTier;
                        bestTouchMs = touchMs;
                        bestSeq = cs.allocSeq;
                        victimIdx = i;
                    }
                }
                return victimIdx;
            };
            auto noteStaticWatermarkLocked = [&]() noexcept {
                uint64_t used = 0ull;
                for (const auto& s : staticSlabs_) {
                    if (s.resource) ++used;
                }
                uint64_t curPeak = peakStaticSlabs_.load(std::memory_order_relaxed);
                while (used > curPeak &&
                       !peakStaticSlabs_.compare_exchange_weak(
                           curPeak, used, std::memory_order_relaxed)) {}
                auto& xray = GetPendDecXrayCounters();
                if (xray.enabled.load(std::memory_order_relaxed)) {
                    UINT64 curMax = xray.bufSlabStaticSlabsUsed.load(std::memory_order_relaxed);
                    while (used > curMax &&
                           !xray.bufSlabStaticSlabsUsed.compare_exchange_weak(
                               curMax, used, std::memory_order_relaxed)) {}
                }
            };
            bool needColdRotate = false;
            for (size_t staticAttempt = 0u; staticAttempt < 3u; ++staticAttempt) {
                if (targetSmallMeta) {
                    if (activeSmallStaticSlab_ < kMaxStaticSlabs) {
                        Slab& curSmall = staticSlabs_[activeSmallStaticSlab_];
                        if (curSmall.resource && curSmall.isSmallMeta &&
                            claimSlice(curSmall, activeSmallStaticSlab_, true)) {
                            return true;
                        }
                    }
                    if (tryClaimBestExistingStaticHoleLocked(/*matchSmallMeta=*/true)) {
                        return true;
                    }
                    if (CountLiveSmallStaticLocked() >= kMaxPinnedSmallStaticSlabs) {
                        if (tryReclaimExclusivelyOwnedStaticLocked(/*onlySmallMeta=*/true, /*asSmallMeta=*/true)) {
                            Slab& reclaimed = staticSlabs_[activeSmallStaticSlab_];
                            if (reclaimed.resource && claimSlice(reclaimed, activeSmallStaticSlab_, true)) {
                                return true;
                            }
                            continue;
                        }
                        // All 8 pinned small-metadata slabs (32 MiB) hold live views: overflow
                        // cleanly into the general static tier rather than growing pinned VRAM.
                        smallMetaTierFull_.store(true, std::memory_order_release);
                        targetSmallMeta = false;
                    }
                }
                if (!targetSmallMeta) {
                    if (activeStaticSlab_ < kMaxStaticSlabs) {
                        Slab& cur = staticSlabs_[activeStaticSlab_];
                        if (cur.resource && !cur.isSmallMeta && claimSlice(cur, activeStaticSlab_, true)) {
                            return true;
                        }
                    }
                    // Best-fit tail-hole packing across all existing live general static slabs
                    // avoids abandoning multi-MiB tails when large buffers trigger rollover.
                    if (tryClaimBestExistingStaticHoleLocked(/*matchSmallMeta=*/false)) {
                        return true;
                    }
                }
                // Zero-eviction self-healing: reuse any older static slab whose COM refcount
                // dropped back to 1 (zero live descriptors, zero GPU references) before
                // allocating a new WDDM slab or rotating a cold static slab.
                const bool reclaimAsSmall =
                    targetSmallMeta && (CountLiveSmallStaticLocked() < kMaxPinnedSmallStaticSlabs);
                if (tryReclaimExclusivelyOwnedStaticLocked(/*onlySmallMeta=*/false, reclaimAsSmall)) {
                    const size_t recIdx = reclaimAsSmall ? activeSmallStaticSlab_ : activeStaticSlab_;
                    Slab& reclaimed = staticSlabs_[recIdx];
                    if (reclaimed.resource && claimSlice(reclaimed, recIdx, true)) {
                        return true;
                    }
                    continue;
                }
                // First reclaim any exclusively-owned detached slabs so recycledStatic*Slabs_
                // can satisfy an empty slot or cold rotation with zero WDDM allocation.
                if (!detachedSlabs_.empty() &&
                    recycledStaticBarSlabs_.empty() && recycledStaticL0Slabs_.empty()) {
                    std::vector<DroppedSlab> excess;
                    ReclaimExclusivelyOwnedDetachedLocked(excess, /*allowRecycle=*/true);
                    if (!excess.empty()) {
                        lock.Unlock();
                        ReleaseDroppedSlabs(excess);
                        lock.Lock();
                    }
                }
                const size_t emptySlot = findEmptyStaticSlotLocked();
                if (emptySlot >= kMaxStaticSlabs) {
                    needColdRotate = true;
                    break;
                }
                const size_t prevActive = activeStaticSlab_;
                const size_t prevActiveSmall = activeSmallStaticSlab_;
                bool installedAsSmall = false;
                if (!staticSlabs_[emptySlot].resource) {
                    const UINT64 liveL0Bytes = computeLiveStaticL0BytesLocked();
                    DroppedSlab reused{};
                    if (popRecycledStaticSlabLocked(/*preferBar=*/true, liveL0Bytes, reused)) {
                        installedAsSmall =
                            targetSmallMeta && (CountLiveSmallStaticLocked() < kMaxPinnedSmallStaticSlabs);
                        installOrRecycleCreated(
                            staticSlabs_[emptySlot], reused.resource, reused.mapped,
                            reused.isGpuUpload, /*allowRecycleDynamic=*/false, /*isStaticTier=*/true,
                            installedAsSmall);
                        noteStaticWatermarkLocked();
                        if (installedAsSmall) {
                            smallMetaTierFull_.store(false, std::memory_order_release);
                        } else {
                            staticTierFull_.store(false, std::memory_order_release);
                        }
                    } else {
                        const UINT64 retiringBarBytes = RetiringStaticBarBytesLocked();
                        lock.Unlock();
                        Microsoft::WRL::ComPtr<ID3D12Resource> created;
                        std::byte* mapped = nullptr;
                        bool usedGpuUpload = false;
                        bool rejectedByNonLocal = false;
                        const HRESULT createHr = CreateMappedSlab(
                            device, /*forStaticTier=*/true, liveL0Bytes, created, mapped, usedGpuUpload,
                            &rejectedByNonLocal, /*isRotationReplacement=*/false,
                            /*preferBarReplacement=*/false, retiringBarBytes);
                        if (FAILED(createHr) || !created || !mapped) {
                            if (rejectedByNonLocal) {
                                staticNonLocalRejects_.fetch_add(1ull, std::memory_order_relaxed);
                            }
                            lock.Lock();
                            if (ownerDevice_.load(std::memory_order_relaxed) != device) {
                                return false;
                            }
                            needColdRotate = true;
                            break;
                        }
                        lock.Lock();
                        if (ownerDevice_.load(std::memory_order_relaxed) != device) {
                            unmapUnusedCreated(created, mapped);
                            return false;
                        }
                        installedAsSmall =
                            targetSmallMeta && (CountLiveSmallStaticLocked() < kMaxPinnedSmallStaticSlabs);
                        installOrRecycleCreated(
                            staticSlabs_[emptySlot], created, mapped, usedGpuUpload,
                            /*allowRecycleDynamic=*/false, /*isStaticTier=*/true, installedAsSmall);
                        noteStaticWatermarkLocked();
                        if (installedAsSmall) {
                            smallMetaTierFull_.store(false, std::memory_order_release);
                        } else {
                            staticTierFull_.store(false, std::memory_order_release);
                        }
                    }
                } else {
                    installedAsSmall = staticSlabs_[emptySlot].isSmallMeta;
                }
                if (staticSlabs_[emptySlot].resource &&
                    staticSlabs_[emptySlot].isSmallMeta == installedAsSmall &&
                    claimSlice(staticSlabs_[emptySlot], emptySlot, true)) {
                    const UINT64 newFree = kSlabBytes - staticSlabs_[emptySlot].cursor.load(std::memory_order_relaxed);
                    if (installedAsSmall) {
                        const UINT64 prevFree =
                            (prevActiveSmall < kMaxStaticSlabs && staticSlabs_[prevActiveSmall].resource &&
                             staticSlabs_[prevActiveSmall].isSmallMeta)
                                ? (kSlabBytes - staticSlabs_[prevActiveSmall].cursor.load(std::memory_order_relaxed))
                                : 0ull;
                        activeSmallStaticSlab_ = (prevFree > newFree) ? prevActiveSmall : emptySlot;
                    } else {
                        const UINT64 prevFree =
                            (prevActive < kMaxStaticSlabs && staticSlabs_[prevActive].resource &&
                             !staticSlabs_[prevActive].isSmallMeta)
                                ? (kSlabBytes - staticSlabs_[prevActive].cursor.load(std::memory_order_relaxed))
                                : 0ull;
                        activeStaticSlab_ = (prevFree > newFree) ? prevActive : emptySlot;
                    }
                    return true;
                }
            }
            // LRU/FIFO cold-static-slab rotation: when staticSlabs_ is full or at BAR/L0 ceiling,
            // rotate out the oldest cold static slab (age >= 2000 ms) via detachedSlabs_ and
            // recycle freed BAR/L0 static slabs so late-scene geometry stays in the 640 MiB
            // static pool instead of thrashing inside the 64 MiB dynamic ring.
            if (needColdRotate) {
                const ULONGLONG rotateNowMs = GetTickCount64();
                bool anyAgedNonPinned = false;
                for (size_t i = 0u; i < kMaxStaticSlabs; ++i) {
                    const Slab& cs = staticSlabs_[i];
                    if (!cs.resource || cs.pinnedBoot ||
                        cs.activeWriters.load(std::memory_order_acquire) != 0u) {
                        continue;
                    }
                    const ULONGLONG tMs = cs.lastTouchMs.load(std::memory_order_relaxed);
                    if (tMs != 0ull && rotateNowMs >= tMs && (rotateNowMs - tMs) >= kMinZeroLivePurgeAgeMs) {
                        anyAgedNonPinned = true;
                        break;
                    }
                }
                const auto countRetiringStaticL0Locked = [&]() noexcept -> size_t {
                    size_t n = 0u;
                    for (const auto& d : detachedSlabs_) {
                        if (d.resource && d.fromStaticTier && !d.isGpuUpload) ++n;
                    }
                    return n;
                };
                const auto countRetiringStaticBarLocked = [&]() noexcept -> size_t {
                    size_t n = 0u;
                    for (const auto& d : detachedSlabs_) {
                        if (d.resource && d.fromStaticTier && d.isGpuUpload) ++n;
                    }
                    return n;
                };
                size_t retiringL0Count = countRetiringStaticL0Locked();
                size_t retiringBarCount = countRetiringStaticBarLocked();
                size_t effectiveMaxDetachedStatic = kMaxDetachedStaticSlabs;
                if (const auto budgetSnapPtr = pc_compat::ScarlettVramBudget::GetPrimaryInstance()) {
                    const auto bSnap = budgetSnapPtr->SnapshotStats();
                    if (bSnap.dxgiLocalBudgetBytes > 0ull &&
                        bSnap.dxgiLocalUsageBytes * 100ull <
                            bSnap.dxgiLocalBudgetBytes * static_cast<UINT64>(kDetachedStaticBurstMaxLocalPercent)) {
                        effectiveMaxDetachedStatic = kMaxDetachedStaticSlabsBurst;
                    }
                }
                const bool inColdCompact = (g_coldStaticEvictionDepth != 0u);
                const size_t maxDetachedStaticCap = effectiveMaxDetachedStatic + (inColdCompact ? 1u : 0u);
                const size_t maxRetiringL0Cap = kMaxRetiringStaticL0Slabs + (inColdCompact ? 1u : 0u);
                bool allowL0Victim =
                    !recycledStaticL0Slabs_.empty() || (retiringL0Count < maxRetiringL0Cap);
                bool allowBarVictim =
                    !recycledStaticBarSlabs_.empty() || (retiringBarCount < (maxDetachedStaticCap - 1u));
                const bool allowOnDemandZeroPurge =
                    anyAgedNonPinned &&
                    (allowBarVictim || allowL0Victim ||
                     lastOnDemandZeroPurgeMs_ == 0ull ||
                     (rotateNowMs >= lastOnDemandZeroPurgeMs_ &&
                      (rotateNowMs - lastOnDemandZeroPurgeMs_) >= 250ull));
                size_t victimIdx = kMaxStaticSlabs;
                if (allowOnDemandZeroPurge) {
                    // Query live NativeView descriptor counts once outside allocLock_ and run
                    // Priority 0 on-demand dead-slab scrub first so dead earlier-scene slabs pinned
                    // only by stale CpuMirrorRecordStore refs reclaim in-place with 0 live slots nulled.
                    ScarlettSrvBackingResolver::LiveNativeViewCountsFn liveFn = nullptr;
                    void* liveCtx = nullptr;
                    hasLiveCounts = QueryStaticSlabLiveCountsLocked(
                        lock, nullptr, device, liveCounts, liveFn, liveCtx);
                    if (ownerDevice_.load(std::memory_order_relaxed) != device) {
                        return false;
                    }
                    if (hasLiveCounts) {
                        lastOnDemandZeroPurgeMs_ = rotateNowMs;
                        const size_t purgedZero = PurgeZeroLiveStaticSlabsLocked(
                            lock, nullptr, device, liveCounts, liveFn, liveCtx,
                            GetTickCount64(), kMaxOnDemandZeroLivePurge, /*skipActiveSlab=*/false);
                        if (ownerDevice_.load(std::memory_order_relaxed) != device) {
                            return false;
                        }
                        const bool reclaimAsSmall =
                            targetSmallMeta && (CountLiveSmallStaticLocked() < kMaxPinnedSmallStaticSlabs);
                        if (purgedZero > 0u &&
                            tryReclaimExclusivelyOwnedStaticLocked(/*onlySmallMeta=*/false, reclaimAsSmall)) {
                            const size_t recIdx = reclaimAsSmall ? activeSmallStaticSlab_ : activeStaticSlab_;
                            Slab& reclaimed = staticSlabs_[recIdx];
                            if (reclaimed.resource && claimSlice(reclaimed, recIdx, true)) {
                                return true;
                            }
                        }
                    }
                    // Refresh retiring counts after unlocked descriptor queries.
                    retiringL0Count = countRetiringStaticL0Locked();
                    retiringBarCount = countRetiringStaticBarLocked();
                    allowL0Victim =
                        !recycledStaticL0Slabs_.empty() || (retiringL0Count < maxRetiringL0Cap);
                    allowBarVictim =
                        !recycledStaticBarSlabs_.empty() || (retiringBarCount < (maxDetachedStaticCap - 1u));
                    if (allowBarVictim && allowL0Victim) {
                        victimIdx = findColdStaticVictimLocked(VictimHeapFilter::Any);
                    } else if (allowBarVictim) {
                        victimIdx = findColdStaticVictimLocked(VictimHeapFilter::BarOnly);
                    } else if (allowL0Victim) {
                        victimIdx = findColdStaticVictimLocked(VictimHeapFilter::L0Only);
                    }
                }
                if (victimIdx < kMaxStaticSlabs) {
                    bool victimWasBar = staticSlabs_[victimIdx].isGpuUpload;
                    bool victimWasSmallMeta = staticSlabs_[victimIdx].isSmallMeta;
                    uint64_t victimGen = staticSlabs_[victimIdx].generation.load(std::memory_order_acquire);
                    UINT64 liveL0AfterVictim =
                        computeLiveStaticL0BytesLocked() - (victimWasBar ? 0ull : kSlabBytes);
                    DroppedSlab reused{};
                    if (popRecycledStaticSlabLocked(victimWasBar, liveL0AfterVictim, reused)) {
                        std::vector<DroppedSlab> fallbackDropped;
                        if (hasLiveCounts && liveCounts[victimIdx].valid &&
                            liveCounts[victimIdx].generation == staticSlabs_[victimIdx].generation.load(std::memory_order_acquire)) {
                            staticRotatedLiveDirect_.fetch_add(liveCounts[victimIdx].direct, std::memory_order_relaxed);
                        }
                        if (activeSmallStaticSlab_ == victimIdx) {
                            activeSmallStaticSlab_ = kMaxStaticSlabs;
                        }
                        if (activeStaticSlab_ == victimIdx) {
                            activeStaticSlab_ = kMaxStaticSlabs;
                        }
                        QueueDetachedSlabLocked(staticSlabs_[victimIdx], fallbackDropped, /*fromStaticTier=*/true);
                        const bool installSmall =
                            targetSmallMeta && (CountLiveSmallStaticLocked() < kMaxPinnedSmallStaticSlabs);
                        installOrRecycleCreated(
                            staticSlabs_[victimIdx], reused.resource, reused.mapped,
                            reused.isGpuUpload, /*allowRecycleDynamic=*/false, /*isStaticTier=*/true,
                            installSmall);
                        if (installSmall) {
                            smallMetaTierFull_.store(false, std::memory_order_release);
                        } else {
                            staticTierFull_.store(false, std::memory_order_release);
                        }
                        const size_t evictableDetached = CountEmergencyEvictableDetachedLocked(GetTickCount64());
                        const bool emergencyFlush =
                            (evictableDetached >= kEmergencyDetachedCap) ||
                            (CountDetachedStaticLocked() >= kEarlyStaticFlushThreshold &&
                             evictableDetached >= kMaxGraceDetachedSlabs);
                        const void* curOwner = ownerResolver_.load(std::memory_order_relaxed);
                        const bool claimed = claimSlice(staticSlabs_[victimIdx], victimIdx, true);
                        if (claimed) {
                            if (installSmall) {
                                activeSmallStaticSlab_ = victimIdx;
                            } else {
                                activeStaticSlab_ = victimIdx;
                            }
                        }
                        if (!fallbackDropped.empty() || emergencyFlush) {
                            lock.Unlock();
                            if (!fallbackDropped.empty()) ReleaseDroppedSlabs(fallbackDropped);
                            if (emergencyFlush && curOwner) {
                                FlushDetachedEvictions(curOwner, /*maxEmergencyBatch=*/kEmergencyDetachedCap, true, 0ull);
                            }
                            lock.Lock();
                        }
                        if (claimed) {
                            return true;
                        }
                    } else if (CountDetachedStaticLocked() < maxDetachedStaticCap &&
                               (victimWasBar ? (retiringBarCount < (maxDetachedStaticCap - 1u))
                                             : (retiringL0Count < maxRetiringL0Cap))) {
                        const UINT64 retiringBarGrace =
                            RetiringStaticBarBytesLocked() + (victimWasBar ? kSlabBytes : 0ull);
                        lock.Unlock();
                        Microsoft::WRL::ComPtr<ID3D12Resource> created;
                        std::byte* mapped = nullptr;
                        bool usedGpuUpload = false;
                        HRESULT rotHr = CreateMappedSlab(
                            device, /*forStaticTier=*/true, liveL0AfterVictim, created, mapped,
                            usedGpuUpload, nullptr, /*isRotationReplacement=*/true,
                            /*preferBarReplacement=*/victimWasBar, retiringBarGrace);
                        lock.Lock();
                        if (ownerDevice_.load(std::memory_order_relaxed) != device) {
                            unmapUnusedCreated(created, mapped);
                            return false;
                        }
                        // If BAR replacement could not allocate (e.g. local VRAM >= 85%) and L0
                        // retiring grace is free, retry with a cold L0 victim instead of spilling
                        // into the 64 MiB dynamic ring.
                        if (victimWasBar && (FAILED(rotHr) || !created || !mapped) &&
                            countRetiringStaticL0Locked() < maxRetiringL0Cap &&
                            CountDetachedStaticLocked() < maxDetachedStaticCap) {
                            const size_t l0VictimIdx = findColdStaticVictimLocked(VictimHeapFilter::L0Only);
                            if (l0VictimIdx < kMaxStaticSlabs) {
                                victimIdx = l0VictimIdx;
                                victimWasBar = false;
                                victimWasSmallMeta = staticSlabs_[victimIdx].isSmallMeta;
                                victimGen = staticSlabs_[victimIdx].generation.load(std::memory_order_acquire);
                                liveL0AfterVictim = computeLiveStaticL0BytesLocked() - kSlabBytes;
                                lock.Unlock();
                                rotHr = CreateMappedSlab(
                                    device, /*forStaticTier=*/true, liveL0AfterVictim, created, mapped,
                                    usedGpuUpload, nullptr, /*isRotationReplacement=*/true,
                                    /*preferBarReplacement=*/false, 0ull);
                                lock.Lock();
                                if (ownerDevice_.load(std::memory_order_relaxed) != device) {
                                    unmapUnusedCreated(created, mapped);
                                    return false;
                                }
                            }
                        }
                        if (SUCCEEDED(rotHr) && created && mapped) {
                            // Always retire the chosen non-pinned cold victim (or another eligible
                            // non-pinned cold victim) rather than filling an empty slot and exceeding
                            // liveStaticL0/BAR caps.
                            size_t targetSlot = kMaxStaticSlabs;
                            const bool victimStillMatches =
                                staticSlabs_[victimIdx].resource &&
                                !staticSlabs_[victimIdx].pinnedBoot &&
                                (!staticSlabs_[victimIdx].isSmallMeta || victimWasSmallMeta) &&
                                staticSlabs_[victimIdx].generation.load(std::memory_order_acquire) == victimGen &&
                                staticSlabs_[victimIdx].activeWriters.load(std::memory_order_acquire) == 0u &&
                                (usedGpuUpload || !staticSlabs_[victimIdx].isGpuUpload);
                            if (victimStillMatches) {
                                targetSlot = victimIdx;
                            } else if (!usedGpuUpload) {
                                const UINT64 curL0 = computeLiveStaticL0BytesLocked();
                                if (curL0 + kSlabBytes <= kMaxStaticL0Bytes) {
                                    targetSlot = findEmptyStaticSlotLocked();
                                }
                                if (targetSlot >= kMaxStaticSlabs) {
                                    targetSlot = findColdStaticVictimLocked(VictimHeapFilter::L0Only);
                                }
                            } else {
                                const bool canRotateL0 = (countRetiringStaticL0Locked() < maxRetiringL0Cap);
                                targetSlot = findColdStaticVictimLocked(
                                    canRotateL0 ? VictimHeapFilter::Any : VictimHeapFilter::BarOnly);
                                if (targetSlot >= kMaxStaticSlabs) {
                                    targetSlot = findEmptyStaticSlotLocked();
                                }
                            }
                            if (targetSlot < kMaxStaticSlabs) {
                                std::vector<DroppedSlab> fallbackDropped;
                                if (staticSlabs_[targetSlot].resource) {
                                    if (hasLiveCounts && liveCounts[targetSlot].valid &&
                                        liveCounts[targetSlot].generation ==
                                            staticSlabs_[targetSlot].generation.load(std::memory_order_acquire)) {
                                        staticRotatedLiveDirect_.fetch_add(
                                            liveCounts[targetSlot].direct, std::memory_order_relaxed);
                                    }
                                    if (activeSmallStaticSlab_ == targetSlot) {
                                        activeSmallStaticSlab_ = kMaxStaticSlabs;
                                    }
                                    if (activeStaticSlab_ == targetSlot) {
                                        activeStaticSlab_ = kMaxStaticSlabs;
                                    }
                                    QueueDetachedSlabLocked(
                                        staticSlabs_[targetSlot], fallbackDropped, /*fromStaticTier=*/true);
                                }
                                const bool installSmall =
                                    targetSmallMeta && (CountLiveSmallStaticLocked() < kMaxPinnedSmallStaticSlabs);
                                installOrRecycleCreated(
                                    staticSlabs_[targetSlot], created, mapped, usedGpuUpload,
                                    /*allowRecycleDynamic=*/false, /*isStaticTier=*/true, installSmall);
                                noteStaticWatermarkLocked();
                                if (installSmall) {
                                    smallMetaTierFull_.store(false, std::memory_order_release);
                                } else {
                                    staticTierFull_.store(false, std::memory_order_release);
                                }
                                const size_t evictableDetached = CountEmergencyEvictableDetachedLocked(GetTickCount64());
                                const bool emergencyFlush =
                                    (evictableDetached >= kEmergencyDetachedCap) ||
                                    (CountDetachedStaticLocked() >= kEarlyStaticFlushThreshold &&
                                     evictableDetached >= kMaxGraceDetachedSlabs);
                                const void* curOwner = ownerResolver_.load(std::memory_order_relaxed);
                                const bool claimed = claimSlice(staticSlabs_[targetSlot], targetSlot, true);
                                if (claimed) {
                                    if (installSmall) {
                                        activeSmallStaticSlab_ = targetSlot;
                                    } else {
                                        activeStaticSlab_ = targetSlot;
                                    }
                                }
                                if (!fallbackDropped.empty() || emergencyFlush) {
                                    lock.Unlock();
                                    if (!fallbackDropped.empty()) ReleaseDroppedSlabs(fallbackDropped);
                                    if (emergencyFlush && curOwner) {
                                        FlushDetachedEvictions(curOwner, /*maxEmergencyBatch=*/kEmergencyDetachedCap, true, 0ull);
                                    }
                                    lock.Lock();
                                }
                                if (claimed) {
                                    return true;
                                }
                            } else {
                                unmapUnusedCreated(created, mapped);
                            }
                        }
                    }
                }
                if (activeStaticSlab_ < kMaxStaticSlabs &&
                    (!staticSlabs_[activeStaticSlab_].resource ||
                     staticSlabs_[activeStaticSlab_].isSmallMeta ||
                     (kSlabBytes - staticSlabs_[activeStaticSlab_].cursor.load(std::memory_order_relaxed)) < 4096ull)) {
                    activeStaticSlab_ = kMaxStaticSlabs;
                }
                if (activeSmallStaticSlab_ < kMaxStaticSlabs &&
                    (!staticSlabs_[activeSmallStaticSlab_].resource ||
                     !staticSlabs_[activeSmallStaticSlab_].isSmallMeta ||
                     (kSlabBytes - staticSlabs_[activeSmallStaticSlab_].cursor.load(std::memory_order_relaxed)) < 4096ull)) {
                    activeSmallStaticSlab_ = kMaxStaticSlabs;
                }
            }
            // Transient burst safety valve: spill only when every static slab is hot (< 2s old)
            // or max retiring static grace is in flight; next Present drains and resumes static rotation.
            staticTierFull_.store(true, std::memory_order_release);
            staticCapSpills_.fetch_add(1ull, std::memory_order_relaxed);
            inOutIsDynamic = true;
        }

        for (size_t attempt = 0u; attempt < 2u; ++attempt) {
            const size_t idx = activeDynamicSlab_ % kDynamicSlabCount;
            Slab& s = dynamicSlabs_[idx];
            if (!s.resource) {
                if (recycledSlabs_.empty() && !detachedSlabs_.empty()) {
                    std::vector<DroppedSlab> excess;
                    ReclaimExclusivelyOwnedDetachedLocked(excess, /*allowRecycle=*/true);
                    if (!excess.empty()) {
                        lock.Unlock();
                        ReleaseDroppedSlabs(excess);
                        lock.Lock();
                    }
                }
                Slab& sRecheck = dynamicSlabs_[idx];
                if (!sRecheck.resource && !recycledSlabs_.empty()) {
                    DroppedSlab reused = std::move(recycledSlabs_.back());
                    recycledSlabs_.pop_back();
                    sRecheck.resource = std::move(reused.resource);
                    sRecheck.mapped = reused.mapped;
                    sRecheck.isGpuUpload = false;
                    sRecheck.hasSpilledStatic.store(false, std::memory_order_relaxed);
                    sRecheck.cursor.store(0ull, std::memory_order_release);
                    sRecheck.generation.fetch_add(1ull, std::memory_order_release);
                } else if (!sRecheck.resource) {
                    lock.Unlock();
                    Microsoft::WRL::ComPtr<ID3D12Resource> created;
                    std::byte* mapped = nullptr;
                    bool usedGpuUpload = false;
                    if (FAILED(CreateMappedSlab(device, /*forStaticTier=*/false, 0ull, created, mapped, usedGpuUpload)) ||
                        !created || !mapped) {
                        return false;
                    }
                    lock.Lock();
                    if (ownerDevice_.load(std::memory_order_relaxed) != device) {
                        unmapUnusedCreated(created, mapped);
                        return false;
                    }
                    installOrRecycleCreated(
                        dynamicSlabs_[idx], created, mapped, usedGpuUpload,
                        /*allowRecycleDynamic=*/true, /*isStaticTier=*/false);
                }
            }
            Slab& cur = dynamicSlabs_[idx];
            if (!cur.resource) {
                continue;
            }
            if (claimSlice(cur, idx, false)) {
                if (originallyStatic) {
                    cur.hasSpilledStatic.store(true, std::memory_order_release);
                }
                return true;
            }
            // Only recycle a dynamic slab in-place when zero CPU writers and zero GPU/descriptor
            // holders remain (activeWriters == 0 && COM refcount == 1). Otherwise move an idle-writer
            // slot into detachedSlabs_ so PresentX flushes its mirror records and recycles/frees it.
            size_t reusableIdx = kDynamicSlabCount;
            size_t detachableIdx = kDynamicSlabCount;
            for (size_t step = 1u; step < kDynamicSlabCount; ++step) {
                const size_t cand = (idx + step) % kDynamicSlabCount;
                const Slab& cs = dynamicSlabs_[cand];
                if (cs.activeWriters.load(std::memory_order_acquire) != 0u) {
                    continue;
                }
                if (!cs.resource || pc_compat::pool_core::IsComExclusivelyOwned(cs.resource.Get())) {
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
                next.hasSpilledStatic.store(false, std::memory_order_relaxed);
                next.cursor.store(0ull, std::memory_order_release);
                next.generation.fetch_add(1ull, std::memory_order_release);
            } else if (detachableIdx < kDynamicSlabCount) {
                activeDynamicSlab_ = detachableIdx;
                Slab& next = dynamicSlabs_[activeDynamicSlab_];
                std::vector<DroppedSlab> fallbackDropped;
                QueueDetachedSlabLocked(next, fallbackDropped, /*fromStaticTier=*/false);
                const bool emergencyFlush =
                    (CountEmergencyEvictableDetachedLocked(GetTickCount64()) >= kEmergencyDetachedCap);
                const void* curOwner = ownerResolver_.load(std::memory_order_relaxed);
                if (!fallbackDropped.empty() || emergencyFlush) {
                    lock.Unlock();
                    if (!fallbackDropped.empty()) {
                        ReleaseDroppedSlabs(fallbackDropped);
                    }
                    if (emergencyFlush && curOwner) {
                        FlushDetachedEvictions(curOwner, /*maxEmergencyBatch=*/kEmergencyDetachedCap, true, 0ull);
                    }
                    lock.Lock();
                }
            } else {
                return false;
            }
        }
        return false;
    }

    std::atomic<const void*> ownerResolver_{nullptr};
    std::atomic<ID3D12Device*> ownerDevice_{nullptr};
    std::atomic<UINT64> ownerEpoch_{0ull};
    std::atomic<QueryEvictFn> queryEvictFn_{nullptr};
    std::atomic<QueryLiveCountsFn> queryLiveCountsFn_{nullptr};
    std::atomic<size_t> detachedCount_{0u};
    std::atomic<size_t> liveStaticCount_{0u};
    std::atomic<bool> staticTierFull_{false};
    std::atomic<bool> smallMetaTierFull_{false};
    std::atomic<uint64_t> localInvalidateEpoch_{0ull};
    std::atomic<UINT64> lastSeenXmemGen_{0ull};
    std::atomic<ULONGLONG> lastIdleStaticSweepMs_{0ull};
    std::atomic<uint64_t> presentFrameEpoch_{0ull};
    std::atomic<uint64_t> peakStaticSlabs_{0ull};
    std::atomic<uint64_t> totalDynDetached_{0ull};
    std::atomic<uint64_t> staticRotated_{0ull};
    std::atomic<uint64_t> staticRotatedLiveDirect_{0ull};
    std::atomic<uint64_t> staticCapSpills_{0ull};
    std::atomic<uint64_t> staticNonLocalRejects_{0ull};
    std::atomic<uint64_t> exactHits_{0ull};
    std::atomic<uint64_t> coverHits_{0ull};
    std::atomic<uint64_t> largeCoverHits_{0ull};
    std::atomic<uint64_t> missStatic_{0ull};
    std::atomic<uint64_t> missDynamic_{0ull};
    std::atomic<uint64_t> promotedPages_{0ull};
    std::atomic<uint64_t> staticReclaimed_{0ull};
    std::atomic<uint64_t> staticCopiedBytes_{0ull};
    std::atomic<uint64_t> dynamicCopiedBytes_{0ull};
    SRWLOCK allocLock_ = SRWLOCK_INIT;
    std::array<Slab, kMaxStaticSlabs> staticSlabs_{};
    std::array<Slab, kDynamicSlabCount> dynamicSlabs_{};
    std::vector<DroppedSlab> recycledSlabs_;
    std::vector<DroppedSlab> recycledStaticBarSlabs_;
    std::vector<DroppedSlab> recycledStaticL0Slabs_;
    std::vector<DetachedSlab> detachedSlabs_;
    uint64_t nextStaticAllocSeq_ = 0ull;
    uint64_t nextBootGeneralSeq_ = 0ull;
    ULONGLONG lastOnDemandZeroPurgeMs_ = 0ull;
    size_t activeStaticSlab_ = 0u;
    size_t activeSmallStaticSlab_ = kMaxStaticSlabs;
    size_t staticReclaimCursor_ = 0u;
    std::atomic<uint32_t> staticSpillProbeCounter_{0u};
    std::atomic<uint32_t> metadataPruneCursor_{0u};
    std::atomic<uint32_t> totalLargeSpans_{0u};
    std::atomic<uint64_t> largeBucketMask_{0ull};
    size_t activeDynamicSlab_ = 0u;
    std::array<IndexShard, kIndexShardCount> indexShards_{};
    std::array<RegionCoalesceShard, kRegionShardCount> regionShards_{};
    std::array<LargeSpanShard, kLargeSpanShardCount> largeSpanShards_{};
    std::array<PromotedPageShard, kPromotedPageShardCount> promotedPageShards_{};
};

UINT64 TrimUmaBufferSlabPoolForOwner(
    const void* ownerResolver, bool fullReset, bool aggressive, bool urgentDetached) noexcept
{
    return UmaBufferSlabPool::Instance().TrimIdleDynamicSlabs(
        ownerResolver, fullReset, aggressive, urgentDetached);
}

void FlushUmaBufferSlabPoolDetachedForOwner(const void* ownerResolver, UINT64 curXmemGen) noexcept
{
    static_cast<void>(UmaBufferSlabPool::Instance().FlushDetachedEvictions(
        ownerResolver, 0u, true, curXmemGen, /*fromPresentBoundary=*/true));
}

void InvalidateUmaBufferSlabPoolRanges(const std::pair<UINT64, UINT64>* ranges, size_t count) noexcept
{
    UmaBufferSlabPool::Instance().InvalidateRanges(ranges, count);
}

bool IsColdStaticSlabEvictionInProgress() noexcept
{
    return g_coldStaticEvictionDepth != 0u;
}

UINT64 GetUmaBufferSlabBytes() noexcept
{
    return UmaBufferSlabPool::kSlabBytes;
}

UmaBufferSlabPoolStats SnapshotUmaBufferSlabPoolStats() noexcept
{
    return UmaBufferSlabPool::Instance().SnapshotStats();
}

// Shared-SRW sidecar caching each resolver's tagBuffer_ + creation epoch keyed by
// (owner, umaTextureResolverEpoch) so GetOrAssignTagBufId sharded lookup hits never
// serialize on ScarlettSrvBackingResolver::mutex_.
class TagBufferOwnerCache final {
public:
    static TagBufferOwnerCache& Instance() noexcept
    {
        static auto* s_inst = new TagBufferOwnerCache();
        return *s_inst;
    }

    bool TryGet(const void* owner, UINT64 ownerEpoch, uint64_t& outTagEpoch,
                Microsoft::WRL::ComPtr<ID3D12Resource>& outBuf) noexcept
    {
        outTagEpoch = 0ull;
        outBuf.Reset();
        if (!owner || pc_compat::pool_core::IsProcessShuttingDown()) {
            return false;
        }
        SharedSrwLockGuard guard(lock_);
        for (const auto& e : entries_) {
            if (e.owner == owner && e.ownerEpoch == ownerEpoch && e.buf) {
                outTagEpoch = e.tagEpoch;
                outBuf = e.buf;
                return true;
            }
        }
        return false;
    }

    void Publish(const void* owner, UINT64 ownerEpoch, uint64_t tagEpoch, ID3D12Resource* buf) noexcept
    {
        if (!owner || !buf || pc_compat::pool_core::IsProcessShuttingDown()) {
            return;
        }
        Microsoft::WRL::ComPtr<ID3D12Resource> dropped;
        {
            ExclusiveSrwLockGuard guard(lock_);
            bool found = false;
            for (auto& e : entries_) {
                if (e.owner == owner) {
                    found = true;
                    if (ownerEpoch >= e.ownerEpoch) {
                        dropped = std::move(e.buf);
                        e.ownerEpoch = ownerEpoch;
                        e.tagEpoch = tagEpoch;
                        e.buf = buf;
                    }
                    break;
                }
            }
            if (!found) {
                try {
                    entries_.push_back(Entry{owner, ownerEpoch, tagEpoch, buf});
                } catch (...) {
                }
            }
        }
        pc_compat::pool_core::SafeReleaseComOnTeardown(dropped);
    }

    void ReleaseForOwner(const void* owner) noexcept
    {
        if (!owner) {
            return;
        }
        Microsoft::WRL::ComPtr<ID3D12Resource> dropped;
        {
            ExclusiveSrwLockGuard guard(lock_);
            for (size_t i = 0u; i < entries_.size(); ++i) {
                if (entries_[i].owner == owner) {
                    dropped = std::move(entries_[i].buf);
                    entries_[i] = std::move(entries_.back());
                    entries_.pop_back();
                    break;
                }
            }
        }
        pc_compat::pool_core::SafeReleaseComOnTeardown(dropped);
    }

private:
    struct Entry {
        const void* owner = nullptr;
        UINT64 ownerEpoch = 0ull;
        uint64_t tagEpoch = 0ull;
        Microsoft::WRL::ComPtr<ID3D12Resource> buf;
    };
    TagBufferOwnerCache() noexcept = default;
    SRWLOCK lock_ = SRWLOCK_INIT;
    std::vector<Entry> entries_;
};

void ReleaseTagBufferCacheForOwner(const void* ownerResolver) noexcept
{
    TagBufferOwnerCache::Instance().ReleaseForOwner(ownerResolver);
}

} // namespace srv_backing

HRESULT ScarlettSrvBackingResolver::Decode(
    const void* resourceInfo, const void* viewInfo,
    ScarlettDescriptorBridge::NativeSrv& out) noexcept
{
    return Decode(resourceInfo, viewInfo, out, nullptr, nullptr);
}

HRESULT ScarlettSrvBackingResolver::Decode(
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
    auto& rawDecXray = srv_backing::GetPendDecXrayCounters();
    const bool rawDecXrayOn = rawDecXray.enabled.load(std::memory_order_relaxed);
    const INT64 tRawDec0 = rawDecXrayOn ? srv_backing::QueryPendDecQpcNow() : 0LL;
    const auto finishDecode = [&](HRESULT hr) noexcept -> HRESULT {
        if (rawDecXrayOn) {
            const INT64 dt = srv_backing::QueryPendDecQpcNow() - tRawDec0;
            rawDecXray.decodeRawSrvCnt.fetch_add(1ull, std::memory_order_relaxed);
            if (dt > 0LL) rawDecXray.decodeRawSrvTicks.fetch_add(static_cast<UINT64>(dt), std::memory_order_relaxed);
        }
        if (FAILED(hr)) {
            RecordFailure();
        }
        return hr;
    };
    const bool isTextureDim =
        viewDim >= D3D12_SRV_DIMENSION_TEXTURE1D && viewDim <= D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
    if (!titleAddr) {
        if (viewDim == D3D12_SRV_DIMENSION_BUFFER) {
            return finishDecode(DecodeNullBufferSrv(viewPtr, rawViewFmt, mapping, out));
        }
        if (isTextureDim) {
            return finishDecode(DecodeNullTextureSrv(resPtr, resRead, viewPtr, rawViewFmt, viewDim, mapping, out));
        }
        return finishDecode(E_NOTIMPL);
    }
    if (viewDim == D3D12_SRV_DIMENSION_BUFFER) {
        return finishDecode(DecodeBufferSrv(resPtr, resRead, viewPtr, rawViewFmt, mapping, titleAddr, out, outBufMeta));
    }
    if (isTextureDim) {
        return finishDecode(DecodeTextureSrv(resPtr, resRead, viewPtr, rawViewFmt, viewDim, mapping, titleAddr, out, outDeferredTex));
    }
    return finishDecode(E_NOTIMPL);
}

HRESULT ScarlettSrvBackingResolver::DecodeNullBufferSrv(
    const std::byte* viewBuf, DXGI_FORMAT rawViewFmt, UINT mapping,
    ScarlettDescriptorBridge::NativeSrv& out) noexcept
{
    const UINT numElements = srv_backing::ReadU32(viewBuf, 0x18);
    const UINT stride = srv_backing::ReadU32(viewBuf, 0x1C);
    const auto flags = static_cast<D3D12_BUFFER_SRV_FLAGS>(srv_backing::ReadU32(viewBuf, 0x20));
    DXGI_FORMAT viewFmt = srv_backing::TranslateScarlettSrvFormat(rawViewFmt);
    const auto finishNull = [&](Microsoft::WRL::ComPtr<ID3D12Resource> res, DXGI_FORMAT fmt,
                                UINT elems, UINT str, D3D12_BUFFER_SRV_FLAGS fl) noexcept -> HRESULT {
        out.resource = std::move(res);
        out.useDefaultDesc = false;
        out.desc.Format = fmt;
        out.desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        out.desc.Shader4ComponentMapping = mapping;
        out.desc.Buffer = {0ull, elems, str, fl};
        bufNullDesc_.fetch_add(1u, std::memory_order_relaxed);
        return S_OK;
    };

    if ((flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0u) {
        // Desktop D3D12 allows R32_TYPELESS + RAW on a null resource or fallback buffer;
        // bind the zeroed fallback buffer to keep RAW ByteAddressBuffer reads valid on all tiers.
        Microsoft::WRL::ComPtr<ID3D12Resource> fallback;
        const HRESULT fbHr = GetOrCreateFallbackBuffer(fallback);
        if (FAILED(fbHr) || !fallback) {
            return FAILED(fbHr) ? fbHr : E_FAIL;
        }
        const UINT maxElems = static_cast<UINT>(kFallbackBufferBytes / 4ull);
        return finishNull(std::move(fallback), DXGI_FORMAT_R32_TYPELESS,
                          (std::max)(1u, (std::min)(numElements ? numElements : 1u, maxElems)),
                          0u, D3D12_BUFFER_SRV_FLAG_RAW);
    }

    if (viewFmt == DXGI_FORMAT_UNKNOWN) {
        // Desktop D3D12 Debug Layer forbids Format == DXGI_FORMAT_UNKNOWN with pResource == nullptr.
        if (stride > 0u && stride <= D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES &&
            stride <= kFallbackBufferBytes) {
            Microsoft::WRL::ComPtr<ID3D12Resource> fallback;
            if (SUCCEEDED(GetOrCreateFallbackBuffer(fallback)) && fallback) {
                const UINT maxElems = static_cast<UINT>((std::max)(1ull, kFallbackBufferBytes / stride));
                return finishNull(std::move(fallback), DXGI_FORMAT_UNKNOWN,
                                  (std::max)(1u, (std::min)(numElements ? numElements : 1u, maxElems)),
                                  stride, D3D12_BUFFER_SRV_FLAG_NONE);
            }
        }
        return finishNull(nullptr, DXGI_FORMAT_R32_UINT, 1u, 0u, D3D12_BUFFER_SRV_FLAG_NONE);
    }

    if (srv_backing::IsTypelessFormat(viewFmt)) {
        viewFmt = srv_backing::DefaultTypedSrvForTypeless(viewFmt);
    }
    if (!srv_backing::TypedBufferElementBytes(viewFmt) || !SupportsTypedBufferSrv(viewFmt)) {
        viewFmt = DXGI_FORMAT_R32_UINT;
    }
    constexpr UINT kMaxNullTypedBufferElements = 1u << 27u;
    const UINT clampedElems = (std::max)(1u, (std::min)(numElements ? numElements : 1u, kMaxNullTypedBufferElements));
    return finishNull(nullptr, viewFmt, clampedElems, 0u, D3D12_BUFFER_SRV_FLAG_NONE);
}

HRESULT ScarlettSrvBackingResolver::DecodeNullTextureSrv(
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
    const auto clampArr = [&](UINT req, UINT maxDim) noexcept {
        const UINT arr = req ? req : (reqResDepthOrArray ? reqResDepthOrArray : 1u);
        return (std::max)(1u, (std::min)(arr, maxDim));
    };

    out.resource.Reset();
    out.useDefaultDesc = false;
    out.desc = {};
    out.desc.Format = finalFmt;
    out.desc.ViewDimension = viewDim;
    out.desc.Shader4ComponentMapping = mapping;

    switch (viewDim) {
    case D3D12_SRV_DIMENSION_TEXTURE1D:
        out.desc.Texture1D = {0u, 1u, 0.0f};
        break;
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
        out.desc.Texture1DArray = {0u, 1u, 0u, clampArr(reqField1C, D3D12_REQ_TEXTURE1D_ARRAY_AXIS_DIMENSION), 0.0f};
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2D:
        out.desc.Texture2D = {0u, 1u, planeSlice, 0.0f};
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
        out.desc.Texture2DArray = {0u, 1u, 0u, clampArr(reqField1C, D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION), planeSlice, 0.0f};
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2DMS:
        out.desc.Texture2DMS = {0u};
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY:
        out.desc.Texture2DMSArray = {0u, clampArr(reqField14, D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION)};
        break;
    case D3D12_SRV_DIMENSION_TEXTURE3D:
        out.desc.Texture3D = {0u, 1u, 0.0f};
        break;
    case D3D12_SRV_DIMENSION_TEXTURECUBE:
        out.desc.TextureCube = {0u, 1u, 0.0f};
        break;
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: {
        const UINT cubes = reqField1C ? reqField1C : (reqResDepthOrArray >= 6u ? (reqResDepthOrArray / 6u) : 1u);
        out.desc.TextureCubeArray = {
            0u, 1u, 0u,
            (std::max)(1u, (std::min)(cubes, static_cast<UINT>(D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION / 6u))),
            0.0f};
        break;
    }
    default:
        return E_NOTIMPL;
    }

    texNullDesc_.fetch_add(1u, std::memory_order_relaxed);
    return S_OK;
}

uint32_t ScarlettSrvBackingResolver::GetOrAssignTagBufId(
    const TagBufKey& key, UINT64 maxSlots, Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept
{
    out.Reset();
    if (maxSlots <= 1ull) {
        return 0u;
    }
    static srv_backing::ShardedTagLookupCache<TagBufKey, TagBufKeyHash> s_tagBufShards;
    const size_t keyHash = TagBufKeyHash{}(key);
    const UINT64 curOwnerEpoch = umaTextureResolverEpoch_.load(std::memory_order_acquire);
    {
        uint64_t fastTagEpoch = 0ull;
        Microsoft::WRL::ComPtr<ID3D12Resource> fastTagBuf;
        uint32_t fastSlot = 0u;
        if (srv_backing::TagBufferOwnerCache::Instance().TryGet(
                this, curOwnerEpoch, fastTagEpoch, fastTagBuf) &&
            fastTagBuf &&
            s_tagBufShards.Lookup(this, fastTagBuf.Get(), fastTagEpoch, key, keyHash, fastSlot) &&
            fastSlot != 0u && static_cast<UINT64>(fastSlot) < maxSlots) {
            out = std::move(fastTagBuf);
            return fastSlot;
        }
    }
    ID3D12Resource* curTagBuf = nullptr;
    uint64_t curEpoch = 0;
    UINT64 lockedOwnerEpoch = 0ull;
    uint32_t cachedSlot = 0u;

    bool shouldLogWrap = false;
    uint32_t wrappedRawId = 0u;
    uint32_t wrappedSlot = 0u;
    uint32_t slot = 0u;
    std::vector<TagBufKey> evictedKeys;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!tagBuffer_) {
            if (FAILED(EnsureTagBufferLocked()) || !tagBuffer_) {
                return 0u;
            }
        }
        curTagBuf = tagBuffer_.Get();
        curEpoch = srv_backing::g_tagBufCreationEpoch.load(std::memory_order_acquire);
        lockedOwnerEpoch = umaTextureResolverEpoch_.load(std::memory_order_acquire);
        // Keep a strong reference while the resolver lock prevents Clear()
        // from retiring the resource between lookup and AddRef.
        if (s_tagBufShards.Lookup(this, curTagBuf, curEpoch, key, keyHash, cachedSlot) &&
            cachedSlot != 0u && static_cast<UINT64>(cachedSlot) < maxSlots) {
            out = tagBuffer_;
            slot = cachedSlot;
        } else if (const auto it = tagBufIds_.find(key); it != tagBufIds_.end()) {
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
    if (out && umaTextureResolverEpoch_.load(std::memory_order_acquire) == lockedOwnerEpoch) {
        srv_backing::TagBufferOwnerCache::Instance().Publish(this, lockedOwnerEpoch, curEpoch, out.Get());
    }
    if (curTagBuf && slot != 0u && cachedSlot == 0u) {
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

HRESULT ScarlettSrvBackingResolver::DecodeBufferSrv(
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

    DXGI_FORMAT viewFmt = srv_backing::TranslateScarlettSrvFormat(rawViewFmt);
    UINT elemBytes = 0u;
    UINT effectiveStride = 0u;
    D3D12_BUFFER_SRV_FLAGS effectiveFlags = D3D12_BUFFER_SRV_FLAG_NONE;
    constexpr UINT kStridedTypedFlag = 0x2u;
    const bool isRaw = (flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0u;
    const bool hasStridedFlag = (static_cast<UINT>(flags) & kStridedTypedFlag) != 0u;
    if (isRaw && hasStridedFlag) {
        return E_INVALIDARG;
    }
    const bool isStridedTyped =
        hasStridedFlag && !isRaw && (viewFmt != DXGI_FORMAT_UNKNOWN);
    if (!isStridedTyped && !numElements) {
        return E_INVALIDARG;
    }
    UINT64 effectiveFirstElement = firstElement;
    UINT effectiveNumElements = numElements;

    if (isRaw) {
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
        if (srv_backing::IsTypelessFormat(viewFmt)) {
            viewFmt = srv_backing::DefaultTypedSrvForTypeless(viewFmt);
        }
        elemBytes = srv_backing::TypedBufferElementBytes(viewFmt);
        if (!elemBytes || !SupportsTypedBufferSrv(viewFmt)) {
            return E_NOTIMPL;
        }
        if (isStridedTyped) {
            // GDKX 261000 D3D12XBOX_BUFFER_SRV_FLAG_STRIDED_TYPED (0x2):
            // NumElements is a byte offset (may be 0); only exact-stride aligned views map directly.
            const UINT strideBytes = (stride != 0u) ? stride : elemBytes;
            if (strideBytes != elemBytes) {
                return E_NOTIMPL;
            }
            const UINT64 byteOffset = static_cast<UINT64>(numElements);
            if (firstElement > UINT64_MAX / static_cast<UINT64>(elemBytes)) {
                return E_INVALIDARG;
            }
            const UINT64 elemOffBytes = firstElement * static_cast<UINT64>(elemBytes);
            if (elemOffBytes > UINT64_MAX - byteOffset) {
                return E_INVALIDARG;
            }
            const UINT64 stridedStartBytes = elemOffBytes + byteOffset;
            if ((stridedStartBytes % static_cast<UINT64>(elemBytes)) != 0ull ||
                resByteSize <= stridedStartBytes) {
                return E_NOTIMPL;
            }
            const UINT64 elemCount = (std::min)(
                (resByteSize - stridedStartBytes) / static_cast<UINT64>(elemBytes),
                static_cast<UINT64>(UINT_MAX));
            if (elemCount == 0ull) {
                return E_INVALIDARG;
            }
            effectiveFirstElement = stridedStartBytes / static_cast<UINT64>(elemBytes);
            effectiveNumElements = static_cast<UINT>(elemCount);
        } else if (stride != 0u) {
            return E_INVALIDARG;
        }
        effectiveStride = 0u;
        effectiveFlags = D3D12_BUFFER_SRV_FLAG_NONE;
    }

    if (effectiveFirstElement > UINT64_MAX - static_cast<UINT64>(effectiveNumElements)) {
        return E_INVALIDARG;
    }
    const UINT64 endElement = effectiveFirstElement + static_cast<UINT64>(effectiveNumElements);
    if (endElement > UINT64_MAX / elemBytes) {
        return E_INVALIDARG;
    }
    const UINT64 viewRequiredBytes = endElement * static_cast<UINT64>(elemBytes);
    const UINT64 neededBytes = (std::max)(resByteSize, viewRequiredBytes);
    const UINT64 viewByteSpan = static_cast<UINT64>(effectiveNumElements) * static_cast<UINT64>(elemBytes);
    const auto finishBufferSrv = [&](Microsoft::WRL::ComPtr<ID3D12Resource> res,
                                     UINT64 descFirstElem, UINT descNumElems, UINT metaNumElems,
                                     UINT64 resolvedOffset, bool isFallback,
                                     std::atomic<UINT64>& counter) noexcept -> HRESULT {
        out.resource = std::move(res);
        out.useDefaultDesc = false;
        out.desc.Format = viewFmt;
        out.desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        out.desc.Shader4ComponentMapping = mapping;
        out.desc.Buffer = {descFirstElem, descNumElems, effectiveStride, effectiveFlags};
        srv_backing::SetDecodedBufferMeta(
            outBufMeta, titleAddr, resByteSize, effectiveFirstElement, metaNumElems,
            effectiveStride, effectiveFlags, resolvedOffset, isFallback);
        const auto& hint = srv_backing::ThreadLocalBufferPrePeekHint();
        if (hint.outResourceIsNativeUnwrapped) {
            *hint.outResourceIsNativeUnwrapped = true;
        }
        counter.fetch_add(1u, std::memory_order_relaxed);
        return S_OK;
    };

    // 1) Try registered native BUFFER at exact base or element-aligned enclosing offset.
    auto& xray = srv_backing::GetPendDecXrayCounters();
    const bool xrayOn = xray.enabled.load(std::memory_order_relaxed);
    const INT64 tBufReg0 = xrayOn ? srv_backing::QueryPendDecQpcNow() : 0LL;
    const auto recordBufRegXray = [&]() noexcept {
        if (xrayOn) {
            const INT64 dt = srv_backing::QueryPendDecQpcNow() - tBufReg0;
            xray.bufRegCnt.fetch_add(1ull, std::memory_order_relaxed);
            if (dt > 0LL) xray.bufRegTicks.fetch_add(static_cast<UINT64>(dt), std::memory_order_relaxed);
        }
    };
    const auto& prePeekHint = srv_backing::ThreadLocalBufferPrePeekHint();
    const bool hasMatchingPrePeek = prePeekHint.active && prePeekHint.titleAddr == titleAddr;
    UINT64 cachedBaseAliasAddr = hasMatchingPrePeek ? prePeekHint.aliasedAddr : 0ull;
    if (registry_ && !(hasMatchingPrePeek && !prePeekHint.peekHit)) {
        ScarlettResourceAddressRegistry::ResolvedEntry resolved{};
        ScarlettResourceAddressRegistry::SpanMetadata peekMeta{};
        UINT64 lookupBufAddr = titleAddr;
        bool peekHit = false;
        if (hasMatchingPrePeek && prePeekHint.peekHit) {
            peekHit = true;
            lookupBufAddr = prePeekHint.lookupAddr;
            peekMeta.hasNative = prePeekHint.hasNative;
        } else {
            peekHit = registry_->TryPeekAnyMetadata(titleAddr, peekMeta, D3D12_RESOURCE_DIMENSION_BUFFER);
            if (!peekHit) {
                const UINT64 aliasedAddr = srv_backing::TranslateScarlettUmaAliasCached(titleAddr);
                cachedBaseAliasAddr = aliasedAddr;
                if (aliasedAddr != 0ull && aliasedAddr != titleAddr &&
                    registry_->TryPeekAnyMetadata(aliasedAddr, peekMeta, D3D12_RESOURCE_DIMENSION_BUFFER)) {
                    lookupBufAddr = aliasedAddr;
                    peekHit = true;
                }
            }
        }
        bool resolvedHit = false;
        if (peekHit) {
            ScarlettResourceAddressRegistry::ResolveOptions resolveOpts{};
            resolveOpts.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            resolveOpts.includeProxy = !peekMeta.hasNative;
            resolveOpts.includeNative = true;
            resolvedHit = registry_->ResolveAny(lookupBufAddr, resolved, resolveOpts);
            if (resolvedHit && !resolved.native && !resolved.proxy && !resolveOpts.includeProxy) {
                resolveOpts.includeProxy = true;
                resolvedHit = registry_->ResolveAny(lookupBufAddr, resolved, resolveOpts);
            }
            if (!resolvedHit && lookupBufAddr == titleAddr) {
                const UINT64 aliasedAddr = cachedBaseAliasAddr ? cachedBaseAliasAddr : srv_backing::TranslateScarlettUmaAliasCached(titleAddr);
                if (aliasedAddr != 0ull && aliasedAddr != titleAddr) {
                    resolvedHit = registry_->ResolveAny(aliasedAddr, resolved, resolveOpts);
                }
            }
        }
        if (resolvedHit) {
            if (resolved.isProjectedBuffer) {
                srv_backing::BufferProjectionWindow window{};
                const UINT64 localStart = effectiveFirstElement * elemBytes;
                if (!resolved.native || resolved.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
                    (resolved.desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0 ||
                    !srv_backing::ResolveBufferProjectionWindow(
                        resolved.offset, resolved.backingBytes, resolved.nativeBaseOffset, resolved.desc.Width, window) ||
                    localStart >= window.remainingBytes || localStart > UINT64_MAX - titleAddr) {
                    return E_INVALIDARG;
                }
                const UINT64 nativeStart = window.nativeOffset + localStart;
                const UINT64 count = (std::min)(UINT64{effectiveNumElements},
                    (window.remainingBytes - localStart) / elemBytes);
                if (!count || (!isStridedTyped && count != effectiveNumElements)) return E_INVALIDARG;
                D3D12_HEAP_TYPE heapType = D3D12_HEAP_TYPE_DEFAULT;
                if ((nativeStart % elemBytes) != 0ull || (isRaw && (nativeStart & 15ull) != 0ull) ||
                    (srv_backing::TryGetCachedBufferHeapType(
                         resolved.native.Get(), registry_->BufferMutationEpoch(), heapType) &&
                     heapType == D3D12_HEAP_TYPE_READBACK)) {
                    return DXGI_ERROR_UNSUPPORTED;
                }
                if (prePeekHint.outDecodedFromRegistry) *prePeekHint.outDecodedFromRegistry = true;
                recordBufRegXray();
                const HRESULT hr = finishBufferSrv(
                    std::move(resolved.native), nativeStart / elemBytes, static_cast<UINT>(count),
                    static_cast<UINT>(count), resolved.offset, false,
                    resolved.exactBase ? bufExact_ : bufInterval_);
                if (outBufMeta) {
                    outBufMeta->projectedTitleVa = titleAddr + localStart;
                    outBufMeta->projectionToken = resolved.token;
                }
                return hr;
            }
            if (resolved.native) {
                if (resolved.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                    !(resolved.desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) &&
                    resolved.offset <= resolved.desc.Width &&
                    viewRequiredBytes <= resolved.desc.Width - resolved.offset) {
                    D3D12_HEAP_TYPE heapType = D3D12_HEAP_TYPE_DEFAULT;
                    const bool gotHeapProps = srv_backing::TryGetCachedBufferHeapType(
                        resolved.native.Get(), registry_->BufferMutationEpoch(), heapType);
                    const bool isReadbackHeap = gotHeapProps && heapType == D3D12_HEAP_TYPE_READBACK;
                    if (!isReadbackHeap) {
                        if ((resolved.offset % elemBytes) == 0ull) {
                            // Always keep views on their registered native buffer: uma_buffer_refresh
                            // syncs CPU title writes into DEFAULT buffers and GPU UAV writes stay visible.
                            if (prePeekHint.outDecodedFromRegistry) {
                                *prePeekHint.outDecodedFromRegistry = true;
                            }
                            recordBufRegXray();
                            return finishBufferSrv(
                                std::move(resolved.native),
                                effectiveFirstElement + (resolved.offset / elemBytes),
                                effectiveNumElements, effectiveNumElements, resolved.offset, false,
                                resolved.exactBase ? bufExact_ : bufInterval_);
                        }
                        // Unaligned offset into a registered DEFAULT/UPLOAD buffer (including 12-byte
                        // RGB32 typed vertex/geometry streams at 16-byte-aligned ring offsets, +8B raw
                        // views, and structured tables): emit a 4-byte-aligned RAW SRV on the live
                        // native buffer so DecodePendingRawSrvSnapshot routes it through a live GPU
                        // unaligned-raw shadow copy rather than falling back to stale UmaBufferSlabPool.
                        const UINT64 totalOffBytes =
                            resolved.offset + effectiveFirstElement * elemBytes;
                        const UINT64 viewSpanBytes =
                            static_cast<UINT64>(effectiveNumElements) * elemBytes;
                        if (((totalOffBytes & 3ull) == 0ull) &&
                            ((viewSpanBytes & 3ull) == 0ull) &&
                            viewSpanBytes > 0ull &&
                            (viewSpanBytes / 4ull) <= static_cast<UINT64>(UINT_MAX)) {
                            if (prePeekHint.outDecodedFromRegistry) {
                                *prePeekHint.outDecodedFromRegistry = true;
                            }
                            if (prePeekHint.outResourceIsNativeUnwrapped) {
                                *prePeekHint.outResourceIsNativeUnwrapped = true;
                            }
                            out.resource = std::move(resolved.native);
                            out.useDefaultDesc = false;
                            out.desc = {};
                            out.desc.Format = DXGI_FORMAT_R32_TYPELESS;
                            out.desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                            out.desc.Shader4ComponentMapping = mapping;
                            out.desc.Buffer.FirstElement = totalOffBytes / 4ull;
                            out.desc.Buffer.NumElements = static_cast<UINT>(viewSpanBytes / 4ull);
                            out.desc.Buffer.StructureByteStride = 0u;
                            out.desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                            srv_backing::SetDecodedBufferMeta(
                                outBufMeta, titleAddr, resByteSize, effectiveFirstElement,
                                effectiveNumElements, effectiveStride, effectiveFlags,
                                resolved.offset, false);
                            (resolved.exactBase ? bufExact_ : bufInterval_).fetch_add(1u, std::memory_order_relaxed);
                            recordBufRegXray();
                            return S_OK;
                        }
                    }
                }
            } else if (resolved.proxy &&
                       resolved.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                if (auto sr = ScarlettResource::AcquireFromResource(resolved.proxy.Get())) {
                    // Materialize GPU/UAV-flagged, GPU-written, or non-CPU-readable lazy
                    // buffers directly (both element-aligned and 4-byte-aligned unaligned
                    // views, matching the native branch above); purely CPU-written lazy UMA
                    // buffers fall through to UmaBufferSlabPool / GetOrCreateUploadBuffer.
                    const D3D12_RESOURCE_DESC planned = sr->PlannedNativeDesc();
                    const D3D12_RESOURCE_DESC origDesc = sr->ScarlettDesc();
                    const bool boundsEligible =
                        !(planned.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) &&
                        resolved.offset <= planned.Width &&
                        viewRequiredBytes <= planned.Width - resolved.offset;
                    const bool offsetAligned = ((resolved.offset % elemBytes) == 0ull);
                    const UINT64 totalOffBytes =
                        resolved.offset + effectiveFirstElement * elemBytes;
                    const UINT64 viewSpanBytes =
                        static_cast<UINT64>(effectiveNumElements) * elemBytes;
                    const bool canUnalignedRawShadow =
                        !offsetAligned &&
                        ((totalOffBytes & 3ull) == 0ull) &&
                        ((viewSpanBytes & 3ull) == 0ull) &&
                        viewSpanBytes > 0ull &&
                        (viewSpanBytes / 4ull) <= static_cast<UINT64>(UINT_MAX);
                    if (boundsEligible && (offsetAligned || canUnalignedRawShadow)) {
                        ID3D12Resource* existingNat = sr->NativeResourceIfMaterialized();
                        bool gpuWrittenOrUnreadable =
                            ((origDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) ||
                            (existingNat != nullptr &&
                             GpuWrittenResourceTracker::Instance().QueryWriteEpoch(existingNat) != 0ull);
                        if (!gpuWrittenOrUnreadable) {
                            UINT64 unusedVa = 0ull;
                            bool cpuReadable = false;
                            srv_backing::ResolveUmaProbeAddressWithAlias(titleAddr, 1u, unusedVa, cpuReadable);
                            gpuWrittenOrUnreadable = !cpuReadable;
                        }
                        if (gpuWrittenOrUnreadable) {
                            if (ID3D12Resource* nat = existingNat ? existingNat : sr->EnsureNative()) {
                                const D3D12_RESOURCE_DESC natDesc = nat->GetDesc();
                                if (natDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                                    !(natDesc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) &&
                                    resolved.offset <= natDesc.Width &&
                                    viewRequiredBytes <= natDesc.Width - resolved.offset) {
                                    if (offsetAligned) {
                                        if (prePeekHint.outDecodedFromRegistry) {
                                            *prePeekHint.outDecodedFromRegistry = true;
                                        }
                                        recordBufRegXray();
                                        return finishBufferSrv(
                                            nat,
                                            effectiveFirstElement + (resolved.offset / elemBytes),
                                            effectiveNumElements, effectiveNumElements, resolved.offset, false,
                                            resolved.exactBase ? bufExact_ : bufInterval_);
                                    }
                                    if (canUnalignedRawShadow) {
                                        if (prePeekHint.outDecodedFromRegistry) {
                                            *prePeekHint.outDecodedFromRegistry = true;
                                        }
                                        if (prePeekHint.outResourceIsNativeUnwrapped) {
                                            *prePeekHint.outResourceIsNativeUnwrapped = true;
                                        }
                                        out.resource = nat;
                                        out.useDefaultDesc = false;
                                        out.desc = {};
                                        out.desc.Format = DXGI_FORMAT_R32_TYPELESS;
                                        out.desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                                        out.desc.Shader4ComponentMapping = mapping;
                                        out.desc.Buffer.FirstElement = totalOffBytes / 4ull;
                                        out.desc.Buffer.NumElements = static_cast<UINT>(viewSpanBytes / 4ull);
                                        out.desc.Buffer.StructureByteStride = 0u;
                                        out.desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                                        srv_backing::SetDecodedBufferMeta(
                                            outBufMeta, titleAddr, resByteSize, effectiveFirstElement,
                                            effectiveNumElements, effectiveStride, effectiveFlags,
                                            resolved.offset, false);
                                        (resolved.exactBase ? bufExact_ : bufInterval_).fetch_add(1u, std::memory_order_relaxed);
                                        recordBufRegXray();
                                        return S_OK;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    const auto& trustedOpts = srv_backing::ThreadLocalTrustedDecodeBuffers();
    const bool allowUmaBufferSlab = trustedOpts.allowUmaBufferSlab;
    const auto tryTaggedBuffer = [&]() noexcept {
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
            effectiveFirstElement,
            effectiveNumElements,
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
        srv_backing::SetDecodedBufferMeta(
            outBufMeta, titleAddr, resByteSize, effectiveFirstElement, effectiveNumElements,
            effectiveStride, effectiveFlags, 0ull, true);
        if (prePeekHint.outResourceIsNativeUnwrapped) {
            *prePeekHint.outResourceIsNativeUnwrapped = true;
        }
        return true;
    };

    // 2a) Fast persistently-mapped slab pool path for TranslatedOnlyMode UMA buffer SRVs
    //     (<= 4 MiB view span): windows strictly to [firstElement, firstElement + numElements)
    //     and suballocates from 16 MiB UPLOAD slabs with 64-way sharded digest dedup,
    //     eliminating per-buffer CreateCommittedResource and 128 MiB umaBuffers_ thrashing.
    bool slabSpanProbedUnreadable = false;
    bool slabBaseProbedUnreadable = false;
    if (allowUmaBufferSlab &&
        viewByteSpan > 0ull && viewByteSpan <= srv_backing::UmaBufferSlabPool::kMaxSlabBufferBytes) {
        const UINT64 viewStartBytes = effectiveFirstElement * static_cast<UINT64>(elemBytes);
        if (viewStartBytes <= UINT64_MAX - titleAddr) {
            const UINT64 rawWindowAddr = titleAddr + viewStartBytes;
            UINT effectiveNumElems = effectiveNumElements;
            UINT64 sliceBytes = 0ull;
            UINT64 cpuWindowAddr = 0ull;
            const UINT64 preWindowAlias = (viewStartBytes == 0ull) ? cachedBaseAliasAddr : 0ull;
            const INT64 tProbe0 = xrayOn ? srv_backing::QueryPendDecQpcNow() : 0LL;
            const bool spanProbedOk = srv_backing::ProbeWindowedUmaBufferSpan(
                rawWindowAddr, elemBytes, 0ull,
                effectiveNumElems, sliceBytes, cpuWindowAddr, preWindowAlias);
            if (xrayOn) {
                const INT64 dt = srv_backing::QueryPendDecQpcNow() - tProbe0;
                xray.bufProbeCnt.fetch_add(1ull, std::memory_order_relaxed);
                if (dt > 0LL) xray.bufProbeTicks.fetch_add(static_cast<UINT64>(dt), std::memory_order_relaxed);
            }
            if (spanProbedOk) {
                Microsoft::WRL::ComPtr<ID3D12Resource> slabBuf;
                UINT64 slabFirstElem = 0ull;
                const UINT64 slabOwnerEpoch = umaTextureResolverEpoch_.load(std::memory_order_acquire);
                static const srv_backing::UmaBufferSlabPool::QueryEvictFn queryEvict =
                    [](const void* ownerPtr, TextureEvictionFn& outFn, void*& outCtx) noexcept {
                        outFn = nullptr;
                        outCtx = nullptr;
                        if (!ownerPtr) {
                            return;
                        }
                        const auto* resolver = static_cast<const ScarlettSrvBackingResolver*>(ownerPtr);
                        std::lock_guard<std::mutex> lock(resolver->mutex_);
                        outFn = resolver->textureEvictionFn_;
                        outCtx = resolver->textureEvictionCtx_;
                    };
                static const srv_backing::UmaBufferSlabPool::QueryLiveCountsFn queryLiveCounts =
                    [](const void* ownerPtr, LiveNativeViewCountsFn& outFn, void*& outCtx) noexcept {
                        outFn = nullptr;
                        outCtx = nullptr;
                        if (!ownerPtr) {
                            return;
                        }
                        const auto* resolver = static_cast<const ScarlettSrvBackingResolver*>(ownerPtr);
                        std::lock_guard<std::mutex> lock(resolver->mutex_);
                        outFn = resolver->liveNativeViewCountsFn_;
                        outCtx = resolver->liveNativeViewCountsCtx_;
                    };
                if (effectiveNumElems > 0u && sliceBytes > 0ull &&
                    srv_backing::UmaBufferSlabPool::Instance().Acquire(
                        this, device_.Get(), slabOwnerEpoch, queryEvict, queryLiveCounts,
                        cpuWindowAddr, sliceBytes, elemBytes, effectiveFlags, slabBuf, slabFirstElem) &&
                    slabBuf) {
                    return finishBufferSrv(
                        std::move(slabBuf), slabFirstElem, effectiveNumElems, effectiveNumElems,
                        0ull, false, bufUmaUpload_);
                }
            } else {
                slabSpanProbedUnreadable = true;
                slabBaseProbedUnreadable = (viewStartBytes == 0ull);
            }
        }
    }

    // 2) Upload committed UMA CPU memory into a cached Desktop UPLOAD buffer (with
    //    view-range windowing when the enclosing title buffer exceeds kMaxSingleUmaBufferBytes).
    // Native SRV decoding can also refer to a small view of a large UMA pool.
    // Upload the exact view first, but only if its complete element range is readable.
    // Preserve the old whole-buffer fallback for partially committed ranges.
    const bool preferWindowedUpload =
        viewByteSpan > 0ull && neededBytes > viewByteSpan &&
        neededBytes > 64ull * 1024ull;
    if (!allowUmaBufferSlab && preferWindowedUpload && neededBytes <= kMaxSingleUmaBufferBytes) {
        const UINT64 viewStartBytes = effectiveFirstElement * static_cast<UINT64>(elemBytes);
        if (viewStartBytes <= UINT64_MAX - titleAddr) {
            UINT count = effectiveNumElements;
            UINT64 sliceBytes = 0ull;
            UINT64 cpuWindowAddr = 0ull;
            if (srv_backing::ProbeWindowedUmaBufferSpan(
                    titleAddr + viewStartBytes, elemBytes, 0ull, count, sliceBytes, cpuWindowAddr) &&
                count == effectiveNumElements && sliceBytes == viewByteSpan &&
                srv_backing::QueryUmaRangeStateFastCached(cpuWindowAddr, static_cast<size_t>(sliceBytes)).readable) {
                Microsoft::WRL::ComPtr<ID3D12Resource> uploadBuf;
                if (SUCCEEDED(GetOrCreateUploadBuffer(cpuWindowAddr, sliceBytes, uploadBuf)) && uploadBuf) {
                    return finishBufferSrv(std::move(uploadBuf), 0ull, count, count, 0ull, false, bufUmaUpload_);
                }
            }
        }
    }
    if ((!preferWindowedUpload || !allowUmaBufferSlab) && neededBytes <= kMaxSingleUmaBufferBytes) {
        if (!slabBaseProbedUnreadable) {
            UINT64 cpuBaseAddr = titleAddr;
            bool readable = false;
            srv_backing::ResolveUmaProbeAddressWithAlias(titleAddr, 1u, cpuBaseAddr, readable);
            if (readable) {
                Microsoft::WRL::ComPtr<ID3D12Resource> uploadBuf;
                if (SUCCEEDED(GetOrCreateUploadBuffer(cpuBaseAddr, neededBytes, uploadBuf)) && uploadBuf) {
                    return finishBufferSrv(
                        std::move(uploadBuf), effectiveFirstElement, effectiveNumElements,
                        effectiveNumElements, 0ull, false, bufUmaUpload_);
                }
            }
        }
    } else if (!slabSpanProbedUnreadable) {
        // Large enclosing UMA ring/pool buffer (> kMaxSingleUmaBufferBytes) or bypassed
        // sub-view inside a large DEFAULT buffer: window the upload strictly around
        // [firstElement, firstElement + numElements) with FirstElement = 0.
        const UINT64 viewStartBytes = effectiveFirstElement * static_cast<UINT64>(elemBytes);
        if (viewStartBytes <= UINT64_MAX - titleAddr) {
            const UINT64 rawWindowAddr = titleAddr + viewStartBytes;
            const UINT64 maxSliceElems = kMaxSingleUmaBufferBytes / static_cast<UINT64>(elemBytes);
            UINT effectiveNumElems = (static_cast<UINT64>(effectiveNumElements) <= maxSliceElems)
                ? effectiveNumElements
                : static_cast<UINT>(maxSliceElems);
            UINT64 sliceBytes = 0ull;
            UINT64 cpuWindowAddr = 0ull;
            if (srv_backing::ProbeWindowedUmaBufferSpan(
                    rawWindowAddr, elemBytes, 0ull,
                    effectiveNumElems, sliceBytes, cpuWindowAddr) &&
                sliceBytes <= kMaxSingleUmaBufferBytes) {
                Microsoft::WRL::ComPtr<ID3D12Resource> uploadBuf;
                if (SUCCEEDED(GetOrCreateUploadBuffer(cpuWindowAddr, sliceBytes, uploadBuf)) && uploadBuf) {
                    return finishBufferSrv(
                        std::move(uploadBuf), 0ull, effectiveNumElems, effectiveNumElems,
                        0ull, false, bufUmaUpload_);
                }
            }
        }
    }

    // 3) Shared tag buffer for UMA aliases that cannot be uploaded.
    const INT64 tBufTag0 = xrayOn ? srv_backing::QueryPendDecQpcNow() : 0LL;
    if (tryTaggedBuffer()) {
        if (xrayOn) {
            const INT64 dt = srv_backing::QueryPendDecQpcNow() - tBufTag0;
            xray.bufTagCnt.fetch_add(1ull, std::memory_order_relaxed);
            if (dt > 0LL) xray.bufTagTicks.fetch_add(static_cast<UINT64>(dt), std::memory_order_relaxed);
        }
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
    return finishBufferSrv(
        std::move(fallback), 0ull, (std::min)(effectiveNumElements, maxElems),
        effectiveNumElements, 0ull, true, bufFallback_);
}

HRESULT ScarlettSrvBackingResolver::DecodeTextureSrv(
    const std::byte* resBuf, SIZE_T resRead, const std::byte* viewBuf,
    DXGI_FORMAT rawViewFmt, D3D12_SRV_DIMENSION reqViewDim, UINT mapping,
    UINT64 titleAddr, ScarlettDescriptorBridge::NativeSrv& out,
    DeferredUmaTextureDesc* outDeferredTex) noexcept
{
    using namespace view_reconcile_detail;

    const D3D12_RESOURCE_DIMENSION expectedDim = srv_backing::ExpectedResourceDim(reqViewDim);
    if (expectedDim == D3D12_RESOURCE_DIMENSION_UNKNOWN) {
        return E_NOTIMPL;
    }
    const DXGI_FORMAT titleResFmt = resRead >= 0x24
        ? srv_backing::TranslateScarlettSrvFormat(static_cast<DXGI_FORMAT>(srv_backing::ReadU32(resBuf, 0x20)))
        : DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT desiredFmt = srv_backing::TranslateScarlettSrvFormat(rawViewFmt);
    if (desiredFmt == DXGI_FORMAT_UNKNOWN) {
        desiredFmt = titleResFmt;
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
    const UINT64 reqResWidth = (resRead >= 0x18) ? srv_backing::ReadU64(resBuf, 0x10) : 0ull;
    const UINT reqResHeight = (resRead >= 0x1C) ? srv_backing::ReadU32(resBuf, 0x18) : 0u;
    const UINT reqResDepthOrArray = (resRead >= 0x1E) ? static_cast<UINT>(srv_backing::ReadU16(resBuf, 0x1C)) : 1u;
    const UINT16 reqResMips = (resRead >= 0x20) ? srv_backing::ReadU16(resBuf, 0x1E) : 0u;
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
    bool needsTypedHdrFallback = false;
    constexpr D3D12_RESOURCE_FLAGS kRtDsUavFlags =
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const auto& texPrePeekHint = srv_backing::ThreadLocalBufferPrePeekHint();
    const auto noteNativeTextureOutput = [&](bool alreadyReconciled) noexcept {
        if (texPrePeekHint.outResourceIsNativeUnwrapped) {
            *texPrePeekHint.outResourceIsNativeUnwrapped = true;
        }
        if (alreadyReconciled && texPrePeekHint.outSrvAlreadyReconciled) {
            *texPrePeekHint.outSrvAlreadyReconciled = true;
        }
    };

    // 1) Exact-base match in ScarlettResourceAddressRegistry ONLY (never interval-alias textures).
    auto& xray = srv_backing::GetPendDecXrayCounters();
    const bool xrayOn = xray.enabled.load(std::memory_order_relaxed);
    const INT64 tTexReg0 = xrayOn ? srv_backing::QueryPendDecQpcNow() : 0LL;
    const auto recordTexRegXray = [&]() noexcept {
        if (xrayOn) {
            const INT64 dt = srv_backing::QueryPendDecQpcNow() - tTexReg0;
            xray.texRegCnt.fetch_add(1ull, std::memory_order_relaxed);
            if (dt > 0LL) xray.texRegTicks.fetch_add(static_cast<UINT64>(dt), std::memory_order_relaxed);
        }
    };
    if (registry_) {
        ScarlettResourceAddressRegistry::ResolvedEntry resolved{};
        ScarlettResourceAddressRegistry::SpanMetadata peekMeta{};
        UINT64 lookupTexAddr = titleAddr;
        UINT64 cachedAliasAddr = UINT64_MAX;
        const auto getAliasAddr = [&]() noexcept -> UINT64 {
            if (cachedAliasAddr == UINT64_MAX) {
                cachedAliasAddr = srv_backing::TranslateScarlettUmaAliasCached(titleAddr);
            }
            return cachedAliasAddr;
        };
        bool texPeekHit = registry_->TryPeekAnyMetadata(titleAddr, peekMeta, expectedDim);
        const bool primaryExactDim =
            (texPeekHit && peekMeta.exactBase && peekMeta.desc.Dimension == expectedDim);
        if (!primaryExactDim) {
            const UINT64 aliasedAddr = getAliasAddr();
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
        const bool hasExactDimPeek =
            (texPeekHit && peekMeta.exactBase && peekMeta.desc.Dimension == expectedDim);
        bool texResolvedHit = false;
        if (hasExactDimPeek) {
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
                const UINT64 aliasedAddr = getAliasAddr();
                if (aliasedAddr != 0ull && aliasedAddr != titleAddr) {
                    texResolvedHit = registry_->ResolveAny(aliasedAddr, resolved, texOpts);
                }
            }
        }
        // If a placed CPU-side texture (Flags=0, e.g. R9G9B9E5) shares its exact base
        // address with a live GPU-written RT/UAV target of identical geometry (e.g. R32_UINT
        // packed diffuse light / sky), prefer the live GPU target so cross-format aliasing
        // copies from VRAM instead of uploading zeroed title RAM.
        const bool resolvedIsTitleGpuTarget =
            texResolvedHit && resolved.exactBase &&
            (((resolved.scarlettDesc.Flags & kRtDsUavFlags) != 0) ||
             (resolved.native != nullptr &&
              GpuWrittenResourceTracker::Instance().IsRangeWritten(
                  resolved.native.Get(), 0ull, UINT64_MAX)));
        const bool isMsaaOrDepthSrv =
            reqViewDim == D3D12_SRV_DIMENSION_TEXTURE2DMS ||
            reqViewDim == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY ||
            srv_backing::IsPlanarDepthStencilSrvFormat(desiredFmt) ||
            srv_backing::IsDepthOrStencilResourceFormat(desiredFmt);
        if (hasExactDimPeek && !resolvedIsTitleGpuTarget && !isMsaaOrDepthSrv &&
            reqResWidth > 0ull && reqResHeight > 0u) {
            ScarlettResourceAddressRegistry::ResolvedEntry gpuTarget{};
            bool foundGpuTarget = registry_->ResolveExactBaseGpuTarget(
                lookupTexAddr, expectedDim, reqResWidth, reqResHeight,
                static_cast<UINT16>(reqResDepthOrArray), reqResMips, gpuTarget);
            if (!foundGpuTarget && lookupTexAddr == titleAddr) {
                const UINT64 aliasedAddr = getAliasAddr();
                if (aliasedAddr != 0ull && aliasedAddr != titleAddr) {
                    foundGpuTarget = registry_->ResolveExactBaseGpuTarget(
                        aliasedAddr, expectedDim, reqResWidth, reqResHeight,
                        static_cast<UINT16>(reqResDepthOrArray), reqResMips, gpuTarget);
                }
            }
            if (foundGpuTarget &&
                gpuTarget.desc.SampleDesc.Count <= 1u &&
                !srv_backing::IsDepthOrStencilResourceFormat(gpuTarget.desc.Format)) {
                const DXGI_FORMAT gpuTitleFmt =
                    srv_backing::TranslateScarlettSrvFormat(gpuTarget.scarlettDesc.Format);
                const bool gpuTargetCastable =
                    (gpuTarget.native && IsResourcePackedHdrCastable(gpuTarget.native.Get())) ||
                    (!gpuTarget.native && gpuTarget.proxy &&
                     ScarlettResource::IsResourceOrProxyPackedHdrCastable(gpuTarget.proxy.Get()));
                const bool canDirectCastGpuTarget =
                    gpuTargetCastable && CanCopyPackedHdrSrv(gpuTarget.desc);
                const PackedHdrSrvMode hdrMode = ClassifyPackedHdrSrv(
                    gpuTarget.desc.Format, gpuTitleFmt, desiredFmt, canDirectCastGpuTarget);
                const bool directlyCompatible =
                    hdrMode == PackedHdrSrvMode::DirectCast ||
                    hdrMode == PackedHdrSrvMode::ColorStandIn ||
                    (hdrMode == PackedHdrSrvMode::Default &&
                     srv_backing::ReconcileTextureSrvFormat(gpuTarget.desc.Format, desiredFmt) == desiredFmt);
                const bool validAliasTwin =
                    hdrMode == PackedHdrSrvMode::BitCopy ||
                    (hdrMode == PackedHdrSrvMode::Default &&
                     srv_backing::NeedsCrossFormatGpuAliasTwin(
                        gpuTarget.desc.Format, desiredFmt,
                        gpuTarget.scarlettDesc.Format, gpuTarget.desc.SampleDesc.Count,
                        /*isGpuWrittenTarget=*/true));
                const bool unavailableTitleAlias = hdrMode == PackedHdrSrvMode::Unsupported &&
                    gpuTitleFmt == DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
                if (directlyCompatible || validAliasTwin || unavailableTitleAlias) {
                    resolved = std::move(gpuTarget);
                    texResolvedHit = true;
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
            if (canBindResolved) {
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
                const DXGI_FORMAT originalFmt =
                    srv_backing::TranslateScarlettSrvFormat(resolved.scarlettDesc.Format);
                const bool resolvedCastable =
                    (resolved.native && IsResourcePackedHdrCastable(resolved.native.Get())) ||
                    (!resolved.native && resolved.proxy &&
                     ScarlettResource::IsResourceOrProxyPackedHdrCastable(resolved.proxy.Get()));
                const bool canDirectCastResolved =
                    resolvedCastable && CanCopyPackedHdrSrv(resolved.desc);
                const PackedHdrSrvMode hdrMode =
                    ClassifyPackedHdrSrv(resolved.desc.Format, originalFmt, desiredFmt, canDirectCastResolved);
                needsTypedHdrFallback = hdrMode != PackedHdrSrvMode::Default;
                const bool matchesGeometry =
                    (reqResWidth == 0ull || resolved.desc.Width == reqResWidth) &&
                    (reqResHeight == 0u || resolved.desc.Height == reqResHeight) &&
                    (reqResDepthOrArray == 0u || resolved.desc.DepthOrArraySize == reqResDepthOrArray) &&
                    (reqResMips == 0u || resolved.desc.MipLevels >= reqResMips);
                const bool canCopyPackedHdr = hdrMode == PackedHdrSrvMode::BitCopy &&
                    matchesGeometry && !isMsaaOrDepthSrv && CanCopyPackedHdrSrv(resolved.desc);
                const bool canCopyOtherAlias = hdrMode == PackedHdrSrvMode::Default &&
                    !(resolved.desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) &&
                    srv_backing::NeedsCrossFormatGpuAliasTwin(
                        resolved.desc.Format, desiredFmt, resolved.scarlettDesc.Format,
                        resolved.desc.SampleDesc.Count, isGpuWrittenTarget);
                if (device_ &&
                    isGpuWrittenTarget &&
                    (canCopyPackedHdr || canCopyOtherAlias) &&
                    SupportsTextureSrv(expectedDim, desiredFmt)) {
                    ID3D12Resource* srcNativeForTwin = resolved.native.Get();
                    if (!srcNativeForTwin && resolved.proxy && isTitleGpuTarget) {
                        if (auto* sr = ScarlettResource::TryFromResource(resolved.proxy.Get())) {
                            srcNativeForTwin = sr->EnsureNative();
                        }
                    }
                    if (srcNativeForTwin) {
                        const D3D12_RESOURCE_DESC srcNativeDesc = srcNativeForTwin->GetDesc();
                        Microsoft::WRL::ComPtr<ID3D12Resource> twinRes;
                        D3D12_RESOURCE_DESC twinDesc{};
                        const bool actualDirectCast =
                            IsResourcePackedHdrCastable(srcNativeForTwin) &&
                            CanCopyPackedHdrSrv(srcNativeDesc);
                        const PackedHdrSrvMode actualMode =
                            ClassifyPackedHdrSrv(srcNativeDesc.Format, originalFmt, desiredFmt, actualDirectCast);
                        if (actualMode == PackedHdrSrvMode::DirectCast && matchesGeometry) {
                            srv_backing::BuildTextureSrvDesc(
                                srcNativeDesc, desiredFmt, reqViewDim, mapping,
                                reqMostDetailedMip, reqMipLevels, reqField18, reqField1C, viewBuf, out.desc);
                            out.resource = srcNativeForTwin;
                            out.useDefaultDesc = false;
                            noteNativeTextureOutput(/*alreadyReconciled=*/true);
                            texExact_.fetch_add(1u, std::memory_order_relaxed);
                            recordTexRegXray();
                            return S_OK;
                        }
                        const bool canCopyActual = canCopyPackedHdr
                            ? (actualMode == PackedHdrSrvMode::BitCopy && CanCopyPackedHdrSrv(srcNativeDesc))
                            : (actualMode == PackedHdrSrvMode::Default &&
                               srv_backing::NeedsCrossFormatGpuAliasTwin(
                                   srcNativeDesc.Format, desiredFmt, resolved.scarlettDesc.Format,
                                   srcNativeDesc.SampleDesc.Count, isGpuWrittenTarget));
                        if (canCopyActual && srv_backing::CrossFormatAliasTwinRegistry::Instance().GetOrCreateTwin(
                                device_.Get(), srcNativeForTwin, srcNativeDesc, desiredFmt, twinRes, twinDesc)) {
                            srv_backing::BuildTextureSrvDesc(
                                twinDesc, desiredFmt, reqViewDim, mapping,
                                reqMostDetailedMip, reqMipLevels, reqField18, reqField1C, viewBuf, out.desc);
                            out.resource = std::move(twinRes);
                            out.useDefaultDesc = false;
                            noteNativeTextureOutput(/*alreadyReconciled=*/true);
                            texExact_.fetch_add(1u, std::memory_order_relaxed);
                            recordTexRegXray();
                            return S_OK;
                        }
                    }
                }
                // Keep packed HDR's requested view type if a bit-copy or color stand-in is unavailable.
                if (hdrMode == PackedHdrSrvMode::Default ||
                    ((hdrMode == PackedHdrSrvMode::DirectCast ||
                      hdrMode == PackedHdrSrvMode::ColorStandIn) && matchesGeometry)) {
                    const bool isStandIn = hdrMode == PackedHdrSrvMode::ColorStandIn;
                    const bool isDirectCast = hdrMode == PackedHdrSrvMode::DirectCast;
                    const DXGI_FORMAT finalFmt = isStandIn
                        ? ResolveRgb9e5StandInResourceFormat(resolved.desc.Format)
                        : (isDirectCast
                            ? desiredFmt
                            : srv_backing::ReconcileTextureSrvFormat(resolved.desc.Format, desiredFmt));
                    if (!(resolved.desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) &&
                        SupportsTextureSrv(expectedDim, finalFmt) &&
                        (resolved.desc.SampleDesc.Count <= 1u || SupportsMsaaTextureSrv(finalFmt))) {
                        srv_backing::BuildTextureSrvDesc(
                            resolved.desc, finalFmt, reqViewDim,
                            isStandIn ? MapRgb9e5StandInComponents(mapping) : mapping,
                            reqMostDetailedMip, reqMipLevels, reqField18, reqField1C, viewBuf, out.desc);
                        const bool resolvedIsNative = (resolved.native != nullptr);
                        out.resource = resolvedIsNative ? std::move(resolved.native) : std::move(resolved.proxy);
                        out.useDefaultDesc = false;
                        if (resolvedIsNative) {
                            const bool fastAlreadyReconciled =
                                hdrMode == PackedHdrSrvMode::Default &&
                                !isMsaaOrDepthSrv &&
                                resolved.desc.SampleDesc.Count <= 1u &&
                                finalFmt != DXGI_FORMAT_R9G9B9E5_SHAREDEXP &&
                                originalFmt != DXGI_FORMAT_R9G9B9E5_SHAREDEXP &&
                                !srv_backing::IsDepthOrStencilResourceFormat(resolved.desc.Format) &&
                                !srv_backing::IsDepthOrStencilResourceFormat(finalFmt) &&
                                !srv_backing::IsPlanarDepthStencilSrvFormat(finalFmt);
                            noteNativeTextureOutput(fastAlreadyReconciled);
                        }
                        texExact_.fetch_add(1u, std::memory_order_relaxed);
                        recordTexRegXray();
                        return S_OK;
                    }
                }
                if (isGpuWrittenTarget && hdrMode != PackedHdrSrvMode::Default) {
                    skipUmaMaterializeForActiveRtDsUav = true;
                }
            }
        }
    }

    // 2) Real committed UMA texture materialization + RDNA2 detile/upload (bounded LRU cache).
    const INT64 tTexUma0 = xrayOn ? srv_backing::QueryPendDecQpcNow() : 0LL;
    const PackedHdrSrvMode titleHdrMode = ClassifyPackedHdrSrv(titleResFmt, titleResFmt, desiredFmt);
    const bool canUploadPackedHdr =
        titleHdrMode != PackedHdrSrvMode::Unsupported &&
        (titleHdrMode != PackedHdrSrvMode::BitCopy ||
         (titleResFmt != DXGI_FORMAT_R32_TYPELESS && SupportsTextureSrv(expectedDim, desiredFmt)));
    if (!skipUmaMaterializeForActiveRtDsUav && canUploadPackedHdr &&
        TryMaterializeUmaTexture(resBuf, resRead, viewBuf, rawViewFmt, desiredFmt,
                                 reqViewDim, expectedDim, mapping, titleAddr,
                                 reqMostDetailedMip, reqMipLevels, reqField18, reqField1C,
                                 out, reqMinLodClamp, outDeferredTex)) {
        const bool isDef = (outDeferredTex && outDeferredTex->isDeferred);
        if (!isDef) {
            noteNativeTextureOutput(/*alreadyReconciled=*/true);
        }
        if (xrayOn) {
            const INT64 dt = srv_backing::QueryPendDecQpcNow() - tTexUma0;
            if (isDef) {
                xray.texDefCnt.fetch_add(1ull, std::memory_order_relaxed);
                if (dt > 0LL) xray.texDefTicks.fetch_add(static_cast<UINT64>(dt), std::memory_order_relaxed);
            } else {
                xray.texImmCnt.fetch_add(1ull, std::memory_order_relaxed);
                if (dt > 0LL) xray.texImmTicks.fetch_add(static_cast<UINT64>(dt), std::memory_order_relaxed);
            }
        }
        return S_OK;
    }

    if (needsTypedHdrFallback || titleHdrMode != PackedHdrSrvMode::Default) {
        // Keep the SRV dimension and UINT/float return type when backing is unavailable.
        const bool wantsMsaa = reqViewDim == D3D12_SRV_DIMENSION_TEXTURE2DMS ||
                               reqViewDim == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
        DXGI_FORMAT nullFmt = desiredFmt;
        bool useStandInMapping = false;
        if (nullFmt == DXGI_FORMAT_R9G9B9E5_SHAREDEXP &&
            (!SupportsTextureSrv(expectedDim, nullFmt) || wantsMsaa)) {
            const bool r11Supported = SupportsTextureSrv(expectedDim, kRgb9e5PreferredStandIn) &&
                (!wantsMsaa || SupportsMsaaTextureSrv(kRgb9e5PreferredStandIn));
            nullFmt = r11Supported ? kRgb9e5PreferredStandIn : kRgb9e5FallbackStandIn;
            useStandInMapping = true;
        }
        if (!SupportsTextureSrv(expectedDim, nullFmt) ||
            (wantsMsaa && !SupportsMsaaTextureSrv(nullFmt))) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        D3D12_RESOURCE_DESC nullShape{};
        nullShape.Dimension = expectedDim;
        nullShape.MipLevels = 1u;
        nullShape.DepthOrArraySize = 6u;
        nullShape.SampleDesc.Count = wantsMsaa ? 2u : 1u;
        srv_backing::BuildTextureSrvDesc(
            nullShape, nullFmt, reqViewDim,
            useStandInMapping ? MapRgb9e5StandInComponents(mapping) : mapping,
            0u, 1u, 0u, 1u, nullptr, out.desc);
        out.resource.Reset();
        out.useDefaultDesc = false;
        return S_OK;
    }

    // 3) Canonical shared placeholder texture (tiny VRAM, 0 Debug errors).
    const INT64 tTexPh0 = xrayOn ? srv_backing::QueryPendDecQpcNow() : 0LL;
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
    noteNativeTextureOutput(/*alreadyReconciled=*/true);
    static std::atomic<size_t> s_nextTexPlaceholderShard{0u};
    static thread_local const size_t tlTexPlaceholderShard =
        s_nextTexPlaceholderShard.fetch_add(1u, std::memory_order_relaxed) &
        (srv_backing::kFormatSupportHitShardCount - 1u);
    texPlaceholderShards_[tlTexPlaceholderShard].count.fetch_add(1u, std::memory_order_relaxed);
    if (xrayOn) {
        const INT64 dt = srv_backing::QueryPendDecQpcNow() - tTexPh0;
        xray.texPhCnt.fetch_add(1ull, std::memory_order_relaxed);
        if (dt > 0LL) xray.texPhTicks.fetch_add(static_cast<UINT64>(dt), std::memory_order_relaxed);
    }
    return S_OK;
}

} // namespace pc_compat
