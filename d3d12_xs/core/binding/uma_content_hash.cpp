#include "uma_content_hash.h"
#include "../../uma_upload/uma_upload_memory.h"

#include <cstring>

namespace pc_compat::d3d12_internal::binding_detail {
namespace {

__declspec(noinline) bool HashUmaBytesFast64Guarded(
    const std::byte* src, size_t bytes, UINT64& outHash) noexcept
{
    constexpr UINT64 kP1 = 0x9E3779B185EBCA87ull;
    constexpr UINT64 kP2 = 0xC2B2AE3D27D4EB4Full;
    constexpr UINT64 kP3 = 0x165667B19E3779F9ull;
    constexpr UINT64 kP4 = 0x85EBCA77C2B2AE63ull;
    __try {
        UINT64 h0 = kP1 ^ static_cast<UINT64>(bytes);
        UINT64 h1 = kP2;
        UINT64 h2 = kP3;
        UINT64 h3 = kP4;
        const auto mixBlock32 = [&](UINT64 v0, UINT64 v1, UINT64 v2, UINT64 v3) noexcept {
            const UINT64 x0 = h0 ^ (v0 * kP2);
            const UINT64 x1 = h1 ^ (v1 * kP3);
            const UINT64 x2 = h2 ^ (v2 * kP4);
            const UINT64 x3 = h3 ^ (v3 * kP1);
            h0 = ((x0 << 31u) | (x0 >> 33u)) * kP1;
            h1 = ((x1 << 29u) | (x1 >> 35u)) * kP2;
            h2 = ((x2 << 27u) | (x2 >> 37u)) * kP3;
            h3 = ((x3 << 25u) | (x3 >> 39u)) * kP4;
        };
        pc_compat::uma_upload_detail::ForEachWcStreamBlock(
            src,
            static_cast<SIZE_T>(bytes),
            [&](SIZE_T, auto m0, auto m1, auto m2, auto m3) noexcept {
#if defined(_M_X64) || defined(__x86_64__)
                mixBlock32(
                    static_cast<UINT64>(_mm_cvtsi128_si64(m0)),
                    static_cast<UINT64>(_mm_extract_epi64(m0, 1)),
                    static_cast<UINT64>(_mm_cvtsi128_si64(m1)),
                    static_cast<UINT64>(_mm_extract_epi64(m1, 1)));
                mixBlock32(
                    static_cast<UINT64>(_mm_cvtsi128_si64(m2)),
                    static_cast<UINT64>(_mm_extract_epi64(m2, 1)),
                    static_cast<UINT64>(_mm_cvtsi128_si64(m3)),
                    static_cast<UINT64>(_mm_extract_epi64(m3, 1)));
#else
                (void)m0;
                (void)m1;
                (void)m2;
                (void)m3;
#endif
            },
            [&](SIZE_T, auto m0, auto m1) noexcept {
#if defined(_M_X64) || defined(__x86_64__)
                mixBlock32(
                    static_cast<UINT64>(_mm_cvtsi128_si64(m0)),
                    static_cast<UINT64>(_mm_extract_epi64(m0, 1)),
                    static_cast<UINT64>(_mm_cvtsi128_si64(m1)),
                    static_cast<UINT64>(_mm_extract_epi64(m1, 1)));
#else
                (void)m0;
                (void)m1;
#endif
            },
            [&](const std::byte* tailSrc, SIZE_T, SIZE_T rem) noexcept {
                SIZE_T off = 0u;
                while (rem - off >= 32u) {
                    UINT64 v0 = 0ull;
                    UINT64 v1 = 0ull;
                    UINT64 v2 = 0ull;
                    UINT64 v3 = 0ull;
                    std::memcpy(&v0, tailSrc + off, 8u);
                    std::memcpy(&v1, tailSrc + off + 8u, 8u);
                    std::memcpy(&v2, tailSrc + off + 16u, 8u);
                    std::memcpy(&v3, tailSrc + off + 24u, 8u);
                    mixBlock32(v0, v1, v2, v3);
                    off += 32u;
                }
                while (rem - off >= 8u) {
                    UINT64 v = 0ull;
                    std::memcpy(&v, tailSrc + off, 8u);
                    const UINT64 x = h0 ^ (v * kP2);
                    h0 = ((x << 31u) | (x >> 33u)) * kP1;
                    off += 8u;
                }
                if (off < rem) {
                    UINT64 tail = 0ull;
                    std::memcpy(&tail, tailSrc + off, rem - off);
                    const UINT64 x = h1 ^ (tail * kP3);
                    h1 = ((x << 29u) | (x >> 35u)) * kP2;
                }
            });
        UINT64 h = (h0 ^ ((h1 << 13u) | (h1 >> 51u))) +
                   (h2 ^ ((h3 << 19u) | (h3 >> 45u))) +
                   static_cast<UINT64>(bytes) * kP1;
        h ^= h >> 30u;
        h *= 0xBF58476D1CE4E5B9ull;
        h ^= h >> 27u;
        h *= 0x94D049BB133111EBull;
        h ^= h >> 31u;
        outHash = (h == 0ull) ? 1ull : h;
        return true;
    } __except (pc_compat::uma_upload_detail::FilterUmaAccessException(GetExceptionCode())) {
        return false;
    }
}

} // namespace

bool ComputeFastFullContentHash64(
    UINT64 titleVa, size_t bytes, UINT64& outHash, uint64_t* outCpuVa) noexcept
{
    outHash = 0ull;
    if (outCpuVa) {
        *outCpuVa = 0ull;
    }
    if (titleVa == 0ull || bytes == 0u) {
        return false;
    }
    uint64_t cpuVa = 0ull;
    if (!pc_compat::uma_upload::FastIsUmaRangeReadableZeroExcept(titleVa, bytes, &cpuVa) ||
        cpuVa == 0ull) {
        return false;
    }
    const auto* src = reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(cpuVa));
    if (!HashUmaBytesFast64Guarded(src, bytes, outHash)) {
        pc_compat::uma_upload_detail::InvalidateUmaIntervalCacheSlot(titleVa);
        if (cpuVa != titleVa) {
            pc_compat::uma_upload_detail::InvalidateUmaIntervalCacheSlot(cpuVa);
        }
        outHash = 0ull;
        return false;
    }
    if (outCpuVa) {
        *outCpuVa = cpuVa;
    }
    return true;
}

} // namespace pc_compat::d3d12_internal::binding_detail
