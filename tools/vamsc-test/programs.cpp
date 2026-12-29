// Checks that build a program or a library and run it: `run`, `backend`, `osdi` and `vpi`.
#include <dlfcn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <map>
#include <optional>

#include "harness.h"
#include "kernels.h"

// Golden test of a compiled program: build an executable with the real driver, run it
// with the `//@ run:` arguments and compare what it prints. It is run a second time with
// --batch, where the runtime drives many instances with varied inputs through the SIMD
// batch kernel and checks every one of them against the single-instance kernel.
Outcome runProgram(const Config& cfg, const fs::path& path, const TestSpec& t, const std::string& rev,
                   std::set<std::string>& used, int& blessed) {
  if (!haveLinker()) return kNoLinker;
  auto options = optionsFor(path.string(), t);
  if (!options) return fail("    bad arguments: " + options.error() + "\n");
  fs::path dir = fs::temp_directory_path() / std::format("vamsc-test-{}", getpid());
  fs::create_directories(dir);
  options->stopAfter = Stage::Emit;
  options->emit = EmitKind::Executable;
  options->output = (dir / "model").string();
  std::string out, err;
  if (runCompiler(*options, out, err) != 0) return fail("    cannot build the executable:\n" + err);
  std::string args;
  for (const std::string& w : splitWords(t.run)) args += " '" + w + "'";
  for (const char* mode : {"", " --batch 37"}) {
    std::string run =
        std::format("{0}/model{1}{2} > {0}/out{3}.txt 2> {0}/err.txt", dir.string(), mode, args, *mode ? "-batch" : "");
    if (std::system(run.c_str()) != 0)
      return fail(std::string("    the compiled program failed") + (*mode ? " in batch mode" : "") + ":\n" +
                  readFile(dir / "err.txt"));
  }
  std::string text = readFile(dir / "out.txt");
  fs::remove_all(dir);
  return compareOrBless(cfg, expectationPath(path, rev, "run.golden"), text, used, blessed);
}

// Differential test of the LLVM back end: build an executable with the real driver,
// run it at the test point, and compare every output with the AMIR interpreter. The
// program is run twice: once through the scalar kernel, and once with --batch, where the
// runtime also checks every instance of the SIMD batch kernel against the scalar one.
Outcome runBackend(const fs::path& path, const TestSpec& t) {
  if (!haveLinker()) return kNoLinker;
  auto options = optionsFor(path.string(), t);
  if (!options) return fail("    bad arguments: " + options.error() + "\n");
  options->stopAfter = Stage::Opt;
  Compilation c(*options);
  runPipeline(c, nullptr);
  if (c.diags.hasErrors()) return fail("    does not compile\n");
  bool any = false;
  for (const AmirModule& m : c.amir.modules) {
    if (contributionCount(m) == 0) continue;
    auto point = parseEvalPoint(m, c.strings, evalPoint(t));
    if (!point) continue;
    if (!m.flows.empty() || !amirKernelGap(m).empty()) continue;  // compared below only
    any = true;
    std::string name(c.strings.str(m.name));
    fs::path dir = fs::temp_directory_path() / std::format("vamsc-test-{}", getpid());
    fs::create_directories(dir);
    Options build = *options;
    build.stopAfter = Stage::Emit;
    build.emit = EmitKind::Executable;
    build.top = name;
    build.output = (dir / "model").string();
    std::string out, err;
    if (runCompiler(build, out, err) != 0) return fail("    cannot build the executable:\n" + err);
    std::string nodesPoint;
    for (const std::string& w : splitWords(t.eval)) nodesPoint += " '" + w + "'";
    auto nodesRun = [&](bool batch) {  // scalar: eval_nodes; batch: eval_nodes_batch, instance 0
      return std::format("{0}/model --raw --nodes{1}{2} > {0}/nodes{3}.txt 2> {0}/err.txt", dir.string(),
                         batch ? " --batch 37" : "", nodesPoint, batch ? "-batch" : "");
    };

    // The node form of the same executable (eval_nodes, and eval_nodes_resist and the
    // batch kernel against it inside the program). With a ddt() that is an unknown it is
    // compared with the interpreter below only.
    for (bool batch : {false, true}) {
      int status = exitStatus(std::system(nodesRun(batch).c_str()));
      if (status != 0)
        return fail(std::format("    `--nodes{}` failed with status {}:\n{}", batch ? " --batch" : "", status,
                                readFile(dir / "err.txt")));
      const std::string nodes = readFile(dir / (batch ? "nodes-batch.txt" : "nodes.txt"));
      if (!netsOnly(nodes, m)) continue;
      std::string bad =
          compareNodeForm(nodeReference(m, *point), nodes, 1.0, batch ? "node form, batch kernel" : "node form");
      if (!bad.empty()) return fail(bad);
    }
    fs::remove_all(dir);
  }
  // eval_point and eval_nodes of every module of the file against the reference interpreter.
  {
    fs::path dir = fs::temp_directory_path() / std::format("vamsc-test-{}", getpid());
    fs::create_directories(dir);
    MachineComparison cmp = kernelVsMachine(*options, t.eval, dir);
    fs::remove_all(dir);
    if (!cmp.failure.empty()) return fail("    compiled kernels against the interpreter:\n" + cmp.failure);
    for (const std::string& gap : cmp.gaps) return fail("    the kernels cannot compile " + gap + "\n");
    if (cmp.modules == 0) return fail("    no module was compared with the interpreter\n");
    any = true;
  }
  // A source with a testbench (`//!` lines): the executable runs it and prints what
  // `vamsc --run` prints, byte for byte, with the same exit status.
  if (readFile(path).find("//!") != std::string::npos) {
    std::vector<std::string> runArgs = {"-I", "stdlib", "--color=never", "--run", path.string()};
    auto run = parseArgs(runArgs);
    if (!run) return fail("    " + run.error() + "\n");
    std::string runOut, runErr;
    int runStatus = runCompiler(*run, runOut, runErr);
    fs::path dir = fs::temp_directory_path() / std::format("vamsc-test-tb-{}", getpid());
    fs::create_directories(dir);
    std::vector<std::string> buildArgs = {
        "-I", "stdlib", "--color=never", "--emit=exe", "-o", (dir / "model").string(), path.string()};
    auto build = parseArgs(buildArgs);
    std::string out, err;
    if (!build || runCompiler(*build, out, err) != 0) return fail("    cannot build the testbench executable:\n" + err);
    int status = exitStatus(std::system(std::format("cd '{0}' && ./model > out.txt 2> err.txt", dir.string()).c_str()));
    std::string exeOut = readFile(dir / "out.txt"), exeErr = readFile(dir / "err.txt");
    fs::remove_all(dir);
    if (status != runStatus || exeOut != runOut || exeErr != runErr)
      return fail(
          std::format("    the testbench executable (status {}) differs from `vamsc --run` (status {}):\n--- "
                      "executable\n{}{}--- --run\n{}{}",
                      status, runStatus, exeOut, exeErr, runOut, runErr));
  }
  return any ? Outcome{} : fail("    no module accepted the `//@ eval:` point\n");
}

// OSDI: the real driver builds `<name>.osdi`, and the OSDI host (tests/host/osdi_host.c)
// loads it with dlopen and drives it through the OSDI interface alone, as a simulator
// would. Two checks, either or both:
//   //@ eval: a=0.6 c=0 is=2e-14 inst.$mfactor=2
//       node voltages, model parameters, `inst.` instance parameters. The residuals,
//       charges and Jacobian the host loads are compared with the AMIR interpreter; the
//       host also checks the rest of the interface against itself (its exit status).
//   //@ run: --describe          with //@ exit: N
//       the host's arguments for a golden run: stdout must equal <stem>.osdi.golden.
// An OSDI device has no unknown for the flow of a branch that the card alone makes a source of flow or a
// short: eliminates from the node form `want` the flows (rows from `nets` on) without an entry in `lines`.
// A source: flow - f(x) = 0 is solved for the flow; a short (no derivative by its own flow) adds nothing
// to its nodes. `point`: the evaluation's words; the flows' are in order.
void withoutFlows(std::vector<std::pair<std::string, double>>& want, const std::vector<std::string>& lines,
                  const std::vector<std::string>& point, size_t nets) {
  auto value = [&](const std::string& key) {
    for (const auto& [k, v] : want)
      if (k == key) return v;
    return 0.0;
  };
  auto has = [](const auto& list, const std::string& start, auto&& text) {
    return std::ranges::any_of(list, [&](const auto& e) { return text(e).starts_with(start); });
  };
  auto line = [](const std::string& l) {
    return l;
  };
  auto key = [](const auto& e) {
    return e.first + " ";
  };
  std::vector<double> given;
  for (const std::string& w : point)
    if (size_t eq = w.find('='); eq != std::string::npos && w.find('(') < eq)
      given.push_back(std::strtod(w.c_str() + eq + 1, nullptr));
  bool any = false;
  for (size_t f = 0; f < given.size(); ++f) {
    const std::string name = std::to_string(nets + f);
    if (has(lines, "JR " + name + " ", line) || !has(want, "JR " + name + " ", key)) continue;
    any = true;
    const double own = value("JR " + name + " " + name), left = value("R " + name);
    std::vector<std::pair<std::string, double>> out;
    auto gain = [&](const std::string& row, const std::string& col) {
      return own == 0.0 ? 0.0 : -value("JR " + row + " " + name) * value("JR " + name + " " + col) / own;
    };
    for (const auto& [k, v] : want) {
      std::vector<std::string> w = splitWords(k);
      if (w[1] == name) {
        if (w.size() == 2) out.emplace_back(k, 0.0);
      } else if (w.size() == 2) {
        out.emplace_back(k,
                         w[0] == "R" ? v - value("JR " + w[1] + " " + name) * (own == 0.0 ? given[f] : left / own) : v);
      } else if (w[2] != name) {
        out.emplace_back(k, w[0] == "JR" ? v + gain(w[1], w[2]) : v);
      }
    }
    for (const std::string& l : lines)  // the entries that only the elimination makes
      if (std::vector<std::string> w = splitWords(l); w[0] == "JR" && !has(out, "JR " + w[1] + " " + w[2] + " ", key))
        out.emplace_back("JR " + w[1] + " " + w[2], gain(w[1], w[2]));
    want = std::move(out);
  }
  if (any)  // in the library's order
    std::ranges::stable_sort(want, {}, [&](const auto& e) {
      return std::ranges::find_if(lines, [&](const std::string& l) { return l.starts_with(e.first + " "); }) -
             lines.begin();
    });
}

Outcome runOsdi(const Config& cfg, const fs::path& path, const TestSpec& t, const std::string& rev,
                std::set<std::string>& used, int& blessed) {
  if (!haveLinker()) return kNoLinker;
  std::string host;
  if (const char* env = std::getenv("VAMSC_OSDI_HOST")) host = env;
#ifdef VAMS_OSDI_HOST
  if (host.empty()) host = VAMS_OSDI_HOST;
#endif
  if (host.empty() || !fs::exists(host))
    return fail("    cannot find the OSDI host `" + host +
                "` (built from tests/host/osdi_host.c; set $VAMSC_OSDI_HOST)\n");
  auto options = optionsFor(path.string(), t);
  if (!options) return fail("    bad arguments: " + options.error() + "\n");
  fs::path dir = fs::temp_directory_path() / std::format("vamsc-test-{}", getpid());
  fs::create_directories(dir);
  struct Cleanup {
    fs::path dir;
    ~Cleanup() {
      std::error_code ignored;
      fs::remove_all(dir, ignored);
    }
  } cleanup{dir};
  Options build = *options;
  build.stopAfter = Stage::Emit;
  build.emit = EmitKind::Osdi;
  build.output = (dir / "model.osdi").string();
  std::string out, err;
  if (runCompiler(build, out, err) != 0) return fail("    cannot build the OSDI library:\n" + err);

  if (!t.eval.empty()) {
    options->stopAfter = Stage::Opt;
    Compilation c(*options);
    runPipeline(c, nullptr);
    if (c.diags.hasErrors()) return fail("    does not compile\n");
    // `inst.` words are instance parameters: they override the model's value, and
    // inst.$mfactor multiplies everything the device adds to the circuit.
    std::string modelPoint, hostArgs;
    std::vector<std::pair<std::string, double>> instance;
    double mfactor = 1.0;
    for (const std::string& w : splitWords(t.eval)) {
      hostArgs += " '" + w + "'";
      size_t eq = w.find('=');
      if (w.find('(') < eq || w.starts_with("ddt"))
        continue;  // a branch flow or an implicit unknown: a node of the node form only
      if (!w.starts_with("inst.") || eq == std::string::npos) {
        modelPoint += (modelPoint.empty() ? "" : ",") + w;
        continue;
      }
      double value = std::strtod(w.c_str() + eq + 1, nullptr);
      if (w.substr(5, eq - 5) == "$mfactor")
        mfactor = value;
      else
        instance.emplace_back(w.substr(5, eq - 5), value);
    }
    bool any = false;
    for (const AmirModule& m : c.amir.modules) {
      if (contributionCount(m) == 0) continue;
      auto point = parseEvalPoint(m, c.strings, modelPoint);
      if (!point) continue;
      any = true;
      for (const auto& [name, value] : instance) {
        bool found = false;
        for (size_t i = 0; i < m.params.size(); ++i)
          if (c.strings.str(m.params[i]) == name) point->params[i] = value, found = true;
        if (!found)
          return fail("    `inst." + name + "` is not a parameter of module `" + std::string(c.strings.str(m.name)) +
                      "`\n");
      }
      std::string run = std::format("'{0}' '{1}/model.osdi' --raw --device '{2}'{3} > '{1}/out.txt' 2> '{1}/err.txt'",
                                    host, dir.string(), c.strings.str(m.name), hostArgs);
      if (int status = exitStatus(std::system(run.c_str())); status != 0)
        return fail(std::format("    the OSDI host failed with status {}:\n{}", status, readFile(dir / "err.txt")));
      if (const std::string nodes = readFile(dir / "out.txt");
          m.flows.empty() && amirKernelGap(m).empty() && netsOnly(nodes, m)) {
        if (std::string bad = compareNodeForm(nodeReference(m, *point), nodes, mfactor, "OSDI library"); !bad.empty())
          return fail(bad);
        continue;
      }
      // Branch flows or implicit unknowns: the contract library's node form.
      auto want = nodeFormFromLibrary(*options, std::string(c.strings.str(m.name)), splitWords(t.eval), dir);
      if (!want) return fail("    " + want.error() + "\n");
      std::vector<std::string> lines = splitLines(readFile(dir / "out.txt"));
      withoutFlows(*want, lines, splitWords(t.eval), m.nets.size());
      if (lines.size() != want->size())
        return fail(
            std::format("    the OSDI host printed {} values, the node form has {}\n", lines.size(), want->size()));
      for (size_t i = 0; i < lines.size(); ++i) {
        const auto& [key, value] = (*want)[i];
        size_t cut = lines[i].rfind(' ');
        double got = std::strtod(lines[i].c_str() + cut + 1, nullptr);
        if (lines[i].substr(0, cut) != key || !sameValue(got, value, 0.0))
          return fail(std::format("    OSDI library: `{}`, the node form has `{} {:.17g}`\n", lines[i], key, value));
      }
    }
    if (!any) return fail("    no module accepted the `//@ eval:` point\n");
  }
  if (!t.run.empty()) {
    std::string args;
    for (const std::string& w : splitWords(t.run)) args += " '" + w + "'";
    std::string run =
        std::format("'{0}' '{1}/model.osdi'{2} > '{1}/out.txt' 2> '{1}/err.txt'", host, dir.string(), args);
    int status = exitStatus(std::system(run.c_str())), want = t.exitCode >= 0 ? t.exitCode : 0;
    if (status != want)
      return fail(std::format("    the OSDI host exited with status {} (expected {}):\n{}{}", status, want,
                              readFile(dir / "out.txt"), readFile(dir / "err.txt")));
    return compareOrBless(cfg, expectationPath(path, rev, "osdi.golden"), readFile(dir / "out.txt"), used, blessed);
  }
  return t.eval.empty() ? fail("    a `check: osdi` test needs `//@ eval:` or `//@ run:`\n") : Outcome{};
}

// ---- VPI applications (tests/vpi/) ---------------------------------------------------------------
//   //@ check: vpi
//   //@ run: app.c [more.c]       the applications, beside the design, each built as a shared library
//   //@ args: --top t            more arguments of `vamsc --run` (`{here}`: the test's directory)
// The design runs in a scratch directory under the vamsc binary with --vpi=<each library>;
// its standard output, then its standard error after `--- stderr ---`, must equal
// <name>.out.golden (paths below the project root are written relative to it). Then the same of
// the program of `--emit=exe --vpi=<each library>`, run elsewhere.
Outcome runVpi(const Config& cfg, const fs::path& path, const TestSpec& t, const std::string& rev,
               std::set<std::string>& used, int& blessed) {
  static int compilerAvailable = -1;
  if (compilerAvailable < 0) compilerAvailable = std::system("cc --version > /dev/null 2>&1") == 0;
  if (!compilerAvailable)
    return {Outcome::Skip, "    no C compiler driver (`cc`) on PATH to build the VPI application\n"};
  std::string vamsc;
  if (const char* env = std::getenv("VAMSC")) vamsc = env;
#ifdef VAMS_VAMSC
  if (vamsc.empty()) vamsc = VAMS_VAMSC;
#endif
  if (vamsc.empty() || !fs::exists(vamsc)) return fail("    cannot find the vamsc binary (set $VAMSC)\n");
  if (t.run.empty()) return fail("    a `check: vpi` test names its applications with `//@ run: app.c`\n");
  fs::path root = fs::current_path();
  fs::path dir = fs::temp_directory_path() / std::format("vamsc-test-vpi-{}", getpid());
  fs::remove_all(dir);
  fs::create_directories(dir);
  struct Cleanup {
    fs::path dir;
    ~Cleanup() {
      std::error_code ignored;
      fs::remove_all(dir, ignored);
    }
  } cleanup{dir};
  std::string libs;
  for (const std::string& app : splitWords(t.run)) {
    fs::path src = root / path.parent_path() / app;
    fs::path lib = dir / (fs::path(app).stem().string() + ".so");
    std::string build = std::format(
        "cc -std=c99 -Wall -Wno-pedantic -shared -fPIC -I '{0}/include/vams/vpi' -I '{1}' '{2}' -o '{3}' > "
        "'{4}/cc.txt' 2>&1",
        root.string(), (root / path.parent_path()).string(), src.string(), lib.string(), dir.string());
    if (std::system(build.c_str()) != 0) return fail("    cannot build " + app + ":\n" + readFile(dir / "cc.txt"));
    libs += " '--vpi=" + lib.string() + "'";
  }
  std::string args, keys;  // keys: what a program has to be given again
  for (std::string a : t.args) {
    // `{here}` is the test's directory (the run is in a scratch directory): `--vpi-testbench={here}/app.c`.
    for (size_t at; (at = a.find("{here}")) != std::string::npos;)
      a.replace(at, 6, (root / path.parent_path()).string());
    args += " '" + a + "'";
    if (a.starts_with("--protect-")) keys += " '" + a + "'";
  }
  const fs::path away = dir / "away";
  fs::create_directories(away);
  const std::string compiler = std::format("cd '{0}' && '{1}' --color=never{2}{3} '{4}'", dir.string(), vamsc, args,
                                           libs, (root / path).string());
  for (const auto& [name, cmd] :
       {std::pair<std::string, std::string>{"", compiler + " --run"},
        {"the compiled program: ",
         std::format(
             "{} --emit=exe -o '{}/program' 2> cc.txt || {{ s=$?; cat cc.txt >&2; exit $s; }}; cd '{}' && ./program{}",
             compiler, away.string(), away.string(), keys)}}) {
    int status = exitStatus(
            std::system(std::format("({}) > '{}/out.txt' 2> '{}/err.txt'", cmd, dir.string(), dir.string()).c_str())),
        want = t.exitCode >= 0 ? t.exitCode : 0;
    std::string out = readFile(dir / "out.txt"), err = readFile(dir / "err.txt");
    if (status != want)
      return fail(std::format("    {}exited with status {} (expected {}):\n{}{}", name, status, want, out, err));
    std::string text = out + (err.empty() ? "" : "--- stderr ---\n" + err);
    for (std::string prefix : {dir.string() + "/", root.string() + "/"})
      for (size_t at; (at = text.find(prefix)) != std::string::npos;) text.erase(at, prefix.size());
    Config judged = cfg;
    judged.bless = cfg.bless && name.empty();
    if (Outcome o = compareOrBless(judged, expectationPath(path, rev, "out.golden"), text, used, blessed);
        o.kind != Outcome::Pass)
      return fail("    " + name + "\n" + o.detail);
  }
  return {};
}
