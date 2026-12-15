#include "compute_internal.h"
#include "native_image.h"
#include "../../common/sha256.h"
#include "../translated/native_program.h"
#include "../translated/native_atomic.h"

namespace pc_compat::compute_detail {

using native_shader::Bytes;
using native_shader::HostCode;

HRESULT PrepareNativeCompute(ID3D12Device* device, Bytes container, Bytes root,
    ComputeShaderInspection& inspection, NativeComputeOutput& out) noexcept
try {
    namespace cache = translated_shader_cache;
    out = {};
    const auto chunks=ParseDxbcContainer(container);
    const Bytes part = chunks.dxilChunk;
    out.rejection={"root"};
    if (root.empty()) return DXGI_ERROR_UNSUPPORTED;
    out.rejection={"unpack"};
    native_shader::Program program{};
    const auto unpacked = native_shader::Unpack(part, native_shader::Stage::Compute, program);
    if (FAILED(unpacked)) return unpacked;
    ImageProgram image{};
    if (!LowerImageProgram(program, chunks.psv0Chunk, root, image, container)) {
        out.rejection=image.rejection;
        return DXGI_ERROR_UNSUPPORTED;
    }
    out.rejection={"group"};
    if (inspection.guestThreadGroupDimensions != std::array<UINT,3>{} &&
        inspection.guestThreadGroupDimensions != image.group) return DXGI_ERROR_UNSUPPORTED;
    const bool indexed = program.resources && image.directRegister==UINT_MAX;
    for (const auto& view:image.views) if (view.atomic64) {
        out.rejection={"atomic64-capability"};
        if (!indexed || !native_shader::SupportsTypedAtomic64(device,true)) return DXGI_ERROR_UNSUPPORTED;
        break;
    }
    out.rejection={"host-layout"};
    if (indexed) {
        auto plan = std::make_shared<cache::TranslatedComputePlan>();
        plan->nativeViews = std::move(image.views);
        plan->nativeSamplerSlots = std::move(image.directSamplerSlots);
        plan->threadGroupDimensions = image.group;
        plan->sourceSha256 = ComputeSha256Array(part.data(), part.size());
        cache::TranslatedShaderRecord stage{};
        stage.userData = std::move(image.inputs);
        stage.staticSamplers = std::move(image.samplers);
        stage.tableSpans = std::move(image.spans);
        // Host-only view selection follows the guest words. Root synthesis
        // and the pipeline cache see the same enlarged root and DXIL.
        stage.userDataDwords = static_cast<UINT>(stage.userData.size())+
            cache::NativeUavMaskDwords(plan->nativeViews);
        if (stage.userDataDwords>cache::kMaxUserDataDwords) return DXGI_ERROR_UNSUPPORTED;
        // Table reads use their leases. Direct reads use live view metadata and
        // request refresh for the resource classes consumed by this shader.
        stage.featureMask = cache::kFeatPreciseDirectHeapClass | cache::kFeatUavWriteKinds;
        if (image.guestMemory) {
            stage.rootSrvs.push_back(cache::kSlotMemoryRegister);
            stage.rootUavs.push_back(cache::kSlotFaultsRegister);
            stage.featureMask |= cache::kFeatSlotMemory | cache::kFeatSlotMemoryReadOnly |
                cache::kFeatSpecialUserData | cache::kFeatDirectHeap;
        }
        for (const auto& view:plan->nativeViews) {
            using Kind=cache::NativeView::Kind;
            if (view.kind==Kind::RootSrv) {
                // Root synthesis pairs t<slot>,space1 with the bias DWORD.
                // A missing pair must never silently become an unbounded VA.
                if (view.ordinal || view.stride!=1 || (!view.bytes && !view.variableAddress) ||
                    std::none_of(stage.userData.begin(),stage.userData.end(),[&](const auto& u) {
                        return u.slot==view.table && u.rootKind==cache::kRootKindOther &&
                               u.otherCode==cache::kUserViewBias;
                    })) return DXGI_ERROR_UNSUPPORTED;
                stage.rootSrvs.push_back(view.table);
                stage.featureMask |= cache::kFeatRootDescriptors | cache::kFeatSpecialUserData;
            } else if (view.kind==Kind::Structured && cache::HasNativeRawTwin(plan->nativeViews,view)) {
                plan->viewHeapLimit=stride_layout::primaryLimit;
                plan->rawViewsBase=stride_layout::rawTwinBase;
            }
        }
        if (!plan->nativeSamplerSlots.empty() || image.dynamicSampler)
            stage.featureMask |= cache::kFeatDirectHeap | cache::kFeatDirectSamplerHeap;
        if (image.directBufferRead || image.directTextureRead)
            stage.featureMask |= cache::kFeatSlotStrides | cache::kFeatDirectHeap |
                cache::kFeatDirectResourceHeapRead;
        if (image.directBufferRead) stage.featureMask |= cache::kFeatDirectResourceHeapBufferRead;
        if (image.directBufferAddress) stage.featureMask |= cache::kFeatSlotViewAddresses;
        if (image.directTypedStore)
            stage.featureMask |= cache::kFeatSlotStrides | cache::kFeatDirectHeap |
                cache::kFeatDirectResourceHeapUav | cache::kFeatDirectResourceHeapBufferUav |
                cache::kFeatBufferUavWrite;
        if (image.directTextureRead) stage.featureMask |= cache::kFeatDirectResourceHeapTextureRead;
        if (image.directTextureStore)
            stage.featureMask |= cache::kFeatSlotStrides | cache::kFeatDirectHeap |
                cache::kFeatDirectResourceHeapUav | cache::kFeatDirectResourceHeapTextureUav |
                cache::kFeatTextureUavWrite;
        if (image.flags & kShaderTableAccessTextureUav) stage.featureMask |= cache::kFeatTextureUavWrite;
        if (image.flags & kShaderTableAccessBufferUav) stage.featureMask |= cache::kFeatBufferUavWrite;
        plan->featureMask = stage.featureMask;
        const cache::StageSynthesisInput stages[]{{&stage, D3D12_SHADER_VISIBILITY_ALL}};
        const auto rootHr = cache::SynthesizeTranslatedRootSignatureWithStrides(
            device, stages, false, plan->rootDescriptors, out.root.GetAddressOf(), &plan->strides,
            &plan->memory, nullptr, nullptr, nullptr, &out.rootBytes,
            image.registerFaults ? &plan->registerFaultParam : nullptr,
            image.dynamicSampler ? &plan->samplerClassesParam : nullptr);
        if (FAILED(rootHr)) return rootHr;
        plan->cs = cache::MakeTranslatedStagePlan(stage, 0);
        out.plan = std::move(plan);
    } else {
        // The original root COM object belongs to the creation request.
        // Pin its serialized form for the worker's signature validation.
        out.rootBytes = std::make_shared<const std::vector<uint8_t>>(root.begin(), root.end());
    }
    out.group = image.hostGroup;
    out.source = std::move(image.source);
    inspection.guestThreadGroupDimensions = image.group;
    inspection.disposition = ComputeTranslationDisposition::TranslatedNativeCompute;
    out.rejection={};
    return S_OK;
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
} catch (...) {
    return E_FAIL;
}

HRESULT CompileNativeCompute(NativeComputeOutput& out) noexcept
{
    if (out.source.empty() || !out.rootBytes || out.rootBytes->empty() || !out.code.empty())
        return E_INVALIDARG;
    // A synthesized plan is also the SM 6.6 heap-indexed profile decision
    // made during lowering. The original guest payload is no longer needed.
    HostCode host;
    out.rejection={"compile"};
    const auto hr = native_shader::Compile(std::move(out.source), native_shader::Stage::Compute,
                                           bool(out.plan), host);
    if (FAILED(hr)) return hr;
    if (!host || host->empty()) return E_FAIL;
    out.rejection={"host-layout"};
    ComputePsv0Counts counts{};
    if (!translated_shader_cache::ParseShaderPsv0Counts(*host, counts,
            out.plan ? out.plan->cs.featureMask : 0u) ||
        counts.threadGroupDimensions != out.group) return DXGI_ERROR_UNSUPPORTED;
    // DXC may remove an unused texel value. A checked read-only kernel
    // must retain both the live metadata SRV and the fault UAV in DXIL.
    // The guest-memory helper owns a separate fault UAV when present.
    namespace cache = translated_shader_cache;
    if (out.plan && !(out.plan->featureMask & cache::kUavWriteKindBits)) {
        const UINT faultUavs=1u+UINT((out.plan->featureMask & cache::kFeatSlotMemory)!=0);
        if (out.plan->registerFaultParam==UINT_MAX || !counts.srvCount || counts.uavCount!=faultUavs)
            return DXGI_ERROR_UNSUPPORTED;
    }
    if (out.plan) out.plan->cs.psv0 = counts;
    out.psv0 = counts;
    out.code = {host, *host};
    out.rejection={};
    return S_OK;
}
} // namespace pc_compat::compute_detail
