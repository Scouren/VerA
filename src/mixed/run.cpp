// `vera --run` of a split mixed-signal design: the digital reference simulator on the
// digital program, the AMIR interpreter on the analog program, the mixed-signal runner
// (sim/mixed.h) between them.
//
// The cells the halves exchange are found by name: the analog program is flattened, so
// a variable of an instance is `path.name` there (the top's own names are unchanged),
// and the digital simulator finds the same object as `name` in the scope `top.path`.
#include <set>
#include <bit>
#include <cmath>
#include <filesystem>

#include "../run/digital_sim.h"
#include "vams/dig/half.h"
#include "mixed_impl.h"
#include "vams/driver/compilation.h"
#include "vams/run/amir_device.h"
#include "vams/run/runner.h"
#include "vams/sim/mixed.h"
#include "vams/sim/transcript.h"
#include "vams/source/file_table.h"
#include "../vpi/analog_host.h"

namespace vams::mixed {
namespace {}  // namespace

// The digital declaration of each link (`sigs`: scope path, name) and whether it is a
// real-valued net: what `vera --run` and a compiled mixed program (src/backend) look up.
void mixedLinks(const dig::Sim& sim, const MixedDesign& md,
                const std::vector<std::pair<std::string, std::string>>& sigs, std::vector<uint32_t>& handles,
                std::vector<uint8_t>& wreal, MixedLinks& links, DiagSink& diags) {
  std::unordered_map<std::string, uint32_t> scopeByPath;
  for (const elab::Scope& s : sim.design.scopes)
    scopeByPath[s.path] = static_cast<uint32_t>(&s - sim.design.scopes.data());
  auto lookup = [&](const std::string& scopePath, std::string name) -> uint32_t {
    auto it = scopeByPath.find(scopePath);
    if (auto h = md.hierReads.find(name); h != md.hierReads.end() && h->second.starts_with('.'))
      name = h->second.substr(1);  // an escaped name of the reading module that has a period
    if (auto h = md.hierReads.find(name);
        h != md.hierReads.end()) {  // from the reading scope, a scope around it, or the top
      const size_t dot = h->second.rfind('.');
      const std::string way = h->second.substr(0, dot);
      const Symbol member = sim.strings.find(h->second.substr(dot + 1));
      auto in = [&](const std::string& path) -> uint32_t {
        auto s = scopeByPath.find(path);
        if (s == scopeByPath.end() || !member.valid()) return kNone32;
        auto e = sim.design.scopes[s->second].names.find(member.v);
        return e != sim.design.scopes[s->second].names.end() && e->second.kind == elab::Entity::Object ? e->second.id
                                                                                                       : kNone32;
      };
      if (way.starts_with("$root.")) return in(way.substr(6));
      for (uint32_t at = it == scopeByPath.end() ? kNone32 : it->second; at != kNone32;
           at = sim.design.scopes[at].parent)
        if (uint32_t o = in(sim.design.scopes[at].path + "." + way); o != kNone32) return o;
      return in(way);
    }
    if (it == scopeByPath.end()) return kNone32;
    Symbol sym = sim.strings.find(name);
    if (!sym.valid()) return kNone32;
    for (uint32_t at = it->second; at != kNone32;
         at = sim.design.scopes[at].parent) {  // from a generate block up to its module
      const elab::Scope& s = sim.design.scopes[at];
      if (auto e = s.names.find(sym.v); e != s.names.end())
        return e->second.kind == elab::Entity::Object ? e->second.id : kNone32;
      if (s.kind == elab::ScopeKind::Module) break;
    }
    return kNone32;
  };
  for (const auto& [scope, name] : sigs) {
    uint32_t h = lookup(scope, name);
    handles.push_back(h);
    bool real = false;
    if (h != kNone32) {
      uint32_t sc = sim.objects[h].scope;
      while (sc != kNone32 && sim.design.scopes[sc].kind != elab::ScopeKind::Module) sc = sim.design.scopes[sc].parent;
      if (sc != kNone32)
        real = md.wreals.count(std::string(sim.strings.str(sim.design.scopes[sc].moduleName)) + "." +
                               std::string(sim.strings.str(sim.design.objects[h].name))) != 0;
    }
    wreal.push_back(real);
  }
  std::set<uint32_t> reported;
  for (MixedLinks::Link& l : links.inputs) {
    const uint32_t h = handles[l.sig];
    if (h == kNone32) continue;
    const elab::Decl& o = sim.design.objects[h];
    const std::string name(sim.strings.str(o.name));
    if (l.plane == MixedLinks::kLeftBound || l.plane == MixedLinks::kRightBound) {
      l.first = l.plane == MixedLinks::kLeftBound ? o.range.left : o.range.right;
    } else if (l.offsets) {
      const bool down = o.range.left >= o.range.right;
      if (down != (l.offsets > 0) && o.width > 1 && reported.insert(h).second)
        diags.report(DiagId::MixedUnsupported, DiagSpan::token(o.declTok))
            .arg("an analog block's select of `" + name + "`, whose range changes its direction with a parameter,");
      const int64_t sign = down ? 1 : -1, pieces = std::max<int64_t>(1, l.last / std::max<uint32_t>(o.count, 1)),
                    low = 31 * (l.first % pieces);
      l.elem = static_cast<uint32_t>(l.first / pieces);
      if (l.last == kPiecesOfOther && o.width > 31 * kPiecesOfOther && reported.insert(h).second)
        diags.report(DiagId::MixedUnsupported, DiagSpan::token(o.declTok))
            .arg("an analog block's select, by a hierarchical name, of `" + name + "`, a vector of more than " +
                 std::to_string(31 * kPiecesOfOther) + " bits whose range depends on a parameter,");
      l.first = o.range.right + sign * (low + 30), l.last = o.range.right + sign * low;
      l.offsets = 0;
    } else if (!l.select && l.plane < 3 && o.width > 31 &&
               (o.kind == elab::ObjKind::Net || (o.kind == elab::ObjKind::Var && o.var == elab::VarType::Reg)) &&
               !wreal[l.sig] && reported.insert(h).second) {
      diags.report(DiagId::MixedRule, DiagSpan::token(o.declTok))
          .arg("the analog context reads `" + name + "`, a discrete bit grouping of " + std::to_string(o.width) +
               " bits, wider than 31 bits (LRM 7.3.2)");
    }
  }
}

namespace {

// The digital half: the reference simulator, stepped one time slot at a time.
class DigitalAdapter final : public dig::KernelHalf {
 public:
  DigitalAdapter(const Compilation& c, const MixedDesign& md, std::string& out, DiagSink& diags,
                 const std::vector<std::pair<std::string, std::string>>& sigs, bool vpi = false,
                 MixedLinks* links = nullptr) {
    opts_.top = md.top;
    opts_.vpi = vpi;  // the VPI applications see this half (src/vpi/mixed_host.cpp)
    opts_.plusargs = c.options.plusargs;
    opts_.verify = c.options.passes.verifyEach;
    opts_.sourceDir = absolutePath(c.options.inputs[0]).parent_path().string();
    eo_.top = opts_.top;
    eo_.analogMath = true;  // a mixed design is Verilog-AMS
    eo_.givenAtTop = &c.benchParams;
    sim_ = std::make_unique<dig::Sim>(md.ast, md.tokens, c.sm, const_cast<StringInterner&>(c.strings), md.values, opts_,
                                      diags, out, eo_);
    ok_ = sim_->elaborate();
    if (ok_ && vpi) sim_->vpiEndOfCompile();
    ok_ = ok_ && !diags.hasErrors();
    if (!ok_) return;
    std::vector<uint32_t> handles;
    std::vector<uint8_t> wreal;
    MixedLinks none;
    mixedLinks(*sim_, md, sigs, handles, wreal, links ? *links : none, diags);
    if (diags.hasErrors()) {
      ok_ = false;
      return;
    }
    sim_->start();
    attach(sim_.get(), std::move(handles), std::move(wreal));
  }
  bool ok() const { return ok_; }

 private:
  DigitalRunOptions opts_;
  elab::Options eo_;  // the simulator keeps a reference
  std::unique_ptr<dig::Sim> sim_;
  bool ok_ = false;
};

class Cells final : public AnalogCells {
 public:
  explicit Cells(AmirMachine& m) : m_(m) {}
  std::span<double> accepted() override { return m_.acceptedMemory(); }
  std::span<const double> evaluated() override { return m_.evaluatedMemory(); }
  std::string text(const MixedLinks::Link& l, bool accepted) override {
    return std::string(m_.stringValue(accepted ? m_.acceptedMemory()[l.cell] : m_.evaluatedMemory()[l.cell]));
  }
  void setText(const MixedLinks::Link& l, std::string_view text) override {
    m_.acceptedMemory()[l.cell] = m_.stringHandle(text);
  }
  vams_ctx* context() override { return &m_.context(); }

 private:
  AmirMachine& m_;
};

bool startsWith(std::string_view s, std::string_view p) {
  return s.substr(0, p.size()) == p;
}

}  // namespace

namespace {

// What a memory variable of the analog program is, by the name the split gave it (splitter.h: the cells of a Read,
// `mx$f<k>`, ...), and the digital object behind it.
struct CellName {
  enum Role : uint8_t { Input, Pieces, Event, Flag, Probe, Own } role = Own;
  std::string object;
  uint8_t plane = 0;    // Input: 1, 2 the two planes; 0 a real or a string
  int offsets = 0;      // Pieces: 1 a range that runs downward, -1 upward
  bool select = false;  // Input: the bits [first:last] ...
  int64_t first = 0, last = 0;
  bool sameTime = false;  // Event: an absdelta
};
CellName cellName(const std::string& base) {
  auto suffix = [&](std::string_view s) {
    return base.size() > s.size() && base.ends_with(s);
  };
  auto without = [&](size_t n) {
    return base.substr(0, base.size() - n);
  };
  auto linked = [&](CellName::Role role, const char* prefix) {
    return CellName{.role = role, .object = prefix + base.substr(4)};
  };
  if (suffix("$mxa")) return {.role = CellName::Input, .object = without(4), .plane = 1};
  if (suffix("$mxb")) return {.role = CellName::Input, .object = without(4), .plane = 2};
  if (const size_t at = base.find("$mxo"); at != std::string::npos && at > 0) {  // `$mxoad`, `$mxobu`
    const std::string_view kind = std::string_view(base).substr(at + 4);
    return {.role = CellName::Pieces,
            .object = base.substr(0, at),
            .plane = uint8_t(kind.starts_with('b') ? 2 : 1),
            .offsets = kind.ends_with('d') ? 1 : -1,
            .select = true};
  }
  if (const size_t at = base.find("$mxs");
      at != std::string::npos && at > 0) {  // `$mxsa7_4`, or `$mxs7_4` for both planes
    CellName c{.role = CellName::Input, .object = base.substr(0, at), .select = true};
    const char* bits = base.c_str() + at + 4;
    if (*bits == 'a' || *bits == 'b') c.plane = *bits++ == 'a' ? 1 : 2;
    char* end = nullptr;
    c.first = c.last = std::strtoll(bits, &end, 10);
    if (*end == '_') c.last = std::strtoll(end + 1, nullptr, 10);
    return c;
  }
  if (suffix("$mxql")) return {.role = CellName::Input, .object = without(5), .plane = MixedLinks::kLeftBound};
  if (suffix("$mxqr")) return {.role = CellName::Input, .object = without(5), .plane = MixedLinks::kRightBound};
  if (suffix("$mxd")) return {.role = CellName::Input, .object = without(4)};
  if (suffix("$mxe")) return {.role = CellName::Event, .object = without(4)};
  if (base.starts_with("mx$f")) return linked(CellName::Flag, "mx$n");
  if (base.starts_with("mx$p")) return linked(CellName::Probe, "mx$v");
  if (base.starts_with("mx$c") || base.starts_with("mx$e")) {
    CellName c = linked(CellName::Event, "mx$a");
    c.sameTime = base[3] == 'e';
    return c;
  }
  return {.role = CellName::Own, .object = base};
}

}  // namespace

// The links of a split design, by the names of the memory variables of the flat analog
// module `top` (its memory cells), and the digital object each names (`sigs`: scope path,
// name). One plan for `vera --run` and for compiled mixed programs (src/backend).
void mixedLinkPlan(const Compilation& c, size_t top, MixedLinks& links,
                   std::vector<std::pair<std::string, std::string>>& sigs) {
  constexpr int kWholeArray = 3;  // the plane of an array read as a whole
  const std::string topName(c.strings.str(c.hir.modules[top].name));
  const AmirModule& am = c.amir.modules[top];
  uint32_t length =
      am.memoryCells();  // compiled code: the lengths of the strings follow the memory cells (kernel/, stringCellOf)
  for (const AmirModule::MemoryVar& mv : am.memory) {
    const std::string full(c.strings.str(mv.name));
    const size_t dot = full.rfind('.');
    const std::string rel = dot == std::string::npos ? std::string() : full.substr(0, dot);
    std::string base = dot == std::string::npos ? full : full.substr(dot + 1);
    MixedLinks::Link l;
    l.cell = mv.first;
    if ((l.text = mv.type == Type::String)) {
      l.length = length;
      length += mv.count;
    }
    if ((l.atEvent = base.ends_with(kAtEvent))) base.resize(base.size() - kAtEvent.size());
    if (c.mixed->latched.contains(base))
      for (uint32_t j = 0; j < mv.count; ++j) links.latched.push_back(mv.first + j);
    const CellName name = cellName(base);
    const bool ownTop = !rel.empty() && c.mixed->joinedTops.contains(rel.substr(0, rel.find('.')));
    sigs.emplace_back(rel.empty() ? topName : ownTop ? rel : topName + "." + rel, name.object);
    l.sig = static_cast<uint32_t>(sigs.size() - 1);
    l.plane = name.plane;
    l.select = name.select;
    l.first = name.first;
    l.last = name.last;
    l.offsets = name.offsets;
    l.sameTime = name.sameTime;
    // Cell j of an array is of element j, from the left bound.
    auto elements = [&](std::vector<MixedLinks::Link>& to) {
      for (uint32_t j = 0; j < mv.count; ++j) {
        l.cell = mv.first + j;
        l.elem = j;
        to.push_back(l);
        ++l.length;
      }
    };
    switch (name.role) {
      case CellName::Input:
        if (mv.count > 1 && name.plane == 0 && !name.select)
          l.plane = kWholeArray;  // a discrete array an analog block indexes
        elements(links.inputs);
        break;
      case CellName::Pieces:  // `[k]`: 31 bits from offset 31*k; of an array, `[element][k]`
        l.last = mv.count;    // mixedLinks knows how many elements they are of
        for (uint32_t j = 0; j < mv.count; ++j) {
          l.cell = mv.first + j;
          l.first = j;
          links.inputs.push_back(l);
        }
        break;
      case CellName::Event: elements(links.events); break;
      case CellName::Flag: links.flags.push_back(l); break;
      case CellName::Probe: links.probes.push_back(l); break;
      case CellName::Own:
        elements(links.outputs);
        break;  // kept only if the digital half has such an object (keepDigitalOutputs)
    }
  }
}

// Which output candidates are digital objects: those the digital program declares
// (`found`) and an analog block assigns (MixedDesign::outputs).
void keepDigitalOutputs(const MixedDesign& md, const std::vector<std::pair<std::string, std::string>>& sigs,
                        const std::function<bool(uint32_t)>& found, MixedLinks& links) {
  std::unordered_set<std::string_view> assigned;
  for (const auto& [module, names] : md.outputs) assigned.insert(names.begin(), names.end());
  std::erase_if(links.outputs,
                [&](const MixedLinks::Link& l) { return !assigned.contains(sigs[l.sig].second) || !found(l.sig); });
}

void coreHalf(Compilation& c, size_t module, DiagSink& sink) {
  if (!c.mixed) return;
  MixedLinks links;
  std::vector<std::pair<std::string, std::string>> sigs;
  mixedLinkPlan(c, module, links, sigs);
  std::string out;
  DiagSink elaboration(&c.options.diag);
  DigitalAdapter digital(c, *c.mixed, out, elaboration, sigs, false,
                         &links);  // (what it gives before anything has run)
  if (!digital.ok()) return appendRebased(sink, elaboration.all(), c.sm, c.mixed->tokens);
  keepDigitalOutputs(*c.mixed, sigs, [&](uint32_t sig) { return digital.found(sig); }, links);
  AmirModule& m = c.amir.modules[module];
  auto variableOf = [&](uint32_t cell) {
    return static_cast<uint32_t>(
        std::ranges::find_if(m.memory, [&](const auto& v) { return cell >= v.first && cell < v.first + v.count; }) -
        m.memory.begin());
  };
  std::vector<CoreGiven> given;
  bool text = false;
  auto give = [&](const MixedLinks::Link& l, double standard) {
    const uint32_t v = variableOf(l.cell), element = l.cell - m.memory[v].first;
    std::string name(c.strings.str(m.memory[v].name));
    if (m.memory[v].count > 1) name += "[" + std::to_string(element) + "]";
    given.push_back({v, element, std::move(name), standard});
    text = text || l.text;
  };
  for (const MixedLinks::Link& l : links.inputs) give(l, l.text ? 0.0 : valueOf(digital, l));
  for (const MixedLinks::Link& l : links.flags) give(l, 0.0);
  for (const auto* all : {&links.probes, &links.outputs, &links.events})
    for (const MixedLinks::Link& l : *all) {
      text = text || l.text;
      if (const uint32_t v = variableOf(l.cell); !std::ranges::contains(m.core.told, v)) m.core.told.push_back(v);
    }
  if (given.empty() && m.core.told.empty() && !ownDigitalModel(c, std::string(c.strings.str(m.name)))) return;
  if (text)
    sink.report(DiagId::CoreRefused, DiagSpan{})
        .arg(c.strings.str(m.name))
        .arg("a string goes from one half of it to the other");
  m.core.mixed = true, m.core.kept = links.latched;
  coreGiven(m, given);
}

bool sharesDigital(const Compilation& c, const std::string& name) {
  for (size_t i = 0; i < c.amir.modules.size(); ++i) {
    if (c.strings.str(c.hir.modules[i].name) != name) continue;
    MixedLinks links;
    std::vector<std::pair<std::string, std::string>> sigs;
    mixedLinkPlan(c, i, links, sigs);
    keepDigitalOutputs(*c.mixed, sigs, [](uint32_t) { return true; }, links);
    return !(links.inputs.empty() && links.flags.empty() && links.outputs.empty() && links.probes.empty() &&
             links.events.empty() && links.latched.empty());
  }
  return false;
}
bool connectModule(const Compilation& c, const std::string& name) {
  for (const HModule& m : c.hir.modules)
    if (c.strings.str(m.name) == name && m.node.valid())
      return c.ast.mainToken(m.node) > 0 && c.tokens.kind(c.ast.mainToken(m.node) - 1) == TokenKind::KwConnectmodule;
  return false;
}
bool ownDigitalModel(const Compilation& c, const std::string& name) {
  return c.mixed && c.mixed->digitalModules.contains(name) && !connectModule(c, name) && !sharesDigital(c, name);
}

int runMixedDesign(const Compilation& c, const RunOptions& options, std::string& out, std::string& err,
                   const std::string& testbench) {
  const MixedDesign& md = *c.mixed;
  // a VPI application's banner, if it has one
  auto tb = parseTestbench(testbench.empty() ? std::string(c.sm.text(c.root)) : testbench);
  // A design without analog modules runs on the digital half alone: as for a Verilog
  // design, its `//!` lines say nothing to the run.
  if (!tb && md.analogModules) {
    err += c.options.inputs[0] + ":" + std::to_string(tb.error().line) + ": error: " + tb.error().message + "\n";
    return kRunUsage;
  }
  if (tb) std::erase(tb->unsupported, std::string("discipline-resolution"));
  RenderOptions render;
  render.format = c.options.errorFormat;
  DiagSink runDiags(&c.options.diag);
  auto flushDiags = [&] {
    DiagSink rebased(&c.options.diag);
    appendRebased(rebased, runDiags.all(), c.sm, md.tokens);
    std::vector<Diagnostic> ds = rebased.all();
    DiagContext ctx{c.sm, &c.tokens};
    sortDiagnostics(ds, ctx);
    renderDiagnostics(ds, ctx, render, err);
    runDiags = DiagSink(&c.options.diag);
  };

  // The analog module: the last top of the analog program (not a connect module no rule
  // inserted: it is placed by insertion, never run on its own, LRM 7.6).
  size_t top = SIZE_MAX;
  for (const InstanceNode& node : c.elab.nodes) {
    if (node.parent != kNone32) continue;
    for (size_t i = 0; i < c.hir.modules.size(); ++i)
      if (c.hir.modules[i].name == node.moduleName) {
        if (!connectModule(c, std::string(c.strings.str(node.moduleName)))) top = i;
      }
  }
  if (!md.analogModules || top == SIZE_MAX) {
    // A digital design: the digital half alone.
    DigitalAdapter d(c, md, out, runDiags, {}, c.options.vpiAccess);
    if (!d.ok()) {
      flushDiags();
      return 1;
    }
    uint64_t t;
    while (d.nextTime(t) && !d.finished()) d.runUntil(t);
    d.end();
    flushDiags();
    return d.status() == 0 ? 0 : d.status();
  }
  if (auto ok = verifyAmir(c.amir.modules[top]); !ok) {
    err += "vera: internal compiler error: AMIR of module `" + std::string(c.strings.str(c.hir.modules[top].name)) +
           "` failed verification after `lower`: " + ok.error() + "\n";
    return 70;
  }
  if (const std::string refused = mixedSweepRefused(c, top, *tb); !refused.empty()) return runUnsupported(err, refused);
  AmirDevice device(c, top);
  device.machine().domainErrors = true;
  Cells cells(device.machine());
  std::string topName(c.strings.str(c.hir.modules[top].name));

  // The links, by the names of the memory variables of the flat analog module.
  MixedLinks links;
  std::vector<std::pair<std::string, std::string>> sigs;  // (digital scope path, name)
  mixedLinkPlan(c, top, links, sigs);

  MixedOptions mo;
  static_cast<RunOptions&>(mo) = options;
  runTimescale(c, top, mo);
  if (mo.title.empty()) mo.title = std::filesystem::path(c.options.inputs[0]).stem().string();
  bool failed = false;
  // Which output candidates are digital objects: those the digital program declares
  // and an analog block assigns (MixedDesign::outputs).
  {
    DiagSink quiet(&c.options.diag);
    std::string none;
    DigitalAdapter probe(c, md, none, quiet, sigs, false, &links);
    if (!probe.ok()) {
      appendRebased(runDiags, quiet.all(), c.sm, md.tokens);
      flushDiags();
      return 1;
    }
    keepDigitalOutputs(md, sigs, [&](uint32_t sig) { return probe.found(sig); }, links);
  }
  // VPI applications (src/vpi/mixed_host.cpp): one host over both halves, fed by the runner.
  std::unique_ptr<RunObserver> vpiHost;
  bool withVpi = c.options.vpiAccess;
  if (withVpi) {
    device.machine().trace = true;  // the VPI reads the flows of branches from the contributions
    vpiHost = vpi::makeMixedHost(c, top, &device);
    mo.observer = vpiHost.get();
  }
  mo.makeDigital = [&]() -> std::unique_ptr<DigitalHalf> {
    auto d = std::make_unique<DigitalAdapter>(c, md, out, runDiags, sigs, withVpi);
    if (!d->ok()) failed = true;
    return d;
  };
  // With an application the standard output is the application's: the analog transcript
  // goes to the standard error (as in an analog run).
  std::string transcript;
  int status;
  if (withVpi) {
    const sim::SideTranscript goesOut(transcript, out, err);
    status = runMixed(device, cells, links, *tb, mo, transcript, err);
  } else {
    status = runMixed(device, cells, links, *tb, mo, out, err);
  }
  vpiHost.reset();
  err += transcript;
  flushDiags();
  if (failed) return 1;
  return status;
}

}  // namespace vams::mixed
