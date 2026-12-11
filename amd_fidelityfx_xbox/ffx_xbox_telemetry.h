#pragma once

#include <atomic>
#include <string>

#include "ffx_xbox_abi.h"

namespace pc_compat::ffx_xbox {

struct TelemetryCounters {
    std::atomic<uint32_t> attached{0};
    std::atomic<uint64_t> createSdkOk{0};
    std::atomic<uint64_t> createFallbackOk{0};
    std::atomic<uint64_t> createFail{0};
    std::atomic<uint64_t> destroyOk{0};
    std::atomic<uint64_t> queryOk{0};
    std::atomic<uint64_t> configureOk{0};
    std::atomic<uint64_t> dispatchSdkOk{0};
    std::atomic<uint64_t> dispatchFallbackOk{0};
    std::atomic<uint64_t> dispatchBypassOk{0};
    std::atomic<uint64_t> dispatchReactiveOk{0};
    std::atomic<uint64_t> dispatchFail{0};
    std::atomic<uint64_t> unwrappedDevices{0};
    std::atomic<uint64_t> unwrappedCmdLists{0};
    std::atomic<uint64_t> unwrappedResources{0};
    std::atomic<uint64_t> scratchOutputCopies{0};
    std::atomic<uint64_t> strippedXboxDescs{0};
    std::atomic<uint32_t> lastError{0};
    std::atomic<const char*> lastFailStage{"none"};
    std::atomic<uint32_t> lastRenderW{0};
    std::atomic<uint32_t> lastRenderH{0};
    std::atomic<uint32_t> lastDisplayW{0};
    std::atomic<uint32_t> lastDisplayH{0};
    std::atomic<uint32_t> lastDepthFmt{0};
    std::atomic<uint32_t> hasDepth{0};
    std::atomic<uint32_t> hasMv{0};
    std::atomic<uint32_t> usedScratchCopy{0};
    std::atomic<uint32_t> lastCreateFlags{0};
    std::atomic<uint32_t> lastRawCreateFlags{0};
    std::atomic<uint32_t> lastDispatchFlags{0};
    std::atomic<uint32_t> lastColorFmt{0};
    std::atomic<uint32_t> lastOutputFmt{0};
    std::atomic<uint32_t> lastMvFmt{0};
    std::atomic<uint32_t> lastColorResW{0};
    std::atomic<uint32_t> lastColorResH{0};
    std::atomic<uint32_t> lastOutResW{0};
    std::atomic<uint32_t> lastOutResH{0};
    std::atomic<uint32_t> lastDepthResW{0};
    std::atomic<uint32_t> lastDepthResH{0};
    std::atomic<uint32_t> lastMvResW{0};
    std::atomic<uint32_t> lastMvResH{0};
    std::atomic<uint32_t> lastSrcColorState{0};
    std::atomic<uint32_t> lastSrcDepthState{0};
    std::atomic<uint32_t> lastSrcMvState{0};
    std::atomic<uint32_t> lastSrcOutState{0};
    std::atomic<uint32_t> lastForceCommon{0};
    std::atomic<uint32_t> hasExposure{0};
    std::atomic<uint32_t> hasReactive{0};
    std::atomic<uint32_t> hasTc{0};
    std::atomic<uint32_t> lastResetFlag{0};
    std::atomic<uint64_t> resetCount{0};
    std::atomic<uint32_t> lastPreExposureBits{0};
    std::atomic<uint32_t> lastCameraNearBits{0};
    std::atomic<uint32_t> lastCameraFarBits{0};
    std::atomic<uint32_t> lastMvScaleXBits{0};
    std::atomic<uint32_t> lastMvScaleYBits{0};
    std::atomic<uint32_t> lastJitterXBits{0};
    std::atomic<uint32_t> lastJitterYBits{0};
    std::atomic<uint32_t> lastFrameTimeDeltaBits{0};
    std::atomic<uint32_t> lastCameraFovBits{0};
    std::atomic<uint32_t> lastEnableSharpening{0};
    std::atomic<uint32_t> lastSharpnessBits{0};
    std::atomic<uint64_t> sdkErrorMsgs{0};
    std::atomic<uint64_t> sdkWarnMsgs{0};
};

extern TelemetryCounters g_telemetry;

void RecordTelemetryError(ffxReturnCode_t code, const char* stage) noexcept;
void UpdateProviderSnapshot(const char* providerName, const std::wstring& loadedDllPath) noexcept;
void ReadProviderSnapshot(char (&outProvider)[128], char (&outDll)[512]) noexcept;
void WriteAttachTelemetryOnce() noexcept;
void MaybeFlushTelemetryFile(bool force) noexcept;
void FlushAfterQuery() noexcept;
void FlushAfterDispatch(bool forceNow = false) noexcept;
bool ParseEnvBool(const wchar_t* name, bool defaultValue) noexcept;
void TracePrintf(const char* fmt, ...) noexcept;
void ShimFfxMessageCallback(uint32_t type, const wchar_t* message);

} // namespace pc_compat::ffx_xbox
