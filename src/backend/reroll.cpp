// Repeated instances share one kernel: see reroll.h. Here: whether a module is re-rolled (rollModule), and the module made
// ready for it (RollableBody).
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

ir::Inst asInst(const ir::Inst& in, AOp op, uint32_t a, uint32_t b = kNone32, uint32_t c = kNone32) {
  return ir::Inst{static_cast<uint8_t>(op), in.type, in.flags, a, b, c};
}

// A module made ready to be cut up (reroll.h): one block, a branch flow that is an unknown read like the potential of a
// net behind the nets, so that conditions can become selections, and a variable in memory as RollInput::memory says.
// With `noise`: NoiseBody.
class RollableBody {
 public:
  RollableBody(const AmirModule& module, const NoisePlan* noise, NoiseBody* own, uint32_t firstHanging = kNone32)
      : hanging(firstHanging),
        m(module),
        noise_(noise),
        own_(own),
        nets(static_cast<uint32_t>(module.nets.size())),
        firstStore(static_cast<uint32_t>(module.nets.size() + module.flows.size())) {}

  // Null: something in the module does not allow it.
  std::optional<AmirModule> make() {
    if (std::ranges::any_of(m.flows, &AmirModule::FlowBranch::port)) return std::nullopt;
    if (!std::ranges::all_of(m.memory, plainNumber)) return std::nullopt;
    open = m;
    open.setup.clear();
    open.nets.resize(firstStore + m.memory.size(), m.name);
    if (!m.memory.empty() && !openMemory()) return std::nullopt;
    if (noise_) askForNoise();
    DiagSink scratch(nullptr);
    PassContext ctx{scratch};
    openFlows();
    runDce(open, ctx);  // the arguments of the noise calls
    if (!amirKernelGap(open).empty() || !equationsAlwaysRun()) return std::nullopt;
    runIfConvert(open, ctx);
    runSimplify(open, ctx);
    runDce(open, ctx);
    if (open.body.blocks.size() != 1 || !verifyAmir(open)) return std::nullopt;
    if (noise_ && !addNoiseSlopes(open, *own_, firstStore, firstCell, firstContribution)) return std::nullopt;
    return std::move(open);
  }

 private:
  static bool plainNumber(const AmirModule::MemoryVar& v) {
    return v.count == 1 && v.type != Type::String && v.type != Type::Long;
  }

  // A load becomes a parameter, a store a contribution to a net. Only if every evaluation stores a variable once, after
  // its last load, or never: a load sees the last accepted point.
  bool openMemory() {
    const size_t firstLoad = m.params.size();
    open.params.resize(firstLoad + m.memory.size(), m.name);
    open.paramDefaults.resize(firstLoad + m.memory.size(), 0.0);
    std::vector<uint8_t> stored(m.memory.size(), 0);
    const ir::Dominators after(m.body, true);
    for (uint32_t k = 0; k < m.body.blocks.size(); ++k)
      for (uint32_t i = m.body.blocks[k].first; i < m.body.blocks[k].first + m.body.blocks[k].count; ++i) {
        ir::Inst& in = open.body.insts[i];
        const bool store = static_cast<AOp>(in.op) == AOp::Store;
        if (!store && static_cast<AOp>(in.op) != AOp::Load) continue;
        if (stored[in.a] || (store && !noise_ && in.a < hanging && !after.dominates(k, 0))) return false;
        if (store) stored[in.a] = 1;
        if (!store)
          in = asInst(in, AOp::Param, static_cast<uint32_t>(firstLoad) + in.a);
        else
          in = noise_ ? open.body.insts[0] : asInst(in, AOp::ContribFlow, firstStore + in.a, kNone32, in.c);
      }
    open.memory.clear(), open.outputs.clear();
    return true;
  }

  // The effects of a NoiseBody instead of the module's.
  void askForNoise() {
    firstCell = firstStore + static_cast<uint32_t>(noise_->sources.size());
    firstContribution = firstCell + noise_->cells;
    auto argumentsOf = [&](AmirBuilder& b, const AmirModule& old, uint32_t i, uint32_t, const uint32_t* now) {
      if (noise_->sourceOf[i] == kNone32) return;
      const NoisePlan::Site& site = noise_->sites[noise_->sourceOf[i]];
      for (uint32_t j = 0, cell = old.body.insts[i].b; j < site.isString.size(); ++j, cell = old.body.insts[cell].b)
        b.effect(AOp::ContribFlow, firstCell + site.firstCell + j, kNone32,
                 site.isString[j] ? b.constant(1.0) : now[old.body.insts[cell].a]);
    };
    auto replacement = [&](AmirBuilder& b, const AmirModule& old, uint32_t i, uint32_t, uint32_t, uint32_t c) {
      if (noise_->keyOf[i] != kNone32) {
        const uint32_t net = firstContribution + static_cast<uint32_t>(own_->contributions.size());
        own_->contributions.push_back(i);
        return b.effect(AOp::ContribFlow, net, kNone32, c);
      }
      if (noise_->sourceOf[i] != kNone32) return b.value(AOp::Potential, Type::Real, firstStore + noise_->sourceOf[i]);
      switch (static_cast<AOp>(old.body.insts[i].op)) {
        case AOp::Ddt:  // 0 at an operating point
        case AOp::ContribFlow:
        case AOp::ContribPotential:
        case AOp::ContribKeyed:
        case AOp::JacResist:
        case AOp::JacReact: return b.zero();
        default: return kNone32;
      }
    };
    rebuildAmir(open, argumentsOf, replacement);
    open.nets.resize(firstContribution + own_->contributions.size(), m.name);
  }

  void openFlows() {
    for (ir::Inst& in : open.body.insts) {
      const AOp op = static_cast<AOp>(in.op);
      if (op == AOp::FlowUnknown) {
        in = asInst(in, AOp::Potential, nets + in.a);
      } else if (op == AOp::ContribKeyed) {
        const AmirModule::KeyedBranch& branch = m.keyed[in.a];
        if (branch.flow != kNone32)
          in = asInst(in, in.b == 0 ? AOp::ContribPotential : AOp::ContribFlow, nets + branch.flow, kNone32, in.c);
        else if (in.b == 1)
          in = asInst(in, AOp::ContribFlow, branch.pos, branch.neg, in.c);
      } else if (op == AOp::CallN && info(static_cast<Builtin>(in.a)).cls == BuiltinClass::Noise) {
        in = open.body.insts[0];  // 0 but in eval_noise
      }
    }
  }

  // What goes to a branch equation must do so at every evaluation.
  bool equationsAlwaysRun() const {
    if (open.body.blocks.size() < 2) return true;
    PairTable flows;
    const std::vector<uint8_t> beside = flowsBeside(m);
    for (uint32_t k = 0; k < m.flows.size(); ++k)
      if (!beside[k]) flows.add(m.flows[k].pos, m.flows[k].neg);
    auto toEquation = [&](const ir::Inst& in) {
      if (static_cast<AOp>(in.op) == AOp::ContribPotential) return true;
      if (static_cast<AOp>(in.op) != AOp::ContribFlow) return false;
      return (in.a >= nets && in.a < firstStore) || flows.find(in.a, in.b) != PairTable::kNone;
    };
    const ir::Dominators after(open.body, true);
    for (uint32_t k = 0; k < open.body.blocks.size(); ++k) {
      if (after.dominates(k, 0)) continue;
      const ir::Block& blk = open.body.blocks[k];
      for (uint32_t i = blk.first; i < blk.first + blk.count; ++i)
        if (toEquation(open.body.insts[i])) return false;
    }
    return true;
  }

  const uint32_t hanging;  // the first variable whose store may stand under a condition
  const AmirModule& m;
  const NoisePlan* noise_;
  NoiseBody* own_;
  AmirModule open;
  // The nets behind the module's: one per flow, per variable or source of noise, per argument cell, per contribution.
  const uint32_t nets, firstStore;
  uint32_t firstCell = 0, firstContribution = 0;
};

}  // namespace

std::optional<RollReady> readyToRoll(const Unit& x, const AmirModule& m, uint32_t hanging) {
  const uint32_t lanes = std::max(x.target.vectorWidth, 1u);
  const size_t size = rollSize(m);
  const bool all = rerolling() == Reroll::All;
  if (rerolling() == Reroll::Off || (!all && size * lanes < kLeastWork)) return std::nullopt;
  std::optional<AmirModule> open = RollableBody(m, nullptr, nullptr, hanging).make();
  if (!open) return std::nullopt;
  RollReady out{std::move(*open), flowsBeside(m), {}};
  std::optional<RollPlan> plan = planRoll(out.input(m), all);
  if (!plan || (!all && !worthRolling(*plan, size, lanes))) return std::nullopt;
  out.plan = std::move(*plan);
  return out;
}

std::optional<RolledModule> rollModule(Unit& x, const AmirModule& m, const StringInterner& strings,
                                       const std::string& name, bool batch) {
  const std::optional<RollReady> ready = readyToRoll(x, m);
  if (!ready) return std::nullopt;
  RolledModule out;
  out.table = cfgNodeTableOf(m, strings);
  if (NoisePlan sources = cfgNoisePlan(m, strings);
      !sources.empty()) {  // the kernels have to tell it, or are of no use
    NoiseBody own;
    const std::optional<AmirModule> noise = RollableBody(m, &sources, &own).make();
    if (!noise) return std::nullopt;
    const RollInput noiseBody{*noise, {},       static_cast<uint32_t>(noise->nets.size()),
                              {},     m.memory, static_cast<uint32_t>(m.params.size())};
    const std::optional<RollPlan> noisePlan = planRoll(noiseBody, true);
    if (!noisePlan) return std::nullopt;
    const auto kernels = emitRolledNoise(x, noiseBody, *noisePlan, own, m, sources, out.table, name);
    if (!kernels) return std::nullopt;
    out.noise = *kernels;
    out.noisePlan = std::move(sources);
  }
  const NodeTable& t = out.table;
  LLVMValueRef ac = nullptr;
  if (batch && !t.ac.empty() && !(ac = emitCfgAcSources(x, m, t, strings, name))) return std::nullopt;
  auto kernels = emitRolled(x, ready->input(m), RollTarget{t.entries, t.nets, t.flows, t.implicit, t.state},
                            ready->plan, strings, name, ac, batch);
  if (!kernels) return std::nullopt;
  out.kernels = *kernels;
  return out;
}

}  // namespace vams::be
