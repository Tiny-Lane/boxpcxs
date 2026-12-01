#include "../common/reserve_for_append.h"
#include "../common/recording_pointer_set.h"
#include "scarlett_translated_shader_cache.h"
#include "scarlett_fallback_sampler_heap.h"
#include "translated/compute_dispatch_geometry.h"

#include <cstdio>

namespace {
using namespace pc_compat::translated_shader_cache;

bool TestTranslatedDispatchGeometry()
{
    using pc_compat::scarlett_compute::ValidateTranslatedDispatchGroups;
    // Legal large producer grids must not be limited by an arbitrary work budget.
    constexpr UINT axis = D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
    return ValidateTranslatedDispatchGroups(8192, 4096, 1) == nullptr &&
        ValidateTranslatedDispatchGroups(axis, 1, 1) == nullptr &&
        ValidateTranslatedDispatchGroups(axis + 1, 1, 1) != nullptr &&
        ValidateTranslatedDispatchGroups(1, axis + 1, 1) != nullptr &&
        ValidateTranslatedDispatchGroups(1, 1, axis + 1) != nullptr;
}

bool TestFallbackSamplerReuse()
{
    using Microsoft::WRL::ComPtr;
    const HMODULE d3d = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto create = d3d ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf())))) {
        return false;
    }
    pc_compat::FallbackSamplerHeapCache graphics, compute;
    auto* heap = graphics.Acquire(device.Get());
    if (!heap || heap->GetDesc().NumDescriptors != D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE ||
        heap->GetDesc().Type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ||
        heap->GetDesc().Flags != D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) return false;
    for (unsigned i = 0; i < 4096u; ++i) {
        if (compute.Acquire(device.Get()) != heap || graphics.Acquire(device.Get()) != heap) return false;
    }
    std::puts("fallback sampler: 8193 acquisitions, one native heap across two owners");
    return true;
}

bool TestRetentionIndex()
{
    std::vector<uint32_t> objects(8192u);
    pc_compat::RecordingPointerSet<uint32_t> index;
    for (unsigned pass = 0; pass < 3u; ++pass) {
        for (auto& obj : objects) {
            if (index.Contains(&obj) || !index.Insert(&obj)) return false;
        }
        for (auto it = objects.rbegin(); it != objects.rend(); ++it) {
            if (!index.Contains(&*it) || index.Insert(&*it)) return false;
        }
        index.Clear();
    }
    std::puts("retention index: 8192 distinct objects, repeated reverse lookups and reset");
    return true;
}

bool TestGrowth()
{
    std::vector<uint32_t> exact, geometric;
    size_t exactAlloc = 0, geometricAlloc = 0, exactMoves = 0, geometricMoves = 0;
    for (uint32_t i = 0; i < 8192u; ++i) {
        const auto oldExact = exact.capacity();
        const auto oldGeometric = geometric.capacity();
        exact.reserve(exact.size() + 1u);
        pc_compat::ReserveForAppend(geometric, 1u);
        if (oldExact != exact.capacity()) {
            ++exactAlloc;
            exactMoves += exact.size();
        }
        if (oldGeometric != geometric.capacity()) {
            ++geometricAlloc;
            geometricMoves += geometric.size();
        }
        if (geometric.capacity() <= geometric.size()) return false;
        exact.push_back(i);
        geometric.push_back(i);
    }
    std::printf("append growth: reallocations %zu -> %zu; relocated elements %zu -> %zu\n",
        exactAlloc, geometricAlloc, exactMoves, geometricMoves);
    return exact == geometric && geometricAlloc < 40u && geometricMoves < 32768u;
}

bool TestPacking()
{
    TranslatedStagePlan plan;
    plan.userDataDwords = 64u;
    for (uint32_t i = 0; i < 64u; ++i) {
        const uint8_t slot = i % 2u == 0u ? uint8_t{0} : uint8_t{255};
        plan.userData.push_back(UserDataEntry{i, slot, kRootKindTable, 0u, 0u});
    }
    std::array<uint32_t, kMaxUserDataDwords> words{};
    uint32_t count = 0, calls = 0, generation = 0;
    auto constant = [](uint8_t, uint32_t, uint32_t&) noexcept { return false; };
    auto resolve = [&](uint8_t slot, uint32_t& index, bool& sampler) noexcept {
        ++calls;
        sampler = slot == 255u;
        index = (sampler ? 7u : 0u) + generation;
        return true;
    };
    for (generation = 0; generation < 2u; ++generation) {
        if (!FillTranslatedUserDataDwords(plan, constant, resolve, words, count) ||
            count != 64u || calls != (generation + 1u) * 2u) return false;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t expected = i % 2u == 0u ? generation * 32u : (7u + generation) * 16u;
            if (words[i] != expected) return false;
        }
    }
    std::printf("table packing: resolver calls per stage 64 -> %u; fresh resolution on next stage\n", calls / 2u);
    uint8_t failed = 0;
    const char* reason = nullptr;
    auto reject = [](uint8_t slot, uint32_t& index, bool& sampler) noexcept {
        index = 0;
        sampler = false;
        return slot != 255u;
    };
    return !FillTranslatedUserDataDwords(plan, constant, reject, words, count, &failed, &reason) &&
        failed == 255u && reason != nullptr;
}
}

int main()
{
    if (!TestTranslatedDispatchGeometry() || !TestGrowth() || !TestPacking() ||
        !TestFallbackSamplerReuse() || !TestRetentionIndex()) {
        std::puts("recording CPU regression FAILED");
        return 1;
    }
    std::puts("recording CPU regression PASSED");
    return 0;
}
