#include "../scarlett_srv_backing.h"
#include "../../common/pc_compat_hash.h"
#include "../memory/scarlett_resource_pool_core.h"
#include "../memory/scarlett_sparse_buffer_pool.h"

#include <bit>
#include <cassert>
#include <new>
#include <numeric>
#include <unordered_map>

namespace pc_compat {

namespace srv_backing {

#ifdef BOXPCXS_TEST_FAULT_INJECTION
static thread_local SparsePieceRegistrationFailureForTest g_sparsePieceRegistrationFailure =
    SparsePieceRegistrationFailureForTest::None;
#endif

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
    ScarlettSrvBackingResolver::DeferredUmaTextureDesc* outDeferredTex) noexcept
{
    auto& tls = ThreadLocalTrustedDecodeBuffers();
    const TrustedDecodeLocalBuffers prev = tls;
    tls = TrustedDecodeLocalBuffers{
        resourceInfo,
        resLen,
        viewInfo,
        viewLen,
        true,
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
    UINT64 resolvedOffset) noexcept
{
    if (outBufMeta) {
        *outBufMeta = {titleAddr, resByteSize, firstElement, numElements,
                       stride, static_cast<UINT>(flags), resolvedOffset};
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

// P0-M3 Sparse Geometry Buffer Pool for TranslatedOnlyMode UMA buffer SRVs:
// - Static geometry tier: 256 MiB Reserved D3D12 buffers (SparseBufferClass::Geometry,
//   4 MiB physical chunks from CardBufferHeapPool, 256 B / congruence-aligned first-fit
//   CoalescingFreeList packing low). Physical VRAM tracks LIVE geometry bytes only,
//   ID3D12Resource* stays stable forever, ZERO live eviction, ZERO rotating slabs, ZERO spills.
// - Async upload: 32 MiB rolling UPLOAD staging ring -> batched UpdateTileMappings +
//   CopyBufferRegion on SparseCopyQueue, GPU-fence ordered ahead of title Graphics/Compute
//   queues via UmaAuxiliaryQueueWaitRegistry (zero per-piece GPU stalls).
// - Generic reclamation (zero title hooks): XMem unmap/decommit (InvalidateRanges +
//   Present MEM_FREE/MEM_RESERVE sweep) and static->mutating transitions retire pieces
//   through a frame/fence-gated resting queue -> coalesce into freeList -> unpin chunks ->
//   unmap 2s-idle chunks to D3D12_TILE_RANGE_FLAG_NULL -> return tiles to CardBufferHeapPool.
// - Transient mutating tier: lean 8 x 4 MiB (32 MiB max, lazy) persistently-mapped UPLOAD
//   ring strictly for genuinely mutating per-frame buffers (never receives static spills).
class UmaSparseGeometryPool final {
public:
    using QueryEvictFn = void (*)(
        const void* ownerResolver,
        ScarlettSrvBackingResolver::TextureEvictionFn& outFn,
        void*& outCtx) noexcept;
    using QueryLiveCountsFn = void (*)(
        const void* ownerResolver,
        ScarlettSrvBackingResolver::LiveNativeViewCountsFn& outFn,
        void*& outCtx) noexcept;
    using QueryAccountFn = void (*)(
        const void* ownerResolver,
        std::shared_ptr<pc_compat::PhysicalMemoryAccount>& outAccount) noexcept;

    static constexpr UINT64 kSlabBytes = 4ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxSlabBufferBytes = 4ull * 1024ull * 1024ull;
    static constexpr UINT64 kSparseArenaBytes = 256ull * 1024ull * 1024ull;
    static constexpr UINT64 kUnitBytes = 256ull;
    static constexpr size_t kMaxSparseArenas = 16u; // 4 GiB virtual (0 physical bytes until pinned)
    static constexpr size_t kDynamicSlabCount = 8u; // 32 MiB max lazy transient mutating ring
    static constexpr size_t kMaxRecycledDynamicSlabs = 2u;
    static constexpr uint32_t kDetachedPresentGraceCycles = 2u;
    static constexpr ULONGLONG kDetachedInitialGraceMs = 150ull;
    static constexpr ULONGLONG kDetachedReevictIntervalMs = 500ull;
    static constexpr ULONGLONG kDetachedSlowReevictIntervalMs = 4000ull;
    static constexpr uint32_t kMaxDetachedReevicts = 3u;
    static constexpr size_t kMaxGraceDetachedSlabs = 4u;
    static constexpr size_t kEmergencyDetachedCap = 8u;
    static constexpr size_t kMaxPendingDescriptorPurgeRanges = 8192u;
    static constexpr size_t kXmemSweepBatchPieces = 512u;
    static constexpr ULONGLONG kXmemSweepIntervalMs = 500ull;

    static constexpr size_t kPromotedPageShardCount = 64u;
    static constexpr size_t kMaxPromotedPagesPerShard = 512u;
    static constexpr size_t kIndexShardCount = 64u;
    static constexpr size_t kMaxIndexEntriesPerShard = 4096u;
    static constexpr size_t kRegionShardCount = 64u;
    static constexpr size_t kMaxRegionsPerShard = 1024u;
    static constexpr size_t kMaxSpansPerRegion = 24u;
    static constexpr size_t kMaxRegionDirtyIntervals = 8u;
    static constexpr UINT64 kMaxCoalescedSpanBytes = 65536ull;
    static constexpr UINT64 kDirtyMergeGapBytes = 4096ull;
    static constexpr uint16_t kMaxTrackedChunks = 16u;
    static constexpr size_t kLargeSpanShardCount = 64u;
    static constexpr size_t kMaxLargeSpansPerShard = 128u;
    static constexpr UINT64 kLargeChunkBytes = 65536ull;
    static constexpr uint16_t kMaxLargeChunks = 64u;
    static constexpr UINT64 kSpanCongruenceBaseBytes = 768ull;
    static constexpr UINT64 kSpanCongruenceMaxModBytes = 12288ull;

    static_assert((kIndexShardCount & (kIndexShardCount - 1u)) == 0u);
    static_assert((kRegionShardCount & (kRegionShardCount - 1u)) == 0u);
    static_assert((kLargeSpanShardCount & (kLargeSpanShardCount - 1u)) == 0u);
    static_assert((kPromotedPageShardCount & (kPromotedPageShardCount - 1u)) == 0u);

    static UmaSparseGeometryPool& Instance() noexcept
    {
        static auto* s_instance = new UmaSparseGeometryPool();
        return *s_instance;
    }

#ifdef BOXPCXS_TEST_FAULT_INJECTION
    // N10: clockMsFn_ is a stateless code-segment function pointer (zero void* ctx),
    // so concurrent readers loading via acquire/release can never dereference a
    // destroyed stack object when a caller restores nullptr.
    void SetClock(BufferSlabClockMsFn fn) noexcept
    {
        clockMsFn_.store(fn, std::memory_order_release);
    }
#endif

    ULONGLONG NowMs() const noexcept
    {
#ifdef BOXPCXS_TEST_FAULT_INJECTION
        const BufferSlabClockMsFn fn = clockMsFn_.load(std::memory_order_acquire);
        return fn ? fn() : ::GetTickCount64();
#else
        return ::GetTickCount64();
#endif
    }

    bool Acquire(const void* ownerResolver,
                 ID3D12Device* device,
                 UINT64 ownerEpoch,
                 QueryEvictFn queryEvictFn,
                 QueryLiveCountsFn queryLiveCountsFn,
                 QueryAccountFn queryAccountFn,
                 UINT64 cpuAddr,
                 UINT64 copyBytes,
                 UINT elemBytes,
                 D3D12_BUFFER_SRV_FLAGS flags,
                 Microsoft::WRL::ComPtr<ID3D12Resource>& outResource,
                 UINT64& outFirstElement,
                 ScarlettDescriptorBridge::UmaBackingSpan& outBacking) noexcept
    {
        outResource.Reset();
        outFirstElement = 0ull;
        outBacking = ScarlettDescriptorBridge::UmaBackingSpan::FromBytes(cpuAddr, copyBytes);
        if (!ownerResolver || !device || cpuAddr == 0ull ||
            copyBytes == 0ull || copyBytes > kMaxSlabBufferBytes ||
            elemBytes == 0u || (copyBytes % elemBytes) != 0ull) {
            return false;
        }
        const UINT64 alignBytes = ComputeSrvBufferSlabAlign(elemBytes, flags);
        if (alignBytes == 0ull || alignBytes > kSlabBytes || copyBytes > kSlabBytes) {
            return false;
        }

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
        uint64_t mutatedStaticPieceId = 0ull;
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

        // 1) Fast exact-key reuse.
        if (haveCachedEntry && cachedEntry.hasDigest) {
            const bool mappingUnchanged = (cachedEntry.mappingGen == curMappingGen);
            const bool entryLiveAndAligned =
                (cachedEntry.byteOffset % alignBytes) == 0ull &&
                IsContainerGenLive(cachedEntry.isDynamic, cachedEntry.slabIdx, cachedEntry.slabGen);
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
                        if (!cachedEntry.isDynamic && cachedEntry.pieceId != 0ull) {
                            mutatedStaticPieceId = cachedEntry.pieceId;
                        }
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
                            if (TryGrabLiveEntry(
                                    cachedEntry.isDynamic, cachedEntry.slabIdx,
                                    cachedEntry.slabGen, cachedEntry.pieceId, hitRes, outBacking)) {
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
                            if (!cachedEntry.isDynamic && cachedEntry.pieceId != 0ull) {
                                mutatedStaticPieceId = cachedEntry.pieceId;
                            }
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

        // 2) Live single-64KiB-region covering-span reuse.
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
                    if (TryGrabLiveEntry(
                            cover.isDynamic, cover.slabIdx, cover.slabGen, cover.pieceId, hitRes, outBacking)) {
                        const UINT64 subSlabOffset = cover.slabOffset + relOff;
                        InsertIndexEntry(shard, key, IndexEntry{
                            subSlabOffset, subLo, subHi, cover.slabGen, curMappingGen,
                            cover.pieceId, cover.slabIdx, cover.isDynamic, true, false, subSamples});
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
                        if (!cover.isDynamic && cover.pieceId != 0ull && mutatedStaticPieceId == 0ull) {
                            mutatedStaticPieceId = cover.pieceId;
                        }
                    }
                }
            } else if (!seenBeforeWithDifferentContent && !regionHasDirty && overlapChunk.valid) {
                if (VerifySingleChunkHashSeh(
                        overlapChunk.chunkAddr, overlapChunk.chunkLen, overlapChunk.expectedHash) == 0) {
                    seenBeforeWithDifferentContent = true;
                    regionShouldPromote = false;
                    InvalidatePromotedStaticPage(regionKey);
                }
            }
        }

        // 2b) Multi-page (<= 4 MiB) covering-span reuse.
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
                    if (TryGrabLiveEntry(
                            /*isDynamic=*/false, largeCover.slabIdx,
                            largeCover.slabGen, largeCover.pieceId, hitRes, outBacking)) {
                        const UINT64 subSlabOffset = largeCover.slabOffset + relOff;
                        InsertIndexEntry(shard, key, IndexEntry{
                            subSlabOffset, subLo, subHi, largeCover.slabGen, curMappingGen,
                            largeCover.pieceId, largeCover.slabIdx, /*isDynamic=*/false, true, false, subSamples});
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
                        if (largeCover.pieceId != 0ull && mutatedStaticPieceId == 0ull) {
                            mutatedStaticPieceId = largeCover.pieceId;
                        }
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

        // 3) Coalescing, congruence-preserving alignment & static vs dynamic routing.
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

        if (mutatedStaticPieceId != 0ull) {
            RetireStaticPieceById(mutatedStaticPieceId, /*fromMutation=*/true);
        }

        const bool useDynamicTier = seenBeforeWithDifferentContent || regionHasDirtyActivity;
        Microsoft::WRL::ComPtr<ID3D12Resource> outBuf;
        UINT64 allocOffset = 0ull;
        uint32_t allocSlotIdx = 0u;
        uint64_t allocSlotGen = 0ull;
        uint64_t allocPieceId = 0ull;

        const UINT64 subRelOffset = cpuAddr - uploadAddr;
        uint64_t dLo = 0ull;
        uint64_t dHi = 0ull;
        UmaBoundarySamples samples{};
        std::array<uint64_t, kMaxTrackedChunks> chunkHashes{};
        std::array<uint64_t, kMaxLargeChunks> largeChunkHashes{};
        uint16_t chunkCount = 0u;
        const bool trackSmallChunks = fitsSingleRegion && (uploadBytes <= kMaxCoalescedSpanBytes);
        const bool trackLargeChunks =
            !trackSmallChunks && !seenBeforeWithDifferentContent &&
            (uploadBytes <= kMaxSlabBufferBytes);
        bool hasDigest = false;

        const INT64 tAlloc0 = xrayOn ? QueryPendDecQpcNow() : 0LL;
        if (!useDynamicTier) {
            // Static geometry -> P0-M3 256 MiB SparseBuffer Arena + 32 MiB staged COPY ring.
            std::shared_ptr<pc_compat::memory::SparseCopyQueue> copyQueue;
            std::shared_ptr<pc_compat::memory::SparseCopyQueue::StagedRangeUse> uploadUse;
            if (!AllocateStaticSparsePiece(
                    device, uploadAddr, uploadBytes, allocAlignMod, allocAlignRem, curMappingGen,
                    outBuf, allocOffset, allocSlotIdx, allocSlotGen, allocPieceId, copyQueue, uploadUse, outBacking)) {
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
            pc_compat::memory::SparseCopyQueue::StagingWriteGuard stageGuard;
            if (outBacking.IsRetired() || !copyQueue ||
                !copyQueue->BeginStagedCopy(outBuf, allocOffset, uploadBytes, stageGuard, uploadUse) ||
                !stageGuard.mappedPtr) {
                RetireStaticPieceById(allocPieceId, /*fromMutation=*/false);
                return false;
            }
            hasDigest = CopyAndHashUmaToSlabSeh(
                uploadAddr, stageGuard.mappedPtr, uploadBytes,
                subRelOffset, copyBytes, fullDigest,
                dLo, dHi, samples,
                trackSmallChunks ? chunkHashes.data() : (trackLargeChunks ? largeChunkHashes.data() : nullptr),
                trackSmallChunks ? kMaxTrackedChunks : (trackLargeChunks ? kMaxLargeChunks : 0u),
                chunkCount,
                trackLargeChunks ? kLargeChunkBytes : 4096ull);
            if (!hasDigest) {
                CopyUmaToSlab(uploadAddr, stageGuard.mappedPtr, uploadBytes);
            }
            stageGuard.Release();
            if (outBacking.IsRetired()) {
                return false;
            }
            missStatic_.fetch_add(1ull, std::memory_order_relaxed);
            staticCopiedBytes_.fetch_add(uploadBytes, std::memory_order_relaxed);
            if (promotedCoarseStaticPage) {
                promotedPages_.fetch_add(1ull, std::memory_order_relaxed);
            }
            if (xrayOn) {
                const INT64 tCopy1 = QueryPendDecQpcNow();
                if (tCopy1 > tCopy0) {
                    xray.bufSlabCopyTicks.fetch_add(static_cast<UINT64>(tCopy1 - tCopy0), std::memory_order_relaxed);
                }
                if (promotedCoarseStaticPage) {
                    xray.bufSlabCoalescePromotes.fetch_add(1ull, std::memory_order_relaxed);
                }
            }
        } else {
            // Mutating per-frame transient buffer -> lean dynamic UPLOAD ring.
            std::byte* dynMapped = nullptr;
            SlabWriterGuard writerGuard;
            if (!AllocateDynamicSlice(
                    ownerResolver, ownerEpoch, queryAccountFn, device, uploadBytes, allocAlignMod, allocAlignRem,
                    outBuf, dynMapped, allocOffset, allocSlotIdx, allocSlotGen, writerGuard)) {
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
            hasDigest = CopyAndHashUmaToSlabSeh(
                uploadAddr, dynMapped + allocOffset, uploadBytes,
                subRelOffset, copyBytes, fullDigest,
                dLo, dHi, samples,
                trackSmallChunks ? chunkHashes.data() : nullptr,
                trackSmallChunks ? kMaxTrackedChunks : 0u,
                chunkCount,
                4096ull);
            if (!hasDigest) {
                CopyUmaToSlab(uploadAddr, dynMapped + allocOffset, uploadBytes);
            }
            writerGuard.Release();
            missDynamic_.fetch_add(1ull, std::memory_order_relaxed);
            dynamicCopiedBytes_.fetch_add(uploadBytes, std::memory_order_relaxed);
            if (xrayOn) {
                const INT64 tCopy1 = QueryPendDecQpcNow();
                if (tCopy1 > tCopy0) {
                    xray.bufSlabCopyTicks.fetch_add(static_cast<UINT64>(tCopy1 - tCopy0), std::memory_order_relaxed);
                }
            }
        }

        const UINT64 subSlabOffset = allocOffset + subRelOffset;
        if (hasDigest) {
            InsertIndexEntry(shard, key, IndexEntry{
                subSlabOffset, dLo, dHi, allocSlotGen, curMappingGen,
                allocPieceId, allocSlotIdx, useDynamicTier, true,
                seenBeforeWithDifferentContent, samples});
            if (trackSmallChunks && chunkCount > 0u) {
                if (chunkCount < kMaxTrackedChunks) {
                    std::fill(chunkHashes.begin() + chunkCount, chunkHashes.end(), 0ull);
                }
                RecordUploadedSpan(
                    regionKey, uploadAddr, uploadBytes, allocOffset,
                    allocSlotGen, curMappingGen, allocPieceId, allocSlotIdx, useDynamicTier,
                    chunkHashes, chunkCount);
                if (promotedCoarseStaticPage && !useDynamicTier &&
                    uploadBytes == kMaxCoalescedSpanBytes && chunkCount == kMaxTrackedChunks) {
                    RecordPromotedStaticPage(
                        regionKey, uploadAddr, allocOffset, allocSlotGen, curMappingGen,
                        allocPieceId, allocSlotIdx, chunkHashes);
                } else if (useDynamicTier && seenBeforeWithDifferentContent) {
                    InvalidatePromotedStaticPage(regionKey);
                }
            } else if (trackLargeChunks && !useDynamicTier && chunkCount > 0u) {
                if (chunkCount < kMaxLargeChunks) {
                    std::fill(largeChunkHashes.begin() + chunkCount, largeChunkHashes.end(), 0ull);
                }
                RecordLargeStaticSpan(
                    uploadAddr, uploadBytes, allocOffset,
                    allocSlotGen, curMappingGen, allocPieceId, allocSlotIdx,
                    largeChunkHashes, chunkCount);
            }
        }

        outResource = std::move(outBuf);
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

    UINT64 DrainDescriptorPurgeRanges(
        std::vector<std::pair<UINT64, UINT64>>& outUnmapPurgeRanges,
        std::vector<std::pair<UINT64, UINT64>>* outMutationRebindRanges = nullptr) noexcept
    {
        outUnmapPurgeRanges.clear();
        if (outMutationRebindRanges) {
            outMutationRebindRanges->clear();
        }
        if (pc_compat::pool_core::IsProcessShuttingDown()) {
            return 0ull;
        }
        descriptorPurgeConsumerActive_.store(true, std::memory_order_release);
        uint64_t batchSeq = 0ull;
        {
            ExclusiveSrwLockGuard lock(descPurgeLock_);
            if (pendingDescriptorPurgeRanges_.empty() && pendingMutationRebindRanges_.empty()) {
                return 0ull;
            }
            outUnmapPurgeRanges.swap(pendingDescriptorPurgeRanges_);
            if (outMutationRebindRanges) {
                outMutationRebindRanges->swap(pendingMutationRebindRanges_);
            } else {
                pendingMutationRebindRanges_.clear();
            }
            batchSeq = nextDescriptorPurgeSeq_++;
        }
        auto coalesceRanges = [](std::vector<std::pair<UINT64, UINT64>>& vec) noexcept {
            if (vec.size() <= 1u) return;
            std::sort(vec.begin(), vec.end());
            size_t wp = 0u;
            for (size_t i = 0u; i < vec.size(); ++i) {
                const auto& r = vec[i];
                if (r.first >= r.second) continue;
                if (wp == 0u || r.first > vec[wp - 1u].second) {
                    vec[wp++] = r;
                } else if (r.second > vec[wp - 1u].second) {
                    vec[wp - 1u].second = r.second;
                }
            }
            vec.resize(wp);
        };
        coalesceRanges(outUnmapPurgeRanges);
        if (outMutationRebindRanges) {
            coalesceRanges(*outMutationRebindRanges);
        }
        return batchSeq;
    }

    void AcknowledgeDescriptorPurge(UINT64 purgeSeq) noexcept
    {
        if (purgeSeq == 0ull || pc_compat::pool_core::IsProcessShuttingDown()) {
            return;
        }
        uint64_t cur = ackedDescriptorPurgeSeq_.load(std::memory_order_acquire);
        while (purgeSeq > cur) {
            if (ackedDescriptorPurgeSeq_.compare_exchange_weak(
                    cur, purgeSeq, std::memory_order_acq_rel, std::memory_order_acquire)) {
                break;
            }
        }
    }

    // Metadata-only invalidation (mapTitleRanges / unmapCpuRanges / CreateUmaResource):
    // clears CPU lookup shards ONLY and bumps localInvalidateEpoch_; NEVER retires or
    // frees live GPU sparse geometry offsets.
    void InvalidateRanges(const std::pair<UINT64, UINT64>* ranges, size_t count) noexcept
    {
        if (!ranges || count == 0u || pc_compat::pool_core::IsProcessShuttingDown()) {
            return;
        }
        ClearMetadataShardsForRanges(ranges, count, nullptr, /*bumpMappingEpoch=*/true);
    }

    // Confirmed XMem unmap retirement: clears lookup metadata AND retires intersecting
    // static sparse pieces into the copy-fence + consumer-fence + descriptor-purge gated resting queue.
    // Publish withdrawal before purging descriptors. Resting storage remains protected by
    // the descriptor acknowledgment and fences for consumers of the original piece.
    void RetireUnmappedRanges(
        const std::pair<UINT64, UINT64>* ranges, size_t count, bool verifyWithdrawn) noexcept
    {
        if (!ranges || count == 0u || pc_compat::pool_core::IsProcessShuttingDown()) {
            return;
        }
        std::vector<std::pair<UINT64, UINT64>> expanded;
        ClearMetadataShardsForRanges(ranges, count, &expanded, /*bumpMappingEpoch=*/true);
        if (expanded.empty()) {
            return;
        }
        // Retire intersecting live static sparse pieces into the
        // fence/descriptor/consumer-queue-fence gated resting queue (C04).
        ID3D12Device* const dev = ownerDevice_.load(std::memory_order_acquire);
        const auto copyQueue = dev ? pc_compat::memory::SparseCopyQueueRegistry::Instance().Find(dev) : nullptr;
        const UINT64 retireFence = copyQueue ? copyQueue->EmittedFenceForRetirement() : 0ull;
        const auto consumerFences = SnapshotActiveConsumerFences(dev);

        std::vector<IndexKey> retiredIndexKeys;
        {
            ExclusiveSrwLockGuard lock(allocLock_);
            if (livePieces_.empty()) {
                return;
            }
            uint64_t toRetire = 0ull;
            uint64_t* nextWithdrawal = &toRetire;
            for (const auto& [startAddr, endAddr] : expanded) {
                const auto intersectsWithdrawnBytes = [&](const LivePiece& lp) noexcept {
                    const UINT64 begin = (std::max)(lp.cpuAddr, startAddr);
                    const UINT64 end = (std::min)(lp.cpuAddr + lp.copyBytes, endAddr);
                    if (begin >= end) return false;
                    if (!verifyWithdrawn) return true;
                    uma_upload_detail::InvalidateUmaIntervalCacheSlot(begin);
                    return !uma_upload::FastIsUmaRangeReadableZeroExcept(
                        begin, static_cast<size_t>(end - begin));
                };
                const auto queueWithdrawal = [&](LivePiece& lp) noexcept {
                    if (lp.retired->load(std::memory_order_relaxed) || !intersectsWithdrawnBytes(lp)) {
                        return;
                    }
                    // Discover under allocLock_ without allocating or invalidating the
                    // page iterators. Retirement unlinks every indexed page below.
                    *nextWithdrawal = lp.pieceId;
                    nextWithdrawal = &lp.nextWithdrawal;
                    lp.retired->store(true, std::memory_order_release);
                };
                const UINT64 firstPage = startAddr >> 16u;
                const UINT64 lastPage = (endAddr - 1ull) >> 16u;
                const UINT64 pageCount = (lastPage - firstPage) + 1ull;
                if (pageCount <= 128ull) {
                    for (UINT64 p = firstPage; p <= lastPage; ++p) {
                        const auto pit = pageToPieces_.find(p);
                        if (pit == pageToPieces_.end()) continue;
                        for (const uint64_t id : pit->second) {
                            const auto lit = livePieces_.find(id);
                            if (lit != livePieces_.end()) {
                                queueWithdrawal(lit->second);
                            }
                        }
                    }
                } else {
                    for (auto& [pid, lp] : livePieces_) {
                        (void)pid;
                        queueWithdrawal(lp);
                    }
                }
            }
            // Publish withdrawal before the descriptor consumer can drain the purge ranges.
            const uint64_t requiredPurgeSeq = QueueDescriptorPurgeRanges(expanded);
            while (toRetire != 0ull) {
                const uint64_t pid = toRetire;
                toRetire = livePieces_.find(pid)->second.nextWithdrawal;
                IndexKey retiredKey{};
                if (RetireStaticPieceLocked(
                        pid, retireFence, requiredPurgeSeq, consumerFences, &retiredKey)) {
                    if (retiredKey.cpuAddr != 0ull && retiredKey.copyBytes != 0ull) {
                        try {
                            retiredIndexKeys.push_back(retiredKey);
                        } catch (...) {
                        }
                    }
                    xmemReclaimed_.fetch_add(1ull, std::memory_order_relaxed);
                }
            }
        }
        EraseIndexKeys(retiredIndexKeys);
    }

    UmaBufferSlabPoolStats SnapshotStats() noexcept
    {
        UmaBufferSlabPoolStats stats{};
        stats.totalDynDetached = totalDynDetached_.load(std::memory_order_relaxed);
        stats.exactHits = exactHits_.load(std::memory_order_relaxed);
        stats.coverHits = coverHits_.load(std::memory_order_relaxed);
        stats.largeCoverHits = largeCoverHits_.load(std::memory_order_relaxed);
        stats.missStatic = missStatic_.load(std::memory_order_relaxed);
        stats.missDynamic = missDynamic_.load(std::memory_order_relaxed);
        stats.promotedPages = promotedPages_.load(std::memory_order_relaxed);
        stats.staticCopiedBytes = staticCopiedBytes_.load(std::memory_order_relaxed);
        stats.dynamicCopiedBytes = dynamicCopiedBytes_.load(std::memory_order_relaxed);
        stats.sparseXmemReclaimed = xmemReclaimed_.load(std::memory_order_relaxed);
        stats.sparseMutatedRetired = mutatedRetired_.load(std::memory_order_relaxed);
        stats.sparseCopyFenceQueries = copyFenceCompletedValueQueries_.load(std::memory_order_relaxed);

        ID3D12Device* dev = nullptr;
        {
            SharedSrwLockGuard lock(allocLock_);
            dev = ownerDevice_.load(std::memory_order_relaxed);
            stats.sparseArenas = static_cast<uint64_t>(arenas_.size());
            stats.sparseLivePieces = static_cast<uint64_t>(livePieces_.size());
            stats.sparseRestingPieces = static_cast<uint64_t>(restingPieces_.size());
            for (const auto& a : arenas_) {
                if (!a || !a->sparseBuf) continue;
                stats.sparseMappedChunks += a->sparseBuf->MappedChunkCount();
                stats.sparsePeakMappedChunks += a->sparseBuf->PeakMappedChunkCount();
                stats.sparseMappedBytes += a->sparseBuf->MappedBytes();
                stats.sparseChunksUnmapped += a->sparseBuf->TotalChunksUnmapped();
                stats.sparseUsedBytes += a->freeList.UsedBytes();
                stats.sparseFreeBytes += a->freeList.FreeBytes();
                if (a->sparseBuf->IsHardwareFallback()) {
                    ++stats.sparseHwFallback;
                }
            }
            for (const auto& s : dynamicSlabs_) {
                if (s.resource) {
                    ++stats.liveDynamicSlabs;
                }
            }
            for (const auto& d : detachedSlabs_) {
                if (d.resource) {
                    ++stats.detachedSlabs;
                }
            }
        }
        if (dev) {
            const auto heapStats = pc_compat::memory::CardBufferHeapPool::Instance().SnapshotStats(dev);
            stats.sparseHeapBytes = heapStats.liveHeapBytes;
            const auto cqStats = pc_compat::memory::SparseCopyQueueRegistry::Instance().SnapshotStats(dev);
            stats.sparseUploadRingBytes = cqStats.uploadRingBytes;
            stats.sparseDeferredUnmapsPending = cqStats.deferredUnmapsPending;
            stats.sparseImmediateRemapWaits = cqStats.immediateRemapConsumerWaits;
        }
        return stats;
    }

    UINT64 TrimIdle(
        const void* ownerResolver,
        bool fullReset = false,
        bool aggressive = false,
        bool urgentDetached = false) noexcept
    {
        if (!ownerResolver || ownerResolver_.load(std::memory_order_acquire) != ownerResolver) {
            return 0ull;
        }
        std::vector<DroppedSlab> dropped;
        std::vector<std::shared_ptr<pc_compat::memory::SparseBuffer>> arenaSnap;
        QueryEvictFn qfn = nullptr;
        ID3D12Device* dev = nullptr;
        {
            ExclusiveSrwLockGuard lock(allocLock_);
            if (ownerResolver_.load(std::memory_order_relaxed) != ownerResolver) {
                return 0ull;
            }
            dev = ownerDevice_.load(std::memory_order_relaxed);
            qfn = queryEvictFn_.load(std::memory_order_acquire);
            if (fullReset) {
                ClearAllLocked(dropped);
                ownerResolver_.store(nullptr, std::memory_order_relaxed);
                ownerDevice_.store(nullptr, std::memory_order_relaxed);
                queryEvictFn_.store(nullptr, std::memory_order_relaxed);
                queryLiveCountsFn_.store(nullptr, std::memory_order_relaxed);
                ownerEpoch_.store(0ull, std::memory_order_release);
            } else {
                const size_t keepRecycled = aggressive ? 0u : kMaxRecycledDynamicSlabs;
                while (recycledSlabs_.size() > keepRecycled) {
                    PushDroppedOrRelease(
                        std::move(recycledSlabs_.back().resource), recycledSlabs_.back().mapped, dropped);
                    recycledSlabs_.pop_back();
                }
                ReclaimExclusivelyOwnedDetachedLocked(dropped, /*allowRecycle=*/!aggressive);
                for (auto& s : dynamicSlabs_) {
                    if (s.resource &&
                        s.activeWriters.load(std::memory_order_acquire) == 0u &&
                        pc_compat::pool_core::IsComExclusivelyOwned(s.resource.Get())) {
                        if (!aggressive && recycledSlabs_.size() < keepRecycled) {
                            s.generation.fetch_add(1ull, std::memory_order_release);
                            try {
                                recycledSlabs_.push_back(DroppedSlab{std::move(s.resource), s.mapped});
                                s.mapped = nullptr;
                                s.cursor.store(0ull, std::memory_order_release);
                                continue;
                            } catch (...) {
                            }
                        }
                        DetachSlabLocked(s, dropped);
                    }
                }
                for (const auto& a : arenas_) {
                    if (a && a->sparseBuf) {
                        try {
                            arenaSnap.push_back(a->sparseBuf);
                        } catch (...) {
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

        if (fullReset) {
            if (dev) {
                if (const auto cq = pc_compat::memory::SparseCopyQueueRegistry::Instance().Find(dev)) {
                    // A failed CPU wait means uploads may still be in flight;
                    // skip the force trim until a later pass can wait cleanly.
                    if (FAILED(cq->FlushAndWaitCpu())) {
                        return releasedBytes;
                    }
                    cq->PollAndFlushPending(/*trimIdleRing=*/true, /*forceTrimRing=*/true);
                }
                releasedBytes += pc_compat::memory::CardBufferHeapPool::Instance().TrimEmptyHeaps(dev, 0u);
            }
            return releasedBytes;
        }

        // Unmap unpinned sparse chunks (force immediately on aggressive trim; ZERO live eviction).
        const ULONGLONG nowMs = NowMs();
        for (const auto& sb : arenaSnap) {
            releasedBytes += sb->UnmapIdleChunks(nowMs, /*forceAllUnpinned=*/aggressive);
        }
        if (dev) {
            if (const auto cq = pc_compat::memory::SparseCopyQueueRegistry::Instance().Find(dev)) {
                cq->PollAndFlushPending(/*trimIdleRing=*/true, /*forceTrimRing=*/aggressive);
            }
            releasedBytes += pc_compat::memory::CardBufferHeapPool::Instance().TrimEmptyHeaps(
                dev, aggressive ? 0u : pc_compat::memory::CardBufferHeapPool::kMaxSpareEmptyHeaps);
        }
        if (detachedCount_.load(std::memory_order_acquire) > 0u) {
            const size_t flushBatch = (aggressive || urgentDetached) ? kEmergencyDetachedCap : 0u;
            releasedBytes += MaintainOnPresent(
                ownerResolver, flushBatch, !aggressive, 0ull, /*fromPresentBoundary=*/false);
        }
        return releasedBytes;
    }

    // Invoked on Present boundaries (and urgent dynamic flush):
    // 1. Drains GPU/frame-retired restingPieces_ -> coalesces freeList -> unpins 2 MiB chunks.
    // 2. Incrementally detects XMem MEM_FREE / MEM_RESERVE decommitted static pieces.
    // 3. Unmaps 2s-idle unpinned sparse chunks -> CardBufferHeapPool -> WDDM.
    // 4. Flushes detached transient dynamic slabs (never touches live static geometry).
    UINT64 MaintainOnPresent(
        const void* ownerResolver,
        size_t maxEmergencyBatch = 0u,
        bool allowRecycle = true,
        UINT64 curXmemGen = 0ull,
        bool fromPresentBoundary = true) noexcept
    {
        if (pc_compat::pool_core::IsProcessShuttingDown() ||
            !ownerResolver ||
            ownerResolver_.load(std::memory_order_acquire) != ownerResolver) {
            return 0ull;
        }
        uint64_t curPresent = presentFrameEpoch_.load(std::memory_order_relaxed);
        if (fromPresentBoundary && maxEmergencyBatch == 0u) {
            curPresent = presentFrameEpoch_.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
        }
        const bool purgeGateActive = descriptorPurgeConsumerActive_.load(std::memory_order_acquire);
        const uint64_t ackedPurge = ackedDescriptorPurgeSeq_.load(std::memory_order_acquire);
        const ULONGLONG nowMs = NowMs();
        ID3D12Device* const dev = ownerDevice_.load(std::memory_order_acquire);
        const auto copyQueue = dev ? pc_compat::memory::SparseCopyQueueRegistry::Instance().Find(dev) : nullptr;
        // NEW-RES-10: count GetCompletedValue queries issued by this path
        // (CompletedFence queries the copy fence once). No existing counter
        // covers it, so it follows the other atomic pool counters below.
        UINT64 completedCopyFence = UINT64_MAX;
        if (copyQueue) {
            copyFenceCompletedValueQueries_.fetch_add(1ull, std::memory_order_relaxed);
            completedCopyFence = copyQueue->CompletedFence();
        }

        // 1. Drain matured restingPieces_ and collect unpin work + arena snapshots.
        struct XmemProbeItem {
            uint64_t pieceId = 0ull;
            UINT64 cpuAddr = 0ull;
            UINT64 copyBytes = 0ull;
        };
        std::vector<UnpinWork> unpins;
        std::vector<std::shared_ptr<pc_compat::memory::SparseBuffer>> arenaSnap;
        std::vector<XmemProbeItem> xmemProbeBatch;
        const bool xmemChanged =
            (curXmemGen != 0ull && curXmemGen != lastSeenXmemGen_.load(std::memory_order_relaxed));
        const ULONGLONG lastSweepMs = lastXmemSweepMs_.load(std::memory_order_relaxed);
        const bool doXmemSweep =
            fromPresentBoundary && maxEmergencyBatch == 0u &&
            (xmemChanged || (nowMs >= lastSweepMs && (nowMs - lastSweepMs) >= kXmemSweepIntervalMs));

        QueryEvictFn qfn = nullptr;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> toEvictDynamic;
        std::vector<ID3D12Resource*> evictedDynamicRaw;
        std::vector<DroppedSlab> toRelease;
        {
            ExclusiveSrwLockGuard lock(allocLock_);
            if (ownerResolver_.load(std::memory_order_relaxed) != ownerResolver) {
                return 0ull;
            }
            if (!restingPieces_.empty()) {
                lastPreAllocDrainMs_ = nowMs;
                static_cast<void>(DrainMaturedRestingPiecesLocked(
                    completedCopyFence, purgeGateActive, ackedPurge, unpins));
            }

            if (fromPresentBoundary && maxEmergencyBatch == 0u) {
                for (const auto& a : arenas_) {
                    if (a && a->sparseBuf) {
                        try {
                            arenaSnap.push_back(a->sparseBuf);
                        } catch (...) {
                        }
                    }
                }
            }

            if (doXmemSweep && !livePieces_.empty()) {
                if (curXmemGen != 0ull) {
                    lastSeenXmemGen_.store(curXmemGen, std::memory_order_relaxed);
                }
                lastXmemSweepMs_.store(nowMs, std::memory_order_relaxed);
                const size_t bucketCount = livePieces_.bucket_count();
                if (bucketCount > 0u) {
                    size_t sampled = 0u;
                    const size_t maxBuckets = (std::min)(bucketCount, static_cast<size_t>(256u));
                    for (size_t step = 0u; step < maxBuckets && sampled < kXmemSweepBatchPieces; ++step) {
                        const size_t b = (xmemSweepBucketCursor_++) % bucketCount;
                        for (auto bit = livePieces_.begin(b);
                             bit != livePieces_.end(b) && sampled < kXmemSweepBatchPieces; ++bit) {
                            try {
                                xmemProbeBatch.push_back(XmemProbeItem{
                                    bit->first, bit->second.cpuAddr, bit->second.copyBytes});
                                ++sampled;
                            } catch (...) {
                                break;
                            }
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
                    for (auto& d : detachedSlabs_) {
                        if (!d.resource) continue;
                        if (d.evictedFromMirror) {
                            if (maxEmergencyBatch == 0u) {
                                const ULONGLONG intervalMs = (d.evictCount <= 1u)
                                    ? kDetachedReevictIntervalMs
                                    : ((d.evictCount < kMaxDetachedReevicts)
                                           ? (kDetachedReevictIntervalMs * 4ull)
                                           : kDetachedSlowReevictIntervalMs);
                                if (nowMs >= d.lastEvictTickMs && (nowMs - d.lastEvictTickMs) >= intervalMs) {
                                    try {
                                        toEvictDynamic.push_back(d.resource);
                                        evictedDynamicRaw.push_back(d.resource.Get());
                                    } catch (...) {
                                        break;
                                    }
                                }
                            }
                            continue;
                        }
                        const bool matured =
                            (maxEmergencyBatch == 0u) &&
                            (d.presentCycles >= kDetachedPresentGraceCycles) &&
                            (nowMs >= d.detachTickMs) &&
                            ((nowMs - d.detachTickMs) >= kDetachedInitialGraceMs);
                        const bool forceSurplus = (surplusEvict > 0u);
                        if (matured || forceSurplus) {
                            try {
                                toEvictDynamic.push_back(d.resource);
                                evictedDynamicRaw.push_back(d.resource.Get());
                            } catch (...) {
                                break;
                            }
                            if (forceSurplus) --surplusEvict;
                        } else if (fromPresentBoundary && maxEmergencyBatch == 0u) {
                            ++d.presentCycles;
                        }
                    }
                }
            }
        }

        // Unpin retired sparse chunk ranges outside allocLock_.
        for (const auto& u : unpins) {
            if (u.sparseBuf) {
                u.sparseBuf->UnpinRange(u.offset, u.size, nowMs);
            }
        }
        unpins.clear();

        // Probe XMem page states across the FULL piece span AND its UMA alias outside allocLock_.
        if (!xmemProbeBatch.empty()) {
            const UINT64 probeMappingGeneration = mapped_identity::MappingGeneration();
            std::vector<XmemProbeItem> deadItems;
            std::vector<std::pair<UINT64, UINT64>> deadRanges;
            for (const auto& item : xmemProbeBatch) {
                if (IsUmaSpanCompletelyUnmapped(item.cpuAddr, item.copyBytes)) {
                    try {
                        deadItems.push_back(item);
                        if (item.cpuAddr != 0ull && item.copyBytes != 0ull &&
                            item.copyBytes <= (UINT64_MAX - item.cpuAddr)) {
                            deadRanges.emplace_back(item.cpuAddr, item.cpuAddr + item.copyBytes);
                        }
                    } catch (...) {
                        break;
                    }
                }
            }
            if (!deadItems.empty()) {
                std::vector<std::pair<UINT64, UINT64>> expandedDead;
                if (!deadRanges.empty()) {
                    // Do NOT bump global localInvalidateEpoch_ on periodic dead-VA sweeps:
                    // affected shards & IndexKeys are erased directly, while keeping live
                    // entries' mappingUnchanged accurate so in-place CPU mutations (mDyn/mutRet)
                    // are never masked.
                    ClearMetadataShardsForRanges(
                        deadRanges.data(), deadRanges.size(), &expandedDead, /*bumpMappingEpoch=*/false);
                }
                const UINT64 retireFence = copyQueue ? copyQueue->EmittedFenceForRetirement() : 0ull;
                const auto consumerFences = SnapshotActiveConsumerFences(dev);
                std::vector<IndexKey> deadIndexKeys;
                {
                    ExclusiveSrwLockGuard lock(allocLock_);
                    const bool mappingChanged = mapped_identity::MappingGeneration() != probeMappingGeneration;
                    for (const auto& item : deadItems) {
                        if (const auto it = livePieces_.find(item.pieceId); it != livePieces_.end() &&
                            (!mappingChanged || IsUmaSpanCompletelyUnmapped(item.cpuAddr, item.copyBytes))) {
                            it->second.retired->store(true, std::memory_order_release);
                        }
                    }
                    const uint64_t requiredPurgeSeq = QueueDescriptorPurgeRanges(expandedDead);
                    for (const auto& item : deadItems) {
                        const auto it = livePieces_.find(item.pieceId);
                        if (it == livePieces_.end() || !it->second.retired->load(std::memory_order_acquire)) continue;
                        IndexKey retiredKey{};
                        if (RetireStaticPieceLocked(
                                item.pieceId, retireFence,
                                requiredPurgeSeq, consumerFences, &retiredKey)) {
                            if (retiredKey.cpuAddr != 0ull && retiredKey.copyBytes != 0ull) {
                                try {
                                    deadIndexKeys.push_back(retiredKey);
                                } catch (...) {
                                }
                            }
                            xmemReclaimed_.fetch_add(1ull, std::memory_order_relaxed);
                        }
                    }
                }
                EraseIndexKeys(deadIndexKeys);
            }
        }

        // Unmap 2s-idle unpinned chunks & poll copy queue / empty card heaps.
        UINT64 releasedBytes = 0ull;
        if (!arenaSnap.empty()) {
            for (const auto& sb : arenaSnap) {
                releasedBytes += sb->UnmapIdleChunks(nowMs, /*forceAllUnpinned=*/false);
            }
            if (copyQueue) {
                copyQueue->PollAndFlushPending(/*trimIdleRing=*/true, /*forceTrimRing=*/false);
            }
            if (dev) {
                releasedBytes += pc_compat::memory::CardBufferHeapPool::Instance().TrimEmptyHeaps(
                    dev, pc_compat::memory::CardBufferHeapPool::kMaxSpareEmptyHeaps);
            }
        }

        // Evict detached transient dynamic slabs from mirror stores outside allocLock_.
        if (!toEvictDynamic.empty() && qfn != nullptr) {
            ScarlettSrvBackingResolver::TextureEvictionFn evictionFn = nullptr;
            void* evictionCtx = nullptr;
            qfn(ownerResolver, evictionFn, evictionCtx);
            if (evictionFn != nullptr) {
                ScarlettDescriptorBridge::ScopedEvictionEpochBatch epochBatch;
                for (const auto& res : toEvictDynamic) {
                    if (res) evictionFn(evictionCtx, res.Get());
                }
            }
            toEvictDynamic.clear();
            ExclusiveSrwLockGuard lock(allocLock_);
            if (ownerResolver_.load(std::memory_order_relaxed) == ownerResolver) {
                for (auto& d : detachedSlabs_) {
                    if (!d.resource) continue;
                    if (std::find(evictedDynamicRaw.begin(), evictedDynamicRaw.end(), d.resource.Get()) !=
                        evictedDynamicRaw.end()) {
                        d.evictedFromMirror = true;
                        d.lastEvictTickMs = nowMs;
                        ++d.evictCount;
                    }
                }
                ReclaimExclusivelyOwnedDetachedLocked(toRelease, allowRecycle);
            }
        }
        releasedBytes += static_cast<UINT64>(toRelease.size()) * kSlabBytes;
        ReleaseDroppedSlabs(toRelease);

        // Incremental O(1/32) dead-entry pruning on metadata shards (strict DAG: L2 -> L1 -> L2).
        if (doXmemSweep) {
            for (size_t pass = 0u; pass < 2u; ++pass) {
                const size_t si = static_cast<size_t>(
                    metadataPruneCursor_.fetch_add(1u, std::memory_order_relaxed)) & (kIndexShardCount - 1u);
                PruneDeadShardEntries(si);
            }
        }
        return releasedBytes;
    }

    HRESULT FlushPendingUploadsCpuWait(ID3D12Device* device) noexcept
    {
        ID3D12Device* targetDev = device ? device : ownerDevice_.load(std::memory_order_acquire);
        if (!targetDev) return S_OK;
        if (const auto cq = pc_compat::memory::SparseCopyQueueRegistry::Instance().Find(targetDev)) {
            return cq->FlushAndWaitCpu();
        }
        return S_OK;
    }

#ifdef BOXPCXS_TEST_FAULT_INJECTION
    size_t CountSparsePiecePageReferencesForTest() noexcept
    {
        SharedSrwLockGuard lock(allocLock_);
        size_t references = 0u;
        for (const auto& [page, ids] : pageToPieces_) {
            (void)page;
            // Count a surviving empty page entry too. Index insertion may fail
            // after publishing the map node but before appending its piece ID.
            references += (std::max)(ids.size(), size_t{1u});
        }
        return references;
    }
#endif

private:
    struct SparseArena {
        std::shared_ptr<pc_compat::memory::SparseBuffer> sparseBuf;
        pc_compat::memory::CoalescingFreeList freeList;
        std::atomic<uint64_t> generation{1ull};
    };

    struct LivePiece {
        uint64_t pieceId = 0ull;
        uint32_t arenaIdx = 0u;
        uint64_t arenaGen = 0ull;
        UINT64 arenaOffset = 0ull;
        UINT64 allocBytes = 0ull;
        UINT64 cpuAddr = 0ull;
        UINT64 copyBytes = 0ull;
        uint64_t mappingGen = 0ull;
        bool mutatedSuperseded = false;
        std::shared_ptr<std::atomic<bool>> retired;
        std::shared_ptr<pc_compat::memory::SparseCopyQueue::StagedRangeUse> uploadUse;
        uint64_t nextWithdrawal = 0ull; // Intrusive scratch chain under allocLock_.
    };

    // Consumer fence snapshot tri-state: Complete may carry an empty set (no pending consumer dependency),
    // Empty means no provider is registered, and Failed means no proof; failed pieces are retained and re-collected on drain.
    struct ConsumerFenceSnapshot {
        pc_compat::uma_upload::ConsumerFenceSnapshotStatus state =
            pc_compat::uma_upload::ConsumerFenceSnapshotStatus::Failed;
        std::shared_ptr<const std::vector<pc_compat::uma_upload::ConsumerQueueFencePoint>> fences;
    };

    static ConsumerFenceSnapshot SnapshotActiveConsumerFences(ID3D12Device* dev) noexcept
    {
        if (!dev) {
            return ConsumerFenceSnapshot{
                pc_compat::uma_upload::ConsumerFenceSnapshotStatus::Failed, nullptr};
        }
        std::vector<pc_compat::uma_upload::ConsumerQueueFencePoint> fences;
        const auto status = pc_compat::uma_upload::UmaAuxiliaryQueueWaitRegistry::Instance()
            .TryCollectActiveConsumerQueueFences(dev, fences);
        if (fences.empty() || pc_compat::uma_upload::AreConsumerQueueFencesCompleted(fences)) {
            return ConsumerFenceSnapshot{status, nullptr};
        }
        try {
            return ConsumerFenceSnapshot{
                status,
                std::make_shared<std::vector<pc_compat::uma_upload::ConsumerQueueFencePoint>>(std::move(fences))};
        } catch (...) {
            return ConsumerFenceSnapshot{
                pc_compat::uma_upload::ConsumerFenceSnapshotStatus::Failed, nullptr};
        }
    }

    struct RestingPiece {
        uint32_t arenaIdx = 0u;
        uint64_t arenaGen = 0ull;
        UINT64 arenaOffset = 0ull;
        UINT64 allocBytes = 0ull;
        UINT64 retireCopyFence = 0ull;
        uint64_t requiredPurgeSeq = 0ull;
        ConsumerFenceSnapshot retireConsumerSnapshot;
        std::shared_ptr<pc_compat::memory::SparseCopyQueue::StagedRangeUse> uploadUse;
    };

    struct UnpinWork {
        std::shared_ptr<pc_compat::memory::SparseBuffer> sparseBuf;
        UINT64 offset = 0ull;
        UINT64 size = 0ull;
    };

    size_t DrainMaturedRestingPiecesLocked(
        UINT64 completedCopyFence,
        bool purgeGateActive,
        uint64_t ackedPurge,
        std::vector<UnpinWork>& outUnpins) noexcept
    {
        if (restingPieces_.empty()) {
            return 0u;
        }
        // Pieces without a complete proof are re-collected once on this drain pass; a failed re-collection keeps them not-ready,
        // and a null device keeps them not-ready instead of treating an empty set as fence proof.
        bool hasUnresolved = false;
        for (const auto& rp : restingPieces_) {
            if (rp.retireConsumerSnapshot.state ==
                pc_compat::uma_upload::ConsumerFenceSnapshotStatus::Failed) {
                hasUnresolved = true;
                break;
            }
        }
        if (hasUnresolved) {
            if (ID3D12Device* const dev = ownerDevice_.load(std::memory_order_acquire)) {
                const ConsumerFenceSnapshot fresh = SnapshotActiveConsumerFences(dev);
                // Live title queues stay registered through drain. A lost
                // retire proof leaves collection Failed, even after unregister.
                if (fresh.state == pc_compat::uma_upload::ConsumerFenceSnapshotStatus::Complete) {
                    for (auto& rp : restingPieces_) {
                        if (rp.retireConsumerSnapshot.state !=
                            pc_compat::uma_upload::ConsumerFenceSnapshotStatus::Failed) continue;
                        if (!rp.retireConsumerSnapshot.fences) {
                            rp.retireConsumerSnapshot = fresh;
                            continue;
                        }
                        if (!fresh.fences) {
                            rp.retireConsumerSnapshot.state = fresh.state;
                            continue;
                        }
                        try {
                            auto merged = std::make_shared<
                                std::vector<pc_compat::uma_upload::ConsumerQueueFencePoint>>(*fresh.fences);
                            if (pc_compat::uma_upload::RetainEarlierConsumerFencePoints(
                                    *merged, *rp.retireConsumerSnapshot.fences)) {
                                rp.retireConsumerSnapshot = fresh;
                            } else {
                                rp.retireConsumerSnapshot = {fresh.state, std::move(merged)};
                            }
                        } catch (...) {
                            // Retain the original partial proof and retry.
                        }
                    }
                }
            }
        }
        size_t drained = 0u;
        size_t wp = 0u;
        // Single-drain memo (NEW-RES-10): fragments sharing one snapshot
        // object repeat the same completion query. Only completed results
        // are memoized, by snapshot identity, and the table dies with this
        // call; incomplete results are re-queried on a later drain. Fence
        // completion is monotonic, so a true verdict stays true here.
        static constexpr size_t kCompletedMemoCap = 8u;
        const std::vector<pc_compat::uma_upload::ConsumerQueueFencePoint>* completedMemo[kCompletedMemoCap]{};
        size_t completedMemoCount = 0u;
        for (size_t i = 0u; i < restingPieces_.size(); ++i) {
            auto& rp = restingPieces_[i];
            const bool fenceReady = (rp.retireCopyFence == 0ull || completedCopyFence >= rp.retireCopyFence);
            const bool descReady =
                (!purgeGateActive || rp.requiredPurgeSeq == 0ull || ackedPurge >= rp.requiredPurgeSeq);
            // NEW-RES-10 cheap prefilter: readiness is a conjunction of the
            // four conditions below, so a copy fence that is incomplete makes
            // the piece immature regardless of the rest. Skip the
            // consumer-fence driver queries in that case; the verdict is
            // unchanged because fenceReady gates the conjunction anyway.
            bool consumerReady = false;
            if (fenceReady &&
                rp.retireConsumerSnapshot.state !=
                    pc_compat::uma_upload::ConsumerFenceSnapshotStatus::Failed) {
                const auto& snapshotFences = rp.retireConsumerSnapshot.fences;
                if (!snapshotFences) {
                    consumerReady = true;
                } else {
                    bool memoHit = false;
                    for (size_t m = 0u; m < completedMemoCount; ++m) {
                        if (completedMemo[m] == snapshotFences.get()) {
                            memoHit = true;
                            break;
                        }
                    }
                    if (memoHit) {
                        consumerReady = true;
                    } else {
                        consumerReady =
                            pc_compat::uma_upload::AreConsumerQueueFencesCompleted(*snapshotFences);
                        if (consumerReady && completedMemoCount < kCompletedMemoCap) {
                            completedMemo[completedMemoCount++] = snapshotFences.get();
                        }
                    }
                }
            }
            // Registration gave the decoder a use before the piece became
            // withdrawable. That use can only move downstream to a pending copy
            // or a native slot. This is the last reference iff all are finished.
            const bool uploadReady = rp.uploadUse.use_count() == 1;
            bool ready = fenceReady && descReady && consumerReady && uploadReady;
            if (ready) {
                if (rp.arenaIdx < arenas_.size() && arenas_[rp.arenaIdx] &&
                    arenas_[rp.arenaIdx]->generation.load(std::memory_order_acquire) == rp.arenaGen) {
                    try {
                        outUnpins.push_back(UnpinWork{
                            arenas_[rp.arenaIdx]->sparseBuf, rp.arenaOffset, rp.allocBytes});
                        arenas_[rp.arenaIdx]->freeList.Free(rp.arenaOffset, rp.allocBytes);
                    } catch (...) {
                        // Keep the range and its pin paired until the drain can
                        // hand off the unpin outside allocLock_.
                        ready = false;
                    }
                }
            }
            if (ready) {
                ++drained;
            } else {
                if (wp != i) restingPieces_[wp] = std::move(rp);
                ++wp;
            }
        }
        restingPieces_.resize(wp);
        return drained;
    }

    struct DynamicSlab {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        std::byte* mapped = nullptr;
        std::atomic<UINT64> cursor{0ull};
        std::atomic<uint64_t> generation{0ull};
        std::atomic<uint32_t> activeWriters{0u};
    };

    struct DroppedSlab {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        std::byte* mapped = nullptr;
    };

    struct DetachedSlab {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        std::byte* mapped = nullptr;
        uint32_t presentCycles = 0u;
        uint32_t evictCount = 0u;
        ULONGLONG detachTickMs = 0ull;
        ULONGLONG lastEvictTickMs = 0ull;
        bool evictedFromMirror = false;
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
        ~UniqueExclusiveSrwLock() noexcept { Unlock(); }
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
            return static_cast<size_t>(pc_compat::hash::SplitMix64(
                k.cpuAddr ^ (k.copyBytes * pc_compat::hash::kFibHash64Multiplier)));
        }
    };

    struct IndexEntry {
        UINT64 byteOffset = 0ull;
        uint64_t digestLo = 0ull;
        uint64_t digestHi = 0ull;
        uint64_t slabGen = 0ull;
        uint64_t mappingGen = 0ull;
        uint64_t pieceId = 0ull;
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
        uint64_t pieceId = 0ull;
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
    };

    struct LargeStaticSpan {
        UINT64 baseAddr = 0ull;
        UINT64 sizeBytes = 0ull;
        UINT64 slabOffset = 0ull;
        uint64_t slabGen = 0ull;
        uint64_t mappingGen = 0ull;
        uint64_t pieceId = 0ull;
        uint32_t slabIdx = 0u;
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

    struct OverlapProbeChunk {
        UINT64 chunkAddr = 0ull;
        UINT64 chunkLen = 0ull;
        uint64_t expectedHash = 0ull;
        bool valid = false;
    };

    uint64_t CurrentMappingEpoch() const noexcept
    {
        return mapped_identity::MappingGeneration() ^
               localInvalidateEpoch_.load(std::memory_order_acquire);
    }

    static constexpr uint64_t RegionKeyBloomBit(UINT64 regionKey) noexcept
    {
        const uint64_t mixed = (regionKey >> 6u) * 0x9E3779B97F4A7C15ull;
        return 1ull << (mixed >> 58u);
    }

    static void RecomputePromotedBloomLocked(PromotedPageShard& pShard) noexcept
    {
        uint64_t mask = 0ull;
        for (const auto& kv : pShard.pages) mask |= RegionKeyBloomBit(kv.first);
        pShard.bloom.store(mask, std::memory_order_release);
    }

    static void RecomputeRegionBloomLocked(RegionCoalesceShard& rShard) noexcept
    {
        uint64_t mask = 0ull;
        for (const auto& kv : rShard.regions) mask |= RegionKeyBloomBit(kv.first);
        rShard.bloom.store(mask, std::memory_order_release);
    }

    static LargeSpanBounds MakeLargeSpanBounds(const LargeStaticSpan& sp) noexcept
    {
        return LargeSpanBounds{
            sp.baseAddr, sp.sizeBytes, sp.slabOffset,
            sp.slabGen, sp.slabIdx, sp.chunkCount};
    }

    static size_t HashIndexKey(const IndexKey& k) noexcept { return IndexKeyHash{}(k); }

    static void CopyUmaToSlab(UINT64 cpuAddr, std::byte* dstBytes, UINT64 copyBytes) noexcept
    {
        CopyUmaBytesWithPageFallback(cpuAddr, dstBytes, copyBytes, copyBytes);
    }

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
        std::vector<DroppedSlab>& outDropped) noexcept
    {
        if (!resource) return;
        try {
            outDropped.push_back(DroppedSlab{std::move(resource), mapped});
        } catch (...) {
            ReleaseSingleSlab(resource, mapped);
        }
    }

    static void ReleaseDroppedSlabs(std::vector<DroppedSlab>& dropped) noexcept
    {
        for (auto& d : dropped) ReleaseSingleSlab(d.resource, d.mapped);
        dropped.clear();
    }

    static void DetachSlabLocked(DynamicSlab& s, std::vector<DroppedSlab>& outDropped) noexcept
    {
        s.generation.fetch_add(1ull, std::memory_order_release);
        PushDroppedOrRelease(std::move(s.resource), s.mapped, outDropped);
        s.mapped = nullptr;
        s.cursor.store(0ull, std::memory_order_release);
    }

    void QueueDetachedSlabLocked(DynamicSlab& s, std::vector<DroppedSlab>& outFallbackDropped) noexcept
    {
        s.generation.fetch_add(1ull, std::memory_order_release);
        if (s.resource) {
            try {
                detachedSlabs_.push_back(DetachedSlab{
                    std::move(s.resource), s.mapped, 0u, 0u, NowMs(), 0ull, false});
                detachedCount_.store(detachedSlabs_.size(), std::memory_order_release);
                totalDynDetached_.fetch_add(1ull, std::memory_order_relaxed);
                auto& xray = GetPendDecXrayCounters();
                if (xray.enabled.load(std::memory_order_relaxed)) {
                    xray.bufSlabDynDetached.fetch_add(1ull, std::memory_order_relaxed);
                }
            } catch (...) {
                PushDroppedOrRelease(std::move(s.resource), s.mapped, outFallbackDropped);
            }
        }
        s.mapped = nullptr;
        s.cursor.store(0ull, std::memory_order_release);
    }

    size_t CountUnevictedDetachedLocked() const noexcept
    {
        size_t count = 0u;
        for (const auto& d : detachedSlabs_) {
            if (d.resource && !d.evictedFromMirror) ++count;
        }
        return count;
    }

    void ReclaimExclusivelyOwnedDetachedLocked(std::vector<DroppedSlab>& outRelease, bool allowRecycle) noexcept
    {
        size_t wp = 0u;
        for (size_t i = 0u; i < detachedSlabs_.size(); ++i) {
            auto& d = detachedSlabs_[i];
            if (!d.resource) continue;
            if (pc_compat::pool_core::IsComExclusivelyOwned(d.resource.Get())) {
                if (allowRecycle && recycledSlabs_.size() < kMaxRecycledDynamicSlabs) {
                    try {
                        recycledSlabs_.push_back(DroppedSlab{std::move(d.resource), d.mapped});
                        d.mapped = nullptr;
                        continue;
                    } catch (...) {
                    }
                }
                try {
                    outRelease.push_back(DroppedSlab{std::move(d.resource), d.mapped});
                    d.mapped = nullptr;
                    continue;
                } catch (...) {
                }
            }
            if (wp != i) detachedSlabs_[wp] = std::move(d);
            ++wp;
        }
        detachedSlabs_.resize(wp);
        detachedCount_.store(detachedSlabs_.size(), std::memory_order_release);
    }

    bool IsContainerGenLive(bool isDynamic, uint32_t slotIdx, uint64_t expectedGen) const noexcept
    {
        if (expectedGen == 0ull) return false;
        if (isDynamic) {
            return slotIdx < kDynamicSlabCount &&
                   dynamicSlabs_[slotIdx].generation.load(std::memory_order_acquire) == expectedGen;
        }
        return slotIdx < kMaxSparseArenas &&
               arenaGens_[slotIdx].load(std::memory_order_acquire) == expectedGen;
    }

    bool TryGrabLiveEntry(
        bool isDynamic, uint32_t slotIdx, uint64_t expectedGen, uint64_t pieceId,
        Microsoft::WRL::ComPtr<ID3D12Resource>& outRes,
        ScarlettDescriptorBridge::UmaBackingSpan& outBacking) noexcept
    {
        if (!IsContainerGenLive(isDynamic, slotIdx, expectedGen)) {
            return false;
        }
        SharedSrwLockGuard lock(allocLock_);
        if (!IsContainerGenLive(isDynamic, slotIdx, expectedGen)) {
            return false;
        }
        if (isDynamic) {
            auto& s = dynamicSlabs_[slotIdx];
            if (!s.resource) return false;
            outRes = s.resource;
            return true;
        }
        if (pieceId == 0ull || slotIdx >= arenas_.size() || !arenas_[slotIdx] || !arenas_[slotIdx]->sparseBuf) {
            return false;
        }
        const auto lit = livePieces_.find(pieceId);
        if (lit == livePieces_.end() || lit->second.mutatedSuperseded) {
            return false;
        }
        outRes = arenas_[slotIdx]->sparseBuf->ResourceComPtr();
        if (outRes) {
            outBacking = ScarlettDescriptorBridge::UmaBackingSpan::FromBytes(
                lit->second.cpuAddr, lit->second.copyBytes);
            outBacking.retired = lit->second.retired;
        }
        return outRes != nullptr;
    }

    static bool IsSingleViewSpanCompletelyUnmapped(UINT64 startVa, UINT64 byteSize) noexcept
    {
        if (startVa == 0ull || byteSize == 0ull || byteSize > (UINT64_MAX - startVa)) {
            return false;
        }
        constexpr UINT64 kStepBytes = 65536ull;
        const UINT64 endVa = startVa + byteSize;
        UINT64 addr = startVa;
        while (addr < endVa) {
            uma_page_cache_detail::PageQueryResult pq{};
            if (uma_page_cache_detail::QueryUmaPageCached(addr, /*allow4kLookup=*/true, pq) &&
                pq.state != 0u) {
                if (pq.state != MEM_FREE && pq.state != MEM_RESERVE) {
                    return false;
                }
                const UINT64 nextPage = (addr & ~(kStepBytes - 1ull)) + kStepBytes;
                addr = (nextPage > addr) ? nextPage : endVa;
            } else {
                MEMORY_BASIC_INFORMATION mbi{};
                if (::VirtualQuery(reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(addr)),
                                   &mbi, sizeof(mbi)) == 0u) {
                    const UINT64 nextPage = (addr & ~(kStepBytes - 1ull)) + kStepBytes;
                    addr = (nextPage > addr) ? nextPage : endVa;
                    continue;
                }
                if (mbi.State != MEM_FREE && mbi.State != MEM_RESERVE) {
                    return false;
                }
                const UINT64 regionBase = static_cast<UINT64>(reinterpret_cast<uintptr_t>(mbi.BaseAddress));
                const UINT64 regionEnd = (mbi.RegionSize > 0u && mbi.RegionSize <= (UINT64_MAX - regionBase))
                    ? (regionBase + mbi.RegionSize)
                    : endVa;
                addr = (regionEnd > addr) ? regionEnd : endVa;
            }
        }
        // Also probe the exact final byte in case sub-64K page granularity differs at tail.
        const UINT64 tailByte = endVa - 1ull;
        if ((tailByte >> 16u) != (startVa >> 16u) || byteSize > 4096ull) {
            uma_page_cache_detail::PageQueryResult tailPq{};
            if (uma_page_cache_detail::QueryUmaPageCached(tailByte, /*allow4kLookup=*/true, tailPq) &&
                tailPq.state != 0u) {
                if (tailPq.state != MEM_FREE && tailPq.state != MEM_RESERVE) {
                    return false;
                }
            } else {
                MEMORY_BASIC_INFORMATION tailMbi{};
                if (::VirtualQuery(reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(tailByte)),
                                   &tailMbi, sizeof(tailMbi)) != 0u &&
                    tailMbi.State != MEM_FREE && tailMbi.State != MEM_RESERVE) {
                    return false;
                }
            }
        }
        return true;
    }

    static bool IsUmaSpanCompletelyUnmapped(UINT64 va, UINT64 byteSize) noexcept
    {
        if (!IsSingleViewSpanCompletelyUnmapped(va, byteSize)) {
            return false;
        }
        const UINT64 aliasVa = TranslateScarlettUmaAliasCached(va);
        if (aliasVa != 0ull && aliasVa != va && byteSize <= (UINT64_MAX - aliasVa)) {
            if (!IsSingleViewSpanCompletelyUnmapped(aliasVa, byteSize)) {
                return false;
            }
        }
        return true;
    }

    void ClearMetadataShardsForRanges(
        const std::pair<UINT64, UINT64>* ranges,
        size_t count,
        std::vector<std::pair<UINT64, UINT64>>* outExpanded,
        bool bumpMappingEpoch) noexcept
    {
        if (bumpMappingEpoch) {
            localInvalidateEpoch_.fetch_add(1ull, std::memory_order_release);
        }
        if (outExpanded) {
            try {
                outExpanded->reserve(count * 2u);
            } catch (...) {
            }
        }
        const auto invalidateMetadataOne = [&](UINT64 startAddr, UINT64 endAddr) noexcept {
            if (startAddr >= endAddr) return;
            if (outExpanded) {
                try {
                    outExpanded->emplace_back(startAddr, endAddr);
                } catch (...) {
                }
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
                            if (rShard.regions.erase(p) != 0u) {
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
                    if (erasedAny) RecomputePromotedBloomLocked(pShard);
                }
                for (auto& rShard : regionShards_) {
                    if (rShard.bloom.load(std::memory_order_acquire) == 0ull) continue;
                    ExclusiveSrwLockGuard guard(rShard.lock);
                    bool erasedAny = false;
                    for (auto it = rShard.regions.begin(); it != rShard.regions.end();) {
                        if (it->first >= firstPage && it->first <= lastPage) {
                            it = rShard.regions.erase(it);
                            erasedAny = true;
                        } else {
                            ++it;
                        }
                    }
                    if (erasedAny) RecomputeRegionBloomLocked(rShard);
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
                for (size_t si = 0u; si < kLargeSpanShardCount; ++si) invalidateLargeShard(si);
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
            invalidateMetadataOne(s, e);
            const UINT64 alias = TranslateScarlettUmaAliasCached(s);
            if (alias != 0ull && alias != s && (e - s) <= (UINT64_MAX - alias)) {
                invalidateMetadataOne(alias, alias + (e - s));
            }
        }
    }

    void EraseIndexKeys(const std::vector<IndexKey>& keys) noexcept
    {
        for (const auto& k : keys) {
            if (k.cpuAddr == 0ull || k.copyBytes == 0ull) continue;
            auto& shard = indexShards_[HashIndexKey(k) & (kIndexShardCount - 1u)];
            ExclusiveSrwLockGuard guard(shard.lock);
            const auto it = shard.entries.find(k);
            if (it != shard.entries.end() && !it->second.isDynamic) {
                shard.entries.erase(it);
            }
        }
    }

    uint64_t QueueDescriptorPurgeRanges(
        const std::vector<std::pair<UINT64, UINT64>>& ranges,
        bool forInPlaceMutation = false) noexcept
    {
        if (ranges.empty()) {
            return 0ull;
        }
        ExclusiveSrwLockGuard lock(descPurgeLock_);
        auto& targetVec = forInPlaceMutation
            ? pendingMutationRebindRanges_
            : pendingDescriptorPurgeRanges_;
        for (const auto& r : ranges) {
            if (r.first >= r.second) continue;
            try {
                if (targetVec.size() < kMaxPendingDescriptorPurgeRanges) {
                    targetVec.push_back(r);
                } else {
                    auto& tail = targetVec.back();
                    tail.first = (std::min)(tail.first, r.first);
                    tail.second = (std::max)(tail.second, r.second);
                }
            } catch (...) {
                break;
            }
        }
        return targetVec.empty() ? 0ull : nextDescriptorPurgeSeq_;
    }

    void UnindexStaticPiecePagesLocked(uint64_t pieceId, UINT64 firstPage, UINT64 endPage) noexcept
    {
        for (UINT64 page = firstPage; page < endPage; ++page) {
            const auto pit = pageToPieces_.find(page);
            if (pit == pageToPieces_.end()) continue;
            auto& ids = pit->second;
            ids.erase(std::remove(ids.begin(), ids.end(), pieceId), ids.end());
            if (ids.empty()) pageToPieces_.erase(pit);
        }
    }

    void ReserveStaticRetirementSlotLocked()
    {
        // An accepted live piece already owns room for its resting record.
        // Withdrawal can thus remain allocation-free even with GPU work in flight.
        const size_t occupied = restingPieces_.size() + livePieces_.size();
        if (occupied == restingPieces_.capacity()) {
            const size_t remaining = restingPieces_.max_size() - occupied;
            if (remaining == 0u) throw std::bad_alloc{};
            const size_t growth = (std::min)((std::max)(occupied / 2u, size_t{1u}), remaining);
            restingPieces_.reserve(occupied + growth);
        }
    }

    bool RetireStaticPieceLocked(
        uint64_t pieceId,
        UINT64 retireFence,
        uint64_t requiredPurgeSeq,
        const ConsumerFenceSnapshot& consumerFences = ConsumerFenceSnapshot{},
        IndexKey* outRetiredKey = nullptr) noexcept
    {
        const auto it = livePieces_.find(pieceId);
        if (it == livePieces_.end()) {
            return false;
        }
        const LivePiece& lp = it->second;
        assert(restingPieces_.size() + livePieces_.size() <= restingPieces_.capacity());
        restingPieces_.push_back(RestingPiece{
            lp.arenaIdx, lp.arenaGen, lp.arenaOffset, lp.allocBytes,
            retireFence, requiredPurgeSeq, consumerFences, lp.uploadUse});
        if (outRetiredKey) {
            *outRetiredKey = IndexKey{lp.cpuAddr, lp.copyBytes};
        }
        lp.retired->store(true, std::memory_order_release);
        UnindexStaticPiecePagesLocked(
            pieceId, lp.cpuAddr >> 16u, ((lp.cpuAddr + lp.copyBytes - 1ull) >> 16u) + 1ull);
        livePieces_.erase(it);
        return true;
    }

    void RetireStaticPieceById(uint64_t pieceId, bool fromMutation) noexcept
    {
        if (pieceId == 0ull || pc_compat::pool_core::IsProcessShuttingDown()) return;
        if (fromMutation) {
            // In-place CPU mutation while the VA remains mapped & readable: supersede metadata
            // and notify descriptor mirrors so new draws route to the dynamic tier, but KEEP
            // the old static GPU slice immutable until XMem unmaps the VA (so live bindless
            // direct shader-visible SRV slots can never read overwritten geometry bytes).
            UINT64 mutAddr = 0ull;
            UINT64 mutBytes = 0ull;
            {
                ExclusiveSrwLockGuard lock(allocLock_);
                const auto it = livePieces_.find(pieceId);
                if (it == livePieces_.end() || it->second.mutatedSuperseded) {
                    return;
                }
                it->second.mutatedSuperseded = true;
                mutAddr = it->second.cpuAddr;
                mutBytes = it->second.copyBytes;
            }
            mutatedRetired_.fetch_add(1ull, std::memory_order_relaxed);
            if (mutAddr != 0ull && mutBytes != 0ull && mutBytes <= (UINT64_MAX - mutAddr)) {
                const std::pair<UINT64, UINT64> mutRange{mutAddr, mutAddr + mutBytes};
                std::vector<std::pair<UINT64, UINT64>> expandedMut;
                ClearMetadataShardsForRanges(&mutRange, 1u, &expandedMut, /*bumpMappingEpoch=*/false);
                EraseIndexKeys(std::vector<IndexKey>{IndexKey{mutAddr, mutBytes}});
                static_cast<void>(QueueDescriptorPurgeRanges(expandedMut, /*forInPlaceMutation=*/true));
            }
            return;
        }
        // Failed-upload rollback (slice was never returned to any caller or descriptor).
        ID3D12Device* const dev = ownerDevice_.load(std::memory_order_acquire);
        const auto cq = dev ? pc_compat::memory::SparseCopyQueueRegistry::Instance().Find(dev) : nullptr;
        const UINT64 retireFence = cq ? cq->EmittedFenceForRetirement() : 0ull;
        const auto consumerFences = SnapshotActiveConsumerFences(dev);
        ExclusiveSrwLockGuard lock(allocLock_);
        static_cast<void>(RetireStaticPieceLocked(
            pieceId, retireFence, 0ull, consumerFences));
    }

    void PruneDeadShardEntries(size_t si) noexcept
    {
        std::vector<std::pair<IndexKey, uint64_t>> checkIdx;
        {
            auto& shard = indexShards_[si];
            ExclusiveSrwLockGuard guard(shard.lock);
            for (auto it = shard.entries.begin(); it != shard.entries.end();) {
                if (!IsContainerGenLive(it->second.isDynamic, it->second.slabIdx, it->second.slabGen)) {
                    it = shard.entries.erase(it);
                } else {
                    if (!it->second.isDynamic && it->second.pieceId != 0ull) {
                        try {
                            checkIdx.emplace_back(it->first, it->second.pieceId);
                        } catch (...) {
                        }
                    }
                    ++it;
                }
            }
        }
        if (!checkIdx.empty()) {
            std::vector<IndexKey> deadKeys;
            {
                SharedSrwLockGuard lock(allocLock_);
                for (const auto& [k, pid] : checkIdx) {
                    const auto lit = livePieces_.find(pid);
                    if (lit == livePieces_.end() || lit->second.mutatedSuperseded) {
                        try {
                            deadKeys.push_back(k);
                        } catch (...) {
                        }
                    }
                }
            }
            if (!deadKeys.empty()) {
                auto& shard = indexShards_[si];
                ExclusiveSrwLockGuard guard(shard.lock);
                for (const auto& k : deadKeys) {
                    const auto it = shard.entries.find(k);
                    if (it != shard.entries.end() && !it->second.isDynamic) {
                        shard.entries.erase(it);
                    }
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
                    if (!IsContainerGenLive(false, it->second.slabIdx, it->second.slabGen)) {
                        it = pShard.pages.erase(it);
                        erasedAny = true;
                    } else {
                        ++it;
                    }
                }
                if (erasedAny) RecomputePromotedBloomLocked(pShard);
            }
        }
    }

    bool AllocateStaticSparsePiece(
        ID3D12Device* device,
        UINT64 uploadAddr,
        UINT64 uploadBytes,
        UINT64 alignMod,
        UINT64 alignRem,
        uint64_t curMappingGen,
        Microsoft::WRL::ComPtr<ID3D12Resource>& outRes,
        UINT64& outOffset,
        uint32_t& outArenaIdx,
        uint64_t& outArenaGen,
        uint64_t& outPieceId,
        std::shared_ptr<pc_compat::memory::SparseCopyQueue>& outCopyQueue,
        std::shared_ptr<pc_compat::memory::SparseCopyQueue::StagedRangeUse>& outUploadUse,
        ScarlettDescriptorBridge::UmaBackingSpan& outBacking) noexcept
    {
        outRes.Reset();
        outOffset = 0ull;
        outArenaIdx = 0u;
        outArenaGen = 0ull;
        outPieceId = 0ull;
        outCopyQueue.reset();
        outUploadUse.reset();
        if (!device || uploadBytes == 0ull || uploadBytes > UINT64_MAX - uploadAddr || alignMod == 0ull) {
            return false;
        }
        const UINT64 allocBytes = pc_compat::memory::AlignUpU64(uploadBytes, kUnitBytes);
        UINT64 effMod = alignMod;
        UINT64 effRem = alignRem % alignMod;
        if (effRem == 0ull && effMod <= kUnitBytes && (kUnitBytes % effMod) == 0ull) {
            effMod = kUnitBytes;
        }

        std::shared_ptr<pc_compat::memory::SparseBuffer> chosenSparse;
        uint32_t chosenIdx = 0u;
        uint64_t chosenGen = 0ull;
        UINT64 chosenOffset = 0ull;

        // Pass 1 (P08-B): Lowest-index arena first, recycled holes inside ALREADY-MAPPED
        // sparse chunks only (O(1) bitmask pre-skip + bounded segregated bin lookup;
        // zero new 2 MiB tile maps, avoids waking unmapped chunks, lets upper arenas drain).
        auto tryAllocMappedLocked = [&]() noexcept -> bool {
            for (size_t i = 0u; i < arenas_.size(); ++i) {
                auto& a = arenas_[i];
                if (!a || !a->sparseBuf || !a->freeList.HasRecycledBlockAtLeast(allocBytes)) continue;
                const auto* const sb = a->sparseBuf.get();
                UINT64 off = 0ull;
                if (a->freeList.AllocateCongruentOldestFirstFiltered(
                        allocBytes, effMod, effRem, /*allowVirgin=*/false,
                        [sb](UINT64 start, UINT64 size) noexcept {
                            return sb->IsRangeFullyMapped(start, size);
                        },
                        off)) {
                    chosenSparse = a->sparseBuf;
                    chosenIdx = static_cast<uint32_t>(i);
                    chosenGen = a->generation.load(std::memory_order_acquire);
                    chosenOffset = off;
                    return true;
                }
            }
            return false;
        };

        // Pass 2 (P08-B): Lowest-index arena first, recycled holes before virgin tail.
        auto tryAllocAnyExistingLocked = [&]() noexcept -> bool {
            for (size_t i = 0u; i < arenas_.size(); ++i) {
                auto& a = arenas_[i];
                if (!a || !a->sparseBuf || !a->freeList.HasAnyBlockAtLeast(allocBytes)) continue;
                UINT64 off = 0ull;
                if (a->freeList.AllocateCongruentOldestFirst(
                        allocBytes, effMod, effRem, off, /*allowVirgin=*/true)) {
                    chosenSparse = a->sparseBuf;
                    chosenIdx = static_cast<uint32_t>(i);
                    chosenGen = a->generation.load(std::memory_order_acquire);
                    chosenOffset = off;
                    return true;
                }
            }
            return false;
        };

        auto tryAllocExistingLocked = [&]() noexcept -> bool {
            return tryAllocMappedLocked() || tryAllocAnyExistingLocked();
        };

        // Declared BEFORE UniqueExclusiveSrwLock so any early return unlocks allocLock_
        // before running SparseBuffer::UnpinRange (preserving strict lock ordering).
        std::vector<UnpinWork> preArenaUnpins;
        ULONGLONG preArenaDrainMs = 0ull;
        struct ScopeUnpinFlusher {
            std::vector<UnpinWork>& unpins;
            ULONGLONG& drainMs;
            void Flush() noexcept
            {
                for (const auto& u : unpins) {
                    if (u.sparseBuf) {
                        u.sparseBuf->UnpinRange(u.offset, u.size, drainMs);
                    }
                }
                unpins.clear();
            }
            ~ScopeUnpinFlusher() noexcept { Flush(); }
        } unpinFlusher{preArenaUnpins, preArenaDrainMs};

        auto drainRestingLocked = [&](UniqueExclusiveSrwLock& lock, ULONGLONG nowMs) noexcept -> bool {
            lock.Unlock();
            const auto copyQueue = pc_compat::memory::SparseCopyQueueRegistry::Instance().Find(device);
            const UINT64 completedCopyFence = copyQueue ? copyQueue->CompletedFence() : UINT64_MAX;
            const bool purgeGateActive = descriptorPurgeConsumerActive_.load(std::memory_order_acquire);
            const uint64_t ackedPurge = ackedDescriptorPurgeSeq_.load(std::memory_order_acquire);
            lock.Lock();
            if (ownerDevice_.load(std::memory_order_relaxed) != device) {
                return false;
            }
            lastPreAllocDrainMs_ = nowMs;
            preArenaDrainMs = nowMs;
            static_cast<void>(DrainMaturedRestingPiecesLocked(
                completedCopyFence, purgeGateActive, ackedPurge, preArenaUnpins));
            return true;
        };

        {
            UniqueExclusiveSrwLock lock(allocLock_);
            if (ownerDevice_.load(std::memory_order_relaxed) != device) {
                return false;
            }
            constexpr ULONGLONG kPreAllocDrainThrottleMs = 8ull;
            bool allocated = tryAllocMappedLocked();
            bool drainedThisCall = false;
            // Opportunistically drain matured restingPieces_ before mapping unmapped/virgin chunks.
            if (!allocated && !restingPieces_.empty()) {
                const ULONGLONG nowMs = NowMs();
                if (nowMs >= lastPreAllocDrainMs_ &&
                    (nowMs - lastPreAllocDrainMs_) >= kPreAllocDrainThrottleMs) {
                    lastPreAllocDrainMs_ = nowMs;
                    if (!drainRestingLocked(lock, nowMs)) {
                        return false;
                    }
                    drainedThisCall = true;
                    allocated = tryAllocMappedLocked();
                }
            }
            if (!allocated) {
                allocated = tryAllocAnyExistingLocked();
            }
            // P08-B: Always drain ready restingPieces_ BEFORE opening a new 256 MiB arena so
            // mid-frame retirements recycle into existing arenas instead of sprawling Arena #6.
            if (!allocated && !drainedThisCall && !restingPieces_.empty()) {
                const ULONGLONG nowMs = NowMs();
                if (!drainRestingLocked(lock, nowMs)) {
                    return false;
                }
                allocated = tryAllocExistingLocked();
            }
            if (!allocated) {
                if (arenas_.size() >= kMaxSparseArenas) {
                    return false;
                }
                lock.Unlock();
                unpinFlusher.Flush();
                auto createdSb = pc_compat::memory::SparseBuffer::Create(
                    device,
                    kSparseArenaBytes,
                    pc_compat::memory::SparseBufferClass::Geometry,
                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_COMMON);
                if (!createdSb) {
                    return false;
                }
                auto createdArena = std::make_shared<SparseArena>();
                createdArena->sparseBuf = std::move(createdSb);
                createdArena->freeList.Reset(kSparseArenaBytes);
                const uint64_t newGen = nextArenaGen_.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
                createdArena->generation.store(newGen, std::memory_order_release);

                std::shared_ptr<SparseArena> discardArena;
                lock.Lock();
                if (ownerDevice_.load(std::memory_order_relaxed) != device) {
                    discardArena = std::move(createdArena);
                    lock.Unlock();
                    discardArena.reset();
                    return false;
                }
                if (tryAllocExistingLocked()) {
                    discardArena = std::move(createdArena);
                } else if (arenas_.size() < kMaxSparseArenas &&
                           createdArena->freeList.AllocateCongruentOldestFirst(allocBytes, effMod, effRem, chosenOffset)) {
                    chosenIdx = static_cast<uint32_t>(arenas_.size());
                    chosenGen = newGen;
                    chosenSparse = createdArena->sparseBuf;
                    try {
                        arenas_.push_back(std::move(createdArena));
                        arenaGens_[chosenIdx].store(newGen, std::memory_order_release);
                    } catch (...) {
                        lock.Unlock();
                        return false;
                    }
                } else {
                    discardArena = std::move(createdArena);
                    lock.Unlock();
                    discardArena.reset();
                    return false;
                }
                if (discardArena) {
                    lock.Unlock();
                    discardArena.reset();
                }
            }
        }

        // Pin physical 2 MiB chunks outside allocLock_ BEFORE flushing drained unpins so reused
        // chunks never transiently drop to pinCount == 0 while another thread trims idle chunks.
        const bool pinned = chosenSparse && chosenSparse->PinRange(chosenOffset, allocBytes);
        unpinFlusher.Flush();
        if (!pinned) {
            ExclusiveSrwLockGuard lock(allocLock_);
            if (chosenIdx < arenas_.size() && arenas_[chosenIdx] &&
                arenas_[chosenIdx]->generation.load(std::memory_order_acquire) == chosenGen) {
                arenas_[chosenIdx]->freeList.Free(chosenOffset, allocBytes);
            }
            return false;
        }

        // Register LivePiece under allocLock_.
        uint64_t pid = 0ull;
        bool registered = false;
        {
            ExclusiveSrwLockGuard lock(allocLock_);
            if (ownerDevice_.load(std::memory_order_relaxed) == device &&
                chosenIdx < arenas_.size() && arenas_[chosenIdx] &&
                arenas_[chosenIdx]->generation.load(std::memory_order_acquire) == chosenGen) {
                pid = nextPieceId_++;
                const UINT64 firstPage = uploadAddr >> 16u;
                const UINT64 pageEnd = ((uploadAddr + uploadBytes - 1ull) >> 16u) + 1ull;
                UINT64 page = firstPage;
                try {
#ifdef BOXPCXS_TEST_FAULT_INJECTION
                    const auto injectedFailure = std::exchange(
                        g_sparsePieceRegistrationFailure, SparsePieceRegistrationFailureForTest::None);
                    if (injectedFailure == SparsePieceRegistrationFailureForTest::RetirementStorage) {
                        throw std::bad_alloc{};
                    }
#endif
                    ReserveStaticRetirementSlotLocked();
                    auto retired = std::make_shared<std::atomic<bool>>(false);
                    auto uploadUse = std::make_shared<pc_compat::memory::SparseCopyQueue::StagedRangeUse>();
                    livePieces_.emplace(pid, LivePiece{
                        pid, chosenIdx, chosenGen, chosenOffset, allocBytes,
                        uploadAddr, uploadBytes, curMappingGen, false, retired, uploadUse});
                    for (; page < pageEnd; ++page) {
                        auto& ids = pageToPieces_[page];
#ifdef BOXPCXS_TEST_FAULT_INJECTION
                        if (injectedFailure == SparsePieceRegistrationFailureForTest::MiddlePageIndex &&
                            page == firstPage + (pageEnd - firstPage) / 2ull) {
                            throw std::bad_alloc{};
                        }
#endif
                        ids.push_back(pid);
                    }
                    outBacking = ScarlettDescriptorBridge::UmaBackingSpan::FromBytes(uploadAddr, uploadBytes);
                    outBacking.retired = std::move(retired);
                    // Establish the writer's use before releasing allocLock_.
                    outUploadUse = std::move(uploadUse);
                    registered = true;
                } catch (...) {
                    // Some earlier pages may already contain the piece. The current
                    // page may have an empty node if its vector could not append.
                    UnindexStaticPiecePagesLocked(pid, firstPage, (std::min)(page + 1ull, pageEnd));
                    livePieces_.erase(pid);
                    arenas_[chosenIdx]->freeList.Free(chosenOffset, allocBytes);
                }
            }
        }
        if (!registered) {
            chosenSparse->UnpinRange(chosenOffset, allocBytes);
            return false;
        }

        outRes = chosenSparse->ResourceComPtr();
        outOffset = chosenOffset;
        outArenaIdx = chosenIdx;
        outArenaGen = chosenGen;
        outPieceId = pid;
        outCopyQueue = chosenSparse->CopyQueue();
        return outRes != nullptr && outCopyQueue != nullptr;
    }

    static HRESULT CreateMappedDynamicSlab(
        ID3D12Device* device,
        const std::shared_ptr<pc_compat::PhysicalMemoryAccount>& account,
        Microsoft::WRL::ComPtr<ID3D12Resource>& outRes,
        std::byte*& outMapped) noexcept
    {
        outRes.Reset();
        outMapped = nullptr;
        const D3D12_HEAP_PROPERTIES heap{
            D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        const D3D12_RESOURCE_DESC desc{
            D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, kSlabBytes, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
            D3D12_RESOURCE_FLAG_NONE};
        Microsoft::WRL::ComPtr<ID3D12Resource> created;
        const HRESULT hr = device->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
            nullptr, IID_PPV_ARGS(created.GetAddressOf()));
        if (FAILED(hr) || !created) {
            return FAILED(hr) ? hr : E_FAIL;
        }
        const D3D12_RANGE noRead{0u, 0u};
        void* mapped = nullptr;
        const HRESULT mapHr = created->Map(0u, &noRead, &mapped);
        if (FAILED(mapHr) || !mapped) {
            return FAILED(mapHr) ? mapHr : E_FAIL;
        }
        if (account) {
            const HRESULT tagHr = account->TagCommittedResource(
                device, created.Get(), heap, pc_compat::PhysicalMemoryPool::Upload,
                kSlabBytes, pc_compat::PhysicalBackingConsumer::SparseGeometry);
            if (FAILED(tagHr)) {
                created->Unmap(0u, nullptr);
                return tagHr;
            }
        }
        outRes = std::move(created);
        outMapped = static_cast<std::byte*>(mapped);
        return S_OK;
    }

    bool AllocateDynamicSlice(
        const void* ownerResolver,
        UINT64 ownerEpoch,
        QueryAccountFn queryAccountFn,
        ID3D12Device* device,
        UINT64 copyBytes,
        UINT64 alignMod,
        UINT64 alignRem,
        Microsoft::WRL::ComPtr<ID3D12Resource>& outRes,
        std::byte*& outMapped,
        UINT64& outOffset,
        uint32_t& outSlabIdx,
        uint64_t& outSlabGen,
        SlabWriterGuard& outWriterGuard) noexcept
    {
        if (alignMod == 0ull || copyBytes > kSlabBytes) return false;
        alignRem %= alignMod;
        auto alignUpCongruent = [&](UINT64 v, UINT64& outOff) noexcept -> bool {
            const UINT64 curRem = v % alignMod;
            const UINT64 delta = (alignRem >= curRem) ? (alignRem - curRem) : (alignMod - (curRem - alignRem));
            if (delta > kSlabBytes || v > kSlabBytes - delta) return false;
            outOff = v + delta;
            return true;
        };

        // A resolver or epoch change can keep the same desktop device.
        // Check the complete identity under allocLock_ after every drop.
        const auto sameOwner = [&]() noexcept {
            return ownerResolver_.load(std::memory_order_relaxed) == ownerResolver &&
                   ownerDevice_.load(std::memory_order_relaxed) == device &&
                   ownerEpoch_.load(std::memory_order_relaxed) == ownerEpoch;
        };
        // Shared-lock CAS fast path for concurrent recording threads.
        {
            SharedSrwLockGuard readLock(allocLock_);
            if (sameOwner()) {
                const size_t dynIdx = activeDynamicSlab_ % kDynamicSlabCount;
                DynamicSlab& cur = dynamicSlabs_[dynIdx];
                if (cur.resource && cur.mapped) {
                    UINT64 curPos = cur.cursor.load(std::memory_order_relaxed);
                    for (;;) {
                        UINT64 off = 0ull;
                        if (!alignUpCongruent(curPos, off) || copyBytes > kSlabBytes - off) {
                            break;
                        }
                        if (cur.cursor.compare_exchange_weak(
                                curPos, off + copyBytes,
                                std::memory_order_acq_rel, std::memory_order_relaxed)) {
                            cur.activeWriters.fetch_add(1u, std::memory_order_acq_rel);
                            outWriterGuard = SlabWriterGuard(&cur.activeWriters);
                            outRes = cur.resource;
                            outMapped = cur.mapped;
                            outOffset = off;
                            outSlabIdx = static_cast<uint32_t>(dynIdx);
                            outSlabGen = cur.generation.load(std::memory_order_acquire);
                            return true;
                        }
                    }
                }
            }
        }

        UniqueExclusiveSrwLock lock(allocLock_);
        for (size_t attempt = 0u; attempt < kDynamicSlabCount * 2u; ++attempt) {
            if (!sameOwner()) return false;
            const size_t idx = activeDynamicSlab_ % kDynamicSlabCount;
            DynamicSlab& cur = dynamicSlabs_[idx];
            if (!cur.resource) {
                if (!recycledSlabs_.empty()) {
                    cur.resource = std::move(recycledSlabs_.back().resource);
                    cur.mapped = recycledSlabs_.back().mapped;
                    recycledSlabs_.pop_back();
                    cur.cursor.store(0ull, std::memory_order_release);
                    cur.generation.fetch_add(1ull, std::memory_order_release);
                } else {
                    lock.Unlock();
                    Microsoft::WRL::ComPtr<ID3D12Resource> created;
                    std::byte* mapped = nullptr;
                    // Query the calling resolver outside allocLock_, never
                    // dereference another request's replaceable pool owner.
                    std::shared_ptr<pc_compat::PhysicalMemoryAccount> account;
                    if (queryAccountFn) queryAccountFn(ownerResolver, account);
                    const HRESULT hr = CreateMappedDynamicSlab(device, account, created, mapped);
                    lock.Lock();
                    if (FAILED(hr) || !created || !mapped) return false;
                    if (!sameOwner()) {
                        lock.Unlock();
                        ReleaseSingleSlab(created, mapped);
                        return false;
                    }
                    if (!cur.resource) {
                        cur.resource = std::move(created);
                        cur.mapped = mapped;
                        cur.cursor.store(0ull, std::memory_order_release);
                        cur.generation.fetch_add(1ull, std::memory_order_release);
                    } else if (recycledSlabs_.size() < kMaxRecycledDynamicSlabs) {
                        try {
                            recycledSlabs_.push_back(DroppedSlab{std::move(created), mapped});
                        } catch (...) {
                            lock.Unlock();
                            ReleaseSingleSlab(created, mapped);
                            lock.Lock();
                        }
                    } else {
                        lock.Unlock();
                        ReleaseSingleSlab(created, mapped);
                        lock.Lock();
                    }
                }
            }
            if (!sameOwner()) return false;
            const UINT64 curPos = cur.cursor.load(std::memory_order_relaxed);
            UINT64 off = 0ull;
            if (cur.resource && cur.mapped && alignUpCongruent(curPos, off) && copyBytes <= kSlabBytes - off) {
                cur.cursor.store(off + copyBytes, std::memory_order_release);
                cur.activeWriters.fetch_add(1u, std::memory_order_acq_rel);
                outWriterGuard = SlabWriterGuard(&cur.activeWriters);
                outRes = cur.resource;
                outMapped = cur.mapped;
                outOffset = off;
                outSlabIdx = static_cast<uint32_t>(idx);
                outSlabGen = cur.generation.load(std::memory_order_acquire);
                return true;
            }
            size_t reusableIdx = kDynamicSlabCount;
            size_t detachableIdx = kDynamicSlabCount;
            for (size_t step = 1u; step < kDynamicSlabCount; ++step) {
                const size_t cand = (idx + step) % kDynamicSlabCount;
                const DynamicSlab& cs = dynamicSlabs_[cand];
                if (cs.activeWriters.load(std::memory_order_acquire) != 0u) continue;
                if (!cs.resource || pc_compat::pool_core::IsComExclusivelyOwned(cs.resource.Get())) {
                    reusableIdx = cand;
                    break;
                }
                if (detachableIdx == kDynamicSlabCount) detachableIdx = cand;
            }
            if (reusableIdx < kDynamicSlabCount) {
                activeDynamicSlab_ = reusableIdx;
                DynamicSlab& next = dynamicSlabs_[activeDynamicSlab_];
                next.cursor.store(0ull, std::memory_order_release);
                next.generation.fetch_add(1ull, std::memory_order_release);
            } else if (detachableIdx < kDynamicSlabCount) {
                activeDynamicSlab_ = detachableIdx;
                DynamicSlab& next = dynamicSlabs_[activeDynamicSlab_];
                std::vector<DroppedSlab> fallbackDropped;
                QueueDetachedSlabLocked(next, fallbackDropped);
                const bool emergencyFlush = (CountUnevictedDetachedLocked() >= kEmergencyDetachedCap);
                const void* curOwner = ownerResolver_.load(std::memory_order_relaxed);
                if (!fallbackDropped.empty() || emergencyFlush) {
                    lock.Unlock();
                    if (!fallbackDropped.empty()) ReleaseDroppedSlabs(fallbackDropped);
                    if (emergencyFlush && curOwner) {
                        MaintainOnPresent(curOwner, kEmergencyDetachedCap, true, 0ull, false);
                    }
                    lock.Lock();
                }
            } else {
                return false;
            }
        }
        return false;
    }

    bool FindPromotedStaticPage(UINT64 regionKey, UINT64 cpuAddr, UINT64 copyBytes,
                                UINT64 alignBytes, UploadedSpan& outSpan) const noexcept
    {
        const PromotedPageShard& pShard = promotedPageShards_[regionKey & (kPromotedPageShardCount - 1u)];
        if ((pShard.bloom.load(std::memory_order_acquire) & RegionKeyBloomBit(regionKey)) == 0ull) return false;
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
        if (!IsContainerGenLive(false, sp.slabIdx, sp.slabGen)) return false;
        outSpan = sp;
        return true;
    }

    bool HasLivePromotedStaticPage(UINT64 regionKey) const noexcept
    {
        const PromotedPageShard& pShard = promotedPageShards_[regionKey & (kPromotedPageShardCount - 1u)];
        if ((pShard.bloom.load(std::memory_order_acquire) & RegionKeyBloomBit(regionKey)) == 0ull) return false;
        SharedSrwLockGuard readGuard(const_cast<SRWLOCK&>(pShard.lock));
        const auto it = pShard.pages.find(regionKey);
        return it != pShard.pages.end() && IsContainerGenLive(false, it->second.slabIdx, it->second.slabGen);
    }

    void RecordPromotedStaticPage(UINT64 regionKey, UINT64 pageBaseAddr, UINT64 slabOffset,
                                  uint64_t slabGen, uint64_t mappingGen, uint64_t pieceId,
                                  uint32_t slabIdx,
                                  const std::array<uint64_t, kMaxTrackedChunks>& chunkHashes) noexcept
    {
        PromotedPageShard& pShard = promotedPageShards_[regionKey & (kPromotedPageShardCount - 1u)];
        ExclusiveSrwLockGuard writeGuard(pShard.lock);
        if (pShard.pages.size() >= kMaxPromotedPagesPerShard &&
            pShard.pages.find(regionKey) == pShard.pages.end()) {
            bool erasedAny = false;
            for (auto it = pShard.pages.begin(); it != pShard.pages.end();) {
                if (!IsContainerGenLive(false, it->second.slabIdx, it->second.slabGen)) {
                    it = pShard.pages.erase(it);
                    erasedAny = true;
                } else {
                    ++it;
                }
            }
            if (erasedAny) RecomputePromotedBloomLocked(pShard);
            if (pShard.pages.size() >= kMaxPromotedPagesPerShard) return;
        }
        try {
            pShard.pages[regionKey] = UploadedSpan{
                regionKey, pageBaseAddr, kMaxCoalescedSpanBytes, slabOffset,
                slabGen, mappingGen, pieceId, slabIdx, false, kMaxTrackedChunks, chunkHashes};
            pShard.bloom.fetch_or(RegionKeyBloomBit(regionKey), std::memory_order_release);
        } catch (...) {
        }
    }

    void InvalidatePromotedStaticPage(UINT64 regionKey) noexcept
    {
        PromotedPageShard& pShard = promotedPageShards_[regionKey & (kPromotedPageShardCount - 1u)];
        if ((pShard.bloom.load(std::memory_order_acquire) & RegionKeyBloomBit(regionKey)) == 0ull) return;
        ExclusiveSrwLockGuard writeGuard(pShard.lock);
        if (pShard.pages.erase(regionKey) != 0u) RecomputePromotedBloomLocked(pShard);
    }

    void InsertIndexEntry(IndexShard& shard, const IndexKey& key, const IndexEntry& entry) noexcept
    {
        ExclusiveSrwLockGuard writeGuard(shard.lock);
        if (shard.entries.size() >= kMaxIndexEntriesPerShard &&
            shard.entries.find(key) == shard.entries.end()) {
            for (auto it = shard.entries.begin(); it != shard.entries.end();) {
                if (!IsContainerGenLive(it->second.isDynamic, it->second.slabIdx, it->second.slabGen)) {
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
            if (shard.entries.size() >= kMaxIndexEntriesPerShard && !shard.entries.empty()) {
                shard.entries.erase(shard.entries.begin());
            }
        }
        try {
            shard.entries[key] = entry;
        } catch (...) {
        }
    }

    bool EvaluatePromoteLocked(const RegionState& reg, UINT64 cpuAddr, UINT64 copyBytes) const noexcept
    {
        if (reg.dirtyCount > 0u) return false;
        const UINT64 reqEnd = cpuAddr + copyBytes;
        uint32_t distinctLiveStaticCount = 0u;
        UINT64 distinctLiveStaticBytes = 0ull;
        bool overlapDetected = false;
        for (const UploadedSpan& sp : reg.spans) {
            if (sp.chunkCount == 0u || sp.isDynamic) continue;
            if (!IsContainerGenLive(false, sp.slabIdx, sp.slabGen)) continue;
            if (sp.sizeBytes >= kMaxCoalescedSpanBytes) return false;
            if (sp.baseAddr == cpuAddr && sp.sizeBytes == copyBytes) continue;
            const UINT64 spEnd = sp.baseAddr + sp.sizeBytes;
            if (!overlapDetected) {
                if (cpuAddr < spEnd && sp.baseAddr < reqEnd) {
                    overlapDetected = true;
                } else {
                    for (const UploadedSpan& other : reg.spans) {
                        if (&other == &sp) break;
                        if (other.chunkCount == 0u || other.isDynamic) continue;
                        if (!IsContainerGenLive(false, other.slabIdx, other.slabGen)) continue;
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
        if ((rShard.bloom.load(std::memory_order_acquire) & RegionKeyBloomBit(regionKey)) == 0ull) return false;
        SharedSrwLockGuard readGuard(const_cast<SRWLOCK&>(rShard.lock));
        const auto it = rShard.regions.find(regionKey);
        if (it == rShard.regions.end()) return false;
        const RegionState& reg = it->second;
        outHasDirty = (reg.dirtyCount > 0u);
        const auto& spans = reg.spans;
        const UINT64 reqEnd = cpuAddr + copyBytes;
        for (size_t idx = spans.size(); idx > 0u; --idx) {
            const UploadedSpan& sp = spans[idx - 1u];
            if (sp.chunkCount == 0u) continue;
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
            if (((sp.slabOffset + relOff) % alignBytes) != 0ull) continue;
            if (!IsContainerGenLive(sp.isDynamic, sp.slabIdx, sp.slabGen)) {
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
            if (checkBytes > (std::max)(copyBytes * 2ull, kChunkBytes * 3ull)) continue;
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
        if ((rShard.bloom.load(std::memory_order_acquire) & RegionKeyBloomBit(regionKey)) == 0ull) return false;
        SharedSrwLockGuard readGuard(const_cast<SRWLOCK&>(rShard.lock));
        const auto it = rShard.regions.find(regionKey);
        return it != rShard.regions.end() && it->second.dirtyCount > 0u;
    }

    bool ShouldPromoteStaticRegion(UINT64 regionKey, UINT64 cpuAddr, UINT64 copyBytes) const noexcept
    {
        if (HasLivePromotedStaticPage(regionKey)) return false;
        const RegionCoalesceShard& rShard = regionShards_[regionKey & (kRegionShardCount - 1u)];
        if ((rShard.bloom.load(std::memory_order_acquire) & RegionKeyBloomBit(regionKey)) == 0ull) return false;
        SharedSrwLockGuard readGuard(const_cast<SRWLOCK&>(rShard.lock));
        const auto it = rShard.regions.find(regionKey);
        if (it == rShard.regions.end()) return false;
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
        if (activeMask == 0ull) return false;
        const UINT64 reqEnd = cpuAddr + copyBytes;
        for (UINT64 delta = 0ull; delta <= 4ull; ++delta) {
            if (delta > curBucket) break;
            const UINT64 bucket = curBucket - delta;
            const size_t shardIdx = static_cast<size_t>(bucket & (kLargeSpanShardCount - 1u));
            if ((activeMask & (1ull << shardIdx)) == 0ull) continue;
            const LargeSpanShard& lShard = largeSpanShards_[shardIdx];
            if (lShard.spanCount.load(std::memory_order_acquire) == 0u) continue;
            SharedSrwLockGuard readGuard(const_cast<SRWLOCK&>(lShard.lock));
            const auto& bounds = lShard.bounds;
            for (size_t idx = bounds.size(); idx > 0u; --idx) {
                const LargeSpanBounds& b = bounds[idx - 1u];
                if (b.chunkCount == 0u) continue;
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
                if (((b.slabOffset + relOff) % alignBytes) != 0ull) continue;
                if (!IsContainerGenLive(/*isDynamic=*/false, b.slabIdx, b.slabGen)) continue;
                const UINT64 firstChunk = relOff / kLargeChunkBytes;
                const UINT64 lastChunk = (relOff + copyBytes - 1ull) / kLargeChunkBytes;
                const UINT64 checkEnd = (std::min)((lastChunk + 1ull) * kLargeChunkBytes, b.sizeBytes);
                const UINT64 checkBytes = checkEnd - (firstChunk * kLargeChunkBytes);
                if (checkBytes > (std::max)(copyBytes * 4ull, kLargeChunkBytes * 2ull)) continue;
                outSpan = lShard.spans[idx - 1u];
                return true;
            }
        }
        return false;
    }

    void RecordLargeStaticSpan(UINT64 baseAddr, UINT64 sizeBytes, UINT64 slabOffset,
                               uint64_t slabGen, uint64_t mappingGen, uint64_t pieceId,
                               uint32_t slabIdx,
                               const std::array<uint64_t, kMaxLargeChunks>& chunkHashes,
                               uint16_t chunkCount) noexcept
    {
        const UINT64 bucket = baseAddr >> 20u;
        const size_t shardIdx = static_cast<size_t>(bucket & (kLargeSpanShardCount - 1u));
        LargeSpanShard& lShard = largeSpanShards_[shardIdx];
        ExclusiveSrwLockGuard writeGuard(lShard.lock);
        const LargeStaticSpan incoming{
            baseAddr, sizeBytes, slabOffset, slabGen, mappingGen, pieceId, slabIdx, chunkCount, chunkHashes};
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
            size_t wp = 0u;
            for (size_t i = 0u; i < prevSize; ++i) {
                const auto& b = lShard.bounds[i];
                if (b.chunkCount != 0u && IsContainerGenLive(/*isDynamic=*/false, b.slabIdx, b.slabGen)) {
                    if (wp != i) {
                        lShard.spans[wp] = lShard.spans[i];
                        lShard.bounds[wp] = b;
                    }
                    ++wp;
                }
            }
            if (wp < prevSize) {
                lShard.spans.resize(wp);
                lShard.bounds.resize(wp);
                lShard.spanCount.store(static_cast<uint32_t>(wp), std::memory_order_release);
                if (wp == 0u) largeBucketMask_.fetch_and(~(1ull << shardIdx), std::memory_order_release);
                totalLargeSpans_.fetch_sub(static_cast<uint32_t>(prevSize - wp), std::memory_order_release);
            }
            if (lShard.spans.size() >= kMaxLargeSpansPerShard) {
                lShard.spans[0u] = incoming;
                lShard.bounds[0u] = incomingBounds;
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
            if (lShard.spans.size() > lShard.bounds.size()) lShard.spans.pop_back();
        }
    }

    void PruneRegionShardLocked(RegionCoalesceShard& rShard) noexcept
    {
        bool erasedAny = false;
        for (auto it = rShard.regions.begin(); it != rShard.regions.end();) {
            auto& spans = it->second.spans;
            size_t wp = 0u;
            for (size_t i = 0u; i < spans.size(); ++i) {
                if (spans[i].chunkCount != 0u &&
                    IsContainerGenLive(spans[i].isDynamic, spans[i].slabIdx, spans[i].slabGen)) {
                    if (wp != i) spans[wp] = spans[i];
                    ++wp;
                }
            }
            spans.resize(wp);
            if (spans.empty() && it->second.dirtyCount == 0u) {
                it = rShard.regions.erase(it);
                erasedAny = true;
            } else {
                ++it;
            }
        }
        if (erasedAny) RecomputeRegionBloomLocked(rShard);
    }

    void RecordUploadedSpan(UINT64 regionKey, UINT64 baseAddr, UINT64 sizeBytes,
                            UINT64 slabOffset, uint64_t slabGen, uint64_t mappingGen,
                            uint64_t pieceId, uint32_t slabIdx, bool isDynamic,
                            const std::array<uint64_t, kMaxTrackedChunks>& chunkHashes,
                            uint16_t chunkCount) noexcept
    {
        RegionCoalesceShard& rShard = regionShards_[regionKey & (kRegionShardCount - 1u)];
        ExclusiveSrwLockGuard writeGuard(rShard.lock);
        auto it = rShard.regions.find(regionKey);
        if (it == rShard.regions.end()) {
            if (rShard.regions.size() >= kMaxRegionsPerShard) {
                PruneRegionShardLocked(rShard);
                if (rShard.regions.size() >= kMaxRegionsPerShard) return;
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
                if (existing.baseAddr < newEnd && baseAddr < exEnd) existing.chunkCount = 0u;
            }
        }
        const UploadedSpan incoming{
            regionKey, baseAddr, sizeBytes, slabOffset, slabGen, mappingGen,
            pieceId, slabIdx, isDynamic, chunkCount, chunkHashes};
        for (auto& existing : spans) {
            if (existing.baseAddr == baseAddr && existing.sizeBytes == sizeBytes) {
                existing = incoming;
                return;
            }
        }
        size_t wp = 0u;
        for (size_t i = 0u; i < spans.size(); ++i) {
            if (spans[i].chunkCount != 0u &&
                IsContainerGenLive(spans[i].isDynamic, spans[i].slabIdx, spans[i].slabGen)) {
                if (wp != i) spans[wp] = spans[i];
                ++wp;
            }
        }
        spans.resize(wp);
        if (spans.size() >= kMaxSpansPerRegion) {
            size_t victim = 0u;
            for (size_t i = 1u; i < spans.size(); ++i) {
                if (spans[i].sizeBytes < spans[victim].sizeBytes) victim = i;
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
                if (rShard.regions.size() >= kMaxRegionsPerShard) return;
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
        uint32_t wp = 0u;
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
            if (wp != i) reg.dirty[wp] = cur;
            ++wp;
        }
        if (wp >= kMaxRegionDirtyIntervals) {
            for (uint32_t i = 1u; i < kMaxRegionDirtyIntervals; ++i) {
                reg.dirty[i - 1u] = reg.dirty[i];
            }
            wp = static_cast<uint32_t>(kMaxRegionDirtyIntervals - 1u);
        }
        reg.dirty[wp++] = DirtyInterval{mStart, mEnd};
        reg.dirtyCount = wp;
        outMergedStart = mStart;
        outMergedEnd = mEnd;
    }

    void ClearAllLocked(std::vector<DroppedSlab>& dropped) noexcept
    {
        for (auto& shard : indexShards_) {
            ExclusiveSrwLockGuard g(shard.lock);
            shard.entries.clear();
        }
        for (auto& rShard : regionShards_) {
            ExclusiveSrwLockGuard g(rShard.lock);
            rShard.regions.clear();
            rShard.bloom.store(0ull, std::memory_order_release);
        }
        for (auto& lShard : largeSpanShards_) {
            ExclusiveSrwLockGuard g(lShard.lock);
            const size_t prev = lShard.spans.size();
            lShard.spans.clear();
            lShard.bounds.clear();
            lShard.spanCount.store(0u, std::memory_order_release);
            if (prev > 0u) totalLargeSpans_.fetch_sub(static_cast<uint32_t>(prev), std::memory_order_release);
        }
        largeBucketMask_.store(0ull, std::memory_order_release);
        for (auto& pShard : promotedPageShards_) {
            ExclusiveSrwLockGuard g(pShard.lock);
            pShard.pages.clear();
            pShard.bloom.store(0ull, std::memory_order_release);
        }
        for (size_t i = 0u; i < kMaxSparseArenas; ++i) {
            arenaGens_[i].store(0ull, std::memory_order_release);
        }
        const ULONGLONG nowMs = NowMs();
        for (const auto& [pid, lp] : livePieces_) {
            (void)pid;
            lp.retired->store(true, std::memory_order_release);
            if (lp.arenaIdx < arenas_.size() && arenas_[lp.arenaIdx] && arenas_[lp.arenaIdx]->sparseBuf) {
                arenas_[lp.arenaIdx]->sparseBuf->UnpinRange(lp.arenaOffset, lp.allocBytes, nowMs);
            }
        }
        for (const auto& rp : restingPieces_) {
            if (rp.arenaIdx < arenas_.size() && arenas_[rp.arenaIdx] && arenas_[rp.arenaIdx]->sparseBuf) {
                arenas_[rp.arenaIdx]->sparseBuf->UnpinRange(rp.arenaOffset, rp.allocBytes, nowMs);
            }
        }
        livePieces_.clear();
        pageToPieces_.clear();
        if (!pc_compat::pool_core::IsProcessShuttingDown()) {
            restingPieces_.clear();
        }
        arenas_.clear();

        for (auto& s : dynamicSlabs_) DetachSlabLocked(s, dropped);
        for (auto& r : recycledSlabs_) PushDroppedOrRelease(std::move(r.resource), r.mapped, dropped);
        recycledSlabs_.clear();
        for (auto& d : detachedSlabs_) PushDroppedOrRelease(std::move(d.resource), d.mapped, dropped);
        detachedSlabs_.clear();
        detachedCount_.store(0u, std::memory_order_release);
        totalDynDetached_.store(0ull, std::memory_order_relaxed);
        exactHits_.store(0ull, std::memory_order_relaxed);
        coverHits_.store(0ull, std::memory_order_relaxed);
        largeCoverHits_.store(0ull, std::memory_order_relaxed);
        missStatic_.store(0ull, std::memory_order_relaxed);
        missDynamic_.store(0ull, std::memory_order_relaxed);
        promotedPages_.store(0ull, std::memory_order_relaxed);
        xmemReclaimed_.store(0ull, std::memory_order_relaxed);
        mutatedRetired_.store(0ull, std::memory_order_relaxed);
        copyFenceCompletedValueQueries_.store(0ull, std::memory_order_relaxed);
        staticCopiedBytes_.store(0ull, std::memory_order_relaxed);
        dynamicCopiedBytes_.store(0ull, std::memory_order_relaxed);
        lastSeenXmemGen_.store(0ull, std::memory_order_relaxed);
        lastXmemSweepMs_.store(0ull, std::memory_order_relaxed);
        lastPreAllocDrainMs_ = 0ull;
        presentFrameEpoch_.store(0ull, std::memory_order_relaxed);
        descriptorPurgeConsumerActive_.store(false, std::memory_order_release);
        ackedDescriptorPurgeSeq_.store(0ull, std::memory_order_release);
        {
            ExclusiveSrwLockGuard purgeLock(descPurgeLock_);
            pendingDescriptorPurgeRanges_.clear();
            pendingMutationRebindRanges_.clear();
            nextDescriptorPurgeSeq_ = 1ull;
        }
        localInvalidateEpoch_.fetch_add(1ull, std::memory_order_release);
        metadataPruneCursor_.store(0u, std::memory_order_relaxed);
        xmemSweepBucketCursor_ = 0u;
        activeDynamicSlab_ = 0u;
    }

    void EnsureOwner(const void* ownerResolver,
                     ID3D12Device* device,
                     UINT64 ownerEpoch,
                     QueryEvictFn queryEvictFn,
                     QueryLiveCountsFn queryLiveCountsFn) noexcept
    {
        std::vector<DroppedSlab> dropped;
        ID3D12Device* prevDevice = nullptr;
        {
            ExclusiveSrwLockGuard lock(allocLock_);
            if (ownerResolver_.load(std::memory_order_relaxed) == ownerResolver &&
                ownerDevice_.load(std::memory_order_relaxed) == device &&
                ownerEpoch_.load(std::memory_order_relaxed) == ownerEpoch) {
                if (queryEvictFn) queryEvictFn_.store(queryEvictFn, std::memory_order_release);
                if (queryLiveCountsFn) queryLiveCountsFn_.store(queryLiveCountsFn, std::memory_order_release);
                return;
            }
            prevDevice = ownerDevice_.load(std::memory_order_relaxed);
            ClearAllLocked(dropped);
            ownerResolver_.store(ownerResolver, std::memory_order_relaxed);
            ownerDevice_.store(device, std::memory_order_relaxed);
            queryEvictFn_.store(queryEvictFn, std::memory_order_relaxed);
            queryLiveCountsFn_.store(queryLiveCountsFn, std::memory_order_relaxed);
            ownerEpoch_.store(ownerEpoch, std::memory_order_release);
        }
        ReleaseDroppedSlabs(dropped);
        if (prevDevice && prevDevice != device) {
            bool waitOk = true;
            if (const auto cq = pc_compat::memory::SparseCopyQueueRegistry::Instance().Find(prevDevice)) {
                waitOk = SUCCEEDED(cq->FlushAndWaitCpu());
            }
            if (waitOk) {
                static_cast<void>(pc_compat::memory::CardBufferHeapPool::Instance().TrimEmptyHeaps(prevDevice, 0u));
            }
        }
    }

    std::atomic<const void*> ownerResolver_{nullptr};
    std::atomic<ID3D12Device*> ownerDevice_{nullptr};
    std::atomic<UINT64> ownerEpoch_{0ull};
    std::atomic<QueryEvictFn> queryEvictFn_{nullptr};
    std::atomic<QueryLiveCountsFn> queryLiveCountsFn_{nullptr};
    std::atomic<size_t> detachedCount_{0u};
    std::atomic<uint64_t> localInvalidateEpoch_{0ull};
    std::atomic<UINT64> lastSeenXmemGen_{0ull};
    std::atomic<ULONGLONG> lastXmemSweepMs_{0ull};
    std::atomic<uint64_t> presentFrameEpoch_{0ull};
    std::atomic<bool> descriptorPurgeConsumerActive_{false};
    std::atomic<uint64_t> ackedDescriptorPurgeSeq_{0ull};
    SRWLOCK descPurgeLock_ = SRWLOCK_INIT;
    std::vector<std::pair<UINT64, UINT64>> pendingDescriptorPurgeRanges_;
    std::vector<std::pair<UINT64, UINT64>> pendingMutationRebindRanges_;
    uint64_t nextDescriptorPurgeSeq_ = 1ull;
    std::atomic<uint64_t> nextArenaGen_{1ull};
    std::atomic<uint64_t> totalDynDetached_{0ull};
    std::atomic<uint64_t> exactHits_{0ull};
    std::atomic<uint64_t> coverHits_{0ull};
    std::atomic<uint64_t> largeCoverHits_{0ull};
    std::atomic<uint64_t> missStatic_{0ull};
    std::atomic<uint64_t> missDynamic_{0ull};
    std::atomic<uint64_t> promotedPages_{0ull};
    std::atomic<uint64_t> xmemReclaimed_{0ull};
    std::atomic<uint64_t> mutatedRetired_{0ull};
    std::atomic<uint64_t> copyFenceCompletedValueQueries_{0ull};
    std::atomic<uint64_t> staticCopiedBytes_{0ull};
    std::atomic<uint64_t> dynamicCopiedBytes_{0ull};
#ifdef BOXPCXS_TEST_FAULT_INJECTION
    std::atomic<BufferSlabClockMsFn> clockMsFn_{nullptr};
#endif
    std::array<std::atomic<uint64_t>, kMaxSparseArenas> arenaGens_{};
    SRWLOCK allocLock_ = SRWLOCK_INIT;
    std::vector<std::shared_ptr<SparseArena>> arenas_;
    uint64_t nextPieceId_ = 1ull;
    std::unordered_map<uint64_t, LivePiece> livePieces_;
    std::unordered_map<UINT64, std::vector<uint64_t>> pageToPieces_;
    std::vector<RestingPiece> restingPieces_;
    ULONGLONG lastPreAllocDrainMs_ = 0ull;
    size_t xmemSweepBucketCursor_ = 0u;
    std::array<DynamicSlab, kDynamicSlabCount> dynamicSlabs_{};
    std::vector<DroppedSlab> recycledSlabs_;
    std::vector<DetachedSlab> detachedSlabs_;
    size_t activeDynamicSlab_ = 0u;
    std::atomic<uint32_t> metadataPruneCursor_{0u};
    std::atomic<uint32_t> totalLargeSpans_{0u};
    std::atomic<uint64_t> largeBucketMask_{0ull};
    std::array<IndexShard, kIndexShardCount> indexShards_{};
    std::array<RegionCoalesceShard, kRegionShardCount> regionShards_{};
    std::array<LargeSpanShard, kLargeSpanShardCount> largeSpanShards_{};
    std::array<PromotedPageShard, kPromotedPageShardCount> promotedPageShards_{};
};

UINT64 TrimUmaBufferSlabPoolForOwner(
    const void* ownerResolver, bool fullReset, bool aggressive, bool urgentDetached) noexcept
{
    return UmaSparseGeometryPool::Instance().TrimIdle(
        ownerResolver, fullReset, aggressive, urgentDetached);
}

void FlushUmaBufferSlabPoolDetachedForOwner(const void* ownerResolver, UINT64 curXmemGen) noexcept
{
    static_cast<void>(UmaSparseGeometryPool::Instance().MaintainOnPresent(
        ownerResolver, 0u, true, curXmemGen, /*fromPresentBoundary=*/true));
}

void InvalidateUmaBufferSlabPoolRanges(const std::pair<UINT64, UINT64>* ranges, size_t count) noexcept
{
    UmaSparseGeometryPool::Instance().InvalidateRanges(ranges, count);
}

void RetireUnmappedUmaBufferSlabRanges(
    const std::pair<UINT64, UINT64>* ranges, size_t count, bool verifyWithdrawn) noexcept
{
    UmaSparseGeometryPool::Instance().RetireUnmappedRanges(ranges, count, verifyWithdrawn);
}

UINT64 DrainUmaBufferSlabDescriptorPurgeRanges(
    std::vector<std::pair<UINT64, UINT64>>& outUnmapPurgeRanges,
    std::vector<std::pair<UINT64, UINT64>>* outMutationRebindRanges) noexcept
{
    return UmaSparseGeometryPool::Instance().DrainDescriptorPurgeRanges(
        outUnmapPurgeRanges, outMutationRebindRanges);
}

void AcknowledgeUmaBufferSlabDescriptorPurge(UINT64 purgeSeq) noexcept
{
    UmaSparseGeometryPool::Instance().AcknowledgeDescriptorPurge(purgeSeq);
}

#ifdef BOXPCXS_TEST_FAULT_INJECTION
void SetUmaBufferSlabPoolClock(BufferSlabClockMsFn fn) noexcept
{
    UmaSparseGeometryPool::Instance().SetClock(fn);
}

SparsePieceRegistrationFailureForTest SetSparsePieceRegistrationFailureForTest(
    SparsePieceRegistrationFailureForTest failure) noexcept
{
    return std::exchange(g_sparsePieceRegistrationFailure, failure);
}

size_t CountSparsePiecePageReferencesForTest() noexcept
{
    return UmaSparseGeometryPool::Instance().CountSparsePiecePageReferencesForTest();
}
#endif

UINT64 GetUmaBufferSlabBytes() noexcept
{
    return UmaSparseGeometryPool::kSlabBytes;
}

UmaBufferSlabPoolStats SnapshotUmaBufferSlabPoolStats() noexcept
{
    return UmaSparseGeometryPool::Instance().SnapshotStats();
}

HRESULT FlushSparseGeometryUploadsCpuWait(ID3D12Device* device) noexcept
{
    return UmaSparseGeometryPool::Instance().FlushPendingUploadsCpuWait(device);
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
    if (viewDim == D3D12_SRV_DIMENSION_BUFFER && srv_backing::ReadU32(viewPtr, 0x18u) == 0u &&
        srv_backing::ReadU32(resPtr, 0x00u) == D3D12_RESOURCE_DIMENSION_BUFFER) {
        D3D12_SHADER_RESOURCE_VIEW_DESC input{};
        std::memcpy(&input, viewPtr, sizeof(input));
        input.Format = srv_backing::TranslateScarlettSrvFormat(rawViewFmt);
        if (IsExplicitEmptyRawBufferView(input)) {
            // The title VA is irrelevant: neither the real backing nor the null-VA fallback buffer is needed.
            out.desc = MakeNullRawBufferSrvDesc(mapping);
            bufNullDesc_.fetch_add(1u, std::memory_order_relaxed);
            return finishDecode(S_OK);
        }
    }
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
        out.resource.Reset();
        out.useDefaultDesc = false;
        out.desc = MakeNullRawBufferSrvDesc(mapping);
        bufNullDesc_.fetch_add(1u, std::memory_order_relaxed);
        return S_OK;
    }

    if (viewFmt == DXGI_FORMAT_UNKNOWN) {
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
                                     UINT64 resolvedOffset,
                                     std::atomic<UINT64>& counter,
                                     ScarlettDescriptorBridge::UmaBackingSpan backing = {}) noexcept -> HRESULT {
        out.resource = std::move(res);
        out.useDefaultDesc = false;
        out.desc.Format = viewFmt;
        out.desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        out.desc.Shader4ComponentMapping = mapping;
        out.desc.Buffer = {descFirstElem, descNumElems, effectiveStride, effectiveFlags};
        srv_backing::SetDecodedBufferMeta(
            outBufMeta, titleAddr, resByteSize, effectiveFirstElement, metaNumElems,
            effectiveStride, effectiveFlags, resolvedOffset);
        if (outBufMeta) outBufMeta->umaBacking = std::move(backing);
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
                    static_cast<UINT>(count), resolved.offset,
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
                                effectiveNumElements, effectiveNumElements, resolved.offset,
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
                                resolved.offset);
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
                                            effectiveNumElements, effectiveNumElements, resolved.offset,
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
                                            resolved.offset);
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
            effectiveStride, effectiveFlags, 0ull);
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
        viewByteSpan > 0ull && viewByteSpan <= srv_backing::UmaSparseGeometryPool::kMaxSlabBufferBytes) {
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
                ScarlettDescriptorBridge::UmaBackingSpan slabBacking{};
                const UINT64 slabOwnerEpoch = umaTextureResolverEpoch_.load(std::memory_order_acquire);
                static const srv_backing::UmaSparseGeometryPool::QueryEvictFn queryEvict =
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
                static const srv_backing::UmaSparseGeometryPool::QueryLiveCountsFn queryLiveCounts =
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
                static const srv_backing::UmaSparseGeometryPool::QueryAccountFn queryAccount =
                    [](const void* ownerPtr, std::shared_ptr<pc_compat::PhysicalMemoryAccount>& outAccount) noexcept {
                        outAccount.reset();
                        if (!ownerPtr) {
                            return;
                        }
                        const auto* resolver = static_cast<const ScarlettSrvBackingResolver*>(ownerPtr);
                        std::lock_guard<std::mutex> lock(resolver->mutex_);
                        outAccount = resolver->vramBudget_;
                    };
                if (effectiveNumElems > 0u && sliceBytes > 0ull &&
                    srv_backing::UmaSparseGeometryPool::Instance().Acquire(
                        this, device_.Get(), slabOwnerEpoch, queryEvict, queryLiveCounts, queryAccount,
                        cpuWindowAddr, sliceBytes, elemBytes, effectiveFlags, slabBuf, slabFirstElem, slabBacking) &&
                    slabBuf) {
                    return finishBufferSrv(
                        std::move(slabBuf), slabFirstElem, effectiveNumElems, effectiveNumElems,
                        0ull, bufUmaUpload_, std::move(slabBacking));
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
                    return finishBufferSrv(std::move(uploadBuf), 0ull, count, count, 0ull, bufUmaUpload_,
                        ScarlettDescriptorBridge::UmaBackingSpan::FromBytes(cpuWindowAddr, sliceBytes));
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
                        effectiveNumElements, 0ull, bufUmaUpload_,
                        ScarlettDescriptorBridge::UmaBackingSpan::FromBytes(
                            cpuBaseAddr + effectiveFirstElement * static_cast<UINT64>(elemBytes), viewByteSpan));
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
                        std::move(uploadBuf), 0ull, effectiveNumElems, effectiveNumElems, 0ull, bufUmaUpload_,
                        ScarlettDescriptorBridge::UmaBackingSpan::FromBytes(cpuWindowAddr, sliceBytes));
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
        return S_OK;
    }

    return E_FAIL;
}

// Tracked GPU writes only. Title RT/UAV flags declare writability; they do
// not prove the target native already holds texels written under its own
// layout, so they are not a layout-equivalence proof.
inline bool HasTrackedGpuWriteProof(ID3D12Resource* native, ID3D12Resource* proxy) noexcept
{
    ID3D12Resource* proofNative = native;
    if (!proofNative && proxy) {
        if (auto* const proofProxy = ScarlettResource::TryFromResource(proxy)) {
            proofNative = proofProxy->NativeResourceIfMaterialized();
        }
    }
    return proofNative &&
        GpuWrittenResourceTracker::Instance().IsRangeWritten(proofNative, 0ull, UINT64_MAX);
}

// A 3D exact-base redirect reinterprets the guest payload through the
// target's logical layout. Without tracked GPU writes, the layouts must be
// explicitly equal. D3D12_TEXTURE_LAYOUT_UNKNOWN on either side is treated
// as different: ResolveScarlettSwizzleMode only infers a mode for UNKNOWN
// descriptors (a policy for new UAV writes, a 4KB_S fallback for read-only
// volumes), so inferred equality is not proof of a shared address equation.
// Non-3D dimensions are unaffected.
inline bool Is3dLayoutRedirectAdmissible(const D3D12_RESOURCE_DESC& srcDesc,
                                         const D3D12_RESOURCE_DESC& dstDesc,
                                         bool dstGpuWritten) noexcept
{
    if (srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) return true;
    if (dstGpuWritten) return true;
    if (dstDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) return false;
    if (srcDesc.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN ||
        dstDesc.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN) {
        return false;
    }
    const XG_SWIZZLE_MODE srcMode = ResolveScarlettSwizzleMode(srcDesc);
    return srcMode != XG_SWIZZLE_MODE_INVALID &&
        srcMode == ResolveScarlettSwizzleMode(dstDesc);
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
    // Guest resource descriptor fields for logical-layout comparison. A
    // short resBuf leaves Layout UNKNOWN, which the 3D redirect gate treats
    // as different rather than assuming an inferred mode.
    D3D12_RESOURCE_DESC guestResDesc{};
    guestResDesc.Dimension = expectedDim;
    guestResDesc.Width = reqResWidth;
    guestResDesc.Height = reqResHeight;
    guestResDesc.DepthOrArraySize = static_cast<UINT16>(reqResDepthOrArray);
    guestResDesc.MipLevels = reqResMips;
    guestResDesc.Format = (resRead >= 0x24)
        ? static_cast<DXGI_FORMAT>(srv_backing::ReadU32(resBuf, 0x20)) : DXGI_FORMAT_UNKNOWN;
    guestResDesc.SampleDesc.Count = (resRead >= 0x28) ? srv_backing::ReadU32(resBuf, 0x24) : 1u;
    guestResDesc.Layout = (resRead >= 0x30)
        ? static_cast<D3D12_TEXTURE_LAYOUT>(srv_backing::ReadU32(resBuf, 0x2C))
        : D3D12_TEXTURE_LAYOUT_UNKNOWN;
    guestResDesc.Flags = (resRead >= 0x34)
        ? static_cast<D3D12_RESOURCE_FLAGS>(srv_backing::ReadU32(resBuf, 0x30))
        : D3D12_RESOURCE_FLAG_NONE;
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
                const bool gpuTargetLayoutAdmissible =
                    expectedDim != D3D12_RESOURCE_DIMENSION_TEXTURE3D ||
                    Is3dLayoutRedirectAdmissible(guestResDesc, gpuTarget.scarlettDesc,
                        HasTrackedGpuWriteProof(gpuTarget.native.Get(), gpuTarget.proxy.Get()));
                if ((directlyCompatible || validAliasTwin || unavailableTitleAlias) &&
                    gpuTargetLayoutAdmissible) {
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
                // A resolved entry whose title descriptor is identical to the
                // guest descriptor is the source itself, not a redirect to a
                // co-located target, so the layout gate does not apply. A
                // co-located UAV target differs in Flags (and usually Layout
                // resolution), so it still goes through the gate.
                const bool resolvedIsGuestSelf =
                    resolved.scarlettDesc.Dimension == guestResDesc.Dimension &&
                    resolved.scarlettDesc.Width == guestResDesc.Width &&
                    resolved.scarlettDesc.Height == guestResDesc.Height &&
                    resolved.scarlettDesc.DepthOrArraySize == guestResDesc.DepthOrArraySize &&
                    resolved.scarlettDesc.MipLevels == guestResDesc.MipLevels &&
                    resolved.scarlettDesc.Format == guestResDesc.Format &&
                    resolved.scarlettDesc.SampleDesc.Count == guestResDesc.SampleDesc.Count &&
                    resolved.scarlettDesc.Layout == guestResDesc.Layout &&
                    resolved.scarlettDesc.Flags == guestResDesc.Flags;
                const bool layout3dRejected =
                    !resolvedIsGuestSelf &&
                    expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE3D &&
                    !Is3dLayoutRedirectAdmissible(guestResDesc, resolved.scarlettDesc,
                        HasTrackedGpuWriteProof(resolved.native.Get(), resolved.proxy.Get()));
                if (layout3dRejected) {
                    // The register-resolved target may not reinterpret the
                    // guest payload. Clear the active-target UMA skip set
                    // above so the independent upload below runs instead of
                    // the placeholder path.
                    skipUmaMaterializeForActiveRtDsUav = false;
                }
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
                const bool hasPackedAliasGuestDesc = isGpuWrittenTarget && matchesGeometry &&
                    resRead >= sizeof(D3D12_RESOURCE_DESC) &&
                    (hdrMode == PackedHdrSrvMode::DirectCast || hdrMode == PackedHdrSrvMode::BitCopy);
                D3D12_RESOURCE_DESC authoredResource;
                D3D12_SHADER_RESOURCE_VIEW_DESC authoredView;
                if (hasPackedAliasGuestDesc) {
                    std::memcpy(&authoredResource, resBuf, sizeof(authoredResource));
                    std::memcpy(&authoredView, viewBuf, sizeof(authoredView));
                }
                const bool packedAliasLayoutMismatch = hasPackedAliasGuestDesc &&
                    srv_backing::PackedHdrAliasHasDifferentGuestSubresource(
                        resolved.scarlettDesc, authoredResource, authoredView);
                const auto packedAliasMipCount = [&](const D3D12_RESOURCE_DESC& backingDesc) {
                    if (!hasPackedAliasGuestDesc || reqMipLevels != UINT_MAX) return reqMipLevels;
                    const UINT boundedMips = BoundPackedAliasAllMipCount(
                        authoredResource, EffectiveResourceMipLevels(backingDesc), authoredView);
                    return boundedMips ? boundedMips : reqMipLevels;
                };
                const bool canCopyPackedHdr = hdrMode == PackedHdrSrvMode::BitCopy &&
                    matchesGeometry && !packedAliasLayoutMismatch && !isMsaaOrDepthSrv &&
                    CanCopyPackedHdrSrv(resolved.desc);
                const bool canCopyOtherAlias = hdrMode == PackedHdrSrvMode::Default &&
                    !(resolved.desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) &&
                    srv_backing::NeedsCrossFormatGpuAliasTwin(
                        resolved.desc.Format, desiredFmt, resolved.scarlettDesc.Format,
                        resolved.desc.SampleDesc.Count, isGpuWrittenTarget);
                if (!layout3dRejected &&
                    device_ &&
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
                                srcNativeDesc, desiredFmt, reqViewDim, mapping, reqMostDetailedMip,
                                packedAliasMipCount(srcNativeDesc), reqField18, reqField1C, viewBuf, out.desc);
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
                                twinDesc, desiredFmt, reqViewDim, mapping, reqMostDetailedMip,
                                packedAliasMipCount(twinDesc), reqField18, reqField1C, viewBuf, out.desc);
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
                if (!layout3dRejected &&
                    (hdrMode == PackedHdrSrvMode::Default ||
                    (((hdrMode == PackedHdrSrvMode::DirectCast && !packedAliasLayoutMismatch) ||
                      hdrMode == PackedHdrSrvMode::ColorStandIn) && matchesGeometry))) {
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
                            isStandIn ? MapRgb9e5StandInComponents(mapping) : mapping, reqMostDetailedMip,
                            isDirectCast ? packedAliasMipCount(resolved.desc) : reqMipLevels,
                            reqField18, reqField1C, viewBuf, out.desc);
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
                if (!layout3dRejected &&
                    isGpuWrittenTarget && hdrMode != PackedHdrSrvMode::Default) {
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
    if (xrayOn) {
        const INT64 dt = srv_backing::QueryPendDecQpcNow() - tTexPh0;
        xray.texPhCnt.fetch_add(1ull, std::memory_order_relaxed);
        if (dt > 0LL) xray.texPhTicks.fetch_add(static_cast<UINT64>(dt), std::memory_order_relaxed);
    }
    return S_OK;
}

} // namespace pc_compat
