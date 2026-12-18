// `vamsc --run` of a split mixed-signal design: the digital reference simulator on the
// digital program, the AMIR interpreter on the analog program, the mixed-signal runner
// (sim/mixed.h) between them.
//
// The cells the halves exchange are found by name: the analog program is flattened, so
// a variable of an instance is `path.name` there (the top's own names are unchanged),
// and the digital simulator finds the same object as `name` in the scope `top.path`.
#include <bit>
#include <cmath>
#include <filesystem>

#include "../run/digital_sim.h"
#include "mixed_impl.h"
#include "vams/driver/compilation.h"
#include "vams/run/amir_device.h"
#include "vams/run/runner.h"
#include "vams/sim/mixed.h"

namespace vams::mixed {
namespace {

// The digital half: the reference simulator, stepped one time slot at a time.
class DigitalAdapter final : public DigitalHalf {
 public:
  DigitalAdapter(const Compilation& c, const MixedDesign& md, std::string& out, DiagSink& diags, const std::vector<std::pair<std::string, std::string>>& sigs)
      : diags_(diags) {
    opts_.top = md.top;
    opts_.plusargs = c.options.plusargs;
    {
      std::error_code ec;
      std::filesystem::path p = std::filesystem::absolute(c.options.inputs[0], ec);
      if (!ec) opts_.sourceDir = p.parent_path().string();
    }
    eo_.top = opts_.top;
    sim_ = std::make_unique<dig::Sim>(md.ast, md.tokens, c.sm, const_cast<StringInterner&>(c.strings), md.values, opts_, diags, out, eo_);
    ok_ = sim_->elaborate() && !diags.hasErrors();
    if (!ok_) return;
    for (const elab::Scope& s : sim_->design.scopes) scopeByPath_[s.path] = static_cast<uint32_t>(&s - sim_->design.scopes.data());
    for (const auto& [scope, name] : sigs) {
      uint32_t h = lookup(scope, name);
      handles_.push_back(h);
      bool real = false;
      if (h != kNone32) {
        uint32_t sc = sim_->objects[h].scope;
        while (sc != kNone32 && sim_->design.scopes[sc].kind != elab::ScopeKind::Module) sc = sim_->design.scopes[sc].parent;
        if (sc != kNone32) real = md.wreals.count(std::string(sim_->strings.str(sim_->design.scopes[sc].moduleName)) + "." + name) != 0;
      }
      wreal_.push_back(real);
    }
    sim_->start();
  }
  bool ok() const { return ok_; }
  bool found(uint32_t sig) const { return sig < handles_.size() && handles_[sig] != kNone32; }

  double tick() const override { return std::pow(10.0, sim_->precision); }
  bool nextTime(uint64_t& t) const override { return !sim_->finished && sim_->sched.nextTime(t); }
  uint64_t now() const override { return sim_->now; }
  void runUntil(uint64_t horizon) override {
    struct Client {
      dig::Sim& s;
      void beginSlot(uint64_t t) {
        s.now = t;
        s.statements = 0;
        s.stepBudget = s.options.eventBudget;
      }
      void execute(dig::Event& ev) {
        s.execute(ev);
        if (s.finished) s.sched.stop();
      }
      void endOfSlot() { s.checkMonitors(); }
    } client{*sim_};
    if (!sim_->finished) sim_->sched.runUntil(client, horizon);
  }
  bool finished() const override { return sim_->finished; }
  int status() const override { return sim_->exitCode; }
  void end() override {
    if (sim_->finished) sim_->checkMonitors();
    sim_->flushFiles();
  }

  double read(uint32_t sig) override {
    uint32_t obj = handle(sig);
    if (obj == kNone32) return 0.0;
    const elab::Decl& o = sim_->objects[obj];
    if (o.kind == elab::ObjKind::Real) return sim_->objReal(sim_->rep(obj), 0);
    const LogicVec& v = sim_->objVal(sim_->rep(obj), 0);
    if (v.hasUnknown()) return 0.0;   // EXTEND: x and z (LRM 7.3.2, Table 7-1); an undriven wreal is 0.0
    uint64_t u = 0;
    if (!lv::toUint64(v, u)) return 0.0;
    if (sig < wreal_.size() && wreal_[sig]) return std::bit_cast<double>(u);
    if (o.isSigned && v.width() < 64 && v.width() > 0 && (u >> (v.width() - 1)) & 1) return static_cast<double>(static_cast<int64_t>(u | (~uint64_t(0) << v.width())));
    return static_cast<double>(u);
  }
  double readPlane(uint32_t sig, int plane) override {
    uint32_t obj = handle(sig);
    if (obj == kNone32) return 0.0;
    if (sim_->objects[obj].kind == elab::ObjKind::Real) return plane == 1 ? read(sig) : 0.0;
    const LogicVec& v = sim_->objVal(sim_->rep(obj), 0);
    uint64_t w = (plane == 1 ? v.a()[0] : v.b()[0]) & 0xffffffffu;
    if (v.width() < 32) w &= (uint64_t(1) << v.width()) - 1;
    return static_cast<double>(w);
  }
  double readSelect(uint32_t sig, int64_t first, int64_t last) override {
    uint32_t obj = handle(sig);
    if (obj == kNone32) return 0.0;
    const elab::Decl& o = sim_->objects[obj];
    const LogicVec& v = sim_->objVal(sim_->rep(obj), 0);
    int64_t hiPos = o.range.offset(first), loPos = o.range.offset(last);
    if (hiPos < 0 || loPos < 0) return 0.0;
    if (hiPos < loPos) std::swap(hiPos, loPos);
    uint64_t r = 0;
    for (int64_t p = hiPos; p >= loPos; --p) {
      Bit b = v.bit(static_cast<uint32_t>(p));
      r = (r << 1) | (b == Bit::One ? 1u : 0u);   // EXTEND: x and z bits (Table 7-1) read 0
    }
    return static_cast<double>(r);
  }
  void write(uint32_t sig, double v, uint64_t at) override {
    uint32_t obj = handle(sig);
    if (obj == kNone32) return;
    obj = sim_->rep(obj);
    const elab::Decl& o = sim_->objects[obj];
    dig::Event ev;
    ev.a = obj;
    ev.b = 0;
    if (o.kind == elab::ObjKind::Real) {
      ev.kind = dig::Event::NbaReal;
      ev.real = v;
    } else {
      ev.kind = dig::Event::Nba;
      ev.lo = 0;
      ev.width = o.width;
      ev.value = LogicVec::fromInt(o.width, static_cast<int64_t>(std::llround(v)));
    }
    sim_->schedule(std::max(at, sim_->now), std::move(ev), 0);
  }
  void writeNow(uint32_t sig, double v) override {
    uint32_t obj = handle(sig);
    if (obj == kNone32) return;
    obj = sim_->rep(obj);
    if (sim_->objects[obj].kind == elab::ObjKind::Real) sim_->writeReal(obj, 0, v);
    else sim_->writeBits(obj, 0, 0, LogicVec::fromInt(sim_->objects[obj].width, static_cast<int64_t>(std::llround(v))), true);
  }
  void trigger(uint32_t sig, uint64_t at) override {
    uint32_t obj = handle(sig);
    if (obj == kNone32) return;
    obj = sim_->rep(obj);
    uint64_t cur = 0;
    lv::toUint64(sim_->objVal(obj, 0), cur);
    uint64_t& next = nextCount_[obj];
    next = std::max(next, cur) + 1;
    dig::Event ev;
    ev.kind = dig::Event::Nba;
    ev.a = obj;
    ev.b = 0;
    ev.lo = 0;
    ev.width = 32;
    ev.value = LogicVec::fromInt(32, static_cast<int64_t>(next & 0xffffffffu));
    sim_->schedule(std::max(at, sim_->now), std::move(ev), 0);
  }

 private:
  uint32_t handle(uint32_t sig) const { return sig < handles_.size() ? handles_[sig] : kNone32; }
  uint32_t lookup(const std::string& scopePath, const std::string& name) {
    auto it = scopeByPath_.find(scopePath);
    if (it == scopeByPath_.end()) return kNone32;
    Symbol sym = sim_->strings.find(name);
    if (!sym.valid()) return kNone32;
    const elab::Scope& s = sim_->design.scopes[it->second];
    auto e = s.names.find(sym.v);
    if (e == s.names.end() || e->second.kind != elab::Entity::Object) return kNone32;
    return e->second.id;
  }
  DiagSink& diags_;
  DigitalRunOptions opts_;
  elab::Options eo_;   // the simulator keeps a reference
  std::unique_ptr<dig::Sim> sim_;
  bool ok_ = false;
  std::unordered_map<std::string, uint32_t> scopeByPath_;
  std::vector<uint32_t> handles_;
  std::vector<uint8_t> wreal_;   // per handle: a real-valued net (64 bits of a real)
  std::unordered_map<uint32_t, uint64_t> nextCount_;
};

class Cells final : public AnalogCells {
 public:
  explicit Cells(AmirMachine& m) : m_(m) {}
  std::span<double> accepted() override { return m_.acceptedMemory(); }
  std::span<const double> evaluated() override { return m_.evaluatedMemory(); }

 private:
  AmirMachine& m_;
};

bool startsWith(std::string_view s, std::string_view p) { return s.substr(0, p.size()) == p; }

}  // namespace

int runMixedDesign(const Compilation& c, const RunOptions& options, std::string& out, std::string& err) {
  const MixedDesign& md = *c.mixed;
  auto tb = parseTestbench(c.sm.text(c.root));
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

  // The analog module: the last top of the analog program.
  size_t top = SIZE_MAX;
  for (const InstanceNode& node : c.elab.nodes) {
    if (node.parent != kNone32) continue;
    for (size_t i = 0; i < c.hir.modules.size(); ++i)
      if (c.hir.modules[i].name == node.moduleName) top = i;
  }
  if (!md.analogModules || top == SIZE_MAX) {
    // A digital design: the digital half alone.
    DigitalAdapter d(c, md, out, runDiags, {});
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
    err += "vamsc: internal compiler error: AMIR of module `" + std::string(c.strings.str(c.hir.modules[top].name)) + "` failed verification after `lower`: " + ok.error() + "\n";
    return 70;
  }
  AmirDevice device(c, top);
  device.machine().domainErrors = true;
  Cells cells(device.machine());
  std::string topName(c.strings.str(c.hir.modules[top].name));

  // The links, by the names of the memory variables of the flat analog module.
  MixedLinks links;
  std::vector<std::pair<std::string, std::string>> sigs;   // (digital scope path, name)
  auto sig = [&](const std::string& path, const std::string& name) {
    sigs.emplace_back(path, name);
    return static_cast<uint32_t>(sigs.size() - 1);
  };
  const AmirModule& am = c.amir.modules[top];
  std::vector<std::string> memNames;
  for (const AmirModule::MemoryVar& mv : am.memory) {
    std::string full(c.strings.str(mv.name));
    size_t dot = full.rfind('.');
    std::string rel = dot == std::string::npos ? std::string() : full.substr(0, dot);
    std::string base = dot == std::string::npos ? full : full.substr(dot + 1);
    std::string path = rel.empty() ? topName : topName + "." + rel;
    MixedLinks::Link l;
    l.cell = mv.first;
    if (base.size() > 4 && (base.ends_with("$mxa") || base.ends_with("$mxb"))) {
      l.sig = sig(path, base.substr(0, base.size() - 4));
      l.plane = base.ends_with("$mxa") ? 1 : 2;
      links.inputs.push_back(l);
    } else if (size_t sp = base.find("$mxs"); sp != std::string::npos && sp > 0) {
      std::string range = base.substr(sp + 4);
      size_t us = range.find('_');
      l.sig = sig(path, base.substr(0, sp));
      l.first = std::strtoll(range.c_str(), nullptr, 10);
      l.last = us == std::string::npos ? l.first : std::strtoll(range.c_str() + us + 1, nullptr, 10);
      links.inputs.push_back(l);
    } else if (base.size() > 4 && base.ends_with("$mxd")) {
      l.sig = sig(path, base.substr(0, base.size() - 4));
      links.inputs.push_back(l);
    } else if (base.size() > 4 && base.ends_with("$mxe")) {
      l.sig = sig(path, base.substr(0, base.size() - 4));
      links.events.push_back(l);
    } else if (startsWith(base, "mx$f")) {
      l.sig = sig(path, "mx$n" + base.substr(4));
      links.flags.push_back(l);
    } else if (startsWith(base, "mx$c") || startsWith(base, "mx$e")) {   // mx$e: an absdelta
      l.sig = sig(path, "mx$a" + base.substr(4));
      l.sameTime = base[3] == 'e';
      links.events.push_back(l);
    } else if (startsWith(base, "mx$p")) {
      l.sig = sig(path, "mx$v" + base.substr(4));
      links.probes.push_back(l);
    } else {
      l.sig = sig(path, base);
      links.outputs.push_back(l);   // kept only if the digital half has such an object (below)
    }
  }

  MixedOptions mo;
  static_cast<RunOptions&>(mo) = options;
  if (mo.title.empty()) mo.title = std::filesystem::path(c.options.inputs[0]).stem().string();
  bool failed = false;
  // Which output candidates are digital objects: those the digital program declares
  // and an analog block assigns (MixedDesign::outputs).
  {
    DiagSink quiet(&c.options.diag);
    std::string none;
    DigitalAdapter probe(c, md, none, quiet, sigs);
    if (!probe.ok()) {
      appendRebased(runDiags, quiet.all(), c.sm, md.tokens);
      flushDiags();
      return 1;
    }
    std::vector<MixedLinks::Link> kept;
    for (const MixedLinks::Link& l : links.outputs) {
      const std::string& name = sigs[l.sig].second;
      bool listed = false;
      for (const auto& [module, names] : md.outputs)
        for (const std::string& n : names)
          if (n == name) listed = true;
      if (listed && probe.found(l.sig)) kept.push_back(l);
    }
    links.outputs = std::move(kept);
  }
  mo.makeDigital = [&]() -> std::unique_ptr<DigitalHalf> {
    auto d = std::make_unique<DigitalAdapter>(c, md, out, runDiags, sigs);
    if (!d->ok()) failed = true;
    return d;
  };
  int status = runMixed(device, cells, links, *tb, mo, out, err);
  flushDiags();
  if (failed) return 1;
  return status;
}

}  // namespace vams::mixed
