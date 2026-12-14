#include "compute_internal.h"
#include "native_image.h"
#include "../../common/sha256.h"
#include "../translated/native_program.h"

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
    HostCode host;
    out.rejection={"compile"};
    const auto hr = native_shader::Compile(std::move(image.source), native_shader::Stage::Compute, indexed, host);
    if (FAILED(hr)) return hr;
    out.code = {host, *host};
    if (indexed) {
        out.rejection={"host-layout"};
        auto plan = std::make_shared<cache::TranslatedComputePlan>();
        plan->nativeViews = std::move(image.views);
        // A mixed DwordSrv slot keeps its typed entry in the primary bank
        // and its RAW entry in the twin bank. These values match the
        // offset baked into the HLSL declarations in native_image.cpp;
        // the bridge must publish the same layout before heap creation.
        constexpr UINT kViewHeapLimit = 1023u, kRawViewsBase = 1024u;
        for (size_t a=0;a<plan->nativeViews.size();++a) {
            const auto& x=plan->nativeViews[a];
            for (size_t b=a+1;b<plan->nativeViews.size();++b) {
                const auto& y=plan->nativeViews[b];
                using Kind=cache::NativeView::Kind;
                if (x.table==y.table && x.ordinal==y.ordinal &&
                    ((x.kind==Kind::Structured && y.kind==Kind::UintSrv) ||
                     (x.kind==Kind::UintSrv && y.kind==Kind::Structured))) {
                    plan->viewHeapLimit=kViewHeapLimit;
                    plan->rawViewsBase=kRawViewsBase;
                }
            }
        }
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
        if (!plan->nativeSamplerSlots.empty())
            stage.featureMask |= cache::kFeatDirectHeap | cache::kFeatDirectSamplerHeap;
        if (image.directBufferRead || image.directTextureRead)
            stage.featureMask |= cache::kFeatSlotStrides | cache::kFeatDirectHeap |
                cache::kFeatDirectResourceHeapRead;
        if (image.directBufferRead) stage.featureMask |= cache::kFeatDirectResourceHeapBufferRead;
        if (image.directTextureRead) stage.featureMask |= cache::kFeatDirectResourceHeapTextureRead;
        if (image.flags & kShaderTableAccessTextureUav) stage.featureMask |= cache::kFeatTextureUavWrite;
        if (image.flags & kShaderTableAccessBufferUav) stage.featureMask |= cache::kFeatBufferUavWrite;
        plan->featureMask = stage.featureMask;
        const cache::StageSynthesisInput stages[]{{&stage, D3D12_SHADER_VISIBILITY_ALL}};
        const auto rootHr = cache::SynthesizeTranslatedRootSignatureWithStrides(
            device, stages, false, plan->rootDescriptors, out.root.GetAddressOf(), &plan->strides,
            &plan->memory, nullptr, nullptr, nullptr, &out.rootBytes,
            image.registerFaults ? &plan->registerFaultParam : nullptr);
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
