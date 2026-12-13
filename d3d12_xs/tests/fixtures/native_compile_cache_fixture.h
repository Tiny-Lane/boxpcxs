#pragma once

#include "../../translated/native_compile_cache.h"

#include <array>
#include <chrono>
#include <thread>

namespace pc_compat::test_fixtures {

// Exercise the production admission and completion paths without touching
// the driver or relying on measured DXC durations to force overlap.
inline bool TestNativeCompileCache()
{
    using native_shader::HostCode;
    using native_shader::NativeCompileCache;
    using native_shader::Stage;
    using namespace std::chrono_literals;
    NativeCompileCache cache;
    std::mutex gate;
    std::condition_variable wake;
    unsigned calls = 0, active = 0, peak = 0;
    bool release = false;
    const auto gated = [&](std::string_view source, std::wstring_view profile, auto& bytes) -> HRESULT {
        if (profile != L"cs_6_6") return E_INVALIDARG;
        std::unique_lock lock(gate);
        ++calls;
        if (++active > peak) peak = active;
        wake.notify_all();
        const bool done = wake.wait_for(lock, 5s, [&] { return release; });
        --active;
        if (!done) return E_ABORT;
        bytes.push_back(static_cast<uint8_t>(source.front()));
        return S_OK;
    };
    // Twelve callers, nine keys. A backend retaining a four-way shard
    // lock cannot admit the eight distinct, simultaneously blocked builds.
    std::array<HostCode, 12> results;
    std::array<HRESULT, 12> status{};
    {
        std::array<std::jthread, 12> threads;
        for (size_t i = 0; i < threads.size(); ++i) {
            threads[i] = std::jthread([&, i] {
                status[i] = cache.Compile(std::to_string(i % 9), Stage::Compute, true, results[i], gated);
            });
        }
        std::unique_lock lock(gate);
        wake.wait_for(lock, 5s, [&] { return active >= 8; });
        release = true;
        lock.unlock();
        wake.notify_all();
    }
    if (calls != 9 || peak != 8) return false;
    for (size_t i = 0; i < results.size(); ++i)
        if (status[i] != S_OK || !results[i] || results[i] != results[i % 9] ||
            results[i]->size() != 1 || results[i]->front() != '0' + i % 9) return false;

    HostCode code = results.front();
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
    if (retry(success) != S_OK || !code || code->front() != 1) return false;
    const auto original = code;
    if (cache.Compile("retry", Stage::Pixel, false, code, success) != S_OK || !code || code->front() != 2 ||
        cache.Compile("retry", Stage::Compute, true, code, success) != S_OK || !code || code->front() != 3)
        return false;
    for (unsigned i = 0; i < 128; ++i)
        if (cache.Compile("evict" + std::to_string(i), Stage::Compute, false, code, success) != S_OK) return false;
    // A caller can retain an old object after its key has been evicted.
    return retry(success) == S_OK && code && code != original && original->front() == 1;
}

} // namespace pc_compat::test_fixtures
