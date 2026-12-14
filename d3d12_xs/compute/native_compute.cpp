#include "compute_internal.h"
#include "native_image.h"
#include "../../common/sha256.h"
#include "../translated/native_program.h"
#include "../translated/native_atomic.h"

namespace pc_compat::compute_detail {

using native_shader::Bytes;
using native_shader::HostCode;

HRESULT TranslateNativeCompute(ID3D12Device* device, Bytes container, Bytes root,
    ComputeShaderInspection& inspection, NativeComputeOutput& out)
{
    namespace cache = translated_shader_cache;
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
    HostCode host;
    out.rejection={"compile"};
    const auto hr = native_shader::Compile(std::move(image.source), native_shader::Stage::Compute, indexed, host);
    if (FAILED(hr)) return hr;
    out.code = {host, *host};
    if (indexed) {
        out.rejection={"host-layout"};
        auto plan = std::make_shared<cache::TranslatedComputePlan>();
        plan->nativeViews = std::move(image.views);
        plan->nativeSamplerSlots = std::move(image.directSamplerSlots);
        plan->threadGroupDimensions = image.group;
        plan->sourceSha256 = ComputeSha256Array(part.data(), part.size());
        cache::TranslatedShaderRecord stage{};
        stage.dxil = out.code;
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
        if (image.directTypedStore)
            stage.featureMask |= cache::kFeatSlotStrides | cache::kFeatDirectHeap |
                cache::kFeatDirectResourceHeapUav | cache::kFeatDirectResourceHeapBufferUav |
                cache::kFeatBufferUavWrite;
        if (image.directTextureRead) stage.featureMask |= cache::kFeatDirectResourceHeapTextureRead;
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
        if (!plan->cs.psv0.parsed || plan->cs.psv0.threadGroupDimensions != image.group)
            return DXGI_ERROR_UNSUPPORTED;
        out.plan = std::move(plan);
    }
    inspection.guestThreadGroupDimensions = image.group;
    inspection.disposition = ComputeTranslationDisposition::TranslatedNativeCompute;
    out.rejection={};
    return S_OK;
}
} // namespace pc_compat::compute_detail
