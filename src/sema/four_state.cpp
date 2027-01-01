// Four-state values in analog code (LRM 7.3.2): literals with x and z digits and discrete values, in `===`, `!==`,
// `case`, `casex` and `casez`. A four-state operand is two planes of bits (Planes).
//
// A discrete value in the analog program of a mixed design (src/mixed/split.cpp, struct Read) is a KnownBits call of
// its two planes: a, the bits that are 1 or x, and b, those that are x or z. Its value is a (a solution that uses
// it with any bit in b is an error).
#include "analyzer.h"

#include <algorithm>

namespace vams::sema {

// A sized or based literal (LRM 2.6.1, IEEE 1364 3.5.1). Its x or z digit is as many bits as the base's digit (one decimal digit: every
// bit); a leftmost x or z digit pads the literal's width with x or z. False: not a literal of that kind, or one of no or too many bits.
bool Analyzer::literalBits(NodeId n, LiteralBits& out) {
  n = unwrap(n);
  const NodeKind k = ast_.kind(n);
  if (k != NodeKind::SizedLit && k != NodeKind::BasedLit) return false;
  const std::string_view lit = text(ast_.mainToken(n));
  size_t at = lit.find('\'');
  if (at == std::string_view::npos) return false;
  ++at;
  out = LiteralBits{};
  out.isSigned = at < lit.size() && (lit[at] == 's' || lit[at] == 'S');
  if (out.isSigned) ++at;
  if (at >= lit.size()) return false;
  const char base = static_cast<char>(lit[at] | 0x20);
  const uint32_t each = base == 'h' ? 4 : base == 'o' ? 3 : base == 'b' ? 1 : 0;
  if (each == 0 && base != 'd') return false;
  if (k == NodeKind::SizedLit) {
    out.width = 0;
    for (char ch : text(ast_.lhs(n)))
      if (ch >= '0' && ch <= '9' && out.width <= kMostBits)
        out.width = out.width * 10 + static_cast<uint32_t>(ch - '0');
  }
  if (out.width == 0 || out.width > kMostBits) return false;
  std::string digits;
  for (++at; at < lit.size(); ++at)
    if (lit[at] != '_' && lit[at] != ' ' && lit[at] != '\t') digits += static_cast<char>(lit[at] | 0x20);
  if (digits.empty()) return false;
  out.ones.assign((out.width + 31) / 32, 0);
  out.unknown = out.ones;
  auto put = [&](uint32_t from, uint32_t count, bool one, bool unknown) {
    for (uint32_t bit = from; bit < std::min(from + count, out.width); ++bit) {
      out.ones[bit / 32] |= uint32_t(one) << (bit % 32);
      out.unknown[bit / 32] |= uint32_t(unknown) << (bit % 32);
    }
  };
  auto isZ = [](char ch) {
    return ch == 'z' || ch == '?';
  };
  uint32_t used = 0;
  for (size_t left = digits.size(); left-- > 0 && used < out.width; used += each) {
    const char ch = digits[left];
    if (ch == 'x' || isZ(ch)) {
      out.xz = true;
      put(used, each ? each : out.width, ch == 'x', true);
      if (each == 0) return digits.size() == 1;
      continue;
    }
    const uint32_t digit = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : 99;
    if (digit >= (each ? 1u << each : 10u)) return false;
    if (each == 0) break;
    for (uint32_t bit = 0; bit < each; ++bit) put(used + bit, 1, digit >> bit & 1, false);
  }
  if (each == 0) {
    for (char ch : digits) {
      if (ch < '0' || ch > '9') return false;
      uint64_t carry = static_cast<uint64_t>(ch - '0');
      for (uint32_t& piece : out.ones)
        carry += uint64_t(piece) * 10, piece = static_cast<uint32_t>(carry), carry >>= 32;
    }
    if (out.width % 32) out.ones.back() &= lowMask(out.width % 32);
  } else if (used < out.width && (digits[0] == 'x' || isZ(digits[0]))) {
    put(used, out.width - used, digits[0] == 'x', true);
  }
  return true;
}

// `===` / `!==` with a literal that has x or z digits (LRM 7.3.2, the analog use of a
// four-state value): the planes compared bit for bit, the operands extended to the wider
// width. Against anything but a literal (two-state in an analog block) it is never equal.
// Invalid: no such literal.
HExprId Analyzer::fourStateCaseEquality(TK tok, NodeId n, Ctx& c) {
  LiteralBits l, r;
  const bool litL = literalBits(ast_.lhsNode(n), l), litR = literalBits(ast_.rhsNode(n), r);
  if (!(litL && l.xz) && !(litR && r.xz)) return HExprId();
  bool equal = false;
  if (litL && litR) {
    const uint32_t width = std::max(l.width, r.width);
    auto bit = [&](const LiteralBits& of, const ScratchVec<uint32_t>& plane, uint32_t k) {
      if (k >= of.width && !(l.isSigned && r.isSigned)) return 0u;
      k = std::min(k, of.width - 1);
      return plane[k / 32] >> (k % 32) & 1;
    };
    equal = true;
    for (uint32_t k = 0; k < width; ++k)
      equal = equal && bit(l, l.ones, k) == bit(r, r.ones, k) && bit(l, l.unknown, k) == bit(r, r.unknown, k);
  } else {
    HExprId other = expr(litL ? ast_.rhsNode(n) : ast_.lhsNode(n), c);  // checked, never equal
    if (isError(other)) return other;
  }
  return intImm((tok == TK::CaseEq) == equal ? 1 : 0, n);
}

// ---- four-state comparisons of discrete values (LRM 7.3.2) ----
bool Analyzer::mixedRead(std::string_view name) {
  return name == "$mx$known" || name == "$mx$bit" || name == "$mx$word";
}

// `n`, an operand, is or concatenates a discrete value (`literals`: or a literal with x or z digits).
bool Analyzer::fourStateOperand(NodeId n, bool literals) {
  n = unwrap(n);
  switch (ast_.kind(n)) {
    case NodeKind::Call: return mixedRead(text(ast_.mainToken(n)));
    case NodeKind::SizedLit:
    case NodeKind::BasedLit: {
      LiteralBits bits;
      return literals && literalBits(n, bits) && bits.xz;
    }
    case NodeKind::Concat:
      return std::ranges::any_of(ast_.list(n), [&](uint32_t ch) { return fourStateOperand(NodeId(ch), literals); });
    case NodeKind::Replicate: return fourStateOperand(ast_.rhsNode(n), literals);
    default: return false;
  }
}

bool Analyzer::readsFourState(NodeId n) {
  n = unwrap(n);
  return fourStateOperand(n, ast_.kind(n) == NodeKind::Concat || ast_.kind(n) == NodeKind::Replicate);
}

// A bit pattern (planeOp): up to 32 bits without a sign.
HExprId Analyzer::patternConst(std::span<const uint32_t> bits, uint32_t shape, NodeId n) {
  return bitsConst(bits, widthOf(shape) <= 32 ? widthOf(shape) : shape, n);
}

Analyzer::Planes Analyzer::planes(NodeId n, Ctx& c0) {
  n = unwrap(n);
  Ctx c = c0;
  c.fourState = true;
  Planes p;
  if (LiteralBits bits; literalBits(n, bits)) {
    p.width = bits.width;
    p.isSigned = bits.isSigned;
    p.a = patternConst(bits.ones, bits.shape(), n);
    if (bits.xz) p.b = patternConst(bits.unknown, bits.shape(), n);
    p.literal = p.ok = true;
    return p;
  }
  const NodeKind k = ast_.kind(n);
  if ((k == NodeKind::Concat || k == NodeKind::Replicate) && fourStateOperand(n)) {
    p.a = concatExpr(n, c, &p);
    p.ok = !isError(p.a);
    return p;
  }
  if (!fourStateOperand(n)) c.fourState = false;
  HExprId e = expr(n, c);
  if (isError(e)) return p;
  if (m_.type(e) == Type::Real) {  // LRM 4.2.1, table 4-3: not for real operands
    c_.diags.report(DiagId::SemaTypeMismatch, span(n))
        .arg("an integer")
        .arg("a real")
        .label("case equality does not take real operands");
    return p;
  }
  e = literalAsInt(e);
  if (!numeric(e)) return p;
  p.ok = true;
  p.isSigned = isSignedShape(shapeOf(e));
  p.width = widthOf(shapeOf(e));
  p.a = e;
  if (c.fourState && isKnownBits(e)) {
    p.a = HExprId(m_.extra[m_.b(e) + 1]);
    p.b = HExprId(m_.extra[m_.b(e) + 2]);
    if (auto w = mixedWidth_.find(e.v); w != mixedWidth_.end()) {
      p.isSigned = false;
      if (w->second) p.width = w->second;
      if (w->second == 0 && c0.fourState) {  // in a concatenation
        concatError(n, "the width of a discrete value read by a hierarchical name depends on a parameter of its module",
                    "select the bits meant");
        p.ok = false;
      }
    }
  }
  return p;
}

// Both operands signed: the shorter, a literal, is extended with its sign, x or z (IEEE 1364-2005 5.5.2).
void Analyzer::extendLiterals(Planes& x, Planes& y) {
  if (!x.isSigned || !y.isSigned) return;
  const uint32_t w = std::max(x.width, y.width);
  for (Planes* p : {&x, &y}) {
    if (!p->literal || p->width >= w) continue;
    const NodeId n = m_.nodeOf(p->a);
    auto wide = [&](HExprId e) {
      const HExprId x = widened(widened(e, p->width | kSignedShape), w | kSignedShape);
      return w > 32 ? x : sizedLiteral(static_cast<uint32_t>(quietConst(x)->i) & lowMask(w), w, n);
    };
    p->a = wide(p->a);
    if (p->b.valid()) p->b = wide(p->b);
    p->width = w;
  }
}

// `==`, `&`, `|` or `^` of two planes: up to 32 bits of the patterns as they are.
HExprId Analyzer::planeOp(TK op, HExprId x, HExprId y, NodeId n) {
  if (m_.type(x) == Type::Long || m_.type(y) == Type::Long)
    return op == TK::EqEq ? compared(HOp::CmpEq, x, y, n) : integerExpr({op, x, y}, n);
  return add(kBinaryHops[idx(op)], Type::Integer, x.v, y.v, n);
}

// `~`, for operands of up to `width` bits.
HExprId Analyzer::planeNot(HExprId x, uint32_t width, NodeId n) {
  if (width > 64)
    return withShape(add(HOp::BitNot, Type::Long, widened(norm(longValue(x), widthOf(shapeOf(x))), width).v, 0, n),
                     width);
  return m_.type(x) == Type::Long ? norm(add(HOp::BitNot, Type::Long, x.v, 0, n), 64)
                                  : add(HOp::BitNot, Type::Integer, x.v, 0, n);
}

HExprId Analyzer::planesEqual(bool equalWanted, NodeId n, Ctx& c) {
  Planes l = planes(ast_.lhsNode(n), c), r = planes(ast_.rhsNode(n), c);
  if (!l.ok || !r.ok) return errorExpr(n);
  extendLiterals(l, r);
  const HExprId zero = intImm(0, n);
  HExprId e = planeOp(TK::EqEq, l.a, r.a, n);
  if (l.b.valid() || r.b.valid())
    e = add(HOp::LogAnd, Type::Integer, e.v, planeOp(TK::EqEq, l.b.valid() ? l.b : zero, r.b.valid() ? r.b : zero, n).v,
            n);
  return equalWanted ? e : add(HOp::LogNot, Type::Integer, e.v, 0, n);
}

// A `case` over a discrete value, or one of its labels is, or has x or z digits that `casez` and `casex` do not leave out.
bool Analyzer::fourStateCase(std::span<const uint32_t> parts, TK caseKind) {
  if (readsFourState(NodeId(parts[0]))) return true;
  for (uint32_t it : parts.subspan(1)) {
    const NodeId item = unwrap(NodeId(it));
    if (ast_.kind(item) != NodeKind::CaseItem) continue;
    std::span<const uint32_t> labels = ast_.list(item);
    for (size_t k = 0; k + 1 < labels.size(); ++k) {
      LiteralBits label;
      if (readsFourState(NodeId(labels[k]))) return true;
      if (fourStateOperand(NodeId(labels[k])) &&
          !(caseKind != TK::KwCase && wildcardLabel(NodeId(labels[k]), caseKind == TK::KwCasex, label)))
        return true;
    }
  }
  return false;
}

// IEEE 1364-2005 9.5, 9.5.1: the labels in their order; bits that are z (casez), or x or z (casex), on
// either side are not compared.
HStmtId Analyzer::planesCase(NodeId n, TK caseKind, Ctx& c) {
  std::span<const uint32_t> parts = ast_.list(n);
  Planes sel = planes(NodeId(parts[0]), c);
  bool bad = !sel.ok;
  ScratchVec<uint32_t> before;  // the selector is evaluated once
  if (!bad) sel.a = kept(sel.a, before, n, c.function);
  if (!bad && sel.b.valid()) sel.b = kept(sel.b, before, n, c.function);
  Ctx inner = c;
  ++inner.condDepth;
  inner.condTok = ast_.mainToken(n);
  struct Arm {
    HExprId cond;
    HStmtId body;
  };
  ScratchVec<Arm> arms;
  uint32_t chain = kNone32;
  bool haveDefault = false;
  const HExprId zero = intImm(0, n);
  for (uint32_t it : parts.subspan(1)) {
    const NodeId item = unwrap(NodeId(it));
    if (ast_.kind(item) == NodeKind::CaseDefault) {
      if (haveDefault) {  // LRM 5.8.3: at most one default
        c_.diags.report(DiagId::SemaCaseDefault, span(item)).label("a second `default`");
        bad = true;
      }
      haveDefault = true;
      chain = stmt(ast_.lhsNode(item), inner).v;
      continue;
    }
    if (ast_.kind(item) != NodeKind::CaseItem) continue;
    std::span<const uint32_t> labels = ast_.list(item);
    HExprId cond;
    for (size_t k = 0; k + 1 < labels.size(); ++k) {
      const NodeId at(labels[k]);
      Planes lab = planes(at, c), s = sel;
      if (!lab.ok) bad = true;
      if (bad) continue;
      extendLiterals(s, lab);
      const HExprId sb = s.b.valid() ? s.b : zero, lb = lab.b.valid() ? lab.b : zero;
      HExprId differ = planeOp(TK::Caret, s.a, lab.a, at);
      if (s.b.valid() || lab.b.valid()) differ = planeOp(TK::Pipe, differ, planeOp(TK::Caret, sb, lb, at), at);
      const uint32_t bits = std::max(s.width, lab.width);
      for (int side = 0; caseKind != TK::KwCase && side < 2; ++side) {  // what is not compared
        const HExprId b = side ? lab.b : s.b, a = side ? lab.a : s.a;
        if (!b.valid()) continue;
        differ = planeOp(
            TK::Amp, differ,
            planeNot(caseKind == TK::KwCasex ? b : planeOp(TK::Amp, b, planeNot(a, bits, at), at), bits, at), at);
      }
      const HExprId eq = planeOp(TK::EqEq, differ, zero, at);
      cond = cond.valid() ? add(HOp::LogOr, Type::Integer, cond.v, eq.v, at) : eq;
    }
    const HStmtId body = labels.empty() ? errorStmt(n) : stmt(NodeId(labels.back()), inner);
    if (cond.valid()) arms.push_back(Arm{cond, body});
  }
  if (bad) return errorStmt(n);
  for (size_t i = arms.size(); i-- > 0;) chain = addStmt(HStmtKind::If, arms[i].cond.v, arms[i].body.v, chain, n).v;
  if (chain != kNone32) before.push_back(chain);
  return blockOf(before, n);
}

HExprId Analyzer::selectWidth(NodeId n) {  // never a silent error: the statement around it would vanish
  c_.diags.report(DiagId::ConstNotConstant, span(n))
      .arg("the width of a part-select")
      .label("a select of a discrete value has a constant width (IEEE 1364-2005 5.2.1)");
  return errorExpr(n);
}

HExprId Analyzer::knownBits(HExprId a, HExprId b, uint32_t width, NodeId n) {
  if (isError(a) || isError(b)) return errorExpr(n);
  const HExprId e = callOf(Builtin::KnownBits, Type::Integer, {a.v, b.v}, n);
  if (width != 32) mixedWidth_[e.v] = width;
  return e;
}

bool Analyzer::isKnownBits(HExprId e) const {
  return m_.op(e) == HOp::Call && static_cast<Builtin>(m_.a(e)) == Builtin::KnownBits;
}

// The width that ends the arguments: the declared bounds, or 0 (not known).
uint32_t Analyzer::mixedWidthArg(std::span<const uint32_t> args, Ctx& c) {
  if (args.size() < 2) return 0;
  ConstValue l, r;
  if (!constValue(toInt(expr(NodeId(args[0]), c)), l) || !constValue(toInt(expr(NodeId(args[1]), c)), r)) return 0;
  return static_cast<uint32_t>(std::min<int64_t>(std::abs(l.i - r.i) + 1, 0xffff));
}

// `$mx$known(a, b, left, right)`, `$mx$known(a, b, 0)`.
HExprId Analyzer::mixedValue(NodeId n, Ctx& c) {
  std::span<const uint32_t> args = ast_.list(n);
  if (args.size() < 3) return selectWidth(n);
  const HExprId a = expr(NodeId(args[0]), c), b = expr(NodeId(args[1]), c);
  return knownBits(a, b, mixedWidthArg(args.subspan(2), c), n);
}

// An element of an array variable; of the cells `x$mxa` of a discrete array, with its x and z bits `x$mxb`.
HExprId Analyzer::cellElement(uint32_t var, HExprId index, NodeId n) {
  const HExprId value = add(HOp::VarIndex, m_.vars[var].type, var, index.v, n);
  std::string name(str(m_.vars[var].name));
  const size_t at = name.rfind("$mxa");
  if (at == std::string::npos || (at + 4 != name.size() && name.compare(at + 4, std::string::npos, "$1b") != 0))
    return value;
  name[at + 3] = 'b';
  const Symbol other = c_.strings.find(name);
  const Entity* e = other.valid() ? scope_.find(other) : nullptr;
  if (!e || e->kind != Entity::Var || !m_.vars[e->index].isArray) return value;
  m_.vars[e->index].read = true;
  return knownBits(value, add(HOp::VarIndex, Type::Integer, e->index, index.v, n), 0, n);
}

// `$mx$bit(low, count, width, a, b, ...)`: `count` bits from the offset `low` of a value of `width`
// bits, in pairs of cells of 31 bits each (a single pair: 32), or in two arrays of such cells.
// `$mx$word(count, width, a, b, ..., index..., low)`: the same of a word of an array; the cells are
// arrays with its dimensions (and one more for the pieces of 31 bits). `$mx$word(0, a, b, index...,
// left, right)`, `(..., 0)`: the whole word. A bit outside the value, and every bit of a word outside
// the array, is x (IEEE 1364-2005 5.2.1, 5.2.2).
HExprId Analyzer::mixedBits(NodeId n, bool isWord, Ctx& c0) {
  Ctx c = c0;
  c.fourState = false;
  std::span<const uint32_t> args = ast_.list(n);
  size_t at = 0;
  auto next = [&] {
    return at < args.size() ? toInt(expr(NodeId(args[at++]), c)) : errorExpr(n);
  };
  auto imm = [&](uint32_t v) {
    return intImm(static_cast<int32_t>(v), n);
  };
  MixedCells m;
  m.node = n;
  HExprId low = isWord ? HExprId() : next();
  const HExprId countExpr = next();
  ConstValue count;
  if ((!isWord && isError(low)) || !constValue(countExpr, count)) return selectWidth(n);
  if (count.i < (isWord ? 0 : 1) || count.i > 31) {
    c_.diags.report(DiagId::MixedRule, span(n))
        .arg("the analog context reads a discrete bit grouping of " + std::to_string(count.i) +
             " bits: 1 to 31 are legal (LRM 7.3.1, Table 7-1)");
    return errorExpr(n);
  }
  const bool wholeWord = isWord && count.i == 0;
  if (!wholeWord) m.width = next();
  if (!wholeWord && isError(m.width)) return errorExpr(n);
  for (; at < args.size() && ast_.kind(NodeId(args[at])) == NodeKind::Ident; ++at) {
    const Entity* e = scope_.find(sym(ast_.mainToken(NodeId(args[at]))));
    if (!e || e->kind != Entity::Var || str(m_.vars[e->index].name).find("$mx") == std::string::npos)
      break;  // an index
    m_.vars[e->index].read = true;
    m.cells.push_back(e->index);
  }
  if (m.cells.size() < 2 || m.cells.size() % 2 != 0) return selectWidth(n);
  m.pieces = !wholeWord && m.cells.size() == 2 && isPieces(m.cells[0]);
  HExprId inArray;  // the word is one of the array's
  if (isWord) {
    const size_t rank = m_.vars[m.cells[0]].dims.size() - m.pieces;
    for (size_t k = 0; k < rank; ++k) {
      m.word.push_back(next());
      if (isError(m.word.back())) return errorExpr(n);
    }
    inArray = guardWord(m);
  }
  auto inWord = [&](HExprId value, uint32_t bits) {  // x, all ones in both planes, for a word outside the array
    return inArray.valid() ? select(inArray, value, imm(lowMask(bits)), Type::Integer, n) : value;
  };
  if (wholeWord) {
    const uint32_t w = at + 1 < args.size() ? mixedWidthArg(args.subspan(at), c) : 0;
    const uint32_t bits = w == 0 ? 32 : w;
    const HExprId a = inWord(mixedCell(m, 0, {}), bits);
    return knownBits(a, inWord(mixedCell(m, 1, {}), bits), w, n);
  }
  if (isWord) low = next();
  if (isError(low)) return errorExpr(n);
  const uint32_t bits = static_cast<uint32_t>(count.i);
  const bool onePair = m.cells.size() == 2 && !m.pieces && !c0.fourState;
  const auto [a, b] = onePair ? cellBits(m, low, bits) : gatheredBits(m, low, bits);
  const HExprId ones = inWord(a, bits), unknown = inWord(b, bits);
  return knownBits(sizedResult(ones, bits, false), unknown, bits, n);
}

// Makes the indices of a word safe to read with; the condition that they are inside the array.
HExprId Analyzer::guardWord(MixedCells& m) {
  const NodeId n = m.node;
  const std::vector<HDim> dims = m_.vars[m.cells[0]].dims;
  auto op = [&](HOp o, HExprId x, HExprId y) {
    return add(o, Type::Integer, x.v, y.v, n);
  };
  HExprId inArray;
  ScratchVec<HExprId> safe;
  for (size_t k = 0; k < m.word.size(); ++k) {
    const int32_t first = static_cast<int32_t>(std::min(dims[k].left, dims[k].right));
    const int32_t last = static_cast<int32_t>(std::max(dims[k].left, dims[k].right));
    const HExprId above = op(HOp::CmpGe, m.word[k], intImm(first, n));
    const HExprId in = op(HOp::LogAnd, above, op(HOp::CmpLe, m.word[k], intImm(last, n)));
    inArray = k ? op(HOp::LogAnd, inArray, in) : in;
    safe.push_back(select(in, m.word[k], intImm(first, n), Type::Integer, n));
  }
  m.word = safe;
  return inArray;
}

// The value of cell `k`; `piece`: which 31 bits, of an array of them.
HExprId Analyzer::mixedCell(const MixedCells& m, size_t k, HExprId piece) {
  const uint32_t var = m.cells[k];
  const std::vector<HDim> dims = m_.vars[var].dims;
  if (dims.empty()) return add(HOp::VarRef, Type::Integer, var, 0, m.node);
  ScratchVec<HExprId> index = m.word;
  if (piece.valid()) index.push_back(piece);
  const HExprId at = dims.size() == 1 ? index[0] : flatIndex(dims, index, m.node);
  return add(HOp::VarIndex, Type::Integer, var, at.v, m.node);
}

// `bits` bits from `low` on of one pair of cells: at once.
std::pair<HExprId, HExprId> Analyzer::cellBits(const MixedCells& m, HExprId low, uint32_t bits) {
  const NodeId n = m.node;
  auto op = [&](HOp o, HExprId x, HExprId y) {
    return add(o, Type::Integer, x.v, y.v, n);
  };
  const HExprId start = op(HOp::CmpGe, low, intImm(0, n));
  const HExprId end = op(HOp::Add, low, intImm(static_cast<int32_t>(bits), n));
  const HExprId inside = op(HOp::LogAnd, start, op(HOp::CmpLe, end, m.width));
  const HExprId a = selectBits(n, mixedCell(m, 0, {}), low, bits);
  const HExprId b = selectBits(n, mixedCell(m, 1, {}), low, bits);
  return {a, select(inside, b, intImm(static_cast<int32_t>(lowMask(bits)), n), Type::Integer, n)};
}

// The same bit by bit, each from the pair of cells or the piece that holds it; x outside the vector.
std::pair<HExprId, HExprId> Analyzer::gatheredBits(const MixedCells& m, HExprId low, uint32_t bits) {
  const NodeId n = m.node;
  auto op = [&](HOp o, HExprId x, HExprId y) {
    return add(o, Type::Integer, x.v, y.v, n);
  };
  auto imm = [&](int32_t v) {
    return intImm(v, n);
  };
  const int32_t per = m.cells.size() == 2 && !m.pieces ? 32 : 31;  // bits of a cell
  HExprId plane[2];
  for (uint32_t k = 0; k < bits; ++k) {
    const HExprId where = k ? op(HOp::Add, low, imm(static_cast<int32_t>(k))) : low;
    const HExprId inside = op(HOp::LogAnd, op(HOp::CmpGe, where, imm(0)), op(HOp::CmpLt, where, m.width));
    const HExprId safe = select(inside, where, imm(0), Type::Integer, n);
    const HExprId offset = m.pieces ? op(HOp::Mod, safe, imm(per)) : safe;
    const HExprId piece = m.pieces ? op(HOp::Div, op(HOp::Sub, safe, offset), imm(per)) : HExprId();
    for (size_t side = 0; side < 2; ++side) {
      HExprId bit = selectBits(n, mixedCell(m, side, piece), offset, 1);
      for (size_t j = 2; j < m.cells.size(); j += 2) {
        const HExprId from = imm(static_cast<int32_t>(j / 2) * per);
        const HExprId higher = selectBits(n, mixedCell(m, j + side, {}), op(HOp::Sub, safe, from), 1);
        bit = select(op(HOp::CmpGe, safe, from), higher, bit, Type::Integer, n);
      }
      bit = select(inside, bit, imm(1), Type::Integer, n);
      plane[side] = k ? op(HOp::BitOr, plane[side], op(HOp::Mul, bit, imm(int32_t(1) << k))) : bit;
    }
  }
  return {plane[0], plane[1]};
}

// A `casez` (z, ?) or `casex` (also x) label with digits that match anything. False if there are none, or if `casez` compares an x.
bool Analyzer::wildcardLabel(NodeId n, bool casex, LiteralBits& label) {
  if (!literalBits(n, label) || !label.xz) return false;
  for (size_t k = 0; k < label.ones.size(); ++k)
    if (!casex && (label.ones[k] & label.unknown[k]) != 0) return false;
  return true;
}

// The value of `e` in hidden variables that statements in `before` assign: evaluated once, however often it is read.
HExprId Analyzer::kept(HExprId e, ScratchVec<uint32_t>& before, NodeId n, uint32_t function) {
  auto keep = [&](HExprId x) {
    const uint32_t temp = hiddenVar(m_.type(x), n, function);
    before.push_back(addStmt(HStmtKind::Assign, temp, x.v, 0, n).v);
    return add(HOp::VarRef, m_.type(x), temp, 0, n);
  };
  if (!integral(e)) return keep(e);
  const uint32_t shape = shapeOf(e), width = widthOf(shape);
  if (width > 64) {
    const uint32_t words = (width + 63) / 64;
    m_.partsTaken[e.v] = words;
    ScratchVec<Bits> parts(words);
    for (uint32_t k = 0; k < words; ++k) {
      const HExprId from = withShape(add(HOp::Shr, Type::Long, e.v, longConst(64 * k, kLongShape, n).v, n), width);
      parts[words - 1 - k] = {keep(norm(from, 64)), std::min(width - 64 * k, 64u)};
    }
    return widened(joined(parts, width, n), shape);
  }
  const HExprId x = keep(e);
  return m_.type(e) == Type::Long ? norm(x, shape) : shape != kIntegerShape ? withShape(x, shape) : x;
}

}  // namespace vams::sema
