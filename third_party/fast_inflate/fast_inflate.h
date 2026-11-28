#pragma once

#include "libdeflate.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace fast_inflate_detail {

struct ThreadLocalDecompressor {
    libdeflate_decompressor* handle = nullptr;

    ThreadLocalDecompressor() noexcept
        : handle(libdeflate_alloc_decompressor()) {}

    ~ThreadLocalDecompressor() {
        if (handle) {
            libdeflate_free_decompressor(handle);
            handle = nullptr;
        }
    }

    ThreadLocalDecompressor(const ThreadLocalDecompressor&) = delete;
    ThreadLocalDecompressor& operator=(const ThreadLocalDecompressor&) = delete;
};

inline libdeflate_decompressor* GetThreadLocalDecompressor() noexcept {
    thread_local ThreadLocalDecompressor tlsDecompressor;
    return tlsDecompressor.handle;
}

// 8-bit bit reversal table for fast canonical Huffman code reversal.
inline constexpr std::array<uint8_t, 256> MakeBitRev8() {
    std::array<uint8_t, 256> t{};
    for (int i = 0; i < 256; ++i) {
        uint8_t v = static_cast<uint8_t>(i);
        uint8_t r = 0;
        for (int b = 0; b < 8; ++b) {
            r = static_cast<uint8_t>((r << 1) | (v & 1u));
            v >>= 1;
        }
        t[static_cast<size_t>(i)] = r;
    }
    return t;
}

inline constexpr auto kBitRev8 = MakeBitRev8();

inline uint32_t ReverseBits(uint32_t code, int len) {
    uint32_t r = (uint32_t(kBitRev8[code & 0xFFu]) << 8) | uint32_t(kBitRev8[(code >> 8) & 0xFFu]);
    return r >> (16 - len);
}

// Fast LSB-first bit reader with 64-bit buffer and exact byte tracking.
// Invariant: all bits at position >= bitCount in bitBuf are strictly 0.
struct BitReader {
    const uint8_t* start = nullptr;
    const uint8_t* ptr = nullptr;
    const uint8_t* end = nullptr;
    uint64_t bitBuf = 0;
    int bitCount = 0;

    BitReader(const uint8_t* data, size_t len, size_t initialOffset = 0)
        : start(data), ptr(data + initialOffset), end(data + len) {}

    inline void Refill() {
        if (bitCount < 32) {
            if (static_cast<size_t>(end - ptr) >= 4u) {
                uint32_t v;
                std::memcpy(&v, ptr, 4);
                bitBuf |= (uint64_t(v) << bitCount);
                ptr += 4;
                bitCount += 32;
            } else {
                while (bitCount <= 56 && ptr < end) {
                    bitBuf |= (uint64_t(*ptr++) << bitCount);
                    bitCount += 8;
                }
            }
        }
    }

#if defined(_MSC_VER) && !defined(__clang__)
    // Prevent MSVC 14.51 /O2 SSA optimizer from confusing pre-shift and post-shift
    // bitBuf registers when ReadBits() is inlined into PartialZlibInflateImpl().
    __declspec(noinline)
#endif
    inline bool ReadBits(int n, uint32_t& out) {
        if (bitCount < n) {
            Refill();
            if (bitCount < n) return false;
        }
        out = static_cast<uint32_t>(bitBuf & ((1ULL << n) - 1ULL));
        bitBuf >>= n;
        bitCount -= n;
        return true;
    }

    inline void DropBits(int n) {
        bitBuf >>= n;
        bitCount -= n;
    }

    inline void AlignToByte() {
        int drop = bitCount & 7;
        bitBuf >>= drop;
        bitCount -= drop;
    }

    // Only valid after AlignToByte() or when bitCount is a multiple of 8.
    inline size_t ExactBytePos() const {
        return static_cast<size_t>(ptr - start) - static_cast<size_t>(bitCount >> 3);
    }

    inline bool ReadAlignedBytes(uint8_t* dst, size_t count) {
        AlignToByte();
        while (count > 0 && bitCount >= 8) {
            *dst++ = static_cast<uint8_t>(bitBuf & 0xFFu);
            bitBuf >>= 8;
            bitCount -= 8;
            --count;
        }
        if (count > 0) {
            if (static_cast<size_t>(end - ptr) < count) return false;
            std::memcpy(dst, ptr, count);
            ptr += count;
        }
        return true;
    }

    inline bool ReadAlignedU16LE(uint16_t& out) {
        uint8_t b[2];
        if (!ReadAlignedBytes(b, 2)) return false;
        out = static_cast<uint16_t>(uint32_t(b[0]) | (uint32_t(b[1]) << 8));
        return true;
    }

    inline bool ReadAlignedU32BE(uint32_t& out) {
        uint8_t b[4];
        if (!ReadAlignedBytes(b, 4)) return false;
        out = (uint32_t(b[0]) << 24) | (uint32_t(b[1]) << 16) | (uint32_t(b[2]) << 8) | uint32_t(b[3]);
        return true;
    }
};

// Two-level fast Huffman lookup table.
// Entry format (uint32_t):
//   Direct symbol (bit 31 == 0): (symbol << 8) | codeLen  (codeLen == 0 means invalid)
//   Subtable link (bit 31 == 1): 0x80000000u | (subOffset << 8) | subBits
template <int RootBits, size_t MaxTableEntries>
struct HuffmanTable {
    static constexpr uint32_t kRootSize = 1u << RootBits;
    static constexpr uint32_t kRootMask = kRootSize - 1u;
    static constexpr int kMaxCodeLen = 15;

    uint32_t entries[MaxTableEntries]{};

    bool Build(const uint8_t* lengths, int numSymbols, bool allowEmptyOrSingle) {
        int count[kMaxCodeLen + 1]{};
        int maxLen = 0;
        int totalValid = 0;

        for (int i = 0; i < numSymbols; ++i) {
            int len = lengths[i];
            if (len > kMaxCodeLen) return false;
            if (len > 0) {
                ++count[len];
                ++totalValid;
                if (len > maxLen) maxLen = len;
            }
        }

        std::memset(entries, 0, kRootSize * sizeof(uint32_t));

        if (totalValid == 0) {
            return allowEmptyOrSingle;
        }

        // Kraft inequality check.
        int left = 1;
        for (int len = 1; len <= kMaxCodeLen; ++len) {
            left <<= 1;
            left -= count[len];
            if (left < 0) return false;
        }
        if (left > 0 && !(allowEmptyOrSingle && totalValid == 1 && maxLen == 1)) {
            return false;
        }

        // Compute canonical starting code for each length.
        uint32_t nextCode[kMaxCodeLen + 1]{};
        uint32_t code = 0;
        for (int len = 1; len <= kMaxCodeLen; ++len) {
            code = (code + static_cast<uint32_t>(count[len - 1])) << 1;
            nextCode[len] = code;
        }

        // Track max code length under each RootBits prefix for codes > RootBits.
        uint8_t subMaxLen[kRootSize]{};
        struct LongSym {
            uint16_t sym;
            uint16_t revCode;
            uint8_t len;
        };
        LongSym longSyms[320];
        int numLong = 0;

        for (int sym = 0; sym < numSymbols; ++sym) {
            int len = lengths[sym];
            if (len == 0) continue;

            uint32_t c = nextCode[len]++;
            uint32_t rev = ReverseBits(c, len);

            if (len <= RootBits) {
                uint32_t entry = (static_cast<uint32_t>(sym) << 8) | static_cast<uint32_t>(len);
                uint32_t step = 1u << len;
                for (uint32_t idx = rev; idx < kRootSize; idx += step) {
                    entries[idx] = entry;
                }
            } else {
                uint32_t prefix = rev & kRootMask;
                if (len > subMaxLen[prefix]) subMaxLen[prefix] = static_cast<uint8_t>(len);
                if (numLong >= 320) return false;
                longSyms[numLong++] = { static_cast<uint16_t>(sym), static_cast<uint16_t>(rev), static_cast<uint8_t>(len) };
            }
        }

        // Allocate subtables for prefixes that have codes longer than RootBits.
        uint32_t nextFree = kRootSize;
        for (uint32_t prefix = 0; prefix < kRootSize; ++prefix) {
            if (subMaxLen[prefix] == 0) continue;
            uint32_t subBits = static_cast<uint32_t>(subMaxLen[prefix] - RootBits);
            uint32_t subSize = 1u << subBits;
            if (nextFree + subSize > MaxTableEntries) return false;
            std::memset(entries + nextFree, 0, subSize * sizeof(uint32_t));
            entries[prefix] = 0x80000000u | (nextFree << 8) | subBits;
            nextFree += subSize;
        }

        // Fill subtable entries.
        for (int i = 0; i < numLong; ++i) {
            const LongSym& ls = longSyms[i];
            uint32_t prefix = ls.revCode & kRootMask;
            uint32_t link = entries[prefix];
            uint32_t subOff = (link >> 8) & 0x7FFFFFu;
            uint32_t subBits = link & 0xFFu;
            uint32_t subSize = 1u << subBits;

            uint32_t suffixLen = static_cast<uint32_t>(ls.len - RootBits);
            uint32_t suffix = static_cast<uint32_t>(ls.revCode) >> RootBits;
            uint32_t entry = (static_cast<uint32_t>(ls.sym) << 8) | suffixLen;
            uint32_t step = 1u << suffixLen;
            for (uint32_t idx = suffix; idx < subSize; idx += step) {
                entries[subOff + idx] = entry;
            }
        }

        return true;
    }

    inline bool Decode(BitReader& br, uint32_t& outSym) const {
        if (br.bitCount < 15) {
            br.Refill();
        }
        uint32_t entry = entries[br.bitBuf & kRootMask];
        if ((entry & 0x80000000u) == 0) {
            int len = static_cast<int>(entry & 0xFFu);
            if (len == 0 || br.bitCount < len) return false;
            outSym = entry >> 8;
            br.DropBits(len);
            return true;
        }

        if (br.bitCount < RootBits) return false;
        uint32_t subOff = (entry >> 8) & 0x7FFFFFu;
        uint32_t subBits = entry & 0xFFu;
        uint32_t subMask = (1u << subBits) - 1u;
        uint32_t subIdx = static_cast<uint32_t>((br.bitBuf >> RootBits) & subMask);
        uint32_t subEntry = entries[subOff + subIdx];
        int subLen = static_cast<int>(subEntry & 0xFFu);
        int totalLen = RootBits + subLen;
        if (subLen == 0 || br.bitCount < totalLen) return false;
        outSym = subEntry >> 8;
        br.DropBits(totalLen);
        return true;
    }
};

using LitLenTable = HuffmanTable<9, 2048>;
using DistTable = HuffmanTable<9, 1024>;
using CodeLenTable = HuffmanTable<7, 256>;

struct FixedTables {
    LitLenTable litLen;
    DistTable dist;

    FixedTables() {
        uint8_t ll[288];
        for (int i = 0; i <= 143; ++i) ll[i] = 8;
        for (int i = 144; i <= 255; ++i) ll[i] = 9;
        for (int i = 256; i <= 279; ++i) ll[i] = 7;
        for (int i = 280; i <= 287; ++i) ll[i] = 8;
        litLen.Build(ll, 288, false);

        uint8_t dl[32];
        for (int i = 0; i < 32; ++i) dl[i] = 5;
        dist.Build(dl, 32, false);
    }
};

inline const FixedTables& GetFixedTables() {
    static const FixedTables kFixed;
    return kFixed;
}

inline uint32_t ComputeAdler32(const uint8_t* data, size_t len) {
    constexpr uint32_t kMod = 65521u;
    constexpr size_t kNmax = 5552;
    uint32_t s1 = 1u;
    uint32_t s2 = 0u;
    size_t i = 0;
    while (i < len) {
        size_t chunk = (std::min)(len - i, kNmax);
        const uint8_t* p = data + i;
        for (size_t j = 0; j < chunk; ++j) {
            s1 += p[j];
            s2 += s1;
        }
        s1 %= kMod;
        s2 %= kMod;
        i += chunk;
    }
    return (s2 << 16) | s1;
}

inline constexpr uint16_t kLenBase[29] = {
    3, 4, 5, 6, 7, 8, 9, 10,
    11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115,
    131, 163, 195, 227, 258
};

inline constexpr uint8_t kLenExtra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0,
    1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4,
    5, 5, 5, 5, 0
};

inline constexpr uint16_t kDistBase[30] = {
    1, 2, 3, 4, 5, 7, 9, 13,
    17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073,
    4097, 6145, 8193, 12289, 16385, 24577
};

inline constexpr uint8_t kDistExtra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2,
    3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10,
    11, 11, 12, 12, 13, 13
};

inline constexpr uint8_t kCodeLenOrder[19] = {
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
};

inline bool InflateHuffmanBlock(
    BitReader& br,
    const LitLenTable& litLenTable,
    const DistTable& distTable,
    std::vector<uint8_t>& out,
    size_t maxOutBytes,
    bool stopImmediatelyAtMax,
    bool& hitMaxOut)
{
    for (;;) {
        uint32_t sym = 0;
        if (!litLenTable.Decode(br, sym)) return false;

        if (sym < 256u) {
            if (out.size() >= maxOutBytes) {
                hitMaxOut = true;
                return true;
            }
            out.push_back(static_cast<uint8_t>(sym));
            if (stopImmediatelyAtMax && out.size() >= maxOutBytes) {
                hitMaxOut = true;
                return true;
            }
            continue;
        }

        if (sym == 256u) {
            return true; // End of block
        }

        if (sym > 285u) return false;
        uint32_t lenIdx = sym - 257u;
        uint32_t matchLen = kLenBase[lenIdx];
        uint8_t lextra = kLenExtra[lenIdx];
        if (lextra > 0) {
            uint32_t eb = 0;
            if (!br.ReadBits(lextra, eb)) return false;
            matchLen += eb;
        }

        uint32_t distSym = 0;
        if (!distTable.Decode(br, distSym)) return false;
        if (distSym >= 30u) return false;

        uint32_t dist = kDistBase[distSym];
        uint8_t dextra = kDistExtra[distSym];
        if (dextra > 0) {
            uint32_t eb = 0;
            if (!br.ReadBits(dextra, eb)) return false;
            dist += eb;
        }

        size_t curSize = out.size();
        if (dist == 0 || dist > curSize) return false;

        size_t remainBudget = (curSize < maxOutBytes) ? (maxOutBytes - curSize) : 0;
        bool willTruncate = (matchLen > remainBudget);
        size_t copyLen = willTruncate ? remainBudget : size_t(matchLen);

        if (copyLen > 0) {
            out.resize(curSize + copyLen);
            uint8_t* dst = out.data() + curSize;
            const uint8_t* src = dst - dist;

            if (dist == 1) {
                std::memset(dst, src[0], copyLen);
            } else if (dist >= copyLen) {
                std::memcpy(dst, src, copyLen);
            } else if (dist >= 8) {
                size_t copied = 0;
                while (copied + 8 <= copyLen) {
                    std::memcpy(dst + copied, src + copied, 8);
                    copied += 8;
                }
                while (copied < copyLen) {
                    dst[copied] = src[copied];
                    ++copied;
                }
            } else {
                for (size_t i = 0; i < copyLen; ++i) {
                    dst[i] = src[i];
                }
            }
        }

        if (willTruncate || (stopImmediatelyAtMax && out.size() >= maxOutBytes)) {
            hitMaxOut = true;
            return true;
        }
    }
}

// Streaming partial/prefix fallback invoked only when libdeflate hits
// LIBDEFLATE_INSUFFICIENT_SPACE at maxOutBytes (e.g. header peeking a larger stream)
// or if libdeflate decompressor allocation fails.
inline bool PartialZlibInflateImpl(
    const uint8_t* src,
    size_t srcLen,
    std::vector<uint8_t>& out,
    size_t maxOutBytes,
    size_t* outBytesConsumed,
    bool allowPartial)
{
    out.clear();
    if (outBytesConsumed) *outBytesConsumed = 0;
    const size_t initialReserve = (std::min)(
        maxOutBytes,
        (std::max)((std::min)(srcLen * 2, size_t(262144)), size_t(4096)));
    if (out.capacity() < initialReserve) {
        out.reserve(initialReserve);
    }

    BitReader br(src, srcLen, 2);
    LitLenTable dynLitLen;
    DistTable dynDist;
    CodeLenTable codeLenTable;

    const bool stopImmediatelyAtMax = allowPartial && (outBytesConsumed == nullptr);
    bool hitMaxOut = false;
    uint32_t bfinal = 0;

    do {
        uint32_t hdr = 0;
        if (!br.ReadBits(3, hdr)) return false;
        bfinal = hdr & 1u;
        uint32_t btype = hdr >> 1;

        if (btype == 0u) {
            // Uncompressed (stored) block
            uint16_t len = 0, nlen = 0;
            if (!br.ReadAlignedU16LE(len) || !br.ReadAlignedU16LE(nlen)) return false;
            if (static_cast<uint16_t>(len ^ 0xFFFFu) != nlen) return false;

            if (len > 0) {
                size_t curSize = out.size();
                size_t remainBudget = (curSize < maxOutBytes) ? (maxOutBytes - curSize) : 0;
                bool willTruncate = (len > remainBudget);
                size_t copyLen = willTruncate ? remainBudget : size_t(len);

                if (copyLen > 0) {
                    out.resize(curSize + copyLen);
                    if (!br.ReadAlignedBytes(out.data() + curSize, copyLen)) return false;
                }
                if (willTruncate || (stopImmediatelyAtMax && out.size() >= maxOutBytes)) {
                    hitMaxOut = true;
                    break;
                }
            }
        } else if (btype == 1u) {
            // Fixed Huffman block
            const FixedTables& ft = GetFixedTables();
            if (!InflateHuffmanBlock(br, ft.litLen, ft.dist, out, maxOutBytes, stopImmediatelyAtMax, hitMaxOut)) {
                return false;
            }
            if (hitMaxOut) break;
        } else if (btype == 2u) {
            // Dynamic Huffman block
            uint32_t hlit = 0, hdist = 0, hclen = 0;
            if (!br.ReadBits(5, hlit) || !br.ReadBits(5, hdist) || !br.ReadBits(4, hclen)) return false;
            hlit += 257u;
            hdist += 1u;
            hclen += 4u;
            if (hlit > 286u || hdist > 30u) return false;

            uint8_t clLens[19]{};
            for (uint32_t i = 0; i < hclen; ++i) {
                uint32_t cl = 0;
                if (!br.ReadBits(3, cl)) return false;
                clLens[kCodeLenOrder[i]] = static_cast<uint8_t>(cl);
            }
            if (!codeLenTable.Build(clLens, 19, false)) return false;

            uint8_t allLens[286 + 30]{};
            uint32_t totalSyms = hlit + hdist;
            uint32_t idx = 0;
            while (idx < totalSyms) {
                uint32_t sym = 0;
                if (!codeLenTable.Decode(br, sym)) return false;
                if (sym < 16u) {
                    allLens[idx++] = static_cast<uint8_t>(sym);
                } else if (sym == 16u) {
                    if (idx == 0) return false;
                    uint32_t rep = 0;
                    if (!br.ReadBits(2, rep)) return false;
                    rep += 3u;
                    if (idx + rep > totalSyms) return false;
                    uint8_t prev = allLens[idx - 1];
                    std::memset(allLens + idx, prev, rep);
                    idx += rep;
                } else if (sym == 17u) {
                    uint32_t rep = 0;
                    if (!br.ReadBits(3, rep)) return false;
                    rep += 3u;
                    if (idx + rep > totalSyms) return false;
                    std::memset(allLens + idx, 0, rep);
                    idx += rep;
                } else if (sym == 18u) {
                    uint32_t rep = 0;
                    if (!br.ReadBits(7, rep)) return false;
                    rep += 11u;
                    if (idx + rep > totalSyms) return false;
                    std::memset(allLens + idx, 0, rep);
                    idx += rep;
                } else {
                    return false;
                }
            }

            // EOB symbol (256) must have a non-zero code length.
            if (allLens[256] == 0) return false;

            // RFC 1951 permits a single-symbol dynamic lit/len tree (EOB=256 with code length 1).
            // allLens[256] != 0 above guarantees at least one valid symbol.
            if (!dynLitLen.Build(allLens, static_cast<int>(hlit), true)) return false;
            if (!dynDist.Build(allLens + hlit, static_cast<int>(hdist), true)) return false;

            if (!InflateHuffmanBlock(br, dynLitLen, dynDist, out, maxOutBytes, stopImmediatelyAtMax, hitMaxOut)) {
                return false;
            }
            if (hitMaxOut) break;
        } else {
            // Invalid BTYPE == 3
            return false;
        }
    } while (!bfinal);

    if (hitMaxOut) {
        if (!allowPartial) {
            return false;
        }
        // Prefix stop did not reach BFINAL or verify the Adler-32 trailer; leave
        // *outBytesConsumed == 0 rather than reporting a mid-stream byte offset.
        if (outBytesConsumed) {
            *outBytesConsumed = 0;
        }
        return true;
    }

    // Full stream completed: read and verify 4-byte big-endian Adler-32 trailer.
    uint32_t expectedAdler = 0;
    if (!br.ReadAlignedU32BE(expectedAdler)) return false;
    uint32_t actualAdler = ComputeAdler32(out.data(), out.size());
    if (actualAdler != expectedAdler) return false;

    if (outBytesConsumed) {
        *outBytesConsumed = br.ExactBytePos();
    }
    return true;
}

inline bool PartialZlibInflate(
    const uint8_t* src,
    size_t srcLen,
    std::vector<uint8_t>& out,
    size_t maxOutBytes,
    size_t* outBytesConsumed,
    bool allowPartial = false)
{
    if (PartialZlibInflateImpl(src, srcLen, out, maxOutBytes, outBytesConsumed, allowPartial)) {
        return true;
    }
    out.clear();
    if (outBytesConsumed) *outBytesConsumed = 0;
    return false;
}

} // namespace fast_inflate_detail

// RFC 1950 zlib / RFC 1951 deflate decompressor backed by libdeflate v1.26.
//
// - When maxOutBytes == 0: always validates a genuine 0-byte RFC 1950 stream
//   (including its 4-byte Adler-32 trailer) via libdeflate (or fallback if OOM);
//   fails on corrupt or non-empty streams, and writes the exact consumed byte
//   length when outBytesConsumed != nullptr.
// - When allowPartialPrefix == false: strict full-stream mode requiring BFINAL
//   completion and Adler-32 verification; returns false (with empty out and
//   *outBytesConsumed == 0) if the stream exceeds maxOutBytes.
// - When allowPartialPrefix == true (and maxOutBytes > 0): runs libdeflate first
//   (full Adler-32 verification if the stream fits in maxOutBytes), and falls back
//   to PartialZlibInflate to return a maxOutBytes prefix if the stream is larger
//   (leaving *outBytesConsumed == 0 because full-stream completion did not occur).
inline bool ZlibDecompress(
    const uint8_t* src,
    size_t srcLen,
    std::vector<uint8_t>& out,
    size_t maxOutBytes,
    size_t* outBytesConsumed,
    bool allowPartialPrefix)
{
    using namespace fast_inflate_detail;

    out.clear();
    if (outBytesConsumed) *outBytesConsumed = 0;
    if (!src || srcLen < 2) return false;

    const uint8_t cmf = src[0];
    const uint8_t flg = src[1];

    // RFC 1950 header check: CM == 8 (deflate), CINFO <= 7 (32 KB window),
    // FCHECK ((cmf*256 + flg) % 31 == 0), FDICT == 0 (no preset dictionary).
    if ((cmf & 0x0Fu) != 8u) return false;
    if ((cmf >> 4) > 7u) return false;
    if (((uint32_t(cmf) << 8) | uint32_t(flg)) % 31u != 0u) return false;
    if ((flg & 0x20u) != 0u) return false;

    libdeflate_decompressor* decompressor = GetThreadLocalDecompressor();

    if (maxOutBytes == 0) {
        if (!decompressor) {
            return PartialZlibInflate(src, srcLen, out, 0u, outBytesConsumed, false);
        }
        uint8_t dummy = 0;
        size_t actualIn = 0;
        size_t actualOut = 0;
        const enum libdeflate_result res = libdeflate_zlib_decompress_ex(
            decompressor,
            src,
            srcLen,
            &dummy,
            0u,
            &actualIn,
            &actualOut);
        if (res == LIBDEFLATE_SUCCESS && actualOut == 0u) {
            if (outBytesConsumed) {
                *outBytesConsumed = actualIn;
            }
            return true;
        }
        return false;
    }

    if (!decompressor) {
        return PartialZlibInflate(src, srcLen, out, maxOutBytes, outBytesConsumed, allowPartialPrefix);
    }

    constexpr size_t kMinInitialCap = 65536u;
    constexpr size_t kMaxInitialGuess = 2u * 1024u * 1024u;
    const size_t scaledSrc = (srcLen >= kMaxInitialGuess / 4u)
        ? kMaxInitialGuess
        : (std::max)(kMinInitialCap, srcLen * 4u);
    size_t cap = (std::min)(maxOutBytes, (std::max)(out.capacity(), scaledSrc));
    if (cap == 0) {
        cap = maxOutBytes;
    }

    for (;;) {
        out.resize(cap);
        size_t actualIn = 0;
        size_t actualOut = 0;
        const enum libdeflate_result res = libdeflate_zlib_decompress_ex(
            decompressor,
            src,
            srcLen,
            out.data(),
            cap,
            &actualIn,
            &actualOut);

        if (res == LIBDEFLATE_SUCCESS) {
            out.resize(actualOut);
            if (outBytesConsumed) {
                *outBytesConsumed = actualIn;
            }
            return true;
        }

        if (res == LIBDEFLATE_INSUFFICIENT_SPACE) {
            if (cap < maxOutBytes) {
                cap = (cap > maxOutBytes / 2u) ? maxOutBytes : (cap * 2u);
                continue;
            }
            if (allowPartialPrefix) {
                return PartialZlibInflate(src, srcLen, out, maxOutBytes, outBytesConsumed, true);
            }
            out.clear();
            return false;
        }

        out.clear();
        return false;
    }
}

// Backwards-compatible 5-argument overload:
// - Non-null outBytesConsumed enforces strict full-stream decompression + Adler-32
//   (allowPartialPrefix = false) so callers requesting stream span never receive
//   silently truncated output or mid-stream byte counts.
// - Null outBytesConsumed preserves legacy header-peek prefix behavior
//   (allowPartialPrefix = true for maxOutBytes > 0). Pass explicit allowPartialPrefix=false
//   to require full-stream Adler-32 verification without outBytesConsumed.
inline bool ZlibDecompress(
    const uint8_t* src,
    size_t srcLen,
    std::vector<uint8_t>& out,
    size_t maxOutBytes,
    size_t* outBytesConsumed = nullptr)
{
    return ZlibDecompress(src, srcLen, out, maxOutBytes, outBytesConsumed, outBytesConsumed == nullptr);
}

// Explicit partial/prefix zlib decompression helper (stops at maxOutBytes > 0).
inline bool ZlibDecompressPrefix(
    const uint8_t* src,
    size_t srcLen,
    std::vector<uint8_t>& out,
    size_t maxOutBytes)
{
    return ZlibDecompress(src, srcLen, out, maxOutBytes, nullptr, true);
}

