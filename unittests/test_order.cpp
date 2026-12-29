// The order of a compact kernel's instructions (src/backend/order.cpp): random functions with branches,
// loops, phis, stores, and things that must not run where they did not run before, compiled as they are and
// in the new order, and compared bit for bit.
#include <dlfcn.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "../src/backend/llvm_unit.h"
#include "../src/backend/order.h"
#include "helpers.h"

using namespace vams;
namespace fs = std::filesystem;

namespace {
constexpr unsigned kSure = 8, kCells = 24,
                   kWritten = 6;  // cells of A that every call reads; all of them; cells of V and W

// double f(A, V, W, N, flags): A is only read, V and W are written, N and A's later cells can be read only if
// flags says so (bit 0). Bits of flags are the divisor of an integer division behind a test, too.
class Program {
 public:
  Program(be::Unit& x, uint32_t seed) : x(x), b(x.b), rng(seed) {
    std::array<LLVMTypeRef, 5> params{x.ptr, x.ptr, x.ptr, x.ptr, x.i64};
    fn = LLVMAddFunction(x.mod, std::format("f{}", seed).c_str(), LLVMFunctionType(x.f64, params.data(), 5, 0));
    for (unsigned i = 1; i <= 4; ++i) x.attr(fn, i, "noalias");
    x.attr(fn, 1, "readonly"), x.attr(fn, 4, "readonly");
    x.attr(fn, be::kWholeFunction, "");
    LLVMPositionBuilderAtEnd(b, block());
    values.push_back(LLVMConstReal(x.f64, 0.5));
    for (unsigned k = 0; k < kSure; ++k) values.push_back(load(0, k));
    readable = condition(LLVMBuildAnd(b, LLVMGetParam(fn, 4), x.ci64(1), ""));
    statements(3, 14);
    LLVMValueRef sum = values[1];
    for (size_t k = 2; k < values.size(); k += 3) sum = LLVMBuildFAdd(b, sum, values[k], "");
    LLVMBuildRet(b, sum);
  }

 private:
  uint32_t below(uint32_t n) { return static_cast<uint32_t>(rng() % n); }
  LLVMBasicBlockRef block() { return LLVMAppendBasicBlockInContext(x.c, fn, ""); }
  LLVMValueRef any() {
    return values[values.size() - 1 -
                  below(static_cast<uint32_t>(std::min<size_t>(values.size(), below(4) ? 12 : 200)))];
  }
  LLVMValueRef cell(unsigned array, unsigned k) {
    LLVMValueRef at = x.ci64(8 * k);
    return k == 0 ? LLVMGetParam(fn, array) : LLVMBuildGEP2(b, x.i8, LLVMGetParam(fn, array), &at, 1, "");
  }
  LLVMValueRef load(unsigned array, unsigned k) {
    LLVMValueRef v = LLVMBuildLoad2(b, x.f64, cell(array, k), "");
    LLVMSetAlignment(v, 8);
    return v;
  }
  LLVMValueRef condition(LLVMValueRef bits) { return LLVMBuildICmp(b, LLVMIntNE, bits, x.ci64(0), ""); }
  LLVMValueRef intrinsic(const char* name, LLVMValueRef a) {
    LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID(name, std::strlen(name)), &x.f64, 1);
    return LLVMBuildCall2(b, LLVMFunctionType(x.f64, &x.f64, 1, 0), f, &a, 1, "");
  }
  // if (c) { then(); }, and what it computed last or `other` after it.
  template <class F>
  void when(LLVMValueRef c, const F& then) {
    LLVMBasicBlockRef from = LLVMGetInsertBlock(b), in = block(), out = block();
    LLVMValueRef other = any(), br = LLVMBuildCondBr(b, c, in, out);
    if (below(3) == 0) x.weigh(br, below(2) != 0);
    LLVMPositionBuilderAtEnd(b, in);
    const size_t outer = values.size();
    LLVMValueRef got = then();
    std::array<LLVMBasicBlockRef, 2> blocks{from, LLVMGetInsertBlock(b)};
    LLVMBuildBr(b, out);
    values.resize(outer);
    LLVMPositionBuilderAtEnd(b, out);
    LLVMValueRef phi = LLVMBuildPhi(b, x.f64, "");
    std::array<LLVMValueRef, 2> v{other, got};
    LLVMAddIncoming(phi, v.data(), blocks.data(), 2);
    values.push_back(phi);
  }
  void statements(int depth, unsigned n) {
    for (unsigned k = 0; k < n; ++k) {
      switch (below(depth > 0 ? 16 : 10)) {
        case 0:
        case 1: values.push_back(LLVMBuildFAdd(b, any(), any(), "")); break;
        case 2: values.push_back(LLVMBuildFSub(b, any(), any(), "")); break;
        case 3:
        case 4: values.push_back(LLVMBuildFMul(b, any(), any(), "")); break;
        case 5: values.push_back(LLVMBuildFDiv(b, any(), any(), "")); break;
        case 6: values.push_back(intrinsic(below(2) ? "llvm.sqrt" : "llvm.fabs", any())); break;
        case 7: values.push_back(load(0, below(kSure))); break;
        case 8: values.push_back(load(1 + below(2), below(kWritten))); break;
        case 9: LLVMSetAlignment(LLVMBuildStore(b, any(), cell(1 + below(2), below(kWritten))), 8); break;
        case 10:
        case 11:
        case 12:
          when(LLVMBuildFCmp(b, LLVMRealOLT, any(), any(), ""), [&] {
            statements(depth - 1, 2 + below(8));
            return any();
          });
          break;
        case 13:  // memory that may not be there
          when(readable, [&] {
            values.push_back(load(0, kSure + below(kCells - kSure))), values.push_back(load(3, 0));
            statements(depth - 1, below(4));
            return LLVMBuildFAdd(b, load(3, 0), any(), "");
          });
          break;
        case 14: {  // a division that traps
          LLVMValueRef d = LLVMBuildLShr(b, LLVMGetParam(fn, 4), x.ci64(1), "");
          when(condition(d), [&] {
            return LLVMBuildFAdd(b, LLVMBuildUIToFP(b, LLVMBuildUDiv(b, x.ci64(1000), d, ""), x.f64, ""), any(), "");
          });
          break;
        }
        default: {  // three turns of a loop that also stores
          LLVMBasicBlockRef from = LLVMGetInsertBlock(b), header = block(), out = block(), body = header;
          LLVMValueRef first = any();
          LLVMBuildBr(b, body);
          LLVMPositionBuilderAtEnd(b, body);
          LLVMValueRef n0 = LLVMBuildPhi(b, x.i64, ""), v0 = LLVMBuildPhi(b, x.f64, "");
          values.push_back(v0);
          LLVMSetAlignment(LLVMBuildStore(b, any(), cell(1, below(kWritten))), 8);
          statements(depth - 1, below(8));
          body = LLVMGetInsertBlock(b);
          LLVMValueRef v1 = LLVMBuildFMul(b, LLVMBuildFAdd(b, v0, load(2, below(kWritten)), ""),
                                          LLVMConstReal(x.f64, 0.375), ""),
                       n1 = LLVMBuildAdd(b, n0, x.ci64(1), "");
          LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, n1, x.ci64(3), ""), header, out);
          std::array<LLVMBasicBlockRef, 2> in{from, body};
          std::array<LLVMValueRef, 2> ns{x.ci64(0), n1}, vs{first, v1};
          LLVMAddIncoming(n0, ns.data(), in.data(), 2), LLVMAddIncoming(v0, vs.data(), in.data(), 2);
          LLVMPositionBuilderAtEnd(b, out);
          values.push_back(v1);
        }
      }
    }
  }
  be::Unit& x;
  LLVMBuilderRef b;
  std::mt19937 rng;
  LLVMValueRef fn = nullptr, readable = nullptr;
  std::vector<LLVMValueRef> values;
};

uint64_t bitsOf(double v) {
  uint64_t u;
  std::memcpy(&u, &v, 8);
  return v != v ? 1 : u;
}
}  // namespace

TEST(a_new_order_computes_the_same) {
  constexpr uint32_t kPrograms = 120;
  const fs::path dir = fs::temp_directory_path() / ("vamsc-ut-order-" + std::to_string(getpid()));
  fs::create_directories(dir);
  CodegenOptions options;
  auto target = resolveTarget(options);
  if (!target) return ut::fail(__FILE__, __LINE__, target.error());
  struct Way {
    bool on;
    int live, reload;
  };
  using Fn = double (*)(const double*, double*, double*, const double*, uint64_t);
  std::vector<std::vector<Fn>> built;
  be::OrderStats moved;
  for (const Way& w : {Way{false, 0, 0}, Way{true, 0, 0}, Way{true, 3, 5}, Way{true, 1000, 1}}) {
    be::Unit x(options, *target);
    for (uint32_t s = 0; s < kPrograms; ++s) Program(x, s);
    be::initLlvm();
    LLVMTargetRef triple = nullptr;
    char* message = nullptr;
    if (LLVMGetTargetFromTriple(target->triple.c_str(), &triple, &message))
      return ut::fail(__FILE__, __LINE__, "no target");
    LLVMTargetMachineRef tm = LLVMCreateTargetMachine(triple, target->triple.c_str(), target->cpu.c_str(), "",
                                                      LLVMCodeGenLevelDefault, LLVMRelocPIC, LLVMCodeModelDefault);
    LLVMTargetDataRef layout = LLVMCreateTargetDataLayout(tm);
    LLVMSetModuleDataLayout(x.mod, layout);
    LLVMDisposeTargetData(layout);
    LLVMDisposeTargetMachine(tm);
    be::OrderOptions o;
    o.on = w.on, o.live = w.live, o.reload = w.reload, o.check = true;
    std::string error = be::orderModule(x.mod, *target, o, &moved);
    if (!error.empty()) return ut::fail(__FILE__, __LINE__, error);
    const std::string object = be::compileModuleObject(x.mod, *target, 0, error);
    if (!error.empty()) return ut::fail(__FILE__, __LINE__, error);
    const std::string base = (dir / std::to_string(built.size())).string();
    std::ofstream(base + ".o", std::ios::binary) << object;
    CHECK_EQ(std::system(("cc -shared -o " + base + ".so " + base + ".o").c_str()), 0);
    void* lib = dlopen((base + ".so").c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!lib) return ut::fail(__FILE__, __LINE__, dlerror());
    built.emplace_back();
    for (uint32_t s = 0; s < kPrograms; ++s)
      built.back().push_back(reinterpret_cast<Fn>(dlsym(lib, std::format("f{}", s).c_str())));
  }
  CHECK(moved.up > 500 && moved.down > 500 && moved.reloads > 1000);
  // The cells of A that a call may not read are on a page that cannot be read.
  const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  char* pages = static_cast<char*>(mmap(nullptr, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  double* edge = reinterpret_cast<double*>(pages + page) - kSure;
  mprotect(pages + page, page, PROT_NONE);
  std::mt19937 rng(7);
  std::uniform_real_distribution<double> real(-2, 2);
  size_t differ = 0;
  for (uint32_t s = 0; s < kPrograms; ++s)
    for (uint32_t run = 0; run < 24; ++run) {
      std::array<double, kCells> a;
      std::array<double, kWritten> v0, w0;
      for (double& d : a) d = real(rng);
      for (double& d : v0) d = real(rng);
      for (double& d : w0) d = real(rng);
      const uint64_t flags = run % 4;
      std::copy_n(a.begin(), kSure, edge);
      std::vector<uint64_t> want;
      for (const auto& fns : built) {
        std::array<double, kWritten> v = v0, w = w0;
        const double r = flags & 1 ? fns[s](a.data(), v.data(), w.data(), a.data() + 3, flags)
                                   : fns[s](edge, v.data(), w.data(), nullptr, flags);
        std::vector<uint64_t> got{bitsOf(r)};
        for (double d : v) got.push_back(bitsOf(d));
        for (double d : w) got.push_back(bitsOf(d));
        if (want.empty()) want = got;
        differ += want != got;
      }
    }
  CHECK_EQ(differ, size_t(0));
  munmap(pages, 2 * page);
  fs::remove_all(dir);
}

TEST(the_order_is_an_option_and_part_of_the_cache_key) {
  auto c = compileText("module m; endmodule\n", {"--no-order"});
  CHECK(!c->options.codegen.order);
  CHECK(be::OrderOptions{.on = false}.text() != be::OrderOptions{}.text());
  CHECK(be::OrderOptions{.reload = 7}.text() != be::OrderOptions{}.text());
}
