// LLVM 18 miscompiles a masked merge of bits for AVX-512 (src/backend/llvm_compile.cpp
// avoidMaskedMerge). Every variant, compiled the way modules are, run, and compared with the answer.
#include <dlfcn.h>
#include <unistd.h>

#include <cstring>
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
struct Case {
  unsigned bits, lanes;
  uint64_t c;         // the bits taken from b
  bool xorForm;       // ((a ^ b) & C) ^ a, else (a & ~C) | (b & C)
  bool throughB;      // what a lane outside the mask keeps: b, else a
  unsigned arm;       // the select's arm with the merge
};
}  // namespace

TEST(masked_merges_of_bits_are_compiled_right) {
  std::vector<Case> cases;
  for (unsigned bits : {32u, 64u})
    for (unsigned lanes : {128 / bits, 256 / bits, 512 / bits})
      for (uint64_t c : {uint64_t(1) << (bits - 1), uint64_t(0x3fe33333), uint64_t(0xff)})
        for (bool xorForm : {false, true})
          for (bool throughB : {false, true})
            for (unsigned arm : {1u, 2u}) cases.push_back({bits, lanes, c, xorForm, throughB, arm});
  const fs::path dir = fs::temp_directory_path() / ("vamsc-ut-merge-" + std::to_string(getpid()));
  fs::create_directories(dir);
  CodegenOptions options;
  auto target = resolveTarget(options);
  if (!target) return ut::fail(__FILE__, __LINE__, target.error());
  for (int level : {0, 1, 2, 3}) {
    be::Unit x(options, *target);
    LLVMBuilderRef b = x.b;
    for (size_t k = 0; k < cases.size(); ++k) {   // void m<k>(a, b, mask, out)
      const Case& t = cases[k];
      LLVMTypeRef e = LLVMIntTypeInContext(x.c, t.bits), v = LLVMVectorType(e, t.lanes);
      std::array<LLVMTypeRef, 4> params{x.ptr, x.ptr, x.ptr, x.ptr};
      LLVMValueRef fn = LLVMAddFunction(x.mod, std::format("m{}", k).c_str(), LLVMFunctionType(x.voidTy, params.data(), 4, 0));
      LLVMPositionBuilderAtEnd(b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
      auto splat = [&](uint64_t s) {
        std::vector<LLVMValueRef> all(t.lanes, LLVMConstInt(e, s, 0));
        return LLVMConstVector(all.data(), t.lanes);
      };
      auto in = [&](unsigned i) {
        LLVMValueRef l = LLVMBuildLoad2(b, v, LLVMGetParam(fn, i), "");
        LLVMSetAlignment(l, 1);
        return LLVMBuildAdd(b, l, splat(i + 1), "");   // in a register, not a memory operand
      };
      LLVMValueRef p = in(0), q = in(1), m = LLVMBuildICmp(b, LLVMIntSLT, in(2), LLVMConstNull(v), "");
      LLVMValueRef merged = t.xorForm ? LLVMBuildXor(b, LLVMBuildAnd(b, LLVMBuildXor(b, p, q, ""), splat(t.c), ""), p, "")
                                      : LLVMBuildOr(b, LLVMBuildAnd(b, p, splat(~t.c), ""), LLVMBuildAnd(b, q, splat(t.c), ""), "");
      LLVMValueRef keep = t.throughB ? q : p;
      LLVMSetAlignment(LLVMBuildStore(b, LLVMBuildSelect(b, m, t.arm == 1 ? merged : keep, t.arm == 1 ? keep : merged, ""), LLVMGetParam(fn, 3)), 1);
      LLVMBuildRetVoid(b);
    }
    std::string error;
    const std::string object = be::compileModuleObject(x.mod, *target, level, error);
    CHECK_EQ(error, std::string());
    const std::string o = (dir / std::format("m{}.o", level)).string(), so = (dir / std::format("m{}.so", level)).string();
    std::ofstream(o, std::ios::binary) << object;
    CHECK_EQ(std::system(std::format("cc -shared -o '{}' '{}'", so, o).c_str()), 0);
    void* handle = dlopen(so.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) return ut::fail(__FILE__, __LINE__, "the object does not load");
    size_t wrong = 0;
    for (size_t k = 0; k < cases.size(); ++k) {
      const Case& t = cases[k];
      auto run = reinterpret_cast<void (*)(const void*, const void*, const void*, void*)>(dlsym(handle, std::format("m{}", k).c_str()));
      unsigned char in[3][64], out[64];
      uint32_t s = 12345 + static_cast<uint32_t>(k);
      for (auto& row : in)
        for (unsigned char& c : row) c = static_cast<unsigned char>((s = s * 1664525u + 1013904223u) >> 23);
      run(in[0], in[1], in[2], out);
      bool bad = false;
      for (unsigned l = 0; l < t.lanes; ++l) {
        const unsigned bytes = t.bits / 8;
        const uint64_t all = t.bits == 64 ? ~uint64_t(0) : 0xffffffffu;
        auto lane = [&](const unsigned char* from, uint64_t add) {
          uint64_t v = 0;
          std::memcpy(&v, from + l * bytes, bytes);
          return (v + add) & all;
        };
        const uint64_t p = lane(in[0], 1), q = lane(in[1], 2), m = lane(in[2], 3), got = lane(out, 0);
        const bool on = (m >> (t.bits - 1)) != 0;
        const uint64_t merged = ((p & ~t.c) | (q & t.c)) & all;
        bad = bad || got != (on == (t.arm == 1) ? merged : t.throughB ? q : p);
      }
      wrong += bad;
    }
    if (wrong) ut::fail(__FILE__, __LINE__, std::format("-O{}: {} of {} merges are wrong", level, wrong, cases.size()));
  }
  std::error_code ignored;
  fs::remove_all(dir, ignored);
}
