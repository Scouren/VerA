// The last step of a compilation: the objects of all inputs, the table of the models, the source's
// testbench and a digital half, linked into an executable or a library. Start with linkUnits, at the end.
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <optional>

#include "../backend/digital_gen.h"
#include "stage_timer.h"
#include "steps.h"
#include "vams/mixed/mixed.h"
#include "vams/run/amir_device.h"
#include "vams/run/runner.h"

namespace vams {

bool hasTestbench(const Compilation& c) {
  if (!c.root.valid()) return false;
  const std::string_view text = c.sm.text(c.root);
  return text.starts_with("//!") || text.contains("\n//!");
}

namespace {
using Settings = std::vector<std::pair<std::string, double>>;

// ---- the testbench of an executable -----------------------------------------------------------
// The `//! param` values, then each combination of the `//! psweep` values: what the runner asks for.
std::vector<Settings> benchSettings(const Testbench& bench) {
  constexpr size_t kMost = 256;  // the program computes the others itself
  Settings fixed;
  for (const TbParam& p : bench.params)
    if (!p.values.empty()) fixed.emplace_back(p.name, p.values[0]);
  size_t combinations = 1;
  for (const TbParam& p : bench.psweeps) combinations *= std::max<size_t>(1, p.values.size());
  std::vector<Settings> out;
  for (size_t k = 0; k < std::min(combinations, kMost); ++k) {
    Settings& s = out.emplace_back(fixed);
    size_t rest = combinations;  // the last column varies fastest, as in the runner
    for (const TbParam& p : bench.psweeps) {
      if (p.values.empty()) continue;
      rest /= p.values.size();
      s.emplace_back(p.name, p.values[k / rest % p.values.size()]);
    }
  }
  return out;
}

// A parameter card with these settings, bound here where dependent defaults can be evaluated.
std::optional<TestbenchEmbed::Card> bindCard(AmirDevice& device, const Settings& settings) {
  TestbenchEmbed::Card card;
  std::vector<ParamSetting> bound;
  for (const auto& [written, value] : settings) {
    const auto p = std::ranges::find(device.params(), written, &DeviceParam::name);
    if (p == device.params().end()) continue;
    ParamSetting s;
    s.name = p->aliasOf.empty() ? written : p->aliasOf;  // an alias sets its parameter (LRM 3.4.7)
    s.value = value;
    card.settings.emplace_back(s.name, value);
    bound.push_back(std::move(s));
  }
  std::string report;
  if (!device.bind(bound, report)) return std::nullopt;
  for (const DeviceParam& p : device.params())
    if (p.aliasOf.empty()) card.values.push_back(p.value);  // the parameters; aliases follow them in params()
  return card;
}

// The testbench of the source, if it has one and the module it runs is `top` (runtime/vams_tb.cpp).
// `vamsc --run` decides the same things in runTestbench (src/run/run.cpp).
std::optional<TestbenchEmbed> testbenchEmbed(const Compilation& c, const std::string& top, const Options& options,
                                             const std::string& diagnostics) {
  if (c.language == Language::Verilog || !hasTestbench(c)) return std::nullopt;
  const std::string_view text = c.sm.text(c.root);
  const auto bench = parseTestbench(text);
  const size_t module = testbenchModule(c, bench ? &*bench : nullptr);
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
  if (!bench) return tb;  // the program reports what is wrong with it
  if (mixedWithDigital(c) && tb.unsupported.empty()) tb.unsupported = mixedSweepRefused(c, module, *bench);
  for (const Settings& s : benchSettings(*bench))
    if (auto card = bindCard(device, s)) tb.cards.push_back(std::move(*card));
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
  auto shapeOf = [&](Settings settings) {
    settings.insert(settings.end(), tb.set.begin(), tb.set.end());
    ShapeValues shape;
    for (const std::string& name : names)  // the last value a name is given
      for (size_t i = settings.size(); i-- > 0;)
        if (settings[i].first == name) {
          shape.emplace_back(name, settings[i].second);
          break;
        }
    return shape;
  };
  Settings first;  // what the module is compiled with already
  if (const auto bench = parseTestbench(tb.text))
    for (const TbParam& p : bench->params)
      if (!p.values.empty()) first.emplace_back(p.name, p.values[0]);
  tb.given = shapeOf(first);
  std::vector<ShapeValues> made{tb.given};
  for (const TestbenchEmbed::Card& card : tb.cards) {
    const ShapeValues shape = shapeOf(card.settings);
    if (std::ranges::contains(made, shape)) continue;
    if (made.size() == StructuredDevice::kMost) {
      err += std::format("vamsc: `//! psweep` asks for more than {} structures of module `{}`\n",
                         StructuredDevice::kMost, top);
      return false;
    }
    made.push_back(shape);
    Options one = options;
    one.inputs = {options.inputs[0]};
    one.runParams.insert(one.runParams.end(), shape.begin(), shape.end());
    one.codegen.symbolSuffix = "$s" + std::to_string(made.size());
    Compilation unit(one);
    runPipeline(unit, pool);
    if (unit.diags.hasErrors()) {
      renderCompilationDiagnostics(unit, RenderOptions{}, false, err);
      return false;
    }
    std::optional<TestbenchEmbed> s = testbenchEmbed(unit, top, options, std::string());
    if (!s) continue;
    s->given = shape;
    s->suffix = one.codegen.symbolSuffix;
    std::ranges::move(unit.objects, std::back_inserter(objects));
    tb.structures.push_back(std::move(*s));
  }
  return true;
}

// ---- what is linked ---------------------------------------------------------------------------
// Errors go to `err`; every step returns false after one.
struct Linker {
  std::span<const std::unique_ptr<Compilation>> units;
  const Options& options;
  const std::string& diagnostics;
  bool terminal;
  ThreadPool* pool;
  std::string& err;

  std::vector<std::string> objects;
  std::vector<std::string> models;  // the analog modules the objects define
  std::string top;                  // whose testbench or point `main` runs; the module a mixed library holds
  TargetInfo target;

  bool executable() const { return options.emit == EmitKind::Executable; }
  bool library() const { return options.emit == EmitKind::SharedLib || options.emit == EmitKind::StaticLib; }
  bool isModel(const std::string& name) const { return std::ranges::contains(models, name); }

  bool error(const std::string& what) {
    err += "vamsc: " + what + "\n";
    return false;
  }
  bool refuse(const Compilation& c, DiagId id, const std::string& what) {  // (what the units said is printed already)
    DiagSink sink;
    if (auto d = sink.report(id); !what.empty()) d.arg(what);
    renderDiagnostics(sink.all(), DiagContext{c.sm, &c.tokens}, renderOptions(options, terminal), err);
    return false;
  }

  void collect() {
    for (const auto& unit : units) {
      std::ranges::move(unit->objects, std::back_inserter(objects));
      models.insert(models.end(), unit->modelNames.begin(), unit->modelNames.end());
    }
    target = units[0]->target;
  }

  // Of the elaborated roots that are models the first, but of a source with a testbench the module it
  // names, else the last: as --run picks it.
  void chooseTop() {
    top = options.top;
    if (!top.empty()) return;
    for (const auto& unit : units)
      for (const InstanceNode& node : unit->elab.nodes)
        if (const std::string name(unit->strings.str(node.moduleName));
            top.empty() && node.parent == kNone32 && std::ranges::contains(unit->modelNames, name))
          top = name;
    const Compilation& c = *units[0];
    const bool mixedLibrary = library() && units.size() == 1 && mixedWithDigital(c);
    if ((!executable() && !mixedLibrary) || !hasTestbench(c)) return;
    const auto bench = parseTestbench(c.sm.text(c.root));
    const size_t module = testbenchModule(c, bench ? &*bench : nullptr);
    if (const std::string name(module == SIZE_MAX ? "" : c.strings.str(c.hir.modules[module].name)); isModel(name)) {
      top = name;
      return;
    }
    for (const InstanceNode& node : c.elab.nodes)
      if (const std::string name(c.strings.str(node.moduleName)); node.parent == kNone32 && isModel(name)) top = name;
  }

  bool checkModels() {
    if (executable()) {
      if (isModel(top)) return true;
      return error(top.empty() ? "no module with analog contributions or digital processes to build an executable from"
                               : "`--top=" + top + "` is not such a module of the input");
    }
    std::vector<std::string> sorted = models;  // a library shows them by name
    std::ranges::sort(sorted);
    const auto twice = std::ranges::adjacent_find(sorted);
    return twice == sorted.end() ||
           error("two inputs define the module `" + *twice + "`: a library holds one of a name");
  }

  // The exported symbols of OSDI: one descriptor per analog module of every input.
  ObjectCode osdiRegistry(const CodegenOptions& codegen) const {
    std::vector<OsdiModel> osdi;
    for (const auto& unit : units) osdi.insert(osdi.end(), unit->osdiModels.begin(), unit->osdiModels.end());
    return compileOsdiRegistry(osdi, codegen, target);
  }

  // The testbench of an executable, with the module's other structures and the digital half.
  bool addTestbench(std::optional<TestbenchEmbed>& tb) {
    Compilation& c = *units[0];
    tb = testbenchEmbed(c, top, options, diagnostics);
    if (!tb) return true;
    return mixedWithDigital(c) ? addMixedDigital(c, options, top, tb->mixed, objects, err)
                               : addStructures(*tb, c, top, options, pool, objects, err);
  }

  // The digital half of a mixed-signal library: with the top module when the two share anything (a
  // testbench runs all of it); digital behaviour that shares nothing is a model of its own.
  bool addDigitalHalves(TestbenchEmbed::Mixed& half) {
    const bool one = units.size() == 1, testbenchDevice = options.codegen.testbenchDevice;
    for (const auto& unit : units) {
      Compilation& c = *unit;
      if (!c.mixed) continue;
      for (const std::string& name : c.modelNames) {
        if (testbenchDevice || !mixed::sharesDigital(c, name) || (one && name == top)) continue;
        if (!mixed::connectModule(c, name) && (!one || options.top.empty()))
          return refuse(c, DiagId::Unimplemented,
                        "a library with the digital half of `" + name +
                            "`: a library holds one module that shares signals with its digital half, from one input "
                            "(--top=" +
                            name + " chooses it)");
        std::erase(models, name);  // without its digital half it is no model
      }
      if ((!testbenchDevice || mixedDigitalOnly(c)) && !addDigitalModels(c, options, models, objects, err))
        return false;
    }
    Compilation& c = *units[0];
    if (one && mixedWithDigital(c) && (testbenchDevice || mixed::sharesDigital(c, top))) {
      if (!isModel(top)) return error("a split mixed-signal design whose top module `" + top + "` has no analog model");
      if (!addMixedDigital(c, options, top, half, objects, err)) return false;
    }
    return !models.empty() || refuse(c, DiagId::EmitNothing, "");
  }

  bool link() {
    if (target.triple.empty()) {  // a design without analog modules: nothing asked for it yet
      auto t = resolveTarget(options.codegen);
      if (!t) return error(t.error());
      target = *t;
    }
    if (!checkModels()) return false;
    CodegenOptions codegen = options.codegen;
    codegen.emit = options.emit;
    std::optional<TestbenchEmbed> tb;
    TestbenchEmbed::Mixed half;  // a shared library's (vams_library_mixed)
    if (executable() && !addTestbench(tb)) return false;
    if (library() && !addDigitalHalves(half)) return false;
    ObjectCode registry = options.emit == EmitKind::Osdi ? osdiRegistry(codegen)
                                                         : compileRegistry(models, executable() ? top : std::string(),
                                                                           codegen, target, tb ? &*tb : nullptr, &half);
    if (const std::string why = compileDeferred(registry, codegen, objects); !why.empty()) return error(why);
    const std::string output =
        options.output.empty() ? defaultOutputName(options.emit, options.inputs[0]) : options.output;
    const double start = nowMs();
    if (auto linked = linkOutput(options.emit, objects, output, options.codegen, target); !linked)
      return error(linked.error());
    if (options.time) err += std::format("link     {:>9.3f} ms   -> {}\n", nowMs() - start, output);
    return true;
  }
};
}  // namespace

int linkUnits(std::span<const std::unique_ptr<Compilation>> units, const Options& options,
              const std::string& diagnostics, bool stderrIsTerminal, ThreadPool* pool, std::string& err) {
  // A split Verilog-AMS design without analog modules: its digital half is the program.
  if (options.emit == EmitKind::Executable && units.size() == 1 && mixedDigitalOnly(*units[0]))
    return buildMixedDigitalOnly(*units[0], options, err, err);
  Linker linker{units, options, diagnostics, stderrIsTerminal, pool, err, {}, {}, {}, {}};
  linker.collect();
  linker.chooseTop();
  return linker.link() ? 0 : 1;
}

}  // namespace vams
