// The analog runner as a VPI host (analog_host.h).
//
// Handles: a module (vpiModule, a = instance), a net or node (vpiNet, vpiNode, a = flat net
// + 1; one that shares its flat net with a net above it, a vector or a bit of one: NetRef),
// a branch (vpiBranch, a = branch + 1; a vector of them: c = kLocal), a quantity of a branch
// (vpiQuantity, b = 1 potential, 2 flow), and those the parts below name.
#include "analog_host.h"
#include "analog_systf.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <functional>
#include <map>
#include <tuple>

#include "vams/driver/compilation.h"
#include "vams/ir/amir.h"
#include "vams/run/amir_device.h"
#include "vams/sim/testbench.h"

namespace vams::vpi {
namespace {

bool fail(const std::string& code, const std::string& msg) {
  Vpi::get().error(vpiError, code, msg);
  return false;
}
Obj* failObj(const std::string& code, const std::string& msg) {
  Vpi::get().error(vpiError, code, msg);
  return nullptr;
}

std::string number(const char* fmt, double v) {
  char buf[64];
  std::snprintf(buf, sizeof buf, fmt, v);
  return buf;
}

class AnalogHost final : public Host, public RunObserver {
 public:
  AnalogHost(const Compilation& c, size_t top, AmirDevice* device, int analyses) : c_(c), top_(top), device_(device), analyses_(analyses) { build(); }
  ~AnalogHost() override {
    Vpi::get().detachHost(this);
  }

  // ---- RunObserver ----
  void begin(const std::string& module, std::span<const DeviceUnknown> unknowns, AnalysisKind analysis, std::vector<double>& times) override {
    (void)module;
    unknowns_.assign(unknowns.begin(), unknowns.end());
    analysis_ = analysis;
    times_ = &times;
    x_.assign(unknowns_.size(), 0.0);
    time_ = dt_ = 0.0;
    Vpi& v = Vpi::get();
    v.attach(this);
    // The time callbacks set for this analysis while the one before it ended.
    for (auto [at, id] : next_) {
      timed_.emplace_back(at, id);
      force(at);
    }
    next_.clear();
    if (secondary_ || run_++ > 0) return;   // another library's host, or a later analysis of the run
    compileAnalogSites();
    building_ = true;   // 12.18: no analysis runs yet
    v.fireReason(cbEndOfCompile);
    building_ = false;
    v.fireReason(cbStartOfSimulation);
  }
  void accepted(double time, double dt, AnalysisKind analysis, bool initialStep, bool finalStep, const std::vector<double>& x) override {
    time_ = time;
    dt_ = dt;
    analysis_ = analysis;
    x_ = x;
    readContributions();
    inPoint_ = true;
    if (initialStep) fireAll(acbInitialStep);
    // 12.31.3: the accepted points of a transient follow its initial step (the operating
    // point at its start); an analysis of one point accepts that point.
    if (!initialStep || finalStep || (analysis != AnalysisKind::Tran && analysis != AnalysisKind::Ic)) fireAll(acbAcceptedPoint);
    // acbAbsTime / acbElapsedTime: once, at the point forced for them.
    for (size_t i = 0; i < timed_.size(); ++i) {
      auto [at, id] = timed_[i];
      if (std::fabs(at - time) > 1e-15 * std::max(1.0, std::fabs(at)) && at > time) continue;
      Callback* cb = Vpi::get().callback(id);
      timed_.erase(timed_.begin() + static_cast<std::ptrdiff_t>(i--));
      if (!cb || cb->removed) continue;
      fireOne(*cb);
      cb->removed = true;
    }
    if (finalStep) {
      inFinal_ = true;
      fireAll(acbFinalStep);
      inFinal_ = false;
    }
    inPoint_ = false;
  }
  int converged(double time, double dt, AnalysisKind analysis, const std::vector<double>& x) override {
    // 12.31.3 acbConvergenceTest: a callback that returns non-zero rejects the solution
    // (the suite's fixtures fix this polarity); 12.36 vpiRejectTransientStep and
    // vpiTransientFailConverge from inside the callback do the same by vpi_sim_control.
    double t0 = time_, dt0 = dt_;
    AnalysisKind a0 = analysis_;
    std::vector<double> x0 = x_;
    auto c0 = contributions_;
    time_ = time, dt_ = dt, analysis_ = analysis, x_ = x;
    readContributions();
    verdict_ = 0;
    inConvergence_ = true;
    Vpi& v = Vpi::get();
    for (size_t i = 0; i < v.callbackCount(); ++i) {
      Callback* cb = v.callback(static_cast<uint32_t>(i));
      if (!cb || cb->removed || cb->data.reason != acbConvergenceTest) continue;
      s_vpi_time t{};
      t.type = vpiAnalogTime;
      t.real = time;
      if (v.fire(*cb, nullptr, &t, nullptr) != 0 && verdict_ == 0) verdict_ = 1;
    }
    inConvergence_ = false;
    int verdict = verdict_;
    if (verdict) time_ = t0, dt_ = dt0, analysis_ = a0, x_ = std::move(x0), contributions_ = std::move(c0);   // the rejected solve leaves no trace
    return verdict;
  }
  bool stopRequested() override { return stop_; }
  // An ac analysis (12.8, 12.10): each frequency's small-signal solution is a point of its
  // own, seen by acbAcceptedPoint with vpi_get_analog_freq() the frequency and the
  // imaginary half of vpi_get_analog_value() the solution's imaginary part.
  void smallSignal(double freq, const std::vector<double>& re, const std::vector<double>& im) override {
    std::vector<double> op = x_;
    AnalysisKind a0 = analysis_;
    x_ = re;
    imag_ = im;
    std::vector<ContribValue> c0 = std::move(contributions_);
    readContributions();
    freq_ = freq;
    analysis_ = AnalysisKind::Ac;
    inPoint_ = true;
    fireAll(acbAcceptedPoint);
    inPoint_ = false;
    x_ = std::move(op);
    contributions_ = std::move(c0);
    imag_.clear();
    freq_ = 0.0;
    analysis_ = a0;
  }

  void frequencies(double first, double last) override { firstFreq_ = first, lastFreq_ = last; }

  // A point of an external host (`*! external`): nothing solved, every call called once.
  void setSecondary(bool on) { secondary_ = on; }
  void externalPoint(const ExternalPoint& p, uint32_t firstSite, uint32_t endSite) {
    noSolution_ = true;
    analysis_ = p.analysis;
    bool dc = p.analysis != AnalysisKind::Tran;
    time_ = dc ? 0.0 : p.time;
    dt_ = dc ? 0.0 : p.dt;
    freq_ = p.analysis == AnalysisKind::Ac ? p.freq : 0.0;
    inPoint_ = true;
    for (uint32_t s = firstSite; s < endSite && s < analogSiteCount(); ++s) {
      const AnalogSite& site = analogSite(s);
      std::vector<double> args(site.args.size(), 0.0), outs, partials;
      for (size_t k = 0; k < site.args.size(); ++k)
        if (site.args[k].constant) args[k] = site.args[k].value;
      callAnalogSystf(s, args, outs, partials);
    }
    inPoint_ = false;
  }
  void end() override {
    if (secondary_ || run_ < analyses_) return;   // another analysis follows
    Vpi::get().fireReason(cbEndOfSimulation);
    std::fflush(stdout);
    Vpi::get().detach();
  }


  // ======================================================================================
  // The analog statement object model (Verilog-AMS 11.6.16-11.6.21), on the syntax tree
  // of each instance's module: processes (vpiAnalog), statements, contributions,
  // expressions, access functions, disciplines. A handle: a = node, b = instance,
  // c = kSyn; a discipline: (vpiDiscipline, its declaration node, 0, kSyn).
  // ======================================================================================
  static constexpr uint64_t kSyn = 0x53796e00;   // "Syn"
  static bool isSyn(const Obj* o) { return o && o->c == kSyn; }
  // The design as written (a flattened hierarchy keeps it beside the flat one).
  const Ast& ast() const { return c_.sourceAst ? *c_.sourceAst : c_.ast; }
  const TokenStream& toks() const { return c_.sourceTokens ? *c_.sourceTokens : c_.tokens; }
  std::string_view tok(uint32_t t) const { return tokenText(toks(), c_.sm, t); }
  uint32_t unwrapNode(uint32_t n) const {
    while (n && ast().kind(NodeId(n)) == NodeKind::Attributed) n = ast().rhs(NodeId(n));
    return n;
  }
  NodeKind kindOf(uint32_t n) const { return ast().kind(NodeId(n)); }
  // The declaration a scope is of: its module, its generate block (or the one item a generate
  // construct without begin/end has), its named block.
  uint32_t moduleNode(uint32_t inst) {
    if (insts_[inst].node) return insts_[inst].node;
    uint32_t m = 0;
    for (uint32_t n = 1; n < ast().size() && !m; ++n)
      if (kindOf(n) == NodeKind::Module && tok(ast().mainToken(NodeId(n))) == insts_[inst].module) m = n;
    return insts_[inst].node = m ? m : c_.hir.modules[top_].node.v;
  }
  // What stands in a scope, `generate` regions opened.
  std::vector<uint32_t> itemsOf(uint32_t inst) {
    const uint32_t m = moduleNode(inst);
    std::vector<uint32_t> r;
    auto add = [&](auto&& self, uint32_t n) -> void {
      if (const uint32_t u = unwrapNode(n); kindOf(u) != NodeKind::GenerateRegion) r.push_back(u);
      else
        for (uint32_t c : ast().list(NodeId(u))) self(self, c);
    };
    if (const NodeKind k = kindOf(m); k == NodeKind::Module || k == NodeKind::GenBlock || k == NodeKind::Block)
      for (uint32_t c : ast().list(NodeId(m))) add(add, c);
    else if (m) add(add, m);
    return r;
  }
  // Access functions and disciplines, from the nature and discipline declarations.
  void buildNatures() {
    if (naturesBuilt_) return;
    naturesBuilt_ = true;
    std::map<std::string, std::string> accessOf;   // nature -> access function
    std::vector<uint32_t> roots;
    for (uint32_t n = 1; n < ast().size(); ++n) {
      NodeKind k = kindOf(n);
      if (k == NodeKind::NatureDecl) {
        for (uint32_t a : ast().list(NodeId(n)))
          if (kindOf(a) == NodeKind::NatureAttr && tok(ast().mainToken(NodeId(a))) == "access" && ast().lhs(NodeId(a)))
            accessOf[std::string(tok(ast().mainToken(NodeId(n))))] = std::string(tok(ast().mainToken(NodeId(ast().lhs(NodeId(a))))));
      } else if (k == NodeKind::DisciplineDecl) {
        disciplines_.push_back(n);
      }
    }
    for (uint32_t d : disciplines_)
      for (uint32_t item : ast().list(NodeId(d))) {
        if (kindOf(item) != NodeKind::DisciplineItem) continue;
        std::string_view what = tok(ast().mainToken(NodeId(item)));
        std::string nature(tok(ast().lhs(NodeId(item))));
        auto it = accessOf.find(nature);
        if (it == accessOf.end() || (what != "potential" && what != "flow")) continue;
        access_[it->second] = what == "flow";
      }
  }
  // The discipline declaration of a net of the flat module (0: none known).
  uint32_t disciplineOfNet(uint32_t net) {
    buildNatures();
    const HModule& m = c_.hir.modules[top_];
    if (net >= m.nets.size() || !m.nets[net].discipline.valid()) return 0;
    for (const HGlobals::Decl& d : c_.hir.globals.disciplines)
      if (d.id == m.nets[net].discipline)
        for (uint32_t n : disciplines_)
          if (tok(ast().mainToken(NodeId(n))) == c_.strings.str(d.name)) return n;
    return 0;
  }
  Obj* syn(int32_t type, uint32_t node, uint32_t inst) { return Vpi::get().make(type, node, inst, kSyn); }
  int32_t stmtType(uint32_t n) {
    switch (kindOf(n)) {
      case NodeKind::Block: return vpiBegin;
      case NodeKind::Assign: return vpiAssignment;
      case NodeKind::If: return vpiIf;
      case NodeKind::IfElse: return vpiIfElse;
      case NodeKind::Contribution: return vpiContrib;
      case NodeKind::Case: return vpiCase;
      case NodeKind::For: return vpiFor;
      case NodeKind::While: return vpiWhile;
      case NodeKind::Repeat: return vpiRepeat;
      case NodeKind::EventStmt: return vpiEventControl;
      case NodeKind::TaskEnable: {
        uint32_t call = ast().lhs(NodeId(n));
        return call && tok(ast().mainToken(NodeId(call))).starts_with("$") ? vpiSysTaskCall : vpiTaskCall;
      }
      default: return vpiNullStmt;
    }
  }
  Obj* stmtObj(uint32_t n, uint32_t inst) {
    n = unwrapNode(n);
    if (const uint32_t b = blockOf(n, inst); b != kNone32) return unit(b);
    return n ? syn(stmtType(n), n, inst) : nullptr;
  }
  bool isAccess(uint32_t call, bool* flow = nullptr) {
    buildNatures();
    auto it = access_.find(std::string(tok(ast().mainToken(NodeId(call)))));
    if (it == access_.end()) return false;
    if (flow) *flow = it->second;
    return true;
  }
  Obj* exprObj(uint32_t n, uint32_t inst) {
    n = unwrapNode(n);
    if (!n) return nullptr;
    switch (kindOf(n)) {
      case NodeKind::IntLit:
      case NodeKind::RealLit:
      case NodeKind::StringLit: return syn(vpiConstant, n, inst);
      case NodeKind::Unary:
      case NodeKind::Binary:
      case NodeKind::Ternary: return syn(vpiOperation, n, inst);
      case NodeKind::Call: {
        std::string_view name = tok(ast().mainToken(NodeId(n)));
        if (isAccess(n)) return syn(vpiAccessFunc, n, inst);
        return syn(name.starts_with("$") ? vpiSysFuncCall : vpiFuncCall, n, inst);
      }
      case NodeKind::Ident: {
        std::string name(tok(ast().mainToken(NodeId(n))));
        for (uint32_t u = inst;; u = insts_[u].parent) {   // its own scope, then the ones around it in the module
          if (Obj* o = handleByName(name, unit(u))) return o;
          Vpi::get().clearError();
          if (insts_[u].genvar == name) return constant(insts_[u].genvarValue);
          if (isModule(u)) return nullptr;
        }
      }
      default: return syn(vpiOperation, n, inst);
    }
  }
  // The branch an access function or a contribution's target names in a scope: one that is
  // declared, else the unnamed one of its nets, of which a module instance has one (5.4.2;
  // made here if only probes name it). Null for an index that is no constant.
  Obj* accessBranch(uint32_t call, uint32_t inst) {
    std::vector<uint32_t> args;
    for (uint32_t a : ast().list(NodeId(call))) args.push_back(unwrapNode(a));
    if (args.empty() || args.size() > 2) return nullptr;
    uint32_t local = kNone32;
    int32_t bit = -1;
    std::string name;
    if (!nameOf(args[0], inst, name)) return nullptr;
    if (args.size() == 1)
      for (uint32_t u = inst;; u = insts_[u].parent) {
        for (uint32_t i = 0; i < branches_.size(); ++i)
          if (branches_[i].inst == u && !branches_[i].name.empty() && branches_[i].name == name) return branchObj(i);
        if (isModule(u) || findLocal(u, name, local, bit)) break;   // a net of this scope hides a branch further out
      }
    uint32_t net[2] = {kNone32, kNone32};
    for (size_t k = 0; k < args.size(); ++k) {
      if (!nameOf(args[k], inst, name) || !visibleLocal(inst, name, local, bit)) return nullptr;
      if (locals_[local].vector && bit < 0) return nullptr;   // a whole vector: a branch per bit
      net[k] = locals_[local].bits[bit < 0 ? 0 : static_cast<uint32_t>(bit)];
    }
    if (net[0] == kNone32) return nullptr;
    const uint32_t pos = node(net[0]), neg = node(net[1]), owner = moduleOf(inst);
    for (uint32_t i = 0; i < branches_.size(); ++i)
      if (branches_[i].inst == owner && branches_[i].name.empty() && branches_[i].flowUnknown == kNone32 && branches_[i].pos == pos && branches_[i].neg == neg) return branchObj(i);
    Branch br;
    br.pos = pos, br.neg = neg, br.rawPos = ground(net[0]), br.rawNeg = ground(net[1]);
    br.inst = owner;
    br.probe = true;
    branches_.push_back(br);
    return branchObj(static_cast<uint32_t>(branches_.size() - 1));
  }
  // `a` or `a[constant]` as the module writes it, in the form the names here have.
  bool nameOf(uint32_t n, uint32_t inst, std::string& name) {
    n = unwrapNode(n);
    if (kindOf(n) == NodeKind::Ident) return name = std::string(tok(ast().mainToken(NodeId(n)))), true;
    if (kindOf(n) != NodeKind::Index) return false;
    double v = 0;
    bool integer = false;
    if (!nameOf(ast().lhs(NodeId(n)), inst, name) || !constOf(ast().rhs(NodeId(n)), inst, v, integer) || !integer) return false;
    name += "[" + std::to_string(static_cast<int64_t>(v)) + "]";
    return true;
  }
  Obj* disciplineObj(uint32_t decl) { return decl ? Vpi::get().make(vpiDiscipline, decl, 0, kSyn) : nullptr; }
  // Natures (11.6.2): (vpiNature, its declaration node, 0, kSyn), in declaration order.
  std::vector<uint32_t> natureDecls() {
    std::vector<uint32_t> r;
    for (uint32_t n = 1; n < ast().size(); ++n)
      if (kindOf(n) == NodeKind::NatureDecl) r.push_back(n);
    return r;
  }
  uint32_t natureNamed(std::string_view name) {
    for (uint32_t n : natureDecls())
      if (tok(ast().mainToken(NodeId(n))) == name) return n;
    return 0;
  }
  uint32_t natureBase(uint32_t nature) {   // `nature a : b`: b
    for (uint32_t a : ast().list(NodeId(nature)))
      if (kindOf(a) == NodeKind::NatureAttr && tok(ast().mainToken(NodeId(a))) == ":" && ast().lhs(NodeId(a)))
        return natureNamed(tok(ast().mainToken(NodeId(ast().lhs(NodeId(a))))));
    return 0;
  }
  uint32_t disciplineNature(uint32_t discipline, bool flow) {
    for (uint32_t item : ast().list(NodeId(discipline)))
      if (kindOf(item) == NodeKind::DisciplineItem && tok(ast().mainToken(NodeId(item))) == (flow ? "flow" : "potential"))
        return natureNamed(tok(ast().lhs(NodeId(item))));
    return 0;
  }
  Obj* natureObj(uint32_t decl) { return decl ? Vpi::get().make(vpiNature, decl, 0, kSyn) : nullptr; }
  Obj* branchDiscipline(uint32_t branch) {
    const Branch& br = branches_[branch];
    uint32_t n = br.rawPos != kNone32 ? br.rawPos : br.pos;
    return disciplineObj(n == kNone32 ? 0 : disciplineOfNet(n));
  }
  // The contributions of a module instance (11.6.20), scope by scope in source order, those of its generate
  // blocks included, each with the innermost scope it is in.
  struct Site {
    uint32_t node, scope;
  };
  std::vector<Site> contribNodes(uint32_t module) {
    std::vector<Site> r;
    std::function<void(NodeId, uint32_t)> walk = [&](NodeId n, uint32_t scope) {
      if (ast().kind(n) == NodeKind::Contribution) return r.push_back({n.v, scope});
      if (const uint32_t b = blockOf(n.v, scope); b != kNone32) scope = b;
      ast().forEachChild(n, [&](NodeId c) { walk(c, scope); });
    };
    for (uint32_t u = 0; u < insts_.size(); ++u)
      if (!isBlock(u) && moduleOf(u) == module)
        for (uint32_t c : itemsOf(u))
          if (kindOf(c) == NodeKind::AnalogBlock) walk(NodeId(c), u);
    return r;
  }
  // The named block a statement of a scope is (kNone32: none).
  uint32_t blockOf(uint32_t n, uint32_t scope) const {
    if (kindOf(n) == NodeKind::Block)
      for (uint32_t k = 0; k < insts_.size(); ++k)
        if (insts_[k].node == n && insts_[k].parent == scope && isBlock(k)) return k;
    return kNone32;
  }
  // Those whose target is the branch (quantity 0) or its potential (1) or flow (2).
  std::vector<Site> contribsOf(uint32_t branch, uint64_t quantity) {
    std::vector<Site> r;
    for (const Site& at : contribNodes(moduleOf(branches_[branch].inst))) {
      const uint32_t target = unwrapNode(ast().lhs(NodeId(at.node)));
      bool flow = false;
      if (kindOf(target) != NodeKind::Call || !isAccess(target, &flow) || (quantity && flow != (quantity == 2))) continue;
      if (Obj* b = accessBranch(target, at.scope); b && b->a == branch + 1) r.push_back(at);
    }
    return r;
  }
  bool indirect(uint32_t contrib) const { return tok(ast().mainToken(NodeId(contrib))) == ":"; }
  // What a contribution statement put on its branch at the last accepted point: 0 where it
  // was not executed; of an indirect one the value its target took.
  bool contribValue(uint32_t n, uint32_t inst, double& value) {
    if (indirect(n)) {
      bool flow = false;
      const uint32_t target = unwrapNode(ast().lhs(NodeId(n)));
      Obj* b = isAccess(target, &flow) ? accessBranch(target, inst) : nullptr;
      if (!b) return fail("VPI-VALUE", "vpi_get_value: the target of this contribution is no one branch");
      return valueOf(Vpi::get().make(vpiQuantity, b->a, flow ? 2 : 1), value);
    }
    const uint32_t at = c_.sm.spelling(toks().loc(ast().firstToken(NodeId(n)))).raw;
    value = 0.0;
    while (isBlock(inst)) inst = insts_[inst].parent;
    for (const ContribValue& k : contributions_)
      if (k.inst == inst && k.loc == at) value += imag_.empty() ? k.value : k.re;
    return true;
  }
  static bool paramAttr(NodeKind k) { return k == NodeKind::NatureAttr; }
  std::string attrName(uint32_t n) const {   // `abstol`, or in a discipline `potential.abstol`
    const uint32_t t = ast().mainToken(NodeId(n));
    std::string name(tok(t));
    if (t > 1 && toks().kind(t - 1) == TokenKind::Dot) name = std::string(tok(t - 2)) + "." + name;
    return name;
  }
  Obj* synHandle(int32_t type, Obj* ref) {
    uint32_t n = static_cast<uint32_t>(ref->a), inst = static_cast<uint32_t>(ref->b);
    if (ref->type == vpiParamAssign) {   // 11.6.12; in a nature or discipline: its attribute
      if (type == vpiModule && !paramAttr(kindOf(n))) return module(inst);
      if (type == vpiRhs) {
        if (paramAttr(kindOf(n))) return syn(vpiConstant, unwrapNode(ast().lhs(NodeId(n))), inst);
        const uint32_t up = insts_[inst].parent;
        return exprObj(kindOf(n) == NodeKind::ParamAssign ? ast().lhs(NodeId(n)) : n, up == UINT32_MAX ? inst : up);
      }
      if (type == vpiLhs) {
        if (paramAttr(kindOf(n))) return syn(vpiParameter, n, inst);
        if (kindOf(n) == NodeKind::ParamAssign) return paramByName(inst, std::string(tok(ast().mainToken(NodeId(n)))));
        uint32_t k = 0;   // an ordered one: the module's parameters in their order (6.3.2)
        for (const Override& o : overridesOf(inst))
          if (o.node == n) k = o.position;
        std::vector<Obj*> all = paramsOf(inst, false);
        return k < all.size() ? all[k] : nullptr;
      }
      return failObj("VPI-REL", "vpi_handle: a param assign has vpiLhs and vpiRhs (11.6.12)");
    }
    if (ref->type == vpiDiscipline) {
      buildNatures();
      if (type == vpiPotentialNature || type == vpiFlowNature) return natureObj(disciplineNature(n, type == vpiFlowNature));
      return failObj("VPI-REL", "vpi_handle: a discipline has no relationship " + std::to_string(type) + " in an analog run");
    }
    if (ref->type == vpiNature) {
      if (type == vpiParent) return natureObj(natureBase(n));   // none for a base nature: no error
      return failObj("VPI-REL", "vpi_handle: a nature has no relationship " + std::to_string(type) + " (11.6.2)");
    }
    if (type == vpiModule || type == vpiScope) return type == vpiScope ? unit(inst) : module(inst);
    switch (ref->type) {
      case vpiAnalog:
        if (type == vpiStmt) return stmtObj(ast().lhs(NodeId(n)), inst);
        break;
      case vpiContrib:
        if (type == vpiBranch) return accessBranch(unwrapNode(ast().lhs(NodeId(n))), inst);
        if (indirect(n) && (type == vpiLhs || type == vpiRhs)) {   // `V(out): lhs == rhs`
          const NodeId eq(unwrapNode(ast().rhs(NodeId(n))));
          return exprObj(type == vpiLhs ? ast().lhs(eq) : ast().rhs(eq), inst);
        }
        if (type == vpiRhs) return exprObj(ast().rhs(NodeId(n)), inst);
        break;
      case vpiAssignment:
        if (type == vpiLhs) return exprObj(ast().lhs(NodeId(n)), inst);
        if (type == vpiRhs) return exprObj(ast().rhs(NodeId(n)), inst);
        break;
      case vpiIf:
        if (type == vpiCondition) return exprObj(ast().lhs(NodeId(n)), inst);
        if (type == vpiStmt) return stmtObj(ast().rhs(NodeId(n)), inst);
        break;
      case vpiIfElse:
        if (type == vpiCondition) return exprObj(ast().lhs(NodeId(n)), inst);
        if (type == vpiStmt) return stmtObj(ast().pairFirst(ast().rhs(NodeId(n))).v, inst);
        if (type == vpiElseStmt) return stmtObj(ast().pairSecond(ast().rhs(NodeId(n))).v, inst);
        break;
      case vpiWhile:
      case vpiRepeat:
      case vpiEventControl:
        if (type == vpiCondition) return exprObj(ast().lhs(NodeId(n)), inst);
        if (type == vpiStmt) return stmtObj(ast().rhs(NodeId(n)), inst);
        break;
      case vpiSysTaskCall:
        if (type == vpiUserSystf) {
          auto f = findAnalogSystf(tok(ast().mainToken(NodeId(ast().lhs(NodeId(n))))));
          return f ? Vpi::get().systfs()[f->index].handle : nullptr;
        }
        break;
      case vpiAccessFunc:
        if (type == vpiBranch) return accessBranch(n, inst);
        if (type == vpiDiscipline) {
          Obj* br = accessBranch(n, inst);
          return br ? branchDiscipline(static_cast<uint32_t>(br->a - 1)) : nullptr;
        }
        break;
      default: break;
    }
    return failObj("VPI-REL", std::string("vpi_handle: a ") + typeName(ref->type) + " has no relationship " + std::to_string(type) + " in an analog run");
  }
  void blockStmts(uint32_t block, uint32_t inst, std::vector<Obj*>& out) {
    for (uint32_t c : ast().list(NodeId(block))) {
      const uint32_t u = unwrapNode(c);
      if (const NodeKind k = kindOf(u); k != NodeKind::Label && k != NodeKind::VarDecl && k != NodeKind::ParamGroup) out.push_back(stmtObj(u, inst));
    }
  }
  bool synIterate(int32_t type, Obj* ref, std::vector<Obj*>& out) {
    uint32_t n = static_cast<uint32_t>(ref->a), inst = static_cast<uint32_t>(ref->b);
    switch (ref->type) {
      case vpiNature:
        if (type == vpiChild) {
          for (uint32_t d : natureDecls())
            if (natureBase(d) == n) out.push_back(natureObj(d));
          return true;
        }
        if (type == vpiDiscipline) {   // the disciplines that bind it
          buildNatures();
          for (uint32_t d : disciplines_)
            if (disciplineNature(d, false) == n || disciplineNature(d, true) == n) out.push_back(disciplineObj(d));
          return true;
        }
        if (type == vpiParamAssign) return attrIterateOf(n, out), true;
        break;
      case vpiDiscipline:
        if (type == vpiParamAssign) return attrIterateOf(n, out), true;
        break;
      case vpiBegin:
        if (type != vpiStmt) break;
        blockStmts(n, inst, out);
        return true;
      case vpiSysTaskCall:
      case vpiTaskCall:
      case vpiSysFuncCall:
      case vpiFuncCall:
      case vpiAccessFunc: {
        if (type != vpiArgument) break;
        uint32_t call = ref->type == vpiSysTaskCall || ref->type == vpiTaskCall ? ast().lhs(NodeId(n)) : n;
        for (uint32_t a : ast().list(NodeId(call))) out.push_back(exprObj(a, inst));
        return true;
      }
      case vpiOperation: {
        if (type != vpiOperand) break;
        NodeKind k = kindOf(n);
        if (k == NodeKind::Unary) out.push_back(exprObj(ast().lhs(NodeId(n)), inst));
        else if (k == NodeKind::Binary) {
          out.push_back(exprObj(ast().lhs(NodeId(n)), inst));
          out.push_back(exprObj(ast().rhs(NodeId(n)), inst));
        } else if (k == NodeKind::Ternary) {
          out.push_back(exprObj(ast().lhs(NodeId(n)), inst));
          out.push_back(exprObj(ast().pairFirst(ast().rhs(NodeId(n))).v, inst));
          out.push_back(exprObj(ast().pairSecond(ast().rhs(NodeId(n))).v, inst));
        }
        return true;
      }
      default: break;
    }
    return fail("VPI-REL", std::string("vpi_iterate: a ") + typeName(ref->type) + " has no relationship " + std::to_string(type) + " in an analog run");
  }
  void attrIterateOf(uint32_t decl, std::vector<Obj*>& out) {   // 11.6.2: the attributes a nature or discipline gives
    for (uint32_t a : ast().list(NodeId(decl)))
      if (kindOf(a) == NodeKind::NatureAttr && tok(ast().mainToken(NodeId(a))) != ":") out.push_back(syn(vpiParamAssign, a, 0));
  }
  static int32_t opType(std::string_view op, NodeKind k) {
    if (k == NodeKind::Ternary) return vpiConditionOp;
    if (k == NodeKind::Unary) {
      if (op == "-") return vpiMinusOp;
      if (op == "+") return vpiPlusOp;
      if (op == "!") return vpiNotOp;
      if (op == "~") return vpiBitNegOp;
      return vpiUndefined;
    }
    static const std::pair<std::string_view, int32_t> table[] = {
        {"+", vpiAddOp}, {"-", vpiSubOp}, {"*", vpiMultOp}, {"/", vpiDivOp}, {"%", vpiModOp}, {"**", vpiPowerOp}, {"==", vpiEqOp},
        {"!=", vpiNeqOp}, {"<", vpiLtOp}, {"<=", vpiLeOp}, {">", vpiGtOp}, {">=", vpiGeOp}, {"&&", vpiLogAndOp}, {"||", vpiLogOrOp},
        {"&", vpiBitAndOp}, {"|", vpiBitOrOp}, {"^", vpiBitXorOp}, {"<<", vpiLShiftOp}, {">>", vpiRShiftOp}};
    for (auto [t, v] : table)
      if (t == op) return v;
    return vpiUndefined;
  }
  int32_t synGet(int32_t prop, Obj* o) {
    uint32_t n = static_cast<uint32_t>(o->a);
    switch (o->type) {
      case vpiContrib: {
        if (prop == vpiDirect) return tok(ast().mainToken(NodeId(n))) != ":";
        bool flow = false;
        if (prop == vpiFlow) return isAccess(unwrapNode(ast().lhs(NodeId(n))), &flow) && flow;
        break;
      }
      case vpiSysTaskCall:
      case vpiSysFuncCall:
        if (prop == vpiUserDefn) {
          uint32_t call = o->type == vpiSysTaskCall ? ast().lhs(NodeId(n)) : n;
          return findAnalogSystf(tok(ast().mainToken(NodeId(call)))) ? 1 : 0;
        }
        break;
      case vpiOperation:
        if (prop == vpiOpType) return opType(tok(ast().mainToken(NodeId(n))), kindOf(n));
        break;
      case vpiConstant:
        if (prop == vpiConstType) return kindOf(n) == NodeKind::RealLit ? vpiRealConst : kindOf(n) == NodeKind::StringLit ? vpiStringConst : vpiDecConst;
        if (prop == vpiSize) return kindOf(n) == NodeKind::RealLit ? 64 : kindOf(n) == NodeKind::StringLit ? static_cast<int32_t>(8 * (tok(ast().mainToken(NodeId(n))).size() - 2)) : 32;
        break;
      default: break;
    }
    if (prop == vpiLineNo && o->type != vpiDiscipline && o->type != vpiNature) {
      SourceLoc loc = c_.sm.spelling(toks().loc(ast().firstToken(NodeId(n))));
      return static_cast<int32_t>(c_.sm.lineCol(loc).line);
    }
    fail("VPI-PROP", std::string("vpi_get: a ") + typeName(o->type) + " has no property " + std::to_string(prop) + " in an analog run");
    return vpiUndefined;
  }
  bool synGetStr(int32_t prop, Obj* o, std::string& out) {
    uint32_t n = static_cast<uint32_t>(o->a);
    if (o->type == vpiParameter && (prop == vpiName || prop == vpiFullName)) return out = attrName(n), true;
    if (prop == vpiFile && o->type != vpiDiscipline && o->type != vpiNature) return out = c_.sm.path(c_.sm.fileOf(c_.sm.spelling(toks().loc(ast().firstToken(NodeId(n)))))), true;
    if ((o->type == vpiDiscipline || o->type == vpiNature) && (prop == vpiName || prop == vpiFullName)) return out = std::string(tok(ast().mainToken(NodeId(n)))), true;
    if ((o->type == vpiSysTaskCall || o->type == vpiTaskCall) && prop == vpiName) return out = std::string(tok(ast().mainToken(NodeId(ast().lhs(NodeId(n)))))), true;
    if ((o->type == vpiSysFuncCall || o->type == vpiFuncCall || o->type == vpiAccessFunc) && prop == vpiName) return out = std::string(tok(ast().mainToken(NodeId(n)))), true;
    if (prop == vpiDecompile) {
      for (uint32_t t = ast().firstToken(NodeId(n)); t <= ast().lastToken(NodeId(n)); ++t) out += tok(t);
      return true;
    }
    return fail("VPI-PROP", std::string("vpi_get_str: a ") + typeName(o->type) + " has no string property " + std::to_string(prop) + " in an analog run");
  }
  void synGetValue(Obj* o, p_vpi_value v) {
    uint32_t n = static_cast<uint32_t>(o->a);
    if (o->type == vpiContrib) {
      double x = 0.0;
      if (contribValue(n, static_cast<uint32_t>(o->b), x)) putNumber(v, x, false);
      return;
    }
    if (o->type == vpiParameter) n = unwrapNode(ast().lhs(NodeId(n)));
    else if (o->type != vpiConstant) {
      fail("VPI-VALUE", std::string("vpi_get_value: the value of a ") + typeName(o->type) + " is not kept in an analog run");
      return;
    }
    std::string text(tok(ast().mainToken(NodeId(n))));
    if (kindOf(n) == NodeKind::StringLit) {
      if (v->format != vpiStringVal && v->format != vpiObjTypeVal) {
        fail("VPI-FORMAT", "vpi_get_value: a string constant reads as vpiStringVal");
        return;
      }
      v->format = vpiStringVal;
      v->value.str = Vpi::get().valueBuf(text.size() >= 2 ? text.substr(1, text.size() - 2) : text);
      return;
    }
    double d = 0.0;
    if (!parseTbNumber(text, d)) d = std::strtod(text.c_str(), nullptr);
    switch (v->format) {
      case vpiObjTypeVal:
        v->format = kindOf(n) == NodeKind::RealLit ? vpiRealVal : vpiIntVal;
        if (v->format == vpiRealVal) v->value.real = d;
        else v->value.integer = static_cast<PLI_INT32>(d);
        return;
      case vpiRealVal: v->value.real = d; return;
      case vpiIntVal: v->value.integer = static_cast<PLI_INT32>(std::llround(d)); return;
      case vpiDecStrVal: v->value.str = Vpi::get().valueBuf(number("%g", d)); return;
      default: fail("VPI-FORMAT", "vpi_get_value: a numeric constant of an analog block reads as vpiRealVal, vpiIntVal or vpiDecStrVal");
    }
  }

  // ---- ports, variables and attributes of the analog modules (11.6.1, 2.9 / 26.6.42) ----
  // A port: (vpiPort, instance, index, kPort); a variable: (vpiRealVar | vpiIntegerVar,
  // variable of the flat module, instance, kVar); an attribute: (vpiAttribute, AttrSpec,
  // instance << 1 | on a definition, the owner's handle).
  static constexpr uint64_t kPort = 0x506f7274, kVar = 0x56617200;
  std::vector<uint32_t> portNames(uint32_t inst) {   // the Ident nodes of the module's port list
    std::vector<uint32_t> r;
    uint32_t m = moduleNode(inst);
    for (uint32_t c : ast().list(NodeId(m)))
      if (kindOf(c) == NodeKind::PortList)
        for (uint32_t pn : ast().list(NodeId(c))) {
          uint32_t u = unwrapNode(pn);
          if (kindOf(u) == NodeKind::Ident) r.push_back(u);
          else if (kindOf(u) == NodeKind::PortDecl)
            for (uint32_t id : ast().list(NodeId(u)))
              if (kindOf(id) == NodeKind::Ident) r.push_back(id);
        }
    return r;
  }
  Obj* varObj(uint32_t inst, uint32_t i) {
    const HVar& v = c_.hir.modules[top_].vars[i];
    return Vpi::get().make(v.type == Type::Integer ? vpiIntegerVar : v.type == Type::String ? vpiStringVar : vpiRealVar, i, inst, kVar);
  }
  // `x`, or an element of an array, `x[1]` or `x[1][2]`.
  Obj* varByName(uint32_t inst, const std::string& rest) {
    const HModule& m = c_.hir.modules[top_];
    const size_t at = rest.back() == ']' ? rest.find('[') : std::string::npos;
    const std::string name = rest.substr(0, at);
    for (uint32_t i = 0; i < m.vars.size(); ++i) {
      if (m.vars[i].function != kNone32 || varInst(i) != inst || varName(i) != name) continue;
      if (at == std::string::npos) return varObj(inst, i);
      std::vector<int32_t> index;
      for (size_t p = at; p < rest.size() && rest[p] == '['; p = rest.find(']', p) + 1) index.push_back(static_cast<int32_t>(std::strtol(rest.c_str() + p + 1, nullptr, 10)));
      return varElement(varObj(inst, i), index);
    }
    return nullptr;
  }
  // Which instance's module declares a variable or parameter of the flat module: the one
  // with the longest prefix whose module has the name.
  uint32_t ownerOf(std::string_view flat) const {
    uint32_t best = 0;
    for (uint32_t i = 0; i < insts_.size(); ++i)
      if (flat.starts_with(insts_[i].prefix) && insts_[i].prefix.size() > insts_[best].prefix.size()) best = i;
    return best;
  }
  // The scope a variable is declared in and its name there. The flat module names one of a named
  // block as the block does, so that it is found by its declaration (findBlockVars).
  uint32_t varInst(uint32_t i) const {
    auto b = blockVars_.find(i);
    return b != blockVars_.end() ? b->second : ownerOf(c_.strings.str(c_.hir.modules[top_].vars[i].name));
  }
  std::string varName(uint32_t i) const {
    const std::string_view flat = c_.strings.str(c_.hir.modules[top_].vars[i].name);
    if (auto b = blockVars_.find(i); b != blockVars_.end()) return std::string(tokenText(c_.tokens, c_.sm, c_.ast.mainToken(c_.hir.modules[top_].vars[i].node)));
    return localName(ownerOf(flat), flat);
  }
  std::unordered_map<uint32_t, uint32_t> blockVars_;
  void findBlockVars() {
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> declared;   // (module or generate block, place of the declared name) -> named block
    for (uint32_t b = 0; b < insts_.size(); ++b) {
      if (!isBlock(b)) continue;
      uint32_t outer = b;
      while (isBlock(outer)) outer = insts_[outer].parent;
      for (uint32_t item : itemsOf(b))
        if (kindOf(item) == NodeKind::VarDecl)
          for (uint32_t id : ast().list(NodeId(item)))
            if (kindOf(id) == NodeKind::Ident || kindOf(id) == NodeKind::Declarator) declared[{outer, c_.sm.spelling(toks().loc(ast().mainToken(NodeId(id)))).raw}] = b;
    }
    const HModule& m = c_.hir.modules[top_];
    for (uint32_t i = 0; i < m.vars.size() && !declared.empty(); ++i) {
      if (m.vars[i].function != kNone32 || !m.vars[i].node.valid()) continue;
      auto b = declared.find({instanceOf(m.vars[i].node), c_.sm.spelling(c_.tokens.loc(c_.ast.mainToken(m.vars[i].node))).raw});
      if (b != declared.end()) blockVars_[i] = b->second;
    }
  }
  static std::vector<HDim> varDims(const HVar& v) {
    if (!v.dims.empty() || !v.isArray) return v.dims;
    HDim d;
    d.left = v.left;
    d.right = v.descending ? v.left - static_cast<int64_t>(v.count) + 1 : v.left + static_cast<int64_t>(v.count) - 1;
    return {d};
  }
  // An element (vpiVarSelect, a = variable, b = instance, c = kVarSel | its position).
  static constexpr uint64_t kVarSel = 0x5673'0000'0000'0000, kConst = 0x436f'0000'0000'0000, kHigh = 0xffff'0000'0000'0000;
  Obj* varElement(Obj* var, std::span<const int32_t> index) {
    std::vector<HDim> dims = varDims(c_.hir.modules[top_].vars[var->a]);
    if (dims.empty() || index.size() != dims.size()) return failObj("VPI-INDEX", "a variable with " + std::to_string(dims.size()) + " dimensions is selected with " + std::to_string(index.size()) + " indices");
    uint64_t cell = 0;
    for (size_t k = 0; k < dims.size(); ++k) {
      const int64_t at = dims[k].cell(index[k]);
      if (at < 0) return failObj("VPI-INDEX", "the index " + std::to_string(index[k]) + " is outside the variable's range");
      cell = cell * dims[k].count() + static_cast<uint64_t>(at);
    }
    return Vpi::get().make(vpiVarSelect, var->a, var->b, kVarSel | cell);
  }
  static bool isVarSel(const Obj* o) { return o->type == vpiVarSelect && (o->c & kHigh) == kVarSel; }
  std::vector<int64_t> varIndex(const Obj* sel) const {
    std::vector<HDim> dims = varDims(c_.hir.modules[top_].vars[sel->a]);
    std::vector<int64_t> r(dims.size());
    uint64_t cell = sel->c & ~kHigh;
    for (size_t k = dims.size(); k-- > 0; cell /= dims[k].count()) {
      const int64_t at = static_cast<int64_t>(cell % dims[k].count());
      r[k] = dims[k].descending() ? dims[k].left - at : dims[k].left + at;
    }
    return r;
  }
  // An integer that a relation stands for (vpiLeftRange, vpiIndex, ...): (vpiConstant, value, 0, kConst).
  Obj* constant(int64_t v) { return Vpi::get().make(vpiConstant, static_cast<uint64_t>(v), 0, kConst); }
  static bool isConst(const Obj* o) { return o->type == vpiConstant && o->c == kConst; }

  // The cells of a variable: as the last accepted point left them; from acbConvergenceTest
  // those of the solution awaiting acceptance.
  bool varCell(Obj* o, const char* routine, uint32_t& cell) {
    const HVar& v = c_.hir.modules[top_].vars[o->a];
    if (o->c == kVar && v.isArray) return fail("VPI-VALUE", std::string(routine) + ": an array has no value: take a handle to an element (11.6.10)");
    if (!device_ || top_ >= c_.amir.modules.size()) return fail("VPI-VALUE", std::string(routine) + ": the variables of this run are not kept");
    const AmirModule& am = c_.amir.modules[top_];
    size_t k = 0;   // the outputs are the variables marked so, in order: two blocks may have one name each
    for (uint32_t i = 0; i < o->a; ++i) k += c_.hir.modules[top_].vars[i].output;
    if (v.output && k < am.outputs.size() && am.outputs[k].name == v.name && am.outputs[k].memory < am.memory.size()) {
      cell = am.memory[am.outputs[k].memory].first + (isVarSel(o) ? static_cast<uint32_t>(o->c & ~kHigh) : 0);
      return true;
    }
    return fail("VPI-VALUE", std::string(routine) + ": the variable is not kept in this run");
  }
  void varValue(Obj* o, p_vpi_value v) {
    uint32_t cell = 0;
    if (noSolution_) {
      fail("NOSOLUTION", "vpi_get_value: the host attached no solution (an external host's point, 12.10)");
      return;
    }
    if (!varCell(o, "vpi_get_value", cell)) return;
    AmirMachine& m = device_->machine();
    const double x = inConvergence_ ? m.evaluatedMemory()[cell] : m.acceptedMemory()[cell];
    const Type t = c_.hir.modules[top_].vars[o->a].type;
    if (t == Type::String) putText(v, std::string(m.stringValue(x)));
    else putNumber(v, x, t == Type::Integer);
  }
  Obj* putVar(Obj* o, p_vpi_value v) {
    uint32_t cell = 0;
    if (inConvergence_) return failObj("VPI-VALUE", "vpi_put_value: a solution awaiting acceptance is not changed");
    if (!v || !varCell(o, "vpi_put_value", cell)) return v ? nullptr : failObj("VPI-ARG", "vpi_put_value: no value");
    AmirMachine& m = device_->machine();
    const Type t = c_.hir.modules[top_].vars[o->a].type;
    double x = 0.0;
    if (t == Type::String) {
      if (v->format != vpiStringVal || !v->value.str) return failObj("VPI-FORMAT", "vpi_put_value: a string variable takes vpiStringVal");
      x = m.stringHandle(v->value.str);
    } else if (v->format == vpiRealVal) {
      x = t == Type::Integer ? static_cast<double>(static_cast<int32_t>(std::llround(v->value.real))) : v->value.real;
    } else if (v->format == vpiIntVal) {
      x = v->value.integer;
    } else {
      return failObj("VPI-FORMAT", "vpi_put_value: a variable of an analog block takes vpiRealVal or vpiIntVal");
    }
    m.acceptedMemory()[cell] = x;
    return nullptr;
  }
  // A number in the format asked for (27.14: integers in the string formats too).
  void putNumber(p_vpi_value v, double x, bool integer) {
    if (v->format == vpiObjTypeVal) v->format = integer ? vpiIntVal : vpiRealVal;
    const uint32_t bits = static_cast<uint32_t>(static_cast<int32_t>(std::llround(std::clamp(x, -2147483648.0, 2147483647.0))));
    switch (v->format) {
      case vpiRealVal: v->value.real = x; return;
      case vpiIntVal: v->value.integer = static_cast<PLI_INT32>(bits); return;
      case vpiDecStrVal: v->value.str = Vpi::get().valueBuf(integer ? std::to_string(static_cast<int32_t>(bits)) : number("%g", x)); return;
      case vpiBinStrVal:
      case vpiOctStrVal:
      case vpiHexStrVal:
        if (integer) {
          const uint32_t w = v->format == vpiBinStrVal ? 1 : v->format == vpiOctStrVal ? 3 : 4;
          std::string t;
          for (uint32_t at = (32 + w - 1) / w; at-- > 0;) t.push_back("0123456789abcdef"[(bits >> (at * w)) & ((1u << w) - 1)]);
          v->value.str = Vpi::get().valueBuf(t);
          return;
        }
        [[fallthrough]];
      default: fail("VPI-FORMAT", std::string("vpi_get_value: ") + (integer ? "an integer" : "a real number") + " of an analog block does not read in this format");
    }
  }
  void putText(p_vpi_value v, const std::string& text) {
    if (v->format != vpiStringVal && v->format != vpiObjTypeVal) {
      fail("VPI-FORMAT", "vpi_get_value: a string reads as vpiStringVal");
      return;
    }
    v->format = vpiStringVal;
    v->value.str = Vpi::get().valueBuf(text);
  }

  // Parameters (11.6.12): (vpiParameter, parameter of the flat module, instance, kPar).
  static constexpr uint64_t kPar = 0x50617200;
  std::vector<Obj*> paramsOf(uint32_t inst, bool locals = true) {
    std::vector<Obj*> r;
    const HModule& m = c_.hir.modules[top_];
    for (uint32_t i = 0; i < m.params.size(); ++i)
      if ((locals || !localParam(inst, i)) && ownerOf(c_.strings.str(m.params[i].name)) == inst) r.push_back(Vpi::get().make(vpiParameter, i, inst, kPar));
    return r;
  }
  Obj* paramByName(uint32_t inst, const std::string& name) {
    for (Obj* o : paramsOf(inst))
      if (c_.strings.str(c_.hir.modules[top_].params[o->a].name) == insts_[inst].prefix + name) return o;
    return nullptr;
  }
  // The ParamDecl of a parameter in its module (0: none found). The flat module makes the
  // parameters of an instance local ones: what they are is in their own declaration.
  uint32_t paramDecl(uint32_t inst, uint32_t i) {
    const std::string name = std::string(c_.strings.str(c_.hir.modules[top_].params[i].name)).substr(insts_[inst].prefix.size());
    uint32_t found = 0;
    std::function<void(NodeId)> walk = [&](NodeId n) {
      if (found) return;
      if (ast().kind(n) == NodeKind::ParamDecl && tok(ast().mainToken(n)) == name) found = n.v;
      else if (ast().kind(n) != NodeKind::AnalogBlock && ast().kind(n) != NodeKind::FunctionDecl) ast().forEachChild(n, walk);
    };
    walk(NodeId(moduleNode(inst)));
    return found;
  }
  bool localParam(uint32_t inst, uint32_t i) {
    const uint32_t decl = paramDecl(inst, i);
    if (!decl) return c_.hir.modules[top_].params[i].local;
    for (uint32_t t = ast().mainToken(NodeId(decl)); t > 0 && toks().kind(t) != TokenKind::Semi; --t) {
      if (toks().kind(t) == TokenKind::KwLocalparam) return true;
      if (toks().kind(t) == TokenKind::KwParameter) return false;
    }
    return false;
  }
  void paramValue(Obj* o, p_vpi_value v) {
    const HParam& p = c_.hir.modules[top_].params[o->a];
    if (p.isArray()) {
      fail("VPI-VALUE", "vpi_get_value: an array parameter has no one value");
      return;
    }
    double x = p.value.isNumeric() ? p.value.asReal() : 0.0;
    std::string text = p.value.type == Type::String ? std::string(c_.strings.str(p.value.s)) : std::string();
    if (device_)
      for (const DeviceParam& dp : device_->params())   // what the card set
        if (dp.name == c_.strings.str(p.name) && dp.aliasOf.empty()) x = dp.value, text = dp.text;
    if (p.type == Type::String) putText(v, text);
    else putNumber(v, x, p.type != Type::Real);
  }
  // The overrides in the instance's `#( ... )` (11.6.12 param assign).
  struct Override {
    uint32_t node, position;
  };
  std::vector<Override> overridesOf(uint32_t inst) {
    std::vector<Override> r;
    const uint32_t item = instanceItem(inst);
    const uint32_t list = item ? ast().lhs(NodeId(item)) : 0;
    if (list && kindOf(list) == NodeKind::ParamAssigns)
      for (uint32_t a : ast().list(NodeId(list))) r.push_back({a, static_cast<uint32_t>(r.size())});
    return r;
  }
  // The instantiation that makes an instance: its Instance item (and its InstanceBody).
  uint32_t instanceItem(uint32_t inst, uint32_t* body = nullptr) {
    const uint32_t up = insts_[inst].parent;
    if (up == UINT32_MAX) return 0;
    std::string name = insts_[inst].path.substr(insts_[inst].path.rfind('.') + 1);
    if (name.ends_with("]")) name.resize(name.rfind('['));   // an element of an array of instances
    uint32_t found = 0;
    std::function<void(NodeId)> walk = [&](NodeId n) {
      if (found || ast().kind(n) == NodeKind::AnalogBlock) return;
      if (ast().kind(n) != NodeKind::Instance) return ast().forEachChild(n, walk);
      const uint32_t b = ast().rhs(n);
      auto check = [&](uint32_t x) {
        if (kindOf(x) != NodeKind::InstanceBody || tok(ast().mainToken(NodeId(x))) != name || found) return;
        found = n.v;
        if (body) *body = x;
      };
      if (b && kindOf(b) == NodeKind::InstanceBodies) for (uint32_t x : ast().list(NodeId(b))) check(x);
      else if (b) check(b);
    };
    walk(NodeId(moduleNode(up)));
    return found;
  }
  // The declaration node of a name in a module: the Ident in a declaration list.
  uint32_t declOf(uint32_t inst, std::string_view name, NodeKind kind) {
    for (uint32_t u : itemsOf(inst)) {
      if (kindOf(u) != kind) continue;
      for (uint32_t id : ast().list(NodeId(u)))
        if ((kindOf(id) == NodeKind::Ident || kindOf(id) == NodeKind::Declarator) && tok(ast().mainToken(NodeId(id))) == name) return id;
    }
    return 0;
  }
  std::unordered_map<uint32_t, std::vector<uint32_t>> attrsOwn_, attrsShared_;
  bool attrsBuilt_ = false;
  const std::vector<uint32_t>* attrsAt(uint32_t node) {
    if (!attrsBuilt_) {
      attrsBuilt_ = true;
      auto add = [&](uint32_t t, const std::vector<uint32_t>& specs) {
        if (specs.size() > attrsOwn_[t].size()) attrsOwn_[t] = specs;
        NodeKind k = kindOf(t);
        if (k == NodeKind::VarDecl || k == NodeKind::PortDecl || k == NodeKind::NetDecl || k == NodeKind::Instance || k == NodeKind::InstanceBodies)
          ast().forEachChild(NodeId(t), [&](NodeId ch) {
            if (specs.size() > attrsShared_[ch.v].size()) attrsShared_[ch.v] = specs;
          });
      };
      for (uint32_t n = 1; n < ast().size(); ++n) {
        if (kindOf(n) != NodeKind::Attributed) continue;
        std::vector<uint32_t> specs;
        uint32_t t = n;
        while (kindOf(t) == NodeKind::Attributed) {
          for (uint32_t sp : ast().list(NodeId(ast().lhs(NodeId(t)))))
            if (kindOf(sp) == NodeKind::AttrSpec) specs.push_back(sp);
          t = ast().rhs(NodeId(t));
        }
        add(t, specs);
      }
      for (auto [node, attrs] : ast().sideAttributes) {
        std::vector<uint32_t> specs;
        for (uint32_t sp : ast().list(NodeId(attrs)))
          if (kindOf(sp) == NodeKind::AttrSpec) specs.push_back(sp);
        add(node, specs);
      }
    }
    if (auto it = attrsOwn_.find(node); it != attrsOwn_.end()) return &it->second;
    if (auto it = attrsShared_.find(node); it != attrsShared_.end()) return &it->second;
    return nullptr;
  }
  struct AttrSite {
    uint32_t node, inst;
    bool definition;
  };
  std::vector<AttrSite> attrSites(Obj* o) {
    std::vector<AttrSite> r;
    if (o->type == vpiModule) {
      uint32_t inst = static_cast<uint32_t>(o->a);
      r.push_back({moduleNode(inst), inst, true});
      uint32_t up = insts_[inst].parent;
      if (up != UINT32_MAX) {   // the instantiation in the parent's module
        std::string name = insts_[inst].path.substr(insts_[inst].path.rfind('.') + 1);
        for (uint32_t u : itemsOf(up)) {
          if (kindOf(u) != NodeKind::Instance) continue;
          bool mine = false;
          auto check = [&](uint32_t b) { mine = mine || (kindOf(b) == NodeKind::InstanceBody && tok(ast().mainToken(NodeId(b))) == name); };
          uint32_t bodies = ast().rhs(NodeId(u));
          if (bodies && kindOf(bodies) == NodeKind::InstanceBodies) for (uint32_t b : ast().list(NodeId(bodies))) check(b);
          else if (bodies) check(bodies);
          if (mine) r.push_back({u, up, false});
        }
      }
    } else if (o->type == vpiPort && o->c == kPort) {
      uint32_t inst = static_cast<uint32_t>(o->a);
      std::vector<uint32_t> names = portNames(inst);
      if (o->b < names.size()) {
        std::string_view name = tok(ast().mainToken(NodeId(names[o->b])));
        r.push_back({names[o->b], inst, false});
        if (uint32_t d = declOf(inst, name, NodeKind::PortDecl)) r.push_back({d, inst, false});
      }
    } else if (o->c == kVar) {
      uint32_t inst = static_cast<uint32_t>(o->b);
      if (uint32_t d = declOf(inst, varName(static_cast<uint32_t>(o->a)), NodeKind::VarDecl)) r.push_back({d, inst, false});
    } else if (isSyn(o) && o->type != vpiDiscipline) {
      r.push_back({static_cast<uint32_t>(o->a), static_cast<uint32_t>(o->b), false});
    }
    return r;
  }
  // What the instantiation connects to port k: the expression (0: none), and whether by name.
  uint32_t connection(uint32_t inst, uint32_t k, bool& byName) {
    uint32_t body = 0;
    byName = false;
    if (!instanceItem(inst, &body)) return 0;
    std::vector<uint32_t> names = portNames(inst);
    const std::string_view portName = k < names.size() ? tok(ast().mainToken(NodeId(names[k]))) : std::string_view();
    uint32_t pos = 0, expr = 0;
    for (uint32_t conn : ast().list(NodeId(body))) {
      const uint32_t cu = unwrapNode(conn);
      if (kindOf(cu) == NodeKind::Range) continue;
      if (kindOf(cu) == NodeKind::PortConn) {
        byName = true;
        if (tok(ast().mainToken(NodeId(cu))) == portName) expr = ast().lhs(NodeId(cu));
      } else if (pos == k) {
        expr = cu;
      }
      ++pos;
    }
    return unwrapNode(expr);
  }
  // A net the instance's module names, as an object of an expression.
  Obj* netExpr(uint32_t n, uint32_t inst) {
    std::string name;
    uint32_t local = 0;
    int32_t bit = -1;
    if (n && (kindOf(n) == NodeKind::Ident || kindOf(n) == NodeKind::Index) && nameOf(n, inst, name) && visibleLocal(inst, name, local, bit)) return netObj(vpiNet, local, bit);
    return exprObj(n, inst);
  }
  // A constant of the instance: numbers, its parameters, arithmetic, $clog2/$rtoi/$itor.
  bool constOf(uint32_t n, uint32_t inst, double& v, bool& integer) {
    n = unwrapNode(n);
    switch (kindOf(n)) {
      case NodeKind::IntLit: integer = true; return parseTbNumber(std::string(tok(ast().mainToken(NodeId(n)))), v);
      case NodeKind::RealLit: integer = false; return parseTbNumber(std::string(tok(ast().mainToken(NodeId(n)))), v);
      case NodeKind::Ident: {
        const std::string name(tok(ast().mainToken(NodeId(n))));
        for (uint32_t u = inst;; u = insts_[u].parent) {
          const std::string flat = insts_[u].prefix + name;
          for (const HParam& p : c_.hir.modules[top_].params)
            if (c_.strings.str(p.name) == flat && p.value.isNumeric()) {
              integer = p.value.type == Type::Integer;
              v = integer ? static_cast<double>(p.value.i) : p.value.r;
              return true;
            }
          if (insts_[u].genvar == name) return integer = true, v = static_cast<double>(insts_[u].genvarValue), true;
          if (isModule(u)) return false;
        }
      }
      case NodeKind::Unary: {
        if (!constOf(ast().lhs(NodeId(n)), inst, v, integer)) return false;
        std::string_view op = tok(ast().mainToken(NodeId(n)));
        if (op == "-") v = -v;
        else if (op == "!") v = v == 0, integer = true;
        return true;
      }
      case NodeKind::Binary: {
        double a = 0, b = 0;
        bool ia = false, ib = false;
        if (!constOf(ast().lhs(NodeId(n)), inst, a, ia) || !constOf(ast().rhs(NodeId(n)), inst, b, ib)) return false;
        std::string_view op = tok(ast().mainToken(NodeId(n)));
        integer = ia && ib;
        if (op == "+") v = a + b;
        else if (op == "-") v = a - b;
        else if (op == "*") v = a * b;
        else if (op == "/") v = integer ? (b == 0 ? 0 : std::trunc(a / b)) : a / b;
        else if (op == "**") v = std::pow(a, b);
        else return false;
        return true;
      }
      case NodeKind::Call: {
        std::string_view f = tok(ast().mainToken(NodeId(n)));
        auto args = ast().list(NodeId(n));
        if (args.size() != 1) return false;
        double a = 0;
        bool ia = false;
        if (!constOf(args[0], inst, a, ia)) return false;
        if (f == "$clog2") v = a <= 1 ? 0 : std::ceil(std::log2(a)), integer = true;
        else if (f == "$rtoi") v = std::trunc(a), integer = true;
        else if (f == "$itor") v = a, integer = false;
        else return false;
        return true;
      }
      default: return false;
    }
  }
  bool attrIterate(Obj* owner, std::vector<Obj*>& out) {
    if (owner->type == vpiAttribute) return fail("VPI-REL", "vpi_iterate: an attribute has no relationship 105 (vpiAttribute)");
    std::vector<std::pair<std::string, Obj*>> found;
    for (const AttrSite& site : attrSites(owner)) {
      const std::vector<uint32_t>* specs = attrsAt(site.node);
      if (!specs) continue;
      for (uint32_t sp : *specs) {
        std::string name(tok(ast().mainToken(NodeId(sp))));
        Obj* a = Vpi::get().make(vpiAttribute, sp, (uint64_t(site.inst) << 1) | (site.definition ? 1 : 0), reinterpret_cast<uint64_t>(owner));
        auto it = std::find_if(found.begin(), found.end(), [&](auto& f) { return f.first == name; });
        if (it != found.end()) it->second = a;
        else found.emplace_back(name, a);
      }
    }
    for (auto& [name, a] : found) out.push_back(a);
    return true;
  }
  void attrValue(Obj* o, p_vpi_value v) {
    uint32_t value = ast().lhs(NodeId(static_cast<uint32_t>(o->a)));
    double d = 1;
    bool integer = true;
    if (value && !constOf(value, static_cast<uint32_t>(o->b >> 1), d, integer)) {
      fail("VPI-VALUE", "vpi_get_value: the attribute's value is not a constant this run can read");
      return;
    }
    switch (v->format) {
      case vpiObjTypeVal:
        v->format = integer ? vpiIntVal : vpiRealVal;
        if (integer) v->value.integer = static_cast<PLI_INT32>(d);
        else v->value.real = d;
        return;
      case vpiIntVal: v->value.integer = static_cast<PLI_INT32>(std::llround(d)); return;
      case vpiRealVal: v->value.real = d; return;
      default: fail("VPI-FORMAT", "vpi_get_value: an attribute of an analog module reads as vpiIntVal or vpiRealVal");
    }
  }
  // The analog blocks of an instance's module.
  void processes(uint32_t inst, std::vector<Obj*>& out) {
    for (uint32_t u : itemsOf(inst))
      if (kindOf(u) == NodeKind::AnalogBlock) out.push_back(syn(vpiAnalog, u, inst));
  }

  // ---- scopes: a module instance, a generate block, a named block of an analog block ----
  // (vpiModule | vpiGenScope | vpiNamedBegin, scope); the blocks of a generate loop together:
  // (vpiGenScopeArray, the first of them).
  static bool isScope(const Obj* o) { return o && o->c == 0 && (o->type == vpiModule || o->type == vpiGenScope || o->type == vpiNamedBegin); }
  bool isModule(uint32_t i) const { return insts_[i].type == vpiModule; }
  bool isBlock(uint32_t i) const { return insts_[i].type == vpiNamedBegin; }
  uint32_t moduleOf(uint32_t i) const {
    while (!isModule(i)) i = insts_[i].parent;
    return i;
  }
  Obj* unit(uint32_t i) { return Vpi::get().make(insts_[i].type, i); }
  static std::string lastName(const std::string& path) { return path.substr(path.rfind('.') + 1); }
  // The blocks of the generate loop one is of, in order (none: it is of no loop).
  std::vector<uint32_t> loopBlocks(uint32_t member) const {
    std::vector<uint32_t> r;
    if (insts_[member].genvar.empty()) return r;
    for (uint32_t i = 0; i < insts_.size(); ++i)
      if (insts_[i].parent == insts_[member].parent && !insts_[i].genvar.empty() && loopName(i) == loopName(member)) r.push_back(i);
    return r;
  }
  std::string loopName(uint32_t member) const {
    const std::string& path = insts_[member].path;
    return path.substr(0, path.rfind('['));
  }
  Obj* scopeHandle(int32_t type, Obj* ref) {
    const uint32_t i = static_cast<uint32_t>(ref->a), up = insts_[i].parent;
    if (ref->type == vpiGenScopeArray) {
      if (type == vpiModule) return module(i);
      if (type == vpiScope || type == vpiParent) return unit(up);
    } else {
      if (type == vpiModule) return !isModule(i) ? module(i) : up == UINT32_MAX ? nullptr : module(up);
      if (type == vpiGenScopeArray && ref->type == vpiGenScope) return insts_[i].genvar.empty() ? nullptr : Vpi::get().make(vpiGenScopeArray, loopBlocks(i)[0]);
      if (type == vpiScope || type == vpiParent) return up == UINT32_MAX ? nullptr : unit(up);
      if (type == vpiIndex && ref->type == vpiGenScope) return insts_[i].genvar.empty() ? nullptr : constant(insts_[i].genvarValue);
    }
    return failObj("VPI-REL", "vpi_handle: no relationship " + std::to_string(type) + " from a " + typeName(ref->type) + " in an analog run");
  }
  // The scopes in a scope: false for a relation that is not one of these.
  bool scopeIterate(int32_t type, uint32_t m, std::vector<Obj*>& out) {
    if (type != vpiInternalScope && type != vpiGenScope && type != vpiNamedBegin && type != vpiGenScopeArray && type != vpiModule) return false;
    for (uint32_t i = 0; i < insts_.size(); ++i) {
      if (insts_[i].parent == UINT32_MAX) continue;
      bool in = insts_[i].parent == m;
      if (type == vpiModule) in = isModule(i) && (in || (isModule(m) && moduleOf(insts_[i].parent) == m));   // a generate block is no instance: a module has those in its own (as in digital runs)
      else if (type == vpiGenScopeArray) in = in && !insts_[i].genvar.empty() && loopBlocks(i)[0] == i;
      else in = in && (type == vpiInternalScope || insts_[i].type == type);
      if (in) out.push_back(type == vpiGenScopeArray ? Vpi::get().make(type, i) : unit(i));
    }
    return true;
  }

  // ---- Host ----
  Obj* handle(int32_t type, Obj* ref) override {
    if (isSyn(ref)) return synHandle(type, ref);
    if (ref && ref->type == vpiAttribute) {
      if (type == vpiParent) return reinterpret_cast<Obj*>(ref->c);
      return failObj("VPI-REL", "vpi_handle: an attribute has no relationship " + std::to_string(type));
    }
    if (ref && ref->c == kPort) return portHandle(type, ref);
    if (ref && ref->type == vpiPortBit) {
      if (type == vpiParent) return Vpi::get().make(vpiPort, ref->a, ref->b, kPort);
      const int32_t bit = static_cast<int32_t>(ref->c & 0xffff'ffffu);
      Obj* o = portHandle(type, Vpi::get().make(vpiPort, ref->a, ref->b, kPort));
      if (!o || (o->type != vpiNet && o->type != vpiNode)) return o;   // the module; an expression that is no net
      const NetRef n = netRef(o);
      return whole(n) && bit < static_cast<int32_t>(locals_[n.local].bits.size()) ? netObj(o->type, n.local, bit) : o;
    }
    if (ref && (ref->c == kVar || isVarSel(ref))) return varHandle(type, ref);
    if (ref && ref->c == kPar) {
      const uint32_t inst = static_cast<uint32_t>(ref->b);
      if (type == vpiModule || type == vpiScope || type == vpiParent) return module(inst);
      if (type == vpiExpr) {   // the default the declaration gives it
        const uint32_t decl = paramDecl(inst, static_cast<uint32_t>(ref->a));
        return decl ? exprObj(ast().lhs(NodeId(decl)), inst) : nullptr;
      }
      return failObj("VPI-REL", "vpi_handle: a parameter has no relationship " + std::to_string(type) + " in an analog run (11.6.12)");
    }
    if (ref && isConst(ref)) return failObj("VPI-REL", "vpi_handle: a constant has no relationship " + std::to_string(type));
    if (isSystfObj(ref)) return systfHandle(type, ref);
    if (!ref) {
      if (type == vpiSysTfCall) return systfCurrentCall();
      return failObj("VPI-REL", "vpi_handle: no relationship " + std::to_string(type) + " from NULL");
    }
    switch (ref->type) {
      case vpiModule:
      case vpiGenScope:
      case vpiGenScopeArray:
      case vpiNamedBegin: return scopeHandle(type, ref);
      case vpiNet:
      case vpiNode: {
        const NetRef n = netRef(ref);
        if (type == vpiModule) return module(n.inst);
        if (type == vpiScope || (type == vpiParent && n.bit < 0)) return unit(n.inst);
        if (type == vpiParent) return netObj(ref->type, n.local);   // 11.6.5: a bit's vector
        if (type == vpiNode && ref->type == vpiNet) return n.local == kNone32 ? net(n.flat, vpiNode) : netObj(vpiNode, n.local, n.bit);   // 11.6.8
        if (type == vpiDiscipline) return n.flat == kNone32 ? nullptr : disciplineObj(disciplineOfNet(n.flat));
        if (type == vpiIndex && n.bit >= 0) return constant(bitIndex(locals_[n.local], n.bit));
        if ((type == vpiLeftRange || type == vpiRightRange) && whole(n)) return constant(type == vpiLeftRange ? locals_[n.local].left : locals_[n.local].right);
        if (type == vpiIndex || type == vpiLeftRange || type == vpiRightRange) return nullptr;   // a scalar has none
        break;
      }
      case vpiBranch: {
        const uint32_t i = static_cast<uint32_t>(ref->a - 1);
        const Branch& br = branches_[i];
        const BranchGroup* g = groupOf(ref);
        if (type == vpiModule || type == vpiScope) return type == vpiScope ? unit(br.inst) : module(br.inst);
        if (type == vpiPosNode || type == vpiNegNode) return terminal(ref, type == vpiPosNode);
        if (type == vpiPotential || type == vpiFlow) return Vpi::get().make(vpiQuantity, ref->a, type == vpiPotential ? 1 : 2, ref->c);
        if (type == vpiDiscipline) return branchDiscipline(i);
        if (Obj* r = nullptr; bitRelation(type, g, i, r)) return type == vpiParent ? (r ? branchGroup(static_cast<uint32_t>(r->a)) : unit(br.inst)) : r;
        break;
      }
      case vpiQuantity: {   // 11.6.7: its branch and nature; no module arrow
        const uint32_t i = static_cast<uint32_t>(ref->a - 1);
        if (type == vpiBranch) return Vpi::get().make(vpiBranch, ref->a, 0, ref->c);
        if (type == vpiNature) {
          Obj* d = branchDiscipline(i);
          return d ? natureObj(disciplineNature(static_cast<uint32_t>(d->a), ref->b == 2)) : nullptr;
        }
        if (Obj* r = nullptr; bitRelation(type, groupOf(ref), i, r)) {
          if (type != vpiParent) return r;
          if (!r) return Vpi::get().make(vpiBranch, ref->a);
          return Vpi::get().make(vpiQuantity, branchGroup(static_cast<uint32_t>(r->a))->a, ref->b, kLocal | r->a);
        }
        break;
      }
      default: break;
    }
    return failObj("VPI-REL", "vpi_handle: no relationship " + std::to_string(type) + " from a " + typeName(ref->type) + " in an analog run");
  }
  Obj* handleByIndex(Obj* obj, int32_t index) override {
    if (isSystfObj(obj)) return systfHandleByIndex(obj, index);
    if (obj->type == vpiNet || obj->type == vpiNode || (obj->c == kPort && obj->type == vpiPort)) {
      const bool port = obj->c == kPort;
      const NetRef n = port ? portNet(static_cast<uint32_t>(obj->a), static_cast<uint32_t>(obj->b)) : netRef(obj);
      if (whole(n))
        for (int32_t b = 0; b < static_cast<int32_t>(locals_[n.local].bits.size()); ++b)
          if (bitIndex(locals_[n.local], b) == index) return port ? Vpi::get().make(vpiPortBit, obj->a, obj->b, kPortBit | static_cast<uint32_t>(b)) : netObj(obj->type, n.local, b);
      return failObj("VPI-INDEX", "vpi_handle_by_index: the object has no bit " + std::to_string(index));
    }
    if (const BranchGroup* g = obj->type == vpiBranch || obj->type == vpiQuantity ? groupOf(obj) : nullptr) {
      for (size_t k = 0; k < g->members.size(); ++k)
        if (g->index[k] == index) return Vpi::get().make(obj->type, g->members[k] + 1, obj->b);
      return failObj("VPI-INDEX", "vpi_handle_by_index: the object has no element " + std::to_string(index));
    }
    if (obj->c == kVar) return varElement(obj, std::span<const int32_t>(&index, 1));
    if (obj->type == vpiGenScopeArray) {
      for (uint32_t i : loopBlocks(static_cast<uint32_t>(obj->a)))
        if (insts_[i].genvarValue == index) return unit(i);
      return failObj("VPI-INDEX", "vpi_handle_by_index: the generate loop has no block " + std::to_string(index));
    }
    return failObj("VPI-ARG", "vpi_handle_by_index: this object has no indexed members in an analog run");
  }
  Obj* handleByMultiIndex(Obj* obj, int32_t n, const int32_t* index) override {
    if (obj->c == kVar) return varElement(obj, std::span<const int32_t>(index, static_cast<size_t>(n)));
    if (n == 1) return handleByIndex(obj, index[0]);
    return failObj("VPI-INDEX", "vpi_handle_by_multi_index: the object has no members of " + std::to_string(n) + " indices");
  }
  Obj* handleMulti(int32_t type, Obj* a, Obj* b) override { return systfHandleMulti(type, a, b); }
  Obj* putValue(Obj* o, p_vpi_value v, p_vpi_time, int32_t) override {
    if (isSystfObj(o)) return systfPutValue(o, v);
    if (o->c == kVar || isVarSel(o)) return putVar(o, v);
    return failObj("VPI-VALUE", "vpi_put_value: this object takes no value in an analog run");
  }
  Obj* handleByName(const std::string& name, Obj* scope) override {
    std::string full = name;
    if (scope) {
      if (!isScope(scope)) return failObj("VPI-NAME", "vpi_handle_by_name: the object is not a scope");
      full = insts_[scope->a].path + "." + name;
    }
    for (uint32_t i = 0; i < insts_.size(); ++i)
      if (insts_[i].path == full) return unit(i);
    for (uint32_t i = 0; i < insts_.size(); ++i)
      if (!insts_[i].genvar.empty() && loopName(i) == full) return Vpi::get().make(vpiGenScopeArray, i);
    // The longest instance path that prefixes the name; the rest is a name inside it.
    uint32_t in = UINT32_MAX;
    for (uint32_t i = 0; i < insts_.size(); ++i)
      if (full.size() > insts_[i].path.size() && full.starts_with(insts_[i].path + ".") && (in == UINT32_MAX || insts_[i].path.size() > insts_[in].path.size())) in = i;
    if (in == UINT32_MAX) return failObj("VPI-NAME", "vpi_handle_by_name: no object is named `" + name + "`");
    std::string rest = full.substr(insts_[in].path.size() + 1);
    std::string flat = insts_[in].prefix + rest;
    if (isModule(in)) {   // a port of the module is named for itself, not for its net (11.6.4)
      std::vector<uint32_t> names = portNames(in);
      for (size_t k = 0; k < names.size(); ++k)
        if (tok(ast().mainToken(NodeId(names[k]))) == rest) return Vpi::get().make(vpiPort, in, k, kPort);
    }
    uint32_t local = 0;
    int32_t bit = -1;
    if (findLocal(in, rest, local, bit)) return netObj(vpiNet, local, bit);
    for (uint32_t i = 0; i < nets_.size(); ++i)
      if (nets_[i] == flat && home_[i].first == kNone32) return net(i);
    for (uint32_t i = 0; i < branches_.size(); ++i)
      if (branches_[i].inst == in && !branches_[i].name.empty() && branches_[i].name == rest) return branchObj(i);
    for (uint32_t g = 0; g < groups_.size(); ++g)
      if (groups_[g].inst == in && groups_[g].name == rest) return branchGroup(g);
    if (Obj* v = varByName(in, rest)) return v;
    if (Vpi::get().hasError()) return nullptr;   // an index outside the variable's range
    if (Obj* p = paramByName(in, rest)) return p;
    for (size_t i = 0; i < unknowns_.size(); ++i)   // a flow that is an unknown, by its printed name: `I(out)`
      if (unknowns_[i].kind == DeviceUnknown::Flow && unknowns_[i].name == flat) return Vpi::get().make(vpiBranch, flowBranch(i) + 1);
    return failObj("VPI-NAME", "vpi_handle_by_name: no object is named `" + name + "`");
  }
  bool iterate(int32_t type, Obj* ref, std::vector<Obj*>& out) override {
    if (ref && type == vpiAttribute) return attrIterate(ref, out);
    if (isSyn(ref)) return synIterate(type, ref, out);
    if (ref && (ref->type == vpiNet || ref->type == vpiNode)) return netIterate(type, ref, out);
    if (ref && (ref->type == vpiBranch || ref->type == vpiQuantity)) return branchIterate(type, ref, out);
    if (ref && ref->c == kPort) {
      const NetRef n = portNet(static_cast<uint32_t>(ref->a), static_cast<uint32_t>(ref->b));
      if (type != vpiBit || ref->type != vpiPort) return fail("VPI-REL", "vpi_iterate: a port has no relationship " + std::to_string(type) + " in an analog run");
      if (whole(n))
        for (uint32_t b = 0; b < locals_[n.local].bits.size(); ++b) out.push_back(Vpi::get().make(vpiPortBit, ref->a, ref->b, kPortBit | b));
      return true;
    }
    if (ref && ref->c == kVar) {
      if (type != vpiVarSelect) return fail("VPI-REL", "vpi_iterate: a variable has no relationship " + std::to_string(type) + " in an analog run");
      const HVar& v = c_.hir.modules[top_].vars[ref->a];
      for (uint32_t k = 0; v.isArray && k < v.count; ++k) out.push_back(Vpi::get().make(vpiVarSelect, ref->a, ref->b, kVarSel | k));
      return true;
    }
    if (ref && ref->type == vpiModule && (type == vpiPort || type == vpiIODecl)) {
      std::vector<uint32_t> names = portNames(static_cast<uint32_t>(ref->a));
      for (size_t k = 0; k < names.size(); ++k) out.push_back(Vpi::get().make(type, ref->a, k, kPort));
      return true;
    }
    if (ref && (isScope(ref) && !isBlock(static_cast<uint32_t>(ref->a))) && type == vpiProcess) {
      processes(static_cast<uint32_t>(ref->a), out);
      return true;
    }
    if (isSystfObj(ref)) return systfIterate(type, ref, out);
    if (!ref) {
      if (type == vpiModule) {
        for (uint32_t i = 0; i < insts_.size(); ++i)
          if (insts_[i].parent == UINT32_MAX) out.push_back(module(i));
        return true;
      }
      if (type == vpiUserSystf) {
        for (Systf& f : Vpi::get().systfs()) out.push_back(f.handle);
        return true;
      }
      if (type == vpiNature) {
        for (uint32_t d : natureDecls()) out.push_back(natureObj(d));
        return true;
      }
      if (type == vpiDiscipline) {
        buildNatures();
        for (uint32_t d : disciplines_) out.push_back(disciplineObj(d));
        return true;
      }
      return fail("VPI-REL", "vpi_iterate: no relationship " + std::to_string(type) + " from NULL");
    }
    if (ref->type == vpiGenScopeArray && type == vpiGenScope) {
      for (uint32_t i : loopBlocks(static_cast<uint32_t>(ref->a))) out.push_back(unit(i));
      return true;
    }
    if (isScope(ref)) {
      uint32_t m = static_cast<uint32_t>(ref->a);
      if (scopeIterate(type, m, out)) return true;
      if (type == vpiStmt && isBlock(m)) return blockStmts(moduleNode(m), m, out), true;
      if (type == vpiNet || type == vpiNode) {   // in declaration order
        for (uint32_t i = 0; i < locals_.size(); ++i)
          if (locals_[i].inst == m) out.push_back(netObj(type, i));
        return true;
      }
      if (type == vpiVariables) {
        const HModule& hm = c_.hir.modules[top_];
        for (uint32_t i = 0; i < hm.vars.size(); ++i)
          if (hm.vars[i].function == kNone32 && varInst(i) == m && c_.strings.str(hm.vars[i].name).find("$mx") == std::string_view::npos && declOf(m, varName(i), NodeKind::VarDecl)) out.push_back(varObj(m, i));
        return true;
      }
      if (type == vpiParameter) {
        out = paramsOf(m);
        return true;
      }
      if (type == vpiParamAssign) {
        for (const Override& o : overridesOf(m)) out.push_back(syn(vpiParamAssign, o.node, m));
        return true;
      }
      // Nothing of these kinds in an analog module; a mixed design's are the digital half's.
      if (type == vpiReg || type == vpiMemory || type == vpiNamedEvent || type == vpiContAssign || type == vpiPrimitive || type == vpiModPath || type == vpiTchk || type == vpiSpecParam) return true;
      if (type == vpiBranch) {   // 11.6.6: the declared branches in declaration order, then the unnamed ones
        std::vector<bool> done(branches_.size(), false);
        for (uint32_t u : itemsOf(m)) {
          if (kindOf(u) != NodeKind::BranchDecl) continue;
          std::string_view name = tok(ast().mainToken(NodeId(u)));
          for (uint32_t i = 0; i < branches_.size(); ++i) {
            if (done[i] || branches_[i].inst != m || branches_[i].name.empty()) continue;
            const bool element = branches_[i].group != kNone32;
            if ((element ? groups_[branches_[i].group].name : branches_[i].name) != name) continue;
            if (element) for (uint32_t k : groups_[branches_[i].group].members) done[k] = true;
            done[i] = true;
            out.push_back(element ? branchGroup(branches_[i].group) : branchObj(i));
          }
        }
        for (uint32_t i = 0; i < branches_.size(); ++i)
          if (!done[i] && !branches_[i].probe && branches_[i].inst == m) out.push_back(branchObj(i));
        return true;
      }
    }
    return fail("VPI-REL", "vpi_iterate: no relationship " + std::to_string(type) + " from a " + typeName(ref->type) + " in an analog run");
  }
  int32_t get(int32_t prop, Obj* o) override {
    if (isSyn(o)) return synGet(prop, o);
    if (o->type == vpiAttribute && prop == vpiDefAttribute) return static_cast<int32_t>(o->b & 1);
    if (o->c == kPort || (o->type == vpiPortBit && (o->c & kHigh) == kPortBit)) return portGet(prop, o);
    if (o->c == kVar || isVarSel(o)) return varGet(prop, o);
    if (o->c == kPar) {
      const HParam& p = c_.hir.modules[top_].params[o->a];
      const uint32_t inst = static_cast<uint32_t>(o->b);
      if (prop == vpiConstType) return p.type == Type::Real ? vpiRealConst : p.type == Type::String ? vpiStringConst : vpiDecConst;
      if (prop == vpiLocalParam) return localParam(inst, static_cast<uint32_t>(o->a));
      if (prop == vpiLineNo) return nodeLine(paramDecl(inst, static_cast<uint32_t>(o->a)));
      if (prop == vpiSize) return p.type == Type::Real ? 64 : p.type == Type::String ? static_cast<int32_t>(8 * c_.strings.str(p.value.s).size()) : 32;
      if (prop == vpiSigned) return p.type != Type::String;
    }
    if (isConst(o)) {
      if (prop == vpiConstType) return vpiDecConst;
      if (prop == vpiSize) return 32;
    }
    if (isSystfObj(o)) return systfGet(prop, o);
    if ((isScope(o) || o->type == vpiGenScopeArray) && o->type != vpiModule) {
      const Inst& in = insts_[o->a];
      if (prop == vpiLineNo) return nodeLine(in.node);
      if (prop == vpiProtected) return 0;
      if (o->type == vpiGenScope && prop == vpiArray) return !in.genvar.empty();
      if (o->type == vpiGenScope && prop == vpiImplicitDecl) return in.unnamed;
      if (o->type == vpiGenScopeArray && prop == vpiSize) return static_cast<int32_t>(loopBlocks(static_cast<uint32_t>(o->a)).size());
    }
    if (o->type == vpiModule && prop == vpiTopModule) return insts_[o->a].parent == UINT32_MAX;
    if (o->type == vpiModule && prop == vpiLineNo) return static_cast<int32_t>(insts_[o->a].line);
    if (o->type == vpiModule) {
      const uint32_t inst = static_cast<uint32_t>(o->a), node = moduleNode(inst), at = node ? ast().firstToken(NodeId(node)) : 0;
      switch (prop) {
        case vpiDefLineNo: return nodeLine(node);
        case vpiProtected: return 0;
        case vpiTimeUnit:
        case vpiTimePrecision: return timescaleAt(at, prop == vpiTimePrecision);
        case vpiDefNetType: return toks().defaultNettype(at) == TokenKind::KwWire ? vpiWire : vpiUndefined;
        case vpiDefDelayMode: return vpiDelayModeNone;
        case vpiCellInstance: {
          bool cell = false;
          for (const TokenStream::Mark& mk : toks().marks) {
            if (mk.token > at) break;
            if (mk.kind == TokenStream::Mark::Celldefine) cell = true;
            if (mk.kind == TokenStream::Mark::EndCelldefine || mk.kind == TokenStream::Mark::Resetall) cell = false;
          }
          return cell;
        }
        case vpiUnconnDrive: {
          int32_t drive = vpiHighZ;
          for (const TokenStream::Mark& mk : toks().marks) {
            if (mk.token > at) break;
            if (mk.kind == TokenStream::Mark::UnconnectedDrive) drive = static_cast<TokenKind>(mk.a) == TokenKind::KwPull0 ? vpiPull0 : vpiPull1;
            if (mk.kind == TokenStream::Mark::NoUnconnectedDrive || mk.kind == TokenStream::Mark::Resetall) drive = vpiHighZ;
          }
          return drive;
        }
        default: break;
      }
    }
    if (o->type == vpiNet || o->type == vpiNode) {
      const NetRef n = netRef(o);
      switch (prop) {
        case vpiSize: return whole(n) ? static_cast<int32_t>(locals_[n.local].bits.size()) : 1;
        case vpiScalar: return !whole(n);
        case vpiVector: return whole(n);
        case vpiImplicitDecl: return n.local != kNone32 && locals_[n.local].implicit;
        case vpiLineNo: return n.local == kNone32 || locals_[n.local].implicit ? 0 : static_cast<int32_t>(locals_[n.local].line);   // 11.6.8 NOTE 5
        case vpiDomain:
          if (o->type == vpiNet) return vpiContinuous;
          break;
        default: break;
      }
    }
    if (o->type == vpiBranch || o->type == vpiQuantity) {
      const BranchGroup* g = groupOf(o);
      const uint32_t i = static_cast<uint32_t>(o->a - 1);
      auto contributed = [&](bool target) {
        for (uint32_t k : g ? g->members : std::vector<uint32_t>{i})
          for (const Site& at : contribsOf(k, o->b))
            if (!target || indirect(at.node)) return true;
        return false;
      };
      switch (prop) {
        case vpiSize: return g ? static_cast<int32_t>(g->members.size()) : 1;
        case vpiScalar: return !g;
        case vpiVector: return g != nullptr;
        case vpiLineNo:
          if (o->type == vpiBranch) return nodeLine(branchNode(i));
          break;
        case vpiImplicitDecl:   // 5.4.2: a quantity of a branch no declaration names
          if (o->type == vpiQuantity) return branches_[i].name.empty();
          break;
        case vpiSource:
        case vpiEquationTarget:
          if (o->type == vpiQuantity) return contributed(prop == vpiEquationTarget);
          break;
        default: break;
      }
    }
    fail("VPI-PROP", "vpi_get: no property " + std::to_string(prop) + " of a " + typeName(o->type) + " in an analog run");
    return vpiUndefined;
  }
  bool getStr(int32_t prop, Obj* o, std::string& out) override {
    if (isSyn(o)) return synGetStr(prop, o, out);
    if (o->type == vpiAttribute && prop == vpiName) return out = std::string(tok(ast().mainToken(NodeId(static_cast<uint32_t>(o->a))))), true;
    if (prop == vpiFile)
      if (uint32_t n = placeOf(o)) return out = nodeFile(n), true;
    if (o->c == kPort && (prop == vpiName || prop == vpiFullName)) {
      std::vector<uint32_t> names = portNames(static_cast<uint32_t>(o->a));
      std::string name = o->b < names.size() ? std::string(tok(ast().mainToken(NodeId(names[o->b])))) : "";
      out = prop == vpiName ? name : insts_[o->a].path + "." + name;
      return true;
    }
    if (o->type == vpiPortBit) return fail("VPI-PROP", "vpi_get_str: a port bit has no name (11.6.4 NOTE 4)");
    if ((o->c == kVar || isVarSel(o)) && (prop == vpiName || prop == vpiFullName)) {
      std::string name = varName(static_cast<uint32_t>(o->a));
      if (isVarSel(o)) for (int64_t k : varIndex(o)) name += "[" + std::to_string(k) + "]";
      out = prop == vpiName ? name : insts_[o->b].path + "." + name;
      return true;
    }
    if (o->c == kPar && (prop == vpiName || prop == vpiFullName)) {
      std::string name = localName(static_cast<uint32_t>(o->b), c_.strings.str(c_.hir.modules[top_].params[o->a].name));
      out = prop == vpiName ? name : insts_[o->b].path + "." + name;
      return true;
    }
    if (isConst(o) && prop == vpiDecompile) return out = std::to_string(static_cast<int64_t>(o->a)), true;
    if (isSystfObj(o)) return systfGetStr(prop, o, out);
    std::string name, full;
    switch (o->type) {
      case vpiModule: {
        const Inst& in = insts_[o->a];
        if (prop == vpiDefName) return out = in.module, true;
        if (prop == vpiFile) return out = in.file, true;
        if (prop == vpiDefFile) return out = nodeFile(moduleNode(static_cast<uint32_t>(o->a))), true;
        full = in.path;
        name = full.substr(full.rfind('.') == std::string::npos ? 0 : full.rfind('.') + 1);
        break;
      }
      case vpiGenScope:
      case vpiGenScopeArray:
      case vpiNamedBegin:
        if (prop == vpiFile) return out = nodeFile(insts_[o->a].node), true;
        full = o->type == vpiGenScopeArray ? loopName(static_cast<uint32_t>(o->a)) : insts_[o->a].path;
        name = lastName(full);
        break;
      case vpiNet:
      case vpiNode: {
        const NetRef n = netRef(o);
        if (prop == vpiFile && n.local != kNone32) return out = c_.sm.path(FileId(locals_[n.local].file)), true;
        name = n.local == kNone32 ? localName(n.inst, nets_[n.flat]) : locals_[n.local].name;
        if (n.bit >= 0) name += "[" + std::to_string(bitIndex(locals_[n.local], n.bit)) + "]";
        full = insts_[n.inst].path + "." + name;
        break;
      }
      case vpiBranch: {
        const Branch& br = branches_[o->a - 1];
        const BranchGroup* g = groupOf(o);
        name = g ? g->name : br.name;
        full = insts_[br.inst].path + "." + name;
        break;
      }
      case vpiQuantity:
        return fail("VPI-PROP", "vpi_get_str: a quantity has no name (11.6.7)");
      default: return fail("VPI-PROP", "vpi_get_str: no string property here");
    }
    if (prop == vpiName) return out = name, true;
    if (prop == vpiFullName) return out = full, true;
    return fail("VPI-PROP", "vpi_get_str: no string property " + std::to_string(prop) + " of a " + typeName(o->type));
  }
  double getReal(int32_t prop, Obj* o) override {
    if (o) {
      fail("VPI-PROP", "vpi_get_real: the analysis properties are asked of NULL (12.18)");
      return vpiUndefined;
    }
    if (building_ || !times_) {
      fail("VPI-PROP", "vpi_get_real: no analysis is running yet (12.18)");
      return vpiUndefined;
    }
    const std::vector<double>& t = *times_;
    switch (prop) {
      case vpiStartTime: return t.empty() ? 0.0 : t.front();
      case vpiEndTime: return t.empty() ? 0.0 : t.back();
      case vpiTransientMaxStep: {
        double m = 0.0;
        for (size_t i = 1; i < t.size(); ++i) m = std::max(m, t[i] - t[i - 1]);
        // The grid is start + k * step: the difference of two points carries their rounding.
        char buf[40];
        std::snprintf(buf, sizeof buf, "%.14g", m);
        return std::strtod(buf, nullptr);
      }
      case vpiStartFrequency:
      case vpiEndFrequency:
        if ((analysis_ == AnalysisKind::Ac || analysis_ == AnalysisKind::AcOp) && lastFreq_ >= 0) return prop == vpiStartFrequency ? firstFreq_ : lastFreq_;
        fail("VPI-PROP", "vpi_get_real: vpiStartFrequency and vpiEndFrequency are properties of a small-signal analysis (12.18)");
        return vpiUndefined;
      default:
        fail("VPI-PROP", "vpi_get_real: no real property " + std::to_string(prop));
        return vpiUndefined;
    }
  }
  void getAnalogValue(Obj* o, p_vpi_analog_value v) override {
    if (o->type != vpiQuantity) {
      fail("VPI-VALUE", std::string("vpi_get_analog_value: a ") + typeName(o->type) + " is no quantity: read the potential or flow of a branch (12.10)");
      return;
    }
    double value, imag = 0.0;
    if (!valueOf(o, value)) return;
    if (!imag_.empty() && !valueOf(o, imag, true)) return;
    Vpi& vp = Vpi::get();
    switch (v->format) {
      case vpiRealVal:
        v->real.real = value;
        v->imaginary.real = imag;
        return;
      case vpiExpStrVal:
        v->real.str = vp.analogBuf(number("%e", value), 0);
        v->imaginary.str = vp.analogBuf(number("%e", imag), 1);
        return;
      case vpiDecStrVal:
      case vpiStringVal:   // Table 12-2: "%g", and the format reads back as vpiDecStrVal
        v->format = vpiDecStrVal;
        v->real.str = vp.analogBuf(number("%g", value), 0);
        v->imaginary.str = vp.analogBuf(number("%g", imag), 1);
        return;
      default:
        fail("VPI-FORMAT", "vpi_get_analog_value: the format is vpiRealVal, vpiExpStrVal, vpiDecStrVal or vpiStringVal");
    }
  }
  void getValue(Obj* o, p_vpi_value v) override {
    if (isSyn(o)) return synGetValue(o, v);
    if (o->type == vpiAttribute) return attrValue(o, v);
    if (isSystfObj(o)) return systfGetValue(o, v);
    if (o->c == kVar || isVarSel(o)) return varValue(o, v);
    if (o->c == kPar) return paramValue(o, v);
    if (isConst(o)) return putNumber(v, static_cast<double>(static_cast<int64_t>(o->a)), true);
    double value;
    if (!valueOf(o, value)) return;
    if (v->format == vpiRealVal || v->format == vpiObjTypeVal) {
      v->format = vpiRealVal;
      v->value.real = value;
      return;
    }
    fail("VPI-FORMAT", "vpi_get_value: an analog quantity reads as vpiRealVal (or with vpi_get_analog_value)");
  }
  void getTime(Obj*, p_vpi_time t) override {
    t->real = time_;
    t->high = t->low = 0;
  }
  double analogTime() override { return isDc() ? 0.0 : time_; }
  double analogDelta() override { return isDc() ? 0.0 : dt_; }
  double analogFreq() override { return freq_; }
  bool addCallback(Callback& cb) override {
    switch (cb.data.reason) {
      case acbInitialStep:
      case acbFinalStep:
      case acbAcceptedPoint:
      case acbConvergenceTest:
        return true;   // found by reason when a point is solved or accepted
      case acbAbsTime:
      case acbElapsedTime: {
        if (!cb.hasTime) return fail("VPI-TIME", "vpi_register_cb: acbAbsTime and acbElapsedTime need a time");
        if (cb.time.type == vpiSimTime)
          return fail("VPI-TIME", "vpi_register_cb: an analog time callback takes a time in seconds (vpiScaledRealTime or vpiAnalogTime), not a tick count (12.31.3)");
        if (!std::isfinite(cb.time.real) || (cb.data.reason == acbElapsedTime && cb.time.real < 0))
          return fail("VPI-TIME", "vpi_register_cb: the time of an analog time callback is a finite number of seconds (12.31.3)");
        // From the final step of an analysis another one follows: the time is the next one's.
        if (inFinal_ && run_ < analyses_) {
          next_.emplace_back(cb.time.real, cb.id);
          return true;
        }
        double at = cb.time.real + (cb.data.reason == acbElapsedTime ? time_ : 0.0);
        if (at < time_) return fail("VPI-TIME", "vpi_register_cb: acbAbsTime for a time that has passed");
        timed_.emplace_back(at, cb.id);
        force(at);
        return true;
      }
      default:
        return fail("VPI-REASON", "vpi_register_cb: reason " + std::to_string(cb.data.reason) + " is not supported in an analog run yet");
    }
  }
  int32_t control(int32_t op, va_list) override {
    if (op == vpiFinish || op == vpiStop) {
      stop_ = true;
      return 1;
    }
    if (op == vpiRejectTransientStep || op == vpiTransientFailConverge) {
      if (!inConvergence_) {
        fail("VPI-CONTROL", std::string("vpi_sim_control: ") + (op == vpiRejectTransientStep ? "vpiRejectTransientStep" : "vpiTransientFailConverge") +
                                " acts on a solution awaiting acceptance: call it from acbConvergenceTest (12.36)");
        return 0;
      }
      verdict_ = op == vpiRejectTransientStep ? 1 : 2;
      return 1;
    }
    fail("VPI-CONTROL", "vpi_control: operation " + std::to_string(op) + " is not supported in an analog run");
    return 0;
  }
  bool compare(Obj* a, Obj* b) override { return a->type == b->type && a->a == b->a && a->b == b->b && a->c == b->c; }

 private:
  struct Inst {
    std::string path, module, prefix, file;   // prefix: what the flat names of its own nets start with ("" for the top)
    uint32_t parent = UINT32_MAX, line = 0;
    int32_t type = vpiModule;       // or vpiGenScope, vpiNamedBegin; of a block, `module` is empty and `parent` the scope it is in
    uint32_t node = 0;              // its declaration (moduleNode)
    std::string genvar;             // a block of a generate loop: ... and its value
    int64_t genvarValue = 0;
    bool unnamed = false;
  };
  // A net of an instance (11.6.5, 11.6.8) as its module declares it: `bits` are its flat nets.
  struct Local {
    uint32_t inst = 0;
    std::string name;
    std::vector<uint32_t> bits;
    int64_t left = 0, right = 0;
    bool vector = false, implicit = false;
    uint32_t file = 0, line = 0;
  };
  // What a net or node handle means. A scalar net with the flat net's own name:
  // (a = flat + 1); else b = local + 1, c = kLocal | bit + 1 (kLocal: the whole vector, or a
  // scalar whose flat net has another name).
  static constexpr uint64_t kLocal = 0x4c6f'0000'0000'0000, kPortBit = 0x5062'0000'0000'0000;
  struct NetRef {
    uint32_t flat = kNone32, local = kNone32, inst = 0;
    int32_t bit = -1;
  };
  NetRef netRef(const Obj* o) const {
    NetRef r;
    r.flat = o->a ? static_cast<uint32_t>(o->a - 1) : kNone32;
    if (o->b) {
      r.local = static_cast<uint32_t>(o->b - 1);
      r.bit = static_cast<int32_t>(o->c & 0xffff'ffffu) - 1;
    } else {
      r.local = home_[r.flat].first;
    }
    r.inst = r.local == kNone32 ? ownerOf(nets_[r.flat]) : locals_[r.local].inst;
    return r;
  }
  bool whole(const NetRef& n) const { return n.local != kNone32 && locals_[n.local].vector && n.bit < 0; }
  Obj* netObj(int32_t type, uint32_t local, int32_t bit = -1) {
    const Local& l = locals_[local];
    const uint32_t flat = l.bits.empty() ? kNone32 : l.bits[bit < 0 ? 0 : static_cast<uint32_t>(bit)];
    if (!l.vector && flat != kNone32 && home_[flat].first == local) return Vpi::get().make(type, flat + 1);
    return Vpi::get().make(type, flat == kNone32 ? 0 : flat + 1, local + 1, kLocal | static_cast<uint32_t>(bit + 1));
  }
  static int64_t bitIndex(const Local& l, int32_t bit) { return l.left >= l.right ? l.left - bit : l.left + bit; }
  // A net a name means in a scope: its own, or one of the scopes around it in the module.
  bool visibleLocal(uint32_t inst, const std::string& name, uint32_t& local, int32_t& bit) const {
    for (uint32_t u = inst;; u = insts_[u].parent) {
      if (findLocal(u, name, local, bit)) return true;
      if (isModule(u)) return false;
    }
  }
  // `a` or `a[1]` declared in a scope.
  bool findLocal(uint32_t inst, const std::string& name, uint32_t& local, int32_t& bit) const {
    bit = -1;
    for (uint32_t i = 0; i < locals_.size(); ++i)
      if (locals_[i].inst == inst && locals_[i].name == name) return local = i, true;
    if (name.empty() || name.back() != ']') return false;
    const size_t at = name.rfind('[');
    for (uint32_t i = 0; i < locals_.size(); ++i) {
      if (locals_[i].inst != inst || !locals_[i].vector || name.compare(0, at, locals_[i].name) != 0) continue;
      const long index = std::strtol(name.c_str() + at + 1, nullptr, 10);
      for (int32_t b = 0; b < static_cast<int32_t>(locals_[i].bits.size()); ++b)
        if (bitIndex(locals_[i], b) == index) return local = i, bit = b, true;
    }
    return false;
  }
  // The net of an instance that stands for a flat net there (kNone32: none does).
  Obj* localNode(uint32_t inst, uint32_t flat) {
    for (uint32_t i = 0; i < locals_.size(); ++i)
      if (locals_[i].inst == inst)
        for (uint32_t b = 0; b < locals_[i].bits.size(); ++b)
          if (locals_[i].bits[b] == flat) return netObj(vpiNode, i, locals_[i].vector ? static_cast<int32_t>(b) : -1);
    return net(flat, vpiNode);
  }
  std::string localName(uint32_t inst, std::string_view flat) const {
    return std::string(flat.starts_with(insts_[inst].prefix) ? flat.substr(insts_[inst].prefix.size()) : flat);
  }
  int32_t nodeLine(uint32_t n) const { return n ? static_cast<int32_t>(c_.sm.lineCol(c_.sm.spelling(toks().loc(ast().firstToken(NodeId(n))))).line) : 0; }
  std::string nodeFile(uint32_t n) const { return n ? std::string(c_.sm.path(c_.sm.fileOf(c_.sm.spelling(toks().loc(ast().firstToken(NodeId(n))))))) : std::string(); }
  int32_t timescaleAt(uint32_t at, bool precision) const {   // the `timescale in force: 1 s without one (Verilog-AMS 10.3)
    int32_t r = 0;
    for (const TokenStream::Mark& mk : toks().marks) {
      if (mk.token > at) break;
      if (mk.kind == TokenStream::Mark::Resetall) r = 0;
      if (mk.kind == TokenStream::Mark::Timescale) r = precision ? mk.b : mk.a;
    }
    return r;
  }
  // The syntax node whose place is the object's (vpiFile).
  uint32_t placeOf(Obj* o) {
    if (o->c == kPort) {
      std::vector<uint32_t> names = portNames(static_cast<uint32_t>(o->a));
      return o->b < names.size() ? names[o->b] : 0;
    }
    if (o->c == kVar || isVarSel(o)) return varDecl(o);
    if (o->c == kPar) return paramDecl(static_cast<uint32_t>(o->b), static_cast<uint32_t>(o->a));
    if (o->type == vpiBranch) return branchNode(static_cast<uint32_t>(o->a - 1));
    return 0;
  }
  uint32_t varDecl(Obj* o) {
    const uint32_t inst = static_cast<uint32_t>(o->b);
    return declOf(inst, varName(static_cast<uint32_t>(o->a)), NodeKind::VarDecl);
  }

  // ---- ports (11.6.4) ----
  NetRef portNet(uint32_t inst, uint32_t k) {   // the net of the module the port is
    std::vector<uint32_t> names = portNames(inst);
    NetRef r;
    r.inst = inst;
    if (k < names.size() && findLocal(inst, std::string(tok(ast().mainToken(NodeId(names[k])))), r.local, r.bit)) r.flat = locals_[r.local].bits.empty() ? kNone32 : locals_[r.local].bits[0];
    return r;
  }
  Obj* portHandle(int32_t type, Obj* ref) {
    const uint32_t inst = static_cast<uint32_t>(ref->a), k = static_cast<uint32_t>(ref->b);
    const NetRef n = portNet(inst, k);
    switch (type) {
      case vpiModule:
      case vpiParent:
      case vpiScope: return module(inst);
      case vpiNode: return n.local == kNone32 ? nullptr : netObj(vpiNode, n.local);
      case vpiLowConn: return n.local == kNone32 ? nullptr : netObj(vpiNet, n.local);
      case vpiHighConn: {   // none: a top module's port, or one left open
        bool byName = false;
        const uint32_t expr = connection(inst, k, byName);
        return expr ? netExpr(expr, insts_[inst].parent) : nullptr;
      }
      case vpiExpr:
        if (ref->type == vpiIODecl) return n.local == kNone32 ? nullptr : netObj(vpiNet, n.local);
        break;
      case vpiLeftRange:
      case vpiRightRange:
        if (ref->type != vpiIODecl) break;
        return whole(n) ? constant(type == vpiLeftRange ? locals_[n.local].left : locals_[n.local].right) : nullptr;
      default: break;
    }
    return failObj("VPI-REL", "vpi_handle: a port has no relationship " + std::to_string(type) + " in an analog run");
  }
  int32_t portDirection(uint32_t inst, uint32_t k) {
    std::vector<uint32_t> names = portNames(inst);
    if (k >= names.size()) return vpiNoDirection;
    const std::string_view name = tok(ast().mainToken(NodeId(names[k])));
    int32_t found = vpiNoDirection;
    std::function<void(NodeId)> walk = [&](NodeId n) {
      if (ast().kind(n) == NodeKind::PortDecl) {
        for (uint32_t id : ast().list(n))
          if ((kindOf(id) == NodeKind::Ident || kindOf(id) == NodeKind::Declarator) && tok(ast().mainToken(NodeId(id))) == name) {
            const TokenKind d = toks().kind(ast().mainToken(n));
            found = d == TokenKind::KwInput ? vpiInput : d == TokenKind::KwOutput ? vpiOutput : vpiInout;
          }
      } else if (ast().kind(n) == NodeKind::Attributed || ast().kind(n) == NodeKind::PortList || n.v == moduleNode(inst)) {
        ast().forEachChild(n, walk);
      }
    };
    walk(NodeId(moduleNode(inst)));
    return found;
  }
  int32_t portGet(int32_t prop, Obj* o) {
    const uint32_t inst = static_cast<uint32_t>(o->a), k = static_cast<uint32_t>(o->b);
    const bool port = o->type == vpiPort;
    const NetRef n = portNet(inst, k);
    const bool vector = o->type != vpiPortBit && whole(n);
    switch (prop) {
      case vpiPortIndex:
        if (port) return static_cast<int32_t>(k);
        break;
      case vpiDirection: return portDirection(inst, k);
      case vpiScalar: return !vector;
      case vpiVector: return vector;
      case vpiSize: return vector ? static_cast<int32_t>(locals_[n.local].bits.size()) : 1;
      case vpiLineNo: return nodeLine(placeOf(o->type == vpiPortBit ? Vpi::get().make(vpiPort, o->a, o->b, kPort) : o));
      case vpiConnByName:
        if (bool byName = false; port) return connection(inst, k, byName), byName;
        break;
      case vpiExplicitName:   // `.name(net)` in the module's header
        if (port) {
          std::vector<uint32_t> names = portNames(inst);
          const uint32_t t = ast().mainToken(NodeId(names[k]));
          return t > 0 && toks().kind(t - 1) == TokenKind::Dot;
        }
        break;
      default: break;
    }
    fail("VPI-PROP", "vpi_get: no property " + std::to_string(prop) + " of a " + typeName(o->type) + " in an analog run");
    return vpiUndefined;
  }

  // ---- variables (11.6.10) ----
  Obj* varHandle(int32_t type, Obj* ref) {
    const std::vector<HDim> dims = varDims(c_.hir.modules[top_].vars[ref->a]);
    const uint32_t inst = static_cast<uint32_t>(ref->b);
    if (isVarSel(ref)) {
      if (type == vpiParent) return varObj(inst, static_cast<uint32_t>(ref->a));
      if (type == vpiIndex && dims.size() == 1) return constant(varIndex(ref)[0]);
    } else if (type == vpiParent) {
      return unit(inst);
    } else if ((type == vpiLeftRange || type == vpiRightRange) && dims.size() <= 1) {
      return dims.empty() ? nullptr : constant(type == vpiLeftRange ? dims[0].left : dims[0].right);
    }
    if (type == vpiModule || type == vpiScope) return type == vpiScope ? unit(inst) : module(inst);
    return failObj("VPI-REL", "vpi_handle: a variable has no relationship " + std::to_string(type) + " in an analog run");
  }
  int32_t varGet(int32_t prop, Obj* o) {
    const HVar& v = c_.hir.modules[top_].vars[o->a];
    const bool array = v.isArray && !isVarSel(o);
    switch (prop) {
      case vpiSize:   // of an array its number of elements
        if (array) return static_cast<int32_t>(v.count);
        if (v.type == Type::String) {
          uint32_t cell = 0;
          if (!varCell(o, "vpi_get", cell)) return vpiUndefined;
          return static_cast<int32_t>(8 * device_->machine().stringValue(device_->machine().acceptedMemory()[cell]).size());
        }
        return v.type == Type::Integer ? 32 : 64;
      case vpiArray: return array;
      case vpiLineNo: return nodeLine(varDecl(o));
      case vpiDomain: return vpiContinuous;
      case vpiSigned: return v.type != Type::String;
      default: break;
    }
    fail("VPI-PROP", "vpi_get: no property " + std::to_string(prop) + " of a variable in an analog run");
    return vpiUndefined;
  }

  // ---- nets and nodes: what they reach ----
  bool netIterate(int32_t type, Obj* ref, std::vector<Obj*>& out) {
    const NetRef n = netRef(ref);
    if (type == vpiBit) {
      if (whole(n)) for (uint32_t b = 0; b < locals_[n.local].bits.size(); ++b) out.push_back(netObj(ref->type, n.local, static_cast<int32_t>(b)));
      return true;
    }
    auto isMine = [&](uint32_t flat) {   // the flat net is (a bit of) this one
      if (flat == kNone32) return false;
      if (!whole(n)) return flat == n.flat;
      const std::vector<uint32_t>& bits = locals_[n.local].bits;
      return std::find(bits.begin(), bits.end(), flat) != bits.end();
    };
    if (ref->type == vpiNode && type == vpiNet) {   // 11.6.5: the nets that meet in it, of every module
      if (whole(n)) return out.push_back(netObj(vpiNet, n.local)), true;
      for (uint32_t i = 0; i < locals_.size(); ++i)
        for (uint32_t b = 0; b < locals_[i].bits.size(); ++b)
          if (locals_[i].bits[b] == n.flat && n.flat != kNone32) out.push_back(netObj(vpiNet, i, locals_[i].vector ? static_cast<int32_t>(b) : -1));
      return true;
    }
    if (ref->type == vpiNode && type == vpiBranch) {
      for (uint32_t i = 0; i < branches_.size(); ++i)
        if (!branches_[i].probe && (isMine(branches_[i].pos) || isMine(branches_[i].neg))) out.push_back(branchObj(i));
      return true;
    }
    if (ref->type == vpiNet && (type == vpiPort || type == vpiPortInst)) {
      if (type == vpiPort) {   // the ports of its module it is the low connection of
        std::vector<uint32_t> names = portNames(n.inst);
        for (size_t k = 0; k < names.size() && n.local != kNone32; ++k)
          if (tok(ast().mainToken(NodeId(names[k]))) == locals_[n.local].name) out.push_back(Vpi::get().make(vpiPort, n.inst, k, kPort));
        return true;
      }
      for (uint32_t i = 0; i < insts_.size(); ++i) {   // the ports of instances it is the high connection of
        if (!isModule(i) || insts_[i].parent == UINT32_MAX || moduleOf(insts_[i].parent) != moduleOf(n.inst)) continue;
        for (size_t k = 0; k < portNames(i).size(); ++k) {
          bool byName = false;
          Obj* high = nullptr;
          if (const uint32_t e = connection(i, static_cast<uint32_t>(k), byName)) high = netExpr(e, insts_[i].parent);
          if (high && high->type == vpiNet && netRef(high).local == n.local && (n.bit < 0 || netRef(high).bit == n.bit)) out.push_back(Vpi::get().make(vpiPort, i, k, kPort));
        }
      }
      return true;
    }
    return fail("VPI-REL", "vpi_iterate: no relationship " + std::to_string(type) + " from a " + typeName(ref->type) + " in an analog run");
  }

  // ---- branches (11.6.6) ----
  struct BranchGroup {   // `branch (bus1, bus2) b;`: a branch per bit
    uint32_t inst = 0;
    std::string name;
    std::vector<uint32_t> members;   // indices into branches_
    std::vector<int64_t> index;
  };
  Obj* branchObj(uint32_t i) { return Vpi::get().make(vpiBranch, i + 1); }
  Obj* branchGroup(uint32_t g) { return Vpi::get().make(vpiBranch, groups_[g].members[0] + 1, 0, kLocal | g); }
  const BranchGroup* groupOf(const Obj* o) const { return (o->c & kHigh) == kLocal ? &groups_[o->c & 0xffff'ffffu] : nullptr; }
  // vpiParent, vpiIndex, vpiLeftRange, vpiRightRange of a vector of branches or its element:
  // false for another relation. For vpiParent `r->a` is the group's index, r null without one.
  bool bitRelation(int32_t type, const BranchGroup* g, uint32_t i, Obj*& r) {
    r = nullptr;
    const uint32_t group = branches_[i].group;
    if (type == vpiParent) {
      if (!g && group != kNone32) r = constant(group);
      return true;
    }
    if (type == vpiIndex) {
      if (!g && group != kNone32)
        for (size_t k = 0; k < groups_[group].members.size(); ++k)
          if (groups_[group].members[k] == i) r = constant(groups_[group].index[k]);
      return true;
    }
    if (type != vpiLeftRange && type != vpiRightRange) return false;
    if (g) r = constant(type == vpiLeftRange ? g->index.front() : g->index.back());
    return true;
  }
  Obj* terminal(Obj* ref, bool positive) {
    const BranchGroup* g = groupOf(ref);
    auto flatOf = [&](uint32_t i) {
      const Branch& br = branches_[i];
      const uint32_t own = positive ? br.ownPos : br.ownNeg, n = positive ? br.pos : br.neg;
      return own != kNone32 ? own : n != kNone32 ? n : groundNet_;
    };
    const uint32_t i = static_cast<uint32_t>(ref->a - 1), flat = flatOf(i), inst = branches_[i].inst;
    if (flat == kNone32) return nullptr;   // the reference node: no net is it
    if (g)   // a whole vector where the branches run along all of it
      for (uint32_t l = 0; l < locals_.size(); ++l) {
        if (locals_[l].inst != inst || !locals_[l].vector || locals_[l].bits.size() != g->members.size()) continue;
        bool all = true;
        for (size_t k = 0; k < g->members.size(); ++k) all = all && locals_[l].bits[k] == flatOf(g->members[k]);
        if (all) return netObj(vpiNode, l);
      }
    return localNode(inst, flat);
  }
  // The declaration of a branch, or the first contribution to an unnamed one.
  uint32_t branchNode(uint32_t i) {
    const Branch& br = branches_[i];
    if (!br.name.empty()) {
      const std::string_view name = br.group != kNone32 ? std::string_view(groups_[br.group].name) : std::string_view(br.name);
      for (uint32_t u : itemsOf(br.inst)) {
        if (kindOf(u) == NodeKind::BranchArray) u = ast().lhs(NodeId(u));
        if (kindOf(u) == NodeKind::BranchDecl && tok(ast().mainToken(NodeId(u))) == name) return u;
      }
      return 0;
    }
    const std::vector<Site> all = contribsOf(i, 0);
    return all.empty() ? 0 : all[0].node;
  }
  bool branchIterate(int32_t type, Obj* ref, std::vector<Obj*>& out) {
    const BranchGroup* g = groupOf(ref);
    const uint32_t i = static_cast<uint32_t>(ref->a - 1);
    if (type == vpiBit) {
      if (g) for (uint32_t k : g->members) out.push_back(Vpi::get().make(ref->type, k + 1, ref->b));
      return true;
    }
    if (type == vpiContrib) {   // 11.6.7, 11.6.20
      for (uint32_t k : g ? g->members : std::vector<uint32_t>{i})
        for (const Site& at : contribsOf(k, ref->b)) out.push_back(syn(vpiContrib, at.node, at.scope));
      return true;
    }
    return fail("VPI-REL", "vpi_iterate: no relationship " + std::to_string(type) + " from a " + typeName(ref->type) + " in an analog run");
  }

  struct Branch {
    std::string name;
    uint32_t pos = kNone32, neg = kNone32;   // flat nets; kNone32 = ground
    uint32_t ownPos = kNone32, ownNeg = kNone32;   // as declared: a `ground` net too
    uint32_t group = kNone32;                // the vector it is an element of
    bool probe = false;                      // unnamed, and only probed
    uint32_t inst = 0;
    uint32_t rawPos = kNone32, rawNeg = kNone32;   // as the flat module has them (an isolated branch: its own net)
    uint32_t flowUnknown = kNone32;          // the unknown that is its flow, if any
  };

  // The instances (hier::flatten's list, or the one module), the nets of the flat module
  // and the branches its contributions write, each given to the instance whose module
  // has the contribution in its source.
  void build() {
    const HModule& m = c_.hir.modules[top_];
    std::string top = std::string(c_.strings.str(m.name));
    if (c_.flatInstances.empty()) {
      Inst in;
      in.path = in.module = top;
      insts_.push_back(in);
    } else {
      // The flat module's own top-level instance first, then what else is in it: the instances
      // and generate blocks below it, and those of the other top-level modules it was joined with.
      uint32_t root = 0;
      for (uint32_t i = 0; i < c_.flatInstances.size(); ++i)
        if (c_.flatInstances[i].parent == UINT32_MAX && c_.flatInstances[i].module == top) root = i;
      scopeOf_.assign(c_.flatInstances.size(), UINT32_MAX);
      auto add = [&](uint32_t i) {
        const hier::FlatInstance& f = c_.flatInstances[i];
        Inst in;
        in.path = f.path;
        in.module = f.module;
        in.parent = f.parent == UINT32_MAX ? UINT32_MAX : scopeOf_[f.parent];
        in.line = f.line;
        in.file = c_.sm.path(FileId(f.file));
        in.node = c_.sourceAst ? f.node : 0;
        if (f.generate) in.type = vpiGenScope, in.genvar = f.genvar, in.genvarValue = f.genvarValue, in.unnamed = f.unnamed;
        scopeOf_[i] = static_cast<uint32_t>(insts_.size());
        insts_.push_back(in);
      };
      add(root);
      for (uint32_t i = 0; i < c_.flatInstances.size(); ++i) {
        const hier::FlatInstance& f = c_.flatInstances[i];
        if (i != root && f.inFlat && (f.parent == UINT32_MAX || scopeOf_[f.parent] != UINT32_MAX)) add(i);
      }
      const std::string rootPath = insts_[0].path + ".";
      for (Inst& in : insts_) in.prefix = in.path.starts_with(rootPath) ? in.path.substr(rootPath.size()) + "." : &in == insts_.data() ? "" : in.path + ".";
    }
    // The named blocks of the analog blocks: each a scope with declarations of its own.
    for (uint32_t u = 0, n = static_cast<uint32_t>(insts_.size()); u < n; ++u) {
      std::function<void(NodeId, uint32_t)> walk = [&](NodeId at, uint32_t scope) {
        if (ast().kind(at) == NodeKind::Block && !ast().list(at).empty() && kindOf(ast().list(at)[0]) == NodeKind::Label) {
          const std::string name(tok(ast().mainToken(NodeId(ast().list(at)[0]))));
          Inst in;
          in.type = vpiNamedBegin;
          in.path = insts_[scope].path + "." + name;
          in.prefix = insts_[scope].prefix + name + ".";
          in.parent = scope;
          in.node = at.v;
          scope = static_cast<uint32_t>(insts_.size());
          insts_.push_back(std::move(in));
        }
        ast().forEachChild(at, [&](NodeId c) { walk(c, scope); });
      };
      for (uint32_t item : itemsOf(u))
        if (kindOf(item) == NodeKind::AnalogBlock) walk(NodeId(item), u);
    }
    findBlockVars();
    for (const HNet& n : m.nets) {
      nets_.push_back(std::string(c_.strings.str(n.name)));
      if (n.ground && groundNet_ == kNone32) groundNet_ = static_cast<uint32_t>(nets_.size() - 1);
    }
    // hier::flatten gives an instance that shares a potential source's pair of nets a net
    // of its own, `<scope>.branch(...)`, tied by a 0 V source `V(net[, other]) <+ 0` to the
    // net it replaces (ground for the one-terminal form) (isolateBranches): to the VPI that
    // net is the other one, and the tie is no branch. Found by its shape, not its name's.
    alias_.resize(nets_.size());
    tie_.assign(m.stmts.size(), false);
    for (uint32_t i = 0; i < nets_.size(); ++i) alias_[i] = i;
    for (uint32_t st = 0; st < m.stmts.size(); ++st) {
      if (m.stmts.at<HModule::SKind>(st) != HStmtKind::Contribute) continue;
      HExprId target(m.stmts.at<HModule::SA>(st)), value(m.stmts.at<HModule::SB>(st));
      if (m.op(target) != HOp::Potential || m.branchOf(target) != kNone32 || !isZero(m, value)) continue;
      uint32_t p = m.a(target), q = m.b(target);
      if (p >= nets_.size() || nets_[p].find("branch(") == std::string::npos || nets_[p].back() != ')') continue;
      alias_[p] = q < nets_.size() ? q : (groundNet_ == kNone32 ? p : groundNet_);
      tie_[st] = true;
    }
    buildLocals(m);
    // The declared branches, then the unnamed ones of contributions, in statement order.
    hirBranch_.assign(m.branches.size(), kNone32);
    for (const HBranch& hb : m.branches) {
      if (hb.port) continue;
      const std::string flat(c_.strings.str(hb.name));
      Branch br;
      br.inst = ownerOf(flat);
      br.name = localName(br.inst, flat);
      br.ownPos = hb.pos.valid() ? hb.pos.v : kNone32, br.ownNeg = hb.neg.valid() ? hb.neg.v : kNone32;
      br.rawPos = ground(br.ownPos), br.rawNeg = ground(br.ownNeg);
      br.pos = node(br.ownPos), br.neg = node(br.ownNeg);
      branches_.push_back(br);
      hirBranch_[&hb - m.branches.data()] = static_cast<uint32_t>(branches_.size() - 1);
      const size_t at = br.name.empty() || br.name.back() != ']' ? std::string::npos : br.name.rfind('[');
      if (at == std::string::npos) continue;
      const std::string base = br.name.substr(0, at);
      if (groups_.empty() || groups_.back().inst != br.inst || groups_.back().name != base) groups_.push_back(BranchGroup{br.inst, base, {}, {}});
      groups_.back().members.push_back(static_cast<uint32_t>(branches_.size() - 1));
      groups_.back().index.push_back(std::strtol(br.name.c_str() + at + 1, nullptr, 10));
      branches_.back().group = static_cast<uint32_t>(groups_.size() - 1);
    }
    for (uint32_t s = 0; s < m.stmts.size(); ++s) {
      if (m.stmts.at<HModule::SKind>(s) != HStmtKind::Contribute || tie_[s]) continue;
      HExprId target(m.stmts.at<HModule::SA>(s));
      HOp op = m.op(target);
      if (m.branchOf(target) != kNone32) continue;   // declared
      if (op != HOp::Potential && op != HOp::Flow) continue;
      Branch br;
      br.ownPos = m.a(target), br.ownNeg = m.b(target);
      br.rawPos = ground(br.ownPos), br.rawNeg = ground(br.ownNeg);
      br.pos = node(br.ownPos), br.neg = node(br.ownNeg);
      br.inst = moduleOf(instanceOf(NodeId(m.stmts.at<HModule::SNode>(s))));
      bool dup = false;
      for (const Branch& b : branches_) dup = dup || (b.name.empty() && b.inst == br.inst && b.pos == br.pos && b.neg == br.neg);   // I(a,b) and I(b,a) are two branches
      if (!dup) branches_.push_back(br);
    }
    attributeContributions();
  }
  // The nets of every instance (hier::FlatInstance::nets), or those of the one module.
  void buildLocals(const HModule& m) {
    std::unordered_map<std::string_view, uint32_t> byName;
    for (uint32_t i = 0; i < nets_.size(); ++i) byName.emplace(nets_[i], i);
    home_.assign(nets_.size(), {kNone32, 0});
    auto add = [&](Local l) {
      const uint32_t id = static_cast<uint32_t>(locals_.size());
      for (uint32_t b = 0; b < l.bits.size(); ++b) {
        if (l.bits[b] == kNone32) continue;
        const std::string own = insts_[l.inst].prefix + l.name + (l.vector ? "[" + std::to_string(bitIndex(l, static_cast<int32_t>(b))) + "]" : "");
        if (nets_[l.bits[b]] == own) home_[l.bits[b]] = {id, b};
        l.bits[b] = alias_[l.bits[b]];
      }
      if (uint32_t d = declOf(l.inst, l.name, NodeKind::NetDecl)) l.line = static_cast<uint32_t>(nodeLine(d));
      locals_.push_back(std::move(l));
    };
    if (!c_.flatInstances.empty()) {
      for (uint32_t i = 0; i < insts_.size(); ++i)
        for (const hier::FlatInstance& f : c_.flatInstances) {
          if (f.path != insts_[i].path) continue;
          for (const hier::FlatInstance::Net& n : f.nets) {
            Local l{i, n.name, {}, n.left, n.right, n.vector, n.implicit, n.file, n.line};
            for (const std::string& b : n.bits) {
              auto it = byName.find(b);
              l.bits.push_back(it == byName.end() ? kNone32 : it->second);
            }
            add(std::move(l));
          }
        }
      return;
    }
    for (uint32_t i = 0; i < nets_.size(); ++i) {   // a vector `x` is the nets x[1], x[0]
      Local l;
      l.name = nets_[i];
      l.bits = {i};
      const size_t at = l.name.empty() || l.name.back() != ']' || l.name[0] == '\\' ? std::string::npos : l.name.rfind('[');
      if (at != std::string::npos) {
        const std::string base = l.name.substr(0, at + 1);
        l.vector = true;
        l.left = l.right = std::strtol(l.name.c_str() + at + 1, nullptr, 10);
        l.name.resize(at);
        while (i + 1 < nets_.size() && nets_[i + 1].starts_with(base)) {
          l.right = std::strtol(nets_[++i].c_str() + at + 1, nullptr, 10);
          l.bits.push_back(i);
        }
      }
      if (const NodeId n = m.nets[l.bits[0]].node; n.valid()) {
        const SourceLoc loc = c_.sm.spelling(c_.tokens.loc(c_.ast.firstToken(n)));
        l.file = c_.sm.fileOf(loc).v;
        l.line = c_.sm.lineCol(loc).line;
      }
      add(std::move(l));
    }
  }
  bool isZero(const HModule& m, HExprId e) const {
    while (m.op(e) == HOp::IntToReal) e = HExprId(m.a(e));
    if (m.op(e) == HOp::IntImm) return m.a(e) == 0;
    if (m.op(e) == HOp::Const) {
      ConstValue v = c_.pool.value(InternId(m.a(e)));
      return v.isNumeric() && v.asReal() == 0.0;
    }
    return false;
  }
  // A net as a node of a branch: kNone32 for ground (a `ground` net, as the machine has it).
  uint32_t ground(uint32_t n) const { return n == kNone32 || n >= nets_.size() || c_.hir.modules[top_].nets[n].ground ? kNone32 : n; }
  uint32_t node(uint32_t n) const {
    if (n == kNone32 || n >= nets_.size()) return kNone32;
    n = alias_[n];
    return c_.hir.modules[top_].nets[n].ground ? kNone32 : n;
  }
  // Which statement, instance and branch each contribution instruction of the flat module's
  // AMIR comes from.
  void attributeContributions() {
    if (top_ >= c_.amir.modules.size()) return;
    const HModule& m = c_.hir.modules[top_];
    const ir::Body& body = c_.amir.modules[top_].body;
    contribAt_.assign(body.insts.size(), {});
    std::multimap<uint32_t, uint32_t> named;   // a statement's node -> the declared branch it contributes to
    for (uint32_t st = 0; st < m.stmts.size(); ++st)
      if (m.stmts.at<HModule::SKind>(st) == HStmtKind::Contribute)
        if (uint32_t bi = m.branchOf(HExprId(m.stmts.at<HModule::SA>(st))); bi != kNone32 && !m.branches[bi].port) named.emplace(NodeId(m.stmts.at<HModule::SNode>(st)).v, bi);
    for (uint32_t i = 0; i < body.insts.size(); ++i) {
      AOp op = static_cast<AOp>(body.insts[i].op);
      if (op != AOp::ContribFlow && op != AOp::ContribPotential && op != AOp::ContribKeyed && op != AOp::ContribIndirect) continue;
      const uint32_t node = i < body.origin.size() ? body.origin[i] : 0;
      ContribAt& at = contribAt_[i];
      at.inst = instanceOf(NodeId(node));
      if (node) at.loc = c_.sm.spelling(c_.tokens.loc(c_.ast.firstToken(NodeId(node)))).raw;
      for (auto [it, end] = named.equal_range(node); it != end; ++it) at.named.push_back(it->second);
    }
  }
  // The scope (a module instance or generate block) a statement of the flat module comes from.
  uint32_t instanceOf(NodeId node) const {
    if (c_.flatOrigins.empty() || !node.v) return 0;
    const uint32_t at = c_.ast.firstToken(node);
    auto it = std::upper_bound(c_.flatOrigins.begin(), c_.flatOrigins.end(), at, [](uint32_t t, const auto& o) { return t < o.first; });
    if (it == c_.flatOrigins.begin()) return 0;
    const uint32_t i = std::prev(it)->second;
    return i < scopeOf_.size() && scopeOf_[i] != UINT32_MAX ? scopeOf_[i] : 0;
  }
  uint32_t flowBranch(size_t unknown) {
    for (uint32_t i = 0; i < branches_.size(); ++i)
      if (branches_[i].flowUnknown == unknown) return i;
    const DeviceUnknown& u = unknowns_[unknown];
    Branch br;
    br.name = u.name;
    br.flowUnknown = static_cast<uint32_t>(unknown);
    for (uint32_t i = 0; i < nets_.size(); ++i) {
      if (nets_[i] == u.pos) br.pos = br.rawPos = i;
      if (nets_[i] == u.neg) br.neg = br.rawNeg = i;
    }
    branches_.push_back(br);
    return static_cast<uint32_t>(branches_.size() - 1);
  }

  void readContributions() {
    contributions_.clear();
    if (device_)
      for (const MachineResult::Contribution& k : device_->lastResult().contributions)
      {
        ContribValue v{k.flow, k.pos, k.neg, k.value, 0.0, 0.0, 0, 0, {}};
        if (k.inst < contribAt_.size()) v.inst = contribAt_[k.inst].inst, v.loc = contribAt_[k.inst].loc, v.named = contribAt_[k.inst].named;
        if (!imag_.empty() && k.tangent.size() == 2 * (x_.size() + 1)) {   // Y X + the stimulus
          const size_t w = x_.size() + 1;
          v.re = k.tangent[w - 1], v.im = k.tangent[2 * w - 1];
          for (size_t u = 0; u < x_.size(); ++u) {
            v.re += k.tangent[u] * x_[u] - k.tangent[w + u] * imag_[u];
            v.im += k.tangent[u] * imag_[u] + k.tangent[w + u] * x_[u];
          }
        }
        contributions_.push_back(std::move(v));
      }
  }
  bool isDc() const { return analysis_ != AnalysisKind::Tran; }
  Obj* module(uint32_t i) { return Vpi::get().make(vpiModule, moduleOf(i)); }
  Obj* net(uint32_t n, int32_t type = vpiNet) {
    if (home_[n].first == kNone32) return Vpi::get().make(type, n + 1);
    return netObj(type, home_[n].first, locals_[home_[n].first].vector ? static_cast<int32_t>(home_[n].second) : -1);
  }
  // The flow of a branch: its unknown, else what the module contributed to it at the
  // accepted point (the flat module's contributions, as the machine traced them).
  double flow(uint32_t index, bool imaginary) const {
    const Branch& br = branches_[index];
    const std::vector<double>& x = imaginary ? imag_ : x_;
    if (br.flowUnknown != kNone32) return x[br.flowUnknown];
    for (size_t i = 0; i < unknowns_.size(); ++i) {
      const DeviceUnknown& u = unknowns_[i];
      if (u.kind != DeviceUnknown::Flow) continue;
      std::string p = br.rawPos == kNone32 ? "" : nets_[br.rawPos], q = br.rawNeg == kNone32 ? "" : nets_[br.rawNeg];
      if (u.pos == p && u.neg == q) return x[i];
      if (u.pos == q && u.neg == p) return -x[i];
    }
    double sum = 0.0;
    for (const ContribValue& k : contributions_) {
      if (!k.flow || moduleOf(k.inst) != moduleOf(br.inst)) continue;
      // A declared branch and the unnamed one of the same nets are two (5.4.2).
      if (k.named.empty() ? !br.name.empty() : std::none_of(k.named.begin(), k.named.end(), [&](uint32_t bi) { return bi < hirBranch_.size() && hirBranch_[bi] == index; })) continue;
      const uint32_t pos = ground(k.pos), neg = ground(k.neg);
      const double value = imag_.empty() ? k.value : imaginary ? k.im : k.re;
      if (pos == br.rawPos && neg == br.rawNeg) sum += value;
      else if (pos == br.rawNeg && neg == br.rawPos) sum -= value;
    }
    return sum;
  }
  bool valueOf(Obj* o, double& value, bool imaginary = false) {
    if (noSolution_) return fail("NOSOLUTION", "vpi_get_analog_value: the host attached no solution (an external host's point, 12.10)");
    const std::vector<double>& x = imaginary ? imag_ : x_;
    auto potential = [&](uint32_t n) { return n == kNone32 || n >= x.size() ? 0.0 : x[n]; };
    if (o->type == vpiNet || o->type == vpiNode) {
      const NetRef n = netRef(o);
      if (whole(n)) return fail("VPI-VALUE", "a vector has no one analog value: take a handle to a bit (vpiBit)");
      return value = potential(n.flat), true;
    }
    if ((o->type == vpiBranch || o->type == vpiQuantity) && groupOf(o)) return fail("VPI-VALUE", "a vector of branches has no one analog value: take a handle to an element (vpiBit)");
    const uint32_t i = static_cast<uint32_t>(o->a - 1);
    if (o->type == vpiBranch) return value = flow(i, imaginary), true;
    if (o->type == vpiQuantity) return value = o->b == 1 ? potential(branches_[i].pos) - potential(branches_[i].neg) : flow(i, imaginary), true;
    return fail("VPI-VALUE", "this object has no analog value");
  }
  void force(double at) {
    if (!times_) return;
    std::vector<double>& t = *times_;
    if (t.empty() || at > t.back() || at <= time_) return;
    for (double v : t)
      if (std::fabs(v - at) <= 1e-15 * std::max(1.0, std::fabs(at))) return;
    t.insert(std::upper_bound(t.begin(), t.end(), at), at);
  }
  void fireOne(Callback& cb) {
    s_vpi_time t{};
    t.type = vpiAnalogTime;
    t.real = time_;
    Vpi::get().fire(cb, nullptr, &t, nullptr);
  }
  void fireAll(int32_t reason) {
    Vpi& v = Vpi::get();
    for (size_t i = 0; i < v.callbackCount(); ++i) {
      Callback* cb = v.callback(static_cast<uint32_t>(i));
      if (cb && !cb->removed && cb->data.reason == reason) fireOne(*cb);
    }
  }

  const Compilation& c_;
  bool naturesBuilt_ = false;
  std::map<std::string, bool> access_;   // access function -> it is a flow
  std::vector<uint32_t> disciplines_;    // discipline declarations
  size_t top_;
  AmirDevice* device_;
  std::vector<Inst> insts_;                // the scopes: module instances, generate blocks, then named blocks
  std::vector<uint32_t> scopeOf_;          // hier::flatten's instance -> its scope here
  std::vector<std::string> nets_;
  std::vector<uint32_t> alias_;   // a net hier::flatten made for an isolated branch -> the net it stands for
  std::vector<bool> tie_;          // per statement: the 0 V source of an isolated branch
  uint32_t groundNet_ = kNone32;
  std::vector<Branch> branches_;
  std::vector<DeviceUnknown> unknowns_;
  std::vector<double> x_;
  struct ContribAt {                    // where a contribution instruction comes from
    uint32_t inst = 0, loc = 0;         // the instance; the source position of the statement
    std::vector<uint32_t> named;        // the declared branch (more than one: of a generate loop's copies)
  };
  struct ContribValue {
    bool flow;
    uint32_t pos, neg;
    double value, re, im;               // re, im: of a small-signal solution
    uint32_t inst, loc;
    std::vector<uint32_t> named;
  };
  std::vector<ContribValue> contributions_;
  std::vector<ContribAt> contribAt_;    // per AMIR instruction
  std::vector<Local> locals_;
  std::vector<std::pair<uint32_t, uint32_t>> home_;   // flat net -> the local net whose name it has (kNone32: none), and which bit
  std::vector<BranchGroup> groups_;
  std::vector<uint32_t> hirBranch_;     // HModule::branches -> branches_
  double firstFreq_ = 0.0, lastFreq_ = -1.0;
  std::vector<double>* times_ = nullptr;
  std::vector<std::pair<double, uint32_t>> timed_;
  AnalysisKind analysis_ = AnalysisKind::Dc;
  double time_ = 0.0, dt_ = 0.0;
  bool stop_ = false, inPoint_ = false, inConvergence_ = false, building_ = false, inFinal_ = false, noSolution_ = false;
  double freq_ = 0.0;
  bool secondary_ = false;   // an external host's later library: no simulator actions of its own
  std::vector<double> imag_;   // in a small-signal point: the imaginary parts of the unknowns
  int analyses_ = 1, run_ = 0;                           // the analyses of the run, and how many began
  std::vector<std::pair<double, uint32_t>> next_;        // time callbacks for the next analysis
  int verdict_ = 0;
};

}  // namespace

std::unique_ptr<RunObserver> makeAnalogHost(const Compilation& c, size_t top, AmirDevice* device, int analyses) {
  return std::make_unique<AnalogHost>(c, top, device, analyses);
}

std::vector<std::string> bannerTestbenches(const std::string& app, std::string& err) {
  std::string common;                  // the lines every analysis shares
  std::vector<std::string> analyses;   // the lines of each analysis, in order
  for (size_t at = 0, lineNo = 1; at < app.size(); ++lineNo) {
    size_t eol = app.find('\n', at);
    std::string line = app.substr(at, eol == std::string::npos ? std::string::npos : eol - at);
    at = eol == std::string::npos ? app.size() : eol + 1;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    size_t p = line.find_first_not_of(" \t");
    if (p == std::string::npos || line.compare(p, 2, "*!") != 0) continue;
    std::vector<std::string> w;
    for (size_t i = p + 2; i < line.size();) {
      size_t b = line.find_first_not_of(" \t", i);
      if (b == std::string::npos) break;
      size_t e = line.find_first_of(" \t", b);
      w.push_back(line.substr(b, e == std::string::npos ? std::string::npos : e - b));
      i = e == std::string::npos ? line.size() : e;
    }
    if (w.empty() || w[0] == "design" || w[0] == "expect" || w[0] == "library" || w[0] == "instances" || w[0] == "external") continue;
    auto bad = [&](const std::string& why) {
      err += "line " + std::to_string(lineNo) + ": `*! " + line.substr(p + 2) + "`: " + why + "\n";
      return std::vector<std::string>();
    };
    if (w[0] != "analysis") {
      common += "//!" + line.substr(p + 2) + "\n";
      continue;
    }
    std::string& lines = analyses.emplace_back();
    if (w.size() == 2 && w[1] == "op") {
      lines += "//! analysis static\n//! solve\n";
    } else if (w.size() >= 2 && w[1] == "tran") {
      double start = 0, stop = 0, step = 0;
      if (w.size() < 4 || w.size() > 5 || !parseTbNumber(w[2], start) || !parseTbNumber(w[3], stop) || (w.size() == 5 && !parseTbNumber(w[4], step)))
        return bad("the form is `tran <start> <stop> [<max step>]`");
      if (!(start >= 0) || !(stop > start) || !(step >= 0)) return bad("a window forward from 0 and a step that is not negative");
      if (step == 0) step = (stop - start) / 50.0;
      double n = std::ceil((stop - start) / step - 1e-9);
      if (!(n <= 1e6)) return bad("more than a million steps");
      lines += "//! analysis tran\n//! solve\n//! breakpoints\n//! time ";   // a simulator's own steps stop at a timer's time
      char buf[40];
      for (size_t k = 0; k <= static_cast<size_t>(n); ++k) {
        double t = k == static_cast<size_t>(n) ? stop : start + static_cast<double>(k) * step;
        std::snprintf(buf, sizeof buf, "%s%.17g", k ? ", " : "", t);
        lines += buf;
      }
      lines += "\n";
    } else if (w.size() == 5 && w[1] == "ac") {
      // `ac <fstart> <fstop> <points>`: the operating point, then the small-signal solution
      // at `points` frequencies spaced evenly from fstart to fstop (analog3).
      double f0 = 0, f1 = 0, n = 0;
      if (!parseTbNumber(w[2], f0) || !parseTbNumber(w[3], f1) || !parseTbNumber(w[4], n)) return bad("the form is `ac <fstart> <fstop> <points>`");
      if (!(f0 >= 0) || !(f1 >= f0) || !(n >= 1) || n != std::floor(n) || n > 1e5) return bad("frequencies from fstart up to fstop, and a whole number of points from 1");
      lines += "//! analysis ac\n//! solve\n//! frequencies ";
      char buf[40];
      for (size_t k = 0; k < static_cast<size_t>(n); ++k) {
        double f = n == 1 ? f0 : f0 + (f1 - f0) * static_cast<double>(k) / (n - 1);
        std::snprintf(buf, sizeof buf, "%s%.17g", k ? ", " : "", f);
        lines += buf;
      }
      lines += "\n";
    } else {
      return bad("the analyses are `op`, `tran <start> <stop> [<max step>]` and `ac <fstart> <fstop> <points>`");
    }
  }
  for (std::string& a : analyses) a = common + a;
  if (analyses.empty() && !common.empty()) analyses.push_back(common);
  return analyses;
}

void runExternalPoints(std::span<const ExternalLibrary> libs, uint32_t instances, const std::vector<ExternalPoint>& points) {
  std::vector<double> none;
  AnalysisKind first = points.empty() ? AnalysisKind::Dc : points[0].analysis;
  for (size_t i = libs.size(); i-- > 0;) {   // the first library's host begins last: it is the run's
    auto& h = dynamic_cast<AnalogHost&>(*libs[i].host);
    h.setSecondary(i > 0);
    h.begin(libs[i].module, libs[i].unknowns, first, none);
  }
  bool stop = false;
  for (const ExternalPoint& p : points) {
    // Per point: each library in order, each of its instances in order (VerA's host).
    for (const ExternalLibrary& lib : libs) {
      auto& h = dynamic_cast<AnalogHost&>(*lib.host);
      Vpi::get().attach(&h);
      for (uint32_t k = 0; k < instances; ++k) {
        setAnalogHostInstance(k);
        h.externalPoint(p, lib.firstSite, lib.endSite);
      }
      setAnalogHostInstance(0);
      stop = stop || h.stopRequested();
    }
    if (stop) break;
  }
  if (libs.empty()) return;
  Vpi::get().attach(&dynamic_cast<AnalogHost&>(*libs[0].host));
  libs[0].host->end();
}

ExternalHost bannerExternalHost(const std::string& app, std::string& err) {
  ExternalHost r;
  for (size_t at = 0, lineNo = 1; at < app.size(); ++lineNo) {
    size_t eol = app.find('\n', at);
    std::string line = app.substr(at, eol == std::string::npos ? std::string::npos : eol - at);
    at = eol == std::string::npos ? app.size() : eol + 1;
    size_t p = line.find_first_not_of(" \t");
    if (p == std::string::npos || line.compare(p, 2, "*!") != 0) continue;
    std::vector<std::string> w;
    for (size_t i = p + 2; i < line.size();) {
      size_t b = line.find_first_not_of(" \t\r", i);
      if (b == std::string::npos) break;
      size_t e = line.find_first_of(" \t\r", b);
      w.push_back(line.substr(b, e == std::string::npos ? std::string::npos : e - b));
      i = e == std::string::npos ? line.size() : e;
    }
    if (w.empty()) continue;
    if (w[0] == "library") {
      if (w.size() != 2) err += "line " + std::to_string(lineNo) + ": the form is `*! library <design file>`\n";
      else r.libraries.push_back(w[1]);
    } else if (w[0] == "instances") {
      char* end = nullptr;
      long n = w.size() == 2 ? std::strtol(w[1].c_str(), &end, 10) : 0;
      if (w.size() != 2 || *end || n < 1 || n > 1024) err += "line " + std::to_string(lineNo) + ": the form is `*! instances <count>` (1 to 1024)\n";
      else r.instances = static_cast<uint32_t>(n);
    }
  }
  return r;
}

std::vector<ExternalPoint> bannerExternalPoints(const std::string& app, std::string& err) {
  std::vector<ExternalPoint> points;
  for (size_t at = 0, lineNo = 1; at < app.size(); ++lineNo) {
    size_t eol = app.find('\n', at);
    std::string line = app.substr(at, eol == std::string::npos ? std::string::npos : eol - at);
    at = eol == std::string::npos ? app.size() : eol + 1;
    size_t p = line.find_first_not_of(" \t");
    if (p == std::string::npos || line.compare(p, 2, "*!") != 0) continue;
    std::vector<std::string> w;
    for (size_t i = p + 2; i < line.size();) {
      size_t b = line.find_first_not_of(" \t\r", i);
      if (b == std::string::npos) break;
      size_t e = line.find_first_of(" \t\r", b);
      w.push_back(line.substr(b, e == std::string::npos ? std::string::npos : e - b));
      i = e == std::string::npos ? line.size() : e;
    }
    if (w.empty() || w[0] != "external") continue;
    ExternalPoint pt;
    if (w.size() != 5 || (w[1] != "tran" && w[1] != "ac" && w[1] != "op") || !parseTbNumber(w[2], pt.time) || !parseTbNumber(w[3], pt.dt) ||
        !parseTbNumber(w[4], pt.freq)) {
      err += "line " + std::to_string(lineNo) + ": the form is `*! external <tran|ac|op> <time> <step> <frequency>`\n";
      return {};
    }
    pt.analysis = w[1] == "tran" ? AnalysisKind::Tran : w[1] == "ac" ? AnalysisKind::Ac : AnalysisKind::Dc;
    points.push_back(pt);
  }
  return points;
}

std::string bannerTestbench(const std::string& app, std::string& err) {
  std::vector<std::string> all = bannerTestbenches(app, err);
  if (all.size() > 1) {
    err += "a mixed-signal run takes one analysis (EXTEND: several analyses in order)\n";
    return {};
  }
  return all.empty() ? std::string() : all[0];
}

}  // namespace vams::vpi
