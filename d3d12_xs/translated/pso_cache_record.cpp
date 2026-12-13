#if defined(PC_COMPAT_ENABLE_OWNED_CPP_COMPUTE_PILOT)

#include "pso_cache_record.h"

#include "common/sha256.h"

#include <algorithm>

namespace pc_compat::translated_shader_cache::owned_cpp_compute {
namespace {

using Bytes = std::span<const std::uint8_t>;
using MutableBytes = std::span<std::uint8_t>;

// Preserve byte-for-byte the validated single-record replay framing.
// Changing the consumer name does not define a second on-disk format.
constexpr std::array<std::uint8_t, 8> kMagic{'B', 'X', 'R', 'P', 'V', 'L', 'T', 0};
constexpr std::uint32_t kVersion = 1;
constexpr std::size_t kVersionOffset = 8, kReservedOffset = 12, kIdentityOffset = 16;
constexpr std::size_t kPartsOffset = kIdentityOffset + CacheIdentity{}.size();
constexpr std::size_t kLengthBytes = 8, kPartHeaderBytes = kLengthBytes + CacheIdentity{}.size();
// Shader, serialized root and complete native snapshot, each exactly once.
constexpr std::array<std::size_t, 3> kMaxPartBytes{1024u * 1024u, 4096u, 64u * 1024u * 1024u};
constexpr std::size_t kHeaderBytes = kPartsOffset + kPartHeaderBytes * kMaxPartBytes.size();
constexpr std::size_t kMaxEncodedBytes = kHeaderBytes + kMaxPartBytes[0] +
                                        kMaxPartBytes[1] + kMaxPartBytes[2];
static_assert(kHeaderBytes == 168);

bool HasIdentity(const CacheIdentity& identity) noexcept
{
    return std::any_of(identity.begin(), identity.end(), [](std::uint8_t b) { return b != 0; });
}

void StoreLE(MutableBytes dst, std::uint64_t value) noexcept
{
    for (auto& byte : dst) {
        byte = static_cast<std::uint8_t>(value);
        value >>= 8u;
    }
}

std::uint64_t LoadLE(Bytes src) noexcept
{
    std::uint64_t value = 0;
    for (std::size_t n = src.size(); n > 0; --n) {
        value = (value << 8u) | src[n - 1u];
    }
    return value;
}

} // namespace

std::size_t MaxCacheRecordBytes() noexcept
{
    return kMaxEncodedBytes;
}

bool EncodeCacheRecord(const CacheIdentity& identity, const CacheRecordView& input,
                       std::vector<std::uint8_t>& encoded) noexcept
{
    if (!HasIdentity(identity)) return false;
    const std::array parts{input.shader, input.root, input.nativeSnapshot};
    std::size_t total = kHeaderBytes;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (parts[i].empty() || parts[i].size() > kMaxPartBytes[i]) return false;
        total += parts[i].size();
    }

    try {
        std::vector<std::uint8_t> result;
        result.reserve(total);
        result.resize(kHeaderBytes, 0);
        MutableBytes header{result};
        std::copy(kMagic.begin(), kMagic.end(), header.begin());
        StoreLE(header.subspan(kVersionOffset, 4), kVersion);
        std::copy(identity.begin(), identity.end(), header.subspan(kIdentityOffset, identity.size()).begin());
        for (std::size_t i = 0; i < parts.size(); ++i) {
            const std::size_t metadata = kPartsOffset + i * kPartHeaderBytes;
            StoreLE(header.subspan(metadata, kLengthBytes), parts[i].size());
            const auto digest = ComputeSha256Array(parts[i].data(), parts[i].size());
            std::copy(digest.begin(), digest.end(),
                      header.subspan(metadata + kLengthBytes, digest.size()).begin());
        }
        for (const auto& part : parts) {
            result.insert(result.end(), part.begin(), part.end());
        }
        encoded.swap(result);
        return true;
    } catch (...) {
        return false;
    }
}

bool DecodeCacheRecord(Bytes encoded, const CacheIdentity& expected, CacheRecordView& output) noexcept
{
    if (encoded.size() < kHeaderBytes || encoded.size() > kMaxEncodedBytes || !HasIdentity(expected) ||
        !std::equal(kMagic.begin(), kMagic.end(), encoded.begin()) ||
        LoadLE(encoded.subspan(kVersionOffset, 4)) != kVersion ||
        LoadLE(encoded.subspan(kReservedOffset, 4)) != 0 ||
        !std::equal(expected.begin(), expected.end(),
                    encoded.subspan(kIdentityOffset, expected.size()).begin())) {
        return false;
    }

    // Validate the whole framing and all contents before exposing any view.
    // Neither a valid prefix nor bytes appended after the snapshot may hit.
    std::array<Bytes, 3> parts{};
    std::size_t cursor = kHeaderBytes;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const std::size_t metadata = kPartsOffset + i * kPartHeaderBytes;
        const std::uint64_t length = LoadLE(encoded.subspan(metadata, kLengthBytes));
        if (length == 0 || length > kMaxPartBytes[i] || length > encoded.size() - cursor) {
            return false;
        }
        parts[i] = encoded.subspan(cursor, static_cast<std::size_t>(length));
        cursor += parts[i].size();
    }
    if (cursor != encoded.size()) return false;

    for (std::size_t i = 0; i < parts.size(); ++i) {
        const std::size_t digestOffset = kPartsOffset + i * kPartHeaderBytes + kLengthBytes;
        const auto digest = ComputeSha256Array(parts[i].data(), parts[i].size());
        if (!std::equal(digest.begin(), digest.end(),
                        encoded.subspan(digestOffset, digest.size()).begin())) {
            return false;
        }
    }

    output = {parts[0], parts[1], parts[2]};
    return true;
}

} // namespace pc_compat::translated_shader_cache::owned_cpp_compute

#endif
