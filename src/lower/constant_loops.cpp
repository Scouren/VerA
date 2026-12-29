// What lowering knows at compile time, and the loops it writes out turn by turn.
#include "lowering.h"
#include "vams/base/int_semantics.h"

namespace vams {

// `if (cond) thenBody else elseBody`. Structured control flow -> CFG, then SSA: a
// variable that ends the two arms with different values becomes a phi (in variable order).
// The number an instruction computes from constants alone.
bool Lowering::constantOf(uint32_t id, double& v, int depth) const {
  if (b.isConst(id, &v)) return true;
  if (depth == 0 || id >= out.body.insts.size()) return false;
  const ir::Inst& i = out.body.insts[id];
  const AOp op = static_cast<AOp>(i.op);
  if (i.type != Type::Real && i.type != Type::Integer) return false;
  const bool unary = op == AOp::Neg || op == AOp::IntToReal || op == AOp::RealToInt;
  double x = 0.0, y = 0.0;
  if (!unary && op != AOp::Add && op != AOp::Sub && op != AOp::Mul) return false;
  if (!constantOf(i.a, x, depth - 1) || (!unary && !constantOf(i.b, y, depth - 1))) return false;
  v = evalArith(op, i.type, x, y);
  return true;
}

// The number an expression has here, if it follows from constants; `var` counts as `value`.
bool Lowering::known(HExprId e, double& v, uint32_t var, double value) const {
  if (!e.valid()) return false;
  const HOp op = h.op(e);
  if (op == HOp::IntImm) return v = static_cast<double>(static_cast<int32_t>(h.a(e))), true;
  if (op == HOp::Const) {
    const ConstValue c = pool.value(InternId(h.a(e)));
    return (c.type == Type::Real || c.type == Type::Integer) && (v = c.asReal(), true);
  }
  if (op == HOp::VarRef) {
    const uint32_t which = h.a(e);
    if (which == var) return v = value, true;
    // empty: before the first statement
    if (vars.empty() || (h.vars[which].type != Type::Real && h.vars[which].type != Type::Integer)) return false;
    return !inMemory[which] && constantOf(vars[which], v);
  }
  const HShape shape = info(op).shape;
  if (shape != HShape::Unary && shape != HShape::Binary) return false;
  const HExprId x(h.a(e)), y(shape == HShape::Binary ? h.b(e) : kNone32);
  const AOp aop = kHopToAop[idx(op)];
  if (aop == AOp::None_ || op == HOp::Cvt || op == HOp::Bitcast || op == HOp::Div || op == HOp::Mod) return false;
  auto number = [&](HExprId o) {
    return h.type(o) == Type::Real || h.type(o) == Type::Integer;
  };
  double p = 0.0, q = 0.0;
  if (!number(e) || !number(x) || (y.valid() && !number(y))) return false;
  if (!known(x, p, var, value) || (y.valid() && !known(y, q, var, value))) return false;
  v = evalArith(aop, h.type(e), p, q);
  return true;
}

uint32_t Lowering::plainSize(HExprId e) const {
  if (!e.valid()) return 0;
  const HOp op = h.op(e);
  uint32_t size = 1;
  auto add = [&](HExprId x) {
    const uint32_t n = size ? plainSize(x) : 0;
    size = n ? size + n : 0;
  };
  switch (info(op).shape) {
    case HShape::Leaf: return op == HOp::Error ? 0 : 1;
    case HShape::Unary: add(HExprId(h.a(e))); return size;
    case HShape::Binary: add(HExprId(h.a(e))), add(HExprId(h.b(e))); return size;
    case HShape::Special: break;
  }
  const uint32_t x = h.b(e);
  if (op == HOp::VarIndex) return add(HExprId(x)), size;
  if (op == HOp::Select) return add(HExprId(h.a(e))), add(HExprId(h.extra[x])), add(HExprId(h.extra[x + 1])), size;
  if (op != HOp::Call || info(static_cast<Builtin>(h.a(e))).cls != BuiltinClass::Math) return 0;
  for (uint32_t i = 0; i < h.extra[x]; ++i) add(HExprId(h.extra[x + 1 + i]));
  return size;
}

uint32_t Lowering::plainSize(HStmtId s, uint32_t var, uint32_t& assignments) const {
  const uint32_t a = h.stmts.at<HModule::SA>(s.v), bb = h.stmts.at<HModule::SB>(s.v), c = h.stmts.at<HModule::SC>(s.v);
  switch (h.stmts.at<HModule::SKind>(s.v)) {
    case HStmtKind::Block: {
      uint32_t size = 1;
      for (uint32_t i = 0; i < h.extra[a]; ++i) {
        const uint32_t n = plainSize(HStmtId(h.extra[a + 1 + i]), var, assignments);
        if (n == 0 || (size += n) > kUnrolledSize) return 0;
      }
      return size;
    }
    case HStmtKind::Assign: assignments += a == var; return plainSize(HExprId(bb));
    case HStmtKind::AssignIndex: {
      const uint32_t x = plainSize(HExprId(bb)), y = plainSize(HExprId(c));
      return x && y ? x + y : 0;
    }
    case HStmtKind::If: {
      const uint32_t x = plainSize(HExprId(a)), y = plainSize(HStmtId(bb), var, assignments),
                     z = c == kNone32 ? 1 : plainSize(HStmtId(c), var, assignments);
      return x && y && z ? x + y + z : 0;
    }
    default: return 0;
  }
}

// `for (k = 0; k < 3; k = k + 1) ...` with a small body: its turns one after the other.
bool Lowering::unrolled(HExprId cond, HStmtId body) {
  HExprId counter = cond;  // the variable on the left of the comparison
  if (h.op(cond) < HOp::CmpLt || h.op(cond) > HOp::CmpNe) return false;
  counter = HExprId(h.a(cond));
  while (counter.valid() && h.op(counter) == HOp::IntToReal) counter = HExprId(h.a(counter));
  double value, holds;
  if (!counter.valid() || h.op(counter) != HOp::VarRef || !known(counter, value) || !known(cond, holds) || holds == 0.0)
    return false;
  const uint32_t var = h.a(counter);
  if (h.stmts.at<HModule::SKind>(body.v) != HStmtKind::Block) return false;
  uint32_t assignments = 0;
  const uint32_t size = plainSize(body, var, assignments), list = h.stmts.at<HModule::SA>(body.v);
  if (size == 0 || assignments != 1) return false;
  HExprId next;  // the counter's assignment, on every way through the body
  for (uint32_t i = 0; i < h.extra[list]; ++i) {
    const HStmtId s(h.extra[list + 1 + i]);
    if (h.stmts.at<HModule::SKind>(s.v) == HStmtKind::Assign && h.stmts.at<HModule::SA>(s.v) == var)
      next = HExprId(h.stmts.at<HModule::SB>(s.v));
  }
  if (!next.valid()) return false;
  VarSet assigned(arena);  // what the body assigns is no constant of the loop
  ArenaVec<uint32_t> hidden(arena);
  loopAssignments(body, true, assigned);
  assigned.each([&](uint32_t v) {
    if (!inMemory[v]) inMemory[v] = 1, hidden.push_back(v);
  });
  double after[kMostTurns];  // the counter after each turn
  uint32_t turns = 0;
  bool counted = true;
  while (counted && holds != 0.0 && turns < kMostTurns && (turns + 1) * size <= kUnrolledSize) {
    counted = known(next, value, var, value) && known(cond, holds, var, value);
    after[turns++] = value;
  }
  counted = counted && holds == 0.0;
  for (uint32_t v : hidden) inMemory[v] = 0;
  if (!counted) return false;
  for (uint32_t k = 0; k < turns; ++k) {
    stmt(body);
    assign(var, b.constant(after[k], h.vars[var].type));
  }
  return true;
}

}  // namespace vams
