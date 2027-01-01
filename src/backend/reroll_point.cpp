// eval_point and eval_small_signal of a circuit of repeated components (reroll.h). Each is eval_nodes_resist of a module
// that has currents only, with a dense matrix:
// - In the point form a ddt() is the difference against the last accepted point, an ordinary computation on variables in
//   memory. In small signal it is j omega times its operand: 0, with slopes along nets that stand for the imaginary parts
//   of the unknowns' columns (AOp::Turn).
// - The operands that have a domain are checked, and each check leaves a mark.
// - An ac_stim() is a number that is known before the evaluation: a variable too.
#include <algorithm>
#include <array>
#include <limits>

#include "../../runtime/vams_device.h"
#include "../../runtime/vams_model.h"
#include "../ir/amir_rebuild.h"
#include "../ir/domain.h"
#include "kernel/deps.h"
#include "reroll.h"
#include "reroll_writer.h"

namespace vams::be {
namespace {

// An argument of an ac_stim(): of the card, or a number (NaN: not given).
struct StimArg {
  uint32_t param = kNone32;
  double value = std::numeric_limits<double>::quiet_NaN();
};
struct Stimulus {
  std::string analysis;
  StimArg magnitude, phase;
};

// The module with the variables it takes. Cells: those of the module; per state of a ddt() its operand at the last accepted
// point (small signal: nothing); whether there is a difference to take, 1 or 0; dt, in small signal omega (0: the static
// part only); per ac_stim() its value, in small signal also the parts of its phasor; per check whether it failed.
// Nets, in small signal: those of the module; the imaginary column of each unknown; the stimulus, real and imaginary.
class PointModule {
 public:
  PointModule(const AmirModule& module, bool ofSmallSignal)
      : small(ofSmallSignal),
        nets(static_cast<uint32_t>(module.nets.size())),
        unknowns(static_cast<uint32_t>(module.nets.size() + module.flows.size())),
        m(module),
        variables(static_cast<uint32_t>(module.memory.size())),
        cells(module.memoryCells()) {}

  std::optional<AmirModule> make() {
    if (!findStimuli() || (small && ddtOfDdt())) return std::nullopt;
    AmirModule out = m;
    out.setup.clear();
    if (small) out.nets.resize(nets + unknowns + 2, m.name);
    for (uint32_t s = 0; s < m.numStates && !small; ++s) addVariable(out);
    stepping = addVariable(out), dt = addVariable(out);
    firstStimulus = static_cast<uint32_t>(out.memory.size());
    for (size_t k = 0; k < stimuli.size() * numbersOfStimulus(); ++k) addVariable(out);
    firstCheck = static_cast<uint32_t>(out.memory.size());
    for (const ir::Inst& in : m.body.insts)
      if (const uint32_t fn = checkOf(in); fn != kNone32) {
        checks.push_back(static_cast<uint8_t>(fn));
        addVariable(out);
      }
    uint32_t check = firstCheck;
    auto after = [&](AmirBuilder& b, const AmirModule& old, uint32_t i, uint32_t, const uint32_t* now) {
      const ir::Inst& in = old.body.insts[i];
      const uint32_t fn = checkOf(in);
      if (fn == kNone32) return;
      const bool call = static_cast<AOp>(in.op) == AOp::Call;
      const uint32_t first = call ? in.b : in.a, second = call ? in.c : in.b;
      b.effect(AOp::Store, check++, kNone32, fails(b, fn, now[first], second == kNone32 ? b.zero() : now[second]));
    };
    const std::optional<CfgDeps> columns = small ? std::optional<CfgDeps>(std::in_place, m, false) : std::nullopt;
    uint32_t stimulus = 0;
    auto replace = [&](AmirBuilder& b, const AmirModule& old, uint32_t i, uint32_t a, uint32_t, uint32_t) -> uint32_t {
      const ir::Inst& in = old.body.insts[i];
      if (isStimulus(in)) return phasor(b, stimulus++);
      if (static_cast<AOp>(in.op) != AOp::Ddt) return kNone32;
      return small ? turned(b, a, columns->dep[in.a]) : difference(b, a, variables + in.b);
    };
    rebuildAmir(out, after, replace, FpModel::Exact, m.body.insts.size() * 3 / 2);
    out.numStates = 0;
    return out;
  }

  const bool small;
  const uint32_t nets, unknowns;  // of the module
  uint32_t numbersOfStimulus() const { return small ? 3 : 1; }
  // Where the matrix has column (or row) c of the module made: the real parts of the unknowns and of the stimulus, then the
  // imaginary ones.
  uint32_t column(uint32_t c) const {
    if (!small || c < nets) return c;
    const uint32_t width = unknowns + 1;
    if (c >= nets + unknowns + 2) return c - (unknowns + 2);  // a flow
    return c < nets + unknowns ? width + (c - nets) : c == nets + unknowns ? unknowns : width + unknowns;
  }
  uint32_t columns() const { return small ? 2 * (unknowns + 1) : unknowns; }

  uint32_t firstCheck = 0, firstStimulus = 0, stepping = 0, dt = 0;  // variables
  std::vector<Stimulus> stimuli;                                     // in the order of the body
  uint32_t cellOf(uint32_t variable) const { return variable - variables + m.memoryCells(); }
  std::vector<uint8_t> checks;  // VAMS_DOMAIN_*, in the order of the body

 private:
  uint32_t addVariable(AmirModule& out) {
    out.memory.push_back(AmirModule::MemoryVar{m.name, Type::Real, cells++, 1, {}});
    return static_cast<uint32_t>(out.memory.size()) - 1;
  }
  // VAMS_DOMAIN_* of an instruction whose operands are checked (domainChecked), or kNone32.
  static uint32_t checkOf(const ir::Inst& in) {
    uint32_t fn = kNone32;
    if (in.type == Type::Long || !domainChecked(in)) return kNone32;
    switch (static_cast<AOp>(in.op)) {
      case AOp::Mod: return VAMS_DOMAIN_MOD;
      case AOp::Pow: return VAMS_DOMAIN_POW;
      case AOp::Call: return domainFn(static_cast<Builtin>(in.a), fn) ? fn : kNone32;
      default: return kNone32;  // (a call of another kind: no circuit with one is re-rolled)
    }
  }
  static bool isStimulus(const ir::Inst& in) {
    return static_cast<AOp>(in.op) == AOp::CallN && static_cast<Builtin>(in.a) == Builtin::AcStim;
  }
  // False: an argument that only an evaluation knows, or a source for each of many components.
  bool findStimuli() {
    constexpr size_t kMostStimuli = 64;
    const std::vector<ir::Inst>& insts = m.body.insts;
    auto numberOf = [&](uint32_t v, StimArg& to) {
      const ir::Inst& in = insts[v];
      if (in.type == Type::String || in.type == Type::Long) return false;
      if (static_cast<AOp>(in.op) == AOp::Const) to.value = m.consts[in.a];
      if (static_cast<AOp>(in.op) == AOp::Param) to.param = in.a;
      return static_cast<AOp>(in.op) == AOp::Const || static_cast<AOp>(in.op) == AOp::Param;
    };
    for (const ir::Inst& in : insts) {
      if (!isStimulus(in)) continue;
      Stimulus s;
      uint32_t k = 0;
      for (uint32_t cell = in.b; cell != kNone32; cell = insts[cell].b, ++k) {
        const uint32_t v = insts[cell].a;
        if (v == kNone32) continue;
        if (k == 0) {
          const ir::Inst& name = insts[v];
          if (static_cast<AOp>(name.op) != AOp::Const) return false;
          if (name.type == Type::String) s.analysis = m.strings[static_cast<size_t>(m.consts[name.a])];
        } else if (k > 2 || !numberOf(v, k == 1 ? s.magnitude : s.phase)) {
          return false;
        }
      }
      stimuli.push_back(std::move(s));
    }
    return stimuli.size() <= kMostStimuli;
  }
  // Whether the operand of a ddt() depends on a ddt(): then a slope has a real part from two imaginary ones.
  bool ddtOfDdt() const {
    std::vector<uint8_t> of(m.body.insts.size(), 0);
    for (uint32_t i = 0; i < m.body.insts.size(); ++i) {
      const ir::Inst& in = m.body.insts[i];
      eachOperand(in, [&](uint32_t v) { of[i] |= of[v] | static_cast<uint8_t>(v > i); });  // (a loop: who knows)
      if (static_cast<AOp>(in.op) != AOp::Ddt) continue;
      if (of[i]) return true;
      of[i] = 1;
    }
    return false;
  }
  uint32_t phasor(AmirBuilder& b, uint32_t k) const {
    auto number = [&](uint32_t which) {
      return b.value(AOp::Load, Type::Real, firstStimulus + k * numbersOfStimulus() + which);
    };
    uint32_t sum = number(0);
    for (uint32_t part = 0; small && part < 2; ++part) {
      const uint32_t source = b.value(AOp::Potential, Type::Real, nets + unknowns + part);
      sum = b.value(AOp::Add, Type::Real, sum, b.value(AOp::Mul, Type::Real, number(1 + part), source));
    }
    return sum;
  }
  // j omega q: no value, and omega times the slope along each unknown in its imaginary column.
  uint32_t turned(AmirBuilder& b, uint32_t q, const Set& along) const {
    uint32_t sum = b.zero();
    for (const uint32_t u : along) {
      const uint32_t slope = b.value(AOp::Turn, Type::Real, q, u < nets ? u : u + unknowns + 2, nets + u);
      const uint32_t part = b.value(AOp::Mul, Type::Real, b.value(AOp::Load, Type::Real, dt), slope);
      sum = sum == b.zero() ? part : b.value(AOp::Add, Type::Real, sum, part);
    }
    return sum;
  }
  // Backward Euler, as KernelEmitter::ddt has it.
  uint32_t difference(AmirBuilder& b, uint32_t q, uint32_t variable) const {
    auto real = [&](AOp op, uint32_t x, uint32_t y = kNone32, uint32_t z = kNone32) {
      return b.value(op, Type::Real, x, y, z);
    };
    const uint32_t was = real(AOp::Load, variable);
    b.effect(AOp::Store, variable, kNone32, q);
    const uint32_t slope = real(AOp::Div, real(AOp::Sub, q, was), real(AOp::Load, dt));
    return real(AOp::Select, real(AOp::Load, stepping), slope, b.zero());
  }
  // What vams_sys_domain_error (src/sim/sys_tasks.cpp) says of fn(x, y): 1 or 0. No comparison with a NaN is true.
  static uint32_t fails(AmirBuilder& b, uint32_t fn, uint32_t x, uint32_t y) {
    auto test = [&](AOp op, uint32_t p, uint32_t q) {
      return b.value(op, Type::Integer, p, q);
    };
    auto outside = [&](uint32_t v, AOp op, double limit) {
      return test(op, v, b.constant(limit));
    };
    auto call = [&](Builtin f, uint32_t v) {
      return b.value(AOp::Call, Type::Real, static_cast<uint32_t>(f), v, kNone32);
    };
    switch (fn) {
      case VAMS_DOMAIN_SQRT: return outside(x, AOp::CmpLt, 0.0);
      case VAMS_DOMAIN_LN:
      case VAMS_DOMAIN_LOG: return outside(x, AOp::CmpLe, 0.0);
      case VAMS_DOMAIN_LN1P: return outside(x, AOp::CmpLe, -1.0);
      case VAMS_DOMAIN_ASIN:
      case VAMS_DOMAIN_ACOS: return outside(call(Builtin::Abs, x), AOp::CmpGt, 1.0);
      case VAMS_DOMAIN_ACOSH: return outside(x, AOp::CmpLt, 1.0);
      case VAMS_DOMAIN_ATANH: return outside(call(Builtin::Abs, x), AOp::CmpGe, 1.0);
      case VAMS_DOMAIN_MOD: return test(AOp::LogAnd, outside(y, AOp::CmpEq, 0.0), test(AOp::CmpEq, x, x));
      case VAMS_DOMAIN_UNKNOWN: return test(AOp::LogOr, outside(y, AOp::CmpLt, 0.0), outside(y, AOp::CmpGt, 0.0));
      default: {  // pow: a negative base with a fraction, or 0 with a negative exponent
        const uint32_t whole = call(Builtin::Floor, y);
        const uint32_t fraction = test(AOp::LogOr, test(AOp::CmpLt, y, whole), test(AOp::CmpGt, y, whole));
        return test(AOp::LogOr, test(AOp::LogAnd, outside(x, AOp::CmpLt, 0.0), fraction),
                    test(AOp::LogAnd, outside(x, AOp::CmpEq, 0.0), outside(y, AOp::CmpLt, 0.0)));
      }
    }
  }

  const AmirModule& m;
  const uint32_t variables;  // of the module
  uint32_t cells;
};

// <m>_eval_point(x, P, cache, temperature, abstime, dt, flags, prev, next, residual, jacobian, env) around the kernel of
// the PointModule; <m>_eval_small_signal, which has omega and the mode for dt and flags.
class PointWrapper {
 public:
  PointWrapper(Unit& unit, const AmirModule& module, const PointModule& made, const RollTarget& to, LLVMValueRef inner,
               uint32_t itsCacheFrom)
      : x(unit), b(unit.b), m(module), point(made), target(to), kernel(inner), cacheFrom(itsCacheFrom) {}

  LLVMValueRef emit(const std::string& name) {
    std::vector<LLVMTypeRef> params{x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.f64, x.i32, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};
    LLVMValueRef fn = LLVMAddFunction(x.mod, name.c_str(),
                                      LLVMFunctionType(x.i32, params.data(), static_cast<unsigned>(params.size()), 0));
    x.exported(fn);
    x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
    LLVMPositionBuilderAtEnd(b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
    w.fn = fn;
    auto param = [&](unsigned k) {
      return LLVMGetParam(fn, k);
    };
    LLVMValueRef V = param(0), prev = param(7), next = param(8), residual = param(9), jacobian = param(10),
                 env = param(11);
    before = cells(point.cellOf(point.firstCheck), "before");
    LLVMValueRef after = cells(target.state, "after"), rows = residual;
    enter(prev, param(5), param(6));
    if (!point.stimuli.empty()) stimulate(param(1), env);
    if (point.small) V = widened(V), rows = cells(target.size(), "rows");
    clear(param(6), jacobian);
    LLVMValueRef args[] = {V,      param(1), cell(param(2), cacheFrom), param(3), param(4), rows, jacobian,
                           before, after,    LLVMConstNull(x.ptr)};
    LLVMBuildCall2(b, LLVMGlobalGetValueType(kernel), kernel, args, 10, "");
    if (point.small) {
      copy(residual, rows, point.nets);
      copy(cell(residual, point.nets), cell(rows, target.nets), target.flows);
    }
    const uint32_t states = m.memoryCells() + (point.small ? 0 : m.numStates);
    copy(next, after, states);
    if (m.numStates && !point.small) store(LLVMConstReal(x.f64, 1.0), next, states);  // a point was accepted
    if (!point.checks.empty()) {
      LLVMValueRef told[] = {env, x.ci32(static_cast<uint32_t>(point.checks.size())),
                             x.table(point.checks, ".checks", 1), cell(after, point.cellOf(point.firstCheck))};
      runtime("vams_dev_failed_checks", x.voidTy, told);
    }
    for (LLVMValueRef p : fromHeap) runtime("free", x.voidTy, std::array{p});
    LLVMBuildRet(b, x.ci32(0));
    return fn;
  }
  // <m>_point_cells (KernelEmitter::finishPointCells): vams_testbench.jacobian_cells; <m>_small_cells: small_signal_cells.
  void listCells(const std::string& name) {
    if (target.size() < kPointCells) return;
    std::vector<uint32_t> places = target.place;
    std::ranges::sort(places);
    places.erase(std::unique(places.begin(), places.end()), places.end());
    std::vector<LLVMValueRef> list{x.ci32(static_cast<uint32_t>(places.size()))};
    for (uint32_t cell : places) list.push_back(x.ci32(cell));
    LLVMValueRef table = LLVMAddGlobal(x.mod, LLVMArrayType2(x.i32, list.size()),
                                       (name + (point.small ? "_small_cells" : "_point_cells")).c_str());
    LLVMSetInitializer(table, LLVMConstArray2(x.i32, list.data(), list.size()));
    LLVMSetGlobalConstant(table, 1);
    LLVMSetVisibility(table, LLVMHiddenVisibility);
  }

 private:
  LLVMValueRef cell(LLVMValueRef base, uint64_t k) const { return w.at(x.f64, base, x.ci64(k)); }
  void store(LLVMValueRef v, LLVMValueRef base, uint64_t k) const { w.store(v, cell(base, k), 8); }
  LLVMValueRef load(LLVMValueRef base, uint64_t k) const { return w.load(x.f64, cell(base, k), 8); }
  void copy(LLVMValueRef to, LLVMValueRef from, uint64_t n) const {
    if (n) LLVMBuildMemCpy(b, to, 8, from, 8, x.ci64(8 * n));
  }
  LLVMValueRef runtime(const char* name, LLVMTypeRef result, std::span<const LLVMValueRef> args) {
    std::vector<LLVMTypeRef> types;
    for (LLVMValueRef a : args) types.push_back(LLVMTypeOf(a));
    LLVMTypeRef type = LLVMFunctionType(result, types.data(), static_cast<unsigned>(types.size()), 0);
    LLVMValueRef f = LLVMGetNamedFunction(x.mod, name);
    if (!f) f = LLVMAddFunction(x.mod, name, type);
    return LLVMBuildCall2(b, type, f, const_cast<LLVMValueRef*>(args.data()), static_cast<unsigned>(args.size()), "");
  }
  // Room for `n` numbers, on the stack if they are few.
  LLVMValueRef cells(uint32_t n, const char* label) {
    constexpr uint32_t kOnStack = 1u << 15;
    if (n <= kOnStack) return LLVMBuildAlloca(b, LLVMArrayType2(x.f64, n), label);
    fromHeap.push_back(runtime("malloc", x.ptr, std::array{x.ci64(8ull * n)}));
    return fromHeap.back();
  }
  // What the evaluation finds in its variables: the accepted point's cells, the step or omega.
  void enter(LLVMValueRef prev, LLVMValueRef dt, LLVMValueRef mode) {
    const uint32_t states = m.memoryCells() + (point.small ? 0 : m.numStates);
    copy(before, prev, states);
    LLVMValueRef zero = LLVMConstReal(x.f64, 0.0), on = nullptr;
    if (point.small) {
      on = LLVMBuildICmp(b, LLVMIntEQ, LLVMBuildAnd(b, mode, x.ci32(3), ""), x.ci32(1), "");
      dt = LLVMBuildSelect(b, on, dt, zero, "");
    } else {
      on = LLVMBuildFCmp(b, LLVMRealOGT, dt, zero, "");
      if (m.numStates) on = LLVMBuildAnd(b, on, LLVMBuildFCmp(b, LLVMRealUNE, load(prev, states), zero, ""), "");
    }
    store(LLVMBuildUIToFP(b, on, x.f64, ""), before, point.cellOf(point.stepping));
    store(dt, before, point.cellOf(point.dt));
  }
  void stimulate(LLVMValueRef P, LLVMValueRef env) {
    LLVMValueRef step = LLVMBuildLoad2(b, x.ptr, w.at(x.i8, env, x.ci64(offsetof(vams_env, step))), "");
    LLVMValueRef given = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, 2), "stimulus");
    uint32_t at = point.cellOf(point.firstStimulus);
    for (const Stimulus& s : point.stimuli) {
      for (uint32_t k = 0; k < 2; ++k) {
        const StimArg& a = k == 0 ? s.magnitude : s.phase;
        store(a.param == kNone32 ? LLVMConstReal(x.f64, a.value) : load(P, a.param), given, k);
      }
      LLVMValueRef text = LLVMBuildGlobalStringPtr(b, s.analysis.c_str(), ".analysis"),
                   length = x.ci64(s.analysis.size());
      store(runtime("vams_op_ac_stim", x.f64, std::array{step, text, length, given, x.ci32(2)}), before, at);
      if (point.small)  // (it writes 0 and 0 where there is none)
        runtime("vams_op_ac_phasor", x.i32,
                std::array{step, text, length, given, x.ci32(2), cell(before, at + 1), cell(before, at + 2)});
      at += point.numbersOfStimulus();
    }
  }
  // The unknowns as the module made has them: its further nets are at 0.
  LLVMValueRef widened(LLVMValueRef V) {
    LLVMValueRef wide = cells(target.size(), "unknowns");
    copy(wide, V, point.nets);
    LLVMBuildMemSet(b, cell(wide, point.nets), LLVMConstNull(x.i8), x.ci64(8ull * (target.nets - point.nets)), 8);
    copy(cell(wide, target.nets), cell(V, point.nets), target.flows);
    return wide;
  }
  // (VAMS_POINT_JACOBIAN_KEPT, VAMS_SMALL_JACOBIAN_KEPT: every element that an evaluation can write is written)
  void clear(LLVMValueRef flags, LLVMValueRef jacobian) {
    LLVMValueRef size = x.ci64(8ull * point.unknowns * point.columns());
    LLVMBasicBlockRef whole = w.block("clear"), go = w.block("evaluate");
    LLVMValueRef kept =
        LLVMBuildAnd(b, flags, x.ci32(point.small ? VAMS_SMALL_JACOBIAN_KEPT : VAMS_POINT_JACOBIAN_KEPT), "");
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntNE, kept, x.ci32(0), ""), go, whole);
    LLVMPositionBuilderAtEnd(b, whole);
    LLVMBuildMemSet(b, jacobian, LLVMConstNull(x.i8), size, 8);
    LLVMBuildBr(b, go);
    LLVMPositionBuilderAtEnd(b, go);
  }

  Unit& x;
  LLVMBuilderRef b;
  const AmirModule& m;
  const PointModule& point;
  const RollTarget& target;
  LLVMValueRef kernel, before = nullptr;
  const uint32_t cacheFrom;
  Writer w{x, b, nullptr, 1};
  std::vector<LLVMValueRef> fromHeap;
};

}  // namespace

std::optional<RolledPoint> rollPoint(Unit& x, const AmirModule& m, const StringInterner& strings,
                                     const std::string& name, bool smallSignal, uint32_t cacheFrom) {
  constexpr uint32_t kMostUnknowns = 1u << 14;  // of a dense matrix whose elements have numbers of 30 bits
  if (m.nets.size() + m.flows.size() >= kMostUnknowns || m.body.insts.empty()) return std::nullopt;
  PointModule point(m, smallSignal);
  const std::optional<AmirModule> made = point.make();
  if (!made) return std::nullopt;
  const std::optional<RollReady> ready = readyToRoll(x, *made, point.firstCheck);
  if (!ready) return std::nullopt;
  const NodeTable table = cfgNodeTableOf(*made, strings);
  if (table.implicit) return std::nullopt;
  RollTarget target{table.entries, table.nets, table.flows, table.implicit, made->memoryCells()};
  for (const NodeEntry& e : table.entries)
    target.place.push_back(point.column(e.row) * point.columns() + point.column(e.col));
  const std::string kernel = name + (smallSignal ? "_eval_small_signal" : "_eval_point");
  const auto kernels = emitRolledResist(x, ready->input(*made), target, ready->plan, strings, kernel);
  if (!kernels) return std::nullopt;
  RolledPoint out;
  out.setup = kernels->setup;
  out.numCache = kernels->numCache;
  PointWrapper wrapper(x, m, point, target, kernels->resist, cacheFrom);
  out.eval = wrapper.emit(kernel);
  wrapper.listCells(name);
  return out;
}

void setUpAfter(Unit& x, RolledPoint& first, const RolledPoint& second, const std::string& name) {
  if (first.setup) {
    LLVMTypeRef type = LLVMGlobalGetValueType(first.setup);
    LLVMValueRef both = LLVMAddFunction(x.mod, (name + "_point_setup").c_str(), type);
    LLVMSetLinkage(both, LLVMInternalLinkage);
    LLVMPositionBuilderAtEnd(x.b, LLVMAppendBasicBlockInContext(x.c, both, "entry"));
    LLVMValueRef args[] = {LLVMGetParam(both, 0), LLVMGetParam(both, 1), LLVMGetParam(both, 2)};
    LLVMBuildCall2(x.b, type, first.setup, args, 3, "");
    LLVMValueRef behind = x.ci64(first.numCache);
    args[2] = LLVMBuildGEP2(x.b, x.f64, args[2], &behind, 1, "");
    LLVMBuildCall2(x.b, type, second.setup, args, 3, "");
    LLVMBuildRetVoid(x.b);
    first.setup = both;
  } else {
    first.setup = second.setup;
  }
  first.numCache += second.numCache;
}

}  // namespace vams::be
