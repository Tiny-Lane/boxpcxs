#pragma once

#include "../../../third_party/libdeflate/include/libdeflate.h"

#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace pc_compat::test_fixtures {

inline std::vector<uint8_t> PackNativeShader(const std::vector<uint32_t>& raw, uint32_t stage)
{
    using Word = uint32_t;
    std::unique_ptr<libdeflate_compressor, decltype(&libdeflate_free_compressor)>
        compressor(libdeflate_alloc_compressor(1), libdeflate_free_compressor);
    if (!compressor) return {};
    const size_t bytes = raw.size()*4;
    constexpr Word header = 44 + 48 + 24;
    std::vector<uint8_t> blob(header + libdeflate_zlib_compress_bound(compressor.get(), bytes));
    const size_t packed = libdeflate_zlib_compress(compressor.get(), raw.data(), bytes,
        blob.data() + header, blob.size() - header);
    if (!packed) return {};
    const Word size = static_cast<Word>(packed);
    blob.resize(header + size);
    const Word words[]{
        0x43425844, 0,0,0,0, 1, header + size, 1, 36, 0x4c495844, 72 + size,
        (stage << 16) | 0x60, 0, 0x4c495844, 0x100, 0, 0,
        0x54414458, 1, 36, 13, 48, 24 + size,
        0x48434258, 3, size, 0, static_cast<Word>(bytes), 0
    };
    static_assert(sizeof(words) == header);
    std::memcpy(blob.data(), words, header);
    return blob;
}

// Synthetic one-thread program. The literal and register are independent of
// any title. The descriptor lives at the start of table 0 in user SGPR 4.
inline std::vector<uint8_t> NativeStoreShader(uint32_t value, uint32_t reg, bool badOpcode = false,
    uint32_t stride = 1, uint32_t offset = 0)
{
    using Word = uint32_t;
    constexpr Word record = 112, layout = 256, used = 276, code = 296;
    const Word instructions[] = {
        0xbe850380, 0xf4080002, 0xfa000000, // s5 = 0; load descriptor to s0:3
        0x7e0602ff, value, 0xbf8cc07f,     // v3 = literal; wait for descriptor
        badOpcode ? 0xffffffffu : (0xe0700000u | offset), 0x80000300, // store v3 at byte offset
        0xbf810000, 0xbf9f0000
    };
    std::vector<Word> raw((16 + code + sizeof(instructions)) / 4);
    raw[0] = 0x4d535346;
    raw[1] = 0x101;
    raw[2] = code + sizeof(instructions);
    Word* p = raw.data() + 4;
    p[0] = 6;
    for (int i = 2; i < 24; ++i) p[i] = 0xdeadbeef;
    p[24] = record;
    Word* r = p + record/4;
    r[0] = code;
    r[2] = sizeof(instructions);
    r[10] = layout;
    r[12] = used;
    r[14] = r[15] = 1;
    r[20] = (6u << 20) | 4;
    r[30] = 138;
    r[31] = r[32] = r[33] = 1;
    const Word range[]{3, 0, 1, reg, 4}, access[]{0x303, 0, reg, stride, 0x404};
    std::memcpy(p + layout/4, range, sizeof(range));
    std::memcpy(p + used/4, access, sizeof(access));
    std::memcpy(p + code/4, instructions, sizeof(instructions));

    return PackNativeShader(raw, 5);
}

// Add independent guest reflection. The table register is intentionally
// different from the caller root and must agree with the FSSM resource.
inline std::vector<uint8_t> ReflectedStore(uint32_t value, uint32_t reg, uint32_t space,
    uint32_t stride, uint32_t offset, uint32_t declared)
{
    const auto base = NativeStoreShader(value, reg, false, stride, offset);
    if (base.empty()) return {};
    const uint32_t psv[]{
        0x30565350, 88, 52, 0, 0, 0, 0, 0, UINT32_MAX, 5, 0, 0, 1, 1, 1, 0,
        1, 24, stride == 1 ? 7u : 8u, space, declared, declared, stride == 1 ? 11u : 12u, 0
    };
    static_assert(sizeof(psv) == 96);
    const uint32_t next = (static_cast<uint32_t>(base.size()) + 7u) & ~3u;
    const uint32_t header[]{0x43425844, 0, 0, 0, 0, 1, next + 96u, 2, 40, next};
    std::vector<uint8_t> blob(next + sizeof(psv));
    std::memcpy(blob.data(), header, sizeof(header));
    std::memcpy(blob.data() + 40, base.data() + 36, base.size() - 36);
    std::memcpy(blob.data() + next, psv, sizeof(psv));
    return blob;
}

} // namespace pc_compat::test_fixtures
