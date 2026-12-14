#pragma once

#include "native_compute_fixture.h"

namespace pc_compat::test_fixtures {

// The SRV starts with 0xa1100000, a negative normal between -1 and 0.
// The second operand comes from the root constant: 0.5 - 20 = -19.5.
// Both instructions replace their source. VOP3 applies ABS, then NEG,
// then floor, then OMOD; moving the scale before rounding gives 39.
inline std::vector<uint8_t> NativeVectorFloor(uint32_t fields)
{
    return TwoTableProgram({
        0xf4200506,0xfa000000,0xbf8cc07f,
        0x7e000214,0x7e004900,             // v0 = floor(asfloat(s20))
        0x7e020c06,0x080202f0,             // v1 = 0.5 - float(s6)
        0xd5a40101,fields,                 // v1 = 2 * floor(+/-abs(v1))
        0xe0740000,0x80040000
    });
}

template<class Create, class CheckPair>
bool CheckNativeVectorRound(const Create& create, const CheckPair& checkPair)
{
    // A unary form must not consume a second operand or an undefined VGPR.
    return create(NativeVectorFloor(0x08000301))==DXGI_ERROR_UNSUPPORTED &&
           create(NativeVectorFloor(0x08000107))==DXGI_ERROR_UNSUPPORTED &&
           checkPair(NativeVectorFloor(0x08000101),0xbf800000u,0x42180000u) && // -1, 38
           checkPair(NativeVectorFloor(0x28000101),0xbf800000u,0xc2200000u);   // -1, -40
}

} // namespace pc_compat::test_fixtures
