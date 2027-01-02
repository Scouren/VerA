#include "vams/driver/options.h"

#include <algorithm>
#include <charconv>
#include <format>
#include <ranges>

namespace vams {

namespace {
constexpr std::string_view kPassNames[] = {
// not kPasses: that has the passes, which a digital program with VPI does without
#define PASS(name, cli, enabled) cli,
#include "vams/defs/passes.def"
};
}  // namespace
bool isPassName(std::string_view name) {
  return std::ranges::contains(kPassNames, name);
}

std::string usageText() {
  std::string s =
      "vera - a compiler for Verilog, Verilog-A and Verilog-AMS\n\n"
      "usage: vera [options] file...\n\n"
      "language (one driver, three languages; default from the file extension):\n"
      "  -x <language>, --language=<language>   verilog (.v), verilog-a (.va) or verilog-ams (.vams)\n"
      "                         the aliases vlogc and vac default to verilog / verilog-a\n"
      "  -I <dir>               add an include directory\n"
      "  -D <name>[=<value>]    define a macro\n"
      "  --top=<module>         elaborate from this module (Verilog: [<library>.]<cell>[:config])\n\n"
      "pipeline:\n"
      "  --stop-after=<stage>   ";
  for (size_t i = 0; i < kNumStages; ++i) s += std::string(i ? " | " : "") + std::string(kStageNames[i]);
  s += "\n  --dump=<what>          print an intermediate form and stop after its stage:\n";
  for (const DumpInfo& d : kDumps)
    s += "                           " + std::string(d.name) + std::string(10 - d.name.size(), ' ') +
         std::string(d.what) + "\n";
  s += "  --passes=<a,b,..>      run exactly these AMIR passes (none = no passes):";
  for (std::string_view p : kPassNames) s += " " + std::string(p);
  s +=
      "\n  --dump-after=<pass>    print the AMIR right after a pass\n"
      "  --verify-each          verify the IR after every stage and pass\n"
      "  --eval=<n=v,...>       evaluate the analog model at net potentials / parameter values\n"
      "  --run                  run the testbench in the source's `//!` lines on the reference\n"
      "                         interpreter and print its transcript (docs/analog.md)\n"
      "                         a Verilog design (.v) is elaborated and simulated on the digital\n"
      "                         reference simulator instead (docs/digital.md)\n"
      "                         a source with `//!` lines is a testbench: --run solves its points and checks\n"
      "                         its assertions; --emit=exe builds the same testbench into the executable\n"
      "  --param <name>=<v>     with --run: override a parameter of the top module (a plain number);\n"
      "                         with --emit: its default, and the structure that depends on it\n"
      "  --tolerance=<operands> with --run: control the time step by the error, as `//! tolerance <operands>`\n"
      "                         (reltol= trtol= chgtol= maxstep= minstep= method=trap|gear|euler text=all|grid)\n"
      "  +<name>[=<value>]      with --run of a Verilog design: a plusarg for $test$plusargs / $value$plusargs\n"
      "  --delay-mode=<mode>    of a Verilog design: path, distributed, unit or zero, in place of its `delay_mode_* "
      "directives\n"
      "                         (IEEE 1364-2005 Annex D); zero drops the delays, paths and timing checks of a cell "
      "library\n"
      "  --event-budget=<n>     with --run or --emit=exe of a Verilog design: a time step that runs more statements "
      "than this ends\n"
      "                         the run (VA1202; default 50000000)\n"
      "  --negative-timing      with --run of a Verilog design: negative $setuphold / $recrem limits (IEEE 1364-2005 "
      "15.5.4)\n"
      "  --protect-keys=<file>  keys for protected envelopes (IEEE 1364-2005 clause 28): JSON\n"
      "                         {\"keys\":[{owner,name,key_hex}],\"profile\":{iv_hex}} or lines\n"
      "                         `key <owner> <name> <hex>` / `iv <hex>`; repeatable\n"
      "  --protect-key=[<owner>:]<name>=<hex>   one key (des-cbc: 8 bytes; 3des-cbc: 16 or 24)\n"
      "  --protect-iv=<hex>     the CBC IV (default: the first ciphertext block)\n"
      "  --license-library=<lib.so>  a library the decrypt_license and runtime_license pragmas may name (28.4.28; "
      "repeatable)\n"
      "  --libmap=<file>        the library map of a Verilog design (IEEE 1364-2005 13.2)\n"
      "  -L <library>, --liblist=<library>   search this library next when no configuration binds (13.7.1; "
      "repeatable)\n"
      "  -v <file>, -y <dir>    a library file of a Verilog design; a directory with a file `<module>.v` a module\n"
      "                         (+libext+.v+.vg: these extensions). Only what the sources do not define comes from "
      "there\n"
      "  --std=<standard>       1364-1995, 1364-2001, 1364-2005, VAMS-2.3, VAMS-2.4 or VAMS-2023 (default): the "
      "default keyword set\n"
      "                         (IEEE 1364-2005 19.11) and the rules a design is checked against\n"
      "  --vpi=<lib.so>         with --run or --emit=exe: load a VPI application (vlog_startup_routines; repeatable). "
      "The\n"
      "                         compiler loads it for its system tasks; the program loads it again, or its own "
      "--vpi=<lib.so>\n"
      "  --vpi-access=full      with --emit=exe: a program that takes --vpi=<lib.so>, compiled without an application\n"
      "  --vpi-systf=<file>     with --emit=exe: instead of loading an application, its tasks and functions, one a "
      "line:\n"
      "                         `$name task|int|real|time` or `$name sized|sizedsigned <width>`\n"
      "  --vpi-testbench=<file> with --run of an analog design: take the testbench (` *! ` lines) from this\n"
      "                         file, a VPI application's source, instead of the design's `//!` lines\n"
      "  -j <n>                 worker threads, 0 to 1024 (0 = one per core; default 1)\n"
      "  --watch                recompile incrementally whenever an input changes\n"
      "  --simd=<set>           SIMD kernels the compiler itself runs on: scalar | sse2 | avx2 | avx512\n"
      "                         (default: the best this CPU has)\n\n"
      "output (machine code through LLVM; without --emit the input is only checked):\n"
      "  --emit=<kind>          exe     an executable that evaluates the top module; a source with `//!`\n"
      "                                 lines: the executable runs that testbench (as --run does)\n"
      "                         lib     a static library, lib<name>.a\n"
      "                         shared  a shared library, lib<name>.so\n"
      "                         osdi    an OSDI library for ngspice and VACASK, <name>.osdi\n"
      "                         rtlil   a netlist for Yosys (RTLIL text) of a digital design, on standard output\n"
      "                                 (or the file -o names)\n"
      "                         core    a device for a circuit simulator, as LLVM IR text (docs/core.md), on standard\n"
      "                                 output (or the file -o names)\n"
      "  --name=<name>          --emit=core: the model's name in the symbols (default: the module's)\n"
      "  --shape=<file>         --emit=core: not the device but a straight-line kernel of it, for the cards of this "
      "file;\n"
      "                         with --gpu=nvptx64 or --gpu=amdgcn the kernel's image for a graphics card\n"
      "  --values               --emit=core: the operating-point values alone (`names`, `values`), an object of their "
      "own\n"
      "  --messages             --emit=core: what the source prints alone (`messages`, `say`), an object of its own\n"
      "  --digital              --emit=core: the digital half of a mixed design alone, or a Verilog design (`digital`, "
      "`open`, `turn`, `close`),\n"
      "                         an object of its own that links with libvamscore.a\n"
      "  --shared               --emit=core: not the text but a shared library that needs no other, for the processor\n"
      "                         that --target-cpu names; --values and --messages add their entries to the device's\n"
      "  -o <file>              output file\n"
      "  --depfile=<file>       also a rule of make: the output and every file it was made of\n"
      "  -O0 .. -O3             LLVM optimisation level (default -O2)\n"
      "  --target-cpu=<cpu>     native (default) | x86-64 | x86-64-v2 | x86-64-v3 | x86-64-v4 | an LLVM CPU name;\n"
      "                         features may follow: x86-64-v3,+avx512f,-fma\n"
      "  --vector-width=<n>     instances per SIMD vector in batch kernels: 2 | 4 | 8 (default: widest the CPU has)\n"
      "  --freeze-params        bake parameter defaults in, so parameter-only math is done at compile time\n"
      "  --fast-math            let LLVM reorder and contract floating-point operations, and divide by\n"
      "                         set-up-time values through cached reciprocals (last-bit differences)\n"
      "  --no-order             a compact model's kernel in the order LLVM leaves it, not in vera's own (same "
      "results, slower)\n"
      "  --no-vector-math       call math functions once per lane in vector code (same results)\n"
      "  --point-kernel         also generate eval_point (one evaluation as the reference interpreter defines it:\n"
      "                         branch flows, memory variables, loops) for modules that have the other kernels\n"
      "  --small-signal         also generate eval_small_signal (an ac analysis with every operator's frequency\n"
      "                         response; vams_contract.small_signal); automatic for a testbench with an ac analysis\n"
      "  --skip-systasks        compile the numbers of a module and leave its system tasks out (for tests)\n"
      "  --domain-errors        --emit=shared|lib: the models report a function outside its domain and `x % 0`\n"
      "                         to a host that asks (VAMS_HOST_DOMAIN_ERRORS), at some cost in speed\n"
      "  --testbench-device     --emit=shared|lib|osdi as the source's `//!` testbench sees its modules (structural\n"
      "                         `//! param` values; modules without contributions too): for `./model --device=...`\n"
      "  --osdi-version=<v>     0.4 (default: ngspice 44 and later, VACASK), 0.3 (ngspice 43, SPICE OPUS) or 0.5\n"
      "  --osdi-absdelay=<m>    history (default: exact in time, its input undelayed in ac) | pade[:<n>] (a rational\n"
      "                         filter of order n, 1 to 10, default 4, in every analysis) for a delay the card "
      "decides\n"
      "  --osdi-calc=<mode>     what an OSDI eval computes: flags (default; the resistive part only when the\n"
      "                         simulator asks for nothing reactive) | all (everything, whatever it asks for)\n"
      "  --codegen-units=<n>    at most n codegen units (default: by the size of the models, never by -j)\n"
      "  --lto=<mode>           inline the run-time library into the models at link time (needs lld and a vera\n"
      "                         built with clang): auto (default; the modules that call it, at -O2 and above) | all | "
      "off\n"
      "  --linker=<cc>, --ar=<ar>, --runtime-dir=<dir>\n"
      "\nGPU kernels (docs/gpu/README.md):\n"
      "  --gpu=<target>[:<processor>],...   the node form as kernels for nvptx64 (PTX text; default sm_75) or amdgcn "
      "(a\n"
      "                         code object; default gfx906). With --emit=shared|lib: images inside the library, and "
      "a\n"
      "                         warning (-Wno-gpu) for a module that cannot have one. Alone: the image is the output "
      "(-o)\n"
      "\nobject cache (what LLVM and the linker made of an input is kept and reused; docs/backend.md):\n"
      "  --cache-dir=<dir>      where (default: $VERA_CACHE_DIR, else $XDG_CACHE_HOME/vera or ~/.cache/vera)\n"
      "  --no-cache             neither read nor write it\n"
      "  --cache-size=<MiB>     its size limit (default 1024); entries unused for two weeks go too\n"
      "  --cache-stats          hits and misses of this run, and what the directory holds\n"
      "  --cache-verify         compile everything again and compare with the cache; a difference is an error\n"
      "\ndiagnostics:\n"
      "  --error-format=<f>     human | json | short\n"
      "  --color=<when>         auto | always | never\n"
      "  -Werror, -Werror=<g>   treat all warnings / one warning group as errors\n"
      "  --strict-lrm           errors for what the standard forbids and vera accepts with a warning: the groups\n"
      "                         contribution-net, port-range, portability and lrm (a -W<g> after it undoes it for "
      "one)\n"
      "  -Wno-<g>, -w           disable a warning group / all warnings\n"
      "  -W<g>, -Wextra         one / all of the warnings the standards only suggest, off by default: keyword-region,\n"
      "                         undef, predefined-macro, input-contribution, primitive-shadow, truncation\n"
      "  --error-limit=<n>      stop storing errors after n (default 500)\n"
      "  --explain <code>       print the long explanation of a diagnostic, e.g. VA0201\n\n"
      "information:\n"
      "  --time                 time per stage of an analog or mixed-signal input, and of --emit=rtlil\n"
      "  --stats                sizes of the internal tables of an analog or mixed-signal input\n"
      "  --help, -h, --version\n";
  return s;
}

RenderOptions renderOptions(const Options& o, bool terminal) {
  return {o.errorFormat, o.color == ColorMode::Always || (o.color == ColorMode::Auto && terminal)};
}

Language languageFor(const Options& o, const std::string& path) {
  if (o.std.starts_with("1364-")) return Language::Verilog;  // an IEEE 1364 standard has no analog half
  if (o.languageSet) return o.language;
  Language l = Language::VerilogAMS;
  languageFromPath(path, l);
  return l;
}

namespace {
// ---- values -----------------------------------------------------------------------------------
// Each reader returns what is wrong with a value, or nothing.
using Problem = std::string;

template <class N>
Problem readNumber(std::string_view flag, std::string_view text, std::type_identity_t<N> most, N& out) {
  N v = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), v);
  if (text.empty() || error != std::errc() || end != text.data() + text.size() || v > most)
    return std::format("{} expects a number from 0 to {}, got `{}`", flag, most, text);
  out = v;
  return {};
}

// `text` is one of `names`: its place in the list goes to `out`.
Problem readChoice(std::string_view what, std::string_view text, std::span<const std::string_view> names, size_t& out) {
  out = static_cast<size_t>(std::ranges::find(names, text) - names.begin());
  if (out < names.size()) return {};
  std::string all;
  for (size_t i = 0; i < names.size(); ++i)
    all += std::string(i == 0 ? "" : i + 1 == names.size() ? " or " : ", ") + std::string(names[i]);
  return std::format("unknown {} `{}` (expected {})", what, text, all);
}
Problem readChoice(std::string_view what, std::string_view text, std::initializer_list<std::string_view> names,
                   size_t& out) {
  return readChoice(what, text, std::span(names.begin(), names.size()), out);
}

Problem readParam(const std::string& v, std::vector<std::pair<std::string, double>>& out) {
  // The value is a plain number: a scale factor such as `4k` is source syntax (LRM 2.6.2).
  const size_t eq = v.find('=');
  if (eq != std::string::npos && eq != 0 && eq + 1 < v.size()) {
    char* end = nullptr;
    const double number = std::strtod(v.c_str() + eq + 1, &end);
    out.emplace_back(v.substr(0, eq), number);
    if (*end == 0) return {};
  }
  return "--param expects <name>=<number>, got `" + v + "`";
}

Problem readCacheSize(const std::string& v, CacheOptions& cache) {
  unsigned mib = 0;
  if (!readNumber("", v, 1u << 30, mib).empty()) return "--cache-size expects a number of MiB, got `" + v + "`";
  cache.maxBytes = uint64_t(mib) << 20;
  return {};
}

Problem readPade(const std::string& v, int& order) {
  unsigned n = 4;
  if (v == "history")
    n = 0;
  else if (v.starts_with("pade:") && (!readNumber("", v.substr(5), 10, n).empty() || n == 0))
    n = 11;
  else if (v != "pade" && !v.starts_with("pade:"))
    n = 11;
  if (n > 10) return "unknown --osdi-absdelay `" + v + "` (expected history, pade or pade:<1 to 10>)";
  order = static_cast<int>(n);
  return {};
}

Problem readPasses(const std::string& v, PassOptions& out) {
  out.explicitList = true;
  out.passes.clear();
  if (v == "none") return {};
  for (const auto part : std::views::split(v, ',')) {
    std::string name(part.begin(), part.end());
    if (name.empty()) continue;
    if (!isPassName(name)) return "unknown pass `" + name + "` in --passes";
    out.passes.push_back(std::move(name));
  }
  return {};
}

Problem readGpuTargets(const std::string& v, std::vector<GpuTarget>& out) {
  if (v.empty()) return "--gpu needs a target: nvptx64, amdgcn or host";
  for (const auto part : std::views::split(v, ',')) {
    const std::string text(part.begin(), part.end());
    const size_t colon = text.find(':');
    const std::string name = text.substr(0, colon);
    GpuTarget g;
    if (name == "nvptx64")
      g.kind = GpuTarget::Nvptx64, g.cpu = "sm_75";
    else if (name == "amdgcn")
      g.kind = GpuTarget::Amdgcn, g.cpu = "gfx906";
    else if (name == "host")
      g.kind = GpuTarget::Host;
    else
      return "unknown GPU target `" + name +
             "` (expected nvptx64, amdgcn or host, with `:<processor>` after the first two)";
    if (colon != std::string::npos) {
      if (g.kind == GpuTarget::Host || colon + 1 == text.size())
        return "--gpu: no processor name belongs in `" + text + "`";
      g.cpu = text.substr(colon + 1);
    }
    out.push_back(std::move(g));
  }
  return {};
}

// ---- the options ------------------------------------------------------------------------------
void addGroups(std::vector<std::string>& to, std::span<const std::string_view> groups) {
  to.insert(to.end(), groups.begin(), groups.end());
}
struct Flag {
  std::string_view name;
  void (*set)(Options&);
};
constexpr Flag kFlags[] = {
    {"--help",
     [](Options& o) {
       o.help = true;
     }},
    {"-h",
     [](Options& o) {
       o.help = true;
     }},
    {"--version",
     [](Options& o) {
       o.version = true;
     }},
    {"--values",
     [](Options& o) {
       o.codegen.coreValues = true;
     }},
    {"--messages",
     [](Options& o) {
       o.codegen.coreMessages = true;
     }},
    {"--digital",
     [](Options& o) {
       o.codegen.coreDigital = true;
     }},
    {"--shared",
     [](Options& o) {
       o.coreShared = true;
     }},
    {"--verify-each",
     [](Options& o) {
       o.passes.verifyEach = o.codegen.verify = true;
     }},
    {"--time",
     [](Options& o) {
       o.time = true;
     }},
    {"--stats",
     [](Options& o) {
       o.stats = true;
     }},
    {"--watch",
     [](Options& o) {
       o.watch = true;
     }},
    {"--run",
     [](Options& o) {
       o.run = true;
     }},
    {"--negative-timing",
     [](Options& o) {
       o.negativeTiming = true;
     }},
    {"-w",
     [](Options& o) {
       o.diag.noWarnings = true;
     }},
    {"-Werror",
     [](Options& o) {
       o.diag.warningsAsErrors = true;
     }},
    {"-Wextra",
     [](Options& o) {
       addGroups(o.diag.enabledGroups, kQuietGroups);
     }},
    {"--strict-lrm",
     [](Options& o) {
       addGroups(o.diag.errorGroups, kLrmRuleGroups);
     }},
    {"-O0",
     [](Options& o) {
       o.codegen.optLevel = 0;
     }},
    {"-O1",
     [](Options& o) {
       o.codegen.optLevel = 1;
     }},
    {"-O2",
     [](Options& o) {
       o.codegen.optLevel = 2;
     }},
    {"-O3",
     [](Options& o) {
       o.codegen.optLevel = 3;
     }},
    {"--freeze-params",
     [](Options& o) {
       o.codegen.freezeParams = true;
     }},
    {"--fast-math",
     [](Options& o) {
       o.codegen.fastMath = true;
     }},
    {"--no-order",
     [](Options& o) {
       o.codegen.order = false;
     }},
    {"--no-vector-math",
     [](Options& o) {
       o.codegen.vectorMath = false;
     }},
    {"--point-kernel",
     [](Options& o) {
       o.codegen.pointKernel = true;
     }},
    {"--small-signal",
     [](Options& o) {
       o.codegen.smallSignal = true;
     }},
    {"--testbench-device",
     [](Options& o) {
       o.codegen.testbenchDevice = true;
     }},
    {"--domain-errors",
     [](Options& o) {
       o.codegen.domainErrors = true;
     }},
    {"--skip-systasks",
     [](Options& o) {
       o.codegen.skipSysTasks = true;
     }},
    {"--no-cache",
     [](Options& o) {
       o.cache.enabled = false;
     }},
    {"--cache-stats",
     [](Options& o) {
       o.cache.stats = true;
     }},
    {"--cache-verify",
     [](Options& o) {
       o.cache.verify = true;
     }},
};

struct Valued {  // `-x value`, `-xvalue`, `--name=value`, `--name value`
  std::string_view shortName, name;
  Problem (*set)(Options&, const std::string&);
};
// An option that only stores its text.
template <std::string Options::*member>
Problem store(Options& o, const std::string& v) {
  o.*member = v;
  return {};
}
template <std::vector<std::string> Options::*member>
Problem append(Options& o, const std::string& v) {
  (o.*member).push_back(v);
  return {};
}
template <std::string CodegenOptions::*member>
Problem storeCodegen(Options& o, const std::string& v) {
  o.codegen.*member = v;
  return {};
}

constexpr Valued kValued[] = {
    {"-x", "--language",
     [](Options& o, const std::string& v) -> Problem {
       o.languageSet = true;
       if (languageFromName(v, o.language)) return {};
       return "unknown language `" + v + "` (expected verilog, verilog-a or verilog-ams)";
     }},
    {"-I", "", append<&Options::includeDirs>},
    {"-D", "", append<&Options::defines>},
    {"-o", "", store<&Options::output>},
    {"-j", "",
     [](Options& o, const std::string& v) {
       return readNumber("-j", v, 1024, o.jobs);
     }},
    {"", "--top", store<&Options::top>},
    {"", "--name", store<&Options::coreName>},
    {"", "--shape", store<&Options::coreShape>},
    {"", "--depfile", store<&Options::depfile>},
    {"", "--eval", store<&Options::evalPoint>},
    {"", "--delay-mode",
     [](Options& o, const std::string& v) {
       size_t mode = 0;
       const Problem p = readChoice("delay mode", v, {"path", "distributed", "unit", "zero"}, mode);
       o.delayMode = static_cast<uint8_t>(mode + 1);
       return p;
     }},
    {"", "--protect-keys", append<&Options::protectKeyFiles>},
    {"", "--protect-key", append<&Options::protectKeys>},
    {"", "--protect-iv", store<&Options::protectIv>},
    {"", "--license-library", append<&Options::licenseLibraries>},
    {"", "--libmap", store<&Options::libmap>},
    {"-L", "--liblist", append<&Options::liblist>},
    {"-y", "", append<&Options::libraryDirs>},
    {"-v", "", append<&Options::libraryFiles>},
    {"", "--std",
     [](Options& o, const std::string& v) {
       size_t any = 0;
       o.std = v;
       return readChoice(
           "standard", v,
           {"1364-1995", "1364-2001", "1364-2001-noconfig", "1364-2005", "VAMS-2.3", "VAMS-2.4", "VAMS-2023"}, any);
     }},
    {"", "--vpi", append<&Options::vpi>},
    {"", "--vpi-systf", store<&Options::vpiSystf>},
    {"", "--vpi-access",
     [](Options& o, const std::string& v) {
       size_t any = 0;
       o.vpiAccess = true;
       return readChoice("--vpi-access", v, {"full"}, any);
     }},
    {"", "--vpi-testbench", store<&Options::vpiTestbench>},
    {"", "--param",
     [](Options& o, const std::string& v) {
       return readParam(v, o.runParams);
     }},
    {"", "--tolerance", store<&Options::runTolerance>},
    {"", "--explain", store<&Options::explain>},
    {"", "--error-limit",
     [](Options& o, const std::string& v) {
       return readNumber("--error-limit", v, UINT32_MAX, o.diag.errorLimit);
     }},
    {"", "--event-budget",
     [](Options& o, const std::string& v) {
       return readNumber("--event-budget", v, UINT64_MAX, o.eventBudget);
     }},
    {"", "--target-cpu",
     [](Options& o, const std::string& v) -> Problem {
       o.codegen.cpu = v;
       for (size_t at = v.find(','); at != std::string::npos; at = v.find(',', at + 1))
         if (at + 2 >= v.size() || (v[at + 1] != '+' && v[at + 1] != '-'))
           return "--target-cpu=" + v + ": each feature has a + or a - (`x86-64-v3,+avx512f,-fma`)";
       return {};
     }},
    {"", "--vector-width",
     [](Options& o, const std::string& v) {
       size_t i = 0;
       const Problem p = readChoice("--vector-width", v, {"2", "4", "8"}, i);
       o.codegen.vectorWidth = 2u << i;
       return p;
     }},
    {"", "--codegen-units",
     [](Options& o, const std::string& v) {
       return readNumber("--codegen-units", v, UINT32_MAX, o.codegen.units);
     }},
    {"", "--cache-dir",
     [](Options& o, const std::string& v) {
       o.cache.dir = v;
       return v.empty() ? Problem("--cache-dir needs a directory") : Problem();
     }},
    {"", "--cache-size",
     [](Options& o, const std::string& v) {
       return readCacheSize(v, o.cache);
     }},
    {"", "--lto",
     [](Options& o, const std::string& v) {
       size_t mode = 0;
       const Problem p = readChoice("--lto mode", v, {"off", "auto", "all"}, mode);
       o.codegen.lto = static_cast<LtoMode>(mode);
       return p;
     }},
    {"", "--gpu",
     [](Options& o, const std::string& v) {
       return readGpuTargets(v, o.codegen.gpu);
     }},
    {"", "--linker", storeCodegen<&CodegenOptions::linker>},
    {"", "--ar", storeCodegen<&CodegenOptions::archiver>},
    {"", "--runtime-dir", storeCodegen<&CodegenOptions::runtimeDir>},
    {"", "--simd", store<&Options::simd>},
    {"", "--osdi-calc",
     [](Options& o, const std::string& v) {
       size_t all = 0;
       const Problem p = readChoice("--osdi-calc mode", v, {"flags", "all"}, all);
       o.codegen.osdiCalcAll = all;
       return p;
     }},
    {"", "--osdi-absdelay",
     [](Options& o, const std::string& v) {
       return readPade(v, o.codegen.osdiPade);
     }},
    {"", "--osdi-version",
     [](Options& o, const std::string& v) {
       size_t i = 0;
       const Problem p = readChoice("--osdi-version", v, {"0.3", "0.4", "0.5"}, i);
       o.codegen.osdiVersion = static_cast<int>(i) + 3;
       return p;
     }},
    {"", "--emit",
     [](Options& o, const std::string& v) {
       size_t kind = 0;
       const Problem p = readChoice("--emit kind", v, {"exe", "lib", "shared", "osdi", "rtlil", "core"}, kind);
       o.emit = static_cast<EmitKind>(kind + 1);
       return p;
     }},
    {"", "--stop-after",
     [](Options& o, const std::string& v) {
       size_t stage = 0;
       const Problem p = readChoice("stage", v, kStageNames, stage);
       o.stopAfter = static_cast<Stage>(stage);
       o.stopAfterSet = true;
       return p;
     }},
    {"", "--dump",
     [](Options& o, const std::string& v) {
       o.dump = v;
       return std::ranges::contains(kDumps, v, &DumpInfo::name) ? Problem()
                                                                : "unknown --dump form `" + v + "` (see --help)";
     }},
    {"", "--dump-after",
     [](Options& o, const std::string& v) {
       o.passes.dumpAfter = v;
       return isPassName(v) ? Problem() : "unknown pass `" + v + "` in --dump-after";
     }},
    {"", "--passes",
     [](Options& o, const std::string& v) {
       return readPasses(v, o.passes);
     }},
    {"", "--error-format",
     [](Options& o, const std::string& v) {
       size_t format = 0;
       const Problem p = readChoice("error format", v, {"human", "json", "short"}, format);
       o.errorFormat = static_cast<ErrorFormat>(format);
       return p;
     }},
    {"", "--color",
     [](Options& o, const std::string& v) {
       size_t when = 0;
       const Problem p = readChoice("--color value", v, {"auto", "always", "never"}, when);
       o.color = static_cast<ColorMode>(when);
       return p;
     }},
};
static_assert(static_cast<int>(EmitKind::Executable) == 1 && static_cast<int>(EmitKind::Core) == 6);  // --emit

// -W<group>, -Wno-<group>, -Werror=<group>
Problem readWarningOption(std::string_view a, DiagOptions& diag) {
  const bool isError = a.starts_with("-Werror="), isNo = a.starts_with("-Wno-");
  const std::string group(a.substr(isError ? 8 : isNo ? 5 : 2));
  if (group.empty() || !std::ranges::contains(kDiagInfo, group, &DiagInfo::group)) {
    std::vector<std::string_view> known;
    for (const DiagInfo& d : kDiagInfo)
      if (!d.group.empty() && !std::ranges::contains(known, d.group)) known.push_back(d.group);
    std::string all;
    for (std::string_view g : known) all += (all.empty() ? "" : ", ") + std::string(g);
    return "unknown warning group `" + group + "` (known groups: " + all + ")";
  }
  if (isError) {
    std::erase(diag.disabledGroups, group);  // the last option about a group counts
    diag.errorGroups.push_back(group);
    return {};
  }
  std::erase(diag.errorGroups, group);  // after --strict-lrm: a warning again
  if (isNo) {
    diag.disabledGroups.push_back(group);
  } else {
    std::erase(diag.disabledGroups, group);
    diag.enabledGroups.push_back(group);
  }
  return {};
}

// The option at args[i], if it takes a value; moves i to a value that stands apart.
struct Match {
  const Valued* option = nullptr;
  std::string value;
  bool missing = false;
};
Match matchValued(std::span<const std::string> args, size_t& i) {
  const std::string& a = args[i];
  for (const Valued& v : kValued) {
    const bool apart = (!v.name.empty() && a == v.name) || (!v.shortName.empty() && a == v.shortName);
    if (apart && i + 1 == args.size()) return {&v, {}, true};
    if (apart) return {&v, args[++i], false};
    if (!v.name.empty() && a.starts_with(v.name) && a[v.name.size()] == '=')
      return {&v, a.substr(v.name.size() + 1), false};
    if (!v.shortName.empty() && a.starts_with(v.shortName)) return {&v, a.substr(v.shortName.size()), false};
  }
  return {};
}

// Reads the argument at args[i] (and its value).
Problem readArgument(std::span<const std::string> args, size_t& i, Options& o) {
  const std::string& a = args[i];
  if (const auto flag = std::ranges::find(kFlags, a, &Flag::name); flag != std::end(kFlags)) {
    flag->set(o);
    return {};
  }
  if (a.starts_with("-W")) return readWarningOption(a, o.diag);
  if (const Match m = matchValued(args, i); m.option)
    return m.missing ? "missing value after `" + a + "`" : m.option->set(o, m.value);
  if (a.starts_with("+libext+")) {
    for (const auto part : std::views::split(std::string_view(a).substr(8), '+'))
      if (!part.empty()) o.libraryExtensions.emplace_back(part.begin(), part.end());
  } else if (a.size() > 1 && a[0] == '+') {
    o.plusargs.push_back(a.substr(1));
  } else if (a.starts_with('-')) {
    return "unknown option `" + a + "` (see --help)";
  } else {
    o.inputs.push_back(a);
  }
  return {};
}

// Whether the same `--run` would have the argument (Options::args): not keys, applications and outputs.
bool belongsToRun(std::string_view a) {
  static constexpr std::string_view kNot[] = {"--protect-", "--vpi=", "--vpi-systf", "--emit", "-o"};
  return a != "--vpi" && std::ranges::none_of(kNot, [&](std::string_view p) { return a.starts_with(p); });
}

// ---- options together -------------------------------------------------------------------------
Problem combinationProblem(const Options& o) {
  const bool emits = o.emit != EmitKind::None, library = o.emit == EmitKind::SharedLib || o.emit == EmitKind::StaticLib;
  const bool dumps = !o.dump.empty() || !o.passes.dumpAfter.empty() || !o.evalPoint.empty();
  if (o.run && emits) return "--run and --emit cannot be combined";
  if (o.vpiAccess && emits && o.emit != EmitKind::Executable)
    return "a VPI application (--vpi) runs in `--run` or in a program (--emit=exe), not in a library or another output";
  if (!o.vpiSystf.empty() && o.emit != EmitKind::Executable)
    return "--vpi-systf needs --emit=exe: it names the tasks of an application that only the program loads";
  const bool programText = o.emit == EmitKind::Executable && o.dump.starts_with("llvm") && o.passes.dumpAfter.empty() &&
                           o.evalPoint.empty() && !o.stopAfterSet;  // of Verilog
  if (emits && !programText && (dumps || o.stopAfterSet))
    return "--emit writes an output; it cannot be combined with --stop-after, --dump, --dump-after or --eval, which "
           "stop before that";
  if (o.run && dumps) return "--run cannot be combined with --dump, --dump-after or --eval, which stop before a run";
  if (!o.output.empty() && !emits && !dumps && o.codegen.gpu.empty())
    return "-o names an output, and nothing asks for one (--emit, --dump, --eval or --gpu does)";
  if (!o.runParams.empty() && !o.run && !emits) return "--param needs --run or --emit";
  if (!o.runTolerance.empty() && !o.run) return "--tolerance needs --run";
  if (!o.depfile.empty() && o.output.empty()) return "--depfile is a rule for the output: name it with -o";
  if (const int apart = o.codegen.coreValues + o.codegen.coreMessages + o.codegen.coreDigital) {
    if (o.emit != EmitKind::Core || !o.coreShape.empty())
      return "--values, --messages and --digital belong to --emit=core without --shape";
    if (apart > 1 && !o.coreShared)
      return "--values, --messages and --digital make an object each (with --shared the first two one library)";
  }
  if (o.coreShared) {
    if (o.emit != EmitKind::Core || !o.coreShape.empty())
      return "--shared belongs to --emit=core without --shape (--emit=shared makes a library of another interface)";
    if (o.codegen.coreDigital) return "--digital makes a text that links with libvamscore.a, no library (--shared)";
    if (o.output.empty()) return "--emit=core --shared writes a binary file: name it with -o";
    if (o.inputs.size() > 1) return "--emit=core --shared makes a library of one source";
    if (o.codegen.cpu.empty())
      return "--emit=core --shared makes a library that other machines may open: name the processor it is for with "
             "--target-cpu (x86-64-v3, say; native is this machine's)";
  }
  if (o.codegen.testbenchDevice && !o.coreShape.empty())
    return "--shape makes a kernel of a device that has no --testbench-device";
  if (o.codegen.gpu.empty()) return {};

  if (o.emit == EmitKind::Core)
    return !o.coreShape.empty() && o.codegen.gpu.size() == 1 && o.codegen.gpu[0].kind != GpuTarget::Host
               ? ""
               : "--emit=core has code for a graphics card of a kernel alone: --shape, and --gpu=nvptx64 or "
                 "--gpu=amdgcn";
  const bool host = std::ranges::contains(o.codegen.gpu, GpuTarget::Host, &GpuTarget::kind);
  if (emits && !library)
    return "--gpu makes a GPU image, or with --emit=shared or --emit=lib a library that holds images; it has no "
           "meaning "
           "with another --emit";
  if (library && host) return "--gpu=host is an object of its own for tests; it cannot go into a library";
  if (o.run) return "--run and --gpu cannot be combined";
  if (!emits && o.codegen.gpu.size() != 1) return "--gpu with several targets needs --emit=shared or --emit=lib";
  if (!emits && o.codegen.gpu[0].kind != GpuTarget::Nvptx64 && o.output.empty() && o.dump.empty())
    return "--gpu=amdgcn writes a binary file: name it with -o";
  return {};
}

// The last stage the options need, where --stop-after does not say it. --run interprets the AMIR as
// lowering produced it: the reference does not depend on the optimiser.
Stage lastStage(const Options& o) {
  if (o.run) return Stage::Lower;
  if (!o.passes.dumpAfter.empty() || !o.evalPoint.empty()) return Stage::Opt;
  if (const auto dump = std::ranges::find(kDumps, o.dump, &DumpInfo::name); dump != std::end(kDumps))
    return dump->stage;
  return Stage::Emit;
}
}  // namespace

std::vector<std::string_view> optionNames() {
  std::vector<std::string_view> names;
  for (const Flag& f : kFlags) names.push_back(f.name);
  for (const Valued& v : kValued)
    for (std::string_view name : {v.shortName, v.name})
      if (!name.empty()) names.push_back(name);
  return names;
}

std::expected<Options, std::string> parseArgs(std::span<const std::string> args, std::string_view argv0) {
  Options o;
  o.cache.enabled = true;
  // gcc/g++-style aliases: the name the binary was invoked as picks a default language.
  const std::string_view self = argv0.substr(argv0.find_last_of('/') + 1);
  if (self == "vlogc" || self == "vac") {
    o.language = self == "vac" ? Language::VerilogA : Language::Verilog;
    o.languageSet = true;
    o.args = {self == "vac" ? "-xverilog-a" : "-xverilog"};
  }
  for (size_t i = 0; i < args.size(); ++i) {
    const size_t first = i;
    if (Problem p = readArgument(args, i, o); !p.empty()) return std::unexpected(std::move(p));
    if (belongsToRun(args[first])) o.args.insert(o.args.end(), args.begin() + first, args.begin() + i + 1);
  }
  o.vpiAccess = o.vpiAccess || !o.vpi.empty() || !o.vpiSystf.empty();
  if (o.vpiAccess) o.args.push_back("--vpi-access=full");
  if (Problem p = combinationProblem(o); !p.empty()) return std::unexpected(std::move(p));
  if (!o.stopAfterSet) o.stopAfter = lastStage(o);
  if (o.cache.dir.empty())
    if (const char* env = std::getenv("VERA_CACHE_DIR")) o.cache.dir = env;
  return o;
}

}  // namespace vams
