// This TU intentionally includes the original GDKX headers, never the desktop D3D12 header.
#include <d3d12_xs.h>
#include <xmem.h>
#include <dstorage_xs.h>
#include "../common/scarlett_page_mapping_abi.h"
#include <cstddef>
#include <type_traits>
#include <cstdio>
using namespace pc_compat::page_mapping;
static_assert(kIncrementing == D3D12XBOX_PAGE_MAPPING_RANGE_TYPE_INCREMENTING_PAGE_INDICES);
static_assert(kConstant == D3D12XBOX_PAGE_MAPPING_RANGE_TYPE_CONSTANT_PAGE_INDEX);
static_assert(kNull == D3D12XBOX_PAGE_MAPPING_RANGE_TYPE_NULL_PAGES);
static_assert(kSkip == D3D12XBOX_PAGE_MAPPING_RANGE_TYPE_SKIP_RANGE);
static_assert(kNoHazard == D3D12XBOX_PAGE_MAPPING_FLAG_NO_HAZARD);
static_assert(k2MiB == D3D12XBOX_PAGE_MAPPING_FLAG_2MB_PAGES);
static_assert(sizeof(ScarlettVmMappingOp) == sizeof(D3D12XBOX_PAGE_MAPPING_RANGE));
static_assert(alignof(ScarlettVmMappingOp) == alignof(D3D12XBOX_PAGE_MAPPING_RANGE));
static_assert(offsetof(ScarlettVmMappingOp, op) == offsetof(D3D12XBOX_PAGE_MAPPING_RANGE, RangeType));
static_assert(offsetof(ScarlettVmMappingOp, srcPageIndex) == offsetof(D3D12XBOX_PAGE_MAPPING_RANGE, StartPageIndexInPool));
static_assert(offsetof(ScarlettVmMappingOp, numPages) == offsetof(D3D12XBOX_PAGE_MAPPING_RANGE, PageCount));
static_assert(sizeof(ScarlettVmRange) == sizeof(D3D12XBOX_PAGE_MAPPING_BATCH));
static_assert(alignof(ScarlettVmRange) == alignof(D3D12XBOX_PAGE_MAPPING_BATCH));
static_assert(offsetof(ScarlettVmRange, dstGpuVa) == offsetof(D3D12XBOX_PAGE_MAPPING_BATCH, DestinationAddress));
static_assert(offsetof(ScarlettVmRange, numOps) == offsetof(D3D12XBOX_PAGE_MAPPING_BATCH, RangeCount));
static_assert(offsetof(ScarlettVmRange, pOps) == offsetof(D3D12XBOX_PAGE_MAPPING_BATCH, pRanges));
static_assert(offsetof(D3D12Device_Function_Table, RegisterPagePoolX) == 0x250);
static_assert(offsetof(D3D12Device_Function_Table, UnregisterPagePoolX) == 0x258);
static_assert(offsetof(D3D12CommandQueue_Function_Table, CopyPageMappingsX) == 0xE8);
static_assert(offsetof(D3D12CommandQueue_Function_Table, ClearPageMappingsX) == 0xF0);
static_assert(offsetof(D3D12CommandQueue_Function_Table, CopyPageMappingsBatchX) == 0xF8);
using RegisterFn = HRESULT (D3DAPI*)(ID3D12Device*, D3D12_GPU_VIRTUAL_ADDRESS, UINT, HANDLE*);
using UnregisterFn = HRESULT (D3DAPI*)(ID3D12Device*, HANDLE);
using CopyFn = HRESULT (D3DAPI*)(ID3D12CommandQueue*, D3D12_GPU_VIRTUAL_ADDRESS, UINT,
    const D3D12XBOX_PAGE_MAPPING_RANGE*, D3D12_GPU_VIRTUAL_ADDRESS, UINT, D3D12XBOX_PAGE_MAPPING_FLAGS);
using ClearFn = HRESULT (D3DAPI*)(ID3D12CommandQueue*, D3D12_GPU_VIRTUAL_ADDRESS, UINT, D3D12XBOX_PAGE_MAPPING_FLAGS);
using BatchFn = HRESULT (D3DAPI*)(ID3D12CommandQueue*, UINT, const D3D12XBOX_PAGE_MAPPING_BATCH*,
    D3D12_GPU_VIRTUAL_ADDRESS, UINT, D3D12XBOX_PAGE_MAPPING_FLAGS);
static_assert(std::is_same_v<RegisterFn, decltype(D3D12Device_Function_Table::RegisterPagePoolX)>);
static_assert(std::is_same_v<UnregisterFn, decltype(D3D12Device_Function_Table::UnregisterPagePoolX)>);
static_assert(std::is_same_v<CopyFn, decltype(D3D12CommandQueue_Function_Table::CopyPageMappingsX)>);
static_assert(std::is_same_v<ClearFn, decltype(D3D12CommandQueue_Function_Table::ClearPageMappingsX)>);
static_assert(std::is_same_v<BatchFn, decltype(D3D12CommandQueue_Function_Table::CopyPageMappingsBatchX)>);

// GDKX 261000 xmem.h flags, structs, and XALLOC attribute layout oracle.
static_assert(MEM_2MB_PAGES == 0x20000000u);
static_assert(MEM_64K_PAGES == (0x20000000u | MEM_PHYSICAL));
static_assert(MEM_64K_PAGES == 0x20400000u);
static_assert(PAGE_GRAPHICS_NOCACHE == 0x40000u);
static_assert(XMEM_CPU == 0x00000001ULL);
static_assert(XMEM_GRAPHICS == 0x00000003ULL);
static_assert(XMEM_GRAPHICS_32BIT_ADDRESS == 0x00000007ULL);
static_assert(XMEM_TOOL == 0x00000010ULL);
static_assert(XMEM_MAPPABLE == 0x00000020ULL);
static_assert(XMEM_2MB_ALIGN == 0x00000040ULL);
static_assert(XMEM_STANDARD_BANDWIDTH_REQUIRED == 0x00000080ULL);
static_assert(XMEM_STANDARD_BANDWIDTH_PREFERRED == 0x00000180ULL);
static_assert(XMEM_GPU_OPTIMAL_BANDWIDTH_REQUIRED == 0x00000280ULL);
static_assert(XMEM_GPU_OPTIMAL_BANDWIDTH_PREFERRED == 0x00000380ULL);
static_assert(XMEM_40BIT_ADDRESS == 0x00007000ULL && XMEM_46BIT_ADDRESS == 0x00001000ULL);
static_assert(XMEM_2MB_CLUSTERS == 0x20000000u);
static_assert(sizeof(XMEM_BASIC_INFORMATION) == 64u);
static_assert(offsetof(XMEM_BASIC_INFORMATION, XMemFlags) == 48u);
static_assert(offsetof(XMEM_BASIC_INFORMATION, TagCode) == 56u);
static_assert(offsetof(XMEM_BASIC_INFORMATION, TagFourCC) == 60u);
static_assert(sizeof(XMEM_WORKING_SET_STATISTICS) == 0x78u);
static_assert(offsetof(XMEM_WORKING_SET_STATISTICS, GameLimit) == 0x00u);
static_assert(offsetof(XMEM_WORKING_SET_STATISTICS, GameUsed) == 0x08u);
static_assert(offsetof(XMEM_WORKING_SET_STATISTICS, ToolsLimit) == 0x10u);
static_assert(offsetof(XMEM_WORKING_SET_STATISTICS, ToolsUsed) == 0x18u);
static_assert(offsetof(XMEM_WORKING_SET_STATISTICS, StackUsed) == 0x20u);
static_assert(offsetof(XMEM_WORKING_SET_STATISTICS, GameAllocatedPhysicalPageCount) == 0x24u);
static_assert(offsetof(XMEM_WORKING_SET_STATISTICS, GpuOptimalBandwidthLimit) == 0x28u);
static_assert(offsetof(XMEM_WORKING_SET_STATISTICS, GpuOptimalBandwidthUsed) == 0x30u);
static_assert(offsetof(XMEM_WORKING_SET_STATISTICS, ToolsGpuOptimalBandwidthLimit) == 0x38u);
static_assert(offsetof(XMEM_WORKING_SET_STATISTICS, ToolsGpuOptimalBandwidthUsed) == 0x40u);
static_assert(offsetof(XMEM_WORKING_SET_STATISTICS, KernelPoolUsed) == 0x48u);
static_assert(offsetof(XMEM_WORKING_SET_STATISTICS, KernelPoolLimit) == 0x4Cu);
static_assert(offsetof(XMEM_WORKING_SET_STATISTICS, DirectStorageUsed) == 0x50u);
static_assert(offsetof(XMEM_WORKING_SET_STATISTICS, FramePreserveBufferSize) == 0x54u);
static_assert(offsetof(XMEM_WORKING_SET_STATISTICS, GameUsedPeak) == 0x58u);
static_assert(offsetof(XMEM_WORKING_SET_STATISTICS, GpuPageTableSize) == 0x60u);
static_assert(offsetof(XMEM_WORKING_SET_STATISTICS, CpuPageTableSize) == 0x64u);
static_assert(offsetof(XMEM_WORKING_SET_STATISTICS, reserved1) == 0x68u);
static_assert(XMEM_WORKING_SET_TITLE == 0x20000001u && XMEM_WORKING_SET_TOOLS == 0x20000002u &&
              XMEM_WORKING_SET_STACK == 0x20000004u && XMEM_WORKING_SET_KERNEL_POOL == 0x20000008u &&
              XMEM_WORKING_SET_CPU_PTE == 0x20000010u && XMEM_WORKING_SET_ALL == 0x2000001Fu);
static_assert(sizeof(XMEM_TRANSFER_TYPE) == 4u &&
              XMemTransferTitleToSystem == 0 &&
              XMemTransferToolsToSystem == 1 &&
              XMemTransferToolsToTitle == 2);
static_assert(XMEM_HEAP_DEFAULT == 0ULL && XMEM_HEAP_TOOL == 1ULL &&
              XMEM_HEAP_INPLACE == 2ULL && XMEM_HEAP_64K_PAGES == 4ULL);
static_assert(sizeof(XALLOC_ATTRIBUTES) == 8u);
static_assert(XALLOC_PAGESIZE_4KB == 0 && XALLOC_PAGESIZE_64KB == 1 && XALLOC_PAGESIZE_2MB == 2);
static_assert(XALLOC_MEMTYPE_HEAP_CACHEABLE == 0x0 &&
              XALLOC_MEMTYPE_GRAPHICS_WRITECOMBINE == 0x1 &&
              XALLOC_MEMTYPE_GRAPHICS_EXECUTABLE_WRITECOMBINE == 0xC);
static_assert(XALLOC_ALIGNMENT_ANY == 0x0 && XALLOC_ALIGNMENT_4 == 0x2 &&
              XALLOC_ALIGNMENT_64 == 0x6 && XALLOC_ALIGNMENT_64K == 0x10 &&
              XALLOC_ALIGNMENT_512K == 0x13);

// GDKX 261000 gen9/dstorage_xs.h struct & COM IID oracle.
static_assert(DSTORAGE_MIN_QUEUE_CAPACITY == 0x80u && DSTORAGE_MAX_QUEUE_CAPACITY == 0x2000u &&
              DSTORAGE_MAX_DESTINATION_SIZE == 0x2000000u && DSTORAGE_REQUEST_MAX_NAME == 64u);
static_assert(sizeof(DSTORAGE_QUEUE_OPTIONS) == 8u);
static_assert(sizeof(DSTORAGE_QUEUE_DESC) == 24u && offsetof(DSTORAGE_QUEUE_DESC, Name) == 16u);
static_assert(sizeof(DSTORAGE_QUEUE_DESC1) == 32u && offsetof(DSTORAGE_QUEUE_DESC1, Options) == 24u);
static_assert(sizeof(DSTORAGE_QUEUE_INFO) == 32u && offsetof(DSTORAGE_QUEUE_INFO, EmptySlotCount) == 24u);
static_assert(sizeof(DSTORAGE_QUEUE_INFO1) == 40u && offsetof(DSTORAGE_QUEUE_INFO1, EmptySlotCount) == 32u);
static_assert(sizeof(DSTORAGE_REQUEST_OPTIONS) == 8u);
static_assert(sizeof(DSTORAGE_REQUEST) == 72u &&
              offsetof(DSTORAGE_REQUEST, DestinationSize) == 24u &&
              offsetof(DSTORAGE_REQUEST, SourceSize) == 48u &&
              offsetof(DSTORAGE_REQUEST, Name) == 64u);
static_assert(sizeof(DSTORAGE_PRIORITY_STATS) == 48u &&
              offsetof(DSTORAGE_PRIORITY_STATS, TotalRequestSourceByteCount) == 32u);
static_assert(sizeof(DSTORAGE_STATS) == 256u &&
              offsetof(DSTORAGE_STATS, CurrentOpenVirtualDiskCount) == 192u &&
              offsetof(DSTORAGE_STATS, ErrorCount) == 252u);
constexpr bool GdkxGuidEq(const GUID& a, const GUID& b) noexcept {
    if (a.Data1 != b.Data1 || a.Data2 != b.Data2 || a.Data3 != b.Data3) return false;
    for (int i = 0; i < 8; ++i) {
        if (a.Data4[i] != b.Data4[i]) return false;
    }
    return true;
}
static_assert(GdkxGuidEq(__uuidof(IDStorageFileX),
    GUID{0x43704f9fu, 0x27c6u, 0x4a9fu, {0x88u, 0x15u, 0xd1u, 0x65u, 0x27u, 0x89u, 0x4du, 0xf4u}}));
static_assert(GdkxGuidEq(__uuidof(IDStorageStatusArrayX),
    GUID{0xcd66d752u, 0x2786u, 0x44f7u, {0x90u, 0x70u, 0xe2u, 0xa6u, 0xfdu, 0xadu, 0x3fu, 0x1bu}}));
static_assert(GdkxGuidEq(__uuidof(IDStorageQueueX),
    GUID{0xa3f6649au, 0x8c2cu, 0x4b3au, {0x8bu, 0x6eu, 0x10u, 0x18u, 0x6au, 0x04u, 0xb9u, 0xbcu}}));
static_assert(GdkxGuidEq(__uuidof(IDStorageQueueX1),
    GUID{0x3c02cb0cu, 0xc050u, 0x4195u, {0x99u, 0xa1u, 0xa1u, 0xceu, 0x94u, 0xbau, 0x33u, 0xc5u}}));
static_assert(GdkxGuidEq(__uuidof(IDStorageQueueX2),
    GUID{0x3af5c948u, 0x6297u, 0x426cu, {0xbfu, 0xfcu, 0x8fu, 0x18u, 0x95u, 0x9fu, 0xb8u, 0x7bu}}));
static_assert(GdkxGuidEq(__uuidof(IDStorageFactoryX),
    GUID{0xfb3b54acu, 0xbf82u, 0x463au, {0xb7u, 0x77u, 0x73u, 0x19u, 0x58u, 0x37u, 0x86u, 0x4du}}));
static_assert(GdkxGuidEq(__uuidof(IDStorageFactoryX1),
    GUID{0xc74c2a5bu, 0x1e43u, 0x46a5u, {0xa2u, 0x24u, 0x91u, 0x16u, 0x35u, 0x8eu, 0x11u, 0x18u}}));
static_assert(GdkxGuidEq(__uuidof(IDStorageFactoryX2),
    GUID{0x62959d11u, 0xd45fu, 0x4884u, {0xa0u, 0xa3u, 0xf7u, 0x86u, 0x2eu, 0xa2u, 0x43u, 0xaeu}}));

int main() {
    std::puts("PASS: GDKX 261000 memory page mapping, XMem, and DirectStorage ABI layouts, slots, flags and IIDs");
}
