#if !defined(PC_COMPAT_ENABLE_EXEC_MASKED_UAV)
#error Private opt-in product-linked variant; do not add this translation unit to the default shim.
#endif

#include "exec_masked_uav_pipeline.h"

#include "core/d3d12_xs_internal.h"
#include "compute_caller_root.h"
#include "scarlett_compute_binding.h"

// Link as the SINGLE replacement for translated/compute_shader_compiler.cpp.
// Keep its exact official SDK hash/path checks, factory lifetime and unchanged-byte
// validation together. Never add another replacement of this object to the same module.
#include "translated/compute_shader_compiler.cpp"

namespace pc_compat::translated_shader_cache::owned_cpp_compute {
namespace {
namespace ir = pc_compat::owned_exec_masked_uav;
namespace masked = pc_compat::translated_shader_cache::owned_wave64_exec;

HRESULT ReflectMaskedUav(IDxcUtils& utils, std::span<const std::uint8_t> bytes) noexcept {
    const DxcBuffer data{bytes.data(), bytes.size(), 0u};
    ComPtr<ID3D12ShaderReflection> reflection;
    HRESULT hr = utils.CreateReflection(&data, IID_PPV_ARGS(reflection.GetAddressOf()));
    if (hr != S_OK || !reflection) return FailureOrFail(hr);
    D3D12_SHADER_DESC shader{};
    hr = reflection->GetDesc(&shader);
    if (hr != S_OK) return FailureOrFail(hr);
    UINT x{}, y{}, z{};
    if (D3D12_SHVER_GET_TYPE(shader.Version) != static_cast<UINT>(D3D12_SHVER_COMPUTE_SHADER) ||
        D3D12_SHVER_GET_MAJOR(shader.Version) != 6u || D3D12_SHVER_GET_MINOR(shader.Version) != 0u ||
        reflection->GetThreadGroupSize(&x, &y, &z) != 64u || x != 64u || y != 1u || z != 1u ||
        shader.BoundResources != 3u || shader.ConstantBuffers != 1u || shader.OutputParameters != 0u ||
        (reflection->GetRequiresFlags() & D3D_SHADER_REQUIRES_WAVE_OPS) != 0)
        return E_INVALIDARG;

    struct Slot { const char* name; D3D_SHADER_INPUT_TYPE type; };
    constexpr Slot slots[]{{"OwnedEntryExec", D3D_SIT_CBUFFER}, {"ownedInput", D3D_SIT_BYTEADDRESS},
        {"ownedOutput", D3D_SIT_UAV_RWBYTEADDRESS}};
    for (const auto& slot : slots) {
        D3D12_SHADER_INPUT_BIND_DESC bound{};
        hr = reflection->GetResourceBindingDescByName(slot.name, &bound);
        if (hr != S_OK) return FailureOrFail(hr);
        if (bound.Type != slot.type || bound.BindPoint != 0u || bound.Space != 0u ||
            bound.BindCount != 1u || (slot.type != D3D_SIT_CBUFFER &&
                bound.Dimension != D3D_SRV_DIMENSION_BUFFER)) return E_INVALIDARG;
    }
    auto* const cb = reflection->GetConstantBufferByName("OwnedEntryExec");
    if (!cb) return E_INVALIDARG;
    D3D12_SHADER_BUFFER_DESC layout{};
    hr = cb->GetDesc(&layout);
    if (hr != S_OK) return FailureOrFail(hr);
    // Shader cbuffer layout, NOT a 16-byte root requirement: only the first
    // two live DWORDs are accessed and supplied as the existing root constants.
    if (layout.Type != D3D_CT_CBUFFER || layout.Variables != 2u || layout.Size != 16u)
        return E_INVALIDARG;
    constexpr const char* names[]{"execLo", "execHi"};
    for (UINT i = 0; i < 2u; ++i) {
        auto* const word = cb->GetVariableByName(names[i]);
        auto* const type = word ? word->GetType() : nullptr;
        if (!type) return E_INVALIDARG;
        D3D12_SHADER_VARIABLE_DESC location{};
        D3D12_SHADER_TYPE_DESC shape{};
        hr = word->GetDesc(&location);
        if (hr != S_OK) return FailureOrFail(hr);
        hr = type->GetDesc(&shape);
        if (hr != S_OK) return FailureOrFail(hr);
        if (location.StartOffset != i * 4u || location.Size != 4u ||
            (location.uFlags & static_cast<UINT>(D3D_SVF_USED)) == 0u ||
            shape.Class != D3D_SVC_SCALAR || shape.Type != D3D_SVT_UINT ||
            shape.Rows != 1u || shape.Columns != 1u || shape.Elements != 0u ||
            shape.Members != 0u) return E_INVALIDARG;
    }
    return S_OK;
}

HRESULT CompileMaskedRecipe(const ir::Recipe& trustedRecipe, std::vector<std::uint8_t>& signedDxil,
    masked::Receipt& receipt) {
    ir::Source source{};
    ++receipt.lowerCalls;
    const auto lower = ir::Lower(trustedRecipe, source);
    if (lower == ir::Status::OutOfMemory) return E_OUTOFMEMORY;
    if (lower != ir::Status::Success) return E_INVALIDARG;
    if (!source.entry || std::string_view(source.entry) != "OwnedExecMaskedUavMain" ||
        source.hlsl.empty() || source.hlsl.size() > 16u * 1024u ||
        (source.polarity != ir::ExitCode::ExecZero && source.polarity != ir::ExitCode::ExecNonzero) ||
        source.threads != std::array{64u, 1u, 1u} || source.dispatch != std::array{1u, 1u, 1u} ||
        source.bDwords != 2u || source.inputBytes != 264u || source.outputBytes != 512u)
        return DXGI_ERROR_UNSUPPORTED;

    RecipeValidationSdk sdk;
    HRESULT hr = sdk.Open();
    if (hr != S_OK) return FailureOrFail(hr);
    ComPtr<IDxcCompiler3> compiler;
    hr = sdk.makeTools(CLSID_DxcCompiler, IID_PPV_ARGS(compiler.GetAddressOf()));
    if (hr != S_OK || !compiler) return FailureOrFail(hr);
    LPCWSTR flags[]{L"-E", L"OwnedExecMaskedUavMain", L"-T", L"cs_6_0",
        L"-HV", L"2021", L"-Ges", L"-O3"};
    const DxcBuffer hlsl{source.hlsl.data(), source.hlsl.size(), DXC_CP_UTF8};
    ComPtr<IDxcResult> result;
    ++receipt.compileCalls;
    hr = compiler->Compile(&hlsl, flags, static_cast<UINT32>(std::size(flags)), nullptr,
        IID_PPV_ARGS(result.GetAddressOf()));
    if (hr != S_OK || !result) return FailureOrFail(hr);
    hr = Status(*result.Get());
    if (hr != S_OK) return FailureOrFail(hr);
    ComPtr<IDxcBlob> object;
    hr = result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(object.GetAddressOf()), nullptr);
    if (hr != S_OK || !object) return FailureOrFail(hr);
    const auto bytes = Bytes(object.Get());
    if (!SignedContainer(bytes)) return E_INVALIDARG;
    // Save exact original signed compiler bytes before validator (which may alias its input).
    std::vector<std::uint8_t> exact(bytes.begin(), bytes.end());
    ComPtr<IDxcBlob> validated;
    ++receipt.validateCalls;
    hr = ValidateUnchangedContainer(*sdk.validator.Get(), *object.Get(), exact, validated);
    if (hr != S_OK) return FailureOrFail(hr);
    hr = ReflectMaskedUav(*sdk.utils.Get(), Bytes(validated.Get()));
    if (hr != S_OK) return FailureOrFail(hr);

    receipt.hlslSha256 = ComputeSha256Array(source.hlsl.data(), source.hlsl.size());
    receipt.signedDxilSha256 = ComputeSha256Array(exact.data(), exact.size());
    receipt.polarity = source.polarity;
    receipt.threads = source.threads;
    receipt.dispatch = source.dispatch;
    receipt.b0Dwords = source.bDwords;
    receipt.t0Bytes = source.inputBytes;
    receipt.u0Bytes = source.outputBytes;
    signedDxil.swap(exact);
    return S_OK;
}
} // namespace
} // namespace pc_compat::translated_shader_cache::owned_cpp_compute

namespace pc_compat::translated_shader_cache::owned_wave64_exec {
namespace {
using Microsoft::WRL::ComPtr;
using d3d12_internal::ScarlettDevice;

HRESULT RequireFailure(HRESULT hr) noexcept { return FAILED(hr) ? hr : E_FAIL; }

struct DeviceOwner {
    ScarlettDevice* device;
    explicit DeviceOwner(ScarlettDevice& live) noexcept : device(&live) { ScarlettDevice::AddRef(device); }
    ~DeviceOwner() { ScarlettDevice::Release(device); }
    DeviceOwner(const DeviceOwner&) = delete;
    DeviceOwner& operator=(const DeviceOwner&) = delete;
};
} // namespace

struct Pipeline::State {
    explicit State(ScarlettDevice& device) noexcept : owner(device) {}
    DeviceOwner owner; // Released after wrapped PSO and root.
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> wrapped;
    Receipt evidence{};
};

Pipeline::Pipeline() noexcept = default;
Pipeline::~Pipeline() = default;
Pipeline::Pipeline(Pipeline&&) noexcept = default;
Pipeline& Pipeline::operator=(Pipeline&&) noexcept = default;
bool Pipeline::BelongsTo(const ScarlettDevice& device) const noexcept {
    return state_ && state_->owner.device == &device;
}
ID3D12RootSignature* Pipeline::Root() const noexcept {
    return state_ ? state_->root.Get() : nullptr;
}
ID3D12PipelineState* Pipeline::WrappedPso() const noexcept {
    return state_ ? state_->wrapped.Get() : nullptr;
}
const Receipt* Pipeline::Provenance() const noexcept {
    return state_ ? &state_->evidence : nullptr;
}

HRESULT CreateOwnedExecMaskedPipeline(OptIn mode, ScarlettDevice& device,
    ID3D12RootSignature& callerRoot, const owned_exec_masked_uav::Recipe& trustedRecipe,
    Pipeline& out) noexcept
try {
    if (out.state_) return E_INVALIDARG;
    if (mode != OptIn::CertifiedOwnedSparseV1) return E_NOTIMPL;
    if (!device.desktop || !device.rootSignatureCatalog || !device.computeRegistry)
        return DXGI_ERROR_UNSUPPORTED;

    Receipt evidence{};
    std::vector<std::uint8_t> signedStage;
    HRESULT hr = owned_cpp_compute::CompileMaskedRecipe(trustedRecipe, signedStage, evidence);
    if (hr != S_OK || signedStage.empty()) return RequireFailure(hr);
    const auto immutableStage = std::move(signedStage);

    // Existing admission already requires a nonempty CS. Supply the verified
    // sparse stage itself, not a dummy or an unrelated recipe's old bytecode.
    D3D12_COMPUTE_PIPELINE_STATE_DESC local{};
    local.pRootSignature = &callerRoot;
    local.CS = {immutableStage.data(), immutableStage.size()};
    std::optional<d3d12_internal::owned_alu_root::AdmittedCallerRoot> admitted;
    hr = d3d12_internal::owned_alu_root::AdmitCallerRoot(device, local, admitted);
    if (hr != S_OK || !admitted || admitted->Root() != &callerRoot ||
        admitted->RegisteredBlob().empty()) return RequireFailure(hr);
    const auto rootBytes = admitted->RegisteredBlob();
    evidence.registeredRootSha256 = ComputeSha256Array(rootBytes.data(), rootBytes.size());

    auto candidate = std::make_unique<Pipeline::State>(device);
    candidate->root = admitted->Root();
    ++evidence.computeXCalls;
    hr = ScarlettDevice::CreateComputePipelineStateX(
        &device, &local, 0u, nullptr, IID_PPV_ARGS(candidate->wrapped.GetAddressOf()));
    if (hr != S_OK || !candidate->wrapped) return RequireFailure(hr);

    // Observe the standard proxy and owner's original registry only; never
    // register or manufacture a second PSO, translated plan or replacement root.
    ID3D12Pageable* native = nullptr;
    if (!ScarlettDevice::TryUnwrapComputePageable(candidate->wrapped.Get(), native) || !native)
        return E_FAIL;
    const auto found = device.computeRegistry->Find(candidate->wrapped.Get());
    if (!found || !found->pipeline || found->pipeline.Get() != native ||
        found->creationSlot != 0x1F0u || found->root.Get() != &callerRoot ||
        found->pendingTranslation || found->unavailableTranslation || found->dropOnly ||
        found->hasSynthesizedRoot || found->translatedRoot || found->translatedPlan ||
        found->disposition != ComputeTranslationDisposition::NativeDesktopPassthrough)
        return E_FAIL;
    ComPtr<IUnknown> nativeOwner, enrolledOwner;
    hr = found->pipeline->GetDevice(IID_PPV_ARGS(nativeOwner.GetAddressOf()));
    if (hr != S_OK || !nativeOwner) return RequireFailure(hr);
    hr = device.desktop.As(&enrolledOwner);
    if (hr != S_OK || !enrolledOwner || nativeOwner.Get() != enrolledOwner.Get())
        return RequireFailure(hr);
    candidate->evidence = evidence;
    out.state_ = std::move(candidate);
    return S_OK;
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
} catch (...) {
    return E_FAIL;
}

} // namespace pc_compat::translated_shader_cache::owned_wave64_exec
