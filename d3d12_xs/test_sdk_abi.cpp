// Compile with the Xbox SDK and the desktop shim in separate translation units.
// The SDK side intentionally never includes the shim's ABI declarations.
#include <array>
#include <cstddef>
#include <type_traits>

#ifdef BOXPCXS_SDK_ABI_ORACLE
#include <d3d12_xs.h>
#include <xg_xs.h>

static_assert(sizeof(void*) == 8);
static_assert(D3D12_SDK_VERSION == 0x00020004u);
static_assert(sizeof(D3D12XBOX_CREATE_DEVICE_PARAMETERS) == 80);
static_assert(sizeof(D3D12XBOX_COMMAND_QUEUE_DESC) == 16);
static_assert(offsetof(D3D12XBOX_COMMAND_QUEUE_DESC, Flags) == 4);
static_assert(offsetof(D3D12XBOX_COMMAND_QUEUE_DESC, EngineOrPipeIndex) == 8);
static_assert(offsetof(D3D12XBOX_COMMAND_QUEUE_DESC, QueueIndex) == 12);
static_assert(sizeof(D3D12XBOX_COMMAND_LIST_DESC) == 16);
static_assert(std::is_same_v<decltype(D3D12_RAYTRACING_GEOMETRY_AABBS_DESC::AABBCount), UINT64>);
static_assert(offsetof(D3D12_RAYTRACING_GEOMETRY_DESC, AABBs) == 0x08);
static_assert(sizeof(D3D12_RAYTRACING_GEOMETRY_DESC) == 0x38);
static_assert(sizeof(D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC) == 0x30);
static_assert(sizeof(D3D12XBOX_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_BATCHED_DESC2) == 0x50);
static_assert(sizeof(D3D12XBOX_SYNC_PARAMS) == 24);
static_assert(alignof(D3D12XBOX_SYNC_PARAMS) == 8);
static_assert(offsetof(D3D12XBOX_SYNC_PARAMS, SyncFlags) == 0);
static_assert(offsetof(D3D12XBOX_SYNC_PARAMS, ControlFlags) == 4);
static_assert(offsetof(D3D12XBOX_SYNC_PARAMS, BaseAddress) == 8);
static_assert(offsetof(D3D12XBOX_SYNC_PARAMS, SizeInBytes) == 16);
static_assert(sizeof(D3D12XBOX_FRAME_STATISTICS) == 56);
static_assert(alignof(D3D12XBOX_FRAME_STATISTICS) == 8);
static_assert(sizeof(D3D12XBOX_FRAME_INTERVAL_STATISTICS) == 12);
static_assert(sizeof(D3D12XBOX_FRAME_EVENT_STATISTICS) == 48);
static_assert(sizeof(D3D12XBOX_INPUT_STATISTICS) == 32);
static_assert(sizeof(D3D12XBOX_RENDER_STATISTICS) == 24);
static_assert(sizeof(D3D12XBOX_PRESENT_STATISTICS) == 48);
static_assert(sizeof(D3D12XBOX_DISPLAY_STATISTICS) == 32);
static_assert(sizeof(D3D12XBOX_POWERSCALING_STATISTICS) == 24);
static_assert(offsetof(D3D12XBOX_FRAME_STATISTICS, Present) == 8);
static_assert(offsetof(D3D12XBOX_PRESENT_STATISTICS, PresentQueueTime) == 16);
static_assert(offsetof(D3D12XBOX_DISPLAY_STATISTICS, FlipTime) == 16);
static_assert(D3D12XBOX_FRAME_STATISTICS_TYPE_PRESENT == 0x1000);
static_assert(D3D12XBOX_FRAME_STATISTICS_TYPE_DISPLAY == 0x10000);

using Q = D3D12CommandQueue_Function_Table;
using L = D3D12GraphicsCommandList6_Function_Table;
static_assert(sizeof(Q) == 38 * 8);
static_assert(sizeof(L) == 146 * 8);
static_assert(sizeof(D3D12GraphicsCommandList8_Function_Table) == 150 * 8);
static_assert(sizeof(D3D12Device11_Function_Table) == 139 * 8);
static_assert(sizeof(D3D12Resource2_Function_Table) == 20 * 8);
static_assert(sizeof(D3D12DescriptorHeap_Function_Table) == 12 * 8);
static_assert(sizeof(D3D12Fence1_Function_Table) == 13 * 8);
static_assert(offsetof(Q, GetClockCalibration) == 0x98);
static_assert(offsetof(Q, PIXGpuCaptureNextFrame) == 0xA0);
static_assert(offsetof(Q, PIXGpuBeginCapture) == 0xA8);
static_assert(offsetof(Q, PIXGpuEndCapture) == 0xB0);
static_assert(offsetof(Q, SetHDRToneMapperX) == 0x108);
static_assert(offsetof(Q, EnableLiveDebuggingX) == 0x120);
static_assert(offsetof(D3D12GraphicsCommandList_Function_Table, FlushPipelineX) == 0x228);
static_assert(offsetof(D3D12GraphicsCommandList_Function_Table, SetPixelShaderDepthForceZOrderX) == 0x258);
static_assert(std::is_same_v<decltype(D3D12GraphicsCommandList_Function_Table::SetPixelShaderDepthForceZOrderX),
    void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, BOOL)>);
static_assert(D3D12XBOX_COMMAND_LIST_RESET_FLAGS_FORCE_HIGH_PRECISION_GUARDBAND == 8u);
static_assert(offsetof(D3D12Device_Function_Table, CreateDerivedGraphicsPipelineStateX) == 0x1B8);
static_assert(std::is_same_v<decltype(D3D12Device_Function_Table::CreateDerivedGraphicsPipelineStateX),
    HRESULT (STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12PipelineState*, UINT,
        const D3D12XBOX_DERIVED_GRAPHICS_STATE_DESC*, REFIID, void**)>);
static_assert(offsetof(D3D12GraphicsCommandList_Function_Table, DriverHintX) == 0x328);
static_assert(std::is_same_v<decltype(D3D12GraphicsCommandList_Function_Table::DriverHintX),
    UINT64 (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT64, UINT64)>);
static_assert(offsetof(L, Write32BitValueBottomOfPipe2X) == 0x448);
static_assert(offsetof(L, Write64BitValueBottomOfPipe2X) == 0x450);
static_assert(std::is_same_v<decltype(Q::PIXGpuCaptureNextFrame), HRESULT (STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, LPCWSTR)>);
static_assert(std::is_same_v<decltype(Q::PIXGpuBeginCapture), HRESULT (STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, LPCWSTR)>);
static_assert(std::is_same_v<decltype(Q::PIXGpuEndCapture), HRESULT (STDMETHODCALLTYPE*)(ID3D12CommandQueue*)>);
static_assert(std::is_same_v<decltype(Q::SetHDRToneMapperX), HRESULT (STDMETHODCALLTYPE*)(ID3D12CommandQueue*, ID3D12Resource*)>);
static_assert(std::is_same_v<decltype(Q::EnableLiveDebuggingX), HRESULT (STDMETHODCALLTYPE*)(ID3D12CommandQueue*, D3D12XBOX_LIVE_DEBUGGING_PARAMETERS*)>);
static_assert(std::is_same_v<decltype(D3D12GraphicsCommandList_Function_Table::FlushPipelineX),
    void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, D3D12XBOX_FLUSH, D3D12_GPU_VIRTUAL_ADDRESS, SIZE_T)>);
static_assert(std::is_same_v<decltype(L::Write32BitValueBottomOfPipe2X),
    void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList6*, D3D12_GPU_VIRTUAL_ADDRESS, UINT, D3D12XBOX_SYNC_FLAGS, D3D12XBOX_SYNC_CONTROL_FLAGS, D3D12XBOX_WRITE_VALUE_BOP_FLAGS)>);
static_assert(std::is_same_v<decltype(L::Write64BitValueBottomOfPipe2X),
    void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList6*, D3D12_GPU_VIRTUAL_ADDRESS, UINT64, D3D12XBOX_SYNC_FLAGS, D3D12XBOX_SYNC_CONTROL_FLAGS, D3D12XBOX_WRITE_VALUE_BOP_FLAGS)>);
static_assert(offsetof(Q, SignalX) == 0xC8);
static_assert(offsetof(Q, GetDesc) == 0xE0);
static_assert(offsetof(Q, Signal2X) == 0x110);
static_assert(offsetof(Q, ExecuteCommandLists2X) == 0x118);
static_assert(offsetof(Q, WaitX) == 0x128);
static_assert(offsetof(L, SyncTopOfPipeX) == 0x418);
static_assert(offsetof(L, SyncBottomOfPipeX) == 0x420);
static_assert(offsetof(L, ResourceBarrierX) == 0x460);
static_assert(offsetof(D3D12Fence1_Function_Table, GetGpuAddressX) == 0x60);
static_assert(offsetof(D3D12DescriptorHeap_Function_Table, GetDesc) == 0x40);

using Sync = void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList6*,
    D3D12XBOX_SYNC_FLAGS, D3D12XBOX_SYNC_CONTROL_FLAGS, D3D12_GPU_VIRTUAL_ADDRESS, SIZE_T);
static_assert(std::is_same_v<decltype(L::SyncTopOfPipeX), Sync>);
static_assert(std::is_same_v<decltype(L::SyncBottomOfPipeX), Sync>);
static_assert(std::is_same_v<decltype(Q::GetDesc),
    void (STDMETHODCALLTYPE*)(ID3D12CommandQueue*, D3D12_COMMAND_QUEUE_DESC*)>);
static_assert(std::is_same_v<decltype(Q::Signal2X),
    HRESULT (STDMETHODCALLTYPE*)(ID3D12CommandQueue*, ID3D12Fence*, UINT64,
        D3D12XBOX_SYNC_PARAMS*, D3D12XBOX_SYNC_PARAMS*)>);
static_assert(std::is_same_v<decltype(Q::WaitX),
    HRESULT (STDMETHODCALLTYPE*)(ID3D12CommandQueue*, ID3D12Fence*, UINT64, D3D12XBOX_SYNC_PARAMS*)>);
static_assert(std::is_same_v<decltype(D3D12Fence1_Function_Table::GetGpuAddressX),
    D3D12_GPU_VIRTUAL_ADDRESS (STDMETHODCALLTYPE*)(ID3D12Fence1*)>);
static_assert(D3D12XBOX_COMMAND_QUEUE_FLAG_PRIORITY_MASK == 0x0F000000u);
static_assert(D3D12XBOX_COMMAND_QUEUE_FLAG_PRIORITY_LOWEST == 0x08000000u);
static_assert(D3D12XBOX_COMMAND_QUEUE_FLAG_PRIORITY_LOWER == 0x0A000000u);
static_assert(D3D12XBOX_COMMAND_QUEUE_FLAG_PRIORITY_LOW == 0x0D000000u);
static_assert(D3D12XBOX_COMMAND_QUEUE_FLAG_PRIORITY_MEDIUM == 0);
static_assert(D3D12XBOX_COMMAND_QUEUE_FLAG_PRIORITY_HIGH == 0x03000000u);
static_assert(D3D12XBOX_COMMAND_QUEUE_FLAG_PRIORITY_HIGHER == 0x05000000u);
static_assert(D3D12XBOX_COMMAND_QUEUE_FLAG_PRIORITY_HIGHEST == 0x07000000u);
static_assert(sizeof(D3D12XBOX_SYNC_FLAGS) == 4);
static_assert(sizeof(D3D12XBOX_SYNC_CONTROL_FLAGS) == 4);
static_assert(D3D12XBOX_SYNC_FLAG_TOP_MASK == 0xE702DFFFu);
static_assert(D3D12XBOX_SYNC_FLAG_BOP_MASK == 0x98FEDF70u);
static_assert((D3D12XBOX_SYNC_CONTROL_FLAG_TOP_SELECT_ENGINE_PFP |
    D3D12XBOX_SYNC_CONTROL_FLAG_TOP_SELECT_ENGINE_CE |
    D3D12XBOX_SYNC_CONTROL_FLAG_IDLE_SELECT_ENGINE_PFP |
    D3D12XBOX_SYNC_CONTROL_FLAG_CPDMA_SELECT_ENGINE_PFP |
    D3D12XBOX_SYNC_CONTROL_FLAG_GCR_SEQUENCE_FORWARD |
    D3D12XBOX_SYNC_CONTROL_FLAG_GCR_SEQUENCE_REVERSE) == 0xE1030000u);
static_assert((D3D12XBOX_FLUSH_TOP_MASK | D3D12XBOX_FLUSH_BOP_MASK |
    D3D12XBOX_FLUSH_IDLE) == 0xEFFE7C7Du);
static_assert(D3D12XBOX_FLUSH_RANGE_ALL == 0xFFFFFFFFFF00ull);
static_assert(std::is_same_v<decltype(Q::SignalX),
    HRESULT (STDMETHODCALLTYPE*)(ID3D12CommandQueue*, ID3D12Fence*, UINT64, D3D12XBOX_FLUSH)>);
static_assert(offsetof(D3D12GraphicsCommandList_Function_Table, ResourceBarrier) == 0xD0);
static_assert(std::is_same_v<decltype(D3D12GraphicsCommandList_Function_Table::ResourceBarrier),
    D3D12XBOX_RESOURCE_BARRIER_ACTIONS (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_RESOURCE_BARRIER*)>);
static_assert(sizeof(D3D12XBOX_RESOURCE_BARRIER_ACTIONS) == 8);
static_assert(sizeof(D3D12XBOX_RESOURCE_BARRIER_SUMMARY_ACTIONS) == 56);
static_assert(offsetof(D3D12XBOX_RESOURCE_BARRIER_SUMMARY_ACTIONS, SyncBottomOfPipe) == 0);
static_assert(offsetof(D3D12XBOX_RESOURCE_BARRIER_SUMMARY_ACTIONS, SyncTopOfPipe) == 24);
static_assert(offsetof(D3D12XBOX_RESOURCE_BARRIER_SUMMARY_ACTIONS, Supplemental) == 48);
static_assert(D3D12XBOX_RESOURCE_BARRIER_FLAG_PREVENT_PIPELINE_FLUSH == 0x00010000u);
static_assert(D3D12XBOX_RESOURCE_BARRIER_SHARED_FLAG_PREVENT_PIPELINE_SYNC == 0x00010000u);
static_assert(D3D12XBOX_WAIT_FLAG_NONE == 0u &&
              D3D12XBOX_WAIT_FLAG_SELECT_ENGINE_PFP == 1u &&
              D3D12XBOX_WAIT_FLAG_SELECT_ENGINE_CE == 2u);
static_assert(D3D12XBOX_WRITE_VALUE_BOP_FLAG_NONE == 0u &&
              D3D12XBOX_WRITE_VALUE_BOP_FLAG_GPU_TIMESTAMP == 1u &&
              D3D12XBOX_WRITE_VALUE_BOP_FLAG_SYSTEM_TIMESTAMP == 2u);
static_assert(D3D12_QUERY_TYPE_OCCLUSION == 0 && D3D12_QUERY_TYPE_BINARY_OCCLUSION == 1 &&
              D3D12_QUERY_TYPE_TIMESTAMP == 2 && D3D12_QUERY_TYPE_PIPELINE_STATISTICS == 3 &&
              D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0 == 4 && D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3 == 7 &&
              D3D12XBOX_QUERY_TYPE_PREDICATION_STATUS == 12);
static_assert(D3D12_QUERY_HEAP_TYPE_OCCLUSION == 0 && D3D12_QUERY_HEAP_TYPE_TIMESTAMP == 1 &&
              D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS == 2 && D3D12_QUERY_HEAP_TYPE_SO_STATISTICS == 3 &&
              D3D12_QUERY_HEAP_TYPE_COPY_QUEUE_TIMESTAMP == 5 &&
              D3D12XBOX_QUERY_HEAP_TYPE_DMA_TIMESTAMP == 7 &&
              D3D12XBOX_QUERY_HEAP_TYPE_OCCLUSION_NO_SYNC == 9 &&
              D3D12XBOX_QUERY_HEAP_TYPE_TIMESTAMP_NO_SYNC == 10 &&
              D3D12XBOX_QUERY_HEAP_TYPE_DMA_TIMESTAMP_NO_SYNC == 11);
static_assert(D3D12_COMMAND_LIST_TYPE_DIRECT == 0 && D3D12_COMMAND_LIST_TYPE_BUNDLE == 1 &&
              D3D12_COMMAND_LIST_TYPE_COMPUTE == 2 && D3D12_COMMAND_LIST_TYPE_COPY == 3 &&
              D3D12XBOX_COMMAND_LIST_TYPE_DMA == 16);
static_assert(D3D12_BARRIER_LAYOUT_UNDEFINED == 0xFFFFFFFFu &&
              D3D12_BARRIER_LAYOUT_COMMON == 0 &&
              D3D12_BARRIER_LAYOUT_VIDEO_QUEUE_COMMON == 30 &&
              D3D12_BARRIER_LAYOUT_PRESENT == 31 &&
              D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_GENERIC_READ_COMPUTE_QUEUE_ACCESSIBLE == 32);
static_assert(D3D12_TEXTURE_BARRIER_FLAG_NONE == 0u &&
              D3D12_TEXTURE_BARRIER_FLAG_DISCARD == 0x1u);
static_assert(D3D12_BARRIER_TYPE_GLOBAL == 0 &&
              D3D12_BARRIER_TYPE_TEXTURE == 1 &&
              D3D12_BARRIER_TYPE_BUFFER == 2);
static_assert(D3D12_BARRIER_SYNC_NONE == 0x0u &&
              D3D12_BARRIER_SYNC_ALL == 0x1u &&
              D3D12_BARRIER_SYNC_COMPUTE_SHADING == 0x80u &&
              D3D12_BARRIER_SYNC_EXECUTE_INDIRECT == 0x800u &&
              D3D12_BARRIER_SYNC_SPLIT == 0x80000000u);
static_assert(D3D12_BARRIER_ACCESS_COMMON == 0x0u &&
              D3D12_BARRIER_ACCESS_RENDER_TARGET == 0x8u &&
              D3D12_BARRIER_ACCESS_UNORDERED_ACCESS == 0x10u &&
              D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE == 0x20u &&
              D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT == 0x200u &&
              D3D12_BARRIER_ACCESS_COPY_DEST == 0x400u &&
              D3D12_BARRIER_ACCESS_RESOLVE_DEST == 0x1000u &&
              D3D12_BARRIER_ACCESS_NO_ACCESS == 0x80000000u);

using CL = D3D12GraphicsCommandList_Function_Table;
static_assert(offsetof(CL, BeginQuery) == 0xE0);
static_assert(offsetof(CL, EndQuery) == 0xE8);
static_assert(offsetof(CL, ResolveQueryData) == 0xF0);
static_assert(offsetof(CL, SetPredication) == 0xF8);
static_assert(offsetof(CL, ClearDepthStencilView) == 0x198);
static_assert(offsetof(CL, ClearRenderTargetView) == 0x1A0);
static_assert(offsetof(CL, ClearUnorderedAccessViewUint) == 0x1A8);
static_assert(offsetof(CL, ClearUnorderedAccessViewFloat) == 0x1B0);
static_assert(offsetof(CL, DiscardResource) == 0x1B8);
static_assert(offsetof(CL, Write32BitValueBottomOfPipeX) == 0x238);
static_assert(offsetof(CL, Write64BitValueBottomOfPipeX) == 0x240);
static_assert(offsetof(CL, Wait32BitValueX) == 0x248);
static_assert(offsetof(CL, Wait64BitValueX) == 0x250);
static_assert(std::is_same_v<decltype(CL::Write32BitValueBottomOfPipeX),
    void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, D3D12_GPU_VIRTUAL_ADDRESS, UINT,
        D3D12XBOX_FLUSH, D3D12XBOX_WRITE_VALUE_BOP_FLAGS)>);
static_assert(std::is_same_v<decltype(CL::Write64BitValueBottomOfPipeX),
    void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, D3D12_GPU_VIRTUAL_ADDRESS, UINT64,
        D3D12XBOX_FLUSH, D3D12XBOX_WRITE_VALUE_BOP_FLAGS)>);
static_assert(std::is_same_v<decltype(CL::Wait32BitValueX),
    void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, D3D12_GPU_VIRTUAL_ADDRESS,
        D3D12_COMPARISON_FUNC, UINT, UINT, D3D12XBOX_WAIT_FLAGS)>);
static_assert(std::is_same_v<decltype(CL::Wait64BitValueX),
    void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, D3D12_GPU_VIRTUAL_ADDRESS,
        D3D12_COMPARISON_FUNC, UINT64, D3D12XBOX_WAIT_FLAGS)>);
static_assert(offsetof(D3D12GraphicsCommandList5_Function_Table, RSSetShadingRate) == 0x3F0);
static_assert(std::is_same_v<decltype(L::ResourceBarrierX),
    void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList6*, UINT, const D3D12_RESOURCE_BARRIER*,
        D3D12XBOX_RESOURCE_BARRIER_SHARED_FLAGS, D3D12XBOX_RESOURCE_BARRIER_SUMMARY_ACTIONS*)>);
static_assert(offsetof(L, SetShaderScratchSpaceX) == 0x468);
static_assert(offsetof(L, OMSetSampleMaskX) == 0x470);
static_assert(std::is_same_v<decltype(L::OMSetSampleMaskX),
    void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList6*, UINT64)>);
static_assert(offsetof(D3D12GraphicsCommandList7_Function_Table, Barrier) == 0x490);
static_assert(std::is_same_v<decltype(D3D12GraphicsCommandList7_Function_Table::Barrier),
    void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList7*, UINT32, const D3D12_BARRIER_GROUP*)>);

// GDKX 261000 gen9/xg_xs.h struct & enum layout oracle.
static_assert(sizeof(XG_RESOURCE_DESC) == 0x38);
static_assert(offsetof(XG_RESOURCE_DESC, Width) == 0x10);
static_assert(offsetof(XG_RESOURCE_DESC, DepthOrArraySize) == 0x1C);
static_assert(offsetof(XG_RESOURCE_DESC, Layout) == 0x2C);
static_assert(sizeof(XG_RESOURCE_LAYOUT) == 0x1B40);
static_assert(offsetof(XG_RESOURCE_LAYOUT, Plane) == 0x18);
static_assert(offsetof(XG_RESOURCE_LAYOUT, Dimension) == 0x1B38);
static_assert(sizeof(XG_PLANE_LAYOUT) == 0x6C8);
static_assert(offsetof(XG_PLANE_LAYOUT, MipLayout) == 0x38);
static_assert(sizeof(XG_MIPLEVEL_LAYOUT) == 0x70);
static_assert(offsetof(XG_MIPLEVEL_LAYOUT, SwizzleMode) == 0x48);
static_assert(offsetof(XG_MIPLEVEL_LAYOUT, IsMipTail) == 0x64);
static_assert(sizeof(XG_PACKED_MIP_DESC) == 12);
static_assert(sizeof(XG_TILE_SHAPE) == 12);
static_assert(sizeof(XG_SUBRESOURCE_TILING) == 12);
static_assert(sizeof(XG_DESCRIPTOR_TEXTURE_VIEW) == 32);
static_assert(sizeof(XG_SWIZZLE_PATTERN_INFO) == 16);
static_assert(XG_TEXTURE_LAYOUT_ROW_MAJOR == 1 &&
              XG_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE == 2 &&
              XG_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE == 3 &&
              XG_TEXTURE_LAYOUT_SWIZZLE_MODE_LINEAR == 0x100u);

// Distinguish pointer, scalar and floating-point register/stack classes.
// Descriptor handles are the only by-value aggregate in this fallback
// manifest; check the aggregate's x64 passing size separately.
template<class T>
constexpr unsigned AbiClass()
{
    if constexpr (std::is_void_v<T>) return 0;
    else if constexpr (std::is_pointer_v<T> || std::is_reference_v<T>) return 1;
    else if constexpr (std::is_integral_v<T> || std::is_enum_v<T>) return 10 + sizeof(T);
    else if constexpr (std::is_floating_point_v<T>) return 20 + sizeof(T);
    else {
        static_assert(std::is_same_v<T, D3D12_GPU_DESCRIPTOR_HANDLE> || std::is_same_v<T, D3D12_CPU_DESCRIPTOR_HANDLE>);
        static_assert(sizeof(T) == 8 && alignof(T) == 8 && std::is_trivially_copyable_v<T>);
        return 18;
    }
}
template<class Fn> struct AbiSignature;
template<class Result, class... Args>
struct AbiSignature<Result (STDMETHODCALLTYPE*)(Args...)> {
    static constexpr std::array<unsigned, 1 + sizeof...(Args)> classes{
        AbiClass<Result>(), AbiClass<Args>()...};
};
template<class Result, class... Args>
using ExpectedAbiSignature = AbiSignature<Result (STDMETHODCALLTYPE*)(const void*, Args...)>;
#define SCARLETT_LIST_FALLBACK(Slot, SdkTable, Name, ...) \
    static_assert(offsetof(SdkTable, Name) == Slot); \
    static_assert(AbiSignature<decltype(SdkTable::Name)>::classes == \
        ExpectedAbiSignature<__VA_ARGS__>::classes);
#define SCARLETT_LIST_DEPRECATED(Slot, SdkTable, Name) \
    static_assert(offsetof(SdkTable, Name) == Slot); \
    static_assert(std::is_same_v<decltype(SdkTable::Name), void (STDMETHODCALLTYPE*)()>);
#include "scarlett_list_fallback_slots.inl"
#undef SCARLETT_LIST_DEPRECATED
#undef SCARLETT_LIST_FALLBACK
#define SCARLETT_DEVICE_FALLBACK(Slot, SdkTable, Name, ...) \
    static_assert(offsetof(SdkTable, Name) == Slot); \
    static_assert(AbiSignature<decltype(SdkTable::Name)>::classes == ExpectedAbiSignature<__VA_ARGS__>::classes);
#include "scarlett_device_fallback_slots.inl"
#undef SCARLETT_DEVICE_FALLBACK
#define SCARLETT_QUEUE_FALLBACK(Slot, SdkTable, Name, ...) \
    static_assert(offsetof(SdkTable, Name) == Slot); \
    static_assert(AbiSignature<decltype(SdkTable::Name)>::classes == ExpectedAbiSignature<__VA_ARGS__>::classes);
#include "scarlett_queue_fallback_slots.inl"
#undef SCARLETT_QUEUE_FALLBACK

static_assert(offsetof(D3D12Device1_Function_Table, SetEventOnMultipleFenceCompletion) == 0x2A0);
static_assert(std::is_same_v<decltype(D3D12Device1_Function_Table::SetEventOnMultipleFenceCompletion),
    HRESULT (STDMETHODCALLTYPE*)(ID3D12Device1*, ID3D12Fence* const*, const UINT64*, UINT,
        D3D12_MULTIPLE_FENCE_WAIT_FLAGS, HANDLE)>);
static_assert(D3D12_MULTIPLE_FENCE_WAIT_FLAG_ALL == 0 && D3D12_MULTIPLE_FENCE_WAIT_FLAG_ANY == 1);
static_assert(sizeof(D3D12_RESOURCE_DESC) == 56);
static_assert(sizeof(D3D12_RESOURCE_DESC1) == 64);
static_assert(offsetof(D3D12_RESOURCE_DESC1, SamplerFeedbackMipRegion) == 52);
static_assert(DXGI_FORMAT_SAMPLER_FEEDBACK_MIN_MIP_OPAQUE == 187);
static_assert(DXGI_FORMAT_SAMPLER_FEEDBACK_MIP_REGION_USED_OPAQUE == 188);
static_assert(D3D12XBOX_REQ_TEXTURE1D_NON_RT_ARRAY_AXIS_DIMENSION == 8192);
static_assert(D3D12XBOX_REQ_TEXTURE2D_NON_RT_ARRAY_AXIS_DIMENSION == 8192);
static_assert(offsetof(D3D12Device_Function_Table, CreatePlacedResourceX) == 0x160);
static_assert(std::is_same_v<decltype(D3D12Device_Function_Table::CreatePlacedResourceX),
    HRESULT (STDMETHODCALLTYPE*)(ID3D12Device*, D3D12_GPU_VIRTUAL_ADDRESS,
        const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**)>);
static_assert(offsetof(D3D12Device10_Function_Table, CreateCommittedResource3) == 0x3F8);
static_assert(std::is_same_v<decltype(D3D12Device10_Function_Table::CreateCommittedResource3),
    HRESULT (STDMETHODCALLTYPE*)(ID3D12Device10*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
        const D3D12_RESOURCE_DESC1*, D3D12_BARRIER_LAYOUT, const D3D12_CLEAR_VALUE*,
        ID3D12ProtectedResourceSession*, UINT, DXGI_FORMAT*, REFIID, void**)>);
static_assert(offsetof(D3D12Device11_Function_Table, CreatePlacedResourceX1) == 0x428);
static_assert(std::is_same_v<decltype(D3D12Device11_Function_Table::CreatePlacedResourceX1),
    HRESULT (STDMETHODCALLTYPE*)(ID3D12Device11*, D3D12_GPU_VIRTUAL_ADDRESS,
        const D3D12_RESOURCE_DESC1*, D3D12_BARRIER_LAYOUT, const D3D12_CLEAR_VALUE*, REFIID, void**)>);
static_assert(sizeof(D3D12_RESOURCE_ALLOCATION_INFO) == 16);
static_assert(sizeof(D3D12_RESOURCE_ALLOCATION_INFO1) == 24);
static_assert(offsetof(D3D12Device4_Function_Table, GetResourceAllocationInfo1) == 0x2F8);
static_assert(std::is_same_v<decltype(D3D12Device4_Function_Table::GetResourceAllocationInfo1),
    D3D12_RESOURCE_ALLOCATION_INFO (STDMETHODCALLTYPE*)(ID3D12Device4*, UINT, UINT,
        const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_ALLOCATION_INFO1*)>);
static_assert(offsetof(D3D12Device8_Function_Table, GetResourceAllocationInfo2) == 0x360);
static_assert(std::is_same_v<decltype(D3D12Device8_Function_Table::GetResourceAllocationInfo2),
    D3D12_RESOURCE_ALLOCATION_INFO (STDMETHODCALLTYPE*)(ID3D12Device8*, UINT, UINT,
        const D3D12_RESOURCE_DESC1*, D3D12_RESOURCE_ALLOCATION_INFO1*)>);
static_assert(sizeof(D3D12XBOX_SERIALIZE_GRAPHICS_PIPELINE_STATE) == 128);
static_assert(sizeof(D3D12XBOX_SERIALIZE_COMPUTE_PIPELINE_STATE) == 32);
static_assert(sizeof(D3D12XBOX_GPU_HARDWARE_CONFIGURATION) == 16);
static_assert(offsetof(D3D12XBOX_GPU_HARDWARE_CONFIGURATION, HardwareVersion) == 8);
static_assert(sizeof(D3D12XBOX_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_OFFLINE_STATISTICS_DESC) == 28);
#define CHECK_SPECIAL_DEVICE(Slot, SdkTable, Name, ...) \
    static_assert(offsetof(SdkTable, Name) == Slot); \
    static_assert(AbiSignature<decltype(SdkTable::Name)>::classes == ExpectedAbiSignature<__VA_ARGS__>::classes);
CHECK_SPECIAL_DEVICE(0x1C0, D3D12Device_Function_Table, SerializeGraphicsPipelineStateX, HRESULT, const void*, UINT, void*)
CHECK_SPECIAL_DEVICE(0x210, D3D12Device_Function_Table, SerializeComputePipelineStateX, HRESULT, const void*, UINT, void*)
CHECK_SPECIAL_DEVICE(0x220, D3D12Device_Function_Table, GetGpuHardwareConfigurationX, void, void*)
CHECK_SPECIAL_DEVICE(0x310, D3D12Device5_Function_Table, EnumerateMetaCommands, HRESULT, UINT*, void*)
CHECK_SPECIAL_DEVICE(0x318, D3D12Device5_Function_Table, EnumerateMetaCommandParameters, HRESULT, REFGUID, UINT, UINT*, UINT*, void*)
CHECK_SPECIAL_DEVICE(0x330, D3D12Device5_Function_Table, GetRaytracingAccelerationStructurePrebuildInfo, void, const void*, void*)
CHECK_SPECIAL_DEVICE(0x338, D3D12Device5_Function_Table, CheckDriverMatchingIdentifier, UINT, UINT, const void*)
CHECK_SPECIAL_DEVICE(0x348, D3D12Device6_Function_Table, SetBackgroundProcessingMode, HRESULT, UINT, UINT, HANDLE, BOOL*)
CHECK_SPECIAL_DEVICE(0x380, D3D12Device8_Function_Table, GetCopyableFootprints1, void, const void*, UINT, UINT, UINT64, void*, UINT*, UINT64*, UINT64*)
CHECK_SPECIAL_DEVICE(0x3A0, D3D12Device8_Function_Table, GetRaytracingAccelerationStructurePrebuildInfoX, void, const void*, const void*, void*)
CHECK_SPECIAL_DEVICE(0x450, D3D12Device11_Function_Table, QueryBVHStatsCPUX, HRESULT, const void*, void*)
#undef CHECK_SPECIAL_DEVICE
#else
#include "d3d12_xs_abi.h"
#include "scarlett_frame_timing.h"
#include "../common/rdna2/xg_xs_abi.h"
#include "../xcrdapi/dstorage_xs_abi.h"

using namespace pc_compat;
static_assert(kScarlettSyncTopMask == 0xE702DFFFu);
static_assert(kScarlettSyncBottomMask == 0x98FEDF70u);
static_assert(kScarlettSyncControlMask == 0xE1030000u);
static_assert(kScarlettFlushMask == 0xEFFE7C7Du);
static_assert(kScarlettFlushRangeAll == 0xFFFFFFFFFF00ull);
static_assert(sizeof(void*) == 8);
static_assert(sizeof(D3D12XBOX_CREATE_DEVICE_PARAMETERS) == 80);
static_assert(sizeof(ScarlettCommandQueueDesc) == 16);
static_assert(offsetof(ScarlettCommandQueueDesc, flags) == 4);
static_assert(offsetof(ScarlettCommandQueueDesc, engineOrPipeIndex) == 8);
static_assert(offsetof(ScarlettCommandQueueDesc, queueIndex) == 12);
static_assert(sizeof(ScarlettCommandListDesc) == 16);
static_assert(std::is_same_v<decltype(D3D12_RAYTRACING_GEOMETRY_AABBS_DESC::AABBCount), UINT64>);
static_assert(sizeof(ScarlettResourceBarrierSyncParams) == 24);
static_assert(alignof(ScarlettResourceBarrierSyncParams) == 8);
static_assert(offsetof(ScarlettResourceBarrierSyncParams, syncFlags) == 0);
static_assert(offsetof(ScarlettResourceBarrierSyncParams, controlFlags) == 4);
static_assert(offsetof(ScarlettResourceBarrierSyncParams, baseAddress) == 8);
static_assert(offsetof(ScarlettResourceBarrierSyncParams, sizeBytes) == 16);
static_assert(sizeof(ScarlettFrameStatistics) == 56);
static_assert(alignof(ScarlettFrameStatistics) == 8);
static_assert(sizeof(ScarlettFrameIntervalStatistics) == 12);
static_assert(sizeof(ScarlettFrameEventStatistics) == 48);
static_assert(sizeof(ScarlettInputStatistics) == 32);
static_assert(sizeof(ScarlettRenderStatistics) == 24);
static_assert(sizeof(ScarlettPresentStatistics) == 48);
static_assert(sizeof(ScarlettDisplayStatistics) == 32);
static_assert(sizeof(ScarlettPowerScalingStatistics) == 24);
static_assert(offsetof(ScarlettFrameStatistics, present) == 8);
static_assert(offsetof(ScarlettPresentStatistics, presentQueueTime) == 16);
static_assert(offsetof(ScarlettDisplayStatistics, flipTime) == 16);
static_assert(ScarlettFrameTiming::StatisticsPresent == 0x1000);
static_assert(ScarlettFrameTiming::StatisticsDisplay == 0x10000);
constexpr bool QueuePriorityMapping()
{
    INT priority = -1;
    for (UINT code : {0u, 8u, 10u, 13u}) {
        if (FAILED(MapScarlettQueuePriority(code << 24u, 0, priority)) ||
            priority != D3D12_COMMAND_QUEUE_PRIORITY_NORMAL) return false;
    }
    for (UINT code : {3u, 5u, 7u}) {
        if (FAILED(MapScarlettQueuePriority(code << 24u, 0, priority)) ||
            priority != D3D12_COMMAND_QUEUE_PRIORITY_HIGH) return false;
    }
    return MapScarlettQueuePriority(1u << 24u, 0, priority) == E_INVALIDARG &&
        MapScarlettQueuePriority(7u << 24u, D3D12_COMMAND_QUEUE_PRIORITY_GLOBAL_REALTIME, priority) == E_INVALIDARG;
}
static_assert(QueuePriorityMapping());

// Shim xg_xs_abi.h & dstorage_xs_abi.h parity checks against GDKX 261000 oracle.
static_assert(sizeof(XG_RESOURCE_DESC) == 0x38 && offsetof(XG_RESOURCE_DESC, Width) == 0x10 &&
              offsetof(XG_RESOURCE_DESC, ArraySize) == 0x1C && offsetof(XG_RESOURCE_DESC, EncodedSwizzle) == 0x2C);
static_assert(sizeof(XG_RESOURCE_LAYOUT) == 0x1B40 && offsetof(XG_RESOURCE_LAYOUT, Plane) == 0x18 &&
              offsetof(XG_RESOURCE_LAYOUT, Dimension) == 0x1B38);
static_assert(sizeof(XG_PLANE_LAYOUT) == 0x6C8 && offsetof(XG_PLANE_LAYOUT, MipLayout) == 0x38);
static_assert(sizeof(XG_MIPLEVEL_LAYOUT) == 0x70 && offsetof(XG_MIPLEVEL_LAYOUT, SwizzleMode) == 0x48 &&
              offsetof(XG_MIPLEVEL_LAYOUT, IsMipTail) == 0x64);
static_assert(sizeof(XG_PACKED_MIP_DESC) == 12 && sizeof(XG_TILE_SHAPE) == 12 &&
              sizeof(XG_SUBRESOURCE_TILING) == 12 && sizeof(XG_DESCRIPTOR_TEXTURE_VIEW) == 32 &&
              sizeof(XG_SWIZZLE_PATTERN_INFO) == 16);

static_assert(sizeof(DSTORAGE_QUEUE_OPTIONS) == 8);
static_assert(sizeof(DSTORAGE_QUEUE_DESC) == 24 && offsetof(DSTORAGE_QUEUE_DESC, Name) == 16);
static_assert(sizeof(DSTORAGE_QUEUE_DESC1) == 32 && offsetof(DSTORAGE_QUEUE_DESC1, Options) == 24);
static_assert(sizeof(DSTORAGE_QUEUE_INFO) == 32 && offsetof(DSTORAGE_QUEUE_INFO, EmptySlotCount) == 24);
static_assert(sizeof(DSTORAGE_QUEUE_INFO1) == 40 && offsetof(DSTORAGE_QUEUE_INFO1, EmptySlotCount) == 32);
static_assert(sizeof(DSTORAGE_REQUEST_OPTIONS) == 8);
static_assert(sizeof(DSTORAGE_REQUEST) == 72 && offsetof(DSTORAGE_REQUEST, DestinationSize) == 24 &&
              offsetof(DSTORAGE_REQUEST, SourceSize) == 48 && offsetof(DSTORAGE_REQUEST, Name) == 64);
static_assert(sizeof(DSTORAGE_PRIORITY_STATS) == 48 &&
              offsetof(DSTORAGE_PRIORITY_STATS, TotalRequestSourceByteCount) == 32);
static_assert(sizeof(DSTORAGE_STATS) == 256 &&
              offsetof(DSTORAGE_STATS, CurrentOpenVirtualDiskCount) == 192 &&
              offsetof(DSTORAGE_STATS, ErrorCount) == 252);
constexpr bool ShimGuidEq(const GUID& a, const GUID& b) noexcept
{
    if (a.Data1 != b.Data1 || a.Data2 != b.Data2 || a.Data3 != b.Data3) return false;
    for (int i = 0; i < 8; ++i) {
        if (a.Data4[i] != b.Data4[i]) return false;
    }
    return true;
}
static_assert(ShimGuidEq(__uuidof(IDStorageFileX), XboxStorageFileXIid));
static_assert(ShimGuidEq(__uuidof(IDStorageStatusArrayX), XboxStorageStatusArrayIid));
static_assert(ShimGuidEq(__uuidof(IDStorageQueueX), XboxStorageQueueXIid));
static_assert(ShimGuidEq(__uuidof(IDStorageQueueX1), XboxStorageQueueX1Iid));
static_assert(ShimGuidEq(__uuidof(IDStorageQueueX2), XboxStorageQueueX2Iid));
static_assert(ShimGuidEq(__uuidof(IDStorageFactoryX), XboxStorageFactoryXIid));
static_assert(ShimGuidEq(__uuidof(IDStorageFactoryX1), XboxStorageFactoryX1Iid));
static_assert(ShimGuidEq(__uuidof(IDStorageFactoryX2), XboxStorageFactoryX2Iid));
#endif
