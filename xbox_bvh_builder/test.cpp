#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include "../d3d12_xs/hwrt/scarlett_hwrt.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (false)

namespace {

using CtorFn = void*(__stdcall*)(void*, void*, bool);
using DtorFn = void(__stdcall*)(void*);
using SetMortonFn = void(__stdcall*)(void*, bool);
using PrebuildFn = void(__stdcall*)(
    void*,
    const pc_compat::hwrt::XboxBuildInputs*,
    const void*,
    pc_compat::hwrt::XboxPrebuildInfo*);
using RehydrateBatchedFn = HRESULT(__stdcall*)(
    void*, void*, uint32_t, const pc_compat::hwrt::XboxBuildDesc*);
using ValidateFn = HRESULT(__stdcall*)(
    void*, const pc_compat::hwrt::XboxBuildDesc*);
using QueryApiFn = const pc_compat::hwrt::BoxPcXsHwRtApiV1*(__stdcall*)() noexcept;
using D3D12CreateDeviceFn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);

HMODULE TryLoadD3D12XsSibling()
{
    wchar_t exePath[MAX_PATH]{};
    const DWORD len = ::GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
    std::wstring dir;
    if (len > 0u && len < std::size(exePath)) {
        dir.assign(exePath, len);
        const size_t slash = dir.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            dir.resize(slash + 1u);
        } else {
            dir.clear();
        }
    }
    const std::wstring candidates[] = {
        dir + L"..\\..\\d3d12_xs\\build_ninja\\d3d12_xs.dll",
        dir + L"..\\..\\bin\\d3d12_xs.dll",
        dir + L"d3d12_xs.dll",
        L"d3d12_xs.dll",
    };
    for (const auto& path : candidates) {
        if (HMODULE mod = ::LoadLibraryW(path.c_str())) {
            return mod;
        }
    }
    return nullptr;
}

int TestRealGpuDxr11Init(FARPROC const procs[12])
{
    HMODULE sysD3d12 = ::LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!sysD3d12) {
        std::puts("SKIP: system d3d12.dll unavailable for real-GPU DXR 1.1 test");
        return 0;
    }
    const auto createDevice = reinterpret_cast<D3D12CreateDeviceFn>(
        ::GetProcAddress(sysD3d12, "D3D12CreateDevice"));
    CHECK(createDevice != nullptr);

    Microsoft::WRL::ComPtr<ID3D12Device> device;
    if (FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf()))) || !device) {
        std::puts("SKIP: D3D12CreateDevice failed (no hardware adapter available)");
        ::FreeLibrary(sysD3d12);
        return 0;
    }

    D3D12_FEATURE_DATA_D3D12_OPTIONS5 opts5{};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &opts5, sizeof(opts5))) ||
        opts5.RaytracingTier < D3D12_RAYTRACING_TIER_1_1) {
        std::puts("SKIP: adapter does not support DXR Tier 1.1");
        device.Reset();
        ::FreeLibrary(sysD3d12);
        return 0;
    }

    // Force fresh FXC /O3 /WX compile of all internal HWRT compute shaders.
    ::SetEnvironmentVariableW(L"PC_COMPAT_D3D12_HW_RT", L"1");
    ::SetEnvironmentVariableW(L"PC_COMPAT_PSO_CACHE_DIR", nullptr);

    HMODULE d3d12Xs = TryLoadD3D12XsSibling();
    if (!d3d12Xs) {
        std::puts("SKIP: d3d12_xs.dll not found beside build tree for real-GPU HWRT integration test");
        device.Reset();
        ::FreeLibrary(sysD3d12);
        return 0;
    }

    const auto queryApi = reinterpret_cast<QueryApiFn>(
        ::GetProcAddress(d3d12Xs, "BoxPcXsHwRtQueryApiV1"));
    CHECK(queryApi != nullptr);
    const auto* api = queryApi();
    CHECK(api != nullptr);
    CHECK(api->version == pc_compat::hwrt::kBoxPcXsHwRtApiVersion);
    CHECK(api->structSize >= sizeof(pc_compat::hwrt::BoxPcXsHwRtApiV1));
    CHECK(api->queryReady != nullptr);
    CHECK(api->releaseDevice != nullptr);

    alignas(8) uint64_t storage[3]{};
    void* returned = reinterpret_cast<CtorFn>(procs[0])(storage, device.Get(), false);
    CHECK(returned == static_cast<void*>(storage));

    uint64_t dummyTlasGpuVa = 0ull;
    const bool ready = api->queryReady(device.Get(), &dummyTlasGpuVa);
    CHECK(ready);
    CHECK(dummyTlasGpuVa != 0ull);

    pc_compat::hwrt::XboxBuildInputs tlasInputs{};
    tlasInputs.kind = 0u; // TOP_LEVEL
    tlasInputs.numDescs = 1024u;
    pc_compat::hwrt::XboxPrebuildInfo tlasInfo{};
    reinterpret_cast<PrebuildFn>(procs[3])(storage, &tlasInputs, nullptr, &tlasInfo);
    CHECK(tlasInfo.resultDataMaxSize > 256ull);
    CHECK(tlasInfo.scratchDataSize >= 256ull);
    CHECK(tlasInfo.updateScratchDataSize >= 256ull);

    reinterpret_cast<DtorFn>(procs[1])(storage);
    api->releaseDevice(device.Get());
    device.Reset();

    std::printf(
        "PASS: Real-GPU DXR 1.1 HWRT pipelines + dummy TLAS (gpuVa=0x%llX, tlas1024=%llu B)\n",
        static_cast<unsigned long long>(dummyTlasGpuVa),
        static_cast<unsigned long long>(tlasInfo.resultDataMaxSize));
    return 0;
}

} // namespace

int main()
{
    HMODULE mod = ::LoadLibraryW(L"XboxBvhBuilder.dll");
    CHECK(mod != nullptr);

    const char* const kExports[12] = {
        "??0XboxBvhBuilder@@QEAA@PEAUID3D12Device11@@_N@Z",
        "??1XboxBvhBuilder@@QEAA@XZ",
        "?Set64BitMortonCodes@XboxBvhBuilder@@QEAAX_N@Z",
        "?GetRaytracingAccelerationStructurePrebuildInfo@XboxBvhBuilder@@QEAAXPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS@@PEBUD3D12XBOX_XDXR_STREAM_DESC@@PEAUD3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO@@@Z",
        "?BuildRaytracingAccelerationStructure@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList4@@PEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@IPEBUD3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC@@@Z",
        "?BuildRaytracingAccelerationStructureBatched2X@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList6@@IPEBUD3D12XBOX_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_BATCHED_DESC2@@@Z",
        "?CopyRaytracingAccelerationStructure@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList4@@_K1W4D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE@@@Z",
        "?RehydrateRaytracingAccelerationStructureBatched2X@XboxBvhBuilder@@QEAAJPEAUID3D12GraphicsCommandList8@@IPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@PEB_K@Z",
        "?RehydrateRaytracingAccelerationStructureBatchedX@XboxBvhBuilder@@QEAAJPEAUID3D12GraphicsCommandList8@@IPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@@Z",
        "?RehydrateRaytracingAccelerationStructureX@XboxBvhBuilder@@QEAAJPEAUID3D12Device11@@PEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@@Z",
        "?ValidateRehydrateAccelerationStructureBuildDesc@XboxBvhBuilder@@QEAAJPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@@Z",
        "?CpuValidateResultX@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList4@@PEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@@Z",
    };

    FARPROC procs[12]{};
    for (int i = 0; i < 12; ++i) {
        procs[i] = ::GetProcAddress(mod, kExports[i]);
        CHECK(procs[i] != nullptr);
    }

    alignas(8) uint64_t storage[3]{0x1111111111111111ull, 0x2222222222222222ull, 0x3333333333333333ull};
    void* returned = reinterpret_cast<CtorFn>(procs[0])(storage, nullptr, false);
    CHECK(returned == static_cast<void*>(storage));
    CHECK(storage[0] == 0ull && storage[1] == 0ull && storage[2] == 0ull);

    reinterpret_cast<SetMortonFn>(procs[2])(storage, true);

    pc_compat::hwrt::XboxBuildInputs inputs{};
    inputs.kind = 0u; // TLAS
    inputs.numDescs = 4u;
    pc_compat::hwrt::XboxPrebuildInfo info{};
    reinterpret_cast<PrebuildFn>(procs[3])(storage, &inputs, nullptr, &info);
    // Standalone (no host API loaded): sizes are honestly zero, and only the
    // trivial zero-descriptor rehydrate succeeds.
    CHECK(info.resultDataMaxSize == 0ull && info.scratchDataSize == 0ull &&
          info.updateScratchDataSize == 0ull);

    CHECK(reinterpret_cast<RehydrateBatchedFn>(procs[8])(storage, nullptr, 0u, nullptr) == S_OK);
    CHECK(reinterpret_cast<ValidateFn>(procs[10])(storage, nullptr) == E_INVALIDARG);

    storage[0] = 0xDEADBEEFull;
    reinterpret_cast<DtorFn>(procs[1])(storage);
    CHECK(storage[0] == 0ull && storage[1] == 0ull && storage[2] == 0ull);

    std::puts("PASS: XboxBvhBuilder.dll exports, ABI struct sizes, and standalone lifecycle");

    const int hwrtRc = TestRealGpuDxr11Init(procs);
    if (hwrtRc != 0) {
        return hwrtRc;
    }

    ::FreeLibrary(mod);
    return 0;
}
