#if !defined(PC_COMPAT_ENABLE_EXEC_MASKED_UAV)
#error This private source companion is not part of the default BoxPCXS build.
#endif

#include "compute_caller_root.h"
#include "core/device/device_internal.h"

namespace pc_compat::d3d12_internal::owned_alu_root {
namespace {

using Microsoft::WRL::ComPtr;
constexpr std::size_t kMaxOwnedRootBlob = 4096u;

bool ExactRootV1(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* root) noexcept {
    // Do not downconvert v1.1/v1.2: their descriptor flags are part of the ABI.
    if (!root || root->Version != D3D_ROOT_SIGNATURE_VERSION_1_0) return false;
    const auto& d=root->Desc_1_0;
    if (d.Flags!=D3D12_ROOT_SIGNATURE_FLAG_NONE || d.NumStaticSamplers!=0u ||
        d.NumParameters!=3u || !d.pParameters) return false;

    const auto* p=d.pParameters;
    for (UINT i=0;i<3u;++i) {
        if (p[i].ShaderVisibility!=D3D12_SHADER_VISIBILITY_ALL) return false;
    }
    // Identical root parameter indices are required, not just the same sets
    // of registers. In v1.0 the root descriptors have no explicit v1.1 flags.
    return p[0].ParameterType==D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS &&
           p[0].Constants.ShaderRegister==0u && p[0].Constants.RegisterSpace==0u &&
           p[0].Constants.Num32BitValues==2u &&
           p[1].ParameterType==D3D12_ROOT_PARAMETER_TYPE_SRV &&
           p[1].Descriptor.ShaderRegister==0u && p[1].Descriptor.RegisterSpace==0u &&
           p[2].ParameterType==D3D12_ROOT_PARAMETER_TYPE_UAV &&
           p[2].Descriptor.ShaderRegister==0u && p[2].Descriptor.RegisterSpace==0u;
}

} // namespace

std::span<const std::uint8_t> AdmittedCallerRoot::RegisteredBlob() const noexcept {
    return registration_ ? std::span<const std::uint8_t>(registration_->bytes)
                         : std::span<const std::uint8_t>{};
}

HRESULT AdmitCallerRoot(const ScarlettDevice& device, const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc,
                        std::optional<AdmittedCallerRoot>& out) noexcept {
    out.reset();
    if (!desc.pRootSignature || !desc.CS.pShaderBytecode || !desc.CS.BytecodeLength)
        return E_INVALIDARG;
    if (desc.NodeMask!=0u || desc.Flags!=D3D12_PIPELINE_STATE_FLAG_NONE ||
        desc.CachedPSO.pCachedBlob!=nullptr || desc.CachedPSO.CachedBlobSizeInBytes!=0u)
        return DXGI_ERROR_UNSUPPORTED;
    if (!device.desktop || !device.rootSignatureCatalog) return DXGI_ERROR_UNSUPPORTED;

    // Find the original object enrolled by this wrapper's successful public
    // CreateRootSignature. Hold its catalog entry through the lookup; reject
    // missing entries rather than looking at the shader's embedded RTS0.
    const auto catalog=device.rootSignatureCatalog->Find(desc.pRootSignature);
    if (!catalog || catalog->root.Get()!=desc.pRootSignature)
        return DXGI_ERROR_UNSUPPORTED;
    const auto registered=device_detail::LookupRootSignatureFastRecord(&device,catalog->root.Get());
    if (!registered || registered->bytes.empty() || registered->bytes.size()>kMaxOwnedRootBlob)
        return DXGI_ERROR_UNSUPPORTED;

    ComPtr<IUnknown> desktopIdentity, rootOwnerIdentity;
    auto hr=device.desktop.As(&desktopIdentity);
    if (hr!=S_OK || !desktopIdentity) return FAILED(hr)?hr:E_FAIL;
    hr=catalog->root->GetDevice(IID_PPV_ARGS(rootOwnerIdentity.GetAddressOf()));
    if (hr!=S_OK || !rootOwnerIdentity) return FAILED(hr)?hr:E_FAIL;
    if (desktopIdentity.Get()!=rootOwnerIdentity.Get()) return DXGI_ERROR_UNSUPPORTED;

    const auto deserialize=Runtime().createVersionedRootSignatureDeserializer;
    if (!deserialize) return DXGI_ERROR_UNSUPPORTED;
    ComPtr<ID3D12VersionedRootSignatureDeserializer> author;
    hr=deserialize(registered->bytes.data(),registered->bytes.size(),
                   IID_PPV_ARGS(author.GetAddressOf()));
    if (hr!=S_OK || !author) return FAILED(hr)?hr:E_FAIL;
    if (!ExactRootV1(author->GetUnconvertedRootSignatureDesc())) return DXGI_ERROR_UNSUPPORTED;

    AdmittedCallerRoot result;
    result.root_=catalog->root;
    result.registration_=registered;
    out=result;
    return S_OK;
}

} // namespace pc_compat::d3d12_internal::owned_alu_root
