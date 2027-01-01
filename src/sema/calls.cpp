// Calls: which function a name is, the built-in and system functions (LRM 4.3, clause 9) and their arguments, and
// the functions a VPI application registered (12.32).
#include "analyzer.h"

#include <algorithm>
#include <cmath>
#include "vams/base/thread_pool.h"
#include "vams/elab/systf.h"  // the names of IEEE 1364 clause 17
#include "vams/sim/device.h"  // kPublishedSimParams: the names $simparam publishes
#include "vams/sim/fileio.h"
#include "vams/sim/filters.h"
#include "vams/source/file_table.h"

namespace vams::sema {

// A task called as a function, a digital one from an analog block: reported at the call `n`.
HExprId Analyzer::misusedSystf(NodeId n, bool asTask, const char* why) {
  const uint32_t tok = ast_.mainToken(n);
  c_.diags.report(asTask ? DiagId::SemaUnknownSysTask : DiagId::SemaUnknownFunction, DiagSpan::token(tok))
      .arg(text(tok))
      .label(why);
  return errorExpr(n);
}

// VPI hook: a call of an analog system task or function a loaded application registered
// (Verilog-AMS 12.32; src/vpi/analog_systf.h has the scheme). A function call is its
// value; a task enable (`asTask`) is a statement: the call, then each variable argument
// takes what the application put on it. Returns the call; `outs` gets the task's
// assignments.
HExprId Analyzer::userSystf(NodeId n, const vpi::AnalogSystfFound& u, Ctx& c, bool asTask, ScratchVec<uint32_t>* outs) {
  if (u.function == asTask) {
    for (uint32_t a : ast_.list(n)) expr(NodeId(a), c);
    return misusedSystf(n, asTask,
                        asTask ? "registered as an analog system function, called as a task (Verilog-AMS 12.32.1)"
                               : "registered as an analog system task, called as a function (Verilog-AMS 12.32.1)");
  }
  const uint32_t tok = ast_.mainToken(n);
  vpi::AnalogSite site;
  site.systf = u.index;
  site.function = u.function;
  site.integer = u.integer;
  site.name = std::string(text(tok));
  site.module = str(m_.name);
  const SourceLoc loc = c_.ts.loc(tok);
  site.line = c_.sm.lineCol(loc).line;
  site.file = c_.sm.path(c_.sm.fileOf(c_.sm.spelling(loc)));
  ScratchVec<uint32_t> ids;
  ScratchVec<std::pair<uint32_t, uint32_t>> vars;  // (argument number, variable)
  bool bad = false;
  for (uint32_t a : ast_.list(n)) {
    const NodeId an = unwrap(NodeId(a));
    const bool omitted = ast_.kind(an) == NodeKind::EmptyArg;
    const HExprId e = omitted ? realImm(0.0, an) : expr(an, c);
    bad = bad || isError(e);
    if (bad) continue;
    ids.push_back(e.v);
    site.args.push_back(systfArg(an, omitted ? HExprId() : e));
    if (m_.op(e) == HOp::VarRef) vars.emplace_back(static_cast<uint32_t>(site.args.size()), m_.a(e));
  }
  if (bad) return errorExpr(n);
  const uint32_t id = vpi::addAnalogSite(std::move(site));
  auto callSite = [&](int32_t mode, std::span<const uint32_t> args, Type type) {
    ScratchVec<uint32_t> all{intImm(static_cast<int32_t>(id), n).v, intImm(mode, n).v};
    all.insert(all.end(), args.begin(), args.end());
    return callOf(Builtin::VpiSystf, type, all, n);
  };
  if (!asTask) return callSite(0, ids, u.integer ? Type::Integer : Type::Real);
  const HExprId call = callSite(-1, ids, Type::Real);
  if (outs)
    for (auto [k, var] : vars) {
      const HExprId value = callSite(static_cast<int32_t>(k), {}, m_.vars[var].type);
      outs->push_back(addStmt(HStmtKind::Assign, var, value.v, 0, n).v);
    }
  return call;
}

// What the application can ask about the argument `an`; `e`: its expression, invalid if it is omitted.
vpi::AnalogSiteArg Analyzer::systfArg(NodeId an, HExprId e) {
  vpi::AnalogSiteArg arg;
  for (uint32_t t = ast_.firstToken(an); t <= ast_.lastToken(an) && t != 0; ++t) arg.text += text(t);
  arg.type = vpiOperation;
  arg.omitted = !e.valid();
  if (arg.omitted) return arg;
  arg.string = m_.type(e) == Type::String;
  arg.integer = m_.type(e) == Type::Integer;
  switch (m_.op(e)) {
    case HOp::VarRef:
      arg.type = arg.integer ? vpiIntegerVar : arg.string ? vpiStringVar : vpiRealVar;
      arg.var = str(m_.vars[m_.a(e)].name);
      break;
    case HOp::Const:
    case HOp::IntImm: arg.type = vpiConstant; break;
    case HOp::ParamRef: arg.type = vpiParameter; break;
    case HOp::Potential:
    case HOp::Flow:
    case HOp::PortFlow: arg.type = vpiAccessFunc; break;
    default: break;
  }
  if (const auto v = quietConst(e); v && (v->isNumeric() || v->type == Type::String)) {
    arg.constant = true;
    if (v->type == Type::String)
      arg.constText = str(v->s);
    else
      arg.value = v->asReal();
  }
  return arg;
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
  if (vpi::isDigitalSystf(name))  // registered, but for digital processes (vpi_register_systf)
    return misusedSystf(
        n, asTask,
        asTask ? "registered as a digital system task: an analog block cannot call it (Verilog-AMS 12.32)"
               : "registered as a digital system function: an analog block cannot call it (Verilog-AMS 12.32)");
  auto d = c_.diags.report(DiagId::SemaUnregisteredSystf, DiagSpan::token(tok));
  d.arg(asTask ? "task" : "function")
      .arg(name)
      .label(asTask ? "a user-defined system task (LRM 2.8.3): without an application the call does nothing"
                    : "a user-defined system function (LRM 2.8.3): without an application its value is 0.0");
  if (!asTask && c_.device) d.error();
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
  const uint32_t tok = ast_.mainToken(n);
  const TK kind = c_.ts.kind(tok);
  const std::string_view name = calleeName(tok);
  if (kind == TK::Identifier) {
    if (recursiveCalls_.count(tok)) return errorExpr(n);
    if (const Entity* e = scope_.find(sym(tok)))
      if (const auto r = calledEntity(n, *e, c)) return *r;
  }
  const bool system = kind == TK::SystemIdentifier;
  if (system && c.mode == Ctx::Analog)  // VPI hook: Verilog-AMS 12.32
    if (auto u = vpi::findAnalogSystf(name)) return userSystf(n, *u, c, false);
  if (system && name == "$mx$known") return mixedValue(n, c);
  if (system && (name == "$mx$bit" || name == "$mx$word")) return mixedBits(n, name == "$mx$word", c);
  if (system && c.mode != Ctx::Digital && (name == "$realtobits" || name == "$bitstoreal"))
    return bitsCall(n, name == "$realtobits", c);

  const TokenValues::NameInfo known = escaped(tok) ? TokenValues::NameInfo{} : c_.values.name(sym(tok), c_.strings);
  constexpr auto kNone = TokenValues::NameInfo::kNoBuiltin;
  uint32_t b = known.builtin != kNone ? known.builtin : known.mathAlias;  // $sin, $log10, ...: as sin, log (LRM 4.3)
  if (b == kNone || b == idx(Builtin::VpiSystf)) b = kNone32;             // (that one is made by userSystf only)
  if (name == "absdelta$a2d")
    b = idx(Builtin::Absdelta);  // of a digital process, run by the analog program (src/mixed)
  if (b != kNone32 && (kBuiltins[b].langs & langBit(c_.language))) return builtinCall(n, static_cast<Builtin>(b), c);
  if (system && c.mode == Ctx::Analog && !standardSystfName(name)) return unregisteredSystf(n, c, false);
  // `potential(b)`: generic access (LRM 5.4.1)
  if (kind == TK::KwPotential || kind == TK::KwFlow || (!system && looksLikeAccess(n, sym(tok))))
    return accessExpr(n, c);
  return unknownFunction(n, name, b != kNone32, c);
}

// The call of a name this module declares; none: the name does not decide it.
std::optional<HExprId> Analyzer::calledEntity(NodeId n, const Entity& e, Ctx& c) {
  const uint32_t tok = ast_.mainToken(n);
  if (e.kind == Entity::Function) return userCall(n, e.index, c);
  if (e.kind == Entity::Var && c.function != kNone32 && e.index == m_.functions[c.function].result) {
    c_.diags.report(DiagId::SemaFunctionRule, DiagSpan::token(tok))
        .arg(text(tok))
        .arg("it calls itself")
        .label("a recursive call (LRM 4.7.3)");
  } else if (e.kind == Entity::Param) {  // LRM 5.5.1: a parameter hides an access function
    c_.diags.report(DiagId::SemaWrongContext, span(n))
        .arg("a call of `" + std::string(text(tok)) + "`")
        .arg("this scope, where `" + std::string(text(tok)) + "` names a parameter")
        .secondary(DiagSpan::token(e.tok), "the parameter");
  } else {
    return std::nullopt;
  }
  for (uint32_t a : ast_.list(n)) expr(NodeId(a), c);
  return errorExpr(n);
}

// A call of nothing this language has here. `otherLanguage`: a built-in, but not of the language compiled.
HExprId Analyzer::unknownFunction(NodeId n, std::string_view name, bool otherLanguage, const Ctx& c) {
  const uint32_t tok = ast_.mainToken(n);
  // A system function of a standard that only the digital context has: `$signed` (LRM Table
  // 9-8), or the driver access functions, which connect modules call (LRM 9.22).
  if (c_.ts.kind(tok) == TK::SystemIdentifier && c.mode == Ctx::Analog && c_.language != Language::Verilog &&
      !otherLanguage && (elab::sysFuncId(name) != kNone32 || name.starts_with("$driver_"))) {
    const bool driver = name.starts_with("$driver_") || name == "$receiver_count";
    c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(tok))
        .arg((driver ? "the driver access function `" : "the digital system function `") + std::string(name) + "`")
        .arg("an analog block")
        .label(driver ? "only a connect module calls it, in its digital context (LRM 9.22)"
                      : "available in the digital context only (LRM 9.2)");
    return errorExpr(n);
  }
  auto d = c_.diags.report(DiagId::SemaUnknownFunction, DiagSpan::token(tok));
  d.arg(name).label("no built-in or access function has this name");
  std::vector<std::string_view> names;
  for (const BuiltinInfo& bi : kBuiltins) names.push_back(bi.spelling);
  if (otherLanguage)
    d.note("`" + std::string(name) +
           "` is a built-in of Verilog-A and Verilog-AMS, but this file is being compiled as " +
           displayName(c_.language));
  else if (name == "$limexp")
    d.help("the Verilog-A 1.0 name `$limexp` no longer exists: write `limexp`");
  else if (const std::string guess = closest(name, names); !guess.empty())
    d.help("did you mean `" + guess + "`?");
  return errorExpr(n);
}

// A call with `got` arguments that takes `least` to `most` (255: any number).
void Analyzer::wrongCount(NodeId call, std::string_view name, size_t least, size_t most, size_t got) {
  std::string want = std::to_string(least);
  if (most == 255)
    want = "at least " + want;
  else if (most != least)
    want += " to " + std::to_string(most);
  c_.diags.report(DiagId::SemaArgCount, span(call))
      .arg(name)
      .arg(want)
      .arg(static_cast<long long>(got))
      .label("wrong number of arguments");
}

// An argument, `at`, that is no `wanted`: reported.
HExprId Analyzer::wrongType(NodeId at, std::string_view wanted, HExprId got, const std::string& label) {
  auto d = c_.diags.report(DiagId::SemaTypeMismatch, span(at));
  d.arg(wanted).arg(aType(m_.type(got)));
  if (!label.empty()) d.label(label);
  return errorExpr(at);
}

// $clog2 (IEEE 1364 17.11.1) and file descriptors (LRM 9.5) take integers, not reals.
static bool takesNoReal(Builtin b, size_t index) {
  switch (b) {
    case Builtin::Clog2:
    case Builtin::Feof:
    case Builtin::Ftell:
    case Builtin::Rewind: return true;
    case Builtin::Fscanf:
    case Builtin::Ferror:
    case Builtin::Fseek: return index == 0;
    case Builtin::Fgets: return index == 1;
    default: return false;
  }
}

// One argument of a built-in, typed as builtinArgKind says.
HExprId Analyzer::builtinArg(Builtin b, size_t index, NodeId an, Ctx& c) {
  auto name = [&] {
    return "`" + std::string(info(b).spelling) + "`";
  };
  auto which = [&] {
    return "argument " + std::to_string(index + 1) + " of " + name();
  };
  switch (const ArgKind kind = builtinArgKind(b, index)) {
    case ArgKind::Real: return toReal(expr(an, c));
    case ArgKind::Integer: {
      const HExprId e = expr(an, c);
      if (m_.type(e) == Type::Real && takesNoReal(b, index))
        return wrongType(an, "an integer", e, which() + " is an integer");
      return toInt(e);
    }
    case ArgKind::Any: return expr(an, c);
    case ArgKind::Seed: return seedArg(b, an, c);
    case ArgKind::Tolerance: return toleranceArg(b, an, c);
    case ArgKind::Literal:
      if (ast_.kind(an) != NodeKind::StringLit && ast_.kind(an) != NodeKind::Error) {
        c_.diags.report(DiagId::SemaTypeMismatch, span(an))
            .arg("a string literal")
            .arg("an expression")
            .label(which() + " names an analysis: write it in quotes");
        expr(an, c);
        return errorExpr(an);
      }
      [[fallthrough]];
    case ArgKind::String: {
      const HExprId e = expr(an, c);
      return isError(e) || m_.type(e) == Type::String ? e : wrongType(an, "a string", e, which() + " is a string");
    }
    case ArgKind::Param:
    case ArgKind::Port: {  // LRM 9.19
      const bool wantParam = kind == ArgKind::Param;
      const Entity* e = entityOf(an);
      if (e && wantParam && e->kind == Entity::Param)
        return add(HOp::ParamRef, m_.params[e->index].type, e->index, 0, an);
      if (e && !wantParam && e->kind == Entity::Net && m_.nets[e->index].isPort)
        return add(HOp::NetRef, Type::Integer, e->index, 0, an);
      if (ast_.kind(an) != NodeKind::Error)
        c_.diags.report(DiagId::SemaNameArgument, span(an))
            .arg(info(b).spelling)
            .arg(wantParam ? "a parameter" : "a port")
            .label(wantParam ? "not the name of a parameter of this module" : "not the name of a port of this module");
      return errorExpr(an);
    }
    case ArgKind::Output:
    case ArgKind::OutputString: {  // a variable the call assigns (LRM 9.5.3, 9.5.4)
      const HExprId e = expr(an, c);
      if (isError(e)) return e;
      if (m_.op(e) != HOp::VarRef && m_.op(e) != HOp::VarIndex) {
        c_.diags.report(DiagId::SemaAssignTarget, span(an))
            .arg("expression")
            .arg(text(ast_.mainToken(an)))
            .label(name() + " stores a value here: it must be a variable");
        return errorExpr(an);
      }
      if (kind == ArgKind::Output || m_.type(e) == Type::String) return e;
      c_.diags.report(DiagId::SemaTypeMismatch, span(an))
          .arg("a string variable")
          .arg(aType(m_.type(e)) + " variable")
          .label(name() + " stores text here");
      return errorExpr(an);
    }
    case ArgKind::Access:  // LRM 4.5.6 (ddx), 9.17.3 ($limit)
      if (ast_.kind(an) == NodeKind::Call && builtinNamed(ast_.mainToken(an)) == kNone32 &&
          c_.ts.kind(ast_.mainToken(an)) != TK::SystemIdentifier)
        return accessExpr(an, c);
      if (ast_.kind(an) != NodeKind::Error)
        c_.diags.report(DiagId::SemaAccessArgument, span(an))
            .arg(info(b).spelling)
            .arg(static_cast<long long>(index + 1))
            .label("not a branch access")
            .help("write an access function of a net potential or a branch flow: `V(a)`, `I(a,b)`");
      return errorExpr(an);
  }
  return errorExpr(an);
}

// The seed of $random and its kin (LRM 9.13): an integer. One that is not a variable draws from a hidden variable of
// this call, which starts at the given value and advances call after call (9.13.2: a constant seed gives the stream
// the same variable would).
HExprId Analyzer::seedArg(Builtin b, NodeId an, Ctx& c) {
  const HExprId e = literalAsInt(expr(an, c));
  if (isError(e)) return e;
  if (m_.type(e) != Type::Integer)
    return wrongType(an, "an integer", e,
                     "the seed argument of `" + std::string(info(b).spelling) + "` shall be an integer");
  const HOp op = m_.op(e);
  if (!isConstant(e) || op == HOp::VarRef || op == HOp::VarIndex) return e;
  if (c.mode != Ctx::Analog || c.dead) return e;
  const uint32_t seed = hiddenVar(Type::Integer, an, kNone32);
  m_.vars[seed].seedInFunction = c.function != kNone32;
  if (op == HOp::Const || op == HOp::IntImm)
    m_.vars[seed].init = quietConst(e).value();
  else  // of parameters: set when the analysis starts
    seedInits_.push_back({seed, e.v, an});
  return add(HOp::VarRef, Type::Integer, seed, 0, an);
}

// An absolute tolerance: a constant, or a nature whose abstol is meant (LRM 4.5.4).
HExprId Analyzer::toleranceArg(Builtin b, NodeId an, Ctx& c) {
  if (ast_.kind(an) == NodeKind::Ident && !entityOf(an))
    if (const HGlobals::Decl* d = g_.findNature(sym(ast_.mainToken(an)))) {
      const InternId abstol = c_.pool.nature(d->id).abstol;
      return realImm(abstol.valid() ? c_.pool.value(abstol).asReal() : 0.0, an);
    }
  const HExprId e = toReal(expr(an, c));
  if (isError(e) || isConstant(e)) return e;
  c_.diags.report(DiagId::SemaOperatorArgConstant, span(an))
      .arg(info(b).spelling)
      .arg("abstol")
      .label("depends on the solution")
      .help("give a constant, a parameter, or the name of a nature");
  return errorExpr(an);
}

// ---- rules on the arguments of a call ----

DiagSpan Analyzer::spanOf(const BuiltinCall& call, size_t arg) const {
  return span(arg < call.args.size() ? NodeId(call.args[arg]) : call.node);
}

// Argument `arg`, `name` of the call, is not what it must be: reported; false.
bool Analyzer::argError(const BuiltinCall& call, size_t arg, std::string_view name, const std::string& rule) {
  c_.diags.report(DiagId::SemaOperatorArgValue, spanOf(call, arg)).arg(info(call.b).spelling).arg(name).arg(rule);
  return false;
}

// The value of an argument if it is a constant number, as it was written (before a conversion to integer).
std::optional<double> Analyzer::constArg(const BuiltinCall& call, size_t arg) {
  if (!call.has(arg)) return std::nullopt;
  HExprId e(call.ids[arg]);
  if (m_.op(e) == HOp::RealToInt) e = HExprId(m_.a(e));
  const auto v = quietConst(e);
  return v && v->isNumeric() ? std::optional(v->asReal()) : std::nullopt;
}

// EXTEND(builtin): rules on the arguments of system functions, on constant values.
bool Analyzer::systemFunctionArgsOk(const BuiltinCall& call, const Ctx& c) {
  std::optional<std::string_view> literal;  // argument 1
  if (call.has(1) && isStringLiteral(HExprId(call.ids[1]))) literal = literalText(HExprId(call.ids[1]));
  switch (call.b) {
    case Builtin::Fopen:  // LRM 9.5.1
      return !literal || sim::FileTable::isType(*literal) ||
             argError(call, 1, "type", "must be one of table 9-24 (\"r\", \"w\", \"a\", \"r+\", ...)");
    case Builtin::Limit: return limitArgsOk(call, literal);
    case Builtin::Realtime:  // LRM 9.9: a function of the digital context
      if (c.mode != Ctx::Analog) return true;
      c_.diags.report(DiagId::SemaWrongContext, span(call.node))
          .arg("`$realtime`")
          .arg("the analog context")
          .help("read `$abstime`");
      return false;
    case Builtin::SScanf:
    case Builtin::Fscanf: return !literal || scanFormatOk(NodeId(call.args[1]), *literal);
    case Builtin::RdistUniform: {  // LRM 9.13.2
      const auto start = constArg(call, 1), end = constArg(call, 2);
      return !start || !end || *start < *end || argError(call, 1, "start", "shall be smaller than the end value");
    }
    default: return randomArgsOk(call, c);
  }
}

// $limit(access, "pnjlim", vt, vcrit), $limit(access, "fetlim", vto) (LRM 9.17.3); `function` is the literal name.
bool Analyzer::limitArgsOk(const BuiltinCall& call, std::optional<std::string_view> function) {
  if (call.has(1) && m_.type(HExprId(call.ids[1])) != Type::String) {
    wrongType(NodeId(call.args[1]), "a limiting function name (\"pnjlim\", \"fetlim\" or an analog function)",
              HExprId(call.ids[1]));
    return false;
  }
  const size_t want = function == "pnjlim" ? 4 : function == "fetlim" ? 3 : 0;
  if (want == 0) return true;
  if (call.ids.size() < want) {
    c_.diags.report(DiagId::SemaArgCount, span(call.node))
        .arg("$limit(..., \"" + std::string(*function) + "\", ...)")
        .arg(std::to_string(want))
        .arg(static_cast<long long>(call.ids.size()));
    return false;
  }
  // After the function's own arguments: a sign, then the seed (SPICE's initial junction voltage).
  const size_t seed = want + 1;
  return !call.has(seed) || !readsSolution(HExprId(call.ids[seed])) ||
         argError(call, seed, "seed",
                  "cannot depend on the solution: it is the value the branch starts from, before the first iterate "
                  "(LRM 9.17.3)");
}

// The conversions of $sscanf and $fscanf are lower case (LRM 9.5.4).
bool Analyzer::scanFormatOk(NodeId at, std::string_view format) {
  auto isDigit = [](char ch) {
    return ch >= '0' && ch <= '9';
  };
  for (size_t i = format.find('%'); i < format.size(); i = format.find('%', i)) {
    size_t end = i + 1;
    if (end < format.size() && format[end] == '*') ++end;
    while (end < format.size() && isDigit(format[end])) ++end;
    if (end < format.size() && format[end] >= 'A' && format[end] <= 'Z') {
      c_.diags.report(DiagId::SemaFormatSpec, span(at))
          .arg(std::string(format.substr(i, end - i + 1)))
          .arg("a scan conversion is lower case (LRM 9.5.4)");
      return false;
    }
    i = end + 1;  // also behind the second of `%%`
  }
  return true;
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
    std::string_view t = literalText(path);
    if (const Entity* te = scope_.find(c_.strings.intern(t));
        te && te->kind == Entity::Net && aliasedNets_.count(te->index))
      return bad(a1, "naming `" + std::string(t) + "`, a net that is itself aliased");
  }
  aliasedNets_.insert(e->index);
  return callOf(b, Type::Integer, {}, n);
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
  if (c_.device)
    c_.diags.report(DiagId::CoreFixed, span(n))
        .arg("$simprobe")
        .arg("it knows no other instance, and gives the third argument");
  return toReal(expr(NodeId(args[2]), c));
}

// LRM 9.13.2: the constant arguments of a distribution. A count (degrees of freedom,
// Erlang's k) is an integer that 32 bits hold, wherever the call is; a mean or count
// that is not greater than zero is an error where the call surely runs (not in a dead
// operand, a conditional or a loop: there it fails the run when it does).
bool Analyzer::randomArgsOk(const BuiltinCall& call, const Ctx& c) {
  size_t countArg = SIZE_MAX, meanArg = SIZE_MAX;
  const char* count = "degrees of freedom";
  switch (call.b) {
    case Builtin::RdistExponential:
    case Builtin::RdistPoisson:
    case Builtin::DistExponential:
    case Builtin::DistPoisson: meanArg = 1; break;
    case Builtin::RdistChiSquare:
    case Builtin::RdistT:
    case Builtin::DistChiSquare:
    case Builtin::DistT: countArg = 1; break;
    case Builtin::RdistErlang:
    case Builtin::DistErlang:
      countArg = 1;
      count = "k-stage count";
      meanArg = 2;
      break;
    default: return true;
  }
  const bool sure = !c.dead && c.condDepth == 0 && c.provisional == kNone32 && c.loopTok == 0 && c.eventTok == 0;
  if (const auto v = constArg(call, countArg)) {
    if (*v != std::floor(*v) || std::fabs(*v) > 2147483647.0)
      return argError(call, countArg, count, "shall be an integer: a fractional or out-of-range count (LRM 9.13.2)");
    if (sure && *v <= 0.0) return argError(call, countArg, count, "shall be greater than zero (LRM 9.13.2)");
  }
  if (const auto v = constArg(call, meanArg); v && sure && *v <= 0.0)
    return argError(call, meanArg, "mean", "shall be greater than zero (LRM 9.13.2)");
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
  return callOf(Builtin::Limit, Type::Real, {access.v}, n);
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
    return callOf(Builtin::Clog2, Type::Integer, {(narrow ? add(HOp::BitAnd, Type::Integer, e.v, mask.v, n) : e).v}, n);
  }
  const HExprId u = unsignedBits(e);
  if (width > 64) return callOf(Builtin::Clog2, Type::Integer, {u.v}, n);
  // A Long: its low and high halves, one call (Builtin::Clog2 of two integers).
  const HExprId low = fold(add(HOp::Cvt, Type::Integer, u.v, 0, n)),
                high = fold(add(HOp::Cvt, Type::Integer, longOp(HOp::Shr, u, longConst(32, 64, n), n).v, 0, n));
  return callOf(Builtin::Clog2, Type::Integer, {low.v, high.v}, n);
}

// LRM 4.5.4: `idt(x)` without an initial condition is, in DC, "contained within a negative feedback loop that forces
// its argument to zero", its value "generally the DC value": an unknown y of the module's equations, `I(idt$k) <+
// ddt(V(idt$k)) - x` on an internal net (in DC x = 0 with y free; in time dy/dt = x), and the call is V(idt$k). The
// contribution is placed before the statement that holds the call (pendingStmts_).
HExprId Analyzer::idtUnknown(HExprId x, NodeId n) {
  return ownUnknown(sim::kIdtNet, n, [&](HExprId y) {
    const HExprId rate = callOf(Builtin::Ddt, Type::Real, {y.v}, n);
    return add(HOp::Sub, Type::Real, rate.v, x.v, n);
  });
}

// An internal net N of its own for the value of the call `n`, with `I(N) <+ flow(V(N))` before the statement that
// holds the call: V(N).
template <class Flow>
HExprId Analyzer::ownUnknown(std::string_view name, NodeId n, Flow&& flow) {
  HNet net;
  net.name = c_.strings.intern(std::string(name) + std::to_string(ownNets_.size()));
  net.kind = NetKind::Analog;
  net.discipline = ownDiscipline();
  net.node = n;
  const uint32_t y = static_cast<uint32_t>(m_.nets.size());
  m_.nets.push_back(net);
  ownNets_.push_back(y);
  auto potential = [&] {
    return add(HOp::Potential, Type::Real, y, kNone32, n);
  };
  const HExprId result = potential();
  const HExprId target = add(HOp::Flow, Type::Real, y, kNone32, n);
  directPairs_.push_back(BranchUse{y, kNone32, n});
  addTarget(target);
  const HExprId value = flow(potential());
  pendingStmts_.push_back(addStmt(HStmtKind::Contribute, target.v, value.v, 0, n).v);
  return result;
}

// The arm of a conditional (kNone32: there is none) that is taken when the calls of ownNets_[from, to) are not reached:
// their nets rest at 0 there, `I(N) <+ V(N)`. Without an equation the matrix would be singular.
uint32_t Analyzer::armWithoutNets(uint32_t arm, size_t from, size_t to, NodeId n) {
  if (from == to) return arm;
  ScratchVec<uint32_t> ids;
  if (arm != kNone32) ids.push_back(arm);
  for (; from < to; ++from) {
    const HExprId target = add(HOp::Flow, Type::Real, ownNets_[from], kNone32, n);
    const HExprId value = add(HOp::Potential, Type::Real, ownNets_[from], kNone32, n);
    ids.push_back(addStmt(HStmtKind::Contribute, target.v, value.v, 0, n).v);
  }
  return blockOf(ids, n).v;
}

// `cond ? a : b` where an arm has nets of its own; the marks: before a, before b. What the arms have put before the
// statement goes under the condition, which is worked out there. Returns the condition for the expression.
HExprId Analyzer::netsOfArms(HExprId cond, OwnMark first, OwnMark second, NodeId n) {
  const size_t nets = ownNets_.size();
  if (nets == first.nets) return cond;
  const auto begin = pendingStmts_.begin() + static_cast<std::ptrdiff_t>(first.stmts),
             middle = pendingStmts_.begin() + static_cast<std::ptrdiff_t>(second.stmts);
  const uint32_t thenS = blockOf(std::span(begin, middle), n).v,
                 elseS = blockOf(std::span(middle, pendingStmts_.end()), n).v;
  pendingStmts_.resize(first.stmts);
  const uint32_t taken = hiddenVar(Type::Integer, n, kNone32);
  auto flag = [&] {
    return add(HOp::VarRef, Type::Integer, taken, 0, n);
  };
  pendingStmts_.push_back(addStmt(HStmtKind::Assign, taken, cond.v, 0, n).v);
  pendingStmts_.push_back(addStmt(HStmtKind::If, flag().v, armWithoutNets(thenS, second.nets, nets, n),
                                  armWithoutNets(elseS, first.nets, second.nets, n), n)
                              .v);
  return flag();
}

// The arm a constant condition does not take: `dead`; `never` if no parameter, which a card may set, decides it.
void Analyzer::neverTaken(HExprId cond, Ctx& thenC, Ctx& elseC) {
  const auto k = quietConst(cond);
  if (!k || !k->isNumeric()) return;
  Ctx& arm = k->asReal() != 0.0 ? elseC : thenC;
  arm.dead = true;
  if (!usesParam(cond)) arm.never = true;
}

// The discipline of the nets of ownUnknown: `electrical`, else the first with a potential and a flow; invalid: none.
InternId Analyzer::ownDiscipline() const {
  if (const HGlobals::Decl* d = g_.findDiscipline(c_.strings.intern("electrical"));
      d && c_.pool.discipline(d->id).continuous)
    return d->id;
  for (const HGlobals::Decl& d : g_.disciplines)
    if (const auto dk = c_.pool.discipline(d.id); dk.continuous && dk.potential.valid() && dk.flow.valid()) return d.id;
  return {};
}

// A filter with an infinite gain in DC is what idt is there: a loop around it makes its input 0, and its value is an
// unknown y of the equations: `I(N) <+ V(N) - filter(x, ..., V(N))` (runtime/vams_sim.h, vams_op_laplace_nd).
HExprId Analyzer::filterUnknown(const BuiltinCall& call) {
  return ownUnknown(isZiFilter(call.b) ? sim::kZiNet : sim::kLaplaceNet, call.node, [&](HExprId y) {
    const HExprId value = filterCall(call, y);
    return add(HOp::Sub, Type::Real, y.v, value.v, call.node);
  });
}

// The built-ins whose calls are more than typed arguments; none: `n` is an ordinary call.
std::optional<HExprId> Analyzer::specialCall(NodeId n, Builtin b, Ctx& c) {
  std::span<const uint32_t> args = ast_.list(n);
  switch (b) {
    case Builtin::NoiseTable:
    case Builtin::NoiseTableLog: return noiseTableCall(n, b, c);
    case Builtin::Simprobe: return simprobeCall(n, c);
    case Builtin::TableModel: return tableModelCall(n, c);
    case Builtin::AnalogNodeAlias:
    case Builtin::AnalogPortAlias: return aliasCall(n, b, c);
    case Builtin::Clog2:
      if (args.size() == 1 && c.mode != Ctx::Digital) return clog2Call(n, c);
      break;
    case Builtin::Limit:
      if (const Entity* e = args.size() >= 2 ? entityOf(unwrap(NodeId(args[1]))) : nullptr;
          e && e->kind == Entity::Function)
        return limitUserFunction(n, e->index, c);
      break;
    case Builtin::Xposition:
    case Builtin::Yposition:
    case Builtin::Angle:
    case Builtin::Hflip:
    case Builtin::Vflip:  // set by a card through an alias
      if (const uint32_t p = geometryParam(info(b).spelling); p != kNone32 && args.empty())
        return add(HOp::ParamRef, Type::Real, p, 0, n);
      if (c_.device)
        c_.diags.report(DiagId::CoreFixed, span(n))
            .arg(info(b).spelling)
            .arg("it is that of a top-level instance; an `aliasparam` lets a card say another");
      break;
    case Builtin::Simparam:
      // `parameter real minr = $simparam("minr", 1.0e-3)`: a name this simulator does not publish yields its default,
      // a constant (LRM 9.15); a published number is a parameter that the simulator gives (declareSimParams).
      if (const PublishedSimParam* s = c.mode == Ctx::Constant ? simulatorNumber(n) : nullptr)
        if (const uint32_t p = geometryParam(std::string(kSimParamPrefix) + std::string(s->name)); p != kNone32)
          return add(HOp::ParamRef, Type::Real, p, 0, n);
      if (c.mode == Ctx::Constant && args.size() == 2 && ast_.kind(unwrap(NodeId(args[0]))) == NodeKind::StringLit) {
        const std::string_view quoted = text(ast_.mainToken(unwrap(NodeId(args[0]))));
        if (quoted.size() < 2 || !isPublishedSimParam(quoted.substr(1, quoted.size() - 2))) {
          if (c_.device)
            c_.diags.report(DiagId::CoreFixed, span(n))
                .arg("$simparam(" + std::string(quoted) + ")")
                .arg("in the default of a parameter it is the value beside the name");
          return toReal(expr(unwrap(NodeId(args[1])), c));
        }
      }
      break;
    default: break;
  }
  return std::nullopt;
}

HExprId Analyzer::builtinCall(NodeId n, Builtin b, Ctx& c) {
  if (const auto special = specialCall(n, b, c)) return *special;
  const BuiltinInfo& bi = info(b);
  std::span<const uint32_t> args = ast_.list(n);
  if (bi.cls == BuiltinClass::Event && !c.inEvent) {  // LRM 5.10
    c_.diags.report(DiagId::SemaEventContext, DiagSpan::token(ast_.mainToken(n)))
        .arg(bi.spelling)
        .label("not inside the event expression of an `@(...)`")
        .help("write `@(" + std::string(bi.spelling) + "(...)) statement;`");
    Ctx quiet = c;
    quiet.inEvent = true;
    for (uint32_t a : args) expr(NodeId(a), quiet);
    return errorExpr(n);
  }
  BuiltinCall call{n, b, args};
  const bool ok = callArguments(call, c);
  if (args.size() < bi.minArgs || args.size() > bi.maxArgs) {
    wrongCount(n, bi.spelling, bi.minArgs, bi.maxArgs, args.size());
    return errorExpr(n);
  }
  if (ok && !argumentsOk(call, c)) return errorExpr(n);
  if (!builtinAllowed(call, c) || !ok) return errorExpr(n);
  if (b == Builtin::Transition) applyDefaultTransition(call.ids, ast_.mainToken(n), n);
  if (b == Builtin::Prev) m_.previous.push_back(c_.strings.intern("$prev" + std::to_string(m_.previous.size())));
  if (c.mode == Ctx::Analog && c.function == kNone32 && c.initialTok == 0 && !c.never && ownDiscipline().valid()) {
    if (b == Builtin::Idt && args.size() == 1) return idtUnknown(HExprId(call.ids[0]), n);
    if (isFilter(b) && poleAtDc(call)) return filterUnknown(call);
  }
  return builtinResult(call);
}

// Reads the arguments into `call`; false if one is wrong.
bool Analyzer::callArguments(BuiltinCall& call, const Ctx& c) {
  const BuiltinClass cls = info(call.b).cls;
  const bool nullable = cls == BuiltinClass::AnalogOp || cls == BuiltinClass::Event;  // `cross(x, , , , en)`
  Ctx inner = c;
  inner.inEvent = false;  // the arguments of an event function are ordinary expressions
  bool ok = true;
  for (size_t i = 0; i < call.args.size(); ++i) {
    const NodeId arg(call.args[i]);
    const bool isVector = isFilter(call.b) && (i == 1 || i == 2);
    const bool null = nullable && ast_.kind(isVector ? unwrap(arg) : arg) == NodeKind::EmptyArg;
    HExprId e;
    if (isVector && !null) {
      ok = filterVector(call, i, inner) && ok;
    } else if (!null) {
      e = builtinArg(call.b, i, arg, inner);
      ok = ok && !isError(e);
    }
    call.ids.push_back(e.v);
  }
  return ok;
}

bool Analyzer::argumentsOk(const BuiltinCall& call, const Ctx& c) {
  const BuiltinInfo& bi = info(call.b);
  if (!isPureMath(call.b) && !systemFunctionArgsOk(call, c)) return false;
  if ((bi.cls == BuiltinClass::AnalogOp || bi.cls == BuiltinClass::Event) && !operatorArgsOk(call)) return false;
  if (isFilter(call.b) && !filterArgsOk(call)) return false;
  if (isPureMath(call.b) && !c.dead && c.mode == Ctx::Analog && !mathDomainOk(call.b, call.ids, call.node))
    return false;
  // LRM 9.13: the type string of $arandom and $rdist_* ("global", "instance") belongs to a paramset.
  const size_t typeArg = randomTypeArg(call.b);
  if (typeArg >= call.args.size()) return true;
  c_.diags.report(DiagId::SemaWrongContext, spanOf(call, typeArg))
      .arg("the type string of `" + std::string(bi.spelling) + "`")
      .arg("a module: it is only allowed within a paramset")
      .label("\"global\" or \"instance\" selects the random sequence of a paramset");
  return false;
}

// EXTEND(builtin): where a new class of built-in may stand. Reports a call that may not be where it is.
bool Analyzer::builtinAllowed(const BuiltinCall& call, const Ctx& c) {
  const Builtin b = call.b;
  const BuiltinInfo& bi = info(b);
  const uint32_t tok = ast_.mainToken(call.node);
  if (b == Builtin::Limexp && c.mode == Ctx::Constant) {  // LRM 4.3.1: limexp keeps state for the solver
    c_.diags.report(DiagId::ConstNotConstant, span(call.node))
        .arg("`limexp`")
        .label("limexp limits the step of the solver; it is not a constant function")
        .help("write `exp(...)` in a constant expression");
    return false;
  }
  if (isPureMath(b)) return true;
  const bool isOperator = bi.cls == BuiltinClass::AnalogOp;
  const bool ofAnalysis = isOperator || bi.cls == BuiltinClass::Event || bi.cls == BuiltinClass::Noise;
  auto what = [&] {
    return (isOperator                      ? "analog operator `"
            : bi.cls == BuiltinClass::Event ? "event function `"
            : bi.cls == BuiltinClass::Noise ? "small-signal function `"
                                            : "system function `") +
           std::string(bi.spelling) + "`";
  };
  if (c.mode == Ctx::Constant) {
    c_.diags.report(DiagId::ConstNotConstant, span(call.node))
        .arg(what())
        .label("its value is only known during simulation");
    return false;
  }
  if (c.mode == Ctx::Digital) {
    c_.diags.report(DiagId::SemaWrongContext, span(call.node))
        .arg(what())
        .arg("a digital process")
        .label("only meaningful in an `analog` block");
    return false;
  }
  if (ofAnalysis && c.initialTok != 0 && inAnalogInitial(c, DiagSpan::token(tok), what())) return false;
  if (ofAnalysis && c.function != kNone32) {  // LRM 4.7.1, 4.5.15
    c_.diags.report(DiagId::SemaFunctionScope, DiagSpan::token(tok))
        .arg(isOperator ? "analog operator" : "the function")
        .arg(bi.spelling)
        .label("not allowed in the body of an analog function");
    return false;
  }
  if (b == Builtin::Absdelta && text(tok) != "absdelta$a2d") {  // LRM 5.10.3.4: digital initial and always blocks only
    c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(tok))
        .arg("event function `absdelta`")
        .arg("an analog block")
        .label("absdelta samples an analog signal for digital code");
    return false;
  }
  const bool keepsState = isOperator && b != Builtin::Limit && b != Builtin::Ddx;
  return !keepsState || evaluatedAlways(call, c);
}

// An operator that keeps state is evaluated at every time step (LRM 4.5.15): not under an event, nor under a condition
// that can change.
bool Analyzer::evaluatedAlways(const BuiltinCall& call, const Ctx& c) {
  const uint32_t tok = ast_.mainToken(call.node);
  if (c.eventTok != 0) {
    c_.diags.report(DiagId::SemaStatementContext, DiagSpan::token(tok))
        .arg("analog operator `" + std::string(info(call.b).spelling) + "`")
        .arg("an event-controlled statement")
        .secondary(DiagSpan::token(c.eventTok), "the event control")
        .note("an analog operator keeps state from one time step to the next and must be evaluated at every one")
        .help("evaluate it unconditionally into a variable before the event control");
    return false;
  }
  if (c.condDepth > 0) {
    c_.diags.report(DiagId::SemaAnalogOpInConditional, DiagSpan::token(tok))
        .arg(info(call.b).spelling)
        .label("this operator keeps state between time steps")
        .secondary(DiagSpan::token(c.condTok), "so it must not depend on this condition")
        .note("an analog operator has to be evaluated on every time step, or its internal state is not updated")
        .help("evaluate it unconditionally into a variable, then use the variable inside the `if`");
    return false;
  }
  if (c.provisional != kNone32)  // decided at the end of the module
    provisionalOps_.push_back(ProvisionalOp{tok, call.b, c.provisional});
  return true;
}

HExprId Analyzer::builtinResult(BuiltinCall& call) {
  const Builtin b = call.b;
  if (isFilter(b)) return filterCall(call, HExprId());
  Type type = builtinReturnsInteger(b) ? Type::Integer : b == Builtin::SimparamStr ? Type::String : Type::Real;
  // abs, min and max of integers are integers (LRM 4.3.1, table 4-14): without the conversion.
  if ((b == Builtin::Abs || b == Builtin::Min || b == Builtin::Max) &&
      std::ranges::all_of(call.ids, [&](uint32_t id) { return m_.op(HExprId(id)) == HOp::IntToReal; })) {
    for (uint32_t& id : call.ids) id = m_.a(HExprId(id));
    type = Type::Integer;
  }
  return callOf(b, type, call.ids, call.node);
}

}  // namespace vams::sema
