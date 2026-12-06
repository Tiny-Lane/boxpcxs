#include "scarlett_writable_buffer_family.h"
#include "scarlett_buffer_alias_layout.h"
#include "scarlett_writable_buffer_tiles.h"

#include <algorithm>
#include <climits>
#include <new>
#include <numeric>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace pc_compat {

HRESULT BuildWritableBufferTileLayout(std::span<const WritableBufferAliasWindow> windows,
    WritableBufferTileLayout& out) noexcept
try
{
    if (windows.empty()) return E_INVALIDARG;
    constexpr UINT64 pageBytes = 4096ull;
    constexpr UINT64 tileBytes = WritableBufferTileLayout::TileBytes;
    constexpr UINT64 tileMask = tileBytes - 1ull;
    const auto firstByte = [](const XMemCompatPhysicalLayoutSpan& span) noexcept {
        return span.firstPfn * pageBytes + (span.cpuVa & (pageBytes - 1ull));
    };
    WritableBufferTileLayout result;
    result.nativeOrigins.reserve(windows.size());
    std::unordered_map<UINT64, UINT> tileByPhysical;
    for (const auto& window : windows) {
        if (!window.logicalBytes || window.spans.empty()) return E_INVALIDARG;
        const auto virtualBase = static_cast<UINT64>(result.heapTileOffsets.size()) * tileBytes;
        const auto firstOffset = firstByte(window.spans.front()) & tileMask;
        if (window.logicalBytes > UINT64_MAX - virtualBase - firstOffset) return E_BOUNDS;
        const UINT64 virtualOrigin = virtualBase + firstOffset;
        const UINT64 virtualLimit = virtualOrigin + window.logicalBytes;
        if ((virtualLimit - 1ull) / tileBytes >= UINT_MAX) return E_BOUNDS;
        result.nativeOrigins.push_back(virtualOrigin);

        UINT64 covered = 0ull;
        for (const auto& span : window.spans) {
            if (span.sourceOffset >= window.logicalBytes) break;
            if (span.sourceOffset != covered || !span.bytes || !span.firstPfn || !span.cpuVa ||
                span.firstPfn > UINT64_MAX / pageBytes) return DXGI_ERROR_UNSUPPORTED;
            UINT64 physical = firstByte(span);
            UINT64 virtualAddress = virtualOrigin + covered;
            UINT64 bytes = (std::min)(span.bytes, window.logicalBytes - covered);
            if ((physical & tileMask) != (virtualAddress & tileMask) || bytes - 1ull > UINT64_MAX - physical) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            covered += bytes;
            while (bytes) {
                const UINT64 physicalTile = physical / tileBytes;
                const auto slot = tileByPhysical.try_emplace(physicalTile, result.uniqueTileCount);
                if (slot.second) ++result.uniqueTileCount;
                const auto virtualTile = static_cast<size_t>(virtualAddress / tileBytes);
                if (virtualTile == result.heapTileOffsets.size()) {
                    result.heapTileOffsets.push_back(slot.first->second);
                } else if (result.heapTileOffsets[virtualTile] != slot.first->second) {
                    return DXGI_ERROR_UNSUPPORTED;
                }
                const UINT64 step = (std::min)(bytes, tileBytes - (virtualAddress & tileMask));
                virtualAddress += step;
                physical += step;
                bytes -= step;
            }
        }
        if (covered != window.logicalBytes) return DXGI_ERROR_UNSUPPORTED;
    }
    std::vector<UINT> nativeTiles(result.uniqueTileCount);
    std::iota(nativeTiles.begin(), nativeTiles.end(), 0u);
    for (size_t i = 0u; i < windows.size(); ++i) {
        auto& origin = result.nativeOrigins[i];
        const UINT64 inTile = origin & tileMask;
        const size_t tileCount = static_cast<size_t>((inTile + windows[i].logicalBytes - 1ull) / tileBytes + 1ull);
        const auto tiles = std::span(result.heapTileOffsets).subspan(origin / tileBytes, tileCount);
        // Contiguous heap runs already have a linear mapping in the prefix.
        const bool contiguous = std::adjacent_find(tiles.begin(), tiles.end(), [](UINT a, UINT b) noexcept {
            return UINT64{a} + 1ull != b;
        }) == tiles.end();
        if (contiguous) {
            origin = UINT64{tiles.front()} * tileBytes + inTile;
        } else {
            // A single logical CopyBufferRegion can write this entire view.
            // D3D12 does not define write order for duplicate destination
            // mappings, so keep the rejection for self-overlapping windows.
            std::vector<UINT> ordered(tiles.begin(), tiles.end());
            std::sort(ordered.begin(), ordered.end());
            if (std::adjacent_find(ordered.begin(), ordered.end()) != ordered.end()) return DXGI_ERROR_UNSUPPORTED;
            if (tiles.size() > UINT_MAX - nativeTiles.size()) return E_BOUNDS;
            origin = nativeTiles.size() * tileBytes + inTile;
            nativeTiles.insert(nativeTiles.end(), tiles.begin(), tiles.end());
        }
    }
    result.heapTileOffsets = std::move(nativeTiles);
    result.aliasStarts.resize(static_cast<size_t>(result.uniqueTileCount) + 1u);
    for (const UINT tile : result.heapTileOffsets) ++result.aliasStarts[static_cast<size_t>(tile) + 1u];
    std::partial_sum(result.aliasStarts.begin(), result.aliasStarts.end(), result.aliasStarts.begin());
    result.aliasTiles.resize(result.heapTileOffsets.size());
    auto next = result.aliasStarts;
    for (UINT i = 0u; i < result.heapTileOffsets.size(); ++i) {
        result.aliasTiles[next[result.heapTileOffsets[i]]++] = i;
    }
    out = std::move(result);
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
catch (const std::length_error&) { return E_OUTOFMEMORY; }

namespace {

using Registry = ScarlettResourceAddressRegistry;
using Window = XMemCompatPhysicalAliasQuery;
using Slice = XMemCompatPhysicalAliasSlice;

UINT64 LogicalBytes(const Registry::SpanMetadata& binding) noexcept
{
    return (std::min)(binding.scarlettDesc.Width, binding.backingBytes);
}

template<typename Function, typename Span>
HRESULT ReadPhysicalBatch(Function query, UINT64 generation, std::span<const Window> windows,
    std::vector<Span>& spans, std::vector<Slice>& slices)
{
    if (windows.size() > UINT32_MAX || spans.size() > UINT32_MAX) return E_BOUNDS;
    slices.resize(windows.size());
    for (;;) {
        UINT32 required = 0u;
        UINT64 observed = 0ull;
        const BOOL ok = query(windows.data(), static_cast<UINT32>(windows.size()), spans.data(),
            static_cast<UINT32>(spans.size()), slices.data(), &required, &observed);
        if (observed != generation) return HRESULT_FROM_WIN32(ERROR_RETRY);
        if (ok) {
            if (required > spans.size() || std::any_of(slices.begin(), slices.end(), [required](const Slice& s) {
                    return s.firstSpan > required || s.spanCount > required - s.firstSpan;
                })) return E_UNEXPECTED;
            spans.resize(required);
            return S_OK;
        }
        if (required <= spans.size()) return E_FAIL;
        spans.resize(required);
    }
}

struct FamilyDiscovery {
    decltype(&XMemCompatQueryPhysicalAliasesBatch) queryAliases;
    decltype(&XMemCompatQueryPhysicalLayoutBatch) queryLayout;
    UINT64 generation;
    UINT64 seedToken;
    WritableBufferFamilyPlan plan;

    HRESULT Build(const Registry::BufferAliasReadView& registry) noexcept
    try {
        Registry::SpanMetadata seed{};
        if (!registry.TryPeekBufferRegistration(seedToken, seed) ||
            !LogicalBytes(seed) || !seed.baseAddress) return E_INVALIDARG;

        std::vector<Registry::SpanMetadata> members{seed};
        std::vector<Window> windows;
        std::vector<Slice> slices;
        std::vector<XMemCompatPhysicalAliasSpan> aliases;
        // Follow newly exposed neighbors in waves. A non-overlapping pair
        // can still share a backing through a third buffer.
        for (size_t begin = 0u; begin < members.size();) {
            const size_t end = members.size();
            for (size_t i = begin; i < end; ++i) {
                windows.push_back({members[i].baseAddress, LogicalBytes(members[i])});
            }
            const auto frontier = std::span<const Window>{windows}.subspan(begin);
            HRESULT hr = ReadPhysicalBatch(queryAliases, generation, frontier, aliases, slices);
            if (FAILED(hr)) return hr;
            for (const auto& window : frontier) {
                // Identical VA intervals need no XMem reverse-index edge.
                hr = registry.CollectOverlappingBufferWindows(window.startTitleVa, window.totalBytes, members);
                if (FAILED(hr)) return hr;
            }
            for (const auto& alias : aliases) {
                hr = registry.CollectOverlappingBufferWindows(alias.aliasVa, alias.bytes, members);
                if (FAILED(hr)) return hr;
            }
            begin = end;
        }
        if (members.size() == 1u) return S_FALSE;

        std::vector<XMemCompatPhysicalLayoutSpan> layout;
        HRESULT hr = ReadPhysicalBatch(queryLayout, generation, windows, layout, slices);
        if (FAILED(hr)) return hr;
        std::vector<WritableBufferAliasWindow> inputs;
        inputs.reserve(windows.size());
        for (size_t i = 0u; i < windows.size(); ++i) {
            const auto& slice = slices[i];
            inputs.push_back({windows[i].totalBytes,
                std::span<const XMemCompatPhysicalLayoutSpan>{layout}.subspan(slice.firstSpan, slice.spanCount)});
        }
        std::vector<UINT64> origins(windows.size());
        hr = SolveWritableBufferAliasLayout(inputs, origins, plan.nativeBytes);
        if (hr == DXGI_ERROR_UNSUPPORTED) {
            auto tiles = std::make_shared<WritableBufferTileLayout>();
            hr = BuildWritableBufferTileLayout(inputs, *tiles);
            if (SUCCEEDED(hr)) {
                origins = tiles->nativeOrigins;
                plan.nativeBytes = tiles->NativeBytes();
                plan.storageBytes = tiles->StorageBytes();
                plan.tiles = std::move(tiles);
            }
        }
        if (FAILED(hr)) return hr;
        if (!plan.tiles) plan.storageBytes = plan.nativeBytes;
        hr = mapped_identity::AcquireDirectPhysicalLayoutLease(windows, generation, plan.physicalLayout);
        if (FAILED(hr)) return hr;
        plan.mappingGeneration = generation;

        plan.members.reserve(members.size());
        for (size_t i = 0u; i < members.size(); ++i) {
            plan.members.push_back({members[i], origins[i]});
        }
        std::sort(plan.members.begin(), plan.members.end(), [](const auto& a, const auto& b) {
            return a.nativeOrigin < b.nativeOrigin ||
                (a.nativeOrigin == b.nativeOrigin && a.binding.token < b.binding.token);
        });
        std::vector<WritableBufferFamilySpan> spans;
        for (const auto& member : plan.members) {
            const UINT64 begin = member.nativeOrigin;
            const UINT64 bytes = LogicalBytes(member.binding);
            if (plan.tiles) {
                plan.tiles->VisitStorageRanges(begin, begin + bytes, [&](UINT64 native, UINT64 storage, UINT64 length) {
                    spans.push_back({member.binding.baseAddress + (native - begin), storage, length});
                });
            } else {
                spans.push_back({member.binding.baseAddress, begin, bytes});
            }
        }
        std::stable_sort(spans.begin(), spans.end(), [](const auto& a, const auto& b) {
            return a.nativeOffset < b.nativeOffset;
        });
        UINT64 covered = 0ull;
        for (auto span : spans) {
            const UINT64 end = span.nativeOffset + span.bytes;
            if (end <= covered) continue;
            if (!plan.tiles && span.nativeOffset > covered) return E_UNEXPECTED;
            const UINT64 clipped = (std::max)(covered, span.nativeOffset) - span.nativeOffset;
            span.titleVa += clipped;
            span.nativeOffset += clipped;
            span.bytes -= clipped;
            plan.cpuSpans.push_back(span);
            covered = end;
        }
        // A short logical tile tail can leave padding outside every window.
        return plan.tiles || covered == plan.storageBytes ? S_OK : E_UNEXPECTED;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (const std::length_error&) {
        return E_OUTOFMEMORY;
    }
};

} // namespace

HRESULT PlanWritableBufferFamily(const Registry& registry, UINT64 seedToken, WritableBufferFamilyPlan& out) noexcept
{
    if (!seedToken) return E_INVALIDARG;
    const auto module = GetModuleHandleW(L"xmem.dll");
    if (!module) return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
    const auto aliases = reinterpret_cast<decltype(&XMemCompatQueryPhysicalAliasesBatch)>(
        GetProcAddress(module, "XMemCompatQueryPhysicalAliasesBatch"));
    const auto layout = reinterpret_cast<decltype(&XMemCompatQueryPhysicalLayoutBatch)>(
        GetProcAddress(module, "XMemCompatQueryPhysicalLayoutBatch"));
    if (!aliases || !layout) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    UINT64 generation = 0ull;
    if (!mapped_identity::TryGetStableMappingGeneration(generation)) return HRESULT_FROM_WIN32(ERROR_RETRY);
    FamilyDiscovery discovery{aliases, layout, generation, seedToken, {}};
    struct LockedDiscovery {
        const Registry& registry;
        FamilyDiscovery& discovery;
    } work{registry, discovery};
    const HRESULT hr = registry.WithBufferAliasReadView([](const Registry::BufferAliasReadView& read, void* param) noexcept {
        auto& context = *static_cast<LockedDiscovery*>(param);
        context.discovery.plan.registryEpoch = context.registry.BufferMutationEpoch();
        return context.discovery.Build(read);
    }, &work);
    if (hr == S_OK) out = std::move(discovery.plan);
    return hr;
}

} // namespace pc_compat
