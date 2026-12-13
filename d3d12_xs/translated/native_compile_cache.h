#pragma once

#include "native_program.h"

#include <compare>
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <new>
#include <string_view>
#include <utility>

namespace pc_compat::native_shader {

// Only validated DXIL is shared. Every caller still checks its own root,
// bindings and pipeline state. Compilation runs on the requesting thread.
class NativeCompileCache {
    struct Key {
        // Hash long programs before taking the lock. A collision still
        // compares the target and the complete HLSL, including embedded NULs.
        size_t hash;
        Stage stage;
        bool heapIndexed;
        std::string source;
        auto operator<=>(const Key&) const = default;
    };
    struct Result {
        HostCode code;
        HRESULT status = E_FAIL;
        uint64_t lastUse = 0;
        bool complete = false;
    };

    static constexpr size_t kCapacity = 128;
    static constexpr unsigned kMaxCompilers = 8;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::map<Key, std::shared_ptr<Result>> entries_;
    uint64_t clock_ = 0;
    unsigned active_ = 0;

    // Queued and compiling keys are pinned. Never detach a live job to
    // admit a miss, since that would allow a second owner for the same key.
    bool MakeRoom()
    {
        if (entries_.size() < kCapacity) return true;
        auto oldest = entries_.end();
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            if (it->second->complete &&
                (oldest == entries_.end() || it->second->lastUse < oldest->second->lastUse))
                oldest = it;
        }
        if (oldest == entries_.end()) return false;
        entries_.erase(oldest);
        return true;
    }

    template<class Compiler>
    static HRESULT Build(const Key& key, Compiler& compiler, HostCode& code) noexcept
    try {
        const auto target = key.stage == Stage::Vertex ? L"vs_6_0" : key.stage == Stage::Pixel ? L"ps_6_0" :
                            key.heapIndexed ? L"cs_6_6" : L"cs_6_0";
        auto candidate = std::make_shared<std::vector<uint8_t>>();
        const HRESULT hr = compiler(std::string_view(key.source), target, *candidate);
        if (FAILED(hr)) return hr;
        if (hr != S_OK || candidate->empty()) return E_FAIL;
        code = std::move(candidate);
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_FAIL;
    }

public:
    template<class Compiler>
    HRESULT Compile(std::string source, Stage stage, bool heapIndexed, HostCode& out, Compiler&& compiler)
    {
        out.reset();
        Key key{std::hash<std::string>{}(source), stage, heapIndexed, std::move(source)};
        std::unique_lock lock(mutex_);
        for (;;) {
            if (const auto it = entries_.find(key); it != entries_.end()) {
                // Retain this generation even if failure or eviction removes
                // the key before this thread reacquires the cache lock.
                const auto job = it->second;
                changed_.wait(lock, [&] { return job->complete; });
                job->lastUse = ++clock_;
                out = job->code;
                return job->status;
            }
            if (MakeRoom()) break;
            changed_.wait(lock);
        }

        // Publish the key before waiting for a compiler slot. Duplicates
        // can join a queued request without reserving another slot.
        const auto job = std::make_shared<Result>();
        const auto owner = entries_.emplace(std::move(key), job).first;
        const auto& request = owner->first;
        changed_.wait(lock, [&] { return active_ < kMaxCompilers; });
        ++active_;
        lock.unlock();

        // Map nodes stay stable until their own job completes. No cache
        // mutex spans SDK initialization, DXC execution or validation.
        const HRESULT hr = Build(request, compiler, out);

        lock.lock();
        --active_;
        job->status = hr;
        job->code = out;
        job->lastUse = ++clock_;
        job->complete = true;
        if (FAILED(hr)) entries_.erase(owner);
        lock.unlock();
        changed_.notify_all();
        return hr;
    }
};

} // namespace pc_compat::native_shader
