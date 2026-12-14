#include "../scarlett_descriptor_bridge.h"

namespace pc_compat {

std::vector<ScarlettDescriptorBridge::DescriptorPoolTelemetry>
ScarlettDescriptorBridge::SnapshotDescriptorPools() const
{
    std::vector<DescriptorPoolTelemetry> snapshots;
    BridgeSharedLockGuard lock(*this);
    for (const Heap* heap : heaps_) {
        if (heap->dynamicPool_) {
            const auto& pool = *heap->dynamicPool_;
            snapshots.push_back({heap->heapId_, pool.base, heap->type_, pool.SnapshotTelemetry()});
        }
    }
    return snapshots;
}

UINT ScarlettDescriptorBridge::ResolveDynamicSlotCount(UINT translatedCap, UINT titleCount) noexcept
{
    if (translatedCap <= 2u) {
        return 0u;
    }
    static const UINT configured = []() noexcept -> UINT {
        char value[32]{};
        const DWORD length = GetEnvironmentVariableA(
            "PC_COMPAT_D3D12_DYNAMIC_SLOTS", value, static_cast<DWORD>(sizeof(value)));
        if (length == 0u || length >= sizeof(value)) {
            return 0u;
        }
        const char* first = value;
        while (*first == ' ' || *first == '\t') {
            ++first;
        }
        UINT64 parsed = 0ull;
        for (; *first >= '0' && *first <= '9'; ++first) {
            parsed = parsed * 10ull + static_cast<UINT64>(*first - '0');
            if (parsed > UINT_MAX) {
                return UINT_MAX;
            }
        }
        return static_cast<UINT>(parsed);
    }();
    const UINT usableSlots = translatedCap - 1u;
    // Reserve 294,912 dynamic slots (288 * 1024) by default on 500k-class split heaps
    // (covering 226k+ late-scene 4-thread burst peaks with >68k headroom, keeping
    // DirectVisibleCount = 205,087 (> 1.75x observed max direct slot ~117k) while
    // excluding the title's 327k..368k per-frame transient root-table ring from
    // DirectVisibleCount scans; allow env override up to 327,680). Reserve 393,216
    // (cap 524,288) on 1M heaps.
    UINT maxDynamic = usableSlots / 2u;
    if (translatedCap >= 900000u && translatedCap <= 1048576u) {
        maxDynamic = (std::min)(524288u, usableSlots - 1u);
    } else if (translatedCap >= 450000u && translatedCap <= 512000u) {
        maxDynamic = (std::min)(327680u, usableSlots - 1u);
    }
    if (configured != 0u) {
        return (std::min)(configured, maxDynamic);
    }
    UINT defaultSlots = 0u;
    if (translatedCap <= 512000u) {
        defaultSlots = 294912u;
    } else if (translatedCap <= 1048576u) {
        defaultSlots = (1u << 18u) + (1u << 17u);
    } else {
        defaultSlots = (1u << 19u);
    }
    const UINT unusedTitleSlots = usableSlots > titleCount ? usableSlots - titleCount : 0u;
    const UINT target = (std::max)(defaultSlots, unusedTitleSlots);
    return (std::min)(target, maxDynamic);
}

HRESULT ScarlettDescriptorBridge::CreateHeap(const D3D12_DESCRIPTOR_HEAP_DESC& desc, const HeapOptions& options,
    std::unique_ptr<Heap>& out)
{
    out.reset();
    const bool shaderVisible = desc.Flags == D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (!ValidType(desc.Type) || !desc.NumDescriptors ||
        (!shaderVisible && desc.Flags != D3D12_DESCRIPTOR_HEAP_FLAG_NONE) ||
        (shaderVisible && desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
         desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)) {
        return E_INVALIDARG;
    }
    const Range cpuAlias{options.xboxCpu.base, options.xboxCpu.increment, desc.NumDescriptors};
    const Range gpuAlias{options.xboxGpu.base, options.xboxGpu.increment, desc.NumDescriptors};
    if ((HasAlias(options.xboxCpu) && (!cpuAlias.Valid() ||
         cpuAlias.At(cpuAlias.count - 1) > (std::numeric_limits<SIZE_T>::max)())) ||
        (HasAlias(options.xboxGpu) && (!shaderVisible || !gpuAlias.Valid()))) {
        return E_INVALIDARG;
    }

    std::unique_ptr<Heap> heap(new (std::nothrow) Heap);
    if (!heap) {
        return E_OUTOFMEMORY;
    }
    heap->heapId_ = nextHeapId_.fetch_add(1ull, std::memory_order_relaxed);
    heap->type_ = desc.Type;
    heap->nodeMask_ = desc.NodeMask ? desc.NodeMask : 1;
    const UINT increment = device_->GetDescriptorHandleIncrementSize(desc.Type);
    if (options.mirrorXboxCpu &&
        (!cpuAlias.Valid() || cpuAlias.increment != increment ||
         cpuAlias.Bytes() - 1 > (std::numeric_limits<SIZE_T>::max)() - cpuAlias.base)) {
        return E_INVALIDARG;
    }
    heap->mirrorXboxCpu_ = options.mirrorXboxCpu;
    if (shaderVisible) {
        const HRESULT hr = CreateVisibleHeap(desc, options, *heap);
        if (FAILED(hr)) {
            return hr;
        }
        if (heap->visible_) {
            const UINT count = heap->visible_->GetDesc().NumDescriptors;
            const SIZE_T visibleCpu = heap->visible_->GetCPUDescriptorHandleForHeapStart().ptr;
            const UINT maxDirectVisible =
                (heap->translatedViewHeapLimit_ != 0u)
                    ? (std::min)(count, heap->translatedViewHeapLimit_)
                    : count;
            const UINT logicalVisible = (std::min)(desc.NumDescriptors, maxDirectVisible);
            heap->cpuRanges_[2] = {visibleCpu, increment, logicalVisible};
            heap->gpuRanges_[1] = {heap->visible_->GetGPUDescriptorHandleForHeapStart().ptr, increment, count};
            if (HasAlias(options.xboxGpu)) {
                heap->gpuRanges_[0] = gpuAlias;
            }
            if (!heap->cpuRanges_[2].Valid() || !heap->gpuRanges_[1].Valid() ||
                heap->gpuRanges_[0].Conflicts(heap->gpuRanges_[1])) {
                return E_INVALIDARG;
            }

        }
    }

    auto stagingDesc = desc;
    stagingDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    const HRESULT hr = device_->CreateDescriptorHeap(&stagingDesc, IID_PPV_ARGS(heap->staging_.GetAddressOf()));
    if (FAILED(hr)) {
        return hr;
    }
    if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
        (heap->rawViewsBase_ != 0u || translatedRawViewsBase_.load(std::memory_order_acquire) != 0u)) {
        const HRESULT rawStagingHr =
            device_->CreateDescriptorHeap(&stagingDesc, IID_PPV_ARGS(heap->rawTwinStaging_.GetAddressOf()));
        if (FAILED(rawStagingHr)) {
            return rawStagingHr;
        }
        heap->rawTwinStagingStart_ = heap->rawTwinStaging_->GetCPUDescriptorHandleForHeapStart().ptr;
    }
    if (HasAlias(options.xboxCpu)) {
        heap->cpuRanges_[0] = cpuAlias;
    }
    heap->cpuRanges_[1] = {heap->staging_->GetCPUDescriptorHandleForHeapStart().ptr,
                           increment, desc.NumDescriptors};
    if (!heap->cpuRanges_[1].Valid()) {
        return E_FAIL;
    }
    // Even identical starts would be ambiguous between two native allocations.
    if (heap->cpuRanges_[1].Overlaps(heap->cpuRanges_[2]) ||
        heap->cpuRanges_[0].Conflicts(heap->cpuRanges_[1]) ||
        heap->cpuRanges_[0].Conflicts(heap->cpuRanges_[2]) ||
        (heap->mirrorXboxCpu_ && (cpuAlias.Overlaps(heap->cpuRanges_[1]) ||
                                 cpuAlias.Overlaps(heap->cpuRanges_[2])))) {
        return E_INVALIDARG;
    }

    if (heap->mirrorXboxCpu_) {
        heap->mirrorRangeValidated_ =
            Accessible(cpuAlias.base, cpuAlias.Bytes(), true) &&
            Accessible(heap->cpuRanges_[1].base, heap->cpuRanges_[1].Bytes(), false);
    }

    try {
        const HRESULT initHr = InitializeViewHeaps(*heap, increment);
        if (FAILED(initHr)) {
            return initHr;
        }
        const UINT visibleCount = heap->VisibleCount();
        // The pack fixes the NULL clamp and raw-twin offset. A lease must fit
        // entirely below the clamp so both banks can use the same slot numbers.
        constexpr UINT kTranslatedViewHeapLimit =
            D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_2 - 1u;
        const UINT configuredLimit = translatedViewHeapLimit_.load(std::memory_order_acquire);
        const UINT effectiveViewLimit =
            (heap->translatedViewHeapLimit_ != 0u)
                ? heap->translatedViewHeapLimit_
                : (configuredLimit != 0u ? configuredLimit : kTranslatedViewHeapLimit);
        if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && visibleCount > 2u) {
            const UINT translatedCap = (std::min)(visibleCount, effectiveViewLimit + 1u);
            if (translatedCap > 2u &&
                (desc.NumDescriptors > visibleCount || desc.NumDescriptors > translatedCap - 1u)) {
                const UINT dynamicCount = ResolveDynamicSlotCount(translatedCap, desc.NumDescriptors);
                if (dynamicCount > 0u && dynamicCount < translatedCap - 1u) {
                    heap->dynamicPool_ = std::make_shared<DynamicTablePool>();
                    heap->dynamicPool_->Init(translatedCap - 1u - dynamicCount, dynamicCount, heap->heapId_);
                    heap->cpuRanges_[2].count = heap->dynamicPool_->base;
                }
            } else if (translatedCap > 2u &&
                       translatedCap - 1u > desc.NumDescriptors) {
                const UINT spareSlots = (translatedCap - 1u) - desc.NumDescriptors;
                const UINT dynamicCount =
                    (std::min)(ResolveDynamicSlotCount(translatedCap, desc.NumDescriptors), spareSlots);
                if (dynamicCount > 0u) {
                    heap->dynamicPool_ = std::make_shared<DynamicTablePool>();
                    heap->dynamicPool_->Init(translatedCap - 1u - dynamicCount, dynamicCount, heap->heapId_);
                    heap->cpuRanges_[2].count = (std::min)(desc.NumDescriptors, heap->dynamicPool_->base);
                }
            }
        }
        if (heap->dynamicPool_) ConfigureFrameTablePool(*heap->dynamicPool_);
        heap->initialized_ = std::make_unique<std::atomic<uint8_t>[]>(desc.NumDescriptors);
        heap->initializedCount_ = desc.NumDescriptors;
        const UINT metaWords = ((desc.NumDescriptors - 1u) >> 6u) + 1u;
        heap->metaBits_ = std::make_unique<std::atomic<uint64_t>[]>(metaWords);
        heap->metaWordCount_ = metaWords;
        if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
            desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
            const UINT mutBlocks = ((desc.NumDescriptors - 1u) >> Heap::kTableMutBlockShift) + 1u;
            heap->tableBlockMutGen_ = std::make_unique<std::atomic<uint64_t>[]>(mutBlocks);
            for (UINT b = 0u; b < mutBlocks; ++b) {
                heap->tableBlockMutGen_[b].store(1ull, std::memory_order_relaxed);
            }
            heap->tableBlockMutGenCount_ = mutBlocks;
        }
        if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
            heap->slotEncodedStrides_ = std::vector<std::atomic<uint32_t>>(desc.NumDescriptors);
            heap->dirtySlots_ = std::vector<std::atomic<uint64_t>>(metaWords);
            const UINT pendingL0Words = ((metaWords - 1u) >> 6u) + 1u;
            heap->dirtySlotsL0Bits_ = std::make_unique<std::atomic<uint64_t>[]>(pendingL0Words);
            heap->dirtySlotsL0WordCount_ = pendingL0Words;
            heap->slotQuickKeys_ = std::vector<std::atomic<uint64_t>>(desc.NumDescriptors);
            heap->viewStripes_ = std::make_unique<NativeViewStripe[]>(kNativeViewStripeCount);
            const UINT pageCount = ((desc.NumDescriptors - 1u) >> Heap::kPendingPageShift) + 1u;
            heap->pendingRawPages_ = std::make_unique<std::atomic<Heap::PendingRawSlot*>[]>(pageCount);
            heap->pendingRawPageCount_ = pageCount;
            heap->pendingRawDirtyBits_ = std::make_unique<std::atomic<uint64_t>[]>(metaWords);
            heap->pendingRawDirtyWordCount_ = metaWords;
            heap->pendingRawDirtyL0Bits_ = std::make_unique<std::atomic<uint64_t>[]>(pendingL0Words);
            heap->pendingRawDirtyL0WordCount_ = pendingL0Words;
            if (heap->IsShaderVisible()) {
                heap->deferredTexPendingBits_ = std::make_unique<std::atomic<uint64_t>[]>(metaWords);
                heap->deferredTexPendingWordCount_ = metaWords;
                heap->deferredTexPendingL0Bits_ = std::make_unique<std::atomic<uint64_t>[]>(pendingL0Words);
                heap->deferredTexPendingL0WordCount_ = pendingL0Words;
            }
            heap->pendingRawStripes_ = std::make_unique<Heap::PendingStripe[]>(Heap::kPendingStripeCount);
        }
        if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV) {
            heap->clearViews_.resize(desc.NumDescriptors);
        }
        std::unique_lock lock(mutex_);
        for (const Heap* registered : heaps_) {
            for (const auto& range : heap->cpuRanges_) {
                for (const auto& other : registered->cpuRanges_) {
                    if (range.Overlaps(other)) {
                        return E_INVALIDARG;
                    }
                }
            }
            for (const auto& range : heap->gpuRanges_) {
                for (const auto& other : registered->gpuRanges_) {
                    if (range.Overlaps(other)) {
                        return E_INVALIDARG;
                    }
                }
            }
        }
        if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
            heap->IsShaderVisible() && heap->DirectVisibleCount() > 0u) {
            heap->directTextureGroups_.resize(1u + (heap->DirectVisibleCount() - 1u) / 4096u);
            heap->visibleWorkEpochs_ = std::make_shared<Heap::VisibleWorkEpochs>();
            heap->directCbvPinTable_ = std::make_shared<DirectCbvPinTable>(heap->DirectVisibleCount());
        }
        heaps_.reserve(heaps_.size() + 1u);
        auto& typedHeaps = heapsByType_[static_cast<size_t>(desc.Type)];
        typedHeaps.reserve(typedHeaps.size() + 1u);
        heaps_.push_back(heap.get());
        typedHeaps.push_back(heap.get());
        if (heap->visibleWorkEpochs_) {
            heap->shaderVisibleDirtyCounter_ = &shaderVisiblePendingRawDirtyCount_;
            heap->shaderVisibleDirectDirtyCounter_ = &shaderVisibleDirectDirtyCount_;
            heap->shaderVisibleVaRebindCounter_ = &shaderVisibleVaRebindDirtyCount_;
            heap->shaderVisibleLazyCounter_ = &shaderVisibleLazyCount_;
            heap->shaderVisibleDeferredTexCounter_ = &shaderVisibleDeferredTexPendingCount_;
            heap->shaderVisibleDeferredTexNoAccessCounter_ = &shaderVisibleDeferredTexNoAccessCount_;
            heap->directCbvActiveGen_.store(
                directCbvActiveGen_.load(std::memory_order_acquire), std::memory_order_release);
        }
        heap->bridgeUavShadowCounter_ = &totalUavShadowCount_;
        heap->bridgeRawTwinShadowEpoch_ = &rawTwinShadowEpoch_;
        heap->owner_ = this;
        if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
            heap->IsShaderVisible() && heap->NativeVisibleHeap() != nullptr) {
            RegisterVisibleViewHeap(heap->NativeVisibleHeap(), this, heap.get());
        }
        descriptor_bridge_detail::NoteHeapChanged();
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    out = std::move(heap);
    return S_OK;
}

HRESULT ScarlettDescriptorBridge::InitializeViewHeaps(Heap& heap, UINT increment)
{
    if (heap.type_ != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
        heap.type_ != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
        return S_OK;
    }
    constexpr UINT kNullSrvBlockCount = 256u;
    const UINT seedCount =
        (heap.type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) ? kNullSrvBlockCount : 1u;
    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    desc.Type = heap.type_;
    desc.NumDescriptors = seedCount;
    desc.NodeMask = heap.nodeMask_;
    {
        std::lock_guard lock(nullHeapMutex_);
        auto& seed = nullHeaps_[heap.nodeMask_][static_cast<size_t>(heap.type_)];
        if (!seed) {
            const HRESULT hr = device_->CreateDescriptorHeap(&desc, IID_PPV_ARGS(seed.GetAddressOf()));
            if (FAILED(hr)) {
                return hr;
            }
            const auto cpu = seed->GetCPUDescriptorHandleForHeapStart();
            if (heap.type_ == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
                const auto sampler = DefaultSampler();
                device_->CreateSampler(&sampler, cpu);
            } else {
                D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
                srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                srv.Texture2D.MipLevels = 1u;
                device_->CreateShaderResourceView(nullptr, &srv, cpu);
                for (UINT filled = 1u; filled < seedCount;) {
                    const UINT copyCount = (std::min)(filled, seedCount - filled);
                    device_->CopyDescriptorsSimple(
                        copyCount, {cpu.ptr + SIZE_T{filled} * increment}, cpu, heap.type_);
                    filled += copyCount;
                }
            }
        }
        heap.nullHeap_ = seed;
        heap.nullDescriptor_ = seed->GetCPUDescriptorHandleForHeapStart();
    }
    const bool sparseVisibleInit =
        (heap.type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) &&
        heap.visible_ != nullptr &&
        heap.VisibleCount() > heap.DirectVisibleCount();
    const UINT primaryVisFillCount = sparseVisibleInit
        ? heap.DirectVisibleCount()
        : ((heap.rawViewsBase_ != 0u && heap.rawViewsBase_ < heap.VisibleCount())
               ? heap.rawViewsBase_
               : heap.VisibleCount());
    const UINT maxCount = (std::max)(heap.LogicalCount(), primaryVisFillCount);
    D3D12_CPU_DESCRIPTOR_HANDLE sourceStart = heap.nullDescriptor_;
    UINT sourceSpan = seedCount;
    ComPtr<ID3D12DescriptorHeap> block;
    if (maxCount > seedCount) {
        const UINT blockCap =
            (heap.type_ == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) ? 2048u : 65536u;
        desc.NumDescriptors = (std::min)(blockCap, maxCount);
        const HRESULT hr = device_->CreateDescriptorHeap(&desc, IID_PPV_ARGS(block.GetAddressOf()));
        if (FAILED(hr)) {
            return hr;
        }
        const auto blockStart = block->GetCPUDescriptorHandleForHeapStart();
        const UINT initialCopy = (std::min)(seedCount, desc.NumDescriptors);
        device_->CopyDescriptorsSimple(initialCopy, blockStart, heap.nullDescriptor_, heap.type_);
        for (UINT initialized = initialCopy; initialized < desc.NumDescriptors;) {
            const UINT count = (std::min)(initialized, desc.NumDescriptors - initialized);
            device_->CopyDescriptorsSimple(
                count, {blockStart.ptr + SIZE_T{initialized} * increment}, blockStart, heap.type_);
            initialized += count;
        }
        sourceStart = blockStart;
        sourceSpan = desc.NumDescriptors;
    }
    const auto fillRange = [&](ID3D12DescriptorHeap* target, UINT startIdx, UINT size,
                               D3D12_CPU_DESCRIPTOR_HANDLE src, UINT srcSpan) {
        if (!target || size == 0u) {
            return;
        }
        const auto start = target->GetCPUDescriptorHandleForHeapStart();
        for (UINT offset = 0u; offset < size;) {
            const UINT count = (std::min)(srcSpan, size - offset);
            device_->CopyDescriptorsSimple(
                count, {start.ptr + SIZE_T{startIdx + offset} * increment}, src, heap.type_);
            offset += count;
        }
    };
    const auto initClampSlot = [&](ID3D12DescriptorHeap* target, UINT bankBase, UINT bankSize,
                                   UINT filledCount, D3D12_CPU_DESCRIPTOR_HANDLE src) {
        if (!target || bankSize == 0u) {
            return;
        }
        const auto start = target->GetCPUDescriptorHandleForHeapStart();
        const UINT tailSlot = bankBase + bankSize - 1u;
        if (tailSlot >= bankBase + filledCount) {
            device_->CopyDescriptorsSimple(
                1u, {start.ptr + SIZE_T{tailSlot} * increment}, src, heap.type_);
        }
        if (heap.translatedViewHeapLimit_ != 0u && heap.translatedViewHeapLimit_ < bankSize) {
            const UINT clampSlot = bankBase + heap.translatedViewHeapLimit_;
            if (clampSlot != tailSlot && clampSlot >= bankBase + filledCount) {
                device_->CopyDescriptorsSimple(
                    1u, {start.ptr + SIZE_T{clampSlot} * increment}, src, heap.type_);
            }
        }
    };
    fillRange(heap.staging_.Get(), 0u, heap.LogicalCount(), sourceStart, sourceSpan);
    const bool needRawTwins =
        (heap.type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) &&
        (heap.rawTwinStaging_ != nullptr || heap.rawViewsBase_ != 0u);
    if (!needRawTwins) {
        if (heap.visible_) {
            fillRange(heap.visible_.Get(), 0u, primaryVisFillCount, sourceStart, sourceSpan);
            if (sparseVisibleInit) {
                initClampSlot(heap.visible_.Get(), 0u, heap.VisibleCount(),
                              primaryVisFillCount, heap.nullDescriptor_);
            }
        }
        return S_OK;
    }
    {
        std::lock_guard lock(nullHeapMutex_);
        auto& rawSeed = nullRawHeaps_[heap.nodeMask_];
        if (!rawSeed) {
            D3D12_DESCRIPTOR_HEAP_DESC rawSeedDesc{};
            rawSeedDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            rawSeedDesc.NumDescriptors = kNullSrvBlockCount;
            rawSeedDesc.NodeMask = heap.nodeMask_;
            const HRESULT hr = device_->CreateDescriptorHeap(&rawSeedDesc, IID_PPV_ARGS(rawSeed.GetAddressOf()));
            if (FAILED(hr)) {
                return hr;
            }
            const auto cpu = rawSeed->GetCPUDescriptorHandleForHeapStart();
            const D3D12_SHADER_RESOURCE_VIEW_DESC nullRawSrv = MakeNullRawBufferSrvDesc();
            device_->CreateShaderResourceView(nullptr, &nullRawSrv, cpu);
            for (UINT filled = 1u; filled < kNullSrvBlockCount;) {
                const UINT copyCount = (std::min)(filled, kNullSrvBlockCount - filled);
                device_->CopyDescriptorsSimple(
                    copyCount, {cpu.ptr + SIZE_T{filled} * increment}, cpu,
                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                filled += copyCount;
            }
        }
        heap.nullRawHeap_ = rawSeed;
        heap.nullRawHeapCount_ = kNullSrvBlockCount;
        heap.nullRawDescriptor_ = rawSeed->GetCPUDescriptorHandleForHeapStart();
    }
    D3D12_CPU_DESCRIPTOR_HANDLE rawSourceStart = heap.nullRawDescriptor_;
    UINT rawSourceSpan = kNullSrvBlockCount;
    ComPtr<ID3D12DescriptorHeap> rawBlock;
    const UINT rawBankSize = (heap.rawViewsBase_ != 0u && heap.VisibleCount() > heap.rawViewsBase_)
        ? (heap.VisibleCount() - heap.rawViewsBase_)
        : 0u;
    const UINT rawVisFillCount = sparseVisibleInit
        ? (std::min)(heap.DirectVisibleCount(), rawBankSize)
        : rawBankSize;
    const UINT rawMaxCount = (std::max)(
        heap.rawTwinStaging_ ? heap.LogicalCount() : 0u,
        rawVisFillCount);
    if (rawMaxCount > kNullSrvBlockCount) {
        D3D12_DESCRIPTOR_HEAP_DESC rawBlockDesc{};
        rawBlockDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        rawBlockDesc.NumDescriptors = (std::min)(65536u, rawMaxCount);
        rawBlockDesc.NodeMask = heap.nodeMask_;
        const HRESULT hr = device_->CreateDescriptorHeap(&rawBlockDesc, IID_PPV_ARGS(rawBlock.GetAddressOf()));
        if (FAILED(hr)) {
            return hr;
        }
        const auto blockStart = rawBlock->GetCPUDescriptorHandleForHeapStart();
        const UINT initialCopy = (std::min)(kNullSrvBlockCount, rawBlockDesc.NumDescriptors);
        device_->CopyDescriptorsSimple(
            initialCopy, blockStart, heap.nullRawDescriptor_, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        for (UINT initialized = initialCopy; initialized < rawBlockDesc.NumDescriptors;) {
            const UINT count = (std::min)(initialized, rawBlockDesc.NumDescriptors - initialized);
            device_->CopyDescriptorsSimple(
                count, {blockStart.ptr + SIZE_T{initialized} * increment}, blockStart,
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            initialized += count;
        }
        rawSourceStart = blockStart;
        rawSourceSpan = rawBlockDesc.NumDescriptors;
    }
    if (heap.rawTwinStaging_) {
        fillRange(heap.rawTwinStaging_.Get(), 0u, heap.LogicalCount(), rawSourceStart, rawSourceSpan);
    }
    if (heap.visible_) {
        if (heap.rawViewsBase_ != 0u && heap.rawViewsBase_ < heap.VisibleCount()) {
            fillRange(heap.visible_.Get(), 0u, primaryVisFillCount, sourceStart, sourceSpan);
            if (sparseVisibleInit) {
                initClampSlot(heap.visible_.Get(), 0u, heap.rawViewsBase_,
                              primaryVisFillCount, heap.nullDescriptor_);
            }
            fillRange(heap.visible_.Get(), heap.rawViewsBase_, rawVisFillCount, rawSourceStart, rawSourceSpan);
            if (sparseVisibleInit) {
                initClampSlot(heap.visible_.Get(), heap.rawViewsBase_, rawBankSize,
                              rawVisFillCount, heap.nullRawDescriptor_);
            }
        } else {
            fillRange(heap.visible_.Get(), 0u, primaryVisFillCount, sourceStart, sourceSpan);
            if (sparseVisibleInit) {
                initClampSlot(heap.visible_.Get(), 0u, heap.VisibleCount(),
                              primaryVisFillCount, heap.nullDescriptor_);
            }
        }
    }
    return S_OK;
}

HRESULT ScarlettDescriptorBridge::CreateVisibleHeap(const D3D12_DESCRIPTOR_HEAP_DESC& desc, const HeapOptions& options, Heap& heap)
{
    UINT guaranteedLimit = D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE;
    if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        guaranteedLimit = D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_2;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS19 limits{};
    const bool reported = SUCCEEDED(device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS19,
                                                                  &limits, sizeof(limits)));
    const UINT limit = !reported ? 0u : desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER
        ? limits.MaxSamplerDescriptorHeapSize : limits.MaxViewDescriptorHeapSize;
    auto nativeDesc = desc;
    if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
        nativeDesc.NumDescriptors = guaranteedLimit;
    } else if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        const UINT rawBase = translatedRawViewsBase_.load(std::memory_order_acquire);
        const UINT cfgLimit = translatedViewHeapLimit_.load(std::memory_order_acquire);
        const UINT effLimit = (cfgLimit != 0u && cfgLimit < rawBase) ? cfgLimit : (rawBase - 1u);
        const UINT64 requiredCount = UINT64{rawBase} + UINT64{effLimit} + 1ull;
        if (rawBase != 0u && desc.NumDescriptors <= requiredCount) {
            if (requiredCount > UINT64{UINT_MAX} || (limit != 0u && requiredCount > limit)) {
                return E_INVALIDARG;
            }
            // The pack fixes both shader-visible ranges, including their clamp slots.
            // Title slots beyond this layout are stored in the logical staging heap.
            nativeDesc.NumDescriptors = static_cast<UINT>(requiredCount);
            const HRESULT rawHr =
                device_->CreateDescriptorHeap(&nativeDesc, IID_PPV_ARGS(heap.visible_.GetAddressOf()));
            if (SUCCEEDED(rawHr)) {
                heap.rawViewsBase_ = rawBase;
                heap.translatedViewHeapLimit_ = effLimit;
            }
            return rawHr;
        } else if (rawBase == 0u && cfgLimit != 0u) {
            // Without raw twins, size the visible heap to cfgLimit + 1 so medium
            // title heaps keep 100% direct slots plus a dedicated dynamic pool
            // and NULL clamp slot.
            const UINT maxCap = limit ? (std::min)(guaranteedLimit, limit) : guaranteedLimit;
            const UINT64 packedCount = UINT64{cfgLimit} + 1ull;
            if (packedCount <= UINT64{maxCap}) {
                auto packedDesc = desc;
                packedDesc.NumDescriptors = static_cast<UINT>(packedCount);
                const HRESULT packedHr =
                    device_->CreateDescriptorHeap(&packedDesc, IID_PPV_ARGS(heap.visible_.GetAddressOf()));
                if (SUCCEEDED(packedHr)) {
                    heap.translatedViewHeapLimit_ = cfgLimit;
                    return packedHr;
                }
            }
        }
        if (rawBase != 0u && heap.translatedViewHeapLimit_ == 0u) {
            // Large heap outside the dual-bank layout: keep the full
            // direct range instead of inheriting the bridge limit.
            heap.translatedViewHeapLimit_ = desc.NumDescriptors;
        }
    }
    HRESULT hr = limit && (nativeDesc.NumDescriptors > limit)
        ? E_INVALIDARG : device_->CreateDescriptorHeap(&nativeDesc, IID_PPV_ARGS(heap.visible_.GetAddressOf()));
    if (SUCCEEDED(hr)) {
        return hr;
    }
    if ((desc.NumDescriptors <= guaranteedLimit && nativeDesc.NumDescriptors <= guaranteedLimit) ||
        (hr != E_INVALIDARG && hr != DXGI_ERROR_UNSUPPORTED && hr != E_OUTOFMEMORY)) {
        return hr;
    }
    const UINT maxFallbackCap = limit ? (std::min)(guaranteedLimit, limit) : guaranteedLimit;
    const UINT prefix = (std::min)(options.visiblePrefixOnFailure, maxFallbackCap);
    if (prefix) {
        auto prefixDesc = desc;
        prefixDesc.NumDescriptors = prefix;
        heap.visible_.Reset();
        hr = device_->CreateDescriptorHeap(&prefixDesc, IID_PPV_ARGS(heap.visible_.GetAddressOf()));
        if (SUCCEEDED(hr)) {
            return hr;
        }
        if (hr != E_INVALIDARG && hr != DXGI_ERROR_UNSUPPORTED && hr != E_OUTOFMEMORY) {
            return hr;
        }
    }
    heap.visible_.Reset();
    return options.allowCpuOnlyFallback ? S_FALSE : hr;
}

} // namespace pc_compat
