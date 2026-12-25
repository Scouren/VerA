#include "vams/driver/compilation.h"
#include "vams/mixed/mixed.h"

#include <algorithm>
#include <chrono>
#include <format>
#include <filesystem>
#include <fstream>
#include <optional>
#include <thread>

#include "../backend/object_cache.h"
#include "vams/driver/session.h"
#include "vams/run/amir_device.h"
#include "vams/run/digital_run.h"
#include "vams/run/runner.h"
#include "vams/sema/lints.h"
#include "vams/sema/port_ranges.h"
#include "vams/simd/kernels.h"

namespace vams {
namespace {

double nowMs() {
  using namespace std::chrono;
  return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

struct StageTimer {
  Compilation& c;
  Stage stage;
  double start = nowMs();
  StageTimer(Compilation& comp, Stage s) : c(comp), stage(s) {
    if (c.onStage) c.onStage(stage, true);
  }
  ~StageTimer() {
    if (c.onStage) c.onStage(stage, false);
    c.stageMs[idx(stage)] += nowMs() - start;
    c.lastStage = static_cast<int>(stage);
  }
};

}  // namespace

ElabHost Compilation::elabHost() const {
  ElabHost host;
  // Symbol -> module, as a direct-mapped array (the first definition of a name wins).
  auto index = std::make_shared<std::vector<uint32_t>>(strings.size(), kNone32);
  for (uint32_t i = 0; i < hir.modules.size(); ++i) {
    uint32_t& slot = (*index)[hir.modules[i].name.v];
    if (slot == kNone32) slot = i;
  }
  host.findModule = [this, index](Symbol name) -> const HModule* {
    return name.v < index->size() && (*index)[name.v] != kNone32 ? &hir.modules[(*index)[name.v]] : nullptr;
  };
  host.allModules = [this](std::vector<const HModule*>& out) {
    for (const HModule& m : hir.modules) out.push_back(&m);
  };
  return host;
}

namespace {
// The emit stage of one compilation, alive until the last of its tasks has run.
struct EmitJob {
  CodegenOptions codegen;
  std::vector<ModelInput> models;
  std::vector<size_t> begin;   // unit u: models [begin[u], begin[u + 1])
  struct Unit {
    ObjectCode code;
    std::vector<std::string> errors;   // per object
  };
  std::vector<Unit> results;
};

// Consecutive models as codegen units. `count` (--codegen-units) asks for so many of about
// equal size. By default the units are local: a large model is a unit, smaller ones form
// groups of about kUnitSize that end where a model's own name and size say so
// (be::boundaryAfter), so that growing, adding or removing a model changes its own unit
// and no other. Never derived from -j: the objects are the same whatever the threads.
constexpr size_t kUnitSize = 1200;   // AMIR instructions
std::vector<size_t> codegenUnits(std::span<const ModelInput> models, const StringInterner& strings, size_t count) {
  auto size = [](const ModelInput& in) { return in.analog->body.insts.size(); };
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
      if (size(models[i + 1]) >= kUnitSize || filled >= 3 * kUnitSize || be::boundaryAfter(strings.str(models[i].name()), size(models[i]), kUnitSize)) {
        begin.push_back(i + 1);
        filled = 0;
      }
    }
  }
  begin.push_back(models.size());
  return begin;
}
}  // namespace

namespace {
bool dumping(const Compilation& c, std::string_view what) { return c.options.dump == what; }

// AST -> HIR: names, types and constants of every module of the unit.
void analyzeUnit(Compilation& c, ThreadPool* threads) {
  StageTimer t(c, Stage::Sema);
  // Serial part: names and literals become ids, natures and disciplines are declared.
  resolveTokens(c.tokens, c.sm, c.strings, c.pool, c.tokenValues, threads);
  hier::applyTokenPatches(c.tokenPatches, c.tokenValues);
  SemaContext ctx{c.ast, c.tokens, c.sm, c.strings, c.pool, c.diags, c.language, c.tokenValues, &c.flatBuses, &c.benchParams};
  analyzeGlobals(ctx, c.hir.globals);
  // Parallel part: one task per module. A task reads the shared tables and writes
  // its own HModule and its own diagnostic sink, merged in module order below.
  std::vector<size_t> moduleItems;
  for (size_t i = 0; i < c.items.items.size(); ++i)
    if (c.items.items[i].kind == ItemKind::Module) moduleItems.push_back(i);
  c.hir.modules.resize(moduleItems.size());
  std::vector<DiagSink> semaSinks(moduleItems.size(), DiagSink(&c.options.diag));
  auto analyze = [&](size_t k) {
    SemaContext mc{c.ast, c.tokens, c.sm, c.strings, c.pool, semaSinks[k], c.language, c.tokenValues, &c.flatBuses, &c.benchParams};
    analyzeModule(mc, c.hir.globals, c.items.nodes[moduleItems[k]], c.items.items[moduleItems[k]].stableId, c.hir.modules[k]);
  };
  if (threads) {
    // The analysis makes new names and constants now and then (a folded constant, the
    // nets of a bus): those modules are analysed again, in order (base/interner.h).
    std::vector<uint8_t> again(moduleItems.size(), 0);
    c.strings.freeze(true);
    c.pool.freeze(true);
    threads->parallelFor(moduleItems.size(), [&](size_t k) {
      const uint32_t before = internMisses;
      analyze(k);
      again[k] = internMisses != before;
    });
    c.strings.freeze(false);
    c.pool.freeze(false);
    for (size_t k = 0; k < moduleItems.size(); ++k)
      if (again[k]) {
        semaSinks[k] = DiagSink(&c.options.diag);
        analyze(k);
      }
  } else {
    for (size_t k = 0; k < moduleItems.size(); ++k) analyze(k);
  }
  for (DiagSink& sink : semaSinks) c.diags.append(sink.all());
  if (dumping(c, "hir")) {
    dumpGlobals(c.hir.globals, c.strings, c.pool, c.output);
    for (const HModule& m : c.hir.modules) dumpModule(m, c.strings, c.pool, c.output);
  }
  if (dumping(c, "consts"))
    for (const HModule& m : c.hir.modules) dumpParamValues(m, c.strings, c.output);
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
  codegen.emit = o.emit;   // an OSDI library hides every symbol but OSDI's own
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
    in.digital = library && !o.codegen.testbenchDevice && mixed::ownDigitalModel(c, std::string(c.strings.str(in.name())));   // a testbench runs the whole digital half
    in.hir = &c.hir.modules[i];
    {   // the device contract's per-unknown tables, as the interpreter's device has them
      AmirDevice device(c, i);
      for (const DeviceUnknown& u : device.unknowns()) {
        in.abstol.push_back(std::isinf(u.abstol) ? 1e-6 : u.abstol);   // (a net without a potential)
        in.nodeset.push_back(u.hasNodeset ? u.nodeset : std::nan(""));
      }
      if (o.emit == EmitKind::Osdi) {
        const HModule& hm = c.hir.modules[i];
        const AmirModule& am = c.amir.modules[i];
        auto natureOf = [&](uint32_t net, bool potential) {
          ModelInput::Nature out;
          InternId d = net < hm.nets.size() ? hm.nets[net].discipline : InternId();
          InternId nat = !d.valid() ? InternId() : potential ? c.pool.discipline(d).potential : c.pool.discipline(d).flow;
          if (!nat.valid()) return out;
          const InternPool::NatureKey k = c.pool.nature(nat);
          auto str = [&](Symbol s) { return s.valid() ? std::string(c.strings.str(s)) : std::string(); };
          out = {str(k.name), str(k.access), str(k.units), k.abstol.valid() ? c.pool.value(k.abstol).asReal() : 0.0};
          return out;
        };
        for (uint32_t net = 0; net < am.nets.size(); ++net) in.unknownNature.push_back(natureOf(net, true)), in.residualNature.push_back(natureOf(net, false));
        for (const AmirModule::FlowBranch& f : am.flows) {
          const uint32_t net = f.pos != kNone32 ? f.pos : f.neg;
          in.unknownNature.push_back(natureOf(net, false)), in.residualNature.push_back(natureOf(net, true));
        }
      }
      in.ddtAbstol = device.ddtAbstols(), in.ddtNode = device.ddtNodes();
      std::vector<DeclMeta> rows;
      std::string why;
      if (device.declMeta(rows, why))
        for (const DeclMeta& r : rows) in.meta.push_back(ModelInput::Meta{r.kind, r.name, r.desc, r.units, r.hasDesc, r.hasUnits});
    }
    models.push_back(in);
  }
  if (kernelDump) {
    for (const ModelInput& in : models)
      if (std::string gap = printKernelDump(*in.analog, codegen, c.target, c.strings, c.output); !gap.empty())   // the kernels do not compile this module
        c.diags.report(DiagId::Unimplemented).arg(gap + " (module `" + std::string(c.strings.str(in.name())) + "`)");
    return;
  }
  if (models.empty()) {
    if ((o.emit != EmitKind::None && !(library && c.mixed)) || !o.codegen.gpu.empty()) c.diags.report(DiagId::EmitNothing);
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
      auto at = [&](const GpuGap& g) { return g.origin ? tokenSpan(c.ast, NodeId(g.origin)) : DiagSpan{}; };
      auto d = c.diags.report(gpuOnly ? DiagId::GpuRefused : DiagId::GpuMissing, at(gaps[0]));
      d.arg(c.strings.str(models[i].name())).arg(gpuGapText(gaps)).label("needs the run-time library, which a GPU does not have");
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
      std::string image = compileGpuImage(kernels, c.strings, codegen, o.codegen.gpu[0], c.target, irDump ? &ir : nullptr, error);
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
  job->results.resize(units + (o.emit == EmitKind::None ? 0 : onGpu.size() * o.codegen.gpu.size()));   // then one object per GPU image
  const IrDump dumpKind = !irDump ? IrDump::None : dumping(c, "llvm") ? IrDump::Emitted : IrDump::Optimized;
  WorkQueue own;
  WorkQueue& work = queue ? *queue : own;
  for (size_t k = units; k < job->results.size(); ++k)
    work.add(WorkQueue::kFirst - 2, [&c, job, k, units, model = onGpu[(k - units) / o.codegen.gpu.size()], index = (k - units) % o.codegen.gpu.size()] {
      job->results[k].code = compileGpuBlob(job->models[model], index, c.strings, job->codegen, job->codegen.gpu[index], c.target);
    });
  for (size_t u = 0; u < units; ++u)
    work.add(WorkQueue::kFirst - 1, [&c, &work, job, u, dumpKind, wantObject = o.emit != EmitKind::None] {
      EmitJob::Unit& r = job->results[u];
      r.code = compileModels(std::span<const ModelInput>(job->models).subspan(job->begin[u], job->begin[u + 1] - job->begin[u]), c.strings, job->codegen, c.target, dumpKind, wantObject);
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
// VA0907: what an ac analysis of the library will have in place of the operator's small signal.
void reportOsdiSmallSignal(Compilation& c, DiagSink& sink, const AmirModule& m, uint32_t call) {
  const Builtin b = static_cast<Builtin>(m.body.insts[call].a);
  const char* instead = "in an ac analysis its static gain stands at every frequency";
  const char* help = nullptr;
  switch (b) {
    case Builtin::Absdelay:
      instead = "in an ac analysis the input passes without its delay";
      help = "--osdi-absdelay=pade makes a delay that only parameters decide a rational filter, in every analysis";
      break;
    case Builtin::AcStim: instead = "OSDI has no small-signal sources, it is 0 in an ac analysis"; break;
    case Builtin::Idtmod: instead = "in an ac analysis its output does not follow the input"; break;
    case Builtin::LaplaceZp: case Builtin::LaplaceZd: case Builtin::LaplaceNp: case Builtin::LaplaceNd:
      help = "a laplace filter whose coefficients are constants or expressions of parameters is exact";
      break;
    default: break;
  }
  const DiagSpan at = tokenSpan(c.ast, NodeId(m.body.origin[call]));
  if (help) sink.report(DiagId::OsdiSmallSignal, at).arg(info(b).spelling).arg(instead).help(help);
  else sink.report(DiagId::OsdiSmallSignal, at).arg(info(b).spelling).arg(instead);
}
}  // namespace

void runPipeline(Compilation& c, ThreadPool* threads, WorkQueue* queue) {
  const Options& o = c.options;
  auto wants = [&](Stage s) { return static_cast<int>(s) <= static_cast<int>(o.stopAfter); };
  auto dumping = [&](std::string_view what) { return o.dump == what; };
  const bool machineCode = wants(Stage::Emit) && (o.emit != EmitKind::None || !o.codegen.gpu.empty() || dumping("kernel") || dumping("llvm") || dumping("llvm-opt"));
  if (o.inputs.empty()) return;
  const std::string& path = o.inputs[0];
  c.language = languageFor(o, path);

  // ---- load ---------------------------------------------------------------------------
  if (o.hasSourceText) {
    c.root = c.sm.addVirtualFile(path, o.sourceText);
  } else {
    auto loaded = c.sm.loadFile(path);
    if (!loaded) {
      c.diags.report(DiagId::DriverCannotOpen).arg(path).arg(loaded.error());
      return;
    }
    c.root = *loaded;
  }
  LexOptions lexOptions;
  lexOptions.keepTrivia = o.keepTrivia;
  auto rawFor = [&](FileId f) -> const RawTokens& {
    std::unique_ptr<RawTokens>& slot = c.rawTokens[f.v];
    if (!slot) {
      slot = std::make_unique<RawTokens>();
      lex(c.sm, f, lexOptions, c.diags, *slot, threads);
    }
    return *slot;
  };

  // ---- lex ----------------------------------------------------------------------------
  {
    StageTimer t(c, Stage::Lex);
    const RawTokens& raw = rawFor(c.root);
    if (dumping("tokens")) dumpRawTokens(raw, c.sm, c.output);
  }
  if (!wants(Stage::Preprocess)) return;

  // ---- preprocess ---------------------------------------------------------------------
  {
    StageTimer t(c, Stage::Preprocess);
    PpOptions pp;
    pp.language = c.language;
    pp.includeDirs = o.includeDirs;
    pp.fileIncludeDirs = o.fileIncludeDirs;
    pp.defines = o.defines;
    pp.std = o.std;
    pp.protectKeyFiles = o.protectKeyFiles;
    pp.protectKeys = o.protectKeys;
    pp.protectIv = o.protectIv;
    pp.licenseLibraries = o.licenseLibraries;
    pp.runs = o.run;
    PpHost host;
    host.tokens = rawFor;
    host.openFile = [&](const std::string& p) { return c.sm.loadFile(p).value_or(FileId()); };
    preprocess(c.sm, c.root, pp, host, c.diags, c.tokens);
    // Text decrypted from a protected envelope is not printed (IEEE 1364-2005 clause 28);
    // --dump=tokens shows the root file's raw tokens, which hold only the ciphertext.
    if (c.sm.hasProtectedText() && ((!o.dump.empty() && o.dump != "tokens") || !o.passes.dumpAfter.empty())) {
      c.diags.report(DiagId::ProtectNoDump).arg(!o.dump.empty() ? "--dump=" + o.dump : "--dump-after=" + o.passes.dumpAfter);
      return;
    }
    if (dumping("pp")) dumpTokenStream(c.tokens, c.sm, c.output);
  }
  if (!wants(Stage::Parse)) return;

  // ---- parse --------------------------------------------------------------------------
  {
    StageTimer t(c, Stage::Parse);
    parse(c.tokens, c.sm, c.language, c.diags, c.ast, threads);
    if (o.passes.verifyEach)
      if (auto ok = verifyAst(c.ast, c.tokens.size()); !ok) c.diags.report(DiagId::IrVerifyFailed).arg("the syntax tree").arg("parse").arg(ok.error());
    if (dumping("ast")) dumpAst(c.ast, c.tokens, c.sm, c.output);
  }
  if (!wants(Stage::Hier)) return;

  // ---- hierarchy ----------------------------------------------------------------------
  // A mixed-signal design is split into its analog and digital programs (mixed/mixed.h);
  // the analog program goes on from here. An analog hierarchy becomes one flat module per
  // top-level instance (hier/flatten.h); `--dump=elab` shows the hierarchy itself.
  if (!c.diags.hasErrors()) checkPortRanges(c), lintSource(c);
  if (!c.diags.hasErrors() && !dumping("elab")) {
    StageTimer t(c, Stage::Hier);
    if (mixed::wantsSplit(c, threads)) {
      mixed::split(c);
      if (mixed::digitalOnly(c)) return;   // nothing analog: the digital simulator has checked it all
    } else {
      mixed::check(c);   // a Verilog-AMS design kept whole: the mixed-signal rules still apply
    }
    if (!c.diags.hasErrors()) {
      if (hier::needsFlattening(c)) hier::flatten(c);
      else if (!c.mixed) hier::applyTestbenchOverrides(c);
    }
  }
  // Later stages assume a well-formed tree: stop here if the source had syntax errors.
  if (!wants(Stage::Items) || c.diags.hasErrors()) return;

  // ---- items --------------------------------------------------------------------------
  {
    StageTimer t(c, Stage::Items);
    buildItemTree(c.ast, c.tokens, c.sm, c.strings, path, c.items, !wants(Stage::Sema) || dumping("items"));
    if (dumping("items")) dumpItemTree(c.items, c.strings, c.output);
  }
  if (!wants(Stage::Sema)) return;

  // ---- sema ---------------------------------------------------------------------------
  analyzeUnit(c, threads);
  if (!o.vpi.empty())   // an application may read the variables of analog blocks (LRM 11.6.10): each keeps its value in memory
    for (HModule& m : c.hir.modules)
      for (HVar& v : m.vars) v.output |= v.function == kNone32;
  if (!wants(Stage::Elab) || c.diags.hasErrors()) return;

  // ---- elaborate ----------------------------------------------------------------------
  {
    StageTimer t(c, Stage::Elab);
    ElabOptions eo;
    if (!o.top.empty()) eo.top = c.strings.intern(o.top);
    ElabHost host = c.elabHost();
    elaborate(host, c.ast, c.strings, c.pool, eo, c.diags, c.elab);
    if (dumping("elab")) dumpElaboration(c.elab, host, c.strings, c.output);
  }
  if (!wants(Stage::Lower) || c.diags.hasErrors()) return;

  // ---- lower + optimise: one independent task per module -------------------------------
  // Each task reads its HModule and writes its own slot; diagnostics go to a per-task
  // sink and are merged in module order, so the result is identical for any -j.
  if (c.shapedByParams)
    for (HModule& m : c.hir.modules)
      for (HParam& p : m.params) p.compileTime = true;
  if (!c.shapeNames.empty())
    for (HModule& m : c.hir.modules)
      for (HParam& p : m.params) p.shape = c.shapeNames.contains(std::string(c.strings.str(m.name)) + "." + std::string(c.strings.str(p.name)));
  size_t n = c.hir.modules.size();
  if (c.language == Language::Verilog) {   // no analog IR: `--run`, programs and libraries come from the digital simulator's elaboration
    if (!wants(Stage::Emit)) return;
    if (o.emit != EmitKind::None || !o.codegen.gpu.empty()) c.diags.report(DiagId::EmitNothing);
    return;
  }
  c.amir.modules.resize(n);
  std::vector<DiagSink> sinks(n, DiagSink(&c.options.diag));
  std::vector<std::string> passDumps(n);
  auto forEachModule = [&](auto&& fn) {
    if (threads) threads->parallelFor(n, fn);
    else
      for (size_t i = 0; i < n; ++i) fn(i);
  };
  {
    StageTimer t(c, Stage::Lower);
    forEachModule([&](size_t i) { lowerModuleToAmir(c.hir.modules[i], c.ast, c.pool, c.strings, sinks[i], c.amir.modules[i], o.run || machineCode); });
    if (o.emit == EmitKind::Osdi && !o.codegen.testbenchDevice)   // in order: the names are interned; a testbench knows the source's unknowns only
      for (size_t i = 0; i < n; ++i) {
        AmirModule& m = c.amir.modules[i];
        osdiNets(m, [&](std::string_view s) { return c.strings.intern(s); }, static_cast<uint32_t>(o.codegen.osdiPade));
        for (uint32_t call : osdiWithoutSmallSignal(m)) reportOsdiSmallSignal(c, sinks[i], m, call);
      }
  }
  if (wants(Stage::Opt)) {
    StageTimer t(c, Stage::Opt);
    forEachModule([&](size_t i) {
      if (!sinks[i].hasErrors()) runPasses(c.amir.modules[i], o.passes, c.strings, sinks[i], &passDumps[i]);
    });
  }
  for (size_t i = 0; i < n; ++i) {
    c.diags.append(sinks[i].all());
    c.output += passDumps[i];
  }
  if (c.diags.hasErrors() || !wants(Stage::Opt)) return;
  if (dumping("amir"))
    for (const AmirModule& m : c.amir.modules) printAmir(m, c.strings, c.output);
  if (!o.evalPoint.empty()) {
    bool any = false;
    std::string why;
    for (const AmirModule& m : c.amir.modules) {
      if (!hasContributions(m)) continue;
      auto point = parseEvalPoint(m, c.strings, o.evalPoint);
      if (!point) {   // the point names nets of another module
        why = point.error();
        continue;
      }
      dumpEval(m, *point, c.strings, c.output);
      any = true;
    }
    if (!any) c.usageError = "--eval: " + (why.empty() ? std::string("no module has analog contributions") : why);
  }
  if (!wants(Stage::Emit)) return;
  if (std::string why; o.emit != EmitKind::None && mixed::digitalHalfDropped(c, why)) {
    c.diags.report(DiagId::Unimplemented).arg("compiled code for " + why);
    return;
  }

  // ---- emit: AMIR -> LLVM -> object code, one task per codegen unit ---------------------
  if (machineCode) emitMachineCode(c, threads, queue);
}

void renderCompilationDiagnostics(Compilation& c, const RenderOptions& render, bool summary, std::string& err) {
  std::vector<Diagnostic> ds = c.diags.all();
  DiagContext ctx{c.sm, &c.tokens};
  sortDiagnostics(ds, ctx);   // deterministic order, whatever produced them
  renderDiagnostics(ds, ctx, render, err);
  if (!summary || render.format != ErrorFormat::Human) return;
  uint32_t errors = c.diags.errorCount(), warnings = c.diags.warningCount();
  if (errors == 0 && warnings == 0) return;
  auto plural = [](uint32_t n, const char* word) { return std::to_string(n) + " " + word + (n == 1 ? "" : "s"); };
  const std::string& name = c.options.inputs.empty() ? std::string("<input>") : c.options.inputs[0];
  auto paint = [&](const char* code, const std::string& s) { return render.color ? std::string(code) + s + "\x1b[0m" : s; };
  if (errors) {
    err += paint("\x1b[1;31m", "error") + ": `" + name + "`: " + plural(errors, "error") + (warnings ? ", " + plural(warnings, "warning") : "") + "\n";
    if (c.options.diag.errorLimit < errors) err += "note: only the first " + std::to_string(c.options.diag.errorLimit) + " errors are shown (--error-limit)\n";
    for (const Diagnostic& d : ds)
      if (d.severity >= Severity::Error) {
        err += "note: run `vamsc --explain " + std::string(info(d.id).code) + "` for a detailed explanation of the first error\n";
        break;
      }
  } else {
    err += paint("\x1b[1;33m", "warning") + ": `" + name + "`: " + plural(warnings, "warning") + "\n";
  }
}

std::string statsReport(const Compilation& c) {
  std::string s;
  size_t source = c.root.valid() ? c.sm.text(c.root).size() : 0;
  auto row = [&](std::string_view what, size_t count, size_t bytes) {
    s += std::format("  {:<22} {:>10}  {:>10} bytes  {:>6.1f} bytes each\n", what, count, bytes, count ? double(bytes) / double(count) : 0.0);
  };
  s += "table sizes for `" + (c.options.inputs.empty() ? std::string() : c.options.inputs[0]) + "` (" + std::to_string(source) + " bytes of source):\n";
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
std::optional<TestbenchEmbed> testbenchEmbed(const std::vector<std::unique_ptr<Compilation>>& units, const std::string& top, const Options& options, const std::string& diagnostics) {
  if (units.empty()) return std::nullopt;
  const Compilation& c = *units[0];
  if (!c.root.valid() || c.language == Language::Verilog || options.inputs.empty()) return std::nullopt;
  std::string_view text = c.sm.text(c.root);
  // Any `//!` line makes the source a testbench (`--run` runs a source without directives
  // as one point at t = 0 too; a source with only harness lines like `//! lrm` is run so).
  if (!text.starts_with("//!") && text.find("\n//!") == std::string_view::npos) return std::nullopt;
  auto parsedTb = parseTestbench(text);
  size_t module = testbenchModule(c, parsedTb ? &*parsedTb : nullptr);   // as `vamsc --run` picks it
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
    tb.unknownNames.push_back({u.name, u.pos, u.neg});   // as the runner finds them (`I(<p>)` by "<p>")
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
      size_t rest = k;   // the last psweep column varies fastest, as in the runner
      std::vector<size_t> digit(parsed->psweeps.size());
      for (size_t col = parsed->psweeps.size(); col-- > 0;) {
        size_t n = std::max<size_t>(1, parsed->psweeps[col].values.size());
        digit[col] = rest % n;
        rest /= n;
      }
      for (size_t col = 0; col < parsed->psweeps.size(); ++col)
        if (!parsed->psweeps[col].values.empty()) set(parsed->psweeps[col].name, parsed->psweeps[col].values[digit[col]]);
      std::string report;
      if (!device.bind(settings, report)) continue;
      for (const DeviceParam& p : device.params())
        if (p.aliasOf.empty()) card.values.push_back(p.value);   // the parameters; aliases follow them in params()
      tb.cards.push_back(std::move(card));
    }
  }
  return tb;
}
// `//! psweep` of parameters the structure of the top module depends on: the module once more
// for each combination of their values, as `vamsc --run` does it (src/run/run.cpp).
bool addStructures(TestbenchEmbed& tb, const Compilation& c, const std::string& top, const Options& options, ThreadPool* pool, std::vector<std::string>& objects, std::string& err) {
  size_t module = 0;
  while (c.strings.str(c.hir.modules[module].name) != top) ++module;
  const std::vector<std::string> names = structuralParams(c, module);
  if (names.empty()) return true;
  auto shapeOf = [&](const std::vector<std::pair<std::string, double>>& settings) {
    ShapeValues shape;
    for (const std::string& name : names)
      for (const auto& [set, value] : settings)
        if (set == name && (shape.empty() || shape.back().first != name)) shape.emplace_back(name, value);
        else if (set == name) shape.back().second = value;
    return shape;
  };
  std::vector<std::pair<std::string, double>> first;   // what the module is compiled with already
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
      err += "vamsc: `//! psweep` asks for more than " + std::to_string(StructuredDevice::kMost) + " structures of module `" + top + "`\n";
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
    objects.insert(objects.end(), std::make_move_iterator(unit[0]->objects.begin()), std::make_move_iterator(unit[0]->objects.end()));
    tb.structures.push_back(std::move(*s));
  }
  return true;
}
}  // namespace

namespace {
int compileInputs(const Options& options, ThreadPool* pool, std::string& out, std::string& err, bool stderrIsTerminal);
}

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
    if (options.cache.stats) {   // `vamsc --cache-stats`: what the directory holds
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
  if (options.watch) return runWatch(options, render);
  if (!options.simd.empty() && !simd::selectKernels(options.simd)) {
    err += "vamsc: --simd=" + options.simd + ": this build or this CPU has no such kernel set (available:";
    for (const simd::Kernels* k : simd::usableKernels()) err += std::string(" ") + k->name;
    err += ")\n";
    return 2;
  }

  if (options.emit == EmitKind::Osdi && options.codegen.freezeParams) {
    err += "vamsc: --freeze-params cannot be combined with --emit=osdi: an OSDI model takes its parameters from the simulator's netlist\n";
    return 2;
  }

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
      err += "vamsc: --cache-verify: " + m + ": the cache held something else than LLVM and the linker make now (replaced)\n";
      status = std::max(status, 1);
    }
  if (options.cache.stats) err += cache ? cache->statsReport() : "object cache: none (" + whyNoCache + ")\n";
  return status;
}

namespace {
int compileInputs(const Options& options, ThreadPool* pool, std::string& out, std::string& err, bool stderrIsTerminal) {
  RenderOptions render;
  render.format = options.errorFormat;
  render.color = options.color == ColorMode::Always || (options.color == ColorMode::Auto && stderrIsTerminal);
  // A check of Verilog is its elaboration by the digital simulator, which knows all of the
  // language; its files are one compilation unit. The analog forms are not made for it.
  if (options.emit == EmitKind::None && !options.run && options.codegen.gpu.empty() && static_cast<int>(options.stopAfter) > static_cast<int>(Stage::Parse)) {
    Options verilog = options, others = options;
    std::erase_if(verilog.inputs, [&](const std::string& input) { return languageFor(options, input) != Language::Verilog; });
    std::erase_if(others.inputs, [&](const std::string& input) { return languageFor(options, input) == Language::Verilog; });
    if (!verilog.inputs.empty()) {
      if (const std::string form = !options.dump.empty() ? "--dump=" + options.dump : !options.evalPoint.empty() ? "--eval" : ""; !form.empty()) {
        err += "vamsc: " + form + ": this form exists for analog modules, `" + verilog.inputs[0] + "` is Verilog\n";
        return 2;
      }
      verilog.stopAfter = Stage::Elab;
      verilog.stopAfterSet = true;
      const int status = runDigital(verilog, out, err, stderrIsTerminal);
      return others.inputs.empty() ? status : std::max(status, compileInputs(others, pool, out, err, stderrIsTerminal));
    }
  }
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
  // `--run` of a Verilog design does not go through sema and AMIR (see below).
  // `--emit=exe` of a Verilog design: compiled from what the digital simulator binds
  // (src/backend/digital_exe.cpp, backend-digital hook).
  if (options.emit == EmitKind::Executable && !options.run && languageFor(options, options.inputs[0]) == Language::Verilog)
    return buildDigitalExecutable(options, out, err, stderrIsTerminal);
  if ((options.emit == EmitKind::SharedLib || options.emit == EmitKind::StaticLib) && !options.run &&
      languageFor(options, options.inputs[0]) == Language::Verilog)
    return buildDigitalLibrary(options, out, err, stderrIsTerminal);
  if (options.emit == EmitKind::Osdi && !options.run && languageFor(options, options.inputs[0]) == Language::Verilog) {
    err += "error[VA0902]: an OSDI device from a Verilog design is not implemented yet: OSDI has no digital half\n";
    return 1;
  }
  bool digitalRun = options.run && languageFor(options, options.inputs[0]) == Language::Verilog;
  // VPI hook: an analog run's applications are loaded before semantic analysis, so the
  // analog system tasks and functions they register are known (Verilog-AMS 12.32).
  if (options.run && !digitalRun && !options.vpi.empty() && !loadVpiApplications(options, err)) return 1;
  if (digitalRun) {
  } else if (n == 1) {
    compileUnit(0);
  } else {
    for (size_t i = 0; i < n; ++i) queue.add(WorkQueue::kFirst, [&compileUnit, i] { compileUnit(i); });
    queue.run(pool);
    for (auto& unit : units)
      if (unit->finishEmit) unit->finishEmit();
  }

  if (options.run) {
    // A Verilog design runs on the digital reference simulator, which elaborates the syntax
    // tree itself (src/run/digital_run.cpp); the analog testbench runner below needs AMIR.
    if (digitalRun) return runDigital(options, out, err, stderrIsTerminal);
    // The testbench of the first input; further inputs are compiled (they may be what it instantiates).
    bool failed = false;
    for (size_t i = 0; i < n; ++i) {
      renderCompilationDiagnostics(*units[i], render, true, err);
      failed = failed || units[i]->diags.hasErrors();
    }
    if (failed) return 1;
    if (options.stopAfter != Stage::Lower) {
      out += units[0]->output;
      return 0;
    }
    RunOptions ro;
    ro.params = options.runParams;
    ro.tolerance = options.runTolerance;
    return runTestbench(*units[0], ro, out, err);
  }

  bool failed = false;
  std::string emitted;
  std::string diagnosticsOnly;   // what an executable's testbench embeds: the diagnostics, not --time or --stats (reproducible builds)
  for (size_t i = 0; i < n; ++i) {   // results are reported in input order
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
      err += std::format("  total  {:>9.3f} ms   {} lines   {:.0f} lines/s\n", total, lines, total > 0 ? lines / (total / 1000.0) : 0.0);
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
      for (const InstanceNode& node : c.elab.nodes)   // default top: the first elaborated root that has generated code
        if (top.empty() && node.parent == kNone32 && std::ranges::contains(c.modelNames, std::string(c.strings.str(node.moduleName))))
          top = c.strings.str(node.moduleName);
    }
    // A split Verilog-AMS design without analog modules: the digital half is the program
    // (src/backend/digital_exe.cpp, backend-digital hook).
    if (options.emit == EmitKind::Executable && n == 1 && mixedDigitalOnly(*units[0])) return buildMixedDigitalOnly(*units[0], options, err, err);
    const bool library = options.emit == EmitKind::SharedLib || options.emit == EmitKind::StaticLib;
    // A source with a testbench: its module is the last elaborated root (as for `--run`),
    // and that is the executable's top unless --top says otherwise (and the analog half a
    // shared library's digital half links to).
    const bool libraryMixed = library && n == 1 && mixedWithDigital(*units[0]);
    if ((options.emit == EmitKind::Executable || libraryMixed) && options.top.empty() && !units.empty() && units[0]->root.valid()) {
      const Compilation& c = *units[0];
      std::string_view text = c.sm.text(c.root);
      if (text.starts_with("//!") || text.find("\n//!") != std::string_view::npos) {
        auto parsedTb = parseTestbench(text);
        size_t module = testbenchModule(c, parsedTb ? &*parsedTb : nullptr);   // as `vamsc --run` picks it
        if (module != SIZE_MAX && std::ranges::contains(names, std::string(c.strings.str(c.hir.modules[module].name)))) top = c.strings.str(c.hir.modules[module].name);
        else
          for (const InstanceNode& node : c.elab.nodes)
            if (node.parent == kNone32 && std::ranges::contains(names, std::string(c.strings.str(node.moduleName)))) top = c.strings.str(node.moduleName);
      }
    }
    TargetInfo target = units[0]->target;
    if (target.triple.empty()) {   // a design without analog modules: nothing asked for it yet
      auto t = resolveTarget(options.codegen);
      if (!t) {
        err += "vamsc: " + t.error() + "\n";
        return 2;
      }
      target = *t;
    }
    if (options.emit == EmitKind::Executable && !std::ranges::contains(names, top)) {
      err += "vamsc: " + (top.empty() ? std::string("no module with analog contributions or digital processes to build an executable from") : "`--top=" + top + "` is not such a module of the input") + "\n";
      return 1;
    }
    CodegenOptions codegen = options.codegen;
    codegen.emit = options.emit;
    ObjectCode registry;
    if (options.emit == EmitKind::Osdi) {   // the exported OSDI symbols: one descriptor per analog module of every input
      std::vector<OsdiModel> osdi;
      for (size_t i = 0; i < n; ++i) osdi.insert(osdi.end(), units[i]->osdiModels.begin(), units[i]->osdiModels.end());
      registry = compileOsdiRegistry(osdi, codegen, target);
    } else {
      // An executable from a source with `//!` lines runs that testbench (runtime/vams_tb.cpp)
      // and prints what `vamsc --run` prints: the testbench text, the unknowns' tolerances
      // as the interpreter's device has them, and what the compiler printed.
      std::optional<TestbenchEmbed> tb;
      if (options.emit == EmitKind::Executable) tb = testbenchEmbed(units, top, options, diagnosticsOnly);
      if (tb && !mixedWithDigital(*units[0]) && !addStructures(*tb, *units[0], top, options, pool, objects, err)) return 1;
      // The digital half of a split mixed-signal design (src/backend/digital_exe.cpp, backend-digital hook).
      if (tb && mixedWithDigital(*units[0]) && !addMixedDigital(*units[0], options, top, tb->mixed, objects, err)) return 1;
      TestbenchEmbed::Mixed half;   // a shared library's (vams_library_mixed)
      auto refuse = [&](const Compilation& c, DiagId id, const std::string& what) {   // the diagnostics of the units are printed already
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
          if (mixed::connectModule(c, name) || (n == 1 && !options.top.empty())) {   // without its digital half it is no model
            std::erase(names, name);
            continue;
          }
          return refuse(c, DiagId::Unimplemented, "a library with the digital half of `" + name + "`: a library holds one module that shares signals with its digital half, from one input (--top=" + name + " chooses it)");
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
      registry = compileRegistry(names, options.emit == EmitKind::Executable ? top : std::string(), codegen, target, tb ? &*tb : nullptr, &half);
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
    file.close();   // a full disk shows here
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
