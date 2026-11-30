#pragma once

#include <Windows.h>
#include <cstring>
#include <limits>

namespace pc_compat {

namespace descriptor_bridge_detail {

inline __declspec(noinline) bool SehProbeReadable(UINT64 address, SIZE_T byteCount) noexcept
{
    if (byteCount == 0u) {
        return true;
    }
    const UINT64 maxAddr = static_cast<UINT64>((std::numeric_limits<SIZE_T>::max)());
    if constexpr (sizeof(SIZE_T) < sizeof(UINT64)) {
        if (address > maxAddr) {
            return false;
        }
    }
    if (address == 0u || static_cast<UINT64>(byteCount - 1u) > maxAddr - address) {
        return false;
    }
    SIZE_T addr = static_cast<SIZE_T>(address);
    const SIZE_T end = addr + byteCount - 1u;
    constexpr SIZE_T kPageStep = 4096u;
    __try {
        for (;;) {
            const volatile unsigned char* p = reinterpret_cast<const volatile unsigned char*>(addr);
            const unsigned char v = *p;
            (void)v;
            const SIZE_T nextPage = (addr & ~(kPageStep - 1u)) + kPageStep;
            if (nextPage <= addr || nextPage > end) {
                break;
            }
            addr = nextPage;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline __declspec(noinline) bool SehProbeWritable(UINT64 address, SIZE_T byteCount) noexcept
{
    if (byteCount == 0u) {
        return true;
    }
    const UINT64 maxAddr = static_cast<UINT64>((std::numeric_limits<SIZE_T>::max)());
    if constexpr (sizeof(SIZE_T) < sizeof(UINT64)) {
        if (address > maxAddr) {
            return false;
        }
    }
    if (address == 0u || static_cast<UINT64>(byteCount - 1u) > maxAddr - address) {
        return false;
    }
    SIZE_T addr = static_cast<SIZE_T>(address);
    const SIZE_T end = addr + byteCount - 1u;
    constexpr SIZE_T kPageStep = 4096u;
    __try {
        for (;;) {
            volatile unsigned char* p = reinterpret_cast<volatile unsigned char*>(addr);
            const unsigned char v = *p;
            *p = v;
            const SIZE_T nextPage = (addr & ~(kPageStep - 1u)) + kPageStep;
            if (nextPage <= addr || nextPage > end) {
                break;
            }
            addr = nextPage;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline __declspec(noinline) bool SehCopyMemory(void* dest, const void* src, SIZE_T byteCount) noexcept
{
    if (byteCount == 0u) {
        return true;
    }
    if (!dest || !src) {
        return false;
    }
    __try {
        std::memcpy(dest, src, byteCount);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline __declspec(noinline) bool SehMoveMemory(void* dest, const void* src, SIZE_T byteCount) noexcept
{
    if (byteCount == 0u) {
        return true;
    }
    if (!dest || !src) {
        return false;
    }
    __try {
        std::memmove(dest, src, byteCount);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline __declspec(noinline) bool SehZeroMemory(void* dest, SIZE_T byteCount) noexcept
{
    if (byteCount == 0u) {
        return true;
    }
    if (!dest) {
        return false;
    }
    __try {
        std::memset(dest, 0, byteCount);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

} // namespace descriptor_bridge_detail

} // namespace pc_compat
