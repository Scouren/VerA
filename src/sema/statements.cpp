// Statements (LRM clause 5): blocks, `if`, assignments, contributions, indirect assignments, event control, and the
// processes that hold them. Loops, `case` and jumps: control.cpp; system tasks: system_tasks.cpp.
#include "analyzer.h"

#include <algorithm>

namespace vams::sema {

// LRM 5.2.1: what an analog initial block shall not contain. True (and reported) if `c` is
// inside one.
bool Analyzer::inAnalogInitial(const Ctx& c, DiagSpan at, const std::string& what) {
  if (c.initialTok == 0) return false;
  c_.diags.report(DiagId::SemaWrongContext, at)
      .arg(what)
      .arg("an analog initial block")
      .secondary(DiagSpan::token(c.initialTok), "the analog initial block")
      .note(
          "an analog initial block runs before any solution exists: it has no access functions, analog operators, "
          "contributions or event controls (LRM 5.2.1)");
  return true;
}

// ---- statements -------------------------------------------------------------------------
// EXTEND(syntax): checking rules for a new statement node go here.
HStmtId Analyzer::stmt(NodeId n, Ctx& c) {  // with the statements its expressions need before it (pendingStmts_)
  size_t mark = pendingStmts_.size();
  HStmtId s = stmtInner(n, c);
  if (pendingStmts_.size() == mark) return s;
  ScratchVec<uint32_t> ids(pendingStmts_.begin() + static_cast<std::ptrdiff_t>(mark), pendingStmts_.end());
  pendingStmts_.resize(mark);
  ids.push_back(s.v);
  return blockOf(ids, unwrap(n));
}

HStmtId Analyzer::stmtInner(NodeId n, Ctx& c) {
  n = unwrap(n);
  switch (ast_.kind(n)) {
    case NodeKind::Block: return blockStmt(n, c);
    case NodeKind::While:
    case NodeKind::For:
    case NodeKind::Repeat:
    case NodeKind::Case:
      if (c.mode == Ctx::Analog) return analogControl(n, c);
      break;  // EXTEND: loops and case in digital processes are the digital lowering's
    case NodeKind::If:
    case NodeKind::IfElse: return ifStmt(n, c);
    case NodeKind::Contribution:
      return c_.ts.kind(ast_.mainToken(n)) == TK::Colon ? indirectStmt(n, c) : contribution(n, c);
    case NodeKind::Assign:
    case NodeKind::NonBlockingAssign: return assignStmt(n, c);
    case NodeKind::TaskEnable: return taskEnable(n, c);
    case NodeKind::EventStmt: return analogEvent(n, c);
    case NodeKind::EventTrigger: return eventTrigger(n, c);
    case NodeKind::Jump: return jumpStmt(n, c);
    case NodeKind::Disable: return disableStmt(n, c);
    default: break;
  }
  unimplemented(n);
  return errorStmt(n);
}

// begin [: name] [declarations] statements end. A variable of the block is static like any other; only its name ends
// with the block (LRM 5.3).
HStmtId Analyzer::blockStmt(NodeId n, Ctx& c) {
  std::span<const uint32_t> items = ast_.list(n);
  Symbol name;
  for (uint32_t id : items)
    if (const NodeId item = unwrap(NodeId(id)); ast_.kind(item) == NodeKind::Label) name = sym(ast_.mainToken(item));
  const bool named = name.valid();
  if (named && c.function != kNone32 && c.mode == Ctx::Analog)  // LRM 4.7.1
    c_.diags.report(DiagId::SemaFunctionScope, span(n))
        .arg("a named block")
        .arg(text(ast_.mainToken(n)))
        .label("not allowed in the body of an analog function");
  if (named) jumps_.push_back(JumpTarget{JumpTarget::Block, name});
  const size_t mark = scopeMark(), level = jumps_.size();
  ScratchVec<uint32_t> ids;
  for (uint32_t id : items) {
    const NodeId item = unwrap(NodeId(id));
    const NodeKind kind = ast_.kind(item);
    if (kind == NodeKind::Label) continue;
    if (kind == NodeKind::VarDecl || kind == NodeKind::ParamGroup) {
      if (!named && c.mode == Ctx::Analog)  // LRM 5.3, A.6.3: declarations belong to a named block
        c_.diags.report(DiagId::SemaWrongContext, span(item))
            .arg("a declaration")
            .arg("an unnamed block")
            .help("name the block: `begin : name`");
      const size_t vars = m_.vars.size();
      if (kind == NodeKind::VarDecl)
        blockVariables(item, mark, name, c, ids), scratchVariables(NodeId(id), vars);
      else
        localParamGroup(item, mark, name);
    } else if (kind == NodeKind::Block && c_.ts.kind(ast_.mainToken(item)) == TK::Semi && c.mode == Ctx::Analog &&
               c.condDepth == 0 && c.eventTok == 0 && c.loopTok == 0 && c.function == kNone32) {
      c_.diags.report(DiagId::ParseNotInLrm, span(item))
          .arg("a null statement (`;`) in a block")
          .label("only an `if` arm or a case item may be empty (A.6.4)");
    } else {
      ids.push_back(stmt(item, c).v);
    }
  }
  leaveScope(mark);
  uint32_t left = kNone32;  // the flag of `disable name`
  if (named) {
    left = jumps_[level - 1].flag;
    jumps_.resize(level - 1);
  }
  ids = guardSeq(std::move(ids), n);
  if (left != kNone32) {
    resolvedFlags_.insert(left);
    ids.insert(ids.begin(), setFlag(left, 0, n).v);
  }
  return blockOf(ids, n);
}

// The variables that `decl` declares in a block, and the assignments of their initial values that are not constant.
void Analyzer::blockVariables(NodeId decl, size_t mark, Symbol block, Ctx& c, ScratchVec<uint32_t>& stmts) {
  if (c.mode == Ctx::Analog && c.function == kNone32) blockInitCtx_ = &c;
  blockInits_.clear();
  varDecl(decl, mark, c.function);
  blockInitCtx_ = nullptr;
  for (auto [var, init] : blockInits_) stmts.push_back(addStmt(HStmtKind::Assign, var, init.v, 0, decl).v);
  blockInits_.clear();
  if (!block.valid()) return;
  for (uint32_t id : ast_.list(decl)) {
    if (ast_.kind(NodeId(id)) != NodeKind::Ident && ast_.kind(NodeId(id)) != NodeKind::Declarator) continue;
    const Symbol name = sym(ast_.mainToken(NodeId(id)));
    if (const Entity* e = scope_.find(name); e && e->kind == Entity::Var) blockMembers_[{block.v, name.v}] = *e;
  }
}

HStmtId Analyzer::ifStmt(NodeId n, Ctx& c) {
  const IfView v{ast_, n};
  const HExprId cond = condition(v.cond(), c);
  Ctx inner = c;
  conditionedBy(cond, ast_.mainToken(n), inner);
  if (!isError(cond) && callsAnalysis(cond)) inner.analysisTok = ast_.mainToken(n);
  Ctx thenC = inner, elseC = inner;
  neverTaken(cond, thenC, elseC);
  const size_t nets = ownNets_.size();
  const HStmtId thenS = stmt(v.thenStmt(), thenC);
  const size_t elseNets = ownNets_.size();
  const uint32_t elseS = v.elseStmt().v != 0 ? stmt(v.elseStmt(), elseC).v : kNone32;
  return addStmt(HStmtKind::If, cond.v, armWithoutNets(thenS.v, elseNets, ownNets_.size(), n),
                 armWithoutNets(elseS, nets, elseNets, n), n);
}

// `V(a, b) <+ value;` (LRM 5.6)
HStmtId Analyzer::contribution(NodeId n, Ctx& c) {
  const DiagSpan at = DiagSpan::token(ast_.mainToken(n));
  if (c.mode != Ctx::Analog) {
    c_.diags.report(DiagId::SemaWrongContext, at)
        .arg("a contribution statement (`<+`)")
        .arg("a digital process")
        .label("contributions belong in an `analog` block");
    return errorStmt(n);
  }
  if (c.initialTok != 0 && inAnalogInitial(c, at, "a contribution statement (`<+`)")) return errorStmt(n);
  if (c.eventTok != 0 || c.loopTok != 0) {  // LRM 5.10, 5.9
    const bool event = c.eventTok != 0;
    c_.diags.report(DiagId::SemaStatementContext, at)
        .arg("a contribution statement")
        .arg(event ? "an event-controlled statement" : "a loop whose trip count is only known during simulation")
        .secondary(DiagSpan::token(event ? c.eventTok : c.loopTok), event ? "the event control" : "the loop")
        .help("contribute unconditionally; set a variable in the " + std::string(event ? "event statement" : "loop") +
              " and contribute that");
    expr(ast_.rhsNode(n), c);
    return errorStmt(n);
  }
  const HExprId target = branchTarget(ast_.lhsNode(n), c);
  const HExprId value = toReal(expr(ast_.rhsNode(n), c));
  if (!isError(value) && ziZeroTau_.count(value.v)) {  // LRM 4.5.12
    c_.diags.report(DiagId::SemaStatementContext, span(ast_.rhsNode(n)))
        .arg("a Z filter with a transition time of 0")
        .arg("a contribution statement")
        .note("its output changes abruptly at every sample: it shall not be directly assigned to a branch")
        .help("give a transition time greater than 0, or assign the filter to a variable first");
    return errorStmt(n);
  }
  if (isError(target) || isError(value)) return errorStmt(n);
  directPairs_.push_back(BranchUse{m_.a(target), m_.b(target), n});
  addTarget(target);
  return addStmt(HStmtKind::Contribute, target.v, value.v, 0, n);
}

// What a contribution or an indirect assignment drives: the potential or the flow of a branch.
HExprId Analyzer::branchTarget(NodeId n, Ctx& c) {
  if (ast_.kind(n) != NodeKind::Call || builtinNamed(ast_.mainToken(n)) != kNone32) {
    if (ast_.kind(n) != NodeKind::Error)
      c_.diags.report(DiagId::SemaContribTarget, span(n))
          .label("not a branch access")
          .help("to set a variable use `=`; to drive a net write `V(a,b) <+ ...` or `I(a,b) <+ ...`");
    return errorExpr(n);
  }
  const HExprId target = accessExpr(n, c);
  if (isError(target)) return target;
  if (m_.op(target) == HOp::PortFlow) {
    c_.diags.report(DiagId::SemaPortBranch, span(n))
        .arg(str(m_.nets[m_.a(target)].name))
        .arg("the flow through a port is only read, never contributed to")
        .label("a port branch is no target");
    return errorExpr(n);
  }
  if (m_.op(target) != HOp::Potential && m_.op(target) != HOp::Flow) return errorExpr(n);
  for (uint32_t net : {m_.a(target), m_.b(target)}) {
    if (net == kNone32) continue;
    const HNet& hn = m_.nets[net];
    if (!hn.isPort || hn.dir != PortDir::Input) continue;
    const InternPool::DisciplineKey dk = c_.pool.discipline(hn.discipline);
    if (dk.potential.valid() && dk.flow.valid()) continue;
    c_.diags.report(DiagId::SemaContribRule, span(n))
        .arg("`" + str(hn.name) + "` is an input port of signal-flow discipline `" + str(dk.name) + "` (LRM 1.3.4.1)")
        .note("a signal-flow input only reads its value; contribute to an output instead");
    return errorExpr(n);
  }
  if (m_.a(target) == kNone32 && m_.b(target) == kNone32 && !tiedToGround(target)) {  // I(gnd, gnd)
    c_.diags.report(DiagId::SemaContribRule, span(n))
        .arg("both of its ends are the reference node (LRM 1.3.1.1)")
        .note("every ground net is the one reference node, so this branch connects it to itself");
    return errorExpr(n);
  }
  return target;
}

// Indirect branch assignments (LRM 5.6.7): `V(out) : V(in) == 0;`
HStmtId Analyzer::indirectStmt(NodeId n, Ctx& c) {
  uint32_t colon = ast_.mainToken(n);
  if (c.initialTok != 0 && inAnalogInitial(c, DiagSpan::token(colon), "an indirect branch assignment"))
    return errorStmt(n);
  if (c.mode != Ctx::Analog) {
    c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(colon))
        .arg("an indirect branch assignment")
        .arg("a digital process");
    return errorStmt(n);
  }
  if (c.eventTok != 0 || c.loopTok != 0 || c.condDepth > 0 ||
      c.analysisTok != 0) {  // LRM 5.6.7: not conditional, not under analysis()
    uint32_t why = c.eventTok ? c.eventTok : c.loopTok ? c.loopTok : c.condDepth > 0 ? c.condTok : c.analysisTok;
    c_.diags.report(DiagId::SemaStatementContext, DiagSpan::token(colon))
        .arg("an indirect branch assignment")
        .arg(c.eventTok                      ? "an event-controlled statement"
             : c.analysisTok && !c.condDepth ? "a statement conditional on analysis()"
                                             : "a conditionally executed statement")
        .secondary(DiagSpan::token(why), "here")
        .note("an indirect branch assignment is an equation of the system: it holds at every point (LRM 5.6.7)");
    return errorStmt(n);
  }
  const HExprId target = branchTarget(ast_.lhsNode(n), c);
  NodeId eq = unwrap(ast_.rhsNode(n));
  if (ast_.kind(eq) != NodeKind::Binary || c_.ts.kind(ast_.mainToken(eq)) != TK::EqEq) {
    c_.diags.report(DiagId::SemaWrongContext, span(eq))
        .arg("this expression")
        .arg("an indirect branch assignment, which takes an equation `f == g` (LRM 5.6.7)");
    return errorStmt(n);
  }
  HExprId l = expr(ast_.lhsNode(eq), c), r = expr(ast_.rhsNode(eq), c);
  if (isError(l) || isError(r) || isError(target)) return errorStmt(n);
  if (!isProbe(l)) {
    c_.diags.report(DiagId::SemaWrongContext, span(ast_.lhsNode(eq)))
        .arg("this expression")
        .arg("the left side of an indirect assignment's equation (LRM 5.6.7)")
        .label("not a branch probe")
        .help("write a probe such as `V(in)`, or `ddt(V(in))`, on the left of `==`");
    return errorStmt(n);
  }
  l = toReal(l);
  r = toReal(r);
  if (isError(l) || isError(r)) return errorStmt(n);
  HExprId value = add(HOp::Sub, Type::Real, l.v, r.v, n);
  indirectPairs_.push_back(BranchUse{m_.a(target), m_.b(target), n});
  return addStmt(HStmtKind::Contribute, target.v, value.v, 1, n);
}

// a == b for two expressions of any type (a case item against its selector).
HExprId Analyzer::equal(HExprId a, HExprId b, NodeId n) {
  if (isError(a) || isError(b)) return errorExpr(n);
  if (m_.type(a) == Type::String || m_.type(b) == Type::String) {
    if (m_.type(a) != m_.type(b)) {
      c_.diags.report(DiagId::SemaTypeMismatch, span(m_.nodeOf(b))).arg(aType(m_.type(a))).arg(aType(m_.type(b)));
      return errorExpr(n);
    }
    return add(HOp::CmpEq, Type::Integer, a.v, b.v, n);
  }
  if (!numeric(a) || !numeric(b)) return errorExpr(n);
  if (integral(a) && integral(b)) return compared(HOp::CmpEq, a, b, n);
  a = toReal(a);
  b = toReal(b);
  return add(HOp::CmpEq, Type::Integer, a.v, b.v, n);
}

// ---- analog event control (LRM 5.10) -----------------------------------------------------
// `@(initial_step or cross(V(a), +1)) statement`: the statement runs when one of the
// events occurs. The event expression becomes the integer condition of the statement.
HStmtId Analyzer::analogEvent(NodeId n, Ctx& c) {
  bool ok = eventAllowed(n, c);
  const NodeId control = ast_.lhsNode(n);
  std::span<const uint32_t> events =
      ast_.kind(control) == NodeKind::EventControl ? ast_.list(control) : std::span<const uint32_t>();
  if (events.empty()) {  // `@*`
    if (ast_.kind(control) != NodeKind::Error)
      c_.diags.report(DiagId::SemaEventExpr, span(control)).label("not an analog event");
    ok = false;
  }
  HExprId cond;
  for (uint32_t id : events) {
    const HExprId e = eventTerm(NodeId(id), c);
    ok = ok && !isError(e);
    if (!isError(e)) cond = cond.valid() ? add(HOp::LogOr, Type::Integer, cond.v, e.v, m_.nodeOf(e)) : e;
  }
  Ctx inner = c;
  inner.eventTok = ast_.mainToken(n);
  const HStmtId body = stmt(ast_.rhsNode(n), inner);
  return ok ? addStmt(HStmtKind::Event, cond.v, body.v, 0, n) : errorStmt(n);
}

// Whether an event control may stand here. Reports every reason why not.
bool Analyzer::eventAllowed(NodeId n, const Ctx& c) {
  const DiagSpan at = DiagSpan::token(ast_.mainToken(n));
  bool ok = !inAnalogInitial(c, at, "an event control statement");
  if (c.mode != Ctx::Analog) {
    c_.diags.report(DiagId::SemaWrongContext, at)
        .arg("an analog event control")
        .arg("a digital process")
        .label("this `@(...)` is in digital code");
    ok = false;
  }
  if (c.function != kNone32) {  // LRM 5.2.1: no event control in an analog function
    c_.diags.report(DiagId::SemaFunctionScope, at)
        .arg("an event control")
        .arg("@")
        .label("not allowed in the body of an analog function");
    ok = false;
  }
  if (c.eventTok != 0) {  // LRM 5.10: event control statements do not nest
    c_.diags.report(DiagId::SemaEventNested, at)
        .label("this event control is inside another one")
        .secondary(DiagSpan::token(c.eventTok), "the enclosing event control");
    ok = false;
  }
  if (c.condDepth > 0) {  // LRM 5.10.3: the event functions keep state, like analog operators
    c_.diags.report(DiagId::SemaEventConditional, at)
        .label("this event control is executed conditionally")
        .secondary(DiagSpan::token(c.condTok), "under this condition")
        .note("cross, above and timer watch a signal over time; they must be evaluated at every point");
    ok = false;
  }
  return ok;
}

// One event of `@(a or b)`: 1 when it occurs.
HExprId Analyzer::eventTerm(NodeId n, const Ctx& c) {
  static constexpr const char* kEvents =
      "an analog event is `initial_step`, `final_step`, `cross(...)`, `above(...)` or `timer(...)`, combined with `or`";
  const NodeId whole = n;
  if (ast_.kind(n) == NodeKind::EventExpr) {
    const TK edge = c_.ts.kind(ast_.mainToken(n));
    n = ast_.lhsNode(n);
    if (edge == TK::KwDriverUpdate) {
      c_.diags.report(DiagId::SemaEventExpr, span(whole))
          .label("`driver_update` is a digital event control of a connect module, not an analog event (LRM 9.22.5)");
      return errorExpr(whole);
    }
    if (edge == TK::KwPosedge || edge == TK::KwNegedge) {  // LRM 5.10.1
      c_.diags.report(DiagId::SemaEventExpr, span(whole))
          .label("`posedge` and `negedge` name the edge of a digital signal")
          .help(kEvents);
      return errorExpr(whole);
    }
  }
  Ctx inner = c;
  ScratchVec<NodeId> indices;
  if (const Entity* named = entityOf(indexChain(n, indices)); named && named->kind == Entity::Event) {
    const uint32_t var = namedEvents_[named->index];
    if (!m_.vars[var].isArray) {
      if (indices.empty()) return add(HOp::VarRef, Type::Integer, var, 0, n);
      arrayError(n, "event `" + std::string(text(named->tok)) + "` is not an array", "it has no elements");
      return errorExpr(n);
    }
    const HExprId index = varElement(n, var, indices, inner);
    return isError(index) ? index : add(HOp::VarIndex, Type::Integer, var, index.v, n);
  }
  inner.inEvent = true;
  const HExprId e = expr(n, inner);
  if (isError(e) || (m_.op(e) == HOp::Call && info(static_cast<Builtin>(m_.a(e))).cls == BuiltinClass::Event)) return e;
  c_.diags.report(DiagId::SemaEventExpr, span(n)).label("not an analog event").help(kEvents);
  return errorExpr(n);
}

// ---- assignments (LRM 5.7) -----------------------------------------------------------------
HStmtId Analyzer::assignStmt(NodeId n, Ctx& c) {
  const bool nonBlocking = ast_.kind(n) == NodeKind::NonBlockingAssign;
  if (nonBlocking && c.mode != Ctx::Digital) {
    expr(ast_.rhsNode(n), c);
    c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(ast_.mainToken(n)))
        .arg("a non-blocking assignment (`<=`)")
        .arg("an analog block")
        .label("analog code assigns with `=`");
    return errorStmt(n);
  }
  const NodeId target = unwrap(ast_.lhsNode(n));
  ScratchVec<NodeId> indices;
  const NodeId base = ast_.kind(target) == NodeKind::Index ? indexChain(target, indices) : target;
  const Entity* e = entityOf(base);
  if (e && e->kind == Entity::Var && !nonBlocking) return variableAssign(n, e->index, base, indices, c);

  const HExprId value = expr(ast_.rhsNode(n), c);
  if (base == target && e && e->kind == Entity::Net && c.mode == Ctx::Digital)
    return signalAssign(n, e->index, value, nonBlocking);
  const uint32_t tok = ast_.mainToken(target);
  if (ast_.kind(target) == NodeKind::Ident && !e) {
    unknownName("variable", tok);
  } else if (ast_.kind(target) == NodeKind::Index) {
    c_.diags.report(DiagId::SemaAssignTarget, span(target))
        .arg("expression")
        .arg(text(tok))
        .label("not assignable: a variable, an element of an array or a bit of an integer is (LRM A.6.2)");
  } else if (ast_.kind(target) != NodeKind::Ident) {
    if (ast_.kind(target) != NodeKind::Error)
      c_.diags.report(DiagId::SemaAssignTarget, span(target))
          .arg("expression")
          .arg(text(tok))
          .label("not assignable")
          .help("to drive a branch use a contribution: `V(a,b) <+ ...`");
  } else if (e->kind == Entity::Genvar) {  // LRM 3.5
    c_.diags.report(DiagId::SemaGenvar, DiagSpan::token(tok))
        .arg(text(tok))
        .arg("it is only assigned by the header of the `for` loop that it controls")
        .label("assigned here");
  } else {
    auto d = c_.diags.report(DiagId::SemaAssignTarget, DiagSpan::token(tok));
    d.arg(kindName(e->kind))
        .arg(text(tok))
        .label("cannot be assigned")
        .secondary(DiagSpan::token(e->tok), std::string("declared as a ") + kindName(e->kind) + " here");
    if (e->kind == Entity::Param) d.help("parameters are constants; declare a `real` variable for the computed value");
    if (e->kind == Entity::Net)
      d.help("nets are driven with contributions: " + accessHelp(m_.nets[e->index]) + " followed by `<+`");
  }
  return errorStmt(n);
}

// `var[indices] = value;`: the whole variable, an element, a slice (LRM 5.7) or a bit.
HStmtId Analyzer::variableAssign(NodeId n, uint32_t var, NodeId base, const ScratchVec<NodeId>& indices, Ctx& c) {
  const NodeId target = unwrap(ast_.lhsNode(n)), source = ast_.rhsNode(n);
  if (outsideFunction(var, ast_.mainToken(base), c)) return errorStmt(n);
  const Type type = m_.vars[var].type;
  if (m_.vars[var].isArray && indices.size() < m_.vars[var].dims.size()) {
    if (c.mode == Ctx::Digital) {  // EXTEND: array values in digital processes
      unimplemented(n);
      return errorStmt(n);
    }
    return indices.empty() ? wholeArrayAssign(n, var, c) : sliceAssign(n, var, indices, c);
  }
  Ctx valueCtx = c;
  if (const NodeKind k = ast_.kind(unwrap(source)); k == NodeKind::Concat || k == NodeKind::Replicate)
    valueCtx.lowBits = type == Type::Integer;  // an integer variable takes the low 32 bits
  const HExprId value = expr(source, valueCtx);
  if (indices.empty()) {
    const HExprId e = toType(value, type);
    if (c.mode == Ctx::Analog) noteAssign(var, e);
    return isError(e) ? errorStmt(n) : addStmt(HStmtKind::Assign, var, e.v, 0, n);
  }
  if (m_.vars[var].isArray) {
    const HExprId index = varElement(target, var, indices, c);
    const HExprId e = toType(value, type);
    return isError(e) || isError(index) ? errorStmt(n) : addStmt(HStmtKind::AssignIndex, var, e.v, index.v, n);
  }
  if (type == Type::Integer && indices.size() == 1) return bitAssign(n, var, expr(indices[0], c), value, c);
  arrayError(target, "`" + str(m_.vars[var].name) + "` is not an array", "a scalar variable has no elements");
  return errorStmt(n);
}

HStmtId Analyzer::wholeArrayAssign(NodeId n, uint32_t var, Ctx& c) {
  const NodeId source = ast_.rhsNode(n);
  ArrayVal a = arrayValue(source, c);
  const HVar& v = m_.vars[var];
  const std::string what = "array `" + str(v.name) + "`";
  return fitArray(a, v.type, shapeOf(v.dims), source, what) ? arrayAssign(var, a, c, n) : errorStmt(n);
}

// `m[1] = m[0];`: the value first, then the stores.
HStmtId Analyzer::sliceAssign(NodeId n, uint32_t var, const ScratchVec<NodeId>& indices, Ctx& c) {
  const NodeId source = ast_.rhsNode(n);
  ScratchVec<HExprId> cells;
  ScratchVec<uint32_t> shape;
  if (!sliceCells(unwrap(ast_.lhsNode(n)), var, indices, c, cells, shape)) return errorStmt(n);
  ArrayVal a = arrayValue(source, c);
  const Type type = m_.vars[var].type;
  const std::string what = "the slice of array `" + str(m_.vars[var].name) + "`";
  if (!fitArray(a, type, shape, source, what)) return errorStmt(n);
  ScratchVec<uint32_t> ids, temps;
  for (HExprId e : a.elems) {
    temps.push_back(hiddenVar(type, n, c.function));
    ids.push_back(addStmt(HStmtKind::Assign, temps.back(), e.v, 0, n).v);
  }
  for (size_t k = 0; k < cells.size(); ++k) {
    const HExprId e = add(HOp::VarRef, type, temps[k], 0, n);
    ids.push_back(addStmt(HStmtKind::AssignIndex, var, e.v, cells[k].v, n).v);
  }
  return blockOf(ids, n);
}

// A bit of an integer (LRM A.6.2; 1364 5.2.1: one outside its range is no bit): the variable
// with that bit cleared, and set where the value's bit is.
HStmtId Analyzer::bitAssign(NodeId n, uint32_t var, HExprId index, HExprId value, Ctx& c) {
  const HExprId at = requireInt(index);
  value = toInt(value);
  if (isError(at) || isError(value)) return errorStmt(n);
  auto op = [&](HOp o, HExprId a, HExprId b) {
    return add(o, Type::Integer, a.v, b.v, n);
  };
  const uint32_t kept = hiddenVar(Type::Integer, n, c.function);  // the index is evaluated once
  const HExprId mask = derivedBinary(TK::Shl, intImm(1, n), add(HOp::VarRef, Type::Integer, kept, 0, n), n);
  const HExprId old = add(HOp::VarRef, Type::Integer, var, 0, n);
  const HExprId others = op(HOp::BitAnd, old, add(HOp::BitNot, Type::Integer, mask.v, 0, n));
  const HExprId bit = select(op(HOp::BitAnd, value, intImm(1, n)), mask, intImm(0, n), Type::Integer, n);
  value = op(HOp::BitOr, others, bit);
  if (c.mode == Ctx::Analog) {
    noteAssign(kept, at);
    noteAssign(var, value);
  }
  return blockOf({addStmt(HStmtKind::Assign, kept, at.v, 0, n).v, addStmt(HStmtKind::Assign, var, value.v, 0, n).v}, n);
}

// `r = value;`, `r <= value;` in a digital process: a `reg`
HStmtId Analyzer::signalAssign(NodeId n, uint32_t net, HExprId value, bool nonBlocking) {
  const HNet& hn = m_.nets[net];
  if (hn.kind != NetKind::Reg) {
    const uint32_t tok = ast_.mainToken(unwrap(ast_.lhsNode(n)));
    c_.diags.report(DiagId::SemaDigitalTarget, DiagSpan::token(tok))
        .arg("procedural")
        .arg(text(tok))
        .arg(hn.kind == NetKind::Analog ? "analog net" : "wire")
        .label("assigned inside a process")
        .secondary(span(hn.node), "declared here")
        .help("declare it with `reg " + str(hn.name) + ";`");
    return errorStmt(n);
  }
  value = toInt(value);
  if (isError(value)) return errorStmt(n);
  return addStmt(nonBlocking ? HStmtKind::SignalAssignNB : HStmtKind::SignalAssign, net, value.v, 0, n);
}

// ---- processes -----------------------------------------------------------------------------
void Analyzer::process(ProcessKind kind, NodeId n, NodeId body, NodeId events) {
  HProcess p;
  p.kind = kind;
  p.node = n;
  Ctx c;
  c.mode = kind == ProcessKind::Analog ? Ctx::Analog : Ctx::Digital;
  if (events.valid() && events.v != 0)
    for (uint32_t ev : ast_.list(events)) {
      NodeId en(ev), sig = ast_.lhsNode(en);
      TK edge = c_.ts.kind(ast_.mainToken(en));
      if (!plainName(sig)) continue;
      const Entity* e = scope_.find(sym(ast_.mainToken(sig)));
      if (!e)
        unknownName("signal", ast_.mainToken(sig));
      else if (e->kind != Entity::Net || !digitalNet(m_.nets[e->index]))
        c_.diags.report(DiagId::SemaWrongContext, span(sig))
            .arg(std::string(kindName(e->kind)) + " `" + std::string(text(ast_.mainToken(sig))) + "`")
            .arg("an event list")
            .label("only digital signals can trigger a process");
      else
        p.events.push_back(HEvent{edge == TK::KwPosedge   ? Edge::Pos
                                  : edge == TK::KwNegedge ? Edge::Neg
                                                          : Edge::Any,
                                  NetId(e->index)});
    }
  p.body = stmt(body, c);
  if (kind == ProcessKind::Analog && !newEvents_.empty()) {  // no named event has occurred when an evaluation begins
    ScratchVec<uint32_t> ids;
    for (uint32_t var : newEvents_) {
      const HVar v = m_.vars[var];
      if (!v.isArray) ids.push_back(addStmt(HStmtKind::Assign, var, intImm(0, n).v, 0, n).v);
      for (int32_t k = 0; v.isArray && k < static_cast<int32_t>(v.count); ++k)
        ids.push_back(addStmt(HStmtKind::AssignIndex, var, intImm(0, n).v,
                              intImm(static_cast<int32_t>(v.left) + (v.descending ? -k : k), n).v, n)
                          .v);
    }
    ids.push_back(p.body.v);
    p.body = blockOf(ids, n);
    newEvents_.clear();
  }
  m_.processes.push_back(std::move(p));
}

// Analog named events (LRM 5.10.4): a flag per event, 0 when an evaluation begins, set by `-> ev;` in an analog event
// statement and read by a later `@(ev)` of the same evaluation.
HStmtId Analyzer::eventTrigger(NodeId n, Ctx& c) {
  uint32_t arrow = ast_.mainToken(n);
  NodeId target = ast_.lhsNode(n);
  if (c.mode != Ctx::Analog || c.function != kNone32 || c.eventTok == 0) {
    c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(arrow))
        .arg("an event trigger")
        .arg("an analog block outside an analog event statement (LRM 5.10.4)")
        .help("trigger it from an event control: `@(timer(1n)) -> ev;`");
    return errorStmt(n);
  }
  ScratchVec<NodeId> indices;
  const NodeId base = indexChain(target, indices);
  const Entity* e = entityOf(base);
  if (!e || e->kind != Entity::Event) {
    unknownName("event", ast_.mainToken(base));
    return errorStmt(n);
  }
  const uint32_t var = namedEvents_[e->index];
  if (!m_.vars[var].isArray) {
    if (indices.empty()) return addStmt(HStmtKind::Assign, var, intImm(1, n).v, 0, n);
    arrayError(target, "event `" + std::string(text(ast_.mainToken(base))) + "` is not an array", "it has no elements");
    return errorStmt(n);
  }
  const HExprId index = varElement(target, var, indices, c);
  return isError(index) ? errorStmt(n) : addStmt(HStmtKind::AssignIndex, var, intImm(1, n).v, index.v, n);
}

// `analog initial statement` (LRM 5.2.1, 8.2): runs before the analog blocks, once per analysis and again when a
// parameter changes (the internal `$analog_initial$` is 1 until the first accepted point after a reset or a new card).
// Several such blocks run concatenated, in source order, before every analog block.
void Analyzer::analogInitial(NodeId n) {
  Ctx c;
  c.initialTok = ast_.mainToken(n) + 1;
  HStmtId body = stmt(ast_.lhsNode(n), c);
  HExprId first = callOf(Builtin::AnalogInitial, Type::Integer, {}, n);
  HProcess p;
  p.kind = ProcessKind::Analog;
  p.node = n;
  p.body = addStmt(HStmtKind::If, first.v, body.v, kNone32, n);
  size_t at = 0;
  for (size_t k = 0, seen = 0; k < m_.processes.size() && seen < initialBlocks_; ++k, at = k)
    if (m_.processes[k].kind == ProcessKind::Analog) ++seen;
  if (initialBlocks_ == 0) at = 0;
  m_.processes.insert(m_.processes.begin() + static_cast<std::ptrdiff_t>(at), std::move(p));
  ++initialBlocks_;
}

// Named events of Verilog-A (LRM 5.10.4): each is a hidden variable, an array of them an array. A Verilog-AMS design's belong to its digital
// half (src/mixed/split.cpp).
void Analyzer::eventDecl(NodeId n) {
  if (c_.language != Language::VerilogA) return unimplemented(n);
  for (uint32_t id : ast_.list(n)) {
    const NodeId child(id);
    if (ast_.kind(child) != NodeKind::Ident && ast_.kind(child) != NodeKind::Declarator) continue;
    const uint32_t tok = ast_.mainToken(child);
    if (!declare(sym(tok), Entity{Entity::Event, static_cast<uint32_t>(namedEvents_.size()), tok}, "event")) continue;
    const uint32_t var = hiddenVar(Type::Integer, child, kNone32);
    HVar v = m_.vars[var];
    v.name = sym(tok);
    declarator(child, v);
    if (!v.dims.empty()) setArrayShape(v, child);
    if (v.isArray) m_.vars[var] = v;
    namedEvents_.push_back(var);
    newEvents_.push_back(namedEvents_.back());
  }
}

// `assign w = e;` is a process whose body is one blocking drive of a wire.
void Analyzer::continuousAssign(NodeId n) {
  const NodeId target = ast_.lhsNode(n);
  const bool plain = ast_.kind(target) == NodeKind::Ident;
  if (!plain) unimplemented(target);  // selects, concatenations
  Ctx c;
  c.mode = Ctx::Digital;
  const HExprId value = toInt(expr(ast_.rhsNode(n), c));
  HProcess p;
  p.kind = ProcessKind::Assign;
  p.node = n;
  p.body = errorStmt(n);
  const uint32_t tok = ast_.mainToken(target);
  const Entity* e = entityOf(target);
  const NetKind kind = e && e->kind == Entity::Net ? m_.nets[e->index].kind : NetKind::Unknown;
  if (plain && !e) {
    unknownName("signal", tok);
  } else if (plain && (e->kind != Entity::Net || kind == NetKind::Reg || kind == NetKind::Analog)) {
    c_.diags.report(DiagId::SemaDigitalTarget, DiagSpan::token(tok))
        .arg("continuous")
        .arg(text(tok))
        .arg(e->kind != Entity::Net ? kindName(e->kind)
             : kind == NetKind::Reg ? "reg"
                                    : "analog net")
        .label("`assign` drives wires")
        .secondary(DiagSpan::token(e->tok), "declared here");
  } else if (plain && !isError(value)) {
    p.body = addStmt(HStmtKind::SignalAssign, e->index, value.v, 0, n);
  }
  m_.processes.push_back(std::move(p));
}

}  // namespace vams::sema
