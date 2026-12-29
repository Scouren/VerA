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
  if (op == HOp::LongNorm) return actsWhenEvaluated(HExprId(m_.a(e)));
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
  if (ast_.kind(n) == NodeKind::Concat) {
    bool ok = true;
    for (uint32_t ch : ast_.list(n)) {
      NodeId cn = unwrap(NodeId(ch));
      if (ast_.kind(cn) == NodeKind::Concat || ast_.kind(cn) == NodeKind::Replicate) {
        ok = catItems(cn, c, out) && ok;
        continue;
      }
      if (c.fourState && fourStateOperand(cn)) {
        Planes p = planes(cn, c);
        if (!p.ok)
          ok = false;
        else
          out.push_back(CatItem{p.a, cn, false, p.b, p.width});
        continue;
      }
      Ctx plain = c;
      plain.fourState = plain.lowBits = plain.wide = false;
      HExprId e = expr(cn, plain);
      if (isError(e))
        ok = false;
      else
        out.push_back(CatItem{e, cn});
    }
    return ok;
  }
  // Replicate: lhs = count, rhs = Concat
  Ctx plain = c;
  plain.fourState = plain.lowBits = plain.wide = false;
  HExprId count = expr(ast_.lhsNode(n), plain);
  ScratchVec<CatItem> inner;
  bool ok = catItems(ast_.rhsNode(n), c, inner);
  if (isError(count) || !ok) return false;
  if (!numeric(count)) return false;
  if (auto v = quietConst(count); v && v->isNumeric() && !usesParam(count)) {
    const int64_t k = v->type == Type::Real ? realToInt64(v->r) : v->i;  // LRM 4.2.1.1
    if (k < 0) {
      concatError(ast_.lhsNode(n), "a replication count is not negative (it is " + std::to_string(k) + ")",
                  "the count");
      return false;
    }
    if (k > 1'000'000 || static_cast<size_t>(k) * inner.size() > 1'000'000) {
      concatError(ast_.lhsNode(n), "a replication of more than 1000000 operands", "the count");
      return false;
    }
    if (k > 1 && !c.fourState && std::ranges::any_of(inner, [&](const CatItem& it) {
          return it.e.valid() && !it.noBits && m_.type(it.e) != Type::String && actsWhenEvaluated(it.e);
        })) {
      // The operands are evaluated once (IEEE 1364-2005 5.1.14): side by side, times the number with a 1 where each copy starts.
      uint32_t w = 0;
      const HExprId once = joinItems(inner, n, true, nullptr, &w);
      if (isError(once)) return false;
      const uint64_t total = static_cast<uint64_t>(w) * static_cast<uint64_t>(k);
      if (total > 64 && !c.lowBits) return tooManyBits(n, total), false;
      uint64_t copies = 0;
      for (uint64_t at = 0, j = 0; j < static_cast<uint64_t>(k) && at < 64; ++j, at += w) copies |= uint64_t(1) << at;
      const uint32_t shape = total > 32 ? 64 : 32;
      const HExprId value =
          shape == 64 ? longOp(HOp::Mul, unsignedBits(once), longConst(static_cast<int64_t>(copies), 64, n), n)
                      : add(HOp::Mul, Type::Integer, once.v, intImm(static_cast<int32_t>(copies), n).v, n);
      out.push_back(CatItem{value, n, false, {}, static_cast<uint32_t>(std::min<uint64_t>(total, 0xffff))});
      return true;
    }
    for (int64_t j = 0; j < k; ++j) out.insert(out.end(), inner.begin(), inner.end());
    if (k == 0) {  // a zero replication: no bits, but it was written, and its operands are evaluated once
      // Of a string that is no literal: the empty string (LRM 3.3, Table 3-3).
      for (const CatItem& it : inner)
        if (it.e.valid() && m_.type(it.e) == Type::String && !isStringLiteral(it.e)) {
          HExprId s = stringCat(inner, n);
          if (isError(s)) return false;
          HExprId none = add(HOp::Const, Type::Integer, c_.pool.getInt(0).v, 0, n);
          uint32_t x = static_cast<uint32_t>(m_.extra.size());
          m_.extra.push_back(2);
          m_.extra.push_back(s.v);
          m_.extra.push_back(none.v);
          out.push_back(CatItem{add(HOp::Call, Type::String, static_cast<uint32_t>(Builtin::StrRepeat), x, n), n});
          return true;
        }
      out.push_back(CatItem{HExprId(), n});
      for (const CatItem& it : inner)
        if (it.e.valid() && m_.type(it.e) != Type::String && !isConstant(it.e))
          out.push_back(CatItem{it.e, it.node, true});
    }
    return true;
  }
  // A count known only at run time (or set by a parameter): strings only.
  if (m_.type(count) != Type::Integer) {
    concatError(ast_.lhsNode(n), "a replication count known only during simulation is an integer", "a real count here");
    return false;
  }
  for (const CatItem& it : inner)
    if (it.e.valid() && m_.type(it.e) != Type::String) {
      concatError(n, "the count of an integer replication is a constant", "known only during simulation");
      return false;
    }
  HExprId s = stringCat(inner, n);
  if (isError(s)) return false;
  uint32_t x = static_cast<uint32_t>(m_.extra.size());
  m_.extra.push_back(2);
  m_.extra.push_back(s.v);
  m_.extra.push_back(count.v);
  out.push_back(CatItem{add(HOp::Call, Type::String, static_cast<uint32_t>(Builtin::StrRepeat), x, n), n});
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
    for (HExprId p : parts) text += c_.strings.str(c_.pool.value(InternId(m_.a(p))).s);
    return add(HOp::Const, Type::String, c_.pool.getString(c_.strings.intern(text)).v, 0, n);
  }
  std::string fmt;
  for (size_t k = 0; k < parts.size(); ++k) fmt += "%s";
  uint32_t x = static_cast<uint32_t>(m_.extra.size());
  m_.extra.push_back(static_cast<uint32_t>(parts.size() + 1));
  m_.extra.push_back(add(HOp::Const, Type::String, c_.pool.getString(c_.strings.intern(fmt)).v, 0, n).v);
  for (HExprId p : parts) m_.extra.push_back(p.v);
  return add(HOp::Call, Type::String, static_cast<uint32_t>(Builtin::SFormat), x, n);
}

HExprId Analyzer::joinBits(const ScratchVec<Bits>& parts, uint64_t total, NodeId n) {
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
    return norm(acc, static_cast<uint32_t>(std::min<uint64_t>(total, 64)));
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
  return sizedResult(acc, static_cast<uint32_t>(total), false);
}

// `four`: gets the planes of an operand of `===`.
HExprId Analyzer::concatExpr(NodeId n, Ctx& c, Planes* four) {
  ScratchVec<CatItem> items;
  if (!catItems(n, c, items)) return errorExpr(n);
  return joinItems(items, n, c.lowBits, four, nullptr, c.wide);
}

HExprId Analyzer::joinItems(const ScratchVec<CatItem>& items, NodeId n, bool lowBits, Planes* four, uint32_t* width,
                            bool wide) {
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
        std::string_view t = c_.strings.str(c_.pool.value(InternId(m_.a(it.e))).s);
        text += t.empty() && count > 1 ? std::string_view("\0", 1) : t;
      }
      return add(HOp::Const, Type::String, c_.pool.getString(c_.strings.intern(text)).v, 0, n);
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
      size_t len = c_.strings.str(c_.pool.value(InternId(m_.a(e))).s).size();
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
      width = std::min<uint32_t>(widthOf(shapeOf(e)),
                                 64);  // a comparison is one bit, a select or a concatenation as wide as it says
    if (!isConstant(e) || usesParam(e)) constant = false;
    bits.push_back(Bits{e, width});
    unknown.push_back(Bits{intImm(0, n), width});
  }
  uint64_t total = 0;
  for (const Bits& b : bits) total += b.width;
  if (total > 64 && wide && !four && std::ranges::all_of(bits, [](const Bits& b) { return b.width != 0; }))
    return wideJoin(bits, total, n);
  if (constant) {
    uint64_t acc = 0;
    bool lost = false;  // a 1 beyond bit 63
    for (const Bits& b : bits) {
      auto v = quietConst(b.e);
      if (!v || !v->isNumeric()) return errorExpr(n);
      uint64_t x = static_cast<uint64_t>(v->i);
      lost = lost || (b.width >= 64 ? acc != 0 : b.width && acc >> (64 - b.width) != 0);
      acc = b.width >= 64 ? x : (acc << b.width) | (x & ((uint64_t(1) << b.width) - 1));
    }
    if (width) *width = static_cast<uint32_t>(total);
    if (total > 64 && !lowBits && (lost || acc >> 63)) return tooManyBits(n, total);
    if (total > 32 && !(lowBits && total > 64))
      return longConst(static_cast<int64_t>(acc), static_cast<uint32_t>(std::min<uint64_t>(total, 0xffff)), n);
    uint32_t w = static_cast<uint32_t>(std::min<uint64_t>(total, 32));
    uint32_t value = static_cast<uint32_t>(w < 32 ? acc & ((uint64_t(1) << w) - 1) : acc);
    return sizedLiteral(value, w, n);
  }
  if (four) {
    if (total > 64) {
      concatError(
          n, "a four-state value of " + std::to_string(total) + " bits in an analog block: at most 64 are compared",
          "compare it in parts");
      return errorExpr(n);
    }
    four->width = static_cast<uint32_t>(total);
    four->b = joinBits(unknown, total, n);
  }
  if (width) *width = static_cast<uint32_t>(std::min<uint64_t>(total, 0xffff));
  if (total > 64 && !lowBits) return tooManyBits(n, total);
  return joinBits(bits, total, n);
}

HExprId Analyzer::wideValue(ScratchVec<HExprId> pieces, NodeId n) {
  HExprId sum;
  for (HExprId piece : pieces | std::views::reverse) {
    const HExprId x = fold(add(HOp::Cvt, Type::Real, piece.v, 0, n));
    sum =
        sum.valid()
            ? fold(add(HOp::Add, Type::Real, add(HOp::Mul, Type::Real, sum.v, realImm(4294967296.0, n).v, n).v, x.v, n))
            : x;
  }
  wide_.emplace(sum.v, std::move(pieces));
  return sum;
}

HExprId Analyzer::wideJoin(const ScratchVec<Bits>& parts, uint64_t total, NodeId n) {
  ScratchVec<HExprId> pieces;
  auto bin = [&](HOp op, HExprId x, HExprId y) {
    return fold(add(op, Type::Long, x.v, y.v, n));
  };
  auto number = [&](int64_t v) {
    return longConst(v, kLongShape, n);
  };
  for (uint64_t low = 0; low < total; low += 32) {
    HExprId piece;
    uint64_t at = 0;  // of the part, from the right
    for (const Bits& part : parts | std::views::reverse) {
      const uint64_t from = std::exchange(at, at + part.width);
      if (from >= low + 32 || at <= low) continue;
      HExprId x = heldBits(m_.type(part.e) == Type::Long ? part.e : toInt(part.e));
      if (part.width < 64) x = norm(x, part.width);
      x = from >= low ? bin(HOp::Shl, x, number(static_cast<int64_t>(from - low)))
                      : bin(HOp::Shr, x, number(static_cast<int64_t>(low - from)));
      x = bin(HOp::BitAnd, x, number(0xffffffff));
      piece = piece.valid() ? bin(HOp::BitOr, piece, x) : x;
    }
    pieces.push_back(piece);
  }
  return wideValue(std::move(pieces), n);
}

// A binary operation with an operand of that kind: a comparison and a logical operation, exact; with a real,
// the real operation (the operand's value). Invalid: go on with the operands as they are.
HExprId Analyzer::wideBinary(HOp op, HExprId l, HExprId r, NodeId n) {
  auto wl = wide_.find(l.v), wr = wide_.find(r.v);
  if (wl == wide_.end() && wr == wide_.end()) return HExprId();
  auto unsupported = [&] {
    return tooManyBits(n, 32 * (wl != wide_.end() ? wl->second.size() : wr->second.size()));
  };
  auto bin = [&](HOp o, HExprId x, HExprId y) {
    return fold(add(o, Type::Long, x.v, y.v, n));
  };
  auto truth = [&](HExprId e) {
    auto w = wide_.find(e.v);
    if (w == wide_.end()) return truthOf(e);
    HExprId any = w->second[0];
    for (HExprId piece : w->second) any = bin(HOp::BitOr, any, piece);
    return truthOf(any);
  };
  if (op == HOp::LogAnd || op == HOp::LogOr) return add(op, Type::Integer, truth(l).v, truth(r).v, n);
  const HExprId other = wl == wide_.end() ? l : wr == wide_.end() ? r : HExprId();
  if (other.valid() && m_.type(other) == Type::Real) return HExprId();
  if (!isComparison(op) || (other.valid() && !integral(other))) return unsupported();
  auto pieces = [&](HExprId e, auto w) {
    if (w != wide_.end()) return w->second;
    const HExprId x = inContext(e, 64);
    return ScratchVec<HExprId>{bin(HOp::BitAnd, x, longConst(0xffffffff, kLongShape, n)),
                               bin(HOp::Shr, x, longConst(32, kLongShape, n))};
  };
  ScratchVec<HExprId> x = pieces(l, wl), y = pieces(r, wr);
  while (x.size() < y.size()) x.push_back(longConst(0, kLongShape, n));
  while (y.size() < x.size()) y.push_back(longConst(0, kLongShape, n));
  const bool equality = op == HOp::CmpEq || op == HOp::CmpNe;
  HExprId so = bin(equality ? HOp::CmpEq : op, x[0], y[0]);  // of the pieces up to here
  for (size_t k = 1; k < x.size(); ++k) {
    const HExprId same = bin(HOp::CmpEq, x[k], y[k]);
    so = bin(HOp::BitAnd, same, so);
    if (!equality)
      so = bin(HOp::BitOr, bin(op == HOp::CmpLt || op == HOp::CmpLe ? HOp::CmpLt : HOp::CmpGt, x[k], y[k]), so);
  }
  if (op == HOp::CmpNe) so = fold(add(HOp::LogNot, Type::Long, so.v, 0, n));
  return add(HOp::Cvt, Type::Integer, so.v, 0, n);
}

HExprId Analyzer::tooManyBits(NodeId n, uint64_t bits) {  // never cut silently
  c_.diags.report(DiagId::Unimplemented, span(n))
      .arg("a concatenation of " + std::to_string(bits) + " bits in an analog expression")
      .label(
          "at most 64 are held here (all of them where it is assigned to an integer variable, which takes the low "
          "32)");
  return errorExpr(n);
}

}  // namespace vams::sema
