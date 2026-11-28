#pragma once

#include "../debug_trace.h"

#include <array>
#include <type_traits>

namespace pc_compat {

template<class T>
UINT64 ScarlettRecordingWord(T value) noexcept
{
    if constexpr (std::is_pointer_v<T>) {
        return reinterpret_cast<UINT_PTR>(value);
    } else {
        return static_cast<std::make_unsigned_t<T>>(value);
    }
}

// Use only with a verified slot signature. The caller supplies the return
// address taken in the ABI thunk. This never reads pointer arguments.
template<UINT Slot, class... Args>
void RejectScarlettRecording(HRESULT& status, const void* list, const void* caller, Args... args) noexcept
{
    static_assert(sizeof...(Args) <= 5);
    if (SUCCEEDED(status)) {
        status = E_NOTIMPL;
    }
    const std::array<unsigned long long, 5> words{ScarlettRecordingWord(args)...};
    Trace("[pc_compat] Scarlett unresolved recording slot=0x%X list=%p caller=%p argc=%zu "
          "args=%016llX,%016llX,%016llX,%016llX,%016llX status=0x%08lX",
          Slot, list, caller, sizeof...(Args), words[0], words[1], words[2], words[3], words[4],
          static_cast<DWORD>(status));
}

} // namespace pc_compat
