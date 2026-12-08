#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace pc_compat::descriptor_xmem_detail {

struct MirrorXMemSectionRangeEpoch {
    UINT32 sectionSlotId = 0u;
    UINT32 firstChunk = 0u;
    UINT32 chunkCount = 0u;
    UINT32 reserved = 0u;
    UINT64 expectedEpochSum = 0ull;
    UINT64 mappingGen = 0ull;
};

using PfnMirrorQueryXMemSectionRangeEpoch = BOOL(WINAPI*)(
    UINT64 startVa, SIZE_T totalBytes, MirrorXMemSectionRangeEpoch* outEpoch);
using PfnMirrorIsXMemSectionRangeUnchanged = BOOL(WINAPI*)(
    const MirrorXMemSectionRangeEpoch* token);

struct MirrorXMemSectionEpochApi {
    PfnMirrorQueryXMemSectionRangeEpoch query = nullptr;
    PfnMirrorIsXMemSectionRangeUnchanged isUnchanged = nullptr;
};

inline MirrorXMemSectionEpochApi ResolveMirrorXMemSectionEpochApi() noexcept
{
    static std::atomic<PfnMirrorQueryXMemSectionRangeEpoch> s_query{nullptr};
    static std::atomic<PfnMirrorIsXMemSectionRangeUnchanged> s_isUnchanged{nullptr};
    static std::atomic<HMODULE> s_checkedMod{nullptr};
    auto q = s_query.load(std::memory_order_acquire);
    auto u = s_isUnchanged.load(std::memory_order_acquire);
    if (!q || !u) {
        if (const HMODULE mod = ::GetModuleHandleW(L"xmem.dll")) {
            if (mod != s_checkedMod.load(std::memory_order_acquire)) {
                if (!q) {
                    q = reinterpret_cast<PfnMirrorQueryXMemSectionRangeEpoch>(
                        ::GetProcAddress(mod, "XMemCompatQuerySectionRangeEpoch"));
                    if (q) s_query.store(q, std::memory_order_release);
                }
                if (!u) {
                    u = reinterpret_cast<PfnMirrorIsXMemSectionRangeUnchanged>(
                        ::GetProcAddress(mod, "XMemCompatIsSectionRangeUnchanged"));
                    if (u) s_isUnchanged.store(u, std::memory_order_release);
                }
                s_checkedMod.store(mod, std::memory_order_release);
            } else {
                q = s_query.load(std::memory_order_acquire);
                u = s_isUnchanged.load(std::memory_order_acquire);
            }
        }
    }
    return {q, u};
}

inline bool QueryMirrorXMemSectionRangeEpoch(
    uint64_t startVa, uint64_t bytes, MirrorXMemSectionRangeEpoch& out) noexcept
{
    out = {};
    if (startVa < 0x10000ull || bytes == 0ull || bytes > SIZE_MAX) return false;
    const auto api = ResolveMirrorXMemSectionEpochApi();
    return api.query && api.query(startVa, static_cast<SIZE_T>(bytes), &out) != FALSE;
}

inline bool IsMirrorXMemSectionRangeUnchanged(const MirrorXMemSectionRangeEpoch& token) noexcept
{
    if (token.sectionSlotId == 0u || token.chunkCount == 0u) return false;
    const auto api = ResolveMirrorXMemSectionEpochApi();
    return api.isUnchanged && api.isUnchanged(&token) != FALSE;
}

template <typename RoBlockT>
inline bool IsRoBlockInlineSecEpochUnchanged(const RoBlockT& blk) noexcept
{
    if (blk.secEpochSlotId == 0u || blk.secEpochChunkCount == 0u) {
        return false;
    }
    MirrorXMemSectionRangeEpoch tok{};
    tok.sectionSlotId = blk.secEpochSlotId;
    tok.firstChunk = blk.secEpochFirstChunk;
    tok.chunkCount = blk.secEpochChunkCount;
    tok.expectedEpochSum = blk.secEpochExpectedSum;
    tok.mappingGen = blk.secEpochMappingGen;
    return IsMirrorXMemSectionRangeUnchanged(tok);
}

template <typename RoBlockT>
inline void StoreRoBlockInlineSecEpoch(
    RoBlockT& blk,
    const MirrorXMemSectionRangeEpoch& tok) noexcept
{
    if (tok.sectionSlotId == 0u || tok.chunkCount == 0u) {
        return;
    }
    blk.secEpochSlotId = tok.sectionSlotId;
    blk.secEpochFirstChunk = tok.firstChunk;
    blk.secEpochChunkCount = tok.chunkCount;
    blk.secEpochExpectedSum = tok.expectedEpochSum;
    blk.secEpochMappingGen = tok.mappingGen;
    blk.secEpochQueryFailed = 0u;
}

} // namespace pc_compat::descriptor_xmem_detail
