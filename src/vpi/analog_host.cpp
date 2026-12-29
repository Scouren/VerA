// The analog runner as a VPI host (analog_host_impl.h): what the runner tells it, when callbacks run, and the model of
// the design that its handles stand for.
#include "analog_host_impl.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <sstream>

#include "vams/source/file_table.h"

namespace vams::vpi {

// ---- RunObserver ----
void AnalogHost::begin(const std::string& module, std::span<const DeviceUnknown> unknowns, AnalysisKind analysis,
                       std::vector<double>& times) {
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
  if (secondary_ || run_++ > 0) return;  // another library's host, or a later analysis of the run
  compileAnalogSites();
  building_ = true;  // 12.18: no analysis runs yet
  v.fireReason(cbEndOfCompile);
  building_ = false;
  v.fireReason(cbStartOfSimulation);
}

void AnalogHost::accepted(double time, double dt, AnalysisKind analysis, bool initialStep, bool finalStep,
                          const std::vector<double>& x) {
  time_ = time;
  dt_ = dt;
  analysis_ = analysis;
  x_ = x;
  readContributions();
  inPoint_ = true;
  if (initialStep) fireAll(acbInitialStep);
  // 12.31.3: the accepted points of a transient follow its initial step (the operating
  // point at its start); an analysis of one point accepts that point.
  if (!initialStep || finalStep || (analysis != AnalysisKind::Tran && analysis != AnalysisKind::Ic))
    fireAll(acbAcceptedPoint);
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

int AnalogHost::converged(double time, double dt, AnalysisKind analysis, const std::vector<double>& x) {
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
  v.eachCallback([&](Callback& cb) {
    if (cb.data.reason != acbConvergenceTest) return;
    s_vpi_time t{};
    t.type = vpiAnalogTime;
    t.real = time;
    if (v.fire(cb, nullptr, &t, nullptr) != 0 && verdict_ == 0) verdict_ = 1;
  });
  inConvergence_ = false;
  int verdict = verdict_;
  if (verdict)
    time_ = t0, dt_ = dt0, analysis_ = a0, x_ = std::move(x0),
    contributions_ = std::move(c0);  // the rejected solve leaves no trace
  return verdict;
}

// An ac analysis (12.8, 12.10): each frequency's small-signal solution is a point of its
// own, seen by acbAcceptedPoint with vpi_get_analog_freq() the frequency and the
// imaginary half of vpi_get_analog_value() the solution's imaginary part.
void AnalogHost::smallSignal(double freq, const std::vector<double>& re, const std::vector<double>& im) {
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

void AnalogHost::externalPoint(const ExternalPoint& p, uint32_t firstSite, uint32_t endSite) {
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

void AnalogHost::end() {
  if (secondary_ || run_ < analyses_) return;  // another analysis follows
  Vpi::get().fireReason(cbEndOfSimulation);
  std::fflush(stdout);
  Vpi::get().detach();
}

bool AnalogHost::addCallback(Callback& cb) {
  switch (cb.data.reason) {
    case acbInitialStep:
    case acbFinalStep:
    case acbAcceptedPoint:
    case acbConvergenceTest: return true;  // found by reason when a point is solved or accepted
    case acbAbsTime:
    case acbElapsedTime: {
      if (!cb.hasTime) return fail("VPI-TIME", "vpi_register_cb: acbAbsTime and acbElapsedTime need a time");
      if (cb.time.type == vpiSimTime)
        return fail("VPI-TIME",
                    "vpi_register_cb: an analog time callback takes a time in seconds (vpiScaledRealTime or "
                    "vpiAnalogTime), not a tick count (12.31.3)");
      if (!std::isfinite(cb.time.real) || (cb.data.reason == acbElapsedTime && cb.time.real < 0))
        return fail("VPI-TIME",
                    "vpi_register_cb: the time of an analog time callback is a finite number of seconds (12.31.3)");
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
      return fail("VPI-REASON", "vpi_register_cb: reason " + std::to_string(cb.data.reason) +
                                    " is not supported in an analog run yet");
  }
}

int32_t AnalogHost::control(int32_t op, va_list) {
  if (op == vpiFinish || op == vpiStop) {
    stop_ = true;
    return 1;
  }
  if (op == vpiRejectTransientStep || op == vpiTransientFailConverge) {
    if (!inConvergence_) {
      fail("VPI-CONTROL", std::string("vpi_sim_control: ") +
                              (op == vpiRejectTransientStep ? "vpiRejectTransientStep" : "vpiTransientFailConverge") +
                              " acts on a solution awaiting acceptance: call it from acbConvergenceTest (12.36)");
      return 0;
    }
    verdict_ = op == vpiRejectTransientStep ? 1 : 2;
    return 1;
  }
  fail("VPI-CONTROL", "vpi_control: operation " + std::to_string(op) + " is not supported in an analog run");
  return 0;
}

// The instances (hier::flatten's list, or the one module), the nets of the flat module
// and the branches its contributions write, each given to the instance whose module
// has the contribution in its source.
void AnalogHost::build() {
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
      if (f.generate)
        in.type = vpiGenScope, in.genvar = f.genvar, in.genvarValue = f.genvarValue, in.unnamed = f.unnamed;
      scopeOf_[i] = static_cast<uint32_t>(insts_.size());
      insts_.push_back(in);
    };
    add(root);
    for (uint32_t i = 0; i < c_.flatInstances.size(); ++i) {
      const hier::FlatInstance& f = c_.flatInstances[i];
      if (i != root && f.inFlat && (f.parent == UINT32_MAX || scopeOf_[f.parent] != UINT32_MAX)) add(i);
    }
    const std::string rootPath = insts_[0].path + ".";
    for (Inst& in : insts_)
      in.prefix = in.path.starts_with(rootPath) ? in.path.substr(rootPath.size()) + "."
                  : &in == insts_.data()        ? ""
                                                : in.path + ".";
  }
  // The named blocks of the analog blocks: each a scope with declarations of its own.
  for (uint32_t u = 0, n = static_cast<uint32_t>(insts_.size()); u < n; ++u) {
    std::function<void(NodeId, uint32_t)> walk = [&](NodeId at, uint32_t scope) {
      if (ast().kind(at) == NodeKind::Block && !ast().list(at).empty() &&
          kindOf(ast().list(at)[0]) == NodeKind::Label) {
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
    if (groups_.empty() || groups_.back().inst != br.inst || groups_.back().name != base)
      groups_.push_back(BranchGroup{br.inst, base, {}, {}});
    groups_.back().members.push_back(static_cast<uint32_t>(branches_.size() - 1));
    groups_.back().index.push_back(std::strtol(br.name.c_str() + at + 1, nullptr, 10));
    branches_.back().group = static_cast<uint32_t>(groups_.size() - 1);
  }
  for (uint32_t s = 0; s < m.stmts.size(); ++s) {
    if (m.stmts.at<HModule::SKind>(s) != HStmtKind::Contribute || tie_[s]) continue;
    HExprId target(m.stmts.at<HModule::SA>(s));
    HOp op = m.op(target);
    if (m.branchOf(target) != kNone32) continue;  // declared
    if (op != HOp::Potential && op != HOp::Flow) continue;
    Branch br;
    br.ownPos = m.a(target), br.ownNeg = m.b(target);
    br.rawPos = ground(br.ownPos), br.rawNeg = ground(br.ownNeg);
    br.pos = node(br.ownPos), br.neg = node(br.ownNeg);
    br.inst = moduleOf(instanceOf(NodeId(m.stmts.at<HModule::SNode>(s))));
    bool dup = false;
    for (const Branch& b : branches_)
      dup = dup || (b.name.empty() && b.inst == br.inst && b.pos == br.pos &&
                    b.neg == br.neg);  // I(a,b) and I(b,a) are two branches
    if (!dup) branches_.push_back(br);
  }
  attributeContributions();
}

// The nets of every instance (hier::FlatInstance::nets), or those of the one module.
void AnalogHost::buildLocals(const HModule& m) {
  std::unordered_map<std::string_view, uint32_t> byName;
  for (uint32_t i = 0; i < nets_.size(); ++i) byName.emplace(nets_[i], i);
  home_.assign(nets_.size(), {kNone32, 0});
  auto add = [&](Local l) {
    const uint32_t id = static_cast<uint32_t>(locals_.size());
    for (uint32_t b = 0; b < l.bits.size(); ++b) {
      if (l.bits[b] == kNone32) continue;
      const std::string own = insts_[l.inst].prefix + l.name +
                              (l.vector ? "[" + std::to_string(bitIndex(l, static_cast<int32_t>(b))) + "]" : "");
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
  for (uint32_t i = 0; i < nets_.size(); ++i) {  // a vector `x` is the nets x[1], x[0]
    Local l;
    l.name = nets_[i];
    l.bits = {i};
    const size_t at =
        l.name.empty() || l.name.back() != ']' || l.name[0] == '\\' ? std::string::npos : l.name.rfind('[');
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

bool AnalogHost::isZero(const HModule& m, HExprId e) const {
  while (m.op(e) == HOp::IntToReal) e = HExprId(m.a(e));
  if (m.op(e) == HOp::IntImm) return m.a(e) == 0;
  if (m.op(e) == HOp::Const) {
    ConstValue v = c_.pool.value(InternId(m.a(e)));
    return v.isNumeric() && v.asReal() == 0.0;
  }
  return false;
}

uint32_t AnalogHost::node(uint32_t n) const {
  if (n == kNone32 || n >= nets_.size()) return kNone32;
  n = alias_[n];
  return c_.hir.modules[top_].nets[n].ground ? kNone32 : n;
}

// Which statement, instance and branch each contribution instruction of the flat module's
// AMIR comes from.
void AnalogHost::attributeContributions() {
  if (top_ >= c_.amir.modules.size()) return;
  const HModule& m = c_.hir.modules[top_];
  const ir::Body& body = c_.amir.modules[top_].body;
  contribAt_.assign(body.insts.size(), {});
  std::multimap<uint32_t, uint32_t> named;  // a statement's node -> the declared branch it contributes to
  for (uint32_t st = 0; st < m.stmts.size(); ++st)
    if (m.stmts.at<HModule::SKind>(st) == HStmtKind::Contribute)
      if (uint32_t bi = m.branchOf(HExprId(m.stmts.at<HModule::SA>(st))); bi != kNone32 && !m.branches[bi].port)
        named.emplace(NodeId(m.stmts.at<HModule::SNode>(st)).v, bi);
  for (uint32_t i = 0; i < body.insts.size(); ++i) {
    AOp op = static_cast<AOp>(body.insts[i].op);
    if (op != AOp::ContribFlow && op != AOp::ContribPotential && op != AOp::ContribKeyed && op != AOp::ContribIndirect)
      continue;
    const uint32_t node = i < body.origin.size() ? body.origin[i] : 0;
    ContribAt& at = contribAt_[i];
    at.inst = instanceOf(NodeId(node));
    if (node) at.loc = c_.sm.spelling(c_.tokens.loc(c_.ast.firstToken(NodeId(node)))).raw;
    for (auto [it, end] = named.equal_range(node); it != end; ++it) at.named.push_back(it->second);
  }
}

// The scope (a module instance or generate block) a statement of the flat module comes from.
uint32_t AnalogHost::instanceOf(NodeId node) const {
  if (c_.flatOrigins.empty() || !node.v) return 0;
  const uint32_t at = c_.ast.firstToken(node);
  auto it = std::upper_bound(c_.flatOrigins.begin(), c_.flatOrigins.end(), at,
                             [](uint32_t t, const auto& o) { return t < o.first; });
  if (it == c_.flatOrigins.begin()) return 0;
  const uint32_t i = std::prev(it)->second;
  return i < scopeOf_.size() && scopeOf_[i] != UINT32_MAX ? scopeOf_[i] : 0;
}

uint32_t AnalogHost::flowBranch(size_t unknown) {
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

void AnalogHost::readContributions() {
  contributions_.clear();
  if (device_)
    for (const MachineResult::Contribution& k : device_->lastResult().contributions) {
      ContribValue v{k.flow, k.pos, k.neg, k.value, 0.0, 0.0, 0, 0, {}};
      if (k.inst < contribAt_.size())
        v.inst = contribAt_[k.inst].inst, v.loc = contribAt_[k.inst].loc, v.named = contribAt_[k.inst].named;
      if (!imag_.empty() && k.tangent.size() == 2 * (x_.size() + 1)) {  // Y X + the stimulus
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

// The flow of a branch: its unknown, else what the module contributed to it at the
// accepted point (the flat module's contributions, as the machine traced them).
double AnalogHost::flow(uint32_t index, bool imaginary) const {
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
    if (k.named.empty() ? !br.name.empty() : std::none_of(k.named.begin(), k.named.end(), [&](uint32_t bi) {
          return bi < hirBranch_.size() && hirBranch_[bi] == index;
        }))
      continue;
    const uint32_t pos = ground(k.pos), neg = ground(k.neg);
    const double value = imag_.empty() ? k.value : imaginary ? k.im : k.re;
    if (pos == br.rawPos && neg == br.rawNeg)
      sum += value;
    else if (pos == br.rawNeg && neg == br.rawPos)
      sum -= value;
  }
  return sum;
}

bool AnalogHost::valueOf(Obj* o, double& value, bool imaginary) {
  if (noSolution_)
    return fail("NOSOLUTION", "vpi_get_analog_value: the host attached no solution (an external host's point, 12.10)");
  const std::vector<double>& x = imaginary ? imag_ : x_;
  auto potential = [&](uint32_t n) {
    return n == kNone32 || n >= x.size() ? 0.0 : x[n];
  };
  if (o->type == vpiNet || o->type == vpiNode) {
    const NetRef n = netRef(o);
    if (whole(n)) return fail("VPI-VALUE", "a vector has no one analog value: take a handle to a bit (vpiBit)");
    return value = potential(n.flat), true;
  }
  if ((o->type == vpiBranch || o->type == vpiQuantity) && groupOf(o))
    return fail("VPI-VALUE", "a vector of branches has no one analog value: take a handle to an element (vpiBit)");
  const uint32_t i = static_cast<uint32_t>(o->a - 1);
  if (o->type == vpiBranch) return value = flow(i, imaginary), true;
  if (o->type == vpiQuantity)
    return value = o->b == 1 ? potential(branches_[i].pos) - potential(branches_[i].neg) : flow(i, imaginary), true;
  return fail("VPI-VALUE", "this object has no analog value");
}

void AnalogHost::force(double at) {
  if (!times_) return;
  std::vector<double>& t = *times_;
  if (t.empty() || at > t.back() || at <= time_) return;
  for (double v : t)
    if (std::fabs(v - at) <= 1e-15 * std::max(1.0, std::fabs(at))) return;
  t.insert(std::upper_bound(t.begin(), t.end(), at), at);
}

void AnalogHost::fireOne(Callback& cb) {
  s_vpi_time t{};
  t.type = vpiAnalogTime;
  t.real = time_;
  Vpi::get().fire(cb, nullptr, &t, nullptr);
}

void AnalogHost::fireAll(int32_t reason) {
  Vpi& v = Vpi::get();
  v.eachCallback([&](Callback& cb) {
    if (cb.data.reason == reason) fireOne(cb);
  });
}

std::unique_ptr<RunObserver> makeAnalogHost(const Compilation& c, size_t top, AmirDevice* device, int analyses) {
  return std::make_unique<AnalogHost>(c, top, device, analyses);
}

}  // namespace vams::vpi
