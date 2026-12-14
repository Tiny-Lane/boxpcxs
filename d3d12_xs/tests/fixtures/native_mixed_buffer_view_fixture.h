#pragma once

#include "native_raw_buffer_read_fixture.h"

namespace pc_compat::test_fixtures {

// One guest SRV descriptor (PSV type 3, shape 10, stride 4, hence the
// unspecialized DwordSrv placeholder) is consumed both ways: a FORMAT_X
// load reads element 1 into v0 and an unformatted BUFFER_LOAD_DWORD
// reads element 2 into v2. The UAV stores typed then raw words. The
// rawFirst form issues the two loads in the opposite order, so the
// primary entry specializes to Structured or UintSrv respectively and
// the second access must append the opposite-kind twin.
inline std::vector<uint8_t> NativeMixedBufferView(bool rawFirst=false)
{
    UINT words[20]{
        0xbe880305,0xbe890380,0xbe850380,
        0xf4080302,0xfa000000,0xf4080404,0xfa000000,0xbf8cc07f,
        0,0,0,0,0,0,
        0xbf8c3f70,0xe0700000,0x80040000,0xe0700004,0x80040200,0xbf810000
    };
    if (rawFirst) {
        words[8]=0x7e020282; words[9]=0xe0302000; words[10]=0x80030201;
        words[11]=0x7e020281; words[12]=0xe0002000; words[13]=0x80030001;
    } else {
        words[8]=0x7e020281; words[9]=0xe0002000; words[10]=0x80030001;
        words[11]=0x7e020282; words[12]=0xe0302000; words[13]=0x80030201;
    }
    return PackNativeBufferPair(words,4,3,10);
}

template<class Create, class CheckPair>
bool CheckNativeMixedBufferView(const Create& create, const CheckPair& checkPair,
                                UINT typed, UINT raw)
{
    // Creation runs translation and DXC compilation: both loads must
    // resolve, each against its own declaration (Buffer<uint> for the
    // FORMAT_X read, ByteAddressBuffer for the RAW read). The pair
    // check then requires the two stored words to be element 1 through
    // the typed view and element 2 through the RAW view, in either
    // issue order.
    return SUCCEEDED(create(NativeMixedBufferView(false))) &&
           checkPair(NativeMixedBufferView(false),typed,raw) &&
           SUCCEEDED(create(NativeMixedBufferView(true))) &&
           checkPair(NativeMixedBufferView(true),typed,raw);
}

} // namespace pc_compat::test_fixtures
