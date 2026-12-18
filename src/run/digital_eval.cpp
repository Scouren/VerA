// The digital simulator: evaluating expressions, writing lvalues, calling functions.
// One evaluator serves elaboration (constant expressions, constant functions) and the run.
#include <cmath>

#include "digital_sim.h"

namespace vams::dig {

// ---- storage ---------------------------------------------------------------------------------------
void Sim::initObject(Object& o) {
  // A net starts at z until its drivers are resolved; a variable at x; a real at 0 (4.2.2).
  o.ready = true;
  if (o.isAuto) return;
  if (o.kind == ObjKind::Real) {
    if (o.slot == kNone32) {
      o.slot = static_cast<uint32_t>(reals.size());
      reals.resize(reals.size() + o.count, 0.0);
    }
    for (uint32_t i = 0; i < o.count; ++i) reals[o.slot + i] = 0.0;
    return;
  }
  if (o.slot == kNone32) {
    o.slot = static_cast<uint32_t>(vals.size());
    vals.resize(vals.size() + o.count);
  }
  LogicVec init = o.kind == ObjKind::Event ? LogicVec(32, 0) : LogicVec::filled(o.width, o.kind == ObjKind::Net ? Bit::Z : Bit::X);
  for (uint32_t i = 0; i < o.count; ++i) vals[o.slot + i] = init;
}

void Sim::allocStorage(Object& o) { initObject(o); }

namespace {
Frame* frameOf(std::vector<std::shared_ptr<Frame>>* frames, uint32_t routine) {
  if (!frames) return nullptr;
  for (size_t i = frames->size(); i-- > 0;)
    if ((*frames)[i]->routine == routine) return (*frames)[i].get();
  return nullptr;
}
}  // namespace

LogicVec& Sim::objVal(const Object& oc, uint32_t elem) {
  Object& o = const_cast<Object&>(oc);
  if (o.isAuto) {
    Frame* f = frameOf(curFrames, o.routine);
    static LogicVec dummy;
    if (!f || o.slot + elem >= f->vals.size()) {
      dummy = LogicVec::filled(o.width, Bit::X);   // read outside any activation (a hierarchical reference): x
      return dummy;
    }
    return f->vals[o.slot + elem];
  }
  if (!o.ready) initObject(o);
  return vals[o.slot + elem];
}

double& Sim::objReal(const Object& oc, uint32_t elem) {
  Object& o = const_cast<Object&>(oc);
  if (o.isAuto) {
    Frame* f = frameOf(curFrames, o.routine);
    static double dummy;
    if (!f || o.slot + elem >= f->reals.size()) {
      dummy = 0.0;
      return dummy;
    }
    return f->reals[o.slot + elem];
  }
  if (!o.ready) initObject(o);
  return reals[o.slot + elem];
}

// The element an index list selects; false when an index is x/z or out of range (5.2.2).
bool Sim::elemIndex(const Object& o, uint32_t indexList, uint32_t& elem) {
  elem = 0;
  uint32_t n = extra[indexList];
  for (uint32_t i = 0; i < n && i < o.dims.size(); ++i) {
    int64_t v = 0;
    if (!evalInt(extra[indexList + 1 + i], v)) return false;
    int64_t off = o.dims[i].offset(v);
    if (off < 0) return false;
    // Elements are stored in declaration order: the left bound first.
    uint32_t pos = o.dims[i].size() - 1 - static_cast<uint32_t>(off);
    elem = elem * o.dims[i].size() + pos;
  }
  return true;
}

bool Sim::evalInt(uint32_t expr, int64_t& out) {
  const Expr& e = exprs[expr];
  if (e.isReal()) {
    out = static_cast<int64_t>(std::llround(evalReal(expr)));
    return true;
  }
  LogicVec v = evalVec(expr);
  if (lv::toInt64(v, exprs[expr].isSigned(), out)) return true;
  if (v.hasUnknown()) return false;
  // Wider than 64 bits and not representable: saturate so that range checks fail cleanly.
  out = exprs[expr].isSigned() && v.msb() == Bit::One ? INT64_MIN : INT64_MAX;
  return true;
}

Bit Sim::evalCond(uint32_t expr) {
  if (exprs[expr].isReal()) return evalReal(expr) != 0.0 ? Bit::One : Bit::Zero;
  return lv::truth(evalVec(expr));
}

Value Sim::eval(uint32_t expr) {
  Value v;
  if (exprs[expr].isReal()) {
    v.isReal = true;
    v.r = evalReal(expr);
  } else {
    v.v = evalVec(expr);
  }
  return v;
}

double Sim::evalReal(uint32_t id) {
  const Expr e = exprs[id];
  switch (e.op) {
    case EOp::RealConst: return realConsts[e.a];
    case EOp::Read: return objReal(objects[rep(e.a)], 0);
    case EOp::ReadElem: {
      const Object& o = objects[rep(e.a)];
      uint32_t elem = 0;
      if (!elemIndex(o, e.b, elem)) return 0.0;   // an invalid index of a real array reads 0.0
      return objReal(o, elem);
    }
    case EOp::ToReal: return lv::toReal(evalVec(e.a), exprs[e.a].isSigned());
    case EOp::Neg: return -evalReal(e.a);
    case EOp::Add: return evalReal(e.a) + evalReal(e.b);
    case EOp::Sub: return evalReal(e.a) - evalReal(e.b);
    case EOp::Mul: return evalReal(e.a) * evalReal(e.b);
    case EOp::Div: return evalReal(e.a) / evalReal(e.b);
    case EOp::Pow: return std::pow(evalReal(e.a), evalReal(e.b));
    case EOp::Cond: {
      Bit c = evalCond(e.a);
      if (c == Bit::One) return evalReal(e.b);
      if (c == Bit::Zero) return evalReal(e.c);
      return 0.0;   // an ambiguous condition with real operands: 0 (5.1.13)
    }
    case EOp::Call: return callFunction(e.a, e.b, e.node).r;
    case EOp::SysCall: return evalSysCall(e).r;
    default:
      return 0.0;
  }
}

LogicVec Sim::evalVec(uint32_t id) {
  const Expr e = exprs[id];
  auto bit = [&](Bit b) { return LogicVec::fromBit(b); };
  switch (e.op) {
    case EOp::Const: return consts[e.a];
    case EOp::RealConst: return lv::fromReal(realConsts[e.a], e.width);
    case EOp::Read: {
      const Object& o = objects[rep(e.a)];
      if (o.kind == ObjKind::Real) return lv::fromReal(objReal(o, 0), e.width);
      return objVal(o, 0);
    }
    case EOp::ReadElem: {
      const Object& o = objects[rep(e.a)];
      uint32_t elem = 0;
      if (!elemIndex(o, e.b, elem)) return LogicVec::filled(e.width, Bit::X);
      if (o.kind == ObjKind::Real) return lv::fromReal(objReal(o, elem), e.width);
      return objVal(o, elem);
    }
    case EOp::BitSel: {
      int64_t i = 0;
      if (!evalInt(e.b, i)) return bit(Bit::X);
      Dim r{static_cast<int32_t>(extra[e.c]), static_cast<int32_t>(extra[e.c + 1])};
      int64_t off = r.offset(i);
      if (off < 0) return bit(Bit::X);
      return bit(evalVec(e.a).bit(static_cast<uint32_t>(off)));
    }
    case EOp::PartSel:
      return lv::select(evalVec(e.a), static_cast<int32_t>(e.b), e.width);
    case EOp::IdxPartSel: {
      int64_t i = 0;
      if (!evalInt(e.b, i)) return LogicVec::filled(e.width, Bit::X);
      int32_t left = static_cast<int32_t>(extra[e.c]), right = static_cast<int32_t>(extra[e.c + 1]);
      bool down = extra[e.c + 2] != 0, descending = left >= right;
      int64_t lowIndex = down ? i - int64_t(e.width) + 1 : i, highIndex = lowIndex + int64_t(e.width) - 1;
      int64_t lo = descending ? lowIndex - right : int64_t(right) - highIndex;
      return lv::select(evalVec(e.a), lo, e.width);
    }
    case EOp::Concat: {
      std::vector<LogicVec> parts;
      uint32_t n = extra[e.a];
      parts.reserve(n);
      for (uint32_t i = 0; i < n; ++i) parts.push_back(evalVec(extra[e.a + 1 + i]));
      return lv::concat(parts);
    }
    case EOp::Repl: return lv::replicate(evalVec(e.b), e.a);
    case EOp::Neg: return lv::neg(evalVec(e.a));
    case EOp::BitNot: return lv::bitNot(evalVec(e.a));
    case EOp::LogNot: return bit(lv::invert(evalCond(e.a)));
    case EOp::RedAnd: return bit(lv::redAnd(evalVec(e.a)));
    case EOp::RedNand: return bit(lv::invert(lv::redAnd(evalVec(e.a))));
    case EOp::RedOr: return bit(lv::redOr(evalVec(e.a)));
    case EOp::RedNor: return bit(lv::invert(lv::redOr(evalVec(e.a))));
    case EOp::RedXor: return bit(lv::redXor(evalVec(e.a)));
    case EOp::RedXnor: return bit(lv::invert(lv::redXor(evalVec(e.a))));
    case EOp::Add: return lv::add(evalVec(e.a), evalVec(e.b));
    case EOp::Sub: return lv::sub(evalVec(e.a), evalVec(e.b));
    case EOp::Mul: return lv::mul(evalVec(e.a), evalVec(e.b));
    case EOp::Div: return lv::div(evalVec(e.a), evalVec(e.b), e.isSigned());
    case EOp::Mod: return lv::mod(evalVec(e.a), evalVec(e.b), e.isSigned());
    case EOp::Pow: return lv::pow(evalVec(e.a), e.isSigned(), evalVec(e.b), e.c != 0);
    case EOp::BitAnd: return lv::bitAnd(evalVec(e.a), evalVec(e.b));
    case EOp::BitOr: return lv::bitOr(evalVec(e.a), evalVec(e.b));
    case EOp::BitXor: return lv::bitXor(evalVec(e.a), evalVec(e.b));
    case EOp::BitXnor: return lv::bitXnor(evalVec(e.a), evalVec(e.b));
    case EOp::LogAnd: {
      Bit a = evalCond(e.a);
      if (a == Bit::Zero) return bit(Bit::Zero);
      return bit(lv::logAnd(a, evalCond(e.b)));
    }
    case EOp::LogOr: {
      Bit a = evalCond(e.a);
      if (a == Bit::One) return bit(Bit::One);
      return bit(lv::logOr(a, evalCond(e.b)));
    }
    case EOp::Lt:
    case EOp::Le:
    case EOp::Gt:
    case EOp::Ge:
    case EOp::Eq:
    case EOp::Ne:
    case EOp::CaseEq:
    case EOp::CaseNe: {
      if (e.c == 2) {   // real comparison
        double a = evalReal(e.a), b = evalReal(e.b);
        bool r = e.op == EOp::Lt ? a < b : e.op == EOp::Le ? a <= b : e.op == EOp::Gt ? a > b : e.op == EOp::Ge ? a >= b : e.op == EOp::Eq ? a == b : a != b;
        return bit(r ? Bit::One : Bit::Zero);
      }
      LogicVec a = evalVec(e.a), b = evalVec(e.b);
      bool sgn = e.c == 1;
      switch (e.op) {
        case EOp::Lt: return bit(lv::lt(a, b, sgn));
        case EOp::Le: return bit(lv::le(a, b, sgn));
        case EOp::Gt: return bit(lv::lt(b, a, sgn));
        case EOp::Ge: return bit(lv::le(b, a, sgn));
        case EOp::Eq: return bit(lv::eq(a, b));
        case EOp::Ne: return bit(lv::invert(lv::eq(a, b)));
        case EOp::CaseEq: return bit(lv::caseEq(a, b) ? Bit::One : Bit::Zero);
        default: return bit(lv::caseEq(a, b) ? Bit::Zero : Bit::One);
      }
    }
    case EOp::Shl:
    case EOp::Shr:
    case EOp::AShl:
    case EOp::AShr: {
      LogicVec a = evalVec(e.a), b = evalVec(e.b);
      if (b.hasUnknown()) return LogicVec::filled(e.width, Bit::X);   // an x or z in the amount: x (5.1.12)
      uint64_t n = 0;
      if (!lv::toUint64(b, n)) n = UINT64_MAX;
      if (e.op == EOp::Shl || e.op == EOp::AShl) return lv::shl(a, n);
      return e.op == EOp::AShr && e.isSigned() ? lv::ashr(a, n) : lv::shr(a, n);
    }
    case EOp::Cond: {
      Bit c = evalCond(e.a);
      if (c == Bit::One) return evalVec(e.b);
      if (c == Bit::Zero) return evalVec(e.c);
      return lv::merge(evalVec(e.b), evalVec(e.c));   // Table 5-21
    }
    case EOp::Resize: return lv::resize(evalVec(e.a), e.width, e.isSigned());
    case EOp::ToVec: return lv::fromReal(evalReal(e.a), e.width);
    case EOp::ToReal: return lv::fromReal(evalReal(id), e.width);
    case EOp::Call: {
      Value v = callFunction(e.a, e.b, e.node);
      return v.isReal ? lv::fromReal(v.r, e.width) : lv::resize(v.v, e.width, e.isSigned());
    }
    case EOp::SysCall: {
      Value v = evalSysCall(e);
      return v.isReal ? lv::fromReal(v.r, e.width) : lv::resize(v.v, e.width, e.isSigned());
    }
    case EOp::Scope:
    case EOp::Empty:
      return LogicVec::filled(e.width ? e.width : 1, Bit::X);
  }
  return LogicVec::filled(e.width, Bit::X);
}

// ---- writing -----------------------------------------------------------------------------------------
void Sim::resolveLval(uint32_t lval, std::vector<ResolvedLval>& out) {
  const LVal l = lvals[lval];
  if (l.op == LOp::Concat) {
    for (uint32_t i = 0; i < extra[l.a]; ++i) resolveLval(extra[l.a + 1 + i], out);
    return;
  }
  ResolvedLval r{l.obj, 0, 0, l.width, l.obj != kNone32, l.isReal};
  if (!r.valid) {
    out.push_back(r);
    return;
  }
  r.obj = rep(l.obj);
  const Object& o = objects[r.obj];
  if (l.index != kNone32 && !elemIndex(o, l.index, r.elem)) r.valid = false;   // an invalid index: the write has no effect (5.2.2)
  int64_t i = 0;
  switch (l.op) {
    case LOp::Bit:
      if (evalInt(l.a, i) && o.range.offset(i) >= 0) r.lo = o.range.offset(i);
      else r.valid = false;
      break;
    case LOp::Part:
      r.lo = static_cast<int32_t>(l.a);
      break;
    case LOp::IdxPart:
      if (evalInt(l.a, i)) {
        bool descending = o.range.left >= o.range.right;
        int64_t lowIndex = l.b ? i - int64_t(l.width) + 1 : i, highIndex = lowIndex + int64_t(l.width) - 1;
        r.lo = descending ? lowIndex - o.range.right : int64_t(o.range.right) - highIndex;
      } else {
        r.valid = false;
      }
      break;
    default:
      break;
  }
  out.push_back(r);
}

void Sim::assign(uint32_t lval, const Value& v) {
  const LVal& l = lvals[lval];
  if (l.op != LOp::Concat) {
    std::vector<ResolvedLval> one;
    resolveLval(lval, one);
    const ResolvedLval& r = one[0];
    if (!r.valid) return;
    if (r.isReal) writeReal(r.obj, r.elem, v.isReal ? v.r : lv::toReal(v.v, true));
    else writeBits(r.obj, r.elem, r.lo, v.isReal ? lv::fromReal(v.r, r.width) : (v.v.width() == r.width ? v.v : lv::resize(v.v, r.width, false)), true);
    return;
  }
  // A concatenation: the rightmost target takes the least significant bits (9.2).
  std::vector<ResolvedLval> parts;
  resolveLval(lval, parts);
  LogicVec whole = v.isReal ? lv::fromReal(v.r, l.width) : v.v;
  int64_t pos = 0;
  for (size_t i = parts.size(); i-- > 0;) {
    const ResolvedLval& r = parts[i];
    if (r.valid && !r.isReal) writeBits(r.obj, r.elem, r.lo, lv::select(whole, pos, r.width), true);
    pos += r.width;
  }
}

void Sim::writeBits(uint32_t obj, uint32_t elem, int64_t lo, const LogicVec& v, bool) {
  Object& o = objects[obj];
  LogicVec& cur = objVal(o, elem);
  if (lo == 0 && v.width() == cur.width()) {
    if (cur == v) return;
    cur = v;
  } else {
    LogicVec next = cur;
    lv::assignPart(next, lo, v);
    if (next == cur) return;
    cur = std::move(next);
  }
  if (!o.isAuto) changed(obj);
}

void Sim::writeReal(uint32_t obj, uint32_t elem, double r) {
  Object& o = objects[obj];
  double& cur = objReal(o, elem);
  // A change is a different value; the bits are stored either way (-0.0 and 0.0 differ in bits only).
  bool differs = cur != r && !(std::isnan(cur) && std::isnan(r));
  cur = r;
  if (differs && !o.isAuto) changed(obj);
}

void Sim::changed(uint32_t obj) {
  if (elaborating) return;
  notify(obj);
}

// ---- functions (10.4) -----------------------------------------------------------------------------------
Value Sim::callFunction(uint32_t rid, uint32_t argList, uint32_t node) {
  if (!routines[rid].compiled) {
    if (routines[rid].compiling) {
      // A function that calls itself while its body is still being bound: compile on demand is not
      // possible here; recursion is resolved once the body exists.
      runTimeError(node, "function `" + std::string(symText(routines[rid].name)) + "` is used in a constant expression inside its own definition");
      return Value{LogicVec::filled(objects[routines[rid].result].width, Bit::X), 0.0, false};
    }
    uint32_t savedRoutine = currentRoutine;
    bool savedFn = inFunction, savedConst = constantContext, savedImplicit = implicitNetsAllowed;
    constantContext = false;
    implicitNetsAllowed = false;
    compileRoutine(rid);
    currentRoutine = savedRoutine;
    inFunction = savedFn;
    constantContext = savedConst;
    implicitNetsAllowed = savedImplicit;
  }
  const Routine& r = routines[rid];
  const Object& result = objects[r.result];
  if (++callDepth > 2000) {
    --callDepth;
    runTimeError(node, "function `" + std::string(symText(r.name)) + "` recursed more than 2000 levels deep");
    finished = true;
    return Value{LogicVec::filled(result.width, Bit::X), 0.0, result.kind == ObjKind::Real};
  }
  // Arguments are evaluated in the caller's context, then the activation starts.
  uint32_t n = extra[argList];
  std::vector<Value> args(n);
  for (uint32_t i = 0; i < n; ++i) args[i] = eval(extra[argList + 1 + i]);
  Thread th;
  if (curFrames) th.frames = *curFrames;
  if (r.automatic) {
    auto f = std::make_shared<Frame>();
    f->routine = rid;
    f->vals.resize(r.frameVals);
    f->reals.assign(r.frameReals, 0.0);
    for (uint32_t oid : r.autoObjects) {
      const Object& o = objects[oid];
      if (o.kind != ObjKind::Real)
        for (uint32_t k = 0; k < o.count; ++k) f->vals[o.slot + k] = LogicVec::filled(o.width, Bit::X);
    }
    th.frames.push_back(std::move(f));
  }
  std::vector<std::shared_ptr<Frame>>* savedFrames = curFrames;
  uint32_t savedThread = curThread, savedScope = curScope;
  curFrames = &th.frames;
  for (uint32_t i = 0; i < n && i < r.ports.size(); ++i) {
    const Object& p = objects[r.ports[i]];
    if (p.kind == ObjKind::Real) objReal(p, 0) = args[i].isReal ? args[i].r : lv::toReal(args[i].v, true);
    else objVal(p, 0) = args[i].isReal ? lv::fromReal(args[i].r, p.width) : lv::resize(args[i].v, p.width, false);
  }
  th.code = r.code;
  th.pc = 0;
  th.homeScope = r.scope;
  // The body runs to its Return; a function cannot suspend (10.4.4).
  uint64_t guard = 0;
  while (th.state == ThreadState::Ready && !finished) {
    if (!step(th, kNone32)) break;
    if (++guard > options.eventBudget) {
      runTimeError(node, "function `" + std::string(symText(r.name)) + "` does not return");
      finished = true;
      break;
    }
  }
  Value out;
  if (result.kind == ObjKind::Real) {
    out.isReal = true;
    out.r = objReal(result, 0);
  } else {
    out.v = objVal(result, 0);
  }
  curFrames = savedFrames;
  curThread = savedThread;
  curScope = savedScope;
  --callDepth;
  return out;
}

bool Sim::runFunctionBody(uint32_t) { return true; }

}  // namespace vams::dig
