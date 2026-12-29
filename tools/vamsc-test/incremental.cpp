// The scripts of tests/incremental/: edits of a session, and which queries each makes run again.
#include <algorithm>
#include <map>

#include "harness.h"
#include "vams/driver/session.h"

// ---- incremental scripts ------------------------------------------------------------------------
//   #@ args: -x verilog-a        compiler arguments (optional, before the first step)
//   === file main.va             sets the text of a file; the first file is the root
//   ...text...
//   === build                    builds, then checks the assertions that follow:
//   ran: tokens module_amir=1    these queries executed (optionally: exactly N times)
//   not-ran: module_amir         these queries did not execute at all
//   errors: 0                    number of errors reported
//   output: text                 the dump contains this text
//   diag: text                   the diagnostics contain this text
Outcome runIncremental(const fs::path& path) {
  std::vector<std::string> lines = splitLines(readFile(path));
  std::vector<std::string> args = {"-I", "stdlib", "--verify-each"};
  size_t i = 0;
  for (const std::string& line : lines) {  // `#@ args:` may appear anywhere before the first step
    if (line.starts_with("===")) break;
    size_t colon = line.find(':');
    if (line.starts_with("#@") && colon != std::string::npos && trim(line.substr(2, colon - 2)) == "args")
      for (std::string& w : splitWords(line.substr(colon + 1))) args.push_back(std::move(w));
  }
  std::unique_ptr<IncrementalSession> session;
  std::string root;
  std::vector<std::pair<std::string, std::string>> pending;  // file edits not yet applied
  int step = 0;
  while (i < lines.size()) {
    std::string header = trim(lines[i++]);
    if (header.empty() || header[0] == '#') continue;
    if (header.starts_with("=== file ")) {
      std::string name = trim(header.substr(9)), text;
      for (; i < lines.size() && !lines[i].starts_with("==="); ++i) text += lines[i] + "\n";
      if (root.empty()) root = name;
      pending.emplace_back(name, text);
      continue;
    }
    if (header != "=== build") return fail("    unknown script line: " + header + "\n");
    ++step;
    if (!session) {
      std::vector<std::string> a = args;
      a.push_back(root);
      auto options = parseArgs(a);
      if (!options) return fail("    bad arguments: " + options.error() + "\n");
      options->hasSourceText = true;
      for (auto& [name, text] : pending)
        if (name == root) options->sourceText = text;
      session = std::make_unique<IncrementalSession>(*options);
    }
    for (auto& [name, text] : pending) session->setSource(name, text);
    pending.clear();
    BuildResult r = session->build(RenderOptions{});
    for (; i < lines.size() && !lines[i].starts_with("==="); ++i) {
      std::string line = trim(lines[i]);
      if (line.empty() || line[0] == '#') continue;
      size_t colon = line.find(':');
      std::string key = trim(line.substr(0, colon)),
                  value = colon == std::string::npos ? "" : trim(line.substr(colon + 1));
      auto where = [&] {
        return std::format("    build {} (re-ran: {}): ", step, r.ranSummary());
      };
      if (key == "errors") {
        if (r.errors != static_cast<uint32_t>(std::atoi(value.c_str())))
          return fail(where() + std::format("{} error(s), expected {}\n{}", r.errors, value, r.diagnostics));
      } else if (key == "output") {
        if (r.output.find(value) == std::string::npos)
          return fail(where() + "output does not contain `" + value + "`\n" + r.output);
      } else if (key == "diag") {
        if (r.diagnostics.find(value) == std::string::npos)
          return fail(where() + "diagnostics do not contain `" + value + "`\n" + r.diagnostics);
      } else if (key == "ran" || key == "not-ran") {
        for (const std::string& w : splitWords(value)) {
          size_t eq = w.find('=');
          std::string kind = w.substr(0, eq);
          auto it = std::ranges::find(kQueryNames, kind);
          if (it == std::end(kQueryNames)) return fail("    unknown query kind `" + kind + "`\n");
          uint32_t n = r.stats.executed[it - std::begin(kQueryNames)];
          if (key == "not-ran" && n != 0)
            return fail(where() + std::format("`{}` ran {} time(s), expected not to run\n", kind, n));
          if (key == "ran" && eq == std::string::npos && n == 0) return fail(where() + "`" + kind + "` did not run\n");
          if (key == "ran" && eq != std::string::npos && n != static_cast<uint32_t>(std::atoi(w.c_str() + eq + 1)))
            return fail(where() + std::format("`{}` ran {} time(s), expected {}\n", kind, n, w.substr(eq + 1)));
        }
      } else {
        return fail("    unknown assertion: " + line + "\n");
      }
    }
  }
  return step ? Outcome{} : fail("    script has no `=== build` step\n");
}
