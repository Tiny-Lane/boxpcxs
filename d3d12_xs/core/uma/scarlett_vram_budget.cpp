#include "../../scarlett_vram_budget.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace pc_compat {

namespace {

using physical_budget::ClampU64;
using physical_budget::PhysicalBackingConsumer;
using physical_budget::PhysicalBackingConsumerName;
using physical_budget::PhysicalMemoryAccount;
using physical_budget::PhysicalMemoryPlace;
using physical_budget::PhysicalMemoryPool;
using physical_budget::PhysicalMemorySnapshot;
using physical_budget::ResidencyPriorityForClass;
using physical_budget::ResidencyPriorityForPool;
using physical_budget::ResourceBudgetClass;
using physical_budget::ResourceClassBreakdown;
using physical_budget::SatAddU64;
using physical_budget::SatSubU64;

struct PrimaryInstanceStorage {
    std::mutex mutex;
    std::weak_ptr<ScarlettVramBudget> instance;
};

PrimaryInstanceStorage& PrimaryInstanceSlot() noexcept
{
    static PrimaryInstanceStorage storage;
    return storage;
}

UINT64 QueryHostTotalPhysicalMemoryBytes() noexcept
{
    static const UINT64 kTotalPhys = []() noexcept -> UINT64 {
        MEMORYSTATUSEX memStatus{};
        memStatus.dwLength = sizeof(memStatus);
        if (GlobalMemoryStatusEx(&memStatus) != 0 && memStatus.ullTotalPhys > 0ull) {
            return static_cast<UINT64>(memStatus.ullTotalPhys);
        }
        return 0ull;
    }();
    return kTotalPhys;
}

INT64 NowMs() noexcept
{
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

struct EnvU64Override {
    bool set = false;
    UINT64 bytes = 0ull;
};

EnvU64Override ParseEnvMiBOverride(const char* envName, UINT64 minMiB, UINT64 maxMiB) noexcept
{
    EnvU64Override out{};
    char buf[64]{};
    const DWORD len = GetEnvironmentVariableA(
        envName, buf, static_cast<DWORD>(sizeof(buf)));
    if (len == 0u || len >= sizeof(buf)) {
        return out;
    }
    const char* p = buf;
    while (*p == ' ' || *p == '\t') {
        ++p;
    }
    if (*p < '0' || *p > '9') {
        return out;
    }
    UINT64 value = 0ull;
    while (*p >= '0' && *p <= '9') {
        const UINT64 digit = static_cast<UINT64>(*p - '0');
        if (value > (UINT64_MAX - digit) / 10ull) {
            value = maxMiB;
            break;
        }
        value = value * 10ull + digit;
        ++p;
    }
    while (*p == ' ' || *p == '\t') {
        ++p;
    }
    if (*p != '\0') {
        return out;
    }
    if (value < minMiB) {
        value = minMiB;
    }
    if (value > maxMiB) {
        value = maxMiB;
    }
    out.set = true;
    out.bytes = value * ScarlettVramBudget::kMiB;
    return out;
}

UINT64 QueryEnvCardBudgetOverrideBytes() noexcept
{
    static const EnvU64Override kOverride =
        ParseEnvMiBOverride("PC_COMPAT_CARD_BUDGET_MB", 256ull, 1024ull * 1024ull);
    return kOverride.set ? kOverride.bytes : 0ull;
}

UINT64 QueryEnvTargetOverrideBytes() noexcept
{
    static const EnvU64Override kOverride =
        ParseEnvMiBOverride("PC_COMPAT_VRAM_TARGET_MB", 256ull, 1024ull * 1024ull);
    return kOverride.set ? kOverride.bytes : 0ull;
}

EnvU64Override QueryEnvKeptCacheLimitOverride() noexcept
{
    static const EnvU64Override kOverride =
        ParseEnvMiBOverride("PC_COMPAT_KEPT_MIPS_MB", 0ull, 1024ull * 1024ull);
    return kOverride;
}

// -1 = unset, 0 = force disabled, 1 = force enabled.
int8_t QueryEnvAliasShareOverride() noexcept
{
    static const int8_t kOverride = []() noexcept -> int8_t {
        char buf[16]{};
        const DWORD len = GetEnvironmentVariableA(
            "PC_COMPAT_ALIAS_SHARE", buf, static_cast<DWORD>(sizeof(buf)));
        if (len == 1u) {
            if (buf[0] == '1') {
                return 1;
            }
            if (buf[0] == '0') {
                return 0;
            }
        }
        return -1;
    }();
    return kOverride;
}

bool QueryEnvResidencyPriorityEnabled() noexcept
{
    static const bool kEnabled = []() noexcept -> bool {
        char buf[16]{};
        const DWORD len = GetEnvironmentVariableA(
            "PC_COMPAT_D3D12_RESIDENCY_PRIORITY", buf, static_cast<DWORD>(sizeof(buf)));
        if (len > 0u && len < sizeof(buf)) {
            if (buf[0] == '0' || buf[0] == 'f' || buf[0] == 'F' ||
                buf[0] == 'n' || buf[0] == 'N') {
                return false;
            }
        }
        return true;
    }();
    return kEnabled;
}

constexpr double BytesToMiB(UINT64 bytes) noexcept
{
    return static_cast<double>(bytes) / (1024.0 * 1024.0);
}

}  // namespace

// ---------------------------------------------------------------------------
// ScarlettVramBudget::TelemetrySnapshot
// ---------------------------------------------------------------------------

struct ScarlettVramBudget::TelemetrySnapshot {
    bool isUma = false;
    bool isCacheCoherentUma = false;
    UINT64 dedicatedBytes = 0ull;
    UINT64 sharedBytes = 0ull;
    bool dxgiLocalBudgetKnown = false;
    UINT64 dxgiLocalBudget = 0ull;
    UINT64 dxgiLocalUsage = 0ull;
    UINT64 liveSrvAtLocalPoll = 0ull;
    bool dxgiNonLocalBudgetKnown = false;
    UINT64 dxgiNonLocalBudget = 0ull;
    UINT64 dxgiNonLocalUsage = 0ull;
    UINT64 streamedHeapsAtLook = 0ull;
    PhysicalMemorySnapshot physical{};
    UINT64 liveUmaL1 = 0ull;
    UINT64 liveUmaL0 = 0ull;
    UINT64 liveLazyDeferredUma = 0ull;
    UINT64 liveSrvTexL1 = 0ull;
    UINT64 liveInternalL1 = 0ull;
    UINT64 liveGeometryCard = 0ull;
    UINT64 liveStagingL0 = 0ull;
    UINT64 liveInPlaceHeap = 0ull;
    UINT64 liveHwRtL1 = 0ull;
    UINT64 liveAliasPoolCard = 0ull;

    UINT64 TrackedCardTotal() const noexcept
    {
        return physical.TotalBytes(PhysicalMemoryPlace::Card);
    }

    UINT64 TrackedPcTotal() const noexcept
    {
        return physical.TotalBytes(PhysicalMemoryPlace::Pc);
    }

    UINT64 EstimatedLocalNonSrv() const noexcept
    {
        const UINT64 trackedTotal = isUma
            ? SatAddU64(TrackedCardTotal(), TrackedPcTotal())
            : TrackedCardTotal();
        const UINT64 trackedNonSrv = SatSubU64(trackedTotal, liveSrvTexL1);
        // Use SRV bytes from the same DXGI poll so a free between polls does not
        // reclassify released textures as permanent non-SRV usage.
        const UINT64 sampledNonSrv = SatSubU64(dxgiLocalUsage, liveSrvAtLocalPoll);
        return (std::max)(trackedNonSrv, sampledNonSrv);
    }
};

// ---------------------------------------------------------------------------
// Lifecycle and primary instance registry
// ---------------------------------------------------------------------------

ScarlettVramBudget::ScarlettVramBudget() noexcept
{
    try {
        account_ = std::make_shared<PhysicalMemoryAccount>();
    } catch (...) {
        account_.reset();
    }
}

ScarlettVramBudget::~ScarlettVramBudget() noexcept = default;

void ScarlettVramBudget::SetPrimaryInstance(
    const std::shared_ptr<ScarlettVramBudget>& budget) noexcept
{
    auto& slot = PrimaryInstanceSlot();
    std::lock_guard<std::mutex> lock(slot.mutex);
    slot.instance = budget;
}

std::shared_ptr<ScarlettVramBudget> ScarlettVramBudget::GetPrimaryInstance() noexcept
{
    auto& slot = PrimaryInstanceSlot();
    std::lock_guard<std::mutex> lock(slot.mutex);
    return slot.instance.lock();
}

// ---------------------------------------------------------------------------
// Initialization, frame boundary, overrides, and DXGI refresh
// ---------------------------------------------------------------------------

void ScarlettVramBudget::Initialize(const AdapterMemoryConfig& config)
{
    bool hasTelemetrySource = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        config_ = config;
        config_.isCacheCoherentUma = config.isUma && config.isCacheCoherentUma;
        dxgiLocalBudgetKnown_ = false;
        dxgiLocalBudgetBytes_ = 0ull;
        dxgiLocalUsageBytes_ = 0ull;
        liveSrvAtLocalPollBytes_ = 0ull;
        dxgiNonLocalBudgetKnown_ = false;
        dxgiNonLocalBudgetBytes_ = 0ull;
        dxgiNonLocalUsageBytes_ = 0ull;
        hasPolledDxgi_ = false;
        hasLooked_.store(false, std::memory_order_release);
        lastLookFrame_.store(currentFrameIndex_.load(std::memory_order_relaxed), std::memory_order_relaxed);
        streamedHeapsAtLookBytes_ = account_ ? account_->StreamedHeapTotalBytes() : 0ull;
        lastPollMs_.store(0, std::memory_order_relaxed);
        placedSinceLookBytes_.store(0ull, std::memory_order_relaxed);
        aliasShareDecision_.store(-1, std::memory_order_relaxed);
        lastReclaimMs_.store(-1, std::memory_order_relaxed);
        lastReclaimExcessBytes_.store(0ull, std::memory_order_relaxed);
        lastReclaimNoProgress_.store(false, std::memory_order_relaxed);
        lastPressureSampleMs_ = -1;
        wasOverTarget_ = false;
        wasOverBudget_ = false;
        looksOverBudgetCount_.store(0ull, std::memory_order_relaxed);
        overTargetMs_.store(0ull, std::memory_order_relaxed);
        overBudgetMs_.store(0ull, std::memory_order_relaxed);
        hasTelemetrySource = config_.memoryProvider.IsValid() || (config_.adapter3 != nullptr);
        canPollDxgi_.store(hasTelemetrySource, std::memory_order_release);
    }
    if (hasTelemetrySource) {
        RefreshMemoryInfo(true);
    }
}

void ScarlettVramBudget::BeginFrame(UINT64 frameIndex) noexcept
{
    currentFrameIndex_.store(frameIndex, std::memory_order_release);
}

bool ScarlettVramBudget::RefreshMemoryInfo(bool force)
{
    return RefreshMemoryInfoImpl(force);
}

void ScarlettVramBudget::SetCardBudgetOverrideBytes(UINT64 budgetBytes) noexcept
{
    cardBudgetOverrideBytes_.store(budgetBytes, std::memory_order_release);
    aliasShareDecision_.store(-1, std::memory_order_release);
}

void ScarlettVramBudget::SetTargetOverrideBytes(UINT64 targetBytes) noexcept
{
    targetOverrideBytes_.store(targetBytes, std::memory_order_release);
}

void ScarlettVramBudget::SetKeptCacheLimitOverrideBytes(UINT64 limitBytes) noexcept
{
    keptCacheLimitOverrideBytes_.store(limitBytes, std::memory_order_release);
}

void ScarlettVramBudget::SetMemoryInfoProvider(DxgiMemoryInfoProvider provider)
{
    bool hasTelemetrySource = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        config_.memoryProvider = provider;
        dxgiLocalBudgetKnown_ = false;
        dxgiLocalBudgetBytes_ = 0ull;
        dxgiLocalUsageBytes_ = 0ull;
        liveSrvAtLocalPollBytes_ = 0ull;
        dxgiNonLocalBudgetKnown_ = false;
        dxgiNonLocalBudgetBytes_ = 0ull;
        dxgiNonLocalUsageBytes_ = 0ull;
        hasPolledDxgi_ = false;
        hasLooked_.store(false, std::memory_order_release);
        streamedHeapsAtLookBytes_ = account_ ? account_->StreamedHeapTotalBytes() : 0ull;
        lastPollMs_.store(0, std::memory_order_relaxed);
        placedSinceLookBytes_.store(0ull, std::memory_order_release);
        aliasShareDecision_.store(-1, std::memory_order_release);
        hasTelemetrySource = config_.memoryProvider.IsValid() || (config_.adapter3 != nullptr);
        canPollDxgi_.store(hasTelemetrySource, std::memory_order_release);
    }
    if (hasTelemetrySource) {
        RefreshMemoryInfoImpl(true);
    }
}

// ---------------------------------------------------------------------------
// Unified Physical Budget & 4-Class Policy API (P1-M5)
// ---------------------------------------------------------------------------

CardBudgetFigures ScarlettVramBudget::QueryCardFigures(bool forceDxgiRefresh) const
{
    RefreshMemoryInfoImpl(forceDxgiRefresh);
    const TelemetrySnapshot snap = CaptureTelemetry();
    return BuildFiguresFromSnapshot(snap);
}

UINT64 ScarlettVramBudget::UnifiedTargetBytes(bool forceDxgiRefresh) const
{
    return QueryCardFigures(forceDxgiRefresh).TargetBytes();
}

UINT64 ScarlettVramBudget::UnifiedReserveBytes(bool forceDxgiRefresh) const
{
    return QueryCardFigures(forceDxgiRefresh).ReserveBytes();
}

UINT64 ScarlettVramBudget::EffectiveKeptLimitOverrideBytes() const noexcept
{
    const UINT64 runtimeOverride = keptCacheLimitOverrideBytes_.load(std::memory_order_acquire);
    if (runtimeOverride > 0ull) {
        return runtimeOverride;
    }
    const EnvU64Override envOverride = QueryEnvKeptCacheLimitOverride();
    return envOverride.set ? envOverride.bytes : 0ull;
}

UINT64 ScarlettVramBudget::ComputeKeptCacheLimitFromFigures(
    const CardBudgetFigures& fig) const noexcept
{
    if (!fig.valid) {
        return 0ull;
    }
    const UINT64 runtimeOverride = keptCacheLimitOverrideBytes_.load(std::memory_order_acquire);
    if (runtimeOverride > 0ull) {
        return runtimeOverride;
    }
    const EnvU64Override envOverride = QueryEnvKeptCacheLimitOverride();
    if (envOverride.set) {
        return envOverride.bytes;
    }
    return fig.KeptCacheLimitBytes();
}

UINT64 ScarlettVramBudget::ComputeKeptCacheLimitBytes(bool forceDxgiRefresh) const
{
    const CardBudgetFigures fig = QueryCardFigures(forceDxgiRefresh);
    return ComputeKeptCacheLimitFromFigures(fig);
}

CacheTrimDecision ScarlettVramBudget::ComputeKeptCacheTrimDecision(
    UINT64 currentKeptBytes,
    UINT64 currentStreamedFreeBytes,
    UINT64 goingBytes,
    bool forceDxgiRefresh) const
{
    const CardBudgetFigures fig = QueryCardFigures(forceDxgiRefresh);
    const UINT64 runtimeOverride = keptCacheLimitOverrideBytes_.load(std::memory_order_acquire);
    if (runtimeOverride == 0ull) {
        const EnvU64Override envOverride = QueryEnvKeptCacheLimitOverride();
        if (envOverride.set && envOverride.bytes == 0ull) {
            CacheTrimDecision d{};
            d.keptCapBytes = 0ull;
            d.excessOverCapBytes = currentKeptBytes;
            d.pressureAskBytes = fig.CacheReclaimAskBytes();
            d.totalDropBytes = currentKeptBytes;
            d.targetKeptBytes = 0ull;
            d.shouldTrimKept = (currentKeptBytes > 0ull);
            d.shouldReleaseEmptySubHeaps = fig.IsVramTight() || fig.IsOverTarget();
            return d;
        }
    }
    return ComputeCacheTrimFromFigures(
        fig,
        EffectiveKeptLimitOverrideBytes(),
        currentKeptBytes,
        currentStreamedFreeBytes,
        goingBytes);
}

bool ScarlettVramBudget::MayGrowStreamedHeaps(UINT64 upcomingHeapBytes) const
{
    RefreshMemoryInfoImpl(false);
    const TelemetrySnapshot snap = CaptureTelemetry();
    const CardBudgetFigures fig = BuildFiguresFromSnapshot(snap);
    if (!fig.valid) {
        return true;
    }
    const UINT64 currentStreamedHeaps = snap.physical.streamedHeapTotalBytes;
    const UINT64 grownSinceLook = SatSubU64(currentStreamedHeaps, snap.streamedHeapsAtLook);
    return SatAddU64(SatAddU64(fig.usedBytes, grownSinceLook), upcomingHeapBytes) <=
           fig.TargetBytes();
}

bool ScarlettVramBudget::MayPlaceInL1(UINT64 bytes) const
{
    const CardBudgetFigures fig = QueryCardFigures(false);
    if (!fig.valid) {
        return true;
    }
    const UINT64 limit = fig.PlaceableL1LimitBytes();
    UINT64 cur = placedSinceLookBytes_.load(std::memory_order_relaxed);
    for (;;) {
        const UINT64 projected = SatAddU64(SatAddU64(fig.usedBytes, cur), bytes);
        if (projected > limit) {
            return false;
        }
        const UINT64 next = SatAddU64(cur, bytes);
        if (placedSinceLookBytes_.compare_exchange_weak(
                cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return true;
        }
    }
}

bool ScarlettVramBudget::CanPlaceInL1Peek(UINT64 bytes) const
{
    const CardBudgetFigures fig = QueryCardFigures(false);
    if (!fig.valid) {
        return true;
    }
    const UINT64 placedSince = placedSinceLookBytes_.load(std::memory_order_acquire);
    return SatAddU64(SatAddU64(fig.usedBytes, placedSince), bytes) <= fig.PlaceableL1LimitBytes();
}

bool ScarlettVramBudget::MayAllocatePool(PhysicalMemoryPool pool, UINT64 bytes) const
{
    switch (ClassifyPoolBudgetClass(pool)) {
    case ResourceBudgetClass::Required:
    case ResourceBudgetClass::TitleDemand:
        // Required is NEVER refused; TitleDemand is bounded by title streaming
        // with ZERO forced eviction or allocation refusal.
        return true;
    case ResourceBudgetClass::Placeable:
        return MayPlaceInL1(bytes);
    case ResourceBudgetClass::Cache:
        return MayGrowStreamedHeaps(bytes);
    default:
        return true;
    }
}

bool ScarlettVramBudget::ShouldShareAliasPool() const
{
    const int8_t envOvr = QueryEnvAliasShareOverride();
    if (envOvr >= 0) {
        return envOvr != 0;
    }
    const int8_t latched = aliasShareDecision_.load(std::memory_order_acquire);
    if (latched >= 0) {
        return latched != 0;
    }
    const CardBudgetFigures fig = QueryCardFigures(false);
    if (!fig.valid) {
        return false;
    }
    const int8_t computed = (fig.budgetBytes < CardBudgetFigures::kAliasShareUnderBytes) ? 1 : 0;
    int8_t expected = -1;
    if (aliasShareDecision_.compare_exchange_strong(
            expected, computed, std::memory_order_acq_rel, std::memory_order_acquire)) {
        return computed != 0;
    }
    return expected != 0;
}

// ---------------------------------------------------------------------------
// Single True-Physical Accounting & COM Lease Tagging
// ---------------------------------------------------------------------------

HRESULT ScarlettVramBudget::TagCommittedResource(
    ID3D12Device* device,
    ID3D12Resource* resource,
    const D3D12_HEAP_PROPERTIES& heapProps,
    PhysicalMemoryPool pool,
    UINT64 knownBytes,
    PhysicalBackingConsumer consumer) const noexcept
{
    const HRESULT hr = PhysicalAllocationLeaseTag::TagCommittedResource(
        account_, device, resource, heapProps, pool, knownBytes, consumer);
    if (SUCCEEDED(hr) && resource != nullptr &&
        ClassifyHeapPlace(heapProps) == PhysicalMemoryPlace::Card) {
        (void)ApplyResidencyPriority(device, resource, pool);
    }
    return hr;
}

HRESULT ScarlettVramBudget::TagCommittedResource(
    ID3D12Device* device,
    ID3D12Resource* resource,
    PhysicalMemoryPool pool,
    UINT64 knownBytes,
    PhysicalBackingConsumer consumer) const noexcept
{
    if (!resource) {
        return E_INVALIDARG;
    }
    D3D12_HEAP_PROPERTIES props{};
    const HRESULT propHr = resource->GetHeapProperties(&props, nullptr);
    if (FAILED(propHr)) {
        return propHr;
    }
    return TagCommittedResource(device, resource, props, pool, knownBytes, consumer);
}

HRESULT ScarlettVramBudget::TagWholeHeap(
    ID3D12Heap* heap,
    PhysicalMemoryPool pool,
    PhysicalBackingConsumer consumer) const noexcept
{
    const HRESULT hr = PhysicalAllocationLeaseTag::TagWholeHeap(account_, heap, pool, consumer);
    if (SUCCEEDED(hr) && heap != nullptr &&
        ClassifyHeapPlace(heap->GetDesc().Properties) == PhysicalMemoryPlace::Card) {
        (void)ApplyResidencyPriority(heap, pool);
    }
    return hr;
}

HRESULT ScarlettVramBudget::TagSubHeap(
    ID3D12Heap* heap,
    PhysicalMemoryPlace place,
    UINT64 knownBytes,
    PhysicalBackingConsumer consumer) const noexcept
{
    const HRESULT hr = PhysicalAllocationLeaseTag::TagSubHeap(
        account_, heap, place, knownBytes, consumer);
    if (SUCCEEDED(hr) && heap != nullptr && place == PhysicalMemoryPlace::Card) {
        (void)ApplyResidencyPriority(heap, ResourceBudgetClass::TitleDemand);
    }
    return hr;
}

HRESULT ScarlettVramBudget::TagStreamedSubHeap(
    ID3D12Heap* heap,
    UINT64 knownBytes,
    PhysicalBackingConsumer consumer) const noexcept
{
    const HRESULT hr = PhysicalAllocationLeaseTag::TagStreamedSubHeap(
        account_, heap, knownBytes, consumer);
    if (SUCCEEDED(hr) && heap != nullptr) {
        (void)ApplyResidencyPriority(heap, ResourceBudgetClass::TitleDemand);
    }
    return hr;
}

HRESULT ScarlettVramBudget::TagPrimaryCommittedResource(
    ID3D12Device* device,
    ID3D12Resource* resource,
    const D3D12_HEAP_PROPERTIES& heapProps,
    PhysicalMemoryPool pool,
    PhysicalBackingConsumer consumer,
    UINT64 knownBytes) noexcept
{
    const auto primary = GetPrimaryInstance();
    if (!primary) {
        return S_FALSE;
    }
    return primary->TagCommittedResource(device, resource, heapProps, pool, knownBytes, consumer);
}

HRESULT ScarlettVramBudget::TagPrimaryWholeHeap(
    ID3D12Heap* heap,
    PhysicalMemoryPool pool,
    PhysicalBackingConsumer consumer) noexcept
{
    const auto primary = GetPrimaryInstance();
    if (!primary) {
        return S_FALSE;
    }
    return primary->TagWholeHeap(heap, pool, consumer);
}

HRESULT ScarlettVramBudget::TagPrimarySubHeap(
    ID3D12Heap* heap,
    PhysicalMemoryPlace place,
    UINT64 knownBytes,
    PhysicalBackingConsumer consumer,
    ResourceBudgetClass residencyClass) noexcept
{
    const auto primary = GetPrimaryInstance();
    if (!primary) {
        return S_FALSE;
    }
    const HRESULT hr = PhysicalAllocationLeaseTag::TagSubHeap(
        primary->account_, heap, place, knownBytes, consumer);
    if (SUCCEEDED(hr) && heap != nullptr && place == PhysicalMemoryPlace::Card) {
        (void)primary->ApplyResidencyPriority(heap, residencyClass);
    }
    return hr;
}

bool ScarlettVramBudget::IsResidencyPriorityEnvEnabled() noexcept
{
    return QueryEnvResidencyPriorityEnabled();
}

void ScarlettVramBudget::SetResidencyPriorityOverride(int8_t mode) noexcept
{
    const int8_t clamped = (mode < 0) ? static_cast<int8_t>(-1)
                         : ((mode == 0) ? static_cast<int8_t>(0) : static_cast<int8_t>(1));
    residencyPriorityOverride_.store(clamped, std::memory_order_release);
}

bool ScarlettVramBudget::IsResidencyPriorityActive() const noexcept
{
    const int8_t ovr = residencyPriorityOverride_.load(std::memory_order_acquire);
    if (ovr >= 0) {
        return ovr != 0;
    }
    return QueryEnvResidencyPriorityEnabled();
}

HRESULT ScarlettVramBudget::ApplyResidencyPriority(
    ID3D12Device* device,
    ID3D12Pageable* pageable,
    ResourceBudgetClass cls) const noexcept
{
    if (!IsResidencyPriorityActive()) {
        return S_FALSE;
    }
    if (!pageable) {
        return E_INVALIDARG;
    }
    Microsoft::WRL::ComPtr<ID3D12Device1> dev1;
    HRESULT qiHr = E_NOINTERFACE;
    if (device != nullptr) {
        qiHr = device->QueryInterface(IID_PPV_ARGS(dev1.GetAddressOf()));
    }
    if (FAILED(qiHr) || !dev1) {
        qiHr = pageable->GetDevice(IID_PPV_ARGS(dev1.GetAddressOf()));
    }
    if (FAILED(qiHr) || !dev1) {
        return S_FALSE;
    }
    const D3D12_RESIDENCY_PRIORITY priority = ResidencyPriorityForClass(cls);
    const HRESULT hr = dev1->SetResidencyPriority(1u, &pageable, &priority);
    if (SUCCEEDED(hr)) {
        residencyPriorityApplied_.fetch_add(1ull, std::memory_order_relaxed);
    } else {
        residencyPriorityFailed_.fetch_add(1ull, std::memory_order_relaxed);
    }
    return hr;
}

HRESULT ScarlettVramBudget::ApplyResidencyPriority(
    ID3D12Device* device,
    ID3D12Pageable* pageable,
    PhysicalMemoryPool pool) const noexcept
{
    return ApplyResidencyPriority(device, pageable, ClassifyPoolBudgetClass(pool));
}

HRESULT ScarlettVramBudget::ApplyResidencyPriority(
    ID3D12Pageable* pageable,
    ResourceBudgetClass cls) const noexcept
{
    return ApplyResidencyPriority(nullptr, pageable, cls);
}

HRESULT ScarlettVramBudget::ApplyResidencyPriority(
    ID3D12Pageable* pageable,
    PhysicalMemoryPool pool) const noexcept
{
    return ApplyResidencyPriority(nullptr, pageable, ClassifyPoolBudgetClass(pool));
}

void ScarlettVramBudget::RecordConsumerAlloc(
    PhysicalBackingConsumer consumer,
    PhysicalMemoryPlace place,
    UINT64 bytes) noexcept
{
    if (account_ && bytes > 0ull) {
        account_->AddConsumerBytes(consumer, place, bytes);
    }
}

void ScarlettVramBudget::RecordConsumerFree(
    PhysicalBackingConsumer consumer,
    PhysicalMemoryPlace place,
    UINT64 bytes) noexcept
{
    if (account_ && bytes > 0ull) {
        account_->SubConsumerBytes(consumer, place, bytes);
    }
}

void ScarlettVramBudget::RecordSubHeapPieceAlloc(
    PhysicalMemoryPool pool,
    PhysicalMemoryPlace place,
    UINT64 bytes) noexcept
{
    if (account_) {
        account_->RecordSubHeapPieceAlloc(pool, place, bytes);
    }
}

void ScarlettVramBudget::RecordSubHeapPieceFree(
    PhysicalMemoryPool pool,
    PhysicalMemoryPlace place,
    UINT64 bytes) noexcept
{
    if (account_) {
        account_->RecordSubHeapPieceFree(pool, place, bytes);
    }
}

void ScarlettVramBudget::SetKeptCacheBytes(UINT64 bytes) noexcept
{
    if (account_) {
        account_->SetKeptCacheBytes(bytes);
    }
}

void ScarlettVramBudget::RecordKeptCacheDropped(UINT64 count, UINT64 bytes) noexcept
{
    if (count > 0ull) {
        keptDroppedCount_.fetch_add(count, std::memory_order_relaxed);
    }
    if (bytes > 0ull) {
        keptDroppedBytes_.fetch_add(bytes, std::memory_order_relaxed);
    }
}

void ScarlettVramBudget::RecordStreamedPlacement(
    bool small4k,
    UINT64 savedBytes,
    bool pastTarget,
    bool ownHeap) noexcept
{
    streamedPlacedCount_.fetch_add(1ull, std::memory_order_relaxed);
    if (small4k) {
        streamedPlacedSmall4kCount_.fetch_add(1ull, std::memory_order_relaxed);
        if (savedBytes > 0ull) {
            streamedPlacedSmallSavedBytes_.fetch_add(savedBytes, std::memory_order_relaxed);
        }
    }
    if (pastTarget) {
        streamedPastTargetCount_.fetch_add(1ull, std::memory_order_relaxed);
    }
    if (ownHeap) {
        streamedOwnHeapCount_.fetch_add(1ull, std::memory_order_relaxed);
    }
}

PhysicalMemorySnapshot ScarlettVramBudget::SnapshotPhysicalAccount() const noexcept
{
    return account_ ? account_->Snapshot() : PhysicalMemorySnapshot{};
}

BudgetEventCounters ScarlettVramBudget::SnapshotEventCounters(bool reset) const noexcept
{
    const auto readOrSwap = [reset](std::atomic<UINT64>& c) noexcept -> UINT64 {
        return reset ? c.exchange(0ull, std::memory_order_relaxed)
                     : c.load(std::memory_order_relaxed);
    };
    BudgetEventCounters out{};
    out.looks = readOrSwap(looksCount_);
    out.looksOverTarget = readOrSwap(looksOverTargetCount_);
    out.looksOverBudget = readOrSwap(looksOverBudgetCount_);
    out.overTargetMs = readOrSwap(overTargetMs_);
    out.overBudgetMs = readOrSwap(overBudgetMs_);
    out.keptDroppedCount = readOrSwap(keptDroppedCount_);
    out.keptDroppedBytes = readOrSwap(keptDroppedBytes_);
    out.streamedPastTarget = readOrSwap(streamedPastTargetCount_);
    out.streamedOwnHeap = readOrSwap(streamedOwnHeapCount_);
    out.streamedPlaced = readOrSwap(streamedPlacedCount_);
    out.streamedPlacedSmall4k = readOrSwap(streamedPlacedSmall4kCount_);
    out.streamedPlacedSmallSavedBytes = readOrSwap(streamedPlacedSmallSavedBytes_);
    out.residencyPriorityApplied = readOrSwap(residencyPriorityApplied_);
    out.residencyPriorityFailed = readOrSwap(residencyPriorityFailed_);
    return out;
}

bool ScarlettVramBudget::FormatTelemetrySummary(
    char* outBuf,
    size_t outBufBytes,
    bool resetCounters) const noexcept
{
    if (!outBuf || outBufBytes == 0u) {
        return false;
    }
    RefreshMemoryInfoImpl(false);
    const TelemetrySnapshot snap = CaptureTelemetry();
    const CardBudgetFigures fig = BuildFiguresFromSnapshot(snap);
    const BudgetEventCounters ev = SnapshotEventCounters(resetCounters);
    const ResourceClassBreakdown cls = snap.physical.ComputeCardClassBreakdown(fig.usedBytes);

    const UINT64 target = fig.TargetBytes();
    const UINT64 reserve = fig.ReserveBytes();
    const UINT64 keptCap = ComputeKeptCacheLimitFromFigures(fig);
    const bool over = fig.valid && fig.usedBytes > target;
    const UINT64 delta = over ? SatSubU64(fig.usedBytes, target) : SatSubU64(target, fig.usedBytes);

    const auto& p = snap.physical;
    const UINT64 cardTotal = p.TotalBytes(PhysicalMemoryPlace::Card);
    const UINT64 pcTotal = p.TotalBytes(PhysicalMemoryPlace::Pc);
    const UINT64 cardFree = p.subHeapFreeBytes[static_cast<size_t>(PhysicalMemoryPlace::Card)];
    const UINT64 pcFree = p.subHeapFreeBytes[static_cast<size_t>(PhysicalMemoryPlace::Pc)];

    const int n = std::snprintf(
        outBuf, outBufBytes,
        "[pc_compat][vram_budget_telemetry] "
        "dxgiLocal=%.1f/%.1fMB target=%.1fMB(%s%.1fMB) resv=%.1fMB "
        "dxgiNonLocal=%.1f/%.1fMB "
        "cls(cache=%.1f place=%.1f demand=%.1f req=%.1f unattr=%.1f) "
        "card=%.1fMB(free=%.1f strm=%.1f tex=%.1f alias=%.1f geo=%.1f rt=%.1f cp=%.1f bind=%.1f fed=%.1f up=%.1f) "
        "pc=%.1fMB(free=%.1f cp=%.1f up=%.1f rb=%.1f bind=%.1f fed=%.1f) "
        "kept=%.1f/%.1fMB drop=%llu/%.1fMB looksOver=%llu/%llu",
        BytesToMiB(fig.usedBytes),
        BytesToMiB(fig.budgetBytes),
        BytesToMiB(target),
        over ? "+" : "-",
        BytesToMiB(delta),
        BytesToMiB(reserve),
        BytesToMiB(fig.nonLocalUsedBytes),
        BytesToMiB(fig.nonLocalBudgetBytes),
        BytesToMiB(cls.cacheBytes),
        BytesToMiB(cls.placeableBytes),
        BytesToMiB(cls.titleDemandBytes),
        BytesToMiB(cls.requiredBytes),
        BytesToMiB(cls.unattributedCardBytes),
        BytesToMiB(cardTotal),
        BytesToMiB(cardFree),
        BytesToMiB(p.PoolBytes(PhysicalMemoryPool::Streamed, PhysicalMemoryPlace::Card)),
        BytesToMiB(p.PoolBytes(PhysicalMemoryPool::Textures, PhysicalMemoryPlace::Card)),
        BytesToMiB(p.PoolBytes(PhysicalMemoryPool::AliasPool, PhysicalMemoryPlace::Card)),
        BytesToMiB(p.PoolBytes(PhysicalMemoryPool::Geometry, PhysicalMemoryPlace::Card)),
        BytesToMiB(p.PoolBytes(PhysicalMemoryPool::RayTracing, PhysicalMemoryPlace::Card)),
        BytesToMiB(p.PoolBytes(PhysicalMemoryPool::Copies, PhysicalMemoryPlace::Card)),
        BytesToMiB(p.PoolBytes(PhysicalMemoryPool::Bind, PhysicalMemoryPlace::Card)),
        BytesToMiB(p.PoolBytes(PhysicalMemoryPool::FedHeap, PhysicalMemoryPlace::Card)),
        BytesToMiB(p.PoolBytes(PhysicalMemoryPool::Upload, PhysicalMemoryPlace::Card)),
        BytesToMiB(pcTotal),
        BytesToMiB(pcFree),
        BytesToMiB(p.PoolBytes(PhysicalMemoryPool::Copies, PhysicalMemoryPlace::Pc)),
        BytesToMiB(p.PoolBytes(PhysicalMemoryPool::Upload, PhysicalMemoryPlace::Pc)),
        BytesToMiB(p.PoolBytes(PhysicalMemoryPool::ReadBack, PhysicalMemoryPlace::Pc)),
        BytesToMiB(p.PoolBytes(PhysicalMemoryPool::Bind, PhysicalMemoryPlace::Pc)),
        BytesToMiB(p.PoolBytes(PhysicalMemoryPool::FedHeap, PhysicalMemoryPlace::Pc)),
        BytesToMiB(p.keptCacheBytes),
        BytesToMiB(keptCap),
        static_cast<unsigned long long>(ev.keptDroppedCount),
        BytesToMiB(ev.keptDroppedBytes),
        static_cast<unsigned long long>(ev.looksOverTarget),
        static_cast<unsigned long long>(ev.looks));
    if (n < 0 || static_cast<size_t>(n) >= outBufBytes) {
        outBuf[outBufBytes - 1u] = '\0';
        return false;
    }
    size_t used = static_cast<size_t>(n);
    const auto appendLiteral = [&](const char* lit) noexcept -> bool {
        if (!lit || used >= outBufBytes) {
            return false;
        }
        const size_t len = std::strlen(lit);
        if (used + len >= outBufBytes) {
            outBuf[outBufBytes - 1u] = '\0';
            return false;
        }
        std::memcpy(outBuf + used, lit, len + 1u);
        used += len;
        return true;
    };
    const auto appendFmt = [&](const char* fmt, auto&&... args) noexcept -> bool {
        if (used >= outBufBytes) {
            return false;
        }
        const int extra = std::snprintf(outBuf + used, outBufBytes - used, fmt, args...);
        if (extra < 0 || used + static_cast<size_t>(extra) >= outBufBytes) {
            outBuf[outBufBytes - 1u] = '\0';
            return false;
        }
        used += static_cast<size_t>(extra);
        return true;
    };
    if (ev.overTargetMs > 0ull || ev.overBudgetMs > 0ull || ev.looksOverBudget > 0ull) {
        if (!appendFmt(
                " overMs=%llu/%llu overBdg=%llu",
                static_cast<unsigned long long>(ev.overTargetMs),
                static_cast<unsigned long long>(ev.overBudgetMs),
                static_cast<unsigned long long>(ev.looksOverBudget))) {
            return false;
        }
    }
    if (ev.residencyPriorityApplied > 0ull || ev.residencyPriorityFailed > 0ull) {
        if (!appendFmt(
                " resPri=%llu/%llu",
                static_cast<unsigned long long>(ev.residencyPriorityApplied),
                static_cast<unsigned long long>(ev.residencyPriorityFailed))) {
            return false;
        }
    }
    bool anyConsumer = false;
    for (size_t c = 1u; c < physical_budget::kPhysicalConsumerCount; ++c) {
        const auto consumer = static_cast<PhysicalBackingConsumer>(c);
        const UINT64 totalConsumer = SatAddU64(
            p.ConsumerBytes(consumer, PhysicalMemoryPlace::Card),
            p.ConsumerBytes(consumer, PhysicalMemoryPlace::Pc));
        if (totalConsumer == 0ull) {
            continue;
        }
        if (!anyConsumer) {
            if (!appendLiteral(" own(")) {
                return false;
            }
            anyConsumer = true;
        } else {
            if (!appendLiteral(" ")) {
                return false;
            }
        }
        if (!appendFmt("%s=%.1f", PhysicalBackingConsumerName(consumer), BytesToMiB(totalConsumer))) {
            return false;
        }
    }
    if (anyConsumer && !appendLiteral(")")) {
        return false;
    }
    if (p.untaggedObjects > 0ull) {
        if (!appendFmt(" untag=%llu", static_cast<unsigned long long>(p.untaggedObjects))) {
            return false;
        }
    }
    return true;
}

std::string ScarlettVramBudget::FormatTelemetrySummary(bool resetCounters) const
{
    char buf[1536]{};
    (void)FormatTelemetrySummary(buf, sizeof(buf), resetCounters);
    return std::string(buf);
}

// ---------------------------------------------------------------------------
// Unified-target dynamic policy helpers
// ---------------------------------------------------------------------------

UINT64 ScarlettVramBudget::ComputeDynamicSrvTextureCapBytes(bool forceDxgiRefresh) const
{
    RefreshMemoryInfoImpl(forceDxgiRefresh);
    const TelemetrySnapshot snap = CaptureTelemetry();
    const CardBudgetFigures fig = BuildFiguresFromSnapshot(snap);
    return ComputeSrvCapFromSnapshot(snap, fig, 0ull);
}

bool ScarlettVramBudget::IsL1UnderPressure() const
{
    RefreshMemoryInfoImpl(false);
    const TelemetrySnapshot snap = CaptureTelemetry();
    const CardBudgetFigures fig = BuildFiguresFromSnapshot(snap);
    return fig.IsOverTarget();
}

bool ScarlettVramBudget::HasLocalUploadRoom(UINT64 allocationBytes) const
{
    RefreshMemoryInfoImpl(false);
    const TelemetrySnapshot snap = CaptureTelemetry();
    if (snap.isUma) {
        return false;
    }
    const CardBudgetFigures fig = BuildFiguresFromSnapshot(snap);
    if (!fig.valid) {
        return true;
    }
    const UINT64 placedSince = placedSinceLookBytes_.load(std::memory_order_acquire);
    return SatAddU64(SatAddU64(fig.usedBytes, placedSince), allocationBytes) <=
           fig.PlaceableL1LimitBytes();
}

ScarlettVramBudget::DynamicBudgetThresholds ScarlettVramBudget::ComputeDynamicBudgetThresholds(
    UINT64 barSlabBytes,
    UINT64 hostPhysicalRamBytes,
    bool forceDxgiRefresh) const
{
    RefreshMemoryInfoImpl(forceDxgiRefresh);
    const TelemetrySnapshot snap = CaptureTelemetry();
    const CardBudgetFigures fig = BuildFiguresFromSnapshot(snap);
    return ComputeDynamicBudgetThresholdsFromSnapshot(snap, fig, barSlabBytes, hostPhysicalRamBytes);
}

bool ScarlettVramBudget::IsSrvCacheUnderPressure() const
{
    RefreshMemoryInfoImpl(false);
    const TelemetrySnapshot snap = CaptureTelemetry();
    const CardBudgetFigures fig = BuildFiguresFromSnapshot(snap);
    return fig.IsVramTight();
}

bool ScarlettVramBudget::IsNonLocalUnderPressure(UINT64 upcomingL0Bytes) const
{
    RefreshMemoryInfoImpl(false);
    const TelemetrySnapshot snap = CaptureTelemetry();
    const CardBudgetFigures fig = BuildFiguresFromSnapshot(snap);
    return IsL0UnderPressureFromSnapshot(snap, fig, upcomingL0Bytes);
}

ScarlettVramBudget::SmoothColdTrimPlan ScarlettVramBudget::ComputeSmoothColdTrimPlan(
    bool forceDxgiRefresh) const
{
    RefreshMemoryInfoImpl(forceDxgiRefresh);
    const TelemetrySnapshot snap = CaptureTelemetry();
    const CardBudgetFigures fig = BuildFiguresFromSnapshot(snap);

    SmoothColdTrimPlan plan{};
    plan.pressurePercent = ComputeLocalPressurePercentFromSnapshot(snap, fig);
    if (fig.valid && fig.budgetBytes > 0ull) {
        const UINT64 usageKiB = fig.usedBytes / kKiB;
        const UINT64 budgetKiB = (std::max)(1ull, fig.budgetBytes / kKiB);
        plan.actualLocalPercent = (usageKiB >= budgetKiB)
            ? 100ull
            : ((usageKiB * 100ull) / budgetKiB);
    } else {
        plan.actualLocalPercent = plan.pressurePercent;
    }
    plan.nonLocalPressurePercent = ComputeNonLocalPressurePercentFromSnapshot(snap);
    plan.nonLocalSpillActive =
        !snap.isUma && plan.nonLocalPressurePercent >= kDxgiNonLocalPressurePercent;

    // Class 1 (Cache) ONLY: kept unreferenced mip/texture caches + excess empty heaps.
    // ZERO forced eviction of live TitleDemand/Placeable/Required resources.
    plan.cacheTrim = ComputeCacheTrimFromFigures(
        fig,
        EffectiveKeptLimitOverrideBytes(),
        snap.physical.keptCacheBytes,
        snap.physical.streamedHeapFreeBytes,
        0ull);
    if (plan.cacheTrim.shouldTrimKept) {
        plan.shouldTrimColdSrv = true;
        plan.shouldDrainRetired = true;
        plan.maxTrimStepBytes = plan.cacheTrim.totalDropBytes;
        plan.targetSrvTexBytes = SatSubU64(snap.liveSrvTexL1, plan.cacheTrim.totalDropBytes);
    } else if (plan.cacheTrim.shouldReleaseEmptySubHeaps) {
        plan.shouldDrainRetired = true;
    }

    const bool l0Press = IsL0UnderPressureFromSnapshot(snap, fig, 0ull);
    const UINT64 dynStagingTrimThreshold = ComputeDynamicStagingTrimThresholdFromSnapshot(snap, fig);
    const UINT64 dynStagingTrimTarget = ComputeDynamicStagingTrimTargetFromSnapshot(snap, fig);
    if (snap.liveStagingL0 >= dynStagingTrimThreshold ||
        ((l0Press || plan.nonLocalSpillActive) && snap.liveStagingL0 > dynStagingTrimTarget)) {
        plan.shouldTrimIdleStaging = true;
        plan.shouldDrainRetired = true;
        plan.targetStagingBufferBytes = dynStagingTrimTarget;
    }
    return plan;
}

// ---------------------------------------------------------------------------
// Legacy pool-accounting adapters (single source of truth in account_)
// ---------------------------------------------------------------------------

void ScarlettVramBudget::RecordUmaAlloc(UINT64 bytes, bool isL1) noexcept
{
    if (bytes == 0ull || !account_) {
        return;
    }
    if (isL1) {
        account_->AddPoolBytes(PhysicalMemoryPool::Textures, PhysicalMemoryPlace::Card, bytes);
    } else {
        account_->AddPoolBytes(PhysicalMemoryPool::Copies, PhysicalMemoryPlace::Pc, bytes);
    }
}

void ScarlettVramBudget::RecordUmaFree(UINT64 bytes, bool isL1) noexcept
{
    if (bytes == 0ull || !account_) {
        return;
    }
    if (isL1) {
        account_->SubPoolBytes(PhysicalMemoryPool::Textures, PhysicalMemoryPlace::Card, bytes);
    } else {
        account_->SubPoolBytes(PhysicalMemoryPool::Copies, PhysicalMemoryPlace::Pc, bytes);
    }
}

void ScarlettVramBudget::RecordLazyUmaAlloc(uint64_t bytes) noexcept
{
    if (bytes == 0u) {
        return;
    }
    AtomicSatAddSub(liveLazyDeferredUmaBytes_, bytes);
}

void ScarlettVramBudget::RecordLazyUmaFree(uint64_t bytes) noexcept
{
    if (bytes == 0u) {
        return;
    }
    AtomicSatSubSub(liveLazyDeferredUmaBytes_, bytes);
}

// Logical resident SRV texture bytes (Pool::Streamed/Card). Distinct from
// TagStreamedSubHeap physical heap leases (streamedHeapTotal_); Snapshot()
// reconciles streamedHeapFreeBytes without double-counting placed textures.
void ScarlettVramBudget::RecordSrvTextureAlloc(uint64_t bytes) noexcept
{
    if (bytes == 0u || !account_) {
        return;
    }
    account_->AddPoolBytes(
        PhysicalMemoryPool::Streamed, PhysicalMemoryPlace::Card, static_cast<UINT64>(bytes));
}

void ScarlettVramBudget::RecordSrvTextureFree(uint64_t bytes) noexcept
{
    if (bytes == 0u || !account_) {
        return;
    }
    account_->SubPoolBytes(
        PhysicalMemoryPool::Streamed, PhysicalMemoryPlace::Card, static_cast<UINT64>(bytes));
}

void ScarlettVramBudget::RecordInternalL1Alloc(uint64_t bytes) noexcept
{
    if (bytes == 0u || !account_) {
        return;
    }
    account_->AddPoolBytes(
        PhysicalMemoryPool::Bind, PhysicalMemoryPlace::Card, static_cast<UINT64>(bytes));
}

void ScarlettVramBudget::RecordInternalL1Free(uint64_t bytes) noexcept
{
    if (bytes == 0u || !account_) {
        return;
    }
    account_->SubPoolBytes(
        PhysicalMemoryPool::Bind, PhysicalMemoryPlace::Card, static_cast<UINT64>(bytes));
}

void ScarlettVramBudget::RecordStagingAlloc(UINT64 bytes) noexcept
{
    if (bytes == 0ull || !account_) {
        return;
    }
    account_->AddPoolBytes(PhysicalMemoryPool::Upload, PhysicalMemoryPlace::Pc, bytes);
}

void ScarlettVramBudget::RecordStagingFree(UINT64 bytes) noexcept
{
    if (bytes == 0ull || !account_) {
        return;
    }
    account_->SubPoolBytes(PhysicalMemoryPool::Upload, PhysicalMemoryPlace::Pc, bytes);
}

void ScarlettVramBudget::RecordPooledGpuUploadAlloc(UINT64 bytes) noexcept
{
    if (bytes == 0ull) {
        return;
    }
    RecordInternalL1Alloc(bytes);
    AtomicSatAddSub(livePooledGpuUploadBytes_, bytes);
}

void ScarlettVramBudget::RecordPooledGpuUploadFree(UINT64 bytes) noexcept
{
    if (bytes == 0ull) {
        return;
    }
    AtomicSatSubSub(livePooledGpuUploadBytes_, bytes);
    RecordInternalL1Free(bytes);
}

void ScarlettVramBudget::RecordInPlaceHeapAlloc(UINT64 bytes) noexcept
{
    if (bytes == 0ull || !account_) {
        return;
    }
    account_->AddPoolBytes(PhysicalMemoryPool::FedHeap, PhysicalMemoryPlace::Pc, bytes);
}

void ScarlettVramBudget::RecordInPlaceHeapFree(UINT64 bytes) noexcept
{
    if (bytes == 0ull || !account_) {
        return;
    }
    account_->SubPoolBytes(PhysicalMemoryPool::FedHeap, PhysicalMemoryPlace::Pc, bytes);
}

UINT64 ScarlettVramBudget::LiveHwRtBytes() const noexcept
{
    return account_
        ? account_->PoolBytes(PhysicalMemoryPool::RayTracing, PhysicalMemoryPlace::Card)
        : 0ull;
}

UINT64 ScarlettVramBudget::LiveInternalL1Bytes() const noexcept
{
    return account_
        ? account_->PoolBytes(PhysicalMemoryPool::Bind, PhysicalMemoryPlace::Card)
        : 0ull;
}

UINT64 ScarlettVramBudget::LiveGeometryCardBytes() const noexcept
{
    return account_
        ? account_->PoolBytes(PhysicalMemoryPool::Geometry, PhysicalMemoryPlace::Card)
        : 0ull;
}

UINT64 ScarlettVramBudget::StagingBytes() const noexcept
{
    return account_
        ? account_->PoolBytes(PhysicalMemoryPool::Upload, PhysicalMemoryPlace::Pc)
        : 0ull;
}

UINT64 ScarlettVramBudget::LiveSrvTextureBytes() const noexcept
{
    return account_
        ? account_->PoolBytes(PhysicalMemoryPool::Streamed, PhysicalMemoryPlace::Card)
        : 0ull;
}

// ---------------------------------------------------------------------------
// Reclaim coordination and telemetry snapshots
// ---------------------------------------------------------------------------

void ScarlettVramBudget::RegisterReclaimCallback(ReclaimCallback fn, void* ctx)
{
    std::lock_guard<std::mutex> lock(mutex_);
    reclaimCallback_ = fn;
    reclaimCtx_ = (fn != nullptr) ? ctx : nullptr;
}

bool ScarlettVramBudget::TriggerReclaimIfNeeded(UINT64 upcomingL1Bytes)
{
    RefreshMemoryInfoImpl(false);
    const TelemetrySnapshot snap = CaptureTelemetry();
    const CardBudgetFigures fig = BuildFiguresFromSnapshot(snap);
    if (!fig.valid) {
        return false;
    }
    const UINT64 target = fig.TargetBytes();
    const bool l0Press = IsL0UnderPressureFromSnapshot(snap, fig, 0ull);
    const CacheTrimDecision cacheTrim = ComputeCacheTrimFromFigures(
        fig,
        EffectiveKeptLimitOverrideBytes(),
        snap.physical.keptCacheBytes,
        snap.physical.streamedHeapFreeBytes,
        0ull);
    const UINT64 projectedOver = SatSubU64(SatAddU64(fig.usedBytes, upcomingL1Bytes), target);
    const UINT64 srvCapForUpcoming = ComputeSrvCapFromSnapshot(snap, fig, upcomingL1Bytes);
    const UINT64 srvExcess = SatSubU64(snap.liveSrvTexL1, srvCapForUpcoming);
    const UINT64 reclaimExcess = (std::max)(cacheTrim.totalDropBytes, (std::max)(projectedOver, srvExcess));

    // Only trigger Cache-class reclaim when kept caches exceed cap/pressure or
    // projected card usage exceeds the unified target. Never evict live TitleDemand
    // on pure discrete L0 pressure.
    const bool needsReclaim =
        cacheTrim.shouldTrimKept || (projectedOver > 0ull && snap.liveSrvTexL1 > 0ull);
    if (!needsReclaim) {
        return false;
    }
    if (reclaimInProgress_.exchange(true, std::memory_order_acq_rel)) {
        return false;
    }
    struct Guard {
        std::atomic<bool>& flag;
        ~Guard() noexcept { flag.store(false, std::memory_order_release); }
    } guard{reclaimInProgress_};

    const bool prevNoProgress = lastReclaimNoProgress_.load(std::memory_order_acquire);
    const UINT64 cooldownMs = prevNoProgress
        ? (kDefaultReclaimCooldownMs * 10ull)
        : kDefaultReclaimCooldownMs;
    const INT64 lastMs = lastReclaimMs_.load(std::memory_order_acquire);
    const INT64 nowMs = NowMs();
    if (cooldownMs > 0ull && lastMs >= 0 && nowMs >= lastMs &&
        static_cast<UINT64>(nowMs - lastMs) < cooldownMs) {
        const UINT64 previousExcess = lastReclaimExcessBytes_.load(std::memory_order_relaxed);
        const bool largerExcess =
            reclaimExcess > SatAddU64(previousExcess, kReclaimSrvHysteresisBytes);
        const bool urgentUpcoming =
            !prevNoProgress && upcomingL1Bytes > 0ull && projectedOver > 0ull &&
            reclaimExcess > previousExcess;
        if (!largerExcess && !urgentUpcoming) {
            return false;
        }
    }

    ReclaimCallback fn = nullptr;
    void* ctx = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        fn = reclaimCallback_;
        ctx = reclaimCtx_;
    }

    reclaimTriggers_.fetch_add(1ull, std::memory_order_relaxed);

    const UINT64 keptBefore = account_ ? account_->KeptCacheBytes() : 0ull;
    const UINT64 srvBefore = LiveSrvTextureBytes();
    if (fn != nullptr) {
        fn(ctx, srvCapForUpcoming, l0Press);
    }
    const UINT64 keptAfter = account_ ? account_->KeptCacheBytes() : 0ull;
    const UINT64 srvAfter = LiveSrvTextureBytes();
    lastReclaimNoProgress_.store(
        (keptAfter >= keptBefore) && (srvAfter >= srvBefore),
        std::memory_order_release);
    lastReclaimExcessBytes_.store(reclaimExcess, std::memory_order_relaxed);
    lastReclaimMs_.store(NowMs(), std::memory_order_release);
    return true;
}

ScarlettVramBudget::Stats ScarlettVramBudget::SnapshotStats() const
{
    RefreshMemoryInfoImpl(false);
    const TelemetrySnapshot snap = CaptureTelemetry();
    const CardBudgetFigures fig = BuildFiguresFromSnapshot(snap);
    Stats out{};
    out.isUma = snap.isUma;
    out.isCacheCoherentUma = snap.isCacheCoherentUma;
    out.dedicatedBytes = snap.dedicatedBytes;
    out.unifiedTargetBytes = fig.TargetBytes();
    out.unifiedReserveBytes = fig.ReserveBytes();
    out.targetL1Bytes = out.unifiedTargetBytes;
    out.keptCacheLimitBytes = ComputeKeptCacheLimitFromFigures(fig);
    out.liveUmaL1Bytes = snap.liveUmaL1;
    out.liveUmaL0Bytes = snap.liveUmaL0;
    out.liveLazyDeferredUmaBytes = snap.liveLazyDeferredUma;
    out.liveSrvTexL1Bytes = snap.liveSrvTexL1;
    out.liveInternalL1Bytes = snap.liveInternalL1;
    out.livePooledGpuUploadBytes = livePooledGpuUploadBytes_.load(std::memory_order_relaxed);
    out.liveGeometryCardBytes = snap.liveGeometryCard;
    out.liveStagingL0Bytes = snap.liveStagingL0;
    out.liveInPlaceHeapBytes = snap.liveInPlaceHeap;
    out.liveHwRtL1Bytes = snap.liveHwRtL1;
    out.liveAliasPoolCardBytes = snap.liveAliasPoolCard;
    out.totalCardTrackedBytes = snap.TrackedCardTotal();
    out.totalPcTrackedBytes = snap.TrackedPcTotal();
    out.dxgiLocalBudgetBytes = snap.dxgiLocalBudget;
    out.dxgiLocalUsageBytes = snap.dxgiLocalUsage;
    out.dxgiNonLocalBudgetBytes = snap.dxgiNonLocalBudget;
    out.dxgiNonLocalUsageBytes = snap.dxgiNonLocalUsage;
    out.availableLocalHeadroomBytes = AvailableLocalHeadroomFromSnapshot(snap, fig);
    out.availableNonLocalHeadroomBytes = AvailableNonLocalHeadroomFromSnapshot(snap);
    out.recommendedSrvTexCapBytes = ComputeSrvCapFromSnapshot(snap, fig, 0ull);
    out.adaptiveAvailableSrvCapBytes = ComputeAdaptiveAvailableSrvCapFromSnapshot(snap, fig);
    out.aheadUploadBudgetBytes = ComputeAheadUploadBudgetFromSnapshot(snap, fig, 0ull);
    out.tightStagingPoolCapBytes = ComputeTightStagingPoolCapFromSnapshot(snap, fig);
    out.dynamicLargeBufferSpillBytes = ComputeDynamicLargeBufferSpillFromSnapshot(snap, fig);
    out.dynamicStagingTrimThresholdBytes = ComputeDynamicStagingTrimThresholdFromSnapshot(snap, fig);
    out.dynamicStagingTrimTargetBytes = ComputeDynamicStagingTrimTargetFromSnapshot(snap, fig);
    out.reclaimTriggers = reclaimTriggers_.load(std::memory_order_relaxed);
    out.figures = fig;
    out.physical = snap.physical;
    out.cardClasses = snap.physical.ComputeCardClassBreakdown(fig.usedBytes);
    return out;
}

ScarlettVramBudget::VramBudgetSnapshot ScarlettVramBudget::GetSnapshot() const
{
    return SnapshotStats();
}

// ---------------------------------------------------------------------------
// Internal DXGI polling (once-per-frame, 50 ms during loads) and calculations
// ---------------------------------------------------------------------------

bool ScarlettVramBudget::RefreshMemoryInfoImpl(bool force) const
{
    const UINT64 curFrame = currentFrameIndex_.load(std::memory_order_acquire);
    const INT64 nowMs = NowMs();

    // Lock-free fast path: already looked during this frame and within 50 ms.
    if (!force && hasLooked_.load(std::memory_order_acquire)) {
        const UINT64 prevFrame = lastLookFrame_.load(std::memory_order_relaxed);
        const INT64 lastMs = lastPollMs_.load(std::memory_order_relaxed);
        if (prevFrame == curFrame && nowMs >= lastMs &&
            static_cast<UINT64>(nowMs - lastMs) < kDxgiPollIntervalMs) {
            return false;
        }
    }

    const UINT64 streamedNow = account_ ? account_->StreamedHeapTotalBytes() : 0ull;

    struct PressureState {
        bool overTarget = false;
        bool overBudget = false;
    };
    const auto checkPressure = [this](UINT64 sysBudget, UINT64 used) noexcept -> PressureState {
        PressureState st{};
        if (sysBudget == 0ull) {
            return st;
        }
        CardBudgetFigures fig{};
        fig.valid = true;
        fig.systemBudgetBytes = sysBudget;
        UINT64 asked = cardBudgetOverrideBytes_.load(std::memory_order_acquire);
        if (asked == 0ull) {
            asked = QueryEnvCardBudgetOverrideBytes();
        }
        fig.budgetBytes = (asked > 0ull) ? (std::min)(sysBudget, asked) : sysBudget;
        UINT64 targetOvr = targetOverrideBytes_.load(std::memory_order_acquire);
        if (targetOvr == 0ull) {
            targetOvr = QueryEnvTargetOverrideBytes();
        }
        if (targetOvr > 0ull) {
            fig.hasTargetOverride = true;
            fig.targetOverrideBytes = targetOvr;
        }
        fig.usedBytes = used;
        st.overTarget = fig.IsOverTarget();
        st.overBudget = fig.valid && fig.usedBytes > fig.budgetBytes;
        return st;
    };
    const auto recordPressureDurationLocked = [this](INT64 sampleMs, PressureState next) noexcept {
        constexpr UINT64 kMaxIntervalMs = 5000ull;
        if (lastPressureSampleMs_ >= 0 && sampleMs > lastPressureSampleMs_) {
            const UINT64 dt = (std::min)(
                static_cast<UINT64>(sampleMs - lastPressureSampleMs_), kMaxIntervalMs);
            if (wasOverTarget_) {
                overTargetMs_.fetch_add(dt, std::memory_order_relaxed);
            }
            if (wasOverBudget_) {
                overBudgetMs_.fetch_add(dt, std::memory_order_relaxed);
            }
        }
        lastPressureSampleMs_ = sampleMs;
        wasOverTarget_ = next.overTarget;
        wasOverBudget_ = next.overBudget;
    };

    // Fallback look refresh when no DXGI adapter is bound (e.g., unit tests).
    if (!canPollDxgi_.load(std::memory_order_acquire)) {
        PressureState pressure{};
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!force && hasLooked_.load(std::memory_order_relaxed)) {
                const UINT64 prevFrame = lastLookFrame_.load(std::memory_order_relaxed);
                const INT64 lastMs = lastPollMs_.load(std::memory_order_relaxed);
                if (prevFrame == curFrame && nowMs >= lastMs &&
                    static_cast<UINT64>(nowMs - lastMs) < kDxgiPollIntervalMs) {
                    return false;
                }
            }
            streamedHeapsAtLookBytes_ = streamedNow;
            placedSinceLookBytes_.store(0ull, std::memory_order_release);
            lastLookFrame_.store(curFrame, std::memory_order_relaxed);
            lastPollMs_.store(nowMs, std::memory_order_relaxed);
            hasLooked_.store(true, std::memory_order_release);
            if (dxgiLocalBudgetKnown_ && dxgiLocalBudgetBytes_ > 0ull) {
                pressure = checkPressure(dxgiLocalBudgetBytes_, dxgiLocalUsageBytes_);
            } else if (!config_.isUma && config_.dedicatedVideoMemoryBytes > 0ull) {
                const UINT64 cardUsed = account_
                    ? account_->Snapshot().TotalBytes(PhysicalMemoryPlace::Card)
                    : 0ull;
                pressure = checkPressure(config_.dedicatedVideoMemoryBytes, cardUsed);
            }
            recordPressureDurationLocked(nowMs, pressure);
        }
        looksCount_.fetch_add(1ull, std::memory_order_relaxed);
        if (pressure.overTarget) {
            looksOverTargetCount_.fetch_add(1ull, std::memory_order_relaxed);
        }
        if (pressure.overBudget) {
            looksOverBudgetCount_.fetch_add(1ull, std::memory_order_relaxed);
        }
        return false;
    }

    DxgiMemoryInfoProvider customProvider{};
    Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter;
    bool isUma = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!force && hasPolledDxgi_ && hasLooked_.load(std::memory_order_relaxed)) {
            const UINT64 prevFrame = lastLookFrame_.load(std::memory_order_relaxed);
            const INT64 lastMs = lastPollMs_.load(std::memory_order_relaxed);
            if (prevFrame == curFrame && nowMs >= lastMs &&
                static_cast<UINT64>(nowMs - lastMs) < kDxgiPollIntervalMs) {
                return false;
            }
        }
        customProvider = config_.memoryProvider;
        if (!customProvider.IsValid()) {
            adapter = config_.adapter3;
        }
        isUma = config_.isUma;
    }

    if (!customProvider.IsValid() && !adapter) {
        return false;
    }

    const UINT64 srvAtLocalPoll = LiveSrvTextureBytes();
    DxgiVideoMemorySample sample{};
    bool queriedOk = false;
    if (customProvider.IsValid()) {
        queriedOk = customProvider.queryFn(customProvider.ctx, isUma, sample);
    } else {
        DXGI_QUERY_VIDEO_MEMORY_INFO localInfo{};
        const HRESULT hrLocal = adapter->QueryVideoMemoryInfo(
            0u, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &localInfo);
        if (SUCCEEDED(hrLocal)) {
            sample.localValid = true;
            sample.localBudgetBytes = localInfo.Budget;
            sample.localUsageBytes = localInfo.CurrentUsage;
        }
        if (!isUma) {
            DXGI_QUERY_VIDEO_MEMORY_INFO nonLocalInfo{};
            const HRESULT hrNonLocal = adapter->QueryVideoMemoryInfo(
                0u, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nonLocalInfo);
            if (SUCCEEDED(hrNonLocal)) {
                sample.nonLocalValid = true;
                sample.nonLocalBudgetBytes = nonLocalInfo.Budget;
                sample.nonLocalUsageBytes = nonLocalInfo.CurrentUsage;
            }
        }
        queriedOk = sample.localValid || (!isUma && sample.nonLocalValid);
    }

    PressureState pressure{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const bool sameSource = customProvider.IsValid()
            ? (config_.memoryProvider.queryFn == customProvider.queryFn &&
               config_.memoryProvider.ctx == customProvider.ctx)
            : (!config_.memoryProvider.IsValid() && config_.adapter3.Get() == adapter.Get());
        if (!sameSource) {
            return false;
        }
        if (queriedOk && sample.localValid) {
            dxgiLocalBudgetKnown_ = (sample.localBudgetBytes > 0ull);
            dxgiLocalBudgetBytes_ = sample.localBudgetBytes;
            dxgiLocalUsageBytes_ = sample.localUsageBytes;
            liveSrvAtLocalPollBytes_ = srvAtLocalPoll;
        }
        if (!isUma && queriedOk && sample.nonLocalValid) {
            dxgiNonLocalBudgetKnown_ = (sample.nonLocalBudgetBytes > 0ull);
            dxgiNonLocalBudgetBytes_ = sample.nonLocalBudgetBytes;
            dxgiNonLocalUsageBytes_ = sample.nonLocalUsageBytes;
        } else if (isUma) {
            dxgiNonLocalBudgetKnown_ = false;
            dxgiNonLocalBudgetBytes_ = 0ull;
            dxgiNonLocalUsageBytes_ = 0ull;
        }
        streamedHeapsAtLookBytes_ = streamedNow;
        placedSinceLookBytes_.store(0ull, std::memory_order_release);
        hasPolledDxgi_ = true;
        const INT64 sampleMs = NowMs();
        lastLookFrame_.store(curFrame, std::memory_order_relaxed);
        lastPollMs_.store(sampleMs, std::memory_order_relaxed);
        hasLooked_.store(true, std::memory_order_release);

        if (dxgiLocalBudgetKnown_ && dxgiLocalBudgetBytes_ > 0ull) {
            pressure = checkPressure(dxgiLocalBudgetBytes_, dxgiLocalUsageBytes_);
        }
        recordPressureDurationLocked(sampleMs, pressure);
    }

    looksCount_.fetch_add(1ull, std::memory_order_relaxed);
    if (pressure.overTarget) {
        looksOverTargetCount_.fetch_add(1ull, std::memory_order_relaxed);
    }
    if (pressure.overBudget) {
        looksOverBudgetCount_.fetch_add(1ull, std::memory_order_relaxed);
    }
    return queriedOk;
}

ScarlettVramBudget::TelemetrySnapshot ScarlettVramBudget::CaptureTelemetry() const
{
    TelemetrySnapshot snap{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        snap.isUma = config_.isUma;
        snap.isCacheCoherentUma = config_.isCacheCoherentUma;
        snap.dedicatedBytes = config_.dedicatedVideoMemoryBytes;
        snap.sharedBytes = config_.sharedSystemMemoryBytes;
        snap.dxgiLocalBudgetKnown = dxgiLocalBudgetKnown_;
        snap.dxgiLocalBudget = dxgiLocalBudgetBytes_;
        snap.dxgiLocalUsage = dxgiLocalUsageBytes_;
        snap.liveSrvAtLocalPoll = liveSrvAtLocalPollBytes_;
        snap.dxgiNonLocalBudgetKnown = dxgiNonLocalBudgetKnown_;
        snap.dxgiNonLocalBudget = dxgiNonLocalBudgetBytes_;
        snap.dxgiNonLocalUsage = dxgiNonLocalUsageBytes_;
        snap.streamedHeapsAtLook = streamedHeapsAtLookBytes_;
    }
    snap.physical = SnapshotPhysicalAccount();
    snap.liveAliasPoolCard =
        snap.physical.PoolBytes(PhysicalMemoryPool::AliasPool, PhysicalMemoryPlace::Card);
    snap.liveUmaL1 = SatAddU64(
        snap.physical.PoolBytes(PhysicalMemoryPool::Textures, PhysicalMemoryPlace::Card),
        snap.liveAliasPoolCard);
    snap.liveUmaL0 =
        snap.physical.PoolBytes(PhysicalMemoryPool::Copies, PhysicalMemoryPlace::Pc);
    snap.liveLazyDeferredUma = liveLazyDeferredUmaBytes_.load(std::memory_order_acquire);
    snap.liveSrvTexL1 =
        snap.physical.PoolBytes(PhysicalMemoryPool::Streamed, PhysicalMemoryPlace::Card);
    snap.liveInternalL1 =
        snap.physical.PoolBytes(PhysicalMemoryPool::Bind, PhysicalMemoryPlace::Card);
    snap.liveGeometryCard =
        snap.physical.PoolBytes(PhysicalMemoryPool::Geometry, PhysicalMemoryPlace::Card);
    snap.liveStagingL0 =
        snap.physical.PoolBytes(PhysicalMemoryPool::Upload, PhysicalMemoryPlace::Pc);
    snap.liveInPlaceHeap =
        snap.physical.PoolBytes(PhysicalMemoryPool::FedHeap, PhysicalMemoryPlace::Pc);
    snap.liveHwRtL1 =
        snap.physical.PoolBytes(PhysicalMemoryPool::RayTracing, PhysicalMemoryPlace::Card);
    return snap;
}

CardBudgetFigures ScarlettVramBudget::BuildFiguresFromSnapshot(
    const TelemetrySnapshot& snap) const noexcept
{
    CardBudgetFigures fig{};
    fig.frameIndex = currentFrameIndex_.load(std::memory_order_acquire);
    fig.nonLocalBudgetBytes = snap.dxgiNonLocalBudget;
    fig.nonLocalUsedBytes = snap.dxgiNonLocalUsage;

    if (snap.dxgiLocalBudgetKnown && snap.dxgiLocalBudget > 0ull) {
        fig.systemBudgetBytes = snap.dxgiLocalBudget;
        fig.usedBytes = snap.dxgiLocalUsage;
    } else if (!snap.isUma && snap.dedicatedBytes > 0ull) {
        fig.systemBudgetBytes = snap.dedicatedBytes;
        fig.usedBytes = snap.TrackedCardTotal();
    } else if (snap.isUma) {
        const UINT64 totalUma = SatAddU64(snap.dedicatedBytes, snap.sharedBytes);
        if (totalUma > 0ull) {
            fig.systemBudgetBytes = totalUma / 2ull;
            fig.usedBytes = SatAddU64(snap.TrackedCardTotal(), snap.TrackedPcTotal());
        }
    }

    UINT64 asked = cardBudgetOverrideBytes_.load(std::memory_order_acquire);
    if (asked == 0ull) {
        asked = QueryEnvCardBudgetOverrideBytes();
    }
    if (asked > 0ull) {
        fig.hasBudgetOverride = true;
        if (fig.systemBudgetBytes > 0ull) {
            fig.budgetBytes = (std::min)(fig.systemBudgetBytes, asked);
        } else {
            fig.systemBudgetBytes = asked;
            fig.budgetBytes = asked;
            fig.usedBytes = snap.TrackedCardTotal();
        }
    } else {
        fig.budgetBytes = fig.systemBudgetBytes;
    }

    UINT64 targetOvr = targetOverrideBytes_.load(std::memory_order_acquire);
    if (targetOvr == 0ull) {
        targetOvr = QueryEnvTargetOverrideBytes();
    }
    if (targetOvr > 0ull) {
        fig.hasTargetOverride = true;
        fig.targetOverrideBytes = targetOvr;
    }

    fig.valid = (fig.budgetBytes > 0ull);
    return fig;
}

UINT64 ScarlettVramBudget::ComputeDiscreteSrvFloorFromSnapshot(
    const TelemetrySnapshot& /*snap*/,
    const CardBudgetFigures& fig) noexcept
{
    const UINT64 target = fig.TargetBytes();
    const UINT64 scaledFloor = (fig.budgetBytes > 0ull)
        ? ClampU64(ScalePercent(fig.budgetBytes, 10ull), kDiscreteSrvMinCapBytes, kDiscreteSrvFloorMaxBytes)
        : kDiscreteSrvMinCapBytes;
    return (target > 0ull) ? (std::min)(scaledFloor, target / 4ull) : scaledFloor;
}

UINT64 ScarlettVramBudget::ComputeSrvCapFromSnapshot(
    const TelemetrySnapshot& snap,
    const CardBudgetFigures& fig,
    UINT64 upcomingUmaBytes) noexcept
{
    const UINT64 target = fig.TargetBytes();
    if (target == 0ull) {
        return 0ull;
    }
    const UINT64 nonSrvLocal = SatAddU64(snap.EstimatedLocalNonSrv(), upcomingUmaBytes);
    if (snap.isUma) {
        return (std::min)(
            SatSubU64(SatSubU64(target, nonSrvLocal), kUmaSrvHeadroomBytes),
            ScalePercent(target, kUmaSrvMaxTargetPercent));
    }
    const UINT64 floor = ComputeDiscreteSrvFloorFromSnapshot(snap, fig);
    return (std::max)(floor, SatSubU64(target, nonSrvLocal));
}

UINT64 ScarlettVramBudget::ComputeAdaptiveAvailableSrvCapFromSnapshot(
    const TelemetrySnapshot& snap,
    const CardBudgetFigures& fig) noexcept
{
    const UINT64 steadyCap = ComputeSrvCapFromSnapshot(snap, fig, 0ull);
    if (!snap.isUma) {
        return steadyCap;
    }
    const UINT64 available = SatSubU64(
        SatSubU64(fig.TargetBytes(), snap.EstimatedLocalNonSrv()), kUmaSrvHeadroomBytes);
    const UINT64 adaptive = ScalePercent(available, kAdaptiveAvailableVramSmallPercent);
    const UINT64 minFloor = (std::min)(kUmaSrvMinCapBytes, steadyCap);
    return ClampU64(adaptive, minFloor, steadyCap);
}

UINT64 ScarlettVramBudget::ComputeAheadUploadBudgetFromSnapshot(
    const TelemetrySnapshot& snap,
    const CardBudgetFigures& fig,
    UINT64 hostPhysicalRamBytes) noexcept
{
    const UINT64 physRam = (hostPhysicalRamBytes > 0ull)
        ? hostPhysicalRamBytes
        : QueryHostTotalPhysicalMemoryBytes();
    const bool highRam = (physRam >= kHostHighRamThresholdBytes) ||
        (physRam == 0ull && snap.sharedBytes >= 12ull * kGiB);
    if (snap.isUma) {
        const UINT64 maxCap = highRam ? kUmaAheadHighRamBudgetBytes : kUmaAheadLowRamBudgetBytes;
        if (fig.IsOverTarget()) {
            return kUmaAheadPressuredBudgetBytes;
        }
        if (fig.valid) {
            const UINT64 localRem = AvailableLocalHeadroomFromSnapshot(snap, fig);
            return ClampU64(ScalePercent(localRem, 4ull), kUmaAheadPressuredBudgetBytes, maxCap);
        }
        return maxCap;
    }
    const UINT64 trimThreshold = ComputeDynamicStagingTrimThresholdFromSnapshot(snap, fig);
    if (IsL0UnderPressureFromSnapshot(snap, fig) || snap.liveStagingL0 >= trimThreshold) {
        return kDiscreteAheadPressuredBudgetBytes;
    }
    const UINT64 ramCeiling = highRam ? (128ull * kMiB) : kDiscreteAheadLowRamBudgetBytes;
    if (fig.valid || snap.dxgiNonLocalBudgetKnown) {
        UINT64 dynCap = ramCeiling;
        if (fig.valid) {
            const UINT64 localRem = AvailableLocalHeadroomFromSnapshot(snap, fig);
            dynCap = (std::min)(dynCap, ScalePercent(localRem, 8ull));
        }
        if (snap.dxgiNonLocalBudgetKnown) {
            const UINT64 nonLocalRem = AvailableNonLocalHeadroomFromSnapshot(snap);
            dynCap = (std::min)(dynCap, ScalePercent(nonLocalRem, 6ull));
        }
        return ClampU64(dynCap, kMinDynamicStagingCapBytes, ramCeiling);
    }
    return highRam ? kDiscreteAheadHighRamBudgetBytes : kDiscreteAheadLowRamBudgetBytes;
}

UINT64 ScarlettVramBudget::ComputeTightStagingPoolCapFromSnapshot(
    const TelemetrySnapshot& snap,
    const CardBudgetFigures& fig) noexcept
{
    if (snap.isUma) {
        if (fig.IsOverTarget()) {
            return kUmaPressuredStagingCapBytes;
        }
        if (fig.valid) {
            const UINT64 localRem = AvailableLocalHeadroomFromSnapshot(snap, fig);
            return ClampU64(
                ScalePercent(localRem, 4ull),
                kUmaPressuredStagingCapBytes,
                kUmaTightStagingCapBytes);
        }
        return kUmaTightStagingCapBytes;
    }
    const UINT64 trimThreshold = ComputeDynamicStagingTrimThresholdFromSnapshot(snap, fig);
    if (IsL0UnderPressureFromSnapshot(snap, fig) || snap.liveStagingL0 >= trimThreshold) {
        return kDiscretePressuredStagingCapBytes;
    }
    if (snap.dxgiNonLocalBudgetKnown) {
        const UINT64 nonLocalRem = AvailableNonLocalHeadroomFromSnapshot(snap);
        const UINT64 maxCap = (std::max)(
            kDiscreteTightStagingCapBytes,
            ScalePercent(snap.dxgiNonLocalBudget, 2ull));
        const UINT64 boundedMax = (std::min)(maxCap, 160ull * kMiB);
        return ClampU64(
            ScalePercent(nonLocalRem, 5ull),
            kDiscretePressuredStagingCapBytes,
            boundedMax);
    }
    return kDiscreteTightStagingCapBytes;
}

UINT64 ScarlettVramBudget::AvailableLocalHeadroomFromSnapshot(
    const TelemetrySnapshot& /*snap*/,
    const CardBudgetFigures& fig) noexcept
{
    const UINT64 target = fig.TargetBytes();
    if (target == 0ull) {
        return 0ull;
    }
    return SatSubU64(target, fig.usedBytes);
}

UINT64 ScarlettVramBudget::AvailableNonLocalHeadroomFromSnapshot(
    const TelemetrySnapshot& snap) noexcept
{
    if (snap.isUma) {
        return 0ull;
    }
    const UINT64 trackedL0 = snap.TrackedPcTotal();
    const UINT64 effectiveUsage = snap.dxgiNonLocalBudgetKnown
        ? (std::max)(snap.dxgiNonLocalUsage, trackedL0)
        : trackedL0;
    UINT64 targetL0 = 0ull;
    if (snap.dxgiNonLocalBudgetKnown) {
        targetL0 = ScalePercent(snap.dxgiNonLocalBudget, kDxgiNonLocalTargetPercent);
    } else if (snap.sharedBytes > 0ull) {
        targetL0 = ScalePercent(snap.sharedBytes, 65ull);
    }
    return (targetL0 > 0ull) ? SatSubU64(targetL0, effectiveUsage) : 0ull;
}

UINT64 ScarlettVramBudget::ComputeLocalPressurePercentFromSnapshot(
    const TelemetrySnapshot& /*snap*/,
    const CardBudgetFigures& fig) noexcept
{
    if (!fig.valid || fig.budgetBytes == 0ull) {
        return 0ull;
    }
    const UINT64 usageKiB = fig.usedBytes / kKiB;
    const UINT64 budgetKiB = (std::max)(1ull, fig.budgetBytes / kKiB);
    return (usageKiB >= budgetKiB) ? 100ull : ((usageKiB * 100ull) / budgetKiB);
}

UINT64 ScarlettVramBudget::ComputeNonLocalPressurePercentFromSnapshot(
    const TelemetrySnapshot& snap) noexcept
{
    if (snap.isUma) {
        return 0ull;
    }
    const UINT64 trackedL0 = snap.TrackedPcTotal();
    const UINT64 refBudget = snap.dxgiNonLocalBudgetKnown ? snap.dxgiNonLocalBudget : snap.sharedBytes;
    if (refBudget == 0ull) {
        return 0ull;
    }
    const UINT64 effectiveUsage = snap.dxgiNonLocalBudgetKnown
        ? (std::max)(snap.dxgiNonLocalUsage, trackedL0)
        : trackedL0;
    const UINT64 usageKiB = effectiveUsage / kKiB;
    const UINT64 budgetKiB = (std::max)(1ull, refBudget / kKiB);
    return (usageKiB >= budgetKiB) ? 100ull : ((usageKiB * 100ull) / budgetKiB);
}

UINT64 ScarlettVramBudget::AvailableLocalUploadHeadroomFromSnapshot(
    const TelemetrySnapshot& snap,
    const CardBudgetFigures& fig) noexcept
{
    if (snap.isUma || !fig.valid) {
        return 0ull;
    }
    // Placeable GPU_UPLOAD / BAR headroom respects the 80% Placeable L1 ceiling.
    const UINT64 placeableLimit = fig.PlaceableL1LimitBytes();
    const UINT64 rawHeadroom = SatSubU64(placeableLimit, fig.usedBytes);
    const UINT64 safetyReserve = (std::min)(
        kDiscreteLocalUploadSafetyReserveBytes,
        ScalePercent(placeableLimit, kDiscreteLocalUploadSafetyReserveMaxPercent));
    return SatSubU64(rawHeadroom, safetyReserve);
}

UINT64 ScarlettVramBudget::ComputeDynamicDirectUploadMaxFromSnapshot(
    const TelemetrySnapshot& snap,
    const CardBudgetFigures& fig) noexcept
{
    const UINT64 uploadHeadroom = AvailableLocalUploadHeadroomFromSnapshot(snap, fig);
    if (uploadHeadroom == 0ull || fig.IsOverTarget()) {
        return 0ull;
    }
    const UINT64 localPct = ComputeLocalPressurePercentFromSnapshot(snap, fig);
    const UINT64 pct = (localPct >= 70ull)
        ? kDiscreteDirectUploadPressuredHeadroomPercent
        : kDiscreteDirectUploadMaxHeadroomPercent;
    return ScalePercent(uploadHeadroom, pct);
}

UINT64 ScarlettVramBudget::ComputeDynamicBarStagingBudgetFromSnapshot(
    const TelemetrySnapshot& snap,
    const CardBudgetFigures& fig) noexcept
{
    const UINT64 uploadHeadroom = AvailableLocalUploadHeadroomFromSnapshot(snap, fig);
    if (uploadHeadroom == 0ull || fig.IsOverTarget()) {
        return 0ull;
    }
    const bool nonLocalPressured = IsL0UnderPressureFromSnapshot(snap, fig);
    const UINT64 headroomPct = (nonLocalPressured && uploadHeadroom >= 512ull * kMiB)
        ? kDiscreteBarStagingNonLocalReliefPercent
        : kDiscreteBarStagingBudgetHeadroomPercent;
    const UINT64 dynamicCeiling = fig.valid
        ? ClampU64(
              ScalePercent(fig.budgetBytes, kDiscreteBarStagingBudgetLocalBudgetPercent),
              64ull * kMiB,
              1024ull * kMiB)
        : kDiscreteBarStagingMaxBudgetBytes;
    return (std::min)(dynamicCeiling, ScalePercent(uploadHeadroom, headroomPct));
}

UINT64 ScarlettVramBudget::ComputeDynamicBarCopyMaxFromSnapshot(
    const TelemetrySnapshot& snap,
    const CardBudgetFigures& fig,
    UINT64 slabBytes) noexcept
{
    const UINT64 uploadHeadroom = AvailableLocalUploadHeadroomFromSnapshot(snap, fig);
    if (uploadHeadroom < kDiscreteBarCopyMinHeadroomBytes || slabBytes == 0ull ||
        fig.IsOverTarget()) {
        return 0ull;
    }
    const bool nonLocalPressured = IsL0UnderPressureFromSnapshot(snap, fig);
    const UINT64 pct = (nonLocalPressured && uploadHeadroom >= 1024ull * kMiB)
        ? kDiscreteBarCopyNonLocalReliefPercent
        : kDiscreteBarCopyMaxHeadroomPercent;
    return (std::min)(slabBytes, ScalePercent(uploadHeadroom, pct));
}

UINT64 ScarlettVramBudget::ComputeDynamicLargeBufferSpillFromSnapshot(
    const TelemetrySnapshot& snap,
    const CardBudgetFigures& fig) noexcept
{
    if (snap.isUma || !fig.valid) {
        return kLargeBufferThresholdBytes;
    }
    const UINT64 localRem = AvailableLocalHeadroomFromSnapshot(snap, fig);
    UINT64 spillBytes = ClampU64(
        ScalePercent(localRem, 2ull),
        kDiscreteLargeBufferSpillMinBytes,
        kDiscreteLargeBufferSpillMaxBytes);
    if (snap.dxgiNonLocalBudgetKnown) {
        const UINT64 nonLocalRem = AvailableNonLocalHeadroomFromSnapshot(snap);
        if (nonLocalRem < 512ull * kMiB && localRem >= 1024ull * kMiB) {
            spillBytes = (std::min)(kDiscreteLargeBufferSpillMaxBytes, spillBytes * 2ull);
        }
    }
    return spillBytes;
}

UINT64 ScarlettVramBudget::ComputeDynamicStagingTrimThresholdFromSnapshot(
    const TelemetrySnapshot& snap,
    const CardBudgetFigures& fig) noexcept
{
    if (snap.isUma) {
        if (fig.valid) {
            const UINT64 localRem = AvailableLocalHeadroomFromSnapshot(snap, fig);
            return ClampU64(
                ScalePercent(localRem, 8ull),
                kUmaStagingTrimTargetBytes,
                kUmaStagingTrimThresholdBytes);
        }
        return kUmaStagingTrimThresholdBytes;
    }
    if (snap.dxgiNonLocalBudgetKnown) {
        const UINT64 nonLocalRem = AvailableNonLocalHeadroomFromSnapshot(snap);
        const UINT64 budgetCap = ClampU64(
            ScalePercent(snap.dxgiNonLocalBudget, 4ull),
            64ull * kMiB,
            kStagingTrimThresholdBytes);
        return ClampU64(
            ScalePercent(nonLocalRem, 12ull),
            kMinDynamicStagingTrimThresholdBytes,
            budgetCap);
    }
    return kStagingTrimThresholdBytes;
}

UINT64 ScarlettVramBudget::ComputeDynamicStagingTrimTargetFromSnapshot(
    const TelemetrySnapshot& snap,
    const CardBudgetFigures& fig) noexcept
{
    const UINT64 threshold = ComputeDynamicStagingTrimThresholdFromSnapshot(snap, fig);
    if (snap.isUma) {
        const UINT64 target = ClampU64(
            threshold / 3ull,
            kUmaPressuredStagingCapBytes,
            kUmaStagingTrimTargetBytes);
        return fig.IsOverTarget() ? kUmaPressuredStagingCapBytes : target;
    }
    const UINT64 target = ClampU64(
        threshold / 3ull,
        kMinDynamicStagingCapBytes,
        kStagingTrimTargetBytes);
    return IsL0UnderPressureFromSnapshot(snap, fig)
        ? (std::min)(target, kDiscretePressuredStagingCapBytes)
        : target;
}

ScarlettVramBudget::DynamicBudgetThresholds
ScarlettVramBudget::ComputeDynamicBudgetThresholdsFromSnapshot(
    const TelemetrySnapshot& snap,
    const CardBudgetFigures& fig,
    UINT64 barSlabBytes,
    UINT64 hostPhysicalRamBytes) noexcept
{
    DynamicBudgetThresholds t{};
    t.isUma = snap.isUma;
    t.isCacheCoherentUma = snap.isCacheCoherentUma;
    t.hasLocalBudget = fig.valid;
    t.hasNonLocalBudget = snap.isUma
        ? t.hasLocalBudget
        : (snap.dxgiNonLocalBudgetKnown || snap.sharedBytes > 0ull);
    t.localUnderPressure = fig.IsOverTarget();
    t.nonLocalUnderPressure = IsL0UnderPressureFromSnapshot(snap, fig);
    t.localPressurePercent = ComputeLocalPressurePercentFromSnapshot(snap, fig);
    t.nonLocalPressurePercent = snap.isUma
        ? t.localPressurePercent
        : ComputeNonLocalPressurePercentFromSnapshot(snap);
    t.availableLocalHeadroomBytes = AvailableLocalHeadroomFromSnapshot(snap, fig);
    t.availableLocalUploadHeadroomBytes = AvailableLocalUploadHeadroomFromSnapshot(snap, fig);
    t.availableNonLocalHeadroomBytes = snap.isUma
        ? t.availableLocalHeadroomBytes
        : AvailableNonLocalHeadroomFromSnapshot(snap);
    t.directUploadMaxBytes = ComputeDynamicDirectUploadMaxFromSnapshot(snap, fig);
    t.barStagingBudgetBytes = ComputeDynamicBarStagingBudgetFromSnapshot(snap, fig);
    t.barCopyMaxBytes = ComputeDynamicBarCopyMaxFromSnapshot(snap, fig, barSlabBytes);
    t.largeBufferSpillBytes = ComputeDynamicLargeBufferSpillFromSnapshot(snap, fig);
    t.aheadUploadBudgetBytes = ComputeAheadUploadBudgetFromSnapshot(snap, fig, hostPhysicalRamBytes);
    t.tightStagingPoolCapBytes = ComputeTightStagingPoolCapFromSnapshot(snap, fig);
    t.stagingTrimThresholdBytes = ComputeDynamicStagingTrimThresholdFromSnapshot(snap, fig);
    t.stagingTrimTargetBytes = ComputeDynamicStagingTrimTargetFromSnapshot(snap, fig);
    return t;
}

bool ScarlettVramBudget::IsL0UnderPressureFromSnapshot(
    const TelemetrySnapshot& snap,
    const CardBudgetFigures& fig,
    UINT64 upcomingL0Bytes) noexcept
{
    if (snap.isUma) {
        return fig.IsOverTarget();
    }
    const UINT64 trackedL0 = SatAddU64(snap.TrackedPcTotal(), upcomingL0Bytes);
    if (snap.dxgiNonLocalBudgetKnown) {
        return SatAddU64(snap.dxgiNonLocalUsage, upcomingL0Bytes) >
                   ScalePercent(snap.dxgiNonLocalBudget, kDxgiNonLocalPressurePercent) ||
               trackedL0 > ScalePercent(snap.dxgiNonLocalBudget, kDxgiNonLocalTargetPercent);
    }
    return snap.sharedBytes > 0ull && trackedL0 > ScalePercent(snap.sharedBytes, 65ull);
}

CacheTrimDecision ScarlettVramBudget::ComputeCacheTrimFromFigures(
    const CardBudgetFigures& fig,
    UINT64 explicitKeptOverrideBytes,
    UINT64 currentKeptBytes,
    UINT64 currentStreamedFreeBytes,
    UINT64 goingBytes) noexcept
{
    CacheTrimDecision d{};
    if (!fig.valid) {
        // Without a reported card budget, keep nothing in the unreferenced cache.
        d.keptCapBytes = 0ull;
        d.excessOverCapBytes = currentKeptBytes;
        d.totalDropBytes = currentKeptBytes;
        d.targetKeptBytes = 0ull;
        d.shouldTrimKept = (currentKeptBytes > 0ull);
        return d;
    }

    d.keptCapBytes = fig.KeptCacheLimitBytes(explicitKeptOverrideBytes);
    d.excessOverCapBytes = SatSubU64(currentKeptBytes, d.keptCapBytes);
    d.pressureAskBytes = fig.CacheReclaimAskBytes();

    const UINT64 remainingAfterCap = (std::min)(currentKeptBytes, d.keptCapBytes);
    const UINT64 freeAfterCap = SatAddU64(
        SatAddU64(currentStreamedFreeBytes, goingBytes),
        d.excessOverCapBytes);
    if (d.pressureAskBytes > freeAfterCap) {
        const UINT64 deficit = d.pressureAskBytes - freeAfterCap;
        d.extraToDropBytes = (std::min)(remainingAfterCap, deficit);
    }

    d.totalDropBytes = (std::min)(
        currentKeptBytes,
        SatAddU64(d.excessOverCapBytes, d.extraToDropBytes));
    d.targetKeptBytes = SatSubU64(currentKeptBytes, d.totalDropBytes);
    d.shouldTrimKept = (d.totalDropBytes > 0ull);
    d.shouldReleaseEmptySubHeaps = fig.IsVramTight() || fig.IsOverTarget();
    return d;
}

}  // namespace pc_compat
