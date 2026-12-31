// Concatenation and replication (LRM 4.2.13; IEEE 1364-2005 5.1.14).
//
// `{a, b}` and `{n{a, b}}` of strings are a string; of sized integers (and string literals, 8 bits per character)
// an integer whose bits are the operands' side by side, the first operand the most significant. A replication
// count is a constant (a real one rounds) not below 0; only a string replication may take a count known at run
// time.
#include "analyzer.h"

#include <algorithm>
#include <ranges>
#include "vams/base/int_semantics.h"

namespace vams::sema {

// ---- concatenation and replication (LRM 4.2.12, 4.2.13; 1364 5.1.14) ---------------------
// `{a, b}` and `{n{a, b}}` of strings are a string; of sized integers (and string literals,
// 8 bits per character) an integer whose bits are the operands' side by side, the first
// operand the most significant. A replication count is a constant (a real one rounds) not
// below 0; only a string replication may take a count known at run time.
// An evaluation of `e` has an effect: a call of an analog function (its output arguments) or of a function that keeps a state.
bool Analyzer::actsWhenEvaluated(HExprId e) const {
  if (!e.valid()) return false;
  const HOp op = m_.op(e);
  if (op == HOp::UserCall) return true;
  if (op == HOp::Call) {
    if (info(static_cast<Builtin>(m_.a(e))).cls == BuiltinClass::Impure) return true;
    for (uint32_t k = 0; k < m_.extra[m_.b(e)]; ++k)
      if (actsWhenEvaluated(HExprId(m_.extra[m_.b(e) + 1 + k]))) return true;
    return false;
  }
  if (op == HOp::Select)
    return actsWhenEvaluated(HExprId(m_.a(e))) || actsWhenEvaluated(HExprId(m_.extra[m_.b(e)])) ||
           actsWhenEvaluated(HExprId(m_.extra[m_.b(e) + 1]));
  if (op == HOp::VarIndex) return actsWhenEvaluated(HExprId(m_.b(e)));
  if (info(op).shape == HShape::Unary) return actsWhenEvaluated(HExprId(m_.a(e)));
  return info(op).shape == HShape::Binary &&
         (actsWhenEvaluated(HExprId(m_.a(e))) || actsWhenEvaluated(HExprId(m_.b(e))));
}

void Analyzer::concatError(NodeId n, const std::string& what, const char* label) {
  c_.diags.report(DiagId::SemaConcat, span(n)).arg(what).label(label);
}

bool Analyzer::catItems(NodeId n, Ctx& c, ScratchVec<CatItem>& out) {
  n = unwrap(n);
  if (ast_.kind(n) == NodeKind::Replicate) return replicated(n, c, out);
  if (ast_.kind(n) == NodeKind::Concat) {
    bool ok = true;
    for (uint32_t item : ast_.list(n)) ok = catItems(NodeId(item), c, out) && ok;
    return ok;
  }
  if (c.fourState && fourStateOperand(n)) {
    const Planes p = planes(n, c);
    if (p.ok) out.push_back(CatItem{p.a, n, false, p.b, p.width});
    return p.ok;
  }
  Ctx plain = c;
  plain.fourState = false;
  const HExprId e = expr(n, plain);
  if (!isError(e)) out.push_back(CatItem{e, n});
  return !isError(e);
}

// {count{a, b}}
bool Analyzer::replicated(NodeId n, Ctx& c, ScratchVec<CatItem>& out) {
  const NodeId countNode = ast_.lhsNode(n);
  Ctx plain = c;
  plain.fourState = false;
  const HExprId count = expr(countNode, plain);
  ScratchVec<CatItem> inner;
  if (!catItems(ast_.rhsNode(n), c, inner) || isError(count) || !numeric(count)) return false;
  auto isString = [&](const CatItem& it) {
    return it.e.valid() && m_.type(it.e) == Type::String;
  };
  const auto known = usesParam(count) ? std::nullopt : quietConst(count);
  if (!known || !known->isNumeric()) {  // strings only
    if (m_.type(count) != Type::Integer) {
      concatError(countNode, "a replication count known only during simulation is an integer", "a real count here");
      return false;
    }
    if (std::ranges::any_of(inner, [&](const CatItem& it) { return it.e.valid() && !isString(it); })) {
      concatError(n, "the count of an integer replication is a constant", "known only during simulation");
      return false;
    }
    return repeatedString(inner, count, n, out);
  }
  const int64_t k = known->type == Type::Real ? realToInt64(known->r) : known->i;  // LRM 4.2.1.1
  if (k < 0) {
    concatError(countNode, "a replication count is not negative (it is " + std::to_string(k) + ")", "the count");
    return false;
  }
  if (k > 1'000'000 || static_cast<size_t>(k) * inner.size() > 1'000'000) {
    concatError(countNode, "a replication of more than 1000000 operands", "the count");
    return false;
  }
  if (k == 0) {  // no bits, but it was written, and its operands are evaluated once
    // Of a string that is no literal: the empty string (LRM 3.3, Table 3-3).
    if (std::ranges::any_of(inner, [&](const CatItem& it) { return isString(it) && !isStringLiteral(it.e); }))
      return repeatedString(inner, add(HOp::Const, Type::Integer, c_.pool.getInt(0).v, 0, n), n, out);
    out.push_back(CatItem{HExprId(), n});
    for (const CatItem& it : inner)
      if (it.e.valid() && !isString(it) && !isConstant(it.e)) out.push_back(CatItem{it.e, it.node, true});
    return true;
  }
  if (k > 1 && !c.fourState && std::ranges::any_of(inner, [&](const CatItem& it) {
        return it.e.valid() && !it.noBits && !isString(it) && actsWhenEvaluated(it.e);
      }))
    return copiedOnce(inner, static_cast<uint64_t>(k), n, out);
  for (int64_t j = 0; j < k; ++j) out.insert(out.end(), inner.begin(), inner.end());
  return true;
}

bool Analyzer::repeatedString(const ScratchVec<CatItem>& items, HExprId count, NodeId n, ScratchVec<CatItem>& out) {
  const HExprId s = stringCat(items, n);
  if (isError(s)) return false;
  out.push_back(CatItem{callOf(Builtin::StrRepeat, Type::String, {s.v, count.v}, n), n});
  return true;
}

// k copies of operands that are evaluated once (IEEE 1364-2005 5.1.14): side by side, times the number with a 1 where
// each copy starts.
bool Analyzer::copiedOnce(const ScratchVec<CatItem>& items, uint64_t k, NodeId n, ScratchVec<CatItem>& out) {
  uint32_t width = 0;
  const HExprId once = joinItems(items, n, nullptr, &width);
  if (isError(once)) return false;
  const uint64_t total = width * k;
  if (total > kMostBits) {
    tooManyBits(n, total);
    return false;
  }
  if (total > 64) {
    const uint32_t shape = static_cast<uint32_t>(total);
    std::vector<uint32_t> ones((shape + 31) / 32, 0);
    for (uint32_t at = 0; at < shape; at += width) ones[at / 32] |= uint32_t(1) << (at % 32);
    const HExprId x = widened(norm(longValue(once), width), shape);
    const HExprId value = withShape(add(HOp::Mul, Type::Long, x.v, bitsConst(ones, shape, n).v, n), shape);
    out.push_back(CatItem{value, n, false, {}, shape});
    return true;
  }
  uint64_t copies = 0;
  for (uint64_t at = 0; at < total; at += width) copies |= uint64_t(1) << at;
  const HExprId value = total > 32
                            ? longOp(HOp::Mul, unsignedBits(once), longConst(static_cast<int64_t>(copies), 64, n), n)
                            : add(HOp::Mul, Type::Integer, once.v, intImm(static_cast<int32_t>(copies), n).v, n);
  out.push_back(CatItem{value, n, false, {}, static_cast<uint32_t>(total)});
  return true;
}

// The string of string items: folded when every item is a literal, else `$sformat("%s%s..", ...)`.
HExprId Analyzer::stringCat(const ScratchVec<CatItem>& items, NodeId n) {
  ScratchVec<HExprId> parts;
  bool constant = true;
  for (const CatItem& it : items) {
    if (!it.e.valid() || it.noBits) continue;
    if (m_.type(it.e) != Type::String) {
      concatError(it.node, "a string concatenation has only string operands", "not a string");
      return errorExpr(n);
    }
    parts.push_back(it.e);
    if (!isStringLiteral(it.e)) constant = false;
  }
  if (constant) {
    std::string text;
    for (HExprId p : parts) text += literalText(p);
    return stringImm(text, n);
  }
  std::string fmt;
  for (size_t k = 0; k < parts.size(); ++k) fmt += "%s";
  ScratchVec<uint32_t> ids{stringImm(fmt, n).v};
  for (HExprId p : parts) ids.push_back(p.v);
  return callOf(Builtin::SFormat, Type::String, ids, n);
}

// Bits side by side, however many: two halves joined, so that many parts make no deep expression.
HExprId Analyzer::joined(std::span<const Bits> parts, uint32_t total, NodeId n) {
  if (total <= 64) return joinBits(parts, total, n);
  if (parts.size() == 1) return widened(parts[0].e, total);
  const size_t half = parts.size() / 2;
  uint32_t right = 0;
  for (const Bits& b : parts.subspan(half)) right += b.width;
  const HExprId x = widened(joined(parts.first(half), total - right, n), total),
                y = widened(joined(parts.subspan(half), right, n), total);
  const HExprId up = withShape(add(HOp::Shl, Type::Long, x.v, longConst(right, kLongShape, n).v, n), total);
  return withShape(add(HOp::BitOr, Type::Long, up.v, y.v, n), total);
}

HExprId Analyzer::joinBits(std::span<const Bits> parts, uint32_t total, NodeId n) {
  HExprId acc;
  if (total > 32) {
    for (const Bits& b : parts) {
      HExprId x = b.e;
      if (b.width == 0) {  // evaluated for its effect, no bits
        x = heldBits(add(HOp::BitAnd, Type::Integer, toInt(x).v, intImm(0, n).v, n));
      } else {
        x = heldBits(m_.type(x) == Type::Long ? x : toInt(x));
        if (b.width < 64) x = norm(x, b.width);
        if (acc.valid())
          acc = b.width >= 64 ? longConst(0, 64, n)
                              : fold(add(HOp::Shl, Type::Long, acc.v, longConst(b.width, kLongShape, n).v, n));
      }
      acc = acc.valid() ? fold(add(HOp::BitOr, Type::Long, acc.v, x.v, n)) : x;
    }
    return norm(acc, total);
  }
  for (const Bits& b : parts) {
    HExprId x = toInt(b.e);
    if (b.width == 0) {  // evaluated for its effect, no bits
      x = add(HOp::BitAnd, Type::Integer, x.v, intImm(0, n).v, n);
      acc = acc.valid() ? add(HOp::BitOr, Type::Integer, acc.v, x.v, n) : x;
      continue;
    }
    if (b.width < 32)
      x = add(HOp::BitAnd, Type::Integer, x.v, intImm(static_cast<int32_t>((uint32_t(1) << b.width) - 1), n).v, n);
    if (!acc.valid() || b.width >= 32)
      acc = x;
    else
      acc = add(HOp::BitOr, Type::Integer,
                add(HOp::Mul, Type::Integer, acc.v, intImm(static_cast<int32_t>(uint32_t(1) << b.width), n).v, n).v,
                x.v, n);
  }
  if (total == 0) return acc;
  if (total >= 32 && m_.op(acc) != HOp::BitOr)
    acc = add(HOp::BitOr, Type::Integer, acc.v, intImm(0, n).v, n);  // `{i}`: an unsigned number, `i` stays what it is
  return sizedResult(acc, total, false);
}

// `four`: gets the planes of an operand of `===`.
HExprId Analyzer::concatExpr(NodeId n, Ctx& c, Planes* four) {
  ScratchVec<CatItem> items;
  if (!catItems(n, c, items)) return errorExpr(n);
  return joinItems(items, n, four);
}

HExprId Analyzer::joinItems(const ScratchVec<CatItem>& items, NodeId n, Planes* four, uint32_t* width) {
  bool anyString = false, anyInteger = false, anyBits = false;
  for (const CatItem& it : items) {
    if (!it.e.valid() || it.noBits) continue;
    anyBits = true;
    if (m_.type(it.e) == Type::String && !isStringLiteral(it.e))
      anyString = true;
    else if (m_.type(it.e) != Type::String)
      anyInteger = true;
  }
  if (!anyBits) {
    concatError(n, "a concatenation of nothing but zero replications has no bits", "size zero");
    return errorExpr(n);
  }
  if (anyString || !anyInteger) {  // a string (string literals alone fold to one literal)
    if (!anyString) {              // literals alone: an empty literal is one zero byte in the bits (1364 3.6)
      std::string text;
      size_t count = 0;
      for (const CatItem& it : items)
        if (it.e.valid() && !it.noBits) ++count;
      for (const CatItem& it : items) {
        if (!it.e.valid() || it.noBits) continue;
        std::string_view t = literalText(it.e);
        text += t.empty() && count > 1 ? std::string_view("\0", 1) : t;
      }
      return stringImm(text, n);
    }
    return stringCat(items, n);
  }
  // Integer bits.
  ScratchVec<Bits> bits, unknown;
  bool constant = true;
  for (const CatItem& it : items) {
    if (!it.e.valid()) continue;
    HExprId e = it.e;
    if (it.noBits) {
      if (m_.type(e) == Type::Real) {
        concatError(it.node, "a real value is not an operand of a concatenation", "a real");
        return errorExpr(n);
      }
      bits.push_back(Bits{e, 0});
      constant = false;
      continue;
    }
    if (it.width) {
      bits.push_back(Bits{e, it.width});
      unknown.push_back(Bits{it.xz.valid() ? it.xz : intImm(0, n), it.width});
      constant = false;
      continue;
    }
    NodeKind k = ast_.kind(it.node);
    if (m_.type(e) == Type::Real) {
      concatError(it.node, "a real value is not an operand of a concatenation", "a real");
      return errorExpr(n);
    }
    if (m_.type(e) == Type::String) {
      if (!isStringLiteral(e)) {
        concatError(it.node, "a string variable is not an operand of an integer concatenation", "a string");
        return errorExpr(n);
      }
      size_t len = literalText(e).size();
      bits.push_back(Bits{literalAsInt(e), static_cast<uint32_t>(8 * std::max<size_t>(len, 1))});
      unknown.push_back(Bits{intImm(0, n), bits.back().width});
      continue;
    }
    uint32_t width = 32;
    if (m_.op(e) == HOp::IntImm && m_.b(e) != 0)
      width = widthOf(shapeOf(e));
    else if (k == NodeKind::IntLit || k == NodeKind::BasedLit ||
             (m_.op(e) == HOp::Const && m_.type(e) == Type::Integer) || m_.op(e) == HOp::IntImm) {
      concatError(it.node, "an unsized constant is not an operand of a concatenation", "give it a size, as in 8'd1");
      return errorExpr(n);
    } else if (auto w = mixedWidth_.find(e.v);
               w != mixedWidth_.end()) {  // a discrete value, as wide as its declaration
      if (w->second == 0) {
        concatError(it.node,
                    "the width of a discrete value read by a hierarchical name depends on a parameter of its module",
                    "select the bits meant");
        return errorExpr(n);
      }
      width = w->second;
    } else if (integral(e))
      width = widthOf(shapeOf(e));  // a comparison is one bit, a select or a concatenation as wide as it says
    if (!isConstant(e) || usesParam(e)) constant = false;
    bits.push_back(Bits{e, width});
    unknown.push_back(Bits{intImm(0, n), width});
  }
  uint64_t total = 0;
  for (const Bits& b : bits) total += b.width;
  if (total > kMostBits) return tooManyBits(n, total);
  const uint32_t all = static_cast<uint32_t>(total);
  if (width) *width = all;
  if (constant && total <= 64) {
    uint64_t acc = 0;
    for (const Bits& b : bits) {
      auto v = quietConst(b.e);
      if (!v || !v->isNumeric()) return errorExpr(n);
      uint64_t x = static_cast<uint64_t>(v->i);
      acc = b.width >= 64 ? x : (acc << b.width) | (x & ((uint64_t(1) << b.width) - 1));
    }
    if (all > 32) return longConst(static_cast<int64_t>(acc), all, n);
    return sizedLiteral(static_cast<uint32_t>(all < 32 ? acc & ((uint64_t(1) << all) - 1) : acc), all, n);
  }
  if (four) {
    four->width = all;
    four->b = joined(unknown, all, n);
  }
  return joined(bits, all, n);
}

HExprId Analyzer::tooManyBits(NodeId n, uint64_t bits) {
  c_.diags.report(DiagId::Unimplemented, span(n))
      .arg("an integer of " + std::to_string(bits) + " bits")
      .label("at most " + std::to_string(kMostBits) + " are held");
  return errorExpr(n);
}

}  // namespace vams::sema
