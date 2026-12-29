#include "vams/driver/options.h"

#include <algorithm>
#include <charconv>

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
      "vamsc - a compiler for Verilog, Verilog-A and Verilog-AMS\n\n"
      "usage: vamsc [options] file...\n\n"
      "language (one driver, three languages; default from the file extension):\n"
      "  -x <language>          verilog (.v), verilog-a (.va) or verilog-ams (.vams)\n"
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
      "                         interpreter and print its transcript (docs/notes/lang-analog.md)\n"
      "                         a Verilog design (.v) is elaborated and simulated on the digital\n"
      "                         reference simulator instead (docs/notes/lang-digital.md)\n"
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
      "  -j <n>                 worker threads (0 = one per core)\n"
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
      "  -o <file>              output file\n"
      "  -O0 .. -O3             LLVM optimisation level (default -O2)\n"
      "  --target-cpu=<cpu>     native (default) | x86-64 | x86-64-v2 | x86-64-v3 | x86-64-v4 | an LLVM CPU name\n"
      "  --vector-width=<n>     instances per SIMD vector in batch kernels: 2 | 4 | 8 (default: widest the CPU has)\n"
      "  --freeze-params        bake parameter defaults in, so parameter-only math is done at compile time\n"
      "  --fast-math            let LLVM reorder and contract floating-point operations, and divide by\n"
      "                         set-up-time values through cached reciprocals (last-bit differences)\n"
      "  --no-order             a compact model's kernel in the order LLVM leaves it, not in vamsc's own (same "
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
      "  --lto=<mode>           inline the run-time library into the models at link time (needs lld and a vamsc\n"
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
      "\nobject cache (what LLVM and the linker made of an input is kept and reused; docs/notes/objcache.md):\n"
      "  --cache-dir=<dir>      where (default: $VAMSC_CACHE_DIR, else $XDG_CACHE_HOME/vamsc or ~/.cache/vamsc)\n"
      "  --no-cache             neither read nor write it\n"
      "  --cache-size=<MiB>     its size limit (default 1024); entries unused for two weeks go too\n"
      "  --cache-stats          hits and misses of this run, and what the directory holds\n"
      "  --cache-verify         compile everything again and compare with the cache; a difference is an error\n"
      "\ndiagnostics:\n"
      "  --error-format=<f>     human | json | short\n"
      "  --color=<when>         auto | always | never\n"
      "  -Werror, -Werror=<g>   treat all warnings / one warning group as errors\n"
      "  --strict-lrm           errors for what the standard forbids and vamsc accepts with a warning: the groups\n"
      "                         contribution-net, port-range, portability and lrm (a -W<g> after it undoes it for "
      "one)\n"
      "  -Wno-<g>, -w           disable a warning group / all warnings\n"
      "  -W<g>, -Wextra         one / all of the warnings the standards only suggest, off by default: keyword-region,\n"
      "                         undef, predefined-macro, input-contribution, primitive-shadow, truncation\n"
      "  --error-limit=<n>      stop storing errors after n (default 500)\n"
      "  --explain <code>       print the long explanation of a diagnostic, e.g. VA0201\n\n"
      "information:\n"
      "  --time                 time per stage and lines per second\n"
      "  --stats                sizes of the internal tables (bytes per token, per node, ...)\n"
      "  --help, --version\n";
  return s;
}

Language languageFor(const Options& o, const std::string& path) {
  if (o.std.starts_with("1364-")) return Language::Verilog;  // an IEEE 1364 standard has no analog half
  if (o.languageSet) return o.language;
  Language l = Language::VerilogAMS;
  languageFromPath(path, l);
  return l;
}

namespace {
bool warningGroupExists(std::string_view g) {
  for (const DiagInfo& d : kDiagInfo)
    if (!d.group.empty() && d.group == g) return true;
  return false;
}
std::string warningGroups() {
  std::vector<std::string> groups;
  for (const DiagInfo& d : kDiagInfo)
    if (!d.group.empty() && std::find(groups.begin(), groups.end(), d.group) == groups.end())
      groups.emplace_back(d.group);
  std::string s;
  for (const std::string& g : groups) s += (s.empty() ? "" : ", ") + g;
  return s;
}

// A whole number of at most `most` as the value of `flag`; "" or what is wrong with it.
std::string readNumber(std::string_view flag, std::string_view text, unsigned most, unsigned& out) {
  unsigned v = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), v);
  if (text.empty() || error != std::errc() || end != text.data() + text.size() || v > most)
    return std::string(flag) + " expects a number from 0 to " + std::to_string(most) + ", got `" + std::string(text) +
           "`";
  out = v;
  return {};
}

std::expected<GpuTarget, std::string> parseGpuTarget(std::string_view text) {
  GpuTarget g;
  const size_t colon = text.find(':');
  const std::string_view name = text.substr(0, colon);
  if (name == "nvptx64")
    g.kind = GpuTarget::Nvptx64, g.cpu = "sm_75";
  else if (name == "amdgcn")
    g.kind = GpuTarget::Amdgcn, g.cpu = "gfx906";
  else if (name == "host")
    g.kind = GpuTarget::Host;
  else
    return std::unexpected("unknown GPU target `" + std::string(name) +
                           "` (expected nvptx64, amdgcn or host, with `:<processor>` after the first two)");
  if (colon != std::string_view::npos) {
    if (g.kind == GpuTarget::Host || colon + 1 == text.size())
      return std::unexpected("--gpu: no processor name belongs in `" + std::string(text) + "`");
    g.cpu = text.substr(colon + 1);
  }
  return g;
}
}  // namespace

std::expected<Options, std::string> parseArgs(std::span<const std::string> args, std::string_view argv0) {
  Options o;
  o.cache.enabled = true;
  std::string error;
  // gcc/g++-style aliases: the name the binary was invoked as picks a default language.
  size_t slash = argv0.find_last_of('/');
  std::string_view self = slash == std::string_view::npos ? argv0 : argv0.substr(slash + 1);
  if (self == "vlogc") {
    o.language = Language::Verilog;
    o.languageSet = true;
    o.args = {"-xverilog"};
  } else if (self == "vac") {
    o.language = Language::VerilogA;
    o.languageSet = true;
    o.args = {"-xverilog-a"};
  }

  for (size_t i = 0; i < args.size(); ++i) {
    const std::string& a = args[i];
    const size_t first = i;
    // `-x value`, `-xvalue`, `--name=value` and `--name value` are all accepted.
    auto value = [&](const char* shortFlag, const char* longFlag, std::string& out) {
      std::string lf = longFlag ? std::string(longFlag) : std::string();
      if (longFlag && a.starts_with(lf + "=")) {
        out = a.substr(lf.size() + 1);
        return true;
      }
      if ((longFlag && a == lf) || (shortFlag && a == shortFlag)) {
        if (i + 1 >= args.size()) {
          error = "missing value after `" + a + "`";
          return false;
        }
        out = args[++i];
        return true;
      }
      if (shortFlag && a.starts_with(shortFlag) && a.size() > std::strlen(shortFlag)) {
        out = a.substr(std::strlen(shortFlag));
        return true;
      }
      return false;
    };
    std::string v;
    error.clear();
    if (a == "--help" || a == "-h")
      o.help = true;
    else if (a == "--version")
      o.version = true;
    else if (a == "--verify-each")
      o.passes.verifyEach = o.codegen.verify = true;
    else if (a == "--time")
      o.time = true;
    else if (a == "--stats")
      o.stats = true;
    else if (a == "--watch")
      o.watch = true;
    else if (a == "-w")
      o.diag.noWarnings = true;
    else if (a == "-Werror")
      o.diag.warningsAsErrors = true;
    else if (a == "-Wextra")
      o.diag.enabledGroups.insert(o.diag.enabledGroups.end(), std::begin(kQuietGroups), std::end(kQuietGroups));
    else if (a == "--strict-lrm")
      o.diag.errorGroups.insert(o.diag.errorGroups.end(), std::begin(kLrmRuleGroups), std::end(kLrmRuleGroups));
    else if (a.starts_with("-Werror=") || a.starts_with("-Wno-") || (a.starts_with("-W") && a.size() > 2)) {
      bool isError = a.starts_with("-Werror="), isNo = a.starts_with("-Wno-");
      std::string group = a.substr(isError ? 8 : isNo ? 5 : 2);
      if (!warningGroupExists(group))
        return std::unexpected("unknown warning group `" + group + "` (known groups: " + warningGroups() + ")");
      if (isError)
        o.diag.errorGroups.push_back(group);
      else
        std::erase(o.diag.errorGroups, group);  // after --strict-lrm: a warning again
      if (isNo)
        o.diag.disabledGroups.push_back(group);
      else if (!isError)
        std::erase(o.diag.disabledGroups, group), o.diag.enabledGroups.push_back(group);
    } else if (value("-x", "--language", v)) {
      if (!languageFromName(v, o.language))
        return std::unexpected("unknown language `" + v + "` (expected verilog, verilog-a or verilog-ams)");
      o.languageSet = true;
    } else if (value("-I", nullptr, v))
      o.includeDirs.push_back(v);
    else if (value("-D", nullptr, v))
      o.defines.push_back(v);
    else if (value("-o", nullptr, v))
      o.output = v;
    else if (value("-j", nullptr, v)) {
      if (std::string why = readNumber("-j", v, 1024, o.jobs); !why.empty()) return std::unexpected(why);
    } else if (value(nullptr, "--top", v))
      o.top = v;
    else if (value(nullptr, "--eval", v))
      o.evalPoint = v;
    else if (a == "--run")
      o.run = true;
    else if (a == "--negative-timing")
      o.negativeTiming = true;
    else if (value(nullptr, "--delay-mode", v)) {
      static constexpr std::string_view kModes[] = {"path", "distributed", "unit", "zero"};
      const auto it = std::ranges::find(kModes, v);
      if (it == std::end(kModes))
        return std::unexpected("unknown delay mode `" + v + "` (expected path, distributed, unit or zero)");
      o.delayMode = static_cast<uint8_t>(it - std::begin(kModes) + 1);
    } else if (value(nullptr, "--protect-keys", v))
      o.protectKeyFiles.push_back(v);
    else if (value(nullptr, "--protect-key", v))
      o.protectKeys.push_back(v);
    else if (value(nullptr, "--protect-iv", v))
      o.protectIv = v;
    else if (value(nullptr, "--license-library", v))
      o.licenseLibraries.push_back(v);
    else if (value(nullptr, "--libmap", v))
      o.libmap = v;
    else if (value("-L", "--liblist", v))
      o.liblist.push_back(v);
    else if (value("-y", nullptr, v))
      o.libraryDirs.push_back(v);
    else if (value("-v", nullptr, v))
      o.libraryFiles.push_back(v);
    else if (a.starts_with("+libext+")) {
      for (size_t b = 8; b <= a.size();) {
        size_t e = std::min(a.find('+', b), a.size());
        if (e > b) o.libraryExtensions.push_back(a.substr(b, e - b));
        b = e + 1;
      }
    } else if (value(nullptr, "--std", v)) {
      if (v != "1364-1995" && v != "1364-2001" && v != "1364-2001-noconfig" && v != "1364-2005" && v != "VAMS-2.3" &&
          v != "VAMS-2.4" && v != "VAMS-2023")
        return std::unexpected("unknown standard `" + v +
                               "` (expected 1364-1995, 1364-2001, 1364-2005, VAMS-2.3, VAMS-2.4 or VAMS-2023)");
      o.std = v;
    } else if (value(nullptr, "--vpi", v))
      o.vpi.push_back(v);
    else if (value(nullptr, "--vpi-systf", v))
      o.vpiSystf = v;
    else if (value(nullptr, "--vpi-access", v)) {
      if (v != "full") return std::unexpected("unknown --vpi-access `" + v + "` (expected full)");
      o.vpiAccess = true;
    } else if (value(nullptr, "--vpi-testbench", v))
      o.vpiTestbench = v;
    else if (value(nullptr, "--param", v)) {
      // The value is a plain number: a scale factor such as `4k` is source syntax (LRM 2.6.2).
      size_t eq = v.find('=');
      char* end = nullptr;
      double number = eq == std::string::npos ? 0.0 : std::strtod(v.c_str() + eq + 1, &end);
      if (eq == std::string::npos || eq == 0 || end == v.c_str() + eq + 1 || *end != 0)
        return std::unexpected("--param expects <name>=<number>, got `" + v + "`");
      o.runParams.emplace_back(v.substr(0, eq), number);
    } else if (value(nullptr, "--tolerance", v))
      o.runTolerance = v;
    else if (value(nullptr, "--explain", v))
      o.explain = v;
    else if (value(nullptr, "--error-limit", v)) {
      if (std::string why = readNumber("--error-limit", v, UINT32_MAX, o.diag.errorLimit); !why.empty())
        return std::unexpected(why);
    } else if (a == "--freeze-params")
      o.codegen.freezeParams = true;
    else if (a == "--fast-math")
      o.codegen.fastMath = true;
    else if (a == "--no-order")
      o.codegen.order = false;
    else if (a == "--no-vector-math")
      o.codegen.vectorMath = false;
    else if (a == "--point-kernel")
      o.codegen.pointKernel = true;
    else if (a == "--small-signal")
      o.codegen.smallSignal = true;
    else if (a == "--testbench-device")
      o.codegen.testbenchDevice = true;
    else if (a == "--domain-errors")
      o.codegen.domainErrors = true;
    else if (a == "--skip-systasks")
      o.codegen.skipSysTasks = true;
    else if (a.size() == 3 && a.starts_with("-O") && a[2] >= '0' && a[2] <= '3')
      o.codegen.optLevel = a[2] - '0';
    else if (value(nullptr, "--target-cpu", v))
      o.codegen.cpu = v;
    else if (value(nullptr, "--vector-width", v)) {
      if (v != "2" && v != "4" && v != "8") return std::unexpected("--vector-width expects 2, 4 or 8, got `" + v + "`");
      o.codegen.vectorWidth = static_cast<unsigned>(v[0] - '0');
    } else if (value(nullptr, "--codegen-units", v)) {
      if (std::string why = readNumber("--codegen-units", v, UINT32_MAX, o.codegen.units); !why.empty())
        return std::unexpected(why);
    } else if (a == "--no-cache")
      o.cache.enabled = false;
    else if (a == "--cache-stats")
      o.cache.stats = true;
    else if (a == "--cache-verify")
      o.cache.verify = true;
    else if (value(nullptr, "--cache-dir", v)) {
      if (v.empty()) return std::unexpected("--cache-dir needs a directory");
      o.cache.dir = v;
    } else if (value(nullptr, "--cache-size", v)) {
      char* end = nullptr;
      unsigned long long mib = std::strtoull(v.c_str(), &end, 10);
      if (v.empty() || *end != 0 || mib > (1ull << 30))
        return std::unexpected("--cache-size expects a number of MiB, got `" + v + "`");
      o.cache.maxBytes = mib << 20;
    } else if (value(nullptr, "--lto", v)) {
      if (v != "auto" && v != "all" && v != "off")
        return std::unexpected("unknown --lto mode `" + v + "` (expected auto, all or off)");
      o.codegen.lto = v == "all" ? LtoMode::All : v == "off" ? LtoMode::Off : LtoMode::Auto;
    } else if (value(nullptr, "--gpu", v)) {
      for (size_t at = 0; at <= v.size();) {
        const size_t comma = std::min(v.find(',', at), v.size());
        auto gpu = parseGpuTarget(std::string_view(v).substr(at, comma - at));
        if (!gpu) return std::unexpected(gpu.error());
        o.codegen.gpu.push_back(std::move(*gpu));
        at = comma + 1;
      }
    } else if (value(nullptr, "--linker", v))
      o.codegen.linker = v;
    else if (value(nullptr, "--ar", v))
      o.codegen.archiver = v;
    else if (value(nullptr, "--runtime-dir", v))
      o.codegen.runtimeDir = v;
    else if (value(nullptr, "--simd", v))
      o.simd = v;
    else if (value(nullptr, "--osdi-calc", v)) {
      if (v != "flags" && v != "all")
        return std::unexpected("unknown --osdi-calc mode `" + v + "` (expected flags or all)");
      o.codegen.osdiCalcAll = v == "all";
    } else if (value(nullptr, "--osdi-absdelay", v)) {
      if (v == "history")
        o.codegen.osdiPade = 0;
      else if (v == "pade")
        o.codegen.osdiPade = 4;
      else if (v.starts_with("pade:") && (v.size() == 6 ? v[5] >= '1' && v[5] <= '9' : v == "pade:10"))
        o.codegen.osdiPade = v.size() == 6 ? v[5] - '0' : 10;
      else
        return std::unexpected("unknown --osdi-absdelay `" + v + "` (expected history, pade or pade:<1 to 10>)");
    } else if (value(nullptr, "--osdi-version", v)) {
      if (v != "0.3" && v != "0.4" && v != "0.5")
        return std::unexpected("unknown --osdi-version `" + v + "` (expected 0.3, 0.4 or 0.5)");
      o.codegen.osdiVersion = v[2] - '0';
    } else if (value(nullptr, "--emit", v)) {
      if (v == "exe")
        o.emit = EmitKind::Executable;
      else if (v == "lib")
        o.emit = EmitKind::StaticLib;
      else if (v == "shared")
        o.emit = EmitKind::SharedLib;
      else if (v == "osdi")
        o.emit = EmitKind::Osdi;
      else if (v == "rtlil")
        o.emit = EmitKind::Rtlil;
      else
        return std::unexpected("unknown --emit kind `" + v + "` (expected exe, lib, shared, osdi or rtlil)");
    } else if (value(nullptr, "--stop-after", v)) {
      auto it = std::find(std::begin(kStageNames), std::end(kStageNames), v);
      if (it == std::end(kStageNames)) return std::unexpected("unknown stage `" + v + "` (see --help)");
      o.stopAfter = static_cast<Stage>(it - std::begin(kStageNames));
      o.stopAfterSet = true;
    } else if (value(nullptr, "--dump", v)) {
      if (!std::ranges::contains(kDumps, v, &DumpInfo::name))
        return std::unexpected("unknown --dump form `" + v + "` (see --help)");
      o.dump = v;
    } else if (value(nullptr, "--dump-after", v)) {
      if (!isPassName(v)) return std::unexpected("unknown pass `" + v + "` in --dump-after");
      o.passes.dumpAfter = v;
    } else if (value(nullptr, "--passes", v)) {
      o.passes.explicitList = true;
      o.passes.passes.clear();
      for (size_t b = 0; b <= v.size() && v != "none";) {
        size_t e = v.find(',', b);
        std::string name = v.substr(b, e == std::string::npos ? std::string::npos : e - b);
        if (!name.empty() && !isPassName(name)) return std::unexpected("unknown pass `" + name + "` in --passes");
        if (!name.empty()) o.passes.passes.push_back(name);
        if (e == std::string::npos) break;
        b = e + 1;
      }
    } else if (value(nullptr, "--error-format", v)) {
      if (v == "human")
        o.errorFormat = ErrorFormat::Human;
      else if (v == "json")
        o.errorFormat = ErrorFormat::Json;
      else if (v == "short")
        o.errorFormat = ErrorFormat::Short;
      else
        return std::unexpected("unknown error format `" + v + "` (expected human, json or short)");
    } else if (value(nullptr, "--color", v)) {
      if (v == "auto")
        o.color = ColorMode::Auto;
      else if (v == "always")
        o.color = ColorMode::Always;
      else if (v == "never")
        o.color = ColorMode::Never;
      else
        return std::unexpected("unknown --color value `" + v + "` (expected auto, always or never)");
    } else if (!error.empty()) {
      return std::unexpected(error);
    } else if (!a.empty() && a[0] == '-' && a != "-")
      return std::unexpected("unknown option `" + a + "` (see --help)");
    else if (a.size() > 1 && a[0] == '+')
      o.plusargs.push_back(a.substr(1));
    else {
      o.inputs.push_back(a);
    }
    static constexpr std::string_view kNotRun[] = {"--protect-", "--vpi=", "--vpi-systf", "--emit", "-o"};
    if (a != "--vpi" && std::ranges::none_of(kNotRun, [&](std::string_view p) { return a.starts_with(p); }))
      o.args.insert(o.args.end(), args.begin() + first, args.begin() + i + 1);
  }
  o.vpiAccess = o.vpiAccess || !o.vpi.empty() || !o.vpiSystf.empty();
  if (o.vpiAccess) o.args.push_back("--vpi-access=full");
  if (o.vpiAccess && o.emit != EmitKind::None && o.emit != EmitKind::Executable)
    return std::unexpected(
        "a VPI application (--vpi) runs in `--run` or in a program (--emit=exe), not in a library or another output");
  if (!o.vpiSystf.empty() && o.emit != EmitKind::Executable)
    return std::unexpected(
        "--vpi-systf needs --emit=exe: it names the tasks of an application that only the program loads");
  if (o.emit != EmitKind::None &&
      (!o.dump.empty() || !o.passes.dumpAfter.empty() || !o.evalPoint.empty() || o.stopAfterSet))
    return std::unexpected(
        "--emit writes an output; it cannot be combined with --stop-after, --dump, --dump-after or --eval, which stop "
        "before that");
  if (o.run && (!o.dump.empty() || !o.passes.dumpAfter.empty() || !o.evalPoint.empty()))
    return std::unexpected("--run cannot be combined with --dump, --dump-after or --eval, which stop before a run");
  if (!o.output.empty() && o.emit == EmitKind::None && o.codegen.gpu.empty() && o.dump.empty() &&
      o.passes.dumpAfter.empty() && o.evalPoint.empty())
    return std::unexpected("-o names an output, and nothing asks for one (--emit, --dump, --eval or --gpu does)");
  // --dump=<x> implies stopping after the stage that produces x.
  if (!o.dump.empty() && !o.stopAfterSet)
    for (const DumpInfo& d : kDumps)
      if (d.name == o.dump) o.stopAfter = d.stage;
  if (!o.passes.dumpAfter.empty() && !o.stopAfterSet) o.stopAfter = Stage::Opt;
  if (!o.evalPoint.empty() && !o.stopAfterSet) o.stopAfter = Stage::Opt;
  // --run interprets the AMIR as lowering produced it: the oracle does not depend on the optimizer.
  if (o.run) {
    if (o.emit != EmitKind::None) return std::unexpected("--run and --emit cannot be combined");
    if (!o.stopAfterSet) o.stopAfter = Stage::Lower;
  }
  if (o.cache.dir.empty())
    if (const char* env = std::getenv("VAMSC_CACHE_DIR")) o.cache.dir = env;
  if (!o.codegen.gpu.empty()) {
    const bool library = o.emit == EmitKind::SharedLib || o.emit == EmitKind::StaticLib,
               host = std::ranges::contains(o.codegen.gpu, GpuTarget::Host, &GpuTarget::kind);
    if (o.emit != EmitKind::None && !library)
      return std::unexpected(
          "--gpu makes a GPU image, or with --emit=shared or --emit=lib a library that holds images; it has no meaning "
          "with another --emit");
    if (library && host)
      return std::unexpected("--gpu=host is an object of its own for tests; it cannot go into a library");
    if (o.run) return std::unexpected("--run and --gpu cannot be combined");
    if (o.emit == EmitKind::None && o.codegen.gpu.size() != 1)
      return std::unexpected("--gpu with several targets needs --emit=shared or --emit=lib");
    if (o.emit == EmitKind::None && o.codegen.gpu[0].kind != GpuTarget::Nvptx64 && o.output.empty() && o.dump.empty())
      return std::unexpected("--gpu=amdgcn writes a binary file: name it with -o");
  }
  if (!o.runParams.empty() && !o.run && o.emit == EmitKind::None)
    return std::unexpected("--param needs --run or --emit");
  if (!o.runTolerance.empty() && !o.run) return std::unexpected("--tolerance needs --run");
  return o;
}

}  // namespace vams
