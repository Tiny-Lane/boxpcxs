#if !defined(PC_COMPAT_ENABLE_OWNED_DEPTH_SEED_IR)
#error This proof requires the real, opt-in owned D24 Float32 seed backend.
#endif

#include "../fixtures/device_fixture.h"
#include "../../scarlett_descriptor_bridge.h"
#include "../../translated/translated_depth_plane_blit.h"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <type_traits>
#include <vector>

namespace pc_compat {
std::uint32_t OwnedDepthSeedFloat32DispatchesForTests() noexcept;
}

namespace {

using Microsoft::WRL::ComPtr;
using pc_compat::test_fixtures::ScopedHandle;
constexpr UINT kWidth = 13u, kHeight = 9u;
constexpr UINT kSource = 1u, kDestination = 0u, kNeighbor = 1u; // Mip 0, plane 0.
constexpr LUID kAdapter{0xC8ED7BB5ul, 0l};
constexpr UINT64 kFenceValue = 1u;
constexpr float kSeedSentinel = -3.0f, kNeighborSentinel = -0.75f;
constexpr std::array<D3D12_RECT, 4> kRegions{{
    {0, 0, 8, 8}, {8, 0, kWidth, 8}, {0, 8, 8, kHeight}, {8, 8, kWidth, kHeight},
}};
constexpr std::array kDepth{0.0f, 0.25f, 0.8125f, 1.0f};
constexpr std::array<std::uint32_t, 4> kSourceCodes{0u, 0x00400000u, 0x00CFFFFFu, 0x00FFFFFFu};

int Blocked(const char* what)
{
    std::printf("D24_SEED_FLOAT32_BLOCKED %s\n", what);
    return 2;
}

[[noreturn]] void AbortAfterSubmit(const char* what)
{
    // Do not unwind resources referenced by an unconfirmed GPU submission.
    Blocked(what);
    std::fflush(stdout);
    std::_Exit(2);
}

bool OpenRtx(ComPtr<ID3D12Device>& device)
{
    static const std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)> dxgi(
        LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32), &FreeLibrary);
    const auto createFactory = dxgi ? std::bit_cast<decltype(&CreateDXGIFactory1)>(
        GetProcAddress(dxgi.get(), "CreateDXGIFactory1")) : nullptr;
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 desc{};
    if (!createFactory || FAILED(createFactory(IID_PPV_ARGS(&factory))) || !factory ||
        FAILED(factory->EnumAdapterByLuid(kAdapter, IID_PPV_ARGS(&adapter))) || !adapter ||
        FAILED(adapter->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u ||
        desc.VendorId != 0x10DEu || desc.DeviceId != 0x2820u ||
        FAILED(pc_compat::test_fixtures::CreateD3D12DeviceOnAdapter(adapter.Get(), device)) || !device) {
        return false;
    }
    const LUID actual = device->GetAdapterLuid();
    if (actual.HighPart != kAdapter.HighPart || actual.LowPart != kAdapter.LowPart) return false;
    std::printf("D24_SEED_FLOAT32_ADAPTER pci=%04X:%04X luid=%08lX:%08lX software=0\n",
        desc.VendorId, desc.DeviceId, static_cast<unsigned long>(actual.HighPart),
        static_cast<unsigned long>(actual.LowPart));
    return true;
}

bool CreateBuffer(ID3D12Device& device, D3D12_HEAP_TYPE type, UINT64 bytes,
                  D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& resource)
{
    const D3D12_HEAP_PROPERTIES heap{
        type, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0u, bytes, 1u, 1u, 1u,
        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    return SUCCEEDED(device.CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&resource)));
}

bool ValidFootprint(const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp, UINT64 total)
{
    return fp.Footprint.Format == DXGI_FORMAT_R32_TYPELESS &&
        fp.Footprint.Width == kWidth && fp.Footprint.Height == kHeight && fp.Footprint.Depth == 1u &&
        fp.Offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT == 0u &&
        fp.Footprint.RowPitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT == 0u &&
        fp.Footprint.RowPitch > kWidth * sizeof(std::uint32_t) &&
        fp.Offset <= total &&
        UINT64{kHeight - 1u} * fp.Footprint.RowPitch + kWidth * sizeof(std::uint32_t) <= total - fp.Offset;
}

UINT64 PixelOffset(const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp, UINT x, UINT y)
{
    return fp.Offset + UINT64{y} * fp.Footprint.RowPitch + UINT64{x} * sizeof(std::uint32_t);
}

void Transition(ID3D12GraphicsCommandList& list, ID3D12Resource* resource, UINT subresource,
                D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {resource, subresource, before, after};
    list.ResourceBarrier(1u, &barrier);
}

void CopyPlane(ID3D12GraphicsCommandList& list, ID3D12Resource* texture, UINT subresource,
               ID3D12Resource* buffer, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp, bool upload)
{
    D3D12_TEXTURE_COPY_LOCATION tex{};
    tex.pResource = texture;
    tex.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    tex.SubresourceIndex = subresource;
    D3D12_TEXTURE_COPY_LOCATION buf{};
    buf.pResource = buffer;
    buf.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    buf.PlacedFootprint = fp;
    list.CopyTextureRegion(upload ? &tex : &buf, 0u, 0u, 0u, upload ? &buf : &tex, nullptr);
}

std::uint32_t ReadWord(const void* base, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp, UINT x, UINT y)
{
    std::uint32_t value{};
    std::memcpy(&value, static_cast<const std::byte*>(base) + PixelOffset(fp, x, y), sizeof(value));
    return value;
}

struct PassLease {
    ID3D12Device* device;
    ~PassLease() { pc_compat::ScarlettDepthPlaneBlitPass::ReleaseForDevice(device); }
};

int Run()
{
    ComPtr<ID3D12Device> device;
    if (!OpenRtx(device)) return Blocked("requires native 10DE:2820 LUID 00000000:C8ED7BB5");
    PassLease releasePass{device.Get()};
    const auto bridge = std::make_unique<pc_compat::ScarlettDescriptorBridge>(device.Get());

    const D3D12_HEAP_PROPERTIES heap{
        D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    const D3D12_RESOURCE_DESC d24Desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0u, kWidth, kHeight, 2u, 1u,
        DXGI_FORMAT_R24G8_TYPELESS, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
    D3D12_CLEAR_VALUE d24Clear{};
    d24Clear.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    d24Clear.DepthStencil = {0.0f, 0u};
    D3D12_RESOURCE_DESC twinDesc = d24Desc;
    twinDesc.Format = DXGI_FORMAT_R32_TYPELESS;
    twinDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ComPtr<ID3D12Resource> depth, twin;
    ComPtr<ID3D12DescriptorHeap> dsvHeap;
    const D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 2u,
        D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d24Desc,
            D3D12_RESOURCE_STATE_DEPTH_WRITE, &d24Clear, IID_PPV_ARGS(&depth))) ||
        FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &twinDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&twin))) ||
        FAILED(device->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&dsvHeap)))) {
        return Blocked("D24/R32 arrays or DSV heap");
    }
    auto dsv0 = dsvHeap->GetCPUDescriptorHandleForHeapStart();
    auto dsv1 = dsv0;
    dsv1.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
    dsv.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
    dsv.Texture2DArray.ArraySize = 1u;
    device->CreateDepthStencilView(depth.Get(), &dsv, dsv0);
    dsv.Texture2DArray.FirstArraySlice = 1u;
    device->CreateDepthStencilView(depth.Get(), &dsv, dsv1);

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT sourceFp{};
    std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, 2> outputFp{};
    UINT64 sourceBytes = 0u, outputBytes = 0u;
    device->GetCopyableFootprints(&d24Desc, kSource, 1u, 0u, &sourceFp, nullptr, nullptr, &sourceBytes);
    device->GetCopyableFootprints(&twinDesc, 0u, 2u, 0u, outputFp.data(), nullptr, nullptr, &outputBytes);
    if (!ValidFootprint(sourceFp, sourceBytes) || !ValidFootprint(outputFp[0], outputBytes) ||
        !ValidFootprint(outputFp[1], outputBytes) ||
        PixelOffset(outputFp[0], kWidth - 1u, kHeight - 1u) + sizeof(std::uint32_t) > outputFp[1].Offset) {
        return Blocked("unexpected native placed footprints");
    }
    ComPtr<ID3D12Resource> upload, rawReadback, seededReadback;
    if (!CreateBuffer(*device.Get(), D3D12_HEAP_TYPE_UPLOAD, outputBytes, D3D12_RESOURCE_STATE_GENERIC_READ, upload) ||
        !CreateBuffer(*device.Get(), D3D12_HEAP_TYPE_READBACK, sourceBytes, D3D12_RESOURCE_STATE_COPY_DEST, rawReadback) ||
        !CreateBuffer(*device.Get(), D3D12_HEAP_TYPE_READBACK, outputBytes, D3D12_RESOURCE_STATE_COPY_DEST, seededReadback)) {
        return Blocked("native upload/readback buffers");
    }
    void* init = nullptr;
    const D3D12_RANGE noRead{0u, 0u};
    if (FAILED(upload->Map(0u, &noRead, &init)) || !init) return Blocked("initialize upload");
    std::memset(init, 0, static_cast<SIZE_T>(outputBytes));
    for (UINT slice = 0u; slice < 2u; ++slice) {
        const float value = slice == kNeighbor ? kNeighborSentinel : kSeedSentinel;
        for (UINT y = 0u; y < kHeight; ++y) {
            for (UINT x = 0u; x < kWidth; ++x) {
                std::memcpy(static_cast<std::byte*>(init) + PixelOffset(outputFp[slice], x, y),
                    &value, sizeof(value));
            }
        }
    }
    const D3D12_RANGE uploadWritten{0u, static_cast<SIZE_T>(outputBytes)};
    upload->Unmap(0u, &uploadWritten);

    const D3D12_COMMAND_QUEUE_DESC queueDesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0,
        D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    const ScopedHandle wait(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!wait.Get() ||
        FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(),
            nullptr, IID_PPV_ARGS(&list))) ||
        FAILED(device->CreateFence(0u, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        return Blocked("DIRECT queue, allocator, list or fence");
    }

    const auto both = D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL;
    list->ClearDepthStencilView(dsv0, both, 0.5f, 0x29u, 0u, nullptr);
    list->ClearDepthStencilView(dsv1, both, kDepth[0], 0xB5u, 0u, nullptr);
    for (std::size_t i = 1u; i < kRegions.size(); ++i) {
        list->ClearDepthStencilView(dsv1, D3D12_CLEAR_FLAG_DEPTH, kDepth[i], 0u, 1u, &kRegions[i]);
    }
    Transition(*list.Get(), depth.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COMMON);
    Transition(*list.Get(), depth.Get(), kSource, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    CopyPlane(*list.Get(), depth.Get(), kSource, rawReadback.Get(), sourceFp, false);
    Transition(*list.Get(), depth.Get(), kSource, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    for (UINT slice = 0u; slice < 2u; ++slice) {
        CopyPlane(*list.Get(), twin.Get(), slice, upload.Get(), outputFp[slice], true);
    }

    pc_compat::ScarlettDescriptorBridge::UavShadowEntry entry{};
    entry.sourceNativeResource = depth;
    entry.shadowResource = twin;
    entry.sourceFormat = d24Desc.Format;
    entry.shadowFormat = twinDesc.Format;
    entry.shadowViewFormat = DXGI_FORMAT_R32_FLOAT;
    entry.subresource = kSource;
    entry.shadowSubresource = kDestination;
    entry.arraySliceCount = 1u;
    entry.plane = 0u;
    entry.isDepthStencil = true;
    std::vector<ComPtr<ID3D12Resource>> keepAlive;
    bool clobbered = false;
    const auto before = pc_compat::OwnedDepthSeedFloat32DispatchesForTests();
    const bool recorded = bridge->RecordUavShadowPreSync(list.Get(), entry, D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_COPY_DEST, &keepAlive, &clobbered);
    const auto delta = pc_compat::OwnedDepthSeedFloat32DispatchesForTests() - before;
    if (!recorded || !clobbered || delta != 1u) {
        std::printf("D24_SEED_FLOAT32_FAIL owned dispatch was not recorded exactly once: recorded=%d clobbered=%d delta=%u\n",
            recorded, clobbered, delta);
        return 1;
    }
    for (UINT slice = 0u; slice < 2u; ++slice) {
        Transition(*list.Get(), twin.Get(), slice, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        CopyPlane(*list.Get(), twin.Get(), slice, seededReadback.Get(), outputFp[slice], false);
    }
    if (FAILED(list->Close()) || FAILED(fence->SetEventOnCompletion(kFenceValue, wait.Get()))) {
        return Blocked("recorded list Close or fence event registration");
    }
    ID3D12CommandList* const lists[]{list.Get()};
    queue->ExecuteCommandLists(1u, lists);
    if (FAILED(queue->Signal(fence.Get(), kFenceValue)) ||
        WaitForSingleObject(wait.Get(), 15000u) != WAIT_OBJECT_0 ||
        fence->GetCompletedValue() != kFenceValue || device->GetDeviceRemovedReason() != S_OK) {
        AbortAfterSubmit("no confirmed completion on the owned DIRECT queue");
    }

    void* raw = nullptr;
    void* seeded = nullptr;
    const D3D12_RANGE srcRange{0u, static_cast<SIZE_T>(sourceBytes)};
    const D3D12_RANGE dstRange{0u, static_cast<SIZE_T>(outputBytes)};
    if (FAILED(rawReadback->Map(0u, &srcRange, &raw)) || !raw) return Blocked("map independent D24 plane");
    if (FAILED(seededReadback->Map(0u, &dstRange, &seeded)) || !seeded) {
        rawReadback->Unmap(0u, &noRead);
        return Blocked("map seeded array");
    }
    bool pass = true;
    for (UINT y = 0u; y < kHeight && pass; ++y) {
        for (UINT x = 0u; x < kWidth; ++x) {
            const UINT region = UINT{x >= 8u} + 2u * UINT{y >= 8u};
            const auto code = ReadWord(raw, sourceFp, x, y) & 0x00FFFFFFu;
            // A separate CPU expression rounds the independently copied native UNORM code to FP32.
            const auto expected = std::bit_cast<std::uint32_t>(static_cast<float>(double(code) / 16777215.0));
            const auto actual = ReadWord(seeded, outputFp[kDestination], x, y);
            const auto neighbor = ReadWord(seeded, outputFp[kNeighbor], x, y);
            if (code != kSourceCodes[region] || actual != expected ||
                neighbor != std::bit_cast<std::uint32_t>(kNeighborSentinel)) {
                std::printf("D24_SEED_FLOAT32_FAIL (%u,%u) low24=%06X raw_expected=%06X fp32=%08X expected=%08X adjacent=%08X\n",
                    x, y, code, kSourceCodes[region], actual, expected, neighbor);
                pass = false;
                break;
            }
        }
    }
    seededReadback->Unmap(0u, &noRead);
    rawReadback->Unmap(0u, &noRead);
    if (!pass) return 1;
    std::printf("D24_SEED_FLOAT32_PASS pixels=%u adjacent=%u src_sub=%u dst_sub=%u adjacent_sub=%u "
                "src_pitch=%u dst_pitch=%u adjacent_pitch=%u src_offset=%llu dst_offset=%llu "
                "adjacent_offset=%llu owned_dispatch_delta=%u fence=%llu\n",
        kWidth * kHeight, kWidth * kHeight, kSource, kDestination, kNeighbor,
        sourceFp.Footprint.RowPitch, outputFp[0].Footprint.RowPitch, outputFp[1].Footprint.RowPitch,
        static_cast<unsigned long long>(sourceFp.Offset), static_cast<unsigned long long>(outputFp[0].Offset),
        static_cast<unsigned long long>(outputFp[1].Offset), delta, static_cast<unsigned long long>(kFenceValue));
    return 0;
}

} // namespace

int main()
{
    try {
        return Run();
    } catch (...) {
        return Blocked("host fixture allocation");
    }
}
