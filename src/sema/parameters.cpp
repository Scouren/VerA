// Parameters (LRM 3.4): defaults, types, value ranges, arrays, aliases, those of blocks and functions, and the
// evaluation of constant expressions.
#include "analyzer.h"

#include <algorithm>

namespace vams::sema {

// The parameter that holds a geometry system parameter of this module (`$xposition`,
// `$yposition`, `$angle`, `$hflip`, `$vflip`), declared by an alias of it; else kNone32.
uint32_t Analyzer::geometryParam(std::string_view name) const {
  for (uint32_t i = 0; i < m_.params.size(); ++i)
    if (str(m_.params[i].name) == name) return i;
  return kNone32;
}

uint32_t Analyzer::declareGeometryParam(std::string_view name, NodeId where) {
  HParam p;
  p.name = c_.strings.intern(name);
  p.type = Type::Real;
  p.node = where;
  p.rangeNode = where;
  bool flip = name == "$hflip" || name == "$vflip";
  double v = flip ? 1.0 : 0.0;
  p.init = add(HOp::Const, Type::Real, c_.pool.getReal(v).v, 0, where);
  p.value = ConstValue::real(v);
  p.values.push_back(p.value);
  // Table 9-29: 0 <= $angle < 360; a flip is +1 or -1.
  if (name == "$angle") p.ranges.push_back(HValueRange{false, HRange{true, 0.0, 360.0, true, false}});
  if (flip) {
    p.ranges.push_back(HValueRange{false, HRange{true, -1.0, 1.0, true, true}});
    p.ranges.push_back(HValueRange{true, HRange{true, -1.0, 1.0, false, false}});
  }
  if (!p.ranges.empty()) p.range = p.ranges[0].r;
  uint32_t index = static_cast<uint32_t>(m_.params.size());
  m_.params.push_back(p);
  paramValues_.push_back(p.value);
  return index;
}

// aliasparam name = target;  (LRM 3.4.7)
void Analyzer::aliasDecl(NodeId n) {
  uint32_t tok = ast_.mainToken(n);
  NodeId target = unwrap(ast_.lhsNode(n));
  HAlias al;
  al.name = sym(tok);
  al.node = n;
  uint32_t ttok = ast_.mainToken(target);
  if (ast_.kind(target) == NodeKind::Call && c_.ts.kind(ttok) == TK::SystemIdentifier && ast_.list(target).empty()) {
    static constexpr std::string_view kSystem[] = {"$mfactor", "$xposition", "$yposition",
                                                   "$angle",   "$hflip",     "$vflip"};
    if (std::find(std::begin(kSystem), std::end(kSystem), text(ttok)) == std::end(kSystem)) {
      c_.diags.report(DiagId::SemaParamAlias, span(target))
          .arg(text(tok))
          .arg("`" + std::string(text(ttok)) + "` is not a system parameter")
          .label("not a parameter");
      return;
    }
    al.system = sym(ttok);
    // The geometry of a module a card can set through the alias (LRM 3.4.7, 9.18): a
    // parameter `$xposition` (`$angle`, ...) of the module, which the reads of the system
    // function read, so every output (interpreter, compiled models, OSDI) takes it as a
    // parameter. `$mfactor` stays the instance's multiplicity (vams_env.mfactor).
    if (text(ttok) != "$mfactor") {
      uint32_t gp = geometryParam(text(ttok));
      if (gp == kNone32) gp = declareGeometryParam(text(ttok), target);
      al.param = gp;
      al.system = Symbol();
    }
  } else if (ast_.kind(target) == NodeKind::Ident) {
    const Entity* e = scope_.find(sym(ttok));
    if (!e) {
      unknownName("parameter", ttok);
      return;
    }
    if (e->kind != Entity::Param) {
      c_.diags.report(DiagId::SemaParamAlias, span(target))
          .arg(text(tok))
          .arg("`" + std::string(text(ttok)) + "` is a " + kindName(e->kind) + ", not a parameter")
          .label("not a parameter");
      return;
    }
    al.param = e->index;
  } else {
    if (ast_.kind(target) != NodeKind::Error)
      c_.diags.report(DiagId::SemaParamAlias, span(target))
          .arg(text(tok))
          .arg("the target is the name of a parameter")
          .label("not a parameter name");
    return;
  }
  if (declare(al.name, Entity{Entity::Alias, static_cast<uint32_t>(m_.aliases.size()), tok}, "parameter alias"))
    m_.aliases.push_back(al);
}

// Parameters of a named block or an analog function (LRM 3.4, A.2.8 block_item_declaration): constants of that scope,
// not parameters of the module (no card or instance sets them). `block` names the block, for `block.name` from
// outside it.
void Analyzer::localParamGroup(NodeId g, size_t mark, Symbol block) {
  if (c_.ts.kind(ast_.mainToken(g)) == TK::KwSpecparam) {
    unimplemented(g);
    return;
  }
  TK typeTok = TK::Eof;
  for (uint32_t pc : ast_.list(g)) {
    NodeId pn(pc);
    if (ast_.kind(pn) == NodeKind::Modifier) {
      TK k = c_.ts.kind(ast_.mainToken(pn));
      if (k == TK::KwReal || k == TK::KwInteger || k == TK::KwString)
        typeTok = k;
      else if (k == TK::KwTime || k == TK::KwRealtime)
        typeTok = k == TK::KwTime ? TK::KwInteger : TK::KwReal;
      else
        unimplemented(pn);
      continue;
    }
    if (ast_.kind(pn) != NodeKind::ParamDecl) {
      unimplemented(pn);
      continue;
    }
    ParamDeclView v{ast_, pn};
    if (v.hasRange()) {  // value ranges, dimensions: a localparam of the module, named `block.name`
      localMark_ = mark;
      localBlock_ = block.valid() ? block : !m_.functions.empty() ? m_.functions.back().name : m_.name;
      localIsBlock_ = block.valid();
      std::swap(localGroup_, localOn_);
      paramDecl(pn, typeTok);
      std::swap(localGroup_, localOn_);
      localMark_ = SIZE_MAX;
      continue;
    }
    Ctx cc;
    cc.mode = Ctx::Constant;
    HExprId init = expr(v.init(), cc);
    Type t = typeTok == TK::KwReal      ? Type::Real
             : typeTok == TK::KwInteger ? Type::Integer
             : typeTok == TK::KwString  ? Type::String
                                        : m_.type(init);
    if (!isError(init)) init = toType(init, t);
    uint32_t tok = v.nameToken();
    Entity ent{Entity::Const, static_cast<uint32_t>(localConsts_.size()), tok};
    localConsts_.push_back(init);
    declareLocal(sym(tok), ent, mark);
    if (block.valid()) blockMembers_[{block.v, sym(tok).v}] = ent;
  }
}

void Analyzer::paramDecl(NodeId n, TK typeTok) {
  const bool outer = std::exchange(paramDecl_, true);
  declareParam(n, typeTok);
  paramDecl_ = outer;
}

void Analyzer::declareParam(NodeId n, TK typeTok) {
  ParamDeclView v{ast_, n};
  uint32_t nameTok = v.nameToken();
  HParam p;
  p.name = sym(nameTok);
  p.node = n;
  Ctx c;
  c.mode = Ctx::Constant;
  // What follows the name: dimensions and value-range clauses (a single `from` interval
  // is the node itself).
  ScratchVec<NodeId> clauses;
  if (v.hasRange()) {
    NodeId r = v.range();
    if (ast_.kind(r) == NodeKind::ParamSpec) {
      for (uint32_t ch : ast_.list(r)) {
        NodeId cn(ch);
        if (ast_.kind(cn) == NodeKind::Range) {
          HDim dim;
          if (constDim(cn, dim))
            p.dims.push_back(dim);
          else
            p.dims.push_back(HDim{});
        } else {
          clauses.push_back(cn);
        }
      }
    } else {
      clauses.push_back(r);
    }
  }
  if (p.isArray()) {  // parameter real p[0:3] = '{...} (LRM 3.4.4)
    if (typeTok == TK::Eof) {
      c_.diags.report(DiagId::SemaArrayValue, DiagSpan::token(nameTok))
          .arg("parameter array `" + str(p.name) + "` has no type")
          .label("an array parameter needs a type")
          .help("write `parameter real " + str(p.name) + "[...] = '{...};`");
      p.dims.clear();
      p.type = Type::Error;
    } else {
      p.type = typeTok == TK::KwReal ? Type::Real : typeTok == TK::KwInteger ? Type::Integer : Type::String;
      ArrayVal a = arrayValue(v.init(), c);
      if (fitArray(a, p.type, shapeOf(p.dims), v.init(), "parameter array `" + str(p.name) + "`")) {
        p.elems.assign(a.elems.begin(), a.elems.end());
        for (HExprId& e : p.elems) {
          ConstValue ev;
          p.values.push_back(constValue(e, ev) ? convertConst(ev, p.type) : ConstValue{});
          // An element is an integer, not the literal that gives it: 32'hFFFFFFFF is -1 (IEEE 1364 3.9).
          if (p.values.back().type == Type::Integer && !usesParam(e))
            e = intImm(static_cast<int32_t>(p.values.back().i), m_.nodeOf(e));
        }
        p.value = p.values.empty() ? ConstValue{} : p.values[0];
      } else {
        p.dims.clear();  // poisoned: later uses report nothing more
        p.type = Type::Error;
      }
    }
  } else {
    if (isPattern(unwrap(v.init()))) {
      arrayValue(v.init(), c);
      arrayError(v.init(), "parameter `" + str(p.name) + "` is not an array",
                 "an assignment pattern initialises an array parameter `p[left:right]`");
    }
    HExprId init = isPattern(unwrap(v.init())) ? errorExpr(v.init()) : expr(v.init(), c);
    p.type = typeTok == TK::KwReal      ? Type::Real
             : typeTok == TK::KwInteger ? Type::Integer
             : typeTok == TK::KwString
                 ? Type::String
                 : (m_.type(init) == Type::Error ? Type::Real : m_.type(init));  // untyped: the default's type
    if (typeTok == TK::Eof && p.type == Type::String &&
        c_.language != Language::Verilog) {  // LRM 3.4.1: a string parameter is declared `string`
      c_.diags.report(DiagId::SemaTypeMismatch, span(v.init()))
          .arg("a number (an untyped parameter is numeric)")
          .arg("a string")
          .help("declare it `parameter string " + str(p.name) + " = ...;`");
      init = errorExpr(v.init());
      p.type = Type::Error;
    }
    if (p.type != Type::String && !isError(init) &&
        m_.type(init) == Type::String) {  // LRM 3.4: a string is no value of a numeric parameter
      c_.diags.report(DiagId::SemaTypeMismatch, span(v.init()))
          .arg(aType(p.type))
          .arg("a string")
          .label("the default of a numeric parameter");
      init = errorExpr(v.init());
    }
    if (rangeWidth_ && p.type == Type::Integer && !isError(init) && m_.type(init) != Type::String) {
      // A ranged parameter: the value at the range's width (zero- or sign-extended).
      const uint32_t shape = rangeWidth_ | (rangeSigned_ ? kSignedShape : 0);
      const HExprId x = m_.type(init) == Type::Real ? toInt(init) : init;
      const uint32_t own = operandShape(x), context = std::max(widthOf(own), rangeWidth_) | (own & kSignedShape);
      const HExprId wide = norm(longValue(inContext(x, context)), shape);
      if (rangeWidth_ > 32) {
        p.type = Type::Long;
        init = wide;
      } else {
        init = fold(add(HOp::Cvt, Type::Integer, wide.v, 0, m_.nodeOf(init)));
      }
      p.longShape = shape;
      p.ranged = true;
    }
    p.init = toType(init, p.type);
    // A parameter without a type or a range takes the width of its value (IEEE 1364
    // 12.2): `parameter p = 4'shf;` is 4 bits, so a self-determined use ($clog2, `%s`)
    // sees 4'hf, not a 32-bit -1.
    if (typeTok == TK::Eof && !rangeWidth_ && p.type == Type::Integer && !isError(init) &&
        m_.type(init) == Type::Integer && isSized(init))
      p.longShape = shapeOf(init);
    if (p.type == Type::Long && !p.longShape) p.longShape = shapeOf(init);
    p.local = localGroup_;
    // A default that divides by zero only through a parameter: an error only if the default
    // is ever used, which a card or an override may prevent (LRM 4.2.4, 6.3.4); the set-up
    // computes it then.
    bool deferred = false;
    if (!isError(p.init) && usesParam(p.init)) {
      auto r = evalConst(m_, p.init, paramValues_, c_.pool);
      deferred = !r && r.error().kind == ConstEvalError::DivByZero;
    }
    if (!deferred && constValue(p.init, p.value)) p.value = convertConst(p.value, p.type);
    p.values.push_back(p.value);
  }
  valueRanges(p, clauses, c);
  for (size_t k = 0; k < p.values.size(); ++k) {
    const ConstValue& val = p.values[k];
    if (val.type == Type::Error || p.allows(val)) continue;
    if (c_.benchParams && c_.benchParams->count(str(p.name)))
      break;  // the run gives another value, which it checks (LRM 3.4.2)
    NodeId where = p.isArray() ? m_.nodeOf(p.elems[k]) : v.init();
    c_.diags.report(DiagId::ConstOutOfRange, span(where))
        .arg(formatConst(val, c_.strings))
        .arg(str(p.name))
        .arg(formatRanges(p, c_.strings))
        .label("this default is outside the range")
        .secondary(span(p.rangeNode), "range declared here")
        .note("`(` and `)` exclude the bound, `[` and `]` include it");
    break;
  }
  uint32_t index = static_cast<uint32_t>(m_.params.size());
  Symbol name = p.name;
  paramValues_.push_back(p.value);
  const Entity ent{Entity::Param, index, nameTok};
  if (localMark_ != SIZE_MAX) {
    p.name = c_.strings.intern(str(localBlock_) + "." + str(name));
    p.local = true;
    m_.params.push_back(std::move(p));
    declareLocal(name, ent, localMark_);
    if (localIsBlock_) blockMembers_[{localBlock_.v, name.v}] = ent;
    return;
  }
  m_.params.push_back(std::move(p));
  declare(name, ent, "parameter");
}

// The value-range clauses of a parameter (LRM 3.4.2): intervals and single values for a
// number, string sets for a string.
void Analyzer::valueRanges(HParam& p, const ScratchVec<NodeId>& clauses, Ctx& c) {
  for (NodeId cn : clauses) {
    if (!p.rangeNode.valid()) p.rangeNode = cn;
    bool exclude = c_.ts.kind(ast_.mainToken(cn)) == TK::KwExclude;
    if (ast_.kind(cn) == NodeKind::ParamRange) {
      ParamRangeView rv{ast_, cn};
      if (p.type == Type::String) {
        c_.diags.report(DiagId::SemaValueRange, span(cn))
            .arg(str(p.name))
            .arg("an interval does not apply to a string")
            .label("a string parameter")
            .help("restrict a string with a set: `from '{\"a\", \"b\"}`");
        continue;
      }
      HExprId lo = toReal(expr(rv.lo(), c)), hi = toReal(expr(rv.hi(), c));
      ConstValue lov, hiv;
      if (!constValue(lo, lov) || !constValue(hi, hiv)) continue;
      HRange r{true, lov.asReal(), hiv.asReal(), rv.loInclusive(), rv.hiInclusive()};
      if (!usesParam(lo) && !usesParam(hi) && !(r.lo < r.hi)) {
        c_.diags.report(DiagId::SemaValueRange, span(cn))
            .arg(str(p.name))
            .arg("its first bound shall be smaller than the second (LRM 3.4.2)")
            .label("no interval");
        continue;
      }
      if (usesParam(lo)) r.loExpr = lo;
      if (usesParam(hi)) r.hiExpr = hi;
      if (!exclude && !p.range.present) p.range = r;
      p.ranges.push_back(HValueRange{exclude, r});
      continue;
    }
    if (ast_.kind(cn) != NodeKind::ParamValueSet) continue;
    NodeId what = unwrap(ast_.lhsNode(cn));
    if (isPattern(what)) {  // from '{"a", "b"}: strings only (A.2.5)
      ArrayVal a = arrayValue(what, c);
      if (!a.ok) continue;
      bool strings = true;
      for (HExprId e : a.elems) strings = strings && m_.type(e) == Type::String;
      if (!strings || a.shape.size() != 1) {
        c_.diags.report(DiagId::SemaValueRange, span(what))
            .arg(str(p.name))
            .arg("a set `'{...}` holds strings only")
            .label("not a list of strings")
            .help("restrict a number with an interval: `from [lo:hi]`");
        continue;
      }
      if (p.type != Type::String) {
        c_.diags.report(DiagId::SemaValueRange, span(what))
            .arg(str(p.name))
            .arg("a set of strings restricts a string parameter")
            .label(std::string("the parameter is ") + aType(p.type));
        continue;
      }
      std::vector<Symbol>& set = exclude ? p.excludeStrings : p.fromStrings;
      if (!exclude) p.fromStringSet = true;
      for (HExprId e : a.elems) {
        ConstValue sv;
        if (constValue(e, sv)) set.push_back(sv.s);
      }
      continue;
    }
    // exclude value
    HExprId e = expr(what, c);
    if (isError(e)) continue;
    if (p.type == Type::String || m_.type(e) == Type::String) {
      c_.diags.report(DiagId::SemaValueRange, span(what))
          .arg(str(p.name))
          .arg("a single excluded value is a number")
          .label("not a number")
          .help("exclude strings with a set: `exclude '{\"\"}`");
      continue;
    }
    ConstValue ev;
    e = toReal(e);
    if (!constValue(e, ev)) continue;
    HRange r{true, ev.asReal(), ev.asReal(), true, true};
    if (usesParam(e)) r.loExpr = r.hiExpr = e;
    p.ranges.push_back(HValueRange{true, r});
  }
}

// A constant whose value shapes the module was computed from parameters: theirs are fixed.
void Analyzer::shapedBy(HExprId e) {
  const NodeId n = m_.nodeOf(e);
  if (!n.valid()) return;
  for (uint32_t t = ast_.firstToken(n), last = ast_.lastToken(n); t <= last; ++t)
    if (c_.ts.kind(t) == TK::Identifier)
      if (const Entity* found = scope_.find(sym(t)); found && found->kind == Entity::Param)
        m_.params[found->index].compileTime = true;
}

// Evaluates a constant expression, reporting evaluation errors.
bool Analyzer::constValue(HExprId e, ConstValue& out) {
  if (!e.valid() || isError(e)) return false;
  auto result = evalConst(m_, e, paramValues_, c_.pool);
  if (result) {
    out = *result;
    if (!paramDecl_ && usesParam(e)) shapedBy(e);
    return true;
  }
  const ConstEvalError& err = result.error();
  DiagSpan where = span(m_.nodeOf(err.where.valid() ? err.where : e));
  switch (err.kind) {
    case ConstEvalError::DivByZero:
      c_.diags.report(DiagId::ConstDivByZero, where)
          .label("the divisor evaluates to 0")
          .help("if the divisor is a parameter, exclude zero from its range: `from (0:inf)`");
      break;
    case ConstEvalError::StepLimit:
      c_.diags.report(DiagId::ConstStepLimit, where).arg(static_cast<long long>(kConstEvalStepLimit));
      break;
    case ConstEvalError::NotConstant: c_.diags.report(DiagId::ConstNotConstant, where).arg("this expression"); break;
    case ConstEvalError::None: break;  // poisoned operand: already reported
  }
  return false;
}

}  // namespace vams::sema
