// Analog functions (LRM 4.7): their declaration and calls. The lowering inlines a call.
#include "analyzer.h"

#include <algorithm>

namespace vams::sema {

// ---- analog functions (LRM 4.7) ----------------------------------------------------------
// analog function [type] name; input/output/inout a, b; type a, b; locals; statement endfunction
// Inside the body the function's name is the variable that holds the result.
void Analyzer::functionDecl(NodeId n) {
  const uint32_t nameTok = ast_.mainToken(n);
  std::span<const uint32_t> parts = ast_.list(n);
  bool analog = false;
  Type type = Type::Real;
  for (uint32_t id : parts) {
    const NodeId part = unwrap(NodeId(id));
    if (ast_.kind(part) != NodeKind::Modifier) continue;
    switch (c_.ts.kind(ast_.mainToken(part))) {  // LRM A.2.6 analog_function_type
      case TK::KwAnalog: analog = true; break;
      case TK::KwInteger: type = Type::Integer; break;
      case TK::KwString: type = Type::String; break;
      case TK::KwReal: break;
      default: unimplemented(part); break;
    }
  }
  if (!analog) return digitalFunction(parts);

  const uint32_t fi = static_cast<uint32_t>(m_.functions.size());
  const uint32_t firstVar = static_cast<uint32_t>(m_.vars.size());
  const size_t mark = scopeMark();
  HFunction f;
  f.name = sym(nameTok);
  f.type = type;
  f.node = n;
  f.firstVar = f.result = firstVar;
  m_.functions.push_back(std::move(f));
  HVar result;
  result.name = sym(nameTok);
  result.type = type;
  result.node = n;
  result.read = true;
  result.function = fi;
  declareLocal(result.name, Entity{Entity::Var, firstVar, nameTok}, mark);
  m_.vars.push_back(result);
  // Formals first (their type declarations may come in any order after them).
  for (uint32_t id : parts)
    if (const NodeId part = unwrap(NodeId(id)); ast_.kind(part) == NodeKind::PortDecl) formals(part, fi, mark);
  if (!parts.empty())
    for (uint32_t id : parts.first(parts.size() - 1)) functionItem(unwrap(NodeId(id)), fi, mark);
  checkFormals(fi);

  Ctx c;
  c.mode = Ctx::Analog;
  c.function = fi;
  ScratchVec<JumpTarget> outer = std::move(jumps_);
  jumps_.assign(1, JumpTarget{JumpTarget::Function, Symbol()});
  if (!parts.empty()) {
    HStmtId body = stmt(NodeId(parts.back()), c);
    if (const uint32_t left = jumps_.front().flag; left != kNone32) {  // `return`: reset at the entry
      resolvedFlags_.insert(left);
      body = blockOf({setFlag(left, 0, n).v, body.v}, n);
    }
    m_.functions[fi].body = body;
    for (HFunction::Arg& arg : m_.functions[fi].args) {
      if (arg.dir != PortDir::Inout || assignedBy(body, arg.var) != Assigned::Sometimes) continue;
      arg.assigned = hiddenVar(Type::Integer, n, fi);
      flagAssignments(body, arg.var, arg.assigned);
    }
  }
  jumps_ = std::move(outer);
  m_.functions[fi].numVars = static_cast<uint32_t>(m_.vars.size()) - firstVar;
  leaveScope(mark);
  declare(m_.functions[fi].name, Entity{Entity::Function, fi, nameTok}, "function");
}

// A digital function is the digital half's (an analog block cannot call it, mixed::check); its formals are inputs.
void Analyzer::digitalFunction(std::span<const uint32_t> parts) {
  for (uint32_t id : parts) {
    const NodeId part = unwrap(NodeId(id));
    const uint32_t tok = ast_.mainToken(part);
    if (ast_.kind(part) != NodeKind::PortDecl || c_.ts.kind(tok) == TK::KwInput) continue;
    c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(tok))
        .arg("an `" + std::string(text(tok)) + "` formal")
        .arg("a function")
        .label("a function's formals are inputs (IEEE 1364-2005 10.4.1, LRM A.2.6)");
  }
}

// `input a, b;`, `inout [0:1] x;`: arguments of function `fi`
void Analyzer::formals(NodeId decl, uint32_t fi, size_t mark) {
  const TK k = c_.ts.kind(ast_.mainToken(decl));
  const PortDir dir = k == TK::KwInput ? PortDir::Input : k == TK::KwOutput ? PortDir::Output : PortDir::Inout;
  std::vector<HDim> dims;
  for (uint32_t id : ast_.list(decl)) {
    const NodeId part(id);
    if (ast_.kind(part) == NodeKind::Range) {
      HDim dim;
      if (constDim(part, dim)) dims.push_back(dim);
      continue;
    }
    if (!plainName(part)) continue;
    const uint32_t tok = ast_.mainToken(part), var = static_cast<uint32_t>(m_.vars.size());
    HVar v;  // without a node until its type declaration is seen
    v.name = sym(tok);
    v.read = true;
    v.function = fi;
    v.dims = dims;
    if (!dims.empty()) setArrayShape(v, part);
    m_.functions[fi].args.push_back(HFunction::Arg{var, dir});
    declareLocal(v.name, Entity{Entity::Var, var, tok}, mark);
    m_.vars.push_back(v);
  }
}

// A declaration of a function: integer, real, string and parameter items (LRM A.2.6, A.2.8)
void Analyzer::functionItem(NodeId n, uint32_t fi, size_t mark) {
  switch (ast_.kind(n)) {
    case NodeKind::PortDecl:
    case NodeKind::Modifier: break;  // functionDecl has read them
    case NodeKind::VarDecl: varDecl(n, mark, fi); break;
    case NodeKind::ParamGroup: localParamGroup(n, mark, Symbol{}); break;
    case NodeKind::WireDecl:
    case NodeKind::NetDecl:
    case NodeKind::EventDecl:
      c_.diags.report(DiagId::SemaFunctionScope, span(n))
          .arg("a declaration of kind")
          .arg(text(ast_.mainToken(n)))
          .label("an analog function declares integer, real, string and parameter items only (LRM A.2.6, A.2.8)");
      break;
    default: unimplemented(n); break;
  }
}

bool Analyzer::outputs(HExprId e, uint32_t var) const {
  bool found = false;
  m_.eachOutput(e, [&](uint32_t v) { found = found || v == var; });
  return found;
}

// Whether running `s` assigns `var`.
Analyzer::Assigned Analyzer::assignedBy(HStmtId s, uint32_t var) const {
  const uint32_t a = m_.stmts.at<HModule::SA>(s.v), b = m_.stmts.at<HModule::SB>(s.v),
                 c = m_.stmts.at<HModule::SC>(s.v);
  switch (m_.stmts.at<HModule::SKind>(s.v)) {
    case HStmtKind::Block: {
      Assigned most = Assigned::Never;
      for (uint32_t i = 0; i < m_.extra[a]; ++i) most = std::max(most, assignedBy(HStmtId(m_.extra[a + 1 + i]), var));
      return most;
    }
    case HStmtKind::Assign: return a == var || outputs(HExprId(b), var) ? Assigned::Always : Assigned::Never;
    case HStmtKind::AssignIndex:
      return outputs(HExprId(b), var) || outputs(HExprId(c), var) ? Assigned::Always : Assigned::Never;
    case HStmtKind::If: {
      if (outputs(HExprId(a), var)) return Assigned::Always;
      const Assigned then = assignedBy(HStmtId(b), var);
      const Assigned other = c != kNone32 ? assignedBy(HStmtId(c), var) : Assigned::Never;
      return then == other ? then : Assigned::Sometimes;
    }
    case HStmtKind::While:
      if (outputs(HExprId(a), var)) return Assigned::Always;
      return std::min(assignedBy(HStmtId(b), var), Assigned::Sometimes);
    default: return Assigned::Never;
  }
}

// Sets `flag` after every statement of `s` that assigns `var`.
void Analyzer::flagAssignments(HStmtId s, uint32_t var, uint32_t flag) {
  const uint32_t a = m_.stmts.at<HModule::SA>(s.v), b = m_.stmts.at<HModule::SB>(s.v),
                 c = m_.stmts.at<HModule::SC>(s.v);
  const HStmtKind kind = m_.stmts.at<HModule::SKind>(s.v);
  if (kind == HStmtKind::Block) {
    for (uint32_t i = 0; i < m_.extra[a]; ++i) flagAssignments(HStmtId(m_.extra[a + 1 + i]), var, flag);
    return;
  }
  if ((kind == HStmtKind::If || kind == HStmtKind::While) && !outputs(HExprId(a), var)) {
    flagAssignments(HStmtId(b), var, flag);
    if (kind == HStmtKind::If && c != kNone32) flagAssignments(HStmtId(c), var, flag);
    return;
  }
  if (assignedBy(s, var) == Assigned::Never) return;
  // The statement becomes a block of itself and the flag.
  const NodeId n(m_.stmts.at<HModule::SNode>(s.v));
  const HStmtId moved = addStmt(kind, a, b, c, n);
  const uint32_t both = listOf(std::array{moved.v, addStmt(HStmtKind::Assign, flag, intImm(1, n).v, 0, n).v});
  m_.stmts.at<HModule::SKind>(s.v) = HStmtKind::Block;
  m_.stmts.at<HModule::SA>(s.v) = both;
  m_.stmts.at<HModule::SB>(s.v) = m_.stmts.at<HModule::SC>(s.v) = 0;
}

// LRM 4.7.1: a function has at least one input, and every formal is declared with a type.
void Analyzer::checkFormals(uint32_t fi) {
  const HFunction& f = m_.functions[fi];
  const DiagSpan name = DiagSpan::token(ast_.mainToken(f.node));
  if (f.args.empty())
    c_.diags.report(DiagId::SemaFunctionRule, name)
        .arg(str(f.name))
        .arg("it has no formal argument")
        .label("declare at least one, with its direction (LRM 4.7.1)");
  for (const HFunction::Arg& a : f.args) {
    HVar& formal = m_.vars[a.var];
    if (formal.node.valid()) continue;
    c_.diags.report(DiagId::SemaFunctionRule, name)
        .arg(str(f.name))
        .arg("its argument `" + str(formal.name) + "` has no type")
        .label("declare it `real` or `integer` (LRM 4.7.1)");
    formal.node = f.node;
  }
}

void Analyzer::reportOutside(uint32_t tok) {
  c_.diags.report(DiagId::SemaFunctionScope, DiagSpan::token(tok))
      .arg("variable")
      .arg(text(tok))
      .label("declared in the module, outside the function")
      .help(
          "an analog function sees its own arguments and variables, and the module's parameters; pass the value in as "
          "an argument");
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
  bool ok = true;
  for (size_t i = 0; i < args.size(); ++i) {
    const NodeId an = unwrap(NodeId(args[i]));
    const HVar formal = m_.vars[f.args[i].var];
    const bool input = f.args[i].dir == PortDir::Input;
    const std::string what = formal.isArray || isPattern(an) || !input
                                 ? "argument `" + str(formal.name) + "` of `" + str(f.name) + "`"
                                 : std::string();  // (for messages)
    if (!formal.isArray) {
      HExprId e = scalarActual(an, formal, input, what, f, c);
      if (input) e = toType(e, formal.type);
      ok = ok && !isError(e);
      ids.push_back(e.v);
      continue;
    }
    ArrayVal a = arrayValue(an, c);
    ok = fitArray(a, formal.type, shapeOf(formal.dims), an, what) &&
         (input ||
          std::ranges::all_of(a.elems,
                              [&](HExprId e) {
                                return isVariable(
                                    e, "an element of an `output` or `inout` array argument must be a variable", f);
                              })) &&
         ok;
    for (HExprId e : a.elems) ids.push_back(e.v);
  }
  return ok ? add(HOp::UserCall, f.type, fi, listOf(ids), n) : errorExpr(n);
}

// LRM 4.7.2: what an `output` or `inout` argument is; reported at the expression otherwise.
bool Analyzer::isVariable(HExprId e, const char* rule, const HFunction& f) {
  if (m_.op(e) == HOp::VarRef || m_.op(e) == HOp::VarIndex) return true;
  c_.diags.report(DiagId::SemaAssignTarget, span(m_.nodeOf(e)))
      .arg("expression")
      .arg(text(ast_.mainToken(m_.nodeOf(e))))
      .label(rule)
      .secondary(DiagSpan::token(ast_.mainToken(f.node)), "function declared here");
  return false;
}

// The argument `an` of the formal `formal`, which `what` names: assigned the formal's value, or no single value.
HExprId Analyzer::scalarActual(NodeId an, const HVar& formal, bool input, const std::string& what, const HFunction& f,
                               Ctx& c) {
  if (isPattern(an)) {
    arrayError(an, what + " is not an array", "a single value is expected here");
    return errorExpr(an);
  }
  const HExprId e = expr(an, c);
  if (input || isError(e)) return e;
  if (!isVariable(e, "an `output` or `inout` argument must be a variable", f)) return errorExpr(an);
  if (formal.type == Type::Error || (m_.type(e) == Type::String) == (formal.type == Type::String)) return e;
  c_.diags.report(DiagId::SemaTypeMismatch, span(an))
      .arg(aType(formal.type) + " variable")
      .arg(aType(m_.type(e)) + " variable")
      .label(what + " is assigned to it");
  return errorExpr(an);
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
