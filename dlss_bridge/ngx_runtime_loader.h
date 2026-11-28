#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <string>
#include <vector>

#include "../third_party/dlss/ngx_d3d12_abi.h"

namespace pc_compat::dlss::detail {

struct AdapterProbeResult {
    bool queried = false;
    bool isNvidia = false;
    bool isSoftware = false;
    uint32_t vendorId = 0;
    uint32_t deviceId = 0;
    std::string adapterName;
};

struct NgxD3D12Api {
    HMODULE module = nullptr;
    std::wstring loadedPath;

    PFN_NVSDK_NGX_D3D12_Init_Ext initExt = nullptr;
    PFN_NVSDK_NGX_D3D12_Init_ProjectID initProjectId = nullptr;
    PFN_NVSDK_NGX_D3D12_Shutdown shutdown = nullptr;
    PFN_NVSDK_NGX_D3D12_Shutdown1 shutdown1 = nullptr;
    PFN_NVSDK_NGX_D3D12_AllocateParameters allocateParameters = nullptr;
    PFN_NVSDK_NGX_D3D12_GetCapabilityParameters getCapabilityParameters = nullptr;
    PFN_NVSDK_NGX_D3D12_DestroyParameters destroyParameters = nullptr;
    PFN_NVSDK_NGX_D3D12_GetScratchBufferSize getScratchBufferSize = nullptr;
    PFN_NVSDK_NGX_D3D12_CreateFeature createFeature = nullptr;
    PFN_NVSDK_NGX_D3D12_EvaluateFeature evaluateFeature = nullptr;
    PFN_NVSDK_NGX_D3D12_ReleaseFeature releaseFeature = nullptr;

    bool IsComplete() const {
        return module != nullptr &&
            (initExt != nullptr || initProjectId != nullptr) &&
            (shutdown1 != nullptr || shutdown != nullptr) &&
            allocateParameters != nullptr &&
            getCapabilityParameters != nullptr &&
            destroyParameters != nullptr &&
            createFeature != nullptr &&
            evaluateFeature != nullptr &&
            releaseFeature != nullptr;
    }

    void Unload();
};

AdapterProbeResult QueryDeviceAdapterInfo(ID3D12Device* device);
std::vector<std::wstring> BuildDlssSearchDirectories(const std::wstring& extraDir);
std::wstring FindFileInDirectories(const std::vector<std::wstring>& dirs, const wchar_t* fileName);
std::wstring FindDlssSnippetDll(const std::vector<std::wstring>& dirs);
bool LoadNgxCoreRuntime(const std::vector<std::wstring>& dirs, NgxD3D12Api& outApi, std::string& outError);
std::wstring ResolveWritableNgxDataPath();
std::string FormatNgxResult(NVSDK_NGX_Result result);

} // namespace pc_compat::dlss::detail
