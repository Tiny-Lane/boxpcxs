#pragma once

#include "../../translated/native_compile_cache.h"

#include <array>
#include <chrono>
#include <map>
#include <thread>

namespace pc_compat::test_fixtures {

// Exercise the production admission and completion paths without touching
// the driver or relying on measured DXC durations to force overlap.
inline bool TestNativeCompileCache()
{
    using native_shader::HostCode;
    using native_shader::NativeCompileCache;
    using native_shader::NativeFailureCache;
    using native_shader::PixelProfile;
    using native_shader::Stage;
    using namespace std::chrono_literals;
    {
        // Force collisions without relying on a particular host hash.
        // The two guest programs differ only after an embedded NUL.
        using Bucket = native_shader::GraphicsStageBucket;
        Bucket bucket;
        const auto find=[&](Stage stage, std::string_view bytes, UINT flat=0) {
            return bucket.GetOrBuild(stage,bytes,flat,[](Bucket::Entry&) { return false; });
        };
        const auto publish=[&](Stage stage, std::string_view bytes, const HostCode& code,
                               UINT rows, const native_shader::GraphicsSignature& signature, UINT flat=0) {
            return bucket.GetOrBuild(stage,bytes,flat,[&](Bucket::Entry& entry) {
                entry.code=code;
                entry.rows=rows;
                entry.signature=signature;
                return true;
            });
        };
        native_shader::GraphicsSignature io{};
        io.colorTargets = 3;
        std::string guest(Bucket::budget * 3 / 8, '\0'), other = guest;
        other.back() = 'x';
        HostCode blob = std::make_shared<std::vector<uint8_t>>(Bucket::budget / 8, uint8_t{7});
        const auto weak = std::weak_ptr(blob);
        publish(Stage::Pixel, guest, blob, 2, io);
        publish(Stage::Pixel, other, {}, UINT_MAX, {});
        if (find(Stage::Vertex, guest)) return false;
        auto reject = find(Stage::Pixel, other);
        auto hit = find(Stage::Pixel, guest);
        if (!reject || reject->code || !hit || hit->code != blob ||
            hit->signature.colorTargets != 3 || hit->rows != 2) return false;
        // The additional quarter exceeds the aggregate limit only when
        // host bytes are counted. The most recently used stage survives.
        const std::string meshKey(Bucket::budget / 4, 'a'), budgetKey(Bucket::budget, 'b');
        publish(Stage::Mesh, meshKey, {}, UINT_MAX, {});
        if (find(Stage::Pixel, other) || find(Stage::Pixel, guest) != hit) return false;
        publish(Stage::Pixel, budgetKey, blob, 3, io);
        if (find(Stage::Pixel, budgetKey) || !find(Stage::Mesh, meshKey)) return false;
        publish(Stage::Vertex, budgetKey, {}, UINT_MAX, {});
        blob.reset();
        if (find(Stage::Mesh, meshKey) || find(Stage::Pixel, guest) ||
            !find(Stage::Vertex, budgetKey) || hit->code->front() != 7) return false;
        hit.reset();
        if (!weak.expired()) return false;
        // Admit the exact combined bound, retain the flat-row identity,
        // and reject one byte over without disturbing the resident entry.
        const std::string producer(Bucket::budget / 4, 'p');
        HostCode large = std::make_shared<std::vector<uint8_t>>(Bucket::budget - producer.size(), uint8_t{9});
        publish(Stage::Mesh, producer, large, 2, io, 1);
        publish(Stage::Mesh, producer + "x", large, 2, io, 1);
        auto resident = find(Stage::Mesh, producer, 1);
        if (!resident || resident->code != large || find(Stage::Mesh, producer) ||
            find(Stage::Mesh, producer + "x", 1)) return false;
        // A failed owner must release its reservation. A recursive
        // request must never join its own unfinished translation.
        if (bucket.GetOrBuild(Stage::Vertex, "first", 0, [](Bucket::Entry&) -> bool {
                throw std::bad_alloc();
            })) return false;
        std::atomic<unsigned> builds{0};
        std::array<Bucket::Hit, 4> hits;
        {
            std::atomic<unsigned> ready{0};
            std::array<std::jthread, 4> writers;
            for (size_t i=0;i<writers.size();++i) writers[i] = std::jthread([&,i] {
                ++ready;
                hits[i]=bucket.GetOrBuild(Stage::Vertex, "first", 0, [&](Bucket::Entry& entry) {
                    ++builds;
                    const auto end=std::chrono::steady_clock::now()+5s;
                    while (ready!=hits.size() && std::chrono::steady_clock::now()<end)
                        std::this_thread::yield();
                    if (ready!=hits.size() || find(Stage::Vertex,"first")) return false;
                    entry.rows=7;
                    return true;
                });
            });
        }
        if (builds!=1 || !hits.front() || hits.front()->rows!=7 ||
            !std::all_of(hits.begin(),hits.end(),[&](auto& hit){return hit==hits.front();})) return false;
        for (size_t i = 1; i < Bucket::slots; ++i)
            publish(Stage::Vertex, std::to_string(i), {}, UINT_MAX, {});
        if (!find(Stage::Vertex, "first")) return false;
        publish(Stage::Vertex, "overflow", {}, UINT_MAX, {});
        if (find(Stage::Vertex, "1") || !find(Stage::Vertex, "2") ||
            !find(Stage::Vertex, "first")) return false;
    }
    {
        // Exercise handoff order independently of OS thread wake timing.
        using Admission = native_shader::NativeCompileAdmission;
        using Priority = Admission::Priority;
        std::atomic<Priority> background{Priority::BackgroundPrewarm}, promoted{Priority::BackgroundPrewarm};
        std::atomic<bool> single{false}, joined{false};
        Admission slots;
        Admission::Request active[]{{nullptr,single},{nullptr,single},{nullptr,single},{nullptr,single},
            {nullptr,single},{nullptr,single},{nullptr,single},{nullptr,single}};
        unsigned done = 0;
        for (unsigned i = 0; i < 8; ++i) {
            if (!slots.Acquire(active[i])) return false;
        }
        Admission::Request oldest{&background, single}, dispatch{&promoted, single},
            shared{&background, joined}, graphics{nullptr, single}, next{nullptr, single};
        if (slots.Acquire(oldest) || slots.Acquire(dispatch) || slots.Acquire(shared) ||
            slots.Acquire(graphics)) return false;
        promoted = Priority::High;
        slots.Release(active[done++]);
        if (!dispatch.granted || oldest.granted || shared.granted || graphics.granted) return false;
        joined = true;
        slots.Release(active[done++]);
        if (!shared.granted || oldest.granted || graphics.granted) return false;
        slots.Release(active[done++]);
        if (!graphics.granted || oldest.granted || slots.Acquire(next)) return false;
        // Further foreground arrivals cannot starve the oldest prewarm.
        slots.Release(active[done++]);
        if (!oldest.granted || next.granted) return false;
        slots.Release(active[done++]);
        if (!next.granted) return false;
        slots.Release(oldest);
        slots.Release(shared);
        slots.Release(dispatch);
        slots.Release(graphics);
        slots.Release(next);
        while (done < 8) slots.Release(active[done++]);

        // Active synchronous graphics leaves room for its next stages.
        // Releasing the final consumer must wake every eligible owner.
        Admission::Request pixel{nullptr, single}, producer{nullptr, single};
        if (!slots.Acquire(pixel)) return false;
        Admission::Request jobs[]{{&background,single},{&background,single},
            {&background,single},{&background,single},{&background,single},
            {&background,single},{&background,single},{&background,single}};
        for (unsigned i = 0; i < 8; ++i)
            if (slots.Acquire(jobs[i]) != (i < 4)) return false;
        if (!slots.Acquire(producer)) return false;
        slots.Release(pixel);
        if (jobs[4].granted) return false;
        slots.Release(producer);
        for (auto& job : jobs) if (!job.granted) return false;
        background = Priority::High;
        for (auto& job : jobs) slots.Release(job);
    }
    NativeCompileCache<> cache;
    std::mutex gate;
    std::condition_variable wake;
    unsigned calls = 0, active = 0, peak = 0, started = 0;
    bool release = false;
    const auto gated = [&](std::string_view source, std::wstring_view profile, auto& bytes) -> HRESULT {
        if (profile != L"cs_6_6" || source.size() != 3 || source[1] != '\0') return E_INVALIDARG;
        std::unique_lock lock(gate);
        ++calls;
        if (++active > peak) peak = active;
        wake.notify_all();
        const bool done = wake.wait_for(lock, 5s, [&] { return release; });
        --active;
        if (!done) return E_ABORT;
        bytes.push_back(static_cast<uint8_t>(source.back()));
        return source.front() == '!' ? E_ABORT : S_OK;
    };
    // Exercise multiple waves of queued owners and same-key joins. Only
    // bytes after the embedded NUL distinguish the successful programs.
    constexpr size_t callers = 24, keys = 17;
    std::array<HostCode, callers> results;
    std::array<HRESULT, callers> status{};
    const auto wave = [&](auto& target, bool fail) {
        calls = active = peak = started = 0;
        release = false;
        std::array<std::jthread, callers> threads;
        for (size_t i = 0; i < threads.size(); ++i) {
            threads[i] = std::jthread([&, i] {
                {
                    std::lock_guard lock(gate);
                    ++started;
                    wake.notify_all();
                }
                std::string source = fail ? std::string("!\0x", 3)
                    : std::string{'s', '\0', static_cast<char>('a' + i % keys)};
                status[i] = target.Compile(std::move(source), Stage::Compute, true, results[i], gated);
            });
        }
        std::unique_lock lock(gate);
        const bool ready = wake.wait_for(lock, 5s, [&] {
            return started == callers && active >= (fail ? 1u : 8u);
        });
        release = true;
        lock.unlock();
        wake.notify_all();
        return ready; // jthread destruction joins all callers before the checks.
    };
    const auto verifyWave = [&](auto& target) {
        if (!wave(target, false) || calls != keys || peak != 8) return false;
        for (size_t i = 0; i < results.size(); ++i)
            if (status[i] != S_OK || !results[i] || results[i] != results[i % keys] ||
                results[i]->size() != 1 || results[i]->front() != 'a' + i % keys) return false;
        return true;
    };
    // Force all 17 inputs into one lookup range. A later colliding owner
    // must still be discoverable while earlier owners are queued or active.
    struct Collide { size_t operator()(const std::string&) const noexcept { return 0; } };
    NativeCompileCache<Collide> collisions;
    if (!verifyWave(collisions) || !verifyWave(cache)) return false;

    HostCode code = results.front();
    // An arriving caller may retry after a failed owner leaves. No two
    // owners may compile this key at once or publish its partial output.
    if (!wave(cache, true) || peak != 1) return false;
    for (size_t i = 0; i < results.size(); ++i)
        if (status[i] != E_ABORT || results[i]) return false;
    const auto retry = [&](auto compiler) {
        return cache.Compile("retry", Stage::Compute, false, code, compiler);
    };
    // Even a partial output must be discarded. A new caller can retry
    // the same key after a failed or throwing owner, without a stale job.
    if (retry([](auto, auto, auto& out) { out.push_back(1); return E_INVALIDARG; }) != E_INVALIDARG || code ||
        retry([](auto, auto, auto&) -> HRESULT { throw std::bad_alloc{}; }) != E_OUTOFMEMORY || code ||
        retry([](auto, auto, auto&) -> HRESULT { throw 1; }) != E_FAIL || code ||
        retry([](auto, auto, auto&) { return S_OK; }) != E_FAIL || code) return false;

    const auto success = [](auto, std::wstring_view target, auto& out) {
        out.push_back(static_cast<uint8_t>(target == L"cs_6_0" ? 1 : target == L"ps_6_0" ? 2 : 3));
        return S_OK;
    };
    if (cache.Compile(std::string("!\0x", 3), Stage::Compute, true, code, success) != S_OK ||
        !code || code->front() != 3) return false;
    if (retry(success) != S_OK || !code || code->front() != 1) return false;
    const auto original = code;
    // Identical HLSL can require different DXC profiles. Neither a source
    // hit nor a default compute profile may cover another stage.
    struct Profile { Stage stage; bool heap; std::wstring_view target; PixelProfile pixel=PixelProfile::Default; };
    constexpr Profile profiles[]{
        {Stage::Vertex, false, L"vs_6_0"}, {Stage::Vertex, true, L"vs_6_6"},
        {Stage::Pixel, false, L"ps_6_0"}, {Stage::Pixel, true, L"ps_6_6"},
        {Stage::Pixel, false, L"ps_6_1",PixelProfile::Barycentrics},
        {Stage::Pixel, false, L"ps_6_6",PixelProfile::Helpers},
        {Stage::Pixel, true, L"ps_6_6",PixelProfile::Helpers},
        {Stage::Pixel, true, L"ps_6_6",PixelProfile::Barycentrics},
        {Stage::Pixel, false, L"ps_6_7",PixelProfile::HelperWaves},
        {Stage::Pixel, true, L"ps_6_7",PixelProfile::HelperWaves},
        {Stage::Compute, false, L"cs_6_0"}, {Stage::Compute, true, L"cs_6_6"},
        {Stage::Mesh, false, L"ms_6_5"}, {Stage::Mesh, true, L"ms_6_6"},
        {Stage::Amplification, false, L"as_6_5"}, {Stage::Amplification, true, L"as_6_6"}
    };
    // Different feature combinations sharing a target must return the same
    // immutable object. Every distinct target must still reach the compiler.
    std::map<std::wstring_view, HostCode> byTarget;
    for (const auto& profile : profiles) {
        bool compiled = false;
        const auto check = [&](auto, std::wstring_view target, auto& out) {
            compiled = true;
            if (target != profile.target) return E_INVALIDARG;
            out.push_back(1);
            return S_OK;
        };
        if (cache.Compile("profile", profile.stage, profile.heap, code, check, profile.pixel) != S_OK ||
            !code || code->front() != 1) return false;
        const auto [entry, first] = byTarget.emplace(profile.target, code);
        if (compiled != first || entry->second != code) return false;
    }
    if (cache.Compile("profile", static_cast<Stage>(UINT_MAX), false, code, success) != DXGI_ERROR_UNSUPPORTED || code ||
        cache.Compile("profile", Stage::Compute, true, code, success, PixelProfile::Helpers) != DXGI_ERROR_UNSUPPORTED || code ||
        cache.Compile("profile", Stage::Pixel, true, code, success, static_cast<PixelProfile>(255)) != DXGI_ERROR_UNSUPPORTED || code)
        return false;
    // A failed owner must leave the equivalent target available for retry.
    if (cache.Compile("retry-ps", Stage::Pixel, true, code, [](auto, auto, auto&) { return E_ABORT; }) != E_ABORT ||
        code || cache.Compile("retry-ps", Stage::Pixel, false, code, success, PixelProfile::Helpers) != S_OK ||
        !code || code->front() != 3) return false;
    for (unsigned i = 0; i < 512; ++i)
        if (cache.Compile("evict" + std::to_string(i), Stage::Compute, false, code, success) != S_OK) return false;
    // A caller can retain an old object after its key has been evicted.
    if (retry(success) != S_OK || !code || code == original || original->front() != 1) return false;

    // The failure cache matches only the same epoch, digest, length and
    // target, and Erase removes the record so a demand retry can compile.
    NativeFailureCache failures;
    std::array<uint8_t, 32> digest{};
    digest.fill(7);
    const NativeFailureCache::Key key{42, digest, 100, L"ps_6_0"};
    HRESULT recorded = S_OK;
    if (failures.Lookup(key, recorded)) return false;
    failures.Record(key, E_FAIL);
    if (!failures.Lookup(key, recorded) || recorded != E_FAIL) return false;
    NativeFailureCache::Key other = key;
    other.epoch = 43;
    if (failures.Lookup(other, recorded)) return false;
    other = key;
    other.target = L"ps_6_6";
    if (failures.Lookup(other, recorded)) return false;
    other = key;
    other.length = 101;
    if (failures.Lookup(other, recorded)) return false;
    other = key;
    other.digest[0] = 8;
    if (failures.Lookup(other, recorded)) return false;
    failures.Erase(key);
    if (failures.Lookup(key, recorded)) return false;
    for (unsigned i = 0; i < 512; ++i) {
        NativeFailureCache::Key filler = key;
        filler.digest[0] = static_cast<uint8_t>(i & 255);
        filler.digest[1] = static_cast<uint8_t>((i >> 8) & 255);
        filler.length = 1000 + i;
        failures.Record(filler, E_FAIL);
    }
    return !failures.Lookup(key, recorded);
}

} // namespace pc_compat::test_fixtures
