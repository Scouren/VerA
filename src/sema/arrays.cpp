// Arrays: dimensions, array values and assignment patterns, elements and slices (LRM 3.2, 3.4.4, 5.7).
#include "analyzer.h"

#include <algorithm>
#include <cmath>

namespace vams::sema {

// The bounds of one dimension `[left:right]`: constant integers (VA0616 otherwise).
bool Analyzer::constDim(NodeId range, HDim& out) {
  Ctx cc = constantCtx();
  HExprId le = toInt(expr(ast_.lhsNode(range), cc)), re = toInt(expr(ast_.rhsNode(range), cc));
  ConstValue l, r;
  if (!constValue(le, l) || !constValue(re, r)) return false;
  out = HDim{l.i, r.i};
  return true;
}

bool Analyzer::tooManyElements(uint64_t n, uint64_t most, Symbol name, NodeId where) {
  if (n <= most) return false;
  c_.diags.report(DiagId::SemaArrayBounds, span(where))
      .arg(str(name))
      .arg("it would have " + std::to_string(n) + " elements")
      .label("too large: at most " + std::to_string(most));
  return true;
}

// After a dimension was added: the flat storage of the array (one dimension keeps its
// bounds; several are stored row-major from 0).
void Analyzer::setArrayShape(HVar& v, NodeId where) {
  uint64_t before = 1;  // the elements without this dimension
  for (size_t k = 0; k + 1 < v.dims.size(); ++k) before *= v.dims[k].size();
  uint64_t n = before * v.dims.back().size();
  if (tooManyElements(n, kMaxArrayElements, v.name, where)) {
    v.dims.back() = HDim{};
    n = before;
  }
  v.isArray = true;
  v.count = static_cast<uint32_t>(n);
  if (v.dims.size() == 1) {
    v.left = v.dims[0].left;
    v.descending = v.dims[0].descending();
  } else {
    v.left = 0;
    v.descending = false;
  }
}

ScratchVec<uint32_t> Analyzer::shapeOf(const std::vector<HDim>& dims) {
  ScratchVec<uint32_t> s;
  for (const HDim& d : dims) s.push_back(d.count());
  return s;
}

std::string Analyzer::shapeText(const ScratchVec<uint32_t>& s) {
  std::string t;
  for (uint32_t k : s) t += (t.empty() ? "" : "x") + std::to_string(k);
  return t;
}

bool Analyzer::isPattern(NodeId n) const {
  return ast_.kind(n) == NodeKind::AssignPattern || ast_.kind(n) == NodeKind::PatternRepeat;
}

void Analyzer::arrayError(NodeId n, const std::string& what, const char* label) {
  c_.diags.report(DiagId::SemaArrayValue, span(n)).arg(what).label(label);
}

Analyzer::ArrayVal Analyzer::arrayValue(NodeId n, Ctx& c) {
  n = unwrap(n);
  ArrayVal out;
  switch (ast_.kind(n)) {
    case NodeKind::Error: return out;
    case NodeKind::AssignPattern: return patternValue(n, c);
    case NodeKind::PatternRepeat: return repeatedPattern(n, c);
    case NodeKind::Ident:
      if (namedArray(n, c, out)) return out;
      break;
    case NodeKind::RangeSelect:
      if (partSelect(n, c, out)) return out;
      break;
    case NodeKind::Index:
      if (arraySlice(n, c, out)) return out;
      break;
    default: break;
  }
  if (!isError(expr(n, c)))
    arrayError(n, "an array is expected here",
               "a single value: write an assignment pattern `'{...}` or the name of an array");
  return out;
}

// '{a, b, c}, '{'{a, b}, '{c, d}}
Analyzer::ArrayVal Analyzer::patternValue(NodeId n, Ctx& c) {
  ArrayVal out;
  out.ok = true;
  std::span<const uint32_t> items = ast_.list(n);
  bool nested = false, scalar = false;
  ScratchVec<uint32_t> sub;  // the shape of the nested patterns
  auto differs = [&](NodeId item) {
    arrayError(item, "the elements of an assignment pattern must all be values, or all be patterns of one shape",
               "this one differs");
    out.ok = false;
  };
  for (uint32_t id : items) {
    const NodeId item = unwrap(NodeId(id));
    if (!isPattern(item)) {
      if (nested) {
        differs(item);
        continue;
      }
      scalar = true;
      const HExprId e = expr(item, c);
      out.ok = out.ok && !isError(e);
      out.elems.push_back(e);
      continue;
    }
    const ArrayVal inner = arrayValue(item, c);
    if (!inner.ok) {
      out.ok = false;
    } else if (scalar || (nested && inner.shape != sub)) {
      differs(item);
    } else {
      nested = true;
      sub = inner.shape;
      out.elems.insert(out.elems.end(), inner.elems.begin(), inner.elems.end());
    }
  }
  out.shape.push_back(static_cast<uint32_t>(items.size()));
  out.shape.insert(out.shape.end(), sub.begin(), sub.end());
  return out;
}

// '{n{a, b}}: the list n times
Analyzer::ArrayVal Analyzer::repeatedPattern(NodeId n, Ctx& c) {
  Ctx cc = constantCtx();
  ConstValue count;
  const bool counted = constValue(toInt(expr(ast_.lhsNode(n), cc)), count);
  const ArrayVal once = arrayValue(ast_.rhsNode(n), c);
  ArrayVal out;
  if (!counted || !once.ok) return out;
  if (count.i < 1 || count.i * static_cast<int64_t>(once.elems.size()) > (1 << 20)) {
    arrayError(ast_.lhsNode(n), "the replication count of an assignment pattern is " + std::to_string(count.i),
               "must be a positive constant of sensible size");
    return out;
  }
  out.shape = once.shape;
  out.shape[0] *= static_cast<uint32_t>(count.i);
  for (int64_t k = 0; k < count.i; ++k) out.elems.insert(out.elems.end(), once.elems.begin(), once.elems.end());
  out.ok = true;
  return out;
}

// Whether the array variable `var` may be read here; its name is the token `tok`. Reports it otherwise.
bool Analyzer::arrayReadable(uint32_t var, uint32_t tok, NodeId n, const Ctx& c) {
  if (c.mode == Ctx::Constant) {
    c_.diags.report(DiagId::ConstNotConstant, span(n))
        .arg("variable `" + str(m_.vars[var].name) + "`")
        .label("its value is only known during simulation");
    return false;
  }
  if (outsideFunction(var, tok, c)) return false;
  m_.vars[var].read = true;
  return true;
}

// The next three give the elements of an array that is named, in part or as a whole; false: `n` names none. A value
// that is wrong is reported and stays `!ok`.
bool Analyzer::namedArray(NodeId n, const Ctx& c, ArrayVal& out) {
  const uint32_t tok = ast_.mainToken(n);
  const Entity* e = scope_.find(sym(tok));
  if (!e) {
    unknownName("array", tok);
    return true;
  }
  if (e->kind == Entity::Param && m_.params[e->index].isArray()) {
    const HParam& p = m_.params[e->index];
    out.elems.assign(p.elems.begin(), p.elems.end());
    out.shape = shapeOf(p.dims);
    out.arrayType = p.type;
    out.ok = true;
    return true;
  }
  if (e->kind != Entity::Var || !m_.vars[e->index].isArray) return false;
  if (!arrayReadable(e->index, tok, n, c)) return true;
  const HVar& v = m_.vars[e->index];
  for (uint32_t k = 0; k < v.count; ++k) out.elems.push_back(cellElement(e->index, cellIndexExpr(v, k, n), n));
  out.shape = shapeOf(v.dims);
  out.arrayType = v.type;
  out.ok = true;
  return true;
}

// The bounds of a part-select; false if they are not constant.
bool Analyzer::constBounds(NodeId select, HDim& out) {
  Ctx cc = constantCtx();
  const uint32_t bounds = ast_.rhs(select);
  const auto left = quietConst(toInt(expr(ast_.pairFirst(bounds), cc)));
  const auto right = quietConst(toInt(expr(ast_.pairSecond(bounds), cc)));
  if (!left || !right) return false;
  out = HDim{left->i, right->i};
  return true;
}

// `a[l:r]`: a part of a one-dimensional array (a filter's coefficients, LRM 4.5.11)
bool Analyzer::partSelect(NodeId n, const Ctx& c, ArrayVal& out) {
  const NodeId base = unwrap(ast_.lhsNode(n));
  const Entity* e = entityOf(base);
  const bool isParam = e && e->kind == Entity::Param && m_.params[e->index].isArray();
  const bool isVar = e && e->kind == Entity::Var && m_.vars[e->index].isArray;
  if (!isParam && !isVar) return false;
  const uint32_t tok = ast_.mainToken(base);
  const std::string name(text(tok));
  const std::vector<HDim>& dims = isParam ? m_.params[e->index].dims : m_.vars[e->index].dims;
  if (dims.size() != 1) {
    arrayError(n, "a part-select of `" + name + "`, which has " + std::to_string(dims.size()) + " dimensions",
               "select from a one-dimensional array");
    return true;
  }
  const HDim whole = dims[0];
  HDim part;
  if (!constBounds(n, part)) {
    arrayError(n, "the bounds of a part-select of array `" + name + "` are not constant", "give constant bounds");
    return true;
  }
  const int64_t first = whole.cell(part.left), last = whole.cell(part.right);
  if (first < 0 || last < first) {
    arrayError(n,
               "the part-select [" + std::to_string(part.left) + ":" + std::to_string(part.right) +
                   "] is not inside array `" + name + "` [" + std::to_string(whole.left) + ":" +
                   std::to_string(whole.right) + "] in its direction",
               "select elements inside the array");
    return true;
  }
  if (isVar && !arrayReadable(e->index, tok, n, c)) return true;
  for (int64_t k = first; k <= last; ++k)
    out.elems.push_back(isParam
                            ? m_.params[e->index].elems[static_cast<size_t>(k)]
                            : cellElement(e->index, cellIndexExpr(m_.vars[e->index], static_cast<uint32_t>(k), n), n));
  out.shape.push_back(static_cast<uint32_t>(last - first + 1));
  out.arrayType = isParam ? m_.params[e->index].type : m_.vars[e->index].type;
  out.ok = true;
  return true;
}

// `m[i]` of a multi-dimensional array variable (LRM 5.7, 4.7.2)
bool Analyzer::arraySlice(NodeId n, Ctx& c, ArrayVal& out) {
  ScratchVec<NodeId> indices;
  const NodeId base = indexChain(n, indices);
  const Entity* e = entityOf(base);
  if (!e || e->kind != Entity::Var || indices.size() >= m_.vars[e->index].dims.size()) return false;
  const uint32_t var = e->index;
  ScratchVec<HExprId> cells;
  if (!arrayReadable(var, ast_.mainToken(base), n, c) || !sliceCells(n, var, indices, c, cells, out.shape)) return true;
  for (HExprId cell : cells) out.elems.push_back(cellElement(var, cell, n));
  out.arrayType = m_.vars[var].type;
  out.ok = true;
  return true;
}

// The index expression that addresses flat cell k of an array variable (what the
// lowering's cell mapping turns back into k).
HExprId Analyzer::cellIndexExpr(const HVar& v, uint32_t k, NodeId n) {
  int64_t i = v.dims.size() == 1 ? (v.descending ? v.left - k : v.left + k) : k;
  return intImm(static_cast<int32_t>(i), n);
}

// Checks an array value against the shape of its destination and converts its elements.
bool Analyzer::fitArray(ArrayVal& a, Type t, const ScratchVec<uint32_t>& shape, NodeId where, const std::string& what) {
  if (!a.ok) return false;
  uint64_t want = 1;
  for (uint32_t k : shape) want *= k;
  bool same = a.shape == shape || (a.shape.size() == 1 && shape.size() == 1 && a.shape[0] == shape[0]);
  if (!same) {
    arrayError(where,
               what + " has " + std::to_string(want) + " element(s)" +
                   (shape.size() > 1 ? " (" + shapeText(shape) + ")" : "") + ", but the value has " +
                   std::to_string(a.elems.size()) + (a.shape.size() > 1 ? " (" + shapeText(a.shape) + ")" : ""),
               "one value is needed for every element");
    return false;
  }
  auto sort = [](Type type) {
    return type == Type::Long ? Type::Integer : type;
  };
  if (a.arrayType != Type::Error && t != Type::Error &&
      sort(a.arrayType) != sort(t)) {  // LRM 5.7: array assignment needs equal element types
    arrayError(where,
               what + " has " + std::string(typeName(t)) + " elements, but the array assigned to it has " +
                   std::string(typeName(a.arrayType)) + " elements",
               "the element types differ");
    return false;
  }
  bool ok = true;
  for (HExprId& e : a.elems) {
    e = toType(e, t);
    ok = ok && !isError(e);
  }
  return ok;
}

// The flat cell of indices `idx` into an array with dimensions `dims` (row-major), or
// -1 if one index is outside its dimension.
HExprId Analyzer::flatIndex(const std::vector<HDim>& dims, const ScratchVec<HExprId>& idx, NodeId n) {
  HExprId flat, valid;
  for (size_t k = 0; k < dims.size(); ++k) {
    HExprId left = intImm(static_cast<int32_t>(dims[k].left), n);
    HExprId cell = dims[k].descending() ? add(HOp::Sub, Type::Integer, left.v, idx[k].v, n)
                                        : add(HOp::Sub, Type::Integer, idx[k].v, left.v, n);
    HExprId ok =
        add(HOp::LogAnd, Type::Integer, add(HOp::CmpGe, Type::Integer, cell.v, intImm(0, n).v, n).v,
            add(HOp::CmpLt, Type::Integer, cell.v, intImm(static_cast<int32_t>(dims[k].count()), n).v, n).v, n);
    flat = k == 0 ? cell
                  : add(HOp::Add, Type::Integer,
                        add(HOp::Mul, Type::Integer, flat.v, intImm(static_cast<int32_t>(dims[k].count()), n).v, n).v,
                        cell.v, n);
    valid = k == 0 ? ok : add(HOp::LogAnd, Type::Integer, valid.v, ok.v, n);
  }
  return select(valid, flat, intImm(-1, n), Type::Integer, n);
}

// `a[i][j]...`: the base and the index expressions, outermost first.
NodeId Analyzer::indexChain(NodeId n, ScratchVec<NodeId>& idx) {
  while (ast_.kind(n) == NodeKind::Index) {
    idx.push_back(ast_.rhsNode(n));
    n = unwrap(ast_.lhsNode(n));
  }
  std::reverse(idx.begin(), idx.end());
  return n;
}

bool Analyzer::rankOk(size_t want, size_t got, NodeId n, Symbol name, const char* what) {
  if (want == got) return true;
  arrayError(n,
             std::string(what) + " `" + str(name) + "` has " + std::to_string(want) + " dimension(s), but " +
                 std::to_string(got) + " index(es) are given",
             got < want ? "select one element: give an index for every dimension" : "too many indices");
  return false;
}

// One index of the array `name`, which `what` calls it; an error expression after a diagnostic.
HExprId Analyzer::arrayIndex(NodeId n, const char* what, Symbol name, Ctx& c) {
  const HExprId e = expr(n, c);
  if (isError(e) || !isConstant(e) || m_.type(e) != Type::Real) return toInt(e);
  ConstValue v;
  if (constValue(e, v) && std::isfinite(v.r)) return toInt(e);
  if (v.type == Type::Real)
    arrayError(n, "the index of " + std::string(what) + " `" + str(name) + "` is not a finite number",
               "an index must be finite");
  return errorExpr(n);
}

// An element of an array variable: one index per dimension.
HExprId Analyzer::varElement(NodeId n, uint32_t var, const ScratchVec<NodeId>& idxNodes, Ctx& c) {
  const Symbol name = m_.vars[var].name;  // (an index may add hidden variables: no reference into the table)
  if (!rankOk(m_.vars[var].dims.size(), idxNodes.size(), n, name, "array")) return errorExpr(n);
  ScratchVec<HExprId> idx;
  for (NodeId in : idxNodes) idx.push_back(arrayIndex(in, "array", name, c));
  if (std::ranges::any_of(idx, [&](HExprId e) { return isError(e); })) return errorExpr(n);
  return idx.size() == 1 ? idx[0] : flatIndex(m_.vars[var].dims, idx, n);
}

// The flat cells of the slice `v[i]...` (fewer indices than dimensions, LRM 5.7): one per
// element of the remaining dimensions, row-major; -1 (no cell) when a leading index is
// outside its dimension. `shape` gets the slice's dimensions.
bool Analyzer::sliceCells(NodeId n, uint32_t var, const ScratchVec<NodeId>& idxNodes, Ctx& c,
                          ScratchVec<HExprId>& cells, ScratchVec<uint32_t>& shape) {
  const std::vector<HDim> dims = m_.vars[var].dims;
  ScratchVec<HExprId> idx;
  for (NodeId in : idxNodes) {
    HExprId e = toInt(expr(in, c));
    if (isError(e)) return false;
    idx.push_back(e);
  }
  std::vector<HDim> lead(dims.begin(), dims.begin() + static_cast<std::ptrdiff_t>(idx.size()));
  HExprId at = flatIndex(lead, idx, n);
  uint32_t rest = 1;
  for (size_t k = idx.size(); k < dims.size(); ++k) {
    rest *= dims[k].count();
    shape.push_back(dims[k].count());
  }
  HExprId inside = add(HOp::CmpGe, Type::Integer, at.v, intImm(0, n).v, n);
  HExprId base = add(HOp::Mul, Type::Integer, at.v, intImm(static_cast<int32_t>(rest), n).v, n);
  for (uint32_t r = 0; r < rest; ++r)
    cells.push_back(select(inside, add(HOp::Add, Type::Integer, base.v, intImm(static_cast<int32_t>(r), n).v, n),
                           intImm(-1, n), Type::Integer, n));
  return true;
}

// An element of an array parameter: the element's own expression for constant
// indices, else a selection among the elements (0 outside the array): also by a parameter, whose value a card can change
// and an `if` may keep away, but for where a constant is asked for.
HExprId Analyzer::paramElement(NodeId n, uint32_t pi, const ScratchVec<NodeId>& idxNodes, Ctx& c) {
  const HParam& p = m_.params[pi];
  if (!rankOk(p.dims.size(), idxNodes.size(), n, p.name, "parameter array")) return errorExpr(n);
  ScratchVec<HExprId> idx;
  bool allConst = true;
  int64_t flat = 0;
  for (size_t k = 0; k < idxNodes.size(); ++k) {
    const HExprId e = arrayIndex(idxNodes[k], "parameter array", p.name, c);
    if (isError(e)) return e;
    idx.push_back(e);
    const bool fixed = isConstant(e) && (c.mode == Ctx::Constant || !usesParam(e));
    const auto v = fixed ? quietConst(e) : std::nullopt;
    allConst = allConst && v;
    if (!v) continue;
    const int64_t cell = p.dims[k].cell(v->i);
    if (cell < 0) {
      arrayError(idxNodes[k],
                 "index " + std::to_string(v->i) + " is outside parameter array `" + str(p.name) + "` [" +
                     std::to_string(p.dims[k].left) + ":" + std::to_string(p.dims[k].right) + "]",
                 "outside the array");
      return errorExpr(n);
    }
    flat = flat * p.dims[k].count() + cell;
  }
  if (p.elems.size() != shapeCount(p.dims)) return errorExpr(n);
  if (allConst) return p.elems[static_cast<size_t>(flat)];
  const HExprId at = flatIndex(p.dims, idx, n);
  HExprId result = p.type == Type::String ? stringImm("", n)
                   : p.type == Type::Long ? longConst(0, p.longShape, n)
                                          : toType(intImm(0, n), p.type);
  for (size_t k = p.elems.size(); k-- > 0;)
    result = select(add(HOp::CmpEq, Type::Integer, at.v, intImm(static_cast<int32_t>(k), n).v, n), p.elems[k], result,
                    p.type, n);
  return result;
}

size_t Analyzer::shapeCount(const std::vector<HDim>& dims) {
  size_t n = 1;
  for (const HDim& d : dims) n *= d.count();
  return n;
}

// var = array value: every element is computed first (into temporaries when there is
// more than one, so `x = '{x[1], x[0]}` swaps), then stored.
HStmtId Analyzer::arrayAssign(uint32_t var, const ArrayVal& a, Ctx& c, NodeId n) {
  const HVar v = m_.vars[var];
  ScratchVec<uint32_t> ids;
  ScratchVec<HExprId> values = a.elems;
  if (values.size() > 1)
    for (HExprId& e : values) {
      if (m_.op(e) == HOp::Const || m_.op(e) == HOp::IntImm || m_.op(e) == HOp::ParamRef) continue;
      uint32_t t = hiddenVar(v.type, n, c.function);
      ids.push_back(addStmt(HStmtKind::Assign, t, e.v, 0, n).v);
      e = add(HOp::VarRef, v.type, t, 0, n);
    }
  for (uint32_t k = 0; k < values.size(); ++k)
    ids.push_back(addStmt(HStmtKind::AssignIndex, var, values[k].v, cellIndexExpr(v, k, n).v, n).v);
  return blockOf(ids, n);
}

}  // namespace vams::sema
