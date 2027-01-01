// Parameters (LRM 3.4): defaults, types, value ranges, arrays, aliases, those of blocks and functions, and the
// evaluation of constant expressions.
#include "analyzer.h"

#include <algorithm>

#include "vams/sim/device.h"  // kPublishedSimParams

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
  p.init = realImm(v, where);
  p.value = ConstValue::real(v);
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

// `$simparam("tnom")` with the name of a number that the simulator publishes; else null.
const PublishedSimParam* Analyzer::simulatorNumber(NodeId call) const {
  if (ast_.kind(call) != NodeKind::Call || text(ast_.mainToken(call)) != "$simparam") return nullptr;
  const std::span<const uint32_t> args = ast_.list(call);
  if (args.empty() || ast_.kind(unwrap(NodeId(args[0]))) != NodeKind::StringLit) return nullptr;
  const std::string_view quoted = text(ast_.mainToken(unwrap(NodeId(args[0]))));
  for (const PublishedSimParam& p : kPublishedSimParams)
    if (p.kind == PublishedSimParam::Number && quoted.size() > 2 && quoted.substr(1, quoted.size() - 2) == p.name)
      return &p;
  return nullptr;
}

// `parameter real tnom = $simparam("tnom")` (LRM 9.15): the value is the simulator's, known when a card is set up. It is
// a parameter of the module, `$simparam.tnom`, that the simulator gives and this default reads like any other before it.
void Analyzer::declareSimParams(NodeId init) {
  if (const PublishedSimParam* s = simulatorNumber(init)) {
    const std::string name = std::string(kSimParamPrefix) + std::string(s->name);
    if (geometryParam(name) != kNone32) return;
    HParam& p = m_.params.emplace_back();
    p.name = c_.strings.intern(name);
    p.node = p.rangeNode = init;
    p.init = realImm(s->value, init);
    p.value = ConstValue::real(s->value);
    paramValues_.push_back(p.value);
    return;
  }
  ast_.forEachChild(init, [&](NodeId child) { declareSimParams(child); });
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

// The type that `real`, `integer` or `string` says.
static Type typeOf(TK keyword) {
  return keyword == TK::KwReal ? Type::Real : keyword == TK::KwInteger ? Type::Integer : Type::String;
}

// `parameter real a = 1, b = 2;`, `localparam`, `parameter [7:0] p` at module level: a type qualifier applies to every
// name of the group. A specparam is a constant of the module (IEEE 1364 4.10.3).
void Analyzer::paramGroup(NodeId n) {
  const TK keyword = c_.ts.kind(ast_.mainToken(n));
  if (keyword == TK::KwSpecparam && c_.language != Language::VerilogAMS) return unimplemented(n);
  ParamForm form;
  form.local = keyword == TK::KwLocalparam || keyword == TK::KwSpecparam;
  for (uint32_t child : ast_.list(n)) {
    if (ast_.kind(NodeId(child)) == NodeKind::ParamDecl)
      declareParam(NodeId(child), form);
    else if (!paramQualifier(NodeId(child), form))
      unimplemented(NodeId(child));
  }
}

// Parameters of a named block or an analog function (LRM 3.4, A.2.8 block_item_declaration): constants of that scope,
// not parameters of the module (no card or instance sets them). `block` names the block, for `block.name` from
// outside it.
void Analyzer::localParamGroup(NodeId n, size_t mark, Symbol block) {
  if (c_.ts.kind(ast_.mainToken(n)) == TK::KwSpecparam) return unimplemented(n);
  ParamForm form;
  form.local = true;
  form.mark = mark;
  form.block = block;
  for (uint32_t child : ast_.list(n)) {
    const NodeId pn(child);
    if (ast_.kind(pn) == NodeKind::ParamDecl) {
      if (ParamDeclView{ast_, pn}
              .hasRange())  // value ranges, dimensions: a localparam of the module, named `block.name`
        declareParam(pn, form);
      else
        localConstant(pn, form);
    } else if (!paramQualifier(pn, form)) {
      unimplemented(pn);
    }
  }
}

// A type qualifier of a group; false: none that is understood.
bool Analyzer::paramQualifier(NodeId n, ParamForm& form) {
  const bool verilog = c_.language == Language::Verilog;
  if (ast_.kind(n) == NodeKind::Range) {  // `parameter [7:0] p` (1364 12.2): an integer of the range's width
    if (verilog || (form.type != TK::Eof && form.type != TK::KwInteger)) return false;
    int64_t left = 0, right = 0;
    if (!genvarValue(ast_.lhsNode(n), left) || !genvarValue(ast_.rhsNode(n), right)) return true;  // reported
    const uint64_t width = HDim{left, right}.size();
    if (width > kMostBits) return tooManyBits(n, width), true;
    form.rangeWidth = static_cast<uint32_t>(width);
    form.type = TK::KwInteger;
    return true;
  }
  if (ast_.kind(n) != NodeKind::Modifier) return false;
  switch (const TK k = c_.ts.kind(ast_.mainToken(n))) {
    case TK::KwReal:
    case TK::KwInteger:
    case TK::KwString: form.type = k; return true;
    case TK::KwTime:  // an integer, and `realtime` a real (1364 4.10.1, 12.2)
    case TK::KwRealtime: form.type = k == TK::KwTime ? TK::KwInteger : TK::KwReal; return !verilog;
    case TK::KwSigned:  // `parameter signed p = 5`
      if (verilog || form.type != TK::Eof) return false;
      form.type = TK::KwInteger;
      form.isSigned = true;
      return true;
    default: return false;
  }
}

void Analyzer::localConstant(NodeId n, const ParamForm& form) {
  const ParamDeclView v{ast_, n};
  Ctx cc = constantCtx();
  HExprId init = expr(v.init(), cc);
  if (!isError(init) && form.rangeWidth != 0)
    init = rangedValue(init, form.rangeWidth | (form.isSigned ? kSignedShape : 0));
  else if (!isError(init) && form.type != TK::Eof)
    init = toType(init, typeOf(form.type));
  const uint32_t tok = v.nameToken();
  const Entity constant{Entity::Const, static_cast<uint32_t>(localConsts_.size()), tok};
  localConsts_.push_back(init);
  declareLocal(sym(tok), constant, form.mark);
  if (form.block.valid()) blockMembers_[{form.block.v, sym(tok).v}] = constant;
}

// One name of a parameter group: `p[0:3] = default from [a:b] exclude c`.
void Analyzer::declareParam(NodeId n, const ParamForm& form) {
  const bool ofModule = form.mark == SIZE_MAX;
  paramDecl_ = true;
  paramInit_ = ofModule;
  const ParamDeclView v{ast_, n};
  const uint32_t nameTok = v.nameToken();
  if (v.init().valid()) declareSimParams(v.init());
  const uint32_t index = static_cast<uint32_t>(m_.params.size());
  HParam& p = m_.params.emplace_back();  // in place: nothing below adds a parameter
  p.name = sym(nameTok);
  p.node = n;
  p.local = form.local;
  ScratchVec<NodeId> clauses;
  if (v.hasRange()) paramSpec(v.range(), p, clauses);
  ScratchVec<ConstValue> elements;  // of an array
  if (p.isArray())
    arrayDefault(p, v, form, elements);
  else
    scalarDefault(p, v, form);
  valueRanges(p, clauses);
  checkDefault(p, v, p.isArray() ? std::span<const ConstValue>(elements) : std::span(&p.value, 1));
  paramDecl_ = paramInit_ = false;

  const Symbol name = p.name;
  const Entity entity{Entity::Param, index, nameTok};
  if (!ofModule) {
    const Symbol owner = form.block.valid() ? form.block : !m_.functions.empty() ? m_.functions.back().name : m_.name;
    p.name = c_.strings.intern(str(owner) + "." + str(name));
  }
  paramValues_.push_back(p.value);
  if (ofModule) {
    if (c_.elementParameters && !p.local && p.isArray() && p.type != Type::String) declareElements(index, elements);
    if (wideDefault_.valid()) declareWords(index);
    declare(name, entity, "parameter");
    return;
  }
  if (wideDefault_.valid()) declareWords(index);
  declareLocal(name, entity, form.mark);
  if (form.block.valid()) blockMembers_[{form.block.v, name.v}] = entity;
}

// A parameter of more than 32 bits is a real to a card, and integers of 32 bits after it to the module: those of its default where the
// value is the default's, else those of the number that the card gives.
void Analyzer::declareWords(uint32_t index) {
  const HExprId value = std::exchange(wideDefault_, HExprId());
  const HParam of = m_.params[index];
  const NodeId n = m_.nodeOf(value);
  const uint32_t shape = of.longShape, width = widthOf(shape);
  m_.params[index].words = static_cast<uint32_t>(m_.params.size());
  const HExprId real = add(HOp::ParamRef, Type::Real, index, 0, n);
  const HExprId given = of.local ? real : rangedValue(real, shape);
  const HExprId same = add(HOp::CmpEq, Type::Integer, real.v, of.init.v, n);
  if (width > 64) m_.partsTaken[value.v] = m_.partsTaken[given.v] = (width + 31) / 32;
  const std::vector<uint32_t> bits = evalBits(m_, value, paramValues_, c_.pool, c_.strings);
  auto word = [&](HExprId x, uint32_t k) {
    if (x == value && !usesParam(value) && !bits.empty())
      return sizedLiteral(bits[k], std::min(width - 32 * k, 32u), n);
    return toInt(shifted(TK::Shr, x, intImm(static_cast<int32_t>(32 * k), n), width, n));
  };
  for (uint32_t k = 0; 32 * k < width; ++k) {
    HParam p;
    p.name = c_.strings.intern(str(of.name) + "$" + std::to_string(k));
    p.type = Type::Integer;
    p.longShape = std::min(width - 32 * k, 32u);
    p.local = true;
    p.node = of.node;
    p.init = word(value, k);
    if (!of.local) {  // without a choice: no word is made in an arm, where the next ones could not take from it
      const HExprId x = add(HOp::BitAnd, Type::Integer, p.init.v, add(HOp::Neg, Type::Integer, same.v, 0, n).v, n);
      const HExprId other = add(HOp::Sub, Type::Integer, same.v, intImm(1, n).v, n);
      p.init = add(HOp::BitOr, Type::Integer, x.v, add(HOp::BitAnd, Type::Integer, word(given, k).v, other.v, n).v, n);
    }
    p.value = ConstValue::integer(bits.empty() ? 0 : static_cast<int32_t>(bits[k]));
    paramValues_.push_back(p.value);
    m_.params.push_back(std::move(p));
  }
}

// The elements of parameter array `index` as parameters of their own.
void Analyzer::declareElements(uint32_t index, std::span<const ConstValue> values) {
  for (uint32_t k = 0; k < values.size(); ++k) {
    const HParam of = m_.params[index];
    std::string name = str(of.name);
    for (uint32_t d = 0, rest = k, block = static_cast<uint32_t>(values.size()); d < of.dims.size(); ++d) {
      block /= of.dims[d].count();
      const int64_t at = rest / block, left = of.dims[d].left, right = of.dims[d].right;
      name += "[" + std::to_string(left <= right ? left + at : left - at) + "]";
      rest %= block;
    }
    const uint32_t own = static_cast<uint32_t>(m_.params.size());
    HParam& p = m_.params.emplace_back();
    p.name = c_.strings.intern(name);
    p.type = of.type, p.init = of.elems[k], p.value = values[k], p.longShape = of.longShape;
    const bool wide = of.type == Type::Long;
    if (wide)
      wideDefault_ = p.init, p.type = Type::Real, p.init = toReal(p.init), p.value = convertConst(p.value, Type::Real);
    p.range = of.range, p.ranges = of.ranges, p.node = of.node, p.rangeNode = of.rangeNode;
    paramValues_.push_back(p.value);
    if (wide) declareWords(own);
    m_.params[index].elems[k] = paramRef(own, m_.nodeOf(of.elems[k]));
  }
}

// What follows the name of a parameter: dimensions and value-range clauses (a single `from`
// interval is the node itself).
void Analyzer::paramSpec(NodeId spec, HParam& p, ScratchVec<NodeId>& clauses) {
  if (ast_.kind(spec) != NodeKind::ParamSpec) return clauses.push_back(spec);
  for (uint32_t child : ast_.list(spec)) {
    if (ast_.kind(NodeId(child)) != NodeKind::Range) {
      clauses.push_back(NodeId(child));
      continue;
    }
    HDim dim;
    p.dims.push_back(constDim(NodeId(child), dim) ? dim : HDim{});  // reported: the rank is kept
  }
}

// parameter real p[0:3] = '{...} (LRM 3.4.4)
void Analyzer::arrayDefault(HParam& p, const ParamDeclView& v, const ParamForm& form,
                            ScratchVec<ConstValue>& elements) {
  p.type = Type::Error;  // poisoned until the value is right: later uses report nothing more
  if (form.type == TK::Eof) {
    c_.diags.report(DiagId::SemaArrayValue, DiagSpan::token(v.nameToken()))
        .arg("parameter array `" + str(p.name) + "` has no type")
        .label("an array parameter needs a type")
        .help("write `parameter real " + str(p.name) + "[...] = '{...};`");
    p.dims.clear();
    return;
  }
  Ctx c = constantCtx();
  const Type type = form.rangeWidth > 32 ? Type::Long : typeOf(form.type);
  ArrayVal a = arrayValue(v.init(), c);
  if (form.rangeWidth != 0 && a.arrayType == Type::Error) {
    p.longShape = form.rangeWidth | (form.isSigned ? kSignedShape : 0);
    for (HExprId& e : a.elems)
      if (!isError(e) && m_.type(e) != Type::String) e = rangedValue(e, p.longShape);
  }
  if (!fitArray(a, type, shapeOf(p.dims), v.init(), "parameter array `" + str(p.name) + "`")) {
    p.dims.clear();
    return;
  }
  p.type = type;
  p.elems.assign(a.elems.begin(), a.elems.end());
  for (HExprId& e : p.elems) {
    ConstValue value;
    elements.push_back(constValue(e, value) ? convertConst(value, type) : ConstValue{});
    // An element is an integer, not the literal that gives it: 32'hFFFFFFFF is -1 (IEEE 1364 3.9).
    if (elements.back().type == Type::Integer && !usesParam(e))
      e = intImm(static_cast<int32_t>(elements.back().i), m_.nodeOf(e));
  }
  if (!elements.empty()) p.value = elements[0];
}

void Analyzer::scalarDefault(HParam& p, const ParamDeclView& v, const ParamForm& form) {
  Ctx c = constantCtx();
  HExprId init;
  if (isPattern(unwrap(v.init()))) {
    arrayValue(v.init(), c);
    arrayError(v.init(), "parameter `" + str(p.name) + "` is not an array",
               "an assignment pattern initialises an array parameter `p[left:right]`");
    init = errorExpr(v.init());
  } else {
    init = expr(v.init(), c);
  }
  if (form.type != TK::Eof)
    p.type = typeOf(form.type);
  else
    p.type = isError(init) ? Type::Real : m_.type(init);  // untyped: the default's type
  if (form.type == TK::Eof && p.type == Type::String && c_.language != Language::Verilog) {  // LRM 3.4.1
    c_.diags.report(DiagId::SemaTypeMismatch, span(v.init()))
        .arg("a number (an untyped parameter is numeric)")
        .arg("a string")
        .help("declare it `parameter string " + str(p.name) + " = ...;`");
    init = errorExpr(v.init());
    p.type = Type::Error;
  }
  if (p.type == Type::Integer && isStringLiteral(init)) init = literalAsInt(init);  // LRM 3.3: to an integral type
  if (p.type != Type::String && !isError(init) && m_.type(init) == Type::String) {  // LRM 3.4
    c_.diags.report(DiagId::SemaTypeMismatch, span(v.init()))
        .arg(aType(p.type))
        .arg("a string")
        .label("the default of a numeric parameter");
    init = errorExpr(v.init());
  }
  if (form.rangeWidth != 0 && p.type == Type::Integer && !isError(init) && m_.type(init) != Type::String) {
    p.longShape = form.rangeWidth | (form.isSigned ? kSignedShape : 0);
    p.ranged = true;
    init = rangedValue(init, p.longShape);
    if (form.rangeWidth > 32) p.type = Type::Long;
  }
  // A parameter without a type or a range takes the width of its value (IEEE 1364 12.2): `parameter p = 4'shf;` is
  // 4 bits, so a self-determined use ($clog2, `%s`) sees 4'hf, not a 32-bit -1.
  if (form.type == TK::Eof && p.type == Type::Integer && !isError(init) && isSized(init)) p.longShape = shapeOf(init);
  if (p.type == Type::Long && !p.longShape) p.longShape = shapeOf(init);
  if (p.type == Type::Long) wideDefault_ = init, p.type = Type::Real;
  p.init = toType(init, p.type);

  // A default that divides by zero only through a parameter: an error only if the default is ever used, which a card
  // or an override may prevent (LRM 4.2.4, 6.3.4); the set-up computes it then.
  bool deferred = false;
  if (!isError(p.init) && usesParam(p.init)) {
    const auto r = evalConst(m_, p.init, paramValues_, c_.pool, c_.strings);
    deferred = !r && r.error().kind == ConstEvalError::DivByZero;
  }
  if (!deferred && constValue(p.init, p.value)) p.value = convertConst(p.value, p.type);
}

// The value of a parameter with a range (1364 12.2), at the range's width: an Integer or, beyond 32 bits, a Long.
HExprId Analyzer::rangedValue(HExprId init, uint32_t shape) {
  const NodeId n = m_.nodeOf(init);
  const uint32_t width = widthOf(shape);
  HExprId x = literalAsInt(init);
  if (m_.type(x) == Type::Real) {
    const HExprId whole = add(HOp::Cvt, Type::Long, x.v, 0, n);
    x = width <= 32 ? toInt(x) : width <= 64 ? fold(whole) : withShape(whole, shape);
  }
  const uint32_t own = operandShape(x), context = std::max(widthOf(own), width) | (own & kSignedShape);
  const HExprId value = widened(inContext(x, context), shape);
  return width <= 32 ? fold(add(HOp::Cvt, Type::Integer, value.v, 0, n)) : value;
}

// The default satisfies the value ranges (LRM 3.4.2).
void Analyzer::checkDefault(const HParam& p, const ParamDeclView& v, std::span<const ConstValue> values) {
  if (!p.hasConstraints()) return;
  for (size_t k = 0; k < values.size(); ++k) {
    const ConstValue& value = values[k];
    if (value.type == Type::Error || p.allows(value)) continue;
    if (c_.benchParams && c_.benchParams->contains(str(p.name))) return;  // the run gives another, which it checks
    const NodeId where = p.isArray() ? m_.nodeOf(p.elems[k]) : v.init();
    // LRM 3.4.2: the range is for the value of an instance; a model whose card has to give one may say so by its default.
    const bool used =
        p.local || c_.runs || str(p.name).contains('.');  // `instance.parameter` of a flat module has its value
    c_.diags.report(used ? DiagId::ConstOutOfRange : DiagId::ConstDefaultRange, span(where))
        .arg(formatConst(value, c_.strings))
        .arg(str(p.name))
        .arg(formatRanges(p, c_.strings))
        .label("this default is outside the range")
        .secondary(span(p.rangeNode), "range declared here")
        .note("`(` and `)` exclude the bound, `[` and `]` include it");
    return;
  }
}

// The value-range clauses of a parameter (LRM 3.4.2): intervals and single values for a
// number, string sets for a string.
void Analyzer::valueRanges(HParam& p, const ScratchVec<NodeId>& clauses) {
  for (NodeId clause : clauses) {
    if (!p.rangeNode.valid()) p.rangeNode = clause;
    const bool exclude = c_.ts.kind(ast_.mainToken(clause)) == TK::KwExclude;
    if (ast_.kind(clause) == NodeKind::ParamRange) {
      intervalClause(p, clause, exclude);
    } else if (ast_.kind(clause) == NodeKind::ParamValueSet) {
      const NodeId what = unwrap(ast_.lhsNode(clause));
      if (isPattern(what))
        stringSetClause(p, what, exclude);
      else
        excludedValue(p, what);
    }
  }
}

// `from [lo:hi)`, `exclude (lo:hi)`
void Analyzer::intervalClause(HParam& p, NodeId clause, bool exclude) {
  if (p.type == Type::String) {
    c_.diags.report(DiagId::SemaValueRange, span(clause))
        .arg(str(p.name))
        .arg("an interval does not apply to a string")
        .label("a string parameter")
        .help("restrict a string with a set: `from '{\"a\", \"b\"}`");
    return;
  }
  const ParamRangeView view{ast_, clause};
  Ctx c = constantCtx();
  const HExprId lo = toReal(expr(view.lo(), c)), hi = toReal(expr(view.hi(), c));
  ConstValue low, high;
  if (!constValue(lo, low) || !constValue(hi, high)) return;
  HRange r{true, low.asReal(), high.asReal(), view.loInclusive(), view.hiInclusive()};
  if (!usesParam(lo) && !usesParam(hi) && !(r.lo < r.hi)) {
    c_.diags.report(DiagId::SemaValueRange, span(clause))
        .arg(str(p.name))
        .arg("its first bound shall be smaller than the second (LRM 3.4.2)")
        .label("no interval");
    return;
  }
  if (usesParam(lo)) r.loExpr = lo;
  if (usesParam(hi)) r.hiExpr = hi;
  if (!exclude && !p.range.present) p.range = r;
  p.ranges.push_back(HValueRange{exclude, r});
}

// `from '{"a", "b"}`, `exclude '{"c"}`: strings only (A.2.5)
void Analyzer::stringSetClause(HParam& p, NodeId set, bool exclude) {
  Ctx c = constantCtx();
  const ArrayVal a = arrayValue(set, c);
  if (!a.ok) return;
  const bool strings = std::ranges::all_of(a.elems, [&](HExprId e) { return m_.type(e) == Type::String; });
  if (!strings || a.shape.size() != 1) {
    c_.diags.report(DiagId::SemaValueRange, span(set))
        .arg(str(p.name))
        .arg("a set `'{...}` holds strings only")
        .label("not a list of strings")
        .help("restrict a number with an interval: `from [lo:hi]`");
    return;
  }
  if (p.type != Type::String) {
    c_.diags.report(DiagId::SemaValueRange, span(set))
        .arg(str(p.name))
        .arg("a set of strings restricts a string parameter")
        .label(std::string("the parameter is ") + aType(p.type));
    return;
  }
  if (!exclude) p.fromStringSet = true;
  for (HExprId e : a.elems) {
    ConstValue value;
    if (constValue(e, value)) (exclude ? p.excludeStrings : p.fromStrings).push_back(value.s);
  }
}

// `exclude 3`
void Analyzer::excludedValue(HParam& p, NodeId what) {
  Ctx c = constantCtx();
  HExprId e = expr(what, c);
  if (isError(e)) return;
  if (p.type == Type::String || m_.type(e) == Type::String) {
    c_.diags.report(DiagId::SemaValueRange, span(what))
        .arg(str(p.name))
        .arg("a single excluded value is a number")
        .label("not a number")
        .help("exclude strings with a set: `exclude '{\"\"}`");
    return;
  }
  e = toReal(e);
  ConstValue value;
  if (!constValue(e, value)) return;
  HRange r{true, value.asReal(), value.asReal(), true, true};
  if (usesParam(e)) r.loExpr = r.hiExpr = e;
  p.ranges.push_back(HValueRange{true, r});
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
  auto result = evalConst(m_, e, paramValues_, c_.pool, c_.strings);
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
