#include "acphal_abi.h"
#include "pc_compat_audio/audio_shared_host.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

namespace {

struct AcpHalExports
{
    PFN_AcpHalAllocateShapeContexts allocateShapeContexts = nullptr;
    PFN_AcpHalCreate                create                = nullptr;
    PFN_AcpHalReleaseShapeContexts  releaseShapeContexts  = nullptr;
    PFN_ApuAlloc                    apuAlloc              = nullptr;
    PFN_ApuCreateHeap               apuCreateHeap         = nullptr;
    PFN_ApuFree                     apuFree               = nullptr;
    PFN_ApuIsVirtualAddressValid    apuIsVirtValid        = nullptr;
    PFN_ApuMapApuAddress            apuMapApu             = nullptr;
    PFN_ApuMapVirtualAddress        apuMapVirt            = nullptr;
    PFN_PcCompatAudioGetSharedHost  getSharedHost         = nullptr;
};

bool ResolveAllExports(HMODULE module, AcpHalExports* out)
{
    out->allocateShapeContexts = std::bit_cast<PFN_AcpHalAllocateShapeContexts>(
        GetProcAddress(module, "AcpHalAllocateShapeContexts"));
    out->create = std::bit_cast<PFN_AcpHalCreate>(
        GetProcAddress(module, "AcpHalCreate"));
    out->releaseShapeContexts = std::bit_cast<PFN_AcpHalReleaseShapeContexts>(
        GetProcAddress(module, "AcpHalReleaseShapeContexts"));
    out->apuAlloc = std::bit_cast<PFN_ApuAlloc>(
        GetProcAddress(module, "ApuAlloc"));
    out->apuCreateHeap = std::bit_cast<PFN_ApuCreateHeap>(
        GetProcAddress(module, "ApuCreateHeap"));
    out->apuFree = std::bit_cast<PFN_ApuFree>(
        GetProcAddress(module, "ApuFree"));
    out->apuIsVirtValid = std::bit_cast<PFN_ApuIsVirtualAddressValid>(
        GetProcAddress(module, "ApuIsVirtualAddressValid"));
    out->apuMapApu = std::bit_cast<PFN_ApuMapApuAddress>(
        GetProcAddress(module, "ApuMapApuAddress"));
    out->apuMapVirt = std::bit_cast<PFN_ApuMapVirtualAddress>(
        GetProcAddress(module, "ApuMapVirtualAddress"));
    out->getSharedHost = std::bit_cast<PFN_PcCompatAudioGetSharedHost>(
        GetProcAddress(module, "PcCompatAudioGetSharedHost"));

    const bool ok =
        out->allocateShapeContexts &&
        out->create &&
        out->releaseShapeContexts &&
        out->apuAlloc &&
        out->apuCreateHeap &&
        out->apuFree &&
        out->apuIsVirtValid &&
        out->apuMapApu &&
        out->apuMapVirt &&
        out->getSharedHost;

    if (!ok) {
        std::fputs("FAIL: one or more required AcpHal exports could not be resolved\n", stderr);
        return false;
    }
    std::puts("PASS: resolved all 9 AcpHal.dll exports + PcCompatAudioGetSharedHost via GetProcAddress");
    return true;
}

bool TestLazyInitAndReload(const wchar_t* dllFullPath)
{
    const HMODULE firstLoad = LoadLibraryW(dllFullPath);
    if (!firstLoad) {
        std::fprintf(stderr, "FAIL: LoadLibraryW(%ls) failed (Win32 error %lu)\n",
                     dllFullPath, GetLastError());
        return false;
    }

    AcpHalExports api{};
    if (!ResolveAllExports(firstLoad, &api)) {
        FreeLibrary(firstLoad);
        return false;
    }

    // Exercise lazy heap initialization on first ApuAlloc without calling ApuCreateHeap.
    void* ptr = nullptr;
    APU_ADDRESS apu = 0u;
    if (FAILED(api.apuAlloc(&ptr, &apu, 1024u, 64u, APU_ALLOC_CACHED)) || !ptr || apu == 0u) {
        std::fputs("FAIL: lazy ApuAlloc before ApuCreateHeap failed\n", stderr);
        FreeLibrary(firstLoad);
        return false;
    }

    // Verify GDKX apu.h ApuIsVirtualAddressValid(const void*, UINT32 physicalAlignmentInBytes) ABI.
    if (!api.apuIsVirtValid(ptr, 64u) ||
        !api.apuIsVirtValid(ptr, 4u) ||
        !api.apuIsVirtValid(ptr, 1u) ||
        !api.apuIsVirtValid(static_cast<uint8_t*>(ptr) + 1u, 1u) ||
        api.apuIsVirtValid(static_cast<uint8_t*>(ptr) + 1u, 4u) ||
        !api.apuIsVirtValid(static_cast<uint8_t*>(ptr) + 4u, 4u) ||
        api.apuIsVirtValid(static_cast<uint8_t*>(ptr) + 4u, 64u) ||
        api.apuIsVirtValid(ptr, 0u) ||
        api.apuIsVirtValid(ptr, 3u) ||
        api.apuIsVirtValid(nullptr, 4u) ||
        api.apuMapVirt(static_cast<uint8_t*>(ptr) + 512u) != apu + 512u ||
        api.apuMapApu(apu + 512u) != static_cast<uint8_t*>(ptr) + 512u) {
        std::fputs("FAIL: lazy-init translation or ApuIsVirtualAddressValid alignment check failed\n", stderr);
        api.apuFree(ptr);
        FreeLibrary(firstLoad);
        return false;
    }

    if (api.apuFree(ptr) != S_OK) {
        std::fputs("FAIL: ApuFree after lazy init failed\n", stderr);
        FreeLibrary(firstLoad);
        return false;
    }

    if (!FreeLibrary(firstLoad)) {
        std::fprintf(stderr, "FAIL: FreeLibrary failed (Win32 error %lu)\n", GetLastError());
        return false;
    }
    std::puts("PASS: lazy ApuAlloc init, bool/BOOL ABI compatibility, and FreeLibrary teardown verified");
    return true;
}

bool TestHeapAndAddressTranslation(const AcpHalExports& api)
{
    // 1. Default heap creation followed by explicit expansion.
    HRESULT hr = api.apuCreateHeap(0u, 0u);
    if (FAILED(hr)) {
        std::fprintf(stderr, "FAIL: ApuCreateHeap(0, 0) returned 0x%08lX\n", hr);
        return false;
    }
    hr = api.apuCreateHeap(96u * 1024u * 1024u, 24u * 1024u * 1024u);
    if (FAILED(hr)) {
        std::fprintf(stderr, "FAIL: ApuCreateHeap expansion returned 0x%08lX\n", hr);
        return false;
    }
    std::puts("PASS: ApuCreateHeap default initialization and pool expansion succeeded");

    // 2. Invalid ApuAlloc arguments must be rejected cleanly.
    void* badVirt = reinterpret_cast<void*>(0x1234);
    APU_ADDRESS badApu = 0x5678u;
    if (api.apuAlloc(nullptr, &badApu, 64u, 16u, APU_ALLOC_CACHED) != E_INVALIDARG || badApu != 0u) {
        std::fputs("FAIL: ApuAlloc did not reject null virtualAddress\n", stderr);
        return false;
    }
    if (api.apuAlloc(&badVirt, &badApu, 0u, 16u, APU_ALLOC_CACHED) != E_INVALIDARG ||
        badVirt != nullptr || badApu != 0u) {
        std::fputs("FAIL: ApuAlloc did not reject zero size\n", stderr);
        return false;
    }
    if (api.apuAlloc(&badVirt, &badApu, 128u, 3u, APU_ALLOC_CACHED) != E_INVALIDARG ||
        api.apuAlloc(&badVirt, &badApu, 128u, 1u, APU_ALLOC_CACHED) != E_INVALIDARG ||
        api.apuAlloc(&badVirt, &badApu, 128u, 2u, APU_ALLOC_CACHED) != E_INVALIDARG ||
        api.apuAlloc(&badVirt, &badApu, 128u, 100u, APU_ALLOC_CACHED) != E_INVALIDARG ||
        api.apuAlloc(&badVirt, &badApu, 128u, 64u, APU_ALLOC_CACHED | APU_ALLOC_NONCACHED) != E_INVALIDARG ||
        api.apuAlloc(&badVirt, &badApu, 128u, 64u, 0x10u) != E_INVALIDARG) {
        std::fputs("FAIL: ApuAlloc did not reject invalid alignments or flags\n", stderr);
        return false;
    }

    // 3. Multi-block allocations across cached/non-cached pools and alignments (including > 64 KiB).
    struct BlockSpec {
        UINT32 size;
        UINT32 align;
        UINT32 flags;
        bool   requestApuOut;
        uint8_t tag;
    };
    const BlockSpec specs[] = {
        {37u,      0u,      APU_ALLOC_CACHED,    true,  0x11u},
        {128u,     4u,      APU_ALLOC_CACHED,    false, 0x22u},
        {513u,     16u,     APU_ALLOC_NONCACHED, true,  0x33u},
        {1024u,    64u,     APU_ALLOC_CACHED,    true,  0x44u},
        {6144u,    2048u,   APU_ALLOC_CACHED,    true,  0x55u},
        {8192u,    4096u,   APU_ALLOC_NONCACHED, true,  0x66u},
        {131072u,  65536u,  APU_ALLOC_CACHED,    true,  0x77u},
        {300000u,  262144u, APU_ALLOC_CACHED,    true,  0x88u},
    };

    struct LiveBlock {
        uint8_t*    virt  = nullptr;
        APU_ADDRESS apu   = 0u;
        UINT32      size  = 0u;
        UINT32      align = 0u;
        uint8_t     tag   = 0u;
    };
    std::vector<LiveBlock> blocks;
    blocks.reserve(std::size(specs));

    for (const BlockSpec& spec : specs) {
        void* ptr = nullptr;
        APU_ADDRESS apu = 0u;
        hr = api.apuAlloc(&ptr, spec.requestApuOut ? &apu : nullptr, spec.size, spec.align, spec.flags);
        if (FAILED(hr) || !ptr) {
            std::fprintf(stderr, "FAIL: ApuAlloc(size=%u, align=%u, flags=%u) returned 0x%08lX\n",
                         spec.size, spec.align, spec.flags, hr);
            return false;
        }
        if (!spec.requestApuOut) {
            apu = api.apuMapVirt(ptr);
        }
        const UINT32 checkAlign = (spec.align == 0u) ? APU_MINIMUM_ALIGNMENT : spec.align;
        if (apu == APU_INVALID_ADDRESS ||
            (reinterpret_cast<uintptr_t>(ptr) % checkAlign) != 0u ||
            (apu % checkAlign) != 0u) {
            std::fprintf(stderr,
                         "FAIL: alignment/address check failed (ptr=%p apu=0x%08X align=%u)\n",
                         ptr, apu, checkAlign);
            return false;
        }

        // Verify newly allocated memory is zero-initialized, then write unique pattern.
        auto* bytes = static_cast<uint8_t*>(ptr);
        for (UINT32 i = 0; i < spec.size; ++i) {
            if (bytes[i] != 0u) {
                std::fputs("FAIL: newly allocated APU memory was not zero-initialized\n", stderr);
                return false;
            }
            bytes[i] = static_cast<uint8_t>((spec.tag + i * 7u) & 0xFFu);
        }

        blocks.push_back(LiveBlock{bytes, apu, spec.size, checkAlign, spec.tag});
    }

    // Verify pairwise non-overlap in both virtual and APU address spaces.
    for (size_t i = 0; i < blocks.size(); ++i) {
        const uintptr_t vi0 = reinterpret_cast<uintptr_t>(blocks[i].virt);
        const uintptr_t vi1 = vi0 + blocks[i].size;
        const uint64_t  ai0 = blocks[i].apu;
        const uint64_t  ai1 = ai0 + blocks[i].size;
        for (size_t j = i + 1; j < blocks.size(); ++j) {
            const uintptr_t vj0 = reinterpret_cast<uintptr_t>(blocks[j].virt);
            const uintptr_t vj1 = vj0 + blocks[j].size;
            const uint64_t  aj0 = blocks[j].apu;
            const uint64_t  aj1 = aj0 + blocks[j].size;
            if (!(vi1 <= vj0 || vj1 <= vi0) || !(ai1 <= aj0 || aj1 <= ai0)) {
                std::fputs("FAIL: overlapping virtual or APU intervals detected\n", stderr);
                return false;
            }
        }
    }

    // 4. Verify exact interior-offset bidirectional translation and data integrity.
    for (const LiveBlock& b : blocks) {
        const UINT32 offsets[] = {0u, 1u, (b.size > 13u ? 13u : b.size - 1u), b.size / 2u, b.size - 1u};
        for (const UINT32 off : offsets) {
            const uint8_t* vPtr = b.virt + off;
            const APU_ADDRESS expectedApu = b.apu + off;

            if (!api.apuIsVirtValid(vPtr, 1u) ||
                (off == 0u && !api.apuIsVirtValid(vPtr, b.align)) ||
                ((expectedApu & 3u) != 0u && api.apuIsVirtValid(vPtr, 4u))) {
                std::fprintf(stderr, "FAIL: ApuIsVirtualAddressValid alignment mismatch for interior ptr (off=%u)\n",
                             off);
                return false;
            }
            const APU_ADDRESS mappedApu = api.apuMapVirt(vPtr);
            if (mappedApu != expectedApu) {
                std::fprintf(stderr, "FAIL: ApuMapVirtualAddress mismatch (got 0x%08X expected 0x%08X)\n",
                             mappedApu, expectedApu);
                return false;
            }
            void* roundTripVirt = api.apuMapApu(mappedApu);
            if (roundTripVirt != vPtr) {
                std::fprintf(stderr, "FAIL: ApuMapApuAddress mismatch (got %p expected %p)\n",
                             roundTripVirt, static_cast<const void*>(vPtr));
                return false;
            }
            const uint8_t expectedByte = static_cast<uint8_t>((b.tag + off * 7u) & 0xFFu);
            if (*static_cast<const uint8_t*>(roundTripVirt) != expectedByte) {
                std::fputs("FAIL: interior byte content mismatch after round-trip translation\n", stderr);
                return false;
            }
        }
    }
    std::puts("PASS: multi-block aligned allocs and interior-offset virt<->APU round-trips verified");

    // 5. Verify invalid / unmapped / boundary addresses are rejected.
    int stackVar = 42;
    void* heapVar = std::malloc(64u);
    const void* invalidVirt[] = {
        nullptr,
        &stackVar,
        heapVar,
        blocks.back().virt + blocks.back().size,
    };
    for (const void* p : invalidVirt) {
        if (api.apuIsVirtValid(p, 1u) || api.apuMapVirt(p) != APU_INVALID_ADDRESS) {
            std::fprintf(stderr, "FAIL: invalid virtual address %p was accepted\n", p);
            std::free(heapVar);
            return false;
        }
    }
    std::free(heapVar);

    const APU_ADDRESS invalidApu[] = {
        APU_INVALID_ADDRESS,
        0x00001234u,
        0xDEADBEEFu,
        blocks.back().apu + blocks.back().size,
    };
    for (const APU_ADDRESS a : invalidApu) {
        if (api.apuMapApu(a) != nullptr) {
            std::fprintf(stderr, "FAIL: invalid APU address 0x%08X mapped to non-null\n", a);
            return false;
        }
    }

    // Verify ApuFree rejects null, non-APU, and interior pointers.
    if (api.apuFree(nullptr) != E_INVALIDARG ||
        api.apuFree(&stackVar) != E_INVALIDARG ||
        api.apuFree(blocks[0].virt + 1u) != E_INVALIDARG) {
        std::fputs("FAIL: ApuFree accepted invalid or interior pointer\n", stderr);
        return false;
    }

    // 6. Free blocks in non-sequential order, verify invalidation and double-free rejection.
    const size_t freeOrder[] = {3, 0, 7, 2, 5, 1, 6, 4};
    for (const size_t idx : freeOrder) {
        const LiveBlock& b = blocks[idx];
        if (api.apuFree(b.virt) != S_OK) {
            std::fprintf(stderr, "FAIL: ApuFree failed for live block %zu\n", idx);
            return false;
        }
        if (api.apuIsVirtValid(b.virt, 1u) ||
            api.apuIsVirtValid(b.virt + b.size / 2u, 1u) ||
            api.apuMapVirt(b.virt) != APU_INVALID_ADDRESS ||
            api.apuMapApu(b.apu) != nullptr) {
            std::fprintf(stderr, "FAIL: freed block %zu remained valid in map\n", idx);
            return false;
        }
        if (api.apuFree(b.virt) != E_INVALIDARG) {
            std::fprintf(stderr, "FAIL: double ApuFree on block %zu was not rejected\n", idx);
            return false;
        }
    }

    // Verify coalesced pool supports a large contiguous allocation.
    void* bigVirt = nullptr;
    APU_ADDRESS bigApu = 0u;
    constexpr UINT32 kBigSize = 32u * 1024u * 1024u;
    hr = api.apuAlloc(&bigVirt, &bigApu, kBigSize, 4096u, APU_ALLOC_CACHED);
    if (FAILED(hr) || !bigVirt || bigApu == 0u ||
        api.apuMapApu(bigApu + kBigSize - 1u) != static_cast<uint8_t*>(bigVirt) + kBigSize - 1u) {
        std::fprintf(stderr, "FAIL: 32 MiB coalesced allocation failed (hr=0x%08lX)\n", hr);
        return false;
    }
    if (api.apuFree(bigVirt) != S_OK) {
        std::fputs("FAIL: freeing 32 MiB allocation failed\n", stderr);
        return false;
    }
    std::puts("PASS: invalid address rejection, non-sequential free, double-free rejection, and coalescing verified");
    return true;
}

bool TestConcurrentApuStress(const AcpHalExports& api)
{
    constexpr int kThreads = 4;
    constexpr int kIterations = 64;
    std::atomic<bool> failed{false};

    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t]() {
            for (int iter = 0; iter < kIterations && !failed.load(std::memory_order_relaxed); ++iter) {
                const UINT32 size = 256u + static_cast<UINT32>((t * 31 + iter * 17) % 4096);
                const UINT32 align = (iter % 2 == 0) ? 64u : 2048u;
                const UINT32 flags = (iter % 3 == 0) ? APU_ALLOC_NONCACHED : APU_ALLOC_CACHED;

                void* ptr = nullptr;
                APU_ADDRESS apu = 0u;
                if (FAILED(api.apuAlloc(&ptr, &apu, size, align, flags)) || !ptr || apu == 0u) {
                    failed.store(true, std::memory_order_relaxed);
                    return;
                }

                const UINT32 probe = size / 2u;
                auto* bytes = static_cast<uint8_t*>(ptr);
                bytes[probe] = static_cast<uint8_t>((t + iter) & 0xFF);

                if (!api.apuIsVirtValid(bytes + probe, 1u) ||
                    !api.apuIsVirtValid(bytes, align) ||
                    api.apuMapVirt(bytes + probe) != apu + probe ||
                    api.apuMapApu(apu + probe) != bytes + probe ||
                    *static_cast<uint8_t*>(api.apuMapApu(apu + probe)) != bytes[probe]) {
                    failed.store(true, std::memory_order_relaxed);
                    api.apuFree(ptr);
                    return;
                }

                if (api.apuFree(ptr) != S_OK) {
                    failed.store(true, std::memory_order_relaxed);
                    return;
                }
            }
        });
    }
    for (std::thread& w : workers) {
        w.join();
    }

    if (failed.load()) {
        std::fputs("FAIL: concurrent APU alloc/map/free stress test detected an error\n", stderr);
        return false;
    }
    std::puts("PASS: 4-thread concurrent APU alloc/map/free stress test passed");
    return true;
}

bool TestShapeContexts(const AcpHalExports& api)
{
    if (api.allocateShapeContexts(nullptr) != E_INVALIDARG) {
        std::fputs("FAIL: AcpHalAllocateShapeContexts(nullptr) should return E_INVALIDARG\n", stderr);
        return false;
    }

    ACP_SHAPE_CONTEXTS bogus{};
    bogus.numXmaContexts = ACP_MAX_SHAPE_CONTEXTS_PER_TYPE + 1u;
    if (api.allocateShapeContexts(&bogus) != E_INVALIDARG) {
        std::fputs("FAIL: AcpHalAllocateShapeContexts should reject excessive counts\n", stderr);
        return false;
    }

    ACP_SHAPE_CONTEXTS ctx{};
    ctx.numSrcContexts  = 8u;
    ctx.numEqContexts   = 4u;
    ctx.numFiltContexts = 6u;
    ctx.numDmaContexts  = 4u;
    ctx.numPcmContexts  = 8u;
    ctx.numXmaContexts  = 16u;

    HRESULT hr = api.allocateShapeContexts(&ctx);
    if (FAILED(hr) ||
        !ctx.aSrcContexts || !ctx.aEqContexts || !ctx.aFiltContexts ||
        !ctx.aDmaContexts || !ctx.aPcmContexts || !ctx.aXmaContexts) {
        std::fprintf(stderr, "FAIL: AcpHalAllocateShapeContexts failed (hr=0x%08lX)\n", hr);
        return false;
    }

    const void* arrays[] = {
        ctx.aSrcContexts, ctx.aEqContexts, ctx.aFiltContexts,
        ctx.aDmaContexts, ctx.aPcmContexts, ctx.aXmaContexts,
    };
    APU_ADDRESS arrayApus[std::size(arrays)]{};
    for (size_t i = 0; i < std::size(arrays); ++i) {
        const APU_ADDRESS apu = api.apuMapVirt(arrays[i]);
        arrayApus[i] = apu;
        if (!api.apuIsVirtValid(arrays[i], APU_CACHE_LINE_ALIGNMENT) ||
            apu == APU_INVALID_ADDRESS ||
            (reinterpret_cast<uintptr_t>(arrays[i]) % APU_CACHE_LINE_ALIGNMENT) != 0u ||
            (apu % APU_CACHE_LINE_ALIGNMENT) != 0u ||
            api.apuMapApu(apu) != arrays[i]) {
            std::fprintf(stderr, "FAIL: SHAPE context array %zu is not validly APU-mapped\n", i);
            api.releaseShapeContexts();
            return false;
        }
    }

    // Write through virtual pointer and verify read-back via interior APU address mapping.
    ctx.aXmaContexts[15].inputBuffer0Bytes = 0x12345678u;
    ctx.aXmaContexts[15].loopCount = 3u;
    const APU_ADDRESS xma15Apu = api.apuMapVirt(&ctx.aXmaContexts[15]);
    const auto* xma15RoundTrip = static_cast<const SHAPE_XMA_CONTEXT*>(api.apuMapApu(xma15Apu));
    if (!xma15RoundTrip ||
        xma15Apu != arrayApus[5] + 15u * static_cast<UINT32>(sizeof(SHAPE_XMA_CONTEXT)) ||
        xma15RoundTrip->inputBuffer0Bytes != 0x12345678u ||
        xma15RoundTrip->loopCount != 3u) {
        std::fputs("FAIL: SHAPE_XMA_CONTEXT interior APU mapping round-trip mismatch\n", stderr);
        api.releaseShapeContexts();
        return false;
    }

    // Double allocation without release must fail cleanly.
    ACP_SHAPE_CONTEXTS dup{};
    dup.numSrcContexts = 2u;
    if (api.allocateShapeContexts(&dup) != HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED)) {
        std::fputs("FAIL: duplicate AcpHalAllocateShapeContexts should return ERROR_ALREADY_INITIALIZED\n",
                   stderr);
        api.releaseShapeContexts();
        return false;
    }

    // Release and confirm all APU mappings for the context arrays are invalidated.
    hr = api.releaseShapeContexts();
    if (FAILED(hr)) {
        std::fprintf(stderr, "FAIL: AcpHalReleaseShapeContexts failed (hr=0x%08lX)\n", hr);
        return false;
    }
    for (size_t i = 0; i < std::size(arrays); ++i) {
        if (api.apuIsVirtValid(arrays[i], APU_CACHE_LINE_ALIGNMENT) ||
            api.apuMapVirt(arrays[i]) != APU_INVALID_ADDRESS ||
            api.apuMapApu(arrayApus[i]) != nullptr) {
            std::fprintf(stderr, "FAIL: released SHAPE context array %zu remained mapped\n", i);
            return false;
        }
    }

    // Re-allocate with partial counts (zero-count arrays must stay nullptr).
    ACP_SHAPE_CONTEXTS partial{};
    partial.numXmaContexts = 4u;
    if (FAILED(api.allocateShapeContexts(&partial)) ||
        partial.aSrcContexts != nullptr || partial.aEqContexts != nullptr ||
        partial.aFiltContexts != nullptr || partial.aDmaContexts != nullptr ||
        partial.aPcmContexts != nullptr || partial.aXmaContexts == nullptr ||
        !api.apuIsVirtValid(partial.aXmaContexts, APU_CACHE_LINE_ALIGNMENT)) {
        std::fputs("FAIL: partial SHAPE context reallocation failed\n", stderr);
        api.releaseShapeContexts();
        return false;
    }
    if (FAILED(api.releaseShapeContexts())) {
        std::fputs("FAIL: second AcpHalReleaseShapeContexts failed\n", stderr);
        return false;
    }

    std::puts("PASS: SHAPE hardware context pool alloc, APU mapping, and release verified");
    return true;
}

#ifdef PC_ACPHAL_DESKTOP_TEST
bool TestAcpHalInterface(const AcpHalExports& api)
{
    if (api.create(nullptr) != E_POINTER) {
        std::fputs("FAIL: AcpHalCreate(nullptr) should return E_POINTER\n", stderr);
        return false;
    }

    IAcpHal* hal = nullptr;
    HRESULT hr = api.create(&hal);
    if (FAILED(hr) || !hal) {
        std::fprintf(stderr, "FAIL: AcpHalCreate failed (hr=0x%08lX)\n", hr);
        return false;
    }

    // Verify IUnknown QueryInterface / AddRef / Release.
    IUnknown* unk = nullptr;
    if (FAILED(hal->QueryInterface(__uuidof(IUnknown), reinterpret_cast<void**>(&unk))) || !unk) {
        std::fputs("FAIL: QueryInterface(IID_IUnknown) failed\n", stderr);
        hal->Release();
        return false;
    }
    IAcpHal* hal2 = nullptr;
    if (FAILED(unk->QueryInterface(__uuidof(IAcpHal), reinterpret_cast<void**>(&hal2))) ||
        hal2 != hal) {
        std::fputs("FAIL: QueryInterface(IID_IAcpHal) failed\n", stderr);
        unk->Release();
        hal->Release();
        return false;
    }
    const GUID bogusIid = {0x11111111u, 0x2222u, 0x3333u, {0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xAA, 0xBB}};
    void* bogusOut = reinterpret_cast<void*>(0x1);
    if (hal->QueryInterface(bogusIid, &bogusOut) != E_NOINTERFACE || bogusOut != nullptr) {
        std::fputs("FAIL: QueryInterface for unknown IID did not return E_NOINTERFACE\n", stderr);
        hal2->Release();
        unk->Release();
        hal->Release();
        return false;
    }
    hal2->Release();
    unk->Release();

    // Operations before Connect must report ERROR_NOT_READY.
    ACP_MESSAGE msg{};
    if (hal->SubmitCommand(ACP_COMMAND_TYPE_NOOP, 1u, 0u, nullptr) != HRESULT_FROM_WIN32(ERROR_NOT_READY) ||
        hal->GetMessage(&msg, FALSE) != HRESULT_FROM_WIN32(ERROR_NOT_READY) ||
        hal->WaitForMessage(0u) != HRESULT_FROM_WIN32(ERROR_NOT_READY)) {
        std::fputs("FAIL: IAcpHal did not reject disconnected operations\n", stderr);
        hal->Release();
        return false;
    }

    // Connect validation and lifecycle.
    if (hal->Connect(0u, 16u) != E_INVALIDARG || hal->Connect(16u, 0u) != E_INVALIDARG) {
        std::fputs("FAIL: Connect did not reject zero queue length\n", stderr);
        hal->Release();
        return false;
    }
    if (FAILED(hal->Connect(16u, 16u))) {
        std::fputs("FAIL: Connect(16, 16) failed\n", stderr);
        hal->Release();
        return false;
    }
    if (hal->Connect(16u, 16u) != HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED)) {
        std::fputs("FAIL: duplicate Connect did not return ERROR_ALREADY_INITIALIZED\n", stderr);
        hal->Release();
        return false;
    }

    // Empty queue polling & timeout.
    if (hal->GetMessage(&msg, FALSE) != S_FALSE ||
        hal->WaitForMessage(10u) != HRESULT_FROM_WIN32(WAIT_TIMEOUT)) {
        std::fputs("FAIL: empty queue GetMessage/WaitForMessage behavior mismatch\n", stderr);
        hal->Release();
        return false;
    }

    // Attach manual-reset Win32 event.
    HANDLE msgEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!msgEvent || FAILED(hal->SetMessageEvent(msgEvent))) {
        std::fputs("FAIL: SetMessageEvent failed\n", stderr);
        if (msgEvent) {
            CloseHandle(msgEvent);
        }
        hal->Release();
        return false;
    }

    // Allocate two APU buffers and submit NOOP + real APU DMA + SYNC.
    constexpr UINT32 kDmaBytes = 4096u;
    void* srcVirt = nullptr;
    void* dstVirt = nullptr;
    APU_ADDRESS srcApu = 0u;
    APU_ADDRESS dstApu = 0u;
    if (FAILED(api.apuAlloc(&srcVirt, &srcApu, kDmaBytes, 64u, APU_ALLOC_CACHED)) ||
        FAILED(api.apuAlloc(&dstVirt, &dstApu, kDmaBytes, 64u, APU_ALLOC_CACHED))) {
        std::fputs("FAIL: failed to allocate DMA test APU buffers\n", stderr);
        CloseHandle(msgEvent);
        hal->Release();
        return false;
    }
    auto* srcBytes = static_cast<uint8_t*>(srcVirt);
    auto* dstBytes = static_cast<uint8_t*>(dstVirt);
    for (UINT32 i = 0; i < kDmaBytes; ++i) {
        srcBytes[i] = static_cast<uint8_t>((i * 13u + 5u) & 0xFFu);
    }

    ACP_DMA_COMMAND_DATA dma{};
    dma.apuSourceAddress = srcApu;
    dma.apuDestAddress = dstApu;
    dma.sizeInBytes = kDmaBytes;

    if (FAILED(hal->SubmitCommand(ACP_COMMAND_TYPE_NOOP, 101u, 0u, nullptr)) ||
        FAILED(hal->SubmitCommand(ACP_COMMAND_TYPE_DMA, 102u, 0u, &dma)) ||
        FAILED(hal->SubmitCommand(ACP_COMMAND_TYPE_SYNC, 103u, 0u, nullptr))) {
        std::fputs("FAIL: SubmitCommand failed for NOOP/DMA/SYNC sequence\n", stderr);
        api.apuFree(srcVirt);
        api.apuFree(dstVirt);
        CloseHandle(msgEvent);
        hal->Release();
        return false;
    }

    if (WaitForSingleObject(msgEvent, 0u) != WAIT_OBJECT_0 ||
        hal->WaitForMessage(100u) != S_OK) {
        std::fputs("FAIL: message event / WaitForMessage did not signal after SubmitCommand\n", stderr);
        api.apuFree(srcVirt);
        api.apuFree(dstVirt);
        CloseHandle(msgEvent);
        hal->Release();
        return false;
    }

    // Verify FIFO order and DMA payload copy.
    ACP_MESSAGE m1{}, m2{}, m3{};
    if (hal->GetMessage(&m1, FALSE) != S_OK ||
        hal->GetMessage(&m2, FALSE) != S_OK ||
        hal->GetMessage(&m3, FALSE) != S_OK ||
        m1.type != ACP_MESSAGE_TYPE_COMMAND_COMPLETED || m1.commandCompleted.commandId != 101u ||
        m1.commandCompleted.commandType != ACP_COMMAND_TYPE_NOOP || m1.commandCompleted.result != S_OK ||
        m2.type != ACP_MESSAGE_TYPE_COMMAND_COMPLETED || m2.commandCompleted.commandId != 102u ||
        m2.commandCompleted.commandType != ACP_COMMAND_TYPE_DMA || m2.commandCompleted.result != S_OK ||
        m2.commandCompleted.bytesTransferred != kDmaBytes ||
        m3.type != ACP_MESSAGE_TYPE_COMMAND_COMPLETED || m3.commandCompleted.commandId != 103u ||
        m3.commandCompleted.commandType != ACP_COMMAND_TYPE_SYNC || m3.commandCompleted.result != S_OK ||
        std::memcmp(srcBytes, dstBytes, kDmaBytes) != 0) {
        std::fputs("FAIL: FIFO completion messages or DMA transfer data mismatch\n", stderr);
        api.apuFree(srcVirt);
        api.apuFree(dstVirt);
        CloseHandle(msgEvent);
        hal->Release();
        return false;
    }

    if (WaitForSingleObject(msgEvent, 0u) != WAIT_TIMEOUT) {
        std::fputs("FAIL: manual-reset message event was not reset after draining queue\n", stderr);
        api.apuFree(srcVirt);
        api.apuFree(dstVirt);
        CloseHandle(msgEvent);
        hal->Release();
        return false;
    }

    // Invalid APU address in DMA should report E_INVALIDARG in completion message.
    ACP_DMA_COMMAND_DATA badDma{};
    badDma.apuSourceAddress = 0xDEADBEEFu;
    badDma.apuDestAddress = dstApu;
    badDma.sizeInBytes = 64u;
    if (FAILED(hal->SubmitCommand(ACP_COMMAND_TYPE_DMA, 104u, 0u, &badDma)) ||
        hal->GetMessage(&msg, FALSE) != S_OK ||
        msg.commandCompleted.commandId != 104u ||
        msg.commandCompleted.result != E_INVALIDARG) {
        std::fputs("FAIL: invalid-address DMA did not report E_INVALIDARG completion\n", stderr);
        api.apuFree(srcVirt);
        api.apuFree(dstVirt);
        CloseHandle(msgEvent);
        hal->Release();
        return false;
    }

    // Flowgraph lifecycle + SHAPE command + queue status tracking.
    ACP_SHAPE_CONTEXTS shapeCtx{};
    shapeCtx.numDmaContexts = 2u;
    if (FAILED(api.allocateShapeContexts(&shapeCtx))) {
        std::fputs("FAIL: could not allocate SHAPE context for IAcpHal test\n", stderr);
        api.apuFree(srcVirt);
        api.apuFree(dstVirt);
        CloseHandle(msgEvent);
        hal->Release();
        return false;
    }

    ACP_FLOWGRAPH_COMMAND_DATA fg{};
    fg.flowgraphId = 7u;
    fg.apuFlowgraphAddress = srcApu;
    fg.sizeInBytes = 256u;

    ACP_SHAPE_COMMAND_DATA shapeCmd{};
    shapeCmd.apuContextAddress = api.apuMapVirt(&shapeCtx.aDmaContexts[1]);
    shapeCmd.contextIndex = 1u;
    shapeCmd.contextType = ACP_SHAPE_CONTEXT_TYPE_DMA;

    ACP_QUEUE_STATUS qStatus{};
    if (FAILED(hal->SubmitCommand(ACP_COMMAND_TYPE_FLOWGRAPH_SUBMIT, 201u, 0u, &fg)) ||
        FAILED(hal->SubmitCommand(ACP_COMMAND_TYPE_SHAPE_PROCESS, 202u, 0u, &shapeCmd)) ||
        FAILED(hal->SubmitCommand(ACP_COMMAND_TYPE_FLOWGRAPH_SUSPEND, 203u, 0u, &fg)) ||
        FAILED(hal->SubmitCommand(ACP_COMMAND_TYPE_FLOWGRAPH_RESUME, 204u, 0u, &fg)) ||
        FAILED(hal->GetQueueStatus(&qStatus)) ||
        qStatus.connected != TRUE || qStatus.activeFlowgraphs != 1u || qStatus.messageQueueDepth != 4u) {
        std::fputs("FAIL: flowgraph/SHAPE submission or queue status mismatch\n", stderr);
        api.releaseShapeContexts();
        api.apuFree(srcVirt);
        api.apuFree(dstVirt);
        CloseHandle(msgEvent);
        hal->Release();
        return false;
    }
    if (FAILED(hal->SubmitCommand(ACP_COMMAND_TYPE_FLOWGRAPH_TERMINATE, 205u, 0u, &fg)) ||
        FAILED(hal->GetQueueStatus(&qStatus)) ||
        qStatus.activeFlowgraphs != 0u || qStatus.messageQueueDepth != 5u) {
        std::fputs("FAIL: flowgraph terminate did not clear activeFlowgraphs\n", stderr);
        api.releaseShapeContexts();
        api.apuFree(srcVirt);
        api.apuFree(dstVirt);
        CloseHandle(msgEvent);
        hal->Release();
        return false;
    }
    for (UINT32 expectedId = 201u; expectedId <= 205u; ++expectedId) {
        if (hal->GetMessage(&msg, FALSE) != S_OK ||
            msg.commandCompleted.commandId != expectedId ||
            msg.commandCompleted.result != S_OK) {
            std::fprintf(stderr, "FAIL: lifecycle completion mismatch for commandId %u\n", expectedId);
            api.releaseShapeContexts();
            api.apuFree(srcVirt);
            api.apuFree(dstVirt);
            CloseHandle(msgEvent);
            hal->Release();
            return false;
        }
    }
    api.releaseShapeContexts();
    api.apuFree(srcVirt);
    api.apuFree(dstVirt);

    // Ring-buffer wrap-around (40 commands through 16-slot ring) + ring-full backpressure.
    for (UINT32 id = 1000u; id < 1040u; ++id) {
        if (FAILED(hal->SubmitCommand(ACP_COMMAND_TYPE_NOOP, id, 0u, nullptr)) ||
            hal->GetMessage(&msg, FALSE) != S_OK ||
            msg.commandCompleted.commandId != id) {
            std::fprintf(stderr, "FAIL: ring wrap-around failed at commandId %u\n", id);
            CloseHandle(msgEvent);
            hal->Release();
            return false;
        }
    }
    for (UINT32 i = 0; i < 16u; ++i) {
        if (FAILED(hal->SubmitCommand(ACP_COMMAND_TYPE_NOOP, 2000u + i, 0u, nullptr))) {
            std::fputs("FAIL: could not fill 16-entry message ring\n", stderr);
            CloseHandle(msgEvent);
            hal->Release();
            return false;
        }
    }
    if (hal->SubmitCommand(ACP_COMMAND_TYPE_NOOP, 2016u, 0u, nullptr) != HRESULT_FROM_WIN32(ERROR_BUSY)) {
        std::fputs("FAIL: full message ring did not return ERROR_BUSY\n", stderr);
        CloseHandle(msgEvent);
        hal->Release();
        return false;
    }
    if (hal->FlushCommands() != S_OK) {
        std::fputs("FAIL: FlushCommands failed on a connected object\n", stderr);
        CloseHandle(msgEvent);
        hal->Release();
        return false;
    }
    if (FAILED(hal->FlushMessages()) || hal->GetMessage(&msg, FALSE) != S_FALSE) {
        std::fputs("FAIL: FlushMessages did not clear message ring\n", stderr);
        CloseHandle(msgEvent);
        hal->Release();
        return false;
    }

    // Cross-thread blocking WaitForMessage + GetMessage(wait=TRUE).
    std::thread producer([hal]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        hal->SubmitCommand(ACP_COMMAND_TYPE_SYNC, 9001u, 0u, nullptr);
    });
    const HRESULT waitHr = hal->WaitForMessage(3000u);
    ACP_MESSAGE asyncMsg{};
    const HRESULT popHr = hal->GetMessage(&asyncMsg, TRUE);
    producer.join();
    if (waitHr != S_OK || popHr != S_OK || asyncMsg.commandCompleted.commandId != 9001u) {
        std::fputs("FAIL: cross-thread WaitForMessage/GetMessage round-trip failed\n", stderr);
        CloseHandle(msgEvent);
        hal->Release();
        return false;
    }

    // Cross-thread WaitForMessage(INFINITE) woken cleanly by Disconnect().
    std::atomic<HRESULT> disconnectWaitHr{E_FAIL};
    std::thread waiter([hal, &disconnectWaitHr]() {
        disconnectWaitHr.store(hal->WaitForMessage(INFINITE), std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    if (FAILED(hal->Disconnect())) {
        std::fputs("FAIL: Disconnect failed\n", stderr);
        waiter.join();
        CloseHandle(msgEvent);
        hal->Release();
        return false;
    }
    waiter.join();
    if (disconnectWaitHr.load(std::memory_order_acquire) != HRESULT_FROM_WIN32(ERROR_NOT_READY)) {
        std::fprintf(stderr, "FAIL: waiter woke with 0x%08lX instead of ERROR_NOT_READY\n",
                     disconnectWaitHr.load());
        CloseHandle(msgEvent);
        hal->Release();
        return false;
    }

    hal->SetMessageEvent(nullptr);
    CloseHandle(msgEvent);
    const ULONG finalRef = hal->Release();
    if (finalRef != 0u) {
        std::fprintf(stderr, "FAIL: unexpected final IAcpHal refcount %lu\n", finalRef);
        return false;
    }

    std::puts("PASS: IAcpHal COM lifecycle, DMA, flowgraph, ring wrap-around, and cross-thread signaling verified");
    return true;
}

#else
bool TestStartupAllocation(const AcpHalExports& api)
{
    constexpr UINT32 startupBytes = 2240000;
    constexpr UINT32 startupAlignment = 2048;
    constexpr UINT32 startupFlags = 2;
    if (api.apuCreateHeap(477102080u, 2256384u) != S_OK) {
        std::fputs("FAIL: could not initialize the startup heap sizes\n", stderr);
        return false;
    }

    void* address = nullptr;
    const HRESULT result = api.apuAlloc(&address, nullptr, startupBytes, startupAlignment, startupFlags);
    if (FAILED(result) || !address) {
        std::fprintf(stderr, "FAIL: startup ApuAlloc returned 0x%08lX\n", result);
        return false;
    }

    const auto* last = static_cast<const uint8_t*>(address) + startupBytes - 1;
    const APU_ADDRESS base = api.apuMapVirt(address);
    const bool valid = result == S_OK && base != APU_INVALID_ADDRESS &&
        reinterpret_cast<uintptr_t>(address) % startupAlignment == 0 &&
        api.apuMapVirt(last) == base + startupBytes - 1;
    if (api.apuFree(address) != S_OK || !valid) {
        std::fputs("FAIL: startup ApuAlloc returned an invalid range\n", stderr);
        return false;
    }
    std::puts("PASS: startup ApuAlloc returned S_OK and a mapped 2,240,000-byte range");
    return true;
}

bool TestAcpHalInterface(const AcpHalExports& api)
{
    if (api.create(nullptr) != E_POINTER) {
        std::fputs("FAIL: AcpHalCreate(nullptr) should return E_POINTER\n", stderr);
        return false;
    }

    ScarlettAcpHal* hal = nullptr;
    if (api.create(&hal) != S_OK || !hal) {
        std::fputs("FAIL: Scarlett AcpHalCreate failed\n", stderr);
        return false;
    }

    const auto& vtable = *hal->vtable;
    if (!vtable.Connect || !vtable.Disconnect || !vtable.SubmitCommand ||
        !vtable.PopMessage || !vtable.GetNumMessages || !vtable.Destroy ||
        !vtable.ReservedSlot6 || !vtable.ReservedSlot7 || !vtable.ReservedSlot8 ||
        !vtable.ReservedSlot9 || !vtable.ReservedSlot10 || !vtable.ReservedSlot11) {
        std::fputs("FAIL: Scarlett AcpHal vtable contains nullptr slot\n", stderr);
        vtable.Destroy(hal);
        return false;
    }

    // Disconnecting before Connect must return ACP_E_NOT_CONNECTED.
    const HRESULT preConnectDisconnect = vtable.Disconnect(hal);
    const UINT32 startupPayload = 0xc0u;
    const HRESULT preConnectSubmit = vtable.SubmitCommand(hal, 2u, 0xf0f0f0f0ull, 0xffffffffu,
                                                          &startupPayload, 0u);
    const HRESULT invalid = vtable.Connect(hal, 0u, 0x1000u);
    // Connect with numMessages == 0 is explicitly allowed by GDKX acphal.h.
    const HRESULT connectZeroMsgs = vtable.Connect(hal, 16u, 0u);
    const HRESULT disconnectZeroMsgs = vtable.Disconnect(hal);
    const HRESULT connected = vtable.Connect(hal, 0x1000u, 0x1000u);
    const HRESULT duplicate = vtable.Connect(hal, 0x1000u, 0x1000u);

    // Registering only ERROR|DISCONNECTED (0xC0) must NOT emit COMMAND_COMPLETED messages.
    const HRESULT submit = vtable.SubmitCommand(hal, 2u, 0xf0f0f0f0ull, 0xffffffffu,
                                                 &startupPayload, 0u);
    const UINT32 countAfterC0 = vtable.GetNumMessages(hal);
    SCARLETT_ACP_MESSAGE emptyCheck{};
    const bool popAfterC0 = vtable.PopMessage(hal, &emptyCheck);

    // Register COMMAND_COMPLETED (0x10) and verify full 64-bit commandId + GetNumMessages + PopMessage bool.
    const UINT32 regCompletedMask = SCARLETT_ACP_MESSAGE_TYPE_COMMAND_COMPLETED;
    constexpr UINT64 kIdReg = 0x11223344F0F0F0F0ull;
    constexpr UINT64 kIdOp5 = 0xAABBCCDDF6F6F6F6ull;
    constexpr UINT64 kIdOp12 = 0x01020304F1F1F1F1ull;
    constexpr UINT64 kIdOp7 = 0x5566778800000012ull;
    constexpr UINT64 kIdOther = 0xDEADBEEF12345678ull;
    const HRESULT submitRegComp = vtable.SubmitCommand(hal, 2u, kIdReg, 0xffffffffu,
                                                       &regCompletedMask, 0u);
    // commandId == 0 must not post COMMAND_COMPLETED per GDKX acphal.h.
    const UINT32 voiceIdx = 17u;
    const HRESULT submitZeroId = vtable.SubmitCommand(hal, 5u, 0ull, 0xffffffffu, &voiceIdx, 0u);
    const HRESULT submitOp5 = vtable.SubmitCommand(hal, 5u, kIdOp5, 100u, &voiceIdx, 0u);
    const SCARLETT_ACP_XMA_CONSUME_PAYLOAD consumePayload{voiceIdx, 12u};
    const HRESULT submitOp12 = vtable.SubmitCommand(hal, 0x12u, kIdOp12, 101u, &consumePayload, 0u);
    const UINT32 midNumMessages = vtable.GetNumMessages(hal);
    const HRESULT submitOp7 = vtable.SubmitCommand(hal, 7u, kIdOp7, 102u, &voiceIdx, 0u);

    // Test optional APU notification address completion write-back.
    void* notifyVirt = nullptr;
    APU_ADDRESS notifyApu = APU_INVALID_ADDRESS;
    bool notifyOk = false;
    if (api.apuAlloc(&notifyVirt, &notifyApu, 64u, 64u, APU_ALLOC_NONCACHED) == S_OK && notifyVirt) {
        auto* notifyWord = static_cast<volatile UINT32*>(notifyVirt);
        *notifyWord = 0u;
        const HRESULT submitOther = vtable.SubmitCommand(hal, 0x2au, kIdOther, 103u, nullptr, notifyApu);
        notifyOk = (submitOther == S_OK) && (*notifyWord != 0u);
        api.apuFree(notifyVirt);
    }

    const UINT32 fullNumMessages = vtable.GetNumMessages(hal);
    SCARLETT_ACP_MESSAGE popped[5]{};
    bool popSequenceOk = (fullNumMessages == 5u);
    for (int i = 0; i < 5; ++i) {
        if (!vtable.PopMessage(hal, &popped[i])) {
            popSequenceOk = false;
            break;
        }
    }
    const UINT32 afterDrainCount = vtable.GetNumMessages(hal);
    const bool popEmpty = vtable.PopMessage(hal, &popped[0]);
    const bool popNull = vtable.PopMessage(hal, nullptr);
    const bool popFieldsOk = popSequenceOk &&
        popped[0].type == SCARLETT_ACP_MESSAGE_TYPE_COMMAND_COMPLETED &&
        popped[0].commandCompleted.commandType == 2u &&
        popped[0].commandCompleted.commandId == kIdReg &&
        popped[0].commandCompleted.audioFrame == 0xffffffffu &&
        popped[1].type == SCARLETT_ACP_MESSAGE_TYPE_COMMAND_COMPLETED &&
        popped[1].commandCompleted.commandType == 5u &&
        popped[1].commandCompleted.commandId == kIdOp5 &&
        popped[1].commandCompleted.audioFrame == 100u &&
        popped[2].type == SCARLETT_ACP_MESSAGE_TYPE_COMMAND_COMPLETED &&
        popped[2].commandCompleted.commandType == 0x12u &&
        popped[2].commandCompleted.commandId == kIdOp12 &&
        popped[2].commandCompleted.audioFrame == 101u &&
        popped[3].type == SCARLETT_ACP_MESSAGE_TYPE_COMMAND_COMPLETED &&
        popped[3].commandCompleted.commandType == 7u &&
        popped[3].commandCompleted.commandId == kIdOp7 &&
        popped[3].commandCompleted.audioFrame == 102u &&
        popped[4].type == SCARLETT_ACP_MESSAGE_TYPE_COMMAND_COMPLETED &&
        popped[4].commandCompleted.commandType == 0x2au &&
        popped[4].commandCompleted.commandId == kIdOther &&
        popped[4].commandCompleted.audioFrame == 103u &&
        afterDrainCount == 0u &&
        !popEmpty &&
        !popNull;

    // Reserved slots 6..11 must execute safely.
    const HRESULT probesHr =
        vtable.ReservedSlot6(hal, 1, 2, 3, 4) |
        vtable.ReservedSlot7(hal, 1, 2, 3, 4) |
        vtable.ReservedSlot8(hal, 1, 2, 3, 4) |
        vtable.ReservedSlot9(hal, 1, 2, 3, 4) |
        vtable.ReservedSlot10(hal, 1, 2, 3, 4) |
        vtable.ReservedSlot11(hal, 1, 2, 3, 4);

    SYSTEM_INFO systemInfo{};
    GetSystemInfo(&systemInfo);
    const SIZE_T pageSize = systemInfo.dwPageSize;
    auto* pages = static_cast<uint8_t*>(VirtualAlloc(nullptr, 2 * pageSize, MEM_RESERVE, PAGE_NOACCESS));
    bool payloadBoundaryPassed = false;
    if (pages && VirtualAlloc(pages, pageSize, MEM_COMMIT, PAGE_READWRITE)) {
        auto* wordAtPageEnd = pages + pageSize - sizeof(startupPayload);
        std::memcpy(wordAtPageEnd, &startupPayload, sizeof(startupPayload));
        SetLastError(ERROR_BUSY);
        const HRESULT pageEnd = vtable.SubmitCommand(hal, 2u, 0xf0f0f0f0u, 0xffffffffu,
                                                      wordAtPageEnd, 0u);
        const HRESULT unreadable = vtable.SubmitCommand(hal, 2u, 0xf0f0f0f0u, 0xffffffffu,
                                                         pages + pageSize, 0u);
        const HRESULT nullPayload = vtable.SubmitCommand(hal, 2u, 0xf0f0f0f0u, 0xffffffffu,
                                                          nullptr, 0u);
        payloadBoundaryPassed = pageEnd == S_OK && unreadable == E_INVALIDARG &&
            nullPayload == E_INVALIDARG && GetLastError() == ERROR_BUSY &&
            std::memcmp(wordAtPageEnd, &startupPayload, sizeof(startupPayload)) == 0;
    }
    if (pages) {
        VirtualFree(pages, 0, MEM_RELEASE);
    }

    // Verify wrap-around beyond 4096 queued completions never stalls with ERROR_BUSY.
    bool wrapOk = true;
    for (UINT32 i = 0u; i < 4200u; ++i) {
        if (vtable.SubmitCommand(hal, 0x12u, 0xf1f1f1f1u, 0xffffffffu, &consumePayload, 0u) != S_OK) {
            wrapOk = false;
            break;
        }
    }

    // Disconnect with DISCONNECTED (0x80) registered must return S_OK and post ACP_MESSAGE_TYPE_DISCONNECTED.
    const HRESULT disconnectOk = vtable.Disconnect(hal);
    const HRESULT doubleDisconnect = vtable.Disconnect(hal);
    const UINT32 postDiscCount = vtable.GetNumMessages(hal);
    SCARLETT_ACP_MESSAGE discMsg{};
    const bool poppedDisc = vtable.PopMessage(hal, &discMsg);
    const bool discMsgOk = (disconnectOk == S_OK) &&
        (doubleDisconnect == ACP_E_NOT_CONNECTED) &&
        (postDiscCount == 1u) &&
        poppedDisc &&
        (discMsg.type == SCARLETT_ACP_MESSAGE_TYPE_DISCONNECTED) &&
        (vtable.GetNumMessages(hal) == 0u) &&
        !vtable.PopMessage(hal, &discMsg);
    const HRESULT reconnected = vtable.Connect(hal, 0x1000u, 0x1000u);
    const HRESULT finalDisconnect = vtable.Disconnect(hal);
    vtable.Destroy(hal);

    if (preConnectDisconnect != ACP_E_NOT_CONNECTED ||
        preConnectSubmit != ACP_E_NOT_CONNECTED ||
        invalid != E_INVALIDARG ||
        connectZeroMsgs != S_OK || disconnectZeroMsgs != S_OK ||
        connected != S_OK ||
        duplicate != ACP_E_ALREADY_CONNECTED ||
        submit != S_OK || countAfterC0 != 0u || popAfterC0 ||
        submitRegComp != S_OK || submitZeroId != S_OK ||
        submitOp5 != S_OK || submitOp12 != S_OK ||
        midNumMessages != 3u ||
        submitOp7 != S_OK || !notifyOk ||
        !popFieldsOk || probesHr != S_OK ||
        !payloadBoundaryPassed || !wrapOk || !discMsgOk ||
        reconnected != S_OK || finalDisconnect != S_OK) {
        std::fputs("FAIL: Scarlett AcpHal vtable startup or lifecycle mismatch\n", stderr);
        return false;
    }
    std::puts("PASS: Scarlett AcpHal GDKX vtable (Disconnect HRESULT, 64-bit commandId, bool PopMessage, UINT32 GetNumMessages) verified");
    std::puts("PASS: startup payload at page boundary, unreadable, null and >4096 wrap preserve semantics");
    return true;
}
#endif

class ShapeCommandTest
{
public:
    explicit ShapeCommandTest(const AcpHalExports& api) : api(api) {}

    ~ShapeCommandTest()
    {
        if (hal) {
#ifdef PC_ACPHAL_DESKTOP_TEST
            hal->Release();
#else
            hal->vtable->Destroy(hal);
#endif
        }
        api.releaseShapeContexts();
        for (void* buffer : buffers) {
            if (buffer) {
                api.apuFree(buffer);
            }
        }
    }

    HRESULT Connect()
    {
#ifdef PC_ACPHAL_DESKTOP_TEST
        return hal->Connect(4u, 4u);
#else
        return hal->vtable->Connect(hal, 4u, 4u);
#endif
    }

    void Disconnect()
    {
#ifdef PC_ACPHAL_DESKTOP_TEST
        hal->Disconnect();
#else
        hal->vtable->Disconnect(hal);
#endif
    }

    bool Expect(ACP_COMMAND_TYPE type, const ACP_SHAPE_COMMAND_DATA& command,
                HRESULT expectedResult, UINT32 expectedBytes = 0u)
    {
        const UINT32 id = nextId++;
#ifdef PC_ACPHAL_DESKTOP_TEST
        ACP_MESSAGE message{};
        if (hal->SubmitCommand(type, id, 0u, &command) != S_OK ||
            hal->GetMessage(&message, FALSE) != S_OK) {
            return false;
        }
        return message.type == ACP_MESSAGE_TYPE_COMMAND_COMPLETED &&
            message.commandCompleted.commandType == type && message.commandCompleted.commandId == id &&
            message.commandCompleted.contextIndex == command.contextIndex &&
            message.commandCompleted.result == expectedResult &&
            message.commandCompleted.bytesTransferred == expectedBytes;
#else
        (void)expectedBytes;
        SCARLETT_ACP_MESSAGE message{};
        const auto& vt = *hal->vtable;
        if (vt.SubmitCommand(hal, type, id, PC_ACPHAL_SHAPE_COMMAND_TAG, &command, sizeof(command)) !=
            expectedResult) {
            return false;
        }
        if (FAILED(expectedResult)) {
            return !vt.PopMessage(hal, &message);
        }
        if (!vt.PopMessage(hal, &message)) {
            return false;
        }
        return message.type == SCARLETT_ACP_MESSAGE_TYPE_COMMAND_COMPLETED &&
            message.commandCompleted.commandType == static_cast<UINT32>(type) &&
            message.commandCompleted.commandId == id &&
            message.commandCompleted.audioFrame == PC_ACPHAL_SHAPE_COMMAND_TAG;
#endif
    }

    const AcpHalExports& api;
    AcpHalFactoryObject* hal = nullptr;
    std::array<void*, 2> buffers{};
    UINT32 nextId = 1u;
};

bool TestShapeProcessing(const AcpHalExports& api)
{
    constexpr auto process = ACP_COMMAND_TYPE_SHAPE_PROCESS;
    constexpr auto configure = ACP_COMMAND_TYPE_CONFIGURE_SHAPE_CONTEXTS;
    constexpr UINT32 bufferBytes = 4096u;
    ShapeCommandTest test(api);
    ACP_SHAPE_CONTEXTS contexts{};
    contexts.numDmaContexts = 1u;
    contexts.numPcmContexts = 2u;
    contexts.numXmaContexts = 1u;
    APU_ADDRESS inputApu = 0u;
    APU_ADDRESS outputApu = 0u;
    if (api.create(&test.hal) != S_OK || test.Connect() != S_OK ||
        api.allocateShapeContexts(&contexts) != S_OK ||
        api.apuAlloc(&test.buffers[0], &inputApu, bufferBytes, 2048u, APU_ALLOC_NONCACHED) != S_OK ||
        api.apuAlloc(&test.buffers[1], &outputApu, bufferBytes, 64u, APU_ALLOC_CACHED) != S_OK) {
        std::fputs("FAIL: SHAPE processing test setup\n", stderr);
        return false;
    }
    auto* input = static_cast<uint8_t*>(test.buffers[0]);
    auto* output = static_cast<uint8_t*>(test.buffers[1]);
    auto& dma = contexts.aDmaContexts[0];
    dma.apuSourceAddress = inputApu;
    dma.apuDestAddress = inputApu + 2u;
    dma.transferSizeInBytes = 6u;
    const ACP_SHAPE_COMMAND_DATA dmaCommand{api.apuMapVirt(&dma), 0u, ACP_SHAPE_CONTEXT_TYPE_DMA, 0u};
    constexpr std::array<uint8_t, 8> dmaInput{1, 2, 3, 4, 5, 6, 7, 8};
    constexpr std::array<uint8_t, 8> dmaExpected{1, 2, 1, 2, 3, 4, 5, 6};
    std::memcpy(input, dmaInput.data(), dmaInput.size());

#ifndef PC_ACPHAL_DESKTOP_TEST
    const auto& vt = *test.hal->vtable;
    SCARLETT_ACP_MESSAGE legacy{};
    SetEnvironmentVariableW(L"PC_COMPAT_ACPHAL_SHAPE", L"0");
    const UINT32 id = test.nextId++;
    const UINT32 regComp = SCARLETT_ACP_MESSAGE_TYPE_COMMAND_COMPLETED;
    if (vt.SubmitCommand(test.hal, 2u, 0ull, 0xffffffffu, &regComp, 0u) != S_OK ||
        vt.SubmitCommand(test.hal, process, id, PC_ACPHAL_SHAPE_COMMAND_TAG,
                         &dmaCommand, sizeof(dmaCommand)) != S_OK ||
        !vt.PopMessage(test.hal, &legacy) ||
        legacy.type != SCARLETT_ACP_MESSAGE_TYPE_COMMAND_COMPLETED ||
        legacy.commandCompleted.commandId != id ||
        std::memcmp(input, dmaInput.data(), dmaInput.size()) != 0 ||
        !SetEnvironmentVariableW(L"PC_COMPAT_ACPHAL_SHAPE", L"1") ||
        vt.SubmitCommand(test.hal, process, id, PC_ACPHAL_SHAPE_COMMAND_TAG,
                         &dmaCommand, sizeof(UINT32)) != E_INVALIDARG ||
        vt.SubmitCommand(test.hal, process, id, PC_ACPHAL_SHAPE_COMMAND_TAG,
                         nullptr, sizeof(dmaCommand)) != E_INVALIDARG ||
        vt.PopMessage(test.hal, &legacy)) {
        std::fputs("FAIL: Scarlett SHAPE opt-in or tagged payload validation\n", stderr);
        return false;
    }
    std::puts("PASS: Scarlett gate preserves legacy behavior when off and rejects bad tagged payloads when on");
#endif

    if (!test.Expect(configure, dmaCommand, S_OK) || !test.Expect(process, dmaCommand, S_OK, 6u) ||
        dma.bytesTransferred != 6u || dma.status != 0u ||
        std::memcmp(input, dmaExpected.data(), dmaExpected.size()) != 0) {
        std::fputs("FAIL: SHAPE DMA overlapping mapped ranges\n", stderr);
        return false;
    }

    auto& pcm = contexts.aPcmContexts[1];
    pcm.apuInputBuffer = inputApu + 16u;
    pcm.apuOutputBuffer = inputApu + 128u;
    constexpr std::array<int16_t, 6> samples{-32768, 32767, -16384, 8192, 4096, -2048};
    std::memcpy(input + 16u, samples.data(), sizeof(samples));
    pcm.inputBufferBytes = sizeof(samples);
    pcm.outputBufferBytes = 8u;
    pcm.channelCount = 2u;
    pcm.readOffsetBytes = 4u;
    const ACP_SHAPE_COMMAND_DATA pcmCommand{api.apuMapVirt(&pcm), 1u, ACP_SHAPE_CONTEXT_TYPE_PCM, 0u};
    auto wrongIndex = pcmCommand;
    wrongIndex.contextIndex = 0u;
    if (api.apuFree(contexts.aPcmContexts) != E_INVALIDARG ||
        !test.Expect(process, wrongIndex, E_INVALIDARG) ||
        !test.Expect(process, pcmCommand, S_OK, 8u) ||
        pcm.readOffsetBytes != sizeof(samples) || pcm.writeOffsetBytes != 8u || pcm.status != 0u ||
        std::memcmp(input + 128u, samples.data() + 2u, 8u) != 0 ||
        !test.Expect(process, pcmCommand, S_OK, 0u)) {
        std::fputs("FAIL: SHAPE PCM16 output, descriptor ownership or index validation\n", stderr);
        return false;
    }

    constexpr std::array<float, 4> floatSamples{-0.75f, 0.25f, 0.5f, -0.125f};
    std::memcpy(input + 32u, floatSamples.data(), sizeof(floatSamples));
    pcm.apuInputBuffer = inputApu + 32u;
    pcm.apuOutputBuffer = outputApu + 32u;
    pcm.inputBufferBytes = sizeof(floatSamples);
    pcm.outputBufferBytes = sizeof(floatSamples);
    pcm.readOffsetBytes = 0u;
    pcm.sampleFormat = 1u;
    pcm.loopCount = 1u;
    if (!test.Expect(process, pcmCommand, E_NOTIMPL) || pcm.readOffsetBytes != 0u) {
        std::fputs("FAIL: unsupported PCM looping must preserve descriptor state\n", stderr);
        return false;
    }
    pcm.loopCount = 0u;
    pcm.apuOutputBuffer = outputApu + bufferBytes - 8u;
    if (!test.Expect(process, pcmCommand, E_INVALIDARG) || pcm.readOffsetBytes != 0u) {
        std::fputs("FAIL: SHAPE PCM output crossing an allocation boundary\n", stderr);
        return false;
    }
    pcm.apuOutputBuffer = outputApu + 32u;
    if (!test.Expect(process, pcmCommand, S_OK, sizeof(floatSamples)) ||
        pcm.writeOffsetBytes != sizeof(floatSamples) ||
        std::memcmp(output + 32u, floatSamples.data(), sizeof(floatSamples)) != 0) {
        std::fputs("FAIL: SHAPE float PCM output\n", stderr);
        return false;
    }
    std::puts("PASS: SHAPE DMA and bit-exact PCM16/float PCM, interior offsets, and range validation");

    // A 2048-byte mono packet with two complete 512-sample silent WMA Pro frames.
    // The first primes overlap-add and the decoder removes 64 samples of priming.
    constexpr std::array<uint8_t, 12> packetHeader{
        0x08, 0x00, 0x00, 0x00, 0x00, 0x41, 0x00, 0x01, 0x00, 0x41, 0x00, 0x00
    };
    std::memset(input, 0, 2048u);
    std::memset(output, 0xA5, bufferBytes);
    auto& xma = contexts.aXmaContexts[0];
    xma.apuInputBuffer0 = inputApu;
    xma.inputBuffer0Bytes = 2048u;
    xma.apuOutputBuffer = outputApu + 16u;
    xma.outputBufferBytes = 2048u;
    xma.validFlags = 1u;
    xma.sampleRateAndChannels = 32000u | (1u << 24u);
    const ACP_SHAPE_COMMAND_DATA xmaCommand{api.apuMapVirt(&xma), 0u, ACP_SHAPE_CONTEXT_TYPE_XMA, 0u};
    constexpr UINT32 decodedBytes = 448u * sizeof(int16_t);
    if (!test.Expect(process, xmaCommand, HRESULT_FROM_WIN32(ERROR_INVALID_DATA)) ||
        xma.errorStatus == 0u || xma.outputBufferWriteOffsetBytes != 0u || output[16] != 0xA5u) {
        std::fputs("FAIL: SHAPE XMA2 rejects malformed input without writing output\n", stderr);
        return false;
    }
    std::memcpy(input, packetHeader.data(), packetHeader.size());
    if (!test.Expect(process, xmaCommand, S_OK, decodedBytes) || xma.errorStatus != 0u ||
        xma.outputBufferWriteOffsetBytes != decodedBytes ||
        !std::all_of(output + 16u, output + 16u + decodedBytes, [](uint8_t sample) { return sample == 0u; }) ||
        output[15] != 0xA5u || output[16u + decodedBytes] != 0xA5u ||
        !test.Expect(process, xmaCommand, E_NOTIMPL)) {
        std::fputs("FAIL: SHAPE XMA2 decoded sample count, PCM data or bounds\n", stderr);
        return false;
    }
    std::puts("PASS: XMA2 decoded 448 mono PCM16 samples, preserved output guards, rejected malformed input");

    if (api.apuFree(test.buffers[1]) != S_OK) {
        std::fputs("FAIL: caller could not free an audio buffer after SHAPE processing\n", stderr);
        return false;
    }
    test.buffers[1] = nullptr;
    pcm.readOffsetBytes = 0u;
    if (!test.Expect(process, pcmCommand, E_INVALIDARG) ||
        api.releaseShapeContexts() != S_OK || api.apuMapApu(xmaCommand.apuContextAddress) != nullptr ||
        !test.Expect(process, xmaCommand, HRESULT_FROM_WIN32(ERROR_NOT_READY))) {
        std::fputs("FAIL: stale SHAPE mappings or context pool release\n", stderr);
        return false;
    }
    test.Disconnect();
    ACP_SHAPE_CONTEXTS recreated{};
    recreated.numDmaContexts = 1u;
    if (test.Connect() != S_OK || api.allocateShapeContexts(&recreated) != S_OK) {
        std::fputs("FAIL: SHAPE reconnect or pool recreation\n", stderr);
        return false;
    }
    const ACP_SHAPE_COMMAND_DATA recreatedCommand{
        api.apuMapVirt(recreated.aDmaContexts), 0u, ACP_SHAPE_CONTEXT_TYPE_DMA, 0u
    };
    if (!test.Expect(process, recreatedCommand, S_OK)) {
        std::fputs("FAIL: SHAPE processing after reconnect and pool recreation\n", stderr);
        return false;
    }
    SetEnvironmentVariableW(L"PC_COMPAT_ACPHAL_SHAPE", nullptr);
    std::puts("PASS: SHAPE mappings removed after free/release and processing resumed after reconnect");
    return true;
}

bool TestDefaultRealDspAndEnvToggles(const AcpHalExports& api)
{
    SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_ACPHAL_SHAPE", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_HEADLESS", L"1");

    ACP_SHAPE_CONTEXTS contexts{};
    contexts.numDmaContexts = 1u;
    contexts.numPcmContexts = 1u;
    void* buf = nullptr;
    APU_ADDRESS bufApu = 0u;
    AcpHalFactoryObject* hal = nullptr;
    if (api.create(&hal) != S_OK || !hal ||
        api.allocateShapeContexts(&contexts) != S_OK ||
        api.apuAlloc(&buf, &bufApu, 4096u, 64u, APU_ALLOC_NONCACHED) != S_OK) {
        std::fputs("FAIL: default real DSP test setup\n", stderr);
        return false;
    }

    auto* bytes = static_cast<uint8_t*>(buf);
    constexpr std::array<uint8_t, 4> kPattern{0x11u, 0x22u, 0x33u, 0x44u};
    std::memcpy(bytes, kPattern.data(), kPattern.size());
    auto& dma = contexts.aDmaContexts[0];
    dma.apuSourceAddress = bufApu;
    dma.apuDestAddress = bufApu + 64u;
    dma.transferSizeInBytes = 4u;

    auto& pcm = contexts.aPcmContexts[0];
    constexpr std::array<float, 4> kTone{0.25f, -0.25f, 0.5f, -0.5f};
    std::memcpy(bytes + 128u, kTone.data(), sizeof(kTone));
    pcm.apuInputBuffer = bufApu + 128u;
    pcm.apuOutputBuffer = bufApu + 256u;
    pcm.inputBufferBytes = sizeof(kTone);
    pcm.outputBufferBytes = sizeof(kTone);
    pcm.sampleFormat = 1u;
    pcm.channelCount = 2u;

#ifdef PC_ACPHAL_DESKTOP_TEST
    if (hal->Connect(8u, 8u) != S_OK) {
        std::fputs("FAIL: desktop Connect in default real DSP test\n", stderr);
        api.apuFree(buf);
        api.releaseShapeContexts();
        hal->Release();
        return false;
    }
    const ACP_SHAPE_COMMAND_DATA dmaCmd{api.apuMapVirt(&dma), 0u, ACP_SHAPE_CONTEXT_TYPE_DMA, 0u};
    const ACP_SHAPE_COMMAND_DATA pcmCmd{api.apuMapVirt(&pcm), 0u, ACP_SHAPE_CONTEXT_TYPE_PCM, 0u};
    ACP_MESSAGE msg{};
    const bool okDefault =
        hal->SubmitCommand(ACP_COMMAND_TYPE_SHAPE_PROCESS, 1u, 0u, &dmaCmd) == S_OK &&
        hal->GetMessage(&msg, FALSE) == S_OK && msg.commandCompleted.bytesTransferred == 4u &&
        std::memcmp(bytes + 64u, kPattern.data(), kPattern.size()) == 0 &&
        hal->SubmitCommand(ACP_COMMAND_TYPE_SHAPE_PROCESS, 2u, 0u, &pcmCmd) == S_OK &&
        hal->GetMessage(&msg, FALSE) == S_OK && msg.commandCompleted.bytesTransferred == sizeof(kTone) &&
        std::memcmp(bytes + 256u, kTone.data(), sizeof(kTone)) == 0;
    hal->Disconnect();
    hal->Release();
    api.apuFree(buf);
    api.releaseShapeContexts();
    SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_HEADLESS", nullptr);
    if (!okDefault) {
        std::fputs("FAIL: desktop default real DSP SHAPE check\n", stderr);
        return false;
    }
#else
    const auto& vt = *hal->vtable;
    if (vt.Connect(hal, 8u, 8u) != S_OK) {
        std::fputs("FAIL: Scarlett Connect in default real DSP test\n", stderr);
        api.apuFree(buf);
        api.releaseShapeContexts();
        vt.Destroy(hal);
        return false;
    }
    const ACP_SHAPE_COMMAND_DATA dmaCmd{api.apuMapVirt(&dma), 0u, ACP_SHAPE_CONTEXT_TYPE_DMA, 0u};
    const ACP_SHAPE_COMMAND_DATA pcmCmd{api.apuMapVirt(&pcm), 0u, ACP_SHAPE_CONTEXT_TYPE_PCM, 0u};
    const UINT32 startupWord = 0xC0u;
    const UINT32 regCompMask = SCARLETT_ACP_MESSAGE_TYPE_COMMAND_COMPLETED | startupWord;
    const UINT32 voiceIdx = 3u;
    const SCARLETT_ACP_XMA_CONSUME_PAYLOAD consume{voiceIdx, 4u};
    SCARLETT_ACP_MESSAGE msg{};
    const bool okDefault =
        vt.SubmitCommand(hal, ACP_COMMAND_TYPE_SHAPE_PROCESS, 1u, PC_ACPHAL_SHAPE_COMMAND_TAG,
                         &dmaCmd, sizeof(dmaCmd)) == S_OK &&
        vt.PopMessage(hal, &msg) && msg.commandCompleted.commandId == 1u &&
        std::memcmp(bytes + 64u, kPattern.data(), kPattern.size()) == 0 &&
        vt.SubmitCommand(hal, ACP_COMMAND_TYPE_SHAPE_PROCESS, 2u, PC_ACPHAL_SHAPE_COMMAND_TAG,
                         &pcmCmd, sizeof(pcmCmd)) == S_OK &&
        vt.PopMessage(hal, &msg) && msg.commandCompleted.commandId == 2u &&
        std::memcmp(bytes + 256u, kTone.data(), sizeof(kTone)) == 0 &&
        vt.SubmitCommand(hal, 2u, 0xf0f0f0f0u, 0xffffffffu, &startupWord, 0u) == S_OK &&
        vt.SubmitCommand(hal, 5u, 0xf6f6f6f6u, 0xffffffffu, &voiceIdx, 0u) == S_OK &&
        vt.SubmitCommand(hal, 0x12u, 0xf1f1f1f1u, 0xffffffffu, &consume, 0u) == S_OK &&
        vt.SubmitCommand(hal, 7u, voiceIdx + 1u, 0xffffffffu, &voiceIdx, 0u) == S_OK;
    const HRESULT discDefaultHr = vt.Disconnect(hal);

    // Verify PC_COMPAT_AUDIO_REAL_DSP=0 restores legacy stub path.
    SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", L"0");
    std::memset(bytes + 64u, 0, kPattern.size());
    const bool okLegacy =
        discDefaultHr == S_OK &&
        vt.Connect(hal, 8u, 8u) == S_OK &&
        vt.SubmitCommand(hal, 2u, 0xf0f0f0f0u, 0xffffffffu, &regCompMask, 0u) == S_OK &&
        vt.PopMessage(hal, &msg) && msg.commandCompleted.commandId == 0xf0f0f0f0u &&
        vt.SubmitCommand(hal, ACP_COMMAND_TYPE_SHAPE_PROCESS, 10u, PC_ACPHAL_SHAPE_COMMAND_TAG,
                         &dmaCmd, sizeof(dmaCmd)) == S_OK &&
        vt.PopMessage(hal, &msg) && msg.commandCompleted.commandId == 10u &&
        bytes[64u] == 0u;
    vt.Destroy(hal);
    api.apuFree(buf);
    api.releaseShapeContexts();
    SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_HEADLESS", nullptr);
    if (!okDefault || !okLegacy) {
        std::fputs("FAIL: Scarlett default real DSP or PC_COMPAT_AUDIO_REAL_DSP=0 fallback check\n", stderr);
        return false;
    }
#endif
    std::puts("PASS: default-ON real DSP (headless sink + SHAPE + Scarlett) and PC_COMPAT_AUDIO_REAL_DSP=0 fallback verified");
    return true;
}

#ifndef PC_ACPHAL_DESKTOP_TEST
bool TestScarlettXmaRingAndOwnWasapiToggle(const AcpHalExports& api)
{
    // 1. Default-OFF PC_COMPAT_ACPHAL_OWN_WASAPI (and headless unset) must connect/disconnect cleanly in offline mode.
    SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_HEADLESS", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_ACPHAL_OWN_WASAPI", nullptr);

    ACP_SHAPE_CONTEXTS contexts{};
    contexts.numXmaContexts = 350u;
    void* inBuf = nullptr;
    void* outBuf = nullptr;
    APU_ADDRESS inApu = 0u;
    APU_ADDRESS outApu = 0u;
    AcpHalFactoryObject* hal = nullptr;
    constexpr UINT32 kInputBytes = 4u * 2048u;
    constexpr UINT32 kRingBytes = 0x1700u; // 5888 bytes = 23 * 256 bytes (exact Scarlett per-voice ring size)
    if (api.create(&hal) != S_OK || !hal ||
        api.allocateShapeContexts(&contexts) != S_OK ||
        api.apuAlloc(&inBuf, &inApu, kInputBytes, 2048u, APU_ALLOC_NONCACHED) != S_OK ||
        api.apuAlloc(&outBuf, &outApu, kRingBytes, 2048u, APU_ALLOC_CACHED) != S_OK) {
        std::fputs("FAIL: Scarlett XMA ring test setup\n", stderr);
        return false;
    }

    const auto& vt = *hal->vtable;
    if (vt.Connect(hal, 4096u, 4096u) != S_OK) {
        std::fputs("FAIL: Scarlett Connect with PC_COMPAT_ACPHAL_OWN_WASAPI default-OFF\n", stderr);
        api.apuFree(outBuf);
        api.apuFree(inBuf);
        api.releaseShapeContexts();
        vt.Destroy(hal);
        return false;
    }

    // Populate 4 valid 2048-byte mono XMA2 packets (each packet emits 448..512 samples; 4 packets -> 3968 samples = 7936 bytes).
    constexpr std::array<uint8_t, 12> kXmaPktHeader{
        0x08u, 0x00u, 0x00u, 0x00u, 0x00u, 0x41u, 0x00u, 0x01u, 0x00u, 0x41u, 0x00u, 0x00u
    };
    auto* inBytes = static_cast<uint8_t*>(inBuf);
    std::memset(inBytes, 0, kInputBytes);
    for (UINT32 p = 0u; p < 4u; ++p) {
        std::memcpy(inBytes + p * 2048u, kXmaPktHeader.data(), kXmaPktHeader.size());
    }
    auto* outBytes = static_cast<uint8_t*>(outBuf);
    std::memset(outBytes, 0xA5, kRingBytes);

    constexpr UINT32 kVoice = 17u;
    auto& xma = contexts.aXmaContexts[kVoice];
    xma.apuInputBuffer0 = inApu;
    xma.inputBuffer0Bytes = kInputBytes;
    xma.apuOutputBuffer = outApu;
    xma.outputBufferBytes = kRingBytes;
    xma.validFlags = 1u;
    xma.sampleRateAndChannels = 32000u | (1u << 24u);

    // Unpopulated/corrupt context on voice 18 must be safely ignored with S_OK.
    constexpr UINT32 kBadVoice = 18u;
    auto& badXma = contexts.aXmaContexts[kBadVoice];
    badXma.apuInputBuffer0 = 0xDEADBEEFu;
    badXma.inputBuffer0Bytes = 4096u;
    badXma.apuOutputBuffer = 0xBEEFCAFEu;
    badXma.outputBufferBytes = kRingBytes;
    badXma.validFlags = 1u;

    const HRESULT op5Bad = vt.SubmitCommand(hal, 5u, 0xf6f6f6f6u, 0xffffffffu, &kBadVoice, 0u);
    const HRESULT op5Ok = vt.SubmitCommand(hal, 5u, 0xf6f6f6f6u, 0xffffffffu, &kVoice, 0u);
    const UINT32 wOffAfterOp5 = xma.outputBufferWriteOffsetBytes;
    // Initial fill leaves 256-byte guard gap -> 5888 - 256 = 5632 bytes written, guard gap stays 0xA5.
    const bool op5RingOk =
        op5Bad == S_OK && op5Ok == S_OK &&
        xma.errorStatus == 0u &&
        wOffAfterOp5 == (kRingBytes - 256u) &&
        std::all_of(outBytes, outBytes + wOffAfterOp5, [](uint8_t b) { return b == 0u; }) &&
        std::all_of(outBytes + wOffAfterOp5, outBytes + kRingBytes, [](uint8_t b) { return b == 0xA5u; });

    // Consume 12 * 256 = 3072 bytes via opcode=0x12 -> readOff advances to 3072 and remaining 2304 PCM bytes wrap past ring end.
    // 4 packets * 2 frames = 8 frames; frame 0 primes overlap-add -> 7*512 - 64 = 3520 samples = 7040 bytes; 7040 % 5888 = 1152.
    const SCARLETT_ACP_XMA_CONSUME_PAYLOAD consume{kVoice, 12u};
    const HRESULT op12Ok = vt.SubmitCommand(hal, 0x12u, 0xf1f1f1f1u, 0xffffffffu, &consume, 0u);
    const bool op12WrapOk =
        op12Ok == S_OK &&
        xma.outputBufferReadOffsetBytes == 3072u &&
        xma.outputBufferWriteOffsetBytes == 1152u &&
        std::all_of(outBytes + wOffAfterOp5, outBytes + kRingBytes, [](uint8_t b) { return b == 0u; }) &&
        std::all_of(outBytes, outBytes + 1152u, [](uint8_t b) { return b == 0u; });

    const HRESULT op7Ok = vt.SubmitCommand(hal, 7u, kVoice + 1u, 0xffffffffu, &kVoice, 0u);
    vt.Disconnect(hal);

    // Verify opt-in PC_COMPAT_ACPHAL_OWN_WASAPI=1 also connects/disconnects cleanly.
    SetEnvironmentVariableW(L"PC_COMPAT_ACPHAL_OWN_WASAPI", L"1");
    const bool ownWasapiOk = vt.Connect(hal, 64u, 64u) == S_OK;
    vt.Disconnect(hal);
    SetEnvironmentVariableW(L"PC_COMPAT_ACPHAL_OWN_WASAPI", nullptr);

    vt.Destroy(hal);
    api.apuFree(outBuf);
    api.apuFree(inBuf);
    api.releaseShapeContexts();

    if (!op5RingOk || !op12WrapOk || op7Ok != S_OK || !ownWasapiOk) {
        std::fprintf(stderr,
                     "FAIL: Scarlett XMA ring decode/wrap or PC_COMPAT_ACPHAL_OWN_WASAPI toggle failed "
                     "(op5=%d op12=%d op7=%d ownWasapi=%d rOff=%u wOff=%u)\n",
                     op5RingOk ? 1 : 0, op12WrapOk ? 1 : 0, op7Ok == S_OK ? 1 : 0,
                     ownWasapiOk ? 1 : 0, xma.outputBufferReadOffsetBytes, xma.outputBufferWriteOffsetBytes);
        return false;
    }
    std::puts("PASS: Scarlett opcode 5/0x12/7 XMA2 ring decode, wrap-around, bad-ctx safety, and opt-in WASAPI verified");
    return true;
}

bool TestSharedHostExportAndHardwareScarlettXma(const AcpHalExports& api)
{
    namespace audio = pc_compat::audio;

    // 1. Verify PcCompatAudioGetSharedHost rejects bad ABI versions and exposes V1 cleanly.
    if (api.getSharedHost(0u) != nullptr || api.getSharedHost(99u) != nullptr) {
        std::fputs("FAIL: PcCompatAudioGetSharedHost accepted invalid ABI version\n", stderr);
        return false;
    }
    const auto* shared = static_cast<const audio::PcCompatAudioSharedHostV1*>(
        api.getSharedHost(audio::kPcCompatAudioSharedHostAbiVersion));
    if (!shared || shared->abiVersion != audio::kPcCompatAudioSharedHostAbiVersion ||
        shared->abiSize < sizeof(audio::PcCompatAudioSharedHostV1) || !shared->GetTelemetrySnapshot) {
        std::fputs("FAIL: PcCompatAudioGetSharedHost returned invalid V1 table\n", stderr);
        return false;
    }

    // 2. Verify PC_COMPAT_AUDIO_OUTPUT=auto standby does NOT open an idle WASAPI stream on Connect,
    //    and real Scarlett hardware XMA2 context (slot 4: +0x10 count=350, +0x38 pointer) decodes into 0x1700 ring.
    SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_HEADLESS", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_ACPHAL_OWN_WASAPI", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_OUTPUT", L"auto");

    ACP_SHAPE_CONTEXTS contexts{};
    contexts.numPcmContexts = 350u; // Scarlett titles write context count (0x15E) at +0x10 and read pointer at +0x38
    void* inBuf = nullptr;
    void* outBuf = nullptr;
    APU_ADDRESS inApu = 0u;
    APU_ADDRESS outApu = 0u;
    AcpHalFactoryObject* hal = nullptr;
    constexpr UINT32 kInputPackets = 4u;
    constexpr UINT32 kInputBytes = kInputPackets * 2048u;
    constexpr UINT32 kRingBlocks = 23u; // 0x17 * 256 = 0x1700 bytes
    constexpr UINT32 kRingBytes = kRingBlocks * 256u;
    if (api.create(&hal) != S_OK || !hal ||
        api.allocateShapeContexts(&contexts) != S_OK || !contexts.aPcmContexts ||
        api.apuAlloc(&inBuf, &inApu, kInputBytes, 2048u, APU_ALLOC_NONCACHED) != S_OK ||
        api.apuAlloc(&outBuf, &outApu, kRingBytes, 2048u, APU_ALLOC_CACHED) != S_OK) {
        std::fputs("FAIL: hardware Scarlett XMA test setup\n", stderr);
        return false;
    }

    const auto& vt = *hal->vtable;
    if (vt.Connect(hal, 4096u, 4096u) != S_OK) {
        std::fputs("FAIL: Scarlett Connect in auto mode\n", stderr);
        api.apuFree(outBuf);
        api.apuFree(inBuf);
        api.releaseShapeContexts();
        vt.Destroy(hal);
        return false;
    }

    audio::PcCompatAudioTelemetrySnapshot snap0{};
    const bool autoStandbyOk =
        shared->GetTelemetrySnapshot(&snap0) == 0 &&
        snap0.outputMode == audio::PcCompatAudioOutputAuto &&
        snap0.wasapiActivated == 0u &&
        snap0.sharedProviderOwner == 1u;

    // Populate 4 valid mono XMA2 packets (3520 samples = 7040 bytes -> padded to 7168 = 28 blocks of 256B).
    constexpr std::array<uint8_t, 12> kXmaPktHeader{
        0x08u, 0x00u, 0x00u, 0x00u, 0x00u, 0x41u, 0x00u, 0x01u, 0x00u, 0x41u, 0x00u, 0x00u
    };
    auto* inBytes = static_cast<uint8_t*>(inBuf);
    std::memset(inBytes, 0, kInputBytes);
    for (UINT32 p = 0u; p < kInputPackets; ++p) {
        std::memcpy(inBytes + p * 2048u, kXmaPktHeader.data(), kXmaPktHeader.size());
    }
    auto* outBytes = static_cast<uint8_t*>(outBuf);
    std::memset(outBytes, 0xCC, kRingBytes);

    constexpr UINT32 kVoice = 42u;
    auto* const hwWords = reinterpret_cast<uint32_t*>(&contexts.aPcmContexts[kVoice]);
    std::memset(hwWords, 0, 64u);
    // w[0]: in0Packets=4 | in0Valid(bit20) | outBufBlocks=23(bits22..26) | writeBlock=0(bits27..31)
    hwWords[0] = (kInputPackets & 0xFFFu) | (1u << 20u) | (kRingBlocks << 22u);
    // w[1]: srCode=1 (32kHz, bits27..28) | mono(bit29=0) | outBufValid=1 (bit31=1 -> empty)
    hwWords[1] = (1u << 27u) | 0x80000000u;
    hwWords[5] = inApu;
    hwWords[7] = outApu;
    hwWords[9] = 0u; // readBlock = 0

    // Activate voice -> fills all 23 blocks (5888B), writeBlock wraps back to 0, bit31 clears (FULL).
    const HRESULT op5Hr = vt.SubmitCommand(hal, 5u, 0xf6f6f6f6u, 0xffffffffu, &kVoice, 0u);
    const uint32_t wBlkAfterOp5 = (hwWords[0] >> 27u) & 0x1Fu;
    const bool outValidAfterOp5 = ((hwWords[1] >> 31u) & 1u) != 0u;
    const bool op5HwOk =
        op5Hr == S_OK &&
        wBlkAfterOp5 == 0u &&
        !outValidAfterOp5 &&
        std::all_of(outBytes, outBytes + kRingBytes, [](uint8_t b) { return b == 0u; });

    // Consume 12 blocks via opcode=0x12 -> readBlock advances to 12, remaining 5 blocks (7168-5888=1280B)
    // refill at offset 0..1280 -> writeBlock becomes 5, outBufValid becomes 1, in0Valid clears.
    std::memset(outBytes, 0xAA, 12u * 256u);
    const SCARLETT_ACP_XMA_CONSUME_PAYLOAD consume{kVoice, 12u};
    const HRESULT op12Hr = vt.SubmitCommand(hal, 0x12u, 0xf1f1f1f1u, 0xffffffffu, &consume, 0u);
    const uint32_t rBlkAfterOp12 = hwWords[9] & 0x1Fu;
    const uint32_t wBlkAfterOp12 = (hwWords[0] >> 27u) & 0x1Fu;
    const bool outValidAfterOp12 = ((hwWords[1] >> 31u) & 1u) != 0u;
    const bool in0ValidAfterOp12 = ((hwWords[0] >> 20u) & 1u) != 0u;
    const bool op12HwOk =
        op12Hr == S_OK &&
        rBlkAfterOp12 == 12u &&
        wBlkAfterOp12 == 5u &&
        outValidAfterOp12 &&
        !in0ValidAfterOp12 &&
        std::all_of(outBytes, outBytes + 5u * 256u, [](uint8_t b) { return b == 0u; }) &&
        std::all_of(outBytes + 5u * 256u, outBytes + 12u * 256u, [](uint8_t b) { return b == 0xAAu; });

    audio::PcCompatAudioTelemetrySnapshot snap1{};
    const bool telemetryOk =
        shared->GetTelemetrySnapshot(&snap1) == 0 &&
        snap1.acphalFramesDecoded > snap0.acphalFramesDecoded &&
        snap1.wasapiActivated == 0u; // XMA2 memory offload did NOT open duplicate WASAPI stream!

    // Pushing direct final-mix PCM onto shared host in Auto mode activates WASAPI on demand.
    const uint32_t directStream = shared->CreatePcmStream(48000u, 2u, static_cast<uint32_t>(audio::MixBusId::BinkVideo), 48000u, 0.25f);
    std::vector<float> silence(480u * 2u, 0.0f);
    const uint32_t pushed = shared->PushPcmStreamFloat(directStream, silence.data(), 480u);
    audio::PcCompatAudioTelemetrySnapshot snap2{};
    const bool autoUpgradeOk =
        directStream != audio::kInvalidPcmStreamHandle &&
        pushed == 480u &&
        shared->GetTelemetrySnapshot(&snap2) == 0 &&
        snap2.wasapiActivated == 1u &&
        shared->DestroyPcmStream(directStream) == 1;

    const HRESULT op7Hr = vt.SubmitCommand(hal, 7u, kVoice + 1u, 0xffffffffu, &kVoice, 0u);
    vt.Disconnect(hal);
    vt.Destroy(hal);
    api.apuFree(outBuf);
    api.apuFree(inBuf);
    api.releaseShapeContexts();
    SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_OUTPUT", nullptr);

    if (!autoStandbyOk || !op5HwOk || !op12HwOk || !telemetryOk || !autoUpgradeOk || op7Hr != S_OK) {
        std::fprintf(stderr,
                     "FAIL: shared host / hw Scarlett XMA test failed (standby=%d op5=%d op12=%d telem=%d autoUp=%d op7=%d w5=%u w12=%u r12=%u)\n",
                     autoStandbyOk ? 1 : 0, op5HwOk ? 1 : 0, op12HwOk ? 1 : 0,
                     telemetryOk ? 1 : 0, autoUpgradeOk ? 1 : 0, op7Hr == S_OK ? 1 : 0,
                     wBlkAfterOp5, wBlkAfterOp12, rBlkAfterOp12);
        return false;
    }

    // 3. Verify incremental double-buffered hardware Scarlett XMA2 (in0=6 pkts + in1=2 pkts):
    //    op=5 only decodes enough packets to fill 23 ring blocks (leaving in0Valid==1),
    //    and draining in0 clears bit20 independently without clearing in1Valid (bit21).
    {
        ACP_SHAPE_CONTEXTS dbCtx{};
        dbCtx.numPcmContexts = 350u;
        void* in0Buf = nullptr;
        void* in1Buf = nullptr;
        void* ringBuf = nullptr;
        APU_ADDRESS in0Apu = 0u, in1Apu = 0u, ringApu = 0u;
        AcpHalFactoryObject* dbHal = nullptr;
        constexpr UINT32 kIn0Pkts = 6u;
        constexpr UINT32 kIn1Pkts = 2u;
        if (api.create(&dbHal) != S_OK || !dbHal ||
            api.allocateShapeContexts(&dbCtx) != S_OK ||
            api.apuAlloc(&in0Buf, &in0Apu, kIn0Pkts * 2048u, 2048u, APU_ALLOC_NONCACHED) != S_OK ||
            api.apuAlloc(&in1Buf, &in1Apu, kIn1Pkts * 2048u, 2048u, APU_ALLOC_NONCACHED) != S_OK ||
            api.apuAlloc(&ringBuf, &ringApu, kRingBytes, 2048u, APU_ALLOC_CACHED) != S_OK) {
            std::fputs("FAIL: double-buffer Scarlett XMA test setup\n", stderr);
            return false;
        }
        std::memset(in0Buf, 0, kIn0Pkts * 2048u);
        std::memset(in1Buf, 0, kIn1Pkts * 2048u);
        for (UINT32 p = 0u; p < kIn0Pkts; ++p) {
            std::memcpy(static_cast<uint8_t*>(in0Buf) + p * 2048u, kXmaPktHeader.data(), kXmaPktHeader.size());
        }
        for (UINT32 p = 0u; p < kIn1Pkts; ++p) {
            std::memcpy(static_cast<uint8_t*>(in1Buf) + p * 2048u, kXmaPktHeader.data(), kXmaPktHeader.size());
        }
        std::memset(ringBuf, 0xCC, kRingBytes);

        const auto& dbVt = *dbHal->vtable;
        bool dbOk = (dbVt.Connect(dbHal, 64u, 64u) == S_OK);
        constexpr UINT32 kDbVoice = 7u;
        auto* const w = reinterpret_cast<uint32_t*>(&dbCtx.aPcmContexts[kDbVoice]);
        std::memset(w, 0, 64u);
        w[0] = (kIn0Pkts & 0xFFFu) | (1u << 20u) | (1u << 21u) | (kRingBlocks << 22u);
        w[1] = (kIn1Pkts & 0xFFFu) | (1u << 27u) | 0x80000000u;
        w[5] = in0Apu;
        w[6] = in1Apu;
        w[7] = ringApu;
        w[9] = 0u;

        // op=5 fills 23 blocks (5888B) from the first 4 packets of in0; packets 4..5 remain -> bit20 & bit21 stay 1.
        dbOk = dbOk && (dbVt.SubmitCommand(dbHal, 5u, 0xf6f6f6f6u, 0xffffffffu, &kDbVoice, 0u) == S_OK);
        dbOk = dbOk && ((w[0] & (1u << 20u)) != 0u) && ((w[0] & (1u << 21u)) != 0u);

        // With frame-granular hardware cursor (512-sample = 1024B steps):
        // 6 packets = 12 frames = 5568 emitted samples = 11136B (43.5 blocks).
        // op=5 decodes 7 frames (3008 samples = 6016B -> writes 23 blocks = 5888B, 128B pending).
        // Consuming 16 blocks (4096B) needs 3968B -> decodes 4 frames (4096B), leaving Packet 5 Frame 1 still in in0 (bit20 == 1)!
        const SCARLETT_ACP_XMA_CONSUME_PAYLOAD c16{kDbVoice, 16u};
        dbOk = dbOk && (dbVt.SubmitCommand(dbHal, 0x12u, 0xf1f1f1f1u, 0xffffffffu, &c16, 0u) == S_OK);
        dbOk = dbOk && ((w[0] & (1u << 20u)) != 0u) && ((w[0] & (1u << 21u)) != 0u);

        // Consuming 8 more blocks (2048B) drains the final frame of in0 (bit20 clears to 0) and switches into in1!
        const SCARLETT_ACP_XMA_CONSUME_PAYLOAD c8{kDbVoice, 8u};
        dbOk = dbOk && (dbVt.SubmitCommand(dbHal, 0x12u, 0xf1f1f1f1u, 0xffffffffu, &c8, 0u) == S_OK);
        dbOk = dbOk && ((w[0] & (1u << 20u)) == 0u) && ((w[0] & (1u << 21u)) != 0u);

        // Finish draining remaining blocks until both inputs are completely empty.
        for (int step = 0; step < 3; ++step) {
            const SCARLETT_ACP_XMA_CONSUME_PAYLOAD c12{kDbVoice, 12u};
            dbOk = dbOk && (dbVt.SubmitCommand(dbHal, 0x12u, 0xf1f1f1f1u, 0xffffffffu, &c12, 0u) == S_OK);
        }
        dbOk = dbOk && ((w[0] & (1u << 20u)) == 0u) && ((w[0] & (1u << 21u)) == 0u);

        (void)dbVt.SubmitCommand(dbHal, 7u, kDbVoice + 1u, 0xffffffffu, &kDbVoice, 0u);
        dbVt.Disconnect(dbHal);
        dbVt.Destroy(dbHal);
        api.apuFree(ringBuf);
        api.apuFree(in1Buf);
        api.apuFree(in0Buf);
        api.releaseShapeContexts();
        if (!dbOk) {
            std::fputs("FAIL: incremental double-buffered hardware Scarlett XMA2 check failed\n", stderr);
            return false;
        }
    }

    std::puts("PASS: PcCompatAudioGetSharedHost V1, Auto->WASAPI lazy activation, and real Scarlett hardware bitfield XMA2 ring verified");
    return true;
}

bool TestScarlettXmaHardwareBitfieldsAndLooping(const AcpHalExports& api)
{
    // 1-frame (32-bit silent frame, more=0) and 2-frame (two 32-bit silent frames) mono XMA2 packet headers.
    constexpr std::array<uint8_t, 8> kOneFrameSkip1{
        0x04, 0x00, 0x00, 0x01, 0x00, 0x41, 0x00, 0x00
    };
    constexpr std::array<uint8_t, 12> kTwoFrameSkip1{
        0x08, 0x00, 0x00, 0x01, 0x00, 0x41, 0x00, 0x01, 0x00, 0x41, 0x00, 0x00
    };
    constexpr std::array<uint8_t, 12> kTwoFrameNoSkip{
        0x08, 0x00, 0x00, 0x00, 0x00, 0x41, 0x00, 0x01, 0x00, 0x41, 0x00, 0x00
    };
    constexpr UINT32 kRingBlocks = 23u;
    constexpr UINT32 kRingBytes = kRingBlocks * 256u;

    ACP_SHAPE_CONTEXTS ctx{};
    ctx.numPcmContexts = 350u;
    AcpHalFactoryObject* hal = nullptr;
    void* sharedIn = nullptr;
    void* outA = nullptr;
    void* outB = nullptr;
    void* ovBuf = nullptr;
    APU_ADDRESS sharedInApu = 0u, outAApu = 0u, outBApu = 0u, ovApu = 0u;
    if (api.create(&hal) != S_OK || !hal ||
        api.allocateShapeContexts(&ctx) != S_OK ||
        api.apuAlloc(&sharedIn, &sharedInApu, 4u * 2048u, 2048u, APU_ALLOC_NONCACHED) != S_OK ||
        api.apuAlloc(&outA, &outAApu, kRingBytes, 2048u, APU_ALLOC_CACHED) != S_OK ||
        api.apuAlloc(&outB, &outBApu, kRingBytes, 2048u, APU_ALLOC_CACHED) != S_OK ||
        api.apuAlloc(&ovBuf, &ovApu, 512u, 64u, APU_ALLOC_CACHED) != S_OK) {
        std::fputs("FAIL: TestScarlettXmaHardwareBitfieldsAndLooping allocation\n", stderr);
        return false;
    }

    const auto& vt = *hal->vtable;
    bool ok = (vt.Connect(hal, 64u, 64u) == S_OK);

    // 1. Paired voices sharing one in0 buffer with PacketSkipCount=1 (pkt[3]=1) and distinct w[2] bit offsets:
    //    Voice 0 owns packets 0 & 2 (1 frame each -> 2 frames total -> 448 samples = 896B -> 4 ring blocks).
    //    Voice 1 owns packets 1 & 3 (2 frames each -> 4 frames total -> 1472 samples = 2944B -> 12 ring blocks).
    auto* const inBytes = static_cast<uint8_t*>(sharedIn);
    std::memset(inBytes, 0, 4u * 2048u);
    std::memcpy(inBytes + 0u * 2048u, kOneFrameSkip1.data(), kOneFrameSkip1.size());
    std::memcpy(inBytes + 1u * 2048u, kTwoFrameSkip1.data(), kTwoFrameSkip1.size());
    std::memcpy(inBytes + 2u * 2048u, kOneFrameSkip1.data(), kOneFrameSkip1.size());
    std::memcpy(inBytes + 3u * 2048u, kTwoFrameSkip1.data(), kTwoFrameSkip1.size());
    std::memset(outA, 0xCC, kRingBytes);
    std::memset(outB, 0xCC, kRingBytes);

    constexpr UINT32 kVoiceA = 10u;
    constexpr UINT32 kVoiceB = 11u;
    auto* const wA = reinterpret_cast<uint32_t*>(&ctx.aPcmContexts[kVoiceA]);
    auto* const wB = reinterpret_cast<uint32_t*>(&ctx.aPcmContexts[kVoiceB]);
    std::memset(wA, 0, 64u);
    std::memset(wB, 0, 64u);
    wA[0] = (4u & 0xFFFu) | (1u << 20u) | (kRingBlocks << 22u);
    wA[1] = (1u << 27u) | 0x80000000u;
    wA[2] = 0x20u; // Packet 0 payload start
    wA[5] = sharedInApu;
    wA[7] = outAApu;
    wA[8] = ovApu;

    wB[0] = (4u & 0xFFFu) | (1u << 20u) | (kRingBlocks << 22u);
    wB[1] = (1u << 27u) | 0x80000000u;
    wB[2] = 16384u + 0x20u; // Packet 1 payload start (0x4020)
    wB[5] = sharedInApu;
    wB[7] = outBApu;

    ok = ok && (vt.SubmitCommand(hal, 5u, 0xf6f6f6f6u, 0xffffffffu, &kVoiceA, 0u) == S_OK);
    ok = ok && (vt.SubmitCommand(hal, 5u, 0xf6f6f6f6u, 0xffffffffu, &kVoiceB, 0u) == S_OK);
    const uint32_t wBlkA = (wA[0] >> 27u) & 0x1Fu;
    const uint32_t wBlkB = (wB[0] >> 27u) & 0x1Fu;
    ok = ok && (wBlkA == 4u) && ((wA[0] & (1u << 20u)) == 0u);
    ok = ok && (wBlkB == 12u) && ((wB[0] & (1u << 20u)) == 0u);
    (void)vt.SubmitCommand(hal, 7u, kVoiceA + 1u, 0xffffffffu, &kVoiceA, 0u);
    (void)vt.SubmitCommand(hal, 7u, kVoiceB + 1u, 0xffffffffu, &kVoiceB, 0u);

    // 2. SubframeSkipCount (w[1] bits 26..24 = 2 -> skip 256 samples = 512B = 2 blocks).
    //    2 packets * 2 frames = 1472 samples = 2944B (12 blocks); skipping 256 samples -> 1216 samples = 2432B (10 blocks).
    std::memset(inBytes, 0, 2u * 2048u);
    std::memcpy(inBytes + 0u * 2048u, kTwoFrameNoSkip.data(), kTwoFrameNoSkip.size());
    std::memcpy(inBytes + 1u * 2048u, kTwoFrameNoSkip.data(), kTwoFrameNoSkip.size());
    constexpr UINT32 kVoiceSkip = 12u;
    auto* const wS = reinterpret_cast<uint32_t*>(&ctx.aPcmContexts[kVoiceSkip]);
    std::memset(wS, 0, 64u);
    wS[0] = (2u & 0xFFFu) | (1u << 20u) | (kRingBlocks << 22u);
    wS[1] = (2u << 24u) | (1u << 27u) | 0x80000000u; // SubframeSkipCount = 2
    wS[2] = 0x20u;
    wS[5] = sharedInApu;
    wS[7] = outAApu;
    ok = ok && (vt.SubmitCommand(hal, 5u, 0xf6f6f6f6u, 0xffffffffu, &kVoiceSkip, 0u) == S_OK);
    const uint32_t wBlkSkip = (wS[0] >> 27u) & 0x1Fu;
    const uint32_t remSfSkip = (wS[1] >> 24u) & 7u;
    ok = ok && (wBlkSkip == 10u) && (remSfSkip == 0u);
    (void)vt.SubmitCommand(hal, 7u, kVoiceSkip + 1u, 0xffffffffu, &kVoiceSkip, 0u);

    // 3. Hardware looping: finite LoopCount=2 & infinite LoopCount=0xFF on a 1-packet buffer.
    //    LoopStart=0x20, LoopEnd=0x40 (frame 1 of packet 0), LoopSubframeEnd=3 (full 512 samples).
    constexpr UINT32 kVoiceLoopFin = 13u;
    auto* const wLF = reinterpret_cast<uint32_t*>(&ctx.aPcmContexts[kVoiceLoopFin]);
    std::memset(wLF, 0, 64u);
    wLF[0] = (1u & 0xFFFu) | (2u << 12u) | (1u << 20u) | (kRingBlocks << 22u); // LoopCount = 2
    wLF[1] = (3u << 12u) | (1u << 27u) | 0x80000000u; // LoopSubframeEnd = 3
    wLF[2] = 0x20u;
    wLF[3] = 0x20u; // LoopStart
    wLF[4] = 0x40u; // LoopEnd (frame 1 starts at bit 64 = 0x40)
    wLF[5] = sharedInApu;
    wLF[7] = outAApu;
    ok = ok && (vt.SubmitCommand(hal, 5u, 0xf6f6f6f6u, 0xffffffffu, &kVoiceLoopFin, 0u) == S_OK);
    // 3 passes * 2 frames = 6 frames -> 5 emitted frames = 2560-64 = 2496 samples = 4992B -> 20 blocks;
    // after finishing 2 loops + final pass, LoopCount==0 and in0Valid clears.
    const uint32_t wBlkFin = (wLF[0] >> 27u) & 0x1Fu;
    const uint32_t remLoopFin = (wLF[0] >> 12u) & 0xFFu;
    ok = ok && (wBlkFin == 20u) && (remLoopFin == 0u) && ((wLF[0] & (1u << 20u)) == 0u);
    (void)vt.SubmitCommand(hal, 7u, kVoiceLoopFin + 1u, 0xffffffffu, &kVoiceLoopFin, 0u);

    constexpr UINT32 kVoiceLoopInf = 14u;
    auto* const wLI = reinterpret_cast<uint32_t*>(&ctx.aPcmContexts[kVoiceLoopInf]);
    std::memset(wLI, 0, 64u);
    wLI[0] = (1u & 0xFFFu) | (0xFFu << 12u) | (1u << 20u) | (kRingBlocks << 22u); // LoopCount = 0xFF (infinite)
    wLI[1] = (3u << 12u) | (1u << 27u) | 0x80000000u;
    wLI[2] = 0x20u;
    wLI[3] = 0x20u;
    wLI[4] = 0x40u;
    wLI[5] = sharedInApu;
    wLI[7] = outBApu;
    ok = ok && (vt.SubmitCommand(hal, 5u, 0xf6f6f6f6u, 0xffffffffu, &kVoiceLoopInf, 0u) == S_OK);
    ok = ok && (((wLI[0] >> 12u) & 0xFFu) == 0xFFu) && ((wLI[0] & (1u << 20u)) != 0u);
    for (int step = 0; step < 5; ++step) {
        const SCARLETT_ACP_XMA_CONSUME_PAYLOAD c12{kVoiceLoopInf, 12u};
        ok = ok && (vt.SubmitCommand(hal, 0x12u, 0xf1f1f1f1u, 0xffffffffu, &c12, 0u) == S_OK);
        ok = ok && (((wLI[0] >> 12u) & 0xFFu) == 0xFFu) && ((wLI[0] & (1u << 20u)) != 0u);
    }
    (void)vt.SubmitCommand(hal, 7u, kVoiceLoopInf + 1u, 0xffffffffu, &kVoiceLoopInf, 0u);

    // 4. Mid-stream handoff with non-zero w[8] 512-byte overlap buffer (ctxReadBit > 0x20 -> restores overlap, skips priming).
    auto* const ovSamples = static_cast<int16_t*>(ovBuf);
    for (int i = 0; i < 256; ++i) {
        ovSamples[i] = 1024;
    }
    constexpr UINT32 kVoiceHandoff = 15u;
    auto* const wH = reinterpret_cast<uint32_t*>(&ctx.aPcmContexts[kVoiceHandoff]);
    std::memset(wH, 0, 64u);
    wH[0] = (2u & 0xFFFu) | (1u << 20u) | (kRingBlocks << 22u);
    wH[1] = (1u << 27u) | 0x80000000u;
    wH[2] = 0x40u; // Resuming at Frame 1 (> 0x20)
    wH[5] = sharedInApu;
    wH[7] = outAApu;
    wH[8] = ovApu;
    std::memset(outA, 0xAA, kRingBytes);
    ok = ok && (vt.SubmitCommand(hal, 5u, 0xf6f6f6f6u, 0xffffffffu, &kVoiceHandoff, 0u) == S_OK);
    // Restored overlap disables initial skipFrame/64-sample delay: 3 remaining frames (pkt0 f1 + pkt1 f0,f1) = 1536 samples = 3072B = 12 blocks!
    const uint32_t wBlkHandoff = (wH[0] >> 27u) & 0x1Fu;
    ok = ok && (wBlkHandoff == 12u);
    (void)vt.SubmitCommand(hal, 7u, kVoiceHandoff + 1u, 0xffffffffu, &kVoiceHandoff, 0u);

    vt.Disconnect(hal);
    vt.Destroy(hal);
    api.apuFree(ovBuf);
    api.apuFree(outB);
    api.apuFree(outA);
    api.apuFree(sharedIn);
    api.releaseShapeContexts();

    if (!ok) {
        std::fprintf(stderr,
                     "FAIL: Scarlett hardware XMA2 bitfields/looping test failed (wA=%u wB=%u wSkip=%u wFin=%u wH=%u)\n",
                     wBlkA, wBlkB, wBlkSkip, wBlkFin, wBlkHandoff);
        return false;
    }
    std::puts("PASS: Scarlett hardware XMA2 PacketSkipCount shared-in0 pairing, SubframeSkipCount, finite/infinite looping, and w[8] handoff verified");
    return true;
}
#endif

} // namespace

int main()
{
    if (!SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)) {
        std::fprintf(stderr, "FAIL: could not restrict DLL search (Win32 error %lu)\n",
                     GetLastError());
        return 1;
    }

    // Resolve absolute path to sibling build\AcpHal.dll without searching CWD or root.
    wchar_t exePath[MAX_PATH]{};
    const DWORD exeLen = GetModuleFileNameW(nullptr, exePath, ARRAYSIZE(exePath));
    if (exeLen == 0u || exeLen >= ARRAYSIZE(exePath)) {
        std::fputs("FAIL: could not determine executable directory\n", stderr);
        return 1;
    }
    wchar_t* lastSlash = nullptr;
    for (wchar_t* p = exePath; *p != L'\0'; ++p) {
        if (*p == L'\\' || *p == L'/') {
            lastSlash = p;
        }
    }
    if (!lastSlash) {
        std::fputs("FAIL: malformed executable path\n", stderr);
        return 1;
    }
    constexpr wchar_t kDllName[] = L"AcpHal.dll";
    const size_t dirLen = static_cast<size_t>((lastSlash - exePath) + 1);
    if (dirLen + ARRAYSIZE(kDllName) > ARRAYSIZE(exePath)) {
        std::fputs("FAIL: DLL path exceeds MAX_PATH\n", stderr);
        return 1;
    }
    std::memcpy(exePath + dirLen, kDllName, sizeof(kDllName));

    if (!TestLazyInitAndReload(exePath)) {
        return 1;
    }

    HMODULE acphal = LoadLibraryExW(
        exePath,
        nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!acphal) {
        std::fprintf(stderr, "FAIL: could not load AcpHal.dll (Win32 error %lu)\n",
                     GetLastError());
        return 1;
    }

    wchar_t loadedPath[MAX_PATH]{};
    if (GetModuleFileNameW(acphal, loadedPath, ARRAYSIZE(loadedPath)) > 0u) {
        std::printf("INFO: loaded %ls\n", loadedPath);
    }

    AcpHalExports api{};
    bool passed = ResolveAllExports(acphal, &api);
#ifndef PC_ACPHAL_DESKTOP_TEST
    if (passed) {
        passed = TestStartupAllocation(api);
        // Give the generic heap test a fresh DLL so it can exercise default sizes.
        FreeLibrary(acphal);
        if (!passed) {
            return 1;
        }
        acphal = LoadLibraryExW(exePath, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
                                                LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!acphal) {
            std::fputs("FAIL: could not reload AcpHal.dll after startup allocation test\n", stderr);
            return 1;
        }
        passed = ResolveAllExports(acphal, &api);
    }
#endif
    if (passed) {
        passed = TestHeapAndAddressTranslation(api);
    }
    if (passed) {
        passed = TestConcurrentApuStress(api);
    }
    if (passed) {
        passed = TestShapeContexts(api);
    }
    if (passed) {
        passed = TestAcpHalInterface(api);
    }
    if (passed) {
        passed = TestShapeProcessing(api);
    }
    if (passed) {
        passed = TestDefaultRealDspAndEnvToggles(api);
    }
#ifndef PC_ACPHAL_DESKTOP_TEST
    if (passed) {
        passed = TestScarlettXmaRingAndOwnWasapiToggle(api);
    }
    if (passed) {
        passed = TestSharedHostExportAndHardwareScarlettXma(api);
    }
    if (passed) {
        passed = TestScarlettXmaHardwareBitfieldsAndLooping(api);
    }
#endif

    FreeLibrary(acphal);
    if (passed) {
        std::puts("ALL TESTS PASSED");
        return 0;
    }
    return 1;
}
