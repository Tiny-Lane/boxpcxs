#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "pc_compat_audio/audio_shared_host.h"

#include <atomic>

namespace {

std::atomic<uint32_t> gAcquires{0u};
std::atomic<uint32_t> gReleases{0u};

uint32_t WINAPI AcquireTimer() noexcept {
    // The final engine should still initialize, but must not release a lease.
    return gAcquires.fetch_add(1u, std::memory_order_relaxed) < 2u ? 1u : 0u;
}

void WINAPI ReleaseTimer() noexcept {
    gReleases.fetch_add(1u, std::memory_order_relaxed);
}

} // namespace

extern "C" __declspec(dllexport) const pc_compat::audio::PcCompatAudioSharedHostV1* WINAPI
PcCompatAudioGetSharedHost(uint32_t version) noexcept {
    using namespace pc_compat::audio;
    static const PcCompatAudioSharedHostV1 table{
        .abiSize = kPcCompatAudioSharedHostV1TimerSize,
        .abiVersion = kPcCompatAudioSharedHostAbiVersion,
        .AcquireTimerResolution1ms = &AcquireTimer,
        .ReleaseTimerResolution1ms = &ReleaseTimer,
    };
    return version == table.abiVersion ? &table : nullptr;
}

extern "C" __declspec(dllexport) uint32_t WINAPI PcCompatTestTimerCalls(BOOL releases) noexcept {
    return (releases ? gReleases : gAcquires).load(std::memory_order_relaxed);
}
