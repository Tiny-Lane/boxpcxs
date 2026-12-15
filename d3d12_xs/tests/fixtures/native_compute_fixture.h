#pragma once

#include "../../../third_party/libdeflate/include/libdeflate.h"

#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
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
enum class StoreMode { Simple, Typed, TypedIndexed, Multiple, Clobber, WrongTable, HighAddress, MissingWait, WrongResource };
inline std::vector<uint8_t> NativeStoreShader(uint32_t value, uint32_t reg, bool badOpcode = false,
    uint32_t stride = 1, uint32_t offset = 0, StoreMode mode = StoreMode::Simple)
{
    using Word = uint32_t;
    constexpr Word record = 112, layout = 256;
    const bool typed = mode == StoreMode::Typed || mode == StoreMode::TypedIndexed;
    const bool multiple = mode != StoreMode::Simple && !typed;
    const Word used = layout + (multiple ? 40 : 20), code = used + 20;
    std::vector<Word> instructions{
        0xbe850380, 0xf4080002, 0xfa000000, // s5 = 0; load descriptor to s0:3
        0x7e0602ff, value, 0xbf8cc07f,     // v3 = literal; wait for descriptor
        badOpcode ? 0xffffffffu : (0xe0700000u | offset), 0x80000300, // store v3 at byte offset
        0xbf810000, 0xbf9f0000
    };
    if (typed) {
        // A format store presents four words to a single-channel view.
        instructions={0xbe850380,0xf4080002,0xfa000000,0x7e0002ff,value,
                      0x7e020281,0x7e040282,0x7e060283,0xbf8cc07f,0xe01c0000,0x80000000,0xbf810000};
        // IDXEN reads v1 (one) as the element index. All four source
        // words and the descriptor are identical to the fixed store.
        if (mode == StoreMode::TypedIndexed) {
            instructions[9] |= 0x2000;
            instructions[10] |= 1;
        }
    } else if (multiple) {
        // Alias s5 into s2, load to s8:11, and reuse v0 after a vector store.
        instructions = {
            mode == StoreMode::WrongTable ? 0xbe820304u : 0xbe820305u,
            mode == StoreMode::HighAddress ? 0xbe830381u : 0xbe830380u,
            0xf4080201, 0xfa000000, 0xbe8603ff, value, 0x7e000206,
            0x7e0202c1, 0x7e040281,
            mode == StoreMode::MissingWait ? 0xbf800000u : 0xbf8cc07fu,
            0xe07c0000, mode == StoreMode::WrongResource ? 0x80000000u : 0x80020000u,
            mode == StoreMode::Clobber ? 0xbe880380u : 0xbe8603f2u,
            0x7e000206, 0xe0700000u | offset, 0x80020000, 0xbf810000
        };
    }
    const auto bytes = static_cast<Word>(instructions.size() * sizeof(Word));
    std::vector<Word> raw((16 + code + bytes) / 4);
    raw[0] = 0x4d535346;
    raw[1] = 0x101;
    raw[2] = code + bytes;
    Word* p = raw.data() + 4;
    p[0] = 6;
    for (int i = 2; i < 24; ++i) p[i] = 0xdeadbeef;
    p[24] = record;
    Word* r = p + record/4;
    r[0] = code;
    r[2] = bytes;
    r[10] = layout;
    r[12] = used;
    r[14] = multiple ? 2 : 1;
    r[15] = 1;
    r[20] = (6u << 20) | 4;
    r[30] = multiple ? 140 : 138;
    r[31] = r[32] = r[33] = 1;
    const Word table = multiple ? 5 : 4;
    const Word range[]{3, 0, 1, reg, table}, access[]{0x303, 0, reg, stride, (table << 8) | 4};
    if (multiple) p[layout/4] = 4; // unused immediate sampler
    std::memcpy(p + (used-20)/4, range, sizeof(range));
    std::memcpy(p + used/4, access, sizeof(access));
    std::memcpy(p + code/4, instructions.data(), bytes);

    return PackNativeShader(raw, 5);
}

template<size_t N>
inline std::vector<uint8_t> AttachComputePsv(const std::vector<uint8_t>& base, const uint32_t (&psv)[N])
{
    if (base.empty()) return {};
    const uint32_t next = (static_cast<uint32_t>(base.size()) + 7u) & ~3u;
    const uint32_t header[]{0x43425844, 0, 0, 0, 0, 1, next + uint32_t(sizeof(psv)), 2, 40, next};
    std::vector<uint8_t> blob(next + sizeof(psv));
    std::memcpy(blob.data(), header, sizeof(header));
    std::memcpy(blob.data() + 40, base.data() + 36, base.size() - 36);
    std::memcpy(blob.data() + next, psv, sizeof(psv));
    return blob;
}

inline std::vector<uint8_t> AttachComputePriv(const std::vector<uint8_t>& program,
                                              std::span<const uint8_t> records)
{
    if (program.size()<40) return {};
    const UINT end=static_cast<UINT>(program.size())+4;
    const UINT size=end+8+static_cast<UINT>(records.size());
    // Preserve all prior chunks, including an optional SFI0.
    UINT count=0;
    std::memcpy(&count,program.data()+28,4);
    if (count<2 || count>(program.size()-32)/4) return {};
    const UINT start=32+4*count;
    const UINT header[]{0x43425844,0,0,0,0,1,size,count+1};
    const UINT chunk[]{0x56495250,static_cast<UINT>(records.size())};
    std::vector<uint8_t> bytes(size);
    std::memcpy(bytes.data(),header,sizeof(header));
    for (UINT at=32;at<start;at+=4) {
        UINT offset=0;
        std::memcpy(&offset,program.data()+at,4);
        offset+=4;
        std::memcpy(bytes.data()+at,&offset,4);
    }
    std::memcpy(bytes.data()+start,&end,4);
    std::memcpy(bytes.data()+start+4,program.data()+start,program.size()-start);
    std::memcpy(bytes.data()+end,chunk,sizeof(chunk));
    std::memcpy(bytes.data()+end+8,records.data(),records.size());
    return bytes;
}

// Keep the DXIL and PSV chunk offsets aligned when the feature record
// adds one directory word. Both graphics and compute consume this ABI.
template<size_t N>
inline std::vector<uint8_t> AttachNativeFeatures(const std::vector<uint8_t>& base,
    const uint32_t (&psv)[N], uint32_t flags)
{
    auto blob=AttachComputePsv(base,psv);
    if (blob.empty() || !flags) return blob;
    const uint32_t feature[]{0x30494653,8,flags,0};
    const uint32_t offset=static_cast<uint32_t>(blob.size())+4;
    blob.insert(blob.begin()+40,4,0);
    blob.resize(offset+sizeof(feature));
    const uint32_t directory[]{static_cast<uint32_t>(blob.size()),3,44,
                               offset-static_cast<uint32_t>(sizeof(psv)),offset};
    std::memcpy(blob.data()+24,directory,sizeof(directory));
    std::memcpy(blob.data()+offset,feature,sizeof(feature));
    return blob;
}

inline std::vector<uint8_t> WithComputeReflection(const std::vector<uint8_t>& base,
    uint32_t space, uint32_t declared, uint32_t type, uint32_t shape, uint32_t group = 1)
{
    const uint32_t psv[]{
        0x30565350, 88, 52, 0, 0, 0, 0, 0, UINT32_MAX, 5, 0, 0, group, group, group, 0,
        1, 24, type, space, declared, declared, shape, 0
    };
    return AttachComputePsv(base,psv);
}

// Guest reflection and the physical table register must agree.
inline std::vector<uint8_t> ReflectedStore(uint32_t value, uint32_t reg, uint32_t space,
    uint32_t stride, uint32_t offset, uint32_t declared, StoreMode mode = StoreMode::Simple)
{
    return WithComputeReflection(NativeStoreShader(value, reg, false, stride, offset, mode),
        space, declared, stride == 1 ? 7u : 8u, stride == 1 ? 11u : 12u);
}

// All 64 threads write their XYZ as float. Only the first quarter-wave has
// z==0, so the alpha tests a wave-wide vote across host waves of 32.
inline std::vector<uint8_t> VolumeShader(uint32_t jump = 1, uint32_t shape = 4)
{
    constexpr uint32_t code = 296;
    const uint32_t words[]{
        0xbe850380, 0xf40c0002, 0xfa000000, 0xbf8cc07f,
        0x7e060d00, 0x7e080d01, 0x7e0a0d02, 0x7e0c02f2,
        0x7c080af0, 0x87ea6a7e, 0xbf870000u | jump, 0x7e0c0280,
        0xf0201f10, 0x00000300, 0xbf810000
    };
    std::vector<uint32_t> raw((16 + code + sizeof(words))/4);
    raw[0] = 0x4d535346;
    raw[1] = 0x101;
    raw[2] = code + sizeof(words);
    auto* p = raw.data()+4;
    p[0] = 6;
    for (UINT i=2; i<24; ++i) p[i]=0xdeadbeef;
    p[24] = 112;
    auto* r = p+28;
    r[0] = code;
    r[2] = sizeof(words);
    r[5] = 0; // wave64
    r[10] = 256;
    r[12] = 276;
    r[14] = r[15] = 1;
    r[20] = 7;
    r[30] = 0x100a;
    r[31] = r[32] = r[33] = 4;
    const uint32_t tables[]{3,0,1,6,4, 0x303,0,6,4,0x408};
    std::memcpy(p+64,tables,sizeof(tables));
    std::memcpy(p+code/4,words,sizeof(words));
    return WithComputeReflection(PackNativeShader(raw,5),3,6,6,shape,4);
}

template<size_t N>
inline std::vector<uint8_t> TwoViewShader(const uint32_t (&words)[N], uint32_t stride, bool surface,
                                          bool sample=false, bool sparse=false, uint32_t shape=2,
                                          uint32_t sampledShape=0, bool resourceHeap=false, UINT heapKind=5,
                                          UINT vgprs=7, bool projected=false)
{
    if (projected && (!sample || sparse || resourceHeap)) return {};
    const uint32_t code = (sample ? 376 : 336)+(sparse ? 20 : 0)+(resourceHeap ? 20 : 0)+(projected ? 40 : 0);
    std::vector<uint32_t> raw((16+code+sizeof(words))/4);
    raw[0]=0x4d535346;
    raw[1]=0x101;
    raw[2]=code+uint32_t(sizeof(words));
    auto* p=raw.data()+4;
    p[0]=6;
    for (UINT i=2; i<24; ++i) p[i]=0xdeadbeef;
    p[24]=112;
    auto* r=p+28;
    r[0]=code;
    r[2]=sizeof(words);
    r[10]=256;
    r[15]=sample ? 3 : 2;
    r[14]=r[15]+sparse+resourceHeap+(projected ? 2u : 0u);
    r[12]=256+20*r[14];
    r[20]=vgprs;
    // The volume and array fixtures use 4x4x4, with XYZ in v0:v2.
    const bool layered=surface && (shape==4 || shape==7);
    r[30]=(layered ? 0x100a : surface ? 0x80a : 10)+(resourceHeap ? 4 : 0)+(projected ? 2 : 0);
    r[31]=layered ? 4 : sample ? 8 : surface ? 4 : 128;
    r[32]=surface ? r[31] : 1;
    r[33]=layered ? 4 : 1;
    const uint32_t offset=sparse ? 16 : 8;
    const uint32_t tables[]{3,0,1,7,4, 3,offset,1,6,4, 0x300,0,7,stride,surface ? 0x408u : 0x404u,
                            0x303,offset,6,4,0x408};
    std::memcpy(p+64,tables,40);
    std::memcpy(p+r[12]/4,tables+10,40);
    std::memcpy(p+code/4,words,sizeof(words));
    if (sparse) {
        const uint32_t unused[]{3,8,1,8,4};
        std::memcpy(p+r[12]/4-5*(1+resourceHeap),unused,20);
    }
    if (resourceHeap) {
        // The heap pointer occupies s6 independently of the table in s4.
        const uint32_t heap[]{heapKind,0,1,0,6};
        std::memcpy(p+r[12]/4-5,heap,20);
    }
    if (sample) {
        const uint32_t layout[]{4,0,0,3,0}, access[]{0x401,0,3,0,4};
        std::memcpy(p+74,layout,20);
        if (projected) {
            // The unused u5 and b10 still appear in the full dictionary.
            const UINT extra[]{3,16,1,5,4, 0,0,1,10,0x105};
            std::memcpy(p+79,extra,sizeof(extra));
        }
        std::memcpy(p+r[12]/4+10,access,20);
        const uint32_t reflected[]{
            0x30565350,136,52,0,0,0,0,0,UINT32_MAX,5,0,0,r[31],r[32],r[33],0,
            3,24, 1,3,3,3,14,0, 3,3,7,7,sampledShape ? sampledShape : shape,0, 6,3,6,6,shape,0
        };
        return AttachComputePsv(PackNativeShader(raw,5),reflected);
    }
    const uint32_t psv[]{
        0x30565350,112,52,0,0,0,0,0,UINT32_MAX,5,0,0,r[31],r[32],r[33],0,
        2,24, surface ? 3u : 5u,3,7,7,surface ? shape : 12u,0, 6,3,6,6,surface ? shape : 1u,0
    };
    return AttachComputePsv(PackNativeShader(raw,5),psv);
}

// Two independent guest wave64s. The second wave skips an entire region
// that contains another vote. All lanes reconverge before the final store.
inline std::vector<uint8_t> MaskedLineShader(uint32_t stride=16, uint32_t restore=12)
{
    const uint32_t words[]{
        0xbe850380, 0xf4080202, 0xfa000000, 0xf40c0002, 0xfa000020,
        0xbf8cc07f, 0xf4200404, 0xfa00000c, 0xbf8cc07f,
        0x7e0202f2, 0xbe8c047e, 0x7da800a0, // v1=1, save EXEC, EXEC &= (32 > x)
        0xbf880004, 0x7e020210, 0x8afe7e0c, // first 32 read the SRV, invert
        0xbf880001, 0x7e0202f4, 0xbefe0400u|restore, // next 32 write 2
        0x7e040d00, 0x7e0602f2, 0x7e0802f2, 0xf0201f00, 0x00000100, 0xbf810000
    };
    return TwoViewShader(words,stride,false);
}

// Read the input with x and y transposed. The address operands are
// explicitly encoded, so treating either address as consecutive fails.
inline std::vector<uint8_t> TransposeShader(uint32_t y=0)
{
    const uint32_t words[]{
        0xbe850380, 0xf40c0202, 0xfa000000, 0xf40c0002, 0xfa000020,
        0xbf8cc07f, 0xf0001f0a, 0x00020401, y, 0xbf8c3f70,
        0xf0201f0a, 0x00000400, 1, 0xbf810000
    };
    return TwoViewShader(words,4,true);
}

enum class UnusedInput { None, Fetched, WrongRegister, WrongSampler, MissingDictionary };

// FSSM and PSV retain both t7 and s3. Only u6 is used, at ordinal one.
// An unused descriptor load must be distinguished from no load at all.
inline std::vector<uint8_t> NativeUnusedInput(UnusedInput mode=UnusedInput::None)
{
    const bool load=mode==UnusedInput::Fetched;
    const UINT words[]{
        0xbe850380,load ? 0xf40c0202u : 0xbf800000u,load ? 0xfa000000u : 0xbf800000u,
        0xf40c0402,0xfa000020,0xbf8cc07f,
        0x7e040d00,0x7e060d01,0x7e080280,0x7e0a02f2,
        0xf0201f08,0x00040200,0xbf810000
    };
    const auto code=TwoViewShader(words,4,true,true);
    if (mode==UnusedInput::MissingDictionary) return code;
    const uint8_t priv[]{
        0xdc,0xe2,1,0,0,1,0,1,
        0x2c,0,0x10,0,uint8_t(mode==UnusedInput::WrongRegister ? 0xa0 : 0xe0),0x10,0,0xc0,0,0,
        0,0,0x33,0x13,1,24,24,uint8_t(mode==UnusedInput::WrongSampler ? 24 : 32),0xc3,0
    };
    return AttachComputePriv(code,priv);
}

// Point sample a clamped 4x4 source into an 8x8 group. Exchange each
// adjacent pair's red channel and broadcast lane 63's green channel.
inline std::vector<uint8_t> SampleLaneShader(uint32_t address=0x92, uint32_t filter=0x04000000,
                                             uint32_t border=0, UINT projectedOffset=0)
{
    const uint32_t words[]{
        0xbe850380, 0xf40c0202,0xfa000000, 0xf40c0402,0xfa000000u|(projectedOffset ? projectedOffset : 32u),
        0xb0000000u|address,0xbe8103ff,0x100000,0xbe8203ff,filter,0xbe8303ff,border,
        0x7e040d00,0x7e060d01,0x060404f0,0x060606f0,
        0x0e0404ff,0x3e800000, 0x0e0606ff,0x3e800000, 0x7e080280,
        0xbf8cc07f, 0xf0900f08,0x00020402,0xbf8c3f70,
        0xd8d4041f,0x04000004, 0xd7600018,0x00017f05, 0x7e0a0218,
        0xbf8cc07f, 0xf0201f08,0x00040400,0xbf810000
    };
    return TwoViewShader(words,4,true,true,false,2,0,false,5,7,projectedOffset!=0);
}

// Gather green at a signed (-1,+1) offset. Four induction steps fold
// VGPRs 7..4 into a packed word. The remaining components test BFE and
// both the input and the output carry of a wrapping 32-bit addition.
inline std::vector<uint8_t> GatherShader(uint32_t step=193, uint32_t back=7,
                                         uint32_t outputOffset=64)
{
    const uint32_t words[]{
        0xbe850380,0xf40c0202,0xfa000000,0xf40c0402,0xfa000000u|outputOffset,
        0xb0000092,0xbe8103ff,0x100000,0xbe820ba0,0xbe830380,
        0x7e040d00,0x7e060d01,0x060404f2,0x060606f2,
        0x0e0404ff,0x3e800000,0x0e0606ff,0x3e800000,0x7e1002ff,0x13f,
        0xbf8cc07f,0xf15c020a,0x00020408,0x302,0xbf8c3f70,
        // Skip the first decrement. Subsequent iterations must still
        // fold the updated SGPR for the relative VGPR read through M0.
        0xbe800383,0x7e120280,0x7e140280,0xbf820001,
        0x81000000u|(step<<8),0x817c8000,0x7e108704,0xd76f0009,0x04210309,
        0xbf068000,0xbf840000u|(65536-back),
        0x7d840080,0x501614c1,0xd548000a,0x02210506,0x02181280,
        0x7e12cb0a,0xf0201f08,0x00040900,0xbf810000
    };
    // v4..7 are indexed through M0, v8 holds the result and v9..12 are exported.
    return TwoViewShader(words,4,true,true,true,2,0,false,5,13);
}

// Each table uses its own physical ordinal zero. The third root argument
// is reflected as a CBV. Its length comes from the root layout, not PSV0.
inline std::vector<uint8_t> TwoTableProgram(const std::vector<uint32_t>& instructions,
                                            uint32_t reg=9, uint32_t threads=1,
                                            uint32_t localBytes=0, uint32_t granules=0,
                                            uint32_t heapKind=0, uint32_t rootWords=1,
                                            uint32_t firstConstant=6, bool wave32=false,
                                            uint32_t vgprs=7, bool unusedSrv=false)
{
    std::vector<uint32_t> words{
        0xbe880305,0xbe890380,0xbe850380,
        0xf4080302,0xfa000000,0xf4080404,0xfa000000,0xbf8cc07f
    };
    words.insert(words.end(),instructions.begin(),instructions.end());
    words.push_back(0xbf810000);
    const auto length=static_cast<UINT>(words.size()*4);
    constexpr UINT code=400;
    std::vector<uint32_t> raw((16+code+length)/4);
    raw[0]=0x4d535346;
    raw[1]=0x101;
    raw[2]=code+length;
    auto* p=raw.data()+4;
    p[0]=6;
    for (UINT i=2;i<24;++i) p[i]=0xdeadbeef;
    p[24]=112;
    auto* r=p+28;
    r[0]=code;
    r[2]=length;
    r[10]=256;
    r[12]=336;
    r[14]=heapKind || unusedSrv ? 4 : 3;
    r[15]=3;
    r[5]=wave32 ? 32u : 0u;
    r[19]=localBytes;
    r[20]=vgprs;
    // COMPUTE_PGM_RSRC2 encodes the user SGPR count in bits 1..5.
    const UINT minimum=heapKind ? 8u : 7u;
    const UINT end=firstConstant+rootWords;
    r[30]=((end>minimum ? end : minimum)<<1)|(granules<<15);
    r[31]=threads;
    r[32]=r[33]=1;
    const uint32_t layout[]{
        3,0,1,7,4, 3,0,1,6,0x105, 0,0,rootWords,reg,0x200|firstConstant,
        unusedSrv ? 3u : heapKind,unusedSrv ? 8u : 0u,1,unusedSrv ? 8u : 0u,unusedSrv ? 4u : 7u,
        2,0,reg,0,0x20004|(firstConstant<<8), 0x303,0,6,16,0x10504, 0x300,0,7,16,0x404
    };
    std::memcpy(p+64,layout,sizeof(layout));
    std::memcpy(p+code/4,words.data(),length);
    const uint32_t psv[]{
        0x30565350,136,52,0,0,0,0,0,UINT32_MAX,5,0,0,threads,1,1,0,
        3,24, 5,3,7,7,12,0, 2,0,reg,reg,13,0, 8,3,6,6,12,0
    };
    return AttachComputePsv(PackNativeShader(raw,5),psv);
}

inline std::vector<uint8_t> TwoTableShader(uint32_t reg=9, uint32_t wait=0xbf8cc07f,
                                           uint32_t outputOffset=0, uint32_t heapKind=0,
                                           uint32_t firstConstant=6)
{
    return TwoTableProgram({
        0xf4200506,0xfa00000c,wait,0x7e000214,0x4a000000u|firstConstant,
        0xe0700000u|outputOffset,0x80040000
    },reg,1,0,0,heapKind,1,firstConstant);
}

// Unused t8 at ordinal one establishes the relocation while only t7
// appears in PSV. A changed key or space must invalidate the proof.
inline std::vector<uint8_t> NativeUnusedAnchor(uint8_t packed=0x78, uint8_t header=0x2c)
{
    const auto code=TwoTableProgram({
        0xf4200506,0xfa00000c,0xbf8cc07f,0x7e000214,0x4a000006,0xe0700000,0x80040000
    },10,1,0,0,0,1,6,false,7,true);
    const uint8_t priv[]{
        0xdc,0xe2,3,0,0,10,0,0,
        header,0,0x21,0,packed,0,0,0,
        0x1c,0,0,0x10,0,0xc0,0,0,
        5,5,0,0
    };
    return AttachComputePriv(code,priv);
}

enum class ProjectedGap { None, UnusedSrv, ReadUnusedSrv, BadDeclaration, UnusedUav };
enum class ProjectedFormat { Structured, Typed, ReadOnlyOutput, WrongStride, WrongRegister };

// The creation root declares a single UAV. The shader consumes a
// structured SRV first and writes to the second physical descriptor.
// Two structured outputs with no trailing input remain ambiguous.
inline std::vector<uint8_t> NativeProjectedOutput(bool two=false, uint8_t packed=0xc0,
                                                  UINT tailOffset=UINT_MAX,
                                                  ProjectedGap gap=ProjectedGap::None,
                                                  ProjectedFormat format=ProjectedFormat::Structured)
{
    const bool cbvTail=tailOffset!=UINT_MAX;
    const bool typed=format!=ProjectedFormat::Structured;
    if (typed && (!two || cbvTail)) return {};
    if (cbvTail && (!two || tailOffset>65532 || tailOffset%4)) return {};
    const bool sparse=gap!=ProjectedGap::None;
    if (sparse && !cbvTail) return {};
    // Leave one physical declaration out of PSV and the used-resource
    // table. The SMEM offsets remain physical, not compacted indices.
    const UINT srv=sparse && gap!=ProjectedGap::UnusedUav ? 8u : 0u;
    const UINT shift=sparse ? 8u : 0u;
    const UINT load=gap==ProjectedGap::ReadUnusedSrv ? 0u : srv;
    std::vector<UINT> words{
        0xbe860305,0xbe850380,0xf4080302,0xfa000000u+4*load,0xf4080402,0xfa000020u+4*shift
    };
    if (two) words.insert(words.end(),{0xf4080602,0xfa000040u+4*shift});
    if (cbvTail) words.insert(words.end(),{0xf4080702,0xfa000060u+4*shift,0xbf8cc07f,0xf420054e,0xfa000000u|tailOffset});
    if (typed) {
        // FORMAT_X at a fixed table ordinal, indexed by the zero in v1.
        // The read-only variant still consumes the last descriptor.
        words.insert(words.end(),{0xbf8cc07f,0x7e020280,0xe0000000,0x80030000,
            0xbf8c3f70,0x4a000006,0xe0102000,0x80040001});
        if (format==ProjectedFormat::ReadOnlyOutput)
            words.insert(words.end(),{0xe0002000,0x80060201,0xbf8c3f70});
        else words.insert(words.end(),{0x4a000081,0xe0102000,0x80060001}); // Distinguish swapped outputs.
    } else {
        words.insert(words.end(),{0xbf8cc07f,0xf4200506,0xfa00000c,0xbf8cc07f,
                                  0x7e000214,0x4a000006});
        if (cbvTail) words.push_back(0x4a000015);
        words.insert(words.end(),{0xe0700000,0x80040000});
        if (two) words.insert(words.end(),{0xe0700004,0x80060000});
    }
    words.push_back(0xbf810000);
    constexpr UINT code=480;
    std::vector<UINT> raw((16+code)/4+words.size());
    raw[0]=0x4d535346; raw[1]=0x101; raw[2]=code+UINT(words.size()*4);
    auto* p=raw.data()+4;
    p[0]=6;
    for (UINT i=2;i<24;++i) p[i]=0xdeadbeef;
    p[24]=112;
    auto* r=p+28;
    r[0]=code; r[2]=UINT(words.size()*4);
    r[10]=256; r[12]=376; r[15]=3u+UINT(two)+UINT(cbvTail); r[14]=r[15]+UINT(sparse);
    r[20]=7; r[30]=6u<<1; r[31]=r[32]=r[33]=1;
    const UINT stride=typed ? 4u : 16u;
    const UINT lastStride=format==ProjectedFormat::WrongStride ? 8u : stride;
    const UINT layout[]{
        3,srv,1,7,4, 3,8+shift,1,6,4, 0,0,1,10,0x105, 3,16+shift,1,5,4, 3,24+shift,1,4,4,
        3,8-srv,1,gap==ProjectedGap::BadDeclaration ? 2u : 3u,4,
        2,0,10,0,0x10504, 0x303,8+shift,6,stride,0x404, 0x300,srv,7,stride,0x404,
        0x303,16+shift,5,lastStride,0x404, 0x302,24+shift,4,0,0x404
    };
    std::memcpy(p+64,layout,sizeof(layout));
    std::memcpy(p+code/4,words.data(),words.size()*4);
    const auto base=PackNativeShader(raw,5);
    const UINT psv[]{0x30565350,136,52,0,0,0,0,0,UINT32_MAX,5,0,0,1,1,1,0,
                     3,24, 5,3,7,7,12,0, 2,0,10,10,13,0, 8,3,6,6,12,0};
    UINT extra[std::size(psv)+6]{};
    std::memcpy(extra,psv,sizeof(psv));
    extra[1]=160; extra[16]=4;
    const UINT second[]{8,3,5,5,12,0};
    std::memcpy(extra+std::size(psv),second,sizeof(second));
    if (typed) {
        extra[18]=3; extra[30]=extra[36]=6;
        extra[22]=extra[34]=extra[40]=10;
        if (format==ProjectedFormat::WrongRegister) extra[38]=extra[39]=8;
    }
    if (cbvTail) {
        UINT all[std::size(extra)+6]{};
        std::memcpy(all,extra,sizeof(extra));
        all[1]=184; all[16]=5;
        const UINT tail[]{2,3,4,4,13,0};
        std::memcpy(all+std::size(extra),tail,sizeof(tail));
        if (gap==ProjectedGap::UnusedUav) {
            const uint8_t missingWrite[]{
                0xdc,0xe2,2,0,0,9,0,0, 0x5c,0,0x10,0,0xe0,0x30,0,0x7a,0x80,0x10,0,packed,0,5,5,0
            };
            return AttachComputePriv(AttachComputePsv(base,all),missingWrite);
        }
        const uint8_t enclosed[]{
            0xdc,0xe2,2,0,0,9,0,0, uint8_t(sparse ? 0x5c : 0x4c),0,
            uint8_t(sparse ? 0x20 : 0x10),0,uint8_t(sparse ? 0x7c : 0xe0),0x20,0,0xd4,0x10,0,packed,0,5,5,0,0
        };
        return AttachComputePriv(AttachComputePsv(base,all),enclosed);
    }
    const uint8_t priv[]{
        0xdc,0xe2,2,0,0,9,0,0,
        uint8_t(two ? 0x3c : 0x2c),0,0x10,0,0xe0,
        uint8_t(two ? 0x20 : 0x10),0,uint8_t(two ? 0xd4 : packed),0,0,
        5,5
    };
    return AttachComputePriv(two ? AttachComputePsv(base,extra) : AttachComputePsv(base,psv),priv);
}

// Read s6-4 into s6, replacing the offset. Load two words from element
// v0 into v0:v1. The second store uses a separate index to test bounds.
inline std::vector<uint8_t> IndexedBufferShader(uint32_t wait=0xbf8c3f70,
                                              uint32_t offset=4, uint32_t index=1)
{
    return TwoTableProgram({
        0x7e0002ff,index,0xf4200186,0x0c1ffffc,0xbf8cc07f,
        0xe0342000u|offset,0x80030000,wait,
        0x4a000006,0x4a000300,0x7e040280,
        0xe0742000,0x80040002,
        0x7e0402ff,0x10000000,0xe0702000,0x80040102
    });
}

// The first active lane supplies the index to all 64 threads. Returning
// the previous word is also tested with just one thread to avoid races.
inline std::vector<uint8_t> AtomicBufferShader(bool returned)
{
    if (returned) return TwoTableProgram({
        0xf4200506,0xfa000000,0xbf8cc07f,0x7e000214,
        0xe0c84000,0x80040000,0xbf8c3f70,0xe0700004,0x80040000
    });
    return TwoTableProgram({
        0x7e0e0500,0xf4200506,0xfa000004,0xbf8cc07f,
        0x7e000207,0x7e020214,0xe0c82000,0x80040100
    },9,64);
}

// Each thread stores two words separated by 8 KiB. After a full group
// barrier lane zero reads the last thread's pair into its address VGPR.
inline std::vector<uint8_t> LocalPairShader(UINT granules=24, UINT operation=0xd8e02000)
{
    return TwoTableProgram({
        0xf4200506,0xfa000004,0xbf8cc07f,
        0x34020082,0x4a060014,0xd83c2000,0x00030001,
        0xbf8cc07f,0xbf8a0000,0x3a0202ff,4092,
        operation,0x01000001,0xbf8cc07f,0x7da40080,
        0xe0740000,0x80040100
    },9,1024,12288,granules);
}

// Every lane owns one byte at the start of LDS and one halfword at the
// end. Adjacent lanes update the same DWORD. A full group rendezvous
// precedes the read of the final packed words by lane zero. LGKM=1
// permits copying the first result before the second has retired.
inline std::vector<uint8_t> LocalSubwordShader(UINT low=0xd8d8003c, UINT high=0xd8d801fc,
                                              UINT writeByte=0xd8780000, UINT writeHalf=0xd87c0180,
                                              UINT wait=0xbf8cc17f, UINT firstSource=2)
{
    return TwoTableProgram({
        0xf4200506,0xfa000004,0xbf8cc07f,
        0x34020081,0x4a060014,0x4a0606ff,0x00008080,
        writeByte,0x00000300,writeHalf,0x00000301,0xbf8cc07f,0xbf8a0000,
        0x7e080280,0x7e040214,0x7e060214,
        low,0x02000004,high,0x03000004,wait,0x7e020300u|firstSource,
        0xbf8cc07f,0x7e040303,0x7da40080,0xe0740000,0x80040100
    },9,64,512,1);
}

// A guest Wave64 repeatedly tests lane 32, which only the second host
// wave sees. VCCZ must fall through and VCCNZ must skip its increment.
// The invalid variant reads an undefined VGPR in the final repeated arm.
inline std::vector<uint8_t> RepeatedForwardArms(bool invalid=false,bool nested=false)
{
    std::vector<UINT> words{0xf4200506,0xfa000000,0xbf8cc07f,0x7e020214,0x7e040206,0x7da800c0};
    const auto arms=[&](UINT steps,UINT count) {
        for (UINT i=0;i<count;++i) {
            // Different guest register numbers share one lowered scope.
            // The asymmetric counts make swapped indices observable.
            const bool swap=nested && i%3==0;
            words.insert(words.end(),{0x7d8400a0,0xbf860000u|steps});
            words.insert(words.end(),steps,swap ? 0x4a040481 : 0x4a020281);
            words.insert(words.end(),{0x7d8400a0,0xbf870000u|steps});
            words.insert(words.end(),steps,swap ? 0x4a020281 : 0x4a040481);
        }
    };
    // The nested variant exceeds the ordinary emitter's source budget.
    // Two loop latches rewind independent schedules, four visits in all.
    if (nested) words.push_back(0xbe960380);
    const UINT outer=UINT(words.size());
    if (nested) words.push_back(0x81168116);
    words.push_back(0xbe950380);
    const UINT header=UINT(words.size());
    words.push_back(0x81158115);
    arms(nested ? 28 : 13,nested ? 480 : 1024);
    words.push_back(0xbf0a8215);
    words.push_back(0xbf850000u|(65536u+header-UINT(words.size())-1u));
    if (nested) {
        words.push_back(0xbf0a8216);
        words.push_back(0xbf850000u|(65536u+outer-UINT(words.size())-1u));
    }
    arms(nested ? 25 : 16,nested ? 648 : 1024);
    if (invalid) words.back()=0x4a0405fe;
    words.insert(words.end(),{0x7da40080,0xe0740000,0x80040100});
    return TwoTableProgram(words,9,64);
}

// After two complete iterations only lanes 0 and 1 of the first guest
// wave survive. Count visits and accumulate the first lane of each wave.
inline std::vector<uint8_t> WaveLoopShader(UINT distance=14, UINT granules=0)
{
    return TwoTableProgram({
        0xf4200506,0xfa000000,0xbf8cc07f,0x7e020281,0x7e040300,
        0xbe88047e,0xbf820001,
        0x87fe080a,0xbe8a047e,0x7e2c0500,0x7e060216,
        0xe0c80000,0x80040100,0xe0c80004,0x80040300,
        0x4a0404ff,1024,0x7da604ff,2050,0x8a887e08,0xbf850000u|(65536-distance)
    },9,1024,granules*512,granules);
}

// Count down from firstbitlow(b9), increasing a scalar on each back edge.
// Exercise the high-product and byte selection using the same canary.
inline std::vector<uint8_t> ScalarLoopShader()
{
    return TwoTableProgram({
        0xf4200506,0xfa000000,0xbf8cc07f,
        0xbe881306,0xbe9a0381,0xbf820001,
        0x811a811a,0x8108c108,0xbf068008,0xbf84fffc,
        0x9a801414,0x7e00021a,0xd7440001,0x03fc2800,0x07020100,
        0xe0740000,0x80040000
    });
}

// The first matching lane appears on visits 1 and 64 respectively. Swap
// the initial LDS word for the counter, then fetch it with atomic add.
// Count the nonzero local IDs and read lane 63's exclusive rank per wave.
inline std::vector<uint8_t> BallotLoopShader(UINT compareStore=0xd8c00000, bool fullLds=false)
{
    std::vector<UINT> words{
        0xf4200506,0xfa000000,0xbf8cc07f,0xbe950380,
        0x81158115,0x7d840015,0xbf86fffd,
        0x34020082,0x7e040214,0xd8340000,0x00000201,0xbf8cc07f,
        0x7e060215,compareStore,0x03030201,0xbf8cc07f,
        0xd8800000,0x03000301,0xbf8cc07f,
        0x7d820080,0xbe96106a,0xd7650004,0x0001006a,0xd7660004,0x0002086b,
        0xd7600017,0x00017f04
    };
    // The atomic stored counter + canary at the same LDS addresses
    // borrowed by the ballot and lane exchange. Read those words back
    // instead of recomputing the sum from the returning atomic.
    if (fullLds) words.insert(words.end(),{0xd8d80000,0x03000001,0xbf8cc07f});
    else words.push_back(0x4a060614);
    words.insert(words.end(),{0x4a060616,0x4a060617,0x360a00bf,0x7da40a80,
                              0x2c0a0084,0xe0701000,0x80040305});
    return TwoTableProgram(words,9,128,fullLds ? 32768 : 512,fullLds ? 64 : 1);
}

// Revisit a forward join with M0 = 0 and 1. The two destination words
// must remain independent after packing a converted integer into byte 3.
inline std::vector<uint8_t> RelativePackShader(UINT sdwa=0x00060303, UINT count=2)
{
    return TwoTableProgram({
        0xf4200506,0xfa000000,0xbf8cc07f,0x7e080214,0xbe950380,
        0xb5950000,0xbf850001,0x7e100280,0xbefc0315,0x7e108504,
        0x81158115,0xbf068215,0xbf84fff8,
        0x7e060a9f,0xd5410003,0x03c1e503,0x7e100ef9,sdwa,
        0xe0740000,0x80040800,0xbf810000,0xbf810000,count,0,1
    },9,1,0,0,0,1,6,false,10);
}

// The nonempty EXEC arm is laid out after S_ENDPGM. Lane zero waits
// for the older load, then publishes its result to the common epilogue.
// Lane 63 of the same guest wave must observe it across host waves.
inline std::vector<uint8_t> OutlinedLoads(UINT add=0x4a0c0806, UINT tail=0xbf82ffec)
{
    return TwoTableProgram({
        0xbe88047e,0x7da40080,0xbf880002,0xbf82000b,0xbf800000,
        0xbefe0408,0x7e020280,0xd8d80000,0x02000001,0xbf8cc07f,
        0x7e060206,0x7da400bf,0xe0740000,0x80040200,0xbf810000,
        0xe0300000,0x80030400,0xe0300004,0x80030500,0xbf8c3f71,
        add,0xbf8c3f70,0xd8340000,0x00000600,tail
    },9,64,4,1);
}

// The heap slot is a root constant. The descriptor overwrites its offset
// SGPR and the two-word load overwrites its own element index.
inline std::vector<uint8_t> DirectStructuredLoad(UINT index=1, UINT heapKind=5, UINT wait=0xbf8cc07f,
                                                 UINT load=0xe0342004)
{
    return TwoTableProgram({
        0xf4200606,0xfa000000,0xbe880307,0x8f148506,0xf4080504,0x28000000,wait,
        0x7e0002ff,index,load,0x80050000,0xbf8c3f70,0x4a000018,
        0xe0740000,0x80040000
    },9,1,0,0,heapKind);
}

// Alias the address and destination. A single program must select the
// live descriptor's numeric class even after the slot is rewritten.
inline std::vector<uint8_t> DirectFormattedLoad(UINT index=1)
{
    return TwoTableProgram({
        0xf4200606,0xfa000000,0xbe880307,0x8f148506,0xf4080504,0x28000000,0xbf8cc07f,
        0x7e0002ff,index,0xe0042000,0x80050000,0xbf8c3f70,0x4a000018,
        0xe0740000,0x80040000
    },9,1,0,0,5);
}

// Read a canary through the declared table, then write a different
// element through each of the table and the dynamically selected UAV.
inline std::vector<uint8_t> DirectFormattedStore(UINT index=0,UINT wait=0xbf8cc07f)
{
    return TwoTableProgram({
        0xf4200606,0xfa000000,0xbe880307,0x8f148506,0xf4080504,0x28000000,wait,
        0x7e000218,0x7e0202f2,0x7e040282,0x7e060283,0x7e0802ff,index,
        0xe0700008,0x80040200,0xe01c2000,0x80050004
    },9,1,0,0,5);
}

enum class SoleAccess { Store, DescriptorOnly, ImageRead };

// One table pointer followed by one root DWORD. The direct variant
// uses only the DWORD as a heap index, so the untouched t7 must still
// match the creation root. The other variant writes to physical u6.
inline std::vector<uint8_t> NativeSoleOutput(bool direct, uint8_t packed=0xc0,
                                              SoleAccess access=SoleAccess::Store, bool feature=true)
{
    constexpr UINT code=356;
    std::vector<UINT> words{0x7e000205,0x7e0202ff,direct ? 0x3f000000u : 0x3f400000u,0x7e040282,0x7e060283};
    const bool image=access==SoleAccess::ImageRead;
    if (direct) words.insert(words.end(),{0xbe870380,0x8f148505,image ? 0xf40c0503u : 0xf4080503u,0x28000000});
    else words.insert(words.end(),{0xbe850380,0xf4080502,0xfa000000});
    words.push_back(0xbf8cc07f);
    if (access==SoleAccess::Store) words.insert(words.end(),{direct ? 0xe01c0000u : 0xe0740000u,0x80050000});
    // IMAGE_LOAD_D16 of (2,3) has no guest consumer. An integer SRV
    // must still fault before the floating-point read can execute.
    if (image) words.insert(words.end(),{0xf0001108,0x80050402,0xbf8c3f70});
    words.push_back(0xbf810000);
    std::vector<UINT> raw((16+code)/4+words.size());
    raw[0]=0x4d535346; raw[1]=0x101; raw[2]=code+UINT(words.size()*4);
    auto* p=raw.data()+4;
    p[0]=6;
    for (UINT i=2;i<24;++i) p[i]=0xdeadbeef;
    p[24]=112;
    auto* r=p+28;
    r[0]=code; r[2]=UINT(words.size()*4);
    r[10]=256; r[12]=316; r[14]=direct ? 3u : 2u; r[15]=direct ? 1u : 2u;
    r[20]=7; r[30]=(direct ? 7u : 6u)<<1; r[31]=r[32]=r[33]=1;
    const UINT reg=direct ? 9u : 10u;
    const UINT layout[]{3,0,1,direct ? 7u : 6u,4, 0,0,1,reg,0x105, 5,0,1,0,6,
                         2,0,reg,0,0x10504, 0x303,0,6,16,0x404};
    std::memcpy(p+64,layout,sizeof(layout));
    std::memcpy(p+code/4,words.data(),words.size()*4);
    const auto base=PackNativeShader(raw,5);
    if (direct) {
        const UINT psv[]{0x30565350,88,52,0,0,0,0,0,UINT32_MAX,5,0,0,1,1,1,0,
                         1,24, 2,0,9,9,13,0};
        const uint8_t priv[]{0xdc,0xe2,2,0,4,9,0,0, 0x1c,0,0x10,0,packed,0,0,0,0x85,4,0,0};
        return AttachComputePriv(AttachNativeFeatures(base,psv,feature ? 0x02000000u : 0u),priv);
    }
    const UINT psv[]{0x30565350,112,52,0,0,0,0,0,UINT32_MAX,5,0,0,1,1,1,0,
                     2,24, 2,0,10,10,13,0, 8,3,6,6,12,0};
    const uint8_t priv[]{0xdc,0xe2,2,0,0,9,0,0, 0x1c,0,0,0x10,0,packed,0,0,5,5,0,0};
    return AttachComputePriv(AttachComputePsv(base,psv),priv);
}

// Two table arguments occupy distinct spaces. The unused table's
// t7,t6 order is the reverse of the registered t6,t7. The live table
// supplies the low five bits of the dynamic UAV index through t7 space3.
inline std::vector<uint8_t> NativeProjectedHeap(uint8_t packed=0xf8)
{
    constexpr UINT code=356;
    const UINT words[]{
        0xbe850380,0xf4080302,0xfa000000,0xbf8cc07f,0xf4200506,0xfa000000,0xbf8cc07f,
        0x7e000214,0x7e0202ff,0x3f000000,0x7e040282,0x7e060283,
        0x87059f14,0x81059405,0xbe870380,0x8f148505,0xf4080503,0x28000000,0xbf8cc07f,
        0xe01c0000,0x80050000,0xbf810000
    };
    std::vector<UINT> raw((16+code+sizeof(words))/4);
    raw[0]=0x4d535346; raw[1]=0x101; raw[2]=code+sizeof(words);
    auto* p=raw.data()+4;
    p[0]=6;
    for (UINT i=2;i<24;++i) p[i]=0xdeadbeef;
    p[24]=112;
    auto* r=p+28;
    r[0]=code; r[2]=sizeof(words);
    r[10]=256; r[12]=336; r[14]=4; r[15]=1;
    r[20]=7; r[30]=7u<<1; r[31]=r[32]=r[33]=1;
    const UINT layout[]{3,0,1,7,4, 3,0,1,7,0x105, 3,8,1,6,0x105, 5,0,1,0,6,
                        0x300,0,7,16,0x404};
    std::memcpy(p+64,layout,sizeof(layout));
    std::memcpy(p+code/4,words,sizeof(words));
    const UINT psv[]{0x30565350,88,52,0,0,0,0,0,UINT32_MAX,5,0,0,1,1,1,0,
                     1,24, 5,3,7,7,12,0};
    const uint8_t priv[]{0xdc,0xe2,2,0,4,2,0,0, 0x1c,0,0x10,0,0xe0,0,0,0,
                         0x20,0,0x20,0,packed,0,0,0};
    return AttachComputePriv(AttachNativeFeatures(PackNativeShader(raw,5),psv,0x02000000u),priv);
}

// The scratch-register literal looks like END, but is not executable.
// The dynamic 8-DWORD SMEM load starts at byte 20 of a 32-byte view
// and overwrites its own descriptor. Only the first three words fit.
inline std::vector<uint8_t> DirectScalarLoad(UINT setup=0xba80f814, UINT wait=0xbf8cc07f)
{
    return TwoTableProgram({
        setup,0xbf810000,0xba80f815,0x400,
        0xf4200706,0xfa000000,0xbe880307,0x8f148506,0xf4080504,0x28000000,0xbf8cc07f,
        0xf42c050a,0x0c000000,wait,0x7e000216,0x4a00001c,0x7e020217,
        0xe0740000,0x80040000
    },9,1,0,0,5);
}

// A wave32 comparison can target s21 without modifying s22. Select the
// complement twice to isolate lane zero, then restore EXEC from s23.
inline std::vector<uint8_t> Wave32Predicates(bool wave32=true, bool clear=false)
{
    return TwoTableProgram({
        0xf4200506,0xfa000000,0xbf8cc07f,0xbe97037e,
        // Copy the complete ballot into s24 and alias it in AND.
        // An empty intersection can skip s22, making the store invalid.
        0xbe980317,clear ? 0x87188018u : 0x87187e18u,
        0xbe993c18,0xbf880001,0xbe960306,
        0xd4c20015,0x00020080,0x8a7e157e,0x8a7e7e17,
        0x7e000214,0x7e020216,0xe0740000,0x80040000,0xbefe0317
    },9,32,0,0,0,1,6,wave32);
}

// Halve a scalar from 24 until it is less than 6. The loop runs three
// times. Reverse the bits of the final value and count from both ends.
inline std::vector<uint8_t> BitScanLoop(UINT first, UINT second, UINT step=0x91028102)
{
    return TwoTableProgram({
        0xf4200506,0xfa000000,0xbf8cc07f,0xb0020018,
        step,0xbf048602,0xbf84fffd,
        0x7e000202,0x7e007100,first,second,
        0xe0740000,0x80040000
    });
}

// A heap-selected Texture2D reports its width both as a descriptor
// field and as an IMAGE_GET_RESINFO result. Read (1,2) using separate
// address registers and overwrite the address only after issuing the load.
inline std::vector<uint8_t> DirectImageLoad(UINT wait=0xbf8cc07f, UINT slotShift=0x8f148506,
                                             bool spill=false, bool mix=false, bool relocate=false,
                                             UINT duringRestore=0, UINT reuseWait=0)
{
    std::vector<UINT> words{
        0xf4200706,0xfa000000,0xbe880307,slotShift,0xf40c0504,0x28000000,wait
    };
    if (duringRestore) {
        // Carry the image in v8:15, overwrite its source, and recover
        // s20:27 from the first active lane. No copied DWORD can be
        // substituted with one from a later load of a different image.
        for (UINT i=8;i--;) {
            if (mix && i==3)
                words.insert(words.end(),{0x8f149406,0xf40c0504,0x28000000,0xbf8cc07f});
            words.push_back(0x7e000200u|((8u+i)<<17)|(20u+i));
        }
        words.insert(words.end(),{0x8f149406,0xf40c0504,0x28000000,0xbf8cc07f});
        for (UINT i=0;i<8;++i) {
            if (i==6) words.push_back(duringRestore);
            words.push_back(0x7e000500u|((20u+i)<<17)|(8u+i));
        }
    } else if (relocate) {
        // Save the UAV table and direct heap in separate pairs. Reuse
        // s8:9 before issuing either load so a register alias would fail.
        words={0xbea40408,0xbe880307,0xbea60408,0xbe880480,
               0xf4080412,0xfa000000,0xf4200806,0xfa000000,
               slotShift,0xf40c0513,0x28000000,wait};
        // s20..27 -> s24..31 -> s20..27. Change the copy direction
        // on the return path and keep the canary out of both tuples.
        // Recompute the same slot in s34. s20 already holds an opaque
        // descriptor, so using it as SOFFSET would fail before the mix.
        if (mix) words.insert(words.end(),{0x8f228506,0xf40c0a13,0x44000000,0xbf8cc07f});
        words.insert(words.end(),{0xbe9e041a,0xbe9c0418,0xbe9a0416,
            mix ? 0xbe980428u : 0xbe980414u,0xbe940418,0xbe96041a,0xbe98041c,0xbe9a041e});
    } else if (spill) {
        // Reuse both the original SGPRs and the heap selector. A single
        // lane from the second load must not validate a mixed descriptor.
        for (UINT i=0;i<8;++i)
            words.insert(words.end(),{0xd7610005,(20u+i)|((128u+i)<<9)});
        words.insert(words.end(),{0x8f149406,0xf40c0504,0x28000000,0xbf8cc07f});
        if (mix) words.insert(words.end(),{0xd7610005,27u|(135u<<9)});
        for (UINT i=0;i<8;++i)
            words.insert(words.end(),{0xd7600014u+i,261u|((128u+i)<<9)});
        words.push_back(0x7da40080);
    }
    words.insert(words.end(),{
        0x90009e15,0x8f018216,0x88000100,0x8700ff00,0x0000ffff,0x81008100,
        0x7e000280,0x7e020281,0x7e040282,0xf0381308,0x00050400,
        0xf004110a,0x00050101,0x00000002,0xbf8c3f70,
        0x4a000800,relocate ? 0x4a000020u : 0x4a00001cu,0xe0740000,0x80040000
    });
    // Both the early comparison and the final pair must match for the
    // loaded texel to survive both conditional moves.
    if (duringRestore) words.insert(words.end()-2,{0x02020280,0x7dc41c1a,0x02020280});
    if (reuseWait) {
        // Reuse v8 after the descriptor comparison. Two scalar arms
        // issue the same masked load. A packed add of zero copies the
        // full texel only after both incoming VM dependencies retire.
        // v0 already holds the first output, so the NSA mip operand
        // must explicitly name v4 (zero) in both arms.
        words.insert(words.end()-2,{0x7e080280,0x7da40880,0x7e040281,0x7e060282,
            0xbf860004,0xf004110a,0x00050802,0x00000403,0xbf820003,
            0xf004110a,0x00050802,0x00000403,reuseWait,0xcc020001,0x18010108});
    }
    return TwoTableProgram(words,9,spill ? 32 : 1,0,0,5,1,6,spill,duringRestore ? 16u : 7u);
}

// S20:23 is one guest root argument. Pair the two outer and the two
// inner DWORDs to expose repeated reads of dword zero. The input SRV
// and the two-word output UAV still have distinct physical tables.
inline std::vector<uint8_t> NativeRootWords(UINT count=4, UINT first=20)
{
    return TwoTableProgram({
        0xf4200606,0xfa000000,0xbf8cc07f, // s24 = input[0]
        0x7e000218,0x4a000014,0x4a000017, // v0 = s24+s20+s23
        0x7e020215,0x4a020216,            // v1 = s21+s22
        0xe0740000,0x80040000
    },9,1,0,0,0,count,first);
}

// Enter at the comparison, then take two different backedges through
// separate updates. The final counter is 4 and the sum is 2+3+2.
inline std::vector<uint8_t> MultiLatchLoop(UINT edge=0xbf82fff6)
{
    return TwoTableProgram({
        0xf4200606,0xfa000000,0xbf8cc07f,0xbe940380,0xbe950380,0xbf820004,
        0x81158215,0xbf820002,0x81158315,0xbf820000,
        0x81148114,0xbf098414,0xbf850004,0xbf068214,0xbf850001,edge,0xbf82fff7,
        0x7e000215,0x4a000018,0x7e020214,0xe0740000,0x80040000
    });
}

// The two external edges enter opposite sides of the same loop. Starting
// with +2 gives 2,3,5. Starting with +1 gives 1,3,4. PC-relative data
// must keep its original address when the loop body is cloned.
inline std::vector<uint8_t> SplitEntryTable(UINT branch=0xbf850004, UINT count=1)
{
    return TwoTableProgram({
        0xf4200606,0xfa000000,0xbf8cc07f,0xb0140000,
        0xbf069406,branch,
        0x81148114,0xbf0a8414,0xbf840005,0xbf820000,
        0x81148214,0xbf0a8414,0xbf85fff9,0xbf800000,
        // GETPC is at word 22 (including the eight-word table setup).
        0xbe961f00,0x8016ff16,4u*(36u-23u),0x82178017,
        0xf400064b,0xfa000000,0xbf8cc07f,
        0x7e000219,0x7e020214,0xe0740000,0x80040000,
        0xbf810000,0xbf810000,count,0xabcdef01
    });
}

// A scalar buffer word selects a pair of DWORDs in the counted trailer.
// The vector load overwrites the address, so both words must use the old pair.
inline std::vector<uint8_t> VectorTable(UINT shift=3, UINT high=0x01a81680, UINT wait=0xbf8c3f70)
{
    return TwoTableProgram({
        0xf4200606,0xfa000000,0xbf8cc07f,
        0xbe8a1f00,0x800aff0a,4u*(30u-12u),0x820b800b,
        0x7e020218,0x36040281,0x34040480|shift,
        0xd70f6a02,0x00001502,0xd5286a03,high,
        0xdc348000,0x027d0002,wait,0xe0740000,0x80040200,
        0xbf810000,0xbf810000,4,0x12345678,0x89abcdef,0x31578423,0xfcba8213
    });
}

// Two different GETPC sites point to the same table. Changing one arm
// must invalidate the common address even if this dispatch skips it.
inline std::vector<uint8_t> JoinedVectorTable(UINT alternateOffset=0)
{
    return TwoTableProgram({
        0xf4200606,0xfa000000,0xbf8cc07f,0xbf068006,0xbf850005,
        0xbe8a1f00,0x800aff0a,4u*(37u-14u),0x820b800b,0xbf820004,
        0xbe8a1f00,0x800aff0a,4u*(37u-19u)+alternateOffset,0x820b800b,
        0x7e020218,0x36040281,0x34040483,
        0xd70f6a02,0x00001502,0xd5286a03,0x01a81680,
        0xdc348000,0x027d0002,0xbf8c3f70,0xe0740000,0x80040200,
        0xbf810000,0xbf810000,4,0x12345678,0x89abcdef,0x31578423,0xfcba8213
    });
}

// Both arms form independent vector addresses before a common load. A
// wider offset or nonzero high word on even one arm must fail the join.
inline std::vector<uint8_t> JoinedVectorAddress(UINT branch=0xbf850006, UINT offset=8,
                                                UINT high=0x01a81680)
{
    return TwoTableProgram({
        // Compare the reflected SRV's first canary with the root DWORD.
        0xf4200606,0xfa000000,0xbf8cc07f,
        0xbe8a1f00,0x800aff0a,4u*(36u-12u),0x820b800b,
        0xbf060618,branch,
        0x7e040280,0xd70f6a02,0x00001502,0xd5286a03,0x01a81680,0xbf820005,
        0x7e040280u|offset,0xd70f6a02,0x00001502,0xd5286a03,high,
        0xdc348000,0x027d0002,0xbf8c3f70,0xe0740000,0x80040200,
        0xbf810000,0xbf810000,4,0x12345678,0x89abcdef,0x31578423,0xfcba8213
    });
}

// Split 2*x into (0,4) and [4,upper). A three-word read at
// trunc(x*0.5+0.5) overwrites both x and 2*x in the selected lanes.
// The complement must still see its original inputs. Return X and Z.
inline std::vector<uint8_t> FloatVectorTable(UINT input, UINT upper=0x41000000,
                                             UINT restore=0x8afe7e04, UINT fma=0x03c02d01)
{
    std::vector<uint32_t> words{
        0xf4200606,0xfa000000,0xbf8cc07f,0x7e020218,0x36020281,
        0x4a020280u|input,0x7e020d01,0x0e0402f4,0x7c220480,
        0x7c020480,0xd4040000,0x000204ff,0x40800000,
        0x8780006a,0xbe842400,0xbf880012
    };
    const auto read=[&](UINT afterGetPc) {
        words.insert(words.end(),{
            0xbe9603f0,0xd54b0003,fma,0x7e061103,0x3008069f,0xd6ff0003,0x00020682,
            0xbe8a1f00,0x800aff0a,4u*(74u-afterGetPc),0x820b800b,
            0xd70f6a03,0x00001503,0x5008080b,0xdc3c8000,0x017d0003,
            0xbf8c3f70,0x7e040303
        });
    };
    read(32);
    words.insert(words.end(),{
        restore,0x7c0604f6,0xd4040000,0x000204ff,upper,
        0x8780006a,0xbe802400,0xbf880012
    });
    read(58);
    words.insert(words.end(),{
        0xbefe0404,0xe0740000,0x80040100,0xbf810000,0xbf810000,
        6,0x11,0x22,0x33,0x44,0x55,0x66
    });
    return TwoTableProgram(words);
}

// The SDWA byte selection drops bit 8 before scaling, and occurs before
// GETPC. Selecting a half instead makes this table too small.
inline std::vector<uint8_t> SelectedVectorTable(UINT select=0x00860619)
{
    return TwoTableProgram({
        0xf4200606,0xfa000000,0xbf8cc07f,0x7e020218,0x360202ff,0x101,
        0xbe990383,0x340402f9,select,
        0xbe8a1f00,0x800aff0a,4u*(33u-18u),0x820b800b,
        0xd70f6a02,0x00001502,0xd5286a03,0x01a81680,
        0xdc348000,0x027d0002,0xbf8c3f70,0xe0740000,0x80040200,
        0xbf810000,0xbf810000,4,0x12345678,0x89abcdef,0x31578423,0xfcba8213
    });
}

// Read twice from an inherited scalar PC pair. A change after the first
// load would invalidate its range proof when the loop repeats.
inline std::vector<uint8_t> LoopVectorTable(UINT increment=0)
{
    return TwoTableProgram({
        0xf4200606,0xfa000000,0xbf8cc07f,0xbe940380,
        0xbe8a1f00,0x800aff0a,4u*(36u-13u),0x820b800b,
        0x7e020218,0x36040281,0x34040483,
        0xd70f6a02,0x00001502,0xd5286a03,0x01a81680,
        0xdc348000,0x027d0002,0xbf8c3f70,
        0x800a800au|(increment<<8),0x820b800b,
        0x81148114,0xbf0a8214,0xbf85fff1,0xe0740000,0x80040200,
        0xbf810000,0xbf810000,4,0x12345678,0x89abcdef,0x31578423,0xfcba8213
    });
}

// Each lane exchanges with its eight-lane neighbour, then selects the
// first sum from the other row of 16. Read the two host halves at lane 0.
inline std::vector<uint8_t> RowExchange()
{
    return TwoTableProgram({
        0xf4200606,0xfa000000,0xbf8cc07f,
        0x7e020300,0x4a0202e9,0xde54c101,0xd7780002,0x02010101,
        0xd760001a,0x00014101,0x7da40080,0x4a000418,0x7e02021a,
        0xe0740000,0x80040000
    },9,64);
}

// Compare the first output word with input[1], replace it with the
// root constant, then store the pre-CAS word at byte offset four.
inline std::vector<uint8_t> BufferCompareSwap(UINT wait=0xbf8c3f70)
{
    return TwoTableProgram({
        0xf4200506,0xfa000004,0xbf8cc07f,0x7e000206,0x7e020214,
        0xe0c44000,0x80040000,wait,0xe0700004,0x80040000
    });
}

// Keep a snapshot of lane 63, then overwrite it while only lane zero
// is active. READLANE must observe both sides of that write.
inline std::vector<uint8_t> WriteInactiveLane(UINT args=0x00017e18)
{
    return TwoTableProgram({
        0xf4200606,0xfa000000,0xbf8cc07f,0x7e040300,0xd7600019,0x00017f02,
        0x7da40080,0xd7610002,args,0xd760001a,0x00017f02,
        0x7e00021a,0x7e020219,0xe0740000,0x80040000
    },9,64);
}

// Park the two halves of a lane-63 predicate in lanes 5 and 6 of v2.
// Restore into a different SGPR pair and use it as the execution mask.
inline std::vector<uint8_t> RestoreLaneMask(UINT skip=0xbf850008)
{
    return TwoTableProgram({
        0xf4200606,0xfa000000,0xbf8cc07f,0x7d8400bf,0xbe94046a,
        0xbe9a046a,0xbf068006,skip,
        0xd7610002,0x00010a14,0xd7610002,0x00010c15,
        0xd760001a,0x00010b02,0xd760001b,0x00010d02,
        0xbefe041a,0x4a000018,0x7e020218,0xe0740000,0x80040000
    },9,64);
}

// Dynamic offset from the root, width eight from bit 19. The signed
// extraction aliases its own field descriptor, not the source word.
inline std::vector<uint8_t> DynamicBitField(UINT wait=0xbf8cc07f)
{
    return TwoTableProgram({
        0xf4200606,0xfa000000,wait,0xbe861d93,0xbe9403ff,0xabc00000,
        0x93960618,0x94060614,0x7e000216,0x7e020206,0xe0740000,0x80040000
    });
}

// Extract the high half and the top byte before converting to binary32.
inline std::vector<uint8_t> SelectedBytes()
{
    return TwoTableProgram({
        0xf4200606,0xfa000000,0xbf8cc07f,0x7e0402ff,0x91a01234,
        0x7e000cf9,0x00050602,0x7e022902,0xe0740000,0x80040000
    });
}

// Clear the sign bit and set bit 33 modulo 32 in different SGPRs.
inline std::vector<uint8_t> ScalarBitSet()
{
    return TwoTableProgram({
        0xf4200606,0xfa000000,0xbf8cc07f,0xbe981b9f,0xbe861da1,
        0x7e000218,0x7e020206,0xe0740000,0x80040000
    });
}

} // namespace pc_compat::test_fixtures
