// The order of a compact kernel's instructions (order.cpp): for llvm_compile.cpp and the tests.
#pragma once
#include <string>
#include <string_view>

#include "vams/backend/codegen.h"
#include "vams/backend/llvm_c.h"

namespace vams::be {

// What the schedule supposes of the processor: latencies in cycles, and how much starts in one.
struct Machine {
  int add = 4, mul = 4, fma = 4, div = 14, sqrt = 18, compare = 4, load = 6;
  int issue = 6, reals = 3;  // instructions, and those on real numbers
  int window = 85;           // how many cycles' worth of instructions it holds that have not finished
  int registers = 16;        // for real numbers
  int latency(LLVMOpcode op) const;
  int call(std::string_view name) const;
};
Machine machineOf(const TargetInfo& target);

struct OrderOptions {
  bool on = true;
  int live = 0;  // more real numbers alive than this: first what lets some die; 0: as many as there are registers
  int reload =
      40;  // a number from memory nobody writes is loaded again so many instructions after its last use; 0: never
#ifdef VAMS_CHECK_PASSES
  bool check = true;
#else
  bool check = false;  // look at the result: LLVM's verifier and our own rules
#endif
  std::string text() const;  // for the object cache's key: all that decides the order besides the module
};
struct OrderStats {
  size_t items = 0, blocks = 0, up = 0, down = 0, reloads = 0;  // what may move; moved to an earlier, a later block
};

// Every function of the module marked kWholeFunction. Returns what is wrong with the result (options.check), or nothing.
std::string orderModule(LLVMModuleRef mod, const TargetInfo& target, const OrderOptions& options,
                        OrderStats* stats = nullptr);

}  // namespace vams::be
