// Fuzz target for the whole compiler.
//
// The first input byte chooses the language and how far the pipeline runs, so one
// target covers the lexer, the preprocessor, the parser and the full pipeline:
//     byte & 3        language: 0 Verilog, 1 Verilog-A, else Verilog-AMS
//     (byte >> 2) & 3 stop after: 0 lex, 1 preprocess, 2 parse, 3 everything (object code)
//     byte & 0x33 == 0x30: Verilog as the driver runs it (runCompiler): --run, then --emit=rtlil
// The rest is the source text. Building with -DVAMS_FUZZ_STAGE=<0..4> pins the stage
// instead, which is how the per-stage targets (vamsc-fuzz-lex, -pp, -parse, -full, -run) are made.
//
// What must hold for every input, however broken:
//   * no crash, no hang, no sanitizer report;
//   * the syntax tree passes verifyAst;
//   * no IR verifier failure (VA0901) and no internal compiler error; the bound design, its
//     static schedule and the netlist hold what --verify-each checks;
//   * every diagnostic renders in all three formats.
//
// Two ways to run it:
//   * coverage-guided, with clang:   cmake -DVAMS_FUZZ=ON -DCMAKE_CXX_COMPILER=clang++ ..
//                                    ./vamsc-fuzz tests/fuzz/corpus        (all stages)
//                                    ./vamsc-fuzz-parse tests/fuzz/corpus  (one stage)
//   * everywhere, deterministic:     ./vamsc-fuzz-smoke --root . --iterations 2000
//     (a built-in mutator over the test sources; part of check.sh)
#include <unistd.h>

#include <cstring>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

#include "vams/simd/kernels.h"
#include "vams/driver/compilation.h"

using namespace vams;

namespace {
// A Verilog source the way `vamsc --run` and `vamsc --emit=rtlil` take it: elaborated, bound,
// planned, simulated for a while, written as a netlist. In a directory of its own: a design may
// write files (one that names another directory is left out).
void throughTheDriver(const std::string& text) {
  if (text.find("\"/") != std::string::npos || text.find("..") != std::string::npos) return;
  static const struct Scratch {
    std::filesystem::path home = std::filesystem::current_path(),
                          path = std::filesystem::temp_directory_path() / ("vamsc-fuzz-" + std::to_string(getpid()));
    Scratch() { std::filesystem::create_directories(path); }
    ~Scratch() {
      std::error_code ignored;
      std::filesystem::remove_all(path, ignored);
    }
  } scratch;
  std::filesystem::current_path(scratch.path);
  Options o;
  o.inputs = {"fuzz.v"};
  o.hasSourceText = true;
  o.sourceText = text + "\nmodule fuzz_ends_it; initial #300 $finish; endmodule\n";
  o.languageSet = true;
  o.language = Language::Verilog;
  o.includeDirs = {(scratch.home / "stdlib").string()};
  o.passes.verifyEach = true;
  o.eventBudget = 200'000;
  for (bool run : {true, false}) {
    o.run = run;
    o.emit = run ? EmitKind::None : EmitKind::Rtlil;
    std::string out, err;
    const int status = runCompiler(o, out, err);
    check(status >= 0 && status != 70 && err.find("internal error") == std::string::npos &&
              err.find("VA0901") == std::string::npos,
          "fuzz: an internal error behind the driver");
  }
  std::filesystem::current_path(scratch.home);
}
}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  if (size == 0) return 0;
  uint8_t selector = data[0];
#ifdef VAMS_FUZZ_STAGE
  const bool driver = VAMS_FUZZ_STAGE == 4;
#else
  const bool driver = (selector & 0x33) == 0x30;
#endif
  if (driver) {
    throughTheDriver(std::string(reinterpret_cast<const char*>(data + 1), size - 1));
    return 0;
  }
  Options o;
  o.inputs = {"fuzz.vams"};
  o.hasSourceText = true;
  o.sourceText.assign(reinterpret_cast<const char*>(data + 1), size - 1);
  o.languageSet = true;
  o.language = (selector & 3) == 0   ? Language::Verilog
               : (selector & 3) == 1 ? Language::VerilogA
                                     : Language::VerilogAMS;
  static constexpr Stage stops[] = {Stage::Lex, Stage::Preprocess, Stage::Parse, Stage::Emit};
#ifdef VAMS_FUZZ_STAGE
  o.stopAfter = stops[VAMS_FUZZ_STAGE & 3];
#else
  o.stopAfter = stops[(selector >> 2) & 3];
#endif
  o.emit = EmitKind::StaticLib;        // through the LLVM back end to object code (not linked)
  o.codegen.optLevel = selector >> 7;  // -O0 or -O1: fast, and both pipelines get exercised
  o.codegen.freezeParams = (selector & 0x40) != 0;
  o.passes.verifyEach = true;
  o.includeDirs = {"stdlib"};

  Compilation c(o);
  runPipeline(c, nullptr);

  if (c.lastStage >= static_cast<int>(Stage::Preprocess))
    check(c.tokens.size() != 0 && c.tokens.kind(c.tokens.size() - 1) == TokenKind::Eof,
          "fuzz: the token stream does not end with Eof");
  if (c.lastStage >= static_cast<int>(Stage::Parse))
    check(verifyAst(c.ast, c.tokens.size()).has_value(), "fuzz: the parser produced an invalid tree");
  for (const Diagnostic& d : c.diags.all())
    check(d.id != DiagId::IrVerifyFailed && d.id != DiagId::BackendFailed,
          "fuzz: IR verification or code generation failed");
  {  // the SIMD kernels must not change what the lexer produces
    SourceManager sm;
    FileId file = sm.addVirtualFile("fuzz", o.sourceText);
    DiagSink d1, d2;
    RawTokens fast, reference;
    std::string best = simd::kernels().name;
    lex(sm, file, d1, fast);
    simd::selectKernels("scalar");
    lex(sm, file, d2, reference);
    simd::selectKernels(best);
    check(fast.size() == reference.size() && d1.all().size() == d2.all().size() &&
              std::memcmp(fast.toks.col<RawTokens::Kind>(), reference.toks.col<RawTokens::Kind>(), fast.size()) == 0 &&
              std::memcmp(fast.toks.col<RawTokens::Offset>(), reference.toks.col<RawTokens::Offset>(),
                          size_t(fast.size()) * 4) == 0,
          "fuzz: the SIMD lexer disagrees with the scalar reference");
  }
  DiagContext ctx{c.sm, &c.tokens};
  std::vector<Diagnostic> ds = c.diags.all();
  sortDiagnostics(ds, ctx);
  std::string sink;
  for (ErrorFormat f : {ErrorFormat::Human, ErrorFormat::Json, ErrorFormat::Short})
    renderDiagnostics(ds, ctx, RenderOptions{f, false}, sink);
  return 0;
}

#ifdef VAMS_FUZZ_STANDALONE
namespace {

struct Rng {  // xorshift64*: deterministic, so a failing iteration can be reproduced from its number
  uint64_t s;
  uint64_t next() {
    s ^= s >> 12;
    s ^= s << 25;
    s ^= s >> 27;
    return s * 0x2545F4914F6CDD1Dull;
  }
  size_t below(size_t n) { return n ? static_cast<size_t>(next() % n) : 0; }
};

std::string mutate(std::string text, const std::vector<std::string>& corpus, const std::vector<std::string>& dictionary,
                   Rng& rng) {
  for (size_t round = 1 + rng.below(4); round > 0; --round) {
    size_t at = rng.below(text.size() + 1);
    switch (rng.below(7)) {
      case 0:  // flip a byte
        if (!text.empty()) text[rng.below(text.size())] = static_cast<char>(rng.next());
        break;
      case 1:  // delete a range
        if (!text.empty()) text.erase(at % text.size(), rng.below(24));
        break;
      case 2:  // duplicate a range
        if (!text.empty()) text.insert(at, text.substr(rng.below(text.size()), rng.below(40)));
        break;
      case 3:  // insert a token from the language's own dictionary
        text.insert(at, " " + dictionary[rng.below(dictionary.size())] + " ");
        break;
      case 4:  // splice in a piece of another test
        if (const std::string& other = corpus[rng.below(corpus.size())]; !other.empty())
          text.insert(at, other.substr(rng.below(other.size()), rng.below(80)));
        break;
      case 5:  // truncate
        text.resize(at);
        break;
      case 6:  // deep nesting
        text.insert(at, std::string(rng.below(300), "([{"[rng.below(3)]));
        break;
    }
  }
  return text;
}

}  // namespace

int main(int argc, char** argv) {
  std::string root = ".";
  size_t iterations = 2000;
  uint64_t seed = 1;
  for (int i = 1; i + 1 < argc; i += 2) {
    std::string a = argv[i];
    if (a == "--root")
      root = argv[i + 1];
    else if (a == "--iterations")
      iterations = std::strtoull(argv[i + 1], nullptr, 10);
    else if (a == "--seed")
      seed = std::strtoull(argv[i + 1], nullptr, 10);
  }
  std::filesystem::current_path(root);
  // Inputs read the standard input ($fgetc, `-`): they find its end, not whatever this was started with, which may never end.
  if (!std::freopen("/dev/null", "r", stdin)) return 2;

  // Seeds: every test source and standard header. Dictionary: every keyword, operator,
  // directive and built-in, taken from the same tables the compiler is built from.
  std::vector<std::string> corpus, dictionary;
  for (const char* dir : {"tests", "stdlib"})
    for (const auto& entry : std::filesystem::recursive_directory_iterator(dir)) {
      std::string ext = entry.path().extension().string();
      if (!entry.is_regular_file() || (ext != ".v" && ext != ".va" && ext != ".vams")) continue;
      std::ifstream in(entry.path(), std::ios::binary);
      std::ostringstream ss;
      ss << in.rdbuf();
      corpus.push_back(ss.str());
    }
  std::ranges::sort(corpus);  // (a directory has no order of its own: the same seed is to give the same inputs)
  for (const TokenInfo& t : kTokenInfo)
    if (!t.spelling.empty()) dictionary.emplace_back(t.spelling);
  for (const std::string_view directive : kDirectives) dictionary.push_back("`" + std::string(directive));
  for (const BuiltinInfo& b : kBuiltins) dictionary.emplace_back(b.spelling);
  if (corpus.empty()) {
    std::cerr << "vamsc-fuzz-smoke: no seed files under " << root << "/tests\n";
    return 2;
  }

  auto run = [](uint8_t selector, const std::string& text) {
    std::string input(1, static_cast<char>(selector));
    input += text;
    LLVMFuzzerTestOneInput(reinterpret_cast<const uint8_t*>(input.data()), input.size());
  };
  for (const std::string& text : corpus)
    for (uint8_t selector : {0x0C, 0x0D, 0x0E, 0x30})
      run(selector, text);  // every seed, in all three languages, and through the driver as Verilog
  Rng rng{seed * 0x9E3779B97F4A7C15ull + 1};
  for (size_t i = 0; i < iterations; ++i) {
    const std::string& base = corpus[rng.below(corpus.size())];
    run(static_cast<uint8_t>(rng.next()), mutate(base, corpus, dictionary, rng));
  }
  std::cout << "fuzz smoke: " << corpus.size() << " seeds x 3 languages and the driver + " << iterations
            << " mutated inputs (seed " << seed << "), no failures\n";
  return 0;
}
#endif
