#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include <d3d12.h>
#include <wrl/client.h>

namespace pc_compat::translated_shader_cache::owned_wave64_exec { class Pipeline; }

namespace pc_compat::d3d12_internal {
struct ScarlettDevice;
struct ScarlettCommandList;

namespace owned_exec_masked_uav_binding {

inline constexpr std::size_t kInputBytes = 264;
inline constexpr std::size_t kOutputBytes = 512;
inline constexpr std::size_t kGuardBytes = 256;
inline constexpr std::size_t kPhysicalBytes = kGuardBytes + kOutputBytes + kGuardBytes;

// Private trusted caller, fixed direct case only. Caller has exclusive record access
// to a newly opened ordinary DIRECT wrapper, before other work, outside a render
// pass and not predicated.
// t0 contains two LE keep DWORDs followed by all 64 defined LE lane DWORDs.
// initialOutput supplies ALL previous UAV bytes, not expected output bytes.
// masked lanes must continue to see their original supplied values. Front/back
// external padding is distinct from the logical output and is prepared as A5.
//
// Record into the caller's existing list; no submission or CPU publication occurs
// here. On success the returned fully backed UAV has COPY_SOURCE established for
// the next operation on this recording, and its logical view is [256,768).
// Use existing close/submit/fence/publishing ownership for later use or readback.
// If recording has begun but fails, the normal recording failure prevents use;
// caller always discards this recording on any failed result. Do not reuse a
// preexisting list with untracked direct native state.
[[nodiscard]] HRESULT RecordOwnedExecMaskedUav(
    ScarlettDevice& device, ScarlettCommandList& list,
    const translated_shader_cache::owned_wave64_exec::Pipeline& pipeline,
    const std::array<std::uint32_t, 2>& entryExec,
    std::span<const std::uint8_t> input, std::span<const std::uint8_t> initialOutput,
    Microsoft::WRL::ComPtr<ID3D12Resource>& copySource) noexcept;

} // namespace owned_exec_masked_uav_binding
} // namespace pc_compat::d3d12_internal
