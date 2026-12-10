#pragma once

#include <cstdint>
#include <string>

namespace pc_compat::ffx_xbox {

bool ResolvePassProbeLogPath(std::wstring& outPath) noexcept;
void AppendPassProbeLogLine(const std::wstring& path, const char* line) noexcept;
uint64_t ReadPassProbeTicks() noexcept;
double PassProbeElapsedUs(uint64_t startTicks) noexcept;

} // namespace pc_compat::ffx_xbox
