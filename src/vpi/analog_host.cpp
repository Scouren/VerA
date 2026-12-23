// The analog runner as a VPI host (analog_host.h).
//
// Handles: the top module (vpiModule, a = 0), a net (vpiNet, a = net index + 1), a branch
// flow (vpiBranch, a = unknown index + 1).
#include "analog_host.h"
#include "analog_systf.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdio>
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
    freq_ = freq;
    analysis_ = AnalysisKind::Ac;
    inPoint_ = true;
    fireAll(acbAcceptedPoint);
    inPoint_ = false;
    x_ = std::move(op);
    imag_.clear();
    freq_ = 0.0;
    analysis_ = a0;
  }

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
  // The module definition an instance is of.
  uint32_t moduleNode(uint32_t inst) {
    if (inst >= moduleNodes_.size()) moduleNodes_.resize(insts_.size(), UINT32_MAX);
    uint32_t& m = moduleNodes_[inst];
    if (m != UINT32_MAX) return m;
    m = 0;
    for (uint32_t n = 1; n < ast().size() && !m; ++n)
      if (kindOf(n) == NodeKind::Module && tok(ast().mainToken(NodeId(n))) == insts_[inst].module) m = n;
    if (!m) m = c_.hir.modules[top_].node.v;
    return m;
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
        if (Obj* o = handleByName(name, module(inst))) return o;
        Vpi::get().clearError();
        return nullptr;
      }
      default: return syn(vpiOperation, n, inst);
    }
  }
  // The branch an access function or a contribution's target names in the instance.
  Obj* accessBranch(uint32_t call, uint32_t inst) {
    std::vector<uint32_t> args;
    for (uint32_t a : ast().list(NodeId(call))) args.push_back(unwrapNode(a));
    if (args.size() == 1 && kindOf(args[0]) == NodeKind::Ident) {
      std::string name(tok(ast().mainToken(NodeId(args[0]))));
      for (uint32_t i = 0; i < branches_.size(); ++i)
        if (branches_[i].inst == inst && branches_[i].name == name) return Vpi::get().make(vpiBranch, i + 1);
    }
    // Nets (a[, b]): the branch of that pair.
    auto netOf = [&](uint32_t node) -> uint32_t {
      if (kindOf(node) != NodeKind::Ident) return kNone32;
      std::string flat = insts_[inst].prefix + std::string(tok(ast().mainToken(NodeId(node))));
      for (uint32_t i = 0; i < nets_.size(); ++i)
        if (nets_[i] == flat) return alias_[i];
      return kNone32;
    };
    if (args.empty() || args.size() > 2) return nullptr;
    uint32_t p = netOf(args[0]), q = args.size() == 2 ? netOf(args[1]) : groundNet_;
    if (p == kNone32) return nullptr;
    for (uint32_t i = 0; i < branches_.size(); ++i)
      if (branches_[i].inst == inst && ground(branches_[i].pos) == ground(p) && ground(branches_[i].neg) == ground(q)) return Vpi::get().make(vpiBranch, i + 1);
    return nullptr;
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
  Obj* synHandle(int32_t type, Obj* ref) {
    uint32_t n = static_cast<uint32_t>(ref->a), inst = static_cast<uint32_t>(ref->b);
    if (ref->type == vpiDiscipline) {
      buildNatures();
      if (type == vpiPotentialNature || type == vpiFlowNature) return natureObj(disciplineNature(n, type == vpiFlowNature));
      return failObj("VPI-REL", "vpi_handle: a discipline has no relationship " + std::to_string(type) + " in an analog run");
    }
    if (ref->type == vpiNature) {
      if (type == vpiParent) return natureObj(natureBase(n));   // none for a base nature: no error
      return failObj("VPI-REL", "vpi_handle: a nature has no relationship " + std::to_string(type) + " (11.6.2)");
    }
    if (type == vpiModule || type == vpiScope) return module(inst);
    switch (ref->type) {
      case vpiAnalog:
        if (type == vpiStmt) return stmtObj(ast().lhs(NodeId(n)), inst);
        break;
      case vpiContrib:
        if (type == vpiBranch) return accessBranch(unwrapNode(ast().lhs(NodeId(n))), inst);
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
        break;
      case vpiBegin:
        if (type != vpiStmt) break;
        for (uint32_t c : ast().list(NodeId(n))) {
          uint32_t u = unwrapNode(c);
          NodeKind k = kindOf(u);
          if (k == NodeKind::Label || k == NodeKind::VarDecl || k == NodeKind::ParamGroup) continue;
          out.push_back(stmtObj(u, inst));
        }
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
        if (prop == vpiSize) return kindOf(n) == NodeKind::RealLit ? 64 : 32;
        break;
      default: break;
    }
    if (prop == vpiLineNo) {
      SourceLoc loc = c_.sm.spelling(toks().loc(ast().firstToken(NodeId(n))));
      return static_cast<int32_t>(c_.sm.lineCol(loc).line);
    }
    fail("VPI-PROP", std::string("vpi_get: a ") + typeName(o->type) + " has no property " + std::to_string(prop) + " in an analog run");
    return vpiUndefined;
  }
  bool synGetStr(int32_t prop, Obj* o, std::string& out) {
    uint32_t n = static_cast<uint32_t>(o->a);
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
    if (o->type != vpiConstant) {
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
  Obj* varByName(uint32_t inst, const std::string& rest) {
    const HModule& m = c_.hir.modules[top_];
    std::string flat = insts_[inst].prefix + rest;
    for (uint32_t i = 0; i < m.vars.size(); ++i)
      if (c_.strings.str(m.vars[i].name) == flat)
        return Vpi::get().make(m.vars[i].type == Type::Integer ? vpiIntegerVar : m.vars[i].type == Type::String ? vpiStringVar : vpiRealVar, i, inst, kVar);
    return nullptr;
  }
  // The declaration node of a name in a module: the Ident in a declaration list.
  uint32_t declOf(uint32_t inst, std::string_view name, NodeKind kind) {
    uint32_t m = moduleNode(inst);
    for (uint32_t c : ast().list(NodeId(m))) {
      uint32_t u = unwrapNode(c);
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
        for (uint32_t c : ast().list(NodeId(moduleNode(up)))) {
          uint32_t u = unwrapNode(c);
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
      std::string flat(c_.strings.str(c_.hir.modules[top_].vars[o->a].name));
      std::string name = flat.substr(insts_[inst].prefix.size());
      if (uint32_t d = declOf(inst, name, NodeKind::VarDecl)) r.push_back({d, inst, false});
    } else if (isSyn(o) && o->type != vpiDiscipline) {
      r.push_back({static_cast<uint32_t>(o->a), static_cast<uint32_t>(o->b), false});
    }
    return r;
  }
  // The net of the parent that an instance connects to its port k (a name in the connection).
  uint32_t connectedNet(uint32_t inst, uint32_t k) {
    uint32_t up = insts_[inst].parent;
    if (up == UINT32_MAX) return kNone32;
    std::vector<uint32_t> names = portNames(inst);
    std::string portName = k < names.size() ? std::string(tok(ast().mainToken(NodeId(names[k])))) : "";
    std::string name = insts_[inst].path.substr(insts_[inst].path.rfind('.') + 1);
    for (uint32_t c : ast().list(NodeId(moduleNode(up)))) {
      uint32_t u = unwrapNode(c);
      if (kindOf(u) != NodeKind::Instance) continue;
      std::vector<uint32_t> bodies;
      uint32_t b = ast().rhs(NodeId(u));
      if (b && kindOf(b) == NodeKind::InstanceBodies) for (uint32_t x : ast().list(NodeId(b))) bodies.push_back(x);
      else if (b) bodies.push_back(b);
      for (uint32_t body : bodies) {
        if (kindOf(body) != NodeKind::InstanceBody || tok(ast().mainToken(NodeId(body))) != name) continue;
        uint32_t pos = 0, expr = 0;
        for (uint32_t conn : ast().list(NodeId(body))) {
          uint32_t cu = unwrapNode(conn);
          if (kindOf(cu) == NodeKind::Range) continue;
          if (kindOf(cu) == NodeKind::PortConn) {
            if (tok(ast().mainToken(NodeId(cu))) == portName) expr = ast().lhs(NodeId(cu));
          } else if (pos == k) {
            expr = cu;
          }
          ++pos;
        }
        expr = unwrapNode(expr);
        if (!expr || kindOf(expr) != NodeKind::Ident) return kNone32;
        std::string flat = insts_[up].prefix + std::string(tok(ast().mainToken(NodeId(expr))));
        for (uint32_t i = 0; i < nets_.size(); ++i)
          if (nets_[i] == flat) return i;
        return kNone32;
      }
    }
    return kNone32;
  }
  // A constant of the instance: numbers, its parameters, arithmetic, $clog2/$rtoi/$itor.
  bool constOf(uint32_t n, uint32_t inst, double& v, bool& integer) {
    n = unwrapNode(n);
    switch (kindOf(n)) {
      case NodeKind::IntLit: integer = true; return parseTbNumber(std::string(tok(ast().mainToken(NodeId(n)))), v);
      case NodeKind::RealLit: integer = false; return parseTbNumber(std::string(tok(ast().mainToken(NodeId(n)))), v);
      case NodeKind::Ident: {
        std::string flat = insts_[inst].prefix + std::string(tok(ast().mainToken(NodeId(n))));
        for (const HParam& p : c_.hir.modules[top_].params)
          if (c_.strings.str(p.name) == flat && p.value.isNumeric()) {
            integer = p.value.type == Type::Integer;
            v = integer ? static_cast<double>(p.value.i) : p.value.r;
            return true;
          }
        return false;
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
    uint32_t m = moduleNode(inst);
    if (!m) return;
    for (uint32_t c : ast().list(NodeId(m))) {
      uint32_t u = unwrapNode(c);
      if (kindOf(u) == NodeKind::AnalogBlock) out.push_back(syn(vpiAnalog, u, inst));
    }
  }

  // ---- Host ----
  Obj* handle(int32_t type, Obj* ref) override {
    if (isSyn(ref)) return synHandle(type, ref);
    if (ref && ref->type == vpiAttribute) {
      if (type == vpiParent) return reinterpret_cast<Obj*>(ref->c);
      return failObj("VPI-REL", "vpi_handle: an attribute has no relationship " + std::to_string(type));
    }
    if (ref && ref->c == kPort && ref->type == vpiPort) {
      if (type == vpiModule || type == vpiParent || type == vpiScope) return module(static_cast<uint32_t>(ref->a));
      if (type == vpiNode) {   // 11.6.4: the node of the port's net
        std::vector<uint32_t> names = portNames(static_cast<uint32_t>(ref->a));
        if (ref->b >= names.size()) return nullptr;
        std::string flat = insts_[ref->a].prefix + std::string(tok(ast().mainToken(NodeId(names[ref->b]))));
        for (uint32_t i = 0; i < nets_.size(); ++i)
          if (nets_[i] == flat) return net(alias_[i], vpiNode);
        // Flattening joined it to the net the instance connects it to.
        if (uint32_t n = connectedNet(static_cast<uint32_t>(ref->a), static_cast<uint32_t>(ref->b)); n != kNone32) return net(alias_[n], vpiNode);
        return nullptr;
      }
      return failObj("VPI-REL", "vpi_handle: a port has no relationship " + std::to_string(type) + " in an analog run");
    }
    if (ref && ref->c == kVar) {
      if (type == vpiModule || type == vpiParent || type == vpiScope) return module(static_cast<uint32_t>(ref->b));
      return failObj("VPI-REL", "vpi_handle: a variable has no relationship " + std::to_string(type) + " in an analog run");
    }
    if (isSystfObj(ref)) return systfHandle(type, ref);
    if (!ref) {
      if (type == vpiSysTfCall) return systfCurrentCall();
      return failObj("VPI-REL", "vpi_handle: no relationship " + std::to_string(type) + " from NULL");
    }
    switch (ref->type) {
      case vpiModule:
        if (type == vpiModule || type == vpiParent || type == vpiScope) {
          uint32_t up = insts_[ref->a].parent;
          return up == UINT32_MAX ? nullptr : module(up);
        }
        break;
      case vpiNet:
      case vpiNode:
        if (type == vpiModule || type == vpiParent || type == vpiScope) return module(netInst(static_cast<uint32_t>(ref->a - 1)));
        if (type == vpiNode && ref->type == vpiNet) return net(static_cast<uint32_t>(ref->a - 1), vpiNode);   // 11.6.8
        if (type == vpiDiscipline) return disciplineObj(disciplineOfNet(static_cast<uint32_t>(ref->a - 1)));
        break;
      case vpiBranch: {
        const Branch& br = branches_[ref->a - 1];
        if (type == vpiModule || type == vpiParent || type == vpiScope) return module(br.inst);
        if (type == vpiPosNode || type == vpiNegNode) {
          uint32_t n = type == vpiPosNode ? br.pos : br.neg;
          if (n == kNone32) n = groundNet_;
          return n == kNone32 ? nullptr : net(n, vpiNode);
        }
        if (type == vpiPotential || type == vpiFlow) return Vpi::get().make(vpiQuantity, ref->a, type == vpiPotential ? 1 : 2);
        if (type == vpiDiscipline) return branchDiscipline(static_cast<uint32_t>(ref->a - 1));
        break;
      }
      case vpiQuantity:   // 11.6.7: its branch and nature; no module arrow
        if (type == vpiBranch || type == vpiParent) return Vpi::get().make(vpiBranch, ref->a);
        if (type == vpiNature) {
          Obj* d = branchDiscipline(static_cast<uint32_t>(ref->a - 1));
          return d ? natureObj(disciplineNature(static_cast<uint32_t>(d->a), ref->b == 2)) : nullptr;
        }
        break;
      default: break;
    }
    return failObj("VPI-REL", "vpi_handle: no relationship " + std::to_string(type) + " from a " + typeName(ref->type) + " in an analog run");
  }
  Obj* handleByIndex(Obj* obj, int32_t index) override {
    if (isSystfObj(obj)) return systfHandleByIndex(obj, index);
    return failObj("VPI-ARG", "vpi_handle_by_index: this object has no indexed members in an analog run");
  }
  Obj* handleMulti(int32_t type, Obj* a, Obj* b) override { return systfHandleMulti(type, a, b); }
  Obj* putValue(Obj* o, p_vpi_value v, p_vpi_time, int32_t) override {
    if (isSystfObj(o)) return systfPutValue(o, v);
    return failObj("VPI-VALUE", "vpi_put_value: this object takes no value in an analog run");
  }
  Obj* handleByName(const std::string& name, Obj* scope) override {
    std::string full = name;
    if (scope) {
      if (scope->type != vpiModule) return failObj("VPI-NAME", "vpi_handle_by_name: the scope is not a module");
      full = insts_[scope->a].path + "." + name;
    }
    for (uint32_t i = 0; i < insts_.size(); ++i)
      if (insts_[i].path == full) return module(i);
    // The longest instance path that prefixes the name; the rest is a name inside it.
    uint32_t in = UINT32_MAX;
    for (uint32_t i = 0; i < insts_.size(); ++i)
      if (full.size() > insts_[i].path.size() && full.starts_with(insts_[i].path + ".") && (in == UINT32_MAX || insts_[i].path.size() > insts_[in].path.size())) in = i;
    if (in == UINT32_MAX) return failObj("VPI-NAME", "vpi_handle_by_name: no object is named `" + name + "`");
    std::string rest = full.substr(insts_[in].path.size() + 1);
    std::string flat = insts_[in].prefix + rest;
    {   // a port of the module is named for itself, not for its net (11.6.4)
      std::vector<uint32_t> names = portNames(in);
      for (size_t k = 0; k < names.size(); ++k)
        if (tok(ast().mainToken(NodeId(names[k]))) == rest) return Vpi::get().make(vpiPort, in, k, kPort);
    }
    for (uint32_t i = 0; i < nets_.size(); ++i)
      if (nets_[i] == flat) return net(i);
    for (uint32_t i = 0; i < branches_.size(); ++i)
      if (branches_[i].inst == in && branches_[i].name == rest) return Vpi::get().make(vpiBranch, i + 1);
    if (Obj* v = varByName(in, rest)) return v;
    for (size_t i = 0; i < unknowns_.size(); ++i)   // a flow that is an unknown, by its printed name: `I(out)`
      if (unknowns_[i].kind == DeviceUnknown::Flow && unknowns_[i].name == flat) return Vpi::get().make(vpiBranch, flowBranch(i) + 1);
    return failObj("VPI-NAME", "vpi_handle_by_name: no object is named `" + name + "`");
  }
  bool iterate(int32_t type, Obj* ref, std::vector<Obj*>& out) override {
    if (ref && type == vpiAttribute) return attrIterate(ref, out);
    if (ref && ref->type == vpiNode && !isSyn(ref) && type == vpiNet) {   // 11.6.5: the nets of a node
      for (uint32_t i = 0; i < nets_.size(); ++i)
        if (alias_[i] == static_cast<uint32_t>(ref->a - 1)) out.push_back(net(i));
      return true;
    }
    if (isSyn(ref)) return synIterate(type, ref, out);
    if (ref && ref->type == vpiNet && type == vpiPort) {   // 11.6.8: the ports of its module it is the low connection of
      uint32_t n = static_cast<uint32_t>(ref->a - 1), in = netInst(n);
      std::string_view local = std::string_view(nets_[n]).substr(insts_[in].prefix.size());
      std::vector<uint32_t> names = portNames(in);
      for (size_t k = 0; k < names.size(); ++k)
        if (tok(ast().mainToken(NodeId(names[k]))) == local) out.push_back(Vpi::get().make(vpiPort, in, k, kPort));
      return true;
    }
    if (ref && ref->type == vpiModule && type == vpiPort) {
      std::vector<uint32_t> names = portNames(static_cast<uint32_t>(ref->a));
      for (size_t k = 0; k < names.size(); ++k) out.push_back(Vpi::get().make(vpiPort, ref->a, k, kPort));
      return true;
    }
    if (ref && ref->type == vpiModule && type == vpiProcess) {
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
    if (ref->type == vpiModule) {
      uint32_t m = static_cast<uint32_t>(ref->a);
      if (type == vpiNet || type == vpiNode) {
        for (uint32_t i = 0; i < nets_.size(); ++i)
          if (alias_[i] == i && netInst(i) == m) out.push_back(net(i, type));
        return true;
      }
      if (type == vpiBranch) {   // 11.6.6: the declared branches in declaration order, then the unnamed ones
        std::vector<bool> done(branches_.size(), false);
        for (uint32_t c : ast().list(NodeId(moduleNode(m)))) {
          uint32_t u = unwrapNode(c);
          if (kindOf(u) != NodeKind::BranchDecl) continue;
          std::string_view name = tok(ast().mainToken(NodeId(u)));
          for (uint32_t i = 0; i < branches_.size(); ++i)
            if (!done[i] && branches_[i].inst == m && branches_[i].name == name) {
              done[i] = true;
              out.push_back(Vpi::get().make(vpiBranch, i + 1));
            }
        }
        for (uint32_t i = 0; i < branches_.size(); ++i)
          if (!done[i] && branches_[i].inst == m) out.push_back(Vpi::get().make(vpiBranch, i + 1));
        return true;
      }
      if (type == vpiModule) {
        for (uint32_t i = 0; i < insts_.size(); ++i)
          if (insts_[i].parent == m) out.push_back(module(i));
        return true;
      }
    }
    return fail("VPI-REL", "vpi_iterate: no relationship " + std::to_string(type) + " from a " + typeName(ref->type) + " in an analog run");
  }
  int32_t get(int32_t prop, Obj* o) override {
    if (isSyn(o)) return synGet(prop, o);
    if (o->type == vpiAttribute && prop == vpiDefAttribute) return static_cast<int32_t>(o->b & 1);
    if (o->type == vpiPort && o->c == kPort && prop == vpiPortIndex) return static_cast<int32_t>(o->b);
    if (o->c == kVar && prop == vpiSize) return o->type == vpiIntegerVar ? 32 : 64;
    if (isSystfObj(o)) return systfGet(prop, o);
    if (o->type == vpiModule && prop == vpiTopModule) return insts_[o->a].parent == UINT32_MAX;
    if (o->type == vpiModule && prop == vpiLineNo) return static_cast<int32_t>(insts_[o->a].line);
    if ((o->type == vpiNet || o->type == vpiNode || o->type == vpiBranch || o->type == vpiQuantity) && prop == vpiSize) return 1;
    if ((o->type == vpiNet || o->type == vpiNode || o->type == vpiBranch || o->type == vpiQuantity) && prop == vpiScalar) return 1;
    if ((o->type == vpiNet || o->type == vpiNode) && prop == vpiVector) return 0;
    fail("VPI-PROP", "vpi_get: no property " + std::to_string(prop) + " of a " + typeName(o->type) + " in an analog run");
    return vpiUndefined;
  }
  bool getStr(int32_t prop, Obj* o, std::string& out) override {
    if (isSyn(o)) return synGetStr(prop, o, out);
    if (o->type == vpiAttribute && prop == vpiName) return out = std::string(tok(ast().mainToken(NodeId(static_cast<uint32_t>(o->a))))), true;
    if (o->type == vpiPort && o->c == kPort && (prop == vpiName || prop == vpiFullName)) {
      std::vector<uint32_t> names = portNames(static_cast<uint32_t>(o->a));
      std::string name = o->b < names.size() ? std::string(tok(ast().mainToken(NodeId(names[o->b])))) : "";
      out = prop == vpiName ? name : insts_[o->a].path + "." + name;
      return true;
    }
    if (o->c == kVar && (prop == vpiName || prop == vpiFullName)) {
      std::string flat(c_.strings.str(c_.hir.modules[top_].vars[o->a].name));
      std::string name = flat.substr(insts_[o->b].prefix.size());
      out = prop == vpiName ? name : insts_[o->b].path + "." + name;
      return true;
    }
    if (isSystfObj(o)) return systfGetStr(prop, o, out);
    std::string name, full;
    switch (o->type) {
      case vpiModule: {
        const Inst& in = insts_[o->a];
        if (prop == vpiDefName) return out = in.module, true;
        if (prop == vpiFile) return out = in.file, true;
        full = in.path;
        name = full.substr(full.rfind('.') == std::string::npos ? 0 : full.rfind('.') + 1);
        break;
      }
      case vpiNet:
      case vpiNode: {
        uint32_t n = static_cast<uint32_t>(o->a - 1);
        const Inst& in = insts_[netInst(n)];
        name = nets_[n].substr(in.prefix.size());
        full = in.path + "." + name;
        break;
      }
      case vpiBranch: {
        const Branch& br = branches_[o->a - 1];
        name = br.name;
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
        if (analysis_ == AnalysisKind::Ac) return 0.0;   // EXTEND: the sweep of an ac analysis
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
    if (!imag_.empty()) {   // a small-signal solution: the same quantity of the imaginary parts
      std::vector<double> re = std::move(x_);
      x_ = imag_;
      bool ok = valueOf(o, imag);
      x_ = std::move(re);
      if (!ok) return;
    }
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
    uint32_t parent = UINT32_MAX, line = 0, fileId = UINT32_MAX, begin = 0, end = 0;
  };
  struct Branch {
    std::string name;
    uint32_t pos = kNone32, neg = kNone32;   // flat nets; kNone32 = ground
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
      // The flat module is that of one top-level instance: its own and its descendants.
      uint32_t root = UINT32_MAX;
      for (uint32_t i = 0; i < c_.flatInstances.size(); ++i)
        if (c_.flatInstances[i].parent == UINT32_MAX && c_.flatInstances[i].module == top) root = i;
      if (root == UINT32_MAX) root = 0;
      std::vector<uint32_t> map(c_.flatInstances.size(), UINT32_MAX);
      for (uint32_t i = 0; i < c_.flatInstances.size(); ++i) {
        const hier::FlatInstance& f = c_.flatInstances[i];
        if (i != root && (f.parent == UINT32_MAX || map[f.parent] == UINT32_MAX)) continue;
        Inst in;
        in.path = f.path;
        in.module = f.module;
        in.parent = i == root ? UINT32_MAX : map[f.parent];
        in.line = f.line;
        in.fileId = f.file;
        in.begin = f.begin;
        in.end = f.end;
        in.file = c_.sm.path(FileId(f.file));
        map[i] = static_cast<uint32_t>(insts_.size());
        insts_.push_back(in);
      }
      const std::string& rootPath = insts_[0].path;
      for (Inst& in : insts_)
        if (in.path.size() > rootPath.size()) in.prefix = in.path.substr(rootPath.size() + 1) + ".";
    }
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
    // The contributions, in statement order.
    std::map<uint64_t, uint32_t> seen;   // a contribution's source location -> how many times it was seen
    for (uint32_t s = 0; s < m.stmts.size(); ++s) {
      if (m.stmts.at<HModule::SKind>(s) != HStmtKind::Contribute || tie_[s]) continue;
      HExprId target(m.stmts.at<HModule::SA>(s));
      HOp op = m.op(target);
      uint32_t pos = kNone32, neg = kNone32;
      std::string name;
      if (uint32_t bi = m.branchOf(target); bi != kNone32) {
        const HBranch& hb = m.branches[bi];
        pos = hb.pos.valid() ? hb.pos.v : kNone32;
        neg = hb.neg.valid() ? hb.neg.v : kNone32;
        name = std::string(c_.strings.str(hb.name));
      } else if (op == HOp::Potential || op == HOp::Flow) {
        pos = m.a(target);
        neg = m.b(target);
      } else {
        continue;
      }
      uint32_t rawPos = ground(pos), rawNeg = ground(neg);
      pos = node(pos);
      neg = node(neg);
      uint32_t inst = instanceOf(NodeId(m.stmts.at<HModule::SNode>(s)), seen);
      if (!name.empty() && name.starts_with(insts_[inst].prefix)) {   // an unnamed branch has no name (11.6.6)
        name = name.substr(insts_[inst].prefix.size());
      }
      bool dup = false;
      for (const Branch& b : branches_) dup = dup || (b.inst == inst && b.pos == pos && b.neg == neg);   // I(a,b) and I(b,a) are two branches
      if (dup) continue;
      Branch br;
      br.name = name;
      br.pos = pos;
      br.neg = neg;
      br.rawPos = rawPos;
      br.rawNeg = rawNeg;
      br.inst = inst;
      branches_.push_back(br);
    }
    attributeContributions();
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
  // Which instance each contribution instruction of the flat module's AMIR comes from.
  void attributeContributions() {
    if (top_ >= c_.amir.modules.size()) return;
    const ir::Body& body = c_.amir.modules[top_].body;
    contribInst_.assign(body.insts.size(), 0);
    std::map<uint64_t, uint32_t> seen;
    for (uint32_t i = 0; i < body.insts.size(); ++i) {
      AOp op = static_cast<AOp>(body.insts[i].op);
      if (op != AOp::ContribFlow && op != AOp::ContribPotential && op != AOp::ContribKeyed && op != AOp::ContribIndirect) continue;
      contribInst_[i] = instanceOf(NodeId(i < body.origin.size() ? body.origin[i] : 0), seen);
    }
  }
  uint32_t instanceOf(NodeId node, std::map<uint64_t, uint32_t>& seen) {
    if (insts_.size() == 1 || !node.v) return 0;
    SourceLoc loc = c_.sm.spelling(c_.tokens.loc(c_.ast.firstToken(node)));
    uint32_t file = c_.sm.fileOf(loc).v, off = c_.sm.offsetOf(loc);
    // The instances whose module holds the location; the k-th time it is seen is the k-th
    // of them (the flat module lists the instances in pre-order).
    std::vector<uint32_t> cands;
    uint32_t best = UINT32_MAX;
    for (uint32_t i = 0; i < insts_.size(); ++i) {
      const Inst& in = insts_[i];
      if (in.fileId != file || off < in.begin || off > in.end) continue;
      if (best == UINT32_MAX || in.end - in.begin < insts_[best].end - insts_[best].begin) {
        best = i;
        cands.clear();
      }
      if (in.begin == insts_[best].begin && in.end == insts_[best].end) cands.push_back(i);
    }
    if (cands.empty()) return 0;
    uint32_t k = seen[(uint64_t(file) << 32) | off]++;
    return cands[k % cands.size()];
  }
  // The instance a flat net belongs to: the deepest whose prefix starts its name (the top for a port net).
  uint32_t netInst(uint32_t n) const {
    uint32_t best = 0;
    for (uint32_t i = 0; i < insts_.size(); ++i)
      if (!insts_[i].prefix.empty() && nets_[n].starts_with(insts_[i].prefix) && insts_[i].prefix.size() > insts_[best].prefix.size() &&
          nets_[n].find('.', insts_[i].prefix.size()) == std::string::npos)
        best = i;
    return best;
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
        contributions_.emplace_back(k.flow, k.pos, k.neg, k.value, k.inst < contribInst_.size() ? contribInst_[k.inst] : 0u);
  }
  bool isDc() const { return analysis_ != AnalysisKind::Tran; }
  Obj* module(uint32_t i) { return Vpi::get().make(vpiModule, i); }
  Obj* net(uint32_t n, int32_t type = vpiNet) { return Vpi::get().make(type, n + 1); }
  double potential(uint32_t n) const { return n == kNone32 || n >= x_.size() ? 0.0 : x_[n]; }
  // The flow of a branch: its unknown, else what the module contributed to it at the
  // accepted point (the flat module's contributions, as the machine traced them).
  double flow(const Branch& br) const {
    if (br.flowUnknown != kNone32) return x_[br.flowUnknown];
    for (size_t i = 0; i < unknowns_.size(); ++i) {
      const DeviceUnknown& u = unknowns_[i];
      if (u.kind != DeviceUnknown::Flow) continue;
      std::string p = br.rawPos == kNone32 ? "" : nets_[br.rawPos], q = br.rawNeg == kNone32 ? "" : nets_[br.rawNeg];
      if (u.pos == p && u.neg == q) return x_[i];
      if (u.pos == q && u.neg == p) return -x_[i];
    }
    if (!imag_.empty()) return 0.0;   // EXTEND: a small-signal flow that is no unknown (the contributions are the operating point's)
    double sum = 0.0;
    for (auto [flowContrib, pos, neg, value, inst] : contributions_) {
      if (!flowContrib || inst != br.inst) continue;
      pos = ground(pos);
      neg = ground(neg);
      if (pos == br.rawPos && neg == br.rawNeg) sum += value;
      else if (pos == br.rawNeg && neg == br.rawPos) sum -= value;
    }
    return sum;
  }
  bool valueOf(Obj* o, double& value) {
    if (noSolution_) return fail("NOSOLUTION", "vpi_get_analog_value: the host attached no solution (an external host's point, 12.10)");
    if (o->type == vpiNet || o->type == vpiNode) return value = potential(static_cast<uint32_t>(o->a - 1)), true;
    if (o->type == vpiBranch) return value = flow(branches_[o->a - 1]), true;
    if (o->type == vpiQuantity) {
      const Branch& br = branches_[o->a - 1];
      value = o->b == 1 ? potential(br.pos) - potential(br.neg) : flow(br);
      return true;
    }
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
  std::vector<uint32_t> moduleNodes_;
  bool naturesBuilt_ = false;
  std::map<std::string, bool> access_;   // access function -> it is a flow
  std::vector<uint32_t> disciplines_;    // discipline declarations
  size_t top_;
  AmirDevice* device_;
  std::vector<Inst> insts_;
  std::vector<std::string> nets_;
  std::vector<uint32_t> alias_;   // a net hier::flatten made for an isolated branch -> the net it stands for
  std::vector<bool> tie_;          // per statement: the 0 V source of an isolated branch
  uint32_t groundNet_ = kNone32;
  std::vector<Branch> branches_;
  std::vector<DeviceUnknown> unknowns_;
  std::vector<double> x_;
  std::vector<std::tuple<bool, uint32_t, uint32_t, double, uint32_t>> contributions_;   // flow?, pos, neg, value, instance
  std::vector<uint32_t> contribInst_;   // AMIR instruction -> the instance its contribution comes from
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
