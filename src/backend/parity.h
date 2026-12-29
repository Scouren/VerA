#pragma once
// The exclusive or of many bits of one word, as one count of bits.
#include "vams/backend/llvm_c.h"

namespace vams::be {

// `x[3] ^ x[5] ^ x[9] ^ ...` (a check bit of a code, a CRC written out, a loop over the bits of a word) reaches the machine as a test, a
// flag and an exclusive or for each bit; LLVM does not see that it is the parity of `x & mask`. Rewrites every such tree of `mod`, which
// must not have unreachable blocks. Linear in the size of the module.
void foldParity(LLVMModuleRef mod);

// Whether so much of `mod`, as generated, is exclusive ors of flags that it pays to rewrite them before LLVM's vectorisers tear the tests
// of a word apart: that takes a few passes of its own first.
bool hasParity(LLVMModuleRef mod);

}  // namespace vams::be
