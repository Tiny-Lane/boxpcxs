#pragma once

#include "../../compute/rdna2_detile_cs.h"
#include "../../core/uma/uma_texture_ahead.h"
#include "../../memory/scarlett_physical_budget.h"
#include "../../scarlett_srv_backing.h"
#include "../../test_common_runner.h"
#include "../../uma_upload/uma_upload_layout.h"
#include "../fixtures/buffer_readback_fixture.h"
#include "../fixtures/guard_clock_fixture.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <memory>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

namespace pc_compat::tests {

inline test_runner::CaseResult RunUmaCopyPartialCompletion(const test_runner::CaseContext& ctx)
{
    using test_runner::CaseResult;
    using namespace test_fixtures;
    using Uploader = d3d12_internal::cmdlist3d::uma_internal::UmaTextureAheadUploader;
    using Microsoft::WRL::ComPtr;

    NativeDeviceFixture gpu;
    if (FAILED(gpu.Initialize(D3D_FEATURE_LEVEL_11_0, /*keepDllPinned=*/true))) {
        return ctx.requireGpu ? CaseResult::Fail("D3D12 device unavailable")
                              : CaseResult::Blocked("D3D12 device unavailable");
    }
    ID3D12Device* const device = gpu.Device();
    const std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)> dxgi(
        LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32), &FreeLibrary);
    const auto createFactory = dxgi ? std::bit_cast<decltype(&CreateDXGIFactory1)>(
        GetProcAddress(dxgi.get(), "CreateDXGIFactory1")) : nullptr;
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 adapterDesc{};
    if (!createFactory || FAILED(createFactory(IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) ||
        FAILED(adapter->GetDesc1(&adapterDesc)) || (adapterDesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u) {
        return ctx.requireGpu ? CaseResult::Fail("No verified hardware GPU")
                              : CaseResult::Blocked("No verified hardware GPU");
    }
    std::printf("[uma-copy-completion] hardware adapter=%ls vendor=%04X device=%04X\n",
        adapterDesc.Description, adapterDesc.VendorId, adapterDesc.DeviceId);

    const auto nativeDesc = Texture2DDesc(4u, 3u, DXGI_FORMAT_R8G8B8A8_UNORM);
    auto scarlettDesc = nativeDesc;
    scarlettDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ScarlettTextureLayout layout{};
    if (FAILED(ComputeScarlettTextureLayout(scarlettDesc, layout)) || layout.totalSizeBytes == 0u) {
        return CaseResult::Fail("Could not lay out the linear texture");
    }
    constexpr uint32_t kMixedWord = 0x2CCAEF87u;
    constexpr uint32_t kSilentWord = 0x78A139D4u;
    std::vector<uint32_t> source((layout.totalSizeBytes + sizeof(uint32_t) - 1u) / sizeof(uint32_t), kMixedWord);
    const auto hp = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    ComPtr<ID3D12Resource> texture;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &nativeDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&texture)))) {
        return CaseResult::Fail("Could not create the native texture");
    }
    CommandQueueFixture readback;
    if (FAILED(readback.Initialize(device))) return CaseResult::Fail("Could not create the readback queue");

    size_t notified = 0u;
    Uploader::BatchCompletion completion{};
    const auto uploader = Uploader::Create(device);
    if (!uploader) return CaseResult::Fail("Could not create the Copy uploader");
    const auto callback = [&](const Uploader::BatchCompletion& result) noexcept {
        completion = result;
        ++notified;
    };
    Uploader::CopyJob valid{};
    valid.destTexture = texture.Get();
    valid.scarlettDesc = &scarlettDesc;
    valid.nativeDesc = &nativeDesc;
    valid.cpuSrc = source.data();
    valid.precomputedLayout = &layout;

    // One native staging buffer outside the 4 MiB pool. Keep the small mixed,
    // ring and shutdown uploads below unchanged.
    {
        constexpr auto dedicatedDesc = Texture2DDesc(1024u, 1025u, DXGI_FORMAT_R8G8B8A8_UNORM);
        constexpr UINT64 kFootprintBytes = 4198400ull;
        constexpr UINT64 kChunkBytes = 4259840ull; // One 64 KiB bucket above 4 MiB.
        UINT64 nativeBytes = 0ull;
        device->GetCopyableFootprints(&dedicatedDesc, 0u, 1u, 0ull, nullptr, nullptr, nullptr, &nativeBytes);
        auto dedicatedScarlett = dedicatedDesc;
        dedicatedScarlett.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ScarlettTextureLayout dedicatedLayout{};
        ComPtr<ID3D12Resource> dedicatedTexture;
        if (nativeBytes != kFootprintBytes ||
            FAILED(ComputeScarlettTextureLayout(dedicatedScarlett, dedicatedLayout)) ||
            dedicatedLayout.totalSizeBytes == 0u ||
            FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &dedicatedDesc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&dedicatedTexture)))) {
            return CaseResult::Fail("Could not create the nonpooled Copy staging fixture");
        }
        const std::vector<uint32_t> pixels(
            (dedicatedLayout.totalSizeBytes + sizeof(uint32_t) - 1u) / sizeof(uint32_t), kMixedWord);
        const Uploader::CopyJob dedicatedJob{
            .destTexture = dedicatedTexture.Get(), .scarlettDesc = &dedicatedScarlett,
            .nativeDesc = &dedicatedDesc, .cpuSrc = pixels.data(), .precomputedLayout = &dedicatedLayout};

        const auto prior = PhysicalMemoryAccount::GetPrimaryAccount();
        const auto budget = std::make_shared<PhysicalMemoryAccount>();
        PhysicalMemoryAccount::SetPrimaryAccount(budget);
        const auto restoreBudget = MakeScopeExit([&]() noexcept { PhysicalMemoryAccount::SetPrimaryAccount(prior); });
        const auto charge = [&]() noexcept {
            return std::array<UINT64, 2u>{
                budget->Snapshot(false).PoolBytes(PhysicalMemoryPool::Upload, PhysicalMemoryPlace::Pc),
                budget->SnapshotLiveSubBreakdown().stgTexAheadBytes};
        };
        constexpr std::array<UINT64, 2u> kEmpty{};
        constexpr std::array<UINT64, 2u> kOneChunk{kChunkBytes, kChunkBytes};
        Uploader::CompletionCallback dedicatedCallback = callback;
        ComPtr<ID3D12Fence> gate;
        if (charge() != kEmpty ||
            FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate))) ||
            FAILED(uploader->GetCopyQueue()->Wait(gate.Get(), 1ull))) {
            return CaseResult::Fail("Could not gate the isolated Copy staging charge");
        }
        UINT64 pendingFence = 0ull;
        const HRESULT submit = uploader->SubmitCopyBatch(
            std::span(&dedicatedJob, 1u), std::move(dedicatedCallback), &pendingFence, nullptr);
        const bool stillQueued = pendingFence != 0ull && uploader->GetCopyFence()->GetCompletedValue() < pendingFence &&
            uploader->PollCompleted() == 0u && notified == 0u;
        const auto queued = charge();
        // Open the gate and retire the real copy before reporting even a failing charge assertion.
        const HRESULT release = gate->Signal(1ull);
        if (FAILED(release) || submit != S_OK || pendingFence == 0ull ||
            FAILED(WaitForNativeFence(uploader->GetCopyFence(), pendingFence, 15000u, nullptr, device))) {
            (void)uploader->Shutdown(15000u);
            return CaseResult::Fail("Could not complete the nonpooled Copy submission");
        }
        const bool retired = uploader->PollCompleted() == 1u && notified == 1u &&
            completion.fenceValue == pendingFence && completion.batchResult == S_OK && completion.succeededJobs == 1u;
        const auto released = charge();
        if (!VerifyTextureSubresourceU32(readback, dedicatedTexture.Get(), 0u, kMixedWord, "nonpooled Copy")) {
            return CaseResult::Fail("Nonpooled Copy did not reach the GPU texture");
        }
        if (!stillQueued || !retired || queued != kOneChunk || released != kEmpty) {
            std::printf("Nonpooled Copy staging (Upload/Pc, TexAhead): queued=(%llu,%llu) expected=(%llu,%llu); "
                "retired=(%llu,%llu) expected=(0,0); held=%d callback=%d (pixel readback matched)\n",
                queued[0], queued[1], kChunkBytes, kChunkBytes, released[0], released[1], stillQueued, retired);
            return CaseResult::Fail("Nonpooled Copy staging must charge once while queued and free on completion");
        }
        notified = 0u;
        completion = {};
    }

    const std::array rejected{Uploader::CopyJob{}};
    const std::array mixed{valid, Uploader::CopyJob{}};
    std::vector<HRESULT> results;
    UINT64 fenceValue = 99ull;
    if (uploader->SubmitCopyBatch(rejected, callback, &fenceValue, &results) != E_FAIL ||
        fenceValue != 0ull || results.size() != 1u || results[0] != E_INVALIDARG ||
        uploader->PollCompleted() != 0u || notified != 0u) {
        return CaseResult::Fail("Rejected jobs must not publish a Copy completion");
    }

    if (uploader->SubmitCopyBatch(mixed, callback, &fenceValue, &results) != S_OK ||
        fenceValue == 0ull || results.size() != 2u || results[0] != S_OK || results[1] != E_INVALIDARG ||
        notified != 0u) {
        return CaseResult::Fail("Partial Copy submission lost its per-job HRESULT or notified early");
    }
    if (FAILED(WaitForNativeFence(uploader->GetCopyFence(), fenceValue, 15000u, nullptr, device)) ||
        uploader->PollCompleted() != 1u || notified != 1u ||
        completion.fenceValue != fenceValue || completion.batchResult != S_OK || completion.succeededJobs != 1u ||
        uploader->PollCompleted() != 0u) {
        return CaseResult::Fail("Partial Copy completion did not report one successful job exactly once");
    }
    if (!VerifyTextureSubresourceU32(readback, texture.Get(), 0u, kMixedWord, "partial Copy")) {
        return CaseResult::Fail("Mixed batch's accepted upload did not reach the GPU texture");
    }

    std::fill(source.begin(), source.end(), kSilentWord);
    UINT64 silentFence = 0ull;
    if (uploader->SubmitCopyBatch(std::span(&valid, 1u), {}, &silentFence, nullptr) != S_OK ||
        silentFence <= fenceValue ||
        FAILED(WaitForNativeFence(uploader->GetCopyFence(), silentFence, 15000u, nullptr, device)) ||
        uploader->PollCompleted() != 0u || notified != 1u ||
        !VerifyTextureSubresourceU32(readback, texture.Get(), 0u, kSilentWord, "callback-free Copy")) {
        return CaseResult::Fail("Callback-free batch did not upload or changed PollCompleted callback count");
    }
    // C01/R02 Signal failure injection. Fence completion is monotonic, so
    // there is no out-of-order completion to observe: an orphan slot (fence
    // value assigned, Signal failed after Execute) can only be passed by a
    // later real Signal or by the Shutdown drain re-Signal. The phases below
    // verify retention with several slots in flight and sequential crossing.
    constexpr HRESULT kSignalFail = E_INVALIDARG;
    using d3d12_internal::cmdlist3d::uma_internal::ArmCopyQueueSignalFailureForTest;
    constexpr auto& CopyArm = ArmCopyQueueSignalFailureForTest;

    ComPtr<ID3D12Resource> textureA;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &nativeDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&textureA)))) {
        return CaseResult::Fail("Could not create the orphan-phase texture");
    }
    Uploader::CopyJob orphanJob = valid;
    orphanJob.destTexture = textureA.Get();

    // Phase A: gated orphan slot. The gate holds the Copy queue, so the
    // crossing submit records its staging bytes while the orphan copy is
    // still queued; a reused staging slice would corrupt the orphan texels.
    constexpr uint32_t kOrphanWord = 0xA11CE001u;
    constexpr uint32_t kCrossWord = 0xB11CE002u;
    ComPtr<ID3D12Fence> copyGate;
    if (FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&copyGate))) ||
        FAILED(uploader->GetCopyQueue()->Wait(copyGate.Get(), 1ull))) {
        return CaseResult::Fail("Could not gate the Copy queue");
    }
    std::vector<UINT64> phaseACallbackFences;
    phaseACallbackFences.reserve(4u);
    const auto phaseACallback = [&](const Uploader::BatchCompletion& result) noexcept {
        phaseACallbackFences.push_back(result.fenceValue);
    };
    std::fill(source.begin(), source.end(), kOrphanWord);
    std::vector<HRESULT> signalResults;
    UINT64 orphanFenceOut = 99ull;
    CopyArm(1ull, kSignalFail);
    const HRESULT orphanHr = uploader->SubmitCopyBatch(
        std::span(&orphanJob, 1u), phaseACallback, &orphanFenceOut, &signalResults);
    CopyArm(0ull, S_OK);
    if (orphanHr != kSignalFail || orphanFenceOut != 0ull || signalResults.size() != 1u ||
        signalResults[0] != S_OK || uploader->PollCompleted() != 0u || !phaseACallbackFences.empty()) {
        return CaseResult::Fail("Copy Signal failure must propagate synchronously, publish no fence, and keep its slot in flight");
    }
    std::fill(source.begin(), source.end(), kCrossWord);
    UINT64 crossFence = 0ull;
    if (uploader->SubmitCopyBatch(std::span(&valid, 1u), phaseACallback, &crossFence, nullptr) != S_OK ||
        crossFence == 0ull || uploader->PollCompleted() != 0u || !phaseACallbackFences.empty()) {
        return CaseResult::Fail("Crossing Copy submit must succeed but stay gated behind the orphan");
    }
    if (FAILED(copyGate->Signal(1ull)) ||
        FAILED(WaitForNativeFence(uploader->GetCopyFence(), crossFence, 15000u, nullptr, device)) ||
        uploader->PollCompleted() != 1u || phaseACallbackFences.size() != 1u ||
        phaseACallbackFences[0] != crossFence ||
        uploader->PollCompleted() != 0u) {
        return CaseResult::Fail("Later Signal must cross the orphan and retire only the crossing callback");
    }
    if (!VerifyTextureSubresourceU32(readback, textureA.Get(), 0u, kOrphanWord, "orphan Copy staging") ||
        !VerifyTextureSubresourceU32(readback, texture.Get(), 0u, kCrossWord, "crossing Copy")) {
        return CaseResult::Fail("Orphan staging bytes were overwritten or its executed copy was lost");
    }

    // Phase A-full: fill every Copy ring slot behind a fresh gate (the first
    // fill is the orphan); the next submit must return E_PENDING in budget.
    if (FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&copyGate))) ||
        FAILED(uploader->GetCopyQueue()->Wait(copyGate.Get(), 1ull))) {
        return CaseResult::Fail("Could not re-gate the Copy queue for the ring fill");
    }
    std::vector<UINT64> ringCallbackFences;
    ringCallbackFences.reserve(Uploader::kRingSize);
    const auto ringCallback = [&](const Uploader::BatchCompletion& result) noexcept {
        ringCallbackFences.push_back(result.fenceValue);
    };
    constexpr uint32_t kRingOrphanWord = 0xA11CE101u;
    constexpr uint32_t kRingLastWord = 0xA11CE116u;
    std::fill(source.begin(), source.end(), kRingOrphanWord);
    UINT64 ringOrphanOut = 99ull;
    CopyArm(1ull, kSignalFail);
    const HRESULT ringOrphanHr = uploader->SubmitCopyBatch(
        std::span(&orphanJob, 1u), ringCallback, &ringOrphanOut, nullptr);
    CopyArm(0ull, S_OK);
    if (ringOrphanHr != kSignalFail || ringOrphanOut != 0ull) {
        return CaseResult::Fail("Ring-fill orphan submit must return the injected Signal failure");
    }
    UINT64 lastRingFence = 0ull;
    for (size_t ringIndex = 1u; ringIndex < Uploader::kRingSize; ++ringIndex) {
        std::fill(source.begin(), source.end(),
            ringIndex + 1u == Uploader::kRingSize ? kRingLastWord : kCrossWord);
        UINT64 fillFence = 0ull;
        if (uploader->SubmitCopyBatch(std::span(&valid, 1u), ringCallback, &fillFence, nullptr) != S_OK ||
            fillFence == 0ull) {
            return CaseResult::Fail("Ring-fill Copy submit failed before the ring was full");
        }
        lastRingFence = fillFence;
    }
    const UINT64 ringBegin = GetTickCount64();
    UINT64 rejectedFence = 99ull;
    const HRESULT saturatedHr = uploader->SubmitCopyBatch(
        std::span(&valid, 1u), ringCallback, &rejectedFence, nullptr);
    const UINT64 ringElapsedMs = GetTickCount64() - ringBegin;
    if (FAILED(copyGate->Signal(1ull))) {
        return CaseResult::Fail("Could not release the Copy queue gate");
    }
    if (saturatedHr != E_PENDING || rejectedFence != 0ull || ringElapsedMs >= 5000ull) {
        return CaseResult::Fail("Full Copy ring must return E_PENDING within its wait budget, without deadlock");
    }
    if (FAILED(WaitForNativeFence(uploader->GetCopyFence(), lastRingFence, 15000u, nullptr, device)) ||
        uploader->PollCompleted() != Uploader::kRingSize - 1u ||
        ringCallbackFences.size() != Uploader::kRingSize - 1u) {
        return CaseResult::Fail("Drained Copy ring must retire every non-orphan callback exactly once");
    }
    for (size_t ringIndex = 1u; ringIndex < ringCallbackFences.size(); ++ringIndex) {
        if (ringCallbackFences[ringIndex] <= ringCallbackFences[ringIndex - 1u]) {
            return CaseResult::Fail("Copy callbacks must cross in monotonic fence order");
        }
    }
    if (!VerifyTextureSubresourceU32(readback, textureA.Get(), 0u, kRingOrphanWord, "ring orphan Copy staging") ||
        !VerifyTextureSubresourceU32(readback, texture.Get(), 0u, kRingLastWord, "last ring Copy")) {
        return CaseResult::Fail("Ring orphan staging was overwritten by later fills or its copy was lost");
    }

    // Phase A-shutdown: withhold two Signals, then gate completion of the
    // successfully published tail. Only the completed retry may release the ring.
    const auto drainUploader = Uploader::Create(device);
    if (!drainUploader) return CaseResult::Fail("Could not create the shutdown-drain Copy uploader");
    ComPtr<ID3D12Fence> copyDrainGate;
    if (FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&copyDrainGate))) ||
        FAILED(drainUploader->GetCopyQueue()->Wait(copyDrainGate.Get(), 1ull))) {
        return CaseResult::Fail("Could not gate the Copy shutdown queue");
    }
    std::fill(source.begin(), source.end(), kOrphanWord);
    UINT64 drainOrphanOut = 99ull;
    CopyArm(1ull, kSignalFail);
    const HRESULT drainOrphanHr = drainUploader->SubmitCopyBatch(
        std::span(&orphanJob, 1u), {}, &drainOrphanOut, nullptr);
    CopyArm(0ull, S_OK);
    if (drainOrphanHr != kSignalFail || drainOrphanOut != 0ull) {
        (void)copyDrainGate->Signal(1ull);
        return CaseResult::Fail("Shutdown-phase Copy orphan submit must return the injected Signal failure");
    }
    ID3D12Fence* const copyDrainFence = drainUploader->GetCopyFence();
    CopyArm(1ull, kSignalFail);
    const HRESULT copyRecoveryHr = drainUploader->Shutdown(0u);
    CopyArm(0ull, S_OK);
    const bool retainedAfterSignalFailure = drainUploader->GetCopyFence() == copyDrainFence;
    const HRESULT copyTimeoutHr = drainUploader->Shutdown(0u);
    const bool retainedAfterTimeout = drainUploader->GetCopyFence() == copyDrainFence;
    if (FAILED(copyDrainGate->Signal(1ull)) || copyRecoveryHr != kSignalFail || !retainedAfterSignalFailure ||
        copyTimeoutHr != HRESULT_FROM_WIN32(ERROR_TIMEOUT) || !retainedAfterTimeout || drainUploader->IsReady()) {
        return CaseResult::Fail("Copy teardown must retain the stopped ring on failed recovery and pending completion");
    }
    if (drainUploader->Shutdown(15000u) != S_OK || drainUploader->GetCopyFence() != nullptr ||
        !VerifyTextureSubresourceU32(readback, textureA.Get(), 0u, kOrphanWord, "shutdown-drained Copy")) {
        return CaseResult::Fail("Copy Shutdown retry must retire the ring and keep the uploaded bytes intact");
    }

    // Phase B: detile async ring of two. One orphan plus one crossing submit
    // fill the ring behind a gate; the third submit must return E_PENDING.
    using DetileUploader = pc_compat::Rdna2AsyncTextureUploader;
    auto detileScarlettDesc = Texture2DDesc(129u, 129u, DXGI_FORMAT_R8_UNORM, 4u, 6u);
    detileScarlettDesc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100u | 17u);
    ScarlettTextureLayout detileLayout{};
    if (FAILED(ComputeScarlettTextureLayout(detileScarlettDesc, detileLayout)) ||
        detileLayout.totalSizeBytes == 0u) {
        return CaseResult::Fail("Could not lay out the detile Signal-failure texture");
    }
    std::vector<std::byte> detileSource(detileLayout.totalSizeBytes);
    uint32_t detileRng = 0x12345679u;
    for (auto& byteValue : detileSource) {
        detileRng ^= detileRng << 13;
        detileRng ^= detileRng >> 17;
        detileRng ^= detileRng << 5;
        byteValue = static_cast<std::byte>(detileRng & 255u);
    }
    auto detileNativeDesc = detileScarlettDesc;
    detileNativeDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    ComPtr<ID3D12Resource> detileTexture;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &detileNativeDesc,
            D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr, IID_PPV_ARGS(&detileTexture)))) {
        return CaseResult::Fail("Could not create the detile Signal-failure texture");
    }
    DetileUploader::Options detileOptions{};
    detileOptions.preferredQueueType = D3D12_COMMAND_LIST_TYPE_DIRECT;
    detileOptions.ringSize = 2u;
    const auto detileUploader = DetileUploader::Create(device, detileOptions);
    if (!detileUploader || !detileUploader->IsReady()) {
        return CaseResult::Fail("Could not create the detile async uploader");
    }
    ComPtr<ID3D12Fence> detileGate;
    if (FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&detileGate))) ||
        FAILED(detileUploader->GetCommandQueue()->Wait(detileGate.Get(), 1ull))) {
        return CaseResult::Fail("Could not gate the detile queue");
    }
    DetileUploader::TextureUploadJob detileJob{};
    detileJob.destTexture = detileTexture.Get();
    detileJob.scarlettDesc = &detileScarlettDesc;
    detileJob.cpuSrc = detileSource.data();
    detileJob.currentState = D3D12_RESOURCE_STATE_COPY_SOURCE;
    detileJob.precomputedLayout = &detileLayout;
    detileJob.minBytesThreshold = 0ull;
    const auto detileJobs = std::span<const DetileUploader::TextureUploadJob>(&detileJob, 1u);
    std::vector<UINT64> detileCallbackFences;
    detileCallbackFences.reserve(4u);
    const auto detileCallback = [&](const DetileUploader::BatchCompletion& result) noexcept {
        detileCallbackFences.push_back(result.fenceValue);
    };
    const UINT64 detileExecutesBefore = detileUploader->SnapshotStats().executeCalls;
    std::vector<HRESULT> detileResults;
    UINT64 detileOrphanOut = 99ull;
    pc_compat::ArmDetileQueueSignalFailureForTest(1ull, kSignalFail);
    const HRESULT detileOrphanHr = detileUploader->SubmitBatch(
        detileJobs, detileCallback, &detileOrphanOut, &detileResults);
    pc_compat::ArmDetileQueueSignalFailureForTest(0ull, S_OK);
    if (detileOrphanHr != kSignalFail || detileOrphanOut != 0ull || detileResults.size() != 1u ||
        detileResults[0] != S_OK ||
        detileUploader->SnapshotStats().executeCalls != detileExecutesBefore ||
        detileUploader->PollCompleted() != 0u || !detileCallbackFences.empty()) {
        return CaseResult::Fail("Detile Signal failure must propagate, publish no fence, and retain its slot");
    }
    if (detileUploader->TrimIdleStaging(1000ull) != 0ull ||
        detileUploader->TrimIdleStaging(4000ull) != 0ull) {
        return CaseResult::Fail("Idle trimming cannot release staging retained by an unsignaled detile slot");
    }
    UINT64 detileCrossFence = 0ull;
    if (detileUploader->SubmitBatch(detileJobs, detileCallback, &detileCrossFence, nullptr) != S_OK ||
        detileCrossFence == 0ull || detileUploader->PollCompleted() != 0u ||
        !detileCallbackFences.empty()) {
        return CaseResult::Fail("Crossing detile submit must succeed but stay gated behind the orphan");
    }
    const UINT64 detileBegin = GetTickCount64();
    UINT64 detileRejectedFence = 99ull;
    std::vector<HRESULT> detileRejectedResults;
    const HRESULT detileSaturatedHr = detileUploader->SubmitBatch(
        detileJobs, detileCallback, &detileRejectedFence, &detileRejectedResults);
    const UINT64 detileElapsedMs = GetTickCount64() - detileBegin;
    if (FAILED(detileGate->Signal(1ull))) {
        return CaseResult::Fail("Could not release the detile queue gate");
    }
    if (detileSaturatedHr != E_PENDING || detileRejectedFence != 0ull ||
        detileRejectedResults.size() != 1u || detileRejectedResults[0] != E_PENDING ||
        detileElapsedMs >= 5000ull || detileUploader->SnapshotStats().ringStalls == 0u) {
        return CaseResult::Fail("Full detile ring must return E_PENDING within its wait budget, without deadlock");
    }
    if (detileUploader->WaitForFence(detileCrossFence, 30000u) != S_OK ||
        detileCallbackFences.size() != 1u || detileCallbackFences[0] != detileCrossFence) {
        return CaseResult::Fail("Later detile Signal must cross the orphan and retire only the crossing callback");
    }
    UINT64 detileResumeFence = 0ull;
    if (detileUploader->SubmitBatch(detileJobs, detileCallback, &detileResumeFence, nullptr) != S_OK ||
        detileResumeFence <= detileCrossFence ||
        detileUploader->WaitForFence(detileResumeFence, 30000u) != S_OK ||
        detileCallbackFences.size() != 2u || detileCallbackFences[1] != detileResumeFence) {
        return CaseResult::Fail("Detile ring must accept new work after the orphan slot retires");
    }
    if (detileUploader->TrimIdleStaging(4000ull) != 0ull ||
        detileUploader->TrimIdleStaging(5999ull) != 0ull ||
        detileUploader->TrimIdleStaging(6000ull) == 0ull) {
        return CaseResult::Fail("Completed detile staging must stay reusable until the idle interval elapses");
    }
    detileUploader->Shutdown();

    // Phase B-shutdown: the detile path must prove the same tail retirement.
    const auto detileDrainUploader = DetileUploader::Create(device, detileOptions);
    if (!detileDrainUploader || !detileDrainUploader->IsReady()) {
        return CaseResult::Fail("Could not create the shutdown-drain detile uploader");
    }
    ComPtr<ID3D12Fence> detileDrainGate;
    if (FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&detileDrainGate))) ||
        FAILED(detileDrainUploader->GetCommandQueue()->Wait(detileDrainGate.Get(), 1ull))) {
        return CaseResult::Fail("Could not gate the detile shutdown queue");
    }
    UINT64 detileDrainOut = 99ull;
    pc_compat::ArmDetileQueueSignalFailureForTest(1ull, kSignalFail);
    const HRESULT detileDrainHr = detileDrainUploader->SubmitBatch(detileJobs, {}, &detileDrainOut, nullptr);
    pc_compat::ArmDetileQueueSignalFailureForTest(0ull, S_OK);
    if (detileDrainHr != kSignalFail || detileDrainOut != 0ull) {
        (void)detileDrainGate->Signal(1ull);
        return CaseResult::Fail("Detile shutdown-phase orphan submit must return the injected Signal failure");
    }
    ID3D12Fence* const detileDrainFence = detileDrainUploader->GetFence();
    pc_compat::ArmDetileQueueSignalFailureForTest(1ull, kSignalFail);
    const HRESULT detileRecoveryHr = detileDrainUploader->Shutdown(0u);
    pc_compat::ArmDetileQueueSignalFailureForTest(0ull, S_OK);
    const bool detileRetainedAfterSignalFailure = detileDrainUploader->GetFence() == detileDrainFence;
    const HRESULT detileTimeoutHr = detileDrainUploader->Shutdown(0u);
    const bool detileRetainedAfterTimeout = detileDrainUploader->GetFence() == detileDrainFence;
    if (FAILED(detileDrainGate->Signal(1ull)) || detileRecoveryHr != kSignalFail || !detileRetainedAfterSignalFailure ||
        detileTimeoutHr != HRESULT_FROM_WIN32(ERROR_TIMEOUT) || !detileRetainedAfterTimeout || detileDrainUploader->IsReady()) {
        return CaseResult::Fail("Detile teardown must retain the stopped ring on failed recovery and pending completion");
    }
    if (detileDrainUploader->Shutdown(15000u) != S_OK || detileDrainUploader->GetFence() != nullptr) {
        return CaseResult::Fail("Detile Shutdown retry must retire the ring after the gate opens");
    }

    // Phase D: srv_backing submit entries sharing one neutral-gray ring.
    // CopyOverlappingTextureMips orphan, then a crossing copy; both
    // destination mips must land and the untouched coarse mip must survive.
    const auto srvResolver = pc_compat::ScarlettSrvBackingResolver::Create(device, nullptr);
    if (!srvResolver) return CaseResult::Fail("Could not create the srv_backing resolver");
    const auto srvSrcDesc = Texture2DDesc(16u, 16u, DXGI_FORMAT_R8G8B8A8_UNORM, 2u, 1u);
    const auto srvDstDesc = Texture2DDesc(64u, 64u, DXGI_FORMAT_R8G8B8A8_UNORM, 4u, 1u);
    ComPtr<ID3D12Resource> srvSrc, srvDstA, srvDstB;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &srvSrcDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&srvSrc))) ||
        FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &srvDstDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&srvDstA))) ||
        FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &srvDstDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&srvDstB)))) {
        return CaseResult::Fail("Could not create the srv_backing overlap textures");
    }
    constexpr uint32_t kSrvMip2Word = 0xC0A20002u;
    constexpr uint32_t kSrvMip3Word = 0xC0A20003u;
    constexpr uint32_t kSrvCoarseWord = 0xC0A20001u;
    if (!SeedTextureSubresourceU32(readback, srvSrc.Get(), 0u, kSrvMip2Word) ||
        !SeedTextureSubresourceU32(readback, srvSrc.Get(), 1u, kSrvMip3Word) ||
        !SeedTextureSubresourceU32(readback, srvDstA.Get(), 1u, kSrvCoarseWord)) {
        return CaseResult::Fail("Could not seed the srv_backing overlap textures");
    }
    bool srvOrphanQueued = false;
    pc_compat::srv_backing::ArmSrvBackingSignalFailureForTest(1ull, kSignalFail);
    const HRESULT srvOrphanHr = pc_compat::srv_backing::CopyOverlappingTextureMips(
        *srvResolver, device, srvSrc.Get(), 2u, srvDstA.Get(), 0u, 4u, 1u, false, &srvOrphanQueued);
    pc_compat::srv_backing::ArmSrvBackingSignalFailureForTest(0ull, S_OK);
    if (srvOrphanHr != kSignalFail || !srvOrphanQueued) {
        return CaseResult::Fail("srv_backing overlap failure must report both the HRESULT and the queued copy");
    }
    if (pc_compat::srv_backing::QueueNeutralGrayGpuWaitLatest(uploader->GetCopyQueue()) != kSignalFail) {
        return CaseResult::Fail("A same-device consumer must observe a submitted copy without a completion marker");
    }
    // A failed recovery must leave the first submitted copy visible to consumers.
    pc_compat::srv_backing::ArmSrvBackingSignalFailureForTest(1ull, kSignalFail);
    const HRESULT srvIdleHr = pc_compat::srv_backing::WaitForNeutralGrayIdle(device);
    pc_compat::srv_backing::ArmSrvBackingSignalFailureForTest(0ull, S_OK);
    if (srvIdleHr != kSignalFail ||
        pc_compat::srv_backing::QueueNeutralGrayGpuWaitLatest(uploader->GetCopyQueue()) != kSignalFail) {
        return CaseResult::Fail("A failed idle recovery must retain the submitted copy and its publication error");
    }
    if (pc_compat::srv_backing::CopyOverlappingTextureMips(
            *srvResolver, device, srvSrc.Get(), 2u, srvDstB.Get(), 0u, 4u, 1u, false) != S_OK) {
        return CaseResult::Fail("Crossing srv_backing overlap copy must succeed");
    }
    if (pc_compat::srv_backing::WaitForNeutralGrayIdle(device) != S_OK ||
        !VerifyTextureSubresourceU32(readback, srvDstA.Get(), 2u, kSrvMip2Word, "srv orphan overlap mip 2") ||
        !VerifyTextureSubresourceU32(readback, srvDstA.Get(), 3u, kSrvMip3Word, "srv orphan overlap mip 3") ||
        !VerifyTextureSubresourceU32(readback, srvDstB.Get(), 2u, kSrvMip2Word, "srv crossing overlap mip 2") ||
        !VerifyTextureSubresourceU32(readback, srvDstB.Get(), 3u, kSrvMip3Word, "srv crossing overlap mip 3") ||
        !VerifyTextureSubresourceU32(readback, srvDstA.Get(), 1u, kSrvCoarseWord, "srv orphan coarse mip")) {
        return CaseResult::Fail("srv_backing orphan copy was lost or reused its ring slot while in flight");
    }
    pc_compat::srv_backing::ReleaseNeutralGrayUploaderForOwner(srvResolver.get());

    // Phase D-gray: UploadNeutralGrayTextureMips orphan on a fresh owner,
    // drained by ReleaseNeutralGrayUploaderForOwner re-Signaling the value.
    int srvOwnerToken = 0;
    const auto srvGrayDesc = Texture2DDesc(32u, 32u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u, 1u);
    ComPtr<ID3D12Resource> srvGray;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &srvGrayDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&srvGray)))) {
        return CaseResult::Fail("Could not create the srv_backing gray texture");
    }
    pc_compat::srv_backing::ArmSrvBackingSignalFailureForTest(1ull, kSignalFail);
    const HRESULT srvGrayHr = pc_compat::srv_backing::UploadNeutralGrayTextureMips(
        &srvOwnerToken, device, srvGray.Get(), srvGrayDesc, 0u, 1u, DXGI_FORMAT_UNKNOWN);
    pc_compat::srv_backing::ArmSrvBackingSignalFailureForTest(0ull, S_OK);
    if (srvGrayHr != kSignalFail) {
        return CaseResult::Fail("srv_backing gray upload Signal failure must propagate to the caller");
    }
    const UINT64 srvDrainBegin = GetTickCount64();
    pc_compat::srv_backing::ReleaseNeutralGrayUploaderForOwner(&srvOwnerToken);
    if (GetTickCount64() - srvDrainBegin >= 4000ull ||
        !VerifyTextureSubresourceU32(readback, srvGray.Get(), 0u, 0x00808080u, "srv orphan gray upload")) {
        return CaseResult::Fail("srv_backing owner release must re-Signal the orphan value and drain without timeout");
    }

    return CaseResult::Pass("Rejected, partial and callback-free submissions; accepted texels match GPU readback; Signal-failure orphan retention, full-ring E_PENDING and Shutdown drain verified");
}

} // namespace pc_compat::tests
