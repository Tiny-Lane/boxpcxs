#pragma once

#include <windows.h>
#include <atomic>

namespace pc_compat::mapped_identity {

struct Api {
    using QueryFn = int(WINAPI*)(UINT64, UINT64, SIZE_T, UINT64*);
    using WriteFn = BOOL(WINAPI*)(UINT64, UINT64, UINT64, const void*, SIZE_T);
    QueryFn query = nullptr;
    WriteFn write = nullptr;
};

inline Api Resolve() noexcept {
    static std::atomic<Api::QueryFn> query{nullptr};
    static std::atomic<Api::WriteFn> write{nullptr};
    auto q = query.load(std::memory_order_acquire);
    auto w = write.load(std::memory_order_acquire);
    if (!q || !w) {
        if (const HMODULE mod = GetModuleHandleW(L"xmem.dll")) {
            q = reinterpret_cast<Api::QueryFn>(GetProcAddress(mod, "XMemCompatQueryMappedIdentity"));
            w = reinterpret_cast<Api::WriteFn>(GetProcAddress(mod, "XMemCompatWriteMappedChecked"));
            if (q && w) {
                write.store(w, std::memory_order_release);
                query.store(q, std::memory_order_release);
            }
        }
    }
    return {q, w};
}

// -1: invalid mapping, 0: untracked allocation, 1: physical allocation.
inline int Query(UINT64 raw, UINT64 cpu, SIZE_T bytes, UINT64& pfn) noexcept {
    pfn = 0;
    const auto api = Resolve();
    return api.query ? api.query(raw, cpu, bytes, &pfn) : 0;
}

} // namespace pc_compat::mapped_identity
