#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

// Public C-ABI declarations for xmem.dll 4 KiB MEM_WRITE_WATCH dirty-page tracking.
// Downstream callers (e.g. d3d12_xs) may either include this header or dynamically
// resolve these symbols via GetProcAddress(hXmem, ...).
//
// Semantics:
// - Only compatible non-physical, non-placeholder VirtualAlloc regions are backed by
//   MEM_WRITE_WATCH. Physical placeholder pools (Pool A/B/C), MapViewOfFile3 views,
//   CRT heap allocations, and untracked addresses return FALSE with zero OS syscalls,
//   allowing callers to fall back seamlessly to content hashing.
// - Both functions are thread-safe under concurrent alloc/free/query.
// - Address ranges are rounded outward to 4 KiB page boundaries within the enclosing
//   watched allocation. Ranges crossing an allocation boundary return FALSE.

#ifdef __cplusplus
extern "C" {
#endif

// Query 4 KiB pages written since allocation or last reset within [address, address + sizeBytes).
// - On input, *inOutPageCount is the capacity (in elements) of outDirtyPages (must be > 0).
// - On TRUE return, *inOutPageCount is the number of 4 KiB page base addresses written to
//   outDirtyPages (0 means no pages in the range were dirtied). When resetDirty is TRUE,
//   dirty bits for the returned pages are atomically cleared by the OS.
// - As with GetWriteWatch, a full result can omit other dirty pages. A reset query
//   clears only the pages returned, so callers can drain the remaining pages.
// - Returns FALSE (and sets *inOutPageCount = 0 if non-null) if the range is not
//   write-watch-backed, crosses allocation boundaries, or has invalid arguments.
BOOL WINAPI XMemCompatQueryWriteWatch(
    const void* address,
    SIZE_T sizeBytes,
    void** outDirtyPages,
    ULONG_PTR* inOutPageCount,
    BOOL resetDirty);

// Fast lock-free bounds + shared-SRWLOCK check whether [address, address + sizeBytes)
// lies completely inside an active MEM_WRITE_WATCH allocation. Zero syscalls.
BOOL WINAPI XMemCompatHasWriteWatch(
    const void* address,
    SIZE_T sizeBytes);

#ifdef __cplusplus
} // extern "C"
#endif

typedef BOOL(WINAPI* PfnXMemCompatQueryWriteWatch)(
    const void* address,
    SIZE_T sizeBytes,
    void** outDirtyPages,
    ULONG_PTR* inOutPageCount,
    BOOL resetDirty);

typedef BOOL(WINAPI* PfnXMemCompatHasWriteWatch)(
    const void* address,
    SIZE_T sizeBytes);
