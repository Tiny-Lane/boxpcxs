#include "acphal_abi.h"
#include "pc_compat_audio/audio_shared_host.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

struct AcpHalExports {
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

bool ResolveAllExports(HMODULE module, AcpHalExports* out) {
    out->allocateShapeContexts = std::bit_cast<PFN_AcpHalAllocateShapeContexts>(
        GetProcAddress(module, "AcpHalAllocateShapeContexts"));
    out->create = std::bit_cast<PFN_AcpHalCreate>(GetProcAddress(module, "AcpHalCreate"));
    out->releaseShapeContexts = std::bit_cast<PFN_AcpHalReleaseShapeContexts>(
        GetProcAddress(module, "AcpHalReleaseShapeContexts"));
    out->apuAlloc = std::bit_cast<PFN_ApuAlloc>(GetProcAddress(module, "ApuAlloc"));
    out->apuCreateHeap = std::bit_cast<PFN_ApuCreateHeap>(GetProcAddress(module, "ApuCreateHeap"));
    out->apuFree = std::bit_cast<PFN_ApuFree>(GetProcAddress(module, "ApuFree"));
    out->apuIsVirtValid = std::bit_cast<PFN_ApuIsVirtualAddressValid>(
        GetProcAddress(module, "ApuIsVirtualAddressValid"));
    out->apuMapApu = std::bit_cast<PFN_ApuMapApuAddress>(GetProcAddress(module, "ApuMapApuAddress"));
    out->apuMapVirt = std::bit_cast<PFN_ApuMapVirtualAddress>(
        GetProcAddress(module, "ApuMapVirtualAddress"));
    out->getSharedHost = std::bit_cast<PFN_PcCompatAudioGetSharedHost>(
        GetProcAddress(module, "PcCompatAudioGetSharedHost"));

    const bool ok = out->allocateShapeContexts && out->create && out->releaseShapeContexts &&
        out->apuAlloc && out->apuCreateHeap && out->apuFree && out->apuIsVirtValid &&
        out->apuMapApu && out->apuMapVirt && out->getSharedHost;
    if (!ok) {
        std::fputs("FAIL: missing required AcpHal.dll export\n", stderr);
        return false;
    }
    std::puts("PASS: resolved all 9 AcpHal.dll exports + PcCompatAudioGetSharedHost");
    return true;
}

#ifndef PC_ACPHAL_DESKTOP_TEST
bool TestLazyInitAndReload(const wchar_t* dllFullPath) {
    const HMODULE mod = LoadLibraryW(dllFullPath);
    if (!mod) {
        std::fprintf(stderr, "FAIL: LoadLibraryW(%ls) err=%lu\n", dllFullPath, GetLastError());
        return false;
    }
    AcpHalExports api{};
    if (!ResolveAllExports(mod, &api)) {
        FreeLibrary(mod);
        return false;
    }

    void* ptr = nullptr;
    APU_ADDRESS apu = 0u;
    const bool ok =
        SUCCEEDED(api.apuAlloc(&ptr, &apu, 1024u, 64u, APU_ALLOC_CACHED)) &&
        ptr != nullptr && apu != 0u &&
        api.apuIsVirtValid(ptr, 64u) &&
        !api.apuIsVirtValid(static_cast<uint8_t*>(ptr) + 1u, 4u) &&
        !api.apuIsVirtValid(ptr, 0u) &&
        !api.apuIsVirtValid(ptr, 3u) &&
        api.apuMapVirt(static_cast<uint8_t*>(ptr) + 512u) == apu + 512u &&
        api.apuMapApu(apu + 512u) == static_cast<uint8_t*>(ptr) + 512u &&
        api.apuCreateHeap(96u * 1024u * 1024u, 0u) == APU_E_HEAP_ALREADY_ALLOCATED;
    api.apuFree(ptr);
    const bool freed = api.apuMapVirt(ptr) == APU_INVALID_ADDRESS;
    FreeLibrary(mod);
    if (!ok || !freed) {
        std::fputs("FAIL: lazy ApuAlloc / ApuIsVirtualAddressValid alignment ABI check\n", stderr);
        return false;
    }
    std::puts("PASS: lazy ApuAlloc, ApuIsVirtualAddressValid alignment ABI, and FreeLibrary verified");
    return true;
}

bool TestNonCachedGranularityAndBudget(const wchar_t* dllFullPath) {
    const HMODULE mod = LoadLibraryExW(
        dllFullPath, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) {
        std::fprintf(stderr, "FAIL: LoadLibraryExW(%ls) err=%lu\n", dllFullPath, GetLastError());
        return false;
    }
    AcpHalExports api{};
    if (!ResolveAllExports(mod, &api)) {
        FreeLibrary(mod);
        return false;
    }

    // Reproduces title non-cached budget (0x226E00 -> 64 KiB aligned 0x230000):
    // 350 XMA contexts (0x5780) + 0x800-aligned 0x222E00 block = 0x228600 <= 0x230000,
    // while still failing with E_OUTOFMEMORY once the 64 KiB-aligned budget is exhausted.
    ACP_SHAPE_CONTEXTS ctx{};
    ctx.numPcmContexts = 350u;
    void* nonCachedBuf = nullptr;
    APU_ADDRESS nonCachedApu = 0u;
    void* overflowBuf = reinterpret_cast<void*>(0x1234);
    APU_ADDRESS overflowApu = 0x5678u;
    const bool ok =
        api.apuCreateHeap(4u * 1024u * 1024u, 0x00226E00u) == S_OK &&
        api.allocateShapeContexts(&ctx) == S_OK &&
        ctx.aPcmContexts != nullptr &&
        api.apuAlloc(&nonCachedBuf, &nonCachedApu, 0x00222E00u, 0x800u, APU_ALLOC_NONCACHED) == S_OK &&
        nonCachedBuf != nullptr && (nonCachedApu & 0x7FFu) == 0u &&
        api.apuAlloc(&overflowBuf, &overflowApu, 0x00008000u, 64u, APU_ALLOC_NONCACHED) == E_OUTOFMEMORY &&
        overflowBuf == nullptr && overflowApu == 0u;

    if (nonCachedBuf) {
        api.apuFree(nonCachedBuf);
    }
    (void)api.releaseShapeContexts();
    FreeLibrary(mod);
    if (!ok) {
        std::fputs("FAIL: non-cached 64 KiB granularity and fixed-budget check failed\n", stderr);
        return false;
    }
    std::puts("PASS: non-cached 64 KiB heap granularity and fixed-budget ceiling verified");
    return true;
}

bool TestHeapAndShapeContexts(const AcpHalExports& api) {
    if (api.apuCreateHeap(0u, 0u) != E_INVALIDARG ||
        api.apuCreateHeap(96u * 1024u * 1024u, 24u * 1024u * 1024u) != S_OK ||
        api.apuCreateHeap(128u * 1024u * 1024u, 24u * 1024u * 1024u) != APU_E_HEAP_ALREADY_ALLOCATED) {
        std::fputs("FAIL: ApuCreateHeap initialization contract\n", stderr);
        return false;
    }

    void* badVirt = reinterpret_cast<void*>(0x1234);
    APU_ADDRESS badApu = 0x5678u;
    if (api.apuAlloc(nullptr, &badApu, 64u, 16u, APU_ALLOC_CACHED) != E_INVALIDARG || badApu != 0u ||
        api.apuAlloc(&badVirt, &badApu, 0u, 16u, APU_ALLOC_CACHED) != E_INVALIDARG ||
        api.apuAlloc(&badVirt, &badApu, 128u, 0u, APU_ALLOC_CACHED) != E_INVALIDARG ||
        api.apuAlloc(&badVirt, &badApu, 128u, 64u, 0u) != E_INVALIDARG ||
        api.apuAlloc(&badVirt, &badApu, 128u, 3u, APU_ALLOC_CACHED) != E_INVALIDARG ||
        api.apuAlloc(&badVirt, &badApu, 128u, 64u, APU_ALLOC_CACHED | APU_ALLOC_NONCACHED) != E_INVALIDARG) {
        std::fputs("FAIL: ApuAlloc accepted invalid arguments\n", stderr);
        return false;
    }

    // Exhaust only the cached pool; the noncached pool remains independent.
    void* wholePool = nullptr;
    APU_ADDRESS wholeApu = 0u;
    if (api.apuAlloc(&wholePool, &wholeApu, 96u * 1024u * 1024u, 64u, APU_ALLOC_CACHED) != S_OK ||
        api.apuAlloc(&badVirt, &badApu, 4u, 4u, APU_ALLOC_CACHED) != E_OUTOFMEMORY ||
        badVirt != nullptr || badApu != 0u) {
        std::fputs("FAIL: fixed APU heap exhaustion/reuse contract\n", stderr);
        return false;
    }

    api.apuFree(wholePool);
    if (api.apuMapVirt(wholePool) != APU_INVALID_ADDRESS) return false;

    struct Spec { UINT32 size; UINT32 align; UINT32 flags; };
    constexpr Spec kSpecs[] = {
        {1024u,   64u,    APU_ALLOC_CACHED},
        {6144u,   2048u,  APU_ALLOC_NONCACHED},
        {131072u, 65536u, APU_ALLOC_CACHED},
        {4096u, 2u * 1024u * 1024u, APU_ALLOC_CACHED},
        {4096u, 64u * 1024u * 1024u, APU_ALLOC_CACHED},
    };
    for (const Spec& s : kSpecs) {
        void* p = nullptr;
        APU_ADDRESS a = 0u;
        if (FAILED(api.apuAlloc(&p, &a, s.size, s.align, s.flags)) || !p ||
            (reinterpret_cast<uintptr_t>(p) % s.align) != 0u || (a % s.align) != 0u) {
            std::fputs("FAIL: aligned ApuAlloc failed\n", stderr);
            return false;
        }
        auto* bytes = static_cast<uint8_t*>(p);
        if (bytes[0] != 0u || bytes[s.size - 1u] != 0u) {
            std::fputs("FAIL: ApuAlloc memory not zero-initialized\n", stderr);
            api.apuFree(p);
            return false;
        }
        bytes[s.size / 2u] = 0x5Au;
        const APU_ADDRESS mid = api.apuMapVirt(bytes + s.size / 2u);
        const bool translated = mid == a + s.size / 2u && api.apuMapApu(mid) == bytes + s.size / 2u;
        api.apuFree(p);
        api.apuFree(p); // Invalid repeated release must not corrupt the allocator.
        if (!translated || api.apuMapVirt(bytes) != APU_INVALID_ADDRESS || api.apuMapApu(a) != nullptr) {
            std::fputs("FAIL: APU interior translation or double-free rejection failed\n", stderr);
            return false;
        }
    }

    ACP_SHAPE_CONTEXTS ctx{};
    ctx.numSrcContexts = 4u;
    ctx.numEqContexts = 2u;
    ctx.numFiltContexts = 2u;
    ctx.numDmaContexts = 4u;
    ctx.numPcmContexts = 4u;
    ctx.numXmaContexts = 8u;
    if (api.allocateShapeContexts(nullptr) != E_INVALIDARG ||
        FAILED(api.allocateShapeContexts(&ctx)) ||
        !ctx.aSrcContexts || !ctx.aDmaContexts || !ctx.aPcmContexts || !ctx.aXmaContexts) {
        std::fputs("FAIL: AcpHalAllocateShapeContexts failed\n", stderr);
        return false;
    }
    ctx.aXmaContexts[7].loopCount = 3u;
    const APU_ADDRESS xma7Apu = api.apuMapVirt(&ctx.aXmaContexts[7]);
    const auto* roundTrip = static_cast<const SHAPE_XMA_CONTEXT*>(api.apuMapApu(xma7Apu));
    ACP_SHAPE_CONTEXTS dup{};
    dup.numSrcContexts = 1u;
    const bool shapeOk =
        roundTrip == &ctx.aXmaContexts[7] && roundTrip->loopCount == 3u &&
        api.allocateShapeContexts(&dup) == HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED) &&
        SUCCEEDED(api.releaseShapeContexts()) &&
        api.apuMapApu(xma7Apu) == nullptr;
    if (!shapeOk) {
        std::fputs("FAIL: SHAPE context mapping/duplicate/release check failed\n", stderr);
        return false;
    }
    std::puts("PASS: ApuCreateHeap, aligned ApuAlloc/map/free, and SHAPE context pool verified");
    return true;
}
#endif

#ifdef PC_ACPHAL_DESKTOP_TEST
bool TestAcpHalInterface(const AcpHalExports& api) {
    if (api.create(nullptr) != E_POINTER) {
        std::fputs("FAIL: AcpHalCreate(nullptr) != E_POINTER\n", stderr);
        return false;
    }
    IAcpHal* hal = nullptr;
    if (FAILED(api.create(&hal)) || !hal) {
        std::fputs("FAIL: AcpHalCreate failed\n", stderr);
        return false;
    }
    IUnknown* unk = nullptr;
    const bool qiOk = SUCCEEDED(hal->QueryInterface(__uuidof(IUnknown), reinterpret_cast<void**>(&unk))) && unk;
    if (unk) unk->Release();

    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    void* src = nullptr;
    void* dst = nullptr;
    APU_ADDRESS srcApu = 0u, dstApu = 0u;
    bool ok = qiOk && ev &&
        hal->Connect(0u, 16u) == E_INVALIDARG &&
        SUCCEEDED(hal->Connect(16u, 16u)) &&
        hal->Connect(16u, 16u) == HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED) &&
        SUCCEEDED(hal->SetMessageEvent(ev)) &&
        SUCCEEDED(api.apuAlloc(&src, &srcApu, 1024u, 64u, APU_ALLOC_CACHED)) &&
        SUCCEEDED(api.apuAlloc(&dst, &dstApu, 1024u, 64u, APU_ALLOC_CACHED));
    if (ok) {
        std::memset(src, 0x3Cu, 1024u);
        ACP_DMA_COMMAND_DATA dma{srcApu, dstApu, 1024u, 0u};
        ACP_MESSAGE m1{}, m2{};
        ok = SUCCEEDED(hal->SubmitCommand(ACP_COMMAND_TYPE_DMA, 101u, 0u, &dma)) &&
            SUCCEEDED(hal->SubmitCommand(ACP_COMMAND_TYPE_SYNC, 102u, 0u, nullptr)) &&
            WaitForSingleObject(ev, 0u) == WAIT_OBJECT_0 &&
            hal->GetMessage(&m1, FALSE) == S_OK && m1.commandCompleted.commandId == 101u &&
            m1.commandCompleted.bytesTransferred == 1024u &&
            std::memcmp(src, dst, 1024u) == 0 &&
            hal->GetMessage(&m2, FALSE) == S_OK && m2.commandCompleted.commandId == 102u &&
            hal->GetMessage(&m2, FALSE) == S_FALSE &&
            SUCCEEDED(hal->Disconnect());
    }
    if (src) api.apuFree(src);
    if (dst) api.apuFree(dst);
    hal->SetMessageEvent(nullptr);
    if (ev) CloseHandle(ev);
    const ULONG finalRef = hal->Release();
    if (!ok || finalRef != 0u) {
        std::fputs("FAIL: Desktop IAcpHal COM lifecycle/DMA test failed\n", stderr);
        return false;
    }
    std::puts("PASS: Desktop IAcpHal COM lifecycle, DMA, and event signaling verified");
    return true;
}
#else
bool TestAcpHalInterface(const AcpHalExports& api) {
    if (api.create(nullptr) != E_POINTER) {
        std::fputs("FAIL: AcpHalCreate(nullptr) != E_POINTER\n", stderr);
        return false;
    }
    ScarlettAcpHal* hal = nullptr;
    if (api.create(&hal) != S_OK || !hal) {
        std::fputs("FAIL: Scarlett AcpHalCreate failed\n", stderr);
        return false;
    }
    const auto& vt = *hal->vtable;
    bool ok = vt.Connect && vt.Disconnect && vt.SubmitCommand && vt.PopMessage &&
        vt.GetNumMessages && vt.Destroy && vt.ReservedSlot6 && vt.ReservedSlot11 &&
        vt.Disconnect(hal) == ACP_E_NOT_CONNECTED &&
        vt.Connect(hal, 0u, 16u) == E_INVALIDARG &&
        vt.Connect(hal, 16u, 0u) == S_OK &&
        vt.Disconnect(hal) == S_OK &&
        vt.Connect(hal, 64u, 64u) == S_OK &&
        vt.Connect(hal, 64u, 64u) == ACP_E_ALREADY_CONNECTED;

    // GDKX ABI: 64-bit commandId, PopMessage returns bool, GetNumMessages returns UINT32.
    const UINT32 regMask = SCARLETT_ACP_MESSAGE_TYPE_COMMAND_COMPLETED;
    constexpr UINT64 kId1 = 0x11223344F0F0F0F0ull;
    constexpr UINT64 kId2 = 0xDEADBEEF12345678ull;
    void* notifyVirt = nullptr;
    APU_ADDRESS notifyApu = APU_INVALID_ADDRESS;
    if (ok && api.apuAlloc(&notifyVirt, &notifyApu, 64u, 64u, APU_ALLOC_NONCACHED) == S_OK && notifyVirt) {
        *static_cast<volatile UINT32*>(notifyVirt) = 0u;
        SCARLETT_ACP_MESSAGE m1{}, m2{};
        ok = vt.SubmitCommand(hal, 2u, kId1, 0xffffffffu, &regMask, 0u) == S_OK &&
            vt.SubmitCommand(hal, 5u, 0ull, 0xffffffffu, &regMask, 0u) == S_OK &&
            vt.SubmitCommand(hal, 0x2au, kId2, 103u, nullptr, notifyApu) == S_OK &&
            *static_cast<volatile UINT32*>(notifyVirt) != 0u &&
            vt.GetNumMessages(hal) == 2u &&
            vt.PopMessage(hal, &m1) && m1.commandCompleted.commandId == kId1 &&
            vt.PopMessage(hal, &m2) && m2.commandCompleted.commandId == kId2 &&
            m2.commandCompleted.audioFrame == 103u &&
            vt.GetNumMessages(hal) == 0u &&
            !vt.PopMessage(hal, &m1) &&
            !vt.PopMessage(hal, nullptr) &&
            vt.ReservedSlot6(hal, 1, 2, 3, 4) == S_OK &&
            vt.ReservedSlot11(hal, 1, 2, 3, 4) == S_OK &&
            vt.Disconnect(hal) == S_OK;
        api.apuFree(notifyVirt);
    } else {
        ok = false;
    }
    vt.Destroy(hal);
    if (!ok) {
        std::fputs("FAIL: Scarlett AcpHal vtable/64-bit commandId/PopMessage bool ABI check failed\n", stderr);
        return false;
    }
    std::puts("PASS: Scarlett AcpHal GDKX vtable, 64-bit commandId, PopMessage(bool), GetNumMessages verified");
    return true;
}
#endif

bool TestShapeDspAndEnvFallback(const AcpHalExports& api) {
    SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_ACPHAL_SHAPE", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_HEADLESS", L"1");

    ACP_SHAPE_CONTEXTS ctx{};
    ctx.numDmaContexts = 1u;
    ctx.numPcmContexts = 1u;
    ctx.numXmaContexts = 1u;
    void* inBuf = nullptr;
    void* outBuf = nullptr;
    APU_ADDRESS inApu = 0u, outApu = 0u;
    AcpHalFactoryObject* hal = nullptr;
    if (api.create(&hal) != S_OK || !hal ||
        api.allocateShapeContexts(&ctx) != S_OK ||
        api.apuAlloc(&inBuf, &inApu, 4096u, 64u, APU_ALLOC_NONCACHED) != S_OK ||
        api.apuAlloc(&outBuf, &outApu, 4096u, 64u, APU_ALLOC_CACHED) != S_OK) {
        std::fputs("FAIL: SHAPE DSP test setup\n", stderr);
        return false;
    }

    auto* inBytes = static_cast<uint8_t*>(inBuf);
    auto* outBytes = static_cast<uint8_t*>(outBuf);
    constexpr std::array<uint8_t, 8> kDmaIn{1, 2, 3, 4, 5, 6, 7, 8};
    constexpr std::array<uint8_t, 8> kDmaExp{1, 2, 1, 2, 3, 4, 5, 6};
    std::memcpy(inBytes, kDmaIn.data(), kDmaIn.size());
    ctx.aDmaContexts[0].apuSourceAddress = inApu;
    ctx.aDmaContexts[0].apuDestAddress = inApu + 2u;
    ctx.aDmaContexts[0].transferSizeInBytes = 6u;

    constexpr std::array<float, 4> kTone{0.25f, -0.25f, 0.5f, -0.5f};
    std::memcpy(inBytes + 128u, kTone.data(), sizeof(kTone));
    ctx.aPcmContexts[0].apuInputBuffer = inApu + 128u;
    ctx.aPcmContexts[0].apuOutputBuffer = outApu + 32u;
    ctx.aPcmContexts[0].inputBufferBytes = sizeof(kTone);
    ctx.aPcmContexts[0].outputBufferBytes = sizeof(kTone);
    ctx.aPcmContexts[0].sampleFormat = 1u;
    ctx.aPcmContexts[0].channelCount = 2u;

    constexpr std::array<uint8_t, 12> kXmaPkt{
        0x08u, 0x00u, 0x00u, 0x00u, 0x00u, 0x41u, 0x00u, 0x01u, 0x00u, 0x41u, 0x00u, 0x00u
    };
    std::memset(inBytes + 2048u, 0, 2048u);
    std::memcpy(inBytes + 2048u, kXmaPkt.data(), kXmaPkt.size());
    std::memset(outBytes + 512u, 0xA5, 2048u);
    ctx.aXmaContexts[0].apuInputBuffer0 = inApu + 2048u;
    ctx.aXmaContexts[0].inputBuffer0Bytes = 2048u;
    ctx.aXmaContexts[0].apuOutputBuffer = outApu + 528u;
    ctx.aXmaContexts[0].outputBufferBytes = 2048u;
    ctx.aXmaContexts[0].validFlags = 1u;
    ctx.aXmaContexts[0].sampleRateAndChannels = 32000u | (1u << 24u);

    const ACP_SHAPE_COMMAND_DATA dmaCmd{api.apuMapVirt(&ctx.aDmaContexts[0]), 0u, ACP_SHAPE_CONTEXT_TYPE_DMA, 0u};
    const ACP_SHAPE_COMMAND_DATA pcmCmd{api.apuMapVirt(&ctx.aPcmContexts[0]), 0u, ACP_SHAPE_CONTEXT_TYPE_PCM, 0u};
    const ACP_SHAPE_COMMAND_DATA xmaCmd{api.apuMapVirt(&ctx.aXmaContexts[0]), 0u, ACP_SHAPE_CONTEXT_TYPE_XMA, 0u};
    constexpr UINT32 kXmaDecoded = 448u * sizeof(int16_t);

    bool ok = false;
#ifdef PC_ACPHAL_DESKTOP_TEST
    ACP_MESSAGE msg{};
    ok = hal->Connect(8u, 8u) == S_OK &&
        hal->SubmitCommand(ACP_COMMAND_TYPE_SHAPE_PROCESS, 1u, 0u, &dmaCmd) == S_OK &&
        hal->GetMessage(&msg, FALSE) == S_OK && msg.commandCompleted.bytesTransferred == 6u &&
        std::memcmp(inBytes, kDmaExp.data(), kDmaExp.size()) == 0 &&
        hal->SubmitCommand(ACP_COMMAND_TYPE_SHAPE_PROCESS, 2u, 0u, &pcmCmd) == S_OK &&
        hal->GetMessage(&msg, FALSE) == S_OK && msg.commandCompleted.bytesTransferred == sizeof(kTone) &&
        std::memcmp(outBytes + 32u, kTone.data(), sizeof(kTone)) == 0 &&
        hal->SubmitCommand(ACP_COMMAND_TYPE_SHAPE_PROCESS, 3u, 0u, &xmaCmd) == S_OK &&
        hal->GetMessage(&msg, FALSE) == S_OK && msg.commandCompleted.bytesTransferred == kXmaDecoded &&
        outBytes[527u] == 0xA5u && outBytes[528u + kXmaDecoded] == 0xA5u;
    hal->Disconnect();
    hal->Release();
#else
    const auto& vt = *hal->vtable;
    SCARLETT_ACP_MESSAGE msg{};
    ok = vt.Connect(hal, 8u, 8u) == S_OK &&
        vt.SubmitCommand(hal, ACP_COMMAND_TYPE_SHAPE_PROCESS, 1u, PC_ACPHAL_SHAPE_COMMAND_TAG,
                         &dmaCmd, sizeof(dmaCmd)) == S_OK &&
        vt.PopMessage(hal, &msg) && std::memcmp(inBytes, kDmaExp.data(), kDmaExp.size()) == 0 &&
        vt.SubmitCommand(hal, ACP_COMMAND_TYPE_SHAPE_PROCESS, 2u, PC_ACPHAL_SHAPE_COMMAND_TAG,
                         &pcmCmd, sizeof(pcmCmd)) == S_OK &&
        vt.PopMessage(hal, &msg) && std::memcmp(outBytes + 32u, kTone.data(), sizeof(kTone)) == 0 &&
        vt.SubmitCommand(hal, ACP_COMMAND_TYPE_SHAPE_PROCESS, 3u, PC_ACPHAL_SHAPE_COMMAND_TAG,
                         &xmaCmd, sizeof(xmaCmd)) == S_OK &&
        vt.PopMessage(hal, &msg) && ctx.aXmaContexts[0].outputBufferWriteOffsetBytes == kXmaDecoded &&
        outBytes[527u] == 0xA5u && outBytes[528u + kXmaDecoded] == 0xA5u &&
        vt.Disconnect(hal) == S_OK;

    // Verify PC_COMPAT_AUDIO_REAL_DSP=0 restores legacy stub.
    SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", L"0");
    std::memset(outBytes + 32u, 0, sizeof(kTone));
    ctx.aPcmContexts[0].readOffsetBytes = 0u;
    const UINT32 regMask = SCARLETT_ACP_MESSAGE_TYPE_COMMAND_COMPLETED;
    ok = ok && vt.Connect(hal, 8u, 8u) == S_OK &&
        vt.SubmitCommand(hal, 2u, 10u, 0xffffffffu, &regMask, 0u) == S_OK &&
        vt.PopMessage(hal, &msg) &&
        vt.SubmitCommand(hal, ACP_COMMAND_TYPE_SHAPE_PROCESS, 11u, PC_ACPHAL_SHAPE_COMMAND_TAG,
                         &pcmCmd, sizeof(pcmCmd)) == S_OK &&
        vt.PopMessage(hal, &msg) && outBytes[32u] == 0u;
    vt.Destroy(hal);
    SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_REAL_DSP", nullptr);
#endif

    api.apuFree(outBuf);
    api.apuFree(inBuf);
    api.releaseShapeContexts();
    SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_HEADLESS", nullptr);
    if (!ok) {
        std::fputs("FAIL: SHAPE DMA/PCM/XMA2 DSP or REAL_DSP=0 fallback check failed\n", stderr);
        return false;
    }
    std::puts("PASS: SHAPE DMA, float PCM, XMA2 decode, and REAL_DSP fallback verified");
    return true;
}

#ifndef PC_ACPHAL_DESKTOP_TEST
bool TestScarlettHardwareXmaAndSharedHost(const AcpHalExports& api) {
    namespace audio = pc_compat::audio;
    if (api.getSharedHost(0u) != nullptr || api.getSharedHost(99u) != nullptr) {
        std::fputs("FAIL: PcCompatAudioGetSharedHost accepted invalid ABI version\n", stderr);
        return false;
    }
    const auto* shared = static_cast<const audio::PcCompatAudioSharedHostV1*>(
        api.getSharedHost(audio::kPcCompatAudioSharedHostAbiVersion));
    if (!shared || shared->abiVersion != audio::kPcCompatAudioSharedHostAbiVersion ||
        shared->abiSize < sizeof(audio::PcCompatAudioSharedHostV1) || !shared->GetTelemetrySnapshot) {
        std::fputs("FAIL: invalid PcCompatAudioSharedHostV1 table\n", stderr);
        return false;
    }

    SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_OUTPUT", L"auto");
    constexpr UINT32 kRingBlocks = 23u;
    constexpr UINT32 kRingBytes = kRingBlocks * 256u;
    constexpr std::array<uint8_t, 12> kXmaPkt{
        0x08u, 0x00u, 0x00u, 0x00u, 0x00u, 0x41u, 0x00u, 0x01u, 0x00u, 0x41u, 0x00u, 0x00u
    };

    ACP_SHAPE_CONTEXTS ctx{};
    ctx.numPcmContexts = 350u;
    void* inBuf = nullptr;
    void* outBuf = nullptr;
    APU_ADDRESS inApu = 0u, outApu = 0u;
    AcpHalFactoryObject* hal = nullptr;
    if (api.create(&hal) != S_OK || !hal || api.allocateShapeContexts(&ctx) != S_OK ||
        api.apuAlloc(&inBuf, &inApu, 4u * 2048u, 2048u, APU_ALLOC_NONCACHED) != S_OK ||
        api.apuAlloc(&outBuf, &outApu, kRingBytes, 2048u, APU_ALLOC_CACHED) != S_OK) {
        std::fputs("FAIL: Scarlett hardware XMA setup\n", stderr);
        return false;
    }
    std::memset(inBuf, 0, 4u * 2048u);
    for (UINT32 p = 0u; p < 4u; ++p) {
        std::memcpy(static_cast<uint8_t*>(inBuf) + p * 2048u, kXmaPkt.data(), kXmaPkt.size());
    }
    std::memset(outBuf, 0xCC, kRingBytes);

    const auto& vt = *hal->vtable;
    audio::PcCompatAudioTelemetrySnapshot snap0{}, snap1{}, snap2{};
    bool ok = vt.Connect(hal, 64u, 64u) == S_OK &&
        shared->GetTelemetrySnapshot(&snap0) == 0 && snap0.wasapiActivated == 0u;

    // Hardware bitfield XMA2 ring: op=5 fills 23 blocks (FULL -> outBufValid clears), op=0x12 refills 5 blocks.
    constexpr UINT32 kVoice = 5u;
    auto* const w = reinterpret_cast<uint32_t*>(&ctx.aPcmContexts[kVoice]);
    std::memset(w, 0, 64u);
    w[0] = (4u & 0xFFFu) | (1u << 20u) | (kRingBlocks << 22u);
    w[1] = (1u << 27u) | 0x80000000u;
    w[5] = inApu;
    w[7] = outApu;

    const SCARLETT_ACP_XMA_CONSUME_PAYLOAD consume{kVoice, 12u};
    ok = ok &&
        vt.SubmitCommand(hal, 5u, 0xf6f6f6f6u, 0xffffffffu, &kVoice, 0u) == S_OK &&
        ((w[0] >> 27u) & 0x1Fu) == 0u && ((w[1] >> 31u) & 1u) == 0u &&
        vt.SubmitCommand(hal, 0x12u, 0xf1f1f1f1u, 0xffffffffu, &consume, 0u) == S_OK &&
        (w[9] & 0x1Fu) == 12u && ((w[0] >> 27u) & 0x1Fu) == 5u &&
        ((w[1] >> 31u) & 1u) == 1u && ((w[0] >> 20u) & 1u) == 0u &&
        vt.SubmitCommand(hal, 7u, kVoice + 1u, 0xffffffffu, &kVoice, 0u) == S_OK &&
        shared->GetTelemetrySnapshot(&snap1) == 0 &&
        snap1.acphalFramesDecoded > snap0.acphalFramesDecoded && snap1.wasapiActivated == 0u;

    // Finite hardware loop check (LoopCount=2 on 1-packet buffer -> 20 blocks, LoopCount drains to 0).
    constexpr UINT32 kLoopVoice = 13u;
    auto* const wL = reinterpret_cast<uint32_t*>(&ctx.aPcmContexts[kLoopVoice]);
    std::memset(wL, 0, 64u);
    wL[0] = 1u | (2u << 12u) | (1u << 20u) | (kRingBlocks << 22u);
    wL[1] = (3u << 12u) | (1u << 27u) | 0x80000000u;
    wL[2] = 0x20u;
    wL[3] = 0x20u;
    wL[4] = 0x40u;
    wL[5] = inApu;
    wL[7] = outApu;
    ok = ok &&
        vt.SubmitCommand(hal, 5u, 0xf6f6f6f6u, 0xffffffffu, &kLoopVoice, 0u) == S_OK &&
        ((wL[0] >> 27u) & 0x1Fu) == 20u && ((wL[0] >> 12u) & 0xFFu) == 0u &&
        ((wL[0] >> 20u) & 1u) == 0u &&
        vt.SubmitCommand(hal, 7u, kLoopVoice + 1u, 0xffffffffu, &kLoopVoice, 0u) == S_OK;

    // Direct PCM stream on shared host in Auto mode activates WASAPI on demand.
    const uint32_t stream = shared->CreatePcmStream(
        48000u, 2u, static_cast<uint32_t>(audio::MixBusId::BinkVideo), 48000u, 0.25f);
    std::vector<float> silence(480u * 2u, 0.0f);
    ok = ok && stream != audio::kInvalidPcmStreamHandle &&
        shared->PushPcmStreamFloat(stream, silence.data(), 480u) == 480u &&
        shared->GetTelemetrySnapshot(&snap2) == 0 && snap2.wasapiActivated == 1u &&
        shared->DestroyPcmStream(stream) == 1;

    vt.Disconnect(hal);
    vt.Destroy(hal);
    api.apuFree(outBuf);
    api.apuFree(inBuf);
    api.releaseShapeContexts();
    SetEnvironmentVariableW(L"PC_COMPAT_AUDIO_OUTPUT", nullptr);
    if (!ok) {
        std::fputs("FAIL: Scarlett hardware XMA2 ring/looping or SharedHost V1 check failed\n", stderr);
        return false;
    }
    std::puts("PASS: SharedHost V1 lazy WASAPI, Scarlett hw XMA2 ring, and looping verified");
    return true;
}
#endif

} // namespace

int main() {
    if (!SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)) {
        std::fprintf(stderr, "FAIL: SetDefaultDllDirectories err=%lu\n", GetLastError());
        return 1;
    }
    wchar_t exePath[MAX_PATH]{};
    const DWORD exeLen = GetModuleFileNameW(nullptr, exePath, ARRAYSIZE(exePath));
    wchar_t* lastSlash = nullptr;
    for (wchar_t* p = exePath; exeLen > 0u && exeLen < ARRAYSIZE(exePath) && *p != L'\0'; ++p) {
        if (*p == L'\\' || *p == L'/') lastSlash = p;
    }
    if (!lastSlash) {
        std::fputs("FAIL: could not resolve sibling AcpHal.dll path\n", stderr);
        return 1;
    }
    constexpr wchar_t kDllName[] = L"AcpHal.dll";
    const size_t dirLen = static_cast<size_t>((lastSlash - exePath) + 1);
    if (dirLen + ARRAYSIZE(kDllName) > ARRAYSIZE(exePath)) return 1;
    std::memcpy(exePath + dirLen, kDllName, sizeof(kDllName));

#ifndef PC_ACPHAL_DESKTOP_TEST
    // Heap and pool exports use the same implementation for both interfaces.
    if (!TestLazyInitAndReload(exePath) || !TestNonCachedGranularityAndBudget(exePath)) return 1;
#endif

    HMODULE acphal = LoadLibraryExW(
        exePath, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!acphal) {
        std::fprintf(stderr, "FAIL: LoadLibraryExW(AcpHal.dll) err=%lu\n", GetLastError());
        return 1;
    }

    AcpHalExports api{};
    bool ok = ResolveAllExports(acphal, &api);
#ifndef PC_ACPHAL_DESKTOP_TEST
    ok = ok && TestHeapAndShapeContexts(api);
#endif
    ok = ok && TestAcpHalInterface(api) && TestShapeDspAndEnvFallback(api);
#ifndef PC_ACPHAL_DESKTOP_TEST
    if (ok) ok = TestScarlettHardwareXmaAndSharedHost(api);
#endif
    FreeLibrary(acphal);
    if (ok) {
        std::puts("ALL TESTS PASSED");
        return 0;
    }
    return 1;
}
