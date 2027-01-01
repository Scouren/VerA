// Constant evaluation: the hooks of ExprEval for elaboration, and constant functions
// (IEEE 1364-2005 10.4.5), interpreted on the syntax tree. A constant function reads and
// writes only its own declarations; its system task calls are ignored; it has no timing
// controls, no non-blocking assignments and calls no tasks.
#include <cmath>

#include "vams/base/stack_limit.h"
#include "vams/elab/elaborator.h"
#include "vams/elab/eval.h"
#include "vams/lex/lexer.h"
#include "vams/sema/sema.h"

namespace vams::elab {

using TK = TokenKind;

namespace {
enum Mode : int { kSelf, kCond, kRhs, kLhs };
constexpr uint64_t kStepBudget = 50'000'000;
constexpr size_t kMaxDepth = 1000;
}  // namespace

ConstEval::ConstEval(Elaborator& el) : ExprEval(el.design), el_(el) {}

void ConstEval::fail(uint32_t node, const std::string& why) {
  if (failed) return;
  failed = true;
  std::string name =
      frames_.empty() ? std::string("function") : std::string(el_.symText(el_.routines[frames_.back().routine].name));
  el_.err(DiagId::DigBadCall, node ? node : callNode_).arg(name).arg(why);
}

void ConstEval::modulusByZero(const Expr& e) {
  if (failed) return;
  failed = true;
  el_.err(DiagId::ConstDivByZero, e.node ? e.node : callNode_)
      .label("the second operand of `%` (Verilog-AMS LRM 4.2.4)");
}

ConstEval::Slot* ConstEval::slotOf(uint32_t obj, uint32_t node) {
  if (frames_.empty()) {
    fail(node, "a net or a variable has no value at compile time");
    return nullptr;
  }
  Frame& f = frames_.back();
  if (auto it = f.vars.find(obj); it != f.vars.end()) return &it->second;
  // A declaration of the function (or of a block inside it) gets its storage on first use.
  uint32_t fs = el_.routines[f.routine].scope;
  bool local = false;
  for (uint32_t s = el_.objects[obj].scope; s != kNone32; s = el_.scopes[s].parent)
    if (s == fs) {
      local = true;
      break;
    }
  if (!local) {
    fail(node, "a constant function reads or writes only its own declarations; `" +
                   std::string(el_.symText(el_.objects[obj].name)) +
                   "` is declared outside it (IEEE 1364-2005 10.4.5)");
    return nullptr;
  }
  const Decl& d = el_.objects[obj];
  Slot s;
  if (d.kind == ObjKind::Real)
    s.reals.assign(d.count, 0.0);
  else
    s.vals.assign(d.count, d.kind == ObjKind::Event ? LogicVec(32, 0) : LogicVec::filled(d.width, Bit::X));
  return &f.vars.emplace(obj, std::move(s)).first->second;
}

LogicVec ConstEval::readObject(uint32_t obj, uint32_t elem) {
  Slot* s = slotOf(obj, 0);
  if (!s || elem >= s->vals.size()) return LogicVec::filled(el_.objects[obj].width, Bit::X);
  return s->vals[elem];
}

double ConstEval::readReal(uint32_t obj, uint32_t elem) {
  Slot* s = slotOf(obj, 0);
  if (!s || elem >= s->reals.size()) return 0.0;
  return s->reals[elem];
}

Value ConstEval::callSystem(uint32_t expr) {
  const Expr e = d_.exprs[expr];
  Value v;
  if (pureSysCall(e, v)) return v;
  if (!failed) {
    failed = true;
    el_.err(DiagId::ConstNotConstant, e.node)
        .arg("a call of `" + std::string(kSysTable[e.a].name) + "`")
        .label("not a constant system function (IEEE 1364-2005 5.2, 10.4.5)");
  }
  v.v = LogicVec::filled(std::max<uint32_t>(e.width, 1), Bit::X);
  return v;
}

Value ConstEval::callFunction(const Expr& e) {
  const Routine& r = el_.routines[e.a];
  const Decl* result = r.result != kNone32 ? &el_.objects[r.result] : nullptr;
  Value out;
  out.isReal = result && result->kind == ObjKind::Real;
  if (!out.isReal) out.v = LogicVec::filled(result ? result->width : 1, Bit::X);
  if (failed) return out;
  if (!frames_.empty() && el_.kind(el_.unwrap(e.node)) == NodeKind::HierCall) {
    fail(e.node, "a constant function has no hierarchical reference (IEEE 1364-2005 10.4.5)");
    return out;
  }
  uint32_t savedCall = callNode_;
  callNode_ = e.node;
  if (frames_.size() >= kMaxDepth || stackNearlyGone()) {
    fail(e.node, "the constant function recursed " + (frames_.size() >= kMaxDepth
                                                          ? "more than " + std::to_string(kMaxDepth) + " levels deep"
                                                          : "until its calls took all the stack there is"));
    callNode_ = savedCall;
    return out;
  }
  // The arguments, in the caller's frame.
  uint32_t n = d_.extra[e.b];
  std::vector<Value> args(n);
  for (uint32_t i = 0; i < n; ++i) args[i] = eval(d_.extra[e.b + 1 + i]);
  frames_.push_back(Frame{e.a, {}});
  for (uint32_t i = 0; i < n && i < r.ports.size() && !failed; ++i) {
    const Decl& p = el_.objects[r.ports[i]];
    Slot* s = slotOf(r.ports[i], e.node);
    if (!s) break;
    if (p.kind == ObjKind::Real)
      s->reals[0] = args[i].isReal ? args[i].r : lv::toReal(args[i].v, true);
    else
      s->vals[0] = args[i].isReal ? lv::fromReal(args[i].r, p.width) : lv::resize(args[i].v, p.width, false);
  }
  std::span<const uint32_t> children = el_.ast.list(NodeId(r.node));
  if (!failed && !children.empty()) {
    Flow f = exec(r.scope, children.back());
    if (f == Flow::Disable && disableTarget_ == r.scope) f = Flow::Normal;
  }
  if (!failed && result) {
    Slot* s = slotOf(r.result, e.node);
    if (s) {
      if (out.isReal)
        out.r = s->reals[0];
      else
        out.v = s->vals[0];
    }
  }
  frames_.pop_back();
  callNode_ = savedCall;
  return out;
}

// A bound expression of the body, bound once per scope, node and context.
uint32_t ConstEval::bound(uint32_t scope, uint32_t node, uint32_t ctxWidth, bool ctxReal, int mode) {
  auto key = std::make_tuple(scope, node, ctxWidth | (ctxReal ? 0x8000'0000u : 0), mode);
  if (auto it = cache_.find(key); it != cache_.end()) return it->second;
  uint32_t before = el_.sink().errorCount();
  uint32_t e = 0;
  switch (mode) {
    case kSelf: e = el_.bindExpr(scope, node, 0, false); break;
    case kCond: e = el_.bindCondition(scope, node); break;
    case kRhs: e = el_.bindAssignRhs(scope, node, ctxWidth, ctxReal); break;
    default: e = el_.bindSelf(scope, node, false); break;
  }
  if (el_.sink().errorCount() != before) {
    failed = true;  // reported by the binder; not cached, so a later evaluation reports it again
    return e;
  }
  cache_.emplace(key, e);
  return e;
}

// The expressions of a case statement, bound together: the selector, then those of the items in order.
const std::vector<uint32_t>& ConstEval::boundCase(uint32_t scope, uint32_t node) {
  auto [at, fresh] = cases_.try_emplace(std::pair(scope, node));
  if (!fresh) return at->second;
  const uint32_t before = el_.sink().errorCount();
  at->second = el_.bindCase(scope, node, false);
  if (el_.sink().errorCount() != before) {
    failed = true;  // reported by the binder; not kept, so a later evaluation reports it again
    cases_.erase(at);
    static const std::vector<uint32_t> none;
    return none;
  }
  return at->second;
}

uint32_t ConstEval::lhsWidth(uint32_t scope, uint32_t lhs, bool& isReal) {
  uint32_t e = bound(scope, lhs, 0, false, kLhs);
  isReal = d_.exprs[e].isReal();
  return d_.exprs[e].width;
}

ConstEval::Flow ConstEval::assign(uint32_t scope, uint32_t lhs, uint32_t rhs) {
  if (el_.kind(el_.unwrap(rhs)) == NodeKind::IntraAssign) {
    fail(rhs, "a function cannot contain a timing control (IEEE 1364-2005 10.4.4)");
    return Flow::Fail;
  }
  bool real = false;
  uint32_t w = lhsWidth(scope, lhs, real);
  if (failed) return Flow::Fail;
  uint32_t e = bound(scope, rhs, w, real, kRhs);
  if (failed) return Flow::Fail;
  Value v = eval(e);
  if (failed) return Flow::Fail;
  return writeLhs(scope, lhs, v) ? Flow::Normal : Flow::Fail;
}

bool ConstEval::writeLhs(uint32_t scope, uint32_t lhs, const Value& v) {
  lhs = el_.unwrap(lhs);
  if (el_.kind(lhs) == NodeKind::Concat) {
    // The rightmost target takes the least significant bits (9.2).
    std::span<const uint32_t> parts = el_.ast.list(NodeId(lhs));
    bool real = false;
    uint32_t total = lhsWidth(scope, lhs, real);
    LogicVec whole = v.isReal ? lv::fromReal(v.r, total) : lv::resize(v.v, total, false);
    int64_t pos = 0;
    for (size_t i = parts.size(); i-- > 0;) {
      uint32_t w = lhsWidth(scope, parts[i], real);
      Value part;
      part.v = lv::select(whole, pos, w);
      if (!writeLhs(scope, parts[i], part)) return false;
      pos += w;
    }
    return true;
  }
  uint32_t rangeNode = 0, base = lhs;
  if (el_.kind(base) == NodeKind::RangeSelect) {
    rangeNode = base;
    base = el_.unwrap(el_.ast.lhs(NodeId(base)));
  }
  std::vector<Elaborator::PathComp> comps;
  el_.flattenPath(base, comps);
  size_t used = 0;
  Entity ent = comps.empty() || comps[0].isIndex ? Entity{} : el_.resolvePath(scope, comps, used, nullptr);
  if (ent.kind != Entity::Object) {
    fail(lhs, "the target of an assignment in a constant function is one of its own variables (IEEE 1364-2005 10.4.5)");
    return false;
  }
  Slot* s = slotOf(ent.id, lhs);
  if (!s) return false;
  const Decl& d = el_.objects[ent.id];
  // Array element.
  uint32_t elem = 0;
  size_t at = used;
  for (size_t i = 0; i < d.dims.size(); ++i, ++at) {
    if (at >= comps.size() || !comps[at].isIndex) {
      fail(lhs, "an array is assigned element by element (IEEE 1364-2005 4.9.3)");
      return false;
    }
    int64_t ix = 0;
    uint32_t e = bound(scope, comps[at].node, 0, false, kSelf);
    if (failed) return false;
    if (!evalInt(e, ix)) return true;  // an x index: no write (5.2.2)
    int64_t off = d.dims[i].offset(ix);
    if (off < 0) return true;
    elem = elem * d.dims[i].size() + (d.dims[i].size() - 1 - static_cast<uint32_t>(off));
  }
  if (d.kind == ObjKind::Real) {
    if (at < comps.size() || rangeNode) {
      fail(lhs, "a real has no bits to select (IEEE 1364-2005 4.8.1)");
      return false;
    }
    s->reals[elem] = v.isReal ? v.r : lv::toReal(v.v, true);
    return true;
  }
  LogicVec& target = s->vals[elem];
  bool hasRange = d.hasRange || (d.kind == ObjKind::Var && d.var != VarType::Reg);
  if (at < comps.size()) {  // a bit-select
    int64_t ix = 0;
    uint32_t e = bound(scope, comps[at].node, 0, false, kSelf);
    if (failed) return false;
    if (!hasRange) {
      fail(lhs, "a scalar has no bit-select (IEEE 1364-2005 5.2.1)");
      return false;
    }
    if (!evalInt(e, ix) || d.range.offset(ix) < 0) return true;
    target.setBit(static_cast<uint32_t>(d.range.offset(ix)), v.isReal ? lv::fromReal(v.r, 1).bit(0) : v.v.bit(0));
    return true;
  }
  if (rangeNode) {
    TK op = el_.tokKind(el_.ast.mainToken(NodeId(rangeNode)));
    uint32_t pair = el_.ast.rhs(NodeId(rangeNode));
    uint32_t first = el_.ast.extra[pair], second = el_.ast.extra[pair + 1];
    int64_t lo = 0, w = 0;
    if (op == TK::Colon) {
      int64_t msb = 0, lsb = 0;
      if (!el_.constInt(scope, first, msb, "a part-select bound") ||
          !el_.constInt(scope, second, lsb, "a part-select bound")) {
        failed = true;
        return false;
      }
      lo = d.range.partLow(lsb);
      w = static_cast<int64_t>(std::min<I128>((msb > lsb ? (I128)msb - lsb : (I128)lsb - msb) + 1, 1 << 26));
    } else {
      if (!el_.constInt(scope, second, w, "the width of an indexed part-select")) {
        failed = true;
        return false;
      }
      int64_t ix = 0;
      uint32_t e = bound(scope, first, 0, false, kSelf);
      if (failed) return false;
      if (!evalInt(e, ix)) return true;
      lo = w > 0 && w <= (1 << 26) ? d.range.indexedLow(ix, static_cast<uint32_t>(w), op == TK::MinusColon) : 0;
    }
    if (w <= 0) return true;
    LogicVec part =
        v.isReal ? lv::fromReal(v.r, static_cast<uint32_t>(w)) : lv::resize(v.v, static_cast<uint32_t>(w), false);
    lv::assignPart(target, lo, part);
    return true;
  }
  target = v.isReal ? lv::fromReal(v.r, d.width) : lv::resize(v.v, d.width, false);
  return true;
}

ConstEval::Flow ConstEval::exec(uint32_t scope, uint32_t stmt) {
  if (stmt == 0 || failed) return failed ? Flow::Fail : Flow::Normal;
  if (++steps_ > kStepBudget) {
    fail(stmt, "the constant function does not finish within " + std::to_string(kStepBudget) + " steps");
    return Flow::Fail;
  }
  stmt = el_.unwrap(stmt);
  const Ast& ast = el_.ast;
  NodeId id(stmt);
  auto loopBody = [&](uint32_t body) -> int {  // 0 go on, 1 leave the loop normally, 2 propagate
    Flow f = exec(scope, body);
    if (f == Flow::Normal) return 0;
    return 2;
  };
  switch (el_.kind(stmt)) {
    case NodeKind::Block:
    case NodeKind::ParBlock: {
      if (el_.kind(stmt) == NodeKind::ParBlock) {
        fail(stmt, "a function cannot contain a fork-join block (IEEE 1364-2005 10.4.4)");
        return Flow::Fail;
      }
      uint32_t inner = scope;
      if (auto it = el_.blockScopes.find((uint64_t(scope) << 32) | stmt); it != el_.blockScopes.end())
        inner = it->second;
      for (uint32_t c : ast.list(id)) {
        NodeKind ck = el_.kind(el_.unwrap(c));
        if (ck == NodeKind::Label || ck == NodeKind::WireDecl || ck == NodeKind::VarDecl || ck == NodeKind::EventDecl ||
            ck == NodeKind::ParamGroup)
          continue;
        Flow f = exec(inner, c);
        if (f == Flow::Disable && disableTarget_ == inner && inner != scope) return Flow::Normal;
        if (f != Flow::Normal) return f;
      }
      return Flow::Normal;
    }
    case NodeKind::Assign: return assign(scope, ast.lhs(id), ast.rhs(id));
    case NodeKind::If:
    case NodeKind::IfElse: {
      uint32_t c = bound(scope, ast.lhs(id), 0, false, kCond);
      if (failed) return Flow::Fail;
      bool taken = evalCond(c) == Bit::One;
      if (failed) return Flow::Fail;
      if (el_.kind(stmt) == NodeKind::If) return taken ? exec(scope, ast.rhs(id)) : Flow::Normal;
      uint32_t pair = ast.rhs(id);
      return exec(scope, ast.extra[pair + (taken ? 0 : 1)]);
    }
    case NodeKind::Case: {
      std::span<const uint32_t> items = ast.list(id);
      if (items.empty()) return Flow::Normal;
      TK how = el_.tokKind(ast.mainToken(id));
      const std::vector<uint32_t>& exprs = boundCase(scope, stmt);
      if (failed) return Flow::Fail;
      const Value selector = eval(exprs[0]);
      size_t next = 1;
      uint32_t otherwise = 0;
      for (uint32_t item : items.subspan(1)) {
        if (el_.kind(item) == NodeKind::CaseDefault) otherwise = ast.lhs(NodeId(item));
        if (el_.kind(item) != NodeKind::CaseItem) continue;
        std::span<const uint32_t> parts = ast.list(NodeId(item));
        for (size_t k = 0; k + 1 < parts.size(); ++k) {
          const Value value = eval(exprs[next++]);
          if (failed) return Flow::Fail;
          bool match;
          if (selector.isReal)
            match = selector.r == value.r;
          else if (how == TK::KwCase)
            match = lv::caseEq(selector.v, value.v);
          else
            match = lv::caseMatch(selector.v, value.v, true, how == TK::KwCasex);
          if (match) return exec(scope, parts.back());
        }
      }
      return failed ? Flow::Fail : exec(scope, otherwise);
    }
    case NodeKind::For: {
      std::span<const uint32_t> parts = ast.list(id);
      if (parts.size() != 4) return Flow::Normal;
      Flow f = exec(scope, parts[0]);
      if (f != Flow::Normal) return f;
      for (;;) {
        uint32_t c = bound(scope, parts[1], 0, false, kCond);
        if (failed) return Flow::Fail;
        if (evalCond(c) != Bit::One) return failed ? Flow::Fail : Flow::Normal;
        int r = loopBody(parts[3]);
        if (r == 2) return failed ? Flow::Fail : Flow::Disable;
        f = exec(scope, parts[2]);
        if (f != Flow::Normal) return f;
      }
    }
    case NodeKind::While:
      for (;;) {
        uint32_t c = bound(scope, ast.lhs(id), 0, false, kCond);
        if (failed) return Flow::Fail;
        if (evalCond(c) != Bit::One) return failed ? Flow::Fail : Flow::Normal;
        if (loopBody(ast.rhs(id)) == 2) return failed ? Flow::Fail : Flow::Disable;
      }
    case NodeKind::Repeat: {
      uint32_t c = bound(scope, ast.lhs(id), 0, false, kSelf);
      if (failed) return Flow::Fail;
      int64_t n = 0;
      if (!evalInt(c, n)) n = 0;  // an x or z count: no iteration (9.6)
      for (int64_t i = 0; i < n; ++i)
        if (loopBody(ast.rhs(id)) == 2) return failed ? Flow::Fail : Flow::Disable;
      return failed ? Flow::Fail : Flow::Normal;
    }
    case NodeKind::Forever:
      for (;;)
        if (loopBody(ast.lhs(id)) == 2) return failed ? Flow::Fail : Flow::Disable;
    case NodeKind::Disable: {
      uint32_t found = kNone32;
      Entity e = el_.lookupHier(scope, ast.lhs(id), &found, true);
      if (e.kind == Entity::Scope)
        disableTarget_ = e.id;
      else if (e.kind == Entity::Function)
        disableTarget_ = el_.routines[e.id].scope;
      else {
        fail(stmt, "a constant function can disable only itself or its own named blocks (IEEE 1364-2005 10.4.5)");
        return Flow::Fail;
      }
      return Flow::Disable;
    }
    case NodeKind::TaskEnable: {
      uint32_t call = el_.unwrap(ast.lhs(id));
      if (el_.kind(call) == NodeKind::Call && el_.tokKind(ast.mainToken(NodeId(call))) == TK::SystemIdentifier)
        return Flow::Normal;  // ignored (10.4.5)
      fail(stmt, "a function cannot enable a task (IEEE 1364-2005 10.4.4)");
      return Flow::Fail;
    }
    case NodeKind::NonBlockingAssign:
      fail(stmt, "a constant function cannot contain a non-blocking assignment (IEEE 1364-2005 10.4.5)");
      return Flow::Fail;
    case NodeKind::Error: failed = true; return Flow::Fail;
    default: fail(stmt, "a function cannot contain this statement (IEEE 1364-2005 10.4.4)"); return Flow::Fail;
  }
}

}  // namespace vams::elab
