// Calls: which function a name is, the built-in and system functions (LRM 4.3, clause 9) and their arguments, and
// the functions a VPI application registered (12.32).
#include "analyzer.h"

#include <algorithm>
#include <cmath>
#include "vams/base/thread_pool.h"
#include "vams/elab/systf.h"  // the names of IEEE 1364 clause 17
#include "vams/sim/device.h"  // kPublishedSimParams: the names $simparam publishes
#include "vams/source/file_table.h"

namespace vams::sema {

// VPI hook: a call of an analog system task or function a loaded application registered
// (Verilog-AMS 12.32; src/vpi/analog_systf.h has the scheme). A function call is its
// value; a task enable (`asTask`) is a statement: the call, then each variable argument
// takes what the application put on it. Returns the call; `outs` gets the task's
// assignments.
HExprId Analyzer::userSystf(NodeId n, const vpi::AnalogSystfFound& u, Ctx& c, bool asTask, ScratchVec<uint32_t>* outs) {
  uint32_t tok = ast_.mainToken(n);
  std::string_view name = text(tok);
  if (u.function == asTask) {
    if (asTask)
      c_.diags.report(DiagId::SemaUnknownSysTask, DiagSpan::token(tok))
          .arg(name)
          .label("registered as an analog system function, called as a task (Verilog-AMS 12.32.1)");
    else
      c_.diags.report(DiagId::SemaUnknownFunction, DiagSpan::token(tok))
          .arg(name)
          .label("registered as an analog system task, called as a function (Verilog-AMS 12.32.1)");
    for (uint32_t a : ast_.list(n)) expr(NodeId(a), c);
    return errorExpr(n);
  }
  vpi::AnalogSite site;
  site.systf = u.index;
  site.function = u.function;
  site.integer = u.integer;
  site.name = std::string(name);
  site.module = str(m_.name);
  SourceLoc loc = c_.ts.loc(tok);
  site.line = c_.sm.lineCol(loc).line;
  site.file = c_.sm.path(c_.sm.fileOf(c_.sm.spelling(loc)));
  ScratchVec<uint32_t> ids;
  ScratchVec<std::pair<uint32_t, uint32_t>> vars;  // (argument number, variable)
  bool bad = false;
  for (uint32_t a : ast_.list(n)) {
    NodeId an = unwrap(NodeId(a));
    vpi::AnalogSiteArg arg;
    for (uint32_t t = ast_.firstToken(an); t <= ast_.lastToken(an) && t != 0; ++t) arg.text += text(t);
    if (ast_.kind(an) == NodeKind::EmptyArg) {
      arg.omitted = true;
      arg.type = vpiOperation;
      ids.push_back(toReal(intImm(0, an)).v);
      site.args.push_back(std::move(arg));
      continue;
    }
    HExprId e = expr(an, c);
    bad = bad || isError(e);
    if (bad) continue;
    arg.string = m_.type(e) == Type::String;
    arg.integer = m_.type(e) == Type::Integer;
    switch (m_.op(e)) {
      case HOp::VarRef:
        arg.type = arg.integer ? vpiIntegerVar : arg.string ? vpiStringVar : vpiRealVar;
        arg.var = str(m_.vars[m_.a(e)].name);
        vars.emplace_back(static_cast<uint32_t>(site.args.size() + 1), m_.a(e));
        break;
      case HOp::Const:
      case HOp::IntImm: arg.type = vpiConstant; break;
      case HOp::ParamRef: arg.type = vpiParameter; break;
      case HOp::Potential:
      case HOp::Flow:
      case HOp::PortFlow: arg.type = vpiAccessFunc; break;
      default: arg.type = vpiOperation; break;
    }
    if (auto v = quietConst(e); v && v->isNumeric()) {
      arg.constant = true;
      arg.value = v->asReal();
    } else if (v && v->type == Type::String) {
      arg.constant = true;
      arg.constText = str(v->s);
    }
    ids.push_back(e.v);
    site.args.push_back(std::move(arg));
  }
  if (bad) return errorExpr(n);
  uint32_t id = vpi::addAnalogSite(std::move(site));
  auto callOf = [&](int32_t mode, std::span<const uint32_t> args, Type type) {
    uint32_t x = static_cast<uint32_t>(m_.extra.size());
    m_.extra.push_back(static_cast<uint32_t>(2 + args.size()));
    m_.extra.push_back(intImm(static_cast<int32_t>(id), n).v);
    m_.extra.push_back(intImm(mode, n).v);
    m_.extra.insert(m_.extra.end(), args.begin(), args.end());
    return add(HOp::Call, type, static_cast<uint32_t>(Builtin::VpiSystf), x, n);
  };
  if (!asTask) return callOf(0, ids, u.integer ? Type::Integer : Type::Real);
  HExprId call = callOf(-1, ids, Type::Real);
  if (outs)
    for (auto [k, var] : vars)
      outs->push_back(
          addStmt(HStmtKind::Assign, var, callOf(static_cast<int32_t>(k), {}, m_.vars[var].type).v, 0, n).v);
  return call;
}

// LRM 2.8.3: a `$name` is a user-defined system task or function unless a standard
// defines it. These are the names a standard defines that an analog block cannot call
// (or that are spelled the old way): calling one stays an error, not a user systf.
bool Analyzer::standardSystfName(std::string_view name) {
  if (findBuiltin(name) != kNone32 || findMathAlias(name) != kNone32 || findSysTask(name) != kNone32) return true;
  if (elab::sysTaskId(name) != kNone32 || elab::sysFuncId(name) != kNone32) return true;  // IEEE 1364 clause 17
  static constexpr std::string_view kOther[] = {"$limexp",                                // Verilog-A 1.0 (Annex G)
                                                // IEEE 1364 15: timing checks
                                                "$setup", "$hold", "$setuphold", "$recovery", "$removal", "$recrem",
                                                "$skew", "$timeskew", "$fullskew", "$period", "$width", "$nochange",
                                                // Verilog-AMS 7.3.4: driver access (digital context)
                                                "$driver_count", "$driver_state", "$driver_strength", "$driver_delay",
                                                "$driver_next_state", "$driver_next_strength", "$driver_type",
                                                // IEEE 1364 Annex C (informative)
                                                "$countdrivers", "$getpattern", "$input", "$key", "$nokey", "$list",
                                                "$log", "$nolog", "$reset", "$reset_count", "$reset_value", "$save",
                                                "$restart", "$incsave", "$scale", "$scope", "$showscopes", "$showvars",
                                                "$sreadmemb", "$sreadmemh"};
  return std::find(std::begin(kOther), std::end(kOther), name) != std::end(kOther);
}

// LRM 2.8.3, 12.32: an analog call of a `$name` no standard defines and no loaded VPI
// application registered (VA0636, a warning naming it, once per call site). The arguments
// are checked; a function's value is 0.0; a task enable does nothing (the caller drops it).
HExprId Analyzer::unregisteredSystf(NodeId n, Ctx& c, bool asTask) {
  uint32_t tok = ast_.mainToken(n);
  std::string_view name = text(tok);
  bool bad = false;
  for (uint32_t a : ast_.list(n))
    if (NodeId an = unwrap(NodeId(a)); ast_.kind(an) != NodeKind::EmptyArg) bad = isError(expr(an, c)) || bad;
  if (vpi::isDigitalSystf(name)) {  // registered, but for digital processes (vpi_register_systf)
    if (asTask)
      c_.diags.report(DiagId::SemaUnknownSysTask, DiagSpan::token(tok))
          .arg(name)
          .label("registered as a digital system task: an analog block cannot call it (Verilog-AMS 12.32)");
    else
      c_.diags.report(DiagId::SemaUnknownFunction, DiagSpan::token(tok))
          .arg(name)
          .label("registered as a digital system function: an analog block cannot call it (Verilog-AMS 12.32)");
    return errorExpr(n);
  }
  auto d = c_.diags.report(DiagId::SemaUnregisteredSystf, DiagSpan::token(tok));
  d.arg(asTask ? "task" : "function")
      .arg(name)
      .label(asTask ? "a user-defined system task (LRM 2.8.3): without an application the call does nothing"
                    : "a user-defined system function (LRM 2.8.3): without an application its value is 0.0");
  std::vector<std::string_view> names;
  for (const BuiltinInfo& bi : kBuiltins)
    if (bi.spelling.starts_with("$")) names.push_back(bi.spelling);
  for (const SysTaskInfo& ti : kSysTasks) names.push_back(ti.spelling);
  if (std::string guess = closest(name, names); !guess.empty())
    d.help("did you mean `" + guess + "`?");
  else
    d.note(
        "an application registers it with vpi_register_analog_systf (Verilog-AMS 12.32): load it with "
        "`--vpi=<lib.so>`");
  if (bad) return errorExpr(n);
  return realImm(0.0, n);
}

// $realtobits(r): the 64 bits of a real as an unsigned 64-bit integer; $bitstoreal(b): the
// real of those bits (LRM 9.11, 1364 17.8). An integer argument of $bitstoreal is extended.
HExprId Analyzer::bitsCall(NodeId n, bool toBits, Ctx& c) {
  std::span<const uint32_t> args = ast_.list(n);
  if (args.size() != 1) {
    c_.diags.report(DiagId::SemaArgCount, span(n))
        .arg(text(ast_.mainToken(n)))
        .arg("1")
        .arg(static_cast<long long>(args.size()))
        .label("wrong number of arguments");
    for (uint32_t a : args) expr(NodeId(a), c);
    return errorExpr(n);
  }
  HExprId e = literalAsInt(expr(NodeId(args[0]), c));
  if (isError(e) || !numeric(e)) return errorExpr(n);
  if (toBits) return fold(add(HOp::Bitcast, Type::Long, toReal(e).v, 0, n));
  if (m_.type(e) == Type::Real) {
    c_.diags.report(DiagId::SemaTypeMismatch, span(NodeId(args[0])))
        .arg("an integer")
        .arg("a real")
        .label("the argument of `$bitstoreal` is a bit pattern");
    return errorExpr(n);
  }
  return fold(add(HOp::Bitcast, Type::Real, inContext(e, 64).v, 0, n));
}

HExprId Analyzer::callExpr(NodeId n, Ctx& c) {
  uint32_t tok = ast_.mainToken(n);
  const TK tk = c_.ts.kind(tok);
  if (!recursiveCalls_.empty() && recursiveCalls_.count(tok)) return errorExpr(n);
  std::string_view name = calleeName(tok);
  const Entity* const fe = scope_.find(sym(tok));
  if (fe && tk == TK::Identifier) {
    if (fe->kind == Entity::Function) return userCall(n, fe->index, c);
    if (fe->kind == Entity::Var && c.function != kNone32 &&
        fe->index == m_.functions[c.function].result) {  // LRM 4.7.1: no recursion
      c_.diags.report(DiagId::SemaFunctionRule, DiagSpan::token(tok))
          .arg(text(tok))
          .arg("it calls itself")
          .label("a recursive call (LRM 4.7.3)");
      for (uint32_t a : ast_.list(n)) expr(NodeId(a), c);
      return errorExpr(n);
    }
  }
  if (fe && fe->kind == Entity::Param && tk == TK::Identifier) {  // LRM 5.5.1: a parameter hides an access function
    c_.diags.report(DiagId::SemaWrongContext, span(n))
        .arg("a call of `" + std::string(name) + "`")
        .arg("this scope, where `" + std::string(name) + "` names a parameter")
        .secondary(DiagSpan::token(fe->tok), "the parameter");
    for (uint32_t a : ast_.list(n)) expr(NodeId(a), c);
    return errorExpr(n);
  }
  const bool system = tk == TK::SystemIdentifier;
  if (system && c.mode == Ctx::Analog)  // VPI hook: Verilog-AMS 12.32
    if (auto u = vpi::findAnalogSystf(name)) return userSystf(n, *u, c, false);
  if (system && name == "$mx$known") return mixedValue(n, c);
  if (system && (name == "$mx$bit" || name == "$mx$word")) return mixedBits(n, name == "$mx$word", c);
  if (system && c.mode != Ctx::Digital && (name == "$realtobits" || name == "$bitstoreal"))
    return bitsCall(n, name == "$realtobits", c);
  const TokenValues::NameInfo known = escaped(tok) ? TokenValues::NameInfo{} : c_.values.name(sym(tok), c_.strings);
  uint32_t b = known.builtin == TokenValues::NameInfo::kNoBuiltin ? kNone32 : known.builtin;
  if (b == static_cast<uint32_t>(Builtin::VpiSystf)) b = kNone32;  // made by userSystf only
  if (b == kNone32) {
    if (name == "absdelta$a2d")
      b = static_cast<uint32_t>(
          Builtin::Absdelta);  // a digital process's absdelta, run by the analog program (src/mixed)
    else if (known.mathAlias != TokenValues::NameInfo::kNoBuiltin)
      b = known.mathAlias;  // $sin, $log10, ...: the system-function spelling (LRM 4.3)
  }
  if (b != kNone32 && (kBuiltins[b].langs & langBit(c_.language))) return builtinCall(n, static_cast<Builtin>(b), c);
  if (c_.ts.kind(tok) == TK::SystemIdentifier && c.mode == Ctx::Analog && !standardSystfName(name))
    return unregisteredSystf(n, c, false);
  if (c_.ts.kind(tok) == TK::KwPotential || c_.ts.kind(tok) == TK::KwFlow)
    return accessExpr(n, c);  // generic access (LRM 5.4.1)
  // A system function of a standard that only the digital context has: `$signed` (LRM Table
  // 9-8), or the driver access functions, which connect modules call (LRM 9.22).
  if (system && c.mode == Ctx::Analog && c_.language != Language::Verilog && b == kNone32 &&
      (elab::sysFuncId(name) != kNone32 || name.starts_with("$driver_"))) {
    const bool driver = name.starts_with("$driver_") || name == "$receiver_count";
    c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(tok))
        .arg((driver ? "the driver access function `" : "the digital system function `") + std::string(name) + "`")
        .arg("an analog block")
        .label(driver ? "only a connect module calls it, in its digital context (LRM 9.22)"
                      : "available in the digital context only (LRM 9.2)");
    return errorExpr(n);
  }
  if (c_.ts.kind(tok) == TK::SystemIdentifier || !looksLikeAccess(n, sym(tok))) {
    auto d = c_.diags.report(DiagId::SemaUnknownFunction, DiagSpan::token(tok));
    d.arg(name).label("no built-in or access function has this name");
    std::vector<std::string_view> names;
    for (const BuiltinInfo& bi : kBuiltins) names.push_back(bi.spelling);
    std::string guess = closest(name, names);
    if (b != kNone32)
      d.note("`" + std::string(name) +
             "` is a built-in of Verilog-A and Verilog-AMS, but this file is being compiled as " +
             displayName(c_.language));
    else if (name == "$limexp")
      d.help("the Verilog-A 1.0 name `$limexp` no longer exists: write `limexp`");
    else if (!guess.empty())
      d.help("did you mean `" + guess + "`?");
    return errorExpr(n);
  }
  return accessExpr(n, c);
}

// One argument of a built-in, typed as builtinArgKind says.
HExprId Analyzer::builtinArg(Builtin b, size_t index, NodeId an, Ctx& c) {
  const BuiltinInfo& bi = info(b);
  switch (builtinArgKind(b, index)) {
    case ArgKind::Real: return toReal(expr(an, c));
    case ArgKind::Integer: {
      HExprId e = expr(an, c);
      // $clog2 (LRM 9.15... 1364 17.11.1) and file descriptors (9.5) take integers, not reals.
      bool strict = b == Builtin::Clog2 ||
                    ((b == Builtin::Fscanf || b == Builtin::Ferror || b == Builtin::Fseek) && index == 0) ||
                    (b == Builtin::Fgets && index == 1) || b == Builtin::Feof || b == Builtin::Ftell ||
                    b == Builtin::Rewind;
      if (strict && !isError(e) && m_.type(e) == Type::Real) {
        c_.diags.report(DiagId::SemaTypeMismatch, span(an))
            .arg("an integer")
            .arg("a real")
            .label(std::string("argument ") + std::to_string(index + 1) + " of `" + std::string(bi.spelling) +
                   "` is an integer");
        return errorExpr(an);
      }
      return toInt(e);
    }
    case ArgKind::Any: return expr(an, c);
    case ArgKind::Seed: {  // LRM 9.13: the seed argument shall be an integer
      HExprId e = literalAsInt(expr(an, c));
      if (!isError(e) && m_.type(e) == Type::Integer && c.mode == Ctx::Analog && c.function == kNone32 && !c.dead) {
        if (auto v = quietConst(e); v && v->isNumeric() && (m_.op(e) == HOp::Const || m_.op(e) == HOp::IntImm)) {
          // A seed that is not a variable draws from a hidden one of this call, which
          // starts at the given value and advances call after call (9.13.2: a constant
          // seed gives the stream the same variable would).
          uint32_t h = hiddenVar(Type::Integer, an, kNone32);
          m_.vars[h].init =
              ConstValue::integer(static_cast<int64_t>(static_cast<int32_t>(static_cast<int64_t>(v->asReal()))));
          return add(HOp::VarRef, Type::Integer, h, 0, an);
        } else if (isConstant(e) && m_.op(e) != HOp::VarRef &&
                   m_.op(e) != HOp::VarIndex) {  // a parameter: set when the analysis starts
          uint32_t h = hiddenVar(Type::Integer, an, kNone32);
          seedInits_.push_back({h, e.v, an});
          return add(HOp::VarRef, Type::Integer, h, 0, an);
        }
      }
      if (isError(e) || m_.type(e) == Type::Integer) return e;
      c_.diags.report(DiagId::SemaTypeMismatch, span(an))
          .arg("an integer")
          .arg(aType(m_.type(e)))
          .label(std::string("the seed argument of `") + std::string(bi.spelling) + "` shall be an integer");
      return errorExpr(an);
    }
    case ArgKind::Tolerance: {  // a constant, or a nature whose abstol is meant (LRM 4.5.4)
      if (ast_.kind(an) == NodeKind::Ident)
        if (const HGlobals::Decl* d = g_.findNature(sym(ast_.mainToken(an)));
            d && !scope_.find(sym(ast_.mainToken(an)))) {
          InternId tol = c_.pool.nature(d->id).abstol;
          double v = tol.valid() ? c_.pool.value(tol).asReal() : 0.0;
          return add(HOp::Const, Type::Real, c_.pool.getReal(v).v, 0, an);
        }
      HExprId e = toReal(expr(an, c));
      if (!isError(e) && !isConstant(e)) {
        c_.diags.report(DiagId::SemaOperatorArgConstant, span(an))
            .arg(bi.spelling)
            .arg("abstol")
            .label("depends on the solution")
            .help("give a constant, a parameter, or the name of a nature");
        return errorExpr(an);
      }
      return e;
    }
    case ArgKind::Literal:
      if (ast_.kind(an) != NodeKind::StringLit && ast_.kind(an) != NodeKind::Error) {
        c_.diags.report(DiagId::SemaTypeMismatch, span(an))
            .arg("a string literal")
            .arg("an expression")
            .label(std::string("argument ") + std::to_string(index + 1) + " of `" + std::string(bi.spelling) +
                   "` names an analysis: write it in quotes");
        expr(an, c);
        return errorExpr(an);
      }
      [[fallthrough]];
    case ArgKind::String: {
      HExprId e = expr(an, c);
      if (isError(e) || m_.type(e) == Type::String) return e;
      c_.diags.report(DiagId::SemaTypeMismatch, span(an))
          .arg("a string")
          .arg(aType(m_.type(e)))
          .label(std::string("argument ") + std::to_string(index + 1) + " of `" + std::string(bi.spelling) +
                 "` is a string");
      return errorExpr(an);
    }
    case ArgKind::Param:
    case ArgKind::Port: {
      bool wantParam = builtinArgKind(b, index) == ArgKind::Param;
      const Entity* e = ast_.kind(an) == NodeKind::Ident ? scope_.find(sym(ast_.mainToken(an))) : nullptr;
      if (e && wantParam && e->kind == Entity::Param)
        return add(HOp::ParamRef, m_.params[e->index].type, e->index, 0, an);
      if (e && !wantParam && e->kind == Entity::Net && m_.nets[e->index].isPort)
        return add(HOp::NetRef, Type::Integer, e->index, 0, an);
      if (ast_.kind(an) != NodeKind::Error)  // LRM 9.19
        c_.diags.report(DiagId::SemaNameArgument, span(an))
            .arg(bi.spelling)
            .arg(wantParam ? "a parameter" : "a port")
            .label(wantParam ? "not the name of a parameter of this module" : "not the name of a port of this module");
      return errorExpr(an);
    }
    case ArgKind::Output:
    case ArgKind::OutputString: {  // a variable the call assigns (LRM 9.5.3, 9.5.4)
      HExprId e = expr(an, c);
      if (isError(e)) return e;
      if (m_.op(e) != HOp::VarRef && m_.op(e) != HOp::VarIndex) {
        c_.diags.report(DiagId::SemaAssignTarget, span(an))
            .arg("expression")
            .arg(text(ast_.mainToken(an)))
            .label(std::string("`") + std::string(bi.spelling) + "` stores a value here: it must be a variable");
        return errorExpr(an);
      }
      if (builtinArgKind(b, index) == ArgKind::OutputString && m_.type(e) != Type::String) {
        c_.diags.report(DiagId::SemaTypeMismatch, span(an))
            .arg("a string variable")
            .arg(aType(m_.type(e)) + " variable")
            .label(std::string("`") + std::string(bi.spelling) + "` stores text here");
        return errorExpr(an);
      }
      return e;
    }
    case ArgKind::Access: {
      if (ast_.kind(an) == NodeKind::Call && builtinNamed(ast_.mainToken(an)) == kNone32 &&
          c_.ts.kind(ast_.mainToken(an)) != TK::SystemIdentifier)
        return accessExpr(an, c);
      if (ast_.kind(an) != NodeKind::Error)  // LRM 4.5.6 (ddx), 9.17.3 ($limit)
        c_.diags.report(DiagId::SemaAccessArgument, span(an))
            .arg(bi.spelling)
            .arg(static_cast<long long>(index + 1))
            .label("not a branch access")
            .help("write an access function of a net potential or a branch flow: `V(a)`, `I(a,b)`");
      return errorExpr(an);
    }
  }
  return errorExpr(an);
}

// Rules on the arguments of system functions, on constant values (LRM 9.5, 9.17.3).
bool Analyzer::systemFunctionArgsOk(Builtin b, const ScratchVec<uint32_t>& ids, std::span<const uint32_t> nodes,
                                    NodeId call, Ctx& c) {
  auto lit = [&](size_t k) -> std::optional<std::string_view> {
    if (k >= ids.size() || !HExprId(ids[k]).valid() || !isStringLiteral(HExprId(ids[k]))) return std::nullopt;
    return literalText(HExprId(ids[k]));
  };
  std::string_view fname = info(b).spelling;
  switch (b) {
    case Builtin::Fopen:  // LRM 9.5.1, table 9-24
      if (auto m = lit(1)) {
        static constexpr std::string_view kModes[] = {"r",   "rb", "w",   "wb",  "a",  "ab",  "r+", "r+b",
                                                      "rb+", "w+", "w+b", "wb+", "a+", "a+b", "ab+"};
        if (std::find(std::begin(kModes), std::end(kModes), *m) == std::end(kModes)) {
          c_.diags.report(DiagId::SemaOperatorArgValue, span(NodeId(nodes[1])))
              .arg(fname)
              .arg("type")
              .arg("must be one of table 9-24 (\"r\", \"w\", \"a\", \"r+\", ...)");
          return false;
        }
      }
      return true;
    case Builtin::
        Limit:  // LRM 9.17.3: $limit(access, "pnjlim", vt, vcrit), $limit(access, "fetlim", vto), or a user function
      if (ids.size() >= 2 && HExprId(ids[1]).valid() && m_.type(HExprId(ids[1])) != Type::String) {
        c_.diags.report(DiagId::SemaTypeMismatch, span(NodeId(nodes[1])))
            .arg("a limiting function name (\"pnjlim\", \"fetlim\" or an analog function)")
            .arg(aType(m_.type(HExprId(ids[1]))));
        return false;
      }
      if (auto f = lit(1)) {
        size_t want = *f == "pnjlim" ? 4 : *f == "fetlim" ? 3 : 0;
        if (want && ids.size() < want) {
          c_.diags.report(DiagId::SemaArgCount, span(call))
              .arg(std::string(fname) + "(..., \"" + std::string(*f) + "\", ...)")
              .arg(std::to_string(want))
              .arg(static_cast<long long>(ids.size()));
          return false;
        }
        // After the function's own arguments: a sign, then the seed, the value the branch
        // starts from before the first iterate (SPICE's initial junction voltage): no
        // solution exists yet, so the seed cannot read one.
        if (want && ids.size() > want + 1 && HExprId(ids[want + 1]).valid() && readsSolution(HExprId(ids[want + 1]))) {
          c_.diags.report(DiagId::SemaOperatorArgValue, span(NodeId(nodes[want + 1])))
              .arg(fname)
              .arg("seed")
              .arg(
                  "cannot depend on the solution: it is the value the branch starts from, before the first iterate "
                  "(LRM 9.17.3)");
          return false;
        }
      }
      return true;
    case Builtin::Realtime:
      if (c.mode ==
          Ctx::Analog) {  // LRM 9.9: $realtime is a function of the digital context; analog code reads $abstime
        c_.diags.report(DiagId::SemaWrongContext, span(call))
            .arg("`$realtime`")
            .arg("the analog context")
            .help("read `$abstime`");
        return false;
      }
      return true;
    case Builtin::SScanf:
    case Builtin::Fscanf:  // LRM 9.5.4: the conversions are lower case
      if (auto f = lit(1)) {
        for (size_t i = 0; i + 1 < f->size(); ++i) {
          if ((*f)[i] != '%') continue;
          size_t j = i + 1;
          if (j < f->size() && (*f)[j] == '%') {
            i = j;
            continue;
          }
          if (j < f->size() && (*f)[j] == '*') ++j;
          while (j < f->size() && (*f)[j] >= '0' && (*f)[j] <= '9') ++j;
          if (j < f->size() && (*f)[j] >= 'A' && (*f)[j] <= 'Z') {
            c_.diags.report(DiagId::SemaFormatSpec, span(NodeId(nodes[1])))
                .arg(std::string(f->substr(i, j - i + 1)))
                .arg("a scan conversion is lower case (LRM 9.5.4)");
            return false;
          }
          i = j;
        }
      }
      return true;
    default: return true;
  }
}

// $analog_node_alias(net, "path"), $analog_port_alias(net, "path") (LRM 9.20): the flattener resolves a call it can
// (src/hier: the net joins the node the path names, the call is 1); anywhere else the path names nothing of the
// design and the call is 0.
HExprId Analyzer::aliasCall(NodeId n, Builtin b, Ctx& c) {
  std::string_view fname = info(b).spelling;
  std::span<const uint32_t> args = ast_.list(n);
  auto bad = [&](NodeId at, const std::string& why) {
    c_.diags.report(DiagId::SemaWrongContext, span(at))
        .arg("`" + std::string(fname) + "` " + why)
        .arg("this place (LRM 9.20)");
    return errorExpr(n);
  };
  if (args.size() != 2) {
    c_.diags.report(DiagId::SemaArgCount, span(n)).arg(fname).arg("2").arg(static_cast<long long>(args.size()));
    return errorExpr(n);
  }
  if (c.initialTok == 0) return bad(n, "outside an analog initial block");
  if (c.condDepth > 0) return bad(n, "under a condition that is not constant");
  NodeId a0 = unwrap(NodeId(args[0])), a1 = unwrap(NodeId(args[1]));
  if (ast_.kind(a0) != NodeKind::Ident)
    return bad(a0, "with a first argument that is not a net name (no bit or part selects)");
  const Entity* e = scope_.find(sym(ast_.mainToken(a0)));
  if (!e || e->kind != Entity::Net) {
    if (!e)
      unknownName("net", ast_.mainToken(a0));
    else
      return bad(a0, "with a first argument that is not a net");
    return errorExpr(n);
  }
  if (m_.nets[e->index].isPort)
    return bad(a0, "with a port as its first argument (a local net of the module is aliased)");
  HExprId path = expr(a1, c);
  if (isError(path)) return errorExpr(n);
  if (m_.type(path) != Type::String || (!isStringLiteral(path) && m_.op(path) != HOp::ParamRef))
    return bad(a1, "with a path that is neither a string literal nor a string parameter");
  if (isStringLiteral(path)) {  // a reference to a node that is itself aliased here
    std::string_view t = c_.strings.str(c_.pool.value(InternId(m_.a(path))).s);
    if (const Entity* te = scope_.find(c_.strings.intern(t));
        te && te->kind == Entity::Net && aliasedNets_.count(te->index))
      return bad(a1, "naming `" + std::string(t) + "`, a net that is itself aliased");
  }
  aliasedNets_.insert(e->index);
  uint32_t x = static_cast<uint32_t>(m_.extra.size());
  m_.extra.push_back(0);
  return add(HOp::Call, Type::Integer, static_cast<uint32_t>(b), x, n);
}

// $simprobe(instance, name [, fallback]) (LRM 9.16): the flattener replaces a call that
// names an output variable or parameter of a sibling instance; what reaches sema names
// nothing of the design and is its fallback (an error without one).
HExprId Analyzer::simprobeCall(NodeId n, Ctx& c) {
  std::span<const uint32_t> args = ast_.list(n);
  if (args.size() < 2 || args.size() > 3) {
    c_.diags.report(DiagId::SemaArgCount, span(n))
        .arg("$simprobe")
        .arg("2 or 3")
        .arg(static_cast<long long>(args.size()));
    return errorExpr(n);
  }
  for (size_t k = 0; k < 2; ++k) {
    HExprId e = expr(NodeId(args[k]), c);
    if (!isError(e) && m_.type(e) != Type::String) {
      c_.diags.report(DiagId::SemaTypeMismatch, span(NodeId(args[k])))
          .arg("a string")
          .arg(aType(m_.type(e)))
          .label(k == 0 ? "the instance name" : "the name of a parameter or output variable");
      return errorExpr(n);
    }
  }
  if (args.size() < 3) {
    c_.diags.report(DiagId::SemaWrongContext, span(n))
        .arg("a `$simprobe` that names no sibling's parameter or output variable and has no fallback")
        .arg("a module (LRM 9.16)");
    return errorExpr(n);
  }
  return toReal(expr(NodeId(args[2]), c));
}

// LRM 9.13.2: the constant arguments of a distribution. A count (degrees of freedom,
// Erlang's k) is an integer that 32 bits hold, wherever the call is; a mean or count
// that is not greater than zero is an error where the call surely runs (not in a dead
// operand, a conditional or a loop: there it fails the run when it does).
bool Analyzer::randomArgsOk(Builtin b, const ScratchVec<uint32_t>& ids, std::span<const uint32_t> args, const Ctx& c) {
  std::string_view fname = info(b).spelling;
  size_t countArg = SIZE_MAX, meanArg = SIZE_MAX;
  switch (b) {
    case Builtin::RdistExponential:
    case Builtin::RdistPoisson:
    case Builtin::DistExponential:
    case Builtin::DistPoisson: meanArg = 1; break;
    case Builtin::RdistChiSquare:
    case Builtin::RdistT:
    case Builtin::DistChiSquare:
    case Builtin::DistT: countArg = 1; break;
    case Builtin::RdistErlang:
    case Builtin::DistErlang: countArg = 1, meanArg = 2; break;
    default: return true;
  }
  bool sure = !c.dead && c.condDepth == 0 && c.provisional == kNone32 && c.loopTok == 0 && c.eventTok == 0;
  auto value = [&](size_t k) -> std::optional<double> {
    if (k >= ids.size() || !HExprId(ids[k]).valid()) return std::nullopt;
    auto v = quietConst(HExprId(ids[k]));
    if (!v || !v->isNumeric()) return std::nullopt;
    return v->asReal();
  };
  if (auto v = value(countArg)) {
    const char* what = b == Builtin::RdistErlang || b == Builtin::DistErlang ? "k-stage count" : "degrees of freedom";
    if (*v != std::floor(*v) || std::fabs(*v) > 2147483647.0) {
      c_.diags.report(DiagId::SemaOperatorArgValue, span(NodeId(args[countArg])))
          .arg(fname)
          .arg(what)
          .arg("shall be an integer: a fractional or out-of-range count (LRM 9.13.2)");
      return false;
    }
    if (sure && *v <= 0.0) {
      c_.diags.report(DiagId::SemaOperatorArgValue, span(NodeId(args[countArg])))
          .arg(fname)
          .arg(what)
          .arg("shall be greater than zero (LRM 9.13.2)");
      return false;
    }
  }
  if (auto v = value(meanArg); v && sure && *v <= 0.0) {
    c_.diags.report(DiagId::SemaOperatorArgValue, span(NodeId(args[meanArg])))
        .arg(fname)
        .arg("mean")
        .arg("shall be greater than zero (LRM 9.13.2)");
    return false;
  }
  return true;
}

// $limit(access, fn, args...) with fn an analog function (LRM 9.17.3): fn(vnew, vold,
// args...) limits the iterate. The reference runner does not limit (every $limit is the
// access itself at a converged point, the value fn returns when vnew == vold), so the
// call is the built-in's with the access alone, once the function is checked: an
// analog function with an input for vnew, vold and each further argument.
HExprId Analyzer::limitUserFunction(NodeId n, uint32_t fi, Ctx& c) {
  std::span<const uint32_t> args = ast_.list(n);
  const HFunction& f = m_.functions[fi];
  NodeId fnNode = unwrap(NodeId(args[1]));
  if (c.mode != Ctx::Analog || c.function != kNone32) {
    c_.diags.report(DiagId::SemaWrongContext, span(n))
        .arg("`$limit`")
        .arg(c.function != kNone32 ? "an analog function" : "this context");
    return errorExpr(n);
  }
  if (c.initialTok != 0 && inAnalogInitial(c, span(n), "`$limit`")) return errorExpr(n);
  bool bad = false;
  if (f.args.size() != args.size()) {
    c_.diags.report(DiagId::SemaArgCount, span(fnNode))
        .arg(str(f.name))
        .arg(std::to_string(f.args.size()))
        .arg(static_cast<long long>(args.size()))
        .label(
            "a limiting function takes the new value, the old value and each further argument of `$limit` (LRM "
            "9.17.3)")
        .secondary(DiagSpan::token(ast_.mainToken(f.node)), "function declared here");
    bad = true;
  }
  for (const HFunction::Arg& a : f.args)
    if (a.dir != PortDir::Input && !bad) {
      c_.diags.report(DiagId::SemaWrongContext, span(fnNode))
          .arg("a limiting function with an `output` or `inout` argument")
          .arg("`$limit` (LRM 9.17.3)");
      bad = true;
    }
  HExprId access = builtinArg(Builtin::Limit, 0, NodeId(args[0]), c);
  for (size_t k = 2; k < args.size(); ++k) {
    HExprId e = expr(NodeId(args[k]), c);
    bad = bad || isError(e) || !numeric(e);
  }
  if (bad || isError(access)) return errorExpr(n);
  uint32_t x = static_cast<uint32_t>(m_.extra.size());
  m_.extra.push_back(1);
  m_.extra.push_back(access.v);
  return add(HOp::Call, Type::Real, static_cast<uint32_t>(Builtin::Limit), x, n);
}

// $clog2(n) (LRM 9.14, 1364 17.11.1): the argument is an unsigned number of its own width
// (`$clog2(4'shf)` is 4), and so is one of more than 32 bits, exactly.
HExprId Analyzer::clog2Call(NodeId n, Ctx& c) {
  const NodeId an(ast_.list(n)[0]);
  const HExprId e = literalAsInt(expr(an, c));
  if (isError(e) || !numeric(e)) return errorExpr(n);
  if (m_.type(e) == Type::Real) {
    c_.diags.report(DiagId::SemaTypeMismatch, span(an))
        .arg("an integer")
        .arg("a real")
        .label("argument 1 of `$clog2` is an integer");
    return errorExpr(n);
  }
  const uint32_t shape = shapeOf(e), width = widthOf(shape);
  if (m_.type(e) == Type::Integer) {
    const HExprId mask = intImm(static_cast<int32_t>(lowMask(width)), n);
    const bool narrow = isSignedShape(shape) && width < 32;
    return call1(Builtin::Clog2, narrow ? add(HOp::BitAnd, Type::Integer, e.v, mask.v, n) : e, Type::Integer, n);
  }
  // A Long: its low and high halves, one call (Builtin::Clog2 of two integers); or the
  // width for a signed value wider than 64 bits whose held bits are negative (its high bits are ones).
  const HExprId u = unsignedBits(e);
  const HExprId low = fold(add(HOp::Cvt, Type::Integer, u.v, 0, n)),
                high = fold(add(HOp::Cvt, Type::Integer, longOp(HOp::Shr, u, longConst(32, 64, n), n).v, 0, n));
  const uint32_t x = static_cast<uint32_t>(m_.extra.size());
  m_.extra.insert(m_.extra.end(), {2u, low.v, high.v});
  const HExprId bits = add(HOp::Call, Type::Integer, static_cast<uint32_t>(Builtin::Clog2), x, n);
  if (width <= 64 || !isSignedShape(shape)) return bits;
  const HExprId negative =
      add(HOp::Cvt, Type::Integer, add(HOp::CmpLt, Type::Long, u.v, longConst(0, 64, n).v, n).v, 0, n);
  return select(negative, intImm(static_cast<int32_t>(width), n), bits, Type::Integer, n);
}

// LRM 4.5.4: `idt(x)` without an initial condition is, in DC, "contained within a negative feedback loop that forces
// its argument to zero", its value "generally the DC value": an unknown y of the module's equations, `I(idt$k) <+
// ddt(V(idt$k)) - x` on an internal net (in DC x = 0 with y free; in time dy/dt = x), and the call is V(idt$k). The
// contribution is placed before the statement that holds the call (pendingStmts_).
HExprId Analyzer::builtinCall(NodeId n, Builtin b, Ctx& c) {
  HExprId r = builtinCallInner(n, b, c);
  if (b != Builtin::Idt || isError(r) || m_.op(r) != HOp::Call || m_.extra[m_.b(r)] != 1 || c.mode != Ctx::Analog ||
      c.function != kNone32 || c.initialTok != 0 || c.dead)
    return r;
  InternId disc;
  if (const HGlobals::Decl* d = g_.findDiscipline(c_.strings.intern("electrical"));
      d && c_.pool.discipline(d->id).continuous)
    disc = d->id;
  for (const HGlobals::Decl& d : g_.disciplines)
    if (!disc.valid() && c_.pool.discipline(d.id).continuous && c_.pool.discipline(d.id).potential.valid() &&
        c_.pool.discipline(d.id).flow.valid())
      disc = d.id;
  if (!disc.valid()) return r;
  HExprId x = HExprId(m_.extra[m_.b(r) + 1]);
  HNet net;
  net.name = c_.strings.intern("idt$" + std::to_string(idtNets_++));
  net.kind = NetKind::Analog;
  net.discipline = disc;
  net.node = n;
  uint32_t y = static_cast<uint32_t>(m_.nets.size());
  m_.nets.push_back(net);
  HExprId vy = add(HOp::Potential, Type::Real, y, kNone32, n);
  HExprId target = add(HOp::Flow, Type::Real, y, kNone32, n);
  HExprId value = add(HOp::Sub, Type::Real,
                      call1(Builtin::Ddt, add(HOp::Potential, Type::Real, y, kNone32, n), Type::Real, n).v, x.v, n);
  directPairs_.push_back(BranchUse{y, kNone32, n});
  addTarget(target);
  pendingStmts_.push_back(addStmt(HStmtKind::Contribute, target.v, value.v, 0, n).v);
  return vy;
}

HExprId Analyzer::builtinCallInner(NodeId n, Builtin b, Ctx& c) {
  if (b == Builtin::Limit && ast_.list(n).size() >= 2)
    if (NodeId fn = unwrap(NodeId(ast_.list(n)[1])); ast_.kind(fn) == NodeKind::Ident)
      if (const Entity* e = scope_.find(sym(ast_.mainToken(fn))); e && e->kind == Entity::Function)
        return limitUserFunction(n, e->index, c);
  if (b == Builtin::NoiseTable || b == Builtin::NoiseTableLog) return noiseTableCall(n, b, c);
  if (b == Builtin::Simprobe) return simprobeCall(n, c);
  if (b == Builtin::TableModel) return tableModelCall(n, c);
  if (b == Builtin::AnalogNodeAlias || b == Builtin::AnalogPortAlias) return aliasCall(n, b, c);
  if (b == Builtin::Clog2 && ast_.list(n).size() == 1 && c.mode != Ctx::Digital) return clog2Call(n, c);
  if ((b == Builtin::Xposition || b == Builtin::Yposition || b == Builtin::Angle || b == Builtin::Hflip ||
       b == Builtin::Vflip) &&
      ast_.list(n).empty())
    if (uint32_t gp = geometryParam(info(b).spelling); gp != kNone32)
      return add(HOp::ParamRef, Type::Real, gp, 0, n);  // set by a card through an alias
  const BuiltinInfo& bi = info(b);
  uint32_t tok = ast_.mainToken(n);
  std::span<const uint32_t> args = ast_.list(n);
  // Event functions exist only in the event expression of `@(...)` (LRM 5.10).
  if (bi.cls == BuiltinClass::Event && !c.inEvent) {
    c_.diags.report(DiagId::SemaEventContext, DiagSpan::token(tok))
        .arg(bi.spelling)
        .label("not inside the event expression of an `@(...)`")
        .help("write `@(" + std::string(bi.spelling) + "(...)) statement;`");
    Ctx quiet = c;
    quiet.inEvent = true;
    for (uint32_t a : args) expr(NodeId(a), quiet);
    return errorExpr(n);
  }
  Ctx inner = c;
  inner.inEvent = false;  // the arguments of an event function are ordinary expressions
  ScratchVec<uint32_t> ids;
  bool bad = false;
  const bool operatorCall = bi.cls == BuiltinClass::AnalogOp || bi.cls == BuiltinClass::Event;
  const bool filter = isFilter(b);
  ArrayVal vecs[2];
  bool vecNull[2] = {false, false};
  for (size_t i = 0; i < args.size(); ++i) {
    if (filter && (i == 1 || i == 2)) {  // a coefficient or root vector: an array (LRM 4.5.11, A.8.2)
      ids.push_back(HExprId().v);
      NodeId an = unwrap(NodeId(args[i]));
      if (ast_.kind(an) == NodeKind::EmptyArg) {
        vecNull[i - 1] = true;
        continue;
      }
      if (ast_.kind(an) == NodeKind::Concat || ast_.kind(an) == NodeKind::Replicate) {
        arrayError(an, "a concatenation is not a coefficient vector",
                   "write the vector as an assignment pattern `'{...}`");
        bad = true;
        continue;
      }
      vecs[i - 1] = arrayValue(an, inner);
      vecs[i - 1].arrayType = Type::Error;  // coefficients of any numeric type
      if (!fitArray(vecs[i - 1], Type::Real, {static_cast<uint32_t>(vecs[i - 1].elems.size())}, an,
                    std::string("argument ") + std::to_string(i + 1) + " of `" + std::string(bi.spelling) + "`") ||
          vecs[i - 1].shape.size() != 1) {
        if (vecs[i - 1].ok && vecs[i - 1].shape.size() != 1)
          arrayError(an, "a coefficient vector has one dimension", "not a vector");
        bad = true;
      }
      continue;
    }
    if (operatorCall && ast_.kind(NodeId(args[i])) == NodeKind::EmptyArg) {  // `cross(x, , , , en)`: a null argument
      ids.push_back(HExprId().v);
      continue;
    }
    HExprId e = builtinArg(b, i, NodeId(args[i]), inner);
    bad = bad || isError(e);
    ids.push_back(e.v);
  }
  if (args.size() < bi.minArgs || args.size() > bi.maxArgs) {
    std::string want = bi.minArgs == bi.maxArgs ? std::to_string(bi.minArgs)
                       : bi.maxArgs == 255      ? "at least " + std::to_string(bi.minArgs)
                                                : std::to_string(bi.minArgs) + " to " + std::to_string(bi.maxArgs);
    c_.diags.report(DiagId::SemaArgCount, span(n))
        .arg(bi.spelling)
        .arg(want)
        .arg(static_cast<long long>(args.size()))
        .label("wrong number of arguments");
    return errorExpr(n);
  }
  if (!bad && !systemFunctionArgsOk(b, ids, args, n, c)) return errorExpr(n);
  if (!bad && operatorCall && !operatorArgsOk(b, ids, args, n)) return errorExpr(n);
  if (!bad && filter && !filterArgsOk(b, ids, args, vecs, vecNull, n)) return errorExpr(n);
  if (!bad && isPureMath(b) && !c.dead && c.mode == Ctx::Analog && !mathDomainOk(b, ids, n)) return errorExpr(n);
  if (!bad && b == Builtin::Transition) applyDefaultTransition(ids, tok, n);
  if (!bad && !randomArgsOk(b, ids, args, c)) return errorExpr(n);
  if (!bad && b == Builtin::RdistUniform && ids.size() >= 3)  // LRM 9.13.2: start below end
    if (auto lo = quietConst(HExprId(ids[1])), hi = quietConst(HExprId(ids[2]));
        lo && hi && lo->isNumeric() && hi->isNumeric() && !(lo->asReal() < hi->asReal())) {
      c_.diags.report(DiagId::SemaOperatorArgValue, span(NodeId(args[1])))
          .arg(bi.spelling)
          .arg("start")
          .arg("shall be smaller than the end value");
      return errorExpr(n);
    }
  if (!bad) {  // LRM 9.13: the type string of $arandom and $rdist_* ("global", "instance") belongs to a paramset
    size_t typeArg = randomTypeArg(b);
    if (typeArg < args.size()) {
      c_.diags.report(DiagId::SemaWrongContext, span(NodeId(args[typeArg])))
          .arg("the type string of `" + std::string(bi.spelling) + "`")
          .arg("a module: it is only allowed within a paramset")
          .label("\"global\" or \"instance\" selects the random sequence of a paramset");
      return errorExpr(n);
    }
  }
  if (b == Builtin::Limexp && c.mode == Ctx::Constant) {  // LRM 4.3.1: limexp keeps state for the solver
    c_.diags.report(DiagId::ConstNotConstant, span(n))
        .arg("`limexp`")
        .label("limexp limits the step of the solver; it is not a constant function")
        .help("write `exp(...)` in a constant expression");
    return errorExpr(n);
  }
  // `parameter real minr = $simparam("minr", 1.0e-3)` (HICUM/L2): a name this simulator
  // does not publish (kPublishedSimParams, sim/device.h) yields its default, a constant (LRM 9.15); a
  // published one is a simulator option, known only when the simulation runs.
  if (b == Builtin::Simparam && c.mode == Ctx::Constant && args.size() == 2 &&
      ast_.kind(unwrap(NodeId(args[0]))) == NodeKind::StringLit) {
    std::string_view lit = text(ast_.mainToken(unwrap(NodeId(args[0]))));
    std::string_view nm = lit.size() >= 2 ? lit.substr(1, lit.size() - 2) : lit;
    if (!isPublishedSimParam(nm)) return expr(unwrap(NodeId(args[1])), c);
  }
  if (!isPureMath(b)) {
    const char* kind = bi.cls == BuiltinClass::AnalogOp ? "analog operator `"
                       : bi.cls == BuiltinClass::Event  ? "event function `"
                       : bi.cls == BuiltinClass::Noise  ? "small-signal function `"
                                                        : "system function `";
    auto what = [&] {
      return std::string(kind) + std::string(bi.spelling) + "`";
    };  // built only for a diagnostic
    if (c.mode == Ctx::Constant) {
      c_.diags.report(DiagId::ConstNotConstant, span(n)).arg(what()).label("its value is only known during simulation");
      return errorExpr(n);
    }
    if (c.mode == Ctx::Digital) {
      c_.diags.report(DiagId::SemaWrongContext, span(n))
          .arg(what())
          .arg("a digital process")
          .label("only meaningful in an `analog` block");
      return errorExpr(n);
    }
    if ((bi.cls == BuiltinClass::AnalogOp || bi.cls == BuiltinClass::Event || bi.cls == BuiltinClass::Noise) &&
        c.initialTok != 0 && inAnalogInitial(c, DiagSpan::token(tok), what()))
      return errorExpr(n);
    if (c.function != kNone32 && bi.cls != BuiltinClass::SysFunc &&
        bi.cls != BuiltinClass::Impure) {  // LRM 4.7.1, 4.5.15
      c_.diags.report(DiagId::SemaFunctionScope, DiagSpan::token(tok))
          .arg(bi.cls == BuiltinClass::AnalogOp ? "analog operator" : "the function")
          .arg(bi.spelling)
          .label("not allowed in the body of an analog function");
      return errorExpr(n);
    }
    if (bi.cls == BuiltinClass::AnalogOp && b != Builtin::Limit && b != Builtin::Ddx &&
        c.eventTok != 0) {  // LRM 4.5.15
      c_.diags.report(DiagId::SemaStatementContext, DiagSpan::token(tok))
          .arg("analog operator `" + std::string(bi.spelling) + "`")
          .arg("an event-controlled statement")
          .secondary(DiagSpan::token(c.eventTok), "the event control")
          .note("an analog operator keeps state from one time step to the next and must be evaluated at every one")
          .help("evaluate it unconditionally into a variable before the event control");
      return errorExpr(n);
    }
    if (b == Builtin::Absdelta &&
        text(tok) != "absdelta$a2d") {  // LRM 5.10.3.4: digital initial and always blocks only
      c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(tok))
          .arg("event function `absdelta`")
          .arg("an analog block")
          .label("absdelta samples an analog signal for digital code");
      return errorExpr(n);
    }
    if (bi.cls == BuiltinClass::AnalogOp && b != Builtin::Limit && b != Builtin::Ddx && c.condDepth == 0 &&
        c.provisional != kNone32)
      provisionalOps_.push_back(ProvisionalOp{tok, b, c.provisional});  // decided at the end of the module
    if (bi.cls == BuiltinClass::AnalogOp && b != Builtin::Limit && b != Builtin::Ddx && c.condDepth > 0) {
      c_.diags.report(DiagId::SemaAnalogOpInConditional, DiagSpan::token(tok))
          .arg(bi.spelling)
          .label("this operator keeps state between time steps")
          .secondary(DiagSpan::token(c.condTok), "so it must not depend on this condition")
          .note("an analog operator has to be evaluated on every time step, or its internal state is not updated")
          .help("evaluate it unconditionally into a variable, then use the variable inside the `if`");
      return errorExpr(n);
    }
  }
  if (bad) return errorExpr(n);
  // abs, min and max of integers are integers (LRM 4.3.1, table 4-14).
  Type type = builtinReturnsInteger(b) ? Type::Integer : b == Builtin::SimparamStr ? Type::String : Type::Real;
  if (b == Builtin::Abs || b == Builtin::Min || b == Builtin::Max) {
    bool allInt = true;
    for (uint32_t id : ids) allInt = allInt && m_.op(HExprId(id)) == HOp::IntToReal;
    if (allInt) {
      for (uint32_t& id : ids) id = m_.a(HExprId(id));  // undo the conversion
      type = Type::Integer;
    }
  }
  bool zeroTau = false;
  if (filter && isZiFilter(b) && ids.size() > 4 && HExprId(ids[4]).valid())
    if (auto tau = quietConst(HExprId(ids[4])); tau && tau->isNumeric() && tau->asReal() == 0.0) zeroTau = true;
  if (filter) {  // the vectors flattened: x, length, elements..., length, elements..., the rest
    ScratchVec<uint32_t> flat{ids[0]};
    for (int k = 0; k < 2; ++k) {
      flat.push_back(toReal(intImm(static_cast<int32_t>(vecs[k].elems.size()), n)).v);
      for (HExprId e : vecs[k].elems) flat.push_back(e.v);
    }
    flat.insert(flat.end(), ids.begin() + 3, ids.end());
    ids = flat;
  }
  uint32_t x = static_cast<uint32_t>(m_.extra.size());
  m_.extra.push_back(static_cast<uint32_t>(ids.size()));
  m_.extra.insert(m_.extra.end(), ids.begin(), ids.end());
  HExprId call = add(HOp::Call, type, static_cast<uint32_t>(b), x, n);
  if (zeroTau) ziZeroTau_.insert(call.v);
  return call;
}

}  // namespace vams::sema
