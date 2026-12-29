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
    case NodeKind::Block: {
      // begin [: name] [declarations] statements end. A variable of the block is
      // static like any other; only its name ends with the block (LRM 5.3).
      size_t mark = scopeMark();
      ScratchVec<uint32_t> ids;
      bool named = false;
      Symbol blockName;
      for (uint32_t s : ast_.list(n))
        if (ast_.kind(unwrap(NodeId(s))) == NodeKind::Label)
          named = true, blockName = sym(ast_.mainToken(unwrap(NodeId(s))));
      if (named && c.function != kNone32 && c.mode == Ctx::Analog)  // LRM 4.7.1: an analog function has no named blocks
        c_.diags.report(DiagId::SemaFunctionScope, span(n))
            .arg("a named block")
            .arg(text(ast_.mainToken(n)))
            .label("not allowed in the body of an analog function");
      if (named) jumps_.push_back(JumpTarget{JumpTarget::Block, blockName});
      size_t blockLevel = jumps_.size();
      uint32_t blockFlag = kNone32;
      for (uint32_t s : ast_.list(n)) {
        NodeId child = unwrap(NodeId(s));
        if (ast_.kind(child) == NodeKind::Label) continue;  // a block's name has no effect here
        if (ast_.kind(child) == NodeKind::VarDecl) {
          if (!named && c.mode == Ctx::Analog)  // LRM 5.3, A.6.3: declarations belong to a named block
            c_.diags.report(DiagId::SemaWrongContext, span(child))
                .arg("a declaration")
                .arg("an unnamed block")
                .help("name the block: `begin : name`");
          if (c.mode == Ctx::Analog && c.function == kNone32) blockInitCtx_ = &c;
          blockInits_.clear();
          varDecl(child, mark, c.function);
          blockInitCtx_ = nullptr;
          for (auto [var, init] : blockInits_) ids.push_back(addStmt(HStmtKind::Assign, var, init.v, 0, child).v);
          blockInits_.clear();
          if (named)
            for (uint32_t id : ast_.list(child))
              if (NodeKind k = ast_.kind(NodeId(id)); k == NodeKind::Ident || k == NodeKind::Declarator)
                if (const Entity* e = scope_.find(sym(ast_.mainToken(NodeId(id)))); e && e->kind == Entity::Var)
                  blockMembers_[{blockName.v, sym(ast_.mainToken(NodeId(id))).v}] = *e;
        } else if (ast_.kind(child) == NodeKind::ParamGroup) {
          if (!named && c.mode == Ctx::Analog)
            c_.diags.report(DiagId::SemaWrongContext, span(child))
                .arg("a declaration")
                .arg("an unnamed block")
                .help("name the block: `begin : name`");
          localParamGroup(child, mark, blockName);
        } else if (ast_.kind(child) == NodeKind::Block && c_.ts.kind(ast_.mainToken(child)) == TK::Semi &&
                   c.mode == Ctx::Analog && c.condDepth == 0 && c.eventTok == 0 && c.loopTok == 0 &&
                   c.function == kNone32) {
          // LRM A.6.4: a null statement is the arm of a conditional or a case item, nothing else
          c_.diags.report(DiagId::ParseNotInLrm, span(child))
              .arg("a null statement (`;`) in a block")
              .label("only an `if` arm or a case item may be empty (A.6.4)");
        } else {
          ids.push_back(stmt(child, c).v);
        }
      }
      leaveScope(mark);
      if (named) {
        blockFlag = jumps_[blockLevel - 1].flag;
        jumps_.resize(blockLevel - 1);
      }
      ids = guardSeq(std::move(ids), n);
      if (named && blockFlag != kNone32) {  // `disable` of this block: reset at its entry
        resolvedFlags_.insert(blockFlag);
        ids.insert(ids.begin(), setFlag(blockFlag, 0, n).v);
      }
      return blockOf(ids, n);
    }
    case NodeKind::While:
    case NodeKind::For:
    case NodeKind::Repeat:
    case NodeKind::Case:
      if (c.mode != Ctx::Analog) {  // EXTEND: loops and case in digital processes are the digital lowering's
        unimplemented(n);
        return addStmt(HStmtKind::Error, 0, 0, 0, n);
      }
      return analogControl(n, c);
    case NodeKind::If:
    case NodeKind::IfElse: {
      IfView v{ast_, n};
      HExprId cond = expr(v.cond(), c);
      if (!isError(cond)) numeric(cond);
      Ctx inner = c;
      conditionedBy(cond, ast_.mainToken(n), inner);
      if (!isError(cond) && callsAnalysis(cond)) inner.analysisTok = ast_.mainToken(n);
      Ctx thenC = inner, elseC = inner;  // the arm a constant condition never takes: no value checks
      if (auto k = quietConst(cond); k && k->isNumeric()) (k->asReal() != 0.0 ? elseC : thenC).dead = true;
      HStmtId thenS = stmt(v.thenStmt(), thenC);
      uint32_t elseS = v.elseStmt().v != 0 ? stmt(v.elseStmt(), elseC).v : kNone32;
      return addStmt(HStmtKind::If, cond.v, thenS.v, elseS, n);
    }
    case NodeKind::Contribution: {
      if (c_.ts.kind(ast_.mainToken(n)) == TK::Colon) return indirectStmt(n, c);
      if (c.mode != Ctx::Analog) {
        c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(ast_.mainToken(n)))
            .arg("a contribution statement (`<+`)")
            .arg("a digital process")
            .label("contributions belong in an `analog` block");
        return addStmt(HStmtKind::Error, 0, 0, 0, n);
      }
      if (c.initialTok != 0 &&
          inAnalogInitial(c, DiagSpan::token(ast_.mainToken(n)), "a contribution statement (`<+`)"))
        return addStmt(HStmtKind::Error, 0, 0, 0, n);
      if (c.eventTok != 0 || c.loopTok != 0) {  // LRM 5.10, 5.9
        bool event = c.eventTok != 0;
        c_.diags.report(DiagId::SemaStatementContext, DiagSpan::token(ast_.mainToken(n)))
            .arg("a contribution statement")
            .arg(event ? "an event-controlled statement" : "a loop whose trip count is only known during simulation")
            .secondary(DiagSpan::token(event ? c.eventTok : c.loopTok), event ? "the event control" : "the loop")
            .help("contribute unconditionally; set a variable in the " +
                  std::string(event ? "event statement" : "loop") + " and contribute that");
        expr(ast_.rhsNode(n), c);
        return addStmt(HStmtKind::Error, 0, 0, 0, n);
      }
      NodeId targetNode = ast_.lhsNode(n);
      HExprId target = errorExpr(targetNode);
      if (ast_.kind(targetNode) == NodeKind::Call && builtinNamed(ast_.mainToken(targetNode)) == kNone32)
        target = accessExpr(targetNode, c);
      else if (ast_.kind(targetNode) != NodeKind::Error)
        c_.diags.report(DiagId::SemaContribTarget, span(targetNode))
            .label("not a branch access")
            .help("to set a variable use `=`; to drive a net write `V(a,b) <+ ...` or `I(a,b) <+ ...`");
      HExprId value = toReal(expr(ast_.rhsNode(n), c));
      if (!isError(target))  // LRM 1.3.4.1: no contribution to an input port of a signal-flow discipline
        for (uint32_t net : {m_.a(target), m_.b(target)}) {
          if (net == kNone32 || net >= m_.nets.size()) continue;
          const HNet& hn = m_.nets[net];
          if (!hn.isPort || hn.dir != PortDir::Input || !hn.discipline.valid()) continue;
          InternPool::DisciplineKey dk = c_.pool.discipline(hn.discipline);
          if (dk.potential.valid() && dk.flow.valid()) continue;
          c_.diags.report(DiagId::SemaContribRule, span(targetNode))
              .arg("`" + str(hn.name) + "` is an input port of signal-flow discipline `" + str(dk.name) +
                   "` (LRM 1.3.4.1)")
              .note("a signal-flow input only reads its value; contribute to an output instead");
          return addStmt(HStmtKind::Error, 0, 0, 0, n);
        }
      if (!isError(target) && (m_.op(target) == HOp::Flow || m_.op(target) == HOp::Potential) &&
          m_.a(target) == kNone32 && m_.b(target) == kNone32 && !tiedToGround(target)) {  // I(gnd, gnd)
        c_.diags.report(DiagId::SemaContribRule, span(targetNode))
            .arg("both of its ends are the reference node (LRM 1.3.1.1)")
            .note("every ground net is the one reference node, so this branch connects it to itself");
        return addStmt(HStmtKind::Error, 0, 0, 0, n);
      }
      if (!isError(target) && m_.op(target) == HOp::PortFlow) {  // LRM 5.4.3: a port branch is only read
        c_.diags.report(DiagId::SemaPortBranch, span(targetNode))
            .arg(str(m_.nets[m_.a(target)].name))
            .arg("the flow through a port is only read, never contributed to")
            .label("a port branch on the left of `<+`");
        return addStmt(HStmtKind::Error, 0, 0, 0, n);
      }
      if (!isError(value) && ziZeroTau_.count(value.v)) {  // LRM 4.5.12
        c_.diags.report(DiagId::SemaStatementContext, span(ast_.rhsNode(n)))
            .arg("a Z filter with a transition time of 0")
            .arg("a contribution statement")
            .note("its output changes abruptly at every sample: it shall not be directly assigned to a branch")
            .help("give a transition time greater than 0, or assign the filter to a variable first");
        return addStmt(HStmtKind::Error, 0, 0, 0, n);
      }
      if (isError(target) || isError(value)) return addStmt(HStmtKind::Error, 0, 0, 0, n);
      if (m_.op(target) == HOp::Flow || m_.op(target) == HOp::Potential) {
        directPairs_.push_back(BranchUse{m_.a(target), m_.b(target), n});
        addTarget(target);
      }
      return addStmt(HStmtKind::Contribute, target.v, value.v, 0, n);
    }
    case NodeKind::Assign:
    case NodeKind::NonBlockingAssign: return assignStmt(n, c);
    case NodeKind::TaskEnable: return taskEnable(n, c);
    case NodeKind::EventStmt: return analogEvent(n, c);
    case NodeKind::EventTrigger: return eventTrigger(n, c);
    case NodeKind::Jump: return jumpStmt(n, c);
    case NodeKind::Disable: return disableStmt(n, c);
    default: unimplemented(n); return addStmt(HStmtKind::Error, 0, 0, 0, n);
  }
}

// Indirect branch assignments (LRM 5.6.7): `V(out) : V(in) == 0;`
HStmtId Analyzer::indirectStmt(NodeId n, Ctx& c) {
  uint32_t colon = ast_.mainToken(n);
  auto err = [&] {
    return addStmt(HStmtKind::Error, 0, 0, 0, n);
  };
  if (c.initialTok != 0 && inAnalogInitial(c, DiagSpan::token(colon), "an indirect branch assignment")) return err();
  if (c.mode != Ctx::Analog) {
    c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(colon))
        .arg("an indirect branch assignment")
        .arg("a digital process");
    return err();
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
    return err();
  }
  NodeId targetNode = ast_.lhsNode(n);
  HExprId target = errorExpr(targetNode);
  if (ast_.kind(targetNode) == NodeKind::Call && builtinNamed(ast_.mainToken(targetNode)) == kNone32)
    target = accessExpr(targetNode, c);
  else
    c_.diags.report(DiagId::SemaContribTarget, span(targetNode)).label("not a branch access");
  if (!isError(target) && m_.op(target) != HOp::Potential && m_.op(target) != HOp::Flow) {
    c_.diags.report(DiagId::SemaContribTarget, span(targetNode))
        .label("an indirect assignment names a branch: `V(a, b)` or `I(a, b)`");
    target = errorExpr(targetNode);
  }
  NodeId eq = unwrap(ast_.rhsNode(n));
  if (ast_.kind(eq) != NodeKind::Binary || c_.ts.kind(ast_.mainToken(eq)) != TK::EqEq) {
    c_.diags.report(DiagId::SemaWrongContext, span(eq))
        .arg("this expression")
        .arg("an indirect branch assignment, which takes an equation `f == g` (LRM 5.6.7)");
    return err();
  }
  HExprId l = expr(ast_.lhsNode(eq), c), r = expr(ast_.rhsNode(eq), c);
  if (isError(l) || isError(r) || isError(target)) return err();
  if (!isProbe(l)) {
    c_.diags.report(DiagId::SemaWrongContext, span(ast_.lhsNode(eq)))
        .arg("this expression")
        .arg("the left side of an indirect assignment's equation (LRM 5.6.7)")
        .label("not a branch probe")
        .help("write a probe such as `V(in)`, or `ddt(V(in))`, on the left of `==`");
    return err();
  }
  l = toReal(l);
  r = toReal(r);
  if (isError(l) || isError(r)) return err();
  HExprId value = add(HOp::Sub, Type::Real, l.v, r.v, n);
  indirectPairs_.push_back(BranchUse{m_.a(target), m_.b(target), n});
  return addStmt(HStmtKind::Contribute, target.v, value.v, 1, n);
}

HStmtId Analyzer::blockOf(const ScratchVec<uint32_t>& ids, NodeId n) {
  uint32_t x = static_cast<uint32_t>(m_.extra.size());
  m_.extra.push_back(static_cast<uint32_t>(ids.size()));
  m_.extra.insert(m_.extra.end(), ids.begin(), ids.end());
  return addStmt(HStmtKind::Block, x, 0, 0, n);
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
  uint32_t atTok = ast_.mainToken(n);
  auto err = [&] {
    return addStmt(HStmtKind::Error, 0, 0, 0, n);
  };
  bool bad = false;
  if (c.mode != Ctx::Analog) {
    c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(atTok))
        .arg("an analog event control")
        .arg("a digital process")
        .label("this `@(...)` is in digital code");
    bad = true;
  }
  if (c.function != kNone32) {  // LRM 5.2.1: no event control in an analog function
    c_.diags.report(DiagId::SemaFunctionScope, DiagSpan::token(atTok))
        .arg("an event control")
        .arg("@")
        .label("not allowed in the body of an analog function");
    bad = true;
  }
  if (c.initialTok != 0 && inAnalogInitial(c, DiagSpan::token(atTok), "an event control statement")) bad = true;
  if (c.eventTok != 0) {  // LRM 5.10: event control statements do not nest
    c_.diags.report(DiagId::SemaEventNested, DiagSpan::token(atTok))
        .label("this event control is inside another one")
        .secondary(DiagSpan::token(c.eventTok), "the enclosing event control");
    bad = true;
  }
  if (c.condDepth > 0) {  // LRM 5.10.3: the event functions keep state, like analog operators
    c_.diags.report(DiagId::SemaEventConditional, DiagSpan::token(atTok))
        .label("this event control is executed conditionally")
        .secondary(DiagSpan::token(c.condTok), "under this condition")
        .note("cross, above and timer watch a signal over time; they must be evaluated at every point");
    bad = true;
  }
  Ctx ec = c;
  ec.inEvent = true;
  HExprId cond;
  NodeId control = ast_.lhsNode(n);
  if (ast_.kind(control) != NodeKind::EventControl || ast_.list(control).empty()) {  // `@*`: not an analog event
    if (ast_.kind(control) != NodeKind::Error)
      c_.diags.report(DiagId::SemaEventExpr, span(control)).label("not an analog event");
    bad = true;
  }
  for (uint32_t en : ast_.kind(control) == NodeKind::EventControl ? ast_.list(control) : std::span<const uint32_t>()) {
    NodeId node(en);
    if (ast_.kind(node) == NodeKind::EventExpr) {
      TK edge = c_.ts.kind(ast_.mainToken(node));
      if (edge == TK::KwDriverUpdate) {  // LRM 9.22.5: a digital event of a connect module
        c_.diags.report(DiagId::SemaEventExpr, span(node))
            .label("`driver_update` is a digital event control of a connect module, not an analog event (LRM 9.22.5)");
        bad = true;
        continue;
      }
      if (edge == TK::KwPosedge || edge == TK::KwNegedge) {  // LRM 5.10.1: edges belong to digital signals
        c_.diags.report(DiagId::SemaEventExpr, span(node))
            .label("`posedge` and `negedge` name the edge of a digital signal")
            .help(
                "an analog event is `initial_step`, `final_step`, `cross(...)`, `above(...)` or `timer(...)`, "
                "combined with `or`");
        bad = true;
        continue;
      }
      node = ast_.lhsNode(node);
    }
    if (const Entity* named = ast_.kind(node) == NodeKind::Ident ? scope_.find(sym(ast_.mainToken(node))) : nullptr;
        named && named->kind == Entity::Event) {
      HExprId e = add(HOp::VarRef, Type::Integer, namedEvents_[named->index], 0, node);
      cond = cond.valid() ? add(HOp::LogOr, Type::Integer, cond.v, e.v, node) : e;
      continue;
    }
    HExprId e = expr(node, ec);
    if (isError(e)) {
      bad = true;
      continue;
    }
    if (m_.op(e) != HOp::Call || info(static_cast<Builtin>(m_.a(e))).cls != BuiltinClass::Event) {  // LRM 5.10
      c_.diags.report(DiagId::SemaEventExpr, span(node))
          .label("not an analog event")
          .help(
              "an analog event is `initial_step`, `final_step`, `cross(...)`, `above(...)` or `timer(...)`, combined "
              "with `or`");
      bad = true;
      continue;
    }
    cond = cond.valid() ? add(HOp::LogOr, Type::Integer, cond.v, e.v, node) : e;
  }
  Ctx inner = c;
  inner.eventTok = atTok;
  HStmtId body = stmt(ast_.rhsNode(n), inner);
  if (bad || !cond.valid()) return err();
  return addStmt(HStmtKind::Event, cond.v, body.v, 0, n);
}

HStmtId Analyzer::assignStmt(NodeId n, Ctx& c) {
  bool nonBlocking = ast_.kind(n) == NodeKind::NonBlockingAssign;
  NodeId targetNode = unwrap(ast_.lhsNode(n));
  auto err = [&] {
    return addStmt(HStmtKind::Error, 0, 0, 0, n);
  };
  // A whole array variable takes an array value, element by element (LRM 5.7).
  if (!nonBlocking && ast_.kind(targetNode) == NodeKind::Ident && c.mode != Ctx::Digital)
    if (const Entity* e = scope_.find(sym(ast_.mainToken(targetNode)));
        e && e->kind == Entity::Var && m_.vars[e->index].isArray) {
      if (c.function != kNone32 && m_.vars[e->index].function != c.function) {  // LRM 4.7.1
        c_.diags.report(DiagId::SemaFunctionScope, DiagSpan::token(ast_.mainToken(targetNode)))
            .arg("variable")
            .arg(text(ast_.mainToken(targetNode)))
            .label("declared in the module, outside the function");
        return err();
      }
      ArrayVal a = arrayValue(ast_.rhsNode(n), c);
      const HVar v = m_.vars[e->index];
      if (!fitArray(a, v.type, shapeOf(v.dims), ast_.rhsNode(n), "array `" + str(v.name) + "`")) return err();
      return arrayAssign(e->index, a, c, n);
    }
  // A slice of a multi-dimensional array variable takes an array value (LRM 5.7).
  if (!nonBlocking && ast_.kind(targetNode) == NodeKind::Index && c.mode != Ctx::Digital) {
    ScratchVec<NodeId> idx;
    NodeId base = indexChain(targetNode, idx);
    if (const Entity* e = ast_.kind(base) == NodeKind::Ident ? scope_.find(sym(ast_.mainToken(base))) : nullptr;
        e && e->kind == Entity::Var && m_.vars[e->index].isArray && idx.size() < m_.vars[e->index].dims.size()) {
      if (c.function != kNone32 && m_.vars[e->index].function != c.function) {  // LRM 4.7.1
        c_.diags.report(DiagId::SemaFunctionScope, DiagSpan::token(ast_.mainToken(base)))
            .arg("variable")
            .arg(text(ast_.mainToken(base)))
            .label("declared in the module, outside the function");
        return err();
      }
      ScratchVec<HExprId> cells;
      ScratchVec<uint32_t> shape;
      if (!sliceCells(targetNode, e->index, idx, c, cells, shape)) return err();
      ArrayVal a = arrayValue(ast_.rhsNode(n), c);
      const HVar v = m_.vars[e->index];
      if (!fitArray(a, v.type, shape, ast_.rhsNode(n), "the slice of array `" + str(v.name) + "`")) return err();
      // The value first, then the stores: `m[1] = m[0]` reads before it writes.
      ScratchVec<uint32_t> ids;
      ScratchVec<uint32_t> temps;
      for (size_t k = 0; k < a.elems.size(); ++k) {
        uint32_t t = hiddenVar(v.type, n, c.function);
        temps.push_back(t);
        ids.push_back(addStmt(HStmtKind::Assign, t, a.elems[k].v, 0, n).v);
      }
      for (size_t k = 0; k < cells.size(); ++k)
        ids.push_back(
            addStmt(HStmtKind::AssignIndex, e->index, add(HOp::VarRef, v.type, temps[k], 0, n).v, cells[k].v, n).v);
      uint32_t x = static_cast<uint32_t>(m_.extra.size());
      m_.extra.push_back(static_cast<uint32_t>(ids.size()));
      m_.extra.insert(m_.extra.end(), ids.begin(), ids.end());
      return addStmt(HStmtKind::Block, x, 0, 0, n);
    }
  }
  Ctx valueCtx = c;
  if (const NodeKind k = ast_.kind(unwrap(ast_.rhsNode(n)));
      k == NodeKind::Concat || k == NodeKind::Replicate) {  // an integer variable takes the low 32 bits
    ScratchVec<NodeId> idx;
    const NodeId base = indexChain(targetNode, idx);
    const Entity* e = ast_.kind(base) == NodeKind::Ident ? scope_.find(sym(ast_.mainToken(base))) : nullptr;
    valueCtx.lowBits = e && e->kind == Entity::Var && m_.vars[e->index].type == Type::Integer;
  }
  HExprId value = expr(ast_.rhsNode(n), valueCtx);
  if (nonBlocking && c.mode != Ctx::Digital) {
    c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(ast_.mainToken(n)))
        .arg("a non-blocking assignment (`<=`)")
        .arg("an analog block")
        .label("analog code assigns with `=`");
    return err();
  }
  if (ast_.kind(targetNode) == NodeKind::Index && !nonBlocking) {  // x[i] = value, x[i][j] = value
    ScratchVec<NodeId> idx;
    NodeId base = indexChain(targetNode, idx);
    const Entity* e = ast_.kind(base) == NodeKind::Ident ? scope_.find(sym(ast_.mainToken(base))) : nullptr;
    if (e && e->kind == Entity::Var && m_.vars[e->index].isArray) {
      if (c.function != kNone32 && m_.vars[e->index].function != c.function) {  // LRM 4.7.1
        c_.diags.report(DiagId::SemaFunctionScope, DiagSpan::token(ast_.mainToken(base)))
            .arg("variable")
            .arg(text(ast_.mainToken(base)))
            .label("declared in the module, outside the function");
        return err();
      }
      if (idx.size() < m_.vars[e->index].dims.size() &&
          m_.vars[e->index].dims.size() > 1) {  // a slice takes an array value (LRM 5.7)
        if (!isError(value)) {
          arrayError(ast_.rhsNode(n),
                     "`" + str(m_.vars[e->index].name) + "` with " + std::to_string(idx.size()) +
                         " index(es) is a slice of the array",
                     "an array value is expected here");
        }
        return err();
      }
      HExprId index = varElement(targetNode, e->index, idx, c);
      value = toType(value, m_.vars[e->index].type);
      return isError(value) || isError(index) ? err() : addStmt(HStmtKind::AssignIndex, e->index, value.v, index.v, n);
    }
    if (e && e->kind == Entity::Var && m_.vars[e->index].type != Type::Integer) {
      arrayError(targetNode, "`" + str(m_.vars[e->index].name) + "` is not an array",
                 "a scalar variable has no elements");
      return err();
    }
    if (e && e->kind == Entity::Var && idx.size() == 1 &&
        !(c.function != kNone32 && m_.vars[e->index].function != c.function)) {
      // A bit of an integer (LRM A.6.2; 1364 5.2.1: one outside its range is no bit): the variable
      // with that bit cleared, and set where the value's bit is.
      const HExprId at = requireInt(expr(idx[0], c));
      value = toInt(value);
      if (isError(at) || isError(value)) return err();
      const uint32_t kept = hiddenVar(Type::Integer, n, c.function);  // the index is evaluated once
      const HExprId mask = derivedBinary(TK::Shl, intImm(1, n), add(HOp::VarRef, Type::Integer, kept, 0, n), n),
                    old = add(HOp::VarRef, Type::Integer, e->index, 0, n);
      const HExprId others = add(HOp::BitAnd, Type::Integer, old.v, add(HOp::BitNot, Type::Integer, mask.v, 0, n).v, n);
      value = add(
          HOp::BitOr, Type::Integer, others.v,
          select(add(HOp::BitAnd, Type::Integer, value.v, intImm(1, n).v, n), mask, intImm(0, n), Type::Integer, n).v,
          n);
      if (c.mode == Ctx::Analog) noteAssign(kept, at), noteAssign(e->index, value);
      ScratchVec<uint32_t> both{addStmt(HStmtKind::Assign, kept, at.v, 0, n).v,
                                addStmt(HStmtKind::Assign, e->index, value.v, 0, n).v};
      return blockOf(both, n);
    }
    c_.diags.report(DiagId::SemaAssignTarget, span(targetNode))
        .arg("expression")
        .arg(text(ast_.mainToken(targetNode)))
        .label("not assignable: a variable, an element of an array or a bit of an integer is (LRM A.6.2)");
    return err();
  }
  if (ast_.kind(targetNode) != NodeKind::Ident) {
    if (ast_.kind(targetNode) != NodeKind::Error)
      c_.diags.report(DiagId::SemaAssignTarget, span(targetNode))
          .arg("expression")
          .arg(text(ast_.mainToken(targetNode)))
          .label("not assignable")
          .help("to drive a branch use a contribution: `V(a,b) <+ ...`");
    return err();
  }
  uint32_t tok = ast_.mainToken(targetNode);
  const Entity* e = scope_.find(sym(tok));
  if (!e) {
    unknownName("variable", tok);
    return err();
  }
  if (e->kind == Entity::Var && !nonBlocking) {
    if (c.function != kNone32 && m_.vars[e->index].function != c.function) {  // LRM 4.7.1
      c_.diags.report(DiagId::SemaFunctionScope, DiagSpan::token(tok))
          .arg("variable")
          .arg(text(tok))
          .label("declared in the module, outside the function");
      return err();
    }
    value = toType(value, m_.vars[e->index].type);
    if (c.mode == Ctx::Analog) noteAssign(e->index, value);
    return isError(value) ? err() : addStmt(HStmtKind::Assign, e->index, value.v, 0, n);
  }
  if (e->kind == Entity::Net && c.mode == Ctx::Digital) {
    const HNet& net = m_.nets[e->index];
    if (net.kind != NetKind::Reg) {
      c_.diags.report(DiagId::SemaDigitalTarget, DiagSpan::token(tok))
          .arg("procedural")
          .arg(text(tok))
          .arg(net.kind == NetKind::Analog ? "analog net" : "wire")
          .label("assigned inside a process")
          .secondary(span(net.node), "declared here")
          .help("declare it with `reg " + str(net.name) + ";`");
      return err();
    }
    value = toInt(value);
    return isError(value)
               ? err()
               : addStmt(nonBlocking ? HStmtKind::SignalAssignNB : HStmtKind::SignalAssign, e->index, value.v, 0, n);
  }
  if (e->kind == Entity::Genvar) {  // LRM 3.5
    c_.diags.report(DiagId::SemaGenvar, DiagSpan::token(tok))
        .arg(text(tok))
        .arg("it is only assigned by the header of the `for` loop that it controls")
        .label("assigned here");
    return err();
  }
  auto d = c_.diags.report(DiagId::SemaAssignTarget, DiagSpan::token(tok));
  d.arg(kindName(e->kind))
      .arg(text(tok))
      .label("cannot be assigned")
      .secondary(DiagSpan::token(e->tok), std::string("declared as a ") + kindName(e->kind) + " here");
  if (e->kind == Entity::Param) d.help("parameters are constants; declare a `real` variable for the computed value");
  if (e->kind == Entity::Net)
    d.help("nets are driven with contributions: " + accessHelp(m_.nets[e->index]) + " followed by `<+`");
  return err();
}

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
    for (uint32_t var : newEvents_) ids.push_back(addStmt(HStmtKind::Assign, var, intImm(0, n).v, 0, n).v);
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
  auto err = [&] {
    return addStmt(HStmtKind::Error, 0, 0, 0, n);
  };
  if (c.mode != Ctx::Analog || c.function != kNone32 || c.eventTok == 0) {
    c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(arrow))
        .arg("an event trigger")
        .arg("an analog block outside an analog event statement (LRM 5.10.4)")
        .help("trigger it from an event control: `@(timer(1n)) -> ev;`");
    return err();
  }
  const Entity* e = ast_.kind(target) == NodeKind::Ident ? scope_.find(sym(ast_.mainToken(target))) : nullptr;
  if (!e || e->kind != Entity::Event) {
    unknownName("event", ast_.mainToken(target));
    return err();
  }
  return addStmt(HStmtKind::Assign, namedEvents_[e->index], intImm(1, n).v, 0, n);
}

// `analog initial statement` (LRM 5.2.1, 8.2): runs before the analog blocks, once per analysis and again when a
// parameter changes (the internal `$analog_initial$` is 1 until the first accepted point after a reset or a new card).
// Several such blocks run concatenated, in source order, before every analog block.
void Analyzer::analogInitial(NodeId n) {
  Ctx c;
  c.initialTok = ast_.mainToken(n) + 1;
  HStmtId body = stmt(ast_.lhsNode(n), c);
  uint32_t x = static_cast<uint32_t>(m_.extra.size());
  m_.extra.push_back(0);
  HExprId first = add(HOp::Call, Type::Integer, static_cast<uint32_t>(Builtin::AnalogInitial), x, n);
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

}  // namespace vams::sema
