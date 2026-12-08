#include "gpu_keep_awake.h"
#include "queue_state_internal.h"
#include "../../translated/translated_runtime_helpers.h"
#include "../../memory/scarlett_resource_pool_core.h"

#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cwchar>
#include <mutex>
#include <string>
#include <vector>

namespace pc_compat::d3d12_internal {
namespace {

using Microsoft::WRL::ComPtr;

constexpr uint32_t kMinSubmitsPer3dFrame = 8u;
constexpr uint32_t kQuietFramesToDeactivate3d = 3u;
// Bridge multi-second CPU recording/prologue bursts during 3D frames without dropping to P8,
// while still auto-quieting on menus/idle via NotifyPresent (kQuietFramesToDeactivate3d).
constexpr uint64_t kQuietIdleTimeoutMs = 15000ull;
// Span full SM array briefly (~48 groups x 64 threads) with fence-paced 1 ms cadence
// (strictly 1 ping in flight) so discrete GPUs hold P0 clocks (~2.55 GHz / 8 GHz mem)
// across CPU stalls without saturating or contending with active 3D queues.
constexpr uint32_t kKeepAwakeGroupsX = 48u;
constexpr uint32_t kDefaultAluIterations = 65536u;
constexpr uint32_t kMinAluIterations = 1024u;
constexpr uint32_t kMaxAluIterations = 500000u;
constexpr LONGLONG kPingPaceInterval100ns = -10000LL; // 1 ms high-resolution timer cadence

constexpr char kKeepAwakeHlsl[] = R"hlsl(
cbuffer Params : register(b0)
{
    uint g_iters;
};
RWByteAddressBuffer g_sink : register(u0);

[numthreads(64, 1, 1)]
void Main(uint3 tid : SV_DispatchThreadID)
{
    float a = asfloat(0x3F800001u + tid.x);
    float b = 1.0000001192092896f;
    float c = 0.0000001192092896f;
    [loop]
    for (uint i = 0u; i < g_iters; ++i) {
        a = mad(a, b, c);
        b = mad(b, 0.9999999403953552f, 0.0000000596046448f);
    }
    uint bits = asuint(a) ^ asuint(b);
    if (tid.x == 0u && bits == 0xFFFFFFFFu) {
        g_sink.Store(0u, bits);
    }
}
)hlsl";

enum class KeepAwakeEnvPolicy : uint8_t {
    Disabled = 0u,
    AutoOnPresent = 1u,
    ForceEnabled = 2u,
};

KeepAwakeEnvPolicy QueryKeepAwakePolicy() noexcept
{
    // Uniform startup policy across all processes (zero exe-name branching):
    //   PC_COMPAT_D3D12_GPU_KEEP_AWAKE=0 -> Disabled
    //   PC_COMPAT_D3D12_GPU_KEEP_AWAKE=1 -> ForceEnabled (even before first Present)
    //   unset (default)                  -> AutoOnPresent (activates only after a real
    //                                       Present frame is observed, keeping headless
    //                                       non-presenting workloads quiet automatically).
    static const KeepAwakeEnvPolicy s_policy = []() noexcept -> KeepAwakeEnvPolicy {
        wchar_t buf[8]{};
        const DWORD len = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_GPU_KEEP_AWAKE", buf, static_cast<DWORD>(std::size(buf)));
        if (len == 1u && buf[0] == L'0') {
            return KeepAwakeEnvPolicy::Disabled;
        }
        if (len == 1u && buf[0] == L'1') {
            return KeepAwakeEnvPolicy::ForceEnabled;
        }
        return KeepAwakeEnvPolicy::AutoOnPresent;
    }();
    return s_policy;
}

uint32_t ConfiguredKeepAwakeIterations() noexcept
{
    static const uint32_t s_iters = []() noexcept -> uint32_t {
        wchar_t buf[32]{};
        const DWORD len = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_GPU_KEEP_AWAKE_ITERS", buf, static_cast<DWORD>(std::size(buf)));
        if (len == 0u || len >= std::size(buf)) {
            return kDefaultAluIterations;
        }
        wchar_t* end = nullptr;
        const unsigned long parsed = std::wcstoul(buf, &end, 10);
        if (end == buf) {
            return kDefaultAluIterations;
        }
        return static_cast<uint32_t>(
            (std::clamp)(parsed, static_cast<unsigned long>(kMinAluIterations),
                         static_cast<unsigned long>(kMaxAluIterations)));
    }();
    return s_iters;
}

class GpuKeepAwakeService final {
public:
    static GpuKeepAwakeService* Instance() noexcept
    {
        // Intentionally leaked process-lifetime singleton so DLL teardown never joins under loader lock.
        static auto* s_inst = []() noexcept -> GpuKeepAwakeService* {
            try {
                return new GpuKeepAwakeService();
            } catch (...) {
                return nullptr;
            }
        }();
        return s_inst;
    }

    void NotifySubmit(ID3D12Device* device, uint64_t frameIndex) noexcept
    {
        const KeepAwakeEnvPolicy policy = QueryKeepAwakePolicy();
        if (!device || policy == KeepAwakeEnvPolicy::Disabled ||
            stopRequested_.load(std::memory_order_acquire) ||
            pc_compat::pool_core::IsProcessShuttingDown() ||
            queue_state_detail::IsDeviceRemovedObserved()) {
            return;
        }
        if (policy == KeepAwakeEnvPolicy::AutoOnPresent &&
            !observedPresent_.load(std::memory_order_acquire)) {
            return;
        }

        const uint64_t nowMs = GetTickCount64();
        lastSubmitTickMs_.store(nowMs, std::memory_order_release);
        if (frameIndex != 0ull) {
            lastFrameIndex_.store(frameIndex, std::memory_order_relaxed);
        }

        const uint32_t frameSubmits =
            submitsThisFrame_.fetch_add(1u, std::memory_order_relaxed) + 1u;
        const uint32_t prevFrameSubmits =
            lastFrameSubmits_.load(std::memory_order_relaxed);
        const bool is3d = active3d_.load(std::memory_order_acquire) ||
                          (frameSubmits >= kMinSubmitsPer3dFrame) ||
                          (prevFrameSubmits >= kMinSubmitsPer3dFrame);
        if (!is3d) {
            return;
        }

        quietFrameStreak_.store(0u, std::memory_order_relaxed);
        active3d_.store(true, std::memory_order_release);

        if (activeDeviceRaw_.load(std::memory_order_acquire) != device &&
            !initFailed_.load(std::memory_order_acquire)) {
            EnsureDeviceAndWorker(device);
        }

        if (sleeping_.load(std::memory_order_acquire)) {
            HANDLE wake = wakeEvent_.load(std::memory_order_acquire);
            if (wake) {
                ::SetEvent(wake);
            }
        }
    }

    void NotifyPresent(uint64_t frameIndex) noexcept
    {
        observedPresent_.store(true, std::memory_order_release);
        const uint32_t count = submitsThisFrame_.exchange(0u, std::memory_order_relaxed);
        lastFrameSubmits_.store(count, std::memory_order_relaxed);
        if (frameIndex != 0ull) {
            lastFrameIndex_.store(frameIndex, std::memory_order_relaxed);
        }
        if (count < kMinSubmitsPer3dFrame) {
            const uint32_t streak = quietFrameStreak_.fetch_add(1u, std::memory_order_relaxed) + 1u;
            if (streak >= kQuietFramesToDeactivate3d) {
                active3d_.store(false, std::memory_order_release);
            }
        } else {
            quietFrameStreak_.store(0u, std::memory_order_relaxed);
            lastSubmitTickMs_.store(GetTickCount64(), std::memory_order_release);
            active3d_.store(true, std::memory_order_release);
            if (sleeping_.load(std::memory_order_acquire)) {
                HANDLE wake = wakeEvent_.load(std::memory_order_acquire);
                if (wake) {
                    ::SetEvent(wake);
                }
            }
        }
    }

    void Shutdown() noexcept
    {
        stopRequested_.store(true, std::memory_order_release);
        active3d_.store(false, std::memory_order_release);
        HANDLE wake = wakeEvent_.load(std::memory_order_acquire);
        if (wake) {
            ::SetEvent(wake);
        }
    }

private:
    struct DeviceResources {
        ComPtr<ID3D12Device> device;
        ComPtr<ID3D12CommandQueue> computeQueue;
        ComPtr<ID3D12RootSignature> rootSig;
        ComPtr<ID3D12PipelineState> pso;
        ComPtr<ID3D12Resource> sinkBuffer;
        ComPtr<ID3D12Fence> fence;
        ComPtr<ID3D12CommandAllocator> allocators[2];
        ComPtr<ID3D12GraphicsCommandList> cmdLists[2];
        UINT64 slotFenceValue[2]{0ull, 0ull};
        UINT64 nextFenceValue = 0ull;
        HANDLE fenceEvent = nullptr;
        HANDLE paceTimer = nullptr;
        uint32_t slotIndex = 0u;

        void Reset() noexcept
        {
            if (pc_compat::pool_core::IsProcessShuttingDown()) {
                static_cast<void>(cmdLists[0].Detach());
                static_cast<void>(cmdLists[1].Detach());
                static_cast<void>(allocators[0].Detach());
                static_cast<void>(allocators[1].Detach());
                static_cast<void>(fence.Detach());
                static_cast<void>(sinkBuffer.Detach());
                static_cast<void>(pso.Detach());
                static_cast<void>(rootSig.Detach());
                static_cast<void>(computeQueue.Detach());
                static_cast<void>(device.Detach());
            } else {
                cmdLists[0].Reset();
                cmdLists[1].Reset();
                allocators[0].Reset();
                allocators[1].Reset();
                fence.Reset();
                sinkBuffer.Reset();
                pso.Reset();
                rootSig.Reset();
                computeQueue.Reset();
                device.Reset();
            }
            if (fenceEvent) {
                ::CloseHandle(fenceEvent);
                fenceEvent = nullptr;
            }
            if (paceTimer) {
                ::CloseHandle(paceTimer);
                paceTimer = nullptr;
            }
            slotFenceValue[0] = 0ull;
            slotFenceValue[1] = 0ull;
            nextFenceValue = 0ull;
            slotIndex = 0u;
        }

        ~DeviceResources() noexcept { Reset(); }
    };

    static HRESULT BuildDeviceResources(ID3D12Device* device, DeviceResources& out) noexcept
    {
        out.Reset();
        if (!device) {
            return E_POINTER;
        }

        const auto& serializer = pc_compat::translated_detail::GetSystemD3D12Serialize();
        if (FAILED(serializer.status) || !serializer.serializeV1) {
            return FAILED(serializer.status) ? serializer.status : E_FAIL;
        }

        std::vector<uint8_t> bytecode;
        std::string compileErr;
        constexpr UINT kFlags = D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS;
        if (!pc_compat::translated_detail::CompileOrLoadCachedDxbc(
                "gpu_keep_awake",
                kKeepAwakeHlsl,
                sizeof(kKeepAwakeHlsl) - 1u,
                "Main",
                "cs_5_1",
                kFlags,
                nullptr,
                bytecode,
                &compileErr) ||
            bytecode.empty()) {
            pc_compat::Trace(
                "[pc_compat][gpu_keep_awake] shader compile failed: %s",
                compileErr.empty() ? "unknown" : compileErr.c_str());
            return E_FAIL;
        }

        D3D12_COMMAND_QUEUE_DESC qDesc{};
        qDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        qDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        qDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
        qDesc.NodeMask = 0u;
        HRESULT hr = device->CreateCommandQueue(
            &qDesc, IID_PPV_ARGS(out.computeQueue.ReleaseAndGetAddressOf()));
        if (FAILED(hr) || !out.computeQueue) {
            out.Reset();
            return FAILED(hr) ? hr : E_FAIL;
        }

        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0u;
        params[0].Constants.RegisterSpace = 0u;
        params[0].Constants.Num32BitValues = 1u;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[1].Descriptor.ShaderRegister = 0u;
        params[1].Descriptor.RegisterSpace = 0u;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC rsDesc{};
        rsDesc.NumParameters = 2u;
        rsDesc.pParameters = params;
        rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

        ComPtr<ID3DBlob> rsBlob;
        hr = serializer.serializeV1(
            &rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, rsBlob.GetAddressOf(), nullptr);
        if (FAILED(hr) || !rsBlob) {
            out.Reset();
            return FAILED(hr) ? hr : E_FAIL;
        }

        hr = device->CreateRootSignature(
            0u, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
            IID_PPV_ARGS(out.rootSig.ReleaseAndGetAddressOf()));
        if (FAILED(hr) || !out.rootSig) {
            out.Reset();
            return FAILED(hr) ? hr : E_FAIL;
        }

        D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
        psoDesc.pRootSignature = out.rootSig.Get();
        psoDesc.CS.pShaderBytecode = bytecode.data();
        psoDesc.CS.BytecodeLength = bytecode.size();
        hr = device->CreateComputePipelineState(
            &psoDesc, IID_PPV_ARGS(out.pso.ReleaseAndGetAddressOf()));
        if (FAILED(hr) || !out.pso) {
            out.Reset();
            return FAILED(hr) ? hr : E_FAIL;
        }

        hr = pc_compat::translated_detail::CreateDefaultBuffer(
            device, 256ull, /*allowUav=*/true, out.sinkBuffer);
        if (FAILED(hr) || !out.sinkBuffer) {
            out.Reset();
            return FAILED(hr) ? hr : E_FAIL;
        }

        hr = device->CreateFence(
            0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(out.fence.ReleaseAndGetAddressOf()));
        if (FAILED(hr) || !out.fence) {
            out.Reset();
            return FAILED(hr) ? hr : E_FAIL;
        }

        out.fenceEvent = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!out.fenceEvent) {
            out.Reset();
            return HRESULT_FROM_WIN32(GetLastError());
        }
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
        constexpr DWORD kHighResTimerFlag = 0x00000002u;
#else
        constexpr DWORD kHighResTimerFlag = CREATE_WAITABLE_TIMER_HIGH_RESOLUTION;
#endif
        out.paceTimer = ::CreateWaitableTimerExW(nullptr, nullptr, kHighResTimerFlag, TIMER_ALL_ACCESS);

        const uint32_t iters = ConfiguredKeepAwakeIterations();
        const D3D12_GPU_VIRTUAL_ADDRESS sinkVa = out.sinkBuffer->GetGPUVirtualAddress();
        for (uint32_t i = 0u; i < 2u; ++i) {
            hr = device->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_COMPUTE,
                IID_PPV_ARGS(out.allocators[i].ReleaseAndGetAddressOf()));
            if (FAILED(hr) || !out.allocators[i]) {
                out.Reset();
                return FAILED(hr) ? hr : E_FAIL;
            }
            hr = device->CreateCommandList(
                0u, D3D12_COMMAND_LIST_TYPE_COMPUTE, out.allocators[i].Get(), out.pso.Get(),
                IID_PPV_ARGS(out.cmdLists[i].ReleaseAndGetAddressOf()));
            if (FAILED(hr) || !out.cmdLists[i]) {
                out.Reset();
                return FAILED(hr) ? hr : E_FAIL;
            }
            out.cmdLists[i]->SetComputeRootSignature(out.rootSig.Get());
            out.cmdLists[i]->SetComputeRoot32BitConstant(0u, iters, 0u);
            out.cmdLists[i]->SetComputeRootUnorderedAccessView(1u, sinkVa);
            out.cmdLists[i]->Dispatch(kKeepAwakeGroupsX, 1u, 1u);
            hr = out.cmdLists[i]->Close();
            if (FAILED(hr)) {
                out.Reset();
                return hr;
            }
        }

        out.device = device;
        return S_OK;
    }

    void EnsureDeviceAndWorker(ID3D12Device* device) noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopRequested_.load(std::memory_order_acquire) ||
            pc_compat::pool_core::IsProcessShuttingDown() ||
            initFailed_.load(std::memory_order_acquire)) {
            return;
        }
        if (pendingDevice_.Get() == device ||
            activeDeviceRaw_.load(std::memory_order_acquire) == device) {
            return;
        }

        if (!wakeEvent_.load(std::memory_order_acquire)) {
            HANDLE ev = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!ev) {
                initFailed_.store(true, std::memory_order_release);
                return;
            }
            wakeEvent_.store(ev, std::memory_order_release);
        }

        pendingDevice_ = device;
        deviceChanged_.store(true, std::memory_order_release);

        if (!workerStarted_) {
            HANDLE thread = ::CreateThread(nullptr, 0u, &WorkerEntry, this, 0u, nullptr);
            if (!thread) {
                initFailed_.store(true, std::memory_order_release);
                pendingDevice_.Reset();
                return;
            }
            ::SetThreadPriority(thread, THREAD_PRIORITY_NORMAL);
            ::CloseHandle(thread);
            workerStarted_ = true;
        }
        HANDLE wake = wakeEvent_.load(std::memory_order_acquire);
        if (wake) {
            ::SetEvent(wake);
        }
    }

    static DWORD WINAPI WorkerEntry(LPVOID param) noexcept
    {
        static_cast<GpuKeepAwakeService*>(param)->WorkerLoop();
        return 0u;
    }

    void WorkerLoop() noexcept
    {
        DeviceResources res;
        for (;;) {
            if (stopRequested_.load(std::memory_order_acquire) ||
                pc_compat::pool_core::IsProcessShuttingDown() ||
                queue_state_detail::IsDeviceRemovedObserved()) {
                res.Reset();
                return;
            }

            if (deviceChanged_.exchange(false, std::memory_order_acq_rel)) {
                ComPtr<ID3D12Device> nextDevice;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    nextDevice = pendingDevice_;
                }
                if (nextDevice && nextDevice.Get() != res.device.Get()) {
                    if (FAILED(BuildDeviceResources(nextDevice.Get(), res))) {
                        initFailed_.store(true, std::memory_order_release);
                        activeDeviceRaw_.store(nullptr, std::memory_order_release);
                        return;
                    }
                    activeDeviceRaw_.store(nextDevice.Get(), std::memory_order_release);
                }
            }

            const uint64_t nowMs = GetTickCount64();
            const uint64_t lastSubmit = lastSubmitTickMs_.load(std::memory_order_acquire);
            const bool withinWindow =
                active3d_.load(std::memory_order_acquire) &&
                lastSubmit != 0ull &&
                nowMs >= lastSubmit &&
                (nowMs - lastSubmit) < kQuietIdleTimeoutMs;

            if (!withinWindow || !res.computeQueue || !res.fence) {
                sleeping_.store(true, std::memory_order_release);
                const uint64_t recheckNow = GetTickCount64();
                const uint64_t recheckLast = lastSubmitTickMs_.load(std::memory_order_acquire);
                const bool recheckWindow =
                    active3d_.load(std::memory_order_acquire) &&
                    !stopRequested_.load(std::memory_order_acquire) &&
                    recheckLast != 0ull &&
                    recheckNow >= recheckLast &&
                    (recheckNow - recheckLast) < kQuietIdleTimeoutMs;
                if (!recheckWindow && !deviceChanged_.load(std::memory_order_acquire)) {
                    HANDLE wake = wakeEvent_.load(std::memory_order_acquire);
                    if (wake) {
                        ::WaitForSingleObject(wake, 250u);
                    } else {
                        ::Sleep(50u);
                    }
                }
                sleeping_.store(false, std::memory_order_release);
                continue;
            }

            const uint32_t slot = res.slotIndex;
            const UINT64 prevVal = res.slotFenceValue[slot];
            if (prevVal != 0ull) {
                const UINT64 completed = res.fence->GetCompletedValue();
                if (completed == UINT64_MAX) {
                    res.Reset();
                    return;
                }
                if (completed < prevVal) {
                    if (SUCCEEDED(res.fence->SetEventOnCompletion(prevVal, res.fenceEvent))) {
                        ::WaitForSingleObject(res.fenceEvent, 50u);
                    } else {
                        ::Sleep(1u);
                    }
                    continue;
                }
            }

            ID3D12CommandList* const rawList = res.cmdLists[slot].Get();
            res.computeQueue->ExecuteCommandLists(1u, &rawList);
            const UINT64 sigVal = ++res.nextFenceValue;
            if (FAILED(res.computeQueue->Signal(res.fence.Get(), sigVal))) {
                res.Reset();
                return;
            }
            res.slotFenceValue[slot] = sigVal;
            res.slotIndex = slot ^ 1u;

            // Keep at most one ping in flight to hold P0 steadily without contending with 3D work.
            if (SUCCEEDED(res.fence->SetEventOnCompletion(sigVal, res.fenceEvent))) {
                ::WaitForSingleObject(res.fenceEvent, 25u);
            }
            if (res.paceTimer) {
                LARGE_INTEGER due{};
                due.QuadPart = kPingPaceInterval100ns;
                if (::SetWaitableTimer(res.paceTimer, &due, 0, nullptr, nullptr, FALSE)) {
                    ::WaitForSingleObject(res.paceTimer, 10u);
                } else {
                    ::Sleep(1u);
                }
            } else {
                ::Sleep(1u);
            }
        }
    }

    std::mutex mutex_;
    ComPtr<ID3D12Device> pendingDevice_;
    bool workerStarted_ = false;
    std::atomic<ID3D12Device*> activeDeviceRaw_{nullptr};
    std::atomic<HANDLE> wakeEvent_{nullptr};
    std::atomic<bool> deviceChanged_{false};
    std::atomic<bool> initFailed_{false};
    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> observedPresent_{false};
    std::atomic<bool> active3d_{false};
    std::atomic<bool> sleeping_{false};
    std::atomic<uint32_t> submitsThisFrame_{0u};
    std::atomic<uint32_t> lastFrameSubmits_{0u};
    std::atomic<uint32_t> quietFrameStreak_{0u};
    std::atomic<uint64_t> lastSubmitTickMs_{0ull};
    std::atomic<uint64_t> lastFrameIndex_{0ull};
};

} // namespace

void NotifyGpuKeepAwakeSubmit(ID3D12Device* device, uint64_t frameIndex) noexcept
{
    if (auto* svc = GpuKeepAwakeService::Instance()) {
        svc->NotifySubmit(device, frameIndex);
    }
}

void NotifyGpuKeepAwakePresent(uint64_t frameIndex) noexcept
{
    if (auto* svc = GpuKeepAwakeService::Instance()) {
        svc->NotifyPresent(frameIndex);
    }
}

void ShutdownGpuKeepAwake() noexcept
{
    if (auto* svc = GpuKeepAwakeService::Instance()) {
        svc->Shutdown();
    }
}

} // namespace pc_compat::d3d12_internal
