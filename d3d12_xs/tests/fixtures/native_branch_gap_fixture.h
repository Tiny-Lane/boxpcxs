#pragma once

#include "native_compute_fixture.h"

namespace pc_compat::test_fixtures {

template<class Reject, class CheckPair>
bool CheckNativeBranchGap(const Reject& reject, const CheckPair& checkPair, UINT canary)
{
    // Kind 0 (0xbf80) is the existing NOP fallthrough; kind 1 with a
    // nonzero immediate, kind 3 and kind 11 have no branch operand
    // record in this repository and must stay rejected.
    const auto program=[](UINT word) {
        return TwoTableProgram({
            0xf4200606,0xfa000000,0xbf8cc07f,0xbe990380,word,
            0x7e000218,0x7e020219,0xe0740000,0x80040000
        });
    };
    return checkPair(program(0xbf800000),canary,0u) &&
           reject(program(0xbf810001)) &&
           reject(program(0xbf830001)) &&
           reject(program(0xbf8b0001));
}

} // namespace pc_compat::test_fixtures
