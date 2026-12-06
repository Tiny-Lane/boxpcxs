#pragma once

#include "../scarlett_command_submission.h"
#include "../scarlett_descriptor_bridge.h"
#include "../scarlett_present_capture.h"
#include "../scarlett_sha256.h"
#include "../view_reconcile/uav.h"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <new>

namespace pc_compat::terrain_pack_capture {

using Microsoft::WRL::ComPtr;
using Lease = ScarlettDescriptorBridge::DynamicTableLease;

inline constexpr UINT64 kShader = 0xda6bbde223cedb00ull;
inline constexpr UINT kRawBase = 500000u;
inline constexpr UINT kMaxLanes = 4096u;
inline constexpr UINT kRecordBytes = 80u;
inline constexpr UINT kObserve = 1u << 31u;
inline constexpr GUID kPipelineGuid{0xf26ef701, 0x62d7, 0x4a8d, {0x91, 0x6f, 0x24, 0x35, 0x65, 0x6d, 0x6a, 0x01}};
inline constexpr GUID kPendingGuid{0xf26ef702, 0x62d7, 0x4a8d, {0x91, 0x6f, 0x24, 0x35, 0x65, 0x6d, 0x6a, 0x01}};
inline constexpr GUID kProgramStatusGuid{0xf26ef703, 0x62d7, 0x4a8d, {0x91, 0x6f, 0x24, 0x35, 0x65, 0x6d, 0x6a, 0x01}};

inline const wchar_t* Directory() noexcept
{
    struct Settings {
        std::array<wchar_t, 512u> folder{};
        bool enabled = false;
    };
    static const auto settings = [] {
        Settings out{};
        wchar_t option[2]{};
        if (GetEnvironmentVariableW(L"PC_COMPAT_D3D12_TERRAIN_PACK_PROBE", option, 2u) != 1u ||
            option[0] != L'1') return out;
        const DWORD n = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_INDIRECT_MESH_PROBE_GPU_DIR",
            out.folder.data(), static_cast<DWORD>(out.folder.size()));
        out.enabled = n != 0u && n < out.folder.size();
        return out;
    }();
    return settings.enabled ? settings.folder.data() : nullptr;
}

inline bool IsShader(const uint8_t* sha) noexcept
{
    UINT64 prefix = 0ull;
    std::memcpy(&prefix, sha, sizeof(prefix));
    return prefix == kShader;
}

inline UINT TargetFor(ScarlettCaptureFrame frame) noexcept
{
    if (!frame.scene || !Directory() || !ScarlettGbufferCapture::IsEnabled()) return 0u;
    // Producer lists may be recorded while earlier presents are still in
    // flight. Keep four scene ordinals ahead of each selected consumer frame.
    for (UINT delta = 0u; delta <= 4u; ++delta) {
        if (ScarlettGbufferCapture::IsTarget3dFrame(frame.scene + delta)) return frame.scene + delta;
    }
    return 0u;
}

inline bool HasHash(const D3D12_SHADER_BYTECODE& code, const char* expected) noexcept
{
    if (!code.pShaderBytecode || !code.BytecodeLength) return false;
    const auto hash = ComputeSha256Array(code.pShaderBytecode, code.BytecodeLength);
    constexpr char digits[] = "0123456789abcdef";
    for (size_t i = 0u; i < hash.size(); ++i) {
        if (digits[hash[i] >> 4u] != expected[i * 2u] || digits[hash[i] & 15u] != expected[i * 2u + 1u]) {
            return false;
        }
    }
    return true;
}

inline const std::vector<uint8_t>& DiagnosticBlob() noexcept
{
    static const auto blob = []() noexcept -> std::vector<uint8_t> {
        try {
            constexpr size_t size = 5064u;
            std::ifstream input(std::filesystem::path(Directory()) /
                L"da6bbde223cedb00-terrain-pack-diagnostic.dxil", std::ios::binary | std::ios::ate);
            if (!input || input.tellg() != static_cast<std::streamoff>(size)) return {};
            std::vector<uint8_t> bytes(size);
            input.seekg(0);
            if (!input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size)) ||
                !HasHash({bytes.data(), size}, "87ce4c6a8799130de7f8fedfd389e8a85c4c13a46b820e1e35539f5d7ccc3423")) {
                return {};
            }
            return bytes;
        } catch (...) {
            return {};
        }
    }();
    return blob;
}

inline void PrepareSibling(const uint8_t* sourceSha, const D3D12_COMPUTE_PIPELINE_STATE_DESC& original,
                           ID3D12PipelineState& pipeline) noexcept
{
    if (!IsShader(sourceSha) || !Directory()) return;
    // Both the warm load and cold compile have original bytecode available.
    // The sibling never enters library keys, save paths, or the compute registry.
    const HRESULT status = [&]() noexcept -> HRESULT {
        if (!HasHash(original.CS, "cea11b86b3e3cbb460ca71ae1ebb77f2d7ed81000f72e6f40ab4cbaadfdb1188")) {
            return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        }
        const auto& shader = DiagnosticBlob();
        if (shader.empty()) return HRESULT_FROM_WIN32(ERROR_FILE_INVALID);
        ComPtr<ID3D12Device> device;
        ComPtr<ID3D12PipelineState> sibling;
        auto desc = original;
        desc.CS = {shader.data(), shader.size()};
        desc.CachedPSO = {};
        HRESULT hr = pipeline.GetDevice(IID_PPV_ARGS(device.GetAddressOf()));
        if (FAILED(hr)) return hr;
        hr = device->CreateComputePipelineState(&desc, IID_PPV_ARGS(sibling.GetAddressOf()));
        return FAILED(hr) ? hr : pipeline.SetPrivateDataInterface(kPipelineGuid, sibling.Get());
    }();
    (void)pipeline.SetPrivateData(kProgramStatusGuid, sizeof(status), &status);
    Trace("[pc_compat][terrain-pack] pso state=%s shader=%016llx hr=0x%08lx",
        SUCCEEDED(status) ? "ready" : "failed", kShader, static_cast<unsigned long>(status));
}

inline HRESULT ReadProgramStatus(ID3D12PipelineState& original) noexcept
{
    HRESULT status = E_NOTIMPL;
    UINT bytes = sizeof(status);
    if (FAILED(original.GetPrivateData(kProgramStatusGuid, &bytes, &status)) || bytes != sizeof(status)) {
        return E_NOTIMPL;
    }
    return status;
}

template <typename T>
inline ComPtr<T> ReadInterface(ID3D12Object& object, REFGUID key) noexcept
{
    ComPtr<T> value;
    UINT bytes = sizeof(void*);
    if (FAILED(object.GetPrivateData(key, &bytes, value.GetAddressOf()))) value.Reset();
    return value;
}

struct View {
    ComPtr<ID3D12Resource> resource;
    UINT64 begin = 0ull;
    UINT64 end = 0ull;
    UINT64 firstElement = 0ull;
    UINT elements = 0u;
    UINT stride = 0u;
    UINT structureStride = 0u;
    UINT flags = 0u;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT heapIndex = UINT_MAX;
    const char* kind = "unresolved";
};

inline void ResolveView(View& view, ID3D12Resource* resource, UINT64 firstElement, UINT elements,
                        UINT structureStride, DXGI_FORMAT format, UINT flags, const char* kind) noexcept
{
    // Keep the published descriptor even when the diagnostic cannot prove
    // its byte bounds. Shader typing alone does not identify the native view.
    static_assert(static_cast<UINT>(D3D12_BUFFER_UAV_FLAG_RAW) == static_cast<UINT>(D3D12_BUFFER_SRV_FLAG_RAW));
    view.resource = resource;
    view.firstElement = firstElement;
    view.elements = elements;
    view.structureStride = structureStride;
    view.flags = flags;
    view.format = format;
    const UINT stride = (flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0u ? sizeof(UINT) :
        structureStride != 0u ? structureStride : GetUncompressedDxgiFormatBytes(format);
    if (!resource || !elements || !stride) return;
    const auto desc = resource->GetDesc();
    const UINT64 bytes = UINT64{elements} * stride;
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || firstElement > desc.Width / stride) return;
    const UINT64 begin = firstElement * stride;
    if (bytes > desc.Width - begin) return;
    view.begin = begin;
    view.end = begin + bytes;
    view.stride = stride;
    view.kind = kind;
}

struct Edge {
    ComPtr<ID3D12Resource> source;
    ComPtr<ID3D12Resource> destination;
    UINT64 sourceOffset = 0ull;
    UINT64 destinationOffset = 0ull;
    UINT64 bytes = 0ull;
    const char* kind = nullptr;
};

class Probe final : public IUnknown {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid != __uuidof(IUnknown)) return E_NOINTERFACE;
        *out = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG count = --references;
        if (!count) delete this;
        return count;
    }

    ComPtr<Probe> previous;
    ComPtr<ID3D12Resource> readback;
    std::array<View, 3u> views{};
    std::vector<Edge> edges;
    ScarlettCaptureFrame frame{};
    UINT target = 0u;
    UINT64 generation = 0ull;
    UINT64 op = 0ull;
    UINT groups = 0u;
    UINT active = 0u;
    UINT lanes = 0u;
    UINT64 nativeTable = 0ull;
    UINT64 titleTable = 0ull;
    std::array<UINT, 3u> cb{};
    bool edgeAllocationFailed = false;
    unsigned chainLength = 0u;
    std::atomic<bool> replayed{false};

    void CaptureViews(const Lease* lease, UINT boundTable, UINT bounds) noexcept
    {
        views[0].heapIndex = (std::min)(cb[0] >> 5u, kRawBase - 1u);
        views[1].heapIndex = (std::min)((cb[0] + 32u) >> 5u, kRawBase - 1u);
        views[2].heapIndex = kRawBase + (std::min)((cb[0] + 64u) >> 5u, kRawBase - 1u);
        // Direct mutable tables have no immutable typed/UAV proof. Keep their
        // GPU observations, and emit unresolved range identities.
        if (!lease || bounds < 3u ||
            lease->BaseIndex() != boundTable || (cb[0] & 31u) != 0u ||
            views[0].heapIndex != boundTable || views[1].heapIndex != boundTable + 1u ||
            views[2].heapIndex != kRawBase + boundTable + 2u) return;
        if (const auto* srv = lease->PublishedTypedSrvZero(); srv && srv->desc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
            const auto& desc = srv->desc;
            ResolveView(views[0], srv->resource, desc.Buffer.FirstElement, desc.Buffer.NumElements,
                desc.Buffer.StructureByteStride, desc.Format, desc.Buffer.Flags, "typed-srv");
        }
        if (!lease->HasPublishedUavBindings()) return;
        for (const auto& b : lease->PublishedUavBindings()) {
            if (b.desc.ViewDimension != D3D12_UAV_DIMENSION_BUFFER) continue;
            if (b.slot == 1u) {
                ResolveView(views[1], b.resource, b.desc.Buffer.FirstElement, b.desc.Buffer.NumElements,
                    b.desc.Buffer.StructureByteStride, b.desc.Format, b.desc.Buffer.Flags, "typed");
            }
            if (b.slot != 2u) continue;
            D3D12_UNORDERED_ACCESS_VIEW_DESC raw{};
            UINT64 start = 0ull, bytes = 0ull;
            bool needsShadow = false;
            if (!TryBuildRawTwinBufferUavDesc(b.desc, raw, start, bytes, needsShadow)) continue;
            for (const auto& shadow : lease->UavShadows()) {
                if (shadow.rawTwin && !shadow.readOnly && shadow.leaseRelativeSlot == 2u &&
                    shadow.sourceNativeResource.Get() == b.resource && shadow.srcByteOffset == start &&
                    shadow.copyByteSize == bytes) {
                    ResolveView(views[2], shadow.shadowResource.Get(), raw.Buffer.FirstElement, raw.Buffer.NumElements,
                        raw.Buffer.StructureByteStride, raw.Format, raw.Buffer.Flags, "raw-shadow");
                    break;
                }
            }
            // The tail-only direct override skips the shadow and keeps only
            // whole dwords exactly as the bridge's normal raw range builder.
            if (!views[2].resource && (!needsShadow || lease->RawUavTailUsesDirectBacking(2u))) {
                const auto direct = MakeOffsetZeroRawUavDesc(bytes);
                ResolveView(views[2], b.resource, start / 4u, direct.Buffer.NumElements,
                    direct.Buffer.StructureByteStride, direct.Format, direct.Buffer.Flags, "raw-direct");
            }
        }
    }

    void NoteCopy(ID3D12Resource* source, UINT64 sourceOffset, ID3D12Resource* destination,
                  UINT64 destinationOffset, UINT64 bytes, const char* kind) noexcept
    {
        if (!source || !destination || !bytes || edgeAllocationFailed) return;
        const bool related = source == views[1].resource.Get() || source == views[2].resource.Get() ||
            std::any_of(edges.begin(), edges.end(), [source](const Edge& edge) { return edge.destination.Get() == source; });
        if (!related) return;
        try {
            edges.push_back({ComPtr<ID3D12Resource>(source), ComPtr<ID3D12Resource>(destination),
                sourceOffset, destinationOffset, bytes, kind});
        } catch (...) {
            edgeAllocationFailed = true;
        }
    }

private:
    std::atomic<ULONG> references{1u};
};

inline HRESULT MakeBuffer(ID3D12Device& device, D3D12_HEAP_TYPE heapType, UINT64 bytes,
                          ComPtr<ID3D12Resource>& out) noexcept
{
    const D3D12_HEAP_PROPERTIES heap{heapType, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1u;
    desc.DepthOrArraySize = 1u;
    desc.MipLevels = 1u;
    desc.SampleDesc.Count = 1u;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const bool gpu = heapType == D3D12_HEAP_TYPE_DEFAULT;
    desc.Flags = gpu ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    return device.CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        gpu ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, IID_PPV_ARGS(out.GetAddressOf()));
}

struct DispatchContext {
    ID3D12GraphicsCommandList& list;
    ID3D12PipelineState& original;
    ID3D12DescriptorHeap& heap;
    const ScarlettDescriptorBridge& bridge;
    const Lease* tableLease;
    ScarlettCaptureFrame frame;
    UINT target;
    UINT64 generation;
    UINT64 op;
    UINT rootParam;
    std::span<const UINT> cb;
    UINT groups;
    UINT tableIndex;
    UINT tableBounds;
    UINT64 titleTable;
};

template <typename Retain>
inline ComPtr<Probe> Record(const DispatchContext& c, Retain&& retain) noexcept
{
    auto fail = [&](const char* reason, HRESULT hr) noexcept -> ComPtr<Probe> {
        present_capture_detail::WriteCaptureEvent(ScarlettGbufferCapture::OutputDir(), c.target,
            "terrain-pack-gpu list=%p recording=%llu op=%llu recorded-scene=%u recorded-present=%llu "
            "state=%s hr=0x%08lx", static_cast<void*>(&c.list), c.generation, c.op, c.frame.scene, c.frame.present,
            reason, static_cast<unsigned long>(hr));
        return {};
    };
    if (c.cb.size() != 8u || !c.groups || c.rootParam == UINT_MAX) return fail("unsupported-dispatch", E_INVALIDARG);
    if (!c.cb[5]) return fail("zero-active", S_FALSE);
    auto sibling = ReadInterface<ID3D12PipelineState>(c.original, kPipelineGuid);
    if (!sibling) return fail("no-verified-sibling", ReadProgramStatus(c.original));

    auto previous = ReadInterface<Probe>(c.list, kPendingGuid);
    if (previous && previous->generation != c.generation) previous.Reset();
    if (previous && previous->chainLength >= 32u) return fail("recording-cap", E_OUTOFMEMORY);
    ComPtr<Probe> probe;
    probe.Attach(new (std::nothrow) Probe);
    if (!probe) return fail("state-allocation", E_OUTOFMEMORY);
    probe->chainLength = previous ? previous->chainLength + 1u : 1u;
    probe->previous = std::move(previous);
    probe->frame = c.frame;
    probe->target = c.target;
    probe->generation = c.generation;
    probe->op = c.op;
    probe->groups = c.groups;
    probe->active = (std::min)(c.groups * 64u, c.cb[5]);
    probe->lanes = (std::min)(probe->active, kMaxLanes);
    probe->nativeTable = c.tableIndex;
    probe->titleTable = c.titleTable;
    probe->cb = {c.cb[4], c.cb[5], c.cb[6]};
    probe->CaptureViews(c.tableLease, c.tableIndex, c.tableBounds);

    ComPtr<ID3D12Device> device;
    HRESULT hr = c.list.GetDevice(IID_PPV_ARGS(device.GetAddressOf()));
    if (FAILED(hr)) return fail("device", hr);
    const UINT64 bytes = UINT64{probe->lanes} * kRecordBytes;
    ComPtr<ID3D12Resource> gpu;
    if (FAILED(hr = MakeBuffer(*device.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, gpu)) ||
        FAILED(hr = MakeBuffer(*device.Get(), D3D12_HEAP_TYPE_READBACK, bytes, probe->readback))) {
        return fail("buffer-allocation", hr);
    }

    ComPtr<Lease> outputLease;
    D3D12_GPU_DESCRIPTOR_HANDLE output{};
    UINT bias = 0u;
    hr = c.bridge.CreateTranslatedRawRootView(&c.heap, gpu.Get(), 0ull, bytes, true, output, outputLease, &bias, false);
    if (FAILED(hr) || !outputLease) return fail("private-uav", hr);
    const auto heapStart = c.heap.GetGPUDescriptorHandleForHeapStart().ptr;
    const auto step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT index = outputLease->BaseIndex();
    if (!heapStart || !step || bias || index >= (std::min)(c.heap.GetDesc().NumDescriptors, kObserve) ||
        output.ptr != heapStart + UINT64{step} * index || outputLease->Count() != 1u) {
        return fail("private-uav-index", E_FAIL);
    }
    if (!retain(gpu.Get()) || !retain(probe->readback.Get()) || !retain(outputLease.Get()) ||
        !retain(sibling.Get()) || FAILED(hr = c.list.SetPrivateDataInterface(kPendingGuid, probe.Get()))) {
        return fail("retention", FAILED(hr) ? hr : E_OUTOFMEMORY);
    }

    c.list.SetComputeRoot32BitConstant(c.rootParam, index, 7u);
    c.list.SetPipelineState(sibling.Get());
    c.list.Dispatch(c.groups, 1u, 1u);
    // Synchronize the original dispatch and its private per-lane writes.
    // The second dispatch reads the same UAV handles after the stores.
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    c.list.ResourceBarrier(1u, &barrier);
    c.list.SetComputeRoot32BitConstant(c.rootParam, index | kObserve, 7u);
    c.list.Dispatch(c.groups, 1u, 1u);
    c.list.SetPipelineState(&c.original);
    c.list.SetComputeRoot32BitConstant(c.rootParam, c.cb[7], 7u);

    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {gpu.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    c.list.ResourceBarrier(1u, &barrier);
    c.list.CopyBufferRegion(probe->readback.Get(), 0u, gpu.Get(), 0u, bytes);
    // Closed title recordings can execute again. Restore the private state too.
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    c.list.ResourceBarrier(1u, &barrier);
    return probe;
}

struct Retirement {
    UINT64 list = 0ull;
    UINT64 queue = 0ull;
    UINT64 fenceObject = 0ull;
    UINT64 fence = 0ull;
    UINT64 token = 0ull;
    UINT64 present = 0ull;
};

inline void Publish(const Probe& p, Retirement retired, HRESULT completion, const std::atomic<bool>& replayed) noexcept
{
    const auto* directory = ScarlettGbufferCapture::OutputDir();
    const SIZE_T bytes = SIZE_T{p.lanes} * kRecordBytes;
    wchar_t name[175]{};
    wchar_t path[700]{};
    const bool pathOk = swprintf_s(name, L"capture_f%04u_pack_%llu_%016llx_%llu_%llu.bin",
        p.target, retired.token, retired.list, p.generation, p.op) > 0 &&
        swprintf_s(path, L"%ls\\%ls", directory, name) > 0;
    const char* state = "retirement-failed";
    if (SUCCEEDED(completion) && !replayed.load(std::memory_order_acquire)) {
        state = "map-failed";
        const D3D12_RANGE read{0u, bytes};
        if (void* data = nullptr; SUCCEEDED(p.readback->Map(0u, &read, &data)) && data) {
            state = "file-failed";
            FILE* file = nullptr;
            if (pathOk && _wfopen_s(&file, path, L"wb") == 0 && file) {
                const bool complete = std::fwrite(data, 1u, bytes, file) == bytes;
                if (std::fclose(file) == 0 && complete) state = "retired";
            }
            const D3D12_RANGE written{};
            p.readback->Unmap(0u, &written);
        }
    }
    // A replay of the same native list can overwrite its readback after the
    // GPU fence yet before the retirement worker consumed it.
    if (replayed.load(std::memory_order_acquire)) state = "replayed";

    const auto list = reinterpret_cast<void*>(static_cast<UINT_PTR>(retired.list));
    present_capture_detail::WriteCaptureEvent(directory, p.target,
        "terrain-pack-gpu list=%p recording=%llu op=%llu recorded-scene=%u recorded-present=%llu "
        "submitted-present=%llu token=%llu queue=0x%llx fence-object=0x%llx fence=%llu shader=%016llx "
        "groups=%u,1,1 cb0=%08x,%08x,%08x active=%u captured=%u bytes=%zu "
        "native-table=%llu title-table=0x%llx state=%s edge-gap=%u file=%ls",
        list, p.generation, p.op, p.frame.scene, p.frame.present, retired.present, retired.token,
        retired.queue, retired.fenceObject, retired.fence, kShader, p.groups, p.cb[0], p.cb[1], p.cb[2],
        p.active, p.lanes, bytes, p.nativeTable, p.titleTable, state, static_cast<UINT>(p.edgeAllocationFailed), name);
    for (UINT i = 0u; i < p.views.size(); ++i) {
        const auto& view = p.views[i];
        const UINT64 va = view.resource ? view.resource->GetGPUVirtualAddress() : 0ull;
        present_capture_detail::WriteCaptureEvent(directory, p.target,
            "terrain-pack-view list=%p recording=%llu op=%llu slot=%u heap-index=%u resource=%p "
            "native-va=0x%llx begin=0x%llx end=0x%llx stride=%u class=%s format=%u flags=0x%x "
            "structure-stride=%u first-element=%llu elements=%u",
            list, p.generation, p.op, i, view.heapIndex, static_cast<void*>(view.resource.Get()),
            va, view.begin, view.end, view.stride, view.kind, static_cast<UINT>(view.format), view.flags,
            view.structureStride, view.firstElement, view.elements);
    }
    for (const auto& edge : p.edges) {
        present_capture_detail::WriteCaptureEvent(directory, p.target,
            "terrain-pack-edge list=%p recording=%llu op=%llu source=%p src-offset=0x%llx destination=%p "
            "dst-offset=0x%llx bytes=%llu class=%s", list, p.generation, p.op, static_cast<void*>(edge.source.Get()),
            edge.sourceOffset, static_cast<void*>(edge.destination.Get()), edge.destinationOffset, edge.bytes, edge.kind);
    }
}

inline void Attach(ScarlettCommandSubmission& submission, ID3D12GraphicsCommandList& list, UINT64 generation,
                   ID3D12CommandQueue* queue, ID3D12Fence* fence, UINT64 fenceValue, UINT64 token,
                   UINT64 present) noexcept
{
    if (!Directory()) return;
    const auto pending = ReadInterface<Probe>(list, kPendingGuid);
    if (!pending || pending->generation != generation) return;
    const Retirement retirement{reinterpret_cast<UINT_PTR>(&list), reinterpret_cast<UINT_PTR>(queue),
        reinterpret_cast<UINT_PTR>(fence), fenceValue, token, present};
    const auto publish = [pending, retirement](HRESULT status) noexcept {
        for (auto* probe = pending.Get(); probe; probe = probe->previous.Get()) {
            Publish(*probe, retirement, status, pending->replayed);
        }
        return status;
    };
    HRESULT hr = E_FAIL;
    if (fenceValue) {
        try {
            DeferredCompletionOptions diag{};
            diag.onGpuComplete = CompletionCallback::Create(publish);
            hr = submission.AttachDeferredCompletion(fenceValue, std::move(diag));
        } catch (...) {
            hr = E_OUTOFMEMORY;
        }
    }
    if (FAILED(hr)) (void)publish(hr);
}

inline void FlagReplay(ID3D12GraphicsCommandList& list, UINT64 generation) noexcept
{
    const auto pending = ReadInterface<Probe>(list, kPendingGuid);
    if (!pending || pending->generation != generation) return;
    pending->replayed.store(true, std::memory_order_release);
    (void)list.SetPrivateDataInterface(kPendingGuid, nullptr);
}

} // namespace pc_compat::terrain_pack_capture
