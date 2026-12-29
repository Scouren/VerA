// vamsc-bench: throughput and memory per pipeline stage on generated sources.
//
//   vamsc-bench [--lines N]... [--repeat R] [-j N] [--codegen-lines N]
//   vamsc-bench --check DIR [--max-regression PERCENT]     the speed gate (gate.h)
//   vamsc-bench --write-baseline DIR                       ... records what it compares with
//   vamsc-bench --source ladder:N | lfsr:N:CYCLES | ...    print a generated source (sources.h)
//
// It generates synthetic Verilog-A of the requested sizes, runs the batch pipeline, and
// reports the time of every stage, lines per second, bytes per token / node /
// instruction and peak memory. Times are for reading: they vary with the machine and its
// load, so nothing is compared with them. The gate counts instead.
#include <sys/resource.h>

#include <algorithm>
#include <format>
#include <fstream>
#include <iostream>
#include <map>
#include <thread>

#include "digital_sources.h"
#include "gate.h"
#include "sources.h"
#include "vams/driver/compilation.h"

using namespace vams;
using namespace vams::bench;

namespace {

double peakRssMb() {
  rusage u{};
  getrusage(RUSAGE_SELF, &u);
  return u.ru_maxrss / 1024.0;  // Linux reports kilobytes
}

// `--source kind:N[:M]`
int printSource(const std::string& spec) {
  size_t a = spec.find(':'), b = a == std::string::npos ? a : spec.find(':', a + 1);
  std::string kind = spec.substr(0, a);
  size_t n = a == std::string::npos ? 100 : std::stoul(spec.substr(a + 1)),
         m = b == std::string::npos ? 0 : std::stoul(spec.substr(b + 1));
  if (kind == "models")
    std::cout << modelsSource(n);
  else if (kind == "ladder")
    std::cout << ladderSource(n);
  else if (kind == "generate")
    std::cout << generateSource(n);
  else if (kind == "tree")
    std::cout << treeSource(n, m ? m : 3);
  else if (kind == "spice")
    std::cout << spiceSource(n);
  else if (kind == "wide")
    std::cout << wideSource(n);
  else if (kind == "mixed")
    std::cout << mixedSource(n);
  else if (kind == "run")
    std::cout << runSource(n);
  else if (kind == "lfsr")
    std::cout << lfsrSource(n, m ? m : 2000);
  else if (kind == "stages")
    std::cout << stagesSource(n);
  else if (kind.starts_with("scale-"))
    std::cout << scaleSource(kind.substr(6), n);
  else {
    std::cerr << "vamsc-bench: --source models:LINES | ladder:N | generate:N | tree:FAN:DEPTH | spice:N | wide:N | "
                 "mixed:N | run:POINTS | lfsr:N:CYCLES | stages:N | scale-SHAPE:N (sources.h)\n";
    return 2;
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<size_t> sizes;
  int repeat = 3;
  unsigned jobs = 1;
  GateOptions gate;
  size_t codegenLines = 2000;  // size of the back-end measurement; 0 = skip it
  if (argc == 3 && std::string(argv[1]) == "--source" &&
      std::string(argv[2]).starts_with("dig-")) {  // digital_sources.h
    std::string source = vams::bench::digitalSource(argv[2]);
    std::cout << source;
    return source.empty() ? 2 : 0;
  }
  if (argc == 3 && std::string(argv[1]) == "--source") return printSource(argv[2]);
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&] {
      return i + 1 < argc ? std::string(argv[++i]) : std::string();
    };
    if (a == "--lines")
      sizes.push_back(std::stoul(next()));
    else if (a == "--repeat")
      repeat = std::stoi(next());
    else if (a == "-j")
      jobs = static_cast<unsigned>(std::stoul(next()));
    else if (a == "--codegen-lines")
      codegenLines = std::stoul(next());
    else if (a == "--check")
      gate.dir = next();
    else if (a == "--write-baseline")
      gate.dir = next(), gate.write = true;
    else if (a == "--max-regression")
      gate.maxRegression = std::stod(next());
    else if (a == "--count")
      return countWorkloads();
    else {
      std::cerr << "usage: vamsc-bench [--lines N]... [--repeat R] [-j N] [--codegen-lines N] [--check DIR | "
                   "--write-baseline DIR] [--max-regression PERCENT]\n";
      return 2;
    }
  }
  if (!gate.dir.empty()) return runGate(gate, argv[0]);
  if (sizes.empty()) sizes = {1000, 10000, 100000};
  std::unique_ptr<ThreadPool> pool = jobs > 1 ? std::make_unique<ThreadPool>(jobs) : nullptr;

  for (size_t lines : sizes) {
    std::string source = modelsSource(lines);
    size_t actualLines = static_cast<size_t>(std::ranges::count(source, '\n'));
    Options o;
    o.inputs = {"bench.va"};
    o.hasSourceText = true;
    o.sourceText = source;
    o.stopAfter = Stage::Opt;  // the compiler proper; the LLVM back end is measured separately below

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
    for (size_t s = 0; s <= static_cast<size_t>(Stage::Opt); ++s) {  // the back end is reported separately
      total += best[s];
      if (s <= static_cast<size_t>(Stage::Parse)) frontEnd += best[s];
      std::cout << std::format("  {:<6} {:>9.2f} ms  {:>12.0f} lines/s\n", kStageNames[s], best[s],
                               best[s] > 0 ? actualLines / (best[s] / 1000.0) : 0.0);
    }
    double lps = actualLines / (total / 1000.0);
    std::cout << std::format("  lex+pp+parse {:>8.2f} ms  {:>12.0f} lines/s\n", frontEnd,
                             actualLines / (frontEnd / 1000.0));
    std::cout << std::format("  lex..opt {:>7.2f} ms  {:>12.0f} lines/s   peak RSS {:.1f} MiB\n", total, lps,
                             peakRssMb());
    std::cout << stats;
  }
  // ---- the LLVM back end: objects in memory, not linked ------------------------------------
  // Reported per optimisation level and thread count. This is LLVM's time for the scalar
  // kernel, the batch kernel and the setup function of every module.
  if (codegenLines != 0) {
    std::string source = modelsSource(codegenLines);
    size_t lines = static_cast<size_t>(std::ranges::count(source, '\n'));
    std::cout << std::format("LLVM back end, {} lines ({} threads available):\n", lines,
                             std::thread::hardware_concurrency());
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
        std::cout << std::format(
            "  -O{} -j {}  {:>9.2f} ms  {:>10.0f} lines/s   {} units, {:.1f} MiB of object code, {} doubles per "
            "vector\n",
            level, threads, ms, lines / (ms / 1000.0), c.objects.size(), bytes / 1048576.0, c.target.vectorWidth);
      }
  }
  return 0;
}
