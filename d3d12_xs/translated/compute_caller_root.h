#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <span>

namespace pc_compat::d3d12_internal {
struct ScarlettDevice;
namespace device_detail { struct RootSigFastRecord; }
}

namespace pc_compat::d3d12_internal::owned_alu_root {

// Private in-process evidence for an already created native root only. It is
// not authorization to select a shader, infer bindings, or issue a dispatch.
class AdmittedCallerRoot final {
public:
    AdmittedCallerRoot(const AdmittedCallerRoot&) noexcept = default;
    AdmittedCallerRoot& operator=(const AdmittedCallerRoot&) noexcept = default;

    [[nodiscard]] ID3D12RootSignature* Root() const noexcept { return root_.Get(); }
    // Borrowed while this result is held. Use these exact registered bytes for
    // any owning PSO preparation; do not reserialize or use a caller-supplied digest.
    [[nodiscard]] std::span<const std::uint8_t> RegisteredBlob() const noexcept;

private:
    AdmittedCallerRoot() noexcept = default;
    friend HRESULT AdmitCallerRoot(const ScarlettDevice&,const D3D12_COMPUTE_PIPELINE_STATE_DESC&,
        std::optional<AdmittedCallerRoot>&) noexcept;

    Microsoft::WRL::ComPtr<ID3D12RootSignature> root_;
    std::shared_ptr<const device_detail::RootSigFastRecord> registration_;
};

// Run only for an explicitly selected trusted in-process owned ALU program.
// Reads existing per-device registrations; never tests/compiles desc.CS.
// Unsupported combinations leave out empty and change no native descriptor.
[[nodiscard]] HRESULT AdmitCallerRoot(const ScarlettDevice&,const D3D12_COMPUTE_PIPELINE_STATE_DESC&,
    std::optional<AdmittedCallerRoot>&) noexcept;

} // namespace pc_compat::d3d12_internal::owned_alu_root
