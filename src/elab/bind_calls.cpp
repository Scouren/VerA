// Binding calls (elab/elaborator.h): functions of the design (IEEE 1364-2005 10.4), system functions (clause 17) and the
// analog math functions of Verilog-AMS (LRM 4.3).
#include <cmath>

#include "vams/elab/elaborator.h"
#include "vams/elab/eval.h"
#include "vams/sim/dist.h"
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

uint32_t Elaborator::bindCall(uint32_t scope, uint32_t node, bool constant) {
  std::span<const uint32_t> args = ast.list(NodeId(node));
  Entity ent;
  uint32_t nameTok = ast.mainToken(NodeId(node));
  std::string nameText;
  if (kind(node) == NodeKind::HierCall) {
    if (args.empty()) return errorExpr(node);
    ent = lookupHier(scope, args[0], nullptr, false);
    nameText = pathText(scope, args[0]);
    args = args.subspan(1);
    if (ent.kind == Entity::None) return errorExpr(node);
  } else {
    nameText = std::string(identName(tokText(nameTok)));
    uint32_t found = kNone32;
    ent = lookupLexical(scope, tokSym(nameTok), &found);
    // Inside a function its own name is the result variable; a call of that name recurses.
    if (ent.kind == Entity::Object && found != kNone32 && scopes[found].kind == ScopeKind::Function &&
        scopes[found].routine != kNone32 && routines[scopes[found].routine].result == ent.id)
      ent = Entity{Entity::Function, scopes[found].routine};
    if (!built && declareCalledFunction(scope, nameTok, ent.kind == Entity::None ? kNone32 : found))
      ent = lookupLexical(scope, tokSym(nameTok), &found);
    if (ent.kind == Entity::None && elabOptions.analogMath) {  // Verilog-AMS 4.3: `pow(x, y)` is `$pow(x, y)`
      static constexpr std::pair<std::string_view, std::string_view> kMath[] = {
          {"pow", "$pow"},     {"sqrt", "$sqrt"}, {"exp", "$exp"},   {"ln", "$ln"},       {"log", "$log10"},
          {"floor", "$floor"}, {"ceil", "$ceil"}, {"sin", "$sin"},   {"cos", "$cos"},     {"tan", "$tan"},
          {"asin", "$asin"},   {"acos", "$acos"}, {"atan", "$atan"}, {"atan2", "$atan2"}, {"hypot", "$hypot"},
          {"sinh", "$sinh"},   {"cosh", "$cosh"}, {"tanh", "$tanh"}, {"asinh", "$asinh"}, {"acosh", "$acosh"},
          {"atanh", "$atanh"}};
      for (const auto& [analog, sys] : kMath)
        if (nameText == analog) return bindSysCall(scope, node, constant, sys);
      if (nameText == "ln1p" || nameText == "expm1")
        return bindSysCall(scope, node, constant, nameText == "ln1p" ? "$ln1p" : "$expm1");
      if (nameText == "abs" || nameText == "min" || nameText == "max") {  // Table 4-14: as conditional expressions
        std::span<const uint32_t> args = ast.list(NodeId(node));
        bool isAbs = nameText == "abs";
        if (args.size() != (isAbs ? 1u : 2u)) {
          err(DiagId::DigBadCall, node)
              .arg(nameText)
              .arg(isAbs ? "it takes one argument (LRM 4.3)" : "it takes two arguments (LRM 4.3)");
          return errorExpr(node);
        }
        uint32_t a = bindSelf(scope, args[0], constant);
        uint32_t b = isAbs ? kNone32 : bindSelf(scope, args[1], constant);
        bool real = exprs[a].isReal() || (b != kNone32 && exprs[b].isReal());
        if (isAbs) {
          Expr neg;
          neg.op = EOp::Neg;
          neg.node = node;
          neg.a = a;
          neg.width = exprs[a].width;
          neg.flags = exprs[a].flags;
          b = addExpr(neg);
        }
        uint32_t zero = real ? addRealConst(0.0, node) : addConst(LogicVec::fromInt(32, 0), true, node);
        Expr cmp;
        cmp.op = nameText == "max" ? EOp::Gt : EOp::Lt;  // abs: a < 0 ? -a : a; min: a < b ? a : b; max: a > b ? a : b
        cmp.node = node;
        cmp.width = 1;
        uint32_t lhsE = a, rhsE = isAbs ? zero : b;
        if (real) {
          cmp.a = toRealExpr(lhsE);
          cmp.b = toRealExpr(rhsE);
          cmp.c = 2;
        } else {
          uint32_t w = std::max(exprs[lhsE].width, exprs[rhsE].width);
          bool sgn = exprs[lhsE].isSigned() && exprs[rhsE].isSigned();
          cmp.a = fixWidth(lhsE, w, sgn);
          cmp.b = fixWidth(rhsE, w, sgn);
          cmp.c = sgn ? 1 : 0;
        }
        Expr e;
        e.op = EOp::Cond;
        e.node = node;
        e.a = addExpr(cmp);
        uint32_t t = isAbs ? b : a, f = isAbs ? a : b;
        if (real) {
          e.b = toRealExpr(t);
          e.c = toRealExpr(f);
          e.flags = EF_Real | EF_Signed;
          e.width = 64;
        } else {
          e.b = t;
          e.c = f;
          e.width = std::max(exprs[t].width, exprs[f].width);
          e.flags = static_cast<uint8_t>(exprs[t].flags & exprs[f].flags & EF_Signed);
        }
        return addExpr(e);
      }
    }
    if (ent.kind == Entity::None) {
      errTok(DiagId::SemaUnknownFunction, nameTok).arg(nameText).label("no function with this name is visible here");
      return errorExpr(node);
    }
  }
  if (ent.kind != Entity::Function) {
    err(DiagId::DigBadCall, node)
        .arg(nameText)
        .arg(ent.kind == Entity::Task ? "a task cannot be called in an expression (IEEE 1364-2005 10.2)"
                                      : "it is not a function");
    return errorExpr(node);
  }
  const Routine r = routines[ent.id];
  if (args.size() != r.ports.size()) {
    err(DiagId::DigBadCall, node)
        .arg(nameText)
        .arg("it has " + std::to_string(r.ports.size()) + " input(s), but " + std::to_string(args.size()) +
             " argument(s) are given (IEEE 1364-2005 10.4.3)");
    return errorExpr(node);
  }
  std::vector<uint32_t> bound;
  bool saved = constantContext;
  constantContext = constant;
  for (size_t i = 0; i < args.size(); ++i) {
    if (kind(unwrap(args[i])) == NodeKind::EmptyArg) {
      err(DiagId::DigBadCall, args[i]).arg(nameText).arg("an argument is missing");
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

uint32_t Elaborator::bindSysCall(uint32_t scope, uint32_t node, bool constant, std::string_view as) {
  uint32_t nameTok = ast.mainToken(NodeId(node));
  std::string_view name = as.empty() ? tokText(nameTok) : as;
  if (const UserSys* u = userSystf(name)) {
    if (!u->isFunction) {
      err(DiagId::DigBadCall, node)
          .arg(name)
          .arg(
              "a system task has no value; it cannot be used in an expression (it was registered with "
              "vpi_register_systf as vpiSysTask)");
      return errorExpr(node);
    }
    if (constant) {
      errTok(DiagId::DigBadCall, nameTok)
          .arg(name)
          .arg("a system function of a VPI application is not a constant function");
      return errorExpr(node);
    }
    std::vector<uint32_t> bound;
    bool savedArgs = sysTaskArgs;
    sysTaskArgs = true;
    for (uint32_t a : ast.list(NodeId(node))) {
      Expr ex;
      ex.op = EOp::Empty;
      ex.node = a;
      if (kind(unwrap(a)) == NodeKind::EmptyArg) {
        bound.push_back(addExpr(ex));
        continue;
      }
      uint32_t x = noString(bindSelf(scope, a, false), "as an argument of a VPI application's function");
      bound.push_back(exprs[x].isReal() || exprs[x].op == EOp::Empty || exprs[x].op == EOp::Scope ? x : finish(x));
    }
    sysTaskArgs = savedArgs;
    Expr e;
    e.op = EOp::SysCall;
    e.a = kUserSys | u->index;
    e.b = addExtra(bound);
    e.c = node;
    e.node = node;
    e.width = u->width;
    e.flags = u->flags;
    uint32_t id = addExpr(e);
    userCallSite(scope, node, u->index, id);
    return id;
  }
  // Verilog-AMS 6.3.6, 9.18: a system parameter of the instance read in a constant (a
  // paramset statement `.seen = $angle;`): Table 9-29's composition down to this scope, as
  // the elaborator knows it (the flattener writes the final expression).
  if (int which = elabOptions.analogMath && ast.list(NodeId(node)).empty() ? systemParamIndex(name) : -1; which >= 0) {
    std::vector<uint32_t> path;
    for (uint32_t s = scope; s != kNone32 && s < scopes.size(); s = scopes[s].parent)
      if (sysAssigns.count(s)) path.push_back(s);
    double v = which == 0 || which >= 4 ? 1.0 : 0.0;
    for (size_t k = path.size(); k-- > 0;)
      for (const SysAssign& as : sysAssigns[path[k]]) {
        Value x;
        if (as.which != which || !constValue(as.scope, as.value, x, true)) continue;
        double d = x.isReal ? x.r : lv::toReal(x.v, true);
        if (which == 0 || which >= 4)
          v *= d;
        else if (which == 3)
          v = std::fmod(v + d, 360.0);
        else
          v += d;
      }
    return addRealConst(v, node);
  }
  if (elabOptions.analogMath && (name == "$param_given" || name == "$port_connected"))
    return bindHierarchyDetection(scope, node, name);
  // Verilog-AMS 9.13: $arandom and $rdist_* with a constant seed (a paramset statement, a
  // parameter value): the first draw of the call's own seed; the type string ("global",
  // "instance") selects no other stream for one trial (LRM 9.13.1, 9.13.2).
  if (elabOptions.analogMath && (name == "$arandom" || name.starts_with("$rdist_"))) {
    std::span<const uint32_t> args = ast.list(NodeId(node));
    std::vector<double> a;
    bool ok = !args.empty();
    for (size_t k = 0; ok && k < args.size(); ++k) {
      uint32_t an = unwrap(args[k]);
      if (kind(an) == NodeKind::StringLit) {
        std::string_view t = tokText(ast.mainToken(NodeId(an)));
        if (k + 1 == args.size() && t != "\"global\"" && t != "\"instance\"") {  // LRM 9.13.1, 9.13.2: type_string
          err(DiagId::SemaOperatorArgValue, an)
              .arg(name)
              .arg("type_string")
              .arg("shall be \"global\" or \"instance\" (LRM 9.13.2)");
          return errorExpr(node);
        }
        if (k + 1 != args.size()) ok = false;
        continue;
      }
      Value v;
      ok = constValue(scope, an, v, true);
      if (ok) a.push_back(v.isReal ? v.r : lv::toReal(v.v, true));
    }
    if (ok) {
      int32_t seed = static_cast<int32_t>(static_cast<int64_t>(a[0]));
      auto at = [&](size_t k) {
        return k < a.size() ? a[k] : 0.0;
      };
      auto count = [&](size_t k) {
        return static_cast<int32_t>(at(k));
      };
      if (name == "$arandom" && a.size() == 1) return addConst(LogicVec::fromInt(32, dist::random(seed)), true, node);
      double r = 0.0;
      bool known = true;
      bool counted = name == "$rdist_chi_square" || name == "$rdist_t" || name == "$rdist_erlang";
      if (counted && a.size() >= 2 &&
          (at(1) != std::floor(at(1)) || at(1) < 1 || at(1) > 2147483647.0)) {  // LRM 9.13.2
        err(DiagId::SemaOperatorArgValue, unwrap(args[1]))
            .arg(name)
            .arg(name == "$rdist_erlang" ? "k" : "degree_of_freedom")
            .arg("shall be an integer: a fractional or out-of-range count (LRM 9.13.2)");
        return errorExpr(node);
      }
      if ((name == "$rdist_exponential" || name == "$rdist_poisson" || name == "$rdist_erlang") &&
          at(a.size() - 1) <= 0) {
        err(DiagId::SemaOperatorArgValue, unwrap(args[a.size() - 1]))
            .arg(name)
            .arg("mean")
            .arg("shall be greater than 0 (LRM 9.13.2)");
        return errorExpr(node);
      }
      if (name == "$rdist_uniform" && a.size() == 3)
        r = dist::uniformR(seed, at(1), at(2));
      else if (name == "$rdist_normal" && a.size() == 3)
        r = dist::normalR(seed, at(1), at(2));
      else if (name == "$rdist_exponential" && a.size() == 2 && at(1) > 0)
        r = dist::exponentialR(seed, at(1));
      else if (name == "$rdist_poisson" && a.size() == 2 && at(1) > 0)
        r = dist::poissonR(seed, at(1));
      else if (name == "$rdist_chi_square" && a.size() == 2 && count(1) > 0)
        r = dist::chiSquareR(seed, count(1));
      else if (name == "$rdist_t" && a.size() == 2 && count(1) > 0)
        r = dist::tR(seed, count(1));
      else if (name == "$rdist_erlang" && a.size() == 3 && count(1) > 0 && at(2) > 0)
        r = dist::erlangR(seed, count(1), at(2));
      else
        known = false;
      if (known) return addRealConst(r, node);
    }
  }
  uint32_t id = sysFuncId(name);
  // Verilog-AMS 9.22: the driver access functions belong to Verilog-AMS (IEEE 1364 does not
  // know them), and only a connect module calls them, on a signal: a net of its own.
  bool driverAccess =
      id != kNone32 && id >= static_cast<uint32_t>(Sys::DriverCount) && id <= static_cast<uint32_t>(Sys::ReceiverCount);
  if (driverAccess && !elabOptions.analogMath) id = kNone32;
  if (!elabOptions.analogMath && (id == static_cast<uint32_t>(Sys::Abstime) || id == static_cast<uint32_t>(Sys::Ln1p) ||
                                  id == static_cast<uint32_t>(Sys::Expm1)))
    id = kNone32;  // Verilog-AMS only
  if (driverAccess && id != kNone32) {
    if (!inConnectModule(scope)) {
      errTok(DiagId::DigBadCall, nameTok)
          .arg(name)
          .arg("a driver access function can be called only from a connect module (LRM 9.22)");
      return errorExpr(node);
    }
    std::span<const uint32_t> args = ast.list(NodeId(node));
    uint32_t sig = args.empty() ? 0 : unwrap(args[0]);
    uint32_t obj = kNone32;
    if (sig && kind(sig) == NodeKind::Ident) {
      Entity ent = lookup(scope, tokSym(ast.mainToken(NodeId(sig))));
      if (ent.kind == Entity::Object) obj = ent.id;
    }
    if (sig && (obj == kNone32 || objects[obj].kind != ObjKind::Net || objects[obj].count > 1)) {
      err(DiagId::DigBadCall, sig)
          .arg(name)
          .arg("its first argument is a signal: a net of the connect module, by its name (LRM 9.22)");
      return errorExpr(node);
    }
  }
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
  const SysInfo& si = kSysTable[id];
  std::vector<uint32_t> bound;
  bool savedArgs = sysTaskArgs;
  sysTaskArgs = true;
  for (uint32_t a : ast.list(NodeId(node))) {
    if (kind(unwrap(a)) == NodeKind::EmptyArg) {
      Expr e;
      e.op = EOp::Empty;
      e.node = a;
      bound.push_back(addExpr(e));
      continue;
    }
    uint32_t x = bindSelf(scope, a, constant);
    bound.push_back(exprs[x].isReal() ? x : finish(x));
  }
  sysTaskArgs = savedArgs;
  {
    uint32_t before = sink().errorCount();
    checkSystemCall(node, id, bound);
    if (sink().errorCount() != before) return errorExpr(node);
  }
  if (id == static_cast<uint32_t>(Sys::Getpattern)) return bound[0];
  if (id == static_cast<uint32_t>(
                Sys::Scale)) {  // the time unit of the module the value is declared in over this one's (Annex C.9)
    uint32_t arg = unwrap(ast.list(NodeId(node))[0]), found = kNone32;
    if (kind(arg) == NodeKind::Member || kind(arg) == NodeKind::Index) lookupHier(scope, arg, &found, true);
    auto unitOf = [&](uint32_t s) {
      return scopes[s].module == kNone32 ? scopes[s].timeUnit : scopes[scopes[s].module].timeUnit;
    };
    bound.push_back(addRealConst(found == kNone32 ? 1.0 : std::pow(10.0, unitOf(found) - unitOf(scope)), node));
  }
  Expr e;
  e.op = EOp::SysCall;
  e.a = id;
  e.b = addExtra(bound);
  e.c = node;
  e.node = node;
  e.width = si.width;
  e.flags = si.flags;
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
