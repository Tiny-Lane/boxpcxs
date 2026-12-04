#pragma once

#include "../../xg_xs/rdna2_tiling.h"
#include "../uma_upload/uma_upload_layout.h"
#include "../uma_upload/uma_upload_memory.h"

#include <windows.h>
#include <d3d12.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace pc_compat::srv_backing {

inline constexpr UINT kExplicitSwizzleFlag = 0x100u;

struct BufferPrePeekHint {
    UINT64 titleAddr = 0ull;
    UINT64 aliasedAddr = 0ull;
    UINT64 lookupAddr = 0ull;
    bool active = false;
    bool peekHit = false;
    bool hasNative = false;
};

inline BufferPrePeekHint& ThreadLocalBufferPrePeekHint() noexcept
{
    static thread_local BufferPrePeekHint s_hint{};
    return s_hint;
}

class ScopedBufferPrePeekHint final {
public:
    explicit ScopedBufferPrePeekHint(const BufferPrePeekHint& next) noexcept
        : prev_(ThreadLocalBufferPrePeekHint())
    {
        ThreadLocalBufferPrePeekHint() = next;
    }
    ~ScopedBufferPrePeekHint() noexcept
    {
        ThreadLocalBufferPrePeekHint() = prev_;
    }
    ScopedBufferPrePeekHint(const ScopedBufferPrePeekHint&) = delete;
    ScopedBufferPrePeekHint& operator=(const ScopedBufferPrePeekHint&) = delete;
private:
    BufferPrePeekHint prev_{};
};

inline bool ReadUmaMemorySafe(UINT64 addr, size_t totalBytes, std::vector<std::byte>& outBuf) noexcept
{
    if (!addr || !totalBytes || addr > UINT64_MAX - static_cast<UINT64>(totalBytes)) {
        return false;
    }
    try {
        outBuf.assign(totalBytes, std::byte{0});
    } catch (...) {
        return false;
    }
    if (pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(addr, outBuf.data(), totalBytes)) {
        return true;
    }
    // Partial commit fallback: copy every readable MEM_COMMIT region intersecting [addr, addr + totalBytes).
    // Prefer lock-free xmem/UMA 64 KiB slice checks and fall back to VirtualQuery ONLY for non-xmem regions.
    constexpr UINT64 kXmemSliceBytes = 65536ull;
    const HANDLE proc = GetCurrentProcess();
    UINT64 cursor = addr;
    const UINT64 end = addr + static_cast<UINT64>(totalBytes);
    bool anyRead = false;
    while (cursor < end) {
        const UINT64 nextAligned = (cursor & ~(kXmemSliceBytes - 1ull)) + kXmemSliceBytes;
        const UINT64 sliceEnd = (nextAligned > cursor) ? (std::min)(end, nextAligned) : end;
        const size_t sliceLen = static_cast<size_t>(sliceEnd - cursor);
        const auto probe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(cursor, sliceLen);
        if (probe.readable && probe.cpuVa != 0ull) {
            const size_t dstOff = static_cast<size_t>(cursor - addr);
            if (pc_compat::uma_upload::CopyProbedUmaBytes(
                    cursor, probe, outBuf.data() + dstOff, sliceLen)) {
                anyRead = true;
            }
            cursor = sliceEnd;
            continue;
        }
        if (probe.state == MEM_RESERVE) {
            cursor = sliceEnd;
            continue;
        }
        pc_compat::uma_upload_detail::UmaVirtualRegion region{};
        if (!pc_compat::uma_upload_detail::QueryUmaVirtualRegion(static_cast<uintptr_t>(cursor), region)) {
            break;
        }
        const UINT64 chunkEnd = (std::min)(end, static_cast<UINT64>(region.end));
        if (region.readable) {
            const size_t dstOff = static_cast<size_t>(cursor - addr);
            const size_t chunkLen = static_cast<size_t>(chunkEnd - cursor);
            SIZE_T got = 0;
            if (ReadProcessMemory(proc, reinterpret_cast<const void*>(static_cast<UINT_PTR>(cursor)),
                                  outBuf.data() + dstOff, chunkLen, &got) && got > 0u) {
                anyRead = true;
            }
        }
        cursor = chunkEnd;
    }
    return anyRead;
}

} // namespace pc_compat::srv_backing
