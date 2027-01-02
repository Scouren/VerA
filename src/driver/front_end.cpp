// The front end of an analog or mixed-signal design: syntax tree to optimised analog IR. No back end.
#include <algorithm>

#include "stage_timer.h"
#include "vams/ir/control_deps.h"
#include "vams/mixed/mixed.h"
#include "vams/sema/lints.h"
#include "vams/sema/port_ranges.h"

namespace vams {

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
// AST -> HIR: names, types and constants of every module of the unit.
void analyzeUnit(Compilation& c, ThreadPool* threads) {
  StageTimer t(c, Stage::Sema);
  // Serial part: names and literals become ids, natures and disciplines are declared.
  resolveTokens(c.tokens, c.sm, c.strings, c.pool, c.tokenValues, threads);
  hier::applyTokenPatches(c.tokenPatches, c.tokenValues);
  SemaContext ctx{c.ast,
                  c.tokens,
                  c.sm,
                  c.strings,
                  c.pool,
                  c.diags,
                  c.language,
                  c.tokenValues,
                  &c.flatBuses,
                  &c.benchParams,
                  hier::runsDesign(c),
                  c.options.emit == EmitKind::Core};
  analyzeGlobals(ctx, c.hir.globals);
  // Parallel part: one task per module. A task reads the shared tables and writes
  // its own HModule and its own diagnostic sink, merged in module order below.
  std::vector<size_t> moduleItems;
  for (size_t i = 0; i < c.items.items.size(); ++i)
    if (c.items.items[i].kind == ItemKind::Module) moduleItems.push_back(i);
  c.hir.modules.resize(moduleItems.size());
  std::vector<DiagSink> semaSinks(moduleItems.size(), DiagSink(&c.options.diag));
  auto analyze = [&](size_t k) {
    SemaContext mc{c.ast,      c.tokens,      c.sm,         c.strings,      c.pool,   semaSinks[k],
                   c.language, c.tokenValues, &c.flatBuses, &c.benchParams, ctx.runs, c.options.emit == EmitKind::Core};
    analyzeModule(mc, c.hir.globals, c.items.nodes[moduleItems[k]], c.items.items[moduleItems[k]].stableId,
                  c.hir.modules[k]);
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
    case Builtin::LaplaceZp:
    case Builtin::LaplaceZd:
    case Builtin::LaplaceNp:
    case Builtin::LaplaceNd:
      help = "a laplace filter whose coefficients are constants or expressions of parameters is exact";
      break;
    default: break;
  }
  const DiagSpan at = tokenSpan(c.ast, NodeId(m.body.origin[call]));
  if (help)
    sink.report(DiagId::OsdiSmallSignal, at).arg(info(b).spelling).arg(instead).help(help);
  else
    sink.report(DiagId::OsdiSmallSignal, at).arg(info(b).spelling).arg(instead);
}

// A mixed-signal design is split into its analog and digital programs (mixed/mixed.h); the analog program
// goes on. An analog hierarchy becomes one flat module per top-level instance (hier/flatten.h). False:
// nothing analog is left.
bool flattenUnit(Compilation& c) {
  StageTimer t(c, Stage::Hier);
  hier::collectBenchParams(c);
  if (mixed::wantsSplit(c)) {
    const std::string unknown = hier::addTestbenchOverrides(c);  // for both halves
    hier::collectShapeNames(c, true);
    mixed::split(c);
    if (mixed::digitalOnly(c)) {  // the digital simulator has checked it all
      if (!unknown.empty()) c.usageError = "the design has no parameter `" + unknown + "` at its top";
      return false;
    }
  } else {
    mixed::check(c);  // a design kept whole: the mixed-signal rules still apply
  }
  if (c.diags.hasErrors()) return true;
  if (hier::needsFlattening(c))
    hier::flatten(c);
  else if (!c.mixed)
    hier::applyTestbenchOverrides(c);
  return true;
}

void elaborateUnit(Compilation& c) {
  StageTimer t(c, Stage::Elab);
  ElabOptions eo;
  if (!c.options.top.empty()) eo.top = c.strings.intern(c.options.top);
  ElabHost host = c.elabHost();
  elaborate(host, c.ast, c.strings, c.pool, eo, c.diags, c.elab);
  if (dumping(c, "elab")) dumpElaboration(c.elab, host, c.strings, c.output);
}

// What the code needs to know of parameters that decided the structure of the design.
void markStructuralParams(Compilation& c) {
  for (HModule& m : c.hir.modules)
    for (HParam& p : m.params) {
      if (c.shapedByParams) p.compileTime = true;
      if (!c.shapeNames.empty())
        p.shape = c.shapeNames.contains(std::string(c.strings.str(m.name)) + "." + std::string(c.strings.str(p.name)));
    }
}

// VA0911: noise that the interface has no form for.
void reportLostNoise(Compilation& c, DiagSink& sink, const AmirModule& m) {
  for (uint32_t i = 0; i < m.body.insts.size(); ++i) {
    const ir::Inst& in = m.body.insts[i];
    if (static_cast<AOp>(in.op) != AOp::CallN) continue;
    const Builtin b = static_cast<Builtin>(in.a);
    if (b == Builtin::NoiseTable || b == Builtin::NoiseTableLog)
      sink.report(DiagId::NoiseTableLost, tokenSpan(c.ast, NodeId(m.body.origin[i])))
          .arg(info(b).spelling)
          .arg(c.options.emit == EmitKind::Osdi ? "OSDI gives a simulator white and 1/f noise only"
               : argCellsOf(m, in).size() == 2  ? "its file cannot be read"
                                                : "the numbers of its table are not the card's alone");
  }
}

bool isDiscontinuity(const ir::Inst& in) {
  return static_cast<AOp>(in.op) == AOp::SysTask && static_cast<SysTask>(in.a) == SysTask::Discontinuity;
}
// The syntax nodes of the `$discontinuity` calls that run by an event, in a module whose events are still calls. What an event of
// a device of --emit=core does sets its state `jumped`; at the first point and behind the last one there is no step to begin anew.
std::vector<uint32_t> jumpsOfEvents(const AmirModule& m) {
  std::vector<uint32_t> out;
  if (std::ranges::none_of(m.body.insts, isDiscontinuity)) return out;
  ControlDeps on(m.body);
  auto happened = [&](auto&& self, uint32_t v) -> bool {  // an event, where v holds
    const ir::Inst& in = m.body.insts[v];
    if (static_cast<AOp>(in.op) == AOp::LogOr) return self(self, in.a) && self(self, in.b);
    return static_cast<AOp>(in.op) == AOp::CallOp && info(static_cast<Builtin>(in.a)).cls == BuiltinClass::Event;
  };
  for (uint32_t k = 0; k < m.body.blocks.size(); ++k) {
    const ir::Block& b = m.body.blocks[k];
    for (uint32_t i = b.first; i < b.first + b.count; ++i)
      if (isDiscontinuity(m.body.insts[i]) && std::ranges::any_of(on.of(k), [&](uint32_t from) {
            const ir::Block& by = m.body.blocks[from];
            return happened(happened, m.body.insts[by.first + by.count - 1].a);
          }))
        out.push_back(m.body.origin[i]);
  }
  return out;
}
// VA0913, of the module as it is emitted: the other ones. (Of degree -1: vams_core_layout.rejects.)
void reportLostJumps(Compilation& c, DiagSink& sink, const AmirModule& m, const std::vector<uint32_t>& announced) {
  for (uint32_t i = 0; i < m.body.insts.size(); ++i) {
    if (!isDiscontinuity(m.body.insts[i]) || std::ranges::contains(announced, m.body.origin[i])) continue;
    if (const std::vector<uint32_t> cells = argCellsOf(m, m.body.insts[i]);
        !cells.empty() && m.body.insts[cells[0]].a != kNone32)
      if (const ir::Inst& degree = m.body.insts[m.body.insts[cells[0]].a];
          static_cast<AOp>(degree.op) == AOp::Const && m.consts[degree.a] < 0.0)
        continue;
    sink.report(DiagId::CoreDiscontinuity, tokenSpan(c.ast, NodeId(m.body.origin[i])));
  }
}

// HIR -> AMIR -> optimised AMIR, one independent task per module: each reads its HModule and writes its
// own slot and its own diagnostics, merged in module order, so the result is the same for any -j.
void lowerUnit(Compilation& c, ThreadPool* threads, bool optimise, bool machineCode) {
  const Options& o = c.options;
  const size_t n = c.hir.modules.size();
  c.amir.modules.resize(n);
  std::vector<DiagSink> sinks(n, DiagSink(&c.options.diag));
  std::vector<std::string> passDumps(n);
  std::vector<std::vector<uint32_t>> announced(n);  // jumpsOfEvents
  auto forEachModule = [&](auto&& fn) {
    if (threads) return threads->parallelFor(n, fn);
    for (size_t i = 0; i < n; ++i) fn(i);
  };
  {
    StageTimer t(c, Stage::Lower);
    forEachModule([&](size_t i) {
      lowerModuleToAmir(c.hir.modules[i], c.ast, c.pool, c.strings, sinks[i], c.amir.modules[i], o.run || machineCode);
    });
    for (size_t i = 0; o.emit == EmitKind::Core && !o.codegen.testbenchDevice && i < n; ++i)
      mixed::coreHalf(c, i, sinks[i]);
    // In order: the names are interned. (A testbench knows the source's unknowns only.)
    for (size_t i = 0; o.emit == EmitKind::Core && !o.codegen.testbenchDevice && i < n; ++i)
      coreNets(c.amir.modules[i], [&](std::string_view s) { return c.strings.intern(s); });
    for (size_t i = 0; o.emit == EmitKind::Core && i < n; ++i) announced[i] = jumpsOfEvents(c.amir.modules[i]);
    for (size_t i = 0; o.emit == EmitKind::Core && i < n; ++i)
      coreOperators(
          c.amir.modules[i], [&](std::string_view s) { return c.strings.intern(s); },
          {.initial = false, .others = true, .nets = !o.codegen.testbenchDevice, .read = [&](const std::string& file) {
             c.alsoRead.push_back(file);
           }});
    for (size_t i = 0; (o.emit == EmitKind::Core || o.emit == EmitKind::Osdi) && i < n; ++i)
      reportLostNoise(c, sinks[i], c.amir.modules[i]);
    for (size_t i = 0; o.emit == EmitKind::Osdi && !o.codegen.testbenchDevice && i < n; ++i) {
      AmirModule& m = c.amir.modules[i];
      osdiNets(m, [&](std::string_view s) { return c.strings.intern(s); }, static_cast<uint32_t>(o.codegen.osdiPade));
      for (uint32_t call : osdiWithoutSmallSignal(m)) reportOsdiSmallSignal(c, sinks[i], m, call);
    }
  }
  if (optimise) {
    StageTimer t(c, Stage::Opt);
    forEachModule([&](size_t i) {
      if (!sinks[i].hasErrors()) runPasses(c.amir.modules[i], o.passes, c.strings, sinks[i], &passDumps[i]);
    });
  }
  for (size_t i = 0; i < n; ++i) {
    if (o.emit == EmitKind::Core) reportLostJumps(c, sinks[i], c.amir.modules[i], announced[i]);
    c.diags.append(sinks[i].all());
    c.output += passDumps[i];
  }
}

// --eval: every module with contributions at the point, if the point names its nets.
void evalUnit(Compilation& c) {
  bool any = false;
  std::string why;
  for (const AmirModule& m : c.amir.modules) {
    if (!hasContributions(m)) continue;
    if (auto point = parseEvalPoint(m, c.strings, c.options.evalPoint)) {
      dumpEval(m, *point, c.strings, c.output);
      any = true;
    } else {
      why = point.error();
    }
  }
  if (!any) c.usageError = "--eval: " + (why.empty() ? std::string("no module has analog contributions") : why);
}
}  // namespace

bool runFrontEnd(Compilation& c, ThreadPool* threads) {
  if (!parseInput(c, threads)) return false;
  const Options& o = c.options;
  auto wants = [&](Stage s) {
    return s <= o.stopAfter;
  };
  const bool dumpsCode = dumping(c, "kernel") || dumping(c, "llvm") || dumping(c, "llvm-opt");
  const bool machineCode = wants(Stage::Emit) && (o.emit != EmitKind::None || !o.codegen.gpu.empty() || dumpsCode);

  // The later stages assume a well-formed tree.
  if (c.diags.hasErrors()) return false;
  checkPortRanges(c);
  lintSource(c);
  if (c.diags.hasErrors()) return false;
  if (!dumping(c, "elab") && !flattenUnit(c)) return false;  // `--dump=elab` shows the hierarchy itself
  if (!wants(Stage::Items) || c.diags.hasErrors()) return false;

  {
    StageTimer t(c, Stage::Items);
    const bool all = !wants(Stage::Sema) || dumping(c, "items");
    buildItemTree(c.ast, c.tokens, c.sm, c.strings, o.inputs[0], c.items, all);
    if (dumping(c, "items")) dumpItemTree(c.items, c.strings, c.output);
  }
  if (!wants(Stage::Sema)) return false;

  analyzeUnit(c, threads);
  if (o.vpiAccess)  // an application may read the variables of analog blocks (LRM 11.6.10): each keeps its value
    for (HModule& m : c.hir.modules)
      for (HVar& v : m.vars) v.output |= v.function == kNone32;
  if (!wants(Stage::Elab) || c.diags.hasErrors()) return false;

  elaborateUnit(c);
  if (!wants(Stage::Lower) || c.diags.hasErrors()) return false;
  if (c.language == Language::Verilog) return false;  // no analog IR (`--dump=hir` and the like stop before)

  markStructuralParams(c);
  lowerUnit(c, threads, wants(Stage::Opt), machineCode);
  if (c.diags.hasErrors() || !wants(Stage::Opt)) return false;
  if (dumping(c, "amir"))
    for (const AmirModule& m : c.amir.modules) printAmir(m, c.strings, c.output);
  if (!o.evalPoint.empty()) evalUnit(c);
  if (!wants(Stage::Emit)) return false;
  if (std::string why; o.emit != EmitKind::None && mixed::digitalHalfDropped(c, why)) {
    c.diags.report(DiagId::Unimplemented).arg("compiled code for " + why);
    return false;
  }
  return machineCode;
}

}  // namespace vams
