#pragma once

#include "native_program.h"
#include "translated_pso_internal.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <compare>
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <new>
#include <string_view>
#include <utility>
#include <vector>

namespace pc_compat::native_shader {

// Share the stage byte budget within each shard. Large PS and MS containers
// can exceed 256 KiB together with their DXIL. Keeping them resident avoids
// repeating lowering and DXC when later streams reuse the same material.
// Immutable hits stay alive past eviction and outside the lock.
class GraphicsStageBucket {
public:
    static constexpr size_t bucketCount = 256;
    static constexpr size_t budget = (256u << 20) / bucketCount;
    static constexpr size_t slots = 64;

    struct Entry {
        Stage stage;
        UINT consumerFlatRows;
        std::string bytes;
        // The frontend publishes the signature before a worker needs
        // DXIL. Only this stage's compiler holds compileMutex during DXC.
        mutable std::mutex compileMutex;
        mutable HostCode code;
        mutable std::string source;
        size_t sourceBytes = 0;
        bool needs66 = false;
        GraphicsStageBucket* bucket = nullptr;
        mutable size_t weight = 0; // protected by the bucket mutex
        HRESULT Resolve(HostCode& out) const noexcept;
        UINT rows;
        GraphicsSignature signature;
    };
    using Hit = std::shared_ptr<const Entry>;

    // Join before unpacking. Two roots can request the same stage while
    // a different stage in this bucket is still in DXC. No build or wait
    // holds the bucket lock. A transient failure leaves no resident entry.
    template<class Build>
    Hit GetOrBuild(Stage stage, std::string_view bytes, UINT consumerFlatRows, Build&& build)
    {
        std::unique_lock lock(mutex_);
        if (auto hit = FindLocked(stage, bytes, consumerFlatRows)) return hit;
        for (const auto& current : pending_) {
            if (current->stage != stage || current->flat != consumerFlatRows || current->bytes != bytes)
                continue;
            if (current->owner == GetCurrentThreadId()) return {};
            auto joined = current;
            lock.unlock();
            joined->done.wait(false, std::memory_order_acquire);
            return joined->result;
        }
        auto job = std::make_shared<Pending>(stage, consumerFlatRows, bytes);
        pending_.push_back(job);
        lock.unlock();

        std::array<Hit, slots> retired;
        size_t weight = 0;
        Hit insert;
        auto entry = std::make_shared<Entry>();
        entry->stage = stage;
        entry->consumerFlatRows = consumerFlatRows;
        entry->rows = UINT_MAX;
        bool built = false, threw = false;
        try {
            built = build(*entry);
        } catch (...) {
            threw = true;
        }
        if (built) {
            entry->sourceBytes = entry->source.size();
            const size_t host = entry->code ? entry->code->size() : entry->sourceBytes;
            if (!bytes.empty() && bytes.size() <= budget && host <= budget - bytes.size()) {
                entry->bytes = bytes;
                weight = bytes.size() + host;
                entry->bucket = this;
                entry->weight = weight;
            }
            job->result = entry;
            insert = std::move(entry);
        }
        lock.lock();
        if (weight) InsertLocked(insert, weight, retired);
        std::erase(pending_, job);
        lock.unlock();
        job->done.store(true, std::memory_order_release);
        job->done.notify_all();
        return job->result;
    }

private:
    void ReplaceSourceCost(const Entry& entry, size_t size) noexcept
    {
        std::lock_guard lock(mutex_);
        for (size_t i=0; i<used_; ++i) {
            if (entries_[i].get()!=&entry) continue;
            retained_ -= entry.weight;
            if (size <= budget - retained_ - entry.bytes.size()) {
                entry.weight = entry.bytes.size() + size;
                retained_ += entry.weight;
            } else {
                // The resolving caller holds a strong reference. Evicting
                // this key cannot destroy it or invalidate an in-flight PSO.
                std::move(entries_.begin()+i+1,entries_.begin()+used_,entries_.begin()+i);
                entries_[--used_].reset();
            }
            return;
        }
    }

    struct Pending {
        Stage stage;
        UINT flat;
        // The owner keeps the guest bytes alive until it removes the job
        // under mutex_. Waiters read only result after the notification.
        std::string_view bytes;
        DWORD owner = GetCurrentThreadId();
        std::atomic<bool> done{false};
        Hit result;
        Pending(Stage s, UINT mask, std::string_view key) : stage(s), flat(mask), bytes(key) {}
    };
    std::vector<std::shared_ptr<Pending>> pending_;

    void InsertLocked(Hit candidate, size_t weight, std::array<Hit, slots>& retired) noexcept
    {
        while (used_ == slots || retained_ + weight > budget) {
            auto& old = entries_[--used_];
            retained_ -= old->weight;
            retired[used_] = std::move(old); // release after unlocking
        }
        std::move_backward(entries_.begin(), entries_.begin() + used_, entries_.begin() + used_ + 1);
        entries_[0] = std::move(candidate);
        ++used_;
        retained_ += weight;
    }

    std::mutex mutex_;
    std::array<Hit, slots> entries_{};
    size_t used_ = 0, retained_ = 0;

    Hit FindLocked(Stage stage, std::string_view bytes, UINT consumerFlatRows)
    {
        for (size_t i = 0; i < used_; ++i) {
            if (entries_[i]->stage != stage || entries_[i]->consumerFlatRows != consumerFlatRows ||
                entries_[i]->bytes != bytes) continue;
            if (i) std::rotate(entries_.begin(), entries_.begin() + i, entries_.begin() + i + 1);
            return entries_[0];
        }
        return {};
    }
};

GraphicsStageBucket::Hit PrepareGraphics(const D3D12_SHADER_BYTECODE& bc, Stage stage,
                                         UINT consumerFlatRows) noexcept;

// Admission runs under the cache mutex. Transfer a free slot to a specific
// waiting owner before unlocking, so a stream of new misses cannot barge in.
class NativeCompileAdmission {
public:
    using Priority = translated_shader_cache::PsoCompilePriority;
    struct Request {
        const std::atomic<Priority>* priority;
        const std::atomic<bool>& joined;
        Request* next = nullptr;
        std::atomic<bool> granted{false};
        // Promotion can race completion. Return the class actually
        // granted, independent of subsequent changes in priority.
        bool speculative = false;

        bool Foreground() const noexcept
        {
            return !priority || priority->load(std::memory_order_relaxed) != Priority::BackgroundPrewarm ||
                   joined.load(std::memory_order_relaxed);
        }
    };

    bool Acquire(Request& request) noexcept
    {
        *tail_ = &request;
        tail_ = &request.next;
        GrantAvailable();
        return request.granted.load(std::memory_order_relaxed);
    }

    void Release(const Request& request) noexcept
    {
        --active_;
        if (request.speculative) --background_;
        GrantAvailable();
    }

private:
    static constexpr unsigned limit = 8;
    unsigned active_ = 0, background_ = 0, bypasses_ = 0;
    Request* head_ = nullptr;
    Request** tail_ = &head_;

    void GrantAvailable() noexcept
    {
        while (head_ && active_ < limit) {
            // A stream can request its producer only after its pixel
            // signature is known. Leave room for the next stage during
            // synchronous bursts. Existing compiles are never cancelled.
            const bool reserve = active_ != background_ && background_ >= limit / 2;
            auto** selected = &head_;
            if (reserve || bypasses_ < 3) {
                while (*selected && !(*selected)->Foreground()) selected = &(*selected)->next;
                if (!*selected) {
                    if (reserve) return;
                    selected = &head_;
                }
            }
            auto* owner = *selected;
            bypasses_ = selected == &head_ ? 0 : (std::min)(3u, bypasses_ + 1);
            *selected = owner->next;
            if (!*selected) tail_ = selected;
            owner->speculative = !owner->Foreground();
            if (owner->speculative) ++background_;
            ++active_;
            // A waiter reacquires this mutex to publish, keeping the
            // stack request alive until notification completes.
            owner->granted.store(true, std::memory_order_release);
            owner->granted.notify_one();
        }
        // The last foreground release can admit multiple prewarms.
        if (!head_) bypasses_ = 0;
    }
};

// Only validated DXIL is shared. Every caller still checks its own root,
// bindings and pipeline state. Compilation runs on the requesting thread.
template<class SourceHash = std::hash<std::string>>
class NativeCompileCache {
    struct Key {
        // Only fixed-size fields participate in map comparisons.
        size_t hash;
        size_t length;
        // The target literal includes both stage and shader model. Different
        // feature requests can yield identical DXC inputs (e.g. ps_6_6).
        std::wstring_view target;
        auto operator<=>(const Key&) const = default;
    };
    struct Result {
        explicit Result(std::string&& text) : source(std::move(text)) {}
        const std::string source;
        HostCode code;
        HRESULT status = E_FAIL;
        uint64_t lastUse = 0;
        std::atomic<bool> complete{false};
        std::atomic<bool> joined{false};
    };

    static constexpr size_t kCapacity = 512;
    std::mutex mutex_;
    std::condition_variable spaceAvailable_;
    NativeCompileAdmission admission_;
    // The second field orders colliding sources by admission. A reader
    // can resume after the last inspected job even if it was evicted.
    std::map<std::pair<Key, uint64_t>, std::shared_ptr<Result>> entries_;
    uint64_t clock_ = 0;

    // Queued and compiling keys are pinned. Never detach a live job to
    // admit a miss, since that would allow a second owner for the same key.
    bool MakeRoom(typename decltype(entries_)::node_type& retired)
    {
        if (entries_.size() < kCapacity) return true;
        auto oldest = entries_.end();
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            if (it->second->complete.load(std::memory_order_relaxed) &&
                (oldest == entries_.end() || it->second->lastUse < oldest->second->lastUse))
                oldest = it;
        }
        if (oldest == entries_.end()) return false;
        // Destruction of the source and host code happens outside the lock.
        retired = entries_.extract(oldest);
        return true;
    }

    static std::wstring_view Target(Stage stage, bool heapIndexed, PixelProfile pixelProfile) noexcept
    {
        if (pixelProfile > PixelProfile::HelperWaves ||
            (stage != Stage::Pixel && pixelProfile != PixelProfile::Default)) return {};
        switch (stage) {
        case Stage::Vertex: return heapIndexed ? L"vs_6_6" : L"vs_6_0";
        case Stage::Pixel:
            if (pixelProfile == PixelProfile::HelperWaves) return L"ps_6_7";
            if (heapIndexed || pixelProfile == PixelProfile::Helpers) return L"ps_6_6";
            return pixelProfile == PixelProfile::Barycentrics ? L"ps_6_1" : L"ps_6_0";
        case Stage::Compute: return heapIndexed ? L"cs_6_6" : L"cs_6_0";
        case Stage::Mesh: return heapIndexed ? L"ms_6_6" : L"ms_6_5";
        case Stage::Amplification: return heapIndexed ? L"as_6_6" : L"as_6_5";
        default: return {};
        }
    }

    template<class Compiler>
    static HRESULT Build(const Key& key, std::string_view source, Compiler& compiler, HostCode& code) noexcept
    try {
        auto candidate = std::make_shared<std::vector<uint8_t>>();
        const HRESULT hr = compiler(source, key.target.data(), *candidate);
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
    [[nodiscard]] static std::wstring_view TargetOf(Stage stage, bool heapIndexed,
                                                    PixelProfile pixelProfile) noexcept
    {
        return Target(stage, heapIndexed, pixelProfile);
    }

    template<class Compiler>
    HRESULT Compile(std::string source, Stage stage, bool heapIndexed, HostCode& out, Compiler&& compiler,
                    PixelProfile pixelProfile=PixelProfile::Default)
    {
        out.reset();
        const auto target = Target(stage, heapIndexed, pixelProfile);
        if (target.empty()) return DXGI_ERROR_UNSUPPORTED;
        const Key key{SourceHash{}(source), source.size(), target};
        uint64_t generation = 0;
        typename decltype(entries_)::node_type retired;
        std::unique_lock lock(mutex_);
        for (;;) {
            const auto it = entries_.upper_bound({key, generation});
            if (it != entries_.end() && it->first.first == key) {
                // Pin the immutable HLSL across eviction or failure. Comparing
                // up to 2 MiB and waiting must not serialize unrelated hits.
                generation = it->first.second;
                auto job = it->second;
                job->lastUse = ++clock_;
                lock.unlock();
                if (job->source != source) {
                    // A hash collision is never a hit. Later admissions also
                    // sort after this generation, so none escape the recheck.
                    job.reset();
                    lock.lock();
                    continue;
                }
                // Only this key's owner can publish the immutable result.
                // Duplicates need not reacquire the map lock to consume it.
                if (!job->complete.load(std::memory_order_acquire))
                    job->joined.store(true, std::memory_order_relaxed);
                job->complete.wait(false, std::memory_order_acquire);
                out = job->code;
                return job->status;
            }
            if (MakeRoom(retired)) break;
            spaceAvailable_.wait(lock);
        }

        // Publish the key before waiting for a compiler slot. Duplicates
        // can join a queued request without reserving another slot.
        const auto job = std::make_shared<Result>(std::move(source));
        const auto* context = translated_shader_cache::pso_internal::g_activeCompileOutcome;
        NativeCompileAdmission::Request request{context ? context->priority : nullptr, job->joined};
        const auto owner = entries_.emplace(std::pair{key, ++clock_}, job).first;
        const bool admitted = admission_.Acquire(request);
        lock.unlock();
        // A queued key must not pin the evicted HLSL/DXIL while waiting.
        retired = {};
        if (!admitted) request.granted.wait(false, std::memory_order_acquire);

        // No cache mutex spans SDK initialization, DXC execution or validation.
        const HRESULT hr = Build(key, job->source, compiler, out);

        lock.lock();
        admission_.Release(request);
        job->status = hr;
        job->code = out;
        job->lastUse = ++clock_;
        job->complete.store(true, std::memory_order_release);
        const bool full = entries_.size() == kCapacity;
        if (FAILED(hr)) retired = entries_.extract(owner);
        lock.unlock();
        job->complete.notify_all();
        // Only a cache entirely pinned by queued/running keys can have
        // admission waiters. They must recheck for both hits and space.
        if (full) spaceAvailable_.notify_all();
        return hr;
    }
};

// Deterministic DXC failures remembered per source digest for the rest of
// this process. NativeCompileCache deletes failed entries, so every later
// pipeline variant sharing the stage would otherwise rerun DXC (seconds
// each). Callers consult this only for background prewarm; demand compiles
// always execute and retry, and a later success erases the record. The
// epoch binds records to the loaded module build: any translator or DXC
// flag change yields a new module hash and misses every old record. A zero
// epoch (module hash unavailable) disables the cache entirely. Records
// hold no source text, code or COM object.
class NativeFailureCache {
public:
    struct Key {
        uint64_t epoch = 0;
        std::array<uint8_t, 32> digest{};
        size_t length = 0;
        std::wstring_view target;
        auto operator<=>(const Key&) const = default;
    };

    bool Lookup(const Key& key, HRESULT& hr) noexcept
    {
        std::lock_guard lock(mutex_);
        const auto it = entries_.find(key);
        if (it == entries_.end()) return false;
        it->second.lastUse = ++clock_;
        hr = it->second.hr;
        ++hits_;
        return true;
    }

    void Record(const Key& key, HRESULT hr) noexcept
    {
        try {
            std::lock_guard lock(mutex_);
            if (!entries_.contains(key) && entries_.size() >= kCapacity) {
                auto oldest = entries_.begin();
                for (auto it = entries_.begin(); it != entries_.end(); ++it)
                    if (it->second.lastUse < oldest->second.lastUse) oldest = it;
                entries_.erase(oldest);
            }
            entries_[key] = Value{hr, ++clock_};
            ++stored_;
        } catch (...) {
            ++dropped_;
        }
    }

    void Erase(const Key& key) noexcept
    {
        std::lock_guard lock(mutex_);
        entries_.erase(key);
    }

    [[nodiscard]] uint64_t Hits() const noexcept { return hits_.load(std::memory_order_relaxed); }
    [[nodiscard]] uint64_t Stored() const noexcept { return stored_.load(std::memory_order_relaxed); }
    [[nodiscard]] uint64_t Dropped() const noexcept { return dropped_.load(std::memory_order_relaxed); }

private:
    struct Value {
        HRESULT hr = E_FAIL;
        uint64_t lastUse = 0;
    };
    static constexpr size_t kCapacity = 512;
    std::mutex mutex_;
    std::map<Key, Value> entries_;
    uint64_t clock_ = 0;
    std::atomic<uint64_t> hits_ = 0;
    std::atomic<uint64_t> stored_ = 0;
    std::atomic<uint64_t> dropped_ = 0;
};

} // namespace pc_compat::native_shader
