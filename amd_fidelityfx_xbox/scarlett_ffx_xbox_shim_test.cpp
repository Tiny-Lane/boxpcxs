#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../common/pc_compat_config.h"
#include "../common/scarlett_native_unwrap.h"
#include "ffx_xbox_abi.h"
#include "ffx_xbox_control.h"

namespace {

using Microsoft::WRL::ComPtr;

int g_failures = 0;

void CheckImpl(bool cond, const char* expr, int line)
{
    if (!cond) {
        std::fprintf(stderr, "FAIL (line %d): %s\n", line, expr);
        ++g_failures;
    }
}

#define CHECK(expr) CheckImpl(static_cast<bool>(expr), #expr, __LINE__)

// ---------------------------------------------------------------------------
// Minimal PE Export / Import Inspector (read-only)
// ---------------------------------------------------------------------------

struct PeExportEntry {
    uint16_t ordinal = 0u;
    std::string name;
};

struct PeMetadata {
    bool valid = false;
    std::vector<PeExportEntry> exports;
    std::vector<std::string> importDlls;
};

uint32_t RvaToFileOffset(const uint8_t* data, size_t size, uint32_t rva)
{
    if (size < sizeof(IMAGE_DOS_HEADER)) {
        return 0u;
    }
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(data);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return 0u;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(data + dos->e_lfanew);
    const auto* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        const uint32_t start = sec[i].VirtualAddress;
        const uint32_t span = std::max(sec[i].Misc.VirtualSize, sec[i].SizeOfRawData);
        if (rva >= start && rva < start + span) {
            return sec[i].PointerToRawData + (rva - start);
        }
    }
    return 0u;
}

PeMetadata ReadPeMetadata(const std::filesystem::path& path)
{
    PeMetadata meta{};
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) {
        return meta;
    }
    const std::streamsize len = f.tellg();
    if (len < static_cast<std::streamsize>(sizeof(IMAGE_DOS_HEADER) + sizeof(IMAGE_NT_HEADERS64))) {
        return meta;
    }
    std::vector<uint8_t> buf(static_cast<size_t>(len));
    f.seekg(0);
    if (!f.read(reinterpret_cast<char*>(buf.data()), len)) {
        return meta;
    }

    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(buf.data());
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return meta;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(buf.data() + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return meta;
    }

    const auto& expDirEntry = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (expDirEntry.VirtualAddress != 0u) {
        const uint32_t expOff = RvaToFileOffset(buf.data(), buf.size(), expDirEntry.VirtualAddress);
        if (expOff != 0u && expOff + sizeof(IMAGE_EXPORT_DIRECTORY) <= buf.size()) {
            const auto* expDir = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(buf.data() + expOff);
            const uint32_t namesOff = RvaToFileOffset(buf.data(), buf.size(), expDir->AddressOfNames);
            const uint32_t ordsOff = RvaToFileOffset(buf.data(), buf.size(), expDir->AddressOfNameOrdinals);
            const auto* nameRvas = reinterpret_cast<const uint32_t*>(buf.data() + namesOff);
            const auto* nameOrds = reinterpret_cast<const uint16_t*>(buf.data() + ordsOff);
            for (DWORD i = 0; i < expDir->NumberOfNames; ++i) {
                const uint32_t strOff = RvaToFileOffset(buf.data(), buf.size(), nameRvas[i]);
                if (strOff != 0u && strOff < buf.size()) {
                    PeExportEntry e{};
                    e.ordinal = static_cast<uint16_t>(expDir->Base + nameOrds[i]);
                    e.name = reinterpret_cast<const char*>(buf.data() + strOff);
                    meta.exports.push_back(std::move(e));
                }
            }
            std::sort(meta.exports.begin(), meta.exports.end(),
                      [](const PeExportEntry& a, const PeExportEntry& b) { return a.ordinal < b.ordinal; });
        }
    }

    const auto& impDirEntry = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (impDirEntry.VirtualAddress != 0u) {
        uint32_t impOff = RvaToFileOffset(buf.data(), buf.size(), impDirEntry.VirtualAddress);
        while (impOff != 0u && impOff + sizeof(IMAGE_IMPORT_DESCRIPTOR) <= buf.size()) {
            const auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(buf.data() + impOff);
            if (desc->Name == 0u) {
                break;
            }
            const uint32_t dllOff = RvaToFileOffset(buf.data(), buf.size(), desc->Name);
            if (dllOff != 0u && dllOff < buf.size()) {
                meta.importDlls.emplace_back(reinterpret_cast<const char*>(buf.data() + dllOff));
            }
            impOff += static_cast<uint32_t>(sizeof(IMAGE_IMPORT_DESCRIPTOR));
        }
    }

    meta.valid = true;
    return meta;
}

// ---------------------------------------------------------------------------
// Loaded Shim Function Table
// ---------------------------------------------------------------------------

struct LoadedShim {
    HMODULE mod = nullptr;
    PfnFfxConfigure Configure = nullptr;
    PfnFfxCreateContext CreateContext = nullptr;
    PfnFfxDestroyContext DestroyContext = nullptr;
    PfnFfxDispatch Dispatch = nullptr;
    PfnFfxQuery Query = nullptr;

    bool Load(const std::filesystem::path& path)
    {
        mod = ::LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!mod) {
            return false;
        }
        Configure = reinterpret_cast<PfnFfxConfigure>(::GetProcAddress(mod, "ffxConfigure"));
        CreateContext = reinterpret_cast<PfnFfxCreateContext>(::GetProcAddress(mod, "ffxCreateContext"));
        DestroyContext = reinterpret_cast<PfnFfxDestroyContext>(::GetProcAddress(mod, "ffxDestroyContext"));
        Dispatch = reinterpret_cast<PfnFfxDispatch>(::GetProcAddress(mod, "ffxDispatch"));
        Query = reinterpret_cast<PfnFfxQuery>(::GetProcAddress(mod, "ffxQuery"));
        return Configure && CreateContext && DestroyContext && Dispatch && Query;
    }

    ~LoadedShim()
    {
        if (mod) {
            ::FreeLibrary(mod);
        }
    }
};

// ---------------------------------------------------------------------------
// Mock Scarlett Wrapper COM Objects implementing scarlett_native_unwrap.h
// ---------------------------------------------------------------------------

class MockScarlettDevice final : public IUnknown {
public:
    explicit MockScarlettDevice(ID3D12Device* native) : native_(native) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (IsEqualIID(iid, pc_compat::kScarlettNativeDeviceUnwrapIid)) {
            ++unwrapCount;
            *out = native_.Get();
            native_->AddRef();
            return S_OK;
        }
        if (IsEqualIID(iid, __uuidof(IUnknown))) {
            *out = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return refs_.fetch_add(1u) + 1u; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG r = refs_.fetch_sub(1u) - 1u;
        if (r == 0u) delete this;
        return r;
    }

    std::atomic<uint32_t> unwrapCount{0u};

private:
    std::atomic<ULONG> refs_{1u};
    ComPtr<ID3D12Device> native_;
};

class MockScarlettResource final : public ID3D12Object {
public:
    explicit MockScarlettResource(ID3D12Resource* native, DXGI_FORMAT original = DXGI_FORMAT_UNKNOWN)
        : native_(native), original_(original) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (IsEqualIID(iid, pc_compat::kScarlettNativeResourceUnwrapIid)) {
            ++unwrapCount;
            if (!native_) return E_FAIL;
            *out = native_.Get();
            native_->AddRef();
            return S_OK;
        }
        if (IsEqualIID(iid, __uuidof(IUnknown)) || IsEqualIID(iid, __uuidof(ID3D12Object))) {
            *out = static_cast<ID3D12Object*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return refs_.fetch_add(1u) + 1u; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG r = refs_.fetch_sub(1u) - 1u;
        if (r == 0u) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT* size, void* data) override
    {
        if (!IsEqualGUID(guid, pc_compat::kScarlettOriginalResourceFormatGuid)) return DXGI_ERROR_NOT_FOUND;
        if (!size || !data || *size < sizeof(original_)) return E_INVALIDARG;
        ++formatQueryCount;
        *size = sizeof(original_);
        std::memcpy(data, &original_, *size);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR) override { return E_NOTIMPL; }

    std::atomic<uint32_t> unwrapCount{0u};
    std::atomic<uint32_t> formatQueryCount{0u};

private:
    std::atomic<ULONG> refs_{1u};
    ComPtr<ID3D12Resource> native_;
    DXGI_FORMAT original_;
};

class MockScarlettCommandList final
    : public pc_compat::IScarlettExternalPassNotifier,
      public pc_compat::IScarlettExternalRecordingLifetime,
      public pc_compat::IScarlettExternalPassContext {
public:
    MockScarlettCommandList(ID3D12GraphicsCommandList* native, BOOL commonResting)
        : native_(native), commonResting_(commonResting) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        ++interfaceQueryCount;
        if (IsEqualIID(iid, pc_compat::kScarlettExternalPassContextIid)) {
            *out = static_cast<pc_compat::IScarlettExternalPassContext*>(this);
            AddRef();
            return S_OK;
        }
        if (IsEqualIID(iid, __uuidof(IUnknown))) {
            *out = static_cast<pc_compat::IScarlettExternalPassNotifier*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return refs_.fetch_add(1u) + 1u; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG r = refs_.fetch_sub(1u) - 1u;
        if (r == 0u) delete this;
        return r;
    }

    HRESULT STDMETHODCALLTYPE AcquirePassView(pc_compat::ExternalPassCommandListView* out) noexcept override
    {
        if (!out) return E_POINTER;
        ++unwrapCount;
        *out = {};
        if (FAILED(viewResult)) return viewResult;
        native_->AddRef();
        *out = {native_.Get(), this, nullptr, omitRecordingLifetime ? nullptr : this};
        return S_OK;
    }

    HRESULT viewResult = S_OK;
    bool omitRecordingLifetime = false;

    void STDMETHODCALLTYPE OnBeforeExternalNativeCompute() noexcept override
    {
        inComputePass.store(true, std::memory_order_relaxed);
        ++beforeCount;
    }
    void STDMETHODCALLTYPE OnAfterExternalNativeCompute() noexcept override
    {
        inComputePass.store(false, std::memory_order_relaxed);
        ++afterCount;
    }
    BOOL STDMETHODCALLTYPE UsesCommonRestingResourceState() const noexcept override { return commonResting_; }

    HRESULT STDMETHODCALLTYPE RetainExternalRecordingObject(IUnknown* object) noexcept override
    {
        try {
            retainedObjects.emplace_back(object);
            return S_OK;
        } catch (...) {
            return E_OUTOFMEMORY;
        }
    }

    std::vector<ComPtr<IUnknown>> retainedObjects;
    void STDMETHODCALLTYPE OnExternalUpscaleOutput(
        ID3D12Resource* colorIn,
        ID3D12Resource* outputOut,
        DXGI_FORMAT outputFmt,
        UINT outW,
        UINT outH,
        ID3D12Resource* keepAliveScratch) noexcept override
    {
        ++upscaleOutputCount;
        if (inComputePass.load(std::memory_order_relaxed)) {
            ++upscaleOutputInsidePassCount;
        }
        lastColorIn = colorIn;
        lastOutputOut = outputOut;
        lastOutputFmt = outputFmt;
        lastOutW = outW;
        lastOutH = outH;
        lastKeepAliveScratch = keepAliveScratch;
    }

    std::atomic<uint32_t> interfaceQueryCount{0u};
    std::atomic<uint32_t> unwrapCount{0u};
    std::atomic<uint32_t> beforeCount{0u};
    std::atomic<uint32_t> afterCount{0u};
    std::atomic<bool> inComputePass{false};
    std::atomic<uint32_t> upscaleOutputCount{0u};
    std::atomic<uint32_t> upscaleOutputInsidePassCount{0u};
    ID3D12Resource* lastColorIn = nullptr;
    ID3D12Resource* lastOutputOut = nullptr;
    DXGI_FORMAT lastOutputFmt = DXGI_FORMAT_UNKNOWN;
    UINT lastOutW = 0u;
    UINT lastOutH = 0u;
    ID3D12Resource* lastKeepAliveScratch = nullptr;

private:
    std::atomic<ULONG> refs_{1u};
    ComPtr<ID3D12GraphicsCommandList> native_;
    BOOL commonResting_ = TRUE;
};

class MockScopedScarlettCommandList final
    : public pc_compat::IScarlettExternalPassNotifier
    , public pc_compat::IScarlettExternalPassResourceScope
    , public pc_compat::IScarlettExternalRecordingLifetime,
      public pc_compat::IScarlettExternalPassContext {
public:
    MockScopedScarlettCommandList(ID3D12GraphicsCommandList* native, BOOL commonResting)
        : native_(native), commonResting_(commonResting) {}

    void RegisterMixedMipStates(ID3D12Resource* res, std::vector<D3D12_RESOURCE_STATES> states)
    {
        for (auto& t : tracked_) {
            if (t.res == res) {
                t.subStates = std::move(states);
                return;
            }
        }
        tracked_.push_back(TrackedResource{res, std::move(states)});
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        ++interfaceQueryCount;
        if (IsEqualIID(iid, pc_compat::kScarlettExternalPassContextIid)) {
            *out = static_cast<pc_compat::IScarlettExternalPassContext*>(this);
            AddRef();
            return S_OK;
        }
        if (IsEqualIID(iid, __uuidof(IUnknown))) {
            *out = static_cast<pc_compat::IScarlettExternalPassNotifier*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return refs_.fetch_add(1u) + 1u; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG r = refs_.fetch_sub(1u) - 1u;
        if (r == 0u) delete this;
        return r;
    }

    HRESULT STDMETHODCALLTYPE AcquirePassView(pc_compat::ExternalPassCommandListView* out) noexcept override
    {
        if (!out) return E_POINTER;
        ++unwrapCount;
        native_->AddRef();
        *out = {native_.Get(), this, this, this};
        return S_OK;
    }

    void STDMETHODCALLTYPE OnBeforeExternalNativeCompute() noexcept override
    {
        inComputePass.store(true, std::memory_order_relaxed);
        ++beforeCount;
    }
    void STDMETHODCALLTYPE OnAfterExternalNativeCompute() noexcept override
    {
        inComputePass.store(false, std::memory_order_relaxed);
        ++afterCount;
    }
    BOOL STDMETHODCALLTYPE UsesCommonRestingResourceState() const noexcept override { return commonResting_; }
    void STDMETHODCALLTYPE OnExternalUpscaleOutput(
        ID3D12Resource*,
        ID3D12Resource*,
        DXGI_FORMAT,
        UINT,
        UINT,
        ID3D12Resource*) noexcept override
    {
        ++upscaleOutputCount;
    }

    HRESULT STDMETHODCALLTYPE QueryResourceHostState(
        ID3D12Resource* resource,
        UINT subresource,
        D3D12_RESOURCE_STATES callerDeclaredState,
        D3D12_RESOURCE_STATES* outHostState) const noexcept override
    {
        if (!resource || !outHostState) return E_INVALIDARG;
        for (const auto& t : tracked_) {
            if (t.res == resource && !t.subStates.empty()) {
                const UINT idx = (subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) ? 0u : subresource;
                *outHostState = (idx < t.subStates.size()) ? t.subStates[idx] : t.subStates[0];
                return S_OK;
            }
        }
        *outHostState = callerDeclaredState;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE BeginExternalPassResources(
        UINT count,
        const pc_compat::ExternalPassResourceBinding* bindings) noexcept override
    {
        const uint32_t callIdx = beginCount.fetch_add(1u) + 1u;
        if (failBeginOnCall > 0u && callIdx == failBeginOnCall) {
            listPoisoned.store(true, std::memory_order_relaxed);
            return injectedBeginError;
        }
        if (count > 0u && !bindings) {
            return E_INVALIDARG;
        }
        activeScope_.clear();
        std::vector<D3D12_RESOURCE_BARRIER> barriers;
        for (UINT i = 0u; i < count; ++i) {
            const auto& b = bindings[i];
            if (!b.resource) continue;
            bool dup = false;
            for (auto& existing : activeScope_) {
                if (existing.res == b.resource) {
                    existing.isWrite = existing.isWrite || (b.isWrite != FALSE);
                    dup = true;
                    break;
                }
            }
            if (dup) continue;

            ScopeEntry entry{};
            entry.res = b.resource;
            entry.stateDuring = b.requiredState;
            entry.uniformBefore = b.callerDeclaredState;
            entry.isWrite = (b.isWrite != FALSE);

            TrackedResource* tr = FindTracked(b.resource);
            if (tr && !tr->subStates.empty()) {
                entry.hadMixedSubs = true;
                entry.savedSubStates = tr->subStates;
                for (UINT sub = 0u; sub < static_cast<UINT>(tr->subStates.size()); ++sub) {
                    if (tr->subStates[sub] != b.requiredState) {
                        D3D12_RESOURCE_BARRIER tb{};
                        tb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        tb.Transition = {b.resource, sub, tr->subStates[sub], b.requiredState};
                        barriers.push_back(tb);
                        tr->subStates[sub] = b.requiredState;
                    }
                }
            } else if (b.callerDeclaredState != b.requiredState) {
                D3D12_RESOURCE_BARRIER tb{};
                tb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                tb.Transition = {b.resource, b.subresource, b.callerDeclaredState, b.requiredState};
                barriers.push_back(tb);
            }
            activeScope_.push_back(std::move(entry));
        }
        if (!barriers.empty() && native_) {
            native_->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE EndExternalPassResources() noexcept override
    {
        if (activeScope_.empty()) {
            return S_OK;
        }
        const uint32_t callIdx = endCount.fetch_add(1u) + 1u;
        if (failEndOnCall > 0u && callIdx == failEndOnCall) {
            ++failedEndCount;
            listPoisoned.store(true, std::memory_order_relaxed);
            activeScope_.clear();
            return injectedEndError;
        }
        std::vector<D3D12_RESOURCE_BARRIER> barriers;
        for (size_t i = activeScope_.size(); i > 0u; --i) {
            const auto& entry = activeScope_[i - 1u];
            if (entry.isWrite && entry.stateDuring == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                D3D12_RESOURCE_BARRIER uav{};
                uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                uav.UAV.pResource = entry.res;
                barriers.push_back(uav);
            }
            if (entry.hadMixedSubs) {
                TrackedResource* tr = FindTracked(entry.res);
                for (UINT sub = 0u; sub < static_cast<UINT>(entry.savedSubStates.size()); ++sub) {
                    if (entry.stateDuring != entry.savedSubStates[sub]) {
                        D3D12_RESOURCE_BARRIER tb{};
                        tb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        tb.Transition = {entry.res, sub, entry.stateDuring, entry.savedSubStates[sub]};
                        barriers.push_back(tb);
                    }
                }
                if (tr) {
                    tr->subStates = entry.savedSubStates;
                }
            } else if (entry.stateDuring != entry.uniformBefore) {
                D3D12_RESOURCE_BARRIER tb{};
                tb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                tb.Transition = {entry.res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                 entry.stateDuring, entry.uniformBefore};
                barriers.push_back(tb);
            }
        }
        if (!barriers.empty() && native_) {
            native_->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
        }
        activeScope_.clear();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE RetainExternalRecordingObject(IUnknown* object) noexcept override
    {
        if (!object) return E_INVALIDARG;
        try {
            retainedRecordingObjects_.emplace_back(object);
            return S_OK;
        } catch (...) {
            return E_OUTOFMEMORY;
        }
    }

    size_t RetainedRecordingObjectCount() const noexcept { return retainedRecordingObjects_.size(); }

    uint32_t failBeginOnCall = 0u;
    uint32_t failEndOnCall = 0u;
    HRESULT injectedBeginError = E_FAIL;
    HRESULT injectedEndError = E_OUTOFMEMORY;

    std::atomic<uint32_t> interfaceQueryCount{0u};
    std::atomic<uint32_t> unwrapCount{0u};
    std::atomic<uint32_t> beforeCount{0u};
    std::atomic<uint32_t> afterCount{0u};
    std::atomic<uint32_t> beginCount{0u};
    std::atomic<uint32_t> endCount{0u};
    std::atomic<uint32_t> failedEndCount{0u};
    std::atomic<uint32_t> upscaleOutputCount{0u};
    std::atomic<bool> inComputePass{false};
    std::atomic<bool> listPoisoned{false};

private:
    struct TrackedResource {
        ID3D12Resource* res = nullptr;
        std::vector<D3D12_RESOURCE_STATES> subStates;
    };
    struct ScopeEntry {
        ID3D12Resource* res = nullptr;
        D3D12_RESOURCE_STATES stateDuring = D3D12_RESOURCE_STATE_COMMON;
        D3D12_RESOURCE_STATES uniformBefore = D3D12_RESOURCE_STATE_COMMON;
        bool hadMixedSubs = false;
        bool isWrite = false;
        std::vector<D3D12_RESOURCE_STATES> savedSubStates;
    };

    TrackedResource* FindTracked(ID3D12Resource* res) noexcept
    {
        for (auto& t : tracked_) {
            if (t.res == res) return &t;
        }
        return nullptr;
    }

    std::atomic<ULONG> refs_{1u};
    ComPtr<ID3D12GraphicsCommandList> native_;
    BOOL commonResting_ = FALSE;
    std::vector<TrackedResource> tracked_;
    std::vector<ScopeEntry> activeScope_;
    std::vector<ComPtr<IUnknown>> retainedRecordingObjects_;
};

// ---------------------------------------------------------------------------
// FP16 Helpers & D3D12 Test Harness
// ---------------------------------------------------------------------------

uint16_t FloatToHalf(float f)
{
    uint32_t bits = 0u;
    std::memcpy(&bits, &f, sizeof(bits));
    const uint32_t sign = (bits >> 16) & 0x8000u;
    int32_t exp = static_cast<int32_t>((bits >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = bits & 0x7FFFFFu;
    if (exp <= 0) return static_cast<uint16_t>(sign);
    if (exp >= 31) return static_cast<uint16_t>(sign | 0x7C00u);
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (mant >> 13));
}

float HalfToFloat(uint16_t h)
{
    const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
    const uint32_t exp = (h >> 10) & 0x1Fu;
    const uint32_t mant = h & 0x3FFu;
    uint32_t bits = 0u;
    if (exp == 0u) {
        if (mant == 0u) {
            bits = sign;
        } else {
            float v = std::ldexp(static_cast<float>(mant), -24);
            return (sign != 0u) ? -v : v;
        }
    } else if (exp == 31u) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

struct D3D12Harness {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12InfoQueue> infoQueue;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cmdList;
    ComPtr<ID3D12Fence> fence;
    HANDLE fenceEvent = nullptr;
    uint64_t fenceValue = 0u;
    std::wstring adapterName;

    ~D3D12Harness()
    {
        if (fenceEvent) {
            ::CloseHandle(fenceEvent);
        }
    }

    bool Init(bool useWarp, bool enableDebugLayer)
    {
        if (enableDebugLayer) {
            ComPtr<ID3D12Debug> debug;
            if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))) && debug) {
                debug->EnableDebugLayer();
            }
        }

        ComPtr<IDXGIFactory4> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            return false;
        }

        ComPtr<IDXGIAdapter1> adapter;
        if (useWarp) {
            if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)))) {
                return false;
            }
        } else {
            for (UINT i = 0u; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
                DXGI_ADAPTER_DESC1 desc{};
                adapter->GetDesc1(&desc);
                if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u) {
                    adapter.Reset();
                    continue;
                }
                if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))) {
                    adapterName = desc.Description;
                    break;
                }
                adapter.Reset();
            }
            if (!device) {
                return false;
            }
        }

        if (!device) {
            DXGI_ADAPTER_DESC1 desc{};
            adapter->GetDesc1(&desc);
            adapterName = desc.Description;
            if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))) {
                return false;
            }
        }

        if (SUCCEEDED(device.As(&infoQueue)) && infoQueue) {
            infoQueue->ClearStoredMessages();
        }

        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) return false;
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)))) return false;
        if (FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cmdList)))) return false;
        if (FAILED(cmdList->Close())) return false;
        if (FAILED(device->CreateFence(0u, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return false;
        fenceEvent = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
        return fenceEvent != nullptr;
    }

    void ExecuteAndWait()
    {
        CHECK(SUCCEEDED(cmdList->Close()));
        ExecuteClosedListAndWait(cmdList.Get());
    }

    void ExecuteClosedListAndWait(ID3D12GraphicsCommandList* closedList)
    {
        ID3D12CommandList* lists[] = {closedList};
        queue->ExecuteCommandLists(1u, lists);
        ++fenceValue;
        CHECK(SUCCEEDED(queue->Signal(fence.Get(), fenceValue)));
        if (fence->GetCompletedValue() < fenceValue) {
            CHECK(SUCCEEDED(fence->SetEventOnCompletion(fenceValue, fenceEvent)));
            ::WaitForSingleObject(fenceEvent, INFINITE);
        }
    }

    void ResetList()
    {
        CHECK(SUCCEEDED(alloc->Reset()));
        CHECK(SUCCEEDED(cmdList->Reset(alloc.Get(), nullptr)));
    }

    uint32_t DrainDebugErrors(const char* tag)
    {
        if (!infoQueue) {
            return 0u;
        }
        uint32_t errCount = 0u;
        const UINT64 n = infoQueue->GetNumStoredMessages();
        for (UINT64 i = 0u; i < n; ++i) {
            SIZE_T msgLen = 0u;
            infoQueue->GetMessage(i, nullptr, &msgLen);
            if (msgLen == 0u) continue;
            std::vector<uint8_t> storage(msgLen);
            auto* msg = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
            if (SUCCEEDED(infoQueue->GetMessage(i, msg, &msgLen))) {
                if (msg->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ||
                    msg->Severity == D3D12_MESSAGE_SEVERITY_ERROR) {
                    ++errCount;
                    std::fprintf(stderr, "[D3D12 %s ERROR #%d] %s\n",
                                 tag, static_cast<int>(msg->ID), msg->pDescription);
                }
            }
        }
        infoQueue->ClearStoredMessages();
        return errCount;
    }

    ComPtr<ID3D12Resource> CreateTex2DMips(
        uint32_t w, uint32_t h, uint16_t mipLevels, DXGI_FORMAT fmt,
        D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES initialState, UINT samples = 1u)
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w;
        rd.Height = h;
        rd.DepthOrArraySize = 1u;
        rd.MipLevels = mipLevels;
        rd.Format = fmt;
        rd.SampleDesc.Count = samples;
        rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        rd.Flags = flags;

        ComPtr<ID3D12Resource> res;
        CHECK(SUCCEEDED(device->CreateCommittedResource(
            &hp, D3D12_HEAP_FLAG_NONE, &rd, initialState, nullptr, IID_PPV_ARGS(&res))));
        return res;
    }

    ComPtr<ID3D12Resource> CreateTex2D(
        uint32_t w, uint32_t h, DXGI_FORMAT fmt,
        D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES initialState)
    {
        return CreateTex2DMips(w, h, 1u, fmt, flags, initialState);
    }

    void UploadTex2DSubresource(
        ID3D12Resource* dstTex,
        UINT subresource,
        D3D12_RESOURCE_STATES restingState,
        const void* srcData,
        uint32_t srcRowPitch,
        uint32_t height)
    {
        const D3D12_RESOURCE_DESC dstDesc = dstTex->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        UINT numRows = 0u;
        UINT64 rowSize = 0u;
        UINT64 totalBytes = 0u;
        device->GetCopyableFootprints(&dstDesc, subresource, 1u, 0u, &footprint, &numRows, &rowSize, &totalBytes);

        D3D12_HEAP_PROPERTIES upHeap{};
        upHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bufDesc{};
        bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bufDesc.Width = totalBytes;
        bufDesc.Height = 1u;
        bufDesc.DepthOrArraySize = 1u;
        bufDesc.MipLevels = 1u;
        bufDesc.SampleDesc.Count = 1u;
        bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        ComPtr<ID3D12Resource> uploadBuf;
        CHECK(SUCCEEDED(device->CreateCommittedResource(
            &upHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&uploadBuf))));

        uint8_t* mapped = nullptr;
        CHECK(SUCCEEDED(uploadBuf->Map(0u, nullptr, reinterpret_cast<void**>(&mapped))));
        const auto* srcBytes = static_cast<const uint8_t*>(srcData);
        for (uint32_t y = 0u; y < height; ++y) {
            std::memcpy(mapped + footprint.Offset + static_cast<size_t>(y) * footprint.Footprint.RowPitch,
                        srcBytes + static_cast<size_t>(y) * srcRowPitch,
                        std::min<size_t>(srcRowPitch, static_cast<size_t>(rowSize)));
        }
        uploadBuf->Unmap(0u, nullptr);

        ResetList();
        if (restingState != D3D12_RESOURCE_STATE_COPY_DEST) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {dstTex, subresource, restingState, D3D12_RESOURCE_STATE_COPY_DEST};
            cmdList->ResourceBarrier(1u, &b);
        }
        D3D12_TEXTURE_COPY_LOCATION dstLoc{};
        dstLoc.pResource = dstTex;
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dstLoc.SubresourceIndex = subresource;
        D3D12_TEXTURE_COPY_LOCATION srcLoc{};
        srcLoc.pResource = uploadBuf.Get();
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        srcLoc.PlacedFootprint = footprint;
        cmdList->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
        if (restingState != D3D12_RESOURCE_STATE_COPY_DEST) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {dstTex, subresource, D3D12_RESOURCE_STATE_COPY_DEST, restingState};
            cmdList->ResourceBarrier(1u, &b);
        }
        ExecuteAndWait();
    }

    void UploadTex2D(
        ID3D12Resource* dstTex,
        D3D12_RESOURCE_STATES restingState,
        const void* srcData,
        uint32_t srcRowPitch,
        uint32_t height)
    {
        UploadTex2DSubresource(dstTex, 0u, restingState, srcData, srcRowPitch, height);
    }

    std::vector<float> ReadbackRgba16fSubresource(
        ID3D12Resource* tex, UINT subresource, D3D12_RESOURCE_STATES restingState, uint32_t w, uint32_t h)
    {
        const D3D12_RESOURCE_DESC desc = tex->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT numRows = 0u;
        UINT64 rowSize = 0u;
        UINT64 totalBytes = 0u;
        device->GetCopyableFootprints(&desc, subresource, 1u, 0u, &fp, &numRows, &rowSize, &totalBytes);

        D3D12_HEAP_PROPERTIES rbHeap{};
        rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bufDesc{};
        bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bufDesc.Width = totalBytes;
        bufDesc.Height = 1u;
        bufDesc.DepthOrArraySize = 1u;
        bufDesc.MipLevels = 1u;
        bufDesc.SampleDesc.Count = 1u;
        bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        ComPtr<ID3D12Resource> rbBuf;
        CHECK(SUCCEEDED(device->CreateCommittedResource(
            &rbHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rbBuf))));

        ResetList();
        if (restingState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {tex, subresource, restingState, D3D12_RESOURCE_STATE_COPY_SOURCE};
            cmdList->ResourceBarrier(1u, &b);
        }
        D3D12_TEXTURE_COPY_LOCATION dstLoc{};
        dstLoc.pResource = rbBuf.Get();
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dstLoc.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION srcLoc{};
        srcLoc.pResource = tex;
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        srcLoc.SubresourceIndex = subresource;
        cmdList->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
        if (restingState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {tex, subresource, D3D12_RESOURCE_STATE_COPY_SOURCE, restingState};
            cmdList->ResourceBarrier(1u, &b);
        }
        ExecuteAndWait();

        const uint8_t* mapped = nullptr;
        CHECK(SUCCEEDED(rbBuf->Map(0u, nullptr, reinterpret_cast<void**>(const_cast<uint8_t**>(&mapped)))));
        std::vector<float> rgba(static_cast<size_t>(w) * h * 4u, 0.0f);
        for (uint32_t y = 0u; y < h; ++y) {
            const auto* row = reinterpret_cast<const uint16_t*>(mapped + fp.Offset + static_cast<size_t>(y) * fp.Footprint.RowPitch);
            for (uint32_t x = 0u; x < w; ++x) {
                const size_t base = (static_cast<size_t>(y) * w + x) * 4u;
                rgba[base + 0u] = HalfToFloat(row[x * 4u + 0u]);
                rgba[base + 1u] = HalfToFloat(row[x * 4u + 1u]);
                rgba[base + 2u] = HalfToFloat(row[x * 4u + 2u]);
                rgba[base + 3u] = HalfToFloat(row[x * 4u + 3u]);
            }
        }
        rbBuf->Unmap(0u, nullptr);
        return rgba;
    }

    std::vector<float> ReadbackRgba16f(ID3D12Resource* tex, D3D12_RESOURCE_STATES restingState, uint32_t w, uint32_t h)
    {
        return ReadbackRgba16fSubresource(tex, 0u, restingState, w, h);
    }
};

struct ImageStats {
    uint32_t nonFiniteCount = 0u;
    float minLuma = 1e9f;
    float maxLuma = -1e9f;
    float brightMean = 0.0f;
    float darkMean = 0.0f;
};

ImageStats AnalyzeCheckerboardOutput(const std::vector<float>& rgba, uint32_t w, uint32_t h)
{
    ImageStats st{};
    double brightSum = 0.0;
    double darkSum = 0.0;
    uint32_t brightN = 0u;
    uint32_t darkN = 0u;
    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            const size_t i = (static_cast<size_t>(y) * w + x) * 4u;
            const float r = rgba[i + 0u];
            const float g = rgba[i + 1u];
            const float b = rgba[i + 2u];
            if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b)) {
                ++st.nonFiniteCount;
                continue;
            }
            const float luma = 0.2126f * r + 0.7152f * g + 0.0722f * b;
            st.minLuma = std::min(st.minLuma, luma);
            st.maxLuma = std::max(st.maxLuma, luma);

            // Sample well inside 32px cells (mapped from 320x180 -> 480x270 => 48px cells)
            const uint32_t cellX = x / 48u;
            const uint32_t cellY = y / 48u;
            const uint32_t localX = x % 48u;
            const uint32_t localY = y % 48u;
            if (localX >= 10u && localX < 38u && localY >= 10u && localY < 38u) {
                if (((cellX + cellY) & 1u) == 0u) {
                    brightSum += luma;
                    ++brightN;
                } else {
                    darkSum += luma;
                    ++darkN;
                }
            }
        }
    }
    st.brightMean = brightN > 0u ? static_cast<float>(brightSum / brightN) : 0.0f;
    st.darkMean = darkN > 0u ? static_cast<float>(darkSum / darkN) : 0.0f;
    return st;
}

void BuildTestPatternData(
    uint32_t w, uint32_t h,
    std::vector<uint16_t>& outHdrColor,
    std::vector<float>& outDepth,
    std::vector<uint16_t>& outMv,
    std::vector<uint8_t>& outReactive)
{
    outHdrColor.resize(static_cast<size_t>(w) * h * 4u);
    outDepth.resize(static_cast<size_t>(w) * h);
    outMv.resize(static_cast<size_t>(w) * h * 2u);
    outReactive.resize(static_cast<size_t>(w) * h);

    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            const uint32_t cx = x / 32u;
            const uint32_t cy = y / 32u;
            const bool bright = ((cx + cy) & 1u) == 0u;
            const float r = bright ? 1.85f : 0.08f;
            const float g = bright ? 1.55f : 0.10f;
            const float b = bright ? 1.25f : 0.14f;
            const size_t cIdx = (static_cast<size_t>(y) * w + x) * 4u;
            outHdrColor[cIdx + 0u] = FloatToHalf(r);
            outHdrColor[cIdx + 1u] = FloatToHalf(g);
            outHdrColor[cIdx + 2u] = FloatToHalf(b);
            outHdrColor[cIdx + 3u] = FloatToHalf(1.0f);

            const size_t pIdx = static_cast<size_t>(y) * w + x;
            // Reverse-Z depth in (0, 1]
            outDepth[pIdx] = bright ? 0.55f : 0.25f;
            outMv[pIdx * 2u + 0u] = FloatToHalf(0.0f);
            outMv[pIdx * 2u + 1u] = FloatToHalf(0.0f);
            outReactive[pIdx] = ((x % 64u) < 4u) ? 96u : 0u;
        }
    }
}

void RunExportParityTest(const std::filesystem::path& buildDir)
{
    std::printf("[TEST 1] Export ordinal/symbol parity & zero static D3D12/FSR import check...\n");
    const std::filesystem::path builtLoader = buildDir / L"amd_fidelityfx_loader_xbox.dll";
    const std::filesystem::path builtUpscaler = buildDir / L"amd_fidelityfx_upscaler_xbox.dll";

    const PeMetadata loaderMeta = ReadPeMetadata(builtLoader);
    const PeMetadata upscalerMeta = ReadPeMetadata(builtUpscaler);
    CHECK(loaderMeta.valid);
    CHECK(upscalerMeta.valid);

    struct ExpectedExport { uint16_t ordinal; const char* name; };
    const ExpectedExport kXboxExports[5] = {
        {1u, "ffxConfigure"},
        {2u, "ffxCreateContext"},
        {3u, "ffxDestroyContext"},
        {4u, "ffxDispatch"},
        {5u, "ffxQuery"},
    };
    CHECK(loaderMeta.exports.size() == 9u);
    CHECK(upscalerMeta.exports.size() == 5u);
    for (size_t i = 0u; i < 5u; ++i) {
        CHECK(loaderMeta.exports[i].ordinal == kXboxExports[i].ordinal);
        CHECK(loaderMeta.exports[i].name == kXboxExports[i].name);
        CHECK(upscalerMeta.exports[i].ordinal == kXboxExports[i].ordinal);
        CHECK(upscalerMeta.exports[i].name == kXboxExports[i].name);
    }
    CHECK(loaderMeta.exports[5].ordinal == 6u && loaderMeta.exports[5].name == "PcCompatFfxQueryStatus");
    CHECK(loaderMeta.exports[6].ordinal == 7u && loaderMeta.exports[6].name == "PcCompatFfxApplyControl");
    CHECK(loaderMeta.exports[7].ordinal == 8u && loaderMeta.exports[7].name == "PcCompatFfxQueryResolutionScale");
    CHECK(loaderMeta.exports[8].ordinal == 11u && loaderMeta.exports[8].name == "PcCompatFfxRegisterTitleHooks");

    wchar_t origEnvBuf[1024]{};
    const DWORD origEnvLen = ::GetEnvironmentVariableW(
        L"PC_COMPAT_ORIG_FFX_LOADER", origEnvBuf, static_cast<DWORD>(ARRAYSIZE(origEnvBuf)));
    if (origEnvLen > 0u && origEnvLen < ARRAYSIZE(origEnvBuf)) {
        const PeMetadata origMeta = ReadPeMetadata(std::filesystem::path(origEnvBuf, origEnvBuf + origEnvLen));
        CHECK(origMeta.valid && origMeta.exports.size() == 5u);
        for (size_t i = 0u; i < 5u && i < origMeta.exports.size(); ++i) {
            CHECK(loaderMeta.exports[i].ordinal == origMeta.exports[i].ordinal);
            CHECK(loaderMeta.exports[i].name == origMeta.exports[i].name);
        }
    }

    auto checkNoForbiddenImports = [](const PeMetadata& m) {
        for (const auto& dll : m.importDlls) {
            std::string lower = dll;
            std::transform(lower.begin(), lower.end(), lower.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            CHECK(lower.find("d3d12") == std::string::npos);
            CHECK(lower.find("dxgi") == std::string::npos);
            CHECK(lower.find("d3dcompiler") == std::string::npos);
            CHECK(lower.find("amd_fidelityfx") == std::string::npos);
        }
    };
    checkNoForbiddenImports(loaderMeta);
    checkNoForbiddenImports(upscalerMeta);
    std::printf("  Exports verified: 5/5 ordinals & names match original Xbox DLL; zero static D3D12/FFX imports.\n");
}

// Saves and restores a process environment variable across a scoped test block.
class ScopedEnvVar {
public:
    explicit ScopedEnvVar(const wchar_t* name)
        : name_(name)
    {
        const DWORD needed = ::GetEnvironmentVariableW(name_, nullptr, 0u);
        if (needed > 0u) {
            hadValue_ = true;
            saved_.resize(needed, L'\0');
            const DWORD written = ::GetEnvironmentVariableW(name_, saved_.data(), needed);
            saved_.resize(written);
        }
    }

    ~ScopedEnvVar()
    {
        ::SetEnvironmentVariableW(name_, hadValue_ ? saved_.c_str() : nullptr);
    }

    ScopedEnvVar(const ScopedEnvVar&) = delete;
    ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;

private:
    const wchar_t* name_ = nullptr;
    bool hadValue_ = false;
    std::wstring saved_;
};

std::wstring ReadEnvString(const wchar_t* name)
{
    const DWORD needed = ::GetEnvironmentVariableW(name, nullptr, 0u);
    if (needed <= 1u) {
        return {};
    }
    std::wstring out(needed, L'\0');
    const DWORD written = ::GetEnvironmentVariableW(name, out.data(), needed);
    out.resize(written);
    return out;
}

void RunUpscalerEnvConfigTests(const std::filesystem::path& buildDir)
{
    std::printf("[TEST 1B] Unified PC_COMPAT_UPSCALER_MODE / PC_COMPAT_UPSCALER_QUALITY env parsing...\n");

    const ScopedEnvVar guardMode(L"PC_COMPAT_UPSCALER_MODE");
    const ScopedEnvVar guardQuality(L"PC_COMPAT_UPSCALER_QUALITY");
    const ScopedEnvVar guardConfig(L"PC_COMPAT_CONFIG_PATH");
    const ScopedEnvVar guardForceFallback(L"PC_COMPAT_FSR_XBOX_FORCE_FALLBACK");
    const ScopedEnvVar guardSharpness(L"PC_COMPAT_FSR_SHARPNESS");
    const ScopedEnvVar guardBenchmarkOff(L"PC_COMPAT_BENCHMARK_UPSCALER_OFF");
    const ScopedEnvVar guardTelemetry(L"PC_COMPAT_TELEMETRY_FILE");

    const std::filesystem::path loaderPath = buildDir / L"amd_fidelityfx_loader_xbox.dll";
    const auto config = buildDir / L"upscaler_shared_config_test.ini";
    std::error_code ec;
    std::filesystem::remove(config, ec);

    struct EnvCase {
        const char* name;
        const wchar_t* upscalerMode;
        const wchar_t* upscalerQuality;
        const wchar_t* forceFallback;
        pc_compat::ffx_xbox::FsrControlMode expectedMode;
        pc_compat::ffx_xbox::FsrQualityPreset expectedQuality;
        uint32_t expectedForceFallback;
        const wchar_t* expectedEnvModeAfterAttach;
        const wchar_t* benchmarkOff = nullptr;
    };

    const EnvCase cases[] = {
        {
            "canonical_fsr_ultra_perf",
            L"FSR", L"UltraPerformance", nullptr,
            pc_compat::ffx_xbox::FsrControlMode::Fsr,
            pc_compat::ffx_xbox::FsrQualityPreset::UltraPerformance,
            0u, L"FSR",
        },
        {
            "case_insensitive_off_native_trimmed",
            L" off ", L" native ", nullptr,
            pc_compat::ffx_xbox::FsrControlMode::Off,
            pc_compat::ffx_xbox::FsrQualityPreset::NativeAA,
            0u, L" off ",
        },
        {
            "auto_resolves_to_fsr_and_balanced",
            L"auto", L"Balanced", nullptr,
            pc_compat::ffx_xbox::FsrControlMode::Auto,
            pc_compat::ffx_xbox::FsrQualityPreset::Balanced,
            0u, L"auto",
        },
        {
            "bypass_preserved_with_perf_and_force_fallback",
            L"Bypass", L"Performance", L"1",
            pc_compat::ffx_xbox::FsrControlMode::Bypass,
            pc_compat::ffx_xbox::FsrQualityPreset::Performance,
            1u, L"Bypass",
        },
        {
            "default_unset_resolves_to_auto_quality_fsr",
            nullptr, nullptr, nullptr,
            pc_compat::ffx_xbox::FsrControlMode::Auto,
            pc_compat::ffx_xbox::FsrQualityPreset::Quality,
            0u, L"",
        },
        {
            "benchmark_exact_one_locks_off",
            L"FSR", nullptr, nullptr,
            pc_compat::ffx_xbox::FsrControlMode::Off,
            pc_compat::ffx_xbox::FsrQualityPreset::Quality,
            0u, L"FSR", L"1",
        },
        {
            "benchmark_true_does_not_lock",
            L"FSR", nullptr, nullptr,
            pc_compat::ffx_xbox::FsrControlMode::Fsr,
            pc_compat::ffx_xbox::FsrQualityPreset::Quality,
            0u, L"FSR", L"true",
        },
        {
            "benchmark_padded_one_does_not_lock",
            L"FSR", nullptr, nullptr,
            pc_compat::ffx_xbox::FsrControlMode::Fsr,
            pc_compat::ffx_xbox::FsrQualityPreset::Quality,
            0u, L"FSR", L"1 ",
        },
    };

    for (const EnvCase& tc : cases) {
        CHECK(::GetModuleHandleW(L"amd_fidelityfx_loader_xbox.dll") == nullptr);
        CHECK(::SetEnvironmentVariableW(L"PC_COMPAT_TELEMETRY_FILE", nullptr) != FALSE);
        CHECK(::SetEnvironmentVariableW(L"PC_COMPAT_BENCHMARK_UPSCALER_OFF", tc.benchmarkOff) != FALSE);
        CHECK(::SetEnvironmentVariableW(L"PC_COMPAT_CONFIG_PATH", config.c_str()) != FALSE);
        CHECK(::SetEnvironmentVariableW(L"PC_COMPAT_FSR_SHARPNESS", nullptr) != FALSE);
        CHECK(::SetEnvironmentVariableW(L"PC_COMPAT_UPSCALER_MODE", tc.upscalerMode) != FALSE);
        CHECK(::SetEnvironmentVariableW(L"PC_COMPAT_UPSCALER_QUALITY", tc.upscalerQuality) != FALSE);
        CHECK(::SetEnvironmentVariableW(L"PC_COMPAT_FSR_XBOX_FORCE_FALLBACK", tc.forceFallback) != FALSE);

        HMODULE mod = ::LoadLibraryExW(loaderPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        CHECK(mod != nullptr);
        if (mod) {
            auto queryStatus = reinterpret_cast<pc_compat::ffx_xbox::PfnPcCompatFfxQueryStatus>(
                ::GetProcAddress(mod, "PcCompatFfxQueryStatus"));
            CHECK(queryStatus != nullptr);
            if (queryStatus) {
                pc_compat::ffx_xbox::FfxQueryDescPcCompatStatus status{};
                status.structSize = static_cast<uint32_t>(sizeof(status));
                CHECK(queryStatus(&status) != 0);
                CHECK(status.attached == 1u);
                CHECK(status.configuredMode == static_cast<uint32_t>(tc.expectedMode));
                CHECK(status.configuredQuality == static_cast<uint32_t>(tc.expectedQuality));
                CHECK(status.forceFallback == tc.expectedForceFallback);
            }
            CHECK(ReadEnvString(L"PC_COMPAT_UPSCALER_MODE") == tc.expectedEnvModeAfterAttach);
            CHECK(::FreeLibrary(mod) != FALSE);
        }
        CHECK(::GetModuleHandleW(L"amd_fidelityfx_loader_xbox.dll") == nullptr);
        std::printf("  [env:%s] verified.\n", tc.name);
    }

    constexpr char kSharedSettings[] =
        "[Upscaler]\nupscalerMode=Off\nupscalerQuality=Balanced\n"
        "fsrSharpness=0.27\nrtPoolOverrideMb=640\n[Launcher]\nfsrSharpness=0.51\n";
    std::ofstream(config, std::ios::binary) << kSharedSettings;
    CHECK(::SetEnvironmentVariableW(L"PC_COMPAT_BENCHMARK_UPSCALER_OFF", nullptr) != FALSE);
    CHECK(::SetEnvironmentVariableW(L"PC_COMPAT_UPSCALER_MODE", L"Auto") != FALSE);
    pc_compat::RuntimeConfig appSettings{};
    appSettings.upscalerMode = pc_compat::UpscalerMode::FSR;
    pc_compat::ApplyEnvOverrides(appSettings);
    CHECK(appSettings.upscalerMode == pc_compat::UpscalerMode::FSR);
    LoadedShim shim;
    CHECK(shim.Load(loaderPath));
    if (shim.mod) {
        using namespace pc_compat::ffx_xbox;
        FfxQueryDescPcCompatStatus result{};
        result.header.type = kFfxApiQueryDescTypePcCompatStatus;
        result.structSize = sizeof(result);
        CHECK(shim.Query(nullptr, &result.header) == FFX_API_RETURN_OK);
        CHECK(result.configuredMode == static_cast<uint32_t>(FsrControlMode::Off));
        CHECK(result.configuredQuality == static_cast<uint32_t>(FsrQualityPreset::Balanced));
        CHECK(std::abs(result.sharpnessOverride - 0.27f) < 1e-5f);

        FfxConfigureDescPcCompatControl change{};
        change.header.type = kFfxApiConfigureDescTypePcCompatControl;
        change.structSize = sizeof(change);
        change.updateMask = kFsrControlUpdateSharpness | kFsrControlUpdatePersistConfig;
        change.sharpnessOverride = -1.0f;
        CHECK(shim.Configure(nullptr, &change.header) == FFX_API_RETURN_OK);
        std::ifstream file(config, std::ios::binary);
        const std::string saved((std::istreambuf_iterator<char>(file)), {});
        CHECK(saved.find("fsrSharpness=default") != std::string::npos);
        CHECK(saved.find("rtPoolOverrideMb=640") != std::string::npos);
        CHECK(saved.find("[Launcher]\nfsrSharpness=0.51") != std::string::npos);
        CHECK(ReadEnvString(L"PC_COMPAT_UPSCALER_MODE") == L"Auto");
    }
    std::filesystem::remove(config, ec);
}

void RunQueryTests(const LoadedShim& shim, ID3D12Device* hwDevice)
{
    std::printf("[TEST 2] ffxQuery verification (versions, ratios, resolutions, jitter, Xbox 0x10009)...\n");

    ComPtr<MockScarlettDevice> mockDev;
    mockDev.Attach(new MockScarlettDevice(hwDevice));

    uint64_t verCount = 0u;
    ffxQueryDescGetVersions qVerCount{};
    qVerCount.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    qVerCount.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    qVerCount.device = mockDev.Get();
    qVerCount.outputCount = &verCount;
    CHECK(shim.Query(nullptr, &qVerCount.header) == FFX_API_RETURN_OK);
    CHECK(verCount >= 1u);
    CHECK(mockDev->unwrapCount.load() >= 1u);

    std::vector<uint64_t> ids(static_cast<size_t>(verCount), 0u);
    std::vector<const char*> names(static_cast<size_t>(verCount), nullptr);
    uint64_t outCount = verCount;
    ffxQueryDescGetVersions qVerList = qVerCount;
    qVerList.outputCount = &outCount;
    qVerList.versionIds = ids.data();
    qVerList.versionNames = names.data();
    CHECK(shim.Query(nullptr, &qVerList.header) == FFX_API_RETURN_OK);
    CHECK(outCount >= 1u && names[0] != nullptr);
    std::printf("  PC FSR provider[0]: id=0x%llX name=%s\n",
                static_cast<unsigned long long>(ids[0]), names[0]);

    float ratio = 0.0f;
    ffxQueryDescUpscaleGetUpscaleRatioFromQualityMode qRatio{};
    qRatio.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETUPSCALERATIOFROMQUALITYMODE;
    qRatio.qualityMode = FFX_UPSCALE_QUALITY_MODE_QUALITY;
    qRatio.pOutUpscaleRatio = &ratio;
    CHECK(shim.Query(nullptr, &qRatio.header) == FFX_API_RETURN_OK);
    CHECK(std::fabs(ratio - 1.5f) < 1e-3f);

    uint32_t rw = 0u, rh = 0u;
    ffxQueryDescUpscaleGetRenderResolutionFromQualityMode qRes{};
    qRes.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETRENDERRESOLUTIONFROMQUALITYMODE;
    qRes.displayWidth = 1920u;
    qRes.displayHeight = 1080u;
    qRes.qualityMode = FFX_UPSCALE_QUALITY_MODE_QUALITY;
    qRes.pOutRenderWidth = &rw;
    qRes.pOutRenderHeight = &rh;
    CHECK(shim.Query(nullptr, &qRes.header) == FFX_API_RETURN_OK);
    CHECK(rw == 1280u && rh == 720u);

    int32_t phases = 0;
    ffxQueryDescUpscaleGetJitterPhaseCount qPhase{};
    qPhase.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT;
    qPhase.renderWidth = 320u;
    qPhase.displayWidth = 480u;
    qPhase.pOutPhaseCount = &phases;
    CHECK(shim.Query(nullptr, &qPhase.header) == FFX_API_RETURN_OK);
    CHECK(phases == 18);

    // Fractional phase counts and negative jitter indices use the SDK's
    // truncation/remainder rules on the local arithmetic path.
    int32_t fractionalPhases = 0;
    ffxQueryDescUpscaleGetJitterPhaseCount qFractional = qPhase;
    qFractional.renderWidth = 4u;
    qFractional.displayWidth = 5u;
    qFractional.pOutPhaseCount = &fractionalPhases;
    CHECK(shim.Query(nullptr, &qFractional.header) == FFX_API_RETURN_OK);
    CHECK(fractionalPhases == 12);

    float jx = 99.0f, jy = 99.0f;
    ffxQueryDescUpscaleGetJitterOffset qJit{};
    qJit.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET;
    qJit.index = 1;
    qJit.phaseCount = phases;
    qJit.pOutX = &jx;
    qJit.pOutY = &jy;
    CHECK(shim.Query(nullptr, &qJit.header) == FFX_API_RETURN_OK);
    CHECK(jx >= -0.5f && jx <= 0.5f && jy >= -0.5f && jy <= 0.5f);
    qJit.index = 3;
    CHECK(shim.Query(nullptr, &qJit.header) == FFX_API_RETURN_OK);
    CHECK(jx == -0.375f && jy == -0.055555522441864014f);
    qJit.index = -1;
    CHECK(shim.Query(nullptr, &qJit.header) == FFX_API_RETURN_OK);
    CHECK(jx == -0.5f && jy == -0.5f);

    FfxApiEffectMemoryUsage v2Mem{};
    pc_compat::ffx_xbox::FfxQueryDescUpscaleGetGpuMemoryUsageV2 qMemV2{};
    qMemV2.header.type = pc_compat::ffx_xbox::kFfxApiQueryDescTypeUpscaleGetGpuMemoryUsageV2;
    qMemV2.device = mockDev.Get();
    qMemV2.maxRenderSize = {1280u, 720u};
    qMemV2.maxUpscaleSize = {1920u, 1080u};
    qMemV2.gpuMemoryUsageUpscaler = &v2Mem;
    CHECK(shim.Query(nullptr, &qMemV2.header) == FFX_API_RETURN_OK);
    CHECK(v2Mem.totalUsageInBytes > 0u);
    std::printf("  Queries PASS: ratio=%.2f render=%ux%u phases=%d jitter=(%.3f,%.3f) v2Mem=%llu B\n",
                ratio, rw, rh, phases, jx, jy, static_cast<unsigned long long>(v2Mem.totalUsageInBytes));
}

void RunUpscaleEndToEndTest(
    const char* label,
    const LoadedShim& shim,
    D3D12Harness& gpu,
    bool useScarlettMocks,
    bool nonUavOutputRt,
    bool expectRealPcSdk,
    bool omitDepthAndMv = false,
    DXGI_FORMAT depthStorage = DXGI_FORMAT_R32_FLOAT,
    float frameTimeDeltaMs = 16.6667f,
    bool destroyBeforeSubmit = false,
    bool packedHdr = false)
{
    const bool useTypelessDepthStencil = depthStorage != DXGI_FORMAT_R32_FLOAT;
    std::printf("[TEST %s] adapter='%ls' mocks=%d nonUavRt=%d omitDepthMv=%d typelessDS=%d...\n",
                label, gpu.adapterName.c_str(), useScarlettMocks ? 1 : 0, nonUavOutputRt ? 1 : 0,
                omitDepthAndMv ? 1 : 0, useTypelessDepthStencil ? 1 : 0);

    constexpr uint32_t kRenderW = 320u;
    constexpr uint32_t kRenderH = 180u;
    constexpr uint32_t kDisplayW = 480u;
    constexpr uint32_t kDisplayH = 270u;

    ComPtr<ID3D12Resource> castableColor;
    if (packedHdr) {
        ComPtr<ID3D12Device10> device10;
        D3D12_FEATURE_DATA_D3D12_OPTIONS12 caps{};
        if (FAILED(gpu.device.As(&device10)) || FAILED(gpu.device->CheckFeatureSupport(
                D3D12_FEATURE_D3D12_OPTIONS12, &caps, sizeof(caps))) || !caps.RelaxedFormatCastingSupported) {
            std::printf("  Skipped RGB9E5 cast case, adapter lacks relaxed format casting.\n");
            return;
        }
        D3D12_HEAP_PROPERTIES props{};
        props.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC1 desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = kRenderW;
        desc.Height = kRenderH;
        desc.DepthOrArraySize = 1u;
        desc.MipLevels = 1u;
        desc.Format = DXGI_FORMAT_R32_TYPELESS;
        desc.SampleDesc.Count = 1u;
        const DXGI_FORMAT castable[] = {DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_FLOAT,
                                       DXGI_FORMAT_R32_SINT, DXGI_FORMAT_R9G9B9E5_SHAREDEXP};
        CHECK(SUCCEEDED(device10->CreateCommittedResource3(
            &props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_BARRIER_LAYOUT_COMMON, nullptr, nullptr,
            _countof(castable), castable, IID_PPV_ARGS(&castableColor))));
        if (!castableColor) return;
    }

    ComPtr<MockScarlettDevice> mockDev;
    void* deviceArg = gpu.device.Get();
    if (useScarlettMocks) {
        mockDev.Attach(new MockScarlettDevice(gpu.device.Get()));
        deviceArg = mockDev.Get();
    }

    // Build standard Scarlett upscale context creation chain:
    //   0x10000 (Upscale) -> 0x01000002 (Xbox DX12 Backend) -> 0x1000B (Xbox UpscaleVersion)
    pc_compat::ffx_xbox::FfxCreateContextDescUpscaleVersion xboxVer{};
    xboxVer.header.type = pc_compat::ffx_xbox::kFfxApiCreateContextDescTypeUpscaleVersion;
    xboxVer.header.pNext = nullptr;
    xboxVer.version = 0x01001001u;

    ffxCreateBackendDX12Desc xboxBackend{};
    xboxBackend.header.type = pc_compat::ffx_xbox::kFfxApiCreateContextDescTypeBackendDx12Xbox;
    xboxBackend.header.pNext = &xboxVer.header;
    xboxBackend.device = static_cast<ID3D12Device*>(deviceArg);

    ffxCreateContextDescUpscale createDesc{};
    createDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    createDesc.header.pNext = &xboxBackend.header;
    // Include an unsupported high Xbox flag bit (1 << 12) to verify sanitization!
    createDesc.flags =
        FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE |
        FFX_UPSCALE_ENABLE_DEPTH_INVERTED |
        FFX_UPSCALE_ENABLE_DEPTH_INFINITE |
        FFX_UPSCALE_ENABLE_AUTO_EXPOSURE |
        (1u << 12);
    createDesc.maxRenderSize = {kRenderW, kRenderH};
    createDesc.maxUpscaleSize = {kDisplayW, kDisplayH};

    ffxContext ctx = nullptr;
    CHECK(shim.CreateContext(&ctx, &createDesc.header, nullptr) == FFX_API_RETURN_OK);
    CHECK(ctx != nullptr);
    if (useScarlettMocks) {
        CHECK(mockDev->unwrapCount.load() >= 1u);
    }

    ffxQueryGetProviderVersion prov{};
    prov.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    CHECK(shim.Query(&ctx, &prov.header) == FFX_API_RETURN_OK);
    CHECK(prov.versionName != nullptr && prov.versionName[0] != '\0');
    if (expectRealPcSdk) {
        CHECK(std::string(prov.versionName).find("fallback") == std::string::npos);
    }
    std::printf("  Active provider: id=0x%llX name=%s\n",
                static_cast<unsigned long long>(prov.versionId), prov.versionName);

    FfxApiEffectMemoryUsage memUsage{};
    ffxQueryDescUpscaleGetGPUMemoryUsage qMem{};
    qMem.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GPU_MEMORY_USAGE;
    qMem.gpuMemoryUsageUpscaler = &memUsage;
    CHECK(shim.Query(&ctx, &qMem.header) == FFX_API_RETURN_OK);
    CHECK(memUsage.totalUsageInBytes > 0u);

    // Only a real temporal provider implements these configuration keys.
    if (expectRealPcSdk) {
        float velFactor = 0.5f;
        ffxConfigureDescUpscaleKeyValue kvPc{};
        kvPc.header.type = FFX_API_CONFIGURE_DESC_TYPE_UPSCALE_KEYVALUE;
        kvPc.key = FFX_API_CONFIGURE_UPSCALE_KEY_FVELOCITYFACTOR;
        kvPc.ptr = &velFactor;
        CHECK(shim.Configure(&ctx, &kvPc.header) == FFX_API_RETURN_OK);
    }

    // Create textures:
    // If useScarlettMocks is true, keep ALL native resources in D3D12_RESOURCE_STATE_COMMON
    // (simulating d3d12_xs's COMMON-resting invariant) while still passing Xbox states 0xC/0x2!
    const D3D12_RESOURCE_STATES inputRestState = useScarlettMocks
        ? D3D12_RESOURCE_STATE_COMMON
        : (D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    const D3D12_RESOURCE_STATES outputRestState = useScarlettMocks
        ? D3D12_RESOURCE_STATE_COMMON
        : (nonUavOutputRt ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    auto texColor = castableColor ? std::move(castableColor) : gpu.CreateTex2D(
        kRenderW, kRenderH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_NONE, inputRestState);
    auto texDepth = gpu.CreateTex2D(
        kRenderW, kRenderH,
        depthStorage,
        useTypelessDepthStencil ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_NONE,
        inputRestState);
    auto texMv = gpu.CreateTex2D(kRenderW, kRenderH, DXGI_FORMAT_R16G16_FLOAT,
                                 D3D12_RESOURCE_FLAG_NONE, inputRestState);
    auto texReactive = gpu.CreateTex2D(kRenderW, kRenderH, DXGI_FORMAT_R8_UNORM,
                                       D3D12_RESOURCE_FLAG_NONE, inputRestState);
    auto texOutput = gpu.CreateTex2D(
        kDisplayW, kDisplayH, DXGI_FORMAT_R16G16B16A16_FLOAT,
        nonUavOutputRt ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
        outputRestState);

    std::vector<uint16_t> hdrData, mvData;
    std::vector<float> depthData;
    std::vector<uint8_t> reactData;
    BuildTestPatternData(kRenderW, kRenderH, hdrData, depthData, mvData, reactData);
    if (packedHdr) {
        // The reference pattern is in [0, 2), so exponent 16 uses mantissas in units of 1/256.
        std::vector<uint32_t> packed(static_cast<size_t>(kRenderW) * kRenderH);
        for (size_t i = 0; i < packed.size(); ++i) {
            const auto r = static_cast<uint32_t>(std::lround(HalfToFloat(hdrData[i * 4u]) * 256.0f));
            const auto g = static_cast<uint32_t>(std::lround(HalfToFloat(hdrData[i * 4u + 1u]) * 256.0f));
            const auto b = static_cast<uint32_t>(std::lround(HalfToFloat(hdrData[i * 4u + 2u]) * 256.0f));
            packed[i] = (16u << 27u) | (b << 18u) | (g << 9u) | r;
        }
        gpu.UploadTex2D(texColor.Get(), inputRestState, packed.data(), kRenderW * 4u, kRenderH);
    } else {
        gpu.UploadTex2D(texColor.Get(), inputRestState, hdrData.data(), kRenderW * 8u, kRenderH);
    }
    if (!useTypelessDepthStencil) {
        gpu.UploadTex2D(texDepth.Get(), inputRestState, depthData.data(), kRenderW * 4u, kRenderH);
    } else {
        // Clear only the depth plane to Reverse-Z depth 0.5.
        D3D12_DESCRIPTOR_HEAP_DESC dsvHd{};
        dsvHd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        dsvHd.NumDescriptors = 1u;
        ComPtr<ID3D12DescriptorHeap> dsvHeap;
        CHECK(SUCCEEDED(gpu.device->CreateDescriptorHeap(&dsvHd, IID_PPV_ARGS(&dsvHeap))));
        D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
        dsvDesc.Format = depthStorage == DXGI_FORMAT_R24G8_TYPELESS
            ? DXGI_FORMAT_D24_UNORM_S8_UINT : DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        gpu.device->CreateDepthStencilView(texDepth.Get(), &dsvDesc, dsvHeap->GetCPUDescriptorHandleForHeapStart());
        gpu.ResetList();
        D3D12_RESOURCE_BARRIER toDsv{};
        toDsv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toDsv.Transition = {texDepth.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            inputRestState, D3D12_RESOURCE_STATE_DEPTH_WRITE};
        gpu.cmdList->ResourceBarrier(1u, &toDsv);
        gpu.cmdList->ClearDepthStencilView(dsvHeap->GetCPUDescriptorHandleForHeapStart(),
                                           D3D12_CLEAR_FLAG_DEPTH, 0.5f, 0u, 0u, nullptr);
        std::swap(toDsv.Transition.StateBefore, toDsv.Transition.StateAfter);
        gpu.cmdList->ResourceBarrier(1u, &toDsv);
        gpu.ExecuteAndWait();
    }
    gpu.UploadTex2D(texMv.Get(), inputRestState, mvData.data(), kRenderW * 4u, kRenderH);
    gpu.UploadTex2D(texReactive.Get(), inputRestState, reactData.data(), kRenderW, kRenderH);

    ComPtr<MockScarlettResource> mColor, mDepth, mMv, mReact, mOutput;
    ComPtr<MockScarlettCommandList> mCmd;
    if (useScarlettMocks) {
        mColor.Attach(new MockScarlettResource(texColor.Get(),
            packedHdr ? DXGI_FORMAT_R9G9B9E5_SHAREDEXP : DXGI_FORMAT_R16G16B16A16_FLOAT));
        mDepth.Attach(new MockScarlettResource(texDepth.Get()));
        mMv.Attach(new MockScarlettResource(texMv.Get()));
        mReact.Attach(new MockScarlettResource(texReactive.Get()));
        mOutput.Attach(new MockScarlettResource(texOutput.Get()));
        mCmd.Attach(new MockScarlettCommandList(gpu.cmdList.Get(), TRUE));
    }

    int32_t phases = 18;
    ffxQueryDescUpscaleGetJitterPhaseCount qPhase{};
    qPhase.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT;
    qPhase.renderWidth = kRenderW;
    qPhase.displayWidth = kDisplayW;
    qPhase.pOutPhaseCount = &phases;
    CHECK(shim.Query(&ctx, &qPhase.header) == FFX_API_RETURN_OK);

    const uint32_t kNumFrames = 4u;
    for (uint32_t frame = 0u; frame < kNumFrames; ++frame) {
        float jx = 0.0f, jy = 0.0f;
        ffxQueryDescUpscaleGetJitterOffset qJit{};
        qJit.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET;
        qJit.index = static_cast<int32_t>(frame);
        qJit.phaseCount = phases;
        qJit.pOutX = &jx;
        qJit.pOutY = &jy;
        CHECK(shim.Query(&ctx, &qJit.header) == FFX_API_RETURN_OK);

        gpu.ResetList();

        ffxDispatchDescUpscale disp{};
        disp.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
        disp.commandList = useScarlettMocks ? static_cast<void*>(mCmd.Get()) : static_cast<void*>(gpu.cmdList.Get());

        // Populate resources using exact Xbox states (0xC for inputs, 0x2 for output/reactive)
        disp.color.resource = useScarlettMocks ? static_cast<void*>(mColor.Get()) : static_cast<void*>(texColor.Get());
        disp.color.state = FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ;
        // Exercise both the caller hint and the original format on the proxy.
        if (packedHdr && (!useScarlettMocks || frame % 2u == 0u)) {
            disp.color.description.format = FFX_API_SURFACE_FORMAT_R9G9B9E5_SHAREDEXP;
        }
        if (!omitDepthAndMv) {
            disp.depth.resource = useScarlettMocks ? static_cast<void*>(mDepth.Get()) : static_cast<void*>(texDepth.Get());
            disp.depth.state = FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ;
            disp.motionVectors.resource = useScarlettMocks ? static_cast<void*>(mMv.Get()) : static_cast<void*>(texMv.Get());
            disp.motionVectors.state = FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ;
        }
        disp.reactive.resource = useScarlettMocks ? static_cast<void*>(mReact.Get()) : static_cast<void*>(texReactive.Get());
        disp.reactive.state = FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ;
        disp.output.resource = useScarlettMocks ? static_cast<void*>(mOutput.Get()) : static_cast<void*>(texOutput.Get());
        disp.output.state = nonUavOutputRt ? FFX_API_RESOURCE_STATE_RENDER_TARGET : FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;

        disp.jitterOffset = {jx, jy};
        disp.motionVectorScale = {static_cast<float>(kRenderW), static_cast<float>(kRenderH)};
        disp.renderSize = {kRenderW, kRenderH};
        disp.upscaleSize = {kDisplayW, kDisplayH};
        disp.enableSharpening = true;
        disp.sharpness = 0.5f;
        disp.frameTimeDelta = frameTimeDeltaMs;
        disp.preExposure = 1.0f;
        disp.reset = (frame == 0u);
        // Reverse-Z depth contract: near holds far plane, far holds near plane
        disp.cameraNear = 10000.0f;
        disp.cameraFar = 0.15f;
        disp.cameraFovAngleVertical = 1.0471976f;
        disp.viewSpaceToMetersFactor = 0.0f;

        CHECK(shim.Dispatch(&ctx, &disp.header) == FFX_API_RETURN_OK);
        if (destroyBeforeSubmit && frame + 1u == kNumFrames) {
            CHECK(mCmd && !mCmd->retainedObjects.empty());
            CHECK(shim.DestroyContext(&ctx, nullptr) == FFX_API_RETURN_OK);
            CHECK(ctx == nullptr);
        }
        gpu.ExecuteAndWait();
        if (mCmd) mCmd->retainedObjects.clear();
    }

    if (useScarlettMocks) {
        CHECK(mCmd->unwrapCount.load() == kNumFrames);
        CHECK(mCmd->interfaceQueryCount.load() == kNumFrames);
        CHECK(mCmd->beforeCount.load() == kNumFrames);
        CHECK(mCmd->afterCount.load() == kNumFrames);
        CHECK(mCmd->upscaleOutputCount.load() == kNumFrames);
        CHECK(mCmd->upscaleOutputInsidePassCount.load() == kNumFrames);
        CHECK(mCmd->lastColorIn == texColor.Get());
        CHECK(mCmd->lastOutputOut == texOutput.Get());
        CHECK(mCmd->lastOutputFmt == DXGI_FORMAT_R16G16B16A16_FLOAT);
        CHECK(mCmd->lastOutW == kDisplayW);
        CHECK(mCmd->lastOutH == kDisplayH);
        CHECK(mCmd->lastKeepAliveScratch == nullptr);
        CHECK(mColor->unwrapCount.load() == kNumFrames);
        CHECK(mColor->formatQueryCount.load() == (packedHdr ? kNumFrames / 2u : 0u));
        if (!omitDepthAndMv) {
            CHECK(mDepth->unwrapCount.load() == kNumFrames);
            CHECK(mMv->unwrapCount.load() == kNumFrames);
        }
        CHECK(mReact->unwrapCount.load() == kNumFrames);
        CHECK(mOutput->unwrapCount.load() == kNumFrames);
    }

    const std::vector<float> rgba = gpu.ReadbackRgba16f(texOutput.Get(), outputRestState, kDisplayW, kDisplayH);
    const ImageStats stats = AnalyzeCheckerboardOutput(rgba, kDisplayW, kDisplayH);
    std::printf("  Output stats: nonFinite=%u min=%.3f max=%.3f brightMean=%.3f darkMean=%.3f contrast=%.2fx\n",
                stats.nonFiniteCount, stats.minLuma, stats.maxLuma,
                stats.brightMean, stats.darkMean,
                stats.brightMean / std::max(stats.darkMean, 1e-4f));

    CHECK(stats.nonFiniteCount == 0u);
    CHECK(stats.brightMean > 1.0f);
    CHECK(stats.darkMean < 0.30f);
    CHECK(stats.brightMean > stats.darkMean * 5.0f);

    if (ctx) CHECK(shim.DestroyContext(&ctx, nullptr) == FFX_API_RETURN_OK);
    CHECK(ctx == nullptr);

    const uint32_t dbgErrors = gpu.DrainDebugErrors(label);
    std::printf("  D3D12 Debug Layer errors: %u\n", dbgErrors);
    CHECK(dbgErrors == 0u);
}

void RunExternalPassBindingsTests(D3D12Harness& gpu)
{
    std::printf("[TEST 4A] Failed external pass queries clear all bindings.\n");
    ComPtr<MockScarlettCommandList> list;
    list.Attach(new MockScarlettCommandList(gpu.cmdList.Get(), TRUE));
    pc_compat::ScarlettExternalPassBindings bindings;
    const auto cleared = [&] {
        return !bindings.context && !bindings.native && !bindings.notifier &&
            !bindings.resourceScope && !bindings.recordingLifetime;
    };

    CHECK(pc_compat::TryQueryScarlettExternalPassContext(list.Get(), bindings));
    CHECK(bindings.native.Get() == gpu.cmdList.Get() && bindings.recordingLifetime);
    list->viewResult = E_FAIL;
    CHECK(!pc_compat::TryQueryScarlettExternalPassContext(list.Get(), bindings));
    CHECK(cleared());

    list->viewResult = S_OK;
    list->omitRecordingLifetime = true;
    CHECK(!pc_compat::TryQueryScarlettExternalPassContext(list.Get(), bindings));
    CHECK(cleared());

    CHECK(pc_compat::TryQueryScarlettExternalPassContext(gpu.cmdList.Get(), bindings));
    CHECK(!bindings.context && bindings.native.Get() == gpu.cmdList.Get());
}

std::string ReadTextFile(const std::filesystem::path& path)
{
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        return {};
    }
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

std::string ExtractTelemetryValue(const std::string& line, const std::string& key)
{
    const std::string needle = " " + key + "=";
    const size_t pos = line.find(needle);
    if (pos == std::string::npos) {
        return {};
    }
    const size_t start = pos + needle.size();
    if (key == "dll") {
        size_t end = line.find_first_of("\r\n", start);
        return (end == std::string::npos) ? line.substr(start) : line.substr(start, end - start);
    }
    size_t end = line.find_first_of(" \r\n", start);
    return (end == std::string::npos) ? line.substr(start) : line.substr(start, end - start);
}

void RunHwRejectsSilentFallbackTest(
    const char* label,
    const LoadedShim& shim,
    D3D12Harness& hwGpu,
    const std::filesystem::path& telSiblingFile)
{
    std::printf("[TEST %s] verifying production HW GPU rejects silent fallback (missing depth/MV)...\n", label);
    constexpr uint32_t kRenderW = 320u;
    constexpr uint32_t kRenderH = 180u;
    constexpr uint32_t kDisplayW = 480u;
    constexpr uint32_t kDisplayH = 270u;

    ComPtr<MockScarlettDevice> mockDev;
    mockDev.Attach(new MockScarlettDevice(hwGpu.device.Get()));

    ffxCreateBackendDX12Desc xboxBackend{};
    xboxBackend.header.type = pc_compat::ffx_xbox::kFfxApiCreateContextDescTypeBackendDx12Xbox;
    xboxBackend.device = reinterpret_cast<ID3D12Device*>(mockDev.Get());

    ffxCreateContextDescUpscale createDesc{};
    createDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    createDesc.header.pNext = &xboxBackend.header;
    createDesc.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_DEPTH_INVERTED;
    createDesc.maxRenderSize = {kRenderW, kRenderH};
    createDesc.maxUpscaleSize = {kDisplayW, kDisplayH};

    ffxContext ctx = nullptr;
    CHECK(shim.CreateContext(&ctx, &createDesc.header, nullptr) == FFX_API_RETURN_OK);
    CHECK(ctx != nullptr);

    auto texColor = hwGpu.CreateTex2D(
        kRenderW, kRenderH, DXGI_FORMAT_R16G16B16A16_FLOAT,
        D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
    auto texOutput = hwGpu.CreateTex2D(
        kDisplayW, kDisplayH, DXGI_FORMAT_R16G16B16A16_FLOAT,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);

    ComPtr<MockScarlettResource> mColor, mOutput;
    mColor.Attach(new MockScarlettResource(texColor.Get()));
    mOutput.Attach(new MockScarlettResource(texOutput.Get()));
    ComPtr<MockScarlettCommandList> mCmd;
    mCmd.Attach(new MockScarlettCommandList(hwGpu.cmdList.Get(), TRUE));

    hwGpu.ResetList();
    ffxDispatchDescUpscale disp{};
    disp.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    disp.commandList = mCmd.Get();
    disp.color.resource = mColor.Get();
    disp.color.state = FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ;
    disp.output.resource = mOutput.Get();
    disp.output.state = FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
    disp.renderSize = {kRenderW, kRenderH};
    disp.upscaleSize = {kDisplayW, kDisplayH};
    disp.frameTimeDelta = 16.6667f;
    disp.preExposure = 1.0f;
    disp.reset = true;

    CHECK(shim.Dispatch(&ctx, &disp.header) == FFX_API_RETURN_ERROR_PARAMETER);
    hwGpu.ExecuteAndWait();

    const std::string tel = ReadTextFile(telSiblingFile);
    CHECK(ExtractTelemetryValue(tel, "dispatch_fb_ok") == "0");
    CHECK(ExtractTelemetryValue(tel, "dispatch_fail") == "1");
    CHECK(ExtractTelemetryValue(tel, "last_fail_stage") == "dispatch_missing_inputs");

    CHECK(shim.DestroyContext(&ctx, nullptr) == FFX_API_RETURN_OK);
    CHECK(ctx == nullptr);
    CHECK(hwGpu.DrainDebugErrors(label) == 0u);
}

void RunDynamicResFallbackAndConcurrencyTest(const LoadedShim& shim, D3D12Harness& warpGpu)
{
    std::printf("[TEST 7] Dynamic-res fallback UV clamp & concurrent query/configure stress...\n");
    constexpr uint32_t kTexW = 320u;
    constexpr uint32_t kTexH = 180u;
    constexpr uint32_t kDynW = 160u;
    constexpr uint32_t kDynH = 90u;
    constexpr uint32_t kOutW = 240u;
    constexpr uint32_t kOutH = 135u;

    ffxCreateBackendDX12Desc backend{};
    backend.header.type = pc_compat::ffx_xbox::kFfxApiCreateContextDescTypeBackendDx12Xbox;
    backend.device = warpGpu.device.Get();

    ffxCreateContextDescUpscale createDesc{};
    createDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    createDesc.header.pNext = &backend.header;
    createDesc.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION;
    createDesc.maxRenderSize = {kTexW, kTexH};
    createDesc.maxUpscaleSize = {kOutW, kOutH};

    // WARP can support the temporal SDK on recent Windows builds.
    // Force spatial fallback so this test actually exercises that provider.
    pc_compat::ffx_xbox::FfxConfigureDescPcCompatControl force{};
    force.header.type = pc_compat::ffx_xbox::kFfxApiConfigureDescTypePcCompatControl;
    force.structSize = sizeof(force);
    force.updateMask = pc_compat::ffx_xbox::kFsrControlUpdateForceFallback;
    force.forceFallback = 1u;
    CHECK(shim.Configure(nullptr, &force.header) == FFX_API_RETURN_OK);
    ffxContext ctx = nullptr;
    CHECK(shim.CreateContext(&ctx, &createDesc.header, nullptr) == FFX_API_RETURN_OK);
    CHECK(ctx != nullptr);

    // Fill active top-left (kDynW x kDynH) with uniform 0.25 and outside with bright 50.0 sentinel.
    // Hardware SampleLevel with dynamic-res UV clamping must never bleed the 50.0 sentinel into output!
    std::vector<uint16_t> colorData(static_cast<size_t>(kTexW) * kTexH * 4u, 0u);
    for (uint32_t y = 0u; y < kTexH; ++y) {
        for (uint32_t x = 0u; x < kTexW; ++x) {
            const float v = (x < kDynW && y < kDynH) ? 0.25f : 50.0f;
            const size_t idx = (static_cast<size_t>(y) * kTexW + x) * 4u;
            colorData[idx + 0u] = FloatToHalf(v);
            colorData[idx + 1u] = FloatToHalf(v);
            colorData[idx + 2u] = FloatToHalf(v);
            colorData[idx + 3u] = FloatToHalf(1.0f);
        }
    }

    auto texColor = warpGpu.CreateTex2D(kTexW, kTexH, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                        D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
    auto texOut = warpGpu.CreateTex2D(kOutW, kOutH, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    warpGpu.UploadTex2D(texColor.Get(), D3D12_RESOURCE_STATE_COMMON, colorData.data(), kTexW * 8u, kTexH);

    // Unsupported operations must fail rather than claim work or state changes.
    ffxConfigureDescUpscaleKeyValue unknownKey{};
    unknownKey.header.type = FFX_API_CONFIGURE_DESC_TYPE_UPSCALE_KEYVALUE;
    unknownKey.key = 99u;
    CHECK(shim.Configure(&ctx, &unknownKey.header) == FFX_API_RETURN_ERROR_PARAMETER);
    ffxConfigureDescHeader unknownDesc{};
    unknownDesc.type = 0x7fff1234u;
    CHECK(shim.Configure(&ctx, &unknownDesc) == FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE);

    auto reactiveOut = warpGpu.CreateTex2D(kDynW, kDynH, DXGI_FORMAT_R8_UNORM,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    warpGpu.ResetList();
    ffxDispatchDescUpscaleGenerateReactiveMask reactive{};
    reactive.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE_GENERATEREACTIVEMASK;
    reactive.commandList = warpGpu.cmdList.Get();
    reactive.colorOpaqueOnly.resource = texColor.Get();
    reactive.colorPreUpscale.resource = texColor.Get();
    reactive.outReactive.resource = reactiveOut.Get();
    reactive.renderSize = {kDynW, kDynH};
    CHECK(shim.Dispatch(&ctx, &reactive.header) == FFX_API_RETURN_NO_PROVIDER);
    ffxDispatchDescUpscale disp{};
    disp.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    disp.commandList = warpGpu.cmdList.Get();
    disp.color.resource = texColor.Get();
    disp.color.state = FFX_API_RESOURCE_STATE_COMMON;
    disp.output.resource = texOut.Get();
    disp.output.state = FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
    disp.renderSize = {kDynW, kDynH};
    disp.upscaleSize = {kOutW, kOutH};
    disp.enableSharpening = true;
    disp.sharpness = 0.75f;
    disp.frameTimeDelta = 16.6667f;
    disp.preExposure = 1.0f;
    disp.reset = true;
    CHECK(shim.Dispatch(&ctx, &disp.header) == FFX_API_RETURN_OK);
    warpGpu.ExecuteAndWait();

    const std::vector<float> rgba = warpGpu.ReadbackRgba16f(
        texOut.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kOutW, kOutH);
    float maxChannel = 0.0f;
    float minChannel = 1e9f;
    for (size_t i = 0u; i + 3u < rgba.size(); i += 4u) {
        maxChannel = std::max(maxChannel, std::max(rgba[i], std::max(rgba[i + 1u], rgba[i + 2u])));
        minChannel = std::min(minChannel, std::min(rgba[i], std::min(rgba[i + 1u], rgba[i + 2u])));
    }
    CHECK(minChannel >= 0.24f && maxChannel <= 0.26f);

    // Arithmetic jitter queries run alongside per-context Configure calls.
    std::atomic<uint32_t> mtFailures{0u};
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&, t]() {
            for (int iter = 0; iter < 500; ++iter) {
                float jx = 0.0f, jy = 0.0f;
                ffxQueryDescUpscaleGetJitterOffset qJit{};
                qJit.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET;
                qJit.index = (iter & 1) ? -(iter + t + 1) : (iter + t);
                qJit.phaseCount = 18;
                qJit.pOutX = &jx;
                qJit.pOutY = &jy;
                if (shim.Query((iter & 2) ? &ctx : nullptr, &qJit.header) != FFX_API_RETURN_OK ||
                    !std::isfinite(jx) || !std::isfinite(jy) ||
                    jx < -0.5f || jx > 0.5f || jy < -0.5f || jy > 0.5f) {
                    mtFailures.fetch_add(1u, std::memory_order_relaxed);
                }
                if ((iter & 7) == 0) {
                    float vel = 0.4f;
                    ffxConfigureDescUpscaleKeyValue kv{};
                    kv.header.type = FFX_API_CONFIGURE_DESC_TYPE_UPSCALE_KEYVALUE;
                    kv.key = FFX_API_CONFIGURE_UPSCALE_KEY_FVELOCITYFACTOR;
                    kv.ptr = &vel;
                    if (shim.Configure(&ctx, &kv.header) != FFX_API_RETURN_NO_PROVIDER) {
                        mtFailures.fetch_add(1u, std::memory_order_relaxed);
                    }
                }
            }
        });
    }
    for (auto& w : workers) {
        w.join();
    }
    CHECK(mtFailures.load() == 0u);

    CHECK(shim.DestroyContext(&ctx, nullptr) == FFX_API_RETURN_OK);
    force.forceFallback = 0u;
    CHECK(shim.Configure(nullptr, &force.header) == FFX_API_RETURN_OK);
    CHECK(warpGpu.DrainDebugErrors("7_DYNRES_FALLBACK") == 0u);
    std::printf("  Dynamic-res clamp [%.3f..%.3f] & 2000-iter MT query/configure PASS.\n",
                minChannel, maxChannel);
}

void RunDescriptorValidationTest(const LoadedShim& shim)
{
    std::printf("[TEST 8] Reject invalid descriptor chains and unimplemented queries...\n");
    // The last-error telemetry is sticky, so reject arithmetic overflow after
    // the earlier scenarios verify an error-free dispatch history.
    int32_t phases = 12;
    ffxQueryDescUpscaleGetJitterPhaseCount qPhase{};
    qPhase.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT;
    qPhase.renderWidth = 1u;
    qPhase.displayWidth = (std::numeric_limits<uint32_t>::max)();
    qPhase.pOutPhaseCount = &phases;
    CHECK(shim.Query(nullptr, &qPhase.header) == FFX_API_RETURN_ERROR_PARAMETER);
    CHECK(phases == 12);

    ffxContext context = nullptr;
    ffxCreateContextDescUpscale create{};
    create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    ffxApiHeader unknown{};
    unknown.type = 0x7fff1234u;
    create.header.pNext = &unknown;
    CHECK(shim.CreateContext(&context, &create.header, nullptr) == FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE);
    CHECK(context == nullptr);
    create.header.pNext = &create.header;
    CHECK(shim.CreateContext(&context, &create.header, nullptr) == FFX_API_RETURN_ERROR_PARAMETER);
    CHECK(context == nullptr);
    ffxCreateBackendDX12Desc backendA{}, backendB{};
    backendA.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backendB.header.type = pc_compat::ffx_xbox::kFfxApiCreateContextDescTypeBackendDx12Xbox;
    create.header.pNext = &backendA.header;
    backendA.header.pNext = &backendB.header;
    CHECK(shim.CreateContext(&context, &create.header, nullptr) == FFX_API_RETURN_ERROR_PARAMETER);
    CHECK(context == nullptr);

    pc_compat::ffx_xbox::FfxQueryDescUpscaleXboxExtendedA extension{};
    extension.header.type = pc_compat::ffx_xbox::kFfxApiQueryDescTypeUpscaleXboxExtendedA;
    extension.value0 = 123;
    extension.value1 = 456;
    CHECK(shim.Query(nullptr, &extension.header) == FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE);
    CHECK(extension.value0 == 123 && extension.value1 == 456);

    FfxApiEffectMemoryUsage usage{};
    ffxQueryDescUpscaleGetGPUMemoryUsage mem{};
    mem.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GPU_MEMORY_USAGE;
    mem.gpuMemoryUsageUpscaler = &usage;
    CHECK(shim.Query(nullptr, &mem.header) == FFX_API_RETURN_ERROR_PARAMETER);
}

void RunNonCommonInputStateAndReactiveMaskTest(
    const char* label,
    const LoadedShim& shim,
    D3D12Harness& hwGpu)
{
    std::printf("[TEST %s] non-COMMON input/output states, aliased reactive inputs, exposure 1x1 & exact state restore...\n",
                label);
    constexpr uint32_t kRenderW = 320u;
    constexpr uint32_t kRenderH = 180u;
    constexpr uint32_t kDisplayW = 480u;
    constexpr uint32_t kDisplayH = 270u;

    ComPtr<MockScarlettDevice> mockDev;
    mockDev.Attach(new MockScarlettDevice(hwGpu.device.Get()));

    ffxCreateBackendDX12Desc xboxBackend{};
    xboxBackend.header.type = pc_compat::ffx_xbox::kFfxApiCreateContextDescTypeBackendDx12Xbox;
    xboxBackend.device = static_cast<ID3D12Device*>(static_cast<void*>(mockDev.Get()));

    ffxCreateContextDescUpscale createDesc{};
    createDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    createDesc.header.pNext = &xboxBackend.header;
    createDesc.flags =
        FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE |
        FFX_UPSCALE_ENABLE_DEPTH_INVERTED |
        FFX_UPSCALE_ENABLE_DEPTH_INFINITE;
    createDesc.maxRenderSize = {kRenderW, kRenderH};
    createDesc.maxUpscaleSize = {kDisplayW, kDisplayH};

    ffxContext ctx = nullptr;
    CHECK(shim.CreateContext(&ctx, &createDesc.header, nullptr) == FFX_API_RETURN_OK);
    CHECK(ctx != nullptr);

    // Every input and output rests in a distinct non-COMMON, non-compute-readable (or non-UAV) state!
    const D3D12_RESOURCE_STATES colorRest = D3D12_RESOURCE_STATE_RENDER_TARGET;
    const D3D12_RESOURCE_STATES depthRest = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    const D3D12_RESOURCE_STATES mvRest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    const D3D12_RESOURCE_STATES expRest = D3D12_RESOURCE_STATE_COPY_DEST;
    const D3D12_RESOURCE_STATES reactRest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    const D3D12_RESOURCE_STATES outRest = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

    auto texColor = hwGpu.CreateTex2D(
        kRenderW, kRenderH, DXGI_FORMAT_R16G16B16A16_FLOAT,
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, colorRest);
    auto texDepth = hwGpu.CreateTex2D(
        kRenderW, kRenderH, DXGI_FORMAT_R32G8X24_TYPELESS,
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, depthRest);
    auto texMv = hwGpu.CreateTex2D(
        kRenderW, kRenderH, DXGI_FORMAT_R16G16_FLOAT,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, mvRest);
    auto texExposure = hwGpu.CreateTex2D(
        1u, 1u, DXGI_FORMAT_R32_FLOAT,
        D3D12_RESOURCE_FLAG_NONE, expRest);
    auto texReactive = hwGpu.CreateTex2D(
        kRenderW, kRenderH, DXGI_FORMAT_R8_UNORM,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, reactRest);
    auto texOutput = hwGpu.CreateTex2D(
        kDisplayW, kDisplayH, DXGI_FORMAT_R16G16B16A16_FLOAT,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, outRest);

    std::vector<uint16_t> hdrData, mvData;
    std::vector<float> depthData;
    std::vector<uint8_t> reactData;
    BuildTestPatternData(kRenderW, kRenderH, hdrData, depthData, mvData, reactData);
    hwGpu.UploadTex2D(texColor.Get(), colorRest, hdrData.data(), kRenderW * 8u, kRenderH);
    hwGpu.UploadTex2D(texMv.Get(), mvRest, mvData.data(), kRenderW * 4u, kRenderH);
    const float expVal = 1.0f;
    hwGpu.UploadTex2D(texExposure.Get(), expRest, &expVal, sizeof(float), 1u);
    hwGpu.UploadTex2D(texReactive.Get(), reactRest, reactData.data(), kRenderW, kRenderH);

    // Clear D32S8 depth plane to 0.5f and return to depthRest (PIXEL_SHADER_RESOURCE).
    {
        D3D12_DESCRIPTOR_HEAP_DESC dsvHd{};
        dsvHd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        dsvHd.NumDescriptors = 1u;
        ComPtr<ID3D12DescriptorHeap> dsvHeap;
        CHECK(SUCCEEDED(hwGpu.device->CreateDescriptorHeap(&dsvHd, IID_PPV_ARGS(&dsvHeap))));
        D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
        dsvDesc.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        hwGpu.device->CreateDepthStencilView(texDepth.Get(), &dsvDesc, dsvHeap->GetCPUDescriptorHandleForHeapStart());
        hwGpu.ResetList();
        D3D12_RESOURCE_BARRIER toDsv{};
        toDsv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toDsv.Transition = {texDepth.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            depthRest, D3D12_RESOURCE_STATE_DEPTH_WRITE};
        hwGpu.cmdList->ResourceBarrier(1u, &toDsv);
        hwGpu.cmdList->ClearDepthStencilView(dsvHeap->GetCPUDescriptorHandleForHeapStart(),
                                             D3D12_CLEAR_FLAG_DEPTH, 0.5f, 0u, 0u, nullptr);
        std::swap(toDsv.Transition.StateBefore, toDsv.Transition.StateAfter);
        hwGpu.cmdList->ResourceBarrier(1u, &toDsv);
        hwGpu.ExecuteAndWait();
    }

    ComPtr<MockScarlettResource> mColor, mDepth, mMv, mExp, mReact, mOutput;
    mColor.Attach(new MockScarlettResource(texColor.Get()));
    mDepth.Attach(new MockScarlettResource(texDepth.Get()));
    mMv.Attach(new MockScarlettResource(texMv.Get()));
    mExp.Attach(new MockScarlettResource(texExposure.Get()));
    mReact.Attach(new MockScarlettResource(texReactive.Get()));
    mOutput.Attach(new MockScarlettResource(texOutput.Get()));

    // commonResting=FALSE: notifier does NOT claim COMMON resting state; shim must transition & restore per-resource.
    ComPtr<MockScarlettCommandList> mCmd;
    mCmd.Attach(new MockScarlettCommandList(hwGpu.cmdList.Get(), FALSE));

    // Step 1: GenerateReactiveMask with aliased colorOpaqueOnly == colorPreUpscale in RENDER_TARGET state.
    hwGpu.ResetList();
    ffxDispatchDescUpscaleGenerateReactiveMask reactDesc{};
    reactDesc.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE_GENERATEREACTIVEMASK;
    reactDesc.commandList = mCmd.Get();
    reactDesc.colorOpaqueOnly.resource = mColor.Get();
    reactDesc.colorOpaqueOnly.state = FFX_API_RESOURCE_STATE_RENDER_TARGET;
    reactDesc.colorPreUpscale.resource = mColor.Get();
    reactDesc.colorPreUpscale.state = FFX_API_RESOURCE_STATE_RENDER_TARGET;
    reactDesc.outReactive.resource = mReact.Get();
    reactDesc.outReactive.state = FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
    reactDesc.renderSize = {kRenderW, kRenderH};
    reactDesc.scale = 1.0f;
    reactDesc.cutoffThreshold = 0.2f;
    reactDesc.binaryValue = 0.9f;
    reactDesc.flags = 0u;
    D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS msaa{
        DXGI_FORMAT_R32_UINT, 2u, D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE, 0u,
    };
    if (SUCCEEDED(hwGpu.device->CheckFeatureSupport(
            D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &msaa, sizeof(msaa))) && msaa.NumQualityLevels > 0u) {
        auto multisampledColor = hwGpu.CreateTex2DMips(
            kRenderW, kRenderH, 1u, msaa.Format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
            D3D12_RESOURCE_STATE_RENDER_TARGET, msaa.SampleCount);
        if (multisampledColor) {
            ComPtr<MockScarlettResource> multisampledProxy;
            multisampledProxy.Attach(new MockScarlettResource(
                multisampledColor.Get(), DXGI_FORMAT_R9G9B9E5_SHAREDEXP));
            auto unsupported = reactDesc;
            unsupported.colorOpaqueOnly.resource = multisampledProxy.Get();
            CHECK(shim.Dispatch(&ctx, &unsupported.header) == FFX_API_RETURN_ERROR_RUNTIME_ERROR);
            std::puts("  Verified multisampled RGB9E5 input rejected before unpack.");
        }
    } else {
        std::puts("  Skipped multisampled RGB9E5 input without R32_UINT MSAA support.");
    }
    CHECK(shim.Dispatch(&ctx, &reactDesc.header) == FFX_API_RETURN_OK);
    hwGpu.ExecuteAndWait();

    // Step 2: 3 frames of Upscale with all 6 resources in distinct non-COMMON states.
    for (uint32_t frame = 0u; frame < 3u; ++frame) {
        hwGpu.ResetList();
        ffxDispatchDescUpscale disp{};
        disp.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
        disp.commandList = mCmd.Get();
        disp.color.resource = mColor.Get();
        disp.color.state = FFX_API_RESOURCE_STATE_RENDER_TARGET;
        disp.depth.resource = mDepth.Get();
        disp.depth.state = FFX_API_RESOURCE_STATE_PIXEL_READ;
        disp.motionVectors.resource = mMv.Get();
        disp.motionVectors.state = FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
        disp.exposure.resource = mExp.Get();
        disp.exposure.state = FFX_API_RESOURCE_STATE_COPY_DEST;
        disp.reactive.resource = mReact.Get();
        disp.reactive.state = FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
        disp.output.resource = mOutput.Get();
        disp.output.state = FFX_API_RESOURCE_STATE_PIXEL_READ;
        disp.jitterOffset = {0.0f, 0.0f};
        disp.motionVectorScale = {static_cast<float>(kRenderW), static_cast<float>(kRenderH)};
        disp.renderSize = {kRenderW, kRenderH};
        disp.upscaleSize = {kDisplayW, kDisplayH};
        disp.enableSharpening = false;
        disp.sharpness = 0.0f;
        disp.frameTimeDelta = 16.6667f;
        disp.preExposure = 1.0f;
        disp.reset = (frame == 0u);
        disp.cameraNear = 10000.0f;
        disp.cameraFar = 0.15f;
        disp.cameraFovAngleVertical = 1.0471976f;
        disp.viewSpaceToMetersFactor = 1.0f;
        if (frame == 0u) {
            ComPtr<MockScarlettResource> failedProxy;
            failedProxy.Attach(new MockScarlettResource(nullptr));
            constexpr FfxApiResource ffxDispatchDescUpscale::* fields[] = {
                &ffxDispatchDescUpscale::depth,
                &ffxDispatchDescUpscale::motionVectors,
                &ffxDispatchDescUpscale::exposure,
                &ffxDispatchDescUpscale::reactive,
                &ffxDispatchDescUpscale::transparencyAndComposition,
            };
            const auto retained = mCmd->retainedObjects.size();
            for (const auto field : fields) {
                auto rejected = disp;
                (rejected.*field).resource = failedProxy.Get();
                CHECK(shim.Dispatch(&ctx, &rejected.header) == FFX_API_RETURN_ERROR_PARAMETER);
            }
            CHECK(mCmd->retainedObjects.size() == retained);
            std::puts("  Verified all five supplied but unwrappable inputs rejected before recording.");
        }
        CHECK(shim.Dispatch(&ctx, &disp.header) == FFX_API_RETURN_OK);
        hwGpu.ExecuteAndWait();
    }

    // Step 3: Probe exact post-dispatch state restoration on every resource under active D3D12 Debug Layer.
    {
        hwGpu.ResetList();
        D3D12_RESOURCE_BARRIER verifyEnter[6]{};
        auto setT = [](D3D12_RESOURCE_BARRIER& b, ID3D12Resource* r, D3D12_RESOURCE_STATES before) {
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, D3D12_RESOURCE_STATE_COPY_SOURCE};
        };
        setT(verifyEnter[0], texColor.Get(), colorRest);
        setT(verifyEnter[1], texDepth.Get(), depthRest);
        setT(verifyEnter[2], texMv.Get(), mvRest);
        setT(verifyEnter[3], texExposure.Get(), expRest);
        setT(verifyEnter[4], texReactive.Get(), reactRest);
        setT(verifyEnter[5], texOutput.Get(), outRest);
        hwGpu.cmdList->ResourceBarrier(6u, verifyEnter);
        for (auto& b : verifyEnter) {
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        }
        hwGpu.cmdList->ResourceBarrier(6u, verifyEnter);
        hwGpu.ExecuteAndWait();
    }

    const std::vector<float> rgba = hwGpu.ReadbackRgba16f(texOutput.Get(), outRest, kDisplayW, kDisplayH);
    const ImageStats stats = AnalyzeCheckerboardOutput(rgba, kDisplayW, kDisplayH);
    std::printf("  Non-COMMON output stats: nonFinite=%u brightMean=%.3f darkMean=%.3f\n",
                stats.nonFiniteCount, stats.brightMean, stats.darkMean);
    CHECK(stats.nonFiniteCount == 0u);
    CHECK(stats.brightMean > 1.0f);
    CHECK(stats.darkMean < 0.30f);
    CHECK(stats.brightMean > stats.darkMean * 5.0f);

    CHECK(shim.DestroyContext(&ctx, nullptr) == FFX_API_RETURN_OK);
    CHECK(ctx == nullptr);
    const uint32_t dbgErrors = hwGpu.DrainDebugErrors(label);
    std::printf("  D3D12 Debug Layer errors: %u\n", dbgErrors);
    CHECK(dbgErrors == 0u);
}

void RunFsrVsBypassPixelParityAndProbeLogTest(
    const char* label,
    const LoadedShim& shim,
    D3D12Harness& hwGpu,
    const std::filesystem::path& probeDir)
{
    std::printf("[TEST %s] FSR 3.1.4 vs legal Bypass pixel parity & pass-probe log...\n", label);
    constexpr uint32_t kRenderW = 320u;
    constexpr uint32_t kRenderH = 180u;
    constexpr uint32_t kDisplayW = 480u;
    constexpr uint32_t kDisplayH = 270u;

    const ScopedEnvVar guardFrames(L"PC_COMPAT_D3D12_PASS_PROBE_FRAMES");
    const ScopedEnvVar guardDir(L"PC_COMPAT_D3D12_PASS_PROBE_DIR");
    const ScopedEnvVar guardFfxProbe(L"PC_COMPAT_FFX_PROBE_LOG");
    const std::filesystem::path probeLog = probeDir / L"ffx_dispatch_probe.log";
    std::error_code ec;
    std::filesystem::remove(probeLog, ec);
    CHECK(::SetEnvironmentVariableW(L"PC_COMPAT_D3D12_PASS_PROBE_FRAMES", L"1,2") != FALSE);
    CHECK(::SetEnvironmentVariableW(L"PC_COMPAT_D3D12_PASS_PROBE_DIR", probeDir.c_str()) != FALSE);
    CHECK(::SetEnvironmentVariableW(L"PC_COMPAT_FFX_PROBE_LOG", L"0") != FALSE);

    ComPtr<MockScarlettDevice> mockDev;
    mockDev.Attach(new MockScarlettDevice(hwGpu.device.Get()));

    ffxCreateBackendDX12Desc xboxBackend{};
    xboxBackend.header.type = pc_compat::ffx_xbox::kFfxApiCreateContextDescTypeBackendDx12Xbox;
    xboxBackend.device = static_cast<ID3D12Device*>(static_cast<void*>(mockDev.Get()));

    ffxCreateContextDescUpscale createDesc{};
    createDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    createDesc.header.pNext = &xboxBackend.header;
    createDesc.flags =
        FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE |
        FFX_UPSCALE_ENABLE_DEPTH_INVERTED |
        FFX_UPSCALE_ENABLE_DEPTH_INFINITE |
        FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
    createDesc.maxRenderSize = {kRenderW, kRenderH};
    createDesc.maxUpscaleSize = {kDisplayW, kDisplayH};

    ffxContext ctx = nullptr;
    CHECK(shim.CreateContext(&ctx, &createDesc.header, nullptr) == FFX_API_RETURN_OK);
    CHECK(ctx != nullptr);

    auto texColor = hwGpu.CreateTex2D(kRenderW, kRenderH, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                      D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
    auto texDepth = hwGpu.CreateTex2D(kRenderW, kRenderH, DXGI_FORMAT_R32_FLOAT,
                                      D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
    auto texMv = hwGpu.CreateTex2D(kRenderW, kRenderH, DXGI_FORMAT_R16G16_FLOAT,
                                   D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
    auto texOutFsr = hwGpu.CreateTex2D(kDisplayW, kDisplayH, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    auto texOutBypass = hwGpu.CreateTex2D(kDisplayW, kDisplayH, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);

    std::vector<uint16_t> hdrData, mvData;
    std::vector<float> depthData;
    std::vector<uint8_t> reactData;
    BuildTestPatternData(kRenderW, kRenderH, hdrData, depthData, mvData, reactData);
    hwGpu.UploadTex2D(texColor.Get(), D3D12_RESOURCE_STATE_COMMON, hdrData.data(), kRenderW * 8u, kRenderH);
    hwGpu.UploadTex2D(texDepth.Get(), D3D12_RESOURCE_STATE_COMMON, depthData.data(), kRenderW * 4u, kRenderH);
    hwGpu.UploadTex2D(texMv.Get(), D3D12_RESOURCE_STATE_COMMON, mvData.data(), kRenderW * 4u, kRenderH);

    ComPtr<MockScarlettResource> mColor, mDepth, mMv, mOutFsr, mOutBypass;
    mColor.Attach(new MockScarlettResource(texColor.Get()));
    mDepth.Attach(new MockScarlettResource(texDepth.Get()));
    mMv.Attach(new MockScarlettResource(texMv.Get()));
    mOutFsr.Attach(new MockScarlettResource(texOutFsr.Get()));
    mOutBypass.Attach(new MockScarlettResource(texOutBypass.Get()));
    ComPtr<MockScarlettCommandList> mCmd;
    mCmd.Attach(new MockScarlettCommandList(hwGpu.cmdList.Get(), TRUE));

    auto runTwoFrames = [&](MockScarlettResource* outRes) {
        for (uint32_t f = 0u; f < 2u; ++f) {
            hwGpu.ResetList();
            ffxDispatchDescUpscale disp{};
            disp.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
            disp.commandList = mCmd.Get();
            disp.color.resource = mColor.Get();
            disp.color.state = FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ;
            disp.depth.resource = mDepth.Get();
            disp.depth.state = FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ;
            disp.motionVectors.resource = mMv.Get();
            disp.motionVectors.state = FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ;
            disp.output.resource = outRes;
            disp.output.state = FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
            disp.jitterOffset = {0.0f, 0.0f};
            disp.motionVectorScale = {static_cast<float>(kRenderW), static_cast<float>(kRenderH)};
            disp.renderSize = {kRenderW, kRenderH};
            disp.upscaleSize = {kDisplayW, kDisplayH};
            disp.frameTimeDelta = 16.6667f;
            disp.preExposure = 1.0f;
            disp.reset = (f == 0u);
            disp.cameraNear = 10000.0f;
            disp.cameraFar = 0.15f;
            disp.cameraFovAngleVertical = 1.0471976f;
            CHECK(shim.Dispatch(&ctx, &disp.header) == FFX_API_RETURN_OK);
            hwGpu.ExecuteAndWait();
        }
    };

    // A generic D3D12 frame capture must not turn FFX dispatch logging on.
    pc_compat::ffx_xbox::FfxConfigureDescPcCompatControl setBypass{};
    setBypass.header.type = pc_compat::ffx_xbox::kFfxApiConfigureDescTypePcCompatControl;
    setBypass.structSize = sizeof(setBypass);
    setBypass.updateMask = pc_compat::ffx_xbox::kFsrControlUpdateMode;
    setBypass.mode = static_cast<uint32_t>(pc_compat::ffx_xbox::FsrControlMode::Off);
    CHECK(shim.Configure(nullptr, &setBypass.header) == FFX_API_RETURN_OK);
    runTwoFrames(mOutBypass.Get());
    CHECK(!std::filesystem::exists(probeLog));
    CHECK(shim.DestroyContext(&ctx, nullptr) == FFX_API_RETURN_OK);
    CHECK(ctx == nullptr);

    // Explicit diagnostic opt-in is resolved independently for the new context.
    CHECK(::SetEnvironmentVariableW(L"PC_COMPAT_FFX_PROBE_LOG", L"1") != FALSE);
    setBypass.mode = static_cast<uint32_t>(pc_compat::ffx_xbox::FsrControlMode::Fsr);
    CHECK(shim.Configure(nullptr, &setBypass.header) == FFX_API_RETURN_OK);
    CHECK(shim.CreateContext(&ctx, &createDesc.header, nullptr) == FFX_API_RETURN_OK);
    CHECK(ctx != nullptr);

    // Pass A: Real PC FSR 3.1.4
    runTwoFrames(mOutFsr.Get());

    // Pass B: Legal Bypass
    setBypass.mode = static_cast<uint32_t>(pc_compat::ffx_xbox::FsrControlMode::Bypass);
    CHECK(shim.Configure(nullptr, &setBypass.header) == FFX_API_RETURN_OK);
    runTwoFrames(mOutBypass.Get());

    // Restore FSR mode
    pc_compat::ffx_xbox::FfxConfigureDescPcCompatControl setFsr = setBypass;
    setFsr.mode = static_cast<uint32_t>(pc_compat::ffx_xbox::FsrControlMode::Fsr);
    CHECK(shim.Configure(nullptr, &setFsr.header) == FFX_API_RETURN_OK);

    const ImageStats fsrStats = AnalyzeCheckerboardOutput(
        hwGpu.ReadbackRgba16f(texOutFsr.Get(), D3D12_RESOURCE_STATE_COMMON, kDisplayW, kDisplayH),
        kDisplayW, kDisplayH);
    const ImageStats bypassStats = AnalyzeCheckerboardOutput(
        hwGpu.ReadbackRgba16f(texOutBypass.Get(), D3D12_RESOURCE_STATE_COMMON, kDisplayW, kDisplayH),
        kDisplayW, kDisplayH);
    const float ratio = fsrStats.brightMean / std::max(bypassStats.brightMean, 1e-4f);
    std::printf("  FSR bright=%.3f dark=%.3f | Bypass bright=%.3f dark=%.3f | ratio=%.3f\n",
                fsrStats.brightMean, fsrStats.darkMean,
                bypassStats.brightMean, bypassStats.darkMean, ratio);
    CHECK(fsrStats.nonFiniteCount == 0u && bypassStats.nonFiniteCount == 0u);
    CHECK(fsrStats.brightMean > 1.0f && bypassStats.brightMean > 1.0f);
    CHECK(fsrStats.darkMean < 0.30f && bypassStats.darkMean < 0.30f);
    CHECK(ratio >= 0.65f && ratio <= 1.50f);

    const std::string logText = ReadTextFile(probeLog);
    CHECK(logText.find("kind=upscale mode=pc_sdk rc=0 ") != std::string::npos);
    CHECK(logText.find("kind=upscale mode=bypass rc=0 ") != std::string::npos);
    CHECK(logText.find("eff_states=0x4/0x4/0x4/0x2 ") != std::string::npos);

    CHECK(shim.DestroyContext(&ctx, nullptr) == FFX_API_RETURN_OK);
    CHECK(ctx == nullptr);
    const uint32_t dbgErrors = hwGpu.DrainDebugErrors(label);
    std::printf("  D3D12 Debug Layer errors: %u\n", dbgErrors);
    CHECK(dbgErrors == 0u);
}

void RunRestoreFailureFailClosedTest(
    const char* label,
    const LoadedShim& shim,
    D3D12Harness& hwGpu,
    const std::filesystem::path& telSiblingFile)
{
    std::printf("[TEST %s] injected EndExternalPassResources failure propagates fail-closed...\n", label);
    constexpr uint32_t kRenderW = 320u;
    constexpr uint32_t kRenderH = 180u;
    constexpr uint32_t kDisplayW = 480u;
    constexpr uint32_t kDisplayH = 270u;

    ComPtr<MockScarlettDevice> mockDev;
    mockDev.Attach(new MockScarlettDevice(hwGpu.device.Get()));

    ffxCreateBackendDX12Desc xboxBackend{};
    xboxBackend.header.type = pc_compat::ffx_xbox::kFfxApiCreateContextDescTypeBackendDx12Xbox;
    xboxBackend.device = static_cast<ID3D12Device*>(static_cast<void*>(mockDev.Get()));

    ffxCreateContextDescUpscale createDesc{};
    createDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    createDesc.header.pNext = &xboxBackend.header;
    createDesc.flags =
        FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE |
        FFX_UPSCALE_ENABLE_DEPTH_INVERTED |
        FFX_UPSCALE_ENABLE_DEPTH_INFINITE;
    createDesc.maxRenderSize = {kRenderW, kRenderH};
    createDesc.maxUpscaleSize = {kDisplayW, kDisplayH};

    ffxContext ctx = nullptr;
    CHECK(shim.CreateContext(&ctx, &createDesc.header, nullptr) == FFX_API_RETURN_OK);
    CHECK(ctx != nullptr);

    auto texColor = hwGpu.CreateTex2D(kRenderW, kRenderH, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                      D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
    auto texDepth = hwGpu.CreateTex2D(kRenderW, kRenderH, DXGI_FORMAT_R32_FLOAT,
                                      D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
    auto texMv = hwGpu.CreateTex2D(kRenderW, kRenderH, DXGI_FORMAT_R16G16_FLOAT,
                                   D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
    auto texReact = hwGpu.CreateTex2D(kRenderW, kRenderH, DXGI_FORMAT_R8_UNORM,
                                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    auto texOutUav = hwGpu.CreateTex2D(kDisplayW, kDisplayH, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    auto texOutRt = hwGpu.CreateTex2D(kDisplayW, kDisplayH, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                      D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);

    ComPtr<MockScarlettResource> mColor, mDepth, mMv, mReact, mOutUav, mOutRt;
    mColor.Attach(new MockScarlettResource(texColor.Get()));
    mDepth.Attach(new MockScarlettResource(texDepth.Get()));
    mMv.Attach(new MockScarlettResource(texMv.Get()));
    mReact.Attach(new MockScarlettResource(texReact.Get()));
    mOutUav.Attach(new MockScarlettResource(texOutUav.Get()));
    mOutRt.Attach(new MockScarlettResource(texOutRt.Get()));

    auto readCounter = [&](const char* key) -> uint64_t {
        const std::string val = ExtractTelemetryValue(ReadTextFile(telSiblingFile), key);
        return val.empty() ? 0ull : std::stoull(val);
    };
    auto discardPoisonedList = [&]() {
        CHECK(SUCCEEDED(hwGpu.cmdList->Close()));
    };

    // Subcase A: PC FSR 3.1.4 direct UAV output restore failure
    {
        const uint64_t sdkBefore = readCounter("dispatch_sdk_ok");
        const uint64_t failBefore = readCounter("dispatch_fail");
        ComPtr<MockScopedScarlettCommandList> mCmd;
        mCmd.Attach(new MockScopedScarlettCommandList(hwGpu.cmdList.Get(), TRUE));
        mCmd->failEndOnCall = 1u;

        hwGpu.ResetList();
        ffxDispatchDescUpscale disp{};
        disp.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
        disp.commandList = mCmd.Get();
        disp.color.resource = mColor.Get();
        disp.color.state = FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ;
        disp.depth.resource = mDepth.Get();
        disp.depth.state = FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ;
        disp.motionVectors.resource = mMv.Get();
        disp.motionVectors.state = FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ;
        disp.output.resource = mOutUav.Get();
        disp.output.state = FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
        disp.renderSize = {kRenderW, kRenderH};
        disp.upscaleSize = {kDisplayW, kDisplayH};
        disp.frameTimeDelta = 16.6667f;
        disp.preExposure = 1.0f;
        disp.reset = true;
        disp.cameraNear = 10000.0f;
        disp.cameraFar = 0.15f;
        disp.cameraFovAngleVertical = 1.0471976f;

        CHECK(shim.Dispatch(&ctx, &disp.header) == FFX_API_RETURN_ERROR_RUNTIME_ERROR);
        CHECK(mCmd->endCount.load() == 1u);
        CHECK(mCmd->failedEndCount.load() == 1u);
        CHECK(mCmd->listPoisoned.load());
        CHECK(mCmd->upscaleOutputCount.load() == 0u);
        discardPoisonedList();

        const std::string tel = ReadTextFile(telSiblingFile);
        CHECK(readCounter("dispatch_sdk_ok") == sdkBefore);
        CHECK(readCounter("dispatch_fail") == failBefore + 1u);
        CHECK(ExtractTelemetryValue(tel, "last_fail_stage") == "dispatch_pc_sdk_scope_restore");
    }

    // Subcase B: PC FSR 3.1.4 non-UAV scratch copy restore failure (end call #2)
    {
        const uint64_t sdkBefore = readCounter("dispatch_sdk_ok");
        const uint64_t failBefore = readCounter("dispatch_fail");
        ComPtr<MockScopedScarlettCommandList> mCmd;
        mCmd.Attach(new MockScopedScarlettCommandList(hwGpu.cmdList.Get(), TRUE));
        mCmd->failEndOnCall = 2u;

        hwGpu.ResetList();
        ffxDispatchDescUpscale disp{};
        disp.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
        disp.commandList = mCmd.Get();
        disp.color.resource = mColor.Get();
        disp.color.state = FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ;
        disp.depth.resource = mDepth.Get();
        disp.depth.state = FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ;
        disp.motionVectors.resource = mMv.Get();
        disp.motionVectors.state = FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ;
        disp.output.resource = mOutRt.Get();
        disp.output.state = FFX_API_RESOURCE_STATE_RENDER_TARGET;
        disp.renderSize = {kRenderW, kRenderH};
        disp.upscaleSize = {kDisplayW, kDisplayH};
        disp.frameTimeDelta = 16.6667f;
        disp.preExposure = 1.0f;
        disp.reset = true;
        disp.cameraNear = 10000.0f;
        disp.cameraFar = 0.15f;
        disp.cameraFovAngleVertical = 1.0471976f;

        CHECK(shim.Dispatch(&ctx, &disp.header) == FFX_API_RETURN_ERROR_RUNTIME_ERROR);
        CHECK(mCmd->beginCount.load() == 2u);
        CHECK(mCmd->endCount.load() == 2u);
        CHECK(mCmd->failedEndCount.load() == 1u);
        CHECK(mCmd->listPoisoned.load());
        CHECK(mCmd->upscaleOutputCount.load() == 0u);
        discardPoisonedList();

        const std::string tel = ReadTextFile(telSiblingFile);
        CHECK(readCounter("dispatch_sdk_ok") == sdkBefore);
        CHECK(readCounter("dispatch_fail") == failBefore + 1u);
        CHECK(ExtractTelemetryValue(tel, "last_fail_stage") == "scratch_copy_scope_restore");
    }

    // Subcase C: GenerateReactiveMask restore failure
    {
        const uint64_t reactBefore = readCounter("dispatch_react_ok");
        const uint64_t failBefore = readCounter("dispatch_fail");
        ComPtr<MockScopedScarlettCommandList> mCmd;
        mCmd.Attach(new MockScopedScarlettCommandList(hwGpu.cmdList.Get(), TRUE));
        mCmd->failEndOnCall = 1u;

        hwGpu.ResetList();
        ffxDispatchDescUpscaleGenerateReactiveMask reactDesc{};
        reactDesc.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE_GENERATEREACTIVEMASK;
        reactDesc.commandList = mCmd.Get();
        reactDesc.colorOpaqueOnly.resource = mColor.Get();
        reactDesc.colorOpaqueOnly.state = FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ;
        reactDesc.colorPreUpscale.resource = mColor.Get();
        reactDesc.colorPreUpscale.state = FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ;
        reactDesc.outReactive.resource = mReact.Get();
        reactDesc.outReactive.state = FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
        reactDesc.renderSize = {kRenderW, kRenderH};
        reactDesc.scale = 1.0f;
        reactDesc.cutoffThreshold = 0.2f;
        reactDesc.binaryValue = 0.9f;

        CHECK(shim.Dispatch(&ctx, &reactDesc.header) == FFX_API_RETURN_ERROR_RUNTIME_ERROR);
        CHECK(mCmd->failedEndCount.load() == 1u);
        CHECK(mCmd->listPoisoned.load());
        discardPoisonedList();

        const std::string tel = ReadTextFile(telSiblingFile);
        CHECK(readCounter("dispatch_react_ok") == reactBefore);
        CHECK(readCounter("dispatch_fail") == failBefore + 1u);
        CHECK(ExtractTelemetryValue(tel, "last_fail_stage") == "reactive_scope_restore");
    }

    // Subcase D: Bypass / Fallback path restore failure
    {
        pc_compat::ffx_xbox::FfxConfigureDescPcCompatControl setBypass{};
        setBypass.header.type = pc_compat::ffx_xbox::kFfxApiConfigureDescTypePcCompatControl;
        setBypass.structSize = sizeof(setBypass);
        setBypass.updateMask = pc_compat::ffx_xbox::kFsrControlUpdateMode;
        setBypass.mode = static_cast<uint32_t>(pc_compat::ffx_xbox::FsrControlMode::Bypass);
        CHECK(shim.Configure(nullptr, &setBypass.header) == FFX_API_RETURN_OK);

        const uint64_t bypassBefore = readCounter("dispatch_bypass_ok");
        const uint64_t failBefore = readCounter("dispatch_fail");
        ComPtr<MockScopedScarlettCommandList> mCmd;
        mCmd.Attach(new MockScopedScarlettCommandList(hwGpu.cmdList.Get(), TRUE));
        mCmd->failEndOnCall = 1u;

        hwGpu.ResetList();
        ffxDispatchDescUpscale disp{};
        disp.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
        disp.commandList = mCmd.Get();
        disp.color.resource = mColor.Get();
        disp.color.state = FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ;
        disp.output.resource = mOutUav.Get();
        disp.output.state = FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
        disp.renderSize = {kRenderW, kRenderH};
        disp.upscaleSize = {kDisplayW, kDisplayH};
        disp.frameTimeDelta = 16.6667f;
        disp.preExposure = 1.0f;
        disp.reset = true;

        CHECK(shim.Dispatch(&ctx, &disp.header) == FFX_API_RETURN_ERROR_RUNTIME_ERROR);
        CHECK(mCmd->failedEndCount.load() == 1u);
        CHECK(mCmd->listPoisoned.load());
        CHECK(mCmd->upscaleOutputCount.load() == 0u);
        discardPoisonedList();

        const std::string tel = ReadTextFile(telSiblingFile);
        CHECK(readCounter("dispatch_bypass_ok") == bypassBefore);
        CHECK(readCounter("dispatch_fail") == failBefore + 1u);
        CHECK(ExtractTelemetryValue(tel, "last_fail_stage") == "dispatch_fallback_scope_restore");

        setBypass.mode = static_cast<uint32_t>(pc_compat::ffx_xbox::FsrControlMode::Fsr);
        CHECK(shim.Configure(nullptr, &setBypass.header) == FFX_API_RETURN_OK);
    }

    CHECK(shim.DestroyContext(&ctx, nullptr) == FFX_API_RETURN_OK);
    CHECK(ctx == nullptr);
    const uint32_t dbgErrors = hwGpu.DrainDebugErrors(label);
    std::printf("  D3D12 Debug Layer errors: %u\n", dbgErrors);
    CHECK(dbgErrors == 0u);
}

void RunMixedMipStateRestoreReadbackTest(
    const char* label,
    const LoadedShim& shim,
    D3D12Harness& hwGpu)
{
    std::printf("[TEST %s] mixed-mip state transitions, exact per-mip restore & GPU pixel readback...\n", label);
    constexpr uint32_t kRenderW = 320u;
    constexpr uint32_t kRenderH = 180u;
    constexpr uint32_t kDisplayW = 480u;
    constexpr uint32_t kDisplayH = 270u;

    ComPtr<MockScarlettDevice> mockDev;
    mockDev.Attach(new MockScarlettDevice(hwGpu.device.Get()));

    ffxCreateBackendDX12Desc xboxBackend{};
    xboxBackend.header.type = pc_compat::ffx_xbox::kFfxApiCreateContextDescTypeBackendDx12Xbox;
    xboxBackend.device = static_cast<ID3D12Device*>(static_cast<void*>(mockDev.Get()));

    ffxCreateContextDescUpscale createDesc{};
    createDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    createDesc.header.pNext = &xboxBackend.header;
    createDesc.flags =
        FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE |
        FFX_UPSCALE_ENABLE_DEPTH_INVERTED |
        FFX_UPSCALE_ENABLE_DEPTH_INFINITE;
    createDesc.maxRenderSize = {kRenderW, kRenderH};
    createDesc.maxUpscaleSize = {kDisplayW, kDisplayH};

    ffxContext ctx = nullptr;
    CHECK(shim.CreateContext(&ctx, &createDesc.header, nullptr) == FFX_API_RETURN_OK);
    CHECK(ctx != nullptr);

    auto texColor = hwGpu.CreateTex2DMips(
        kRenderW, kRenderH, 3u, DXGI_FORMAT_R16G16B16A16_FLOAT,
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
    auto texDepth = hwGpu.CreateTex2D(
        kRenderW, kRenderH, DXGI_FORMAT_R32_FLOAT,
        D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
    auto texMv = hwGpu.CreateTex2D(
        kRenderW, kRenderH, DXGI_FORMAT_R16G16_FLOAT,
        D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
    auto texOutput = hwGpu.CreateTex2DMips(
        kDisplayW, kDisplayH, 3u, DXGI_FORMAT_R16G16B16A16_FLOAT,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);

    auto makeUniformHalf4 = [](uint32_t w, uint32_t h, float r, float g, float b, float a) {
        std::vector<uint16_t> out(static_cast<size_t>(w) * h * 4u, 0u);
        const uint16_t hr = FloatToHalf(r), hg = FloatToHalf(g), hb = FloatToHalf(b), ha = FloatToHalf(a);
        for (size_t i = 0u; i < out.size(); i += 4u) {
            out[i + 0u] = hr;
            out[i + 1u] = hg;
            out[i + 2u] = hb;
            out[i + 3u] = ha;
        }
        return out;
    };

    std::vector<uint16_t> hdrData, mvData;
    std::vector<float> depthData;
    std::vector<uint8_t> reactData;
    BuildTestPatternData(kRenderW, kRenderH, hdrData, depthData, mvData, reactData);

    const auto colorMip1Data = makeUniformHalf4(kRenderW / 2u, kRenderH / 2u, 2.0f, 0.5f, 0.25f, 1.0f);
    const auto colorMip2Data = makeUniformHalf4(kRenderW / 4u, kRenderH / 4u, 0.25f, 1.5f, 3.0f, 1.0f);
    const auto outMip1Data = makeUniformHalf4(kDisplayW / 2u, kDisplayH / 2u, 0.75f, 0.25f, 1.25f, 1.0f);

    hwGpu.UploadTex2DSubresource(texColor.Get(), 0u, D3D12_RESOURCE_STATE_COMMON, hdrData.data(), kRenderW * 8u, kRenderH);
    hwGpu.UploadTex2DSubresource(texColor.Get(), 1u, D3D12_RESOURCE_STATE_COMMON, colorMip1Data.data(), (kRenderW / 2u) * 8u, kRenderH / 2u);
    hwGpu.UploadTex2DSubresource(texColor.Get(), 2u, D3D12_RESOURCE_STATE_COMMON, colorMip2Data.data(), (kRenderW / 4u) * 8u, kRenderH / 4u);
    hwGpu.UploadTex2D(texDepth.Get(), D3D12_RESOURCE_STATE_COMMON, depthData.data(), kRenderW * 4u, kRenderH);
    hwGpu.UploadTex2D(texMv.Get(), D3D12_RESOURCE_STATE_COMMON, mvData.data(), kRenderW * 4u, kRenderH);
    hwGpu.UploadTex2DSubresource(texOutput.Get(), 1u, D3D12_RESOURCE_STATE_COMMON, outMip1Data.data(), (kDisplayW / 2u) * 8u, kDisplayH / 2u);

    // Put each mip of texColor and texOutput into a distinct non-COMMON resting state!
    const std::vector<D3D12_RESOURCE_STATES> colorMips = {
        D3D12_RESOURCE_STATE_RENDER_TARGET,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_COPY_SOURCE,
    };
    const std::vector<D3D12_RESOURCE_STATES> outMips = {
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_COPY_SOURCE,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
    };
    {
        hwGpu.ResetList();
        D3D12_RESOURCE_BARRIER initB[6]{};
        for (UINT sub = 0u; sub < 3u; ++sub) {
            initB[sub].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            initB[sub].Transition = {texColor.Get(), sub, D3D12_RESOURCE_STATE_COMMON, colorMips[sub]};
            initB[3u + sub].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            initB[3u + sub].Transition = {texOutput.Get(), sub, D3D12_RESOURCE_STATE_COMMON, outMips[sub]};
        }
        hwGpu.cmdList->ResourceBarrier(6u, initB);
        hwGpu.ExecuteAndWait();
    }

    ComPtr<MockScarlettResource> mColor, mDepth, mMv, mOutput;
    mColor.Attach(new MockScarlettResource(texColor.Get()));
    mDepth.Attach(new MockScarlettResource(texDepth.Get()));
    mMv.Attach(new MockScarlettResource(texMv.Get()));
    mOutput.Attach(new MockScarlettResource(texOutput.Get()));

    ComPtr<MockScopedScarlettCommandList> mCmd;
    mCmd.Attach(new MockScopedScarlettCommandList(hwGpu.cmdList.Get(), FALSE));
    mCmd->RegisterMixedMipStates(texColor.Get(), colorMips);
    mCmd->RegisterMixedMipStates(texOutput.Get(), outMips);

    for (uint32_t f = 0u; f < 2u; ++f) {
        hwGpu.ResetList();
        ffxDispatchDescUpscale disp{};
        disp.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
        disp.commandList = mCmd.Get();
        disp.color.resource = mColor.Get();
        disp.color.state = FFX_API_RESOURCE_STATE_RENDER_TARGET;
        disp.depth.resource = mDepth.Get();
        disp.depth.state = FFX_API_RESOURCE_STATE_COMMON;
        disp.motionVectors.resource = mMv.Get();
        disp.motionVectors.state = FFX_API_RESOURCE_STATE_COMMON;
        disp.output.resource = mOutput.Get();
        disp.output.state = FFX_API_RESOURCE_STATE_PIXEL_READ;
        disp.jitterOffset = {0.0f, 0.0f};
        disp.motionVectorScale = {static_cast<float>(kRenderW), static_cast<float>(kRenderH)};
        disp.renderSize = {kRenderW, kRenderH};
        disp.upscaleSize = {kDisplayW, kDisplayH};
        disp.frameTimeDelta = 16.6667f;
        disp.preExposure = 1.0f;
        disp.reset = (f == 0u);
        disp.cameraNear = 10000.0f;
        disp.cameraFar = 0.15f;
        disp.cameraFovAngleVertical = 1.0471976f;
        CHECK(shim.Dispatch(&ctx, &disp.header) == FFX_API_RETURN_OK);
        hwGpu.ExecuteAndWait();
    }
    CHECK(mCmd->beginCount.load() == 2u);
    CHECK(mCmd->endCount.load() == 2u);
    CHECK(mCmd->failedEndCount.load() == 0u);

    // Probe every non-COPY_SOURCE subresource transition under active D3D12 Debug Layer.
    {
        hwGpu.ResetList();
        D3D12_RESOURCE_BARRIER probeB[4]{};
        probeB[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        probeB[0].Transition = {texColor.Get(), 0u, colorMips[0], D3D12_RESOURCE_STATE_COPY_SOURCE};
        probeB[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        probeB[1].Transition = {texColor.Get(), 1u, colorMips[1], D3D12_RESOURCE_STATE_COPY_SOURCE};
        probeB[2].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        probeB[2].Transition = {texOutput.Get(), 0u, outMips[0], D3D12_RESOURCE_STATE_COPY_SOURCE};
        probeB[3].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        probeB[3].Transition = {texOutput.Get(), 2u, outMips[2], D3D12_RESOURCE_STATE_COPY_SOURCE};
        hwGpu.cmdList->ResourceBarrier(4u, probeB);
        for (auto& b : probeB) {
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        }
        hwGpu.cmdList->ResourceBarrier(4u, probeB);
        hwGpu.ExecuteAndWait();
    }

    auto verifyUniformRgb = [](const std::vector<float>& rgba, float er, float eg, float eb) {
        CHECK(!rgba.empty());
        float maxDiff = 0.0f;
        for (size_t i = 0u; i + 3u < rgba.size(); i += 4u) {
            maxDiff = std::max(maxDiff, std::fabs(rgba[i + 0u] - er));
            maxDiff = std::max(maxDiff, std::fabs(rgba[i + 1u] - eg));
            maxDiff = std::max(maxDiff, std::fabs(rgba[i + 2u] - eb));
        }
        CHECK(maxDiff < 0.02f);
    };

    const ImageStats out0Stats = AnalyzeCheckerboardOutput(
        hwGpu.ReadbackRgba16fSubresource(texOutput.Get(), 0u, outMips[0], kDisplayW, kDisplayH),
        kDisplayW, kDisplayH);
    std::printf("  Mixed-mip output0 stats: nonFinite=%u brightMean=%.3f darkMean=%.3f\n",
                out0Stats.nonFiniteCount, out0Stats.brightMean, out0Stats.darkMean);
    CHECK(out0Stats.nonFiniteCount == 0u);
    CHECK(out0Stats.brightMean > 1.0f);
    CHECK(out0Stats.darkMean < 0.30f);
    CHECK(out0Stats.brightMean > out0Stats.darkMean * 5.0f);

    // Mip 1 of output & Mip 1/2 of color must retain exact sentinel content & restored states!
    verifyUniformRgb(
        hwGpu.ReadbackRgba16fSubresource(texOutput.Get(), 1u, outMips[1], kDisplayW / 2u, kDisplayH / 2u),
        0.75f, 0.25f, 1.25f);
    verifyUniformRgb(
        hwGpu.ReadbackRgba16fSubresource(texColor.Get(), 1u, colorMips[1], kRenderW / 2u, kRenderH / 2u),
        2.0f, 0.5f, 0.25f);
    verifyUniformRgb(
        hwGpu.ReadbackRgba16fSubresource(texColor.Get(), 2u, colorMips[2], kRenderW / 4u, kRenderH / 4u),
        0.25f, 1.5f, 3.0f);

    CHECK(shim.DestroyContext(&ctx, nullptr) == FFX_API_RETURN_OK);
    CHECK(ctx == nullptr);
    const uint32_t dbgErrors = hwGpu.DrainDebugErrors(label);
    std::printf("  D3D12 Debug Layer errors: %u\n", dbgErrors);
    CHECK(dbgErrors == 0u);
}

void RunOffDescriptorRecordingLifetimeTest(const LoadedShim& shim, D3D12Harness& gpu)
{
    constexpr char label[] = "9E_HW_OFF_DESCRIPTOR_RECORDING_LIFETIME";
    std::printf("[TEST %s] 66 Off dispatches, context destruction and closed-list replay...\n", label);
    constexpr size_t kDispatchCount = 66u;
    constexpr uint32_t kRenderSize = 2u;
    constexpr uint32_t kOutputSize = 4u;
    constexpr auto kFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
    constexpr auto kRestingState = D3D12_RESOURCE_STATE_COMMON;
    constexpr std::array<float, 2u> kInputValues{0.25f, 0.5f};

    std::array<ComPtr<ID3D12Resource>, kInputValues.size()> inputs{};
    for (size_t i = 0u; i < inputs.size(); ++i) {
        inputs[i] = gpu.CreateTex2D(kRenderSize, kRenderSize, kFormat, D3D12_RESOURCE_FLAG_NONE, kRestingState);
        if (!inputs[i]) return;
        std::array<uint16_t, kRenderSize * kRenderSize * 4u> pixels{};
        pixels.fill(FloatToHalf(kInputValues[i]));
        gpu.UploadTex2D(inputs[i].Get(), kRestingState, pixels.data(), kRenderSize * 8u, kRenderSize);
    }

    std::array<ComPtr<ID3D12Resource>, kDispatchCount> outputs{};
    const std::array<uint16_t, kOutputSize * kOutputSize * 4u> clearPixels{};
    auto clearOutput = [&](ID3D12Resource* output) {
        gpu.UploadTex2D(output, kRestingState, clearPixels.data(), kOutputSize * 8u, kOutputSize);
    };
    for (size_t i = 0u; i < outputs.size(); ++i) {
        // Exercise both direct UAV and scratch-to-output copy across the old wrap.
        const auto flags = (i == 1u || i == 65u)
            ? D3D12_RESOURCE_FLAG_NONE : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        outputs[i] = gpu.CreateTex2D(kOutputSize, kOutputSize, kFormat, flags, kRestingState);
        if (!outputs[i]) return;
        clearOutput(outputs[i].Get());
    }

    // Uploads and readbacks reset the harness list. Use a separate list and
    // allocator for the recording so it can be replayed intact.
    ComPtr<ID3D12CommandAllocator> recordingAllocator;
    ComPtr<ID3D12GraphicsCommandList> recording;
    CHECK(SUCCEEDED(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
        IID_PPV_ARGS(&recordingAllocator))));
    if (!recordingAllocator) return;
    CHECK(SUCCEEDED(gpu.device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT,
        recordingAllocator.Get(), nullptr, IID_PPV_ARGS(&recording))));
    if (!recording) return;
    ComPtr<MockScopedScarlettCommandList> wrappedRecording;
    wrappedRecording.Attach(new MockScopedScarlettCommandList(recording.Get(), TRUE));

    pc_compat::ffx_xbox::FfxConfigureDescPcCompatControl control{};
    control.header.type = pc_compat::ffx_xbox::kFfxApiConfigureDescTypePcCompatControl;
    control.structSize = sizeof(control);
    control.updateMask = pc_compat::ffx_xbox::kFsrControlUpdateMode |
                         pc_compat::ffx_xbox::kFsrControlUpdateForceFallback;
    control.mode = static_cast<uint32_t>(pc_compat::ffx_xbox::FsrControlMode::Off);
    // The test destroys its context before submitting the recording. Create
    // the fallback-only context so there is no unused temporal SDK state.
    control.forceFallback = 1u;
    CHECK(shim.Configure(nullptr, &control.header) == FFX_API_RETURN_OK);

    ffxCreateBackendDX12Desc backend{};
    backend.header.type = pc_compat::ffx_xbox::kFfxApiCreateContextDescTypeBackendDx12Xbox;
    backend.device = gpu.device.Get();
    ffxCreateContextDescUpscale createDesc{};
    createDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    createDesc.header.pNext = &backend.header;
    createDesc.maxRenderSize = {kRenderSize, kRenderSize};
    createDesc.maxUpscaleSize = {kOutputSize, kOutputSize};
    ffxContext ctx = nullptr;
    CHECK(shim.CreateContext(&ctx, &createDesc.header, nullptr) == FFX_API_RETURN_OK);

    auto inputIndex = [](size_t outputIndex) { return outputIndex < 64u ? 0u : 1u; };
    bool allRecorded = ctx != nullptr;
    if (ctx) {
        ffxDispatchDescUpscale disp{};
        disp.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
        disp.commandList = wrappedRecording.Get();
        disp.color.state = FFX_API_RESOURCE_STATE_COMMON;
        disp.output.state = FFX_API_RESOURCE_STATE_COMMON;
        disp.renderSize = {kRenderSize, kRenderSize};
        disp.upscaleSize = {kOutputSize, kOutputSize};
        disp.preExposure = 1.0f;
        for (size_t i = 0u; i < outputs.size(); ++i) {
            disp.color.resource = inputs[inputIndex(i)].Get();
            disp.output.resource = outputs[i].Get();
            const auto rc = shim.Dispatch(&ctx, &disp.header);
            CHECK(rc == FFX_API_RETURN_OK);
            if (rc != FFX_API_RETURN_OK) {
                allRecorded = false;
                break;
            }
        }
        CHECK(shim.DestroyContext(&ctx, nullptr) == FFX_API_RETURN_OK);
    }
    control.mode = static_cast<uint32_t>(pc_compat::ffx_xbox::FsrControlMode::Fsr);
    control.forceFallback = 0u;
    CHECK(shim.Configure(nullptr, &control.header) == FFX_API_RETURN_OK);
    const HRESULT closeHr = recording->Close();
    CHECK(SUCCEEDED(closeHr));
    if (!allRecorded || FAILED(closeHr)) return;
    CHECK(wrappedRecording->RetainedRecordingObjectCount() == kDispatchCount);

    auto verifyOutput = [&](size_t i) {
        const auto pixels = gpu.ReadbackRgba16f(outputs[i].Get(), kRestingState, kOutputSize, kOutputSize);
        const float expected = kInputValues[inputIndex(i)];
        if (pixels.empty() || !std::all_of(pixels.begin(), pixels.end(),
                [&](float value) { return value == expected; })) {
            std::fprintf(stderr, "Output %zu did not contain %.2f in every FP16 channel.\n", i, expected);
            CHECK(false);
        }
    };
    gpu.ExecuteClosedListAndWait(recording.Get());
    for (size_t i = 0u; i < outputs.size(); ++i) {
        verifyOutput(i);
    }

    // Reseed the first pair's destinations to verify that the unchanged
    // recording accesses its original bindings on resubmission.
    clearOutput(outputs[0].Get());
    clearOutput(outputs[1].Get());
    gpu.ExecuteClosedListAndWait(recording.Get());
    verifyOutput(0u);
    verifyOutput(1u);
    CHECK(gpu.DrainDebugErrors(label) == 0u);
}

} // namespace

int main(int argc, char** argv)
{
    const bool warpOnly = argc == 2 && std::strcmp(argv[1], "--warp-only") == 0;
    if (argc > 1 && !warpOnly) {
        std::fprintf(stderr, "Usage: scarlett_ffx_xbox_shim_test.exe [--warp-only]\n");
        return 2;
    }
    wchar_t exeBuf[MAX_PATH]{};
    ::GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
    const std::filesystem::path buildDir = std::filesystem::path(exeBuf).parent_path();

    RunExportParityTest(buildDir);
    RunUpscalerEnvConfigTests(buildDir);

    // Configure sibling telemetry verification path before loading/invoking the shim DLLs
    const std::filesystem::path telDir = buildDir / L"telemetry_test_tmp";
    std::error_code fsEc;
    std::filesystem::create_directories(telDir, fsEc);
    const std::filesystem::path telBaseFile = telDir / L"telemetry.txt";
    const std::filesystem::path telSiblingFile = telDir / L"telemetry_ffx_xbox.txt";
    std::filesystem::remove(telSiblingFile, fsEc);
    CHECK(::SetEnvironmentVariableW(L"PC_COMPAT_TELEMETRY_FILE", telBaseFile.c_str()) != FALSE);

    LoadedShim loaderShim;
    CHECK(loaderShim.Load(buildDir / L"amd_fidelityfx_loader_xbox.dll"));
    LoadedShim upscalerShim;
    CHECK(upscalerShim.Load(buildDir / L"amd_fidelityfx_upscaler_xbox.dll"));
    if (g_failures != 0) {
        return 1;
    }

    // Real HW GPU + D3D12 Debug Layer
    D3D12Harness hwGpu;
    const bool hasHw = !warpOnly && hwGpu.Init(false, true);
    if (!warpOnly) CHECK(hasHw);
    if (hasHw) {
        RunQueryTests(loaderShim, hwGpu.device.Get());
        RunUpscaleEndToEndTest("3A_HW_DIRECT", loaderShim, hwGpu, false, false, true);
        RunUpscaleEndToEndTest("3B_HW_SCARLETT_MOCKS_COMMON_NONUAV", loaderShim, hwGpu, true, true, true);
        {
            const std::string telAfter3B = ReadTextFile(telSiblingFile);
            CHECK(telAfter3B.find("[pc_compat][fsr_xbox_telemetry] ") == 0u);
            CHECK(telAfter3B.find("create_sdk_ok=2 ") != std::string::npos);
            CHECK(telAfter3B.find("dispatch_sdk_ok=8 ") != std::string::npos);
            CHECK(telAfter3B.find("depth_fmt=41 ") != std::string::npos);
            CHECK(telAfter3B.find("has_depth=1 ") != std::string::npos);
            CHECK(telAfter3B.find("has_mv=1 ") != std::string::npos);
            CHECK(telAfter3B.find("used_scratch=1 ") != std::string::npos);
            CHECK(telAfter3B.find("last_error=0x0 ") != std::string::npos);
            CHECK(telAfter3B.find("last_fail_stage=none ") != std::string::npos);
            CHECK(ExtractTelemetryValue(telAfter3B, "dt_ms") == "16.67");
        }
        RunUpscaleEndToEndTest("3C_HW_UPSCALER_COMPANION_TYPELESS_DS", upscalerShim, hwGpu, true, false, true, false, DXGI_FORMAT_R32G8X24_TYPELESS, 989.11f);
        {
            const std::string telAfter3C = ReadTextFile(telSiblingFile);
            CHECK(telAfter3C.find("depth_fmt=19 ") != std::string::npos);
            CHECK(telAfter3C.find("used_scratch=0 ") != std::string::npos);
            CHECK(ExtractTelemetryValue(telAfter3C, "dt_ms") == "66.70");
        }
        RunHwRejectsSilentFallbackTest("3D_HW_REJECTS_SILENT_FALLBACK", loaderShim, hwGpu, telSiblingFile);
        {
            pc_compat::ffx_xbox::FfxConfigureDescPcCompatControl forceOn{};
            forceOn.header.type = pc_compat::ffx_xbox::kFfxApiConfigureDescTypePcCompatControl;
            forceOn.structSize = sizeof(forceOn);
            forceOn.updateMask = pc_compat::ffx_xbox::kFsrControlUpdateForceFallback;
            forceOn.forceFallback = 1u;
            CHECK(loaderShim.Configure(nullptr, &forceOn.header) == FFX_API_RETURN_OK);
            RunUpscaleEndToEndTest("3E_HW_FORCE_FALLBACK_COLOR_ONLY", loaderShim, hwGpu, true, false, false, true);
            pc_compat::ffx_xbox::FfxConfigureDescPcCompatControl forceOff{};
            forceOff.header.type = pc_compat::ffx_xbox::kFfxApiConfigureDescTypePcCompatControl;
            forceOff.structSize = sizeof(forceOff);
            forceOff.updateMask = pc_compat::ffx_xbox::kFsrControlUpdateForceFallback;
            forceOff.forceFallback = 0u;
            CHECK(loaderShim.Configure(nullptr, &forceOff.header) == FFX_API_RETURN_OK);
        }
    }

    // WARP Software Fallback + D3D12 Debug Layer
    D3D12Harness warpGpu;
    const bool hasWarp = warpGpu.Init(true, true);
    CHECK(hasWarp);
    if (hasWarp) {
        RunExternalPassBindingsTests(warpGpu);
        RunUpscaleEndToEndTest("4_WARP_FALLBACK", loaderShim, warpGpu, true, false, false);
        RunUpscaleEndToEndTest("5_WARP_COLOR_ONLY_FALLBACK", loaderShim, warpGpu, true, true, false, true);
    }

    // Verify the counters from the combined hardware and WARP sequence above.
    if (hasHw) {
        std::printf("[TEST 6] Sibling telemetry_ffx_xbox.txt verification...\n");
        CHECK(std::filesystem::is_regular_file(telSiblingFile, fsEc));
        const std::string telFinal = ReadTextFile(telSiblingFile);
        std::printf("  telemetry_ffx_xbox.txt: %s", telFinal.c_str());
        CHECK(telFinal.find("[pc_compat][fsr_xbox_telemetry] ") == 0u);
        const uint64_t createSdkOk = std::stoull(ExtractTelemetryValue(telFinal, "create_sdk_ok"));
        const uint64_t createFbOk = std::stoull(ExtractTelemetryValue(telFinal, "create_fb_ok"));
        const uint64_t createFail = std::stoull(ExtractTelemetryValue(telFinal, "create_fail"));
        const uint64_t destroyOk = std::stoull(ExtractTelemetryValue(telFinal, "destroy_ok"));
        const uint64_t queryOk = std::stoull(ExtractTelemetryValue(telFinal, "query_ok"));
        const uint64_t configureOk = std::stoull(ExtractTelemetryValue(telFinal, "configure_ok"));
        const uint64_t dispatchSdkOk = std::stoull(ExtractTelemetryValue(telFinal, "dispatch_sdk_ok"));
        const uint64_t dispatchFbOk = std::stoull(ExtractTelemetryValue(telFinal, "dispatch_fb_ok"));
        const uint64_t dispatchReactOk = std::stoull(ExtractTelemetryValue(telFinal, "dispatch_react_ok"));
        const uint64_t dispatchFail = std::stoull(ExtractTelemetryValue(telFinal, "dispatch_fail"));
        CHECK(createSdkOk >= 4u);
        CHECK(createFbOk >= 1u);
        CHECK(createSdkOk + createFbOk == 7u);
        CHECK(createFail == 0u);
        CHECK(destroyOk == 7u);
        CHECK(queryOk >= 30u);
        CHECK(configureOk == 5u);
        CHECK(dispatchSdkOk >= 12u);
        CHECK(dispatchFbOk >= 8u);
        CHECK(dispatchSdkOk + dispatchFbOk == 24u);
        CHECK(dispatchReactOk == 0u);
        CHECK(dispatchFail == 1u);
        CHECK(ExtractTelemetryValue(telFinal, "last_error") == "0x6");
        CHECK(ExtractTelemetryValue(telFinal, "last_fail_stage") == "dispatch_missing_inputs");
        CHECK(ExtractTelemetryValue(telFinal, "render") == "320x180");
        CHECK(ExtractTelemetryValue(telFinal, "display") == "480x270");
        CHECK(ExtractTelemetryValue(telFinal, "depth_fmt") == "0");
        CHECK(ExtractTelemetryValue(telFinal, "has_depth") == "0");
        CHECK(ExtractTelemetryValue(telFinal, "has_mv") == "0");
        CHECK(ExtractTelemetryValue(telFinal, "used_scratch") == "1");
        const std::string providerVal = ExtractTelemetryValue(telFinal, "provider");
        CHECK(!providerVal.empty() && providerVal != "none");
        const std::string dllVal = ExtractTelemetryValue(telFinal, "dll");
        CHECK(dllVal.find("amd_fidelityfx_dx12.dll") != std::string::npos);
    }

    if (hasWarp) {
        RunDynamicResFallbackAndConcurrencyTest(loaderShim, warpGpu);
        if (warpOnly) {
            RunUpscaleEndToEndTest("9_WARP_D24_RELEASE_BEFORE_SUBMIT", loaderShim, warpGpu, true, false, true,
                                   false, DXGI_FORMAT_R24G8_TYPELESS, 16.6667f, true);
            RunUpscaleEndToEndTest("9_WARP_PACKED_HDR", loaderShim, warpGpu, true, false, true,
                                   false, DXGI_FORMAT_R32_FLOAT, 16.6667f, false, true);
        }
    }

    if (hasHw) {
        RunUpscaleEndToEndTest("9_HW_D24_RELEASE_BEFORE_SUBMIT", loaderShim, hwGpu, true, false, true,
                               false, DXGI_FORMAT_R24G8_TYPELESS, 16.6667f, true);
        RunUpscaleEndToEndTest("9_HW_PACKED_HDR", loaderShim, hwGpu, true, false, true,
                               false, DXGI_FORMAT_R32_FLOAT, 16.6667f, false, true);
        RunNonCommonInputStateAndReactiveMaskTest("9A_HW_NON_COMMON_STATES_AND_REACTIVE", loaderShim, hwGpu);
        RunFsrVsBypassPixelParityAndProbeLogTest("9B_HW_FSR_VS_BYPASS_PARITY_AND_PROBE", loaderShim, hwGpu, telDir);
        RunRestoreFailureFailClosedTest("9C_HW_RESTORE_FAILURE_FAIL_CLOSED", loaderShim, hwGpu, telSiblingFile);
        RunMixedMipStateRestoreReadbackTest("9D_HW_MIXED_MIP_STATE_RESTORE_AND_READBACK", loaderShim, hwGpu);
        RunOffDescriptorRecordingLifetimeTest(loaderShim, hwGpu);
    }

    RunDescriptorValidationTest(loaderShim);
    RunDescriptorValidationTest(upscalerShim);

    // Unload shims explicitly to exercise DLL_PROCESS_DETACH flush, then clean up temp dir
    if (upscalerShim.mod) {
        ::FreeLibrary(upscalerShim.mod);
        upscalerShim.mod = nullptr;
    }
    if (loaderShim.mod) {
        ::FreeLibrary(loaderShim.mod);
        loaderShim.mod = nullptr;
    }
    CHECK(std::filesystem::is_regular_file(telSiblingFile, fsEc));
    std::filesystem::remove_all(telDir, fsEc);

    if (g_failures == 0) {
        std::printf("\nALL TESTS PASSED (0 failures).\n");
        return 0;
    }
    std::fprintf(stderr, "\nTESTS FAILED (%d failures).\n", g_failures);
    return 1;
}

