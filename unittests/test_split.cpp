// A function cut into parts (src/backend/llvm_split.cpp) does what it did, and the parts are not much longer than what was cut.
#include <dlfcn.h>
#include <unistd.h>

#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <vector>

#include "../src/backend/llvm_unit.h"
#include "helpers.h"

using namespace vams;
namespace fs = std::filesystem;

namespace {
constexpr unsigned kCells = 400, kBlocks = 40, kSteps = 64;  // (of four instructions: a block is two parts)

// void kernel(uint64_t* cells): as the kernel of a design, the addresses of all it knows in its first block, between its
// variables; then blocks that read, compute and write.
LLVMValueRef kernel(be::Unit& x) {
  LLVMValueRef fn = LLVMAddFunction(x.mod, "kernel", LLVMFunctionType(x.voidTy, &x.ptr, 1, 0));
  LLVMPositionBuilderAtEnd(x.b, LLVMAppendBasicBlockInContext(x.c, fn, ""));
  std::vector<LLVMValueRef> cells;
  for (unsigned k = 0; k < kCells; ++k) {
    if (k % 40 == 0) LLVMBuildAlloca(x.b, x.i64, "");
    LLVMValueRef at = x.ci64(k);
    cells.push_back(LLVMBuildGEP2(x.b, x.i64, LLVMGetParam(fn, 0), &at, 1, ""));
  }
  LLVMValueRef sum = x.ci64(1);
  uint32_t seed = 1;
  auto any = [&] {
    seed = seed * 1664525u + 1013904223u;
    return cells[(seed >> 8) % kCells];
  };
  for (unsigned n = 0; n < kBlocks; ++n) {
    LLVMBasicBlockRef next = LLVMAppendBasicBlockInContext(x.c, fn, "");
    LLVMBuildBr(x.b, next);
    LLVMPositionBuilderAtEnd(x.b, next);
    for (unsigned k = 0; k < kSteps; ++k) {
      sum = LLVMBuildMul(x.b, LLVMBuildXor(x.b, sum, LLVMBuildLoad2(x.b, x.i64, any(), ""), ""), x.ci64(2 * k + 3), "");
      LLVMBuildStore(x.b, sum, any());
    }
  }
  LLVMBuildRetVoid(x.b);
  return fn;
}
}  // namespace

TEST(a_function_cut_into_parts_does_the_same_and_computes_addresses_where_it_needs_them) {
  const fs::path dir = fs::temp_directory_path() / ("vera-ut-split-" + std::to_string(getpid()));
  fs::create_directories(dir);
  CodegenOptions options;
  auto target = resolveTarget(options);
  if (!target) return ut::fail(__FILE__, __LINE__, target.error());
  std::vector<uint64_t> first;
  for (bool cut : {false, true}) {
    be::Unit x(options, *target);
    LLVMValueRef fn = kernel(x);
    const size_t before = be::instructionCount(fn);
    std::string error;
    LLVMTargetMachineRef tm = be::targetMachine(*target, LLVMCodeGenLevelDefault, error);
    LLVMTargetDataRef layout = LLVMCreateTargetDataLayout(tm);
    if (cut) {
      CHECK(be::splitLargeFunctions(x, layout) >= kBlocks);
      CHECK_EQ(be::invalidity(x.mod, "the parts"), std::string());
      // What is left calls parts: a few instructions for each, beside the addresses in its first block.
      const size_t left = be::instructionCount(fn) - kCells;
      if (left > 12 * x.parts.size())
        ut::fail(__FILE__, __LINE__, std::format("{} instructions for {} parts", left, x.parts.size()));
      size_t all = 0;
      for (LLVMValueRef f : x.parts) all += be::instructionCount(f);
      if (all > 2 * before) ut::fail(__FILE__, __LINE__, std::format("{} instructions became {}", before, all));
    }
    LLVMDisposeTargetData(layout);
    LLVMDisposeTargetMachine(tm);
    const std::string object = be::compileModuleObject(x.mod, *target, 1, error);
    CHECK_EQ(error, std::string());
    const std::string o = (dir / std::format("s{}.o", cut)).string(), so = (dir / std::format("s{}.so", cut)).string();
    std::ofstream(o, std::ios::binary) << object;
    CHECK_EQ(std::system(std::format("cc -shared -o '{}' '{}'", so, o).c_str()), 0);
    void* handle = dlopen(so.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) return ut::fail(__FILE__, __LINE__, "the object does not load");
    std::vector<uint64_t> cells(kCells);
    for (unsigned k = 0; k < kCells; ++k) cells[k] = k * 0x9E3779B97F4A7C15ull;
    reinterpret_cast<void (*)(uint64_t*)>(dlsym(handle, "kernel"))(cells.data());
    if (cut)
      CHECK(cells == first);
    else
      first = std::move(cells);
  }
  std::error_code ignored;
  fs::remove_all(dir, ignored);
}
