// CfgDeps (deps.h): the unknowns each value depends on, and which ddt() is a charge of its nodes.
#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../../../runtime/vams_device.h"
#include "../../../runtime/vams_model.h"
#include "../../../runtime/vams_sim.h"
#include "vams/ir/observers.h"
#include "vams/ir/runtime_calls.h"
#include "card_only.h"
#include "deps.h"

namespace vams::be {

// A flattened body (below) this large is compiled without LLVM's optimisation passes (see unoptimised).
constexpr size_t kLargeBody = 16384;

// A module flattened from a hierarchy of hundreds of instances gets one copy of its computation
// in machine code, not three: eval_nodes_resist calls eval_nodes, and eval_nodes_batch takes its
// instances one after the other through eval_nodes (a batch of whole flattened circuits gains
// little from lanes, and LLVM's time is per instruction). It has a long body and many unknowns; a
// compact model as long has few, and all its kernels: that is what batches and a DC iteration are for.
// By length alone only a body of long runs is one (HiSIMHV: 66,000 instructions in blocks of 7; a
// flattened circuit: 100 and more), or one of more blocks than any compact model has (HiSIMHV: 8,200):
// thousands of instances with an `if` each.
constexpr size_t kFlatBody = 4096, kFlatUnknowns = 64, kHugeBody = 65536, kLongRuns = 32, kFlatBlocks = 16384;

Set CfgDeps::spread(const Set& from) const {
  Set s = from;
  for (uint32_t c : from) s.push_back(c < W ? c + W : c - W);
  std::ranges::sort(s);
  s.erase(std::unique(s.begin(), s.end()), s.end());
  return s;
}

void CfgDeps::findLateProbes(const AmirModule& m) {
  late.assign(probes.size(), 1);
  std::vector<std::vector<uint32_t>> reads(probes.size()), adds(probes.size());
  bool reversed = false;
  for (uint32_t i = 0; i < m.body.insts.size(); ++i) {
    const ir::Inst& in = m.body.insts[i];
    switch (static_cast<AOp>(in.op)) {
      case AOp::FlowProbe:
        if (uint32_t k = probeOf(in.a, in.b, &reversed); k != kNone32) reads[k].push_back(i);
        break;
      case AOp::FlowProbeKeyed:
        if (uint32_t k = probeOfKey(in.a); k != kNone32) reads[k].push_back(i);
        break;
      case AOp::ContribFlow:
        if (uint32_t k = flowOf(in.a, in.b, &reversed) == kNone32 ? probeOf(in.a, in.b, &reversed) : kNone32;
            k != kNone32)
          adds[k].push_back(i);
        break;
      case AOp::ContribKeyed:
        if (uint32_t k = keyedFlow[in.a] == kNone32 && in.b != 0 ? probeOfKey(in.a) : kNone32; k != kNone32)
          adds[k].push_back(i);
        break;
      default: break;
    }
  }
  // Blocks are laid out so that only a loop's back edge goes backwards.
  for (uint32_t k = 0; k < probes.size(); ++k)
    if (!reads[k].empty() && !adds[k].empty() && adds[k].back() > reads[k].front()) late[k] = 0;
  for (uint32_t blk = 0; blk < m.body.blocks.size(); ++blk)
    for (uint32_t p : m.body.blocks[blk].pred) {
      if (p == kNone32 || p < blk) continue;
      const uint32_t from = m.body.blocks[blk].first, to = m.body.blocks[p].first + m.body.blocks[p].count;
      auto inside = [&](const std::vector<uint32_t>& list) {
        return std::ranges::any_of(list, [&](uint32_t i) { return i >= from && i < to; });
      };
      for (uint32_t k = 0; k < probes.size(); ++k)
        if (inside(reads[k]) && inside(adds[k])) late[k] = 0;
    }
}

namespace {

// Which ddt() stay linear up to the contributions they end in (CfgDeps::folded). A site whose value is used otherwise is
// bad; that changes what else is linear, so the body is walked until no site turns bad any more.
class LinearDdts {
 public:
  LinearDdts(const AmirModule& module, const CfgDeps& deps)
      : m(module),
        D(deps),
        insts(module.body.insts),
        cardOnly(module),
        decided(module.body.blocks.size(), -1),
        bad(module.numStates, 0) {}

  // `lin`: per instruction, whether it carries values of good sites linearly.
  void find(std::vector<uint8_t>& folded, std::vector<uint8_t>& lin) {
    do {
      changed = false;
      linear.assign(insts.size(), 0);
      sites.assign(insts.size(), {});
      for (uint32_t i = 0; i < insts.size(); ++i) visit(i);
    } while (changed);
    lin = std::move(linear);
    for (const ir::Inst& in : insts)
      if (static_cast<AOp>(in.op) == AOp::Ddt && in.b < folded.size()) folded[in.b] = !bad[in.b];
  }

 private:
  void visit(uint32_t i) {
    const ir::Inst& in = insts[i];
    if (static_cast<AOp>(in.op) == AOp::Ddt) {
      spoil(in.a);  // ddt of a ddt
      if (in.b < bad.size() && !bad[in.b]) sites[i] = {in.b}, linear[i] = 1;
      return;
    }
    bool any = false;
    eachOperand(in, [&](uint32_t v) { any = any || has(v); });
    if (!any) return;
    if (isContribution(static_cast<AOp>(in.op))) {
      if (!linear[in.c] || !cardRuns(i) || !takesCharge(in)) spoil(in.c);
    } else if (staysLinear(in)) {
      linear[i] = 1;
      for (uint32_t v : {in.a, in.b, in.c})
        if (has(v))
          for (uint32_t s : sites[v])
            if (!std::ranges::contains(sites[i], s)) sites[i].push_back(s);
    } else {
      eachOperand(in, [&](uint32_t v) { spoil(v); });
    }
  }
  bool has(uint32_t v) const { return v != kNone32 && v < sites.size() && !sites[v].empty(); }  // a value of a site
  void spoil(uint32_t v) {  // value v is used where a charge cannot follow it
    if (!has(v)) return;
    for (uint32_t s : sites[v])
      if (!bad[s]) bad[s] = 1, changed = true;
  }
  // Sums, and products and choices with what the card decides.
  bool staysLinear(const ir::Inst& in) {
    auto fits = [&](uint32_t v) {
      return !has(v) || linear[v];
    };
    auto scaled = [&](uint32_t v, uint32_t by) {
      return has(v) && linear[v] && !has(by) && cardOnly(by);
    };
    const bool real = in.type == Type::Real;
    switch (static_cast<AOp>(in.op)) {
      case AOp::Add:
      case AOp::Sub: return real && fits(in.a) && fits(in.b);
      case AOp::Neg: return real && fits(in.a);
      case AOp::Mul: return real && (scaled(in.a, in.b) || scaled(in.b, in.a));
      case AOp::Div: return real && scaled(in.a, in.b);
      case AOp::Select: return !has(in.a) && fits(in.b) && fits(in.c) && cardOnly(in.a);
      default: return false;
    }
  }
  // A charge of the nets, or, where the branch's flow is an unknown, of its branch equation; not into a
  // branch whose flow a probe reads back from the contributions (it sees the current itself).
  bool takesCharge(const ir::Inst& in) const {
    if (D.branchOf(in) != kNone32) return true;
    bool reversed = false;
    switch (static_cast<AOp>(in.op)) {
      case AOp::ContribFlow: return D.probeOf(in.a, in.b, &reversed) == kNone32;
      case AOp::ContribKeyed: return in.b != 0 && D.probeOfKey(in.a) == kNone32;
      default: return false;
    }
  }
  // Whether the card alone decides that the instruction runs.
  bool cardRuns(uint32_t inst) {
    const auto& blocks = m.body.blocks;
    const auto k = std::ranges::upper_bound(blocks, inst, {}, &ir::Block::first) - 1 - blocks.begin();
    int8_t& known = decided[static_cast<size_t>(k)];
    if (known < 0) known = cardOnly.runs(static_cast<uint32_t>(k)) ? 1 : 0;
    return known != 0;
  }

  const AmirModule& m;
  const CfgDeps& D;
  const std::vector<ir::Inst>& insts;
  CardOnly cardOnly;
  std::vector<int8_t> decided;  // per block, -1: not asked yet
  std::vector<uint8_t> bad;     // per site
  bool changed = false;
  std::vector<uint8_t> linear;               // per instruction
  std::vector<std::vector<uint32_t>> sites;  // per instruction: the good sites in its value
};

}  // namespace

void CfgDeps::classifyDdt(const AmirModule& m) {
  folded.assign(m.numStates, 0);
  lin.assign(m.body.insts.size(), 0);
  qdep.assign(m.body.insts.size(), {});
  if (nodes) LinearDdts(m, *this).find(folded, lin);
}

CfgDeps::CfgDeps(const CfgDeps& whole, std::span<const uint32_t> order, const AmirModule& part, bool values)
    : CfgDeps(whole) {
  sourcesOnly = values;
  dep.assign(dep.size(), {});
  qdep.assign(qdep.size(), {});
  memDep.assign(part.memory.size(), {});
  std::vector<uint8_t> carries;
  for (uint32_t v = 0; v < part.memory.size(); ++v) carries.push_back(whole.carries_[order.empty() ? v : order[v]]);
  carries_ = std::move(carries);
  for (std::vector<Set>* sets : {&probeDep, &branchDep, &branchQ, &chargeDep}) sets->assign(sets->size(), {});
  propagate(part);
}

CfgDeps::CfgDeps(const AmirModule& m, bool nodeForm, bool smallSignal, bool values) : nodes(nodeForm), ss(smallSignal) {
  const auto& insts = m.body.insts;
  nets = static_cast<uint32_t>(m.nets.size());
  flows = static_cast<uint32_t>(m.flows.size());
  for (const AmirModule::FlowBranch& f : m.flows) {
    if (!f.port) flowAt.try_emplace(std::minmax(f.pos, f.neg), static_cast<uint32_t>(flowList.size()));
    flowList.emplace_back(f.pos, f.neg);
  }
  keyedProbe.assign(m.keyed.size(), kNone32);
  for (const AmirModule::KeyedBranch& kb : m.keyed) keyedFlow.push_back(kb.flow);
  for (const ir::Inst& in : insts)  // the probed branches, in the interpreter's order (AmirMachine's constructor)
    if (static_cast<AOp>(in.op) == AOp::FlowProbe) {
      if (probeAt.try_emplace(std::minmax(in.a, in.b), static_cast<uint32_t>(probes.size())).second)
        probes.emplace_back(in.a, in.b);
    } else if (static_cast<AOp>(in.op) == AOp::FlowProbeKeyed) {
      if (keyedProbe[in.a] == kNone32)
        keyedProbe[in.a] = static_cast<uint32_t>(probes.size()),
        probes.emplace_back(m.keyed[in.a].pos, m.keyed[in.a].neg);
    }
  implicitOf.assign(m.numStates, kNone32);
  classifyDdt(m);
  if (nodes)
    for (const ir::Inst& in : insts)
      if (static_cast<AOp>(in.op) == AOp::Ddt && in.b < implicitOf.size() && implicitOf[in.b] == kNone32 &&
          !folded[in.b])
        implicitOf[in.b] = implicit++;
  unknowns = nets + flows + implicit;
  W = unknowns + 1;
  auxOf.assign(insts.size(), kNone32);
  if (nodes)
    for (uint32_t i = 0; i < insts.size(); ++i) {
      const ir::Inst& in = insts[i];
      Builtin b = static_cast<Builtin>(in.a);
      AOp op = static_cast<AOp>(in.op);
      if (op == AOp::CallOp && b == Builtin::Limit)
        aux.push_back({Aux::Limit, i, numLimits++});
      else if (op == AOp::CallN && (b == Builtin::WhiteNoise || b == Builtin::FlickerNoise))
        aux.push_back({Aux::Noise, i, numNoise++});
      else if (op == AOp::CallN && b == Builtin::AcStim)
        aux.push_back({Aux::Ac, i, numAc++});
      else if (op == AOp::CallOp && b == Builtin::Absdelay)
        aux.push_back({Aux::Dyn, i, numDyn++});
      else
        continue;
      auxOf[i] = unknowns + static_cast<uint32_t>(aux.size() - 1);
    }
  dep.assign(insts.size(), {});
  memDep.assign(m.memory.size(), {});
  probeDep.assign(probes.size(), {});
  findLateProbes(m);
  branchDep.assign(flows, {});
  branchQ.assign(flows, {});
  branchHasQ.assign(flows, 0);
  chargeDep.assign(implicit, {});
  if (values) return;
  // A cell that is only read before the evaluation writes it (an output variable, the value of the last
  // accepted point) never gives a derivative back: no tangents are kept for it.
  carries_.assign(m.memory.size(), 0);
  std::vector<uint8_t> written(m.memory.size(), 0);
  const bool once = !m.body.blocks.empty() && m.body.blocks[0].pred[0] == kNone32;
  for (uint32_t i = 0; i < insts.size(); ++i) {
    const AOp op = static_cast<AOp>(insts[i].op);
    if (op == AOp::Store) written[insts[i].a] = 1;
    if (op == AOp::Load && (written[insts[i].a] || !once || i >= m.body.blocks[0].count)) carries_[insts[i].a] = 1;
  }
  propagate(m);
}

uint32_t CfgDeps::numberAt(const std::map<std::pair<uint32_t, uint32_t>, uint32_t>& at,
                           const std::vector<std::pair<uint32_t, uint32_t>>& list, uint32_t pos, uint32_t neg,
                           bool* reversed) {
  const auto found = at.find(std::minmax(pos, neg));
  if (found == at.end()) return kNone32;
  *reversed = list[found->second] != std::pair(pos, neg);
  return found->second;
}

uint32_t CfgDeps::branchOf(const ir::Inst& in) const {
  bool reversed = false;
  switch (static_cast<AOp>(in.op)) {
    case AOp::ContribFlow:
    case AOp::ContribPotential:
    case AOp::ContribIndirect: return flowOf(in.a, in.b, &reversed);
    case AOp::ContribKeyed: return keyedFlow[in.a];
    default: return kNone32;
  }
}

bool CfgDeps::rule(const AmirModule& m, uint32_t i) {
  const ir::Inst& in = m.body.insts[i];
  bool linChanged = false;
  if (nodes && lin[i] && static_cast<AOp>(in.op) != AOp::Ddt)  // the charge of a linear combination: its terms'
    for (uint32_t v : {in.a, in.b, in.c})
      if (v != kNone32 && v < qdep.size() && v != i)
        linChanged |= unite(qdep[i], qdep[v]);  // Add, Sub, Neg, Mul, Div, Select: value operands
  if (uint32_t k = nodes ? branchOf(in) : kNone32; k != kNone32 && lin[in.c]) {
    branchHasQ[k] = 1;
    linChanged |= unite(branchQ[k], qdep[in.c]);
  }
  return ruleValue(m, i) || linChanged;
}

bool CfgDeps::ruleValue(const AmirModule& m, uint32_t i) {
  const ir::Inst& in = m.body.insts[i];
  const bool real = in.type == Type::Real;
  Set& d = dep[i];
  auto from = [&](uint32_t v) {
    return v != kNone32 && v < dep.size() && unite(d, dep[v]);
  };
  auto fromBoth = [&](uint32_t v, uint32_t w) {
    const bool first = from(v);
    return from(w) || first;
  };
  switch (static_cast<AOp>(in.op)) {
    case AOp::Phi: return fromBoth(in.a, in.b);
    case AOp::Potential: {
      Set s;
      for (uint32_t n : {in.a, in.b})
        if (n != kNone32 && n < nets) s.push_back(n);
      std::ranges::sort(s);
      s.erase(std::unique(s.begin(), s.end()), s.end());
      return !sourcesOnly && unite(d, s);
    }
    case AOp::Ddt: return !sourcesOnly && ruleDdt(i, in);
    case AOp::Neg:
    case AOp::IntToReal: return from(in.a);
    case AOp::Add:
    case AOp::Sub:
    case AOp::Mul:
    case AOp::Div:
    case AOp::Mod:
    case AOp::Pow: return real && fromBoth(in.a, in.b);  // integer arithmetic carries no derivative
    case AOp::Select: return fromBoth(in.b, in.c);
    case AOp::Call: return real && fromBoth(in.b, in.c);
    case AOp::CallN: return ruleFunction(m, i, in);
    case AOp::CallOp: return ruleOperator(m, i, in);
    case AOp::Arg: return from(in.a);
    case AOp::Turn: return !sourcesOnly && !dep[in.a].empty() && unite(d, Set{in.c});
    case AOp::FlowUnknown: return !sourcesOnly && unite(d, Set{nets + in.a});
    case AOp::FlowProbe: {
      bool reversed = false;
      uint32_t k = probeOf(in.a, in.b, &reversed);
      return k == kNone32 ? false : unite(d, probeDep[k]);
    }
    case AOp::FlowProbeKeyed: {
      uint32_t k = probeOfKey(in.a);
      return k == kNone32 ? false : unite(d, probeDep[k]);
    }
    case AOp::Load: return unite(d, memDep[in.a]);
    case AOp::Store: return carries_[in.a] && unite(memDep[in.a], dep[in.c]);
    case AOp::ContribFlow:
    case AOp::ContribPotential:
    case AOp::ContribIndirect:
    case AOp::ContribKeyed: return ruleContribution(in);
    // No derivative: constants, parameters, piecewise-constant results, effects.
    case AOp::Br:
    case AOp::CondBr:
    case AOp::Ret:
    case AOp::Const:
    case AOp::Param:
    case AOp::SysQuery:
    case AOp::LogNot:
    case AOp::BitNot:
    case AOp::RealToInt:
    case AOp::CmpLt:
    case AOp::CmpLe:
    case AOp::CmpGt:
    case AOp::CmpGe:
    case AOp::CmpEq:
    case AOp::CmpNe:
    case AOp::LogAnd:
    case AOp::LogOr:
    case AOp::BitAnd:
    case AOp::BitOr:
    case AOp::BitXor:
    case AOp::JacResist:
    case AOp::JacReact:
    case AOp::SysTask:
    case AOp::ParamIn:  // set-up code only (AmirModule::setup), never in a main body
    case AOp::ParamSet:
    case AOp::ParamCheck:
    case AOp::Shl:  // Type::Long: integers, no derivative
    case AOp::LShr:
    case AOp::AShr:
    case AOp::UDiv:
    case AOp::UMod:
    case AOp::Cvt:
    case AOp::Bitcast:
    case AOp::Same:
    case AOp::Count_:
    case AOp::None_: return false;
  }
  return false;
}

bool CfgDeps::ruleDdt(uint32_t i, const ir::Inst& in) {
  if (!nodes && ss) return unite(dep[i], spread(dep[in.a]));  // j omega times the operand
  if (!nodes) return unite(dep[i], dep[in.a]);
  if (in.b < folded.size() && folded[in.b]) return unite(qdep[i], dep[in.a]);  // reads as 0; its quantity is a charge
  const uint32_t k = in.b < implicitOf.size() ? implicitOf[in.b] : kNone32;
  if (k == kNone32) return false;
  const bool value = unite(dep[i], Set{nets + flows + k});
  return unite(chargeDep[k], dep[in.a]) || value;
}

bool CfgDeps::ruleArguments(const AmirModule& m, uint32_t i, const ir::Inst& in) {
  bool changed = false;
  for (uint32_t c = in.b; c != kNone32; c = m.body.insts[c].b) changed |= unite(dep[i], dep[c]);
  return changed;
}

bool CfgDeps::ruleFunction(const AmirModule& m, uint32_t i, const ir::Inst& in) {
  const Builtin f = static_cast<Builtin>(in.a);
  if (auxOf[i] != kNone32)
    return unite(dep[i], Set{auxOf[i]});  // a small-signal source: 0, a unit tangent along its column
  if (f == Builtin::AcStim) {
    if (ss) return unite(dep[i], Set{unknowns, W + unknowns});              // its phasor, in the stimulus column
    const uint32_t mag = in.b == kNone32 ? kNone32 : m.body.insts[in.b].b;  // point form: mag cos(phase), along mag
    return mag != kNone32 && unite(dep[i], dep[mag]);
  }
  return in.type == Type::Real && isPureMath(f) && ruleArguments(m, i, in);
}

// An operator: sum of partials times the arguments' tangents.
bool CfgDeps::ruleOperator(const AmirModule& m, uint32_t i, const ir::Inst& in) {
  const Builtin f = static_cast<Builtin>(in.a);
  bool changed = false;
  if (auxOf[i] != kNone32) {
    changed = unite(dep[i], Set{auxOf[i]});  // its own column, and ...
    if (aux[auxOf[i] - unknowns].kind != Aux::Limit)
      return ruleArguments(m, i, in) || changed;                      // absdelay: all of them
    return (in.b != kNone32 && unite(dep[i], dep[in.b])) || changed;  // $limit: the access
  }
  if (!runtimeOp(f).fn && f != Builtin::TableModel) return false;
  if (ss && acOpOf(f) != VAMS_AC_NONE && in.b != kNone32)
    changed = unite(dep[i], spread(dep[in.b]));  // a complex gain on argument 0
  return ruleArguments(m, i, in) || changed;
}

// Into the branch's equation if its flow is an unknown, else into its nets, and what a probe of the branch reads.
bool CfgDeps::ruleContribution(const ir::Inst& in) {
  if (const uint32_t k = branchOf(in); k != kNone32) return unite(branchDep[k], dep[in.c]);
  const AOp op = static_cast<AOp>(in.op);
  bool reversed = false;
  uint32_t k = kNone32;
  if (op == AOp::ContribFlow) k = probeOf(in.a, in.b, &reversed);
  if (op == AOp::ContribKeyed && in.b != 0) k = probeOfKey(in.a);
  return k != kNone32 && unite(probeDep[k], dep[in.c]);
}

bool skippable(AOp op) {
  switch (op) {
    case AOp::Phi:
    case AOp::Const:
    case AOp::Param:
    case AOp::Potential:
    case AOp::SysQuery:
    case AOp::Neg:
    case AOp::LogNot:
    case AOp::BitNot:
    case AOp::IntToReal:
    case AOp::RealToInt:
    case AOp::Add:
    case AOp::Sub:
    case AOp::Mul:
    case AOp::Div:
    case AOp::Mod:
    case AOp::Pow:
    case AOp::CmpLt:
    case AOp::CmpLe:
    case AOp::CmpGt:
    case AOp::CmpGe:
    case AOp::CmpEq:
    case AOp::CmpNe:
    case AOp::LogAnd:
    case AOp::LogOr:
    case AOp::BitAnd:
    case AOp::BitOr:
    case AOp::BitXor:
    case AOp::Select:
    case AOp::Call:
    case AOp::Arg:
    case AOp::Shl:
    case AOp::LShr:
    case AOp::AShr:
    case AOp::UDiv:
    case AOp::UMod:
    case AOp::Cvt:
    case AOp::Bitcast: return true;
    default: return false;
  }
}

size_t bodySize(const AmirModule& m) {
  return static_cast<size_t>(std::ranges::count_if(m.body.insts, [](const ir::Inst& in) {
    return !(in.flags & ir::kTangent) && static_cast<AOp>(in.op) != AOp::JacResist &&
           static_cast<AOp>(in.op) != AOp::JacReact;
  }));
}

bool flattened(const AmirModule& m) {
  return m.body.blocks.size() > kFlatBlocks ||
         (m.body.insts.size() > kHugeBody && m.body.insts.size() > kLongRuns * m.body.blocks.size()) ||
         (m.body.insts.size() > kFlatBody && m.nets.size() + m.flows.size() > kFlatUnknowns);
}

bool unwieldy(const AmirModule& m) {
  return m.body.insts.size() > kLargeBody && flattened(m);
}

bool unite(Set& into, const Set& from) {
  if (from.empty()) return false;
  size_t before = into.size();
  Set merged;
  merged.reserve(into.size() + from.size());
  std::ranges::set_union(into, from, std::back_inserter(merged));
  if (merged.size() == before) return false;
  into = std::move(merged);
  return true;
}

bool isZeroConstant(const AmirModule& m, uint32_t value) {
  const ir::Inst& v = m.body.insts[value];
  return static_cast<AOp>(v.op) == AOp::Const && v.type != Type::String && m.consts[v.a] == 0.0;
}

bool plainLoad(const AmirModule& m, const ir::Inst& in) {
  return in.b == kNone32 && m.memory[in.a].count == 1 && m.memory[in.a].type != Type::String;
}

uint32_t stringCellsOf(const AmirModule& m) {
  uint32_t n = 0;
  for (const AmirModule::MemoryVar& mv : m.memory)
    if (mv.type == Type::String) n += mv.count;
  return n;
}

std::vector<uint32_t> stringCellOf(const AmirModule& m) {
  std::vector<uint32_t> at;
  uint32_t n = 0;
  for (const AmirModule::MemoryVar& mv : m.memory) {
    at.push_back(mv.type == Type::String ? n : kNone32);
    if (mv.type == Type::String) n += mv.count;
  }
  return at;
}

uint32_t acOpOf(Builtin b) {
  switch (b) {
    case Builtin::Idt:
    case Builtin::Idtmod: return VAMS_AC_IDTMOD;
    case Builtin::Absdelay: return VAMS_AC_ABSDELAY;
    case Builtin::LaplaceZp: return VAMS_AC_LAPLACE_ZP;
    case Builtin::LaplaceZd: return VAMS_AC_LAPLACE_ZD;
    case Builtin::LaplaceNp: return VAMS_AC_LAPLACE_NP;
    case Builtin::LaplaceNd: return VAMS_AC_LAPLACE_ND;
    case Builtin::ZiZp: return VAMS_AC_ZI_ZP;
    case Builtin::ZiZd: return VAMS_AC_ZI_ZD;
    case Builtin::ZiNp: return VAMS_AC_ZI_NP;
    case Builtin::ZiNd: return VAMS_AC_ZI_ND;
    default: return VAMS_AC_NONE;
  }
}

std::vector<uint32_t> argCellsOf(const AmirModule& m, const ir::Inst& in) {
  std::vector<uint32_t> cells;
  for (uint32_t cell = in.b; cell != kNone32 && cell < m.body.insts.size(); cell = m.body.insts[cell].b)
    cells.push_back(cell);
  return cells;
}

std::optional<std::string> constantText(const AmirModule& m, uint32_t cell) {
  const ir::Inst& a = m.body.insts[cell];
  if (a.a == kNone32) return std::nullopt;
  const ir::Inst& v = m.body.insts[a.a];
  if (static_cast<AOp>(v.op) != AOp::Const || v.type != Type::String) return std::nullopt;
  size_t k = static_cast<size_t>(m.consts[v.a]);
  return k < m.strings.size() ? std::optional<std::string>(m.strings[k]) : std::nullopt;
}

uint32_t limitKind(std::string_view f) {
  if (f == "pnjlim") return VAMS_LIM_PNJLIM;
  if (f == "fetlim") return VAMS_LIM_FETLIM;
  if (f == "vdslim" || f == "limvds") return VAMS_LIM_LIMVDS;  // LRM Table E.2 names it vdslim, SPICE limvds
  if (f == "limitlog") return VAMS_LIM_LIMITLOG;
  return VAMS_LIM_NONE;
}

std::pair<uint32_t, uint32_t> sourceRows(const AmirModule& m, const CfgDeps& D, const ir::Inst& in) {
  bool reversed = false;
  switch (static_cast<AOp>(in.op)) {
    case AOp::ContribKeyed: {  // a keyed branch (LRM 3.12): its flow unknown's equation, or its nets
      const AmirModule::KeyedBranch& kb = m.keyed[in.a];
      if (D.isDirect(kb.flow)) return {m.flows[kb.flow].pos, m.flows[kb.flow].neg};
      if (kb.flow != kNone32) return {D.nets + kb.flow, kNone32};
      return {kb.pos, kb.neg};
    }
    case AOp::ContribIndirect:  // always the equation of the branch's flow unknown
      if (uint32_t k = D.flowOf(in.a, in.b, &reversed); k != kNone32) return {D.nets + k, kNone32};
      return {kNone32, kNone32};
    default: break;
  }
  if (uint32_t k = D.flowOf(in.a, in.b, &reversed); k != kNone32) {
    if (D.isDirect(k)) return {m.flows[k].pos, m.flows[k].neg};
    return {D.nets + k, kNone32};
  }
  return {in.a, in.b};
}

bool isContribution(AOp op) {
  return op == AOp::ContribFlow || op == AOp::ContribPotential || op == AOp::ContribKeyed || op == AOp::ContribIndirect;
}

SourceIndex::SourceIndex(const std::vector<NodeTable::Source>& list) {
  for (uint32_t k = 0; k < list.size(); ++k) add(list[k], k);
}
void SourceIndex::add(const NodeTable::Source& source, uint32_t number) {
  if (source.site >= bySite_.size()) bySite_.resize(source.site + 1);
  bySite_[source.site].push_back({source.pos, source.neg, number});
}
std::span<const SourceIndex::Place> SourceIndex::of(uint32_t site) const {
  return site < bySite_.size() ? std::span<const Place>(bySite_[site]) : std::span<const Place>();
}
uint32_t SourceIndex::find(uint32_t site, uint32_t pos, uint32_t neg, bool* reversed) const {
  for (const Place& p : of(site)) {
    if (p.pos == pos && p.neg == neg) return *reversed = false, p.number;
    if (p.pos == neg && p.neg == pos) return *reversed = true, p.number;
  }
  return kNone32;
}

uint32_t stringCells(const AmirModule& m) {
  return stringCellsOf(m);
}

uint32_t cfgPointState(const AmirModule& m) {
  return m.memoryCells() + (m.numStates != 0 ? m.numStates + 1 : 0) + stringCellsOf(m);
}

}  // namespace vams::be
