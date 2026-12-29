// vamsc-gm: the math library as compiled kernels call it (src/backend/gm_ir.cpp) against the
// library the interpreter calls (src/gm/gm.cpp).
//
//   vamsc-gm [--points=N]   every function at 1 (a GPU's form), 2, 4 and 8 lanes, for every level
//                           of x86-64 this machine runs: the same bits as the native library, with
//                           and without the CPU's fused multiply-add?
//   vamsc-gm --bench        ns per call, and the C library's; [--only=NAME]
//   vamsc-gm --ir           the optimised LLVM IR (--cpu=NAME, --lanes=N)
#include <dlfcn.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "../../src/gm/gm_kernels.h"
#include "vams/backend/codegen.h"
#include "vams_gm.h"

using namespace vams;
namespace {

using Loop = void (*)(const double*, const double*, double*, size_t);
struct Fn {
  const char* name;
  int args;
  double (*one)(double);
  double (*two)(double, double);
  double (*c1)(double);
  double (*c2)(double, double);
  double lo, hi, lo2, hi2;  // --bench: the arguments' range
};
#define FN1(n, lo, hi) \
  { #n, 1, vams_gm_##n, nullptr, ::n, nullptr, lo, hi, 0, 0 }
#define FN2(n, lo, hi, lo2, hi2) \
  { #n, 2, nullptr, vams_gm_##n, nullptr, ::n, lo, hi, lo2, hi2 }
const Fn kFns[] = {FN1(exp, -20, 20),       FN1(expm1, -2, 2),        FN1(log, 1e-3, 100),       FN1(log10, 1e-3, 100),
                   FN1(log1p, -.5, 5),      FN2(pow, .1, 10, -3, 3),  FN2(fmod, -10, 10, .1, 3), FN1(sin, -10, 10),
                   FN1(cos, -10, 10),       FN1(tan, -10, 10),        FN1(asin, -1, 1),          FN1(acos, -1, 1),
                   FN1(atan, -5, 5),        FN2(atan2, -3, 3, -3, 3), FN1(sinh, -5, 5),          FN1(cosh, -5, 5),
                   FN1(tanh, -3, 3),        FN1(asinh, -10, 10),      FN1(acosh, 1, 10),         FN1(atanh, -1, 1),
                   FN2(hypot, -3, 3, -3, 3)};
#define COUNT(name, args) +1
static_assert(std::size(kFns) == 0 VAMS_GM_FUNCTIONS(COUNT));

struct Rng {
  uint64_t s = 88172645463325252ull;
  uint64_t operator()() {
    s ^= s << 13;
    s ^= s >> 7;
    s ^= s << 17;
    return s * 2685821657736338717ull;
  }
  double unit() { return double((*this)() >> 11) * 0x1p-53; }
};

// Arguments of every kind: any bit pattern, moderate numbers, numbers near 1, special ones, and what lies a few units in
// the last place from where a function changes its way (gm_kernels.h); so lanes of a vector often need different ways.
double argument(Rng& r) {
  static const double edges[] = {0x1p-1022,
                                 0x1p-900,
                                 0x1p-700,
                                 0x1p-600,
                                 0x1p-500,
                                 0x1p-400,
                                 0x1p-200,
                                 0x1p-60,
                                 0x1p-54,
                                 0x1p-53,
                                 0x1p-32,
                                 0x1p-27,
                                 0.0625,
                                 0.17,
                                 0.2,
                                 0.3,
                                 0.35,
                                 0.5,
                                 1,
                                 1.5,
                                 2,
                                 12,
                                 15,
                                 15.5,
                                 16,
                                 22,
                                 24,
                                 40,
                                 44,
                                 54,
                                 708,
                                 709.782712893384,
                                 710.4758600739439,
                                 744.4400719213812,
                                 745.1332191019411,
                                 745.14,
                                 800,
                                 0x1p30,
                                 0x1p50,
                                 0x1p52,
                                 0x1p53,
                                 0x1p54,
                                 0x1p65,
                                 0x1p100,
                                 0x1p200,
                                 0x1p500,
                                 0x1p600,
                                 0x1p900,
                                 0x1p1000,
                                 0x1p1023,
                                 0.34657359027997264,
                                 0.6931471805599453,
                                 1.5707963267948966,
                                 3.141592653589793};
  static const double special[] = {0.0,
                                   -0.0,
                                   1,
                                   -1,
                                   INFINITY,
                                   -INFINITY,
                                   NAN,
                                   0x1p-1074,
                                   -0x1p-1074,
                                   0x1p-1022,
                                   0x1.fffffffffffffp1023,
                                   -0x1.fffffffffffffp1023,
                                   0.5,
                                   -0.5,
                                   2,
                                   3,
                                   -3,
                                   0x1p52,
                                   0x1p53,
                                   -0x1.0000000000001p52,
                                   1.5,
                                   -2.5,
                                   709.9,
                                   -745.2,
                                   0x1.fffffffffffffp-1,
                                   0x1.0000000000001p0,
                                   205000.0,
                                   205001.0,
                                   0.35,
                                   0.17,
                                   40,
                                   44};
  switch (r() % 12) {
    case 5: {
      const double at = edges[r() % std::size(edges)];
      return (r() % 2 ? 1 : -1) * std::bit_cast<double>(std::bit_cast<uint64_t>(at) + r() % 9 - 4);
    }
    case 6: return std::bit_cast<double>(r() >> (12 + r() % 52)) * (r() % 2 ? 1 : -1);  // subnormal
    case 7: return double(int64_t(r() % 129) - 64) * (r() % 3 ? 1 : 0.5);
    case 8: return double(r() % (r() % 2 ? 64 : 1ull << 31)) * 1.5707963267948966;
    case 0: return std::bit_cast<double>(r());
    case 1: return special[r() % std::size(special)];
    case 2: return 1 + (r.unit() - 0.5) * 0.2;
    case 3: return std::ldexp((r.unit() - 0.5) * 2, int(r() % 80) - 50);
    case 4: return (r.unit() - 0.5) * 1500;
    default: return (r.unit() - 0.5) * 20;
  }
}

struct Library {
  void* handle = nullptr;
  std::string error;
};
Library build(const TargetInfo& t, const std::vector<unsigned>& lanes) {
  Library l;
  std::string object = compileMathTest(t, lanes, nullptr, l.error);
  if (!l.error.empty()) return l;
  namespace fs = std::filesystem;
  fs::path dir = fs::temp_directory_path() / std::format("vamsc-gm-{}", getpid());
  fs::create_directories(dir);
  std::string o = (dir / "m.o").string(), so = (dir / std::format("m{}.so", object.size())).string();
  std::ofstream(o, std::ios::binary) << object;
  if (std::system(std::format("cc -shared -o '{}' '{}' '{}/libvamsdev.a' -lm", so, o, VAMS_RUNTIME_DIR).c_str()) != 0)
    l.error = "cc failed";
  else if (!(l.handle = dlopen(so.c_str(), RTLD_NOW | RTLD_LOCAL)))
    l.error = dlerror();
  fs::remove_all(dir);
  return l;
}
Loop find(const Library& l, const char* name, unsigned lanes) {
  return reinterpret_cast<Loop>(dlsym(l.handle, std::format("gmt_{}_{}", name, lanes).c_str()));
}

bool same(double a, double b) {
  return std::bit_cast<uint64_t>(a) == std::bit_cast<uint64_t>(b);
}

}  // namespace

int main(int argc, char** argv) {
  size_t points = 200000;
  bool bench = false, ir = false;
  std::string only, cpu;
  std::vector<unsigned> lanes;
  for (int i = 1; i < argc; ++i) {
    std::string_view a = argv[i];
    if (a.starts_with("--points="))
      points = std::strtoull(argv[i] + 9, nullptr, 10);
    else if (a == "--bench")
      bench = true;
    else if (a == "--ir")
      ir = true;
    else if (a.starts_with("--only="))
      only = a.substr(7);
    else if (a.starts_with("--cpu="))
      cpu = a.substr(6);
    else if (a.starts_with("--lanes="))
      lanes.push_back(unsigned(std::atoi(argv[i] + 8)));
    else
      return std::fprintf(stderr,
                          "usage: vamsc-gm [--points=N] [--bench] [--ir] [--cpu=NAME] [--only=NAME] [--lanes=N]\n"),
             2;
  }
  CodegenOptions options;
  auto native = resolveTarget(options);
  if (!native) return std::fprintf(stderr, "vamsc-gm: %s\n", native.error().c_str()), 2;
  std::vector<std::string> cpus{"native"};
  if (!cpu.empty()) cpus = {cpu};
#ifdef __x86_64__
  else if (!bench && !ir) {
    if (native->avx2) cpus.push_back("x86-64-v3");
    if (native->avx512) cpus.push_back("x86-64-v4");
  }
#endif
  points = (points + 63) / 64 * 64;
  Rng rng;
  std::vector<double> a(points), b(points), want(points), got(points);
  int bad = 0;
  for (const std::string& name : cpus) {
    options.cpu = name;
    auto t = resolveTarget(options);
    if (!t) return std::fprintf(stderr, "vamsc-gm: %s\n", t.error().c_str()), 2;
    std::vector<unsigned> widths = lanes;
    if (widths.empty()) {
      widths = {1, 2};
      if (t->avx2 || !bench) widths.push_back(4);
      if (t->avx512 || !bench) widths.push_back(8);
    }
    if (ir) {
      std::string text, error;
      compileMathTest(*t, widths, &text, error);
      std::fputs(error.empty() ? text.c_str() : error.c_str(), stdout);
      return !error.empty();
    }
    Library lib = build(*t, widths);
    if (!lib.error.empty()) return std::fprintf(stderr, "vamsc-gm: %s: %s\n", name.c_str(), lib.error.c_str()), 2;
    if (bench) {
      std::printf("ns per call (%s)\n%-6s %8s %8s", t->cpu.c_str(), "", "C lib", "native");
      for (unsigned w : widths) std::printf("  %4u ln", w);
      std::printf("\n");
      points = 2048;
      for (const Fn& f : kFns) {
        if (!only.empty() && only != f.name) continue;
        for (size_t k = 0; k < points; ++k)
          a[k] = f.lo + (f.hi - f.lo) * rng.unit(), b[k] = f.lo2 + (f.hi2 - f.lo2) * rng.unit();
        auto time = [&](auto&& run) {
          double best = 1e30;
          for (int r = 0; r < 300; ++r) {
            auto t0 = std::chrono::steady_clock::now();
            run();
            best =
                std::min(best, std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count());
          }
          return best / double(points);
        };
        auto scalar = [&](auto one, auto two) {
          return time([&] {
            for (size_t k = 0; k < points; ++k) got[k] = f.args == 1 ? one(a[k]) : two(a[k], b[k]);
          });
        };
        std::printf("%-6s %8.2f %8.2f", f.name, scalar(f.c1, f.c2), scalar(f.one, f.two));
        for (unsigned w : widths) {
          Loop loop = find(lib, f.name, w);
          std::printf(" %8.2f", time([&] { loop(a.data(), b.data(), got.data(), points); }));
        }
        std::printf("\n");
      }
      continue;
    }
    for (const Fn& f : kFns) {
      if (!only.empty() && only != f.name) continue;
      for (size_t k = 0; k < points; ++k) {
        a[k] = argument(rng), b[k] = argument(rng);
        want[k] = f.args == 1 ? f.one(a[k]) : f.two(a[k], b[k]);
      }
      if (name == cpus[0]) {  // the native library as on a CPU without a fused multiply-add
        vams_gm_software(1);
        for (size_t k = 0; k < points; ++k) got[k] = f.args == 1 ? f.one(a[k]) : f.two(a[k], b[k]);
        vams_gm_software(0);
        size_t differ = 0;
        for (size_t k = 0; k < points; ++k)
          if (!same(want[k], got[k]) && differ++ < 3)
            std::printf("%s, in software: (%a, %a) gives %a, not %a\n", f.name, a[k], b[k], got[k], want[k]);
        if (differ) ++bad;
      }
      for (unsigned w : widths) {
        find(lib, f.name, w)(a.data(), b.data(), got.data(), points);
        size_t differ = 0;
        for (size_t k = 0; k < points; ++k)
          if (!same(want[k], got[k]) && differ++ < 3)
            std::printf("%s, %u lanes, %s: (%a, %a) gives %a, the library %a\n", f.name, w, name.c_str(), a[k],
                        f.args == 2 ? b[k] : 0.0, got[k], want[k]);
        if (differ)
          std::printf("%s, %u lanes, %s: %zu of %zu results differ\n", f.name, w, name.c_str(), differ, points), ++bad;
      }
    }
  }
  if (!bench)
    std::printf("math library: %zu functions, %zu targets, %zu points each, %d differ\n", std::size(kFns), cpus.size(),
                points, bad);
  return bad != 0;
}
