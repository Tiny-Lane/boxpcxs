#pragma once

#include "../binding/binding_internal.h"
#include "../../scarlett_present_capture.h"
#include "../../scarlett_sync_diagnostics.h"

namespace pc_compat::d3d12_internal::indirect_mesh_input_capture {

inline constexpr UINT64 kShaderPrefix = 0x5dbc4bd373817984ull;
inline constexpr UINT64 kTerrainShaderPrefix = 0x1971e58dde7de4f1ull;
inline constexpr UINT64 kTerrainShaderVariantPrefix = 0x7436903e9f9ea283ull;

inline bool Requested(const uint8_t* shader) noexcept
{
    static const bool enabled = []() noexcept {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(L"PC_COMPAT_D3D12_INDIRECT_MESH_PROBE_INPUTS", value, 2u) == 1u &&
            value[0] == L'1';
    }();
    if (!enabled || !shader || !sync_diag::ActiveRing()) return false;
    UINT64 prefix = 0;
    std::memcpy(&prefix, shader, sizeof(prefix));
    return prefix == kShaderPrefix;
}

inline void Record(const translated_gfx::TranslatedDrawContext& ctx,
                   UINT64 recordingGeneration, UINT64 operation) noexcept
{
    if (!ctx.stateCache || !ctx.meshStages.empty()) return;
    // The bridge just bound the Mesh stage at index zero. Its state cache
    // contains the actual desktop CB0 constants, including lease heap bases.
    const auto& ms = ctx.stateCache->stageConsts.front();
    if (!ms.valid || ms.count <= 14u) return;
    const UINT64 list = sync_diag::Ptr(ctx.cmdList);
    const UINT64 titleTable = ctx.tables.size() > 1 && ctx.tables[1].bound
        ? ctx.tables[1].titleHandle : 0ull;
    const auto& data = ms.data;
    // 78: list, generation, op, CB0[8]|CB0[9]<<32, CB0[13]|CB0[14]<<32,
    //     title-table-1 base, native view heap identity.
    sync_diag::Note(sync_diag::IndirectMeshUserData, list, recordingGeneration, operation,
        UINT64{data[8]} | (UINT64{data[9]} << 32),
        UINT64{data[13]} | (UINT64{data[14]} << 32),
        titleTable, sync_diag::Ptr(ctx.viewHeap));
    if (titleTable < 0x10000ull) return;

    using Token = ScarlettDescriptorBridge::CpuMirrorToken;
    for (const UINT slot : {1u, 2u, 5u}) {
        if (titleTable > UINT64_MAX - slot * sizeof(Token)) break;
        const auto* src = reinterpret_cast<const void*>(
            static_cast<UINT_PTR>(titleTable + slot * sizeof(Token)));
        Token token{};
        if (!binding_detail::CopyTitleTableBytes(&token, src, sizeof(token))) continue;
        UINT64 words[4]{};
        std::memcpy(words, &token, sizeof(words));
        // 79: list/generation, op in low 32 bits and table slot in high
        //     32 bits, then four title descriptor words. These tokens may
        //     differ from the native views after lease publication/restaging.
        sync_diag::Note(sync_diag::IndirectMeshTitleDescriptor, list, recordingGeneration,
            (operation & UINT32_MAX) | (UINT64{slot} << 32),
            words[0], words[1], words[2], words[3]);
    }
}

inline void RecordTerrainRasterState(const translated_gfx::TranslatedDrawContext& ctx,
                                     const uint8_t* shader, UINT64 recordingGeneration,
                                     UINT64 operation) noexcept
{
    static const bool enabled = []() noexcept {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(L"PC_COMPAT_D3D12_INDIRECT_MESH_PROBE_RASTER", value, 2u) == 1u &&
            value[0] == L'1';
    }();
    if (!enabled || !shader) return;
    UINT64 prefix = 0;
    std::memcpy(&prefix, shader, sizeof(prefix));
    if (prefix != kTerrainShaderPrefix && prefix != kTerrainShaderVariantPrefix) return;

    const auto* directory = ScarlettGbufferCapture::OutputDir();
    const UINT scene = ScarlettGbufferCapture::Target3dFrame();
    auto* const list = static_cast<void*>(ctx.cmdList);
    const auto* cache = ctx.stateCache;
    // The translated raster binder records the values sent to this native list,
    // including any default viewport and clamped scissor. D3D12 exposes no state getters.
    if (!cache || cache->cmdList != ctx.cmdList || cache->recordingGeneration != recordingGeneration ||
        !cache->viewportValid || !cache->scissorValid || !cache->stencilValid) {
        present_capture_detail::WriteCaptureEvent(directory, scene,
            "mesh-raster list=%p recording=%llu op=%llu ms=%016llx state=unavailable",
            list, recordingGeneration, operation, prefix);
        return;
    }

    // Both targeted Mesh shaders use viewport/scissor slot zero. Keep the counts
    // so an unbound slot is distinguishable from an actual zero-sized rectangle.
    const auto vp = cache->boundViewportCount ? cache->boundViewports[0] : D3D12_VIEWPORT{};
    const auto sc = cache->boundScissorCount ? cache->boundScissors[0] : D3D12_RECT{};
    present_capture_detail::WriteCaptureEvent(directory, scene,
        "mesh-raster list=%p recording=%llu op=%llu ms=%016llx state=native-cache "
        "viewport-count=%u viewport0=%.9g,%.9g,%.9g,%.9g,%.9g,%.9g "
        "scissor-count=%u scissor0=%ld,%ld,%ld,%ld stencil-ref=0x%X dsv=%p dsv-flags=0x%X",
        list, recordingGeneration, operation, prefix,
        cache->boundViewportCount, vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height, vp.MinDepth, vp.MaxDepth,
        cache->boundScissorCount, sc.left, sc.top, sc.right, sc.bottom, cache->boundStencilRef,
        static_cast<const void*>(cache->boundDsvResource), static_cast<UINT>(cache->boundDsvFlags));
}

} // namespace pc_compat::d3d12_internal::indirect_mesh_input_capture
