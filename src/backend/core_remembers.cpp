// vams_core_layout.remembers: who reads the variables that carry something from one point to the next, by all that they can reach, as a
// value or as what decides between values.
//
// A model seldom says it as plainly as `if (m == 1) x = ...; if (m == 1) I <+ x;`. BSIM4 takes a switch of its card, makes 0 of a number
// that it does not know, assigns in one place for each that is left and reads for all of them, or reads by the switch itself. No single
// condition says there that an assignment comes before the read, but the numbers that the switch can have do. So the walk is made for each
// of them: an integer parameter at each number that the module compares it with, and between those. On every card it has one of them, so
// what holds in all these cases holds.
//
// ponytail: one parameter at a time. A read that only two of them together rule out counts as one (never the other way round); their pairs,
// if a model needs it.
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <vector>

#include "core_facts.h"
#include "kernel/card_only.h"
#include "kernel/emitter.h"
#include "vams/ir/control_deps.h"

namespace vams::be {
namespace {

// The numbers that a value can be; twice NaN: any, or none at all.
struct Range {
  double lo = std::numeric_limits<double>::quiet_NaN(), hi = lo;
};
constexpr Range kNo{0.0, 0.0}, kYes{1.0, 1.0}, kEither{0.0, 1.0};

Range truth(bool yes, bool no) {
  return yes ? kYes : no ? kNo : kEither;
}
Range isTrue(Range v) {
  return truth(v.lo > 0.0 || v.hi < 0.0, v.lo == 0.0 && v.hi == 0.0);
}
bool same(Range a, Range b) {
  return a.lo == b.lo && a.hi == b.hi;
}
Range negated(Range v) {
  return same(v, kYes) ? kNo : same(v, kNo) ? kYes : kEither;
}
Range less(Range a, Range b) {
  return truth(a.hi < b.lo, a.lo >= b.hi);
}
Range lessOrEqual(Range a, Range b) {
  return truth(a.hi <= b.lo, a.lo > b.hi);
}
Range equal(Range a, Range b) {
  return truth(a.lo == b.hi && a.hi == b.lo, a.hi < b.lo || a.lo > b.hi);
}

class StateReaders {
 public:
  explicit StateReaders(const AmirModule& module)
      : m(module), insts(m.body.insts), blocks(m.body.blocks), control(m.body) {}

  int answer() {
    std::array<int, kSlots> least = readers(kNone32, {});
    for (const auto& [parameter, numbers] : switches()) {
      if (*std::ranges::max_element(least) == 1) break;
      if (numbers.size() > kMostNumbers) continue;
      std::array<int, kSlots> most;  // over its cases
      most.fill(1);
      double from = -std::numeric_limits<double>::infinity();
      auto helps = [&](double lo, double hi) {
        if (lo > hi) return true;
        const std::array<int, kSlots> here = readers(parameter, {lo, hi});
        bool any = false;
        for (uint32_t s = 0; s < kSlots; ++s) most[s] = std::max(most[s], here[s]), any = any || most[s] < least[s];
        return any;
      };
      bool useful = true;
      for (const double number : numbers) {
        useful = useful && helps(from, number - 1.0) && helps(number, number);
        from = number + 1.0;
      }
      if (useful && helps(from, std::numeric_limits<double>::infinity()))
        for (uint32_t s = 0; s < kSlots; ++s) least[s] = std::min(least[s], most[s]);
    }
    return *std::ranges::max_element(least);
  }

 private:
  static constexpr uint32_t kSlots =
      32;  // the variables are told apart up to here; the last place stands for all others
  static constexpr size_t kMostNumbers = 16;  // a switch with more settings is not looked at: each costs a walk or two
  // Two bits a slot: something reads it as it is; a charge that is made of it does.
  static constexpr uint64_t kNow = 0x5555555555555555, kCharge = ~kNow;
  static uint64_t now(uint64_t bits) { return (bits & kNow) | (bits & kCharge) >> 1; }
  static uint64_t charge(uint64_t bits) { return (bits & kNow) << 1 | (bits & kCharge); }

  AOp opOf(uint32_t i) const { return static_cast<AOp>(insts[i].op); }
  const ir::Inst& lastOf(uint32_t block) const { return insts[blocks[block].first + blocks[block].count - 1]; }

  // The integer parameters that a branch goes by, each with the numbers it is compared with. (Not one that a default can make NaN: that is
  // in none of the cases.)
  std::map<uint32_t, std::set<double>> switches() const {
    const std::vector<uint8_t> wild = KernelEmitter::wildIntegers(m, m.setup);
    std::map<uint32_t, std::set<double>> out;
    std::vector<uint32_t> of(insts.size(), kNone32);  // the parameter that a value is, or can be
    auto compared = [&](uint32_t v, double with) {
      if (of[v] != kNone32) out[of[v]].insert(std::floor(with)), out[of[v]].insert(std::ceil(with));
    };
    for (uint32_t i = 0; i < insts.size(); ++i) {
      const ir::Inst& in = insts[i];
      switch (opOf(i)) {
        case AOp::Param: of[i] = in.type == Type::Integer && !wild[i] ? in.a : kNone32; break;
        case AOp::IntToReal: of[i] = of[in.a]; break;
        case AOp::Phi: of[i] = in.a < i && of[in.a] != kNone32 ? of[in.a] : in.b < i ? of[in.b] : kNone32; break;
        case AOp::CmpLt:
        case AOp::CmpLe:
        case AOp::CmpGt:
        case AOp::CmpGe:
        case AOp::CmpEq:
        case AOp::CmpNe:
          for (const auto& [v, with] : {std::pair(in.a, in.b), std::pair(in.b, in.a)})
            if (const double number = constant(with).lo; std::isfinite(number)) compared(v, number);
          break;
        case AOp::LogAnd:
        case AOp::LogOr: compared(in.b, 0.0); [[fallthrough]];
        case AOp::LogNot:
        case AOp::CondBr: compared(in.a, 0.0); break;
        default: break;
      }
    }
    return out;
  }
  Range constant(uint32_t i) const {
    if (opOf(i) != AOp::Const || (insts[i].type != Type::Real && insts[i].type != Type::Integer)) return {};
    return {m.consts[insts[i].a], m.consts[insts[i].a]};
  }

  // ---- a case: what the values can be, and which ways are open, while a parameter is `in` a range -----------------------------------------
  bool open(uint32_t from, uint32_t to) const {  // (a loop's way back is open where the loop is)
    if (from == kNone32) return false;
    if (from >= to) return true;
    if (!runs[from]) return false;
    const ir::Inst& last = lastOf(from);
    if (static_cast<AOp>(last.op) != AOp::CondBr) return true;
    const Range is = isTrue(can[last.a]);
    return (last.b == to && !same(is, kNo)) || (last.c == to && !same(is, kYes));
  }
  Range rangeOf(uint32_t i, uint32_t block, uint32_t parameter, Range in_) const {
    const ir::Inst& in = insts[i];
    switch (opOf(i)) {
      case AOp::Const: return constant(i);
      case AOp::Param: return in.a == parameter ? in_ : Range{};
      case AOp::IntToReal: return can[in.a];
      case AOp::CmpLt: return less(can[in.a], can[in.b]);
      case AOp::CmpGt: return less(can[in.b], can[in.a]);
      case AOp::CmpLe: return lessOrEqual(can[in.a], can[in.b]);
      case AOp::CmpGe: return lessOrEqual(can[in.b], can[in.a]);
      case AOp::CmpEq: return equal(can[in.a], can[in.b]);
      case AOp::CmpNe: return negated(equal(can[in.a], can[in.b]));
      case AOp::LogNot: return negated(isTrue(can[in.a]));
      case AOp::LogAnd:
      case AOp::LogOr: {
        const Range a = isTrue(can[in.a]), b = isTrue(can[in.b]), wins = opOf(i) == AOp::LogAnd ? kNo : kYes;
        return same(a, wins) || same(b, wins) ? wins : same(a, b) && !same(a, kEither) ? a : kEither;
      }
      case AOp::Phi: {
        const std::array<uint32_t, 2> value{in.a, in.b};
        Range all{std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()};
        for (uint32_t k = 0; k < 2; ++k) {
          const uint32_t from = blocks[block].pred[k];
          if (!open(from, block)) continue;
          const Range one = from >= block ? Range{} : can[value[k]];
          if (std::isnan(one.lo)) return {};
          all = {std::min(all.lo, one.lo), std::max(all.hi, one.hi)};
        }
        return all;
      }
      default: return {};
    }
  }
  void assume(uint32_t parameter, Range in) {
    can.assign(insts.size(), {}), runs.assign(blocks.size(), 0);
    for (uint32_t k = 0; k < blocks.size(); ++k) {
      runs[k] = k == 0 || (blocks[k].pred[0] < k && open(blocks[k].pred[0], k)) ||
                (blocks[k].pred[1] < k && open(blocks[k].pred[1], k));
      if (!runs[k]) continue;
      for (uint32_t i = blocks[k].first; i < blocks[k].first + blocks[k].count; ++i)
        can[i] = rangeOf(i, k, parameter, in);
    }
  }

  // ---- what the state reaches there ---------------------------------------------------------------------------------------------
  // Per slot: 1 no output, 2 charges alone, 3 more.
  std::array<int, kSlots> readers(uint32_t parameter, Range in_) {
    assume(parameter, in_);
    std::vector<uint64_t> on(insts.size(), 0), memory(m.memory.size(), 0);
    uint32_t slot = 0;
    for (uint32_t k = 0; k < m.memory.size(); ++k)
      if (m.memory[k].retained && !written[k])
        memory[k] = uint64_t(1) << 2 * slot, slot = std::min(slot + 1, kSlots - 1);
    uint64_t all = 0;  // what the outputs read
    auto chosenBy = [&](uint32_t block) {
      uint64_t bits = 0;
      for (uint32_t from : control.of(block)) bits |= on[lastOf(from).a];
      return bits;
    };
    for (bool more = true; more;) {
      more = false;
      auto grow = [&](uint64_t& to, uint64_t bits) {
        if ((to | bits) != to) to |= bits, more = true;
      };
      for (uint32_t k = 0; k < blocks.size(); ++k) {
        if (!runs[k]) continue;
        const uint64_t decided = chosenBy(k);
        const bool loop =
            std::ranges::any_of(blocks[k].pred, [&](uint32_t from) { return from != kNone32 && from >= k; });
        for (uint32_t i = blocks[k].first; i < blocks[k].first + blocks[k].count; ++i) {
          const ir::Inst& in = insts[i];
          uint64_t bits = 0;
          if (opOf(i) != AOp::Phi) eachOperand(in, [&](uint32_t v) { bits |= on[v]; });
          switch (opOf(i)) {
            case AOp::Load:  // (an element that the array does not have leaves no numbers)
              if (!inside(in)) grow(all, now(bits | decided));
              bits |= memory[in.a];
              break;
            case AOp::Store:
              if (!inside(in)) grow(all, now(on[in.b] | decided));
              grow(memory[in.a], bits | decided);
              break;
            case AOp::CallN:  // (nor a question that the simulator has not answered)
              if (static_cast<Builtin>(in.a) == Builtin::Simparam && !numberWithDefault(m, in)) grow(all, now(decided));
              break;
            case AOp::Ddt:  // (one with an unknown of its own is an output, whoever reads its value)
              bits = charge(bits);
              grow(all, bits | charge(decided));
              break;
            case AOp::Phi: {  // its inputs, and what chose between them
              const std::array<uint32_t, 2> value{in.a, in.b};
              const bool choice = open(blocks[k].pred[0], k) && open(blocks[k].pred[1], k);
              for (uint32_t way = 0; way < 2; ++way) {
                const uint32_t from = blocks[k].pred[way];
                if (!open(from, k)) continue;
                bits |= on[value[way]];
                if (!choice) continue;
                bits |= chosenBy(from);
                if (static_cast<AOp>(lastOf(from).op) == AOp::CondBr) bits |= on[lastOf(from).a];
              }
              break;
            }
            case AOp::FlowProbe:
            case AOp::FlowProbeKeyed: bits |= all; break;
            case AOp::ContribFlow:
            case AOp::ContribPotential:
            case AOp::ContribKeyed:
            case AOp::ContribIndirect: grow(all, bits | now(decided)); break;
            case AOp::JacResist: grow(all, now(bits)); break;
            case AOp::JacReact: grow(all, charge(bits)); break;
            case AOp::SysTask:  // a $fatal leaves no numbers
              if (!onlyPrints(in)) grow(all, now(bits | decided));
              break;
            case AOp::CondBr:  // nor does a loop that does not end
              if (loop) grow(all, now(bits | decided));
              break;
            default: break;
          }
          grow(on[i], bits);
        }
      }
    }
    std::array<int, kSlots> out;
    for (uint32_t s = 0; s < kSlots; ++s) out[s] = all >> 2 * s & 1 ? 3 : all >> 2 * s & 2 ? 2 : 1;
    return out;
  }
  // Whether a load or a store meets a variable, or an element that its array has for sure.
  bool inside(const ir::Inst& in) const {
    if (in.b == kNone32) return true;
    const double at = constant(in.b).lo;
    return at >= 0.0 && at < m.memory[in.a].count;
  }

  const AmirModule& m;
  const std::vector<ir::Inst>& insts;
  const std::vector<ir::Block>& blocks;
  ControlDeps control;
  const std::vector<uint8_t> written = storedFirst(m);
  std::vector<Range> can;     // per value, in the case at hand
  std::vector<uint8_t> runs;  // per block: whether it can run there
};

}  // namespace

int remembers(const AmirModule& m, size_t states) {
  if (!states) return 0;
  return m.core.fault != kNone32 ? 3
                                 : StateReaders(m).answer();  // (after a fault in an event no evaluation gives numbers)
}

}  // namespace vams::be
