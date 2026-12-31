// Lowering: HIR -> AMIR. Structured statements become a control-flow graph in SSA form;
// unary and binary operations are translated through the table in defs/hir_ops.def.
//
// `?:`, `&&` and `||` evaluate only the operand that is selected (the LRM requires
// short-circuit evaluation of exactly these three), so they are lowered to control
// flow like an `if`, not to a `select` or a strict `and` / `or`. An operand that is a
// constant, a parameter or a variable has nothing to evaluate, so with such operands
// the plain instruction is the same thing and is used instead.
#include "lowering.h"

#include <algorithm>
#include <ranges>
#include <cmath>
#include <cstdlib>

#include "vams/base/int_semantics.h"

namespace vams {

// Ends an arm that began when the log had `mark` entries: appends what the arm
// assigned to `joins` (sorted by variable, one entry each) and undoes it.
void Lowering::leaveArm(size_t mark) {
  size_t first = joins.size();
  for (size_t k = mark; k < trail.size(); ++k) joins.push_back(Saved{trail[k].var, vars[trail[k].var]});
  for (size_t k = trail.size(); k-- > mark;) vars[trail[k].var] = trail[k].value;
  trail.resize(mark);
  if (joins.size() - first < 2) return;
  Saved* begin = joins.begin() + first;
  std::sort(begin, joins.end(), [](const Saved& x, const Saved& y) { return x.var < y.var; });
  joins.resize(static_cast<size_t>(
      std::unique(begin, joins.end(), [](const Saved& x, const Saved& y) { return x.var == y.var; }) - joins.begin()));
}

// An operand whose evaluation executes nothing.
// Does the expression call an analog operator or event function? Such a call keeps
// state from step to step, so it is evaluated at every step even where the expression
// around it would skip it (a short-circuited operand, LRM 4.2.3 with 4.5.15).
bool Lowering::callsAnalogOperator(HExprId e) const {
  if (!e.valid()) return false;
  switch (h.op(e)) {
    case HOp::Call: {
      BuiltinClass cls = info(static_cast<Builtin>(h.a(e))).cls;
      if (cls == BuiltinClass::AnalogOp || cls == BuiltinClass::Event) return true;
      [[fallthrough]];
    }
    case HOp::UserCall: {
      uint32_t x = h.b(e);
      for (uint32_t i = 0; i < h.extra[x]; ++i)
        if (callsAnalogOperator(HExprId(h.extra[x + 1 + i]))) return true;
      return false;
    }
    case HOp::Select:
      return callsAnalogOperator(HExprId(h.a(e))) || callsAnalogOperator(HExprId(h.extra[h.b(e)])) ||
             callsAnalogOperator(HExprId(h.extra[h.b(e) + 1]));
    case HOp::VarIndex: return callsAnalogOperator(HExprId(h.b(e)));
    default:
      if (info(h.op(e)).shape == HShape::Unary) return callsAnalogOperator(HExprId(h.a(e)));
      if (info(h.op(e)).shape == HShape::Binary)
        return callsAnalogOperator(HExprId(h.a(e))) || callsAnalogOperator(HExprId(h.b(e)));
      return false;
  }
}

uint32_t Lowering::unimplemented(NodeId node, const char* what) {
  diags.report(DiagId::Unimplemented, tokenSpan(ast, node))
      .arg(what)
      .label("the analog lowering cannot translate this yet")
      .note("see README.md, \"Where to change what\"");
  return b.zero();
}

// Of the ddt() calls from `first` on: those that are terms of the contributed value `e` are no unknowns.
void Lowering::contributedDdts(HExprId e, uint32_t first) {
  const HOp op = h.op(e);
  if (op == HOp::Call)
    for (uint32_t k = first; k < ddts.size(); ++k) ddts[k].site.unknown &= ddts[k].call != e;
  if (op == HOp::Add || op == HOp::Sub || op == HOp::Neg) contributedDdts(HExprId(h.a(e)), first);
  if (op == HOp::Add || op == HOp::Sub) contributedDdts(HExprId(h.b(e)), first);
}

// A call that assigns some of its arguments ($sscanf, $random(seed), ...): the call itself, then one `$scan$item`
// per variable it fills: item k of what the call read, assigned only if the call produced that many items.
uint32_t Lowering::impureCall(HExprId e, uint32_t origin) {
  const Builtin bi = static_cast<Builtin>(h.a(e));
  const uint32_t x = h.b(e), n = h.extra[x];
  // A $table_model site keeps its captured data: one state slot per site, even when
  // the site is in an analog function inlined at several calls (LRM 9.21.1).
  const uint32_t slot = bi == Builtin::TableModel ? tableSlot(e) : out.numStates++;
  const uint32_t count = b.value(AOp::CallOp, h.type(e), static_cast<uint32_t>(bi), callArgs(e), slot, origin);
  auto item = [&](uint32_t k, Type type) {
    const uint32_t which = b.value(AOp::Arg, Type::Integer, k, kNone32, argclass::kInteger, origin);
    return b.value(AOp::CallOp, type, static_cast<uint32_t>(Builtin::ScanItem), which, out.numStates++, origin);
  };
  auto elementIndex = [&](HExprId a) {
    return h.op(a) == HOp::VarIndex ? cellIndex(h.a(a), expr(HExprId(h.b(a))), origin) : kNone32;
  };
  if (n > 0 && builtinArgKind(bi, 0) == ArgKind::Seed) {  // the seed variable takes the advanced seed (item 0)
    const HExprId seed(h.extra[x + 1]);
    if (!seed.valid() || (h.op(seed) != HOp::VarRef && h.op(seed) != HOp::VarIndex)) return count;
    const uint32_t advanced = item(b.constant(0.0, Type::Integer), Type::Integer);
    writeVar(h.a(seed), elementIndex(seed), advanced, origin);
    return count;
  }
  uint32_t filled = 0;
  for (uint32_t i = 0; i < n; ++i) {
    const HExprId a(h.extra[x + 1 + i]);
    if (!a.valid() || !isOutput(builtinArgKind(bi, i))) continue;
    const uint32_t which = b.constant(static_cast<double>(filled++), Type::Integer);
    const uint32_t value = item(which, h.type(a));
    const uint32_t index = elementIndex(a);
    const uint32_t has = b.value(AOp::CmpGt, Type::Integer, count, which, kNone32, origin);
    const uint32_t old = readVar(h.a(a), index, origin);
    writeVar(h.a(a), index, b.value(AOp::Select, h.type(a), has, value, old, origin), origin);
  }
  return count;
}

uint32_t Lowering::callExpr(HExprId e, uint32_t origin) {
  const Type type = h.type(e);
  Builtin bi = static_cast<Builtin>(h.a(e));
  uint32_t x = h.b(e), n = h.extra[x];
  // EXTEND(builtin): how a new class of built-in is lowered.
  switch (info(bi).cls) {
    case BuiltinClass::Math: {
      uint32_t a0 = expr(HExprId(h.extra[x + 1]));
      uint32_t a1 = n > 1 ? expr(HExprId(h.extra[x + 2])) : kNone32;
      return b.value(AOp::Call, type, static_cast<uint32_t>(bi), a0, a1, origin);
    }
    case BuiltinClass::AnalogOp:
      // ddt(x [, abstol]): the tolerance is advice to the simulator, not part of the value.
      // (what a runner that controls its steps reads: AmirModule::ddts)
      if (bi == Builtin::Ddt) {
        ConstValue abstol;
        if (const HExprId t = n > 1 ? HExprId(h.extra[x + 2]) : HExprId(); t.valid())
          abstol = h.op(t) == HOp::Const                                  ? pool.value(InternId(h.a(t)))
                   : h.op(t) == HOp::ParamRef && h.a(t) < h.params.size() ? h.params[h.a(t)].value
                                                                          : ConstValue();
        const uint32_t state = out.numStates++;
        ddts.push_back(Ddt{{state, origin, abstol.isNumeric() ? abstol.asReal() : NAN, true}, e});
        return b.value(AOp::Ddt, Type::Real, expr(HExprId(h.extra[x + 1])), state, kNone32, origin);
      }
      if (bi == Builtin::Ddx) return ddx(e);
      [[fallthrough]];
    case BuiltinClass::Event: {
      uint32_t list = callArgs(e);
      return b.value(AOp::CallOp, type, static_cast<uint32_t>(bi), list, out.numStates++, origin);
    }
    case BuiltinClass::Impure: return impureCall(e, origin);
    case BuiltinClass::SysFunc:
      if (n == 0 && (bi == Builtin::Temperature || bi == Builtin::Vt || bi == Builtin::Abstime))
        return b.value(AOp::SysQuery, Type::Real, static_cast<uint32_t>(bi), kNone32, kNone32, origin);
      // $vt(T), as vams_sys_vt: no call, so that a class of repeated instances can hold it.
      if (bi == Builtin::Vt && h.type(HExprId(h.extra[x + 1])) == Type::Real) {
        constexpr double kBoltzmann = 1.380649e-23, kElementaryCharge = 1.602176634e-19;
        const uint32_t q = b.constant(kElementaryCharge, Type::Real), t = expr(HExprId(h.extra[x + 1]));
        const uint32_t kT = b.value(AOp::Mul, Type::Real, b.constant(kBoltzmann, Type::Real), t, kNone32, origin);
        return b.value(AOp::Div, Type::Real, kT, q, kNone32, origin);
      }
      [[fallthrough]];
    case BuiltinClass::MathN:
    case BuiltinClass::Noise: return b.value(AOp::CallN, type, static_cast<uint32_t>(bi), callArgs(e), kNone32, origin);
  }
  return b.zero();
}

// `i == 0 ? p0 : i == 1 ? p1 : ... : 0`, an element of a parameter array (Analyzer::paramElement): the index once, and no
// control flow. Else kNone32.
uint32_t Lowering::elementOfList(HExprId e) {
  std::vector<std::pair<uint32_t, HExprId>> elements;  // (the number, the element)
  uint32_t index = kNone32;
  HExprId at = e;
  auto leaf = [&](HExprId x) {
    return nothingToEvaluate(x) || h.op(x) == HOp::IntImm;
  };
  for (; h.op(at) == HOp::Select; at = HExprId(h.extra[h.b(at) + 1])) {
    const HExprId c(h.a(at)), element(h.extra[h.b(at)]);
    if (h.op(c) != HOp::CmpEq || h.op(HExprId(h.b(c))) != HOp::IntImm || !leaf(element)) return kNone32;
    if (index != kNone32 && h.a(c) != index) return kNone32;
    index = h.a(c);
    elements.emplace_back(h.b(c), element);
  }
  if (elements.size() < 2 || !leaf(at)) return kNone32;
  const uint32_t origin = h.nodeOf(e).v, i = expr(HExprId(index));
  uint32_t v = expr(at);
  for (const auto& [number, element] : std::views::reverse(elements))
    v = b.value(AOp::Select, h.type(e), b.value(AOp::CmpEq, Type::Integer, i, expr(HExprId(number)), kNone32, origin),
                expr(element), v, origin);
  return v;
}

uint32_t Lowering::expr(HExprId e) {
  HOp op = h.op(e);
  Type type = h.type(e);
  uint32_t origin = h.nodeOf(e).v;
  if (type == Type::Long || op == HOp::Cvt || op == HOp::Call)
    if (const uint32_t v = ofWide(e); v != kNone32) return v;
  switch (op) {
    case HOp::Error: return b.zero();
    case HOp::Const: {
      ConstValue v = pool.value(InternId(h.a(e)));
      // a literal keeps its \0 bytes until it is stored
      if (v.type == Type::String) return b.stringConstant(strings.str(v.s));
      if (!v.isNumeric()) return b.zero();
      if (v.type == Type::Long) return b.constant(longSlot(v.i), Type::Long);
      return b.constant(v.asReal(), v.type);
    }
    case HOp::LongNorm: {  // the low w bits, extended by the signedness
      uint32_t x = expr(HExprId(h.a(e))), w = h.b(e) & 0xffff;
      if (w >= 64 || w == 0) return x;
      if (h.b(e) & 0x10000) {
        uint32_t k = b.constant(longSlot(64 - w), Type::Long);
        return b.value(AOp::AShr, Type::Long, b.value(AOp::Shl, Type::Long, x, k, kNone32, origin), k, kNone32, origin);
      }
      return b.value(AOp::BitAnd, Type::Long, x,
                     b.constant(longSlot(static_cast<int64_t>((uint64_t(1) << w) - 1)), Type::Long), kNone32, origin);
    }
    case HOp::ParamRef: return b.value(AOp::Param, type, h.a(e), kNone32, kNone32, origin);
    case HOp::VarRef: return readVar(h.a(e), kNone32, origin);
    case HOp::IntImm: return b.constant(static_cast<double>(static_cast<int32_t>(h.a(e))), Type::Integer);
    case HOp::VarIndex: return readVar(h.a(e), cellIndex(h.a(e), expr(HExprId(h.b(e))), origin), origin);
    case HOp::UserCall: return inlineCall(e);
    case HOp::Potential: return b.value(AOp::Potential, Type::Real, h.a(e), h.b(e), kNone32, origin);
    case HOp::PortFlow: return b.value(AOp::FlowUnknown, Type::Real, portFlow[h.a(e)], kNone32, kNone32, origin);
    case HOp::Flow: {
      // The flow of a branch that has it as an unknown is that unknown; the flow of a
      // flow source is what the module contributes to the branch (LRM 5.4.2.2).
      double sign = 1.0;
      if (uint32_t key = keyOf(e, sign); key != kNone32) {
        uint32_t v = out.keyed[key].flow != kNone32
                         ? b.value(AOp::FlowUnknown, Type::Real, out.keyed[key].flow, kNone32, kNone32, origin)
                         : b.value(AOp::FlowProbeKeyed, Type::Real, key, kNone32, kNone32, origin);
        return sign > 0 ? v : b.value(AOp::Neg, Type::Real, v, kNone32, kNone32, origin);
      }
      uint32_t k = flowOf(h.a(e), h.b(e), sign);
      if (k == kNone32) return b.value(AOp::FlowProbe, Type::Real, h.a(e), h.b(e), kNone32, origin);
      uint32_t flow = b.value(AOp::FlowUnknown, Type::Real, k, kNone32, kNone32, origin);
      return sign > 0 ? flow : b.value(AOp::Neg, Type::Real, flow, kNone32, kNone32, origin);
    }
    case HOp::SignalRef:  // EXTEND: needs connect-module insertion
      return unimplemented(h.nodeOf(e), "reading a digital signal from analog code (connect modules)");
    case HOp::Select: {  // c ? x : y evaluates only x or only y
      if (const uint32_t element = elementOfList(e); element != kNone32) return element;
      HExprId thenExpr(h.extra[h.b(e)]), elseExpr(h.extra[h.b(e) + 1]);
      uint32_t c = expr(HExprId(h.a(e)));
      if (nothingToEvaluate(thenExpr) && nothingToEvaluate(elseExpr)) {
        uint32_t x = expr(thenExpr), y = expr(elseExpr);
        return b.value(AOp::Select, type, c, x, y, origin);
      }
      auto [x, y] = exprDiamond(c, origin, [&] { return expr(thenExpr); }, [&] { return expr(elseExpr); });
      return b.value(AOp::Phi, type, x, y, kNone32, origin);
    }
    case HOp::LogAnd:
    case HOp::LogOr: {  // the right operand is evaluated only if the left one does not decide
      HExprId right(h.b(e));
      uint32_t x = expr(HExprId(h.a(e)));
      if (nothingToEvaluate(right) || callsAnalogOperator(right)) {
        uint32_t y = expr(right);
        return b.value(kHopToAop[idx(op)], type, x, y, kNone32, origin);
      }
      auto truthOfRight = [&] {
        uint32_t y = expr(right);
        return b.value(AOp::CmpNe, type, y, b.zero(), kNone32, origin);
      };
      auto decided = [&] {
        return op == HOp::LogAnd ? b.zero() : b.constant(1.0, type);
      };
      auto [t, f] = op == HOp::LogAnd ? exprDiamond(x, origin, truthOfRight, decided)
                                      : exprDiamond(x, origin, decided, truthOfRight);
      return b.value(AOp::Phi, type, t, f, kNone32, origin);
    }
    case HOp::NetRef:  // only meaningful as an argument (see callArgs)
      return b.constant(static_cast<double>(h.a(e)), Type::Integer);
    case HOp::Call: return callExpr(e, origin);
    default: {  // Unary and Binary shapes: table-driven
      AOp aop = kHopToAop[idx(op)];
      if (aop == AOp::None_) return unimplemented(h.nodeOf(e), "this operation in analog code");
      uint32_t x = expr(HExprId(h.a(e)));
      uint32_t y = info(op).shape == HShape::Binary ? expr(HExprId(h.b(e))) : kNone32;
      // a string value: a literal's \0 removed
      if (info(op).shape == HShape::Binary && h.type(HExprId(h.a(e))) == Type::String) {
        x = storedString(x);
        y = storedString(y);
      }
      constantArithmetic |= isNumber(x) && isNumber(y);
      return b.value(aop, type, x, y, kNone32, origin);
    }
  }
}

// Functions that call others twice double at every level: 25 of them make 2^25 copies of the last one.
bool Lowering::inlinesTooMuch(HExprId call) {
  if (callTooLarge) return true;
  if (inlineDepth == 0) {
    callStart = out.body.insts.size();
    callsInlined = 0;
  }
  callTooLarge = ++callsInlined > kMostCalls || out.body.insts.size() - callStart > kMostInlined;
  if (callTooLarge)
    unimplemented(
        h.nodeOf(call),
        "a function call that makes more than 262,144 calls or takes more than 4,194,304 operations, all told");
  return callTooLarge;
}

// Storage of a function's variables: SSA values like the module's, but memory for arrays
// and for what a loop of the body assigns. The cells are the same for every call (no two
// calls of one function are active at once, but for a recursion, which sema refuses).
Lowering::FunctionPlace& Lowering::placeOf(uint32_t function) {
  if (functionPlaces.empty()) functionPlaces.assign(h.functions.size(), FunctionPlace());
  FunctionPlace& place = functionPlaces[function];
  if (place.known) return place;
  const HFunction& f = h.functions[function];
  place.known = true;
  place.slots = arena.array<uint32_t>(f.numVars);
  VarSet looped(arena);
  if (f.body.valid()) loopAssignments(f.body, false, looped);
  for (uint32_t k = 0; k < f.numVars; ++k) {
    const uint32_t v = f.firstVar + k;
    if (h.vars[v].seedInFunction) continue;
    const bool carriedInLoop = looped.has(v) && (!carried || carried->carriedByAny(v));
    place.slots[k] = carriedInLoop || h.vars[v].isArray ? addMemory(v) : kNone32;
    if (place.slots[k] != kNone32) out.memory.back().retained = false;
  }
  return place;
}

// The value a function's variable has when a call begins: zero, or what its declaration gives it.
void Lowering::startVariable(uint32_t v, uint32_t origin) {
  const Type type = h.vars[v].type;
  if (!inMemory[v]) {
    const ConstValue& init = h.vars[v].init;
    assign(v, type == Type::String
                  ? b.stringConstant(init.type == Type::String ? withoutNul(strings.str(init.s)) : std::string())
                  : b.constant(init.isNumeric() ? init.asReal() : 0.0, type));
    return;
  }
  const AmirModule::MemoryVar& mv = out.memory[memoryOf[v]];
  for (uint32_t cell = 0; cell < mv.count; ++cell) {
    const double init = mv.init.empty() ? 0.0 : mv.init[cell];
    const std::string_view text =
        type != Type::String || mv.init.empty() ? std::string_view() : out.strings[static_cast<size_t>(init)];
    const uint32_t value = type == Type::String ? b.stringConstant(text) : b.constant(init, type);
    const uint32_t index = mv.count > 1 ? b.constant(static_cast<double>(cell), Type::Integer) : kNone32;
    b.effect(AOp::Store, memoryOf[v], index, value, origin);
  }
}

// A call of an analog function, inlined: fresh storage for the function's variables
// (they start at zero on every call, LRM 4.7.1), the arguments copied in, the body, the
// `output` and `inout` arguments copied back, and the result read.
uint32_t Lowering::inlineCall(HExprId call) {
  const HFunction& f = h.functions[h.a(call)];
  const uint32_t origin = h.nodeOf(call).v;
  if (inlineDepth > 64) return unimplemented(h.nodeOf(call), "a chain of more than 64 nested analog function calls");
  if (inlinesTooMuch(call)) return b.zero();

  // The call has one actual per cell of each formal (an array formal: one per element). They are
  // evaluated in the caller's frame, before the callee's storage exists.
  struct Cell {
    uint32_t var, k;  // the formal, its element k
    PortDir dir;
    HExprId actual;
    uint32_t assigned;                          // the variable that says whether the call assigned the formal, or none
    uint32_t index = kNone32, value = kNone32;  // of the actual: its element, its value before or after the call
    uint32_t before = kNone32;                  // of an inout actual: its value as the caller has it
  };
  ArenaVec<Cell> cells(arena);
  const uint32_t firstActual = h.b(call) + 1;
  for (const auto& arg : f.args)
    for (uint32_t k = 0; k < h.vars[arg.var].count; ++k)
      cells.push_back(Cell{arg.var, k, arg.dir, HExprId(h.extra[firstActual + cells.size()]), arg.assigned});
  for (Cell& c : cells) {
    if (c.dir != PortDir::Input && h.op(c.actual) == HOp::VarIndex)
      c.index = cellIndex(h.a(c.actual), expr(HExprId(h.b(c.actual))), origin);
    if (c.dir == PortDir::Input)
      c.value = expr(c.actual);
    else if (c.dir == PortDir::Inout) {
      c.before = readVar(h.a(c.actual), c.index, origin);
      c.value = converted(c.before, h.type(c.actual), h.vars[c.var].type, origin);
    }
  }
  const auto formalCell = [&](const Cell& c) {
    return h.vars[c.var].isArray ? b.constant(static_cast<double>(c.k), Type::Integer) : kNone32;
  };

  struct Saved {
    uint32_t slot, value;
    uint8_t inMemory;
  };
  ArenaVec<Saved> saved(arena);
  const uint32_t* slots = placeOf(h.a(call)).slots;
  const bool nested = functionPlaces[h.a(call)].active++ != 0;
  for (uint32_t k = 0; k < f.numVars; ++k) {
    const uint32_t v = f.firstVar + k;
    saved.push_back(Saved{memoryOf[v], vars[v], inMemory[v]});
    if (h.vars[v].seedInFunction) continue;
    memoryOf[v] = nested && slots[k] != kNone32 ? addMemory(v) : slots[k];
    inMemory[v] = memoryOf[v] != kNone32 && h.vars[v].isArray;
    startVariable(v, origin);
  }
  for (const Cell& c : cells)
    if (c.value != kNone32) writeVar(c.var, formalCell(c), c.value, origin);

  ++inlineDepth;
  if (f.body.valid()) stmt(f.body);
  --inlineDepth;

  const uint32_t result = readVar(f.result, kNone32, origin);
  for (Cell& c : cells) {
    const Type from = h.vars[c.var].type, to = h.type(c.actual);
    // An argument the body does not assign is left as it is (LRM 4.7.2.4), not rounded.
    const bool untouched = c.dir == PortDir::Inout && from != to && !assigns(f.body, c.var);
    const bool returned = c.dir != PortDir::Input && !untouched;
    c.value = returned ? converted(readVar(c.var, formalCell(c), origin), from, to, origin) : kNone32;
    if (returned && from != to && c.assigned != kNone32)  // assigned on some paths only
      c.value = b.value(AOp::Select, to, readVar(c.assigned, kNone32, origin), c.value, c.before, origin);
  }
  for (uint32_t k = 0; k < f.numVars; ++k) {
    const uint32_t v = f.firstVar + k;
    memoryOf[v] = saved[k].slot;
    inMemory[v] = saved[k].inMemory;
    assign(v, saved[k].value);
  }
  --functionPlaces[h.a(call)].active;
  for (const Cell& c : cells)
    if (c.value != kNone32) writeVar(h.a(c.actual), c.index, c.value, origin);
  return result;
}

// An argument of a task or a function; one of more than 64 bits is several.
void Lowering::evaluated(HExprId e, ArenaVec<ArgValue>& values) {
  if (!h.isWide(e)) return void(values.emplace_back(expr(e), e));
  uint32_t cls = 0;
  for (uint32_t word : words(e)) values.emplace_back(word, e, std::exchange(cls, argclass::kMore));
}

uint32_t Lowering::argList(const ArenaVec<ArgValue>& values, uint32_t origin) {
  uint32_t list = kNone32;
  for (size_t i = values.size(); i-- > 0;) {
    HExprId e = values[i].expr;
    list = b.value(AOp::Arg, e.valid() ? h.type(e) : Type::Void, values[i].value, list,
                   e.valid() ? argClass(e) | values[i].cls : argclass::kNull, origin);
  }
  return list;
}

uint32_t Lowering::tableSlot(HExprId call) {
  auto [it, fresh] = tableSlots.try_emplace(call.v, out.numStates);
  if (fresh) ++out.numStates;
  return it->second;
}

uint32_t Lowering::callArgs(HExprId call) {
  Builtin bi = static_cast<Builtin>(h.a(call));
  uint32_t x = h.b(call), n = h.extra[x];
  ArenaVec<ArgValue> values(arena);
  for (uint32_t i = 0; i < n; ++i) {
    HExprId a(h.extra[x + 1 + i]);
    ArgKind kind = builtinArgKind(bi, i);
    if (isOutput(kind)) continue;  // filled after the call (see the Impure case)
    if (!a.valid()) {              // a null argument of $swrite
      values.emplace_back(b.zero(), HExprId(kNone32 - 1));
      continue;
    }
    if (kind == ArgKind::Param && h.op(a) == HOp::ParamRef) {  // $param_given(p): which parameter, not its value
      values.emplace_back(b.constant(static_cast<double>(h.a(a)), Type::Integer), HExprId());
      continue;
    }
    evaluated(a, values);
  }
  uint32_t list = kNone32;
  for (size_t i = values.size(); i-- > 0;) {
    HExprId e = values[i].expr;
    if (e.v == kNone32 - 1) {
      list = b.value(AOp::Arg, Type::Void, values[i].value, list, argclass::kNull, h.nodeOf(call).v);
      continue;
    }
    Type t = e.valid() ? h.type(e) : Type::Integer;
    list = b.value(AOp::Arg, t, values[i].value, list, e.valid() ? argClass(e) | values[i].cls : argclass::kInteger,
                   h.nodeOf(call).v);
  }
  return list;
}

// ddx(expr, unknown): the partial derivative of expr with respect to one unknown of
// the system (LRM 4.5.6). The unknown is passed as its index in the unknown vector.
uint32_t Lowering::ddx(HExprId call) {
  uint32_t x = h.b(call);
  HExprId operand(h.extra[x + 1]), access(h.extra[x + 2]);
  uint32_t value = expr(operand);
  uint32_t origin = h.nodeOf(call).v;
  uint32_t unknown = kNone32;
  double sign = 1.0;
  if (h.op(access) == HOp::Potential) {
    // V(a): the potential of net a. V(a,b) is taken as the unknown V(a) with b held.
    unknown = h.a(access);
  } else if (h.op(access) == HOp::Flow) {
    uint32_t key = keyOf(access, sign);
    uint32_t k = key != kNone32 ? out.keyed[key].flow : flowOf(h.a(access), h.b(access), sign);
    if (k != kNone32) unknown = static_cast<uint32_t>(out.nets.size()) + k;
  }
  // A flow that is no unknown of the system (its branch has only flow contributions, or
  // none): no expression depends on it as a variable; the derivative is 0 (LRM 4.5.6).
  if (unknown == kNone32) return b.constant(0.0, Type::Real);
  uint32_t index = b.constant(static_cast<double>(unknown), Type::Integer);
  uint32_t list = b.value(AOp::Arg, Type::Integer, index, kNone32, argclass::kInteger, origin);
  list = b.value(AOp::Arg, Type::Real, value, list, 0, origin);
  callsDdx = true;
  uint32_t d = b.value(AOp::CallOp, Type::Real, static_cast<uint32_t>(Builtin::Ddx), list, out.numStates++, origin);
  return sign > 0 ? d : b.value(AOp::Neg, Type::Real, d, kNone32, kNone32, origin);
}

// How a display task formats this argument when no conversion says otherwise
// (the U operand of `arg`; see argclass in ir/amir.h).
uint32_t Lowering::argClass(HExprId e) const {
  switch (h.type(e)) {
    case Type::String: return h.op(e) == HOp::Const ? argclass::kLiteral : 0;
    case Type::Integer:
    case Type::
        Long: {  // a relational, equality or logical result is one bit (1364 5.1.7 to 5.1.9): `%d` of it is one column
      const uint32_t shape = h.shapeOf(e);
      return argclass::ofBits(HModule::widthOf(shape)) | ((shape & HModule::kSignedShape) ? argclass::kSigned : 0);
    }
    default:
      if (h.op(e) == HOp::Call &&
          (static_cast<Builtin>(h.a(e)) == Builtin::Abstime || static_cast<Builtin>(h.a(e)) == Builtin::Realtime))
        return argclass::kTime;
      return 0;
  }
}

uint32_t Lowering::eventCondition(HExprId e) {
  if (h.op(e) != HOp::LogOr) return expr(e);
  uint32_t x = eventCondition(HExprId(h.a(e)));
  uint32_t y = eventCondition(HExprId(h.b(e)));
  return b.value(AOp::LogOr, Type::Integer, x, y, kNone32, h.nodeOf(e).v);
}

// pre: br H     H: cond; condbr cond, B, X     B: body; br H     X:
void Lowering::whileLoop(HStmtId s, uint32_t origin) {
  const uint32_t a = h.stmts.at<HModule::SA>(s.v), bb = h.stmts.at<HModule::SB>(s.v);
  // Every variable that carries a value around the back edge or out of the loop lives in
  // memory (placeVariables), so the loop needs no phi.
  if (unrolled(HExprId(a), HStmtId(bb))) return;
  ArenaVec<uint32_t> assigned(arena), local(arena), before(arena);
  loopVariables(s, assigned, local);
  for (uint32_t v : local) before.push_back(vars[v]);
  for (uint32_t v : assigned) {
    uint32_t value = vars[v];
    if (value == b.zero() && h.vars[v].type != Type::Real)
      // not assigned yet
      value = h.vars[v].type == Type::String ? b.stringConstant("") : b.constant(0.0, h.vars[v].type);
    b.effect(AOp::Store, memoryOf[v], kNone32, value, origin);
    inMemory[v] = 1;
  }
  uint32_t pre = b.currentBlock();
  uint32_t enter = b.effect(AOp::Br, 0, kNone32, kNone32, origin);
  uint32_t header = b.startBlock(pre, kNone32);
  b.inst(enter).a = header;
  uint32_t cond = expr(HExprId(a));
  uint32_t headerEnd = b.currentBlock();
  uint32_t br = b.effect(AOp::CondBr, cond, 0, 0, origin);
  uint32_t bodyBlock = b.startBlock(headerEnd);
  b.inst(br).b = bodyBlock;
  ++loopDepth;
  SettlingLoop turns(arena, h, [this](HExprId e, double& v) { return known(e, v); });
  // the variables one turn reads from the one before; as this turn finds them
  ArenaVec<uint32_t> same(arena), found(arena);
  const char* everyTurn = std::getenv("VERA_SETTLED_LOOPS");  // measurement switch: 0: all of them
  const bool settles =
      !(everyTurn && everyTurn[0] == '0') && carried && turns.of(HExprId(a), HStmtId(bb)) &&
      turns.compare([&](uint32_t v) { return carried->carried(s, v); },
                    [&](uint32_t v) { same.push_back(v), found.push_back(readVar(v, kNone32, origin)); });
  stmt(HStmtId(bb));
  if (settles) {  // it left them all as they were: so will every turn after it (settle.h)
    uint32_t all = b.constant(1.0, Type::Integer);
    for (uint32_t k = 0; k < same.size(); ++k)
      all = b.value(AOp::LogAnd, Type::Integer, all,
                    b.value(AOp::Same, Type::Integer, found[k], readVar(same[k], kNone32, origin), kNone32, origin),
                    kNone32, origin);
    ifElse(
        all, origin,
        [&] {
          const uint32_t bound = expr(turns.bound);
          writeVar(turns.counter, kNone32,
                   turns.past == 0.0 ? bound
                                     : b.value(AOp::Add, Type::Integer, bound, b.constant(turns.past, Type::Integer),
                                               kNone32, origin),
                   origin);
        },
        [] {});
  }
  --loopDepth;
  uint32_t latch = b.currentBlock();
  b.effect(AOp::Br, header, kNone32, kNone32, origin);
  out.body.blocks[header].pred[1] = latch;
  uint32_t exit = b.startBlock(headerEnd);
  b.inst(br).c = exit;
  // the body does not dominate what follows; nothing there reads it
  for (uint32_t k = 0; k < local.size(); ++k) assign(local[k], before[k]);
  for (uint32_t v : assigned) {
    inMemory[v] = 0;
    assign(v, b.value(AOp::Load, h.vars[v].type, memoryOf[v], kNone32, kNone32, origin));
  }
}

void Lowering::contribute(HStmtId s, uint32_t origin) {
  const uint32_t a = h.stmts.at<HModule::SA>(s.v), bb = h.stmts.at<HModule::SB>(s.v), c = h.stmts.at<HModule::SC>(s.v);
  HExprId target(a);
  const uint32_t before = ddts.size();
  uint32_t value = expr(HExprId(bb));
  if (ddts.size() != before) contributedDdts(HExprId(bb), before);
  double sign = 1.0;
  if (c == 1) {  // indirect (LRM 5.6.7): the equation of the branch's flow unknown
    b.effect(AOp::ContribIndirect, h.a(target), h.b(target), value, origin);
    return;
  }
  if (!potentialFlows.on.empty() && h.op(target) == HOp::Flow && onlyNoise(HExprId(bb))) {
    if (uint32_t key = noiseBeside(target, sign); key != kNone32) {
      if (sign < 0) value = b.value(AOp::Neg, Type::Real, value, kNone32, kNone32, origin);
      b.effect(AOp::ContribKeyed, key, 1u, value, origin);
      return;
    }
  }
  if (uint32_t key = keyOf(target, sign); key != kNone32) {
    if (sign < 0) value = b.value(AOp::Neg, Type::Real, value, kNone32, kNone32, origin);
    b.effect(AOp::ContribKeyed, key, h.op(target) == HOp::Flow ? 1u : 0u, value, origin);
    return;
  }
  b.effect(h.op(target) == HOp::Flow ? AOp::ContribFlow : AOp::ContribPotential, h.a(target), h.b(target), value,
           origin);
}

void Lowering::stmt(HStmtId s) {
  uint32_t a = h.stmts.at<HModule::SA>(s.v), bb = h.stmts.at<HModule::SB>(s.v), c = h.stmts.at<HModule::SC>(s.v);
  uint32_t origin = h.stmts.at<HModule::SNode>(s.v);
  switch (h.stmts.at<HModule::SKind>(s.v)) {
    case HStmtKind::Error: break;
    case HStmtKind::Block:
      for (uint32_t i = 0; i < h.extra[a]; ++i) stmt(HStmtId(h.extra[a + 1 + i]));
      break;
    case HStmtKind::Assign: {
      uint32_t value = expr(HExprId(bb));
      writeVar(a, kNone32, value, origin);
      break;
    }
    case HStmtKind::AssignIndex: {
      uint32_t index = cellIndex(a, expr(HExprId(c)), origin);
      uint32_t value = expr(HExprId(bb));
      writeVar(a, index, value, origin);
      break;
    }
    case HStmtKind::While: whileLoop(s, origin); break;
    case HStmtKind::Contribute: contribute(s, origin); break;
    case HStmtKind::If: {
      // Where the condition is a constant, a number the taken arm assigns stays one after the
      // `if`: the trip count of a loop may depend on it.
      std::optional<bool> taken;
      double number;
      if (carried && known(HExprId(a), number)) taken = number != 0.0;  // (carried: the module has a loop)
      uint32_t cond = expr(HExprId(a));
      ifElse(
          cond, origin, [&] { stmt(HStmtId(bb)); },
          [&] {
            if (c != kNone32) stmt(HStmtId(c));
          },
          taken);
      break;
    }
    case HStmtKind::SysTask: {
      // The arguments are evaluated in source order, then chained back to front:
      //   %k = arg value, %rest, class      systask $strobe, %first
      ArenaVec<ArgValue> values(arena);
      for (uint32_t i = 0; i < h.extra[bb]; ++i) {
        HExprId e(h.extra[bb + 1 + i]);
        if (e.valid())
          evaluated(e, values);
        else
          values.emplace_back(b.zero(), e);
      }
      uint32_t task = b.effect(AOp::SysTask, a, argList(values, origin), kNone32, origin);
      if (c == 1) b.inst(task).flags |= ir::kInitialTask;
      if (c == 2) b.inst(task).flags |= ir::kMonitorEmit;
      break;
    }
    case HStmtKind::Event: {
      // An event-controlled statement is a conditional whose condition is the event.
      // Every event function of an `or` list is evaluated at every point (it watches a
      // signal over time), so the list is a strict `or`, not a short-circuit one.
      uint32_t cond = eventCondition(HExprId(a));
      ifElse(cond, origin, [&] { stmt(HStmtId(bb)); }, [] {});
      break;
    }
    case HStmtKind::SignalAssign:
    case HStmtKind::SignalAssignNB: unimplemented(NodeId(origin), "driving a digital signal from analog code"); break;
  }
}

// A variable that keeps nothing begins every evaluation with its initial value.
void Lowering::startScratch(uint32_t v) {
  const HVar& var = h.vars[v];
  auto start = [&](uint32_t k) {
    const ConstValue& c = k < var.inits.size() ? var.inits[k] : var.init;
    return b.constant(c.isNumeric() ? c.asReal() : 0.0, var.type);
  };
  if (var.type == Type::String) return;
  if (memoryOf[v] == kNone32 || !inMemory[v])
    vars[v] = start(0);
  else
    for (uint32_t k = 0; k < var.count; ++k)
      b.effect(AOp::Store, memoryOf[v], b.constant(k, Type::Integer), start(k), var.node.v);
}

namespace {
// Returns whether the body calls ddx().
bool lowerBody(const HModule& h, const Ast& ast, const InternPool& pool, const StringInterner& strings, DiagSink& diags,
               AmirModule& out) {
  static thread_local Arena arena;
  arena.reset();
  BodyInScratch scratch(out);
  // Lowering emits what the source says; the `simplify` pass cleans up. That keeps
  // `--passes=none --dump=amir` an honest picture of the lowering.
  Lowering l(arena, h, ast, pool, strings, diags, out);
  out.body.insts.reserve(h.exprs.size() + h.stmts.size()), out.body.origin.reserve(h.exprs.size() + h.stmts.size());
  l.classifyBranches();
  l.placeVariables();
  l.vars.assign(h.vars.size(), l.b.zero());  // a variable that is always assigned before it is read needs no storage
  auto kept = [&](uint32_t v) {
    return l.memoryOf[v] != kNone32 && !l.inMemory[v] && (h.vars[v].output || out.memory[l.memoryOf[v]].retained);
  };
  for (uint32_t v = 0; v < h.vars.size(); ++v)
    if (kept(v)) l.vars[v] = l.b.value(AOp::Load, h.vars[v].type, l.memoryOf[v]);
  for (uint32_t v = 0; v < h.vars.size(); ++v)
    if (h.vars[v].scratch && h.vars[v].function == kNone32) l.startScratch(v);
  for (const HProcess& p : h.processes)
    if (p.kind == ProcessKind::Analog) l.stmt(p.body);
  for (uint32_t v = 0; v < h.vars.size(); ++v)
    if (kept(v)) l.b.effect(AOp::Store, l.memoryOf[v], kNone32, l.vars[v]);
  l.b.effect(AOp::Ret);
  for (const Lowering::Ddt& d : l.ddts)
    if (d.site.unknown || !std::isnan(d.site.abstol)) out.ddts.push_back(d.site);
  if (l.constantArithmetic || !std::ranges::all_of(out.consts, [](double c) { return std::isfinite(c); }))
    refuseNonFiniteContributions(out, ast, arena, diags);
  return l.callsDdx;
}
}  // namespace

void lowerModuleToAmir(const HModule& h, const Ast& ast, const InternPool& pool, const StringInterner& strings,
                       DiagSink& diags, AmirModule& out, bool paramSetup) {
  out = AmirModule();
  out.name = h.name;
  out.stableId = h.stableId;
  out.nets.reserve(h.nets.size());
  for (const HNet& n : h.nets) out.nets.push_back(n.name);
  out.params.reserve(h.params.size());
  out.paramDefaults.reserve(h.params.size());
  for (const HParam& p : h.params) {
    out.params.push_back(p.name);
    out.paramDefaults.push_back(p.value.type == Type::Long ? longSlot(p.value.i)
                                : p.value.isNumeric()      ? p.value.asReal()
                                                           : 0.0);
  }
  const bool differentiates = lowerBody(h, ast, pool, strings, diags, out);
  if (!h.previous.empty()) lowerPrevious(out, h.previous);
  if (differentiates) expandDdx(out);
  if (paramSetup) lowerParamSetup(h, ast, pool, strings, diags, out);
}

}  // namespace vams
