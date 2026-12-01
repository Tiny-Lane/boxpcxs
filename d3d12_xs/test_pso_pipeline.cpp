#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include "scarlett_translated_shader_cache.h"
#include "translated/translated_pipeline_library.h"
#include "translated/translated_root_signature_cache.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;
using namespace pc_compat::translated_shader_cache;

struct TempDirGuard {
    std::filesystem::path path;
    TempDirGuard()
    {
        wchar_t tempRoot[MAX_PATH]{};
        const DWORD len = GetTempPathW(MAX_PATH, tempRoot);
        if (len > 0u && len < MAX_PATH) {
            std::wstring name = L"d3d12_xs_pso_test_" +
                std::to_wstring(GetCurrentProcessId()) + L"_" +
                std::to_wstring(GetTickCount64());
            path = std::filesystem::path(tempRoot) / name;
            std::error_code ec;
            std::filesystem::create_directories(path, ec);
        }
    }
    ~TempDirGuard()
    {
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    }
};

bool CreateWarpDevice(ComPtr<ID3D12Device>& outDevice)
{
    using CreateFactoryFn = HRESULT(WINAPI*)(REFIID, void**);
    using CreateDeviceFn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    HMODULE dxgiMod = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HMODULE d3dMod = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dxgiMod || !d3dMod) {
        return false;
    }
    const auto fnFactory = reinterpret_cast<CreateFactoryFn>(GetProcAddress(dxgiMod, "CreateDXGIFactory1"));
    const auto fnDevice = reinterpret_cast<CreateDeviceFn>(GetProcAddress(d3dMod, "D3D12CreateDevice"));
    if (!fnFactory || !fnDevice) {
        return false;
    }
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> warp;
    if (FAILED(fnFactory(IID_PPV_ARGS(factory.GetAddressOf()))) || !factory) {
        return false;
    }
    if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(warp.GetAddressOf()))) || !warp) {
        return false;
    }
    return SUCCEEDED(fnDevice(warp.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(outDevice.GetAddressOf()))) &&
           outDevice != nullptr;
}

bool CompileMinimalCs50(std::vector<uint8_t>& outBytecode)
{
    using D3DCompileFn = HRESULT(WINAPI*)(
        LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR,
        UINT, UINT, ID3DBlob**, ID3DBlob**);
    HMODULE mod = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) {
        return false;
    }
    const auto fnCompile = reinterpret_cast<D3DCompileFn>(GetProcAddress(mod, "D3DCompile"));
    if (!fnCompile) {
        return false;
    }
    static constexpr char kSrc[] = "[numthreads(1,1,1)] void main() {}";
    ComPtr<ID3DBlob> code;
    ComPtr<ID3DBlob> err;
    const HRESULT hr = fnCompile(
        kSrc, sizeof(kSrc) - 1u, "minimal_cs.hlsl", nullptr, nullptr,
        "main", "cs_5_0", 0u, 0u, code.GetAddressOf(), err.GetAddressOf());
    if (FAILED(hr) || !code || code->GetBufferSize() == 0u) {
        return false;
    }
    outBytecode.resize(code->GetBufferSize());
    std::memcpy(outBytecode.data(), code->GetBufferPointer(), code->GetBufferSize());
    return true;
}

bool CheckBvhDefaultEnabled()
{
    // BVH raytracing must default to ON when PC_COMPAT_D3D12_BVH_ENABLED is unset.
    if (!BvhRaytracingEnabledByEnv()) {
        std::fprintf(stderr, "FAIL: BvhRaytracingEnabledByEnv() defaulted to false\n");
        return false;
    }
    return true;
}

bool CheckStaticSamplerAndKeyDeterminism(ID3D12Device* device)
{
    D3D12_STATIC_SAMPLER_DESC sPos{};
    sPos.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sPos.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sPos.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sPos.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sPos.MipLODBias = +0.0f;
    sPos.MaxAnisotropy = 1u;
    sPos.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    sPos.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
    sPos.MinLOD = +0.0f;
    sPos.MaxLOD = D3D12_FLOAT32_MAX;

    D3D12_STATIC_SAMPLER_DESC sNeg = sPos;
    sNeg.MipLODBias = -0.0f;
    sNeg.MinLOD = -0.0f;

    const StaticSamplerWords wPos = EncodeStaticSamplerWords(sPos);
    const StaticSamplerWords wNeg = EncodeStaticSamplerWords(sNeg);
    if (wPos != wNeg) {
        std::fprintf(stderr, "FAIL: -0.0f static sampler float did not canonicalize to +0.0f\n");
        return false;
    }

    D3D12_STATIC_SAMPLER_DESC sOther = sPos;
    sOther.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;

    // Record primed order on this device and verify deterministic place lookup.
    const std::array<StaticSamplerWords, 1> primed = {wPos};
    RecordPrimedStaticSamplersForDevice(device, primed);
    if (!AreDeviceStaticSamplersPrimed(device) || QueryPrimedStaticSamplerOrderDigest(device) == 0ull) {
        std::fprintf(stderr, "FAIL: device static sampler priming state not recorded\n");
        return false;
    }
    std::vector<uint32_t> places;
    const std::array<D3D12_STATIC_SAMPLER_DESC, 1> primedQuery = {sNeg};
    if (!QueryPrimedStaticSamplerPlaces(device, primedQuery, &places) ||
        places.size() != 1u || places[0] != 0u) {
        std::fprintf(stderr, "FAIL: primed static sampler place lookup failed\n");
        return false;
    }
    const std::array<D3D12_STATIC_SAMPLER_DESC, 1> unprimedQuery = {sOther};
    if (QueryPrimedStaticSamplerPlaces(device, unprimedQuery, &places)) {
        std::fprintf(stderr, "FAIL: unprimed static sampler was falsely accepted\n");
        return false;
    }

    // Verify unified key generation for deterministic vs root-scoped static-sampler keys.
    std::array<uint8_t, 32> id{};
    id[0] = 0xABu;
    id[31] = 0xCDu;
    const auto* fakeRoot = reinterpret_cast<const ID3D12RootSignature*>(uintptr_t{0x12345678ull});

    const std::wstring csDet = BuildUnifiedComputePsoCacheKey(id, true, fakeRoot, true);
    const std::wstring csScoped = BuildUnifiedComputePsoCacheKey(id, true, fakeRoot, false);
    if (!IsStaticSamplerPsoCacheKey(csDet) || HasProcessScopedRootPsoCacheTag(csDet) ||
        !CanUseDiskLibraryForPsoCacheKey(csDet, true)) {
        std::fprintf(stderr, "FAIL: deterministic compute _ss key rejected\n");
        return false;
    }
    if (!IsStaticSamplerPsoCacheKey(csScoped) || !HasProcessScopedRootPsoCacheTag(csScoped) ||
        CanUseDiskLibraryForPsoCacheKey(csScoped, true)) {
        std::fprintf(stderr, "FAIL: unprimed root-scoped compute key leaked to disk library\n");
        return false;
    }

    const std::wstring gfxBase = BuildUnifiedGraphicsPsoCacheKey(
        L'G', id, 0x1122334455667788ull, false, 0ull, true, fakeRoot, true);
    const std::wstring gfxRect = BuildUnifiedGraphicsPsoCacheKey(
        L'G', id, 0x1122334455667788ull, true, 0x99AABBCCDDEEFF00ull, true, fakeRoot, true);
    if (gfxBase == gfxRect || !IsStaticSamplerPsoCacheKey(gfxRect) ||
        !CanUseDiskLibraryForPsoCacheKey(gfxRect, true)) {
        std::fprintf(stderr, "FAIL: unified graphics/rectlist cache keys collided or malformed\n");
        return false;
    }
    return true;
}

bool CheckRootSigInternAndPlanReuse(ID3D12Device* device)
{
    D3D12_STATIC_SAMPLER_DESC samplerA{};
    samplerA.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    samplerA.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    samplerA.AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    samplerA.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    samplerA.MipLODBias = +0.0f;
    samplerA.MaxAnisotropy = 1u;
    samplerA.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    samplerA.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
    samplerA.MinLOD = +0.0f;
    samplerA.MaxLOD = D3D12_FLOAT32_MAX;
    samplerA.ShaderRegister = 0u;
    samplerA.RegisterSpace = 0u;
    samplerA.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_STATIC_SAMPLER_DESC samplerB = samplerA;
    samplerB.MipLODBias = -0.0f;
    samplerB.MinLOD = -0.0f;

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC descA{};
    descA.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    descA.Desc_1_1.NumStaticSamplers = 1u;
    descA.Desc_1_1.pStaticSamplers = &samplerA;
    descA.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC descB = descA;
    descB.Desc_1_1.pStaticSamplers = &samplerB;

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC descDiff{};
    descDiff.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    descDiff.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ComPtr<ID3D12RootSignature> rs1, rs2, rsDiff;
    std::shared_ptr<const std::vector<uint8_t>> blob1, blob2, blobDiff;
    bool hit1 = true, hit2 = false, hitDiff = true;

    const auto telBefore = SnapshotTranslationCacheTelemetry();
    if (FAILED(InternTranslatedRootSignature(device, descA, rs1, blob1, &hit1)) ||
        !rs1 || !blob1 || hit1) {
        std::fprintf(stderr, "FAIL: first RootSignature intern failed or unexpectedly hit\n");
        return false;
    }
    if (FAILED(InternTranslatedRootSignature(device, descB, rs2, blob2, &hit2)) ||
        !rs2 || !blob2 || !hit2 || rs1.Get() != rs2.Get() || blob1.get() != blob2.get()) {
        std::fprintf(stderr, "FAIL: identical canonicalized RootSignature did not intern-hit\n");
        return false;
    }
    if (FAILED(InternTranslatedRootSignature(device, descDiff, rsDiff, blobDiff, &hitDiff)) ||
        !rsDiff || hitDiff || rsDiff.Get() == rs1.Get()) {
        std::fprintf(stderr, "FAIL: distinct RootSignature falsely collided in intern cache\n");
        return false;
    }

    // Verify Compute Binding Plan reuse cache.
    const auto* fakePack = reinterpret_cast<const PackCache*>(uintptr_t{0x1000u});
    PackIndexEntry realEntry{};
    realEntry.stage = static_cast<uint32_t>(Stage::Compute);
    realEntry.recordOffset = 128ull;
    realEntry.recordSize = 256u;
    auto storedPlan = std::make_shared<TranslatedComputePlan>();
    storedPlan->allStaticSamplersPrimed = true;
    StoreCachedComputePlan(device, fakePack, &realEntry, rs1, storedPlan);

    ComPtr<ID3D12RootSignature> lookedRoot;
    std::shared_ptr<const TranslatedComputePlan> lookedPlan;
    if (!LookupCachedComputePlan(device, fakePack, &realEntry, lookedRoot, lookedPlan) ||
        lookedRoot.Get() != rs1.Get() || lookedPlan.get() != storedPlan.get()) {
        std::fprintf(stderr, "FAIL: Compute binding plan cache lookup missed\n");
        return false;
    }

    const auto telAfter = SnapshotTranslationCacheTelemetry();
    if (telAfter.rootSigInternHits <= telBefore.rootSigInternHits ||
        telAfter.computePlanHits <= telBefore.computePlanHits) {
        std::fprintf(stderr, "FAIL: translation cache telemetry counters did not advance\n");
        return false;
    }

    // Verify ReleaseDeviceTranslationCaches cleans all device entries cleanly.
    ReleaseDeviceTranslationCaches(device);
    lookedRoot.Reset();
    lookedPlan.reset();
    if (LookupCachedComputePlan(device, fakePack, &realEntry, lookedRoot, lookedPlan)) {
        std::fprintf(stderr, "FAIL: Compute plan cache retained entry after device release\n");
        return false;
    }
    return true;
}

bool CheckDecoupledSchedulerAndWarmLibrary(ID3D12Device* device, const std::vector<uint8_t>& csBytecode)
{
    TempDirGuard tempDir;
    if (tempDir.path.empty()) {
        std::fprintf(stderr, "FAIL: could not create temp directory\n");
        return false;
    }

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC emptyDesc{};
    emptyDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    ComPtr<ID3D12RootSignature> root;
    std::shared_ptr<const std::vector<uint8_t>> blob;
    if (FAILED(InternTranslatedRootSignature(device, emptyDesc, root, blob)) || !root) {
        std::fprintf(stderr, "FAIL: failed to create test root signature\n");
        return false;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC csDesc{};
    csDesc.pRootSignature = root.Get();
    csDesc.CS = {csBytecode.data(), csBytecode.size()};
    const uint64_t fp = TranslatedPipelineLibrary::FingerprintComputeDesc(csDesc);

    ComPtr<ID3D12PipelineState> realPso;
    if (FAILED(device->CreateComputePipelineState(&csDesc, IID_PPV_ARGS(realPso.GetAddressOf()))) ||
        !realPso) {
        std::fprintf(stderr, "FAIL: WARP CreateComputePipelineState failed\n");
        return false;
    }

    // Phase A: Cold library -> save a real PSO to disk -> verify 5-stage telemetry and
    // decoupled Cache-Load vs Cold-Compile lanes + executing worker priority boost.
    {
        auto coldLib = std::make_shared<TranslatedPipelineLibrary>(device, tempDir.path);
        if (FAILED(coldLib->Status()) || coldLib->IsWarmLibrary()) {
            std::fprintf(stderr, "FAIL: fresh library status invalid or falsely marked warm\n");
            return false;
        }
        auto compiler = std::make_shared<AsyncPsoCompiler>(coldLib, 4u);
        if (!compiler->IsSlowThrottleActive()) {
            std::fprintf(stderr, "FAIL: cold library should keep slow-PSO throttle active by default\n");
            return false;
        }

        // Block ColdCompile lane on a controllable gate, verify CacheLoad lane finishes
        // 8 fast Phase-1 jobs immediately without waiting for ColdCompile.
        std::mutex gateMutex;
        std::condition_variable gateCv;
        bool coldStarted = false;
        bool releaseCold = false;
        std::atomic<int> boostedPriority{THREAD_PRIORITY_IDLE};

        const std::wstring coldKey = L"C_test_cold_blocking_job";
        const HRESULT coldSubmitHr = compiler->SubmitTwoPhase(
            coldKey,
            [&](TranslatedPipelineLibrary* lib, ComPtr<ID3D12PipelineState>&,
                AsyncPsoCompiler::CompileFn& outCold) -> HRESULT {
                if (lib) {
                    lib->RecordPrepareUs(42ull);
                }
                outCold = [&](ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
                    {
                        const std::lock_guard lock(gateMutex);
                        coldStarted = true;
                    }
                    gateCv.notify_all();
                    std::unique_lock lock(gateMutex);
                    gateCv.wait_for(lock, std::chrono::seconds(5), [&] { return releaseCold; });
                    boostedPriority.store(GetThreadPriority(GetCurrentThread()), std::memory_order_relaxed);
                    outPso = realPso;
                    return S_OK;
                };
                return S_FALSE;
            },
            nullptr,
            PsoCompilePriority::BackgroundPrewarm,
            /*isScreenPass=*/false,
            /*isHeavyOrSlow=*/false,
            0u);
        if (FAILED(coldSubmitHr)) {
            std::fprintf(stderr, "FAIL: failed to submit cold two-phase job\n");
            return false;
        }

        {
            std::unique_lock lock(gateMutex);
            if (!gateCv.wait_for(lock, std::chrono::seconds(5), [&] { return coldStarted; })) {
                std::fprintf(stderr, "FAIL: cold compile job never started\n");
                return false;
            }
        }

        // Boost the executing ColdCompile worker and verify thread priority rises to NORMAL.
        compiler->BoostExecutingWorker(coldKey, true);

        // Now dispatch 8 Phase-1 cache-load jobs while ColdCompile is blocked.
        std::atomic<int> fastDone{0};
        std::mutex fastMutex;
        std::condition_variable fastCv;
        const auto fastBegin = std::chrono::steady_clock::now();
        for (int i = 0; i < 8; ++i) {
            const std::wstring fastKey = L"C_test_fast_phase1_" + std::to_wstring(i);
            const HRESULT fastHr = compiler->SubmitTwoPhase(
                fastKey,
                [realPso](TranslatedPipelineLibrary*, ComPtr<ID3D12PipelineState>& outPso,
                          AsyncPsoCompiler::CompileFn&) -> HRESULT {
                    outPso = realPso;
                    return S_OK;
                },
                [&](HRESULT hr, ComPtr<ID3D12PipelineState> pso) {
                    if (SUCCEEDED(hr) && pso) {
                        if (fastDone.fetch_add(1, std::memory_order_acq_rel) + 1 == 8) {
                            const std::lock_guard lock(fastMutex);
                            fastCv.notify_all();
                        }
                    }
                },
                PsoCompilePriority::BackgroundPrewarm,
                false, false, 0u);
            if (FAILED(fastHr)) {
                std::fprintf(stderr, "FAIL: fast Phase-1 submit failed\n");
                return false;
            }
        }
        {
            std::unique_lock lock(fastMutex);
            if (!fastCv.wait_for(lock, std::chrono::seconds(2), [&] { return fastDone.load() == 8; })) {
                std::fprintf(stderr, "FAIL: Phase-1 CacheLoad lane was blocked by ColdCompile\n");
                return false;
            }
        }
        const auto fastMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - fastBegin).count();
        if (fastMs > 1500) {
            std::fprintf(stderr, "FAIL: Phase-1 CacheLoad lane took too long (%lld ms)\n",
                         static_cast<long long>(fastMs));
            return false;
        }

        // Release ColdCompile gate and finish cleanly.
        {
            const std::lock_guard lock(gateMutex);
            releaseCold = true;
        }
        gateCv.notify_all();

        const HRESULT storeHr = coldLib->StorePipelineWithFingerprint(
            L"C_00112233445566778899aabbccddeeff_0000000000000000", realPso.Get(), fp);
        if (FAILED(storeHr)) {
            std::fprintf(stderr, "FAIL: StorePipelineWithFingerprint failed (0x%08lX)\n",
                         static_cast<unsigned long>(storeHr));
            return false;
        }
        if (FAILED(compiler->Shutdown())) {
            std::fprintf(stderr, "FAIL: AsyncPsoCompiler::Shutdown failed\n");
            return false;
        }
        const auto poolTel = compiler->WorkerPoolTelemetry();
        if (poolTel.priorityBoostCount == 0ull || boostedPriority.load() != THREAD_PRIORITY_NORMAL) {
            std::fprintf(stderr, "FAIL: worker priority boost did not apply (boostCount=%llu prio=%d)\n",
                         static_cast<unsigned long long>(poolTel.priorityBoostCount),
                         boostedPriority.load());
            return false;
        }
        const auto libTel = coldLib->Telemetry();
        if (libTel.prepare.count == 0ull || libTel.coldCompile.count == 0ull) {
            std::fprintf(stderr, "FAIL: independent stage timing stats not recorded (prep=%llu cold=%llu)\n",
                         static_cast<unsigned long long>(libTel.prepare.count),
                         static_cast<unsigned long long>(libTel.coldCompile.count));
            return false;
        }
        if (FAILED(coldLib->SaveIfDirty(/*force=*/true, /*forceRewrite=*/true))) {
            std::fprintf(stderr, "FAIL: SaveIfDirty failed to publish .psolib\n");
            return false;
        }
    }

    // Phase B: Reopen warm .psolib with 2 read-only shards -> verify warm cache serving
    // lifts slow throttle automatically, disk load hits, and 128-shard dedup hits on 2nd load.
    SetEnvironmentVariableW(L"PC_COMPAT_D3D12_PSOLIB_SHARDS", L"2");
    {
        auto warmLib = std::make_shared<TranslatedPipelineLibrary>(device, tempDir.path, 0u, 0u, true);
        if (FAILED(warmLib->Status()) || !warmLib->IsWarmLibrary() ||
            !warmLib->IsWarmCacheServing() || warmLib->LibraryShardCount() != 2u) {
            std::fprintf(stderr, "FAIL: warm .psolib reopen failed (hr=0x%08lX warm=%u serving=%u shards=%u)\n",
                         static_cast<unsigned long>(warmLib->Status()),
                         warmLib->IsWarmLibrary() ? 1u : 0u,
                         warmLib->IsWarmCacheServing() ? 1u : 0u,
                         warmLib->LibraryShardCount());
            return false;
        }
        auto warmCompiler = std::make_shared<AsyncPsoCompiler>(warmLib, 0u);
        if (warmCompiler->IsSlowThrottleActive()) {
            std::fprintf(stderr, "FAIL: warm cache serving did not lift slow-PSO throttle\n");
            return false;
        }

        ComPtr<ID3D12PipelineState> loaded1, loaded2;
        bool dedup1 = true, dedup2 = false;
        const wchar_t* kKey = L"C_00112233445566778899aabbccddeeff_0000000000000000";
        if (FAILED(warmLib->TryLoadCompute(kKey, csDesc, IID_PPV_ARGS(loaded1.GetAddressOf()), &dedup1)) ||
            !loaded1 || dedup1) {
            std::fprintf(stderr, "FAIL: warm .psolib disk load failed or falsely reported dedup\n");
            return false;
        }
        if (FAILED(warmLib->TryLoadCompute(kKey, csDesc, IID_PPV_ARGS(loaded2.GetAddressOf()), &dedup2)) ||
            !loaded2 || !dedup2 || loaded1.Get() != loaded2.Get()) {
            std::fprintf(stderr, "FAIL: second TryLoadCompute did not hit 128-shard dedup table\n");
            return false;
        }
        const auto warmTel = warmLib->Telemetry();
        if (warmTel.cacheLoad.count < 2ull) {
            std::fprintf(stderr, "FAIL: cacheLoad timing counter did not record loads\n");
            return false;
        }
        (void)warmCompiler->Shutdown();
    }

    // Phase C: Reopen with openExisting = false (--force) starts a clean empty library.
    {
        auto freshLib = std::make_shared<TranslatedPipelineLibrary>(device, tempDir.path, 0u, 0u, false);
        if (FAILED(freshLib->Status()) || freshLib->IsWarmLibrary()) {
            std::fprintf(stderr, "FAIL: openExisting=false unexpectedly marked library warm\n");
            return false;
        }
    }
    SetEnvironmentVariableW(L"PC_COMPAT_D3D12_PSOLIB_SHARDS", nullptr);
    return true;
}

} // namespace

int main()
{
    if (!CheckBvhDefaultEnabled()) {
        return 1;
    }
    ComPtr<ID3D12Device> device;
    if (!CreateWarpDevice(device)) {
        std::fprintf(stderr, "FAIL: could not initialize WARP D3D12 device\n");
        return 1;
    }
    ScopedDeviceTranslationCacheCleanup cleanup(device.Get());

    std::vector<uint8_t> csBytecode;
    if (!CompileMinimalCs50(csBytecode)) {
        std::fprintf(stderr, "FAIL: could not compile minimal cs_5_0 shader\n");
        return 1;
    }

    bool ok = true;
    ok = CheckStaticSamplerAndKeyDeterminism(device.Get()) && ok;
    ok = CheckRootSigInternAndPlanReuse(device.Get()) && ok;
    ok = CheckDecoupledSchedulerAndWarmLibrary(device.Get(), csBytecode) && ok;
    if (!ok) {
        return 1;
    }
    std::printf("d3d12_xs_pso_pipeline_test PASS\n");
    return 0;
}

