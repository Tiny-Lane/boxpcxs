#include "ngx_runtime_loader.h"

#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <cwctype>

namespace pc_compat::dlss::detail {
namespace {

constexpr uint32_t kNvidiaVendorId = 0x10DEu;

using PfnCreateDXGIFactory1 = HRESULT(WINAPI*)(REFIID riid, void** ppFactory);
using PfnRegOpenKeyExW = LSTATUS(WINAPI*)(HKEY, LPCWSTR, DWORD, REGSAM, PHKEY);
using PfnRegQueryValueExW = LSTATUS(WINAPI*)(HKEY, LPCWSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
using PfnRegCloseKey = LSTATUS(WINAPI*)(HKEY);

std::string WideToAscii(const wchar_t* src) {
    if (src == nullptr || *src == L'\0') {
        return {};
    }
    std::string out;
    for (const wchar_t* p = src; *p != L'\0'; ++p) {
        const wchar_t ch = *p;
        if (ch >= 0x20 && ch <= 0x7E) {
            out.push_back(static_cast<char>(ch));
        } else {
            out.push_back('?');
        }
    }
    return out;
}

std::wstring NormalizeDir(std::wstring path) {
    for (wchar_t& ch : path) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    while (path.size() > 3 && path.back() == L'\\') {
        path.pop_back();
    }
    return path;
}

bool EqualsIgnoreCase(const std::wstring& a, const std::wstring& b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::towlower(a[i]) != std::towlower(b[i])) {
            return false;
        }
    }
    return true;
}

bool DirectoryExists(const std::wstring& path) {
    if (path.empty()) {
        return false;
    }
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool FileExists(const std::wstring& path) {
    if (path.empty()) {
        return false;
    }
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring JoinPath(const std::wstring& base, const wchar_t* rel) {
    if (base.empty()) {
        return rel ? std::wstring(rel) : std::wstring();
    }
    std::wstring joined = base;
    if (joined.back() != L'\\' && joined.back() != L'/') {
        joined.push_back(L'\\');
    }
    if (rel != nullptr) {
        joined.append(rel);
    }
    return joined;
}

std::wstring GetParentDir(const std::wstring& path) {
    const std::wstring norm = NormalizeDir(path);
    const size_t sep = norm.find_last_of(L'\\');
    if (sep == std::wstring::npos || sep == 0) {
        return {};
    }
    if (sep == 2 && norm[1] == L':') {
        return norm.substr(0, 3);
    }
    return norm.substr(0, sep);
}

std::wstring GetModuleDirectory(HMODULE mod) {
    wchar_t buf[MAX_PATH * 4] = {};
    const DWORD len = GetModuleFileNameW(mod, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0 || len >= std::size(buf)) {
        return {};
    }
    return GetParentDir(std::wstring(buf, len));
}

std::wstring GetCurrentModuleDirectory() {
    HMODULE selfMod = nullptr;
    const BOOL ok = GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&GetCurrentModuleDirectory),
        &selfMod);
    if (!ok || selfMod == nullptr) {
        return {};
    }
    return GetModuleDirectory(selfMod);
}

std::wstring GetEnvString(const wchar_t* name) {
    wchar_t buf[MAX_PATH * 4] = {};
    const DWORD len = GetEnvironmentVariableW(name, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0 || len >= std::size(buf)) {
        return {};
    }
    return std::wstring(buf, len);
}

void AppendUniqueExistingDir(std::vector<std::wstring>& out, const std::wstring& candidate) {
    const std::wstring norm = NormalizeDir(candidate);
    if (!DirectoryExists(norm)) {
        return;
    }
    for (const auto& existing : out) {
        if (EqualsIgnoreCase(existing, norm)) {
            return;
        }
    }
    out.push_back(norm);
}

std::wstring QueryNgxCoreRegistryPath() {
    bool loadedAdvapi = false;
    HMODULE advapi = GetModuleHandleW(L"advapi32.dll");
    if (advapi == nullptr) {
        advapi = LoadLibraryW(L"advapi32.dll");
        loadedAdvapi = (advapi != nullptr);
    }
    if (advapi == nullptr) {
        return {};
    }

    const auto regOpenKeyExW = reinterpret_cast<PfnRegOpenKeyExW>(GetProcAddress(advapi, "RegOpenKeyExW"));
    const auto regQueryValueExW = reinterpret_cast<PfnRegQueryValueExW>(GetProcAddress(advapi, "RegQueryValueExW"));
    const auto regCloseKey = reinterpret_cast<PfnRegCloseKey>(GetProcAddress(advapi, "RegCloseKey"));

    std::wstring result;
    if (regOpenKeyExW && regQueryValueExW && regCloseKey) {
        HKEY key = nullptr;
        const wchar_t* subKey = L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore";
        LSTATUS st = regOpenKeyExW(HKEY_LOCAL_MACHINE, subKey, 0, KEY_READ | KEY_WOW64_64KEY, &key);
        if (st != ERROR_SUCCESS) {
            st = regOpenKeyExW(HKEY_LOCAL_MACHINE, subKey, 0, KEY_READ, &key);
        }
        if (st == ERROR_SUCCESS && key != nullptr) {
            DWORD type = 0;
            DWORD bytes = 0;
            if (regQueryValueExW(key, L"FullPath", nullptr, &type, nullptr, &bytes) == ERROR_SUCCESS &&
                (type == REG_SZ || type == REG_EXPAND_SZ) && bytes >= sizeof(wchar_t)) {
                std::vector<wchar_t> raw(bytes / sizeof(wchar_t) + 2, L'\0');
                if (regQueryValueExW(
                        key,
                        L"FullPath",
                        nullptr,
                        &type,
                        reinterpret_cast<LPBYTE>(raw.data()),
                        &bytes) == ERROR_SUCCESS) {
                    std::wstring value(raw.data());
                    if (type == REG_EXPAND_SZ) {
                        wchar_t expanded[MAX_PATH * 4] = {};
                        const DWORD n = ExpandEnvironmentStringsW(
                            value.c_str(), expanded, static_cast<DWORD>(std::size(expanded)));
                        if (n > 0 && n < std::size(expanded)) {
                            value.assign(expanded);
                        }
                    }
                    result = NormalizeDir(value);
                }
            }
            regCloseKey(key);
        }
    }

    if (loadedAdvapi) {
        FreeLibrary(advapi);
    }
    return result;
}

std::wstring FindFileRecursiveBounded(const std::wstring& rootDir, const wchar_t* fileName, int maxDepth) {
    if (maxDepth < 0 || !DirectoryExists(rootDir)) {
        return {};
    }
    const std::wstring direct = JoinPath(rootDir, fileName);
    if (FileExists(direct)) {
        return direct;
    }
    if (maxDepth == 0) {
        return {};
    }

    WIN32_FIND_DATAW fd = {};
    const std::wstring pattern = JoinPath(rootDir, L"*");
    HANDLE hFind = FindFirstFileW(pattern.c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE) {
        return {};
    }
    std::wstring found;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            continue;
        }
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) {
            continue;
        }
        found = FindFileRecursiveBounded(JoinPath(rootDir, fd.cFileName), fileName, maxDepth - 1);
        if (!found.empty()) {
            break;
        }
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);
    return found;
}

template <typename Fn>
Fn ResolveExport(HMODULE mod, const char* name) {
    return reinterpret_cast<Fn>(GetProcAddress(mod, name));
}

} // namespace

void NgxD3D12Api::Unload() {
    if (module != nullptr) {
        FreeLibrary(module);
        module = nullptr;
    }
    loadedPath.clear();
    initExt = nullptr;
    initProjectId = nullptr;
    shutdown = nullptr;
    shutdown1 = nullptr;
    allocateParameters = nullptr;
    getCapabilityParameters = nullptr;
    destroyParameters = nullptr;
    getScratchBufferSize = nullptr;
    createFeature = nullptr;
    evaluateFeature = nullptr;
    releaseFeature = nullptr;
}

AdapterProbeResult QueryDeviceAdapterInfo(ID3D12Device* device) {
    AdapterProbeResult out;
    if (device == nullptr) {
        return out;
    }

    const LUID targetLuid = device->GetAdapterLuid();

    bool loadedDxgi = false;
    HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
    if (dxgi == nullptr) {
        dxgi = LoadLibraryW(L"dxgi.dll");
        loadedDxgi = (dxgi != nullptr);
    }
    if (dxgi == nullptr) {
        return out;
    }

    const auto createFactory1 =
        reinterpret_cast<PfnCreateDXGIFactory1>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
    if (createFactory1 != nullptr) {
        Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
        if (SUCCEEDED(createFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(factory.GetAddressOf()))) &&
            factory) {
            for (UINT idx = 0;; ++idx) {
                Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
                const HRESULT hr = factory->EnumAdapters1(idx, adapter.GetAddressOf());
                if (hr == DXGI_ERROR_NOT_FOUND) {
                    break;
                }
                if (FAILED(hr) || !adapter) {
                    continue;
                }
                DXGI_ADAPTER_DESC1 desc = {};
                if (FAILED(adapter->GetDesc1(&desc))) {
                    continue;
                }
                if (desc.AdapterLuid.LowPart == targetLuid.LowPart &&
                    desc.AdapterLuid.HighPart == targetLuid.HighPart) {
                    out.queried = true;
                    out.vendorId = desc.VendorId;
                    out.deviceId = desc.DeviceId;
                    out.isSoftware = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u;
                    out.isNvidia = (!out.isSoftware) && (desc.VendorId == kNvidiaVendorId);
                    out.adapterName = WideToAscii(desc.Description);
                    break;
                }
            }
        }
    }

    if (loadedDxgi) {
        FreeLibrary(dxgi);
    }
    return out;
}

std::vector<std::wstring> BuildDlssSearchDirectories(const std::wstring& extraDir) {
    std::vector<std::wstring> dirs;

    if (!extraDir.empty()) {
        AppendUniqueExistingDir(dirs, extraDir);
    }
    const std::wstring envDir = GetEnvString(L"PC_COMPAT_DLSS_DIR");
    if (!envDir.empty()) {
        AppendUniqueExistingDir(dirs, envDir);
    }

    const std::wstring exeDir = GetModuleDirectory(nullptr);
    const std::wstring modDir = GetCurrentModuleDirectory();
    const std::wstring exeParent = GetParentDir(exeDir);
    const std::wstring exeGrandParent = GetParentDir(exeParent);
    const std::wstring modParent = GetParentDir(modDir);
    const std::wstring modGrandParent = GetParentDir(modParent);

    AppendUniqueExistingDir(dirs, exeDir);
    AppendUniqueExistingDir(dirs, modDir);
    AppendUniqueExistingDir(dirs, JoinPath(exeDir, L"bin"));
    AppendUniqueExistingDir(dirs, JoinPath(modDir, L"bin"));
    AppendUniqueExistingDir(dirs, JoinPath(exeParent, L"bin"));
    AppendUniqueExistingDir(dirs, JoinPath(modParent, L"bin"));
    AppendUniqueExistingDir(dirs, JoinPath(exeDir, L"third_party\\dlss"));
    AppendUniqueExistingDir(dirs, JoinPath(modDir, L"third_party\\dlss"));
    AppendUniqueExistingDir(dirs, JoinPath(exeParent, L"third_party\\dlss"));
    AppendUniqueExistingDir(dirs, JoinPath(modParent, L"third_party\\dlss"));
    AppendUniqueExistingDir(dirs, JoinPath(exeGrandParent, L"third_party\\dlss"));
    AppendUniqueExistingDir(dirs, JoinPath(modGrandParent, L"third_party\\dlss"));

    const std::wstring ngxRegPath = QueryNgxCoreRegistryPath();
    if (!ngxRegPath.empty()) {
        AppendUniqueExistingDir(dirs, ngxRegPath);
    }

    wchar_t sysDir[MAX_PATH] = {};
    const UINT sysLen = GetSystemDirectoryW(sysDir, static_cast<UINT>(std::size(sysDir)));
    if (sysLen > 0 && sysLen < std::size(sysDir)) {
        AppendUniqueExistingDir(dirs, std::wstring(sysDir, sysLen));
    }

    return dirs;
}

std::wstring FindFileInDirectories(const std::vector<std::wstring>& dirs, const wchar_t* fileName) {
    if (fileName == nullptr || *fileName == L'\0') {
        return {};
    }
    for (const auto& dir : dirs) {
        const std::wstring candidate = JoinPath(dir, fileName);
        if (FileExists(candidate)) {
            return candidate;
        }
    }
    return {};
}

std::wstring FindDlssSnippetDll(const std::vector<std::wstring>& dirs) {
    std::wstring found = FindFileInDirectories(dirs, L"nvngx_dlss.dll");
    if (!found.empty()) {
        return found;
    }
    const std::wstring programData = GetEnvString(L"ProgramData");
    if (!programData.empty()) {
        const std::wstring otaDir = JoinPath(programData, L"NVIDIA\\NGX\\models\\dlss");
        found = FindFileRecursiveBounded(otaDir, L"nvngx_dlss.dll", 3);
    }
    return found;
}

bool LoadNgxCoreRuntime(const std::vector<std::wstring>& dirs, NgxD3D12Api& outApi, std::string& outError) {
    outApi.Unload();

    std::vector<std::wstring> candidates;
    for (const auto& dir : dirs) {
        const std::wstring p = JoinPath(dir, L"_nvngx.dll");
        if (FileExists(p)) {
            candidates.push_back(p);
        }
    }

    if (candidates.empty()) {
        outError = "_nvngx.dll not found in application directories or NVIDIA NGXCore driver store";
        return false;
    }

    DWORD lastErr = ERROR_SUCCESS;
    for (const auto& path : candidates) {
        HMODULE mod = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (mod == nullptr) {
            mod = LoadLibraryW(path.c_str());
        }
        if (mod == nullptr) {
            lastErr = GetLastError();
            continue;
        }

        NgxD3D12Api api;
        api.module = mod;
        api.loadedPath = path;
        api.initExt = ResolveExport<PFN_NVSDK_NGX_D3D12_Init_Ext>(mod, "NVSDK_NGX_D3D12_Init_Ext");
        api.initProjectId = ResolveExport<PFN_NVSDK_NGX_D3D12_Init_ProjectID>(mod, "NVSDK_NGX_D3D12_Init_ProjectID");
        api.shutdown = ResolveExport<PFN_NVSDK_NGX_D3D12_Shutdown>(mod, "NVSDK_NGX_D3D12_Shutdown");
        api.shutdown1 = ResolveExport<PFN_NVSDK_NGX_D3D12_Shutdown1>(mod, "NVSDK_NGX_D3D12_Shutdown1");
        api.allocateParameters =
            ResolveExport<PFN_NVSDK_NGX_D3D12_AllocateParameters>(mod, "NVSDK_NGX_D3D12_AllocateParameters");
        api.getCapabilityParameters =
            ResolveExport<PFN_NVSDK_NGX_D3D12_GetCapabilityParameters>(mod, "NVSDK_NGX_D3D12_GetCapabilityParameters");
        api.destroyParameters =
            ResolveExport<PFN_NVSDK_NGX_D3D12_DestroyParameters>(mod, "NVSDK_NGX_D3D12_DestroyParameters");
        api.getScratchBufferSize =
            ResolveExport<PFN_NVSDK_NGX_D3D12_GetScratchBufferSize>(mod, "NVSDK_NGX_D3D12_GetScratchBufferSize");
        api.createFeature = ResolveExport<PFN_NVSDK_NGX_D3D12_CreateFeature>(mod, "NVSDK_NGX_D3D12_CreateFeature");
        api.evaluateFeature = ResolveExport<PFN_NVSDK_NGX_D3D12_EvaluateFeature>(mod, "NVSDK_NGX_D3D12_EvaluateFeature");
        api.releaseFeature = ResolveExport<PFN_NVSDK_NGX_D3D12_ReleaseFeature>(mod, "NVSDK_NGX_D3D12_ReleaseFeature");

        if (api.IsComplete()) {
            outApi = std::move(api);
            outError.clear();
            return true;
        }
        api.Unload();
        outError = "_nvngx.dll loaded but missing required NVSDK_NGX_D3D12_* exports";
    }

    if (outError.empty()) {
        char msg[128] = {};
        std::snprintf(msg, sizeof(msg), "Failed to load _nvngx.dll (Win32 error %lu)", static_cast<unsigned long>(lastErr));
        outError = msg;
    }
    return false;
}

std::wstring ResolveWritableNgxDataPath() {
    wchar_t tmp[MAX_PATH * 2] = {};
    const DWORD len = GetTempPathW(static_cast<DWORD>(std::size(tmp)), tmp);
    if (len > 0 && len < std::size(tmp)) {
        const std::wstring dir = JoinPath(NormalizeDir(std::wstring(tmp, len)), L"pc_compat_ngx");
        CreateDirectoryW(dir.c_str(), nullptr);
        if (DirectoryExists(dir)) {
            return dir;
        }
        return NormalizeDir(std::wstring(tmp, len));
    }
    const std::wstring exeDir = GetModuleDirectory(nullptr);
    if (!exeDir.empty()) {
        return exeDir;
    }
    return L".";
}

std::string FormatNgxResult(NVSDK_NGX_Result result) {
    switch (result) {
        case NVSDK_NGX_Result_Success: return "Success";
        case NVSDK_NGX_Result_Fail: return "Fail";
        case NVSDK_NGX_Result_FAIL_FeatureNotSupported: return "FeatureNotSupported";
        case NVSDK_NGX_Result_FAIL_PlatformError: return "PlatformError";
        case NVSDK_NGX_Result_FAIL_FeatureAlreadyExists: return "FeatureAlreadyExists";
        case NVSDK_NGX_Result_FAIL_FeatureNotFound: return "FeatureNotFound";
        case NVSDK_NGX_Result_FAIL_InvalidParameter: return "InvalidParameter";
        case NVSDK_NGX_Result_FAIL_ScratchBufferTooSmall: return "ScratchBufferTooSmall";
        case NVSDK_NGX_Result_FAIL_NotInitialized: return "NotInitialized";
        case NVSDK_NGX_Result_FAIL_UnsupportedInputFormat: return "UnsupportedInputFormat";
        case NVSDK_NGX_Result_FAIL_RWFlagMissing: return "RWFlagMissing";
        case NVSDK_NGX_Result_FAIL_MissingInput: return "MissingInput";
        case NVSDK_NGX_Result_FAIL_UnableToInitializeFeature: return "UnableToInitializeFeature";
        case NVSDK_NGX_Result_FAIL_OutOfDate: return "OutOfDate";
        case NVSDK_NGX_Result_FAIL_OutOfGPUMemory: return "OutOfGPUMemory";
        case NVSDK_NGX_Result_FAIL_UnsupportedFormat: return "UnsupportedFormat";
        case NVSDK_NGX_Result_FAIL_UnableToWriteToAppDataPath: return "UnableToWriteToAppDataPath";
        case NVSDK_NGX_Result_FAIL_UnsupportedParameter: return "UnsupportedParameter";
        case NVSDK_NGX_Result_FAIL_Denied: return "Denied";
        case NVSDK_NGX_Result_FAIL_NotImplemented: return "NotImplemented";
        default: break;
    }
    char buf[48] = {};
    std::snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned int>(result));
    return std::string(buf);
}

} // namespace pc_compat::dlss::detail
