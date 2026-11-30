#include "../scarlett_translated_shader_cache.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace pc_compat::translated_shader_cache {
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

// Self-contained FIPS 180-4 SHA-256 (zero external crypto or bridge lib dependency).
void ComputeSha256(const void* data, size_t len, std::array<uint8_t, 32>& out) noexcept
{
    static constexpr uint32_t kRound[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
    };
    uint32_t h[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };
    const auto rotr = [](uint32_t x, uint32_t n) noexcept { return (x >> n) | (x << (32u - n)); };
    const auto compress = [&](const uint8_t block[64]) noexcept {
        uint32_t w[64]{};
        for (uint32_t i = 0u; i < 16u; ++i) {
            w[i] = (static_cast<uint32_t>(block[i * 4u]) << 24u) |
                   (static_cast<uint32_t>(block[i * 4u + 1u]) << 16u) |
                   (static_cast<uint32_t>(block[i * 4u + 2u]) << 8u) |
                   static_cast<uint32_t>(block[i * 4u + 3u]);
        }
        for (uint32_t i = 16u; i < 64u; ++i) {
            const uint32_t s0 = rotr(w[i - 15u], 7u) ^ rotr(w[i - 15u], 18u) ^ (w[i - 15u] >> 3u);
            const uint32_t s1 = rotr(w[i - 2u], 17u) ^ rotr(w[i - 2u], 19u) ^ (w[i - 2u] >> 10u);
            w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
        for (uint32_t i = 0u; i < 64u; ++i) {
            const uint32_t s1 = rotr(e, 6u) ^ rotr(e, 11u) ^ rotr(e, 25u);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t t1 = hh + s1 + ch + kRound[i] + w[i];
            const uint32_t s0 = rotr(a, 2u) ^ rotr(a, 13u) ^ rotr(a, 22u);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t t2 = s0 + maj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    };

    const auto* bytes = static_cast<const uint8_t*>(data);
    size_t pos = 0u;
    while (len - pos >= 64u) {
        compress(bytes + pos);
        pos += 64u;
    }
    uint8_t tail[128]{};
    const size_t rem = len - pos;
    if (rem > 0u) {
        std::memcpy(tail, bytes + pos, rem);
    }
    tail[rem] = 0x80u;
    const size_t padLen = (rem < 56u) ? 64u : 128u;
    const uint64_t bitLen = static_cast<uint64_t>(len) * 8ull;
    for (uint32_t i = 0u; i < 8u; ++i) {
        tail[padLen - 1u - i] = static_cast<uint8_t>((bitLen >> (8u * i)) & 0xFFu);
    }
    compress(tail);
    if (padLen == 128u) {
        compress(tail + 64u);
    }
    for (uint32_t i = 0u; i < 8u; ++i) {
        out[i * 4u] = static_cast<uint8_t>(h[i] >> 24u);
        out[i * 4u + 1u] = static_cast<uint8_t>((h[i] >> 16u) & 0xFFu);
        out[i * 4u + 2u] = static_cast<uint8_t>((h[i] >> 8u) & 0xFFu);
        out[i * 4u + 3u] = static_cast<uint8_t>(h[i] & 0xFFu);
    }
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
    if (dxil.size() < 32u || std::memcmp(dxil.data(), "DXBC", 4u) != 0) {
        return false;
    }
    const uint32_t totalSize = detail::ReadU32(dxil.data() + 24u);
    const uint32_t partCount = detail::ReadU32(dxil.data() + 28u);
    if (detail::ReadU32(dxil.data() + 20u) != 1u || totalSize != dxil.size() ||
        partCount == 0u || partCount > 64u ||
        static_cast<size_t>(partCount) > (dxil.size() - 32u) / 4u) {
        return false;
    }
    const size_t tableEnd = 32u + 4u * static_cast<size_t>(partCount);
    for (uint32_t i = 0u; i < partCount; ++i) {
        const size_t off = detail::ReadU32(dxil.data() + 32u + 4u * i);
        if (off < tableEnd || off > dxil.size() - 8u) {
            return false;
        }
        const uint32_t size = detail::ReadU32(dxil.data() + off + 4u);
        const size_t payload = off + 8u;
        if (size > dxil.size() - payload) {
            return false;
        }
        if (std::memcmp(dxil.data() + off, "DXIL", 4u) == 0) {
            if (size < 24u || std::memcmp(dxil.data() + payload + 8u, "DXIL", 4u) != 0) {
                return false;
            }
            const uint32_t progKind = detail::ReadU32(dxil.data() + payload) >> 16u;
            return progKind == static_cast<uint32_t>(expected);
        }
    }
    return false;
}

bool ParsePcshRecord(std::span<const uint8_t> raw, Stage expectedStage,
                     TranslatedShaderRecord& out) noexcept
try
{
    out = {};
    if (raw.size() < kRecordHeaderBytes || std::memcmp(raw.data(), "PCSH", 4u) != 0) {
        return false;
    }
    const uint8_t* p = raw.data();
    const uint32_t version = detail::ReadU32(p + 4u);
    const uint32_t stageVal = detail::ReadU32(p + 8u);
    if ((version != kFormatVersion &&
         version != kTableSpanRecordVersion &&
         version != kHalfViewsRecordVersion) ||
        stageVal != static_cast<uint32_t>(expectedStage)) {
        return false;
    }
    out.stage = expectedStage;
    out.targetFlags = detail::ReadU32(p + 12u);
    out.viewHeapLimit = detail::ReadU32(p + 16u);
    out.rawViewsBase = detail::ReadU32(p + 20u);
    out.userDataDwords = detail::ReadU32(p + 24u);
    const uint32_t udCount = detail::ReadU32(p + 28u);
    const uint32_t sampCount = detail::ReadU32(p + 32u);
    const uint32_t cbvCount = detail::ReadU32(p + 36u);
    const uint32_t srvCount = detail::ReadU32(p + 40u);
    const uint32_t uavCount = detail::ReadU32(p + 44u);
    const uint32_t rivCount = detail::ReadU32(p + 48u);
    const uint32_t dxilSize = detail::ReadU32(p + 52u);
    std::memcpy(out.sourceSha256.data(), p + 56u, 32u);
    std::memcpy(out.sourceDxbcHash.data(), p + 88u, 16u);
    out.featureMask = detail::ReadU32(p + 104u);

    if (out.userDataDwords > kMaxUserDataDwords || udCount > 256u || sampCount > 128u ||
        cbvCount > 64u || srvCount > 64u || uavCount > 64u || rivCount > 128u ||
        dxilSize < 32u || dxilSize > kMaxRecordBytes) {
        return false;
    }
    const size_t rootBytes = static_cast<size_t>(cbvCount) + srvCount + uavCount;
    const size_t rootPad = (4u - (rootBytes % 4u)) % 4u;
    const size_t expectedBytes =
        static_cast<size_t>(kRecordHeaderBytes) +
        static_cast<size_t>(udCount) * 16u +
        static_cast<size_t>(sampCount) * 40u +
        rootBytes + rootPad +
        static_cast<size_t>(rivCount) * 12u +
        static_cast<size_t>(dxilSize);
    if (expectedBytes > raw.size()) {
        return false;
    }
    const size_t spanBytes = raw.size() - expectedBytes;
    if (version == kHalfViewsRecordVersion) {
        if ((out.featureMask & kFeatHalfViews) == 0u ||
            spanBytes < 8u || (spanBytes % 8u) != 0u) {
            return false;
        }
    } else if ((out.featureMask & kFeatHalfViews) != 0u ||
               (version == kFormatVersion && spanBytes != 0u) ||
               spanBytes % 8u != 0u || spanBytes / 8u > 256u) {
        return false;
    }

    size_t off = kRecordHeaderBytes;
    out.userData.resize(udCount);
    for (uint32_t i = 0u; i < udCount; ++i) {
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

    out.staticSamplers.resize(sampCount);
    for (uint32_t i = 0u; i < sampCount; ++i) {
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

    out.rootCbvs.assign(p + off, p + off + cbvCount);
    off += cbvCount;
    out.rootSrvs.assign(p + off, p + off + srvCount);
    off += srvCount;
    out.rootUavs.assign(p + off, p + off + uavCount);
    off += uavCount + rootPad;

    out.rootIndexedViews.resize(rivCount);
    for (uint32_t i = 0u; i < rivCount; ++i) {
        auto& v = out.rootIndexedViews[i];
        v.tableSlot = p[off];
        v.constantSlot = p[off + 1u];
        v.shift = p[off + 2u];
        v.constantDword = detail::ReadU32(p + off + 4u);
        v.byteOffset = detail::ReadU32(p + off + 8u);
        off += 12u;
    }

    out.dxil.assign(p + off, p + off + dxilSize);
    if (version == kHalfViewsRecordVersion) {
        std::vector<pc_compat::HalfViewPcshTableSpan> parsedSpans;
        if (!pc_compat::ParsePcshV3Trailer(raw.subspan(expectedBytes), parsedSpans, out.halfViews)) {
            out = {};
            return false;
        }
        out.tableSpans.reserve(parsedSpans.size());
        for (const auto& s : parsedSpans) {
            out.tableSpans.push_back({s.slot, s.hasCbv, s.descriptors});
        }
    } else {
        for (off = expectedBytes; off < raw.size(); off += 8u) {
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
      fileSize_(other.fileSize_),
      header_(other.header_),
      index_(std::move(other.index_)),
      dxbcIndex_(std::move(other.dxbcIndex_)),
      audit_(std::move(other.audit_))
{
    other.file_ = INVALID_HANDLE_VALUE;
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
    dxbcIndex_.resize(entries.size());
    for (size_t i = 0u; i < entries.size(); ++i) {
        dxbcIndex_[i] = static_cast<uint32_t>(i);
    }
    std::sort(dxbcIndex_.begin(), dxbcIndex_.end(),
        [&entries](uint32_t lhs, uint32_t rhs) noexcept {
            const auto& a = entries[lhs];
            const auto& b = entries[rhs];
            return a.stage != b.stage ? a.stage < b.stage : a.sourceDxbcHash < b.sourceDxbcHash;
        });
    fileSize_ = totalBytes;
    header_ = hdr;
    index_ = std::move(entries);
    return true;
}
catch (...) {
    Close();
    return false;
}

void PackCache::Close() noexcept
{
    if (file_ != INVALID_HANDLE_VALUE) {
        CloseHandle(file_);
        file_ = INVALID_HANDLE_VALUE;
    }
    fileSize_ = 0ull;
    header_ = {};
    index_.clear();
    dxbcIndex_.clear();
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

const PackIndexEntry* PackCache::TryLookupByDxbcHash(
    Stage stage, const std::array<uint8_t, 16>& hash) const noexcept
{
    if (!IsLoaded() || hash == std::array<uint8_t, 16>{}) {
        return nullptr;
    }
    const auto stageVal = static_cast<uint32_t>(stage);
    const auto it = std::lower_bound(dxbcIndex_.begin(), dxbcIndex_.end(), stageVal,
        [this, &hash](uint32_t i, uint32_t stageKey) noexcept {
            const auto& entry = index_[i];
            return entry.stage != stageKey ? entry.stage < stageKey : entry.sourceDxbcHash < hash;
        });
    if (it == dxbcIndex_.end()) {
        return nullptr;
    }
    const auto& entry = index_[*it];
    if (entry.stage != stageVal || entry.sourceDxbcHash != hash) {
        return nullptr;
    }
    const auto next = it + 1;
    if (next != dxbcIndex_.end() && index_[*next].stage == stageVal &&
        index_[*next].sourceDxbcHash == hash) {
        return nullptr;
    }
    return &entry;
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
    size_t hashLen = original.BytecodeLength;
    const bool isDxbc = (std::memcmp(bytes, "DXBC", 4u) == 0);
    if (isDxbc && detail::ReadU32(bytes + 20u) == 1u) {
        const uint32_t containerSize = detail::ReadU32(bytes + 24u);
        if (containerSize >= 32u && containerSize <= original.BytecodeLength) {
            hashLen = containerSize;
        }
    }
    std::array<uint8_t, 32> sha256{};
    ComputeSha256(bytes, hashLen, sha256);
    const PackIndexEntry* entry = FindIndexEntry(stage, sha256);
    if (!entry && hashLen != original.BytecodeLength) {
        // Keep the canonical container hash for audit and offline filtering.
        // The full buffer can contain title-side alignment padding.
        std::array<uint8_t, 32> fullSha256{};
        ComputeSha256(bytes, original.BytecodeLength, fullSha256);
        entry = FindIndexEntry(stage, fullSha256);
    }
    if (!entry) {
        const PackIndexEntry* digestFallback = nullptr;
        if (isDxbc) {
            std::array<uint8_t, 16> dxbcHash{};
            std::memcpy(dxbcHash.data(), bytes + 4u, 16u);
            digestFallback = TryLookupByDxbcHash(stage, dxbcHash);
        }
        // A linked MS/PS key identifies both source containers by SHA-256.
        // Prefer that exact match to the weaker standalone DXBC header digest.
        if (stage == Stage::Mesh && linkedMesh &&
            FindLinkedMeshPair(original, linkedMesh->pixel, rejectFeatureMask,
                               linkedMesh->auditMissingPair && !digestFallback,
                               entry, linkedMesh->pixelEntry)) {
            return entry;
        }
        entry = digestFallback;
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
        const uint32_t size = detail::ReadU32(bytes + 24u);
        const bool sizedContainer = std::memcmp(bytes, "DXBC", 4u) == 0 &&
            detail::ReadU32(bytes + 20u) == 1u && size >= 32u && size <= stage.BytecodeLength;
        ComputeSha256(bytes, sizedContainer ? size : stage.BytecodeLength, hash);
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
    std::array<uint8_t, 32> key{};
    ComputeSha256(input.data(), input.size(), key);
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
    if (!IsLoaded() || entry.recordSize < kRecordHeaderBytes || entry.recordSize > kMaxRecordBytes) {
        return false;
    }
    std::vector<uint8_t> raw(entry.recordSize);
    if (!ReadExactAtOffset(file_, entry.recordOffset, raw.data(), entry.recordSize)) {
        return false;
    }
    bytesRead_.fetch_add(entry.recordSize, std::memory_order_relaxed);
    // Every consumer (including lazy PSO template preparation) must validate
    // the record against the index used for lookup and feature gating.
    if (!ParsePcshRecord(raw, static_cast<Stage>(entry.stage), out) ||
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
    const HRESULT hr = SynthesizeTranslatedRootSignatureWithStrides(
        device, stages, !isMesh, rootDescs, rs.GetAddressOf(), &strides, &memory);
    if (FAILED(hr) || !rs) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    auto plan = std::make_shared<TranslatedGraphicsPlan>();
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
    TranslatedShaderRecord rec{};
    if (!LoadRecordFromEntry(entry, rec)) {
        return S_FALSE;
    }
    const StageSynthesisInput stages[1] = {{&rec, D3D12_SHADER_VISIBILITY_ALL}};
    std::vector<DesktopRootDescriptorBind> rootDescs;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rs;
    TranslatedStrideBindings strides{};
    TranslatedMemoryBindings memory{};
    const HRESULT hr = SynthesizeTranslatedRootSignatureWithStrides(
        device, stages, false, rootDescs, rs.GetAddressOf(), &strides, &memory);
    if (FAILED(hr) || !rs) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    auto plan = std::make_shared<TranslatedComputePlan>();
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
    outRootSig = std::move(rs);
    outPlan = std::move(plan);
    outDxil = std::move(rec.dxil);
    return S_OK;
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

HRESULT PackCache::PrepareGraphicsOrMeshFromEntries(
    ID3D12Device* device,
    const PackIndexEntry& primaryEntry,
    const PackIndexEntry* psEntry,
    bool isMesh,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& fixedDesc,
    Microsoft::WRL::ComPtr<ID3D12RootSignature>& outRootSig,
    std::shared_ptr<const TranslatedGraphicsPlan>& outPlan,
    std::vector<uint8_t>& outPrimaryDxil,
    std::vector<uint8_t>& outPsDxil) const noexcept
try
{
    outRootSig.Reset();
    outPlan.reset();
    outPrimaryDxil.clear();
    outPsDxil.clear();
    PreparedGraphicsTemplate tmpl{};
    const HRESULT hr = PrepareGraphicsTemplateFromEntries(
        device, primaryEntry, psEntry, isMesh, tmpl);
    if (hr != S_OK || !tmpl.translatedRoot || !tmpl.basePlanTemplate) {
        return hr;
    }
    auto plan = CloneGraphicsPlanWithFixedState(*tmpl.basePlanTemplate, fixedDesc, isMesh);
    if (!plan) {
        return E_OUTOFMEMORY;
    }
    outRootSig = std::move(tmpl.translatedRoot);
    outPlan = std::move(plan);
    outPrimaryDxil = std::move(tmpl.primaryDxil);
    outPsDxil = std::move(tmpl.psDxil);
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

void PackCache::NoteEagerRegistered() const noexcept
{
    eagerRegistered_.fetch_add(1ull, std::memory_order_relaxed);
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
    if (std::memcmp(source, "DXBC", 4u) != 0 || detail::ReadU32(source + 20u) != 1u) {
        return false;
    }
    const uint32_t containerSize = detail::ReadU32(source + 24u);
    if (containerSize < 32u || containerSize > originalSource.BytecodeLength) {
        return false;
    }
    std::array<uint8_t, 32> sha{};
    ComputeSha256(source, containerSize, sha);
    const PackIndexEntry* entry = FindIndexEntry(stage, sha);
    if (!entry) {
        std::array<uint8_t, 16> hash{};
        std::memcpy(hash.data(), source + 4u, hash.size());
        entry = TryLookupByDxbcHash(stage, hash);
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
    TranslatedShaderRecord rec{};
    if (!TryLoad(Stage::Compute, originalCs, rec, rejectFeatureMask)) {
        return S_FALSE;
    }
    const StageSynthesisInput stages[1] = {{&rec, D3D12_SHADER_VISIBILITY_ALL}};
    std::vector<DesktopRootDescriptorBind> rootDescs;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rs;
    TranslatedStrideBindings strides{};
    TranslatedMemoryBindings memory{};
    HRESULT hr = SynthesizeTranslatedRootSignatureWithStrides(
        device, stages, false, rootDescs, rs.GetAddressOf(), &strides, &memory);
    if (FAILED(hr) || !rs) {
        computePsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
        return FAILED(hr) ? hr : E_FAIL;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = rs.Get();
    desc.CS = {rec.dxil.data(), rec.dxil.size()};
    auto plan = std::make_shared<TranslatedComputePlan>();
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
            computePsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
            return E_OUTOFMEMORY;
        }
    }
    wchar_t cacheKey[96]{};
    bool loadedFromLib = false;
    if (libraryHooks && libraryHooks->tryLoadCompute) {
        detail::FormatPsoCacheKeyName(cacheKey, L'C', plan->sourceSha256, nullptr,
            static_cast<uint64_t>(plan->featureMask));
        hr = libraryHooks->tryLoadCompute(libraryHooks->context, cacheKey, &desc, iid, outPso);
        if (SUCCEEDED(hr) && *outPso) {
            loadedFromLib = true;
            libraryCacheHits_.fetch_add(1ull, std::memory_order_relaxed);
        }
    }
    if (!loadedFromLib) {
        hr = device->CreateComputePipelineState(&desc, iid, outPso);
        if (SUCCEEDED(hr) && *outPso && libraryHooks && libraryHooks->storePipeline && cacheKey[0] != L'\0') {
            libraryHooks->storePipeline(libraryHooks->context, cacheKey,
                static_cast<ID3D12PipelineState*>(*outPso));
        }
    }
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

HRESULT PackCache::TryCreateGraphicsPipeline(
    ID3D12Device* device,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& baseDesc,
    REFIID iid,
    void** outPso,
    Microsoft::WRL::ComPtr<ID3D12RootSignature>& outRootSig,
    std::shared_ptr<const TranslatedGraphicsPlan>& outPlan,
    uint32_t rejectFeatureMask,
    const PipelineLibraryHooks* libraryHooks) const noexcept
try
{
    outRootSig.Reset();
    outPlan.reset();
    if (!device || !outPso || !baseDesc.VS.pShaderBytecode || baseDesc.VS.BytecodeLength == 0u) {
        return E_INVALIDARG;
    }
    *outPso = nullptr;
    TranslatedShaderRecord vsRec{};
    if (!TryLoad(Stage::Vertex, baseDesc.VS, vsRec, rejectFeatureMask)) {
        return S_FALSE;
    }
    const bool hasPs = (baseDesc.PS.pShaderBytecode != nullptr && baseDesc.PS.BytecodeLength != 0u);
    TranslatedShaderRecord psRec{};
    if (hasPs && !TryLoad(Stage::Pixel, baseDesc.PS, psRec, rejectFeatureMask)) {
        return S_FALSE;
    }
    std::vector<StageSynthesisInput> stages;
    stages.push_back({&vsRec, D3D12_SHADER_VISIBILITY_VERTEX});
    if (hasPs) {
        stages.push_back({&psRec, D3D12_SHADER_VISIBILITY_PIXEL});
    }
    std::vector<DesktopRootDescriptorBind> rootDescs;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rs;
    TranslatedStrideBindings strides{};
    TranslatedMemoryBindings memory{};
    HRESULT hr = SynthesizeTranslatedRootSignatureWithStrides(
        device, stages, true, rootDescs, rs.GetAddressOf(), &strides, &memory);
    if (FAILED(hr) || !rs) {
        graphicsPsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
        return FAILED(hr) ? hr : E_FAIL;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = baseDesc;
    detail::SanitizeIntegerRtBlend(desc);
    desc.PrimitiveTopologyType =
        detail::SanitizeGraphicsPrimitiveTopologyType(desc.PrimitiveTopologyType);
    desc.pRootSignature = rs.Get();
    desc.VS = {vsRec.dxil.data(), vsRec.dxil.size()};
    desc.PS = hasPs ? D3D12_SHADER_BYTECODE{psRec.dxil.data(), psRec.dxil.size()}
                    : D3D12_SHADER_BYTECODE{};
    desc.CachedPSO = {};
    auto plan = std::make_shared<TranslatedGraphicsPlan>();
    plan->vs = MakeTranslatedStagePlan(vsRec, 0u);
    plan->hasPs = hasPs;
    if (hasPs) {
        plan->ps = MakeTranslatedStagePlan(psRec, 1u);
    }
    plan->rootDescriptors = std::move(rootDescs);
    plan->featureMask = vsRec.featureMask | (hasPs ? psRec.featureMask : 0u);
    plan->viewHeapLimit = vsRec.viewHeapLimit;
    plan->strides = strides;
    plan->memory = memory;
    plan->primarySha256 = vsRec.sourceSha256;
    if (hasPs) {
        plan->psSha256 = psRec.sourceSha256;
    }
    plan->rawViewsBase = vsRec.rawViewsBase;
    plan->numRenderTargets = (std::min)(desc.NumRenderTargets, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
    for (UINT i = 0u; i < plan->numRenderTargets; ++i) {
        plan->rtvFormats[i] = desc.RTVFormats[i];
    }
    plan->dsvFormat = desc.DSVFormat;
    plan->sampleCount = desc.SampleDesc.Count ? desc.SampleDesc.Count : 1u;
    if (desc.InputLayout.NumElements > 0u && desc.InputLayout.pInputElementDescs) {
        detail::PopulatePlanInputElements(desc.InputLayout, plan->inputElements);
    }
    wchar_t cacheKey[96]{};
    bool loadedFromLib = false;
    if (libraryHooks && libraryHooks->tryLoadGraphics) {
        const uint64_t stateHash = detail::HashGraphicsFixedState(desc);
        detail::FormatPsoCacheKeyName(cacheKey, plan->PipelineCacheTag(), plan->primarySha256,
            hasPs ? &plan->psSha256 : nullptr, stateHash);
        hr = libraryHooks->tryLoadGraphics(libraryHooks->context, cacheKey, &desc, iid, outPso);
        if (SUCCEEDED(hr) && *outPso) {
            loadedFromLib = true;
            libraryCacheHits_.fetch_add(1ull, std::memory_order_relaxed);
        }
    }
    if (!loadedFromLib) {
        hr = device->CreateGraphicsPipelineState(&desc, iid, outPso);
        if (SUCCEEDED(hr) && *outPso && libraryHooks && libraryHooks->storePipeline && cacheKey[0] != L'\0') {
            libraryHooks->storePipeline(libraryHooks->context, cacheKey,
                static_cast<ID3D12PipelineState*>(*outPso));
        }
    }
    if (FAILED(hr) || !*outPso) {
        graphicsPsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
        return FAILED(hr) ? hr : E_FAIL;
    }
    outRootSig = std::move(rs);
    outPlan = std::move(plan);
    graphicsPsoCreated_.fetch_add(1ull, std::memory_order_relaxed);
    return S_OK;
}
catch (const std::bad_alloc&) {
    graphicsPsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
    return E_OUTOFMEMORY;
}
catch (...) {
    graphicsPsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
    return E_FAIL;
}

HRESULT PackCache::TryCreateMeshGraphicsPipeline(
    ID3D12Device* device,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& baseDesc,
    REFIID iid,
    void** outPso,
    Microsoft::WRL::ComPtr<ID3D12RootSignature>& outRootSig,
    std::shared_ptr<const TranslatedGraphicsPlan>& outPlan,
    uint32_t rejectFeatureMask,
    const PipelineLibraryHooks* libraryHooks) const noexcept
try
{
    outRootSig.Reset();
    outPlan.reset();
    if (!outPso) {
        return E_POINTER;
    }
    *outPso = nullptr;
    if (!device || !baseDesc.VS.pShaderBytecode || !baseDesc.VS.BytecodeLength ||
        baseDesc.NumRenderTargets > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT ||
        baseDesc.GS.BytecodeLength || baseDesc.HS.BytecodeLength || baseDesc.DS.BytecodeLength ||
        baseDesc.StreamOutput.NumEntries) {
        return E_INVALIDARG;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 options{};
    Microsoft::WRL::ComPtr<ID3D12Device2> device2;
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &options, sizeof(options))) ||
        options.MeshShaderTier < D3D12_MESH_SHADER_TIER_1 ||
        FAILED(device->QueryInterface(IID_PPV_ARGS(device2.GetAddressOf())))) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    TranslatedShaderRecord msRec{};
    TranslatedShaderRecord psRec{};
    const bool hasPs = baseDesc.PS.BytecodeLength != 0u;
    if (!TryLoad(Stage::Mesh, baseDesc.VS, msRec, rejectFeatureMask) ||
        (hasPs && !TryLoad(Stage::Pixel, baseDesc.PS, psRec, rejectFeatureMask))) {
        return S_FALSE;
    }
    const StageSynthesisInput stages[] = {
        {&msRec, D3D12_SHADER_VISIBILITY_MESH},
        {&psRec, D3D12_SHADER_VISIBILITY_PIXEL},
    };
    auto plan = std::make_shared<TranslatedGraphicsPlan>();
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rs;
    HRESULT hr = SynthesizeTranslatedRootSignatureWithStrides(
        device, std::span(stages, hasPs ? 2u : 1u), false,
        plan->rootDescriptors, rs.GetAddressOf(), &plan->strides, &plan->memory);
    if (FAILED(hr)) {
        meshPsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
        return hr;
    }
    D3D12_RT_FORMAT_ARRAY formats{};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC sanitizedDesc = baseDesc;
    for (UINT i = sanitizedDesc.NumRenderTargets; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        sanitizedDesc.RTVFormats[i] = DXGI_FORMAT_UNKNOWN;
    }
    if (sanitizedDesc.SampleDesc.Count == 0u) {
        sanitizedDesc.SampleDesc = {1u, 0u};
    }
    detail::SanitizeIntegerRtBlend(sanitizedDesc);
    sanitizedDesc.PrimitiveTopologyType =
        detail::ResolveMeshOutputTopologyType(msRec.dxil, sanitizedDesc.PrimitiveTopologyType);
    std::copy_n(sanitizedDesc.RTVFormats, sanitizedDesc.NumRenderTargets, formats.RTFormats);
    formats.NumRenderTargets = sanitizedDesc.NumRenderTargets;
    alignas(void*) std::array<std::byte, 1024u> bytes{};
    size_t length = 0u;
    const auto append = [&]<typename T>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type, const T& value) {
        static_assert(alignof(T) <= alignof(void*));
        constexpr size_t payload = (sizeof(type) + alignof(T) - 1u) & ~(alignof(T) - 1u);
        std::memcpy(bytes.data() + length, &type, sizeof(type));
        std::memcpy(bytes.data() + length + payload, &value, sizeof(value));
        length += (payload + sizeof(value) + alignof(void*) - 1u) & ~(alignof(void*) - 1u);
    };
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, rs.Get());
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, D3D12_SHADER_BYTECODE{msRec.dxil.data(), msRec.dxil.size()});
    if (hasPs) {
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE{psRec.dxil.data(), psRec.dxil.size()});
    }
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, sanitizedDesc.BlendState);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, sanitizedDesc.SampleMask);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, sanitizedDesc.RasterizerState);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, sanitizedDesc.DepthStencilState);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, sanitizedDesc.PrimitiveTopologyType);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, formats);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, sanitizedDesc.DSVFormat);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, sanitizedDesc.SampleDesc);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK, sanitizedDesc.NodeMask);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS, sanitizedDesc.Flags);
    const D3D12_PIPELINE_STATE_STREAM_DESC stream{length, bytes.data()};
    plan->hasMs = true;
    wchar_t cacheKey[96]{};
    bool loadedFromLib = false;
    if (libraryHooks && libraryHooks->tryLoadStream) {
        const uint64_t stateHash = detail::HashGraphicsFixedState(sanitizedDesc);
        detail::FormatPsoCacheKeyName(cacheKey, plan->PipelineCacheTag(), msRec.sourceSha256,
            hasPs ? &psRec.sourceSha256 : nullptr, stateHash);
        hr = libraryHooks->tryLoadStream(libraryHooks->context, cacheKey, &stream, iid, outPso);
        if (SUCCEEDED(hr) && *outPso) {
            loadedFromLib = true;
            libraryCacheHits_.fetch_add(1ull, std::memory_order_relaxed);
        }
    }
    if (!loadedFromLib) {
        hr = device2->CreatePipelineState(&stream, iid, outPso);
        if (SUCCEEDED(hr) && *outPso && libraryHooks && libraryHooks->storePipeline && cacheKey[0] != L'\0') {
            libraryHooks->storePipeline(libraryHooks->context, cacheKey,
                static_cast<ID3D12PipelineState*>(*outPso));
        }
    }
    if (FAILED(hr) || !*outPso) {
        meshPsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
        return FAILED(hr) ? hr : E_FAIL;
    }
    plan->ms = MakeTranslatedStagePlan(msRec, 0u);
    plan->hasPs = hasPs;
    if (hasPs) {
        plan->ps = MakeTranslatedStagePlan(psRec, 1u);
    }
    plan->featureMask = msRec.featureMask | psRec.featureMask;
    plan->viewHeapLimit = msRec.viewHeapLimit;
    plan->primarySha256 = msRec.sourceSha256;
    if (hasPs) {
        plan->psSha256 = psRec.sourceSha256;
    }
    plan->rawViewsBase = msRec.rawViewsBase;
    plan->numRenderTargets = formats.NumRenderTargets;
    for (UINT i = 0u; i < plan->numRenderTargets; ++i) {
        plan->rtvFormats[i] = formats.RTFormats[i];
    }
    plan->dsvFormat = sanitizedDesc.DSVFormat;
    plan->sampleCount = sanitizedDesc.SampleDesc.Count ? sanitizedDesc.SampleDesc.Count : 1u;
    outRootSig = std::move(rs);
    outPlan = std::move(plan);
    meshPsoCreated_.fetch_add(1ull, std::memory_order_relaxed);
    return S_OK;
}
catch (const std::bad_alloc&) {
    meshPsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
    return E_OUTOFMEMORY;
}
catch (...) {
    meshPsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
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
        "lazy(on=%u reg=%llu mat=%llu hit=%llu dedup=%llu eagerReg=%llu)",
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
        LazyTranslatedPsoEnabled() ? 1u : 0u,
        static_cast<unsigned long long>(t.lazyRegistered),
        static_cast<unsigned long long>(t.lazyMaterialized),
        static_cast<unsigned long long>(t.lazyCacheHits),
        static_cast<unsigned long long>(t.lazyDedupHits),
        static_cast<unsigned long long>(t.eagerRegistered));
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
        eagerRegistered_.load(std::memory_order_relaxed),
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
