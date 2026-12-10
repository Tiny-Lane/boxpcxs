#pragma once

// Standalone FIPS 180-4 SHA-256 for shader caches and title byte verification.
// The implementation allocates no dynamic storage and imports no Windows DLLs.

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace pc_compat {

namespace sha256_detail {

inline constexpr std::array<uint32_t, 64> kSha256K = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

inline uint32_t RotR32(uint32_t x, unsigned n) noexcept
{
    return (x >> n) | (x << (32u - n));
}

inline void CompressBlock(uint32_t state[8], const uint8_t block[64]) noexcept
{
    uint32_t w[64]{};
    for (size_t i = 0; i < 16u; ++i) {
        w[i] = (static_cast<uint32_t>(block[i * 4u + 0u]) << 24) |
               (static_cast<uint32_t>(block[i * 4u + 1u]) << 16) |
               (static_cast<uint32_t>(block[i * 4u + 2u]) << 8) |
               static_cast<uint32_t>(block[i * 4u + 3u]);
    }
    for (size_t i = 16u; i < 64u; ++i) {
        const uint32_t s0 = RotR32(w[i - 15u], 7u) ^ RotR32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3u);
        const uint32_t s1 = RotR32(w[i - 2u], 17u) ^ RotR32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10u);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }

    uint32_t a = state[0];
    uint32_t b = state[1];
    uint32_t c = state[2];
    uint32_t d = state[3];
    uint32_t e = state[4];
    uint32_t f = state[5];
    uint32_t g = state[6];
    uint32_t h = state[7];

    for (size_t i = 0; i < 64u; ++i) {
        const uint32_t S1 = RotR32(e, 6u) ^ RotR32(e, 11u) ^ RotR32(e, 25u);
        const uint32_t ch = (e & f) ^ ((~e) & g);
        const uint32_t temp1 = h + S1 + ch + kSha256K[i] + w[i];
        const uint32_t S0 = RotR32(a, 2u) ^ RotR32(a, 13u) ^ RotR32(a, 22u);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t temp2 = S0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

} // namespace sha256_detail

inline void ComputeSha256(const void* data, size_t size, uint8_t outDigest[32]) noexcept
{
    if (!outDigest) {
        return;
    }

    uint32_t state[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };

    const auto* bytes = static_cast<const uint8_t*>(data);
    size_t offset = 0u;
    if (bytes) {
        while (size - offset >= 64u) {
            sha256_detail::CompressBlock(state, bytes + offset);
            offset += 64u;
        }
    } else {
        size = 0u;
    }

    uint8_t tail[64]{};
    const size_t rem = size - offset;
    if (rem > 0u) {
        std::memcpy(tail, bytes + offset, rem);
    }
    tail[rem] = 0x80u;

    if (rem >= 56u) {
        sha256_detail::CompressBlock(state, tail);
        std::memset(tail, 0, sizeof(tail));
    }

    const uint64_t bitLen = static_cast<uint64_t>(size) * 8u;
    for (size_t i = 0; i < 8u; ++i) {
        tail[56u + i] = static_cast<uint8_t>((bitLen >> (56u - i * 8u)) & 0xFFu);
    }
    sha256_detail::CompressBlock(state, tail);

    for (size_t i = 0; i < 8u; ++i) {
        outDigest[i * 4u + 0u] = static_cast<uint8_t>((state[i] >> 24) & 0xFFu);
        outDigest[i * 4u + 1u] = static_cast<uint8_t>((state[i] >> 16) & 0xFFu);
        outDigest[i * 4u + 2u] = static_cast<uint8_t>((state[i] >> 8) & 0xFFu);
        outDigest[i * 4u + 3u] = static_cast<uint8_t>(state[i] & 0xFFu);
    }
}

inline std::array<uint8_t, 32> ComputeSha256Array(const void* data, size_t size) noexcept
{
    std::array<uint8_t, 32> digest{};
    ComputeSha256(data, size, digest.data());
    return digest;
}

// Writes lowercase hex for each byte followed by a null terminator at
// out[2 * bytes.size()]. The caller must provide 2 * size + 1 chars.
inline void FormatHexLower(std::span<const uint8_t> bytes, char* out) noexcept
{
    if (!out) {
        return;
    }
    static constexpr char kHex[] = "0123456789abcdef";
    for (size_t i = 0u; i < bytes.size(); ++i) {
        out[i * 2u] = kHex[(bytes[i] >> 4u) & 0xFu];
        out[i * 2u + 1u] = kHex[bytes[i] & 0xFu];
    }
    out[bytes.size() * 2u] = '\0';
}

} // namespace pc_compat
