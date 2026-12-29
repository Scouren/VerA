#include "vams/driver/compilation.h"
#include "vams/mixed/mixed.h"

#include <algorithm>
#include <format>
#include <filesystem>
#include <fstream>
#include <optional>
#include <thread>

#include "../backend/digital_gen.h"
#include "../backend/object_cache.h"
#include "stage_timer.h"
#include "vams/driver/session.h"
#include "vams/run/amir_device.h"
#include "vams/run/digital_run.h"
#include "vams/run/runner.h"
#include "vams/simd/kernels.h"

namespace vams {
namespace {
// The emit stage of one compilation, alive until the last of its tasks has run.
struct EmitJob {
  CodegenOptions codegen;
  std::vector<ModelInput> models;
  std::vector<size_t> begin;  // unit u: models [begin[u], begin[u + 1])
  struct Unit {
    ObjectCode code;
    std::vector<std::string> errors;  // per object
  };
  std::vector<Unit> results;
};

// Consecutive models as codegen units. `count` (--codegen-units) asks for so many of about
// equal size. By default the units are local: a large model is a unit, smaller ones form
// groups of about kUnitSize that end where a model's own name and size say so
// (be::boundaryAfter), so that growing, adding or removing a model changes its own unit
// and no other. Never derived from -j: the objects are the same whatever the threads.
constexpr size_t kUnitSize = 1200;  // AMIR instructions
std::vector<size_t> codegenUnits(std::span<const ModelInput> models, const StringInterner& strings, size_t count) {
  auto size = [](const ModelInput& in) {
    return in.analog->body.insts.size();
  };
  std::vector<size_t> begin{0};
  if (count != 0) {
    count = std::min(count, models.size());
    size_t total = 0;
    for (const ModelInput& in : models) total += size(in);
    for (size_t i = 0, seen = 0; i + 1 < models.size(); ++i) {
      seen += size(models[i]);
      if (begin.size() < count && seen * count >= total * begin.size()) begin.push_back(i + 1);
    }
  } else {
    for (size_t i = 0, filled = 0; i + 1 < models.size(); ++i) {
      filled += size(models[i]);
      if (size(models[i + 1]) >= kUnitSize || filled >= 3 * kUnitSize ||
          be::boundaryAfter(strings.str(models[i].name()), size(models[i]), kUnitSize)) {
        begin.push_back(i + 1);
        filled = 0;
      }
    }
  }
  begin.push_back(models.size());
  return begin;
}

// AMIR -> LLVM -> object code, one task per codegen unit; or an IR dump.
void emitMachineCode(Compilation& c, ThreadPool* threads, WorkQueue* queue) {
  const Options& o = c.options;
  const bool kernelDump = dumping(c, "kernel"), irDump = dumping(c, "llvm") || dumping(c, "llvm-opt");
  const size_t n = c.amir.modules.size();
  StageTimer t(c, Stage::Emit);
  auto target = resolveTarget(o.codegen);
  if (!target) {
    c.diags.report(DiagId::BackendFailed).arg(target.error());
    return;
  }
  c.target = *target;
  CodegenOptions codegen = o.codegen;
  codegen.emit = o.emit;  // an OSDI library hides every symbol but OSDI's own
  // The small-signal kernels (eval_small_signal, backend-lib hook): what a testbench's ac
  // or noise analysis asks of the device. Its `//!` lines name one.
  if ((o.emit == EmitKind::Executable || o.codegen.testbenchDevice) && c.root.valid()) {
    std::string_view text = c.sm.text(c.root);
    for (size_t at = 0; at < text.size() && !codegen.smallSignal;) {
      size_t end = std::min(text.find('\n', at), text.size());
      std::string_view line = text.substr(at, end - at);
      at = end + 1;
      if (!line.starts_with("//!")) continue;
      for (std::string_view w : {"analysis ac", "analysis noise", "frequencies", "acdyn", "acstim", "acsol"})
        if (line.find(w) != std::string_view::npos) codegen.smallSignal = true;
    }
  }
  // A model is a module with contributions. (The digital models of a library: addDigitalModels.)
  std::vector<ModelInput> models;
  const bool library = o.emit == EmitKind::SharedLib || o.emit == EmitKind::StaticLib;
  for (size_t i = 0; i < n; ++i) {
    ModelInput in;
    if (library && (o.codegen.domainErrors || o.codegen.testbenchDevice)) c.amir.modules[i].domainErrors = true;
    // An executable takes every analog module, with contributions or not: its testbench
    // runs the module as `vamsc --run` does, whatever the module does.
    if (!hasContributions(c.amir.modules[i]) && o.emit != EmitKind::Executable && !o.codegen.testbenchDevice) continue;
    in.analog = &c.amir.modules[i];
    in.digital =
        library && !o.codegen.testbenchDevice &&
        mixed::ownDigitalModel(c, std::string(c.strings.str(in.name())));  // a testbench runs the whole digital half
    in.hir = &c.hir.modules[i];
    {  // the device contract's per-unknown tables, as the interpreter's device has them
      AmirDevice device(c, i);
      for (const DeviceUnknown& u : device.unknowns()) {
        in.abstol.push_back(std::isinf(u.abstol) ? 1e-6 : u.abstol);  // (a net without a potential)
        in.nodeset.push_back(u.hasNodeset ? u.nodeset : std::nan(""));
      }
      if (o.emit == EmitKind::Osdi) {
        const HModule& hm = c.hir.modules[i];
        const AmirModule& am = c.amir.modules[i];
        auto natureOf = [&](uint32_t net, bool potential) {
          ModelInput::Nature out;
          InternId d = net < hm.nets.size() ? hm.nets[net].discipline : InternId();
          InternId nat = !d.valid()  ? InternId()
                         : potential ? c.pool.discipline(d).potential
                                     : c.pool.discipline(d).flow;
          if (!nat.valid()) return out;
          const InternPool::NatureKey k = c.pool.nature(nat);
          auto str = [&](Symbol s) {
            return s.valid() ? std::string(c.strings.str(s)) : std::string();
          };
          out = {str(k.name), str(k.access), str(k.units), k.abstol.valid() ? c.pool.value(k.abstol).asReal() : 0.0};
          return out;
        };
        for (uint32_t net = 0; net < am.nets.size(); ++net)
          in.unknownNature.push_back(natureOf(net, true)), in.residualNature.push_back(natureOf(net, false));
        for (const AmirModule::FlowBranch& f : am.flows) {
          const uint32_t net = f.pos != kNone32 ? f.pos : f.neg;
          in.unknownNature.push_back(natureOf(net, false)), in.residualNature.push_back(natureOf(net, true));
        }
      }
      in.ddtAbstol = device.ddtAbstols(), in.ddtNode = device.ddtNodes();
      std::vector<DeclMeta> rows;
      std::string why;
      if (device.declMeta(rows, why))
        for (const DeclMeta& r : rows)
          in.meta.push_back(ModelInput::Meta{r.kind, r.name, r.desc, r.units, r.hasDesc, r.hasUnits});
    }
    models.push_back(in);
  }
  if (kernelDump) {
    for (const ModelInput& in : models)
      if (std::string gap = printKernelDump(*in.analog, codegen, c.strings, c.output);
          !gap.empty())  // the kernels do not compile this module
        c.diags.report(DiagId::Unimplemented).arg(gap + " (module `" + std::string(c.strings.str(in.name())) + "`)");
    return;
  }
  if (models.empty()) {
    if ((o.emit != EmitKind::None && !(library && c.mixed)) || !o.codegen.gpu.empty())
      c.diags.report(DiagId::EmitNothing);
    return;
  }
  // --gpu: the modules that can be GPU kernels; the others are named, each construct once at
  // its first use. Without --emit the image is all there is, so a refusal is an error.
  const bool gpuOnly = !o.codegen.gpu.empty() && o.emit == EmitKind::None;
  std::vector<size_t> onGpu;
  if (!o.codegen.gpu.empty()) {
    bool refused = false;
    for (const GpuTarget& gpu : o.codegen.gpu)
      if (std::string why = gpuTargetError(gpu); !why.empty()) {
        c.diags.report(DiagId::BackendFailed).arg("--gpu=" + gpu.name() + ": " + why);
        return;
      }
    for (size_t i = 0; i < models.size(); ++i) {
      const std::vector<GpuGap> gaps = gpuGaps(*models[i].analog, codegen, c.strings);
      if (gaps.empty()) {
        onGpu.push_back(i);
        continue;
      }
      refused = true;
      auto at = [&](const GpuGap& g) {
        return g.origin ? tokenSpan(c.ast, NodeId(g.origin)) : DiagSpan{};
      };
      auto d = c.diags.report(gpuOnly ? DiagId::GpuRefused : DiagId::GpuMissing, at(gaps[0]));
      d.arg(c.strings.str(models[i].name()))
          .arg(gpuGapText(gaps))
          .label("needs the run-time library, which a GPU does not have");
      for (size_t g = 1; g < gaps.size(); ++g)
        if (gaps[g].origin) d.secondary(at(gaps[g]), "and " + gaps[g].what);
    }
    if (gpuOnly) {
      if (refused) return;
      if (onGpu.empty()) {
        c.diags.report(DiagId::EmitNothing);
        return;
      }
      std::vector<ModelInput> kernels;
      for (size_t i : onGpu) kernels.push_back(models[i]);
      std::string error, ir;
      std::string image =
          compileGpuImage(kernels, c.strings, codegen, o.codegen.gpu[0], c.target, irDump ? &ir : nullptr, error);
      if (!error.empty()) c.diags.report(DiagId::BackendFailed).arg(error);
      c.output += irDump ? ir : image;
      return;
    }
  }
  // One codegen unit is one task: it builds its LLVM IR and adds a task per LLVM module
  // (src/backend/llvm_compile.cpp) to the same queue. An IR dump uses one unit.
  auto job = std::make_shared<EmitJob>();
  job->codegen = codegen;
  job->begin = irDump ? std::vector<size_t>{0, models.size()} : codegenUnits(models, c.strings, o.codegen.units);
  job->models = std::move(models);
  const size_t units = job->begin.size() - 1;
  job->results.resize(
      units + (o.emit == EmitKind::None ? 0 : onGpu.size() * o.codegen.gpu.size()));  // then one object per GPU image
  const IrDump dumpKind = !irDump ? IrDump::None : dumping(c, "llvm") ? IrDump::Emitted : IrDump::Optimized;
  WorkQueue own;
  WorkQueue& work = queue ? *queue : own;
  for (size_t k = units; k < job->results.size(); ++k)
    work.add(WorkQueue::kFirst - 2, [&c, job, k, units, model = onGpu[(k - units) / o.codegen.gpu.size()],
                                     index = (k - units) % o.codegen.gpu.size()] {
      job->results[k].code =
          compileGpuBlob(job->models[model], index, c.strings, job->codegen, job->codegen.gpu[index], c.target);
    });
  for (size_t u = 0; u < units; ++u)
    work.add(WorkQueue::kFirst - 1, [&c, &work, job, u, dumpKind, wantObject = o.emit != EmitKind::None] {
      EmitJob::Unit& r = job->results[u];
      r.code = compileModels(
          std::span<const ModelInput>(job->models).subspan(job->begin[u], job->begin[u + 1] - job->begin[u]), c.strings,
          job->codegen, c.target, dumpKind, wantObject);
      r.errors.resize(r.code.deferred.size());
      for (size_t k = 0; k < r.code.deferred.size(); ++k)
        work.add(r.code.deferred[k].weight, [job, &r, k] {
          r.code.objects[k] = r.code.deferred[k].compile(r.errors[k]);
          r.code.deferred[k].compile = nullptr;
        });
    });
  // Once the queue is empty: results in unit order, whatever thread made them.
  c.finishEmit = [&c, job] {
    for (EmitJob::Unit& r : job->results) {
      if (!r.code.error.empty()) c.diags.report(DiagId::BackendFailed).arg(r.code.error);
      if (!r.code.unimplemented.empty()) c.diags.report(DiagId::Unimplemented).arg(r.code.unimplemented);
      for (const std::string& e : r.errors)
        if (!e.empty()) c.diags.report(DiagId::BackendFailed).arg(e);
      c.output += r.code.ir;
      for (std::string& object : r.code.objects) c.objects.push_back(std::move(object));
      for (OsdiModel& m : r.code.osdi) c.osdiModels.push_back(std::move(m));
    }
    for (const ModelInput& in : job->models) c.modelNames.emplace_back(c.strings.str(in.name()));
  };
  if (!queue) {
    own.run(threads);
    c.finishEmit();
    c.finishEmit = nullptr;
  }
}
}  // namespace

void runPipeline(Compilation& c, ThreadPool* threads, WorkQueue* queue) {
  if (runFrontEnd(c, threads)) emitMachineCode(c, threads, queue);
}

std::string statsReport(const Compilation& c) {
  std::string s;
  size_t source = c.root.valid() ? c.sm.text(c.root).size() : 0;
  auto row = [&](std::string_view what, size_t count, size_t bytes) {
    s += std::format("  {:<22} {:>10}  {:>10} bytes  {:>6.1f} bytes each\n", what, count, bytes,
                     count ? double(bytes) / double(count) : 0.0);
  };
  s += "table sizes for `" + (c.options.inputs.empty() ? std::string() : c.options.inputs[0]) + "` (" +
       std::to_string(source) + " bytes of source):\n";
  row("tokens", c.tokens.size(), c.tokens.toks.bytesUsed());
  row("syntax nodes", c.ast.size(), c.ast.bytesUsed());
  size_t exprs = 0, exprBytes = 0, insts = 0, instBytes = 0;
  for (const HModule& m : c.hir.modules) {
    exprs += m.exprs.size();
    exprBytes += m.exprs.bytesUsed();
  }
  for (const AmirModule& m : c.amir.modules) {
    insts += m.body.insts.size();
    instBytes += m.body.bytesUsed();
  }
  row("HIR expressions", exprs, exprBytes);
  row("AMIR instructions", insts, instBytes);
  row("interned strings", c.strings.size(), c.strings.bytesUsed());
  row("interned values", c.pool.size(), c.pool.bytesUsed());
  return s;
}

namespace {
// The testbench of the source an executable is built from (see compileRegistry), if the
// source has one and its module is the executable's top. `vamsc --run` decides the same
// things in runTestbench (src/run/run.cpp).
std::optional<TestbenchEmbed> testbenchEmbed(const std::vector<std::unique_ptr<Compilation>>& units,
                                             const std::string& top, const Options& options,
                                             const std::string& diagnostics) {
  if (units.empty()) return std::nullopt;
  const Compilation& c = *units[0];
  if (!c.root.valid() || c.language == Language::Verilog || options.inputs.empty()) return std::nullopt;
  std::string_view text = c.sm.text(c.root);
  // Any `//!` line makes the source a testbench (`--run` runs a source without directives
  // as one point at t = 0 too; a source with only harness lines like `//! lrm` is run so).
  if (!text.starts_with("//!") && text.find("\n//!") == std::string_view::npos) return std::nullopt;
  auto parsedTb = parseTestbench(text);
  size_t module = testbenchModule(c, parsedTb ? &*parsedTb : nullptr);  // as `vamsc --run` picks it
  if (module == SIZE_MAX || c.strings.str(c.hir.modules[module].name) != top) return std::nullopt;
  TestbenchEmbed tb;
  tb.text = std::string(text);
  tb.input = options.inputs[0];
  tb.title = std::filesystem::path(options.inputs[0]).stem().string();
  tb.diagnostics = diagnostics;
  tb.set = options.runParams;
  RunOptions ro;
  runTimescale(c, module, ro);
  tb.timeUnit = ro.timeUnit, tb.timePrecision = ro.timePrecision;
  for (const HModule& m : c.hir.modules)
    if (!m.instances.empty()) tb.unsupported = "a module hierarchy (instances)";
  AmirDevice device(c, module);
  for (const DeviceUnknown& u : device.unknowns()) {
    tb.abstol.push_back(u.abstol);
    tb.unknownNames.push_back({u.name, u.pos, u.neg});  // as the runner finds them (`I(<p>)` by "<p>")
    tb.nodeset.push_back(u.hasNodeset ? u.nodeset : std::nan(""));
  }
  if (std::string why; !device.chargeSites(tb.charges, why)) tb.charges.clear();
  for (const DeviceParam& p : device.params())
    if (!p.aliasOf.empty()) tb.aliases.emplace_back(p.name, p.aliasOf);
  // The cards the runner will ask for without --param (`//! param`, then each combination
  // of the `//! psweep` values), bound here where dependent defaults can be evaluated.
  if (auto parsed = parseTestbench(text)) {
    if (mixedWithDigital(c) && tb.unsupported.empty()) tb.unsupported = mixedSweepRefused(c, module, *parsed);
    // An alias sets its parameter (LRM 3.4.7): the runner names the parameter in the card.
    auto paramName = [&](const std::string& name) -> std::string {
      for (const DeviceParam& p : device.params())
        if (p.name == name) return p.aliasOf.empty() ? name : p.aliasOf;
      return {};
    };
    size_t combinations = 1;
    for (const TbParam& p : parsed->psweeps) combinations *= std::max<size_t>(1, p.values.size());
    for (size_t k = 0; k < combinations && k < 256; ++k) {
      TestbenchEmbed::Card card;
      std::vector<ParamSetting> settings;
      auto set = [&](const std::string& written, double v) {
        std::string name = paramName(written);
        if (name.empty()) return;
        card.settings.emplace_back(name, v);
        ParamSetting ps;
        ps.name = name;
        ps.value = v;
        settings.push_back(std::move(ps));
      };
      for (const TbParam& p : parsed->params)
        if (!p.values.empty()) set(p.name, p.values[0]);
      size_t rest = k;  // the last psweep column varies fastest, as in the runner
      std::vector<size_t> digit(parsed->psweeps.size());
      for (size_t col = parsed->psweeps.size(); col-- > 0;) {
        size_t n = std::max<size_t>(1, parsed->psweeps[col].values.size());
        digit[col] = rest % n;
        rest /= n;
      }
      for (size_t col = 0; col < parsed->psweeps.size(); ++col)
        if (!parsed->psweeps[col].values.empty())
          set(parsed->psweeps[col].name, parsed->psweeps[col].values[digit[col]]);
      std::string report;
      if (!device.bind(settings, report)) continue;
      for (const DeviceParam& p : device.params())
        if (p.aliasOf.empty()) card.values.push_back(p.value);  // the parameters; aliases follow them in params()
      tb.cards.push_back(std::move(card));
    }
  }
  return tb;
}
// `//! psweep` of parameters the structure of the top module depends on: the module once more
// for each combination of their values, as `vamsc --run` does it (src/run/run.cpp).
bool addStructures(TestbenchEmbed& tb, const Compilation& c, const std::string& top, const Options& options,
                   ThreadPool* pool, std::vector<std::string>& objects, std::string& err) {
  size_t module = 0;
  while (c.strings.str(c.hir.modules[module].name) != top) ++module;
  const std::vector<std::string> names = structuralParams(c, module);
  if (names.empty()) return true;
  auto shapeOf = [&](const std::vector<std::pair<std::string, double>>& settings) {
    ShapeValues shape;
    for (const std::string& name : names)
      for (const auto& [set, value] : settings)
        if (set == name && (shape.empty() || shape.back().first != name))
          shape.emplace_back(name, value);
        else if (set == name)
          shape.back().second = value;
    return shape;
  };
  std::vector<std::pair<std::string, double>> first;  // what the module is compiled with already
  if (auto parsed = parseTestbench(tb.text))
    for (const TbParam& p : parsed->params)
      if (!p.values.empty()) first.emplace_back(p.name, p.values[0]);
  first.insert(first.end(), tb.set.begin(), tb.set.end());
  tb.given = shapeOf(first);
  std::vector<ShapeValues> made{tb.given};
  for (const TestbenchEmbed::Card& card : tb.cards) {
    auto settings = card.settings;
    settings.insert(settings.end(), tb.set.begin(), tb.set.end());
    const ShapeValues shape = shapeOf(settings);
    if (std::ranges::contains(made, shape)) continue;
    if (made.size() == StructuredDevice::kMost) {
      err += "vamsc: `//! psweep` asks for more than " + std::to_string(StructuredDevice::kMost) +
             " structures of module `" + top + "`\n";
      return false;
    }
    made.push_back(shape);
    Options one = options;
    one.inputs = {options.inputs[0]};
    one.runParams.insert(one.runParams.end(), shape.begin(), shape.end());
    one.codegen.symbolSuffix = "$s" + std::to_string(made.size());
    std::vector<std::unique_ptr<Compilation>> unit;
    unit.push_back(std::make_unique<Compilation>(one));
    runPipeline(*unit[0], pool);
    if (unit[0]->diags.hasErrors()) {
      renderCompilationDiagnostics(*unit[0], RenderOptions{}, false, err);
      return false;
    }
    std::optional<TestbenchEmbed> s = testbenchEmbed(unit, top, options, std::string());
    if (!s) continue;
    s->given = shape;
    s->suffix = one.codegen.symbolSuffix;
    objects.insert(objects.end(), std::make_move_iterator(unit[0]->objects.begin()),
                   std::make_move_iterator(unit[0]->objects.end()));
    tb.structures.push_back(std::move(*s));
  }
  return true;
}
}  // namespace

namespace {
int compileInputs(const Options& options, ThreadPool* pool, std::string& out, std::string& err, bool stderrIsTerminal);

// What the options ask of these inputs that cannot be done; parseArgs has looked at the options alone.
std::string inputsError(const Options& o) {
  const bool verilog = languageFor(o, o.inputs[0]) == Language::Verilog,
             output = o.run || o.emit != EmitKind::None || !o.codegen.gpu.empty();
  if (o.emit == EmitKind::Osdi && o.codegen.freezeParams)
    return "--freeze-params cannot be combined with --emit=osdi: an OSDI model takes its parameters from the "
           "simulator's netlist";
  if (verilog && !o.codegen.gpu.empty())
    return "--gpu: `" + o.inputs[0] + "` is Verilog; GPU kernels are made of analog modules";
  if (verilog && output && !o.runParams.empty())
    return "--param sets a parameter of an analog module; `" + o.inputs[0] +
           "` is Verilog, whose top parameters a `defparam` or an instance sets";
  if (verilog && !o.runTolerance.empty())
    return "--tolerance controls the analog time step; `" + o.inputs[0] + "` is Verilog";
  if (output)
    for (const std::string& input : o.inputs)
      if ((languageFor(o, input) == Language::Verilog) != verilog)
        return "`" + (verilog ? o.inputs[0] : input) + "` is Verilog and `" + (verilog ? input : o.inputs[0]) +
               "` is not: a run or an output is made of one of them (-x verilog-ams compiles both as Verilog-AMS)";
  if (std::ifstream file(o.vpiTestbench); !o.vpiTestbench.empty() && !file)
    return "--vpi-testbench=" + o.vpiTestbench + ": cannot open it";
  std::error_code ignored;
  const std::filesystem::path directory = std::filesystem::path(o.output).parent_path();
  if (!directory.empty() && !std::filesystem::is_directory(directory, ignored))
    return "cannot write `" + o.output + "`: there is no directory `" + directory.string() + "`";
  if (!o.output.empty() && std::filesystem::is_directory(o.output, ignored))
    return "cannot write `" + o.output + "`: it is a directory";
  if (!o.output.empty())
    for (const std::string& input : o.inputs)
      if (std::filesystem::equivalent(o.output, input, ignored))
        return "`" + input + "` is an input, it cannot be the output (-o) as well";
  return {};
}
}  // namespace

int runCompiler(const Options& options, std::string& out, std::string& err, bool stderrIsTerminal) {
  if (options.help) {
    out += usageText();
    return 0;
  }
  if (options.version) {
    out += "vamsc 0.1: Verilog, Verilog-A, Verilog-AMS\n";
    return 0;
  }
  if (!options.explain.empty()) {
    std::string_view text = explainDiagnostic(options.explain);
    if (text.empty()) {
      err += "vamsc: `" + options.explain + "` is not a diagnostic code (codes look like VA0201)\n";
      return 2;
    }
    out += text;
    return 0;
  }
  if (options.inputs.empty()) {
    if (options.cache.stats) {  // `vamsc --cache-stats`: what the directory holds
      std::string why;
      auto cache = be::ObjectCache::open(options.cache, why);
      out += cache ? cache->statsReport() : "object cache: none (" + why + ")\n";
      return 0;
    }
    err += "vamsc: no input files (see --help)\n";
    return 2;
  }
  RenderOptions render;
  render.format = options.errorFormat;
  render.color = options.color == ColorMode::Always || (options.color == ColorMode::Auto && stderrIsTerminal);
  if (!options.simd.empty() && !simd::selectKernels(options.simd)) {
    err += "vamsc: --simd=" + options.simd + ": this build or this CPU has no such kernel set (available:";
    for (const simd::Kernels* k : simd::usableKernels()) err += std::string(" ") + k->name;
    err += ")\n";
    return 2;
  }

  if (const std::string why = inputsError(options); !why.empty()) {
    err += "vamsc: " + why + "\n";
    return 2;
  }

  if (options.watch) return runWatch(options, render);

  unsigned jobs = options.jobs == 0 ? std::max(1u, std::thread::hardware_concurrency()) : options.jobs;
  std::unique_ptr<ThreadPool> pool = jobs > 1 ? std::make_unique<ThreadPool>(jobs) : nullptr;
  // Text for Yosys, from the elaborated design (src/rtlil/); no LLVM.
  if (options.emit == EmitKind::Rtlil && !options.run) return emitRtlil(options, out, err, stderrIsTerminal);
  if (options.emit == EmitKind::None) return compileInputs(options, pool.get(), out, err, stderrIsTerminal);

  // Machine code: the object cache, the threads and the link tools (BackendServices).
  std::string whyNoCache;
  std::unique_ptr<be::ObjectCache> cache = be::ObjectCache::open(options.cache, whyNoCache);
  BackendServices services;
  services.cache = cache.get();
  services.threads = pool.get();
  resolveTools(options.codegen, options.emit, services);
  Options with = options;
  with.codegen.services = &services;
  int status = compileInputs(with, pool.get(), out, err, stderrIsTerminal);
  if (cache)
    for (const std::string& m : cache->mismatches()) {
      err += "vamsc: --cache-verify: " + m +
             ": the cache held something else than LLVM and the linker make now (replaced)\n";
      status = std::max(status, 1);
    }
  if (options.cache.stats) err += cache ? cache->statsReport() : "object cache: none (" + whyNoCache + ")\n";
  return status;
}

namespace {
int compileInputs(const Options& options, ThreadPool* pool, std::string& out, std::string& err, bool stderrIsTerminal) {
  if (options.run) return runInputs(options, pool, out, err, stderrIsTerminal);
  RenderOptions render;
  render.format = options.errorFormat;
  render.color = options.color == ColorMode::Always || (options.color == ColorMode::Auto && stderrIsTerminal);
  // A check of Verilog is its elaboration by the digital simulator, which knows all of the
  // language; its files are one compilation unit. The analog forms are not made for it.
  if (options.emit == EmitKind::None && options.codegen.gpu.empty() &&
      static_cast<int>(options.stopAfter) > static_cast<int>(Stage::Parse)) {
    Options verilog = options, others = options;
    std::erase_if(verilog.inputs,
                  [&](const std::string& input) { return languageFor(options, input) != Language::Verilog; });
    std::erase_if(others.inputs,
                  [&](const std::string& input) { return languageFor(options, input) == Language::Verilog; });
    if (!verilog.inputs.empty()) {
      if (const std::string form = !options.dump.empty()        ? "--dump=" + options.dump
                                   : !options.evalPoint.empty() ? "--eval"
                                                                : "";
          !form.empty()) {
        err += "vamsc: " + form + ": this form exists for analog modules, `" + verilog.inputs[0] + "` is Verilog\n";
        return 2;
      }
      verilog.stopAfter = Stage::Elab;
      verilog.stopAfterSet = true;
      const int status = runDigital(verilog, out, err, stderrIsTerminal);
      return others.inputs.empty() ? status : std::max(status, compileInputs(others, pool, out, err, stderrIsTerminal));
    }
  }
  if (options.vpiAccess && options.emit == EmitKind::None && !loadVpiApplications(options, err))
    return 1;  // a check: its system tasks are known
  // Every input is its own compilation unit with its own tables, so units share nothing
  // and can be compiled on separate threads: one queue takes every input's front end, and
  // from it their codegen units and LLVM modules (base/work_queue.h), so all threads are
  // busy until the last module of the last input. With a single input the front end uses
  // the threads inside instead (one task per module).
  size_t n = options.inputs.size();
  std::vector<std::unique_ptr<Compilation>> units(n);
  WorkQueue queue;
  auto compileUnit = [&](size_t i) {
    Options one = options;
    one.inputs = {options.inputs[i]};
    units[i] = std::make_unique<Compilation>(one);
    runPipeline(*units[i], n == 1 ? pool : nullptr, n == 1 ? nullptr : &queue);
  };
  if (options.vpiAccess && options.emit == EmitKind::Executable)
    return buildVpiProgram(options, pool, out, err, stderrIsTerminal);
  // `--emit=exe` of a Verilog design: compiled from what the digital simulator binds
  // (src/backend/digital_exe.cpp, backend-digital hook).
  if (options.emit == EmitKind::Executable && languageFor(options, options.inputs[0]) == Language::Verilog)
    return buildDigitalExecutable(options, out, err, stderrIsTerminal);
  if ((options.emit == EmitKind::SharedLib || options.emit == EmitKind::StaticLib) &&
      languageFor(options, options.inputs[0]) == Language::Verilog)
    return buildDigitalLibrary(options, out, err, stderrIsTerminal);
  if (options.emit == EmitKind::Osdi && languageFor(options, options.inputs[0]) == Language::Verilog) {
    err += "error[VA0902]: an OSDI device from a Verilog design is not implemented yet: OSDI has no digital half\n";
    return 1;
  }
  if (n == 1) {
    compileUnit(0);
  } else {
    for (size_t i = 0; i < n; ++i) queue.add(WorkQueue::kFirst, [&compileUnit, i] { compileUnit(i); });
    queue.run(pool);
    for (auto& unit : units)
      if (unit->finishEmit) unit->finishEmit();
  }

  bool failed = false;
  std::string emitted;
  std::string
      diagnosticsOnly;  // what an executable's testbench embeds: the diagnostics, not --time or --stats (reproducible builds)
  for (size_t i = 0; i < n; ++i) {  // results are reported in input order
    Compilation& c = *units[i];
    size_t before = err.size();
    renderCompilationDiagnostics(c, render, true, err);
    diagnosticsOnly.append(err, before, std::string::npos);
    failed = failed || c.diags.hasErrors();
    if (!c.usageError.empty()) {
      err += "vamsc: " + c.usageError + "\n";
      return 2;
    }
    emitted += c.output;
    if (options.time) {
      size_t lines = 1;
      for (char ch : c.sm.text(c.root.valid() ? c.root : FileId(0))) lines += ch == '\n';
      double total = 0;
      err += "time for `" + options.inputs[i] + "`:\n";
      for (int s = 0; s <= c.lastStage; ++s) {
        total += c.stageMs[s];
        err += std::format("  {:<6} {:>9.3f} ms\n", kStageNames[s], c.stageMs[s]);
      }
      err += std::format("  total  {:>9.3f} ms   {} lines   {:.0f} lines/s\n", total, lines,
                         total > 0 ? lines / (total / 1000.0) : 0.0);
    }
    if (options.stats) err += statsReport(c);
  }
  if (options.emit != EmitKind::None) {
    out += emitted;
    if (failed) return 1;
    // Link: the objects of every unit, plus the table of models (and, for an
    // executable, which model `main` runs).
    double linkStart = nowMs();
    std::vector<std::string> objects, names;
    std::string top = options.top;
    for (size_t i = 0; i < n; ++i) {
      Compilation& c = *units[i];
      for (std::string& o : c.objects) objects.push_back(std::move(o));
      names.insert(names.end(), c.modelNames.begin(), c.modelNames.end());
      for (const InstanceNode& node : c.elab.nodes)  // default top: the first elaborated root that has generated code
        if (top.empty() && node.parent == kNone32 &&
            std::ranges::contains(c.modelNames, std::string(c.strings.str(node.moduleName))))
          top = c.strings.str(node.moduleName);
    }
    // A split Verilog-AMS design without analog modules: the digital half is the program
    // (src/backend/digital_exe.cpp, backend-digital hook).
    if (options.emit == EmitKind::Executable && n == 1 && mixedDigitalOnly(*units[0]))
      return buildMixedDigitalOnly(*units[0], options, err, err);
    const bool library = options.emit == EmitKind::SharedLib || options.emit == EmitKind::StaticLib;
    // A source with a testbench: its module is the last elaborated root (as for `--run`),
    // and that is the executable's top unless --top says otherwise (and the analog half a
    // shared library's digital half links to).
    const bool libraryMixed = library && n == 1 && mixedWithDigital(*units[0]);
    if ((options.emit == EmitKind::Executable || libraryMixed) && options.top.empty() && !units.empty() &&
        units[0]->root.valid()) {
      const Compilation& c = *units[0];
      std::string_view text = c.sm.text(c.root);
      if (text.starts_with("//!") || text.find("\n//!") != std::string_view::npos) {
        auto parsedTb = parseTestbench(text);
        size_t module = testbenchModule(c, parsedTb ? &*parsedTb : nullptr);  // as `vamsc --run` picks it
        if (module != SIZE_MAX && std::ranges::contains(names, std::string(c.strings.str(c.hir.modules[module].name))))
          top = c.strings.str(c.hir.modules[module].name);
        else
          for (const InstanceNode& node : c.elab.nodes)
            if (node.parent == kNone32 && std::ranges::contains(names, std::string(c.strings.str(node.moduleName))))
              top = c.strings.str(node.moduleName);
      }
    }
    if (std::vector<std::string> sorted = names;
        options.emit != EmitKind::Executable) {  // a library shows its models by name
      std::ranges::sort(sorted);
      if (const auto twice = std::ranges::adjacent_find(sorted); twice != sorted.end()) {
        err += "vamsc: two inputs define the module `" + *twice + "`: a library holds one of a name\n";
        return 1;
      }
    }
    TargetInfo target = units[0]->target;
    if (target.triple.empty()) {  // a design without analog modules: nothing asked for it yet
      auto t = resolveTarget(options.codegen);
      if (!t) {
        err += "vamsc: " + t.error() + "\n";
        return 2;
      }
      target = *t;
    }
    if (options.emit == EmitKind::Executable && !std::ranges::contains(names, top)) {
      err += "vamsc: " +
             (top.empty()
                  ? std::string("no module with analog contributions or digital processes to build an executable from")
                  : "`--top=" + top + "` is not such a module of the input") +
             "\n";
      return 1;
    }
    CodegenOptions codegen = options.codegen;
    codegen.emit = options.emit;
    ObjectCode registry;
    if (options.emit == EmitKind::Osdi) {  // the exported OSDI symbols: one descriptor per analog module of every input
      std::vector<OsdiModel> osdi;
      for (size_t i = 0; i < n; ++i) osdi.insert(osdi.end(), units[i]->osdiModels.begin(), units[i]->osdiModels.end());
      registry = compileOsdiRegistry(osdi, codegen, target);
    } else {
      // An executable from a source with `//!` lines runs that testbench (runtime/vams_tb.cpp)
      // and prints what `vamsc --run` prints: the testbench text, the unknowns' tolerances
      // as the interpreter's device has them, and what the compiler printed.
      std::optional<TestbenchEmbed> tb;
      if (options.emit == EmitKind::Executable) tb = testbenchEmbed(units, top, options, diagnosticsOnly);
      if (tb && !mixedWithDigital(*units[0]) && !addStructures(*tb, *units[0], top, options, pool, objects, err))
        return 1;
      // The digital half of a split mixed-signal design (src/backend/digital_exe.cpp, backend-digital hook).
      if (tb && mixedWithDigital(*units[0]) && !addMixedDigital(*units[0], options, top, tb->mixed, objects, err))
        return 1;
      TestbenchEmbed::Mixed half;  // a shared library's (vams_library_mixed)
      auto refuse = [&](const Compilation& c, DiagId id,
                        const std::string& what) {  // the diagnostics of the units are printed already
        DiagSink sink;
        if (auto d = sink.report(id); !what.empty()) d.arg(what);
        renderDiagnostics(sink.all(), DiagContext{c.sm, &c.tokens}, render, err);
        return 1;
      };
      // ... which it needs when the top module shares anything with it (a testbench runs all of it);
      // digital behaviour that shares nothing is a model of its own.
      for (size_t i = 0; library && i < n; ++i) {
        Compilation& c = *units[i];
        if (!c.mixed) continue;
        for (const std::string& name : c.modelNames) {
          if (options.codegen.testbenchDevice || !mixed::sharesDigital(c, name) || (n == 1 && name == top)) continue;
          if (mixed::connectModule(c, name) ||
              (n == 1 && !options.top.empty())) {  // without its digital half it is no model
            std::erase(names, name);
            continue;
          }
          return refuse(
              c, DiagId::Unimplemented,
              "a library with the digital half of `" + name +
                  "`: a library holds one module that shares signals with its digital half, from one input (--top=" +
                  name + " chooses it)");
        }
        if (!options.codegen.testbenchDevice || mixedDigitalOnly(c))
          if (!addDigitalModels(c, options, names, objects, err)) return 1;
      }
      const bool wholeHalf = libraryMixed && (options.codegen.testbenchDevice || mixed::sharesDigital(*units[0], top));
      if (wholeHalf && !std::ranges::contains(names, top)) {
        err += "vamsc: a split mixed-signal design whose top module `" + top + "` has no analog model\n";
        return 1;
      }
      if (wholeHalf && !addMixedDigital(*units[0], options, top, half, objects, err)) return 1;
      if (library && names.empty()) return refuse(*units[0], DiagId::EmitNothing, "");
      registry = compileRegistry(names, options.emit == EmitKind::Executable ? top : std::string(), codegen, target,
                                 tb ? &*tb : nullptr, &half);
    }
    if (std::string error = compileDeferred(registry, codegen, objects); !error.empty()) {
      err += "vamsc: " + error + "\n";
      return 1;
    }
    std::string output = options.output.empty() ? defaultOutputName(options.emit, options.inputs[0]) : options.output;
    if (auto linked = linkOutput(options.emit, objects, output, options.codegen, target); !linked) {
      err += "vamsc: " + linked.error() + "\n";
      return 1;
    }
    if (options.time) err += std::format("link     {:>9.3f} ms   -> {}\n", nowMs() - linkStart, output);
  } else if (!options.output.empty() && !failed) {
    std::ofstream file(options.output, std::ios::binary);
    file << emitted;
    file.close();  // a full disk shows here
    if (!file) {
      err += "vamsc: cannot write `" + options.output + "`\n";
      return 2;
    }
  } else {
    out += emitted;
  }
  return failed ? 1 : 0;
}

}  // namespace

}  // namespace vams
