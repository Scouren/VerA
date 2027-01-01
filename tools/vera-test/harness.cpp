// Files, the `//@` lines of a test, and the comparison with an expectation file (harness.h).
#include "harness.h"

#include <charconv>
#include <unistd.h>
#include <cstdlib>
#include <iostream>
#include <thread>
#include <spawn.h>
#include <sys/wait.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <fstream>
#include <sstream>

Outcome fail(std::string why) {
  return {Outcome::Fail, std::move(why)};
}

std::string readFile(const fs::path& p, bool* ok) {
  std::ifstream in(p, std::ios::binary);
  if (ok) *ok = static_cast<bool>(in);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}
void writeFile(const fs::path& p, const std::string& text) {
  std::ofstream(p, std::ios::binary) << text;
}

std::vector<std::string> splitLines(const std::string& s) {
  std::vector<std::string> lines;
  std::istringstream in(s);
  for (std::string l; std::getline(in, l);) lines.push_back(l);
  return lines;
}
std::vector<std::string> splitWords(std::string_view s) {
  std::vector<std::string> words;
  std::istringstream in{std::string(s)};
  for (std::string w; in >> w;) words.push_back(w);
  return words;
}
std::string trim(std::string_view s) {
  size_t b = s.find_first_not_of(" \t\r"), e = s.find_last_not_of(" \t\r");
  return b == std::string_view::npos ? std::string() : std::string(s.substr(b, e - b + 1));
}

// A readable description of the first difference between two texts.
std::string diffText(const std::string& expected, const std::string& actual) {
  std::vector<std::string> e = splitLines(expected), a = splitLines(actual);
  size_t i = 0;
  while (i < e.size() && i < a.size() && e[i] == a[i]) ++i;
  std::string out = std::format("    first difference at line {}:\n", i + 1);
  for (size_t k = i; k < std::min(e.size(), i + 6); ++k) out += "    - " + e[k] + "\n";
  for (size_t k = i; k < std::min(a.size(), i + 6); ++k) out += "    + " + a[k] + "\n";
  return out;
}

// ---- the test description ---------------------------------------------------------------------
TestSpec parseSpec(const std::string& source, const std::string& revision) {
  TestSpec t;
  std::vector<std::string> lines = splitLines(source);
  uint32_t lastAnnotated = 0;
  for (uint32_t ln = 0; ln < lines.size(); ++ln) {
    const std::string& line = lines[ln];
    // ---- //@ key: value   and   //@[rev] key: value
    if (size_t at = line.find("//@"); at != std::string::npos && trim(line.substr(0, at)).empty()) {
      std::string_view rest = std::string_view(line).substr(at + 3);
      std::string rev;
      if (!rest.empty() && rest[0] == '[') {
        size_t close = rest.find(']');
        rev = std::string(rest.substr(1, close - 1));
        rest = rest.substr(close + 1);
      }
      size_t colon = rest.find(':');
      if (colon == std::string_view::npos) continue;
      std::string key = trim(rest.substr(0, colon)), value = trim(rest.substr(colon + 1));
      t.any = true;
      if (key == "revisions") t.revisions = splitWords(value);
      if (!rev.empty() && rev != revision) continue;
      if (key == "check")
        t.check = value;
      else if (key == "stage")
        t.stage = value;
      else if (key == "dump")
        t.dump = value;
      else if (key == "eval")
        t.eval = value;
      else if (key == "run")
        t.run = value;
      else if (key == "stdin")
        t.input = value;
      else if (key == "exit")
        t.exitCode = std::atoi(value.c_str());
      else if (key == "args")
        for (std::string& w : splitWords(value)) t.args.push_back(std::move(w));
      continue;
    }
    // ---- //~ ERROR VA0302 text   //~^ ...   //~| ...   //~? ...   //[rev]~ ...
    {
      size_t at = line.find("//~"), p = at + 3;
      std::string annRev;
      if (at == std::string::npos) {  // revision form: //[rev]~
        at = line.find("//[");
        size_t close = at == std::string::npos ? at : line.find("]~", at);
        if (close != std::string::npos) {
          annRev = line.substr(at + 3, close - at - 3);
          p = close + 2;
        } else {
          at = std::string::npos;
        }
      }
      if (at != std::string::npos) {
        Annotation a;
        a.revision = annRev;
        uint32_t target = ln + 1;
        if (p < line.size() && line[p] == '?') {
          target = 0;
          ++p;
        } else if (p < line.size() && line[p] == '|') {
          target = lastAnnotated;
          ++p;
        } else {
          while (p < line.size() && line[p] == '^') {
            --target;
            ++p;
          }
        }
        std::vector<std::string> words = splitWords(std::string_view(line).substr(p));
        if (words.size() >= 2 && (words[0] == "ERROR" || words[0] == "WARN")) {
          a.line = target;
          a.error = words[0] == "ERROR";
          a.code = words[1];
          for (size_t w = 2; w < words.size(); ++w) a.text += (w > 2 ? " " : "") + words[w];
          lastAnnotated = target;
          t.anyAnnotation = true;
          if (a.revision.empty() || a.revision == revision) t.annotations.push_back(a);
        }
      }
    }
    // ---- // CHECK: ...
    for (auto [prefix, kind] : {std::pair{"// CHECK-NEXT:", TestSpec::Check::Next},
                                {"// CHECK-NOT:", TestSpec::Check::Not},
                                {"// CHECK:", TestSpec::Check::Plain}})
      if (size_t at = line.find(prefix); at != std::string::npos) {
        t.checks.push_back({kind, trim(line.substr(at + std::strlen(prefix)))});
        break;
      }
  }
  if (t.check.empty()) t.check = t.anyAnnotation ? "ui" : !t.checks.empty() ? "filecheck" : "golden";
  return t;
}

std::expected<Options, std::string> optionsFor(const std::string& path, const TestSpec& t) {
  std::vector<std::string> args = {"-I", "stdlib", "--verify-each",
                                   "--color=never"};  // every test verifies the IR after each pass
  if (!t.stage.empty()) args.push_back("--stop-after=" + t.stage);
  if (!t.dump.empty()) args.push_back("--dump=" + t.dump);
  args.insert(args.end(), t.args.begin(), t.args.end());
  args.push_back(path);
  return parseArgs(args);
}

std::string evalPoint(const TestSpec& t) {
  std::string p;
  for (const std::string& w : splitWords(t.eval)) p += (p.empty() ? "" : ",") + w;
  return p;
}

// ---- expectation files ------------------------------------------------------------------------
// The same text but for the 16th digit of its numbers. The expectation files are of x86-64; another processor's compiler library rounds
// some operations once where that one rounds twice (the division of complex numbers on 64-bit ARM).
[[maybe_unused]] bool sameButRounding(std::string_view a, std::string_view b) {
  while (!a.empty() && !b.empty()) {
    const size_t digit = a.find_first_of("0123456789");
    if (a.substr(0, digit) != b.substr(0, digit)) return false;
    if (digit == std::string_view::npos) return a == b;
    a.remove_prefix(digit), b.remove_prefix(digit);
    if (b.empty() || b[0] < '0' || b[0] > '9') return false;  // 0 and -0
    double x = 0.0, y = 0.0;
    const auto endA = std::from_chars(a.data(), a.data() + a.size(), x),
               endB = std::from_chars(b.data(), b.data() + b.size(), y);
    if (endB.ec != endA.ec || std::fabs(x - y) > 1e-15 * std::fabs(x)) return false;
    a.remove_prefix(static_cast<size_t>(endA.ptr - a.data())),
        b.remove_prefix(static_cast<size_t>(endB.ptr - b.data()));
  }
  return a == b;
}

Outcome compareOrBless(const Config& cfg, const fs::path& expectedPath, const std::string& actual,
                       std::set<std::string>& used, int& blessed) {
  used.insert(expectedPath.string());
  bool exists = false;
  std::string expected = readFile(expectedPath, &exists);
  if (exists && expected == actual) return {};
#ifndef __x86_64__
  if (exists && sameButRounding(expected, actual)) return {};
#endif
  if (cfg.bless) {
    writeFile(expectedPath, actual);
    ++blessed;
    return {};
  }
  if (!exists)
    return fail("    missing expectation file " + expectedPath.string() + " (run with --bless to create it)\n");
  return fail("    output differs from " + expectedPath.string() + "\n" + diffText(expected, actual) +
              "    (run with --bless to accept the new output)\n");
}

fs::path expectationPath(const fs::path& test, const std::string& revision, const std::string& kind) {
  fs::path p = test;
  p.replace_extension();
  return p.string() + (revision.empty() ? "" : "." + revision) + "." + kind;
}

// ---- programs and numbers ---------------------------------------------------------------------
bool sameValue(double got, double want, double scale, double tolerance) {
  if (std::isnan(got) || std::isnan(want)) return std::isnan(got) && std::isnan(want);
  if (std::isinf(got) || std::isinf(want)) return got == want;
  return std::fabs(got - want) <= tolerance * std::max({scale, std::fabs(got), std::fabs(want)});
}

int runInShell(const std::string& command) {
  std::string sh = "sh", option = "-c", text = command;
  char* const argv[] = {sh.data(), option.data(), text.data(), nullptr};
  pid_t pid = 0;
  int status = 0;
  if (posix_spawnp(&pid, "sh", nullptr, nullptr, argv, environ) != 0) return -1;
  while (waitpid(pid, &status, 0) < 0)
    if (errno != EINTR) return -1;
  return status;
}

int exitStatus(int waitStatus) {
  return WIFEXITED(waitStatus) ? WEXITSTATUS(waitStatus) : -1;
}

bool haveLinker() {
  static const bool have = runInShell("cc --version > /dev/null 2>&1") == 0;
  return have;
}
const Outcome kNoLinker{Outcome::Skip, "    no C compiler driver (`cc`) on PATH to link with\n"};

bool isTestSource(const fs::path& p) {
  std::string ext = p.extension().string();
  return ext == ".v" || ext == ".va" || ext == ".vams";
}

void inProcesses(size_t n, const std::function<void(size_t)>& fn) {
  static bool within = false;
  const char* asked = std::getenv("VERA_TEST_JOBS");
  const size_t jobs =
      asked ? static_cast<size_t>(std::max(1, std::atoi(asked))) : std::max(1u, std::thread::hardware_concurrency());
  size_t running = 0;
  for (size_t i = 0; i < n || running;) {
    if (i == n || running == jobs) {
      if (wait(nullptr) > 0) --running;
      continue;
    }
    std::cout.flush();
    std::fflush(nullptr);
    const pid_t pid = within ? -1 : fork();
    if (pid == 0) within = true;
    if (pid <= 0) fn(i);  // (here, too, if there can be no other process)
    if (pid == 0) {
      std::cout.flush();
      std::fflush(nullptr);
      _exit(0);
    }
    running += pid > 0;
    ++i;
  }
}
