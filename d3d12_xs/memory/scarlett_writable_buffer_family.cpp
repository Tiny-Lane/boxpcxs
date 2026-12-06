#include "scarlett_writable_buffer_family.h"
#include "scarlett_buffer_alias_layout.h"

#include <algorithm>
#include <new>
#include <stdexcept>

namespace pc_compat {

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
        if (FAILED(hr)) return hr;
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
        UINT64 covered = 0ull;
        for (const auto& member : plan.members) {
            const UINT64 end = member.nativeOrigin + LogicalBytes(member.binding);
            if (end <= covered) continue;
            if (member.nativeOrigin > covered) return E_UNEXPECTED;
            const UINT64 offset = covered - member.nativeOrigin;
            plan.cpuSpans.push_back({member.binding.baseAddress + offset, covered, end - covered});
            covered = end;
        }
        return covered == plan.nativeBytes ? S_OK : E_UNEXPECTED;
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
