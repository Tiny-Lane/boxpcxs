// Compile with the Xbox SDK and the desktop shim in separate translation units.
// The SDK side intentionally never includes the shim's ABI declarations.
#include <array>
#include <cstddef>
#include <type_traits>

#ifdef BOXPCXS_SDK_ABI_ORACLE
#include <d3d12_xs.h>

static_assert(sizeof(void*) == 8);
static_assert(D3D12_SDK_VERSION == 0x00020004u);
static_assert(sizeof(D3D12XBOX_CREATE_DEVICE_PARAMETERS) == 80);
static_assert(sizeof(D3D12XBOX_COMMAND_QUEUE_DESC) == 16);
static_assert(offsetof(D3D12XBOX_COMMAND_QUEUE_DESC, Flags) == 4);
static_assert(offsetof(D3D12XBOX_COMMAND_QUEUE_DESC, EngineOrPipeIndex) == 8);
static_assert(offsetof(D3D12XBOX_COMMAND_QUEUE_DESC, QueueIndex) == 12);
static_assert(sizeof(D3D12XBOX_COMMAND_LIST_DESC) == 16);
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
#endif
