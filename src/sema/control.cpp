// Loops, `case`, jumps and analog `disable` (LRM 5.3, 5.8.3, 5.9, 5.11).
//
// A jump sets a hidden flag (an integer the jump assigns 1; `jumpSets_` are those assignments). Every statement
// that follows one that may set a pending flag, up to the jump's target, runs under `if (!flag)`; a loop also
// stops on it. A flag is reset where its target starts (a loop before it, `continue` at each iteration, a named
// block at its entry, `return` at the function's entry) and is resolved (no longer guards anything) once its
// target is built. Plain HIR: the interpreter and compiled code run the same.
#include "analyzer.h"

#include <algorithm>

namespace vams::sema {

// Loops and case statements of an analog block (LRM 5.8.3, 5.9).
HStmtId Analyzer::analogControl(NodeId n, Ctx& c) {
  switch (ast_.kind(n)) {
    case NodeKind::While: return whileLoop(n, c);
    case NodeKind::For: return forLoop(n, c);
    case NodeKind::Repeat: return repeatLoop(n, c);
    default: return caseStmt(n, c);
  }
}

HExprId Analyzer::condition(NodeId n, Ctx& c) {
  const HExprId cond = expr(n, c);
  if (!isError(cond)) numeric(cond);
  return cond;
}

HStmtId Analyzer::whileLoop(NodeId n, Ctx& c) {
  const HExprId cond = condition(ast_.lhsNode(n), c);
  Ctx inner = loopCtx(c, n);
  const LoopBody body = loopBody(ast_.rhsNode(n), inner);
  if (isError(cond)) return errorStmt(n);
  const ScratchVec<uint32_t> loop = jumpLoop(cond, body, kNone32, n);
  return loop.size() == 1 ? HStmtId(loop[0]) : blockOf(loop, n);
}

// for (init; cond; step) body  ==  init; while (cond) begin body; step; end
HStmtId Analyzer::forLoop(NodeId n, Ctx& c) {
  std::span<const uint32_t> parts = ast_.list(n);
  if (parts.size() != 4) return errorStmt(n);
  if (uint32_t g = genvarOf(NodeId(parts[0])); g != kNone32) return genvarLoop(n, g, c);
  const HStmtId init = stmt(NodeId(parts[0]), c);
  const HExprId cond = condition(NodeId(parts[1]), c);
  Ctx inner = loopCtx(c, n);
  const LoopBody body = loopBody(NodeId(parts[3]), inner);
  const HStmtId step = stmt(NodeId(parts[2]), inner);
  if (isError(cond)) return errorStmt(n);
  ScratchVec<uint32_t> loop = jumpLoop(cond, body, step.v, n);
  loop.insert(loop.begin(), init.v);
  return blockOf(loop, n);
}

// repeat (n) body: the count is evaluated once
HStmtId Analyzer::repeatLoop(NodeId n, Ctx& c) {
  const HExprId count = toInt(expr(ast_.lhsNode(n), c));
  Ctx inner = loopCtx(c, n);
  const LoopBody body = loopBody(ast_.rhsNode(n), inner);
  if (isError(count)) return errorStmt(n);
  const uint32_t counter = hiddenVar(Type::Integer, n, c.function);
  auto left = [&] {
    return add(HOp::VarRef, Type::Integer, counter, 0, n);
  };
  const HStmtId init = addStmt(HStmtKind::Assign, counter, count.v, 0, n);
  const HExprId cond = add(HOp::CmpGt, Type::Integer, left().v, intImm(0, n).v, n);
  const HExprId less = add(HOp::Sub, Type::Integer, left().v, intImm(1, n).v, n);
  const HStmtId step = addStmt(HStmtKind::Assign, counter, less.v, 0, n);
  ScratchVec<uint32_t> loop = jumpLoop(cond, body, step.v, n);
  loop.insert(loop.begin(), init.v);
  return blockOf(loop, n);
}

Analyzer::LoopBody Analyzer::loopBody(NodeId body, Ctx& inner) {
  jumps_.push_back(JumpTarget{JumpTarget::Loop, Symbol()});
  LoopBody b;
  b.stmt = stmt(body, inner);
  b.jumps = jumps_.back();
  jumps_.pop_back();
  return b;
}

void Analyzer::pendingJumps(uint32_t s, ScratchVec<uint32_t>& out) const {
  switch (m_.stmts.at<HModule::SKind>(s)) {
    case HStmtKind::Block: {
      uint32_t x = m_.stmts.at<HModule::SA>(s);
      for (uint32_t i = 0; i < m_.extra[x]; ++i) pendingJumps(m_.extra[x + 1 + i], out);
      return;
    }
    case HStmtKind::If:
      pendingJumps(m_.stmts.at<HModule::SB>(s), out);
      if (uint32_t e = m_.stmts.at<HModule::SC>(s); e != kNone32) pendingJumps(e, out);
      return;
    case HStmtKind::While:
    case HStmtKind::Event: pendingJumps(m_.stmts.at<HModule::SB>(s), out); return;
    case HStmtKind::Assign:
      if (jumpSets_.count(s)) {
        uint32_t v = m_.stmts.at<HModule::SA>(s);
        if (!resolvedFlags_.count(v) && std::find(out.begin(), out.end(), v) == out.end()) out.push_back(v);
      }
      return;
    default: return;
  }
}

HExprId Analyzer::anyFlag(const ScratchVec<uint32_t>& flags, NodeId n) {
  HExprId any;
  for (uint32_t f : flags) {
    HExprId r = add(HOp::VarRef, Type::Integer, f, 0, n);
    any = any.valid() ? add(HOp::LogOr, Type::Integer, any.v, r.v, n) : r;
  }
  return any;
}

// The statements of a sequence, each after one that may jump guarded by the flags.
ScratchVec<uint32_t> Analyzer::guardSeq(ScratchVec<uint32_t> ids, NodeId n, uint32_t exclude) {
  if (jumpSets_.empty()) return ids;
  for (size_t i = 0; i + 1 < ids.size(); ++i) {
    ScratchVec<uint32_t> p;
    pendingJumps(ids[i], p);
    std::erase(p, exclude);
    if (p.empty()) continue;
    ScratchVec<uint32_t> rest =
        guardSeq(ScratchVec<uint32_t>(ids.begin() + static_cast<ptrdiff_t>(i) + 1, ids.end()), n, exclude);
    HExprId notAny = add(HOp::LogNot, Type::Integer, anyFlag(p, n).v, 0, n);
    ids.resize(i + 1);
    ids.push_back(addStmt(HStmtKind::If, notAny.v, blockOf(rest, n).v, kNone32, n).v);
    break;
  }
  return ids;
}

HStmtId Analyzer::setFlag(uint32_t flag, int32_t v, NodeId n) {
  HStmtId s = addStmt(HStmtKind::Assign, flag, intImm(v, n).v, 0, n);
  if (v) jumpSets_.insert(s.v);
  return s;
}

// A loop: `while (cond) body` (`step` runs after body unless a break, also after a
// continue). Returns the statements: the flag resets and the loop.
ScratchVec<uint32_t> Analyzer::jumpLoop(HExprId cond, const LoopBody& body, uint32_t step, NodeId n) {
  const uint32_t brk = body.jumps.brk, cont = body.jumps.cont;
  ScratchVec<uint32_t> inner;
  if (cont != kNone32) inner.push_back(setFlag(cont, 0, n).v);
  inner.push_back(body.stmt.v);
  if (step != kNone32) inner.push_back(step);
  inner = guardSeq(inner, n, cont);
  if (brk != kNone32) resolvedFlags_.insert(brk);
  if (cont != kNone32) resolvedFlags_.insert(cont);
  ScratchVec<uint32_t> stops;
  pendingJumps(body.stmt.v, stops);
  if (brk != kNone32) stops.push_back(brk);
  if (!stops.empty())
    cond = add(HOp::LogAnd, Type::Integer, add(HOp::LogNot, Type::Integer, anyFlag(stops, n).v, 0, n).v, cond.v, n);
  ScratchVec<uint32_t> out;
  if (brk != kNone32) out.push_back(setFlag(brk, 0, n).v);
  out.push_back(addStmt(HStmtKind::While, cond.v, inner.size() == 1 ? inner[0] : blockOf(inner, n).v, 0, n).v);
  return out;
}

// `return value;`, `break;`, `continue;` (LRM 5.11)
HStmtId Analyzer::jumpStmt(NodeId n, Ctx& c) {
  const uint32_t tok = ast_.mainToken(n);
  const std::string_view keyword = text(tok);
  if (c.mode != Ctx::Analog) return jumpError(n, "a digital process", nullptr);
  if (keyword == "return") return returnStmt(n, c);
  auto isLoop = [](const JumpTarget& t) {
    return t.kind == JumpTarget::Loop || t.kind == JumpTarget::GenLoop;
  };
  const auto loop = std::find_if(jumps_.rbegin(), jumps_.rend(), isLoop);  // the innermost
  if (loop == jumps_.rend())
    return jumpError(n, "code outside a loop",
                     "the continue and break statements can only be used in a loop (LRM 5.11)");
  if (loop->kind == JumpTarget::GenLoop)
    return jumpError(n, "an analog for loop (a loop over a genvar)",
                     "the continue and break statements cannot be used inside an analog for loop (LRM 5.11)");
  uint32_t& flag = keyword == "break" ? loop->brk : loop->cont;
  if (flag == kNone32) flag = hiddenVar(Type::Integer, n, c.function);
  return setFlag(flag, 1, n);
}

HStmtId Analyzer::jumpError(NodeId n, const char* where, const char* note) {
  const uint32_t tok = ast_.mainToken(n);
  auto d = c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(tok));
  d.arg("a `" + std::string(text(tok)) + "` statement").arg(where);
  if (note) d.note(note);
  return errorStmt(n);
}

HStmtId Analyzer::returnStmt(NodeId n, Ctx& c) {
  if (c.function == kNone32 || jumps_.empty() || jumps_.front().kind != JumpTarget::Function) {
    jumpError(n, "an analog block", "`return` ends an analog function (LRM 5.11)");
    if (ast_.lhs(n)) expr(ast_.lhsNode(n), c);
    return errorStmt(n);
  }
  const HFunction& f = m_.functions[c.function];
  if (!ast_.lhs(n)) {
    c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(ast_.mainToken(n)))
        .arg("a `return` without a value")
        .arg("analog function `" + str(f.name) + "`")
        .note(
            "in a function returning a value, the return statement shall have an expression of the correct type "
            "(LRM 5.11)");
    return errorStmt(n);
  }
  HExprId v = expr(ast_.lhsNode(n), c);
  if (isError(v)) return errorStmt(n);
  if ((f.type == Type::String) != (m_.type(v) == Type::String)) {
    c_.diags.report(DiagId::SemaTypeMismatch, span(ast_.lhsNode(n)))
        .arg(aType(f.type))
        .arg(aType(m_.type(v)))
        .label("the value `return` gives analog function `" + str(f.name) + "`");
    return errorStmt(n);
  }
  v = toType(v, f.type);
  if (isError(v) || f.result == kNone32) return errorStmt(n);
  uint32_t& flag = jumps_.front().flag;
  if (flag == kNone32) flag = hiddenVar(Type::Integer, n, c.function);
  return blockOf({addStmt(HStmtKind::Assign, f.result, v.v, 0, n).v, setFlag(flag, 1, n).v}, n);
}

HStmtId Analyzer::disableStmt(NodeId n, Ctx& c) {
  uint32_t tok = ast_.mainToken(n);
  if (c.mode != Ctx::Analog) {
    unimplemented(n);
    return errorStmt(n);
  }
  if (c.eventTok == 0) {  // LRM A.6.4: disable is an analog_event_statement only
    c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(tok))
        .arg("a `disable` statement")
        .arg("an analog statement that is not event-controlled")
        .note(
            "in analog behaviour `disable` is only an event-controlled statement: `@(event) disable name;` (LRM "
            "A.6.4)");
    return errorStmt(n);
  }
  NodeId target = unwrap(ast_.lhsNode(n));
  Symbol name = ast_.kind(target) == NodeKind::Ident ? sym(ast_.mainToken(target)) : Symbol();
  for (size_t i = jumps_.size(); name.valid() && i-- > 0;)
    if (jumps_[i].kind == JumpTarget::Block && jumps_[i].name == name) {
      if (jumps_[i].flag == kNone32) jumps_[i].flag = hiddenVar(Type::Integer, n, c.function);
      return setFlag(jumps_[i].flag, 1, n);
    }
  c_.diags.report(DiagId::SemaWrongContext, span(target))
      .arg("`disable` of something that names no enclosing named block")
      .arg("analog behaviour")
      .note("`disable` names a named block (`begin : name`) that contains it (LRM 5.3, IEEE 1364-2005 10.3)");
  return errorStmt(n);
}

// The body of a loop runs a number of times only known at run time: it is conditional
// code as far as analog operators and event controls are concerned (LRM 5.8.1).
Ctx Analyzer::loopCtx(const Ctx& c, NodeId n) {
  Ctx inner = c;
  ++inner.condDepth;
  inner.condTok = ast_.mainToken(n);
  inner.loopTok = ast_.mainToken(n);
  return inner;
}

// case (selector) e1, e2: s1  ...  default: sN endcase (LRM 5.8.3): the items are
// compared in the order given and the first match runs. It becomes: the selector
// into a temporary, then a chain of `if`s.
HStmtId Analyzer::caseStmt(NodeId n, Ctx& c) {
  std::span<const uint32_t> parts = ast_.list(n);
  const uint32_t caseTok = ast_.mainToken(n);
  const TK caseKind = c_.ts.kind(caseTok);
  if (caseKind != TK::KwCase && c_.language == Language::VerilogA) {  // LRM C.7
    c_.diags.report(DiagId::ParseNotInLanguage, DiagSpan::token(caseTok))
        .arg("`" + std::string(text(caseTok)) + "`")
        .arg("Verilog-A")
        .label("write `case` (LRM C.7)");
    return errorStmt(n);
  }
  // casex, casez: Verilog-AMS (Annex C)
  if ((caseKind != TK::KwCase && c_.language != Language::VerilogAMS) || parts.empty()) {
    unimplemented(n);
    return errorStmt(n);
  }
  if (c_.language == Language::VerilogAMS && fourStateCase(parts, caseKind)) return planesCase(n, caseKind, c);
  CaseSelector selector{n, caseKind, expr(NodeId(parts[0]), c)};
  selector.bad = isError(selector.e);
  ScratchVec<uint32_t> all;
  if (!selector.bad) selector.read = kept(selector.e, all, n, c.function);
  // The arms run if the selector and the labels before them say so (LRM 4.5.15).
  Ctx arms = c;
  conditionedBy(selector.e, caseTok, arms);
  struct Arm {
    HExprId cond;
    NodeId body;
  };
  ScratchVec<Arm> matches;
  NodeId fallback;
  for (uint32_t it : parts.subspan(1)) {
    const NodeId item = unwrap(NodeId(it));
    if (ast_.kind(item) == NodeKind::CaseDefault) {
      if (fallback.valid()) {  // LRM 5.8.3: at most one default
        c_.diags.report(DiagId::SemaCaseDefault, span(item)).label("a second `default`");
        selector.bad = true;
      }
      fallback = ast_.lhsNode(item);
      continue;
    }
    std::span<const uint32_t> labels =
        ast_.kind(item) == NodeKind::CaseItem ? ast_.list(item) : std::span<const uint32_t>();
    if (labels.empty()) continue;
    HExprId cond;
    for (uint32_t label : labels.first(labels.size() - 1))
      if (const HExprId match = caseLabel(NodeId(label), selector, c, arms); !isError(match))
        cond = cond.valid() ? add(HOp::LogOr, Type::Integer, cond.v, match.v, NodeId(label)) : match;
    matches.push_back(Arm{cond, NodeId(labels.back())});
  }
  ScratchVec<HStmtId> bodies;
  ScratchVec<size_t> nets;  // ownNets_ before each body
  for (const Arm& arm : matches) nets.push_back(ownNets_.size()), bodies.push_back(stmt(arm.body, arms));
  nets.push_back(ownNets_.size());
  uint32_t chain = fallback.valid() ? stmt(fallback, arms).v : kNone32;
  if (selector.bad) return errorStmt(n);
  for (size_t i = matches.size(); i-- > 0;)  // from the last one: each `if` is the `else` of the one before
    if (matches[i].cond.valid())
      chain = addStmt(HStmtKind::If, matches[i].cond.v, armWithoutNets(bodies[i].v, nets[i + 1], ownNets_.size(), n),
                      armWithoutNets(chain, nets[i], nets[i + 1], n), n)
                  .v;
  if (chain != kNone32) all.push_back(chain);
  return blockOf(all, n);
}

// Whether the selector matches one label; an error expression if either is wrong (`selector.bad` is set).
HExprId Analyzer::caseLabel(NodeId label, CaseSelector& selector, Ctx& c, Ctx& arms) {
  const NodeId n = selector.node;
  LiteralBits bits;
  if (selector.keyword == TK::KwCase || !wildcardLabel(label, selector.keyword == TK::KwCasex, bits)) {
    const HExprId e = expr(label, c);
    const HExprId match = selector.bad ? errorExpr(n) : equal(selector.read, e, label);
    selector.bad = selector.bad || isError(match);
    if (!isError(e) && !isConstant(e)) conditionedBy(e, ast_.mainToken(n), arms);
    return match;
  }
  if (!selector.bad && !integral(selector.e)) {  // don't-care bits: IEEE 1364-2005 9.5.1
    c_.diags.report(DiagId::SemaTypeMismatch, span(NodeId(ast_.list(n)[0])))
        .arg("an integer")
        .arg(aType(m_.type(selector.e)))
        .label("the selector of a casex/casez with don't-care labels");
    selector.bad = true;
  }
  if (selector.bad) return errorExpr(n);
  // The bits that are compared, those beyond the label's width too, and theirs.
  const uint32_t own = widthOf(shapeOf(selector.e));
  const uint32_t width = std::max(own, bits.width) <= 32 ? 32 : std::max({own, bits.width, 64u});
  ScratchVec<uint32_t> care((width + 31) / 32, ~uint32_t(0));
  if (width % 32) care.back() = lowMask(width % 32);
  for (size_t k = 0; k < bits.ones.size(); ++k) care[k] &= ~bits.unknown[k], bits.ones[k] &= ~bits.unknown[k];
  return planeOp(TK::EqEq, planeOp(TK::Amp, selector.read, bitsConst(care, width, n), label),
                 bitsConst(bits.ones, width, n), label);
}

void Analyzer::genvarDecl(NodeId n) {
  for (uint32_t id : ast_.list(n)) {
    if (ast_.kind(NodeId(id)) != NodeKind::Ident) continue;
    const uint32_t tok = ast_.mainToken(NodeId(id));
    if (declare(sym(tok), Entity{Entity::Genvar, static_cast<uint32_t>(genvars_.size()), tok}, "genvar"))
      genvars_.push_back(Genvar{sym(tok), false, 0});
  }
}

// The genvar an assignment `g = ...` assigns, or kNone32.
uint32_t Analyzer::genvarOf(NodeId assign) const {
  assign = unwrap(assign);
  if (ast_.kind(assign) != NodeKind::Assign) return kNone32;
  NodeId target = unwrap(ast_.lhsNode(assign));
  if (ast_.kind(target) != NodeKind::Ident) return kNone32;
  const Entity* e = scope_.find(sym(ast_.mainToken(target)));
  return e && e->kind == Entity::Genvar ? e->index : kNone32;
}

// A constant integer with the genvars bound as they are (false after a diagnostic).
bool Analyzer::genvarValue(NodeId n, int64_t& out) {
  Ctx cc = constantCtx();
  HExprId e = toInt(expr(n, cc));
  ConstValue v;
  if (!constValue(e, v)) return false;
  out = v.i;
  return true;
}

// for (g = a; cond; g = step) body, g a genvar: the loop is unrolled here, the body
// analysed once per value of g with g a constant, so analog operators and contributions
// may be inside it and g may index nets.
HStmtId Analyzer::genvarLoop(NodeId n, uint32_t g, Ctx& c) {
  std::span<const uint32_t> parts = ast_.list(n);
  NodeId init = unwrap(NodeId(parts[0])), cond(parts[1]), step = unwrap(NodeId(parts[2])), body(parts[3]);
  if (genvars_[g].bound) {
    c_.diags.report(DiagId::SemaGenvar, span(init))
        .arg(str(genvars_[g].name))
        .arg("it already controls an enclosing loop")
        .label("controls this loop too");
    return errorStmt(n);
  }
  if (genvarOf(step) != g) {
    c_.diags.report(DiagId::SemaGenvar, span(step))
        .arg(str(genvars_[g].name))
        .arg("the step of its loop assigns it")
        .label("the step assigns something else");
    return errorStmt(n);
  }
  int64_t value;
  if (!genvarValue(ast_.rhsNode(init), value)) return errorStmt(n);
  ScratchVec<uint32_t> ids;
  Genvar& gv = genvars_[g];
  gv.bound = true;
  bool ok = true;
  const uint32_t errorsBefore = c_.diags.errorCount();
  jumps_.push_back(JumpTarget{JumpTarget::GenLoop, Symbol()});
  for (int iterations = 0;; ++iterations) {
    gv.value = value;
    int64_t more;
    if (!genvarValue(cond, more)) {
      ok = false;
      break;
    }
    if (!more) break;
    if (iterations == 65536) {
      c_.diags.report(DiagId::SemaGenvar, span(n))
          .arg(str(gv.name))
          .arg("its loop runs more than 65536 times")
          .label("too many iterations");
      ok = false;
      break;
    }
    ids.push_back(stmt(body, c).v);
    if (c_.diags.errorCount() != errorsBefore) {  // the next round would report them again
      ok = false;
      break;
    }
    int64_t next;
    if (!genvarValue(ast_.rhsNode(step), next)) {
      ok = false;
      break;
    }
    value = next;
  }
  genvars_[g].bound = false;
  jumps_.pop_back();
  return ok ? blockOf(guardSeq(std::move(ids), n), n) : errorStmt(n);
}

}  // namespace vams::sema
