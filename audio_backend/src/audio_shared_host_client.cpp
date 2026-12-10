#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "pc_compat_audio/audio_shared_host.h"
#include "../../common/win32_module_pinning.h"

namespace pc_compat::audio {

bool OffloadTapToMixBusEnabledFromEnv() noexcept {
    const DWORD savedError = GetLastError();
    wchar_t value[8]{};
    const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_AUDIO_TAP_OFFLOAD", value, ARRAYSIZE(value));
    SetLastError(savedError);
    return len == 1u && value[0] == L'1';
}

const PcCompatAudioSharedHostV1* ResolveProcessSharedAudioHost() noexcept {
    static std::atomic<const PcCompatAudioSharedHostV1*> provider{nullptr};
    if (const auto* cached = provider.load(std::memory_order_acquire)) return cached;

    HMODULE module = nullptr;
    if (!GetModuleHandleExW(0, L"AcpHal.dll", &module)) return nullptr;

    // Hold an ordinary loader reference while querying the table. Pin the module
    // before publishing the table so client streams can outlive that reference.
    const auto getter = reinterpret_cast<PFN_PcCompatAudioGetSharedHost>(
        GetProcAddress(module, "PcCompatAudioGetSharedHost"));
    const auto* shared = getter ? getter(kPcCompatAudioSharedHostAbiVersion) : nullptr;
    if (shared && shared->abiVersion == kPcCompatAudioSharedHostAbiVersion &&
        shared->abiSize >= kPcCompatAudioSharedHostV1BaseSize &&
        pc_compat::PinModuleContainingAddress(module)) {
        provider.store(shared, std::memory_order_release);
    } else {
        shared = nullptr;
    }
    FreeLibrary(module);
    return shared;
}

} // namespace pc_compat::audio
