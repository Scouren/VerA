// Analog functions (LRM 4.7): their declaration and calls. The lowering inlines a call.
#include "analyzer.h"

#include <algorithm>

namespace vams::sema {

// ---- analog functions (LRM 4.7) ----------------------------------------------------------
// analog function [type] name; input/output/inout a, b; type a, b; locals; statement endfunction
// Inside the body the function's name is the variable that holds the result.
void Analyzer::functionDecl(NodeId n) {
  uint32_t nameTok = ast_.mainToken(n);
  std::span<const uint32_t> children = ast_.list(n);
  bool analog = false;
  Type rtype = Type::Real;
  for (uint32_t ch : children) {
    NodeId cn = unwrap(NodeId(ch));
    if (ast_.kind(cn) != NodeKind::Modifier) continue;
    TK k = c_.ts.kind(ast_.mainToken(cn));
    if (k == TK::KwAnalog)
      analog = true;
    else if (k == TK::KwInteger)
      rtype = Type::Integer;
    else if (k == TK::KwString)
      rtype = Type::String;  // LRM A.2.6 analog_function_type
    else if (k != TK::KwReal)
      unimplemented(cn);
  }
  if (!analog) {  // a digital function: the digital half's (an analog block cannot call it, mixed::check)
    // IEEE 1364 10.4.1, LRM A.2.6: a function's formals are inputs.
    for (uint32_t ch : children) {
      NodeId cn = unwrap(NodeId(ch));
      if (ast_.kind(cn) == NodeKind::PortDecl && c_.ts.kind(ast_.mainToken(cn)) != TK::KwInput)
        c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(ast_.mainToken(cn)))
            .arg("an `" + std::string(text(ast_.mainToken(cn))) + "` formal")
            .arg("a function")
            .label("a function's formals are inputs (IEEE 1364-2005 10.4.1, LRM A.2.6)");
    }
    return;
  }
  uint32_t fi = static_cast<uint32_t>(m_.functions.size());
  m_.functions.emplace_back();
  m_.functions[fi].name = sym(nameTok);
  m_.functions[fi].type = rtype;
  m_.functions[fi].node = n;
  m_.functions[fi].firstVar = static_cast<uint32_t>(m_.vars.size());
  size_t mark = scopeMark();
  HVar result;
  result.name = sym(nameTok);
  result.type = rtype;
  result.node = n;
  result.read = true;
  result.function = fi;
  m_.functions[fi].result = static_cast<uint32_t>(m_.vars.size());
  declareLocal(result.name, Entity{Entity::Var, static_cast<uint32_t>(m_.vars.size()), nameTok}, mark);
  m_.vars.push_back(result);
  // Formals first (their type declarations may come in any order after them).
  for (uint32_t ch : children) {
    NodeId cn = unwrap(NodeId(ch));
    if (ast_.kind(cn) != NodeKind::PortDecl) continue;
    TK k = c_.ts.kind(ast_.mainToken(cn));
    PortDir dir = k == TK::KwInput ? PortDir::Input : k == TK::KwOutput ? PortDir::Output : PortDir::Inout;
    std::vector<HDim> dims;
    for (uint32_t id : ast_.list(cn)) {
      NodeId d(id);
      if (ast_.kind(d) == NodeKind::Range) {  // input [0:1] a: an array argument
        HDim dim;
        if (constDim(d, dim)) dims.push_back(dim);
        continue;
      }
      if (ast_.kind(d) != NodeKind::Ident) {
        unimplemented(d);
        continue;
      }
      HVar v;
      v.name = sym(ast_.mainToken(d));
      v.read = true;
      if (!dims.empty()) {
        v.dims = dims;
        setArrayShape(v, d);
      }
      v.function = fi;  // node stays 0 until its type declaration is seen
      m_.functions[fi].args.push_back(HFunction::Arg{static_cast<uint32_t>(m_.vars.size()), dir});
      declareLocal(v.name, Entity{Entity::Var, static_cast<uint32_t>(m_.vars.size()), ast_.mainToken(d)}, mark);
      m_.vars.push_back(v);
    }
  }
  for (size_t i = 0; i + 1 < children.size(); ++i) {
    NodeId cn = unwrap(NodeId(children[i]));
    if (ast_.kind(cn) == NodeKind::VarDecl)
      varDecl(cn, mark, fi);
    else if (ast_.kind(cn) == NodeKind::ParamGroup)
      localParamGroup(cn, mark, Symbol{});
    else if (ast_.kind(cn) == NodeKind::WireDecl || ast_.kind(cn) == NodeKind::NetDecl ||
             ast_.kind(cn) == NodeKind::EventDecl)  // A.2.6: integer, real, string, parameter only
      c_.diags.report(DiagId::SemaFunctionScope, span(cn))
          .arg("a declaration of kind")
          .arg(text(ast_.mainToken(cn)))
          .label("an analog function declares integer, real, string and parameter items only (LRM A.2.6, A.2.8)");
    else if (ast_.kind(cn) != NodeKind::PortDecl && ast_.kind(cn) != NodeKind::Modifier)
      unimplemented(cn);
  }
  if (m_.functions[fi].args.empty())  // LRM 4.7.1: an analog function has at least one input
    c_.diags.report(DiagId::SemaFunctionRule, DiagSpan::token(nameTok))
        .arg(text(nameTok))
        .arg("it has no formal argument")
        .label("declare at least one, with its direction (LRM 4.7.1)");
  for (const HFunction::Arg& a : m_.functions[fi].args)
    if (!m_.vars[a.var].node.valid()) {  // LRM 4.7.1: every formal is declared with a type
      c_.diags.report(DiagId::SemaFunctionRule, DiagSpan::token(nameTok))
          .arg(text(nameTok))
          .arg("its argument `" + str(m_.vars[a.var].name) + "` has no type")
          .label("declare it `real` or `integer` (LRM 4.7.1)");
      m_.vars[a.var].node = n;
    }
  Ctx c;
  c.mode = Ctx::Analog;
  c.function = fi;
  ScratchVec<JumpTarget> outer = std::move(jumps_);
  jumps_.assign(1, JumpTarget{JumpTarget::Function, Symbol()});
  if (!children.empty()) m_.functions[fi].body = stmt(NodeId(children.back()), c);
  if (uint32_t r = jumps_.front().flag; r != kNone32 && !children.empty()) {  // `return`: reset at the entry
    resolvedFlags_.insert(r);
    m_.functions[fi].body = blockOf({setFlag(r, 0, n).v, m_.functions[fi].body.v}, n);
  }
  jumps_ = std::move(outer);
  m_.functions[fi].numVars = static_cast<uint32_t>(m_.vars.size()) - m_.functions[fi].firstVar;
  leaveScope(mark);
  declare(m_.functions[fi].name, Entity{Entity::Function, fi, nameTok}, "function");
}

bool Analyzer::outsideFunction(uint32_t var, uint32_t tok, const Ctx& c) {
  if (c.function == kNone32 || m_.vars[var].function == c.function) return false;
  c_.diags.report(DiagId::SemaFunctionScope, DiagSpan::token(tok))
      .arg("variable")
      .arg(text(tok))
      .label("declared in the module, outside the function")
      .help(
          "an analog function sees its own arguments and variables, and the module's parameters; pass the value in as "
          "an argument");
  return true;
}

// A call of an analog function. An argument for an `output` or `inout` formal is a variable.
HExprId Analyzer::userCall(NodeId n, uint32_t fi, Ctx& c) {
  const HFunction f = m_.functions[fi];
  std::span<const uint32_t> args = ast_.list(n);
  uint32_t tok = ast_.mainToken(n);
  if (c.mode != Ctx::Analog) {
    c_.diags.report(c.mode == Ctx::Constant ? DiagId::ConstNotConstant : DiagId::SemaWrongContext, span(n))
        .arg("a call of analog function `" + str(f.name) + "`")
        .arg("a digital process");
    return errorExpr(n);
  }
  if (args.size() != f.args.size()) {
    c_.diags.report(DiagId::SemaArgCount, span(n))
        .arg(text(tok))
        .arg(std::to_string(f.args.size()))
        .arg(static_cast<long long>(args.size()))
        .label("wrong number of arguments")
        .secondary(DiagSpan::token(ast_.mainToken(f.node)), "function declared here");
    for (uint32_t a : args) expr(NodeId(a), c);
    return errorExpr(n);
  }
  // One entry per cell of each formal: an array formal takes as many as it has elements
  // (LRM 4.7.2: an array argument is copied in and out element by element).
  ScratchVec<uint32_t> ids;
  bool bad = false;
  for (size_t i = 0; i < args.size(); ++i) {
    NodeId an = unwrap(NodeId(args[i]));
    const HVar formal = m_.vars[f.args[i].var];
    if (formal.isArray) {
      ArrayVal a = arrayValue(an, c);
      if (!fitArray(a, formal.type, shapeOf(formal.dims), an,
                    "argument `" + str(formal.name) + "` of `" + str(f.name) + "`")) {
        bad = true;
        continue;
      }
      if (f.args[i].dir != PortDir::Input)
        for (HExprId e : a.elems)
          if (m_.op(e) != HOp::VarRef && m_.op(e) != HOp::VarIndex) {  // LRM 4.7.2
            c_.diags.report(DiagId::SemaAssignTarget, span(m_.nodeOf(e)))
                .arg("expression")
                .arg(text(ast_.mainToken(m_.nodeOf(e))))
                .label("an element of an `output` or `inout` array argument must be a variable")
                .secondary(DiagSpan::token(ast_.mainToken(f.node)), "function declared here");
            bad = true;
            break;
          }
      for (HExprId e : a.elems) ids.push_back(e.v);
      continue;
    }
    if (isPattern(an)) {
      arrayError(an, "argument `" + str(formal.name) + "` of `" + str(f.name) + "` is not an array",
                 "a single value is expected here");
      bad = true;
      continue;
    }
    HExprId e;
    if (f.args[i].dir == PortDir::Input) {
      e = toType(expr(an, c), formal.type);
    } else {
      e = expr(an, c);
      if (!isError(e) && m_.op(e) != HOp::VarRef && m_.op(e) != HOp::VarIndex) {  // LRM 4.7.2
        c_.diags.report(DiagId::SemaAssignTarget, span(an))
            .arg("expression")
            .arg(text(ast_.mainToken(an)))
            .label("an `output` or `inout` argument must be a variable")
            .secondary(DiagSpan::token(ast_.mainToken(f.node)), "function declared here");
        e = errorExpr(an);
      } else if (!isError(e) && (m_.type(e) == Type::String) != (formal.type == Type::String) &&
                 formal.type != Type::Error) {  // it is assigned the formal's value
        c_.diags.report(DiagId::SemaTypeMismatch, span(an))
            .arg(aType(formal.type) + " variable")
            .arg(aType(m_.type(e)) + " variable")
            .label("argument `" + str(formal.name) + "` of `" + str(f.name) + "` is assigned to it");
        e = errorExpr(an);
      }
    }
    bad = bad || isError(e);
    ids.push_back(e.v);
  }
  if (bad) return errorExpr(n);
  return add(HOp::UserCall, f.type, fi, listOf(ids), n);
}

// The items of a module in the order they are analysed: as written, except that an analog
// function or an analog block that calls a function declared further down comes after it.
// LRM 4.7 asks for no order, and a call is resolved while the body around it is analysed.
// A function that calls itself through others is refused here (4.7.3). `order` stays empty
// when the written order will do, which is nearly always.
void Analyzer::itemOrder(ScratchVec<uint32_t>& order) {
  auto kindOf = [&](uint32_t i) {
    return ast_.kind(unwrap(NodeId(items_[i])));
  };
  auto nameOf = [&](uint32_t i) {
    return sym(ast_.mainToken(unwrap(NodeId(items_[i]))));
  };
  std::unordered_map<uint32_t, uint32_t> functions;  // name -> position in `items_`
  uint32_t lastFunction = 0;
  for (uint32_t i = 0; i < items_.size(); ++i)
    if (kindOf(i) == NodeKind::FunctionDecl) functions[nameOf(i).v] = lastFunction = i;
  auto eachCall = [&](uint32_t i, auto&& found) {  // the calls of other functions of the module: (position, token)
    NodeId n = unwrap(NodeId(items_[i]));
    for (uint32_t t = ast_.firstToken(n), end = ast_.lastToken(n); t < end; ++t)
      if (c_.ts.kind(t) == TK::Identifier && c_.ts.kind(t + 1) == TK::LParen)
        if (auto f = functions.find(sym(t).v); f != functions.end() && f->second != i) found(f->second, t);
  };
  uint32_t last = 0;  // the last function that something above it calls
  for (uint32_t i = 0; i < lastFunction; ++i)
    if (kindOf(i) == NodeKind::FunctionDecl || kindOf(i) == NodeKind::AnalogBlock)
      eachCall(i, [&](uint32_t f, uint32_t) {
        if (f > i) last = std::max(last, f);
      });
  if (last == 0) return;

  // Up to `last`: the declarations, the functions with every callee before its caller,
  // then the analog blocks. Behind it: as written.
  for (uint32_t i = 0; i <= last; ++i)
    if (kindOf(i) != NodeKind::FunctionDecl && kindOf(i) != NodeKind::AnalogBlock) order.push_back(items_[i]);
  enum : uint8_t { New, Open, Done };
  ScratchVec<uint8_t> state(items_.size(), New);
  ScratchVec<uint32_t> path;
  auto place = [&](auto&& self, uint32_t i) -> void {
    state[i] = Open;
    path.push_back(i);
    eachCall(i, [&](uint32_t f, uint32_t tok) {
      if (state[f] == New && f <= last) self(self, f);
      if (state[f] != Open) return;
      std::string way;  // f is on the path to here: f -> ... -> i -> f
      for (size_t k = path.size(); k-- > 0 && path[k] != f;)
        way = "`" + str(nameOf(path[k])) + "`" + (way.empty() ? "" : ", ") + way;
      c_.diags.report(DiagId::SemaFunctionRule, DiagSpan::token(tok))
          .arg(str(nameOf(f)))
          .arg("it calls itself through " + way)
          .label("a recursive call (LRM 4.7.3)");
      recursiveCalls_.insert(tok);
    });
    path.pop_back();
    state[i] = Done;
    order.push_back(items_[i]);
  };
  for (uint32_t i = 0; i <= last; ++i)
    if (kindOf(i) == NodeKind::FunctionDecl && state[i] == New) place(place, i);
  for (uint32_t i = 0; i <= last; ++i)
    if (kindOf(i) == NodeKind::AnalogBlock) order.push_back(items_[i]);
  for (uint32_t i = last + 1; i < items_.size(); ++i) order.push_back(items_[i]);
}

}  // namespace vams::sema
