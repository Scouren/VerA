// Repeated instances share one kernel (reroll.h): finding them. A body is cut into components that share no value; those
// that compute the same are a class. Start at planRoll().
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
  void effects(std::span<const uint32_t> ids, std::span<const AmirModule::FlowBranch> branches, const FlowOf* flowOf,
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
      if (const uint32_t k = flowOf ? (*flowOf)(in) : kNone32; k != kNone32) {  // to a branch whose flow is an unknown
        const bool same = in.a == branches[k].pos || in.a == branches[k].neg;   // else RollInput::beside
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

// The class as a module, from the words of its first component, which name every operand as the class does.
class SubModule {
 public:
  SubModule(const AmirModule& module, Class& cls)
      : m(module),
        c(cls),
        r(cls.out),
        constTable(findTables()),
        idOf(cls.order.size()),
        loaded(r.loads.size(), kNone32),
        b(declare(), false, FpModel::Exact, cls.order.size() + cls.consts.size() + 8) {}

  void build() {
    for (size_t k = 0; k < c.consts.size(); ++k) {
      const ir::Inst& in = m.body.insts[c.consts[k]];
      constOf.push_back(constTable[k] == kNone32 ? b.constant(m.consts[in.a], in.type)
                                                 : b.value(AOp::Param, in.type, r.cards + constTable[k]));
    }
    for (uint32_t k = 0; k < r.loads.size(); ++k)  // first of all: before any store
      if (r.loads[k]) loaded[k] = b.value(AOp::Load, static_cast<Type>(r.loads[k] - 1), k);
    while (at < c.words.size()) entry(word());
    b.effect(AOp::Ret);
  }

 private:
  // A constant that is not the same in every component becomes a parameter: which one, else kNone32.
  std::vector<uint32_t> findTables() {
    const size_t slots = c.consts.size();
    auto valueOf = [&](uint32_t component, size_t slot) {
      return m.consts[m.body.insts[c.constIds[component * slots + slot]].a];
    };
    auto bitsOf = [&](uint32_t component, size_t slot) {
      return std::bit_cast<uint64_t>(valueOf(component, slot));
    };
    std::vector<uint32_t> table(slots, kNone32);
    for (size_t k = 0; k < slots; ++k)
      for (uint32_t i = 1; i < r.count && table[k] == kNone32; ++i)
        if (bitsOf(i, k) != bitsOf(0, k)) table[k] = r.tables++;
    for (uint32_t i = 0; r.tables && i < r.count; ++i)
      for (size_t k = 0; k < slots; ++k)
        if (table[k] != kNone32) r.constant.push_back(valueOf(i, k));
    return table;
  }
  AmirModule& declare() {
    AmirModule& sub = r.sub;
    sub.name = m.name;
    sub.nets.assign(r.inputs + r.contribs, m.name);
    sub.params.assign(r.cards + r.tables, m.name);
    sub.paramDefaults.assign(r.cards + r.tables, 0.0);
    for (uint32_t k = 0; k < r.loads.size(); ++k) {
      const Type type = r.loads[k] ? static_cast<Type>(r.loads[k] - 1) : Type::Real;
      sub.memory.push_back(AmirModule::MemoryVar{m.name, type, k, 1, {}});
    }
    return sub;
  }

  uint32_t word() { return c.words[at++]; }
  uint32_t operand() {
    const uint32_t code = word();
    if (code == kNone32) return kNone32;
    const uint32_t k = code & ((1u << Canon::kTagShift) - 1);
    switch (code >> Canon::kTagShift) {
      case Canon::ConstSlot: return constOf[k];
      case Canon::CardSlot:
        return k & Canon::kVariable ? loaded[k & ~Canon::kVariable] : b.value(AOp::Param, cardType[k], k);
      case Canon::Sys: return b.value(AOp::SysQuery, Type::Real, k);
      default: return idOf[k];
    }
  }
  void entry(uint32_t head) {
    if (head & Canon::kFlow) {
      const uint32_t pos = word(), neg = word();
      r.sub.flows.push_back(AmirModule::FlowBranch{pos, neg, (head & 1) != 0});
    } else if (head & Canon::kConst) {
      at += c.words[at] == Canon::kAnyReal ? 1 : 2;
    } else if (head & Canon::kCard) {
      if ((head >> 20 & 3) == CardMemory)
        ++at;
      else
        cardType.push_back(typeOf(head));
    } else if (head & Canon::kEffect) {
      effect(head);
    } else {
      value(head);
    }
  }
  void effect(uint32_t head) {
    const uint32_t value = operand();
    if (head & Canon::kStore) {
      b.effect(AOp::Store, word(), kNone32, value);
    } else if (head & Canon::kOnBranch) {
      const uint32_t pos = word(), neg = word();
      b.effect(opOf(head), pos, neg, value);
    } else {
      b.effect(AOp::ContribFlow, r.inputs + contribs++, kNone32, value);
    }
  }
  void value(uint32_t head) {
    const ir::OpInfo& oi = kAmirOps[idx(opOf(head))];
    std::array<uint32_t, 3> v{kNone32, kNone32, kNone32};
    const std::array kinds{oi.a, oi.b, oi.c};
    for (size_t k = 0; k < kinds.size(); ++k) {
      if (kinds[k] == ir::Operand::N || kinds[k] == ir::Operand::B || kinds[k] == ir::Operand::U)
        v[k] = word();
      else if (isValue(kinds[k]))
        v[k] = operand();
      else if (kinds[k] == ir::Operand::S)
        v[k] = r.sub.numStates++;
    }
    idOf[local++] = b.value(opOf(head), typeOf(head), v[0], v[1], v[2]);
  }
  static AOp opOf(uint32_t head) { return static_cast<AOp>(head & 0xff); }
  static Type typeOf(uint32_t head) { return static_cast<Type>(head >> 8 & 0xff); }

  const AmirModule& m;
  Class& c;
  RollClass& r;
  size_t at = 0;                              // the next word
  uint32_t local = 0, contribs = 0;           // values, contributions so far
  std::vector<uint32_t> constTable, constOf;  // per constant of the class: its table, its value in `sub`
  std::vector<uint32_t> idOf, loaded;         // per value of the component; per variable
  std::vector<Type> cardType;
  AmirBuilder b;
};

}  // namespace

bool classify(const AmirModule& m, std::span<const uint32_t> first, std::span<const uint32_t> effects,
              std::span<const AmirModule::FlowBranch> branches, const FlowOf* flowOf, bool always, RollPlan& plan,
              uint32_t params, uint32_t storeNet) {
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
    SubModule(m, c).build();
    plan.classes.push_back(std::move(c.out));
  }
  return true;
}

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
namespace {

// Cuts a body into components: what depends on an unknown ties the contributions that use it together; what does not
// (parameters, temperature, time, constants) is computed for each component again, as is the difference of two
// potentials. Contributions to a branch whose flow is an unknown make one equation, and a variable that is stored ties
// its store and all that reads it.
class Components {
 public:
  explicit Components(const RollInput& in)
      : input(in),
        body(in.m.body),
        n(static_cast<uint32_t>(in.m.body.insts.size())),
        F(static_cast<uint32_t>(in.flows.size())),
        M(static_cast<uint32_t>(in.memory.size())),
        firstStore(M ? in.storeNet() : kNone32),
        firstLoad(M ? in.params : kNone32),
        flowOf(in),
        sets(n + F + M) {}

  bool make(bool always, RollPlan& plan) {
    if (!tie()) return false;
    plan.component.assign(n, kNone32);
    plan.slot.assign(n, kNone32);
    plan.flowComponent.assign(F, kNone32);
    plan.flowSlot.assign(F, kNone32);
    number(plan);
    if (effects.empty()) return false;
    return classify(input.m, first, effects, input.flows, &flowOf, always, plan, firstLoad, firstStore);
  }

 private:
  // The members of `sets`: instructions, behind them the flows, and behind those the variables.
  uint32_t flow(uint32_t k) const { return n + k; }
  uint32_t variable(uint32_t v) const { return n + F + v; }
  AOp opOf(uint32_t i) const { return static_cast<AOp>(body.insts[i].op); }
  bool isStore(uint32_t i) const {
    return opOf(i) == AOp::ContribFlow && body.insts[i].a != kNone32 && body.insts[i].a >= firstStore;
  }

  // False: an instruction that no component can have.
  bool tie() {
    std::vector<uint8_t> moving(n, 0);  // depends on an unknown, or on a variable that is stored
    std::vector<uint8_t> stored(M, 0);
    for (uint32_t i = 0; i < n; ++i)
      if (isStore(i)) {
        const uint32_t v = body.insts[i].a - firstStore;
        stored[v] = 1;
        sets.join(i, variable(v));
      }
    for (uint32_t i = 0; i < n; ++i) {
      const ir::Inst& in = body.insts[i];
      const AOp op = opOf(i);
      const ir::OpInfo& oi = kAmirOps[in.op];
      const bool pure = (oi.flags & ir::Pure) != 0;
      if (op == AOp::FlowUnknown) return false;  // the body reads flows as nets (RollInput): the key does not name one
      if (op == AOp::Param && in.a >= firstLoad && in.a != kNone32 && stored[in.a - firstLoad]) {
        moving[i] = 1;
        sets.join(i, variable(in.a - firstLoad));
      }
      if (op == AOp::Potential || op == AOp::JacResist || op == AOp::JacReact)
        continue;  // the kernels make their own derivatives
      auto use = [&](ir::Operand kind, uint32_t v) {
        if (!isValue(kind) || v == kNone32) return;
        const bool potential = opOf(v) == AOp::Potential;
        if (!moving[v] && !potential) return;
        if (pure) moving[i] = 1;
        if (!potential) sets.join(i, v);
      };
      use(oi.a, in.a);
      use(oi.b, in.b);
      use(oi.c, in.c);
      if (op == AOp::ContribFlow || op == AOp::ContribPotential) {
        const uint32_t k = flowOf(in);
        if (k == kNone32 && op == AOp::ContribPotential) return false;
        if (k != kNone32) sets.join(i, flow(k));
      } else if (!pure && op != AOp::Ret) {
        return false;
      }
    }
    return true;
  }

  // Numbers the components in the order of the body, and lists the effects of each.
  void number(RollPlan& plan) {
    auto isEffect = [&](uint32_t i) {
      return i >= n || opOf(i) == AOp::ContribFlow || opOf(i) == AOp::ContribPotential;
    };
    auto component = [&](uint32_t i) -> uint32_t& {
      return i < n ? plan.component[i] : plan.flowComponent[i - n];
    };
    std::vector<uint32_t> ofSet(n + F, kNone32);
    for (uint32_t i = 0; i < n + F; ++i) {
      if (!isEffect(i)) continue;
      uint32_t& c = ofSet[sets.find(i)];
      if (c == kNone32) c = static_cast<uint32_t>(first.size()), first.push_back(0);
      component(i) = c;
      ++first[c];
    }
    first.push_back(0);
    std::exclusive_scan(first.begin(), first.end(), first.begin(), 0u);
    effects.resize(first.back());
    std::vector<uint32_t> at(first.begin(), first.end() - 1);
    for (uint32_t i = 0; i < n + F; ++i)
      if (isEffect(i)) effects[at[component(i)]++] = i;
  }

  const RollInput& input;
  const ir::Body& body;
  const uint32_t n, F, M;  // instructions, flows, variables
  const uint32_t firstStore, firstLoad;
  const FlowOf flowOf;
  Sets sets;
  std::vector<uint32_t> first, effects;  // effects[first[c]] ...: of component c
};

}  // namespace

std::optional<RollPlan> planRoll(const RollInput& input, bool always) {
  RollPlan plan;
  if (input.m.body.blocks.size() != 1 || !Components(input).make(always, plan)) return std::nullopt;
  return plan;
}

}  // namespace vams::be
