#include "../integration/uma_coherency_common.h"

// Behavioral coverage: RO-guard hot sub-page partial slice re-arm, transient
// read-failure retry and adaptive RO backoff, sibling disarm preservation,
// >4 MiB XMem WriteWatch quiescent catch-up, direct-CBV and mirrored-heap
// RO-guard cold-skip/VEH breakout, TokenInspectCache cooldown, WB AVX2 hash
// + unaligned shadow pool, projected 24B gap preservation, and unaligned
// shared-tail WriteWatch guards (formerly Phase 10A, 12A, 18-21, and Phase 30
// Parts B/C/C2/N7d).

namespace pc_compat::uma_coherency_test {
namespace {

// Hot sub-page partial slice RO re-arm oracle.
int RunHotSubPagePartialSliceRoReArm()
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat::d3d12_internal;
    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = d3d12Dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d12Dll, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice || FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device.GetAddressOf())))) {
        return ReturnTestSkip("UMA-HOTSUB-RO-01 no D3D12 device");
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())))) {
        return 1;
    }
    HANDLE fenceEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fenceEvt) {
        return 1;
    }
    struct EventGuard { HANDLE h; ~EventGuard() { if (h) CloseHandle(h); } } evtGuard{fenceEvt};

    // > 2 MiB buffer (kSmallPageBufferCapBytes) forces 64 KiB pageShift (kLargePageShift) and RO-Guard eligibility.
    constexpr UINT64 kBufBytes = 4ull * 1024ull * 1024ull;
    void* cpuMem = VirtualAlloc(nullptr, kBufBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!cpuMem) {
        return 1;
    }
    struct MemGuard { void* p; ~MemGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } memGuard{cpuMem};
    auto* words = static_cast<uint32_t*>(cpuMem);
    constexpr size_t kSub0Word = 0u;
    constexpr size_t kSub1Word = 4096u / sizeof(uint32_t);
    constexpr size_t kSub8Word = 32768u / sizeof(uint32_t);
    words[kSub0Word] = 0x10101010u;
    words[kSub1Word] = 0x20202020u;
    words[kSub8Word] = 0x80808080u;

    D3D12_HEAP_PROPERTIES defHeap{};
    defHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_HEAP_PROPERTIES rbHeap{};
    rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bufDesc{};
    bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufDesc.Width = kBufBytes;
    bufDesc.Height = 1u;
    bufDesc.DepthOrArraySize = 1u;
    bufDesc.MipLevels = 1u;
    bufDesc.SampleDesc = {1u, 0u};
    bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> defBuf;
    ComPtr<ID3D12Resource> rbBuf;
    if (FAILED(device->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(defBuf.GetAddressOf()))) ||
        FAILED(device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(rbBuf.GetAddressOf())))) {
        return 1;
    }
    pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(defBuf.Get());
    struct LocalUmaForgetGuard {
        ID3D12Resource* res;
        ~LocalUmaForgetGuard() { if (res) ForgetUmaRefreshedBuffer(res); }
    } forgetGuard{defBuf.Get()};

    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf())))) {
        return 1;
    }
    std::vector<ComPtr<ID3D12Resource>> transfers;
    UINT64 fenceVal = 0ull;
    auto execAndReadWord = [&](UINT64 byteOff, uint32_t& outWord) -> bool {
        D3D12_RESOURCE_BARRIER toCopySrc{};
        toCopySrc.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopySrc.Transition = {defBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
        list->ResourceBarrier(1u, &toCopySrc);
        list->CopyBufferRegion(rbBuf.Get(), byteOff, defBuf.Get(), byteOff, sizeof(uint32_t));
        if (FAILED(list->Close())) {
            return false;
        }
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1u, lists);
        ++fenceVal;
        if (FAILED(queue->Signal(fence.Get(), fenceVal)) ||
            FAILED(fence->SetEventOnCompletion(fenceVal, fenceEvt)) ||
            WaitForSingleObject(fenceEvt, 10000u) != WAIT_OBJECT_0) {
            return false;
        }
        transfers.clear();
        void* mapped = nullptr;
        D3D12_RANGE rr{static_cast<SIZE_T>(byteOff), static_cast<SIZE_T>(byteOff + sizeof(uint32_t))};
        if (FAILED(rbBuf->Map(0u, &rr, &mapped)) || !mapped) {
            return false;
        }
        std::memcpy(&outWord, static_cast<const uint8_t*>(mapped) + byteOff, sizeof(uint32_t));
        D3D12_RANGE wr{0u, 0u};
        rbBuf->Unmap(0u, &wr);
        return SUCCEEDED(alloc->Reset()) && SUCCEEDED(list->Reset(alloc.Get(), nullptr));
    };

    UmaBufferRefreshContext ctx{};
    ctx.device = device.Get();
    ctx.cmdList = list.Get();
    ctx.transferResources = &transfers;
    ctx.listKey = list.Get();
    ctx.listGeneration = 1ull;

    // Step 1: initial full-page landing of page 0.
    auto r = RefreshUmaBufferRange(ctx, defBuf.Get(), reinterpret_cast<UINT64>(cpuMem), kBufBytes, 0ull, 65536ull);
    if (r.status != UmaBufferRefreshStatus::SyncedDefaultHeap) {
        std::puts("FAIL: UMA-HOTSUB-RO-01 initial landing did not sync");
        return 1;
    }
    uint32_t v = 0u;
    if (!execAndReadWord(0ull, v) || v != 0x10101010u) {
        std::puts("FAIL: UMA-HOTSUB-RO-01 initial readback mismatch");
        return 1;
    }

    // Step 2: first CPU mutation on page 0 promotes page 0 to hotSubPageHashes.
    words[kSub0Word] = 0x11111111u;
    ctx.listGeneration = 2ull;
    r = RefreshUmaBufferRange(ctx, defBuf.Get(), reinterpret_cast<UINT64>(cpuMem), kBufBytes, 0ull, 65536ull);
    if (r.status != UmaBufferRefreshStatus::SyncedDefaultHeap) {
        std::puts("FAIL: UMA-HOTSUB-RO-01 promotion mutation did not sync");
        return 1;
    }
    if (!execAndReadWord(0ull, v) || v != 0x11111111u) {
        std::puts("FAIL: UMA-HOTSUB-RO-01 promotion readback mismatch");
        return 1;
    }

    // Step 3: mutate both sub-page 1 (4096) and sub-page 8 (32768), then refresh ONLY
    // the partial sub-64 KiB slice [4096, 8192) immediately during the 100 ms fault cooldown
    // (must sync sub-page 1 without poisoning roArmFailCount), then after cooldown elapses
    // refresh the same partial slice again: RO-Guard re-arm must expand once to sync all
    // 16 sub-pages so sibling sub-page 8 is never left stale under an armed 64 KiB guard.
    words[kSub1Word] = 0x22222222u;
    words[kSub8Word] = 0x88888888u;
    ctx.listGeneration = 3ull;
    r = RefreshUmaBufferRange(ctx, defBuf.Get(), reinterpret_cast<UINT64>(cpuMem), kBufBytes, 4096ull, 4096ull);
    if (r.status != UmaBufferRefreshStatus::SyncedDefaultHeap) {
        std::puts("FAIL: UMA-HOTSUB-RO-01 partial-slice mutation did not sync");
        return 1;
    }
    if (!execAndReadWord(4096ull, v) || v != 0x22222222u) {
        std::printf("FAIL: UMA-HOTSUB-RO-01 immediate partial-slice readback mismatch (got 0x%08X)\n", v);
        return 1;
    }
    Sleep(160u);
    ctx.listGeneration = 4ull;
    r = RefreshUmaBufferRange(ctx, defBuf.Get(), reinterpret_cast<UINT64>(cpuMem), kBufBytes, 4096ull, 4096ull);
    if (r.status != UmaBufferRefreshStatus::SyncedDefaultHeap) {
        std::puts("FAIL: UMA-HOTSUB-RO-01 post-cooldown partial-slice RO re-arm did not sync sibling sub-page 8");
        return 1;
    }
    if (!execAndReadWord(32768ull, v) || v != 0x88888888u) {
        std::printf("FAIL: UMA-HOTSUB-RO-01 sibling sub-page 8 stale after partial-slice RO re-arm (got 0x%08X)\n", v);
        return 1;
    }

    // Step 4: 20 repeated partial-slice refreshes across fresh list generations must NOT
    // re-hash hotSubPageHashes; RO-Guard / CleanSpanEntry must keep them O(1) hash-free.
    const UmaBufferRefreshStats before = SnapshotUmaBufferRefreshStats();
    for (UINT64 gen = 5ull; gen < 25ull; ++gen) {
        ctx.listGeneration = gen;
        r = RefreshUmaBufferRange(ctx, defBuf.Get(), reinterpret_cast<UINT64>(cpuMem), kBufBytes, 4096ull, 4096ull);
        if (r.status != UmaBufferRefreshStatus::UpToDate) {
            std::printf("FAIL: UMA-HOTSUB-RO-01 expected UpToDate on clean partial refresh gen=%llu\n",
                static_cast<unsigned long long>(gen));
            return 1;
        }
    }
    const UmaBufferRefreshStats after = SnapshotUmaBufferRefreshStats();
    const UINT64 deltaHotSub = after.hashHotSubPages - before.hashHotSubPages;
    if (deltaHotSub != 0ull) {
        std::printf("FAIL: UMA-HOTSUB-RO-01 clean partial-slice loop hashed hotSub %llu times (expected 0)\n",
            static_cast<unsigned long long>(deltaHotSub));
        return 1;
    }

    // Step 5: subsequent CPU mutation to sub-page 1 must still fault RO-Guard and sync.
    words[kSub1Word] = 0x33333333u;
    ctx.listGeneration = 25ull;
    r = RefreshUmaBufferRange(ctx, defBuf.Get(), reinterpret_cast<UINT64>(cpuMem), kBufBytes, 4096ull, 4096ull);
    if (r.status != UmaBufferRefreshStatus::SyncedDefaultHeap) {
        std::puts("FAIL: UMA-HOTSUB-RO-01 post-rearm mutation did not sync");
        return 1;
    }
    if (!execAndReadWord(4096ull, v) || v != 0x33333333u) {
        std::printf("FAIL: UMA-HOTSUB-RO-01 post-rearm readback mismatch (got 0x%08X)\n", v);
        return 1;
    }
    std::puts("PASS: UMA-HOTSUB-RO-01 partial-slice hotSubPageHashes re-arms RO-Guard without stale sibling sub-pages or repeated hashing");
    return 0;
}

// Historical ID: Phase 10A (transient ReadTitleUmaRange retry and adaptive hot-block RO backoff).
int RunReadFailureRetryAndAdaptiveRoBackoff()
{
    using namespace pc_compat::d3d12_internal;
    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = d3d12Dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d12Dll, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice || FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device.GetAddressOf()))) || !device) {
        return ReturnTestSkip("PHASE10A-RO-01 no D3D12 device");
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())))) {
        return 1;
    }
    HANDLE fenceEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fenceEvt) return 1;
    struct EvtGuard { HANDLE h; ~EvtGuard() { if (h) CloseHandle(h); } } evtGuard{fenceEvt};

    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf())))) {
        return 1;
    }

    D3D12_HEAP_PROPERTIES defHeap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_HEAP_PROPERTIES rbHeap{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_RESOURCE_DESC rbDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 4096ull, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> rbBuf;
    if (FAILED(device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(rbBuf.GetAddressOf())))) {
        return 1;
    }

    UINT64 fenceVal = 0ull;
    auto submitAndReadWord = [&](UINT64 listId, HRESULT& outPrologueHr, uint32_t& outWord) -> bool {
        UmaBufferPrologueUpload prologue{};
        const UmaSubmittedListKey key{list.Get(), listId};
        outPrologueHr = PrepareTestUmaPrologueForLists(
            device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, std::span(&key, 1u), prologue);
        if (FAILED(outPrologueHr)) return false;
        ID3D12CommandList* batch[2]{};
        UINT n = 0u;
        if (prologue.list) batch[n++] = prologue.list.Get();
        batch[n++] = list.Get();
        queue->ExecuteCommandLists(n, batch);
        FinishUmaBufferPrologueUpload(prologue, /*nativeExecuted=*/true);
        ++fenceVal;
        if (FAILED(queue->Signal(fence.Get(), fenceVal)) ||
            FAILED(fence->SetEventOnCompletion(fenceVal, fenceEvt)) ||
            WaitForSingleObject(fenceEvt, 10000u) != WAIT_OBJECT_0) {
            return false;
        }
        prologue = {};
        void* mapped = nullptr;
        D3D12_RANGE rr{0u, 4u};
        if (FAILED(rbBuf->Map(0u, &rr, &mapped)) || !mapped) return false;
        std::memcpy(&outWord, mapped, sizeof(uint32_t));
        D3D12_RANGE wr{0u, 0u};
        rbBuf->Unmap(0u, &wr);
        return SUCCEEDED(alloc->Reset()) && SUCCEEDED(list->Reset(alloc.Get(), nullptr));
    };

    // Part 1: Transient ReadTitleUmaRange failure (#281 #3).
    {
        constexpr UINT64 kBufBytes = 128ull * 1024ull;
        constexpr UINT64 kBlk1Off = 65536ull;
        void* cpuMem = VirtualAlloc(nullptr, kBufBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!cpuMem) return 1;
        struct MemGuard { void* p; ~MemGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } memGuard{cpuMem};
        auto* words = static_cast<uint32_t*>(cpuMem);
        words[0] = 0x13572468u;
        words[kBlk1Off / 4u] = 0x2468ACE0u;

        D3D12_RESOURCE_DESC bufDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, kBufBytes, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> defBuf;
        if (FAILED(device->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &bufDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(defBuf.GetAddressOf())))) {
            return 1;
        }
        struct Cleanup {
            ID3D12Resource* res;
            ID3D12GraphicsCommandList* key;
            ~Cleanup() {
                if (key) ForgetUmaListRefs(key);
                if (res) ForgetUmaRefreshedBuffer(res);
            }
        } cleanup{defBuf.Get(), list.Get()};

        const UINT64 titleBase = reinterpret_cast<UINT64>(cpuMem);
        UmaBufferRefreshContext ctx{};
        ctx.device = device.Get();
        ctx.cmdList = list.Get();
        ctx.listKey = list.Get();
        ctx.deferGpuCopyToPrologue = true;
        ctx.deferSyncToSubmit = true;

        // Make block 1 transiently unreadable during Submit 1.
        DWORD oldProt = 0u;
        if (!VirtualProtect(static_cast<std::byte*>(cpuMem) + kBlk1Off, kBlk1Off, PAGE_NOACCESS, &oldProt)) {
            return 1;
        }
        ctx.listIdentity = 10001ull;
        ctx.listGeneration = 1ull;
        (void)RefreshUmaBufferRange(ctx, defBuf.Get(), titleBase, kBufBytes, 0ull, kBufBytes);
        list->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), 0ull, 4ull);
        if (FAILED(list->Close())) return 1;
        HRESULT phr = E_FAIL;
        uint32_t got = 0u;
        if (!submitAndReadWord(10001ull, phr, got) || phr != S_OK || got != 0x13572468u) {
            DWORD restoreDummy = 0u;
            (void)VirtualProtect(static_cast<std::byte*>(cpuMem) + kBlk1Off, kBlk1Off, oldProt, &restoreDummy);
            std::printf("FAIL: PHASE10A Part 1 Submit 1 block 0 failed (hr=0x%08lX got=0x%08X)\n",
                static_cast<unsigned long>(phr), got);
            return 1;
        }

        // Restore block 1 readability WITHOUT writing new CPU bytes or marking DirectStorage.
        DWORD restoreDummy = 0u;
        if (!VirtualProtect(static_cast<std::byte*>(cpuMem) + kBlk1Off, kBlk1Off, oldProt, &restoreDummy)) {
            return 1;
        }

        // Submit 2 MUST retry block 1 and upload 0x2468ACE0 (not permanently skipped!).
        ctx.listIdentity = 10002ull;
        ctx.listGeneration = 2ull;
        (void)RefreshUmaBufferRange(ctx, defBuf.Get(), titleBase, kBufBytes, 0ull, kBufBytes);
        list->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), kBlk1Off, 4ull);
        if (FAILED(list->Close())) return 1;
        if (!submitAndReadWord(10002ull, phr, got) || phr != S_OK || got != 0x2468ACE0u) {
            std::printf("FAIL: PHASE10A Part 1 Submit 2 block 1 permanently skipped! (hr=0x%08lX got=0x%08X)\n",
                static_cast<unsigned long>(phr), got);
            return 1;
        }

        // Submit 3 with no changes MUST be clean UpToDate (S_FALSE).
        ctx.listIdentity = 10003ull;
        ctx.listGeneration = 3ull;
        (void)RefreshUmaBufferRange(ctx, defBuf.Get(), titleBase, kBufBytes, 0ull, kBufBytes);
        list->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), kBlk1Off, 4ull);
        if (FAILED(list->Close())) return 1;
        if (!submitAndReadWord(10003ull, phr, got) || phr != S_FALSE || got != 0x2468ACE0u) {
            std::printf("FAIL: PHASE10A Part 1 Submit 3 expected clean S_FALSE (hr=0x%08lX got=0x%08X)\n",
                static_cast<unsigned long>(phr), got);
            return 1;
        }
    }

    // Part 2: Adaptive RO-guard fault backoff on hot large (> 256 KiB) buffer.
    {
        constexpr UINT64 kBigBytes = 512ull * 1024ull; // 8 x 64 KiB blocks (> 4-block threshold)
        void* cpuMem = VirtualAlloc(nullptr, kBigBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!cpuMem) return 1;
        struct MemGuard { void* p; ~MemGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } memGuard{cpuMem};
        auto* words = static_cast<uint32_t*>(cpuMem);
        for (size_t b = 0u; b < 8u; ++b) {
            words[(b * 65536u) / 4u] = static_cast<uint32_t>(0x3000u + b);
        }

        D3D12_RESOURCE_DESC bufDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, kBigBytes, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> defBuf;
        if (FAILED(device->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &bufDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(defBuf.GetAddressOf())))) {
            return 1;
        }
        struct Cleanup {
            ID3D12Resource* res;
            ID3D12GraphicsCommandList* key;
            UINT64 va;
            UINT64 bytes;
            ~Cleanup() {
                pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().DisarmRange(va, bytes);
                if (key) ForgetUmaListRefs(key);
                if (res) ForgetUmaRefreshedBuffer(res);
            }
        } cleanup{defBuf.Get(), list.Get(), reinterpret_cast<UINT64>(cpuMem), kBigBytes};

        const UINT64 titleBase = reinterpret_cast<UINT64>(cpuMem);
        UmaBufferRefreshContext ctx{};
        ctx.device = device.Get();
        ctx.cmdList = list.Get();
        ctx.listKey = list.Get();
        ctx.deferGpuCopyToPrologue = true;
        ctx.deferSyncToSubmit = true;

        // Initial submit arms all 8 blocks in a single batched VirtualProtect.
        ctx.listIdentity = 10101ull;
        ctx.listGeneration = 1ull;
        (void)RefreshUmaBufferRange(ctx, defBuf.Get(), titleBase, kBigBytes, 0ull, kBigBytes);
        list->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), 0ull, 4ull);
        if (FAILED(list->Close())) return 1;
        HRESULT phr = E_FAIL;
        uint32_t got = 0u;
        if (!submitAndReadWord(10101ull, phr, got) || phr != S_OK || got != 0x3000u) {
            std::printf("FAIL: PHASE10A Part 2 initial landing failed (hr=0x%08lX got=0x%08X)\n",
                static_cast<unsigned long>(phr), got);
            return 1;
        }

        // Write to block 0 -> triggers 1 VEH RO fault; then keep writing every submit after
        // waiting past kReArmCooldownMs so cooldown alone wouldn't block re-arm.
        words[0] = 0x4001u;
        ctx.listIdentity = 10102ull;
        ctx.listGeneration = 2ull;
        (void)RefreshUmaBufferRange(ctx, defBuf.Get(), titleBase, kBigBytes, 0ull, kBigBytes);
        list->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), 0ull, 4ull);
        if (FAILED(list->Close())) return 1;
        if (!submitAndReadWord(10102ull, phr, got) || phr != S_OK || got != 0x4001u) {
            return 1;
        }
        Sleep(160);
        const UINT64 faultsAfterFirst = SnapshotUmaBufferRefreshStats().roGuardFaults;
        for (uint32_t iter = 0u; iter < 3u; ++iter) {
            words[0] = 0x4002u + iter;
            ctx.listIdentity = 10103ull + iter;
            ctx.listGeneration = 3ull + iter;
            (void)RefreshUmaBufferRange(ctx, defBuf.Get(), titleBase, kBigBytes, 0ull, kBigBytes);
            list->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), 0ull, 4ull);
            if (FAILED(list->Close())) return 1;
            if (!submitAndReadWord(10103ull + iter, phr, got) || phr != S_OK || got != (0x4002u + iter)) {
                return 1;
            }
        }
        // Adaptive faultBackoff must prevent ANY extra RO re-arm / VEH fault while block 0 is hot!
        if (SnapshotUmaBufferRefreshStats().roGuardFaults != faultsAfterFirst) {
            std::printf("FAIL: PHASE10A Part 2 hot block re-armed and VEH-faulted!\n");
            return 1;
        }

        // Stop writing: after 2 clean passes (faultBackoff == 1 -> streak >= 2), block 0
        // cleanly re-arms RO-guard on the 3rd quiet submit and subsequent submits hit roClean!
        for (uint32_t q = 0u; q < 3u; ++q) {
            ctx.listIdentity = 10200ull + q;
            ctx.listGeneration = 10ull + q;
            (void)RefreshUmaBufferRange(ctx, defBuf.Get(), titleBase, kBigBytes, 0ull, kBigBytes);
            list->CopyBufferRegion(rbBuf.Get(), 0ull, defBuf.Get(), 0ull, 4ull);
            if (FAILED(list->Close())) return 1;
            if (!submitAndReadWord(10200ull + q, phr, got) || phr != S_FALSE || got != 0x4004u) {
                return 1;
            }
        }
        const auto pgAfterCold = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().QueryPageState(titleBase);
        if (!pgAfterCold.armed) {
            std::printf("FAIL: PHASE10A Part 2 cooled block did not re-arm RO-guard after clean passes\n");
            return 1;
        }
    }

    std::puts("PASS: PHASE10A-RO-01 transient ReadTitleUmaRange retry and adaptive hot-block RO backoff verified");
    return 0;
}

// Historical ID: Phase 12A (sibling DisarmRange/VEH indirect-arg preservation and >4 MiB XMem WW quiescent fast path).
int RunSiblingDisarmNoClobberAndLargeRingQuiescent()
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat::d3d12_internal;
    if (!pc_compat::ScarlettReadOnlyPageGuard::IsEnabled()) {
        return ReturnTestSkip("PHASE12A-VISUAL-CLOBBER RO-guard disabled");
    }
    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = d3d12Dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d12Dll, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice || FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device.GetAddressOf())))) {
        return ReturnTestSkip("PHASE12A-VISUAL-CLOBBER no D3D12 device");
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())))) {
        return 1;
    }
    HANDLE fenceEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fenceEvt) return 1;
    struct EvtGuard { HANDLE h; ~EvtGuard() { if (h) CloseHandle(h); } } evtGuard{fenceEvt};

    // Part 1: Shared 64 KiB page with Sibling A (+0x0000) and 8 KiB Buffer B (+0x1000..+0x3000)
    // whose page 1 (+0x2000, offset 4096 in Buffer B) holds CPU indirect-arg template (0,1,1)
    // and is GPU-written to (128,1,1) BEFORE Buffer B's first UMA refresh.
    // Pick a fresh 64 KiB page with zero prior RO-guard history so OS VA reuse from earlier
    // subtests cannot trigger 2nd-disarm backoff on Trigger A (eliminates 1-in-8 flake).
    constexpr SIZE_T kSharedPageBytes = 65536u;
    constexpr SIZE_T kProbePoolPages = 16u;
    constexpr UINT64 kBufBOffInPage = 4096ull;
    constexpr UINT64 kBufBBytes = 8192ull;
    constexpr UINT64 kArgOffInBufB = 4096ull;
    void* probePoolMem = VirtualAlloc(
        nullptr, kProbePoolPages * kSharedPageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!probePoolMem) return 1;
    struct MemGuard { void* p; ~MemGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } memGuard{probePoolMem};
    auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
    void* sharedMem = probePoolMem;
    for (SIZE_T pg = 0u; pg < kProbePoolPages; ++pg) {
        auto* const cand = static_cast<uint8_t*>(probePoolMem) + pg * kSharedPageBytes;
        const auto st = roGuard.QueryPageState(reinterpret_cast<UINT64>(cand));
        if (st.faultCount == 0u && !st.armed && !st.backedOff && !st.faultCooldownActive) {
            sharedMem = cand;
            break;
        }
    }
    auto* sharedWords = static_cast<uint32_t*>(sharedMem);
    // Pre-populate CPU indirect-arg template (0, 1, 1) at Buffer B + 4096 (+0x2000 in shared page).
    sharedWords[((kBufBOffInPage + kArgOffInBufB) / 4u) + 0u] = 0u;
    sharedWords[((kBufBOffInPage + kArgOffInBufB) / 4u) + 1u] = 1u;
    sharedWords[((kBufBOffInPage + kArgOffInBufB) / 4u) + 2u] = 1u;

    D3D12_HEAP_PROPERTIES defHeap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_HEAP_PROPERTIES upHeap{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_HEAP_PROPERTIES rbHeap{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_RESOURCE_DESC bufDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, kBufBBytes, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    D3D12_RESOURCE_DESC smallDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 4096ull, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> bufB, gpuSrcBuf, rbBuf;
    if (FAILED(device->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &bufDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(bufB.GetAddressOf()))) ||
        FAILED(device->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &smallDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(gpuSrcBuf.GetAddressOf()))) ||
        FAILED(device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &smallDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(rbBuf.GetAddressOf())))) {
        return 1;
    }
    {
        void* upPtr = nullptr;
        D3D12_RANGE noRead{0u, 0u};
        if (FAILED(gpuSrcBuf->Map(0u, &noRead, &upPtr)) || !upPtr) return 1;
        const uint32_t gpuArgs[3] = {128u, 1u, 1u};
        std::memcpy(upPtr, gpuArgs, sizeof(gpuArgs));
        gpuSrcBuf->Unmap(0u, nullptr);
    }

    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf())))) {
        return 1;
    }

    const UINT64 sharedPageVa = reinterpret_cast<UINT64>(sharedMem);
    const UINT64 bufBTitleVa = sharedPageVa + kBufBOffInPage;
    auto& gpuTracker = pc_compat::GpuWrittenResourceTracker::Instance();
    struct Cleanup {
        ID3D12Resource* res;
        ID3D12GraphicsCommandList* key;
        UINT64 pageVa;
        ~Cleanup() {
            pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().DisarmRange(pageVa, 65536ull);
            if (key) ForgetUmaListRefs(key);
            if (res) {
                ForgetUmaRefreshedBuffer(res);
                pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(res);
            }
        }
    } cleanup{bufB.Get(), list.Get(), sharedPageVa};

    UINT64 fenceVal = 0ull;
    auto submitAndReadArg0 = [&](UINT64 listId, HRESULT& outPrologueHr, uint32_t& outArg0) -> bool {
        UmaBufferPrologueUpload prologue{};
        const UmaSubmittedListKey key{list.Get(), listId};
        outPrologueHr = PrepareTestUmaPrologueForLists(
            device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, std::span(&key, 1u), prologue);
        if (FAILED(outPrologueHr)) return false;
        ID3D12CommandList* batch[2]{};
        UINT n = 0u;
        if (prologue.list) batch[n++] = prologue.list.Get();
        batch[n++] = list.Get();
        queue->ExecuteCommandLists(n, batch);
        FinishUmaBufferPrologueUpload(prologue, /*nativeExecuted=*/true);
        ++fenceVal;
        if (FAILED(queue->Signal(fence.Get(), fenceVal)) ||
            FAILED(fence->SetEventOnCompletion(fenceVal, fenceEvt)) ||
            WaitForSingleObject(fenceEvt, 10000u) != WAIT_OBJECT_0) {
            return false;
        }
        prologue = {};
        void* mapped = nullptr;
        D3D12_RANGE rr{0u, 12u};
        if (FAILED(rbBuf->Map(0u, &rr, &mapped)) || !mapped) return false;
        std::memcpy(&outArg0, mapped, sizeof(uint32_t));
        D3D12_RANGE wr{0u, 0u};
        rbBuf->Unmap(0u, &wr);
        return SUCCEEDED(alloc->Reset()) && SUCCEEDED(list->Reset(alloc.Get(), nullptr));
    };

    // Step 0: GPU writes (128, 1, 1) into Buffer B page 1 (+4096) and marks [4096, 8192) GPU-written.
    list->CopyBufferRegion(bufB.Get(), kArgOffInBufB, gpuSrcBuf.Get(), 0ull, 12ull);
    D3D12_RESOURCE_BARRIER toSrc{};
    toSrc.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toSrc.Transition = {bufB.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
    list->ResourceBarrier(1u, &toSrc);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, bufB.Get(), kArgOffInBufB, 12ull);
    if (FAILED(list->Close())) return 1;
    gpuTracker.MarkWritten(bufB.Get(), kArgOffInBufB, kBufBBytes);
    HRESULT phr = E_FAIL;
    uint32_t gotArg0 = 0u;
    if (!submitAndReadArg0(12000ull, phr, gotArg0) || gotArg0 != 128u) {
        std::printf("FAIL: PHASE12A Step 0 GPU write setup failed (got=%u)\n", gotArg0);
        return 1;
    }

    UmaBufferRefreshContext ctx{};
    ctx.device = device.Get();
    ctx.cmdList = list.Get();
    ctx.listKey = list.Get();
    ctx.deferGpuCopyToPrologue = true;
    ctx.deferSyncToSubmit = true;

    // Step 1: Land Buffer B and arm RO-guard on the shared 64 KiB page (seeding baseline hash
    // of CPU (0,1,1) on GPU-written page 1 WITHOUT uploading over GPU's (128,1,1)).
    for (uint32_t initPass = 0u; initPass < 3u && !roGuard.QueryPageState(sharedPageVa).armed; ++initPass) {
        ctx.listIdentity = 12001ull + initPass;
        ctx.listGeneration = 1ull + initPass;
        (void)RefreshUmaBufferRange(ctx, bufB.Get(), bufBTitleVa, kBufBBytes, 0ull, kBufBBytes);
        list->CopyBufferRegion(rbBuf.Get(), 0ull, bufB.Get(), kArgOffInBufB, 12ull);
        if (FAILED(list->Close())) return 1;
        if (!submitAndReadArg0(12001ull + initPass, phr, gotArg0) || phr != S_FALSE || gotArg0 != 128u) {
            std::printf("FAIL: PHASE12A Step 1 pass %u clobbered GPU indirect args (hr=0x%08lX got=%u)\n",
                initPass, static_cast<unsigned long>(phr), gotArg0);
            return 1;
        }
    }
    if (!roGuard.QueryPageState(sharedPageVa).armed) {
        std::puts("FAIL: PHASE12A Step 1 shared page did not arm RO-guard");
        return 1;
    }

    // Trigger A: Sibling Buffer A readback disarms the shared 64 KiB page and stamps ONLY [+0x0000..+0x1000).
    // Buffer B page 1 (+0x2000) MUST NOT treat DisarmRange as a CPU reclaim event or overwrite GPU's (128,1,1)!
    roGuard.DisarmRange(sharedPageVa, kSharedPageBytes, /*applyCooldown=*/true);
    MarkDirectStorageDirtyRange(sharedPageVa, 4096ull);
    ctx.listIdentity = 12005ull;
    ctx.listGeneration = 5ull;
    (void)RefreshUmaBufferRange(ctx, bufB.Get(), bufBTitleVa, kBufBBytes, 0ull, kBufBBytes);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, bufB.Get(), kArgOffInBufB, 12ull);
    if (FAILED(list->Close())) return 1;
    if (!submitAndReadArg0(12005ull, phr, gotArg0) || phr != S_FALSE || gotArg0 != 128u ||
        !gpuTracker.IsRangeWritten(bufB.Get(), kArgOffInBufB, 4096ull)) {
        std::printf("FAIL: PHASE12A Trigger A sibling DisarmRange clobbered GPU indirect args! (hr=0x%08lX got=%u)\n",
            static_cast<unsigned long>(phr), gotArg0);
        return 1;
    }

    // Re-arm Buffer B's shared page after cooldown + 2 clean passes (faultBackoff == 1).
    Sleep(static_cast<DWORD>(pc_compat::ScarlettReadOnlyPageGuard::kReArmCooldownMs + 60ull));
    for (uint32_t q = 0u; q < 4u && !roGuard.QueryPageState(sharedPageVa).armed; ++q) {
        ctx.listIdentity = 12010ull + q;
        ctx.listGeneration = 10ull + q;
        (void)RefreshUmaBufferRange(ctx, bufB.Get(), bufBTitleVa, kBufBBytes, 0ull, kBufBBytes);
        list->CopyBufferRegion(rbBuf.Get(), 0ull, bufB.Get(), kArgOffInBufB, 12ull);
        if (FAILED(list->Close())) return 1;
        if (!submitAndReadArg0(12010ull + q, phr, gotArg0) || phr != S_FALSE || gotArg0 != 128u) {
            return 1;
        }
    }
    if (!roGuard.QueryPageState(sharedPageVa).armed) {
        std::puts("FAIL: PHASE12A shared page did not re-arm before Trigger B");
        return 1;
    }

    // Trigger B: Real CPU VEH write to Sibling Buffer A at +0x0000 (Buffer B +0x2000 unchanged!).
    // Baseline hash seeded on arm prevents clobbering GPU's (128, 1, 1) with CPU's stale (0, 1, 1)!
    sharedWords[0] = 0x51B11A01u;
    ctx.listIdentity = 12020ull;
    ctx.listGeneration = 20ull;
    (void)RefreshUmaBufferRange(ctx, bufB.Get(), bufBTitleVa, kBufBBytes, 0ull, kBufBBytes);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, bufB.Get(), kArgOffInBufB, 12ull);
    if (FAILED(list->Close())) return 1;
    if (!submitAndReadArg0(12020ull, phr, gotArg0) || phr != S_FALSE || gotArg0 != 128u ||
        !gpuTracker.IsRangeWritten(bufB.Get(), kArgOffInBufB, 4096ull)) {
        std::printf("FAIL: PHASE12A Trigger B sibling VEH write clobbered GPU indirect args! (hr=0x%08lX got=%u)\n",
            static_cast<unsigned long>(phr), gotArg0);
        return 1;
    }

    // Trigger C: DirectStorage/CPU write to Buffer B page 1 (+0x2000) changing (0,1,1) -> (64,1,1)
    // MUST upload (64, 1, 1) and reclaim GPU-written ownership!
    sharedWords[((kBufBOffInPage + kArgOffInBufB) / 4u) + 0u] = 64u;
    MarkDirectStorageDirtyRange(bufBTitleVa + kArgOffInBufB, 4096ull);
    ctx.listIdentity = 12030ull;
    ctx.listGeneration = 30ull;
    (void)RefreshUmaBufferRange(ctx, bufB.Get(), bufBTitleVa, kBufBBytes, 0ull, kBufBBytes);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, bufB.Get(), kArgOffInBufB, 12ull);
    if (FAILED(list->Close())) return 1;
    if (!submitAndReadArg0(12030ull, phr, gotArg0) || phr != S_OK || gotArg0 != 64u ||
        gpuTracker.IsRangeWritten(bufB.Get(), kArgOffInBufB, 4096ull)) {
        std::printf("FAIL: PHASE12A Trigger C genuine CPU write to Buffer B did not reclaim! (hr=0x%08lX got=%u)\n",
            static_cast<unsigned long>(phr), gotArg0);
        return 1;
    }

    // Trigger D: While sharedPageVa remains DISARMED in RO-guard backoff (no VEH fault possible),
    // GPU re-writes (128, 1, 1) to Buffer B page 1:
    //   D1) Unchanged CPU RAM (64, 1, 1) MUST NOT clobber GPU's (128, 1, 1).
    //   D2) Subsequent genuine CPU write (64 -> 77) WITHOUT MarkDirectStorageDirtyRange or VEH
    //       MUST be detected via baseline-hash-diff, upload (77, 1, 1), and reclaim GPU ownership.
    D3D12_RESOURCE_BARRIER toDest{};
    toDest.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toDest.Transition = {bufB.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                         D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST};
    list->ResourceBarrier(1u, &toDest);
    list->CopyBufferRegion(bufB.Get(), kArgOffInBufB, gpuSrcBuf.Get(), 0ull, 12ull);
    list->ResourceBarrier(1u, &toSrc);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, bufB.Get(), kArgOffInBufB, 12ull);
    if (FAILED(list->Close())) return 1;
    gpuTracker.MarkWritten(bufB.Get(), kArgOffInBufB, kBufBBytes);
    if (!submitAndReadArg0(12039ull, phr, gotArg0) || gotArg0 != 128u ||
        roGuard.QueryPageState(sharedPageVa).armed) {
        std::printf("FAIL: PHASE12A Trigger D setup failed (got=%u armed=%d)\n",
            gotArg0, roGuard.QueryPageState(sharedPageVa).armed ? 1 : 0);
        return 1;
    }
    ctx.listIdentity = 12040ull;
    ctx.listGeneration = 40ull;
    (void)RefreshUmaBufferRange(ctx, bufB.Get(), bufBTitleVa, kBufBBytes, 0ull, kBufBBytes);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, bufB.Get(), kArgOffInBufB, 12ull);
    if (FAILED(list->Close())) return 1;
    if (!submitAndReadArg0(12040ull, phr, gotArg0) || phr != S_FALSE || gotArg0 != 128u ||
        !gpuTracker.IsRangeWritten(bufB.Get(), kArgOffInBufB, 4096ull) ||
        roGuard.QueryPageState(sharedPageVa).armed) {
        std::printf("FAIL: PHASE12A Trigger D1 unchanged CPU while disarmed clobbered GPU! (hr=0x%08lX got=%u)\n",
            static_cast<unsigned long>(phr), gotArg0);
        return 1;
    }
    sharedWords[((kBufBOffInPage + kArgOffInBufB) / 4u) + 0u] = 77u;
    ctx.listIdentity = 12041ull;
    ctx.listGeneration = 41ull;
    (void)RefreshUmaBufferRange(ctx, bufB.Get(), bufBTitleVa, kBufBBytes, 0ull, kBufBBytes);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, bufB.Get(), kArgOffInBufB, 12ull);
    if (FAILED(list->Close())) return 1;
    if (!submitAndReadArg0(12041ull, phr, gotArg0) || phr != S_OK || gotArg0 != 77u ||
        gpuTracker.IsRangeWritten(bufB.Get(), kArgOffInBufB, 4096ull)) {
        std::printf("FAIL: PHASE12A Trigger D2 CPU write while RO-guard disarmed did not reclaim! (hr=0x%08lX got=%u)\n",
            static_cast<unsigned long>(phr), gotArg0);
        return 1;
    }

    // Trigger E (R24 non-VEH DisarmRangeForReadback window coherency):
    // Re-arm sharedPageVa on a GPU-written buffer, disarm via non-VEH DisarmRangeForReadback
    // (no VEH fault recorded), then write CPU RAM (77 -> 88) inside the disarm window WITHOUT
    // MarkDirectStorageDirtyRange. Submit MUST catch the CPU write via baseline-hash-diff
    // (disarmedThisSubmit) instead of skipping under maySkipGpuWholeReadHash!
    list->ResourceBarrier(1u, &toDest);
    list->CopyBufferRegion(bufB.Get(), kArgOffInBufB, gpuSrcBuf.Get(), 0ull, 12ull);
    list->ResourceBarrier(1u, &toSrc);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, bufB.Get(), kArgOffInBufB, 12ull);
    if (FAILED(list->Close())) return 1;
    gpuTracker.MarkWritten(bufB.Get(), kArgOffInBufB, kBufBBytes);
    if (!submitAndReadArg0(12049ull, phr, gotArg0) || gotArg0 != 128u) {
        std::printf("FAIL: PHASE12A Trigger E GPU setup failed (got=%u)\n", gotArg0);
        return 1;
    }
    Sleep(static_cast<DWORD>(pc_compat::ScarlettReadOnlyPageGuard::kReArmCooldownMs + 60ull));
    for (uint32_t q = 0u; q < 6u && !roGuard.QueryPageState(sharedPageVa).armed; ++q) {
        ctx.listIdentity = 12050ull + q;
        ctx.listGeneration = 50ull + q;
        (void)RefreshUmaBufferRange(ctx, bufB.Get(), bufBTitleVa, kBufBBytes, 0ull, kBufBBytes);
        list->CopyBufferRegion(rbBuf.Get(), 0ull, bufB.Get(), kArgOffInBufB, 12ull);
        if (FAILED(list->Close())) return 1;
        if (!submitAndReadArg0(12050ull + q, phr, gotArg0) || phr != S_FALSE || gotArg0 != 128u) {
            std::printf("FAIL: PHASE12A Trigger E re-arm pass %u failed (hr=0x%08lX got=%u)\n",
                q, static_cast<unsigned long>(phr), gotArg0);
            return 1;
        }
    }
    if (!roGuard.QueryPageState(sharedPageVa).armed) {
        std::puts("FAIL: PHASE12A Trigger E shared page did not re-arm");
        return 1;
    }
    roGuard.DisarmRangeForReadback(sharedPageVa, kSharedPageBytes);
    sharedWords[((kBufBOffInPage + kArgOffInBufB) / 4u) + 0u] = 88u;
    ctx.listIdentity = 12060ull;
    ctx.listGeneration = 60ull;
    (void)RefreshUmaBufferRange(ctx, bufB.Get(), bufBTitleVa, kBufBBytes, 0ull, kBufBBytes);
    list->CopyBufferRegion(rbBuf.Get(), 0ull, bufB.Get(), kArgOffInBufB, 12ull);
    if (FAILED(list->Close())) return 1;
    if (!submitAndReadArg0(12060ull, phr, gotArg0) || phr != S_OK || gotArg0 != 88u ||
        gpuTracker.IsRangeWritten(bufB.Get(), kArgOffInBufB, 4096ull)) {
        std::printf("FAIL: PHASE12A Trigger E CPU write during non-VEH disarm window missed! (hr=0x%08lX got=%u)\n",
            static_cast<unsigned long>(phr), gotArg0);
        return 1;
    }

    // Part 2: >4 MiB XmemWriteWatch quiescent block epoch catch-up restores O(1) shared-lock fast path.
    HMODULE xmem = AcquirePinnedXMemModuleForTest();
    if (!xmem) {
        return ReturnTestSkip("PHASE12A Part 2 requires xmem.dll");
    }
    using XMemVirtAllocFn = PVOID(WINAPI*)(PVOID, SIZE_T, DWORD, ULONGLONG, DWORD);
    const auto xmemVirtAlloc = std::bit_cast<XMemVirtAllocFn>(GetProcAddress(xmem, "XMemVirtualAlloc"));
    if (!xmemVirtAlloc) {
        return ReturnTestBlocked("PHASE12A Part 2 XMemVirtualAlloc export missing");
    }
    {
        {
            constexpr SIZE_T kRingBytes = 6u * 1024u * 1024u;
            constexpr DWORD kXbox64kPages = 0x20000000u;
            constexpr ULONGLONG kXboxGraphics40Bit = 0x10000000000ull;
            void* ringMem = xmemVirtAlloc(
                nullptr, kRingBytes, MEM_RESERVE | MEM_COMMIT | kXbox64kPages,
                kXboxGraphics40Bit, PAGE_READWRITE);
            if (ringMem) {
                struct RingMemGuard { void* p; ~RingMemGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } rmGuard{ringMem};
                D3D12_RESOURCE_DESC ringDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, kRingBytes, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
                ComPtr<ID3D12Resource> ringBuf;
                if (SUCCEEDED(device->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &ringDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(ringBuf.GetAddressOf())))) {
                    struct RingBufCleanup {
                        ID3D12Resource* r;
                        ~RingBufCleanup() { if (r) ForgetUmaRefreshedBuffer(r); }
                    } rbClean{ringBuf.Get()};
                    auto* ringWords = static_cast<uint32_t*>(ringMem);
                    const UINT64 ringTitleVa = reinterpret_cast<UINT64>(ringMem);
                    ringWords[0] = 0x1001u;
                    // Submit 1: land full 6 MiB span.
                    ctx.listIdentity = 12101ull;
                    ctx.listGeneration = 101ull;
                    (void)RefreshUmaBufferRange(ctx, ringBuf.Get(), ringTitleVa, kRingBytes, 0ull, kRingBytes);
                    list->CopyBufferRegion(rbBuf.Get(), 0ull, ringBuf.Get(), 0ull, 4ull);
                    if (FAILED(list->Close()) || !submitAndReadArg0(12101ull, phr, gotArg0) || gotArg0 != 0x1001u) return 1;
                    // Dirty ONLY block 50 (+3.125 MiB), leaving blocks 0..49 & 51..95 clean.
                    ringWords[(50u * 65536u) / 4u] = 0x5050u;
                    ctx.listIdentity = 12102ull;
                    ctx.listGeneration = 102ull;
                    (void)RefreshUmaBufferRange(ctx, ringBuf.Get(), ringTitleVa, kRingBytes, 0ull, kRingBytes);
                    list->CopyBufferRegion(rbBuf.Get(), 0ull, ringBuf.Get(), 50ull * 65536ull, 4ull);
                    if (FAILED(list->Close()) || !submitAndReadArg0(12102ull, phr, gotArg0) || gotArg0 != 0x5050u) return 1;
                    // Submit 3 (no CPU writes): clean siblings caught up to quiescentPreEp on Submit 2,
                    // so Submit 3 MUST hit the O(1) shared-lock fast path!
                    const UINT64 shBefore = SnapshotUmaBufferRefreshStats().sharedLockHits;
                    ctx.listIdentity = 12103ull;
                    ctx.listGeneration = 103ull;
                    (void)RefreshUmaBufferRange(ctx, ringBuf.Get(), ringTitleVa, kRingBytes, 0ull, kRingBytes);
                    list->CopyBufferRegion(rbBuf.Get(), 0ull, ringBuf.Get(), 50ull * 65536ull, 4ull);
                    if (FAILED(list->Close()) || !submitAndReadArg0(12103ull, phr, gotArg0) || phr != S_FALSE || gotArg0 != 0x5050u) return 1;
                    const UINT64 shAfter = SnapshotUmaBufferRefreshStats().sharedLockHits;
                    if (shAfter <= shBefore) {
                        std::printf("FAIL: PHASE12A >4MiB XmemWriteWatch did not restore O(1) shared-lock fast path (sh=%llu->%llu)\n",
                            static_cast<unsigned long long>(shBefore), static_cast<unsigned long long>(shAfter));
                        return 1;
                    }
                }
            }
        }
    }

    std::puts("PASS: PHASE12A sibling DisarmRange/VEH indirect-arg preservation and >4MiB XmemWriteWatch quiescent fast path verified");
    return 0;
}

// Historical ID: Phase 18 (direct-CBV hybrid RO-guard O(1) cold skip, VEH mutation, pruning, and teardown disarm).
int RunDirectCbvRoGuardColdSkipAndMutation()
{
    using namespace pc_compat;
    using Bridge = ScarlettDescriptorBridge;

    if (!ScarlettReadOnlyPageGuard::IsEnabled()) {
        return ReturnTestSkip("PHASE18 RO-guard disabled");
    }
    // Declare cbvPages before fx so fx.visHeap always disarms RO-guard before VirtualFree on any return path.
    VirginRoGuardAlloc cbvPages[3];
    MirroredHeapFixture fx;
    const int initRc = fx.Init(/*mirror64kPages=*/8u, 0x2000000000ull, /*withSrvBackingCbvRestage=*/true, "PHASE18");
    if (initRc != kTestRcPass) {
        return initRc;
    }
    auto& roGuard = ScarlettReadOnlyPageGuard::SharedInstance();
    if (!cbvPages[0].Allocate(1u, 0x2040000000ull) ||
        !cbvPages[1].Allocate(1u, 0x2080000000ull) ||
        !cbvPages[2].Allocate(1u, 0x20C0000000ull)) {
        std::puts("FAIL: PHASE18 VirtualAlloc failed");
        return kTestRcFail;
    }

    // Seed 3 independent heap-backed CBV pages and install 6 direct title CBV slots:
    // slots 0 & 1 share (cbvPages[0], 256B) to test same-submit hash dedup;
    // slots 2 & 3 use cbvPages[1]; slots 4 & 5 use cbvPages[2].
    for (int p = 0; p < 3; ++p) {
        const uint32_t seed = 0x18000000u | static_cast<uint32_t>(p + 1);
        std::memcpy(cbvPages[p].ptr, &seed, sizeof(seed));
    }
    const UINT cbvSlots[6]{0u, 1u, 2u, 3u, 4u, 5u};
    const int cbvPageIdx[6]{0, 0, 1, 1, 2, 2};
    for (int i = 0; i < 6; ++i) {
        D3D12_CONSTANT_BUFFER_VIEW_DESC staged{};
        Bridge::CbvSnapshotPtr snap;
        const UINT64 titleAddr = reinterpret_cast<UINT64>(cbvPages[cbvPageIdx[i]].ptr);
        if (FAILED(fx.srvBacking->StageConstantBufferView(titleAddr, 256u, staged, snap)) || !snap ||
            FAILED(fx.bridge->CreateConstantBufferView(
                &staged, {static_cast<SIZE_T>(fx.visBase + UINT64{cbvSlots[i]} * fx.descriptorInc)},
                titleAddr, 256u, snap))) {
            std::puts("FAIL: PHASE18 title CBV creation failed");
            return 1;
        }
    }

    // 1. Initial sync establishes mirror sigs/hashes, then 3 clean submits must arm all 3 CBV pages RO.
    (void)fx.bridge->SyncTouchedMirroredHeapsForSubmission({nullptr, nullptr, fx.visSlotCount, false});
    for (int s = 0; s < 3; ++s) {
        const UINT synced = fx.bridge->SyncTouchedMirroredHeapsForSubmission({nullptr, nullptr, fx.visSlotCount, false});
        if (synced != 0u) {
            std::printf("FAIL: PHASE18 expected 0 synced on clean pass %d, got %u\n", s, synced);
            return 1;
        }
    }
    if (fx.visHeap->CbvRoArmedCount() != 3u) {
        std::printf("FAIL: PHASE18 expected 3 armed CBV RO pages, got %llu\n",
            static_cast<unsigned long long>(fx.visHeap->CbvRoArmedCount()));
        return 1;
    }
    for (int p = 0; p < 3; ++p) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(cbvPages[p].ptr, &mbi, sizeof(mbi)) == 0u ||
            (mbi.Protect & 0xFFu) != PAGE_READONLY) {
            std::printf("FAIL: PHASE18 cbvPages[%d] not PAGE_READONLY\n", p);
            return 1;
        }
    }

    // 2. Clean 4th submit hits O(1) cold-armed fast exit with 0 synced and pages still RO.
    if (fx.bridge->SyncTouchedMirroredHeapsForSubmission({nullptr, nullptr, fx.visSlotCount, false}) != 0u) {
        std::puts("FAIL: PHASE18 clean O(1) pass returned non-zero");
        return 1;
    }

    // 3. Raw CPU write to cbvPages[0] triggers VEH cleanly; next sync refreshes BOTH slots 0 & 1
    //    while cold cbvPages[1..2] remain PAGE_READONLY!
    const uint32_t mutatedWord = 0x18ABCDEFu;
    std::memcpy(cbvPages[0].ptr, &mutatedWord, sizeof(mutatedWord));
    const UINT refreshedShared = fx.bridge->SyncTouchedMirroredHeapsForSubmission({nullptr, nullptr, fx.visSlotCount, false});
    if (refreshedShared != 2u) {
        std::printf("FAIL: PHASE18 expected 2 refreshed slots sharing cbvPages[0], got %u\n", refreshedShared);
        return 1;
    }
    for (int p = 1; p < 3; ++p) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(cbvPages[p].ptr, &mbi, sizeof(mbi)) == 0u ||
            (mbi.Protect & 0xFFu) != PAGE_READONLY) {
            std::printf("FAIL: PHASE18 cold cbvPages[%d] lost PAGE_READONLY after cbvPages[0] write\n", p);
            return 1;
        }
    }

    // 4. Erasing both CBV slots referencing cbvPages[2] prunes & disarms cbvPages[2] on next sync.
    if (FAILED(fx.bridge->CreateConstantBufferView(nullptr, {static_cast<SIZE_T>(fx.visBase + 4ull * fx.descriptorInc)})) ||
        FAILED(fx.bridge->CreateConstantBufferView(nullptr, {static_cast<SIZE_T>(fx.visBase + 5ull * fx.descriptorInc)}))) {
        std::puts("FAIL: PHASE18 CBV erase failed");
        return 1;
    }
    (void)fx.bridge->SyncTouchedMirroredHeapsForSubmission({nullptr, nullptr, fx.visSlotCount, false});
    {
        MEMORY_BASIC_INFORMATION mbi2{};
        if (VirtualQuery(cbvPages[2].ptr, &mbi2, sizeof(mbi2)) == 0u ||
            (mbi2.Protect & 0xFFu) != PAGE_READWRITE ||
            roGuard.QueryPageState(reinterpret_cast<uint64_t>(cbvPages[2].ptr)).armed) {
            std::puts("FAIL: PHASE18 pruned cbvPages[2] was not disarmed back to PAGE_READWRITE");
            return 1;
        }
    }

    // 5. Heap::~Heap() disarms all remaining CBV RO-guarded pages back to PAGE_READWRITE.
    fx.visHeap.reset();
    for (int p = 0; p < 3; ++p) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(cbvPages[p].ptr, &mbi, sizeof(mbi)) == 0u ||
            (mbi.Protect & 0xFFu) != PAGE_READWRITE ||
            roGuard.QueryPageState(reinterpret_cast<uint64_t>(cbvPages[p].ptr)).armed) {
            std::printf("FAIL: PHASE18 Heap::~Heap() left cbvPages[%d] armed/RO\n", p);
            return 1;
        }
    }

    std::puts("PASS: PHASE18 direct-CBV hybrid RO-guard O(1) cold skip, VEH mutation, pruning, and teardown disarm verified");
    return 0;
}

// Historical ID: Phase 19 (TokenInspectCache partial-table mutation/invalidation and RO cooldown cleanHashStreak).
int RunTokenInspectCacheAndRoBackoff()
{
    using namespace pc_compat::d3d12_internal;
    using Microsoft::WRL::ComPtr;
    using Bridge = pc_compat::ScarlettDescriptorBridge;

    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = d3d12Dll
        ? std::bit_cast<decltype(&D3D12CreateDevice)>(GetProcAddress(d3d12Dll, "D3D12CreateDevice"))
        : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice ||
        FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf()))) ||
        !device) {
        return ReturnTestSkip("PHASE19 native D3D12 device unavailable");
    }

    D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf()))) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())))) {
        std::puts("FAIL: PHASE19 D3D12 queue/list/fence setup failed");
        return 1;
    }
    HANDLE fenceEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fenceEv) {
        return 1;
    }
    struct EvGuard19 {
        HANDLE h;
        ~EvGuard19() { if (h) CloseHandle(h); }
    } evGuard{fenceEv};
    UINT64 fenceVal = 0ull;

    struct PrivAlloc19 {
        uint8_t* ptr = nullptr;
        ~PrivAlloc19() { if (ptr) VirtualFree(ptr, 0u, MEM_RELEASE); }
    };
    const auto allocVirgin64k = [](PrivAlloc19& out, uintptr_t hint) -> bool {
        auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
        for (uintptr_t va = hint; va < hint + 0x10000000ull; va += 0x100000ull) {
            const auto st = roGuard.QueryPageState(static_cast<uint64_t>(va));
            if (st.armed || st.backedOff || st.faultCooldownActive || st.faultCount != 0u) {
                continue;
            }
            out.ptr = static_cast<uint8_t*>(VirtualAlloc(
                reinterpret_cast<void*>(va), 65536u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            if (out.ptr) {
                return true;
            }
        }
        out.ptr = static_cast<uint8_t*>(VirtualAlloc(nullptr, 65536u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        return out.ptr != nullptr;
    };

    // Part A: Per-token TokenInspectCache across partial table mutations (buffer SRV + Texture2D
    // NotBuffer + invalidation on descriptor replacement).
    {
        PrivAlloc19 memA, memB, memC;
        if (!allocVirgin64k(memA, 0x2200000000ull) ||
            !allocVirgin64k(memB, 0x2220000000ull) ||
            !allocVirgin64k(memC, 0x2240000000ull)) {
            std::puts("FAIL: PHASE19 Part A VirtualAlloc failed");
            return 1;
        }
        auto* const wordsA = reinterpret_cast<uint32_t*>(memA.ptr);
        auto* const wordsB = reinterpret_cast<uint32_t*>(memB.ptr);
        auto* const wordsC = reinterpret_cast<uint32_t*>(memC.ptr);
        wordsA[0] = 0x1900A001u;
        wordsB[0] = 0x1900B001u;
        wordsC[0] = 0x1900C001u;

        D3D12_HEAP_PROPERTIES defHp{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_HEAP_PROPERTIES rbHp{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 65536ull, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        D3D12_RESOURCE_DESC rbDesc = bd;
        rbDesc.Width = 256ull;
        D3D12_RESOURCE_DESC texDesc{};
        texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        texDesc.Width = 16ull;
        texDesc.Height = 16u;
        texDesc.DepthOrArraySize = 1u;
        texDesc.MipLevels = 1u;
        texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        texDesc.SampleDesc.Count = 1u;
        texDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

        ComPtr<ID3D12Resource> bufA, bufB, bufC, tex, rb;
        if (FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(bufA.GetAddressOf()))) ||
            FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(bufB.GetAddressOf()))) ||
            FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(bufC.GetAddressOf()))) ||
            FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &texDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(tex.GetAddressOf()))) ||
            FAILED(device->CreateCommittedResource(&rbHp, D3D12_HEAP_FLAG_NONE, &rbDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(rb.GetAddressOf())))) {
            std::puts("FAIL: PHASE19 Part A resource creation failed");
            return 1;
        }
        struct BufClean19 {
            ID3D12Resource* a;
            ID3D12Resource* b;
            ID3D12Resource* c;
            ID3D12GraphicsCommandList* l;
            ~BufClean19() {
                if (l) ForgetUmaListRefs(l);
                if (a) ForgetUmaRefreshedBuffer(a);
                if (b) ForgetUmaRefreshedBuffer(b);
                if (c) ForgetUmaRefreshedBuffer(c);
            }
        } cleanA{bufA.Get(), bufB.Get(), bufC.Get(), list.Get()};

        auto reg = pc_compat::ScarlettResourceAddressRegistry::Create();
        if (!reg) return 1;
        ComPtr<ID3D12Resource> pA, pB, pC;
        if (FAILED(pc_compat::ScarlettResource::Wrap(bufA.Get(), reinterpret_cast<UINT64>(memA.ptr), 65536ull, true, IID_PPV_ARGS(pA.GetAddressOf()), reg)) ||
            FAILED(pc_compat::ScarlettResource::Wrap(bufB.Get(), reinterpret_cast<UINT64>(memB.ptr), 65536ull, true, IID_PPV_ARGS(pB.GetAddressOf()), reg)) ||
            FAILED(pc_compat::ScarlettResource::Wrap(bufC.Get(), reinterpret_cast<UINT64>(memC.ptr), 65536ull, true, IID_PPV_ARGS(pC.GetAddressOf()), reg))) {
            std::puts("FAIL: PHASE19 Part A ScarlettResource::Wrap failed");
            return 1;
        }

        const UINT inc = static_cast<UINT>(sizeof(Bridge::CpuMirrorToken));
        std::vector<Bridge::CpuMirrorToken> cpuToks(8u), visToks(8u);
        const UINT64 cpuBase = reinterpret_cast<UINT64>(cpuToks.data());
        const UINT64 visBase = reinterpret_cast<UINT64>(visToks.data());
        Bridge bridge(device.Get());
        bridge.SetCpuCopyMirrorEnabled(true);
        Bridge::HeapOptions cpuOpts{}, visOpts{};
        cpuOpts.xboxCpu = {cpuBase, inc};
        cpuOpts.mirrorXboxCpu = true;
        visOpts.xboxCpu = {visBase, inc};
        visOpts.xboxGpu = {visBase, inc};
        visOpts.mirrorXboxCpu = true;
        D3D12_DESCRIPTOR_HEAP_DESC cpuHd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
        D3D12_DESCRIPTOR_HEAP_DESC visHd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
        std::unique_ptr<Bridge::Heap> cpuHeap, visHeap;
        if (FAILED(bridge.CreateHeap(cpuHd, cpuOpts, cpuHeap)) ||
            FAILED(bridge.CreateHeap(visHd, visOpts, visHeap))) {
            std::puts("FAIL: PHASE19 Part A CreateHeap failed");
            return 1;
        }

        D3D12_SHADER_RESOURCE_VIEW_DESC bufSrv{};
        bufSrv.Format = DXGI_FORMAT_R32_TYPELESS;
        bufSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        bufSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        bufSrv.Buffer.NumElements = 16384u;
        bufSrv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        D3D12_SHADER_RESOURCE_VIEW_DESC texSrv{};
        texSrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        texSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        texSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        texSrv.Texture2D.MipLevels = 1u;

        // CPU heap: [0]=bufA, [1]=tex, [2]=bufB, [3]=bufC.
        if (FAILED(bridge.CreateShaderResourceView(bufA.Get(), &bufSrv, {static_cast<SIZE_T>(cpuBase + 0ull * inc)})) ||
            FAILED(bridge.CreateShaderResourceView(tex.Get(), &texSrv, {static_cast<SIZE_T>(cpuBase + 1ull * inc)})) ||
            FAILED(bridge.CreateShaderResourceView(bufB.Get(), &bufSrv, {static_cast<SIZE_T>(cpuBase + 2ull * inc)})) ||
            FAILED(bridge.CreateShaderResourceView(bufC.Get(), &bufSrv, {static_cast<SIZE_T>(cpuBase + 3ull * inc)}))) {
            std::puts("FAIL: PHASE19 Part A CreateShaderResourceView failed");
            return 1;
        }
        // Visible table: [0]=bufA, [1]=tex, [2]=bufB.
        bridge.CopyDescriptorsSimple(3u, {static_cast<SIZE_T>(visBase)}, {static_cast<SIZE_T>(cpuBase)}, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        const auto submitAndRead3 = [&](UINT64 listId, uint32_t& outA, uint32_t& outB, uint32_t& outC) -> bool {
            list->CopyBufferRegion(rb.Get(), 0ull, bufA.Get(), 0ull, 4ull);
            list->CopyBufferRegion(rb.Get(), 4ull, bufB.Get(), 0ull, 4ull);
            list->CopyBufferRegion(rb.Get(), 8ull, bufC.Get(), 0ull, 4ull);
            if (FAILED(list->Close())) return false;
            UmaBufferPrologueUpload prologue{};
            ID3D12CommandList* execLists[2]{};
            UINT execCount = 0u;
            const UmaSubmittedListKey subKey{list.Get(), listId};
            const HRESULT phr = PrepareTestUmaPrologueForLists(
                device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT,
                std::span<const UmaSubmittedListKey>(&subKey, 1u), prologue);
            if (FAILED(phr)) return false;
            if (prologue.list) {
                execLists[execCount++] = prologue.list.Get();
            }
            execLists[execCount++] = list.Get();
            queue->ExecuteCommandLists(execCount, execLists);
            FinishUmaBufferPrologueUpload(prologue, /*nativeExecuted=*/true);
            ++fenceVal;
            if (FAILED(queue->Signal(fence.Get(), fenceVal))) return false;
            if (fence->GetCompletedValue() < fenceVal) {
                if (FAILED(fence->SetEventOnCompletion(fenceVal, fenceEv))) return false;
                WaitForSingleObject(fenceEv, INFINITE);
            }
            prologue = {};
            if (FAILED(alloc->Reset()) || FAILED(list->Reset(alloc.Get(), nullptr))) return false;
            void* mapped = nullptr;
            D3D12_RANGE rr{0u, 12u};
            if (FAILED(rb->Map(0u, &rr, &mapped)) || !mapped) return false;
            const auto* d = static_cast<const uint32_t*>(mapped);
            outA = d[0];
            outB = d[1];
            outC = d[2];
            D3D12_RANGE wr{0u, 0u};
            rb->Unmap(0u, &wr);
            return true;
        };

        UmaBufferRefreshContext tCtx{};
        tCtx.device = device.Get();
        tCtx.cmdList = list.Get();
        tCtx.listKey = list.Get();
        tCtx.resourceRegistry = reg.get();
        tCtx.deferGpuCopyToPrologue = true;
        tCtx.deferSyncToSubmit = true;

        // Pass 1: initial scan populates TokenInspectCache (bufA, tex=NotBuffer, bufB).
        tCtx.listIdentity = 19001ull;
        tCtx.listGeneration = 1ull;
        (void)RefreshTranslatedTableUmaBuffers(tCtx, &bridge, visBase, 3u);
        uint32_t rA = 0u, rB = 0u, rC = 0u;
        if (!submitAndRead3(19001ull, rA, rB, rC) || rA != 0x1900A001u || rB != 0x1900B001u) {
            std::printf("FAIL: PHASE19 Part A pass 1 mismatch (A=0x%08X B=0x%08X)\n", rA, rB);
            return 1;
        }

        // Pass 2: mutate ONLY slot 2 (bufB -> bufC) to force SimpleTableCache miss while
        // unchanged slots 0 (bufA) & 1 (tex) hit TokenInspectCache! Also mutate bufA & bufC contents.
        bridge.CopyDescriptorsSimple(
            1u, {static_cast<SIZE_T>(visBase + 2ull * inc)}, {static_cast<SIZE_T>(cpuBase + 3ull * inc)},
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        wordsA[0] = 0x1900A002u;
        wordsC[0] = 0x1900C002u;
        tCtx.listIdentity = 19002ull;
        tCtx.listGeneration = 2ull;
        (void)RefreshTranslatedTableUmaBuffers(tCtx, &bridge, visBase, 3u);
        if (!submitAndRead3(19002ull, rA, rB, rC) || rA != 0x1900A002u || rC != 0x1900C002u) {
            std::printf("FAIL: PHASE19 Part A partial-mutation TokenInspectCache hit mismatch (A=0x%08X C=0x%08X)\n", rA, rC);
            return 1;
        }

        // Pass 3: replace slot 0 in-place with a brand-new SRV for bufB (bumping recordsVersion / bridgeGen)
        // and verify TokenInspectCache invalidates cleanly and refreshes bufB!
        if (FAILED(bridge.CreateShaderResourceView(bufB.Get(), &bufSrv, {static_cast<SIZE_T>(visBase + 0ull * inc)}))) {
            std::puts("FAIL: PHASE19 Part A slot 0 replace failed");
            return 1;
        }
        wordsB[0] = 0x1900B003u;
        tCtx.listIdentity = 19003ull;
        tCtx.listGeneration = 3ull;
        (void)RefreshTranslatedTableUmaBuffers(tCtx, &bridge, visBase, 3u);
        if (!submitAndRead3(19003ull, rA, rB, rC) || rB != 0x1900B003u) {
            std::printf("FAIL: PHASE19 Part A post-replace invalidation mismatch (B=0x%08X)\n", rB);
            return 1;
        }
    }

    // Part B: WB RO-guard preserves cleanHashStreak across faultCooldownActive so the very
    // first clean submit after cooldown expires immediately re-arms PAGE_READONLY!
    if (!pc_compat::ScarlettReadOnlyPageGuard::IsEnabled()) {
        return ReturnTestSkip("PHASE19 Part B RO-guard disabled");
    }
    {
        PrivAlloc19 roMem;
        if (!allocVirgin64k(roMem, 0x2260000000ull)) {
            std::puts("FAIL: PHASE19 Part B VirtualAlloc failed");
            return 1;
        }
        auto* const words = reinterpret_cast<uint32_t*>(roMem.ptr);
        words[0] = 0x19B00001u;

        D3D12_HEAP_PROPERTIES defHp{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 65536ull, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> defBuf;
        if (FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(defBuf.GetAddressOf())))) {
            std::puts("FAIL: PHASE19 Part B buffer creation failed");
            return 1;
        }
        struct RoClean19 {
            ID3D12Resource* r;
            ID3D12GraphicsCommandList* l;
            ~RoClean19() {
                if (l) ForgetUmaListRefs(l);
                if (r) ForgetUmaRefreshedBuffer(r);
            }
        } roClean{defBuf.Get(), list.Get()};

        auto reg = pc_compat::ScarlettResourceAddressRegistry::Create();
        if (!reg) return 1;
        ComPtr<ID3D12Resource> proxy;
        const UINT64 baseVa = reinterpret_cast<UINT64>(roMem.ptr);
        if (FAILED(pc_compat::ScarlettResource::Wrap(defBuf.Get(), baseVa, 65536ull, true, IID_PPV_ARGS(proxy.GetAddressOf()), reg))) {
            return 1;
        }

        UmaBufferRefreshContext ctx{};
        ctx.device = device.Get();
        ctx.cmdList = list.Get();
        ctx.listKey = list.Get();
        ctx.resourceRegistry = reg.get();
        ctx.deferGpuCopyToPrologue = true;
        ctx.deferSyncToSubmit = true;

        const auto runSubmit = [&](UINT64 listId) -> bool {
            ctx.listIdentity = listId;
            ctx.listGeneration = listId;
            (void)RefreshUmaBufferRange(ctx, defBuf.Get(), baseVa, 65536ull, 0ull, 65536ull);
            if (FAILED(list->Close())) return false;
            UmaBufferPrologueUpload prologue{};
            const UmaSubmittedListKey subKey{list.Get(), listId};
            const HRESULT phr = PrepareTestUmaPrologueForLists(
                device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT,
                std::span<const UmaSubmittedListKey>(&subKey, 1u), prologue);
            if (FAILED(phr)) return false;
            if (prologue.list) {
                ID3D12CommandList* exec[1]{prologue.list.Get()};
                queue->ExecuteCommandLists(1u, exec);
                FinishUmaBufferPrologueUpload(prologue, /*nativeExecuted=*/true);
                ++fenceVal;
                if (FAILED(queue->Signal(fence.Get(), fenceVal))) return false;
                if (fence->GetCompletedValue() < fenceVal) {
                    if (FAILED(fence->SetEventOnCompletion(fenceVal, fenceEv))) return false;
                    WaitForSingleObject(fenceEv, INFINITE);
                }
                prologue = {};
            }
            return SUCCEEDED(alloc->Reset()) && SUCCEEDED(list->Reset(alloc.Get(), nullptr));
        };

        auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
        // Initial upload + 2 clean submits arm PAGE_READONLY.
        if (!runSubmit(19101ull) || !runSubmit(19102ull) || !runSubmit(19103ull) ||
            !roGuard.QueryPageState(baseVa).armed) {
            std::puts("FAIL: PHASE19 Part B failed to arm initial PAGE_READONLY");
            return 1;
        }
        // Trigger 1 VEH fault -> disarms page and activates faultCooldownActive (100ms) with faultBackoff=1.
        words[0] = 0x19B00002u;
        if (!runSubmit(19104ull)) return 1;
        // Run 2 clean submits IMMEDIATELY during cooldown (building cleanHashStreak >= 2 without resetting it!).
        if (!runSubmit(19105ull) || !runSubmit(19106ull)) return 1;
        // Wait past kReArmCooldownMs -> ONE single clean submit must immediately re-arm PAGE_READONLY!
        Sleep(static_cast<DWORD>(pc_compat::ScarlettReadOnlyPageGuard::kReArmCooldownMs + 100ull));
        if (!runSubmit(19107ull)) return 1;
        if (!roGuard.QueryPageState(baseVa).armed) {
            std::puts("FAIL: PHASE19 Part B cleanHashStreak was wiped during cooldown (did not re-arm in 1 submit)");
            return 1;
        }
    }

    std::puts("PASS: PHASE19 TokenInspectCache partial-table mutation/invalidation and RO cooldown cleanHashStreak preservation verified");
    return 0;
}

// Historical ID: Phase 20 (O(unarmed) mirror RO fast-skip, CRC32C rolling hash, and VEH breakout).
int RunMirrorRoUnarmedFastSkipAndMutation()
{
    using Microsoft::WRL::ComPtr;
    using Bridge = pc_compat::ScarlettDescriptorBridge;

    if (!pc_compat::ScarlettReadOnlyPageGuard::IsEnabled()) {
        return ReturnTestSkip("PHASE20 ScarlettReadOnlyPageGuard disabled");
    }

    const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = d3d12Dll
        ? std::bit_cast<decltype(&D3D12CreateDevice)>(GetProcAddress(d3d12Dll, "D3D12CreateDevice"))
        : nullptr;
    ComPtr<ID3D12Device> device;
    if (!createDevice ||
        FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf()))) ||
        !device) {
        return ReturnTestSkip("PHASE20 native D3D12 device unavailable");
    }

    auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
    constexpr UINT kPages = 8u;
    constexpr SIZE_T kBytes = SIZE_T{kPages} * 65536u;
    VirginRoGuardAlloc visMem;
    if (!visMem.Allocate(kPages, 0x2400000000ull, 0x20000000ull)) {
        std::puts("FAIL: PHASE20 VirtualAlloc failed");
        return kTestRcFail;
    }

    const UINT inc = static_cast<UINT>(sizeof(Bridge::CpuMirrorToken));
    const UINT visSlots = static_cast<UINT>(kBytes / sizeof(Bridge::CpuMirrorToken));
    const UINT64 visBase = reinterpret_cast<UINT64>(visMem.ptr);
    std::vector<Bridge::CpuMirrorToken> cpuToks(4u);
    const UINT64 cpuBase = reinterpret_cast<UINT64>(cpuToks.data());

    auto registry = pc_compat::ScarlettResourceAddressRegistry::Create();
    if (!registry) {
        std::puts("FAIL: PHASE20 create title address registry");
        return 1;
    }
    Bridge bridge(device.Get(), registry);
    bridge.SetCpuCopyMirrorEnabled(true);
    Bridge::HeapOptions cpuOpts{}, visOpts{};
    cpuOpts.xboxCpu = {cpuBase, inc};
    cpuOpts.mirrorXboxCpu = true;
    visOpts.xboxCpu = {visBase, inc};
    visOpts.xboxGpu = {visBase, inc};
    visOpts.mirrorXboxCpu = true;
    D3D12_DESCRIPTOR_HEAP_DESC cpuHd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
    D3D12_DESCRIPTOR_HEAP_DESC visHd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, visSlots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> cpuHeap, visHeap;
    if (FAILED(bridge.CreateHeap(cpuHd, cpuOpts, cpuHeap)) ||
        FAILED(bridge.CreateHeap(visHd, visOpts, visHeap)) || !visHeap) {
        std::puts("FAIL: PHASE20 CreateHeap failed");
        return 1;
    }

    D3D12_HEAP_PROPERTIES defHp{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 4096ull, 1u, 1u, 1u,
        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> buf0, buf1;
    if (FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(buf0.GetAddressOf()))) ||
        FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(buf1.GetAddressOf())))) {
        std::puts("FAIL: PHASE20 buffer creation failed");
        return 1;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = DXGI_FORMAT_R32_TYPELESS;
    srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDesc.Buffer.NumElements = 1024u;
    srvDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    if (FAILED(bridge.CreateShaderResourceView(buf0.Get(), &srvDesc, {static_cast<SIZE_T>(cpuBase + 0ull * inc)})) ||
        FAILED(bridge.CreateShaderResourceView(buf1.Get(), &srvDesc, {static_cast<SIZE_T>(cpuBase + 1ull * inc)}))) {
        std::puts("FAIL: PHASE20 CreateShaderResourceView failed");
        return 1;
    }

    // 8 x 64 KiB = 16,384 title slots -> DirectVisibleCount() == 8,192 (4 full 64 KiB RO blocks).
    const UINT expectedBlocks = static_cast<UINT>(
        (static_cast<SIZE_T>(visHeap->DirectVisibleCount()) * sizeof(Bridge::CpuMirrorToken)) / 65536u);
    if (expectedBlocks < 4u) {
        std::printf("FAIL: PHASE20 unexpected DirectVisibleCount=%u (blocks=%u)\n",
            visHeap->DirectVisibleCount(), expectedBlocks);
        return 1;
    }

    // 1. Initial sync + 2 quiet submits arm all direct-visible mirror blocks -> unarmed list becomes empty.
    (void)bridge.SyncTouchedMirroredHeapsForSubmission({nullptr, nullptr, visSlots, false});
    for (int s = 0; s < 2; ++s) {
        if (bridge.SyncTouchedMirroredHeapsForSubmission({nullptr, nullptr, visSlots, false}) != 0u) {
            std::printf("FAIL: PHASE20 expected 0 synced on quiet pass %d\n", s);
            return 1;
        }
    }
    if (visHeap->MirrorRoArmedCount() != expectedBlocks || visHeap->MirrorRoUnarmedCount() != 0u) {
        std::printf("FAIL: PHASE20 expected %u armed / 0 unarmed, got %llu / %zu\n",
            expectedBlocks, static_cast<unsigned long long>(visHeap->MirrorRoArmedCount()),
            visHeap->MirrorRoUnarmedCount());
        return 1;
    }

    // 2. Clean submit on 0-iteration O(unarmed) fast path returns 0 and keeps all blocks armed.
    if (bridge.SyncTouchedMirroredHeapsForSubmission({nullptr, nullptr, visSlots, false}) != 0u ||
        visHeap->MirrorRoArmedCount() != expectedBlocks || visHeap->MirrorRoUnarmedCount() != 0u) {
        std::puts("FAIL: PHASE20 0-iteration O(unarmed) fast path failed");
        return 1;
    }

    // 3. Raw CPU memcpy into armed block 0 triggers VEH disarm on block 0.
    std::memcpy(visMem.ptr + 0u * sizeof(Bridge::CpuMirrorToken), &cpuToks[0], sizeof(Bridge::CpuMirrorToken));
    const UINT s3 = bridge.SyncTouchedMirroredHeapsForSubmission({nullptr, nullptr, visSlots, false});
    if (s3 < 1u || visHeap->MirrorRoArmedCount() != (expectedBlocks - 1u) || visHeap->MirrorRoUnarmedCount() != 1u) {
        std::printf("FAIL: PHASE20 block 0 VEH mutation failed (synced=%u armed=%llu unarmed=%zu)\n",
            s3, static_cast<unsigned long long>(visHeap->MirrorRoArmedCount()),
            visHeap->MirrorRoUnarmedCount());
        return 1;
    }

    // 4. Raw CPU memcpy into already-unarmed block 0 (slot 1) MUST be caught by the O(unarmed)
    //    fast path while remaining direct-visible blocks stay PAGE_READONLY armed!
    std::memcpy(visMem.ptr + 1u * sizeof(Bridge::CpuMirrorToken), &cpuToks[1], sizeof(Bridge::CpuMirrorToken));
    const UINT s4 = bridge.SyncTouchedMirroredHeapsForSubmission({nullptr, nullptr, visSlots, false});
    if (s4 < 1u || visHeap->MirrorRoArmedCount() != (expectedBlocks - 1u) || visHeap->MirrorRoUnarmedCount() != 1u) {
        std::printf("FAIL: PHASE20 O(unarmed) fast path missed unarmed block 0 write (synced=%u armed=%llu unarmed=%zu)\n",
            s4, static_cast<unsigned long long>(visHeap->MirrorRoArmedCount()),
            visHeap->MirrorRoUnarmedCount());
        return 1;
    }

    // 5. Raw CPU memcpy into armed block 2 (slot 2 * 2048 = 4096) breaks out of O(unarmed) fast path
    //    via VEH fault, syncs slot 4096, and updates summary to (expectedBlocks - 2) armed / 2 unarmed!
    std::memcpy(visMem.ptr + (2u * 2048u) * sizeof(Bridge::CpuMirrorToken), &cpuToks[0], sizeof(Bridge::CpuMirrorToken));
    const UINT s5 = bridge.SyncTouchedMirroredHeapsForSubmission({nullptr, nullptr, visSlots, false});
    if (s5 < 1u || visHeap->MirrorRoArmedCount() != (expectedBlocks - 2u) || visHeap->MirrorRoUnarmedCount() != 2u) {
        std::printf("FAIL: PHASE20 armed block 2 VEH breakout failed (synced=%u armed=%llu unarmed=%zu)\n",
            s5, static_cast<unsigned long long>(visHeap->MirrorRoArmedCount()),
            visHeap->MirrorRoUnarmedCount());
        return 1;
    }

    // A placed mirror must publish the title's view start to t251, even when the
    // native descriptor starts at zero on a raw alignment shadow.
    auto uavBufferDesc = bd;
    uavBufferDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ComPtr<ID3D12Resource> uavBuffer;
    if (FAILED(device->CreateCommittedResource(
            &defHp, D3D12_HEAP_FLAG_NONE, &uavBufferDesc, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(uavBuffer.GetAddressOf())))) {
        std::puts("FAIL: PHASE20 view address fixture");
        return 1;
    }
    constexpr UINT64 kTitleBufferVa = 0x2B20000000ull;
    auto uavRegistration = registry->Register(kTitleBufferVa, bd.Width, uavBuffer.Get(), &uavBufferDesc);
    if (!uavRegistration.Valid() || kTitleBufferVa == uavBuffer->GetGPUVirtualAddress()) {
        std::puts("FAIL: PHASE20 distinct title buffer address");
        return 1;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC structuredUav{};
    structuredUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    structuredUav.Buffer.FirstElement = 1u;
    structuredUav.Buffer.NumElements = 64u;
    structuredUav.Buffer.StructureByteStride = 16u;
    D3D12_UNORDERED_ACCESS_VIEW_DESC rawUav{};
    rawUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    rawUav.Format = DXGI_FORMAT_R32_TYPELESS;
    rawUav.Buffer.FirstElement = 3u;
    rawUav.Buffer.NumElements = 64u;
    rawUav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    if (FAILED(bridge.CreateUnorderedAccessView(
            uavBuffer.Get(), nullptr, &structuredUav, {static_cast<SIZE_T>(cpuBase + 2ull * inc)})) ||
        FAILED(bridge.CreateUnorderedAccessView(
            uavBuffer.Get(), nullptr, &rawUav, {static_cast<SIZE_T>(cpuBase + 3ull * inc)}))) {
        std::puts("FAIL: PHASE20 create view address descriptors");
        return 1;
    }
    constexpr UINT kViewAddressSlot = 2u;
    const auto publishMirror = [&](const Bridge::CpuMirrorToken& token) {
        std::memcpy(visMem.ptr + kViewAddressSlot * sizeof(token), &token, sizeof(token));
        return bridge.SyncTouchedMirroredHeapsForSubmission({nullptr, nullptr, visSlots, false}) != 0u;
    };
    if (!publishMirror(cpuToks[3])) {
        std::puts("FAIL: PHASE20 mirror before first t251 binding");
        return 1;
    }
    // Graphics may bind t251 before any translated compute dispatch.
    const auto viewAddresses = Bridge::AcquireLiveViewAddressBufferByNativeHeap(visHeap->NativeVisibleHeap());
    if (!viewAddresses) {
        std::puts("FAIL: PHASE20 live view address buffer");
        return 1;
    }
    const auto checkAddress = [&](uint64_t expected) {
        const D3D12_RANGE readRange{kViewAddressSlot * sizeof(uint64_t), (kViewAddressSlot + 1u) * sizeof(uint64_t)};
        void* mapped = nullptr;
        if (FAILED(viewAddresses->Map(0u, &readRange, &mapped)) || !mapped) return false;
        const uint64_t actual = static_cast<const uint64_t*>(mapped)[kViewAddressSlot];
        const D3D12_RANGE noWrite{0u, 0u};
        viewAddresses->Unmap(0u, &noWrite);
        if (actual == expected) return true;
        std::printf("FAIL: PHASE20 view address published %llx expected %llx\n",
            static_cast<unsigned long long>(actual), static_cast<unsigned long long>(expected));
        return false;
    };
    if (!checkAddress(kTitleBufferVa + 12u) ||
        !publishMirror(cpuToks[2]) || !checkAddress(kTitleBufferVa + 16u) ||
        !publishMirror(cpuToks[3]) || !checkAddress(kTitleBufferVa + 12u) ||
        !publishMirror({}) || !checkAddress(0ull)) {
        std::puts("FAIL: PHASE20 placed UAV view address publication");
        return 1;
    }
    std::puts("PASS: PHASE20 mirrored UAV t251 offset, raw shadow source, and cleared slot");

    visHeap.reset();
    for (UINT p = 0u; p < kPages; ++p) {
        if (roGuard.QueryPageState(visBase + uint64_t{p} * 65536ull).armed) {
            std::printf("FAIL: PHASE20 Heap::~Heap() left block %u armed\n", p);
            return 1;
        }
    }

    std::puts("PASS: PHASE20 O(unarmed) mirror RO fast-skip, CRC32C rolling hash, and VEH breakout verified");
    return 0;
}

// Historical ID: Phase 21-25 (WB AVX2 hash, CRC32C CBV, fault-targeted mirrorScan, placed shadow pool, sRGB neutral tex & stride).
int RunWbAvx2HashAndMirrorFastPath()
{
    using Microsoft::WRL::ComPtr;
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    namespace uma_d = pc_compat::d3d12_internal::uma_refresh_detail;

    // Part A: WB AVX2 256-bit hash parity, zero detection, mutation sensitivity, and multi-page block consistency.
    {
        struct PrivBuf21 {
            uint8_t* ptr = nullptr;
            ~PrivBuf21() { if (ptr) VirtualFree(ptr, 0u, MEM_RELEASE); }
        } mem;
        constexpr size_t kBufBytes = 16384u;
        mem.ptr = static_cast<uint8_t*>(
            VirtualAlloc(nullptr, kBufBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!mem.ptr) {
            std::puts("FAIL: PHASE21 VirtualAlloc failed");
            return 1;
        }
        // Zero buffer must report outHasNonZero == false for both single-page and domain-dispatched WB hash.
        bool nzSingle = true;
        bool nzDomain = true;
        const UINT64 z0 = uma_d::HashAndProbePageWbAvx2(
            reinterpret_cast<const std::byte*>(mem.ptr), 4096u, nzSingle);
        const UINT64 z1 = uma_d::HashAndProbePageForDomain(
            reinterpret_cast<const std::byte*>(mem.ptr), 4096u, nzDomain, true);
        if (nzSingle || nzDomain || z0 != z1) {
            std::printf("FAIL: PHASE21 zero WB hash mismatch (nzSingle=%d nzDomain=%d z0=%llu z1=%llu)\n",
                nzSingle ? 1 : 0, nzDomain ? 1 : 0,
                static_cast<unsigned long long>(z0), static_cast<unsigned long long>(z1));
            return 1;
        }

        // Fill deterministic non-zero pattern and verify alignment + size parity between direct and guarded block hashing.
        for (size_t i = 0u; i < kBufBytes; ++i) {
            mem.ptr[i] = static_cast<uint8_t>((i * 197u + 43u) & 0xFFu);
        }
        const size_t testSizes[]{1u, 7u, 15u, 16u, 31u, 32u, 63u, 64u, 127u, 128u, 129u, 255u, 512u, 4096u};
        const size_t testAligns[]{0u, 1u, 7u, 16u, 31u, 32u};
        for (size_t al : testAligns) {
            for (size_t sz : testSizes) {
                bool nzA = false;
                bool nzB = false;
                const UINT64 hA = uma_d::HashAndProbePageForDomain(
                    reinterpret_cast<const std::byte*>(mem.ptr + al), sz, nzA, true);
                UINT64 hGuarded = 0ull;
                if (!uma_d::HashAndProbeCpuUmaRangeGuarded(
                        reinterpret_cast<UINT64>(mem.ptr + al), sz, hGuarded, nzB, true) ||
                    hA != hGuarded || !nzA || !nzB) {
                    std::printf("FAIL: PHASE21 WB hash parity failed al=%zu sz=%zu\n", al, sz);
                    return 1;
                }
            }
        }
        // Single-byte mutation sensitivity across AVX2 128B / 32B / tail boundaries.
        const size_t mutOffsets[]{0u, 1u, 31u, 32u, 63u, 64u, 127u, 128u, 2048u, 4095u};
        bool nzBase = false;
        const UINT64 hBase = uma_d::HashAndProbePageForDomain(
            reinterpret_cast<const std::byte*>(mem.ptr), 4096u, nzBase, true);
        for (size_t off : mutOffsets) {
            mem.ptr[off] ^= 0x80u;
            bool nzMut = false;
            const UINT64 hMut = uma_d::HashAndProbePageForDomain(
                reinterpret_cast<const std::byte*>(mem.ptr), 4096u, nzMut, true);
            mem.ptr[off] ^= 0x80u;
            if (!nzMut || hMut == hBase) {
                std::printf("FAIL: PHASE21 WB hash missed 1-byte mutation at off=%zu\n", off);
                return 1;
            }
        }
        // Unaligned tail size with (sz % 128) >= 64 and zero tail (e.g. 0x5C0): verify
        // the 32B tail loop never cancels v0 accumulator lanes on offset 4.
        {
            std::array<uint8_t, 0x5C0u> tailBuf{};
            tailBuf[0] = 0xAAu;
            bool nzT0 = false, nzT1 = false;
            const UINT64 hT0 = uma_d::HashAndProbePageForDomain(
                reinterpret_cast<const std::byte*>(tailBuf.data()), tailBuf.size(), nzT0, true);
            tailBuf[4] = 0x77u;
            const UINT64 hT1 = uma_d::HashAndProbePageForDomain(
                reinterpret_cast<const std::byte*>(tailBuf.data()), tailBuf.size(), nzT1, true);
            if (!nzT0 || !nzT1 || hT0 == hT1) {
                std::puts("FAIL: PHASE21 WB AVX2 hash 32B tail loop cancelled v0 at offset 4");
                return 1;
            }
        }
        // Multi-page HashAndProbeBlockPagesGuarded must match page-by-page HashAndProbePageForDomain bit-for-bit.
        UINT64 blkHashes[4]{};
        if (!uma_d::HashAndProbeBlockPagesGuarded(
                reinterpret_cast<UINT64>(mem.ptr), 4u, 137u, true, blkHashes)) {
            std::puts("FAIL: PHASE21 HashAndProbeBlockPagesGuarded failed");
            return 1;
        }
        for (size_t p = 0u; p < 4u; ++p) {
            const size_t pLen = (p == 3u) ? 137u : 4096u;
            bool nzP = false;
            const UINT64 hP = uma_d::HashAndProbePageForDomain(
                reinterpret_cast<const std::byte*>(mem.ptr + p * 4096u), pLen, nzP, true);
            if (blkHashes[p] != hP) {
                std::printf("FAIL: PHASE21 multi-page WB hash mismatch at page=%zu\n", p);
                return 1;
            }
        }
    }

    // Part B: HashCbvCpuBytesDirect bit-exact parity with HashCbvTitleBytes and mutation sensitivity.
    {
        struct PrivCbv21 {
            uint8_t* ptr = nullptr;
            ~PrivCbv21() { if (ptr) VirtualFree(ptr, 0u, MEM_RELEASE); }
        } cbvMem;
        cbvMem.ptr = static_cast<uint8_t*>(
            VirtualAlloc(nullptr, 8192u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!cbvMem.ptr) {
            std::puts("FAIL: PHASE21 CBV VirtualAlloc failed");
            return 1;
        }
        for (size_t i = 0u; i < 8192u; ++i) {
            cbvMem.ptr[i] = static_cast<uint8_t>((i * 73u + 19u) & 0xFFu);
        }
        const UINT64 va = reinterpret_cast<UINT64>(cbvMem.ptr);
        const UINT cbvSizes[]{16u, 48u, 64u, 256u, 1024u, 4096u};
        for (UINT sz : cbvSizes) {
            const uint64_t hTitle = Bridge::HashCbvTitleBytes(va, sz);
            const uint64_t hDirect = Bridge::HashCbvCpuBytesDirect(va, va, sz);
            if (hTitle == 0ull || hTitle != hDirect) {
                std::printf("FAIL: PHASE21 HashCbvCpuBytesDirect mismatch sz=%u (title=%llu direct=%llu)\n",
                    sz, static_cast<unsigned long long>(hTitle), static_cast<unsigned long long>(hDirect));
                return 1;
            }
            cbvMem.ptr[sz - 1u] ^= 0x3Cu;
            const uint64_t hMut = Bridge::HashCbvCpuBytesDirect(va, va, sz);
            cbvMem.ptr[sz - 1u] ^= 0x3Cu;
            if (hMut == 0ull || hMut == hDirect) {
                std::printf("FAIL: PHASE21 HashCbvCpuBytesDirect missed mutation sz=%u\n", sz);
                return 1;
            }
        }
        if (Bridge::HashCbvCpuBytesDirect(0ull, va, 256u) != 0ull ||
            Bridge::HashCbvCpuBytesDirect(va, 0x100ull, 256u) != 0ull ||
            Bridge::HashCbvCpuBytesDirect(va, va, 0u) != 0ull) {
            std::puts("FAIL: PHASE21 HashCbvCpuBytesDirect did not reject invalid inputs");
            return 1;
        }
    }

    // Part C: O(unarmed + forceDirty) mirror RO fast path handles ClearLastSyncedTokenSig on an armed block
    // while keeping all clean armed blocks armed and skipped in O(1).
    if (!pc_compat::ScarlettReadOnlyPageGuard::IsEnabled()) {
        return ReturnTestSkip("PHASE21 Part C RO-guard disabled");
    }
    {
        const HMODULE d3d12Dll = LoadLibraryW(L"d3d12.dll");
        const auto createDevice = d3d12Dll
            ? std::bit_cast<decltype(&D3D12CreateDevice)>(GetProcAddress(d3d12Dll, "D3D12CreateDevice"))
            : nullptr;
        ComPtr<ID3D12Device> device;
        if (!createDevice ||
            FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf()))) ||
            !device) {
            return ReturnTestSkip("PHASE21 Part C native D3D12 device unavailable");
        }
        {
            auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
            struct PrivAlloc21 {
                uint8_t* ptr = nullptr;
                ~PrivAlloc21() { if (ptr) VirtualFree(ptr, 0u, MEM_RELEASE); }
            } visMem;
            constexpr UINT kPages = 8u;
            constexpr SIZE_T kBytes = SIZE_T{kPages} * 65536u;
            for (uintptr_t va = 0x2430000000ull; va < 0x2450000000ull; va += 0x100000ull) {
                bool clean = true;
                for (UINT p = 0u; p < kPages; ++p) {
                    const auto st = roGuard.QueryPageState(static_cast<uint64_t>(va + SIZE_T{p} * 65536u));
                    if (st.armed || st.backedOff || st.faultCooldownActive || st.faultCount != 0u) {
                        clean = false;
                        break;
                    }
                }
                if (!clean) continue;
                visMem.ptr = static_cast<uint8_t*>(VirtualAlloc(
                    reinterpret_cast<void*>(va), kBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
                if (visMem.ptr) break;
            }
            if (!visMem.ptr) {
                visMem.ptr = static_cast<uint8_t*>(VirtualAlloc(nullptr, kBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            }
            if (!visMem.ptr) {
                std::puts("FAIL: PHASE21 Part C VirtualAlloc failed");
                return 1;
            }
            const UINT inc = static_cast<UINT>(sizeof(Bridge::CpuMirrorToken));
            const UINT visSlots = static_cast<UINT>(kBytes / sizeof(Bridge::CpuMirrorToken));
            const UINT64 visBase = reinterpret_cast<UINT64>(visMem.ptr);
            std::vector<Bridge::CpuMirrorToken> cpuToks(2u);
            const UINT64 cpuBase = reinterpret_cast<UINT64>(cpuToks.data());

            Bridge bridge(device.Get());
            bridge.SetCpuCopyMirrorEnabled(true);
            Bridge::HeapOptions cpuOpts{}, visOpts{};
            cpuOpts.xboxCpu = {cpuBase, inc};
            cpuOpts.mirrorXboxCpu = true;
            visOpts.xboxCpu = {visBase, inc};
            visOpts.xboxGpu = {visBase, inc};
            visOpts.mirrorXboxCpu = true;
            D3D12_DESCRIPTOR_HEAP_DESC cpuHd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
            D3D12_DESCRIPTOR_HEAP_DESC visHd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, visSlots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
            std::unique_ptr<Bridge::Heap> cpuHeap, visHeap;
            D3D12_HEAP_PROPERTIES defHp{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
            D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 4096ull, 1u, 1u, 1u,
                DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
            ComPtr<ID3D12Resource> buf0;
            if (FAILED(bridge.CreateHeap(cpuHd, cpuOpts, cpuHeap)) ||
                FAILED(bridge.CreateHeap(visHd, visOpts, visHeap)) || !visHeap ||
                FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(buf0.GetAddressOf())))) {
                std::puts("FAIL: PHASE21 Part C setup failed");
                return 1;
            }
            D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
            srvDesc.Format = DXGI_FORMAT_R32_TYPELESS;
            srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srvDesc.Buffer.NumElements = 1024u;
            srvDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
            if (FAILED(bridge.CreateShaderResourceView(buf0.Get(), &srvDesc, {static_cast<SIZE_T>(cpuBase)}))) {
                std::puts("FAIL: PHASE21 Part C CreateShaderResourceView failed");
                return 1;
            }
            std::memcpy(visMem.ptr, &cpuToks[0], sizeof(Bridge::CpuMirrorToken));
            // Sync + 2 quiet submits arm all direct-visible blocks.
            (void)bridge.SyncTouchedMirroredHeapsForSubmission({nullptr, nullptr, visSlots, false});
            (void)bridge.SyncTouchedMirroredHeapsForSubmission({nullptr, nullptr, visSlots, false});
            (void)bridge.SyncTouchedMirroredHeapsForSubmission({nullptr, nullptr, visSlots, false});
            const uint64_t armedBefore = visHeap->MirrorRoArmedCount();
            if (armedBefore < 4ull || visHeap->MirrorRoUnarmedCount() != 0u) {
                std::printf("FAIL: PHASE21 Part C expected >=4 armed / 0 unarmed, got %llu / %zu\n",
                    static_cast<unsigned long long>(armedBefore), visHeap->MirrorRoUnarmedCount());
                return 1;
            }
            // Clear token sig on slot 0 (inside armed block 0) -> sets anySigCleared + forceDirtyBits[0].
            // O(unarmed + forceDirty) fast path must re-sync slot 0 while keeping all blocks armed!
            visHeap->ClearLastSyncedTokenSig(0u, true);
            const UINT resynced = bridge.SyncTouchedMirroredHeapsForSubmission({nullptr, nullptr, visSlots, false});
            if (resynced < 1u || visHeap->MirrorRoArmedCount() != armedBefore || visHeap->MirrorRoUnarmedCount() != 0u) {
                std::printf("FAIL: PHASE21 Part C armed forceDirty resync failed (resynced=%u armed=%llu/%llu unarmed=%zu)\n",
                    resynced, static_cast<unsigned long long>(visHeap->MirrorRoArmedCount()),
                    static_cast<unsigned long long>(armedBefore), visHeap->MirrorRoUnarmedCount());
                return 1;
            }
            // Phase 22: targeted fault disarm on armed block 2 must disarm ONLY block 2 and
            // keep all other armed blocks armed via CollectFaultPagesOverlapRangesSince!
            std::memcpy(visMem.ptr + (2u * 2048u) * sizeof(Bridge::CpuMirrorToken),
                &cpuToks[0], sizeof(Bridge::CpuMirrorToken));
            const UINT faultSynced = bridge.SyncTouchedMirroredHeapsForSubmission({nullptr, nullptr, visSlots, false});
            if (faultSynced < 1u || visHeap->MirrorRoArmedCount() != (armedBefore - 1ull) ||
                visHeap->MirrorRoUnarmedCount() != 1u) {
                std::printf("FAIL: PHASE22 targeted fault disarm failed (synced=%u armed=%llu/%llu unarmed=%zu)\n",
                    faultSynced, static_cast<unsigned long long>(visHeap->MirrorRoArmedCount()),
                    static_cast<unsigned long long>(armedBefore - 1ull), visHeap->MirrorRoUnarmedCount());
                return 1;
            }
            visHeap.reset();

            // Phase 22 Part D: UnalignedRawShadowCache placed-heap sub-alloc + recycled free-list reuse
            // + MakeNullDeferredTexSrvDesc ArraySize=6 / _SRGB neutral texture verification.
            {
                pc_compat::memory::UnalignedRawShadowCache shCache;
                ComPtr<ID3D12Resource> sh1, sh2;
                if (!shCache.GetOrCreate(device.Get(), buf0.Get(), 4ull, 1024ull, false, sh1, false) || !sh1) {
                    std::puts("FAIL: PHASE22 UnalignedRawShadowCache initial placed GetOrCreate failed");
                    return 1;
                }
                ID3D12Resource* const firstPtr = sh1.Get();
                sh1.Reset();
                if (!shCache.ForgetResource(buf0.Get())) {
                    std::puts("FAIL: PHASE22 UnalignedRawShadowCache ForgetResource failed");
                    return 1;
                }
                // Phase 23: soft TrimTo(>0) must preserve placed buffers in freeBuckets_!
                (void)shCache.TrimTo(65536ull);
                if (!shCache.GetOrCreate(device.Get(), buf0.Get(), 20ull, 2048ull, false, sh2, false) || !sh2) {
                    std::puts("FAIL: PHASE22 UnalignedRawShadowCache recycled GetOrCreate failed");
                    return 1;
                }
                const auto shStats = shCache.SnapshotStats();
                if (sh2.Get() != firstPtr || shStats.recycled < 1ull || shStats.placed < 1ull) {
                    std::printf("FAIL: PHASE22/23 UnalignedRawShadowCache recycle failed (same=%d pl=%llu rec=%llu com=%llu)\n",
                        sh2.Get() == firstPtr ? 1 : 0,
                        static_cast<unsigned long long>(shStats.placed),
                        static_cast<unsigned long long>(shStats.recycled),
                        static_cast<unsigned long long>(shStats.committed));
                    return 1;
                }
                sh2.Reset();
                (void)shCache.TrimTo(0ull);

                // Phase 24: verify LIVE ScarlettDescriptorBridge::UnalignedRawBufferShadowPool uses
                // geometric DEFAULT ID3D12Heap CreatePlacedResource (placed >= 2, committed == 0 for <= 4 MiB),
                // recycles across ForgetMirroredResource + soft Trim, and tears down cleanly on Trim(0).
                {
                    ComPtr<ID3D12Resource> liveSh1, liveSh2, liveSh3;
                    if (!bridge.AcquireUnalignedRawBufferShadow(buf0.Get(), 4ull, 1024ull, false, liveSh1) || !liveSh1 ||
                        !bridge.AcquireUnalignedRawBufferShadow(buf0.Get(), 20ull, 2048ull, false, liveSh2) || !liveSh2) {
                        std::puts("FAIL: PHASE24 live UnalignedRawBufferShadowPool placed Acquire failed");
                        return 1;
                    }
                    const auto stPlaced = bridge.SnapshotUnalignedRawShadowStats();
                    if (stPlaced.placed < 2ull || stPlaced.committed != 0ull) {
                        std::printf("FAIL: PHASE24 live UnalignedRawBufferShadowPool did not use placed heaps (pl=%llu com=%llu)\n",
                            static_cast<unsigned long long>(stPlaced.placed),
                            static_cast<unsigned long long>(stPlaced.committed));
                        return 1;
                    }
                    ID3D12Resource* const p1 = liveSh1.Get();
                    ID3D12Resource* const p2 = liveSh2.Get();
                    liveSh1.Reset();
                    liveSh2.Reset();
                    bridge.ForgetMirroredResource(buf0.Get(), true, false);
                    (void)bridge.TrimUnalignedRawBufferShadows(65536ull);
                    if (!bridge.AcquireUnalignedRawBufferShadow(buf0.Get(), 36ull, 4096ull, false, liveSh3) || !liveSh3) {
                        std::puts("FAIL: PHASE24 live UnalignedRawBufferShadowPool recycled Acquire failed");
                        return 1;
                    }
                    const auto stRec = bridge.SnapshotUnalignedRawShadowStats();
                    if ((liveSh3.Get() != p1 && liveSh3.Get() != p2) || stRec.recycled < 1ull || stRec.committed != 0ull) {
                        std::printf("FAIL: PHASE24 live UnalignedRawBufferShadowPool did not recycle placed buffer (rec=%llu com=%llu)\n",
                            static_cast<unsigned long long>(stRec.recycled),
                            static_cast<unsigned long long>(stRec.committed));
                        return 1;
                    }
                    liveSh3.Reset();
                    // Phase 24B: verify non-exclusive (externally held) placed shadow forgotten via
                    // ForgetMirroredResource is retained in shard.detached and recycles once the
                    // external COM ref drops, without leaking its placed heap slot.
                    // Use 100 KiB (128 KiB bucket) so freeBuckets_[1] starts completely empty.
                    {
                        ComPtr<ID3D12Resource> heldSh, recSh;
                        if (!bridge.AcquireUnalignedRawBufferShadow(buf0.Get(), 80ull, 100ull * 1024ull, false, heldSh) || !heldSh) {
                            std::puts("FAIL: PHASE24B Acquire heldSh failed");
                            return 1;
                        }
                        ID3D12Resource* const pHeld = heldSh.Get();
                        const auto stBeforeDet = bridge.SnapshotUnalignedRawShadowStats();
                        // Forget while heldSh still holds refcount > 1 (simulates in-flight GPU keepAlive).
                        bridge.ForgetMirroredResource(buf0.Get(), true, false);
                        // Now release external ref so shard.detached reclaims pHeld into freeBuckets_.
                        heldSh.Reset();
                        if (!bridge.AcquireUnalignedRawBufferShadow(buf0.Get(), 96ull, 100ull * 1024ull, false, recSh) || !recSh) {
                            std::puts("FAIL: PHASE24B Acquire recSh failed");
                            return 1;
                        }
                        const auto stAfterDet = bridge.SnapshotUnalignedRawShadowStats();
                        if (recSh.Get() != pHeld ||
                            stAfterDet.recycled < stBeforeDet.recycled + 1ull ||
                            stAfterDet.placed != stBeforeDet.placed ||
                            stAfterDet.committed != 0ull) {
                            std::printf("FAIL: PHASE24B non-exclusive placed shadow did not recycle via detached "
                                "(same=%d rec=%llu->%llu pl=%llu->%llu com=%llu)\n",
                                recSh.Get() == pHeld ? 1 : 0,
                                static_cast<unsigned long long>(stBeforeDet.recycled),
                                static_cast<unsigned long long>(stAfterDet.recycled),
                                static_cast<unsigned long long>(stBeforeDet.placed),
                                static_cast<unsigned long long>(stAfterDet.placed),
                                static_cast<unsigned long long>(stAfterDet.committed));
                            return 1;
                        }
                        recSh.Reset();
                    }
                    // Phase 25: verify > 4 MiB (6 MiB) unaligned shadow uses placed heap (8 MiB bucket, 0 committed!).
                    ComPtr<ID3D12Resource> liveSh6M;
                    if (!bridge.AcquireUnalignedRawBufferShadow(buf0.Get(), 64ull, 6ull * 1024ull * 1024ull, false, liveSh6M) || !liveSh6M) {
                        std::puts("FAIL: PHASE25 live UnalignedRawBufferShadowPool 6 MiB placed Acquire failed");
                        return 1;
                    }
                    const auto st6M = bridge.SnapshotUnalignedRawShadowStats();
                    if (st6M.placed < stRec.placed + 1ull || st6M.committed != 0ull) {
                        std::printf("FAIL: PHASE25 6 MiB shadow fell back to committed (pl=%llu->%llu com=%llu)\n",
                            static_cast<unsigned long long>(stRec.placed),
                            static_cast<unsigned long long>(st6M.placed),
                            static_cast<unsigned long long>(st6M.committed));
                        return 1;
                    }
                    liveSh6M.Reset();
                    (void)bridge.TrimUnalignedRawBufferShadows(0ull);
                }

                Bridge::DeferredUmaTexMirrorDesc arrSrgb{};
                arrSrgb.viewFmt = DXGI_FORMAT_BC7_UNORM_SRGB;
                arrSrgb.viewDim = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                arrSrgb.expectedDim = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                arrSrgb.depthOrArray = 6u;
                const D3D12_SHADER_RESOURCE_VIEW_DESC nullArrDesc = Bridge::MakeNullDeferredTexSrvDesc(arrSrgb);
                if (nullArrDesc.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                    nullArrDesc.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2DARRAY ||
                    nullArrDesc.Texture2DArray.ArraySize != 6u) {
                    std::printf("FAIL: PHASE22 MakeNullDeferredTexSrvDesc mismatch (fmt=%u arr=%u)\n",
                        static_cast<UINT>(nullArrDesc.Format), nullArrDesc.Texture2DArray.ArraySize);
                    return 1;
                }
                ID3D12Resource* const neutUnorm = pc_compat::DescriptorBridgeTestAccess::ResolveNeutralDeferredTexResource(
                    bridge, D3D12_SRV_DIMENSION_TEXTURE2DARRAY, DXGI_FORMAT_R8G8B8A8_UNORM);
                ID3D12Resource* const neutSrgb = pc_compat::DescriptorBridgeTestAccess::ResolveNeutralDeferredTexResource(
                    bridge, D3D12_SRV_DIMENSION_TEXTURE2DARRAY, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
                if (!neutUnorm || !neutSrgb || neutUnorm == neutSrgb) {
                    std::puts("FAIL: PHASE22 ResolveNeutralDeferredTexResource UNORM/SRGB parity failed");
                    return 1;
                }
                // Verify EncodeBufferStride preserves VIEW_INTEGER (bit 31) and VIEW_SIGNED (bit 30) with non-zero stride.
                const UINT u16Stride = Bridge::EncodeBufferStride(DXGI_FORMAT_R16G16B16A16_UINT, 8u, false);
                const UINT s16Stride = Bridge::EncodeBufferStride(DXGI_FORMAT_R16G16B16A16_SINT, 8u, false);
                if ((u16Stride & 0x80000000u) == 0u || (u16Stride & 0x40000000u) != 0u ||
                    (s16Stride & 0xC0000000u) != 0xC0000000u) {
                    std::printf("FAIL: PHASE22 EncodeBufferStride lost integer/signed bits (u=0x%08X s=0x%08X)\n",
                        u16Stride, s16Stride);
                    return 1;
                }
            }
        }
    }

    std::puts("PASS: PHASE21/22 WB AVX2 hash, CRC32C CBV, fault-targeted mirrorScan, placed shadow pool, sRGB neutral tex & t252 stride verified");
    return 0;
}

// Historical ID: Phase 30 Parts B (Bug #1A-7 / R15), C & C2 (Bug #1A-8b / #1A-9), and N7d (R25c).
// Projected 80B struct 24B GPU-written gap preservation under RO-guard, aligned
// and unaligned shared-tail 4 KiB OS page WriteWatch guards, and RO-guarded
// writable completion qword + unconditional work heartbeat monotonicity.
int RunRoGuardProjectedGapAndUnalignedTail()
{
    using Microsoft::WRL::ComPtr;
    using namespace pc_compat;
    using namespace pc_compat::d3d12_internal;

    DirectQueueFixture fx;
    if (!fx.Init()) {
        return ReturnTestBlocked("RO-guard projected/tail fixture device/queue init failed");
    }

    // Part B (Bug #1A-7 & R15 projected 80B struct guard): On a real 64 KiB RO-guarded
    // projected buffer, genuine VEH CPU writes at [+8..+48) and [+72..+76) MUST upload
    // strictly changed 4-byte runs WITHOUT bridging/clobbering the 24-byte GPU-written
    // gap [+48..+72), keeping dirtySlices and pendingGpuClears 1:1 synchronized.
    {
        constexpr UINT64 kBlock = 65536ull;
        constexpr UINT64 kPage = 4096ull;
        constexpr UINT32 kGpuSeed = 0x5A26CAFEu;
        void* cpuMem = VirtualAlloc(nullptr, static_cast<SIZE_T>(kBlock), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        struct MemGuard { void* p; ~MemGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } mg{cpuMem};
        if (!cpuMem) return 1;
        const UINT64 titleVa = reinterpret_cast<UINT64>(cpuMem);
        auto* words = static_cast<uint32_t*>(cpuMem);

        ComPtr<ID3D12Resource> parent, upBuf, rbBuf;
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> list;
        if (!fx.CreateBuffer(kBlock, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, parent) ||
            !fx.CreateBuffer(kBlock, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, upBuf) ||
            !fx.CreateBuffer(kPage, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, rbBuf) ||
            FAILED(fx.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
            FAILED(fx.device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf())))) {
            return 2;
        }
        struct CleanB {
            ID3D12Resource* r;
            ~CleanB()
            {
                ForgetUmaRefreshedBuffer(r);
                GpuWrittenResourceTracker::Instance().ForgetResource(r);
            }
        } cleanB{parent.Get()};
        ForgetUmaRefreshedBuffer(parent.Get());
        GpuWrittenResourceTracker::Instance().ForgetResource(parent.Get());

        auto registry = ScarlettResourceAddressRegistry::Create();
        if (!registry) return 2;
        auto view = registry->RegisterProjectedBuffer(titleVa, kBlock, parent.Get(), 0ull);
        if (!view.Valid()) return 2;

        void* mapped = nullptr;
        const D3D12_RANGE none{0u, 0u};
        const D3D12_RANGE allBlock{0u, static_cast<SIZE_T>(kBlock)};
        const D3D12_RANGE allPage{0u, static_cast<SIZE_T>(kPage)};
        if (FAILED(upBuf->Map(0u, &none, &mapped)) || !mapped) return 2;
        std::fill_n(static_cast<uint32_t*>(mapped), kBlock / 4u, kGpuSeed);
        upBuf->Unmap(0u, &allBlock);
        list->CopyBufferRegion(parent.Get(), 0ull, upBuf.Get(), 0ull, kBlock);
        if (FAILED(list->Close())) return 2;
        ID3D12CommandList* initArr[] = {list.Get()};
        fx.queue->ExecuteCommandLists(1u, initArr);
        if (!fx.WaitQueue() || FAILED(alloc->Reset()) || FAILED(list->Reset(alloc.Get(), nullptr))) return 2;

        // Mark page 0 GPU-written (non-whole so projected view lands and arms RO-guard cleanly).
        auto& tracker = GpuWrittenResourceTracker::Instance();
        tracker.MarkWritten(parent.Get(), 0ull, kPage);
        std::vector<ComPtr<ID3D12Resource>> transfers;
        UmaBufferRefreshContext ctx{};
        ctx.device = fx.device.Get();
        ctx.resourceRegistry = registry.get();
        ctx.cmdList = list.Get();
        ctx.transferResources = &transfers;
        (void)RefreshRegisteredUmaBufferAtVa(ctx, parent.Get(), titleVa, kBlock, view.Token());

        // CPU writes an 80-byte struct with non-zero fields at [+8..+48) and [+72..+76) around
        // an untouched 24-byte GPU-written gap at [+48..+72). The 64 KiB VEH RO-guard fires and
        // MUST upload ONLY [+8..+48) and [+72..+76) while preserving GPU bytes & GPU ownership on [+48..+72).
        for (size_t idx = 2u; idx < 12u; ++idx) words[idx] = 0x11111111u;
        words[18] = 0x22222222u;
        const auto rStruct = RefreshRegisteredUmaBufferAtVa(ctx, parent.Get(), titleVa, kBlock, view.Token());
        list->CopyBufferRegion(rbBuf.Get(), 0ull, parent.Get(), 0ull, kPage);
        if (FAILED(list->Close())) return 2;
        ID3D12CommandList* runArr[] = {list.Get()};
        fx.queue->ExecuteCommandLists(1u, runArr);
        if (!fx.WaitQueue()) return 2;

        if (!rStruct.DidSync()) {
            std::printf("FAIL: PHASE30 Part B projected struct refresh did not sync (status=%u)\n",
                static_cast<unsigned>(rStruct.status));
            return 1;
        }
        if (FAILED(rbBuf->Map(0u, &allPage, &mapped)) || !mapped) {
            std::puts("FAIL: PHASE30 Part B readback Map failed");
            return 2;
        }
        const auto* outWords = static_cast<const uint32_t*>(mapped);
        const bool gapStillGpuOwned = tracker.IsRangeWritten(parent.Get(), 48ull, 24ull);
        const bool okStruct =
            outWords[2] == 0x11111111u &&
            outWords[12] == kGpuSeed &&
            outWords[17] == kGpuSeed &&
            outWords[18] == 0x22222222u &&
            outWords[32] == kGpuSeed &&
            gapStillGpuOwned;
        if (!okStruct) {
            std::printf("FAIL: PHASE30 Part B projected 24B GPU gap clobbered or dropped ownership "
                "(w2=%08X w12=%08X w17=%08X w18=%08X w32=%08X gpuGap=%u)\n",
                outWords[2], outWords[12], outWords[17], outWords[18], outWords[32],
                gapStillGpuOwned ? 1u : 0u);
            rbBuf->Unmap(0u, &none);
            return 1;
        }
        rbBuf->Unmap(0u, &none);
    }

    // Part C (Bug #1A-8b + #1A-9): Unaligned tail 4 KiB OS page shared with an adjacent CPU allocation
    // MUST NOT clobber a GPU-written WriteWatch buffer when only the neighbor allocation is dirtied
    // (both aligned-start tail slot 1 and unaligned-start penultimate straddling slot 2),
    // while genuine CPU writes inside those pages MUST still upload.
    {
        constexpr UINT64 kAllocBytes = 8192ull;
        constexpr UINT64 kBufBytes = 0x15C0ull; // Shares OS 4 KiB page [0x1000..0x2000) with sibling [0x15C0..0x2000)
        void* wwMem = VirtualAlloc(nullptr, static_cast<SIZE_T>(kAllocBytes),
            MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
        struct WwGuard { void* p; ~WwGuard() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } wwGuard{wwMem};
        if (!wwMem) return 1;
        auto* bytes = static_cast<uint8_t*>(wwMem);
        bytes[0x1000] = 0xAAu;

        ComPtr<ID3D12Resource> defBuf;
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> list;
        if (!fx.CreateBuffer(kBufBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, defBuf) ||
            FAILED(fx.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
            FAILED(fx.device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf())))) {
            return 2;
        }
        struct CleanC {
            ID3D12Resource* r;
            ~CleanC()
            {
                ForgetUmaRefreshedBuffer(r);
                GpuWrittenResourceTracker::Instance().ForgetResource(r);
            }
        } cleanC{defBuf.Get()};
        ForgetUmaRefreshedBuffer(defBuf.Get());
        GpuWrittenResourceTracker::Instance().ForgetResource(defBuf.Get());

        ScarlettWriteWatchJournal wwJournal(/*allowNativeFallback=*/true);
        std::vector<ComPtr<ID3D12Resource>> transfers;
        UmaBufferRefreshContext ctx{};
        ctx.device = fx.device.Get();
        ctx.cmdList = list.Get();
        ctx.transferResources = &transfers;
        ctx.writeWatchJournal = &wwJournal;
        const UINT64 va = reinterpret_cast<UINT64>(wwMem);

        if (RefreshUmaBufferRange(ctx, defBuf.Get(), va, kBufBytes, 0ull, kBufBytes).status !=
            UmaBufferRefreshStatus::SyncedDefaultHeap) {
            std::puts("FAIL: PHASE30 Part C initial sync failed");
            return 1;
        }
        GpuWrittenResourceTracker::Instance().MarkWritten(defBuf.Get(), 0ull, kBufBytes);

        // Dirty ONLY the neighbor allocation past kBufBytes on the shared OS page [0x1000..0x2000).
        // Neither virgin demand-zero page 0 (Bug #1A-9) nor shared tail page 1 (Bug #1A-8b)
        // may clobber GPU-written bytes.
        bytes[0x1800] = 0x55u;
        const auto rNeighbor = RefreshUmaBufferRange(ctx, defBuf.Get(), va, kBufBytes, 0ull, kBufBytes);
        if (rNeighbor.DidSync() ||
            !GpuWrittenResourceTracker::Instance().IsRangeWritten(defBuf.Get(), 0ull, 0x1000ull) ||
            !GpuWrittenResourceTracker::Instance().IsRangeWritten(defBuf.Get(), 0x1000ull, 0x5C0ull)) {
            std::printf("FAIL: PHASE30 Part C neighbor dirty or demand-zero page clobbered GPU-written buffer "
                "(status=%u wr0=%u wr1=%u)\n",
                static_cast<unsigned>(rNeighbor.status),
                GpuWrittenResourceTracker::Instance().IsRangeWritten(defBuf.Get(), 0ull, 0x1000ull) ? 1u : 0u,
                GpuWrittenResourceTracker::Instance().IsRangeWritten(defBuf.Get(), 0x1000ull, 0x5C0ull) ? 1u : 0u);
            return 1;
        }

        // Genuine CPU write INSIDE [0x1000..0x15C0) MUST detect hash change and upload!
        bytes[0x1004] = 0x77u;
        const auto rRealWrite = RefreshUmaBufferRange(ctx, defBuf.Get(), va, kBufBytes, 0ull, kBufBytes);
        if (rRealWrite.status != UmaBufferRefreshStatus::SyncedDefaultHeap) {
            std::printf("FAIL: PHASE30 Part C genuine tail CPU write was missed (status=%u)\n",
                static_cast<unsigned>(rRealWrite.status));
            return 1;
        }
        static_cast<void>(list->Close());
    }

    // Part C2 (Bug #1A-8b slot 2): Unaligned start (+0x5B0) AND unaligned end (span=0x2008) where
    // penultimate buffer page p=1 ([0x1000..0x2000) -> VA [0x15B0..0x25B0)) straddles the shared
    // tail OS page 0x2000. Dirtying only the neighbor past titleEnd (0x2800) MUST NOT clobber
    // either p=1 (slot 2) or p=2 (slot 1)!
    {
        constexpr UINT64 kAllocBytes = 12288ull;
        constexpr UINT64 kStartOff = 0x5B0ull;
        constexpr UINT64 kBufBytes = 0x2008ull;
        void* wwMem = VirtualAlloc(nullptr, static_cast<SIZE_T>(kAllocBytes),
            MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
        struct WwGuard2 { void* p; ~WwGuard2() { if (p) VirtualFree(p, 0, MEM_RELEASE); } } wwGuard2{wwMem};
        if (!wwMem) return 1;
        auto* bytes = static_cast<uint8_t*>(wwMem);
        bytes[kStartOff + 0x1000] = 0xCCu;
        bytes[kStartOff + 0x2000] = 0xDDu;

        ComPtr<ID3D12Resource> defBuf;
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> list;
        if (!fx.CreateBuffer(kBufBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, defBuf) ||
            FAILED(fx.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
            FAILED(fx.device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf())))) {
            return 2;
        }
        struct CleanC2 {
            ID3D12Resource* r;
            ~CleanC2()
            {
                ForgetUmaRefreshedBuffer(r);
                GpuWrittenResourceTracker::Instance().ForgetResource(r);
            }
        } cleanC2{defBuf.Get()};
        ForgetUmaRefreshedBuffer(defBuf.Get());
        GpuWrittenResourceTracker::Instance().ForgetResource(defBuf.Get());

        ScarlettWriteWatchJournal wwJournal(/*allowNativeFallback=*/true);
        std::vector<ComPtr<ID3D12Resource>> transfers;
        UmaBufferRefreshContext ctx{};
        ctx.device = fx.device.Get();
        ctx.cmdList = list.Get();
        ctx.transferResources = &transfers;
        ctx.writeWatchJournal = &wwJournal;
        const UINT64 va = reinterpret_cast<UINT64>(wwMem) + kStartOff;

        if (RefreshUmaBufferRange(ctx, defBuf.Get(), va, kBufBytes, 0ull, kBufBytes).status !=
            UmaBufferRefreshStatus::SyncedDefaultHeap) {
            std::puts("FAIL: PHASE30 Part C2 initial sync failed");
            return 1;
        }
        GpuWrittenResourceTracker::Instance().MarkWritten(defBuf.Get(), 0ull, kBufBytes);

        // Dirty ONLY the neighbor past titleEnd (kStartOff + kBufBytes = 0x25B8) inside OS page 0x2000.
        bytes[0x2800] = 0x99u;
        const auto rNeighbor = RefreshUmaBufferRange(ctx, defBuf.Get(), va, kBufBytes, 0ull, kBufBytes);
        if (rNeighbor.DidSync() ||
            !GpuWrittenResourceTracker::Instance().IsRangeWritten(defBuf.Get(), 0x1000ull, 0x1000ull) ||
            !GpuWrittenResourceTracker::Instance().IsRangeWritten(defBuf.Get(), 0x2000ull, 0x8ull)) {
            std::printf("FAIL: PHASE30 Part C2 unaligned-start penultimate tail page clobbered "
                "(status=%u wr1=%u wr2=%u)\n",
                static_cast<unsigned>(rNeighbor.status),
                GpuWrittenResourceTracker::Instance().IsRangeWritten(defBuf.Get(), 0x1000ull, 0x1000ull) ? 1u : 0u,
                GpuWrittenResourceTracker::Instance().IsRangeWritten(defBuf.Get(), 0x2000ull, 0x8ull) ? 1u : 0u);
            return 1;
        }

        // Genuine CPU write inside penultimate page p=1 MUST upload cleanly!
        bytes[kStartOff + 0x1004] = 0xEEu;
        const auto rReal = RefreshUmaBufferRange(ctx, defBuf.Get(), va, kBufBytes, 0ull, kBufBytes);
        if (rReal.status != UmaBufferRefreshStatus::SyncedDefaultHeap) {
            std::printf("FAIL: PHASE30 Part C2 genuine penultimate page CPU write missed (status=%u)\n",
                static_cast<unsigned>(rReal.status));
            return 1;
        }
        static_cast<void>(list->Close());
    }

        {
            // Part N7d (R25c FastQueryWritableCompletionQword RO-guard hardening +
            // unconditional work heartbeat monotonicity).
            const UINT64 hbBefore =
                pc_compat::d3d12_internal::GetPhaseProfileCounters().unconditionalWorkHeartbeat.load();
            pc_compat::d3d12_internal::NoteUnconditionalWorkHeartbeat(3ull);
            const UINT64 hbAfter =
                pc_compat::d3d12_internal::GetPhaseProfileCounters().unconditionalWorkHeartbeat.load();
            if (hbAfter < hbBefore + 3ull) {
                std::printf("FAIL: PHASE30 Part N7d unconditionalWorkHeartbeat did not advance (%llu -> %llu)\n",
                    static_cast<unsigned long long>(hbBefore),
                    static_cast<unsigned long long>(hbAfter));
                return 1;
            }

            void* pagePtr = VirtualAlloc(nullptr, 65536u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            struct PageGuard {
                void* p;
                ~PageGuard() {
                    if (p) {
                        DWORD oldP = 0u;
                        VirtualProtect(p, 65536u, PAGE_READWRITE, &oldP);
                        pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().DisarmRange(
                            reinterpret_cast<UINT64>(p), 65536u);
                        VirtualFree(p, 0, MEM_RELEASE);
                    }
                }
            } pageGuard{pagePtr};
            if (!pagePtr) return 2;
            const UINT64 pageVa = reinterpret_cast<UINT64>(pagePtr);
            pc_compat::d3d12_internal::InvalidateWritableCompletionCache(pageVa);
            const bool rwOk = pc_compat::d3d12_internal::FastQueryWritableCompletionQword(pageVa);
            bool roGuardOk = true;
            if (!pc_compat::ScarlettReadOnlyPageGuard::IsEnabled()) {
                return ReturnTestSkip("PHASE30 Part N7d RO-guard disabled");
            }
            {
                uint64_t armedEpoch = 0ull;
                if (pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().TryArmPage(
                        pageVa, 0ull, pc_compat::ScarlettReadOnlyPageGuard::kUnknownPfnSlot, armedEpoch)) {
                    pc_compat::d3d12_internal::InvalidateWritableCompletionCache(pageVa);
                    roGuardOk = pc_compat::d3d12_internal::FastQueryWritableCompletionQword(pageVa);
                    pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().DisarmRange(pageVa, 65536u);
                }
            }
            DWORD n7dOldProt = 0u;
            const bool protRo = VirtualProtect(pagePtr, 65536u, PAGE_READONLY, &n7dOldProt) != 0;
            pc_compat::d3d12_internal::InvalidateWritableCompletionCache(pageVa);
            const bool plainRoRejected = protRo &&
                !pc_compat::d3d12_internal::FastQueryWritableCompletionQword(pageVa);
            if (!rwOk || !roGuardOk || !plainRoRejected) {
                std::printf("FAIL: PHASE30 Part N7d FastQueryWritableCompletionQword RO-guard check failed "
                    "(rwOk=%u roGuardOk=%u plainRoRejected=%u)\n",
                    rwOk ? 1u : 0u, roGuardOk ? 1u : 0u, plainRoRejected ? 1u : 0u);
                return 1;
            }
        }

    std::puts("PASS: RO-guard projected 24B gap preservation, aligned/unaligned shared-tail WW guards, and completion qword/heartbeat verified");
    return kTestRcPass;
}

} // namespace

void RegisterWriteWatchAndRoGuardCases(std::vector<pc_compat::test_runner::CaseSpec>& cases)
{
    using pc_compat::test_runner::kDepGpu;

    cases.push_back(MakeCaseSpec(
        "ro-guard-hot-subpage-partial-rearm", "memory", "uma,ro-guard", kDepGpu, true, true, false,
        "Hot sub-page partial slice RO-guard re-arm",
        []() { return RunHotSubPagePartialSliceRoReArm(); }));
    cases.push_back(MakeCaseSpec(
        "ro-guard-read-retry-and-adaptive-backoff", "memory", "uma,ro-guard", kDepGpu, true, true, false,
        "Transient ReadTitleUmaRange retry and adaptive hot-block RO backoff",
        []() { return RunReadFailureRetryAndAdaptiveRoBackoff(); }));
    cases.push_back(MakeCaseSpec(
        "ro-guard-sibling-disarm-and-xmem-quiescent", "memory", "uma,ro-guard,write-watch", kGpuXmemDeps, true, true, false,
        "Sibling DisarmRange/VEH preservation and >4 MiB XMem WriteWatch quiescent fast path",
        []() { return RunSiblingDisarmNoClobberAndLargeRingQuiescent(); }));
    cases.push_back(MakeCaseSpec(
        "ro-guard-direct-cbv-cold-skip-and-veh", "memory", "descriptors,ro-guard", kDepGpu, true, true, false,
        "Direct-CBV hybrid RO-guard O(1) cold skip, VEH mutation, pruning, and teardown disarm",
        []() { return RunDirectCbvRoGuardColdSkipAndMutation(); }));
    cases.push_back(MakeCaseSpec(
        "ro-guard-token-inspect-cache-and-cooldown", "memory", "descriptors,ro-guard", kDepGpu, true, true, false,
        "TokenInspectCache partial-table mutation and RO cooldown cleanHashStreak preservation",
        []() { return RunTokenInspectCacheAndRoBackoff(); }));
    cases.push_back(MakeCaseSpec(
        "ro-guard-mirror-unarmed-fast-skip-and-veh", "memory", "descriptors,ro-guard", kDepGpu, true, true, false,
        "Mirror RO O(unarmed) fast-skip, CRC32C rolling hash, and VEH breakout",
        []() { return RunMirrorRoUnarmedFastSkipAndMutation(); }));
    cases.push_back(MakeCaseSpec(
        "ro-guard-wb-avx2-hash-and-shadow-pool", "memory", "descriptors,ro-guard,hash", kDepGpu, true, true, false,
        "WB AVX2 hash, CRC32C CBV, fault-targeted mirror scan, and placed shadow pool",
        []() { return RunWbAvx2HashAndMirrorFastPath(); }));
    cases.push_back(MakeCaseSpec(
        "ro-guard-projected-gap-and-unaligned-tail", "memory", "uma,ro-guard,write-watch", kDepGpu, true, true, false,
        "Projected 24B GPU gap preservation, aligned/unaligned shared-tail WW guards, and completion qword",
        []() { return RunRoGuardProjectedGapAndUnalignedTail(); }));
}

} // namespace pc_compat::uma_coherency_test
