// Binding calls (elab/elaborator.h): functions of the design (IEEE 1364-2005 10.4), system functions (clause 17) and
// the analog math functions of Verilog-AMS (LRM 4.3).
#include <cmath>
#include <utility>

#include "vams/elab/elaborator.h"
#include "vams/elab/eval.h"
#include "vams/lex/lexer.h"
#include "vams/sema/sema.h"

namespace vams::elab {

using TK = TokenKind;

// A constant expression (a parameter, a range) may call a function that is written after it, in one of the
// generate blocks around it or in its module (10.4.5): declares it, unless `found`, a scope further in,
// has the name.
bool Elaborator::declareCalledFunction(uint32_t scope, uint32_t nameTok, uint32_t found) {
  for (uint32_t s = scope; s != kNone32 && s != found; s = scopes[s].parent) {
    const ScopeKind k = scopes[s].kind;
    if (k == ScopeKind::Root) break;
    if (k == ScopeKind::Module || (k == ScopeKind::GenBlock && kind(scopes[s].defNode) == NodeKind::GenBlock)) {
      for (uint32_t child : ast.list(NodeId(scopes[s].defNode))) {
        const uint32_t f = unwrap(child);
        if (kind(f) != NodeKind::FunctionDecl || tokSym(ast.mainToken(NodeId(f))) != tokSym(nameTok)) continue;
        declareRoutine(s, f, RoutineKind::Function);
        return true;
      }
    }
    if (k == ScopeKind::Module) break;
  }
  return false;
}

// `abs(x)`, `min(x, y)`, `max(x, y)` (Verilog-AMS 4.3, Table 4-14): of reals if one is real, else of integers.
uint32_t Elaborator::bindAbsMinMax(uint32_t scope, uint32_t node, std::string_view name, bool constant) {
  const std::span<const uint32_t> args = ast.list(NodeId(node));
  const bool isAbs = name == "abs", isMax = name == "max";
  if (args.size() != (isAbs ? 1u : 2u)) {
    err(DiagId::DigBadCall, node)
        .arg(name)
        .arg(isAbs ? "it takes one argument (LRM 4.3)" : "it takes two arguments (LRM 4.3)");
    return errorExpr(node);
  }
  std::vector<uint32_t> x;
  bool real = false, isSigned = true, calls = false;
  uint32_t width = 32;
  for (uint32_t a : args) {
    x.push_back(noString(bindSelf(scope, a, constant), "as a number"));
    real = real || exprs[x.back()].isReal();
    isSigned = isSigned && exprs[x.back()].isSigned();
    width = std::max(width, exprs[x.back()].width);
    calls = calls || hasCall(a);
  }
  for (uint32_t& e : x) e = real ? toRealExpr(e) : fixWidth(e, width, isSigned);
  Expr r;
  r.node = node;
  r.width = real ? 64 : width;
  r.flags = static_cast<uint8_t>(real ? EF_Real | EF_Signed : isSigned ? EF_Signed : 0);
  if (calls) {  // an argument that may act, or cost, is evaluated once
    r.op = EOp::SysCall;
    r.a = static_cast<uint32_t>(isAbs ? Sys::Abs : isMax ? Sys::Max : Sys::Min);
    r.b = addExtra(x);
    r.c = node;
    return addExpr(r);
  }
  // x < 0 ? -x : x, x < y ? x : y, x > y ? x : y
  Expr other, compare;
  other.op = EOp::Neg;
  compare.op = isMax ? EOp::Gt : EOp::Lt;
  other.node = compare.node = node;
  other.a = compare.a = x[0];
  other.width = r.width;
  other.flags = r.flags;
  compare.b = !isAbs ? x[1] : real ? addRealConst(0.0, node) : addConst(LogicVec(width, 0), isSigned, node);
  compare.c = real ? 2 : isSigned ? 1 : 0;
  compare.width = 1;
  r.op = EOp::Cond;
  r.a = addExpr(compare);
  r.b = isAbs ? addExpr(other) : x[0];
  r.c = isAbs ? x[0] : x[1];
  const uint32_t value = addExpr(r);
  if (real) return value;
  Expr self = r;  // a function's result: a context extends it, not the operands
  self.op = EOp::SysCall;
  self.a = static_cast<uint32_t>(isSigned ? Sys::Signed : Sys::Unsigned);
  self.b = addExtra(std::vector{value});
  self.c = node;
  return addExpr(self);
}

bool Elaborator::hasCall(uint32_t node) const {
  if (kind(node) == NodeKind::Call || kind(node) == NodeKind::HierCall) return true;
  bool any = false;
  ast.forEachChild(NodeId(node), [&](NodeId child) { any = any || hasCall(child.v); });
  return any;
}

// The function a call names, and in `args` its arguments; Entity::None: reported.
Entity Elaborator::calledFunction(uint32_t scope, uint32_t node, std::string& name, std::span<const uint32_t>& args) {
  Entity ent;
  if (kind(node) == NodeKind::HierCall) {
    if (args.empty()) return {};
    ent = lookupHier(scope, args[0], nullptr, false);
    name = pathText(scope, args[0]);
    args = args.subspan(1);
    if (ent.kind == Entity::None) return ent;
  } else {
    const uint32_t nameTok = ast.mainToken(NodeId(node));
    name = std::string(identName(tokText(nameTok)));
    uint32_t found = kNone32;
    ent = lookupLexical(scope, tokSym(nameTok), &found);
    // Inside a function its own name is the result variable; a call of that name recurses.
    if (ent.kind == Entity::Object && found != kNone32 && scopes[found].kind == ScopeKind::Function &&
        scopes[found].routine != kNone32 && routines[scopes[found].routine].result == ent.id)
      ent = Entity{Entity::Function, scopes[found].routine};
    if (!built && declareCalledFunction(scope, nameTok, ent.kind == Entity::None ? kNone32 : found))
      ent = lookupLexical(scope, tokSym(nameTok), &found);
    if (ent.kind == Entity::None) return ent;
  }
  if (ent.kind == Entity::Function) return ent;
  err(DiagId::DigBadCall, node)
      .arg(name)
      .arg(ent.kind == Entity::Task ? "a task cannot be called in an expression (IEEE 1364-2005 10.2)"
                                    : "it is not a function");
  return {};
}

uint32_t Elaborator::bindCall(uint32_t scope, uint32_t node, bool constant) {
  std::span<const uint32_t> args = ast.list(NodeId(node));
  const uint32_t errorsBefore = sink().errorCount();
  std::string name;
  const Entity ent = calledFunction(scope, node, name, args);
  if (ent.kind == Entity::None) {
    if (sink().errorCount() != errorsBefore || kind(node) == NodeKind::HierCall) return errorExpr(node);
    if (elabOptions.analogMath) {  // Verilog-AMS 4.3: `pow(x, y)` is `$pow(x, y)`
      static constexpr std::pair<std::string_view, std::string_view> kMath[] = {
          {"pow", "$pow"},     {"sqrt", "$sqrt"}, {"exp", "$exp"},    {"ln", "$ln"},       {"log", "$log10"},
          {"floor", "$floor"}, {"ceil", "$ceil"}, {"sin", "$sin"},    {"cos", "$cos"},     {"tan", "$tan"},
          {"asin", "$asin"},   {"acos", "$acos"}, {"atan", "$atan"},  {"atan2", "$atan2"}, {"hypot", "$hypot"},
          {"sinh", "$sinh"},   {"cosh", "$cosh"}, {"tanh", "$tanh"},  {"asinh", "$asinh"}, {"acosh", "$acosh"},
          {"atanh", "$atanh"}, {"ln1p", "$ln1p"}, {"expm1", "$expm1"}};
      for (const auto& [analog, sys] : kMath)
        if (name == analog) return bindSysCall(scope, node, constant, sys);
      if (name == "abs" || name == "min" || name == "max") return bindAbsMinMax(scope, node, name, constant);
    }
    errTok(DiagId::SemaUnknownFunction, ast.mainToken(NodeId(node)))
        .arg(name)
        .label("no function with this name is visible here");
    return errorExpr(node);
  }
  const Routine r = routines[ent.id];
  if (args.size() != r.ports.size()) {
    err(DiagId::DigBadCall, node)
        .arg(name)
        .arg("it has " + std::to_string(r.ports.size()) + " input(s), but " + std::to_string(args.size()) +
             " argument(s) are given (IEEE 1364-2005 10.4.3)");
    return errorExpr(node);
  }
  std::vector<uint32_t> bound;
  const bool saved = std::exchange(constantContext, constant);
  for (size_t i = 0; i < args.size(); ++i) {
    if (kind(unwrap(args[i])) == NodeKind::EmptyArg) {
      err(DiagId::DigBadCall, args[i]).arg(name).arg("an argument is missing");
      constantContext = saved;
      return errorExpr(node);
    }
    const Decl& port = objects[r.ports[i]];
    bound.push_back(bindAssignRhs(scope, args[i], port.width, port.kind == ObjKind::Real));
  }
  constantContext = saved;
  Expr e;
  e.op = EOp::Call;
  e.a = ent.id;
  e.b = addExtra(bound);
  e.node = node;
  if (r.result != kNone32) {
    const Decl& res = objects[r.result];
    e.width = res.width;
    e.flags =
        static_cast<uint8_t>((res.isSigned ? EF_Signed : 0) | (res.kind == ObjKind::Real ? (EF_Real | EF_Signed) : 0));
  }
  return addExpr(e);
}

// The arguments of a system task or function: an omitted one is EOp::Empty; scopes and whole arrays may appear.
// `noStrings`: where a string is refused.
std::vector<uint32_t> Elaborator::bindSysArgs(uint32_t scope, uint32_t node, bool constant, const char* noStrings) {
  std::vector<uint32_t> bound;
  const bool saved = std::exchange(sysTaskArgs, true);
  for (uint32_t a : ast.list(NodeId(node))) {
    uint32_t x = bindSelf(scope, a, constant);
    if (noStrings) x = noString(x, noStrings);
    const bool whole = exprs[x].isReal() || exprs[x].op == EOp::Empty || exprs[x].op == EOp::Scope;
    bound.push_back(whole ? x : finish(x));
  }
  sysTaskArgs = saved;
  return bound;
}

// A system function an application registered (27.34).
uint32_t Elaborator::bindUserSysCall(uint32_t scope, uint32_t node, const UserSys& u, std::string_view name,
                                     bool constant) {
  if (!u.isFunction || constant) {
    err(DiagId::DigBadCall, node)
        .arg(name)
        .arg(constant && u.isFunction ? "a system function of a VPI application is not a constant function"
                                      : "a system task has no value; it cannot be used in an expression (it was "
                                        "registered with vpi_register_systf as vpiSysTask)");
    return errorExpr(node);
  }
  Expr e;
  e.op = EOp::SysCall;
  e.a = kUserSys | u.index;
  e.b = addExtra(bindSysArgs(scope, node, false, "as an argument of a VPI application's function"));
  e.c = node;
  e.node = node;
  e.width = u.width;
  e.flags = u.flags;
  uint32_t id = addExpr(e);
  userCallSite(scope, node, u.index, id);
  return id;
}

// The driver access functions (Verilog-AMS 9.22): only a connect module calls them, on a net of its own.
bool Elaborator::driverAccessAllowed(uint32_t scope, uint32_t node, std::string_view name) {
  if (!inConnectModule(scope)) {
    errTok(DiagId::DigBadCall, ast.mainToken(NodeId(node)))
        .arg(name)
        .arg("a driver access function can be called only from a connect module (LRM 9.22)");
    return false;
  }
  std::span<const uint32_t> args = ast.list(NodeId(node));
  if (args.empty()) return true;  // the number of arguments is checked with every other function's
  uint32_t sig = unwrap(args[0]);
  Entity ent;
  if (kind(sig) == NodeKind::Ident) ent = lookup(scope, tokSym(ast.mainToken(NodeId(sig))));
  if (ent.kind == Entity::Object && objects[ent.id].kind == ObjKind::Net && objects[ent.id].count <= 1) return true;
  err(DiagId::DigBadCall, sig)
      .arg(name)
      .arg("its first argument is a signal: a net of the connect module, by its name (LRM 9.22)");
  return false;
}

// Annex C.9: the time unit of the module that declares the value over the one of this module.
double Elaborator::timeScaleRatio(uint32_t scope, uint32_t value) {
  uint32_t arg = unwrap(value), found = kNone32;
  if (kind(arg) == NodeKind::Member || kind(arg) == NodeKind::Index) lookupHier(scope, arg, &found, true);
  auto unitOf = [&](uint32_t s) {
    return scopes[scopes[s].module == kNone32 ? s : scopes[s].module].timeUnit;
  };
  return found == kNone32 ? 1.0 : std::pow(10.0, unitOf(found) - unitOf(scope));
}

uint32_t Elaborator::bindSysCall(uint32_t scope, uint32_t node, bool constant, std::string_view as) {
  uint32_t nameTok = ast.mainToken(NodeId(node));
  std::string_view name = as.empty() ? tokText(nameTok) : as;
  if (const UserSys* u = userSystf(name)) return bindUserSysCall(scope, node, *u, name, constant);
  if (elabOptions.analogMath) {
    if (int which = ast.list(NodeId(node)).empty() ? systemParamIndex(name) : -1; which >= 0)
      return addRealConst(systemParamValue(scope, which), node);
    if (name == "$param_given" || name == "$port_connected") return bindHierarchyDetection(scope, node, name);
  }
  uint32_t id = sysFuncId(name);
  if (constant && elabOptions.analogMath && drawsFromAnySeed(id))
    if (uint32_t drawn = constantDraw(scope, node, id); drawn != kNone32) return drawn;
  auto is = [&](Sys s) {
    return id == static_cast<uint32_t>(s);
  };
  bool driverAccess =
      id != kNone32 && id >= static_cast<uint32_t>(Sys::DriverCount) && id <= static_cast<uint32_t>(Sys::ReceiverCount);
  if (!elabOptions.analogMath &&
      (driverAccess || is(Sys::Abstime) || is(Sys::Ln1p) || is(Sys::Expm1) || drawsFromAnySeed(id)))
    id = kNone32;  // Verilog-AMS only
  if (id == kNone32) {
    if (sysTaskId(name) != kNone32)
      err(DiagId::DigBadCall, node).arg(name).arg("a system task has no value; it cannot be used in an expression");
    else if (elabOptions.analogMath && findBuiltin(name) != kNone32)
      err(DiagId::ConstNotConstant, node).arg("system function `" + std::string(name) + "`");  // of the analog context
    else
      errTok(DiagId::SemaUnknownFunction, nameTok)
          .arg(name)
          .label("not a system function this simulator knows")
          .help("the function of a VPI application is known with --vpi=<lib.so>");
    return errorExpr(node);
  }
  if (driverAccess && !driverAccessAllowed(scope, node, name)) return errorExpr(node);
  std::vector<uint32_t> bound = bindSysArgs(scope, node, constant);
  const uint32_t errorsBefore = sink().errorCount();
  checkSystemCall(node, id, bound);
  if (sink().errorCount() != errorsBefore) return errorExpr(node);
  if (is(Sys::Getpattern)) return bound[0];
  // A constant seed starts a state of this call's own (LRM 9.13.1): its number is one more argument.
  if (drawsFromAnySeed(id) && !bound.empty() && exprs[bound[0]].op != EOp::Empty && !isVariableArg(bound[0]))
    bound.push_back(addConst(LogicVec(32, ownSeeds++), false, node));
  if (is(Sys::Scale)) bound.push_back(addRealConst(timeScaleRatio(scope, ast.list(NodeId(node))[0]), node));
  Expr e;
  e.op = EOp::SysCall;
  e.a = id;
  e.b = addExtra(bound);
  e.c = node;
  e.node = node;
  e.width = kSysTable[id].width;
  e.flags = kSysTable[id].flags;
  if (name == "$signed" || name == "$unsigned") {
    if (bound.size() != 1 || exprs[bound[0]].isReal()) {
      err(DiagId::DigBadCall, node).arg(name).arg("it takes one argument that is not a real (IEEE 1364-2005 5.5.1)");
      return errorExpr(node);
    }
    e.width = exprs[bound[0]].width;
  }
  return addExpr(e);
}

}  // namespace vams::elab
