#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "f1_control_panel.h"

#include "../../third_party/imgui/imgui.h"
#include "../../third_party/imgui/backends/imgui_impl_dx12.h"
#include "../../third_party/imgui/backends/imgui_impl_win32.h"

#include <d3dcompiler.h>
#include <dxgi1_4.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(
    HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

using Microsoft::WRL::ComPtr;

namespace pc_compat {

namespace {

// Minimal Win32 PROCESS_MEMORY_COUNTERS_EX layout for dynamic K32GetProcessMemoryInfo lookup
// (avoids static psapi.lib import so d3d12_xs.dll stays strictly within KERNEL32/USER32).
struct PcCompatProcessMemoryCountersEx {
    DWORD cb;
    DWORD PageFaultCount;
    SIZE_T PeakWorkingSetSize;
    SIZE_T WorkingSetSize;
    SIZE_T QuotaPeakPagedPoolUsage;
    SIZE_T QuotaPagedPoolUsage;
    SIZE_T QuotaPeakNonPagedPoolUsage;
    SIZE_T QuotaNonPagedPoolUsage;
    SIZE_T PagefileUsage;
    SIZE_T PeakPagefileUsage;
    SIZE_T PrivateUsage;
};

using PfnGetProcessMemoryInfo = BOOL(WINAPI*)(HANDLE, PcCompatProcessMemoryCountersEx*, DWORD);

PfnGetProcessMemoryInfo ResolveGetProcessMemoryInfo() noexcept
{
    static PfnGetProcessMemoryInfo s_fn = []() -> PfnGetProcessMemoryInfo {
        HMODULE k32 = ::GetModuleHandleW(L"kernel32.dll");
        if (k32) {
            auto fn = reinterpret_cast<PfnGetProcessMemoryInfo>(
                ::GetProcAddress(k32, "K32GetProcessMemoryInfo"));
            if (fn) {
                return fn;
            }
        }
        HMODULE psapi = ::LoadLibraryExW(L"psapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (psapi) {
            return reinterpret_cast<PfnGetProcessMemoryInfo>(
                ::GetProcAddress(psapi, "GetProcessMemoryInfo"));
        }
        return nullptr;
    }();
    return s_fn;
}

bool IsProcessWindowForeground(HWND targetHwnd) noexcept
{
    const HWND fg = ::GetForegroundWindow();
    if (!fg) {
        return false;
    }
    if (targetHwnd && (fg == targetHwnd || ::IsChild(fg, targetHwnd) || ::IsChild(targetHwnd, fg))) {
        return true;
    }
    DWORD fgPid = 0u;
    ::GetWindowThreadProcessId(fg, &fgPid);
    return fgPid == ::GetCurrentProcessId();
}

void FormatBytesCompact(uint64_t bytes, char* out, size_t outCap) noexcept
{
    if (!out || outCap == 0u) {
        return;
    }
    const double gib = static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0);
    if (gib >= 1.0) {
        std::snprintf(out, outCap, "%.2f GiB", gib);
        return;
    }
    const double mib = static_cast<double>(bytes) / (1024.0 * 1024.0);
    if (mib >= 1.0) {
        std::snprintf(out, outCap, "%.1f MiB", mib);
        return;
    }
    const double kib = static_cast<double>(bytes) / 1024.0;
    std::snprintf(out, outCap, "%.0f KiB", kib);
}

void FormatFsrQualityBadge(ffx_xbox::FsrQualityPreset preset, char* out, size_t outCap) noexcept
{
    const char* label = "Quality";
    switch (preset) {
    case ffx_xbox::FsrQualityPreset::NativeAA:         label = "Native"; break;
    case ffx_xbox::FsrQualityPreset::Quality:          label = "Quality"; break;
    case ffx_xbox::FsrQualityPreset::Balanced:         label = "Balanced"; break;
    case ffx_xbox::FsrQualityPreset::Performance:      label = "Performance"; break;
    case ffx_xbox::FsrQualityPreset::UltraPerformance: label = "UltraPerf"; break;
    default:                                           label = "Quality"; break;
    }
    std::snprintf(out, outCap, "%s (%.2fx)", label, ffx_xbox::FsrQualityPresetToRatio(preset));
}

void FormatConfigQualityBadge(UpscalerQuality quality, char* out, size_t outCap) noexcept
{
    std::snprintf(out, outCap, "%s (%.2fx)",
                  UpscalerQualityToString(quality),
                  GetUpscalerScaleFactor(quality));
}

void SingleSrvAllocFn(ImGui_ImplDX12_InitInfo* info,
                      D3D12_CPU_DESCRIPTOR_HANDLE* outCpu,
                      D3D12_GPU_DESCRIPTOR_HANDLE* outGpu)
{
    if (!info || !info->SrvDescriptorHeap || !outCpu || !outGpu) {
        return;
    }
    *outCpu = info->SrvDescriptorHeap->GetCPUDescriptorHandleForHeapStart();
    *outGpu = info->SrvDescriptorHeap->GetGPUDescriptorHandleForHeapStart();
}

void SingleSrvFreeFn(ImGui_ImplDX12_InitInfo*,
                     D3D12_CPU_DESCRIPTOR_HANDLE,
                     D3D12_GPU_DESCRIPTOR_HANDLE)
{
}

struct ScopedImGuiContext {
    ImGuiContext* prev = nullptr;
    explicit ScopedImGuiContext(ImGuiContext* next) noexcept
        : prev(ImGui::GetCurrentContext())
    {
        ImGui::SetCurrentContext(next);
    }
    void ClearIfMatches(ImGuiContext* destroyed) noexcept
    {
        if (prev == destroyed) {
            prev = nullptr;
        }
    }
    ~ScopedImGuiContext()
    {
        ImGui::SetCurrentContext(prev);
    }
};

struct ScopedSrwShared {
    SRWLOCK* lock = nullptr;
    explicit ScopedSrwShared(SRWLOCK& l) noexcept
        : lock(&l)
    {
        ::AcquireSRWLockShared(lock);
    }
    ~ScopedSrwShared() noexcept
    {
        if (lock) {
            ::ReleaseSRWLockShared(lock);
        }
    }
    ScopedSrwShared(const ScopedSrwShared&) = delete;
    ScopedSrwShared& operator=(const ScopedSrwShared&) = delete;
};

struct ScopedSrwExclusive {
    SRWLOCK* lock = nullptr;
    explicit ScopedSrwExclusive(SRWLOCK& l) noexcept
        : lock(&l)
    {
        ::AcquireSRWLockExclusive(lock);
    }
    ~ScopedSrwExclusive() noexcept
    {
        if (lock) {
            ::ReleaseSRWLockExclusive(lock);
        }
    }
    ScopedSrwExclusive(const ScopedSrwExclusive&) = delete;
    ScopedSrwExclusive& operator=(const ScopedSrwExclusive&) = delete;
};

// Tracks F1ControlPanel::mutex_ ownership on the current thread so re-entrant Win32 messages
// (for example WM_CAPTURECHANGED dispatched synchronously by ::SetCapture/::ReleaseCapture
// inside ImGui_ImplWin32_WndProcHandler) can never double-lock non-recursive std::mutex
// and trigger std::system_error -> std::terminate -> 0xC0000409.
struct ThreadOwnedMutexNode {
    const F1ControlPanel* panel = nullptr;
    ThreadOwnedMutexNode* prev = nullptr;
};

thread_local ThreadOwnedMutexNode* t_ownedPanelMutexHead = nullptr;

bool IsPanelMutexHeldByCurrentThread(const F1ControlPanel* panel) noexcept
{
    for (const ThreadOwnedMutexNode* node = t_ownedPanelMutexHead; node != nullptr; node = node->prev) {
        if (node->panel == panel) {
            return true;
        }
    }
    return false;
}

class ScopedPanelLock {
public:
    ScopedPanelLock(const F1ControlPanel* panel, std::mutex& mtx) noexcept
        : panel_(panel)
        , mtx_(&mtx)
    {
        if (IsPanelMutexHeldByCurrentThread(panel_)) {
            return;
        }
        try {
            mtx_->lock();
            locked_ = true;
            node_.panel = panel_;
            node_.prev = t_ownedPanelMutexHead;
            t_ownedPanelMutexHead = &node_;
        } catch (...) {
            locked_ = false;
        }
    }

    ~ScopedPanelLock() noexcept
    {
        if (locked_) {
            if (t_ownedPanelMutexHead == &node_) {
                t_ownedPanelMutexHead = node_.prev;
            } else {
                for (ThreadOwnedMutexNode* n = t_ownedPanelMutexHead; n != nullptr; n = n->prev) {
                    if (n->prev == &node_) {
                        n->prev = node_.prev;
                        break;
                    }
                }
            }
            mtx_->unlock();
        }
    }

    ScopedPanelLock(const ScopedPanelLock&) = delete;
    ScopedPanelLock& operator=(const ScopedPanelLock&) = delete;

    [[nodiscard]] bool OwnsLock() const noexcept { return locked_; }

private:
    const F1ControlPanel* panel_ = nullptr;
    std::mutex* mtx_ = nullptr;
    ThreadOwnedMutexNode node_{};
    bool locked_ = false;
};

struct WndProcDispatchScope {
    static thread_local int depth;
    WndProcDispatchScope() noexcept { ++depth; }
    ~WndProcDispatchScope() noexcept { --depth; }
};

thread_local int WndProcDispatchScope::depth = 0;

struct OnWindowMessageGuard {
    static thread_local int depth;
    bool entered = false;
    OnWindowMessageGuard() noexcept
    {
        if (depth == 0) {
            ++depth;
            entered = true;
        }
    }
    ~OnWindowMessageGuard() noexcept
    {
        if (entered) {
            --depth;
        }
    }
};

thread_local int OnWindowMessageGuard::depth = 0;

constexpr float kOverlayBaseFontPx = 14.0f;
constexpr float kOverlayBakedTtfPx = 32.0f;
constexpr float kOverlayDefaultBitmapPx = 13.0f;

float ComputeOverlayUiScale(UINT width, UINT height) noexcept
{
    if (width == 0u || height == 0u) {
        return 1.0f;
    }
    const float scaleW = static_cast<float>(width) / 1920.0f;
    const float scaleH = static_cast<float>(height) / 1080.0f;
    const float resScale = (std::min)(scaleW, scaleH);
    // Target ~17.5px crisp text at 1080p (1.25x), ~23.3px at 1440p (1.67x), ~35px at 4K (2.50x).
    return std::clamp(resScale * 1.25f, 0.90f, 2.75f);
}

float LoadOverlayFonts(ImGuiIO& io) noexcept
{
    if (!io.Fonts) {
        return kOverlayDefaultBitmapPx;
    }
    try {
        char winDir[MAX_PATH]{};
        const UINT len = ::GetWindowsDirectoryA(winDir, static_cast<UINT>(sizeof(winDir)));
        if (len > 0u && len < sizeof(winDir) - 32u) {
            static constexpr const char* kCandidates[] = {
                "\\Fonts\\consola.ttf",
                "\\Fonts\\segoeui.ttf",
                "\\Fonts\\arial.ttf",
            };
            ImFontConfig cfg{};
            cfg.OversampleH = 2;
            cfg.OversampleV = 2;
            cfg.PixelSnapH = true;
            for (const char* suffix : kCandidates) {
                char fontPath[MAX_PATH]{};
                const int written = std::snprintf(fontPath, sizeof(fontPath), "%s%s", winDir, suffix);
                if (written <= 0 || static_cast<size_t>(written) >= sizeof(fontPath)) {
                    continue;
                }
                const DWORD attr = ::GetFileAttributesA(fontPath);
                if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
                    continue;
                }
                if (io.Fonts->AddFontFromFileTTF(fontPath, kOverlayBakedTtfPx, &cfg) != nullptr) {
                    return kOverlayBakedTtfPx;
                }
            }
        }
        (void)io.Fonts->AddFontDefault();
    } catch (...) {
    }
    return kOverlayDefaultBitmapPx;
}

void DrawWrappedDisabledText(const char* fmt, ...) noexcept
{
    if (!fmt) {
        return;
    }
    char buf[512]{};
    va_list args;
    va_start(args, fmt);
    const int written = std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (written < 0) {
        return;
    }
    buf[sizeof(buf) - 1u] = '\0';
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("%s", buf);
    ImGui::PopStyleColor();
}

void DrawReadOnlyBadge(const char* label, const ImVec4& bgCol, const ImVec4& textCol, float uiScale = 1.0f) noexcept
{
    ImGui::PushStyleColor(ImGuiCol_Button, bgCol);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, bgCol);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, bgCol);
    ImGui::PushStyleColor(ImGuiCol_Text, textCol);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 4.0f * uiScale);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(7.0f * uiScale, 2.5f * uiScale));
    (void)ImGui::SmallButton(label);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(4);
}

// Lock-order rule: g_wndProcHookLock is always outer relative to F1ControlPanel::mutex_.
struct WndProcHookEntry {
    HWND hwnd = nullptr;
    WNDPROC origProc = nullptr;
    F1ControlPanel* panel = nullptr;
};

SRWLOCK g_wndProcHookLock = SRWLOCK_INIT;
std::vector<WndProcHookEntry> g_wndProcHooks;

LRESULT CALLBACK F1PanelWndProcThunk(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    // Guard against synchronous Win32 re-entrancy on the same thread (e.g. ::SetCapture /
    // ::ReleaseCapture inside ImGui_ImplWin32_WndProcHandler synchronously dispatching
    // WM_CAPTURECHANGED while g_wndProcHookLock and F1ControlPanel::mutex_ are held).
    if (WndProcDispatchScope::depth > 0) {
        if (msg == WM_CAPTURECHANGED) {
            return 0;
        }
        return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    WNDPROC origProc = nullptr;
    bool consumed = false;

    try {
        if (msg == WM_NCDESTROY) {
            {
                WndProcDispatchScope scope;
                ScopedSrwExclusive hookLock(g_wndProcHookLock);
                for (auto it = g_wndProcHooks.begin(); it != g_wndProcHooks.end(); ++it) {
                    if (it->hwnd == hwnd) {
                        origProc = it->origProc;
                        g_wndProcHooks.erase(it);
                        break;
                    }
                }
            }
            if (origProc) {
                return ::CallWindowProcW(origProc, hwnd, msg, wParam, lParam);
            }
            return ::DefWindowProcW(hwnd, msg, wParam, lParam);
        }

        {
            WndProcDispatchScope scope;
            ScopedSrwShared hookLock(g_wndProcHookLock);
            F1ControlPanel* panel = nullptr;
            for (const auto& entry : g_wndProcHooks) {
                if (entry.hwnd == hwnd) {
                    origProc = entry.origProc;
                    panel = entry.panel;
                    break;
                }
            }
            if (panel && !IsPanelMutexHeldByCurrentThread(panel)) {
                const bool isF1Key = (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && (wParam == VK_F1);
                if (isF1Key || panel->IsPanelOpen()) {
                    consumed = panel->OnWindowMessage(hwnd, msg, wParam, lParam);
                }
            }
        }
    } catch (...) {
        consumed = false;
    }

    if (consumed) {
        return (msg == WM_SETCURSOR) ? TRUE : 0;
    }
    if (origProc) {
        return ::CallWindowProcW(origProc, hwnd, msg, wParam, lParam);
    }
    return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool IsEnvVarSet(const wchar_t* name) noexcept
{
    const DWORD lastErr = ::GetLastError();
    wchar_t probe[4]{};
    const DWORD len = ::GetEnvironmentVariableW(name, probe, static_cast<DWORD>(std::size(probe)));
    ::SetLastError(lastErr);
    return len > 0u;
}

bool IsLegacyHudOverlayDisabledByEnv() noexcept
{
    const DWORD lastErr = ::GetLastError();
    wchar_t buf[16]{};
    const DWORD len = ::GetEnvironmentVariableW(
        L"PC_COMPAT_D3D12_HUD_OVERLAY", buf, static_cast<DWORD>(std::size(buf)));
    ::SetLastError(lastErr);
    return len == 1u && buf[0] == L'0';
}

// -----------------------------------------------------------------------------
// Per-instance sidecar state + HDR/SRGB pixel-shader override (keeps header ABI stable)
// -----------------------------------------------------------------------------
using F1PanelWaitForGpuFn = HRESULT(*)(void*) noexcept;

struct F1PanelHdrPsoEntry {
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12PipelineState> pso;
};

struct F1PanelSidecar {
    const F1ControlPanel* owner = nullptr;
    bool hotkeysPolledForNextRender = false;
    UINT lastSwapchainWidth = 0u;
    UINT lastSwapchainHeight = 0u;
    float bakedFontPx = kOverlayDefaultBitmapPx;
    float lastAppliedUiScale = 0.0f;
    DXGI_COLOR_SPACE_TYPE outputColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    bool hasExplicitColorSpace = false;
    bool hasRenderedAnyFrame = false;
    F1PanelWaitForGpuFn waitForGpuFn = nullptr;
    void* waitForGpuUserData = nullptr;
    ComPtr<ID3D12Device> hdrDevice;
    ComPtr<ID3D12RootSignature> hdrRootSig;
    std::vector<F1PanelHdrPsoEntry> hdrPsos;
};

SRWLOCK g_f1SidecarLock = SRWLOCK_INIT;
std::vector<F1PanelSidecar> g_f1Sidecars;

F1PanelSidecar* FindOrCreateSidecarLocked(const F1ControlPanel* owner) noexcept
{
    if (!owner) {
        return nullptr;
    }
    for (auto& entry : g_f1Sidecars) {
        if (entry.owner == owner) {
            return &entry;
        }
    }
    for (auto& entry : g_f1Sidecars) {
        if (entry.owner == nullptr) {
            entry = F1PanelSidecar{};
            entry.owner = owner;
            return &entry;
        }
    }
    try {
        g_f1Sidecars.emplace_back();
        g_f1Sidecars.back().owner = owner;
        return &g_f1Sidecars.back();
    } catch (...) {
        return nullptr;
    }
}

void ResetSidecarGpuResources(const F1ControlPanel* owner, bool detachOnly, bool removeEntry) noexcept
{
    if (!owner) {
        return;
    }
    ::AcquireSRWLockExclusive(&g_f1SidecarLock);
    for (auto& entry : g_f1Sidecars) {
        if (entry.owner == owner) {
            if (detachOnly) {
                for (auto& p : entry.hdrPsos) {
                    static_cast<void>(p.pso.Detach());
                }
                entry.hdrPsos.clear();
                static_cast<void>(entry.hdrRootSig.Detach());
                static_cast<void>(entry.hdrDevice.Detach());
            } else {
                entry.hdrPsos.clear();
                entry.hdrRootSig.Reset();
                entry.hdrDevice.Reset();
            }
            entry.hasRenderedAnyFrame = false;
            entry.hotkeysPolledForNextRender = false;
            entry.lastAppliedUiScale = 0.0f;
            if (removeEntry) {
                entry.lastSwapchainWidth = 0u;
                entry.lastSwapchainHeight = 0u;
                entry.bakedFontPx = kOverlayDefaultBitmapPx;
                entry.outputColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
                entry.hasExplicitColorSpace = false;
                entry.waitForGpuFn = nullptr;
                entry.waitForGpuUserData = nullptr;
                entry.owner = nullptr;
            }
            break;
        }
    }
    ::ReleaseSRWLockExclusive(&g_f1SidecarLock);
}

bool ScaleClientPointToSwapchain(HWND hwnd, float& x, float& y, UINT swapW, UINT swapH) noexcept
{
    if (!hwnd || swapW == 0u || swapH == 0u) {
        return false;
    }
    RECT rc{};
    if (!::GetClientRect(hwnd, &rc)) {
        return false;
    }
    const int cw = rc.right - rc.left;
    const int ch = rc.bottom - rc.top;
    if (cw <= 0 || ch <= 0) {
        return false;
    }
    if (static_cast<UINT>(cw) == swapW && static_cast<UINT>(ch) == swapH) {
        return false;
    }
    x = x * (static_cast<float>(swapW) / static_cast<float>(cw));
    y = y * (static_cast<float>(swapH) / static_cast<float>(ch));
    return true;
}

// Dynamic System32 d3d12.dll / d3dcompiler_47.dll helpers for HDR overlay PSO (zero static imports).
HRESULT LoadAndPinSystemDllForPanel(const wchar_t* dllSuffix, size_t suffixBytes, HMODULE* outPinned) noexcept
{
    if (!dllSuffix || suffixBytes == 0u || !outPinned) {
        return E_INVALIDARG;
    }
    *outPinned = nullptr;
    wchar_t path[MAX_PATH]{};
    const UINT dirLen = ::GetSystemDirectoryW(path, ARRAYSIZE(path));
    if (!dirLen) {
        return HRESULT_FROM_WIN32(::GetLastError());
    }
    const size_t suffixChars = suffixBytes / sizeof(wchar_t);
    if (dirLen > ARRAYSIZE(path) - suffixChars) {
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    }
    std::memcpy(path + dirLen, dllSuffix, suffixBytes);
    const HMODULE loaded = ::LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!loaded) {
        return HRESULT_FROM_WIN32(::GetLastError());
    }
    HMODULE pinned = nullptr;
    if (!::GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
            reinterpret_cast<LPCWSTR>(loaded),
            &pinned)) {
        const DWORD err = ::GetLastError();
        ::FreeLibrary(loaded);
        return HRESULT_FROM_WIN32(err);
    }
    ::FreeLibrary(loaded);
    *outPinned = pinned;
    return S_OK;
}

struct F1HdrShaderBlobs {
    SRWLOCK lock = SRWLOCK_INIT;
    bool ready = false;
    std::vector<uint8_t> vs;
    std::vector<uint8_t> ps;
    std::vector<uint8_t> rs;
};

F1HdrShaderBlobs& GetF1HdrShaderBlobs() noexcept
{
    static F1HdrShaderBlobs blobs{};
    return blobs;
}

HRESULT EnsureF1HdrShaderBlobs() noexcept
{
    auto& cache = GetF1HdrShaderBlobs();
    ::AcquireSRWLockShared(&cache.lock);
    const bool ready = cache.ready;
    ::ReleaseSRWLockShared(&cache.lock);
    if (ready) {
        return S_OK;
    }

    ::AcquireSRWLockExclusive(&cache.lock);
    HRESULT hr = S_OK;
    if (!cache.ready) {
        HMODULE d3d12Mod = nullptr;
        HMODULE compMod = nullptr;
        constexpr wchar_t kD3d12[] = L"\\d3d12.dll";
        constexpr wchar_t kComp[] = L"\\d3dcompiler_47.dll";
        hr = LoadAndPinSystemDllForPanel(kD3d12, sizeof(kD3d12), &d3d12Mod);
        if (SUCCEEDED(hr)) {
            hr = LoadAndPinSystemDllForPanel(kComp, sizeof(kComp), &compMod);
        }
        using PfnD3DCompile = decltype(&D3DCompile);
        PfnD3DCompile compileFn = nullptr;
        PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE serVerFn = nullptr;
        PFN_D3D12_SERIALIZE_ROOT_SIGNATURE serV1Fn = nullptr;
        if (SUCCEEDED(hr)) {
            compileFn = std::bit_cast<PfnD3DCompile>(::GetProcAddress(compMod, "D3DCompile"));
            serVerFn = std::bit_cast<PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE>(
                ::GetProcAddress(d3d12Mod, "D3D12SerializeVersionedRootSignature"));
            serV1Fn = std::bit_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(
                ::GetProcAddress(d3d12Mod, "D3D12SerializeRootSignature"));
            if (!compileFn || (!serVerFn && !serV1Fn)) {
                hr = HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
            }
        }
        static constexpr char kF1HdrVs[] = R"(
cbuffer vertexBuffer : register(b0) {
    float4x4 ProjectionMatrix;
};
struct VS_INPUT {
    float2 pos : POSITION;
    float4 col : COLOR0;
    float2 uv  : TEXCOORD0;
};
struct PS_INPUT {
    float4 pos : SV_POSITION;
    float4 col : COLOR0;
    float2 uv  : TEXCOORD0;
};
PS_INPUT main(VS_INPUT input) {
    PS_INPUT output;
    output.pos = mul(ProjectionMatrix, float4(input.pos.xy, 0.0f, 1.0f));
    output.col = input.col;
    output.uv  = input.uv;
    return output;
}
)";
        static constexpr char kF1HdrPs[] = R"(
cbuffer HdrParams : register(b1) {
    float gOutputMode;
    float gSdrWhiteNits;
    float2 gPad;
};
struct PS_INPUT {
    float4 pos : SV_POSITION;
    float4 col : COLOR0;
    float2 uv  : TEXCOORD0;
};
SamplerState sampler0 : register(s0);
Texture2D texture0 : register(t0);

float3 SrgbToLinear(float3 c) {
    c = saturate(c);
    float3 lo = c / 12.92f;
    float3 hi = pow(abs((c + 0.055f) / 1.055f), 2.4f);
    return lerp(hi, lo, step(c, 0.04045f));
}

float3 Rec709ToRec2020(float3 c) {
    return float3(
        0.6274039f * c.r + 0.3292830f * c.g + 0.0433131f * c.b,
        0.0690973f * c.r + 0.9195404f * c.g + 0.0113623f * c.b,
        0.0163914f * c.r + 0.0880133f * c.g + 0.8955953f * c.b);
}

float3 LinearNormToPq(float3 lin) {
    const float m1 = 0.1593017578125f;
    const float m2 = 78.84375f;
    const float c1 = 0.8359375f;
    const float c2 = 18.8515625f;
    const float c3 = 18.6875f;
    float3 y = pow(abs(saturate(lin)), m1);
    float3 num = c1 + c2 * y;
    float3 den = 1.0f + c3 * y;
    return saturate(pow(abs(num / den), m2));
}

float4 main(PS_INPUT input) : SV_Target {
    float4 outCol = input.col * texture0.Sample(sampler0, input.uv);
    if (gOutputMode < 0.5f) {
        return outCol;
    }
    float3 lin709 = SrgbToLinear(outCol.rgb);
    if (gOutputMode < 1.5f) {
        return float4(lin709, outCol.a);
    }
    if (gOutputMode < 2.5f) {
        return float4(lin709 * (gSdrWhiteNits / 80.0f), outCol.a);
    }
    float3 lin2020 = max(Rec709ToRec2020(lin709), 0.0f);
    float3 pq = LinearNormToPq(lin2020 * (gSdrWhiteNits / 10000.0f));
    return float4(pq, outCol.a);
}
)";
        ComPtr<ID3DBlob> vsBlob;
        ComPtr<ID3DBlob> psBlob;
        ComPtr<ID3DBlob> rsBlob;
        constexpr UINT kFlags = D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_WARNINGS_ARE_ERRORS;
        if (SUCCEEDED(hr)) {
            hr = compileFn(kF1HdrVs, sizeof(kF1HdrVs) - 1u, nullptr, nullptr, nullptr,
                           "main", "vs_5_0", kFlags, 0u, vsBlob.GetAddressOf(), nullptr);
        }
        if (SUCCEEDED(hr)) {
            hr = compileFn(kF1HdrPs, sizeof(kF1HdrPs) - 1u, nullptr, nullptr, nullptr,
                           "main", "ps_5_0", kFlags, 0u, psBlob.GetAddressOf(), nullptr);
        }
        if (SUCCEEDED(hr)) {
            D3D12_DESCRIPTOR_RANGE descRange{};
            descRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            descRange.NumDescriptors = 1u;
            descRange.BaseShaderRegister = 0u;
            descRange.RegisterSpace = 0u;
            descRange.OffsetInDescriptorsFromTableStart = 0u;

            D3D12_ROOT_PARAMETER params[3]{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[0].Constants.ShaderRegister = 0u;
            params[0].Constants.RegisterSpace = 0u;
            params[0].Constants.Num32BitValues = 16u;
            params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;

            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable.NumDescriptorRanges = 1u;
            params[1].DescriptorTable.pDescriptorRanges = &descRange;
            params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

            params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[2].Constants.ShaderRegister = 1u;
            params[2].Constants.RegisterSpace = 0u;
            params[2].Constants.Num32BitValues = 4u;
            params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

            D3D12_STATIC_SAMPLER_DESC sampler{};
            sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
            sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
            sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
            sampler.MinLOD = 0.0f;
            sampler.MaxLOD = 0.0f;
            sampler.ShaderRegister = 0u;
            sampler.RegisterSpace = 0u;
            sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

            D3D12_ROOT_SIGNATURE_DESC rsDesc{};
            rsDesc.NumParameters = static_cast<UINT>(std::size(params));
            rsDesc.pParameters = params;
            rsDesc.NumStaticSamplers = 1u;
            rsDesc.pStaticSamplers = &sampler;
            rsDesc.Flags =
                D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
                D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS |
                D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS |
                D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS;

            if (serVerFn) {
                D3D12_VERSIONED_ROOT_SIGNATURE_DESC vdesc{};
                vdesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
                vdesc.Desc_1_0 = rsDesc;
                hr = serVerFn(&vdesc, rsBlob.GetAddressOf(), nullptr);
            } else {
                hr = serV1Fn(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, rsBlob.GetAddressOf(), nullptr);
            }
        }
        if (SUCCEEDED(hr) && vsBlob && psBlob && rsBlob) {
            try {
                const auto* vb = static_cast<const uint8_t*>(vsBlob->GetBufferPointer());
                const auto* pb = static_cast<const uint8_t*>(psBlob->GetBufferPointer());
                const auto* rb = static_cast<const uint8_t*>(rsBlob->GetBufferPointer());
                cache.vs.assign(vb, vb + vsBlob->GetBufferSize());
                cache.ps.assign(pb, pb + psBlob->GetBufferSize());
                cache.rs.assign(rb, rb + rsBlob->GetBufferSize());
                cache.ready = true;
            } catch (...) {
                hr = E_OUTOFMEMORY;
            }
        }
    }
    ::ReleaseSRWLockExclusive(&cache.lock);
    return hr;
}

struct F1HdrPipelineBindContext {
    ID3D12RootSignature* rootSig = nullptr;
    ID3D12PipelineState* pso = nullptr;
    float mvp[4][4]{};
    float hdrParams[4]{};
};

void ApplyF1HdrOverlayPipelineCallback(const ImDrawList*, const ImDrawCmd* cmd)
{
    if (!cmd || !cmd->UserCallbackData) {
        return;
    }
    const auto* ctx = static_cast<const F1HdrPipelineBindContext*>(cmd->UserCallbackData);
    auto* rs = static_cast<ImGui_ImplDX12_RenderState*>(ImGui::GetPlatformIO().Renderer_RenderState);
    if (!rs || !rs->CommandList || !ctx->rootSig || !ctx->pso) {
        return;
    }
    rs->CommandList->SetGraphicsRootSignature(ctx->rootSig);
    rs->CommandList->SetPipelineState(ctx->pso);
    rs->CommandList->SetGraphicsRoot32BitConstants(0u, 16u, ctx->mvp, 0u);
    rs->CommandList->SetGraphicsRoot32BitConstants(2u, 4u, ctx->hdrParams, 0u);
}

bool EnsureF1HdrPipelineForFormat(const F1ControlPanel* owner,
                                  ID3D12Device* device,
                                  DXGI_FORMAT concreteFormat,
                                  ID3D12RootSignature** outRootSig,
                                  ID3D12PipelineState** outPso) noexcept
{
    if (!owner || !device || !outRootSig || !outPso || concreteFormat == DXGI_FORMAT_UNKNOWN) {
        return false;
    }
    *outRootSig = nullptr;
    *outPso = nullptr;
    if (FAILED(EnsureF1HdrShaderBlobs())) {
        return false;
    }
    const auto& blobs = GetF1HdrShaderBlobs();
    if (!blobs.ready || blobs.vs.empty() || blobs.ps.empty() || blobs.rs.empty()) {
        return false;
    }

    ::AcquireSRWLockExclusive(&g_f1SidecarLock);
    F1PanelSidecar* sc = FindOrCreateSidecarLocked(owner);
    if (!sc) {
        ::ReleaseSRWLockExclusive(&g_f1SidecarLock);
        return false;
    }
    if (sc->hdrDevice.Get() != device) {
        sc->hdrPsos.clear();
        sc->hdrRootSig.Reset();
        sc->hdrDevice = device;
    }
    if (!sc->hdrRootSig) {
        if (FAILED(device->CreateRootSignature(
                0u, blobs.rs.data(), blobs.rs.size(),
                IID_PPV_ARGS(sc->hdrRootSig.ReleaseAndGetAddressOf())))) {
            ::ReleaseSRWLockExclusive(&g_f1SidecarLock);
            return false;
        }
    }
    for (const auto& entry : sc->hdrPsos) {
        if (entry.format == concreteFormat && entry.pso) {
            *outRootSig = sc->hdrRootSig.Get();
            *outPso = entry.pso.Get();
            ::ReleaseSRWLockExclusive(&g_f1SidecarLock);
            return true;
        }
    }

    static constexpr D3D12_INPUT_ELEMENT_DESC kLayout[] = {
        {"POSITION", 0u, DXGI_FORMAT_R32G32_FLOAT, 0u, static_cast<UINT>(offsetof(ImDrawVert, pos)),
         D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0u},
        {"TEXCOORD", 0u, DXGI_FORMAT_R32G32_FLOAT, 0u, static_cast<UINT>(offsetof(ImDrawVert, uv)),
         D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0u},
        {"COLOR", 0u, DXGI_FORMAT_R8G8B8A8_UNORM, 0u, static_cast<UINT>(offsetof(ImDrawVert, col)),
         D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0u},
    };
    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = sc->hdrRootSig.Get();
    psoDesc.VS = {blobs.vs.data(), blobs.vs.size()};
    psoDesc.PS = {blobs.ps.data(), blobs.ps.size()};
    psoDesc.InputLayout = {kLayout, static_cast<UINT>(std::size(kLayout))};
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    psoDesc.NumRenderTargets = 1u;
    psoDesc.RTVFormats[0] = concreteFormat;
    psoDesc.SampleMask = UINT_MAX;
    psoDesc.SampleDesc = {1u, 0u};
    psoDesc.BlendState.AlphaToCoverageEnable = FALSE;
    psoDesc.BlendState.IndependentBlendEnable = FALSE;
    auto& rt = psoDesc.BlendState.RenderTarget[0];
    rt.BlendEnable = TRUE;
    rt.SrcBlend = D3D12_BLEND_SRC_ALPHA;
    rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    rt.BlendOp = D3D12_BLEND_OP_ADD;
    rt.SrcBlendAlpha = D3D12_BLEND_ONE;
    rt.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    psoDesc.RasterizerState.DepthClipEnable = TRUE;
    psoDesc.DepthStencilState.DepthEnable = FALSE;
    psoDesc.DepthStencilState.StencilEnable = FALSE;

    ComPtr<ID3D12PipelineState> pso;
    const HRESULT hr = device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(pso.GetAddressOf()));
    if (FAILED(hr) || !pso) {
        ::ReleaseSRWLockExclusive(&g_f1SidecarLock);
        return false;
    }
    try {
        sc->hdrPsos.push_back(F1PanelHdrPsoEntry{concreteFormat, pso});
    } catch (...) {
        ::ReleaseSRWLockExclusive(&g_f1SidecarLock);
        return false;
    }
    *outRootSig = sc->hdrRootSig.Get();
    *outPso = sc->hdrPsos.back().pso.Get();
    ::ReleaseSRWLockExclusive(&g_f1SidecarLock);
    return true;
}

void QueryF1PanelOutputScaling(const F1ControlPanel* owner,
                               DXGI_FORMAT concreteFormat,
                               float& outMode,
                               float& outSdrWhiteNits) noexcept
{
    bool hasExplicit = false;
    DXGI_COLOR_SPACE_TYPE cs = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    if (owner) {
        ::AcquireSRWLockShared(&g_f1SidecarLock);
        for (const auto& entry : g_f1Sidecars) {
            if (entry.owner == owner) {
                hasExplicit = entry.hasExplicitColorSpace;
                cs = entry.outputColorSpace;
                break;
            }
        }
        ::ReleaseSRWLockShared(&g_f1SidecarLock);
    }
    if (concreteFormat == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        outMode = 2.0f;
        outSdrWhiteNits = (hasExplicit && cs == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) ? 200.0f : 80.0f;
        return;
    }
    if (concreteFormat == DXGI_FORMAT_R10G10B10A2_UNORM) {
        if (hasExplicit &&
            (cs == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
             cs == DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020)) {
            outMode = 3.0f;
            outSdrWhiteNits = 200.0f;
            return;
        }
        outMode = 0.0f;
        outSdrWhiteNits = 80.0f;
        return;
    }
    if (concreteFormat == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
        concreteFormat == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
        outMode = 1.0f;
        outSdrWhiteNits = 80.0f;
        return;
    }
    outMode = 0.0f;
    outSdrWhiteNits = 80.0f;
}

} // namespace

void SetF1PanelWaitForGpuCallback(F1ControlPanel* panel,
                                  HRESULT (*waitFn)(void*) noexcept,
                                  void* userData) noexcept
{
    if (!panel) {
        return;
    }
    ::AcquireSRWLockExclusive(&g_f1SidecarLock);
    if (F1PanelSidecar* sc = FindOrCreateSidecarLocked(panel)) {
        sc->waitForGpuFn = waitFn;
        sc->waitForGpuUserData = userData;
    }
    ::ReleaseSRWLockExclusive(&g_f1SidecarLock);
}

void SetF1PanelOutputColorSpace(F1ControlPanel* panel, DXGI_COLOR_SPACE_TYPE colorSpace) noexcept
{
    if (!panel) {
        return;
    }
    ::AcquireSRWLockExclusive(&g_f1SidecarLock);
    if (F1PanelSidecar* sc = FindOrCreateSidecarLocked(panel)) {
        sc->outputColorSpace = colorSpace;
        sc->hasExplicitColorSpace = true;
    }
    ::ReleaseSRWLockExclusive(&g_f1SidecarLock);
}

F1ControlPanel::~F1ControlPanel()
{
    Shutdown();
}

DXGI_FORMAT F1ControlPanel::NormalizeRtvFormat(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

HRESULT F1ControlPanel::Initialize(ID3D12Device* device,
                                   HWND hwnd,
                                   DXGI_FORMAT rtvFormat,
                                   UINT numFramesInFlight) noexcept
{
    try {
        if (hwnd != nullptr && ::IsWindow(hwnd)) {
            AttachWindowHook(hwnd);
        }
        ScopedPanelLock lock(this, mutex_);
        if (!lock.OwnsLock()) {
            return E_FAIL;
        }
        if (hwnd != nullptr && ::IsWindow(hwnd)) {
            targetHwnd_ = hwnd;
        }
        return InitializeLocked(device, hwnd, rtvFormat, numFramesInFlight);
    } catch (...) {
        return E_FAIL;
    }
}

void F1ControlPanel::EnsureConfigLoadedLocked() noexcept
{
    if (configLoaded_) {
        return;
    }
    try {
        config_ = GetRuntimeConfig();
        // Honor legacy PC_COMPAT_D3D12_HUD_OVERLAY=0 unless PC_COMPAT_OVERLAY_ENABLED was explicitly set.
        if (!IsEnvVarSet(L"PC_COMPAT_OVERLAY_ENABLED") && IsLegacyHudOverlayDisabledByEnv()) {
            config_.overlayEnabled = false;
        }
    } catch (...) {
        config_ = RuntimeConfig{};
    }
    configLoaded_ = true;
}

void F1ControlPanel::AttachWindowHook(HWND hwnd) noexcept
{
    try {
        if (hwnd == nullptr || !::IsWindow(hwnd)) {
            return;
        }
        if (hookedHwnd_.load(std::memory_order_acquire) == hwnd) {
            return;
        }
        DWORD ownerPid = 0u;
        ::GetWindowThreadProcessId(hwnd, &ownerPid);
        if (ownerPid != ::GetCurrentProcessId()) {
            return;
        }

        ScopedSrwExclusive hookLock(g_wndProcHookLock);
        const HWND prevHooked = hookedHwnd_.load(std::memory_order_acquire);
        if (prevHooked == hwnd) {
            return;
        }
        if (prevHooked != nullptr) {
            for (auto it = g_wndProcHooks.begin(); it != g_wndProcHooks.end(); ++it) {
                if (it->hwnd == prevHooked && it->panel == this) {
                    if (::IsWindow(it->hwnd)) {
                        const auto curProc = reinterpret_cast<WNDPROC>(::GetWindowLongPtrW(it->hwnd, GWLP_WNDPROC));
                        if (curProc == &F1PanelWndProcThunk && it->origProc != nullptr) {
                            (void)::SetWindowLongPtrW(it->hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(it->origProc));
                        }
                    }
                    g_wndProcHooks.erase(it);
                    break;
                }
            }
            hookedHwnd_.store(nullptr, std::memory_order_release);
        }

        // Check if another entry already hooks this hwnd.
        for (auto& entry : g_wndProcHooks) {
            if (entry.hwnd == hwnd) {
                entry.panel = this;
                hookedHwnd_.store(hwnd, std::memory_order_release);
                return;
            }
        }

        const LONG_PTR prev = ::SetWindowLongPtrW(
            hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&F1PanelWndProcThunk));
        if (prev != 0) {
            WndProcHookEntry entry{};
            entry.hwnd = hwnd;
            entry.origProc = reinterpret_cast<WNDPROC>(prev);
            entry.panel = this;
            try {
                g_wndProcHooks.push_back(entry);
                hookedHwnd_.store(hwnd, std::memory_order_release);
            } catch (...) {
                (void)::SetWindowLongPtrW(hwnd, GWLP_WNDPROC, prev);
            }
        }
    } catch (...) {
    }
}

void F1ControlPanel::DetachWindowHook() noexcept
{
    try {
        if (hookedHwnd_.load(std::memory_order_acquire) == nullptr) {
            return;
        }
        ScopedSrwExclusive hookLock(g_wndProcHookLock);
        for (auto it = g_wndProcHooks.begin(); it != g_wndProcHooks.end();) {
            if (it->panel == this) {
                if (::IsWindow(it->hwnd)) {
                    const auto curProc = reinterpret_cast<WNDPROC>(::GetWindowLongPtrW(it->hwnd, GWLP_WNDPROC));
                    if (curProc == &F1PanelWndProcThunk && it->origProc != nullptr) {
                        (void)::SetWindowLongPtrW(it->hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(it->origProc));
                    }
                }
                it = g_wndProcHooks.erase(it);
            } else {
                ++it;
            }
        }
        hookedHwnd_.store(nullptr, std::memory_order_release);
    } catch (...) {
    }
}

void F1ControlPanel::SetTargetWindow(HWND hwnd) noexcept
{
    try {
        if (hwnd != nullptr && ::IsWindow(hwnd)) {
            AttachWindowHook(hwnd);
        } else {
            DetachWindowHook();
        }
        ScopedPanelLock lock(this, mutex_);
        if (!lock.OwnsLock()) {
            return;
        }
        targetHwnd_ = (hwnd != nullptr && ::IsWindow(hwnd)) ? hwnd : nullptr;
    } catch (...) {
    }
}

bool F1ControlPanel::PollHotkeysAndShouldRender(HWND hwnd) noexcept
{
    try {
        if (hwnd != nullptr && ::IsWindow(hwnd)) {
            AttachWindowHook(hwnd);
        }
        ScopedPanelLock lock(this, mutex_);
        if (!lock.OwnsLock()) {
            return panelOpen_.load(std::memory_order_acquire);
        }
        if (hwnd != nullptr && ::IsWindow(hwnd)) {
            targetHwnd_ = hwnd;
        }
        EnsureConfigLoadedLocked();
        PollHotkeysLocked();
        {
            ScopedSrwExclusive sidecarLock(g_f1SidecarLock);
            if (F1PanelSidecar* sc = FindOrCreateSidecarLocked(this)) {
                sc->hotkeysPolledForNextRender = true;
            }
        }
        return panelOpen_.load(std::memory_order_acquire) || config_.overlayEnabled;
    } catch (...) {
        return false;
    }
}

HRESULT F1ControlPanel::InitializeLocked(ID3D12Device* device,
                                         HWND hwnd,
                                         DXGI_FORMAT rtvFormat,
                                         UINT numFramesInFlight) noexcept
{
    try {
    if (!device) {
        return E_INVALIDARG;
    }

    const DXGI_FORMAT concreteFormat = NormalizeRtvFormat(
        rtvFormat != DXGI_FORMAT_UNKNOWN ? rtvFormat : DXGI_FORMAT_R8G8B8A8_UNORM);
    if (concreteFormat == DXGI_FORMAT_UNKNOWN) {
        return DXGI_ERROR_UNSUPPORTED;
    }

    const UINT clampedFrames = std::clamp(numFramesInFlight, 1u, 8u);

    if (initialized_ && device_.Get() == device && hwnd_ == hwnd) {
        return S_OK;
    }
    if (initialized_ && device_.Get() == device && hwnd_ != hwnd) {
        // Only the target HWND changed on the same D3D12 device: rebind the pure-CPU
        // Win32 backend without destroying any live in-flight DX12 GPU resources.
        if (imguiCtx_) {
            ScopedImGuiContext ctxScope(imguiCtx_);
            if (win32BackendInit_) {
                ImGui_ImplWin32_Shutdown();
                win32BackendInit_ = false;
            }
            if (hwnd != nullptr && ::IsWindow(hwnd)) {
                if (ImGui_ImplWin32_Init(hwnd)) {
                    win32BackendInit_ = true;
                }
            }
        }
        hwnd_ = hwnd;
        return S_OK;
    }
    if (initialized_) {
        // Switching devices requires retiring prior GPU work first. If a GPU wait
        // callback is not available or fails while the old device is still live,
        // detach live GPU handles instead of destroying in-flight resources.
        bool detachLiveGpu = false;
        const bool oldDeviceLive = device_ && SUCCEEDED(device_->GetDeviceRemovedReason());
        if (oldDeviceLive) {
            F1PanelWaitForGpuFn waitFn = nullptr;
            void* waitUserData = nullptr;
            bool hasRendered = false;
            ::AcquireSRWLockShared(&g_f1SidecarLock);
            for (const auto& entry : g_f1Sidecars) {
                if (entry.owner == this) {
                    waitFn = entry.waitForGpuFn;
                    waitUserData = entry.waitForGpuUserData;
                    hasRendered = entry.hasRenderedAnyFrame;
                    break;
                }
            }
            ::ReleaseSRWLockShared(&g_f1SidecarLock);
            if (waitFn != nullptr) {
                if (FAILED(waitFn(waitUserData))) {
                    detachLiveGpu = true;
                }
            } else if (hasRendered) {
                detachLiveGpu = true;
            }
        }
        ResetSidecarGpuResources(this, detachLiveGpu, false);
        if (imguiCtx_) {
            ScopedImGuiContext ctxScope(imguiCtx_);
            if (dx12BackendInit_) {
                if (detachLiveGpu) {
                    ImGui_ImplDX12_DetachResourcesOnAbandon();
                }
                ImGui_ImplDX12_Shutdown();
                dx12BackendInit_ = false;
            }
            if (win32BackendInit_) {
                ImGui_ImplWin32_Shutdown();
                win32BackendInit_ = false;
            }
            ctxScope.ClearIfMatches(imguiCtx_);
            ImGui::DestroyContext(imguiCtx_);
            imguiCtx_ = nullptr;
        }
        if (detachLiveGpu) {
            (void)srvHeap_.Detach();
            (void)device_.Detach();
        } else {
            srvHeap_.Reset();
            device_.Reset();
        }
        initialized_ = false;
    }

    initFailed_ = false;

    EnsureConfigLoadedLocked();

    LARGE_INTEGER freq{};
    if (::QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
        qpcFrequency_ = static_cast<uint64_t>(freq.QuadPart);
    }
    lastRenderQpc_ = 0u;

    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heapDesc.NumDescriptors = 1u;
    heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    heapDesc.NodeMask = 0u;

    ComPtr<ID3D12DescriptorHeap> srvHeap;
    HRESULT hr = device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&srvHeap));
    if (FAILED(hr) || !srvHeap) {
        initFailed_ = true;
        return FAILED(hr) ? hr : E_FAIL;
    }

    IMGUI_CHECKVERSION();
    ImGuiContext* ctx = ImGui::CreateContext();
    if (!ctx) {
        initFailed_ = true;
        return E_OUTOFMEMORY;
    }

    {
        ScopedImGuiContext ctxScope(ctx);
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
        io.MouseDrawCursor = false;

        imguiCtx_ = ctx;
        ApplyPanelStyleLocked();
        const float bakedFontPx = LoadOverlayFonts(io);
        ::AcquireSRWLockExclusive(&g_f1SidecarLock);
        if (F1PanelSidecar* sc = FindOrCreateSidecarLocked(this)) {
            sc->bakedFontPx = bakedFontPx;
            sc->lastAppliedUiScale = 0.0f;
        }
        ::ReleaseSRWLockExclusive(&g_f1SidecarLock);

        if (hwnd != nullptr && ::IsWindow(hwnd)) {
            if (ImGui_ImplWin32_Init(hwnd)) {
                win32BackendInit_ = true;
            }
        }

        ImGui_ImplDX12_InitInfo dxInfo{};
        dxInfo.Device = device;
        dxInfo.CommandQueue = nullptr; // One-shot queue used internally for font upload.
        dxInfo.NumFramesInFlight = static_cast<int>(clampedFrames);
        dxInfo.RTVFormat = concreteFormat;
        dxInfo.DSVFormat = DXGI_FORMAT_UNKNOWN;
        dxInfo.SrvDescriptorHeap = srvHeap.Get();
        dxInfo.SrvDescriptorAllocFn = &SingleSrvAllocFn;
        dxInfo.SrvDescriptorFreeFn = &SingleSrvFreeFn;

        if (!ImGui_ImplDX12_Init(&dxInfo) || !ImGui_ImplDX12_CreateDeviceObjects()) {
            if (ImGui::GetIO().BackendRendererUserData != nullptr) {
                ImGui_ImplDX12_Shutdown();
            }
            if (win32BackendInit_) {
                ImGui_ImplWin32_Shutdown();
                win32BackendInit_ = false;
            }
            imguiCtx_ = nullptr;
            ctxScope.ClearIfMatches(ctx);
            ImGui::DestroyContext(ctx);
            initFailed_ = true;
            return E_FAIL;
        }
        dx12BackendInit_ = true;
    }

    device_ = device;
    srvHeap_ = std::move(srvHeap);
    hwnd_ = hwnd;
    initRtvFormat_ = concreteFormat;
    numFramesInFlight_ = clampedFrames;
    initialized_ = true;
    RefreshLiveStatusLocked(true);
    return S_OK;
    } catch (...) {
        initFailed_ = true;
        return E_FAIL;
    }
}

void F1ControlPanel::Shutdown() noexcept
{
    try {
        DetachWindowHook();
        ScopedPanelLock lock(this, mutex_);
        if (!lock.OwnsLock()) {
            return;
        }
        ResetSidecarGpuResources(this, false, true);
        if (imguiCtx_) {
            ScopedImGuiContext ctxScope(imguiCtx_);
            if (dx12BackendInit_) {
                ImGui_ImplDX12_Shutdown();
                dx12BackendInit_ = false;
            }
            if (win32BackendInit_) {
                ImGui_ImplWin32_Shutdown();
                win32BackendInit_ = false;
            }
            ctxScope.ClearIfMatches(imguiCtx_);
            ImGui::DestroyContext(imguiCtx_);
            imguiCtx_ = nullptr;
        }
        srvHeap_.Reset();
        device_.Reset();
        hwnd_ = nullptr;
        targetHwnd_ = nullptr;
        initRtvFormat_ = DXGI_FORMAT_UNKNOWN;
        initialized_ = false;
        initFailed_ = false;
        prevPanelOpenRendered_ = false;
        panelOpen_.store(false, std::memory_order_release);
    } catch (...) {
    }
}

void F1ControlPanel::DetachResourcesOnAbandon() noexcept
{
    try {
        DetachWindowHook();
        ScopedPanelLock lock(this, mutex_);
        if (!lock.OwnsLock()) {
            return;
        }
        ResetSidecarGpuResources(this, true, true);
        if (imguiCtx_) {
            ScopedImGuiContext ctxScope(imguiCtx_);
            if (dx12BackendInit_) {
                ImGui_ImplDX12_DetachResourcesOnAbandon();
                ImGui_ImplDX12_Shutdown();
                dx12BackendInit_ = false;
            }
            if (win32BackendInit_) {
                ImGui_ImplWin32_Shutdown();
                win32BackendInit_ = false;
            }
            ctxScope.ClearIfMatches(imguiCtx_);
            ImGui::DestroyContext(imguiCtx_);
            imguiCtx_ = nullptr;
        }
        (void)srvHeap_.Detach();
        (void)device_.Detach();
        hwnd_ = nullptr;
        targetHwnd_ = nullptr;
        initRtvFormat_ = DXGI_FORMAT_UNKNOWN;
        initialized_ = false;
        initFailed_ = false;
        prevPanelOpenRendered_ = false;
        panelOpen_.store(false, std::memory_order_release);
    } catch (...) {
    }
}

bool F1ControlPanel::OnWindowMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept
{
    OnWindowMessageGuard reentrancyGuard;
    if (!reentrancyGuard.entered) {
        return false;
    }

    try {
    // Fast F1 edge detection via Win32 message stream.
    if ((msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && wParam == VK_F1) {
        const bool isRepeat = (static_cast<uint64_t>(lParam) & (1ULL << 30u)) != 0u;
        if (!isRepeat) {
            ScopedPanelLock lock(this, mutex_);
            if (!lock.OwnsLock()) {
                return true;
            }
            const uint64_t nowMs = ::GetTickCount64();
            if (nowMs - lastF1ToggleTickMs_ >= 120u) {
                const bool nextOpen = !panelOpen_.load(std::memory_order_acquire);
                panelOpen_.store(nextOpen, std::memory_order_release);
                lastF1ToggleTickMs_ = nowMs;
                f1PrevDown_ = true;
                if (nextOpen) {
                    RefreshLiveStatusLocked(true);
                }
            }
        }
        return true;
    }

    if (!panelOpen_.load(std::memory_order_acquire)) {
        return false;
    }

    ScopedPanelLock lock(this, mutex_);
    if (!lock.OwnsLock()) {
        return false;
    }
    if (!panelOpen_.load(std::memory_order_acquire) || !imguiCtx_) {
        return false;
    }

    if ((msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && wParam == VK_ESCAPE) {
        const bool isRepeat = (static_cast<uint64_t>(lParam) & (1ULL << 30u)) != 0u;
        if (!isRepeat) {
            panelOpen_.store(false, std::memory_order_release);
            escPrevDown_ = true;
        }
        return true;
    }

    const bool isMouseMsg =
        (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) ||
        msg == WM_SETCURSOR ||
        msg == WM_MOUSELEAVE;
    const bool isKeyMsg =
        (msg >= WM_KEYFIRST && msg <= WM_KEYLAST) ||
        msg == WM_CHAR ||
        msg == WM_SYSCHAR;
    if (isMouseMsg || isKeyMsg) {
        lastWndProcInputTickMs_ = ::GetTickCount64();
    }

    ScopedImGuiContext ctxScope(imguiCtx_);
    if (win32BackendInit_) {
        UINT swapW = 0u;
        UINT swapH = 0u;
        {
            ScopedSrwShared sidecarLock(g_f1SidecarLock);
            for (const auto& entry : g_f1Sidecars) {
                if (entry.owner == this) {
                    swapW = entry.lastSwapchainWidth;
                    swapH = entry.lastSwapchainHeight;
                    break;
                }
            }
        }
        if (swapW == 0u || swapH == 0u) {
            const ImGuiIO& curIo = ImGui::GetIO();
            if (curIo.DisplaySize.x > 0.0f && curIo.DisplaySize.y > 0.0f) {
                swapW = static_cast<UINT>(curIo.DisplaySize.x);
                swapH = static_cast<UINT>(curIo.DisplaySize.y);
            }
        }

        if (msg == WM_MOUSEMOVE) {
            float fx = static_cast<float>(static_cast<short>(LOWORD(lParam)));
            float fy = static_cast<float>(static_cast<short>(HIWORD(lParam)));
            const bool scaled = ScaleClientPointToSwapchain(hwnd, fx, fy, swapW, swapH);
            LPARAM forwardedLParam = lParam;
            if (scaled) {
                const int sx = std::clamp(static_cast<int>(std::lround(fx)), -32768, 32767);
                const int sy = std::clamp(static_cast<int>(std::lround(fy)), -32768, 32767);
                forwardedLParam = MAKELPARAM(
                    static_cast<WORD>(static_cast<short>(sx)),
                    static_cast<WORD>(static_cast<short>(sy)));
            }
            (void)ImGui_ImplWin32_WndProcHandler(hwnd, msg, wParam, forwardedLParam);
            if (scaled) {
                ImGui::GetIO().AddMousePosEvent(fx, fy);
            }
        } else if (msg == WM_NCMOUSEMOVE) {
            (void)ImGui_ImplWin32_WndProcHandler(hwnd, msg, wParam, lParam);
            POINT pt{
                static_cast<LONG>(static_cast<short>(LOWORD(lParam))),
                static_cast<LONG>(static_cast<short>(HIWORD(lParam)))
            };
            if (::ScreenToClient(hwnd, &pt)) {
                float fx = static_cast<float>(pt.x);
                float fy = static_cast<float>(pt.y);
                if (ScaleClientPointToSwapchain(hwnd, fx, fy, swapW, swapH)) {
                    ImGui::GetIO().AddMousePosEvent(fx, fy);
                }
            }
        } else {
            (void)ImGui_ImplWin32_WndProcHandler(hwnd, msg, wParam, lParam);
        }
    }

    const ImGuiIO& io = ImGui::GetIO();
    if (isMouseMsg && io.WantCaptureMouse) {
        return true;
    }
    if (isKeyMsg && io.WantCaptureKeyboard) {
        return true;
    }
    return false;
    } catch (...) {
        return false;
    }
}

bool F1ControlPanel::IsPanelOpen() const noexcept
{
    return panelOpen_.load(std::memory_order_acquire);
}

void F1ControlPanel::SetPanelOpen(bool open) noexcept
{
    try {
        ScopedPanelLock lock(this, mutex_);
        if (!lock.OwnsLock()) {
            panelOpen_.store(open, std::memory_order_release);
            return;
        }
        panelOpen_.store(open, std::memory_order_release);
        lastF1ToggleTickMs_ = ::GetTickCount64();
        if (open) {
            RefreshLiveStatusLocked(true);
        }
    } catch (...) {
    }
}

bool F1ControlPanel::IsInitialized() const noexcept
{
    try {
        ScopedPanelLock lock(this, mutex_);
        if (!lock.OwnsLock()) {
            return initialized_;
        }
        return initialized_;
    } catch (...) {
        return false;
    }
}

RuntimeConfig F1ControlPanel::GetCurrentConfig() const noexcept
{
    try {
        ScopedPanelLock lock(this, mutex_);
        if (!lock.OwnsLock()) {
            return config_;
        }
        return config_;
    } catch (...) {
        return RuntimeConfig{};
    }
}

void F1ControlPanel::PollHotkeysLocked() noexcept
{
    const HWND focusHwnd = targetHwnd_ ? targetHwnd_ : hwnd_;
    const bool foreground = IsProcessWindowForeground(focusHwnd);
    const bool f1Down = foreground && ((::GetAsyncKeyState(VK_F1) & 0x8000) != 0);
    if (f1Down && !f1PrevDown_) {
        const uint64_t nowMs = ::GetTickCount64();
        if (nowMs - lastF1ToggleTickMs_ >= 180u) {
            const bool nextOpen = !panelOpen_.load(std::memory_order_acquire);
            panelOpen_.store(nextOpen, std::memory_order_release);
            lastF1ToggleTickMs_ = nowMs;
            if (nextOpen) {
                RefreshLiveStatusLocked(true);
            }
        }
    }
    f1PrevDown_ = f1Down;

    if (panelOpen_.load(std::memory_order_acquire)) {
        const bool escDown = foreground && ((::GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0);
        if (escDown && !escPrevDown_) {
            panelOpen_.store(false, std::memory_order_release);
        }
        escPrevDown_ = escDown;
    } else {
        escPrevDown_ = false;
    }
}

void F1ControlPanel::PollFallbackInputLocked(UINT width, UINT height) noexcept
{
    if (!imguiCtx_) {
        return;
    }
    const uint64_t nowMs = ::GetTickCount64();
    const bool wndProcRecent = win32BackendInit_ && lastWndProcInputTickMs_ != 0u &&
        (nowMs - lastWndProcInputTickMs_) < 1000u;

    ImGuiIO& io = ImGui::GetIO();
    HWND targetHwnd = hwnd_ ? hwnd_ : (targetHwnd_ ? targetHwnd_ : ::GetForegroundWindow());
    const bool foreground = IsProcessWindowForeground(targetHwnd);

    if (win32BackendInit_) {
        // ImGui_ImplWin32_NewFrame() emits unscaled client-rect coordinates when
        // MouseTrackedArea == 0 or window client rect differs from swapchain size.
        // Scale cursor coordinates into swapchain space whenever they differ.
        if (foreground && targetHwnd) {
            RECT rc{};
            if (::GetClientRect(targetHwnd, &rc)) {
                const int cw = rc.right - rc.left;
                const int ch = rc.bottom - rc.top;
                if (cw > 0 && ch > 0 &&
                    (static_cast<UINT>(cw) != width || static_cast<UINT>(ch) != height)) {
                    POINT pt{};
                    if (::GetCursorPos(&pt) && ::ScreenToClient(targetHwnd, &pt)) {
                        const bool insideClient = (pt.x >= 0 && pt.x < cw && pt.y >= 0 && pt.y < ch);
                        if (insideClient || ::GetCapture() == targetHwnd) {
                            const float mx = static_cast<float>(pt.x) *
                                (static_cast<float>(width) / static_cast<float>(cw));
                            const float my = static_cast<float>(pt.y) *
                                (static_cast<float>(height) / static_cast<float>(ch));
                            io.AddMousePosEvent(mx, my);
                        }
                    }
                }
            }
        }
        if (wndProcRecent) {
            return;
        }
    }

    if (!foreground) {
        for (int b = 0; b < 3; ++b) {
            if (prevMouseButtons_[b]) {
                io.AddMouseButtonEvent(b, false);
                prevMouseButtons_[b] = false;
            }
        }
        return;
    }

    POINT pt{};
    if (targetHwnd && ::GetCursorPos(&pt) && ::ScreenToClient(targetHwnd, &pt)) {
        RECT rc{};
        float mx = static_cast<float>(pt.x);
        float my = static_cast<float>(pt.y);
        if (::GetClientRect(targetHwnd, &rc)) {
            const int cw = rc.right - rc.left;
            const int ch = rc.bottom - rc.top;
            if (cw > 0 && ch > 0 && (static_cast<UINT>(cw) != width || static_cast<UINT>(ch) != height)) {
                mx = mx * (static_cast<float>(width) / static_cast<float>(cw));
                my = my * (static_cast<float>(height) / static_cast<float>(ch));
            }
        }
        io.AddMousePosEvent(mx, my);
    }

    static constexpr int kVks[3]{VK_LBUTTON, VK_RBUTTON, VK_MBUTTON};
    for (int b = 0; b < 3; ++b) {
        const bool down = (::GetAsyncKeyState(kVks[b]) & 0x8000) != 0;
        if (down != prevMouseButtons_[b]) {
            io.AddMouseButtonEvent(b, down);
            prevMouseButtons_[b] = down;
        }
    }
}

void F1ControlPanel::RefreshLiveStatusLocked(bool force) noexcept
{
    try {
        const uint64_t nowMs = ::GetTickCount64();
        if (!force && lastFsrQueryTickMs_ != 0u && (nowMs - lastFsrQueryTickMs_) < 250u) {
            return;
        }
        lastFsrQueryTickMs_ = nowMs;

        ffx_xbox::FfxQueryDescPcCompatStatus queried{};
        if (ffx_xbox::QueryFsrXboxStatus(queried)) {
            queried.lastFailStage[sizeof(queried.lastFailStage) - 1u] = '\0';
            queried.providerName[sizeof(queried.providerName) - 1u] = '\0';
            queried.dllPath[sizeof(queried.dllPath) - 1u] = '\0';
            queried.configPath[sizeof(queried.configPath) - 1u] = '\0';
            fsrStatus_ = queried;
            fsrStatusValid_ = true;
            if (!fsrSharpnessInitialized_) {
                if (queried.sharpnessOverride >= 0.0f && queried.sharpnessOverride <= 1.0f) {
                    fsrSharpnessOverrideEnabled_ = true;
                    fsrSharpnessValue_ = queried.sharpnessOverride;
                } else {
                    fsrSharpnessOverrideEnabled_ = false;
                    fsrSharpnessValue_ = 0.5f;
                }
                fsrSharpnessInitialized_ = true;
            }
        } else {
            fsrStatusValid_ = false;
        }
    } catch (...) {
        fsrStatusValid_ = false;
    }
}

void F1ControlPanel::RefreshProcessMemoryLocked(const F1PanelFrameData& data) noexcept
{
    if (data.processWorkingSetBytes != 0u || data.processCommitBytes != 0u) {
        cachedWorkingSetBytes_ = data.processWorkingSetBytes;
        cachedCommitBytes_ = data.processCommitBytes;
        return;
    }
    const uint64_t nowMs = ::GetTickCount64();
    if (lastProcMemQueryTickMs_ != 0u && (nowMs - lastProcMemQueryTickMs_) < 250u) {
        return;
    }
    lastProcMemQueryTickMs_ = nowMs;

    const auto fn = ResolveGetProcessMemoryInfo();
    if (!fn) {
        return;
    }
    PcCompatProcessMemoryCountersEx pmc{};
    pmc.cb = static_cast<DWORD>(sizeof(pmc));
    if (fn(::GetCurrentProcess(), &pmc, pmc.cb)) {
        cachedWorkingSetBytes_ = static_cast<uint64_t>(pmc.WorkingSetSize);
        cachedCommitBytes_ = static_cast<uint64_t>(
            pmc.PrivateUsage != 0u ? pmc.PrivateUsage : pmc.PagefileUsage);
    }
}

void F1ControlPanel::PushFrameTimingSampleLocked(double frameMs) noexcept
{
    if (!(frameMs > 0.0) || !std::isfinite(frameMs)) {
        return;
    }
    const float clamped = static_cast<float>(std::clamp(frameMs, 0.05, 500.0));
    frameTimeRing_[frameTimeHead_] = clamped;
    frameTimeHead_ = (frameTimeHead_ + 1u) % kFrameHistoryCapacity;
    if (frameTimeCount_ < kFrameHistoryCapacity) {
        ++frameTimeCount_;
    }
}

void F1ControlPanel::ComputeFrameTimeStatsLocked(
    float& outMedianMs, float& outP95Ms, float& outMaxMs) const noexcept
{
    outMedianMs = 0.0f;
    outP95Ms = 0.0f;
    outMaxMs = 0.0f;
    if (frameTimeCount_ == 0u) {
        return;
    }
    std::array<float, kFrameHistoryCapacity> sorted{};
    for (UINT i = 0u; i < frameTimeCount_; ++i) {
        sorted[i] = frameTimeRing_[i];
    }
    std::sort(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(frameTimeCount_));
    const UINT mid = frameTimeCount_ / 2u;
    outMedianMs = (frameTimeCount_ % 2u == 1u)
        ? sorted[mid]
        : 0.5f * (sorted[mid - 1u] + sorted[mid]);
    const UINT p95Idx = std::min(
        frameTimeCount_ - 1u,
        static_cast<UINT>(static_cast<double>(frameTimeCount_ - 1u) * 0.95));
    outP95Ms = sorted[p95Idx];
    outMaxMs = sorted[frameTimeCount_ - 1u];
}

void F1ControlPanel::ApplyLiveUpscalerLocked(const F1PanelFrameData& data,
                                             bool updateMode,
                                             bool updateSharpness,
                                             bool resetHistory) noexcept
{
    try {
        const float effectiveSharpness = fsrSharpnessOverrideEnabled_
            ? std::clamp(fsrSharpnessValue_, 0.0f, 1.0f)
            : -1.0f;

        ffx_xbox::FfxConfigureDescPcCompatControl ctrl{};
        uint32_t mask = 0u;
        if (updateMode) {
            mask |= ffx_xbox::kFsrControlUpdateMode | ffx_xbox::kFsrControlUpdatePersistConfig;
            if (config_.upscalerMode == UpscalerMode::FSR) {
                ctrl.mode = static_cast<uint32_t>(ffx_xbox::FsrControlMode::Fsr);
            } else {
                // Both Off and DLSS disengage the FSR shim so it never fights DLSS.
                ctrl.mode = static_cast<uint32_t>(ffx_xbox::FsrControlMode::Off);
            }
        }
        if (updateSharpness) {
            mask |= ffx_xbox::kFsrControlUpdateSharpness | ffx_xbox::kFsrControlUpdatePersistConfig;
            ctrl.sharpnessOverride = effectiveSharpness;
        }
        if (resetHistory) {
            mask |= ffx_xbox::kFsrControlUpdateResetHistory;
            ctrl.resetHistory = 1u;
        }
        ctrl.updateMask = mask;
        if (mask != 0u) {
            try {
                (void)ffx_xbox::ApplyFsrXboxControl(ctrl);
            } catch (...) {
            }
        }

        if (updateMode) {
            try {
                lastSaveOk_ = UpdateRuntimeConfig(config_, true);
            } catch (...) {
                lastSaveOk_ = false;
            }
            lastSaveTickMs_ = ::GetTickCount64();
        }

        if (data.onUpscalerChange) {
            try {
                data.onUpscalerChange(
                    config_.upscalerMode,
                    effectiveSharpness,
                    resetHistory,
                    data.onUpscalerChangeUserData);
            } catch (...) {
            }
        }

        RefreshLiveStatusLocked(true);
    } catch (...) {
    }
}

void F1ControlPanel::ApplyPanelStyleLocked() noexcept
{
    ImGui::GetStyle() = ImGuiStyle();
    ImGui::StyleColorsDark();
    ImGuiStyle& st = ImGui::GetStyle();
    st.WindowRounding = 6.0f;
    st.ChildRounding = 4.0f;
    st.FrameRounding = 4.0f;
    st.GrabRounding = 4.0f;
    st.ScrollbarRounding = 4.0f;
    st.WindowBorderSize = 1.0f;
    st.FrameBorderSize = 0.0f;
    st.WindowPadding = ImVec2(10.0f, 8.0f);
    st.FramePadding = ImVec2(6.0f, 3.5f);
    st.ItemSpacing = ImVec2(8.0f, 5.0f);

    ImVec4* c = st.Colors;
    c[ImGuiCol_WindowBg]        = ImVec4(0.06f, 0.07f, 0.10f, 0.90f);
    c[ImGuiCol_Border]          = ImVec4(0.24f, 0.62f, 0.80f, 0.45f);
    c[ImGuiCol_TitleBg]         = ImVec4(0.08f, 0.10f, 0.14f, 0.95f);
    c[ImGuiCol_TitleBgActive]   = ImVec4(0.09f, 0.16f, 0.23f, 0.98f);
    c[ImGuiCol_FrameBg]         = ImVec4(0.12f, 0.15f, 0.21f, 0.85f);
    c[ImGuiCol_FrameBgHovered]  = ImVec4(0.17f, 0.24f, 0.34f, 0.95f);
    c[ImGuiCol_FrameBgActive]   = ImVec4(0.20f, 0.31f, 0.45f, 1.00f);
    c[ImGuiCol_CheckMark]       = ImVec4(0.29f, 0.87f, 0.98f, 1.00f);
    c[ImGuiCol_SliderGrab]      = ImVec4(0.24f, 0.76f, 0.92f, 0.95f);
    c[ImGuiCol_SliderGrabActive]= ImVec4(0.36f, 0.90f, 1.00f, 1.00f);
    c[ImGuiCol_Button]          = ImVec4(0.14f, 0.23f, 0.33f, 0.90f);
    c[ImGuiCol_ButtonHovered]   = ImVec4(0.19f, 0.35f, 0.50f, 0.98f);
    c[ImGuiCol_ButtonActive]    = ImVec4(0.24f, 0.46f, 0.65f, 1.00f);
    c[ImGuiCol_Header]          = ImVec4(0.14f, 0.25f, 0.36f, 0.80f);
    c[ImGuiCol_HeaderHovered]   = ImVec4(0.19f, 0.36f, 0.52f, 0.90f);
    c[ImGuiCol_PlotLines]       = ImVec4(0.29f, 0.87f, 0.98f, 1.00f);
    c[ImGuiCol_Separator]       = ImVec4(0.24f, 0.42f, 0.55f, 0.45f);
}

void F1ControlPanel::DrawCompactOverlayLocked(UINT width, UINT height,
                                              const F1PanelFrameData& data) noexcept
{
    if (!config_.overlayEnabled) {
        return;
    }

    bool windowBegan = false;
    try {
        const float uiScale = ComputeOverlayUiScale(width, height);
        ImGui::SetNextWindowPos(ImVec2(14.0f * uiScale, 14.0f * uiScale), ImGuiCond_Always);
        ImGui::SetNextWindowBgAlpha(0.78f);
        constexpr ImGuiWindowFlags kHudFlags =
            ImGuiWindowFlags_NoDecoration |
            ImGuiWindowFlags_AlwaysAutoResize |
            ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoFocusOnAppearing |
            ImGuiWindowFlags_NoNav |
            ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoInputs;

        windowBegan = true;
        if (!ImGui::Begin("##pc_compat_telemetry_hud", nullptr, kHudFlags)) {
            ImGui::End();
            return;
        }

        bool hasAnyRow = false;

        // Console profile badge + scene tag.
        if (config_.overlayShowConsoleProfile) {
            const ConsoleHardwareSpecs specs = GetActiveConsoleHardwareSpecs();
            const bool isXss = (specs.profile == ConsoleProfile::XSS);
            const ImVec4 badgeBg = isXss
                ? ImVec4(0.36f, 0.24f, 0.08f, 0.92f)
                : ImVec4(0.08f, 0.27f, 0.36f, 0.92f);
            const ImVec4 badgeFg = isXss
                ? ImVec4(1.00f, 0.82f, 0.40f, 1.00f)
                : ImVec4(0.45f, 0.94f, 1.00f, 1.00f);
            DrawReadOnlyBadge(specs.profileName, badgeBg, badgeFg, uiScale);
            ImGui::SameLine(0.0f, 6.0f * uiScale);
            ImGui::TextColored(
                data.is3d ? ImVec4(0.42f, 0.94f, 1.00f, 1.00f) : ImVec4(1.00f, 0.86f, 0.42f, 1.00f),
                "%s",
                data.is3d ? "[3D]" : "[UI]");
        ImGui::SameLine(0.0f, 8.0f * uiScale);
        ImGui::TextDisabled("F1: Panel");
        hasAnyRow = true;
    }

    // FPS, median/P95 frame time, and rolling frame-time sparkline.
    if (config_.overlayShowPerfGraph) {
        float medMs = 0.0f;
        float p95Ms = 0.0f;
        float maxMs = 0.0f;
        ComputeFrameTimeStatsLocked(medMs, p95Ms, maxMs);

        const double fpsVal = (data.fps > 0.0)
            ? data.fps
            : ((data.frameMs > 0.0) ? (1000.0 / data.frameMs) : 0.0);
        const double curMs = (data.frameMs > 0.0)
            ? data.frameMs
            : ((fpsVal > 0.0) ? (1000.0 / fpsVal) : 0.0);

        ImGui::Text("FPS: %5.1f  |  %5.1f ms  (Med %.1f / P95 %.1f)",
                    fpsVal, curMs, medMs, p95Ms);

        if (frameTimeCount_ > 1u) {
            std::array<float, kFrameHistoryCapacity> ordered{};
            const UINT start = (frameTimeCount_ == kFrameHistoryCapacity) ? frameTimeHead_ : 0u;
            for (UINT i = 0u; i < frameTimeCount_; ++i) {
                ordered[i] = frameTimeRing_[(start + i) % kFrameHistoryCapacity];
            }
            const float scaleMax = std::max(33.4f, std::min(250.0f, p95Ms * 1.25f));
            ImGui::PlotLines(
                "##frametime_graph",
                ordered.data(),
                static_cast<int>(frameTimeCount_),
                0,
                nullptr,
                0.0f,
                scaleMax,
                ImVec2(280.0f * uiScale, 36.0f * uiScale));
        }
        hasAnyRow = true;
    }

    // CPU / GPU ms and GPU utilization.
    if (config_.overlayShowCpuGpu) {
        char cpuBuf[32] = "N/A";
        char gpuBuf[48] = "N/A";
        if (data.cpuMs > 0.0) {
            std::snprintf(cpuBuf, sizeof(cpuBuf), "%.1f ms", data.cpuMs);
        }
        if (data.gpuMs > 0.0 && data.gpuBusyPct >= 0.0) {
            const double pct = std::clamp(data.gpuBusyPct, 0.0, 100.0);
            std::snprintf(gpuBuf, sizeof(gpuBuf), "%.1f ms (%.0f%%)", data.gpuMs, pct);
        } else if (data.gpuMs > 0.0) {
            std::snprintf(gpuBuf, sizeof(gpuBuf), "%.1f ms", data.gpuMs);
        } else if (data.gpuBusyPct >= 0.0) {
            const double pct = std::clamp(data.gpuBusyPct, 0.0, 100.0);
            std::snprintf(gpuBuf, sizeof(gpuBuf), "%.0f%% busy", pct);
        }
        ImGui::Text("CPU: %s  |  GPU: %s", cpuBuf, gpuBuf);
        hasAnyRow = true;
    }

    // Draw / Dispatch / Mesh counts.
    if (config_.overlayShowDraws) {
        if (data.gbufferDraws > 0u || data.uiDraws > 0u) {
            ImGui::Text("Draws: %u (GB:%u UI:%u)  |  Disp: %u  |  Mesh: %u",
                        data.drawCount, data.gbufferDraws, data.uiDraws,
                        data.dispatchCount, data.meshDispatchCount);
        } else {
            ImGui::Text("Draws: %u  |  Disp: %u  |  Mesh: %u",
                        data.drawCount, data.dispatchCount, data.meshDispatchCount);
        }
        hasAnyRow = true;
    }

    // DXGI Local / Non-Local VRAM and ReBAR / GPU_UPLOAD usage.
    if (config_.overlayShowVram) {
        char locU[24]{}, locB[24]{}, nlU[24]{}, nlB[24]{};
        FormatBytesCompact(data.vramLocalUsageBytes, locU, sizeof(locU));
        FormatBytesCompact(data.vramLocalBudgetBytes, locB, sizeof(locB));
        FormatBytesCompact(data.vramNonLocalUsageBytes, nlU, sizeof(nlU));
        FormatBytesCompact(data.vramNonLocalBudgetBytes, nlB, sizeof(nlB));
        if (data.vramLocalBudgetBytes > 0u) {
            ImGui::Text("VRAM Local: %s / %s  |  Sys: %s / %s", locU, locB, nlU, nlB);
        } else {
            ImGui::Text("VRAM Local: %s  |  Sys: %s", locU, nlU);
        }
        char gpuUpload[24]{}, sysStaging[24]{};
        FormatBytesCompact(data.pooledGpuUploadBytes, gpuUpload, sizeof(gpuUpload));
        FormatBytesCompact(data.systemStagingBytes, sysStaging, sizeof(sysStaging));
        ImGui::Text("GPU_UPLOAD pools: %s  |  System staging: %s", gpuUpload, sysStaging);
        hasAnyRow = true;
    }

    // Process Working Set / Commit memory.
    if (config_.overlayShowProcessMem) {
        char wsBuf[24]{}, cmBuf[24]{};
        FormatBytesCompact(cachedWorkingSetBytes_, wsBuf, sizeof(wsBuf));
        FormatBytesCompact(cachedCommitBytes_, cmBuf, sizeof(cmBuf));
        ImGui::Text("Proc Mem: WS %s  |  Commit %s", wsBuf, cmBuf);
        hasAnyRow = true;
    }

    // UMA buffer / texture sync and cache hit rate.
    if (config_.overlayShowUmaStats) {
        char bufSz[24]{}, texSz[24]{};
        FormatBytesCompact(data.umaBufferSyncBytes, bufSz, sizeof(bufSz));
        FormatBytesCompact(data.umaTextureSyncBytes, texSz, sizeof(texSz));
        const uint64_t totalLookups = data.umaCacheHits + data.umaCacheMisses;
        const double hitPct = (totalLookups > 0u)
            ? (100.0 * static_cast<double>(data.umaCacheHits) / static_cast<double>(totalLookups))
            : 0.0;
        ImGui::Text("UMA: Buf %llu (%s)  Tex %llu (%s)  |  Hit %.1f%%",
                    static_cast<unsigned long long>(data.umaBufferSyncCount), bufSz,
                    static_cast<unsigned long long>(data.umaTextureSyncCount), texSz,
                    hitPct);
        hasAnyRow = true;
    }

    // Upscaler provider and render -> output resolution.
    if (config_.overlayShowUpscaler) {
        const uint32_t renW = (fsrStatusValid_ && fsrStatus_.renderWidth > 0u)
            ? fsrStatus_.renderWidth
            : (data.renderWidth > 0u ? data.renderWidth : width);
        const uint32_t renH = (fsrStatusValid_ && fsrStatus_.renderHeight > 0u)
            ? fsrStatus_.renderHeight
            : (data.renderHeight > 0u ? data.renderHeight : height);
        const uint32_t outW = (fsrStatusValid_ && fsrStatus_.displayWidth > 0u)
            ? fsrStatus_.displayWidth
            : (data.outputWidth > 0u ? data.outputWidth : width);
        const uint32_t outH = (fsrStatusValid_ && fsrStatus_.displayHeight > 0u)
            ? fsrStatus_.displayHeight
            : (data.outputHeight > 0u ? data.outputHeight : height);

        const char* provider = "Native / Off";
        if (data.activeUpscalerOverride && data.activeUpscalerOverride[0] != '\0') {
            provider = data.activeUpscalerOverride;
        } else if (config_.upscalerMode == UpscalerMode::DLSS) {
            provider = (data.dlssProviderName && data.dlssProviderName[0] != '\0')
                ? data.dlssProviderName
                : (data.dlssAvailable ? "NVIDIA DLSS" : "DLSS (Unavailable)");
        } else if (config_.upscalerMode == UpscalerMode::FSR) {
            provider = (fsrStatusValid_ && fsrStatus_.providerName[0] != '\0')
                ? fsrStatus_.providerName
                : "AMD FSR";
        }
        ImGui::Text("Upscaler: %s [%s]  %ux%u -> %ux%u",
                    UpscalerModeToString(config_.upscalerMode),
                    provider, renW, renH, outW, outH);
        hasAnyRow = true;
    }

    if (!hasAnyRow) {
        ImGui::TextDisabled("Telemetry HUD active (press F1 to select metrics)");
    }

        ImGui::End();
        windowBegan = false;
    } catch (...) {
        if (windowBegan) {
            try {
                ImGui::End();
            } catch (...) {
            }
        }
    }
}

void F1ControlPanel::DrawControlPanelLocked(UINT width, UINT height,
                                            const F1PanelFrameData& data) noexcept
{
    if (!panelOpen_.load(std::memory_order_acquire)) {
        return;
    }

    bool windowBegan = false;
    bool keepOpen = true;
    try {
        const float uiScale = ComputeOverlayUiScale(width, height);
        const float marginX = 18.0f * uiScale;
        const float maxAvailW = std::max(300.0f, static_cast<float>(width) - marginX * 2.0f);
        const float panelW = std::min(540.0f * uiScale, maxAvailW);
        const float maxAvailH = std::max(240.0f, static_cast<float>(height) - 32.0f);
        const float initX = std::max(marginX, static_cast<float>(width) - panelW - marginX);
        const float initY = std::min(24.0f * uiScale, std::max(8.0f * uiScale, static_cast<float>(height) * 0.04f));

        // Lock width to panelW while allowing auto-sized height up to maxAvailH so long
        // status strings wrap cleanly instead of pushing the right column off-screen.
        ImGui::SetNextWindowPos(ImVec2(initX, initY), ImGuiCond_Appearing);
        ImGui::SetNextWindowSizeConstraints(ImVec2(panelW, 0.0f), ImVec2(panelW, maxAvailH));

        constexpr ImGuiWindowFlags kPanelFlags =
            ImGuiWindowFlags_AlwaysAutoResize |
            ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoCollapse;

        windowBegan = true;
        if (!ImGui::Begin("PC Compat Runtime Control [F1]", &keepOpen, kPanelFlags)) {
            ImGui::End();
            windowBegan = false;
            if (!keepOpen) {
                panelOpen_.store(false, std::memory_order_release);
            }
            return;
        }

        // -------------------------------------------------------------------------
        // Read-only boot-locked status badges (configured via Launcher / INI)
        // -------------------------------------------------------------------------
        {
            const ConsoleHardwareSpecs specs = GetActiveConsoleHardwareSpecs();
            const bool isXss = (specs.profile == ConsoleProfile::XSS);
            char profileBadge[64]{};
            std::snprintf(profileBadge, sizeof(profileBadge), "%s (%s %.0f GiB)",
                          specs.profileName,
                          specs.codename,
                          static_cast<double>(specs.totalMemoryBytes) / (1024.0 * 1024.0 * 1024.0));
            const ImVec4 profBg = isXss
                ? ImVec4(0.35f, 0.23f, 0.07f, 0.90f)
                : ImVec4(0.08f, 0.26f, 0.36f, 0.90f);
            const ImVec4 profFg = isXss
                ? ImVec4(1.00f, 0.84f, 0.42f, 1.00f)
                : ImVec4(0.48f, 0.95f, 1.00f, 1.00f);
            DrawReadOnlyBadge(profileBadge, profBg, profFg, uiScale);

            ImGui::SameLine(0.0f, 6.0f * uiScale);
            char qualBadge[64]{};
            if (fsrStatusValid_ && fsrStatus_.attached != 0u) {
                FormatFsrQualityBadge(
                    static_cast<ffx_xbox::FsrQualityPreset>(fsrStatus_.bootQuality),
                    qualBadge, sizeof(qualBadge));
            } else {
                FormatConfigQualityBadge(config_.upscalerQuality, qualBadge, sizeof(qualBadge));
            }
            char fullQualBadge[80]{};
            std::snprintf(fullQualBadge, sizeof(fullQualBadge), "Quality: %s", qualBadge);
            DrawReadOnlyBadge(
                fullQualBadge,
                ImVec4(0.15f, 0.19f, 0.27f, 0.92f),
                ImVec4(0.84f, 0.90f, 0.98f, 1.00f),
                uiScale);

            DrawWrappedDisabledText("Boot-locked settings: edit via Launcher or pc_compat_settings.ini");
        }

        ImGui::Separator();

        // -------------------------------------------------------------------------
        // Live Upscaler Controls (Off / FSR / DLSS + Sharpness + Reset History)
        // -------------------------------------------------------------------------
        ImGui::TextColored(ImVec4(0.45f, 0.92f, 1.00f, 1.00f), "Live Upscaler");

        int modeInt = static_cast<int>(config_.upscalerMode);
        bool modeChanged = false;

        if (ImGui::RadioButton("Off##up_off", &modeInt, static_cast<int>(UpscalerMode::Off))) {
            modeChanged = true;
        }
        ImGui::SameLine();
        if (ImGui::RadioButton("FSR##up_fsr", &modeInt, static_cast<int>(UpscalerMode::FSR))) {
            modeChanged = true;
        }
        ImGui::SameLine();
        const bool dlssDisabled = !data.dlssAvailable;
        if (dlssDisabled) {
            ImGui::BeginDisabled(true);
        }
        if (ImGui::RadioButton("DLSS##up_dlss", &modeInt, static_cast<int>(UpscalerMode::DLSS))) {
            modeChanged = true;
        }
        if (dlssDisabled) {
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                const char* reason = (data.dlssUnavailableReason && data.dlssUnavailableReason[0] != '\0')
                    ? data.dlssUnavailableReason
                    : "DLSS unavailable (requires NVIDIA GPU + nvngx_dlss.dll)";
                ImGui::SetTooltip("%s", reason);
            }
            ImGui::SameLine();
            ImGui::TextDisabled("(N/A)");
        }

        if (modeChanged) {
            config_.upscalerMode = static_cast<UpscalerMode>(modeInt);
            ApplyLiveUpscalerLocked(data, true, false, false);
        }

        // Live FSR sharpness override slider.
        bool sharpnessChanged = false;
        if (ImGui::Checkbox("Override FSR Sharpness", &fsrSharpnessOverrideEnabled_)) {
            sharpnessChanged = true;
        }
        const bool sharpnessDisabled = !fsrSharpnessOverrideEnabled_;
        if (sharpnessDisabled) {
            ImGui::BeginDisabled(true);
        }
        ImGui::SetNextItemWidth(220.0f * uiScale);
        if (ImGui::SliderFloat("Sharpness##fsr_sharp", &fsrSharpnessValue_, 0.0f, 1.0f, "%.2f")) {
            sharpnessChanged = true;
        }
        if (sharpnessDisabled) {
            ImGui::EndDisabled();
        }
        if (sharpnessChanged) {
            ApplyLiveUpscalerLocked(data, false, true, false);
        }

        if (ImGui::Button("Reset Temporal History")) {
            ApplyLiveUpscalerLocked(data, false, false, true);
        }
        if (fsrStatusValid_ && fsrStatus_.attached != 0u) {
            DrawWrappedDisabledText(
                "FSR: %s (%ux%u -> %ux%u)",
                fsrStatus_.providerName[0] ? fsrStatus_.providerName : "attached",
                fsrStatus_.renderWidth, fsrStatus_.renderHeight,
                fsrStatus_.displayWidth, fsrStatus_.displayHeight);
            DrawWrappedDisabledText(
                "Dispatches  SDK:%llu  FB:%llu  Bypass:%llu  Fail:%llu",
                static_cast<unsigned long long>(fsrStatus_.dispatchSdkOk),
                static_cast<unsigned long long>(fsrStatus_.dispatchFallbackOk),
                static_cast<unsigned long long>(fsrStatus_.dispatchBypassOk),
                static_cast<unsigned long long>(fsrStatus_.dispatchFail));
        } else {
            DrawWrappedDisabledText("FSR loader: not attached");
        }

        if (data.dlssAvailable) {
            const char* dlssLabel = (data.dlssProviderName && data.dlssProviderName[0] != '\0')
                ? data.dlssProviderName
                : "NVIDIA DLSS";
            DrawWrappedDisabledText("DLSS: Ready (%s)", dlssLabel);
        } else if (data.dlssUnavailableReason && data.dlssUnavailableReason[0] != '\0') {
            DrawWrappedDisabledText("DLSS: %s", data.dlssUnavailableReason);
        }

        ImGui::Separator();

        // -------------------------------------------------------------------------
        // Telemetry Overlay Controls (real-time checkboxes, persisted to INI)
        // -------------------------------------------------------------------------
        ImGui::TextColored(ImVec4(0.45f, 0.92f, 1.00f, 1.00f), "Telemetry Overlay");

        bool cfgDirty = false;
        cfgDirty |= ImGui::Checkbox("Enable Telemetry HUD Overlay", &config_.overlayEnabled);

        const bool overlayChecksDisabled = !config_.overlayEnabled;
        if (overlayChecksDisabled) {
            ImGui::BeginDisabled(true);
        }
        if (ImGui::BeginTable("##overlay_checks", 2, ImGuiTableFlags_SizingStretchSame)) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            cfgDirty |= ImGui::Checkbox("FPS & Frame Graph", &config_.overlayShowPerfGraph);
            ImGui::TableSetColumnIndex(1);
            cfgDirty |= ImGui::Checkbox("CPU / GPU & Busy %", &config_.overlayShowCpuGpu);

            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            cfgDirty |= ImGui::Checkbox("Draw / Disp / Mesh", &config_.overlayShowDraws);
            ImGui::TableSetColumnIndex(1);
            cfgDirty |= ImGui::Checkbox("DXGI VRAM & ReBAR", &config_.overlayShowVram);

            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            cfgDirty |= ImGui::Checkbox("Process Memory", &config_.overlayShowProcessMem);
            ImGui::TableSetColumnIndex(1);
            cfgDirty |= ImGui::Checkbox("UMA Sync & Cache", &config_.overlayShowUmaStats);

            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            cfgDirty |= ImGui::Checkbox("Upscaler Status", &config_.overlayShowUpscaler);
            ImGui::TableSetColumnIndex(1);
            cfgDirty |= ImGui::Checkbox("Console Badge", &config_.overlayShowConsoleProfile);

            ImGui::EndTable();
        }
        if (overlayChecksDisabled) {
            ImGui::EndDisabled();
        }

        if (cfgDirty) {
            try {
                lastSaveOk_ = UpdateRuntimeConfig(config_, true);
            } catch (...) {
                lastSaveOk_ = false;
            }
            lastSaveTickMs_ = ::GetTickCount64();
        }

        // Compact footer status line.
        ImGui::Separator();
        const uint64_t nowMs = ::GetTickCount64();
        if (lastSaveTickMs_ != 0u && (nowMs - lastSaveTickMs_) < 3000u) {
            if (lastSaveOk_) {
                ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.60f, 1.00f), "Saved to pc_compat_settings.ini");
            } else {
                ImGui::TextColored(ImVec4(1.00f, 0.50f, 0.40f, 1.00f), "Config save failed");
            }
        } else {
            ImGui::TextDisabled("F1: Toggle Panel   |   ESC: Close");
        }

        ImGui::End();
        windowBegan = false;

        if (!keepOpen) {
            panelOpen_.store(false, std::memory_order_release);
        }
    } catch (...) {
        if (windowBegan) {
            try {
                ImGui::End();
            } catch (...) {
            }
        }
    }
}

HRESULT F1ControlPanel::Render(ID3D12Device* device,
                               ID3D12GraphicsCommandList* commands,
                               D3D12_CPU_DESCRIPTOR_HANDLE rtv,
                               UINT width,
                               UINT height,
                               DXGI_FORMAT rtvFormat,
                               UINT slotIndex,
                               const F1PanelFrameData& data) noexcept
{
    if (!device || !commands || width == 0u || height == 0u || rtv.ptr == 0u) {
        return E_INVALIDARG;
    }

    try {
    ScopedPanelLock lock(this, mutex_);
    if (!lock.OwnsLock()) {
        return S_OK;
    }

    EnsureConfigLoadedLocked();

    bool alreadyPolledHotkeys = false;
    {
        ScopedSrwExclusive sidecarLock(g_f1SidecarLock);
        if (F1PanelSidecar* sc = FindOrCreateSidecarLocked(this)) {
            alreadyPolledHotkeys = sc->hotkeysPolledForNextRender;
            sc->hotkeysPolledForNextRender = false;
            sc->lastSwapchainWidth = width;
            sc->lastSwapchainHeight = height;
        }
    }
    if (!alreadyPolledHotkeys) {
        PollHotkeysLocked();
    }

    const bool isPanelOpen = panelOpen_.load(std::memory_order_acquire);
    const bool needOverlay = config_.overlayEnabled;

    // Strict zero-overhead early exit when both F1 panel and compact HUD are disabled:
    // zero GPU work, zero ImGui frame setup, zero vertex uploads, zero draw calls.
    if (!isPanelOpen && !needOverlay) {
        return S_OK;
    }

    const DXGI_FORMAT concreteFormat = NormalizeRtvFormat(rtvFormat);
    if (concreteFormat == DXGI_FORMAT_UNKNOWN) {
        return DXGI_ERROR_UNSUPPORTED;
    }

    const HWND desiredHwnd = (targetHwnd_ != nullptr && ::IsWindow(targetHwnd_))
        ? targetHwnd_
        : ((hwnd_ != nullptr && ::IsWindow(hwnd_)) ? hwnd_ : ::GetActiveWindow());
    const bool hwndChanged = (desiredHwnd != nullptr && desiredHwnd != hwnd_);
    if (!initialized_ || device_.Get() != device || hwndChanged) {
        if (initFailed_) {
            return E_FAIL;
        }
        const UINT frames = numFramesInFlight_ > 0u ? numFramesInFlight_ : kDefaultFramesInFlight;
        const HRESULT initHr = InitializeLocked(device, desiredHwnd, concreteFormat, frames);
        if (FAILED(initHr) || !initialized_) {
            return FAILED(initHr) ? initHr : E_FAIL;
        }
    }

    if (!imguiCtx_ || !dx12BackendInit_ || !srvHeap_) {
        return E_FAIL;
    }

    PushFrameTimingSampleLocked(data.frameMs);
    if (isPanelOpen || config_.overlayShowUpscaler) {
        RefreshLiveStatusLocked(false);
    }
    if (config_.overlayShowProcessMem) {
        RefreshProcessMemoryLocked(data);
    }

    ScopedImGuiContext ctxScope(imguiCtx_);
    ImGuiIO& io = ImGui::GetIO();
    io.MouseDrawCursor = isPanelOpen;

    if (prevPanelOpenRendered_ && !isPanelOpen) {
        io.ClearEventsQueue();
        io.ClearInputKeys();
        io.ClearInputMouse();
        prevMouseButtons_[0] = false;
        prevMouseButtons_[1] = false;
        prevMouseButtons_[2] = false;
    }
    prevPanelOpenRendered_ = isPanelOpen;

    if (win32BackendInit_ && isPanelOpen) {
        ImGui_ImplWin32_NewFrame();
        if (!(io.DeltaTime > 0.0f) || !std::isfinite(io.DeltaTime)) {
            io.DeltaTime = 1.0f / 60.0f;
        } else {
            io.DeltaTime = std::clamp(io.DeltaTime, 1.0e-4f, 0.25f);
        }
    } else {
        LARGE_INTEGER nowQpc{};
        float dt = 1.0f / 60.0f;
        if (qpcFrequency_ > 0u && ::QueryPerformanceCounter(&nowQpc)) {
            const uint64_t nowTicks = static_cast<uint64_t>(nowQpc.QuadPart);
            if (lastRenderQpc_ != 0u && nowTicks > lastRenderQpc_) {
                dt = static_cast<float>(
                    static_cast<double>(nowTicks - lastRenderQpc_) /
                    static_cast<double>(qpcFrequency_));
                dt = std::clamp(dt, 1.0e-4f, 0.25f);
            }
            lastRenderQpc_ = nowTicks;
        }
        io.DeltaTime = dt;
    }

    // Always match the exact render target dimensions so scaled windows align pixel-accurately.
    io.DisplaySize = ImVec2(static_cast<float>(width), static_cast<float>(height));
    io.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);

    const float uiScale = ComputeOverlayUiScale(width, height);
    float bakedFontPx = kOverlayDefaultBitmapPx;
    float prevAppliedScale = 0.0f;
    {
        ScopedSrwShared sidecarLock(g_f1SidecarLock);
        for (const auto& entry : g_f1Sidecars) {
            if (entry.owner == this) {
                bakedFontPx = entry.bakedFontPx;
                prevAppliedScale = entry.lastAppliedUiScale;
                break;
            }
        }
    }
    if (std::fabs(uiScale - prevAppliedScale) > 0.01f) {
        ApplyPanelStyleLocked();
        ImGui::GetStyle().ScaleAllSizes(uiScale);
        {
            ScopedSrwExclusive sidecarLock(g_f1SidecarLock);
            if (F1PanelSidecar* sc = FindOrCreateSidecarLocked(this)) {
                sc->lastAppliedUiScale = uiScale;
            }
        }
    }
    io.FontGlobalScale = (bakedFontPx > kOverlayDefaultBitmapPx + 1.0f)
        ? ((kOverlayBaseFontPx * uiScale) / bakedFontPx)
        : uiScale;

    if (isPanelOpen) {
        PollFallbackInputLocked(width, height);
    }

    ImGui_ImplDX12_NewFrame();
    ImGui::NewFrame();
    try {
        if (needOverlay) {
            DrawCompactOverlayLocked(width, height, data);
        }
        if (isPanelOpen) {
            DrawControlPanelLocked(width, height, data);
        }
        ImGui::Render();
    } catch (...) {
        try {
            ImGui::EndFrame();
        } catch (...) {
        }
        return E_FAIL;
    }
    ImDrawData* drawData = ImGui::GetDrawData();
    if (!drawData || drawData->TotalVtxCount <= 0 || drawData->TotalIdxCount <= 0) {
        return S_OK;
    }

    ID3D12DescriptorHeap* heaps[1]{srvHeap_.Get()};
    commands->OMSetRenderTargets(1u, &rtv, FALSE, nullptr);
    commands->SetDescriptorHeaps(1u, heaps);

    float outputMode = 0.0f;
    float sdrWhiteNits = 80.0f;
    QueryF1PanelOutputScaling(this, concreteFormat, outputMode, sdrWhiteNits);

    F1HdrPipelineBindContext hdrBindCtx{};
    ImDrawList* injectedList = nullptr;
    if (outputMode > 0.5f && drawData->CmdListsCount > 0 && drawData->CmdLists[0] != nullptr) {
        ID3D12RootSignature* hdrRootSig = nullptr;
        ID3D12PipelineState* hdrPso = nullptr;
        if (EnsureF1HdrPipelineForFormat(this, device, concreteFormat, &hdrRootSig, &hdrPso)) {
            const float L = drawData->DisplayPos.x;
            const float R = drawData->DisplayPos.x + drawData->DisplaySize.x;
            const float T = drawData->DisplayPos.y;
            const float B = drawData->DisplayPos.y + drawData->DisplaySize.y;
            const float mvp[4][4] = {
                {2.0f / (R - L), 0.0f, 0.0f, 0.0f},
                {0.0f, 2.0f / (T - B), 0.0f, 0.0f},
                {0.0f, 0.0f, 0.5f, 0.0f},
                {(R + L) / (L - R), (T + B) / (B - T), 0.5f, 1.0f},
            };
            hdrBindCtx.rootSig = hdrRootSig;
            hdrBindCtx.pso = hdrPso;
            std::memcpy(hdrBindCtx.mvp, mvp, sizeof(mvp));
            hdrBindCtx.hdrParams[0] = outputMode;
            hdrBindCtx.hdrParams[1] = sdrWhiteNits;
            hdrBindCtx.hdrParams[2] = 0.0f;
            hdrBindCtx.hdrParams[3] = 0.0f;

            injectedList = drawData->CmdLists[0];
            ImDrawCmd hdrCmd{};
            hdrCmd.UserCallback = &ApplyF1HdrOverlayPipelineCallback;
            hdrCmd.UserCallbackData = &hdrBindCtx;
            const int prevCount = injectedList->CmdBuffer.Size;
            injectedList->CmdBuffer.push_back(hdrCmd);
            if (prevCount > 0) {
                for (int idx = prevCount; idx > 0; --idx) {
                    injectedList->CmdBuffer.Data[idx] = injectedList->CmdBuffer.Data[idx - 1];
                }
                injectedList->CmdBuffer.Data[0] = hdrCmd;
            }
        }
    }

    ImGui_ImplDX12_RenderDrawDataEx(drawData, commands, slotIndex, concreteFormat);

    if (injectedList && injectedList->CmdBuffer.Size > 0 &&
        injectedList->CmdBuffer.Data[0].UserCallback == &ApplyF1HdrOverlayPipelineCallback) {
        const int remaining = injectedList->CmdBuffer.Size - 1;
        for (int idx = 0; idx < remaining; ++idx) {
            injectedList->CmdBuffer.Data[idx] = injectedList->CmdBuffer.Data[idx + 1];
        }
        injectedList->CmdBuffer.Size = remaining;
    }

    {
        ScopedSrwExclusive sidecarLock(g_f1SidecarLock);
        if (F1PanelSidecar* sc = FindOrCreateSidecarLocked(this)) {
            sc->hasRenderedAnyFrame = true;
        }
    }
    return S_OK;
    } catch (...) {
        return E_FAIL;
    }
}

} // namespace pc_compat
