#pragma once

#include "buffer_readback_fixture.h"
#include "native_compute_fixture.h"
#include "../../compute/compute_internal.h"
#include "../../translated/translated_root_signature_cache.h"
#include <array>
#include <bit>

namespace pc_compat::test_fixtures {

// SETPC jumps over a reachable arm longer than a SOPP displacement.
// The taken jump keeps v0 and clears SCC via ADDC. The alternate arm
// changes v0 and preserves the nonzero comparison through the join.
inline std::vector<uint8_t> ScalarPcJump(UINT extra=0,UINT high=128,bool bypass=false)
{
    std::vector<UINT> words{
        0xf4200606,0xfa000000,0xbf8cc07f,0x7e00028b,0xbf078018,
        bypass ? 0xbf850005u : 0xbf840005u,
        0xbe8a1f00,0x800aff0a,0,0x820b000bu|(high<<8),0xbe80200a
    };
    words.insert(words.end(),32768,0xbf800000);
    words.push_back(0x7e000296);
    words[8]=4u*(UINT(words.size())-7)+extra;
    words.insert(words.end(),{0x7e0202ff,0x13579bdf,0xbf840001,0x7e0002a1,0xe0740000,0x80040000});
    return TwoTableProgram(words);
}

// SMEM loads a complete VCC even under a one-lane EXEC. The scalar
// reads must recover all bits of both host halves after the LGKM wait.
inline std::vector<uint8_t> NativeBufferVcc(bool w32, UINT wait=0xbf8cc07f,
                                            UINT beforeWait=0xbf800000, UINT threads=0)
{
    return TwoTableProgram({
        0x7da40080,w32 ? 0xf4201a86u : 0xf4241a86u,0xfa000000,beforeWait,wait,
        0x7e00026a,w32 ? 0x7e020206u : 0x7e02026bu,0xe0740000,0x80040000
    },9,threads ? threads : (w32 ? 32u : 64u),0,0,0,1,6,w32);
}

// Scale a loop counter in s[0:1], add it to GETPC and broadcast the
// result into v[2:3]. The last iteration reads the top half (or byte)
// of the last DWORD. Check both extensions with the same sign bit.
inline std::vector<uint8_t> NarrowCodeTable(bool bytes=false, UINT extra=0, UINT wait=0xbf8c3f70)
{
    std::vector<UINT> words{
        0xf4200606,0xfa000000,0xbf8cc07f,0xbe8a1f00,0x800aff0a,0,0x820b800b,
        0xbe800380,0xbe810380,
        bytes ? 0x8f888000u : 0x8f888100u,0x800c0a08,0x820d0b09,0x7e04020c,0x7e06020d,
        (bytes ? 0xdc208000u : 0xdc288000u)|extra,0x007d0002,
        bytes ? 0xdc248000u : 0xdc2c8000u,0x017d0002,wait,
        0x81008100,bytes ? 0xbf068800u : 0xbf068400u,0xbf84fff3,
        0xe0740000,0x80040000
    };
    words[5]=4u*(UINT(words.size())+3-4);
    words.insert(words.end(),{0xbf810000,0xbf810000,2,0x12345678,0x89abcdef});
    return TwoTableProgram(words);
}

// A root scalar crosses LDS and forms a full 64-bit byte index.
// With 43 DWORDs, index 20 reaches the last complete pair, while
// index 21 straddles the boundary. Index 2^29 aliases zero in the
// low DWORD but carries into the high word of the address.
inline std::vector<uint8_t> CheckedLdsCodeTable(UINT high=0x01aa060b, UINT wait=0xbf8cc07f,
                                                bool dwordOffset=false, bool splitShift=false)
{
    std::vector<UINT> words{
        0xf4200606,0xfa000000,0xbf8cc07f,0xbe8a1f00,0x800aff0a,0,0x820b800b,
        0x7e020206,0xd8340000,0x00000100,0xbf8cc07f,0xd8d80000,0x02000000,wait,
    };
    // A DWORD shift truncates before ADD_CO. Only that form may add a
    // literal zero to the high DWORD instead of the paired shift result.
    const auto shift=[&] {
        if (dwordOffset) words.push_back(0x34040483);
        else words.insert(words.end(),{0x7e060280,0xd6ff0002,0x00020483});
    };
    if (splitShift) {
        // Independent B64 definitions lose their identity at the join.
        // That must not make either low word a standalone DWORD offset.
        const UINT length=dwordOffset ? 1u : 3u;
        words.insert(words.end(),{0xbf068006,0xbf840001u+length});
        shift();
        words.push_back(0xbf820000u+length);
    }
    shift();
    words.insert(words.end(),{
        0xd70f6a02,0x00001502,0xd5286a03,high,
        0xdc348000,0x007d0002,0xbf8c3f70,0x4a000018,0xe0740000,0x80040000
    });
    words[5]=4u*(UINT(words.size())+3-4);
    words.insert(words.end(),{0xbf810000,0xbf810000,43});
    for (UINT i=0;i<43;++i) words.push_back(i+1);
    return TwoTableProgram(words,9,1,512,1);
}

// The fourth pass reads v5 written after the preceding M0 selection.
// An issued but unretired load on the backedge cannot supply the word.
inline std::vector<uint8_t> CarriedRelativeLoop(bool wait=true)
{
    return TwoTableProgram({
        0xf4200506,0xfa000000,0xbf8cc07f,0x87168706,0xbe950380,
        0x7e0202a5,0x7e040285,0x7e060287,0x7e08028d,
        0xbefc0315,0x7e008702,0x4a020300,0xe0300000,0x80030500,
        wait ? 0xbf8c3f70u : 0xbf800000u,0x81158115,
        0xbf091615,0xbf850001,0xbf82fff6,
        0xe0740000,0x80040000
    });
}

// The high half of a short Wave64 is real register storage once EXEC
// is widened. Select the guest local ID for participating lanes and
// seven for dormant lanes. Lane 32 distinguishes 1 and 36 threads.
inline std::vector<uint8_t> ShortWaveExchange(UINT threads, bool restore=true, bool seed=true)
{
    return TwoTableProgram({
        0xf4200506,0xfa000000,0xbf8cc07f,0xbe9625c1,
        0xd5010002,(seed ? 135u : 256u)|(256u<<9)|(22u<<18),
        0xd7600018,258u|(160u<<9),0xd7600019,258u|(191u<<9),
        restore ? 0xbefe0416u : 0xbf800000u,
        0x7da40080,0x7e000218,0x7e020219,0x4a020214,
        0xe0740000,0x80040000
    },9,threads);
}

// Sign extension must survive until the in-place B64 shift. A stale
// high word cannot be paired with a newly written low word or vice versa.
inline std::vector<uint8_t> SignedIndexCodeTable(UINT high=0x3006049f, UINT overwrite=0xbf800000,
                                                bool loop=false, bool floating=false, bool split=false)
{
    std::vector<UINT> words{
        0xf4200606,0xfa000000,0xbf8cc07f,0xbe8a1f00,0x800aff0a,0,0x820b800b,
        0x7e040206,high,overwrite,0xd6ff0002,0x00020483,
        0xd70f6a02,0x00001502,0xd5286a03,0x01aa060b,
        0xdc348000,0x007d0002,0xbf8c3f70,0xe0740000,0x80040000
    };
    if (split) {
        // The stale floating value must be replaced on both sides of
        // saved EXEC. Extract bits 2..3, then insert the low two bits.
        // An unproved conversion in one arm invalidates the whole join.
        words.insert(words.begin()+8,{
            0x7e080206,0x7e040f04,0xbe9624c1,0xbf880006,
            0xd5480002,260u|(130u<<9)|(130u<<18),0x34040482,
            0xd7710002,260u|(131u<<9)|(258u<<18),floating ? 0x7e040f04u : 0xbf800000u,
            0x8afe7e16,0xbf880001,0x7e040206,0xbefe0416
        });
    } else if (loop) {
        // Extract the top 31 bits, then conditionally replace that field
        // with a scalar on each iteration. The rejected variant selects
        // an unbounded float conversion on the very same backedge.
        words.insert(words.begin()+8,{
            0x2c040481,0xbe880380,0x87098106,0x81098209,
            0x81088108,0xbf060908,0xbf850006,0xd4c2006a,0x00020080,
            0x7e080f02,0xd5010002,258u|((floating ? 260u : 8u)<<9)|(106u<<18),0xbf82fff7
        });
    }
    words[5]=4u*(UINT(words.size())+3-4);
    words.insert(words.end(),{0xbf810000,0xbf810000,42});
    for (UINT i=0;i<42;++i) words.push_back(i+1);
    return TwoTableProgram(words);
}

// The conditional exit precedes a possible write on the backedge.
// Even if the first visit sees a field in v2, every later visit must
// retain its definition for the checked table lookup to be legal.
inline std::vector<uint8_t> LoopFieldCodeTable(bool overwrite=false)
{
    std::vector<UINT> words{
        0xf4200606,0xfa000000,0xbf8cc07f,0xbe8a1f00,0x800aff0a,0,0x820b800b,
        0x7e040206,0x36040481,0x87098106,0x81098209,0xbe880380,
        0x81088108,0xbf060908,0xbf850002,overwrite ? 0x7e040206u : 0xbf800000u,0xbf82fffb,
        0x3a040481,0x34040483,0xd70f6a02,0x00001502,0xd5286a03,0x01a81680,
        0xdc348000,0x007d0002,0xbf8c3f70,0xe0740000,0x80040000
    };
    words[5]=4u*(UINT(words.size())+3-4);
    words.insert(words.end(),{0xbf810000,0xbf810000,4,1,2,3,4});
    return TwoTableProgram(words);
}

// An unsigned three-bit field selects one of eight nine-DWORD records.
// The displaced X4 read reaches word 71 and the scalar-width load
// reaches word 72. Both use the same in-place BFE/MUL_U24/shift result.
inline std::vector<uint8_t> PackedFieldCodeTable(UINT count=72)
{
    std::vector<UINT> words{
        0xf4200606,0xfa000000,0xbf8cc07f,0xbe8a1f00,0x800aff0a,0,0x820b800b,
        0x7e040206,0xd5480002,0x020d0502,0x16040489,0x34040482,
        0xd70f6a02,0x00001502,0xd5286a03,0x01a81680,
        0xdc388010,0x047d0002,0xdc308020,0x017d0002,0xbf8c3f70,
        0x7e000307,0xe0740000,0x80040000
    };
    words[5]=4u*(UINT(words.size())+3-4);
    words.insert(words.end(),{0xbf810000,0xbf810000,count});
    for (UINT i=0;i<count;++i) words.push_back(i+1);
    return TwoTableProgram(words);
}

// Select a one-based index from the last three DWORDs, subtract
// one and use it in a second lookup. The first result aliases its
// address. A zero on any selectable path would wrap at subtraction.
inline std::vector<uint8_t> ChainedCodeTable(UINT middle=2, UINT lower=128, UINT upper=130,
                                             bool sign=true, UINT wait=0xbf8c3f70, bool restore=false)
{
    std::vector<UINT> words{
        0xf4200606,0xfa000000,0xbf8cc07f,0xbe8a1f00,0x800aff0a,0,0x820b800b,
        0x7e020218,sign ? 0xd5580002u : 0xd5590002u,257u|(lower<<9)|(upper<<18),
        0x34040482,0xd70f6a02,0x00001502,0xd5286a03,0x01a81680,
        0xdc30800c,0x027d0002,wait,0x4a0404c1,0x34040482,
        0xd70f6a02,0x00001502,0xd5286a03,0x01a81680,
        0xdc308000,0x007d0002,0xbf8c3f70,0xe0740000,0x80040000
    };
    if (restore) {
        // Initialize v2 to zero on all lanes. Only lane zero performs
        // the first lookup. Restoring EXEC before the subtraction
        // reintroduces zero indices that the load did not overwrite.
        words.insert(words.begin()+18,0xbefe041a);
        words.insert(words.begin()+8,{0x7e040280,0xbe9a047e,0x7da40080});
    }
    words[5]=4u*(UINT(words.size())+3-4);
    words.insert(words.end(),{0xbf810000,0xbf810000,6,11,12,13,3,middle,1});
    return TwoTableProgram(words,9,restore ? 64u : 1u);
}

// -2^-30 rounds to a fraction of one on an uncorrected host. Exercise
// in-place scaling, conversion and sign extension with a non-power-of-two
// table. An intervening MOV must invalidate the fraction's definition.
inline std::vector<uint8_t> FractionCodeTable(UINT factor=0x40400000, UINT update=0xbf800000)
{
    std::vector<UINT> words{
        0xf4200606,0xfa000000,0xbf8cc07f,0xbe8a1f00,0x800aff0a,0,0x820b800b,
        0x7e020218,0x7e0440ff,0xb0800000,update,0x100404ff,factor,
        0x7e040f02,0x3006049f,0xd6ff0002,0x00020482,
        0xd70f6a02,0x00001502,0xd5286a03,0x01aa060b,
        0xdc308000,0x007d0002,0xbf8c3f70,0xe0740000,0x80040000
    };
    words[5]=4u*(UINT(words.size())+3-4);
    words.insert(words.end(),{0xbf810000,0xbf810000,3,41,42,43});
    return TwoTableProgram(words);
}

// Compute x % 3 via q=mulhi(x,m)>>1, then x-(2*q+q). The
// multiplier and dividend definition both matter to the bound.
inline std::vector<uint8_t> RemainderCodeTable(UINT multiplier=0xaaaaaaab, UINT update=0xbf800000)
{
    std::vector<UINT> words{
        0xf4200606,0xfa000000,0xbf8cc07f,0xbe8a1f00,0x800aff0a,0,0x820b800b,
        0x7e020218,0xd56a0003,0x000202ff,multiplier,0x2c060681,
        0xd7460003,0x040d0303,update,0x4c060701,0x34060682,
        0xd70f6a03,0x00001503,0xd5286a04,0x01a81680,
        0xdc308000,0x007d0003,0xbf8c3f70,0xe0740000,0x80040000
    };
    words[5]=4u*(UINT(words.size())+3-4);
    words.insert(words.end(),{0xbf810000,0xbf810000,3,41,42,43});
    return TwoTableProgram(words);
}

// Lane zero reuses v2 as scratch for one or two iterations, then
// replaces it under the saved narrow EXEC. Other lanes retain the old
// index. The alternate form increments before the loop, which may
// overwrite the index if its body changes. Return both lane lookups.
inline std::vector<uint8_t> MaskedCodeTable(UINT prior=1, UINT selected=2,
                                            UINT update=0xbf800000, bool increment=false)
{
    std::vector<UINT> words{
        0xf4200606,0xfa000000,0xbf8cc07f,0xbe8a1f00,0x800aff0a,0,0x820b800b,
        0x87098118,0x81098109,0xbe880380,
        0x7e040280u|prior,0xbe9a037e,0x7da40080,0xbf880009,
        0xbe9b037e,increment ? 0x4a040481u : 0xbf800000u,update,
        increment ? 0xbf800000u : 0x7e040218u,0x81088108,0xbf0a0908,0xbf85fffb,
        0xbefe031b,increment ? 0xbf800000u : 0x7e040280u|selected,0xbefe031a,
        0x34040482,0xd70f6a02,0x00001502,0xd5286a03,0x01a81680,
        0xdc308000,0x027d0002,0xbf8c3f70,0xd760001c,0x00010302,
        0x7da40080,0x7e000302,0x7e02021c,0xe0740000,0x80040000
    };
    words[5]=4u*(UINT(words.size())+3-4);
    words.insert(words.end(),{0xbf810000,0xbf810000,3,41,42,43});
    return TwoTableProgram(words,9,32,0,0,0,1,6,true);
}

// Three waves exit the loop on iterations 1, 2 and 3. The final
// wave can be a single thread. Return LDS[0] written before the loop
// and the final counter written by thread 64 after reconvergence.
inline std::vector<uint8_t> FullLdsWaveLoop(UINT threads=65, UINT granules=64)
{
    return TwoTableProgram({
        0xf4200606,0xfa000000,0xbf8cc07f,0x34040082,0x7e020218,
        0xd8340000,0x00000102,0xbf8cc07f,
        0x2c060085,0x4a060681,0xbe880380,
        0x81088108,0x7d840608,0xbf86fffd,
        0x7e020208,0xd8340200,0x00000102,0xbf8cc07f,0xbf8a0000,
        0x7da40080,0xd8dcc000,0x00000002,0xbf8cc07f,0xe0740000,0x80040000
    },9,threads,granules*512u,granules,0,1,6,true);
}

// Save a GETPC pair across the v2:63 / v3:0 boundary, then change
// the source and save its new high word. Even identical high bits
// must not authorize a mixed pair from different address definitions.
inline std::vector<uint8_t> SpilledCodeTable(UINT highLane=0, UINT lowDst=2)
{
    std::vector<UINT> words{
        0xf4200606,0xfa000000,0xbf8cc07f,0xbe8a1f00,0x800aff0a,0,0x820b800b,
        0xd7610002,0x00017e0a,0xd7610003,0x0001000b,
        0x800a840a,0x820b800b,0xd7610003,0x0001020b,0xbe8a0380,0xbe8b0380,
        0xd7600000u|lowDst,0x00017f02,0xd7600003,259u|((128u+highLane)<<9),
        0xf4040601,0xfa000000,0xbf8cc07f,0x7da40080,
        0x7e000218,0x7e020219,0xe0740000,0x80040000
    };
    words[5]=4u*(UINT(words.size())+3-4);
    words.insert(words.end(),{0xbf810000,0xbf810000,3,0x12345678,0x89abcdef,0x31578423});
    return TwoTableProgram(words,9,64);
}

// READFIRSTLANE broadcasts the two halves of the vector address to
// s2:s3. Both the carry chain and the scalar wait must survive.
enum class FirstLanePath { Saved, Loop, Survivors };
inline std::vector<uint8_t> FirstLaneCodeTable(UINT high=0x01a81680, UINT wait=0xbf8cc07f,
                                               UINT write=0, FirstLanePath path=FirstLanePath::Saved)
{
    std::vector<UINT> words{
        0xf4200606,0xfa000000,0xbf8cc07f,0xbe8a1f00,0x800aff0a,0,0x820b800b,
        0x7e020218,0x36040281,0x34040483,
        0xd70f6a02,0x00001502,0xd5286a03,high,
        0x7e040502,0x7e060503,0xf4040601,0xfa000000,wait,
        0x7e000218,0x7e020219,0xe0740000,0x80040000
    };
    if (path==FirstLanePath::Loop) {
        // Include both broadcasts and the load in the loop. Only the
        // second pass observes an EXEC change on the returning edge.
        words.insert(words.begin()+19,{0x81158115,0xbf068215,0xbf850002,write,0xbf82ffef});
        words.insert(words.begin()+7,0xbe950380);
    }
    words[5]=4u*(UINT(words.size())+3-4);
    words.insert(words.end(),{0xbf810000,0xbf810000,4,0x12345678,0x89abcdef,0x31578423,0xfcba8213});
    // Save EXEC in s[26:27], clear it and restore after two passes.
    // Only the backedge runs write. The first possible exit alone
    // cannot prove the saved mask is still nonempty on a later exit.
    if (write && path==FirstLanePath::Saved) words.insert(words.begin(),{
        0xbe9a047e,0xbe950380,0xbefe0480,0x81158115,0xbf068215,
        0xbf850002,write,0xbf82fffb,0xbefe041a
    });
    if (path==FirstLanePath::Survivors) {
        // s26 and s28 initially hold identical EXEC masks. Remove
        // the selected lanes from s26, then intersect the nonempty
        // remainder with s28. Clobbering either input loses the proof.
        const UINT end=UINT(words.size())-7;
        words.insert(words.begin(),{
            0xbe9a047e,0xbe9c2480,0x8a9a7e1a,0xbf840000u|(end+2),write,0x87fe1a1c
        });
    }
    return TwoTableProgram(words);
}

// Lane eight is the last active index below nine. Its two DWORDs
// exactly reach the end of the table, while allowing lane nine would
// overrun it even though only lane eight stores the result.
inline std::vector<uint8_t> PrefixCodeTable(UINT limit=9)
{
    std::vector<UINT> words{
        0xf4200606,0xfa000000,0xbf8cc07f,0xbe8a1f00,0x800aff0a,0,0x820b800b,
        0xd7650002,0x000100c1,0x7d280480u|limit,0x3006049f,
        0xd6ff0002,0x00020482,0xd70f6a02,0x00001502,0x5006060b,
        0xdc348000,0x027d0002,0xbf8c3f70,0x7da40088,0xe0740000,0x80040200
    };
    words[5]=4u*(UINT(words.size())+3-4);
    words.insert(words.end(),{0xbf810000,0xbf810000,10,11,12,13,14,15,16,17,18,19,20});
    return TwoTableProgram(words,9,32,0,0,0,1,6,true);
}

template<size_t N>
inline std::vector<uint8_t> PackNativeBufferPair(const UINT (&words)[N], UINT stride, UINT type, UINT shape,
                                            bool rootSrv=false, bool typedOutput=false)
{
    constexpr UINT layout=256, used=layout+40, code=used+40;
    std::vector<UINT> raw((16+code+sizeof(words))/4);
    raw[0]=0x4d535346;
    raw[1]=0x101;
    raw[2]=code+sizeof(words);
    auto* p=raw.data()+4;
    p[0]=6;
    for (UINT i=2;i<24;++i) p[i]=0xdeadbeef;
    p[24]=112;
    auto* r=p+28;
    r[0]=code;
    r[2]=sizeof(words);
    r[10]=layout;
    r[12]=used;
    r[14]=r[15]=2;
    r[20]=7;
    r[30]=rootSrv ? 14u : 12u;
    r[31]=r[32]=r[33]=1;
    const UINT bindings[]{
        rootSrv ? 1u : 3u,0,rootSrv ? 2u : 1u,7,4, 3,0,1,6,rootSrv ? 0x106u : 0x105u,
        rootSrv ? 0x100u : 0x300u,0,7,stride,0x404, 0x303,0,6,typedOutput ? 4u : 16u,
        rootSrv ? 0x10604u : 0x10504u
    };
    std::memcpy(p+layout/4,bindings,sizeof(bindings));
    std::memcpy(p+code/4,words,sizeof(words));
    const UINT psv[]{
        0x30565350,112,52,0,0,0,0,0,UINT32_MAX,5,0,0,1,1,1,0,
        2,24, type,3,7,7,shape,0, typedOutput ? 6u : 8u,3,6,6,typedOutput ? 10u : 12u,0
    };
    return AttachComputePsv(PackNativeShader(raw,5),psv);
}

// The output aliases the ray pointer and origin. NSA swaps the two
// origin registers and carries the last two VGPRs in its third word.
inline std::vector<uint8_t> NativeRayNode(UINT pointer, UINT op=0xf1989f07,
                                         UINT vm=0xbf8c3f70, UINT lgkm=0xbf8cc07f,
                                         UINT tail=0x0a09, UINT shape=16)
{
    const bool nsa=(op&6)!=0;
    constexpr UINT nop=0xbf800000;
    const UINT words[]{
        0xbe880305,0xbe890380,0xbe850380,
        0xf4080302,0xfa000000,0xf4080404,0xfa000000,lgkm,
        0x7e0002ff,pointer,0x7e0202ff,0x40800000, // extent = 4
        nsa ? 0x7e0402f0u : 0x7e0402f2u,nsa ? 0x7e0602f2u : 0x7e0602f0u,0x7e080280,
        0x7e0a0280,0x7e0c0280,0x7e0e02f2, // direction (0,0,1)
        0x7e1002ff,0x7f800000,0x7e120308,0x7e1402f2, // inverse (+inf,+inf,1)
        op,0x00030000,nsa ? 0x04020301u : nop,nsa ? 0x08070605u : nop,nsa ? tail : nop,
        // GFX10 opcode 30 stores XYZW. Opcode 31 stores only XYZ.
        vm,0xe0780000,0x80040000,0xbf810000
    };
    return PackNativeBufferPair(words,4,4,shape);
}

template<class Create,class Bind,class Record,class Submit>
bool CheckNativeRayNodes(ID3D12Device* device,ID3D12Resource* readback,
                         const Create& create,const Bind& bind,const Record& record,const Submit& submit)
{
    using Result=std::array<UINT,4>;
    constexpr auto bits=[](float x){return std::bit_cast<UINT>(x);};
    // Skip a 64-byte prefix in the SRV to distinguish resource-relative
    // pointers from absolute offsets in the allocation.
    std::array<UINT,80> data{};
    auto* wide=data.data()+16;
    auto* half=wide+32;
    auto* triangle=half+16;
    constexpr float depths[]{3,1,4,-2};
    constexpr UINT lo[]{0x4200,0x3c00,0x4000,0},hi[]{0x4400,0x4000,0x4200,0x3c00};
    for (UINT i=0;i<4;++i) {
        wide[i]=0x10u+i;
        half[i]=0x20u+i;
        // The ray starts at (1,.5,0). Child 2 begins exactly at the
        // extent and child 3 lies behind the origin in the FP32 node.
        const float box[]{0,0,depths[i],2,2,depths[i]+1};
        std::memcpy(wide+4+6*i,box,sizeof(box));
        // FP16 has four hits, in entry order 3,1,2,0.
        half[4+3*i]=0;
        half[5+3*i]=lo[i]|0x40000000u;
        half[6+3*i]=0x4000u|(hi[i]<<16);
    }
    // The triangle lies beyond the box extent. Traversal compares the
    // returned hit distance after the node instruction completes.
    const float vertices[]{0,0,6, 4,0,6, 0,4,6, 4,4,6, 4,0,6};
    std::memcpy(triangle,vertices,sizeof(vertices));
    triangle[15]=0x02090909; // Triangle 3 selects vertices (4,0,2).
    Microsoft::WRL::ComPtr<ID3D12Resource> nodes;
    if (FAILED(CreateSeededUploadBuffer(device,data.data(),sizeof(data),nodes))) return false;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.ViewDimension=D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Format=DXGI_FORMAT_R32_TYPELESS;
    srv.Buffer={16,64,0,D3D12_BUFFER_SRV_FLAG_RAW};
    UINT rejection=0;
    for (const auto& bad:{NativeRayNode(5,0xf1989f07,0xbf800000),
                          NativeRayNode(5,0xf1989f07,0xbf8c3f70,0xbf800000),
                          NativeRayNode(5,0xf1989f07,0xbf8c3f70,0xbf8cc07f,0x010a09),
                          NativeRayNode(5,0xf1989f07,0xbf8c3f70,0xbf8cc07f,0x0a09,11),
                          NativeRayNode(5,0xf1989707)}) {
        if (const auto hr=create(bad);hr!=DXGI_ERROR_UNSUPPORTED) {
            std::fprintf(stderr,"FAIL: BVH negative shader %u hr=%08lx\n",rejection,hr);
            return false;
        }
        ++rejection;
    }
    if (const auto hr=create(NativeRayNode(5));FAILED(hr)) {
        std::fprintf(stderr,"FAIL: BVH pipeline hr=%08lx\n",hr);
        return false;
    }
    // A typed buffer, an unaligned base and a truncated final node
    // must fail before the host queue sees a dispatch.
    auto wrong=srv;
    wrong.Format=DXGI_FORMAT_R32_UINT;
    wrong.Buffer.Flags=D3D12_BUFFER_SRV_FLAG_NONE;
    for (UINT mode=0;mode<3;++mode) {
        if (mode==1) {wrong=srv; wrong.Buffer.FirstElement=4;}
        if (mode==2) {wrong=srv; --wrong.Buffer.NumElements;}
        bind(nodes.Get(),wrong);
        if (const auto hr=record();hr!=E_NOTIMPL) {
            std::fprintf(stderr,"FAIL: BVH negative binding %u hr=%08lx\n",mode,hr);
            return false;
        }
    }
    bind(nodes.Get(),srv);
    const auto run=[&](UINT pointer,Result expected,UINT op=0xf1989f07) {
        // Reuse the pipeline from the rejected bindings on the first dispatch.
        auto hr=pointer==5 ? S_OK : create(NativeRayNode(pointer,op));
        if (SUCCEEDED(hr)) hr=record();
        if (FAILED(hr)) {
            std::fprintf(stderr,"FAIL: BVH node %u create/close hr=%08lx\n",pointer,hr);
            return false;
        }
        if (!submit()) return false;
        void* mapped=nullptr;
        if (FAILED(readback->Map(0,nullptr,&mapped))) return false;
        Result actual{};
        std::memcpy(actual.data(),mapped,sizeof(actual));
        readback->Unmap(0,nullptr);
        if (actual==expected) return true;
        std::fprintf(stderr,"FAIL: BVH node %u returned %08x %08x %08x %08x\n",
                     pointer,actual[0],actual[1],actual[2],actual[3]);
        return false;
    };
    return run(5,{0x11,0x10,UINT_MAX,UINT_MAX}) && run(20,{0x23,0x21,0x22,0x20},0xf1989f01) &&
           run(24,{bits(-96),bits(-16),bits(-4),bits(-2)}) &&
           run(25,{0x7f800000,bits(1),0,0}) &&
           run(27,{bits(96),bits(16),bits(10),bits(2)});
}

// The table supplies a byte VA, whereas the hardware descriptor uses
// 256-byte units. NSA places the high pointer before the low one in
// the register file. Both forms overwrite their inputs with the result.
inline std::vector<uint8_t> NativePagedRayNode(bool wide,UINT64 pointer)
{
    constexpr UINT nop=0xbf800000;
    const UINT words[]{
        0xbe880305,0xbe890380,0xbe850380,
        0xf4080302,0xfa000000,0xf4080404,0xfa000000,0xbf8cc07f,
        0x9080880c, // s_lshr_b64 s[0:1], s[12:13], 8
        0xbe8103ff,0x80000000,0xbe8203c1,0xbe8303ff,0x890003ff,
        0x7e0002ff,UINT(pointer>>32),0x7e0202ff,UINT(pointer),
        0x7e0402ff,0x40800000,0x7e0602f2,0x7e0802f0,0x7e0a0280,
        0x7e0c0280,0x7e0e0280,0x7e1002f2,
        0x7e1202ff,0x7f800000,0x7e140309,0x7e1602f2,
        wide ? 0xf19c9f07u : 0xf1989f01u,0x00000001,
        wide ? 0x04030200u : nop,wide ? 0x08070605u : nop,wide ? 0x000b0a09u : nop,
        0xbf8c3f70,0xe0780000,0x80040000,0xbf810000
    };
    return PackNativeBufferPair(words,4,4,16);
}

// Compute the byte address from the same table as the BVH instructions.
// Two scalar loads read distinct child IDs. The global pair overwrites
// its address VGPRs and straddles both a page and a 32-bit carry.
inline std::vector<uint8_t> NativePagedLoads(bool packed=false)
{
    if (packed) {
        // A second address space is present. Rebuild a packed 256-byte
        // pointer, select byte 252 with OR and copy the matching high
        // word. The resulting DWORD pair still crosses the page edge.
        const UINT words[]{
            0xbe880305,0xbe890380,0xbe850380,
            0xf4080302,0xfa000000,0xf4080404,0xfa000000,0xbf8cc07f,
            0x8000ff0c,0xff00,0x8201800d,
            0xf4000500,0xfa0000c0,0xf4000540,0xfa0000cc,
            0xbf8cc07f,0x7e040214,0x7e060215,
            0x90868800,0x7e080206,0x7e0a0207,0xd6ff0004,0x00020888,
            0x380008ff,0xfc,0x7e020305,0xdc348000,0x007d0000,
            0xbf8c3f70,0xe0780000,0x80040000,0xbf810000,
            0xbf810000,1,0x12345678,0xbf810000
        };
        return PackNativeBufferPair(words,4,4,16);
    }
    const UINT words[]{
        0xbe880305,0xbe890380,0xbe850380,
        0xf4080302,0xfa000000,0xf4080404,0xfa000000,0xbf8cc07f,
        0x8000ff0c,0xff00,0x8201800d, // s[0:1] = s[12:13] + 0xff00
        0xf4000500,0xfa0000c0,0xf4000540,0xfa0000cc,
        0xbf8cc07f,0x7e040214,0x7e060215,
        0x7e000200,0x7e020201,0xdc3480fc,0x007d0000,
        0xbf8c3f70,0xe0780000,0x80040000,0xbf810000
    };
    return PackNativeBufferPair(words,4,4,16);
}

// Exercise the actual compiler, root packing and hardware dispatch with
// a controlled directory. The runtime would repopulate a withdrawn page
// and retire its fault ring before the test could inspect the exact slot.
inline bool CheckNativePagedReads(CommandQueueFixture& queue,ID3DBlob* root)
{
    using Microsoft::WRL::ComPtr;
    namespace cache=translated_shader_cache;
    auto* device=queue.Device();
    cache::ScopedDeviceTranslationCacheCleanup cleanup(device);
    constexpr UINT page=cache::kMemoryPageBytes,heapBase=7,tailPage=0xa0000;
    constexpr UINT64 address=UINT64{tailPage}*page-64;
    constexpr UINT sentinel=0xdecafbad,registerWord=4,faultStart=8;
    using Output=std::array<UINT,faultStart+cache::kMemoryFaultBufferDwords>;
    Output initial{sentinel,sentinel,sentinel,sentinel};
    // Two independently indexed RAW UAVs. The second view has a full
    // guard page before its data. Using copy 1 or ignoring the directory
    // offset loses children 2 and 3 on the second page.
    std::array<UINT,28> node{};
    constexpr float depths[]{3,1,2,0};
    for (UINT i=0;i<4;++i) {
        node[i]=0x10u+i;
        // Distinguish the first DWORD of the second page from the guard.
        const float box[]{0.125f,0,depths[i],2,2,depths[i]+1};
        std::memcpy(node.data()+4+6*i,box,sizeof(box));
    }
    std::vector<uint8_t> seed(3*page+sizeof(initial));
    std::memcpy(seed.data()+page-64,node.data(),64);
    std::memcpy(seed.data()+2*page,node.data()+16,48);
    std::memcpy(seed.data()+3*page,initial.data(),sizeof(initial));
    ComPtr<ID3D12Resource> upload,data,readback;
    if (FAILED(CreateSeededUploadBuffer(device,seed.data(),seed.size(),upload)) ||
        FAILED(CreateCommittedBuffer(device,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_COPY_DEST,
            seed.size(),data,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) ||
        FAILED(CreateCommittedBuffer(device,D3D12_HEAP_TYPE_READBACK,D3D12_RESOURCE_STATE_COPY_DEST,
            sizeof(initial),readback))) return false;
    ComPtr<ID3D12DescriptorHeap> heap;
    const D3D12_DESCRIPTOR_HEAP_DESC layout{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,heapBase+3,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
    if (FAILED(device->CreateDescriptorHeap(&layout,IID_PPV_ARGS(&heap)))) return false;
    const auto raw=[&](UINT slot,UINT start,UINT bytes) {
        auto dest=heap->GetCPUDescriptorHandleForHeapStart();
        dest.ptr+=SIZE_T{slot}*device->GetDescriptorHandleIncrementSize(layout.Type);
        D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
        view.ViewDimension=D3D12_UAV_DIMENSION_BUFFER;
        view.Format=DXGI_FORMAT_R32_TYPELESS;
        view.Buffer={start/4,bytes/4,0,0,D3D12_BUFFER_UAV_FLAG_RAW};
        device->CreateUnorderedAccessView(data.Get(),nullptr,&view,dest);
    };
    raw(heapBase+1,0,page);
    raw(heapBase+2,page,2*page);
    raw(1,3*page,16);
    std::vector<cache::PageDirectoryEntry> table(cache::kMemoryPageDirectoryPages);
    table[tailPage-1]=cache::EncodePageDirectoryEntry(1,0,true);
    const std::span<const uint8_t> rootBytes{static_cast<const uint8_t*>(root->GetBufferPointer()),
                                             root->GetBufferSize()};
    enum class Read { E6,E7,Loads,Packed };
    for (auto op:{Read::E6,Read::E7,Read::Loads,Read::Packed}) {
        const bool wide=op==Read::E7,packed=op==Read::Packed,loads=packed || op==Read::Loads;
        const char* label=packed ? "packed VA" : loads ? "SMEM/GLOBAL" : wide ? "BVH E7" : "BVH E6";
        // E7 requires bit 32 of the node pointer. Both additions must
        // carry the tail address into the next high DWORD.
        UINT64 base=loads ? UINT64{tailPage-1}*page : wide ? 0x1fff00000ull : 0x9fff00000ull;
        const UINT64 pointer=((address-base)>>3)|5;
        compute_detail::NativeComputeOutput native;
        ComputeShaderInspection inspection{};
        const auto shader=loads ? NativePagedLoads(packed) : NativePagedRayNode(wide,pointer);
        auto hr=compute_detail::PrepareNativeCompute(device,shader,rootBytes,inspection,native);
        if (SUCCEEDED(hr)) hr=compute_detail::CompileNativeCompute(native);
        if (FAILED(hr) || !native.plan) {
            std::fprintf(stderr,"FAIL: %s %s word=%zu op=%08x hr=%08lx\n",label,
                native.rejection.stage,native.rejection.word,native.rejection.op,hr);
            return false;
        }
        const auto& plan=*native.plan;
        if (!plan.memory.HasDirectory() || !plan.memory.HasFaults() || !plan.memory.IsContractComplete() ||
            !plan.memory.usesViewAddressUserData || plan.registerFaultParam==UINT_MAX) return false;
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature=native.root.Get();
        desc.CS={native.code.data(),native.code.size()};
        ComPtr<ID3D12PipelineState> pipeline;
        if (FAILED(device->CreateComputePipelineState(&desc,IID_PPV_ARGS(&pipeline)))) return false;
        cache::SpecialUserDataContext context{};
        context.memoryHeapBaseSlot=heapBase;
        context.hasMemoryHeapBase=true;
        context.context=&base;
        context.resolveViewAddress=[](void* p,uint8_t slot,UINT dword,UINT64& va) noexcept {
            if (slot || dword) return false;
            va=*static_cast<const UINT64*>(p);
            return true;
        };
        std::array<UINT,cache::kMaxUserDataDwords> args{};
        UINT count=0;
        if (!cache::FillTranslatedUserDataDwords(plan.cs,
            [](uint8_t,UINT,UINT&){return false;},
            [](uint8_t slot,UINT& index,bool& sampler){index=slot; sampler=false; return slot<2;},
            args,count,nullptr,nullptr,&context)) return false;
        for (bool missing:{false,true}) {
            table[tailPage]=missing ? cache::PageDirectoryEntry{} : cache::EncodePageDirectoryEntry(2,page,true);
            ComPtr<ID3D12Resource> directory;
            if (FAILED(CreateSeededUploadBuffer(device,table.data(),cache::kMemoryPageDirectoryBytes,directory)) ||
                FAILED(queue.BeginRecording(pipeline.Get()))) return false;
            auto* list=queue.List();
            list->CopyResource(data.Get(),upload.Get());
            auto barrier=TransitionBarrier(data.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            list->ResourceBarrier(1,&barrier);
            list->SetDescriptorHeaps(1,heap.GetAddressOf());
            list->SetComputeRootSignature(native.root.Get());
            list->SetComputeRoot32BitConstants(plan.cs.desktopUserDataParamIndex,count,args.data(),0);
            list->SetComputeRootShaderResourceView(plan.memory.slotMemoryParamIndex,directory->GetGPUVirtualAddress());
            const auto output=data->GetGPUVirtualAddress()+3*page;
            list->SetComputeRootUnorderedAccessView(plan.registerFaultParam,output+4*registerWord);
            list->SetComputeRootUnorderedAccessView(plan.memory.slotFaultsParamIndex,output+4*faultStart);
            list->Dispatch(1,1,1);
            barrier=TransitionBarrier(data.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);
            list->ResourceBarrier(1,&barrier);
            list->CopyBufferRegion(readback.Get(),0,data.Get(),3*page,sizeof(initial));
            barrier=TransitionBarrier(data.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COPY_DEST);
            list->ResourceBarrier(1,&barrier);
            if (FAILED(queue.SubmitAndWait())) return false;
            Output expected{0x13,0x11,0x12,0x10},actual{};
            if (loads) expected={node[15],node[16],node[0],node[3]};
            if (missing) {
                expected=initial;
                expected[registerWord]=loads ? 0xf6000000u|UINT((address+60)&0xffffffu) :
                                               0xf7000000u|(UINT(pointer)&0xffffffu);
                expected[faultStart+1+tailPage%(cache::kMemoryFaultBufferDwords-1)]=tailPage;
            }
            if (FAILED(ReadbackBufferBytes(readback.Get(),0,actual.data(),sizeof(actual)))) return false;
            for (size_t i=0;i<actual.size();++i) if (actual[i]!=expected[i]) {
                std::fprintf(stderr,"FAIL: %s missing=%d word=%zu expected=%08x actual=%08x\n",
                             label,int(missing),i,expected[i],actual[i]);
                return false;
            }
        }
    }
    return true;
}

// Assemble a RAW descriptor from s4:s5, then read it through both
// SMEM and a byte-indexed VMEM load before writing the two canaries.
inline std::vector<uint8_t> NativeComputeRootSrv(UINT stride=1, UINT control=0x11014facu)
{
    const UINT words[]{
        0xbe8303ff,control,0xbe8203c1,0xbe800304,0x8801ff05,0x00010000,
        0xbe870380,0xf4080403,0xfa000000,0xf4200200,0xfa00000c,0xbf8cc07f,
        0x7e000208,0x7e020284,0xe0301000,0x80000101,0xbf8c3f70,
        0xe0740000,0x80040000,0xbf810000
    };
    return PackNativeBufferPair(words,stride,4,11,true);
}

// The PSV typed SRV has no format in the instruction. BUFFER_LOAD_DWORD
// reads the second element as raw bits. The index is stored alongside it.
inline std::vector<uint8_t> NativeRawBufferRead(UINT stride=4, UINT load=0xe0302000u)
{
    const UINT words[]{
        0xbe880305,0xbe890380,0xbe850380,
        0xf4080302,0xfa000000,0xf4080404,0xfa000000,0xbf8cc07f,
        0x7e020281,load,0x80030001,0xbf8c3f70,
        0xe0740000,0x80040000,0xbf810000
    };
    return PackNativeBufferPair(words,stride,3,10);
}

// Read the prefix at element one before the full vector at zero.
// Return the last prefix component and the first full-width component.
inline std::vector<uint8_t> NativePrefixFloatRead(bool wide=false)
{
    const UINT words[]{
        0xbe880305,0xbe890380,0xbe850380,
        0xf4080302,0xfa000000,0xf4080404,0xfa000000,0xbf8cc07f,
        0x7e060281,wide ? 0xe0042000u : 0xe0002000u,0x80030003,
        wide ? 0xe00c0000u : 0xe0040000u,wide ? 0x80030200u : 0x80030100u,0xbf8c3f70,
        0xe0740000,wide ? 0x80040100u : 0x80040000u,0xbf810000
    };
    return PackNativeBufferPair(words,4,3,10);
}

// Only an empty EXEC skips the definitions of X and W. The indexed
// store after the join keeps EXEC, so both are available on every
// writing lane. W is checked even though R32_UINT consumes only X.
inline std::vector<uint8_t> NativeMaskedTypedStore(bool missingW=false)
{
    const UINT words[]{
        0xbe880305,0xbe890380,0xbe850380,
        0xf4080302,0xfa000000,0xf4080404,0xfa000000,0xbf8cc07f,
        0xe0000000,0x80030300,0x7e0a0281,0x7e0c0282,0xbf8c3f70,
        0x7da40080,0xbf880002,0x7e080303,missingW ? 0xbf800000u : 0x7e0e0283u,
        0xe01c2000,0x80040400,0xe0102000,0x80040605,0xbf810000
    };
    return PackNativeBufferPair(words,4,3,10,false,true);
}

// Read X and then XY from a single typed UAV. Swap Y into X and
// perturb the old X mantissa with t7, keeping both input views live.
// An earlier scalar store or atomic fixes a UINT view instead.
inline std::vector<uint8_t> NativeUavPrefixRead(UINT first=0xe0000000u)
{
    const UINT words[]{
        0xbe880305,0xbe890380,0xbe850380,
        0xf4080302,0xfa000000,0xf4080404,0xfa000000,0xbf8cc07f,
        0x7e020281,first,0x80040100,0xe0040000,0x80040200,
        0xe0000000,0x80030400,0xbf8c3f70,0x7e000303,
        0x360808ff,0xffff,0x4a020304,0xe0140000,0x80040000,0xbf810000
    };
    return PackNativeBufferPair(words,4,3,10,false,true);
}

// u6 is a scalar float UAV. Load its X, then present four halves per
// store. The second packed word is still required even for a scalar view.
inline std::vector<uint8_t> NativeD16StorePrefix(bool missingHigh=false)
{
    const UINT words[]{
        0xbe880305,0xbe890380,0xbe850380,
        0xf4080302,0xfa000000,0xf4080404,0xfa000000,0xbf8cc07f,
        0xe2000000,0x80040400,0xe0000000,missingHigh ? 0x80030600u : 0x80030500u,0xbf8c3f70,
        0x7e0802ff,0x38003c00,0xe21c0000,0x80040400,
        0x7e000281,0x7e0802ff,0x3c003800,0xe21c2000,0x80040400,0xbf810000
    };
    return PackNativeBufferPair(words,4,3,10,false,true);
}

// A dynamic SRV in s[20:23] supplies its extent through the third
// DWORD. V_CNDMASK chooses that numeric word, never a guest VA.
inline std::vector<uint8_t> DirectBufferCount(UINT word=22, UINT wait=0xbf8cc07f)
{
    return TwoTableProgram({
        0xf4200606,0xfa000000,0xbe880307,0x8f148506,0xf4080504,0x28000000,wait,
        0x7e000218,0x7d840100,0xd5010001,128u|(word<<9)|(106u<<18),
        0xe0740000,0x80040000
    },9,1,0,0,5);
}

// Address fields are consumed separately. AND overwrites the high
// descriptor word before the low one participates in the 64-bit shift.
inline std::vector<uint8_t> DirectBufferAddress(UINT mask=0xffffu, UINT wait=0xbf8cc07f)
{
    return TwoTableProgram({
        0xf4200606,0xfa000000,0xbe880307,0x8f148506,0xf4080504,0x28000000,wait,
        0x8715ff15,mask,0x90948814,0x7e000214,0x4a000018,0x7e020215,
        0xe0740000,0x80040000
    },9,1,0,0,5);
}

// S_CSELECT consumes the complete descriptor DWORD, then V_MOV reads
// it again. Only the third DWORD has numeric meaning on a RAW SRV.
inline std::vector<uint8_t> NativeBufferCount(UINT stride, UINT src=14, UINT wait=0xbf8cc07f)
{
    const UINT words[]{
        0xbe880305,0xbe890380,0xbe850380,
        0xf4080302,0xfa000000,0xf4080404,0xfa000000,wait,
        0xbf068080,0x85058000u|src,0x7e000205,0x7e02020e,
        0xe0740000,0x80040000,0xbf810000
    };
    return stride==1 ? PackNativeBufferPair(words,1,4,11) : PackNativeBufferPair(words,stride,5,12);
}

} // namespace pc_compat::test_fixtures
