// System tasks (LRM 9.4 to 9.7, 9.17), in analog blocks and digital processes alike: which exist where, their
// arguments, format strings.
#include "analyzer.h"

#include <algorithm>
#include <cmath>
#include "vams/sim/format.h"

namespace vams::sema {

// ---- system tasks (language-neutral: analog blocks and digital processes alike) --------
// EXTEND(systask): checks of a new system task's arguments go here.
HStmtId Analyzer::taskEnable(NodeId n, Ctx& c) {
  NodeId call = ast_.lhsNode(n);
  auto err = [&] {
    return addStmt(HStmtKind::Error, 0, 0, 0, n);
  };
  if (ast_.kind(call) != NodeKind::Call) return err();
  uint32_t tok = ast_.mainToken(call);
  std::string_view name = text(tok);
  std::span<const uint32_t> argNodes = ast_.list(call);
  uint32_t found = c_.ts.kind(tok) == TK::SystemIdentifier ? findSysTask(name) : kNone32;
  if (uint32_t fn = found == kNone32 ? findBuiltin(name) : kNone32;
      fn != kNone32 && kBuiltins[fn].cls == BuiltinClass::Impure && (kBuiltins[fn].langs & langBit(c_.language))) {
    Builtin b = static_cast<Builtin>(fn);
    if (b != Builtin::SFormat && b != Builtin::SWrite) {  // a function called for its effect: the result is dropped
      HExprId value = builtinCall(call, b, c);
      if (isError(value)) return err();
      return addStmt(HStmtKind::Assign, hiddenVar(m_.type(value), n, c.function), value.v, 0, n);
    }
    // $sformat(target, format, args...) / $swrite(target, args...): the text a display
    // task would print is assigned to the string variable `target` (LRM 9.5.3).
    if (argNodes.empty()) {
      c_.diags.report(DiagId::SemaArgCount, span(call))
          .arg(name)
          .arg("at least 1")
          .arg(0LL)
          .label("the string variable to write is missing");
      return err();
    }
    NodeId targetNode = unwrap(NodeId(argNodes[0]));
    HExprId target = expr(targetNode, c);
    if (!isError(target) && m_.op(target) != HOp::VarRef) {
      c_.diags.report(DiagId::SemaAssignTarget, span(targetNode))
          .arg("expression")
          .arg(text(ast_.mainToken(targetNode)))
          .label(std::string("`") + std::string(name) + "` writes into a string variable");
      target = errorExpr(targetNode);
    } else if (!isError(target) && m_.type(target) != Type::String) {
      c_.diags.report(DiagId::SemaTypeMismatch, span(targetNode))
          .arg("a string variable")
          .arg(aType(m_.type(target)) + " variable")
          .label(std::string("`") + std::string(name) + "` writes text here");
      target = errorExpr(targetNode);
    }
    ScratchVec<uint32_t> ids;
    bool bad = isError(target);
    for (size_t i = 1; i < argNodes.size(); ++i) {
      NodeId an = unwrap(NodeId(argNodes[i]));
      HExprId e = ast_.kind(an) == NodeKind::EmptyArg ? HExprId() : displayed(expr(an, c));
      bad = bad || (e.valid() && isError(e));
      ids.push_back(e.v);
    }
    if (b == Builtin::SFormat &&
        (ids.empty() || !HExprId(ids[0]).valid() || (!bad && m_.type(HExprId(ids[0])) != Type::String))) {
      if (!bad)
        c_.diags.report(DiagId::SemaTypeMismatch, span(call))
            .arg("a format string")
            .arg("something else")
            .label("the second argument of `$sformat` is its format string");
      bad = true;
    }
    if (bad || !checkDisplayArgs(ids, b == Builtin::SFormat)) return err();
    uint32_t x = static_cast<uint32_t>(m_.extra.size());
    m_.extra.push_back(static_cast<uint32_t>(ids.size()));
    m_.extra.insert(m_.extra.end(), ids.begin(), ids.end());
    HExprId text = add(HOp::Call, Type::String, fn, x, n);
    return addStmt(HStmtKind::Assign, m_.a(target), text.v, 0, n);
  }
  if (c_.ts.kind(tok) == TK::SystemIdentifier && c.mode == Ctx::Analog)  // VPI hook: Verilog-AMS 12.32
    if (auto u = vpi::findAnalogSystf(name)) {
      ScratchVec<uint32_t> outs;
      HExprId value = userSystf(call, *u, c, true, &outs);
      if (isError(value)) return err();
      ScratchVec<uint32_t> ids{addStmt(HStmtKind::Assign, hiddenVar(Type::Real, n, c.function), value.v, 0, n).v};
      ids.insert(ids.end(), outs.begin(), outs.end());
      uint32_t x = static_cast<uint32_t>(m_.extra.size());
      m_.extra.push_back(static_cast<uint32_t>(ids.size()));
      m_.extra.insert(m_.extra.end(), ids.begin(), ids.end());
      return addStmt(HStmtKind::Block, x, 0, 0, n);
    }
  if (found == kNone32 && c_.ts.kind(tok) == TK::SystemIdentifier && c.mode == Ctx::Analog &&
      !standardSystfName(name)) {
    if (isError(unregisteredSystf(call, c, true))) return err();
    uint32_t x = static_cast<uint32_t>(m_.extra.size());
    m_.extra.push_back(0);
    return addStmt(HStmtKind::Block, x, 0, 0, n);  // nothing runs
  }
  if (found == kNone32 && c_.ts.kind(tok) == TK::Identifier &&
      c.mode == Ctx::Analog) {  // A.6.4: analog statements enable system tasks only
    c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(tok))
        .arg("an enable of the user task `" + std::string(name) + "`")
        .arg("an analog block")
        .label("an analog statement enables only system tasks (LRM A.6.4, A.6.9)");
    for (uint32_t a : argNodes) expr(NodeId(a), c);
    return err();
  }
  if (found == kNone32) {
    auto d = c_.diags.report(DiagId::SemaUnknownSysTask, DiagSpan::token(tok));
    d.arg(name).label("not a system task this compiler knows");
    std::vector<std::string_view> names;
    for (const SysTaskInfo& ti : kSysTasks) names.push_back(ti.spelling);
    std::string guess = closest(name, names);
    if (!guess.empty()) d.help("did you mean `" + guess + "`?");
    for (uint32_t a : argNodes) expr(NodeId(a), c);  // still check the arguments
    return err();
  }
  if (static_cast<SysTask>(found) == SysTask::Stop && c.initialTok != 0 &&
      inAnalogInitial(c, DiagSpan::token(tok), "`$stop`"))
    return err();  // LRM 9.7.2
  SysTask task = static_cast<SysTask>(found);
  const SysTaskInfo& ti = info(task);
  // LRM 9.2: the tables say which tasks exist in the analog and in the digital context.
  bool analogContext = c.mode == Ctx::Analog;
  if ((ti.context == SysTaskContext::Digital && analogContext) ||
      (ti.context == SysTaskContext::Analog && !analogContext)) {
    auto d = c_.diags.report(DiagId::SemaSysTaskContext, DiagSpan::token(tok));
    d.arg(name)
        .arg(analogContext ? "the analog context" : "the digital context")
        .label(analogContext ? "this task exists only in digital processes" : "this task exists only in analog blocks");
    if (ti.kind == SysTaskKind::Display && ti.radix != 'd')
      d.help(std::string("print the value with a `%") + ti.radix + "` conversion of `" +
             std::string(name.substr(0, name.size() - 1)) + "` instead");
    for (uint32_t a : argNodes) expr(NodeId(a), c);
    return err();
  }
  ScratchVec<uint32_t> ids;
  bool bad = false;
  for (uint32_t a : argNodes) {
    NodeId an = unwrap(NodeId(a));
    HExprId e = ast_.kind(an) == NodeKind::EmptyArg ? HExprId() : displayed(expr(an, c));  // `,,`: a null argument
    bad = bad || (e.valid() && isError(e));
    ids.push_back(e.v);
  }
  if (argNodes.size() < ti.minArgs || argNodes.size() > ti.maxArgs) {
    std::string want = ti.minArgs == ti.maxArgs ? std::to_string(ti.minArgs)
                       : ti.maxArgs == 255      ? "at least " + std::to_string(ti.minArgs)
                                                : std::to_string(ti.minArgs) + " to " + std::to_string(ti.maxArgs);
    c_.diags.report(DiagId::SemaArgCount, span(call))
        .arg(name)
        .arg(want)
        .arg(static_cast<long long>(argNodes.size()))
        .label("wrong number of arguments");
    return err();
  }
  if (bad) return err();
  if (ti.kind == SysTaskKind::Display || ti.kind == SysTaskKind::Severity || ti.kind == SysTaskKind::FileDisplay) {
    // $fatal's first argument is its finish number and a file task's its descriptor: not something printed.
    size_t first = (task == SysTask::Fatal && !ids.empty() && HExprId(ids[0]).valid() &&
                    m_.type(HExprId(ids[0])) != Type::String) ||
                           ti.kind == SysTaskKind::FileDisplay
                       ? 1
                       : 0;
    if (ti.kind == SysTaskKind::FileDisplay && (!HExprId(ids[0]).valid() || !numeric(HExprId(ids[0])))) return err();
    if (ti.kind == SysTaskKind::FileDisplay &&
        m_.type(HExprId(ids[0])) == Type::Real) {  // LRM 9.5.2: a descriptor is an integer
      c_.diags.report(DiagId::SemaTypeMismatch, span(NodeId(argNodes[0])))
          .arg("an integer file descriptor")
          .arg("a real")
          .label("a real is not a descriptor");
      return err();
    }
    if (task == SysTask::Fatal && first == 1)  // LRM 9.7.3, Syntax 9-7: finish_number ::= 0 | 1 | 2
      if (auto v = quietConst(HExprId(ids[0]));
          v && v->isNumeric() && v->asReal() != 0.0 && v->asReal() != 1.0 && v->asReal() != 2.0) {
        c_.diags.report(DiagId::SemaOperatorArgValue, span(NodeId(argNodes[0])))
            .arg(name)
            .arg("finish_number")
            .arg("must be 0, 1 or 2");
        return err();
      }
    if (!checkDisplayArgs(std::span<const uint32_t>(ids).subspan(first), false)) return err();
  } else {
    for (uint32_t id : ids)
      if (!HExprId(id).valid() || !numeric(HExprId(id))) return err();
    if (ti.kind == SysTaskKind::FileControl && !ids.empty() && m_.type(HExprId(ids[0])) == Type::Real) {
      c_.diags.report(DiagId::SemaTypeMismatch, span(NodeId(argNodes[0])))
          .arg("an integer file descriptor")
          .arg("a real")
          .label("a real is not a descriptor");
      return err();
    }
    // LRM 9.17.1, 9.17.2: $discontinuity(degree) takes a constant integer degree >= 0
    // (-1 for a discontinuity of the step); $bound_step a non-negative step.
    if ((task == SysTask::Discontinuity || task == SysTask::BoundStep) && !ids.empty()) {
      HExprId a(ids[0]);
      auto v = quietConst(a);
      if (task == SysTask::Discontinuity && (!isConstant(a) || !v)) {
        c_.diags.report(DiagId::SemaOperatorArgConstant, span(NodeId(argNodes[0]))).arg(name).arg("degree");
        return err();
      }
      if (v && v->isNumeric()) {
        double d = v->asReal();
        if (task == SysTask::Discontinuity && (d < -1.0 || d != std::trunc(d) || d > 2147483647.0)) {
          c_.diags.report(DiagId::SemaOperatorArgValue, span(NodeId(argNodes[0])))
              .arg(name)
              .arg("degree")
              .arg("must be an integer from -1 up");
          return err();
        }
        if (task == SysTask::BoundStep && d < 0.0) {
          c_.diags.report(DiagId::SemaOperatorArgValue, span(NodeId(argNodes[0])))
              .arg(name)
              .arg("max_step")
              .arg("must be non-negative");
          return err();
        }
      }
    }
  }
  uint32_t x = static_cast<uint32_t>(m_.extra.size());
  m_.extra.push_back(static_cast<uint32_t>(ids.size()));
  m_.extra.insert(m_.extra.end(), ids.begin(), ids.end());
  if ((task == SysTask::Monitor || task == SysTask::Fmonitor) && c.mode == Ctx::Analog && c.function == kNone32) {
    // LRM 9.4.1: the statement arms the monitor; its check runs at the end of every
    // evaluation from then on (appended to the analog block, see runModule).
    uint32_t flag = hiddenVar(Type::Integer, n, kNone32);
    monitors_.push_back(Monitor{task, x, flag, n});
    return addStmt(HStmtKind::Assign, flag, intImm(1, n).v, 0, n);
  }
  return addStmt(HStmtKind::SysTask, static_cast<uint32_t>(task), x, c.initialTok != 0 ? 1 : 0, n);
}

// The hidden seed variables of calls whose seed is a parameter expression: assigned in an `analog initial` of their
// own, before every analog block.
void Analyzer::insertSeedInits() {
  if (seedInits_.empty()) return;
  NodeId n = seedInits_[0].node;
  ScratchVec<uint32_t> ids;
  for (const SeedInit& si : seedInits_) ids.push_back(addStmt(HStmtKind::Assign, si.var, si.value, 0, si.node).v);
  uint32_t x = static_cast<uint32_t>(m_.extra.size());
  m_.extra.push_back(0);
  HExprId first = add(HOp::Call, Type::Integer, static_cast<uint32_t>(Builtin::AnalogInitial), x, n);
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
