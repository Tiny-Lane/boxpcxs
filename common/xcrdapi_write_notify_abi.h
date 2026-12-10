#pragma once

#include <windows.h>
#include <cstddef>
#include <cstdint>

#ifdef __cplusplus
extern "C" {
#endif

// POD record emitted by XCRDAPI when a DirectStorage request finishes writing
// bytes into a virtual destination address in title memory.
typedef struct XcrdapiWriteRange {
    void* destVa;
    uint64_t byteSize;
} XcrdapiWriteRange;

typedef void (WINAPI *XcrdapiWriteNotifyCallbackFn)(
    void* destVa,
    uint64_t byteSize,
    void* userContext);

// Registers (or unregisters when callback == nullptr) a push callback invoked on
// XCRDAPI worker threads after a DirectStorage write completes.
// Safe to call from any thread; unregistration waits for in-flight callbacks.
BOOL WINAPI XcrdapiRegisterWriteNotifyCallback(
    XcrdapiWriteNotifyCallbackFn callback,
    void* userContext);

// Drains up to maxRanges completed DirectStorage write ranges from the bounded
// ring. Automatically activates recording on first call.
// If ioCursor != nullptr, maintains an independent per-caller cursor; if nullptr,
// advances an internal shared consumer cursor. A null output or zero maxRanges
// snapshots the current producer cursor when ioCursor is provided.
// If the cursor advances by more than the returned count, records were lost to
// ring overflow; consumers must conservatively invalidate cached dirty state.
// Returns the number of ranges written to outRanges.
uint32_t WINAPI XcrdapiDrainCompletedWriteRanges(
    XcrdapiWriteRange* outRanges,
    uint32_t maxRanges,
    uint64_t* ioCursor);

#ifdef __cplusplus
}

static_assert(sizeof(XcrdapiWriteRange) == 16u);
static_assert(offsetof(XcrdapiWriteRange, byteSize) == 8u);
#endif
