#pragma once

#include "../../core/d3d12_xs_internal.h"
#include "../../memory/scarlett_backing_budget.h"
#include "../../scarlett_resource_registry.h"
#include "../../scarlett_vram_budget.h"
#include "../../test_common_runner.h"
#include "../fixtures/environment_process_fixture.h"

#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace pc_compat::tests::memory {

namespace detail {

// Thread-safe COM private-data storage matching D3D12 SetPrivateDataInterface /
// GetPrivateData lifetime semantics (AddRef on store and on GetPrivateData,
// automatic Release on overwrite or object destruction).
class MockPrivateDataStore final {
public:
    ~MockPrivateDataStore() noexcept { Clear(); }

    HRESULT GetPrivateData(REFGUID guid, UINT* pDataSize, void* pData) noexcept
    {
        if (!pDataSize) return E_INVALIDARG;
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& item : entries_) {
            if (::IsEqualGUID(item.guid, guid)) {
                const UINT needed = static_cast<UINT>(sizeof(IUnknown*));
                if (!pData) {
                    *pDataSize = needed;
                    return S_OK;
                }
                if (*pDataSize < needed) {
                    *pDataSize = needed;
                    return DXGI_ERROR_MORE_DATA;
                }
                *pDataSize = needed;
                IUnknown* ptr = item.iface.Get();
                if (ptr) ptr->AddRef();
                std::memcpy(pData, &ptr, sizeof(ptr));
                return S_OK;
            }
        }
        return DXGI_ERROR_NOT_FOUND;
    }

    HRESULT SetPrivateDataInterface(REFGUID guid, const IUnknown* pData) noexcept
    {
        Microsoft::WRL::ComPtr<IUnknown> replaced;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (size_t i = 0u; i < entries_.size(); ++i) {
                if (::IsEqualGUID(entries_[i].guid, guid)) {
                    replaced = std::move(entries_[i].iface);
                    if (pData) {
                        entries_[i].iface = const_cast<IUnknown*>(pData);
                    } else {
                        entries_.erase(entries_.begin() + static_cast<ptrdiff_t>(i));
                    }
                    return S_OK;
                }
            }
            if (pData) {
                try {
                    Entry e{};
                    e.guid = guid;
                    e.iface = const_cast<IUnknown*>(pData);
                    entries_.push_back(std::move(e));
                } catch (...) {
                    return E_OUTOFMEMORY;
                }
            }
        }
        return S_OK;
    }

    void Clear() noexcept
    {
        std::vector<Entry> doomed;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            doomed.swap(entries_);
        }
        // Release stored interfaces outside mutex_ in case a tag destructor re-enters.
        doomed.clear();
    }

private:
    struct Entry {
        GUID guid{};
        Microsoft::WRL::ComPtr<IUnknown> iface;
    };

    std::mutex mutex_;
    std::vector<Entry> entries_;
};

class MockD3D12Resource final : public ID3D12Resource {
public:
    MockD3D12Resource(
        const D3D12_RESOURCE_DESC& desc,
        D3D12_HEAP_TYPE heapType = D3D12_HEAP_TYPE_DEFAULT,
        D3D12_GPU_VIRTUAL_ADDRESS gpuVa = 0ull) noexcept
        : desc_(desc), gpuVa_(gpuVa)
    {
        heapProps_.Type = heapType;
        heapProps_.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
        heapProps_.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
        heapProps_.CreationNodeMask = 1u;
        heapProps_.VisibleNodeMask = 1u;
    }

    static Microsoft::WRL::ComPtr<MockD3D12Resource> CreateBuffer(
        UINT64 width,
        D3D12_HEAP_TYPE heapType = D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) noexcept
    {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Alignment = 0ull;
        desc.Width = width;
        desc.Height = 1u;
        desc.DepthOrArraySize = 1u;
        desc.MipLevels = 1u;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc.Count = 1u;
        desc.SampleDesc.Quality = 0u;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = flags;
        Microsoft::WRL::ComPtr<MockD3D12Resource> res;
        res.Attach(new (std::nothrow) MockD3D12Resource(desc, heapType));
        return res;
    }

    static Microsoft::WRL::ComPtr<MockD3D12Resource> CreateTexture2D(
        UINT64 width,
        UINT height,
        UINT16 mips = 1u,
        D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
        DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM) noexcept
    {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Alignment = 0ull;
        desc.Width = width;
        desc.Height = height;
        desc.DepthOrArraySize = 1u;
        desc.MipLevels = mips;
        desc.Format = format;
        desc.SampleDesc.Count = 1u;
        desc.SampleDesc.Quality = 0u;
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        desc.Flags = flags;
        Microsoft::WRL::ComPtr<MockD3D12Resource> res;
        res.Attach(new (std::nothrow) MockD3D12Resource(desc, D3D12_HEAP_TYPE_DEFAULT));
        return res;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) noexcept override
    {
        if (!ppvObject) return E_POINTER;
        *ppvObject = nullptr;
        if (::IsEqualIID(riid, __uuidof(IUnknown)) ||
            ::IsEqualIID(riid, __uuidof(ID3D12Object)) ||
            ::IsEqualIID(riid, __uuidof(ID3D12DeviceChild)) ||
            ::IsEqualIID(riid, __uuidof(ID3D12Pageable)) ||
            ::IsEqualIID(riid, __uuidof(ID3D12Resource))) {
            *ppvObject = static_cast<ID3D12Resource*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override
    {
        return refs_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() noexcept override
    {
        const ULONG rem = refs_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (rem == 0u) delete this;
        return rem;
    }

    HRESULT STDMETHODCALLTYPE GetPrivateData(
        REFGUID guid, UINT* pDataSize, void* pData) noexcept override
    {
        return privateData_.GetPrivateData(guid, pDataSize, pData);
    }

    HRESULT STDMETHODCALLTYPE SetPrivateData(
        REFGUID, UINT, const void*) noexcept override
    {
        return E_NOTIMPL;
    }

    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(
        REFGUID guid, const IUnknown* pData) noexcept override
    {
        return privateData_.SetPrivateDataInterface(guid, pData);
    }

    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR) noexcept override { return S_OK; }

    HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void** ppvDevice) noexcept override
    {
        if (ppvDevice) *ppvDevice = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE Map(UINT, const D3D12_RANGE*, void**) noexcept override
    {
        return E_NOTIMPL;
    }

    void STDMETHODCALLTYPE Unmap(UINT, const D3D12_RANGE*) noexcept override {}

    D3D12_RESOURCE_DESC STDMETHODCALLTYPE GetDesc() noexcept override { return desc_; }

    D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE GetGPUVirtualAddress() noexcept override
    {
        return gpuVa_;
    }

    HRESULT STDMETHODCALLTYPE WriteToSubresource(
        UINT, const D3D12_BOX*, const void*, UINT, UINT) noexcept override
    {
        return E_NOTIMPL;
    }

    HRESULT STDMETHODCALLTYPE ReadFromSubresource(
        void*, UINT, UINT, UINT, const D3D12_BOX*) noexcept override
    {
        return E_NOTIMPL;
    }

    HRESULT STDMETHODCALLTYPE GetHeapProperties(
        D3D12_HEAP_PROPERTIES* pHeapProperties, D3D12_HEAP_FLAGS* pHeapFlags) noexcept override
    {
        if (pHeapProperties) *pHeapProperties = heapProps_;
        if (pHeapFlags) *pHeapFlags = D3D12_HEAP_FLAG_NONE;
        return S_OK;
    }

private:
    ~MockD3D12Resource() noexcept = default;

    std::atomic<ULONG> refs_{1u};
    D3D12_RESOURCE_DESC desc_{};
    D3D12_HEAP_PROPERTIES heapProps_{};
    D3D12_GPU_VIRTUAL_ADDRESS gpuVa_ = 0ull;
    MockPrivateDataStore privateData_;
};

class MockD3D12Heap final : public ID3D12Heap {
public:
    MockD3D12Heap(UINT64 sizeBytes, D3D12_HEAP_TYPE heapType = D3D12_HEAP_TYPE_DEFAULT) noexcept
    {
        desc_.SizeInBytes = sizeBytes;
        desc_.Properties.Type = heapType;
        desc_.Properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
        desc_.Properties.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
        desc_.Properties.CreationNodeMask = 1u;
        desc_.Properties.VisibleNodeMask = 1u;
        desc_.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        desc_.Flags = D3D12_HEAP_FLAG_NONE;
    }

    static Microsoft::WRL::ComPtr<MockD3D12Heap> Create(
        UINT64 sizeBytes, D3D12_HEAP_TYPE heapType = D3D12_HEAP_TYPE_DEFAULT) noexcept
    {
        Microsoft::WRL::ComPtr<MockD3D12Heap> heap;
        heap.Attach(new (std::nothrow) MockD3D12Heap(sizeBytes, heapType));
        return heap;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) noexcept override
    {
        if (!ppvObject) return E_POINTER;
        *ppvObject = nullptr;
        if (::IsEqualIID(riid, __uuidof(IUnknown)) ||
            ::IsEqualIID(riid, __uuidof(ID3D12Object)) ||
            ::IsEqualIID(riid, __uuidof(ID3D12DeviceChild)) ||
            ::IsEqualIID(riid, __uuidof(ID3D12Pageable)) ||
            ::IsEqualIID(riid, __uuidof(ID3D12Heap))) {
            *ppvObject = static_cast<ID3D12Heap*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override
    {
        return refs_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() noexcept override
    {
        const ULONG rem = refs_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (rem == 0u) delete this;
        return rem;
    }

    HRESULT STDMETHODCALLTYPE GetPrivateData(
        REFGUID guid, UINT* pDataSize, void* pData) noexcept override
    {
        return privateData_.GetPrivateData(guid, pDataSize, pData);
    }

    HRESULT STDMETHODCALLTYPE SetPrivateData(
        REFGUID, UINT, const void*) noexcept override
    {
        return E_NOTIMPL;
    }

    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(
        REFGUID guid, const IUnknown* pData) noexcept override
    {
        return privateData_.SetPrivateDataInterface(guid, pData);
    }

    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR) noexcept override { return S_OK; }

    HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void** ppvDevice) noexcept override
    {
        if (ppvDevice) *ppvDevice = nullptr;
        return E_NOINTERFACE;
    }

    D3D12_HEAP_DESC STDMETHODCALLTYPE GetDesc() noexcept override { return desc_; }

private:
    ~MockD3D12Heap() noexcept = default;

    std::atomic<ULONG> refs_{1u};
    D3D12_HEAP_DESC desc_{};
    MockPrivateDataStore privateData_;
};

} // namespace detail

// Pure-CPU oracle verifying P07 ScarlettResourceAddressRegistry invariants:
//   1. Domain-split TLS epochs (BufferMutationEpoch vs TextureMutationEpoch),
//      plus strict global-epoch fallback on interval/fallback/negative hits so
//      a cross-dimension exact-base registration immediately supersedes an
//      enclosing buffer interval hit.
//   2. FlatNativeTable::bindingCount + FlatTokenTable + 2-way POD TLS token
//      cache across multi-binding projected buffers, exact-token queries,
//      out-of-range checks, mixed-domain pair checks, and ABA native reuse.
//   3. Cache-line-aligned AtomicRangeBounds (bufBounds & exactTexBounds)
//      early-outs and boundary-removal rescans.
inline pc_compat::test_runner::CaseResult RunP07DomainSplitEpochAndMultiBindingOracle()
{
    using Microsoft::WRL::ComPtr;
    using pc_compat::test_runner::CaseResult;
    using Registry = pc_compat::ScarlettResourceAddressRegistry;

    auto reg = Registry::Create();
    if (!reg) return CaseResult::Fail("ScarlettResourceAddressRegistry::Create failed");

    // -----------------------------------------------------------------------
    // 1. Domain-split epoch isolation + cross-dimension interval soundness
    // -----------------------------------------------------------------------
    {
        const UINT64 kBufVa = 0x10000000ull;
        const UINT64 kBufBytes = 256ull * 1024ull;
        auto bufRes = detail::MockD3D12Resource::CreateBuffer(kBufBytes);
        if (!bufRes) return CaseResult::Fail("MockD3D12Resource::CreateBuffer OOM");

        auto bufReg = reg->Register(kBufVa, kBufBytes, bufRes.Get());
        if (!bufReg.Valid()) return CaseResult::Fail("Register(buffer) failed");

        const UINT64 bufEpoch0 = reg->BufferMutationEpoch();
        const UINT64 texEpoch0 = reg->TextureMutationEpoch();
        const UINT64 globEpoch0 = reg->MutationEpoch();

        // Warm exact-base, native, token, and interior-interval TLS caches.
        Registry::SpanMetadata meta{};
        if (!reg->TryPeekAnyMetadata(kBufVa, meta, D3D12_RESOURCE_DIMENSION_BUFFER) ||
            meta.token != bufReg.Token() || !meta.exactBase) {
            return CaseResult::Fail("Exact-base buffer TryPeekAnyMetadata failed");
        }
        if (!reg->TryPeekByNativeMetadata(bufRes.Get(), meta) ||
            meta.token != bufReg.Token() || meta.hasOtherNativeBindings) {
            return CaseResult::Fail("TryPeekByNativeMetadata(single) mismatch");
        }
        if (!reg->IsNativeBindingCurrent(bufRes.Get(), bufReg.Token())) {
            return CaseResult::Fail("IsNativeBindingCurrent(buffer) failed");
        }
        if (!reg->TryPeekAnyMetadata(kBufVa + 0x4000ull, meta, D3D12_RESOURCE_DIMENSION_BUFFER) ||
            meta.token != bufReg.Token() || meta.offset != 0x4000ull || meta.exactBase) {
            return CaseResult::Fail("Interior-interval buffer TryPeekAnyMetadata failed");
        }
        // Negative hit at an unmapped VA.
        const UINT64 kEmptyVa = 0x22000000ull;
        if (reg->TryPeekAnyMetadata(kEmptyVa, meta, D3D12_RESOURCE_DIMENSION_BUFFER)) {
            return CaseResult::Fail("Expected negative hit at unmapped VA");
        }

        // Churn 16 disjoint textures: TextureMutationEpoch & MutationEpoch must advance
        // while BufferMutationEpoch stays strictly unchanged.
        for (UINT64 i = 0ull; i < 16ull; ++i) {
            auto tex = detail::MockD3D12Resource::CreateTexture2D(64u, 64u);
            if (!tex) return CaseResult::Fail("MockD3D12Resource::CreateTexture2D OOM");
            auto texReg = reg->Register(0x30000000ull + i * 0x100000ull, 65536ull, tex.Get());
            if (!texReg.Valid()) return CaseResult::Fail("Register(disjoint texture) failed");
        }
        if (reg->BufferMutationEpoch() != bufEpoch0) {
            return CaseResult::Fail("Texture churn unexpectedly bumped BufferMutationEpoch");
        }
        if (reg->TextureMutationEpoch() < texEpoch0 + 64ull ||
            reg->MutationEpoch() < globEpoch0 + 64ull) {
            return CaseResult::Fail("Texture churn did not advance TextureMutationEpoch/MutationEpoch");
        }
        // Buffer exact-base & native lookups remain valid across texture churn.
        if (!reg->TryPeekAnyMetadata(kBufVa, meta, D3D12_RESOURCE_DIMENSION_BUFFER) ||
            meta.token != bufReg.Token() || !meta.exactBase ||
            !reg->TryPeekByNativeMetadata(bufRes.Get(), meta) ||
            meta.token != bufReg.Token() ||
            !reg->IsNativeBindingCurrent(bufRes.Get(), bufReg.Token())) {
            return CaseResult::Fail("Buffer lookup corrupted after texture churn");
        }

        // Cross-dimension soundness check: registering a texture at kBufVa + 0x4000
        // MUST immediately supersede the cached interior-interval buffer lookup
        // (exactFall beats intPref in TierWinners::PickBest).
        auto interiorTex = detail::MockD3D12Resource::CreateTexture2D(128u, 128u);
        auto negFillTex = detail::MockD3D12Resource::CreateTexture2D(64u, 64u);
        if (!interiorTex || !negFillTex) return CaseResult::Fail("Mock texture OOM");
        auto interiorTexReg = reg->Register(kBufVa + 0x4000ull, 65536ull, interiorTex.Get());
        auto negFillReg = reg->Register(kEmptyVa, 65536ull, negFillTex.Get());
        if (!interiorTexReg.Valid() || !negFillReg.Valid()) {
            return CaseResult::Fail("Register(cross-dim texture) failed");
        }
        if (!reg->TryPeekAnyMetadata(kBufVa + 0x4000ull, meta, D3D12_RESOURCE_DIMENSION_BUFFER) ||
            meta.token != interiorTexReg.Token() || !meta.exactBase ||
            meta.desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
            return CaseResult::Fail(
                "Interval buffer TLS entry failed to invalidate on cross-dim exact-base texture");
        }
        if (!reg->TryPeekAnyMetadata(kEmptyVa, meta, D3D12_RESOURCE_DIMENSION_BUFFER) ||
            meta.token != negFillReg.Token() || !meta.exactBase) {
            return CaseResult::Fail(
                "Negative TLS entry failed to invalidate on cross-dim texture registration");
        }
    }

    // -----------------------------------------------------------------------
    // 2. Multi-binding projected buffers, FlatTokenTable, TlTokenTag & ABA
    // -----------------------------------------------------------------------
    {
        auto sharedBuf = detail::MockD3D12Resource::CreateBuffer(1024ull * 1024ull);
        auto auxTex = detail::MockD3D12Resource::CreateTexture2D(64u, 64u);
        if (!sharedBuf || !auxTex) return CaseResult::Fail("Mock resource OOM");

        const UINT64 va1 = 0x40000000ull;
        const UINT64 va2 = 0x40100000ull;
        const UINT64 va3 = 0x40200000ull;
        const UINT64 span = 64ull * 1024ull;

        auto p1 = reg->RegisterProjectedBuffer(va1, span, sharedBuf.Get(), 0ull);
        auto p2 = reg->RegisterProjectedBuffer(va2, span, sharedBuf.Get(), span);
        auto p3 = reg->RegisterProjectedBuffer(va3, span, sharedBuf.Get(), span * 2ull);
        auto texReg = reg->Register(0x41000000ull, 65536ull, auxTex.Get());
        if (!p1.Valid() || !p2.Valid() || !p3.Valid() || !texReg.Valid()) {
            return CaseResult::Fail("RegisterProjectedBuffer multi-binding setup failed");
        }
        const UINT64 t1 = p1.Token();
        const UINT64 t2 = p2.Token();
        const UINT64 t3 = p3.Token();
        const UINT64 tTex = texReg.Token();

        Registry::SpanMetadata meta{};
        if (!reg->TryPeekByNativeMetadata(sharedBuf.Get(), meta) ||
            meta.token != t3 || !meta.hasOtherNativeBindings) {
            return CaseResult::Fail("FlatNativeTable bindingCount/latest mismatch on 3 bindings");
        }

        // Probe non-latest token (t1) twice: cold (FlatTokenTable) then hot (TlTokenTag TLS).
        for (int pass = 0; pass < 2; ++pass) {
            if (!reg->TryPeekBufferMetadataAtAddress(sharedBuf.Get(), va1 + 0x200ull, meta, t1) ||
                meta.token != t1 || meta.offset != 0x200ull || meta.exactBase ||
                !meta.hasOtherNativeBindings || meta.nativeBaseOffset != 0ull) {
                return CaseResult::Fail("TryPeekBufferMetadataAtAddress(t1) mismatch");
            }
            // Out-of-range for t1 must fail even when cached in TlTokenTag.
            if (reg->TryPeekBufferMetadataAtAddress(sharedBuf.Get(), va1 + span, meta, t1)) {
                return CaseResult::Fail("TryPeekBufferMetadataAtAddress accepted out-of-range address");
            }
            if (!reg->IsNativeBindingCurrent(sharedBuf.Get(), t1) ||
                !reg->IsNativeBindingCurrent(sharedBuf.Get(), t2) ||
                !reg->IsNativeBindingCurrent(sharedBuf.Get(), t3) ||
                reg->IsNativeBindingCurrent(sharedBuf.Get(), 0xDEADBEEFull)) {
                return CaseResult::Fail("IsNativeBindingCurrent mismatch on multi-binding buffer");
            }
            if (!reg->IsNativeBindingPairCurrent(sharedBuf.Get(), t1, sharedBuf.Get(), t3)) {
                return CaseResult::Fail("IsNativeBindingPairCurrent(buffer, buffer) failed");
            }
            // Mixed-domain pair (buffer + texture) exercises triplet global quiescent verification.
            if (!reg->IsNativeBindingPairCurrent(sharedBuf.Get(), t1, auxTex.Get(), tTex)) {
                return CaseResult::Fail("IsNativeBindingPairCurrent(buffer, texture) failed");
            }
        }

        // Unregister p2 and p3; p1 becomes sole remaining binding -> hasOtherNativeBindings == false.
        p2.Reset();
        p3.Reset();
        if (!reg->TryPeekByNativeMetadata(sharedBuf.Get(), meta) ||
            meta.token != t1 || meta.hasOtherNativeBindings) {
            return CaseResult::Fail("hasOtherNativeBindings did not clear after removing siblings");
        }
        if (reg->IsNativeBindingCurrent(sharedBuf.Get(), t2) ||
            reg->IsNativeBindingCurrent(sharedBuf.Get(), t3) ||
            reg->IsNativeBindingPairCurrent(sharedBuf.Get(), t1, sharedBuf.Get(), t3)) {
            return CaseResult::Fail("Stale token remained current after Unregister");
        }

        // ABA native-pointer reuse: unregister p1 and re-register on the SAME native pointer.
        p1.Reset();
        auto p4 = reg->RegisterProjectedBuffer(va1, span, sharedBuf.Get(), 0ull);
        if (!p4.Valid() || p4.Token() == t1) {
            return CaseResult::Fail("ABA re-register did not allocate a fresh token");
        }
        if (reg->IsNativeBindingCurrent(sharedBuf.Get(), t1) ||
            !reg->IsNativeBindingCurrent(sharedBuf.Get(), p4.Token())) {
            return CaseResult::Fail("ABA stale token accepted after native pointer reuse");
        }
    }

    // -----------------------------------------------------------------------
    // 3. AtomicRangeBounds (bufBounds & exactTexBounds) + boundary rescan
    // -----------------------------------------------------------------------
    {
        reg->Clear();

        // Empty-registry lock-free early-out checks.
        ComPtr<ID3D12Resource> resolvedBuf;
        if (reg->HasOverlappingBufferAlias(0x50000000ull, 4096ull, nullptr) ||
            reg->ResolveBuffer(0x50000000ull, 4096ull, resolvedBuf) != E_NOTIMPL) {
            return CaseResult::Fail("Empty bufBounds early-out failed");
        }
        Registry::ResolvedEntry texOut{};
        std::vector<Registry::ResolvedEntry> twins;
        if (reg->ResolveExactBaseGpuTarget(
                0x60000000ull, D3D12_RESOURCE_DIMENSION_TEXTURE2D, 64u, 64u, 1u, 1u, texOut) ||
            reg->ResolveExactBasePlacedTwins(
                0x60000000ull, D3D12_RESOURCE_DIMENSION_TEXTURE2D, nullptr, twins) != 0u) {
            return CaseResult::Fail("Empty exactTexBounds early-out failed");
        }

        // Register 3 buffers at min / mid / max VAs.
        auto bMin = detail::MockD3D12Resource::CreateBuffer(65536ull);
        auto bMid = detail::MockD3D12Resource::CreateBuffer(65536ull);
        auto bMax = detail::MockD3D12Resource::CreateBuffer(65536ull);
        if (!bMin || !bMid || !bMax) return CaseResult::Fail("Mock buffer OOM");

        auto rMin = reg->Register(0x50200000ull, 65536ull, bMin.Get());
        auto rMid = reg->Register(0x50400000ull, 65536ull, bMid.Get());
        auto rMax = reg->Register(0x50800000ull, 65536ull, bMax.Get());
        if (!rMin.Valid() || !rMid.Valid() || !rMax.Valid()) {
            return CaseResult::Fail("Bounds test buffer registration failed");
        }
        if (reg->HasOverlappingBufferAlias(0x50100000ull, 65536ull, nullptr) ||
            reg->HasOverlappingBufferAlias(0x50900000ull, 65536ull, nullptr) ||
            !reg->HasOverlappingBufferAlias(0x50408000ull, 4096ull, nullptr) ||
            reg->ResolveBuffer(0x50400000ull, 4096ull, resolvedBuf) != S_OK ||
            resolvedBuf.Get() != bMid.Get()) {
            return CaseResult::Fail("Active bufBounds check failed");
        }
        // Remove min & max boundaries -> triggers boundary rescan, leaving mid intact.
        rMin.Reset();
        rMax.Reset();
        if (reg->HasOverlappingBufferAlias(0x50200000ull, 65536ull, nullptr) ||
            reg->HasOverlappingBufferAlias(0x50800000ull, 65536ull, nullptr) ||
            !reg->HasOverlappingBufferAlias(0x50400000ull, 4096ull, nullptr) ||
            reg->ResolveBuffer(0x50400000ull, 4096ull, resolvedBuf) != S_OK) {
            return CaseResult::Fail("bufBounds boundary-removal rescan mismatch");
        }
        rMid.Reset();
        if (reg->HasOverlappingBufferAlias(0x50400000ull, 4096ull, nullptr)) {
            return CaseResult::Fail("bufBounds did not clear after removing last buffer");
        }

        // Exact-base texture bounds + placed twins + boundary rescan.
        auto tMin = detail::MockD3D12Resource::CreateTexture2D(64u, 64u);
        auto tMidA = detail::MockD3D12Resource::CreateTexture2D(64u, 64u);
        auto tMidB = detail::MockD3D12Resource::CreateTexture2D(64u, 64u);
        auto tMax = detail::MockD3D12Resource::CreateTexture2D(64u, 64u);
        if (!tMin || !tMidA || !tMidB || !tMax) return CaseResult::Fail("Mock texture OOM");

        auto trMin = reg->Register(0x60200000ull, 65536ull, tMin.Get());
        auto trMidA = reg->Register(0x60400000ull, 65536ull, tMidA.Get());
        auto trMidB = reg->Register(0x60400000ull, 65536ull, tMidB.Get());
        auto trMax = reg->Register(0x60800000ull, 65536ull, tMax.Get());
        if (!trMin.Valid() || !trMidA.Valid() || !trMidB.Valid() || !trMax.Valid()) {
            return CaseResult::Fail("Bounds test texture registration failed");
        }
        if (reg->ResolveExactBaseGpuTarget(
                0x60100000ull, D3D12_RESOURCE_DIMENSION_TEXTURE2D, 64u, 64u, 1u, 1u, texOut) ||
            !reg->ResolveExactBaseGpuTarget(
                0x60400000ull, D3D12_RESOURCE_DIMENSION_TEXTURE2D, 64u, 64u, 1u, 1u, texOut) ||
            reg->ResolveExactBasePlacedTwins(
                0x60400000ull, D3D12_RESOURCE_DIMENSION_TEXTURE2D, tMidA.Get(), twins) != 1u ||
            twins[0].native.Get() != tMidB.Get()) {
            return CaseResult::Fail("Active exactTexBounds lookup failed");
        }
        trMin.Reset();
        trMax.Reset();
        if (reg->ResolveExactBaseGpuTarget(
                0x60200000ull, D3D12_RESOURCE_DIMENSION_TEXTURE2D, 64u, 64u, 1u, 1u, texOut) ||
            reg->ResolveExactBaseGpuTarget(
                0x60800000ull, D3D12_RESOURCE_DIMENSION_TEXTURE2D, 64u, 64u, 1u, 1u, texOut) ||
            !reg->ResolveExactBaseGpuTarget(
                0x60400000ull, D3D12_RESOURCE_DIMENSION_TEXTURE2D, 64u, 64u, 1u, 1u, texOut)) {
            return CaseResult::Fail("exactTexBounds boundary-removal rescan mismatch");
        }
    }

    return CaseResult::Pass("P07 domain-split epochs, multi-binding TLS/FlatTokenTable, and AtomicRangeBounds verified");
}

// Multi-threaded ABA / remap / boundary-rescan stress oracle for P07.
// 4 concurrent readers validate persistent sentinels (zero false negatives)
// while 2 writers continuously churn boundary buffers, lazy->attached bindings,
// projected multi-bindings, and textures.
inline pc_compat::test_runner::CaseResult RunP07ConcurrentAbaRemapStressOracle()
{
    using Microsoft::WRL::ComPtr;
    using pc_compat::test_runner::CaseResult;
    using Registry = pc_compat::ScarlettResourceAddressRegistry;

    auto reg = Registry::Create();
    if (!reg) return CaseResult::Fail("ScarlettResourceAddressRegistry::Create failed");

    constexpr UINT64 kSentBufVa = 0x70400000ull;
    constexpr UINT64 kSentTexVa = 0x70500000ull;
    constexpr UINT64 kSentProjVa1 = 0x70600000ull;
    constexpr UINT64 kSentProjVa2 = 0x70680000ull;
    constexpr UINT64 kSpan = 65536ull;

    auto sentBuf = detail::MockD3D12Resource::CreateBuffer(kSpan);
    auto sentTex = detail::MockD3D12Resource::CreateTexture2D(64u, 64u);
    auto sentProjBuf = detail::MockD3D12Resource::CreateBuffer(256ull * 1024ull);
    if (!sentBuf || !sentTex || !sentProjBuf) {
        return CaseResult::Fail("Sentinel MockD3D12Resource OOM");
    }

    auto sentBufReg = reg->Register(kSentBufVa, kSpan, sentBuf.Get());
    auto sentTexReg = reg->Register(kSentTexVa, kSpan, sentTex.Get());
    auto sentProjReg1 = reg->RegisterProjectedBuffer(kSentProjVa1, kSpan, sentProjBuf.Get(), 0ull);
    auto sentProjReg2 = reg->RegisterProjectedBuffer(kSentProjVa2, kSpan, sentProjBuf.Get(), kSpan);
    if (!sentBufReg.Valid() || !sentTexReg.Valid() ||
        !sentProjReg1.Valid() || !sentProjReg2.Valid()) {
        return CaseResult::Fail("Sentinel registration failed");
    }

    const UINT64 sentBufTok = sentBufReg.Token();
    const UINT64 sentTexTok = sentTexReg.Token();
    const UINT64 sentProjTok1 = sentProjReg1.Token();
    const UINT64 sentProjTok2 = sentProjReg2.Token();

    const UINT64 startGlobal = reg->MutationEpoch();
    const UINT64 startBuf = reg->BufferMutationEpoch();
    const UINT64 startTex = reg->TextureMutationEpoch();

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> failures{0ull};
    std::atomic<uint64_t> readerOps{0ull};

    constexpr int kReaderCount = 4;
    constexpr int kWriterIters = 800;

    std::vector<std::thread> readers;
    readers.reserve(kReaderCount);
    for (int r = 0; r < kReaderCount; ++r) {
        readers.emplace_back([&, r]() noexcept {
            Registry::SpanMetadata meta{};
            Registry::ResolvedEntry resolved{};
            ComPtr<ID3D12Resource> bufOut;
            std::vector<Registry::ResolvedEntry> aliases;
            std::vector<Registry::ResolvedEntry> twins;
            uint64_t localOps = 0ull;
            while (!stop.load(std::memory_order_acquire)) {
                if (!reg->TryPeekAnyMetadata(kSentBufVa, meta, D3D12_RESOURCE_DIMENSION_BUFFER) ||
                    meta.token != sentBufTok) {
                    failures.fetch_add(1ull, std::memory_order_relaxed);
                }
                if (!reg->TryPeekAnyMetadata(kSentTexVa, meta, D3D12_RESOURCE_DIMENSION_TEXTURE2D) ||
                    meta.token != sentTexTok) {
                    failures.fetch_add(1ull, std::memory_order_relaxed);
                }
                if (!reg->TryPeekBufferMetadataAtAddress(
                        sentProjBuf.Get(), kSentProjVa1 + 0x100ull, meta, sentProjTok1) ||
                    meta.token != sentProjTok1 || meta.offset != 0x100ull ||
                    !meta.hasOtherNativeBindings) {
                    failures.fetch_add(1ull, std::memory_order_relaxed);
                }
                if (!reg->IsNativeBindingCurrent(sentProjBuf.Get(), sentProjTok1) ||
                    !reg->IsNativeBindingCurrent(sentProjBuf.Get(), sentProjTok2) ||
                    !reg->IsNativeBindingPairCurrent(
                        sentProjBuf.Get(), sentProjTok1, sentProjBuf.Get(), sentProjTok2) ||
                    !reg->IsNativeBindingPairCurrent(
                        sentProjBuf.Get(), sentProjTok1, sentTex.Get(), sentTexTok)) {
                    failures.fetch_add(1ull, std::memory_order_relaxed);
                }
                if (!reg->HasOverlappingBufferAlias(kSentBufVa + 64ull, 128ull, nullptr)) {
                    failures.fetch_add(1ull, std::memory_order_relaxed);
                }
                if ((localOps & 7ull) == 0ull) {
                    if (reg->ResolveBuffer(kSentBufVa, 4096ull, bufOut) != S_OK ||
                        bufOut.Get() != sentBuf.Get()) {
                        failures.fetch_add(1ull, std::memory_order_relaxed);
                    }
                    if (!reg->ResolveExactBaseGpuTarget(
                            kSentTexVa, D3D12_RESOURCE_DIMENSION_TEXTURE2D, 64u, 64u, 1u, 1u, resolved) ||
                        resolved.native.Get() != sentTex.Get()) {
                        failures.fetch_add(1ull, std::memory_order_relaxed);
                    }
                    aliases.clear();
                    if (FAILED(reg->CollectOverlappingBufferAliases(
                            kSentBufVa, 4096ull, nullptr, aliases)) || aliases.empty()) {
                        failures.fetch_add(1ull, std::memory_order_relaxed);
                    }
                }
                // Also hammer churning VAs (may hit or miss, must never crash/race).
                const UINT64 probeVa = 0x70000000ull + (static_cast<UINT64>((localOps + static_cast<uint64_t>(r)) & 31ull) << 20u);
                (void)reg->TryPeekAnyMetadata(probeVa, meta, D3D12_RESOURCE_DIMENSION_BUFFER);
                (void)reg->HasOverlappingBufferAlias(probeVa, 4096ull, nullptr);
                twins.clear();
                (void)reg->ResolveExactBasePlacedTwins(
                    probeVa, D3D12_RESOURCE_DIMENSION_TEXTURE2D, nullptr, twins);
                ++localOps;
            }
            readerOps.fetch_add(localOps, std::memory_order_relaxed);
        });
    }

    // Writer 0: buffer boundary churn + lazy->AttachNativeBindings + multi-binding ABA reuse.
    std::thread bufWriter([&]() noexcept {
        auto reuseBuf = detail::MockD3D12Resource::CreateBuffer(256ull * 1024ull);
        auto lazyProxy = detail::MockD3D12Resource::CreateBuffer(kSpan);
        auto lazyNative = detail::MockD3D12Resource::CreateBuffer(kSpan);
        if (!reuseBuf || !lazyProxy || !lazyNative) {
            failures.fetch_add(1ull, std::memory_order_relaxed);
            return;
        }
        const D3D12_RESOURCE_DESC lazyDesc = lazyNative->GetDesc();
        for (int i = 0; i < kWriterIters; ++i) {
            const UINT64 lowVa = 0x70000000ull + (static_cast<UINT64>(i & 7) << 16u);
            const UINT64 highVa = 0x71000000ull + (static_cast<UINT64>(i & 7) << 16u);
            auto a = reg->RegisterProjectedBuffer(lowVa, kSpan, reuseBuf.Get(), 0ull);
            auto b = reg->RegisterProjectedBuffer(highVa, kSpan, reuseBuf.Get(), kSpan);
            auto lazy = reg->RegisterLazy(
                0x70800000ull + (static_cast<UINT64>(i & 3) << 16u),
                kSpan, lazyProxy.Get(), lazyDesc);
            if (!a.Valid() || !b.Valid() || !lazy.Valid()) {
                failures.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                if (!reg->AttachNativeBindings(lazy, nullptr, lazyNative.Get(), &lazyDesc)) {
                    failures.fetch_add(1ull, std::memory_order_relaxed);
                }
            }
            a.Reset();
            b.Reset();
            lazy.Reset();
        }
    });

    // Writer 1: texture boundary churn (exact-base min/max rescan + interior buffer VAs).
    std::thread texWriter([&]() noexcept {
        auto reuseTex = detail::MockD3D12Resource::CreateTexture2D(64u, 64u);
        if (!reuseTex) {
            failures.fetch_add(1ull, std::memory_order_relaxed);
            return;
        }
        for (int i = 0; i < kWriterIters; ++i) {
            const UINT64 tLow = 0x70100000ull + (static_cast<UINT64>(i & 7) << 16u);
            const UINT64 tHigh = 0x71200000ull + (static_cast<UINT64>(i & 7) << 16u);
            auto r1 = reg->Register(tLow, kSpan, reuseTex.Get());
            auto r2 = reg->Register(tHigh, kSpan, reuseTex.Get());
            if (!r1.Valid() || !r2.Valid()) {
                failures.fetch_add(1ull, std::memory_order_relaxed);
            }
            r1.Reset();
            r2.Reset();
        }
    });

    bufWriter.join();
    texWriter.join();
    stop.store(true, std::memory_order_release);
    for (auto& t : readers) t.join();

    if (failures.load(std::memory_order_relaxed) != 0ull) {
        return CaseResult::Fail(
            "Concurrent P07 stress oracle recorded " +
            std::to_string(failures.load(std::memory_order_relaxed)) + " failures");
    }
    if (reg->MutationEpoch() <= startGlobal ||
        reg->BufferMutationEpoch() <= startBuf ||
        reg->TextureMutationEpoch() <= startTex ||
        (reg->MutationEpoch() & 1ull) != 0ull ||
        (reg->BufferMutationEpoch() & 1ull) != 0ull ||
        (reg->TextureMutationEpoch() & 1ull) != 0ull) {
        return CaseResult::Fail("Quiescent epoch invariants violated after concurrent stress");
    }
    return CaseResult::Pass(
        "P07 concurrent ABA/remap stress passed (" +
        std::to_string(readerOps.load(std::memory_order_relaxed)) + " reader ops, 0 failures)");
}

inline pc_compat::test_runner::CaseResult CheckH09TitleHeapClasses(pc_compat::d3d12_internal::ScarlettDevice& title)
{
    using Microsoft::WRL::ComPtr;
    using pc_compat::d3d12_internal::ScarlettDevice;
    using pc_compat::test_runner::CaseResult;
    using CreateHeap = HRESULT(STDMETHODCALLTYPE*)(ScarlettDevice*, const D3D12_HEAP_DESC*, REFIID, void**);
    using CreatePlaced = HRESULT(STDMETHODCALLTYPE*)(ScarlettDevice*, ID3D12Heap*, UINT64,
        const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
    const auto createHeap = std::bit_cast<CreateHeap>(title.vtable[0xE0 / sizeof(FARPROC)]);
    const auto placed = std::bit_cast<CreatePlaced>(title.vtable[0xE8 / sizeof(FARPROC)]);
    for (const bool buffer : {true, false}) {
        const auto kind = buffer ? PhysicalMemoryPool::Copies : PhysicalMemoryPool::Textures;
        const auto other = buffer ? PhysicalMemoryPool::Textures : PhysicalMemoryPool::Copies;
        const auto charged = [&](UINT64 bytes) {
            const auto snap = pc_compat::ScarlettVramBudgetTestAccess::SnapshotPhysicalAccount(*title.vramBudget);
            constexpr auto card = PhysicalMemoryPlace::Card;
            return snap.TotalBytes(card) == bytes && snap.TotalBytes(PhysicalMemoryPlace::Pc) == 0u &&
                   snap.PoolBytes(kind, card) == bytes && snap.PoolBytes(other, card) == 0u &&
                   snap.ConsumerBytes(PhysicalBackingConsumer::TitleBacking, card) == bytes;
        };
        D3D12_HEAP_DESC hd{};
        hd.SizeInBytes = 65536ull;
        hd.Properties = {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                         D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        hd.Flags = buffer ? D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS : D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = buffer ? D3D12_RESOURCE_DIMENSION_BUFFER : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = buffer ? 4096u : 4u;
        rd.Height = buffer ? 1u : 4u;
        rd.DepthOrArraySize = rd.MipLevels = 1u;
        rd.SampleDesc.Count = 1u;
        rd.Format = buffer ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R8G8B8A8_UNORM;
        rd.Layout = buffer ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR : D3D12_TEXTURE_LAYOUT_UNKNOWN;
        ComPtr<ID3D12Heap> heap;
        ComPtr<ID3D12Resource> child;
        if (FAILED(createHeap(&title, &hd, IID_PPV_ARGS(heap.GetAddressOf()))) || !charged(hd.SizeInBytes) ||
            FAILED(placed(&title, heap.Get(), 0u, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                          IID_PPV_ARGS(child.GetAddressOf()))) || !child || !charged(hd.SizeInBytes)) {
            return CaseResult::Fail(buffer ? "buffer-only parent not charged once as Copies"
                                           : "texture parent not charged once as Textures");
        }
        heap.Reset();
        if (!charged(hd.SizeInBytes)) return CaseResult::Fail("placed child lost parent charge");
        child.Reset();
        if (!charged(0u)) return CaseResult::Fail("final child release retained parent charge");
        std::printf("[H09] %s: parent=65536, +child=65536, parent-release=65536, final=0\n",
                    buffer ? "Copies" : "Textures");
    }
    return CaseResult::Pass();
}

inline pc_compat::test_runner::CaseResult RunH04cCommittedBufferFootprintOracle(ID3D12Device& device)
{
    using Microsoft::WRL::ComPtr;
    using pc_compat::d3d12_internal::GetScarlettDeviceVTable;
    using pc_compat::d3d12_internal::ResourceLifecycleState;
    using pc_compat::d3d12_internal::ScarlettDevice;
    using pc_compat::test_runner::CaseResult;

    ScarlettDevice title{};
    title.vtable = GetScarlettDeviceVTable();
    title.desktop = &device;
    title.vramBudget = std::make_shared<ScarlettVramBudget>();
    title.lifecycleState = std::make_shared<ResourceLifecycleState>();
    title.lifecycleState->vramBudget = title.vramBudget;

    using CreateCommitted = HRESULT(STDMETHODCALLTYPE*)(ScarlettDevice*, const D3D12_HEAP_PROPERTIES*,
        D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
        const D3D12_CLEAR_VALUE*, REFIID, void**);
    const auto committed = std::bit_cast<CreateCommitted>(title.vtable[0xD8 / sizeof(FARPROC)]);

    const auto bufferDesc = [](UINT64 width) {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = width;
        desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1u;
        desc.SampleDesc.Count = 1u;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        return desc;
    };
    const auto heapProps = [](D3D12_HEAP_TYPE type) {
        return D3D12_HEAP_PROPERTIES{type, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    };
    const auto totalsAre = [&](UINT64 card, UINT64 pc) {
        const auto snap = pc_compat::ScarlettVramBudgetTestAccess::SnapshotPhysicalAccount(*title.vramBudget);
        return snap.TotalBytes(PhysicalMemoryPlace::Card) == card &&
               snap.TotalBytes(PhysicalMemoryPlace::Pc) == pc;
    };
    const auto freeMemory = [](void* p) { VirtualFree(p, 0u, MEM_RELEASE); };
    const std::unique_ptr<void, decltype(freeMemory)> titleMemory(
        VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE), freeMemory);
    if (!titleMemory) return CaseResult::Blocked("H04c title buffer fixture unavailable");

    enum class Route { Standard, EagerUma, LazyUma };
    const struct {
        const char* name;
        Route route;
        D3D12_HEAP_TYPE type;
        UINT64 width;
        UINT64 allocated;
    } samples[]{
        {"standard DEFAULT", Route::Standard, D3D12_HEAP_TYPE_DEFAULT, 4096ull, 65536ull},
        {"standard UPLOAD", Route::Standard, D3D12_HEAP_TYPE_UPLOAD, 65537ull, 131072ull},
        {"eager UMA DEFAULT", Route::EagerUma, D3D12_HEAP_TYPE_DEFAULT, 65537ull, 131072ull},
        {"lazy UMA DEFAULT", Route::LazyUma, D3D12_HEAP_TYPE_DEFAULT, 4096ull, 65536ull},
    };
    for (const auto& sample : samples) {
        const auto fail = [&](const char* reason) {
            return CaseResult::Fail(std::string("H04c ") + sample.name + ": " + reason);
        };
        const bool lazy = sample.route == Route::LazyUma;
        const bool upload = sample.type == D3D12_HEAP_TYPE_UPLOAD;
        const auto props = heapProps(sample.type);
        auto desc = bufferDesc(sample.width);
        if (sample.width > 65536ull) desc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        if (lazy) desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS; // force committed backing, not in-place
        ComPtr<ID3D12Resource> proxy;
        const HRESULT hr = sample.route == Route::Standard
            ? committed(&title, &props, D3D12_HEAP_FLAG_NONE, &desc,
                        upload ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COMMON,
                        nullptr, IID_PPV_ARGS(proxy.GetAddressOf()))
            : ScarlettDevice::CreateUmaResource(&title, lazy ? titleMemory.get() : nullptr, &desc,
                        IID_PPV_ARGS(proxy.GetAddressOf()), "H04c", &props);
        auto* wrapped = ScarlettResource::TryFromResource(proxy.Get());
        if (FAILED(hr) || !wrapped) return fail("wrapped creation failed");
        const auto guestVa = reinterpret_cast<UINT64>(titleMemory.get());
        if (lazy && (ScarlettResource::UnwrapIfMaterialized(proxy.Get()) ||
                     wrapped->EstimatedBytes() != sample.width ||
                     proxy->GetGPUVirtualAddress() != guestVa || !totalsAre(0ull, 0ull))) {
            return fail("deferred allocation or original title VA changed before materialization");
        }
        ComPtr<ID3D12Resource> native(wrapped->EnsureNative());
        D3D12_HEAP_PROPERTIES actualHeap{};
        if (!native || FAILED(native->GetHeapProperties(&actualHeap, nullptr)) || actualHeap.Type != sample.type) {
            return fail("unexpected native backing heap");
        }
        const auto actual = native->GetDesc();
        const UINT64 allocation = device.GetResourceAllocationInfo(0u, 1u, &actual).SizeInBytes;
        if (allocation != sample.allocated || actual.Width != sample.width ||
            proxy->GetDesc().Width != sample.width ||
            proxy->GetGPUVirtualAddress() != (lazy ? guestVa : native->GetGPUVirtualAddress())) {
            return fail("native footprint or logical width/VA mismatch");
        }
        const auto place = upload ? PhysicalMemoryPlace::Pc : PhysicalMemoryPlace::Card;
        const auto pool = upload ? PhysicalMemoryPool::Upload : PhysicalMemoryPool::Copies;
        const auto isCharged = [&] {
            const auto snap = pc_compat::ScarlettVramBudgetTestAccess::SnapshotPhysicalAccount(*title.vramBudget);
            return totalsAre(upload ? 0ull : allocation, upload ? allocation : 0ull) &&
                   snap.PoolBytes(pool, place) == allocation &&
                   snap.ConsumerBytes(PhysicalBackingConsumer::TitleBacking, place) == allocation;
        };
        if (!isCharged()) return fail("physical account did not match the driver footprint");
        proxy.Reset();
        if (!isCharged()) return fail("charge dropped while native reference remained alive");
        native.Reset();
        if (!totalsAre(0ull, 0ull)) return fail("physical account did not release with native allocation");
        std::printf("[H04c] %s logical=%llu driver/account=%llu, native release zero\n",
                    sample.name, static_cast<unsigned long long>(sample.width),
                    static_cast<unsigned long long>(allocation));
    }

    return CheckH09TitleHeapClasses(title);
}

inline constexpr wchar_t kResidencyPriorityEnv[] = L"PC_COMPAT_D3D12_RESIDENCY_PRIORITY";
inline constexpr std::string_view kResidencyPriorityProbe = "--residency-priority-probe=";

// Child-process probe for one startup value (0 or 1) of
// PC_COMPAT_D3D12_RESIDENCY_PRIORITY. The test entry intercepts this argument
// before running the suite, so the first policy read in this process observes
// the environment supplied by RunSelfWithEnvironment. Returns a process exit
// code; distinct values identify the failed check.
inline int RunResidencyPriorityProbe(std::string_view mode)
{
    const bool enabled = mode == "1";
    if (!enabled && mode != "0") return 2;

    wchar_t value[4]{};
    ::SetLastError(ERROR_SUCCESS);
    const DWORD length = ::GetEnvironmentVariableW(kResidencyPriorityEnv, value, ARRAYSIZE(value));
    if (length != 1u || value[0] != (enabled ? L'1' : L'0')) return 3;

    pc_compat::ScarlettVramBudget budget;
    if (pc_compat::ScarlettVramBudgetTestAccess::IsResidencyPriorityActive(budget) != enabled) return 4;

    auto mockRes = detail::MockD3D12Resource::CreateBuffer(65536ull);
    if (!mockRes) return 5;
    // Disabled: early S_FALSE. Enabled: the downlevel mock provides no
    // ID3D12Device1, so the native path also returns graceful S_FALSE.
    if (budget.ApplyResidencyPriority(mockRes.Get(), pc_compat::ResourceBudgetClass::Required) != S_FALSE) {
        return 6;
    }
    auto counters = pc_compat::ScarlettVramBudgetTestAccess::SnapshotEventCounters(budget, false);
    if (counters.residencyPriorityApplied != 0ull || counters.residencyPriorityFailed != 0ull) return 7;

    // The startup value is latched on first read; a later environment change
    // in this process must not change the effective policy.
    if (!::SetEnvironmentVariableW(kResidencyPriorityEnv, enabled ? L"0" : L"1")) return 8;
    if (pc_compat::ScarlettVramBudgetTestAccess::IsResidencyPriorityActive(budget) != enabled) return 9;
    if (budget.ApplyResidencyPriority(mockRes.Get(), pc_compat::ResourceBudgetClass::Required) != S_FALSE) {
        return 10;
    }
    counters = pc_compat::ScarlettVramBudgetTestAccess::SnapshotEventCounters(budget, false);
    if (counters.residencyPriorityApplied != 0ull || counters.residencyPriorityFailed != 0ull) return 11;
    return 0;
}

// Oracle verifying M05/R08/P08 Unified Physical Heap Budget Manager contracts:
//   1. R08 per-consumer Card/Pc attribution across TagCommittedResource,
//      TagWholeHeap, TagSubHeap, TagStreamedSubHeap, TagPrimary* and exact
//      symmetric zeroing on COM release.
//   2. Zero double-count guard between PhysicalAllocationLeaseTag and
//      ScarlettBackingBudgetTag (byte charge skipped while retireFn still runs).
//   3. P08 WDDM tiered residency priority ordering, startup-latched env
//      kill-switch exercised at 0/1 in child processes, graceful S_FALSE on
//      downlevel/mock devices, and optional real-device check.
//   4. M05 over-target / over-budget duration tracking + telemetry summary tokens.
inline pc_compat::test_runner::CaseResult RunM05R08P08BudgetAttributionAndResidencyOracle(
    ID3D12Device* existingDevice = nullptr)
{
    using Microsoft::WRL::ComPtr;
    using pc_compat::PhysicalAllocationLeaseTag;
    using pc_compat::PhysicalBackingConsumer;
    using pc_compat::PhysicalMemoryPlace;
    using pc_compat::PhysicalMemoryPool;
    using pc_compat::ResidencyPriorityForClass;
    using pc_compat::ResidencyPriorityForPool;
    using pc_compat::ResourceBudgetClass;
    using pc_compat::ScarlettBackingBudgetTag;
    using pc_compat::ScarlettVramBudget;
    using pc_compat::test_runner::CaseResult;

    if (existingDevice != nullptr) {
        const auto footprint = RunH04cCommittedBufferFootprintOracle(*existingDevice);
        if (footprint.outcome != pc_compat::test_runner::CaseOutcome::Pass) return footprint;
    }

    // 1. P08 residency priority tier ordering (cast to UINT32 because D3D12_RESIDENCY_PRIORITY
    //    is a signed enum on MSVC where 0xA0010000 HIGH would otherwise compare negative).
    if (!(static_cast<UINT32>(ResidencyPriorityForClass(ResourceBudgetClass::Required)) >
          static_cast<UINT32>(ResidencyPriorityForClass(ResourceBudgetClass::TitleDemand)) &&
          static_cast<UINT32>(ResidencyPriorityForClass(ResourceBudgetClass::TitleDemand)) >
          static_cast<UINT32>(ResidencyPriorityForClass(ResourceBudgetClass::Placeable)) &&
          static_cast<UINT32>(ResidencyPriorityForClass(ResourceBudgetClass::Placeable)) >
          static_cast<UINT32>(ResidencyPriorityForClass(ResourceBudgetClass::Cache)))) {
        return CaseResult::Fail("ResidencyPriorityForClass ordering mismatch");
    }
    if (ResidencyPriorityForPool(PhysicalMemoryPool::AliasPool) != D3D12_RESIDENCY_PRIORITY_HIGH ||
        ResidencyPriorityForPool(PhysicalMemoryPool::Streamed) != D3D12_RESIDENCY_PRIORITY_NORMAL ||
        ResidencyPriorityForPool(PhysicalMemoryPool::Copies) != D3D12_RESIDENCY_PRIORITY_LOW) {
        return CaseResult::Fail("ResidencyPriorityForPool mapping mismatch");
    }

    auto budget = std::make_shared<ScarlettVramBudget>();
    struct SyntheticDxgiState {
        UINT64 localBudget = 8ull * ScarlettVramBudget::kGiB;
        UINT64 localUsage = 4ull * ScarlettVramBudget::kGiB;
        UINT64 nonLocalBudget = 8ull * ScarlettVramBudget::kGiB;
        UINT64 nonLocalUsage = 1ull * ScarlettVramBudget::kGiB;
    } dxgiState{};

    ScarlettVramBudget::AdapterMemoryConfig cfg{};
    cfg.isUma = false;
    cfg.dedicatedVideoMemoryBytes = 8ull * ScarlettVramBudget::kGiB;
    cfg.sharedSystemMemoryBytes = 8ull * ScarlettVramBudget::kGiB;
    cfg.memoryProvider.ctx = &dxgiState;
    cfg.memoryProvider.queryFn = +[](
        void* ctx, bool, ScarlettVramBudget::DxgiVideoMemorySample& out) noexcept -> bool {
        const auto* st = static_cast<const SyntheticDxgiState*>(ctx);
        out.localValid = true;
        out.localBudgetBytes = st->localBudget;
        out.localUsageBytes = st->localUsage;
        out.nonLocalValid = true;
        out.nonLocalBudgetBytes = st->nonLocalBudget;
        out.nonLocalUsageBytes = st->nonLocalUsage;
        return true;
    };
    budget->Initialize(cfg);

    // 2. R08 per-consumer attribution through production tags + symmetric COM release.
    const auto prevPrimary = ScarlettVramBudget::GetPrimaryInstance();
    ScarlettVramBudget::SetPrimaryInstance(budget);
    struct PrimaryRestorer {
        std::shared_ptr<ScarlettVramBudget> prev;
        ~PrimaryRestorer() noexcept { ScarlettVramBudget::SetPrimaryInstance(prev); }
    } restorePrimary{prevPrimary};

    constexpr UINT64 kWbfBytes = 256ull * 1024ull;
    constexpr UINT64 kStgBytes = 128ull * 1024ull;
    constexpr UINT64 kAliasBytes = 2ull * 1024ull * 1024ull;
    constexpr UINT64 kGeoBytes = 512ull * 1024ull;
    constexpr UINT64 kStrmBytes = 1024ull * 1024ull;
    constexpr UINT64 kHwRtBytes = 384ull * 1024ull;

    {
        auto wbfRes = detail::MockD3D12Resource::CreateBuffer(kWbfBytes, D3D12_HEAP_TYPE_DEFAULT);
        auto stgRes = detail::MockD3D12Resource::CreateBuffer(kStgBytes, D3D12_HEAP_TYPE_UPLOAD);
        auto hwrtRes = detail::MockD3D12Resource::CreateBuffer(kHwRtBytes, D3D12_HEAP_TYPE_DEFAULT);
        auto aliasHeap = detail::MockD3D12Heap::Create(kAliasBytes, D3D12_HEAP_TYPE_DEFAULT);
        auto geoHeap = detail::MockD3D12Heap::Create(kGeoBytes, D3D12_HEAP_TYPE_DEFAULT);
        auto strmHeap = detail::MockD3D12Heap::Create(kStrmBytes, D3D12_HEAP_TYPE_DEFAULT);
        if (!wbfRes || !stgRes || !hwrtRes || !aliasHeap || !geoHeap || !strmHeap) {
            return CaseResult::Fail("MockD3D12 object allocation OOM");
        }

        D3D12_HEAP_PROPERTIES defProps{};
        defProps.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_HEAP_PROPERTIES upProps{};
        upProps.Type = D3D12_HEAP_TYPE_UPLOAD;

        if (FAILED(budget->TagCommittedResource(
                nullptr, wbfRes.Get(), defProps, PhysicalMemoryPool::Bind,
                kWbfBytes, PhysicalBackingConsumer::WritableFamily)) ||
            FAILED(budget->TagCommittedResource(
                nullptr, stgRes.Get(), upProps, PhysicalMemoryPool::Upload,
                kStgBytes, PhysicalBackingConsumer::Staging)) ||
            FAILED(budget->TagWholeHeap(
                aliasHeap.Get(), PhysicalMemoryPool::AliasPool, PhysicalBackingConsumer::AliasPool)) ||
            FAILED(budget->TagSubHeap(
                geoHeap.Get(), PhysicalMemoryPlace::Card, kGeoBytes,
                PhysicalBackingConsumer::SparseGeometry)) ||
            FAILED(budget->TagStreamedSubHeap(
                strmHeap.Get(), kStrmBytes, PhysicalBackingConsumer::StreamedTexture)) ||
            FAILED(budget->TagCommittedResource(
                nullptr, hwrtRes.Get(), defProps, PhysicalMemoryPool::RayTracing,
                kHwRtBytes, PhysicalBackingConsumer::HwRt))) {
            return CaseResult::Fail("R08 Tag* attribution call failed");
        }

        const auto snap = pc_compat::ScarlettVramBudgetTestAccess::SnapshotPhysicalAccount(*budget);
        if (snap.ConsumerBytes(PhysicalBackingConsumer::WritableFamily, PhysicalMemoryPlace::Card) != kWbfBytes ||
            snap.ConsumerBytes(PhysicalBackingConsumer::Staging, PhysicalMemoryPlace::Pc) != kStgBytes ||
            snap.ConsumerBytes(PhysicalBackingConsumer::AliasPool, PhysicalMemoryPlace::Card) != kAliasBytes ||
            snap.ConsumerBytes(PhysicalBackingConsumer::SparseGeometry, PhysicalMemoryPlace::Card) != kGeoBytes ||
            snap.ConsumerBytes(PhysicalBackingConsumer::StreamedTexture, PhysicalMemoryPlace::Card) != kStrmBytes ||
            snap.ConsumerBytes(PhysicalBackingConsumer::HwRt, PhysicalMemoryPlace::Card) != kHwRtBytes) {
            return CaseResult::Fail("R08 per-consumer byte snapshot mismatch");
        }
        const UINT64 expectedCard = kWbfBytes + kAliasBytes + kGeoBytes + kStrmBytes + kHwRtBytes;
        if (snap.TotalBytes(PhysicalMemoryPlace::Card) != expectedCard ||
            snap.TotalBytes(PhysicalMemoryPlace::Pc) != kStgBytes) {
            return CaseResult::Fail("R08 total Card/Pc physical bytes mismatch");
        }

        const std::string summary = budget->FormatTelemetrySummary(false);
        if (summary.find(" own(") == std::string::npos ||
            summary.find("wbf=") == std::string::npos ||
            summary.find("alias=") == std::string::npos ||
            summary.find("sparse=") == std::string::npos ||
            summary.find("tex=") == std::string::npos ||
            summary.find("hwrt=") == std::string::npos ||
            summary.find("stg=") == std::string::npos) {
            return CaseResult::Fail("FormatTelemetrySummary missing R08 own(...) consumer tokens");
        }
    }

    // All mock objects went out of scope: every pool and consumer counter must return to 0.
    {
        const auto afterRelease = pc_compat::ScarlettVramBudgetTestAccess::SnapshotPhysicalAccount(*budget);
        if (afterRelease.TotalBytes(PhysicalMemoryPlace::Card) != 0ull ||
            afterRelease.TotalBytes(PhysicalMemoryPlace::Pc) != 0ull ||
            afterRelease.ConsumerBytes(PhysicalBackingConsumer::WritableFamily, PhysicalMemoryPlace::Card) != 0ull ||
            afterRelease.ConsumerBytes(PhysicalBackingConsumer::AliasPool, PhysicalMemoryPlace::Card) != 0ull ||
            afterRelease.ConsumerBytes(PhysicalBackingConsumer::HwRt, PhysicalMemoryPlace::Card) != 0ull ||
            afterRelease.ConsumerBytes(PhysicalBackingConsumer::Staging, PhysicalMemoryPlace::Pc) != 0ull) {
            return CaseResult::Fail("R08 lease counters did not return to 0 after COM release");
        }
    }

    // 3. Zero double-count guard: PhysicalAllocationLeaseTag + ScarlettBackingBudgetTag.
    {
        constexpr UINT64 kDualBytes = 256ull * 1024ull;
        auto retireCount = std::make_shared<std::atomic<uint32_t>>(0u);
        const auto retireFn = +[](void* ctx, ID3D12Resource*) noexcept {
            if (ctx) static_cast<std::atomic<uint32_t>*>(ctx)->fetch_add(1u, std::memory_order_relaxed);
        };
        {
            auto dualRes = detail::MockD3D12Resource::CreateBuffer(kDualBytes, D3D12_HEAP_TYPE_DEFAULT);
            if (!dualRes) return CaseResult::Fail("Mock dualRes OOM");
            D3D12_HEAP_PROPERTIES defProps{};
            defProps.Type = D3D12_HEAP_TYPE_DEFAULT;
            if (FAILED(budget->TagCommittedResource(
                    nullptr, dualRes.Get(), defProps, PhysicalMemoryPool::Textures,
                    kDualBytes, PhysicalBackingConsumer::TitleBacking)) ||
                !PhysicalAllocationLeaseTag::HasLeaseTag(dualRes.Get())) {
                return CaseResult::Fail("PhysicalAllocationLeaseTag::HasLeaseTag failed");
            }
            if (FAILED(ScarlettBackingBudgetTag::AttachResource(
                    dualRes.Get(), budget, kDualBytes, true, retireCount, retireFn))) {
                return CaseResult::Fail("ScarlettBackingBudgetTag::AttachResource on pre-tagged resource failed");
            }
            const auto snap = pc_compat::ScarlettVramBudgetTestAccess::SnapshotPhysicalAccount(*budget);
            if (snap.TotalBytes(PhysicalMemoryPlace::Card) != kDualBytes ||
                snap.ConsumerBytes(PhysicalBackingConsumer::TitleBacking, PhysicalMemoryPlace::Card) != kDualBytes) {
                return CaseResult::Fail("Double-count detected when both lease tag and backing tag attached");
            }
        }
        if (retireCount->load(std::memory_order_relaxed) != 1u ||
            pc_compat::ScarlettVramBudgetTestAccess::SnapshotPhysicalAccount(*budget).TotalBytes(PhysicalMemoryPlace::Card) != 0ull ||
            pc_compat::ScarlettVramBudgetTestAccess::SnapshotPhysicalAccount(*budget).ConsumerBytes(
                PhysicalBackingConsumer::TitleBacking, PhysicalMemoryPlace::Card) != 0ull) {
            return CaseResult::Fail("Retire callback or zeroing failed on dual-tagged resource release");
        }

        // Untagged resource attached solely via ScarlettBackingBudgetTag MUST still charge once.
        {
            auto legacyRes = detail::MockD3D12Resource::CreateBuffer(kDualBytes, D3D12_HEAP_TYPE_DEFAULT);
            if (!legacyRes) return CaseResult::Fail("Mock legacyRes OOM");
            if (FAILED(ScarlettBackingBudgetTag::AttachResource(
                    legacyRes.Get(), budget, kDualBytes, true, retireCount, retireFn))) {
                return CaseResult::Fail("ScarlettBackingBudgetTag::AttachResource on untagged resource failed");
            }
            const auto snap = pc_compat::ScarlettVramBudgetTestAccess::SnapshotPhysicalAccount(*budget);
            if (snap.TotalBytes(PhysicalMemoryPlace::Card) != kDualBytes ||
                snap.ConsumerBytes(PhysicalBackingConsumer::TitleBacking, PhysicalMemoryPlace::Card) != kDualBytes) {
                return CaseResult::Fail("Untagged ScarlettBackingBudgetTag failed to charge TitleBacking");
            }
        }
        if (retireCount->load(std::memory_order_relaxed) != 2u ||
            pc_compat::ScarlettVramBudgetTestAccess::SnapshotPhysicalAccount(*budget).TotalBytes(PhysicalMemoryPlace::Card) != 0ull) {
            return CaseResult::Fail("Untagged ScarlettBackingBudgetTag failed to release cleanly");
        }
    }

    // 4. P08 residency priority kill-switch + downlevel mock + optional real GPU device.
    {
        auto mockRes = detail::MockD3D12Resource::CreateBuffer(65536ull);
        if (!mockRes) return CaseResult::Fail("Mock residency resource OOM");

        // Startup states 0 and 1 are exercised in fresh child processes; the
        // parent process only validates the state latched at its own startup.
        const struct {
            const wchar_t* startupValue;
            const char* mode;
        } startupModes[] = {{L"0", "0"}, {L"1", "1"}};
        for (const auto& startupMode : startupModes) {
            const std::wstring probe = pc_compat::test_runner::Utf8ToWide(kResidencyPriorityProbe) +
                pc_compat::test_runner::Utf8ToWide(startupMode.mode);
            if (!pc_compat::test_fixtures::RunSelfWithEnvironment(
                    kResidencyPriorityEnv, startupMode.startupValue, probe, 15000u)) {
                return CaseResult::Fail("Residency priority startup 0/1 child probe failed");
            }
        }
        const bool residencyActive = pc_compat::ScarlettVramBudgetTestAccess::IsResidencyPriorityActive(*budget);
        if (budget->ApplyResidencyPriority(mockRes.Get(), ResourceBudgetClass::Required) != S_FALSE) {
            return CaseResult::Fail(residencyActive
                ? "Downlevel mock resource did not gracefully return S_FALSE"
                : "Residency priority disabled did not return S_FALSE");
        }
        const auto evMock = pc_compat::ScarlettVramBudgetTestAccess::SnapshotEventCounters(*budget, false);
        if (evMock.residencyPriorityApplied != 0ull || evMock.residencyPriorityFailed != 0ull) {
            return CaseResult::Fail("Graceful S_FALSE path unexpectedly bumped residency counters");
        }

        // Expected values are fixed independently of the production selector.
        const struct {
            D3D12_RESOURCE_FLAGS flags;
            DXGI_FORMAT format;
            std::optional<D3D12_RESIDENCY_PRIORITY> expected;
        } textures[] = {
            {D3D12_RESOURCE_FLAG_NONE, DXGI_FORMAT_R8G8B8A8_UNORM, std::nullopt},
            {D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, DXGI_FORMAT_R8G8B8A8_UNORM,
                static_cast<D3D12_RESIDENCY_PRIORITY>(0x90000000u)},
            {D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESIDENCY_PRIORITY_HIGH},
            {D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE,
                DXGI_FORMAT_D32_FLOAT, D3D12_RESIDENCY_PRIORITY_HIGH},
        };
        for (const auto& sample : textures) {
            if (pc_compat::physical_budget::ResidencyPriorityForCommittedTitleTexture(sample.flags) != sample.expected) {
                return CaseResult::Fail("P08 committed title texture priority selector mismatch");
            }
        }

        if (existingDevice != nullptr) {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            hp.CreationNodeMask = hp.VisibleNodeMask = 1u;

            // Production tag path: four tiny legal committed textures, no queue or pressure
            // manipulation. The policy selects the argument and the device counts success;
            // D3D12 does not expose a getter for the effective WDDM priority.
            Microsoft::WRL::ComPtr<ID3D12Device1> priorityDevice;
            if (SUCCEEDED(existingDevice->QueryInterface(IID_PPV_ARGS(priorityDevice.GetAddressOf())))) {
                for (const auto& sample : textures) {
                    D3D12_RESOURCE_DESC desc{};
                    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                    desc.Width = desc.Height = 8u;
                    desc.DepthOrArraySize = desc.MipLevels = 1u;
                    desc.Format = sample.format;
                    desc.SampleDesc.Count = 1u;
                    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                    desc.Flags = sample.flags;
                    Microsoft::WRL::ComPtr<ID3D12Resource> texture;
                    if (FAILED(existingDevice->CreateCommittedResource(
                            &hp, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
                            nullptr, IID_PPV_ARGS(texture.GetAddressOf()))) || !texture) {
                        return CaseResult::Fail("P08 committed title texture creation failed");
                    }
                    const UINT64 bytes = existingDevice->GetResourceAllocationInfo(0u, 1u, &desc).SizeInBytes;
                    const auto before = pc_compat::ScarlettVramBudgetTestAccess::SnapshotEventCounters(*budget, false);
                    if (bytes == 0ull || bytes == UINT64_MAX || FAILED(budget->TagCommittedResource(
                            priorityDevice.Get(), texture.Get(), hp, PhysicalMemoryPool::Textures,
                            bytes, PhysicalBackingConsumer::TitleBacking))) {
                        return CaseResult::Fail("P08 committed title texture accounting tag failed");
                    }
                    const auto after = pc_compat::ScarlettVramBudgetTestAccess::SnapshotEventCounters(*budget, false);
                    if (after.residencyPriorityFailed != before.residencyPriorityFailed ||
                        after.residencyPriorityApplied != before.residencyPriorityApplied +
                            (residencyActive && sample.expected.has_value() ? 1ull : 0ull)) {
                        return CaseResult::Fail("P08 committed title texture priority call mismatch");
                    }
                    const auto snap = pc_compat::ScarlettVramBudgetTestAccess::SnapshotPhysicalAccount(*budget);
                    if (snap.PoolBytes(PhysicalMemoryPool::Textures, PhysicalMemoryPlace::Card) != bytes ||
                        snap.ConsumerBytes(PhysicalBackingConsumer::TitleBacking, PhysicalMemoryPlace::Card) != bytes ||
                        snap.ComputeCardClassBreakdown(0ull).requiredBytes != bytes) {
                        return CaseResult::Fail("P08 residency policy changed Required texture accounting");
                    }
                    texture.Reset();
                    if (pc_compat::ScarlettVramBudgetTestAccess::SnapshotPhysicalAccount(*budget).TotalBytes(PhysicalMemoryPlace::Card) != 0ull) {
                        return CaseResult::Fail("P08 committed title texture lease did not release");
                    }
                    if (residencyActive && sample.expected) {
                        std::printf("[P08] committed texture flags=0x%X priority=%08X accepted, Required\n",
                            static_cast<unsigned>(sample.flags), static_cast<unsigned>(*sample.expected));
                    } else {
                        std::puts("[P08] committed texture left at default priority, Required");
                    }
                }
            }
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = 65536ull;
            bd.Height = 1u;
            bd.DepthOrArraySize = 1u;
            bd.MipLevels = 1u;
            bd.Format = DXGI_FORMAT_UNKNOWN;
            bd.SampleDesc.Count = 1u;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            ComPtr<ID3D12Resource> realBuf;
            if (SUCCEEDED(existingDevice->CreateCommittedResource(
                    &hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON,
                    nullptr, IID_PPV_ARGS(realBuf.GetAddressOf()))) && realBuf) {
                const HRESULT priHr = budget->ApplyResidencyPriority(
                    existingDevice, realBuf.Get(), ResourceBudgetClass::Required);
                if (!residencyActive && priHr != S_FALSE) {
                    return CaseResult::Fail("Disabled real-device ApplyResidencyPriority did not return S_FALSE");
                }
                if (FAILED(priHr)) {
                    return CaseResult::Fail("Real-device ApplyResidencyPriority(Required) failed");
                }
                const auto evReal = pc_compat::ScarlettVramBudgetTestAccess::SnapshotEventCounters(*budget, false);
                if (priHr == S_OK && evReal.residencyPriorityApplied < 1ull) {
                    return CaseResult::Fail("Real-device residencyPriorityApplied did not increment");
                }
            }
        }
    }

    // 5. M05 over-target / over-budget duration tracking + telemetry formatting.
    {
        // Target for 8 GiB budget is 8 GiB - max(512 MiB, 256 MiB) = 7.5 GiB.
        // Initial poll inside Initialize() was at 4 GiB (under target).
        const auto ev0 = pc_compat::ScarlettVramBudgetTestAccess::SnapshotEventCounters(*budget, false);
        if (ev0.looksOverTarget != 0ull || ev0.looksOverBudget != 0ull ||
            ev0.overTargetMs != 0ull || ev0.overBudgetMs != 0ull) {
            return CaseResult::Fail("Under-target initial poll unexpectedly recorded over-target/budget");
        }

        // Poll 2: transition into over-target (7.7 GiB > 7.5 GiB, < 8 GiB).
        dxgiState.localUsage = (77ull * ScarlettVramBudget::kGiB) / 10ull;
        budget->RefreshMemoryInfo(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(40));

        // Poll 3: transition into over-budget (8.2 GiB > 8 GiB); prior interval held over-target.
        dxgiState.localUsage = (82ull * ScarlettVramBudget::kGiB) / 10ull;
        budget->RefreshMemoryInfo(true);
        const auto evMid = pc_compat::ScarlettVramBudgetTestAccess::SnapshotEventCounters(*budget, false);
        if (evMid.looksOverTarget < 2ull || evMid.looksOverBudget < 1ull ||
            evMid.overTargetMs == 0ull || evMid.overBudgetMs != 0ull) {
            return CaseResult::Fail("Over-target hold interval tracking mismatch");
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        // Poll 4: return under target; prior interval held both over-target and over-budget.
        dxgiState.localUsage = 4ull * ScarlettVramBudget::kGiB;
        budget->RefreshMemoryInfo(true);
        const auto evEnd = pc_compat::ScarlettVramBudgetTestAccess::SnapshotEventCounters(*budget, false);
        if (evEnd.overBudgetMs == 0ull || evEnd.overTargetMs <= evMid.overTargetMs) {
            return CaseResult::Fail("Over-budget hold interval tracking mismatch");
        }
        const std::string summary = budget->FormatTelemetrySummary(false);
        if (summary.find(" overMs=") == std::string::npos ||
            summary.find(" overBdg=") == std::string::npos) {
            return CaseResult::Fail("FormatTelemetrySummary missing overMs/overBdg telemetry tokens");
        }
    }

    return CaseResult::Pass("M05/R08/P08 attribution, zero-double-count guard, residency priority, and over-target telemetry verified");
}

} // namespace pc_compat::tests::memory
