// Repeated instances share one kernel: see reroll.h. Here: whether a module is re-rolled (rollModule), and the module made
// ready for it (bodyToRoll).
#include "reroll.h"

#include <algorithm>
#include <utility>

#include "../ir/amir_rebuild.h"

namespace vams::be {
namespace {

// So small a module (rollSize) times the lanes of a vector stays straight-line code whatever is in it.
constexpr size_t kLeastWork = 2000;

// Per branch flow that is an unknown: its branch is a keyed one (RollInput::beside).
std::vector<uint8_t> flowsBeside(const AmirModule& m) {
  std::vector<uint8_t> beside(m.flows.size(), 0);
  for (const AmirModule::KeyedBranch& k : m.keyed)
    if (k.flow != kNone32) beside[k.flow] = 1;
  return beside;
}

// The slopes of the contributions of a NoiseBody by the noise calls, as further effects. False: one is not linear in a call.
bool addNoiseSlopes(AmirModule& open, NoiseBody& own, uint32_t firstSource, uint32_t firstCell,
                    uint32_t firstContribution) {
  using Slopes = std::vector<std::pair<uint32_t, uint32_t>>;  // (source, value), sorted
  std::vector<Slopes> slope(open.body.insts.size());
  const uint32_t firstSlope = firstContribution + static_cast<uint32_t>(own.contributions.size());
  bool linear = true;
  rebuildAmir(
      open,
      [&](AmirBuilder& b, const AmirModule& old, uint32_t i, uint32_t, const uint32_t* now) {
        const ir::Inst& in = old.body.insts[i];
        const ir::OpInfo& oi = kAmirOps[in.op];
        static const Slopes kNoSlopes;
        auto of = [&](ir::Operand kind, uint32_t v) -> const Slopes& {
          return (kind == ir::Operand::V || kind == ir::Operand::O) && v != kNone32 ? slope[v] : kNoSlopes;
        };
        const Slopes &p = of(oi.a, in.a), &q = of(oi.b, in.b), &r = of(oi.c, in.c);
        auto real = [&](AOp op, uint32_t x, uint32_t y = kNone32, uint32_t z = kNone32) {
          return b.value(op, Type::Real, x, y, z);
        };
        auto merge = [&](const Slopes& x, const Slopes& y, auto&& made) {  // made(value or kNone32, value or kNone32)
          Slopes out;
          for (size_t j = 0, k = 0; j < x.size() || k < y.size();) {
            const uint32_t s = std::min(j < x.size() ? x[j].first : kNone32, k < y.size() ? y[k].first : kNone32);
            const uint32_t a = j < x.size() && x[j].first == s ? x[j++].second : kNone32,
                           c = k < y.size() && y[k].first == s ? y[k++].second : kNone32;
            out.emplace_back(s, made(a, c));
          }
          return out;
        };
        const AOp op = static_cast<AOp>(in.op);
        if (op == AOp::Potential && in.a != kNone32 && in.a >= firstSource && in.a < firstCell)
          slope[i] = {{in.a - firstSource, b.constant(1.0)}};
        if (p.empty() && q.empty() && r.empty()) return;
        switch (op) {
          case AOp::Neg: slope[i] = merge(p, {}, [&](uint32_t t, uint32_t) { return real(AOp::Neg, t); }); break;
          case AOp::Add:
            slope[i] = merge(p, q, [&](uint32_t t, uint32_t u) {
              return t == kNone32 ? u : u == kNone32 ? t : real(AOp::Add, t, u);
            });
            break;
          case AOp::Sub:
            slope[i] = merge(p, q, [&](uint32_t t, uint32_t u) {
              return t == kNone32 ? real(AOp::Neg, u) : u == kNone32 ? t : real(AOp::Sub, t, u);
            });
            break;
          case AOp::Mul:
            linear &= p.empty() || q.empty();
            slope[i] = merge(p, q, [&](uint32_t t, uint32_t u) {
              return t != kNone32 ? real(AOp::Mul, t, now[in.b]) : real(AOp::Mul, now[in.a], u);
            });
            break;
          case AOp::Div:
            linear &= q.empty();
            slope[i] = merge(p, {}, [&](uint32_t t, uint32_t) {
              return real(AOp::Mul, t, real(AOp::Div, b.constant(1.0), now[in.b]));
            });
            break;
          case AOp::Select:
            slope[i] = merge(q, r, [&](uint32_t t, uint32_t u) {
              return real(AOp::Select, now[in.a], t == kNone32 ? b.zero() : t, u == kNone32 ? b.zero() : u);
            });
            break;
          case AOp::ContribFlow:
            for (const auto& [s, t] : r)
              if (in.a >= firstContribution) {
                b.effect(AOp::ContribFlow, firstSlope + static_cast<uint32_t>(own.slopes.size()), kNone32, t);
                own.slopes.emplace_back(in.a - firstContribution, s);
              }
            break;
          default: linear &= in.type != Type::Real; break;
        }
      },
      kNoReplacement);
  open.nets.resize(firstSlope + own.slopes.size(), open.name);
  return linear;
}

// A module made ready to be cut up (reroll.h): one block, a branch flow that is an unknown read like the potential of a
// net behind the nets, so that conditions can become selections, and a variable in memory as RollInput::memory says.
// Null: something in it does not allow that. With `noise`: NoiseBody.
std::optional<AmirModule> bodyToRoll(const AmirModule& m, const NoisePlan* noise = nullptr, NoiseBody* own = nullptr) {
  if (std::ranges::any_of(m.flows, &AmirModule::FlowBranch::port)) return std::nullopt;
  if (std::ranges::any_of(m.memory, [](const AmirModule::MemoryVar& v) {
        return v.count != 1 || v.type == Type::String || v.type == Type::Long;
      }))
    return std::nullopt;
  AmirModule open = m;
  open.setup.clear();
  const uint32_t firstStore = static_cast<uint32_t>(m.nets.size() + m.flows.size()),
                 firstLoad = static_cast<uint32_t>(m.params.size());
  open.nets.resize(firstStore + m.memory.size(), m.name);
  if (!m.memory.empty()) {
    open.params.resize(firstLoad + m.memory.size(), m.name),
        open.paramDefaults.resize(firstLoad + m.memory.size(), 0.0);
    // Every evaluation stores a variable once, after its last load, or never: a load sees the last accepted point.
    std::vector<uint8_t> stored(m.memory.size(), 0);
    const ir::Dominators after(m.body, true);
    for (uint32_t k = 0; k < m.body.blocks.size(); ++k)
      for (uint32_t i = m.body.blocks[k].first; i < m.body.blocks[k].first + m.body.blocks[k].count; ++i) {
        ir::Inst& in = open.body.insts[i];
        const AOp op = static_cast<AOp>(in.op);
        if (op != AOp::Load && op != AOp::Store) continue;
        if (stored[in.a] || (op == AOp::Store && !noise && !after.dominates(k, 0))) return std::nullopt;
        if (op == AOp::Load)
          in = ir::Inst{static_cast<uint8_t>(AOp::Param), in.type, in.flags, firstLoad + in.a, kNone32, kNone32};
        else if (stored[in.a] = 1; noise)
          in = open.body.insts[0];
        else
          in = ir::Inst{static_cast<uint8_t>(AOp::ContribFlow), in.type, in.flags, firstStore + in.a, kNone32, in.c};
      }
    open.memory.clear(), open.outputs.clear();
  }
  const uint32_t firstCell = noise ? firstStore + static_cast<uint32_t>(noise->sources.size()) : 0,
                 firstContribution = noise ? firstCell + noise->cells : 0;
  if (noise) {
    rebuildAmir(
        open,
        [&](AmirBuilder& b, const AmirModule& old, uint32_t i, uint32_t, const uint32_t* now) {
          if (noise->sourceOf[i] == kNone32) return;
          const NoisePlan::Site& site = noise->sites[noise->sourceOf[i]];
          for (uint32_t j = 0, cell = old.body.insts[i].b; j < site.isString.size(); ++j, cell = old.body.insts[cell].b)
            b.effect(AOp::ContribFlow, firstCell + site.firstCell + j, kNone32,
                     site.isString[j] ? b.constant(1.0) : now[old.body.insts[cell].a]);
        },
        [&](AmirBuilder& b, const AmirModule& old, uint32_t i, uint32_t, uint32_t, uint32_t c) {
          const AOp op = static_cast<AOp>(old.body.insts[i].op);
          if (noise->keyOf[i] != kNone32)
            return own->contributions.push_back(i),
                   b.effect(AOp::ContribFlow, firstContribution + static_cast<uint32_t>(own->contributions.size()) - 1,
                            kNone32, c);
          if (noise->sourceOf[i] != kNone32)
            return b.value(AOp::Potential, Type::Real, firstStore + noise->sourceOf[i]);
          const bool unasked = op == AOp::ContribFlow || op == AOp::ContribPotential || op == AOp::ContribKeyed ||
                               op == AOp::JacResist || op == AOp::JacReact;
          return op == AOp::Ddt || unasked ? b.zero() : kNone32;  // (ddt: 0 at an operating point)
        });
    open.nets.resize(firstContribution + own->contributions.size(), m.name);
  }
  DiagSink scratch(nullptr);
  PassContext ctx{scratch};
  for (ir::Inst& in : open.body.insts) {
    const AOp op = static_cast<AOp>(in.op);
    if (op == AOp::FlowUnknown)
      in = ir::Inst{static_cast<uint8_t>(AOp::Potential),        in.type, in.flags,
                    static_cast<uint32_t>(m.nets.size()) + in.a, kNone32, kNone32};
    else if (op == AOp::ContribKeyed && in.b == 1 && m.keyed[in.a].flow == kNone32)
      in = ir::Inst{
          static_cast<uint8_t>(AOp::ContribFlow), in.type, in.flags, m.keyed[in.a].pos, m.keyed[in.a].neg, in.c};
    else if (op == AOp::ContribKeyed && m.keyed[in.a].flow != kNone32)
      in = ir::Inst{static_cast<uint8_t>(in.b == 0 ? AOp::ContribPotential : AOp::ContribFlow),
                    in.type,
                    in.flags,
                    static_cast<uint32_t>(m.nets.size()) + m.keyed[in.a].flow,
                    kNone32,
                    in.c};
    else if (op == AOp::CallN && info(static_cast<Builtin>(in.a)).cls == BuiltinClass::Noise)
      in = open.body.insts[0];  // 0 but in eval_noise
  }
  runDce(open, ctx);  // the arguments of the noise calls
  if (!amirKernelGap(open).empty()) return std::nullopt;
  if (open.body.blocks.size() > 1) {  // what goes to a branch equation must do so at every evaluation
    const ir::Dominators after(open.body, true);
    PairTable flows;
    const std::vector<uint8_t> beside = flowsBeside(m);
    for (uint32_t k = 0; k < m.flows.size(); ++k)
      if (!beside[k]) flows.add(m.flows[k].pos, m.flows[k].neg);
    for (uint32_t k = 0; k < open.body.blocks.size(); ++k)
      for (uint32_t i = 0; i < open.body.blocks[k].count && !after.dominates(k, 0); ++i) {
        const ir::Inst& in = open.body.insts[open.body.blocks[k].first + i];
        if (static_cast<AOp>(in.op) == AOp::ContribPotential ||
            (static_cast<AOp>(in.op) == AOp::ContribFlow &&
             ((in.a >= m.nets.size() && in.a < firstStore) || flows.find(in.a, in.b) != PairTable::kNone)))
          return std::nullopt;
      }
  }
  runIfConvert(open, ctx);
  runSimplify(open, ctx);
  runDce(open, ctx);
  if (open.body.blocks.size() != 1 || !verifyAmir(open)) return std::nullopt;
  if (noise && !addNoiseSlopes(open, *own, firstStore, firstCell, firstContribution)) return std::nullopt;
  return open;
}

}  // namespace

std::optional<RolledModule> rollModule(Unit& x, const AmirModule& m, const StringInterner& strings,
                                       const std::string& name, bool batch) {
  const uint32_t lanes = std::max(x.target.vectorWidth, 1u);
  const size_t size = rollSize(m);
  const bool all = rerolling() == Reroll::All;
  if (rerolling() == Reroll::Off || (!all && size * lanes < kLeastWork)) return std::nullopt;
  const std::optional<AmirModule> open = bodyToRoll(m);
  if (!open) return std::nullopt;
  const std::vector<uint8_t> beside = flowsBeside(m);
  const uint32_t params = static_cast<uint32_t>(m.params.size());
  const RollInput body{*open, m.flows, static_cast<uint32_t>(m.nets.size()), beside, m.memory, params};
  const std::optional<RollPlan> plan = planRoll(body, all);
  if (!plan || (!all && !worthRolling(*plan, size, lanes))) return std::nullopt;

  RolledModule out;
  out.table = cfgNodeTableOf(m, strings);
  if (NoisePlan sources = cfgNoisePlan(m, strings);
      !sources.empty()) {  // the kernels have to tell it, or are of no use
    NoiseBody own;
    const std::optional<AmirModule> noise = bodyToRoll(m, &sources, &own);
    if (!noise) return std::nullopt;
    const RollInput noiseBody{*noise, {}, static_cast<uint32_t>(noise->nets.size()), {}, m.memory, params};
    const std::optional<RollPlan> noisePlan = planRoll(noiseBody, true);
    if (!noisePlan) return std::nullopt;
    const auto kernels = emitRolledNoise(x, noiseBody, *noisePlan, own, m, sources, out.table, name);
    if (!kernels) return std::nullopt;
    out.noise = *kernels;
    out.noisePlan = std::move(sources);
  }
  const NodeTable& t = out.table;
  auto kernels = emitRolled(x, body, RollTarget{t.entries, t.nets, t.flows, t.implicit, t.state}, *plan, strings, name,
                            batch ? out.noise.sources : nullptr, batch);
  if (!kernels) return std::nullopt;
  out.kernels = *kernels;
  return out;
}

}  // namespace vams::be
