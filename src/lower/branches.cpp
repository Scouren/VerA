// The branches of a module: which flows are unknowns of the system (AmirModule::flows), and which branches need a
// key of their own because others lie over the same nets (AmirModule::keyed).
#include "lowering.h"

namespace vams {

namespace {
// What each variable and each flow source is computed from, without regard to the order of
// the statements: node v < vars.size() is a variable, vars.size() + u is `uses[u]`, the
// rest stand for conditions and for calls that assign their arguments.
struct FlowCycles {
  const HModule& h;
  std::vector<std::vector<uint32_t>> edges;
  std::vector<uint32_t> stack;
  std::vector<uint8_t> seen;
  std::function<uint32_t(uint32_t)> useOf;  // a Flow expression's flow source, or kNone32

  uint32_t node() {
    edges.emplace_back();
    return static_cast<uint32_t>(edges.size() - 1);
  }
  void reads(HExprId e, uint32_t from) {
    if (!e.valid()) return;

    HOp op = h.op(e);
    switch (op) {
      case HOp::Flow:
        if (uint32_t u = useOf(e.v); u != kNone32) edges[from].push_back(static_cast<uint32_t>(h.vars.size()) + u);
        return;
      case HOp::VarRef: edges[from].push_back(h.a(e)); return;
      case HOp::VarIndex:
        edges[from].push_back(h.a(e));
        reads(HExprId(h.b(e)), from);
        return;
      case HOp::Call:
      case HOp::UserCall: {
        uint32_t call = node();
        edges[from].push_back(call);
        const uint32_t n = h.extra[h.b(e)];
        for (uint32_t i = 0; i < n; ++i) reads(HExprId(h.extra[h.b(e) + 1 + i]), call);
        auto assigned = [&](HExprId actual) {
          if (actual.valid() && (h.op(actual) == HOp::VarRef || h.op(actual) == HOp::VarIndex))
            edges[h.a(actual)].push_back(call);
        };
        if (op == HOp::Call) {
          for (uint32_t i = 0; i < n; ++i)
            if (ArgKind kind = builtinArgKind(static_cast<Builtin>(h.a(e)), i); isOutput(kind) || kind == ArgKind::Seed)
              assigned(HExprId(h.extra[h.b(e) + 1 + i]));
        } else {
          uint32_t cell = 0;
          for (const auto& arg : h.functions[h.a(e)].args)
            for (uint32_t k = 0; k < h.vars[arg.var].count; ++k, ++cell)
              if (arg.dir != PortDir::Input) assigned(HExprId(h.extra[h.b(e) + 1 + cell]));
        }
        return;
      }
      case HOp::Select:
        reads(HExprId(h.a(e)), from);
        reads(HExprId(h.extra[h.b(e)]), from);
        reads(HExprId(h.extra[h.b(e) + 1]), from);
        return;
      default:
        if (info(op).shape == HShape::Unary || info(op).shape == HShape::Binary) reads(HExprId(h.a(e)), from);
        if (info(op).shape == HShape::Binary) reads(HExprId(h.b(e)), from);
    }
  }
  void statement(HStmtId s, uint32_t control) {
    uint32_t a = h.stmts.at<HModule::SA>(s.v), b = h.stmts.at<HModule::SB>(s.v), c = h.stmts.at<HModule::SC>(s.v);
    auto assign = [&](uint32_t to) {
      if (control != kNone32) edges[to].push_back(control);
      reads(HExprId(b), to);
    };
    auto condition = [&] {
      uint32_t n = node();
      if (control != kNone32) edges[n].push_back(control);
      reads(HExprId(a), n);
      return n;
    };
    switch (h.stmts.at<HModule::SKind>(s.v)) {
      case HStmtKind::Block:
        for (uint32_t i = 0; i < h.extra[a]; ++i) statement(HStmtId(h.extra[a + 1 + i]), control);
        break;
      case HStmtKind::Assign: assign(a); break;
      case HStmtKind::AssignIndex:
        assign(a);
        reads(HExprId(c), a);
        break;
      case HStmtKind::Contribute: {
        uint32_t u = h.op(HExprId(a)) == HOp::Flow && c != 1 ? useOf(a) : kNone32;
        assign(u == kNone32 ? node() : static_cast<uint32_t>(h.vars.size()) + u);
        break;
      }
      case HStmtKind::If: {
        uint32_t n = condition();
        statement(HStmtId(b), n);
        if (c != kNone32) statement(HStmtId(c), n);
        break;
      }
      case HStmtKind::While:
      case HStmtKind::Event: statement(HStmtId(b), condition()); break;
      case HStmtKind::SysTask: {
        uint32_t n = node();
        for (uint32_t i = 0; i < h.extra[b]; ++i) reads(HExprId(h.extra[b + 1 + i]), n);
        break;
      }
      default: break;
    }
  }
  bool reachesItself(uint32_t start) {
    seen.assign(edges.size(), 0);
    stack.assign(1, start);
    while (!stack.empty()) {
      uint32_t n = stack.back();
      stack.pop_back();
      for (uint32_t t : edges[n]) {
        if (t == start) return true;
        if (!seen[t]) seen[t] = 1, stack.push_back(t);
      }
    }
    return false;
  }
};
}  // namespace

bool Lowering::readsFlowOf(HExprId e, uint32_t pos, uint32_t neg) const {
  if (!e.valid()) return false;
  HOp op = h.op(e);
  if (op == HOp::Flow) return (h.a(e) == pos && h.b(e) == neg) || (h.a(e) == neg && h.b(e) == pos);
  switch (op) {
    case HOp::Call:
    case HOp::UserCall: {
      uint32_t x = h.b(e);
      for (uint32_t i = 0; i < h.extra[x]; ++i)
        if (readsFlowOf(HExprId(h.extra[x + 1 + i]), pos, neg)) return true;
      return false;
    }
    case HOp::Select:
      return readsFlowOf(HExprId(h.a(e)), pos, neg) || readsFlowOf(HExprId(h.extra[h.b(e)]), pos, neg) ||
             readsFlowOf(HExprId(h.extra[h.b(e) + 1]), pos, neg);
    case HOp::VarIndex: return readsFlowOf(HExprId(h.b(e)), pos, neg);
    default:
      if (info(op).shape == HShape::Unary) return readsFlowOf(HExprId(h.a(e)), pos, neg);
      if (info(op).shape == HShape::Binary)
        return readsFlowOf(HExprId(h.a(e)), pos, neg) || readsFlowOf(HExprId(h.b(e)), pos, neg);
      return false;
  }
}

namespace {

// Which branches a module uses, and what for: Lowering::classifyBranches.
class BranchUses {
 public:
  explicit BranchUses(Lowering& lowering)
      : l(lowering),
        h(lowering.h),
        named(l.arena, h.exprs.size(), kNone32),
        isTarget(l.arena, h.exprs.size(), 0),
        accesses(l.arena),
        pairTable(h.stmts.size()),
        pairs(l.arena),
        uses(l.arena) {}
  void run();

 private:
  // The accesses to each pair of nets: of the unnamed branch, one named branch, or several.
  struct Pair {
    bool unnamed = false, unnamedTarget = false, severalNamed = false;
    uint32_t named = kNone32;     // the first named branch
    uint32_t firstUse = kNone32;  // its uses, a list
    bool ambiguous() const { return severalNamed || (unnamed && named != kNone32); }
  };
  struct Use {  // a branch, in order of first use
    uint32_t pos, neg;
    uint32_t branch = kNone32;  // the named branch, or kNone32: the unnamed one
    bool potential = false, flow = false, probed = false;
    bool implicit = false;    // a flow contribution to it reads its own flow
    uint32_t next = kNone32;  // the next use of the same pair of nets
    bool pureFlow() const { return flow && !potential; }
    bool unknown() const { return potential || (probed && (!flow || implicit)); }
  };
  uint32_t pairOf(uint32_t pos, uint32_t neg) {
    const uint32_t p = pairTable.add(pos, neg);
    if (p == pairs.size()) pairs.push_back(Pair{});
    return p;
  }
  bool ambiguous(uint32_t pos, uint32_t neg) {
    const uint32_t p = pairTable.find(pos, neg);
    return p != PairTable::kNone && pairs[p].ambiguous();
  }
  HExprId target(uint32_t s) const { return HExprId(h.stmts.at<HModule::SA>(s)); }
  bool contributes(uint32_t s) const { return h.stmts.at<HModule::SKind>(s) == HStmtKind::Contribute; }
  Use& use(HExprId access);
  void readAccesses();
  void resolveAliases();
  void readUses();
  void findImplicit();
  void makeUnknowns();
  void keyAccesses(const ArenaVec<uint32_t>& keyOfUse);

  Lowering& l;
  const HModule& h;
  ArenaVec<uint32_t> named;     // per expression: the named branch it accesses
  ArenaVec<uint8_t> isTarget;   // per expression: a contribution's target
  ArenaVec<uint32_t> accesses;  // contribution targets and flow reads
  PairTable pairTable;
  ArenaVec<Pair> pairs;
  ArenaVec<Use> uses;
};

void BranchUses::run() {
  readAccesses();
  resolveAliases();
  readUses();
  findImplicit();
  makeUnknowns();
}

// Which branch an access names: a named branch by its declaration, an access on nets
// the unnamed branch of the pair. Pairs that only one branch uses keep the plain,
// net-keyed operations; a pair that several use (LRM 3.12: each is its own branch)
// gets keyed branches (AmirModule::keyed).
void BranchUses::readAccesses() {
  for (const auto& [x, branch] : h.accessBranch)
    if (x < named.size()) named[x] = branch;
  for (uint32_t s = 0; s < h.stmts.size(); ++s)
    if (contributes(s)) {
      isTarget[target(s).v] = 1;
      accesses.push_back(target(s).v);
    }
  for (uint32_t e = 0; e < h.exprs.size(); ++e)
    if (h.op(HExprId(e)) == HOp::Flow && !isTarget[e]) accesses.push_back(e);
  for (uint32_t e : accesses) {
    Pair& pair = pairs[pairOf(h.a(HExprId(e)), h.b(HExprId(e)))];
    if (named[e] == kNone32) {
      pair.unnamed = true;
      pair.unnamedTarget |= isTarget[e] != 0;
    } else if (pair.named == kNone32) {
      pair.named = named[e];
    } else {
      pair.severalNamed |= pair.named != named[e];
    }
  }
}

// An access on nets is an alias of the one named branch over them, unless the module
// contributes to the nets themselves (then that unnamed branch is a branch of its own).
void BranchUses::resolveAliases() {
  bool aliased = false;
  for (Pair& pair : pairs)
    if (pair.unnamed && !pair.unnamedTarget && pair.named != kNone32 && !pair.severalNamed) {
      pair.unnamed = false;
      aliased = true;
    }
  if (!aliased) return;
  for (uint32_t e = 0; e < h.exprs.size(); ++e) {
    const HExprId x(e);
    if ((h.op(x) != HOp::Flow && h.op(x) != HOp::Potential) || named[e] != kNone32) continue;
    const uint32_t p = pairTable.find(h.a(x), h.b(x));
    if (p != PairTable::kNone && !pairs[p].unnamed && !pairs[p].severalNamed) named[e] = pairs[p].named;
  }
}

BranchUses::Use& BranchUses::use(HExprId x) {
  uint32_t p = pairOf(h.a(x), h.b(x));
  const uint32_t branch = pairs[p].ambiguous() ? named[x.v] : kNone32;
  for (uint32_t u = pairs[p].firstUse; u != kNone32; u = uses[u].next)
    if (uses[u].branch == branch) return uses[u];
  Use added{h.a(x), h.b(x), branch};
  if (branch != kNone32) {
    // A declared ground net is the reference node (LRM 3.6.4), as in the accesses (sema).
    auto node = [&](NetId n) {
      return n.valid() && h.nets[n.v].ground ? kNone32 : n.v;
    };
    added.pos = node(h.branches[branch].pos);
    added.neg = node(h.branches[branch].neg);
    p = pairOf(added.pos, added.neg);
  }
  added.next = pairs[p].firstUse;
  pairs[p].firstUse = uses.size();
  uses.push_back(added);
  return uses.back();
}

void BranchUses::readUses() {
  for (uint32_t e : accesses)
    if (!isTarget[e]) use(HExprId(e)).probed = true;
  for (uint32_t s = 0; s < h.stmts.size(); ++s) {
    if (!contributes(s)) continue;
    const bool indirect = h.stmts.at<HModule::SC>(s) == 1;  // its flow is an unknown, like a potential source's
    Use& u = use(target(s));
    (h.op(target(s)) == HOp::Flow && !indirect ? u.flow : u.potential) = true;
  }
}

// The flow sources whose contributions read their own flow, directly or by way of others: through variables, and
// through other flow sources (`I(b1) <+ g*V(b1) - k*I(b2); I(b2) <+ h*V(b2) - k*I(b1);`).
void BranchUses::findImplicit() {
  for (uint32_t s = 0; s < h.stmts.size(); ++s) {
    if (!contributes(s) || h.op(target(s)) != HOp::Flow) continue;
    Use& u = use(target(s));
    if (l.readsFlowOf(HExprId(h.stmts.at<HModule::SB>(s)), u.pos, u.neg)) u.implicit = true;
  }
  if (std::ranges::none_of(uses, [](const Use& u) { return u.probed && u.pureFlow(); })) return;
  FlowCycles cycles{h, {}, {}, {}, [&](uint32_t e) {
                      const Use& u = use(HExprId(e));
                      return u.pureFlow() ? static_cast<uint32_t>(&u - uses.data()) : kNone32;
                    }};
  const uint32_t firstUse = static_cast<uint32_t>(h.vars.size());
  cycles.edges.resize(firstUse + uses.size());
  for (const HProcess& p : h.processes) cycles.statement(p.body, kNone32);
  for (uint32_t i = 0; i < uses.size(); ++i)
    if (uses[i].probed && uses[i].pureFlow() && !uses[i].implicit)
      uses[i].implicit = cycles.reachesItself(firstUse + i);
}

void BranchUses::makeUnknowns() {
  AmirModule& out = l.out;
  // Port branches (LRM 5.4.3): one flow unknown per port read with I(<p>).
  l.portFlow.assign(h.nets.size(), kNone32);
  for (uint32_t e = 0; e < h.exprs.size(); ++e)
    if (const HExprId x(e); h.op(x) == HOp::PortFlow && l.portFlow[h.a(x)] == kNone32) {
      l.portFlow[h.a(x)] = static_cast<uint32_t>(out.flows.size());
      out.flows.push_back(AmirModule::FlowBranch{h.a(x), kNone32, false});
      out.flows.back().port = true;
    }
  ArenaVec<uint32_t> keyOfUse(l.arena, uses.size(), kNone32);
  for (size_t i = 0; i < uses.size(); ++i) {
    const Use& u = uses[i];
    uint32_t flow = kNone32;
    if (u.unknown()) {
      flow = static_cast<uint32_t>(out.flows.size());
      out.flows.push_back(AmirModule::FlowBranch{u.pos, u.neg, !u.potential && !u.flow});
      if (l.flowPairs.add(u.pos, u.neg) == l.flowOfPair.size()) l.flowOfPair.push_back(flow);
      if (u.potential) {
        l.potentialFlows.on.resize(flow + 1, 0);
        l.potentialFlows.on[flow] = 1;
      }
    }
    if (ambiguous(u.pos, u.neg)) {
      keyOfUse[i] = static_cast<uint32_t>(out.keyed.size());
      out.keyed.push_back(AmirModule::KeyedBranch{u.pos, u.neg, flow});
    }
  }
  keyAccesses(keyOfUse);
}

// Every access on an ambiguous pair names its keyed branch (sign: written reversed).
void BranchUses::keyAccesses(const ArenaVec<uint32_t>& keyOfUse) {
  l.keyOfExpr.assign(h.exprs.size(), kNone32);
  l.keySign.assign(h.exprs.size(), 1);
  for (uint32_t e = 0; e < h.exprs.size(); ++e) {
    const HExprId x(e);
    if (h.op(x) != HOp::Flow && h.op(x) != HOp::Potential) continue;
    if (!ambiguous(h.a(x), h.b(x))) continue;
    for (uint32_t i = pairs[pairOf(h.a(x), h.b(x))].firstUse; i != kNone32; i = uses[i].next)
      if (keyOfUse[i] != kNone32 && uses[i].branch == named[e]) {
        l.keyOfExpr[e] = keyOfUse[i];
        l.keySign[e] = uses[i].pos == h.a(x) && uses[i].neg == h.b(x) ? 1 : -1;
        break;
      }
  }
}

// Whether the module only contributes flows to pairs of nets, as most do: then no flow is an unknown and no
// pair needs a key. That is so if no access is on a named branch, every contribution is a direct one to a flow,
// and there is no flow (or port flow) expression besides those targets.
bool onlyContributesFlows(const HModule& h) {
  if (!h.accessBranch.empty()) return false;
  uint32_t flows = 0, portFlows = 0, targets = 0, last = 0;
  for (HOp op : h.exprs.column<HModule::EOp>()) {
    flows += op == HOp::Flow;
    portFlows += op == HOp::PortFlow;
  }
  bool plain = portFlows == 0;
  const uint32_t* target = h.stmts.col<HModule::SA>();
  const uint32_t* indirect = h.stmts.col<HModule::SC>();
  const std::span<const HStmtKind> kinds = h.stmts.column<HModule::SKind>();
  for (uint32_t s = 0; s < kinds.size(); ++s)
    if (kinds[s] == HStmtKind::Contribute) {  // in rising order, so no target counts twice
      plain &= h.op(HExprId(target[s])) == HOp::Flow && indirect[s] != 1 && target[s] >= last;
      last = target[s] + 1;
      ++targets;
    }
  return plain && targets == flows;
}

}  // namespace

// Which branches have their flow as an unknown of the system (AmirModule::flows): the
// ones the module contributes a potential to, the ones whose flow it reads without
// contributing to them (a short circuit, LRM 5.4.2), and flow sources whose
// contribution reads their own flow (`I(b) <+ g*(V(b) - r*I(b))`): the branch equation
// I = contributed is solved with the rest of the system. Other probed flow sources are
// read with flow_probe.
void Lowering::classifyBranches() {
  if (!onlyContributesFlows(h)) BranchUses(*this).run();
}

// A flow contribution of nothing but noise is 0 at every large-signal point, and published
// models make it whatever the branch is (`V(d, di) <+ 0.0; ... I(d, di) <+ white_noise(...)`:
// BSIM4 without a drain resistance). It does not turn a potential source into a flow source
// (LRM 5.6.1.2 would): the generator lies beside the branch, on a branch of its own.
bool Lowering::onlyNoise(HExprId e) const {
  if (!e.valid()) return false;
  switch (h.op(e)) {
    case HOp::Neg: return onlyNoise(HExprId(h.a(e)));
    case HOp::Add:
    case HOp::Sub: return onlyNoise(HExprId(h.a(e))) && onlyNoise(HExprId(h.b(e)));
    case HOp::Mul: return onlyNoise(HExprId(h.a(e))) || onlyNoise(HExprId(h.b(e)));
    case HOp::Div: return onlyNoise(HExprId(h.a(e)));
    case HOp::Call:
      return info(static_cast<Builtin>(h.a(e))).cls == BuiltinClass::Noise &&
             static_cast<Builtin>(h.a(e)) != Builtin::AcStim;
    default: return false;
  }
}

uint32_t Lowering::noiseBeside(HExprId target, double& sign) {  // kNone32: the branch is never a potential source
  uint32_t pos = h.a(target), neg = h.b(target), flow = kNone32, mark;
  if (const uint32_t key = keyOf(target, sign); key != kNone32) {
    pos = out.keyed[key].pos, neg = out.keyed[key].neg, flow = out.keyed[key].flow, mark = key | 0x80000000u;
  } else {
    if (const uint32_t p = flowPairs.find(pos, neg); p != PairTable::kNone) flow = flowOfPair[p];
    mark = flow;
    if (flow != kNone32 && out.flows[flow].pos != pos) std::swap(pos, neg), sign = -sign;
  }
  if (flow == kNone32 || out.flows[flow].probeOnly || !potentialFlows.has(flow)) return kNone32;
  for (const auto& [of, key] : noiseKeys)
    if (of == mark) return key;
  out.keyed.push_back(AmirModule::KeyedBranch{pos, neg, kNone32});
  noiseKeys.push_back(NoiseKey{mark, static_cast<uint32_t>(out.keyed.size() - 1)});
  return noiseKeys.back().key;
}

}  // namespace vams
