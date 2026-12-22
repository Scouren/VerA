// The math library (src/gm): its error against references, its special values, and the compiled
// form of it (src/backend/gm_ir.cpp) against the native one, bit for bit.
#include <dlfcn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <string>

#include "helpers.h"
#include "../runtime/vams_model.h"
#include "vams_gm.h"

using namespace vams;

namespace {

struct Function {
  double (*one)(double);
  double (*two)(double, double);
};
const std::map<std::string, Function> kFunctions = {
    {"exp", {vams_gm_exp, nullptr}},     {"expm1", {vams_gm_expm1, nullptr}}, {"log", {vams_gm_log, nullptr}},     {"log10", {vams_gm_log10, nullptr}}, {"log1p", {vams_gm_log1p, nullptr}},
    {"pow", {nullptr, vams_gm_pow}},     {"sin", {vams_gm_sin, nullptr}},     {"cos", {vams_gm_cos, nullptr}},     {"tan", {vams_gm_tan, nullptr}},     {"asin", {vams_gm_asin, nullptr}},
    {"acos", {vams_gm_acos, nullptr}},   {"atan", {vams_gm_atan, nullptr}},   {"atan2", {nullptr, vams_gm_atan2}}, {"sinh", {vams_gm_sinh, nullptr}},   {"cosh", {vams_gm_cosh, nullptr}},
    {"tanh", {vams_gm_tanh, nullptr}},   {"asinh", {vams_gm_asinh, nullptr}}, {"acosh", {vams_gm_acosh, nullptr}}, {"atanh", {vams_gm_atanh, nullptr}}, {"hypot", {nullptr, vams_gm_hypot}},
};
struct Reference {
  const char* name;
  double x, y, hi, lo;
};
const Reference kReferences[] = {
#include "math_refs.inc"
};
bool bitsEqual(double a, double b) { return std::bit_cast<uint64_t>(a) == std::bit_cast<uint64_t>(b); }

}  // namespace

TEST(math_functions_are_within_one_ulp) {
  for (int software = 0; software < 2; ++software) {   // with the CPU's fused multiply-add, and without
    vams_gm_software(software);
    for (const Reference& r : kReferences) {
      const Function& f = kFunctions.at(r.name);
      double v = f.one ? f.one(r.x) : f.two(r.x, r.y);
      double ulp = std::ldexp(1.0, std::max(std::ilogb(r.hi), -1022) - 52);
      double error = std::fabs((v - r.hi) - r.lo) / ulp;
      if (!(error < 1.0)) ut::fail(__FILE__, __LINE__, std::format("{}({:a}, {:a}) = {:a}: {} ulp", r.name, r.x, r.y, v, error));
    }
  }
  vams_gm_software(0);
}

TEST(math_functions_have_the_special_values_of_c99) {
  const double inf = INFINITY, nan = std::bit_cast<double>(0x7ff8000000000000ull);
  struct {
    double got, want;
  } const cases[] = {
      {vams_gm_exp(-inf), 0.0},          {vams_gm_exp(inf), inf},           {vams_gm_exp(0.0), 1.0},           {vams_gm_exp(710.0), inf},         {vams_gm_exp(-746.0), 0.0},
      {vams_gm_expm1(-0.0), -0.0},       {vams_gm_expm1(-inf), -1.0},       {vams_gm_log(0.0), -inf},          {vams_gm_log(-0.0), -inf},         {vams_gm_log(-1.0), nan},
      {vams_gm_log(1.0), 0.0},           {vams_gm_log(inf), inf},           {vams_gm_log10(1000.0), 3.0},      {vams_gm_log10(1e22), 22.0},       {vams_gm_log1p(-1.0), -inf},
      {vams_gm_log1p(-0.0), -0.0},       {vams_gm_log1p(-2.0), nan},        {vams_gm_pow(0.0, -3.0), inf},     {vams_gm_pow(-0.0, -3.0), -inf},   {vams_gm_pow(-0.0, 2.0), 0.0},
      {vams_gm_pow(-0.0, 3.0), -0.0},    {vams_gm_pow(-1.0, inf), 1.0},     {vams_gm_pow(nan, 0.0), 1.0},      {vams_gm_pow(1.0, nan), 1.0},      {vams_gm_pow(-8.0, 1.0 / 3), nan},
      {vams_gm_pow(-2.0, 3.0), -8.0},    {vams_gm_pow(10.0, 15.0), 1e15},   {vams_gm_pow(0.5, inf), 0.0},      {vams_gm_pow(0.5, -inf), inf},     {vams_gm_pow(-inf, 3.0), -inf},
      {vams_gm_pow(-inf, 0.5), inf},     {vams_gm_pow(2.0, -1074.0), 0x1p-1074}, {vams_gm_pow(0x1p-1074, 1.0), 0x1p-1074}, {vams_gm_pow(1e300, 2.0), inf}, {vams_gm_pow(nan, 2.0), nan},
      {vams_gm_fmod(-6.0, 3.0), -0.0},   {vams_gm_fmod(5.5, -2.0), 1.5},    {vams_gm_fmod(1.0, 0.0), nan},     {vams_gm_fmod(inf, 1.0), nan},     {vams_gm_fmod(-3.0, inf), -3.0},
      {vams_gm_fmod(0x1.fffffffffffffp1023, 0x1p-1074), 0.0}, {vams_gm_sin(-0.0), -0.0}, {vams_gm_sin(inf), nan},  {vams_gm_cos(0.0), 1.0},      {vams_gm_tan(-0.0), -0.0},
      {vams_gm_asin(1.0), M_PI_2},       {vams_gm_asin(1.5), nan},          {vams_gm_acos(1.0), 0.0},          {vams_gm_acos(-1.0), M_PI},        {vams_gm_atan(-inf), -M_PI_2},
      {vams_gm_atan2(0.0, -0.0), M_PI},  {vams_gm_atan2(-0.0, 0.0), -0.0},  {vams_gm_atan2(-1.0, 0.0), -M_PI_2}, {vams_gm_atan2(inf, inf), M_PI_4}, {vams_gm_atan2(1.0, -inf), M_PI},
      {vams_gm_sinh(-inf), -inf},        {vams_gm_cosh(-inf), inf},         {vams_gm_tanh(-inf), -1.0},        {vams_gm_tanh(-0.0), -0.0},        {vams_gm_asinh(-inf), -inf},
      {vams_gm_acosh(1.0), 0.0},         {vams_gm_acosh(0.5), nan},         {vams_gm_atanh(-1.0), -inf},       {vams_gm_atanh(2.0), nan},         {vams_gm_hypot(nan, -inf), inf},
      {vams_gm_hypot(0x3p600, 0x4p600), 0x5p600}, {vams_gm_hypot(-3.0, 4.0), 5.0},
  };
  for (size_t i = 0; i < std::size(cases); ++i)
    if (!bitsEqual(cases[i].got, cases[i].want)) ut::fail(__FILE__, __LINE__, std::format("case {}: {:a}, not {:a}", i, cases[i].got, cases[i].want));
  for (const auto& [name, f] : kFunctions)   // one NaN, whatever the argument's
    CHECK(bitsEqual(f.one ? f.one(-std::nan("7")) : f.two(-std::nan("7"), 3.0), nan));
}

TEST(compiled_math_functions_have_the_bits_of_the_library) {
  // 1, 2, 4 and 8 lanes on every level of x86-64 this machine runs, and the library in software
  int status = std::system(VAMS_GM " --points=20000");
  CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

namespace {

// Planned kernels (a diode; a MOSFET with charges; `%`, conditionals and packs) and CFG kernels
// (a Newton loop, a loop of pow).
const char* const kKernelModels[][2] = {
    {"kdiode",
     "module kdiode(a, c); inout a, c; electrical a, c, i;\n"
     "  parameter real is = 1e-14 from (0:inf); parameter real rs = 10.0 from (0:inf); parameter real vj = 0.7 from (0:inf); parameter real mj = 0.45;\n"
     "  real vd, id, qd; analog begin vd = V(i, c);\n"
     "    id = is * pow($temperature / 300.15, 3.0) * (exp(vd / $vt) - 1.0) - is * exp(-(vd + 40.0) / $vt) + 1e-12 * vd;\n"
     "    if (vd < 0.5 * vj) qd = 1e-9 * id + 1e-12 * vj / (1.0 - mj) * (1.0 - pow(1.0 - vd / vj, 1.0 - mj)); else qd = 1e-9 * id + 1e-12 * vd;\n"
     "    I(i, c) <+ id + ddt(qd); I(a, i) <+ V(a, i) / rs; end endmodule\n"},
    {"kmos",
     "module kmos(d, g, s, b); inout d, g, s, b; electrical d, g, s, b;\n"
     "  parameter real kp = 2e-4 from (0:inf); parameter real vto = 0.4; parameter real mexp = 0.7;\n"
     "  real vp, nq, fw, rv, ids, qi; analog begin\n"
     "    vp = sqrt((V(g, b) - vto) * (V(g, b) - vto) + 1e-4) - 0.1; nq = 1.0 + 0.5 / (2.0 * sqrt(sqrt(vp * vp + 0.01) + 0.8));\n"
     "    fw = pow(ln(1.0 + exp((vp - V(s, b)) / (2.0 * $vt))), 2.0); rv = pow(ln(1.0 + exp((vp - V(d, b)) / (2.0 * $vt))), 2.0);\n"
     "    ids = 2.0 * nq * kp * $vt * $vt * (fw - rv) * pow(1.0 + abs(vp), -mexp) / (1.0 + 0.1 * log(1.0 + fw + rv));\n"
     "    qi = -nq * 1e-15 * (sqrt(0.25 + fw) + sqrt(0.25 + rv)); I(d, s) <+ ids; I(g, b) <+ ddt(-qi); I(s, b) <+ ddt(0.5 * qi); I(d, b) <+ ddt(0.5 * qi); end endmodule\n"},
    {"kpoly",
     "module kpoly(a, b, c); inout a, b, c; electrical a, b, c; parameter real g = 1.3;\n"
     "  real x, y; analog begin x = V(a, b); y = V(b, c);\n"
     "    I(a, b) <+ g * x * x * x + (x * 7.7) % 0.3 + tanh(x) * sin(y) + atan(x * y) + ddt(1e-12 * x * (1.0 + y * y));\n"
     "    I(b, c) <+ (x > y ? x * y : cosh(y) - x) + max(x, y) * min(x * x, y) + hypot(x, y); end endmodule\n"},
    {"kloop",
     "module kloop(a, c); inout a, c; electrical a, c; parameter real r = 100 from (0:inf); real v, x, f, df, s; integer k;\n"
     "  analog begin v = V(a, c); x = v > 0.6 ? 0.6 : v; s = 0;\n"
     "    for (k = 0; k < 12; k = k + 1) begin f = x + r * 1e-12 * (exp(x / $vt) - 1.0) - v; df = 1.0 + r * 1e-12 / $vt * exp(x / $vt); x = x - f / df; end\n"
     "    for (k = 1; k <= 4; k = k + 1) if (k % 3 != 0) s = s + pow(abs(v) + 0.1, 0.5 * k);\n"
     "    I(a, c) <+ (v - x) / r + 1e-6 * s + ddt(1e-12 * x); end endmodule\n"},
};

struct Outputs {
  std::vector<double> res, chg, jr, jq;   // element k of instance i at k * n + i
  void size(size_t nodes, size_t entries, size_t n) {
    res.assign(nodes * n, 777.0), chg.assign(nodes * n, 777.0), jr.assign(entries * n, 777.0), jq.assign(entries * n, 777.0);
  }
};
size_t differing(const std::vector<double>& a, const std::vector<double>& b) {
  size_t n = a.size() != b.size();
  for (size_t i = 0; i < std::min(a.size(), b.size()); ++i) n += !bitsEqual(a[i], b[i]);
  return n;
}

}  // namespace

TEST(every_kernel_of_a_model_computes_the_same_bits) {
  namespace fs = std::filesystem;
  fs::path dir = fs::temp_directory_path() / ("vamsc-ut-bits-" + std::to_string(getpid()));
  fs::create_directories(dir);
  std::vector<std::string> cpus{"native", "x86-64"};
#ifdef __x86_64__
  if (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma")) cpus.push_back("x86-64-v3");
  if (__builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512dq") && __builtin_cpu_supports("avx512vl")) cpus.push_back("x86-64-v4");
#else
  cpus = {"native"};
#endif
  constexpr size_t n = 320;   // a multiple of every vector width
  for (auto [name, text] : kKernelModels) {
    std::string src = (dir / (std::string(name) + ".va")).string();
    std::ofstream(src) << kPrelude << text;
    Outputs first;   // eval_nodes of the first library: what every other kernel must give
    for (const std::string& cpu : cpus) {
      const std::string lib = (dir / (std::string(name) + "-" + cpu + ".so")).string(), where = std::string(name) + " for " + cpu;
      std::string out, err;
      if (runCompiler(parseArgs(std::vector<std::string>{"--emit=shared", "--target-cpu=" + cpu, "-o", lib, src}).value(), out, err) != 0) {
        ut::fail(__FILE__, __LINE__, where + ": " + err);
        continue;
      }
      void* handle = dlopen(lib.c_str(), RTLD_NOW | RTLD_LOCAL);
      const vams_model* m = handle ? static_cast<const vams_model*>(dlsym(handle, ("vams_model_" + std::string(name)).c_str())) : nullptr;
      if (!m || !m->eval_nodes || !m->eval_nodes_batch) {
        ut::fail(__FILE__, __LINE__, where + ": no node kernels");
        continue;
      }
      const size_t nodes = m->num_nodes, entries = m->num_jac_entries, params = m->num_params, caches = m->num_cache, state = m->num_state;
      std::mt19937_64 rng(7);
      std::uniform_real_distribution<double> bias(-1.2, 1.2);
      std::vector<double> V(nodes * n), P(params * n + 1), C(caches * n + 1), cache(caches + 1), prev(state * n + 1), next(state * n + 1);
      for (double& v : V) v = bias(rng);
      if (m->setup) m->setup(m->param_defaults, 327.15, cache.data());
      for (size_t i = 0; i < n; ++i) {
        for (size_t k = 0; k < params; ++k) P[k * n + i] = m->param_defaults[k];
        for (size_t k = 0; k < caches; ++k) C[k * n + i] = cache[k];
      }
      Outputs scalar, batch, resist;
      for (Outputs* o : {&scalar, &batch, &resist}) o->size(nodes, entries, n);
      for (size_t i = 0; i < n; ++i) {
        std::vector<double> v(nodes), r(nodes), q(nodes), jr(entries, 777.0), jq(entries, 777.0), r2(nodes), jr2(entries, 777.0), s(state + 1), t(state + 1);
        for (size_t k = 0; k < nodes; ++k) v[k] = V[k * n + i];
        m->eval_nodes(v.data(), m->param_defaults, cache.data(), 327.15, 0.0, r.data(), q.data(), jr.data(), jq.data(), s.data(), t.data(), nullptr);
        m->eval_nodes_resist(v.data(), m->param_defaults, cache.data(), 327.15, 0.0, r2.data(), jr2.data(), s.data(), t.data(), nullptr);
        for (size_t k = 0; k < nodes; ++k) scalar.res[k * n + i] = r[k], scalar.chg[k * n + i] = q[k], resist.res[k * n + i] = r2[k];
        for (size_t k = 0; k < entries; ++k) scalar.jr[k * n + i] = jr[k], scalar.jq[k * n + i] = jq[k], resist.jr[k * n + i] = jr2[k];
      }
      m->eval_nodes_batch(n, n, V.data(), P.data(), C.data(), 327.15, 0.0, batch.res.data(), batch.chg.data(), batch.jr.data(), batch.jq.data(), prev.data(), next.data(), nullptr);
      if (first.res.empty()) first = scalar;
      auto same = [&](const char* kernel, size_t d) {
        if (d) ut::fail(__FILE__, __LINE__, std::format("{}: {}: {} doubles differ from eval_nodes", where, kernel, d));
      };
      same("eval_nodes", differing(first.res, scalar.res) + differing(first.chg, scalar.chg) + differing(first.jr, scalar.jr) + differing(first.jq, scalar.jq));
      same("eval_nodes_batch", differing(first.res, batch.res) + differing(first.chg, batch.chg) + differing(first.jr, batch.jr) + differing(first.jq, batch.jq));
      same("eval_nodes_resist", differing(first.res, resist.res) + differing(first.jr, resist.jr));
      dlclose(handle);
    }
  }
  fs::remove_all(dir);
}
