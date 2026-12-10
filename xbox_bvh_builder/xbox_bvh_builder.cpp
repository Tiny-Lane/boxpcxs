#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include "../d3d12_xs/hwrt/scarlett_hwrt.h"

#include <atomic>
#include <cstdint>
#include <cstring>

namespace {

using QueryApiFn = const pc_compat::hwrt::BoxPcXsHwRtApiV1*(__stdcall*)() noexcept;

std::atomic<const pc_compat::hwrt::BoxPcXsHwRtApiV1*> g_cachedApi{nullptr};

const pc_compat::hwrt::BoxPcXsHwRtApiV1* TryResolveHostApi() noexcept
{
    if (const auto* cached = g_cachedApi.load(std::memory_order_acquire)) {
        return cached;
    }

    const wchar_t* const candidates[] = {L"d3d12_xs.dll", L"d3d12.dll"};
    for (const wchar_t* name : candidates) {
        HMODULE mod = ::GetModuleHandleW(name);
        if (!mod) continue;
        const auto queryFn = reinterpret_cast<QueryApiFn>(
            ::GetProcAddress(mod, "BoxPcXsHwRtQueryApiV1"));
        if (!queryFn) continue;
        const auto* api = queryFn();
        if (api &&
            api->version == pc_compat::hwrt::kBoxPcXsHwRtApiVersion &&
            api->structSize >= sizeof(pc_compat::hwrt::BoxPcXsHwRtApiV1)) {
            g_cachedApi.store(api, std::memory_order_release);
            return api;
        }
    }
    return nullptr;
}

} // namespace

extern "C" {

void* __stdcall XboxBvhBuilder_Ctor(void* self, void* xboxDevice, bool rehydrateOnly) noexcept
{
    if (self) {
        std::memset(self, 0, 24u);
    }
    if (const auto* api = TryResolveHostApi(); api && api->onBuilderCreated) {
        api->onBuilderCreated(xboxDevice, rehydrateOnly);
    }
    return self;
}

void __stdcall XboxBvhBuilder_Dtor(void* self) noexcept
{
    if (self) {
        std::memset(self, 0, 24u);
    }
    if (const auto* api = TryResolveHostApi(); api && api->onBuilderDestroyed) {
        api->onBuilderDestroyed();
    }
}

void __stdcall XboxBvhBuilder_Set64BitMortonCodes(void* /*self*/, bool /*enable*/) noexcept
{
}

void __stdcall XboxBvhBuilder_GetPrebuildInfo(
    void* /*self*/,
    const pc_compat::hwrt::XboxBuildInputs* inputs,
    const void* streamDesc,
    pc_compat::hwrt::XboxPrebuildInfo* outInfo) noexcept
{
    if (!outInfo) {
        return;
    }
    if (const auto* api = TryResolveHostApi(); api && api->getPrebuildInfo) {
        api->getPrebuildInfo(inputs, streamDesc, outInfo);
        return;
    }
    // No host implementation: report zero sizes instead of fabricated ones.
    outInfo->resultDataMaxSize = 0ull;
    outInfo->scratchDataSize = 0ull;
    outInfo->updateScratchDataSize = 0ull;
}

void __stdcall XboxBvhBuilder_BuildSingle(
    void* /*self*/,
    void* xboxCmdList,
    const pc_compat::hwrt::XboxBuildDesc* desc,
    uint32_t numPostbuild,
    const pc_compat::hwrt::XboxPostbuildDesc* postbuild) noexcept
{
    if (const auto* api = TryResolveHostApi(); api && api->buildSingle) {
        api->buildSingle(xboxCmdList, desc, numPostbuild, postbuild);
    }
}

void __stdcall XboxBvhBuilder_BuildBatched2(
    void* /*self*/,
    void* xboxCmdList,
    uint32_t numDescs,
    const pc_compat::hwrt::XboxBatchedBuildDesc2* descs) noexcept
{
    if (const auto* api = TryResolveHostApi(); api && api->buildBatched2) {
        api->buildBatched2(xboxCmdList, numDescs, descs);
    }
}

void __stdcall XboxBvhBuilder_CopyAs(
    void* /*self*/,
    void* xboxCmdList,
    uint64_t destVa,
    uint64_t srcVa,
    uint32_t mode) noexcept
{
    if (const auto* api = TryResolveHostApi(); api && api->copyAs) {
        api->copyAs(xboxCmdList, destVa, srcVa, mode);
    }
}

HRESULT __stdcall XboxBvhBuilder_RehydrateBatched2(
    void* /*self*/,
    void* xboxCmdList,
    uint32_t numDescs,
    const pc_compat::hwrt::XboxBuildDesc* descs,
    const uint64_t* srcVas) noexcept
{
    if (const auto* api = TryResolveHostApi(); api && api->rehydrateBatched2) {
        return api->rehydrateBatched2(xboxCmdList, numDescs, descs, srcVas);
    }
    return numDescs == 0u ? S_OK : E_NOTIMPL;
}

HRESULT __stdcall XboxBvhBuilder_RehydrateBatched(
    void* self,
    void* xboxCmdList,
    uint32_t numDescs,
    const pc_compat::hwrt::XboxBuildDesc* descs) noexcept
{
    return XboxBvhBuilder_RehydrateBatched2(self, xboxCmdList, numDescs, descs, nullptr);
}

HRESULT __stdcall XboxBvhBuilder_RehydrateCpu(
    void* /*self*/,
    void* /*xboxDevice*/,
    const pc_compat::hwrt::XboxBuildDesc* desc) noexcept
{
    if (!desc) {
        return E_INVALIDARG;
    }
    return E_NOTIMPL;
}

HRESULT __stdcall XboxBvhBuilder_ValidateRehydrate(
    void* /*self*/,
    const pc_compat::hwrt::XboxBuildDesc* desc) noexcept
{
    if (!desc) {
        return E_INVALIDARG;
    }
    return E_NOTIMPL;
}

void __stdcall XboxBvhBuilder_CpuValidate(
    void* /*self*/,
    void* /*xboxCmdList*/,
    const pc_compat::hwrt::XboxBuildDesc* desc) noexcept
{
    if (!desc) {
        return;
    }
}

} // extern "C"

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID /*reserved*/) noexcept
{
    if (reason == DLL_PROCESS_ATTACH) {
        ::DisableThreadLibraryCalls(hinst);
    }
    return TRUE;
}
