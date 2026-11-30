#include "memory/scarlett_translated_page_directory.h"
#include "memory/scarlett_write_watch_journal.h"
#include "scarlett_resource_format_policy.h"

#include <bit>
#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;
using namespace pc_compat;
using translated_shader_cache::PageDirectoryEntry;

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (false)

int main() {
    constexpr size_t pageBytes = ScarlettTranslatedPageDirectory::kPageBytes;
    const HMODULE d3d = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto create = d3d ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    CHECK(create && SUCCEEDED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf()))));

    // Reserve a real title-range WriteWatch allocation with an unmapped hole.
    struct Allocation {
        uint8_t* ptr = nullptr;
        ~Allocation() { if (ptr) VirtualFree(ptr, 0, MEM_RELEASE); }
    } memory;
    for (uintptr_t va = 0x1800000000ull; va < 0x1a00000000ull && !memory.ptr; va += 0x1000000ull) {
        memory.ptr = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(va), 4 * pageBytes,
            MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE));
    }
    CHECK(memory.ptr);
    CHECK(VirtualFree(memory.ptr + pageBytes, pageBytes, MEM_DECOMMIT));
    memory.ptr[0] = 1;
    memory.ptr[2 * pageBytes] = 2;
    memory.ptr[3 * pageBytes] = 3;
    const uint64_t address = reinterpret_cast<uint64_t>(memory.ptr);
    const uint64_t first = address / pageBytes;

    ScarlettWriteWatchJournal journal(true);
    ScarlettTranslatedPageDirectory directory;
    ScarlettTranslatedPageDirectory::Config config{};
    config.arenaBytes = 4 * pageBytes;
    config.maxArenaPages = 4;
    config.defaultViewWindowBytes = 4 * pageBytes;
    auto ranges = std::make_shared<ScarlettAddressRangeTable>();
    CHECK(SUCCEEDED(directory.Initialize(device.Get(), {}, ranges, &journal, config)));

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hd.NumDescriptors = 16;
    ComPtr<ID3D12DescriptorHeap> heap;
    CHECK(SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(heap.GetAddressOf()))));
    ScarlettTranslatedPageDirectory::HeapRunAllocation run{};
    run.visibleHeap = heap.Get();
    run.cpuStart = heap->GetCPUDescriptorHandleForHeapStart();
    run.descriptorIncrement = device->GetDescriptorHandleIncrementSize(hd.Type);
    run.slotCount = hd.NumDescriptors;
    CHECK(SUCCEEDED(directory.RegisterHeapRun(run)));

    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    CHECK(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.GetAddressOf()))));
    CHECK(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
        allocator.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf()))));
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    ScarlettTranslatedPageDirectory::DispatchPrepareRequest req{};
    req.cmdList = list.Get();
    req.visibleHeap = heap.Get();
    req.frameIndex = 1;
    req.rootAddresses = &address;
    req.rootAddressCount = 1;
    req.isBuilder = true;
    req.inoutDirectoryState = &state;
    CHECK(directory.PrepareForDispatch(req).ready);
    PageDirectoryEntry entries[4]{};
    CHECK(directory.LookupPageEntry(first, entries[0]));
    CHECK(!directory.LookupPageEntry(first + 1, entries[1]));
    // Heuristic windows must not consume unrelated readable pages after a hole.
    CHECK(!directory.LookupPageEntry(first + 2, entries[2]));
    CHECK(!directory.LookupPageEntry(first + 3, entries[3]));
    CHECK(SUCCEEDED(ranges->Register(memory.ptr + 2 * pageBytes, 2, {})));
    CHECK(directory.PrepareForDispatch(req).ready);
    CHECK(directory.LookupPageEntry(first + 2, entries[2]));
    CHECK(directory.LookupPageEntry(first + 3, entries[3]));
    CHECK(directory.SnapshotStats().arenaPageCount == 3);

    // A second consumer publishes a write in the same frame as the initial
    // upload, and again after the next frame's journal sample.
    std::vector<ScarlettWriteWatchJournal::DirtyRange> dirty;
    uint64_t observed = 0;
    for (uint64_t frame : {1ull, 2ull}) {
        req.frameIndex = frame;
        CHECK(directory.PrepareForDispatch(req).ready);
        const auto before = directory.SnapshotStats();
        memory.ptr[2 * pageBytes + 4096] = static_cast<uint8_t>(0x50u + frame);
        CHECK(journal.QueryDirtySubPages(memory.ptr + 2 * pageBytes, pageBytes,
            journal.CurrentEpoch(), dirty, observed));
        CHECK(!dirty.empty());
        CHECK(directory.PrepareForDispatch(req).ready);
        const auto after = directory.SnapshotStats();
        CHECK(after.arenaDwordsMerged > before.arenaDwordsMerged);
        CHECK(after.arenaPageUploads > before.arenaPageUploads);
    }

    // Submit the real recorded copies and verify the four directory entries.
    D3D12_HEAP_PROPERTIES readHeap{};
    readHeap.Type = D3D12_HEAP_TYPE_READBACK;
    readHeap.CreationNodeMask = readHeap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = sizeof(entries);
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> readback;
    CHECK(SUCCEEDED(device->CreateCommittedResource(&readHeap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(readback.GetAddressOf()))));
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = directory.DirectoryGpuResourceForTesting();
    barrier.Transition.StateBefore = state;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    list->ResourceBarrier(1, &barrier);
    list->CopyBufferRegion(readback.Get(), 0, barrier.Transition.pResource, first * sizeof(PageDirectoryEntry), sizeof(entries));
    CHECK(SUCCEEDED(list->Close()));
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    CHECK(SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))));
    CHECK(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()))));
    ID3D12CommandList* submitted[]{list.Get()};
    queue->ExecuteCommandLists(1, submitted);
    CHECK(SUCCEEDED(queue->Signal(fence.Get(), 1)));
    const ULONGLONG start = GetTickCount64();
    while (fence->GetCompletedValue() < 1 && GetTickCount64() - start < 10000) Sleep(1);
    CHECK(fence->GetCompletedValue() == 1 && SUCCEEDED(device->GetDeviceRemovedReason()));
    void* ptr = nullptr;
    CHECK(SUCCEEDED(readback->Map(0, nullptr, &ptr)) && ptr);
    const bool equal = std::memcmp(ptr, entries, sizeof(entries)) == 0;
    const D3D12_RANGE noWrite{0, 0};
    readback->Unmap(0, &noWrite);
    CHECK(equal);
    directory.UnregisterHeap(heap.Get());
    std::puts("PASS: native GPU page directory crosses an unmapped hole and refreshes a same-frame journal write");
    return 0;
}
