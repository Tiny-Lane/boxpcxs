#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <vector>

#include "../../xmem/xmem_region_metadata.h"
#include "../../xmem/xmem_write_watch.h"

namespace pc_compat::mapped_identity {

// Single authoritative dynamic bridge for xmem physical page identity,
// checked mapped writes, alias translation, write-watch probes, and
// monotonic mapping generation queries.
struct Api {
    using QueryFn = decltype(&XMemCompatQueryMappedIdentity);
    using WriteFn = decltype(&XMemCompatWriteMappedChecked);
    using MappingGenFn = decltype(&XMemCompatGetMappingGeneration);
    using QueryUmaRangeFn = decltype(&XMemCompatQueryUmaRange);
    using TranslateAliasFn = decltype(&XMemCompatTranslateAliasAddress);
    using HasWriteWatchFn = decltype(&XMemCompatHasWriteWatch);
    using QueryWriteWatchFn = decltype(&XMemCompatQueryWriteWatch);
    QueryFn query = nullptr;
    WriteFn write = nullptr;
    MappingGenFn mappingGen = nullptr;
    QueryUmaRangeFn queryUmaRange = nullptr;
    TranslateAliasFn translateAlias = nullptr;
    HasWriteWatchFn hasWriteWatch = nullptr;
    QueryWriteWatchFn queryWriteWatch = nullptr;
};

inline Api Resolve() noexcept {
    static std::atomic<Api::QueryFn> query{nullptr};
    static std::atomic<Api::WriteFn> write{nullptr};
    static std::atomic<Api::MappingGenFn> mappingGen{nullptr};
    static std::atomic<Api::QueryUmaRangeFn> queryUmaRange{nullptr};
    static std::atomic<Api::TranslateAliasFn> translateAlias{nullptr};
    static std::atomic<Api::HasWriteWatchFn> hasWriteWatch{nullptr};
    static std::atomic<Api::QueryWriteWatchFn> queryWriteWatch{nullptr};
    static std::atomic<HMODULE> checkedModule{nullptr};
    auto q = query.load(std::memory_order_acquire);
    auto w = write.load(std::memory_order_acquire);
    auto g = mappingGen.load(std::memory_order_acquire);
    auto u = queryUmaRange.load(std::memory_order_acquire);
    auto t = translateAlias.load(std::memory_order_acquire);
    auto hw = hasWriteWatch.load(std::memory_order_acquire);
    auto qw = queryWriteWatch.load(std::memory_order_acquire);
    if (!q || !w || !g || !u || !t || !hw || !qw) {
        if (const HMODULE mod = GetModuleHandleW(L"xmem.dll")) {
            if (mod != checkedModule.load(std::memory_order_acquire)) {
                if (!q) {
                    q = reinterpret_cast<Api::QueryFn>(GetProcAddress(mod, "XMemCompatQueryMappedIdentity"));
                    if (q) query.store(q, std::memory_order_release);
                }
                if (!w) {
                    w = reinterpret_cast<Api::WriteFn>(GetProcAddress(mod, "XMemCompatWriteMappedChecked"));
                    if (w) write.store(w, std::memory_order_release);
                }
                if (!g) {
                    g = reinterpret_cast<Api::MappingGenFn>(GetProcAddress(mod, "XMemCompatGetMappingGeneration"));
                    if (g) mappingGen.store(g, std::memory_order_release);
                }
                if (!u) {
                    u = reinterpret_cast<Api::QueryUmaRangeFn>(GetProcAddress(mod, "XMemCompatQueryUmaRange"));
                    if (u) queryUmaRange.store(u, std::memory_order_release);
                }
                if (!t) {
                    t = reinterpret_cast<Api::TranslateAliasFn>(GetProcAddress(mod, "XMemCompatTranslateAliasAddress"));
                    if (t) translateAlias.store(t, std::memory_order_release);
                }
                if (!hw) {
                    hw = reinterpret_cast<Api::HasWriteWatchFn>(GetProcAddress(mod, "XMemCompatHasWriteWatch"));
                    if (hw) hasWriteWatch.store(hw, std::memory_order_release);
                }
                if (!qw) {
                    qw = reinterpret_cast<Api::QueryWriteWatchFn>(GetProcAddress(mod, "XMemCompatQueryWriteWatch"));
                    if (qw) queryWriteWatch.store(qw, std::memory_order_release);
                }
                checkedModule.store(mod, std::memory_order_release);
            } else {
                q = query.load(std::memory_order_acquire);
                w = write.load(std::memory_order_acquire);
                g = mappingGen.load(std::memory_order_acquire);
                u = queryUmaRange.load(std::memory_order_acquire);
                t = translateAlias.load(std::memory_order_acquire);
                hw = hasWriteWatch.load(std::memory_order_acquire);
                qw = queryWriteWatch.load(std::memory_order_acquire);
            }
        }
    }
    return {q, w, g, u, t, hw, qw};
}

// Lock-free monotonic mapping generation exported by xmem.dll (0 if unavailable).
inline uint64_t MappingGeneration() noexcept {
    const auto api = Resolve();
    return api.mappingGen ? static_cast<uint64_t>(api.mappingGen()) : 0ull;
}

// The legacy generation can be frozen while a mapping batch installs pages.
// A physical backing observation needs a sample from outside that batch.
inline bool TryGetStableMappingGeneration(UINT64& generation) noexcept {
    using QueryFn = decltype(&XMemCompatTryGetStableMappingGeneration);
    static std::atomic<QueryFn> cachedQuery{nullptr};
    auto query = cachedQuery.load(std::memory_order_acquire);
    if (!query) {
        if (const HMODULE module = GetModuleHandleW(L"xmem.dll")) {
            query = reinterpret_cast<QueryFn>(GetProcAddress(module, "XMemCompatTryGetStableMappingGeneration"));
            if (query) cachedQuery.store(query, std::memory_order_release);
        }
    }
    generation = 0ull;
    return query && query(&generation) && generation != 0ull;
}

// Lock-free generation covering logical placeholder-pool aliases for `address`.
// Returns 0 when unavailable, inside an active mapping batch, or on topology contention.
inline uint64_t LogicalPoolPeerGeneration(UINT64 address) noexcept {
    static std::atomic<PfnXMemCompatGetLogicalPoolPeerGeneration> cachedQuery{nullptr};
    auto query = cachedQuery.load(std::memory_order_acquire);
    if (!query) {
        if (const HMODULE module = GetModuleHandleW(L"xmem.dll")) {
            query = reinterpret_cast<PfnXMemCompatGetLogicalPoolPeerGeneration>(
                GetProcAddress(module, "XMemCompatGetLogicalPoolPeerGeneration"));
            if (query) cachedQuery.store(query, std::memory_order_release);
        }
    }
    return query ? static_cast<uint64_t>(query(address)) : 0ull;
}

using PhysicalLayoutLease = std::shared_ptr<XMemCompatPhysicalLayoutLease>;

inline HRESULT AcquireDirectPhysicalLayoutLease(
    std::span<const XMemCompatPhysicalAliasQuery> windows, UINT64 expectedGeneration,
    PhysicalLayoutLease& out) noexcept {
    out.reset();
    if (windows.empty() || windows.size() > UINT32_MAX) return E_INVALIDARG;
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(0, L"xmem.dll", &module)) return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
    const auto acquire = reinterpret_cast<decltype(&XMemCompatAcquireDirectPhysicalLayoutLease)>(
        GetProcAddress(module, "XMemCompatAcquireDirectPhysicalLayoutLease"));
    const auto release = reinterpret_cast<decltype(&XMemCompatReleasePhysicalLayoutLease)>(
        GetProcAddress(module, "XMemCompatReleasePhysicalLayoutLease"));
    if (!acquire || !release) {
        FreeLibrary(module);
        return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    }
    XMemCompatPhysicalLayoutLease* lease = nullptr;
    const HRESULT hr = acquire(windows.data(), static_cast<UINT32>(windows.size()), expectedGeneration, &lease);
    if (FAILED(hr)) {
        FreeLibrary(module);
        return hr;
    }
    try {
        // The runtime may release its own module reference before the fence
        // worker retires the last submitted backing.
        out = PhysicalLayoutLease(lease, [release, module](XMemCompatPhysicalLayoutLease* value) noexcept {
            release(value);
            FreeLibrary(module);
        });
    } catch (const std::bad_alloc&) {
        // shared_ptr has already invoked the deleter on construction failure.
        return E_OUTOFMEMORY;
    }
    return S_OK;
}

inline HRESULT WithPhysicalLayoutLeases(
    std::span<const XMemCompatPhysicalLayoutLease* const> leases,
    XMemCompatPhysicalLayoutOperation operation, void* context) noexcept {
    if (leases.size() > UINT32_MAX) return E_INVALIDARG;
    // The nonempty owning lease set keeps the module loaded for this call.
    const auto module = GetModuleHandleW(L"xmem.dll");
    if (!module) return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
    const auto submit = reinterpret_cast<decltype(&XMemCompatWithPhysicalLayoutLeases)>(
        GetProcAddress(module, "XMemCompatWithPhysicalLayoutLeases"));
    if (!submit) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    return submit(leases.data(), static_cast<UINT32>(leases.size()), operation, context);
}

// Share the layout and reverse-alias wire contract. A nonzero generation is
// the caller's existing proof. A capacity retry must stay on the same mapping
// generation, even when the caller starts without an observation.
template <typename Span>
HRESULT ReadPhysicalBatch(
    BOOL(WINAPI* query)(const XMemCompatPhysicalAliasQuery*, UINT32, Span*, UINT32,
                       XMemCompatPhysicalAliasSlice*, UINT32*, UINT64*),
    std::span<const XMemCompatPhysicalAliasQuery> windows,
    std::vector<Span>& spans,
    std::vector<XMemCompatPhysicalAliasSlice>& slices,
    UINT64& generation) noexcept
try {
    if (!query || windows.empty()) return E_INVALIDARG;
    if (windows.size() > UINT32_MAX || spans.size() > UINT32_MAX) return E_BOUNDS;
    slices.resize(windows.size());
    Span empty{};
    UINT64 expectedGeneration = generation;
    for (;;) {
        UINT32 required = 0u;
        UINT64 observed = 0ull;
        const BOOL ok = query(windows.data(), static_cast<UINT32>(windows.size()), spans.empty() ? &empty : spans.data(),
            static_cast<UINT32>(spans.size()), slices.data(), &required, &observed);
        if (!observed || (expectedGeneration && observed != expectedGeneration)) {
            return HRESULT_FROM_WIN32(ERROR_RETRY);
        }
        if (ok) {
            if (required > spans.size()) return E_UNEXPECTED;
            for (const auto& slice : slices) {
                if (slice.firstSpan > required || slice.spanCount > required - slice.firstSpan) {
                    return E_UNEXPECTED;
                }
            }
            spans.resize(required);
            generation = observed;
            return S_OK;
        }
        if (required <= spans.size()) return E_FAIL;
        expectedGeneration = observed;
        spans.resize(required);
    }
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
} catch (const std::length_error&) {
    return E_OUTOFMEMORY;
}

// Translates Xbox dual-mapped virtual alias pools (e.g. GPU Pool B -> CPU Pool A) via xmem.dll.
inline UINT64 TranslateAlias(UINT64 titleAddress) noexcept {
    if (titleAddress == 0ull) {
        return 0ull;
    }
    const auto api = Resolve();
    return api.translateAlias ? api.translateAlias(titleAddress) : titleAddress;
}

// -1: invalid mapping, 0: untracked allocation, 1: physical allocation.
inline int Query(UINT64 raw, UINT64 cpu, SIZE_T bytes, UINT64& pfn) noexcept {
    pfn = 0;
    const auto api = Resolve();
    return api.query ? api.query(raw, cpu, bytes, &pfn) : 0;
}

inline DWORD QueryUmaRange(UINT64 titleVa, SIZE_T bytes, UINT64* outCpuVa) noexcept {
    if (outCpuVa) {
        *outCpuVa = titleVa;
    }
    if (titleVa == 0ull || bytes == 0u) {
        return 0u;
    }
    const auto api = Resolve();
    return api.queryUmaRange ? api.queryUmaRange(titleVa, bytes, outCpuVa) : 0u;
}

// Snapshot of a title VA page's resolved CPU alias, physical PFN identity, and
// bracketing xmem mapping generation.
struct PageIdentity {
    int kind = 0;                 // -1 invalid, 0 untracked, 1 xmem physical
    uint64_t pfn = 0ull;
    uint64_t aliasVa = 0ull;
    uint64_t genBefore = 0ull;
    uint64_t genAfter = 0ull;
    uint64_t stableMappingGen = 0ull; // non-zero iff kind == 1 && genBefore == genAfter != 0
};

// Resolves alias (if knownAlias == 0), captures bracketing xmem mapping
// generations, and queries physical PFN identity in one shared helper.
inline PageIdentity QueryPageIdentity(
    UINT64 rawVa,
    SIZE_T bytes,
    UINT64 knownAlias = 0ull) noexcept
{
    PageIdentity out{};
    const auto api = Resolve();
    out.genBefore = api.mappingGen ? static_cast<uint64_t>(api.mappingGen()) : 0ull;
    UINT64 alias = knownAlias;
    if (alias == 0ull) {
        alias = rawVa;
        if (api.queryUmaRange && rawVa >= 0x10000ull) {
            UINT64 cpuVa = rawVa;
            if (api.queryUmaRange(rawVa, 1u, &cpuVa) == MEM_COMMIT && cpuVa != 0ull) {
                alias = cpuVa;
            }
        }
    }
    out.aliasVa = alias;
    UINT64 pfn = 0ull;
    out.kind = api.query ? api.query(rawVa, alias, bytes, &pfn) : 0;
    out.pfn = pfn;
    out.genAfter = api.mappingGen ? static_cast<uint64_t>(api.mappingGen()) : 0ull;
    if (out.kind == 1 && out.genBefore != 0ull && out.genBefore == out.genAfter) {
        out.stableMappingGen = out.genBefore;
    }
    return out;
}

// Reuse keys are valid only for explicit direct, contiguous physical
// mappings. The page identity alone omits the byte offset and full extent.
// Keep the observation generation separate from physical byte equivalence:
// A-B-A must invalidate an old observation even when the PFNs match again.
struct DirectPhysicalSpan {
    uint64_t firstPfn = 0ull;
    uint64_t byteOffset = 0ull;
    uint64_t bytes = 0ull;
    uint64_t mappingGeneration = 0ull;

    [[nodiscard]] bool Valid() const noexcept {
        return firstPfn != 0ull && bytes != 0ull && mappingGeneration != 0ull;
    }
    [[nodiscard]] bool SamePhysicalBytes(const DirectPhysicalSpan& other) const noexcept {
        return Valid() && other.Valid() && firstPfn == other.firstPfn &&
            byteOffset == other.byteOffset && bytes == other.bytes;
    }
    [[nodiscard]] bool SameObservation(const DirectPhysicalSpan& other) const noexcept {
        return SamePhysicalBytes(other) && mappingGeneration == other.mappingGeneration;
    }
};

inline DirectPhysicalSpan QueryDirectPhysicalSpan(UINT64 titleVa, SIZE_T bytes) noexcept {
    if (!titleVa || !bytes) return {};
    UINT64 before = 0ull, after = 0ull, pfn = 0ull;
    if (!TryGetStableMappingGeneration(before) || Query(titleVa, titleVa, bytes, pfn) != 1 || !pfn ||
        !TryGetStableMappingGeneration(after) || after != before) return {};
    return {pfn, titleVa & 4095ull, bytes, before};
}

inline bool IsProtectionReadable(DWORD protect) noexcept {
    if ((protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0u) {
        return false;
    }
    const DWORD base = protect & 0xFFu;
    return base == PAGE_READONLY ||
           base == PAGE_READWRITE ||
           base == PAGE_WRITECOPY ||
           base == PAGE_EXECUTE_READ ||
           base == PAGE_EXECUTE_READWRITE ||
           base == PAGE_EXECUTE_WRITECOPY;
}

inline bool IsProtectionWritable(DWORD protect) noexcept {
    if ((protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0u) {
        return false;
    }
    const DWORD base = protect & 0xFFu;
    return base == PAGE_READWRITE ||
           base == PAGE_WRITECOPY ||
           base == PAGE_EXECUTE_READWRITE ||
           base == PAGE_EXECUTE_WRITECOPY;
}

// Strict in-place writable protection (excludes copy-on-write) for GPU/DMA completion writes.
inline bool IsProtectionWritableDirect(DWORD protect) noexcept {
    if ((protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0u) {
        return false;
    }
    const DWORD base = protect & 0xFFu;
    return base == PAGE_READWRITE || base == PAGE_EXECUTE_READWRITE;
}

// Verifies a single 8-byte aligned direct-writable QWORD slot via VirtualQuery.
inline bool VerifyDirectWritableQword(UINT64 resolvedAddress, MEMORY_BASIC_INFORMATION* outMbi = nullptr) noexcept {
    if (!resolvedAddress || (resolvedAddress % alignof(UINT64)) != 0u ||
        resolvedAddress > (std::numeric_limits<UINT64>::max)() - (sizeof(UINT64) - 1u)) {
        return false;
    }
    MEMORY_BASIC_INFORMATION mbi{};
    const auto* ptr = reinterpret_cast<const void*>(static_cast<UINT_PTR>(resolvedAddress));
    if (!::VirtualQuery(ptr, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        !IsProtectionWritableDirect(mbi.Protect) || mbi.RegionSize < sizeof(UINT64)) {
        return false;
    }
    const UINT64 base = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(mbi.BaseAddress));
    if (resolvedAddress < base || (resolvedAddress - base) > (mbi.RegionSize - sizeof(UINT64))) {
        return false;
    }
    if (outMbi) {
        *outMbi = mbi;
    }
    return true;
}

// Verifies every committed VirtualQuery region spanning [cpuStart, cpuStart + bytes).
inline bool VerifyCpuRangeAccess(UINT64 cpuStart, UINT64 bytes, bool requireWritable) noexcept {
    if (cpuStart < 0x10000ull || bytes == 0ull || bytes > UINTPTR_MAX - cpuStart) {
        return false;
    }
    const UINT64 end = cpuStart + bytes;
    for (UINT64 cur = cpuStart; cur < end;) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!::VirtualQuery(reinterpret_cast<const void*>(static_cast<UINT_PTR>(cur)), &mbi, sizeof(mbi)) ||
            mbi.State != MEM_COMMIT) {
            return false;
        }
        if (requireWritable ? !IsProtectionWritable(mbi.Protect) : !IsProtectionReadable(mbi.Protect)) {
            return false;
        }
        const UINT64 base = reinterpret_cast<UINT_PTR>(mbi.BaseAddress);
        if (mbi.RegionSize > UINTPTR_MAX - base || base + mbi.RegionSize <= cur) {
            return false;
        }
        cur = (std::min)(end, base + mbi.RegionSize);
    }
    return true;
}

// Resolves a guest VA within a single 64 KiB page directly through xmem and
// verifies that all Windows sub-regions in [resolved, resolved + firstChunk)
// are committed and readable (never trusting the upload TLS cache).
inline UINT64 ResolveDirectReadableCpuVa(UINT64 rawStart, UINT64 spanBytes) noexcept {
    if (rawStart < 0x10000ull || spanBytes == 0ull) {
        return 0ull;
    }
    const UINT64 firstChunk = (std::min)(spanBytes, 0x10000ull - (rawStart & 0xFFFFull));
    UINT64 target = rawStart;
    const auto api = Resolve();
    if (api.queryUmaRange) {
        const DWORD state = api.queryUmaRange(rawStart, static_cast<SIZE_T>(firstChunk), &target);
        if (state == MEM_RESERVE) return 0ull;
        if (state != MEM_COMMIT) target = rawStart;
        else if (!target) return 0ull;
    }
    return VerifyCpuRangeAccess(target, firstChunk, /*requireWritable=*/false) ? target : 0ull;
}

// Single authoritative parser for dehydrated/packed Scarlett BLAS headers
// (version 6 + bottom-level 0x80000000 + packed 0x01000000, size in 64-byte nodes).
struct PackedBvhHeader {
    static constexpr uint32_t kAlignmentBytes = 256u;
    static constexpr uint64_t kMaxBytes = 64ull << 20u;
    uint64_t rawHeader = 0ull;
    uint64_t byteLength = 0ull;
    bool valid = false;
};

[[nodiscard]] inline constexpr PackedBvhHeader DecodePackedBvhHeader(
    uint32_t word0,
    uint32_t word1,
    uint64_t address,
    uint64_t minAddress,
    uint64_t maxAddress) noexcept
{
    if ((address & (PackedBvhHeader::kAlignmentBytes - 1u)) != 0u ||
        address < minAddress || address >= maxAddress) {
        return {};
    }
    if ((word0 & 0xFFFFu) != 6u ||
        (word0 & 0x81000000u) != 0x81000000u ||
        word1 == 0u) {
        return {};
    }
    const uint64_t size = (uint64_t{word1} + 1ull) * 64ull;
    if (size > PackedBvhHeader::kMaxBytes || size > (maxAddress - address)) {
        return {};
    }
    PackedBvhHeader out{};
    out.rawHeader = uint64_t{word0} | (uint64_t{word1} << 32u);
    out.byteLength = size;
    out.valid = true;
    return out;
}

} // namespace pc_compat::mapped_identity
