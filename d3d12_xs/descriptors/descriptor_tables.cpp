#include "../scarlett_descriptor_bridge.h"

namespace pc_compat {

namespace {

struct DynamicFreeRuns {
    UINT largest = 0u;
    UINT bestStart = 0u;
    UINT bestLength = UINT_MAX;
};

// The caller holds the pool mutex. Walk runs a word at a time, including
// runs that cross word boundaries and the last partially used word.
DynamicFreeRuns InspectDynamicFreeRuns(std::span<const uint64_t> bits,
                                       UINT capacity, UINT requested) noexcept
{
    DynamicFreeRuns result{};
    for (UINT pos = 0u, freeLength = 0u; pos <= capacity;) {
        if (pos < capacity) {
            const UINT bit = pos & 63u;
            const UINT span = (std::min)(64u - bit, capacity - pos);
            const uint64_t word = bits[pos >> 6u] >> bit;
            if ((word & 1ull) == 0ull) {
                const UINT run = (std::min)(span, static_cast<UINT>(std::countr_zero(word)));
                pos += run;
                freeLength += run;
                continue;
            }
        }
        result.largest = (std::max)(result.largest, freeLength);
        if (freeLength >= requested && freeLength < result.bestLength) {
            result.bestStart = pos - freeLength;
            result.bestLength = freeLength;
            if (freeLength == requested) {
                break;
            }
        }
        if (pos == capacity) {
            break;
        }
        const UINT bit = pos & 63u;
        const UINT span = (std::min)(64u - bit, capacity - pos);
        pos += (std::min)(span, static_cast<UINT>(std::countr_one(bits[pos >> 6u] >> bit)));
        freeLength = 0u;
    }
    return result;
}

} // namespace

void ScarlettDescriptorBridge::DynamicTablePool::Init(UINT baseSlot, UINT size)
{
    base = baseSlot;
    capacity = size;
    cursor = 0u;
    const size_t words = (static_cast<size_t>(size) + 63u) >> 6u;
    takenBits.assign(words, 0ull);
    const UINT rem = size & 63u;
    if (rem != 0u && !takenBits.empty()) {
        takenBits.back() = ~((uint64_t{1} << rem) - 1ull);
    }
    freeCount.store(size, std::memory_order_relaxed);
    tooLong.store(UINT_MAX, std::memory_order_relaxed);
}

void ScarlettDescriptorBridge::DynamicTablePool::SetRange(UINT start, UINT count, bool set) noexcept
{
    UINT pos = start;
    UINT rem = count;
    while (rem > 0u) {
        const UINT wordIdx = pos >> 6u;
        const UINT bitIdx = pos & 63u;
        const UINT take = (std::min)(rem, 64u - bitIdx);
        const uint64_t mask = (take == 64u)
            ? ~uint64_t{0}
            : (((uint64_t{1} << take) - 1ull) << bitIdx);
        if (set) {
            takenBits[wordIdx] |= mask;
        } else {
            takenBits[wordIdx] &= ~mask;
        }
        pos += take;
        rem -= take;
    }
}

bool ScarlettDescriptorBridge::DynamicTablePool::AllocateDynamicSlice(
    UINT count, UINT& outBase, bool packExact) noexcept
{
    if (!count || count > capacity) {
        return false;
    }
    if (count < tooLong.load(std::memory_order_acquire) &&
        count <= freeCount.load(std::memory_order_relaxed)) {
        std::lock_guard lock(mutex);
        if (TryAllocateLocked(count, outBase, packExact)) {
            return true;
        }
    }
    // Retire completed fence batches outside the pool mutex; lease destruction
    // returns slots through ReleaseDynamicSlice and may take this same mutex.
    const PressureDrainFn drain = s_pressureDrainFn.load(std::memory_order_acquire);
    if (!drain) {
        return false;
    }
    s_pressureDrainCount.fetch_add(1u, std::memory_order_relaxed);
    drain(s_pressureDrainCtx.load(std::memory_order_acquire), count);
    std::lock_guard lock(mutex);
    if (tooLong.load(std::memory_order_relaxed) == count) {
        tooLong.store(UINT_MAX, std::memory_order_release);
    }
    return TryAllocateLocked(count, outBase, packExact);
}

bool ScarlettDescriptorBridge::DynamicTablePool::TryAllocateLocked(UINT count, UINT& outBase, bool packExact) noexcept
{
    const UINT size = capacity;
    if (!count || count > size || count >= tooLong.load(std::memory_order_relaxed) ||
        count > freeCount.load(std::memory_order_relaxed)) {
        return false;
    }
    const auto reserve = [&](UINT start, bool advanceCursor = true) noexcept {
        SetRange(start, count, true);
        freeCount.fetch_sub(count, std::memory_order_relaxed);
        if (advanceCursor) {
            cursor = (start + count) % size;
        }
        outBase = base + start;
    };
    // Use the tightest free run for small tables when the pool is under
    // pressure. This keeps longer runs available for contiguous tables.
    const UINT available = freeCount.load(std::memory_order_relaxed);
    if ((count <= 32u || (packExact && count <= 512u)) && available <= size / 8u) {
        const auto runs = InspectDynamicFreeRuns(takenBits, size, count);
        if (runs.bestLength != UINT_MAX) {
            // Preserve the next-fit frontier for mid-sized exact snapshots.
            reserve(runs.bestStart, count <= 32u);
            return true;
        }
        tooLong.store(count, std::memory_order_release);
        return false;
    }
    const auto scan = [&](UINT first, UINT last) noexcept -> bool {
        if (last <= first || (last - first) < count) {
            return false;
        }
        UINT run = 0;
        UINT i = first;
        while (i < last) {
            const UINT wordIdx = i >> 6u;
            const UINT bitIdx = i & 63u;
            const UINT wordAvail = (std::min)(64u - bitIdx, last - i);
            uint64_t word = takenBits[wordIdx] >> bitIdx;
            if (wordAvail < 64u) {
                word |= (~uint64_t{0} << wordAvail);
            }
            if (word == 0ull) {
                if (run + wordAvail >= count) {
                    reserve(i - run);
                    return true;
                }
                run += wordAvail;
                i += wordAvail;
                continue;
            }
            if (word == ~uint64_t{0}) {
                run = 0u;
                i += wordAvail;
                continue;
            }
            UINT localPos = 0u;
            while (localPos < wordAvail) {
                const uint64_t shifted = word >> localPos;
                const UINT freeBits = (shifted == 0ull)
                    ? (wordAvail - localPos)
                    : (std::min)(static_cast<UINT>(std::countr_zero(shifted)), wordAvail - localPos);
                if (freeBits > 0u) {
                    if (run + freeBits >= count) {
                        reserve((i + localPos) - run);
                        return true;
                    }
                    run += freeBits;
                    localPos += freeBits;
                } else {
                    const uint64_t inv = ~shifted;
                    const UINT takenRun = (inv == 0ull)
                        ? (wordAvail - localPos)
                        : (std::min)(static_cast<UINT>(std::countr_zero(inv)), wordAvail - localPos);
                    run = 0u;
                    localPos += takenRun;
                }
            }
            i += wordAvail;
        }
        return false;
    };
    const UINT wrapEnd = (cursor <= size - (count - 1u)) ? (cursor + count - 1u) : size;
    if (scan(cursor, size) || (cursor != 0u && scan(0u, wrapEnd))) {
        return true;
    }
    const UINT prevTooLong = tooLong.load(std::memory_order_relaxed);
    if (count < prevTooLong) {
        tooLong.store(count, std::memory_order_release);
    }
    return false;
}

void ScarlettDescriptorBridge::DynamicTablePool::ReleaseDynamicSlice(UINT first, UINT count) noexcept
{
    if (!count || first < base) {
        return;
    }
    const UINT offset = first - base;
    std::lock_guard lock(mutex);
    if (offset > capacity || count > capacity - offset) {
        return;
    }
    SetRange(offset, count, false);
    freeCount.fetch_add(count, std::memory_order_release);
    tooLong.store(UINT_MAX, std::memory_order_release);
}

Microsoft::WRL::ComPtr<ScarlettDescriptorBridge::DynamicTableLease>
ScarlettDescriptorBridge::LeaseDynamicViews(const Heap& heap, UINT count, bool packExact) const noexcept
{
    ComPtr<DynamicTableLease> lease;
    if (!heap.dynamicPool_) {
        return lease;
    }
    lease.Attach(new (std::nothrow) DynamicTableLease());
    UINT base = 0u;
    if (!lease) {
        return {};
    }
    if (!heap.dynamicPool_->AllocateDynamicSlice(count, base, packExact)) {
        return {};
    }
    lease->heapId_ = heap.heapId_;
    lease->pool_ = heap.dynamicPool_;
    lease->device_ = device_;
    lease->visible_ = heap.visible_;
    lease->nullHeap_ = heap.nullHeap_;
    lease->nullHeapCount_ = heap.nullHeapCount_;
    lease->nullRawHeap_ = heap.nullRawHeap_;
    lease->nullRawHeapCount_ = heap.nullRawHeapCount_;
    lease->rawViewsBase_ = heap.rawViewsBase_;
    lease->visibleCount_ = heap.VisibleCount();
    lease->descriptorIncrement_ = heap.cpuRanges_[2].increment;
    lease->base_ = base;
    lease->count_ = count;
    return lease;
}

ScarlettDescriptorBridge::DynamicTableLease::~DynamicTableLease()
{
    if (!count_ || !pool_) {
        return;
    }
    if (device_ && visible_ && descriptorIncrement_ > 0u) {
        const SIZE_T visStart = visible_->GetCPUDescriptorHandleForHeapStart().ptr;
        const auto clearBank = [&](ID3D12DescriptorHeap* nullHeap, UINT nullCount,
                                   UINT64 bankBase) noexcept {
            if (!nullHeap || !nullCount || bankBase + count_ > visibleCount_) {
                return;
            }
            const auto src = nullHeap->GetCPUDescriptorHandleForHeapStart();
            for (UINT offset = 0u; offset < count_;) {
                const UINT chunk = (std::min)(count_ - offset, nullCount);
                const D3D12_CPU_DESCRIPTOR_HANDLE dst{
                    visStart + static_cast<SIZE_T>(bankBase + offset) * descriptorIncrement_};
                device_->CopyDescriptorsSimple(chunk, dst, src, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                offset += chunk;
            }
        };
        clearBank(nullHeap_.Get(), nullHeapCount_, base_);
        if (rawViewsBase_ != 0u) {
            clearBank(nullRawHeap_.Get(), nullRawHeapCount_, UINT64{rawViewsBase_} + base_);
        }
    }
    // Release only after both visible banks have been reset.
    pool_->ReleaseDynamicSlice(base_, count_);
}

ULONG STDMETHODCALLTYPE ScarlettDescriptorBridge::DynamicTableLease::Release()
{
    const ULONG remaining = --references_;
    if (remaining == 0u) {
        if (pool_ && reuseBucket_ < pool_->reusableSrvLeases.size()) {
            std::lock_guard lock(pool_->mutex);
            auto& entry = pool_->reusableSrvLeases[reuseBucket_];
            if (entry == this) {
                entry = nullptr;
            }
        }
        delete this;
    }
    return remaining;
}

bool ScarlettDescriptorBridge::DynamicTableLease::TryAddLiveReference() noexcept
{
    ULONG count = references_.load(std::memory_order_relaxed);
    while (count != 0u) {
        if (references_.compare_exchange_weak(count, count + 1u, std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

HRESULT ScarlettDescriptorBridge::ResolveGpuTableForTranslated(UINT64 titleHandle, UINT tableCount,
    D3D12_GPU_DESCRIPTOR_HANDLE& outGpu,
    ID3D12DescriptorHeap** outVisibleHeap,
    UINT* outHeapIndex,
    D3D12_DESCRIPTOR_HEAP_TYPE* outHeapType,
    ComPtr<DynamicTableLease>* outLease,
    bool requireFullSpan,
    bool requireCbvSnapshot,
    std::span<const uint32_t> halfViewRelSlots) const noexcept
{
    outGpu = {};
    if (outVisibleHeap) {
        *outVisibleHeap = nullptr;
    }
    if (outHeapIndex) {
        *outHeapIndex = 0u;
    }
    if (outHeapType) {
        *outHeapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    }
    if (outLease) {
        outLease->Reset();
    }
    Heap* matchedHeap = nullptr;
    UINT index = 0u;
    UINT clampedCount = 0u;
    UINT directLimit = 0u;
    const auto recordResolveFailure = [&](const char* reason, HRESULT hr,
                                          UINT leaseRequest = 0u) noexcept -> HRESULT {
        if (hr == E_OUTOFMEMORY) {
            cpuMirrorStats_.resolveOom.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            cpuMirrorStats_.resolveInv.fetch_add(1ull, std::memory_order_relaxed);
        }
        static std::atomic<UINT> s_failLogCount{0u};
        const UINT seq = s_failLogCount.fetch_add(1u, std::memory_order_relaxed);
        const bool logDetail = (seq < 24u);
        const bool logMilestone =
            !logDetail && (seq == 127u || seq == 1023u || seq == 8191u || seq == 32767u);
        if (logDetail || logMilestone) {
            const UINT logCount = matchedHeap ? matchedHeap->LogicalCount() : 0u;
            const bool hasDynPool = (matchedHeap != nullptr && matchedHeap->dynamicPool_ != nullptr);
            UINT dynFree = hasDynPool
                ? matchedHeap->dynamicPool_->freeCount.load(std::memory_order_relaxed) : 0u;
            const UINT dynCap = hasDynPool ? matchedHeap->dynamicPool_->capacity : 0u;
            UINT dynTooLong = hasDynPool
                ? matchedHeap->dynamicPool_->tooLong.load(std::memory_order_relaxed) : 0u;
            UINT dynLargestFree = 0u;
            if (hasDynPool && hr == E_OUTOFMEMORY) {
                auto& pool = *matchedHeap->dynamicPool_;
                std::lock_guard poolLock(pool.mutex);
                dynFree = pool.freeCount.load(std::memory_order_relaxed);
                dynTooLong = pool.tooLong.load(std::memory_order_relaxed);
                dynLargestFree = InspectDynamicFreeRuns(pool.takenBits, dynCap, UINT_MAX).largest;
            }
            // This is a consistent snapshot of the pool when sampled. Concurrent
            // retirements may have opened a usable run since the failed allocation.
            const char* poolState = leaseRequest == 0u ? "n/a"
                : !outLease ? "no_lease_output"
                : !hasDynPool ? "no_pool"
                : leaseRequest > dynCap ? "request_exceeds_pool"
                : leaseRequest > dynFree ? "insufficient_slots"
                : leaseRequest > dynLargestFree ? "fragmented" : "fit_at_log";
            const UINT mirrorOn = (matchedHeap && matchedHeap->mirrorXboxCpu_) ? 1u : 0u;
            const UINT heapTypeVal = matchedHeap ? static_cast<UINT>(matchedHeap->type_) : 99u;
            char buf[512]{};
            std::snprintf(
                buf, sizeof(buf),
                "[pc_compat][desc_bridge][resolve_fail #%u] reason=%s hr=0x%08lX handle=0x%llX "
                "idx=%u req=%u clamp=%u log=%u direct=%u dyn=%u(%u/%u,tl=%u,maxRun=%u) "
                "rawBase=%u poolBase=%u srvReuse=%llu half=%zu mirror=%u type=%u full=%u cbv=%u outLease=%u "
                "oom=%llu inv=%llu leaseReq=%u poolState=%s\n",
                seq + 1u,
                reason ? reason : "unknown",
                static_cast<unsigned long>(hr),
                static_cast<unsigned long long>(titleHandle),
                index, tableCount, clampedCount, logCount, directLimit,
                hasDynPool ? 1u : 0u, dynFree, dynCap, dynTooLong, dynLargestFree,
                matchedHeap ? matchedHeap->RawViewsBase() : 0u,
                hasDynPool ? matchedHeap->dynamicPool_->base : 0u,
                static_cast<unsigned long long>(hasDynPool
                    ? matchedHeap->dynamicPool_->srvReuseHits.load(std::memory_order_relaxed) : 0ull),
                halfViewRelSlots.size(),
                mirrorOn, heapTypeVal,
                requireFullSpan ? 1u : 0u,
                requireCbvSnapshot ? 1u : 0u,
                outLease != nullptr ? 1u : 0u,
                static_cast<unsigned long long>(
                    cpuMirrorStats_.resolveOom.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(
                    cpuMirrorStats_.resolveInv.load(std::memory_order_relaxed)),
                leaseRequest, poolState);
            OutputDebugStringA(buf);
            wchar_t path[1024]{};
            constexpr wchar_t suffix[] = L".descriptors.txt";
            constexpr DWORD pathCap = static_cast<DWORD>(std::size(path) - std::size(suffix));
            const DWORD pathLen = GetEnvironmentVariableW(L"PC_COMPAT_TELEMETRY_FILE", path, pathCap);
            if (pathLen != 0u && pathLen < pathCap) {
                std::memcpy(path + pathLen, suffix, sizeof(suffix));
                HANDLE file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                          nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (file != INVALID_HANDLE_VALUE) {
                    DWORD written = 0u;
                    WriteFile(file, buf, static_cast<DWORD>(std::strlen(buf)), &written, nullptr);
                    CloseHandle(file);
                }
            }
        }
        return hr;
    };
    if (titleHandle == 0ull || tableCount == 0u) {
        return recordResolveFailure("null_arg", E_INVALIDARG);
    }
    BridgeSharedLockGuard lock(*this);
    const auto findVisibleHeapInList = [&](const std::vector<Heap*>& list) noexcept {
        for (Heap* heap : list) {
            if (!heap || !heap->visible_) {
                continue;
            }
            for (const auto& range : heap->gpuRanges_) {
                if (range.Index(titleHandle, 1u, index)) {
                    matchedHeap = heap;
                    break;
                }
            }
            if (matchedHeap) {
                break;
            }
        }
    };
    findVisibleHeapInList(
        heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)]);
    if (!matchedHeap) {
        findVisibleHeapInList(
            heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)]);
    }
    if (!matchedHeap || index >= matchedHeap->LogicalCount()) {
        return recordResolveFailure(matchedHeap ? "index_oob" : "no_matching_heap", E_INVALIDARG);
    }
    const UINT logicalRemaining = matchedHeap->LogicalCount() - index;
    // Explicit half-view requirements are not speculative table suffixes.
    // Never silently drop a requested override outside the logical heap.
    if (!halfViewRelSlots.empty() &&
        (matchedHeap->type_ != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
         std::any_of(halfViewRelSlots.begin(), halfViewRelSlots.end(),
                     [logicalRemaining](uint32_t rel) noexcept { return rel >= logicalRemaining; }))) {
        return recordResolveFailure("half_view_index_oob", E_INVALIDARG);
    }
    // Title root signatures often declare wide bounded tables while the ring buffer
    // allocates only the active suffix right up to LogicalCount() (and sampler heaps
    // allocate 128 logical slots inside a 2048-slot visible heap). Clamp to the
    // remaining logical slots instead of rejecting valid tail tables with E_INVALIDARG.
    clampedCount = (std::min)(tableCount, logicalRemaining);
    directLimit = matchedHeap->DirectVisibleCount();

    const auto returnDirectVisible = [&](UINT directSyncCount) noexcept -> HRESULT {
        if (requireFullSpan && directSyncCount != clampedCount) {
            return recordResolveFailure("direct_partial_oom", E_OUTOFMEMORY);
        }
        if (matchedHeap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && directSyncCount > 0u) {
            MaterializeRange(*matchedHeap, index, directSyncCount);
        }
        outGpu.ptr = matchedHeap->gpuRanges_[1].At(index);
        if (outVisibleHeap) {
            *outVisibleHeap = matchedHeap->visible_.Get();
        }
        if (outHeapIndex) {
            *outHeapIndex = index;
        }
        if (outHeapType) {
            *outHeapType = matchedHeap->type_;
        }
        cpuMirrorStats_.resolveDirectInPlace.fetch_add(1ull, std::memory_order_relaxed);
        return S_OK;
    };

    const auto leaseExactCbvTable = [&](UINT count) noexcept -> ComPtr<DynamicTableLease> {
        return LeaseDynamicViews(*matchedHeap, count, requireFullSpan && requireCbvSnapshot);
    };

    const auto leaseWithProgressiveCap =
        [&](UINT desiredCount, UINT& outLeasedCount) noexcept
            -> ComPtr<DynamicTableLease> {
        outLeasedCount = 0u;
        if (desiredCount == 0u || !matchedHeap->dynamicPool_) {
            return {};
        }
        const UINT poolCap = matchedHeap->dynamicPool_->capacity;
        const UINT freeSlots = matchedHeap->dynamicPool_->freeCount.load(std::memory_order_relaxed);
        UINT initialCount = desiredCount;
        if (!requireFullSpan) {
            UINT adaptiveMax = 1024u;
            if (freeSlots < poolCap / 2u) {
                adaptiveMax = 256u;
            }
            if (freeSlots < poolCap / 8u) {
                adaptiveMax = 64u;
            }
            initialCount = (std::min)(desiredCount, adaptiveMax);
        }
        if (initialCount <= poolCap) {
            if (auto lease = LeaseDynamicViews(*matchedHeap, initialCount)) {
                outLeasedCount = initialCount;
                return lease;
            }
        }
        if (!requireFullSpan) {
            constexpr std::array<UINT, 6u> kFallbackCaps{1024u, 512u, 256u, 128u, 64u, 32u};
            for (const UINT cap : kFallbackCaps) {
                if (cap >= initialCount || cap > poolCap) {
                    continue;
                }
                if (auto lease = LeaseDynamicViews(*matchedHeap, cap)) {
                    outLeasedCount = cap;
                    return lease;
                }
            }
        }
        return {};
    };

    struct PreRestagedCbvSlot {
        UINT relIdx = 0u;
        D3D12_CONSTANT_BUFFER_VIEW_DESC desc{};
        bool valid = false;
        uint64_t sig = 0ull;
        uint64_t baseSig = 0ull;
    };

    const auto findPreRestagedCbv = [](const PreRestagedCbvSlot* arr, UINT count,
                                       UINT relIdx) noexcept -> const PreRestagedCbvSlot* {
        if (!arr || count == 0u) {
            return nullptr;
        }
        for (UINT k = 0u; k < count; ++k) {
            if (arr[k].relIdx == relIdx) {
                return &arr[k];
            }
        }
        return nullptr;
    };

    const auto isDirectCbvUpdateSafe = [](uint64_t prevSig,
                                          bool slotNative,
                                          bool slotBound,
                                          uint64_t baseSig,
                                          uint64_t fullCbvSig) noexcept -> bool {
        if (prevSig == fullCbvSig && slotNative) {
            return true;
        }
        if (prevSig == 0ull) {
            return true;
        }
        if ((prevSig & kCbvBaseSigMask) != (baseSig & kCbvBaseSigMask)) {
            // Title wrote a distinct CBV token into this shader-visible slot (for example
            // after its ring buffer wrapped past GPU completion). Updating in-place preserves
            // title-fenced descriptor lifetime without leasing a dynamic slice.
            return true;
        }
        // Same CBV token was published or pre-synced into this slot, but no direct draw or
        // dispatch has bound it yet; safe to materialize the current payload in-place.
        return !slotBound;
    };

    const auto tryPrepareDirectCbvs = [&](const CpuMirrorToken* toks, UINT count, UINT baseRelIdx,
                                          PreRestagedCbvSlot* outBuf, UINT maxBuf,
                                          UINT& ioCount) noexcept -> bool {
        CbvRestageFn fn = nullptr;
        void* ctx = nullptr;
        if (cbvRestageFn_.load(std::memory_order_acquire) != nullptr) {
            std::shared_lock cbvLock(cbvRestageLock_);
            fn = cbvRestageFn_.load(std::memory_order_relaxed);
            ctx = cbvRestageCtx_;
        }
        std::atomic<uint64_t>* const directSigs = matchedHeap->EnsureLastSyncedTokenSigs();
        const UINT directSigCount = directSigs ? matchedHeap->lastSyncedTokenSigCount_ : 0u;
        for (UINT i = 0u; i < count; ++i) {
            const CpuMirrorToken& tok = toks[i];
            if (tok.magic != kCpuMirrorTokenMagic ||
                UnpackKind(tok.kindAndGen) != kCpuMirrorKindCbv ||
                tok.cbv.titleAddr == 0ull) {
                continue;
            }
            const uint32_t gen = UnpackGen(tok.kindAndGen);
            if (gen == 0u || gen != CbvTokenCheck(tok)) {
                return false;
            }
            if (!fn || tok.cbv.titleSize == 0u) {
                const D3D12_CONSTANT_BUFFER_VIEW_DESC fixedDesc{tok.cbv.gpuVa, tok.cbv.alignedSize};
                if (!IsValidCbvDesc(fixedDesc)) {
                    return false;
                }
                continue;
            }
            if (ioCount >= maxBuf) {
                return false;
            }
            const uint64_t baseSig = ComputeCpuMirrorTokenSig(tok);
            const UINT slot = index + baseRelIdx + i;
            const bool inDirectRange = (directSigs != nullptr && slot < directLimit && slot < directSigCount);
            const uint64_t prevSig = inDirectRange
                ? directSigs[slot].load(std::memory_order_acquire)
                : 0ull;
            const bool slotNative = inDirectRange &&
                (matchedHeap->initialized_[slot].load(std::memory_order_acquire) == Heap::kSlotStateNative);
            bool slotBound = inDirectRange ? matchedHeap->IsDirectCbvSlotBound(slot) : true;
            // Obtain the current upload address from the staging allocator.
            // Descriptor-side byte counts cannot prove that a ring slice is live.
            D3D12_CONSTANT_BUFFER_VIEW_DESC refreshed{};
            const bool ok =
                SUCCEEDED(fn(ctx, tok.cbv.titleAddr, tok.cbv.titleSize, refreshed)) &&
                IsValidCbvDesc(refreshed);
            if (!ok) {
                outBuf[ioCount++] = PreRestagedCbvSlot{baseRelIdx + i, refreshed, false, 0ull, baseSig};
                return false;
            }
            const uint64_t fullCbvSig = ComputeCbvStateSig(tok, refreshed);
            if (!inDirectRange) {
                outBuf[ioCount++] = PreRestagedCbvSlot{
                    baseRelIdx + i, refreshed, true, fullCbvSig, baseSig};
                return false;
            }
            bool directSafe = isDirectCbvUpdateSafe(prevSig, slotNative, slotBound, baseSig, fullCbvSig);
            if (!directSafe && slotBound && directCbvHasDrainingGen_.load(std::memory_order_acquire)) {
                RetireCompletedDirectCbvBoundsLocked(/*allowFlip=*/false);
                slotBound = matchedHeap->IsDirectCbvSlotBound(slot);
                directSafe = isDirectCbvUpdateSafe(prevSig, slotNative, slotBound, baseSig, fullCbvSig);
            }
            outBuf[ioCount++] = PreRestagedCbvSlot{
                baseRelIdx + i, refreshed, true, fullCbvSig, baseSig};
            if (directSafe) {
                continue;
            }
            return false;
        }
        return true;
    };

    enum class DirectCbvSyncStatus : uint8_t {
        Unchanged = 0u,
        Synced = 1u,
        Conflict = 2u,
    };

    const auto syncDirectPreRestagedCbv = [&](UINT slot,
                                              const PreRestagedCbvSlot& preCbv,
                                              uint64_t sig,
                                              uint64_t baseSig) noexcept -> DirectCbvSyncStatus {
        const D3D12_CONSTANT_BUFFER_VIEW_DESC& cbvDesc = preCbv.desc;
        if (slot >= directLimit || matchedHeap->type_ != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
            return DirectCbvSyncStatus::Conflict;
        }
        std::atomic<uint64_t>* const sigs = matchedHeap->EnsureLastSyncedTokenSigs();
        std::shared_ptr<const NativeView> displacedView;
        {
            std::lock_guard viewLock(matchedHeap->ViewStripe(slot).mutex);
            CpuMirrorToken currentToken{};
            if (!ReadCpuMirrorSlotToken(*matchedHeap, slot, currentToken) ||
                currentToken.magic != kCpuMirrorTokenMagic ||
                ComputeCpuMirrorTokenSig(currentToken) != baseSig) {
                return DirectCbvSyncStatus::Conflict;
            }
            const uint64_t curSig =
                (sigs && slot < matchedHeap->lastSyncedTokenSigCount_)
                    ? sigs[slot].load(std::memory_order_acquire)
                    : 0ull;
            const bool curNative =
                matchedHeap->initialized_[slot].load(std::memory_order_acquire) == Heap::kSlotStateNative;
            if (curSig == sig && curNative) {
                matchedHeap->MarkDirectCbvSlotBound(slot);
                return DirectCbvSyncStatus::Unchanged;
            }
            const bool curBound = matchedHeap->IsDirectCbvSlotBound(slot);
            if (!sigs || slot >= matchedHeap->lastSyncedTokenSigCount_ ||
                !isDirectCbvUpdateSafe(curSig, curNative, curBound, baseSig, sig)) {
                // Another concurrent recording bound a different CBV payload for this same
                // token in this slot; preserve it and let the caller fall back to a lease.
                return DirectCbvSyncStatus::Conflict;
            }
            const D3D12_CPU_DESCRIPTOR_HANDLE dstStaging = matchedHeap->CpuAt(slot);
            const D3D12_CPU_DESCRIPTOR_HANDLE dstVis{static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(slot))};
            if (dstStaging.ptr != 0u) {
                device_->CreateConstantBufferView(&cbvDesc, dstStaging);
                device_->CopyDescriptorsSimple(
                    1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            } else {
                device_->CreateConstantBufferView(&cbvDesc, dstVis);
            }
            if (matchedHeap->HasRawTwinStaging() || matchedHeap->HasRawTwinSlot(slot)) {
                WriteRawTwinCbvToHandles(
                    *matchedHeap, &cbvDesc,
                    matchedHeap->RawTwinStagingCpuAt(slot),
                    matchedHeap->RawTwinVisibleCpuAt(slot));
            }
            if (matchedHeap->HasMetaBit(slot) &&
                matchedHeap->uavShadowCount_.load(std::memory_order_acquire) != 0u) {
                std::unique_lock heapLock(matchedHeap->heapMutex_);
                matchedHeap->EraseUavShadowAndRefreshMetaLocked(slot);
            }
            displacedView = ResetNativeViewLocked(*matchedHeap, slot);
            matchedHeap->SetEncodedStride(slot, 0u);
            matchedHeap->initialized_[slot].store(Heap::kSlotStateNative, std::memory_order_release);
            matchedHeap->StoreLastSyncedTokenSig(slot, sig, /*markCbvBound=*/true);
            cpuMirrorStats_.cbvMirrored.fetch_add(1ull, std::memory_order_relaxed);
        }
        displacedView.reset();
        return DirectCbvSyncStatus::Synced;
    };

    const auto publishLease = [&](ComPtr<DynamicTableLease>& lease) noexcept -> HRESULT {
        const UINT dynBase = lease->BaseIndex();
        outGpu.ptr = matchedHeap->gpuRanges_[1].At(dynBase);
        if (outVisibleHeap) {
            *outVisibleHeap = matchedHeap->visible_.Get();
        }
        if (outHeapIndex) {
            *outHeapIndex = dynBase;
        }
        if (outHeapType) {
            *outHeapType = matchedHeap->type_;
        }
        *outLease = std::move(lease);
        cpuMirrorStats_.resolveDynLease.fetch_add(1ull, std::memory_order_relaxed);
        return S_OK;
    };

    const auto populateMirroredLease = [&](ComPtr<DynamicTableLease>& lease,
                                           UINT leaseCount,
                                           const CpuMirrorToken* preReadTokens,
                                           UINT preReadCount,
                                           const PreRestagedCbvSlot* preRestagedCbvs = nullptr,
                                           UINT preRestagedCbvCount = 0u,
                                           bool* completeSrvSnapshot = nullptr,
                                           uint64_t snapshotEpoch = 0u) noexcept -> HRESULT {
        const UINT dynBase = lease->BaseIndex();
        std::array<CpuMirrorToken, 256u> chunkTokens{};
        std::array<uint32_t, 256u> chunkStrides{};
        uint32_t* mapped = matchedHeap->liveStrideMapped_.load(std::memory_order_acquire);
        ID3D12Resource* strideRes = nullptr;
        std::atomic<uint64_t>* const directSigs =
            matchedHeap->EnsureLastSyncedTokenSigs();
        const UINT directSigCount = directSigs ? matchedHeap->lastSyncedTokenSigCount_ : 0u;
        cpuMirrorStats_.tableSyncs.fetch_add(1ull, std::memory_order_relaxed);
        try {
            for (UINT chunkBase = 0u; chunkBase < leaseCount; chunkBase += 256u) {
                const UINT chunkLen = (std::min)(256u, leaseCount - chunkBase);
                const CpuMirrorToken* curTokens = nullptr;
                if (preReadTokens != nullptr && chunkBase == 0u && chunkLen <= preReadCount) {
                    curTokens = preReadTokens;
                } else {
                    chunkTokens.fill(CpuMirrorToken{});
                    const bool chunkReadOk = ReadCpuMirrorTokenRange(
                        *matchedHeap, index + chunkBase, chunkLen, chunkTokens.data());
                    if (!chunkReadOk) {
                        return recordResolveFailure("lease_mirror_unreadable", E_FAIL);
                    }
                    curTokens = chunkTokens.data();
                }
                bool chunkHasNonZeroStride = false;
                UINT copyRunStartRel = 0u;
                UINT copyRunLen = 0u;
                UINT64 chunkSrvHits = 0ull;
                UINT64 chunkUavHits = 0ull;
                UINT64 chunkLazyHits = 0ull;
                const auto flushCopyRun = [&]() noexcept {
                    if (copyRunLen > 0u) {
                        const D3D12_CPU_DESCRIPTOR_HANDLE runDst{
                            static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(dynBase + copyRunStartRel))};
                        device_->CopyDescriptorsSimple(
                            copyRunLen, runDst, matchedHeap->CpuAt(index + copyRunStartRel),
                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                        if (matchedHeap->HasRawTwins() && matchedHeap->HasRawTwinStaging() &&
                            matchedHeap->HasRawTwinSlot(dynBase + copyRunStartRel + copyRunLen - 1u)) {
                            device_->CopyDescriptorsSimple(
                                copyRunLen,
                                matchedHeap->RawTwinVisibleCpuAt(dynBase + copyRunStartRel),
                                matchedHeap->RawTwinStagingCpuAt(index + copyRunStartRel),
                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                        }
                        copyRunLen = 0u;
                    }
                };
                const auto queueStagingCopy = [&](UINT rIdx) noexcept {
                    if (copyRunLen > 0u && (copyRunStartRel + copyRunLen) == rIdx) {
                        ++copyRunLen;
                    } else {
                        flushCopyRun();
                        copyRunStartRel = rIdx;
                        copyRunLen = 1u;
                    }
                };
                for (UINT i = 0u; i < chunkLen; ++i) {
                    chunkStrides[i] = 0u;
                    const UINT relIdx = chunkBase + i;
                    const UINT srcSlot = index + relIdx;
                    const D3D12_CPU_DESCRIPTOR_HANDLE dstVis{
                        static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(dynBase + relIdx))};
                    const bool isHalfSlot =
                        !halfViewRelSlots.empty() &&
                        IsRelativeSlotHalfView(halfViewRelSlots, relIdx);
                    if (curTokens[i].magic == kCpuMirrorTokenMagic) {
                        const uint8_t tokenKind = UnpackKind(curTokens[i].kindAndGen);
                        const bool useStagingCache =
                            completeSrvSnapshot == nullptr &&
                            !isHalfSlot &&
                            (matchedHeap->viewStripes_ && directSigs != nullptr && srcSlot < directSigCount &&
                             tokenKind != kCpuMirrorKindCbv);
                        const uint64_t sig = ComputeCpuMirrorTokenSig(curTokens[i]);
                        if (useStagingCache) {
                            flushCopyRun();
                            const auto stagingMatches = [&]() noexcept {
                                return directSigs[srcSlot].load(std::memory_order_acquire) == sig &&
                                    matchedHeap->initialized_[srcSlot].load(std::memory_order_acquire) ==
                                        Heap::kSlotStateNative;
                            };
                            const bool wasAlreadySynced = stagingMatches();
                            if (!wasAlreadySynced) {
                                (void)SyncDirectMirroredSlot(
                                    *matchedHeap, srcSlot, curTokens[i],
                                    /*allowForceCbvRestage=*/false, sig, 0ull,
                                    /*rematerializeIfUninit=*/true);
                            }
                            // Copy the descriptor, its stride, and retain its backing
                            // under the same lock. A later staged write may have another
                            // descriptor type even when this snapshot still needs an SRV.
                            auto& stripe = matchedHeap->ViewStripe(srcSlot);
                            std::lock_guard stripeLock(stripe.mutex);
                            if (stagingMatches()) {
                                const auto found = stripe.views.find(srcSlot);
                                if (found != stripe.views.end() && found->second) {
                                    lease->views_.push_back(found->second);
                                }
                                if (matchedHeap->HasMetaBit(srcSlot) &&
                                    matchedHeap->uavShadowCount_.load(std::memory_order_acquire) != 0u) {
                                    std::shared_lock heapLock(matchedHeap->heapMutex_);
                                    const auto uavFound = matchedHeap->uavShadowSlots_.find(srcSlot);
                                    if (uavFound != matchedHeap->uavShadowSlots_.end() &&
                                        uavFound->second.shadowResource) {
                                        lease->resources_.push_back(uavFound->second.shadowResource);
                                        if (uavFound->second.sourceNativeResource) {
                                            lease->resources_.push_back(uavFound->second.sourceNativeResource);
                                        }
                                        lease->uavShadows_.push_back(uavFound->second);
                                    }
                                }
                                const UINT s = matchedHeap->GetSlotEncodedStride(srcSlot);
                                chunkStrides[i] = s;
                                if (s != 0u) {
                                    chunkHasNonZeroStride = true;
                                }
                                queueStagingCopy(relIdx);
                                flushCopyRun();
                                if (wasAlreadySynced) {
                                    if (tokenKind == kCpuMirrorKindSrv) {
                                        ++chunkSrvHits;
                                    } else if (tokenKind == kCpuMirrorKindUav) {
                                        ++chunkUavHits;
                                    } else if (tokenKind == kCpuMirrorKindLazySrv ||
                                               tokenKind == kCpuMirrorKindLazyUav ||
                                               tokenKind == kCpuMirrorKindDeferredUmaTex) {
                                        ++chunkLazyHits;
                                    }
                                }
                                continue;
                            }
                        }
                        {
                            flushCopyRun();
                            const PreRestagedCbvSlot* preCbv = tokenKind == kCpuMirrorKindCbv
                                ? findPreRestagedCbv(preRestagedCbvs, preRestagedCbvCount, relIdx)
                                : nullptr;
                            if (preCbv != nullptr && preCbv->baseSig == sig) {
                                if (!preCbv->valid) {
                                    return recordResolveFailure("lease_cbv_snapshot_failed", E_FAIL);
                                }
                                device_->CreateConstantBufferView(&preCbv->desc, dstVis);
                                if (matchedHeap->HasRawTwinSlot(dynBase + relIdx)) {
                                    WriteRawTwinCbvToHandles(
                                        *matchedHeap, &preCbv->desc, {},
                                        matchedHeap->RawTwinVisibleCpuAt(dynBase + relIdx));
                                }
                                cpuMirrorStats_.cbvMirrored.fetch_add(1ull, std::memory_order_relaxed);
                            } else {
                                ComPtr<ID3D12Resource> retainedRes;
                                ComPtr<ID3D12Resource> retainedCounter;
                                ComPtr<ID3D12Resource> extraRawShadowRes;
                                uint32_t encodedStride = 0u;
                                UavShadowEntry shadowEntry{};
                                const Heap* rawTwinHeap =
                                    matchedHeap->HasRawTwinSlot(dynBase + relIdx) ? matchedHeap : nullptr;
                                const D3D12_CPU_DESCRIPTOR_HANDLE dstRawVis =
                                    rawTwinHeap ? matchedHeap->RawTwinVisibleCpuAt(dynBase + relIdx)
                                                : D3D12_CPU_DESCRIPTOR_HANDLE{};
                                if (MaterializeCpuMirrorTokenIntoSlot(
                                        curTokens[i], dstVis, D3D12_CPU_DESCRIPTOR_HANDLE{},
                                        retainedRes, retainedCounter, encodedStride, &shadowEntry,
                                        nullptr, isHalfSlot,
                                        rawTwinHeap, dstRawVis, D3D12_CPU_DESCRIPTOR_HANDLE{},
                                        &extraRawShadowRes)) {
                                    if (retainedRes) {
                                        lease->resources_.push_back(std::move(retainedRes));
                                    }
                                    if (retainedCounter) {
                                        lease->resources_.push_back(std::move(retainedCounter));
                                    }
                                    if (extraRawShadowRes) {
                                        lease->resources_.push_back(std::move(extraRawShadowRes));
                                    }
                                    if (shadowEntry.shadowResource) {
                                        if (shadowEntry.sourceNativeResource) {
                                            lease->resources_.push_back(shadowEntry.sourceNativeResource);
                                        }
                                        lease->uavShadows_.push_back(std::move(shadowEntry));
                                    }
                                    chunkStrides[i] = encodedStride;
                                    if (encodedStride != 0u) {
                                        chunkHasNonZeroStride = true;
                                    }
                                } else if (tokenKind == kCpuMirrorKindCbv) {
                                    return recordResolveFailure("lease_cbv_materialize_failed", E_FAIL);
                                } else if (!IsPendingRawToken(curTokens[i]) &&
                                           tokenKind == kCpuMirrorKindSrv &&
                                           curTokens[i].view.encodedStride != 0u) {
                                    return recordResolveFailure("lease_buffer_srv_materialize_failed", E_FAIL);
                                } else {
                                    if (completeSrvSnapshot) {
                                        *completeSrvSnapshot = false;
                                    }
                                    cpuMirrorStats_.nullSlots.fetch_add(1ull, std::memory_order_relaxed);
                                }
                            }
                        }
                    } else if (matchedHeap->initialized_[srcSlot].load(std::memory_order_acquire) != 0u) {
                        if (matchedHeap->IsDirty(srcSlot) ||
                            ((matchedHeap->lazySrvCount_.load(std::memory_order_acquire) != 0u ||
                              matchedHeap->lazyUavCount_.load(std::memory_order_acquire) != 0u) &&
                             matchedHeap->HasMetaBit(srcSlot))) {
                            flushCopyRun();
                            MaterializeRange(*matchedHeap, srcSlot, 1u);
                        }
                        std::shared_ptr<const NativeView> slotNativeView;
                        if (matchedHeap->viewStripes_) {
                            const uint64_t key =
                                matchedHeap->slotQuickKeys_[srcSlot].load(std::memory_order_acquire);
                            if (key != 0ull) {
                                auto& stripe = matchedHeap->ViewStripe(srcSlot);
                                std::lock_guard stripeLock(stripe.mutex);
                                const auto found = stripe.views.find(srcSlot);
                                if (found != stripe.views.end() && found->second) {
                                    slotNativeView = found->second;
                                    lease->views_.push_back(found->second);
                                }
                            }
                        }
                        if (matchedHeap->HasMetaBit(srcSlot)) {
                            if (matchedHeap->uavShadowCount_.load(std::memory_order_acquire) != 0u) {
                                std::shared_lock heapLock(matchedHeap->heapMutex_);
                                const auto found = matchedHeap->uavShadowSlots_.find(srcSlot);
                                if (found != matchedHeap->uavShadowSlots_.end() && found->second.shadowResource) {
                                    lease->resources_.push_back(found->second.shadowResource);
                                    if (found->second.sourceNativeResource) {
                                        lease->resources_.push_back(found->second.sourceNativeResource);
                                    }
                                    lease->uavShadows_.push_back(found->second);
                                }
                            }
                            if (matchedHeap->lazyUavCount_.load(std::memory_order_acquire) != 0u) {
                                if (ID3D12Resource* tagBuf =
                                        lazyUavTagBufferPtr_.load(std::memory_order_acquire)) {
                                    lease->resources_.emplace_back(tagBuf);
                                }
                            }
                        }
                        bool reinterpretedNativeHalf = false;
                        UINT s = matchedHeap->GetSlotEncodedStride(srcSlot);
                        if (isHalfSlot && slotNativeView && slotNativeView->resource) {
                            HalfViewReinterpretInfo halfInfo{};
                            if (!slotNativeView->unordered) {
                                D3D12_SHADER_RESOURCE_VIEW_DESC twinSrv = slotNativeView->srv;
                                if (TryReinterpretBufferSrvForHalfView(twinSrv, &halfInfo)) {
                                    flushCopyRun();
                                    device_->CreateShaderResourceView(
                                        slotNativeView->resource.Get(), &twinSrv, dstVis);
                                    if (matchedHeap->HasRawTwinSlot(dynBase + relIdx)) {
                                        ComPtr<ID3D12Resource> rawShadowRes;
                                        UavShadowEntry rawShadowEntry{};
                                        WriteRawTwinSrvToHandles(
                                            *matchedHeap, slotNativeView->resource.Get(), &twinSrv, {},
                                            matchedHeap->RawTwinVisibleCpuAt(dynBase + relIdx),
                                            &rawShadowRes, &rawShadowEntry);
                                        if (rawShadowRes) {
                                            lease->resources_.push_back(std::move(rawShadowRes));
                                        }
                                        if (rawShadowEntry.shadowResource) {
                                            lease->uavShadows_.push_back(std::move(rawShadowEntry));
                                        }
                                    }
                                    s = halfInfo.encodedStride;
                                    reinterpretedNativeHalf = true;
                                }
                            } else {
                                D3D12_UNORDERED_ACCESS_VIEW_DESC twinUav = slotNativeView->uav;
                                if (TryReinterpretBufferUavForHalfView(twinUav, &halfInfo)) {
                                    flushCopyRun();
                                    device_->CreateUnorderedAccessView(
                                        slotNativeView->resource.Get(),
                                        slotNativeView->counter.Get(), &twinUav, dstVis);
                                    if (matchedHeap->HasRawTwinSlot(dynBase + relIdx)) {
                                        ComPtr<ID3D12Resource> rawShadowRes;
                                        UavShadowEntry rawShadowEntry{};
                                        WriteRawTwinUavToHandles(
                                            *matchedHeap, slotNativeView->resource.Get(), &twinUav, {},
                                            matchedHeap->RawTwinVisibleCpuAt(dynBase + relIdx),
                                            &rawShadowRes, &rawShadowEntry);
                                        if (rawShadowRes) {
                                            lease->resources_.push_back(std::move(rawShadowRes));
                                        }
                                        if (rawShadowEntry.shadowResource) {
                                            lease->uavShadows_.push_back(std::move(rawShadowEntry));
                                        }
                                    }
                                    s = halfInfo.encodedStride;
                                    reinterpretedNativeHalf = true;
                                }
                            }
                        }
                        if (!reinterpretedNativeHalf) {
                            queueStagingCopy(relIdx);
                        }
                        chunkStrides[i] = s;
                        if (s != 0u) {
                            chunkHasNonZeroStride = true;
                        }
                    } else {
                        flushCopyRun();
                        cpuMirrorStats_.nullSlots.fetch_add(1ull, std::memory_order_relaxed);
                    }
                }
                flushCopyRun();
                if (chunkSrvHits != 0ull) {
                    cpuMirrorStats_.srvMirrored.fetch_add(chunkSrvHits, std::memory_order_relaxed);
                }
                if (chunkUavHits != 0ull) {
                    cpuMirrorStats_.uavMirrored.fetch_add(chunkUavHits, std::memory_order_relaxed);
                }
                if (chunkLazyHits != 0ull) {
                    cpuMirrorStats_.lazyMirrored.fetch_add(chunkLazyHits, std::memory_order_relaxed);
                }
                if (!mapped && chunkHasNonZeroStride) {
                    strideRes = matchedHeap->AcquireLiveStrideBuffer(device_.Get());
                    mapped = matchedHeap->liveStrideMapped_.load(std::memory_order_acquire);
                    if (!mapped) {
                        return recordResolveFailure("lease_stride_buffer_oom", E_OUTOFMEMORY);
                    }
                }
                if (mapped) {
                    for (UINT i = 0u; i < chunkLen; ++i) {
                        const UINT dstSlot = dynBase + chunkBase + i;
                        if (dstSlot < Heap::kLiveStrideTableDwords) {
                            mapped[dstSlot] = chunkStrides[i];
                        }
                    }
                }
            }
        } catch (const std::bad_alloc&) {
            return recordResolveFailure("populate_bad_alloc", E_OUTOFMEMORY);
        }
        if (mapped) {
            if (!strideRes) {
                strideRes = matchedHeap->liveStrideBuffer_.Get();
            }
            if (strideRes) {
                lease->strides_ = strideRes;
            }
        }
        // Canonical pending tokens are an optimization of an existing title
        // snapshot, not authority to reuse a record across resource invalidation.
        if (snapshotEpoch != 0u &&
            (DirectMirrorCacheEpoch() != snapshotEpoch ||
             (completeSrvSnapshot && !*completeSrvSnapshot))) {
            return E_PENDING;
        }
        return publishLease(lease);
    };

    const auto resolveSmallMirroredLease = [&](const CpuMirrorToken* tokens,
                                                const PreRestagedCbvSlot* preCbvs,
                                                UINT preCbvCount,
                                                const char* failureReason) noexcept -> HRESULT {
        if (!outLease || !matchedHeap->dynamicPool_) {
            return recordResolveFailure(failureReason, E_OUTOFMEMORY, clampedCount);
        }
        auto& pool = *matchedHeap->dynamicPool_;
        const auto tokenCount = static_cast<size_t>(clampedCount);
        const auto tokenBytes = tokenCount * sizeof(*tokens);
        const uint64_t epoch = DirectMirrorCacheEpoch();
        // Exact snapshots only. Pending SRVs may participate after resolving
        // to an already-live ordinary SRV without triggering any decode.
        // CBVs, UAVs, holes, lazy/deferred views and half overrides remain excluded.
        std::array<CpuMirrorToken, 64u> canonical{};
        const CpuMirrorToken* reuseTokens = tokens;
        bool hasCanonicalPending = false;
        bool reusable = clampedCount != 0u && clampedCount <= canonical.size() &&
            !requireCbvSnapshot && halfViewRelSlots.empty();
        if (reusable) {
            for (UINT i = 0u; i < clampedCount; ++i) {
                const auto& token = tokens[i];
                if (token.magic != kCpuMirrorTokenMagic ||
                    UnpackKind(token.kindAndGen) != kCpuMirrorKindSrv) {
                    reusable = false;
                    break;
                }
                canonical[i] = token;
                if (IsPendingRawToken(token)) {
                    if (!ResolvePendingRawToken(token, false, canonical[i], nullptr) ||
                        IsPendingRawToken(canonical[i]) ||
                        UnpackKind(canonical[i].kindAndGen) != kCpuMirrorKindSrv) {
                        reusable = false;
                        break;
                    }
                    hasCanonicalPending = true;
                }
            }
            reusable = reusable && DirectMirrorCacheEpoch() == epoch;
            if (reusable && hasCanonicalPending) {
                reuseTokens = canonical.data();
            }
        }
        UINT bucket = 0u;
        auto* const store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
        if (reusable) {
            cpuMirrorStats_.srvTableReuseCandidates.fetch_add(1ull, std::memory_order_relaxed);
            if (hasCanonicalPending) {
                cpuMirrorStats_.pendingSrvTableCandidates.fetch_add(1ull, std::memory_order_relaxed);
            }
            // Title tables at different offsets can contain the same immutable
            // views. The hash selects a bucket, and the full token bytes are
            // compared before returning a lease.
            const uint64_t key = ComputeCpuMirrorTokenSig(reuseTokens[0]) ^
                std::rotl(ComputeCpuMirrorTokenSig(reuseTokens[tokenCount - 1u]), 17) ^ clampedCount;
            bucket = static_cast<UINT>(SplitMix64(key) % pool.reusableSrvLeases.size());
            ComPtr<DynamicTableLease> existing;
            {
                std::lock_guard poolLock(pool.mutex);
                auto* cached = pool.reusableSrvLeases[bucket];
                if (cached && cached->reuseEpoch_ == epoch &&
                    cached->Count() == clampedCount &&
                    std::memcmp(cached->reuseTokens_.data(), reuseTokens, tokenBytes) == 0 &&
                    DirectMirrorCacheEpoch() == epoch && cached->TryAddLiveReference()) {
                    existing.Attach(cached);
                }
            }
            if (existing && store && existing->resources_.size() == tokenCount) {
                // An eviction can invalidate a record after publishing a new
                // epoch. Validate live records even when the epoch still matches.
                bool recordsMatch = true;
                for (UINT i = 0u; i < clampedCount; ++i) {
                    const auto& token = reuseTokens[i];
                    const auto record = store->Lookup(token.view.recordId, UnpackGen(token.kindAndGen));
                    if (!record || record->resource.Get() != existing->resources_[i].Get()) {
                        recordsMatch = false;
                        break;
                    }
                }
                if (recordsMatch && DirectMirrorCacheEpoch() == epoch) {
                    pool.srvReuseHits.fetch_add(1ull, std::memory_order_relaxed);
                    cpuMirrorStats_.srvTableReuseHits.fetch_add(1ull, std::memory_order_relaxed);
                    if (hasCanonicalPending) {
                        cpuMirrorStats_.pendingSrvTableReuseHits.fetch_add(1ull, std::memory_order_relaxed);
                    }
                    return publishLease(existing);
                }
            }
        }

        auto lease = leaseExactCbvTable(clampedCount);
        if (!lease) {
            return recordResolveFailure(failureReason, E_OUTOFMEMORY, clampedCount);
        }
        if (reusable) {
            for (UINT i = 0u; i < clampedCount; ++i) {
                const auto& token = reuseTokens[i];
                const auto record = store
                    ? store->Lookup(token.view.recordId, UnpackGen(token.kindAndGen)) : nullptr;
                if (!record || record->kind != kCpuMirrorKindSrv || !record->resource ||
                    record->uavShadow.shadowResource) {
                    reusable = false;
                    break;
                }
                if (!record->useDefaultDesc && record->srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
                    UINT64 start = 0ull;
                    UINT64 size = 0ull;
                    bool needsShadow = false;
                    if (matchedHeap->HasRawTwins()) {
                        if (!TryComputeRawTwinBufferSrvRange(record->srv, start, size, needsShadow) ||
                            needsShadow) {
                            reusable = false;
                            break;
                        }
                    } else if (TryComputeRawBufferSrvRange(record->srv, start, size, needsShadow) &&
                               needsShadow) {
                        reusable = false;
                        break;
                    }
                }
            }
        }
        if (reusable && DirectMirrorCacheEpoch() != epoch) {
            reusable = false;
        }
        bool completeSnapshot = true;
        const bool useCanonical = reusable && hasCanonicalPending;
        const HRESULT hr = populateMirroredLease(
            lease, clampedCount, useCanonical ? reuseTokens : tokens,
            clampedCount, preCbvs, preCbvCount,
            reusable ? &completeSnapshot : nullptr, useCanonical ? epoch : 0u);
        if (FAILED(hr) && useCanonical) {
            // The candidate was never published. Discard it and resolve the
            // original title tokens through the existing conservative path.
            lease.Reset();
            lease = leaseExactCbvTable(clampedCount);
            if (!lease) {
                return recordResolveFailure(failureReason, E_OUTOFMEMORY, clampedCount);
            }
            return populateMirroredLease(
                lease, clampedCount, tokens, clampedCount, preCbvs, preCbvCount);
        }
        if (SUCCEEDED(hr) && reusable && completeSnapshot &&
            (*outLease)->resources_.size() == tokenCount && (*outLease)->UavShadows().empty() &&
            DirectMirrorCacheEpoch() == epoch) {
            auto& snapshot = *outLease->Get();
            try {
                snapshot.reuseTokens_.assign(reuseTokens, reuseTokens + tokenCount);
                snapshot.reuseEpoch_ = epoch;
                std::lock_guard poolLock(pool.mutex);
                snapshot.reuseBucket_ = bucket;
                pool.reusableSrvLeases[bucket] = &snapshot;
            } catch (const std::bad_alloc&) {
                // The caller already owns the populated table.
            }
        }
        return hr;
    };

    const auto syncDirectMirroredRange = [&](UINT syncCount,
                                             const PreRestagedCbvSlot* preRestagedCbvs = nullptr,
                                             UINT preRestagedCbvCount = 0u,
                                             bool allowForceCbvRestage = false) noexcept -> bool {
        if (syncCount == 0u || index >= directLimit) {
            return true;
        }
        const UINT slotStride = matchedHeap->cpuRanges_[0].increment;
        const uint8_t* const basePtr = reinterpret_cast<const uint8_t*>(
            static_cast<SIZE_T>(matchedHeap->cpuRanges_[0].base));
        auto* const sigs = matchedHeap->lastSyncedTokenSigPtr_.load(std::memory_order_acquire);
        const UINT sigCount = sigs ? matchedHeap->lastSyncedTokenSigCount_ : 0u;
        auto* const nzBits = matchedHeap->lastSyncedTokenNonZeroBitsPtr_.load(std::memory_order_acquire);
        const UINT nzWords = nzBits ? matchedHeap->lastSyncedTokenNonZeroWords_ : 0u;
        const bool validated = matchedHeap->mirrorRangeValidated_;
        bool anySynced = false;
        if (!validated && slotStride == sizeof(CpuMirrorToken)) {
            std::array<CpuMirrorToken, 128u> chunk{};
            for (UINT off = 0u; off < syncCount; off += 128u) {
                const UINT chunkLen = (std::min)(128u, syncCount - off);
                if (!descriptor_bridge_detail::SehCopyMemory(
                        chunk.data(),
                        basePtr + SIZE_T{index + off} * slotStride,
                        SIZE_T{chunkLen} * sizeof(CpuMirrorToken))) {
                    return false;
                }
                for (UINT i = 0u; i < chunkLen; ++i) {
                    const UINT slot = index + off + i;
                    const bool isTok = (chunk[i].magic == kCpuMirrorTokenMagic);
                    if (!isTok) {
                        const UINT w = slot >> 6u;
                        if (nzBits && w < nzWords &&
                            (nzBits[w].load(std::memory_order_acquire) & (uint64_t{1} << (slot & 63u))) == 0ull) {
                            continue;
                        }
                        if (!sigs || slot >= sigCount || sigs[slot].load(std::memory_order_relaxed) == 0ull) {
                            continue;
                        }
                        if (SyncDirectMirroredSlot(*matchedHeap, slot, chunk[i], false, 0ull)) {
                            anySynced = true;
                        }
                        continue;
                    }
                    const uint64_t sig = ComputeCpuMirrorTokenSig(chunk[i]);
                    if (const PreRestagedCbvSlot* preCbv =
                            findPreRestagedCbv(preRestagedCbvs, preRestagedCbvCount, off + i)) {
                        const uint64_t cbvSig = (preCbv->sig != 0ull) ? preCbv->sig : sig;
                        const uint64_t cbvBaseSig = (preCbv->baseSig != 0ull) ? preCbv->baseSig : sig;
                        if (preCbv->valid) {
                            const DirectCbvSyncStatus st =
                                syncDirectPreRestagedCbv(slot, *preCbv, cbvSig, cbvBaseSig);
                            if (st == DirectCbvSyncStatus::Conflict) {
                                if (anySynced) {
                                    cpuMirrorStats_.tableSyncs.fetch_add(1ull, std::memory_order_relaxed);
                                }
                                return false;
                            }
                            if (st == DirectCbvSyncStatus::Synced) {
                                anySynced = true;
                            }
                        }
                        continue;
                    }
                    const bool forceRestage =
                        allowForceCbvRestage && IsRestageableCbvToken(chunk[i]);
                    const uint64_t curSig =
                        (sigs && slot < sigCount) ? sigs[slot].load(std::memory_order_acquire) : 0ull;
                    const bool slotEvicted = (curSig != 0ull && curSig == ComputeEvictedTokenSig(sig));
                    const bool slotNative =
                        !slotEvicted &&
                        (!requireFullSpan ||
                         matchedHeap->initialized_[slot].load(std::memory_order_acquire) ==
                             Heap::kSlotStateNative);
                    if (!forceRestage && slotNative && sigs && slot < sigCount) {
                        if (curSig == sig ||
                            (UnpackKind(chunk[i].kindAndGen) == kCpuMirrorKindCbv &&
                             curSig != 0ull &&
                             curSig != ComputeFailedTokenSig(sig) && curSig != ComputeEvictedTokenSig(sig) &&
                             (curSig & kCbvBaseSigMask) == (sig & kCbvBaseSigMask))) {
                            continue;
                        }
                    }
                    if (SyncDirectMirroredSlot(
                            *matchedHeap, slot, chunk[i], forceRestage, sig, 0ull,
                            /*rematerializeIfUninit=*/requireFullSpan || slotEvicted)) {
                        anySynced = true;
                    }
                }
            }
            if (anySynced) {
                cpuMirrorStats_.tableSyncs.fetch_add(1ull, std::memory_order_relaxed);
            }
            return true;
        }
        for (UINT i = 0u; i < syncCount; ++i) {
            const UINT slot = index + i;
            const uint8_t* const srcPtr = basePtr + SIZE_T{slot} * slotStride;
            uint32_t magic = 0u;
            if (validated) {
                std::memcpy(&magic, srcPtr, sizeof(magic));
            } else if (!descriptor_bridge_detail::SehCopyMemory(&magic, srcPtr, sizeof(magic))) {
                return false;
            }
            if (magic != kCpuMirrorTokenMagic) {
                const UINT w = slot >> 6u;
                if (nzBits && w < nzWords &&
                    (nzBits[w].load(std::memory_order_acquire) & (uint64_t{1} << (slot & 63u))) == 0ull) {
                    continue;
                }
                if (!sigs || slot >= sigCount || sigs[slot].load(std::memory_order_relaxed) == 0ull) {
                    continue;
                }
                CpuMirrorToken emptyTok{};
                if (SyncDirectMirroredSlot(*matchedHeap, slot, emptyTok, false, 0ull)) {
                    anySynced = true;
                }
                continue;
            }
            CpuMirrorToken tok{};
            if (validated) {
                std::memcpy(&tok, srcPtr, sizeof(CpuMirrorToken));
            } else if (!descriptor_bridge_detail::SehCopyMemory(&tok, srcPtr, sizeof(CpuMirrorToken))) {
                return false;
            }
            const uint64_t sig = ComputeCpuMirrorTokenSig(tok);
            if (const PreRestagedCbvSlot* preCbv =
                    findPreRestagedCbv(preRestagedCbvs, preRestagedCbvCount, i)) {
                const uint64_t cbvSig = (preCbv->sig != 0ull) ? preCbv->sig : sig;
                const uint64_t cbvBaseSig = (preCbv->baseSig != 0ull) ? preCbv->baseSig : sig;
                if (preCbv->valid) {
                    const DirectCbvSyncStatus st =
                        syncDirectPreRestagedCbv(slot, *preCbv, cbvSig, cbvBaseSig);
                    if (st == DirectCbvSyncStatus::Conflict) {
                        if (anySynced) {
                            cpuMirrorStats_.tableSyncs.fetch_add(1ull, std::memory_order_relaxed);
                        }
                        return false;
                    }
                    if (st == DirectCbvSyncStatus::Synced) {
                        anySynced = true;
                    }
                }
                continue;
            }
            const bool forceRestage =
                allowForceCbvRestage && IsRestageableCbvToken(tok);
            const uint64_t curSig =
                (sigs && slot < sigCount) ? sigs[slot].load(std::memory_order_acquire) : 0ull;
            const bool slotEvicted = (curSig != 0ull && curSig == ComputeEvictedTokenSig(sig));
            const bool slotNative =
                !slotEvicted &&
                (!requireFullSpan ||
                 matchedHeap->initialized_[slot].load(std::memory_order_acquire) ==
                     Heap::kSlotStateNative);
            if (!forceRestage && slotNative && sigs && slot < sigCount) {
                if (curSig == sig ||
                    (UnpackKind(tok.kindAndGen) == kCpuMirrorKindCbv &&
                     curSig != 0ull &&
                     curSig != ComputeFailedTokenSig(sig) && curSig != ComputeEvictedTokenSig(sig) &&
                     (curSig & kCbvBaseSigMask) == (sig & kCbvBaseSigMask))) {
                    continue;
                }
            }
            if (SyncDirectMirroredSlot(
                    *matchedHeap, slot, tok, forceRestage, sig, 0ull,
                    /*rematerializeIfUninit=*/requireFullSpan || slotEvicted)) {
                anySynced = true;
            }
        }
        if (anySynced) {
            cpuMirrorStats_.tableSyncs.fetch_add(1ull, std::memory_order_relaxed);
        }
        return true;
    };

    if (!halfViewRelSlots.empty() &&
        matchedHeap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        const bool useMirror =
            cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
            matchedHeap->mirrorXboxCpu_ &&
            matchedHeap->cpuRanges_[0].increment >= sizeof(CpuMirrorToken);
        CpuMirrorRecordStore* const mirrorStore =
            useMirror ? cpuMirrorStorePtr_.load(std::memory_order_acquire) : nullptr;
        bool needsHalfViewLease = false;
        UINT requiredHalfLeaseSpan = clampedCount;
        for (const uint32_t relIdx : halfViewRelSlots) {
            const UINT srcSlot = index + relIdx;
            bool slotNeedsTwin = false;
            if (useMirror && srcSlot < matchedHeap->cpuRanges_[0].count) {
                CpuMirrorToken tok{};
                const bool tokReadOk = ReadCpuMirrorSlotToken(*matchedHeap, srcSlot, tok);
                if (tokReadOk && tok.magic == kCpuMirrorTokenMagic) {
                    CpuMirrorToken effTok = tok;
                    bool tokValid = true;
                    if (IsPendingRawToken(tok)) {
                        tokValid = ResolvePendingRawToken(tok, true, effTok, nullptr) &&
                                   effTok.magic == kCpuMirrorTokenMagic;
                    }
                    if (tokValid && mirrorStore) {
                        const uint8_t kind = UnpackKind(effTok.kindAndGen);
                        const uint32_t gen = UnpackGen(effTok.kindAndGen);
                        if (gen != 0u &&
                            (kind == kCpuMirrorKindSrv || kind == kCpuMirrorKindUav ||
                             kind == kCpuMirrorKindLazySrv || kind == kCpuMirrorKindLazyUav)) {
                            const auto rec = mirrorStore->Lookup(effTok.view.recordId, gen);
                            if (rec && rec->kind == kind && !rec->useDefaultDesc) {
                                if (kind == kCpuMirrorKindSrv || kind == kCpuMirrorKindLazySrv) {
                                    D3D12_SHADER_RESOURCE_VIEW_DESC probeSrv = rec->srv;
                                    slotNeedsTwin = TryReinterpretBufferSrvForHalfView(probeSrv);
                                } else {
                                    D3D12_UNORDERED_ACCESS_VIEW_DESC probeUav = rec->uav;
                                    slotNeedsTwin = TryReinterpretBufferUavForHalfView(probeUav);
                                }
                            }
                        }
                    }
                }
            }
            if (!slotNeedsTwin && matchedHeap->viewStripes_) {
                const uint64_t key =
                    matchedHeap->slotQuickKeys_[srcSlot].load(std::memory_order_acquire);
                if (key != 0ull) {
                    auto& stripe = matchedHeap->ViewStripe(srcSlot);
                    std::lock_guard stripeLock(stripe.mutex);
                    const auto found = stripe.views.find(srcSlot);
                    if (found != stripe.views.end() && found->second && found->second->resource) {
                        if (!found->second->unordered) {
                            D3D12_SHADER_RESOURCE_VIEW_DESC probeSrv = found->second->srv;
                            slotNeedsTwin = TryReinterpretBufferSrvForHalfView(probeSrv);
                        } else {
                            D3D12_UNORDERED_ACCESS_VIEW_DESC probeUav = found->second->uav;
                            slotNeedsTwin = TryReinterpretBufferUavForHalfView(probeUav);
                        }
                    }
                }
            }
            if (slotNeedsTwin) {
                needsHalfViewLease = true;
                if (relIdx + 1u > requiredHalfLeaseSpan) {
                    requiredHalfLeaseSpan = (std::min)(logicalRemaining, relIdx + 1u);
                }
            }
        }
        if (needsHalfViewLease) {
            if (!matchedHeap->dynamicPool_ || !outLease) {
                return recordResolveFailure("half_view_no_lease", E_OUTOFMEMORY);
            }
            if (requiredHalfLeaseSpan > matchedHeap->dynamicPool_->capacity) {
                return recordResolveFailure("half_view_span_too_large", E_OUTOFMEMORY);
            }
            ComPtr<DynamicTableLease> halfLease =
                LeaseDynamicViews(*matchedHeap, requiredHalfLeaseSpan);
            if (!halfLease) {
                return recordResolveFailure("half_view_lease_oom", E_OUTOFMEMORY);
            }
            if (useMirror) {
                return populateMirroredLease(halfLease, requiredHalfLeaseSpan, nullptr, 0u);
            }
            MaterializeRange(*matchedHeap, index, requiredHalfLeaseSpan);
            const UINT dynBase = halfLease->BaseIndex();
            const D3D12_CPU_DESCRIPTOR_HANDLE dstVisBase{
                static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(dynBase))};
            device_->CopyDescriptorsSimple(
                requiredHalfLeaseSpan, dstVisBase, matchedHeap->CpuAt(index),
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            if (matchedHeap->HasRawTwins() && matchedHeap->HasRawTwinStaging() &&
                matchedHeap->HasRawTwinSlot(dynBase + requiredHalfLeaseSpan - 1u)) {
                device_->CopyDescriptorsSimple(
                    requiredHalfLeaseSpan,
                    matchedHeap->RawTwinVisibleCpuAt(dynBase),
                    matchedHeap->RawTwinStagingCpuAt(index),
                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }
            bool anyNonZeroStride = false;
            std::vector<uint32_t> leaseStrides;
            try {
                leaseStrides.resize(requiredHalfLeaseSpan, 0u);
                for (UINT i = 0u; i < requiredHalfLeaseSpan; ++i) {
                    const UINT srcSlot = index + i;
                    std::shared_ptr<const NativeView> slotView;
                    if (matchedHeap->viewStripes_) {
                        const uint64_t key =
                            matchedHeap->slotQuickKeys_[srcSlot].load(std::memory_order_acquire);
                        if (key != 0ull) {
                            auto& stripe = matchedHeap->ViewStripe(srcSlot);
                            std::lock_guard stripeLock(stripe.mutex);
                            const auto found = stripe.views.find(srcSlot);
                            if (found != stripe.views.end() && found->second) {
                                slotView = found->second;
                                halfLease->views_.push_back(found->second);
                            }
                        }
                    }
                    UINT strideVal = matchedHeap->GetSlotEncodedStride(srcSlot);
                    if (IsRelativeSlotHalfView(halfViewRelSlots, i) &&
                        slotView && slotView->resource) {
                        const D3D12_CPU_DESCRIPTOR_HANDLE dstSlot{
                            static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(dynBase + i))};
                        HalfViewReinterpretInfo halfInfo{};
                        if (!slotView->unordered) {
                            D3D12_SHADER_RESOURCE_VIEW_DESC twinSrv = slotView->srv;
                            if (TryReinterpretBufferSrvForHalfView(twinSrv, &halfInfo)) {
                                device_->CreateShaderResourceView(
                                    slotView->resource.Get(), &twinSrv, dstSlot);
                                if (matchedHeap->HasRawTwinSlot(dynBase + i)) {
                                    ComPtr<ID3D12Resource> rawShadowRes;
                                    UavShadowEntry rawShadowEntry{};
                                    WriteRawTwinSrvToHandles(
                                        *matchedHeap, slotView->resource.Get(), &twinSrv, {},
                                        matchedHeap->RawTwinVisibleCpuAt(dynBase + i),
                                        &rawShadowRes, &rawShadowEntry);
                                    if (rawShadowRes) {
                                        halfLease->resources_.push_back(std::move(rawShadowRes));
                                    }
                                    if (rawShadowEntry.shadowResource) {
                                        halfLease->uavShadows_.push_back(std::move(rawShadowEntry));
                                    }
                                }
                                strideVal = halfInfo.encodedStride;
                            }
                        } else {
                            D3D12_UNORDERED_ACCESS_VIEW_DESC twinUav = slotView->uav;
                            if (TryReinterpretBufferUavForHalfView(twinUav, &halfInfo)) {
                                device_->CreateUnorderedAccessView(
                                    slotView->resource.Get(), slotView->counter.Get(),
                                    &twinUav, dstSlot);
                                if (matchedHeap->HasRawTwinSlot(dynBase + i)) {
                                    ComPtr<ID3D12Resource> rawShadowRes;
                                    UavShadowEntry rawShadowEntry{};
                                    WriteRawTwinUavToHandles(
                                        *matchedHeap, slotView->resource.Get(), &twinUav, {},
                                        matchedHeap->RawTwinVisibleCpuAt(dynBase + i),
                                        &rawShadowRes, &rawShadowEntry);
                                    if (rawShadowRes) {
                                        halfLease->resources_.push_back(std::move(rawShadowRes));
                                    }
                                    if (rawShadowEntry.shadowResource) {
                                        halfLease->uavShadows_.push_back(std::move(rawShadowEntry));
                                    }
                                }
                                strideVal = halfInfo.encodedStride;
                            }
                        }
                    }
                    leaseStrides[i] = strideVal;
                    if (strideVal != 0u) {
                        anyNonZeroStride = true;
                    }
                }
                if (matchedHeap->HasAnyMetaBitInRange(index, requiredHalfLeaseSpan)) {
                    if (matchedHeap->uavShadowCount_.load(std::memory_order_acquire) != 0u) {
                        std::shared_lock heapLock(matchedHeap->heapMutex_);
                        for (UINT i = 0u; i < requiredHalfLeaseSpan; ++i) {
                            const UINT srcSlot = index + i;
                            if (!matchedHeap->HasMetaBit(srcSlot)) {
                                continue;
                            }
                            const auto found = matchedHeap->uavShadowSlots_.find(srcSlot);
                            if (found != matchedHeap->uavShadowSlots_.end() &&
                                found->second.shadowResource) {
                                halfLease->resources_.push_back(found->second.shadowResource);
                                if (found->second.sourceNativeResource) {
                                    halfLease->resources_.push_back(found->second.sourceNativeResource);
                                }
                                halfLease->uavShadows_.push_back(found->second);
                            }
                        }
                    }
                    if (matchedHeap->lazyUavCount_.load(std::memory_order_acquire) != 0u) {
                        if (ID3D12Resource* tagBuf =
                                lazyUavTagBufferPtr_.load(std::memory_order_acquire)) {
                            halfLease->resources_.emplace_back(tagBuf);
                        }
                    }
                }
            } catch (const std::bad_alloc&) {
                return recordResolveFailure("half_view_bad_alloc", E_OUTOFMEMORY);
            }
            uint32_t* mapped = matchedHeap->liveStrideMapped_.load(std::memory_order_acquire);
            ID3D12Resource* strideRes = nullptr;
            if (!mapped && anyNonZeroStride) {
                strideRes = matchedHeap->AcquireLiveStrideBuffer(device_.Get());
                mapped = matchedHeap->liveStrideMapped_.load(std::memory_order_acquire);
                if (!mapped) {
                    return recordResolveFailure("half_view_stride_buffer_oom", E_OUTOFMEMORY);
                }
            }
            if (mapped) {
                for (UINT i = 0u; i < requiredHalfLeaseSpan; ++i) {
                    const UINT dstSlot = dynBase + i;
                    if (dstSlot < Heap::kLiveStrideTableDwords) {
                        mapped[dstSlot] = leaseStrides[i];
                    }
                }
                if (!strideRes) {
                    strideRes = matchedHeap->liveStrideBuffer_.Get();
                }
                if (strideRes) {
                    halfLease->strides_ = strideRes;
                }
            }
            outGpu.ptr = matchedHeap->gpuRanges_[1].At(dynBase);
            if (outVisibleHeap) {
                *outVisibleHeap = matchedHeap->visible_.Get();
            }
            if (outHeapIndex) {
                *outHeapIndex = dynBase;
            }
            if (outHeapType) {
                *outHeapType = matchedHeap->type_;
            }
            *outLease = std::move(halfLease);
            cpuMirrorStats_.resolveDynLease.fetch_add(1ull, std::memory_order_relaxed);
            return S_OK;
        }
    }

    if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
        matchedHeap->mirrorXboxCpu_ &&
        matchedHeap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
        matchedHeap->cpuRanges_[0].increment >= sizeof(CpuMirrorToken)) {
        if (requireCbvSnapshot && clampedCount > 256u) {
            const bool canWideDirectCheck =
                (requireFullSpan && clampedCount <= 4096u &&
                 index < directLimit && clampedCount <= directLimit - index);
            if (requireFullSpan || (clampedCount <= 1024u && index >= directLimit)) {
                bool wideNeedsLease = !canWideDirectCheck;
                std::array<PreRestagedCbvSlot, 64u> widePreCbvs{};
                UINT widePreCbvCount = 0u;
                if (!wideNeedsLease) {
                    std::array<CpuMirrorToken, 256u> scanChunk{};
                    bool scanOk = true;
                    for (UINT off = 0u; off < clampedCount && !wideNeedsLease; off += 256u) {
                        const UINT n = (std::min)(256u, clampedCount - off);
                        if (!ReadCpuMirrorTokenRange(*matchedHeap, index + off, n, scanChunk.data())) {
                            scanOk = false;
                            break;
                        }
                        if (!tryPrepareDirectCbvs(
                                scanChunk.data(), n, off,
                                widePreCbvs.data(), static_cast<UINT>(widePreCbvs.size()),
                                widePreCbvCount)) {
                            wideNeedsLease = true;
                        }
                    }
                    if (scanOk && !wideNeedsLease) {
                        if (syncDirectMirroredRange(
                                clampedCount, widePreCbvs.data(), widePreCbvCount,
                                /*allowForceCbvRestage=*/false)) {
                            return returnDirectVisible(clampedCount);
                        }
                        wideNeedsLease = true;
                    }
                    if (!scanOk) {
                        wideNeedsLease = true;
                    }
                }
                if (outLease) {
                    if (auto lease = leaseExactCbvTable(clampedCount)) {
                        return populateMirroredLease(
                            lease, clampedCount, nullptr, 0u, widePreCbvs.data(), widePreCbvCount);
                    }
                }
                if (requireFullSpan) {
                    return recordResolveFailure("cbv_wide_exact_oom", E_OUTOFMEMORY, clampedCount);
                }
            }
            if (!matchedHeap->dynamicPool_ || !outLease) {
                return recordResolveFailure("cbv_no_dynpool_overflow", E_OUTOFMEMORY);
            }
            if (index < directLimit) {
                const UINT syncCount = (std::min)(clampedCount, directLimit - index);
                std::array<PreRestagedCbvSlot, 64u> peekPreCbvs{};
                UINT peekPreCbvCount = 0u;
                std::array<CpuMirrorToken, 64u> peekTokens{};
                UINT peekTokenCount = 0u;
                UINT peekLastValidSpan = 0u;
                bool peekTokensValid = false;
                if (index > 0u && !requireFullSpan) {
                    const UINT availMirror =
                        (index < matchedHeap->cpuRanges_[0].count)
                            ? (matchedHeap->cpuRanges_[0].count - index)
                            : 0u;
                    const UINT peekCount = (std::min)((std::min)(clampedCount, availMirror), 64u);
                    if (peekCount > 0u) {
                        const bool peekOk = ReadCpuMirrorTokenRange(
                            *matchedHeap, index, peekCount, peekTokens.data());
                        if (peekOk) {
                            peekTokenCount = peekCount;
                            peekTokensValid = true;
                            bool hasRestageableCbv = false;
                            UINT lastValidPeekSlot = 0u;
                            for (UINT i = 0u; i < peekCount; ++i) {
                                if (peekTokens[i].magic == kCpuMirrorTokenMagic) {
                                    lastValidPeekSlot = i;
                                    if (UnpackKind(peekTokens[i].kindAndGen) == kCpuMirrorKindCbv &&
                                        peekTokens[i].cbv.titleAddr != 0ull) {
                                        hasRestageableCbv = true;
                                    }
                                }
                            }
                            peekLastValidSpan = lastValidPeekSlot + 1u;
                            if (hasRestageableCbv) {
                                const bool peekDirectSafe =
                                    (peekCount <= directLimit - index) &&
                                    tryPrepareDirectCbvs(
                                        peekTokens.data(), peekCount, 0u,
                                        peekPreCbvs.data(), static_cast<UINT>(peekPreCbvs.size()),
                                        peekPreCbvCount);
                                if (!peekDirectSafe) {
                                    const UINT boundedCbvSpan = (std::min)(clampedCount, lastValidPeekSlot + 1u);
                                    UINT leasedCount = 0u;
                                    ComPtr<DynamicTableLease> lease =
                                        leaseWithProgressiveCap(boundedCbvSpan, leasedCount);
                                    if (lease && leasedCount > 0u) {
                                        return populateMirroredLease(
                                            lease, leasedCount, peekTokens.data(), peekCount,
                                            peekPreCbvs.data(), peekPreCbvCount);
                                    }
                                    return recordResolveFailure("cbv_wide_conflict_oom", E_OUTOFMEMORY);
                                }
                            }
                        }
                    }
                }
                const bool synced = syncDirectMirroredRange(
                    syncCount, peekPreCbvs.data(), peekPreCbvCount,
                    /*allowForceCbvRestage=*/false);
                if (!synced) {
                    const UINT conflictSpan =
                        (std::min)(clampedCount, peekLastValidSpan > 0u ? peekLastValidSpan : 64u);
                    UINT leasedCount = 0u;
                    ComPtr<DynamicTableLease> lease =
                        leaseWithProgressiveCap(conflictSpan, leasedCount);
                    if (lease && leasedCount > 0u) {
                        return populateMirroredLease(
                            lease, leasedCount,
                            peekTokensValid ? peekTokens.data() : nullptr,
                            peekTokensValid ? peekTokenCount : 0u,
                            peekPreCbvs.data(), peekPreCbvCount);
                    }
                    return recordResolveFailure("cbv_wide_conflict_oom", E_OUTOFMEMORY);
                }
                return returnDirectVisible(syncCount);
            }
            UINT leasedCount = 0u;
            ComPtr<DynamicTableLease> lease = leaseWithProgressiveCap(clampedCount, leasedCount);
            if (lease && leasedCount > 0u) {
                return populateMirroredLease(lease, leasedCount, nullptr, 0u);
            }
            return recordResolveFailure("cbv_wide_overflow_oom", E_OUTOFMEMORY);
        }
        if (clampedCount <= 256u) {
            std::array<CpuMirrorToken, 256u> tokens{};
            const bool readOk = ReadCpuMirrorTokenRange(
                *matchedHeap, index, clampedCount, tokens.data());
            if (readOk) {
                bool hasAnyToken = false;
                bool hasCbvToken = false;
                for (UINT i = 0u; i < clampedCount; ++i) {
                    if (tokens[i].magic == kCpuMirrorTokenMagic) {
                        hasAnyToken = true;
                        if (UnpackKind(tokens[i].kindAndGen) == kCpuMirrorKindCbv &&
                            tokens[i].cbv.titleAddr != 0ull) {
                            hasCbvToken = true;
                            break;
                        }
                    }
                }
                const bool overflowsDirect = (index >= directLimit || clampedCount > directLimit - index);
                const bool needCbvCheck = hasCbvToken && !(requireFullSpan && !requireCbvSnapshot);
                std::array<PreRestagedCbvSlot, 64u> smallPreCbvs{};
                UINT smallPreCbvCount = 0u;
                bool needsDynamicLease = overflowsDirect;
                if (!needsDynamicLease && needCbvCheck) {
                    needsDynamicLease = !tryPrepareDirectCbvs(
                        tokens.data(), clampedCount, 0u,
                        smallPreCbvs.data(), static_cast<UINT>(smallPreCbvs.size()),
                        smallPreCbvCount);
                }
                // Only lease a dynamic snapshot slice when the table overflows directLimit
                // or contains a CBV whose staged contents diverged from CreateConstantBufferView.
                // Tables inside [0 .. directLimit) with unchanged CBVs stay 1:1 direct-visible.
                if (needsDynamicLease) {
                    // A changed CBV payload requires a separate descriptor snapshot.
                    // A straddling table likewise requires one contiguous leased range.
                    return resolveSmallMirroredLease(
                        tokens.data(), smallPreCbvs.data(), smallPreCbvCount,
                        !overflowsDirect ? "small_cbv_conflict_oom"
                            : hasCbvToken ? "small_cbv_overflow_oom" : "small_overflow_oom");
                }
                // Table lies completely inside [0 .. directLimit) with no diverged CBVs:
                // sync changed mirrored slots (including unchanged CBVs) in-place without leasing dynamicPool_.
                auto* const sigs = matchedHeap->lastSyncedTokenSigPtr_.load(std::memory_order_acquire);
                const UINT sigCount = sigs ? matchedHeap->lastSyncedTokenSigCount_ : 0u;
                auto* const nzBits = matchedHeap->lastSyncedTokenNonZeroBitsPtr_.load(std::memory_order_acquire);
                const UINT nzWords = nzBits ? matchedHeap->lastSyncedTokenNonZeroWords_ : 0u;
                bool anySynced = false;
                if (hasAnyToken) {
                    for (UINT i = 0u; i < clampedCount; ++i) {
                        const UINT slot = index + i;
                        if (tokens[i].magic == kCpuMirrorTokenMagic) {
                            const uint64_t sig = ComputeCpuMirrorTokenSig(tokens[i]);
                            if (const PreRestagedCbvSlot* preCbv =
                                    findPreRestagedCbv(smallPreCbvs.data(), smallPreCbvCount, i)) {
                                const uint64_t cbvSig = (preCbv->sig != 0ull) ? preCbv->sig : sig;
                                const uint64_t cbvBaseSig =
                                    (preCbv->baseSig != 0ull) ? preCbv->baseSig : sig;
                                if (preCbv->valid) {
                                    const DirectCbvSyncStatus st =
                                        syncDirectPreRestagedCbv(slot, *preCbv, cbvSig, cbvBaseSig);
                                    if (st == DirectCbvSyncStatus::Conflict) {
                                        if (anySynced) {
                                            cpuMirrorStats_.tableSyncs.fetch_add(
                                                1ull, std::memory_order_relaxed);
                                        }
                                        if (outLease) {
                                            if (auto lease = leaseExactCbvTable(clampedCount)) {
                                                return populateMirroredLease(
                                                    lease, clampedCount, tokens.data(), clampedCount,
                                                    smallPreCbvs.data(), smallPreCbvCount);
                                            }
                                        }
                                        return recordResolveFailure(
                                            "small_cbv_conflict_oom", E_OUTOFMEMORY, clampedCount);
                                    } else if (st == DirectCbvSyncStatus::Synced) {
                                        anySynced = true;
                                    }
                                }
                                continue;
                            }
                            const bool slotNative =
                                matchedHeap->initialized_[slot].load(std::memory_order_acquire) ==
                                    Heap::kSlotStateNative;
                            if (slotNative && sigs && slot < sigCount) {
                                const uint64_t curSig = sigs[slot].load(std::memory_order_acquire);
                                if (curSig == sig ||
                                    (UnpackKind(tokens[i].kindAndGen) == kCpuMirrorKindCbv &&
                                     curSig != 0ull &&
                                     curSig != ComputeFailedTokenSig(sig) && curSig != ComputeEvictedTokenSig(sig) &&
                                     (curSig & kCbvBaseSigMask) == (sig & kCbvBaseSigMask))) {
                                    continue;
                                }
                            }
                            if (SyncDirectMirroredSlot(
                                    *matchedHeap, slot, tokens[i],
                                    /*allowForceCbvRestage=*/false, sig, 0ull,
                                    /*rematerializeIfUninit=*/true)) {
                                anySynced = true;
                            }
                        } else {
                            const UINT w = slot >> 6u;
                            if (nzBits && w < nzWords &&
                                (nzBits[w].load(std::memory_order_acquire) & (uint64_t{1} << (slot & 63u))) == 0ull) {
                                continue;
                            }
                            if (sigs && slot < sigCount &&
                                sigs[slot].load(std::memory_order_acquire) != 0ull) {
                                if (SyncDirectMirroredSlot(
                                        *matchedHeap, slot, tokens[i],
                                        /*allowForceCbvRestage=*/false, 0ull)) {
                                    anySynced = true;
                                }
                            }
                        }
                    }
                } else if (sigs) {
                    for (UINT i = 0u; i < clampedCount; ++i) {
                        const UINT slot = index + i;
                        const UINT w = slot >> 6u;
                        if (nzBits && w < nzWords &&
                            (nzBits[w].load(std::memory_order_acquire) & (uint64_t{1} << (slot & 63u))) == 0ull) {
                            continue;
                        }
                        if (slot < sigCount &&
                            sigs[slot].load(std::memory_order_acquire) != 0ull) {
                            if (SyncDirectMirroredSlot(
                                    *matchedHeap, slot, tokens[i],
                                    /*allowForceCbvRestage=*/false, 0ull)) {
                                anySynced = true;
                            }
                        }
                    }
                }
                if (anySynced) {
                    cpuMirrorStats_.tableSyncs.fetch_add(1ull, std::memory_order_relaxed);
                }
                return returnDirectVisible(clampedCount);
            }
            return recordResolveFailure("small_mirror_unreadable", E_FAIL);
        } else if (index < directLimit) {
            const UINT syncCount = (std::min)(clampedCount, directLimit - index);
            std::array<PreRestagedCbvSlot, 64u> peekPreCbvs{};
            UINT peekPreCbvCount = 0u;
            std::array<CpuMirrorToken, 64u> peekTokens{};
            UINT peekTokenCount = 0u;
            UINT peekLastValidSpan = 0u;
            bool peekTokensValid = false;
            if (index > 0u &&
                !requireFullSpan &&
                matchedHeap->dynamicPool_ != nullptr &&
                outLease != nullptr) {
                const UINT availMirror =
                    (index < matchedHeap->cpuRanges_[0].count)
                        ? (matchedHeap->cpuRanges_[0].count - index)
                        : 0u;
                const UINT peekCount = (std::min)((std::min)(clampedCount, availMirror), 64u);
                bool hasRestageableCbv = false;
                if (peekCount > 0u) {
                    const bool peekOk = ReadCpuMirrorTokenRange(
                        *matchedHeap, index, peekCount, peekTokens.data());
                    if (peekOk) {
                        peekTokenCount = peekCount;
                        peekTokensValid = true;
                        UINT lastValidPeekSlot = 0u;
                        for (UINT i = 0u; i < peekCount; ++i) {
                            if (peekTokens[i].magic == kCpuMirrorTokenMagic) {
                                lastValidPeekSlot = i;
                                if (UnpackKind(peekTokens[i].kindAndGen) == kCpuMirrorKindCbv &&
                                    peekTokens[i].cbv.titleAddr != 0ull) {
                                    hasRestageableCbv = true;
                                }
                            }
                        }
                        peekLastValidSpan = lastValidPeekSlot + 1u;
                        if (hasRestageableCbv) {
                            const bool peekDirectSafe =
                                (peekCount <= directLimit - index) &&
                                tryPrepareDirectCbvs(
                                    peekTokens.data(), peekCount, 0u,
                                    peekPreCbvs.data(), static_cast<UINT>(peekPreCbvs.size()),
                                    peekPreCbvCount);
                            if (!peekDirectSafe) {
                                const UINT boundedCbvSpan = (std::min)(clampedCount, lastValidPeekSlot + 1u);
                                UINT leasedCount = 0u;
                                ComPtr<DynamicTableLease> lease =
                                    leaseWithProgressiveCap(boundedCbvSpan, leasedCount);
                                if (lease && leasedCount > 0u) {
                                    return populateMirroredLease(
                                        lease, leasedCount, peekTokens.data(), peekCount,
                                        peekPreCbvs.data(), peekPreCbvCount);
                                }
                                return recordResolveFailure("wide_cbv_conflict_oom", E_OUTOFMEMORY);
                            }
                        }
                    }
                }
            }
            if (!syncDirectMirroredRange(
                    syncCount, peekPreCbvs.data(), peekPreCbvCount,
                    /*allowForceCbvRestage=*/false)) {
                if (!outLease) {
                    return recordResolveFailure("wide_direct_sync_failed", E_FAIL);
                }
                const UINT conflictSpan = requireFullSpan
                    ? clampedCount
                    : (std::min)(clampedCount, peekLastValidSpan > 0u ? peekLastValidSpan : 64u);
                UINT leasedCount = 0u;
                ComPtr<DynamicTableLease> lease =
                    leaseWithProgressiveCap(conflictSpan, leasedCount);
                if (lease && leasedCount > 0u) {
                    return populateMirroredLease(
                        lease, leasedCount,
                        peekTokensValid ? peekTokens.data() : nullptr,
                        peekTokensValid ? peekTokenCount : 0u,
                        peekPreCbvs.data(), peekPreCbvCount);
                }
                return recordResolveFailure("wide_cbv_conflict_oom", E_OUTOFMEMORY);
            }
            // Unbounded or large bindless tables starting inside the direct-visible heap
            // should stay direct-visible rather than leasing thousands of dynamicPool_ slots.
            const UINT poolCap = matchedHeap->dynamicPool_ ? matchedHeap->dynamicPool_->capacity : 0u;
            if (clampedCount <= directLimit - index ||
                (!requireFullSpan && clampedCount > 256u && (directLimit - index) >= 64u) ||
                matchedHeap->dynamicPool_ == nullptr ||
                outLease == nullptr ||
                clampedCount > poolCap) {
                return returnDirectVisible(syncCount);
            }
            UINT leasedCount = 0u;
            ComPtr<DynamicTableLease> lease = leaseWithProgressiveCap(
                clampedCount, leasedCount);
            if (lease && leasedCount > 0u) {
                return populateMirroredLease(lease, leasedCount, nullptr, 0u);
            }
            return returnDirectVisible(syncCount);
        } else if (matchedHeap->dynamicPool_ != nullptr && outLease != nullptr) {
            // Overflow mirrored table (index >= directLimit, clampedCount > 256u):
            // lease with progressive cap and materialize CpuMirrorTokens directly into the slice.
            UINT leasedCount = 0u;
            ComPtr<DynamicTableLease> lease = leaseWithProgressiveCap(
                clampedCount, leasedCount);
            if (!lease || leasedCount == 0u) {
                return recordResolveFailure("wide_overflow_oom", E_OUTOFMEMORY);
            }
            return populateMirroredLease(lease, leasedCount, nullptr, 0u);
        }
    }
    if (matchedHeap->type_ != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !matchedHeap->dynamicPool_) {
        if (index >= directLimit) {
            return recordResolveFailure("nonmirror_no_dynpool_oob", E_INVALIDARG);
        }
        const UINT directCount = (std::min)(clampedCount, directLimit - index);
        if (matchedHeap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER &&
            cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
            matchedHeap->mirrorXboxCpu_ &&
            matchedHeap->cpuRanges_[0].increment >= sizeof(SamplerMirrorToken)) {
            SyncDirectMirroredSamplerRange(*matchedHeap, index, directCount);
        }
        return returnDirectVisible(directCount);
    }
    if (index < directLimit && clampedCount <= directLimit - index) {
        return returnDirectVisible(clampedCount);
    }
    if (index < directLimit &&
        (clampedCount > matchedHeap->dynamicPool_->capacity ||
         (!requireFullSpan && clampedCount > 256u && (directLimit - index) >= 64u))) {
        return returnDirectVisible(directLimit - index);
    }
    if (!outLease) {
        if (index < directLimit) {
            return returnDirectVisible(directLimit - index);
        }
        return recordResolveFailure("nonmirror_no_outlease_oob", E_INVALIDARG);
    }
    UINT leaseCount = 0u;
    ComPtr<DynamicTableLease> lease = leaseWithProgressiveCap(
        clampedCount, leaseCount);
    if (!lease || leaseCount == 0u) {
        if (index < directLimit) {
            return returnDirectVisible(directLimit - index);
        }
        return recordResolveFailure("nonmirror_overflow_oom", E_OUTOFMEMORY);
    }
    MaterializeRange(*matchedHeap, index, leaseCount);
    const UINT dynBase = lease->BaseIndex();

    std::array<uint64_t, 256> beforeKeys{};
    const bool trackKeys = (matchedHeap->viewStripes_ != nullptr && leaseCount <= beforeKeys.size());
    try {
        if (matchedHeap->viewStripes_) {
            for (UINT i = 0u; i < leaseCount; ++i) {
                const UINT slot = index + i;
                const uint64_t key = matchedHeap->slotQuickKeys_[slot].load(std::memory_order_acquire);
                if (trackKeys) {
                    beforeKeys[i] = key;
                }
                if (key != 0ull) {
                    auto& stripe = matchedHeap->ViewStripe(slot);
                    std::lock_guard stripeLock(stripe.mutex);
                    const auto found = stripe.views.find(slot);
                    if (found != stripe.views.end() && found->second) {
                        lease->views_.push_back(found->second);
                    }
                }
            }
        }
        if (matchedHeap->HasAnyMetaBitInRange(index, leaseCount)) {
            if (matchedHeap->uavShadowCount_.load(std::memory_order_acquire) != 0u) {
                std::shared_lock heapLock(matchedHeap->heapMutex_);
                for (UINT i = 0u; i < leaseCount; ++i) {
                    const UINT slot = index + i;
                    if (!matchedHeap->HasMetaBit(slot)) {
                        continue;
                    }
                    const auto found = matchedHeap->uavShadowSlots_.find(slot);
                    if (found != matchedHeap->uavShadowSlots_.end() && found->second.shadowResource) {
                        lease->resources_.push_back(found->second.shadowResource);
                        if (found->second.sourceNativeResource) {
                            lease->resources_.push_back(found->second.sourceNativeResource);
                        }
                        lease->uavShadows_.push_back(found->second);
                    }
                }
            }
            if (matchedHeap->lazyUavCount_.load(std::memory_order_acquire) != 0u) {
                if (ID3D12Resource* tagBuf = lazyUavTagBufferPtr_.load(std::memory_order_acquire)) {
                    lease->resources_.emplace_back(tagBuf);
                }
            }
        }
        const D3D12_CPU_DESCRIPTOR_HANDLE dstVis{
            static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(dynBase))};
        device_->CopyDescriptorsSimple(
            leaseCount, dstVis, matchedHeap->CpuAt(index),
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        if (matchedHeap->HasRawTwins() && matchedHeap->HasRawTwinStaging() &&
            matchedHeap->HasRawTwinSlot(dynBase + leaseCount - 1u)) {
            device_->CopyDescriptorsSimple(
                leaseCount,
                matchedHeap->RawTwinVisibleCpuAt(dynBase),
                matchedHeap->RawTwinStagingCpuAt(index),
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
        if (trackKeys) {
            for (UINT i = 0u; i < leaseCount; ++i) {
                const UINT slot = index + i;
                const uint64_t afterKey = matchedHeap->slotQuickKeys_[slot].load(std::memory_order_acquire);
                if (afterKey != beforeKeys[i]) {
                    auto& stripe = matchedHeap->ViewStripe(slot);
                    std::lock_guard stripeLock(stripe.mutex);
                    if (matchedHeap->IsDirty(slot)) {
                        const auto found = stripe.views.find(slot);
                        if (found != stripe.views.end() && found->second) {
                            const auto& view = *found->second;
                            if (view.unordered) {
                                device_->CreateUnorderedAccessView(
                                    view.resource.Get(), view.counter.Get(),
                                    &view.uav, matchedHeap->CpuAt(slot));
                            } else {
                                device_->CreateShaderResourceView(
                                    view.resource.Get(), &view.srv, matchedHeap->CpuAt(slot));
                            }
                            if (slot < directLimit) {
                                device_->CopyDescriptorsSimple(
                                    1u, {static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(slot))},
                                    matchedHeap->CpuAt(slot), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                            }
                            if (matchedHeap->HasRawTwinStaging() ||
                                (slot < directLimit && matchedHeap->HasRawTwinSlot(slot))) {
                                const D3D12_CPU_DESCRIPTOR_HANDLE rawStg = matchedHeap->RawTwinStagingCpuAt(slot);
                                const D3D12_CPU_DESCRIPTOR_HANDLE rawVis =
                                    (slot < directLimit) ? matchedHeap->RawTwinVisibleCpuAt(slot)
                                                         : D3D12_CPU_DESCRIPTOR_HANDLE{};
                                if (view.unordered) {
                                    WriteRawTwinUavToHandles(
                                        *matchedHeap, view.resource.Get(), &view.uav, rawStg, rawVis);
                                } else {
                                    WriteRawTwinSrvToHandles(
                                        *matchedHeap, view.resource.Get(), &view.srv, rawStg, rawVis);
                                }
                            }
                            matchedHeap->SetDirty(slot, false);
                        }
                    }
                    const auto found = stripe.views.find(slot);
                    if (found != stripe.views.end() && found->second) {
                        lease->views_.push_back(found->second);
                    }
                    const D3D12_CPU_DESCRIPTOR_HANDLE dstSlot{
                        static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(dynBase + i))};
                    device_->CopyDescriptorsSimple(
                        1u, dstSlot, matchedHeap->CpuAt(slot),
                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    if (matchedHeap->HasRawTwinStaging() && matchedHeap->HasRawTwinSlot(dynBase + i)) {
                        device_->CopyDescriptorsSimple(
                            1u, matchedHeap->RawTwinVisibleCpuAt(dynBase + i),
                            matchedHeap->RawTwinStagingCpuAt(slot),
                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    }
                }
            }
        }
    } catch (const std::bad_alloc&) {
        return recordResolveFailure("copy_bad_alloc", E_OUTOFMEMORY);
    }

    uint32_t* mapped = matchedHeap->liveStrideMapped_.load(std::memory_order_acquire);
    ID3D12Resource* strideRes = nullptr;
    if (!mapped && !matchedHeap->slotEncodedStrides_.empty()) {
        bool anyNonZeroStride = false;
        for (UINT i = 0u; i < leaseCount; ++i) {
            if (matchedHeap->GetSlotEncodedStride(index + i) != 0u) {
                anyNonZeroStride = true;
                break;
            }
        }
        if (anyNonZeroStride) {
            strideRes = matchedHeap->AcquireLiveStrideBuffer(device_.Get());
            mapped = matchedHeap->liveStrideMapped_.load(std::memory_order_acquire);
        }
    }
    if (mapped) {
        for (UINT i = 0u; i < leaseCount; ++i) {
            const UINT dstSlot = dynBase + i;
            if (dstSlot < Heap::kLiveStrideTableDwords) {
                mapped[dstSlot] = matchedHeap->GetSlotEncodedStride(index + i);
            }
        }
        if (!strideRes) {
            strideRes = matchedHeap->liveStrideBuffer_.Get();
        }
        if (strideRes) {
            lease->strides_ = strideRes;
        }
    }

    outGpu.ptr = matchedHeap->gpuRanges_[1].At(dynBase);
    if (outVisibleHeap) {
        *outVisibleHeap = matchedHeap->visible_.Get();
    }
    if (outHeapIndex) {
        *outHeapIndex = dynBase;
    }
    if (outHeapType) {
        *outHeapType = matchedHeap->type_;
    }
    *outLease = std::move(lease);
    cpuMirrorStats_.resolveDynLease.fetch_add(1ull, std::memory_order_relaxed);
    return S_OK;
}

UINT ScarlettDescriptorBridge::SyncPlacedMirroredHeaps(QueryWriteWatchFn queryFn, HasWriteWatchFn hasFn,
    UINT maxFallbackPrefixSlots,
    bool allowDeferredUmaTex) const noexcept
{
    if (!cpuCopyMirrorEnabled_.load(std::memory_order_acquire)) {
        return 0u;
    }
    UINT totalSynced = 0u;
    UINT64 activeWatchHeaps = 0ull;
    BridgeSharedLockGuard lock(*this);
    const auto& viewHeaps = heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)];
    for (Heap* heap : viewHeaps) {
        if (!heap || !heap->visible_ || !heap->mirrorXboxCpu_) {
            continue;
        }
        const UINT directSlots = heap->DirectVisibleCount();
        const UINT slotStride = heap->cpuRanges_[0].increment;
        const UINT64 baseAddr = heap->cpuRanges_[0].base;
        if (directSlots == 0u || slotStride < sizeof(CpuMirrorToken) || baseAddr == 0ull) {
            continue;
        }
        const UINT64 directBytes64 = UINT64{directSlots} * slotStride;
        if (directBytes64 > (std::numeric_limits<SIZE_T>::max)()) {
            continue;
        }
        const SIZE_T directBytes = static_cast<SIZE_T>(directBytes64);
        if (heap->vaRebindDirtyCount_.load(std::memory_order_acquire) != 0u) {
            std::vector<UINT> rebindSlots;
            heap->DrainVaRebindDirtySlots(rebindSlots);
            for (UINT slot : rebindSlots) {
                if (slot >= directSlots) {
                    continue;
                }
                CpuMirrorToken tok{};
                const void* srcPtr = reinterpret_cast<const void*>(
                    static_cast<SIZE_T>(heap->cpuRanges_[0].At(slot)));
                const bool readOk = heap->mirrorRangeValidated_
                    ? (std::memcpy(&tok, srcPtr, sizeof(CpuMirrorToken)), true)
                    : descriptor_bridge_detail::SehCopyMemory(&tok, srcPtr, sizeof(CpuMirrorToken));
                if (!readOk) {
                    continue;
                }
                const uint64_t sig =
                    (tok.magic == kCpuMirrorTokenMagic) ? ComputeCpuMirrorTokenSig(tok) : 0ull;
                if (SyncDirectMirroredSlot(*heap, slot, tok, /*allowForceCbvRestage=*/false, sig)) {
                    ++totalSynced;
                    cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                }
            }
        }
        const uint64_t curTopoEpoch = vaTopologyEpoch_.load(std::memory_order_acquire);
        const bool retryFailedSlots =
            (heap->lastFailedRetryEpoch_.load(std::memory_order_acquire) != curTopoEpoch);
        const bool useWatch =
            (hasFn != nullptr && queryFn != nullptr &&
             hasFn(reinterpret_cast<LPCVOID>(static_cast<SIZE_T>(baseAddr)), directBytes) != FALSE);
        if (useWatch) {
            ++activeWatchHeaps;
            std::atomic<uint64_t>* const sigs = heap->EnsureLastSyncedTokenSigs();
            const UINT sigCount = sigs ? heap->lastSyncedTokenSigCount_ : 0u;
            std::array<PVOID, 1024u> pages{};
            const UINT maxBatches = static_cast<UINT>(((directBytes + 4095u) / 4096u) / 1024u) + 4u;
            for (UINT batch = 0u; batch < maxBatches; ++batch) {
                ULONG_PTR pageCount = pages.size();
                DWORD granularity = 4096u;
                const BOOL ok = queryFn(
                    reinterpret_cast<PVOID>(static_cast<SIZE_T>(baseAddr)),
                    directBytes, pages.data(), &pageCount, &granularity, TRUE);
                if (!ok || pageCount == 0u) {
                    break;
                }
                if (granularity == 0u) {
                    granularity = 4096u;
                }
                cpuMirrorStats_.bindlessPages.fetch_add(static_cast<UINT64>(pageCount), std::memory_order_relaxed);
                const uintptr_t heapBase = static_cast<uintptr_t>(baseAddr);
                const uintptr_t heapEnd = heapBase + directBytes;
                for (ULONG_PTR p = 0u; p < pageCount; ++p) {
                    const uintptr_t pageStart = reinterpret_cast<uintptr_t>(pages[p]);
                    const uintptr_t pageEnd = pageStart + granularity;
                    if (pageEnd <= heapBase || pageStart >= heapEnd) {
                        continue;
                    }
                    const uintptr_t clampedStart = (std::max)(pageStart, heapBase);
                    const uintptr_t clampedEnd = (std::min)(pageEnd, heapEnd);
                    const UINT firstSlot = static_cast<UINT>((clampedStart - heapBase) / slotStride);
                    const UINT lastSlotExcl = (std::min)(
                        directSlots,
                        static_cast<UINT>(((clampedEnd - heapBase) + slotStride - 1u) / slotStride));
                    for (UINT slot = firstSlot; slot < lastSlotExcl; ++slot) {
                        CpuMirrorToken tok{};
                        const void* srcPtr = reinterpret_cast<const void*>(
                            static_cast<SIZE_T>(heap->cpuRanges_[0].At(slot)));
                        bool readOk = true;
                        if (heap->mirrorRangeValidated_) {
                            std::memcpy(&tok, srcPtr, sizeof(CpuMirrorToken));
                        } else {
                            readOk = descriptor_bridge_detail::SehCopyMemory(&tok, srcPtr, sizeof(CpuMirrorToken));
                        }
                        if (!readOk) {
                            break;
                        }
                        const uint64_t sig =
                            (tok.magic == kCpuMirrorTokenMagic) ? ComputeCpuMirrorTokenSig(tok) : 0ull;
                        if (sigs && slot < sigCount &&
                            (sigs[slot].load(std::memory_order_acquire) == sig ||
                             (sig != 0ull &&
                              sigs[slot].load(std::memory_order_acquire) == ComputeEvictedTokenSig(sig)))) {
                            continue;
                        }
                        if (SyncDirectMirroredSlot(*heap, slot, tok, /*allowForceCbvRestage=*/false, sig)) {
                            ++totalSynced;
                            cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                        }
                    }
                }
                if (pageCount < pages.size()) {
                    break;
                }
            }
        } else {
            // Always drain direct WriteShaderResourceViewX/WriteUnorderedAccessViewX
            // pending-raw dirty slots across the full [0 .. directSlots) bindless heap
            // before speculative CPU-copy scanning (bounded per-call to avoid stalls).
            static const LONGLONG kBindlessPendingDrainTicks = []() noexcept {
                LARGE_INTEGER freq{};
                QueryPerformanceFrequency(&freq);
                // 0.5 ms cap for immediate pending-raw dirty drain per ExecuteCommandListsX.
                return (freq.QuadPart > 0) ? ((freq.QuadPart * 5LL) / 10000LL) : 5000LL;
            }();
            if (heap->directVisiblePendingRawDirtyCount_.load(std::memory_order_acquire) != 0ull &&
                heap->pendingRawDirtyBits_ != nullptr && directSlots > 0u) {
                LARGE_INTEGER drainStartQpc{};
                QueryPerformanceCounter(&drainStartQpc);
                const UINT lastWord = (directSlots - 1u) >> 6u;
                UINT drained = 0u;
                bool drainBudgetHit = false;
                const auto drainWord = [&](UINT w) noexcept {
                    const UINT wordBase = w << 6u;
                    if (wordBase >= directSlots) {
                        return;
                    }
                    const UINT rem = directSlots - wordBase;
                    const uint64_t mask = (rem >= 64u) ? ~0ull : ((uint64_t{1} << rem) - 1ull);
                    uint64_t pending = heap->ReadPendingRawDirtyWord(w, mask);
                    while (pending != 0ull) {
                        const UINT slot = wordBase + static_cast<UINT>(std::countr_zero(pending));
                        pending &= pending - 1ull;
                        const bool allowTexCreate = allowDeferredUmaTex && !drainBudgetHit;
                        if (MaterializePendingRawSlotLocked(
                                *heap, slot, true, nullptr, nullptr, allowTexCreate, nullptr)) {
                            ++totalSynced;
                            cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                        }
                        ++drained;
                        if (!drainBudgetHit && (drained & 15u) == 0u) {
                            LARGE_INTEGER nowQpc{};
                            QueryPerformanceCounter(&nowQpc);
                            if (nowQpc.QuadPart - drainStartQpc.QuadPart >= kBindlessPendingDrainTicks) {
                                drainBudgetHit = true;
                            }
                        }
                    }
                };
                if (heap->pendingRawDirtyL0Bits_ != nullptr && heap->pendingRawDirtyL0WordCount_ > 0u) {
                    const UINT lastL0 = (std::min)(lastWord >> 6u, heap->pendingRawDirtyL0WordCount_ - 1u);
                    for (UINT l0 = 0u; l0 <= lastL0 && !drainBudgetHit; ++l0) {
                        uint64_t l0Bits = heap->pendingRawDirtyL0Bits_[l0].load(std::memory_order_acquire);
                        while (l0Bits != 0ull && !drainBudgetHit) {
                            const UINT w = (l0 << 6u) + static_cast<UINT>(std::countr_zero(l0Bits));
                            l0Bits &= l0Bits - 1ull;
                            if (w <= lastWord) {
                                drainWord(w);
                            }
                        }
                    }
                } else {
                    for (UINT w = 0u; w <= lastWord && !drainBudgetHit; ++w) {
                        drainWord(w);
                    }
                }
                if (drained != 0u) {
                    descriptor_bridge_detail::CountRawDescriptorWork(
                        descriptor_bridge_detail::RawDescriptorWork::MatVisit, drained);
                }
            }
            if (allowDeferredUmaTex &&
                heap->deferredTexPendingCount_.load(std::memory_order_acquire) != 0ull &&
                directSlots > 0u) {
                static const LONGLONG kBindlessDeferredDrainTicks = []() noexcept {
                    LARGE_INTEGER freq{};
                    QueryPerformanceFrequency(&freq);
                    // 2.2 ms budget per SyncPlacedMirroredHeaps stays below the 3.0 ms backoff threshold.
                    return (freq.QuadPart > 0) ? ((freq.QuadPart * 22LL) / 10000LL) : 22000LL;
                }();
                UINT defSynced = 0u;
                (void)DrainDeferredTexPendingLocked(
                    *heap, 256u, kBindlessDeferredDrainTicks, &defSynced);
                totalSynced += defSynced;
            }
            if (maxFallbackPrefixSlots == 0u) {
                continue;
            }
            // Scan the entire direct-visible bindless range [0 .. directSlots) via a
            // rolling cursor rather than truncating at maxFallbackPrefixSlots (16k-65k),
            // because title bindless slots span up to ~720,000.
            const UINT scanSlots = directSlots;
            if (scanSlots == 0u) {
                continue;
            }
            static const LONGLONG kBindlessRollingMinIntervalTicks = []() noexcept {
                LARGE_INTEGER freq{};
                QueryPerformanceFrequency(&freq);
                // Rate-limit large !useWatch rolling scans to at most once every 8.0 ms per heap.
                return (freq.QuadPart > 0) ? ((freq.QuadPart * 80LL) / 10000LL) : 80000LL;
            }();
            LARGE_INTEGER totalStartQpc{};
            QueryPerformanceCounter(&totalStartQpc);
            if (scanSlots > 4096u) {
                const LONGLONG prevScanQpc =
                    heap->lastBindlessRollingScanQpc_.load(std::memory_order_relaxed);
                if (prevScanQpc != 0LL &&
                    (totalStartQpc.QuadPart - prevScanQpc) < kBindlessRollingMinIntervalTicks) {
                    continue;
                }
                heap->lastBindlessRollingScanQpc_.store(
                    totalStartQpc.QuadPart, std::memory_order_relaxed);
            }
            std::atomic<uint64_t>* const sigs = heap->EnsureLastSyncedTokenSigs();
            const UINT sigCount = sigs ? heap->lastSyncedTokenSigCount_ : 0u;
            std::atomic<uint64_t>* const nzBits =
                heap->lastSyncedTokenNonZeroBitsPtr_.load(std::memory_order_acquire);
            const UINT nzWords = nzBits ? heap->lastSyncedTokenNonZeroWords_ : 0u;
            const uint8_t* const basePtr = reinterpret_cast<const uint8_t*>(static_cast<SIZE_T>(baseAddr));
            const bool validated = heap->mirrorRangeValidated_;
            constexpr UINT kMaxBindlessDeferredPerFrame = 64u;
            constexpr UINT kMinTotalSyncedBeforeBudgetCheck = 16u;
            static const LONGLONG kBindlessQpcBudgetTicks = []() noexcept {
                LARGE_INTEGER freq{};
                QueryPerformanceFrequency(&freq);
                // 0.5 ms budget per scan for speculative bindless deferred UMA texture materialization.
                return (freq.QuadPart > 0) ? ((freq.QuadPart * 5LL) / 10000LL) : 5000LL;
            }();
            static const LONGLONG kBindlessTotalQpcBudgetTicks = []() noexcept {
                LARGE_INTEGER freq{};
                QueryPerformanceFrequency(&freq);
                // 1.0 ms overall cap for rolling bindless scan + syncing per ExecuteCommandListsX.
                return (freq.QuadPart > 0) ? ((freq.QuadPart * 10LL) / 10000LL) : 10000LL;
            }();
            LARGE_INTEGER syncStartQpc{};
            bool hasStartQpc = false;
            UINT deferredSyncedThisFrame = 0u;
            UINT heapSyncedThisScan = 0u;
            bool deferredBudgetHit = !allowDeferredUmaTex;
            bool totalBudgetHit = false;
            bool hasDeferredNextCursor = false;
            UINT nextCursor = 0u;
            const UINT startCursor = heap->bindlessSyncCursor_.load(std::memory_order_relaxed) % scanSlots;
            const auto checkTotalRollingBudget = [&](UINT curSlot) noexcept -> bool {
                LARGE_INTEGER nowQpc{};
                QueryPerformanceCounter(&nowQpc);
                if (nowQpc.QuadPart - totalStartQpc.QuadPart >= kBindlessTotalQpcBudgetTicks) {
                    if (!hasDeferredNextCursor) {
                        nextCursor = curSlot;
                        hasDeferredNextCursor = true;
                    }
                    totalBudgetHit = true;
                    return true;
                }
                return false;
            };

            const auto processCandidateSlot = [&](UINT slot, const CpuMirrorToken* preReadTok) noexcept -> bool {
                const uint64_t prevSig =
                    (slot < sigCount)
                        ? sigs[slot].load(std::memory_order_relaxed)
                        : 0ull;
                CpuMirrorToken tok{};
                uint64_t sig = 0ull;
                if (preReadTok != nullptr) {
                    tok = *preReadTok;
                    if (tok.magic == kCpuMirrorTokenMagic) {
                        sig = ComputeCpuMirrorTokenSig(tok);
                    }
                } else {
                    const uint8_t* const slotPtr = basePtr + SIZE_T{slot} * slotStride;
                    if (validated) {
                        std::memcpy(&tok, slotPtr, sizeof(CpuMirrorToken));
                    } else if (!descriptor_bridge_detail::SehCopyMemory(&tok, slotPtr, sizeof(CpuMirrorToken))) {
                        return false;
                    }
                    if (tok.magic == kCpuMirrorTokenMagic) {
                        sig = ComputeCpuMirrorTokenSig(tok);
                    }
                }
                if (sig == prevSig) {
                    return true;
                }
                if (sig != 0ull &&
                    UnpackKind(tok.kindAndGen) == kCpuMirrorKindCbv &&
                    prevSig != 0ull &&
                    prevSig != ComputeFailedTokenSig(sig) &&
                    (prevSig & kCbvBaseSigMask) == (sig & kCbvBaseSigMask)) {
                    return true;
                }
                if (sig != 0ull && !retryFailedSlots && prevSig == ComputeFailedTokenSig(sig)) {
                    return true;
                }
                const bool coldEvicted = sig != 0ull && prevSig == ComputeEvictedTokenSig(sig);
                if (coldEvicted && (deferredBudgetHit || checkTotalRollingBudget(slot))) {
                    return !totalBudgetHit;
                }
                const uint64_t resolvedTopologyEpoch = vaTopologyEpoch_.load(std::memory_order_acquire);
                CpuMirrorToken effectiveTok = tok;
                const uint64_t pendingSeq = (sig != 0ull && IsPendingRawToken(tok)) ? tok.view.reserved : 0ull;
                if (pendingSeq != 0ull) {
                    CpuMirrorToken resolved{};
                    if (ResolvePendingRawToken(tok, !coldEvicted, resolved, nullptr)) {
                        effectiveTok = resolved;
                    } else {
                        effectiveTok = CpuMirrorToken{};
                    }
                }
                const bool isNewDeferredTex =
                    (sig != 0ull) &&
                    (effectiveTok.magic == kCpuMirrorTokenMagic) &&
                    (UnpackKind(effectiveTok.kindAndGen) == kCpuMirrorKindDeferredUmaTex);
                if (isNewDeferredTex) {
                    if (!deferredBudgetHit) {
                        if (!hasStartQpc) {
                            QueryPerformanceCounter(&syncStartQpc);
                            hasStartQpc = true;
                        }
                        if (deferredSyncedThisFrame >= kMaxBindlessDeferredPerFrame) {
                            deferredBudgetHit = true;
                        } else if (deferredSyncedThisFrame > 0u) {
                            LARGE_INTEGER nowQpc{};
                            QueryPerformanceCounter(&nowQpc);
                            if (nowQpc.QuadPart - syncStartQpc.QuadPart >= kBindlessQpcBudgetTicks) {
                                deferredBudgetHit = true;
                            }
                        }
                    }
                    if (deferredBudgetHit) {
                        if (!hasDeferredNextCursor) {
                            nextCursor = slot;
                            hasDeferredNextCursor = true;
                        }
                        return true;
                    }
                }
                if (heapSyncedThisScan >= kMinTotalSyncedBeforeBudgetCheck &&
                    (heapSyncedThisScan & 15u) == 0u &&
                    checkTotalRollingBudget(slot)) {
                    return false;
                }
                // A texture revived by an explicit table access can also be
                // referenced through a cold global alias. Reuse its backing
                // if present without turning this scan into an upload request.
                if (SyncDirectMirroredSlot(
                        *heap, slot, effectiveTok, /*allowForceCbvRestage=*/false, sig, pendingSeq,
                        /*rematerializeIfUninit=*/coldEvicted, /*allowDeferredTexCreate=*/!coldEvicted,
                        resolvedTopologyEpoch)) {
                    ++totalSynced;
                    ++heapSyncedThisScan;
                    cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                    if (isNewDeferredTex) {
                        ++deferredSyncedThisFrame;
                    }
                }
                return true;
            };

            const auto scanRange = [&](UINT rangeBegin, UINT rangeEnd) noexcept -> bool {
                if (rangeBegin >= rangeEnd) {
                    return true;
                }
                UINT slotsSinceBudgetCheck = 0u;
                if (!validated && slotStride == sizeof(CpuMirrorToken)) {
                    std::array<CpuMirrorToken, 128u> chunk{};
                    for (UINT pos = rangeBegin; pos < rangeEnd; pos += 128u) {
                        if (slotsSinceBudgetCheck >= 4096u) {
                            slotsSinceBudgetCheck = 0u;
                            if (checkTotalRollingBudget(pos)) {
                                return false;
                            }
                        }
                        const UINT chunkLen = (std::min)(128u, rangeEnd - pos);
                        slotsSinceBudgetCheck += chunkLen;
                        if (!descriptor_bridge_detail::SehCopyMemory(
                                chunk.data(),
                                basePtr + SIZE_T{pos} * slotStride,
                                SIZE_T{chunkLen} * sizeof(CpuMirrorToken))) {
                            return false;
                        }
                        for (UINT i = 0u; i < chunkLen; ++i) {
                            const UINT slot = pos + i;
                            const bool isTok = (chunk[i].magic == kCpuMirrorTokenMagic);
                            if (!isTok) {
                                const UINT w = slot >> 6u;
                                if (nzBits && w < nzWords &&
                                    (nzBits[w].load(std::memory_order_acquire) &
                                     (uint64_t{1} << (slot & 63u))) == 0ull) {
                                    continue;
                                }
                                if (!sigs || slot >= sigCount ||
                                    sigs[slot].load(std::memory_order_relaxed) == 0ull) {
                                    continue;
                                }
                            }
                            if (!processCandidateSlot(slot, &chunk[i])) {
                                return false;
                            }
                        }
                    }
                    return true;
                }
                UINT slot = rangeBegin;
                while (slot < rangeEnd) {
                    if (slotsSinceBudgetCheck >= 4096u) {
                        slotsSinceBudgetCheck = 0u;
                        if (checkTotalRollingBudget(slot)) {
                            return false;
                        }
                    }
                    const UINT wordIdx = slot >> 6u;
                    const UINT blockEnd = (std::min)(rangeEnd, (wordIdx + 1u) << 6u);
                    slotsSinceBudgetCheck += (blockEnd - slot);
                    const uint64_t nzWord =
                        (nzBits && wordIdx < nzWords)
                            ? nzBits[wordIdx].load(std::memory_order_acquire)
                            : ~uint64_t{0};
                    if (validated && nzWord == 0ull && slotStride == sizeof(CpuMirrorToken)) {
                        const uint8_t* p = basePtr + SIZE_T{slot} * sizeof(CpuMirrorToken);
                        while (slot + 4u <= blockEnd) {
                            uint32_t m0 = 0u, m1 = 0u, m2 = 0u, m3 = 0u;
                            std::memcpy(&m0, p + 0u, 4u);
                            std::memcpy(&m1, p + 32u, 4u);
                            std::memcpy(&m2, p + 64u, 4u);
                            std::memcpy(&m3, p + 96u, 4u);
                            if (((m0 == kCpuMirrorTokenMagic) | (m1 == kCpuMirrorTokenMagic) |
                                 (m2 == kCpuMirrorTokenMagic) | (m3 == kCpuMirrorTokenMagic)) != 0) {
                                if (m0 == kCpuMirrorTokenMagic && !processCandidateSlot(slot + 0u, nullptr)) {
                                    return false;
                                }
                                if (m1 == kCpuMirrorTokenMagic && !processCandidateSlot(slot + 1u, nullptr)) {
                                    return false;
                                }
                                if (m2 == kCpuMirrorTokenMagic && !processCandidateSlot(slot + 2u, nullptr)) {
                                    return false;
                                }
                                if (m3 == kCpuMirrorTokenMagic && !processCandidateSlot(slot + 3u, nullptr)) {
                                    return false;
                                }
                            }
                            p += 128u;
                            slot += 4u;
                        }
                        while (slot < blockEnd) {
                            uint32_t m = 0u;
                            std::memcpy(&m, p, 4u);
                            if (m == kCpuMirrorTokenMagic && !processCandidateSlot(slot, nullptr)) {
                                return false;
                            }
                            p += 32u;
                            ++slot;
                        }
                        continue;
                    }
                    for (; slot < blockEnd; ++slot) {
                        const uint8_t* const slotPtr = basePtr + SIZE_T{slot} * slotStride;
                        uint32_t magic = 0u;
                        if (validated) {
                            std::memcpy(&magic, slotPtr, sizeof(magic));
                        } else if (!descriptor_bridge_detail::SehCopyMemory(&magic, slotPtr, sizeof(magic))) {
                            return false;
                        }
                        if (magic != kCpuMirrorTokenMagic) {
                            if ((nzWord & (uint64_t{1} << (slot & 63u))) == 0ull) {
                                continue;
                            }
                            if (!sigs || slot >= sigCount ||
                                sigs[slot].load(std::memory_order_relaxed) == 0ull) {
                                continue;
                            }
                            CpuMirrorToken emptyTok{};
                            if (!processCandidateSlot(slot, &emptyTok)) {
                                return false;
                            }
                            continue;
                        }
                        if (!processCandidateSlot(slot, nullptr)) {
                            return false;
                        }
                    }
                }
                return true;
            };

            if (scanRange(startCursor, scanSlots) && !totalBudgetHit && startCursor > 0u) {
                static_cast<void>(scanRange(0u, startCursor));
            }
            if (!totalBudgetHit && !hasDeferredNextCursor) {
                heap->lastFailedRetryEpoch_.store(curTopoEpoch, std::memory_order_release);
                heap->bindlessSyncCursor_.store(0u, std::memory_order_relaxed);
            } else {
                heap->bindlessSyncCursor_.store(nextCursor % scanSlots, std::memory_order_relaxed);
            }
        }
    }
    // Sync mirrored shader-visible SAMPLER heaps (max 2048 slots; fast full sweep).
    const auto& samplerHeaps = heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)];
    for (Heap* heap : samplerHeaps) {
        if (!heap || !heap->visible_ || !heap->mirrorXboxCpu_) {
            continue;
        }
        const UINT directSlots = heap->DirectVisibleCount();
        const UINT slotStride = heap->cpuRanges_[0].increment;
        if (directSlots == 0u || slotStride < sizeof(SamplerMirrorToken) || heap->cpuRanges_[0].base == 0ull) {
            continue;
        }
        const UINT syncedSamplers = SyncDirectMirroredSamplerRange(*heap, 0u, directSlots);
        if (syncedSamplers > 0u) {
            totalSynced += syncedSamplers;
            cpuMirrorStats_.bindlessSlots.fetch_add(syncedSamplers, std::memory_order_relaxed);
        }
    }
    cpuMirrorStats_.writeWatchActive.store(activeWatchHeaps, std::memory_order_relaxed);
    return totalSynced;
}

} // namespace pc_compat
