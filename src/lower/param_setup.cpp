// The parameter set-up of a module: defaults and ranges as code (AmirModule::setup).
#include "lowering.h"
#include "vams/base/int_semantics.h"

namespace vams {

// The parameter set-up module (AmirModule::setup): every parameter from the card, its
// dependent default computed from the parameters before it, its range checked.
void lowerParamSetup(const HModule& h, const Ast& ast, const InternPool& pool, const StringInterner& strings,
                     DiagSink& diags, AmirModule& main) {
  main.setup.clear();
  if (h.params.empty()) return;
  static thread_local Arena arena;
  arena.reset();
  main.setup.reserve(1);
  AmirModule& out = main.setup.emplace_back();
  out.name = main.name;
  out.stableId = main.stableId;
  out.nets = main.nets;
  out.params = main.params;
  out.paramDefaults = main.paramDefaults;
  BodyInScratch scratch(out);
  Lowering l(arena, h, ast, pool, strings, diags, out);
  AmirBuilder& b = l.b;
  for (uint32_t i = 0; i < h.params.size(); ++i) {
    const HParam& p = h.params[i];
    uint32_t origin = p.node.v;
    uint32_t index = b.constant(static_cast<double>(i), Type::Integer);
    uint32_t list = b.value(AOp::Arg, Type::Integer, index, kNone32, argclass::kInteger, origin);
    uint32_t given =
        b.value(AOp::CallN, Type::Integer, static_cast<uint32_t>(Builtin::ParamGiven), list, kNone32, origin);
    uint32_t in = b.value(AOp::ParamIn, p.type, i, kNone32, kNone32, origin);
    uint32_t fallback;
    if (p.init.valid() && h.type(p.init) != Type::Error)
      fallback = l.expr(p.init);
    else if (p.type == Type::String)
      fallback = b.stringConstant(p.value.type == Type::String ? std::string(strings.str(p.value.s)) : std::string());
    else if (p.type == Type::Long)
      fallback =
          b.constant(longSlot(p.value.type == Type::Long || p.value.type == Type::Integer ? p.value.i : 0), Type::Long);
    else
      fallback = b.constant(p.value.isNumeric() ? p.value.asReal() : 0.0, p.type);
    uint32_t v = b.value(AOp::Select, p.type, given, in, fallback, origin);
    b.effect(AOp::ParamSet, i, v, kNone32, origin);
    // The value-range clauses (LRM 3.4.2): inside one `from` interval or string (if any),
    // inside no `exclude`.
    if (p.hasConstraints() && !p.isArray()) {
      if (p.type == Type::Long) v = b.value(AOp::Cvt, Type::Real, v, kNone32, kNone32, origin);  // the bounds are reals
      auto inRange = [&](const HRange& r) {
        // A bound that reads a parameter is the card's (LRM 3.4.2: checked against the values in use).
        uint32_t lo = r.loExpr.valid() ? l.expr(r.loExpr) : b.constant(r.lo),
                 hi = r.hiExpr == r.loExpr && r.lo == r.hi ? lo
                      : r.hiExpr.valid()                   ? l.expr(r.hiExpr)
                                                           : b.constant(r.hi);
        if (r.loInclusive && r.hiInclusive && lo == hi)
          return b.value(AOp::CmpEq, Type::Integer, v, lo, kNone32, origin);
        uint32_t above = b.value(r.loInclusive ? AOp::CmpGe : AOp::CmpGt, Type::Integer, v, lo, kNone32, origin);
        uint32_t below = b.value(r.hiInclusive ? AOp::CmpLe : AOp::CmpLt, Type::Integer, v, hi, kNone32, origin);
        return b.value(AOp::LogAnd, Type::Integer, above, below, kNone32, origin);
      };
      auto isString = [&](Symbol sym) {
        return b.value(AOp::CmpEq, Type::Integer, v, b.stringConstant(Lowering::withoutNul(strings.str(sym))), kNone32,
                       origin);
      };
      uint32_t inFrom = kNone32, excluded = kNone32;
      auto any = [&](uint32_t& acc, uint32_t c) {
        acc = acc == kNone32 ? c : b.value(AOp::LogOr, Type::Integer, acc, c, kNone32, origin);
      };
      if (p.type == Type::String) {
        for (Symbol sym : p.fromStrings) any(inFrom, isString(sym));
        if (p.fromStringSet && inFrom == kNone32) inFrom = b.constant(0.0, Type::Integer);
        for (Symbol sym : p.excludeStrings) any(excluded, isString(sym));
      } else {
        for (const HValueRange& vr : p.ranges) any(vr.exclude ? excluded : inFrom, inRange(vr.r));
      }
      uint32_t ok = inFrom == kNone32 ? b.constant(1.0, Type::Integer) : inFrom;
      if (excluded != kNone32)
        ok = b.value(AOp::LogAnd, Type::Integer, ok,
                     b.value(AOp::LogNot, Type::Integer, excluded, kNone32, kNone32, origin), kNone32, origin);
      b.effect(AOp::ParamCheck, i, ok, kNone32, origin);
    }
  }
  b.effect(AOp::Ret);
}

}  // namespace vams
