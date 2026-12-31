// The plan of the set-up (SetupPlan, setup_plan.h): what is computed once per card, and in which cells of the cache it stands.
// Start at planSetup().
#include <algorithm>
#include <array>
#include <functional>
#include <map>
#include <ranges>
#include <utility>
#include <vector>

#include "../../ir/domain.h"
#include "card_only.h"
#include "setup_plan.h"

namespace vams::be {

void SetupPlan::number(const std::vector<uint8_t>* first, const std::vector<uint8_t>* own) {
  std::array<std::vector<uint32_t>, 2> cells, flags;
  for (uint32_t i = 0; i < slot.size(); ++i)
    if (slot[i] != kNone32 || reciprocalOf(i) != kNone32)
      (slot[i] != kNone32 && bit[i] ? flags : cells)[own && (*own)[i]].push_back(i);
  if (wantsNarrow) flags[own != nullptr].insert(flags[own != nullptr].begin(), kNone32);
  auto later = [&](uint32_t i) {
    return i == kNone32 ? 0 : (first && !(*first)[i] ? 2 : 0) + (!usual.empty() && !usual[i]);
  };
  bits = count = 0;
  wordCells.clear();
  for (int part = 0; part < 2; ++part) {
    std::ranges::stable_sort(flags[part], {}, later);
    std::ranges::stable_sort(cells[part], {}, [&](uint32_t i) { return std::pair(later(i), depth[i]); });
    for (uint32_t k = 0; k < flags[part].size(); ++k) {
      if (k % 64 == 0) wordCells.push_back(count++);
      (flags[part][k] == kNone32 ? narrow : slot[flags[part][k]]) = 64 * wordCells.back() + k % 64;
    }
    if (part == (own ? 1 : 0))
      for (uint32_t k = 0; k < entries.size(); ++k)
        entries[k].cell = entries[k].same == k ? count++ : entries[entries[k].same].cell;
    for (uint32_t i : cells[part]) {
      if (slot[i] != kNone32) slot[i] = count++;
      if (reciprocalOf(i) != kNone32) reciprocal[i] = count++;
      if (i < slope.size() && slope[i] != kNone32) slope[i] = count++;
    }
    bits += static_cast<uint32_t>(flags[part].size());
    if (pivot != kNone32 && part == (own ? 1 : 0)) zeros = count++;
    if (part == 0) card = own ? count : 0;
  }
  words = static_cast<uint32_t>(wordCells.size());
  if (card == count) card = 0;
}

void EntryTimes::tell(NodeTable& t) const {
  t.constResist = t.constReact = true;
  for (NodeEntry& e : t.entries) {
    if (const auto k = of.find({false, e.row, e.col}); e.resist && k != of.end()) e.resistTime = k->second;
    if (const auto k = of.find({true, e.row, e.col}); e.react && k != of.end()) e.reactTime = k->second;
    t.constResist = t.constResist && !(e.resist && e.resistTime == BindingTime::Bias);
    t.constReact = t.constReact && !(e.react && e.reactTime == BindingTime::Bias);
  }
}

namespace {

// The body's values with every parameter at its default, where they follow from that.
struct UsualValues {
  const AmirModule& m;
  const SetupPlan& p;
  std::vector<double> v;
  std::vector<uint8_t> known;

  UsualValues(const AmirModule& module, const SetupPlan& plan)
      : m(module), p(plan), v(module.body.insts.size(), 0.0), known(module.body.insts.size(), 0) {}
  void set(uint32_t i, double x) { v[i] = x, known[i] = 1; }
  void copy(uint32_t i, uint32_t from) {
    if (known[from]) set(i, v[from]);
  }
  void visit(uint32_t i);
  void phi(uint32_t i, const ir::Inst& in);
};

void UsualValues::visit(uint32_t i) {
  const ir::Inst& in = m.body.insts[i];
  const AOp op = static_cast<AOp>(in.op);
  auto has = [&](uint32_t k) {
    return k < i && known[k];
  };
  switch (op) {
    case AOp::Const:
      if (in.type != Type::String) set(i, m.consts[in.a]);
      break;
    case AOp::Param:
      if (in.type != Type::String && in.a < m.paramDefaults.size()) set(i, m.paramDefaults[in.a]);
      break;
    case AOp::SysQuery:
      if (static_cast<Builtin>(in.a) == Builtin::Temperature)
        set(i, 300.15);
      else if (static_cast<Builtin>(in.a) == Builtin::Vt)
        set(i, kBoltzmann * 300.15 / kCharge);
      break;
    case AOp::Potential:
      if (p.isWarm(i)) set(i, 0.0);
      break;
    case AOp::Phi: return phi(i, in);
    case AOp::Select:
      if (has(in.a) && has(v[in.a] != 0.0 ? in.b : in.c)) set(i, v[v[in.a] != 0.0 ? in.b : in.c]);
      break;
    case AOp::LogAnd:  // one side may be enough
      if ((has(in.a) && v[in.a] == 0.0) || (has(in.b) && v[in.b] == 0.0))
        set(i, 0.0);
      else if (has(in.a) && has(in.b))
        set(i, 1.0);
      break;
    case AOp::LogOr:
      if ((has(in.a) && v[in.a] != 0.0) || (has(in.b) && v[in.b] != 0.0))
        set(i, 1.0);
      else if (has(in.a) && has(in.b))
        set(i, 0.0);
      break;
    case AOp::Neg:
    case AOp::LogNot:
    case AOp::BitNot:
    case AOp::IntToReal:
    case AOp::RealToInt:
      if (has(in.a)) set(i, evalArith(op, in.type, v[in.a], 0.0));
      break;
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
      if (has(in.a) && has(in.b) && m.body.insts[in.a].type != Type::Long && m.body.insts[in.b].type != Type::Long &&
          m.body.insts[in.a].type != Type::String)
        set(i, evalArith(op, in.type, v[in.a], v[in.b]));
      break;
    case AOp::Call:
      if (has(in.b) && (in.c == kNone32 || has(in.c)))
        set(i, evalBuiltin(static_cast<Builtin>(in.a), v[in.b], in.c == kNone32 ? 0.0 : v[in.c]));
      break;
    case AOp::CallN:
      if (const Builtin f = static_cast<Builtin>(in.a); f == Builtin::ParamGiven)
        set(i, 0.0);
      else if (f == Builtin::PortConnected || f == Builtin::Mfactor)
        set(i, 1.0);
      break;
    default: break;  // not known
  }
}

void UsualValues::phi(uint32_t i, const ir::Inst& in) {
  if (!p.is[i] && !p.isWarm(i)) return;
  const uint32_t cond = p.decides[i];
  uint32_t from = in.a != kNone32 ? in.a : in.b;
  if (cond != kNone32) {
    if (cond >= i || !known[cond]) return;
    from = (v[cond] != 0.0) == (p.whenTrue[i] != 0) ? in.b : in.a;
  }
  if (from < i) copy(i, from);
}

}  // namespace

void defaultCard(const AmirModule& m, SetupPlan& p) {
  const uint32_t n = static_cast<uint32_t>(m.body.insts.size());
  p.likely.assign(n, 0);
  UsualValues usual(m, p);
  for (uint32_t i = 0; i < n; ++i) {
    const ir::Inst& in = m.body.insts[i];
    usual.visit(i);
    if (static_cast<AOp>(in.op) == AOp::CondBr && usual.known[in.a]) p.likely[i] = usual.v[in.a] != 0.0 ? 1 : 2;
  }
  p.usualValue = std::move(usual.v), p.usualKnown = std::move(usual.known);
}

void usualCells(const AmirModule& m, SetupPlan& p) {
  const ir::Body& body = m.body;
  std::vector<uint8_t> reached(body.blocks.size(), 0);
  std::vector<uint32_t> work{0};
  std::vector<std::vector<uint32_t>> next(body.blocks.size());
  for (uint32_t k = 0; k < body.blocks.size(); ++k)
    for (uint32_t from : body.blocks[k].pred)
      if (from != kNone32) next[from].push_back(k);
  reached[0] = 1;
  while (!work.empty()) {
    const uint32_t k = work.back();
    work.pop_back();
    const uint32_t last = body.blocks[k].first + body.blocks[k].count - 1;
    const ir::Inst& in = body.insts[last];
    const uint8_t way = static_cast<AOp>(in.op) == AOp::CondBr ? p.likely[last] : 0;
    for (uint32_t to : next[k])
      if (!reached[to] && (way == 0 || to == (way == 1 ? in.b : in.c))) reached[to] = 1, work.push_back(to);
  }
  p.usual.assign(body.insts.size(), 0);
  for (uint32_t k = 0; k < body.blocks.size(); ++k) {
    if (!reached[k]) continue;
    for (uint32_t i = body.blocks[k].first; i < body.blocks[k].first + body.blocks[k].count; ++i) {
      if (p.is[i] || p.isWarm(i)) continue;
      const ir::Inst& in = body.insts[i];
      eachOperand(in, [&](uint32_t v) { p.usual[v] = 1; });
      if (static_cast<AOp>(in.op) == AOp::CallN || static_cast<AOp>(in.op) == AOp::CallOp)
        for (uint32_t c = in.b; c != kNone32 && c < body.insts.size(); c = body.insts[c].b)
          if (body.insts[c].a != kNone32) p.usual[body.insts[c].a] = 1;
    }
  }
}

std::vector<uint8_t> dependsOn(const AmirModule& m, const SetupPlan& p, const std::vector<uint8_t>& params) {
  const uint32_t n = static_cast<uint32_t>(m.body.insts.size());
  std::vector<uint8_t> is(n, 0);
  for (uint32_t i = 0; i < n; ++i) {  // operands come first
    if (!p.is[i] && !p.atStart[i] && !p.isWarm(i)) continue;
    if (static_cast<AOp>(m.body.insts[i].op) == AOp::Load) continue;
    const ir::Inst& in = m.body.insts[i];
    const AOp op = static_cast<AOp>(in.op);
    eachOperand(in, [&](uint32_t v) { is[i] |= is[v]; });
    if (p.decides[i] != kNone32) is[i] |= is[p.decides[i]];
    if (op == AOp::Param) is[i] = params[in.a];
    if (op != AOp::CallN) continue;
    for (uint32_t c = in.b; c != kNone32; c = m.body.insts[c].b) is[i] |= is[c];
    const Builtin f = static_cast<Builtin>(in.a);
    if (f == Builtin::PortConnected || f == Builtin::Mfactor) is[i] = 1;
    if (f == Builtin::ParamGiven)
      if (const uint32_t k = constantIndex(m, in); k >= params.size() || params[k]) is[i] = 1;
  }
  return is;
}

std::vector<uint32_t> blocksOf(const ir::Body& body) {
  std::vector<uint32_t> of(body.insts.size(), 0);
  for (uint32_t k = 0; k < body.blocks.size(); ++k)
    for (uint32_t i = body.blocks[k].first; i < body.blocks[k].first + body.blocks[k].count; ++i) of[i] = k;
  return of;
}

std::vector<uint8_t> looseValues(const AmirModule& m, const std::vector<uint32_t>& blockOf, const ir::Dominators& dom) {
  const ir::Body& body = m.body;
  const uint32_t n = static_cast<uint32_t>(body.insts.size());
  std::vector<uint8_t> loose(n, 0);
  for (uint32_t i = 0; i < n; ++i) {
    const ir::Inst& in = body.insts[i];
    if (in.op == ir::kOpPhi) {
      const ir::Block& blk = body.blocks[blockOf[i]];
      if (blk.pred[0] != kNone32 && in.a < n && !dom.dominates(blockOf[in.a], blk.pred[0])) loose[in.a] = 1;
      if (blk.pred[1] != kNone32 && in.b < n && !dom.dominates(blockOf[in.b], blk.pred[1])) loose[in.b] = 1;
      continue;
    }
    auto read = [&](uint32_t v) {
      if (v < n && (!dom.dominates(blockOf[v], blockOf[i]) || (blockOf[v] == blockOf[i] && v >= i))) loose[v] = 1;
    };
    eachOperand(in, read);
  }
  return loose;
}

namespace {

// planSetup, step by step.
class SetupPlanner {
 public:
  SetupPlanner(const AmirModule& module, const CfgDeps& of, const PlanOptions& options)
      : m(module), deps(of), o(options), settled(options.settled) {
    p.settled = settled;
    p.is.assign(n, 0), p.atStart.assign(n, 0), p.likely.assign(n, 0);
    p.decides.assign(n, kNone32), p.whenTrue.assign(n, 0);
    p.slot.assign(n, kNone32), p.bit.assign(n, o.packed), p.needed.assign(n, 0);
  }

  // False: the values that follow from a potential save less than their cells cost; to be planned without them.
  bool plan() {
    findSetupTime();
    if (o.warmth) choosePivot();
    whatTheKernelsRead();
    whatTheWarmKernelReads();
    if (o.warmth > 1 && !warmthPays()) return false;
    divisorsOnceInverted();
    giveCells();
    return true;
  }
  SetupPlan p;

 private:
  AOp opOf(uint32_t v) const { return static_cast<AOp>(body.insts[v].op); }
  int side(const ir::Inst& branch, uint32_t d, uint32_t B, uint32_t from) const;
  bool known(uint32_t v, uint32_t before, bool start) const {
    return v < before && (p.is[v] || (start && p.atStart[v]) || (warming && (*warming)[v]));
  }
  bool computable(uint32_t i, bool atStart);
  bool computablePhi(uint32_t i, bool atStart);
  void findSetupTime();
  void choosePivot();
  void whatTheKernelsRead();
  void whatTheWarmKernelReads();
  bool warmthPays() const;
  void divisorsOnceInverted();
  void giveCells();
  void whatTheSetupComputes(std::vector<uint32_t> work);

  uint32_t costOf(uint32_t i) const { return opOf(i) == AOp::Call || opOf(i) == AOp::Pow ? 20u : 1u; }  // in additions
  // Cheaper to compute than to read; the kernel's reads of the card go to the cache as well if asked for: they are few of
  // its row's lines.
  bool cheap(uint32_t v) const {
    const ir::Inst& in = body.insts[v];
    if (opOf(v) == AOp::Param) return !o.cardCells || in.type == Type::String;
    return opOf(v) == AOp::Const || (opOf(v) == AOp::SysQuery && static_cast<Builtin>(in.a) == Builtin::Temperature);
  }
  static bool testsOnly(const ir::Inst& in,
                        uint32_t v) {  // whether 0 or not is all `in` wants to know of its operand v
    const AOp op = static_cast<AOp>(in.op);
    return op == AOp::LogAnd || op == AOp::LogOr ||
           ((op == AOp::CondBr || op == AOp::Select) && v == in.a && v != in.b && v != in.c);
  }

  const AmirModule& m;
  const CfgDeps& deps;
  const PlanOptions& o;
  const std::vector<uint8_t>& settled;
  const ir::Body& body = m.body;
  const uint32_t n = static_cast<uint32_t>(body.insts.size()), nb = static_cast<uint32_t>(body.blocks.size());
  const std::vector<uint32_t> blockOf = blocksOf(body);
  const ir::Dominators dom{body, false};
  const std::vector<uint8_t> loose = looseValues(m, blockOf, dom);  // none of these
  const std::vector<uint8_t> byTheCard = o.shared ? blocksOfTheCard(m) : std::vector<uint8_t>();
  const std::vector<uint8_t>* warming = nullptr;  // the values that follow from a potential besides (choosePivot)
  std::vector<uint8_t> seen = std::vector<uint8_t>(n, 0);                // a kernel reads it
  std::vector<uint32_t> blockDepth = std::vector<uint32_t>(n, kNone32);  // SetupPlan::depth
  std::vector<uint32_t> warmCells;                                       // the warm values with a cell
};

// The side of the branch at the end of block d that leads to B through its predecessor `from`: 1 true, 0 false, -1 unknown.
int SetupPlanner::side(const ir::Inst& branch, uint32_t d, uint32_t B, uint32_t from) const {
  if (from == d) return branch.b == B ? 1 : 0;
  for (uint32_t way : {branch.b, branch.c}) {
    const ir::Block& w = body.blocks[way];
    const bool only = (w.pred[0] == d && w.pred[1] == kNone32) || (w.pred[1] == d && w.pred[0] == kNone32);
    if (way != B && only && dom.dominates(way, from)) return way == branch.b ? 1 : 0;
  }
  return -1;
}

bool SetupPlanner::computablePhi(uint32_t i, bool atStart) {
  const ir::Inst& in = body.insts[i];
  const uint32_t B = blockOf[i], p0 = body.blocks[B].pred[0], p1 = body.blocks[B].pred[1];
  auto isKnown = [&](uint32_t v) {
    return known(v, i, atStart);
  };
  if (!settled.empty() && settled[i] && in.a < i && (p.is[in.a] || p.atStart[in.a])) return true;
  if (p0 == kNone32) return p1 != kNone32 && isKnown(in.b) && p1 < B && in.a == kNone32;
  if (p0 == p1) return false;
  if (p1 == kNone32) return isKnown(in.a) && p0 < B;
  const uint32_t d = dom.idom[B];
  if (p0 >= B || p1 >= B || !isKnown(in.a) || !isKnown(in.b) || d >= nb || d == B || body.blocks[d].count == 0)
    return false;
  const ir::Inst& branch = body.insts[body.blocks[d].first + body.blocks[d].count - 1];
  if (static_cast<AOp>(branch.op) != AOp::CondBr || branch.b == branch.c || !isKnown(branch.a)) return false;
  const int s0 = side(branch, d, B, p0), s1 = side(branch, d, B, p1);
  if (s0 < 0 || s1 < 0 || s0 == s1) return false;
  p.decides[i] = branch.a, p.whenTrue[i] = s0 == 0;  // whenTrue: true chooses input b
  return true;
}

// Set-up time, or (atStart) at the initial step, where the event is true and a variable has its initial value.
bool SetupPlanner::computable(uint32_t i, bool atStart) {
  const ir::Inst& in = body.insts[i];
  if (loose[i] || in.type == Type::String || !dom.reached(blockOf[i])) return false;
  switch (static_cast<AOp>(in.op)) {
    case AOp::Phi: return computablePhi(i, atStart);
    case AOp::Const:
    case AOp::Param: return true;
    case AOp::SysQuery:
      return static_cast<Builtin>(in.a) == Builtin::Temperature || static_cast<Builtin>(in.a) == Builtin::Vt;
    case AOp::Neg:
    case AOp::IntToReal:
    case AOp::RealToInt:
    case AOp::LogNot:
    case AOp::BitNot:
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
    case AOp::Shl:
    case AOp::LShr:
    case AOp::AShr:
    case AOp::UDiv:
    case AOp::UMod:
    case AOp::Cvt:
    case AOp::Bitcast:
    case AOp::Select:
    case AOp::Call:
    case AOp::Arg: {
      bool ok = true;
      eachOperand(in, [&](uint32_t v) { ok = ok && known(v, i, atStart); });
      return ok;
    }
    case AOp::CallN: {
      const Builtin f = static_cast<Builtin>(in.a);
      bool ok = isPureMath(f) || f == Builtin::ParamGiven || f == Builtin::PortConnected ||
                (f == Builtin::Mfactor && !o.shared) ||
                f == Builtin::Vt || f == Builtin::Temperature;
      uint32_t c = in.b;
      if (f == Builtin::Simparam && o.shared && numberWithDefault(m, in))
        ok = true, c = body.insts[c].b;  // a number of the card; behind the name, the one where the simulator says none
      if (f == Builtin::Simparam && o.shared && byTheCard[blockOf[i]] && numberOrError(m, in))
        return true;  // `finish` refuses a card without it (kernels.cpp emitCheck)
      for (; c != kNone32 && ok; c = body.insts[c].b) ok = known(c, i, atStart);
      return ok;
    }
    case AOp::CallOp: return atStart && static_cast<Builtin>(in.a) == Builtin::InitialStep && in.b == kNone32;
    case AOp::Load: return atStart && plainLoad(m, in);
    default: return false;
  }
}

// Operands come first, but for what goes round a loop: that is not set-up time.
void SetupPlanner::findSetupTime() {
  for (uint32_t i = 0; i < n; ++i) {
    p.is[i] = computable(i, false);
    p.atStart[i] = !p.is[i] && !settled.empty() && computable(i, true);
  }
}

// The potential against ground from which most follows (SetupPlan::warm).
void SetupPlanner::choosePivot() {
  std::vector<uint32_t> nets;
  for (const ir::Inst& in : body.insts)
    if (static_cast<AOp>(in.op) == AOp::Potential && (in.a == kNone32) != (in.b == kNone32))
      if (const uint32_t net = in.a == kNone32 ? in.b : in.a; !std::ranges::contains(nets, net)) nets.push_back(net);
  uint32_t most = o.warmth - 1;
  for (uint32_t net : nets) {
    std::vector<uint8_t> of(n, 0);
    warming = &of;
    uint32_t count = 0;
    for (uint32_t i = 0; i < n; ++i) {
      const ir::Inst& in = body.insts[i];
      if (p.is[i] || p.atStart[i]) continue;
      if (static_cast<AOp>(in.op) == AOp::Potential)
        of[i] = !loose[i] && ((in.a == net && in.b == kNone32) || (in.b == net && in.a == kNone32));
      else if (computable(i, false))
        of[i] = 1, count += costOf(i);
    }
    warming = nullptr;
    if (count > most) most = count, p.pivot = net, p.warm = std::move(of);
  }
  if (p.pivot != kNone32) p.warmed.assign(n, 0), p.slope.assign(n, kNone32);
}

// Everything an instruction that is not set-up time reads, from the effects back.
void SetupPlanner::whatTheKernelsRead() {
  // How many decisions stand between an evaluation's start and a block.
  const ir::Dominators after(body, true);
  std::vector<uint32_t> depth(nb, 0), work;
  for (uint32_t k = 1; k < nb; ++k)  // a block comes after its immediate dominator
    if (const uint32_t d = dom.reached(k) ? dom.idom[k] : k; d < k) depth[k] = depth[d] + !after.dominates(k, d);
  auto readAt = [&](uint32_t v, uint32_t block, bool tested) {
    if (v >= n) return;
    if (!tested || p.isWarm(v)) p.bit[v] = 0;
    blockDepth[v] = std::min(blockDepth[v], depth[block]);
    if (seen[v]) return;
    seen[v] = 1;
    if (p.isWarm(v) && opOf(v) != AOp::Potential && opOf(v) != AOp::Arg) {
      p.slot[v] = 0, warmCells.push_back(v);
      if (body.insts[v].type == Type::Real) p.slope[v] = 0;
    } else if (!p.is[v] || opOf(v) == AOp::Arg) {
      work.push_back(v);
    } else if (!cheap(v)) {
      p.slot[v] = 0;
    }
  };
  for (uint32_t v : o.reads) readAt(v, blockOf[v], false);
  for (uint32_t i = 0; i < n; ++i) {
    const ir::Inst& in = body.insts[i];
    const AOp op = opOf(i);
    if (op == AOp::JacResist || op == AOp::JacReact || (op == AOp::SysTask && o.skipSysTasks)) continue;
    const bool checked = o.domainChecks && domainChecked(in);
    if (p.is[i] || p.isWarm(i)) {
      if (checked) work.push_back(i);  // the check reads its operands
    } else if (!skippable(op) || (o.domainChecks && (in.flags & ir::kPinned)) || checked) {
      readAt(i, blockOf[i], false);
    }
  }
  while (!work.empty()) {
    const uint32_t i = work.back();
    work.pop_back();
    const ir::Inst& in = body.insts[i];
    eachOperand(in, [&](uint32_t v) { readAt(v, blockOf[i], testsOnly(in, v)); });
  }
}

// What <m>_warm computes for the warm cells, and what it reads of the set-up: that has a cell as well.
void SetupPlanner::whatTheWarmKernelReads() {
  std::vector<uint32_t> work = std::move(warmCells);
  while (!work.empty()) {
    const uint32_t i = work.back();
    work.pop_back();
    if (p.warmed[i]) continue;
    p.warmed[i] = 1;
    const ir::Inst& in = body.insts[i];
    auto from = [&](uint32_t v, bool tested) {
      if (p.isWarm(v)) return work.push_back(v);
      if (!tested) p.bit[v] = 0;
      if (seen[v]) return;
      seen[v] = 1, blockDepth[v] = std::min(blockDepth[v], nb);
      if (!cheap(v)) p.slot[v] = 0;
    };
    eachOperand(in, [&](uint32_t v) { from(v, testsOnly(in, v)); });
    if (static_cast<AOp>(in.op) == AOp::Phi && p.decides[i] != kNone32) from(p.decides[i], true);
  }
}

// A cell is a load, and two and a store where the node is not at 0: what it saves is to be more.
bool SetupPlanner::warmthPays() const {
  if (p.pivot == kNone32) return true;
  constexpr uint64_t kWarmPerCell = 5;
  uint64_t saved = 0, cells = 0;
  for (uint32_t i = 0; i < n; ++i) {
    if (p.warmed[i]) saved += costOf(i);
    if (p.isWarm(i) && p.slot[i] != kNone32) ++cells;
  }
  return saved >= kWarmPerCell * cells;
}

// SetupPlan::reciprocal: the divisors of the set-up in the kernels' divisions with derivatives.
void SetupPlanner::divisorsOnceInverted() {
  for (uint32_t i = 0; i < n; ++i) {
    const ir::Inst& in = body.insts[i];
    if (static_cast<AOp>(in.op) != AOp::Div || in.type != Type::Real || !seen[i] || p.is[i] || p.atStart[i] ||
        p.isWarm(i) || deps.dep[in.a].empty() || !p.is[in.b] || opOf(in.b) == AOp::Const)
      continue;
    if (p.reciprocal.empty()) p.reciprocal.assign(n, kNone32);
    p.reciprocal[in.b] = 0;
  }
}

void SetupPlanner::giveCells() {
  constexpr long kFewBits = 16;  // they are two lines at most as numbers, and nothing to pack
  if (std::ranges::count_if(std::views::iota(0u, n), [&](uint32_t i) { return p.slot[i] != kNone32 && p.bit[i]; }) <=
      kFewBits)
    p.bit.assign(n, 0);
  std::vector<uint32_t> work;
  for (uint32_t i = 0; i < n; ++i) {
    if (p.slot[i] == kNone32) p.bit[i] = 0;
    if ((p.slot[i] != kNone32 && !p.isWarm(i)) || p.reciprocalOf(i) != kNone32) work.push_back(i);
  }
  const std::vector<uint32_t> forEntries =
      cardEntries(m, deps, p, EntryTimes(m, deps, loose, [&](uint32_t v) { return p.is[v] && !loose[v]; }));
  p.read = std::move(seen);
  if (!work.empty() && p.reciprocal.empty() && p.entries.empty() &&
      std::ranges::all_of(work, [&](uint32_t i) { return opOf(i) == AOp::Param; })) {
    for (uint32_t i : work) p.slot[i] = kNone32, p.bit[i] = 0;  // nothing but the card: no set-up for that
    return;
  }
  work.insert(work.end(), forEntries.begin(), forEntries.end());
  p.depth = std::move(blockDepth);
  p.number(nullptr);
  whatTheSetupComputes(std::move(work));
}

void SetupPlanner::whatTheSetupComputes(std::vector<uint32_t> work) {
  while (!work.empty()) {
    const uint32_t i = work.back();
    work.pop_back();
    if (p.needed[i]) continue;
    p.needed[i] = 1;
    const ir::Inst& in = body.insts[i];
    if (!settled.empty() && settled[i] && in.op == ir::kOpPhi) {
      work.push_back(in.a);
      continue;
    }
    eachOperand(in, [&](uint32_t v) { work.push_back(v); });
    if (p.decides[i] != kNone32) work.push_back(p.decides[i]);
    if (static_cast<AOp>(in.op) == AOp::CallN) {
      const Builtin f = static_cast<Builtin>(in.a);
      p.env = p.env || f == Builtin::ParamGiven || f == Builtin::PortConnected || f == Builtin::Mfactor;
    }
  }
}

}  // namespace

SetupPlan planSetup(const AmirModule& m, const CfgDeps& deps, const PlanOptions& options) {
  SetupPlanner planner(m, deps, options);
  if (planner.plan()) return std::move(planner.p);
  PlanOptions cold = options;
  cold.warmth = 0;
  return planSetup(m, deps, cold);
}

std::vector<uint32_t> cardReads(const AmirModule& m, const SetupPlan* plan) {
  std::vector<uint32_t> card;
  for (uint32_t i = 0; i < m.body.insts.size(); ++i) {
    const ir::Inst& in = m.body.insts[i];
    if (static_cast<AOp>(in.op) == AOp::Param && !(plan && (plan->cached(i) || !plan->read[i]))) card.push_back(in.a);
  }
  std::ranges::sort(card);
  card.erase(std::ranges::unique(card).begin(), card.end());
  return card;
}

void tellTimes(const AmirModule& m, const CfgDeps& D, NodeTable& t) {
  CardOnly cardOnly(m);
  EntryTimes(m, D, looseValues(m, blocksOf(m.body), ir::Dominators(m.body, false)), [&](uint32_t v) {
    return cardOnly(v);
  }).tell(t);
}

}  // namespace vams::be
