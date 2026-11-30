#pragma once

#include "uma_upload_layout.h"
#include "uma_upload_memory.h"

#include <memory>
#include <new>

namespace pc_compat::uma_upload_detail {

// Iterate only bytes owned by the physical subresource. Contiguous segments
// collapse to one range; holes between depth slabs are never accessed.
template<class Visit>
inline bool VisitStorageSegments(const ScarlettSubresourceStorage& storage,
                                 uintptr_t base, Visit&& visit) noexcept
{
    const size_t span = storage.SpanBytes();
    if (!base || !span || span > UINTPTR_MAX - base) return false;
    if (storage.strideBytes == storage.segmentBytes)
        return visit(base, size_t{0}, span);
    for (UINT i = 0; i < storage.count; ++i) {
        if (!visit(base + size_t(i) * storage.strideBytes,
                   size_t(i) * storage.segmentBytes, storage.segmentBytes)) return false;
    }
    return true;
}

// Require a single affine CPU alias for every segment when the direct
// row-copy path consumes one base pointer with the original physical stride.
inline bool ProbeStorageAlias(const ScarlettSubresourceStorage& storage, UINT64 candidate,
                              UINT64& resolved) noexcept
{
    resolved = 0ull;
    if (candidate < 0x10000ull || candidate > UINTPTR_MAX) return false;
    return VisitStorageSegments(storage, static_cast<uintptr_t>(candidate),
        [&](uintptr_t va, size_t, size_t bytes) noexcept {
            const auto p = uma_upload::QueryUmaRangeStateZeroExcept(va, bytes);
            if (!p.readable) return false;
            const UINT64 cpu = p.cpuVa ? p.cpuVa : va;
            const UINT64 off = va - candidate;
            if (!off) resolved = cpu;
            return resolved >= 0x10000ull && off <= UINTPTR_MAX - resolved &&
                cpu == resolved + off && bytes <= UINTPTR_MAX - cpu;
        });
}

inline void InvalidateStorageAliases(const ScarlettSubresourceStorage& storage,
                                     uintptr_t original, uintptr_t resolved) noexcept
{
    (void)VisitStorageSegments(storage, original, [&](uintptr_t va, size_t, size_t) noexcept {
        InvalidateUmaIntervalCacheSlot(va);
        return true;
    });
    if (resolved != original) {
        (void)VisitStorageSegments(storage, resolved, [&](uintptr_t va, size_t, size_t) noexcept {
            InvalidateUmaIntervalCacheSlot(va);
            return true;
        });
    }
}

// Every byte of a packed snapshot is overwritten before it is consumed.
// Avoid vector growth's redundant zero fill and copying stale scratch data.
inline bool EnsurePackedScratch(std::unique_ptr<std::byte[]>& buffer,
                                size_t& capacity, size_t bytes) noexcept
{
    if (!bytes) return false;
    if (bytes <= capacity && buffer) return true;
    std::unique_ptr<std::byte[]> fresh(new (std::nothrow) std::byte[bytes]);
    if (!fresh) return false;
    buffer = std::move(fresh);
    capacity = bytes;
    return true;
}

// Optional first resolved alias comes from a preceding residency probe.
// All other ranges are resolved at copy time; SEH still protects remap races.
inline bool CopyPackedSubresource(const ScarlettSubresourceStorage& storage,
                                  const std::byte* source, std::byte* destination,
                                  bool skipRangeValidation,
                                  uint64_t firstCpuVa = 0ull) noexcept
{
    if (!destination || !storage.PackedBytes()) return false;
    return VisitStorageSegments(storage, reinterpret_cast<uintptr_t>(source),
        [&](uintptr_t va, size_t packedOff, size_t bytes) noexcept {
            auto* dst = destination + packedOff;
            if (skipRangeValidation)
                return CopyUmaBytesGuarded(reinterpret_cast<const void*>(va), dst, bytes);
            if (packedOff == 0u && firstCpuVa != 0ull) {
                uma_upload::UmaRangeProbeResult probe{};
                probe.readable = true;
                probe.cpuVa = firstCpuVa;
                return uma_upload::CopyProbedUmaBytes(va, probe, dst, bytes);
            }
            return uma_upload::FastSafeCopyUmaBytesZeroExcept(va, dst, bytes);
        });
}

// Report failure separately from zero content; an unreadable range must never
// be mistaken for an all-zero upload. Nonzero content short-circuits the scan.
inline bool ScanStorageNonZero(const ScarlettSubresourceStorage& storage,
                               const std::byte* source, bool skipRangeValidation,
                               bool& outNonZero) noexcept
{
    outNonZero = false;
    bool failed = false;
    const bool complete = VisitStorageSegments(storage, reinterpret_cast<uintptr_t>(source),
        [&](uintptr_t va, size_t, size_t bytes) noexcept {
            const auto* ptr = reinterpret_cast<const void*>(va);
            failed = !(skipRangeValidation ? ScanUmaBytesGuarded(
                static_cast<const std::byte*>(ptr), bytes, outNonZero)
                : HasNonZeroUmaBytes(ptr, bytes, outNonZero));
            return !failed && !outNonZero;
        });
    return !failed && (complete || outNonZero);
}

} // namespace pc_compat::uma_upload_detail
