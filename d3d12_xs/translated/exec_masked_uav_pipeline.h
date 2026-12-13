#pragma once

#include "exec_masked_uav_ir.h"

#include <d3d12.h>

#include <array>
#include <cstdint>
#include <memory>

namespace pc_compat::d3d12_internal { struct ScarlettDevice; }

namespace pc_compat::translated_shader_cache::owned_wave64_exec {

enum class OptIn : std::uint8_t { Disabled, CertifiedOwnedSparseV1 };
using Digest = std::array<std::uint8_t, 32>;

struct Receipt {
    Digest hlslSha256{}, signedDxilSha256{}, registeredRootSha256{};
    owned_exec_masked_uav::ExitCode polarity{};
    std::array<std::uint32_t, 3> threads{}, dispatch{};
    std::uint32_t b0Dwords{}, t0Bytes{}, u0Bytes{};
    std::uint32_t lowerCalls{}, compileCalls{}, validateCalls{}, computeXCalls{};
};

// This private, move-only ticket can only be populated by normal Compute X below.
// Borrowed accessors require the ticket to outlive the caller's use. Receipt counts
// describe one accepted request, not internal native retries. The ticket does not
// certify the live resource bindings or authorize a queue submission by itself.
class Pipeline final {
public:
    Pipeline() noexcept;
    ~Pipeline();
    Pipeline(Pipeline&&) noexcept;
    Pipeline& operator=(Pipeline&&) noexcept;
    Pipeline(const Pipeline&) = delete;
    Pipeline& operator=(const Pipeline&) = delete;

    [[nodiscard]] bool BelongsTo(const d3d12_internal::ScarlettDevice&) const noexcept;
    [[nodiscard]] ID3D12RootSignature* Root() const noexcept;
    [[nodiscard]] ID3D12PipelineState* WrappedPso() const noexcept;
    [[nodiscard]] const Receipt* Provenance() const noexcept;

private:
    struct State;
    std::unique_ptr<State> state_;
    friend HRESULT CreateOwnedExecMaskedPipeline(OptIn, d3d12_internal::ScarlettDevice&,
        ID3D12RootSignature&, const owned_exec_masked_uav::Recipe&, Pipeline&) noexcept;
};

// Only a trusted in-module caller elects the owned Recipe. Not a public ABI,
// guest code loader, normal Create hook, arbitrary HLSL/BC ingress or cache API.
// An existing enrolled caller root is mandatory; never synthesizes/replaces it.
// On failure the previous ticket is unchanged; successful tickets start empty.
[[nodiscard]] HRESULT CreateOwnedExecMaskedPipeline(OptIn, d3d12_internal::ScarlettDevice&,
    ID3D12RootSignature& callerRoot, const owned_exec_masked_uav::Recipe&, Pipeline&) noexcept;

} // namespace pc_compat::translated_shader_cache::owned_wave64_exec
