// LLVM before 23 miscompiles a masked merge of bits for AVX-512 (src/backend/llvm_compile.cpp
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
  uint64_t c;     // the bits taken from b
  bool xorForm;   // ((a ^ b) & C) ^ a, else (a & ~C) | (b & C)
  bool throughB;  // what a lane outside the mask keeps: b, else a
  unsigned arm;   // the select's arm with the merge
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
    for (size_t k = 0; k < cases.size(); ++k) {  // void m<k>(a, b, mask, out)
      const Case& t = cases[k];
      LLVMTypeRef e = LLVMIntTypeInContext(x.c, t.bits), v = LLVMVectorType(e, t.lanes);
      std::array<LLVMTypeRef, 4> params{x.ptr, x.ptr, x.ptr, x.ptr};
      LLVMValueRef fn =
          LLVMAddFunction(x.mod, std::format("m{}", k).c_str(), LLVMFunctionType(x.voidTy, params.data(), 4, 0));
      LLVMPositionBuilderAtEnd(b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
      auto splat = [&](uint64_t s) {
        std::vector<LLVMValueRef> all(t.lanes, LLVMConstInt(e, s, 0));
        return LLVMConstVector(all.data(), t.lanes);
      };
      auto in = [&](unsigned i) {
        LLVMValueRef l = LLVMBuildLoad2(b, v, LLVMGetParam(fn, i), "");
        LLVMSetAlignment(l, 1);
        return LLVMBuildAdd(b, l, splat(i + 1), "");  // in a register, not a memory operand
      };
      LLVMValueRef p = in(0), q = in(1), m = LLVMBuildICmp(b, LLVMIntSLT, in(2), LLVMConstNull(v), "");
      LLVMValueRef merged =
          t.xorForm ? LLVMBuildXor(b, LLVMBuildAnd(b, LLVMBuildXor(b, p, q, ""), splat(t.c), ""), p, "")
                    : LLVMBuildOr(b, LLVMBuildAnd(b, p, splat(~t.c), ""), LLVMBuildAnd(b, q, splat(t.c), ""), "");
      LLVMValueRef keep = t.throughB ? q : p;
      LLVMSetAlignment(
          LLVMBuildStore(b, LLVMBuildSelect(b, m, t.arm == 1 ? merged : keep, t.arm == 1 ? keep : merged, ""),
                         LLVMGetParam(fn, 3)),
          1);
      LLVMBuildRetVoid(b);
    }
    std::string error;
    const std::string object = be::compileModuleObject(x.mod, *target, level, error);
    CHECK_EQ(error, std::string());
    const std::string o = (dir / std::format("m{}.o", level)).string(),
                      so = (dir / std::format("m{}.so", level)).string();
    std::ofstream(o, std::ios::binary) << object;
    CHECK_EQ(std::system(std::format("cc -shared -o '{}' '{}'", so, o).c_str()), 0);
    void* handle = dlopen(so.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) return ut::fail(__FILE__, __LINE__, "the object does not load");
    size_t wrong = 0;
    for (size_t k = 0; k < cases.size(); ++k) {
      const Case& t = cases[k];
      auto run = reinterpret_cast<void (*)(const void*, const void*, const void*, void*)>(
          dlsym(handle, std::format("m{}", k).c_str()));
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

// The merge in one module, the select in another: only the optimiser of an LTO link brings them
// together, after both were rewritten (link.cpp maskedTernlog).
TEST(a_masked_merge_made_by_the_link_is_right) {
  const fs::path dir = fs::temp_directory_path() / ("vamsc-ut-lto-merge-" + std::to_string(getpid()));
  fs::create_directories(dir);
  CodegenOptions options;
  options.emit = EmitKind::SharedLib;
  options.lto = LtoMode::All;
  auto target = resolveTarget(options);
  if (!target) return ut::fail(__FILE__, __LINE__, target.error());
  BackendServices services;
  services.lld = findLld();
  options.services = &services;
  if (services.lld.empty() || !target->avx512) return;  // no LTO here, or nothing to get wrong
  auto bitcode = [&](auto&& write) {
    be::Unit x(options, *target);
    write(x);
    be::initLlvm();
    LLVMTargetRef triple = nullptr;  // the linker wants a data layout
    char* message = nullptr;
    if (LLVMGetTargetFromTriple(target->triple.c_str(), &triple, &message)) return std::string();
    LLVMTargetMachineRef tm = LLVMCreateTargetMachine(triple, target->triple.c_str(), target->cpu.c_str(), "",
                                                      LLVMCodeGenLevelDefault, LLVMRelocPIC, LLVMCodeModelDefault);
    LLVMTargetDataRef layout = LLVMCreateTargetDataLayout(tm);
    LLVMSetModuleDataLayout(x.mod, layout);
    LLVMDisposeTargetData(layout);
    LLVMDisposeTargetMachine(tm);
    for (LLVMValueRef f = LLVMGetFirstFunction(x.mod); f; f = LLVMGetNextFunction(f))
      x.attr(f, "target-cpu", target->cpu);
    LLVMPassBuilderOptionsRef o = LLVMCreatePassBuilderOptions();
    LLVMErrorRef e = LLVMRunPasses(x.mod, "thinlto-pre-link<O2>,embed-bitcode<thinlto;emit-summary>", nullptr, o);
    LLVMDisposePassBuilderOptions(o);
    if (e) {
      ut::fail(__FILE__, __LINE__, LLVMGetErrorMessage(e));
      return std::string();
    }
    size_t n = 0;
    const char* bytes = LLVMGetAsString(LLVMGetInitializer(LLVMGetNamedGlobal(x.mod, "llvm.embedded.object")), &n);
    return std::string(bytes, n);
  };
  auto types = [](be::Unit& x) {
    return LLVMVectorType(x.i64, 8);
  };
  auto splat = [](be::Unit& x, uint64_t v) {
    std::vector<LLVMValueRef> all(8, x.ci64(v));
    return LLVMConstVector(all.data(), 8);
  };
  constexpr uint64_t kSign = uint64_t(1) << 63;
  auto mergeType = [&](be::Unit& x) {
    std::array<LLVMTypeRef, 2> p{types(x), types(x)};
    return LLVMFunctionType(types(x), p.data(), 2, 0);
  };
  const std::string merge = bitcode([&](be::Unit& x) {
    LLVMValueRef f = LLVMAddFunction(x.mod, "ut_merge", mergeType(x));
    LLVMPositionBuilderAtEnd(x.b, LLVMAppendBasicBlockInContext(x.c, f, "entry"));
    LLVMBuildRet(x.b, LLVMBuildOr(x.b, LLVMBuildAnd(x.b, LLVMGetParam(f, 0), splat(x, ~kSign), ""),
                                  LLVMBuildAnd(x.b, LLVMGetParam(f, 1), splat(x, kSign), ""), ""));
  });
  const std::string choose = bitcode([&](be::Unit& x) {
    std::array<LLVMTypeRef, 4> p{x.ptr, x.ptr, x.ptr, x.ptr};
    LLVMValueRef callee = LLVMAddFunction(x.mod, "ut_merge", mergeType(x)),
                 f = LLVMAddFunction(x.mod, "ut_choose", LLVMFunctionType(x.voidTy, p.data(), 4, 0));
    LLVMPositionBuilderAtEnd(x.b, LLVMAppendBasicBlockInContext(x.c, f, "entry"));
    auto in = [&](unsigned i) {
      LLVMValueRef v = LLVMBuildLoad2(x.b, types(x), LLVMGetParam(f, i), "");
      LLVMSetAlignment(v, 1);
      return LLVMBuildAdd(x.b, v, splat(x, i + 1), "");
    };
    std::array<LLVMValueRef, 2> a{in(0), in(1)};
    LLVMValueRef m = LLVMBuildICmp(x.b, LLVMIntSLT, in(2), LLVMConstNull(types(x)), "");
    LLVMValueRef r = LLVMBuildCall2(x.b, mergeType(x), callee, a.data(), 2, "");
    LLVMSetAlignment(LLVMBuildStore(x.b, LLVMBuildSelect(x.b, m, r, a[1], ""), LLVMGetParam(f, 3)), 1);
    LLVMBuildRetVoid(x.b);
  });
  if (merge.empty() || choose.empty()) return;
  const std::string so = (dir / "m.so").string();
  const std::vector<std::string> objects{merge, choose};
  auto linked = linkOutput(EmitKind::SharedLib, objects, so, options, *target);
  if (!linked) return ut::fail(__FILE__, __LINE__, linked.error());
  void* handle = dlopen(so.c_str(), RTLD_NOW | RTLD_LOCAL);
  auto run = handle
                 ? reinterpret_cast<void (*)(const void*, const void*, const void*, void*)>(dlsym(handle, "ut_choose"))
                 : nullptr;
  if (!run) return ut::fail(__FILE__, __LINE__, "the library does not load");
  uint64_t a[8], b[8], m[8], out[8];
  size_t wrong = 0;
  for (uint64_t i = 0; i < 8; ++i)
    a[i] = 0x9111111111111100u * (i + 1), b[i] = 0xa222222222222211u * (i + 3), m[i] = i % 2 ? ~uint64_t(9) : 1;
  run(a, b, m, out);
  for (unsigned i = 0; i < 8; ++i) {
    const uint64_t p = a[i] + 1, q = b[i] + 2, on = (m[i] + 3) >> 63;
    wrong += out[i] != (on ? (p & ~kSign) | (q & kSign) : q);
  }
  CHECK_EQ(wrong, size_t(0));
  std::error_code ignored;
  fs::remove_all(dir, ignored);
}
