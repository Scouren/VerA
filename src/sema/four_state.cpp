// Four-state values in analog code (LRM 7.3.2): literals with x and z digits and discrete values, in `===`, `!==`,
// `case`, `casex` and `casez`. A four-state operand is two planes of bits (Planes).
//
// A discrete value in the analog program of a mixed design (src/mixed/split.cpp, struct Read) is a KnownBits call of
// its two planes: a, the bits that are 1 or x, and b, those that are x or z. Its value is a (a solution that uses
// it with any bit in b is an error).
#include "analyzer.h"

#include <algorithm>

namespace vams::sema {

// A literal (LRM 2.6.1, IEEE 1364 3.5.1) as its width and two planes (a: 1 or x; b: x or
// z) of at most 64 bits; `xz`: it has x or z digits. A sized or based literal's x or z
// digit is as many bits as the base's digit (one decimal digit: every bit); a leftmost
// x or z digit pads the literal's width with x or z. False: not a literal of that kind.
bool Analyzer::literalPlanes(NodeId n, uint32_t& width, bool& isSigned, uint64_t& a, uint64_t& b, bool& xz) {
  n = unwrap(n);
  NodeKind k = ast_.kind(n);
  if (k != NodeKind::SizedLit && k != NodeKind::BasedLit) return false;
  std::string_view lit = text(ast_.mainToken(n));
  size_t at = lit.find('\'');
  if (at == std::string_view::npos) return false;
  ++at;
  isSigned = at < lit.size() && (lit[at] == 's' || lit[at] == 'S');
  if (isSigned) ++at;
  if (at >= lit.size()) return false;
  char bc = static_cast<char>(lit[at] | 0x20);
  int bits = bc == 'h' ? 4 : bc == 'o' ? 3 : bc == 'b' ? 1 : bc == 'd' ? 0 : -1;
  if (bits < 0) return false;
  ++at;
  width = 32;
  if (k == NodeKind::SizedLit) {
    width = 0;
    for (char ch : text(ast_.lhs(n)))
      if (ch >= '0' && ch <= '9' && width < 100000) width = width * 10 + static_cast<uint32_t>(ch - '0');
  }
  if (width == 0 || width > 64) return false;
  std::string digits;
  for (; at < lit.size(); ++at)
    if (lit[at] != '_' && lit[at] != ' ' && lit[at] != '\t') digits += static_cast<char>(lit[at] | 0x20);
  if (digits.empty()) return false;
  uint64_t mask = width == 64 ? ~uint64_t(0) : (uint64_t(1) << width) - 1;
  a = b = 0;
  xz = false;
  if (bits == 0) {  // decimal: one x or z digit, or a number
    if (digits == "x") return a = b = mask, xz = true;
    if (digits == "z" || digits == "?") return b = mask, xz = true, true;
    for (char ch : digits) {
      if (ch < '0' || ch > '9') return false;
      a = a * 10 + static_cast<uint64_t>(ch - '0');
    }
    a &= mask;
    return true;
  }
  uint32_t used = 0;
  uint64_t all = (uint64_t(1) << bits) - 1;
  for (char ch : digits) {
    uint64_t da = 0, db = 0;
    if (ch == 'x')
      da = db = all, xz = true;
    else if (ch == 'z' || ch == '?')
      db = all, xz = true;
    else {
      int d = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : 99;
      if (d > static_cast<int>(all)) return false;
      da = static_cast<uint64_t>(d);
    }
    a = (a << bits) | da;
    b = (b << bits) | db;
    used += static_cast<uint32_t>(bits);
  }
  if (used < width && (digits[0] == 'x' || digits[0] == 'z' || digits[0] == '?')) {  // the leftmost digit pads
    uint64_t pad = mask & ~((uint64_t(1) << used) - 1);
    b |= pad;
    if (digits[0] == 'x') a |= pad;
  }
  a &= mask;
  b &= mask;
  return true;
}

// `===` / `!==` with a literal that has x or z digits (LRM 7.3.2, the analog use of a
// four-state value): the planes compared bit for bit, the operands extended to the wider
// width. Against anything but a literal (two-state in an analog block) it is never equal.
// Invalid: no such literal.
HExprId Analyzer::fourStateCaseEquality(TK tok, NodeId n, Ctx& c) {
  uint32_t wl = 0, wr = 0;
  bool sl = false, sr = false, xl = false, xr = false;
  uint64_t al = 0, bl = 0, ar = 0, br = 0;
  bool litL = literalPlanes(ast_.lhsNode(n), wl, sl, al, bl, xl),
       litR = literalPlanes(ast_.rhsNode(n), wr, sr, ar, br, xr);
  if (!(litL && xl) && !(litR && xr)) return HExprId();
  bool equal = false;
  if (litL && litR) {
    uint32_t w = std::max(wl, wr);
    auto extend = [&](uint64_t& a, uint64_t& b, uint32_t from, bool sgn) {
      if (from >= w || !sgn || !(sl && sr)) return;
      uint64_t top = uint64_t(1) << (from - 1),
               fill = (w == 64 ? ~uint64_t(0) : (uint64_t(1) << w) - 1) & ~((uint64_t(1) << from) - 1);
      if (a & top) a |= fill;
      if (b & top) b |= fill;
    };
    extend(al, bl, wl, sl);
    extend(ar, br, wr, sr);
    equal = al == ar && bl == br;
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
      uint32_t w = 0;
      bool sgn = false, xz = false;
      uint64_t a = 0, b = 0;
      return literals && literalPlanes(n, w, sgn, a, b, xz) && xz;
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

HExprId Analyzer::bitsConst(uint64_t v, uint32_t width, bool isSigned, NodeId n) {
  if (width <= 32) return sizedLiteral(static_cast<uint32_t>(v), width, n);  // a bit pattern (see planeOp)
  if (isSigned && width < 64 && (v >> (width - 1)) & 1) v |= ~uint64_t(0) << width;
  return longConst(static_cast<int64_t>(v), width | (isSigned ? kSignedShape : 0), n);
}

Analyzer::Planes Analyzer::planes(NodeId n, Ctx& c0) {
  n = unwrap(n);
  Ctx c = c0;
  c.fourState = true;
  Planes p;
  uint64_t a = 0, b = 0;
  bool xz = false;
  if (literalPlanes(n, p.width, p.isSigned, a, b, xz)) {
    p.a = bitsConst(a, p.width, p.isSigned, n);
    if (b) p.b = bitsConst(b, p.width, p.isSigned, n);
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
      const auto v = quietConst(e);
      uint64_t bits = v ? static_cast<uint64_t>(v->i) : 0;
      if (bits >> (p->width - 1) & 1) bits |= ~uint64_t(0) << p->width;
      return bitsConst(w < 64 ? bits & ((uint64_t(1) << w) - 1) : bits, w, true, n);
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

HExprId Analyzer::planeNot(HExprId x, NodeId n) {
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
      uint64_t care = 0, want = 0;
      if (readsFourState(NodeId(labels[k]))) return true;
      if (fourStateOperand(NodeId(labels[k])) &&
          !(caseKind != TK::KwCase && wildcardLabel(NodeId(labels[k]), caseKind == TK::KwCasex, care, want)))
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
  auto keep = [&](HExprId& e) {
    if (!e.valid() || bad) return;
    const uint32_t temp = hiddenVar(m_.type(e), n, c.function);
    before.push_back(addStmt(HStmtKind::Assign, temp, e.v, 0, n).v);
    const uint32_t shape = shapeOf(e);
    e = add(HOp::VarRef, m_.type(e), temp, 0, n);
    if (m_.type(e) == Type::Long)
      e = norm(e, shape);
    else if (shape != kIntegerShape)
      e = withShape(e, shape);
  };
  keep(sel.a);
  keep(sel.b);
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
      for (int side = 0; caseKind != TK::KwCase && side < 2; ++side) {  // what is not compared
        const HExprId b = side ? lab.b : s.b, a = side ? lab.a : s.a;
        if (!b.valid()) continue;
        differ = planeOp(TK::Amp, differ,
                         planeNot(caseKind == TK::KwCasex ? b : planeOp(TK::Amp, b, planeNot(a, at), at), at), at);
      }
      const HExprId eq = planeOp(TK::EqEq, differ, zero, at);
      cond = cond.valid() ? add(HOp::LogOr, Type::Integer, cond.v, eq.v, at) : eq;
    }
    const HStmtId body = labels.empty() ? addStmt(HStmtKind::Error, 0, 0, 0, n) : stmt(NodeId(labels.back()), inner);
    if (cond.valid()) arms.push_back(Arm{cond, body});
  }
  if (bad) return addStmt(HStmtKind::Error, 0, 0, 0, n);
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
  const uint32_t x = static_cast<uint32_t>(m_.extra.size());
  m_.extra.push_back(2);
  m_.extra.push_back(a.v);
  m_.extra.push_back(b.v);
  const HExprId e = add(HOp::Call, Type::Integer, static_cast<uint32_t>(Builtin::KnownBits), x, n);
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
  auto op = [&](HOp o, HExprId x, HExprId y) {
    return add(o, Type::Integer, x.v, y.v, n);
  };
  auto imm = [&](int64_t v) {
    return intImm(static_cast<int32_t>(v), n);
  };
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
  const HExprId width = wholeWord ? HExprId() : next();
  if (!wholeWord && isError(width)) return errorExpr(n);
  ScratchVec<uint32_t> cells;
  for (; at < args.size() && ast_.kind(NodeId(args[at])) == NodeKind::Ident; ++at) {
    const Entity* v = scope_.find(sym(ast_.mainToken(NodeId(args[at]))));
    if (!v || v->kind != Entity::Var || str(m_.vars[v->index].name).find("$mx") == std::string::npos)
      break;  // an index
    m_.vars[v->index].read = true;
    cells.push_back(v->index);
  }
  if (cells.size() < 2 || cells.size() % 2) return selectWidth(n);
  const std::vector<HDim> dims = m_.vars[cells[0]].dims;
  const bool pieces = !wholeWord && cells.size() == 2 && isPieces(cells[0]);  // a dimension for the pieces of 31 bits
  ScratchVec<HExprId> idx;
  HExprId inArray;  // the word is one of the array's
  if (isWord) {
    const size_t rank = dims.size() - pieces;
    for (size_t k = 0; k < rank; ++k) {
      idx.push_back(next());
      if (isError(idx.back())) return errorExpr(n);
    }
    ScratchVec<HExprId> safe;
    for (size_t k = 0; k < rank; ++k) {
      const int64_t lo = std::min(dims[k].left, dims[k].right), hi = std::max(dims[k].left, dims[k].right);
      const HExprId in = op(HOp::LogAnd, op(HOp::CmpGe, idx[k], imm(lo)), op(HOp::CmpLe, idx[k], imm(hi)));
      inArray = k ? op(HOp::LogAnd, inArray, in) : in;
      safe.push_back(select(in, idx[k], imm(lo), Type::Integer, n));
    }
    idx = safe;
  }
  auto cellAt = [&](uint32_t var, HExprId piece) {  // piece: which 31 bits, of an array of them
    if (piece.valid()) idx.push_back(piece);
    const std::vector<HDim>& d = m_.vars[var].dims;
    const HExprId e =
        d.empty() ? add(HOp::VarRef, Type::Integer, var, 0, n)
                  : add(HOp::VarIndex, Type::Integer, var, (d.size() == 1 ? idx[0] : flatIndex(d, idx, n)).v, n);
    if (piece.valid()) idx.pop_back();
    return e;
  };
  if (wholeWord) {
    const uint32_t w = at + 1 < args.size() ? mixedWidthArg(args.subspan(at), c) : 0;
    const int32_t all = w >= 1 && w < 32 ? static_cast<int32_t>((uint32_t(1) << w) - 1) : -1;
    return knownBits(select(inArray, cellAt(cells[0], HExprId()), imm(all), Type::Integer, n),
                     select(inArray, cellAt(cells[1], HExprId()), imm(all), Type::Integer, n), w, n);
  }
  if (isWord) low = next();
  if (isError(low)) return errorExpr(n);
  const uint32_t bits = static_cast<uint32_t>(count.i);
  const int32_t all = static_cast<int32_t>((uint32_t(1) << bits) - 1);
  HExprId plane[2];
  if (cells.size() == 2 && !pieces && !c0.fourState) {  // one pair: the bits at once
    const HExprId inside =
        op(HOp::LogAnd, op(HOp::CmpGe, low, imm(0)), op(HOp::CmpLe, op(HOp::Add, low, imm(bits)), width));
    plane[0] = selectBits(n, cellAt(cells[0], HExprId()), low, bits);
    plane[1] = select(inside, selectBits(n, cellAt(cells[1], HExprId()), low, bits), imm(all), Type::Integer, n);
  } else {
    const int32_t per = cells.size() == 2 && !pieces ? 32 : 31;
    for (uint32_t k = 0; k < bits; ++k) {
      const HExprId where = k ? op(HOp::Add, low, imm(k)) : low;
      const HExprId inside = op(HOp::LogAnd, op(HOp::CmpGe, where, imm(0)), op(HOp::CmpLt, where, width)),
                    safe = select(inside, where, imm(0), Type::Integer, n);
      const HExprId offset = pieces ? op(HOp::Mod, safe, imm(per)) : safe,
                    piece = pieces ? op(HOp::Div, op(HOp::Sub, safe, offset), imm(per)) : HExprId();
      for (int side = 0; side < 2; ++side) {
        HExprId bit = selectBits(n, cellAt(cells[static_cast<size_t>(side)], piece), offset, 1);
        for (size_t j = 2; j < cells.size(); j += 2) {
          const int32_t from = static_cast<int32_t>(j / 2) * per;
          bit = select(
              op(HOp::CmpGe, safe, imm(from)),
              selectBits(n, cellAt(cells[j + static_cast<size_t>(side)], HExprId()), op(HOp::Sub, safe, imm(from)), 1),
              bit, Type::Integer, n);
        }
        bit = select(inside, bit, imm(1), Type::Integer, n);
        plane[side] = k ? op(HOp::BitOr, plane[side], op(HOp::Mul, bit, imm(int32_t(1) << k))) : bit;
      }
    }
  }
  if (isWord)
    for (HExprId& p : plane) p = select(inArray, p, imm(all), Type::Integer, n);
  plane[0] = sizedResult(plane[0], bits, false);
  return knownBits(plane[0], plane[1], bits, n);
}

// The digits of a `casez` (z, ?) or `casex` (also x) label that match anything: `care` has the
// bits that are compared, `value` theirs. False if there are none, or if `casez` compares an x.
bool Analyzer::wildcardLabel(NodeId n, bool casex, uint64_t& care, uint64_t& value) {
  uint32_t width = 0;
  bool isSigned = false, xz = false;
  uint64_t a = 0, b = 0;  // planes: 1 or x; x or z
  if (!literalPlanes(n, width, isSigned, a, b, xz) || !xz || (!casex && (a & b) != 0)) return false;
  care = ~b;  // the bits beyond the width are 0 and compared
  value = a & care;
  return true;
}

// A bit pattern as an operand of the type of `like`.
HExprId Analyzer::maskConst(uint64_t bits, HExprId like, NodeId n) {
  return m_.type(like) == Type::Long ? longConst(static_cast<int64_t>(bits), 64, n)
                                     : intImm(static_cast<int32_t>(static_cast<uint32_t>(bits)), n);
}

}  // namespace vams::sema
