#pragma once

#include "../binding/binding_internal.h"
#include "../../scarlett_sync_diagnostics.h"

namespace pc_compat::d3d12_internal::indirect_mesh_input_capture {

inline constexpr UINT64 kShaderPrefix = 0x5dbc4bd373817984ull;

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

} // namespace pc_compat::d3d12_internal::indirect_mesh_input_capture
