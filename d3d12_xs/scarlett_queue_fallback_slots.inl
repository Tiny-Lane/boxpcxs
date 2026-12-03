// Missing CommandQueue entries; page mapping slots remain owned by memory audit.
SCARLETT_QUEUE_FALLBACK(0x040, D3D12CommandQueue_Function_Table, UpdateTileMappings, void, const void*, UINT, const void*, const void*, const void*, UINT, const void*, const void*, const void*, UINT)
SCARLETT_QUEUE_FALLBACK(0x048, D3D12CommandQueue_Function_Table, CopyTileMappings, void, const void*, const void*, const void*, const void*, const void*, UINT)
SCARLETT_QUEUE_FALLBACK(0x070, D3D12CommandQueue_Function_Table, InsertGpuMarker, void, UINT8, const void*, UINT)
SCARLETT_QUEUE_FALLBACK(0x078, D3D12CommandQueue_Function_Table, InsertTimingMarker, void, UINT8)
SCARLETT_QUEUE_FALLBACK(0x0D0, D3D12CommandQueue_Function_Table, InvalidateGraphicsTLBX, void)
SCARLETT_QUEUE_FALLBACK(0x0D8, D3D12CommandQueue_Function_Table, KickoffX, void)
SCARLETT_QUEUE_FALLBACK(0x0E8, D3D12CommandQueue_Function_Table, CopyPageMappingsX, HRESULT, D3D12_GPU_VIRTUAL_ADDRESS, UINT, const void*, D3D12_GPU_VIRTUAL_ADDRESS, UINT, UINT)
SCARLETT_QUEUE_FALLBACK(0x0F0, D3D12CommandQueue_Function_Table, ClearPageMappingsX, HRESULT, D3D12_GPU_VIRTUAL_ADDRESS, UINT, UINT)
