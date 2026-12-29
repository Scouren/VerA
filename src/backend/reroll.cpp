// Repeated instances share one kernel: see reroll.h.
#include "reroll.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <map>
#include <numeric>
#include <unordered_map>

#include "../../runtime/vams_model.h"
#include "vams/base/hash.h"
#include "vams/base/pair_table.h"

namespace vams::be {
namespace {

bool isValue(ir::Operand k) {
  return k == ir::Operand::V || k == ir::Operand::O;
}
bool isLeafOp(AOp op) {
  return op == AOp::Const || op == AOp::Param || op == AOp::SysQuery || op == AOp::ParamIn || op == AOp::CallN;
}

// What a parameter slot of a class reads: the parameter's value; in set-up code
// (AmirModule::setup) also what the card gives it, and whether it gives anything.
enum CardKind : uint32_t {
  CardValue = 0,
  CardIn = 1,
  CardGiven = 2,
  CardMemory = 3
};  // CardMemory: no parameter, a variable in memory (RollInput)
constexpr uint32_t kCardKindShift = 30;

// The branch flow a contribution goes to the equation of, or kNone32.
struct FlowOf {
  uint32_t nets, flows;
  mutable PairTable pairs;  // (its find() is not const)
  std::vector<uint32_t> ofPair;
  explicit FlowOf(const RollInput& in) : nets(in.nets), flows(static_cast<uint32_t>(in.flows.size())), pairs(flows) {
    for (uint32_t k = 0; k < flows; ++k)
      if (in.beside.empty() || !in.beside[k])
        if (pairs.add(in.flows[k].pos, in.flows[k].neg) == ofPair.size()) ofPair.push_back(k);
  }
  uint32_t operator()(const ir::Inst& in) const {
    if (in.a != kNone32 && in.a - nets < flows) return in.a - nets;
    const uint32_t p = ofPair.empty() ? PairTable::kNone : pairs.find(in.a, in.b);
    return p == PairTable::kNone ? kNone32 : ofPair[p];
  }
};

// ---- components ------------------------------------------------------------------------------
struct Sets {  // union-find; the smallest member names the set
  std::vector<uint32_t> up;
  explicit Sets(uint32_t n) : up(n) { std::iota(up.begin(), up.end(), 0u); }
  uint32_t find(uint32_t v) {
    while (up[v] != v) v = up[v] = up[up[v]];
    return v;
  }
  void join(uint32_t a, uint32_t b) {
    a = find(a), b = find(b);
    if (a != b) up[std::max(a, b)] = std::min(a, b);
  }
};

// One component written down without the names of its nets, parameters and state: two
// components with the same words compute the same.
class Canon {
 public:
  // `params`, `storeNet`: see RollInput.
  Canon(const AmirModule& module, uint32_t params, uint32_t storeNet)
      : m(module),
        body(module.body),
        params_(params),
        storeNet_(storeNet),
        at_(body.insts.size(), 0),
        seen_(body.insts.size(), 0) {}

  std::vector<uint32_t> words;                // the structure
  std::vector<uint32_t> order;                // the body's instructions, operands first (leaves are not listed)
  std::vector<uint32_t> nets, cards, consts;  // what each slot is: a net, a parameter, a `const` instruction
  std::vector<uint32_t> states, flows;        // ... the state of each ddt(); the component's own branch flows
  std::vector<uint32_t> memory;               // ... its variables,
  std::vector<uint8_t> loads, stores;         // ... and whether it loads (1 + the Type) and stores each

  void start() {
    words.clear(), order.clear(), nets.clear(), cards.clear(), consts.clear(), states.clear(), flows.clear();
    memory.clear(), loads.clear(), stores.clear();
    ++epoch_;
  }
  // What an instruction's word says besides its op and type.
  enum : uint32_t {
    kConst = 0x10000,
    kCard = 0x20000,
    kEffect = 0x40000,
    kOnBranch = 0x80000,
    kFlow = 0x1000000,
    kStore = 0x2000000,
    kAnyReal = 0xffffffffu
  };
  uint32_t contribs = 0;
  bool parallel = false;  // two of its flows lie side by side: the class could not tell them apart
  // The effects of one component, in the order of the body; `slot`: RollPlan::slot.
  // An id past the body is a branch flow; `flowOf`: see classify().
  template <class FlowOf>
  void effects(std::span<const uint32_t> ids, std::span<const AmirModule::FlowBranch> branches, const FlowOf& flowOf,
               std::vector<uint32_t>& slot, std::vector<uint32_t>& flowSlot) {
    contribs = 0;
    std::vector<std::pair<uint32_t, uint32_t>> between;
    for (uint32_t id : ids) {
      if (id >= body.insts.size()) {
        const uint32_t k = id - static_cast<uint32_t>(body.insts.size());
        words.push_back(kFlow | uint32_t(branches[k].probeOnly));
        words.push_back(netSlot(branches[k].pos));
        words.push_back(netSlot(branches[k].neg));
        flowSlot[k] = static_cast<uint32_t>(flows.size());
        flows.push_back(k);
        between.push_back(std::minmax({branches[k].pos, branches[k].neg}));
        continue;
      }
      const ir::Inst& in = body.insts[id];
      const AOp op = static_cast<AOp>(in.op);
      const uint32_t v = op == AOp::ParamSet || op == AOp::ParamCheck ? in.b : in.c;
      value(v);
      if (const uint32_t k = flowOf(in); k != kNone32) {                       // to a branch whose flow is an unknown
        const bool same = in.a == branches[k].pos || in.a == branches[k].neg;  // else RollInput::beside
        words.push_back(in.op | kEffect | kOnBranch);
        words.push_back(operand(v));
        words.push_back(netSlot(same ? in.a : branches[k].pos));
        words.push_back(netSlot(same ? in.b : branches[k].neg));
        continue;
      }
      if (op == AOp::ContribFlow && in.a != kNone32 && in.a >= storeNet_) {
        words.push_back(kEffect | kStore);
        words.push_back(operand(v));
        const uint32_t k = memorySlot(in.a - storeNet_);
        words.push_back(k);
        stores[k] = 1;
        continue;
      }
      words.push_back(in.op | kEffect);
      words.push_back(operand(v));
      slot[id] = contribs++;
    }
    std::ranges::sort(between);
    parallel = std::ranges::adjacent_find(between) != between.end();
  }
  // The operand as the class names it (after value()).
  enum Tag : uint32_t { Local = 0, ConstSlot = 1, CardSlot = 2, Sys = 3 };
  static constexpr uint32_t kTagShift = 30,
                            kVariable = 1u << 29;  // kVariable: of a CardSlot: the slot is one of `memory`
  uint32_t operand(uint32_t v) {
    const ir::Inst& in = body.insts[v];
    switch (static_cast<AOp>(in.op)) {
      case AOp::Const: return uint32_t(ConstSlot) << kTagShift | at_[v];
      case AOp::Param:
      case AOp::ParamIn:
      case AOp::CallN: return uint32_t(CardSlot) << kTagShift | at_[v];
      case AOp::SysQuery: return uint32_t(Sys) << kTagShift | in.a;
      default: return at_[v];
    }
  }
  uint32_t netSlot(uint32_t net) {
    if (net == kNone32) return kNone32;
    for (uint32_t i = 0; i < nets.size(); ++i)  // a handful
      if (nets[i] == net) return i;
    nets.push_back(net);
    return static_cast<uint32_t>(nets.size() - 1);
  }
  uint32_t memorySlot(uint32_t v) {
    const size_t at = std::ranges::find(memory, v) - memory.begin();
    if (at == memory.size()) memory.push_back(v), loads.push_back(0), stores.push_back(0);
    return static_cast<uint32_t>(at);
  }

 private:
  bool fresh(uint32_t v) {
    if (seen_[v] == epoch_) return false;
    seen_[v] = epoch_;
    return true;
  }
  void leaf(uint32_t v) {
    if (!fresh(v)) return;
    const ir::Inst& in = body.insts[v];
    if (static_cast<AOp>(in.op) == AOp::Const) {
      at_[v] = static_cast<uint32_t>(consts.size());
      consts.push_back(v);
      // The value is not part of the structure, unless code generation looks at it: zeros
      // (a zero current is left out) and what is not finite.
      const double c = m.consts[in.a];
      words.push_back(uint32_t(in.type) << 8 | kConst);
      if (c == 0.0 || !std::isfinite(c)) {
        const uint64_t bits = std::bit_cast<uint64_t>(c);
        words.push_back(static_cast<uint32_t>(bits));
        words.push_back(static_cast<uint32_t>(bits >> 32));
      } else {
        words.push_back(kAnyReal);
      }
    } else if (static_cast<AOp>(in.op) == AOp::Param && in.a >= params_) {
      const uint32_t k = memorySlot(in.a - params_);
      loads[k] = static_cast<uint8_t>(1 + idx(in.type));
      at_[v] = kVariable | k;
      words.push_back(uint32_t(in.type) << 8 | kCard | CardMemory << 20);
      words.push_back(k);
    } else if (static_cast<AOp>(in.op) != AOp::SysQuery) {
      at_[v] = static_cast<uint32_t>(cards.size());
      uint32_t card = in.a, kind = CardValue;
      if (static_cast<AOp>(in.op) == AOp::ParamIn) kind = CardIn;
      if (static_cast<AOp>(in.op) == AOp::CallN) {  // $param_given(p): one argument, the parameter's number
        kind = CardGiven;
        card = static_cast<uint32_t>(m.consts[body.insts[body.insts[in.b].a].a]);
      }
      cards.push_back(card | kind << kCardKindShift);
      words.push_back(uint32_t(in.type) << 8 | kCard | kind << 20);
    }
  }
  struct Frame {
    uint32_t id, next;
  };
  void value(uint32_t root) {  // depth first, without recursion: a chain can be as long as the body
    std::vector<Frame>& stack = stack_;
    auto enter = [&](uint32_t v) {
      if (isLeafOp(static_cast<AOp>(body.insts[v].op)))
        leaf(v);
      else if (fresh(v))
        stack.push_back({v, 0});
    };
    enter(root);
    while (!stack.empty()) {
      Frame& f = stack.back();
      const ir::Inst& in = body.insts[f.id];
      const ir::OpInfo& oi = kAmirOps[in.op];
      const std::array<std::pair<ir::Operand, uint32_t>, 3> ops{{{oi.a, in.a}, {oi.b, in.b}, {oi.c, in.c}}};
      while (f.next < 3 && !(isValue(ops[f.next].first) && ops[f.next].second != kNone32)) ++f.next;
      if (f.next < 3) {
        enter(ops[f.next++].second);  // may move `f`
        continue;
      }
      const uint32_t id = f.id;
      stack.pop_back();
      words.push_back(in.op | uint32_t(in.type) << 8);
      for (auto [kind, v] : ops)
        if (kind == ir::Operand::N)
          words.push_back(netSlot(v));
        else if (isValue(kind))
          words.push_back(v == kNone32 ? kNone32 : operand(v));
        else if (kind == ir::Operand::B || kind == ir::Operand::U)
          words.push_back(v);
        else if (kind == ir::Operand::S)
          states.push_back(v);
      at_[id] = static_cast<uint32_t>(order.size());
      order.push_back(id);
    }
  }

  const AmirModule& m;
  const ir::Body& body;
  uint32_t params_, storeNet_;
  std::vector<uint32_t> at_,
      seen_;  // per instruction: its number in the component; the component that numbered it last
  uint32_t epoch_ = 0;
  std::vector<Frame> stack_;
};

struct Class {
  std::vector<uint32_t> words, order, effects, consts;  // of the first component
  std::vector<uint32_t> constIds;                       // [component * consts + slot]: the `const` instructions
  RollClass out;
};

// The class as a module, from its first component.
void buildSub(const AmirModule& m, Class& c) {
  const ir::Body& body = m.body;
  RollClass& r = c.out;
  const size_t slots = c.consts.size();
  auto bitsOf = [&](uint32_t id) {
    return std::bit_cast<uint64_t>(m.consts[body.insts[id].a]);
  };
  std::vector<uint32_t> tableOf(slots, kNone32);
  for (size_t k = 0; k < slots; ++k)
    for (uint32_t i = 1; i < r.count && tableOf[k] == kNone32; ++i)
      if (bitsOf(c.constIds[i * slots + k]) != bitsOf(c.constIds[k])) tableOf[k] = r.tables++;
  for (uint32_t i = 0; r.tables && i < r.count; ++i)
    for (size_t k = 0; k < slots; ++k)
      if (tableOf[k] != kNone32) r.constant.push_back(m.consts[body.insts[c.constIds[i * slots + k]].a]);
  AmirModule& sub = r.sub;
  sub.name = m.name;
  sub.nets.assign(r.inputs + r.contribs, m.name);
  sub.params.assign(r.cards + r.tables, m.name);
  sub.paramDefaults.assign(r.cards + r.tables, 0.0);
  for (uint32_t k = 0; k < r.loads.size(); ++k)
    sub.memory.push_back(
        AmirModule::MemoryVar{m.name, r.loads[k] ? static_cast<Type>(r.loads[k] - 1) : Type::Real, k, 1, {}});
  AmirBuilder b(sub, false, FpModel::Exact, c.order.size() + slots + 8);
  std::vector<uint32_t> idOf(c.order.size()), constOf(slots);
  uint32_t contribs = 0;
  for (size_t k = 0; k < slots; ++k) {
    const ir::Inst& in = body.insts[c.consts[k]];
    constOf[k] = tableOf[k] == kNone32 ? b.constant(m.consts[in.a], in.type)
                                       : b.value(AOp::Param, in.type, r.cards + tableOf[k]);
  }
  // The words, read back: they name every operand as the class does.
  size_t w = 0;
  std::vector<Type> cardType;
  std::vector<uint32_t> loaded(r.loads.size(), kNone32);  // first of all: before any store
  for (uint32_t k = 0; k < r.loads.size(); ++k)
    if (r.loads[k]) loaded[k] = b.value(AOp::Load, static_cast<Type>(r.loads[k] - 1), k);
  auto operandOf = [&](uint32_t code) {
    if (code == kNone32) return kNone32;
    const uint32_t at = code & ((1u << Canon::kTagShift) - 1);
    switch (code >> Canon::kTagShift) {
      case Canon::ConstSlot: return constOf[at];
      case Canon::CardSlot:
        return at & Canon::kVariable ? loaded[at & ~Canon::kVariable] : b.value(AOp::Param, cardType[at], at);
      case Canon::Sys: return b.value(AOp::SysQuery, Type::Real, at);
      default: return idOf[at];
    }
  };
  size_t local = 0;
  while (w < c.words.size()) {
    const uint32_t head = c.words[w++];
    const AOp op = static_cast<AOp>(head & 0xff);
    const Type type = static_cast<Type>(head >> 8 & 0xff);
    if (head & Canon::kFlow) {
      const uint32_t pos = c.words[w++], neg = c.words[w++];
      sub.flows.push_back(AmirModule::FlowBranch{pos, neg, (head & 1) != 0});
      continue;
    }
    if (head & Canon::kConst) {
      w += c.words[w] == Canon::kAnyReal ? 1 : 2;
      continue;
    }
    if ((head & Canon::kCard) && (head >> 20 & 3) == CardMemory) {
      ++w;
      continue;
    }
    if (head & Canon::kCard) {
      cardType.push_back(type);
      continue;
    }
    if (head & Canon::kEffect) {
      const uint32_t value = operandOf(c.words[w++]);
      if (head & Canon::kStore) {
        b.effect(AOp::Store, c.words[w++], kNone32, value);
        continue;
      }
      if (head & Canon::kOnBranch) {
        const uint32_t pos = c.words[w++], neg = c.words[w++];
        b.effect(op, pos, neg, value);
        continue;
      }
      b.effect(AOp::ContribFlow, r.inputs + contribs++, kNone32, value);
      continue;
    }
    const ir::OpInfo& oi = kAmirOps[idx(op)];
    std::array<uint32_t, 3> v{kNone32, kNone32, kNone32};
    int at = 0;
    for (ir::Operand kind : {oi.a, oi.b, oi.c}) {
      if (kind == ir::Operand::N || kind == ir::Operand::B || kind == ir::Operand::U)
        v[at] = c.words[w++];
      else if (isValue(kind))
        v[at] = operandOf(c.words[w++]);
      else if (kind == ir::Operand::S)
        v[at] = sub.numStates++;
      ++at;
    }
    idOf[local++] = b.value(op, type, v[0], v[1], v[2]);
  }
  b.effect(AOp::Ret);
}

// Sorts the components (effects[first[c]] ...: the effects of component c) into classes;
// fills classes, classOf, indexOf and slot. `flowOf`:
// the branch flow a contribution goes to the equation of, or kNone32. False: too little is
// repeated.
template <class FlowOf>
bool classify(const AmirModule& m, std::span<const uint32_t> first, std::span<const uint32_t> effects,
              std::span<const AmirModule::FlowBranch> branches, const FlowOf& flowOf, bool always, RollPlan& plan,
              uint32_t params = kNone32, uint32_t storeNet = kNone32) {
  const size_t n = bodySize(m);
  const uint32_t comps = static_cast<uint32_t>(first.size() - 1);
  Canon canon(m, params, storeNet);
  std::vector<Class> classes;
  std::unordered_map<uint64_t, std::vector<uint32_t>> byHash;
  plan.classOf.resize(comps);
  plan.indexOf.resize(comps);
  size_t work = 0, unique = 0;
  for (uint32_t c = 0; c < comps; ++c) {
    canon.start();
    const std::span<const uint32_t> own = effects.subspan(first[c], first[c + 1] - first[c]);
    canon.effects(own, branches, flowOf, plan.slot, plan.flowSlot);
    if (canon.parallel) return false;
    work += canon.order.size();
    if (work > n * 2 && !always) return false;  // too much would be computed more than once
    std::vector<uint32_t>& same = byHash[hashBytes(canon.words.data(), canon.words.size() * 4)];
    uint32_t cls = kNone32;
    for (uint32_t k : same)
      if (classes[k].words == canon.words) cls = k;
    if (cls == kNone32) {
      unique += canon.order.size() + own.size();
      if (unique > n / 3 && !always) return false;  // no repetition
      cls = static_cast<uint32_t>(classes.size());
      same.push_back(cls);
      Class& k = classes.emplace_back();
      k.words = canon.words;
      k.order = canon.order;
      k.consts = canon.consts;
      k.out.inputs = static_cast<uint32_t>(canon.nets.size());
      k.out.cards = static_cast<uint32_t>(canon.cards.size());
      k.out.contribs = canon.contribs;
      k.out.loads = canon.loads, k.out.stores = canon.stores;
    }
    Class& k = classes[cls];
    plan.classOf[c] = cls;
    plan.indexOf[c] = k.out.count++;
    k.out.net.insert(k.out.net.end(), canon.nets.begin(), canon.nets.end());
    k.out.card.insert(k.out.card.end(), canon.cards.begin(), canon.cards.end());
    k.out.flow.insert(k.out.flow.end(), canon.flows.begin(), canon.flows.end());
    k.out.state.insert(k.out.state.end(), canon.states.begin(), canon.states.end());
    k.out.memory.insert(k.out.memory.end(), canon.memory.begin(), canon.memory.end());
    k.constIds.insert(k.constIds.end(), canon.consts.begin(), canon.consts.end());
  }
  for (Class& c : classes) {
    buildSub(m, c);
    plan.classes.push_back(std::move(c.out));
  }
  return true;
}

}  // namespace

size_t rollSize(const AmirModule& m) {
  return bodySize(m) + 8 * m.flows.size();
}
bool worthRolling(const RollPlan& plan, size_t size, uint32_t lanes) {
  size_t filled = 0, vectors = 0;  // of components, each as often as its class has instructions
  for (const RollClass& r : plan.classes) {
    const size_t weight = r.sub.body.insts.size();
    filled += r.count * weight, vectors += (r.count + lanes - 1) / lanes * weight;
  }
  return filled * 20 >= vectors * lanes * (size < 4096 ? 13 : 9) && size * filled >= 2000 * vectors;
}
std::optional<RollPlan> planRoll(const RollInput& input, bool always) {
  const AmirModule& m = input.m;
  const ir::Body& body = m.body;
  const uint32_t n = static_cast<uint32_t>(body.insts.size()), F = static_cast<uint32_t>(input.flows.size());
  if (body.blocks.size() != 1) return std::nullopt;
  const FlowOf flowOf(input);
  // What depends on an unknown ties the contributions that use it together; what does not
  // (parameters, temperature, time, constants) is computed for each component again, as is
  // the difference of two potentials. Contributions to a branch whose flow is an unknown make
  // one equation, and a variable that is stored ties its store and all that reads it. The flows stand behind the
  // instructions, and the variables behind them.
  const uint32_t M = static_cast<uint32_t>(input.memory.size()), firstStore = M ? input.storeNet() : kNone32,
                 firstLoad = M ? input.params : kNone32;
  std::vector<uint8_t> moving(n, 0), stored(M, 0);
  Sets sets(n + F + M);
  auto storeOf = [&](const ir::Inst& in) {
    return static_cast<AOp>(in.op) == AOp::ContribFlow && in.a != kNone32 && in.a >= firstStore ? in.a - firstStore
                                                                                                : kNone32;
  };
  for (uint32_t i = 0; i < n; ++i)
    if (const uint32_t v = storeOf(body.insts[i]); v != kNone32) stored[v] = 1, sets.join(i, n + F + v);
  for (uint32_t i = 0; i < n; ++i) {
    const ir::Inst& in = body.insts[i];
    const ir::OpInfo& oi = kAmirOps[in.op];
    const AOp op = static_cast<AOp>(in.op);
    if (op == AOp::FlowUnknown)
      return std::nullopt;  // the body reads flows as nets (RollInput): the key does not name one
    if (op == AOp::Param && in.a >= firstLoad && in.a != kNone32 && stored[in.a - firstLoad])
      moving[i] = 1, sets.join(i, n + F + in.a - firstLoad);
    if (op == AOp::Potential || op == AOp::JacResist || op == AOp::JacReact)
      continue;  // the kernels make their own derivatives
    auto use = [&](ir::Operand kind, uint32_t v) {
      if (!isValue(kind) || v == kNone32) return;
      const bool potential = static_cast<AOp>(body.insts[v].op) == AOp::Potential;
      if (!moving[v] && !potential) return;
      if (oi.flags & ir::Pure) moving[i] = 1;
      if (!potential) sets.join(i, v);
    };
    use(oi.a, in.a);
    use(oi.b, in.b);
    use(oi.c, in.c);
    if (op == AOp::ContribFlow || op == AOp::ContribPotential) {
      const uint32_t k = flowOf(in);
      if (k != kNone32)
        sets.join(i, n + k);
      else if (op == AOp::ContribPotential)
        return std::nullopt;
    } else if (!(oi.flags & ir::Pure) && op != AOp::Ret) {
      return std::nullopt;
    }
  }
  RollPlan plan;
  plan.component.assign(n, kNone32);
  plan.slot.assign(n, kNone32);
  plan.flowComponent.assign(F, kNone32);
  plan.flowSlot.assign(F, kNone32);
  std::vector<uint32_t> compOfSet(n + F, kNone32), first;  // first: per component, where its effects begin
  uint32_t comps = 0;
  auto isEffect = [&](uint32_t i) {
    return i >= n || static_cast<AOp>(body.insts[i].op) == AOp::ContribFlow ||
           static_cast<AOp>(body.insts[i].op) == AOp::ContribPotential;
  };
  auto component = [&](uint32_t i) -> uint32_t& {
    return i < n ? plan.component[i] : plan.flowComponent[i - n];
  };
  for (uint32_t i = 0; i < n + F; ++i) {
    if (!isEffect(i)) continue;
    uint32_t& c = compOfSet[sets.find(i)];
    if (c == kNone32) c = comps++, first.push_back(0);
    component(i) = c;
    ++first[c];
  }
  if (comps == 0) return std::nullopt;
  first.push_back(0);
  std::exclusive_scan(first.begin(), first.end(), first.begin(), 0u);
  std::vector<uint32_t> effects(first.back());
  {
    std::vector<uint32_t> at(first.begin(), first.end() - 1);
    for (uint32_t i = 0; i < n + F; ++i)
      if (isEffect(i)) effects[at[component(i)]++] = i;
  }
  if (!classify(m, first, effects, input.flows, flowOf, always, plan, firstLoad, firstStore)) return std::nullopt;
  return plan;
}

// ---- the kernels over the tables ----------------------------------------------------------------
namespace {

// A function being written: loops and vectors of `W` doubles.
struct Writer {
  Unit& x;
  LLVMBuilderRef b;
  LLVMValueRef fn;
  unsigned W;

  LLVMTypeRef ints() const { return LLVMVectorType(x.i32, W); }
  LLVMValueRef at(LLVMTypeRef ty, LLVMValueRef base, LLVMValueRef index) const {
    return LLVMBuildGEP2(b, ty, base, &index, 1, "");
  }
  LLVMValueRef add(LLVMValueRef v, LLVMValueRef w) const { return LLVMBuildAdd(b, v, w, ""); }
  LLVMValueRef load(LLVMTypeRef ty, LLVMValueRef ptr, unsigned align) const {
    LLVMValueRef v = LLVMBuildLoad2(b, ty, ptr, "");
    LLVMSetAlignment(v, align);
    return v;
  }
  void store(LLVMValueRef v, LLVMValueRef ptr, unsigned align) const {
    LLVMSetAlignment(LLVMBuildStore(b, v, ptr), align);
  }
  LLVMValueRef word(LLVMValueRef table, LLVMValueRef index) const {
    return LLVMBuildSExt(b, load(x.i32, at(x.i32, table, index), 4), x.i64, "");
  }
  // base[index[lane]]. Fewer than 8 lanes one by one: AVX2's gather is no faster, and slow on some processors; SSE has none.
  LLVMValueRef gather(LLVMValueRef base, LLVMValueRef index) const {
    const LLVMTypeRef ty = x.vec(W);
    if (W >= 8) {
      LLVMValueRef lanes = load(ints(), index, 4);
      return maskedGather(x, b, ty, LLVMBuildGEP2(b, x.f64, base, &lanes, 1, ""), 8,
                          LLVMConstAllOnes(LLVMVectorType(x.i1, W)), LLVMGetPoison(ty));
    }
    LLVMValueRef v = LLVMGetPoison(ty);
    for (unsigned l = 0; l < W; ++l)
      v = LLVMBuildInsertElement(b, v, load(x.f64, at(x.f64, base, word(index, x.ci64(l))), 8), x.ci32(l), "");
    return v;
  }
  void scatter(LLVMValueRef v, LLVMValueRef base, LLVMValueRef index) const {
    if (W >= 8) {
      LLVMValueRef lanes = load(ints(), index, 4);
      return maskedScatter(x, b, v, LLVMBuildGEP2(b, x.f64, base, &lanes, 1, ""), 8,
                           LLVMConstAllOnes(LLVMVectorType(x.i1, W)));
    }
    for (unsigned l = 0; l < W; ++l)
      store(LLVMBuildExtractElement(b, v, x.ci32(l), ""), at(x.f64, base, word(index, x.ci64(l))), 8);
  }
  LLVMBasicBlockRef block(const char* label) const { return LLVMAppendBasicBlockInContext(x.c, fn, label); }
  // for (i = from; i < to; i += step) body(i)
  template <class F>
  void loop(LLVMValueRef from, LLVMValueRef to, unsigned step, const char* label, F&& inner) const {
    LLVMBasicBlockRef before = LLVMGetInsertBlock(b), run = block(label), done = block("done");
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, from, to, ""), run, done);
    LLVMPositionBuilderAtEnd(b, run);
    LLVMValueRef i = LLVMBuildPhi(b, x.i64, "i");
    inner(i);
    LLVMValueRef next = add(i, x.ci64(step));
    LLVMBasicBlockRef last = LLVMGetInsertBlock(b);
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, next, to, ""), run, done);
    LLVMAddIncoming(i, &from, &before, 1);
    LLVMAddIncoming(i, &next, &last, 1);
    LLVMPositionBuilderAtEnd(b, done);
  }
};

// ToCardR, ToCardQ: JR and JQ again, for the entries that the card and the temperature decide. They stand in the cache:
// the set-up adds them up, an evaluation copies them.
enum Target : uint32_t { ToRes, ToChg, ToJr, ToJq, ToCardR, ToCardQ, kTargets };
constexpr uint32_t kLongestRun = 8;       // terms of a sum that is written out; a longer one is a loop
constexpr uint32_t kNegative = 1u << 31;  // of a term's position; of a row: it goes on from an earlier tile
constexpr uint32_t kFromZero = 1u << 30;  // of a row: Group::fromZero

// Rows whose sums look alike: as many terms, of the same signs.
struct Group {
  Target target;
  bool goesOn;            // adds to what an earlier tile left in the row
  bool fromZero;          // 0 plus the first term, not the first term (-0 becomes 0)
  uint32_t terms, signs;  // bit k: term k is subtracted
  // The rows are taken a vector at a time. Column 0 is the row, column k + 1 the position of
  // term k. `slices`: the columns that are consecutive numbers in every vector.
  uint32_t slices;
  std::vector<uint32_t> range;  // per tile, its first vector and its end
  std::vector<uint32_t> index;  // per vector and column: the first number of a slice, or all of them
  uint32_t words = 0;           // of `index`, per vector
};
struct LongRows {  // the others, one after the other
  std::vector<uint32_t> range, row, begin, terms;
};

// What each tile holds of each class.
enum Field : uint32_t {
  Count,
  Inputs,
  Card,
  Cache,
  Res,
  Chg,
  Jr,
  Jq,
  CardFrom,
  TableFrom,
  Memory,
  MemoryFrom,
  Whole,
  Own,
  kFields
};  // Count: with those that fill the last vector; Whole: the components in full vectors; Own: all

}  // namespace

std::optional<RolledKernels> emitRolled(Unit& x, const RollInput& input, const RollTarget& target, const RollPlan& plan,
                                        const StringInterner& strings, const std::string& name,
                                        LLVMValueRef noiseSources, bool batch) {
  const AmirModule& m = input.m;
  const unsigned W = std::max(x.target.vectorWidth, 1u);
  const uint32_t C = static_cast<uint32_t>(plan.classes.size()), comps = static_cast<uint32_t>(plan.classOf.size());
  std::vector<ClassKernels> kernels;
  for (uint32_t c = 0; c < C; ++c) {
    auto k = emitClassKernels(x, plan.classes[c].sub, strings, name + "_class" + std::to_string(c));
    if (!k) return std::nullopt;
    kernels.push_back(std::move(*k));
  }
  // The ddt()s that are unknowns are numbered by their state in the whole module.
  std::vector<uint32_t> implicitOf(m.numStates, kNone32);
  {
    std::vector<uint8_t> isUnknown(m.numStates, 0);
    for (uint32_t c = 0; c < C; ++c)
      for (uint32_t i = 0; i < plan.classes[c].count; ++i)
        for (uint32_t s : kernels[c].implicit)
          isUnknown[plan.classes[c].state[size_t(i) * plan.classes[c].sub.numStates + s]] = 1;
    uint32_t n = 0;
    for (uint32_t s = 0; s < m.numStates; ++s)
      if (isUnknown[s]) implicitOf[s] = n++;
    if (n != target.implicit) return std::nullopt;
  }
  auto entryOf = [&](uint32_t row, uint32_t col) -> uint32_t {
    const auto it = std::ranges::lower_bound(target.entries, std::pair(row, col), {},
                                             [](const NodeEntry& e) { return std::pair(e.row, e.col); });
    return it != target.entries.end() && it->row == row && it->col == col
               ? static_cast<uint32_t>(it - target.entries.begin())
               : kNone32;
  };
  // What the unknowns of a class are for one of its components: unknowns of the module.
  // The nets that stand for contributions are read by nothing: kNone32.
  auto unknown = [&](uint32_t c, uint32_t i, uint32_t j) -> uint32_t {
    const RollClass& r = plan.classes[c];
    if (j < r.inputs) return r.net[size_t(i) * r.inputs + j];
    j -= r.inputs;
    if (j < r.contribs) return kNone32;
    j -= r.contribs;
    if (j < r.sub.flows.size()) return target.nets + r.flow[i * r.sub.flows.size() + j];
    j -= static_cast<uint32_t>(r.sub.flows.size());
    return target.nets + target.flows + implicitOf[r.state[size_t(i) * r.sub.numStates + kernels[c].implicit[j]]];
  };
  // The flow of a branch that is a source of potential only: nothing in the class reads it.
  auto unread = [&](uint32_t c, uint32_t j) {
    const RollClass& r = plan.classes[c];
    const uint32_t f = j - r.inputs - r.contribs;
    return f < r.sub.flows.size() && std::ranges::none_of(r.sub.body.insts, [&](const ir::Inst& in) {
             return static_cast<AOp>(in.op) == AOp::ContribFlow &&
                    std::minmax(in.a, in.b) == std::minmax(r.sub.flows[f].pos, r.sub.flows[f].neg);
           });
  };
  // A class has `rows` nodes; what it computes begins at row `inputs`.
  auto rows = [&](uint32_t c) {
    return kernels[c].rows - plan.classes[c].inputs;
  };
  auto padded = [&](uint32_t n) {
    return (n + W - 1) / W * W;
  };
  std::vector<uint32_t> outSlots(C), react(C);
  for (uint32_t c = 0; c < C; ++c) {
    react[c] = std::ranges::contains(kernels[c].hasReact, 1) ||
               std::ranges::any_of(kernels[c].entries, [](const NodeEntry& e) { return e.react; });
    outSlots[c] = (rows(c) + static_cast<uint32_t>(kernels[c].entries.size())) * (react[c] ? 2 : 1);
  }

  // ---- tiles: runs of components whose results fit the first-level cache ----
  const char* asked = std::getenv("VAMSC_ROLL_TILE");  // measurement and test switch
  const uint32_t tile = asked ? std::max(static_cast<uint32_t>(std::strtoul(asked, nullptr, 10)), 1u) : 4096;
  std::vector<uint32_t> tileOf(comps), lane(comps);  // lane: a component's place among its class's in the tile
  uint32_t tiles = 0;
  auto fills = [&](uint32_t cls) {
    return outSlots[cls] + static_cast<uint32_t>(plan.classes[cls].loads.size());
  };
  auto cut = [&](uint32_t limit) {
    std::vector<uint32_t> n(C, 0);
    uint32_t filled = 0;
    tiles = 0;
    for (uint32_t c = 0; c < comps; ++c) {
      const uint32_t cls = plan.classOf[c];
      if (filled != 0 && filled + fills(cls) > limit) {
        ++tiles;
        filled = 0;
        std::ranges::fill(n, 0);
      }
      tileOf[c] = tiles;
      lane[c] = n[cls]++;
      filled += fills(cls);
    }
    ++tiles;
  };
  cut(tile);
  struct Term {
    uint32_t row, component, at;  // at: the class's result (a row it writes, or an entry)
    bool negative;
  };
  std::vector<Term> terms[kTargets];
  bool complete = true;  // every entry of a class is one of the module's
  auto entryTerm = [&](Target to, uint32_t row, uint32_t col, uint32_t comp, size_t at, bool negative) {
    const uint32_t e = entryOf(row, col);
    if (e == kNone32)
      complete = false;
    else
      terms[to].push_back({e, comp, static_cast<uint32_t>(at), negative});
  };
  for (uint32_t i = 0; i < m.body.insts.size(); ++i) {  // in the order of the body
    const uint32_t comp = plan.component[i];
    if (comp == kNone32) continue;
    const ir::Inst& in = m.body.insts[i];
    const uint32_t cls = plan.classOf[comp], slot = plan.slot[i];
    const ClassKernels& k = kernels[cls];
    const RollClass& r = plan.classes[cls];
    if (slot == kNone32) continue;  // part of a branch equation
    const uint32_t own = r.inputs + slot;
    {
      for (int side = 0; side < 2; ++side) {
        const uint32_t row = side == 0 ? in.a : in.b;
        if (row == kNone32) continue;
        if (k.hasResist[own]) terms[ToRes].push_back({row, comp, slot, side == 1});
        if (k.hasReact[own]) terms[ToChg].push_back({row, comp, slot, side == 1});
        for (size_t e = 0; e < k.entries.size(); ++e) {
          if (k.entries[e].row != own) continue;
          const uint32_t col = unknown(cls, plan.indexOf[comp], k.entries[e].col);
          if (k.entries[e].resist) entryTerm(ToJr, row, col, comp, e, side == 1);
          if (k.entries[e].react) entryTerm(ToJq, row, col, comp, e, side == 1);
        }
      }
    }
  }
  // The equations of the flows and ddt()s that are unknowns: whole rows, each of one component, which knows when its entries are known.
  const uint32_t E = static_cast<uint32_t>(target.entries.size());
  std::vector<uint8_t> carded[2] = {std::vector<uint8_t>(E, 0),
                                    std::vector<uint8_t>(E, 0)};  // per entry of JR, of JQ: it stands in the cache
  for (uint32_t comp = 0; comp < comps; ++comp) {
    const uint32_t cls = plan.classOf[comp];
    const RollClass& r = plan.classes[cls];
    const ClassKernels& k = kernels[cls];
    const uint32_t own = r.inputs + r.contribs;
    for (uint32_t j = own; j < k.rows; ++j) {
      const uint32_t row = unknown(cls, plan.indexOf[comp], j);
      if (k.hasResist[j]) terms[ToRes].push_back({row, comp, j - r.inputs, false});
      if (k.hasReact[j]) terms[ToChg].push_back({row, comp, j - r.inputs, false});
    }
    for (size_t e = 0; e < k.entries.size(); ++e) {
      if (k.entries[e].row < own) continue;  // (a flow in the rows of its nets: below)
      const uint32_t row = unknown(cls, plan.indexOf[comp], k.entries[e].row),
                     col = unknown(cls, plan.indexOf[comp], k.entries[e].col);
      if (const uint32_t at = entryOf(row, col); at != kNone32) {
        carded[0][at] |= k.entries[e].resist && k.entries[e].resistTime != BindingTime::Bias;
        carded[1][at] |= k.entries[e].react && k.entries[e].reactTime != BindingTime::Bias;
      }
      if (k.entries[e].resist) entryTerm(ToJr, row, col, comp, e, false);
      if (k.entries[e].react) entryTerm(ToJq, row, col, comp, e, false);
    }
  }
  for (int q = 0; q < 2; ++q) {  // (one alone in a vector is no less work to copy than to add up)
    for (uint32_t e = 0; e < E; ++e)
      if (const NodeEntry& n = target.entries[e]; n.row < target.nets)
        carded[q][e] = (q ? n.react : n.resist) && (q ? n.reactTime : n.resistTime) != BindingTime::Bias;
    for (uint32_t e = 0; e < E; e += W) {
      const auto block = std::span(carded[q]).subspan(e, std::min<size_t>(W, E - e));
      if (std::ranges::count(block, 1) <= W / 8) std::ranges::fill(block, uint8_t(0));
    }
  }
  // Last, every flow that is an unknown leaves its first net and enters its second. The flows and a 1, their slope, stand
  // behind the results (`flowsAt`), as those of a component `comps` of the last tile.
  const uint32_t F = static_cast<uint32_t>(input.flows.size());
  for (uint32_t f = 0; f < F; ++f)
    for (int side = 0; side < 2; ++side)
      if (const uint32_t row = side == 0 ? input.flows[f].pos : input.flows[f].neg; row != kNone32) {
        terms[ToRes].push_back({row, comps, f, side == 1});
        entryTerm(ToJr, row, target.nets + f, comps, F, side == 1);
      }
  if (!complete) return std::nullopt;
  for (uint32_t q = 0; q < 2; ++q) {
    std::vector<Term> biased;
    for (const Term& s : terms[ToJr + q]) (carded[q][s.row] ? terms[ToCardR + q] : biased).push_back(s);
    terms[ToJr + q] = std::move(biased);
  }
  // A class whose part of the matrix stands in the cache: only the set-up lets it compute that.
  std::vector<uint8_t> moves(C, 0);
  for (uint32_t t : {ToJr, ToJq})
    for (const Term& q : terms[t])
      if (q.component != comps) moves[plan.classOf[q.component]] = 1;
  std::vector<ClassKernels> evaluated = kernels;
  for (uint32_t c = 0; c < C; ++c)
    if (!moves[c] && !kernels[c].entries.empty())
      if (auto k =
              emitClassKernels(x, plan.classes[c].sub, strings, name + "_class" + std::to_string(c) + "_flows", false))
        evaluated[c] = std::move(*k);
  const bool hasCards[2] = {std::ranges::contains(carded[0], 1), std::ranges::contains(carded[1], 1)};
  const uint32_t rowsOf[kTargets] = {target.size(), target.size(), E, E, E, E};
  // A sum starts from 0, as in every kernel, but for the rows that are equations.
  auto fromZero = [&](uint32_t t, uint32_t r) {
    return (t <= ToChg ? r : target.entries[r].row) < target.nets;
  };
  std::vector<uint32_t> rowBegin[kTargets];
  for (uint32_t t = 0; t < kTargets; ++t) {  // by row, each row's terms still in the order of the body
    std::vector<uint32_t>& begin = rowBegin[t];
    begin.assign(rowsOf[t] + 1, 0);
    for (const Term& q : terms[t]) ++begin[q.row + 1];
    std::partial_sum(begin.begin(), begin.end(), begin.begin());
    std::vector<Term> sorted(terms[t].size());
    std::vector<uint32_t> at(begin.begin(), begin.end() - 1);
    for (const Term& q : terms[t]) sorted[at[q.row]++] = q;
    terms[t] = std::move(sorted);
  }
  // A sum is made tile after tile: its terms must stand in the order of the tiles.
  bool inOrder = true;
  for (uint32_t t = 0; t < kTargets; ++t)
    for (uint32_t r = 0; r < rowsOf[t] && inOrder; ++r)
      for (uint32_t q = rowBegin[t][r] + 1; q < rowBegin[t][r + 1]; ++q)
        inOrder &= terms[t][q].component == comps || tileOf[terms[t][q - 1].component] <= tileOf[terms[t][q].component];
  if (!inOrder) cut(UINT32_MAX);
  tileOf.push_back(tiles - 1);

  // ---- the layout of every tile ----
  std::vector<uint32_t> layout(size_t(tiles) * C * kFields, 0), inputsFrom{0}, inputIndex, slicesFrom{0}, inputSlices,
      tileInputs, cardIndex, memoryIndex;
  std::vector<double> constants;
  auto f = [&](uint32_t t, uint32_t c, Field k) -> uint32_t& {
    return layout[(size_t(t) * C + c) * kFields + k];
  };
  std::vector<std::vector<uint32_t>> members(size_t(tiles) * C);
  for (uint32_t c = 0; c < comps; ++c) members[size_t(tileOf[c]) * C + plan.classOf[c]].push_back(plan.indexOf[c]);
  // Per class and variable: its cells are neighbours in every full vector. And whether every cell is stored.
  std::vector<std::vector<uint8_t>> adjacent(C);
  for (uint32_t c = 0; c < C; ++c) adjacent[c].assign(plan.classes[c].loads.size(), 1);
  std::vector<uint8_t> written(target.state, 0);
  uint32_t numCache = 0, mostInputs = 0, mostOut = 0, mostMemory = 0, mostCache = 0;
  std::vector<uint32_t> cacheFrom{0};  // per tile
  for (uint32_t t = 0; t < tiles; ++t) {
    uint32_t v = 0, out = 0, cells = 0;
    for (uint32_t c = 0; c < C; ++c) {
      const std::vector<uint32_t>& own = members[size_t(t) * C + c];
      if (own.empty()) continue;
      const RollClass& r = plan.classes[c];
      const uint32_t s = padded(static_cast<uint32_t>(own.size())), read = kernels[c].rows;
      auto member = [&](uint32_t i) {
        return own[std::min<size_t>(i, own.size() - 1)];
      };  // the last one again in the lanes left over
      f(t, c, Count) = s;
      f(t, c, Inputs) = v;
      v += read * s;
      for (uint32_t k = 0; k < read; ++k)
        for (uint32_t i = 0; i < s; ++i) tileInputs.push_back(unread(c, k) ? kNone32 : unknown(c, member(i), k));
      f(t, c, Card) = numCache;
      f(t, c, CardFrom) = static_cast<uint32_t>(cardIndex.size());
      f(t, c, TableFrom) = static_cast<uint32_t>(constants.size());
      for (uint32_t k = 0; k < r.cards; ++k)
        for (uint32_t i = 0; i < s; ++i) cardIndex.push_back(r.card[size_t(member(i)) * r.cards + k]);
      for (uint32_t k = 0; k < r.tables; ++k)
        for (uint32_t i = 0; i < s; ++i) constants.push_back(r.constant[size_t(member(i)) * r.tables + k]);
      numCache += (r.cards + r.tables) * s;
      f(t, c, Memory) = cells;
      f(t, c, MemoryFrom) = static_cast<uint32_t>(memoryIndex.size());
      f(t, c, Whole) = static_cast<uint32_t>(own.size()) / W * W;
      f(t, c, Own) = static_cast<uint32_t>(own.size());
      for (size_t k = 0; k < r.loads.size(); ++k)
        for (uint32_t i = 0; i < s; ++i) {
          memoryIndex.push_back(input.memory[r.memory[member(i) * r.loads.size() + k]].first);
          if (i % W && i < own.size() / W * W)
            adjacent[c][k] &= memoryIndex.back() == memoryIndex[memoryIndex.size() - 2] + 1;
          if (r.stores[k]) written[memoryIndex.back()] = 1;
        }
      cells += static_cast<uint32_t>(r.loads.size()) * s;
      f(t, c, Cache) = numCache;
      numCache += kernels[c].numCache * s;
      const uint32_t entries = static_cast<uint32_t>(kernels[c].entries.size());
      f(t, c, Res) = out;
      out += rows(c) * s;
      f(t, c, Jr) = out;
      out += entries * s;
      if (react[c]) {
        f(t, c, Chg) = out;
        out += rows(c) * s;
        f(t, c, Jq) = out;
        out += entries * s;
      }
    }
    // The unknowns a tile reads, a vector at a time: neighbours in V as one load, the rest by index.
    for (uint32_t i = 0; i < v; i += W) {
      const uint32_t* from = &tileInputs[i];
      if (from[0] == kNone32) continue;  // nothing reads it
      bool slice = true;
      for (uint32_t l = 1; l < W; ++l) slice &= from[l] == from[0] + l;
      if (slice)
        inputSlices.insert(inputSlices.end(), {i, from[0]});
      else {
        inputIndex.push_back(i);
        inputIndex.insert(inputIndex.end(), from, from + W);
      }
    }
    tileInputs.clear();
    slicesFrom.push_back(static_cast<uint32_t>(inputSlices.size()));
    inputsFrom.push_back(static_cast<uint32_t>(inputIndex.size()));
    mostInputs = std::max(mostInputs, v);
    mostOut = std::max(mostOut, out);
    mostMemory = std::max(mostMemory, cells);
    mostCache = std::max(mostCache, numCache - cacheFrom.back());
    cacheFrom.push_back(numCache);
  }
  const uint32_t flowsAt = mostOut;
  mostOut += F + 1;
  if (size_t(mostInputs) + mostOut + 2 * size_t(mostMemory) > (size_t(1) << 17))
    return std::nullopt;  // a megabyte of stack

  // ---- the sums ----
  std::vector<Group> groups;
  std::vector<LongRows> longRows(kTargets);
  {
    struct Piece {                            // the terms of one row in one tile
      uint32_t key, tile, row, first, count;  // key: target, whether it goes on, whether it starts from 0, terms, signs
    };
    std::vector<Piece> pieces;
    for (uint32_t t = 0; t < kTargets; ++t)
      for (uint32_t r = 0; r < rowsOf[t]; ++r) {
        const uint32_t begin = rowBegin[t][r], end = rowBegin[t][r + 1];
        if (begin == end) {
          if (t <= ToChg ||
              (t <= ToJq ? !carded[t - ToJr][r] && (t == ToJr ? target.entries[r].resist : target.entries[r].react)
                         : carded[t - ToCardR][r] != 0))
            pieces.push_back({t << 14, 0, r, begin, 0});  // zero
          continue;
        }
        for (uint32_t q = begin, last; q < end; q = last) {
          const uint32_t tile = tileOf[terms[t][q].component];
          uint32_t signs = 0;
          for (last = q; last < end && tileOf[terms[t][last].component] == tile; ++last)
            if (last - q < kLongestRun) signs |= uint32_t(terms[t][last].negative) << (last - q);
          const uint32_t count = last - q, goesOn = q != begin;
          pieces.push_back({t << 14 | goesOn << 13 | uint32_t(!goesOn && fromZero(t, r)) << 12 |
                                std::min(count, kLongestRun + 1) << 8 | (count > kLongestRun ? 0 : signs),
                            tile, r, q, count});
        }
      }
    std::ranges::stable_sort(
        pieces, [](const Piece& p, const Piece& q) { return std::pair(p.key, p.tile) < std::pair(q.key, q.tile); });
    auto position = [&](Target t, const Term& q) {
      if (q.component == comps) return flowsAt + q.at;
      const uint32_t tile = tileOf[q.component], c = plan.classOf[q.component];
      static constexpr Field kWhere[] = {Res, Chg, Jr, Jq, Jr, Jq};
      return f(tile, c, kWhere[t]) + q.at * f(tile, c, Count) + lane[q.component];
    };
    std::vector<Piece> leftOver;
    for (size_t i = 0, end; i < pieces.size(); i = end) {
      for (end = i; end < pieces.size() && pieces[end].key == pieces[i].key; ++end) {
      }
      const uint32_t key = pieces[i].key, count = key >> 8 & 15;
      if (count > kLongestRun || end - i < 2) {
        leftOver.insert(leftOver.end(), pieces.begin() + static_cast<ptrdiff_t>(i),
                        pieces.begin() + static_cast<ptrdiff_t>(end));
        continue;
      }
      // The vectors of each tile: first the runs of rows whose numbers are consecutive in some
      // columns, then what is left, W rows at a time (the last one again in lanes left over: it
      // computes the same).
      const Target to = static_cast<Target>(key >> 14);
      const uint32_t columns = count + 1;
      struct Vec {
        uint32_t tile, slices, first;  // first: into `lanes`
      };
      std::vector<Vec> vectors;
      std::vector<uint32_t> lanes;  // [vector][column][lane]
      auto number = [&](const Piece& q, uint32_t c) {
        return c == 0 ? q.row : position(to, terms[to][q.first + c - 1]);
      };
      auto push = [&](uint32_t tile, std::span<const Piece* const> rows) {
        Vec v{tile, 0, static_cast<uint32_t>(lanes.size())};
        for (uint32_t c = 0; c < columns; ++c) {
          bool slice = true;
          for (uint32_t l = 0; l < W; ++l) {
            lanes.push_back(number(*rows[std::min<size_t>(l, rows.size() - 1)], c));
            slice &= lanes.back() == lanes[lanes.size() - 1 - l] + l;
          }
          v.slices |= uint32_t(slice) << c;
        }
        vectors.push_back(v);
      };
      for (size_t at = i; at < end;) {
        const uint32_t tile = pieces[at].tile;
        std::vector<const Piece*> rest;
        size_t last = at;
        while (last < end && pieces[last].tile == tile) ++last;
        while (at < last) {
          size_t run = 1;                     // rows from `at` on whose results stand side by side
          const uint32_t by = count ? 1 : 0;  // (rows without a term: their own numbers)
          while (run < W && at + run < last && number(pieces[at + run], by) == number(pieces[at], by) + run) ++run;
          std::vector<const Piece*> rows;
          for (size_t r = 0; r < run; ++r) rows.push_back(&pieces[at + r]);
          if (run == W)
            push(tile, rows);
          else
            rest.insert(rest.end(), rows.begin(), rows.end());
          at += run;
        }
        for (size_t r = 0; r < rest.size(); r += W)
          push(tile, std::span(rest).subspan(r, std::min<size_t>(W, rest.size() - r)));
      }
      // One loop for the slices most vectors have, one for the others.
      std::array<uint32_t, 1u << (kLongestRun + 1)> having{};
      for (const Vec& v : vectors) ++having[v.slices];
      const uint32_t common = static_cast<uint32_t>(std::ranges::max_element(having) - having.begin());
      for (const bool slices : {true, false}) {
        if (!slices && common == 0) continue;
        Group g{to, (key >> 13 & 1) != 0, (key >> 12 & 1) != 0, count, key & 255, slices ? common : 0, {}, {}, 0};
        for (uint32_t c = 0; c < columns; ++c) g.words += g.slices >> c & 1 ? 1 : W;
        uint32_t made = 0;
        size_t at = 0;
        for (uint32_t t = 0; t < tiles; ++t) {
          g.range.push_back(made);
          for (; at < vectors.size() && vectors[at].tile == t; ++at) {
            const Vec& v = vectors[at];
            if (((v.slices & common) == common) != slices) continue;
            for (uint32_t c = 0; c < columns; ++c)
              g.index.insert(g.index.end(), lanes.begin() + v.first + c * W,
                             lanes.begin() + v.first + c * W + (g.slices >> c & 1 ? 1 : W));
            ++made;
          }
          g.range.push_back(made);
        }
        if (made) groups.push_back(std::move(g));
      }
    }
    std::ranges::stable_sort(leftOver, {}, &Piece::tile);
    for (uint32_t t = 0; t < kTargets; ++t) {
      LongRows& l = longRows[t];
      size_t at = 0;
      for (uint32_t tile = 0; tile < tiles; ++tile) {
        l.range.push_back(static_cast<uint32_t>(l.row.size()));
        for (; at < leftOver.size() && leftOver[at].tile == tile; ++at) {
          const Piece& p = leftOver[at];
          if (p.key >> 14 != t) continue;
          l.row.push_back(p.row | ((p.key >> 13 & 1) ? kNegative : 0) | ((p.key >> 12 & 1) ? kFromZero : 0));
          l.begin.push_back(static_cast<uint32_t>(l.terms.size()));
          for (uint32_t k = 0; k < p.count; ++k) {
            const Term& q = terms[t][p.first + k];
            l.terms.push_back(position(static_cast<Target>(t), q) | (q.negative ? kNegative : 0));
          }
        }
        l.range.push_back(static_cast<uint32_t>(l.row.size()));
      }
      l.begin.push_back(static_cast<uint32_t>(l.terms.size()));
    }
  }

  // The results of a class are written from its row `inputs` on.
  for (uint32_t t = 0; t < tiles; ++t)
    for (uint32_t c = 0; c < C; ++c)
      for (Field k : {Res, Chg}) f(t, c, k) -= plan.classes[c].inputs * f(t, c, Count);
  LLVMValueRef fields = x.table(layout, ".tiles"), inputTable = x.table(inputIndex, ".inputs"),
               inputStart = x.table(inputsFrom, ".inputs.tile"), sliceTable = x.table(inputSlices, ".inputs.slices"),
               sliceStart = x.table(slicesFrom, ".inputs.slices.tile"),
               memoryTable = memoryIndex.empty() ? nullptr : x.table(memoryIndex, ".variables");
  LLVMValueRef zero = x.ci64(0), perTile = x.ci64(size_t(C) * kFields);
  auto function = [&](const std::string& suffix, LLVMTypeRef result, std::vector<LLVMTypeRef> params) {
    LLVMValueRef fn = LLVMAddFunction(x.mod, (name + suffix).c_str(),
                                      LLVMFunctionType(result, params.data(), static_cast<unsigned>(params.size()), 0));
    x.exported(fn);
    x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
    for (unsigned i = 0; i < params.size(); ++i)
      if (params[i] == x.ptr) x.attr(fn, i + 1, "noalias");
    if (W == 8) {
      x.attr(fn, "min-legal-vector-width", "512");
      x.attr(fn, "prefer-vector-width", "512");
    }
    LLVMPositionBuilderAtEnd(x.b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
    return Writer{x, x.b, fn, W};
  };
  LLVMBuilderRef b = x.b;
  RolledKernels out;
  uint32_t cardCells[2];
  for (int q = 0; q < 2; ++q)
    cardCells[q] = out.numCache ? out.numCache : numCache, out.numCache = cardCells[q] + (hasCards[q] ? E : 0);

  LLVMValueRef setupEnd = nullptr;
  {  // setup(P, temperature, cache)
    Writer w = function("_setup", x.voidTy, {x.ptr, x.f64, x.ptr});
    LLVMValueRef P = LLVMGetParam(w.fn, 0), temperature = LLVMGetParam(w.fn, 1), cache = LLVMGetParam(w.fn, 2);
    LLVMValueRef cards = cardIndex.empty() ? nullptr : x.table(cardIndex, ".cards"),
                 consts = constants.empty() ? nullptr : x.table(constants, ".constants");
    for (uint32_t c = 0; c < C; ++c) {
      const RollClass& r = plan.classes[c];
      if (r.cards + r.tables == 0 && kernels[c].numCache == 0) continue;
      w.loop(zero, x.ci64(tiles), 1, "tile", [&](LLVMValueRef t) {
        LLVMValueRef base = w.add(LLVMBuildMul(b, t, perTile, ""), x.ci64(size_t(c) * kFields));
        auto get = [&](Field k) {
          return w.word(fields, w.add(base, x.ci64(k)));
        };
        LLVMValueRef count = get(Count), card = w.at(x.f64, cache, get(Card));
        if (r.cards) {
          LLVMValueRef from = w.at(x.i32, cards, get(CardFrom));
          w.loop(zero, LLVMBuildMul(b, count, x.ci64(r.cards), ""), W, "cards",
                 [&](LLVMValueRef i) { w.store(w.gather(P, w.at(x.i32, from, i)), w.at(x.f64, card, i), 8); });
        }
        if (r.tables) {
          LLVMValueRef from = w.at(x.f64, consts, get(TableFrom)),
                       to = w.at(x.f64, card, LLVMBuildMul(b, count, x.ci64(r.cards), ""));
          w.loop(zero, LLVMBuildMul(b, count, x.ci64(r.tables), ""), W, "constants",
                 [&](LLVMValueRef i) { w.store(w.load(x.vec(W), w.at(x.f64, from, i), 8), w.at(x.f64, to, i), 8); });
        }
        if (kernels[c].numCache) {
          LLVMValueRef own = w.at(x.f64, cache, get(Cache));
          w.loop(zero, count, 1, "component", [&](LLVMValueRef i) {
            LLVMValueRef args[] = {card, temperature, own, LLVMConstNull(x.ptr), i, count};
            LLVMBuildCall2(b, LLVMGlobalGetValueType(kernels[c].setup), kernels[c].setup, args, 6, "");
          });
        }
      });
    }
    setupEnd = LLVMBuildRetVoid(b);
    out.setup = w.fn;
  }

  // What the module contributes to each branch whose flow is an unknown (vams_env.flow_mode):
  // the kind of the last contribution. They all run at every evaluation.
  std::vector<uint8_t> modes(input.flows.size(), 0);
  if (!modes.empty()) {
    const FlowOf flowOf(input);
    for (const ir::Inst& in : m.body.insts)
      if (static_cast<AOp>(in.op) == AOp::ContribFlow || static_cast<AOp>(in.op) == AOp::ContribPotential)
        if (const uint32_t f = flowOf(in); f != kNone32) {
          uint8_t& mode = modes[f];  // 4: a constant 0 V and nothing else
          const ir::Inst& v = m.body.insts[in.c];
          const bool nought = static_cast<AOp>(v.op) == AOp::Const && m.consts[v.a] == 0.0;
          mode = static_cast<AOp>(in.op) != AOp::ContribPotential ? 1 : nought && (mode < 2 || mode == 4) ? 4 : 2;
        }
  }
  LLVMValueRef modeTable = modes.empty() ? nullptr : x.table(modes, ".flows.mode");
  std::vector<LLVMValueRef> groupRange, groupColumns;
  for (const Group& g : groups) {
    groupRange.push_back(x.table(g.range, ".sums.tile"));
    groupColumns.push_back(x.table(g.index, ".sums"));
  }
  struct LongTables {
    LLVMValueRef range, row, begin, terms;
  };
  std::vector<LongTables> longTables(kTargets);
  for (uint32_t t = 0; t < kTargets; ++t)
    if (!longRows[t].row.empty()) {
      longRows[t].terms.push_back(0);  // read, not used, when the last row has no term
      longTables[t] = {x.table(longRows[t].range, ".rows.tile"), x.table(longRows[t].row, ".rows"),
                       x.table(longRows[t].begin, ".rows.begin"), x.table(longRows[t].terms, ".rows.terms")};
    }
  // From the cache into JR or JQ: (first entry, end) of whole vectors, (first entry, which of the W) of those that have some, then one by one.
  std::vector<uint32_t> copies[2][3];
  LLVMValueRef copyTable[2][3] = {};
  for (int q = 0; q < 2; ++q) {
    auto& [runs, some, single] = copies[q];
    for (uint32_t e = 0; e < E; e += W) {
      uint32_t which = 0;
      for (uint32_t k = 0; k < W && e + k < E; ++k) which |= uint32_t(carded[q][e + k]) << k;
      if (which == (1u << W) - 1 && !runs.empty() && runs.back() == e)
        runs.back() += W;
      else if (which == (1u << W) - 1)
        runs.insert(runs.end(), {e, e + W});
      else if (which && e + W <= E && W > 2)
        some.insert(some.end(), {e, which});
      else
        for (uint32_t k = 0; k < W; ++k)
          if (which >> k & 1) single.push_back(e + k);
    }
    for (int k = 0; k < 3; ++k)
      if (!copies[q][k].empty()) copyTable[q][k] = x.table(copies[q][k], ".card.entries");
  }
  // The sums of a tile that are made one by one, of numbers or of vectors `ty`: where a result stands, where a row of a target.
  auto addLongRows = [&](const Writer& w, LLVMValueRef t2, LLVMValueRef t21, std::span<const LLVMValueRef> to,
                         LLVMTypeRef ty, auto&& result, auto&& place) {
    for (uint32_t k = 0; k < kTargets; ++k) {
      if (!to[k] || longRows[k].row.empty()) continue;
      const LongTables& l = longTables[k];
      LLVMValueRef mask = x.ci64(kFromZero - 1);
      auto term = [&](LLVMValueRef at) {
        LLVMValueRef p = w.word(l.terms, at), v = w.load(ty, result(LLVMBuildAnd(b, p, mask, "")), 8);
        return LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntSLT, p, zero, ""), x.fp(LLVMBuildFNeg(b, v, "")), v, "");
      };
      w.loop(w.word(l.range, t2), w.word(l.range, t21), 1, "row", [&](LLVMValueRef i) {
        LLVMValueRef r = w.word(l.row, i), where = place(to[k], LLVMBuildAnd(b, r, mask, "")),
                     begin = w.word(l.begin, i), end = w.word(l.begin, w.add(i, x.ci64(1)));
        LLVMValueRef goesOn = LLVMBuildICmp(b, LLVMIntSLT, r, zero, "");
        LLVMValueRef empty = LLVMBuildOr(
            b, LLVMBuildICmp(b, LLVMIntEQ, begin, end, ""),
            LLVMBuildICmp(b, LLVMIntNE, LLVMBuildAnd(b, r, x.ci64(kFromZero), ""), zero, ""), "");  // starts from 0
        LLVMValueRef first = LLVMBuildSelect(b, goesOn, w.load(ty, where, 8),
                                             LLVMBuildSelect(b, empty, LLVMConstNull(ty), term(begin), ""), "");
        LLVMValueRef from = LLVMBuildSelect(b, LLVMBuildOr(b, goesOn, empty, ""), begin, w.add(begin, x.ci64(1)), "");
        LLVMBasicBlockRef before = LLVMGetInsertBlock(b), run = w.block("term"), done = w.block("row.done");
        LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, from, end, ""), run, done);
        LLVMPositionBuilderAtEnd(b, run);
        LLVMValueRef q = LLVMBuildPhi(b, x.i64, "k"), sum = LLVMBuildPhi(b, ty, "sum");
        LLVMValueRef sum1 = x.fp(LLVMBuildFAdd(b, sum, term(q), "")), q1 = w.add(q, x.ci64(1));
        LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, q1, end, ""), run, done);
        LLVMAddIncoming(q, &from, &before, 1);
        LLVMAddIncoming(q, &q1, &run, 1);
        LLVMAddIncoming(sum, &first, &before, 1);
        LLVMAddIncoming(sum, &sum1, &run, 1);
        LLVMPositionBuilderAtEnd(b, done);
        LLVMValueRef total = LLVMBuildPhi(b, ty, "total");
        LLVMAddIncoming(total, &first, &before, 1);
        LLVMAddIncoming(total, &sum1, &run, 1);
        w.store(total, where, 8);
      });
    }
  };
  // What a host asks for by vams_env: flow_mode, and the noise at the point.
  auto tellHost = [&](const Writer& w, LLVMValueRef env, LLVMValueRef V, LLVMValueRef P, LLVMValueRef temperature,
                      LLVMValueRef abstime, LLVMValueRef prev) {
    if (modes.empty() && !noiseSources) return;
    auto when = [&](LLVMValueRef ptr, auto&& body) {
      LLVMBasicBlockRef yes = w.block("asked"), done = w.block("done");
      LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntNE, ptr, LLVMConstNull(x.ptr), ""), yes, done);
      LLVMPositionBuilderAtEnd(b, yes);
      body();
      LLVMBuildBr(b, done);
      LLVMPositionBuilderAtEnd(b, done);
    };
    when(env, [&] {
      auto field = [&](size_t at) {
        return w.load(x.ptr, w.at(x.i8, env, x.ci64(at)), 8);
      };
      if (!modes.empty()) {
        LLVMValueRef mode = field(offsetof(vams_env, flow_mode));
        when(mode, [&] { LLVMBuildMemCpy(b, mode, 1, modeTable, 1, x.ci64(modes.size())); });
      }
      if (noiseSources) {
        LLVMValueRef to = field(offsetof(vams_env, noise)), args[] = {V, P, temperature, abstime, prev, to};
        when(to, [&] { LLVMBuildCall2(b, LLVMGlobalGetValueType(noiseSources), noiseSources, args, 6, ""); });
      }
    });
  };
  enum class Pass : uint8_t { All, Resist, Card };  // Card: <m>_card(cache, temperature), which the set-up calls
  for (const Pass pass : {Pass::All, Pass::Resist, Pass::Card}) {
    const bool resistOnly = pass == Pass::Resist, card = pass == Pass::Card;
    if (card && out.numCache == numCache) continue;
    // (V, P, cache, temperature, abstime, RES, [CHG,] JR, [JQ,] prev, next, env)
    std::vector<LLVMTypeRef> params{x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};
    if (resistOnly) params.resize(10);
    if (card) params = {x.ptr, x.f64};
    Writer w = function(card         ? "_card"
                        : resistOnly ? "_eval_nodes_resist"
                                     : "_eval_nodes",
                        card ? x.voidTy : x.i32, params);
    LLVMValueRef V = card ? nullptr : LLVMGetParam(w.fn, 0), cache = LLVMGetParam(w.fn, card ? 0 : 2),
                 temperature = LLVMGetParam(w.fn, card ? 1 : 3),
                 abstime = card ? LLVMConstReal(x.f64, 0.0) : LLVMGetParam(w.fn, 4);
    LLVMValueRef to[kTargets] = {};
    if (card) {
      for (int q = 0; q < 2; ++q)
        if (hasCards[q]) to[ToCardR + q] = w.at(x.f64, cache, x.ci64(cardCells[q]));
    } else {
      to[ToRes] = LLVMGetParam(w.fn, 5), to[ToJr] = LLVMGetParam(w.fn, resistOnly ? 6 : 7);
      if (!resistOnly) to[ToChg] = LLVMGetParam(w.fn, 6), to[ToJq] = LLVMGetParam(w.fn, 8);
    }
    LLVMValueRef in = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, std::max(mostInputs, 1u)), "inputs"),
                 results = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, std::max(mostOut, 1u)), "results");
    LLVMSetAlignment(in, 64);
    LLVMSetAlignment(results, 64);
    // The variables a tile has, before and after: every other keeps its value.
    LLVMValueRef accepted = card ? nullptr : LLVMGetParam(w.fn, resistOnly ? 7 : 9),
                 coming = card ? nullptr : LLVMGetParam(w.fn, resistOnly ? 8 : 10), before = nullptr, after = nullptr;
    if (!card && std::ranges::contains(written, 0))
      LLVMBuildMemCpy(b, coming, 8, accepted, 8, x.ci64(8ull * target.state));
    if (mostMemory)
      before = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, mostMemory), "before"),
      after = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, mostMemory), "after");
    if (F) {
      LLVMValueRef own = w.at(x.f64, results, x.ci64(flowsAt));
      if (!card) LLVMBuildMemCpy(b, own, 8, w.at(x.f64, V, x.ci64(target.nets)), 8, x.ci64(8ull * F));
      w.store(LLVMConstReal(x.f64, 1.0), w.at(x.f64, own, x.ci64(F)), 8);
    }
    if (card) {  // (what the card decides is the same whatever is read here)
      LLVMBuildMemSet(b, in, LLVMConstNull(x.i8), x.ci64(8ull * std::max(mostInputs, 1u)), 8);
      if (before) LLVMBuildMemSet(b, before, LLVMConstNull(x.i8), x.ci64(8ull * mostMemory), 8);
    }
    w.loop(zero, x.ci64(tiles), 1, "tile", [&](LLVMValueRef t) {
      LLVMValueRef next = w.add(t, x.ci64(1));
      if (!card)
        w.loop(w.word(sliceStart, t), w.word(sliceStart, next), 2, "slices", [&](LLVMValueRef i) {
          LLVMValueRef into = w.at(x.f64, in, w.word(sliceTable, i)),
                       from = w.at(x.f64, V, w.word(sliceTable, w.add(i, x.ci64(1))));
          w.store(w.load(x.vec(W), from, 8), into, 8);
        });
      if (!card)
        w.loop(w.word(inputStart, t), w.word(inputStart, next), W + 1, "inputs", [&](LLVMValueRef i) {
          LLVMValueRef into = w.at(x.f64, in, w.word(inputTable, i));
          w.store(w.gather(V, w.at(x.i32, inputTable, w.add(i, x.ci64(1)))), into, 8);
        });
      for (uint32_t c = 0; c < C; ++c) {
        LLVMValueRef base = w.add(LLVMBuildMul(b, t, perTile, ""), x.ci64(size_t(c) * kFields));
        auto get = [&](Field k) {
          return w.word(fields, w.add(base, x.ci64(k)));
        };
        LLVMValueRef count = get(Count);
        LLVMBasicBlockRef run = w.block("class"), skip = w.block("next");
        LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntNE, count, zero, ""), run, skip);
        LLVMPositionBuilderAtEnd(b, run);
        LLVMValueRef null = LLVMConstNull(x.ptr);
        std::vector<LLVMValueRef> args{count,
                                       count,
                                       w.at(x.f64, in, get(Inputs)),
                                       w.at(x.f64, cache, get(Card)),
                                       w.at(x.f64, cache, get(Cache)),
                                       temperature,
                                       abstime,
                                       w.at(x.f64, results, get(Res))};
        if (!resistOnly) args.push_back(w.at(x.f64, results, get(Chg)));
        args.push_back(w.at(x.f64, results, get(Jr)));
        if (!resistOnly) args.push_back(w.at(x.f64, results, get(Jq)));
        const RollClass& r = plan.classes[c];
        LLVMValueRef cells = nullptr, own[2] = {null, null};
        // Each variable of the class in `which`, a vector at a time: whole(place in the tile's arrays, the first cell) where
        // the cells are neighbours, each(place, the cells) for the rest.
        auto variables = [&](const std::vector<uint8_t>& which, auto&& whole, auto&& each) {
          for (size_t k = 0; k < which.size(); ++k) {
            if (!which[k]) continue;
            LLVMValueRef first = LLVMBuildMul(b, count, x.ci64(k), ""), split = adjacent[c][k] ? get(Whole) : zero;
            if (adjacent[c][k])
              w.loop(zero, split, W, "variables",
                     [&](LLVMValueRef i) { whole(w.add(first, i), w.word(cells, w.add(first, i))); });
            w.loop(split, count, W, "variable",
                   [&](LLVMValueRef i) { each(w.add(first, i), w.at(x.i32, cells, w.add(first, i))); });
          }
        };
        if (!r.loads.empty()) {
          cells = w.at(x.i32, memoryTable, get(MemoryFrom));
          own[0] = w.at(x.f64, before, get(Memory)), own[1] = w.at(x.f64, after, get(Memory));
          if (!card)
            variables(
                r.loads,
                [&](LLVMValueRef at, LLVMValueRef cell) {
                  w.store(w.load(x.vec(W), w.at(x.f64, accepted, cell), 8), w.at(x.f64, own[0], at), 8);
                },
                [&](LLVMValueRef at, LLVMValueRef index) {
                  w.store(w.gather(accepted, index), w.at(x.f64, own[0], at), 8);
                });
        }
        args.insert(args.end(), {own[0], own[1], null});
        std::vector<LLVMTypeRef> types;
        for (LLVMValueRef a : args) types.push_back(LLVMTypeOf(a));
        LLVMBuildCall2(b, LLVMFunctionType(x.i32, types.data(), static_cast<unsigned>(types.size()), 0),
                       card         ? kernels[c].nodes
                       : resistOnly ? evaluated[c].resist
                                    : evaluated[c].nodes,
                       args.data(), static_cast<unsigned>(args.size()), "");
        if (!card)
          variables(
              r.stores,
              [&](LLVMValueRef at, LLVMValueRef cell) {
                w.store(w.load(x.vec(W), w.at(x.f64, own[1], at), 8), w.at(x.f64, coming, cell), 8);
              },
              [&](LLVMValueRef at, LLVMValueRef index) {
                w.scatter(w.load(x.vec(W), w.at(x.f64, own[1], at), 8), coming, index);
              });
        LLVMBuildBr(b, skip);
        LLVMPositionBuilderAtEnd(b, skip);
      }
      LLVMValueRef t2 = LLVMBuildMul(b, t, x.ci64(2), ""), t21 = w.add(t2, x.ci64(1));
      for (size_t k = 0; k < groups.size(); ++k) {
        const Group& g = groups[k];
        if (!to[g.target]) continue;
        w.loop(w.word(groupRange[k], t2), w.word(groupRange[k], t21), 1, "sum", [&](LLVMValueRef i) {
          LLVMValueRef line = w.at(x.i32, groupColumns[k], LLVMBuildMul(b, i, x.ci64(g.words), ""));
          uint32_t word = 0;
          auto slice = [&](uint32_t c) {
            return (g.slices >> c & 1) != 0;
          };
          auto column = [&](uint32_t c) {  // in turn: an index, or where W of them stand
            LLVMValueRef p = w.at(x.i32, line, x.ci64(word));
            word += slice(c) ? 1 : W;
            return slice(c) ? w.word(p, zero) : p;
          };
          auto read = [&](LLVMValueRef base, uint32_t c, LLVMValueRef index) {
            return slice(c) ? w.load(x.vec(W), w.at(x.f64, base, index), 8) : w.gather(base, index);
          };
          LLVMValueRef row = column(0), sum = g.goesOn     ? read(to[g.target], 0, row)
                                              : g.fromZero ? x.constF(0.0, W)
                                                           : nullptr;
          for (uint32_t c = 0; c < g.terms; ++c) {
            LLVMValueRef v = read(results, c + 1, column(c + 1));
            const bool negative = g.signs >> c & 1;
            if (!sum)
              sum = negative ? x.fp(LLVMBuildFNeg(b, v, "")) : v;
            else
              sum = x.fp((negative ? LLVMBuildFSub : LLVMBuildFAdd)(b, sum, v, ""));
          }
          if (!sum) sum = x.constF(0.0, W);
          if (slice(0))
            w.store(sum, w.at(x.f64, to[g.target], row), 8);
          else
            w.scatter(sum, to[g.target], row);
        });
      }
      addLongRows(
          w, t2, t21, to, x.f64, [&](LLVMValueRef p) { return w.at(x.f64, results, p); },
          [&](LLVMValueRef base, LLVMValueRef row) { return w.at(x.f64, base, row); });
    });
    if (card) {
      LLVMBuildRetVoid(b);
      LLVMSetLinkage(w.fn, LLVMInternalLinkage);
      LLVMPositionBuilderBefore(b, setupEnd);
      LLVMValueRef args[] = {LLVMGetParam(out.setup, 2), LLVMGetParam(out.setup, 1)};
      LLVMBuildCall2(b, LLVMGlobalGetValueType(w.fn), w.fn, args, 2, "");
      continue;
    }
    for (int q = 0; q < 2; ++q)
      if (LLVMValueRef into = to[ToJr + q]) {
        LLVMValueRef cells = w.at(x.f64, cache, x.ci64(cardCells[q]));
        const auto [runs, some, single] = copyTable[q];
        auto each = [&](int k, unsigned step, auto&& body) {
          if (copyTable[q][k]) w.loop(zero, x.ci64(copies[q][k].size()), step, "card", body);
        };
        each(0, 2, [&, runs](LLVMValueRef i) {
          w.loop(w.word(runs, i), w.word(runs, w.add(i, x.ci64(1))), W, "card.run",
                 [&](LLVMValueRef e) { w.store(w.load(x.vec(W), w.at(x.f64, cells, e), 8), w.at(x.f64, into, e), 8); });
        });
        each(1, 2, [&, some](LLVMValueRef i) {
          LLVMValueRef e = w.word(some, i), at = w.at(x.f64, into, e),
                       which = LLVMBuildTrunc(b, w.load(x.i32, w.at(x.i32, some, w.add(i, x.ci64(1))), 4),
                                              LLVMIntTypeInContext(x.c, W), "");
          w.store(LLVMBuildSelect(b, LLVMBuildBitCast(b, which, LLVMVectorType(x.i1, W), ""),
                                  w.load(x.vec(W), w.at(x.f64, cells, e), 8), w.load(x.vec(W), at, 8), ""),
                  at, 8);
        });
        each(2, 1, [&, single](LLVMValueRef i) {
          LLVMValueRef e = w.word(single, i);
          w.store(w.load(x.f64, w.at(x.f64, cells, e), 8), w.at(x.f64, into, e), 8);
        });
      }
    tellHost(w, LLVMGetParam(w.fn, resistOnly ? 9 : 11), V, LLVMGetParam(w.fn, 1), temperature, abstime, accepted);
    LLVMBuildRet(b, x.ci32(0));
    (resistOnly ? out.resist : out.nodes) = w.fn;
  }
  if (batch) {  // (n, stride, V, P, cache, temperature, abstime, RES, CHG, JR, JQ, prev, next, envs): a circuit per lane, so that every table names whole vectors
    Writer w =
        function("_eval_nodes_batch", x.i32,
                 {x.i64, x.i64, x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr});
    const LLVMTypeRef vec = x.vec(W);
    LLVMValueRef stride = LLVMGetParam(w.fn, 1), V = LLVMGetParam(w.fn, 2), cache = LLVMGetParam(w.fn, 4),
                 accepted = LLVMGetParam(w.fn, 11), coming = LLVMGetParam(w.fn, 12);
    LLVMValueRef to[kTargets] = {LLVMGetParam(w.fn, 7), LLVMGetParam(w.fn, 8), LLVMGetParam(w.fn, 9),
                                 LLVMGetParam(w.fn, 10)};
    auto wide = [&](LLVMValueRef k) {
      return LLVMBuildMul(b, k, x.ci64(W), "");
    };
    auto buffer = [&](uint64_t n, const char* label) {
      LLVMValueRef a = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, std::max<uint64_t>(n, 1) * W), label);
      LLVMSetAlignment(a, 64);
      return a;
    };
    auto own = [&](LLVMValueRef base, LLVMValueRef k) {
      return w.at(x.f64, base, wide(k));
    };
    LLVMValueRef in = buffer(mostInputs, "inputs"), results = buffer(mostOut, "results"),
                 cells = buffer(mostCache, "cells"), before = buffer(mostMemory, "before"),
                 after = buffer(mostMemory, "after"), held = buffer(W, "held");
    LLVMValueRef cacheStart = x.table(cacheFrom, ".cache.tile");
    std::vector<uint32_t> cards[2];
    for (int q = 0; q < 2; ++q)
      for (uint32_t e = 0; e < E; ++e)
        if (carded[q][e]) cards[q].push_back(e);
    w.loop(zero, LLVMGetParam(w.fn, 0), W, "circuits", [&](LLVMValueRef i) {
      auto column = [&](LLVMValueRef base, LLVMValueRef k) {
        return w.at(x.f64, base, w.add(LLVMBuildMul(b, k, stride, ""), i));
      };
      auto copy = [&](LLVMValueRef from, LLVMValueRef into) {
        w.store(w.load(vec, from, 8), into, 8);
      };
      if (std::ranges::contains(written, 0))
        w.loop(zero, x.ci64(target.state), 1, "state",
               [&](LLVMValueRef k) { copy(column(accepted, k), column(coming, k)); });
      if (F) {
        w.loop(zero, x.ci64(F), 1, "flow", [&](LLVMValueRef f) {
          copy(column(V, w.add(f, x.ci64(target.nets))), own(results, w.add(f, x.ci64(flowsAt))));
        });
        w.store(x.constF(1.0, W), own(results, x.ci64(flowsAt + F)), 8);
      }
      w.loop(zero, x.ci64(tiles), 1, "tile", [&](LLVMValueRef t) {
        LLVMValueRef next = w.add(t, x.ci64(1)), firstCell = w.word(cacheStart, t);
        auto lanes = [&](auto&& body) {
          w.loop(zero, x.ci64(W), 1, "lane", body);
        };
        w.loop(w.word(sliceStart, t), w.word(sliceStart, next), 2, "slices", [&](LLVMValueRef k) {
          LLVMValueRef into = w.word(sliceTable, k), from = w.word(sliceTable, w.add(k, x.ci64(1)));
          lanes([&](LLVMValueRef l) { copy(column(V, w.add(from, l)), own(in, w.add(into, l))); });
        });
        w.loop(w.word(inputStart, t), w.word(inputStart, next), W + 1, "inputs", [&](LLVMValueRef k) {
          LLVMValueRef into = w.word(inputTable, k);
          lanes([&](LLVMValueRef l) {
            copy(column(V, w.word(inputTable, w.add(w.add(k, l), x.ci64(1)))), own(in, w.add(into, l)));
          });
        });
        for (uint32_t c = 0; c < C; ++c) {
          const RollClass& r = plan.classes[c];
          LLVMValueRef base = w.add(LLVMBuildMul(b, t, perTile, ""), x.ci64(size_t(c) * kFields));
          auto get = [&](Field k) {
            return w.word(fields, w.add(base, x.ci64(k)));
          };
          LLVMValueRef count = get(Count);
          LLVMBasicBlockRef run = w.block("class"), skip = w.block("next");
          LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntNE, count, zero, ""), run, skip);
          LLVMPositionBuilderAtEnd(b, run);
          // What the class reads of the cache: what its set-up computed, seldom the card itself.
          const bool readsCard = LLVMGetFirstUse(LLVMGetParam(evaluated[c].nodes, 3)) != nullptr;
          w.loop(get(readsCard ? Card : Cache),
                 w.add(get(Cache), LLVMBuildMul(b, count, x.ci64(evaluated[c].numCache), "")), 1, "cell",
                 [&](LLVMValueRef k) { copy(column(cache, k), own(cells, LLVMBuildSub(b, k, firstCell, ""))); });
          LLVMValueRef variables[2] = {own(before, get(Memory)), own(after, get(Memory))};
          auto memory = [&](const std::vector<uint8_t>& which, auto&& body) {  // (place in the tile's arrays, cell)
            for (size_t k = 0; k < which.size(); ++k)
              if (which[k])
                w.loop(zero, get(Own), 1, "variable", [&](LLVMValueRef j) {
                  j = w.add(LLVMBuildMul(b, count, x.ci64(k), ""), j);
                  body(j, w.word(memoryTable, w.add(get(MemoryFrom), j)));
                });
          };
          memory(r.loads,
                 [&](LLVMValueRef j, LLVMValueRef cell) { copy(column(accepted, cell), own(variables[0], j)); });
          auto cell = [&](Field k) {
            return own(cells, LLVMBuildSub(b, get(k), firstCell, ""));
          };
          LLVMValueRef args[] = {wide(get(Own)),
                                 wide(count),
                                 own(in, get(Inputs)),
                                 cell(Card),
                                 cell(Cache),
                                 LLVMGetParam(w.fn, 5),
                                 LLVMGetParam(w.fn, 6),
                                 own(results, get(Res)),
                                 own(results, get(Chg)),
                                 own(results, get(Jr)),
                                 own(results, get(Jq)),
                                 variables[0],
                                 variables[1],
                                 LLVMConstNull(x.ptr)};
          LLVMBuildCall2(b, LLVMGlobalGetValueType(evaluated[c].nodes), evaluated[c].nodes, args, 14, "");
          memory(r.stores,
                 [&](LLVMValueRef j, LLVMValueRef cell) { copy(own(variables[1], j), column(coming, cell)); });
          LLVMBuildBr(b, skip);
          LLVMPositionBuilderAtEnd(b, skip);
        }
        LLVMValueRef t2 = LLVMBuildMul(b, t, x.ci64(2), ""), t21 = w.add(t2, x.ci64(1));
        for (size_t k = 0; k < groups.size(); ++k) {
          const Group& g = groups[k];
          if (!to[g.target]) continue;
          w.loop(w.word(groupRange[k], t2), w.word(groupRange[k], t21), 1, "sum", [&](LLVMValueRef v) {
            LLVMValueRef line = w.at(x.i32, groupColumns[k], LLVMBuildMul(b, v, x.ci64(g.words), ""));
            // A row can stand in several lanes, and is added to once: what it held first.
            if (g.goesOn)
              lanes([&](LLVMValueRef l) {
                copy(column(to[g.target], g.slices & 1 ? w.add(w.word(line, zero), l) : w.word(line, l)), own(held, l));
              });
            lanes([&](LLVMValueRef l) {
              uint32_t word = 0;
              auto number = [&](uint32_t c) {
                const bool slice = g.slices >> c & 1;
                LLVMValueRef p = w.word(line, slice ? x.ci64(word) : w.add(l, x.ci64(word)));
                word += slice ? 1 : W;
                return slice ? w.add(p, l) : p;
              };
              LLVMValueRef row = number(0), sum = g.goesOn     ? w.load(vec, own(held, l), 8)
                                                  : g.fromZero ? x.constF(0.0, W)
                                                               : nullptr;
              for (uint32_t c = 0; c < g.terms; ++c) {
                LLVMValueRef q = w.load(vec, own(results, number(c + 1)), 8);
                const bool negative = g.signs >> c & 1;
                if (!sum)
                  sum = negative ? x.fp(LLVMBuildFNeg(b, q, "")) : q;
                else
                  sum = x.fp((negative ? LLVMBuildFSub : LLVMBuildFAdd)(b, sum, q, ""));
              }
              w.store(sum ? sum : x.constF(0.0, W), column(to[g.target], row), 8);
            });
          });
        }
        addLongRows(w, t2, t21, to, vec, [&](LLVMValueRef p) { return own(results, p); }, column);
      });
      for (int q = 0; q < 2; ++q)
        if (!cards[q].empty()) {
          LLVMValueRef which = x.table(cards[q], ".card.batch");
          w.loop(zero, x.ci64(cards[q].size()), 1, "card", [&](LLVMValueRef k) {
            LLVMValueRef e = w.word(which, k);
            copy(column(cache, w.add(e, x.ci64(cardCells[q]))), column(to[ToJr + q], e));
          });
        }
    });
    if (!modes.empty() || noiseSources) {  // each circuit's own environment, if there are any
      LLVMValueRef envs = LLVMGetParam(w.fn, 13), some = LLVMBuildICmp(b, LLVMIntNE, envs, LLVMConstNull(x.ptr), "");
      auto one = [&](size_t n, const char* label) {
        return LLVMBuildAlloca(b, LLVMArrayType2(x.f64, std::max<size_t>(n, 1)), label);
      };
      LLVMValueRef v = one(target.nets + target.flows, "v"), P = one(m.params.size(), "P"),
                   state = one(target.state, "state");
      w.loop(zero, LLVMBuildSelect(b, some, LLVMGetParam(w.fn, 0), zero, ""), 1, "environment", [&](LLVMValueRef i) {
        auto fetch = [&](size_t n, LLVMValueRef from, LLVMValueRef into) {
          w.loop(zero, x.ci64(noiseSources ? n : 0), 1, "fetch", [&](LLVMValueRef k) {
            w.store(w.load(x.f64, w.at(x.f64, from, w.add(LLVMBuildMul(b, k, stride, ""), i)), 8), w.at(x.f64, into, k),
                    8);
          });
        };
        fetch(target.nets + target.flows, V, v);
        fetch(input.params == kNone32 ? m.params.size() : input.params, LLVMGetParam(w.fn, 3), P);
        fetch(target.state, accepted, state);
        tellHost(w, w.at(x.i8, envs, LLVMBuildMul(b, i, x.ci64(sizeof(vams_env)), "")), v, P, LLVMGetParam(w.fn, 5),
                 LLVMGetParam(w.fn, 6), state);
      });
    }
    LLVMBuildRet(b, x.ci32(0));
    out.batch = w.fn;
  }
  return out;
}

std::optional<RolledNoise> emitRolledNoise(Unit& x, const RollInput& input, const RollPlan& plan, const NoiseBody& own,
                                           const AmirModule& m, const NoisePlan& noise, const NodeTable& table,
                                           const StringInterner& strings, const std::string& name) {
  const uint32_t C = static_cast<uint32_t>(plan.classes.size()), S = static_cast<uint32_t>(noise.sources.size());
  const uint32_t U = static_cast<uint32_t>(m.nets.size() + m.flows.size()),
                 contribs = static_cast<uint32_t>(own.contributions.size());
  // The values of the effects, class after class, then a 0 and a 1: where a class begins, and where the value of each effect is.
  std::vector<uint32_t> from(C + 1, 0), valueOf(noise.cells + contribs + own.slopes.size());
  for (uint32_t c = 0; c < C; ++c) from[c + 1] = from[c] + plan.classes[c].count * plan.classes[c].contribs;
  for (uint32_t i = 0; i < plan.component.size(); ++i)
    if (const uint32_t comp = plan.component[i]; comp != kNone32) {
      const uint32_t c = plan.classOf[comp];
      valueOf[input.m.body.insts[i].a - (U + S)] =
          from[c] + plan.indexOf[comp] * plan.classes[c].contribs + plan.slot[i];
    }
  std::vector<uint32_t> sums, args, texts, sources, terms;
  for (uint32_t k = 0; k < contribs; ++k)
    sums.insert(sums.end(), {noise.keyOf[own.contributions[k]], valueOf[noise.cells + k]});
  std::string chars;
  std::unordered_map<std::string_view, uint32_t> charsOf;
  for (uint32_t k = 0; k < S; ++k)
    for (uint32_t j = 0, cell = m.body.insts[noise.sources[k]].b; j < noise.sites[k].isString.size();
         ++j, cell = m.body.insts[cell].b) {
      const uint32_t to = noise.sites[k].firstCell + j;
      if (!noise.sites[k].isString[j]) {
        args.insert(args.end(), {to, valueOf[to]});
        continue;
      }
      const ir::Inst& v = m.body.insts[m.body.insts[cell].a];
      if (static_cast<AOp>(v.op) != AOp::Const) return std::nullopt;
      const std::string& text = m.strings[static_cast<size_t>(m.consts[v.a])];
      const auto [at, fresh] = charsOf.try_emplace(text, static_cast<uint32_t>(chars.size()));
      if (fresh) chars.append(text.c_str(), text.size() + 1);
      texts.insert(texts.end(), {to, valueOf[to], at->second, static_cast<uint32_t>(text.size())});
    }
  {  // vams_env.noise: the coefficient, a sum of slopes; the power and the exponent
    std::vector<std::array<uint32_t, 2>> of(table.noise.size(), {from[C], from[C]});
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> slopeAt;  // (contribution, call)
    for (uint32_t k = 0; k < own.slopes.size(); ++k)
      slopeAt[{own.contributions[own.slopes[k].first], noise.sources[own.slopes[k].second]}] =
          valueOf[noise.cells + contribs + k];
    for (const NodeTable::NoiseTerm& t : table.noiseTerms) {
      const NoisePlan::Site& site = noise.sites[noise.sourceOf[t.call]];
      of[t.source][0] = valueOf[site.firstCell];
      if (site.kind == VAMS_NOISE_SITE_FLICKER)
        of[t.source][1] = site.isString.size() > 1 ? valueOf[site.firstCell + 1] : from[C] + 1;
      if (const auto slope = slopeAt.find({t.contribution, t.call}); slope != slopeAt.end())
        terms.insert(terms.end(), {t.source | (t.reversed ? kNegative : 0), slope->second});
    }
    for (const auto& [power, exponent] : of) sources.insert(sources.end(), {power, exponent});
  }
  const uint64_t room = uint64_t(U) + S + 1 + from[C] + 2;
  if (room > (1u << 18)) return std::nullopt;  // two megabytes of stack

  std::vector<LLVMValueRef> kernels;
  for (uint32_t c = 0; c < C; ++c) {
    const RollClass& r = plan.classes[c];
    NoisePlan values;  // no source: every contribution is a key
    values.keyOf.assign(r.sub.body.insts.size(), kNone32), values.sourceOf = values.keyOf;
    for (uint32_t i = 0; i < values.keyOf.size(); ++i)
      if (static_cast<AOp>(r.sub.body.insts[i].op) == AOp::ContribFlow)
        values.keyOf[i] = r.sub.body.insts[i].a - r.inputs;
    auto k = emitCfgNoiseKernel(x, r.sub, name + "_class" + std::to_string(c),
                                std::vector<std::string>(r.sub.params.size()), strings, values);
    if (!k) return std::nullopt;
    LLVMSetVisibility(*k, LLVMDefaultVisibility);
    LLVMSetLinkage(*k, LLVMInternalLinkage);
    kernels.push_back(*k);
  }
  LLVMBuilderRef b = x.b;
  auto function = [&](const char* suffix, LLVMTypeRef result, std::vector<LLVMTypeRef> params, bool exported) {
    LLVMValueRef fn = LLVMAddFunction(x.mod, (name + suffix).c_str(),
                                      LLVMFunctionType(result, params.data(), static_cast<unsigned>(params.size()), 0));
    if (exported)
      x.exported(fn);
    else
      LLVMSetLinkage(fn, LLVMInternalLinkage), x.attr(fn, LLVMAttributeFunctionIndex, "noinline");
    x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
    LLVMPositionBuilderAtEnd(b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
    return Writer{x, b, fn, 1};
  };
  auto array = [&](uint64_t n, const char* label) {
    return LLVMBuildAlloca(b, LLVMArrayType2(x.f64, std::max<uint64_t>(n, 1)), label);
  };
  LLVMValueRef zero = x.ci64(0), null = LLVMConstNull(x.ptr);

  // (x, P, temperature, abstime, prev, probe, X): the unknowns, the sources (the probed one 1; behind the last one when there is none), the values.
  LLVMValueRef compute;
  {
    Writer w = function("_noise_values", x.voidTy, {x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.i32, x.ptr}, false);
    compute = w.fn;
    LLVMValueRef P = LLVMGetParam(w.fn, 1), prev = LLVMGetParam(w.fn, 4), probe = LLVMGetParam(w.fn, 5),
                 X = LLVMGetParam(w.fn, 6), values = w.at(x.f64, X, x.ci64(U + S + 1));
    LLVMBuildMemCpy(b, X, 8, LLVMGetParam(w.fn, 0), 8, x.ci64(8ull * U));
    LLVMBuildMemSet(b, w.at(x.f64, X, x.ci64(U)), LLVMConstNull(x.i8), x.ci64(8ull * (S + 1)), 8);
    LLVMValueRef source = LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntULT, probe, x.ci32(S), ""), probe, x.ci32(S), "");
    w.store(LLVMConstReal(x.f64, 1.0), w.at(x.f64, X, w.add(LLVMBuildZExt(b, source, x.i64, ""), x.ci64(U))), 8);
    w.loop(zero, x.ci64(from[C]), 1, "clear", [&](LLVMValueRef i) {
      w.store(LLVMConstReal(x.f64, -0.0), w.at(x.f64, values, i), 8);
    });  // -0 + v is v, whatever v is
    w.store(LLVMConstReal(x.f64, 0.0), w.at(x.f64, values, x.ci64(from[C])), 8);
    w.store(LLVMConstReal(x.f64, 1.0), w.at(x.f64, values, x.ci64(from[C] + 1)), 8);
    for (uint32_t c = 0; c < C; ++c) {
      const RollClass& r = plan.classes[c];
      std::vector<uint32_t> cells;
      for (uint32_t v : r.memory) cells.push_back(input.memory[v].first);
      LLVMValueRef in = array(r.inputs, "inputs"), card = array(r.cards + r.tables, "card"),
                   before = array(r.loads.size(), "before"), after = array(r.loads.size(), "after");
      LLVMValueRef net = x.table(r.net, ".noise.nets"), cards = x.table(r.card, ".noise.cards"),
                   constants = x.table(r.constant, ".noise.constants"), memory = x.table(cells, ".noise.variables");
      w.loop(zero, x.ci64(r.count), 1, "component", [&](LLVMValueRef i) {
        auto fetch = [&](size_t n, LLVMValueRef which, LLVMValueRef base,
                         LLVMValueRef to) {  // to[k] = base[which[i n + k]]
          LLVMValueRef row = LLVMBuildMul(b, i, x.ci64(n), "");
          w.loop(zero, x.ci64(n), 1, "fetch", [&](LLVMValueRef k) {
            w.store(w.load(x.f64, w.at(x.f64, base, w.word(which, w.add(row, k))), 8), w.at(x.f64, to, k), 8);
          });
        };
        fetch(r.inputs, net, X, in);
        fetch(r.cards, cards, P, card);
        fetch(r.loads.size(), memory, prev, before);
        if (r.tables)
          LLVMBuildMemCpy(b, w.at(x.f64, card, x.ci64(r.cards)), 8,
                          w.at(x.f64, constants, LLVMBuildMul(b, i, x.ci64(r.tables), "")), 8, x.ci64(8ull * r.tables));
        LLVMValueRef to = w.at(x.f64, values, w.add(LLVMBuildMul(b, i, x.ci64(r.contribs), ""), x.ci64(from[c])));
        LLVMValueRef a[14] = {in,
                              card,
                              LLVMGetParam(w.fn, 2),
                              LLVMGetParam(w.fn, 3),
                              LLVMConstReal(x.f64, 0.0),
                              x.ci32(0),
                              before,
                              after,
                              null,
                              null,
                              null,
                              x.ci32(~0u),
                              to,
                              null};
        LLVMBuildCall2(b, LLVMGlobalGetValueType(kernels[c]), kernels[c], a, 14, "");
      });
    }
    LLVMBuildRetVoid(b);
  }
  RolledNoise out;
  auto value = [&](const Writer& w, LLVMValueRef values, LLVMValueRef which, LLVMValueRef i) {
    return w.load(x.f64, w.at(x.f64, values, w.word(which, i)), 8);
  };
  {
    Writer w = function(
        "_eval_noise", x.i32,
        {x.ptr, x.ptr, x.f64, x.f64, x.f64, x.i32, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.i32, x.ptr, x.ptr},
        true);  // (x, P, temperature, abstime, dt, flags, prev, next, residual, jacobian, env, probe, sums, args)
    out.eval = w.fn;
    LLVMValueRef X = array(room, "x"), values = w.at(x.f64, X, x.ci64(U + S + 1));
    LLVMValueRef a[7] = {LLVMGetParam(w.fn, 0),
                         LLVMGetParam(w.fn, 1),
                         LLVMGetParam(w.fn, 2),
                         LLVMGetParam(w.fn, 3),
                         LLVMGetParam(w.fn, 6),
                         LLVMGetParam(w.fn, 11),
                         X};
    LLVMBuildCall2(b, LLVMGlobalGetValueType(compute), compute, a, 7, "");
    auto cell = [&](LLVMValueRef which, LLVMValueRef i) {
      return w.at(x.f64, LLVMGetParam(w.fn, 13), LLVMBuildMul(b, w.word(which, i), x.ci64(2), ""));
    };
    LLVMValueRef sumTable = x.table(sums, ".noise.sums"), argTable = x.table(args, ".noise.args"), one = x.ci64(1);
    w.loop(zero, x.ci64(sums.size()), 2, "sum", [&](LLVMValueRef i) {
      LLVMValueRef to = w.at(x.f64, LLVMGetParam(w.fn, 12), w.word(sumTable, i));
      w.store(x.fp(LLVMBuildFAdd(b, w.load(x.f64, to, 8), value(w, values, sumTable, w.add(i, one)), "")), to, 8);
    });
    w.loop(zero, x.ci64(args.size()), 2, "arg",
           [&](LLVMValueRef i) { w.store(value(w, values, argTable, w.add(i, one)), cell(argTable, i), 8); });
    if (!texts.empty()) {  // a text: the bits of its address, then its length; nothing of a call that does not run
      LLVMValueRef textTable = x.table(texts, ".noise.texts"), all = x.cstring(chars);
      w.loop(zero, x.ci64(texts.size()), 4, "text", [&](LLVMValueRef i) {
        LLVMValueRef to = cell(textTable, i),
                     runs = LLVMBuildFCmp(b, LLVMRealUNE, value(w, values, textTable, w.add(i, one)),
                                          LLVMConstReal(x.f64, 0.0), "");
        LLVMValueRef at = LLVMBuildPtrToInt(b, w.at(x.i8, all, w.word(textTable, w.add(i, x.ci64(2)))), x.i64, ""),
                     size = LLVMBuildUIToFP(b, w.word(textTable, w.add(i, x.ci64(3))), x.f64, "");
        w.store(LLVMBuildSelect(b, runs, at, zero, ""), to, 8);
        w.store(LLVMBuildSelect(b, runs, size, LLVMConstReal(x.f64, 0.0), ""), w.at(x.f64, to, one), 8);
      });
    }
    LLVMBuildRet(b, x.ci32(0));
  }
  {
    Writer w = function("_noise_sources", x.voidTy, {x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr}, false);
    out.sources = w.fn;
    LLVMValueRef X = array(room, "x"), values = w.at(x.f64, X, x.ci64(U + S + 1)), to = LLVMGetParam(w.fn, 5),
                 one = x.ci64(1), three = x.ci64(3);
    LLVMValueRef a[7] = {LLVMGetParam(w.fn, 0),
                         LLVMGetParam(w.fn, 1),
                         LLVMGetParam(w.fn, 2),
                         LLVMGetParam(w.fn, 3),
                         LLVMGetParam(w.fn, 4),
                         x.ci32(~0u),
                         X};
    LLVMBuildCall2(b, LLVMGlobalGetValueType(compute), compute, a, 7, "");
    LLVMValueRef sourceTable = x.table(sources, ".noise.sources"), termTable = x.table(terms, ".noise.slopes");
    w.loop(zero, x.ci64(sources.size() / 2), 1, "source", [&](LLVMValueRef k) {
      LLVMValueRef own = w.at(x.f64, to, LLVMBuildMul(b, k, three, "")), row = LLVMBuildMul(b, k, x.ci64(2), "");
      w.store(LLVMConstReal(x.f64, 0.0), own, 8);
      w.store(value(w, values, sourceTable, row), w.at(x.f64, own, one), 8);
      w.store(value(w, values, sourceTable, w.add(row, one)), w.at(x.f64, own, x.ci64(2)), 8);
    });
    w.loop(zero, x.ci64(terms.size()), 2, "slope", [&](LLVMValueRef i) {
      LLVMValueRef k = w.word(termTable, i),
                   own = w.at(x.f64, to, LLVMBuildMul(b, LLVMBuildAnd(b, k, x.ci64(kNegative - 1), ""), three, "")),
                   v = value(w, values, termTable, w.add(i, one));
      LLVMValueRef sum = w.load(x.f64, own, 8);
      w.store(LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntSLT, k, zero, ""), x.fp(LLVMBuildFSub(b, sum, v, "")),
                              x.fp(LLVMBuildFAdd(b, sum, v, "")), ""),
              own, 8);
    });
    LLVMBuildRetVoid(b);
  }
  if (x.opt.emit == EmitKind::Osdi) {  // (V, P, cache, temperature, abstime, prev, next, env)
    Writer w = function("_observe", x.voidTy, {x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr, x.ptr}, true);
    out.observe = w.fn;
    LLVMValueRef to = w.load(x.ptr, w.at(x.i8, LLVMGetParam(w.fn, 7), x.ci64(offsetof(vams_env, noise))), 8);
    LLVMValueRef a[6] = {LLVMGetParam(w.fn, 0), LLVMGetParam(w.fn, 1), LLVMGetParam(w.fn, 3),
                         LLVMGetParam(w.fn, 4), LLVMGetParam(w.fn, 5), to};
    LLVMBuildCall2(b, LLVMGlobalGetValueType(out.sources), out.sources, a, 6, "");
    LLVMBuildRetVoid(b);
  }
  return out;
}

// <m>_param_setup (vams_model.param_setup) of a module whose parameters repeat.
LLVMValueRef emitRolledParamSetup(Unit& x, const AmirModule& setup, const std::string& name, bool always) {
  const ir::Body& body = setup.body;
  const uint32_t n = static_cast<uint32_t>(body.insts.size()), P = static_cast<uint32_t>(setup.params.size());
  if (body.blocks.size() != 1 || (P < 128 && !always))
    return nullptr;  // a compact model: its straight-line code is the smaller one
  // One component per parameter: its value, and whether the value is allowed. The parameters
  // it reads come first: `level` is the length of that chain.
  std::vector<uint32_t> first(P + 1, 0), level(P, 0),
      reads(n, 0);  // reads: 1 + the highest level of the parameters an instruction depends on
  uint32_t levels = 0;
  for (uint32_t i = 0; i < n; ++i) {
    const ir::Inst& in = body.insts[i];
    const ir::OpInfo& oi = kAmirOps[in.op];
    const AOp op = static_cast<AOp>(in.op);
    if (in.type == Type::String || in.type == Type::Long) return nullptr;
    auto use = [&](ir::Operand kind, uint32_t v) {
      if (isValue(kind) && v != kNone32) reads[i] = std::max(reads[i], reads[v]);
    };
    use(oi.a, in.a);
    use(oi.b, in.b);
    use(oi.c, in.c);
    switch (op) {
      case AOp::Param: reads[i] = level[in.a] + 1; break;
      case AOp::ParamSet:
        if (body.insts[in.b].type == Type::String || body.insts[in.b].type == Type::Long) return nullptr;
        level[in.a] = reads[i];
        levels = std::max(levels, reads[i] + 1);
        ++first[in.a + 1];
        break;
      case AOp::ParamCheck:
        if (reads[i] > level[in.a]) return nullptr;  // a bound that reads more than the value does
        ++first[in.a + 1];
        break;
      case AOp::CallN:
        if (static_cast<Builtin>(in.a) != Builtin::ParamGiven || in.b == kNone32 ||
            static_cast<AOp>(body.insts[in.b].op) != AOp::Arg || body.insts[in.b].b != kNone32 ||
            static_cast<AOp>(body.insts[body.insts[in.b].a].op) != AOp::Const)
          return nullptr;
        break;
      case AOp::Pow:
        if (in.type == Type::Integer) return nullptr;
        break;
      case AOp::Arg:
      case AOp::Ret:
      case AOp::ParamIn: break;
      default:
        if (!(oi.flags & ir::Pure) || op == AOp::Potential || op == AOp::Ddt || op == AOp::FlowUnknown ||
            op == AOp::SysQuery || (op >= AOp::Shl && op <= AOp::Same))
          return nullptr;
        break;
    }
  }
  std::partial_sum(first.begin(), first.end(), first.begin());
  std::vector<uint32_t> effects(first.back()), at(first.begin(), first.end() - 1);
  for (uint32_t i = 0; i < n; ++i)
    if (AOp op = static_cast<AOp>(body.insts[i].op); op == AOp::ParamSet || op == AOp::ParamCheck)
      effects[at[body.insts[i].a]++] = i;
  for (uint32_t p = 0; p < P; ++p)
    if (first[p + 1] == first[p] || static_cast<AOp>(body.insts[effects[first[p]]].op) != AOp::ParamSet ||
        first[p + 1] - first[p] > 2)
      return nullptr;
  RollPlan plan;
  plan.slot.assign(n, kNone32);
  if (!classify(setup, first, effects, {}, [](const ir::Inst&) { return kNone32; }, always, plan)) return nullptr;
  std::vector<ClassValues> values;
  for (size_t c = 0; c < plan.classes.size(); ++c) {
    auto v = emitClassValues(x, plan.classes[c].sub, name + "_param_class" + std::to_string(c));
    if (!v) return nullptr;
    values.push_back(std::move(*v));
  }

  LLVMTypeRef params[6] = {x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};  // (in, in_text, given, P, text, refused)
  LLVMValueRef fn = LLVMAddFunction(x.mod, (name + "_param_setup").c_str(), LLVMFunctionType(x.i32, params, 6, 0));
  x.exported(fn);
  x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
  for (unsigned i = 1; i <= 6; ++i) x.attr(fn, i, "noalias");
  LLVMBuilderRef b = x.b;
  LLVMPositionBuilderAtEnd(b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
  Writer w{x, b, fn, 1};
  LLVMValueRef in = LLVMGetParam(fn, 0), given = LLVMGetParam(fn, 2), out = LLVMGetParam(fn, 3),
               refused = LLVMGetParam(fn, 5), zero = x.ci64(0), one = x.ci64(1);
  const uint32_t C = static_cast<uint32_t>(plan.classes.size());
  std::vector<std::vector<uint32_t>> members(size_t(levels) * C);
  for (uint32_t p = 0; p < P; ++p) members[size_t(level[p]) * C + plan.classOf[p]].push_back(p);
  std::vector<LLVMValueRef> ranges, words, constants, slots, results;
  std::vector<uint32_t> width;
  for (uint32_t c = 0; c < C; ++c) {
    const RollClass& r = plan.classes[c];
    std::vector<uint32_t> range, row;  // per level; per component: its parameter, then what its slots read
    std::vector<double> constant;
    for (uint32_t l = 0; l < levels; ++l) {
      range.push_back(static_cast<uint32_t>(row.size() / (1 + r.cards)));
      for (uint32_t p : members[size_t(l) * C + c]) {
        const size_t i = plan.indexOf[p];
        row.push_back(p);
        for (uint32_t k = 0; k < r.cards; ++k) row.push_back(r.card[i * r.cards + k] & ((1u << kCardKindShift) - 1));
        for (uint32_t k = 0; k < r.tables; ++k) constant.push_back(r.constant[i * r.tables + k]);
      }
    }
    range.push_back(static_cast<uint32_t>(row.size() / (1 + r.cards)));
    ranges.push_back(x.table(range, ".params.level"));
    words.push_back(x.table(row, ".params"));
    constants.push_back(constant.empty() ? nullptr : x.table(constant, ".params.constants"));
    slots.push_back(LLVMBuildAlloca(b, LLVMArrayType2(x.f64, r.cards + r.tables + 1), "slots"));
    results.push_back(LLVMBuildAlloca(b, LLVMArrayType2(x.f64, values[c].count + 1), "values"));
  }
  w.loop(zero, x.ci64(levels), 1, "level", [&](LLVMValueRef l) {
    for (uint32_t c = 0; c < C; ++c) {
      const RollClass& r = plan.classes[c];
      w.loop(w.word(ranges[c], l), w.word(ranges[c], w.add(l, one)), 1, "param", [&](LLVMValueRef i) {
        LLVMValueRef row = w.at(x.i32, words[c], LLVMBuildMul(b, i, x.ci64(1 + r.cards), "")),
                     param = w.word(row, zero);
        for (uint32_t k = 0; k < r.cards; ++k) {
          LLVMValueRef which = w.word(row, x.ci64(k + 1)), v;
          const uint32_t kind = r.card[k] >> kCardKindShift;  // the same in every component
          if (kind == CardGiven)
            v = LLVMBuildUIToFP(
                b, LLVMBuildICmp(b, LLVMIntNE, w.load(x.i8, w.at(x.i8, given, which), 1), LLVMConstNull(x.i8), ""),
                x.f64, "");
          else
            v = w.load(x.f64, w.at(x.f64, kind == CardIn ? in : out, which), 8);
          w.store(v, w.at(x.f64, slots[c], x.ci64(k)), 8);
        }
        for (uint32_t k = 0; k < r.tables; ++k)
          w.store(
              w.load(x.f64, w.at(x.f64, constants[c], w.add(LLVMBuildMul(b, i, x.ci64(r.tables), ""), x.ci64(k))), 8),
              w.at(x.f64, slots[c], x.ci64(r.cards + k)), 8);
        LLVMValueRef args[] = {slots[c], LLVMConstReal(x.f64, 0.0), results[c], LLVMConstNull(x.ptr), zero, one};
        LLVMBuildCall2(b, LLVMGlobalGetValueType(values[c].setup), values[c].setup, args, 6, "");
        auto result = [&](uint32_t k) {
          return w.load(x.f64, w.at(x.f64, results[c], x.ci64(values[c].slot[k])), 8);
        };
        w.store(result(0), w.at(x.f64, out, param), 8);
        if (r.contribs > 1) {
          LLVMValueRef bad =
              values[c].slot[1] == kNone32
                  ? LLVMConstNull(x.i8)
                  : LLVMBuildZExt(b, LLVMBuildFCmp(b, LLVMRealOEQ, result(1), LLVMConstReal(x.f64, 0.0), ""), x.i8, "");
          w.store(bad, w.at(x.i8, refused, param), 1);
        }
      });
    }
  });
  LLVMBuildRet(b, x.ci32(0));
  return fn;
}

}  // namespace vams::be
