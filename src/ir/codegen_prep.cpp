// Code-generation preparation: the AMIR-level decisions the back end executes.
//   if-convert    control flow becomes data flow (one block, selects instead of phis)
//   freezeParams  parameters become constants
//   bindingTimes  which values exist at compile time, at set-up time, per iteration
//   planPacks     which scalar instructions are emitted together as one vector
#include <algorithm>
#include <format>

#include "amir_rebuild.h"
#include "vams/backend/codegen.h"
#include "vams/sema/builtins.h"

namespace vams {
namespace {

using ir::Operand;

bool isValueOperand(Operand k) { return k == Operand::V || k == Operand::O; }

// Can control reach the end of the body from `from` without passing through `avoid`?
bool reachesExitAvoiding(const ir::Body& body, uint32_t from, uint32_t avoid) {
  std::vector<uint32_t> work{from};
  std::vector<uint8_t> seen(body.blocks.size(), 0);
  while (!work.empty()) {
    uint32_t b = work.back();
    work.pop_back();
    if (b == avoid || seen[b]) continue;
    seen[b] = 1;
    uint32_t succ[2];
    int n = ir::successors(body, b, succ);
    if (n == 0) return true;
    for (int i = 0; i < n; ++i) work.push_back(succ[i]);
  }
  return false;
}

}  // namespace

// ---- if-conversion -------------------------------------------------------------------------
// Every block gets a mask: the condition under which it runs. Pure instructions are
// simply emitted (computing a value that is not needed is harmless), a phi becomes a
// select on the mask of its first incoming edge, and an effect in a conditional block
// contributes select(mask, value, 0). The result is one straight-line block: the shape
// both the SPMD batch kernel (every lane takes "both branches") and the packer need.
// A body whose layout is not a topological order (a loop) is left as it is.
void runIfConvert(AmirModule& m, PassContext& ctx) {
  const size_t numBlocks = m.body.blocks.size();
  if (numBlocks <= 1) return;
  for (uint32_t b = 0; b < numBlocks; ++b)
    for (uint32_t p : m.body.blocks[b].pred)
      if (p != kNone32 && p >= b) return;
  // Only a body the kernels compile (amirKernelGap): one with an op of the interpreter
  // alone (load, store, a system task, ...) keeps its blocks, as `--passes=if-convert` on
  // any module must not lose them.
  if (!amirKernelGap(m).empty()) return;
  std::vector<std::vector<uint64_t>> dom = ir::dominators(m.body);

  AmirModule old = std::move(m);
  m = AmirModule();
  m.name = old.name;
  m.stableId = old.stableId;
  m.nets = old.nets;
  m.params = old.params;
  m.paramDefaults = old.paramDefaults;
  m.numStates = old.numStates;
  AmirBuilder nb(m, true, ctx.fp);

  const ir::Body& body = old.body;
  std::vector<uint32_t> remap(body.insts.size(), kNone32);
  std::vector<uint32_t> mask(numBlocks, kNone32);       // kNone32 = always runs
  std::vector<uint32_t> cond(numBlocks, kNone32);       // new id of the block's branch condition
  auto both = [&](uint32_t a, uint32_t b) {
    if (a == kNone32) return b;
    if (b == kNone32) return a;
    return nb.value(AOp::LogAnd, Type::Integer, a, b);
  };
  // Mask of the edge from -> to.
  auto edge = [&](uint32_t from, uint32_t to) {
    const ir::Block& fb = body.blocks[from];
    const ir::Inst& term = body.insts[fb.first + fb.count - 1];
    if (term.op != ir::kOpCondBr) return mask[from];
    uint32_t taken = term.b == to ? cond[from] : nb.value(AOp::LogNot, Type::Integer, cond[from]);
    return both(mask[from], taken);
  };

  for (uint32_t b = 0; b < numBlocks; ++b) {
    const ir::Block& blk = body.blocks[b];
    uint32_t firstEdge = kNone32;
    if (b != 0) {
      firstEdge = edge(blk.pred[0], b);
      if (blk.pred[1] == kNone32) {
        mask[b] = firstEdge;
      } else {
        // A merge runs exactly when its immediate dominator ran, provided every path
        // from that dominator comes through here (true for if/else). Otherwise the
        // mask is the union of the two incoming edges.
        uint32_t idom = kNone32;
        for (uint32_t d = 0; d < b; ++d)
          if (dom[b][d / 64] >> (d % 64) & 1) idom = d;
        if (idom != kNone32 && !reachesExitAvoiding(body, idom, b)) {
          mask[b] = mask[idom];
        } else {
          uint32_t second = edge(blk.pred[1], b);
          mask[b] = (firstEdge == kNone32 || second == kNone32) ? kNone32 : nb.value(AOp::LogOr, Type::Integer, firstEdge, second);
        }
      }
    }
    auto guarded = [&](uint32_t value) { return mask[b] == kNone32 ? value : nb.value(AOp::Select, Type::Real, mask[b], value, nb.zero()); };
    for (uint32_t i = blk.first; i < blk.first + blk.count; ++i) {
      const ir::Inst& inst = body.insts[i];
      const ir::OpInfo& oi = kAmirOps[inst.op];
      AOp op = static_cast<AOp>(inst.op);
      auto mapped = [&](Operand kind, uint32_t v) {
        bool ref = kind == Operand::V || kind == Operand::O || kind == Operand::R;
        return ref && v != kNone32 ? remap[v] : v;
      };
      uint32_t a = mapped(oi.a, inst.a), bb = mapped(oi.b, inst.b), c = mapped(oi.c, inst.c);
      uint32_t origin = body.origin[i];
      if (i == 0) remap[i] = nb.zero();
      else if (op == AOp::Const) remap[i] = nb.constant(old.consts[inst.a], inst.type);
      // A re-emitted instruction keeps its tangent flag (ir_core.h: kTangent), which is
      // what lets the back end contract derivative arithmetic into fused multiply-adds.
      else if (op == AOp::Phi) remap[i] = firstEdge == kNone32 ? a : nb.value(AOp::Select, inst.type, firstEdge, a, bb, origin, inst.flags & ir::kTangent);
      else if (op == AOp::Ddt) remap[i] = nb.value(op, inst.type, guarded(a), bb, c, origin);   // its state is written unconditionally
      else if (oi.flags & ir::Pure) remap[i] = nb.value(op, inst.type, a, bb, c, origin, inst.flags & ir::kTangent);
      else if (op == AOp::CondBr) cond[b] = a;
      else if (oi.flags & ir::Term) continue;   // br, ret: the single block gets one ret below
      else remap[i] = nb.effect(op, a, bb, guarded(c), origin);   // contributions and Jacobian entries: value is operand c
    }
  }
  nb.effect(AOp::Ret);
}

void freezeParams(AmirModule& m) {
  for (ir::Inst& inst : m.body.insts)
    if (static_cast<AOp>(inst.op) == AOp::Param) {
      double value = inst.a < m.paramDefaults.size() ? m.paramDefaults[inst.a] : 0.0;
      inst.op = static_cast<uint8_t>(AOp::Const);
      inst.a = static_cast<uint32_t>(m.consts.size());
      m.consts.push_back(value);
    }
}

// x / d, where d is known at set-up time and x only per iteration, becomes x * (1 / d):
// the reciprocal is computed once in setup and cached, and the kernel multiplies. The
// result can differ from the division in the last bit, so the back end only asks for
// this under --fast-math.
void reciprocalDivisors(AmirModule& m) {
  std::vector<BindingTime> bt = bindingTimes(m);
  rebuildAmir(
      m, [](AmirBuilder&, const AmirModule&, uint32_t, uint32_t, const std::vector<uint32_t>&) {},
      [&](AmirBuilder& nb, const AmirModule& old, uint32_t i, uint32_t a, uint32_t b, uint32_t) -> uint32_t {
        const ir::Inst& inst = old.body.insts[i];
        if (static_cast<AOp>(inst.op) != AOp::Div || inst.type != Type::Real) return kNone32;
        if (bt[inst.a] != BindingTime::Bias || bt[inst.b] == BindingTime::Bias || bt[inst.b] == BindingTime::Const) return kNone32;
        uint32_t reciprocal = nb.value(AOp::Div, Type::Real, nb.constant(1.0), b);
        return nb.value(AOp::Mul, Type::Real, a, reciprocal, kNone32, old.body.origin[i], inst.flags & ir::kTangent);
      },
      FpModel::Fast);   // only ever run under --fast-math
}

// ---- binding times -------------------------------------------------------------------------
// EXTEND(amir-op): a new leaf op (one that reads something from outside) needs a row here.
std::vector<BindingTime> bindingTimes(const AmirModule& m) {
  const ir::Body& body = m.body;
  std::vector<BindingTime> bt(body.insts.size(), BindingTime::Bias);
  for (uint32_t i = 0; i < body.insts.size(); ++i) {
    const ir::Inst& inst = body.insts[i];
    const ir::OpInfo& oi = kAmirOps[inst.op];
    if (!(oi.flags & ir::Pure)) continue;   // effects happen per iteration
    switch (static_cast<AOp>(inst.op)) {
      case AOp::Const: bt[i] = BindingTime::Const; continue;
      case AOp::Param: bt[i] = BindingTime::Param; continue;
      case AOp::SysQuery: bt[i] = static_cast<Builtin>(inst.a) == Builtin::Abstime ? BindingTime::Bias : BindingTime::Temp; continue;
      case AOp::Potential:
      case AOp::Ddt:
      case AOp::Phi: continue;   // Bias. A phi also depends on control flow; if-conversion removes them first.
      default: break;
    }
    BindingTime t = BindingTime::Const;
    auto use = [&](Operand k, uint32_t v) {
      if (isValueOperand(k) && v != kNone32) t = std::max(t, bt[v]);
    };
    use(oi.a, inst.a);
    use(oi.b, inst.b);
    use(oi.c, inst.c);
    bt[i] = t;
  }
  return bt;
}

// ---- packing -------------------------------------------------------------------------------
namespace {

// Rough cost of one scalar instruction, in units of "one add". EXTEND(amir-op).
unsigned scalarCost(AOp op, Builtin b) {
  switch (op) {
    case AOp::Add:
    case AOp::Sub:
    case AOp::Mul:
    case AOp::Neg: return 1;
    case AOp::Div: return 8;
    case AOp::Call: return b == Builtin::Sqrt ? 8 : (b == Builtin::Abs || b == Builtin::Min || b == Builtin::Max) ? 1 : 25;
    default: return 0;
  }
}
constexpr unsigned kMoveCost = 2;   // a shuffle, an insert or an extract, in the same units
bool packable(AOp op) { return op == AOp::Add || op == AOp::Sub || op == AOp::Mul || op == AOp::Div || op == AOp::Neg || op == AOp::Call; }

}  // namespace

// Level by level, lowest first. All candidates on one level are independent of each
// other, so any subset of the same kind may share a vector. Within a kind they are
// sorted by where their operands come from, which lines lanes up with the lanes of the
// packs below (forward-mode derivatives are the ideal case: the tangents with respect to
// each unknown are the same computation side by side). A pack is kept if the scalar work
// it replaces outweighs the cost of assembling its operands; PackMode::All keeps every
// pack.
PackPlan planPacks(const AmirModule& m, std::span<const BindingTime> bt, const PackOptions& o) {
  const ir::Body& body = m.body;
  const uint32_t n = static_cast<uint32_t>(body.insts.size());
  PackPlan plan;
  plan.packOf.assign(n, kNone32);
  plan.laneOf.assign(n, 0);
  plan.depth.assign(n, 0);
  uint32_t maxDepth = 0;
  for (uint32_t i = 0; i < n; ++i) {
    const ir::Inst& inst = body.insts[i];
    const ir::OpInfo& oi = kAmirOps[inst.op];
    if (!(oi.flags & ir::Pure)) continue;
    uint32_t d = 0;
    bool any = false;
    auto use = [&](Operand k, uint32_t v) {
      if (isValueOperand(k) && v != kNone32) {
        d = std::max(d, plan.depth[v]);
        any = true;
      }
    };
    use(oi.a, inst.a);
    use(oi.b, inst.b);
    use(oi.c, inst.c);
    plan.depth[i] = any ? d + 1 : 0;
    maxDepth = std::max(maxDepth, plan.depth[i]);
  }
  if (o.mode == PackMode::Off || body.blocks.size() != 1 || o.maxLanes < 2) return plan;

  struct Cand {
    uint32_t id, kind;       // kind: op and built-in
    uint64_t align[2];       // where the two operands come from: (pack, lane) or the value id
  };
  std::vector<std::vector<Cand>> levels(maxDepth + 1);
  auto origin = [&](uint32_t v) -> uint64_t {
    if (v == kNone32) return ~0ull;
    if (plan.packOf[v] != kNone32) return (uint64_t(plan.packOf[v]) << 8) | plan.laneOf[v];
    return (1ull << 62) | v;
  };
  auto valueOperands = [&](const ir::Inst& inst, uint32_t out[2]) {   // the (up to two) value operands
    bool call = static_cast<AOp>(inst.op) == AOp::Call;
    out[0] = call ? inst.b : inst.a;
    out[1] = call ? inst.c : (kAmirOps[inst.op].b == Operand::V ? inst.b : kNone32);
  };
  for (uint32_t i = 0; i < n; ++i) {
    const ir::Inst& inst = body.insts[i];
    AOp op = static_cast<AOp>(inst.op);
    if (!packable(op) || bt[i] != BindingTime::Bias || inst.type != Type::Real) continue;
    Builtin b = op == AOp::Call ? static_cast<Builtin>(inst.a) : Builtin::Count_;
    if (op == AOp::Call && !(info(b).cls == BuiltinClass::Math && (!o.vectorMath || o.vectorMath(b, 2)))) continue;
    ++plan.candidateInsts;
    levels[plan.depth[i]].push_back(Cand{i, (uint32_t(inst.op) << 8) | static_cast<uint32_t>(b), {0, 0}});
  }

  for (std::vector<Cand>& level : levels) {
    for (Cand& c : level) {   // operands are on lower levels, so their packs are final
      uint32_t ops[2];
      valueOperands(body.insts[c.id], ops);
      c.align[0] = origin(ops[0]);
      c.align[1] = origin(ops[1]);
    }
    std::ranges::sort(level, [](const Cand& x, const Cand& y) {
      return std::tie(x.kind, x.align[0], x.align[1], x.id) < std::tie(y.kind, y.align[0], y.align[1], y.id);
    });
    for (size_t begin = 0; begin < level.size();) {
      size_t end = begin;
      while (end < level.size() && level[end].kind == level[begin].kind) ++end;
      AOp op = static_cast<AOp>(level[begin].kind >> 8);
      Builtin b = static_cast<Builtin>(level[begin].kind & 0xFF);
      for (size_t at = begin; end - at >= 2;) {
        unsigned lanes = o.maxLanes;
        while (lanes > end - at || (op == AOp::Call && o.vectorMath && !o.vectorMath(b, lanes))) lanes /= 2;
        if (lanes < 2) break;
        // Cost of building each operand vector: free if every lane reads the same value
        // or the lanes of one pack in order; one shuffle if they come from one pack in
        // another order; otherwise one insert per lane. A shuffle, an insert and an
        // extract each cost about two adds (kMoveCost).
        unsigned gather = 0;
        for (int k = 0; k < 2; ++k) {
          bool same = true, inOrder = true, onePack = true;
          for (unsigned l = 0; l < lanes; ++l) {
            uint64_t a = level[at + l].align[k], first = level[at].align[k];
            same = same && a == first;
            onePack = onePack && (a >> 62) == 0 && (a >> 8) == (first >> 8);
            inOrder = inOrder && onePack && (a & 0xFF) == l;
          }
          gather += (same || inOrder) ? 0 : onePack ? kMoveCost : kMoveCost * lanes;
        }
        // The users are on higher levels and not planned yet, so every lane is assumed
        // to be taken out of the vector again. Inside one instance the kernel is a chain
        // of dependent steps, not a throughput-bound loop: moves into and out of a
        // vector lengthen that chain, and a pack only pays when what it replaces costs
        // clearly more (a call into the vector math library; a divide whose operands
        // are already vectors). Measured: docs/notes/abi-osdi.md, "The packer".
        bool keep = o.mode == PackMode::All || scalarCost(op, b) * (lanes - 1) > gather + kMoveCost * lanes;
        if (keep) {
          uint32_t pack = static_cast<uint32_t>(plan.packs.size());
          plan.packs.push_back(PackPlan::Pack{static_cast<uint32_t>(plan.members.size()), lanes});
          for (unsigned l = 0; l < lanes; ++l) {
            uint32_t id = level[at + l].id;
            plan.members.push_back(id);
            plan.packOf[id] = pack;
            plan.laneOf[id] = static_cast<uint8_t>(l);
          }
          plan.packedInsts += lanes;
          at += lanes;
        } else {
          ++at;   // leave this one scalar and try the next window
        }
      }
      begin = end;
    }
  }
  return plan;
}

std::expected<void, std::string> verifyPackPlan(const AmirModule& m, const PackPlan& plan) {
  const ir::Body& body = m.body;
  std::vector<uint8_t> seen(body.insts.size(), 0);
  for (size_t p = 0; p < plan.packs.size(); ++p) {
    const PackPlan::Pack& pack = plan.packs[p];
    if (pack.lanes < 2 || (pack.lanes & (pack.lanes - 1)) != 0) return std::unexpected(std::format("pack {} has {} lanes (need a power of two >= 2)", p, pack.lanes));
    const ir::Inst& head = body.insts[plan.members[pack.first]];
    for (uint32_t l = 0; l < pack.lanes; ++l) {
      uint32_t id = plan.members[pack.first + l];
      const ir::Inst& inst = body.insts[id];
      if (seen[id]++) return std::unexpected(std::format("%{} is in two packs", id));
      if (plan.packOf[id] != p || plan.laneOf[id] != l) return std::unexpected(std::format("%{}: packOf/laneOf disagree with pack {}", id, p));
      if (inst.op != head.op || inst.type != head.type) return std::unexpected(std::format("pack {} mixes instruction kinds (%{})", p, id));
      if (static_cast<AOp>(inst.op) == AOp::Call && inst.a != head.a) return std::unexpected(std::format("pack {} mixes built-ins (%{})", p, id));
      if (!(kAmirOps[inst.op].flags & ir::Pure)) return std::unexpected(std::format("pack {} contains an effect (%{})", p, id));
      // Independence: all lanes are on one level, so no lane can depend on another.
      if (plan.depth[id] != plan.depth[plan.members[pack.first]]) return std::unexpected(std::format("pack {}: %{} is on another level, lanes may depend on each other", p, id));
    }
  }
  return {};
}

void printKernelPlan(const AmirModule& m, std::span<const BindingTime> bt, const PackPlan& plan, const StringInterner& strings, std::string& out) {
  printAmir(m, strings, out);
  static constexpr const char* kNames[] = {"const", "param", "temp", "bias"};
  uint32_t count[4] = {};
  std::string setup;
  for (uint32_t i = 0; i < m.body.insts.size(); ++i) {
    if (!(kAmirOps[m.body.insts[i].op].flags & ir::Pure)) continue;
    ++count[idx(bt[i])];
    AOp op = static_cast<AOp>(m.body.insts[i].op);
    bool leaf = op == AOp::Param || op == AOp::SysQuery;   // read directly, nothing to compute
    if ((bt[i] == BindingTime::Param || bt[i] == BindingTime::Temp) && !leaf) setup += std::format(" %{}:{}", i, kNames[idx(bt[i])]);
  }
  out += std::format("  binding times: {} const, {} param, {} temp, {} bias\n", count[0], count[1], count[2], count[3]);
  if (!setup.empty()) out += "  computed in setup:" + setup + "\n";
  out += std::format("  packs: {} of {} candidate instructions in {} packs\n", plan.packedInsts, plan.candidateInsts, plan.packs.size());
  for (size_t p = 0; p < plan.packs.size(); ++p) {
    const PackPlan::Pack& pack = plan.packs[p];
    const ir::Inst& head = m.body.insts[plan.members[pack.first]];
    std::string what(kAmirOps[head.op].mnemonic);
    if (static_cast<AOp>(head.op) == AOp::Call) what = std::string(info(static_cast<Builtin>(head.a)).spelling);
    out += std::format("    pack {} = <{} x {}>", p, pack.lanes, what);
    for (uint32_t l = 0; l < pack.lanes; ++l) out += std::format(" %{}", plan.members[pack.first + l]);
    out += "\n";
  }
}

// ---- the node form --------------------------------------------------------------------------
// Classifies how every value depends on ddt() and collects the Jacobian pattern.
//
// A value is Linear when it is  R + d/dt(Q)  with R and Q free of ddt: a ddt of a
// ddt-free value, sums, differences and negations of such values, their product with or
// quotient by a value that does not depend on the bias (so the factor can move under the
// derivative), and a select between them on a ddt-free condition (the charge of a
// conditional contribution is the charge of the branch taken). Everything else that
// reads a ddt-dependent value is Nonlinear: its ddt cannot be moved to the node.
uint32_t NodeForm::entry(uint32_t row, uint32_t col) const {
  auto it = std::ranges::lower_bound(entries, std::pair{row, col}, {}, [](const Entry& e) { return std::pair{e.row, e.col}; });
  return it != entries.end() && it->row == row && it->col == col ? static_cast<uint32_t>(it - entries.begin()) : kNone32;
}

NodeForm planNodeForm(const AmirModule& m, std::span<const BindingTime> bt) {
  const ir::Body& body = m.body;
  const uint32_t n = static_cast<uint32_t>(body.insts.size());
  NodeForm f;
  f.ddt.assign(n, NodeForm::Ddt::None);
  f.nodeResist.assign(m.nets.size(), 0);
  f.nodeReact.assign(m.nets.size(), 0);
  auto refuse = [&](std::string why) {
    if (f.why.empty()) f.why = std::move(why);
  };
  if (body.blocks.size() != 1) refuse("the node form of analog control flow that cannot be if-converted (loops)");
  using D = NodeForm::Ddt;
  for (uint32_t i = 0; i < n; ++i) {
    const ir::Inst& inst = body.insts[i];
    const ir::OpInfo& oi = kAmirOps[inst.op];
    if (!(oi.flags & ir::Pure)) continue;
    auto cls = [&](Operand k, uint32_t v) { return isValueOperand(k) && v != kNone32 ? f.ddt[v] : D::None; };
    D a = cls(oi.a, inst.a), b = cls(oi.b, inst.b), c = cls(oi.c, inst.c);
    D worst = std::max({a, b, c});
    auto biasFree = [&](uint32_t v) { return bt[v] != BindingTime::Bias; };
    D r = worst == D::None ? D::None : D::Nonlinear;
    switch (static_cast<AOp>(inst.op)) {   // EXTEND(amir-op): an op through which a ddt stays linear
      case AOp::Ddt: r = a == D::None ? D::Linear : D::Nonlinear; break;
      case AOp::Neg:
      case AOp::Add:
      case AOp::Sub: r = worst; break;
      case AOp::Mul:
        if (a == D::Linear && b == D::None && biasFree(inst.b)) r = D::Linear;
        if (b == D::Linear && a == D::None && biasFree(inst.a)) r = D::Linear;
        break;
      case AOp::Div:
        if (a == D::Linear && b == D::None && biasFree(inst.b) && inst.type == Type::Real) r = D::Linear;
        break;
      case AOp::Select:
        if (a == D::None) r = std::max(b, c);
        break;
      default: break;
    }
    f.ddt[i] = r;
  }

  std::vector<NodeForm::Entry> found;
  auto stamp = [&](const ir::Inst& contrib, uint32_t col, bool react, BindingTime time) {
    for (uint32_t row : {contrib.a, contrib.b}) {
      if (row == kNone32) continue;   // ground has no row
      NodeForm::Entry e;
      e.row = row;
      e.col = col;
      (react ? e.react : e.resist) = true;
      (react ? e.reactTime : e.resistTime) = time;
      found.push_back(e);
    }
  };
  for (uint32_t i = 0; i < n; ++i) {
    const ir::Inst& inst = body.insts[i];
    switch (static_cast<AOp>(inst.op)) {
      case AOp::ContribPotential:
        refuse("the node form of a potential contribution (`V(a, b) <+ ...` needs a branch-current unknown)");
        break;
      case AOp::ContribFlow:
        if (f.ddt[inst.c] == D::Nonlinear) refuse("the node form of a ddt() that does not enter a flow contribution linearly (it needs an unknown of its own)");
        for (uint32_t node : {inst.a, inst.b}) {
          if (node == kNone32) continue;
          f.nodeResist[node] = 1;
          if (f.ddt[inst.c] == D::Linear) f.nodeReact[node] = 1;
        }
        break;
      case AOp::JacResist:
      case AOp::JacReact: {
        // A derivative that reads a ddt value belongs to a contribution refused above;
        // checked on its own so that nothing ddt-dependent can reach the kernel.
        if (f.ddt[inst.c] != D::None) refuse("the node form of a ddt() that does not enter a flow contribution linearly (it needs an unknown of its own)");
        const ir::Inst& contrib = body.insts[inst.a];
        if (static_cast<AOp>(contrib.op) == AOp::ContribFlow) stamp(contrib, inst.b, static_cast<AOp>(inst.op) == AOp::JacReact, bt[inst.c]);
        break;
      }
      default: break;
    }
  }
  std::ranges::sort(found, {}, [](const NodeForm::Entry& e) { return std::pair{e.row, e.col}; });
  for (const NodeForm::Entry& e : found) {
    if (f.entries.empty() || f.entries.back().row != e.row || f.entries.back().col != e.col) {
      f.entries.push_back(e);
      continue;
    }
    NodeForm::Entry& into = f.entries.back();
    if (e.resist) into.resistTime = into.resist ? std::max(into.resistTime, e.resistTime) : e.resistTime;
    if (e.react) into.reactTime = into.react ? std::max(into.reactTime, e.reactTime) : e.reactTime;
    into.resist = into.resist || e.resist;
    into.react = into.react || e.react;
  }
  for (const NodeForm::Entry& e : f.entries) {
    f.resistEntries += e.resist;
    f.reactEntries += e.react;
    f.constResist = f.constResist && !(e.resist && e.resistTime == BindingTime::Bias);
    f.constReact = f.constReact && !(e.react && e.reactTime == BindingTime::Bias);
  }
  f.ok = f.why.empty();
  return f;
}

void printNodeForm(const KernelPlan& k, const StringInterner& strings, std::string& out) {
  static constexpr const char* kNames[] = {"const", "param", "temp", "bias"};
  const NodeForm& f = k.nodes;
  if (!f.ok) {
    out += "  node form: none (" + f.why + ")\n";
    return;
  }
  auto net = [&](uint32_t i) { return std::string(strings.str(k.m.nets[i])); };
  std::string resist, react;
  for (uint32_t i = 0; i < k.m.nets.size(); ++i) {
    if (f.nodeResist[i]) resist += " " + net(i);
    if (f.nodeReact[i]) react += " " + net(i);
  }
  out += std::format("  node form: {} Jacobian entries ({} resistive{}, {} reactive{})\n", f.entries.size(), f.resistEntries,
                     f.resistEntries && f.constResist ? ", none depends on the bias" : "", f.reactEntries, f.reactEntries && f.constReact ? ", none depends on the bias" : "");
  out += "    current into:" + (resist.empty() ? std::string(" -") : resist) + "\n";
  out += "    charge into:" + (react.empty() ? std::string(" -") : react) + "\n";
  for (const NodeForm::Entry& e : f.entries) {
    out += std::format("    ({}, {})", net(e.row), net(e.col));
    if (e.resist) out += std::format("  resist:{}", kNames[idx(e.resistTime)]);
    if (e.react) out += std::format("  react:{}", kNames[idx(e.reactTime)]);
    out += "\n";
  }
}

}  // namespace vams
