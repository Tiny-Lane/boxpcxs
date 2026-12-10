#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <utility>

namespace pc_compat {

// Private COM GUIDs for unwrapping Scarlett wrapper COM objects (ScarlettDevice,
// ScarlettCommandList, ScarlettResource) into their underlying native PC D3D12
// COM interfaces across DLL boundaries (e.g., from amd_fidelityfx_loader_xbox.dll).
//
// Contract for d3d12_xs implementations:
//   - QueryInterface(kScarlettNativeDeviceUnwrapIid, out):
//       Returns AddRef'd native PC ID3D12Device* in *out.
//   - QueryInterface(kScarlettNativeCommandListUnwrapIid, out):
//       Returns AddRef'd native PC ID3D12GraphicsCommandList* in *out.
//   - QueryInterface(kScarlettNativeResourceUnwrapIid, out):
//       Materializes lazy resources via EnsureNative() and returns AddRef'd
//       native PC ID3D12Resource* in *out (or E_FAIL if materialization fails).
//   - QueryInterface(kScarlettExternalPassNotifierIid, out):
//       Returns AddRef'd IScarlettExternalPassNotifier* in *out.
//   - QueryInterface(kScarlettExternalPassResourceScopeIid, out):
//       Returns AddRef'd IScarlettExternalPassResourceScope* in *out so
//       external passes transition and restore only their active resources
//       strictly from d3d12_xs's true per-resource host state (C03).
//   - QueryInterface(kScarlettExternalRecordingLifetimeIid, out):
//       Returns AddRef'd IScarlettExternalRecordingLifetime* in *out.
//   - QueryInterface(kScarlettExternalPassContextIid, out):
//       Returns an AddRef'd context for accessing all four interfaces together.

// {7E3B9A14-2C81-4D5A-9E6F-4B1C8D2A3F01}
inline constexpr GUID kScarlettNativeDeviceUnwrapIid = {
    0x7E3B9A14u, 0x2C81u, 0x4D5Au,
    {0x9Eu, 0x6Fu, 0x4Bu, 0x1Cu, 0x8Du, 0x2Au, 0x3Fu, 0x01u},
};

// {7E3B9A14-2C81-4D5A-9E6F-4B1C8D2A3F02}
inline constexpr GUID kScarlettNativeCommandListUnwrapIid = {
    0x7E3B9A14u, 0x2C81u, 0x4D5Au,
    {0x9Eu, 0x6Fu, 0x4Bu, 0x1Cu, 0x8Du, 0x2Au, 0x3Fu, 0x02u},
};

// {7E3B9A14-2C81-4D5A-9E6F-4B1C8D2A3F03}
inline constexpr GUID kScarlettNativeResourceUnwrapIid = {
    0x7E3B9A14u, 0x2C81u, 0x4D5Au,
    {0x9Eu, 0x6Fu, 0x4Bu, 0x1Cu, 0x8Du, 0x2Au, 0x3Fu, 0x03u},
};

// {7E3B9A14-2C81-4D5A-9E6F-4B1C8D2A3F04}
inline constexpr GUID kScarlettExternalPassNotifierIid = {
    0x7E3B9A14u, 0x2C81u, 0x4D5Au,
    {0x9Eu, 0x6Fu, 0x4Bu, 0x1Cu, 0x8Du, 0x2Au, 0x3Fu, 0x04u},
};

// {7E3B9A14-2C81-4D5A-9E6F-4B1C8D2A3F05}
inline constexpr GUID kScarlettExternalPassResourceScopeIid = {
    0x7E3B9A14u, 0x2C81u, 0x4D5Au,
    {0x9Eu, 0x6Fu, 0x4Bu, 0x1Cu, 0x8Du, 0x2Au, 0x3Fu, 0x05u},
};

// {7E3B9A14-2C81-4D5A-9E6F-4B1C8D2A3F06}
inline constexpr GUID kScarlettExternalRecordingLifetimeIid = {
    0x7E3B9A14u, 0x2C81u, 0x4D5Au,
    {0x9Eu, 0x6Fu, 0x4Bu, 0x1Cu, 0x8Du, 0x2Au, 0x3Fu, 0x06u},
};

// {7E3B9A14-2C81-4D5A-9E6F-4B1C8D2A3F07}
inline constexpr GUID kScarlettExternalPassContextIid = {
    0x7E3B9A14u, 0x2C81u, 0x4D5Au,
    {0x9Eu, 0x6Fu, 0x4Bu, 0x1Cu, 0x8Du, 0x2Au, 0x3Fu, 0x07u},
};

// Read-only ID3D12Object private data on a Scarlett resource proxy. The
// underlying native allocation can have a different, typeless storage format.
inline constexpr GUID kScarlettOriginalResourceFormatGuid = {
    0x7E3B9A14u, 0x2C81u, 0x4D5Au,
    {0x9Eu, 0x6Fu, 0x4Bu, 0x1Cu, 0x8Du, 0x2Au, 0x3Fu, 0x08u},
};

// Optional notification interface queried from ScarlettCommandList via
// kScarlettExternalPassNotifierIid so d3d12_xs can flush deferred passes before
// an external native SDK (such as PC amd_fidelityfx_dx12.dll) records compute
// work onto the native command list, and invalidate cached native RS/PSO/heaps
// afterward.
struct __declspec(novtable) IScarlettExternalPassNotifier : public IUnknown {
    virtual void STDMETHODCALLTYPE OnBeforeExternalNativeCompute() noexcept = 0;
    virtual void STDMETHODCALLTYPE OnAfterExternalNativeCompute() noexcept = 0;
    // Returns TRUE if d3d12_xs maintains unwrapped native resources in
    // D3D12_RESOURCE_STATE_COMMON between passes, FALSE if the caller tracks
    // native D3D12 resource states directly.
    virtual BOOL STDMETHODCALLTYPE UsesCommonRestingResourceState() const noexcept = 0;
    // Zero output dimensions identify auxiliary reactive-mask output for capture only.
    // The final slot is kept for ABI parity with older bridges. The active resource
    // scope and recording lifetime interface own the actual resource references.
    virtual void STDMETHODCALLTYPE OnExternalUpscaleOutput(
        ID3D12Resource* colorIn,
        ID3D12Resource* outputOut,
        DXGI_FORMAT outputFmt,
        UINT outW,
        UINT outH,
        ID3D12Resource* keepAliveScratch) noexcept = 0;
};

struct ExternalPassResourceBinding {
    ID3D12Resource* resource = nullptr;
    UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    D3D12_RESOURCE_STATES requiredState = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES callerDeclaredState = D3D12_RESOURCE_STATE_COMMON;
    BOOL isWrite = FALSE;
};

// Optional COM extension queried via kScarlettExternalPassResourceScopeIid.
// Delegates per-resource state query, transition, and exact restoration to
// d3d12_xs's C03 command-list state tracker without disturbing unrelated
// tracked textures on the command list.
struct __declspec(novtable) IScarlettExternalPassResourceScope : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE QueryResourceHostState(
        ID3D12Resource* resource,
        UINT subresource,
        D3D12_RESOURCE_STATES callerDeclaredState,
        D3D12_RESOURCE_STATES* outHostState) const noexcept = 0;
    virtual HRESULT STDMETHODCALLTYPE BeginExternalPassResources(
        UINT count,
        const ExternalPassResourceBinding* bindings) noexcept = 0;
    virtual HRESULT STDMETHODCALLTYPE EndExternalPassResources() noexcept = 0;
};

// A successful retain covers the current recording (including closed-list
// replay) and every submission using it. A caller must retain before recording
// the native commands that use an object, and handle a failure before use.
struct __declspec(novtable) IScarlettExternalRecordingLifetime : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE RetainExternalRecordingObject(IUnknown* object) noexcept = 0;
};

struct ExternalPassCommandListView {
    ID3D12GraphicsCommandList* native = nullptr;
    IScarlettExternalPassNotifier* notifier = nullptr;
    IScarlettExternalPassResourceScope* resourceScope = nullptr;
    IScarlettExternalRecordingLifetime* recordingLifetime = nullptr;
};

struct __declspec(novtable) IScarlettExternalPassContext : public IUnknown {
    // Transfers one reference to the native list. The other interfaces borrow
    // the context's reference to the wrapper; keep the context through the pass.
    virtual HRESULT STDMETHODCALLTYPE AcquirePassView(ExternalPassCommandListView* out) noexcept = 0;
};

struct ScarlettExternalPassBindings {
    Microsoft::WRL::ComPtr<IScarlettExternalPassContext> context;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> native;
    IScarlettExternalPassNotifier* notifier = nullptr;
    IScarlettExternalPassResourceScope* resourceScope = nullptr;
    IScarlettExternalRecordingLifetime* recordingLifetime = nullptr;
};

inline bool TryQueryScarlettExternalPassContext(
    void* commandList, ScarlettExternalPassBindings& out) noexcept
{
    out = {};
    if (!commandList) return false;
    auto* unknown = static_cast<IUnknown*>(commandList);
    void* raw = nullptr;
    const HRESULT hr = unknown->QueryInterface(kScarlettExternalPassContextIid, &raw);
    ScarlettExternalPassBindings bindings;
    if (SUCCEEDED(hr)) {
        if (!raw) return false;
        bindings.context.Attach(static_cast<IScarlettExternalPassContext*>(raw));
        ExternalPassCommandListView view{};
        const HRESULT viewHr = bindings.context->AcquirePassView(&view);
        bindings.native.Attach(view.native);
        if (FAILED(viewHr) || !bindings.native || !view.notifier || !view.recordingLifetime) return false;
        bindings.notifier = view.notifier;
        bindings.resourceScope = view.resourceScope;
        bindings.recordingLifetime = view.recordingLifetime;
    } else {
        if (hr != E_NOINTERFACE) return false;

        // A raw desktop list has no pass interfaces. Older wrapped lists
        // still need their recording ownership and cannot use this fallback.
        raw = nullptr;
        const HRESULT notifierHr = unknown->QueryInterface(kScarlettExternalPassNotifierIid, &raw);
        if (SUCCEEDED(notifierHr) && raw) {
            static_cast<IScarlettExternalPassNotifier*>(raw)->Release();
        }
        if (notifierHr != E_NOINTERFACE ||
            FAILED(unknown->QueryInterface(IID_PPV_ARGS(bindings.native.GetAddressOf()))) ||
            !bindings.native) return false;
    }
    out = std::move(bindings);
    return true;
}

// Optional d3d12_xs export. The allocation tag lives with the native resource.
using PfnBoxPcXsTagUpscalerResourceV1 = HRESULT(WINAPI*)(ID3D12Device*, ID3D12Resource*) noexcept;

namespace detail {

template <typename NativeInterface>
inline bool UnwrapScarlettComObject(
    void* maybeWrapped,
    REFGUID unwrapIid,
    Microsoft::WRL::ComPtr<NativeInterface>& outNative,
    bool* outWasWrapped) noexcept
{
    outNative.Reset();
    if (outWasWrapped) {
        *outWasWrapped = false;
    }
    if (!maybeWrapped) {
        return false;
    }

    auto* unknown = static_cast<IUnknown*>(maybeWrapped);
    void* unwrapped = nullptr;
    const HRESULT unwrapHr = unknown->QueryInterface(unwrapIid, &unwrapped);
    if (SUCCEEDED(unwrapHr) && unwrapped != nullptr) {
        outNative.Attach(static_cast<NativeInterface*>(unwrapped));
        if (outWasWrapped) {
            *outWasWrapped = true;
        }
        return true;
    }

    // If the wrapper explicitly recognized the unwrap IID and failed (for example,
    // a lazy ScarlettResource failed materialization), do not fall back to the
    // wrapper pointer itself as a native object.
    if (unwrapHr != E_NOINTERFACE) {
        return false;
    }

    // Graceful fallback for raw PC D3D12 objects (e.g. standalone unit tests or
    // direct desktop callers that do not wrap through d3d12_xs).
    void* direct = nullptr;
    const HRESULT directHr = unknown->QueryInterface(__uuidof(NativeInterface), &direct);
    if (SUCCEEDED(directHr) && direct != nullptr) {
        outNative.Attach(static_cast<NativeInterface*>(direct));
        return true;
    }
    return false;
}

} // namespace detail

inline bool UnwrapScarlettNativeDevice(
    void* maybeWrapped,
    Microsoft::WRL::ComPtr<ID3D12Device>& outNative,
    bool* outWasWrapped = nullptr) noexcept
{
    return detail::UnwrapScarlettComObject(
        maybeWrapped, kScarlettNativeDeviceUnwrapIid, outNative, outWasWrapped);
}

inline bool UnwrapScarlettNativeCommandList(
    void* maybeWrapped,
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList>& outNative,
    bool* outWasWrapped = nullptr) noexcept
{
    return detail::UnwrapScarlettComObject(
        maybeWrapped, kScarlettNativeCommandListUnwrapIid, outNative, outWasWrapped);
}

inline bool UnwrapScarlettNativeResource(
    void* maybeWrapped,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outNative,
    bool* outWasWrapped = nullptr) noexcept
{
    return detail::UnwrapScarlettComObject(
        maybeWrapped, kScarlettNativeResourceUnwrapIid, outNative, outWasWrapped);
}

inline bool QueryScarlettExternalPassNotifier(
    void* maybeWrapped,
    Microsoft::WRL::ComPtr<IScarlettExternalPassNotifier>& outNotifier) noexcept
{
    outNotifier.Reset();
    if (!maybeWrapped) {
        return false;
    }
    void* raw = nullptr;
    const HRESULT hr = static_cast<IUnknown*>(maybeWrapped)->QueryInterface(
        kScarlettExternalPassNotifierIid, &raw);
    if (SUCCEEDED(hr) && raw != nullptr) {
        outNotifier.Attach(static_cast<IScarlettExternalPassNotifier*>(raw));
        return true;
    }
    return false;
}

inline DXGI_FORMAT QueryScarlettOriginalResourceFormat(void* resource) noexcept
{
    Microsoft::WRL::ComPtr<ID3D12Object> object;
    if (!resource || FAILED(static_cast<IUnknown*>(resource)->QueryInterface(IID_PPV_ARGS(&object))) || !object) {
        return DXGI_FORMAT_UNKNOWN;
    }
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT size = sizeof(format);
    return SUCCEEDED(object->GetPrivateData(kScarlettOriginalResourceFormatGuid, &size, &format)) &&
        size == sizeof(format) ? format : DXGI_FORMAT_UNKNOWN;
}

inline bool QueryScarlettExternalRecordingLifetime(
    void* maybeWrapped,
    Microsoft::WRL::ComPtr<IScarlettExternalRecordingLifetime>& outLifetime) noexcept
{
    outLifetime.Reset();
    if (!maybeWrapped) {
        return false;
    }
    void* raw = nullptr;
    const HRESULT hr = static_cast<IUnknown*>(maybeWrapped)->QueryInterface(
        kScarlettExternalRecordingLifetimeIid, &raw);
    if (SUCCEEDED(hr) && raw != nullptr) {
        outLifetime.Attach(static_cast<IScarlettExternalRecordingLifetime*>(raw));
        return true;
    }
    return false;
}

class ScopedExternalNativeComputePass final {
public:
    explicit ScopedExternalNativeComputePass(IScarlettExternalPassNotifier* notifier) noexcept
        : notifier_(notifier)
    {
        if (notifier_) {
            notifier_->OnBeforeExternalNativeCompute();
        }
    }

    ~ScopedExternalNativeComputePass() noexcept
    {
        if (notifier_) {
            notifier_->OnAfterExternalNativeCompute();
        }
    }

    ScopedExternalNativeComputePass(const ScopedExternalNativeComputePass&) = delete;
    ScopedExternalNativeComputePass& operator=(const ScopedExternalNativeComputePass&) = delete;

private:
    IScarlettExternalPassNotifier* notifier_ = nullptr;
};

} // namespace pc_compat

