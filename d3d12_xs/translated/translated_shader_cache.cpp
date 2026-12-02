#include "../scarlett_translated_shader_cache.h"
#include "../scarlett_sha256.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace pc_compat::translated_shader_cache {

bool ParseShaderPsv0Counts(
    std::span<const uint8_t> dxil,
    ComputePsv0Counts& outCounts) noexcept
{
    outCounts = {};
    if (dxil.size() < 32u || detail::ReadU32(dxil.data() + 20u) != 1u) {
        return false;
    }
    const size_t containerSize = detail::ReadU32(dxil.data() + 24u);
    std::span<const uint8_t> psv0;
    if (containerSize > dxil.size() ||
        !detail::FindDxbcChunk(dxil.first(containerSize), "PSV0", psv0, true)) {
        return false;
    }
    ComputePsv0Counts counts{};
    const auto read = [&]<typename T>(size_t offset, T& value) noexcept {
        if (offset > psv0.size() || sizeof(T) > psv0.size() - offset) {
            return false;
        }
        std::memcpy(&value, psv0.data() + offset, sizeof(T));
        return true;
    };
    UINT32 rtSize = 0u;
    if (!read(0u, rtSize) ||
        rtSize < 24u || rtSize > psv0.size() - 4u) {
        return false;
    }
    // PSVRuntimeInfo2 (>= 48 bytes) carries compute thread-group dimensions at offsets 36..47.
    if (rtSize >= 48u) {
        uint8_t stage = 0u;
        uint32_t tx = 0u;
        uint32_t ty = 0u;
        uint32_t tz = 0u;
        if (read(4u + 24u, stage) &&
            stage == static_cast<uint8_t>(Stage::Compute) &&
            read(4u + 36u, tx) &&
            read(4u + 40u, ty) &&
            read(4u + 44u, tz) &&
            tx > 0u && ty > 0u && tz > 0u) {
            counts.threadGroupDimensions = {tx, ty, tz};
        }
    }
    size_t pos = 4u + static_cast<size_t>(rtSize);
    UINT32 resCount = 0u;
    if (!read(pos, resCount)) {
        return false;
    }
    pos += 4u;
    if (resCount == 0u) {
        counts.parsed = true;
        outCounts = counts;
        return true;
    }
    UINT32 bindSize = 0u;
    if (!read(pos, bindSize) || bindSize < 16u) {
        return false;
    }
    pos += 4u;
    if (static_cast<UINT64>(resCount) * bindSize > psv0.size() - pos) {
        return false;
    }
    // DXC PSVResourceType is distinct from PSVResourceKind (in bind info v1).
    // Acceleration structures use SRVRaw and sampler feedback uses UAVTyped.
    enum class ResourceType : uint32_t {
        Sampler = 1u,
        Cbv = 2u,
        SrvTyped = 3u,
        SrvRaw = 4u,
        SrvStructured = 5u,
        UavTyped = 6u,
        UavRaw = 7u,
        UavStructured = 8u,
        UavStructuredWithCounter = 9u,
    };
    const auto add = [](uint32_t& count, uint32_t slots) noexcept {
        count += (std::min)(slots, UINT32_MAX - count);
    };
    for (UINT32 i = 0u; i < resCount; ++i, pos += bindSize) {
        const auto type = static_cast<ResourceType>(detail::ReadU32(psv0.data() + pos));
        const uint32_t lower = detail::ReadU32(psv0.data() + pos + 8u);
        const uint32_t upper = detail::ReadU32(psv0.data() + pos + 12u);
        if (upper < lower) {
            return false;
        }

        const uint32_t slotCount = upper == UINT32_MAX ? 1u : (std::min)(upper - lower + 1u, 64u);

        switch (type) {
        case ResourceType::Sampler:
            add(counts.samplerCount, slotCount);
            break;
        case ResourceType::Cbv:
            add(counts.cbvCount, slotCount);
            break;
        case ResourceType::SrvTyped:
        case ResourceType::SrvRaw:
        case ResourceType::SrvStructured:
            add(counts.srvCount, slotCount);
            break;
        case ResourceType::UavTyped:
        case ResourceType::UavRaw:
        case ResourceType::UavStructured:
        case ResourceType::UavStructuredWithCounter:
            add(counts.uavCount, slotCount);
            break;
        default:
            return false;
        }
        add(counts.totalResources, slotCount);
    }
    counts.parsed = true;
    outCounts = counts;
    return true;
}

namespace {

uint64_t ReadU64(const uint8_t* p) noexcept
{
    uint64_t v = 0ull;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

float ReadF32(const uint8_t* p) noexcept
{
    float v = 0.0f;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

bool ReadExactAtOffset(HANDLE file, uint64_t offset, void* dst, uint32_t byteCount) noexcept
{
    if (file == INVALID_HANDLE_VALUE || (!dst && byteCount != 0u)) {
        return false;
    }
    auto* out = static_cast<uint8_t*>(dst);
    uint32_t remaining = byteCount;
    uint64_t curOffset = offset;
    while (remaining > 0u) {
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(curOffset & 0xFFFFFFFFull);
        ov.OffsetHigh = static_cast<DWORD>(curOffset >> 32u);
        DWORD got = 0u;
        if (!ReadFile(file, out, remaining, &got, &ov) || got == 0u) {
            return false;
        }
        out += got;
        curOffset += got;
        remaining -= got;
    }
    return true;
}

bool ValidateDxilContainerStage(std::span<const uint8_t> dxil, Stage expected) noexcept
{
    std::span<const uint8_t> payload;
    if (!detail::FindDxbcChunk(dxil, "DXIL", payload, /*requireExactTotalSize=*/true) ||
        payload.size() < 24u || std::memcmp(payload.data() + 8u, "DXIL", 4u) != 0) {
        return false;
    }
    const uint32_t progKind = detail::ReadU32(payload.data()) >> 16u;
    return progKind == static_cast<uint32_t>(expected);
}

struct ParsedPcshRecordLayout {
    uint32_t version = 0u;
    uint32_t targetFlags = 0u;
    uint32_t viewHeapLimit = 0u;
    uint32_t rawViewsBase = 0u;
    uint32_t userDataDwords = 0u;
    uint32_t udCount = 0u;
    uint32_t sampCount = 0u;
    uint32_t cbvCount = 0u;
    uint32_t srvCount = 0u;
    uint32_t uavCount = 0u;
    uint32_t rivCount = 0u;
    uint32_t dxilSize = 0u;
    uint32_t featureMask = 0u;
    size_t rootPad = 0u;
    size_t dxilOffset = 0u;
    size_t trailerOffset = 0u;
    size_t trailerBytes = 0u;
};

bool ParsePcshRecordHeaderLayout(
    std::span<const uint8_t> raw,
    Stage expectedStage,
    ParsedPcshRecordLayout& out) noexcept
{
    out = {};
    if (raw.size() < kRecordHeaderBytes || std::memcmp(raw.data(), "PCSH", 4u) != 0) {
        return false;
    }
    const uint8_t* p = raw.data();
    out.version = detail::ReadU32(p + 4u);
    const uint32_t stageVal = detail::ReadU32(p + 8u);
    if ((out.version != kFormatVersion &&
         out.version != kTableSpanRecordVersion &&
         out.version != kHalfViewsRecordVersion) ||
        stageVal != static_cast<uint32_t>(expectedStage)) {
        return false;
    }
    out.targetFlags = detail::ReadU32(p + 12u);
    out.viewHeapLimit = detail::ReadU32(p + 16u);
    out.rawViewsBase = detail::ReadU32(p + 20u);
    out.userDataDwords = detail::ReadU32(p + 24u);
    out.udCount = detail::ReadU32(p + 28u);
    out.sampCount = detail::ReadU32(p + 32u);
    out.cbvCount = detail::ReadU32(p + 36u);
    out.srvCount = detail::ReadU32(p + 40u);
    out.uavCount = detail::ReadU32(p + 44u);
    out.rivCount = detail::ReadU32(p + 48u);
    out.dxilSize = detail::ReadU32(p + 52u);
    out.featureMask = detail::ReadU32(p + 104u);
    if (out.userDataDwords > kMaxUserDataDwords || out.udCount > 256u || out.sampCount > 128u ||
        out.cbvCount > 64u || out.srvCount > 64u || out.uavCount > 64u || out.rivCount > 128u ||
        out.dxilSize < 32u || out.dxilSize > kMaxRecordBytes) {
        return false;
    }
    const size_t rootBytes = static_cast<size_t>(out.cbvCount) + out.srvCount + out.uavCount;
    out.rootPad = (4u - (rootBytes % 4u)) % 4u;
    out.dxilOffset =
        static_cast<size_t>(kRecordHeaderBytes) +
        static_cast<size_t>(out.udCount) * 16u +
        static_cast<size_t>(out.sampCount) * 40u +
        rootBytes + out.rootPad +
        static_cast<size_t>(out.rivCount) * 12u;
    if (out.dxilOffset > raw.size() || out.dxilSize > raw.size() - out.dxilOffset) {
        return false;
    }
    out.trailerOffset = out.dxilOffset + static_cast<size_t>(out.dxilSize);
    out.trailerBytes = raw.size() - out.trailerOffset;
    if (out.version == kHalfViewsRecordVersion) {
        if ((out.featureMask & kFeatHalfViews) == 0u ||
            out.trailerBytes < 8u || (out.trailerBytes % 8u) != 0u) {
            return false;
        }
    } else if ((out.featureMask & kFeatHalfViews) != 0u ||
               (out.version == kFormatVersion && out.trailerBytes != 0u) ||
               out.trailerBytes % 8u != 0u || out.trailerBytes / 8u > 256u) {
        return false;
    }
    return true;
}

bool AcquirePackRecordSpan(
    HANDLE file,
    const uint8_t* mappedView,
    uint64_t fileSize,
    const PackIndexEntry& entry,
    std::vector<uint8_t>& ownedRaw,
    std::span<const uint8_t>& outSpan)
{
    if (entry.recordSize < kRecordHeaderBytes || entry.recordSize > kMaxRecordBytes) {
        return false;
    }
    if (mappedView && entry.recordOffset <= fileSize &&
        entry.recordSize <= fileSize - entry.recordOffset) {
        outSpan = std::span<const uint8_t>(mappedView + entry.recordOffset, entry.recordSize);
        return true;
    }
    ownedRaw.resize(entry.recordSize);
    if (!ReadExactAtOffset(file, entry.recordOffset, ownedRaw.data(), entry.recordSize)) {
        return false;
    }
    outSpan = ownedRaw;
    return true;
}

bool ParsePcshRecord(std::span<const uint8_t> raw, Stage expectedStage,
                     TranslatedShaderRecord& out) noexcept
try
{
    out = {};
    ParsedPcshRecordLayout layout{};
    if (!ParsePcshRecordHeaderLayout(raw, expectedStage, layout)) {
        return false;
    }
    const uint8_t* p = raw.data();
    out.stage = expectedStage;
    out.targetFlags = layout.targetFlags;
    out.viewHeapLimit = layout.viewHeapLimit;
    out.rawViewsBase = layout.rawViewsBase;
    out.userDataDwords = layout.userDataDwords;
    std::memcpy(out.sourceSha256.data(), p + 56u, 32u);
    std::memcpy(out.sourceDxbcHash.data(), p + 88u, 16u);
    out.featureMask = layout.featureMask;

    size_t off = kRecordHeaderBytes;
    out.userData.resize(layout.udCount);
    for (uint32_t i = 0u; i < layout.udCount; ++i) {
        auto& u = out.userData[i];
        u.index = detail::ReadU32(p + off);
        u.slot = p[off + 4u];
        u.rootKind = p[off + 5u];
        u.otherCode = detail::ReadU32(p + off + 8u);
        u.dword = detail::ReadU32(p + off + 12u);
        off += 16u;
        if (u.index >= out.userDataDwords) {
            return false;
        }
    }

    out.staticSamplers.resize(layout.sampCount);
    for (uint32_t i = 0u; i < layout.sampCount; ++i) {
        auto& s = out.staticSamplers[i];
        s.filter = detail::ReadU32(p + off);
        s.address[0] = detail::ReadU32(p + off + 4u);
        s.address[1] = detail::ReadU32(p + off + 8u);
        s.address[2] = detail::ReadU32(p + off + 12u);
        s.mipLodBias = ReadF32(p + off + 16u);
        s.maxAnisotropy = detail::ReadU32(p + off + 20u);
        s.comparison = detail::ReadU32(p + off + 24u);
        s.border = detail::ReadU32(p + off + 28u);
        s.minLod = ReadF32(p + off + 32u);
        s.maxLod = ReadF32(p + off + 36u);
        off += 40u;
    }

    out.rootCbvs.assign(p + off, p + off + layout.cbvCount);
    off += layout.cbvCount;
    out.rootSrvs.assign(p + off, p + off + layout.srvCount);
    off += layout.srvCount;
    out.rootUavs.assign(p + off, p + off + layout.uavCount);
    off += layout.uavCount + layout.rootPad;

    out.rootIndexedViews.resize(layout.rivCount);
    for (uint32_t i = 0u; i < layout.rivCount; ++i) {
        auto& v = out.rootIndexedViews[i];
        v.tableSlot = p[off];
        v.constantSlot = p[off + 1u];
        v.shift = p[off + 2u];
        v.constantDword = detail::ReadU32(p + off + 4u);
        v.byteOffset = detail::ReadU32(p + off + 8u);
        off += 12u;
    }

    out.dxil.assign(p + layout.dxilOffset, p + layout.trailerOffset);
    if (layout.version == kHalfViewsRecordVersion) {
        std::vector<pc_compat::HalfViewPcshTableSpan> parsedSpans;
        if (!pc_compat::ParsePcshV3Trailer(raw.subspan(layout.trailerOffset), parsedSpans, out.halfViews)) {
            out = {};
            return false;
        }
        out.tableSpans.reserve(parsedSpans.size());
        for (const auto& s : parsedSpans) {
            out.tableSpans.push_back({s.slot, s.hasCbv, s.descriptors});
        }
    } else {
        for (off = layout.trailerOffset; off < raw.size(); off += 8u) {
            const UINT count = detail::ReadU32(p + off + 4u);
            if (p[off + 1u] > 1u || p[off + 2u] != 0u || p[off + 3u] != 0u || count == 0u ||
                (!out.tableSpans.empty() && out.tableSpans.back().slot >= p[off])) {
                return false;
            }
            out.tableSpans.push_back({p[off], p[off + 1u] != 0u, count});
        }
    }
    if (!ValidateDxilContainerStage(out.dxil, expectedStage)) {
        out = {};
        return false;
    }
    return true;
}
catch (...) {
    out = {};
    return false;
}

} // namespace

std::array<uint8_t, 32> HostPipelineIdentity(
    const void* rootBytes, size_t rootSize, std::span<const StageSynthesisInput> stages)
{
    // Fixed-sized component digests keep stage boundaries unambiguous.
    std::vector<uint8_t> components;
    components.reserve(32u + stages.size() * 36u);
    auto append = [&](const void* bytes, size_t size) {
        const auto digest = pc_compat::ComputeSha256Array(bytes, size);
        components.insert(components.end(), digest.begin(), digest.end());
    };
    append(rootBytes, rootSize);
    for (const auto& stage : stages) {
        const uint32_t visibility = static_cast<uint32_t>(stage.visibility);
        const auto* tag = reinterpret_cast<const uint8_t*>(&visibility);
        components.insert(components.end(), tag, tag + sizeof(visibility));
        if (stage.record) append(stage.record->dxil.data(), stage.record->dxil.size());
        else append(nullptr, 0u);
    }
    return pc_compat::ComputeSha256Array(components.data(), components.size());
}

namespace detail {

std::wstring ResolveDefaultPackPath() noexcept
try
{
    auto isExistingFile = [](const std::wstring& candidate) noexcept -> bool {
        const DWORD attrs = GetFileAttributesW(candidate.c_str());
        return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u;
    };
    wchar_t buf[32768]{};
    const DWORD packLen = GetEnvironmentVariableW(
        L"PC_COMPAT_D3D12_TRANSLATED_SHADER_PACK", buf, static_cast<DWORD>(ARRAYSIZE(buf)));
    if (packLen > 0u && packLen < ARRAYSIZE(buf)) {
        std::wstring p(buf, packLen);
        if (isExistingFile(p)) {
            return p;
        }
        return {};
    }
    const DWORD dirLen = GetEnvironmentVariableW(
        L"PC_COMPAT_D3D12_SHADER_CACHE_DIR", buf, static_cast<DWORD>(ARRAYSIZE(buf)));
    if (dirLen > 0u && dirLen < ARRAYSIZE(buf)) {
        std::wstring p(buf, dirLen);
        if (!p.empty() && p.back() != L'\\' && p.back() != L'/') {
            p += L'\\';
        }
        p += L"shaders_rtx4070.pcshp";
        if (isExistingFile(p)) {
            return p;
        }
        return {};
    }
    static const int kModuleAnchor = 0;
    HMODULE hMod = nullptr;
    if (GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&kModuleAnchor),
            &hMod) &&
        hMod != nullptr) {
        const DWORD modLen = GetModuleFileNameW(hMod, buf, static_cast<DWORD>(ARRAYSIZE(buf)));
        if (modLen > 0u && modLen < ARRAYSIZE(buf)) {
            const std::wstring modPath(buf, modLen);
            const size_t slash = modPath.find_last_of(L"\\/");
            if (slash != std::wstring::npos) {
                const std::wstring dllDir = modPath.substr(0u, slash);
                const size_t parentSlash = dllDir.find_last_of(L"\\/");
                std::wstring candidateA;
                if (parentSlash != std::wstring::npos) {
                    candidateA = dllDir.substr(0u, parentSlash) +
                                 L"\\cache\\translated_shaders_rtx4070\\shaders_rtx4070.pcshp";
                } else {
                    candidateA = dllDir +
                                 L"\\..\\cache\\translated_shaders_rtx4070\\shaders_rtx4070.pcshp";
                }
                if (isExistingFile(candidateA)) {
                    return candidateA;
                }
                const std::wstring candidateB = dllDir + L"\\shaders_rtx4070.pcshp";
                if (isExistingFile(candidateB)) {
                    return candidateB;
                }
            }
        }
    }
    return {};
}
catch (...) {
    return {};
}

} // namespace detail

struct PackCache::AuditState {
    static constexpr size_t kMaxEntries = 256u;
    mutable std::mutex mutex;
    std::vector<ShaderAuditEntry> entries;
    std::vector<MeshShaderPair> missingMeshPairs;
};

PackCache::PackCache() noexcept : audit_(new (std::nothrow) AuditState()) {}

PackCache::~PackCache()
{
    Close();
}

PackCache& PackCache::DefaultInstance() noexcept
{
    static PackCache s_instance = []() noexcept {
        PackCache c;
        const std::wstring path = detail::ResolveDefaultPackPath();
        if (!path.empty()) {
            (void)c.Open(path.c_str());
        }
        return c;
    }();
    return s_instance;
}

PackCache::PackCache(PackCache&& other) noexcept
    : file_(other.file_),
      fileMapping_(other.fileMapping_),
      mappedView_(other.mappedView_),
      fileSize_(other.fileSize_),
      header_(other.header_),
      index_(std::move(other.index_)),
      audit_(std::move(other.audit_))
{
    other.file_ = INVALID_HANDLE_VALUE;
    other.fileMapping_ = nullptr;
    other.mappedView_ = nullptr;
    other.fileSize_ = 0ull;
}

bool PackCache::Open(const wchar_t* packPath) noexcept
try
{
    Close();
    if (!packPath || !*packPath) {
        return false;
    }
    const HANDLE h = CreateFileW(
        packPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    file_ = h;
    LARGE_INTEGER fsz{};
    if (!GetFileSizeEx(h, &fsz) || fsz.QuadPart < static_cast<LONGLONG>(kPackHeaderBytes)) {
        Close();
        return false;
    }
    const uint64_t totalBytes = static_cast<uint64_t>(fsz.QuadPart);
    uint8_t hdrBytes[kPackHeaderBytes]{};
    if (!ReadExactAtOffset(h, 0ull, hdrBytes, kPackHeaderBytes) ||
        std::memcmp(hdrBytes, "PCSHPK01", 8u) != 0) {
        Close();
        return false;
    }
    PackHeader hdr{};
    hdr.version = detail::ReadU32(hdrBytes + 8u);
    hdr.entryCount = detail::ReadU32(hdrBytes + 12u);
    hdr.targetFlags = detail::ReadU32(hdrBytes + 16u);
    hdr.viewHeapLimit = detail::ReadU32(hdrBytes + 20u);
    hdr.rawViewsBase = detail::ReadU32(hdrBytes + 24u);
    hdr.indexOffset = ReadU64(hdrBytes + 32u);
    hdr.payloadOffset = ReadU64(hdrBytes + 40u);
    if (hdr.version != kFormatVersion || !hdr.HasKnownTarget() ||
        hdr.entryCount == 0u || hdr.entryCount > 250000u) {
        Close();
        return false;
    }
    if (hdr.rawViewsBase != 0u) {
        const uint32_t effectiveLimit =
            (hdr.viewHeapLimit != 0u) ? hdr.viewHeapLimit : (hdr.rawViewsBase - 1u);
        if (hdr.rawViewsBase > (1u << 30u) ||
            hdr.rawViewsBase <= effectiveLimit ||
            static_cast<uint64_t>(hdr.rawViewsBase) + static_cast<uint64_t>(effectiveLimit) + 1ull >
                static_cast<uint64_t>(UINT32_MAX)) {
            Close();
            return false;
        }
    }
    const uint64_t indexBytes = static_cast<uint64_t>(hdr.entryCount) * kPackIndexEntryBytes;
    if (hdr.indexOffset < kPackHeaderBytes || hdr.indexOffset > totalBytes ||
        indexBytes > totalBytes - hdr.indexOffset || hdr.payloadOffset > totalBytes ||
        hdr.payloadOffset < hdr.indexOffset + indexBytes) {
        Close();
        return false;
    }
    std::vector<uint8_t> rawIdx(static_cast<size_t>(indexBytes));
    if (!ReadExactAtOffset(h, hdr.indexOffset, rawIdx.data(), static_cast<uint32_t>(indexBytes))) {
        Close();
        return false;
    }
    std::vector<PackIndexEntry> entries(hdr.entryCount);
    for (uint32_t i = 0u; i < hdr.entryCount; ++i) {
        const uint8_t* p = rawIdx.data() + static_cast<size_t>(i) * kPackIndexEntryBytes;
        auto& e = entries[i];
        std::memcpy(e.sourceSha256.data(), p, 32u);
        std::memcpy(e.sourceDxbcHash.data(), p + 32u, 16u);
        e.stage = detail::ReadU32(p + 48u);
        e.featureMask = detail::ReadU32(p + 52u);
        e.recordOffset = ReadU64(p + 56u);
        e.recordSize = detail::ReadU32(p + 64u);
        // Binary search requires unique keys in the on-disk order.
        if (i != 0u) {
            const auto& prev = entries[i - 1u];
            if (prev.stage > e.stage ||
                (prev.stage == e.stage && !(prev.sourceSha256 < e.sourceSha256))) {
                Close();
                return false;
            }
        }
        if (e.recordSize < kRecordHeaderBytes || e.recordSize > kMaxRecordBytes ||
            e.recordOffset < hdr.payloadOffset || e.recordOffset > totalBytes ||
            e.recordSize > totalBytes - e.recordOffset) {
            Close();
            return false;
        }
    }
    fileSize_ = totalBytes;
    header_ = hdr;
    index_ = std::move(entries);
    // Map the pack file read-only so concurrent PSO preparation workers avoid
    // kernel FILE_OBJECT serialization on synchronous ReadFile calls.
    if (totalBytes <= (std::numeric_limits<size_t>::max)()) {
        HANDLE mapping = CreateFileMappingW(h, nullptr, PAGE_READONLY, 0u, 0u, nullptr);
        if (mapping) {
            const void* view = MapViewOfFile(
                mapping, FILE_MAP_READ, 0u, 0u, static_cast<size_t>(totalBytes));
            if (view) {
                fileMapping_ = mapping;
                mappedView_ = static_cast<const uint8_t*>(view);
            } else {
                CloseHandle(mapping);
            }
        }
    }
    return true;
}
catch (...) {
    Close();
    return false;
}

void PackCache::Close() noexcept
{
    if (mappedView_) {
        UnmapViewOfFile(mappedView_);
        mappedView_ = nullptr;
    }
    if (fileMapping_) {
        CloseHandle(fileMapping_);
        fileMapping_ = nullptr;
    }
    if (file_ != INVALID_HANDLE_VALUE) {
        CloseHandle(file_);
        file_ = INVALID_HANDLE_VALUE;
    }
    fileSize_ = 0ull;
    header_ = {};
    index_.clear();
    if (audit_) {
        std::lock_guard<std::mutex> lock(audit_->mutex);
        audit_->entries.clear();
        audit_->missingMeshPairs.clear();
    }
}

const PackIndexEntry* PackCache::FindIndexEntry(
    Stage stage, const std::array<uint8_t, 32>& sha256) const noexcept
{
    if (!IsLoaded()) {
        return nullptr;
    }
    const uint32_t stageVal = static_cast<uint32_t>(stage);
    auto it = std::lower_bound(
        index_.begin(), index_.end(), std::pair{stageVal, &sha256},
        [](const PackIndexEntry& e, const std::pair<uint32_t, const std::array<uint8_t, 32>*>& key) noexcept {
            if (e.stage != key.first) {
                return e.stage < key.first;
            }
            return std::memcmp(e.sourceSha256.data(), key.second->data(), 32u) < 0;
        });
    if (it == index_.end() || it->stage != stageVal || it->sourceSha256 != sha256) {
        return nullptr;
    }
    return &(*it);
}

const PackIndexEntry* PackCache::FindMatchingEntry(
    Stage stage,
    const D3D12_SHADER_BYTECODE& original,
    uint32_t rejectFeatureMask,
    ShaderAuditEntry* outRejectOrMissAudit,
    const LinkedMeshLookup* linkedMesh) const noexcept
{
    if (outRejectOrMissAudit) {
        *outRejectOrMissAudit = {};
    }
    if (!IsLoaded() || !original.pShaderBytecode || original.BytecodeLength < 32u) {
        return nullptr;
    }
    const auto* bytes = static_cast<const uint8_t*>(original.pShaderBytecode);
    const size_t hashLen = detail::ResolveDxbcContainerLength(bytes, original.BytecodeLength);
    const auto sha256 = pc_compat::ComputeSha256Array(bytes, hashLen);
    const PackIndexEntry* entry = FindIndexEntry(stage, sha256);
    if (!entry && hashLen != original.BytecodeLength) {
        // Keep the canonical container hash for audit and offline filtering.
        // The full buffer can contain title-side alignment padding.
        const auto fullSha256 = pc_compat::ComputeSha256Array(bytes, original.BytecodeLength);
        entry = FindIndexEntry(stage, fullSha256);
    }
    // Header digests are supplied by the guest container and are not proof
    // that the shader bytes match a translated record. Only exact keys qualify.
    if (!entry && stage == Stage::Mesh && linkedMesh &&
        FindLinkedMeshPair(original, linkedMesh->pixel, rejectFeatureMask,
                           linkedMesh->auditMissingPair,
                           entry, linkedMesh->pixelEntry)) {
        return entry;
    }
    if (!entry) {
        findPackMisses_.fetch_add(1ull, std::memory_order_relaxed);
        RecordShaderAudit_(sha256, stage, 0u, 0u, false, outRejectOrMissAudit);
        return nullptr;
    }
    const uint32_t rejectedBits = entry->featureMask & (rejectFeatureMask | ~kKnownPcshFeatures);
    if (rejectedBits != 0u) {
        findFeatureRejects_.fetch_add(1ull, std::memory_order_relaxed);
        RecordShaderAudit_(entry->sourceSha256, stage, entry->featureMask, rejectedBits, true,
                           outRejectOrMissAudit);
        return nullptr;
    }
    return entry;
}

bool PackCache::FindLinkedMeshPair(
    const D3D12_SHADER_BYTECODE& mesh, const D3D12_SHADER_BYTECODE& pixel,
    uint32_t rejectMask, bool collectMiss,
    const PackIndexEntry*& meshEntry, const PackIndexEntry*& pixelEntry) const noexcept
try
{
    meshEntry = nullptr;
    pixelEntry = nullptr;
    const auto hashStage = [](const D3D12_SHADER_BYTECODE& stage, auto& hash) noexcept {
        if (!stage.pShaderBytecode || stage.BytecodeLength < 32u) {
            return false;
        }
        const auto* bytes = static_cast<const uint8_t*>(stage.pShaderBytecode);
        const size_t hashLen = detail::ResolveDxbcContainerLength(bytes, stage.BytecodeLength);
        hash = pc_compat::ComputeSha256Array(bytes, hashLen);
        return true;
    };
    MeshShaderPair pair{};
    if (!hashStage(mesh, pair.mesh) ||
        (pixel.BytecodeLength != 0u && !hashStage(pixel, pair.pixel))) {
        return false;
    }
    constexpr char domain[] = "PCSH-MESH-PAIR-1";
    std::array<uint8_t, sizeof(domain) - 1u + 64u> input{};
    std::memcpy(input.data(), domain, sizeof(domain) - 1u);
    std::memcpy(input.data() + sizeof(domain) - 1u, pair.mesh.data(), pair.mesh.size());
    std::memcpy(input.data() + sizeof(domain) - 1u + pair.mesh.size(),
                pair.pixel.data(), pair.pixel.size());
    const auto key = pc_compat::ComputeSha256Array(input.data(), input.size());
    const auto* ms = FindIndexEntry(Stage::Mesh, key);
    const auto* ps = pixel.BytecodeLength != 0u ? FindIndexEntry(Stage::Pixel, key) : nullptr;
    const uint32_t effectiveRejectMask = rejectMask | ~kKnownPcshFeatures;
    if (ms && (ms->featureMask & effectiveRejectMask) == 0u &&
        (pixel.BytecodeLength == 0u || (ps && (ps->featureMask & effectiveRejectMask) == 0u))) {
        meshEntry = ms;
        pixelEntry = ps;
        return true;
    }
    if (collectMiss && audit_) {
        std::lock_guard<std::mutex> lock(audit_->mutex);
        auto& pairs = audit_->missingMeshPairs;
        if (pairs.size() < 4096u && std::find(pairs.begin(), pairs.end(), pair) == pairs.end()) {
            pairs.push_back(pair);
        }
    }
    return false;
}
catch (...) {
    return false;
}

std::vector<MeshShaderPair> PackCache::SnapshotMissingMeshPairs() const noexcept
try
{
    if (audit_) {
        std::lock_guard<std::mutex> lock(audit_->mutex);
        return audit_->missingMeshPairs;
    }
    return {};
}
catch (...) {
    return {};
}

bool PackCache::LoadRecordFromEntry(const PackIndexEntry& entry, TranslatedShaderRecord& out) const noexcept
try
{
    if (!IsLoaded()) {
        return false;
    }
    std::vector<uint8_t> ownedRaw;
    std::span<const uint8_t> rawSpan;
    if (!AcquirePackRecordSpan(file_, mappedView_, fileSize_, entry, ownedRaw, rawSpan)) {
        return false;
    }
    bytesRead_.fetch_add(entry.recordSize, std::memory_order_relaxed);
    // Every consumer (including lazy PSO template preparation) must validate
    // the record against the index used for lookup and feature gating.
    if (!ParsePcshRecord(rawSpan, static_cast<Stage>(entry.stage), out) ||
        out.targetFlags != header_.targetFlags ||
        out.viewHeapLimit != header_.viewHeapLimit ||
        out.rawViewsBase != header_.rawViewsBase ||
        (out.featureMask & ~kKnownPcshFeatures) != 0u ||
        ((out.featureMask & kFeatHalfViews) != 0u && !header_.HasHalfViews()) ||
        ((out.featureMask & kFeatBvhEmptyBranch) != 0u && (header_.targetFlags & 8u) == 0u) ||
        out.sourceSha256 != entry.sourceSha256 ||
        out.sourceDxbcHash != entry.sourceDxbcHash ||
        out.featureMask != entry.featureMask) {
        out = {};
        return false;
    }
    return true;
}
catch (...) {
    out = {};
    return false;
}

bool PackCache::LoadDxilFromEntry(const PackIndexEntry& entry, std::vector<uint8_t>& outDxil) const noexcept
try
{
    outDxil.clear();
    if (!IsLoaded()) {
        return false;
    }
    std::vector<uint8_t> ownedRaw;
    std::span<const uint8_t> rawSpan;
    if (!AcquirePackRecordSpan(file_, mappedView_, fileSize_, entry, ownedRaw, rawSpan)) {
        return false;
    }
    ParsedPcshRecordLayout layout{};
    if (!ParsePcshRecordHeaderLayout(rawSpan, static_cast<Stage>(entry.stage), layout) ||
        layout.targetFlags != header_.targetFlags ||
        layout.viewHeapLimit != header_.viewHeapLimit ||
        layout.rawViewsBase != header_.rawViewsBase ||
        layout.featureMask != entry.featureMask ||
        (layout.featureMask & ~kKnownPcshFeatures) != 0u ||
        std::memcmp(rawSpan.data() + 56u, entry.sourceSha256.data(), 32u) != 0 ||
        std::memcmp(rawSpan.data() + 88u, entry.sourceDxbcHash.data(), 16u) != 0) {
        return false;
    }
    const std::span<const uint8_t> dxilSlice = rawSpan.subspan(layout.dxilOffset, layout.dxilSize);
    if (!ValidateDxilContainerStage(dxilSlice, static_cast<Stage>(entry.stage))) {
        return false;
    }
    outDxil.assign(dxilSlice.begin(), dxilSlice.end());
    bytesRead_.fetch_add(layout.dxilSize, std::memory_order_relaxed);
    return true;
}
catch (...) {
    outDxil.clear();
    return false;
}

HRESULT PackCache::PrimeStaticSamplers(ID3D12Device* device,
    std::vector<Microsoft::WRL::ComPtr<ID3D12RootSignature>>& roots) const noexcept
try
{
    if (!device || !IsLoaded()) return E_INVALIDARG;
    if (!roots.empty()) {
        if (AreDeviceStaticSamplersPrimed(device)) {
            return S_FALSE;
        }
    }
    // Victory primes the driver's process-local sampler table before compiling
    // pipelines. PCSH contains every sampler state, so sorting the normalized
    // states gives both the runtime and offline worker exactly the same order
    // for this pack, independently of worker scheduling or title draw order.
    std::map<StaticSamplerWords, D3D12_STATIC_SAMPLER_DESC> unique;
    const bool anisoPointMip = DeviceSupportsAnisoPointMipCached(device);
    for (const auto& entry : index_) {
        if ((entry.featureMask & kFeatStaticSamplers) == 0u) continue;
        TranslatedShaderRecord record;
        if (!LoadRecordFromEntry(entry, record)) return E_FAIL;
        for (const auto& sampler : record.staticSamplers) {
            const auto sd = detail::MakeNativeStaticSampler(sampler, anisoPointMip);
            const StaticSamplerWords key = EncodeStaticSamplerWords(sd);
            unique.try_emplace(key, sd);
        }
    }
    std::vector<Microsoft::WRL::ComPtr<ID3D12RootSignature>> made;
    made.reserve(unique.size());
    std::vector<StaticSamplerWords> orderedWords;
    orderedWords.reserve(unique.size());
    for (const auto& [key, sampler] : unique) {
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{};
        desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        desc.Desc_1_1.NumStaticSamplers = 1u;
        desc.Desc_1_1.pStaticSamplers = &sampler;
        Microsoft::WRL::ComPtr<ID3DBlob> blob;
        HRESULT hr = pc_compat::translated_detail::SerializeVersionedRootSignatureSystem32(
            &desc, blob.GetAddressOf(), nullptr);
        if (FAILED(hr) || !blob) return FAILED(hr) ? hr : E_FAIL;
        Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
        hr = device->CreateRootSignature(0u, blob->GetBufferPointer(), blob->GetBufferSize(),
                                        IID_PPV_ARGS(root.GetAddressOf()));
        if (FAILED(hr) || !root) return FAILED(hr) ? hr : E_FAIL;
        made.push_back(std::move(root));
        orderedWords.push_back(key);
    }
    roots = std::move(made);
    RecordPrimedStaticSamplersForDevice(device, orderedWords);
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
catch (...) { return E_FAIL; }

std::shared_ptr<const TranslatedGraphicsPlan> PackCache::CloneGraphicsPlanWithFixedState(
    const TranslatedGraphicsPlan& basePlan,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& fixedDesc,
    bool isMesh) noexcept
try
{
    auto plan = std::make_shared<TranslatedGraphicsPlan>(basePlan);
    plan->numRenderTargets = (std::min)(
        fixedDesc.NumRenderTargets, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
    plan->rtvFormats.fill(DXGI_FORMAT_UNKNOWN);
    for (UINT i = 0u; i < plan->numRenderTargets; ++i) {
        plan->rtvFormats[i] = fixedDesc.RTVFormats[i];
    }
    plan->dsvFormat = fixedDesc.DSVFormat;
    plan->sampleCount = fixedDesc.SampleDesc.Count ? fixedDesc.SampleDesc.Count : 1u;
    if (!isMesh && fixedDesc.InputLayout.NumElements > 0u && fixedDesc.InputLayout.pInputElementDescs) {
        detail::PopulatePlanInputElements(fixedDesc.InputLayout, plan->inputElements);
    } else {
        plan->inputElements.clear();
    }
    return plan;
}
catch (...) {
    return nullptr;
}

HRESULT PackCache::PrepareGraphicsTemplateFromEntries(
    ID3D12Device* device,
    const PackIndexEntry& primaryEntry,
    const PackIndexEntry* psEntry,
    bool isMesh,
    PreparedGraphicsTemplate& outTemplate) const noexcept
try
{
    outTemplate = {};
    if (!device || primaryEntry.stage != static_cast<uint32_t>(isMesh ? Stage::Mesh : Stage::Vertex) ||
        (psEntry && psEntry->stage != static_cast<uint32_t>(Stage::Pixel))) {
        return E_INVALIDARG;
    }
    TranslatedShaderRecord primaryRec{};
    if (!LoadRecordFromEntry(primaryEntry, primaryRec)) {
        return S_FALSE;
    }
    TranslatedShaderRecord psRec{};
    const bool hasPs = (psEntry != nullptr);
    if (hasPs && !LoadRecordFromEntry(*psEntry, psRec)) {
        return S_FALSE;
    }
    std::vector<StageSynthesisInput> stages;
    stages.push_back({&primaryRec, isMesh ? D3D12_SHADER_VISIBILITY_MESH : D3D12_SHADER_VISIBILITY_VERTEX});
    if (hasPs) {
        stages.push_back({&psRec, D3D12_SHADER_VISIBILITY_PIXEL});
    }
    std::vector<DesktopRootDescriptorBind> rootDescs;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rs;
    TranslatedStrideBindings strides{};
    TranslatedMemoryBindings memory{};
    std::array<uint8_t, 32> hostIdentity{};
    bool allStaticSamplersPrimed = false;
    const HRESULT hr = SynthesizeTranslatedRootSignatureWithStrides(
        device, stages, !isMesh, rootDescs, rs.GetAddressOf(), &strides, &memory,
        &hostIdentity, &allStaticSamplersPrimed);
    if (FAILED(hr) || !rs) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    auto plan = std::make_shared<TranslatedGraphicsPlan>();
    plan->hostPipelineIdentity = hostIdentity;
    plan->allStaticSamplersPrimed = allStaticSamplersPrimed;
    if (isMesh) {
        plan->hasMs = true;
        plan->ms = MakeTranslatedStagePlan(primaryRec, 0u);
    } else {
        plan->vs = MakeTranslatedStagePlan(primaryRec, 0u);
    }
    plan->hasPs = hasPs;
    if (hasPs) {
        plan->ps = MakeTranslatedStagePlan(psRec, 1u);
    }
    plan->rootDescriptors = std::move(rootDescs);
    plan->featureMask = primaryRec.featureMask | (hasPs ? psRec.featureMask : 0u);
    plan->viewHeapLimit = primaryRec.viewHeapLimit;
    plan->strides = strides;
    plan->memory = memory;
    plan->primarySha256 = primaryRec.sourceSha256;
    if (hasPs) {
        plan->psSha256 = psRec.sourceSha256;
    }
    plan->rawViewsBase = primaryRec.rawViewsBase;
    outTemplate.translatedRoot = std::move(rs);
    outTemplate.basePlanTemplate = std::move(plan);
    outTemplate.primaryDxil = std::move(primaryRec.dxil);
    if (hasPs) {
        outTemplate.psDxil = std::move(psRec.dxil);
    }
    return S_OK;
}
catch (const std::bad_alloc&) {
    outTemplate = {};
    return E_OUTOFMEMORY;
}
catch (...) {
    outTemplate = {};
    return E_FAIL;
}

HRESULT PackCache::PrepareComputeFromEntry(
    ID3D12Device* device,
    const PackIndexEntry& entry,
    Microsoft::WRL::ComPtr<ID3D12RootSignature>& outRootSig,
    std::shared_ptr<const TranslatedComputePlan>& outPlan,
    std::vector<uint8_t>& outDxil) const noexcept
try
{
    outRootSig.Reset();
    outPlan.reset();
    outDxil.clear();
    if (!device || entry.stage != static_cast<uint32_t>(Stage::Compute)) {
        return E_INVALIDARG;
    }
    // Fast reuse path: share immutable binding plan & interned root signature,
    // loading only DXIL bytes from the memory-mapped PCSH record.
    Microsoft::WRL::ComPtr<ID3D12RootSignature> cachedRoot;
    std::shared_ptr<const TranslatedComputePlan> cachedPlan;
    if (LookupCachedComputePlan(device, this, &entry, cachedRoot, cachedPlan)) {
        if (LoadDxilFromEntry(entry, outDxil)) {
            outRootSig = std::move(cachedRoot);
            outPlan = std::move(cachedPlan);
            return S_OK;
        }
        outDxil.clear();
    }
    TranslatedShaderRecord rec{};
    if (!LoadRecordFromEntry(entry, rec)) {
        return S_FALSE;
    }
    const StageSynthesisInput stages[1] = {{&rec, D3D12_SHADER_VISIBILITY_ALL}};
    std::vector<DesktopRootDescriptorBind> rootDescs;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rs;
    TranslatedStrideBindings strides{};
    TranslatedMemoryBindings memory{};
    std::array<uint8_t, 32> hostIdentity{};
    bool allStaticSamplersPrimed = false;
    const HRESULT hr = SynthesizeTranslatedRootSignatureWithStrides(
        device, stages, false, rootDescs, rs.GetAddressOf(), &strides, &memory,
        &hostIdentity, &allStaticSamplersPrimed);
    if (FAILED(hr) || !rs) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    auto plan = std::make_shared<TranslatedComputePlan>();
    plan->hostPipelineIdentity = hostIdentity;
    plan->allStaticSamplersPrimed = allStaticSamplersPrimed;
    plan->cs = MakeTranslatedStagePlan(rec, 0u);
    plan->rootDescriptors = std::move(rootDescs);
    plan->featureMask = rec.featureMask;
    plan->viewHeapLimit = rec.viewHeapLimit;
    plan->rawViewsBase = rec.rawViewsBase;
    plan->threadGroupDimensions = detail::ParseComputeDxilPsv0ThreadGroupDimensions(rec.dxil);
    plan->sourceSha256 = rec.sourceSha256;
    plan->strides = strides;
    plan->memory = memory;
    if (strides.Required()) {
        plan->zeroStrideBuffer = AcquireZeroStrideBuffer(device);
        if (!plan->zeroStrideBuffer) {
            return E_OUTOFMEMORY;
        }
    }
    std::shared_ptr<const TranslatedComputePlan> constPlan = std::move(plan);
    StoreCachedComputePlan(device, this, &entry, rs, constPlan);
    outRootSig = std::move(rs);
    outPlan = std::move(constPlan);
    outDxil = std::move(rec.dxil);
    return S_OK;
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

void PackCache::NoteExternalComputePsoResult(bool ok, bool fromLib) const noexcept
{
    if (ok) {
        computePsoCreated_.fetch_add(1ull, std::memory_order_relaxed);
        if (fromLib) {
            libraryCacheHits_.fetch_add(1ull, std::memory_order_relaxed);
        }
    } else {
        computePsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
    }
}

void PackCache::NoteExternalGraphicsPsoResult(bool isMesh, bool ok, bool fromLib) const noexcept
{
    if (ok) {
        (isMesh ? meshPsoCreated_ : graphicsPsoCreated_).fetch_add(1ull, std::memory_order_relaxed);
        if (fromLib) {
            libraryCacheHits_.fetch_add(1ull, std::memory_order_relaxed);
        }
    } else {
        (isMesh ? meshPsoFailed_ : graphicsPsoFailed_).fetch_add(1ull, std::memory_order_relaxed);
    }
}

void PackCache::NoteMsSchedAttempt() const noexcept
{
    msSchedAttempts_.fetch_add(1ull, std::memory_order_relaxed);
}

void PackCache::NoteGfxSchedRejectAs() const noexcept
{
    gfxSchedRejAs_.fetch_add(1ull, std::memory_order_relaxed);
}

void PackCache::NoteGfxSchedRejectStage() const noexcept
{
    gfxSchedRejStage_.fetch_add(1ull, std::memory_order_relaxed);
}

void PackCache::NoteGfxSchedRejectDepthBounds() const noexcept
{
    gfxSchedRejDepthBounds_.fetch_add(1ull, std::memory_order_relaxed);
}

void PackCache::NoteGfxSchedRejectParse() const noexcept
{
    gfxSchedRejParse_.fetch_add(1ull, std::memory_order_relaxed);
}

void PackCache::NoteGfxSchedRejectPackMiss() const noexcept
{
    gfxSchedRejPackMiss_.fetch_add(1ull, std::memory_order_relaxed);
}

void PackCache::NoteGfxSchedRejectPrep() const noexcept
{
    gfxSchedRejPrep_.fetch_add(1ull, std::memory_order_relaxed);
}

void PackCache::NoteLazyRegistered() const noexcept
{
    lazyRegistered_.fetch_add(1ull, std::memory_order_relaxed);
}

void PackCache::NoteLazyMaterialized(bool fromCache, bool fromDedup) const noexcept
{
    lazyMaterialized_.fetch_add(1ull, std::memory_order_relaxed);
    if (fromCache) {
        lazyCacheHits_.fetch_add(1ull, std::memory_order_relaxed);
    }
    if (fromDedup) {
        lazyDedupHits_.fetch_add(1ull, std::memory_order_relaxed);
    }
}

bool PackCache::TryLoad(
    Stage stage,
    const D3D12_SHADER_BYTECODE& originalSource,
    TranslatedShaderRecord& out,
    uint32_t rejectFeatureMask) const noexcept
{
    out = {};
    if (!IsLoaded() || !originalSource.pShaderBytecode ||
        originalSource.BytecodeLength < 32u || originalSource.BytecodeLength > kMaxRecordBytes) {
        return false;
    }
    const auto* source = static_cast<const uint8_t*>(originalSource.pShaderBytecode);
    bool validDxbc = false;
    const size_t containerSize = detail::ResolveDxbcContainerLength(
        source, originalSource.BytecodeLength, &validDxbc);
    if (!validDxbc) {
        return false;
    }
    const auto sha = pc_compat::ComputeSha256Array(source, containerSize);
    const PackIndexEntry* entry = FindIndexEntry(stage, sha);
    if (!entry && containerSize != originalSource.BytecodeLength) {
        const auto fullSha = pc_compat::ComputeSha256Array(source, originalSource.BytecodeLength);
        entry = FindIndexEntry(stage, fullSha);
    }
    if (!entry) {
        lookupMisses_.fetch_add(1ull, std::memory_order_relaxed);
        RecordShaderAudit_(sha, stage, 0u, 0u, false, nullptr);
        return false;
    }
    const uint32_t rejectedBits = entry->featureMask & (rejectFeatureMask | ~kKnownPcshFeatures);
    if (rejectedBits != 0u) {
        rejectedByFeatureMask_.fetch_add(1ull, std::memory_order_relaxed);
        RecordShaderAudit_(entry->sourceSha256, stage, entry->featureMask, rejectedBits, true, nullptr);
        return false;
    }
    if (!LoadRecordFromEntry(*entry, out)) {
        out = {};
        return false;
    }
    lookupHits_.fetch_add(1ull, std::memory_order_relaxed);
    return true;
}

HRESULT PackCache::TryCreateComputePipeline(
    ID3D12Device* device,
    const D3D12_SHADER_BYTECODE& originalCs,
    REFIID iid,
    void** outPso,
    Microsoft::WRL::ComPtr<ID3D12RootSignature>& outRootSig,
    std::shared_ptr<const TranslatedComputePlan>& outPlan,
    uint32_t rejectFeatureMask,
    const PipelineLibraryHooks* libraryHooks) const noexcept
try
{
    outRootSig.Reset();
    outPlan.reset();
    if (!device || !outPso) {
        return E_INVALIDARG;
    }
    *outPso = nullptr;
    const auto* entry = FindMatchingEntry(Stage::Compute, originalCs, rejectFeatureMask);
    if (!entry) return S_FALSE;
    // Canonical 4-phase sync fallback: Prepare -> TryLoad -> CompileAndStore -> Publish.
    // Phase 1: Prepare (immutable root signature, binding plan, DXIL, and cache key).
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rs;
    std::shared_ptr<const TranslatedComputePlan> plan;
    std::vector<uint8_t> dxil;
    HRESULT hr = PrepareComputeFromEntry(device, *entry, rs, plan, dxil);
    if (hr != S_OK || !rs || !plan || dxil.empty()) {
        computePsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
        return FAILED(hr) ? hr : E_FAIL;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = rs.Get();
    desc.CS = {dxil.data(), dxil.size()};
    std::wstring cacheKey;
    bool loadedFromLib = false;
    // Phase 2: TryLoad (via optional PipelineLibrary hooks).
    if (libraryHooks && libraryHooks->tryLoadCompute) {
        cacheKey = BuildUnifiedComputePsoCacheKey(
            plan->hostPipelineIdentity,
            (plan->featureMask & kFeatStaticSamplers) != 0u,
            rs.Get(),
            plan->allStaticSamplersPrimed);
        hr = libraryHooks->tryLoadCompute(libraryHooks->context, cacheKey.c_str(), &desc, iid, outPso);
        if (SUCCEEDED(hr) && *outPso) {
            loadedFromLib = true;
            libraryCacheHits_.fetch_add(1ull, std::memory_order_relaxed);
        }
    }
    // Phase 3: CompileAndStore (native compute PSO creation + optional library store).
    if (!loadedFromLib) {
        hr = device->CreateComputePipelineState(&desc, iid, outPso);
        if (SUCCEEDED(hr) && *outPso && libraryHooks && libraryHooks->storePipeline && !cacheKey.empty()) {
            libraryHooks->storePipeline(libraryHooks->context, cacheKey.c_str(),
                static_cast<ID3D12PipelineState*>(*outPso));
        }
    }
    // Phase 4: Publish (commit outputs and pack telemetry).
    if (FAILED(hr) || !*outPso) {
        computePsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
        return FAILED(hr) ? hr : E_FAIL;
    }
    outRootSig = std::move(rs);
    outPlan = std::move(plan);
    computePsoCreated_.fetch_add(1ull, std::memory_order_relaxed);
    return S_OK;
}
catch (const std::bad_alloc&) {
    computePsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
    return E_OUTOFMEMORY;
}
catch (...) {
    computePsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
    return E_FAIL;
}

std::vector<ShaderAuditEntry> PackCache::SnapshotAuditEntries() const noexcept
try
{
    if (!audit_) {
        return {};
    }
    std::lock_guard<std::mutex> lock(audit_->mutex);
    return audit_->entries;
}
catch (...) {
    return {};
}

std::array<char, 640u> PackCache::FormatTelemetryLine() const noexcept
{
    const auto t = Telemetry();
    std::array<char, 640u> line{};
    std::snprintf(line.data(), line.size(),
        "loaded=%u entries=%u rawBase=%u csCreated=%llu csFailed=%llu vsPsCreated=%llu msPsCreated=%llu "
        "rejFeat=%llu misses=%llu vsPsFailed=%llu msPsFailed=%llu libHits=%llu "
        "msAtt=%llu gfxRej(as=%llu stg=%llu dbt=%llu parse=%llu miss=%llu prep=%llu) "
        "find(miss=%llu featRej=%llu) rejBits(mem=%llu riv=%llu oth=%llu uniqMem=%llu uniqRiv=%llu uniqMiss=%llu) "
        "lazy(reg=%llu mat=%llu hit=%llu dedup=%llu)",
        t.packLoaded ? 1u : 0u, t.entryCount, t.rawViewsBase, static_cast<unsigned long long>(t.computePsoCreated),
        static_cast<unsigned long long>(t.computePsoFailed), static_cast<unsigned long long>(t.graphicsPsoCreated),
        static_cast<unsigned long long>(t.meshPsoCreated), static_cast<unsigned long long>(t.rejectedByFeatureMask),
        static_cast<unsigned long long>(t.lookupMisses), static_cast<unsigned long long>(t.graphicsPsoFailed),
        static_cast<unsigned long long>(t.meshPsoFailed), static_cast<unsigned long long>(t.libraryCacheHits),
        static_cast<unsigned long long>(t.msSchedAttempts),
        static_cast<unsigned long long>(t.gfxSchedRejAs),
        static_cast<unsigned long long>(t.gfxSchedRejStage),
        static_cast<unsigned long long>(t.gfxSchedRejDepthBounds),
        static_cast<unsigned long long>(t.gfxSchedRejParse),
        static_cast<unsigned long long>(t.gfxSchedRejPackMiss),
        static_cast<unsigned long long>(t.gfxSchedRejPrep),
        static_cast<unsigned long long>(t.findPackMisses),
        static_cast<unsigned long long>(t.findFeatureRejects),
        static_cast<unsigned long long>(t.rejectedSlotMemory),
        static_cast<unsigned long long>(t.rejectedRootIndexedViews),
        static_cast<unsigned long long>(t.rejectedOtherFeature),
        static_cast<unsigned long long>(t.distinctRejectedSlotMemory),
        static_cast<unsigned long long>(t.distinctRejectedRootIndexedViews),
        static_cast<unsigned long long>(t.distinctPackMisses),
        static_cast<unsigned long long>(t.lazyRegistered),
        static_cast<unsigned long long>(t.lazyMaterialized),
        static_cast<unsigned long long>(t.lazyCacheHits),
        static_cast<unsigned long long>(t.lazyDedupHits));
    return line;
}

CacheTelemetrySnapshot PackCache::Telemetry() const noexcept
{
    return CacheTelemetrySnapshot{
        IsLoaded(),
        header_.entryCount,
        header_.MaxWave(),
        header_.viewHeapLimit,
        header_.rawViewsBase,
        lookupHits_.load(std::memory_order_relaxed),
        lookupMisses_.load(std::memory_order_relaxed),
        rejectedByFeatureMask_.load(std::memory_order_relaxed),
        bytesRead_.load(std::memory_order_relaxed),
        computePsoCreated_.load(std::memory_order_relaxed),
        computePsoFailed_.load(std::memory_order_relaxed),
        graphicsPsoCreated_.load(std::memory_order_relaxed),
        graphicsPsoFailed_.load(std::memory_order_relaxed),
        meshPsoCreated_.load(std::memory_order_relaxed),
        meshPsoFailed_.load(std::memory_order_relaxed),
        libraryCacheHits_.load(std::memory_order_relaxed),
        msSchedAttempts_.load(std::memory_order_relaxed),
        gfxSchedRejAs_.load(std::memory_order_relaxed),
        gfxSchedRejStage_.load(std::memory_order_relaxed),
        gfxSchedRejDepthBounds_.load(std::memory_order_relaxed),
        gfxSchedRejParse_.load(std::memory_order_relaxed),
        gfxSchedRejPackMiss_.load(std::memory_order_relaxed),
        gfxSchedRejPrep_.load(std::memory_order_relaxed),
        lazyRegistered_.load(std::memory_order_relaxed),
        lazyMaterialized_.load(std::memory_order_relaxed),
        lazyCacheHits_.load(std::memory_order_relaxed),
        lazyDedupHits_.load(std::memory_order_relaxed),
        findPackMisses_.load(std::memory_order_relaxed),
        findFeatureRejects_.load(std::memory_order_relaxed),
        rejectedSlotMemory_.load(std::memory_order_relaxed),
        rejectedRootIndexedViews_.load(std::memory_order_relaxed),
        rejectedOtherFeature_.load(std::memory_order_relaxed),
        distinctRejectedSlotMemory_.load(std::memory_order_relaxed),
        distinctRejectedRootIndexedViews_.load(std::memory_order_relaxed),
        distinctPackMisses_.load(std::memory_order_relaxed),
    };
}

void PackCache::RecordShaderAudit_(
    const std::array<uint8_t, 32>& sha256,
    Stage stage,
    uint32_t featureMask,
    uint32_t rejectedBits,
    bool foundInPack,
    ShaderAuditEntry* outSnapshot) const noexcept
try
{
    if (foundInPack) {
        if ((rejectedBits & kFeatSlotMemory) != 0u) {
            rejectedSlotMemory_.fetch_add(1ull, std::memory_order_relaxed);
        }
        if ((rejectedBits & kFeatRootIndexedViews) != 0u) {
            rejectedRootIndexedViews_.fetch_add(1ull, std::memory_order_relaxed);
        }
        if ((rejectedBits & ~(kFeatSlotMemory | kFeatRootIndexedViews)) != 0u) {
            rejectedOtherFeature_.fetch_add(1ull, std::memory_order_relaxed);
        }
    }
    ShaderAuditEntry snapshot{sha256, stage, featureMask, rejectedBits, 1u, foundInPack};
    if (audit_) {
        std::lock_guard<std::mutex> lock(audit_->mutex);
        for (auto& e : audit_->entries) {
            if (e.stage == stage && e.foundInPack == foundInPack &&
                e.rejectedFeatureBits == rejectedBits && e.sourceSha256 == sha256) {
                if (e.hitCount < (std::numeric_limits<uint32_t>::max)()) {
                    ++e.hitCount;
                }
                snapshot = e;
                if (outSnapshot) {
                    *outSnapshot = snapshot;
                }
                return;
            }
        }
        if (!foundInPack) {
            distinctPackMisses_.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            if ((rejectedBits & kFeatSlotMemory) != 0u) {
                distinctRejectedSlotMemory_.fetch_add(1ull, std::memory_order_relaxed);
            }
            if ((rejectedBits & kFeatRootIndexedViews) != 0u) {
                distinctRejectedRootIndexedViews_.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
        if (audit_->entries.size() < AuditState::kMaxEntries) {
            audit_->entries.push_back(snapshot);
        }
    }
    if (outSnapshot) {
        *outSnapshot = snapshot;
    }
}
catch (...) {
}

} // namespace pc_compat::translated_shader_cache
