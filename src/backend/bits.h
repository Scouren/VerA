#pragma once
// Words that a digital design builds bit by bit, as operations on whole words, and small functions as tables.
#include "vams/backend/llvm_c.h"

namespace vams::be {

// A loop over the bits of a word (`y[i] = a == i;`, `o[i] = d[i] ^ s[i + 6] ^ s[i + 25];`, `if (hit && a == i) q[i] = ~d[i];`, `if (!found && r[i]) n = i;`)
// reaches LLVM as a test, a selection and an `or` for each bit, and LLVM leaves it so. This finds what the bits of such a word have in common:
//   * bits of one word at one distance are a shift and a mask, in the other direction after a bitreverse; many of them for one bit are its parity;
//   * comparisons of one value with constants are one comparison of vectors, whose mask is the word;
//   * bits of one byte that each stand for a pattern (a CRC) are a table of 256 rows;
//   * a choice by the first or the last bit that is set is a count of zeros.
// What is long and hangs on at most nine bits (an arbiter, the next state of a machine) becomes a table (bit_tables.cpp).
// A word is rewritten only where that takes fewer instructions. For code after LLVM's first passes (simplifycfg, sroa, early-cse, instcombine,
// simplifycfg), without unreachable blocks. Returns how many instructions that saved, by its own reckoning.
unsigned foldBits(LLVMModuleRef mod);
unsigned foldTables(LLVMModuleRef mod, LLVMBuilderRef builder);

// Whether `mod`, as generated, has a kernel of a digital design with enough of such steps that the first passes are worth running for it.
bool hasBits(LLVMModuleRef mod);

}  // namespace vams::be
