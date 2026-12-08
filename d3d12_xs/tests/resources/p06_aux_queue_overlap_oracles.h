#pragma once

#include "../../uma_upload/uma_auxiliary_queue_wait.h"
#include "../../test_common_runner.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace pc_compat::tests::resources {

// Real-GPU + CPU oracle for P06/R07 auxiliary queue wait deduplication,
// ProducerDomain cross-domain filtering, automatic COM-lifetime tag invalidation,
// and C04 ConsumerQueueFenceProvider / QueueWaitForConsumerFences ordering.
inline pc_compat::test_runner::CaseResult RunP06AuxQueueOverlapOracle(
    ID3D12Device* existingDevice = nullptr) noexcept
{
    using Microsoft::WRL::ComPtr;
    using pc_compat::test_runner::CaseResult;
    using namespace pc_compat::uma_upload;

    HMODULE d3dMod = nullptr;
    ComPtr<ID3D12Device> ownedDevice;
    ID3D12Device* dev = existingDevice;
    if (!dev) {
        d3dMod = ::LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        const auto createDev = d3dMod
            ? std::bit_cast<PFN_D3D12_CREATE_DEVICE>(::GetProcAddress(d3dMod, "D3D12CreateDevice"))
            : nullptr;
        if (!createDev ||
            FAILED(createDev(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(ownedDevice.GetAddressOf()))) ||
            !ownedDevice) {
            if (d3dMod) ::FreeLibrary(d3dMod);
            return CaseResult::Blocked("D3D12CreateDevice unavailable for P06 aux queue oracle");
        }
        dev = ownedDevice.Get();
    }

    auto cleanupMod = [&]() noexcept {
        ownedDevice.Reset();
        if (d3dMod) {
            ::FreeLibrary(d3dMod);
            d3dMod = nullptr;
        }
    };

    const auto fail = [&](const char* msg) -> CaseResult {
        cleanupMod();
        return CaseResult::Fail(msg);
    };

    D3D12_COMMAND_QUEUE_DESC directDesc{};
    directDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    D3D12_COMMAND_QUEUE_DESC copyDesc{};
    copyDesc.Type = D3D12_COMMAND_LIST_TYPE_COPY;

    ComPtr<ID3D12CommandQueue> q1, q2, copyQ;
    if (FAILED(dev->CreateCommandQueue(&directDesc, IID_PPV_ARGS(q1.GetAddressOf()))) || !q1 ||
        FAILED(dev->CreateCommandQueue(&directDesc, IID_PPV_ARGS(q2.GetAddressOf()))) || !q2 ||
        FAILED(dev->CreateCommandQueue(&copyDesc, IID_PPV_ARGS(copyQ.GetAddressOf()))) || !copyQ) {
        return fail("CreateCommandQueue failed in P06 aux queue oracle");
    }

    auto& reg = UmaAuxiliaryQueueWaitRegistry::Instance();

    // 1. ProducerDomain filtering (kDomainGeometryBuffer vs kDomainTexture vs kDomainAll).
    {
        static std::atomic<UINT> s_geoCalls{0u};
        static std::atomic<UINT> s_texCalls{0u};
        s_geoCalls.store(0u, std::memory_order_relaxed);
        s_texCalls.store(0u, std::memory_order_relaxed);
        const auto geoFn = +[](ID3D12CommandQueue*) noexcept {
            s_geoCalls.fetch_add(1u, std::memory_order_relaxed);
            return S_OK;
        };
        const auto texFn = +[](ID3D12CommandQueue*) noexcept {
            s_texCalls.fetch_add(1u, std::memory_order_relaxed);
            return S_OK;
        };
        if (!reg.RegisterAuxiliaryQueueWait(geoFn, kDomainGeometryBuffer) ||
            !reg.RegisterAuxiliaryQueueWait(texFn, kDomainTexture)) {
            reg.UnregisterAuxiliaryQueueWait(geoFn);
            reg.UnregisterAuxiliaryQueueWait(texFn);
            return fail("RegisterAuxiliaryQueueWait failed for domain listeners");
        }
        const auto st0 = reg.SnapshotStats();
        const HRESULT hrTex = reg.QueueGpuWaitLatest(q1.Get(), kDomainTexture);
        const UINT g1 = s_geoCalls.load(std::memory_order_relaxed);
        const UINT t1 = s_texCalls.load(std::memory_order_relaxed);
        const HRESULT hrGeo = reg.QueueGpuWaitLatest(q1.Get(), kDomainGeometryBuffer);
        const UINT g2 = s_geoCalls.load(std::memory_order_relaxed);
        const UINT t2 = s_texCalls.load(std::memory_order_relaxed);
        const HRESULT hrAll = reg.QueueGpuWaitLatest(q1.Get(), kDomainAll);
        const UINT g3 = s_geoCalls.load(std::memory_order_relaxed);
        const UINT t3 = s_texCalls.load(std::memory_order_relaxed);
        const auto st1 = reg.SnapshotStats();
        reg.UnregisterAuxiliaryQueueWait(geoFn);
        reg.UnregisterAuxiliaryQueueWait(texFn);
        if (FAILED(hrTex) || FAILED(hrGeo) || FAILED(hrAll) ||
            g1 != 0u || t1 != 1u ||
            g2 != 1u || t2 != 1u ||
            g3 != 2u || t3 != 2u ||
            st1.domainFilteredSkips < st0.domainFilteredSkips + 2ull) {
            return fail("ProducerDomain filtering mismatch in UmaAuxiliaryQueueWaitRegistry");
        }
    }

    // 2. Per-(consumerQueue, producerFence) high-water dedup, monotonic advance, and completed skip.
    {
        ComPtr<ID3D12Fence> fence;
        if (FAILED(dev->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()))) || !fence) {
            return fail("CreateFence failed for P06 wait dedup check");
        }
        if (reg.QueueGpuWaitOnce(q1.Get(), fence.Get(), UINT64_MAX, dev) != E_INVALIDARG) {
            return fail("QueueGpuWaitOnce did not reject UINT64_MAX target");
        }
        const auto beforeSelf = reg.SnapshotStats();
        if (reg.QueueGpuWaitOnce(q1.Get(), fence.Get(), 5ull, dev, q1.Get()) != S_OK) {
            return fail("QueueGpuWaitOnce failed on same-queue skip");
        }
        if (reg.SnapshotStats().gpuWaitsIssued != beforeSelf.gpuWaitsIssued) {
            return fail("QueueGpuWaitOnce emitted GPU wait on same queue");
        }

        const auto s0 = reg.SnapshotStats();
        if (reg.QueueGpuWaitOnce(q1.Get(), fence.Get(), 5ull, dev) != S_OK) {
            return fail("QueueGpuWaitOnce(q1, 5) first call failed");
        }
        const auto s1 = reg.SnapshotStats();
        if (s1.gpuWaitsIssued != s0.gpuWaitsIssued + 1ull) {
            return fail("QueueGpuWaitOnce(q1, 5) did not issue first GPU wait");
        }
        if (reg.QueueGpuWaitOnce(q1.Get(), fence.Get(), 5ull, dev) != S_OK ||
            reg.QueueGpuWaitOnce(q1.Get(), fence.Get(), 4ull, dev) != S_OK) {
            return fail("QueueGpuWaitOnce dedup repeat calls failed");
        }
        const auto s2 = reg.SnapshotStats();
        if (s2.gpuWaitsIssued != s1.gpuWaitsIssued ||
            s2.gpuWaitsDedupSkipped != s1.gpuWaitsDedupSkipped + 2ull) {
            return fail("QueueGpuWaitOnce did not deduplicate repeated/lower target values");
        }
        if (reg.QueueGpuWaitOnce(q1.Get(), fence.Get(), 6ull, dev) != S_OK) {
            return fail("QueueGpuWaitOnce(q1, 6) higher target failed");
        }
        const auto s3 = reg.SnapshotStats();
        if (s3.gpuWaitsIssued != s2.gpuWaitsIssued + 1ull) {
            return fail("QueueGpuWaitOnce(q1, 6) did not issue wait for higher target");
        }
        if (reg.QueueGpuWaitOnce(q2.Get(), fence.Get(), 5ull, dev) != S_OK) {
            return fail("QueueGpuWaitOnce(q2, 5) distinct queue failed");
        }
        const auto s4 = reg.SnapshotStats();
        if (s4.gpuWaitsIssued != s3.gpuWaitsIssued + 1ull) {
            return fail("QueueGpuWaitOnce skipped distinct consumer queue q2");
        }
        if (FAILED(fence->Signal(6ull))) {
            return fail("CPU fence->Signal(6) failed");
        }
        if (reg.QueueGpuWaitOnce(q1.Get(), fence.Get(), 6ull, dev) != S_OK) {
            return fail("QueueGpuWaitOnce completed check failed");
        }
        const auto s5 = reg.SnapshotStats();
        if (s5.gpuWaitsCompletedSkipped != s4.gpuWaitsCompletedSkipped + 1ull) {
            return fail("QueueGpuWaitOnce did not fast-skip completed fence");
        }
    }

    // 3. Automatic COM-lifetime invalidation (destroy queue & fence -> new instances must wait).
    {
        const auto s0 = reg.SnapshotStats();
        {
            ComPtr<ID3D12CommandQueue> tmpQ;
            ComPtr<ID3D12Fence> tmpF;
            if (FAILED(dev->CreateCommandQueue(&directDesc, IID_PPV_ARGS(tmpQ.GetAddressOf()))) || !tmpQ ||
                FAILED(dev->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(tmpF.GetAddressOf()))) || !tmpF) {
                return fail("CreateCommandQueue/Fence failed for lifetime tag check 1");
            }
            if (reg.QueueGpuWaitOnce(tmpQ.Get(), tmpF.Get(), 10ull, dev) != S_OK ||
                reg.QueueGpuWaitOnce(tmpQ.Get(), tmpF.Get(), 10ull, dev) != S_OK) {
                return fail("QueueGpuWaitOnce failed on temporary queue/fence 1");
            }
            if (FAILED(tmpF->Signal(10ull))) {
                return fail("Signal(10) failed on temporary fence 1");
            }
        }
        const auto sMid = reg.SnapshotStats();
        if (sMid.gpuWaitsIssued != s0.gpuWaitsIssued + 1ull ||
            sMid.gpuWaitsDedupSkipped != s0.gpuWaitsDedupSkipped + 1ull) {
            return fail("Temporary queue/fence 1 wait dedup count mismatch");
        }
        {
            ComPtr<ID3D12CommandQueue> tmpQ2;
            ComPtr<ID3D12Fence> tmpF2;
            if (FAILED(dev->CreateCommandQueue(&directDesc, IID_PPV_ARGS(tmpQ2.GetAddressOf()))) || !tmpQ2 ||
                FAILED(dev->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(tmpF2.GetAddressOf()))) || !tmpF2) {
                return fail("CreateCommandQueue/Fence failed for lifetime tag check 2");
            }
            if (reg.QueueGpuWaitOnce(tmpQ2.Get(), tmpF2.Get(), 5ull, dev) != S_OK) {
                return fail("QueueGpuWaitOnce failed on temporary queue/fence 2");
            }
            const auto sAfter = reg.SnapshotStats();
            static_cast<void>(tmpF2->Signal(5ull));
            if (sAfter.gpuWaitsIssued != sMid.gpuWaitsIssued + 1ull) {
                return fail("Destroyed queue/fence tag failed to invalidate dedup entry");
            }
        }
    }

    // 4. C04 ConsumerQueueFenceProvider + QueueWaitForConsumerFences real-GPU ordering.
    {
        ComPtr<ID3D12Fence> gateFence, copyDoneFence;
        if (FAILED(dev->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(gateFence.GetAddressOf()))) || !gateFence ||
            FAILED(dev->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(copyDoneFence.GetAddressOf()))) || !copyDoneFence) {
            return fail("CreateFence failed for C04 consumer fence ordering check");
        }
        static ID3D12Device* s_targetDev = nullptr;
        static ID3D12Fence* s_gateFenceRaw = nullptr;
        s_targetDev = dev;
        s_gateFenceRaw = gateFence.Get();
        const auto providerFn = +[](ID3D12Device* d, std::vector<ConsumerQueueFencePoint>& out) noexcept {
            if (d == s_targetDev && s_gateFenceRaw) {
                try {
                    out.push_back(ConsumerQueueFencePoint{s_gateFenceRaw, 1ull});
                } catch (...) {}
            }
        };
        if (!reg.RegisterConsumerQueueFenceProvider(providerFn)) {
            return fail("RegisterConsumerQueueFenceProvider failed");
        }
        std::vector<ConsumerQueueFencePoint> collected;
        reg.CollectActiveConsumerQueueFences(dev, collected);
        reg.UnregisterConsumerQueueFenceProvider(providerFn);
        s_targetDev = nullptr;
        s_gateFenceRaw = nullptr;

        bool devRemoved = false;
        if (collected.empty() || AreConsumerQueueFencesCompleted(collected, &devRemoved) || devRemoved) {
            return fail("CollectActiveConsumerQueueFences / AreConsumerQueueFencesCompleted mismatch before signal");
        }
        std::vector<ComPtr<ID3D12Fence>> retained;
        if (FAILED(QueueWaitForConsumerFences(copyQ.Get(), collected, &retained, dev)) || retained.empty()) {
            return fail("QueueWaitForConsumerFences failed on copy queue");
        }
        if (FAILED(copyQ->Signal(copyDoneFence.Get(), 1ull))) {
            return fail("copyQ->Signal failed");
        }
        ::Sleep(15u);
        if (copyDoneFence->GetCompletedValue() != 0ull) {
            static_cast<void>(gateFence->Signal(1ull));
            return fail("copyQ bypassed unsignaled consumer gate fence");
        }
        if (FAILED(gateFence->Signal(1ull))) {
            return fail("gateFence->Signal(1) failed");
        }
        HANDLE ev = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!ev) return fail("CreateEventW failed");
        const HRESULT evHr = copyDoneFence->SetEventOnCompletion(1ull, ev);
        const DWORD waitRes = SUCCEEDED(evHr) ? ::WaitForSingleObject(ev, 5000u) : WAIT_FAILED;
        ::CloseHandle(ev);
        if (FAILED(evHr) || waitRes != WAIT_OBJECT_0 ||
            !AreConsumerQueueFencesCompleted(collected, &devRemoved) || devRemoved) {
            return fail("copyQ failed to unblock after consumer gate fence signaled");
        }
    }

    cleanupMod();
    std::puts("PASS: P06 aux queue domain filtering, high-water dedup, COM lifetime invalidation, and C04 consumer fence wait verified.");
    return CaseResult::Pass();
}

} // namespace pc_compat::tests::resources
