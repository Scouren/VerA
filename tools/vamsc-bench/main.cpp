// vamsc-bench: throughput and memory per pipeline stage on generated sources.
//
//   vamsc-bench [--lines N]... [--repeat R] [-j N] [--codegen-lines N]
//               [--write-baseline FILE] [--check FILE --max-regression PERCENT]
//   vamsc-bench --source ladder:N | lfsr:N:CYCLES   print a source of the back end's measurements
//
// It generates synthetic Verilog-A of the requested sizes, runs the batch pipeline, and
// reports the time of every stage, lines per second, bytes per token / node /
// instruction and peak memory. With --check it compares total lines/second against a
// baseline file and fails if the compiler got slower by more than the given percentage:
// that is the regression gate for CI. Baselines are machine-specific; record one per
// CI machine with --write-baseline.
#include <sys/resource.h>

#include <algorithm>
#include <format>
#include <fstream>
#include <iostream>
#include <map>
#include <thread>

#include "digital_sources.h"
#include "vams/driver/compilation.h"

using namespace vams;

namespace {

// A source of roughly `lines` lines: many small compact models exercising parameters,
// variables, conditionals, math built-ins, ddt and contributions.
std::string generate(size_t lines) {
  std::string s =
      "nature Current; units = \"A\"; access = I; abstol = 1e-12; endnature\n"
      "nature Voltage; units = \"V\"; access = V; abstol = 1e-6; endnature\n"
      "discipline electrical; potential Voltage; flow Current; enddiscipline\n";
  size_t count = 3;
  for (size_t m = 0; count < lines; ++m) {
    std::string id = std::to_string(m);
    s += "module dev" + id + "(a, b, c);\n"
         "  inout a, b, c;\n"
         "  electrical a, b, c;\n"
         "  parameter real r" + id + " = " + std::to_string(1 + m % 97) + "k from (0:inf);\n"
         "  parameter real is = 1e-14 from (0:inf);\n"
         "  parameter real cap = " + std::to_string(1 + m % 13) + "p from [0:inf);\n"
         "  real vd, id, q;\n"
         "  analog begin\n"
         "    vd = V(a, b) - V(c) * 0.5;\n"
         "    id = is * (exp(vd / $vt) - 1.0) + vd / r" + id + ";\n"
         "    if (vd > 0.3)\n"
         "      id = id + 1e-3 * tanh(vd - 0.3) * sqrt(vd + 1.0);\n"
         "    else\n"
         "      id = id - 1e-6 * vd * vd;\n"
         "    q = cap * V(a, b) * (1.0 + 0.1 * V(a, b));\n"
         "    I(a, b) <+ id;\n"
         "    I(a, b) <+ ddt(q);\n"
         "    I(c) <+ V(c) / (r" + id + " * 10.0) + min(vd, 2.0) * 1e-9;\n"
         "  end\n"
         "endmodule\n";
    count += 20;
  }
  return s;
}

// The sources the back end's measurements use (docs/notes/backend-perf.md), printed by
// `--source`: an RC-diode ladder of N cells (one module flattened from N instances), and
// N instances of a 32-bit LFSR on one clock for C cycles (the digital kernel).
std::string ladderSource(size_t n) {
  std::string s = "`include \"disciplines.vams\"\n"
                  "module rcd(a, b);\n  inout a, b; electrical a, b;\n  parameter real r = 1k, is = 1e-14, c = 1p;\n"
                  "  analog begin\n    I(a, b) <+ V(a, b) / r;\n    I(b) <+ is * (exp(V(b) / $vt) - 1.0) + ddt(c * V(b));\n  end\nendmodule\n"
                  "module top(in, out);\n  inout in, out; electrical in, out;\n";
  if (n > 1) {
    s += "  electrical ";
    for (size_t i = 1; i < n; ++i) s += (i > 1 ? ", n" : "n") + std::to_string(i);
    s += ";\n";
  }
  auto node = [&](size_t i) { return i == 0 ? std::string("in") : i == n ? std::string("out") : "n" + std::to_string(i); };
  for (size_t i = 0; i < n; ++i) s += "  rcd #(.r(" + std::to_string(1000 + i) + ")) c" + std::to_string(i) + "(" + node(i) + ", " + node(i + 1) + ");\n";
  return s + "endmodule\n";
}
std::string lfsrSource(size_t n, size_t cycles) {
  return "module lfsr(input clk, input [31:0] seed, output [31:0] q);\n  reg [31:0] r;\n  initial r = seed;\n"
         "  always @(posedge clk) r <= {r[30:0], r[31] ^ r[21] ^ r[1] ^ r[0]};\n  assign q = r;\nendmodule\n"
         "module top;\n  parameter N = " + std::to_string(n) + ", C = " + std::to_string(cycles) + ";\n  reg clk = 0;\n  wire [31:0] q [0:N-1];\n  genvar i;\n"
         "  generate for (i = 0; i < N; i = i + 1) begin : g\n    lfsr u(.clk(clk), .seed(32'h1234567 + i), .q(q[i]));\n  end endgenerate\n"
         "  integer k; reg [31:0] acc;\n  initial begin\n    repeat (C) begin #5 clk = 1; #5 clk = 0; end\n    acc = 0;\n"
         "    for (k = 0; k < N; k = k + 1) acc = acc ^ q[k];\n    $display(\"%h\", acc);\n    $finish;\n  end\nendmodule\n";
}

double peakRssMb() {
  rusage u{};
  getrusage(RUSAGE_SELF, &u);
  return u.ru_maxrss / 1024.0;   // Linux reports kilobytes
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<size_t> sizes;
  int repeat = 3;
  unsigned jobs = 1;
  std::string writeBaseline, checkBaseline;
  double maxRegression = 25.0;
  size_t codegenLines = 2000;   // size of the back-end measurement; 0 = skip it
  if (argc == 3 && std::string(argv[1]) == "--source" && std::string(argv[2]).starts_with("dig-")) {   // digital_sources.h
    std::string source = vams::bench::digitalSource(argv[2]);
    std::cout << source;
    return source.empty() ? 2 : 0;
  }
  if (argc == 3 && std::string(argv[1]) == "--source") {   // ladder:N or lfsr:N:C
    std::string spec = argv[2];
    size_t a = spec.find(':'), b = a == std::string::npos ? a : spec.find(':', a + 1);
    std::string kind = spec.substr(0, a);
    size_t n = a == std::string::npos ? 100 : std::stoul(spec.substr(a + 1, b == std::string::npos ? std::string::npos : b - a - 1));
    if (kind == "ladder") std::cout << ladderSource(n);
    else if (kind == "lfsr") std::cout << lfsrSource(n, b == std::string::npos ? 2000 : std::stoul(spec.substr(b + 1)));
    else {
      std::cerr << "vamsc-bench: --source ladder:N | lfsr:N:CYCLES\n";
      return 2;
    }
    return 0;
  }
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&] { return i + 1 < argc ? std::string(argv[++i]) : std::string(); };
    if (a == "--lines") sizes.push_back(std::stoul(next()));
    else if (a == "--repeat") repeat = std::stoi(next());
    else if (a == "-j") jobs = static_cast<unsigned>(std::stoul(next()));
    else if (a == "--codegen-lines") codegenLines = std::stoul(next());
    else if (a == "--write-baseline") writeBaseline = next();
    else if (a == "--check") checkBaseline = next();
    else if (a == "--max-regression") maxRegression = std::stod(next());
    else {
      std::cerr << "usage: vamsc-bench [--lines N]... [--repeat R] [-j N] [--codegen-lines N] [--write-baseline FILE] [--check FILE --max-regression PERCENT]\n";
      return 2;
    }
  }
  if (sizes.empty()) sizes = {1000, 10000, 100000};
  std::unique_ptr<ThreadPool> pool = jobs > 1 ? std::make_unique<ThreadPool>(jobs) : nullptr;

  std::map<size_t, double> baseline, measured;
  if (!checkBaseline.empty()) {
    std::ifstream in(checkBaseline);
    size_t n;
    double lps;
    while (in >> n >> lps) baseline[n] = lps;
  }

  bool regressed = false;
  for (size_t lines : sizes) {
    std::string source = generate(lines);
    size_t actualLines = static_cast<size_t>(std::ranges::count(source, '\n'));
    Options o;
    o.inputs = {"bench.va"};
    o.hasSourceText = true;
    o.sourceText = source;
    o.stopAfter = Stage::Opt;   // the compiler proper; the LLVM back end is measured separately below

    double best[kNumStages];
    std::ranges::fill(best, 1e300);
    std::string stats;
    for (int r = 0; r < repeat; ++r) {
      Compilation c(o);
      runPipeline(c, pool.get());
      if (c.diags.hasErrors()) {
        std::string err;
        renderCompilationDiagnostics(c, RenderOptions{}, true, err);
        std::cerr << "vamsc-bench: the generated source does not compile:\n" << err.substr(0, 2000);
        return 1;
      }
      for (size_t s = 0; s < kNumStages; ++s) best[s] = std::min(best[s], c.stageMs[s]);
      if (r == 0) stats = statsReport(c);
    }
    double total = 0, frontEnd = 0;
    std::cout << std::format("{} lines ({:.1f} MiB), best of {}:\n", actualLines, source.size() / 1048576.0, repeat);
    for (size_t s = 0; s <= static_cast<size_t>(Stage::Opt); ++s) {   // the back end is reported separately
      total += best[s];
      if (s <= static_cast<size_t>(Stage::Parse)) frontEnd += best[s];
      std::cout << std::format("  {:<6} {:>9.2f} ms  {:>12.0f} lines/s\n", kStageNames[s], best[s], best[s] > 0 ? actualLines / (best[s] / 1000.0) : 0.0);
    }
    double lps = actualLines / (total / 1000.0);
    std::cout << std::format("  lex+pp+parse {:>8.2f} ms  {:>12.0f} lines/s\n", frontEnd, actualLines / (frontEnd / 1000.0));
    std::cout << std::format("  lex..opt {:>7.2f} ms  {:>12.0f} lines/s   peak RSS {:.1f} MiB\n", total, lps, peakRssMb());
    std::cout << stats;
    measured[lines] = lps;
    if (auto it = baseline.find(lines); it != baseline.end()) {
      double change = (lps - it->second) / it->second * 100.0;
      bool bad = change < -maxRegression;
      std::cout << std::format("  vs baseline {:.0f} lines/s: {:+.1f}%{}\n", it->second, change, bad ? "  REGRESSION" : "");
      regressed = regressed || bad;
    }
  }
  // ---- the LLVM back end: objects in memory, not linked ------------------------------------
  // Reported per optimisation level and thread count. This is LLVM's time for the scalar
  // kernel, the batch kernel and the setup function of every module.
  if (codegenLines != 0) {
    std::string source = generate(codegenLines);
    size_t lines = static_cast<size_t>(std::ranges::count(source, '\n'));
    std::cout << std::format("LLVM back end, {} lines ({} threads available):\n", lines, std::thread::hardware_concurrency());
    for (int level : {0, 2})
      for (unsigned threads : {1u, std::max(2u, std::thread::hardware_concurrency())}) {
        Options o;
        o.inputs = {"bench.va"};
        o.hasSourceText = true;
        o.sourceText = source;
        o.emit = EmitKind::StaticLib;
        o.codegen.optLevel = level;
        ThreadPool workers(threads);
        Compilation c(o);
        runPipeline(c, threads > 1 ? &workers : nullptr);
        if (c.diags.hasErrors()) {
          std::string err;
          renderCompilationDiagnostics(c, RenderOptions{}, true, err);
          std::cerr << "vamsc-bench: code generation failed:\n" << err.substr(0, 2000);
          return 1;
        }
        size_t bytes = 0;
        for (const std::string& obj : c.objects) bytes += obj.size();
        double ms = c.stageMs[idx(Stage::Emit)];
        std::cout << std::format("  -O{} -j {}  {:>9.2f} ms  {:>10.0f} lines/s   {} units, {:.1f} MiB of object code, {} doubles per vector\n", level, threads, ms,
                                 lines / (ms / 1000.0), c.objects.size(), bytes / 1048576.0, c.target.vectorWidth);
      }
  }
  if (!writeBaseline.empty()) {
    std::ofstream out(writeBaseline);
    for (const auto& [n, lps] : measured) out << n << " " << std::format("{:.0f}", lps) << "\n";
  }
  return regressed ? 1 : 0;
}
