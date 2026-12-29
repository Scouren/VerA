// The reference interpreter (ir/amir_machine.h) and the reference runner's testbench
// reader (run/testbench.h).
#include <cmath>
#include <filesystem>
#include <fstream>
#include <unistd.h>

#include "helpers.h"
#include "vams/ir/amir_machine.h"
#include "vams/sim/testbench.h"

using namespace vams;

namespace {
const char* const kDiode =
    "module diode(a, c);\n  inout a, c;\n  electrical a, c;\n"
    "  parameter real is = 1e-14 from (0:inf);\n  parameter real rs = 10 from (0:inf);\n  parameter real cj = 1p from "
    "[0:inf);\n"
    "  real vd, id;\n"
    "  analog begin\n    vd = V(a, c);\n    if (vd > 0.3) id = is * (exp(vd / $vt) - 1.0) + vd / rs;\n    else id = vd "
    "/ rs * tanh(vd) + sqrt(vd * vd + 1e-6);\n"
    "    I(a, c) <+ id + ddt(cj * vd * vd);\n    I(a) <+ pow(abs(V(a)) + 1.0, 1.5) * min(V(a), V(c)) + max(V(a), 0.1) "
    "* sin(V(c));\n  end\nendmodule\n";

MachineResult evalAt(AmirMachine& machine, const std::vector<double>& x, double dt = 0.0) {
  MachinePoint p;
  p.x = x;
  p.dt = dt;
  MachineResult r;
  machine.eval(p, r);
  return r;
}
}  // namespace

TEST(machine_jacobian_matches_finite_differences) {
  // The machine differentiates as it evaluates. Checked against central differences of
  // its own residual, in a static solve and with a backward-Euler step (ddt).
  auto c = compileText(std::string(kPrelude) + kDiode, {"--stop-after=lower"});
  CHECK(!c->diags.hasErrors());
  const AmirModule& m = c->amir.modules[0];
  for (double dt : {0.0, 1e-9})
    for (std::vector<double> x :
         {std::vector<double>{0.6, 0.1}, std::vector<double>{0.15, 0.25}, std::vector<double>{-0.4, 0.3}}) {
      AmirMachine machine(m, c->strings);
      if (dt > 0.0) {  // history: one accepted point
        evalAt(machine, {0.2, 0.05});
        machine.accept();
      }
      MachineResult r = evalAt(machine, x, dt);
      const size_t n = machine.numUnknowns();
      CHECK_EQ(r.jacobian.size(), n * n);
      for (size_t col = 0; col < n; ++col) {
        double h = 1e-6;
        std::vector<double> plus = x, minus = x;
        plus[col] += h;
        minus[col] -= h;
        MachineResult rp = evalAt(machine, plus, dt), rm = evalAt(machine, minus, dt);
        for (size_t row = 0; row < n; ++row) {
          double fd = (rp.residual[row] - rm.residual[row]) / (2 * h), ad = r.jacobian[row * n + col];
          double scale = std::max({1.0, std::fabs(fd), std::fabs(ad)});
          if (std::fabs(fd - ad) > 1e-5 * scale)
            ut::fail(
                __FILE__, __LINE__,
                std::format("d res[{}]/d x[{}]: machine {} vs finite difference {} (dt {})", row, col, ad, fd, dt));
        }
      }
    }
}

TEST(machine_jacobian_agrees_with_the_autodiff_pass) {
  // Two independent derivations of the same derivative: the machine's forward mode on
  // the lowered AMIR, and the jac_resist instructions the autodiff pass emits.
  auto lowered = compileText(std::string(kPrelude) + kDiode, {"--stop-after=lower"});
  auto optimised = compileText(std::string(kPrelude) + kDiode, {"--stop-after=opt"});
  CHECK(!optimised->diags.hasErrors());
  const AmirModule& plain = lowered->amir.modules[0];
  const AmirModule& withJac = optimised->amir.modules[0];
  for (std::vector<double> x : {std::vector<double>{0.6, 0.1}, std::vector<double>{0.15, 0.25}}) {
    AmirMachine machine(plain, lowered->strings);
    MachineResult r = evalAt(machine, x);
    EvalInput in;
    in.netPotentials = x;
    EvalOutput o;
    evaluate(withJac, in, o);
    const size_t n = machine.numUnknowns();
    std::vector<double> jac(n * n, 0.0), res(n, 0.0);
    for (const EvalOutput::Contribution& k : o.contributions) {
      if (k.pos != kNone32) res[k.pos] += k.value;
      if (k.neg != kNone32) res[k.neg] -= k.value;
      for (const EvalOutput::JacEntry& j : o.jacobian) {
        if (j.contribInst != k.inst || j.reactive) continue;
        if (k.pos != kNone32) jac[k.pos * n + j.net] += j.value;
        if (k.neg != kNone32) jac[k.neg * n + j.net] -= j.value;
      }
    }
    for (size_t i = 0; i < n; ++i) CHECK(std::fabs(res[i] - r.residual[i]) <= 1e-12 * std::max(1.0, std::fabs(res[i])));
    for (size_t i = 0; i < n * n; ++i)
      CHECK(std::fabs(jac[i] - r.jacobian[i]) <= 1e-9 * std::max(1.0, std::fabs(jac[i])));
  }
}

TEST(machine_ddt_is_backward_euler_from_the_accepted_point) {
  auto c = compileText(
      std::string(kPrelude) + "module cap(a); inout a; electrical a;\n analog I(a) <+ ddt(2.0 * V(a));\nendmodule\n",
      {"--stop-after=lower"});
  AmirMachine machine(c->amir.modules[0], c->strings);
  auto residual = [&](double v, double dt) {
    return evalAt(machine, {v}, dt).residual[0];
  };
  CHECK_EQ(residual(1.0, 0.0), 0.0);              // a static solve: no d/dt
  machine.accept();                               // q = 2
  MachineResult r = evalAt(machine, {1.5}, 0.5);  // (3 - 2) / 0.5
  CHECK_EQ(r.residual[0], 2.0);
  CHECK_EQ(r.jacobian[0], 4.0);       // d/dV: 2 / dt
  CHECK_EQ(residual(1.5, 0.5), 2.0);  // not accepted: the history is unchanged
  machine.accept();
  CHECK_EQ(residual(1.5, 0.5), 0.0);
  machine.reset();
  CHECK_EQ(residual(7.0, 0.5), 0.0);  // no history after a reset
}

TEST(machine_display_tasks_write_text) {
  auto c = compileText(std::string(kPrelude) +
                           "module m(a); inout a; electrical a; integer k;\n analog begin k = 3;\n"
                           "  $strobe(\"last %0d\", k);\n  $display(\"first %g\", V(a));\n  $debug(\"iteration\");\n  "
                           "$write(\"no newline\");\n"
                           "  if (V(a) > 2) $finish;\n  I(a) <+ V(a);\n end\nendmodule\n",
                       {"--stop-after=lower"});
  CHECK(!c->diags.hasErrors());
  AmirMachine machine(c->amir.modules[0], c->strings);
  MachineResult r = evalAt(machine, {1.5});
  CHECK_EQ(r.text, std::string("first 1.5\nno newlinelast 3\n"));  // $strobe at the end of the step
  CHECK_EQ(r.debugText, std::string("iteration\n"));
  CHECK(!r.finish);
  MachineResult above = evalAt(machine, {2.5});
  CHECK(above.finish);
}

TEST(machine_potential_source_gets_a_branch_equation) {
  // V(a,b) <+ 5 with a 1 ohm load from b to ground: unknowns a, b, I(a,b).
  auto c = compileText(
      std::string(kPrelude) +
          "module m(a, b); inout a, b; electrical a, b;\n analog begin V(a, b) <+ 5.0; I(b) <+ V(b); end\nendmodule\n",
      {"--stop-after=lower"});
  CHECK(!c->diags.hasErrors());
  const AmirModule& m = c->amir.modules[0];
  CHECK_EQ(m.flows.size(), size_t(1));
  AmirMachine machine(m, c->strings);
  CHECK_EQ(machine.numUnknowns(), size_t(3));
  MachineResult r = evalAt(machine, {7.0, 2.0, 0.25});
  CHECK_EQ(r.residual[0], 0.25);             // the branch flow leaves a
  CHECK_EQ(r.residual[1], 2.0 - 0.25);       // and enters b, which also feeds the load
  CHECK_EQ(r.residual[2], 7.0 - 2.0 - 5.0);  // V(a) - V(b) - 5
  CHECK_EQ(r.jacobian[2 * 3 + 0], 1.0);
  CHECK_EQ(r.jacobian[2 * 3 + 1], -1.0);
  CHECK_EQ(r.jacobian[0 * 3 + 2], 1.0);
}

TEST(machine_files_are_written_when_the_step_is_accepted) {
  // LRM 9.5: what a model writes belongs to the step. An evaluation that is not accepted
  // (a Newton iteration) leaves no trace; the accepted one reaches the disk, and the
  // model can read back what it wrote.
  namespace fs = std::filesystem;
  fs::path path = fs::temp_directory_path() / std::format("vamsc_ut_{}.txt", static_cast<long long>(::getpid()));
  fs::remove(path);
  std::string src =
      std::string(kPrelude) +
      "module f(p);\n  inout p;\n  electrical p;\n  integer fd, n, a;\n  real b;\n  string line;\n  analog begin\n"
      "    fd = $fopen(\"" +
      path.string() +
      "\", \"w\");\n    $fdisplay(fd, \"%0d %g\", 42, V(p));\n    $fwrite(fd, \"second\");\n    $fclose(fd);\n"
      "    fd = $fopen(\"" +
      path.string() +
      "\", \"r\");\n    n = $fscanf(fd, \"%d %g\", a, b);\n    n = n + 10 * $fgets(line, fd);\n    n = n + 100 * "
      "$fgets(line, fd);\n"
      "    $strobe(\"n=%0d a=%0d b=%g line=%s eof=%0d\", n, a, b, line, $feof(fd));\n    $fclose(fd);\n    I(p) <+ "
      "V(p);\n  end\nendmodule\n";
  auto c = compileText(src, {"--stop-after=lower"});
  CHECK(!c->diags.hasErrors());
  AmirMachine machine(c->amir.modules[0], c->strings);
  MachineResult r = evalAt(machine, {1.5});
  // "42 1.5\n" then "second": $fscanf reads two items, the first $fgets the rest of line
  // one (the newline: 1 character), the second the 6 characters of line two.
  CHECK_EQ(r.text, std::string("n=612 a=42 b=1.5 line=second eof=1\n"));
  CHECK(!fs::exists(path));
  machine.accept();
  CHECK(fs::exists(path));
  std::ifstream in(path);
  std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  CHECK_EQ(content, std::string("42 1.5\nsecond"));
  fs::remove(path);
}

TEST(testbench_directives_are_parsed) {
  auto tb = parseTestbench(
      "// text\n//! lrm 5.6.1\n  //! bias V(p) = 1.5, n = 0, I(a,b) = 2m\n//! sweep x[q] = 0, 1k, 2.5e-3\n//! psweep r "
      "= 1, 2\n"
      "//! wave V(in) = 0, 1\n//! time 0, 1n, 2n\n//! temp 350\n//! analysis tran myrun\n//! param is = 1e-14, n = "
      "2\n//! solve\n//! print none\n"
      "//! checks 3\n//! bias I(<p>) = 0.5\n");
  CHECK(tb.has_value());
  CHECK_EQ(tb->biases.size(), size_t(4));
  CHECK_EQ(tb->biases[0].unknown.a, std::string("p"));
  CHECK_EQ(tb->biases[1].unknown.a, std::string("n"));
  CHECK(tb->biases[2].unknown.kind == TbUnknown::Flow && tb->biases[2].unknown.b == "b");
  CHECK_EQ(tb->biases[2].values[0], 2e-3);
  CHECK(tb->biases[3].unknown.kind == TbUnknown::PortFlow && tb->biases[3].unknown.a == "p");
  CHECK_EQ(tb->sweeps[0].values.size(), size_t(3));
  CHECK_EQ(tb->sweeps[0].values[1], 1e3);
  CHECK_EQ(tb->psweeps[0].values.size(), size_t(2));
  CHECK_EQ(tb->sweepOrder.size(), size_t(2));
  CHECK_EQ(tb->times.size(), size_t(3));
  CHECK_EQ(tb->times[1], 1e-9);
  CHECK_EQ(tb->temperature, 350.0);
  CHECK(tb->analysis == AnalysisKind::Tran && tb->analysisName == "myrun");
  CHECK_EQ(tb->params.size(), size_t(2));
  CHECK(tb->solve && tb->print == TbPrint::None);
}

TEST(testbench_rejects_what_it_cannot_mean) {
  CHECK(!parseTestbench("//! biass V(p) = 1\n").has_value());   // an unknown keyword is an error
  CHECK(!parseTestbench("//! bias V(a,b) = 1\n").has_value());  // a branch potential is not an unknown
  CHECK(!parseTestbench("//! time 0, 2, 1\n").has_value());     // the grid must increase
  CHECK(!parseTestbench("//! bias V(p) = 4q\n").has_value());
  auto later = parseTestbench("//! qsite 0\n");
  CHECK(later.has_value() && later->unsupported.size() == 1);  // known, but the runner cannot check it yet
  auto noise = parseTestbench("//! noise none\n");
  CHECK(noise.has_value() && noise->unsupported.empty() && noise->noise.size() == 1);  // checked against Device::noise
  double v = 0;
  CHECK(parseTbNumber("100n", v) && v == 100e-9);
  CHECK(parseTbNumber("-2.5e-3", v) && v == -2.5e-3);
  CHECK(!parseTbNumber("1e3k", v));
}
