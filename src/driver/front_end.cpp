// The front end of an analog or mixed-signal design: syntax tree to optimised analog IR. No back end.
#include "stage_timer.h"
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
  SemaContext ctx{c.ast,   c.tokens,   c.sm,          c.strings,    c.pool,
                  c.diags, c.language, c.tokenValues, &c.flatBuses, &c.benchParams};
  analyzeGlobals(ctx, c.hir.globals);
  // Parallel part: one task per module. A task reads the shared tables and writes
  // its own HModule and its own diagnostic sink, merged in module order below.
  std::vector<size_t> moduleItems;
  for (size_t i = 0; i < c.items.items.size(); ++i)
    if (c.items.items[i].kind == ItemKind::Module) moduleItems.push_back(i);
  c.hir.modules.resize(moduleItems.size());
  std::vector<DiagSink> semaSinks(moduleItems.size(), DiagSink(&c.options.diag));
  auto analyze = [&](size_t k) {
    SemaContext mc{c.ast,        c.tokens,   c.sm,          c.strings,    c.pool,
                   semaSinks[k], c.language, c.tokenValues, &c.flatBuses, &c.benchParams};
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
}  // namespace

bool runFrontEnd(Compilation& c, ThreadPool* threads) {
  if (!parseInput(c, threads)) return false;
  const Options& o = c.options;
  auto wants = [&](Stage s) {
    return static_cast<int>(s) <= static_cast<int>(o.stopAfter);
  };
  const bool machineCode = wants(Stage::Emit) && (o.emit != EmitKind::None || !o.codegen.gpu.empty() ||
                                                  dumping(c, "kernel") || dumping(c, "llvm") || dumping(c, "llvm-opt"));

  // ---- hierarchy ----------------------------------------------------------------------
  // A mixed-signal design is split into its analog and digital programs (mixed/mixed.h);
  // the analog program goes on from here. An analog hierarchy becomes one flat module per
  // top-level instance (hier/flatten.h); `--dump=elab` shows the hierarchy itself.
  if (!c.diags.hasErrors()) checkPortRanges(c), lintSource(c);
  if (!c.diags.hasErrors() && !dumping(c, "elab")) {
    StageTimer t(c, Stage::Hier);
    hier::collectBenchParams(c);
    if (mixed::wantsSplit(c)) {
      mixed::split(c);
      if (mixed::digitalOnly(c)) return false;  // nothing analog: the digital simulator has checked it all
    } else {
      mixed::check(c);  // a Verilog-AMS design kept whole: the mixed-signal rules still apply
    }
    if (!c.diags.hasErrors()) {
      if (hier::needsFlattening(c))
        hier::flatten(c);
      else if (!c.mixed)
        hier::applyTestbenchOverrides(c);
    }
  }
  // Later stages assume a well-formed tree: stop here if the source had syntax errors.
  if (!wants(Stage::Items) || c.diags.hasErrors()) return false;

  // ---- items --------------------------------------------------------------------------
  {
    StageTimer t(c, Stage::Items);
    buildItemTree(c.ast, c.tokens, c.sm, c.strings, o.inputs[0], c.items, !wants(Stage::Sema) || dumping(c, "items"));
    if (dumping(c, "items")) dumpItemTree(c.items, c.strings, c.output);
  }
  if (!wants(Stage::Sema)) return false;

  // ---- sema ---------------------------------------------------------------------------
  analyzeUnit(c, threads);
  if (o.vpiAccess)  // an application may read the variables of analog blocks (LRM 11.6.10): each keeps its value in memory
    for (HModule& m : c.hir.modules)
      for (HVar& v : m.vars) v.output |= v.function == kNone32;
  if (!wants(Stage::Elab) || c.diags.hasErrors()) return false;

  // ---- elaborate ----------------------------------------------------------------------
  {
    StageTimer t(c, Stage::Elab);
    ElabOptions eo;
    if (!o.top.empty()) eo.top = c.strings.intern(o.top);
    ElabHost host = c.elabHost();
    elaborate(host, c.ast, c.strings, c.pool, eo, c.diags, c.elab);
    if (dumping(c, "elab")) dumpElaboration(c.elab, host, c.strings, c.output);
  }
  if (!wants(Stage::Lower) || c.diags.hasErrors()) return false;

  // ---- lower + optimise: one independent task per module -------------------------------
  // Each task reads its HModule and writes its own slot; diagnostics go to a per-task
  // sink and are merged in module order, so the result is identical for any -j.
  if (c.shapedByParams)
    for (HModule& m : c.hir.modules)
      for (HParam& p : m.params) p.compileTime = true;
  if (!c.shapeNames.empty())
    for (HModule& m : c.hir.modules)
      for (HParam& p : m.params)
        p.shape = c.shapeNames.contains(std::string(c.strings.str(m.name)) + "." + std::string(c.strings.str(p.name)));
  size_t n = c.hir.modules.size();
  if (c.language ==
      Language::
          Verilog) {  // no analog IR: `--run`, programs and libraries come from the digital simulator's elaboration
    if (!wants(Stage::Emit)) return false;
    if (o.emit != EmitKind::None || !o.codegen.gpu.empty()) c.diags.report(DiagId::EmitNothing);
    return false;
  }
  c.amir.modules.resize(n);
  std::vector<DiagSink> sinks(n, DiagSink(&c.options.diag));
  std::vector<std::string> passDumps(n);
  auto forEachModule = [&](auto&& fn) {
    if (threads)
      threads->parallelFor(n, fn);
    else
      for (size_t i = 0; i < n; ++i) fn(i);
  };
  {
    StageTimer t(c, Stage::Lower);
    forEachModule([&](size_t i) {
      lowerModuleToAmir(c.hir.modules[i], c.ast, c.pool, c.strings, sinks[i], c.amir.modules[i], o.run || machineCode);
    });
    if (o.emit == EmitKind::Osdi &&
        !o.codegen.testbenchDevice)  // in order: the names are interned; a testbench knows the source's unknowns only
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
  if (c.diags.hasErrors() || !wants(Stage::Opt)) return false;
  if (dumping(c, "amir"))
    for (const AmirModule& m : c.amir.modules) printAmir(m, c.strings, c.output);
  if (!o.evalPoint.empty()) {
    bool any = false;
    std::string why;
    for (const AmirModule& m : c.amir.modules) {
      if (!hasContributions(m)) continue;
      auto point = parseEvalPoint(m, c.strings, o.evalPoint);
      if (!point) {  // the point names nets of another module
        why = point.error();
        continue;
      }
      dumpEval(m, *point, c.strings, c.output);
      any = true;
    }
    if (!any) c.usageError = "--eval: " + (why.empty() ? std::string("no module has analog contributions") : why);
  }
  if (!wants(Stage::Emit)) return false;
  if (std::string why; o.emit != EmitKind::None && mixed::digitalHalfDropped(c, why)) {
    c.diags.report(DiagId::Unimplemented).arg("compiled code for " + why);
    return false;
  }
  return machineCode;
}

}  // namespace vams
