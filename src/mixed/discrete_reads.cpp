// What an analog block's read of a discrete object becomes in the analog program (LRM 7.3.1, 7.3.2).
#include "splitter.h"

#include <algorithm>
#include <cstdlib>

namespace vams::mixed {

bool Splitter::readOf(ModuleInfo& m, uint32_t n, Read& r) {
  uint32_t x = n;
  for (; kind(x) == NodeKind::Index || kind(x) == NodeKind::RangeSelect; x = lhs(x)) r.chain.insert(r.chain.begin(), x);
  if (kind(x) == NodeKind::Ident) {
    r.d = find(m, mainTok(x));
    if (!r.d || !discreteRead(*r.d)) return false;
    r.of = &m;
    r.base = r.name = text(mainTok(x));
    if (r.name.contains(
            '.')) {  // the halves find each other's names by their paths (mixedLinkPlan): one without periods
      std::string& id = hierIds[m.name + ":." + r.name];
      if (id.empty()) {
        id = "mx$h" + std::to_string(md->hierReads.size());
        md->hierReads[id] = "." + r.name;
      }
      r.base = id;
    }
  } else if (kind(x) == NodeKind::Member) {  // a digital object of another scope
    std::string path;
    if (!hierDigital(m, x, r.d, r.of, path)) return false;
    std::string& id = hierIds[m.name + ":" + path];
    if (id.empty()) {
      id = "mx$h" + std::to_string(md->hierReads.size());
      md->hierReads[id] = path;
    }
    r.base = id;
    r.name = path.substr(path.rfind('.') + 1);
    r.here = false;
  } else {
    return false;
  }
  const size_t dims = dimensionsOf(*r.d).size();
  if (r.chain.size() >= dims && std::all_of(r.chain.begin(), r.chain.begin() + static_cast<std::ptrdiff_t>(dims),
                                            [&](uint32_t s) { return kind(s) == NodeKind::Index; })) {
    for (size_t k = 0; k < dims; ++k) r.index.push_back(rhs(r.chain[k]));
    if (r.chain.size() > dims) r.bits = r.chain[dims];
  }
  return true;
}

// A bound of a range of the object read: its value, or its tokens if a parameter is in it. False: a
// parameter of another module.
bool Splitter::boundTokens(Rewriter& rw, const Read& r, uint32_t bound, Toks& to) {
  int64_t v = 0;
  if (boundValue(nullptr, bound, v)) {
    if (v < 0)
      to.insert(to.end(), {rw.punct(TK::LParen), rw.punct(TK::Minus), rw.intLit(-v), rw.punct(TK::RParen)});
    else
      to.push_back(rw.intLit(v));
    return true;
  }
  if (!r.here) return false;
  to.push_back(rw.punct(TK::LParen));
  copyRange(rw, to, exprStart(bound), exprEnd(bound));
  to.push_back(rw.punct(TK::RParen));
  return true;
}

// A bound that hangs on a parameter of another module: a cell that the link of the halves fills (`$mxql`, `$mxqr`; mixedLinks).
bool Splitter::boundCell(Rewriter& rw, const Read& r, const std::string& side, Toks& to) {
  if (!dimensionsOf(*r.d).empty()) return false;
  const std::string name = r.base + "$mxq" + side;
  if (cur->cells.insert(name).second) append(cur->declsA, {rw.kw(TK::KwInteger), rw.ident(name), rw.punct(TK::Semi)});
  to = {rw.ident(name)};
  return true;
}

// Whether a range that depends on parameters runs downward with their defaults (mixedLinks checks every instance).
bool Splitter::declaredDown(const ModuleInfo& m, uint32_t range) const {
  int64_t left = 0, right = 0;
  const bool known = boundValue(&m, lhs(range), left, 0, true) && boundValue(&m, rhs(range), right, 0, true);
  return !known || left >= right;
}

TK Splitter::varTypeFor(const DeclInfo& d) const {
  if (d.kind == DeclInfo::Var && (d.type == TK::KwReal || d.type == TK::KwRealtime)) return TK::KwReal;
  if (isWreal(d)) return TK::KwReal;
  if (d.kind == DeclInfo::Var && d.type == TK::KwString) return TK::KwString;
  return TK::KwInteger;
}

// The name of the cell `<base><suffix>`, declared once in the scope being rewritten, with the array's
// dimensions; `chunks`: and one for the 31-bit pieces of a word.
std::string Splitter::cell(Rewriter& rw, const Read& r, const std::string& suffix, TK type, bool chunks, bool down) {
  const std::string full = r.base + suffix + atEvent();
  if (isWreal(*r.d)) md->wreals.insert(r.of->name + "." + r.name);
  if (!cur->cells.insert(full).second) return full;
  Toks decl{rw.kw(type), rw.ident(full)};
  bool ok = true;
  for (uint32_t dim : dimensionsOf(*r.d)) {
    decl.push_back(rw.punct(TK::LBracket));
    ok = boundTokens(rw, r, lhs(dim), decl) && ok;
    decl.push_back(rw.punct(TK::Colon));
    ok = boundTokens(rw, r, rhs(dim), decl) && ok;
    decl.push_back(rw.punct(TK::RBracket));
  }
  if (chunks && !r.here) {  // (as many as mixedLinks takes)
    append(decl, {rw.punct(TK::LBracket), rw.intLit(0), rw.punct(TK::Colon), rw.intLit(kPiecesOfOther - 1),
                  rw.punct(TK::RBracket)});
  } else if (chunks) {
    const uint32_t range = rangeOf(*r.d);
    decl.insert(decl.end(), {rw.punct(TK::LBracket), rw.intLit(0), rw.punct(TK::Colon), rw.punct(TK::LParen)});
    ok = boundTokens(rw, r, down ? lhs(range) : rhs(range), decl) && ok;
    decl.push_back(rw.punct(TK::Minus));
    ok = boundTokens(rw, r, down ? rhs(range) : lhs(range), decl) && ok;
    decl.insert(decl.end(), {rw.punct(TK::RParen), rw.punct(TK::Slash), rw.intLit(31), rw.punct(TK::RBracket)});
  }
  decl.push_back(rw.punct(TK::Semi));
  if (!ok)
    c.diags.report(DiagId::MixedUnsupported, DiagSpan::token(r.d->tok))
        .arg("a hierarchical name, in an analog block, for a word or for run-time bits of `" + r.name +
             "`, whose range depends on a parameter,");
  else
    cur->declsA.insert(cur->declsA.end(), decl.begin(), decl.end());
  return full;
}

// What the read `n` is in the analog program; false: `n` is none.
bool Splitter::readTokens(Rewriter& rw, ModuleInfo& m, uint32_t n, Toks& out) {
  Read r;
  if (!readOf(m, n, r)) return false;
  const DeclInfo& d = *r.d;
  const bool array = !dimensionsOf(d).empty();
  if (varTypeFor(d) != TK::KwInteger || (array && r.index.empty())) {
    out = cellsUnderSelects(rw, m, r);
    return true;
  }
  const Shape shape = shapeOf(rw, r);
  out = {rw.intLit(0)};  // after an error
  if (!r.bits) {
    // (a vector of this module: checkAnalog)
    if (shape.known && shape.vector && (array || !r.here) &&
        tooWide(n, std::abs(shape.leftBound - shape.rightBound) + 1))
      return true;
    out = wholeCells(rw, m, r, "$mxa", "$mxb", shape.sized && shape.constant ? shape.width : Toks{rw.intLit(0)});
    return true;
  }
  if (!shape.vector && !shape.variable) {
    rule(r.bits, "`" + r.name + "` is one bit, no vector: nothing of it can be selected (IEEE 1364-2005 5.2.1)");
    return true;
  }
  if (constantBits(rw, m, r, shape, out)) return true;
  if (shape.sized)
    out = runTimeBits(rw, m, r, shape);
  else
    rule(r.bits, "a run-time select, by a hierarchical name, of `" + r.name +
                     "`, whose range depends on a parameter of its module, in an analog block: not supported");
  return true;
}

// More than 31 bits are no value of the analog context; reports it.
bool Splitter::tooWide(uint32_t at, int64_t bits) {
  if (bits <= 31) return false;
  rule(at, "the analog context reads a discrete bit grouping of " + std::to_string(bits) +
               " bits, wider than 31 bits (LRM 7.3.2)");
  return true;
}

// A real, a string, a whole array or a part of one: the cells under the selects written.
Splitter::Toks Splitter::cellsUnderSelects(Rewriter& rw, ModuleInfo& m, const Read& r) {
  const TK type = varTypeFor(*r.d);
  const bool planes = type == TK::KwInteger;
  Toks out{rw.ident(cell(rw, r, planes ? "$mxa" : "$mxd", type))};
  if (planes) cell(rw, r, "$mxb", type);  // sema finds it by its name (cellElement)
  for (uint32_t s : r.chain) {
    const bool part = kind(s) == NodeKind::RangeSelect;
    out.push_back(rw.punct(TK::LBracket));
    copyReads(rw, m, part ? ast.pairFirst(rhs(s)).v : rhs(s), out);
    if (part) {
      out.push_back(rw.orig(mainTok(s)));
      copyReads(rw, m, ast.pairSecond(rhs(s)).v, out);
    }
    out.push_back(rw.punct(TK::RBracket));
  }
  return out;
}

// The bits of the vector, the variable or the word of an array that is read.
Splitter::Shape Splitter::shapeOf(Rewriter& rw, const Read& r) {
  const DeclInfo& d = *r.d;
  Shape s;
  s.vector = rangeOf(d);
  s.variable = d.kind == DeclInfo::Var && (d.type == TK::KwInteger || d.type == TK::KwTime);
  if (s.vector) {
    // (of a word of an array the range must be known: its cells have the dimensions of the array, too)
    const bool left = boundTokens(rw, r, lhs(s.vector), s.left), right = boundTokens(rw, r, rhs(s.vector), s.right);
    s.constant = left && right;
    s.sized = (left || boundCell(rw, r, "l", s.left)) && (right || boundCell(rw, r, "r", s.right));
    s.known = boundValue(nullptr, lhs(s.vector), s.leftBound) && boundValue(nullptr, rhs(s.vector), s.rightBound);
    s.down = s.known ? s.leftBound >= s.rightBound : declaredDown(*r.of, s.vector);
  } else {
    s.leftBound = !s.variable ? 0 : d.type == TK::KwTime ? 63 : 31;
    s.left = {rw.intLit(s.leftBound)};
    s.right = {rw.intLit(0)};
  }
  s.width = s.left;
  s.width.push_back(rw.punct(TK::Comma));
  append(s.width, s.right);
  return s;
}

// `$mx$known(a, b, <width>)` or `$mx$word(0, a, b, index..., <width>)`.
Splitter::Toks Splitter::wholeCells(Rewriter& rw, ModuleInfo& m, const Read& r, const std::string& suffixA,
                                    const std::string& suffixB, const Toks& width) {
  const bool word = !r.index.empty();
  Toks out{rw.tok(TK::SystemIdentifier, word ? "$mx$word" : "$mx$known"), rw.punct(TK::LParen)};
  if (word) append(out, {rw.intLit(0), rw.punct(TK::Comma)});
  out.push_back(rw.ident(cell(rw, r, suffixA, TK::KwInteger)));
  out.push_back(rw.punct(TK::Comma));
  out.push_back(rw.ident(cell(rw, r, suffixB, TK::KwInteger)));
  for (uint32_t ix : r.index) {
    out.push_back(rw.punct(TK::Comma));
    inParentheses(rw, m, ix, out);
  }
  out.push_back(rw.punct(TK::Comma));
  append(out, width);
  out.push_back(rw.punct(TK::RParen));
  return out;
}

void Splitter::inParentheses(Rewriter& rw, ModuleInfo& m, uint32_t e, Toks& to) {
  to.push_back(rw.punct(TK::LParen));
  copyReads(rw, m, e, to);
  to.push_back(rw.punct(TK::RParen));
}

// A select of bits known here has cells of its own. False: they are not.
bool Splitter::constantBits(Rewriter& rw, ModuleInfo& m, const Read& r, const Shape& shape, Toks& out) {
  const bool part = kind(r.bits) == NodeKind::RangeSelect;
  int64_t from = 0, to = 0;
  if (!part) {
    if (!boundValue(nullptr, rhs(r.bits), from)) return false;
    to = from;
  } else if (ts.kind(mainTok(r.bits)) != TK::Colon || !boundValue(nullptr, ast.pairFirst(rhs(r.bits)).v, from) ||
             !boundValue(nullptr, ast.pairSecond(rhs(r.bits)).v, to)) {
    return false;
  }
  const std::string first = std::to_string(from), last = std::to_string(to);
  if (tooWide(r.bits, std::abs(from - to) + 1)) return true;
  if (from != to && shape.known && (from > to) != shape.down) {
    rule(r.bits, "the part-select [" + first + ":" + last + "] of `" + r.name +
                     "` runs against its declared range (IEEE 1364-2005 5.2.1)");
    return true;
  }
  out = wholeCells(rw, m, r, "$mxsa" + first + "_" + last, "$mxsb" + first + "_" + last,
                   {rw.intLit(std::abs(from - to)), rw.punct(TK::Comma), rw.intLit(0)});
  return true;
}

// Bits at a place known only at run time: `$mx$bit(<lowest>, <how many>, <width>, <cells>...)` or
// `$mx$word(<how many>, <width>, <cells>..., index..., <lowest>)`.
Splitter::Toks Splitter::runTimeBits(Rewriter& rw, ModuleInfo& m, const Read& r, const Shape& shape) {
  const bool part = kind(r.bits) == NodeKind::RangeSelect, word = !r.index.empty(), down = shape.down;
  const TK op = ts.kind(mainTok(r.bits));
  const bool fixed = part && op == TK::Colon;
  const uint32_t first = part ? ast.pairFirst(rhs(r.bits)).v : rhs(r.bits),
                 second = part ? ast.pairSecond(rhs(r.bits)).v : 0;
  auto minus = [&](Toks& to) {
    to.push_back(rw.punct(TK::Minus));
  };
  auto plusOne = [&](Toks& to) {
    append(to, {rw.punct(TK::Plus), rw.intLit(1)});
  };
  // How far the lowest bit is from the right bound.
  Toks low{rw.punct(TK::LParen)}, lowest;
  inParentheses(rw, m, fixed ? second : first, lowest);
  append(low, down ? lowest : shape.right);
  minus(low);
  append(low, down ? shape.right : lowest);
  low.push_back(rw.punct(TK::RParen));
  if (part && !fixed && down != (op == TK::PlusColon)) {  // the other end of an indexed select
    minus(low);
    inParentheses(rw, m, second, low);
    plusOne(low);
  }
  Toks count;
  if (!part) {
    count = {rw.intLit(1)};
  } else if (!fixed) {
    inParentheses(rw, m, second, count);
  } else {
    inParentheses(rw, m, down ? first : second, count);
    minus(count);
    inParentheses(rw, m, down ? second : first, count);
    plusOne(count);
  }
  Toks out{rw.tok(TK::SystemIdentifier, word ? "$mx$word" : "$mx$bit"), rw.punct(TK::LParen)};
  auto argument = [&](const Toks& t) {
    append(out, t);
    out.push_back(rw.punct(TK::Comma));
  };
  if (!word) argument(low);
  argument(count);
  append(out, down ? shape.left : shape.right);
  minus(out);
  append(out, down ? shape.right : shape.left);
  plusOne(out);
  for (const std::string& name : pieceCells(rw, r, shape)) append(out, {rw.punct(TK::Comma), rw.ident(name)});
  if (word) {
    for (uint32_t ix : r.index) {
      out.push_back(rw.punct(TK::Comma));
      inParentheses(rw, m, ix, out);
    }
    out.push_back(rw.punct(TK::Comma));
    append(out, low);
  }
  out.push_back(rw.punct(TK::RParen));
  return out;
}

// The cells of both planes for all bits, in pieces from the lowest on.
std::vector<std::string> Splitter::pieceCells(Rewriter& rw, const Read& r, const Shape& shape) {
  const bool down = shape.down;
  if (!shape.known)
    return {cell(rw, r, down ? "$mxoad" : "$mxoau", TK::KwInteger, true, down),
            cell(rw, r, down ? "$mxobd" : "$mxobu", TK::KwInteger, true, down)};
  std::vector<std::string> cells;
  const int64_t width = std::abs(shape.leftBound - shape.rightBound) + 1, piece = width <= 32 ? 32 : 31;
  for (int64_t at = 0; at < width; at += piece) {
    const int64_t high = std::min(at + piece, width) - 1, sign = down ? 1 : -1;
    const std::string bits =
        std::to_string(shape.rightBound + sign * high) + "_" + std::to_string(shape.rightBound + sign * at);
    cells.push_back(cell(rw, r, "$mxsa" + bits, TK::KwInteger));
    cells.push_back(cell(rw, r, "$mxsb" + bits, TK::KwInteger));
  }
  return cells;
}

// Tokens from..to of the expression `e`, or all of it, with the discrete reads inside replaced.
void Splitter::copyReads(Rewriter& rw, ModuleInfo& m, uint32_t e, uint32_t from, uint32_t to, Toks& out) {
  std::map<uint32_t, std::pair<uint32_t, Toks>> reads;  // first token -> last token, what stands for it
  std::function<void(uint32_t)> collect = [&](uint32_t x) {
    if (!x || (kind(x) == NodeKind::Call && isAccess(x))) return;  // (the arguments name nets and branches)
    if (const NodeKind k = kind(x);
        k == NodeKind::Ident || k == NodeKind::Member || k == NodeKind::Index || k == NodeKind::RangeSelect)
      if (Toks with; readTokens(rw, m, x, with)) {
        reads[exprStart(x)] = {exprEnd(x), std::move(with)};
        return;
      }
    ast.forEachChild(NodeId(x), [&](NodeId ch) { collect(ch.v); });
  };
  collect(e);
  for (uint32_t t = from; t <= to; ++t) {
    if (auto it = reads.find(t); it != reads.end()) {
      out.insert(out.end(), it->second.second.begin(), it->second.second.end());
      t = it->second.first;
    } else {
      out.push_back(rw.orig(t));
    }
  }
}

void Splitter::copyReads(Rewriter& rw, ModuleInfo& m, uint32_t e, Toks& out) {
  copyReads(rw, m, e, exprStart(e), exprEnd(e), out);
}

}  // namespace vams::mixed
