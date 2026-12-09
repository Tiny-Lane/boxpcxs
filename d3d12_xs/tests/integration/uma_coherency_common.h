#pragma once

// Shared fixtures, D3D12/XMem oracle helpers, and case-registration hooks for
// the decomposed UMA coherency, descriptor mirror, root binding, depth-twin,
// indirect-compute, and submission-plan regression suite.

#include "../../core/binding/binding_internal.h"
#include "../../core/binding/cmdlist_binding_internal.h"
#include "../../core/cmdlist/cmdlist_core_internal.h"
#include "../../core/queue_state/queue_async_sync.h"
#include "../../core/queue_state/queue_state_internal.h"
#include "../../core/translated_gfx/translated_gfx_internal.h"
#include "../../core/uma/uma_buffer_refresh.h"
#include "../../core/uma/uma_buffer_refresh_internal.h"
#include "../../core/uma/uma_native_root_cbv.h"
#include "../../descriptors/descriptor_test_access.h"
#include "../../memory/scarlett_backing_budget.h"
#include "../../memory/scarlett_memory_domains.h"
#include "../../memory/scarlett_resource_pool_core.h"
#include "../../memory/scarlett_texture_readback.h"
#include "../../memory/scarlett_translated_page_directory.h"
#include "../../memory/scarlett_writable_buffer_publication.h"
#include "../../memory/scarlett_writable_buffer_tiles.h"
#include "../../memory/scarlett_writable_buffer_use.h"
#include "../../memory/scarlett_write_watch_journal.h"
#include "../../scarlett_command_allocator.h"
#include "../../scarlett_fence_wait.h"
#include "../../scarlett_gpu_written_tracker.h"
#include "../../scarlett_resource_proxy.h"
#include "../../scarlett_resource_registry.h"
#include "../../scarlett_srv_backing.h"
#include "../../test_common_runner.h"
#include "../../translated/compute_resource_access.h"
#include "../../translated/translated_depth_plane_blit.h"
#include "../../translated/translated_runtime_helpers.h"
#include "../../uma_upload/uma_upload_memory.h"
#include "../../../common/scarlett_page_mapping_abi.h"
#include "../fixtures/buffer_readback_fixture.h"

#if defined(_M_X64) || defined(__x86_64__)
#include <nmmintrin.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <dxgi1_4.h>
#include <initializer_list>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace pc_compat::d3d12_internal::cmdlist3d::uma_internal {
UINT64 TrimIdleCmdListStagingPools(UINT64 targetUploadBytes, UINT64 targetReadbackBytes) noexcept;
void ReleaseCmdListStagingPoolsForDevice(ID3D12Device* device) noexcept;
} // namespace pc_compat::d3d12_internal::cmdlist3d::uma_internal

namespace pc_compat::d3d12_internal::queue_state_detail {
using MirrorSyncClockMsFn = UINT64 (*)() noexcept;
MirrorSyncClockMsFn SetMirrorSyncClockMsProvider(MirrorSyncClockMsFn fn) noexcept;
void ResetMirrorSyncCadenceState() noexcept;
} // namespace pc_compat::d3d12_internal::queue_state_detail

namespace pc_compat::scarlett_compute {
UINT64 SweepIdleUmaRootPoolsToBudget(bool trimActiveToBudget, UINT64 pressureTargetBytes = 0ull) noexcept;
} // namespace pc_compat::scarlett_compute

namespace pc_compat::uma_coherency_test {

using pc_compat::d3d12_internal::cmdlist_binding_detail::OptComputeListState;
using XMemVirtualAllocFn = PVOID(WINAPI*)(PVOID, SIZE_T, DWORD, ULONGLONG, DWORD);

inline constexpr int kTestRcPass = 0;
inline constexpr int kTestRcFail = 1;
inline constexpr int kTestRcBlocked = 2;
inline constexpr int kTestRcSkip = 3;

inline constexpr UINT kMirrorRawSourceBytes = 32u;
inline constexpr UINT64 kComputeRootScratchBytes = 4096ull;
inline constexpr uint32_t kGpuXmemDeps =
    pc_compat::test_runner::kDepGpu | pc_compat::test_runner::kDepXmem;

void SetXmemOverridePath(std::string path);
int ReturnTestSkip(const char* reason) noexcept;
int ReturnTestBlocked(const char* reason) noexcept;
HMODULE AcquirePinnedXMemModuleForTest() noexcept;
pc_compat::test_runner::CaseResult WrapLegacyCaseRc(int (*fn)());

inline pc_compat::test_runner::CaseSpec MakeCaseSpec(
    const char* id,
    const char* group,
    const char* extraGroups,
    uint32_t deps,
    bool defaultRun,
    bool mandatory,
    bool excludeFromAll,
    const char* desc,
    int (*fn)())
{
    pc_compat::test_runner::CaseSpec spec{};
    spec.id = id;
    spec.group = group;
    spec.extraGroups = extraGroups;
    spec.deps = deps;
    spec.defaultRun = defaultRun;
    spec.mandatory = mandatory;
    spec.excludeFromAllGroup = excludeFromAll;
    spec.description = desc;
    spec.run = [fn](const pc_compat::test_runner::CaseContext&) {
        return WrapLegacyCaseRc(fn);
    };
    return spec;
}

// Submission-plan and GPU-write publication test wrappers.
HRESULT PrepareTestUmaPrologueForLists(
    ID3D12Device* device,
    D3D12_COMMAND_LIST_TYPE queueType,
    std::span<const pc_compat::d3d12_internal::UmaSubmittedListKey> submittedLists,
    pc_compat::d3d12_internal::UmaBufferPrologueUpload& outUpload) noexcept;

void PublishTestSubmissionGpuWrites(
    ID3D12Device* device,
    std::span<const pc_compat::d3d12_internal::UmaSubmittedListKey> submittedLists) noexcept;

// Shared D3D12 device, root signature, shader compiler, and COM refcount helpers.
bool CreateOracleD3D12Device(Microsoft::WRL::ComPtr<ID3D12Device>& outDevice);
bool SerializeOracleRootSignature(
    ID3D12Device* device,
    const D3D12_ROOT_SIGNATURE_DESC& desc,
    Microsoft::WRL::ComPtr<ID3D12RootSignature>& outRoot);
bool CompileOracleCs50(const char* src, std::vector<uint8_t>& outBytecode);
bool CompileTestHlsl(
    const char* src,
    const char* name,
    std::vector<uint8_t>& outBytecode,
    const char* profile = "cs_5_0");
bool CompileUmaCopyComputeShader(std::vector<uint8_t>& outBytecode);
ULONG ProbeComRefCount(IUnknown* obj) noexcept;

// RAII VirtualAlloc guard with optional RO-guard disarm on exit.
// Allocation/free core is delegated to test_fixtures::ScopedVirtualAlloc;
// ptr/bytes mirror mem_ for callers that read .ptr directly, and the disarm
// step in Release (VirtualProtect, then DisarmRange, before freeing) is retained.
struct ScopedVirtualMem {
    void* ptr = nullptr;
    SIZE_T bytes = 0u;
    bool disarmRoGuard = false;

    ScopedVirtualMem() = default;
    ScopedVirtualMem(const ScopedVirtualMem&) = delete;
    ScopedVirtualMem& operator=(const ScopedVirtualMem&) = delete;

    bool Allocate(
        SIZE_T allocBytes,
        DWORD allocType = MEM_RESERVE | MEM_COMMIT,
        DWORD protect = PAGE_READWRITE,
        bool disarmOnExit = false) noexcept
    {
        Release();
        if (!mem_.Allocate(allocBytes, allocType, protect)) {
            return false;
        }
        ptr = mem_.Get();
        bytes = allocBytes;
        disarmRoGuard = disarmOnExit;
        return true;
    }

    void Release() noexcept
    {
        if (!ptr) {
            return;
        }
        if (disarmRoGuard && bytes > 0u) {
            DWORD oldProt = 0u;
            VirtualProtect(ptr, bytes, PAGE_READWRITE, &oldProt);
            pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().DisarmRange(
                reinterpret_cast<UINT64>(ptr), bytes);
        }
        mem_.Reset();
        ptr = nullptr;
        bytes = 0u;
        disarmRoGuard = false;
    }

    ~ScopedVirtualMem() noexcept { Release(); }

private:
    pc_compat::test_fixtures::ScopedVirtualAlloc mem_;
};

// Allocates virgin 64 KiB pages that have never been armed/backed-off by RO-guard.
struct VirginRoGuardAlloc {
    uint8_t* ptr = nullptr;
    SIZE_T bytes = 0u;

    VirginRoGuardAlloc() = default;
    VirginRoGuardAlloc(const VirginRoGuardAlloc&) = delete;
    VirginRoGuardAlloc& operator=(const VirginRoGuardAlloc&) = delete;

    bool Allocate(size_t num64kPages, uintptr_t startVa, uintptr_t searchSpan = 0x40000000ull) noexcept;
    void Release() noexcept;
    ~VirginRoGuardAlloc() noexcept { Release(); }
};

// Entry + exit cleanup for recycled D3D12 resource addresses and list keys.
struct ScopedUmaResourceHygiene {
    std::vector<ID3D12Resource*> resources;
    std::vector<const void*> listKeys;

    ScopedUmaResourceHygiene() = default;
    ScopedUmaResourceHygiene(
        std::initializer_list<ID3D12Resource*> resList,
        std::initializer_list<const void*> keyList = {})
    {
        for (ID3D12Resource* r : resList) {
            TrackResource(r);
        }
        for (const void* k : keyList) {
            TrackListKey(k);
        }
    }

    ScopedUmaResourceHygiene(const ScopedUmaResourceHygiene&) = delete;
    ScopedUmaResourceHygiene& operator=(const ScopedUmaResourceHygiene&) = delete;

    void TrackResource(ID3D12Resource* res)
    {
        if (!res) return;
        pc_compat::d3d12_internal::ForgetUmaRefreshedBuffer(res);
        pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(res);
        resources.push_back(res);
    }

    void TrackListKey(const void* key)
    {
        if (!key) return;
        pc_compat::d3d12_internal::ForgetUmaListRefs(key);
        listKeys.push_back(key);
    }

    ~ScopedUmaResourceHygiene() noexcept
    {
        for (const void* k : listKeys) {
            pc_compat::d3d12_internal::ForgetUmaListRefs(k);
        }
        for (ID3D12Resource* r : resources) {
            pc_compat::d3d12_internal::ForgetUmaRefreshedBuffer(r);
            pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(r);
        }
    }
};

// Shared direct-queue + fence + buffer creation fixture for GPU coherency oracles.
struct DirectQueueFixture {
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    UINT64 fenceVal = 0ull;

    // Releases process-global UMA prologue/staging references to this device
    // before the ComPtr members drop, mirroring ScarlettDevice teardown.
    ~DirectQueueFixture() noexcept;

    bool Init() noexcept;
    bool WaitQueue() noexcept;
    bool CreateBuffer(
        UINT64 bytes,
        D3D12_HEAP_TYPE heapType,
        D3D12_RESOURCE_STATES state,
        Microsoft::WRL::ComPtr<ID3D12Resource>& out,
        D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) noexcept;
};

// RAII callback resetter for ScarlettDescriptorBridge test setups.
struct ScopedMirrorCallbacksReset {
    pc_compat::ScarlettDescriptorBridge* bridge = nullptr;

    explicit ScopedMirrorCallbacksReset(pc_compat::ScarlettDescriptorBridge& b) noexcept
        : bridge(&b)
    {
    }
    ScopedMirrorCallbacksReset(const ScopedMirrorCallbacksReset&) = delete;
    ScopedMirrorCallbacksReset& operator=(const ScopedMirrorCallbacksReset&) = delete;
    ~ScopedMirrorCallbacksReset() noexcept
    {
        if (bridge) {
            bridge->SetDeferredUmaTexMaterializeCallback(nullptr, nullptr);
            bridge->SetPendingRawMaterializeCallback(nullptr, nullptr);
            bridge->SetCbvRestageCallback(nullptr, nullptr);
        }
    }
};

// Shared mirrored-heap + RO-guard test fixture for descriptor mirror & CBV cases.
struct MirroredHeapFixture {
    using Bridge = pc_compat::ScarlettDescriptorBridge;

    Microsoft::WRL::ComPtr<ID3D12Device> device;
    UINT descriptorInc = 0u;
    VirginRoGuardAlloc mirrorMem;
    UINT visSlotCount = 0u;
    UINT64 visBase = 0ull;
    std::shared_ptr<pc_compat::ScarlettSrvBackingResolver> srvBacking;
    std::unique_ptr<Bridge> bridge;
    std::unique_ptr<Bridge::Heap> visHeap;

    MirroredHeapFixture() = default;
    MirroredHeapFixture(const MirroredHeapFixture&) = delete;
    MirroredHeapFixture& operator=(const MirroredHeapFixture&) = delete;

    // Returns kTestRcPass on success, kTestRcSkip or kTestRcFail on failure.
    int Init(
        size_t mirror64kPages,
        uintptr_t startVa,
        bool withSrvBackingCbvRestage,
        const char* tag) noexcept;

    ~MirroredHeapFixture() noexcept;
};

// Shared deferred-mirror test decoder and GPU raw-SRV readback helpers.
struct DeferredMirrorTestDecoder {
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    ID3D12Resource* buffer = nullptr;
    UINT deferredProbes = 0u;

    void Attach(Bridge& bridge) noexcept;
    static HRESULT StageTexture(Bridge& bridge, SIZE_T slot) noexcept;
    static BOOL WINAPI HasWatch(LPCVOID base, SIZE_T bytes) noexcept;
    static BOOL WINAPI QueryWatch(
        PVOID base,
        SIZE_T bytes,
        PVOID* pages,
        ULONG_PTR* count,
        LPDWORD granularity,
        BOOL reset) noexcept;
};

bool ReadMirroredRawSrvWords(
    ID3D12Device* device,
    ID3D12DescriptorHeap* visible,
    std::span<const D3D12_GPU_DESCRIPTOR_HANDLE> handles,
    std::span<UINT32> values);

bool CreateMirrorRawSource(
    ID3D12Device* device,
    UINT32 pattern,
    Microsoft::WRL::ComPtr<ID3D12Resource>& source);

// Shared Compute Root / IA / Registry projection verification helpers.
bool CheckComputeRootSrv(
    pc_compat::d3d12_internal::binding_detail::ComputeRootVaResolveContext& ctx,
    UINT64 titleVa,
    ID3D12Resource* native,
    UINT64 remainingBytes,
    UINT64 nativeOffset = 0ull);

bool CheckComputeRootProjections(ID3D12Device* device, ID3D12Resource* native, UINT64 titleVa);
bool CheckInputAssemblerProjections(ID3D12Device* device, ID3D12Resource* native);
bool CheckRegistryRootResolveOptions(
    pc_compat::ScarlettResourceAddressRegistry& registry,
    UINT64 baseVa,
    ID3D12Resource* native);
bool CheckComputeRootUmaFallback(
    ID3D12Device* device,
    pc_compat::ScarlettResourceAddressRegistry& registry,
    ID3D12Resource* native);

// Behavioral translation-unit case registration hooks.
void RegisterUmaJournalAndRangesCases(std::vector<pc_compat::test_runner::CaseSpec>& cases);
void RegisterWriteWatchAndRoGuardCases(std::vector<pc_compat::test_runner::CaseSpec>& cases);
void RegisterGpuOwnershipAndReadbackCases(std::vector<pc_compat::test_runner::CaseSpec>& cases);
void RegisterRootBindingAndDescriptorsCases(std::vector<pc_compat::test_runner::CaseSpec>& cases);
void RegisterMirrorAndBindlessViewsCases(std::vector<pc_compat::test_runner::CaseSpec>& cases);
void RegisterDepthTwinsAndPsoIndirectCases(std::vector<pc_compat::test_runner::CaseSpec>& cases);
void RegisterRetirementAndSubmissionPlanCases(std::vector<pc_compat::test_runner::CaseSpec>& cases);
void RegisterProjectedAndAliasCoherencyCases(std::vector<pc_compat::test_runner::CaseSpec>& cases);
void RegisterC03P05BarriersStateCases(std::vector<pc_compat::test_runner::CaseSpec>& cases);
// DebugGpuContext (Debug Layer) cases must register last: once the Debug
// Layer is enabled, later hardware device creation in this process can fail
// after RO-guard fault-injection fixtures have run (0x887A0007, WARP fallback).
void RegisterDepthTwinPipelineStatisticsGuardCase(std::vector<pc_compat::test_runner::CaseSpec>& cases);

} // namespace pc_compat::uma_coherency_test
