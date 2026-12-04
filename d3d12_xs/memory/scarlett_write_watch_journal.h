#pragma once

#include "../../xmem/xmem_write_watch.h"

#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <vector>

namespace pc_compat {

class ScarlettWriteWatchJournal {
public:
    static constexpr size_t kSubPageBytes = 4096;
    static constexpr size_t kPageBytes = 65536;

    struct DirtyRange {
        size_t offsetBytes;
        size_t sizeBytes;

        bool operator==(const DirtyRange&) const = default;
    };

    enum class QueryStatus : uint8_t {
        Ok = 0u,
        InvalidArguments = 1u,
        NotApplicableNonPrivate = 2u,
        NotApplicableNoWriteWatch = 3u,
        TransientFailure = 4u,
    };

    // Native fallback is for caller-owned VirtualAlloc(MEM_WRITE_WATCH) ranges.
    // Destroy outside DLL loader callbacks after stopping all readers.
    explicit ScarlettWriteWatchJournal(bool allowNativeFallback = false) noexcept;
    ~ScarlettWriteWatchJournal();

    // Process-wide shared journal so all UMA buffer/texture consumers share one
    // OS write-watch epoch timeline and never steal WRITE_WATCH_FLAG_RESET bits
    // from each other. Intentionally leaked to avoid FreeLibrary inside DllMain.
    static ScarlettWriteWatchJournal& SharedInstance() noexcept;

    // Use one journal per address space and one epoch per consumer and source
    // range. Sample before the initial full upload and advance the consumer
    // token only after the associated upload has been accepted. On failure the
    // output is empty and observedEpoch is unchanged. Offsets are relative to
    // address, with runs clipped to the requested byte range.
    [[nodiscard]] bool QueryDirtySubPages(const void* address, size_t sizeBytes,
        uint64_t consumerLastEpoch, std::vector<DirtyRange>& outDirtyRanges,
        uint64_t& observedEpoch);

    // Detailed variant distinguishing non-applicable memory types/reservations
    // from transient failures so callers can stop futile repeated queries.
    [[nodiscard]] QueryStatus QueryDirtySubPagesDetailed(const void* address, size_t sizeBytes,
        uint64_t consumerLastEpoch, std::vector<DirtyRange>& outDirtyRanges,
        uint64_t& observedEpoch, uint64_t* outAllocationBase = nullptr);

    // Zero-syscall check whether xmem.dll actively tracks [address, address + sizeBytes)
    // with MEM_WRITE_WATCH. Returns false when xmem is absent or range is untracked.
    [[nodiscard]] bool HasXmemWriteWatch(const void* address, size_t sizeBytes) noexcept;

    struct XmemPageRange {
        uintptr_t start = 0u;
        uintptr_t end = 0u;
        uintptr_t vadBase = 0u; // Optional AllocationBase for same-VAD gap coalescing.
    };

    // Single-owner submission-grouped drain across ALL live tracked xmem MEM_WRITE_WATCH
    // regions. Atomically drains Windows dirty bits via XMemCompatDrainAllWriteWatch,
    // stamps UmaPageEpochRadix::SharedInstance(), and mirrors dirty pages into this
    // journal's stripe history so all consumers (UMA buffers, flat-memory arenas, textures)
    // share one process-wide reset owner with zero lost dirty notifications.
    // Returns the post-drain UmaPageEpochRadix epoch (or 0 if xmem bulk drain unavailable).
    uint64_t DrainAllXmemToRadix(
        uint64_t* outRegionsQueried = nullptr,
        uint64_t* outDirtyPages = nullptr) noexcept;

    // Range-scoped submission-grouped drain across ONLY the supplied XMem
    // MEM_WRITE_WATCH CPU VA ranges (coalesced per overlapping span or compact
    // same-VAD gap <= 2 MiB and routed through read-only clean-probe single/multi-stripe
    // drains so clean spans avoid WRITE_WATCH_FLAG_RESET kernel lock contention and
    // dirty pages publish atomically to BOTH UmaPageEpochRadix and journal stripe history).
    // When outSpanSucceeded is non-empty (size >= ranges.size()), sets entry i to 1
    // iff ranges[i] drained cleanly so one freed buffer never invalidates siblings.
    // Returns the post-drain UmaPageEpochRadix epoch (or 0 if xmem unavailable).
    uint64_t DrainXmemRangesToRadix(
        std::span<const XmemPageRange> ranges,
        uint64_t* outRangesQueried = nullptr,
        uint64_t* outDirtyStripes = nullptr,
        bool* outAllSucceeded = nullptr,
        std::span<uint8_t> outSpanSucceeded = {}) noexcept;

    [[nodiscard]] size_t EstimatedMemoryBytes() const noexcept;

    [[nodiscard]] uint64_t CurrentEpoch() const noexcept {
        return askingSeq_.load(std::memory_order_acquire);
    }

    [[nodiscard]] static uint32_t ComputeStripeMask(uintptr_t startAddr, size_t sizeBytes) noexcept {
        if (!startAddr || sizeBytes == 0u) {
            return 0u;
        }
        if (sizeBytes >= kStripeBytes * kStripeCount) {
            return 0xFFFFFFFFu;
        }
        const uintptr_t endAddr = (sizeBytes > (static_cast<uintptr_t>(-1) - startAddr))
            ? static_cast<uintptr_t>(-1)
            : (startAddr + sizeBytes);
        if (endAddr <= startAddr) {
            return 0u;
        }
        const size_t first = static_cast<size_t>(startAddr / kStripeBytes);
        const size_t last = static_cast<size_t>((endAddr - 1u) / kStripeBytes);
        const size_t count = (last >= first) ? (last - first + 1u) : 1u;
        if (count >= kStripeCount) {
            return 0xFFFFFFFFu;
        }
        uint32_t mask = 0u;
        for (size_t i = 0u; i < count; ++i) {
            mask |= (uint32_t{1u} << static_cast<uint32_t>((first + i) % kStripeCount));
        }
        return mask;
    }

    [[nodiscard]] uint64_t StripeDirtyEpochSum(uint32_t stripeMask) const noexcept {
        uint64_t sum = 0ull;
        uint32_t m = stripeMask;
        while (m != 0u) {
            const unsigned idx = static_cast<unsigned>(std::countr_zero(m));
            m &= m - 1u;
            sum += stripes_[idx].dirtyEpoch.load(std::memory_order_acquire);
        }
        return sum;
    }

private:
    static constexpr size_t kStripeBytes = 2 * 1024 * 1024;
    static constexpr size_t kStripeCount = 32;
    using SubPageEpochs = std::array<uint64_t, kPageBytes / kSubPageBytes>;
    using WriteWatchPages = std::array<void*, kStripeBytes / kSubPageBytes>;

    struct Stripe {
        // Single-flight probe coordination: at most one kernel GetWriteWatch
        // syscall runs per stripe at a time, preventing 16-thread kernel
        // AddressCreationLock convoys and coalescing concurrent clean probes
        // into one linearizable syscall whose probe starts after waiters enter.
        SRWLOCK ask = SRWLOCK_INIT;
        CONDITION_VARIABLE probeCv = CONDITION_VARIABLE_INIT;
        bool probeInFlight = false;
        bool pendingActive = false;
        bool pendingUseXmem = false;
        bool completedBatchClean = false;
        uint32_t waiters = 0u;
        uintptr_t pendingStart = 0u;
        uintptr_t pendingEnd = 0u;
        uint64_t pendingBatchGen = 0ull;
        uint64_t completedBatchGen = 0ull;
        mutable std::shared_mutex history;
        // Last published global askingSeq_, not a count of dirty resets.
        std::atomic<uint64_t> dirtyEpoch{0ull};
        std::map<uintptr_t, SubPageEpochs> pages;
    };

    bool BindXmem();
    bool SampleStripe(uintptr_t start, uintptr_t end, bool useXmem,
                      WriteWatchPages& scratch, bool* outHadDirty = nullptr);
    enum class CleanProbeStatus : uint8_t {
        Failed = 0u,
        AllClean = 1u,
        HasDirty = 2u,
    };
    CleanProbeStatus ProbeXmemRangeCleanReadOnly(uintptr_t start, uintptr_t end) noexcept;
    bool SampleMultiStripeXmem(uintptr_t start, uintptr_t end,
                               uint64_t& ioSyscalls, bool* outHadDirty = nullptr,
                               bool skipInitialReadOnlyProbe = false);
    void AppendDirtyRanges(uintptr_t start, uintptr_t end, uintptr_t requestedStart,
                           uintptr_t requestedEnd, uint64_t lastEpoch,
                           std::vector<DirtyRange>& ranges);

    const bool allowNativeFallback_;
    std::atomic<bool> haveXmem_{false};
    std::once_flag bindOnce_;
    HMODULE xmem_ = nullptr;
    PfnXMemCompatHasWriteWatch has_ = nullptr;
    PfnXMemCompatQueryWriteWatch query_ = nullptr;
    PfnXMemCompatDrainAllWriteWatch drainAll_ = nullptr;
    std::mutex bulkDrainMutex_;
    std::atomic<uint64_t> askingSeq_{0};
    std::array<Stripe, kStripeCount> stripes_{};
};

// One-shot PAGE_READONLY write-detection guard (strictly NEVER PAGE_GUARD) for
// DualMappedKind0 (bit 62 + bit 63) 64 KiB streaming pages.
// - Controlled by PC_COMPAT_D3D12_RO_GUARD (default enabled; "0" disables).
// - First CPU write triggers a minimal lock-free VEH handler that restores
//   PAGE_READWRITE, marks the page dirty, and backs off automatically on hot
//   pages so there is zero fault storm.
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324)
#endif
class ScarlettReadOnlyPageGuard {
public:
    static constexpr size_t kPageBytes = 65536u;
    static constexpr size_t kMaxBatchArmPages = 128u; // Up to 8 MiB per single VirtualProtect
    static constexpr uint32_t kMaxXmemAliases = 8u;
    static constexpr size_t kFaultLogBits = 10u;
    static constexpr size_t kFaultLogSize = size_t{1u} << kFaultLogBits;
    static constexpr uint64_t kFaultLogSafetyMargin = 16ull;
    static constexpr uint32_t kFaultLogPageBits = 40u;
    static constexpr uint64_t kFaultLogPageMask = (uint64_t{1ull} << kFaultLogPageBits) - 1ull;
    static constexpr uint64_t kFaultLogTagModulus = 0xFFFFFFull;
    static_assert((kFaultLogSize & (kFaultLogSize - 1u)) == 0u);
    static constexpr uint32_t kUnknownPfnSlot = 0x1FFFFFu;
    static constexpr uint32_t kMaxFaultsBeforeBackoff = 4u;
    static constexpr uint64_t kFaultWindowMs = 4000ull;
    static constexpr uint64_t kReArmCooldownMs = 100ull;
    static constexpr uint64_t kBackedOffReArmCooldownMs = 5000ull;

    struct FaultPageRange {
        uint64_t firstPage64k = 0ull;
        uint64_t lastPage64k = 0ull;
        uint64_t altFirstPage64k = 0ull;
        uint64_t altLastPage64k = 0ull;
    };

    struct PageGuardState {
        bool armed = false;
        bool faulted = false;
        bool backedOff = false;
        bool backoffCooldownElapsed = false;
        bool faultCooldownActive = false;
        uint32_t faultCount = 0u;
        uint32_t pfnSlot = kUnknownPfnSlot;
        uint64_t epoch = 0ull;
        uint64_t lastVehFaultEpoch = 0ull;
    };

    struct XmemMappedPageGuardProof {
        uint64_t primaryPage = 0ull;
        uint64_t peerPage = 0ull;
        uint64_t aliasPages[kMaxXmemAliases]{};
        uint64_t aliasSetHash = 0ull;
        uint64_t physicalId = 0ull;
        uint64_t sectionMapEpoch = 0ull;
        uint64_t observedGlobalMapGen = 0ull;
        uint32_t pfnSlot = kUnknownPfnSlot;
        uint32_t writableAliasCount = 0u;
    };

    struct XmemRoDiagStats {
        uint64_t okAlias1 = 0ull;
        uint64_t okAlias2 = 0ull;
        uint64_t okAlias3Plus = 0ull;
        uint64_t failNoApi = 0ull;
        uint64_t failNoMap = 0ull;
        uint64_t failViewSz = 0ull;
        uint64_t failDefer = 0ull;
        uint64_t failUncomm = 0ull;
        uint64_t failChunk = 0ull;
        uint64_t failInvAlias = 0ull;
        uint64_t failOverAlias = 0ull;
        uint64_t failMaxArmed = 0ull;
        uint64_t failSlotFull = 0ull;
        uint64_t failCooldown = 0ull;
        uint64_t failNotRw = 0ull;
        uint64_t failVprot = 0ull;
        uint64_t failFaultedMid = 0ull;
        uint64_t failPostGen = 0ull;
    };

    [[nodiscard]] static constexpr uint32_t EncodeXmemPfnSlot(uint64_t physicalId) noexcept {
        const uint32_t slot = static_cast<uint32_t>((physicalId ^ (physicalId >> 21u)) & kUnknownPfnSlot);
        return (slot == kUnknownPfnSlot) ? (kUnknownPfnSlot - 1u) : slot;
    }

    [[nodiscard]] static uint64_t ComputeAliasSetHash(
        const uint64_t* aliasPages, uint32_t aliasCount) noexcept;

    static bool IsEnabled() noexcept;
    static ScarlettReadOnlyPageGuard& SharedInstance() noexcept;

    [[nodiscard]] XmemRoDiagStats SnapshotXmemRoDiagStats() const noexcept;
    void ResetXmemRoDiagStats() noexcept;

    // Queries xmem.dll for an authoritative physical PFN + exact mapped alias set
    // + striped section map epoch for a 64 KiB MEM_MAPPED page.
    [[nodiscard]] static bool QueryXmemMappedPageGuardProof(
        uint64_t candidatePage64k,
        XmemMappedPageGuardProof& outProof,
        uint32_t* outFailReason = nullptr) noexcept;

    enum class XmemArmStatus : uint8_t {
        Armed = 0u,
        NotXmemMapped = 1u,
        CooldownOrBackedOff = 2u,
        Failed = 3u,
    };

    // Arms PAGE_READONLY on a certified 1..kMaxXmemAliases XMem MEM_MAPPED page
    // ring (preserving multi-alias safety: >kMaxXmemAliases or concurrent remaps fail closed).
    [[nodiscard]] bool TryArmXmemMappedPage(
        uint64_t candidatePage64k,
        XmemMappedPageGuardProof& outProof,
        uint64_t& outArmedEpoch,
        XmemArmStatus* outStatus = nullptr) noexcept;

    // Batched contiguous single-alias XMem MEM_MAPPED arming: arms up to
    // min(maxPages, kMaxBatchArmPages) contiguous 64 KiB pages inside ONE
    // VirtualProtect(PAGE_READONLY) syscall (eliminating per-page TLB shootdowns
    // and VAD fragmentation). Returns the number of contiguous prefix pages
    // attempted/armed (>= 2 when batched, 0 to fall back to per-page arming).
    // Entries in outProofs[0..ret-1] with primaryPage != 0 were verified armed.
    [[nodiscard]] size_t TryArmContiguousXmemSingleAliasRun(
        uint64_t startPage64k,
        size_t maxPages,
        std::span<XmemMappedPageGuardProof> outProofs,
        uint64_t& outArmedEpoch,
        bool* outSawPrivateMemory = nullptr,
        size_t* outSkipUnarmablePages = nullptr) noexcept;

    // Batched contiguous MEM_PRIVATE arming: arms up to min(maxPages, kMaxBatchArmPages)
    // contiguous 64 KiB private PAGE_READWRITE pages in ONE VirtualProtect syscall.
    // Returns armed contiguous page count (>= 2 when batched, 0 for per-page fallback).
    [[nodiscard]] size_t TryArmContiguousPrivateRun(
        uint64_t startPage64k,
        size_t maxPages,
        uint64_t& outAllocationBase,
        uint64_t& outArmedEpoch) noexcept;

    // Strictly lock-free, zero-syscall XMem proof check against the slot's
    // already-published verified mapping generation (safe to call under locks).
    [[nodiscard]] bool TryVerifyXmemMappedPageLockFree(
        uint64_t primaryPage,
        uint32_t expectedPfnSlot,
        uint64_t expectedEpoch,
        uint64_t expectedPhysicalId,
        uint64_t expectedSectionMapEpoch,
        uint32_t expectedAliasCount,
        uint64_t expectedAliasSetHash,
        uint64_t curGen,
        uint64_t& outVerifiedGen) const noexcept;

    // Validates a certified 1..kMaxXmemAliases XMem MEM_MAPPED RO-guarded page.
    // Lock-free when XMem's global mapping generation is unchanged; otherwise
    // validates this page's striped section map epoch and exact alias set hash
    // and advances inOutObservedGlobalMapGen if untouched.
    [[nodiscard]] bool IsXmemMappedPageStillClean(
        uint64_t primaryPage,
        uint32_t expectedPfnSlot,
        uint64_t expectedEpoch,
        uint64_t expectedPhysicalId,
        uint64_t expectedSectionMapEpoch,
        uint32_t expectedAliasCount,
        uint64_t expectedAliasSetHash,
        uint64_t& inOutObservedGlobalMapGen) const noexcept;

    // Legacy 1..2-alias overload kept for callers storing only peerPage.
    [[nodiscard]] bool IsXmemMappedPageStillClean(
        uint64_t primaryPage,
        uint32_t expectedPfnSlot,
        uint64_t expectedEpoch,
        uint64_t expectedPhysicalId,
        uint64_t expectedSectionMapEpoch,
        uint64_t expectedPeerPage,
        uint64_t& inOutObservedGlobalMapGen) const noexcept;

    struct ContiguousXmemCheckBlock {
        uint64_t primaryPage = 0ull;
        uint32_t pfnSlot = kUnknownPfnSlot;
        uint64_t roEpoch = 0ull;
        uint64_t physicalId = 0ull;
        uint64_t sectionMapEpoch = 0ull;
        uint64_t aliasSetHash = 0ull;
        uint64_t observedGlobalMapGen = 0ull;
        uint64_t peerPage = 0ull;
        uint32_t aliasCount = 1u;
    };

    // Batched revalidation of up to kMaxBatchArmPages contiguous 1- or 2-alias
    // XMem RO-guarded pages across an XMem mapping generation bump in ONE XMem
    // lock acquisition, publishing verified proofs for lock-free sibling reuse.
    // Writes outStillClean[k] = 1 and outNewObservedGen[k] for every verified
    // clean page. Returns the number of entries checked.
    [[nodiscard]] size_t VerifyContiguousXmemSingleAliasRunClean(
        std::span<const ContiguousXmemCheckBlock> blocks,
        uint64_t curXmemGen,
        std::span<uint8_t> outStillClean,
        std::span<uint64_t> outNewObservedGen) const noexcept;

    // Arms PAGE_READONLY on primaryPage (and optional peerPage alias if distinct
    // and currently PAGE_READWRITE). Returns true and sets outArmedEpoch only if
    // the page is armed and clean when the call returns.
    [[nodiscard]] bool TryArmPage(
        uint64_t primaryPage,
        uint64_t peerPage,
        uint32_t pfnSlot,
        uint64_t& outArmedEpoch) noexcept;

    // Lock-free, zero-syscall check whether primaryPage is still armed at the
    // exact PFN slot and epoch observed during the last confirmed read/upload.
    [[nodiscard]] bool IsPageStillClean(
        uint64_t primaryPage,
        uint32_t expectedPfnSlot,
        uint64_t expectedEpoch) const noexcept;

    // Queries the AllocationBase of a 64 KiB MEM_PRIVATE MEM_COMMIT PAGE_READWRITE
    // (optionally PAGE_WRITECOMBINE) page (0 if not private/writable/64K-covered).
    [[nodiscard]] static uint64_t QueryPrivateWritableAllocationBase(
        uint64_t primaryPage) noexcept;

    // Like QueryPrivateWritableAllocationBase, but also accepts an already-armed
    // PAGE_READONLY private guard page so arena residency can attach to pages
    // already RO-guarded by UMA buffer refresh without falling back to WriteWatch.
    [[nodiscard]] static uint64_t QueryPrivateGuardableAllocationBase(
        uint64_t primaryPage) noexcept;

    // Validates a kind==0 private RO-guarded page by checking the lock-free slot
    // epoch AND verifying via VirtualQuery that the page is still MEM_PRIVATE,
    // MEM_COMMIT, PAGE_READONLY, and under the exact same AllocationBase (immune
    // to external VirtualFree/VirtualAlloc or VirtualProtect A-B-A reuse).
    [[nodiscard]] bool IsPrivatePageStillClean(
        uint64_t primaryPage,
        uint64_t expectedAllocationBase,
        uint64_t expectedEpoch) const noexcept;

    // Lock-free, zero-syscall snapshot of the guard slot state for primaryPage
    // (used to detect CPU write faults / backoff transitions without acquiring arm locks).
    [[nodiscard]] PageGuardState QueryPageState(uint64_t primaryPage) const noexcept;

    // Disarms any armed PAGE_READONLY pages overlapping [titleOrCpuVa, titleOrCpuVa + sizeBytes)
    // (including Pool A / Pool B peer aliases) and restores PAGE_READWRITE.
    // When applyCooldown is true (e.g. GPU readback publication targets), applies
    // fault-style re-arm cooldown to prevent Disarm(RW)<->Arm(RO) VirtualProtect ping-pong.
    void DisarmRange(uint64_t titleOrCpuVa, uint64_t sizeBytes, bool applyCooldown = false) noexcept;
    // Lost external write ranges: invalidate all existing guard proofs and
    // publish a wildcard in the existing fault ring, not a parallel cache.
    void DisarmAll() noexcept;

    [[nodiscard]] uint64_t FaultCount() const noexcept;

    // VEH-safe lock-free 512-entry exact fault/disarm log ring.
    // Tracks exact page addresses for overlapping clean-span invalidation.
    [[nodiscard]] uint64_t CurrentFaultLogSeq() const noexcept;
    [[nodiscard]] bool HasFaultOverlapRangesSince(
        uint64_t sinceSeq,
        uint64_t firstPage64k,
        uint64_t lastPage64k,
        uint64_t altFirstPage64k,
        uint64_t altLastPage64k,
        uint64_t* outObservedSeq = nullptr) const noexcept;
    // Single-pass multi-range overlap query returning a bitmask over [0, min(rangeCount, 64)).
    // Sets all valid range bits on ring overflow or in-flight writer slot.
    [[nodiscard]] uint64_t FaultOverlapMaskSince(
        uint64_t sinceSeq,
        const FaultPageRange* ranges,
        size_t rangeCount,
        uint64_t* outObservedSeq = nullptr) const noexcept;
    // Collect distinct 64 KiB faulted primary pages logged since sinceSeq overlapping
    // [firstPage64k, lastPage64k], [altFirstPage64k, altLastPage64k], or
    // [primaryFirst64k, primaryLast64k]. Returns false (fail-closed) on ring wrap,
    // wildcard sentinel, non-linear alias range, or > maxOut distinct pages.
    [[nodiscard]] bool CollectFaultPagesSince(
        uint64_t sinceSeq,
        uint64_t firstPage64k,
        uint64_t lastPage64k,
        uint64_t altFirstPage64k,
        uint64_t altLastPage64k,
        uint64_t primaryFirst64k,
        uint64_t primaryLast64k,
        uint64_t* outPrimaryPages64k,
        size_t maxOut,
        size_t& outCount,
        uint64_t* outObservedSeq = nullptr) const noexcept;

private:
    ScarlettReadOnlyPageGuard() noexcept = default;
    ~ScarlettReadOnlyPageGuard() = default;
    ScarlettReadOnlyPageGuard(const ScarlettReadOnlyPageGuard&) = delete;
    ScarlettReadOnlyPageGuard& operator=(const ScarlettReadOnlyPageGuard&) = delete;

    static constexpr size_t kSets = 65536u;
    static constexpr size_t kWays = 4u;
    static constexpr size_t kTotalSlots = kSets * kWays;
    static constexpr size_t kArmLockStripes = 64u;
    static constexpr size_t kCommitPageBytes = 4096u;

    struct Slot {
        std::atomic<uint64_t> pageAddr{0ull};
        std::atomic<uint64_t> peerPageAddr{0ull};
        std::atomic<uint64_t> meta{0ull};
        std::atomic<uint64_t> lastFaultTick{0ull};
        std::atomic<uint64_t> xmemProofEpoch{0ull};
        std::atomic<uint64_t> xmemProofDigest{0ull};
        std::atomic<uint64_t> xmemVerifiedGen{0ull};
        std::atomic<uint64_t> lastVehFaultEpoch{0ull};
    };
    static_assert(sizeof(Slot) == 64u);
    static constexpr size_t kTableBytes = kTotalSlots * sizeof(Slot);
    static constexpr size_t kSlotsPerCommitPage = kCommitPageBytes / sizeof(Slot);
    static constexpr size_t kSetsPerCommitPage = kSlotsPerCommitPage / kWays;
    static constexpr size_t kCommitPageCount = kTableBytes / kCommitPageBytes;
    static constexpr size_t kCommitWordCount = kCommitPageCount / 64u;
    static_assert((kCommitPageBytes % (sizeof(Slot) * kWays)) == 0u);
    static_assert((kTableBytes % kCommitPageBytes) == 0u);
    static_assert((kCommitPageCount % 64u) == 0u);

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324)
#endif
    struct FaultLogSlot {
        // Single 64-bit atomic packing (tag24 << 40) | pageIdx40:
        // - tag24 in [1, 0xFFFFFF] encodes the ring wrap generation for 1-based ticket t.
        // - pageIdx40 = page64k >> 16 (supports up to 56-bit VAs; 0 is a conservative
        //   wildcard sentinel if an address ever falls outside the 56-bit aligned domain).
        // Atomic single-word publication makes torn reads and stalled-writer clobbers
        // impossible under concurrent VEH faults.
        std::atomic<uint64_t> packed{0ull};
    };
    struct alignas(64) AlignedCursor {
        std::atomic<uint64_t> value{0ull};
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif

    static LONG CALLBACK VehHandler(EXCEPTION_POINTERS* exceptionInfo) noexcept;
    bool EnsureInitialized() noexcept;
    [[nodiscard]] bool IsSetCommitted(size_t setIdx) const noexcept;
    bool EnsureSetCommitted(Slot* table, size_t setIdx) noexcept;
    static size_t SetIndexForPage(uint64_t pageAddr) noexcept;
    static size_t ArmLockIndexForPage(uint64_t pageAddr) noexcept;
    Slot* FindSlotLockFree(Slot* table, uint64_t pageAddr) const noexcept;
    static constexpr uint64_t EncodeFaultLogTag(uint64_t ticket) noexcept {
        return ((ticket >> kFaultLogBits) % kFaultLogTagModulus) + 1ull;
    }
    static constexpr bool IsFaultLogTagNewer(uint64_t existingTag, uint64_t myTag) noexcept {
        if (existingTag == 0ull || existingTag == myTag) {
            return false;
        }
        const uint64_t dist = (existingTag > myTag)
            ? (existingTag - myTag)
            : (kFaultLogTagModulus - myTag + existingTag);
        return dist < (kFaultLogTagModulus >> 1u);
    }
    enum class RingArmFail : uint8_t {
        None = 0u,
        InvalidArgs = 1u,
        MaxArmed = 2u,
        SlotFull = 3u,
        Cooldown = 4u,
        NotRw = 5u,
        VprotFail = 6u,
        FaultedMid = 7u,
    };
    struct XmemRoDiagAtomics {
        std::atomic<uint64_t> okAlias1{0ull};
        std::atomic<uint64_t> okAlias2{0ull};
        std::atomic<uint64_t> okAlias3Plus{0ull};
        std::atomic<uint64_t> failNoApi{0ull};
        std::atomic<uint64_t> failNoMap{0ull};
        std::atomic<uint64_t> failViewSz{0ull};
        std::atomic<uint64_t> failDefer{0ull};
        std::atomic<uint64_t> failUncomm{0ull};
        std::atomic<uint64_t> failChunk{0ull};
        std::atomic<uint64_t> failInvAlias{0ull};
        std::atomic<uint64_t> failOverAlias{0ull};
        std::atomic<uint64_t> failMaxArmed{0ull};
        std::atomic<uint64_t> failSlotFull{0ull};
        std::atomic<uint64_t> failCooldown{0ull};
        std::atomic<uint64_t> failNotRw{0ull};
        std::atomic<uint64_t> failVprot{0ull};
        std::atomic<uint64_t> failFaultedMid{0ull};
        std::atomic<uint64_t> failPostGen{0ull};
    };

    void RecordFaultLogPage(uint64_t page64k) noexcept;
    void RecordFaultLogEntry(uint64_t primaryPage64k, uint64_t peerPage64k) noexcept;
    void DisarmSinglePageLocked(
        Slot* table, uint64_t pageAddr, bool bumpEpoch, bool applyCooldown = false) noexcept;
    void DisarmAndForceRestoreLocked(Slot* table, uint64_t pageAddr, bool bumpEpoch, bool forceRestoreRw) noexcept;
    void DisarmRingUnlocked(Slot* table, uint64_t startPage, bool applyCooldown = false) noexcept;
    void PublishXmemVerifiedProof(
        uint64_t primaryPage,
        uint32_t expectedPfnSlot,
        uint64_t expectedEpoch,
        uint64_t proofDigest,
        uint64_t verifiedGen) const noexcept;
    [[nodiscard]] bool TryArmPagesRing(
        const uint64_t* pages,
        size_t pageCount,
        uint32_t pfnSlot,
        uint64_t& outArmedEpoch,
        RingArmFail* outFail = nullptr) noexcept;
    [[nodiscard]] size_t TryArmContiguousSingleAliasCore(
        uint64_t startPage64k,
        size_t runPages,
        const uint32_t* pfnSlots,
        DWORD expectedMemoryType,
        DWORD expectedOrigProt,
        uint64_t expectedAllocBase,
        uint64_t& outArmedEpoch,
        uint8_t* outPageStillArmed) noexcept;

    std::once_flag initOnce_{};
    std::atomic<Slot*> slots_{nullptr};
    SRWLOCK commitLock_ = SRWLOCK_INIT;
    std::array<std::atomic<uint64_t>, kCommitWordCount> committedPages_{};
    void* vehHandle_ = nullptr;
    std::atomic<uint64_t> nextEpoch_{1ull};
    std::atomic<uint64_t> faultCount_{0ull};
    std::atomic<uint64_t> armedCount_{0ull};
    XmemRoDiagAtomics xmemDiag_{};
    AlignedCursor faultLogWriteCursor_{};
    std::array<FaultLogSlot, kFaultLogSize> faultLog_{};
    mutable std::array<SRWLOCK, kArmLockStripes> armLocks_{};
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

} // namespace pc_compat
