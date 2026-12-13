#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace pc_compat::translated_shader_cache::owned_cpp_compute {

using CacheIdentity = std::array<std::uint8_t, 32>;

struct CacheRecordView {
    std::span<const std::uint8_t> shader;
    std::span<const std::uint8_t> root;
    std::span<const std::uint8_t> nativeSnapshot;
};

// Nonzero expected identity comes from the caller, not from the record.
// Integrity does not authorize use of the shader or native snapshot.
// Failure, including encode allocation failure, leaves the output unchanged.
[[nodiscard]] bool EncodeCacheRecord(const CacheIdentity& identity, const CacheRecordView& input,
                                     std::vector<std::uint8_t>& encoded) noexcept;

// Success returns borrowed ranges into encoded. The caller must keep the exact
// backing bytes alive and unchanged for every consumer of the decoded views.
[[nodiscard]] bool DecodeCacheRecord(std::span<const std::uint8_t> encoded, const CacheIdentity& expected,
                                     CacheRecordView& output) noexcept;

// Shared by the envelope validator and the caller's bounded file read.
[[nodiscard]] std::size_t MaxCacheRecordBytes() noexcept;

} // namespace pc_compat::translated_shader_cache::owned_cpp_compute
