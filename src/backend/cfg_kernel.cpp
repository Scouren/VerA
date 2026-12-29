// Kernels compiled from the control-flow graph: every module the reference interpreter
// runs and that needs no run-time library, with the interpreter's meaning
// (AmirMachine::Impl::run, src/ir/amir_eval.cpp).
//
// The one generator of device-model kernels. It compiles the module as lowered: branch flows as unknowns
// (potential contributions, current probes), variables that keep their value from one
// point to the next (load/store), conditions, loops, pure built-ins of any arity (calln); a
// straight-line model is a graph of one block. It takes derivatives itself, in forward mode, the
// way the interpreter does: a value carries one
// tangent per unknown it can depend on. Which unknowns those are is a static dependence
// analysis (CfgDeps below), so tangents are sparse and the node form has its pattern.
//
// Two forms come out of one emitter (CfgFn):
//
//   point  <m>_eval_point: one evaluation as the interpreter does it, for the testbench
//          runner. Unknowns: the nets, then the branch flows. A ddt() is a backward-Euler
//          difference against the last accepted point (0 in a static solve); dense
//          residual and Jacobian "for this dt". The same operations in the same order as
//          the interpreter, for values and derivatives: the results are the same doubles.
//   nodes  <m>_eval_nodes, _resist, _batch: the node form of runtime/vams_model.h. Unknowns (nodes): the nets, the
//          branch flows, then one implicit unknown y_s per ddt state s, whose row is
//              d/dt(x_s) - y_s = 0       (RES[s] = -y_s, CHG[s] = x_s)
//          for a ddt() that is no charge of its nodes (CfgDeps::folded).
//          The batch kernel is the same emitter with one instance per SIMD lane (wfv.cpp).
//
// Branch flows. A branch whose flow is an unknown (lowering lists them in
// AmirModule::flows) puts that flow into the rows of its two nets and has an equation of
// its own: V(pos) - V(neg) - (what was contributed) for a potential source and a probe,
// I - (what was contributed) for a flow source.
//
// Flow probes. `I(a,b)` read on a branch that has flow contributions is the sum of all of
// them, wherever they stand in the body. Like the interpreter, the kernel runs the body
// again with the sums of the last pass until a pass reproduces them (at most 8 passes;
// status VAMS_STATUS_UNSETTLED otherwise). The interpreter starts from the sums of its
// previous evaluation, the kernel from zero; once a pass reproduces its input the two
// compute from the same numbers.
//
// State. What an instance keeps between calls is an array of doubles; a kernel reads the
// accepted copy (`prev`) and writes the next one (`next`); accepting a point copies next
// to prev. Cells: the memory variables (both forms), then for the point form the
// quantity under each ddt (the history of the backward-Euler difference) and one flag
// "a point was accepted since the reset".
//
// Exactness. Values: as the interpreter computes them (evalArith, evalBuiltin,
// builtinPartials, operation for operation). Derivatives: a zero tangent stays zero
// whatever the slope (the interpreter's rule; `scaled`), so an infinite or NaN slope
// never reaches a column the value does not depend on. No `contract` flag (no fused multiply-add) unless --fast-math.
//
// EXTEND(amir-op): a new op needs its dependence rule in CfgDeps::rule and its case in
// CfgFn::inst, both mirroring the interpreter.
#include <algorithm>
#include <ranges>
#include <cctype>
#include <functional>
#include <bit>
#include <cmath>
#include <map>
#include <memory>

#include "../ir/domain.h"
#include "vams/ir/observers.h"
#include <numeric>
#include <numbers>
#include <optional>
#include <unordered_map>

#include <cstddef>
#include <cstdio>
#include <cstdlib>

#include "../../runtime/vams_batch.h"
#include "../../runtime/vams_model.h"
#include "../../runtime/vams_sim.h"
#include "llvm_unit.h"
#include "reroll.h"
#include "../../runtime/vams_device.h"
#include "vams/ir/runtime_calls.h"
#include "vams_gm.h"

namespace vams {

namespace {

// A calln the kernels compute: pure, or from the point and the run-time library.
bool cfgCallN(Builtin b) {
  if (isPureMath(b)) return true;
  switch (b) {
    case Builtin::Vt:
    case Builtin::Temperature:
    case Builtin::Abstime:
    case Builtin::Realtime:
    case Builtin::Mfactor:
    case Builtin::Hflip:
    case Builtin::Vflip:
    case Builtin::Xposition:
    case Builtin::Yposition:
    case Builtin::Angle:
    case Builtin::AcStim:
    case Builtin::WhiteNoise:
    case Builtin::FlickerNoise:
    case Builtin::Analysis:
    case Builtin::Simparam:
    case Builtin::SimparamStr:
    case Builtin::ParamGiven:
    case Builtin::PortConnected:
    case Builtin::AnalogInitial:
    case Builtin::AnalogNodeAlias:  // what the flattener did not resolve: 0 (the interpreter's callN)
    case Builtin::AnalogPortAlias:
    case Builtin::NoiseTable:  // 0 in every large-signal analysis (analog3: a generator for AmirDevice::noise)
    case Builtin::NoiseTableLog: return true;
    default: return false;
  }
}
// ... and which of those need the run-time library.
bool callNNeedsEnv(Builtin b) {
  switch (b) {
    case Builtin::Mfactor:
    case Builtin::AcStim:
    case Builtin::WhiteNoise:
    case Builtin::FlickerNoise:
    case Builtin::Analysis:
    case Builtin::Simparam:
    case Builtin::SimparamStr:
    case Builtin::ParamGiven:
    case Builtin::PortConnected:
    case Builtin::KnownBits:  // an x or z bit read is an error of the run (LRM 7.3.2)
    case Builtin::AnalogInitial: return true;
    default: return false;
  }
}
// A callop the kernels compile: an operator or event of the run-time library, an
// initial/final step test, ddx along a known unknown, a function with an effect.
bool cfgCallOp(const AmirModule& m, const ir::Inst& in) {
  Builtin b = static_cast<Builtin>(in.a);
  if (b == Builtin::InitialStep || b == Builtin::FinalStep || b == Builtin::TableModel) return true;
  if (b == Builtin::Ddx) {  // argument 1: the index of the unknown, a constant
    uint32_t second = in.b == kNone32 ? kNone32 : m.body.insts[in.b].b;
    if (second == kNone32) return false;
    uint32_t v = m.body.insts[second].a;
    return v != kNone32 && static_cast<AOp>(m.body.insts[v].op) == AOp::Const;
  }
  if (info(b).cls == BuiltinClass::Impure) {
    RuntimeFn fn = runtimeFn(b);
    return b == Builtin::ScanItem || fn.fn || fn.strFn;
  }
  return runtimeOp(b).fn != nullptr;
}

}  // namespace

// The ops a value of Type::Long (a 64-bit integer, its bits in the double slot) may come
// from: the arithmetic, comparison, logic and bitwise ops (CfgFn::
// longArith), and what only moves the slot.
bool cfgLongOp(AOp op) {
  switch (op) {
    case AOp::Const:
    case AOp::Param:
    case AOp::ParamIn:
    case AOp::Select:
    case AOp::Phi:
    case AOp::Arg:
    case AOp::Load:
    case AOp::Neg:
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
    case AOp::Bitcast: return true;
    default: return false;
  }
}

std::string cfgKernelGap(const AmirModule& m, bool skipSysTasks, bool pointForm) {
  (void)pointForm;  // the point form and the node form compile the same modules
  for (const ir::Inst& inst : m.body.insts) {
    AOp op = static_cast<AOp>(inst.op);
    switch (op) {
      case AOp::SysTask:
        if (!skipSysTasks && !runtimeTask(static_cast<SysTask>(inst.a)).fn)
          return "system task `" + std::string(kSysTasks[inst.a].spelling) + "`";
        break;
      case AOp::CallOp:
        if (!cfgCallOp(m, inst)) return "`" + std::string(kBuiltins[inst.a].spelling) + "`";
        break;
      case AOp::CallN:
        if (!cfgCallN(static_cast<Builtin>(inst.a))) return "`" + std::string(kBuiltins[inst.a].spelling) + "`";
        break;
      case AOp::Shl:  // Type::Long (analog3; lang-analog.md "For the back end"): CfgFn::longArith
      case AOp::LShr:
      case AOp::AShr:
      case AOp::UDiv:
      case AOp::UMod:
      case AOp::Cvt:
      case AOp::Bitcast: break;
      default:
        if (inst.type == Type::Long && !cfgLongOp(op))
          return "a 64-bit integer value computed by `" + std::string(kAmirOps[inst.op].mnemonic) + "`";
        // Strings are compiled as (pointer, length) values where they come from a
        // constant or the run-time library and go to it, are chosen or compared.
        if (inst.type == Type::String && op != AOp::Const && op != AOp::Arg && op != AOp::Select && op != AOp::Phi &&
            op != AOp::Param && op != AOp::ParamIn && op != AOp::Load)
          return "a string value computed by `" + std::string(kAmirOps[inst.op].mnemonic) + "`";
        break;
    }
  }
  return {};
}

bool cfgNeedsEnv(const AmirModule& m, bool skipSysTasks) {
  if (amirDomainChecks(m)) return true;
  for (const ir::Inst& inst : m.body.insts) {
    switch (static_cast<AOp>(inst.op)) {
      case AOp::Param:  // a string parameter's text comes from vams_env.param_text
        if (inst.type == Type::String) return true;
        break;
      case AOp::SysTask:
        if (!skipSysTasks) return true;
        break;
      case AOp::CallOp:
        if (static_cast<Builtin>(inst.a) != Builtin::Ddx) return true;
        break;
      case AOp::CallN:
        if (callNNeedsEnv(static_cast<Builtin>(inst.a))) return true;
        break;
      default: break;
    }
  }
  return false;
}

static_assert(sizeof(vams_arg) == 40 && offsetof(vams_arg, reserved) == 4 && offsetof(vams_arg, real) == 8 &&
                  offsetof(vams_arg, integer) == 16 && offsetof(vams_arg, string) == 24,
              "argCells builds vams_arg templates as {i8, i8, i16, i32, double, i64, ptr, i64}");

namespace be {
size_t bodySize(const AmirModule& m) {
  return static_cast<size_t>(std::ranges::count_if(m.body.insts, [](const ir::Inst& in) {
    return !(in.flags & ir::kTangent) && static_cast<AOp>(in.op) != AOp::JacResist &&
           static_cast<AOp>(in.op) != AOp::JacReact;
  }));
}
namespace {

// A flattened body (below) this large is compiled without LLVM's optimisation passes (see unoptimised).
constexpr size_t kLargeBody = 16384;
// A module flattened from a hierarchy of hundreds of instances gets one copy of its computation
// in machine code, not three: eval_nodes_resist calls eval_nodes, and eval_nodes_batch takes its
// instances one after the other through eval_nodes (a batch of whole flattened circuits gains
// little from lanes, and LLVM's time is per instruction). It has a long body and many unknowns; a
// compact model as long has few, and all its kernels: that is what batches and a DC iteration are for.
// By length alone only a body of long runs is one (HiSIMHV: 66,000 instructions in blocks of 7; a
// flattened circuit: 100 and more), or one of more blocks than any compact model has (HiSIMHV: 8,200):
// thousands of instances with an `if` each.
constexpr size_t kFlatBody = 4096, kFlatUnknowns = 64, kHugeBody = 65536, kLongRuns = 32, kFlatBlocks = 16384;
}  // namespace
bool flattened(const AmirModule& m) {
  return m.body.blocks.size() > kFlatBlocks ||
         (m.body.insts.size() > kHugeBody && m.body.insts.size() > kLongRuns * m.body.blocks.size()) ||
         (m.body.insts.size() > kFlatBody && m.nets.size() + m.flows.size() > kFlatUnknowns);
}
namespace {
bool unwieldy(const AmirModule& m) {
  return m.body.insts.size() > kLargeBody && flattened(m);
}
// A compact model this long gets no second copy of its computation for the evaluations without charges
// at the default level: 2 % less work for one iterate of a DC solution costs a quarter of the compile time.
// Counted by bodySize.
constexpr size_t kLongModel = 1250;
// ... and one this long has more sums in its matrix than a batch has registers for (CfgFn::localOutputs): MEXTRAM (3,000)
// gains 10 % by them, HICUM (5,500) loses 10 to 30 %.
constexpr size_t kManySums = 4096;
constexpr uint32_t kSplitCache =
    64;  // cells from which on an OSDI instance's set-up cache is two blocks (SetupPlan::card)
constexpr uint64_t kStepLimit = 200'000'000;  // AmirMachine::stepLimit
constexpr double kBoltzmann = 1.380649e-23, kCharge = 1.602176634e-19;
using Set = std::vector<uint32_t>;  // sorted unknown indices

bool unite(Set& into, const Set& from) {
  if (from.empty()) return false;
  size_t before = into.size();
  Set merged;
  merged.reserve(into.size() + from.size());
  std::ranges::set_union(into, from, std::back_inserter(merged));
  if (merged.size() == before) return false;
  into = std::move(merged);
  return true;
}

// Collapsing (VerA's three kinds reduce to one here): a branch whose flow is an unknown and
// whose only potential contributions are the constant 0, contributed under conditions the
// card decides (parameters, temperature, given flags), is a short whenever the card makes
// it a potential source; its two nodes can then be merged and its flow is 0.
struct ControlDeps;
bool isZeroConstant(const AmirModule& m, uint32_t value) {
  const ir::Inst& v = m.body.insts[value];
  return static_cast<AOp>(v.op) == AOp::Const && v.type != Type::String && m.consts[v.a] == 0.0;
}

// A number variable that is no array.
bool plainLoad(const AmirModule& m, const ir::Inst& in) {
  return in.b == kNone32 && m.memory[in.a].count == 1 && m.memory[in.a].type != Type::String;
}

struct CardOnly {
  const AmirModule& m;
  std::vector<int8_t> memo;           // -1 unknown, 0 no, 1 yes
  std::shared_ptr<ControlDeps> on;    // made for the first phi
  bool atInitialStep;                 // of an evaluation in which initial_step is true
  std::shared_ptr<CardOnly> initial;  // that view, for settled()
  std::vector<uint32_t> storedOnce;   // per memory variable: the value of its only store, or kNone32
  bool freshState = false;            // at the initial step the variables hold their initial values (an OSDI instance)
  explicit CardOnly(const AmirModule& module, bool initialStep = false)
      : m(module), memo(module.body.insts.size(), -1), atInitialStep(initialStep) {}
  bool phi(uint32_t i, const ir::Inst& in);
  bool runs(uint32_t block);  // the card alone decides whether this block runs
  bool chooses(uint32_t i);   // the card alone decides between the inputs of this phi
  // A variable the card determines at the initial step and nothing assigns later (`@(initial_step)
  // mode = ...;`, how BSIM4 sets itself up): the phi behind the event block, whose value is
  // also what the evaluation leaves in the variable.
  bool settled(uint32_t i, const ir::Inst& in);
  bool isInitialStep(uint32_t v) const {
    const ir::Inst& in = m.body.insts[v];
    return static_cast<AOp>(in.op) == AOp::CallOp && static_cast<Builtin>(in.a) == Builtin::InitialStep &&
           in.b == kNone32;
  }
  bool operator()(uint32_t i) {
    if (i == kNone32 || i >= memo.size()) return false;
    if (memo[i] >= 0) return memo[i] != 0;
    memo[i] = 0;  // a cycle (through a phi) is not card-only
    const ir::Inst& in = m.body.insts[i];
    bool ok = false;
    switch (static_cast<AOp>(in.op)) {
      case AOp::Const:
      case AOp::Param: ok = true; break;
      case AOp::Phi: ok = phi(i, in); break;
      case AOp::SysQuery:
        ok = static_cast<Builtin>(in.a) == Builtin::Temperature || static_cast<Builtin>(in.a) == Builtin::Vt;
        break;
      case AOp::Neg:
      case AOp::IntToReal:
      case AOp::RealToInt:
      case AOp::LogNot:
      case AOp::BitNot: ok = (*this)(in.a); break;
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
      case AOp::BitXor: ok = (*this)(in.a) && (*this)(in.b); break;
      case AOp::Select: ok = (*this)(in.a) && (*this)(in.b) && (*this)(in.c); break;
      case AOp::Call: ok = (*this)(in.b) && (in.c == kNone32 || (*this)(in.c)); break;
      case AOp::Arg: ok = in.a == kNone32 || (*this)(in.a); break;
      case AOp::CallOp: ok = atInitialStep && isInitialStep(i); break;
      case AOp::Load: ok = atInitialStep && freshState && plainLoad(m, in); break;
      case AOp::CallN: {
        Builtin b = static_cast<Builtin>(in.a);
        if (!isPureMath(b) && b != Builtin::ParamGiven && b != Builtin::PortConnected && b != Builtin::Vt &&
            b != Builtin::Temperature)
          break;
        ok = true;
        for (uint32_t c = in.b; c != kNone32 && ok; c = m.body.insts[c].b) ok = (*this)(c);
        break;
      }
      default: break;
    }
    memo[i] = ok ? 1 : 0;
    return ok;
  }
};
// String variables that keep their value: each cell holds the bits of a pointer (to a
// constant of the model, a card's text, or a string of the run-time library's context,
// which lives until vams_ctx_reset), and its length is a cell of its own after the
// other state cells. stringCells: how many; stringCellOf: per memory variable, the index
// of its first length cell among them (kNone32 for a number variable).
uint32_t stringCellsOf(const AmirModule& m) {
  uint32_t n = 0;
  for (const AmirModule::MemoryVar& mv : m.memory)
    if (mv.type == Type::String) n += mv.count;
  return n;
}
std::vector<uint32_t> stringCellOf(const AmirModule& m) {
  std::vector<uint32_t> at;
  uint32_t n = 0;
  for (const AmirModule::MemoryVar& mv : m.memory) {
    at.push_back(mv.type == Type::String ? n : kNone32);
    if (mv.type == Type::String) n += mv.count;
  }
  return at;
}

// ---- which unknowns each value can depend on ---------------------------------------------------
// The operator of a call whose small-signal transfer is not its large-signal partial
// (vams_op_ac_gain, runtime/vams_sim.h), or VAMS_AC_NONE.
uint32_t acOpOf(Builtin b) {
  switch (b) {
    case Builtin::Idt:
    case Builtin::Idtmod: return VAMS_AC_IDTMOD;
    case Builtin::Absdelay: return VAMS_AC_ABSDELAY;
    case Builtin::LaplaceZp: return VAMS_AC_LAPLACE_ZP;
    case Builtin::LaplaceZd: return VAMS_AC_LAPLACE_ZD;
    case Builtin::LaplaceNp: return VAMS_AC_LAPLACE_NP;
    case Builtin::LaplaceNd: return VAMS_AC_LAPLACE_ND;
    case Builtin::ZiZp: return VAMS_AC_ZI_ZP;
    case Builtin::ZiZd: return VAMS_AC_ZI_ZD;
    case Builtin::ZiNp: return VAMS_AC_ZI_NP;
    case Builtin::ZiNd: return VAMS_AC_ZI_ND;
    default: return VAMS_AC_NONE;
  }
}

struct CfgDeps {
  bool nodes = false;  // node form: a ddt reads its implicit unknown
  // Small signal (point form, eval_small_signal): the tangent columns are the real parts of
  // d/d x[u] (column u) and of d/d stimulus (column unknowns), then their imaginary parts
  // (column W + u, W = unknowns + 1), as the interpreter's complex tangents (amir_eval.cpp).
  bool ss = false;
  uint32_t W = 0;
  // S and the partner column (real <-> imaginary part) of each of its columns: what a
  // complex gain can reach.
  Set spread(const Set& from) const {
    Set s = from;
    for (uint32_t c : from) s.push_back(c < W ? c + W : c - W);
    std::ranges::sort(s);
    s.erase(std::unique(s.begin(), s.end()), s.end());
    return s;
  }
  uint32_t nets = 0, flows = 0, implicit = 0, unknowns = 0;
  std::vector<uint32_t> implicitOf;  // per state slot: its implicit unknown (index among the implicit ones), or kNone32
  std::vector<Set> dep;              // per instruction
  std::vector<Set> memDep;           // per memory variable: what its stores can depend on
  std::vector<std::pair<uint32_t, uint32_t>> flowList, probes;  // (pos, neg) of each flow unknown / probed flow source
  std::map<std::pair<uint32_t, uint32_t>, uint32_t> flowAt,
      probeAt;                       // the first of flowList / probes on two nets, in either order
  std::vector<uint32_t> keyedProbe;  // per keyed branch (AmirModule::keyed): the probe that reads it, or kNone32
  std::vector<uint32_t> keyedFlow;   // per keyed branch: its flow unknown, or kNone32
  std::vector<Set> probeDep;         // per probe: what the contributions to the branch depend on
  // Per probe: every read of it comes after every contribution to its branch, so what this pass has added up
  // so far is the flow the interpreter settles on, and no second pass has to confirm it. (Reading back the
  // device's own currents for its operating-point variables is the usual case; it cost the model twice.)
  std::vector<uint8_t> late;
  bool settles() const { return std::ranges::find(late, 0) != late.end(); }
  void findLateProbes(const AmirModule& m) {
    late.assign(probes.size(), 1);
    std::vector<std::vector<uint32_t>> reads(probes.size()), adds(probes.size());
    bool reversed = false;
    for (uint32_t i = 0; i < m.body.insts.size(); ++i) {
      const ir::Inst& in = m.body.insts[i];
      switch (static_cast<AOp>(in.op)) {
        case AOp::FlowProbe:
          if (uint32_t k = probeOf(in.a, in.b, &reversed); k != kNone32) reads[k].push_back(i);
          break;
        case AOp::FlowProbeKeyed:
          if (uint32_t k = probeOfKey(in.a); k != kNone32) reads[k].push_back(i);
          break;
        case AOp::ContribFlow:
          if (uint32_t k = flowOf(in.a, in.b, &reversed) == kNone32 ? probeOf(in.a, in.b, &reversed) : kNone32;
              k != kNone32)
            adds[k].push_back(i);
          break;
        case AOp::ContribKeyed:
          if (uint32_t k = keyedFlow[in.a] == kNone32 && in.b != 0 ? probeOfKey(in.a) : kNone32; k != kNone32)
            adds[k].push_back(i);
          break;
        default: break;
      }
    }
    // Blocks are laid out so that only a loop's back edge goes backwards.
    for (uint32_t k = 0; k < probes.size(); ++k)
      if (!reads[k].empty() && !adds[k].empty() && adds[k].back() > reads[k].front()) late[k] = 0;
    for (uint32_t blk = 0; blk < m.body.blocks.size(); ++blk)
      for (uint32_t p : m.body.blocks[blk].pred) {
        if (p == kNone32 || p < blk) continue;
        const uint32_t from = m.body.blocks[blk].first, to = m.body.blocks[p].first + m.body.blocks[p].count;
        auto inside = [&](const std::vector<uint32_t>& list) {
          return std::ranges::any_of(list, [&](uint32_t i) { return i >= from && i < to; });
        };
        for (uint32_t k = 0; k < probes.size(); ++k)
          if (inside(reads[k]) && inside(adds[k])) late[k] = 0;
      }
  }
  std::vector<Set> branchDep;       // per flow unknown: what its branch equation's contributions depend on
  std::vector<Set> branchQ;         // ... and their charges (folded ddt values)
  std::vector<uint8_t> branchHasQ;  // a contribution to it carries a charge
  std::vector<uint8_t> direct;      // per flow unknown: none is needed (directBranches); empty: all are
  bool isDirect(uint32_t k) const { return k < direct.size() && direct[k]; }
  std::vector<Set> chargeDep;  // per implicit unknown: what the quantity under the ddt depends on
  // Auxiliary columns (node form only), after the unknowns: one per $limit call, noise
  // source call and ac_stim call. A value's tangent along such a column is its
  // derivative with respect to that call's result, so a row's tangent along it says how
  // the call enters the row: dRES/dlim for the limiting right-hand side, the transfer of a
  // noise or AC source. They never enter the Jacobian.
  enum class Aux : uint8_t {
    Limit,
    Noise,
    Ac,
    Dyn
  };  // Dyn: an absdelay, whose small-signal transfer depends on the frequency
  struct AuxCol {
    Aux kind;
    uint32_t inst, index;  // the call; its number among the calls of its kind
  };
  std::vector<AuxCol> aux;      // column unknowns + k
  std::vector<uint32_t> auxOf;  // per instruction: its aux column, or kNone32
  uint32_t numLimits = 0, numNoise = 0, numAc = 0, numDyn = 0;
  bool isAux(uint32_t u) const { return u >= unknowns; }
  // Linear ddt (node form): a ddt site whose every use is linear and ends in flow
  // contributions to branches without a flow unknown is no unknown: its quantity is a
  // charge of the nets it is contributed to (value = R + sum of k_s * ddt(x_s), each k_s
  // decided by the card). The other sites keep an implicit
  // unknown, also one whose contribution depends on the bias (`if (Vds > 0) I(d) <+ ddt_q; else
  // I(s) <+ ddt_q;`, EKV 2.6): the derivative is that of the operand, wherever it was contributed at
  // the last point.
  std::vector<uint8_t> folded;  // per state slot
  std::vector<uint8_t> lin;     // per instruction: carries folded ddt values linearly
  std::vector<Set> qdep;        // per instruction: what its charge depends on

  void classifyDdt(const AmirModule& m) {
    const auto& insts = m.body.insts;
    const uint32_t n = static_cast<uint32_t>(insts.size());
    folded.assign(m.numStates, 0);
    lin.assign(n, 0);
    qdep.assign(n, {});
    if (!nodes) return;
    std::vector<uint8_t> bad(m.numStates, 0);
    CardOnly cardOnly(m);
    std::vector<int8_t> decided(m.body.blocks.size(), -1);  // per block: the card alone decides whether it runs
    auto cardRuns = [&](uint32_t inst) {
      const auto blk = std::ranges::upper_bound(m.body.blocks, inst, {}, &ir::Block::first) - 1;
      int8_t& known = decided[static_cast<size_t>(blk - m.body.blocks.begin())];
      if (known < 0) known = cardOnly.runs(static_cast<uint32_t>(blk - m.body.blocks.begin())) ? 1 : 0;
      return known != 0;
    };
    for (bool changed = true; changed;) {
      changed = false;
      std::vector<uint8_t> carries(n, 0);
      std::vector<std::vector<uint32_t>> sites(n);
      std::fill(lin.begin(), lin.end(), 0);
      auto spoil = [&](uint32_t v) {  // value v is used where a charge cannot follow it
        if (v == kNone32 || v >= n) return;
        for (uint32_t s : sites[v])
          if (!bad[s]) bad[s] = 1, changed = true;
      };
      auto carry = [&](uint32_t i, std::initializer_list<uint32_t> from) {
        for (uint32_t v : from)
          if (v != kNone32 && v < n)
            for (uint32_t s : sites[v])
              if (!std::ranges::contains(sites[i], s)) sites[i].push_back(s);
        carries[i] = !sites[i].empty();
      };
      auto has = [&](uint32_t v) {
        return v != kNone32 && v < n && carries[v];
      };
      auto linear = [&](uint32_t v) {
        return !has(v) || lin[v];
      };
      for (uint32_t i = 0; i < n; ++i) {
        const ir::Inst& in = insts[i];
        const ir::OpInfo& oi = kAmirOps[in.op];
        AOp op = static_cast<AOp>(in.op);
        auto isValue = [](ir::Operand k) {
          return k == ir::Operand::V || k == ir::Operand::O;
        };
        std::vector<uint32_t> operands;
        if (isValue(oi.a)) operands.push_back(in.a);
        if (isValue(oi.b)) operands.push_back(in.b);
        if (isValue(oi.c)) operands.push_back(in.c);
        if (op == AOp::Ddt) {
          spoil(in.a);  // ddt of a ddt
          if (in.b < bad.size() && !bad[in.b]) sites[i] = {in.b}, carries[i] = 1, lin[i] = 1;
          continue;
        }
        bool any = false;
        for (uint32_t v : operands) any = any || has(v);
        if (!any) continue;
        bool ok = false;
        switch (op) {
          case AOp::Add:
          case AOp::Sub: ok = in.type == Type::Real && linear(in.a) && linear(in.b); break;
          case AOp::Neg: ok = in.type == Type::Real && linear(in.a); break;
          case AOp::Mul:
            ok = in.type == Type::Real && ((has(in.a) && lin[in.a] && !has(in.b) && cardOnly(in.b)) ||
                                           (has(in.b) && lin[in.b] && !has(in.a) && cardOnly(in.a)));
            break;
          case AOp::Div: ok = in.type == Type::Real && has(in.a) && lin[in.a] && !has(in.b) && cardOnly(in.b); break;
          case AOp::Select: ok = !has(in.a) && linear(in.b) && linear(in.c) && cardOnly(in.a); break;
          // A charge of the nets, or, where the branch's flow is an unknown, of its branch equation; not into a
          // branch whose flow a probe reads back from the contributions (it sees the current itself).
          case AOp::ContribFlow:
          case AOp::ContribPotential:
          case AOp::ContribIndirect: {
            bool reversed = false;
            ok = lin[in.c] && cardRuns(i) &&
                 (flowOf(in.a, in.b, &reversed) != kNone32 ||
                  (op == AOp::ContribFlow && probeOf(in.a, in.b, &reversed) == kNone32));
            if (!ok) spoil(in.c);
            continue;
          }
          case AOp::ContribKeyed:
            ok = lin[in.c] && cardRuns(i) && (keyedFlow[in.a] != kNone32 || (in.b != 0 && probeOfKey(in.a) == kNone32));
            if (!ok) spoil(in.c);
            continue;
          default: break;
        }
        if (ok) {
          carry(i, {in.a, in.b, in.c});
          lin[i] = 1;
        } else {
          for (uint32_t v : operands) spoil(v);
        }
      }
    }
    for (const ir::Inst& in : insts)
      if (static_cast<AOp>(in.op) == AOp::Ddt && in.b < folded.size()) folded[in.b] = 1;
    for (uint32_t s = 0; s < bad.size(); ++s)
      if (bad[s]) folded[s] = 0;
  }
  std::vector<uint8_t> carries_;  // per memory variable: a value written in this evaluation is read back
  const AuxCol& auxCol(uint32_t u) const { return aux[u - unknowns]; }

  // A part of `whole`'s module (splitObservers): the same unknowns, charges and columns, what depends on them
  // anew. `values`: only the columns of small-signal sources count.
  bool sourcesOnly = false;
  CfgDeps(const CfgDeps& whole, const ObserverSplit& split, const AmirModule& part, bool values) : CfgDeps(whole) {
    sourcesOnly = values;
    dep.assign(dep.size(), {});
    qdep.assign(qdep.size(), {});
    memDep.assign(part.memory.size(), {});
    std::vector<uint8_t> carries;
    for (uint32_t v = 0; v < part.memory.size(); ++v) carries.push_back(whole.carries_[split.order[v]]);
    carries_ = std::move(carries);
    for (std::vector<Set>* sets : {&probeDep, &branchDep, &branchQ, &chargeDep}) sets->assign(sets->size(), {});
    propagate(part);
  }

  // `values`: no value depends on an unknown (eval_noise, which has no Jacobian).
  CfgDeps(const AmirModule& m, bool nodeForm, bool smallSignal = false, bool values = false)
      : nodes(nodeForm), ss(smallSignal) {
    const auto& insts = m.body.insts;
    nets = static_cast<uint32_t>(m.nets.size());
    flows = static_cast<uint32_t>(m.flows.size());
    for (const AmirModule::FlowBranch& f : m.flows) {
      if (!f.port) flowAt.try_emplace(std::minmax(f.pos, f.neg), static_cast<uint32_t>(flowList.size()));
      flowList.emplace_back(f.pos, f.neg);
    }
    keyedProbe.assign(m.keyed.size(), kNone32);
    for (const AmirModule::KeyedBranch& kb : m.keyed) keyedFlow.push_back(kb.flow);
    for (const ir::Inst& in : insts)  // the probed branches, in the interpreter's order (AmirMachine's constructor)
      if (static_cast<AOp>(in.op) == AOp::FlowProbe) {
        if (probeAt.try_emplace(std::minmax(in.a, in.b), static_cast<uint32_t>(probes.size())).second)
          probes.emplace_back(in.a, in.b);
      } else if (static_cast<AOp>(in.op) == AOp::FlowProbeKeyed) {
        if (keyedProbe[in.a] == kNone32)
          keyedProbe[in.a] = static_cast<uint32_t>(probes.size()),
          probes.emplace_back(m.keyed[in.a].pos, m.keyed[in.a].neg);
      }
    implicitOf.assign(m.numStates, kNone32);
    classifyDdt(m);
    if (nodes)
      for (const ir::Inst& in : insts)
        if (static_cast<AOp>(in.op) == AOp::Ddt && in.b < implicitOf.size() && implicitOf[in.b] == kNone32 &&
            !folded[in.b])
          implicitOf[in.b] = implicit++;
    unknowns = nets + flows + implicit;
    W = unknowns + 1;
    auxOf.assign(insts.size(), kNone32);
    if (nodes)
      for (uint32_t i = 0; i < insts.size(); ++i) {
        const ir::Inst& in = insts[i];
        Builtin b = static_cast<Builtin>(in.a);
        AOp op = static_cast<AOp>(in.op);
        if (op == AOp::CallOp && b == Builtin::Limit)
          aux.push_back({Aux::Limit, i, numLimits++});
        else if (op == AOp::CallN && (b == Builtin::WhiteNoise || b == Builtin::FlickerNoise))
          aux.push_back({Aux::Noise, i, numNoise++});
        else if (op == AOp::CallN && b == Builtin::AcStim)
          aux.push_back({Aux::Ac, i, numAc++});
        else if (op == AOp::CallOp && b == Builtin::Absdelay)
          aux.push_back({Aux::Dyn, i, numDyn++});
        else
          continue;
        auxOf[i] = unknowns + static_cast<uint32_t>(aux.size() - 1);
      }
    dep.assign(insts.size(), {});
    memDep.assign(m.memory.size(), {});
    probeDep.assign(probes.size(), {});
    findLateProbes(m);
    branchDep.assign(flows, {});
    branchQ.assign(flows, {});
    branchHasQ.assign(flows, 0);
    chargeDep.assign(implicit, {});
    if (values) return;
    // A cell that is only read before the evaluation writes it (an output variable, the value of the last
    // accepted point) never gives a derivative back: no tangents are kept for it.
    carries_.assign(m.memory.size(), 0);
    std::vector<uint8_t> written(m.memory.size(), 0);
    const bool once = !m.body.blocks.empty() && m.body.blocks[0].pred[0] == kNone32;
    for (uint32_t i = 0; i < insts.size(); ++i) {
      const AOp op = static_cast<AOp>(insts[i].op);
      if (op == AOp::Store) written[insts[i].a] = 1;
      if (op == AOp::Load && (written[insts[i].a] || !once || i >= m.body.blocks[0].count)) carries_[insts[i].a] = 1;
    }
    propagate(m);
  }
  // A fixpoint: loops (phis whose input comes later), and memory variables and probes,
  // which carry what is stored or contributed anywhere in the body to every read.
  void propagate(const AmirModule& m) {
    for (bool changed = true; changed;) {
      changed = false;
      for (uint32_t i = 0; i < m.body.insts.size(); ++i) changed |= rule(m, i);
    }
  }

  // The interpreter's lookups (amir_eval.cpp): a port flow is no branch between nets, a keyed
  // probe is found by its key only.
  uint32_t flowOf(uint32_t pos, uint32_t neg, bool* reversed) const {
    return numberAt(flowAt, flowList, pos, neg, reversed);
  }
  uint32_t probeOf(uint32_t pos, uint32_t neg, bool* reversed) const {
    return numberAt(probeAt, probes, pos, neg, reversed);
  }
  uint32_t probeOfKey(uint32_t key) const { return keyedProbe[key]; }
  static uint32_t numberAt(const std::map<std::pair<uint32_t, uint32_t>, uint32_t>& at,
                           const std::vector<std::pair<uint32_t, uint32_t>>& list, uint32_t pos, uint32_t neg,
                           bool* reversed) {
    const auto found = at.find(std::minmax(pos, neg));
    if (found == at.end()) return kNone32;
    *reversed = list[found->second] != std::pair(pos, neg);
    return found->second;
  }

  // The flow unknown whose equation a contribution goes into, or kNone32.
  uint32_t branchOf(const ir::Inst& in) const {
    bool reversed = false;
    switch (static_cast<AOp>(in.op)) {
      case AOp::ContribFlow:
      case AOp::ContribPotential:
      case AOp::ContribIndirect: return flowOf(in.a, in.b, &reversed);
      case AOp::ContribKeyed: return keyedFlow[in.a];
      default: return kNone32;
    }
  }
  bool rule(const AmirModule& m, uint32_t i) {
    const ir::Inst& in = m.body.insts[i];
    bool linChanged = false;
    if (nodes && lin[i] && static_cast<AOp>(in.op) != AOp::Ddt)  // the charge of a linear combination: its terms'
      for (uint32_t v : {in.a, in.b, in.c})
        if (v != kNone32 && v < qdep.size() && v != i)
          linChanged |= unite(qdep[i], qdep[v]);  // Add, Sub, Neg, Mul, Div, Select: value operands
    if (uint32_t k = nodes ? branchOf(in) : kNone32; k != kNone32 && lin[in.c]) {
      branchHasQ[k] = 1;
      linChanged |= unite(branchQ[k], qdep[in.c]);
    }
    return ruleValue(m, i) || linChanged;
  }
  bool ruleValue(const AmirModule& m, uint32_t i) {
    const ir::Inst& in = m.body.insts[i];
    const bool real = in.type == Type::Real;
    Set& d = dep[i];
    auto from = [&](uint32_t v) {
      return v != kNone32 && v < dep.size() ? unite(d, dep[v]) : false;
    };
    switch (static_cast<AOp>(in.op)) {
      case AOp::Phi: {
        bool a = from(in.a), b = from(in.b);
        return a || b;
      }
      case AOp::Potential: {
        Set s;
        for (uint32_t n : {in.a, in.b})
          if (n != kNone32 && n < nets) s.push_back(n);
        std::ranges::sort(s);
        s.erase(std::unique(s.begin(), s.end()), s.end());
        return !sourcesOnly && unite(d, s);
      }
      case AOp::Ddt:
        if (sourcesOnly) return false;
        if (nodes && in.b < folded.size() && folded[in.b])
          return unite(qdep[i], dep[in.a]);  // reads as 0; its quantity is a charge
        if (nodes) {
          bool changed = false;
          uint32_t k = in.b < implicitOf.size() ? implicitOf[in.b] : kNone32;
          if (k != kNone32) {
            changed |= unite(d, Set{nets + flows + k});
            changed |= unite(chargeDep[k], dep[in.a]);
          }
          return changed;
        }
        if (ss) return unite(d, spread(dep[in.a]));  // j omega times the operand
        return from(in.a);
      case AOp::Neg:
      case AOp::IntToReal: return from(in.a);
      case AOp::Add:
      case AOp::Sub:
      case AOp::Mul:
      case AOp::Div:
      case AOp::Mod:
      case AOp::Pow:
        if (!real) return false;  // integer arithmetic carries no derivative
        {
          bool a = from(in.a), b = from(in.b);
          return a || b;
        }
      case AOp::Select: {
        bool b = from(in.b), c = from(in.c);
        return b || c;
      }
      case AOp::Call:
        if (!real) return false;
        {
          bool b = from(in.b), c = from(in.c);
          return b || c;
        }
      case AOp::CallN: {
        if (auxOf[i] != kNone32)
          return unite(d, Set{auxOf[i]});  // a small-signal source: 0, with a unit tangent along its column
        if (ss && static_cast<Builtin>(in.a) == Builtin::AcStim)
          return unite(d, Set{unknowns, W + unknowns});     // its phasor, in the stimulus column
        if (static_cast<Builtin>(in.a) == Builtin::AcStim)  // point form: mag cos(phase), along mag
          return in.b != kNone32 && m.body.insts[in.b].b != kNone32 ? from(m.body.insts[in.b].b) : false;
        if (!real || !isPureMath(static_cast<Builtin>(in.a))) return false;
        bool changed = false;
        for (uint32_t c = in.b; c != kNone32; c = m.body.insts[c].b) changed |= from(c);
        return changed;
      }
      case AOp::CallOp: {  // an operator: sum of partials times the arguments' tangents
        if (auxOf[i] != kNone32 &&
            aux[auxOf[i] - unknowns].kind == Aux::Limit) {  // $limit in the node form: the access, and its own column
          bool changed = unite(d, Set{auxOf[i]});
          if (in.b != kNone32) changed |= from(in.b);
          return changed;
        }
        if (auxOf[i] != kNone32) {  // absdelay: as any operator, and its own column
          bool changed = unite(d, Set{auxOf[i]});
          for (uint32_t c = in.b; c != kNone32; c = m.body.insts[c].b) changed |= from(c);
          return changed;
        }
        if (!runtimeOp(static_cast<Builtin>(in.a)).fn && static_cast<Builtin>(in.a) != Builtin::TableModel)
          return false;
        bool changed = false;
        if (ss && acOpOf(static_cast<Builtin>(in.a)) != VAMS_AC_NONE && in.b != kNone32)
          changed |= unite(d, spread(dep[in.b]));  // a complex gain on argument 0
        for (uint32_t c = in.b; c != kNone32; c = m.body.insts[c].b) changed |= from(c);
        return changed;
      }
      case AOp::Arg: return in.a == kNone32 ? false : from(in.a);
      case AOp::FlowUnknown: return !sourcesOnly && unite(d, Set{nets + in.a});
      case AOp::FlowProbe: {
        bool reversed = false;
        uint32_t k = probeOf(in.a, in.b, &reversed);
        return k == kNone32 ? false : unite(d, probeDep[k]);
      }
      case AOp::FlowProbeKeyed: {
        uint32_t k = probeOfKey(in.a);
        return k == kNone32 ? false : unite(d, probeDep[k]);
      }
      case AOp::ContribKeyed: {  // its branch equation if its flow is an unknown, else its nets and its own probe
        if (uint32_t k = keyedFlow[in.a]; k != kNone32) return unite(branchDep[k], dep[in.c]);
        if (in.b == 0) return false;
        uint32_t k = probeOfKey(in.a);
        return k == kNone32 ? false : unite(probeDep[k], dep[in.c]);
      }
      case AOp::ContribIndirect: {  // the equation of its branch's flow unknown
        bool reversed = false;
        uint32_t k = flowOf(in.a, in.b, &reversed);
        return k == kNone32 ? false : unite(branchDep[k], dep[in.c]);
      }
      case AOp::Load: return unite(d, memDep[in.a]);
      case AOp::Store: return carries_[in.a] && unite(memDep[in.a], dep[in.c]);
      case AOp::ContribFlow:
      case AOp::ContribPotential: {
        bool reversed = false, changed = false;
        if (uint32_t k = flowOf(in.a, in.b, &reversed); k != kNone32) return unite(branchDep[k], dep[in.c]);
        if (static_cast<AOp>(in.op) == AOp::ContribFlow)
          if (uint32_t k = probeOf(in.a, in.b, &reversed); k != kNone32) changed |= unite(probeDep[k], dep[in.c]);
        return changed;
      }
      // No derivative: constants, parameters, piecewise-constant results, effects.
      case AOp::Br:
      case AOp::CondBr:
      case AOp::Ret:
      case AOp::Const:
      case AOp::Param:
      case AOp::SysQuery:
      case AOp::LogNot:
      case AOp::BitNot:
      case AOp::RealToInt:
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
      case AOp::JacResist:
      case AOp::JacReact:
      case AOp::SysTask:
      case AOp::ParamIn:  // set-up code only (AmirModule::setup), never in a main body
      case AOp::ParamSet:
      case AOp::ParamCheck:
      case AOp::Shl:  // Type::Long: integers, no derivative
      case AOp::LShr:
      case AOp::AShr:
      case AOp::UDiv:
      case AOp::UMod:
      case AOp::Cvt:
      case AOp::Bitcast:
      case AOp::Same:
      case AOp::Count_:
      case AOp::None_: return false;
    }
    return false;
  }
};

// The cells of a call's argument chain, in source order.
std::vector<uint32_t> argCellsOf(const AmirModule& m, const ir::Inst& in) {
  std::vector<uint32_t> cells;
  for (uint32_t cell = in.b; cell != kNone32 && cell < m.body.insts.size(); cell = m.body.insts[cell].b)
    cells.push_back(cell);
  return cells;
}
// The text of an argument cell that is a string constant, or nullopt.
std::optional<std::string> constantText(const AmirModule& m, uint32_t cell) {
  const ir::Inst& a = m.body.insts[cell];
  if (a.a == kNone32) return std::nullopt;
  const ir::Inst& v = m.body.insts[a.a];
  if (static_cast<AOp>(v.op) != AOp::Const || v.type != Type::String) return std::nullopt;
  size_t k = static_cast<size_t>(m.consts[v.a]);
  return k < m.strings.size() ? std::optional<std::string>(m.strings[k]) : std::nullopt;
}
uint32_t limitKind(std::string_view f) {
  if (f == "pnjlim") return VAMS_LIM_PNJLIM;
  if (f == "fetlim") return VAMS_LIM_FETLIM;
  if (f == "vdslim" || f == "limvds") return VAMS_LIM_LIMVDS;  // LRM Table E.2 names it vdslim, SPICE limvds
  if (f == "limitlog") return VAMS_LIM_LIMITLOG;
  return VAMS_LIM_NONE;
}

// The branch a contribution reaches, as the rows of a source: a flow contribution to a
// branch without a flow unknown: (pos, neg); a contribution to a branch whose flow is
// unknown k: (nets + k, ground), its branch equation.
std::pair<uint32_t, uint32_t> sourceRows(const AmirModule& m, const CfgDeps& D, const ir::Inst& in) {
  bool reversed = false;
  switch (static_cast<AOp>(in.op)) {
    case AOp::ContribKeyed: {  // a keyed branch (LRM 3.12): its flow unknown's equation, or its nets
      const AmirModule::KeyedBranch& kb = m.keyed[in.a];
      if (D.isDirect(kb.flow)) return {m.flows[kb.flow].pos, m.flows[kb.flow].neg};
      if (kb.flow != kNone32) return {D.nets + kb.flow, kNone32};
      return {kb.pos, kb.neg};
    }
    case AOp::ContribIndirect:  // always the equation of the branch's flow unknown
      if (uint32_t k = D.flowOf(in.a, in.b, &reversed); k != kNone32) return {D.nets + k, kNone32};
      return {kNone32, kNone32};
    default: break;
  }
  if (uint32_t k = D.flowOf(in.a, in.b, &reversed); k != kNone32) {
    if (D.isDirect(k)) return {m.flows[k].pos, m.flows[k].neg};
    return {D.nets + k, kNone32};
  }
  return {in.a, in.b};
}
// A contribution of any kind (flow, potential, to a keyed branch, an indirect assignment).
bool isContribution(AOp op) {
  return op == AOp::ContribFlow || op == AOp::ContribPotential || op == AOp::ContribKeyed || op == AOp::ContribIndirect;
}
// The source of call `site` (of a kind) on rows (pos, neg), either orientation.
uint32_t findSource(const std::vector<NodeTable::Source>& list, uint32_t site, uint32_t pos, uint32_t neg,
                    bool* reversed) {
  for (uint32_t k = 0; k < list.size(); ++k) {
    if (list[k].site != site) continue;
    if (list[k].pos == pos && list[k].neg == neg) return *reversed = false, k;
    if (list[k].pos == neg && list[k].neg == pos) return *reversed = true, k;
  }
  return kNone32;
}

// The conditional branches a block is (transitively) control dependent on: B depends on
// branch A when B postdominates a successor of A but does not strictly postdominate A.
// Computed for one block at a time, by walking the postdominator tree.
struct ControlDeps {
  const ir::Body& body;
  ir::Dominators pdom;
  std::vector<std::vector<uint32_t>> direct;  // per block: the branches it depends on directly
  std::vector<std::vector<uint32_t>> memo;
  std::vector<uint8_t> done;
  explicit ControlDeps(const ir::Body& b) : body(b), pdom(b, true) {
    const uint32_t nb = static_cast<uint32_t>(b.blocks.size());
    direct.assign(nb, {});
    memo.assign(nb, {});
    done.assign(nb, 0);
    for (uint32_t s = 0; s < nb; ++s)
      for (uint32_t a : b.blocks[s].pred) {  // edge a -> s
        if (a == kNone32 || a >= nb) continue;
        uint32_t stop = pdom.idom[a];
        for (uint32_t v = s; v != kNone32 && v != stop && v < nb && pdom.reached(v); v = pdom.idom[v])
          if (!std::ranges::contains(direct[v], a)) direct[v].push_back(a);
      }
  }
  const std::vector<uint32_t>& of(uint32_t blk) {  // transitively
    if (done[blk]) return memo[blk];
    done[blk] = 1;
    std::vector<uint32_t> out, todo = direct[blk];
    while (!todo.empty()) {
      uint32_t a = todo.back();
      todo.pop_back();
      if (std::ranges::contains(out, a)) continue;
      out.push_back(a);
      for (uint32_t c : direct[a]) todo.push_back(c);
    }
    memo[blk] = std::move(out);
    return memo[blk];
  }
};

// A phi is the card's when its inputs are and every branch that decides between them.
bool CardOnly::runs(uint32_t block) {
  if (!on) on = std::make_shared<ControlDeps>(m.body);
  for (uint32_t a : on->of(block)) {
    const ir::Inst& br = m.body.insts[m.body.blocks[a].first + m.body.blocks[a].count - 1];
    if (static_cast<AOp>(br.op) == AOp::CondBr && !(*this)(br.a)) return false;
  }
  return true;
}

bool CardOnly::settled(uint32_t i, const ir::Inst& in) {
  const auto& insts = m.body.insts;
  if (atInitialStep || in.b >= insts.size() || static_cast<AOp>(insts[in.b].op) != AOp::Load ||
      insts[in.b].b != kNone32)
    return false;
  if (storedOnce.empty()) {
    storedOnce.assign(m.memory.size(), kNone32);
    std::vector<uint8_t> stores(m.memory.size(), 0);
    for (const ir::Inst& s : insts)
      if (static_cast<AOp>(s.op) == AOp::Store) storedOnce[s.a] = stores[s.a]++ == 0 && s.b == kNone32 ? s.c : kNone32;
  }
  if (storedOnce[insts[in.b].a] != i) return false;
  if (!on) on = std::make_shared<ControlDeps>(m.body);
  const auto blk = std::ranges::upper_bound(m.body.blocks, i, {}, &ir::Block::first) - 1;
  const uint32_t self = static_cast<uint32_t>(blk - m.body.blocks.begin());
  const std::vector<uint32_t> own = on->of(self);
  bool event = false;
  for (uint32_t p : blk->pred) {
    if (p == kNone32) return false;
    std::vector<uint32_t> deciding = on->of(p);
    deciding.push_back(p);
    for (uint32_t a : deciding) {
      if (std::ranges::contains(own, a)) continue;
      const ir::Inst& br = insts[m.body.blocks[a].first + m.body.blocks[a].count - 1];
      if (static_cast<AOp>(br.op) != AOp::CondBr) continue;
      if (!isInitialStep(br.a) || br.b == self) return false;
      event = true;
    }
  }
  if (!event) return false;
  if (!initial) initial = std::make_shared<CardOnly>(m, true), initial->on = on, initial->freshState = freshState;
  return (*initial)(in.a);
}

bool CardOnly::phi(uint32_t i, const ir::Inst& in) {
  return settled(i, in) || ((*this)(in.a) && (*this)(in.b) && chooses(i));
}
bool CardOnly::chooses(uint32_t i) {
  if (!on) on = std::make_shared<ControlDeps>(m.body);
  auto blk = std::ranges::upper_bound(m.body.blocks, i, {}, &ir::Block::first) - 1;
  const std::vector<uint32_t> own = on->of(static_cast<uint32_t>(blk - m.body.blocks.begin()));
  for (uint32_t p : blk->pred) {
    if (p == kNone32) return false;
    std::vector<uint32_t> deciding = on->of(p);
    deciding.push_back(p);  // its own terminator, if that branches
    for (uint32_t a : deciding) {
      if (std::ranges::contains(own, a)) continue;
      const ir::Inst& br = m.body.insts[m.body.blocks[a].first + m.body.blocks[a].count - 1];
      if (static_cast<AOp>(br.op) == AOp::CondBr && !(*this)(br.a)) return false;
    }
  }
  return true;
}

// The phis of variables that an `@(initial_step)` sets from the card for good (CardOnly::settled).
// `freshState`: whenever that event is true, no point has been accepted since the state was set to its initial values.
std::vector<uint8_t> settledPhis(const AmirModule& m, bool freshState) {
  std::vector<uint8_t> is(m.body.insts.size(), 0);
  CardOnly cardOnly(m);
  cardOnly.freshState = freshState;
  for (uint32_t i = 0; i < is.size(); ++i)
    if (const ir::Inst& in = m.body.insts[i]; in.op == ir::kOpPhi) is[i] = cardOnly.settled(i, in);
  return is;
}

// The module without the variables that only seem to keep a value: `if (flsh == 0) t = f(card); else t = g(V);`, or no
// else at all. The card decides whether an evaluation assigns the variable. If it does, nothing reads what the last one
// left; if not, that is the initial value for good. So the load is that constant. For an instance whose state starts
// afresh with every card (OSDI). Null: there is none.
std::unique_ptr<AmirModule> withoutIdleState(const AmirModule& m) {
  const auto& insts = m.body.insts;
  const uint32_t n = static_cast<uint32_t>(insts.size());
  struct Var {
    uint32_t loads = 0, stores = 0, store = kNone32;
  };
  std::vector<Var> vars(m.memory.size());
  bool any = false;
  for (uint32_t i = 0; i < n; ++i) {
    const AOp op = static_cast<AOp>(insts[i].op);
    if (op == AOp::Load) ++vars[insts[i].a].loads, any = true;
    if (op == AOp::Store) ++vars[insts[i].a].stores, vars[insts[i].a].store = i;
  }
  if (!any) return nullptr;
  auto isValue = [](ir::Operand k) {
    return k == ir::Operand::V || k == ir::Operand::O;
  };
  std::vector<uint32_t> first(n + 1, 0), users;  // the users of value v: users[first[v] .. first[v + 1])
  auto operands = [&](const ir::Inst& in, auto&& each) {
    const ir::OpInfo& oi = kAmirOps[in.op];
    if (isValue(oi.a) && in.a < n) each(in.a);
    if (isValue(oi.b) && in.b < n) each(in.b);
    if (isValue(oi.c) && in.c < n) each(in.c);
  };
  for (const ir::Inst& in : insts) operands(in, [&](uint32_t v) { ++first[v + 1]; });
  std::partial_sum(first.begin(), first.end(), first.begin());
  users.resize(first[n]);
  std::vector<uint32_t> at(first.begin(), first.end() - 1);
  for (uint32_t i = 0; i < n; ++i) operands(insts[i], [&](uint32_t v) { users[at[v]++] = i; });
  CardOnly cardOnly(m);
  std::vector<uint32_t> seen(n, kNone32), idle;
  const uint32_t last = m.body.blocks.back().first;
  for (uint32_t i = 0; i < n; ++i) {
    const ir::Inst& in = insts[i];
    if (static_cast<AOp>(in.op) != AOp::Load || in.b != kNone32) continue;
    const AmirModule::MemoryVar& mv = m.memory[in.a];
    const Var& var = vars[in.a];
    if (mv.count != 1 || mv.type == Type::String || var.loads != 1 || var.stores > 1 ||
        (var.stores == 1 && (var.store < last || insts[var.store].b != kNone32)))
      continue;
    const uint32_t left = var.stores ? insts[var.store].c : i;  // what an evaluation leaves in it
    // Everything between the load and `left` chooses by the card, and nothing else looks at it.
    std::vector<uint32_t> work{i};
    seen[i] = i;
    bool ok = true;
    while (!work.empty() && ok) {
      const uint32_t v = work.back();
      work.pop_back();
      if (v == left) continue;
      for (uint32_t k = first[v]; k < first[v + 1] && ok; ++k) {
        const uint32_t u = users[k];
        const ir::Inst& user = insts[u];
        ok = (user.op == ir::kOpPhi && user.a < u && user.b < u && cardOnly.chooses(u)) ||
             (static_cast<AOp>(user.op) == AOp::Select && user.a != v && cardOnly(user.a));
        if (ok && seen[u] != i) seen[u] = i, work.push_back(u);
      }
    }
    if (ok) idle.push_back(i);
  }
  if (idle.empty()) return nullptr;
  auto out = std::make_unique<AmirModule>(m);
  for (uint32_t i : idle) {
    ir::Inst& in = out->body.insts[i];
    const std::vector<double>& init = m.memory[in.a].init;
    in = ir::Inst{static_cast<uint8_t>(AOp::Const),          in.type, 0,
                  static_cast<uint32_t>(out->consts.size()), kNone32, kNone32};
    out->consts.push_back(init.empty() ? 0.0 : init[0]);
  }
  return out;
}

// Per memory variable: every evaluation stores it whole before it loads it (what a loop computes in): it carries nothing
// from one evaluation to the next.
std::vector<uint8_t> storedFirst(const AmirModule& m) {
  std::vector<std::vector<uint32_t>> stores(m.memory.size());
  std::vector<uint8_t> is(m.memory.size(), 0);
  auto each = [&](auto&& f) {
    for (uint32_t k = 0; k < m.body.blocks.size(); ++k)
      for (uint32_t i = m.body.blocks[k].first; i < m.body.blocks[k].first + m.body.blocks[k].count; ++i)
        f(m.body.insts[i], i, k);
  };
  each([&](const ir::Inst& in, uint32_t, uint32_t k) {
    if (static_cast<AOp>(in.op) == AOp::Store && in.b == kNone32 && m.memory[in.a].count == 1 &&
        !std::ranges::contains(stores[in.a], k))
      stores[in.a].push_back(k), is[in.a] = 1;
  });
  const ir::Dominators dom(m.body, false);
  std::vector<uint32_t> block(m.memory.size(), kNone32);  // the block at hand has stored it already
  each([&](const ir::Inst& in, uint32_t, uint32_t k) {
    if (static_cast<AOp>(in.op) == AOp::Store && in.b == kNone32) block[in.a] = k;
    if (static_cast<AOp>(in.op) != AOp::Load || !is[in.a] || block[in.a] == k) return;
    is[in.a] = std::ranges::any_of(stores[in.a], [&](uint32_t b) { return b != k && dom.dominates(b, k); });
  });
  return is;
}

// The branches of an OSDI device that need no unknown for their flow: the card alone makes each a short of
// constant 0 V, whose nodes the simulator makes one, or a source of flow, which goes into the equations of its
// nodes; nothing reads the flow. Only where the nodes the shorts can join have one node at most that the
// simulator cannot merge with another (a terminal, ground): a short between two of those is a current to solve
// for (vams_osdi.c). The unknown keeps its number, without an equation, and is always collapsed into ground.
std::vector<uint8_t> directBranches(const AmirModule& m, const CfgDeps& D, uint32_t terminals) {
  std::vector<uint8_t> ok(D.flows, 0), shorts(D.flows, 0);
  for (uint32_t k = 0; k < D.flows; ++k)
    ok[k] = !m.flows[k].port && !m.flows[k].probeOnly && m.flows[k].pos != m.flows[k].neg;
  if (std::ranges::find(ok, 1) == ok.end()) return {};
  CardOnly cardOnly(m);
  ControlDeps on(m.body);
  for (uint32_t blk = 0; blk < m.body.blocks.size(); ++blk)
    for (uint32_t i = m.body.blocks[blk].first; i < m.body.blocks[blk].first + m.body.blocks[blk].count; ++i) {
      const ir::Inst& in = m.body.insts[i];
      const AOp op = static_cast<AOp>(in.op);
      if (op == AOp::FlowUnknown) ok[in.a] = 0;
      if (op == AOp::CallOp && static_cast<Builtin>(in.a) == Builtin::Ddx) {  // a derivative along it
        const uint32_t cell = m.body.insts[in.b].b, at = cell == kNone32 ? kNone32 : m.body.insts[cell].a;
        const double u =
            at != kNone32 && static_cast<AOp>(m.body.insts[at].op) == AOp::Const ? m.consts[m.body.insts[at].a] : -1.0;
        if (u >= D.nets && u < D.nets + D.flows) ok[static_cast<uint32_t>(u) - D.nets] = 0;
      }
      const uint32_t k = D.branchOf(in);
      if (k == kNone32) continue;
      const bool potential = op == AOp::ContribPotential || (op == AOp::ContribKeyed && in.b == 0);
      if (op == AOp::ContribIndirect || (potential && !isZeroConstant(m, in.c))) ok[k] = 0;
      shorts[k] |= potential && isZeroConstant(m, in.c);
      for (uint32_t a : on.of(blk)) {
        const ir::Inst& br = m.body.insts[m.body.blocks[a].first + m.body.blocks[a].count - 1];
        if (static_cast<AOp>(br.op) == AOp::CondBr && !cardOnly(br.a)) ok[k] = 0;
      }
    }
  std::vector<uint32_t> group(size_t(D.nets) + 1);  // what the shorts can join; the last: ground
  std::iota(group.begin(), group.end(), 0u);
  auto root = [&](uint32_t n) {
    for (n = std::min(n, D.nets); group[n] != n;) n = group[n] = group[group[n]];
    return n;
  };
  for (uint32_t k = 0; k < D.flows; ++k)
    if (shorts[k]) group[root(m.flows[k].pos)] = root(m.flows[k].neg);
  std::vector<uint32_t> fixed(group.size(), 0);
  for (uint32_t n = 0; n <= D.nets; ++n)
    if (n < terminals || n == D.nets) ++fixed[root(n)];
  for (uint32_t k = 0; k < D.flows; ++k) ok[k] = ok[k] && shorts[k] && fixed[root(m.flows[k].pos)] <= 1;
  return ok;
}

// The node table of the CFG node form: nets, flows, implicit unknowns; the pattern.
NodeTable cfgNodeTable(const AmirModule& m, const CfgDeps& D, const StringInterner& strings) {
  NodeTable t;
  t.nets = D.nets;
  t.flows = D.flows;
  t.implicit = D.implicit;
  t.state = m.memoryCells() + stringCellsOf(m);  // the numbers' and strings' cells, then the strings' lengths
  t.oneByOne = true;
  t.flowBranches = m.flows;
  const uint32_t N = t.size();
  auto netName = [&](uint32_t n) {
    return n == kNone32 ? std::string() : std::string(strings.str(m.nets[n]));
  };
  for (uint32_t i = 0; i < D.nets; ++i) t.names.push_back(netName(i));
  for (const AmirModule::FlowBranch& f : m.flows)
    t.names.push_back(f.port             ? "I(<" + netName(f.pos) + ">)"
                      : f.neg == kNone32 ? "I(" + netName(f.pos) + ")"
                                         : "I(" + netName(f.pos) + "," + netName(f.neg) + ")");
  for (uint32_t s = 0; s < D.implicit; ++s) t.names.push_back("ddt" + std::to_string(s));
  t.implicitNode.assign(D.implicit, 0);
  for (uint32_t i = 0; i < m.body.insts.size(); ++i)
    if (const ir::Inst& in = m.body.insts[i];
        static_cast<AOp>(in.op) == AOp::Ddt && in.b < D.implicitOf.size() && D.implicitOf[in.b] != kNone32)
      t.implicitNode[D.implicitOf[in.b]] = m.body.origin[i];
  t.resist.assign(N, 0);
  t.react.assign(N, 0);
  // (row, col) -> entry, found by hash and sorted at the end.
  std::vector<NodeEntry> entries;
  std::unordered_map<uint64_t, uint32_t> entryAt;
  auto entry = [&](uint32_t row, uint32_t col) -> NodeEntry& {
    auto [it, fresh] = entryAt.try_emplace(uint64_t(row) << 32 | col, static_cast<uint32_t>(entries.size()));
    if (fresh) entries.push_back(NodeEntry{row, col, false, false, BindingTime::Const, BindingTime::Const});
    return entries[it->second];
  };
  auto resist = [&](uint32_t row, uint32_t col, BindingTime time) {
    NodeEntry& e = entry(row, col);
    e.resist = true;
    e.resistTime = std::max(e.resistTime, time);
  };
  for (uint32_t i = 0; i < m.body.insts.size(); ++i) {
    const ir::Inst& in = m.body.insts[i];
    AOp op = static_cast<AOp>(in.op);
    uint32_t pos = in.a, neg = in.b;
    if (op == AOp::ContribKeyed) {  // a keyed flow contribution without a flow unknown: its nets
      const AmirModule::KeyedBranch& kb = m.keyed[in.a];
      if (kb.flow != kNone32 || in.b == 0) continue;
      pos = kb.pos, neg = kb.neg;
    } else {
      if (op != AOp::ContribFlow && op != AOp::ContribPotential) continue;
      bool reversed = false;
      if (D.flowOf(in.a, in.b, &reversed) != kNone32) continue;  // the branch equation, below
      if (op != AOp::ContribFlow) continue;
    }
    for (uint32_t node : {pos, neg}) {
      if (node == kNone32 || node >= D.nets) continue;
      t.resist[node] = 1;
      for (uint32_t u : D.dep[in.c])
        if (!D.isAux(u)) resist(node, u, BindingTime::Bias);
      if (!D.lin[in.c]) continue;
      t.react[node] = 1;  // a folded ddt: a charge of the node
      for (uint32_t u : D.qdep[in.c])
        if (!D.isAux(u)) {
          NodeEntry& e = entry(node, u);
          e.react = true;
          e.reactTime = BindingTime::Bias;
        }
    }
  }
  for (uint32_t k = 0; k < D.flows; ++k) {
    const AmirModule::FlowBranch& f = m.flows[k];
    const uint32_t row = D.nets + k;
    if (f.port) continue;  // below, once the node rows are complete
    if (D.isDirect(k)) {   // its contributions are the nodes'
      for (uint32_t node : {f.pos, f.neg}) {
        if (node == kNone32 || node >= D.nets) continue;
        t.resist[node] = 1;
        for (uint32_t u : D.branchDep[k])
          if (!D.isAux(u)) resist(node, u, BindingTime::Bias);
        if (!D.branchHasQ[k]) continue;
        t.react[node] = 1;
        for (uint32_t u : D.branchQ[k])
          if (!D.isAux(u)) {
            NodeEntry& e = entry(node, u);
            e.react = true;
            e.reactTime = BindingTime::Bias;
          }
      }
      continue;
    }
    t.resist[row] = 1;
    for (uint32_t node : {f.pos, f.neg})
      if (node != kNone32 && node < D.nets) {
        t.resist[node] = 1;
        resist(node, row, BindingTime::Const);  // the flow leaves pos and enters neg
        resist(row, node, BindingTime::Bias);   // V(pos) - V(neg) in a potential equation (which one holds can change)
      }
    resist(row, row, BindingTime::Bias);  // the flow in a flow equation
    for (uint32_t u : D.branchDep[k])
      if (!D.isAux(u)) resist(row, u, BindingTime::Bias);
    if (!D.branchHasQ[k]) continue;
    t.react[row] = 1;  // folded ddt values in its contributions
    for (uint32_t u : D.branchQ[k])
      if (!D.isAux(u)) {
        NodeEntry& e = entry(row, u);
        e.react = true;
        e.reactTime = BindingTime::Bias;
      }
  }
  for (uint32_t s = 0; s < D.implicit; ++s) {
    const uint32_t row = D.nets + D.flows + s;
    t.resist[row] = t.react[row] = 1;
    resist(row, row, BindingTime::Const);  // -y_s
    for (uint32_t u : D.chargeDep[s]) {
      if (D.isAux(u)) continue;
      NodeEntry& e = entry(row, u);
      e.react = true;
      e.reactTime = BindingTime::Bias;
    }
  }
  // Port branches (LRM 5.4.3): row nets + k is flow - (what the module sends out of p),
  // resistive and reactive: the flow's own column, and minus every entry of p's row.
  std::vector<NodeEntry> nodeRows;
  for (uint32_t k = 0; k < D.flows; ++k) {
    const AmirModule::FlowBranch& f = m.flows[k];
    if (!f.port || f.pos >= D.nets) continue;
    if (nodeRows.empty())
      nodeRows = entries,
      std::ranges::sort(nodeRows, {}, &NodeEntry::row);  // (this loop adds to the rows of port flows only)
    const uint32_t row = D.nets + k;
    t.resist[row] = 1;
    t.react[row] = t.react[f.pos];
    resist(row, row, BindingTime::Const);
    for (const NodeEntry& e : std::ranges::equal_range(nodeRows, f.pos, {}, &NodeEntry::row)) {
      if (e.resist) resist(row, e.col, e.resistTime);
      if (e.react) {
        NodeEntry& r = entry(row, e.col);
        r.react = true;
        r.reactTime = std::max(r.reactTime, e.reactTime);
      }
    }
  }
  std::ranges::sort(
      entries, [](const NodeEntry& a, const NodeEntry& b) { return a.row != b.row ? a.row < b.row : a.col < b.col; });
  t.entries = std::move(entries);
  t.dynSites = D.numDyn;
  std::vector<std::vector<uint32_t>> dynRows(D.numDyn);  // per absdelay: the rows its value reaches
  if (D.numDyn != 0)
    for (const ir::Inst& in : m.body.insts) {
      if (!isContribution(static_cast<AOp>(in.op))) continue;
      auto [pos, neg] = sourceRows(m, D, in);
      for (uint32_t u : D.dep[in.c])
        if (D.isAux(u) && D.auxCol(u).kind == CfgDeps::Aux::Dyn)
          for (uint32_t row : {pos, neg})
            if (row != kNone32) dynRows[D.auxCol(u).index].push_back(row);
    }
  // The contract's tables: $limit sites, noise and AC sources, collapsible branches,
  // the frequency-dependent terms of absdelay.
  for (const CfgDeps::AuxCol& a : D.aux) {
    const ir::Inst& call = m.body.insts[a.inst];
    std::vector<uint32_t> cells = argCellsOf(m, call);
    if (a.kind == CfgDeps::Aux::Dyn) {  // rows the delayed value reaches x columns its operand depends on
      std::vector<uint32_t>& rows = dynRows[a.index];
      std::ranges::sort(rows);
      rows.erase(std::ranges::unique(rows).begin(), rows.end());
      uint32_t operand = cells.empty() ? kNone32 : cells[0];
      for (uint32_t r : rows)
        for (uint32_t u : operand == kNone32 ? Set{} : D.dep[operand])
          if (!D.isAux(u)) t.dyn.push_back({r, u, a.index});
      continue;
    }
    if (a.kind != CfgDeps::Aux::Limit) continue;
    NodeTable::Limit l;
    if (cells.size() > 1)
      if (auto f = constantText(m, cells[1])) l.function = *f, l.kind = limitKind(*f);
    l.nargs = cells.size() > 2 ? static_cast<uint32_t>(cells.size() - 2) : 0;
    t.limits.push_back(std::move(l));
  }
  for (uint32_t i = 0; i < m.body.insts.size(); ++i) {
    const ir::Inst& in = m.body.insts[i];
    AOp op = static_cast<AOp>(in.op);
    if (!isContribution(op)) continue;
    auto [pos, neg] = sourceRows(m, D, in);
    for (uint32_t u : D.dep[in.c]) {
      if (!D.isAux(u) || D.auxCol(u).kind == CfgDeps::Aux::Limit || D.auxCol(u).kind == CfgDeps::Aux::Dyn) continue;
      const CfgDeps::AuxCol& a = D.auxCol(u);
      auto& list = a.kind == CfgDeps::Aux::Noise ? t.noise : t.ac;
      bool reversed = false;
      const uint32_t known = findSource(list, a.index, pos, neg, &reversed);
      if (a.kind == CfgDeps::Aux::Noise)
        t.noiseTerms.push_back(
            {i, a.inst, known != kNone32 ? known : static_cast<uint32_t>(list.size()),
             (known != kNone32 && reversed) !=
                 (pos != kNone32 && pos >= D.nets)});  // (an equation is the branch's quantity minus its contributions)
      if (known != kNone32) continue;
      const ir::Inst& call = m.body.insts[a.inst];
      std::vector<uint32_t> cells = argCellsOf(m, call);
      NodeTable::Source src;
      src.pos = pos;
      src.neg = neg;
      src.site = a.index;
      if (a.kind == CfgDeps::Aux::Noise) {
        Builtin b = static_cast<Builtin>(call.a);
        src.kind = b == Builtin::FlickerNoise ? VAMS_NOISE_FLICKER : VAMS_NOISE_WHITE;
        size_t label = b == Builtin::FlickerNoise ? 2 : 1;
        std::optional<std::string> text = cells.size() > label ? constantText(m, cells[label]) : std::nullopt;
        src.name = text ? *text : "noise" + std::to_string(a.index);
      } else {
        std::optional<std::string> text = cells.empty() ? std::nullopt : constantText(m, cells[0]);
        src.name = text ? *text : "ac";
      }
      list.push_back(std::move(src));
    }
  }
  {
    CardOnly cardOnly(m);
    std::vector<uint32_t> blockOf(m.body.insts.size(), 0);
    for (uint32_t k = 0; k < m.body.blocks.size(); ++k)
      for (uint32_t i = m.body.blocks[k].first; i < m.body.blocks[k].first + m.body.blocks[k].count; ++i)
        blockOf[i] = k;
    auto cardControlled = [&](uint32_t inst) {
      return cardOnly.runs(blockOf[inst]);
    };
    // One can be a short under some card: the card alone decides what is contributed, and one
    // of the contributions is the constant 0 V. Which ones ran the kernel says (flow_mode 4).
    std::vector<uint8_t> fixed(D.flows), zeroVolts(D.flows, 0);
    for (uint32_t k = 0; k < D.flows; ++k) fixed[k] = !m.flows[k].probeOnly && m.flows[k].pos != m.flows[k].neg;
    for (uint32_t i = 0; i < m.body.insts.size(); ++i) {
      const ir::Inst& in = m.body.insts[i];
      const AOp op = static_cast<AOp>(in.op);
      const uint32_t k = D.branchOf(in);
      if (k == kNone32 || !fixed[k]) continue;
      if (op == AOp::ContribIndirect || !cardControlled(i)) fixed[k] = 0;  // (an indirect assignment is no plain short)
      if (op == AOp::ContribPotential || (op == AOp::ContribKeyed && in.b == 0))
        zeroVolts[k] |= isZeroConstant(m, in.c);
    }
    for (uint32_t k = 0; k < D.flows; ++k) {
      const AmirModule::FlowBranch& f = m.flows[k];
      if (!fixed[k] || !zeroVolts[k]) continue;
      NodeTable::Collapsible c;
      c.flow = D.nets + k;
      c.direct = D.isDirect(k);
      if (f.pos == kNone32 || f.neg == kNone32)
        c.node = f.pos == kNone32 ? f.neg : f.pos, c.into = kNone32;
      else
        c.node = std::max(f.pos, f.neg), c.into = std::min(f.pos, f.neg);
      t.collapsible.push_back(c);
    }
  }
  for (const NodeEntry& e : t.entries) {
    t.resistEntries += e.resist;
    t.reactEntries += e.react;
    t.constResist = t.constResist && !(e.resist && e.resistTime == BindingTime::Bias);
    t.constReact = t.constReact && !(e.react && e.reactTime == BindingTime::Bias);
  }
  return t;
}

// SmallSignal: the point form's evaluation as a small-signal one (eval_small_signal): the
// Jacobian has 2 (U + 1) columns (CfgDeps::ss), the `dt` parameter is omega (2 pi f) and the
// `flags` parameter the mode (1: the admittance at omega; 2: its static part only).
enum class Variant : uint8_t { Point, Nodes, NodesResist, Setup, SmallSignal, Cache, Warm };

// What the card and the temperature determine of a module's body: `<m>_setup` computes it once per
// instance and the node kernels read it from `cache`. An
// instruction is set-up time when all it reads is and it does nothing but compute; a phi, when the branch
// that decides between its inputs is too (it becomes a select). Everything set-up time is computed whether
// or not its block would have run: it has no effect, and what the block guards is still guarded.
struct SetupPlan {
  std::vector<uint8_t> is;  // per instruction
  std::vector<uint32_t>
      slot;  // where the kernels find it in the cache; kNone32: they do not read it, or compute it (a constant, a parameter)
  std::vector<uint32_t> decides;  // per phi that `is`: the condition, and which input it chooses when true
  std::vector<uint8_t> whenTrue;
  std::vector<uint8_t> needed;  // what the set-up kernel computes
  std::vector<uint8_t> read;    // what the kernels read, of the set-up or not
  std::vector<uint8_t>
      likely;  // per branch: where the default card goes: 1 the true side, 2 the false one, 0 not known
  // A value that is only tested against 0 is one bit (most of a compact model's: the conditions of its
  // switches): `bits` of them in the first `words` cells, then the numbers, those that every evaluation reads first.
  // An instance's cache is what an evaluation in a large circuit waits for.
  std::vector<uint8_t> bit;  // the slot is a bit's number
  uint32_t bits = 0, words = 0;
  uint32_t count = 0;           // cache cells
  bool env = false;             // reads the given flags, the connected ports or $mfactor
  std::vector<uint32_t> depth;  // per value of the cache: how many decisions stand before its first use
  std::vector<uint8_t>
      usual;  // per value: a kernel reads it on the way the default card takes (usualCells; empty: not known)
  std::vector<uint8_t>
      atStart;  // the set-up computes it, as it is at the initial step, for a settled phi; no kernel reads it from there
  std::vector<uint8_t>
      settled;  // the phis of settledPhis: the value the first input has (an OSDI instance that is set up again starts afresh)
  // An OSDI instance has its cache in two blocks (runtime/vams_device.h), each shared by the instances it is equal for:
  // what follows from the model's card and the temperature alone, the first `card` cells, and what the parameters an
  // instance has of its own (its geometry) decide. A kernel finds the first block through a pointer that stands before the
  // cells of the second one. 0: one array.
  uint32_t card = 0;
  // One more bit, not a value of the body: the entries of the matrix behind the first group are 0 (CardPattern).
  bool wantsNarrow = false;
  uint32_t narrow = kNone32;       // its number
  std::vector<double> usualValue;  // per value: what it is for the default card (defaultCard), where usualKnown
  std::vector<uint8_t> usualKnown;
  std::vector<uint32_t> wordCells;  // the cells that hold bits
  // What follows from the card, the temperature and one potential V(pivot) alone: the temperature scaling of a model with
  // self-heating, a fifth of its evaluation. With V(pivot) = +0, as where the card has no self-heating and the node is
  // ground, these values and their derivatives by it are numbers of the set-up; else <m>_warm computes them all, once per
  // evaluation, into a copy of the cache. Either way the kernels read them as cells.
  uint32_t pivot = kNone32;
  std::vector<uint8_t> warm, warmed;  // per instruction: it is one; ... and <m>_warm computes it
  std::vector<uint32_t> slope;        // per value with a cell: the cell of its derivative, or kNone32
  uint32_t zeros =
      kNone32;  // the cell with the bits V(pivot) must not have for the numbers in the cache to be its: all, or all but the sign
  bool isWarm(uint32_t i) const { return i < warm.size() && warm[i]; }
  // Per value the card decides and something of the bias is divided by: the cell of its reciprocal, or kNone32. d(a / c) is
  // da * (1 / c): the slope is the card's where the quotient is not.
  std::vector<uint32_t> reciprocal;
  uint32_t reciprocalOf(uint32_t i) const { return i < reciprocal.size() ? reciprocal[i] : kNone32; }
  // Entries of the matrix that the card decides (a conductance, a fixed capacitance): the whole sum is a number of the
  // set-up, and nothing of it is left in the kernels. Sorted: resistive ones first, then by row and column.
  struct Entry {
    bool react;
    uint32_t row, col, cell;
    uint32_t same;  // the first entry with the same sum, whose cell it is
    uint32_t
        turned;  // an earlier entry whose sum has every sign turned, or kNone32: 0 less that one has the bits of this one (a sum starts from 0, and
        // rounding knows no sign). A batch takes that: a column less to read. One instance has a cell for each: neighbours are one vector.
    auto key() const { return std::tuple(react, row, col); }
  };
  std::vector<Entry> entries;
  std::vector<uint8_t> linear;  // per value: the set-up computes its derivatives for them
  const Entry* entry(bool react, uint32_t row, uint32_t col) const {
    const auto e = std::ranges::lower_bound(entries, std::tuple(react, row, col), {}, &Entry::key);
    return e != entries.end() && e->key() == std::tuple(react, row, col) ? &*e : nullptr;
  }
  // The numbers of the slots. `first`: per instruction, whether its cell belongs to the ones that come first (null: all
  // do); `own`: whether it depends on a parameter of the instance (null: one array).
  void number(const std::vector<uint8_t>* first, const std::vector<uint8_t>* own = nullptr) {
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
  bool cached(uint32_t i) const { return i < slot.size() && slot[i] != kNone32; }
  bool isBit(uint32_t i) const { return cached(i) && bit[i]; }
};

// Which entries of the matrix a card makes 0. A compact model has rows for every resistor, every charge partition and
// every self-heating network it knows; a card uses some. What decides it are the branches, choices and factors the
// card determines, so the sets of unknowns that the values depend on are followed through the body with those
// decided: a program over sets (vams_dev_set_op), run once per set-up cache, and here for the default card. A
// set holds every unknown along which a value can have a derivative that is not 0: an entry outside the
// set of its row is 0 at every bias.
class CardPattern {
 public:
  using Id = uint32_t;
  std::vector<vams_dev_set_op> ops;
  std::vector<uint64_t> sets;

  CardPattern(const AmirModule& module, const CfgDeps& deps, const SetupPlan& set) : m(module), D(deps), p(set) {
    none_ = is(0), all_ = is(~uint64_t(0));
  }
  // The entries of `t` that are not 0 for the default card go to the front. Whether the rest, `worth` or more, is a group.
  bool split(NodeTable& t, uint32_t worth) {
    const uint32_t U = t.size();
    if (U > 64) return false;
    std::vector<uint8_t> whole(U, 0);  // rows with entries that no value of the body decides
    rows_.assign(U, none_);
    walk();
    for (uint32_t k = 0; k < D.flows; ++k) {
      const AmirModule::FlowBranch& f = m.flows[k];
      if (f.port) {
        whole[D.nets + k] = 1;
        if (f.pos < D.nets) whole[f.pos] = 1;
      } else if (D.isDirect(k)) {
        for (uint32_t node : {f.pos, f.neg})
          if (node < D.nets) rows_[node] = either(rows_[node], branch_[k]);
      } else {
        const uint32_t row = D.nets + k;
        uint64_t own = uint64_t(1) << row;
        for (uint32_t node : {f.pos, f.neg})
          if (node < D.nets) own |= uint64_t(1) << node, rows_[node] = either(rows_[node], is(uint64_t(1) << row));
        rows_[row] = either(rows_[row], either(branch_[k], is(own)));
      }
    }
    for (uint32_t s = 0; s < D.implicit; ++s) whole[D.nets + D.flows + s] = 1;
    const std::vector<uint64_t> usual = evaluate();
    auto first = [&](const NodeEntry& e) {
      return whole[e.row] || (usual[rows_[e.row]] >> e.col & 1) != 0;
    };
    const uint32_t dense = static_cast<uint32_t>(std::ranges::count_if(t.entries, first)),
                   rest = static_cast<uint32_t>(t.entries.size()) - dense;
    if (rest < worth) return false;
    std::vector<uint64_t> behind(U, 0);
    for (const NodeEntry& e : t.entries)
      if (!first(e)) behind[e.row] |= uint64_t(1) << e.col;
    std::ranges::stable_partition(t.entries, first);
    t.dense = dense;
    Id any = none_;
    for (uint32_t row = 0; row < U; ++row) any = either(any, both(rows_[row], is(behind[row])));
    keepOnly(any);
    return true;
  }

 private:
  const AmirModule& m;
  const CfgDeps& D;
  const SetupPlan& p;
  std::vector<Id> of_, charge_, runs_, rows_, branch_;
  std::map<std::array<uint32_t, 3>, Id> known_;
  std::unordered_map<uint64_t, Id> isKnown_;
  Id none_ = 0, all_ = 0;

  Id is(uint64_t set) {
    auto [at, fresh] = isKnown_.try_emplace(set, static_cast<Id>(ops.size()));
    if (fresh) ops.push_back({VAMS_SET_IS, static_cast<uint32_t>(sets.size()), 0}), sets.push_back(set);
    return at->second;
  }
  Id op(uint32_t what, Id a, uint32_t b) {
    auto [at, fresh] = known_.try_emplace({what, a, b}, static_cast<Id>(ops.size()));
    if (fresh) ops.push_back({what, a, b});
    return at->second;
  }
  const uint64_t* constant(Id a) const { return ops[a].what == VAMS_SET_IS ? &sets[ops[a].a] : nullptr; }
  Id either(Id a, Id b) {
    if (a == b || b == none_ || a == all_) return a;
    if (a == none_ || b == all_) return b;
    if (constant(a) && constant(b)) return is(*constant(a) | *constant(b));
    return op(VAMS_SET_OR, std::min(a, b), std::max(a, b));
  }
  Id both(Id a, Id b) {
    if (a == b || a == none_ || b == all_) return a;
    if (b == none_ || a == all_) return b;
    if (constant(a) && constant(b)) return is(*constant(a) & *constant(b));
    return op(VAMS_SET_AND, std::min(a, b), std::max(a, b));
  }
  // `a` where the number `k` is not 0: 0 times a derivative is 0 (one that is infinite or NaN is lost with its evaluation, as in CfgFn::scaled)
  Id unlessZero(Id a, uint32_t k) {
    if (a == none_ || k >= p.slot.size() || p.isWarm(k)) return a;
    if (const ir::Inst& in = m.body.insts[k];
        static_cast<AOp>(in.op) == AOp::Const && in.type != Type::String && in.type != Type::Long)
      return m.consts[in.a] == 0.0 ? none_ : a;
    return p.cached(k) && !p.bit[k] ? op(VAMS_SET_UNLESS_ZERO, a, p.slot[k]) : a;
  }
  Id when(Id a, uint32_t condition, bool holds) {
    if (a == none_ || condition >= p.slot.size() || p.isWarm(condition)) return a;
    if (const ir::Inst& in = m.body.insts[condition];
        static_cast<AOp>(in.op) == AOp::Const && in.type != Type::String && in.type != Type::Long)
      return (m.consts[in.a] != 0.0) == holds ? a : none_;
    if (p.isBit(condition)) return op(holds ? VAMS_SET_IF : VAMS_SET_UNLESS, a, p.slot[condition]);
    return holds && m.body.insts[condition].type != Type::Long ? unlessZero(a, condition) : a;
  }
  // Where control can go from the end of block `from` to block `to`.
  Id edge(uint32_t from, uint32_t to) {
    if (from == kNone32) return none_;
    const ir::Block& blk = m.body.blocks[from];
    if (blk.count == 0) return runs_[from];
    const ir::Inst& last = m.body.insts[blk.first + blk.count - 1];
    if (static_cast<AOp>(last.op) != AOp::CondBr || last.b == last.c) return runs_[from];
    return when(runs_[from], last.a, last.b == to);
  }
  uint64_t bits(const Set& s) const {
    uint64_t v = 0;
    for (uint32_t u : s)
      if (!D.isAux(u)) v |= uint64_t(1) << u;
    return v;
  }
  void walk() {
    const uint32_t n = static_cast<uint32_t>(m.body.insts.size());
    of_.assign(n, none_), charge_.assign(n, none_), branch_.assign(D.flows, none_),
        runs_.assign(m.body.blocks.size(), none_);
    for (uint32_t k = 0; k < m.body.blocks.size(); ++k) {
      const ir::Block& blk = m.body.blocks[k];
      const bool loop = (blk.pred[0] != kNone32 && blk.pred[0] >= k) || (blk.pred[1] != kNone32 && blk.pred[1] >= k);
      Id in0 = none_, in1 = none_;
      if (!loop && k != 0) in0 = edge(blk.pred[0], k), in1 = edge(blk.pred[1], k);
      runs_[k] = k == 0 ? all_ : loop ? edge(std::min(blk.pred[0], blk.pred[1]), k) : either(in0, in1);
      for (uint32_t i = blk.first; i < blk.first + blk.count; ++i) {
        const ir::Inst& in = m.body.insts[i];
        const AOp what = static_cast<AOp>(in.op);
        if (isContribution(what)) {
          contribution(in, both(runs_[k], either(of(i, in.c), charge(i, in.c))));
          continue;
        }
        if (p.is[i]) continue;  // what the card determines has no derivative
        const Id whole = D.dep[i].empty() ? none_ : is(bits(D.dep[i])),
                 wholeCharge = D.lin[i] ? is(bits(D.qdep[i])) : none_;
        if (whole == none_ && wholeCharge == none_) continue;
        Id v = whole, q = wholeCharge;
        switch (what) {
          case AOp::Phi:
            if (loop) break;
            v = either(both(in0, of(i, in.a)), both(in1, of(i, in.b)));
            break;
          case AOp::Neg:
          case AOp::IntToReal:
          case AOp::Arg: v = of(i, in.a), q = charge(i, in.a); break;
          case AOp::Add:
          case AOp::Sub: v = either(of(i, in.a), of(i, in.b)), q = either(charge(i, in.a), charge(i, in.b)); break;
          case AOp::Mul:
            v = either(unlessZero(of(i, in.a), in.b), unlessZero(of(i, in.b), in.a));
            q = either(unlessZero(charge(i, in.a), in.b), unlessZero(charge(i, in.b), in.a));
            break;
          case AOp::Div: v = either(of(i, in.a), unlessZero(of(i, in.b), in.a)), q = charge(i, in.a); break;
          case AOp::Pow: v = either(of(i, in.a), of(i, in.b)); break;
          case AOp::Call: v = either(of(i, in.b), of(i, in.c)); break;
          case AOp::Select:
            v = either(when(of(i, in.b), in.a, true), when(of(i, in.c), in.a, false));
            q = either(when(charge(i, in.b), in.a, true), when(charge(i, in.c), in.a, false));
            break;
          case AOp::Ddt:
            if (in.b < D.folded.size() && D.folded[in.b]) q = of(i, in.a);
            break;
          default: break;  // all it can depend on
        }
        of_[i] = v;
        if (D.lin[i]) charge_[i] = q;
      }
    }
  }
  Id of(uint32_t user, uint32_t v) const { return v < of_.size() ? v < user ? of_[v] : all_ : none_; }
  Id charge(uint32_t user, uint32_t v) const { return v < charge_.size() ? v < user ? charge_[v] : all_ : none_; }
  void contribution(const ir::Inst& in, Id v) {
    const AOp what = static_cast<AOp>(in.op);
    uint32_t pos = in.a, neg = in.b;
    if (const uint32_t k = D.branchOf(in); k != kNone32) {
      branch_[k] = either(branch_[k], v);
      return;
    }
    if (what == AOp::ContribKeyed) pos = m.keyed[in.a].pos, neg = m.keyed[in.a].neg;
    for (uint32_t node : {pos, neg})
      if (node < D.nets) rows_[node] = either(rows_[node], v);
  }
  // The sets for the default card; what is not known of it can be anything.
  std::vector<uint64_t> evaluate() const {
    std::unordered_map<uint32_t, double> at;  // by cell, and by number of a bit
    std::unordered_map<uint32_t, bool> set;
    for (uint32_t i = 0; i < p.usualKnown.size(); ++i)
      if (p.usualKnown[i] && p.cached(i) && !p.isWarm(i)) {
        if (p.bit[i])
          set[p.slot[i]] = p.usualValue[i] != 0.0;
        else
          at[p.slot[i]] = p.usualValue[i];
      }
    std::vector<uint64_t> v(ops.size());
    for (uint32_t k = 0; k < ops.size(); ++k) {
      const vams_dev_set_op& o = ops[k];
      switch (o.what) {
        case VAMS_SET_IS: v[k] = sets[o.a]; break;
        case VAMS_SET_OR: v[k] = v[o.a] | v[o.b]; break;
        case VAMS_SET_AND: v[k] = v[o.a] & v[o.b]; break;
        case VAMS_SET_UNLESS_ZERO: {
          auto it = at.find(o.b);
          v[k] = it != at.end() && it->second == 0.0 ? 0 : v[o.a];
          break;
        }
        default: {
          auto it = set.find(o.b);
          v[k] = it != set.end() && it->second != (o.what == VAMS_SET_IF) ? 0 : v[o.a];
        }
      }
    }
    return v;
  }
  void keepOnly(Id last) {
    std::vector<uint32_t> to(ops.size(), kNone32);
    std::vector<uint8_t> live(ops.size(), 0);
    live[last] = 1;
    for (Id k = last + 1; k-- > 0;) {
      if (!live[k] || ops[k].what == VAMS_SET_IS) continue;
      live[ops[k].a] = 1;
      if (ops[k].what == VAMS_SET_OR || ops[k].what == VAMS_SET_AND) live[ops[k].b] = 1;
    }
    std::vector<vams_dev_set_op> kept;
    std::vector<uint64_t> named;
    for (Id k = 0; k <= last; ++k) {
      if (!live[k]) continue;
      vams_dev_set_op o = ops[k];
      if (o.what == VAMS_SET_IS)
        named.push_back(sets[o.a]), o.a = static_cast<uint32_t>(named.size() - 1);
      else {
        o.a = to[o.a];
        if (o.what == VAMS_SET_OR || o.what == VAMS_SET_AND) o.b = to[o.b];
      }
      to[k] = static_cast<uint32_t>(kept.size());
      kept.push_back(o);
    }
    ops = std::move(kept), sets = std::move(named);
  }
};

// The parameters of a vams_group_fn after lane_stride, by the field of vams_lane_env they stand for.
struct GroupField {
  size_t offset;
  bool word;  // a 32-bit integer, else an array
};
constexpr size_t kStatusField = ~size_t(0);
constexpr GroupField kGroupFields[] = {{offsetof(vams_lane_env, analysis), true},
                                       {offsetof(vams_lane_env, initial_step), true},
                                       {offsetof(vams_lane_env, final_step), true},
                                       {offsetof(vams_lane_env, analog_initial), true},
                                       {offsetof(vams_lane_env, iteration), true},
                                       {offsetof(vams_lane_env, lim_flags), true},
                                       {offsetof(vams_lane_env, simparam), false},
                                       {offsetof(vams_lane_env, mfactor), false},
                                       {offsetof(vams_lane_env, param_given), false},
                                       {offsetof(vams_lane_env, port_connected), false},
                                       {offsetof(vams_lane_env, lim_prev), false},
                                       {offsetof(vams_lane_env, lim_next), false},
                                       {offsetof(vams_lane_env, lim_rhs), false},
                                       {offsetof(vams_lane_env, lim_rhs_q), false},
                                       {offsetof(vams_lane_env, noise), false},
                                       {offsetof(vams_lane_env, ac), false},
                                       {offsetof(vams_lane_env, bound_step), false},
                                       {offsetof(vams_lane_env, flow_mode), false},
                                       {kStatusField, false}};
void appendGroupFields(Unit& x, std::vector<LLVMTypeRef>& types) {  // lane_stride, total, then those
  types.insert(types.end(), {x.i64, x.i64});
  for (const GroupField& f : kGroupFields) types.push_back(f.word ? x.i32 : x.ptr);
}
// The first argument of a call, a constant index; kNone32: it is none.
uint32_t constantIndex(const AmirModule& m, const ir::Inst& in) {
  const std::vector<uint32_t> cells = argCellsOf(m, in);
  if (cells.empty() || m.body.insts[cells[0]].a == kNone32) return kNone32;
  const ir::Inst& v = m.body.insts[m.body.insts[cells[0]].a];
  return static_cast<AOp>(v.op) == AOp::Const && v.type != Type::String ? static_cast<uint32_t>(m.consts[v.a])
                                                                        : kNone32;
}
// The parameters $param_given asks about, or nothing if it asks by an index that is computed.
std::optional<std::vector<uint32_t>> cfgGiven(const AmirModule& m) {
  std::vector<uint32_t> given;
  for (const ir::Inst& in : m.body.insts) {
    if (static_cast<AOp>(in.op) != AOp::CallN || static_cast<Builtin>(in.a) != Builtin::ParamGiven) continue;
    const uint32_t k = constantIndex(m, in);
    if (k == kNone32) return std::nullopt;
    if (!std::ranges::contains(given, k)) given.push_back(k);
  }
  return given;
}

class CfgFn {
 public:
  // `lanes`: the node form of one instance of a batch (cfgLanes): every array of the
  // contract is a struct of arrays, element k of this instance at k * stride + lane (two
  // more parameters). wfv.cpp makes one instance per SIMD lane of it.
  // `noise`: eval_noise (the point form probing the noise calls of the plan).
  // `device`: a lane kernel without the run-time library: what vams_env has comes and goes in arrays
  // per instance, effects are status bits. Gpu: `env` is a vams_lane_env (runtime/vams_model.h),
  // and one more parameter is the distance from this lane to its card's (P is already moved by it).
  // Batch: a CPU's (vams_group_fn, runtime/vams_batch.h): the fields are parameters, before the lane
  // and the stride; every array is there, and of doubles.
  enum class Device : uint8_t { None, Gpu, Batch };
  CfgFn(Unit& unit, const AmirModule& module, const CfgDeps& deps, const NodeTable* table, Variant variant,
        const std::string& name, bool lanes = false, const NoisePlan* noise = nullptr, Device device = Device::None)
      : x(unit),
        b(unit.b),
        m(module),
        body(module.body),
        D(deps),
        T_(table),
        v_(variant),
        U(deps.unknowns),
        M(variant == Variant::Setup ? 0 : module.memoryCells()),
        lanes_(lanes),
        device_(device != Device::None),
        dense_(device == Device::Batch),
        noise_(noise) {
    std::vector<LLVMTypeRef> params;
    if (setup())
      params = {x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};
    else if (v_ == Variant::Cache)
      params = {x.ptr, x.f64, x.ptr, x.ptr};
    else if (v_ == Variant::Warm)
      params = {x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr};
    else if (point())
      params = {x.ptr, x.ptr, x.f64, x.f64, x.f64, x.i32, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};
    else if (reactive())
      params = {x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};
    else
      params = {x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};
    const unsigned fields = static_cast<unsigned>(params.size());
    if (dense_) appendGroupFields(x, params);
    if (lanes_) params.insert(params.end(), {x.i64, x.i64});
    if (device_ && !dense_) params.push_back(x.i64);
    if (noise_) params.insert(params.end(), {x.i32, x.ptr, x.ptr});  // probe, sums, args
    fn = LLVMAddFunction(x.mod, name.c_str(),
                         LLVMFunctionType(x.i32, params.data(), static_cast<unsigned>(params.size()), 0));
    if (lanes_) {
      LLVMSetLinkage(fn, LLVMInternalLinkage);
      x.attr(fn, LLVMAttributeFunctionIndex, "alwaysinline");
      const unsigned last = static_cast<unsigned>(params.size()) - (device_ && !dense_ ? 2 : 1);
      lane_ = LLVMGetParam(fn, last - 1);
      envStride_ = stride_ = LLVMGetParam(fn, last);
      if (dense_) {
        envStride_ = LLVMGetParam(fn, fields);
        for (unsigned k = 0; k < std::size(kGroupFields); ++k)
          groupField_[kGroupFields[k].offset] = LLVMGetParam(fn, fields + 2 + k);
      } else if (device_) {
        cardShift_ = LLVMGetParam(fn, last + 1);
      }
    } else {
      x.exported(fn);
    }
    x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
    for (unsigned i = 0; i < params.size(); ++i)
      if (params[i] == x.ptr && !lanes_ && v_ != Variant::Warm) x.attr(fn, i + 1, "noalias");
    unsigned p = 0;
    if (setup()) {  // (in, in_text, given, P, text, refused)
      paramIn_ = LLVMGetParam(fn, p++);
      paramInText_ = LLVMGetParam(fn, p++);
      given = LLVMGetParam(fn, p++);
      P = LLVMGetParam(fn, p++);
      paramText_ = LLVMGetParam(fn, p++);
      refused_ = LLVMGetParam(fn, p++);
    } else if (v_ ==
               Variant::Warm) {  // (the card's block, the instance's, temperature, V(pivot), P, the cells to write)
      cardCache_ = LLVMGetParam(fn, p++);
      cache = LLVMGetParam(fn, p++);
      temperature = LLVMGetParam(fn, p++);
      warmAt_ = LLVMGetParam(fn, p++);
      P = LLVMGetParam(fn, p++);
      warmTo_ = LLVMGetParam(fn, p++);
    } else if (v_ == Variant::Cache) {
      P = LLVMGetParam(fn, p++);
      temperature = LLVMGetParam(fn, p++);
      cache = LLVMGetParam(fn, p++);
      env = LLVMGetParam(fn, p++);
    } else if (point()) {
      X = LLVMGetParam(fn, p++);
      P = LLVMGetParam(fn, p++);
      temperature = LLVMGetParam(fn, p++);
      abstime = LLVMGetParam(fn, p++);
      dt = LLVMGetParam(fn, p++);
      mode_ = LLVMGetParam(fn, p++);  // flags: none defined yet; the small-signal mode
      prev = LLVMGetParam(fn, p++);
      next = LLVMGetParam(fn, p++);
      RES = LLVMGetParam(fn, p++);
      JR = LLVMGetParam(fn, p++);
      env = LLVMGetParam(fn, p++);
      if (noise_) {
        noiseProbe_ = LLVMGetParam(fn, p++);
        noiseSums_ = LLVMGetParam(fn, p++);
        noiseArgs_ = LLVMGetParam(fn, p++);
      }
    } else {
      X = LLVMGetParam(fn, p++);
      P = LLVMGetParam(fn, p++);
      cache = LLVMGetParam(fn, p++);
      temperature = LLVMGetParam(fn, p++);
      abstime = LLVMGetParam(fn, p++);
      RES = LLVMGetParam(fn, p++);
      if (reactive()) CHG = LLVMGetParam(fn, p++);
      JR = LLVMGetParam(fn, p++);
      if (reactive()) JQ = LLVMGetParam(fn, p++);
      prev = LLVMGetParam(fn, p++);
      next = LLVMGetParam(fn, p++);
      env = LLVMGetParam(fn, p++);
    }
    zero = LLVMConstReal(x.f64, 0.0);
    std::array<LLVMTypeRef, 2> str{x.ptr, x.i64};
    strTy = LLVMStructTypeInContext(x.c, str.data(), 2, 0);
    // Domain errors (vams_sys_domain_error, when vams_env.domain_errors asks for them): in the
    // point form, and in the node form of a module that has the run-time library anyway (a
    // device-contract host sets VAMS_HOST_DOMAIN_ERRORS; an OSDI library has no such host, so
    // its kernels are without the tests and the branches they are), or that is compiled with
    // --domain-errors (AmirModule::domainErrors).
    const bool domainForm =
        !device_ && v_ != Variant::Cache && v_ != Variant::Warm &&
        (point() || (!setup() && x.opt.emit != EmitKind::Osdi && cfgNeedsEnv(m, x.opt.skipSysTasks)));
    for (const ir::Inst& in : body.insts) {
      AOp op = static_cast<AOp>(in.op);
      // ($limit has its state from the caller: vams_env.lim_prev, lim_next)
      if (op == AOp::CallOp && runtimeOp(static_cast<Builtin>(in.a)).fn &&
          (point() || static_cast<Builtin>(in.a) != Builtin::Limit) && !std::ranges::contains(opSites_, in.c))
        opSites_.push_back(in.c);
      tells_ = tells_ || (in.flags & ir::kToldLater) != 0;
      usesCtx_ = usesCtx_ || (op == AOp::SysTask && !x.opt.skipSysTasks && !(in.flags & ir::kToldLater)) ||
                 (op == AOp::CallOp && info(static_cast<Builtin>(in.a)).cls == BuiltinClass::Impure) ||
                 (op == AOp::CallN && (static_cast<Builtin>(in.a) == Builtin::Simparam ||
                                       static_cast<Builtin>(in.a) == Builtin::SimparamStr));
      if (domainForm && !noise_ && domainChecked(in)) domainChecks_ = usesCtx_ = true;
    }
    needsEnv_ = !setup() && !device_ &&
                (cfgNeedsEnv(m, x.opt.skipSysTasks) || domainChecks_);  // set-up code: $param_given reads its argument
    if (device_) usesCtx_ = false;
    H_ = M + (setup() ? 0 : stringCellsOf(m));
    one = LLVMConstReal(x.f64, 1.0);
  }

  unsigned W_ = 0;  // lanes of a tangent vector; 0: tangents are scalars
  uint32_t groups_ = 0;
  std::vector<uint32_t> place_;                 // per unknown: group * W_ + lane
  std::vector<uint8_t> used_;                   // ... which have one
  std::vector<std::vector<LLVMValueRef>> vec_;  // per value and group; null: 0
  std::vector<LLVMValueRef> rowJ_, rowQ_;       // per row and group: allocas
  bool rowsWritten_ = false;
  const SetupPlan* plan = nullptr;  // the node kernels read `cache` for what it caches; null: they compute everything
  // A part of a module (splitObservers): `prev` has the first `carried` cells of the memory only. Lean: so has
  // `next`, and there is no noise. Observer: `next` has them all; what an evaluation did in the context stays.
  enum class Part : uint8_t { Whole, Lean, Observer };
  Part part = Part::Whole;
  uint32_t carried = kNone32;
  bool classKernel = false;  // of repeated components (reroll.h): only the rows that something is added to are written
  bool matrix = true;        // ... and the entries of the matrix
  uint32_t carriedCells() const { return std::min(M, carried); }
  // <m>_setup_env(P, temperature, cache, env): the plan's values, straight through.
  void emitCache() {
    const uint32_t n = static_cast<uint32_t>(body.insts.size());
    val_.assign(n, nullptr);
    tan_.assign(n, {});
    flag_.assign(n, nullptr);
    tanNeeded_.assign(n, 0);
    spilled_.assign(n, 0);
    valSlot_.assign(n, nullptr);
    tanSlot_.assign(n, {});
    live_ = plan->needed;
    entry_ = LLVMAppendBasicBlockInContext(x.c, fn, "entry");
    LLVMPositionBuilderAtEnd(b, entry_);
    if (plan->env) {  // no environment: no parameter given, every port connected, one device
      LLVMValueRef none =
          x.privateConstant(LLVMConstNull(LLVMArrayType2(x.i64, (sizeof(vams_env) + 7) / 8)), ".no_env");
      LLVMSetAlignment(none, 8);
      env = select(LLVMBuildICmp(b, LLVMIntEQ, env, LLVMConstNull(x.ptr), ""), none, env);
      given = loadField(env, offsetof(vams_env, param_given), x.ptr);
      ports = loadField(env, offsetof(vams_env, port_connected), x.ptr);
    }
    // The bits: a byte each as they come, packed at the end; the bytes behind an address LLVM does not
    // follow, or it would make one expression of 64 values of every word.
    LLVMValueRef bytes = nullptr;
    LLVMTypeRef byteWord = LLVMVectorType(x.i8, 64);
    if (plan->bits) {
      bytes = x.opaque(b, LLVMBuildAlloca(b, LLVMArrayType2(byteWord, plan->words), "bits"));
      LLVMBuildMemSet(b, bytes, LLVMConstInt(x.i8, 0, 0), x.ci64(64ull * plan->words), 1);
    }
    for (uint32_t i = 0; i < n; ++i) {
      if (!plan->needed[i]) {
        if (!plan->linear.empty() && plan->linear[i]) linearTangents(i);
        continue;
      }
      const ir::Inst& in = body.insts[i];
      if (in.op == ir::kOpPhi) {
        const uint32_t cond = plan->decides[i];
        if (cond == kNone32)
          val_[i] = value(i, in.a != kNone32 ? in.a : in.b);
        else
          val_[i] = select(truth(i, cond), value(i, plan->whenTrue[i] ? in.b : in.a),
                           value(i, plan->whenTrue[i] ? in.a : in.b));
      } else if (plan->atStart[i] && static_cast<AOp>(in.op) == AOp::Load) {
        const std::vector<double>& init = m.memory[in.a].init;
        val_[i] = c(init.empty() ? 0.0 : init[0]);
      } else if (plan->atStart[i] && static_cast<AOp>(in.op) == AOp::CallOp) {
        val_[i] = one;  // initial_step
      } else {
        inst(i, in);
      }
      if (plan->isBit(i)) {
        const uint32_t word = static_cast<uint32_t>(std::ranges::lower_bound(plan->wordCells, plan->slot[i] / 64) -
                                                    plan->wordCells.begin());
        LLVMValueRef k = x.ci64(64ull * word + plan->slot[i] % 64);
        LLVMSetAlignment(
            LLVMBuildStore(b, LLVMBuildZExt(b, truth(i, i), x.i8, ""), LLVMBuildGEP2(b, x.i8, bytes, &k, 1, "")), 1);
      } else if (plan->cached(i)) {
        storeAt(value(i, i), cache, plan->slot[i]);
      }
      if (const uint32_t cell = plan->reciprocalOf(i); cell != kNone32) storeAt(fdiv(one, value(i, i)), cache, cell);
    }
    std::vector<std::vector<uint32_t>> into(plan->entries.empty() ? 0 : D.nets);  // per net the flows contributed there
    bool reversed = false;
    for (uint32_t i = 0; i < body.insts.size() && !into.empty(); ++i)
      if (const ir::Inst& in = body.insts[i];
          static_cast<AOp>(in.op) == AOp::ContribFlow && D.flowOf(in.a, in.b, &reversed) == kNone32) {
        if (in.a < D.nets) into[in.a].push_back(i);
        if (in.b < D.nets && in.b != in.a) into[in.b].push_back(i);
      }
    for (uint32_t k = 0; k < plan->entries.size(); ++k)
      if (plan->entries[k].same == k)
        storeAt(cardEntry(plan->entries[k], into[plan->entries[k].row]), cache, plan->entries[k].cell);
    for (uint32_t w = 0; w < plan->words; ++w) {
      LLVMValueRef k = x.ci64(w), v = LLVMBuildLoad2(b, byteWord, LLVMBuildGEP2(b, byteWord, bytes, &k, 1, ""), "");
      LLVMSetAlignment(v, 1);
      LLVMValueRef set = LLVMBuildICmp(b, LLVMIntNE, v, LLVMConstNull(byteWord), "");
      storeAt(LLVMBuildBitCast(b, LLVMBuildBitCast(b, set, x.i64, ""), x.f64, ""), cache, plan->wordCells[w]);
    }
    if (warmth) {  // at +0; and the same numbers serve for -0 if they are its, too
      LLVMValueRef own = at(cache, plan->card ? plan->card - 1 : 0),
                   other = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, plan->count), "minus");
      std::vector<LLVMValueRef> cells;
      for (uint32_t i = 0; i < plan->slot.size(); ++i)
        if (plan->isWarm(i) && plan->cached(i))
          for (uint32_t cell : {plan->slot[i], plan->slope[i]})
            if (cell != kNone32) cells.push_back(x.ci32(cell));
      LLVMValueRef list = x.privateConstant(LLVMConstArray2(x.i32, cells.data(), cells.size()), ".warm_cells"),
                   count = x.ci32(static_cast<uint32_t>(cells.size()));
      for (LLVMValueRef to : {cache, other})
        runtime("vams_dev_clear_cells", x.voidTy, {to, list, count});  // what the card does not reach is 0
      callWarm(cache, own, zero, cache);
      callWarm(cache, own, c(-0.0), other);
      LLVMValueRef same = runtime("vams_dev_same_cells", x.i32, {cache, other, list, count});
      LLVMValueRef mask = LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntNE, same, x.ci32(0), ""),
                                          x.ci64(~uint64_t(0) >> 1), x.ci64(~uint64_t(0)), "");
      storeAt(LLVMBuildBitCast(b, mask, x.f64, ""), cache, plan->zeros);
    }
    if (pattern) {
      std::vector<LLVMValueRef> words, sets;
      for (const vams_dev_set_op& o : pattern->ops)
        words.insert(words.end(), {x.ci32(o.what), x.ci32(o.a), x.ci32(o.b)});
      for (uint64_t v : pattern->sets) sets.push_back(x.ci64(v));
      LLVMValueRef program = x.privateConstant(LLVMConstArray2(x.i32, words.data(), words.size()), ".pattern");
      LLVMValueRef named = x.privateConstant(LLVMConstArray2(x.i64, sets.data(), sets.size()), ".pattern_sets");
      LLVMSetAlignment(named, 8);
      LLVMValueRef yes = runtime("vams_dev_narrow", x.i32,
                                 {cache, program, x.ci32(static_cast<uint32_t>(pattern->ops.size())), named});
      LLVMValueRef cell = at(cache, plan->narrow / 64), old = LLVMBuildBitCast(b, load(cell), x.i64, "");
      LLVMValueRef bit = LLVMBuildShl(b, LLVMBuildZExt(b, yes, x.i64, ""), x.ci64(plan->narrow % 64), "");
      store(LLVMBuildBitCast(b, LLVMBuildOr(b, old, bit, ""), x.f64, ""), cell);
    }
    LLVMBuildRet(b, x.ci32(0));
  }
  void potentialTangents(uint32_t i, const ir::Inst& in) {
    tangents(i, [&](uint32_t u) { return c((u == in.a ? 1.0 : 0.0) - (u == in.b ? 1.0 : 0.0)); });
  }
  // The derivatives of a value of SetupPlan::linear, as inst() has them (the value itself is not known here).
  void linearTangents(uint32_t i) {
    const ir::Inst& in = body.insts[i];
    tanNeeded_[i] = 1;
    switch (static_cast<AOp>(in.op)) {
      case AOp::Potential: return potentialTangents(i, in);
      case AOp::Neg: return tangents(i, [&](uint32_t u) { return fmul(c(-1.0), tangent(in.a, u)); });
      case AOp::Add: return sum(i, in.a, in.b, false);
      case AOp::Sub: return sum(i, in.a, in.b, true);
      case AOp::Mul: {
        const bool left = !D.dep[in.a].empty();
        return tangents(
            i, [&](uint32_t u) { return scaled(val_[left ? in.b : in.a], tangent(left ? in.a : in.b, u), true); });
      }
      case AOp::Div: {
        LLVMValueRef r = fdiv(one, val_[in.b]);
        return tangents(i, [&](uint32_t u) { return scaled(r, tangent(in.a, u), true); });
      }
      default: return;  // a folded ddt: 0
    }
  }
  LLVMValueRef linearCharge(uint32_t i, uint32_t u) {  // charge(), its derivative along u
    if (!D.lin[i] || !std::ranges::binary_search(D.qdep[i], u)) return zero;
    const ir::Inst& in = body.insts[i];
    switch (static_cast<AOp>(in.op)) {
      case AOp::Ddt: return tangent(in.a, u);
      case AOp::Neg: return fneg(linearCharge(in.a, u));
      case AOp::Add: return plus(linearCharge(in.a, u), linearCharge(in.b, u));
      case AOp::Sub: return plus(linearCharge(in.a, u), linearCharge(in.b, u), true);
      case AOp::Mul:
        return D.lin[in.a] ? fmul(linearCharge(in.a, u), val_[in.b]) : fmul(linearCharge(in.b, u), val_[in.a]);
      default: return fdiv(linearCharge(in.a, u), val_[in.b]);
    }
  }
  LLVMValueRef cardEntry(const SetupPlan::Entry& e,
                         std::span<const uint32_t> contributions) {  // as stamp() adds up the row's contributions
    LLVMValueRef total = zero;
    for (uint32_t i : contributions) {
      const ir::Inst& in = body.insts[i];
      const Set& own = e.react ? D.qdep[in.c] : D.dep[in.c];
      if ((e.react && !D.lin[in.c]) || !std::ranges::binary_search(own, e.col)) continue;
      LLVMValueRef t = e.react ? linearCharge(in.c, e.col) : tangent(in.c, e.col);
      if (in.a == e.row) total = fadd(total, t);
      if (in.b == e.row) total = fsub(total, t);
    }
    return total;
  }
  // <m>_warm(card, own, temperature, V(pivot), P, to): SetupPlan::warm, straight through, into the cells `to` as the whole cache is numbered.
  void emitWarm() {
    const uint32_t n = static_cast<uint32_t>(body.insts.size());
    val_.assign(n, nullptr);
    tan_.assign(n, {});
    flag_.assign(n, nullptr);
    spilled_.assign(n, 0);
    valSlot_.assign(n, nullptr);
    tanSlot_.assign(n, {});
    tanNeeded_.assign(n, 0);
    live_.assign(n, 0);
    std::vector<uint8_t> wanted(n, 0);
    auto isValue = [](ir::Operand k) {
      return k == ir::Operand::V || k == ir::Operand::O;
    };
    for (uint32_t i = 0; i < n; ++i) {
      if (!plan->warmed[i]) continue;
      const ir::Inst& in = body.insts[i];
      const ir::OpInfo& oi = kAmirOps[in.op];
      live_[i] = 1, tanNeeded_[i] = !D.dep[i].empty();
      if (isValue(oi.a) && in.a < n) wanted[in.a] = 1;
      if (isValue(oi.b) && in.b < n) wanted[in.b] = 1;
      if (isValue(oi.c) && in.c < n) wanted[in.c] = 1;
      if (plan->decides[i] != kNone32) wanted[plan->decides[i]] = 1;
    }
    // The body's blocks in their order. A branch that the card or V(pivot) decides is one here; of any other both sides run, one
    // after the other (what they compute is needed on one of them), and a loop once: the next block in either case.
    const uint32_t nb = static_cast<uint32_t>(body.blocks.size());
    const ir::Dominators dom(body, false);
    entry_ = LLVMAppendBasicBlockInContext(x.c, fn, "entry");
    std::vector<LLVMBasicBlockRef> first;
    for (uint32_t k = 0; k < nb; ++k) first.push_back(block("b"));
    LLVMBasicBlockRef done = block("done");
    last_.assign(nb, nullptr);
    auto decided = [&](uint32_t k) {  // block k ends with such a branch
      const ir::Block& blk = body.blocks[k];
      if (blk.count == 0) return false;
      const ir::Inst& in = body.insts[blk.first + blk.count - 1];
      return static_cast<AOp>(in.op) == AOp::CondBr && in.b != in.c && in.b > k && in.c > k &&
             (plan->warmed[in.a] || (plan->is[in.a] && !plan->isWarm(in.a) && body.insts[in.a].type != Type::String));
    };
    for (uint32_t k = 0; k < nb; ++k)
      if (decided(k)) wanted[body.insts[body.blocks[k].first + body.blocks[k].count - 1].a] = 1;
    LLVMPositionBuilderAtEnd(b, entry_);
    LLVMBuildBr(b, first[0]);
    for (uint32_t k = 0; k < nb; ++k) {
      const ir::Block& blk = body.blocks[k];
      LLVMPositionBuilderAtEnd(b, first[k]);
      LLVMBasicBlockRef next = k + 1 < nb ? first[k + 1] : done;
      const uint32_t end = blk.first + blk.count;
      uint32_t afterPhis = blk.first;
      while (afterPhis < end && body.insts[afterPhis].op == ir::kOpPhi) ++afterPhis;
      auto keep = [&](uint32_t i) {
        if (!plan->cached(i)) return;
        storeAt(value(i, i), warmTo_, plan->slot[i]);
        if (plan->slope[i] != kNone32)
          storeAt(D.dep[i].empty() ? zero : tangent(i, plan->pivot), warmTo_, plan->slope[i]);
      };
      for (uint32_t i = blk.first; i < afterPhis; ++i) {
        if (!plan->warmed[i] || plan->decides[i] == kNone32) continue;
        val_[i] = LLVMBuildPhi(b, x.f64, "");
        for (size_t u = 0; u < D.dep[i].size(); ++u) tan_[i].push_back(LLVMBuildPhi(b, x.f64, ""));
      }
      for (uint32_t i = blk.first; i < afterPhis; ++i)  // one way in
        if (const ir::Inst& in = body.insts[i]; plan->warmed[i] && plan->decides[i] == kNone32) {
          const uint32_t from = in.a != kNone32 ? in.a : in.b;
          val_[i] = value(i, from);
          tangents(i, [&](uint32_t u) { return tangent(from, u); });
        }
      for (uint32_t i = blk.first; i < end; ++i) {
        const ir::Inst& in = body.insts[i];
        const AOp op = static_cast<AOp>(in.op);
        if (op == AOp::Br) {
          const uint32_t d = in.a < nb ? dom.idom[in.a] : k;
          LLVMBuildBr(b, in.a > k && (d == k || (d < nb && decided(d))) ? first[in.a] : next);
          break;
        }
        if (op == AOp::CondBr) {
          if (decided(k))
            LLVMBuildCondBr(b, truth(i, in.a), first[in.b], first[in.c]);
          else
            LLVMBuildBr(b, next);
          break;
        }
        if (op == AOp::Ret) {
          LLVMBuildBr(b, done);
          break;
        }
        if (!plan->warmed[i]) {
          if (!wanted[i]) continue;
          live_[i] = 1;
          if (op == AOp::Phi && !plan->cached(i)) fail("a set-up value without a cell");
          if (!readCached(i)) inst(i, in);  // a constant, a parameter, the temperature
          continue;
        }
        if (op == AOp::Potential) {
          const bool up = in.a == plan->pivot;
          val_[i] = up ? fsub(warmAt_, zero) : fsub(zero, warmAt_);
          tan_[i] = {c(up ? 1.0 : -1.0)};
        } else if (op != AOp::Phi) {
          inst(i, in);
        }
        keep(i);
      }
      last_[k] = LLVMGetInsertBlock(b);
      if (!LLVMGetBasicBlockTerminator(last_[k])) LLVMBuildBr(b, done);
    }
    for (uint32_t k = 0; k < nb; ++k)
      for (uint32_t i = body.blocks[k].first;
           i < body.blocks[k].first + body.blocks[k].count && body.insts[i].op == ir::kOpPhi; ++i) {
        if (!plan->warmed[i] || plan->decides[i] == kNone32) continue;
        for (int side = 0; side < 2; ++side) {
          const uint32_t source = side == 0 ? body.insts[i].a : body.insts[i].b;
          LLVMBasicBlockRef from = last_[body.blocks[k].pred[side]];
          LLVMPositionBuilderBefore(b, LLVMGetBasicBlockTerminator(from));
          LLVMValueRef v = value(i, source);
          LLVMAddIncoming(val_[i], &v, &from, 1);
          for (size_t u = 0; u < tan_[i].size(); ++u) {
            LLVMValueRef t = tangent(source, D.dep[i][u]);
            LLVMAddIncoming(tan_[i][u], &t, &from, 1);
          }
        }
      }
    LLVMPositionBuilderAtEnd(b, done);
    LLVMBuildRet(b, x.ci32(0));
  }
  LLVMValueRef warmth = nullptr;  // <m>_warm
  void callWarm(LLVMValueRef card, LLVMValueRef own, LLVMValueRef potential, LLVMValueRef to) {
    std::array<LLVMValueRef, 6> args{card, own, temperature, potential, P, to};
    LLVMBuildCall2(b, LLVMGlobalGetValueType(warmth), warmth, args.data(), 6, "");
  }
  // At the start of an evaluation: where the warm cells are.
  void chooseWarm() {
    if (!warmth) return;
    LLVMValueRef own = at(cache, 0), potential = loadAt(X, plan->pivot), card = plan->card ? cardCache_ : cache;
    LLVMValueRef made = entryAlloca(LLVMArrayType2(x.f64, plan->count), "warm");
    const auto [maskBase, maskCell] = cellOf(plan->zeros);
    LLVMValueRef mask = LLVMBuildBitCast(b, loadAt(maskBase, maskCell), x.i64, "");
    LLVMValueRef cold = LLVMBuildICmp(
        b, LLVMIntEQ, LLVMBuildAnd(b, LLVMBuildBitCast(b, potential, x.i64, ""), mask, ""), x.ci64(0), "");
    LLVMBasicBlockRef compute = block("warm"), go = block("body");
    x.weigh(LLVMBuildCondBr(b, cold, go, compute), true);
    LLVMPositionBuilderAtEnd(b, compute);
    callWarm(card, own, potential, made);
    LLVMBuildBr(b, go);
    LLVMPositionBuilderAtEnd(b, go);
    // Addresses LLVM does not look through (it would choose between two at every cell), and cells that nothing writes any
    // more: a load can go to where it is used, however far, instead of holding a register from the top.
    warmCard_ = x.opaque(b, LLVMBuildSelect(b, cold, card, made, ""));
    warmOwn_ = x.opaque(b, LLVMBuildSelect(b, cold, own, at(made, plan->card ? plan->card - 1 : 0), ""));
  }
  LLVMValueRef warmCell(uint32_t cell) {
    LLVMValueRef v = !plan->card         ? loadAt(warmOwn_, cell)
                     : cell < plan->card ? loadAt(warmCard_, cell)
                                         : loadAt(warmOwn_, cell - plan->card + 1);
    LLVMSetMetadata(v, LLVMGetMDKindIDInContext(x.c, "invariant.load", 14),
                    LLVMMetadataAsValue(x.c, LLVMMDNodeInContext2(x.c, nullptr, 0)));
    return v;
  }
  const CardPattern* pattern = nullptr;  // <m>_setup_env: decides SetupPlan::narrow
  // A value of the set-up, where the body has it.
  bool readCached(uint32_t i) {
    if (!plan || !plan->cached(i)) return false;
    if (live_[i] && plan->isWarm(i)) {
      val_[i] = warmCell(plan->slot[i]);
      if (!tanNeeded_[i] || D.dep[i].empty() || plan->slope[i] == kNone32) return true;
      LLVMValueRef t = warmCell(plan->slope[i]);
      if (W_)
        vectors(i,
                [&](uint32_t) { return LLVMBuildInsertElement(b, zeros(), t, x.ci32(place_[plan->pivot] % W_), ""); });
      else
        tan_[i] = {t};
    } else if (live_[i] && !plan->bit[i]) {
      const auto [base, cell] = cellOf(plan->slot[i]);
      val_[i] = loadAt(base, cell);
    }
    return true;
  }
  std::pair<LLVMValueRef, uint32_t> cellOf(uint32_t cell) const {
    if (!plan->card) return {cache, cell};
    return cell < plan->card ? std::pair(cardCache_, cell) : std::pair(cache, cell - plan->card + 1);
  }
  // Bit k of the cache, tested where it is asked for.
  LLVMValueRef cachedBit(uint32_t k) {
    if (soa(cache))
      return LLVMBuildICmp(
          b, LLVMIntNE,
          LLVMBuildAnd(b, LLVMBuildBitCast(b, loadAt(cache, k / 64), x.i64, ""), x.ci64(uint64_t(1) << (k % 64)), ""),
          x.ci64(0), "");
    const auto [base, cell] = cellOf(k / 64);
    LLVMValueRef at = x.ci64(8ull * cell + k % 64 / 8),
                 byte = LLVMBuildLoad2(b, x.i8, LLVMBuildGEP2(b, x.i8, base, &at, 1, ""), "");
    LLVMSetAlignment(byte, 1);
    return LLVMBuildICmp(b, LLVMIntNE, LLVMBuildAnd(b, byte, LLVMConstInt(x.i8, uint64_t(1) << (k % 8), 0), ""),
                         LLVMConstInt(x.i8, 0, 0), "");
  }
  bool storedBit(uint32_t id) const { return v_ != Variant::Cache && plan && plan->isBit(id); }

  void emit() {
    const uint32_t n = static_cast<uint32_t>(body.insts.size());
    val_.assign(n, nullptr);
    tan_.assign(n, {});
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(x.c, fn, "entry");
    entry_ = entry;
    LLVMPositionBuilderAtEnd(b, entry);
    computeLiveness();
    computeSpills();
    chooseTangentLanes();
    allocate();
    allocateRows();
    localOutputs();
    if (needsEnv_) {  // the fields of vams_env, read once; a null env: libvamsdev's scratch one
      LLVMValueRef given0 = env;
      LLVMValueRef scratch = nullptr;
      {
        LLVMBasicBlockRef from = LLVMGetInsertBlock(b), make = block("scratch_env"), have = block("env");
        LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, given0, LLVMConstNull(x.ptr), ""), make, have);
        LLVMPositionBuilderAtEnd(b, make);
        scratch = runtime("vams_dev_scratch_env", x.ptr, {x.ci32(static_cast<uint32_t>(m.numStates))});
        LLVMBasicBlockRef madeEnd = LLVMGetInsertBlock(b);
        LLVMBuildBr(b, have);
        LLVMPositionBuilderAtEnd(b, have);
        env = LLVMBuildPhi(b, x.ptr, "env");
        LLVMAddIncoming(env, &given0, &from, 1);
        LLVMAddIncoming(env, &scratch, &madeEnd, 1);
      }
      step = loadField(env, offsetof(vams_env, step), x.ptr);
      ctx = loadField(env, offsetof(vams_env, ctx), x.ptr);
      opAcc = loadField(env, offsetof(vams_env, op_acc), x.ptr);
      opNext = loadField(env, offsetof(vams_env, op_next), x.ptr);
      given = loadField(env, offsetof(vams_env, param_given), x.ptr);
      ports = loadField(env, offsetof(vams_env, port_connected), x.ptr);
    }
    if (plan && plan->card) cardCache_ = loadField(cache, 0, x.ptr);
    if (plan) chooseWarm();
    if (device_) enterDevice();
    // What every evaluation starts from, once.
    store(LLVMConstInt(x.i32, 0, 0), status);
    for (uint32_t k = 0; k < D.probes.size(); ++k) {
      store(zero, probe_[k].value);
      store(zero, probe_[k].ok);
      for (LLVMValueRef t : probe_[k].tangent) store(zero, t);
    }
    store(x.ci32(0), passes);
    LLVMBuildStore(b, x.ci64(0), steps_);
    if (point() && !ss() && !noise_ &&
        m.numStates != 0) {  // the history of each ddt: kept unless this evaluation passes the site
      copy(next, H_, prev, H_, m.numStates);
      storeAt(one, next, H_ + m.numStates);  // "a point was accepted": true once this one is
    }
    LLVMBasicBlockRef pass = block("pass");
    LLVMBuildBr(b, pass);
    // Every pass starts from nothing contributed and the memory variables as the last
    // accepted point left them, their derivatives zero.
    LLVMPositionBuilderAtEnd(b, pass);
    clearOutputs();
    if (carriedCells() != 0) copy(memory, 0, prev, 0, carriedCells());
    if (carriedCells() != M) clear(memory, carriedCells(), M - carriedCells());
    if (lenCells_ != 0) copy(memLen_, 0, prev, lenBase_, lenCells_);
    for (const MemVar& mv : mem_)
      if (mv.tangents)
        LLVMBuildMemSet(b, mv.tangents, LLVMConstInt(x.i8, 0, 0), x.ci64(8ull * std::max(W_, 1u) * mv.count * mv.deps),
                        8);
    for (Sum& s : branch_) {
      store(zero, s.mode);
      if (s.live) store(zero, s.live);
      store(zero, s.value);
      s.cells([&](LLVMValueRef t, bool vector) {
        if (t) LLVMBuildStore(b, vector ? zeros() : zero, t);
      });
    }
    for (Sum& s : sum_) {
      store(zero, s.value);
      s.cells([&](LLVMValueRef t, bool vector) {
        if (t) LLVMBuildStore(b, vector ? zeros() : zero, t);
      });
    }
    if (needsEnv_) {
      // Every operator site starts from the accepted point; requests are per evaluation.
      for (uint32_t site : opSites_) {
        runtime("vams_op_state_copy", x.voidTy, {opState(opNext, site), opState(opAcc, site)});
        LLVMSetAlignment(
            LLVMBuildStore(b, LLVMConstInt(x.i8, 0, 0), bytes(opState(opNext, site), offsetof(vams_op_state, flags))),
            1);
      }
      if (part != Part::Observer &&
          (x.opt.emit != EmitKind::Osdi || !opSites_.empty())) {  // (an OSDI instance has them from its set-up)
        store(c(std::nan("")), bytes(env, offsetof(vams_env, retry_at)));
        store(c(INFINITY), bytes(env, offsetof(vams_env, breakpoint)));
      }
      // The context is begun by the first thing that uses it (useCtx): most evaluations have none.
      // What an earlier one left in it is cleared here.
      if ((usesCtx_ || tells_) && part != Part::Observer)
        whenCtxUsed([&] {
          runtime("vams_ctx_begin", x.voidTy, {ctx, step});
          LLVMSetAlignment(LLVMBuildStore(b, x.ci32(0), bytes(env, offsetof(vams_env, ctx_used))), 4);
        });
      if (tells_) LLVMSetAlignment(LLVMBuildStore(b, x.ci32(0), bytes(env, offsetof(vams_env, untold))), 4);
    }
    if (device_) {  // what the context forgets at vams_ctx_begin; that a $limit moved stays (vams_env.limited)
      store(LLVMBuildAnd(b, LLVMBuildLoad2(b, x.i32, effects_, ""), x.ci32(VAMS_STATUS_LIMITED), ""), effects_);
      store(c(INFINITY), bound_);
    }
    for (uint32_t i = 0; i < valSlot_.size(); ++i) {  // the interpreter's cells start at zero every pass
      if (!valSlot_[i]) continue;
      LLVMSetAlignment(LLVMBuildStore(b, valueType(i) == strTy ? stringConstant("") : zero, valSlot_[i]), 8);
      for (LLVMValueRef t : tanSlot_[i])
        if (t) LLVMBuildStore(b, W_ ? zeros() : zero, t);
    }
    std::vector<LLVMBasicBlockRef> first(body.blocks.size());
    for (size_t k = 0; k < body.blocks.size(); ++k) first[k] = block("b");
    finish_ = block("finish");
    last_.assign(body.blocks.size(), nullptr);
    LLVMBuildBr(b, first[0]);
    findTurned();

    for (uint32_t k = 0; k < body.blocks.size(); ++k) {
      const ir::Block& blk = body.blocks[k];
      LLVMPositionBuilderAtEnd(b, first[k]);
      bool terminated = false;
      uint32_t phiEnd = blk.first;
      while (phiEnd < blk.first + blk.count && body.insts[phiEnd].op == ir::kOpPhi) ++phiEnd;
      for (uint32_t i = blk.first; i < blk.first + blk.count && !terminated; ++i) {
        const ir::Inst& in = body.insts[i];
        if (i == phiEnd)
          for (uint32_t p = blk.first; p < phiEnd; ++p) {  // after the group of phis
            for (size_t u = 0; u < tan_[p].size(); ++u)
              if (isTurned(p, u)) tan_[p][u] = opposite(tan_[p][turned_[p][u]]);
            readCached(p), spillStore(p);
          }
        if (i >= phiEnd && readCached(i)) {
          if (domainChecks_ && domainChecked(in)) checkDomain(i, in);
          spillStore(i);
          continue;
        }
        switch (static_cast<AOp>(in.op)) {
          case AOp::Phi:
            if (!live_[i] || (plan && plan->cached(i))) break;
            val_[i] = LLVMBuildPhi(b, in.type == Type::String ? strTy : x.f64, "");
            if (W_)
              vectors(i, [&](uint32_t) { return LLVMBuildPhi(b, x.vec(W_), ""); });
            else if (tanNeeded_[i])
              for (size_t u = 0; u < D.dep[i].size(); ++u)
                tan_[i].push_back(isTurned(i, u) ? nullptr : LLVMBuildPhi(b, x.f64, ""));
            break;
          case AOp::Br:
            if (in.a <= k) backEdge(k, in.a);
            phiInputs(k, in.a);
            last_[k] = LLVMGetInsertBlock(b);
            LLVMBuildBr(b, first[in.a]);
            terminated = true;
            break;
          case AOp::CondBr: {
            if (in.b <= k || in.c <= k) backEdge(k, std::min(in.b, in.c));
            LLVMValueRef cond = in.b == in.c ? nullptr : truth(i, in.a);
            phiInputs(k, in.b);
            if (in.c != in.b) phiInputs(k, in.c);
            last_[k] = LLVMGetInsertBlock(b);
            if (!cond) {
              LLVMBuildBr(b, first[in.b]);  // one edge, so that a phi there has one input from here
            } else {
              LLVMValueRef br = LLVMBuildCondBr(b, cond, first[in.b], first[in.c]);
              if (plan && plan->likely[i]) x.weigh(br, plan->likely[i] == 1);
            }
            terminated = true;
            break;
          }
          case AOp::Ret:
            last_[k] = LLVMGetInsertBlock(b);
            LLVMBuildBr(b, finish_);
            terminated = true;
            break;
          default:
            if (!live_[i]) break;  // nothing this kernel computes reads it
            inst(i, in);
            spillStore(i);
            break;
        }
      }
      if (phiEnd == blk.first + blk.count && !terminated)
        for (uint32_t p = blk.first; p < phiEnd; ++p) readCached(p), spillStore(p);
      if (!terminated) {  // a block that runs off its end ends the evaluation
        last_[k] = LLVMGetInsertBlock(b);
        LLVMBuildBr(b, finish_);
      }
    }
    // The inputs of the phis, now that every value exists.
    for (uint32_t k = 0; k < body.blocks.size(); ++k) {
      const ir::Block& blk = body.blocks[k];
      for (uint32_t i = blk.first; i < blk.first + blk.count && body.insts[i].op == ir::kOpPhi; ++i) {
        const ir::Inst& in = body.insts[i];
        if (!live_[i] || (plan && plan->cached(i))) continue;
        for (int side = 0; side < 2; ++side) {
          uint32_t pred = blk.pred[side], source = side == 0 ? in.a : in.b;
          if (pred == kNone32 || (side == 1 && pred == blk.pred[0])) continue;
          LLVMBasicBlockRef from = last_[pred];
          if (!from) {
            fail(std::format("block {} has predecessor {}, which was not emitted", k, pred));
            continue;
          }
          auto pre = phiIn_.find({i, side});
          LLVMValueRef v = pre != phiIn_.end() ? pre->second[0] : value(i, source);
          LLVMAddIncoming(val_[i], &v, &from, 1);
          for (uint32_t g = 0; W_ && g < vec_[i].size(); ++g) {
            if (!vec_[i][g]) continue;
            LLVMValueRef t = pre != phiIn_.end() ? orZeros(pre->second[1 + g]) : orZeros(vectorOf(source, g));
            LLVMAddIncoming(vec_[i][g], &t, &from, 1);
          }
          for (size_t u = 0; u < tan_[i].size(); ++u) {
            if (isTurned(i, u)) continue;
            LLVMValueRef t = pre != phiIn_.end() ? pre->second[1 + u] : tangent(source, D.dep[i][u]);
            LLVMAddIncoming(tan_[i][u], &t, &from, 1);
          }
        }
      }
    }
    LLVMPositionBuilderAtEnd(b, finish_);
    finish(pass);
  }

  bool needsEnv() const { return needsEnv_; }
  bool usesCtx() const { return usesCtx_; }
  LLVMValueRef fn = nullptr;
  std::string error;  // a shape of AMIR this emitter does not expect (a compiler bug upstream)

 private:
  bool point() const { return v_ == Variant::Point || v_ == Variant::SmallSignal; }
  bool ss() const { return v_ == Variant::SmallSignal; }
  uint32_t cols() const { return ss() ? 2 * (U + 1) : U; }  // point form: Jacobian columns
  bool setup() const { return v_ == Variant::Setup; }
  bool reactive() const { return v_ == Variant::Nodes; }
  void fail(const std::string& why) {
    if (error.empty()) error = why;
  }
  LLVMBasicBlockRef block(const char* name) { return LLVMAppendBasicBlockInContext(x.c, fn, name); }

  // ---- memory -----------------------------------------------------------------------------------
  LLVMValueRef at(LLVMValueRef base, uint64_t element) {
    if (auto o = local_.find(base); o != local_.end() && o->second.at(element)) return o->second[element];
    return address(base, element);
  }
  LLVMValueRef address(LLVMValueRef base, uint64_t element) {
    if (element == 0 && !soa(base)) return base;  // `gep base, 0` is base
    LLVMValueRef index = x.ci64(element);
    if (soa(base)) index = LLVMBuildAdd(b, LLVMBuildMul(b, index, stride_, ""), lane_, "");
    return LLVMBuildGEP2(b, x.f64, base, &index, 1, "");
  }
  // In a lane kernel: one of the contract's arrays (a struct of arrays).
  bool soa(LLVMValueRef base) const {
    return lanes_ && base &&
           (base == X || base == P || base == RES || base == CHG || base == JR || base == JQ || base == prev ||
            base == next || base == cache);
  }
  // count elements one by one (a lane kernel's struct of arrays is not contiguous)
  template <typename F>
  void elements(uint64_t count, F&& each) {
    if (count <= 16) {
      for (uint64_t k = 0; k < count; ++k) each(x.ci64(k));
      return;
    }
    LLVMBasicBlockRef from = LLVMGetInsertBlock(b), loop = block("elements"), after = block("elements.done");
    LLVMBuildBr(b, loop);
    LLVMPositionBuilderAtEnd(b, loop);
    LLVMValueRef k = LLVMBuildPhi(b, x.i64, "k");
    each(k);
    LLVMValueRef k1 = LLVMBuildAdd(b, k, x.ci64(1), ""), zero64 = x.ci64(0);
    LLVMBasicBlockRef end = LLVMGetInsertBlock(b);
    LLVMAddIncoming(k, &zero64, &from, 1);
    LLVMAddIncoming(k, &k1, &end, 1);
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, k1, x.ci64(count), ""), loop, after);
    LLVMPositionBuilderAtEnd(b, after);
  }
  LLVMValueRef element(LLVMValueRef base, uint64_t first, LLVMValueRef k) {
    LLVMValueRef index = LLVMBuildAdd(b, x.ci64(first), k, "");
    if (soa(base)) index = LLVMBuildAdd(b, LLVMBuildMul(b, index, stride_, ""), lane_, "");
    return LLVMBuildGEP2(b, x.f64, base, &index, 1, "");
  }
  LLVMValueRef atDynamic(LLVMValueRef base, LLVMValueRef index) { return LLVMBuildGEP2(b, x.f64, base, &index, 1, ""); }
  LLVMValueRef aligned(LLVMValueRef access) {
    LLVMSetAlignment(access, 8);
    return access;
  }
  LLVMValueRef load(LLVMValueRef ptr) { return aligned(LLVMBuildLoad2(b, x.f64, ptr, "")); }
  LLVMValueRef loadAt(LLVMValueRef base, uint64_t element) { return load(at(base, element)); }
  void store(LLVMValueRef v, LLVMValueRef ptr) {
    LLVMSetAlignment(LLVMBuildStore(b, v, ptr), LLVMTypeOf(v) == x.i32 ? 4 : 8);
  }
  void storeAt(LLVMValueRef v, LLVMValueRef base, uint64_t element) { store(v, at(base, element)); }
  void copy(LLVMValueRef to, uint64_t toAt, LLVMValueRef from, uint64_t fromAt, uint64_t count) {
    if (count != 0 && (soa(to) || soa(from)))
      elements(count, [&](LLVMValueRef k) { store(load(element(from, fromAt, k)), element(to, toAt, k)); });
    else if (count != 0)
      LLVMBuildMemCpy(b, at(to, toAt), 8, at(from, fromAt), 8, x.ci64(8 * count));
  }
  void clear(LLVMValueRef base, uint64_t first, uint64_t count) {
    if (local_.contains(base)) {
      for (uint64_t k = first; k < first + count; ++k) store(zero, at(base, k));
      return;
    }
    if (count != 0 && soa(base))
      elements(count, [&](LLVMValueRef k) { store(zero, element(base, first, k)); });
    else if (count != 0)
      LLVMBuildMemSet(b, at(base, first), LLVMConstInt(x.i8, 0, 0), x.ci64(8 * count), 8);
  }
  LLVMValueRef slot() { return LLVMBuildAlloca(b, x.f64, ""); }
  // An alloca at the top of the entry block, from anywhere: one per call site, so that
  // SROA turns each into registers; one shared buffer with thousands of stores makes
  // InstCombine quadratic on a module flattened from a large hierarchy.
  // A call site's buffer of `count` elements: its own entry alloca, or in a large body
  // (unoptimised: no SROA, and thousands of allocas would make a huge frame) one buffer
  // per kind shared by every site, each consuming it at once.
  enum Buf { BufNums, BufStrs, BufArgs, BufPartials, BufNames, BufCount };
  LLVMValueRef buffer(Buf kind, LLVMTypeRef elem, uint64_t count, const char* name) {
    if (!unwieldy(m)) return entryAlloca(LLVMArrayType2(elem, count), name);
    if (!shared_[kind]) {
      uint64_t most = 2;
      for (const ir::Inst& in : body.insts) {
        AOp op = static_cast<AOp>(in.op);
        if (op != AOp::CallOp && op != AOp::CallN && op != AOp::SysTask) continue;
        uint64_t k = 0;
        for (uint32_t c = in.b; c != kNone32 && c < body.insts.size(); c = body.insts[c].b) ++k;
        most = std::max(most, k);
      }
      shared_[kind] = entryAlloca(LLVMArrayType2(elem, most), name);
    }
    return shared_[kind];
  }
  LLVMValueRef entryAlloca(LLVMTypeRef ty, const char* name) {
    LLVMBuilderRef eb = LLVMCreateBuilderInContext(x.c);
    LLVMPositionBuilderBefore(eb, LLVMGetFirstInstruction(entry_));
    LLVMValueRef a = LLVMBuildAlloca(eb, ty, name);
    LLVMDisposeBuilder(eb);
    return a;
  }
  // *ptr += v, or -= v (the interpreter's `+= sign * v` with sign = +1 or -1)
  void add(LLVMValueRef ptr, LLVMValueRef v, bool negative) {
    LLVMValueRef old = load(ptr);
    store(negative ? fsub(old, v) : fadd(old, v), ptr);
  }

  // Locals of the evaluation, all in the entry block: LLVM keeps them in registers.
  struct Sum {
    LLVMValueRef mode = nullptr, value = nullptr, ok = nullptr;
    LLVMValueRef live =
        nullptr;  // 1 once a potential source got something else than a constant 0 V (only where flow_mode is wanted)
    std::vector<LLVMValueRef> tangent;  // parallel to the dependence set
    // A branch equation's: with tangents in vectors, per group in place of `tangent`; the charge of the
    // folded ddt values, its tangents likewise (parallel to CfgDeps::branchQ, or per group).
    std::vector<LLVMValueRef> groups, qTangent, qGroups;
    LLVMValueRef charge = nullptr;
    template <class F>
    void cells(F&& f) const {
      if (charge) f(charge, false);
      for (LLVMValueRef t : tangent) f(t, false);
      for (LLVMValueRef t : qTangent) f(t, false);
      for (LLVMValueRef t : groups) f(t, true);
      for (LLVMValueRef t : qGroups) f(t, true);
    }
  };
  struct MemVar {
    uint32_t first = 0, count = 0, deps = 0;
    LLVMValueRef tangents = nullptr;  // [count][deps]; with tangents in vectors: of vectors, one per entry of `groups`
    std::vector<uint32_t> groups;
  };
  void allocate() {
    valSlot_.assign(body.insts.size(), nullptr);
    tanSlot_.assign(body.insts.size(), {});
    for (uint32_t i = 0; i < body.insts.size(); ++i) {
      if (!spilled_[i]) continue;
      valSlot_[i] = LLVMBuildAlloca(b, valueType(i), "spill");
      for (uint32_t g = 0; g < groups_ && W_ && tanNeeded_[i]; ++g)
        tanSlot_[i].push_back(inGroup(D.dep[i], g) ? LLVMBuildAlloca(b, x.vec(W_), "spill") : nullptr);
      for (size_t k = 0; k < D.dep[i].size() && !W_ && tanNeeded_[i]; ++k) tanSlot_[i].push_back(slot());
    }
    status = LLVMBuildAlloca(b, x.i32, "status");
    passes = LLVMBuildAlloca(b, x.i32, "passes");
    steps_ = LLVMBuildAlloca(b, x.i64, "steps");
    if (!point() && !setup()) {
      auto array = [&](uint64_t n, const char* label) {
        return n ? LLVMBuildAlloca(b, LLVMArrayType2(x.f64, n), label) : nullptr;
      };
      if (D.numLimits) {
        limRhs_ = array(U, "lim_rhs");
        if (reactive()) limQ_ = array(U, "lim_rhs_q");
        for (uint32_t k = 0; k < D.numLimits; ++k) delta_.push_back(slot());
      }
      if (part != Part::Lean) noiseBuf_ = array(3 * T_->noise.size(), "noise");
      if (D.numDyn) {
        dynCoef_ = array(uint64_t(U) * D.numDyn, "dyn_coef");
        dynSite_ = array(2 * D.numDyn, "dyn_site");
        dynDx_ = array(T_->dyn.size(), "dyn_dx");
      }
      acBuf_ = array(3 * T_->ac.size(), "ac");
      if (!classKernel) flowBuf_ = array(D.flows, "flow_mode");
    }
    if (M != 0) memory = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, M), "memory");
    if (!setup()) {
      lenCells_ = stringCellsOf(m);
      lenOf_ = stringCellOf(m);
      lenBase_ = M;  // both forms: the memory cells, the strings' lengths, then (point form) the ddt history
      if (lenCells_) memLen_ = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, lenCells_), "memory_lengths");
    }
    for (uint32_t v = 0; v < m.memory.size(); ++v) {
      MemVar mv{m.memory[v].first, m.memory[v].count, static_cast<uint32_t>(D.memDep[v].size()), nullptr, {}};
      if (W_) {
        for (uint32_t g = 0; g < groups_; ++g)
          if (inGroup(D.memDep[v], g)) mv.groups.push_back(g);
        mv.deps = static_cast<uint32_t>(mv.groups.size());
      }
      if (mv.deps != 0)
        mv.tangents =
            LLVMBuildAlloca(b, LLVMArrayType2(W_ ? x.vec(W_) : x.f64, uint64_t(mv.count) * mv.deps), "dmemory");
      mem_.push_back(mv);
    }
    auto sum = [&](const Set& deps, bool withMode) {
      Sum s;
      if (withMode) s.mode = slot();
      if (withMode && flowBuf_) s.live = slot();
      s.value = slot();
      for (size_t u = 0; u < deps.size(); ++u) s.tangent.push_back(slot());
      return s;
    };
    auto groupsOf = [&](const Set& deps, std::vector<LLVMValueRef>& to) {
      for (uint32_t g = 0; g < groups_; ++g)
        to.push_back(inGroup(deps, g) ? LLVMBuildAlloca(b, x.vec(W_), "branch") : nullptr);
    };
    for (uint32_t k = 0; k < D.flows; ++k) {
      Sum s = sum(W_ ? Set{} : D.branchDep[k], true);
      if (W_) groupsOf(D.branchDep[k], s.groups);
      if (reactive() && D.branchHasQ[k]) {
        s.charge = slot();
        if (W_) groupsOf(D.branchQ[k], s.qGroups);
        for (size_t u = 0; u < D.branchQ[k].size() && !W_; ++u) s.qTangent.push_back(slot());
      }
      branch_.push_back(std::move(s));
    }
    for (uint32_t k = 0; k < D.probes.size(); ++k) {
      probe_.push_back(sum(D.probeDep[k], false));
      probe_.back().ok = slot();
      const bool vectors = W_ && D.late[k];
      sum_.push_back(sum(vectors ? Set{} : D.probeDep[k], false));
      if (vectors) groupsOf(D.probeDep[k], sum_.back().groups);
    }
  }

  // ---- outputs ----------------------------------------------------------------------------------
  // Point: residual[U], jacobian[U * U] dense. Nodes: RES and CHG of every node, JR / JQ
  // of the entries that have the part.
  void clearOutputs() {
    if (setup() || (noise_ && D.probes.empty())) return;  // (eval_noise answers with its sums alone)
    clear(RES, 0, U);
    if (limRhs_) clear(limRhs_, 0, U);
    if (limQ_) clear(limQ_, 0, U);
    for (LLVMValueRef d : delta_) store(zero, d);
    if (noiseBuf_) clear(noiseBuf_, 0, 3 * T_->noise.size());
    if (acBuf_) clear(acBuf_, 0, 3 * T_->ac.size());
    if (dynCoef_) clear(dynCoef_, 0, uint64_t(U) * D.numDyn);
    if (dynSite_) clear(dynSite_, 0, 2 * D.numDyn);
    if (dynDx_) clear(dynDx_, 0, T_->dyn.size());
    if (point()) {
      clear(JR, 0, uint64_t(U) * cols());
      return;
    }
    if (reactive()) clear(CHG, 0, U);
    if (W_) {
      rowsWritten_ = false;
      for (LLVMValueRef r : rowJ_) LLVMBuildStore(b, zeros(), r);
      for (LLVMValueRef r : rowQ_) LLVMBuildStore(b, zeros(), r);
      return;
    }
    for (uint32_t k = 0; k < T_->entries.size(); ++k) {
      if (T_->entries[k].resist) storeAt(zero, JR, k);
      if (reactive() && T_->entries[k].react) storeAt(zero, JQ, T_->reactAt(k));
    }
  }
  // What a lane kernel adds up stays in locals until the end: LLVM does not know that two columns of a batch are
  // different memory (the stride is a parameter), so every term of a sum in an array would be loaded and stored. Not in a
  // long model (kManySums).
  std::unordered_map<LLVMValueRef, std::vector<LLVMValueRef>>
      local_;  // per output array: an alloca per element, null: there is none
  void localOutputs() {
    if (!lanes_ || (bodySize(m) > kManySums && !classKernel)) return;
    for (LLVMValueRef base : {RES, CHG})
      for (uint32_t k = 0; base && k < U; ++k) local_[base].push_back(slot());
    for (LLVMValueRef base : {JR, JQ})
      if (base) local_[base].assign(T_->entries.size(), nullptr);
    for (uint32_t k = 0; k < T_->entries.size(); ++k) {
      if (T_->entries[k].resist) local_[JR][k] = slot();
      if (JQ && T_->entries[k].react) local_[JQ][T_->reactAt(k)] = slot();
    }
  }
  void writeOutputs() {
    for (LLVMValueRef base : {RES, CHG, JR, JQ}) {
      auto o = local_.find(base);
      if (!base || o == local_.end() || (!matrix && (base == JR || base == JQ))) continue;
      for (uint64_t k = 0; k < o->second.size(); ++k)
        if (o->second[k] && !(classKernel && ((base == RES && !T_->resist[k]) || (base == CHG && !T_->react[k]))))
          store(load(o->second[k]), address(base, k));
    }
    if (point() || W_ || !plan || !matrix) return;
    for (uint32_t e = 0; e < T_->entries.size() && !plan->entries.empty(); ++e)  // what the set-up knows of the matrix
      for (bool react : {false, true})
        if (const SetupPlan::Entry* known = cardEntryOf(react, T_->entries[e]); known && (!react || JQ)) {
          const bool turned = known->turned != kNone32;
          const auto [base, element] = cellOf(turned ? plan->entries[known->turned].cell : known->cell);
          LLVMValueRef v = loadAt(base, element);
          store(turned ? fsub(zero, v) : v, address(react ? JQ : JR, react ? T_->reactAt(e) : e));
        }
  }
  LLVMValueRef jacobian(uint32_t row, uint32_t col) {
    if (point()) return at(JR, uint64_t(row) * cols() + col);
    uint32_t k = entryOf(row, col);
    if (k == kNone32 || !T_->entries[k].resist) {
      fail(std::format("no resistive Jacobian entry ({}, {}) in the pattern", row, col));
      return nullptr;
    }
    return at(JR, k);
  }
  uint32_t entryOf(uint32_t row, uint32_t col) const {
    const auto begin = T_->entries.begin(), middle = T_->split() ? begin + T_->dense : T_->entries.end();
    for (const auto& [from, to] : {std::pair(begin, middle), std::pair(middle, T_->entries.end())})  // each sorted
      if (auto it = std::lower_bound(
              from, to, std::pair{row, col},
              [](const NodeEntry& e, const std::pair<uint32_t, uint32_t>& at) { return std::pair{e.row, e.col} < at; });
          it != to && it->row == row && it->col == col)
        return static_cast<uint32_t>(it - begin);
    return kNone32;
  }
  void addJacobian(uint32_t row, uint32_t col, LLVMValueRef v, bool negative) {
    if (!point() && D.isAux(col)) return auxRow(row, kNone32, col, v, negative);
    if (W_ && !rowsWritten_)
      return addRow(rowJ_, row, place_[col] / W_, LLVMBuildInsertElement(b, zeros(), v, x.ci32(place_[col] % W_), ""),
                    negative);
    if (LLVMValueRef p = jacobian(row, col)) add(p, v, negative);
  }
  // A row's (or a branch's, rows pos and neg) tangent along auxiliary column `col`: a
  // $limit's adds t * (lim - access) to the limiting right-hand side of the rows; a noise
  // or AC call's is the coefficient of its source on these rows.
  void auxRow(uint32_t pos, uint32_t neg, uint32_t col, LLVMValueRef t, bool negative) {
    const CfgDeps::AuxCol& a = D.auxCol(col);
    if (a.kind == CfgDeps::Aux::Limit) {
      if (!limRhs_) return;
      LLVMValueRef v = fmul(t, load(delta_[a.index]));
      if (pos != kNone32 && pos < U) add(at(limRhs_, pos), v, negative);
      if (neg != kNone32 && neg < U) add(at(limRhs_, neg), v, !negative);
      return;
    }
    if (a.kind == CfgDeps::Aux::Dyn) {  // dRES[row] / d(delayed value)
      if (!dynCoef_) return;
      if (pos != kNone32 && pos < U) add(at(dynCoef_, uint64_t(pos) * D.numDyn + a.index), t, negative);
      if (neg != kNone32 && neg < U) add(at(dynCoef_, uint64_t(neg) * D.numDyn + a.index), t, !negative);
      return;
    }
    const auto& list = a.kind == CfgDeps::Aux::Noise ? T_->noise : T_->ac;
    LLVMValueRef buf = a.kind == CfgDeps::Aux::Noise ? noiseBuf_ : acBuf_;
    bool reversed = false;
    uint32_t k = findSource(list, a.index, pos, neg, &reversed);
    if (k == kNone32 || !buf) {
      fail(std::format("no source for call {} on rows ({}, {})", a.inst, pos, neg));
      return;
    }
    add(at(buf, 3 * k), t, negative != reversed);
  }

  // ---- values and tangents ----------------------------------------------------------------------
  LLVMValueRef value(uint32_t user, uint32_t id) {
    if (storedBit(id)) return number(cachedBit(plan->slot[id]));
    if (id < spilled_.size() && spilled_[id]) return LLVMBuildLoad2(b, valueType(id), valSlot_[id], "");
    if (id >= val_.size() || !val_[id]) {
      fail(std::format("%{} uses %{} before it is defined in layout order", user, id));
      return zero;
    }
    return val_[id];
  }
  // The tangent of value `id` with respect to unknown `u`: zero (a constant) outside its
  // dependence set.
  LLVMValueRef tangent(uint32_t id, uint32_t u) {
    if (id >= tan_.size()) return zero;
    const Set& d = D.dep[id];
    auto it = std::ranges::lower_bound(d, u);
    if (it == d.end() || *it != u) return zero;
    size_t k = static_cast<size_t>(it - d.begin());
    if (!tanNeeded_[id]) {  // the liveness analysis missed a reader of this tangent (a bug in it)
      fail(std::format("the tangent of %{} is read but was not marked as needed", id));
      return zero;
    }
    if (W_) return lane(vectorOf(id, place_[u] / W_), u);
    if (spilled_[id]) return load(tanSlot_[id][k]);
    return k < tan_[id].size() && tan_[id][k] ? tan_[id][k] : zero;
  }

  // ---- tangents in vectors ------------------------------------------------------------------------
  // One instance's kernel: the same operation goes along every unknown, so a value's tangent is one
  // vector (or a few) with a lane per unknown, in the same lane for every value: no shuffles between
  // operations. A lane outside a value's dependence set holds 0 and stays 0 (`scaled`), so the numbers are
  // those of the scalar form (a zero's sign aside, which no output keeps: every sum starts at +0).
  // Only values and unknowns that go together share vectors; W_ = 0: scalars (a lane kernel's vectors are its
  // instances, the point form is the interpreter's).
  LLVMValueRef lane(LLVMValueRef v, uint32_t u) {
    return v ? LLVMBuildExtractElement(b, v, x.ci32(place_[u] % W_), "") : zero;
  }
  LLVMValueRef zeros() const { return LLVMConstNull(x.vec(W_)); }
  LLVMValueRef orZeros(LLVMValueRef v) const { return v ? v : zeros(); }
  // The tangent of `id` along the unknowns of group g; null: 0.
  LLVMValueRef vectorOf(uint32_t id, uint32_t g) {
    if (id >= tan_.size() || !inGroup(D.dep[id], g)) return nullptr;
    if (!tanNeeded_[id]) {
      fail(std::format("the tangent of %{} is read but was not marked as needed", id));
      return nullptr;
    }
    if (spilled_[id]) return loadVector(tanSlot_[id][g]);
    return g < vec_[id].size() ? vec_[id][g] : nullptr;
  }
  bool inGroup(const Set& d, uint32_t g) const {
    return std::ranges::any_of(d, [&](uint32_t u) { return place_[u] / W_ == g; });
  }
  template <class F>
  LLVMValueRef gathered(const Set& d, uint32_t g, F&& scalar) {
    LLVMValueRef v = nullptr;
    for (size_t k = 0; k < d.size(); ++k)
      if (place_[d[k]] / W_ == g) v = LLVMBuildInsertElement(b, orZeros(v), scalar(k), x.ci32(place_[d[k]] % W_), "");
    return v;
  }
  // make(g): group g's vector, or null for 0
  template <class F>
  void vectors(uint32_t i, F&& make) {
    vec_[i].assign(groups_, nullptr);
    if (!tanNeeded_[i]) return;
    for (uint32_t g = 0; g < groups_; ++g)
      if (inGroup(D.dep[i], g)) vec_[i][g] = make(g);
  }
  // tan_[i], computed one by one, as vectors
  void seal(uint32_t i) {
    if (!W_ || tan_[i].empty()) return;
    std::vector<LLVMValueRef> t = std::move(tan_[i]);
    tan_[i].clear();
    vectors(i, [&](uint32_t g) {
      return gathered(D.dep[i], g, [&](size_t k) { return k < t.size() && t[k] ? t[k] : zero; });
    });
  }
  LLVMValueRef scaledVector(LLVMValueRef k, LLVMValueRef t, bool finite) {  // `scaled`, lane by lane
    if (!t) return nullptr;
    if (finite && k == one) return t;
    LLVMValueRef p = fmul(splatOf(k), t);
    return finite ? p : LLVMBuildSelect(b, LLVMBuildFCmp(b, LLVMRealOEQ, t, zeros(), ""), zeros(), p, "");
  }
  // A partial scales a vector per operand and group: one splat per block.
  std::unordered_map<LLVMValueRef, std::pair<LLVMBasicBlockRef, LLVMValueRef>> splats_;
  LLVMValueRef splatOf(LLVMValueRef k) {
    if (LLVMIsConstant(k)) return x.splat(k, W_);
    auto& [at, v] = splats_[k];
    LLVMBasicBlockRef here = LLVMGetInsertBlock(b);
    if (at != here) at = here, v = x.splat(k, W_);
    return v;
  }
  LLVMValueRef addVector(LLVMValueRef a, LLVMValueRef c, bool minus = false) {
    if (!c) return a;
    if (!a) return minus ? fneg(c) : c;
    return minus ? fsub(a, c) : fadd(a, c);
  }
  // Which unknowns share a vector: all of them if they fit, else those most values depend on together.
  void chooseTangentLanes() {
    W_ = 0;
    if (point() || setup() || lanes_ || device_ || noise_ || unwieldy(m)) return;
    if (const char* off = std::getenv("VAMSC_TANGENT_LANES"); off && off[0] == '0') return;  // measurement switch
    const uint32_t cols = D.unknowns + static_cast<uint32_t>(D.aux.size());
    std::vector<uint32_t> uses(cols, 0);
    uint64_t scalars = 0;
    for (uint32_t i = 0; i < body.insts.size(); ++i) {
      if (!live_[i] || !tanNeeded_[i] || (plan && plan->cached(i) && !plan->isWarm(i))) continue;
      for (uint32_t u : D.dep[i]) ++uses[u];
      scalars += D.dep[i].size();
    }
    std::vector<uint32_t> present;
    for (uint32_t u = 0; u < cols; ++u)
      if (uses[u]) present.push_back(u);
    if (present.size() < 2 || present.size() > 256) return;
    // Four lanes also where eight would do: a compact model has 4 to 10 unknowns, so a 512-bit vector is half
    // empty and costs its two ports whole (PSP103 2.25 us an iterate against 3.0, HICUM 0.86 / 1.05).
    unsigned w = std::min(4u, x.target.vectorWidth);
    while (w > 2 && w / 2 >= present.size()) w /= 2;
    if (w < 2) return;
    std::vector<std::vector<uint32_t>> members;
    if (present.size() <= w) {
      members.push_back(present);
    } else {
      std::vector<uint32_t> index(cols, kNone32);
      for (uint32_t k = 0; k < present.size(); ++k) index[present[k]] = k;
      const size_t n = present.size();
      std::vector<uint32_t> together(n * n, 0);
      for (uint32_t i = 0; i < body.insts.size(); ++i) {
        if (!live_[i] || !tanNeeded_[i]) continue;
        for (uint32_t u : D.dep[i])
          for (uint32_t v : D.dep[i]) ++together[size_t(index[u]) * n + index[v]];
      }
      std::vector<uint8_t> taken(n, 0);
      for (size_t left = n; left != 0;) {
        size_t first = n;
        for (size_t k = 0; k < n; ++k)
          if (!taken[k] && (first == n || together[k * n + k] > together[first * n + first])) first = k;
        std::vector<size_t> own{first};
        taken[first] = 1, --left;
        while (own.size() < w && left != 0) {
          size_t best = n;
          uint64_t most = 0;
          for (size_t k = 0; k < n; ++k) {
            uint64_t sum = 0;
            for (size_t o : own) sum += together[k * n + o];
            if (!taken[k] && (best == n || sum > most)) best = k, most = sum;
          }
          own.push_back(best), taken[best] = 1, --left;
        }
        std::ranges::sort(own);
        std::vector<uint32_t> list;
        for (size_t k : own) list.push_back(present[k]);
        members.push_back(std::move(list));
      }
    }
    place_.assign(cols, 0);
    for (size_t g = 0; g < members.size(); ++g)
      for (size_t k = 0; k < members[g].size(); ++k) place_[members[g][k]] = static_cast<uint32_t>(g * w + k);
    W_ = w;
    used_.assign(cols, 0);
    for (uint32_t u : present) used_[u] = 1;
    for (uint32_t u = 0; u < T_->size() && u < cols;
         ++u)  // what the kernel itself adds to a row (a branch's flow, an implicit unknown) needs a lane too
      if (!used_[u] && !(u >= D.nets && D.isDirect(u - D.nets))) {
        size_t g = 0;
        while (g < members.size() && members[g].size() == w) ++g;
        if (g == members.size()) members.emplace_back();
        place_[u] = static_cast<uint32_t>(g * w + members[g].size());
        members[g].push_back(u), used_[u] = 1;
      }
    uint64_t vectors = 0;
    for (uint32_t i = 0; i < body.insts.size(); ++i) {
      if (!live_[i] || !tanNeeded_[i] || (plan && plan->cached(i))) continue;
      for (uint32_t g = 0; g < members.size(); ++g) vectors += inGroup(D.dep[i], g);
    }
    groups_ = static_cast<uint32_t>(members.size());
    if (scalars * 10 < vectors * 18)
      W_ = 0;  // too few unknowns per value: what a vector saves goes into the moves in and out
    if (W_) vec_.assign(body.insts.size(), {});
  }
  // The rows of dI/dV and dQ/dV: sums in vectors, written to the entries at the end.
  void allocateRows() {
    if (!W_) return;
    auto rows = [&](std::vector<LLVMValueRef>& to) {
      to.assign(size_t(T_->size()) * groups_, nullptr);
      for (LLVMValueRef& r : to) r = LLVMBuildAlloca(b, x.vec(W_), "row");
    };
    rows(rowJ_);
    if (reactive()) rows(rowQ_);
  }
  LLVMValueRef loadVector(LLVMValueRef ptr) { return LLVMBuildLoad2(b, x.vec(W_), ptr, ""); }
  void addRow(std::vector<LLVMValueRef>& rows, uint32_t row, uint32_t g, LLVMValueRef v, bool negative) {
    if (!v) return;
    LLVMValueRef to = rows[size_t(row) * groups_ + g], old = loadVector(to);
    LLVMBuildStore(b, negative ? fsub(old, v) : fadd(old, v), to);
  }
  // Consecutive entries of a row whose unknowns are lanes of one vector go out together.
  void writeRows() {
    if (!W_) return;
    rowsWritten_ = true;
    auto write = [&](uint32_t from, uint32_t end, std::vector<LLVMValueRef>& rows, LLVMValueRef to, auto&& wanted,
                     auto&& place) {
      for (uint32_t e = from; e < end;) {
        const NodeEntry& first = T_->entries[e];
        if (!wanted(first)) {
          ++e;
          continue;
        }
        if (const SetupPlan::Entry* known =
                cardEntryOf(to == JQ, first)) {  // numbers of the set-up: neighbours together
          uint32_t n = 1;
          for (; n < W_ && e + n < end && wanted(T_->entries[e + n]); ++n)
            if (const SetupPlan::Entry* next = cardEntryOf(to == JQ, T_->entries[e + n]);
                !next || next->cell != known->cell + n)
              break;
          n = std::bit_floor(n);
          const auto [base, element] = cellOf(known->cell);
          LLVMSetAlignment(
              LLVMBuildStore(b, aligned(LLVMBuildLoad2(b, x.vec(n), at(base, element), "")), at(to, place(e))), 8);
          e += n;
          continue;
        }
        const bool known = first.col < place_.size() && usesPlace(first.col);
        if (!known) {  // no value's tangent has this unknown
          storeAt(zero, to, place(e++));
          continue;
        }
        const uint32_t g = place_[first.col] / W_;
        uint32_t n = 1;
        while (n < W_ && e + n < end) {
          const NodeEntry& next = T_->entries[e + n];
          if (next.row != first.row || !wanted(next) || !usesPlace(next.col) || place_[next.col] / W_ != g) break;
          ++n;
        }
        while (n & (n - 1)) n &= n - 1;  // 1, 2, 4 or 8 at a time
        LLVMValueRef v = loadVector(rows[size_t(first.row) * groups_ + g]);
        if (n == 1) {
          storeAt(LLVMBuildExtractElement(b, v, x.ci32(place_[first.col] % W_), ""), to, place(e));
        } else {
          std::vector<LLVMValueRef> lanes;
          for (uint32_t k = 0; k < n; ++k) lanes.push_back(x.ci32(place_[T_->entries[e + k].col] % W_));
          LLVMSetAlignment(
              LLVMBuildStore(
                  b, LLVMBuildShuffleVector(b, v, LLVMGetPoison(x.vec(W_)), LLVMConstVector(lanes.data(), n), ""),
                  at(to, place(e))),
              8);
        }
        e += n;
      }
    };
    auto group = [&](uint32_t from, uint32_t end) {
      write(from, end, rowJ_, JR, [](const NodeEntry& e) { return e.resist; }, [](uint32_t e) { return e; });
      if (reactive())
        write(
            from, end, rowQ_, JQ, [](const NodeEntry& e) { return e.react; },
            [&](uint32_t e) { return T_->reactAt(e); });
    };
    const uint32_t all = static_cast<uint32_t>(T_->entries.size());
    if (!T_->split()) return group(0, all);
    group(0, T_->dense);
    LLVMBasicBlockRef rest = block("rest"),
                      written =
                          block("written");  // the entries most cards make 0: they were 0 when the instance was set up
    x.weigh(LLVMBuildCondBr(b, cachedBit(T_->narrowBit), written, rest), true);
    LLVMPositionBuilderAtEnd(b, rest);
    group(T_->dense, all);
    LLVMBuildBr(b, written);
    LLVMPositionBuilderAtEnd(b, written);
  }
  const SetupPlan::Entry* cardEntryOf(bool react, const NodeEntry& e) const {
    return plan ? plan->entry(react, e.row, e.col) : nullptr;
  }
  bool usesPlace(uint32_t u) const { return u < used_.size() && used_[u]; }
  LLVMTypeRef valueType(uint32_t id) const { return body.insts[id].type == Type::String ? strTy : x.f64; }

  // ---- values whose definition does not dominate a use ----------------------------------------
  // The interpreter keeps one cell per instruction (zero at the start of a pass) and reads
  // what the last execution left, so lowering may read a value where its definition does
  // not dominate the read (a short-circuit operand, a value of a loop's previous turn). Such
  // a value lives in a stack slot, written where it is defined and read where it is used.
  void computeSpills() {
    const uint32_t nb = static_cast<uint32_t>(body.blocks.size()), n = static_cast<uint32_t>(body.insts.size());
    std::vector<uint32_t> blockOf(n, 0);
    for (uint32_t k = 0; k < nb; ++k)
      for (uint32_t i = body.blocks[k].first; i < body.blocks[k].first + body.blocks[k].count; ++i) blockOf[i] = k;
    ir::Dominators dom(body, false);  // entry = block 0
    spilled_.assign(n, 0);
    auto use = [&](uint32_t def, uint32_t useBlock, uint32_t user) {
      if (def >= n || static_cast<AOp>(body.insts[def].op) == AOp::Const) return;
      uint32_t db = blockOf[def];
      if (!dom.dominates(db, useBlock) || (db == useBlock && user != kNone32 && def >= user)) spilled_[def] = 1;
    };
    for (uint32_t i = 0; i < n; ++i) {
      const ir::Inst& in = body.insts[i];
      const ir::OpInfo& oi = kAmirOps[in.op];
      if (!live_[i] || (plan && plan->cached(i) && !(domainChecks_ && domainChecked(in)))) continue;
      if (in.op == ir::kOpPhi) {
        const ir::Block& blk = body.blocks[blockOf[i]];
        if (blk.pred[0] != kNone32) use(in.a, blk.pred[0], kNone32);
        if (blk.pred[1] != kNone32) use(in.b, blk.pred[1], kNone32);
        continue;
      }
      auto isValue = [](ir::Operand k) {
        return k == ir::Operand::V || k == ir::Operand::O;
      };
      if (isValue(oi.a) && in.a != kNone32) use(in.a, blockOf[i], i);
      if (isValue(oi.b) && in.b != kNone32) use(in.b, blockOf[i], i);
      if (isValue(oi.c) && in.c != kNone32) use(in.c, blockOf[i], i);
    }
  }
  void spillStore(uint32_t i) {
    if (!spilled_[i] || !val_[i]) return;
    LLVMSetAlignment(LLVMBuildStore(b, val_[i], valSlot_[i]), 8);
    for (size_t k = 0; k < tanSlot_[i].size(); ++k) {  // per group, or per unknown
      if (!tanSlot_[i][k]) continue;
      const std::vector<LLVMValueRef>& of = W_ ? vec_[i] : tan_[i];
      LLVMBuildStore(b, k < of.size() && of[k] ? of[k] : W_ ? zeros() : zero, tanSlot_[i][k]);
    }
  }
  // Before the terminator of block `from`: the spilled inputs its successors' phis take from it.
  void phiInputs(uint32_t from, uint32_t to) {
    const ir::Block& blk = body.blocks[to];
    for (uint32_t i = blk.first; i < blk.first + blk.count && body.insts[i].op == ir::kOpPhi; ++i)
      for (int side = 0; side < 2; ++side) {
        uint32_t source = side == 0 ? body.insts[i].a : body.insts[i].b;
        if (blk.pred[side] != from || source >= spilled_.size() || !spilled_[source] || !live_[i] ||
            (plan && plan->cached(i)))
          continue;
        std::vector<LLVMValueRef> v{value(i, source)};
        if (W_)
          for (uint32_t g = 0; g < groups_; ++g)
            v.push_back(tanNeeded_[i] && inGroup(D.dep[i], g) ? vectorOf(source, g) : nullptr);
        else if (tanNeeded_[i])
          for (uint32_t u : D.dep[i]) v.push_back(tangent(source, u));
        phiIn_[{i, side}] = std::move(v);
      }
  }
  const Set& deps(uint32_t i) const { return D.dep[i]; }
  // Sets the tangents of `i`, one per unknown of its dependence set.
  // A value that reads the nets a and c through V(a, c) alone has d/dV(c) = -d/dV(a): per value and unknown it depends on, the
  // earlier one whose derivative this one's is with its sign turned, or kNone32. Rounding knows no sign, so the bits are those of the
  // derivative computed apart; but for a zero's sign, which the sums of the outputs lose (they start at +0): not with equations, whose
  // rows need not. For lanes: one instance has its derivatives in vectors, where a turned one costs nothing.
  std::vector<Set> turned_;
  bool isTurned(uint32_t i, size_t k) const {
    return !turned_.empty() && k < turned_[i].size() && turned_[i][k] != kNone32;
  }
  LLVMValueRef opposite(LLVMValueRef t) { return !t || isZero(t) ? t : fneg(t); }
  void findTurned() {
    if (!lanes_ || W_ || point() || D.flows || D.implicit) return;
    const uint32_t n = static_cast<uint32_t>(body.insts.size());
    turned_.assign(n, {});
    const auto isValue = [](ir::Operand k) {
      return k == ir::Operand::V || k == ir::Operand::O;
    };
    for (uint32_t i = 0; i < n; ++i) {
      const ir::Inst& in = body.insts[i];
      const Set& d = D.dep[i];
      if (d.size() < 2) continue;
      if (static_cast<AOp>(in.op) == AOp::Potential) {
        turned_[i] = {kNone32, 0};
        continue;
      }
      std::array<uint32_t, 3> from{};
      size_t count = 0;
      switch (static_cast<AOp>(in.op)) {
        case AOp::Phi:
        case AOp::Neg:
        case AOp::IntToReal:
        case AOp::Add:
        case AOp::Sub:
        case AOp::Mul:
        case AOp::Div:
        case AOp::Mod:
        case AOp::Pow:
        case AOp::Select:
        case AOp::Call: {
          const ir::OpInfo& oi = kAmirOps[in.op];
          for (const auto& [kind, v] : {std::pair(oi.a, in.a), std::pair(oi.b, in.b), std::pair(oi.c, in.c)})
            if (isValue(kind) && v < n &&
                !(static_cast<AOp>(in.op) == AOp::Select && v == in.a && v != in.b && v != in.c))
              from[count++] = v;
          break;
        }
        default: continue;
      }
      if (std::any_of(from.begin(), from.begin() + count, [&](uint32_t v) { return v >= i; })) continue;  // a loop
      const auto at = [&](uint32_t v, uint32_t u) {
        return std::ranges::lower_bound(D.dep[v], u);
      };
      turned_[i].assign(d.size(), kNone32);
      for (size_t k = 1; k < d.size(); ++k)
        for (size_t to = 0; to < k && turned_[i][k] == kNone32; ++to) {
          if (turned_[i][to] != kNone32) continue;
          bool all = true;
          for (size_t f = 0; f < count && all; ++f) {
            const Set& o = D.dep[from[f]];
            const auto a = at(from[f], d[to]), c = at(from[f], d[k]);
            const bool hasA = a != o.end() && *a == d[to], hasC = c != o.end() && *c == d[k];
            all = hasA == hasC &&
                  (!hasA || (!turned_[from[f]].empty() && turned_[from[f]][static_cast<size_t>(c - o.begin())] ==
                                                              static_cast<uint32_t>(a - o.begin())));
          }
          if (all) turned_[i][k] = static_cast<uint32_t>(to);
        }
    }
  }
  template <class F>
  void tangents(uint32_t i, F&& make) {
    tan_[i].clear();
    if (!tanNeeded_[i]) return;  // nothing reads a tangent of this value
    const Set& d = D.dep[i];
    for (size_t k = 0; k < d.size(); ++k)
      tan_[i].push_back(isTurned(i, k) ? opposite(tan_[i][turned_[i][k]]) : make(d[k]));
    seal(i);
  }
  LLVMValueRef truth(uint32_t user, uint32_t id) {  // C's `v != 0.0`; a 64-bit integer's bits not all 0
    if (storedBit(id)) return cachedBit(plan->slot[id]);
    if (isLong(id)) return LLVMBuildICmp(b, LLVMIntNE, longOf(value(user, id)), x.ci64(0), "");
    if (id < flag_.size() && flag_[id] && !spilled_[id]) return flag_[id];  // the i1 the 0.0/1.0 was made from
    return LLVMBuildFCmp(b, LLVMRealUNE, value(user, id), zero, "");
  }
  // Type::Long: the 64 bits of a two's complement integer in the double slot (base/int_semantics.h).
  bool isLong(uint32_t id) const { return id < body.insts.size() && body.insts[id].type == Type::Long; }
  LLVMValueRef longOf(LLVMValueRef slot) { return LLVMBuildBitCast(b, slot, x.i64, ""); }
  LLVMValueRef longSlot(LLVMValueRef v) { return LLVMBuildBitCast(b, v, x.f64, ""); }
  LLVMValueRef longFlag(LLVMValueRef flag) { return longSlot(LLVMBuildZExt(b, flag, x.i64, "")); }
  LLVMValueRef number(LLVMValueRef flag) { return LLVMBuildUIToFP(b, flag, x.f64, ""); }  // a C comparison as 0.0 / 1.0
  bool isZero(LLVMValueRef v) const { return LLVMIsAConstantFP(v) && LLVMIsNull(v); }
  // a + c or a - c of two tangents (or charges' tangents), one of which may be the constant 0. The sign of a zero is not
  // the interpreter's then; no output of the node form keeps it (every sum of the outputs starts at +0).
  LLVMValueRef plus(LLVMValueRef a, LLVMValueRef c, bool minus = false) {
    if (!point()) {
      if (isZero(c)) return a;
      if (isZero(a)) return minus ? fneg(c) : c;
    }
    return minus ? fsub(a, c) : fadd(a, c);
  }
  // d(out)/dx = ka * d(a)/dx [+ kb * d(c)/dx]: the interpreter's `lin`. fa, fb: ka (kb) is finite whenever
  // the value itself is (scaled()).
  void lin(uint32_t i, uint32_t a, LLVMValueRef ka, bool fa, uint32_t c = kNone32, LLVMValueRef kb = nullptr,
           bool fb = false) {
    if (W_)
      return vectors(i, [&](uint32_t g) {
        LLVMValueRef t = LLVMIsNull(ka) ? nullptr : scaledVector(ka, vectorOf(a, g), fa);
        return c == kNone32 || LLVMIsNull(kb) ? t : addVector(t, scaledVector(kb, vectorOf(c, g), fb));
      });
    tangents(i, [&](uint32_t u) {
      LLVMValueRef t = scaled(ka, tangent(a, u), fa);
      return c == kNone32 ? t : plus(t, scaled(kb, tangent(c, u), fb));
    });
  }
  // k * t, but 0 where t is 0 whatever k is: the interpreter keeps an infinite or NaN slope
  // out of a column the operand does not depend on. `finite`: a slope that is infinite or NaN only where the
  // value it belongs to is (a factor of a product, exp): then the evaluation is lost with or without the
  // test, which costs a mask per product and most of LLVM's time in instcombine. What it also did, a 0.0
  // for a -0.0, the sums the tangents end in do: they start from 0.0.
  LLVMValueRef scaled(LLVMValueRef k, LLVMValueRef t, bool finite = false) {
    {  // what LLVM would fold is not emitted in the first place (the same IEEE results)
      if (LLVMIsAConstantFP(t)) {
        LLVMBool lost = 0;
        double v = LLVMConstRealGetDouble(t, &lost);
        if (v == 0.0) return zero;      // t == 0: 0 whatever k is
        if (v == 1.0) return k;         // k * 1.0 is k
        if (v == v) return fmul(k, t);  // a non-zero constant: no test
      }
      if (finite) return k == one ? t : fmul(k, t);
      if (k == one)
        return LLVMBuildSelect(b, LLVMBuildFCmp(b, LLVMRealOEQ, t, zero, ""), zero, t,
                               "");  // 1.0 * t is t; -0.0 still becomes 0.0
    }
    return select(LLVMBuildFCmp(b, LLVMRealOEQ, t, zero, ""), zero, fmul(k, t));
  }
  // d(a / c) = (da - dc * v) * (1 / c), as autodiff.cpp has it: one division however many unknowns there are.
  // No test for a zero tangent: where 1 / c or v is infinite the value is lost anyway.
  void quotient(uint32_t i, uint32_t a, uint32_t c, LLVMValueRef v, LLVMValueRef y) {
    const uint32_t cell = plan && v_ != Variant::Cache ? plan->reciprocalOf(c) : kNone32;
    LLVMValueRef r = nullptr;
    if (cell == kNone32) {
      r = fdiv(one, y);
    } else {
      const auto [base, element] = cellOf(cell);
      r = loadAt(base, element);
    }
    if (W_)
      return vectors(i, [&](uint32_t g) -> LLVMValueRef {
        LLVMValueRef t = addVector(vectorOf(a, g), scaledVector(v, vectorOf(c, g), true), true);
        return t ? scaledVector(r, t, true) : nullptr;
      });
    tangents(i, [&](uint32_t u) {
      LLVMValueRef s = tangent(a, u), t = scaled(v, tangent(c, u), true);
      if (LLVMIsAConstantFP(t) && LLVMIsNull(t)) return scaled(r, s, true);
      return scaled(r, LLVMIsAConstantFP(s) && LLVMIsNull(s) ? fneg(t) : fsub(s, t), true);
    });
  }
  // a + c or a - c: no test for a zero tangent, as nothing is multiplied
  void sum(uint32_t i, uint32_t a, uint32_t c, bool minus) {
    if (W_) return vectors(i, [&](uint32_t g) { return addVector(vectorOf(a, g), vectorOf(c, g), minus); });
    tangents(i, [&](uint32_t u) {
      LLVMValueRef s = tangent(a, u), t = tangent(c, u);
      if (LLVMIsAConstantFP(t) && LLVMIsNull(t)) return s;
      if (LLVMIsAConstantFP(s) && LLVMIsNull(s)) return minus ? fneg(t) : t;
      return minus ? fsub(s, t) : fadd(s, t);
    });
  }
  void follow(uint32_t i, uint32_t a) {  // lin(i, a, 1.0): 1.0 * t is t
    if (W_) return vectors(i, [&](uint32_t g) { return vectorOf(a, g); });
    tangents(i, [&](uint32_t u) { return tangent(a, u); });
  }

  LLVMValueRef libm(const char* name, LLVMValueRef a, LLVMValueRef c = nullptr) {  // gm_ir.cpp
    static const bool kept = [] {                                                  // measurement switch
      const char* off = std::getenv("VAMSC_KEPT_MATH");
      return !(off && off[0] == '0');
    }();
    if (LLVMBool lost = 0;
        W_ && !lanes_ && kept && !(c && LLVMIsAConstantFP(c) && LLVMConstRealGetDouble(c, &lost) == 2.0))
      if (LLVMValueRef call = keptMath(x, name, a, c)) return call;
    return callMath(x, name, a, c, 1);
  }
  // The remainder of two 32-bit integers. By a literal it is an integer remainder, which LLVM turns into
  // shifts and multiplications. NaN (an earlier modulus by 0) stays; an integer has no -0, which fmod gives.
  LLVMValueRef intModulus(LLVMValueRef a, LLVMValueRef y) {
    LLVMBool lost = 0;
    const double d =
        LLVMIsAConstantFP(y) ? std::fabs(LLVMConstRealGetDouble(y, &lost)) : 0.0;  // the divisor's sign does not matter
    if (!(d >= 1.0 && d < 2147483648.0)) return LLVMBuildFAdd(b, libm("fmod", a, y), zero, "");
    LLVMValueRef number = LLVMBuildFCmp(b, LLVMRealORD, a, a, "");
    LLVMValueRef n = LLVMBuildFPToSI(b, LLVMBuildSelect(b, number, a, zero, ""), x.i32, "");
    LLVMValueRef rest = LLVMBuildSIToFP(b, LLVMBuildSRem(b, n, x.ci32(static_cast<uint64_t>(d)), ""), x.f64, "");
    return LLVMBuildSelect(b, number, rest, a, "");
  }
  LLVMValueRef intrinsic(const char* name, LLVMValueRef v) {
    LLVMTypeRef ty = x.f64;
    LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID(name, std::strlen(name)), &ty, 1);
    return x.fp(LLVMBuildCall2(b, LLVMFunctionType(ty, &ty, 1, 0), f, &v, 1, ""));
  }
  LLVMValueRef fdiv(LLVMValueRef a, LLVMValueRef c) { return x.fp(LLVMBuildFDiv(b, a, c, "")); }
  LLVMValueRef fmul(LLVMValueRef a, LLVMValueRef c) { return x.fp(LLVMBuildFMul(b, a, c, "")); }
  LLVMValueRef fadd(LLVMValueRef a, LLVMValueRef c) { return x.fp(LLVMBuildFAdd(b, a, c, "")); }
  LLVMValueRef fsub(LLVMValueRef a, LLVMValueRef c) { return x.fp(LLVMBuildFSub(b, a, c, "")); }
  LLVMValueRef fneg(LLVMValueRef a) { return x.fp(LLVMBuildFNeg(b, a, "")); }
  LLVMValueRef select(LLVMValueRef c, LLVMValueRef a, LLVMValueRef e) {
    if (a == e) return a;
    if (LLVMIsAConstantInt(c)) return LLVMConstIntGetZExtValue(c) != 0 ? a : e;
    return LLVMBuildSelect(b, c, a, e, "");
  }
  LLVMValueRef less(LLVMValueRef a, LLVMValueRef c) { return LLVMBuildFCmp(b, LLVMRealOLT, a, c, ""); }
  LLVMValueRef greater(LLVMValueRef a, LLVMValueRef c) { return LLVMBuildFCmp(b, LLVMRealOGT, a, c, ""); }
  LLVMValueRef c(double v) { return LLVMConstReal(x.f64, v); }
  // wrapInt32 (base/int_semantics.h): the low 32 bits of an integral value as a signed
  // number; not finite or beyond 64 bits: 0.
  LLVMValueRef wrap32(LLVMValueRef v) {
    LLVMValueRef fits = LLVMBuildFCmp(b, LLVMRealOLT, intrinsic("llvm.fabs", v), c(9.2e18), "");
    LLVMValueRef w = LLVMBuildSIToFP(
        b, LLVMBuildTrunc(b, LLVMBuildFPToSI(b, select(fits, v, zero), x.i64, ""), x.i32, ""), x.f64, "");
    return select(fits, w, zero);
  }
  // bitsOperand of evalArith: NaN gives 0, values beyond 64 bits saturate.
  LLVMValueRef bits(LLVMValueRef v) {
    LLVMTypeRef types[2] = {x.i64, x.f64};
    const char* name = "llvm.fptosi.sat";
    LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID(name, std::strlen(name)), types, 2);
    LLVMTypeRef param = x.f64;
    return LLVMBuildCall2(b, LLVMFunctionType(x.i64, &param, 1, 0), f, &v, 1, "");
  }

  // realToInt32: rounded half away from zero, saturating, NaN 0 (as a double). An integer has no -0, which -0.3 rounds to.
  LLVMValueRef realToInt32(LLVMValueRef v) {
    LLVMValueRef r = LLVMBuildFAdd(b, intrinsic("llvm.round", v), zero, "");
    r = select(LLVMBuildFCmp(b, LLVMRealUNO, r, r, ""), zero, r);
    return select(less(r, c(-2147483648.0)), c(-2147483648.0), select(greater(r, c(2147483647.0)), c(2147483647.0), r));
  }
  // realToInt64 (i64): rounded half away from zero, saturating, NaN 0 (llvm.fptosi.sat).
  LLVMValueRef realToInt64(LLVMValueRef v) { return bits(intrinsic("llvm.round", v)); }

  // Type::Long arithmetic, comparison, logic (evalLong, base/int_semantics.h): i64 operations
  // on the bits of the slots, wrapping; a comparison or logic op gives Long 0 or 1. False:
  // not such an op (it moves the slot: const, param, select, phi, arg, load).
  bool longArith(uint32_t i, const ir::Inst& in) {
    const AOp op = static_cast<AOp>(in.op);
    auto A = [&] {
      return longOf(value(i, in.a));
    };
    auto Y = [&] {
      return longOf(value(i, in.b));
    };
    auto cmp = [&](LLVMIntPredicate p) {
      return longFlag(LLVMBuildICmp(b, p, A(), Y(), ""));
    };
    LLVMValueRef zero64 = x.ci64(0), one64 = x.ci64(1), r = nullptr;
    switch (op) {
      case AOp::Neg: r = LLVMBuildSub(b, zero64, A(), ""); break;
      case AOp::LogNot: return val_[i] = longFlag(LLVMBuildICmp(b, LLVMIntEQ, A(), zero64, "")), true;
      case AOp::BitNot: r = LLVMBuildNot(b, A(), ""); break;
      case AOp::Add: r = LLVMBuildAdd(b, A(), Y(), ""); break;
      case AOp::Sub: r = LLVMBuildSub(b, A(), Y(), ""); break;
      case AOp::Mul: r = LLVMBuildMul(b, A(), Y(), ""); break;
      case AOp::Div:
      case AOp::Mod: {  // by 0: 0; by -1: 0 - x (div), 0 (mod); no trap
        LLVMValueRef a = A(), y = Y();
        LLVMValueRef special = LLVMBuildOr(b, LLVMBuildICmp(b, LLVMIntEQ, y, zero64, ""),
                                           LLVMBuildICmp(b, LLVMIntEQ, y, x.ci64(~uint64_t(0)), ""), "");
        LLVMValueRef safe = LLVMBuildSelect(b, special, one64, y, "");
        LLVMValueRef q = op == AOp::Div ? LLVMBuildSDiv(b, a, safe, "") : LLVMBuildSRem(b, a, safe, "");
        LLVMValueRef alt = op == AOp::Div ? LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntEQ, y, zero64, ""), zero64,
                                                            LLVMBuildSub(b, zero64, a, ""), "")
                                          : zero64;
        r = LLVMBuildSelect(b, special, alt, q, "");
        break;
      }
      case AOp::UDiv:
      case AOp::UMod: {  // by 0: 0; no trap
        LLVMValueRef a = A(), y = Y(), none = LLVMBuildICmp(b, LLVMIntEQ, y, zero64, "");
        LLVMValueRef safe = LLVMBuildSelect(b, none, one64, y, "");
        r = LLVMBuildSelect(b, none, zero64,
                            op == AOp::UDiv ? LLVMBuildUDiv(b, a, safe, "") : LLVMBuildURem(b, a, safe, ""), "");
        break;
      }
      case AOp::Pow:
        r = LLVMBuildCall2(b, powInt64Type(), powInt64(), std::array<LLVMValueRef, 2>{A(), Y()}.data(), 2, "");
        break;
      case AOp::CmpLt: return val_[i] = cmp(LLVMIntSLT), true;
      case AOp::CmpLe: return val_[i] = cmp(LLVMIntSLE), true;
      case AOp::CmpGt: return val_[i] = cmp(LLVMIntSGT), true;
      case AOp::CmpGe: return val_[i] = cmp(LLVMIntSGE), true;
      case AOp::CmpEq: return val_[i] = cmp(LLVMIntEQ), true;
      case AOp::CmpNe: return val_[i] = cmp(LLVMIntNE), true;
      case AOp::LogAnd: return val_[i] = longFlag(LLVMBuildAnd(b, truth(i, in.a), truth(i, in.b), "")), true;
      case AOp::LogOr: return val_[i] = longFlag(LLVMBuildOr(b, truth(i, in.a), truth(i, in.b), "")), true;
      case AOp::BitAnd: r = LLVMBuildAnd(b, A(), Y(), ""); break;
      case AOp::BitOr: r = LLVMBuildOr(b, A(), Y(), ""); break;
      case AOp::BitXor: r = LLVMBuildXor(b, A(), Y(), ""); break;
      case AOp::Shl:
      case AOp::LShr:
      case AOp::AShr: {  // the count unsigned; 64 or more vacates every bit (ashr: the sign)
        LLVMValueRef a = A(), n = Y();
        LLVMValueRef wide = LLVMBuildICmp(b, LLVMIntUGE, n, x.ci64(64), "");
        LLVMValueRef k = LLVMBuildAnd(b, n, x.ci64(63), "");
        LLVMValueRef s = op == AOp::Shl    ? LLVMBuildShl(b, a, k, "")
                         : op == AOp::LShr ? LLVMBuildLShr(b, a, k, "")
                                           : LLVMBuildAShr(b, a, k, "");
        LLVMValueRef vacated = op == AOp::AShr ? LLVMBuildAShr(b, a, x.ci64(63), "") : zero64;
        r = LLVMBuildSelect(b, wide, vacated, s, "");
        break;
      }
      default: return false;
    }
    val_[i] = longSlot(r);
    return true;
  }
  // powInt32: the low 32 bits of powInt64 (a GPU has no run-time library to call).
  LLVMValueRef powInt32(LLVMValueRef a, LLVMValueRef y) {
    std::array<LLVMValueRef, 2> args{bits(a), bits(y)};
    LLVMValueRef r = LLVMBuildCall2(b, powInt64Type(), powInt64(), args.data(), 2, "");
    return LLVMBuildSIToFP(b, LLVMBuildTrunc(b, r, x.i32, ""), x.f64, "");
  }
  // powInt64 (base/int_semantics.h) as a function of the unit: square and multiply.
  LLVMTypeRef powInt64Type() {
    std::array<LLVMTypeRef, 2> p{x.i64, x.i64};
    return LLVMFunctionType(x.i64, p.data(), 2, 0);
  }
  LLVMValueRef powInt64() {
    if (LLVMValueRef f = LLVMGetNamedFunction(x.mod, "vamsc_pow_i64")) return f;
    LLVMValueRef f = LLVMAddFunction(x.mod, "vamsc_pow_i64", powInt64Type());
    LLVMSetLinkage(f, LLVMInternalLinkage);
    x.attr(f, LLVMAttributeFunctionIndex, "nounwind");
    LLVMBuilderRef fb = LLVMCreateBuilderInContext(x.c);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(x.c, f, "entry"),
                      neg = LLVMAppendBasicBlockInContext(x.c, f, "negative"),
                      loop = LLVMAppendBasicBlockInContext(x.c, f, "loop"),
                      done = LLVMAppendBasicBlockInContext(x.c, f, "done");
    LLVMValueRef X = LLVMGetParam(f, 0), Y = LLVMGetParam(f, 1), zero64 = x.ci64(0), one64 = x.ci64(1);
    LLVMPositionBuilderAtEnd(fb, entry);
    LLVMBuildCondBr(fb, LLVMBuildICmp(fb, LLVMIntSLT, Y, zero64, ""), neg, loop);
    LLVMPositionBuilderAtEnd(fb, neg);  // 1 ** y = 1; -1 ** y = +-1; else 0
    LLVMValueRef odd = LLVMBuildICmp(fb, LLVMIntNE, LLVMBuildAnd(fb, Y, one64, ""), zero64, "");
    LLVMValueRef minus = LLVMBuildSelect(fb, odd, x.ci64(~uint64_t(0)), one64, "");
    LLVMBuildRet(
        fb, LLVMBuildSelect(
                fb, LLVMBuildICmp(fb, LLVMIntEQ, X, one64, ""), one64,
                LLVMBuildSelect(fb, LLVMBuildICmp(fb, LLVMIntEQ, X, x.ci64(~uint64_t(0)), ""), minus, zero64, ""), ""));
    LLVMPositionBuilderAtEnd(fb, loop);
    LLVMValueRef result = LLVMBuildPhi(fb, x.i64, "result"), base = LLVMBuildPhi(fb, x.i64, "base"),
                 e = LLVMBuildPhi(fb, x.i64, "e");
    LLVMValueRef bit = LLVMBuildICmp(fb, LLVMIntNE, LLVMBuildAnd(fb, e, one64, ""), zero64, "");
    LLVMValueRef nextResult = LLVMBuildSelect(fb, bit, LLVMBuildMul(fb, result, base, ""), result, "");
    LLVMValueRef nextBase = LLVMBuildMul(fb, base, base, ""), nextE = LLVMBuildLShr(fb, e, one64, "");
    LLVMValueRef r0 = one64;
    LLVMAddIncoming(result, &r0, &entry, 1);
    LLVMAddIncoming(result, &nextResult, &loop, 1);
    LLVMAddIncoming(base, &X, &entry, 1);
    LLVMAddIncoming(base, &nextBase, &loop, 1);
    LLVMAddIncoming(e, &Y, &entry, 1);
    LLVMAddIncoming(e, &nextE, &loop, 1);
    LLVMBuildCondBr(fb, LLVMBuildICmp(fb, LLVMIntNE, nextE, zero64, ""), loop, done);
    LLVMPositionBuilderAtEnd(fb, done);
    LLVMValueRef out = LLVMBuildPhi(fb, x.i64, "pow");
    LLVMAddIncoming(out, &nextResult, &loop, 1);
    LLVMBuildRet(fb, out);
    LLVMDisposeBuilder(fb);
    return f;
  }

  // The value of a pure built-in (evalBuiltin, evalBuiltinN) and its partial derivatives
  // (builtinPartials), operation for operation. EXTEND(builtin).
  struct Math {
    LLVMValueRef v = nullptr, dx = nullptr, dy = nullptr;  // dx, dy null: a constant 0 partial
  };
  // d pow(x, y) / dx where v = pow(x, y): powSlope of sema/builtins.h, without a branch.
  LLVMValueRef powSlope(LLVMValueRef a, LLVMValueRef y, LLVMValueRef v) {
    LLVMValueRef quotient = fdiv(fmul(y, v), a);
    LLVMValueRef below = LLVMBuildAnd(b, less(y, one), LLVMBuildFCmp(b, LLVMRealUNE, y, zero, ""), "");
    LLVMValueRef atZero = select(LLVMBuildFCmp(b, LLVMRealOEQ, y, one, ""), one,
                                 select(below, c(std::numeric_limits<double>::infinity()), zero));
    LLVMValueRef slope = select(LLVMBuildFCmp(b, LLVMRealUNE, a, zero, ""), quotient, atZero);
    return select(LLVMBuildFCmp(b, LLVMRealOEQ, y, c(2.0), ""), fmul(y, a), slope);
  }
  // The derivative is finite wherever the function is (not: ln, sqrt, pow, asin, ... at the end of their domain).
  static bool finiteSlope(Builtin bi) {
    switch (bi) {
      case Builtin::Sin:
      case Builtin::Cos:
      case Builtin::Tan:
      case Builtin::Tanh:
      case Builtin::Atan:
      case Builtin::Exp:
      case Builtin::Limexp:
      case Builtin::Abs:
      case Builtin::Min:
      case Builtin::Max:
      case Builtin::Sinh:
      case Builtin::Cosh:
      case Builtin::Hypot:
      case Builtin::Asinh:
      case Builtin::Expm1: return true;
      default: return false;
    }
  }
  // What the structure of a value says at every bias, a few levels deep (a NaN aside: then the evaluation is lost).
  // NotNegative: >= 0 (or -0). Positive: at least kLeast.
  enum class Range : uint8_t { Any, NotNegative, Positive };
  static constexpr double kLeast = 1e-100;
  Range range(uint32_t id, int depth = 6) const {
    if (depth == 0 || id >= body.insts.size() || body.insts[id].type != Type::Real) return Range::Any;
    const ir::Inst& in = body.insts[id];
    const auto of = [&](uint32_t v) {
      return range(v, depth - 1);
    };
    const auto least = [&](uint32_t a, uint32_t c) {
      return std::min(of(a), of(c));
    };
    const auto notNegative = [&](uint32_t a) {
      return std::min(of(a), Range::NotNegative);
    };
    switch (static_cast<AOp>(in.op)) {
      case AOp::Const:
        return m.consts[in.a] >= kLeast ? Range::Positive : m.consts[in.a] >= 0.0 ? Range::NotNegative : Range::Any;
      case AOp::Add: {
        const Range a = of(in.a), c = of(in.b);
        return std::min(a, c) == Range::Any ? Range::Any : std::max(a, c);
      }
      case AOp::Mul: return in.a == in.b ? Range::NotNegative : std::min(notNegative(in.a), notNegative(in.b));
      case AOp::Div: return std::min(notNegative(in.a), notNegative(in.b));
      case AOp::Select: return least(in.b, in.c);
      case AOp::Phi:
        return in.a == kNone32            ? of(in.b)
               : in.b == kNone32          ? of(in.a)
               : in.a >= id || in.b >= id ? Range::Any
                                          : least(in.a, in.b);
      case AOp::Call:
        switch (static_cast<Builtin>(in.a)) {
          case Builtin::Exp:
          case Builtin::Limexp:
          case Builtin::Abs:
          case Builtin::Hypot: return Range::NotNegative;
          case Builtin::Sqrt:
            return of(in.b) == Range::Positive ? Range::Positive : Range::NotNegative;  // sqrt(1e-100) = 1e-50
          case Builtin::Cosh: return Range::Positive;
          case Builtin::Max: return std::max(of(in.b), of(in.c));
          case Builtin::Min: return least(in.b, in.c);
          default: return Range::Any;
        }
      default: return Range::Any;
    }
  }
  // The same for one call: the argument stays away from where the slope is infinite, as in the logarithms and roots of the smoothing functions.
  bool finiteSlope(Builtin bi, uint32_t a, uint32_t y = kNone32) const {
    if (finiteSlope(bi)) return true;
    if (point()) return false;
    switch (bi) {
      case Builtin::Ln:
      case Builtin::Log:
      case Builtin::Sqrt: return range(a) == Range::Positive;
      case Builtin::
          Pow: {  // a power above 1 overflows, and its slope with it: the zeros of the other columns must stay
        const bool root = y < body.insts.size() && static_cast<AOp>(body.insts[y].op) == AOp::Const &&
                          m.consts[body.insts[y].a] >= 0.0 && m.consts[body.insts[y].a] <= 1.0;
        return root && range(a) == Range::Positive;
      }
      case Builtin::Ln1p: return range(a) != Range::Any;
      default: return false;
    }
  }
  // `second`: the second argument has a derivative; else its partial is not wanted (a call of log for a power).
  // `positive`: the first is at least kLeast (range).
  Math math(Builtin bi, LLVMValueRef a, LLVMValueRef y, bool derivatives, bool second = true, bool positive = false) {
    Math r;
    auto d = [&](auto&& make) {
      if (derivatives) make();
    };
    switch (bi) {
      case Builtin::Sin:
        r.v = libm("sin", a);
        d([&] { r.dx = libm("cos", a); });
        break;
      case Builtin::Cos:
        r.v = libm("cos", a);
        d([&] { r.dx = fneg(libm("sin", a)); });
        break;
      case Builtin::Tan:
        r.v = libm("tan", a);
        d([&] { r.dx = fadd(one, fmul(r.v, r.v)); });
        break;
      case Builtin::Tanh:
        r.v = libm("tanh", a);
        d([&] { r.dx = fsub(one, fmul(r.v, r.v)); });
        break;
      case Builtin::Atan:
        r.v = libm("atan", a);
        d([&] { r.dx = fdiv(one, fadd(one, fmul(a, a))); });
        break;
      case Builtin::Exp:
      case Builtin::Limexp:
        r.v = libm("exp", a);
        r.dx = r.v;
        break;
      case Builtin::Ln:
        r.v = positive && lanes_ && x.target.fma ? callMath(x, kLogPositive, a, nullptr, 1) : libm("log", a);
        d([&] { r.dx = fdiv(one, a); });
        break;
      case Builtin::Log:
        r.v = libm("log10", a);
        d([&] { r.dx = fdiv(one, fmul(a, c(vams_gm_log(10.0)))); });
        break;
      case Builtin::Sqrt:
        r.v = intrinsic("llvm.sqrt", a);
        d([&] { r.dx = fdiv(c(0.5), r.v); });
        break;
      case Builtin::Abs:
        r.v = intrinsic("llvm.fabs", a);
        d([&] { r.dx = select(greater(a, zero), one, c(-1.0)); });
        break;
      case Builtin::Pow:
        r.v = libm("pow", a, y);
        d([&] {
          r.dx = powSlope(a, y, r.v);
          if (second) r.dy = select(greater(a, zero), fmul(r.v, libm("log", a)), zero);
        });
        break;
      case Builtin::Min:
      case Builtin::Max: {
        LLVMValueRef first = bi == Builtin::Min ? less(a, y) : greater(a, y);
        r.v = select(first, a, y);
        d([&] {
          r.dx = select(first, one, zero);
          r.dy = fsub(one, r.dx);
        });
        break;
      }
      case Builtin::Sinh:
        r.v = libm("sinh", a);
        d([&] { r.dx = libm("cosh", a); });
        break;
      case Builtin::Cosh:
        r.v = libm("cosh", a);
        d([&] { r.dx = libm("sinh", a); });
        break;
      case Builtin::Asin:
        r.v = libm("asin", a);
        d([&] { r.dx = fdiv(one, intrinsic("llvm.sqrt", fsub(one, fmul(a, a)))); });
        break;
      case Builtin::Acos:
        r.v = libm("acos", a);
        d([&] { r.dx = fdiv(c(-1.0), intrinsic("llvm.sqrt", fsub(one, fmul(a, a)))); });
        break;
      case Builtin::Atan2:
        r.v = libm("atan2", a, y);
        d([&] {
          r.dx = fdiv(y, fadd(fmul(a, a), fmul(y, y)));
          r.dy = fdiv(fneg(a), fadd(fmul(a, a), fmul(y, y)));
        });
        break;
      case Builtin::Hypot:
        r.v = libm("hypot", a, y);
        d([&] {
          LLVMValueRef nonZero = LLVMBuildFCmp(b, LLVMRealUNE, r.v, zero, "");
          r.dx = select(nonZero, fdiv(a, r.v), zero);
          r.dy = select(nonZero, fdiv(y, r.v), zero);
        });
        break;
      case Builtin::Asinh:
        r.v = libm("asinh", a);
        d([&] { r.dx = fdiv(one, libm("hypot", a, one)); });
        break;
      case Builtin::Acosh:
        r.v = libm("acosh", a);
        d([&] { r.dx = fdiv(one, fmul(intrinsic("llvm.sqrt", fsub(a, one)), intrinsic("llvm.sqrt", fadd(a, one)))); });
        break;
      case Builtin::Atanh:
        r.v = libm("atanh", a);
        d([&] { r.dx = fdiv(one, fsub(one, fmul(a, a))); });
        break;
      case Builtin::Floor: r.v = intrinsic("llvm.floor", a); break;
      case Builtin::Ceil: r.v = intrinsic("llvm.ceil", a); break;
      case Builtin::Ln1p:
        r.v = libm("log1p", a);
        d([&] { r.dx = fdiv(one, fadd(one, a)); });
        break;
      case Builtin::Expm1:
        r.v = libm("expm1", a);
        d([&] { r.dx = fadd(r.v, one); });
        break;
      case Builtin::Clog2: {  // ceil(log2(n)) of an unsigned number, 32 bits in a (and its high 32 in y); 0 for 0 and 1
        auto half = [&](LLVMValueRef v) {
          return LLVMBuildZExt(b, LLVMBuildTrunc(b, bits(v), x.i32, ""), x.i64, "");
        };
        LLVMValueRef n = LLVMBuildOr(b, half(a), LLVMBuildShl(b, half(y), x.ci64(32), ""), "");
        LLVMValueRef below = LLVMBuildSub(b, n, x.ci64(1), "");
        LLVMTypeRef types[1] = {x.i64};
        const char* name = "llvm.ctlz";
        LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID(name, std::strlen(name)), types, 1);
        LLVMTypeRef params[2] = {x.i64, x.i1};
        LLVMValueRef args[2] = {below, LLVMConstInt(x.i1, 0, 0)};
        LLVMValueRef width =
            LLVMBuildSub(b, x.ci64(64), LLVMBuildCall2(b, LLVMFunctionType(x.i64, params, 2, 0), f, args, 2, ""), "");
        r.v = LLVMBuildUIToFP(b, select(LLVMBuildICmp(b, LLVMIntUGT, n, x.ci64(1), ""), width, x.ci64(0)), x.f64, "");
        break;
      }
      case Builtin::Rtoi: r.v = intrinsic("llvm.trunc", a); break;
      case Builtin::KnownBits: r.v = a; break;
      case Builtin::Itor:
        r.v = a;
        r.dx = one;
        break;
      default: r.v = zero; break;  // not a pure function: cfgKernelGap keeps these out
    }
    return r;
  }

  // The cell a load or a store addresses. Without an index: known here. With one: the
  // index is checked as the interpreter checks it; outside the variable a load yields the
  // element type's default and a store does nothing (lang-analog2: no error).
  struct Cell {
    uint64_t fixed = 0;                                  // the variable's first cell
    LLVMValueRef dynamic = nullptr, inBounds = nullptr;  // the cell (index within the variable), or null
  };
  Cell memoryCell(uint32_t i, const ir::Inst& in) {
    const AmirModule::MemoryVar& mv = m.memory[in.a];
    Cell cell;
    cell.fixed = mv.first;
    if (in.b == kNone32) return cell;
    LLVMValueRef index = value(i, in.b);
    cell.inBounds = LLVMBuildAnd(b, LLVMBuildFCmp(b, LLVMRealOGE, index, zero, ""),
                                 less(index, c(static_cast<double>(mv.count))), "");
    cell.dynamic = LLVMBuildFPToUI(b, select(cell.inBounds, index, zero), x.i64, "");
    return cell;
  }
  // A string variable's cell: pointer bits in the memory cell, the length in its length cell.
  LLVMValueRef lengthCell(uint32_t var, const Cell& cell) {
    uint32_t first = lenOf_[var];
    if (!cell.dynamic) return at(memLen_, first + (cell.fixed - m.memory[var].first));
    return atDynamic(memLen_, LLVMBuildAdd(b, x.ci64(first), cell.dynamic, ""));
  }
  LLVMValueRef loadString(LLVMValueRef cellPtr, LLVMValueRef lenPtr) {
    LLVMValueRef bitsV = LLVMBuildBitCast(b, load(cellPtr), x.i64, "");
    LLVMValueRef s = LLVMConstNull(strTy);
    s = LLVMBuildInsertValue(b, s, LLVMBuildIntToPtr(b, bitsV, x.ptr, ""), 0, "");
    return LLVMBuildInsertValue(b, s, LLVMBuildFPToUI(b, load(lenPtr), x.i64, ""), 1, "");
  }
  void storeString(LLVMValueRef v, LLVMValueRef cellPtr, LLVMValueRef lenPtr) {
    store(LLVMBuildBitCast(b, LLVMBuildPtrToInt(b, LLVMBuildExtractValue(b, v, 0, ""), x.i64, ""), x.f64, ""), cellPtr);
    store(LLVMBuildUIToFP(b, LLVMBuildExtractValue(b, v, 1, ""), x.f64, ""), lenPtr);
  }
  // Pointer to the tangent of cell (variable `var`, element `element`) for its k-th dependence.
  LLVMValueRef memTangent(uint32_t var, const Cell& cell, uint32_t k) {
    const MemVar& mv = mem_[var];
    LLVMValueRef index =
        cell.dynamic ? LLVMBuildAdd(b, LLVMBuildMul(b, cell.dynamic, x.ci64(mv.deps), ""), x.ci64(k), "") : x.ci64(k);
    if (W_) return LLVMBuildGEP2(b, x.vec(W_), mv.tangents, &index, 1, "");
    return cell.dynamic ? atDynamic(mv.tangents, index) : at(mv.tangents, k);
  }

  // tan_ (vec_) of a load: what the cell holds; outside the variable 0.
  void loadTangents(uint32_t i, uint32_t var, const Cell& cell) {
    const MemVar& mv = mem_[var];
    if (W_) {
      vectors(i, [&](uint32_t g) -> LLVMValueRef {
        auto it = std::ranges::find(mv.groups, g);
        if (it == mv.groups.end()) return nullptr;
        LLVMValueRef t = loadVector(memTangent(var, cell, static_cast<uint32_t>(it - mv.groups.begin())));
        return cell.dynamic ? select(cell.inBounds, t, zeros()) : t;
      });
      return;
    }
    for (uint32_t k = 0; k < mv.deps && tanNeeded_[i]; ++k) {
      LLVMValueRef t = load(memTangent(var, cell, k));
      tan_[i].push_back(cell.dynamic ? select(cell.inBounds, t, zero) : t);
    }
  }

  void inst(uint32_t i, const ir::Inst& in) {
    const AOp op = static_cast<AOp>(in.op);
    const bool real = in.type == Type::Real;
    if (in.type == Type::Long && longArith(i, in)) return;
    if (noise_ &&
        noise_->keyOf[i] != kNone32) {  // eval_noise: what the contributions to each generator's branch add up to
      LLVMValueRef ptr = atDynamic(noiseSums_, x.ci64(noise_->keyOf[i]));
      store(fadd(load(ptr), value(i, in.c)), ptr);
      if (D.probes.empty()) return;  // no flow is read back: the sum is all the contribution is for
    }
    switch (op) {
      case AOp::Phi:
      case AOp::Br:
      case AOp::CondBr:
      case AOp::Ret: return;  // emit()
      case AOp::Const:
        if (in.type == Type::String) {
          val_[i] = stringConstant(m.strings[static_cast<size_t>(m.consts[in.a])]);
          return;
        }
        if (in.type == Type::Long) {  // the bits, exactly (a NaN pattern stays itself)
          val_[i] = LLVMConstBitCast(LLVMConstInt(x.i64, std::bit_cast<uint64_t>(m.consts[in.a]), 0), x.f64);
          return;
        }
        val_[i] = c(m.consts[in.a]);
        return;
      case AOp::Param:
        if (in.type == Type::String) {
          val_[i] = paramText(in.a);
          return;
        }
        val_[i] = loadAt(P, in.a);
        return;
      case AOp::Potential: {  // V(pos) - V(neg); ground is 0
        LLVMValueRef pos = in.a == kNone32 ? zero : loadAt(X, in.a), neg = in.b == kNone32 ? zero : loadAt(X, in.b);
        val_[i] = fsub(pos, neg);
        return potentialTangents(i, in);
      }
      case AOp::SysQuery:
        switch (static_cast<Builtin>(in.a)) {
          case Builtin::Temperature: val_[i] = temperature; break;
          case Builtin::Vt: val_[i] = fdiv(fmul(c(kBoltzmann), temperature), c(kCharge)); break;
          case Builtin::Abstime: val_[i] = abstime; break;
          default: val_[i] = zero; break;
        }
        return;
      case AOp::Ddt: return ddt(i, in);
      case AOp::Select: {
        LLVMValueRef cond = truth(i, in.a);
        val_[i] = select(cond, value(i, in.b), value(i, in.c));
        if (W_)
          return vectors(i, [&](uint32_t g) {
            LLVMValueRef t = vectorOf(in.b, g), f = vectorOf(in.c, g);
            return t || f ? select(cond, orZeros(t), orZeros(f)) : nullptr;
          });
        tangents(i, [&](uint32_t u) { return select(cond, tangent(in.b, u), tangent(in.c, u)); });
        return;
      }
      case AOp::Call: {
        if (!(in.flags & ir::kTangent))
          domain(static_cast<Builtin>(in.a), value(i, in.b), in.c == kNone32 ? zero : value(i, in.c));
        Math r = math(static_cast<Builtin>(in.a), value(i, in.b), in.c == kNone32 ? zero : value(i, in.c),
                      real && tanNeeded_[i], in.c != kNone32 && !deps(in.c).empty(), range(in.b) == Range::Positive);
        val_[i] = in.type == Type::Integer ? wrap32(intrinsic("llvm.trunc", r.v)) : r.v;
        if (!real || !tanNeeded_[i]) return;
        const bool finite = finiteSlope(static_cast<Builtin>(in.a), in.b, in.c);
        if (in.c == kNone32)
          lin(i, in.b, r.dx ? r.dx : zero, finite);
        else
          lin(i, in.b, r.dx ? r.dx : zero, finite, in.c, r.dy ? r.dy : zero, finite);
        return;
      }
      case AOp::CallN:
        callN(i, in);
        if (noise_ && noise_->sourceOf[i] != kNone32) noiseSite(i, in);
        return;
      case AOp::Arg:
        if (in.a == kNone32) {  // an omitted argument
          val_[i] = zero;
          return;
        }
        val_[i] = value(i, in.a);
        return follow(i, in.a);
      case AOp::FlowUnknown:
        val_[i] = loadAt(X, D.nets + in.a);
        tangents(i, [&](uint32_t) { return one; });  // its dependence set is the flow itself
        return;
      case AOp::FlowProbeKeyed:
      case AOp::FlowProbe: {  // what the previous pass contributed to the branch
        bool reversed = false;
        uint32_t k = op == AOp::FlowProbeKeyed ? D.probeOfKey(in.a) : D.probeOf(in.a, in.b, &reversed);
        if (k == kNone32) {
          val_[i] = zero;
          return;
        }
        const bool late = D.late[k];  // what this pass contributed, which is all there will be
        const Sum& pr = late ? sum_[k] : probe_[k];
        LLVMValueRef v = load(pr.value);
        val_[i] = reversed ? fmul(c(-1.0), v) : v;  // the interpreter's `sign * value`
        if (late && W_) {
          vectors(i, [&](uint32_t g) {
            return pr.groups[g] ? addVector(nullptr, loadVector(pr.groups[g]), reversed) : nullptr;
          });
          return;
        }
        LLVMValueRef known = late ? LLVMConstInt(x.i1, 1, 0) : LLVMBuildFCmp(b, LLVMRealUNE, load(pr.ok), zero, "");
        const Set& own = D.probeDep[k];
        tangents(i, [&](uint32_t u) {
          size_t at = static_cast<size_t>(std::ranges::lower_bound(own, u) - own.begin());
          LLVMValueRef t = load(pr.tangent[at]);
          return select(known, reversed ? fmul(c(-1.0), t) : t, zero);
        });
        return;
      }
      case AOp::Load: {
        Cell cell = memoryCell(i, in);
        if (m.memory[in.a].type == Type::String) {
          LLVMValueRef cellPtr = cell.dynamic ? atDynamic(memory, LLVMBuildAdd(b, x.ci64(cell.fixed), cell.dynamic, ""))
                                              : at(memory, cell.fixed);
          LLVMValueRef v = loadString(cellPtr, lengthCell(in.a, cell));
          val_[i] = cell.dynamic ? LLVMBuildSelect(b, cell.inBounds, v, stringConstant(""), "") : v;
          return;
        }
        if (!cell.dynamic) {
          val_[i] = loadAt(memory, cell.fixed);
          loadTangents(i, in.a, cell);
          return;
        }
        LLVMValueRef v = load(atDynamic(memory, LLVMBuildAdd(b, x.ci64(cell.fixed), cell.dynamic, "")));
        val_[i] = select(cell.inBounds, v, zero);
        loadTangents(i, in.a, cell);
        return;
      }
      case AOp::Store: {
        Cell cell = memoryCell(i, in);
        const MemVar& mv = mem_[in.a];
        const Set& own = D.memDep[in.a];
        if (m.memory[in.a].type == Type::String) {
          LLVMValueRef cellPtr = cell.dynamic ? atDynamic(memory, LLVMBuildAdd(b, x.ci64(cell.fixed), cell.dynamic, ""))
                                              : at(memory, cell.fixed);
          LLVMValueRef lenPtr = lengthCell(in.a, cell);
          LLVMValueRef v = value(i, in.c);
          if (cell.dynamic)
            v = LLVMBuildSelect(b, cell.inBounds, v, loadString(cellPtr, lenPtr), "");  // outside: unchanged
          storeString(v, cellPtr, lenPtr);
          return;
        }
        if (!cell.dynamic) {
          storeAt(value(i, in.c), memory, cell.fixed);
          for (uint32_t k = 0; k < mv.deps; ++k)
            LLVMBuildStore(b, W_ ? orZeros(vectorOf(in.c, mv.groups[k])) : tangent(in.c, own[k]),
                           memTangent(in.a, cell, k));
          return;
        }
        // Outside the variable nothing is stored: the cell gets back what it holds.
        LLVMValueRef ptr = atDynamic(memory, LLVMBuildAdd(b, x.ci64(cell.fixed), cell.dynamic, ""));
        store(select(cell.inBounds, value(i, in.c), load(ptr)), ptr);
        for (uint32_t k = 0; k < mv.deps; ++k) {
          LLVMValueRef t = memTangent(in.a, cell, k);
          if (W_)
            LLVMBuildStore(b, select(cell.inBounds, orZeros(vectorOf(in.c, mv.groups[k])), loadVector(t)), t);
          else
            store(select(cell.inBounds, tangent(in.c, own[k]), load(t)), t);
        }
        return;
      }
      case AOp::ContribFlow:
      case AOp::ContribPotential: return contribute(in, op == AOp::ContribFlow);
      case AOp::ContribKeyed: return contributeKeyed(in);
      case AOp::JacResist:
      case AOp::JacReact:
        return;  // the autodiff pass's view of the derivative; this kernel has its own
      // ---- arithmetic: evalArith for the value, the interpreter's rule for the derivative ------
      case AOp::Neg:
        val_[i] = in.type == Type::Integer ? wrap32(fneg(value(i, in.a))) : fneg(value(i, in.a));
        if (real && W_)
          vectors(i, [&](uint32_t g) { return addVector(nullptr, vectorOf(in.a, g), true); });
        else if (real)
          tangents(i, [&](uint32_t u) { return fmul(c(-1.0), tangent(in.a, u)); });
        return;
      case AOp::IntToReal: val_[i] = value(i, in.a); return follow(i, in.a);
      case AOp::Add:
      case AOp::Sub:
      case AOp::Mul:
      case AOp::Div:
      case AOp::Mod:
      case AOp::Pow: {
        LLVMValueRef a = value(i, in.a), y = value(i, in.b), v = nullptr;
        if (op == AOp::Mod && !(in.flags & ir::kTangent))
          domainCall(VAMS_DOMAIN_MOD, a, y);  // not what autodiff added for a derivative:
        if (op == AOp::Pow && !(in.flags & ir::kTangent))
          domain(Builtin::Pow, a, y);  // the interpreter never runs that

        const bool integer = in.type == Type::Integer;  // 32-bit two's complement (evalArith, base/int_semantics.h)
        switch (op) {
          case AOp::Add: v = integer ? wrap32(fadd(a, y)) : fadd(a, y); break;
          case AOp::Sub: v = integer ? wrap32(fsub(a, y)) : fsub(a, y); break;
          case AOp::Mul:
            if (integer) {
              LLVMValueRef p = LLVMBuildMul(b, LLVMBuildFPToSI(b, a, x.i64, ""), LLVMBuildFPToSI(b, y, x.i64, ""), "");
              v = LLVMBuildSIToFP(b, LLVMBuildTrunc(b, p, x.i32, ""), x.f64, "");
            } else {
              v = fmul(a, y);
            }
            break;
          case AOp::Div:
            v = integer ? select(LLVMBuildFCmp(b, LLVMRealOEQ, y, zero, ""), zero,
                                 wrap32(intrinsic("llvm.trunc", fdiv(a, y))))
                        : fdiv(a, y);
            break;
          case AOp::Mod: v = integer ? intModulus(a, y) : libm("fmod", a, y); break;
          default:
            v = !integer       ? libm("pow", a, y)
                : x.target.gpu ? powInt32(a, y)
                               : runtime("vams_dev_pow_int32", x.f64, {a, y});
            break;
        }
        if (op == AOp::Div && real && x.opt.fastMath && plan && v_ != Variant::Cache &&
            plan->reciprocalOf(in.b) != kNone32) {  // --fast-math: the last bit may differ
          const auto [base, element] = cellOf(plan->reciprocalOf(in.b));
          v = fmul(a, loadAt(base, element));
        }
        val_[i] = v;
        if (!real || !tanNeeded_[i]) return;
        switch (op) {
          case AOp::Add: sum(i, in.a, in.b, false); break;
          case AOp::Sub: sum(i, in.a, in.b, true); break;
          case AOp::Mul: lin(i, in.a, y, true, in.b, a, true); break;
          case AOp::Div: quotient(i, in.a, in.b, v, y); break;
          case AOp::Mod: lin(i, in.a, one, true, in.b, fneg(intrinsic("llvm.trunc", fdiv(a, y))), true); break;
          default:
            lin(i, in.a, powSlope(a, y, v), finiteSlope(Builtin::Pow, in.a, in.b), in.b,
                deps(in.b).empty() ? zero : select(greater(a, zero), fmul(v, libm("log", a)), zero));
            break;
        }
        return;
      }
      // ---- piecewise constant: no derivative ---------------------------------------------------
      case AOp::LogNot:
        val_[i] =
            flagNumber(i, flag_[in.a] && !spilled_[in.a] ? LLVMBuildNot(b, flag_[in.a], "")
                                                         : LLVMBuildFCmp(b, LLVMRealOEQ, value(i, in.a), zero, ""));
        return;
      case AOp::BitNot: val_[i] = LLVMBuildSIToFP(b, LLVMBuildNot(b, bits(value(i, in.a)), ""), x.f64, ""); return;
      case AOp::RealToInt:  // integer: rounded, saturating, NaN 0 (realToInt32)
        val_[i] = in.type == Type::Integer ? realToInt32(value(i, in.a)) : intrinsic("llvm.round", value(i, in.a));
        return;
      case AOp::CmpLt: return compare(i, in, LLVMRealOLT);
      case AOp::CmpLe: return compare(i, in, LLVMRealOLE);
      case AOp::CmpGt: return compare(i, in, LLVMRealOGT);
      case AOp::CmpGe: return compare(i, in, LLVMRealOGE);
      case AOp::CmpEq:
        if (body.insts[in.a].type == Type::String) return stringsEqual(i, in, false);
        return compare(i, in, LLVMRealOEQ);
      case AOp::CmpNe:
        if (body.insts[in.a].type == Type::String) return stringsEqual(i, in, true);
        return compare(i, in, LLVMRealUNE);
      case AOp::LogAnd: val_[i] = flagNumber(i, LLVMBuildAnd(b, truth(i, in.a), truth(i, in.b), "")); return;
      case AOp::LogOr: val_[i] = flagNumber(i, LLVMBuildOr(b, truth(i, in.a), truth(i, in.b), "")); return;
      case AOp::BitAnd:
        val_[i] = LLVMBuildSIToFP(b, LLVMBuildAnd(b, bits(value(i, in.a)), bits(value(i, in.b)), ""), x.f64, "");
        return;
      case AOp::BitOr:
        val_[i] = LLVMBuildSIToFP(b, LLVMBuildOr(b, bits(value(i, in.a)), bits(value(i, in.b)), ""), x.f64, "");
        return;
      case AOp::BitXor:
        val_[i] = LLVMBuildSIToFP(b, LLVMBuildXor(b, bits(value(i, in.a)), bits(value(i, in.b)), ""), x.f64, "");
        return;
      // What needs the run-time library: cfgKernelGap keeps such a module out. A system
      // task that got here was let in on purpose (CodegenOptions::skipSysTasks).
      case AOp::CallOp: return callOp(i, in);
      case AOp::SysTask:
        if (!x.opt.skipSysTasks) sysTask(in);
        return;
      // Parameter set-up code (AmirModule::setup; Variant::Setup), as the interpreter runs it.
      case AOp::ParamIn:
        if (!setup()) return fail("a parameter set-up op in a main body");
        if (in.type == Type::String)
          val_[i] = textOf(paramInText_, in.a);
        else
          val_[i] = loadAt(paramIn_, in.a);
        return;
      case AOp::ParamSet:
        if (!setup()) return fail("a parameter set-up op in a main body");
        if (body.insts[in.b].type ==
            Type::String) {  // a NUL-terminated text: a constant, a card's text, another parameter's
          LLVMValueRef ptr = LLVMBuildExtractValue(b, value(i, in.b), 0, "");
          LLVMValueRef index = x.ci64(in.a);
          LLVMSetAlignment(LLVMBuildStore(b, ptr, LLVMBuildGEP2(b, x.ptr, paramText_, &index, 1, "")), 8);
        } else {
          storeAt(value(i, in.b), P, in.a);
        }
        return;
      case AOp::ParamCheck: {
        if (!setup()) return fail("a parameter set-up op in a main body");
        LLVMValueRef bad = LLVMBuildZExt(b, LLVMBuildNot(b, truth(i, in.b), ""), x.i8, "");
        LLVMSetAlignment(LLVMBuildStore(b, bad, bytes(refused_, in.a)), 1);
        return;
      }
      case AOp::ContribIndirect: return contributeIndirect(in);
      case AOp::Shl:  // of Type::Long only: longArith
      case AOp::LShr:
      case AOp::AShr:
      case AOp::UDiv:
      case AOp::UMod: return fail("a shift or an unsigned division of a value that is no 64-bit integer");
      case AOp::Cvt: {  // evalConvert
        const Type from = body.insts[in.a].type;
        LLVMValueRef v = value(i, in.a);
        if (from == in.type)
          val_[i] = v;
        else if (in.type == Type::Long)
          val_[i] = longSlot(from == Type::Real ? realToInt64(v) : LLVMBuildFPToSI(b, wrap32(v), x.i64, ""));
        else if (in.type == Type::Integer && from == Type::Long)
          val_[i] = LLVMBuildSIToFP(b, LLVMBuildTrunc(b, longOf(v), x.i32, ""), x.f64, "");
        else if (in.type == Type::Integer)
          val_[i] = realToInt32(v);
        else if (in.type == Type::Real && from == Type::Long)
          val_[i] = LLVMBuildSIToFP(b, longOf(v), x.f64, "");
        else
          val_[i] = v;
        return;
      }
      case AOp::Bitcast: val_[i] = value(i, in.a); return;  // Real <-> Long: the same 64 bits
      case AOp::Same: return same(i, in);
      case AOp::Count_:
      case AOp::None_: return;
    }
  }

  // ---- the run-time library (runtime/vams_sim.h) ---------------------------------------------
  LLVMValueRef bytes(LLVMValueRef base, size_t offset) {
    LLVMValueRef at = x.ci64(offset);
    return LLVMBuildGEP2(b, x.i8, base, &at, 1, "");
  }
  LLVMValueRef loadField(LLVMValueRef base, size_t offset, LLVMTypeRef ty) {
    LLVMValueRef v = LLVMBuildLoad2(b, ty, bytes(base, offset), "");
    LLVMSetAlignment(v, 8);
    return v;
  }
  void storeField(LLVMValueRef v, LLVMValueRef base, size_t offset, unsigned align) {
    LLVMSetAlignment(LLVMBuildStore(b, v, bytes(base, offset)), align);
  }
  LLVMValueRef opState(LLVMValueRef array, uint32_t site) { return bytes(array, size_t(site) * sizeof(vams_op_state)); }
  // A call of a C function of the library; declared on first use with the arguments' types.
  LLVMValueRef runtime(const char* name, LLVMTypeRef result, std::initializer_list<LLVMValueRef> args) {
    std::vector<LLVMTypeRef> types;
    for (LLVMValueRef a : args) types.push_back(LLVMTypeOf(a));
    LLVMTypeRef fnTy = LLVMFunctionType(result, types.data(), static_cast<unsigned>(types.size()), 0);
    LLVMValueRef f = LLVMGetNamedFunction(x.mod, name);
    if (!f) {
      f = LLVMAddFunction(x.mod, name, fnTy);
      x.attr(f, LLVMAttributeFunctionIndex, "nounwind");
    }
    std::vector<LLVMValueRef> v(args);
    return LLVMBuildCall2(b, fnTy, f, v.data(), static_cast<unsigned>(v.size()), "");
  }
  // Before everything that reads or writes the context: vams_ctx_begin, once per pass (vams_env.ctx_used).
  void useCtx() { runtime("vams_dev_ctx_use", x.voidTy, {env}); }
  template <class F>
  void whenCtxUsed(F&& then) {
    LLVMBasicBlockRef used = block("ctx_used"), go = block("ctx_clean");
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntNE, loadField(env, offsetof(vams_env, ctx_used), x.i32), x.ci32(0), ""),
                    used, go);
    LLVMPositionBuilderAtEnd(b, used);
    then();
    LLVMBuildBr(b, go);
    LLVMPositionBuilderAtEnd(b, go);
  }
  // Entry k of a table of NUL-terminated texts as a string ("" for a null table or entry).
  LLVMValueRef textOf(LLVMValueRef table, uint32_t k, std::string_view fallback = {}) {
    LLVMBasicBlockRef from = LLVMGetInsertBlock(b), read = block("text"), join = block("texted");
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, table, LLVMConstNull(x.ptr), ""), join, read);
    LLVMPositionBuilderAtEnd(b, read);
    LLVMValueRef index = x.ci64(k);
    LLVMValueRef entry = LLVMBuildLoad2(b, x.ptr, LLVMBuildGEP2(b, x.ptr, table, &index, 1, ""), "");
    LLVMSetAlignment(entry, 8);
    LLVMBasicBlockRef have = block("text_entry"), readEnd = nullptr;
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, entry, LLVMConstNull(x.ptr), ""), join, have);
    readEnd = LLVMGetInsertBlock(b);
    LLVMPositionBuilderAtEnd(b, have);
    LLVMValueRef s = LLVMConstNull(strTy);
    s = LLVMBuildInsertValue(b, s, entry, 0, "");
    s = LLVMBuildInsertValue(b, s, runtime("strlen", x.i64, {entry}), 1, "");
    LLVMBasicBlockRef haveEnd = LLVMGetInsertBlock(b);
    LLVMBuildBr(b, join);
    LLVMPositionBuilderAtEnd(b, join);
    LLVMValueRef phi = LLVMBuildPhi(b, strTy, "");
    LLVMValueRef dflt = stringConstant(fallback);
    LLVMAddIncoming(phi, &dflt, &from, 1);
    LLVMAddIncoming(phi, &dflt, &readEnd, 1);
    LLVMAddIncoming(phi, &s, &haveEnd, 1);
    return phi;
  }
  // A string parameter: the set-up code's text, else vams_env.param_text, else its default.
  LLVMValueRef paramText(uint32_t k) {
    if (setup()) return textOf(paramText_, k);
    std::string_view fallback = k < textDefaults.size() ? std::string_view(textDefaults[k]) : std::string_view();
    if (!env) return stringConstant(fallback);
    LLVMBasicBlockRef from = LLVMGetInsertBlock(b), read = block("param_text"), join = block("param_texted");
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, env, LLVMConstNull(x.ptr), ""), join, read);
    LLVMPositionBuilderAtEnd(b, read);
    LLVMValueRef v = textOf(loadField(env, offsetof(vams_env, param_text), x.ptr), k, fallback);
    LLVMBasicBlockRef readEnd = LLVMGetInsertBlock(b);
    LLVMBuildBr(b, join);
    LLVMPositionBuilderAtEnd(b, join);
    LLVMValueRef phi = LLVMBuildPhi(b, strTy, "");
    LLVMValueRef dflt = stringConstant(fallback);
    LLVMAddIncoming(phi, &dflt, &from, 1);
    LLVMAddIncoming(phi, &v, &readEnd, 1);
    return phi;
  }
  // A string: (pointer, length), as vams_str.
  LLVMValueRef stringConstant(std::string_view text) {
    std::array<LLVMValueRef, 2> v{x.cstring(text), x.ci64(text.size())};
    return LLVMConstStructInContext(x.c, v.data(), 2, 0);
  }
  void stringsEqual(uint32_t i, const ir::Inst& in, bool negate) {
    LLVMValueRef sa = value(i, in.a), sb = value(i, in.b);
    LLVMValueRef la = LLVMBuildExtractValue(b, sa, 1, ""), lb = LLVMBuildExtractValue(b, sb, 1, "");
    LLVMValueRef sameLength = LLVMBuildICmp(b, LLVMIntEQ, la, lb, "");
    LLVMBasicBlockRef cmp = block("memcmp"), join = block("compared"), from = LLVMGetInsertBlock(b);
    LLVMBuildCondBr(b, sameLength, cmp, join);
    LLVMPositionBuilderAtEnd(b, cmp);
    LLVMValueRef r =
        runtime("memcmp", x.i32, {LLVMBuildExtractValue(b, sa, 0, ""), LLVMBuildExtractValue(b, sb, 0, ""), la});
    LLVMValueRef eq = LLVMBuildICmp(b, LLVMIntEQ, r, x.ci32(0), "");
    LLVMBasicBlockRef cmpEnd = LLVMGetInsertBlock(b);
    LLVMBuildBr(b, join);
    LLVMPositionBuilderAtEnd(b, join);
    LLVMValueRef phi = LLVMBuildPhi(b, x.i1, "");
    LLVMValueRef no = LLVMConstInt(x.i1, 0, 0);
    LLVMAddIncoming(phi, &no, &from, 1);
    LLVMAddIncoming(phi, &eq, &cmpEnd, 1);
    val_[i] = number(negate ? LLVMBuildNot(b, phi, "") : phi);
  }
  // The strings of an argument list as an array of vams_str, and its length.
  std::pair<LLVMValueRef, uint32_t> stringArray(uint32_t i, const std::vector<uint32_t>& cells) {
    if (cells.empty()) return {LLVMConstNull(x.ptr), 0};
    LLVMValueRef array = buffer(BufNames, strTy, cells.size(), "names");
    for (uint32_t k = 0; k < cells.size(); ++k) {
      LLVMValueRef v = value(i, cells[k]);
      if (LLVMTypeOf(v) != strTy) v = stringConstant("");
      LLVMValueRef index = x.ci64(k);
      LLVMSetAlignment(LLVMBuildStore(b, v, LLVMBuildGEP2(b, strTy, array, &index, 1, "")), 8);
    }
    return {array, static_cast<uint32_t>(cells.size())};
  }
  // An argument list as vams_arg cells (the interpreter's argOf).
  // An argument list as vams_arg cells (the interpreter's argOf), compactly: a constant
  // template of the cells (kinds, flags, widths, constants) and, for the cells whose value
  // is computed, the value in this call site's own buffers (numbers, strings) at the
  // same index; vams_dev_task / vams_dev_call (runtime/vams_device.c) assemble the cells
  // and call the library. A flattened hierarchy has thousands of such call sites: a few
  // instructions each instead of tens. Returns the template and the count.
  struct ArgList {
    LLVMValueRef tmpl, nums, strs;
    uint32_t n;
  };
  ArgList argCells(uint32_t i, const std::vector<uint32_t>& cells) {
    LLVMValueRef null = LLVMConstNull(x.ptr);
    if (cells.empty()) return {null, null, null, 0};
    LLVMValueRef nums = nullptr, strs = nullptr;  // this call site's own buffers (entryAlloca)
    std::array<LLVMTypeRef, 8> fields{x.i8, x.i8, LLVMInt16TypeInContext(x.c), x.i32, x.f64, x.i64, x.ptr, x.i64};
    LLVMTypeRef cellTy = LLVMStructTypeInContext(x.c, fields.data(), 8, 0);
    std::vector<LLVMValueRef> tmpl;
    for (uint32_t k = 0; k < cells.size(); ++k) {
      const ir::Inst& a = body.insts[cells[k]];
      uint32_t cls = a.c == kNone32 ? 0 : a.c;
      uint8_t kind = VAMS_ARG_REAL, flags = 0;
      uint16_t width = 0;
      uint32_t dynamic = 0;
      double real = 0.0;
      int64_t integer = 0;
      LLVMValueRef str = LLVMConstNull(x.ptr);
      uint64_t len = 0;
      const ir::Inst* v = a.a == kNone32 ? nullptr : &body.insts[a.a];
      const bool constant = v && static_cast<AOp>(v->op) == AOp::Const;
      if ((cls & argclass::kNull) || a.a == kNone32) {
        kind = VAMS_ARG_NULL;
      } else if (a.type == Type::String) {
        kind = VAMS_ARG_STRING;
        if (cls & argclass::kLiteral) flags = VAMS_ARG_LITERAL;
        if (constant && v->type == Type::String) {
          const std::string& text = m.strings[static_cast<size_t>(m.consts[v->a])];
          str = x.cstring(text);
          len = text.size();
        } else {
          LLVMValueRef sv = value(i, cells[k]);
          if (LLVMTypeOf(sv) == strTy) {
            dynamic = 2;
            LLVMValueRef index = x.ci64(k);
            if (!strs) strs = buffer(BufStrs, strTy, cells.size(), "strs");
            LLVMSetAlignment(LLVMBuildStore(b, sv, LLVMBuildGEP2(b, strTy, strs, &index, 1, "")), 8);
          }
        }
      } else if (a.type ==
                 Type::Long) {  // the 64 bits as the integer (AmirMachine::argOf); a wider value is them sign-extended
        uint32_t w = cls & argclass::kBitsMask;
        kind = VAMS_ARG_INTEGER;
        if (w == 0 || (cls & argclass::kSigned)) flags = VAMS_ARG_SIGNED;
        width = static_cast<uint16_t>(w ? w : 64);
        if (a.c != kNone32 && (cls & argclass::kTime)) flags |= VAMS_ARG_TIME;
        if (constant) {
          integer = std::bit_cast<int64_t>(m.consts[v->a]);
          real = static_cast<double>(integer);
        } else {
          dynamic = 3;  // runtime/vams_device.c assemble: num[k] holds the bits
          if (!nums) nums = buffer(BufNums, x.f64, cells.size(), "nums");
          storeAt(value(i, cells[k]), nums, k);
        }
      } else {
        if (a.type == Type::Integer) {
          uint32_t w = cls & argclass::kBitsMask;
          kind = VAMS_ARG_INTEGER;
          if (w == 0 || (cls & argclass::kSigned)) flags = VAMS_ARG_SIGNED;
          width = static_cast<uint16_t>(w ? w : 32);
        }
        if (a.c != kNone32 && (cls & argclass::kTime))
          flags |= VAMS_ARG_TIME;  // a $monitor ignores a change of it alone (AmirMachine::argOf)
        if (constant) {
          real = m.consts[v->a];
          integer = std::isfinite(real) ? (std::isnan(real)                 ? 0
                                           : real >= 9.2233720368547758e18  ? INT64_MAX
                                           : real <= -9.2233720368547758e18 ? INT64_MIN
                                                                            : static_cast<int64_t>(real))
                                        : 0;
        } else {
          dynamic = 1;
          if (!nums) nums = buffer(BufNums, x.f64, cells.size(), "nums");
          storeAt(value(i, cells[k]), nums, k);
        }
      }
      std::array<LLVMValueRef, 8> f{LLVMConstInt(x.i8, kind, 0),
                                    LLVMConstInt(x.i8, flags, 0),
                                    LLVMConstInt(LLVMInt16TypeInContext(x.c), width, 0),
                                    x.ci32(dynamic),
                                    LLVMConstReal(x.f64, real),
                                    LLVMConstInt(x.i64, static_cast<uint64_t>(integer), 1),
                                    str,
                                    x.ci64(len)};
      tmpl.push_back(LLVMConstStructInContext(x.c, f.data(), 8, 0));
    }
    LLVMValueRef g = x.privateConstant(LLVMConstArray2(cellTy, tmpl.data(), tmpl.size()), ".args");
    LLVMSetAlignment(g, 8);
    return {g, nums ? nums : null, strs ? strs : null, static_cast<uint32_t>(cells.size())};
  }
  LLVMValueRef functionAddress(const char* name) {
    LLVMValueRef f = LLVMGetNamedFunction(x.mod, name);
    if (!f) f = LLVMAddFunction(x.mod, name, LLVMFunctionType(x.voidTy, nullptr, 0, 0));
    return f;
  }
  std::vector<uint32_t> cellsOf(const ir::Inst& in) const {
    std::vector<uint32_t> cells;
    for (uint32_t cell = in.b; cell != kNone32; cell = body.insts[cell].b) cells.push_back(cell);
    return cells;
  }
  // sum over k of partials[k] * d(cells[k]): the interpreter's accumulation, a zero partial skipped.
  template <class Partial>
  void chain(uint32_t i, const std::vector<uint32_t>& cells, Partial&& partial) {
    tangents(i, [&](uint32_t u) {
      LLVMValueRef t = zero;
      for (size_t k = 0; k < cells.size(); ++k) {
        LLVMValueRef p = partial(k);
        if (!p) continue;
        t = select(LLVMBuildFCmp(b, LLVMRealOEQ, p, zero, ""), t, fadd(t, scaled(p, tangent(cells[k], u))));
      }
      return t;
    });
  }

  // Small signal: d(out) = (re + j im) d(a), the interpreter's acGain (columns u < W are
  // real parts, W + u imaginary ones).
  LLVMValueRef gainColumn(uint32_t a, uint32_t u, LLVMValueRef re, LLVMValueRef im) {
    const uint32_t W = D.W;
    auto term = [&](LLVMValueRef k, LLVMValueRef t) {
      return select(LLVMBuildFCmp(b, LLVMRealUNE, t, zero, ""), fmul(k, t), zero);
    };
    if (u < W) return fsub(term(re, tangent(a, u)), term(im, tangent(a, u + W)));
    return fadd(term(re, tangent(a, u)), term(im, tangent(a, u - W)));
  }
  void acGain(uint32_t i, uint32_t a, LLVMValueRef re, LLVMValueRef im) {
    tangents(i, [&](uint32_t u) { return gainColumn(a, u, re, im); });
  }

  void callOp(uint32_t i, const ir::Inst& in) {
    Builtin bi = static_cast<Builtin>(in.a);
    std::vector<uint32_t> cells = cellsOf(in);
    if (device_ && bi != Builtin::Limit && bi != Builtin::Ddx) return deviceCall(i, bi, cells);
    if (bi == Builtin::TableModel) return tableModel(i, in, cells);
    if (info(bi).cls == BuiltinClass::Impure) return callImpure(i, in, cells);
    switch (bi) {
      case Builtin::InitialStep:
      case Builtin::FinalStep: {
        auto [names, n] = stringArray(i, cells);
        LLVMValueRef r = runtime(bi == Builtin::InitialStep ? "vams_op_initial_step" : "vams_op_final_step", x.i32,
                                 {step, names, x.ci32(n)});
        val_[i] = number(LLVMBuildICmp(b, LLVMIntNE, r, x.ci32(0), ""));
        return;
      }
      case Builtin::Limit:
        if (!point()) return limit(i, cells);
        break;
      case Builtin::Ddx: {  // the tangent of argument 0 along the unknown argument 1 names; itself constant
        uint32_t index = static_cast<uint32_t>(m.consts[body.insts[body.insts[cells[1]].a].a]);
        val_[i] = index < U ? tangent(cells[0], index) : zero;
        return;
      }
      default: break;
    }
    RuntimeOp op = runtimeOp(bi);
    const uint32_t n = static_cast<uint32_t>(cells.size());
    LLVMValueRef args = buffer(BufArgs, x.f64, std::max(n, 1u), "args"),
                 partials = buffer(BufPartials, x.f64, std::max(n, 1u), "partials");
    for (uint32_t k = 0; k < n; ++k) {  // numeric arguments in source order; an omitted one (or a string) is NaN
      const ir::Inst& a = body.insts[cells[k]];
      bool omitted = a.a == kNone32 || (a.c != kNone32 && (a.c & argclass::kNull)) || a.type == Type::String;
      storeAt(omitted ? c(std::nan("")) : value(i, cells[k]), args, k);
      storeAt(zero, partials, k);
    }
    LLVMValueRef acc = opState(opAcc, in.c), nxt = opState(opNext, in.c);
    storeField(LLVMConstInt(x.i8, 0, 0), nxt, offsetof(vams_op_state, flags), 1);
    val_[i] = runtime(op.symbol, x.f64, {step, acc, nxt, args, x.ci32(n), partials});
    // The site's requests: the earliest of the evaluation wins.
    LLVMValueRef flags = LLVMBuildLoad2(b, x.i8, bytes(nxt, offsetof(vams_op_state, flags)), "");
    auto has = [&](unsigned bit) {
      return LLVMBuildICmp(b, LLVMIntNE, LLVMBuildAnd(b, flags, LLVMConstInt(x.i8, bit, 0), ""),
                           LLVMConstInt(x.i8, 0, 0), "");
    };
    LLVMValueRef retry = loadField(nxt, offsetof(vams_op_state, retry_at), x.f64),
                 was = loadField(env, offsetof(vams_env, retry_at), x.f64);
    LLVMValueRef earlier =
        select(LLVMBuildFCmp(b, LLVMRealUNO, was, was, ""), retry, select(less(retry, was), retry, was));
    storeField(select(has(VAMS_OP_RETRY), earlier, was), env, offsetof(vams_env, retry_at), 8);
    LLVMValueRef bp = loadField(nxt, offsetof(vams_op_state, breakpoint), x.f64),
                 bpWas = loadField(env, offsetof(vams_env, breakpoint), x.f64);
    storeField(select(has(VAMS_OP_BREAKPOINT), select(less(bp, bpWas), bp, bpWas), bpWas), env,
               offsetof(vams_env, breakpoint), 8);
    chain(i, cells, [&](size_t k) { return loadAt(partials, k); });
    if (ss() && !cells.empty() && acOpOf(bi) != VAMS_AC_NONE) {  // a frequency response (vamssim) where it has one
      LLVMValueRef parts = buffer(BufNums, x.f64, 2, "gain");
      LLVMValueRef omega = select(LLVMBuildICmp(b, LLVMIntEQ, mode_, x.ci32(1), ""), dt, c(-1.0));
      LLVMValueRef has = runtime("vams_op_ac_gain", x.i32,
                                 {step, x.ci32(acOpOf(bi)), acc, args, x.ci32(n), omega, at(parts, 0), at(parts, 1)});
      LLVMValueRef ok = LLVMBuildICmp(b, LLVMIntNE, has, x.ci32(0), "");
      LLVMValueRef re = loadAt(parts, 0), im = loadAt(parts, 1);
      const Set& d = D.dep[i];
      for (size_t k = 0; k < d.size(); ++k) tan_[i][k] = select(ok, gainColumn(cells[0], d[k], re, im), tan_[i][k]);
    }
    if (!point() && D.auxOf[i] != kNone32 && D.auxCol(D.auxOf[i]).kind == CfgDeps::Aux::Dyn) {
      // absdelay(x, td): in a small-signal analysis x e^{-j w td} where the large-signal
      // Jacobian has partial * dx. Kept: td, the partial, dx per column of the table.
      const uint32_t site = D.auxCol(D.auxOf[i]).index, col = D.auxOf[i];
      if (dynSite_) {
        storeAt(n > 1 ? loadAt(args, 1) : zero, dynSite_, 2 * site);
        storeAt(n > 0 ? loadAt(partials, 0) : zero, dynSite_, 2 * site + 1);
      }
      for (uint32_t e = 0; e < T_->dyn.size(); ++e)
        if (T_->dyn[e].site == site && dynDx_ && !cells.empty()) storeAt(tangent(cells[0], T_->dyn[e].col), dynDx_, e);
      const Set& d = D.dep[i];
      auto it = std::ranges::lower_bound(d, col);
      if (it != d.end() && *it == col) {
        if (!W_)
          tan_[i][static_cast<size_t>(it - d.begin())] = one;
        else if (tanNeeded_[i]) {
          LLVMValueRef& v = vec_[i][place_[col] / W_];
          v = LLVMBuildInsertElement(b, orZeros(v), one, x.ci32(place_[col] % W_), "");
        }
      }
    }
  }

  // $limit in the node form: vams_dev_limit (runtime/vams_device.c) limits the access as
  // the caller asks (vams_env.lim_flags) and keeps the limited value. Derivatives: along
  // every unknown, the access's (the Jacobian is the one of the limited point, as SPICE
  // devices stamp it); along the call's own column, 1, so that the rows' tangents along it
  // give the limiting right-hand side (auxRow).
  void limit(uint32_t i, const std::vector<uint32_t>& cells) {
    const uint32_t col = D.auxOf[i];
    const CfgDeps::AuxCol& a = D.auxCol(col);
    const NodeTable::Limit& site = T_->limits[a.index];
    LLVMValueRef access = cells.empty() ? zero : value(i, cells[0]);
    const uint32_t n = cells.size() > 2 ? static_cast<uint32_t>(cells.size() - 2) : 0;
    LLVMValueRef args = buffer(BufArgs, x.f64, std::max(n, 1u), "limit_args");
    for (uint32_t k = 0; k < n; ++k) {
      const ir::Inst& c = body.insts[cells[k + 2]];
      bool omitted = c.a == kNone32 || c.type == Type::String;
      storeAt(omitted ? LLVMConstReal(x.f64, std::nan("")) : value(i, cells[k + 2]), args, k);
    }
    LLVMValueRef lim =
        device_ ? deviceLimit(a.index, site.kind, access, args, n)
                : runtime("vams_dev_limit", x.f64, {env, x.ci32(a.index), x.ci32(site.kind), access, args, x.ci32(n)});
    val_[i] = lim;
    store(fsub(lim, access), delta_[a.index]);
    if (W_)
      return vectors(i, [&](uint32_t g) {
        LLVMValueRef t = cells.empty() ? nullptr : vectorOf(cells[0], g);
        return place_[col] / W_ == g ? LLVMBuildInsertElement(b, orZeros(t), one, x.ci32(place_[col] % W_), "") : t;
      });
    tangents(i, [&](uint32_t u) { return u == col ? one : cells.empty() ? zero : tangent(cells[0], u); });
  }

  // $table_model: the run-time library's (vams_op_table_model) through vams_dev_table, with
  // the call site's state (the data it captured) and the partials along its arguments.
  void tableModel(uint32_t i, const ir::Inst& in, const std::vector<uint32_t>& cells) {
    ArgList a = argCells(i, cells);
    const uint32_t n = static_cast<uint32_t>(cells.size());
    LLVMValueRef partials = buffer(BufPartials, x.f64, std::max(n, 1u), "partials");
    for (uint32_t k = 0; k < n; ++k) storeAt(zero, partials, k);
    LLVMValueRef acc = opState(opAcc, in.c), nxt = opState(opNext, in.c);
    useCtx();
    val_[i] = runtime(
        "vams_dev_table", x.f64,
        {functionAddress("vams_op_table_model"), ctx, step, acc, nxt, a.tmpl, x.ci32(a.n), a.nums, a.strs, partials});
    chain(i, cells, [&](size_t k) { return loadAt(partials, k); });
  }

  // A function with an effect or a string result, or one that asks the simulator.
  void callImpure(uint32_t i, const ir::Inst& in, const std::vector<uint32_t>& cells) {
    Builtin bi = static_cast<Builtin>(in.a);
    if (bi == Builtin::Simparam && simparam(i, cells)) return;
    useCtx();
    if (bi == Builtin::ScanItem) {  // item k of the last scan, as the type of the variable it goes to
      LLVMValueRef k = LLVMBuildFPToUI(b, cells.empty() ? zero : value(i, cells[0]), x.i32, "");
      if (in.type == Type::String)
        val_[i] = runtime("vams_sys_scan_string", strTy, {ctx, k});
      else if (in.type == Type::Integer)
        val_[i] = LLVMBuildSIToFP(b, runtime("vams_sys_scan_integer", x.i64, {ctx, k}), x.f64, "");
      else
        val_[i] = runtime("vams_sys_scan_real", x.f64, {ctx, k});
      return;
    }
    RuntimeFn fn = runtimeFn(bi);
    ArgList a = argCells(i, cells);
    val_[i] = runtime(fn.strFn ? "vams_dev_call_str" : "vams_dev_call", fn.strFn ? strTy : x.f64,
                      {functionAddress(fn.symbol), ctx, a.tmpl, x.ci32(a.n), a.nums, a.strs});
  }

  // $simparam of a constant name without a call: the step's iteration, or the caller's table of
  // numbers (vams_env.simparam). False: vams_sys_simparam has to look the name up.
  bool simparam(uint32_t i, const std::vector<uint32_t>& cells) {
    const std::optional<std::string> name = cells.empty() ? std::nullopt : constantText(m, cells[0]);
    if (!name) return false;
    if (*name == "iteration") {
      LLVMValueRef v = LLVMBuildLoad2(b, x.i32, bytes(step, offsetof(vams_step, iteration)), "");
      LLVMSetAlignment(v, 4);
      val_[i] = LLVMBuildSIToFP(b, v, x.f64, "");
      return true;
    }
    const std::vector<std::string> names = cfgSimparams(m);
    const uint64_t k = static_cast<uint64_t>(std::ranges::find(names, *name) - names.begin());
    const ir::Inst* second = cells.size() > 1 ? &body.insts[cells[1]] : nullptr;
    if (second && second->type == Type::Long) return false;
    const bool fallback = second && second->a != kNone32 && second->type != Type::String &&
                          !(second->c != kNone32 && (second->c & argclass::kNull));
    LLVMValueRef other = fallback ? value(i, cells[1]) : zero;
    LLVMValueRef table = loadField(env, offsetof(vams_env, simparam), x.ptr);
    if (fallback && x.opt.emit == EmitKind::Osdi) {  // there is a table (vams_device.c)
      LLVMValueRef v = loadAt(table, k);
      val_[i] = select(LLVMBuildICmp(b, LLVMIntEQ, LLVMBuildBitCast(b, v, x.i64, ""), x.ci64(VAMS_SIMPARAM_ABSENT), ""),
                       other, v);
      return true;
    }
    LLVMBasicBlockRef read = block("simparam"), ask = block("simparam_ask"), join = block("simparam_known");
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, table, LLVMConstNull(x.ptr), ""), ask, read);
    LLVMPositionBuilderAtEnd(b, read);
    LLVMValueRef v = loadAt(table, k), absent = LLVMBuildICmp(b, LLVMIntEQ, LLVMBuildBitCast(b, v, x.i64, ""),
                                                              x.ci64(VAMS_SIMPARAM_ABSENT), "");
    LLVMValueRef known = v;
    LLVMBasicBlockRef readEnd = LLVMGetInsertBlock(b);
    if (cells.size() > 1) {
      known = select(absent, other, v);
      LLVMBuildBr(b, join);
    } else {
      LLVMBuildCondBr(b, absent, ask, join);
    }
    LLVMPositionBuilderAtEnd(b, ask);
    useCtx();  // a name the simulator does not have, and no default: a failure
    ArgList a = argCells(i, cells);
    LLVMValueRef asked =
        runtime("vams_dev_call", x.f64,
                {functionAddress(runtimeFn(Builtin::Simparam).symbol), ctx, a.tmpl, x.ci32(a.n), a.nums, a.strs});
    LLVMBasicBlockRef askEnd = LLVMGetInsertBlock(b);
    LLVMBuildBr(b, join);
    LLVMPositionBuilderAtEnd(b, join);
    val_[i] = LLVMBuildPhi(b, x.f64, "");
    LLVMAddIncoming(val_[i], &known, &readEnd, 1);
    LLVMAddIncoming(val_[i], &asked, &askEnd, 1);
    return true;
  }

  // A system task through the run-time library, as AmirMachine::sysTask calls it: a
  // $monitor's end-of-body check names its site in what's bits 16..31; a task of an analog
  // initial block goes through vams_sys_initial_task.
  void sysTask(const ir::Inst& in) {
    if (in.flags & ir::kToldLater) {  // the observer of the accepted point says it (vams_osdi.c, say)
      LLVMSetAlignment(LLVMBuildStore(b, x.ci32(1), bytes(env, offsetof(vams_env, untold))), 4);
      return;
    }
    std::vector<uint32_t> cells = cellsOf(in);
    if (device_) return deviceTask(static_cast<SysTask>(in.a), cells);
    RuntimeTask task = runtimeTask(static_cast<SysTask>(in.a));
    uint32_t what = task.what;
    // A warning of a compact model, printed at every evaluation while its card asks for it.
    if (const uint32_t variant = what & 0xff; in.flags == 0 && cells.size() == 1 &&
                                              std::string_view(task.symbol) == "vams_sys_display" &&
                                              variant <= VAMS_STROBE)
      if (std::optional<std::string> text = constantText(m, cells[0]);
          text && text->find('%') == std::string::npos && text->find('\0') == std::string::npos) {
        if (variant != VAMS_WRITE) *text += '\n';
        useCtx();
        runtime("vams_ctx_line", x.voidTy,
                {ctx, x.ci32(variant), x.cstring(*text), x.ci32(static_cast<uint32_t>(text->size()))});
        return;
      }
    // Of arguments that follow from the card, the line is made once.
    LLVMBasicBlockRef done = nullptr;
    if (in.flags == 0 && std::string_view(task.symbol) == "vams_sys_display" && (what & 0xff) <= VAMS_STROBE &&
        std::ranges::all_of(cells, [&](uint32_t cell) {
          const uint32_t from = body.insts[cell].a;
          return from == kNone32 || static_cast<AOp>(body.insts[from].op) == AOp::Const ||
                 (plan && plan->cached(from) && !plan->isWarm(from));
        })) {
      useCtx();
      LLVMBasicBlockRef make = block("text_made");
      done = block("text_done");
      LLVMValueRef again =
          runtime("vams_ctx_again", x.i32,
                  {ctx, x.ci32(what & 0xff), x.ci32(static_cast<uint32_t>(&in - body.insts.data()) + 1)});
      LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntNE, again, x.ci32(0), ""), done, make);
      LLVMPositionBuilderAtEnd(b, make);
    }
    ArgList a = argCells(kNone32, cells);
    if (!done) useCtx();
    if (in.flags & ir::kMonitorEmit) what |= (static_cast<uint32_t>(&in - body.insts.data()) % 65535u + 1u) << 16;
    if (!(in.flags & ir::kMonitorEmit) && (in.flags & ir::kInitialTask)) {
      runtime("vams_dev_task_wrapped", x.voidTy,
              {functionAddress("vams_sys_initial_task"), functionAddress(task.symbol), ctx, x.ci32(what), a.tmpl,
               x.ci32(a.n), a.nums, a.strs});
      return;
    }
    runtime("vams_dev_task", x.voidTy,
            {functionAddress(task.symbol), ctx, x.ci32(what), a.tmpl, x.ci32(a.n), a.nums, a.strs});
    if (!done) return;
    LLVMBuildBr(b, done);
    LLVMPositionBuilderAtEnd(b, done);
  }

  // ---- a GPU's kernels: what the run-time library does elsewhere, without it -----------------------
  // Each has the bits of the function it stands for (named at each), which test_gpu.cpp compares.
  void enterDevice() {
    effects_ = LLVMBuildAlloca(b, x.i32, "effects");
    bound_ = slot();
    store(x.ci32(0), effects_);
    simparams_ = cfgSimparams(m);
    given_ = cfgGiven(m).value_or(std::vector<uint32_t>());
    for (const ir::Inst& in : body.insts)
      usesBound_ = usesBound_ || (static_cast<AOp>(in.op) == AOp::SysTask && !x.opt.skipSysTasks &&
                                  static_cast<SysTask>(in.a) == SysTask::BoundStep);
  }
  void effect(LLVMValueRef bits) { store(LLVMBuildOr(b, LLVMBuildLoad2(b, x.i32, effects_, ""), bits, ""), effects_); }
  LLVMValueRef finalStatus() {
    LLVMValueRef s = LLVMBuildLoad2(b, x.i32, status, "");
    if (device_) s = LLVMBuildOr(b, s, LLVMBuildLoad2(b, x.i32, effects_, ""), "");
    if (dense_) store(LLVMBuildUIToFP(b, s, x.f64, ""), laneAt(x.f64, groupField_.at(kStatusField), x.ci64(0)));
    return s;
  }
  LLVMValueRef laneWord(size_t field) {  // a 32-bit field of vams_lane_env
    if (dense_) return groupField_.at(field);
    LLVMValueRef v = LLVMBuildLoad2(b, x.i32, bytes(env, field), "");
    LLVMSetAlignment(v, 4);
    return v;
  }
  // Element k of this instance in an array of vams_lane_env (shift: from the instance's lane to another).
  LLVMValueRef laneAt(LLVMTypeRef ty, LLVMValueRef base, LLVMValueRef k, LLVMValueRef shift = nullptr) {
    LLVMValueRef index = LLVMBuildAdd(b, LLVMBuildMul(b, k, envStride_, ""), lane_, "");
    if (shift) index = LLVMBuildAdd(b, index, shift, "");
    return LLVMBuildGEP2(b, ty, base, &index, 1, "");
  }
  // `made(array)` where vams_lane_env has the array, else `fallback`.
  template <class F>
  LLVMValueRef laneInput(size_t field, LLVMValueRef fallback, F&& made) {
    if (dense_) return made(groupField_.at(field));
    LLVMValueRef array = loadField(env, field, x.ptr);
    LLVMBasicBlockRef from = LLVMGetInsertBlock(b), read = block("given"), join = block("input");
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, array, LLVMConstNull(x.ptr), ""), join, read);
    LLVMPositionBuilderAtEnd(b, read);
    LLVMValueRef v = made(array);
    LLVMBasicBlockRef readEnd = LLVMGetInsertBlock(b);
    LLVMBuildBr(b, join);
    LLVMPositionBuilderAtEnd(b, join);
    LLVMValueRef phi = LLVMBuildPhi(b, x.f64, "");
    LLVMAddIncoming(phi, &fallback, &from, 1);
    LLVMAddIncoming(phi, &v, &readEnd, 1);
    return phi;
  }
  // Whether the analysis is one of those `names` are (constant texts: gpuGaps): analysisIs, asked
  // now for every analysis there is.
  LLVMValueRef analysisIn(const std::vector<uint32_t>& cells) {
    uint32_t mask = 0;
    for (size_t k = 0; k < cells.size(); ++k) {
      const std::string name = constantText(m, cells[k]).value_or("");
      const vams_str text{name.data(), name.size()};
      vams_step at{};
      for (uint32_t a = 0; a < 32; ++a) {
        at.analysis = static_cast<uint8_t>(a);
        if (vams_sys_analysis(&at, &text, 1)) mask |= 1u << a;
      }
    }
    LLVMValueRef kind = LLVMBuildAnd(b, laneWord(offsetof(vams_lane_env, analysis)), x.ci32(31), "");
    return LLVMBuildICmp(b, LLVMIntNE, LLVMBuildAnd(b, LLVMBuildLShr(b, x.ci32(mask), kind, ""), x.ci32(1), ""),
                         x.ci32(0), "");
  }
  LLVMValueRef flagWord(size_t field) { return LLVMBuildICmp(b, LLVMIntNE, laneWord(field), x.ci32(0), ""); }

  void deviceCall(uint32_t i, Builtin bi, const std::vector<uint32_t>& cells) {
    const ir::Inst& in = body.insts[i];
    auto arg = [&](size_t k) {
      return k < cells.size() ? value(i, cells[k]) : zero;
    };
    auto omitted = [&](size_t k) {
      return k >= cells.size() || body.insts[cells[k]].a == kNone32 || body.insts[cells[k]].type == Type::String;
    };
    switch (bi) {
      case Builtin::Analysis: val_[i] = number(analysisIn(cells)); return;
      case Builtin::InitialStep:
      case Builtin::FinalStep: {
        LLVMValueRef on = flagWord(bi == Builtin::InitialStep ? offsetof(vams_lane_env, initial_step)
                                                              : offsetof(vams_lane_env, final_step));
        val_[i] = number(cells.empty() ? on : LLVMBuildAnd(b, on, analysisIn(cells), ""));
        return;
      }
      case Builtin::AnalogInitial: val_[i] = number(flagWord(offsetof(vams_lane_env, analog_initial))); return;
      case Builtin::Mfactor:
        val_[i] = laneInput(offsetof(vams_lane_env, mfactor), one, [&](LLVMValueRef a) {
          LLVMValueRef mf = load(laneAt(x.f64, a, x.ci64(0)));
          return select(LLVMBuildFCmp(b, LLVMRealOEQ, mf, zero, ""), one, mf);
        });
        return;
      case Builtin::ParamGiven:
      case Builtin::PortConnected: {
        const bool card = bi == Builtin::ParamGiven;
        LLVMValueRef k = LLVMBuildFPToUI(b, arg(0), x.i64, "");
        if (dense_) {  // a number per flag that is read (cfgGiven: the index is a constant)
          if (card) k = x.ci64(static_cast<uint64_t>(std::ranges::find(given_, constantIndex(m, in)) - given_.begin()));
          val_[i] = load(laneAt(
              x.f64,
              groupField_.at(card ? offsetof(vams_lane_env, param_given) : offsetof(vams_lane_env, port_connected)),
              k));
          return;
        }
        val_[i] = laneInput(card ? offsetof(vams_lane_env, param_given) : offsetof(vams_lane_env, port_connected),
                            card ? zero : one, [&](LLVMValueRef a) {
                              LLVMValueRef flag =
                                  LLVMBuildLoad2(b, x.i8, laneAt(x.i8, a, k, card ? cardShift_ : nullptr), "");
                              return number(LLVMBuildICmp(b, LLVMIntNE, flag, LLVMConstInt(x.i8, 0, 0), ""));
                            });
        return;
      }
      case Builtin::Simparam: {  // vams_sys_simparam
        const std::string name = cells.empty() ? std::string() : constantText(m, cells[0]).value_or("");
        if (name == "iteration") {
          val_[i] = LLVMBuildSIToFP(b, laneWord(offsetof(vams_lane_env, iteration)), x.f64, "");
          return;
        }
        const uint64_t k = static_cast<uint64_t>(std::ranges::find(simparams_, name) - simparams_.begin());
        LLVMValueRef v =
            laneInput(offsetof(vams_lane_env, simparam), c(std::nan("")), [&](LLVMValueRef a) { return loadAt(a, k); });
        LLVMValueRef absent = LLVMBuildFCmp(b, LLVMRealUNO, v, v, "");
        if (cells.size() > 1)
          val_[i] = select(absent, omitted(1) ? zero : arg(1), v);
        else {  // no such parameter and no default: the evaluation cannot be used
          effect(select(absent, x.ci32(VAMS_STATUS_FATAL), x.ci32(0)));
          val_[i] = select(absent, zero, v);
        }
        return;
      }
      default:
        fail("`" + std::string(kBuiltins[idx(bi)].spelling) + "` in a GPU kernel");
        val_[i] = zero;
        return;
    }
  }
  // The system tasks by their effect (vams_sys_severity, _control, _solver, _display); text is the CPU's (VAMS_STATUS_TEXT).
  void deviceTask(SysTask t, const std::vector<uint32_t>& cells) {
    const SysTaskKind kind = info(t).kind;
    const bool given = !cells.empty() && body.insts[cells[0]].a != kNone32 &&
                       !(body.insts[cells[0]].c != kNone32 && (body.insts[cells[0]].c & argclass::kNull)) &&
                       body.insts[cells[0]].type != Type::String;
    auto first = [&](double fallback) {
      if (!given) return c(fallback);
      LLVMValueRef v = value(kNone32, cells[0]);
      return body.insts[cells[0]].type == Type::Long ? LLVMBuildSIToFP(b, LLVMBuildBitCast(b, v, x.i64, ""), x.f64, "")
                                                     : v;
    };
    uint32_t bits = 0;
    switch (kind) {
      case SysTaskKind::Display: bits = VAMS_STATUS_TEXT; break;
      case SysTaskKind::Severity:
        bits = VAMS_STATUS_TEXT | (t == SysTask::Error ? VAMS_STATUS_ERROR : 0);
        if (t == SysTask::Fatal) {  // the last call's finish number
          store(LLVMBuildAnd(b, LLVMBuildLoad2(b, x.i32, effects_, ""), x.ci32(~VAMS_STATUS_FATAL2), ""), effects_);
          effect(select(LLVMBuildFCmp(b, LLVMRealOEQ, first(1.0), c(2.0), ""),
                        x.ci32(VAMS_STATUS_FATAL | VAMS_STATUS_FATAL2), x.ci32(VAMS_STATUS_FATAL)));
        }
        break;
      case SysTaskKind::Control:
        bits = t == SysTask::Stop ? VAMS_STATUS_STOP : VAMS_STATUS_FINISH;
        effect(select(LLVMBuildFCmp(b, LLVMRealOGE, first(1.0), one, ""), x.ci32(VAMS_STATUS_TEXT), x.ci32(0)));
        break;
      case SysTaskKind::Solver:
        if (t == SysTask::BoundStep) {
          LLVMValueRef v = first(INFINITY), was = load(bound_);
          store(select(LLVMBuildAnd(b, greater(v, zero), less(v, was), ""), v, was), bound_);
          return;
        }
        bits = VAMS_STATUS_DISCONTINUITY;  // a degree that rounds below 0 is a veto: std::round(v) < 0, so v <= -0.5
        effect(select(LLVMBuildFCmp(b, LLVMRealOLE, first(0.0), c(-0.5), ""), x.ci32(VAMS_STATUS_VETO), x.ci32(0)));
        break;
      default: return fail("`" + std::string(info(t).spelling) + "` in a GPU kernel");
    }
    effect(x.ci32(bits));
  }

  // vams_dev_limit with the built-in limiting functions (runtime/vams_device.c), without branches.
  LLVMValueRef deviceLimit(uint32_t site, uint32_t kind, LLVMValueRef access, LLVMValueRef args, uint32_t n) {
    static constexpr uint32_t kNeeds[VAMS_LIM_KINDS] = {2, 1, 0, 1};
    LLVMValueRef v = access;
    if (kind < VAMS_LIM_KINDS && n >= kNeeds[kind]) {
      LLVMValueRef flags = laneWord(offsetof(vams_lane_env, lim_flags));
      auto has = [&](uint32_t bit) {
        return LLVMBuildICmp(b, LLVMIntNE, LLVMBuildAnd(b, flags, x.ci32(bit), ""), x.ci32(0), "");
      };
      LLVMValueRef init = has(VAMS_LIM_INIT), any = has(VAMS_LIM_INIT | VAMS_LIM_ENABLE);
      LLVMValueRef old = laneInput(offsetof(vams_lane_env, lim_prev), zero,
                                   [&](LLVMValueRef a) { return load(laneAt(x.f64, a, x.ci64(site))); });
      auto [limited, seed, moved] = limitFunction(kind, access, old, args);
      LLVMValueRef r = select(init, seed, limited);
      moved = LLVMBuildOr(b, init, moved, "");
      LLVMValueRef nan = LLVMBuildFCmp(b, LLVMRealUNO, r, r, "");
      r = select(nan, access, r);
      moved = LLVMBuildOr(b, moved, LLVMBuildFCmp(b, LLVMRealUNE, r, access, ""), "");
      v = select(any, r, access);
      effect(select(LLVMBuildAnd(b, any, moved, ""), x.ci32(VAMS_STATUS_LIMITED), x.ci32(0)));
    }
    if (dense_) {
      store(v, laneAt(x.f64, groupField_.at(offsetof(vams_lane_env, lim_next)), x.ci64(site)));
      return v;
    }
    LLVMValueRef next = loadField(env, offsetof(vams_lane_env, lim_next), x.ptr);
    LLVMBasicBlockRef write = block("lim_next"), on = block("limited");
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, next, LLVMConstNull(x.ptr), ""), on, write);
    LLVMPositionBuilderAtEnd(b, write);
    store(v, laneAt(x.f64, next, x.ci64(site)));
    LLVMBuildBr(b, on);
    LLVMPositionBuilderAtEnd(b, on);
    return v;
  }
  struct Limited {
    LLVMValueRef value, seed, moved;  // the limited value, the first iterate's, whether the function says it moved
  };
  Limited limitFunction(uint32_t kind, LLVMValueRef vnew, LLVMValueRef vold, LLVMValueRef args) {
    LLVMValueRef no = LLVMConstInt(x.i1, 0, 0);
    auto ge = [&](LLVMValueRef a, LLVMValueRef y) {
      return LLVMBuildFCmp(b, LLVMRealOGE, a, y, "");
    };
    auto le = [&](LLVMValueRef a, LLVMValueRef y) {
      return LLVMBuildFCmp(b, LLVMRealOLE, a, y, "");
    };
    auto ne = [&](LLVMValueRef a, LLVMValueRef y) {
      return LLVMBuildFCmp(b, LLVMRealUNE, a, y, "");
    };
    auto both = [&](LLVMValueRef a, LLVMValueRef y) {
      return LLVMBuildAnd(b, a, y, "");
    };
    switch (kind) {
      case VAMS_LIM_PNJLIM: {  // vams_dev_pnjlim
        LLVMValueRef vt = loadAt(args, 0), vcrit = loadAt(args, 1);
        LLVMValueRef far = both(greater(vnew, vcrit), greater(intrinsic("llvm.fabs", fsub(vnew, vold)), fadd(vt, vt))),
                     forward = greater(vold, zero);
        LLVMValueRef arg = select(forward, fadd(one, fdiv(fsub(vnew, vold), vt)), fdiv(vnew, vt));
        LLVMValueRef step = fmul(vt, libm("log", arg));
        return {select(far, select(forward, select(greater(arg, zero), fadd(vold, step), vcrit), step), vnew), vcrit,
                far};
      }
      case VAMS_LIM_FETLIM: {  // vams_dev_fetlim
        LLVMValueRef vto = loadAt(args, 0);
        LLVMValueRef hi = fadd(intrinsic("llvm.fabs", fmul(c(2.0), fsub(vold, vto))), c(2.0)),
                     lo = fadd(fdiv(hi, c(2.0)), c(2.0)), vtox = fadd(vto, c(3.5));
        LLVMValueRef delta = fsub(vnew, vold), falling = le(delta, zero), down = fneg(delta);
        LLVMValueRef deepFalling = select(ge(vnew, vtox), select(greater(down, lo), fsub(vold, lo), vnew),
                                          select(less(vnew, fadd(vto, c(2.0))), fadd(vto, c(2.0)), vnew));
        LLVMValueRef deep = select(falling, deepFalling, select(ge(delta, hi), fadd(vold, hi), vnew));
        LLVMValueRef middle = select(falling, select(less(vnew, fsub(vto, c(0.5))), fsub(vto, c(0.5)), vnew),
                                     select(greater(vnew, fadd(vto, c(4.0))), fadd(vto, c(4.0)), vnew));
        LLVMValueRef edge = fadd(vto, c(0.5));
        LLVMValueRef off = select(falling, select(greater(down, hi), fsub(vold, hi), vnew),
                                  select(le(vnew, edge), select(greater(delta, lo), fadd(vold, lo), vnew), edge));
        LLVMValueRef v = select(ge(vold, vto), select(ge(vold, vtox), deep, middle), off);
        return {v, vto, ne(v, vnew)};
      }
      case VAMS_LIM_LIMVDS: {  // vams_dev_limvds
        LLVMValueRef top = fadd(fmul(c(3.0), vold), c(2.0)), rising = greater(vnew, vold);
        LLVMValueRef high = select(rising, select(greater(vnew, top), top, vnew),
                                   select(both(less(vnew, c(3.5)), less(vnew, c(2.0))), c(2.0), vnew));
        LLVMValueRef low =
            select(rising, select(greater(vnew, c(4.0)), c(4.0), vnew), select(less(vnew, c(-0.5)), c(-0.5), vnew));
        LLVMValueRef v = select(ge(vold, c(3.5)), high, low);
        return {v, zero, ne(v, vnew)};
      }
      case VAMS_LIM_LIMITLOG: {  // vams_dev_limitlog
        LLVMValueRef tol = loadAt(args, 0), upper = fadd(vold, tol), lower = fsub(vold, tol);
        LLVMValueRef up = greater(vnew, upper), down = less(vnew, lower),
                     nan = LLVMBuildFCmp(b, LLVMRealUNO, vnew, vold, "");
        LLVMValueRef k = libm("log10", fdiv(select(up, fsub(vnew, vold), fsub(vold, vnew)), tol));
        LLVMValueRef v = select(nan, zero, select(up, fadd(upper, k), select(down, fsub(lower, k), vnew)));
        return {v, zero, LLVMBuildOr(b, nan, LLVMBuildOr(b, up, down, ""), "")};
      }
      default: return {vnew, vnew, no};
    }
  }

  // Domain errors (LRM 4.2.4, 4.3.2), point form: before the operation, when the host asks
  // for them (vams_env.domain_errors: a runner's evaluation), vamssim decides and fails the run.
  // The check of an operation whose result came from the cache.
  void checkDomain(uint32_t i, const ir::Inst& in) {
    switch (static_cast<AOp>(in.op)) {
      case AOp::Mod: return domainCall(VAMS_DOMAIN_MOD, value(i, in.a), value(i, in.b));
      case AOp::Pow: return domain(Builtin::Pow, value(i, in.a), value(i, in.b));
      case AOp::Call:
        return domain(static_cast<Builtin>(in.a), value(i, in.b), in.c == kNone32 ? zero : value(i, in.c));
      default: break;
    }
    const std::vector<uint32_t> cells = cellsOf(in);
    domain(static_cast<Builtin>(in.a), cells.empty() ? zero : value(i, cells[0]),
           cells.size() < 2 ? zero : value(i, cells[1]));
  }
  void domain(Builtin bi, LLVMValueRef a, LLVMValueRef y) {
    uint32_t fn;
    if (domainFn(bi, fn)) domainCall(fn, a, y);
  }
  void domainCall(uint32_t fn, LLVMValueRef a, LLVMValueRef y) {
    if (!domainChecks_) return;
    LLVMValueRef on =
        LLVMBuildICmp(b, LLVMIntNE, loadField(env, offsetof(vams_env, domain_errors), x.i32), x.ci32(0), "");
    LLVMBasicBlockRef check = block("domain"), go = block("domain_ok");
    LLVMBuildCondBr(b, on, check, go);
    LLVMPositionBuilderAtEnd(b, check);
    useCtx();
    runtime("vams_sys_domain_error", x.i32, {ctx, x.ci32(fn), a, y});
    LLVMBuildBr(b, go);
    LLVMPositionBuilderAtEnd(b, go);
  }

  // 1 where the operands are the same bits, derivatives included.
  void same(uint32_t i, const ir::Inst& in) {
    LLVMValueRef all = LLVMBuildICmp(b, LLVMIntEQ, longOf(value(i, in.a)), longOf(value(i, in.b)), "");
    auto also = [&](LLVMValueRef equal) {
      all = LLVMBuildAnd(b, all, equal, "");
    };
    const Set &da = D.dep[in.a], &db = D.dep[in.b];
    if (W_) {
      LLVMTypeRef longs = LLVMVectorType(x.i64, W_), mask = LLVMIntTypeInContext(x.c, W_);
      for (uint32_t g = 0; g < groups_; ++g) {
        LLVMValueRef s = vectorOf(in.a, g), t = vectorOf(in.b, g);
        if (!s && !t) continue;
        LLVMValueRef changed = LLVMBuildICmp(b, LLVMIntNE, LLVMBuildBitCast(b, orZeros(s), longs, ""),
                                             LLVMBuildBitCast(b, orZeros(t), longs, ""), "");
        also(LLVMBuildICmp(b, LLVMIntEQ, LLVMBuildBitCast(b, changed, mask, ""), LLVMConstNull(mask), ""));
      }
    } else {
      Set columns = da;
      unite(columns, db);
      for (uint32_t u : columns)
        also(LLVMBuildICmp(b, LLVMIntEQ, longOf(tangent(in.a, u)), longOf(tangent(in.b, u)), ""));
    }
    val_[i] = flagNumber(i, all);
  }
  void compare(uint32_t i, const ir::Inst& in, LLVMRealPredicate p) {
    if (body.insts[in.a].type == Type::String) {  // by their characters (std::string_view::compare)
      LLVMValueRef sa = value(i, in.a), sb = value(i, in.b);
      LLVMValueRef order = runtime("vams_dev_strcmp", x.i32,
                                   {LLVMBuildExtractValue(b, sa, 0, ""), LLVMBuildExtractValue(b, sa, 1, ""),
                                    LLVMBuildExtractValue(b, sb, 0, ""), LLVMBuildExtractValue(b, sb, 1, "")});
      LLVMIntPredicate q = p == LLVMRealOLT   ? LLVMIntSLT
                           : p == LLVMRealOLE ? LLVMIntSLE
                           : p == LLVMRealOGT ? LLVMIntSGT
                                              : LLVMIntSGE;
      val_[i] = number(LLVMBuildICmp(b, q, order, x.ci32(0), ""));
      return;
    }
    val_[i] = flagNumber(i, LLVMBuildFCmp(b, p, value(i, in.a), value(i, in.b), ""));
  }

  void ddt(uint32_t i, const ir::Inst& in) {
    if (!point() && in.b < D.folded.size() && D.folded[in.b]) {  // a charge of the nets it is contributed to (stamp)
      val_[i] = zero;
      return;
    }
    if (!point()) {  // node form: the implicit unknown; its row gets the quantity as its charge
      uint32_t k = in.b < D.implicitOf.size() ? D.implicitOf[in.b] : kNone32;
      if (k == kNone32) {
        fail("a ddt without an implicit unknown");
        val_[i] = zero;
        return;
      }
      const uint32_t row = D.nets + D.flows + k;
      val_[i] = loadAt(X, row);
      tangents(i, [&](uint32_t) { return one; });
      if (reactive()) {
        storeAt(value(i, in.a), CHG, row);
        if (limQ_) storeAt(zero, limQ_, row);
        for (uint32_t u : D.chargeDep[k]) {
          if (D.isAux(u)) {  // a $limit under the ddt: its share of the reactive limiting right-hand side
            if (limQ_ && D.auxCol(u).kind == CfgDeps::Aux::Limit)
              add(at(limQ_, row), fmul(tangent(in.a, u), load(delta_[D.auxCol(u).index])), false);
            continue;
          }
          if (W_) continue;
          uint32_t e = entryOf(row, u);
          if (e == kNone32)
            fail("no reactive entry for a ddt");
          else
            storeAt(fadd(zero, tangent(in.a, u)), JQ, T_->reactAt(e));  // (a zero is +0, as in a sum)
        }
        for (uint32_t g = 0; g < groups_ && W_; ++g)
          LLVMBuildStore(b, fadd(zeros(), orZeros(vectorOf(in.a, g))), rowQ_[size_t(row) * groups_ + g]);
      }
      return;
    }
    if (noise_) {  // eval_noise: at an operating point (the runner's dt is 0), no history read or written
      val_[i] = zero;
      return;
    }
    if (ss()) {  // j omega times the operand (nothing in the static part): no value, no history
      val_[i] = zero;
      acGain(i, in.a, zero, select(LLVMBuildICmp(b, LLVMIntEQ, mode_, x.ci32(1), ""), dt, zero));
      return;
    }
    // Backward Euler from the last accepted point; nothing in a static solve.
    LLVMValueRef q = value(i, in.a);
    storeAt(q, next, H_ + in.b);
    LLVMValueRef stepping =
        LLVMBuildAnd(b, greater(dt, zero), LLVMBuildFCmp(b, LLVMRealUNE, loadAt(prev, H_ + m.numStates), zero, ""), "");
    val_[i] = select(stepping, fdiv(fsub(q, loadAt(prev, H_ + in.b)), dt), zero);
    LLVMValueRef k = fdiv(one, dt);
    tangents(i, [&](uint32_t u) { return select(stepping, fmul(k, tangent(in.a, u)), zero); });
  }

  // eval_noise at a noise call: 1 when it is the probed source (AmirMachine::noiseProbe),
  // else its large-signal value; its arguments go to args (a string as pointer bits and length).
  void noiseSite(uint32_t i, const ir::Inst& in) {
    const uint32_t k = noise_->sourceOf[i];
    LLVMValueRef hit = LLVMBuildICmp(b, LLVMIntEQ, noiseProbe_, x.ci32(k), "");
    val_[i] = select(hit, one, val_[i]);
    const NoisePlan::Site& site = noise_->sites[k];
    std::vector<uint32_t> cells = argCellsOf(m, in);
    for (size_t j = 0; j < cells.size() && j < site.isString.size(); ++j) {
      LLVMValueRef v = value(i, cells[j]);
      LLVMValueRef first = atDynamic(noiseArgs_, x.ci64(2ull * (site.firstCell + j))),
                   second = atDynamic(noiseArgs_, x.ci64(2ull * (site.firstCell + j) + 1));
      if (LLVMTypeOf(v) == strTy) {
        store(LLVMBuildBitCast(b, LLVMBuildPtrToInt(b, LLVMBuildExtractValue(b, v, 0, ""), x.i64, ""), x.f64, ""),
              first);
        store(LLVMBuildUIToFP(b, LLVMBuildExtractValue(b, v, 1, ""), x.f64, ""), second);
      } else {
        store(v, first);
      }
    }
  }
  void callN(uint32_t i, const ir::Inst& in) {
    Builtin bi = static_cast<Builtin>(in.a);
    std::vector<uint32_t> cells;
    for (uint32_t cell = in.b; cell != kNone32; cell = body.insts[cell].b) cells.push_back(cell);
    auto arg = [&](size_t k) {
      return k < cells.size() ? value(i, cells[k]) : zero;
    };
    const bool real = in.type == Type::Real;
    if (isPureMath(bi)) {
      if (!(in.flags & ir::kTangent)) domain(bi, arg(0), arg(1));
      Math r = math(bi, arg(0), arg(1), real);
      val_[i] = in.type == Type::Integer ? wrap32(intrinsic("llvm.trunc", r.v)) : r.v;
      if (!real) return;
      // to[u] += partial[k] * from[u], for the arguments whose partial is not 0.
      tangents(i, [&](uint32_t u) {
        LLVMValueRef t = zero;
        for (size_t k = 0; k < cells.size() && k < 2; ++k) {
          LLVMValueRef partial = k == 0 ? r.dx : r.dy;
          if (!partial) continue;  // a constant 0: skipped by the interpreter as well
          t = select(LLVMBuildFCmp(b, LLVMRealOEQ, partial, zero, ""), t,
                     fadd(t, scaled(partial, tangent(cells[k], u))));
        }
        return t;
      });
      return;
    }
    if (device_ && callNNeedsEnv(bi) && D.auxOf[i] == kNone32) return deviceCall(i, bi, cells);
    switch (bi) {
      case Builtin::Analysis: {
        auto [names, n] = stringArray(i, cells);
        val_[i] = number(
            LLVMBuildICmp(b, LLVMIntNE, runtime("vams_sys_analysis", x.i32, {step, names, x.ci32(n)}), x.ci32(0), ""));
        return;
      }
      case Builtin::Simparam:
      case Builtin::SimparamStr: return callImpure(i, in, cells);
      case Builtin::ParamGiven:
      case Builtin::PortConnected: {  // a flag of the instance, by index; no table: none given / all connected
        LLVMValueRef table = bi == Builtin::ParamGiven ? given : ports;
        LLVMValueRef index = LLVMBuildFPToUI(b, arg(0), x.i64, "");
        if (setup() && bi == Builtin::ParamGiven) {  // set-up code: the given flags are always passed
          LLVMValueRef flag = LLVMBuildLoad2(b, x.i8, LLVMBuildGEP2(b, x.i8, table, &index, 1, ""), "");
          val_[i] = number(LLVMBuildICmp(b, LLVMIntNE, flag, LLVMConstInt(x.i8, 0, 0), ""));
          return;
        }
        LLVMBasicBlockRef read = block("flag"), join = block("flagged"), from = LLVMGetInsertBlock(b);
        LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, table, LLVMConstNull(x.ptr), ""), join, read);
        LLVMPositionBuilderAtEnd(b, read);
        LLVMValueRef flag = LLVMBuildLoad2(b, x.i8, LLVMBuildGEP2(b, x.i8, table, &index, 1, ""), "");
        LLVMValueRef set = number(LLVMBuildICmp(b, LLVMIntNE, flag, LLVMConstInt(x.i8, 0, 0), ""));
        LLVMBuildBr(b, join);
        LLVMPositionBuilderAtEnd(b, join);
        LLVMValueRef phi = LLVMBuildPhi(b, x.f64, "");
        LLVMValueRef absent = bi == Builtin::ParamGiven ? zero : one;
        LLVMAddIncoming(phi, &absent, &from, 1);
        LLVMAddIncoming(phi, &set, &read, 1);
        val_[i] = phi;
        return;
      }
      case Builtin::AcStim:
      case Builtin::WhiteNoise:
      case Builtin::FlickerNoise:
        if (!point() && D.auxOf[i] != kNone32) return smallSignal(i, bi, cells);
        if (bi == Builtin::AcStim) {  // ("name", mag, phase): mag cos(phase) in its small-signal analysis, else 0
          LLVMValueRef name =
              cells.empty() || LLVMTypeOf(value(i, cells[0])) != strTy ? stringConstant("") : value(i, cells[0]);
          LLVMValueRef args = buffer(BufArgs, x.f64, 2, "ac_args");
          LLVMValueRef mag = cells.size() > 1 ? value(i, cells[1]) : c(std::nan("")),
                       phase = cells.size() > 2 ? value(i, cells[2]) : c(std::nan(""));
          storeAt(mag, args, 0);
          storeAt(phase, args, 1);
          // a vams_str by value is two integer registers: pass it as (pointer, length)
          val_[i] = runtime(
              "vams_op_ac_stim", x.f64,
              {step, LLVMBuildExtractValue(b, name, 0, ""), LLVMBuildExtractValue(b, name, 1, ""), args, x.ci32(2)});
          if (ss()) {  // the phasor mag e^(j phase) in the stimulus column
            LLVMValueRef parts = buffer(BufNums, x.f64, 2, "phasor");
            storeAt(zero, parts, 0);
            storeAt(zero, parts, 1);
            LLVMValueRef has =
                runtime("vams_op_ac_phasor", x.i32,
                        {step, LLVMBuildExtractValue(b, name, 0, ""), LLVMBuildExtractValue(b, name, 1, ""), args,
                         x.ci32(2), at(parts, 0), at(parts, 1)});
            LLVMValueRef ok = LLVMBuildICmp(b, LLVMIntNE, has, x.ci32(0), "");
            LLVMValueRef re = loadAt(parts, 0), im = loadAt(parts, 1);
            tangents(i, [&](uint32_t u) {
              return u == U ? select(ok, re, zero) : u == D.W + U ? select(ok, im, zero) : zero;
            });
            return;
          }
          if (cells.size() > 1) {  // d/d mag = cos(phase) where the source is on (the interpreter's rule)
            LLVMValueRef on = LLVMBuildFCmp(b, LLVMRealUNE, val_[i], zero, "");
            LLVMValueRef k = libm("cos", cells.size() > 2 ? phase : zero);
            tangents(i, [&](uint32_t u) { return select(on, scaled(k, tangent(cells[1], u)), zero); });
          }
          return;
        }
        val_[i] = runtime(bi == Builtin::WhiteNoise ? "vams_op_white_noise" : "vams_op_flicker_noise", x.f64,
                          {step, LLVMConstNull(x.ptr), x.ci32(0)});
        return;
      case Builtin::Vt: val_[i] = fdiv(fmul(c(kBoltzmann), cells.empty() ? temperature : arg(0)), c(kCharge)); break;
      case Builtin::Temperature: val_[i] = temperature; break;
      case Builtin::Abstime:
      case Builtin::Realtime: val_[i] = abstime; break;
      case Builtin::NoiseTable:  // 0 in every large-signal analysis (analog3)
      case Builtin::NoiseTableLog:
      case Builtin::AnalogNodeAlias:
      case Builtin::AnalogPortAlias:  // resolved by the flattener; 0 where it is not (AmirMachine's callN)
        val_[i] = zero;
        break;
      case Builtin::AnalogInitial: {  // `$analog_initial$`: the host's vams_env.analog_initial (LRM 5.2.1)
        LLVMValueRef ai = loadField(env, offsetof(vams_env, analog_initial), x.i32);
        val_[i] = number(LLVMBuildICmp(b, LLVMIntNE, ai, x.ci32(0), ""));
        break;
      }
      case Builtin::Mfactor: {  // the instance's (vams_env.mfactor; 0 or no env: 1)
        LLVMValueRef mf = loadField(env, offsetof(vams_env, mfactor), x.f64);
        val_[i] = select(LLVMBuildFCmp(b, LLVMRealOEQ, mf, zero, ""), one, mf);
        break;
      }
      case Builtin::Hflip:
      case Builtin::Vflip: val_[i] = one; break;
      default: val_[i] = zero; break;  // positions and angles; small-signal sources in a large-signal evaluation
    }
  }

  // A noise or AC source in the node form: 0 in the large-signal evaluation, with a unit
  // tangent along its column; its arguments go to the sources it reaches (noise: power,
  // flicker exponent; AC: magnitude, phase as written).
  void smallSignal(uint32_t i, Builtin bi, const std::vector<uint32_t>& cells) {
    const CfgDeps::AuxCol& a = D.auxCol(D.auxOf[i]);
    auto arg = [&](size_t k, double fallback) {
      if (k >= cells.size() || body.insts[cells[k]].a == kNone32 || body.insts[cells[k]].type == Type::String)
        return c(fallback);
      return value(i, cells[k]);
    };
    const auto& list = a.kind == CfgDeps::Aux::Noise ? T_->noise : T_->ac;
    LLVMValueRef buf = a.kind == CfgDeps::Aux::Noise ? noiseBuf_ : acBuf_;
    LLVMValueRef first = nullptr, second = nullptr;
    if (bi == Builtin::WhiteNoise)
      first = arg(0, 0.0), second = zero;
    else if (bi == Builtin::FlickerNoise)
      first = arg(0, 0.0), second = arg(1, 1.0);
    else
      first = arg(1, 1.0), second = arg(2, 0.0);
    for (uint32_t k = 0; k < list.size(); ++k)
      if (list[k].site == a.index) {
        storeAt(first, buf, 3 * k + 1);
        storeAt(second, buf, 3 * k + 2);
      }
    val_[i] = zero;
    tangents(i, [&](uint32_t) { return one; });
  }

  // A flow `v` through (pos, neg) leaves pos and enters neg: rows pos and neg.
  void stamp(uint32_t pos, uint32_t neg, LLVMValueRef v, uint32_t source) {
    for (int side = 0; side < 2; ++side) {
      uint32_t node = side == 0 ? pos : neg;
      if (node == kNone32 || node >= D.nets) continue;
      add(at(RES, node), v, side == 1);
      if (W_) {
        for (uint32_t g = 0; g < groups_; ++g) addRow(rowJ_, node, g, vectorOf(source, g), side == 1);
        continue;
      }
      for (uint32_t u : deps(source))
        if (point() || !D.isAux(u)) addJacobian(node, u, tangent(source, u), side == 1);
    }
    if (!point())
      for (uint32_t u : deps(source))
        if (D.isAux(u)) auxRow(pos, neg, u, tangent(source, u), false);
    if (reactive() && D.lin[source]) {  // folded ddt: the charge behind the contribution
      Charge q = charge(source);
      const Set& qd = D.qdep[source];
      for (int side = 0; side < 2; ++side) {
        uint32_t node = side == 0 ? pos : neg;
        if (node == kNone32 || node >= D.nets) continue;
        add(at(CHG, node), q.v, side == 1);
        for (uint32_t g = 0; g < q.g.size(); ++g) addRow(rowQ_, node, g, q.g[g], side == 1);
        for (size_t k = 0; k < qd.size() && W_ && limQ_; ++k)
          if (D.isAux(qd[k]) && D.auxCol(qd[k]).kind == CfgDeps::Aux::Limit)
            add(at(limQ_, node), fmul(lane(q.g[place_[qd[k]] / W_], qd[k]), load(delta_[D.auxCol(qd[k]).index])),
                side == 1);
        for (size_t k = 0; k < qd.size() && !W_; ++k) {
          if (D.isAux(qd[k])) {
            if (limQ_ && D.auxCol(qd[k]).kind == CfgDeps::Aux::Limit)
              add(at(limQ_, node), fmul(q.t[k], load(delta_[D.auxCol(qd[k]).index])), side == 1);
            continue;
          }
          uint32_t e = entryOf(node, qd[k]);
          if (e == kNone32 || !T_->entries[e].react)
            fail(std::format("no reactive Jacobian entry ({}, {}) in the pattern", node, qd[k]));
          else
            add(at(JQ, T_->reactAt(e)), q.t[k], side == 1);
        }
      }
    }
  }
  // The charge Q of a value linear in folded ddt values: Q(ddt(x)) = x, Q(u + v) =
  // Q(u) + Q(v), Q(k u) = k Q(u) with k decided by the card, Q(c ? u : v) = c ? Q(u) :
  // Q(v); a value without ddt has none. Tangents parallel to D.qdep.
  struct Charge {
    LLVMValueRef v = nullptr;
    std::vector<LLVMValueRef> t;
    std::vector<LLVMValueRef> g;  // in place of t with tangents in vectors: per group, null for 0
  };
  Charge charge(uint32_t i) {
    Charge q;
    if (i == kNone32 || i >= body.insts.size() || !D.lin[i]) {
      q.v = zero;
      return q;
    }
    const ir::Inst& in = body.insts[i];
    const Set& qd = D.qdep[i];
    if (W_) return vectorCharge(i, in);
    auto none = [&] {
      Charge z;
      z.v = zero;
      z.t.assign(qd.size(), zero);
      return z;
    };
    auto part = [&](const Charge& c, uint32_t of, uint32_t u) {  // the tangent of c (the charge of `of`) along u
      const Set& d = D.qdep[of];
      auto it = std::ranges::lower_bound(d, u);
      return it != d.end() && *it == u ? c.t[static_cast<size_t>(it - d.begin())] : zero;
    };
    switch (static_cast<AOp>(in.op)) {
      case AOp::Ddt:
        q.v = value(i, in.a);
        for (uint32_t u : qd) q.t.push_back(tangent(in.a, u));
        return q;
      case AOp::Add:
      case AOp::Sub: {
        Charge a = charge(in.a), c = charge(in.b);
        bool sub = static_cast<AOp>(in.op) == AOp::Sub;
        q.v = sub ? fsub(a.v, c.v) : fadd(a.v, c.v);
        for (uint32_t u : qd) q.t.push_back(plus(part(a, in.a, u), part(c, in.b, u), sub));
        return q;
      }
      case AOp::Neg: {
        Charge a = charge(in.a);
        q.v = fneg(a.v);
        for (uint32_t u : qd) q.t.push_back(fneg(part(a, in.a, u)));
        return q;
      }
      case AOp::Mul:
      case AOp::Div: {
        bool left = D.lin[in.a];
        uint32_t lv = left ? in.a : in.b, kv = left ? in.b : in.a;
        Charge a = charge(lv);
        LLVMValueRef k = value(i, kv);
        bool div = static_cast<AOp>(in.op) == AOp::Div;
        q.v = div ? fdiv(a.v, k) : fmul(a.v, k);
        for (uint32_t u : qd) q.t.push_back(div ? fdiv(part(a, lv, u), k) : fmul(part(a, lv, u), k));
        return q;
      }
      case AOp::Select: {
        LLVMValueRef cond = truth(i, in.a);
        Charge a = charge(in.b), c = charge(in.c);
        q.v = select(cond, a.v, c.v);
        for (uint32_t u : qd) q.t.push_back(select(cond, part(a, in.b, u), part(c, in.c, u)));
        return q;
      }
      default: return none();
    }
  }

  Charge vectorCharge(uint32_t i, const ir::Inst& in) {
    Charge q;
    q.v = zero;
    q.g.assign(groups_, nullptr);
    auto part = [&](const Charge& c, uint32_t g) {
      return g < c.g.size() ? c.g[g] : nullptr;
    };
    switch (static_cast<AOp>(in.op)) {
      case AOp::Ddt:
        q.v = value(i, in.a);
        for (uint32_t g = 0; g < groups_; ++g) q.g[g] = vectorOf(in.a, g);
        break;
      case AOp::Add:
      case AOp::Sub: {
        const Charge a = charge(in.a), c = charge(in.b);
        const bool minus = static_cast<AOp>(in.op) == AOp::Sub;
        q.v = minus ? fsub(a.v, c.v) : fadd(a.v, c.v);
        for (uint32_t g = 0; g < groups_; ++g) q.g[g] = addVector(part(a, g), part(c, g), minus);
        break;
      }
      case AOp::Neg: {
        const Charge a = charge(in.a);
        q.v = fneg(a.v);
        for (uint32_t g = 0; g < groups_; ++g) q.g[g] = addVector(nullptr, part(a, g), true);
        break;
      }
      case AOp::Mul:
      case AOp::Div: {
        const bool left = D.lin[in.a], div = static_cast<AOp>(in.op) == AOp::Div;
        const uint32_t lv = left ? in.a : in.b, kv = left ? in.b : in.a;
        const Charge a = charge(lv);
        LLVMValueRef k = value(i, kv);
        q.v = div ? fdiv(a.v, k) : fmul(a.v, k);
        for (uint32_t g = 0; g < groups_; ++g) {
          LLVMValueRef t = part(a, g);
          if (!t) continue;
          t = div ? fdiv(t, x.splat(k, W_)) : fmul(t, x.splat(k, W_));
          // a lane the charge does not depend on stays 0, whatever k is
          std::vector<LLVMValueRef> own(W_, LLVMConstInt(x.i1, 0, 0));
          uint32_t count = 0;
          for (uint32_t u : D.qdep[i])
            if (place_[u] / W_ == g) own[place_[u] % W_] = LLVMConstInt(x.i1, 1, 0), ++count;
          q.g[g] = count == W_ ? t : LLVMBuildSelect(b, LLVMConstVector(own.data(), W_), t, zeros(), "");
        }
        break;
      }
      case AOp::Select: {
        LLVMValueRef cond = truth(i, in.a);
        const Charge a = charge(in.b), c = charge(in.c);
        q.v = select(cond, a.v, c.v);
        for (uint32_t g = 0; g < groups_; ++g)
          if (part(a, g) || part(c, g)) q.g[g] = select(cond, orZeros(part(a, g)), orZeros(part(c, g)));
        break;
      }
      default: break;
    }
    return q;
  }

  void contribute(const ir::Inst& in, bool flow) {
    bool reversed = false;
    uint32_t k = D.flowOf(in.a, in.b, &reversed),
             probe = k != kNone32 || !flow ? kNone32 : D.probeOf(in.a, in.b, &reversed);
    contributeTo(in.a, in.b, in.c, flow, k, probe, reversed);
  }
  // An indirect branch assignment (LRM 5.6.7): `value` (f - g) is the equation of the
  // branch's flow unknown (mode 3), whatever the direction the branch is named in; the
  // flow enters the node equations like any other (AmirMachine::contributeIndirect).
  void contributeIndirect(const ir::Inst& in) {
    bool reversed = false;
    uint32_t k = D.flowOf(in.a, in.b, &reversed);
    if (k == kNone32) return;  // lowering gives every indirectly assigned branch a flow unknown
    LLVMValueRef v = value(kNone32, in.c);
    Sum& s = branch_[k];
    LLVMValueRef mode = c(3.0);
    LLVMValueRef same = LLVMBuildFCmp(b, LLVMRealOEQ, load(s.mode), mode, "");
    store(mode, s.mode);
    addToBranch(k, same, v, in.c, false);
  }
  // Value `vi` into the equation of flow unknown k; `same`: what is there already is of the same kind, else it goes.
  void addToBranch(uint32_t k, LLVMValueRef same, LLVMValueRef v, uint32_t vi, bool reversed) {
    Sum& s = branch_[k];
    store(select(same, load(s.value), zero), s.value);
    s.cells([&](LLVMValueRef t, bool vector) {
      if (t) LLVMBuildStore(b, vector ? select(same, loadVector(t), zeros()) : select(same, load(t), zero), t);
    });
    auto addGroup = [&](LLVMValueRef to, LLVMValueRef t) {
      if (t) LLVMBuildStore(b, reversed ? fsub(loadVector(to), t) : fadd(loadVector(to), t), to);
    };
    add(s.value, v, reversed);
    const Set& own = D.branchDep[k];
    if (W_)
      for (uint32_t g = 0; g < groups_; ++g) addGroup(s.groups[g], vectorOf(vi, g));
    else
      for (uint32_t u : deps(vi))
        add(s.tangent[std::ranges::lower_bound(own, u) - own.begin()], tangent(vi, u), reversed);
    if (!s.charge || !D.lin[vi]) return;
    const Charge q = charge(vi);
    add(s.charge, q.v, reversed);
    for (uint32_t g = 0; g < q.g.size(); ++g) addGroup(s.qGroups[g], q.g[g]);
    const Set &qd = D.qdep[vi], &all = D.branchQ[k];
    for (size_t u = 0; u < qd.size() && !W_; ++u)
      add(s.qTangent[std::ranges::lower_bound(all, qd[u]) - all.begin()], q.t[u], reversed);
  }
  // A contribution to a keyed branch (LRM 3.12): its branch equation if its flow is an
  // unknown, else the node equations of its nets and its own probe.
  void contributeKeyed(const ir::Inst& in) {
    const AmirModule::KeyedBranch& kb = m.keyed[in.a];
    uint32_t k = D.keyedFlow[in.a];
    contributeTo(kb.pos, kb.neg, in.c, in.b != 0, k, k == kNone32 && in.b != 0 ? D.probeOfKey(in.a) : kNone32, false);
  }
  // Value `vi` contributed to branch (pos, neg): into the equation of its flow unknown k,
  // or (a flow) into the node equations and probe `probe`, `reversed` as the branch reads it.
  void contributeTo(uint32_t pos, uint32_t neg, uint32_t vi, bool flow, uint32_t k, uint32_t probe, bool reversed) {
    LLVMValueRef v = value(kNone32, vi);
    if (k != kNone32) {
      // The branch has its flow as an unknown: the contribution goes into its branch
      // equation. Contributions of one kind add up; one of the other kind discards them.
      Sum& s = branch_[k];
      LLVMValueRef mode = c(flow ? 1.0 : 2.0);
      LLVMValueRef same = LLVMBuildFCmp(b, LLVMRealOEQ, load(s.mode), mode, "");
      store(mode, s.mode);
      if (s.live) store(isZeroConstant(m, vi) ? select(same, load(s.live), zero) : c(1.0), s.live);
      addToBranch(k, same, v, vi, reversed);
      return;
    }
    if (!flow) return;  // lowering gives every potential-contributed branch a flow unknown
    stamp(pos, neg, v, vi);
    if (probe != kNone32) {
      Sum& s = sum_[probe];
      add(s.value, v, reversed);
      if (W_ && D.late[probe]) {
        for (uint32_t g = 0; g < groups_; ++g)
          if (LLVMValueRef t = vectorOf(vi, g))
            LLVMBuildStore(b, reversed ? fsub(loadVector(s.groups[g]), t) : fadd(loadVector(s.groups[g]), t),
                           s.groups[g]);
        return;
      }
      const Set& own = D.probeDep[probe];
      for (uint32_t u : deps(vi))
        add(s.tangent[std::ranges::lower_bound(own, u) - own.begin()], tangent(vi, u), reversed);
    }
  }

  void flowMode(uint32_t k) {
    if (!flowBuf_) return;
    const Sum& s = branch_[k];  // 4: a short, whatever the bias (vams_env.flow_mode)
    LLVMValueRef mode = load(s.mode);
    LLVMValueRef isShort = LLVMBuildAnd(b, LLVMBuildFCmp(b, LLVMRealOEQ, mode, c(2.0), ""),
                                        LLVMBuildFCmp(b, LLVMRealOEQ, load(s.live), zero, ""), "");
    storeAt(select(isShort, c(4.0), mode), flowBuf_, k);
  }
  // A branch without an unknown for its flow (directBranches): what was contributed flows from pos to neg; a short: nothing.
  void stampBranch(uint32_t k, uint32_t pos, uint32_t neg) {
    flowMode(k);
    const Sum& s = branch_[k];
    const Set &own = D.branchDep[k], &all = D.branchQ[k];
    auto alongOf = [&](const std::vector<LLVMValueRef>& groups, const std::vector<LLVMValueRef>& each, const Set& set,
                       size_t u) {
      return W_ ? lane(loadVector(groups[place_[set[u]] / W_]), set[u]) : load(each[u]);
    };
    for (int side = 0; side < 2; ++side) {
      const uint32_t node = side == 0 ? pos : neg;
      if (node == kNone32 || node >= D.nets) continue;
      add(at(RES, node), load(s.value), side == 1);
      for (uint32_t g = 0; g < s.groups.size(); ++g)
        if (s.groups[g]) addRow(rowJ_, node, g, loadVector(s.groups[g]), side == 1);
      for (size_t u = 0; u < own.size() && !W_; ++u)
        if (!D.isAux(own[u])) addJacobian(node, own[u], load(s.tangent[u]), side == 1);
      if (!s.charge) continue;
      add(at(CHG, node), load(s.charge), side == 1);
      for (uint32_t g = 0; g < s.qGroups.size(); ++g)
        if (s.qGroups[g]) addRow(rowQ_, node, g, loadVector(s.qGroups[g]), side == 1);
      for (size_t u = 0; u < all.size(); ++u) {
        if (D.isAux(all[u])) {
          if (limQ_ && D.auxCol(all[u]).kind == CfgDeps::Aux::Limit)
            add(at(limQ_, node), fmul(alongOf(s.qGroups, s.qTangent, all, u), load(delta_[D.auxCol(all[u]).index])),
                side == 1);
          continue;
        }
        if (W_) continue;
        const uint32_t e = entryOf(node, all[u]);
        if (e == kNone32 || !T_->entries[e].react)
          fail(std::format("no reactive Jacobian entry ({}, {}) in the pattern", node, all[u]));
        else
          add(at(JQ, T_->reactAt(e)), load(s.qTangent[u]), side == 1);
      }
    }
    for (size_t u = 0; u < own.size(); ++u)
      if (D.isAux(own[u])) auxRow(pos, neg, own[u], alongOf(s.groups, s.tangent, own, u), false);
  }
  // Branches whose flow is an unknown: the flow enters the node equations, and the branch
  // gets its own equation in row nets + k:
  //   potential source   V(pos) - V(neg) - (what was contributed) = 0
  //   flow source        I - (what was contributed) = 0
  //   probe              V(pos) - V(neg) = 0
  // Then the implicit rows, the memory the evaluation leaves, and another pass if a
  // probed flow has not settled.
  void finish(LLVMBasicBlockRef pass) {
    if (setup()) {  // set-up code: its outputs are written where it sets them
      LLVMBuildRet(b, LLVMBuildLoad2(b, x.i32, status, ""));
      return;
    }
    for (uint32_t k = 0; k < D.flows; ++k) {
      const AmirModule::FlowBranch& f = m.flows[k];
      if (f.port) continue;  // after every other flow is in the node equations
      const uint32_t row = D.nets + k;
      if (D.isDirect(k)) {
        stampBranch(k, f.pos, f.neg);
        continue;
      }
      LLVMValueRef flow = loadAt(X, row);
      for (int side = 0; side < 2; ++side) {
        uint32_t node = side == 0 ? f.pos : f.neg;
        if (node == kNone32 || node >= D.nets) continue;
        add(at(RES, node), flow, side == 1);
        addJacobian(node, row, one, side == 1);
      }
      const Sum& s = branch_[k];
      LLVMValueRef mode = load(s.mode), contributed = load(s.value);
      flowMode(k);
      LLVMValueRef potential = LLVMBuildFCmp(b, LLVMRealOEQ, mode, c(2.0), "");
      if (f.probeOnly) potential = LLVMBuildOr(b, potential, LLVMBuildFCmp(b, LLVMRealOEQ, mode, zero, ""), "");
      LLVMValueRef across =
          fsub(f.pos == kNone32 ? zero : loadAt(X, f.pos), f.neg == kNone32 ? zero : loadAt(X, f.neg));
      // An indirect branch assignment (mode 3): f - g = 0, what was contributed is the equation.
      LLVMValueRef indirect = LLVMBuildFCmp(b, LLVMRealOEQ, mode, c(3.0), "");
      storeAt(select(indirect, contributed, select(potential, fsub(across, contributed), fsub(flow, contributed))), RES,
              row);
      // The derivative of the equation: +1 / -1 at the two potentials, or +1 at the flow.
      if (f.pos != kNone32) addJacobian(row, f.pos, select(potential, one, zero), false);
      if (f.neg != kNone32) addJacobian(row, f.neg, select(potential, one, zero), true);
      addJacobian(row, row, select(LLVMBuildOr(b, potential, indirect, ""), zero, one), false);
      // An OSDI simulator does not merge two terminals: a short between them (`V(tnode) <+ 0;` of a
      // model without self-heating) stays an equation, which is empty when the circuit ties both to
      // the same node. With 1 pOhm the matrix is regular then, too.
      if (s.live && x.opt.emit == EmitKind::Osdi && !x.opt.testbenchDevice) {
        LLVMValueRef isShort = LLVMBuildAnd(b, LLVMBuildFCmp(b, LLVMRealOEQ, mode, c(2.0), ""),
                                            LLVMBuildFCmp(b, LLVMRealOEQ, load(s.live), zero, ""), "");
        LLVMValueRef ohms = select(isShort, c(1e-12), zero);
        add(at(RES, row), fmul(ohms, flow), true);
        addJacobian(row, row, ohms, true);
      }
      const Set& own = D.branchDep[k];
      for (size_t u = 0; u < own.size(); ++u) {
        if (W_ && !D.isAux(own[u])) continue;
        LLVMValueRef t = W_ ? lane(loadVector(s.groups[place_[own[u]] / W_]), own[u]) : load(s.tangent[u]);
        addJacobian(row, own[u], select(indirect, fneg(t), t), true);
      }
      auto signedGroup = [&](LLVMValueRef from) {
        LLVMValueRef t = loadVector(from);
        return select(indirect, fneg(t), t);
      };
      for (uint32_t g = 0; g < s.groups.size(); ++g)
        if (s.groups[g]) addRow(rowJ_, row, g, signedGroup(s.groups[g]), true);
      if (!s.charge) continue;
      LLVMValueRef q = load(s.charge);  // what d/dt is taken of: - Q in place of - ddt(q)
      storeAt(select(indirect, q, fneg(q)), CHG, row);
      for (uint32_t g = 0; g < s.qGroups.size(); ++g)
        if (s.qGroups[g]) addRow(rowQ_, row, g, signedGroup(s.qGroups[g]), true);
      const Set& all = D.branchQ[k];
      for (size_t u = 0; u < all.size(); ++u) {
        const bool aux = D.isAux(all[u]);
        if (aux ? !limQ_ || D.auxCol(all[u]).kind != CfgDeps::Aux::Limit : W_ != 0) continue;
        LLVMValueRef t = W_ ? lane(loadVector(s.qGroups[place_[all[u]] / W_]), all[u]) : load(s.qTangent[u]);
        t = select(indirect, fneg(t), t);
        if (aux) {
          add(at(limQ_, row), fmul(t, load(delta_[D.auxCol(all[u]).index])), true);
          continue;
        }
        const uint32_t e = entryOf(row, all[u]);
        if (e == kNone32 || !T_->entries[e].react)
          fail(std::format("no reactive Jacobian entry ({}, {}) in the pattern", row, all[u]));
        else
          add(at(JQ, T_->reactAt(e)), t, true);
      }
    }
    writeRows();
    // Port branches (LRM 5.4.3): the flow into the module
    // through port p is what the module sends out of p, the node equation of p:
    // flow - RES[p] = 0, its derivative the flow's column minus p's row.
    for (uint32_t k = 0; k < D.flows; ++k) {
      const AmirModule::FlowBranch& f = m.flows[k];
      const uint32_t row = D.nets + k;
      if (!f.port || f.pos >= D.nets) continue;
      storeAt(fsub(loadAt(X, row), loadAt(RES, f.pos)), RES, row);
      if (point()) {
        for (uint32_t u = 0; u < cols(); ++u)
          store(fneg(load(at(JR, uint64_t(f.pos) * cols() + u))), at(JR, uint64_t(row) * cols() + u));
        add(at(JR, uint64_t(row) * cols() + row), one, false);
        continue;
      }
      // The node form: the entries of p's row, negated (cfgNodeTable gave the port row the same columns).
      for (uint32_t e = 0; e < T_->entries.size(); ++e) {
        const NodeEntry& en = T_->entries[e];
        if (en.row != f.pos) continue;
        uint32_t own = entryOf(row, en.col);
        if (own == kNone32) {
          fail(std::format("no entry ({}, {}) for a port branch", row, en.col));
          continue;
        }
        if (en.resist) storeAt(fneg(loadAt(JR, e)), JR, own);
        if (reactive() && en.react) storeAt(fneg(loadAt(JQ, T_->reactAt(e))), JQ, T_->reactAt(own));
      }
      add(jacobian(row, row), one, false);
      if (reactive()) storeAt(fneg(loadAt(CHG, f.pos)), CHG, row);
      if (limRhs_) storeAt(fneg(loadAt(limRhs_, f.pos)), limRhs_, row);
      if (limQ_) storeAt(fneg(loadAt(limQ_, f.pos)), limQ_, row);
    }
    if (!point())
      for (uint32_t s = 0; s < D.implicit; ++s) {  // d/dt(x_s) - y_s = 0
        const uint32_t row = D.nets + D.flows + s;
        storeAt(fneg(loadAt(X, row)), RES, row);
        addJacobian(row, row, c(-1.0), false);
      }
    if (const uint32_t cells = part == Part::Lean ? carriedCells() : noise_ && carried != kNone32 ? 0 : M; cells != 0)
      copy(next, 0, memory, 0, cells);
    if (lenCells_ != 0) copy(next, lenBase_, memLen_, 0, lenCells_);
    if (usesCtx_ && (part != Part::Observer || std::ranges::any_of(body.insts, [](const ir::Inst& in) {
                       return static_cast<AOp>(in.op) == AOp::SysTask;
                     })))
      whenCtxUsed([&] { runtime("vams_ctx_end", x.voidTy, {ctx}); });
    if (D.settles()) {
      // Settled when every probe read what this pass contributed: the value to 1e-15
      // relative, the derivatives exactly, as the interpreter decides it.
      LLVMValueRef same = LLVMConstInt(x.i1, 1, 0);
      for (uint32_t k = 0; k < D.probes.size(); ++k) {
        if (D.late[k]) continue;
        LLVMValueRef a = load(probe_[k].value), s = load(sum_[k].value);
        LLVMValueRef diff = intrinsic("llvm.fabs", fsub(a, s));
        LLVMValueRef scale = fmul(c(1e-15), maxOf(intrinsic("llvm.fabs", a), intrinsic("llvm.fabs", s)));
        LLVMValueRef close =
            LLVMBuildOr(b, LLVMBuildFCmp(b, LLVMRealOEQ, a, s, ""), LLVMBuildFCmp(b, LLVMRealOLE, diff, scale, ""), "");
        close = LLVMBuildOr(
            b, close,
            LLVMBuildAnd(b, LLVMBuildFCmp(b, LLVMRealUNO, a, a, ""), LLVMBuildFCmp(b, LLVMRealUNO, s, s, ""), ""), "");
        same = LLVMBuildAnd(b, same, close, "");
        same = LLVMBuildAnd(b, same, LLVMBuildFCmp(b, LLVMRealUNE, load(probe_[k].ok), zero, ""), "");
        for (size_t u = 0; u < probe_[k].tangent.size(); ++u)
          same = LLVMBuildAnd(
              b, same, LLVMBuildFCmp(b, LLVMRealOEQ, load(probe_[k].tangent[u]), load(sum_[k].tangent[u]), ""), "");
        store(s, probe_[k].value);
        store(one, probe_[k].ok);
        for (size_t u = 0; u < probe_[k].tangent.size(); ++u) store(load(sum_[k].tangent[u]), probe_[k].tangent[u]);
      }
      LLVMValueRef count = LLVMBuildAdd(b, LLVMBuildLoad2(b, x.i32, passes, ""), x.ci32(1), "");
      store(count, passes);
      LLVMValueRef index = LLVMBuildLoad2(b, x.i32, status, "");
      LLVMValueRef again = LLVMBuildAnd(b, LLVMBuildNot(b, same, ""), LLVMBuildICmp(b, LLVMIntEQ, index, x.ci32(0), ""),
                                        "");  // an index error ends it
      LLVMValueRef exhausted = LLVMBuildICmp(b, LLVMIntUGE, count, x.ci32(8), "");
      store(select(LLVMBuildAnd(b, again, exhausted, ""), LLVMBuildOr(b, index, x.ci32(VAMS_STATUS_UNSETTLED), ""),
                   index),
            status);
      LLVMBasicBlockRef done = block("done");
      LLVMBuildCondBr(b, LLVMBuildAnd(b, again, LLVMBuildNot(b, exhausted, ""), ""), pass, done);
      LLVMPositionBuilderAtEnd(b, done);
    }
    writeOutputs();
    if (!point()) copyOut();
    LLVMBuildRet(b, finalStatus());
  }
  // The contract's outputs, from the local buffers to the arrays vams_env names (each may
  // be null, and so may env for a module that does not need the run-time library).
  void copyOut() {
    struct Out {
      LLVMValueRef buf;
      size_t field;
      uint64_t count;
      bool bytes;
    };
    std::vector<Out> outs;
    if (limRhs_) outs.push_back({limRhs_, offsetof(vams_env, lim_rhs), U, false});
    if (limQ_) outs.push_back({limQ_, offsetof(vams_env, lim_rhs_q), U, false});
    if (noiseBuf_) outs.push_back({noiseBuf_, offsetof(vams_env, noise), 3 * T_->noise.size(), false});
    if (acBuf_) outs.push_back({acBuf_, offsetof(vams_env, ac), 3 * T_->ac.size(), false});
    if (flowBuf_) outs.push_back({flowBuf_, offsetof(vams_env, flow_mode), D.flows, true});
    if (dynSite_) {  // per table entry: dRES[row]/d(delayed) * d(operand)/dx[col]
      if (!T_->dyn.empty()) {
        dynOut_ = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, T_->dyn.size()), "dyn_out");
        for (uint32_t e = 0; e < T_->dyn.size(); ++e)
          storeAt(fmul(loadAt(dynCoef_, uint64_t(T_->dyn[e].row) * D.numDyn + T_->dyn[e].site), loadAt(dynDx_, e)),
                  dynOut_, e);
        outs.push_back({dynOut_, offsetof(vams_env, ac_dyn), T_->dyn.size(), false});
      }
      outs.push_back({dynSite_, offsetof(vams_env, ac_dyn_site), 2ull * D.numDyn, false});
    }
    if (device_) {
      static constexpr std::pair<size_t, size_t> kLaneFields[] = {
          {offsetof(vams_env, lim_rhs), offsetof(vams_lane_env, lim_rhs)},
          {offsetof(vams_env, lim_rhs_q), offsetof(vams_lane_env, lim_rhs_q)},
          {offsetof(vams_env, noise), offsetof(vams_lane_env, noise)},
          {offsetof(vams_env, ac), offsetof(vams_lane_env, ac)},
          {offsetof(vams_env, flow_mode), offsetof(vams_lane_env, flow_mode)}};
      for (Out& o : outs)
        for (auto [host, lane] : kLaneFields)
          if (o.field == host) {
            o.field = lane;
            break;
          }
      if (usesBound_ || dense_) outs.push_back({bound_, offsetof(vams_lane_env, bound_step), 1, false});
      if (dense_) {
        for (const Out& o : outs)
          for (uint64_t k = 0; k < o.count; ++k)
            store(loadAt(o.buf, k), laneAt(x.f64, groupField_.at(o.field), x.ci64(k)));
        return;
      }
    }
    if (part == Part::Observer)
      std::erase_if(outs,
                    [](const Out& o) { return o.field != offsetof(vams_env, noise); });  // the rest is the evaluation's
    if (outs.empty()) return;
    LLVMBasicBlockRef has = block("env"), done = block("out");
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, env, LLVMConstNull(x.ptr), ""), done, has);
    LLVMPositionBuilderAtEnd(b, has);
    for (const Out& o : outs) {
      LLVMValueRef dst = loadField(env, o.field, x.ptr);
      LLVMBasicBlockRef copy = block("copy"), next = block("copied");
      LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, dst, LLVMConstNull(x.ptr), ""), next, copy);
      LLVMPositionBuilderAtEnd(b, copy);
      if (device_) {
        for (uint64_t k = 0; k < o.count; ++k) {
          LLVMValueRef v = loadAt(o.buf, k);
          if (o.bytes)
            LLVMSetAlignment(LLVMBuildStore(b, LLVMBuildFPToUI(b, v, x.i8, ""), laneAt(x.i8, dst, x.ci64(k))), 1);
          else
            store(v, laneAt(x.f64, dst, x.ci64(k)));
        }
      } else if (o.bytes) {  // flow modes: one byte each
        for (uint64_t k = 0; k < o.count; ++k) {
          LLVMValueRef v = LLVMBuildFPToUI(b, loadAt(o.buf, k), x.i8, "");
          LLVMSetAlignment(LLVMBuildStore(b, v, bytes(dst, k)), 1);
        }
      } else {
        LLVMBuildMemCpy(b, dst, 8, o.buf, 8, x.ci64(8 * o.count));
      }
      LLVMBuildBr(b, next);
      LLVMPositionBuilderAtEnd(b, next);
    }
    LLVMBuildBr(b, done);
    LLVMPositionBuilderAtEnd(b, done);
  }
  // std::max(a, b) as the interpreter writes it: a < b ? b : a.
  LLVMValueRef maxOf(LLVMValueRef a, LLVMValueRef y) { return select(less(a, y), y, a); }

  Unit& x;
  LLVMBuilderRef b;
  const AmirModule& m;
  const ir::Body& body;
  const CfgDeps& D;
  const NodeTable* T_;
  Variant v_;
  const uint32_t U, M;
  std::vector<LLVMValueRef> val_;
  std::vector<std::vector<LLVMValueRef>> tan_;  // per instruction, parallel to its dependence set
  // What this kernel emits at all (live_), the values whose tangents something reads
  // (tanNeeded_), and the i1 a 0.0/1.0 was made from (flag_). LLVM would delete the rest,
  // but only after paying for it: a kernel over the split limit (llvm_split.cpp) is cut or
  // optimised less, so unread derivatives cost run time too.
  std::vector<uint8_t> live_, tanNeeded_;
  std::vector<LLVMValueRef> flag_;
  LLVMValueRef flagNumber(uint32_t i, LLVMValueRef flag) {
    flag_[i] = flag;
    return number(flag);
  }
  // Ops with nothing but a value: left out when no live instruction reads the value.
 public:
  static bool skippable(AOp op) {
    switch (op) {
      case AOp::Phi:
      case AOp::Const:
      case AOp::Param:
      case AOp::Potential:
      case AOp::SysQuery:
      case AOp::Neg:
      case AOp::LogNot:
      case AOp::BitNot:
      case AOp::IntToReal:
      case AOp::RealToInt:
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
      case AOp::Select:
      case AOp::Call:
      case AOp::Arg:
      case AOp::Shl:
      case AOp::LShr:
      case AOp::AShr:
      case AOp::UDiv:
      case AOp::UMod:
      case AOp::Cvt:
      case AOp::Bitcast: return true;
      default: return false;
    }
  }

 private:
  void computeLiveness() {
    const uint32_t n = static_cast<uint32_t>(body.insts.size());
    live_.assign(n, 0);
    tanNeeded_.assign(n, 0);
    flag_.assign(n, nullptr);
    auto isValue = [](ir::Operand k) {
      return k == ir::Operand::V || k == ir::Operand::O;
    };
    std::vector<uint32_t> work;
    {
      auto mark = [&](uint32_t v) {
        if (v < n && !live_[v]) {
          live_[v] = 1;
          work.push_back(v);
        }
      };
      for (uint32_t i = 0; i < n; ++i) {
        const ir::Inst& in = body.insts[i];
        AOp op = static_cast<AOp>(in.op);
        if (op == AOp::JacResist || op == AOp::JacReact) continue;  // inst() ignores them
        // An effect, a terminator, a value read from elsewhere; a pinned value; an operation the
        // kernel checks the domain of (the check is an effect).
        if (plan && (plan->is[i] || plan->isWarm(i)) && !(domainChecks_ && domainChecked(in)))
          continue;  // only what reads it wants it
        if (noise_ && isContribution(op) && noise_->keyOf[i] == kNone32 && D.probes.empty())
          continue;  // eval_noise answers with its sums alone
        if (!skippable(op) || (domainChecks_ && ((in.flags & ir::kPinned) || domainChecked(in))))
          mark(i);  // (pinned: its failure is what counts)
      }
      while (!work.empty()) {
        uint32_t i = work.back();
        work.pop_back();
        const ir::Inst& in = body.insts[i];
        if (plan && plan->cached(i) && !(domainChecks_ && domainChecked(in))) continue;  // read, not computed
        const ir::OpInfo& oi = kAmirOps[in.op];
        if (isValue(oi.a)) mark(in.a);
        if (isValue(oi.b)) mark(in.b);
        if (isValue(oi.c)) mark(in.c);
      }
    }
    {
      auto need = [&](uint32_t v) {
        if (v < n && !tanNeeded_[v]) {
          tanNeeded_[v] = 1;
          work.push_back(v);
        }
      };
      // Which operands' tangents an instruction reads: all of them unless the op is known.
      auto operands = [&](uint32_t i, bool self) {
        const ir::Inst& in = body.insts[i];
        const ir::OpInfo& oi = kAmirOps[in.op];
        switch (static_cast<AOp>(in.op)) {
          // no derivative, or no reader in this emitter
          case AOp::Const:
          case AOp::Param:
          case AOp::Potential:
          case AOp::SysQuery:
          case AOp::LogNot:
          case AOp::BitNot:
          case AOp::RealToInt:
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
          case AOp::CondBr:
          case AOp::Br:
          case AOp::Ret:
          case AOp::JacResist:
          case AOp::JacReact:
          case AOp::SysTask:
          case AOp::ParamSet:
          case AOp::ParamCheck:
          case AOp::ParamIn: return;
          case AOp::Store:
            if (!D.memDep[in.a].empty()) need(in.c);
            return;
          // the result's tangent is made of the operands' tangents
          case AOp::Phi:
          case AOp::Neg:
          case AOp::IntToReal:
          case AOp::Add:
          case AOp::Sub:
          case AOp::Mul:
          case AOp::Div:
          case AOp::Mod:
          case AOp::Pow:
          case AOp::Arg:
            if (!self) return;
            if (isValue(oi.a)) need(in.a);
            if (isValue(oi.b)) need(in.b);
            return;
          case AOp::Select:
          case AOp::Call:
            if (!self) return;
            need(in.b);
            if (in.c != kNone32) need(in.c);
            return;
          default:  // an effect or an operator of the run-time library: every operand
            if (isValue(oi.a)) need(in.a);
            if (isValue(oi.b)) need(in.b);
            if (isValue(oi.c)) need(in.c);
            return;
        }
      };
      for (uint32_t i = 0; i < n; ++i)
        if (live_[i] && !skippable(static_cast<AOp>(body.insts[i].op))) {
          tanNeeded_[i] = 1;  // a root keeps its own tangents (a load, an operator's result)
          operands(i, true);
        }
      while (!work.empty()) {
        uint32_t i = work.back();
        work.pop_back();
        if (live_[i]) operands(i, true);
      }
    }
  }
  std::vector<LLVMBasicBlockRef> last_;
  LLVMBasicBlockRef finish_ = nullptr;
  bool domainChecks_ =
      false;  // math functions or `%` (point form; node form with the run-time library): vams_sys_domain_error
  LLVMValueRef steps_ = nullptr;  // instructions run in loops in this evaluation (AmirMachine::stepLimit)
  // A back edge from block k to block `to`: the loop's instructions are counted, as the
  // interpreter counts every instruction it runs; past its limit the evaluation ends with
  // VAMS_STATUS_RUNAWAY ("evaluation did not finish within ... instructions").
  void backEdge(uint32_t k, uint32_t to) {
    uint64_t n = 0;
    for (uint32_t j = to; j <= k; ++j) n += body.blocks[j].count;
    LLVMValueRef s = LLVMBuildAdd(b, LLVMBuildLoad2(b, x.i64, steps_, ""), x.ci64(n), "");
    LLVMBuildStore(b, s, steps_);
    LLVMBasicBlockRef stop = block("runaway"), go = block("loop");
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntUGT, s, x.ci64(kStepLimit), ""), stop, go);
    LLVMPositionBuilderAtEnd(b, stop);
    store(LLVMBuildOr(b, LLVMBuildLoad2(b, x.i32, status, ""), x.ci32(VAMS_STATUS_RUNAWAY), ""), status);
    LLVMBuildRet(b, finalStatus());
    LLVMPositionBuilderAtEnd(b, go);
  }
  std::vector<MemVar> mem_;
  std::vector<Sum> branch_, probe_, sum_;
  std::vector<uint32_t> opSites_;  // state slots of the operator call sites
  std::vector<uint8_t> spilled_;   // per instruction: lives in a stack slot (computeSpills)
  std::vector<LLVMValueRef> valSlot_;
  std::vector<std::vector<LLVMValueRef>> tanSlot_;
  std::map<std::pair<uint32_t, int>, std::vector<LLVMValueRef>>
      phiIn_;  // (phi, side) -> its input loaded in the predecessor
  bool usesCtx_ = false, needsEnv_ = false;
  bool tells_ = false;  // display tasks that only leave a note (ir::kToldLater)
  bool lanes_ = false, device_ = false, dense_ = false, usesBound_ = false;
  LLVMValueRef envStride_ = nullptr;                     // of the arrays that stand for vams_env
  std::unordered_map<size_t, LLVMValueRef> groupField_;  // dense: the parameter for a field of vams_lane_env
  std::vector<uint32_t> given_;                          // dense: the parameters param_given has a row for
  LLVMValueRef cardShift_ = nullptr, effects_ = nullptr,
               bound_ = nullptr;  // device: VAMS_STATUS_* of tasks and $limit; the smallest $bound_step
  std::vector<std::string> simparams_;
  const NoisePlan* noise_ = nullptr;
  LLVMValueRef lane_ = nullptr, stride_ = nullptr;
  LLVMValueRef mode_ = nullptr;  // point form: the flags parameter (small signal: the mode)
  LLVMTypeRef strTy = nullptr;
  LLVMValueRef cache = nullptr;
  LLVMValueRef env = nullptr, step = nullptr, ctx = nullptr, opAcc = nullptr, opNext = nullptr, given = nullptr,
               ports = nullptr;
  // The contract's outputs (node form): built locally, copied to vams_env at the end.
  LLVMValueRef cardCache_ = nullptr;                     // the block of SetupPlan::card
  LLVMValueRef warmAt_ = nullptr, warmTo_ = nullptr;     // Variant::Warm: V(pivot), the cells it writes
  LLVMValueRef warmCard_ = nullptr, warmOwn_ = nullptr;  // where this evaluation reads the warm cells
  LLVMValueRef limRhs_ = nullptr, limQ_ = nullptr, noiseBuf_ = nullptr, acBuf_ = nullptr, flowBuf_ = nullptr;
  LLVMValueRef noiseProbe_ = nullptr, noiseSums_ = nullptr, noiseArgs_ = nullptr;
  LLVMBasicBlockRef entry_ = nullptr;
  std::array<LLVMValueRef, 5> shared_{};
  LLVMValueRef dynCoef_ = nullptr, dynSite_ = nullptr, dynDx_ = nullptr,
               dynOut_ = nullptr;  // absdelay: [row][site], [site]{td, partial}, [entry]
  // Set-up code (Variant::Setup): the card's values and texts in, the parameter vector and texts out.
  LLVMValueRef paramIn_ = nullptr, paramInText_ = nullptr, paramText_ = nullptr, refused_ = nullptr;

 public:
  std::vector<std::string> textDefaults;  // per parameter: a string parameter's default (main bodies)
 private:
  std::vector<LLVMValueRef> delta_;  // per $limit site: lim - access of this pass
  // String variables that keep their value: their lengths (stringCells)
  LLVMValueRef memLen_ = nullptr;
  uint32_t lenCells_ = 0, lenBase_ = 0;
  uint32_t H_ = 0;  // point form: where the ddt history starts (after the memory and the lengths)
  std::vector<uint32_t> lenOf_;

 public:
  const StringInterner* strings_ = nullptr;  // names for messages
 private:
  LLVMValueRef X = nullptr, P = nullptr, temperature = nullptr, abstime = nullptr, dt = nullptr, prev = nullptr,
               next = nullptr, RES = nullptr, CHG = nullptr, JR = nullptr, JQ = nullptr, zero = nullptr, one = nullptr,
               status = nullptr, passes = nullptr, memory = nullptr;
};

// <m>_eval_nodes_batch for a CFG module: the scalar kernel, once per instance. Gathers
// instance i's column of every struct-of-arrays input, calls eval_nodes, scatters its
// outputs (only the Jacobian parts that exist), ORs the statuses.
}  // namespace
// The instances go through it in groups of a vector: a column's line is touched once per group, not once per
// instance, and the card and the set-up values, most of what an instance has, are gathered only when the group's
// are not those the buffers hold: in a batch many instances have the same, and to ask costs one comparison of
// vectors per column. `card`: the parameters the kernel reads.
static LLVMValueRef emitLaneLoop(Unit& x, const NodeTable& t, uint32_t numParams, const std::vector<uint32_t>& card,
                                 LLVMValueRef scalar, const std::string& name, uint32_t numCache) {
  LLVMBuilderRef b = x.b;
  std::array<LLVMTypeRef, 14> params{x.i64, x.i64, x.ptr, x.ptr, x.ptr, x.f64, x.f64,
                                     x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};
  LLVMValueRef fn = LLVMAddFunction(x.mod, name.c_str(),
                                    LLVMFunctionType(x.i32, params.data(), static_cast<unsigned>(params.size()), 0));
  x.exported(fn);
  x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
  LLVMValueRef n = LLVMGetParam(fn, 0), stride = LLVMGetParam(fn, 1), V = LLVMGetParam(fn, 2), P = LLVMGetParam(fn, 3),
               cacheSoa = LLVMGetParam(fn, 4), temperature = LLVMGetParam(fn, 5), abstime = LLVMGetParam(fn, 6),
               RES = LLVMGetParam(fn, 7), CHG = LLVMGetParam(fn, 8), JR = LLVMGetParam(fn, 9),
               JQ = LLVMGetParam(fn, 10), prev = LLVMGetParam(fn, 11), next = LLVMGetParam(fn, 12),
               envs = LLVMGetParam(fn, 13);
  const uint32_t N = t.size(), E = static_cast<uint32_t>(t.entries.size()), S = t.state;
  const unsigned W = std::max(1u, x.target.vectorWidth);
  LLVMTypeRef lanesTy = x.vec(W), bitsTy = W == 1 ? x.i64 : LLVMVectorType(x.i64, W);
  auto block = [&](const char* label) {
    return LLVMAppendBasicBlockInContext(x.c, fn, label);
  };
  LLVMPositionBuilderAtEnd(b, block("entry"));
  auto buffer = [&](uint32_t count, const char* label) {
    LLVMValueRef a = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, std::max(count, 1u)), label);
    LLVMSetAlignment(a, 64);
    return a;
  };
  // Per lane: what goes in and comes out; one card.
  LLVMValueRef v = buffer(N * W, "v"), sp = buffer(S * W, "prev"), res = buffer(N * W, "res"),
               chg = buffer(N * W, "chg"), jr = buffer(E * W, "jr"), jq = buffer(E * W, "jq"),
               sn = buffer(S * W, "next"), p = buffer(numParams, "p"), ca = buffer(numCache, "cache");
  LLVMValueRef statusAt = LLVMBuildAlloca(b, x.i32, "status"), heldAt = LLVMBuildAlloca(b, x.i1, "held");
  LLVMBuildStore(b, x.ci32(0), statusAt);
  auto at = [&](LLVMValueRef base, LLVMValueRef k) {
    return LLVMBuildGEP2(b, x.f64, base, &k, 1, "");
  };
  auto add = [&](LLVMValueRef a, LLVMValueRef c) {
    return LLVMBuildAdd(b, a, c, "");
  };
  auto mul = [&](LLVMValueRef a, uint64_t k) {
    return LLVMBuildMul(b, a, x.ci64(k), "");
  };
  auto column = [&](LLVMValueRef base, LLVMValueRef k, LLVMValueRef i) {
    return at(base, add(LLVMBuildMul(b, k, stride, ""), i));
  };  // &X[k * stride + i]
  // body(k) for k in [0, count): written out if there are few, else a loop (memory variables: arrays of thousands
  // of cells would make the function, and LLVM's time on it, grow with them).
  auto each = [&](LLVMValueRef count, uint64_t known, auto&& body) {
    if (known <= 4) {
      for (uint64_t k = 0; k < known; ++k) body(x.ci64(k));
      return;
    }
    LLVMBasicBlockRef from = LLVMGetInsertBlock(b), loop = block("each"), after = block("each.done");
    LLVMBuildBr(b, loop);
    LLVMPositionBuilderAtEnd(b, loop);
    LLVMValueRef k = LLVMBuildPhi(b, x.i64, "k"), zero = x.ci64(0);
    body(k);
    LLVMValueRef k1 = add(k, x.ci64(1));
    LLVMBasicBlockRef latch = LLVMGetInsertBlock(b);
    LLVMAddIncoming(k, &zero, &from, 1);
    LLVMAddIncoming(k, &k1, &latch, 1);
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, k1, count, ""), loop, after);
    LLVMPositionBuilderAtEnd(b, after);
  };
  auto times = [&](uint64_t count, auto&& body) {
    each(x.ci64(count), count, body);
  };
  auto load = [&](LLVMTypeRef ty, LLVMValueRef from) {
    LLVMValueRef r = LLVMBuildLoad2(b, ty, from, "");
    LLVMSetAlignment(r, 8);
    return r;
  };
  auto store = [&](LLVMValueRef value, LLVMValueRef to) {
    LLVMSetAlignment(LLVMBuildStore(b, value, to), 8);
  };
  // The parts of a Jacobian that exist, as runs of entries: the others are never touched.
  auto runs = [&](bool resist) {
    std::vector<std::pair<uint32_t, uint32_t>> r;
    for (uint32_t k = 0; k < E; ++k) {
      if (!(resist ? t.entries[k].resist : t.entries[k].react)) continue;
      if (!r.empty() && r.back().first + r.back().second == k)
        ++r.back().second;
      else
        r.push_back({k, 1});
    }
    return r;
  };
  struct Part {
    LLVMValueRef local, soa;
    uint32_t width, first, count;  // of the local array, per lane
  };
  std::vector<Part> in{{v, V, N, 0, N}, {sp, prev, S, 0, S}},
      out{{res, RES, N, 0, N}, {chg, CHG, N, 0, N}, {sn, next, S, 0, S}};
  for (auto [first, count] : runs(true)) out.push_back({jr, JR, E, first, count});
  for (auto [first, count] : runs(false)) out.push_back({jq, JQ, E, first, count});
  auto lane = [&](const Part& a, uint64_t l, LLVMValueRef k) {
    return at(a.local, add(x.ci64(l * a.width + a.first), k));
  };
  auto gather = [&](LLVMValueRef i) {
    for (uint32_t k : card) store(load(x.f64, column(P, x.ci64(k), i)), at(p, x.ci64(k)));
    times(numCache, [&](LLVMValueRef k) { store(load(x.f64, column(cacheSoa, k, i)), at(ca, k)); });
  };
  LLVMTypeRef scalarTy = LLVMGlobalGetValueType(scalar);
  auto call = [&](LLVMValueRef l, LLVMValueRef i) {  // instance i from lane l's buffers
    // envs[i], or null without an array
    LLVMValueRef envOffset = mul(i, sizeof(vams_env));
    LLVMValueRef env = LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntEQ, envs, LLVMConstNull(x.ptr), ""),
                                       LLVMConstNull(x.ptr), LLVMBuildGEP2(b, x.i8, envs, &envOffset, 1, ""), "");
    std::array<LLVMValueRef, 12> args{at(v, mul(l, N)),
                                      p,
                                      numCache ? ca : LLVMConstNull(x.ptr),
                                      temperature,
                                      abstime,
                                      at(res, mul(l, N)),
                                      at(chg, mul(l, N)),
                                      at(jr, mul(l, E)),
                                      at(jq, mul(l, E)),
                                      at(sp, mul(l, S)),
                                      at(sn, mul(l, S)),
                                      env};
    LLVMValueRef one = LLVMBuildCall2(b, scalarTy, scalar, args.data(), 12, "");
    LLVMBuildStore(b, LLVMBuildOr(b, LLVMBuildLoad2(b, x.i32, statusAt, ""), one, ""), statusAt);
  };

  // ---- whole groups ----
  LLVMValueRef whole = LLVMBuildAnd(b, n, x.ci64(~uint64_t(W - 1)), ""), zero64 = x.ci64(0);
  if (W > 1) {
    LLVMBasicBlockRef entry = LLVMGetInsertBlock(b), first = block("first"), group = block("group"),
                      rest = block("rest");
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, whole, zero64, ""), rest, first);
    LLVMPositionBuilderAtEnd(b, first);
    gather(zero64);
    LLVMBasicBlockRef firstEnd = LLVMGetInsertBlock(b);
    LLVMBuildBr(b, group);
    LLVMPositionBuilderAtEnd(b, group);
    LLVMValueRef i = LLVMBuildPhi(b, x.i64, "i");
    LLVMValueRef any = LLVMConstNull(bitsTy);
    auto differs = [&](LLVMValueRef columnAt, LLVMValueRef localAt) {
      return LLVMBuildXor(b, load(bitsTy, columnAt), LLVMBuildBitCast(b, x.splat(load(x.f64, localAt), W), bitsTy, ""),
                          "");
    };
    for (uint32_t k : card) any = LLVMBuildOr(b, any, differs(column(P, x.ci64(k), i), at(p, x.ci64(k))), "");
    LLVMValueRef sumAt = nullptr;
    if (numCache) {
      LLVMBasicBlockRef here = LLVMGetInsertBlock(b);
      LLVMPositionBuilderBefore(b, LLVMGetFirstInstruction(LLVMGetEntryBasicBlock(fn)));
      sumAt = LLVMBuildAlloca(b, bitsTy, "sum");
      LLVMPositionBuilderAtEnd(b, here);
      LLVMBuildStore(b, any, sumAt);
      times(numCache, [&](LLVMValueRef k) {
        LLVMBuildStore(
            b, LLVMBuildOr(b, LLVMBuildLoad2(b, bitsTy, sumAt, ""), differs(column(cacheSoa, k, i), at(ca, k)), ""),
            sumAt);
      });
      any = LLVMBuildLoad2(b, bitsTy, sumAt, "");
    }
    const char* reduce = "llvm.vector.reduce.or";
    LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID(reduce, std::strlen(reduce)), &bitsTy, 1);
    LLVMBuildStore(
        b, LLVMBuildICmp(b, LLVMIntEQ, LLVMBuildCall2(b, LLVMGlobalGetValueType(f), f, &any, 1, ""), zero64, ""),
        heldAt);
    for (const Part& a : in)
      times(a.count, [&](LLVMValueRef k) {
        LLVMValueRef all = load(lanesTy, column(a.soa, add(k, x.ci64(a.first)), i));
        for (unsigned l = 0; l < W; ++l) store(LLVMBuildExtractElement(b, all, x.ci32(l), ""), lane(a, l, k));
      });
    times(W, [&](LLVMValueRef l) {
      LLVMBasicBlockRef other = block("card"), run = block("instance");
      LLVMBuildCondBr(b, LLVMBuildLoad2(b, x.i1, heldAt, ""), run, other);
      LLVMPositionBuilderAtEnd(b, other);
      gather(add(i, l));
      LLVMBuildBr(b, run);
      LLVMPositionBuilderAtEnd(b, run);
      call(l, add(i, l));
    });
    for (const Part& a : out)
      times(a.count, [&](LLVMValueRef k) {
        LLVMValueRef all = LLVMGetPoison(lanesTy);
        for (unsigned l = 0; l < W; ++l)
          all = LLVMBuildInsertElement(b, all, load(x.f64, lane(a, l, k)), x.ci32(l), "");
        store(all, column(a.soa, add(k, x.ci64(a.first)), i));
      });
    LLVMValueRef i1 = add(i, x.ci64(W));
    LLVMBasicBlockRef latch = LLVMGetInsertBlock(b);
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, i1, whole, ""), group, rest);
    LLVMAddIncoming(i, &zero64, &firstEnd, 1);
    LLVMAddIncoming(i, &i1, &latch, 1);
    LLVMPositionBuilderAtEnd(b, rest);
    LLVMValueRef from = LLVMBuildPhi(b, x.i64, "");
    LLVMAddIncoming(from, &zero64, &entry, 1);
    LLVMAddIncoming(from, &whole, &latch, 1);
    whole = from;
  } else {
    whole = zero64;
  }
  // ---- the last instances ----
  LLVMBasicBlockRef from = LLVMGetInsertBlock(b), header = block("last"), body = block("one"), done = block("done");
  LLVMBuildBr(b, header);
  LLVMPositionBuilderAtEnd(b, header);
  LLVMValueRef i = LLVMBuildPhi(b, x.i64, "i");
  LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, i, n, ""), body, done);
  LLVMPositionBuilderAtEnd(b, body);
  gather(i);
  for (const Part& a : in)
    times(a.count,
          [&](LLVMValueRef k) { store(load(x.f64, column(a.soa, add(k, x.ci64(a.first)), i)), lane(a, 0, k)); });
  call(zero64, i);
  for (const Part& a : out)
    times(a.count,
          [&](LLVMValueRef k) { store(load(x.f64, lane(a, 0, k)), column(a.soa, add(k, x.ci64(a.first)), i)); });
  LLVMValueRef i1 = add(i, x.ci64(1));
  LLVMBasicBlockRef last = LLVMGetInsertBlock(b);
  LLVMBuildBr(b, header);
  LLVMAddIncoming(i, &whole, &from, 1);
  LLVMAddIncoming(i, &i1, &last, 1);
  LLVMPositionBuilderAtEnd(b, done);
  LLVMBuildRet(b, LLVMBuildLoad2(b, x.i32, statusAt, ""));
  return fn;
}

namespace {
// The parameters of eval_nodes_batch (the last: the environments), or of a vams_group_fn.
std::vector<LLVMTypeRef> batchParams(Unit& x, bool group) {
  std::vector<LLVMTypeRef> p{x.i64, x.i64, x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};
  if (group)
    appendGroupFields(x, p);
  else
    p.push_back(x.ptr);
  return p;
}
// What a lane kernel takes of them, up to the lane and the stride: no environment.
std::vector<LLVMValueRef> laneArguments(Unit& x, LLVMValueRef fn, size_t params, bool group) {
  std::vector<LLVMValueRef> a;
  for (unsigned k = 2; k < 13; ++k) a.push_back(LLVMGetParam(fn, k));
  a.push_back(LLVMConstNull(x.ptr));
  for (unsigned k = 13; group && k < params; ++k) a.push_back(LLVMGetParam(fn, k));
  return a;
}

}  // namespace

// A module whose node form runs one instance per SIMD lane (eval_nodes_batch through the
// lane kernel and the masked vectoriser): no run-time library (env), and no outputs besides the
// contract's arrays (limits, noise, AC stimuli, absdelay terms, branch flows go through env).
bool cfgLanes(const AmirModule& m, const CfgDeps& D, const NodeTable& t, bool skipSysTasks) {
  if (const char* off = std::getenv("VAMSC_CFG_LANES"); off && std::string_view(off) == "0")
    return false;  // measurement switch: one instance after the other
  if (flattened(m) || cfgNeedsEnv(m, skipSysTasks) || D.numLimits || D.flows || D.numDyn || !t.noise.empty() ||
      !t.ac.empty())
    return false;
  for (const ir::Inst& in : m.body.insts) {  // domain checks call the run-time library
    AOp op = static_cast<AOp>(in.op);
    if (op == AOp::SysTask || op == AOp::CallOp) return false;
  }
  return true;
}

// The same for a module that reads or writes vams_env: its lane kernel has arrays in its place (a
// vams_group_fn), and vams_dev_batch moves them from and to the environments, unless it does
// something no array says (operators with a history, strings, files, random numbers: cfgDeviceGap).
bool cfgGroups(const AmirModule& m, const CfgDeps& D, bool skipSysTasks) {
  if (const char* off = std::getenv("VAMSC_CFG_LANES"); off && std::string_view(off) == "0") return false;
  if (flattened(m) || D.numDyn || !cfgGiven(m)) return false;
  bool needsEnv = false;
  for (const ir::Inst& in : m.body.insts) {
    const AOp op = static_cast<AOp>(in.op);
    if ((op == AOp::CallOp || op == AOp::CallN || (op == AOp::SysTask && !skipSysTasks)) &&
        !cfgDeviceGap(m, in, needsEnv).empty())
      return false;
    if (op == AOp::CallN && static_cast<Builtin>(in.a) == Builtin::PortConnected && constantIndex(m, in) == kNone32)
      return false;
    if (op != AOp::SysTask && in.type == Type::String && op != AOp::Const && op != AOp::Arg) return false;
    if ((op == AOp::CmpEq || op == AOp::CmpNe || op == AOp::CmpLt || op == AOp::CmpLe || op == AOp::CmpGt ||
         op == AOp::CmpGe) &&
        m.body.insts[in.a].type == Type::String)
      return false;
  }
  return true;
}

// <m>_eval_nodes_batch through vams_dev_batch: the group function and what it needs to know of the module.
LLVMValueRef emitGroupBatch(Unit& x, const AmirModule& m, const CfgDeps& D, const NodeTable& t, LLVMValueRef group,
                            const CfgFn& nodes, const std::string& name) {
  LLVMBuilderRef b = x.b;
  auto words = [&](const std::vector<uint32_t>& v) {
    std::vector<LLVMValueRef> e;
    for (uint32_t w : v) e.push_back(x.ci32(w));
    return e.empty() ? LLVMConstNull(x.ptr) : x.privateConstant(LLVMConstArray2(x.i32, e.data(), e.size()), ".given");
  };
  std::vector<LLVMValueRef> parts, names;
  for (const NodeEntry& e : t.entries)
    parts.push_back(LLVMConstInt(x.i8, (e.resist ? VAMS_JAC_RESIST : 0) | (e.react ? VAMS_JAC_REACT : 0), 0));
  for (const std::string& s : cfgSimparams(m)) names.push_back(x.cstring(s));
  const std::vector<uint32_t> given = cfgGiven(m).value_or(std::vector<uint32_t>());
  uint32_t ports = 0;
  for (const ir::Inst& in : m.body.insts)
    if (static_cast<AOp>(in.op) == AOp::CallN && static_cast<Builtin>(in.a) == Builtin::PortConnected)
      ports = std::max(ports, constantIndex(m, in) + 1);
  auto count = [&](size_t n) {
    return x.ci32(static_cast<uint32_t>(n));
  };
  std::vector<LLVMValueRef> f{
      group,
      nodes.fn,
      x.ci32((nodes.needsEnv() ? VAMS_GROUP_ENV : 0u) | (nodes.usesCtx() ? VAMS_GROUP_CTX : 0u)),
      count(t.size()),
      count(m.params.size()),
      count(t.state),
      count(t.entries.size()),
      count(ports),
      count(D.numLimits),
      count(t.noise.size()),
      count(t.ac.size()),
      count(D.flows),
      count(given.size()),
      count(names.size()),
      count(t.cache),
      x.ci32(0),
      words(given),
      parts.empty() ? LLVMConstNull(x.ptr)
                    : x.privateConstant(LLVMConstArray2(x.i8, parts.data(), parts.size()), ".parts"),
      names.empty() ? LLVMConstNull(x.ptr)
                    : x.privateConstant(LLVMConstArray2(x.ptr, names.data(), names.size()), ".simparams")};
  LLVMValueRef kernel =
      x.privateConstant(LLVMConstStructInContext(x.c, f.data(), static_cast<unsigned>(f.size()), 0), ".batch");
  std::vector<LLVMTypeRef> params = batchParams(x, false), types{x.ptr};
  types.insert(types.end(), params.begin(), params.end());
  LLVMValueRef fn = LLVMAddFunction(x.mod, name.c_str(),
                                    LLVMFunctionType(x.i32, params.data(), static_cast<unsigned>(params.size()), 0));
  x.exported(fn);
  x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
  LLVMTypeRef driveTy = LLVMFunctionType(x.i32, types.data(), static_cast<unsigned>(types.size()), 0);
  LLVMValueRef drive = LLVMGetNamedFunction(x.mod, "vams_dev_batch");
  if (!drive) drive = LLVMAddFunction(x.mod, "vams_dev_batch", driveTy);
  LLVMPositionBuilderAtEnd(b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
  std::vector<LLVMValueRef> args{kernel};
  for (unsigned k = 0; k < params.size(); ++k) args.push_back(LLVMGetParam(fn, k));
  LLVMBuildRet(b, LLVMBuildCall2(b, driveTy, drive, args.data(), static_cast<unsigned>(args.size()), ""));
  return fn;
}

// A body this large (a module flattened from a hierarchy of thousands of instances) is
// compiled without LLVM's optimisation passes (`optnone`, so also at -O0 in code
// generation): several of them (jump threading, SimplifyCFG, GVN, the register
// allocator) are superlinear in the size of one function, and compile time would grow
// with the square of the hierarchy; the codegen unit's machine code is generated at -O0
// (the greedy register allocator alone takes seconds on such a function). And its
// eval_nodes_resist calls eval_nodes.
void unoptimised(Unit& x, LLVMValueRef fn) {
  // finish() cuts what it can of such a function into parts that LLVM optimises as any
  // function (llvm_split.cpp); what stays (a body of thousands of small blocks) is optnone.
  x.largeBody = true;
  x.attr(fn, LLVMAttributeFunctionIndex, "optnone");
  x.attr(fn, LLVMAttributeFunctionIndex, "noinline");
}
// A kernel of a compact model stays one function, however long: it is a graph of short blocks, which
// LLVM compiles in about linear time, and its parts would pass their values through memory (a third of
// the speed of HICUM). A module flattened from a hierarchy is long runs of code: cut, or not optimised.
void finishKernel(Unit& x, const AmirModule& m, LLVMValueRef fn, bool nodes = false) {
  if (unwieldy(m))
    unoptimised(x, fn);
  else if (!flattened(m))
    x.attr(fn, kWholeFunction, "");
  // No SLP vectoriser (it leaves functions with this attribute alone, in every LLVM). The tangents are vectors already;
  // what it finds besides made no model faster and took up to 40 % of a long one's compile time. In a small one it
  // packs the loads of the unknowns, which the host has just written one by one: each then waits for the store buffer
  // (the ideal VCCS: 5 -> 15 ns). The attribute is gone again before code generation (compileFresh).
  if (nodes || bodySize(m) > kLongModel) x.attr(fn, LLVMAttributeFunctionIndex, "noimplicitfloat");
}
// <m>_eval_nodes_resist of a large module: eval_nodes with buffers for the charges.
LLVMValueRef resistThroughNodes(Unit& x, const NodeTable& t, LLVMValueRef nodes, const std::string& name) {
  LLVMBuilderRef b = x.b;
  std::array<LLVMTypeRef, 10> params{x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};
  LLVMValueRef fn = LLVMAddFunction(x.mod, name.c_str(), LLVMFunctionType(x.i32, params.data(), 10, 0));
  x.exported(fn);
  x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
  LLVMPositionBuilderAtEnd(b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
  LLVMValueRef chg = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, std::max<uint64_t>(t.size(), 1)), "chg");
  LLVMValueRef jq = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, std::max<uint64_t>(t.entries.size(), 1)), "jq");
  std::array<LLVMValueRef, 12> args{LLVMGetParam(fn, 0),
                                    LLVMGetParam(fn, 1),
                                    LLVMGetParam(fn, 2),
                                    LLVMGetParam(fn, 3),
                                    LLVMGetParam(fn, 4),
                                    LLVMGetParam(fn, 5),
                                    chg,
                                    LLVMGetParam(fn, 6),
                                    jq,
                                    LLVMGetParam(fn, 7),
                                    LLVMGetParam(fn, 8),
                                    LLVMGetParam(fn, 9)};
  std::array<LLVMTypeRef, 12> types{x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};
  LLVMBuildRet(b, LLVMBuildCall2(b, LLVMFunctionType(x.i32, types.data(), 12, 0), nodes, args.data(), 12, ""));
  return fn;
}

// <m>_observe(X, P, cache, temperature, abstime, prev, next, env): the observer (splitObservers), with buffers for the
// equations it leaves empty.
LLVMValueRef observeThrough(Unit& x, const NodeTable& t, LLVMValueRef kernel, const std::string& name) {
  LLVMBuilderRef b = x.b;
  std::array<LLVMTypeRef, 8> params{x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr, x.ptr};
  LLVMValueRef fn = LLVMAddFunction(x.mod, name.c_str(), LLVMFunctionType(x.voidTy, params.data(), 8, 0));
  x.exported(fn);
  x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
  LLVMPositionBuilderAtEnd(b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
  LLVMValueRef res = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, std::max<uint64_t>(t.size(), 1)), "res");
  LLVMValueRef jac = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, std::max<uint64_t>(t.entries.size(), 1)), "jac");
  std::array<LLVMValueRef, 10> args{
      LLVMGetParam(fn, 0), LLVMGetParam(fn, 1), LLVMGetParam(fn, 2), LLVMGetParam(fn, 3), LLVMGetParam(fn, 4), res, jac,
      LLVMGetParam(fn, 5), LLVMGetParam(fn, 6), LLVMGetParam(fn, 7)};
  LLVMBuildCall2(b, LLVMGlobalGetValueType(kernel), kernel, args.data(), 10, "");
  LLVMBuildRetVoid(b);
  return fn;
}

// Where the branches of a compact model go with every parameter at its default, 27 C: most of them are decided by the
// card and never change, and what they cost is the layout of the code.
static void defaultCard(const AmirModule& m, SetupPlan& p) {
  const uint32_t n = static_cast<uint32_t>(m.body.insts.size());
  p.likely.assign(n, 0);
  std::vector<double> v(n, 0.0);
  std::vector<uint8_t> known(n, 0);
  for (uint32_t i = 0; i < n; ++i) {
    const ir::Inst& in = m.body.insts[i];
    const AOp op = static_cast<AOp>(in.op);
    auto has = [&](uint32_t k) {
      return k < i && known[k];
    };
    auto set = [&](double x) {
      v[i] = x, known[i] = 1;
    };
    switch (op) {
      case AOp::Const:
        if (in.type != Type::String) set(m.consts[in.a]);
        break;
      case AOp::Param:
        if (in.type != Type::String && in.a < m.paramDefaults.size()) set(m.paramDefaults[in.a]);
        break;
      case AOp::SysQuery:
        if (static_cast<Builtin>(in.a) == Builtin::Temperature)
          set(300.15);
        else if (static_cast<Builtin>(in.a) == Builtin::Vt)
          set(kBoltzmann * 300.15 / kCharge);
        break;
      case AOp::Potential:
        if (p.isWarm(i)) set(0.0);
        break;
      case AOp::Phi:
        if ((p.is[i] || p.isWarm(i)) && p.decides[i] == kNone32 && has(in.a != kNone32 ? in.a : in.b))
          set(v[in.a != kNone32 ? in.a : in.b]);
        else if ((p.is[i] || p.isWarm(i)) && p.decides[i] != kNone32 && has(p.decides[i]))
          if (const uint32_t from = (v[p.decides[i]] != 0.0) == (p.whenTrue[i] != 0) ? in.b : in.a; has(from))
            set(v[from]);
        break;
      case AOp::Select:
        if (has(in.a) && has(v[in.a] != 0.0 ? in.b : in.c)) set(v[v[in.a] != 0.0 ? in.b : in.c]);
        break;
      case AOp::LogAnd:  // one side may be enough
        if ((has(in.a) && v[in.a] == 0.0) || (has(in.b) && v[in.b] == 0.0))
          set(0.0);
        else if (has(in.a) && has(in.b))
          set(1.0);
        break;
      case AOp::LogOr:
        if ((has(in.a) && v[in.a] != 0.0) || (has(in.b) && v[in.b] != 0.0))
          set(1.0);
        else if (has(in.a) && has(in.b))
          set(0.0);
        break;
      case AOp::Neg:
      case AOp::LogNot:
      case AOp::BitNot:
      case AOp::IntToReal:
      case AOp::RealToInt:
        if (has(in.a)) set(evalArith(op, in.type, v[in.a], 0.0));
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
          set(evalArith(op, in.type, v[in.a], v[in.b]));
        break;
      case AOp::Call:
        if (has(in.b) && (in.c == kNone32 || has(in.c)))
          set(evalBuiltin(static_cast<Builtin>(in.a), v[in.b], in.c == kNone32 ? 0.0 : v[in.c]));
        break;
      case AOp::CallN:
        if (const Builtin f = static_cast<Builtin>(in.a); f == Builtin::ParamGiven)
          set(0.0);
        else if (f == Builtin::PortConnected || f == Builtin::Mfactor)
          set(1.0);
        break;
      case AOp::CondBr:
        if (has(in.a)) p.likely[i] = v[in.a] != 0.0 ? 1 : 2;
        break;
      default: break;  // not known
    }
  }
  p.usualValue = std::move(v), p.usualKnown = std::move(known);
}

// Which values of the set-up the kernels read where the default card leads (defaultCard's branches; where the bias
// decides, both ways): they stand together in the cache, so that an evaluation touches fewer of its lines.
static void usualCells(const AmirModule& m, SetupPlan& p) {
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
      const ir::OpInfo& oi = kAmirOps[in.op];
      auto read = [&](ir::Operand kind, uint32_t v) {
        if ((kind == ir::Operand::V || kind == ir::Operand::O) && v < p.usual.size()) p.usual[v] = 1;
      };
      read(oi.a, in.a), read(oi.b, in.b), read(oi.c, in.c);
      if (static_cast<AOp>(in.op) == AOp::CallN || static_cast<AOp>(in.op) == AOp::CallOp)
        for (uint32_t c = in.b; c != kNone32 && c < body.insts.size(); c = body.insts[c].b)
          read(ir::Operand::V, body.insts[c].a);
    }
  }
}

// Per instruction of the set-up: it depends on one of these parameters, or on what else is an instance's own.
static std::vector<uint8_t> dependsOn(const AmirModule& m, const SetupPlan& p, const std::vector<uint8_t>& params) {
  const uint32_t n = static_cast<uint32_t>(m.body.insts.size());
  std::vector<uint8_t> is(n, 0);
  for (uint32_t i = 0; i < n; ++i) {  // operands come first
    if (!p.is[i] && !p.atStart[i] && !p.isWarm(i)) continue;
    if (static_cast<AOp>(m.body.insts[i].op) == AOp::Load) continue;
    const ir::Inst& in = m.body.insts[i];
    const AOp op = static_cast<AOp>(in.op);
    const ir::OpInfo& oi = kAmirOps[in.op];
    auto from = [&](ir::Operand k, uint32_t v) {
      if ((k == ir::Operand::V || k == ir::Operand::O) && v < n) is[i] |= is[v];
    };
    from(oi.a, in.a), from(oi.b, in.b), from(oi.c, in.c);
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

static std::vector<uint32_t> blocksOf(const ir::Body& body) {
  std::vector<uint32_t> of(body.insts.size(), 0);
  for (uint32_t k = 0; k < body.blocks.size(); ++k)
    for (uint32_t i = body.blocks[k].first; i < body.blocks[k].first + body.blocks[k].count; ++i) of[i] = k;
  return of;
}
// Per value: it is read where its definition may not have run, and reads as 0 there (CfgFn::computeSpills).
static std::vector<uint8_t> looseValues(const AmirModule& m, const std::vector<uint32_t>& blockOf,
                                        const ir::Dominators& dom) {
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
    const ir::OpInfo& oi = kAmirOps[in.op];
    auto isValue = [](ir::Operand k) {
      return k == ir::Operand::V || k == ir::Operand::O;
    };
    if (isValue(oi.a)) read(in.a);
    if (isValue(oi.b)) read(in.b);
    if (isValue(oi.c)) read(in.c);
  }
  return loose;
}

// When the entries of the matrix are known, for a sum of flows that no condition guards, each a potential times and over
// what the card decides. `is(v)`: v is known at set-up. Everything else: with the bias.
struct EntryTimes {
  // Per value: the latest time of what its derivatives (its charge's) are made of. Const also where it has none.
  std::vector<BindingTime> slope, capacitance;
  std::map<std::tuple<bool, uint32_t, uint32_t>, BindingTime> of;  // (react, row, column)
  std::vector<BindingTime>
      equation[2];  // [react], per branch flow that is an unknown: of its row (empty: with the bias)
  // `loose`: per value: it is read where it may not have been computed (planSetup).
  template <class Is>
  EntryTimes(const AmirModule& m, const CfgDeps& D, const std::vector<uint8_t>& loose, Is&& is) {
    const ir::Body& body = m.body;
    const uint32_t n = static_cast<uint32_t>(body.insts.size());
    if (D.settles()) return;
    std::vector<uint8_t> warm(n, 0);  // depends on the temperature (or, to be safe, on a choice)
    for (uint32_t i = 0; i < n; ++i) {
      const ir::Inst& in = body.insts[i];
      const uint32_t traits = kAmirTraits[in.op];
      warm[i] = static_cast<AOp>(in.op) == AOp::SysQuery || static_cast<AOp>(in.op) == AOp::Phi ||
                static_cast<AOp>(in.op) == AOp::CallN || (traits & ir::kRefA && in.a < n && warm[in.a]) ||
                (traits & ir::kRefB && in.b < n && warm[in.b]) || (traits & ir::kRefC && in.c < n && warm[in.c]);
    }
    auto card = [&](uint32_t v) {
      if (static_cast<AOp>(body.insts[v].op) == AOp::Const) return BindingTime::Const;
      return !is(v) || body.insts[v].type != Type::Real || !D.dep[v].empty() ? BindingTime::Bias
             : warm[v]                                                       ? BindingTime::Temp
                                                                             : BindingTime::Param;
    };
    slope.assign(n, BindingTime::Const), capacitance.assign(n, BindingTime::Const);
    for (uint32_t i = 0; i < n; ++i) {  // operands come first, but for what goes round a loop: phis
      const ir::Inst& in = body.insts[i];
      const AOp op = static_cast<AOp>(in.op);
      if (!D.dep[i].empty()) {
        const bool left = op != AOp::Mul || D.dep[in.b].empty();
        switch (op) {
          case AOp::Potential: break;
          case AOp::Neg: slope[i] = slope[in.a]; break;
          case AOp::Add:
          case AOp::Sub: slope[i] = std::max(slope[in.a], slope[in.b]); break;
          case AOp::Mul:
          case AOp::Div: slope[i] = std::max(slope[left ? in.a : in.b], card(left ? in.b : in.a)); break;
          default: slope[i] = BindingTime::Bias; break;
        }
        if (in.type != Type::Real || loose[i]) slope[i] = BindingTime::Bias;
      }
      if (D.lin[i]) switch (op) {
          case AOp::Ddt: capacitance[i] = slope[in.a]; break;
          case AOp::Neg: capacitance[i] = capacitance[in.a]; break;
          case AOp::Add:
          case AOp::Sub: capacitance[i] = std::max(capacitance[in.a], capacitance[in.b]); break;
          case AOp::Mul:
            capacitance[i] =
                D.lin[in.a] ? std::max(capacitance[in.a], card(in.b)) : std::max(capacitance[in.b], card(in.a));
            break;
          case AOp::Div: capacitance[i] = std::max(capacitance[in.a], card(in.b)); break;
          default: capacitance[i] = BindingTime::Bias; break;
        }
    }
    std::vector<uint8_t> spoilt(D.nets, 0),
        again(body.blocks.size(), 0);  // rows something else adds to; blocks of a loop
    auto spoil = [&](uint32_t net) {
      if (net < D.nets) spoilt[net] = 1;
    };
    for (uint32_t k = 0; k < D.flows; ++k)
      if (m.flows[k].port || D.isDirect(k))
        spoil(m.flows[k].pos), spoil(m.flows[k].neg);  // (another flow has a column of its own)
    for (const AmirModule::KeyedBranch& k : m.keyed) spoil(k.pos), spoil(k.neg);
    for (uint32_t k = 0; k < body.blocks.size(); ++k)
      for (uint32_t before : body.blocks[k].pred)
        if (before != kNone32 && before >= k) std::fill(again.begin() + k, again.begin() + before + 1, uint8_t(1));
    for (auto& rows : equation) rows.assign(D.flows, BindingTime::Const);
    const ir::Dominators after(body, true);
    bool reversed = false;
    for (uint32_t k = 0; k < body.blocks.size(); ++k) {
      const bool always = after.dominates(k, 0) && !again[k];
      for (uint32_t i = body.blocks[k].first; i < body.blocks[k].first + body.blocks[k].count; ++i) {
        const ir::Inst& in = body.insts[i];
        if (!isContribution(static_cast<AOp>(in.op))) continue;
        const uint32_t flow =
            static_cast<AOp>(in.op) == AOp::ContribKeyed ? m.keyed[in.a].flow : D.flowOf(in.a, in.b, &reversed);
        if (flow != kNone32) {  // V(pos) - V(neg) - what is contributed, unless a flow can be, too
          const bool potential = static_cast<AOp>(in.op) == AOp::ContribPotential && always;
          if (!potential || !D.dep[in.c].empty())
            equation[0][flow] = std::max(equation[0][flow], potential ? slope[in.c] : BindingTime::Bias);
          if (!potential || D.lin[in.c])
            equation[1][flow] = std::max(equation[1][flow], potential ? capacitance[in.c] : BindingTime::Bias);
        }
        if (static_cast<AOp>(in.op) != AOp::ContribFlow || flow != kNone32) continue;
        for (uint32_t row : {in.a, in.b}) {
          if (row >= D.nets) continue;
          for (bool react : {false, true}) {
            if (react && !D.lin[in.c]) continue;
            for (uint32_t u : react ? D.qdep[in.c] : D.dep[in.c]) {
              BindingTime& t = of[{react, row, u}];
              t = std::max(t, spoilt[row] || !always || D.isAux(u) ? BindingTime::Bias
                              : react                              ? capacitance[in.c]
                                                                   : slope[in.c]);
            }
          }
        }
      }
    }
  }
  void tell(NodeTable& t) const {
    t.constResist = t.constReact = true;
    for (NodeEntry& e : t.entries) {
      if (const auto k = of.find({false, e.row, e.col}); e.resist && k != of.end()) e.resistTime = k->second;
      if (const auto k = of.find({true, e.row, e.col}); e.react && k != of.end()) e.reactTime = k->second;
      t.constResist = t.constResist && !(e.resist && e.resistTime == BindingTime::Bias);
      t.constReact = t.constReact && !(e.react && e.reactTime == BindingTime::Bias);
    }
  }
};
// The entries that become numbers of the set-up (SetupPlan::entries); returns the set-up values they are made of.
static std::vector<uint32_t> cardEntries(const AmirModule& m, const CfgDeps& D, SetupPlan& p, const EntryTimes& times) {
  const ir::Body& body = m.body;
  const uint32_t n = static_cast<uint32_t>(body.insts.size());
  std::vector<uint32_t> from;
  for (const auto& [key, time] : times.of)
    if (time == BindingTime::Param || time == BindingTime::Temp)
      p.entries.push_back({std::get<0>(key), std::get<1>(key), std::get<2>(key), 0, 0, kNone32});
  if (p.entries.empty()) return from;
  // Which of them are one number (the four of a resistor are two): each term of a sum as a sign and an expression, the
  // signs moved out of products and sums, which is exact.
  struct Term {
    uint32_t id = 0;  // 0: zero, 1: one, else an expression
    bool minus = false;
    auto operator<=>(const Term&) const = default;
  };
  enum : uint32_t { kProduct, kReciprocal, kQuotient, kSum, kDifference };
  std::map<std::array<uint32_t, 3>, uint32_t> expressions;
  auto expression = [&](uint32_t what, uint32_t a, uint32_t c) {
    return expressions.emplace(std::array{what, a, c}, static_cast<uint32_t>(expressions.size()) + 2).first->second;
  };
  auto scaledBy = [&](uint32_t how, uint32_t value, Term t) {
    return t.id == 0 ? t : Term{expression(how, value, t.id), t.minus};
  };
  auto plus = [&](Term a, Term c) {
    if (c.id == 0) return a;
    return a.id == 0 ? c : Term{expression(a.minus == c.minus ? kSum : kDifference, a.id, c.id), a.minus};
  };
  auto less = [](Term t) {
    return Term{t.id, !t.minus};
  };
  std::map<std::pair<uint32_t, uint32_t>, Term> known;
  std::function<Term(uint32_t, uint32_t)> slope = [&](uint32_t i, uint32_t u) -> Term {
    if (!std::ranges::binary_search(D.dep[i], u)) return {};
    if (const auto k = known.find({i, u}); k != known.end()) return k->second;
    const ir::Inst& in = body.insts[i];
    const bool left = !D.dep[in.a < n ? in.a : i].empty();
    Term t;
    switch (static_cast<AOp>(in.op)) {
      case AOp::Potential: t = in.a == in.b ? Term{} : Term{1, u == in.b}; break;
      case AOp::Neg: t = less(slope(in.a, u)); break;
      case AOp::Add: t = plus(slope(in.a, u), slope(in.b, u)); break;
      case AOp::Sub: t = plus(slope(in.a, u), less(slope(in.b, u))); break;
      case AOp::Mul:
        t = left ? scaledBy(kProduct, in.b, slope(in.a, u)) : scaledBy(kProduct, in.a, slope(in.b, u));
        break;
      default: t = scaledBy(kReciprocal, in.b, slope(in.a, u)); break;  // Div
    }
    return known[{i, u}] = t;
  };
  std::function<Term(uint32_t, uint32_t)> capacitance = [&](uint32_t i, uint32_t u) -> Term {
    if (!D.lin[i] || !std::ranges::binary_search(D.qdep[i], u)) return {};
    const ir::Inst& in = body.insts[i];
    switch (static_cast<AOp>(in.op)) {
      case AOp::Ddt: return slope(in.a, u);
      case AOp::Neg: return less(capacitance(in.a, u));
      case AOp::Add: return plus(capacitance(in.a, u), capacitance(in.b, u));
      case AOp::Sub: return plus(capacitance(in.a, u), less(capacitance(in.b, u)));
      case AOp::Mul:
        return D.lin[in.a] ? scaledBy(kProduct, in.b, capacitance(in.a, u))
                           : scaledBy(kProduct, in.a, capacitance(in.b, u));
      default: return scaledBy(kQuotient, in.b, capacitance(in.a, u));  // Div
    }
  };
  std::map<std::vector<Term>, uint32_t> sums;
  std::vector<std::vector<uint32_t>> into(D.nets);  // per row: the contributions
  bool reversed = false;
  for (uint32_t i = 0; i < n; ++i)
    if (const ir::Inst& in = body.insts[i];
        static_cast<AOp>(in.op) == AOp::ContribFlow && D.flowOf(in.a, in.b, &reversed) == kNone32)
      for (uint32_t row : {in.a, in.b})
        if (row < D.nets && (into[row].empty() || into[row].back() != i)) into[row].push_back(i);
  for (uint32_t k = 0; k < p.entries.size(); ++k) {
    SetupPlan::Entry& e = p.entries[k];
    std::vector<Term> terms;
    for (uint32_t i : into[e.row]) {
      const ir::Inst& in = body.insts[i];
      const Term t = e.react ? capacitance(in.c, e.col) : slope(in.c, e.col);
      if (t.id != 0 && in.a == e.row) terms.push_back(t);
      if (t.id != 0 && in.b == e.row) terms.push_back(less(t));
    }
    std::vector<Term> turned = terms;
    for (Term& t : turned) t = less(t);
    if (const auto other = sums.find(turned); other != sums.end() && !terms.empty()) e.turned = other->second;
    e.same = sums.emplace(std::move(terms), k).first->second;
    if (e.turned != kNone32 && p.entries[e.same].turned == kNone32 && e.same != k)
      e.turned = kNone32;  // (the turned one is the later of the two)
  }
  p.linear.assign(n, 0);
  std::vector<uint32_t> work;
  std::vector<uint8_t> seen(n, 0);
  auto operand = [&](uint32_t v) {
    if (v == kNone32) return;
    if (p.is[v])
      from.push_back(v);
    else
      work.push_back(v);
  };
  auto early = [&](const std::vector<BindingTime>& t, uint32_t v) {
    return t[v] != BindingTime::Bias;
  };
  for (const SetupPlan::Entry& e : p.entries)
    for (uint32_t i : into[e.row])
      if (const uint32_t v = body.insts[i].c;
          (!D.dep[v].empty() && early(times.slope, v)) || (D.lin[v] && early(times.capacitance, v)))
        work.push_back(v);
  while (!work.empty()) {
    const uint32_t i = work.back();
    work.pop_back();
    if (seen[i]) continue;
    seen[i] = 1;
    const ir::Inst& in = body.insts[i];
    if (!D.dep[i].empty() && early(times.slope, i)) p.linear[i] = 1;
    if (static_cast<AOp>(in.op) == AOp::Potential) continue;
    if (p.linear[i] || (D.lin[i] && early(times.capacitance, i)))
      operand(in.a),
          operand(static_cast<AOp>(in.op) == AOp::Neg || static_cast<AOp>(in.op) == AOp::Ddt ? kNone32 : in.b);
  }
  return from;
}

static SetupPlan planSetup(const AmirModule& m, const CfgDeps& deps, bool domainChecks, bool skipSysTasks, bool packed,
                           bool cardCells, const std::vector<uint8_t>& settled = {}, uint32_t warmth = 0) {
  const ir::Body& body = m.body;
  const uint32_t n = static_cast<uint32_t>(body.insts.size()), nb = static_cast<uint32_t>(body.blocks.size());
  SetupPlan p;
  p.settled = settled;
  p.atStart.assign(n, 0);
  p.is.assign(n, 0), p.slot.assign(n, kNone32), p.bit.assign(n, packed), p.decides.assign(n, kNone32),
      p.whenTrue.assign(n, 0), p.needed.assign(n, 0), p.likely.assign(n, 0);
  std::vector<uint32_t> blockOf(n, 0);
  for (uint32_t k = 0; k < nb; ++k)
    for (uint32_t i = body.blocks[k].first; i < body.blocks[k].first + body.blocks[k].count; ++i) blockOf[i] = k;
  const ir::Dominators dom(body, false);
  auto isValue = [](ir::Operand k) {
    return k == ir::Operand::V || k == ir::Operand::O;
  };
  auto operands = [&](const ir::Inst& in, auto&& each) {
    const ir::OpInfo& oi = kAmirOps[in.op];
    if (isValue(oi.a) && in.a < n) each(in.a);
    if (isValue(oi.b) && in.b < n) each(in.b);
    if (isValue(oi.c) && in.c < n) each(in.c);
  };
  const std::vector<uint8_t> loose = looseValues(m, blockOf, dom);  // not one of these
  // The side of the branch at the end of block d that leads to B through its predecessor `from`: 1 true, 0 false, -1 unknown.
  auto side = [&](const ir::Inst& branch, uint32_t d, uint32_t B, uint32_t from) {
    if (from == d) return branch.b == B ? 1 : 0;
    for (uint32_t way : {branch.b, branch.c}) {
      const ir::Block& w = body.blocks[way];
      const bool only = (w.pred[0] == d && w.pred[1] == kNone32) || (w.pred[1] == d && w.pred[0] == kNone32);
      if (way != B && only && dom.dominates(way, from)) return way == branch.b ? 1 : 0;
    }
    return -1;
  };
  std::vector<uint8_t>* warming = nullptr;  // the values that follow from a potential besides
  auto computableAt = [&](uint32_t i, bool atStart) {
    const ir::Inst& in = body.insts[i];
    const uint32_t B = blockOf[i];
    if (loose[i] || in.type == Type::String || !dom.reached(B)) return false;
    // Set-up time, or (atStart) at the initial step, where the event is true and a variable has its initial value.
    auto computable = [&](bool start) {
      auto known = [&](uint32_t v) {
        return v < i && (p.is[v] || (start && p.atStart[v]) || (warming && (*warming)[v]));
      };
      bool ok = false;
      switch (static_cast<AOp>(in.op)) {
        case AOp::Phi: {
          const ir::Block& blk = body.blocks[B];
          const uint32_t p0 = blk.pred[0], p1 = blk.pred[1];
          if (!settled.empty() && settled[i] && in.a < i && (p.is[in.a] || p.atStart[in.a])) {
            ok = true;
            break;
          }
          if (p0 == kNone32 || p1 == kNone32 || p0 == p1) {
            ok = (p0 != kNone32 && known(in.a) && p0 < B && p0 != p1) ||
                 (p0 == kNone32 && p1 != kNone32 && known(in.b) && p1 < B);
            if (ok && p0 == kNone32) ok = in.a == kNone32;
            break;
          }
          const uint32_t d = dom.idom[B];
          if (p0 >= B || p1 >= B || !known(in.a) || !known(in.b) || d >= nb || d == B || body.blocks[d].count == 0)
            break;
          const ir::Inst& branch = body.insts[body.blocks[d].first + body.blocks[d].count - 1];
          if (static_cast<AOp>(branch.op) != AOp::CondBr || branch.b == branch.c || !known(branch.a)) break;
          const int s0 = side(branch, d, B, p0), s1 = side(branch, d, B, p1);
          if (s0 < 0 || s1 < 0 || s0 == s1) break;
          p.decides[i] = branch.a, p.whenTrue[i] = s0 == 0;  // whenTrue: true chooses input b
          ok = true;
          break;
        }
        case AOp::Const:
        case AOp::Param: ok = true; break;
        case AOp::SysQuery:
          ok = static_cast<Builtin>(in.a) == Builtin::Temperature || static_cast<Builtin>(in.a) == Builtin::Vt;
          break;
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
        case AOp::Arg:
          ok = true;
          operands(in, [&](uint32_t v) { ok = ok && known(v); });
          break;
        case AOp::CallN: {
          const Builtin f = static_cast<Builtin>(in.a);
          ok = isPureMath(f) || f == Builtin::ParamGiven || f == Builtin::PortConnected || f == Builtin::Mfactor ||
               f == Builtin::Vt || f == Builtin::Temperature;
          for (uint32_t c = in.b; c != kNone32 && ok; c = body.insts[c].b) ok = known(c);
          break;
        }
        case AOp::CallOp: ok = start && static_cast<Builtin>(in.a) == Builtin::InitialStep && in.b == kNone32; break;
        case AOp::Load: ok = start && plainLoad(m, in); break;
        default: break;
      }
      return ok;
    };
    return computable(atStart);
  };
  for (uint32_t i = 0; i < n; ++i) {  // operands come first, but for what goes round a loop: that is not set-up time
    p.is[i] = computableAt(i, false);
    p.atStart[i] = !p.is[i] && !settled.empty() && computableAt(i, true);
  }
  auto workOf = [&](uint32_t i) {
    return static_cast<AOp>(body.insts[i].op) == AOp::Call || static_cast<AOp>(body.insts[i].op) == AOp::Pow ? 20u : 1u;
  };             // in additions
  if (warmth) {  // the potential against ground from which most follows (SetupPlan::warm)
    std::vector<uint32_t> nets;
    for (const ir::Inst& in : body.insts)
      if (static_cast<AOp>(in.op) == AOp::Potential && (in.a == kNone32) != (in.b == kNone32))
        if (const uint32_t net = in.a == kNone32 ? in.b : in.a; !std::ranges::contains(nets, net)) nets.push_back(net);
    uint32_t most = warmth - 1;
    for (uint32_t net : nets) {
      std::vector<uint8_t> of(n, 0);
      warming = &of;
      uint32_t count = 0;
      for (uint32_t i = 0; i < n; ++i) {
        const ir::Inst& in = body.insts[i];
        if (p.is[i] || p.atStart[i]) continue;
        if (static_cast<AOp>(in.op) == AOp::Potential)
          of[i] = !loose[i] && ((in.a == net && in.b == kNone32) || (in.b == net && in.a == kNone32));
        else if (computableAt(i, false))
          of[i] = 1, count += workOf(i);
      }
      if (count > most) most = count, p.pivot = net, p.warm = std::move(of);
      warming = nullptr;
    }
    if (p.pivot != kNone32) p.warmed.assign(n, 0), p.slope.assign(n, kNone32);
  }
  // What the kernels read of it: everything an instruction that is not set-up time reads, from the effects back.
  auto leaf = [&](uint32_t v) {
    const ir::Inst& in = body.insts[v];
    const AOp op = static_cast<AOp>(in.op);
    return op == AOp::Const || op == AOp::Param ||
           (op == AOp::SysQuery && static_cast<Builtin>(in.a) == Builtin::Temperature);
  };
  // The kernel's reads of the card go to the cache as well: they are few of its row's lines.
  auto cardCell = [&](uint32_t v) {
    return cardCells && static_cast<AOp>(body.insts[v].op) == AOp::Param && body.insts[v].type != Type::String;
  };
  // How many decisions stand between an evaluation's start and a block.
  const ir::Dominators after(body, true);
  std::vector<uint32_t> depth(nb, 0), blockDepth(n, kNone32);
  for (uint32_t k = 1; k < nb; ++k)  // a block comes after its immediate dominator
    if (const uint32_t d = dom.reached(k) ? dom.idom[k] : k; d < k) depth[k] = depth[d] + !after.dominates(k, d);
  std::vector<uint8_t> seen(n, 0);
  std::vector<uint32_t> work, warmed;  // warmed: the warm values with a cell, then all that <m>_warm computes for them
  auto readAt = [&](uint32_t v, uint32_t block, bool tested) {
    if (v >= n) return;
    if (!tested || p.isWarm(v)) p.bit[v] = 0;
    blockDepth[v] = std::min(blockDepth[v], depth[block]);
    if (seen[v]) return;
    seen[v] = 1;
    if (p.isWarm(v) && static_cast<AOp>(body.insts[v].op) != AOp::Potential &&
        static_cast<AOp>(body.insts[v].op) != AOp::Arg) {
      p.slot[v] = 0, warmed.push_back(v);
      if (body.insts[v].type == Type::Real) p.slope[v] = 0;
    } else if (!p.is[v] || static_cast<AOp>(body.insts[v].op) == AOp::Arg)
      work.push_back(v);
    else if (!leaf(v) || cardCell(v))
      p.slot[v] = 0;
  };
  auto read = [&](uint32_t v) {
    readAt(v, v < n ? blockOf[v] : 0, false);
  };
  for (uint32_t i = 0; i < n; ++i) {
    const ir::Inst& in = body.insts[i];
    const AOp op = static_cast<AOp>(in.op);
    if (op == AOp::JacResist || op == AOp::JacReact || (op == AOp::SysTask && skipSysTasks)) continue;
    const bool checked = domainChecks && domainChecked(in);
    if (p.is[i] || p.isWarm(i)) {
      if (checked) work.push_back(i);  // the check reads its operands
    } else if (!CfgFn::skippable(op) || (domainChecks && (in.flags & ir::kPinned)) || checked) {
      read(i);
    }
  }
  while (!work.empty()) {
    const uint32_t i = work.back();
    work.pop_back();
    const ir::Inst& in = body.insts[i];
    const AOp op = static_cast<AOp>(in.op);
    const bool both = op == AOp::LogAnd || op == AOp::LogOr, first = op == AOp::CondBr || op == AOp::Select;
    operands(in, [&](uint32_t v) { readAt(v, blockOf[i], both || (first && v == in.a && v != in.b && v != in.c)); });
  }
  while (!warmed.empty()) {  // what <m>_warm reads of the set-up has a cell as well
    const uint32_t i = warmed.back();
    warmed.pop_back();
    if (p.warmed[i]) continue;
    p.warmed[i] = 1;
    const ir::Inst& in = body.insts[i];
    const AOp op = static_cast<AOp>(in.op);
    auto from = [&](uint32_t v, bool tested) {
      if (p.isWarm(v)) return warmed.push_back(v);
      if (!tested) p.bit[v] = 0;
      if (seen[v]) return;
      seen[v] = 1, blockDepth[v] = std::min(blockDepth[v], nb);
      if (!leaf(v) || cardCell(v)) p.slot[v] = 0;
    };
    operands(in, [&](uint32_t v) {
      from(v, op == AOp::LogAnd || op == AOp::LogOr || (op == AOp::Select && v == in.a && v != in.b && v != in.c));
    });
    if (op == AOp::Phi && p.decides[i] != kNone32) from(p.decides[i], true);
  }
  if (warmth > 1 &&
      p.pivot !=
          kNone32) {  // a cell is a load, and two and a store where the node is not at 0: what it saves is to be more
    constexpr uint64_t kWarmPerCell = 5;
    uint64_t saved = 0, cells = 0;
    for (uint32_t i = 0; i < n; ++i) {
      if (p.warmed[i]) saved += workOf(i);
      if (p.isWarm(i) && p.slot[i] != kNone32) ++cells;
    }
    if (saved < kWarmPerCell * cells)
      return planSetup(m, deps, domainChecks, skipSysTasks, packed, cardCells, settled, 0);
  }
  p.read = seen;
  for (uint32_t i = 0; i < n; ++i) {  // (i is computed if anything reads it)
    const ir::Inst& in = body.insts[i];
    if (static_cast<AOp>(in.op) != AOp::Div || in.type != Type::Real || !seen[i] || p.is[i] || p.atStart[i] ||
        p.isWarm(i) || deps.dep[in.a].empty())
      continue;
    if (!p.is[in.b] || static_cast<AOp>(body.insts[in.b].op) == AOp::Const) continue;
    if (p.reciprocal.empty()) p.reciprocal.assign(n, kNone32);
    p.reciprocal[in.b] = 0;
  }
  constexpr long kFewBits = 16;  // they are two lines at most as numbers, and nothing to pack
  if (std::ranges::count_if(std::views::iota(0u, n), [&](uint32_t i) { return p.slot[i] != kNone32 && p.bit[i]; }) <=
      kFewBits)
    p.bit.assign(n, 0);
  for (uint32_t i = 0; i < n; ++i) {
    if (p.slot[i] == kNone32) p.bit[i] = 0;
    if ((p.slot[i] != kNone32 && !p.isWarm(i)) || p.reciprocalOf(i) != kNone32) work.push_back(i);
  }
  const std::vector<uint32_t> forEntries =
      cardEntries(m, deps, p, EntryTimes(m, deps, loose, [&](uint32_t v) { return p.is[v] && !loose[v]; }));
  if (!work.empty() && p.reciprocal.empty() && p.entries.empty() &&
      std::ranges::all_of(work, [&](uint32_t i) { return static_cast<AOp>(body.insts[i].op) == AOp::Param; })) {
    for (uint32_t i : work) p.slot[i] = kNone32, p.bit[i] = 0;  // nothing but the card: no set-up for that
    return p;
  }
  work.insert(work.end(), forEntries.begin(), forEntries.end());
  p.depth = std::move(blockDepth);
  p.number(nullptr);
  while (!work.empty()) {  // what the set-up computes for them
    const uint32_t i = work.back();
    work.pop_back();
    if (p.needed[i]) continue;
    p.needed[i] = 1;
    const ir::Inst& in = body.insts[i];
    if (!settled.empty() && settled[i] && in.op == ir::kOpPhi) {
      work.push_back(in.a);
      continue;
    }
    operands(in, [&](uint32_t v) { work.push_back(v); });
    if (p.decides[i] != kNone32) work.push_back(p.decides[i]);
    if (static_cast<AOp>(in.op) == AOp::CallN) {
      const Builtin f = static_cast<Builtin>(in.a);
      p.env = p.env || f == Builtin::ParamGiven || f == Builtin::PortConnected || f == Builtin::Mfactor;
    }
  }
  return p;
}

// The parameters the kernels read from the card's row: those of no set-up value and not in the cache themselves.
static std::vector<uint32_t> cardReads(const AmirModule& m, const SetupPlan* plan) {
  std::vector<uint32_t> card;
  for (uint32_t i = 0; i < m.body.insts.size(); ++i) {
    const ir::Inst& in = m.body.insts[i];
    if (static_cast<AOp>(in.op) == AOp::Param && !(plan && (plan->cached(i) || !plan->read[i]))) card.push_back(in.a);
  }
  std::ranges::sort(card);
  card.erase(std::ranges::unique(card).begin(), card.end());
  return card;
}

// Which entries of the table the card decides.
static void tellTimes(const AmirModule& m, const CfgDeps& D, NodeTable& t) {
  CardOnly cardOnly(m);
  EntryTimes(m, D, looseValues(m, blocksOf(m.body), ir::Dominators(m.body, false)), [&](uint32_t v) {
    return cardOnly(v);
  }).tell(t);
}

// The vector kernel of `lane` as the body of `fn`, whose parameters are those of a
// batch: (n, stride, what the lane kernel takes but its environment ...).
static bool intoBatch(Unit& x, LLVMValueRef lane, LLVMValueRef fn, std::vector<LLVMValueRef> arguments,
                      LLVMValueRef total, std::string& why) {
  x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
  x.attr(fn, kWholeFunction, "lanes");  // as the scalar kernel (finishKernel): in parts it moves a third more
  for (unsigned k = 0; k < LLVMCountParams(fn); ++k)
    if (LLVMTypeOf(LLVMGetParam(fn, k)) == x.ptr) x.attr(fn, k + 1, "noalias");  // the arrays of a batch do not overlap
  LaneBatch to{fn, std::move(arguments), LLVMGetParam(fn, 0), total};
  to.arguments.insert(to.arguments.end(), {nullptr, LLVMGetParam(fn, 1)});
  if (vectorizeLaneKernel(x, lane, std::max(1u, x.target.vectorWidth), to, why)) return true;
  LLVMDeleteFunction(fn);
  return false;
}

// The set-up of one instance of a struct of arrays: (P, temperature, cache, env, instance, stride).
static LLVMValueRef emitLaneSetup(Unit& x, const AmirModule& m, const CfgDeps& deps, const NodeTable& table,
                                  const SetupPlan& plan, const std::string& name) {
  CfgFn compute(x, m, deps, &table, Variant::Cache, name, true);
  compute.plan = &plan;
  compute.emitCache();
  return compute.error.empty() ? compute.fn : nullptr;
}

std::optional<ClassKernels> emitClassKernels(Unit& x, const AmirModule& m, const StringInterner& strings,
                                             const std::string& name, bool matrix) {
  const CfgDeps deps(m, true);
  NodeTable table = cfgNodeTable(m, deps, strings);
  CardOnly cardOnly(m);
  const EntryTimes times(m, deps, looseValues(m, blocksOf(m.body), ir::Dominators(m.body, false)),
                         [&](uint32_t v) { return cardOnly(v); });
  for (NodeEntry& e : table.entries)
    if (const uint32_t k = e.row - deps.nets; k < times.equation[0].size())
      e.resistTime = times.equation[0][k], e.reactTime = times.equation[1][k];
  for (uint32_t row = 0; row < deps.nets; ++row) table.resist[row] = 0;
  bool reversed = false;
  for (const ir::Inst& in :
       m.body.insts)  // a contribution that is nothing but a charge has no current; a flow is added by the big module
    if (static_cast<AOp>(in.op) == AOp::ContribFlow && deps.flowOf(in.a, in.b, &reversed) == kNone32 &&
        !(static_cast<AOp>(m.body.insts[in.c].op) == AOp::Ddt && deps.lin[in.c]))
      table.resist[in.a] = 1;
  const SetupPlan plan = planSetup(m, deps, false, x.opt.skipSysTasks, false, false);
  ClassKernels out;
  if (plan.count && !(out.setup = emitLaneSetup(x, m, deps, table, plan, name + "_setup"))) return std::nullopt;
  for (const bool resist : {false, true}) {
    const std::string suffix = resist ? "_resist" : "_nodes";
    CfgFn lane(x, m, deps, &table, resist ? Variant::NodesResist : Variant::Nodes, name + suffix + "_lane", true);
    lane.classKernel = true, lane.matrix = matrix;
    lane.plan = plan.count ? &plan : nullptr;
    lane.textDefaults.resize(m.params.size());
    lane.strings_ = &strings;
    lane.emit();
    if (!lane.error.empty()) return std::nullopt;
    std::vector<LLVMTypeRef> params = batchParams(x, false);
    if (resist)
      params.erase(params.end() - 2,
                   params.end());  // (n, stride, V, P, cache, temperature, abstime, RES, JR, prev, next, env)
    LLVMValueRef fn = LLVMAddFunction(x.mod, (name + suffix).c_str(),
                                      LLVMFunctionType(x.i32, params.data(), static_cast<unsigned>(params.size()), 0));
    LLVMSetLinkage(fn, LLVMInternalLinkage);
    std::vector<LLVMValueRef> arguments;
    for (unsigned k = 2; k + 1 < params.size(); ++k) arguments.push_back(LLVMGetParam(fn, k));
    arguments.push_back(LLVMConstNull(x.ptr));
    std::string why;
    if (!intoBatch(x, lane.fn, fn, std::move(arguments), x.ci64(0), why))
      return std::nullopt;  // (0 in all: its arrays are a tile of the first-level cache's size, nothing to prefetch)
    if (!LLVMGetFirstUse(lane.fn)) LLVMDeleteFunction(lane.fn);
    (resist ? out.resist : out.nodes) = fn;
  }
  out.numCache = plan.count;
  out.rows = table.size();
  out.implicit.resize(deps.implicit);
  for (uint32_t s = 0; s < m.numStates; ++s)
    if (deps.implicitOf[s] != kNone32) out.implicit[deps.implicitOf[s]] = s;
  out.entries = std::move(table.entries);
  out.hasResist = std::move(table.resist), out.hasReact = std::move(table.react);
  return out;
}

std::optional<ClassValues> emitClassValues(Unit& x, const AmirModule& m, const std::string& name) {
  const CfgDeps deps(m, true);
  const SetupPlan plan = planSetup(m, deps, false, x.opt.skipSysTasks, false, false);
  ClassValues out;
  out.count = plan.count;
  for (const ir::Inst& in : m.body.insts) {
    if (static_cast<AOp>(in.op) != AOp::ContribFlow) continue;
    const uint32_t slot = plan.count ? plan.slot[in.c] : kNone32;
    if (const ir::Inst& v = m.body.insts[in.c];
        slot == kNone32 && (static_cast<AOp>(v.op) != AOp::Const || m.consts[v.a] != 1.0 || out.slot.empty()))
      return std::nullopt;
    out.slot.push_back(slot);
  }
  if (!(out.setup = emitLaneSetup(x, m, deps, NodeTable(), plan, name))) return std::nullopt;
  return out;
}

std::expected<CfgNodeKernels, std::string> emitCfgNodeKernels(Unit& x, const AmirModule& given,
                                                              const StringInterner& strings, const std::string& name,
                                                              bool batch, const std::vector<std::string>& textDefaults,
                                                              bool cacheSetup, const std::vector<uint8_t>& ownParams) {
  const bool osdi = x.opt.emit == EmitKind::Osdi;
  const char* everyTime =
      std::getenv("VAMSC_OSDI_EAGER");  // measurement switch: 1: op-vars, noise and all state at every evaluation
  const bool eager = everyTime && everyTime[0] == '1';
  std::unique_ptr<AmirModule> active;
  if (osdi && !batch && !eager && !flattened(given)) active = withoutIdleState(given);
  const AmirModule& m = active ? *active : given;
  CfgDeps deps(m, true);
  const char* flowsOff =
      std::getenv("VAMSC_DIRECT_FLOWS");  // measurement switch: 0: every branch keeps its flow unknown
  if (x.terminals != kNone32 && !(flowsOff && flowsOff[0] == '0')) deps.direct = directBranches(m, deps, x.terminals);
  CfgNodeKernels out;
  out.table = cfgNodeTable(m, deps, strings);
  tellTimes(m, deps, out.table);
  if (osdi && !flattened(m) && out.table.entries.size() <= 128)
    for (uint32_t place = 0; const NodeEntry& e : out.table.entries)
      out.table.reactPlace.push_back(place), place += e.react;
  SetupPlan plan;
  if (const char* off = std::getenv("VAMSC_CFG_CACHE"); off && off[0] == '0') cacheSetup = false;  // measurement switch
  static const bool weights = [] {                                                                 // measurement switch
    const char* off = std::getenv("VAMSC_CARD_WEIGHTS");
    return !(off && off[0] == '0');
  }();
  static const int packs = [] {  // measurement switch: 0: a double per cached value, in the order of the source
    const char* off = std::getenv("VAMSC_PACKED_CACHE");
    return off && off[0] == '0' ? 0 : 1;
  }();
  const char* warms = std::getenv(
      "VAMSC_WARM");  // measurement switch: 0: no values of a potential in the cache; 1: also in small models, however few
  const uint32_t warmth = !osdi || batch || x.target.gpu || packs == 0 || (warms && warms[0] == '0') ? 0
                          : warms && warms[0] == '1'                                                 ? 1
                                                                                                     : 100;
  auto planFor = [&](const std::vector<uint8_t>& settled) {
    return planSetup(
        m, deps, !osdi && cfgNeedsEnv(m, x.opt.skipSysTasks), x.opt.skipSysTasks, packs != 0 && x.opt.gpu.empty(),
        packs != 0 && x.opt.gpu.empty() && !x.opt.freezeParams && bodySize(m) > kLongModel, settled, warmth);
  };
  // An OSDI library evaluates what only observers read when they do (runtime/vams_osdi.c): op-vars, noise.
  const bool lazy = osdi && !batch && !eager && !flattened(m) && !deps.settles();
  if (cacheSetup && !flattened(m)) {
    std::vector<uint8_t> settled;
    if (lazy) settled = settledPhis(m, x.opt.osdiVersion < 5);  // (a 0.5 host can raise the event later again)
    if (std::ranges::find(settled, 1) == settled.end()) settled.clear();
    plan = planFor(settled);
    if (plan.count == 0 && !settled.empty()) plan = planFor({});
  }
  std::unique_ptr<ObserverSplit> split;
  if (lazy) {
    std::vector<uint8_t> noisy(m.body.insts.size(), 0), setupTime = plan.is;
    if (plan.count == 0) setupTime.assign(noisy.size(), 0);
    for (uint32_t i = 0; i < noisy.size(); ++i)
      if (const ir::Inst& in = m.body.insts[i]; isContribution(static_cast<AOp>(in.op)))
        noisy[i] = std::ranges::any_of(
            deps.dep[in.c], [&](uint32_t u) { return deps.isAux(u) && deps.auxCol(u).kind == CfgDeps::Aux::Noise; });
    const char* tellsOff = std::getenv("VAMSC_TOLD_LATER");  // measurement switch: 0: every iterate makes its text
    const std::vector<uint8_t> none(m.body.insts.size(), 0),
        first = storedFirst(m),
        later = x.opt.skipSysTasks || (tellsOff && tellsOff[0] == '0') ? none : tasksToldLater(m);
    auto s = splitObservers(m, setupTime, noisy, first, later);
    if (!s && std::ranges::contains(later, 1))
      s = splitObservers(m, setupTime, noisy, first, none);  // a text needs what an evaluation does once only
    if (s) split = std::make_unique<ObserverSplit>(std::move(*s));
    if (!split && !plan.settled.empty()) plan = planFor({});
  }
  plan.likely.assign(m.body.insts.size(), 0);
  const char* patterns = std::getenv(
      "VAMSC_CARD_PATTERN");  // measurement switch: 0: every entry at every evaluation; 1: also in small models
  const bool everyPattern = patterns && patterns[0] == '1';
  if (plan.count != 0 && weights &&
      (bodySize(m) > kLongModel || everyPattern || (osdi && !batch && out.table.entries.size() > 8))) {
    defaultCard(m, plan);
    if (osdi && !batch) usualCells(m, plan);
    plan.wantsNarrow = osdi && !batch && split && packs != 0 && !x.target.gpu && !(patterns && patterns[0] == '0');
  }
  if (osdi && !batch && plan.count >= kSplitCache && std::ranges::contains(ownParams, 1)) {
    const std::vector<uint8_t> own = dependsOn(m, plan, ownParams);
    uint32_t cells[2] = {0, 0};
    for (uint32_t i = 0; i < own.size(); ++i)
      if (plan.cached(i) && !plan.bit[i]) ++cells[own[i]];
    const bool apart = cells[0] >= kSplitCache / 2 && cells[1] != 0;
    plan.number(split ? &split->reads : nullptr, apart ? &own : nullptr);
    if (std::getenv("VAMSC_OBSERVER_STATS"))
      std::fprintf(stderr, "vamsc set-up %s: %u numbers of the card, %u of the instance's own parameters\n",
                   name.c_str(), cells[0], cells[1]);
  } else if (split && plan.count != 0) {
    plan.number(&split->reads);
  }
  std::unique_ptr<CardPattern> pattern;
  if (osdi && !batch && plan.wantsNarrow) {
    pattern = std::make_unique<CardPattern>(m, deps, plan);
    if (pattern->split(out.table, everyPattern ? 1 : 8)) {  // 8: a line of the instance's values
      out.table.narrowBit = plan.narrow;
      if (!out.table.reactPlace.empty()) {
        out.table.reactPlace.clear();
        for (uint32_t place = 0; const NodeEntry& e : out.table.entries)
          out.table.reactPlace.push_back(place), place += e.react;
      }
    } else {
      pattern.reset();
    }
    if (std::getenv("VAMSC_OBSERVER_STATS"))
      std::fprintf(stderr,
                   "vamsc matrix %s: %u of %zu entries in the first group; %zu operations decide about the others\n",
                   name.c_str(), out.table.split() ? out.table.dense : 0, out.table.entries.size(),
                   pattern ? pattern->ops.size() : 0);
  }
  const SetupPlan* planned = plan.count ? &plan : nullptr;
  out.table.cache = plan.count;
  out.table.readsRow = !cardReads(m, planned).empty();
  out.table.cardCache = plan.card;
  for (uint32_t i = 0; split && i < plan.slot.size(); ++i)
    if (plan.cached(i) && split->reads[i] && (plan.usual.empty() || plan.usual[i])) {
      const uint32_t cell = plan.isBit(i) ? plan.slot[i] / 64 : plan.slot[i];
      if (cell < plan.card)
        out.table.earlyCard = std::max(out.table.earlyCard, cell + 1);
      else
        out.table.early = std::max(out.table.early, cell - plan.card + (plan.card ? 2 : 1));
    }
  for (const SetupPlan::Entry& e : plan.entries) {
    if (e.cell < plan.card)
      out.table.earlyCard = std::max(out.table.earlyCard, e.cell + 1);
    else
      out.table.early = std::max(out.table.early, e.cell - plan.card + (plan.card ? 2 : 1));
  }
  LLVMValueRef warm = nullptr;
  if (planned && std::ranges::contains(plan.warmed, 1)) {
    CfgFn compute(x, m, deps, &out.table, Variant::Warm, name + "_warm");
    compute.plan = planned;
    compute.emitWarm();
    if (!compute.error.empty()) return std::unexpected(compute.error);
    x.attr(compute.fn, kWholeFunction, "");
    x.attr(compute.fn, LLVMAttributeFunctionIndex, "noinline");
    x.attr(compute.fn, LLVMAttributeFunctionIndex, "noimplicitfloat");  // no SLP vectoriser (finishKernel)
    warm = compute.fn;
    x.parts.insert(warm);  // a call of it ties no module to another (the observer's is not optimised)
    if (std::getenv("VAMSC_OBSERVER_STATS"))
      std::fprintf(stderr, "vamsc warm %s: %td values of V(%s), %td of them in the cache\n", name.c_str(),
                   std::ranges::count(plan.warmed, 1), std::string(strings.str(m.nets[plan.pivot])).c_str(),
                   std::ranges::count_if(std::views::iota(0u, static_cast<uint32_t>(plan.slot.size())),
                                         [&](uint32_t i) { return plan.isWarm(i) && plan.cached(i); }));
  }
  if (planned) {
    CfgFn compute(x, m, deps, &out.table, Variant::Cache, name + "_setup_env");
    compute.warmth = warm;
    compute.plan = planned;
    compute.pattern = pattern.get();
    compute.emitCache();
    if (!compute.error.empty()) return std::unexpected(compute.error);
    x.attr(compute.fn, kSetupFunction, "");
    if (bodySize(m) > kLongModel)
      x.attr(compute.fn, LLVMAttributeFunctionIndex, "noimplicitfloat");  // no SLP vectoriser (finishKernel)
    // <m>_setup(P, temperature, cache): the same without an environment
    std::array<LLVMTypeRef, 3> types{x.ptr, x.f64, x.ptr};
    out.setup = LLVMAddFunction(x.mod, (name + "_setup").c_str(), LLVMFunctionType(x.voidTy, types.data(), 3, 0));
    x.exported(out.setup);
    x.attr(out.setup, LLVMAttributeFunctionIndex, "nounwind");
    LLVMPositionBuilderAtEnd(x.b, LLVMAppendBasicBlockInContext(x.c, out.setup, "entry"));
    std::array<LLVMValueRef, 4> args{LLVMGetParam(out.setup, 0), LLVMGetParam(out.setup, 1), LLVMGetParam(out.setup, 2),
                                     LLVMConstNull(x.ptr)};
    LLVMBuildCall2(x.b, LLVMGlobalGetValueType(compute.fn), compute.fn, args.data(), 4, "");
    LLVMBuildRetVoid(x.b);
    if (plan.env) out.setupEnv = compute.fn;
  }
  const AmirModule& body = split ? split->lean : m;
  out.table.tells = split && split->tells;
  if (const CfgEnvUse use = cfgEnvUse(body, x.opt.skipSysTasks); out.table.tells)
    out.table.quiet = !use.ctx && !use.numbers;
  std::unique_ptr<CfgDeps> leanDeps;
  if (split) leanDeps = std::make_unique<CfgDeps>(deps, *split, body, false);
  const CfgDeps& bodyDeps = split ? *leanDeps : deps;
  auto lean = [&](CfgFn& fn) {
    if (split) fn.part = CfgFn::Part::Lean, fn.carried = split->carried;
  };
  CfgFn nodes(x, body, bodyDeps, &out.table, Variant::Nodes, name + "_eval_nodes");
  lean(nodes);
  nodes.plan = planned, nodes.warmth = warm;
  nodes.textDefaults = textDefaults;
  nodes.strings_ = &strings;
  nodes.emit();
  if (!nodes.error.empty()) return std::unexpected(nodes.error);
  out.nodes = nodes.fn;
  if (flattened(m) || (x.opt.optLevel < 3 && bodySize(m) > kLongModel)) {
    finishKernel(x, m, nodes.fn, true);
    out.resist = resistThroughNodes(x, out.table, nodes.fn, name + "_eval_nodes_resist");
  } else {
    CfgFn resist(x, body, bodyDeps, &out.table, Variant::NodesResist, name + "_eval_nodes_resist");
    lean(resist);
    resist.plan = planned, resist.warmth = warm;
    resist.textDefaults = textDefaults;
    resist.strings_ = &strings;
    resist.emit();
    if (!resist.error.empty()) return std::unexpected(resist.error);
    out.resist = resist.fn;
    finishKernel(x, m, nodes.fn, true);
    finishKernel(x, m, resist.fn, true);
  }
  if (split) {
    const CfgDeps seen(deps, *split, split->observer, !split->derivatives);
    CfgFn observer(x, split->observer, seen, &out.table, Variant::NodesResist, name + "_observer");
    observer.part = CfgFn::Part::Observer, observer.carried = split->carried;
    observer.plan = planned, observer.warmth = warm;
    observer.textDefaults = textDefaults;
    observer.strings_ = &strings;
    observer.emit();
    if (!observer.error.empty()) return std::unexpected(observer.error);
    finishKernel(x, m, observer.fn);
    if (bodySize(m) > kLongModel) x.attr(observer.fn, kColdFunction, "");  // for the few points something looks at
    out.observe = observeThrough(x, out.table, observer.fn, name + "_observe");
    out.table.state = split->carried, out.table.observed = split->whole.memoryCells();
    out.whole = std::make_unique<AmirModule>(std::move(split->whole));
    if (std::getenv(
            "VAMSC_OBSERVER_STATS")) {  // measurement: what an instance still carries from one evaluation to the next
      std::fprintf(stderr, "vamsc observers %s: %u of %u cells carried:", name.c_str(), split->carried,
                   out.table.observed);
      for (const AmirModule::MemoryVar& v : out.whole->memory)
        if (v.first < split->carried) std::fprintf(stderr, " %s", std::string(strings.str(v.name)).c_str());
      std::fprintf(stderr, "\n");
    }
  } else if (active) {
    out.whole = std::move(active);
  }
  if (batch && std::getenv("VAMSC_BATCH_STATS")) {  // measurement: which batch each module gets
    bool lanes = cfgLanes(m, deps, out.table, x.opt.skipSysTasks), loops = false;
    for (uint32_t k = 0; k < m.body.blocks.size(); ++k) {
      const ir::Block& blk = m.body.blocks[k];
      if (blk.count == 0) continue;
      const ir::Inst& last = m.body.insts[blk.first + blk.count - 1];
      loops = loops || (static_cast<AOp>(last.op) == AOp::Br && last.a <= k) ||
              (static_cast<AOp>(last.op) == AOp::CondBr && (last.b <= k || last.c <= k));
    }
    std::fprintf(stderr, "vamsc batch %s: %s%s%s%s\n", name.c_str(),
                 lanes                                    ? "lane kernel"
                 : cfgGroups(m, deps, x.opt.skipSysTasks) ? "lane kernel in groups"
                                                          : "instance loop",
                 loops ? ", loops" : "", deps.probes.empty() ? "" : ", flow probes",
                 cfgNeedsEnv(m, x.opt.skipSysTasks) ? ", run-time library" : "");
  }
  const bool plain = batch && cfgLanes(m, deps, out.table, x.opt.skipSysTasks),
             group = batch && !plain && cfgGroups(m, deps, x.opt.skipSysTasks);
  if (plain || group) {
    CfgFn lane(x, m, deps, &out.table, Variant::Nodes, name + "_eval_nodes_lane", true, nullptr,
               group ? CfgFn::Device::Batch : CfgFn::Device::None);
    lane.plan = planned;
    lane.textDefaults = textDefaults;
    lane.strings_ = &strings;
    lane.emit();
    if (!lane.error.empty()) return std::unexpected(lane.error);
    // The lane kernel is vectorised as a whole (wfv.cpp), the graph under masks: loops, the passes
    // of a flow probe and calls of the run-time library too, at any size, and no scalar copy for
    // the last instances. What it does not know runs one instance after the other.
    std::string why;
    std::vector<LLVMTypeRef> params = batchParams(x, group);
    LLVMValueRef fn = LLVMAddFunction(x.mod, (name + (group ? "_eval_nodes_group" : "_eval_nodes_batch")).c_str(),
                                      LLVMFunctionType(x.i32, params.data(), static_cast<unsigned>(params.size()), 0));
    if (group)
      LLVMSetLinkage(fn, LLVMInternalLinkage);
    else
      x.exported(fn);
    if (intoBatch(x, lane.fn, fn, laneArguments(x, fn, params.size(), group), LLVMGetParam(fn, group ? 14 : 0), why))
      out.batch = fn;  // (vams_group_fn: the instances of the whole batch)
    if (!LLVMGetFirstUse(lane.fn)) LLVMDeleteFunction(lane.fn);
    if (std::getenv("VAMSC_BATCH_STATS"))
      std::fprintf(stderr, "vamsc batch %s: %s\n", name.c_str(),
                   out.batch ? "the lane kernel vectorised under masks" : ("not vectorised: " + why).c_str());
    if (out.batch) {
      if (group) out.batch = emitGroupBatch(x, m, deps, out.table, out.batch, nodes, name + "_eval_nodes_batch");
      out.table.oneByOne = false;
    }
  }
  if (batch && !out.batch)
    out.batch = emitLaneLoop(x, out.table, static_cast<uint32_t>(m.params.size()), cardReads(m, planned), nodes.fn,
                             name + "_eval_nodes_batch", plan.count);
  return out;
}

// $simparam("name", number): the simulator's table answers it, with the default where that has no such name.
static bool numberWithDefault(const AmirModule& m, const ir::Inst& in) {
  const std::vector<uint32_t> cells = argCellsOf(m, in);
  if (cells.size() < 2 || constantText(m, cells[0]).value_or("iteration") == "iteration") return false;
  const ir::Inst& second = m.body.insts[cells[1]];
  return second.a != kNone32 && second.type != Type::Long && second.type != Type::String &&
         !(second.c != kNone32 && (second.c & argclass::kNull));
}
CfgEnvUse cfgEnvUse(const AmirModule& m, bool skipSysTasks) {
  CfgEnvUse use;
  for (const ir::Inst& in : m.body.insts) {
    const AOp op = static_cast<AOp>(in.op);
    if (op == AOp::SysTask && !skipSysTasks && !(in.flags & ir::kToldLater)) use.ctx = true;
    if (op != AOp::CallOp && op != AOp::CallN) continue;
    const Builtin b = static_cast<Builtin>(in.a);
    if (b == Builtin::Ddx || b == Builtin::Limit) continue;
    if (op == AOp::CallOp) {
      if (info(b).cls == BuiltinClass::Impure) use.ctx = true;
      if (runtimeOp(b).fn || b == Builtin::TableModel) use.ops = true;
      if (b == Builtin::TableModel) use.ctx = true;
      use.step = true;
    } else {
      if (b == Builtin::Simparam && numberWithDefault(m, in))
        use.numbers = true;
      else if (b == Builtin::Simparam || b == Builtin::SimparamStr)
        use.ctx = true;
      if (b == Builtin::Analysis || b == Builtin::AnalogInitial || b == Builtin::AcStim || b == Builtin::KnownBits)
        use.step = true;
    }
  }
  if (use.ctx || use.ops) use.step = true;
  return use;
}

std::vector<std::string> cfgSimparams(const AmirModule& m) {
  std::vector<std::string> names;
  for (const ir::Inst& in : m.body.insts) {
    if ((static_cast<AOp>(in.op) != AOp::CallN && static_cast<AOp>(in.op) != AOp::CallOp) ||
        static_cast<Builtin>(in.a) != Builtin::Simparam)
      continue;
    const std::vector<uint32_t> cells = argCellsOf(m, in);
    std::string name = cells.empty() ? std::string() : constantText(m, cells[0]).value_or("");
    if (name != "iteration" && !std::ranges::contains(names, name)) names.push_back(std::move(name));
  }
  return names;
}

// What a GPU's kernel cannot do of the run-time library's work: the construct as a diagnostic
// names it, or nothing. `needsEnv` is set for what reads vams_lane_env.
std::string cfgDeviceGap(const AmirModule& m, const ir::Inst& in, bool& needsEnv) {
  auto constantNames = [&](size_t count) {
    const std::vector<uint32_t> cells = argCellsOf(m, in);
    for (size_t k = 0; k < cells.size() && k < count; ++k)
      if (!constantText(m, cells[k])) return false;
    return true;
  };
  const AOp op = static_cast<AOp>(in.op);
  if (op == AOp::SysTask) {
    const SysTask t = static_cast<SysTask>(in.a);
    const SysTaskKind kind = info(t).kind;
    return kind == SysTaskKind::FileDisplay || kind == SysTaskKind::FileControl
               ? "`" + std::string(info(t).spelling) + "`"
               : std::string();
  }
  const Builtin bi = static_cast<Builtin>(in.a);
  const std::string name = "`" + std::string(info(bi).spelling) + "`";
  if (op == AOp::CallN && !callNNeedsEnv(bi)) return {};
  switch (bi) {
    case Builtin::Ddx: return {};
    case Builtin::WhiteNoise:  // a column of the node form each: written to arrays, if the caller has any
    case Builtin::FlickerNoise:
    case Builtin::AcStim: return {};
    case Builtin::Analysis:
    case Builtin::InitialStep:
    case Builtin::FinalStep:
      needsEnv = true;
      return constantNames(~size_t(0)) ? "" : name + " with a name that is not constant";
    case Builtin::Simparam: needsEnv = true; return constantNames(1) ? "" : name + " with a name that is not constant";
    case Builtin::Limit:
    case Builtin::Mfactor:
    case Builtin::ParamGiven:
    case Builtin::PortConnected:
    case Builtin::AnalogInitial: needsEnv = true; return {};
    default: return name;
  }
}

// What a GPU's kernels take from a set-up cache: that of the library's kernels (vams_model.num_cache), where it needs no
// environment. Not in a long model: hundreds of numbers for every instance.
static SetupPlan gpuPlan(const AmirModule& m, const CfgDeps& deps, const CodegenOptions& options) {
  if (bodySize(m) > kLongModel || flattened(m)) return {};
  SetupPlan plan = planSetup(m, deps, cfgNeedsEnv(m, options.skipSysTasks), options.skipSysTasks, false, false);
  return plan.env ? SetupPlan() : plan;
}
bool gpuHasSetup(const AmirModule& m, const CodegenOptions& options) {
  return gpuPlan(m, CfgDeps(m, true), options).count != 0;
}

std::expected<GpuLaneKernels, std::string> emitGpuLaneKernels(Unit& x, const AmirModule& m,
                                                              const StringInterner& strings, const std::string& name) {
  const CfgDeps deps(m, true);
  const NodeTable table = cfgNodeTable(m, deps, strings);
  const SetupPlan plan = gpuPlan(m, deps, x.opt);
  GpuLaneKernels out;
  if (plan.count && !(out.setup = emitLaneSetup(x, m, deps, table, plan, name + "_setup_lane")))
    return std::unexpected("the set-up of a GPU's kernels");
  for (const bool resist : {false, true}) {
    CfgFn lane(x, m, deps, &table, resist ? Variant::NodesResist : Variant::Nodes,
               name + (resist ? "_eval_nodes_resist_lane" : "_eval_nodes_lane"), true, nullptr, CfgFn::Device::Gpu);
    lane.plan = plan.count ? &plan : nullptr;
    lane.textDefaults.resize(m.params.size());
    lane.strings_ = &strings;
    lane.emit();
    if (!lane.error.empty()) return std::unexpected(lane.error);
    (resist ? out.resist : out.nodes) = lane.fn;
  }
  return out;
}

std::expected<LLVMValueRef, std::string> emitCfgPointKernel(Unit& x, const AmirModule& m, const std::string& name,
                                                            const std::vector<std::string>& textDefaults,
                                                            const StringInterner& strings) {
  CfgDeps deps(m, false);
  CfgFn point(x, m, deps, nullptr, Variant::Point, name + "_eval_point");
  point.textDefaults = textDefaults;
  point.strings_ = &strings;
  point.emit();
  if (!point.error.empty()) return std::unexpected(point.error);
  finishKernel(x, m, point.fn);
  return point.fn;
}

NoisePlan cfgNoisePlan(const AmirModule& m, const StringInterner& strings) {
  NoisePlan plan;
  static_cast<NoiseStructure&>(plan) = noiseStructure(m, strings);
  plan.sourceOf.assign(m.body.insts.size(), kNone32);
  for (uint32_t k = 0; k < plan.sources.size(); ++k) {
    const ir::Inst& call = m.body.insts[plan.sources[k]];
    plan.sourceOf[plan.sources[k]] = k;
    Builtin b = static_cast<Builtin>(call.a);
    NoisePlan::Site site;
    site.kind = b == Builtin::WhiteNoise     ? VAMS_NOISE_SITE_WHITE
                : b == Builtin::FlickerNoise ? VAMS_NOISE_SITE_FLICKER
                : b == Builtin::NoiseTable   ? VAMS_NOISE_SITE_TABLE
                                             : VAMS_NOISE_SITE_TABLE_LOG;
    site.firstCell = plan.cells;
    for (uint32_t cell : argCellsOf(m, call)) site.isString.push_back(m.body.insts[cell].type == Type::String ? 1 : 0);
    plan.cells += static_cast<uint32_t>(site.isString.size());
    plan.sites.push_back(std::move(site));
  }
  return plan;
}

std::expected<LLVMValueRef, std::string> emitCfgNoiseKernel(Unit& x, const AmirModule& m, const std::string& name,
                                                            const std::vector<std::string>& textDefaults,
                                                            const StringInterner& strings, const NoisePlan& plan,
                                                            uint32_t carried) {
  CfgDeps deps(m, false, false, true);
  CfgFn fn(x, m, deps, nullptr, Variant::Point, name + "_eval_noise", false, &plan);
  fn.carried = carried;
  fn.textDefaults = textDefaults;
  fn.strings_ = &strings;
  fn.emit();
  if (!fn.error.empty()) return std::unexpected(fn.error);
  // Run a few times per operating point, never in an iteration: compile time matters more.
  finishKernel(x, m, fn.fn);
  if (bodySize(m) > kLongModel && !unwieldy(m)) x.attr(fn.fn, kColdFunction, "");
  return fn.fn;
}

std::expected<LLVMValueRef, std::string> emitCfgSmallSignalKernel(Unit& x, const AmirModule& m, const std::string& name,
                                                                  const std::vector<std::string>& textDefaults,
                                                                  const StringInterner& strings) {
  CfgDeps deps(m, false, true);
  CfgFn ss(x, m, deps, nullptr, Variant::SmallSignal, name + "_eval_small_signal");
  ss.textDefaults = textDefaults;
  ss.strings_ = &strings;
  ss.emit();
  if (!ss.error.empty()) return std::unexpected(ss.error);
  finishKernel(x, m, ss.fn);
  return ss.fn;
}

std::expected<LLVMValueRef, std::string> emitCfgSetupKernel(Unit& x, const AmirModule& setup, const std::string& name) {
  if (std::string gap = cfgKernelGap(setup, true); !gap.empty())
    return std::unexpected("parameter set-up code with " + gap);
  for (const ir::Inst& in : setup.body.insts) {  // the card only: no run-time library but the given flags
    AOp op = static_cast<AOp>(in.op);
    Builtin bi = static_cast<Builtin>(in.a);
    if (op == AOp::SysTask || op == AOp::CallOp || op == AOp::Load || op == AOp::Store || op == AOp::Ddt ||
        op == AOp::FlowUnknown || op == AOp::FlowProbe || op == AOp::Potential ||
        (op == AOp::CallN && callNNeedsEnv(bi) && bi != Builtin::ParamGiven && bi != Builtin::PortConnected))
      return std::unexpected("parameter set-up code that needs `" + std::string(kAmirOps[in.op].mnemonic) + "`");
  }
  CfgDeps deps(setup, false);
  CfgFn fn(x, setup, deps, nullptr, Variant::Setup, name + "_param_setup");
  fn.emit();
  if (!fn.error.empty()) return std::unexpected(fn.error);
  finishKernel(x, setup, fn.fn);
  return fn.fn;
}

uint32_t stringCells(const AmirModule& m) {
  return stringCellsOf(m);
}
uint32_t cfgPointState(const AmirModule& m) {
  return m.memoryCells() + (m.numStates != 0 ? m.numStates + 1 : 0) + stringCellsOf(m);
}

std::string describeCfgBatch(const AmirModule& m, const StringInterner& strings, bool skipSysTasks) {
  CfgDeps deps(m, true);
  NodeTable t = cfgNodeTable(m, deps, strings);
  return cfgLanes(m, deps, t, skipSysTasks) || cfgGroups(m, deps, skipSysTasks)
             ? "  batch: one instance per SIMD lane\n"
             : "  batch: one instance after the other (eval_nodes_batch loops over the instances)\n";
}

NodeTable cfgNodeTableOf(const AmirModule& m, const StringInterner& strings) {
  const CfgDeps deps(m, true);
  NodeTable t = cfgNodeTable(m, deps, strings);
  tellTimes(m, deps, t);
  return t;
}

std::string describeCfgNodeForm(const AmirModule& m, const StringInterner& strings) {
  return describeNodeTable(cfgNodeTableOf(m, strings));
}

}  // namespace be
}  // namespace vams
