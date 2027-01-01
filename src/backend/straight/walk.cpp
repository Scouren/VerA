// A module's control flow as a graph of expressions (walk.h).
#include "walk.h"

#include <algorithm>
#include <cmath>
#include <set>

#include "../../../runtime/vams_model.h"
#include "../../../runtime/vams_sim.h"
#include "../kernel/deps.h"
#include "vams/sema/systasks.h"

namespace vams::be {
namespace {

// A value: what it is, and the charge whose derivative it is besides (`c + f * ddt(q)`: c, and f * q).
struct Value {
  NodeRef v = 0, q = 0;
  bool operator==(const Value&) const = default;
};

// Thrown while two arms are tried as numbers of the card: the bias is met there, or the shape has to decide something.
struct NotNumbers {};

class Walker {
 public:
  Walker(Graph& graph, const WalkInput& input)
      : g(graph), in(input), m(input.m), insts(m.body.insts), after(m.body, true), val(insts.size()) {}

  Walked run() {
    state.cells.assign(m.memoryCells(), 0);
    for (const AmirModule::MemoryVar& v : m.memory)
      for (uint32_t k = 0; k < v.count; ++k)
        state.cells[v.first + k] = g.constant(k < v.init.size() && v.type != Type::String ? v.init[k] : 0.0);
    for (uint32_t k = 0; k < in.carried.size(); ++k) state.cells[in.carried[k]] = g.leaf(Leaf::State, k);
    uint32_t sites = 0;
    limitOf.assign(insts.size(), kNone32);
    for (uint32_t i = 0; i < insts.size(); ++i)
      if (static_cast<AOp>(insts[i].op) == AOp::CallOp && static_cast<Builtin>(insts[i].a) == Builtin::Limit)
        limitOf[i] = sites++;
    state.limits.assign(sites, {});
    looped.assign(m.body.blocks.size(), 0);
    for (uint32_t k = 0; k < looped.size(); ++k)
      for (uint32_t before : m.body.blocks[k].pred)
        if (before != kNone32 && before >= k) std::fill(looped.begin() + k, looped.begin() + before + 1, uint8_t(1));
    region(0, kNone32, static_cast<uint32_t>(m.body.blocks.size()));
    for (const auto& [key, value] : state.branches) out.branches.push_back({key[0], key[1], value.v, value.q});
    for (uint32_t cell : in.carried) out.cells.push_back(state.cells[cell]);
    out.limits = state.limits;
    return std::move(out);
  }

 private:
  using Branch = std::array<uint32_t, 3>;  // two nets, and the number of a named branch, or kNone32
  struct State {
    std::vector<NodeRef> cells;
    std::map<Branch, Value> branches;
    std::vector<std::array<NodeRef, 5>> limits;
  };

  uint32_t originOf(uint32_t i) const { return i < m.body.origin.size() ? m.body.origin[i] : 0; }
  NodeRef potential(uint32_t net) { return net == kNone32 ? 0 : g.leaf(Leaf::Unknown, net); }

  // Runs from `block`, entered from `from`, until `stop`; the block that led there. `behindPhis`: those of `block` are done.
  uint32_t region(uint32_t block, uint32_t from, uint32_t stop, bool behindPhis = false) {
    while (block != stop) {
      if (std::ranges::contains(tried, block)) throw NotNumbers{};  // round a loop
      if (++steps > 5000000) throw Refused("a loop that does not end on the cards of the shape", 0);
      const ir::Block& b = m.body.blocks[block];
      const uint32_t end = b.first + b.count;
      uint32_t i = b.first;
      std::vector<std::pair<uint32_t, Value>> joined;  // phis read what was before any of them
      for (; static_cast<AOp>(insts[i].op) == AOp::Phi; ++i)
        if (!behindPhis) joined.emplace_back(i, val[b.pred[0] == from ? insts[i].a : insts[i].b]);
      for (const auto& [phi, value] : joined) val[phi] = value;
      behindPhis = false;
      for (; i + 1 < end; ++i) {
        at = originOf(i);
        try {
          instruction(i, insts[i]);
          if (!tried.empty() && !(isNumber(val[i]))) throw NotNumbers{};
        } catch (Refused& r) {
          if (r.origin == 0) r.origin = at;
          throw;
        }
      }
      const ir::Inst& last = insts[i];
      switch (static_cast<AOp>(last.op)) {
        case AOp::Ret: return block;
        case AOp::Br: from = block, block = last.a; continue;
        default: break;
      }
      const NodeRef condition = g.truth(val[last.a].v);
      const uint32_t meet = after.idom[block];
      if (!g.known(condition)) {
        if (g[condition].uniform && numbersAlone(condition, block, last.b, last.c, meet)) {
          from = kNone32, block = meet, behindPhis = true;
          continue;
        }
        if (!tried.empty()) throw NotNumbers{};
      }
      if (const auto decided = g.decided(condition, originOf(i))) {
        from = block, block = *decided ? last.b : last.c;
        continue;
      }
      // A turn of a loop that the bias ends stands within the arm of the turn before.
      if (std::ranges::count(open, block) >= kTurns)
        throw Refused("a loop that the bias ends, and that may take more than 100 turns", originOf(i));
      open.push_back(block);
      bothArms(condition, block, last.b, last.c, meet);
      open.pop_back();
      if (meet >= m.body.blocks.size()) return block;
      from = kNone32, block = meet, behindPhis = true;
    }
    return from;
  }

  bool isNumber(const Value& v) const { return g[v.v].uniform && v.q == 0; }

  // Where a decision of the card has nothing but numbers of the card between it and the block where its arms meet, both arms are
  // worked out and the card chooses. False: the bias is met there, and nothing has happened.
  bool numbersAlone(NodeRef condition, uint32_t block, uint32_t yes, uint32_t no, uint32_t meet) {
    if (meet >= m.body.blocks.size()) return false;
    const State before = state;
    const std::vector<Value> valuesBefore = looped[block] ? val : std::vector<Value>();
    const std::set<Branch> readBefore = read;
    const size_t probedBefore = out.probed.size();
    const uint32_t depthBefore = depth, atBefore = at;
    bool alone = true;
    tried.push_back(block);
    try {
      bothArms(condition, block, yes, no, meet);
    } catch (const NotNumbers&) {
      alone = false;
    } catch (const Refused&) {
      alone = false;
    }
    tried.pop_back();
    if (alone) return true;
    state = before, read = readBefore, depth = depthBefore, at = atBefore;
    out.probed.resize(probedBefore);
    if (looped[block]) val = valuesBefore;
    return false;
  }

  // A decision of the bias: both arms up to the block where they meet, and there a select of all that differs.
  void bothArms(NodeRef condition, uint32_t block, uint32_t yes, uint32_t no, uint32_t meet) {
    ++depth;
    const State before = state;
    const bool snapshot = looped[block];  // a loop runs blocks again: what they computed for one arm is gone then
    std::vector<Value> valuesBefore;
    if (snapshot) valuesBefore = val;
    const Terms within = g.within;
    if (tried.empty()) g.assume(g.within, condition, true);
    const uint32_t fromYes = region(yes, block, meet);
    const std::vector<Value> phisYes = phisOf(meet, fromYes);
    State one = std::move(state);
    std::vector<Value> valuesYes;
    if (snapshot) valuesYes = val, val = valuesBefore;
    state = before;
    g.within = within;
    if (tried.empty()) g.assume(g.within, condition, false);
    const uint32_t fromNo = region(no, block, meet);
    g.within = within;
    const std::vector<Value> phisNo = phisOf(meet, fromNo);
    --depth;
    auto pick = [&](NodeRef a, NodeRef b) {
      if (a != b && !tried.empty() && !(g[a].uniform && g[b].uniform)) throw NotNumbers{};
      return a == b ? a : g.select(condition, a, b);
    };
    if (snapshot)
      for (uint32_t i = 0; i < val.size(); ++i)
        if (!(val[i] == valuesYes[i])) val[i] = {pick(valuesYes[i].v, val[i].v), pick(valuesYes[i].q, val[i].q)};
    for (uint32_t k = 0; k < state.cells.size(); ++k) state.cells[k] = pick(one.cells[k], state.cells[k]);
    for (uint32_t k = 0; k < state.limits.size(); ++k)
      for (uint32_t j = 0; j < 5; ++j) state.limits[k][j] = pick(one.limits[k][j], state.limits[k][j]);
    for (const auto& [key, value] : one.branches) state.branches.try_emplace(key);
    for (auto& [key, value] : state.branches) {
      const auto other = one.branches.find(key);
      const Value o = other == one.branches.end() ? Value{} : other->second;
      value = {pick(o.v, value.v), pick(o.q, value.q)};
    }
    if (meet >= m.body.blocks.size()) return;
    const uint32_t first = m.body.blocks[meet].first;
    for (uint32_t k = 0; k < phisYes.size(); ++k)
      val[first + k] = {pick(phisYes[k].v, phisNo[k].v), pick(phisYes[k].q, phisNo[k].q)};
  }
  std::vector<Value> phisOf(uint32_t block, uint32_t from) const {
    std::vector<Value> out;
    if (block >= m.body.blocks.size()) return out;
    const ir::Block& b = m.body.blocks[block];
    for (uint32_t i = b.first; static_cast<AOp>(insts[i].op) == AOp::Phi; ++i)
      out.push_back(val[b.pred[0] == from ? insts[i].a : insts[i].b]);
    return out;
  }

  // ---- one instruction -------------------------------------------------------------------------
  void instruction(uint32_t i, const ir::Inst& x) {
    const AOp op = static_cast<AOp>(x.op);
    auto a = [&] {
      return val[x.a];
    };
    auto b = [&] {
      return val[x.b];
    };
    auto plain = [&](NodeRef v) {
      val[i] = {v, 0};
    };
    auto noCharge = [&](std::initializer_list<uint32_t> of) {
      for (uint32_t v : of)
        if (v != kNone32 && val[v].q != 0) throw Refused("a derivative by time that is no term of a contribution", at);
    };
    switch (op) {
      case AOp::Const: return plain(x.type == Type::String ? 0 : g.constant(m.consts[x.a]));
      case AOp::Param: return plain(card(Leaf::Param, x.a, [&](const ShapeCard& c) { return c.params[x.a]; }));
      case AOp::Potential: out.probed.emplace_back(x.a, x.b); return plain(g.sub(potential(x.a), potential(x.b)));
      case AOp::SysQuery: return plain(query(static_cast<Builtin>(x.a)));
      case AOp::Ddt:
        noCharge({x.a});
        val[i] = {0, a().v};
        return;
      case AOp::Neg: val[i] = {g.neg(a().v), g.neg(a().q)}; return;
      case AOp::Add: val[i] = {g.add(a().v, b().v), g.add(a().q, b().q)}; return;
      case AOp::Sub: val[i] = {g.sub(a().v, b().v), g.sub(a().q, b().q)}; return;
      case AOp::Mul:
        if (a().q != 0 || b().q != 0) {
          const Value rate = a().q != 0 ? a() : b(), factor = a().q != 0 ? b() : a();
          if (factor.q != 0 || !g[factor.v].uniform)
            throw Refused("a derivative by time times what depends on the bias", at);
          val[i] = {g.mul(factor.v, rate.v), g.mul(factor.v, rate.q)};
          return;
        }
        return plain(g.make(op, a().v, b().v, kNone32, x.type));
      case AOp::Div:
        noCharge({x.b});
        if (a().q != 0 && !g[b().v].uniform) throw Refused("a derivative by time over what depends on the bias", at);
        val[i] = {g.make(op, a().v, b().v, kNone32, x.type), a().q == 0 ? 0 : g.make(op, a().q, b().v)};
        return;
      case AOp::Select: {
        const NodeRef c = g.truth(val[x.a].v);
        val[i] = {g.select(c, val[x.b].v, val[x.c].v), g.select(c, val[x.b].q, val[x.c].q)};
        return;
      }
      case AOp::Call:
        noCharge({x.b, x.c});
        return plain(g.call(static_cast<Builtin>(x.a), val[x.b].v, x.c == kNone32 ? kNone32 : val[x.c].v));
      case AOp::CallN: return plain(callN(static_cast<Builtin>(x.a), x));
      case AOp::CallOp: return callOp(i, x);
      case AOp::Load: return plain(state.cells[cell(x)]);
      case AOp::Store:
        noCharge({x.c});
        state.cells[cell(x)] = val[x.c].v;
        return;
      case AOp::Same: return plain(0);  // whether a turn of a loop changed nothing: the loop runs its whole count
      case AOp::Cvt: noCharge({x.a}); return plain(convert(x));
      case AOp::ContribFlow: return contribute(x.a, x.b, kNone32, val[x.c]);
      case AOp::FlowProbe: val[i] = flowOf(x.a, x.b, kNone32); return;
      case AOp::FlowProbeKeyed: val[i] = flowOf(m.keyed[x.a].pos, m.keyed[x.a].neg, x.a); return;
      case AOp::ContribKeyed: {
        const AmirModule::KeyedBranch& k = m.keyed[x.a];
        return x.b != 0 ? contribute(k.pos, k.neg, x.a, val[x.c]) : hold(k.pos, k.neg, val[x.c]);
      }
      case AOp::ContribPotential: return hold(x.a, x.b, val[x.c]);
      case AOp::SysTask: return task(static_cast<SysTask>(x.a));
      case AOp::JacResist:
      case AOp::JacReact:
      case AOp::Arg: return;
      case AOp::FlowUnknown: throw Refused("the flow of a branch, read", at);
      case AOp::ContribIndirect: throw Refused("an indirect branch assignment", at);
      default: break;
    }
    if (x.b != kNone32) noCharge({x.b});
    noCharge({x.a});
    if (x.type == Type::String) throw Refused("a string", at);
    plain(g.make(op, a().v, x.b == kNone32 ? kNone32 : b().v, kNone32, x.type));
  }

  template <class Of>
  NodeRef card(Leaf kind, uint32_t number, Of&& of) {
    std::vector<double> v;
    for (const ShapeCard& c : in.cards) v.push_back(of(c));
    return g.cardLeaf(kind, number, v);
  }
  NodeRef query(Builtin b) {
    const NodeRef T = card(Leaf::Temperature, 0, [](const ShapeCard& c) { return c.temperature; });
    if (b == Builtin::Temperature) return T;
    if (b == Builtin::Abstime) return g.leaf(Leaf::Field, 1);
    if (b != Builtin::Vt) throw Refused("`" + std::string(info(b).spelling) + "`", at);
    return g.make(AOp::Div, g.make(AOp::Mul, g.constant(1.380649e-23), T), g.constant(1.602176634e-19));
  }
  NodeRef convert(const ir::Inst& x) {
    const NodeRef a = val[x.a].v;
    if (insts[x.a].type == x.type) return a;
    throw Refused("a 64-bit integer", at);
  }
  uint32_t cell(const ir::Inst& x) {
    const AmirModule::MemoryVar& v = m.memory[x.a];
    if (v.type == Type::String) throw Refused("a string variable", at);
    if (x.b == kNone32) return v.first;
    if (!tried.empty() && !g.known(val[x.b].v)) throw NotNumbers{};
    const int64_t k = g.wholeNumber(val[x.b].v, at, "an index of an array");
    if (k < 0 || k >= int64_t(v.count)) throw Refused("an index outside its array", at);
    return v.first + static_cast<uint32_t>(k);
  }

  NodeRef callN(Builtin b, const ir::Inst& x) {
    const std::vector<uint32_t> cells = argCellsOf(m, x);
    auto arg = [&](size_t k) {
      return val[insts[cells[k]].a].v;
    };
    switch (b) {
      case Builtin::WhiteNoise:
      case Builtin::FlickerNoise:
      case Builtin::NoiseTable:
      case Builtin::NoiseTableLog:
      case Builtin::AcStim: return 0;
      case Builtin::Mfactor:  // (with an argument: AmirModule::Core::fields)
        if (!cells.empty()) throw Refused("what the simulator says of the analysis", at);
        return g.leaf(Leaf::Field, 0);
      case Builtin::PortConnected: return g.constant(1.0);
      case Builtin::ParamGiven: {
        const uint32_t k = constantIndex(m, x);
        if (k == kNone32) throw Refused("`$param_given` of a parameter that is not named", at);
        return card(Leaf::Given, k, [&](const ShapeCard& c) { return c.given[k] ? 1.0 : 0.0; });
      }
      case Builtin::Simparam: {
        const std::string name = cells.empty() ? "" : constantText(m, cells[0]).value_or("");
        const auto k = static_cast<uint32_t>(std::ranges::find(in.simparams, name) - in.simparams.begin());
        if (k >= in.simparams.size()) throw Refused("`$simparam(\"" + name + "\")`", at);
        const NodeRef v = card(Leaf::Simparam, k, [&](const ShapeCard& c) { return c.simparams[k]; });
        if (cells.size() < 2) return v;
        return g.select(g.make(AOp::CmpNe, v, v), arg(1), v);  // NaN: the simulator has none of the name
      }
      case Builtin::Analysis: {
        bool is = false;
        for (uint32_t c : cells) {
          const std::string name = constantText(m, c).value_or("");
          if (name == kStaticField)
            throw Refused("whether time stands still: an `idt` with an initial condition, or `analysis(\"static\")`",
                          at);
          const vams_str text{name.data(), name.size()};
          vams_step dc{};
          dc.analysis = VAMS_SIM_DC;
          is = is || vams_sys_analysis(&dc, &text, 1);
        }
        return g.constant(is ? 1.0 : 0.0);
      }
      default: break;
    }
    if (info(b).cls != BuiltinClass::MathN) throw Refused("`" + std::string(info(b).spelling) + "`", at);
    for (uint32_t c : cells)
      if (val[insts[c].a].q != 0) throw Refused("a derivative by time that is no term of a contribution", at);
    // One or two arguments; what the card decides is computed whatever the function.
    if (cells.empty() || cells.size() > 2) throw Refused("`" + std::string(info(b).spelling) + "`", at);
    return g.callN(b, arg(0), cells.size() > 1 ? arg(1) : kNone32);
  }

  void callOp(uint32_t i, const ir::Inst& x) {
    const Builtin b = static_cast<Builtin>(x.a);
    if (b == Builtin::Ddx) {
      const std::vector<uint32_t> of = argCellsOf(m, x);
      const NodeRef v = val[insts[of[0]].a].v, by = val[insts[of[1]].a].v;
      const auto u = static_cast<uint32_t>(g.on(by, 0));
      if (u >= m.nets.size()) throw Refused("`ddx` by a flow", at);
      const NodeRef leaf = g.leaf(Leaf::Unknown, u);
      val[i] = {g.frozen(partials(g, {&v, 1}, {&leaf, 1})[0][0]), 0};
      return;
    }
    if (b != Builtin::Limit) throw Refused("`" + std::string(info(b).spelling) + "`", at);
    const std::vector<uint32_t> cells = argCellsOf(m, x);
    std::array<NodeRef, 5>& site = state.limits[limitOf[i]];
    site[0] = g.constant(1.0);
    for (size_t k = 2; k < std::min<size_t>(cells.size(), 6); ++k) site[k - 1] = val[insts[cells[k]].a].v;
    val[i] = val[insts[cells[0]].a];  // the point it is given is limited
  }

  void contribute(uint32_t pos, uint32_t neg, uint32_t key, Value v) {
    if (pos == neg) return;
    if (pos > neg) std::swap(pos, neg), v = {g.neg(v.v), g.neg(v.q)};  // (ground is the largest)
    if (read.contains({pos, neg, key}) && !(v == Value{}))
      throw Refused("a flow that is read before all of it is contributed", at);
    Value& sum = state.branches[{pos, neg, key}];
    sum = {g.add(sum.v, v.v), g.add(sum.q, v.q)};
  }
  // Everything contributed to a branch so far; nothing may come after.
  Value flowOf(uint32_t pos, uint32_t neg, uint32_t key) {
    const Branch branch{std::min(pos, neg), std::max(pos, neg), key};
    read.insert(branch);
    const auto sum = state.branches.find(branch);
    if (sum == state.branches.end()) return {};
    return pos < neg ? sum->second : Value{g.neg(sum->second.v), g.neg(sum->second.q)};
  }
  void hold(uint32_t pos, uint32_t neg, Value v) {
    if (v.q != 0 || !g.isZero(v.v)) throw Refused("a voltage source or an inductance", at);
    if (depth != 0) throw Refused("a branch that the bias switches between a potential and a flow", at);
    out.shorts.emplace_back(pos, neg);
  }
  void task(SysTask t) const {
    switch (info(t).kind) {
      case SysTaskKind::Display: return;
      case SysTaskKind::Severity:
        if (t != SysTask::Fatal && t != SysTask::Error) return;
        if (!tried.empty()) return;  // what the card alone decides `finish` has asked: such a card is none
        [[fallthrough]];
      default: throw Refused("`" + std::string(info(t).spelling) + "`", at);
    }
  }

  Graph& g;
  const WalkInput& in;
  const AmirModule& m;
  const std::vector<ir::Inst>& insts;
  const ir::Dominators after;  // the postdominators
  std::vector<Value> val;
  std::vector<uint8_t> looped;
  std::vector<uint32_t> limitOf;
  State state;
  std::set<Branch> read;  // whose flow has been asked for
  Walked out;
  uint32_t at = 0, depth = 0, steps = 0;
  std::vector<uint32_t> tried;  // the blocks whose two arms are being tried as numbers, one within the other
  std::vector<uint32_t> open;   // ... and those that a decision of the bias ends, whose arms are being walked
  static constexpr int kTurns = 100;
};

}  // namespace

Walked walk(Graph& g, const WalkInput& in) {
  return Walker(g, in).run();
}

}  // namespace vams::be
