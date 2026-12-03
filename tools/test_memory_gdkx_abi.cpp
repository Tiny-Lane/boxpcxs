// This TU intentionally includes the original GDKX header, never the desktop D3D12 header.
#include <d3d12_xs.h>
#include "../common/scarlett_page_mapping_abi.h"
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
int main() {
    std::puts("PASS: GDKX 261000 memory page mapping enums, layouts, slots and function signatures");
}
