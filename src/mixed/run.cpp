// `vamsc --run` of a split mixed-signal design: the digital reference simulator on the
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
// real-valued net: what `vamsc --run` and a compiled mixed program (src/backend) look up.
void mixedLinks(const dig::Sim& sim, const MixedDesign& md,
                const std::vector<std::pair<std::string, std::string>>& sigs, std::vector<uint32_t>& handles,
                std::vector<uint8_t>& wreal, MixedLinks& links, DiagSink& diags) {
  std::unordered_map<std::string, uint32_t> scopeByPath;
  for (const elab::Scope& s : sim.design.scopes)
    scopeByPath[s.path] = static_cast<uint32_t>(&s - sim.design.scopes.data());
  auto lookup = [&](const std::string& scopePath, const std::string& name) -> uint32_t {
    auto it = scopeByPath.find(scopePath);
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
    if (l.offsets) {
      const bool down = o.range.left >= o.range.right;
      if (down != (l.offsets > 0) && o.width > 1 && reported.insert(h).second)
        diags.report(DiagId::MixedUnsupported, DiagSpan::token(o.declTok))
            .arg("an analog block's select of `" + name + "`, whose range changes its direction with a parameter,");
      const int64_t sign = down ? 1 : -1, pieces = std::max<int64_t>(1, l.last / std::max<uint32_t>(o.count, 1)),
                    low = 31 * (l.first % pieces);
      l.elem = static_cast<uint32_t>(l.first / pieces);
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

// The links of a split design, by the names of the memory variables of the flat analog
// module `top` (its memory cells), and the digital object each names (`sigs`: scope path,
// name). One plan for `vamsc --run` and for compiled mixed programs (src/backend).
void mixedLinkPlan(const Compilation& c, size_t top, MixedLinks& links,
                   std::vector<std::pair<std::string, std::string>>& sigs) {
  std::string topName(c.strings.str(c.hir.modules[top].name));
  auto sig = [&](const std::string& path, const std::string& name) {
    sigs.emplace_back(path, name);
    return static_cast<uint32_t>(sigs.size() - 1);
  };
  const AmirModule& am = c.amir.modules[top];
  uint32_t length =
      am.memoryCells();  // compiled code: the lengths of the strings follow the memory cells (cfg_kernel.cpp, stringCellOf)
  for (const AmirModule::MemoryVar& mv : am.memory) {
    std::string full(c.strings.str(mv.name));
    size_t dot = full.rfind('.');
    std::string rel = dot == std::string::npos ? std::string() : full.substr(0, dot);
    std::string base = dot == std::string::npos ? full : full.substr(dot + 1);
    std::string path = rel.empty()                                                  ? topName
                       : c.mixed->joinedTops.contains(rel.substr(0, rel.find('.'))) ? rel
                                                                                    : topName + "." + rel;
    MixedLinks::Link l;
    l.cell = mv.first;
    if ((l.text = mv.type == Type::String)) l.length = length, length += mv.count;
    if ((l.atEvent = base.ends_with("$1b")))
      base.resize(base.size() - 3);  // read by the statement of an explicit D2A event
    if (c.mixed->latched.contains(base))
      for (uint32_t j = 0; j < mv.count; ++j) links.latched.push_back(mv.first + j);
    if (base.size() > 4 && (base.ends_with("$mxa") || base.ends_with("$mxb"))) {
      l.sig = sig(path, base.substr(0, base.size() - 4));
      l.plane = base.ends_with("$mxa") ? 1 : 2;
      for (uint32_t j = 0; j < mv.count; ++j) {  // an array: per element, from the left bound
        l.cell = mv.first + j, l.elem = j;
        links.inputs.push_back(l);
      }
    } else if (
        size_t so = base.find("$mxo");
        so != std::string::npos &&
        so > 0) {  // `$mxoad[k]`: 31 bits from offset 31*k; `$mxobd`: their x and z bits; of an array, `[element][k]`
      const std::string_view at = std::string_view(base).substr(so + 4);
      l.plane = at.starts_with('b') ? 2 : 1;
      l.offsets = at.ends_with('d') ? 1 : -1;
      l.select = true;
      l.sig = sig(path, base.substr(0, so));
      l.last = mv.count;  // mixedLinks knows how many elements they are of
      for (uint32_t j = 0; j < mv.count; ++j) {
        l.cell = mv.first + j;
        l.first = j;
        links.inputs.push_back(l);
      }
    } else if (size_t sp = base.find("$mxs"); sp != std::string::npos && sp > 0) {
      std::string range = base.substr(sp + 4);  // `7_4`, or a plane of these bits: `a7_4`, `b7_4`
      if (range.starts_with('a') || range.starts_with('b')) {
        l.plane = range[0] == 'a' ? 1 : 2;
        range.erase(0, 1);
      }
      l.select = true;
      size_t us = range.find('_');
      l.sig = sig(path, base.substr(0, sp));
      l.first = std::strtoll(range.c_str(), nullptr, 10);
      l.last = us == std::string::npos ? l.first : std::strtoll(range.c_str() + us + 1, nullptr, 10);
      for (uint32_t j = 0; j < mv.count; ++j) {
        l.cell = mv.first + j, l.elem = j;
        links.inputs.push_back(l);
      }
    } else if (base.size() > 4 && base.ends_with("$mxd")) {
      l.sig = sig(path, base.substr(0, base.size() - 4));
      if (mv.count > 1) {  // a discrete array an analog block indexes: cell j reads element j from the left bound
        l.plane = 3;
        for (uint32_t j = 0; j < mv.count; ++j) {
          l.cell = mv.first + j;
          l.elem = j;
          links.inputs.push_back(l);
          ++l.length;
        }
      } else {
        links.inputs.push_back(l);
      }
    } else if (base.size() > 4 && base.ends_with("$mxe")) {
      l.sig = sig(path, base.substr(0, base.size() - 4));
      // An event array's counters: cell j counts element j from the left bound, as the
      // digital kernel stores elements (src/mixed/split.cpp).
      for (uint32_t j = 0; j < mv.count; ++j) {
        l.cell = mv.first + j;
        l.elem = j;
        links.events.push_back(l);
      }
    } else if (startsWith(base, "mx$f")) {
      l.sig = sig(path, "mx$n" + base.substr(4));
      links.flags.push_back(l);
    } else if (startsWith(base, "mx$c") || startsWith(base, "mx$e")) {  // mx$e: an absdelta
      l.sig = sig(path, "mx$a" + base.substr(4));
      l.sameTime = base[3] == 'e';
      links.events.push_back(l);
    } else if (startsWith(base, "mx$p")) {
      l.sig = sig(path, "mx$v" + base.substr(4));
      links.probes.push_back(l);
    } else {
      l.sig = sig(path, base);
      for (uint32_t j = 1; j < mv.count; ++j) {  // an array: a cell and a link per element, from the left bound
        MixedLinks::Link el = l;
        el.cell = mv.first + j, el.elem = j, el.length = l.length + j;
        links.outputs.push_back(el);
      }
      links.outputs.push_back(l);  // kept only if the digital half has such an object (below)
    }
  }
}

// Which output candidates are digital objects: those the digital program declares
// (`found`) and an analog block assigns (MixedDesign::outputs).
void keepDigitalOutputs(const MixedDesign& md, const std::vector<std::pair<std::string, std::string>>& sigs,
                        const std::function<bool(uint32_t)>& found, MixedLinks& links) {
  std::vector<MixedLinks::Link> kept;
  for (const MixedLinks::Link& l : links.outputs) {
    const std::string& name = sigs[l.sig].second;
    bool listed = false;
    for (const auto& [module, names] : md.outputs)
      for (const std::string& n : names)
        if (n == name) listed = true;
    if (listed && found(l.sig)) kept.push_back(l);
  }
  links.outputs = std::move(kept);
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
  auto tb = parseTestbench(testbench.empty() ? std::string(c.sm.text(c.root))
                                             : testbench);  // a VPI application's banner, if it has one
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
    err += "vamsc: internal compiler error: AMIR of module `" + std::string(c.strings.str(c.hir.modules[top].name)) +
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
