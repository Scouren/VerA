// The math library (src/gm): its error against references, its special values, and the compiled
// form of it (src/backend/gm_ir.cpp) against the native one, bit for bit.
#include <sys/wait.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <map>
#include <string>

#include "helpers.h"
#include "vams_gm.h"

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
