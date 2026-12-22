// Repeated instances share one kernel: see reroll.h.
#include "reroll.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <numeric>
#include <unordered_map>

#include "../../runtime/vams_model.h"
#include "vams/base/hash.h"
#include "vams/base/pair_table.h"

namespace vams::be {
namespace {

bool isValue(ir::Operand k) { return k == ir::Operand::V || k == ir::Operand::O; }
bool isLeafOp(AOp op) { return op == AOp::Const || op == AOp::Param || op == AOp::SysQuery || op == AOp::ParamIn || op == AOp::CallN; }

// What a parameter slot of a class reads: the parameter's value; in set-up code
// (AmirModule::setup) also what the card gives it, and whether it gives anything.
enum CardKind : uint32_t { CardValue = 0, CardIn = 1, CardGiven = 2 };
constexpr uint32_t kCardKindShift = 30;

// ---- components ------------------------------------------------------------------------------
struct Sets {   // union-find; the smallest member names the set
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
  Canon(const AmirModule& module) : m(module), body(module.body), at_(body.insts.size(), 0), seen_(body.insts.size(), 0) {}

  std::vector<uint32_t> words;     // the structure
  std::vector<uint32_t> order;     // the body's instructions, operands first (leaves are not listed)
  std::vector<uint32_t> nets, cards, consts;   // what each slot is: a net, a parameter, a `const` instruction
  std::vector<uint32_t> states, flows;         // ... the state of each ddt(); the component's own branch flows

  void start() {
    words.clear(), order.clear(), nets.clear(), cards.clear(), consts.clear(), states.clear(), flows.clear();
    ++epoch_;
  }
  // What an instruction's word says besides its op and type.
  enum : uint32_t { kConst = 0x10000, kCard = 0x20000, kEffect = 0x40000, kOnBranch = 0x80000, kFlow = 0x1000000, kAnyReal = 0xffffffffu };
  uint32_t contribs = 0;
  // The effects of one component, in the order of the body; `slot`: RollPlan::slot. False: a
  // derivative stands twice, and their sum would not be the body's.
  // An id past the body is a branch flow; `cfg`, `flowOf`: see classify().
  template <class FlowOf>
  bool effects(std::span<const uint32_t> ids, bool cfg, std::span<const AmirModule::FlowBranch> branches, const FlowOf& flowOf, std::vector<uint32_t>& slot, std::vector<uint32_t>& flowSlot) {
    contribs = 0;
    taken_.clear();
    for (uint32_t id : ids) {
      if (id >= body.insts.size()) {
        const uint32_t k = id - static_cast<uint32_t>(body.insts.size());
        words.push_back(kFlow | uint32_t(branches[k].probeOnly));
        words.push_back(netSlot(branches[k].pos));
        words.push_back(netSlot(branches[k].neg));
        flowSlot[k] = static_cast<uint32_t>(flows.size());
        flows.push_back(k);
        continue;
      }
      const ir::Inst& in = body.insts[id];
      if (cfg && (static_cast<AOp>(in.op) == AOp::JacResist || static_cast<AOp>(in.op) == AOp::JacReact)) continue;   // that kernel makes its own
      const AOp op = static_cast<AOp>(in.op);
      const uint32_t v = op == AOp::ParamSet || op == AOp::ParamCheck ? in.b : in.c;
      value(v);
      if (cfg && (op == AOp::ContribPotential || flowOf(in) != kNone32)) {   // to a branch whose flow is an unknown
        words.push_back(in.op | kEffect | kOnBranch);
        words.push_back(operand(v));
        words.push_back(netSlot(in.a));
        words.push_back(netSlot(in.b));
        continue;
      }
      words.push_back(in.op | kEffect);
      words.push_back(operand(v));
      if (op != AOp::JacResist && op != AOp::JacReact) {
        slot[id] = contribs++;
        continue;
      }
      const uint32_t column = netSlot(in.b), ordinal = slot[in.a];
      if (column == kNone32) return false;
      const std::array<uint32_t, 3> key{in.op, ordinal, column};
      if (std::ranges::contains(taken_, key)) return false;
      taken_.push_back(key);
      slot[id] = column;
      words.push_back(ordinal);
      words.push_back(column);
    }
    return true;
  }
  // The operand as the class names it (after value()).
  enum Tag : uint32_t { Local = 0, ConstSlot = 1, CardSlot = 2, Sys = 3 };
  static constexpr uint32_t kTagShift = 30;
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
    for (uint32_t i = 0; i < nets.size(); ++i)   // a handful
      if (nets[i] == net) return i;
    nets.push_back(net);
    return static_cast<uint32_t>(nets.size() - 1);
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
    } else if (static_cast<AOp>(in.op) != AOp::SysQuery) {
      at_[v] = static_cast<uint32_t>(cards.size());
      uint32_t card = in.a, kind = CardValue;
      if (static_cast<AOp>(in.op) == AOp::ParamIn) kind = CardIn;
      if (static_cast<AOp>(in.op) == AOp::CallN) {   // $param_given(p): one argument, the parameter's number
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
  std::vector<std::array<uint32_t, 3>> taken_;   // the component's derivatives so far
  void value(uint32_t root) {   // depth first, without recursion: a chain can be as long as the body
    std::vector<Frame>& stack = stack_;
    auto enter = [&](uint32_t v) {
      if (isLeafOp(static_cast<AOp>(body.insts[v].op))) leaf(v);
      else if (fresh(v)) stack.push_back({v, 0});
    };
    enter(root);
    while (!stack.empty()) {
      Frame& f = stack.back();
      const ir::Inst& in = body.insts[f.id];
      const ir::OpInfo& oi = kAmirOps[in.op];
      const std::array<std::pair<ir::Operand, uint32_t>, 3> ops{{{oi.a, in.a}, {oi.b, in.b}, {oi.c, in.c}}};
      while (f.next < 3 && !(isValue(ops[f.next].first) && ops[f.next].second != kNone32)) ++f.next;
      if (f.next < 3) {
        enter(ops[f.next++].second);   // may move `f`
        continue;
      }
      const uint32_t id = f.id;
      stack.pop_back();
      words.push_back(in.op | uint32_t(in.type) << 8);
      for (auto [kind, v] : ops)
        if (kind == ir::Operand::N) words.push_back(netSlot(v));
        else if (isValue(kind)) words.push_back(v == kNone32 ? kNone32 : operand(v));
        else if (kind == ir::Operand::B || kind == ir::Operand::U) words.push_back(v);
        else if (kind == ir::Operand::S) states.push_back(v);
      at_[id] = static_cast<uint32_t>(order.size());
      order.push_back(id);
    }
  }

  const AmirModule& m;
  const ir::Body& body;
  std::vector<uint32_t> at_, seen_;   // per instruction: its number in the component; the component that numbered it last
  uint32_t epoch_ = 0;
  std::vector<Frame> stack_;
};

struct Class {
  std::vector<uint32_t> words, order, effects, consts;   // of the first component
  std::vector<uint32_t> constIds;                        // [component * consts + slot]: the `const` instructions
  RollClass out;
};

// The class as a module, from its first component.
void buildSub(const AmirModule& m, Class& c) {
  const ir::Body& body = m.body;
  RollClass& r = c.out;
  const size_t slots = c.consts.size();
  auto bitsOf = [&](uint32_t id) { return std::bit_cast<uint64_t>(m.consts[body.insts[id].a]); };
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
  AmirBuilder b(sub, false, FpModel::Exact, c.order.size() + slots + 8);
  std::vector<uint32_t> idOf(c.order.size()), constOf(slots), contribs;
  for (size_t k = 0; k < slots; ++k) {
    const ir::Inst& in = body.insts[c.consts[k]];
    constOf[k] = tableOf[k] == kNone32 ? b.constant(m.consts[in.a], in.type) : b.value(AOp::Param, in.type, r.cards + tableOf[k]);
  }
  // The words, read back: they name every operand as the class does.
  size_t w = r.cfg ? 1 : 0;
  std::vector<Type> cardType;
  auto operandOf = [&](uint32_t code) {
    if (code == kNone32) return kNone32;
    const uint32_t at = code & ((1u << Canon::kTagShift) - 1);
    switch (code >> Canon::kTagShift) {
      case Canon::ConstSlot: return constOf[at];
      case Canon::CardSlot: return b.value(AOp::Param, cardType[at], at);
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
    if (head & Canon::kCard) {
      cardType.push_back(type);
      continue;
    }
    if (head & Canon::kEffect) {
      const uint32_t value = operandOf(c.words[w++]);
      if (head & Canon::kOnBranch) {
        const uint32_t pos = c.words[w++], neg = c.words[w++];
        b.effect(op, pos, neg, value);
        continue;
      }
      if (op != AOp::JacResist && op != AOp::JacReact) {
        contribs.push_back(b.effect(AOp::ContribFlow, r.inputs + static_cast<uint32_t>(contribs.size()), kNone32, value));
      } else {
        const uint32_t ordinal = c.words[w++], column = c.words[w++];
        b.effect(op, contribs[ordinal], column, value);
      }
      continue;
    }
    const ir::OpInfo& oi = kAmirOps[idx(op)];
    std::array<uint32_t, 3> v{kNone32, kNone32, kNone32};
    int at = 0;
    for (ir::Operand kind : {oi.a, oi.b, oi.c}) {
      if (kind == ir::Operand::N || kind == ir::Operand::B || kind == ir::Operand::U) v[at] = c.words[w++];
      else if (isValue(kind)) v[at] = operandOf(c.words[w++]);
      else if (kind == ir::Operand::S) v[at] = sub.numStates++;
      ++at;
    }
    idOf[local++] = b.value(op, type, v[0], v[1], v[2]);
  }
  b.effect(AOp::Ret);
}

// Sorts the components (effects[first[c]] ...: the effects of component c) into classes;
// fills classes, classOf, indexOf and slot. `cfg`: per component, RollClass::cfg; `flowOf`:
// the branch flow a contribution goes to the equation of, or kNone32. False: too little is
// repeated.
template <class FlowOf>
bool classify(const AmirModule& m, std::span<const uint32_t> first, std::span<const uint32_t> effects, std::span<const uint8_t> cfg, std::span<const AmirModule::FlowBranch> branches,
              const FlowOf& flowOf, bool always, RollPlan& plan) {
  const size_t n = m.body.insts.size();
  const uint32_t comps = static_cast<uint32_t>(first.size() - 1);
  Canon canon(m);
  std::vector<Class> classes;
  std::unordered_map<uint64_t, std::vector<uint32_t>> byHash;
  plan.classOf.resize(comps);
  plan.indexOf.resize(comps);
  size_t work = 0, unique = 0;
  for (uint32_t c = 0; c < comps; ++c) {
    canon.start();
    const std::span<const uint32_t> own = effects.subspan(first[c], first[c + 1] - first[c]);
    if (cfg[c]) canon.words.push_back(0xffffffffu);   // never equal to one that is planned
    if (!canon.effects(own, cfg[c] != 0, branches, flowOf, plan.slot, plan.flowSlot)) return false;
    work += canon.order.size();
    if (work > n * 2 && !always) return false;   // too much would be computed more than once
    std::vector<uint32_t>& same = byHash[hashBytes(canon.words.data(), canon.words.size() * 4)];
    uint32_t cls = kNone32;
    for (uint32_t k : same)
      if (classes[k].words == canon.words) cls = k;
    if (cls == kNone32) {
      unique += canon.order.size() + own.size();
      if (unique > n / 3 && !always) return false;   // no repetition
      cls = static_cast<uint32_t>(classes.size());
      same.push_back(cls);
      Class& k = classes.emplace_back();
      k.words = canon.words;
      k.order = canon.order;
      k.consts = canon.consts;
      k.out.inputs = static_cast<uint32_t>(canon.nets.size());
      k.out.cards = static_cast<uint32_t>(canon.cards.size());
      k.out.contribs = canon.contribs;
      k.out.cfg = cfg[c] != 0;
    }
    Class& k = classes[cls];
    plan.classOf[c] = cls;
    plan.indexOf[c] = k.out.count++;
    k.out.net.insert(k.out.net.end(), canon.nets.begin(), canon.nets.end());
    k.out.card.insert(k.out.card.end(), canon.cards.begin(), canon.cards.end());
    k.out.flow.insert(k.out.flow.end(), canon.flows.begin(), canon.flows.end());
    k.out.state.insert(k.out.state.end(), canon.states.begin(), canon.states.end());
    k.constIds.insert(k.constIds.end(), canon.consts.begin(), canon.consts.end());
  }
  for (Class& c : classes) {
    buildSub(m, c);
    plan.classes.push_back(std::move(c.out));
  }
  return true;
}

}  // namespace

std::optional<RollPlan> planRoll(const RollInput& input, bool always) {
  const AmirModule& m = input.m;
  const ir::Body& body = m.body;
  const uint32_t n = static_cast<uint32_t>(body.insts.size()), F = static_cast<uint32_t>(input.flows.size());
  if (body.blocks.size() != 1 || (n < kLeastToRoll && !always)) return std::nullopt;
  PairTable pairs(F);
  std::vector<uint32_t> flowOfPair;
  for (uint32_t k = 0; k < F; ++k)
    if (pairs.add(input.flows[k].pos, input.flows[k].neg) == flowOfPair.size()) flowOfPair.push_back(k);
    else return std::nullopt;
  auto flowOf = [&](const ir::Inst& in) {
    const uint32_t p = F ? pairs.find(in.a, in.b) : PairTable::kNone;
    return p == PairTable::kNone ? kNone32 : flowOfPair[p];
  };
  // What depends on an unknown ties the contributions that use it together; what does not
  // (parameters, temperature, time, constants) is computed for each component again, as is
  // the difference of two potentials. Contributions to a branch whose flow is an unknown make
  // one equation. The flows stand behind the instructions.
  std::vector<uint8_t> moving(n, 0), special(n, 0);   // special: reads a branch flow
  Sets sets(n + F);
  for (uint32_t i = 0; i < n; ++i) {
    const ir::Inst& in = body.insts[i];
    const ir::OpInfo& oi = kAmirOps[in.op];
    const AOp op = static_cast<AOp>(in.op);
    if (op == AOp::Potential) {
      special[i] = (in.a != kNone32 && in.a >= input.nets) || (in.b != kNone32 && in.b >= input.nets);
      continue;
    }
    auto use = [&](ir::Operand kind, uint32_t v) {
      if (!isValue(kind) || v == kNone32) return;
      special[i] |= special[v];
      const bool potential = static_cast<AOp>(body.insts[v].op) == AOp::Potential;
      if (!moving[v] && !potential) return;
      if (oi.flags & ir::Pure) moving[i] = 1;
      if (!potential) sets.join(i, v);
    };
    use(oi.a, in.a);
    use(oi.b, in.b);
    use(oi.c, in.c);
    if (op == AOp::JacResist || op == AOp::JacReact) {
      sets.join(i, in.a);
    } else if (op == AOp::ContribFlow || op == AOp::ContribPotential) {
      const uint32_t k = flowOf(in);
      if (k != kNone32) sets.join(i, n + k);
      else if (op == AOp::ContribPotential) return std::nullopt;
    } else if (!(oi.flags & ir::Pure) && op != AOp::Ret) {
      return std::nullopt;
    }
  }
  RollPlan plan;
  plan.component.assign(n, kNone32);
  plan.slot.assign(n, kNone32);
  plan.flowComponent.assign(F, kNone32);
  plan.flowSlot.assign(F, kNone32);
  std::vector<uint32_t> compOfSet(n + F, kNone32), first;   // first: per component, where its effects begin
  uint32_t comps = 0;
  auto isEffect = [&](uint32_t i) { return i >= n || (!(kAmirOps[body.insts[i].op].flags & ir::Pure) && static_cast<AOp>(body.insts[i].op) != AOp::Ret); };
  auto component = [&](uint32_t i) -> uint32_t& { return i < n ? plan.component[i] : plan.flowComponent[i - n]; };
  std::vector<uint8_t> cfg;
  for (uint32_t i = 0; i < n + F; ++i) {
    if (!isEffect(i)) continue;
    uint32_t& c = compOfSet[sets.find(i)];
    if (c == kNone32) c = comps++, first.push_back(0), cfg.push_back(0);
    component(i) = c;
    ++first[c];
    const bool contribution = i < n && (static_cast<AOp>(body.insts[i].op) == AOp::ContribFlow || static_cast<AOp>(body.insts[i].op) == AOp::ContribPotential);
    if (i >= n || (contribution && (special[body.insts[i].c] || input.ddt[body.insts[i].c] == NodeForm::Ddt::Nonlinear))) cfg[c] = 1;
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
  if (!classify(m, first, effects, cfg, input.flows, flowOf, always, plan)) return std::nullopt;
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
  LLVMValueRef at(LLVMTypeRef ty, LLVMValueRef base, LLVMValueRef index) const { return LLVMBuildGEP2(b, ty, base, &index, 1, ""); }
  LLVMValueRef add(LLVMValueRef v, LLVMValueRef w) const { return LLVMBuildAdd(b, v, w, ""); }
  LLVMValueRef load(LLVMTypeRef ty, LLVMValueRef ptr, unsigned align) const {
    LLVMValueRef v = LLVMBuildLoad2(b, ty, ptr, "");
    LLVMSetAlignment(v, align);
    return v;
  }
  void store(LLVMValueRef v, LLVMValueRef ptr, unsigned align) const { LLVMSetAlignment(LLVMBuildStore(b, v, ptr), align); }
  LLVMValueRef word(LLVMValueRef table, LLVMValueRef index) const { return LLVMBuildSExt(b, load(x.i32, at(x.i32, table, index), 4), x.i64, ""); }
  LLVMValueRef gather(LLVMValueRef base, LLVMValueRef index) const {   // base[index[lane]]
    LLVMTypeRef ty = x.vec(W), ptrs = LLVMVectorType(x.ptr, W), over[2] = {ty, ptrs};
    LLVMValueRef where = LLVMBuildGEP2(b, x.f64, base, &index, 1, "");
    LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID("llvm.masked.gather", 18), over, 2);
    LLVMTypeRef mask = LLVMVectorType(x.i1, W), types[4] = {ptrs, x.i32, mask, ty};
    LLVMValueRef args[4] = {where, x.ci32(8), LLVMConstAllOnes(mask), LLVMGetPoison(ty)};
    return LLVMBuildCall2(b, LLVMFunctionType(ty, types, 4, 0), f, args, 4, "");
  }
  void scatter(LLVMValueRef v, LLVMValueRef base, LLVMValueRef index) const {
    LLVMTypeRef ty = x.vec(W), ptrs = LLVMVectorType(x.ptr, W), over[2] = {ty, ptrs};
    LLVMValueRef where = LLVMBuildGEP2(b, x.f64, base, &index, 1, "");
    LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID("llvm.masked.scatter", 19), over, 2);
    LLVMTypeRef mask = LLVMVectorType(x.i1, W), types[4] = {ty, ptrs, x.i32, mask};
    LLVMValueRef args[4] = {v, where, x.ci32(8), LLVMConstAllOnes(mask)};
    LLVMBuildCall2(b, LLVMFunctionType(x.voidTy, types, 4, 0), f, args, 4, "");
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

template <class T>
LLVMValueRef rawTable(Unit& x, const std::vector<T>& v, const char* name) {   // the bytes: a constant per element would be slow to make
  LLVMValueRef g = x.privateConstant(LLVMConstStringInContext(x.c, reinterpret_cast<const char*>(v.data()), static_cast<unsigned>(v.size() * sizeof(T)), 1), name);
  LLVMSetAlignment(g, 64);
  return g;
}

enum Target : uint32_t { ToRes, ToChg, ToJr, ToJq, kTargets };
constexpr uint32_t kLongestRun = 8;        // terms of a sum that is written out; a longer one is a loop
constexpr uint32_t kNegative = 1u << 31;   // of a term's position; of a row: it goes on from an earlier tile
constexpr uint32_t kFromZero = 1u << 30;   // of a row: Group::fromZero

// Rows whose sums look alike: as many terms, of the same signs.
struct Group {
  Target target;
  bool goesOn;             // adds to what an earlier tile left in the row
  bool fromZero;           // 0 plus the first term, not the first term (-0 becomes 0)
  uint32_t terms, signs;   // bit k: term k is subtracted
  // The rows are taken a vector at a time. Column 0 is the row, column k + 1 the position of
  // term k. `slices`: the columns that are consecutive numbers in every vector.
  uint32_t slices;
  std::vector<uint32_t> range;    // per tile, its first vector and its end
  std::vector<uint32_t> index;    // per vector and column: the first number of a slice, or all of them
  uint32_t words = 0;             // of `index`, per vector
};
struct LongRows {   // the others, one after the other
  std::vector<uint32_t> range, row, begin, terms;
};

// What each tile holds of each class.
enum Field : uint32_t { Count, Inputs, Card, Cache, Res, Chg, Jr, Jq, CardFrom, TableFrom, kFields };

}  // namespace

std::optional<RolledKernels> emitRolled(Unit& x, const RollInput& input, const RollTarget& target, const RollPlan& plan, const std::string& name, const ClassEmitter& emitClass) {
  const AmirModule& m = input.m;
  const unsigned W = std::max(x.target.vectorWidth, 1u);
  const uint32_t C = static_cast<uint32_t>(plan.classes.size()), comps = static_cast<uint32_t>(plan.classOf.size());
  std::vector<ClassKernels> kernels;
  for (uint32_t c = 0; c < C; ++c) {
    auto k = emitClass(plan.classes[c], name + "_class" + std::to_string(c));
    if (!k) return std::nullopt;
    kernels.push_back(std::move(*k));
  }
  // The ddt()s that are unknowns are numbered by their state in the whole module.
  std::vector<uint32_t> implicitOf(m.numStates, kNone32);
  {
    std::vector<uint8_t> isUnknown(m.numStates, 0);
    for (uint32_t c = 0; c < C; ++c)
      if (kernels[c].implicit) {
        if (kernels[c].implicit != plan.classes[c].sub.numStates) return std::nullopt;   // which of them are, only its kernels know
        for (uint32_t s : plan.classes[c].state) isUnknown[s] = 1;
      }
    uint32_t n = 0;
    for (uint32_t s = 0; s < m.numStates; ++s)
      if (isUnknown[s]) implicitOf[s] = n++;
    if (n != target.implicit) return std::nullopt;
  }
  auto entryOf = [&](uint32_t row, uint32_t col) -> uint32_t {
    const auto it = std::ranges::lower_bound(target.entries, std::pair(row, col), {}, [](const NodeForm::Entry& e) { return std::pair(e.row, e.col); });
    return it != target.entries.end() && it->row == row && it->col == col ? static_cast<uint32_t>(it - target.entries.begin()) : kNone32;
  };
  // What the unknowns of a class are for one of its components: unknowns of the module.
  // (The nets that stand for contributions are read by nothing: the first unknown.)
  auto unknown = [&](uint32_t c, uint32_t i, uint32_t j) -> uint32_t {
    const RollClass& r = plan.classes[c];
    if (j < r.inputs) return r.net[size_t(i) * r.inputs + j];
    j -= r.inputs;
    if (j < r.contribs) return 0;
    j -= r.contribs;
    if (j < r.sub.flows.size()) return target.nets + r.flow[i * r.sub.flows.size() + j];
    j -= static_cast<uint32_t>(r.sub.flows.size());
    return target.nets + target.flows + implicitOf[r.state[size_t(i) * r.sub.numStates + j]];
  };
  // A class reads `reads(c)` unknowns and writes the rows [firstRow(c), firstRow(c) + rows(c)).
  auto reads = [&](uint32_t c) { return plan.classes[c].cfg ? kernels[c].rows : plan.classes[c].inputs; };
  auto rows = [&](uint32_t c) { return plan.classes[c].cfg ? kernels[c].rows : plan.classes[c].contribs; };
  auto firstRow = [&](uint32_t c) { return plan.classes[c].cfg ? 0 : plan.classes[c].inputs; };
  auto padded = [&](uint32_t n) { return (n + W - 1) / W * W; };
  std::vector<uint32_t> outSlots(C), react(C);
  for (uint32_t c = 0; c < C; ++c) {
    react[c] = plan.classes[c].cfg || std::ranges::contains(kernels[c].hasReact, 1) || std::ranges::any_of(kernels[c].entries, [](const NodeForm::Entry& e) { return e.react; });
    outSlots[c] = (rows(c) + static_cast<uint32_t>(kernels[c].entries.size())) * (react[c] ? 2 : 1);
  }

  // ---- tiles: runs of components whose results fit the first-level cache ----
  const char* asked = std::getenv("VAMSC_ROLL_TILE");   // measurement and test switch
  const uint32_t tile = asked ? std::max(static_cast<uint32_t>(std::strtoul(asked, nullptr, 10)), 1u) : 4096;
  std::vector<uint32_t> tileOf(comps), lane(comps);   // lane: a component's place among its class's in the tile
  uint32_t tiles = 0;
  auto cut = [&](uint32_t limit) {
    std::vector<uint32_t> n(C, 0);
    uint32_t filled = 0;
    tiles = 0;
    for (uint32_t c = 0; c < comps; ++c) {
      const uint32_t cls = plan.classOf[c];
      if (filled != 0 && filled + outSlots[cls] > limit) {
        ++tiles;
        filled = 0;
        std::ranges::fill(n, 0);
      }
      tileOf[c] = tiles;
      lane[c] = n[cls]++;
      filled += outSlots[cls];
    }
    ++tiles;
  };
  cut(tile);
  struct Term {
    uint32_t row, component, at;   // at: the class's result (a row it writes, or an entry)
    bool negative;
  };
  std::vector<Term> terms[kTargets];
  bool complete = true;   // every entry of a class is one of the module's
  auto entryTerm = [&](Target to, uint32_t row, uint32_t col, uint32_t comp, size_t at, bool negative) {
    const uint32_t e = entryOf(row, col);
    if (e == kNone32) complete = false;
    else terms[to].push_back({e, comp, static_cast<uint32_t>(at), negative});
  };
  for (uint32_t i = 0; i < m.body.insts.size(); ++i) {   // in the order of the body
    const uint32_t comp = plan.component[i];
    if (comp == kNone32) continue;
    const ir::Inst& in = m.body.insts[i];
    const uint32_t cls = plan.classOf[comp], slot = plan.slot[i];
    const ClassKernels& k = kernels[cls];
    const RollClass& r = plan.classes[cls];
    if (slot == kNone32) continue;   // part of a branch equation, or a derivative the class's kernel makes itself
    if (static_cast<AOp>(in.op) == AOp::ContribFlow) {
      for (int side = 0; side < 2; ++side) {
        const uint32_t row = side == 0 ? in.a : in.b;
        if (row == kNone32) continue;
        const uint32_t at = r.cfg ? r.inputs + slot : slot;
        if (k.hasResist[slot]) terms[ToRes].push_back({row, comp, at, side == 1});
        if (k.hasReact[slot]) terms[ToChg].push_back({row, comp, at, side == 1});
        if (!r.cfg) continue;
        for (size_t e = 0; e < k.entries.size(); ++e) {
          if (k.entries[e].row != r.inputs + slot) continue;
          const uint32_t col = unknown(cls, plan.indexOf[comp], k.entries[e].col);
          if (k.entries[e].resist) entryTerm(ToJr, row, col, comp, e, side == 1);
          if (k.entries[e].react) entryTerm(ToJq, row, col, comp, e, side == 1);
        }
      }
      continue;
    }
    const ir::Inst& contrib = m.body.insts[in.a];
    const auto e = std::ranges::find_if(k.entries, [&](const NodeForm::Entry& e) { return e.row == r.inputs + plan.slot[in.a] && e.col == slot; });
    if (e == k.entries.end()) ice("codegen: a derivative of a class has no entry");
    for (int side = 0; side < 2; ++side) {
      const uint32_t row = side == 0 ? contrib.a : contrib.b;
      if (row != kNone32) entryTerm(static_cast<AOp>(in.op) == AOp::JacResist ? ToJr : ToJq, row, in.b, comp, static_cast<size_t>(e - k.entries.begin()), side == 1);
    }
  }
  // The equations of the flows and ddt()s that are unknowns: whole rows, each of one component.
  for (uint32_t comp = 0; comp < comps; ++comp) {
    const uint32_t cls = plan.classOf[comp];
    const RollClass& r = plan.classes[cls];
    const ClassKernels& k = kernels[cls];
    if (!r.cfg) continue;
    const uint32_t own = r.inputs + r.contribs;
    for (uint32_t j = own; j < k.rows; ++j) {
      const uint32_t row = unknown(cls, plan.indexOf[comp], j);
      terms[ToRes].push_back({row, comp, j, false});
      terms[ToChg].push_back({row, comp, j, false});
    }
    for (size_t e = 0; e < k.entries.size(); ++e) {
      if (k.entries[e].row < own) continue;   // (a flow in the rows of its nets: below)
      const uint32_t row = unknown(cls, plan.indexOf[comp], k.entries[e].row), col = unknown(cls, plan.indexOf[comp], k.entries[e].col);
      if (k.entries[e].resist) entryTerm(ToJr, row, col, comp, e, false);
      if (k.entries[e].react) entryTerm(ToJq, row, col, comp, e, false);
    }
  }
  // Last, every flow that is an unknown leaves its first net and enters its second.
  std::vector<uint32_t> flowRows, flowEntries;   // (row, unknown), (entry): negative ones marked
  for (uint32_t f = 0; f < input.flows.size(); ++f)
    for (int side = 0; side < 2; ++side) {
      const uint32_t row = side == 0 ? input.flows[f].pos : input.flows[f].neg, sign = side == 0 ? 0 : kNegative;
      if (row == kNone32) continue;
      flowRows.insert(flowRows.end(), {row, (target.nets + f) | sign});
      const uint32_t e = entryOf(row, target.nets + f);
      if (e == kNone32) complete = false;
      else flowEntries.push_back(e | sign);
    }
  if (!complete) return std::nullopt;
  const uint32_t E = static_cast<uint32_t>(target.entries.size()), rowsOf[kTargets] = {target.size(), target.size(), E, E};
  // A sum of the control-flow kernels starts from 0, but for the rows that are equations.
  auto fromZero = [&](uint32_t t, uint32_t r) { return target.cfg && (t == ToRes || t == ToChg ? r : target.entries[r].row) < target.nets; };
  std::vector<uint32_t> rowBegin[kTargets];
  for (uint32_t t = 0; t < kTargets; ++t) {   // by row, each row's terms still in the order of the body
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
      for (uint32_t q = rowBegin[t][r] + 1; q < rowBegin[t][r + 1]; ++q) inOrder &= tileOf[terms[t][q - 1].component] <= tileOf[terms[t][q].component];
  if (!inOrder) cut(UINT32_MAX);

  // ---- the layout of every tile ----
  std::vector<uint32_t> layout(size_t(tiles) * C * kFields, 0), inputsFrom{0}, inputIndex, slicesFrom{0}, inputSlices, tileInputs, cardIndex;
  std::vector<double> constants;
  auto f = [&](uint32_t t, uint32_t c, Field k) -> uint32_t& { return layout[(size_t(t) * C + c) * kFields + k]; };
  std::vector<std::vector<uint32_t>> members(size_t(tiles) * C);
  for (uint32_t c = 0; c < comps; ++c) members[size_t(tileOf[c]) * C + plan.classOf[c]].push_back(plan.indexOf[c]);
  uint32_t numCache = 0, mostInputs = 0, mostOut = 0;
  for (uint32_t t = 0; t < tiles; ++t) {
    uint32_t v = 0, out = 0;
    for (uint32_t c = 0; c < C; ++c) {
      const std::vector<uint32_t>& own = members[size_t(t) * C + c];
      if (own.empty()) continue;
      const RollClass& r = plan.classes[c];
      const uint32_t s = padded(static_cast<uint32_t>(own.size())), read = reads(c);
      auto member = [&](uint32_t i) { return own[std::min<size_t>(i, own.size() - 1)]; };   // the last one again in the lanes left over
      f(t, c, Count) = s;
      f(t, c, Inputs) = v;
      v += read * s;
      for (uint32_t k = 0; k < read; ++k)
        for (uint32_t i = 0; i < s; ++i) tileInputs.push_back(unknown(c, member(i), k));
      f(t, c, Card) = numCache;
      f(t, c, CardFrom) = static_cast<uint32_t>(cardIndex.size());
      f(t, c, TableFrom) = static_cast<uint32_t>(constants.size());
      for (uint32_t k = 0; k < r.cards; ++k)
        for (uint32_t i = 0; i < s; ++i) cardIndex.push_back(r.card[size_t(member(i)) * r.cards + k]);
      for (uint32_t k = 0; k < r.tables; ++k)
        for (uint32_t i = 0; i < s; ++i) constants.push_back(r.constant[size_t(member(i)) * r.tables + k]);
      numCache += (r.cards + r.tables) * s;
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
      bool slice = true;
      for (uint32_t l = 1; l < W; ++l) slice &= from[l] == from[0] + l;
      if (slice) inputSlices.insert(inputSlices.end(), {i, from[0]});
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
  }
  if (size_t(mostInputs) + mostOut > (size_t(1) << 17)) return std::nullopt;   // a megabyte of stack

  // ---- the sums ----
  std::vector<Group> groups;
  std::vector<LongRows> longRows(kTargets);
  {
    struct Piece {   // the terms of one row in one tile
      uint32_t key, tile, row, first, count;   // key: target, whether it goes on, whether it starts from 0, terms, signs
    };
    std::vector<Piece> pieces;
    for (uint32_t t = 0; t < kTargets; ++t)
      for (uint32_t r = 0; r < rowsOf[t]; ++r) {
        const uint32_t begin = rowBegin[t][r], end = rowBegin[t][r + 1];
        if (begin == end) {
          if (t == ToRes || t == ToChg || (t == ToJr ? target.entries[r].resist : target.entries[r].react)) pieces.push_back({t << 14, 0, r, begin, 0});   // zero
          continue;
        }
        for (uint32_t q = begin, last; q < end; q = last) {
          const uint32_t tile = tileOf[terms[t][q].component];
          uint32_t signs = 0;
          for (last = q; last < end && tileOf[terms[t][last].component] == tile; ++last)
            if (last - q < kLongestRun) signs |= uint32_t(terms[t][last].negative) << (last - q);
          const uint32_t count = last - q, goesOn = q != begin;
          pieces.push_back({t << 14 | goesOn << 13 | uint32_t(!goesOn && fromZero(t, r)) << 12 | std::min(count, kLongestRun + 1) << 8 | (count > kLongestRun ? 0 : signs), tile, r, q, count});
        }
      }
    std::ranges::stable_sort(pieces, [](const Piece& p, const Piece& q) { return std::pair(p.key, p.tile) < std::pair(q.key, q.tile); });
    auto position = [&](Target t, const Term& q) {
      const uint32_t tile = tileOf[q.component], c = plan.classOf[q.component];
      static constexpr Field kWhere[] = {Res, Chg, Jr, Jq};
      return f(tile, c, kWhere[t]) + q.at * f(tile, c, Count) + lane[q.component];
    };
    std::vector<Piece> leftOver;
    for (size_t i = 0, end; i < pieces.size(); i = end) {
      for (end = i; end < pieces.size() && pieces[end].key == pieces[i].key; ++end) {}
      const uint32_t key = pieces[i].key, count = key >> 8 & 15;
      if (count > kLongestRun || end - i < 2 * W) {
        leftOver.insert(leftOver.end(), pieces.begin() + static_cast<ptrdiff_t>(i), pieces.begin() + static_cast<ptrdiff_t>(end));
        continue;
      }
      // The vectors of each tile: first the runs of rows whose numbers are consecutive in some
      // columns, then what is left, W rows at a time (the last one again in lanes left over: it
      // computes the same).
      const Target to = static_cast<Target>(key >> 14);
      const uint32_t columns = count + 1;
      struct Vec {
        uint32_t tile, slices, first;   // first: into `lanes`
      };
      std::vector<Vec> vectors;
      std::vector<uint32_t> lanes;      // [vector][column][lane]
      auto number = [&](const Piece& q, uint32_t c) { return c == 0 ? q.row : position(to, terms[to][q.first + c - 1]); };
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
          size_t run = 1;   // rows from `at` on whose results stand side by side
          while (run < W && at + run < last && number(pieces[at + run], 1) == number(pieces[at], 1) + run) ++run;
          std::vector<const Piece*> rows;
          for (size_t r = 0; r < run; ++r) rows.push_back(&pieces[at + r]);
          if (run == W) push(tile, rows);
          else rest.insert(rest.end(), rows.begin(), rows.end());
          at += run;
        }
        for (size_t r = 0; r < rest.size(); r += W) push(tile, std::span(rest).subspan(r, std::min<size_t>(W, rest.size() - r)));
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
            for (uint32_t c = 0; c < columns; ++c) g.index.insert(g.index.end(), lanes.begin() + v.first + c * W, lanes.begin() + v.first + c * W + (g.slices >> c & 1 ? 1 : W));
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
      for (Field k : {Res, Chg}) f(t, c, k) -= firstRow(c) * f(t, c, Count);
  LLVMValueRef fields = rawTable(x, layout, ".tiles"), inputTable = rawTable(x, inputIndex, ".inputs"), inputStart = rawTable(x, inputsFrom, ".inputs.tile"),
               sliceTable = rawTable(x, inputSlices, ".inputs.slices"), sliceStart = rawTable(x, slicesFrom, ".inputs.slices.tile");
  LLVMValueRef zero = x.ci64(0), perTile = x.ci64(size_t(C) * kFields);
  auto function = [&](const std::string& suffix, LLVMTypeRef result, std::vector<LLVMTypeRef> params) {
    LLVMValueRef fn = LLVMAddFunction(x.mod, (name + suffix).c_str(), LLVMFunctionType(result, params.data(), static_cast<unsigned>(params.size()), 0));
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
  out.numCache = numCache;

  {   // setup(P, temperature, cache)
    Writer w = function("_setup", x.voidTy, {x.ptr, x.f64, x.ptr});
    LLVMValueRef P = LLVMGetParam(w.fn, 0), temperature = LLVMGetParam(w.fn, 1), cache = LLVMGetParam(w.fn, 2);
    LLVMValueRef cards = cardIndex.empty() ? nullptr : rawTable(x, cardIndex, ".cards"), consts = constants.empty() ? nullptr : rawTable(x, constants, ".constants");
    for (uint32_t c = 0; c < C; ++c) {
      const RollClass& r = plan.classes[c];
      if (r.cards + r.tables == 0 && kernels[c].numCache == 0) continue;
      w.loop(zero, x.ci64(tiles), 1, "tile", [&](LLVMValueRef t) {
        LLVMValueRef base = w.add(LLVMBuildMul(b, t, perTile, ""), x.ci64(size_t(c) * kFields));
        auto get = [&](Field k) { return w.word(fields, w.add(base, x.ci64(k))); };
        LLVMValueRef count = get(Count), card = w.at(x.f64, cache, get(Card));
        if (r.cards) {
          LLVMValueRef from = w.at(x.i32, cards, get(CardFrom));
          w.loop(zero, LLVMBuildMul(b, count, x.ci64(r.cards), ""), W, "cards", [&](LLVMValueRef i) { w.store(w.gather(P, w.load(w.ints(), w.at(x.i32, from, i), 4)), w.at(x.f64, card, i), 8); });
        }
        if (r.tables) {
          LLVMValueRef from = w.at(x.f64, consts, get(TableFrom)), to = w.at(x.f64, card, LLVMBuildMul(b, count, x.ci64(r.cards), ""));
          w.loop(zero, LLVMBuildMul(b, count, x.ci64(r.tables), ""), W, "constants", [&](LLVMValueRef i) { w.store(w.load(x.vec(W), w.at(x.f64, from, i), 8), w.at(x.f64, to, i), 8); });
        }
        if (kernels[c].numCache) {
          LLVMValueRef own = w.at(x.f64, cache, get(Cache));
          w.loop(zero, count, 1, "component", [&](LLVMValueRef i) {
            LLVMTypeRef types[] = {x.ptr, x.f64, x.ptr, x.i64, x.i64};
            LLVMValueRef args[] = {card, temperature, own, i, count};
            LLVMBuildCall2(b, LLVMFunctionType(x.voidTy, types, 5, 0), kernels[c].setup, args, 5, "");
          });
        }
      });
    }
    LLVMBuildRetVoid(b);
    out.setup = w.fn;
  }

  LLVMValueRef flowTable = flowRows.empty() ? nullptr : rawTable(x, flowRows, ".flows"), flowEntryTable = flowEntries.empty() ? nullptr : rawTable(x, flowEntries, ".flows.entries");
  // What the module contributes to each branch whose flow is an unknown (vams_env.flow_mode):
  // the kind of the last contribution. They all run at every evaluation.
  std::vector<uint8_t> modes(input.flows.size(), 0);
  if (!modes.empty()) {
    std::unordered_map<uint64_t, uint32_t> flowAt;
    auto key = [](uint32_t p, uint32_t q) { return uint64_t(std::min(p, q)) << 32 | std::max(p, q); };
    for (uint32_t f = 0; f < modes.size(); ++f) flowAt[key(input.flows[f].pos, input.flows[f].neg)] = f;
    for (const ir::Inst& in : m.body.insts)
      if (static_cast<AOp>(in.op) == AOp::ContribFlow || static_cast<AOp>(in.op) == AOp::ContribPotential)
        if (auto it = flowAt.find(key(in.a, in.b)); it != flowAt.end()) modes[it->second] = static_cast<AOp>(in.op) == AOp::ContribPotential ? 2 : 1;
  }
  LLVMValueRef modeTable = modes.empty() ? nullptr : rawTable(x, modes, ".flows.mode");
  std::vector<LLVMValueRef> groupRange, groupColumns;
  for (const Group& g : groups) {
    groupRange.push_back(rawTable(x, g.range, ".sums.tile"));
    groupColumns.push_back(rawTable(x, g.index, ".sums"));
  }
  struct LongTables {
    LLVMValueRef range, row, begin, terms;
  };
  std::vector<LongTables> longTables(kTargets);
  for (uint32_t t = 0; t < kTargets; ++t)
    if (!longRows[t].row.empty()) {
      longRows[t].terms.push_back(0);   // read, not used, when the last row has no term
      longTables[t] = {rawTable(x, longRows[t].range, ".rows.tile"), rawTable(x, longRows[t].row, ".rows"), rawTable(x, longRows[t].begin, ".rows.begin"), rawTable(x, longRows[t].terms, ".rows.terms")};
    }
  for (bool resistOnly : {false, true}) {
    // (V, P, cache, temperature, abstime, RES, [CHG,] JR, [JQ,] prev, next, env)
    std::vector<LLVMTypeRef> params{x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};
    if (resistOnly) params.resize(10);
    Writer w = function(resistOnly ? "_eval_nodes_resist" : "_eval_nodes", x.i32, params);
    LLVMValueRef V = LLVMGetParam(w.fn, 0), cache = LLVMGetParam(w.fn, 2), temperature = LLVMGetParam(w.fn, 3), abstime = LLVMGetParam(w.fn, 4);
    LLVMValueRef to[kTargets] = {LLVMGetParam(w.fn, 5), resistOnly ? nullptr : LLVMGetParam(w.fn, 6), LLVMGetParam(w.fn, resistOnly ? 6 : 7), resistOnly ? nullptr : LLVMGetParam(w.fn, 8)};
    LLVMValueRef in = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, std::max(mostInputs, 1u)), "inputs"), results = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, std::max(mostOut, 1u)), "results");
    LLVMSetAlignment(in, 64);
    LLVMSetAlignment(results, 64);
    w.loop(zero, x.ci64(tiles), 1, "tile", [&](LLVMValueRef t) {
      LLVMValueRef next = w.add(t, x.ci64(1));
      w.loop(w.word(sliceStart, t), w.word(sliceStart, next), 2, "slices", [&](LLVMValueRef i) {
        LLVMValueRef into = w.at(x.f64, in, w.word(sliceTable, i)), from = w.at(x.f64, V, w.word(sliceTable, w.add(i, x.ci64(1))));
        w.store(w.load(x.vec(W), from, 8), into, 8);
      });
      w.loop(w.word(inputStart, t), w.word(inputStart, next), W + 1, "inputs", [&](LLVMValueRef i) {
        LLVMValueRef into = w.at(x.f64, in, w.word(inputTable, i)), index = w.load(w.ints(), w.at(x.i32, inputTable, w.add(i, x.ci64(1))), 4);
        w.store(w.gather(V, index), into, 8);
      });
      for (uint32_t c = 0; c < C; ++c) {
        LLVMValueRef base = w.add(LLVMBuildMul(b, t, perTile, ""), x.ci64(size_t(c) * kFields));
        auto get = [&](Field k) { return w.word(fields, w.add(base, x.ci64(k))); };
        LLVMValueRef count = get(Count);
        LLVMBasicBlockRef run = w.block("class"), skip = w.block("next");
        LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntNE, count, zero, ""), run, skip);
        LLVMPositionBuilderAtEnd(b, run);
        LLVMValueRef null = LLVMConstNull(x.ptr);
        std::vector<LLVMValueRef> args{count, count, w.at(x.f64, in, get(Inputs)), w.at(x.f64, cache, get(Card)), w.at(x.f64, cache, get(Cache)), temperature, abstime, w.at(x.f64, results, get(Res))};
        const bool both = !resistOnly || !kernels[c].resist;
        if (both) args.push_back(w.at(x.f64, results, get(Chg)));
        args.push_back(w.at(x.f64, results, get(Jr)));
        if (both) args.push_back(w.at(x.f64, results, get(Jq)));
        args.insert(args.end(), {null, null, null});
        std::vector<LLVMTypeRef> types;
        for (LLVMValueRef a : args) types.push_back(LLVMTypeOf(a));
        LLVMBuildCall2(b, LLVMFunctionType(x.i32, types.data(), static_cast<unsigned>(types.size()), 0), both ? kernels[c].nodes : kernels[c].resist, args.data(), static_cast<unsigned>(args.size()), "");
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
          auto slice = [&](uint32_t c) { return (g.slices >> c & 1) != 0; };
          auto column = [&](uint32_t c) {   // in turn: an index, or a vector of them
            LLVMValueRef p = w.at(x.i32, line, x.ci64(word));
            word += slice(c) ? 1 : W;
            return slice(c) ? LLVMBuildSExt(b, w.load(x.i32, p, 4), x.i64, "") : w.load(w.ints(), p, 4);
          };
          auto read = [&](LLVMValueRef base, uint32_t c, LLVMValueRef index) { return slice(c) ? w.load(x.vec(W), w.at(x.f64, base, index), 8) : w.gather(base, index); };
          LLVMValueRef row = column(0), sum = g.goesOn ? read(to[g.target], 0, row) : g.fromZero ? x.constF(0.0, W) : nullptr;
          for (uint32_t c = 0; c < g.terms; ++c) {
            LLVMValueRef v = read(results, c + 1, column(c + 1));
            const bool negative = g.signs >> c & 1;
            if (!sum) sum = negative ? x.fp(LLVMBuildFNeg(b, v, "")) : v;
            else sum = x.fp((negative ? LLVMBuildFSub : LLVMBuildFAdd)(b, sum, v, ""));
          }
          if (!sum) sum = x.constF(0.0, W);
          if (slice(0)) w.store(sum, w.at(x.f64, to[g.target], row), 8);
          else w.scatter(sum, to[g.target], row);
        });
      }
      for (uint32_t k = 0; k < kTargets; ++k) {
        if (!to[k] || longRows[k].row.empty()) continue;
        const LongTables& l = longTables[k];
        LLVMValueRef mask = x.ci64(kFromZero - 1);
        auto term = [&](LLVMValueRef at) {
          LLVMValueRef p = w.word(l.terms, at), v = w.load(x.f64, w.at(x.f64, results, LLVMBuildAnd(b, p, mask, "")), 8);
          return LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntSLT, p, zero, ""), x.fp(LLVMBuildFNeg(b, v, "")), v, "");
        };
        w.loop(w.word(l.range, t2), w.word(l.range, t21), 1, "row", [&](LLVMValueRef i) {
          LLVMValueRef r = w.word(l.row, i), where = w.at(x.f64, to[k], LLVMBuildAnd(b, r, mask, "")), begin = w.word(l.begin, i), end = w.word(l.begin, w.add(i, x.ci64(1)));
          LLVMValueRef goesOn = LLVMBuildICmp(b, LLVMIntSLT, r, zero, "");
          LLVMValueRef empty = LLVMBuildOr(b, LLVMBuildICmp(b, LLVMIntEQ, begin, end, ""), LLVMBuildICmp(b, LLVMIntNE, LLVMBuildAnd(b, r, x.ci64(kFromZero), ""), zero, ""), "");   // starts from 0
          LLVMValueRef first = LLVMBuildSelect(b, goesOn, w.load(x.f64, where, 8), LLVMBuildSelect(b, empty, LLVMConstReal(x.f64, 0.0), term(begin), ""), "");
          LLVMValueRef from = LLVMBuildSelect(b, LLVMBuildOr(b, goesOn, empty, ""), begin, w.add(begin, x.ci64(1)), "");
          LLVMBasicBlockRef before = LLVMGetInsertBlock(b), run = w.block("term"), done = w.block("row.done");
          LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, from, end, ""), run, done);
          LLVMPositionBuilderAtEnd(b, run);
          LLVMValueRef q = LLVMBuildPhi(b, x.i64, "k"), sum = LLVMBuildPhi(b, x.f64, "sum");
          LLVMValueRef sum1 = x.fp(LLVMBuildFAdd(b, sum, term(q), "")), q1 = w.add(q, x.ci64(1));
          LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, q1, end, ""), run, done);
          LLVMAddIncoming(q, &from, &before, 1);
          LLVMAddIncoming(q, &q1, &run, 1);
          LLVMAddIncoming(sum, &first, &before, 1);
          LLVMAddIncoming(sum, &sum1, &run, 1);
          LLVMPositionBuilderAtEnd(b, done);
          LLVMValueRef total = LLVMBuildPhi(b, x.f64, "total");
          LLVMAddIncoming(total, &first, &before, 1);
          LLVMAddIncoming(total, &sum1, &run, 1);
          w.store(total, where, 8);
        });
      }
    });
    if (!flowRows.empty()) {
      LLVMValueRef mask = x.ci64(kNegative - 1);
      auto signedBy = [&](LLVMValueRef word, LLVMValueRef v) { return LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntSLT, word, zero, ""), x.fp(LLVMBuildFNeg(b, v, "")), v, ""); };
      auto addTo = [&](LLVMValueRef where, LLVMValueRef v) { w.store(x.fp(LLVMBuildFAdd(b, w.load(x.f64, where, 8), v, "")), where, 8); };
      w.loop(zero, x.ci64(flowRows.size()), 2, "flow", [&](LLVMValueRef i) {
        LLVMValueRef from = w.word(flowTable, w.add(i, x.ci64(1)));
        addTo(w.at(x.f64, to[ToRes], w.word(flowTable, i)), signedBy(from, w.load(x.f64, w.at(x.f64, V, LLVMBuildAnd(b, from, mask, "")), 8)));
      });
      w.loop(zero, x.ci64(flowEntries.size()), 1, "flow.entry", [&](LLVMValueRef i) {
        LLVMValueRef e = w.word(flowEntryTable, i);
        addTo(w.at(x.f64, to[ToJr], LLVMBuildAnd(b, e, mask, "")), signedBy(e, LLVMConstReal(x.f64, 1.0)));
      });
    }
    if (!modes.empty()) {   // vams_env.flow_mode, if the host asks for it
      LLVMValueRef env = LLVMGetParam(w.fn, resistOnly ? 9 : 11);
      LLVMBasicBlockRef has = w.block("env"), copy = w.block("flow_mode"), done = w.block("return");
      LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntNE, env, LLVMConstNull(x.ptr), ""), has, done);
      LLVMPositionBuilderAtEnd(b, has);
      LLVMValueRef mode = w.load(x.ptr, w.at(x.i8, env, x.ci64(offsetof(vams_env, flow_mode))), 8);
      LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntNE, mode, LLVMConstNull(x.ptr), ""), copy, done);
      LLVMPositionBuilderAtEnd(b, copy);
      LLVMBuildMemCpy(b, mode, 1, modeTable, 1, x.ci64(modes.size()));
      LLVMBuildBr(b, done);
      LLVMPositionBuilderAtEnd(b, done);
    }
    LLVMBuildRet(b, x.ci32(0));
    (resistOnly ? out.resist : out.nodes) = w.fn;
  }
  return out;
}

// eval_nodes_batch: instance after instance through eval_nodes, whose components fill the
// lanes. (The kernels read the parameters from the cache.)
LLVMValueRef emitRolledBatch(Unit& x, const RollTarget& target, const RolledKernels& kernels, const std::string& name) {
  const uint32_t N = target.size();
  LLVMTypeRef params[14] = {x.i64, x.i64, x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};
  LLVMValueRef fn = LLVMAddFunction(x.mod, (name + "_eval_nodes_batch").c_str(), LLVMFunctionType(x.i32, params, 14, 0));
  x.exported(fn);
  x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
  LLVMPositionBuilderAtEnd(x.b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
  LLVMBuilderRef b = x.b;
  Writer w{x, b, fn, 1};
  const uint32_t E = static_cast<uint32_t>(target.entries.size());
  auto buffer = [&](uint32_t n, const char* label) { return LLVMBuildAlloca(b, LLVMArrayType2(x.f64, std::max(n, 1u)), label); };
  LLVMValueRef v = buffer(N, "v"), cache = buffer(kernels.numCache, "cache"), res = buffer(N, "res"), chg = buffer(N, "chg"), jr = buffer(E, "jr"), jq = buffer(E, "jq");
  LLVMValueRef stride = LLVMGetParam(fn, 1), zero = x.ci64(0);
  std::vector<uint32_t> resist, react;   // the entries that have each part: the others are not touched
  for (uint32_t e = 0; e < E; ++e) {
    if (target.entries[e].resist) resist.push_back(e);
    if (target.entries[e].react) react.push_back(e);
  }
  LLVMValueRef resistTable = resist.empty() ? nullptr : rawTable(x, resist, ".entries.resist"), reactTable = react.empty() ? nullptr : rawTable(x, react, ".entries.react");
  w.loop(zero, LLVMGetParam(fn, 0), 1, "instance", [&](LLVMValueRef i) {
    auto columns = [&](size_t n, LLVMValueRef own, unsigned param, bool out, LLVMValueRef which) {
      w.loop(zero, x.ci64(n), 1, "columns", [&](LLVMValueRef k) {
        if (which) k = w.word(which, k);
        LLVMValueRef here = w.at(x.f64, own, k), there = w.at(x.f64, LLVMGetParam(fn, param), w.add(LLVMBuildMul(b, k, stride, ""), i));
        w.store(w.load(x.f64, out ? here : there, 8), out ? there : here, 8);
      });
    };
    columns(N, v, 2, false, nullptr);
    columns(kernels.numCache, cache, 4, false, nullptr);
    LLVMValueRef null = LLVMConstNull(x.ptr);
    LLVMValueRef args[12] = {v, null, cache, LLVMGetParam(fn, 5), LLVMGetParam(fn, 6), res, chg, jr, jq, null, null, null};
    LLVMTypeRef types[12] = {x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};
    LLVMBuildCall2(b, LLVMFunctionType(x.i32, types, 12, 0), kernels.nodes, args, 12, "");
    columns(N, res, 7, true, nullptr);
    columns(N, chg, 8, true, nullptr);
    columns(resist.size(), jr, 9, true, resistTable);
    columns(react.size(), jq, 10, true, reactTable);
  });
  LLVMBuildRet(b, x.ci32(0));
  return fn;
}

// <m>_param_setup (vams_model.param_setup) of a module whose parameters repeat.
LLVMValueRef emitRolledParamSetup(Unit& x, const AmirModule& setup, const std::string& name, bool always, const ValuesEmitter& emitClass) {
  const ir::Body& body = setup.body;
  const uint32_t n = static_cast<uint32_t>(body.insts.size()), P = static_cast<uint32_t>(setup.params.size());
  if (body.blocks.size() != 1 || (P < 128 && !always)) return nullptr;   // a compact model: its straight-line code is the smaller one
  // One component per parameter: its value, and whether the value is allowed. The parameters
  // it reads come first: `level` is the length of that chain.
  std::vector<uint32_t> first(P + 1, 0), level(P, 0), reads(n, 0);   // reads: 1 + the highest level of the parameters an instruction depends on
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
        if (reads[i] > level[in.a]) return nullptr;   // a bound that reads more than the value does
        ++first[in.a + 1];
        break;
      case AOp::CallN:
        if (static_cast<Builtin>(in.a) != Builtin::ParamGiven || in.b == kNone32 || static_cast<AOp>(body.insts[in.b].op) != AOp::Arg || body.insts[in.b].b != kNone32 ||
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
        if (!(oi.flags & ir::Pure) || op == AOp::Potential || op == AOp::Ddt || op == AOp::FlowUnknown || op == AOp::SysQuery || (op >= AOp::Shl && op <= AOp::Bitcast)) return nullptr;
        break;
    }
  }
  std::partial_sum(first.begin(), first.end(), first.begin());
  std::vector<uint32_t> effects(first.back()), at(first.begin(), first.end() - 1);
  for (uint32_t i = 0; i < n; ++i)
    if (AOp op = static_cast<AOp>(body.insts[i].op); op == AOp::ParamSet || op == AOp::ParamCheck) effects[at[body.insts[i].a]++] = i;
  for (uint32_t p = 0; p < P; ++p)
    if (first[p + 1] == first[p] || static_cast<AOp>(body.insts[effects[first[p]]].op) != AOp::ParamSet || first[p + 1] - first[p] > 2) return nullptr;
  RollPlan plan;
  plan.slot.assign(n, kNone32);
  const std::vector<uint8_t> planned(P, 0);
  if (!classify(setup, first, effects, planned, {}, [](const ir::Inst&) { return kNone32; }, always, plan)) return nullptr;
  std::vector<ClassValues> values;
  for (size_t c = 0; c < plan.classes.size(); ++c) {
    auto v = emitClass(plan.classes[c].sub, name + "_param_class" + std::to_string(c));
    if (!v) return nullptr;
    values.push_back(std::move(*v));
  }

  LLVMTypeRef params[6] = {x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};   // (in, in_text, given, P, text, refused)
  LLVMValueRef fn = LLVMAddFunction(x.mod, (name + "_param_setup").c_str(), LLVMFunctionType(x.i32, params, 6, 0));
  x.exported(fn);
  x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
  for (unsigned i = 1; i <= 6; ++i) x.attr(fn, i, "noalias");
  LLVMBuilderRef b = x.b;
  LLVMPositionBuilderAtEnd(b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
  Writer w{x, b, fn, 1};
  LLVMValueRef in = LLVMGetParam(fn, 0), given = LLVMGetParam(fn, 2), out = LLVMGetParam(fn, 3), refused = LLVMGetParam(fn, 5), zero = x.ci64(0), one = x.ci64(1);
  const uint32_t C = static_cast<uint32_t>(plan.classes.size());
  std::vector<std::vector<uint32_t>> members(size_t(levels) * C);
  for (uint32_t p = 0; p < P; ++p) members[size_t(level[p]) * C + plan.classOf[p]].push_back(p);
  std::vector<LLVMValueRef> ranges, words, constants, slots, results;
  std::vector<uint32_t> width;
  for (uint32_t c = 0; c < C; ++c) {
    const RollClass& r = plan.classes[c];
    std::vector<uint32_t> range, row;   // per level; per component: its parameter, then what its slots read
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
    ranges.push_back(rawTable(x, range, ".params.level"));
    words.push_back(rawTable(x, row, ".params"));
    constants.push_back(constant.empty() ? nullptr : rawTable(x, constant, ".params.constants"));
    slots.push_back(LLVMBuildAlloca(b, LLVMArrayType2(x.f64, r.cards + r.tables + 1), "slots"));
    results.push_back(LLVMBuildAlloca(b, LLVMArrayType2(x.f64, values[c].count + 1), "values"));
  }
  w.loop(zero, x.ci64(levels), 1, "level", [&](LLVMValueRef l) {
    for (uint32_t c = 0; c < C; ++c) {
      const RollClass& r = plan.classes[c];
      w.loop(w.word(ranges[c], l), w.word(ranges[c], w.add(l, one)), 1, "param", [&](LLVMValueRef i) {
        LLVMValueRef row = w.at(x.i32, words[c], LLVMBuildMul(b, i, x.ci64(1 + r.cards), "")), param = w.word(row, zero);
        for (uint32_t k = 0; k < r.cards; ++k) {
          LLVMValueRef which = w.word(row, x.ci64(k + 1)), v;
          const uint32_t kind = r.card[k] >> kCardKindShift;   // the same in every component
          if (kind == CardGiven) v = LLVMBuildUIToFP(b, LLVMBuildICmp(b, LLVMIntNE, w.load(x.i8, w.at(x.i8, given, which), 1), LLVMConstNull(x.i8), ""), x.f64, "");
          else v = w.load(x.f64, w.at(x.f64, kind == CardIn ? in : out, which), 8);
          w.store(v, w.at(x.f64, slots[c], x.ci64(k)), 8);
        }
        for (uint32_t k = 0; k < r.tables; ++k)
          w.store(w.load(x.f64, w.at(x.f64, constants[c], w.add(LLVMBuildMul(b, i, x.ci64(r.tables), ""), x.ci64(k))), 8), w.at(x.f64, slots[c], x.ci64(r.cards + k)), 8);
        LLVMTypeRef types[] = {x.ptr, x.f64, x.ptr, x.i64, x.i64};
        LLVMValueRef args[] = {slots[c], LLVMConstReal(x.f64, 0.0), results[c], zero, one};
        LLVMBuildCall2(b, LLVMFunctionType(x.voidTy, types, 5, 0), values[c].setup, args, 5, "");
        auto result = [&](uint32_t k) { return w.load(x.f64, w.at(x.f64, results[c], x.ci64(values[c].slot[k])), 8); };
        w.store(result(0), w.at(x.f64, out, param), 8);
        if (r.contribs > 1) {
          LLVMValueRef bad = values[c].slot[1] == kNone32 ? LLVMConstNull(x.i8) : LLVMBuildZExt(b, LLVMBuildFCmp(b, LLVMRealOEQ, result(1), LLVMConstReal(x.f64, 0.0), ""), x.i8, "");
          w.store(bad, w.at(x.i8, refused, param), 1);
        }
      });
    }
  });
  LLVMBuildRet(b, x.ci32(0));
  return fn;
}

}  // namespace vams::be
