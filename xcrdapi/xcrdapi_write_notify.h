#pragma once

#include <windows.h>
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
// Also activates the lock-free ring buffer when a non-null callback is registered.
// Safe to call from any thread; unregistration waits for in-flight callbacks.
BOOL WINAPI XcrdapiRegisterWriteNotifyCallback(
    XcrdapiWriteNotifyCallbackFn callback,
    void* userContext);

// Drains up to maxRanges completed DirectStorage write ranges from the lock-free
// ring buffer. Automatically activates ring recording on first call (zero overhead
// before first registration or drain).
// If ioCursor != nullptr, maintains an independent per-caller cursor; if nullptr,
// advances an internal shared consumer cursor.
// Returns the number of ranges written to outRanges.
uint32_t WINAPI XcrdapiDrainCompletedWriteRanges(
    XcrdapiWriteRange* outRanges,
    uint32_t maxRanges,
    uint64_t* ioCursor);

#ifdef __cplusplus
}
#endif
