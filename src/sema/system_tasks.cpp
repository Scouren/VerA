// System tasks (LRM 9.4 to 9.7, 9.17), in analog blocks and digital processes alike: which exist where, their
// arguments, format strings.
#include "analyzer.h"

#include <algorithm>
#include <cmath>
#include "vams/sim/format.h"

namespace vams::sema {

// ---- system tasks (language-neutral: analog blocks and digital processes alike) --------
HStmtId Analyzer::taskEnable(NodeId n, Ctx& c) {
  const NodeId call = ast_.lhsNode(n);
  if (ast_.kind(call) != NodeKind::Call) return errorStmt(n);
  const uint32_t tok = ast_.mainToken(call);
  const std::string_view name = text(tok);
  const bool system = c_.ts.kind(tok) == TK::SystemIdentifier;
  const uint32_t task = system ? findSysTask(name) : kNone32;
  const uint32_t function = task == kNone32 ? findBuiltin(name) : kNone32;
  if (function != kNone32 && kBuiltins[function].cls == BuiltinClass::Impure &&
      (kBuiltins[function].langs & langBit(c_.language))) {
    const Builtin b = static_cast<Builtin>(function);
    if (b == Builtin::SFormat || b == Builtin::SWrite) return stringTask(n, b, c);
    const HExprId value = builtinCall(call, b, c);  // a function called for its effect: the result is dropped
    if (isError(value)) return errorStmt(n);
    return addStmt(HStmtKind::Assign, hiddenVar(m_.type(value), n, c.function), value.v, 0, n);
  }
  if (system && c.mode == Ctx::Analog) {
    if (const auto u = vpi::findAnalogSystf(name)) {  // VPI hook: Verilog-AMS 12.32
      ScratchVec<uint32_t> outs;
      const HExprId value = userSystf(call, *u, c, true, &outs);
      if (isError(value)) return errorStmt(n);
      const uint32_t unused = hiddenVar(Type::Real, n, c.function);
      outs.insert(outs.begin(), addStmt(HStmtKind::Assign, unused, value.v, 0, n).v);
      return blockOf(outs, n);
    }
    if (task == kNone32 && !standardSystfName(name))  // nothing runs
      return isError(unregisteredSystf(call, c, true)) ? errorStmt(n) : blockOf({}, n);
  }
  if (task != kNone32) return systemTask(n, static_cast<SysTask>(task), c);
  if (!system && c.mode == Ctx::Analog) {
    c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(tok))
        .arg("an enable of the user task `" + std::string(name) + "`")
        .arg("an analog block")
        .label("an analog statement enables only system tasks (LRM A.6.4, A.6.9)");
  } else {
    auto d = c_.diags.report(DiagId::SemaUnknownSysTask, DiagSpan::token(tok));
    d.arg(name).label("not a system task this compiler knows");
    std::vector<std::string_view> names;
    for (const SysTaskInfo& ti : kSysTasks) names.push_back(ti.spelling);
    if (const std::string guess = closest(name, names); !guess.empty()) d.help("did you mean `" + guess + "`?");
  }
  for (uint32_t a : ast_.list(call)) expr(NodeId(a), c);
  return errorStmt(n);
}

// The arguments of a task; an invalid expression: a null argument (`,,`). False if one is wrong.
bool Analyzer::displayArgs(std::span<const uint32_t> args, ScratchVec<uint32_t>& ids, Ctx& c) {
  bool ok = true;
  for (uint32_t a : args) {
    const NodeId an = unwrap(NodeId(a));
    const HExprId e = ast_.kind(an) == NodeKind::EmptyArg ? HExprId() : displayed(expr(an, c));
    ok = ok && !(e.valid() && isError(e));
    ids.push_back(e.v);
  }
  return ok;
}

// $sformat(target, format, args...), $swrite(target, args...): the text a display task would print is assigned to the
// string variable `target` (LRM 9.5.3).
HStmtId Analyzer::stringTask(NodeId n, Builtin b, Ctx& c) {
  const NodeId call = ast_.lhsNode(n);
  const std::string name(text(ast_.mainToken(call)));
  std::span<const uint32_t> args = ast_.list(call);
  if (args.empty()) {
    c_.diags.report(DiagId::SemaArgCount, span(call))
        .arg(name)
        .arg("at least 1")
        .arg(0LL)
        .label("the string variable to write is missing");
    return errorStmt(n);
  }
  const NodeId targetNode = unwrap(NodeId(args[0]));
  const HExprId target = expr(targetNode, c);
  bool ok = !isError(target);
  if (ok && m_.op(target) != HOp::VarRef) {
    c_.diags.report(DiagId::SemaAssignTarget, span(targetNode))
        .arg("expression")
        .arg(text(ast_.mainToken(targetNode)))
        .label("`" + name + "` writes into a string variable");
    ok = false;
  } else if (ok && m_.type(target) != Type::String) {
    c_.diags.report(DiagId::SemaTypeMismatch, span(targetNode))
        .arg("a string variable")
        .arg(aType(m_.type(target)) + " variable")
        .label("`" + name + "` writes text here");
    ok = false;
  }
  ScratchVec<uint32_t> ids;
  ok = displayArgs(args.subspan(1), ids, c) && ok;
  if (!ok) return errorStmt(n);
  const bool format = b == Builtin::SFormat;
  if (format && (ids.empty() || !HExprId(ids[0]).valid() || m_.type(HExprId(ids[0])) != Type::String)) {
    c_.diags.report(DiagId::SemaTypeMismatch, span(call))
        .arg("a format string")
        .arg("something else")
        .label("the second argument of `$sformat` is its format string");
    return errorStmt(n);
  }
  if (!checkDisplayArgs(ids, format)) return errorStmt(n);
  return addStmt(HStmtKind::Assign, m_.a(target), callOf(b, Type::String, ids, n).v, 0, n);
}

HStmtId Analyzer::systemTask(NodeId n, SysTask task, Ctx& c) {
  const NodeId call = ast_.lhsNode(n);
  const uint32_t tok = ast_.mainToken(call);
  const std::string_view name = text(tok);
  std::span<const uint32_t> args = ast_.list(call);
  const SysTaskInfo& ti = info(task);
  if (task == SysTask::Stop && c.initialTok != 0 && inAnalogInitial(c, DiagSpan::token(tok), "`$stop`"))  // LRM 9.7.2
    return errorStmt(n);
  // LRM 9.2: the tables say which tasks exist in the analog and in the digital context.
  const bool analog = c.mode == Ctx::Analog;
  if (ti.context == (analog ? SysTaskContext::Digital : SysTaskContext::Analog)) {
    auto d = c_.diags.report(DiagId::SemaSysTaskContext, DiagSpan::token(tok));
    d.arg(name)
        .arg(analog ? "the analog context" : "the digital context")
        .label(analog ? "this task exists only in digital processes" : "this task exists only in analog blocks");
    if (ti.kind == SysTaskKind::Display && ti.radix != 'd')
      d.help(std::string("print the value with a `%") + ti.radix + "` conversion of `" +
             std::string(name.substr(0, name.size() - 1)) + "` instead");
    for (uint32_t a : args) expr(NodeId(a), c);
    return errorStmt(n);
  }
  ScratchVec<uint32_t> ids;
  const bool ok = displayArgs(args, ids, c);
  if (args.size() < ti.minArgs || args.size() > ti.maxArgs) {
    wrongCount(call, name, ti.minArgs, ti.maxArgs, args.size());
    return errorStmt(n);
  }
  if (!ok || !taskArgsOk(task, ids, args)) return errorStmt(n);
  const uint32_t list = listOf(ids);
  if ((task == SysTask::Monitor || task == SysTask::Fmonitor) && analog && c.function == kNone32) {
    // LRM 9.4.1: the statement arms the monitor; its check runs at the end of every
    // evaluation from then on (appendMonitorChecks).
    const uint32_t flag = hiddenVar(Type::Integer, n, kNone32);
    monitors_.push_back(Monitor{task, list, flag, n});
    return addStmt(HStmtKind::Assign, flag, intImm(1, n).v, 0, n);
  }
  return addStmt(HStmtKind::SysTask, static_cast<uint32_t>(task), list, c.initialTok != 0 ? 1 : 0, n);
}

// EXTEND(systask): checks of a new system task's arguments go here.
bool Analyzer::taskArgsOk(SysTask task, const ScratchVec<uint32_t>& ids, std::span<const uint32_t> args) {
  const SysTaskKind kind = info(task).kind;
  const HExprId first = ids.empty() ? HExprId() : HExprId(ids[0]);
  const bool print = kind == SysTaskKind::Display || kind == SysTaskKind::Severity || kind == SysTaskKind::FileDisplay;
  const bool descriptor = kind == SysTaskKind::FileDisplay || (kind == SysTaskKind::FileControl && !ids.empty());
  // $fatal's first argument is its finish number and a file task's its descriptor: not something printed.
  const bool finish = task == SysTask::Fatal && first.valid() && m_.type(first) != Type::String;
  const size_t numbers = !print ? ids.size() : descriptor || finish ? 1 : 0;
  for (size_t k = 0; k < numbers; ++k)
    if (!HExprId(ids[k]).valid() || !numeric(HExprId(ids[k]))) return false;
  if (descriptor && m_.type(first) == Type::Real) {  // LRM 9.5.2
    wrongType(NodeId(args[0]), "an integer file descriptor", first, "a real is not a descriptor");
    return false;
  }
  if (print && !checkDisplayArgs(std::span<const uint32_t>(ids).subspan(numbers), false)) return false;
  return !first.valid() || controlValueOk(task, first, NodeId(args[0]));
}

// The number that is the first argument of $fatal (LRM 9.7.3), $discontinuity (9.17.1) or $bound_step (9.17.2).
bool Analyzer::controlValueOk(SysTask task, HExprId e, NodeId at) {
  auto bad = [&](const char* arg, const char* rule) {
    c_.diags.report(DiagId::SemaOperatorArgValue, span(at)).arg(info(task).spelling).arg(arg).arg(rule);
    return false;
  };
  if (task != SysTask::Fatal && task != SysTask::Discontinuity && task != SysTask::BoundStep) return true;
  const auto known = quietConst(e);
  if (task == SysTask::Discontinuity && (!isConstant(e) || !known)) {
    c_.diags.report(DiagId::SemaOperatorArgConstant, span(at)).arg(info(task).spelling).arg("degree");
    return false;
  }
  if (!known || !known->isNumeric()) return true;
  const double v = known->asReal();
  if (task == SysTask::Fatal)  // Syntax 9-7: finish_number ::= 0 | 1 | 2
    return v == 0.0 || v == 1.0 || v == 2.0 || bad("finish_number", "must be 0, 1 or 2");
  if (task == SysTask::BoundStep) return v >= 0.0 || bad("max_step", "must be non-negative");
  // -1: a discontinuity of the step.
  return (v >= -1.0 && v == std::trunc(v) && v <= 2147483647.0) || bad("degree", "must be an integer from -1 up");
}

// The hidden seed variables of calls whose seed is a parameter expression: assigned in an `analog initial` of their
// own, before every analog block.
void Analyzer::insertSeedInits() {
  if (seedInits_.empty()) return;
  NodeId n = seedInits_[0].node;
  ScratchVec<uint32_t> ids;
  for (const SeedInit& si : seedInits_) ids.push_back(addStmt(HStmtKind::Assign, si.var, si.value, 0, si.node).v);
  HExprId first = callOf(Builtin::AnalogInitial, Type::Integer, {}, n);
  HProcess p;
  p.kind = ProcessKind::Analog;
  p.node = n;
  for (const HProcess& q : m_.processes)  // a process names its block
    if (q.kind == ProcessKind::Analog) {
      p.node = q.node;
      break;
    }
  p.body = addStmt(HStmtKind::If, first.v, blockOf(ids, n).v, kNone32, n);
  m_.processes.insert(m_.processes.begin(), std::move(p));
  seedInits_.clear();
}

void Analyzer::appendMonitorChecks() {
  if (monitors_.empty()) return;
  for (size_t k = m_.processes.size(); k-- > 0;) {
    HProcess& p = m_.processes[k];
    if (p.kind != ProcessKind::Analog || c_.ts.kind(ast_.mainToken(p.node) + 1) == TK::KwInitial) continue;
    ScratchVec<uint32_t> ids{p.body.v};
    for (const Monitor& mo : monitors_) {
      HExprId armed = add(HOp::VarRef, Type::Integer, mo.flag, 0, mo.node);
      HStmtId emit = addStmt(HStmtKind::SysTask, static_cast<uint32_t>(mo.task), mo.args, 2, mo.node);
      ids.push_back(addStmt(HStmtKind::If, armed.v, emit.v, kNone32, mo.node).v);
    }
    p.body = blockOf(ids, p.node);
    break;
  }
  monitors_.clear();
}

// An argument of a display task: an unsigned number of 32 bits as the Long that holds it.
HExprId Analyzer::displayed(HExprId e) {
  if (isError(e) || m_.type(e) != Type::Integer || shapeOf(e) != 32) return e;
  return notNegative(e) ? e : norm(heldBits(e), 32);
}

// The argument list of a display task (LRM 9.4.1, 9.4.3): every string literal that no
// conversion consumed is a format string for the arguments after it. With
// `onlyFirstIsFormat` ($sformat, LRM 9.5.3) args[0] is the one format string.
// Checked here: every conversion has an argument, of a type it can display, and the
// specification itself is well formed. Returns false if something was reported.
bool Analyzer::checkDisplayArgs(std::span<const uint32_t> args, bool onlyFirstIsFormat) {
  bool ok = true;
  for (size_t i = 0; i < args.size();) {
    HExprId a(args[i]);
    bool format = a.valid() && isStringLiteral(a) && (!onlyFirstIsFormat || i == 0);
    ++i;
    if (!format) continue;
    std::string_view fmt = literalText(a);
    DiagSpan where = span(m_.nodeOf(a));
    for (const FormatSpec& spec : parseFormat(fmt)) {
      std::string written(fmt.substr(spec.begin, spec.end - spec.begin));
      if (spec.conversion == '%' && written != "%%") {  // LRM 9.4.2, 1364 17.1.1.1
        c_.diags.report(DiagId::SemaFormatSpec, where)
            .arg(written)
            .arg("`%%` prints one `%` and takes no flag, width or precision")
            .label("in this format string");
        ok = false;
        continue;
      }
      if (spec.width > kMaxFieldWidth || spec.precision > kMaxFieldWidth) {
        c_.diags.report(DiagId::SemaFormatSpec, where)
            .arg(written)
            .arg("a field is at most " + std::to_string(kMaxFieldWidth) + " characters wide")
            .label("in this format string");
        ok = false;
      }
      if (!spec.consumes()) continue;
      if (i >= args.size()) {  // LRM 9.4.3: "a corresponding expression argument shall be supplied after the string"
        c_.diags.report(DiagId::SemaFormatMissingArg, where)
            .arg(written)
            .label("this format string has more conversions than arguments after it")
            .note("every conversion except `%m`, `%l` and `%%` displays one argument");
        return false;
      }
      HExprId operand(args[i++]);
      if (!operand.valid() || isError(operand)) continue;
      Type t = m_.type(operand);
      const char* need = nullptr;
      if (spec.isReal() && t == Type::String)
        need = "a number";
      else if (spec.conversion == 'c' && t == Type::String)
        need = "an integer character code";
      else if (spec.conversion == 's' && t == Type::Real)
        need = "a string";

      if (need) {  // LRM 9.4.3
        c_.diags.report(DiagId::SemaFormatType, span(m_.nodeOf(operand)))
            .arg(written)
            .arg(need)
            .arg(aType(t))
            .label("this argument")
            .secondary(where, "is displayed by `" + written + "` of this format string");
        ok = false;
      }
    }
  }
  return ok;
}

}  // namespace vams::sema
