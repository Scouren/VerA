// Digital elaboration, part 3: behaviour. Statements become flat instruction lists (one
// per process, task and function) that the kernel interprets and can suspend at any
// timing control; continuous assignments, primitives and port connections become drivers
// of nets (IEEE 1364-2005 clauses 6, 7, 9, 10 and 12.3).
#include <algorithm>

#include "digital_sim.h"

namespace vams::dig {

uint32_t Sim::readExpr(uint32_t obj, uint32_t node) {
  const Object& o = objects[obj];
  Expr e;
  e.op = EOp::Read;
  e.a = obj;
  e.node = node;
  e.width = o.kind == ObjKind::Event ? 32 : o.width;
  e.flags = static_cast<uint8_t>((o.isSigned ? EF_Signed : 0) | (o.kind == ObjKind::Real ? (EF_Real | EF_Signed) : 0));
  return addExpr(e);
}

// The delays of a Delay node as bound expressions; returns how many there are.
uint32_t Sim::delayExprs(uint32_t scope, uint32_t delayNode, uint32_t out[3], bool structural) {
  uint32_t n = 0;
  for (uint32_t d : ast.list(NodeId(delayNode))) {
    if (n == 3) {
      err(DiagId::DigNotAllowed, d).arg("a fourth delay value").arg("here: a delay has at most three values (IEEE 1364-2005 7.14)");
      break;
    }
    uint32_t e = noString(bindSelf(scope, d, false), "as a number");
    out[n] = exprs[e].isReal() ? e : finish(e);
    if (vpiOn && kind(unwrap(d)) == NodeKind::MinTypMax) mtmDelays[out[n]] = {scope, unwrap(d)};   // VPI hook: vpi_get_delays with mtm_flag
    ++n;
  }
  // Annex D.3 to D.6: gates, continuous assignments and nets of the module.
  const uint32_t module = moduleOfScope(scope);
  const uint8_t mode = structural ? scopes[module].delayMode : 0;
  if (mode == 4 || (mode == 1 && hasPaths(module))) {
    n = 0;
  } else if (mode == 3) {   // one simulation time unit, unless the delay is 0
    for (uint32_t i = 0; i < n; ++i) {
      if (isConstExpr(out[i])) {
        Value v = constEval->eval(out[i]);
        if (v.isReal ? delayTicks(v.r, scope) == 0 : v.v.hasUnknown() || v.v.isZero()) continue;
      }
      out[i] = addRealConst(kOneTick, exprs[out[i]].node);
    }
  }
  return n;
}

// ---- items bound in phase 2 -----------------------------------------------------------------------
void Sim::bindItem(uint32_t scope, uint32_t node) {
  switch (kind(node)) {
    case NodeKind::InitialBlock:
    case NodeKind::AlwaysBlock:
      compileProcess(scope, node);
      break;
    case NodeKind::ContinuousAssign:
      bindContAssign(scope, node, 0, 0);
      break;
    case NodeKind::AssignGroup: {
      uint32_t strength = 0, delay = 0;
      for (uint32_t c : ast.list(NodeId(node))) {
        if (kind(c) == NodeKind::Strength) {
          strength = c;
          if (!checkDriveStrength(c, false)) return;
        } else if (kind(c) == NodeKind::Delay) delay = c;
        else if (kind(c) == NodeKind::ContinuousAssign) bindContAssign(scope, c, strength, delay);
      }
      break;
    }
    case NodeKind::GateInst:
      bindGate(scope, node);
      break;
    case NodeKind::SpecifyBlock:
      bindSpecify(scope, node);
      break;
    default:
      break;
  }
}

void Sim::compileProcess(uint32_t scope, uint32_t node) {
  Code code;
  currentRoutine = kNone32;
  inFunction = false;
  bool always = false;
  switch (kind(node)) {
    case NodeKind::InitialBlock:
      compileStmt(scope, ast.lhs(NodeId(node)), code);
      emit(code, SOp::EndThread, scope, node);
      break;
    case NodeKind::AlwaysBlock: {
      always = true;
      uint32_t ec = ast.lhs(NodeId(node)), body = ast.rhs(NodeId(node));
      if (ec != 0) {
        uint32_t wait = emit(code, SOp::WaitEvent, scope, node);
        uint32_t from = static_cast<uint32_t>(code.ins.size());
        compileStmt(scope, body, code);
        code.ins[wait].a = compileEventControl(scope, ec, from | 0x80000000u);
        // The implicit list is filled from what the statement reads.
        if (ast.list(NodeId(ec)).empty()) {
          std::vector<uint32_t> objs;
          for (size_t i = from; i < code.ins.size(); ++i) {
            const Instr& in = code.ins[i];
            auto ex = [&](uint32_t e) { collectReads(e, objs); };
            switch (in.op) {
              case SOp::Assign:
              case SOp::AssignNB:
              case SOp::ProcAssign:
              case SOp::Force:
                ex(in.b);
                collectLvalReads(in.a, objs);
                break;
              case SOp::Eval:
              case SOp::JumpIfNot:
              case SOp::RepeatBegin:
              case SOp::Delay:
              case SOp::WaitCond:
                ex(in.b);
                break;
              case SOp::AssignTemp:
                collectLvalReads(in.a, objs);
                break;
              case SOp::Case:
                ex(in.a);
                for (uint32_t k = 0; k < extra[in.b]; k += 2) ex(extra[in.b + 1 + k]);
                break;
              case SOp::SysTask:
                for (uint32_t k = 0; k < extra[in.b]; ++k) ex(extra[in.b + 1 + k]);
                break;
              case SOp::CallTask: {
                uint32_t nIn = extra[in.b];
                for (uint32_t k = 0; k < nIn; ++k) ex(extra[in.b + 1 + 2 * k + 1]);
                break;
              }
              default:
                break;
            }
          }
          std::sort(objs.begin(), objs.end());
          objs.erase(std::unique(objs.begin(), objs.end()), objs.end());
          EventControl& c = eventControls[code.ins[wait].a];
          for (uint32_t o : objs) {
            c.items.push_back(EventItem{readExpr(o, node), 4});
            c.deps.push_back({o});
          }
        }
      } else {
        compileStmt(scope, body, code);
      }
      emit(code, SOp::Jump, scope, node, 0);
      break;
    }
    case NodeKind::Declarator: {   // reg r = value;  (6.2.1: as if by an initial construct)
      uint32_t nameTok = ast.mainToken(NodeId(node));
      auto it = scopes[scope].names.find(tokSym(nameTok).v);
      if (it == scopes[scope].names.end() || it->second.kind != Entity::Object) return;
      const Object& o = objects[it->second.id];
      LVal l;
      l.op = LOp::Whole;
      l.obj = it->second.id;
      l.width = o.width;
      l.isReal = o.kind == ObjKind::Real;
      l.isString = o.kind == ObjKind::Var && o.var == VarType::String;
      l.node = node;
      const uint32_t value = ast.list(NodeId(node)).back();
      if (kind(value) == NodeKind::AssignPattern || kind(value) == NodeKind::PatternRepeat) {   // Verilog-AMS 3.2, 4.2.14: an array, element by element
        const std::vector<elab::Dim> dims = o.dims;
        const std::string name(symText(o.name));
        l.op = LOp::Elem;
        std::vector<uint32_t> index(dims.size());
        std::function<bool(uint32_t, size_t)> fill = [&](uint32_t pattern, size_t level) {
          std::vector<uint32_t> items;
          if (kind(pattern) == NodeKind::PatternRepeat) {
            int64_t n = 0;
            if (!constInt(scope, ast.lhs(NodeId(pattern)), n, "the count of an assignment pattern")) return false;
            std::span<const uint32_t> one = ast.list(NodeId(ast.rhs(NodeId(pattern))));
            if (n > 0 && static_cast<uint64_t>(n) * one.size() <= dims[level].size())
              for (int64_t i = 0; i < n; ++i) items.insert(items.end(), one.begin(), one.end());
          } else {
            std::span<const uint32_t> all = ast.list(NodeId(pattern));
            items.assign(all.begin(), all.end());
          }
          if (items.size() != dims[level].size()) {
            err(DiagId::DigDeclRule, pattern).arg(name).arg("its assignment pattern has another number of elements than the array dimension, " + std::to_string(dims[level].size()) + " (LRM 4.2.14)");
            return false;
          }
          for (size_t i = 0; i < items.size(); ++i) {
            const int64_t at = dims[level].left + (dims[level].left <= dims[level].right ? 1 : -1) * static_cast<int64_t>(i);
            index[level] = addConst(LogicVec::fromInt(32, at), true, items[i]);
            const bool nested = kind(items[i]) == NodeKind::AssignPattern || kind(items[i]) == NodeKind::PatternRepeat;
            if (nested != (level + 1 < dims.size())) {
              err(DiagId::DigDeclRule, items[i]).arg(name).arg("its assignment pattern is not nested as the array has dimensions, " + std::to_string(dims.size()) + " (LRM 4.2.14)");
              return false;
            }
            if (nested) {
              if (!fill(items[i], level + 1)) return false;
              continue;
            }
            Value v;
            if (!l.isString && !constValue(scope, items[i], v, true)) {
              err(DiagId::ConstNotConstant, items[i]).arg("the declaration assignment of a variable").label("a constant expression is required here (LRM 3.2)");
              return false;
            }
            l.index = addExtra(index);
            lvals.push_back(l);
            const uint32_t to = static_cast<uint32_t>(lvals.size() - 1);
            emit(code, SOp::Assign, scope, node, to, bindAssignRhs(scope, items[i], l.width, l.isReal, l.isString));
          }
          return true;
        };
        fill(value, 0);
        emit(code, SOp::EndThread, scope, node);
        break;
      }
      lvals.push_back(l);
      uint32_t lval = static_cast<uint32_t>(lvals.size() - 1);
      uint32_t expr = bindAssignRhs(scope, value, l.width, l.isReal, l.isString);
      emit(code, SOp::Assign, scope, node, lval, expr);
      emit(code, SOp::EndThread, scope, node);
      break;
    }
    default:
      return;
  }
  codes.push_back(std::move(code));
  processes.emplace_back(static_cast<uint32_t>(codes.size() - 1), scope);
  processIsAlways.push_back(always);
}

void Sim::compileRoutine(uint32_t rid) {
  if (rrt(rid).compiled || rrt(rid).compiling) return;
  rrt(rid).compiling = true;
  uint32_t savedRoutine = currentRoutine;
  bool savedFn = inFunction;
  currentRoutine = rid;
  inFunction = routines[rid].kind == RoutineKind::Function;
  // Frame layout of an automatic routine: one slot per element of every object it declares.
  if (routines[rid].automatic) {
    uint32_t nv = 0, nr = 0;
    for (uint32_t o : routines[rid].autoObjects) {
      const Object& obj = objects[o];
      if (obj.kind == ObjKind::Real) ort(o).slot = nr, nr += obj.count;
      else ort(o).slot = nv, nv += obj.count;
    }
    rrt(rid).frameVals = nv;
    rrt(rid).frameReals = nr;
  }
  Code code;
  std::span<const uint32_t> children = ast.list(NodeId(routines[rid].node));
  if (!children.empty()) compileStmt(routines[rid].scope, children.back(), code);
  emit(code, SOp::Return, routines[rid].scope, routines[rid].node);
  codes.push_back(std::move(code));
  rrt(rid).code = static_cast<uint32_t>(codes.size() - 1);
  rrt(rid).compiled = true;
  rrt(rid).compiling = false;
  currentRoutine = savedRoutine;
  inFunction = savedFn;
}

bool Sim::timingAllowed(uint32_t node, const char* what) {
  if (!inFunction) return true;
  err(DiagId::DigNotAllowed, node).arg(what).arg("in a function: a function executes in zero simulation time (IEEE 1364-2005 10.4.4)");
  return false;
}

bool Sim::continuousInFunction(uint32_t node) {
  if (inFunction) err(DiagId::DigNotAllowed, node).arg("a procedural continuous assignment").arg("in a function (IEEE 1364-2005 10.4.4)");
  return inFunction;
}

// @(a or posedge b), @*, @name. `stmtForStar` is unused for an explicit list.
uint32_t Sim::compileEventControl(uint32_t scope, uint32_t node, uint32_t) {
  EventControl ec;
  for (uint32_t item : ast.list(NodeId(node))) {
    if (kind(item) != NodeKind::EventExpr) continue;
    TK first = tokKind(ast.mainToken(NodeId(item)));
    if (first == TK::KwDriverUpdate) {   // Verilog-AMS 9.22.5 (src/dig/driver_access.cpp)
      uint32_t counter = driverUpdateItem(scope, item);
      if (counter == kNone32) continue;
      ec.items.push_back(EventItem{readExpr(counter, item), 0});
      ec.deps.push_back({counter});
      continue;
    }
    EventItem it;
    it.edge = first == TK::KwPosedge ? 1 : first == TK::KwNegedge ? 2 : 0;
    bool savedEv = eventContext;
    eventContext = it.edge == 0;
    uint32_t e = bindSelf(scope, ast.lhs(NodeId(item)), false);
    eventContext = savedEv;
    if (!exprs[e].isReal()) e = finish(e);
    else if (it.edge != 0) err(DiagId::DigNotAllowed, item).arg("an edge of a real expression").arg("in an event control (IEEE 1364-2005 9.7.2)");
    it.expr = e;
    std::vector<uint32_t> deps;
    collectReads(e, deps);
    ec.items.push_back(it);
    ec.deps.push_back(std::move(deps));
  }
  eventControls.push_back(std::move(ec));
  return static_cast<uint32_t>(eventControls.size() - 1);
}

// ---- statements --------------------------------------------------------------------------------------
void Sim::compileStmt(uint32_t scope, uint32_t node, Code& code) {
  if (node == 0) return;
  node = unwrap(node);
  if (vpi) code.starts.emplace_back(static_cast<uint32_t>(code.ins.size()), node);
  switch (kind(node)) {
    case NodeKind::Block:
    case NodeKind::ParBlock:
      compileBlock(scope, node, code);
      break;
    case NodeKind::If:
    case NodeKind::IfElse: {
      uint32_t cond = bindCondition(scope, ast.lhs(NodeId(node)));
      uint32_t jf = emit(code, SOp::JumpIfNot, scope, node, 0, cond);
      if (kind(node) == NodeKind::If) {
        compileStmt(scope, ast.rhs(NodeId(node)), code);
        code.ins[jf].a = static_cast<uint32_t>(code.ins.size());
      } else {
        uint32_t pair = ast.rhs(NodeId(node));
        compileStmt(scope, ast.extra[pair], code);
        uint32_t j = emit(code, SOp::Jump, scope, node);
        code.ins[jf].a = static_cast<uint32_t>(code.ins.size());
        compileStmt(scope, ast.extra[pair + 1], code);
        code.ins[j].a = static_cast<uint32_t>(code.ins.size());
      }
      break;
    }
    case NodeKind::Case:
      compileCase(scope, node, code);
      break;
    case NodeKind::For: {
      std::span<const uint32_t> parts = ast.list(NodeId(node));
      if (parts.size() != 4) break;
      compileStmt(scope, parts[0], code);
      uint32_t top = static_cast<uint32_t>(code.ins.size());
      uint32_t jf = emit(code, SOp::JumpIfNot, scope, node, 0, bindCondition(scope, parts[1]));
      compileStmt(scope, parts[3], code);
      if (vpi) code.starts.emplace_back(static_cast<uint32_t>(code.ins.size()), node);   // cbStmt: before each increment, too (Table 27-6)
      compileStmt(scope, parts[2], code);
      emit(code, SOp::Jump, scope, node, top);
      code.ins[jf].a = static_cast<uint32_t>(code.ins.size());
      break;
    }
    case NodeKind::While: {
      uint32_t top = static_cast<uint32_t>(code.ins.size());
      uint32_t jf = emit(code, SOp::JumpIfNot, scope, node, 0, bindCondition(scope, ast.lhs(NodeId(node))));
      compileStmt(scope, ast.rhs(NodeId(node)), code);
      emit(code, SOp::Jump, scope, node, top);
      code.ins[jf].a = static_cast<uint32_t>(code.ins.size());
      break;
    }
    case NodeKind::Repeat: {
      uint32_t count = noString(bindSelf(scope, ast.lhs(NodeId(node)), false), "as a number");
      emit(code, SOp::RepeatBegin, scope, node, 0, exprs[count].isReal() ? count : finish(count));
      uint32_t test = emit(code, SOp::RepeatTest, scope, node);
      if (vpi) {   // cbStmt: on every iteration after the first (Table 27-6), so these have a place of their own
        const uint32_t body = static_cast<uint32_t>(code.ins.size());
        compileStmt(scope, ast.rhs(NodeId(node)), code);
        const uint32_t again = emit(code, SOp::RepeatTest, scope, node);
        code.starts.emplace_back(static_cast<uint32_t>(code.ins.size()), node);
        emit(code, SOp::Jump, scope, node, body);
        code.ins[test].a = code.ins[again].a = static_cast<uint32_t>(code.ins.size());
        break;
      }
      compileStmt(scope, ast.rhs(NodeId(node)), code);
      emit(code, SOp::Jump, scope, node, test);
      code.ins[test].a = static_cast<uint32_t>(code.ins.size());
      break;
    }
    case NodeKind::Forever: {
      uint32_t top = static_cast<uint32_t>(code.ins.size());
      compileStmt(scope, ast.lhs(NodeId(node)), code);
      emit(code, SOp::Jump, scope, node, top);
      break;
    }
    case NodeKind::DelayStmt: {
      timingAllowed(node, "a delay control");
      uint32_t d = noString(bindSelf(scope, ast.lhs(NodeId(node)), false), "as a number");
      emit(code, SOp::Delay, scope, node, 0, exprs[d].isReal() ? d : finish(d));
      compileStmt(scope, ast.rhs(NodeId(node)), code);
      break;
    }
    case NodeKind::EventStmt: {
      timingAllowed(node, "an event control");
      uint32_t ecNode = ast.lhs(NodeId(node));
      uint32_t wait = emit(code, SOp::WaitEvent, scope, node);
      uint32_t from = static_cast<uint32_t>(code.ins.size());
      compileStmt(scope, ast.rhs(NodeId(node)), code);
      code.ins[wait].a = compileEventControl(scope, ecNode, 0);
      if (ast.list(NodeId(ecNode)).empty()) {   // @*: what the statement reads
        std::vector<uint32_t> objs;
        for (size_t i = from; i < code.ins.size(); ++i) {
          const Instr& in = code.ins[i];
          switch (in.op) {
            case SOp::Assign:
            case SOp::AssignNB:
            case SOp::ProcAssign:
            case SOp::Force:
              collectReads(in.b, objs);
              collectLvalReads(in.a, objs);
              break;
            case SOp::Eval:
            case SOp::JumpIfNot:
            case SOp::RepeatBegin:
            case SOp::Delay:
            case SOp::WaitCond:
              collectReads(in.b, objs);
              break;
            case SOp::AssignTemp:
              collectLvalReads(in.a, objs);
              break;
            case SOp::Case:
              collectReads(in.a, objs);
              for (uint32_t k = 0; k < extra[in.b]; k += 2) collectReads(extra[in.b + 1 + k], objs);
              break;
            case SOp::SysTask:
              for (uint32_t k = 0; k < extra[in.b]; ++k) collectReads(extra[in.b + 1 + k], objs);
              break;
            case SOp::CallTask:
              for (uint32_t k = 0; k < extra[in.b]; ++k) collectReads(extra[in.b + 1 + 2 * k + 1], objs);
              break;
            default:
              break;
          }
        }
        std::sort(objs.begin(), objs.end());
        objs.erase(std::unique(objs.begin(), objs.end()), objs.end());
        EventControl& c = eventControls[code.ins[wait].a];
        for (uint32_t o : objs) {
          c.items.push_back(EventItem{readExpr(o, node), 4});
          c.deps.push_back({o});
        }
      }
      break;
    }
    case NodeKind::Wait: {
      timingAllowed(node, "a `wait` statement");
      emit(code, SOp::WaitCond, scope, node, 0, bindCondition(scope, ast.lhs(NodeId(node))));
      compileStmt(scope, ast.rhs(NodeId(node)), code);
      break;
    }
    case NodeKind::Assign:
    case NodeKind::NonBlockingAssign:
      compileAssign(scope, node, code);
      break;
    case NodeKind::EventTrigger: {
      if (inFunction) {
        err(DiagId::DigNotAllowed, node).arg("an event trigger").arg("in a function (IEEE 1364-2005 10.4.4)");
        break;
      }
      bool savedEv = eventContext;
      eventContext = true;
      uint32_t l = bindLval(scope, ast.lhs(NodeId(node)), false, false);
      eventContext = savedEv;
      if (lvals[l].obj != kNone32 && objects[lvals[l].obj].kind != ObjKind::Event)
        err(DiagId::DigNotAllowed, node).arg("triggering `" + std::string(symText(objects[lvals[l].obj].name)) + "`").arg("because it is not a named event (IEEE 1364-2005 9.7.3)");
      emit(code, SOp::Trigger, scope, node, l);
      break;
    }
    case NodeKind::Disable: {
      Entity e = lookupHier(scope, ast.lhs(NodeId(node)), nullptr, false);
      if (e.kind == Entity::Task) e = Entity{Entity::Scope, routines[e.id].scope};
      if (e.kind == Entity::Function) {
        err(DiagId::DigNotAllowed, node).arg("disabling a function").arg("(IEEE 1364-2005 9.6.2: a task or a named block)");
        break;
      }
      if (e.kind != Entity::Scope) {
        if (e.kind != Entity::None) err(DiagId::DigNotAllowed, node).arg("disabling `" + pathText(scope, ast.lhs(NodeId(node))) + "`").arg("because it is not a task or a named block (IEEE 1364-2005 9.6.2)");
        break;
      }
      emit(code, SOp::Disable, scope, node, e.id);
      break;
    }
    case NodeKind::ProcAssign:
    case NodeKind::Force: {
      bool force = kind(node) == NodeKind::Force;
      if (continuousInFunction(node)) break;
      uint32_t l = bindLval(scope, ast.lhs(NodeId(node)), false, !force);
      if (!checkContinuousTarget(l, force, node)) break;
      uint32_t e = bindAssignRhs(scope, ast.rhs(NodeId(node)), lvals[l].width, lvals[l].isReal, lvals[l].isString);
      if (readsAutomatic(e)) {
        err(DiagId::DigNotAllowed, node).arg(std::string(force ? "a force" : "a procedural continuous assignment") + " that reads an automatic variable").arg("(IEEE 1364-2005 10.2.3: it cannot name a variable of an automatic task or function)");
        break;
      }
      emit(code, force ? SOp::Force : SOp::ProcAssign, scope, node, l, e);
      break;
    }
    case NodeKind::Deassign:
    case NodeKind::Release: {
      bool release = kind(node) == NodeKind::Release;
      if (continuousInFunction(node)) break;
      uint32_t l = bindLval(scope, ast.lhs(NodeId(node)), false, !release);
      if (!checkContinuousTarget(l, release, node)) break;
      emit(code, release ? SOp::Release : SOp::Deassign, scope, node, l);
      break;
    }
    case NodeKind::TaskEnable:
      compileCall(scope, node, code);
      break;
    case NodeKind::Error:
      break;
    default:
      err(DiagId::DigUnsupported, node).arg("this statement (`" + std::string(info(kind(node)).dumpName) + "`)");
      break;
  }
}

void Sim::compileBlock(uint32_t scope, uint32_t node, Code& code) {
  bool parallel = kind(node) == NodeKind::ParBlock;
  uint64_t key = (uint64_t(scope) << 32) | node;
  auto found = blockScopes.find(key);
  uint32_t inner = found != blockScopes.end() ? found->second : scope;
  uint32_t enter = kNone32;
  if (inner != scope) enter = emit(code, SOp::ScopeEnter, scope, node, inner);
  if (parallel) timingAllowed(node, "a `fork` ... `join` block");
  std::vector<uint32_t> stmts;
  for (uint32_t c : ast.list(NodeId(node))) {
    NodeKind ck = kind(unwrap(c));
    if (ck == NodeKind::Label || ck == NodeKind::WireDecl || ck == NodeKind::VarDecl || ck == NodeKind::EventDecl || ck == NodeKind::ParamGroup) continue;
    stmts.push_back(c);
  }
  if (!parallel) {
    for (uint32_t s : stmts) compileStmt(inner, s, code);
  } else if (!stmts.empty()) {
    uint32_t fork = emit(code, SOp::Fork, inner, node);
    std::vector<uint32_t> entries;
    for (uint32_t s : stmts) {
      entries.push_back(static_cast<uint32_t>(code.ins.size()));
      compileStmt(inner, s, code);
      emit(code, SOp::EndThread, inner, node);
    }
    code.ins[fork].a = addExtra(entries);
    code.ins[fork].b = static_cast<uint32_t>(code.ins.size());
  }
  if (enter != kNone32) {
    emit(code, SOp::ScopeLeave, scope, node, inner);
    code.ins[enter].b = static_cast<uint32_t>(code.ins.size());   // a disable continues after the block
  }
}

void Sim::compileCase(uint32_t scope, uint32_t node, Code& code) {
  std::span<const uint32_t> items = ast.list(NodeId(node));
  if (items.empty()) return;
  TK kw = tokKind(ast.mainToken(NodeId(node)));
  // Every expression of the statement is sized to the widest of them, and they are signed
  // only when all of them are (9.5).
  std::vector<uint32_t> all;
  std::vector<std::pair<size_t, uint32_t>> itemExprs;   // (index in `all`, statement)
  all.push_back(bindSelf(scope, items[0], false));
  uint32_t defaultStmt = 0;
  bool hasDefault = false;
  for (size_t i = 1; i < items.size(); ++i) {
    if (kind(items[i]) == NodeKind::CaseDefault) {
      if (hasDefault) err(DiagId::DigNotAllowed, items[i]).arg("a second `default`").arg("in a case statement (IEEE 1364-2005 9.5)");
      hasDefault = true;
      defaultStmt = ast.lhs(NodeId(items[i]));
      continue;
    }
    if (kind(items[i]) != NodeKind::CaseItem) continue;
    std::span<const uint32_t> parts = ast.list(NodeId(items[i]));
    for (size_t k = 0; k + 1 < parts.size(); ++k) {
      itemExprs.emplace_back(all.size(), parts.back());
      all.push_back(bindSelf(scope, parts[k], false));
    }
  }
  if (std::ranges::any_of(all, [&](uint32_t e) { return isString(e); }))   // equal strings have equal numbers
    for (uint32_t& e : all) e = toStringExpr(e);
  bool real = false, sgn = true;
  uint32_t width = 1;
  for (uint32_t e : all) {
    real = real || exprs[e].isReal();
    sgn = sgn && exprs[e].isSigned();
    width = std::max(width, exprs[e].width);
  }
  for (uint32_t& e : all) e = real ? toRealExpr(e) : fixWidth(e, width, sgn);
  uint32_t ci = emit(code, SOp::Case, scope, node, all[0], 0, 0, static_cast<uint8_t>(kw == TK::KwCasez ? 1 : kw == TK::KwCasex ? 2 : 0));
  // Bodies in source order; items that share a statement share its code.
  std::vector<uint32_t> table, jumps;
  uint32_t lastStmt = 0, lastTarget = 0;
  for (auto& [index, stmt] : itemExprs) {
    if (stmt != lastStmt) {
      lastStmt = stmt;
      lastTarget = static_cast<uint32_t>(code.ins.size());
      compileStmt(scope, stmt, code);
      jumps.push_back(emit(code, SOp::Jump, scope, node));
    }
    table.push_back(all[index]);
    table.push_back(lastTarget);
  }
  uint32_t defaultTarget = static_cast<uint32_t>(code.ins.size());
  if (hasDefault) compileStmt(scope, defaultStmt, code);
  uint32_t end = static_cast<uint32_t>(code.ins.size());
  for (uint32_t j : jumps) code.ins[j].a = end;
  code.ins[ci].b = addExtra(table);
  code.ins[ci].c = defaultTarget;
}

// lvalue = [timing] expr   and   lvalue <= [timing] expr
// The target of assign / deassign (a whole variable, or a concatenation of them) and of
// force / release (a whole variable, or a net or a constant select of one) (9.3).
bool Sim::checkContinuousTarget(uint32_t l, bool force, uint32_t node) {
  const LVal& lv = lvals[l];
  if (lv.op == LOp::Concat) {
    for (uint32_t i = 0; i < extra[lv.a]; ++i)
      if (!checkContinuousTarget(extra[lv.a + 1 + i], force, node)) return false;
    return true;
  }
  if (lv.obj == kNone32) return false;
  const Object& o = objects[lv.obj];
  bool whole = lv.op == LOp::Whole && o.dims.empty();
  bool constIndex = lv.index != kNone32;
  if (constIndex)
    for (uint32_t i = 0; i < extra[lv.index]; ++i) constIndex = constIndex && isConstExpr(extra[lv.index + 1 + i]);
  // A net array element with constant indices is a net too (9.3.2).
  bool element = !o.dims.empty() && constIndex && (lv.op == LOp::Elem || ((lv.op == LOp::Bit || lv.op == LOp::Part) && (lv.op == LOp::Part || isConstExpr(lv.a))));
  bool ok = o.kind == ObjKind::Net ? (force && (whole || element || ((lv.op == LOp::Bit || lv.op == LOp::Part) && o.dims.empty() && (lv.op == LOp::Part || isConstExpr(lv.a))))) : whole;
  if (!ok) {
    err(DiagId::DigAssignTarget, node)
        .arg(force ? "force or release" : "procedural continuous assignment")
        .arg(symText(o.name))
        .arg(force ? "not a whole variable, nor a net or a constant select of one (IEEE 1364-2005 9.3.2)" : "not a whole variable: assign names one whole variable or a concatenation of them (IEEE 1364-2005 9.3.1)");
    return false;
  }
  if (o.isAuto) {
    err(DiagId::DigNotAllowed, node).arg("a procedural continuous assignment to an automatic variable").arg("(IEEE 1364-2005 10.2.3)");
    return false;
  }
  return true;
}

bool Sim::readsAutomatic(uint32_t expr) const {
  std::vector<uint32_t> objs;
  collectReads(expr, objs);
  for (uint32_t o : objs)
    if (objects[o].isAuto) return true;
  return false;
}

void Sim::compileAssign(uint32_t scope, uint32_t node, Code& code) {
  bool nb = kind(node) == NodeKind::NonBlockingAssign;
  uint32_t l = bindLval(scope, ast.lhs(NodeId(node)), false, true);
  uint32_t rhs = ast.rhs(NodeId(node));
  uint32_t timing = 0;
  if (kind(rhs) == NodeKind::IntraAssign) {
    timing = ast.lhs(NodeId(rhs));
    rhs = ast.rhs(NodeId(rhs));
  }
  uint32_t e = bindAssignRhs(scope, rhs, lvals[l].width, lvals[l].isReal, lvals[l].isString);
  if (nb) {
    timingAllowed(node, "a non-blocking assignment");
    if (lvals[l].obj != kNone32 && objects[lvals[l].obj].isAuto)
      err(DiagId::DigNotAllowed, node).arg("a non-blocking assignment to an automatic variable").arg("(IEEE 1364-2005 10.2.3, 10.4.2)");
  }
  if (timing == 0) {
    emit(code, nb ? SOp::AssignNB : SOp::Assign, scope, node, l, e, kNone32);
    return;
  }
  timingAllowed(node, "an intra-assignment timing control");
  // The right-hand side is evaluated first, the timing control runs, then the value is
  // assigned (9.2.1). Non-blocking: the same, without holding the process up (9.2.2).
  uint32_t tk = 0, a = 0, b = 0;   // kind: 1 delay, 2 event, 3 repeat event
  switch (kind(timing)) {
    case NodeKind::Delay: {
      uint32_t d[3];
      if (delayExprs(scope, timing, d, false) == 0) return;
      tk = 1, a = d[0];
      break;
    }
    case NodeKind::EventControl:
      tk = 2, a = compileEventControl(scope, timing, 0);
      for (const EventItem& it : eventControls[a].items)
        if (readsAutomatic(it.expr))
          err(DiagId::DigNotAllowed, timing).arg("an intra-assignment event control that reads an automatic variable").arg("(IEEE 1364-2005 10.2.3: it cannot name a variable of an automatic task or function)");
      break;
    case NodeKind::RepeatEvent: {
      uint32_t count = noString(bindSelf(scope, ast.lhs(NodeId(timing)), false), "as a number");
      tk = 3, a = compileEventControl(scope, ast.rhs(NodeId(timing)), 0), b = exprs[count].isReal() ? count : finish(count);
      break;
    }
    default:
      return;
  }
  // `x = @* a + b;`, `y = repeat (2) @(*) b;`: the implicit list is what the assignment
  // reads, the right-hand side and the indices of the left (IEEE 1364-2005 9.7.5).
  if (uint32_t ec = kind(timing) == NodeKind::RepeatEvent ? ast.rhs(NodeId(timing)) : timing; (tk == 2 || tk == 3) && ast.list(NodeId(ec)).empty()) {
    std::vector<uint32_t> objs;
    collectReads(e, objs);
    collectLvalReads(l, objs);
    std::sort(objs.begin(), objs.end());
    objs.erase(std::unique(objs.begin(), objs.end()), objs.end());
    EventControl& c = eventControls[a];
    for (uint32_t o : objs) {
      c.items.push_back(EventItem{readExpr(o, node), 4});
      c.deps.push_back({o});
    }
  }
  if (nb) {
    emit(code, SOp::AssignNB, scope, node, l, e, addExtra({tk, a, b}));
    return;
  }
  emit(code, SOp::Eval, scope, node, 0, e);
  if (tk == 1) {
    emit(code, SOp::Delay, scope, node, 0, a);
  } else if (tk == 2) {
    emit(code, SOp::WaitEvent, scope, node, a);
  } else {
    emit(code, SOp::RepeatBegin, scope, node, 0, b);
    uint32_t test = emit(code, SOp::RepeatTest, scope, node);
    emit(code, SOp::WaitEvent, scope, node, a);
    emit(code, SOp::Jump, scope, node, test);
    code.ins[test].a = static_cast<uint32_t>(code.ins.size());
  }
  emit(code, SOp::AssignTemp, scope, node, l);
}

// A task enable: a system task or a user task.
void Sim::compileCall(uint32_t scope, uint32_t node, Code& code) {
  uint32_t call = ast.lhs(NodeId(node));
  std::span<const uint32_t> args = ast.list(NodeId(call));
  uint32_t nameTok = ast.mainToken(NodeId(call));
  if (kind(call) == NodeKind::Call && tokKind(nameTok) == TK::SystemIdentifier) {
    std::string_view name = tokText(nameTok);
    if (const UserSys* u = userSystf(name)) {
      // A system task or function of a VPI application (27.34). Its arguments are bound
      // but evaluated only when the application reads them (26.6.19).
      std::vector<uint32_t> bound;
      bool saved = sysTaskArgs;
      sysTaskArgs = true;
      for (uint32_t a : args) {
        if (kind(unwrap(a)) == NodeKind::EmptyArg) {
          Expr ex;
          ex.op = EOp::Empty;
          ex.node = a;
          bound.push_back(addExpr(ex));
          continue;
        }
        uint32_t x = noString(bindSelf(scope, a, false), "as an argument of a VPI application's task");
        bound.push_back(exprs[x].isReal() || exprs[x].op == EOp::Empty || exprs[x].op == EOp::Scope ? x : finish(x));
      }
      sysTaskArgs = saved;
      uint32_t list = addExtra(bound);
      if (u->isFunction) {   // a function enabled as a task: called, its value dropped
        Expr e;
        e.op = EOp::SysCall;
        e.a = kUserSys | u->index;
        e.b = list;
        e.c = call;
        e.node = call;
        e.width = u->width;
        e.flags = u->flags;
        uint32_t x = addExpr(e);
        userCallSite(scope, call, u->index, x);
        emit(code, SOp::Eval, scope, node, 0, x);
        emit(code, SOp::Jump, scope, node, static_cast<uint32_t>(code.ins.size() + 1), 0, 0, 1);
        return;
      }
      uint32_t site = vpiTaskSite(scope, call, u->index, list);
      emit(code, SOp::SysTask, scope, node, kUserSys | u->index, list, site);
      return;
    }
    uint32_t id = sysTaskId(name);
    if (id == kNone32) {
      if (sysFuncId(name) != kNone32) {
        // A system function enabled as a task: evaluated, the value dropped.
        uint32_t e = bindSysCall(scope, call, false);
        emit(code, SOp::Eval, scope, node, 0, e);
        emit(code, SOp::Jump, scope, node, static_cast<uint32_t>(code.ins.size() + 1), 0, 0, 1);   // flags 1: pop the temporary
        return;
      }
      static constexpr std::string_view kTimingChecks[] = {"$setup", "$hold", "$setuphold", "$recovery", "$removal", "$recrem", "$skew", "$timeskew", "$fullskew", "$period", "$width", "$nochange"};
      for (std::string_view t : kTimingChecks)
        if (name == t) {
          errTok(DiagId::DigNotAllowed, nameTok).arg("the timing check `" + std::string(name) + "`").arg("in a procedure: timing checks are written in specify blocks (IEEE 1364-2005 15.1)");
          return;
        }
      errTok(DiagId::DigUnsupported, nameTok).arg("the system task `" + std::string(name) + "`");
      return;
    }
    std::vector<uint32_t> bound;
    bool saved = sysTaskArgs;
    sysTaskArgs = true;
    routineArgs = static_cast<Sys>(id) == Sys::List || static_cast<Sys>(id) == Sys::SetScope;
    for (uint32_t a : args) {
      uint32_t x = bindSelf(scope, a, false);
      bound.push_back(exprs[x].isReal() || exprs[x].op == EOp::Empty || exprs[x].op == EOp::Scope ? x : finish(x));
    }
    sysTaskArgs = saved;
    routineArgs = false;
    checkSystemCall(call, id, bound);
    {
      Sys s = static_cast<Sys>(id);
      bool monitorLike = s == Sys::Monitor || s == Sys::Monitorb || s == Sys::Monitoro || s == Sys::Monitorh || s == Sys::Fmonitor || s == Sys::Fmonitorb ||
                         s == Sys::Fmonitoro || s == Sys::Fmonitorh;
      if (monitorLike)
        for (uint32_t b : bound)
          if (exprs[b].op != EOp::Empty && exprs[b].op != EOp::Scope && readsAutomatic(b)) {
            err(DiagId::DigNotAllowed, exprs[b].node).arg("an automatic variable in `" + std::string(name) + "`").arg("(IEEE 1364-2005 10.2.3: it may be gone when the monitor looks)");
            break;
          }
    }
    emit(code, SOp::SysTask, scope, node, id, addExtra(bound), call);
    return;
  }
  Entity ent;
  std::string nameText;
  if (kind(call) == NodeKind::HierCall) {
    if (args.empty()) return;
    ent = lookupHier(scope, args[0], nullptr, false);
    nameText = pathText(scope, args[0]);
    args = args.subspan(1);
    if (ent.kind == Entity::None) return;
  } else {
    nameText = std::string(identName(tokText(nameTok)));
    ent = lookupLexical(scope, tokSym(nameTok), nullptr);
    if (ent.kind == Entity::None) {
      errTok(DiagId::SemaUnknownName, nameTok).arg("task").arg(nameText).label("not declared");
      return;
    }
  }
  if (ent.kind != Entity::Task) {
    err(DiagId::DigBadCall, node).arg(nameText).arg(ent.kind == Entity::Function ? "a function is called in an expression; it cannot be enabled like a task (IEEE 1364-2005 10.4.3)" : "it is not a task");
    return;
  }
  if (inFunction) {
    err(DiagId::DigNotAllowed, node).arg("enabling a task").arg("in a function (IEEE 1364-2005 10.4.4)");
    return;
  }
  const Routine r = routines[ent.id];
  if (args.size() != r.ports.size()) {
    err(DiagId::DigBadCall, node).arg(nameText).arg("it has " + std::to_string(r.ports.size()) + " port(s), but " + std::to_string(args.size()) + " argument(s) are given (IEEE 1364-2005 10.2.2)");
    return;
  }
  // [nIn, (port, expr)..., nOut, (port, lval)...]
  std::vector<uint32_t> ins, outs;
  for (size_t i = 0; i < args.size(); ++i) {
    if (kind(unwrap(args[i])) == NodeKind::EmptyArg) {
      err(DiagId::DigBadCall, args[i]).arg(nameText).arg("an argument is missing");
      return;
    }
    const Object port = objects[r.ports[i]];
    if (r.portDirs[i] == PortDir::Input || r.portDirs[i] == PortDir::Inout) {
      ins.push_back(r.ports[i]);
      ins.push_back(bindAssignRhs(scope, args[i], port.width, port.kind == ObjKind::Real));
    }
    if (r.portDirs[i] == PortDir::Output || r.portDirs[i] == PortDir::Inout) {
      outs.push_back(r.ports[i]);
      outs.push_back(bindLval(scope, args[i], false, true));
    }
  }
  std::vector<uint32_t> list;
  list.push_back(static_cast<uint32_t>(ins.size() / 2));
  list.insert(list.end(), ins.begin(), ins.end());
  list.push_back(static_cast<uint32_t>(outs.size() / 2));
  list.insert(list.end(), outs.begin(), outs.end());
  uint32_t at = static_cast<uint32_t>(extra.size());
  extra.insert(extra.end(), list.begin(), list.end());
  emit(code, SOp::CallTask, scope, node, ent.id, at);
}

void Sim::collectStmtReads(uint32_t, uint32_t, std::vector<uint32_t>&) {}

// ---- continuous assignments (6.1) ------------------------------------------------------------------------
// One driver per leaf of a net lvalue, most significant part first. Indices are constant.
uint32_t Sim::makeDrivers(uint32_t lval, std::vector<uint32_t>& out, uint8_t s0, uint8_t s1) {
  const LVal l = lvals[lval];
  if (l.op == LOp::Concat) {
    for (uint32_t i = 0; i < extra[l.a]; ++i) makeDrivers(extra[l.a + 1 + i], out, s0, s1);
    return l.width;
  }
  Driver d;
  d.obj = l.obj;
  d.width = l.width;
  d.str0 = s0;
  d.str1 = s1;
  d.scope = driverScope;
  d.value = LogicVec::filled(l.width, Bit::X);   // a driver outputs x until its first update lands
  if (l.obj != kNone32) {
    const Object& o = objects[l.obj];
    if (l.index != kNone32 && !elemIndex(o, l.index, d.elem)) d.obj = kNone32;
    int64_t i = 0;
  elab::I128 wi = 0;
  (void)i;
    switch (l.op) {
      case LOp::Bit:
        if (evalIndex(l.a, wi) && o.range.offset(wi) >= 0) d.lo = static_cast<int32_t>(o.range.offset(wi));
        else d.obj = kNone32;
        break;
      case LOp::Part:
        d.lo = static_cast<int32_t>(l.a);
        break;
      case LOp::IdxPart:
        if (evalIndex(l.a, wi)) {
          d.lo = static_cast<int32_t>(std::clamp<int64_t>(o.range.indexedLow(wi, l.width, l.b != 0), INT32_MIN / 2, INT32_MAX / 2));
        } else {
          d.obj = kNone32;
        }
        break;
      default:
        break;
    }
  }
  uint32_t id = static_cast<uint32_t>(drivers.size());
  drivers.push_back(std::move(d));
  if (drivers[id].obj != kNone32) {
    uint32_t o = rep(drivers[id].obj);
    drivers[id].obj = o;
    if (objDrivers.size() <= o) objDrivers.resize(objects.size());
    objDrivers[o].push_back(id);
  }
  out.push_back(id);
  return l.width;
}

void Sim::makeContAssign(uint32_t scope, uint32_t lval, uint32_t expr, uint32_t node, uint8_t s0, uint8_t s1) {
  ContAssign a;
  a.lval = lval;
  a.expr = expr;
  a.scope = scope;
  a.node = node;
  a.str0 = s0;
  a.str1 = s1;
  a.isReal = lvals[lval].isReal;
  driverScope = scope;
  makeDrivers(lval, a.drivers, s0, s1);
  uint32_t id = static_cast<uint32_t>(assigns.size());
  assigns.push_back(std::move(a));
  std::vector<uint32_t> objs;
  collectReads(expr, objs);
  std::sort(objs.begin(), objs.end());
  objs.erase(std::unique(objs.begin(), objs.end()), objs.end());
  for (uint32_t o : objs) watch(o, Watch{Watch::Assign, id});
}

// A vector on an input terminal of a primitive, which is one bit: its least significant bit counts.
void Sim::wideTerminal(uint32_t node, uint32_t expr) {
  const Expr& e = exprs[expr];
  if (e.width == 1 || (e.op != EOp::Read && e.op != EOp::PartSel && e.op != EOp::IdxPartSel && e.op != EOp::Concat) || !wideTerminals.insert(node).second) return;
  err(DiagId::DigWarning, node).arg("a " + std::to_string(e.width) + "-bit expression on a terminal of a primitive, which is one bit: only its least significant bit is connected (IEEE 1364-2005 7.1.6)");
}

// A concatenation of scalar nets (Annex C.2).
bool Sim::onlyScalars(uint32_t lval) const {
  const LVal& l = lvals[lval];
  if (l.op != LOp::Concat) return l.op == LOp::Whole && l.width == 1;
  for (uint32_t i = 0; i < extra[l.a]; ++i)
    if (!onlyScalars(extra[l.a + 1 + i])) return false;
  return true;
}

void Sim::bindContAssign(uint32_t scope, uint32_t node, uint32_t strengthNode, uint32_t delayNode) {
  bool saved = implicitNetsAllowed;
  implicitNetsAllowed = true;   // 4.5: an undeclared target is an implicit net
  uint32_t l = bindLval(scope, ast.lhs(NodeId(node)), true, false);
  implicitNetsAllowed = saved;
  getpatternAllowed = kind(unwrap(ast.rhs(NodeId(node)))) == NodeKind::Call && lvals[l].op == LOp::Concat && onlyScalars(l);
  uint32_t e = bindAssignRhs(scope, ast.rhs(NodeId(node)), lvals[l].width, lvals[l].isReal, lvals[l].isString);
  getpatternAllowed = false;
  uint8_t s0 = 6, s1 = 6;
  if (strengthNode) strengthOf(strengthNode, s0, s1);
  makeContAssign(scope, l, e, node, s0, s1);
  if (delayNode) {
    ContAssign& a = assigns.back();
    a.delays = static_cast<uint8_t>(delayExprs(scope, delayNode, a.delay));
  }
}

// ---- port connections (12.3) -----------------------------------------------------------------------------
void Sim::aliasNets(uint32_t from, uint32_t to) {
  from = rep(from);
  to = rep(to);
  if (from == to) return;
  // 12.3.10.2: the collapsed net takes the type that dominates: a wire or tri gives way to
  // the other net's type.
  if (objects[to].kind == ObjKind::Net && objects[from].kind == ObjKind::Net && (objects[to].net == NetType::Wire || objects[to].net == NetType::Tri) &&
      objects[from].net != NetType::Wire && objects[from].net != NetType::Tri && objects[from].net != NetType::None) {
    objects[to].net = objects[from].net;
    if (objects[from].chargeStrength) objects[to].chargeStrength = objects[from].chargeStrength;
  }
  ort(from).alias = to;
  if (watchers.size() < objects.size()) watchers.resize(objects.size());
  if (objDrivers.size() < objects.size()) objDrivers.resize(objects.size());
  for (const Watch& w : watchers[from]) watchers[to].push_back(w);
  watchers[from].clear();
  for (uint32_t d : objDrivers[from]) {
    drivers[d].obj = to;
    objDrivers[to].push_back(d);
  }
  objDrivers[from].clear();
  if (from < objSwitches.size() && !objSwitches[from].empty()) {
    if (objSwitches.size() <= to) objSwitches.resize(objects.size());
    for (uint32_t sw : objSwitches[from]) objSwitches[to].push_back(sw);
    objSwitches[from].clear();
  }
}

// IEEE 1364-2005 12.3.10: an input port connected to a whole net or variable of its own
// width is collapsed onto it (one object, no continuous assignment between the two, so a
// change reaches the module's processes in the same event, as output ports already do).
// Kept as an assignment where the port must stay a net of its own: something else drives
// it (port coercion), a pass switch joins it, it is forced or assigned procedurally, its
// type is not a plain wire, it has a net delay, specify blocks or SDF may delay it, a VPI
// application may look at it, or $dumpports reports it.
void Sim::collapseInputPorts() {
  if (inputCandidates.empty() || vpi || !options.vpi.empty()) return;
  if (const char* e = std::getenv("VAMSC_PORT_COLLAPSE"); e && e[0] == '0') return;
  std::vector<uint8_t> overridden(objects.size(), 0);
  std::vector<uint32_t> stack;
  bool any = false;
  auto targets = [&](uint32_t lval) {
    stack.assign(1, lval);
    while (!stack.empty()) {
      const LVal& l = lvals[stack.back()];
      stack.pop_back();
      if (l.op == LOp::Concat) {
        for (uint32_t i = 0; i < extra[l.a]; ++i) stack.push_back(extra[l.a + 1 + i]);
      } else if (l.obj < overridden.size()) {
        overridden[l.obj] = 1;
        overridden[rep(l.obj)] = 1;
      }
    }
  };
  for (const Code& c : codes)
    for (const Instr& in : c.ins) {
      if (in.op == SOp::Force || in.op == SOp::Release || in.op == SOp::ProcAssign || in.op == SOp::Deassign) targets(in.a);
      // SDF PORT / INTERCONNECT delays; $dumpports tells a port's drivers inside from those outside (18.4.3.2).
      if (in.op == SOp::SysTask && (in.a == static_cast<uint32_t>(elab::Sys::SdfAnnotate) || in.a == static_cast<uint32_t>(elab::Sys::Dumpports))) return;
    }
  for (const PortCandidate& pc : inputCandidates) {
    ContAssign& a = assigns[pc.assign];
    uint32_t port = pc.port, actual = rep(pc.actual);
    if (ort(port).alias != kNone32 || port == actual || a.delays || a.drivers.size() != 1) continue;
    const Object& po = objects[port];
    const Object& ao = objects[actual];
    if (po.kind != ObjKind::Net || (po.net != NetType::Wire && po.net != NetType::Tri) || po.delayNode || !po.dims.empty() || po.chargeStrength) continue;
    if (ao.kind != ObjKind::Net && ao.kind != ObjKind::Var) continue;
    if (ao.width != po.width || !ao.dims.empty() || overridden[port] || overridden[actual] || hasSpecify(po.scope)) continue;
    if (port >= objDrivers.size() || objDrivers[port].size() != 1 || objDrivers[port][0] != a.drivers[0]) continue;
    if ((port < objSwitches.size() && !objSwitches[port].empty()) || (ao.kind == ObjKind::Var && actual < objSwitches.size() && !objSwitches[actual].empty())) continue;
    if (portPaths.count(port)) continue;
    // The assignment goes: no driver on the port, no watch on what it read (below).
    objDrivers[port].clear();
    drivers[a.drivers[0]].obj = kNone32;
    a.collapsed = true;
    any = true;
    aliasNets(port, actual);
  }
  // The watches of all of them in one pass: a clock has one per instance.
  if (any)
    for (std::vector<Watch>& list : watchers) std::erase_if(list, [&](const Watch& w) { return w.kind == Watch::Assign && assigns[w.id].collapsed; });
}

// Bits [lo, lo + width) of a net lvalue: what one element of an array of instances takes of a
// name, a constant select or a concatenation (7.1.6, 12.1.2). kNone32: they cannot be told.
uint32_t Sim::sliceLval(uint32_t l, uint32_t lo, uint32_t width) {
  LVal v = lvals[l];
  if (lo == 0 && width == v.width) return l;
  if (v.op == LOp::Concat) {   // the parts, most significant first
    std::vector<uint32_t> parts;
    uint32_t at = v.width;
    for (uint32_t i = 0; i < extra[v.a]; ++i) {
      uint32_t part = extra[v.a + 1 + i], w = lvals[part].width;
      at -= w;
      uint32_t from = std::max(at, lo), to = std::min(at + w, lo + width);
      if (from >= to) continue;
      uint32_t s = sliceLval(part, from - at, to - from);
      if (s == kNone32) return kNone32;
      parts.push_back(s);
    }
    if (parts.size() == 1) return parts[0];
    v.a = static_cast<uint32_t>(extra.size());
    extra.push_back(static_cast<uint32_t>(parts.size()));
    extra.insert(extra.end(), parts.begin(), parts.end());
  } else if (v.op == LOp::Whole || v.op == LOp::Elem || v.op == LOp::Part) {
    v.a = v.op == LOp::Part ? v.a + lo : lo;   // a Part's offset is signed: the sum wraps right
    v.op = LOp::Part;
  } else {
    return kNone32;
  }
  v.width = width;
  lvals.push_back(v);
  return static_cast<uint32_t>(lvals.size() - 1);
}

// The bits of a net lvalue, least significant first; an invalid part gives none.
std::vector<Terminal> Sim::lvalBits(uint32_t lval) {
  std::vector<ResolvedLval> parts;
  resolveLval(lval, parts);
  std::vector<Terminal> bits;
  for (size_t p = parts.size(); p-- > 0;) {
    const ResolvedLval& r = parts[p];
    for (uint32_t k = 0; k < r.width; ++k) {
      if (!r.valid || objects[r.obj].kind != ObjKind::Net) {
        bits.push_back(Terminal{kNone32, 0, 0});
        continue;
      }
      bits.push_back(Terminal{r.obj, r.elem, r.lo + k});
    }
  }
  return bits;
}

// Joins two lists of net bits pairwise, from the least significant, by always-on
// non-resistive pass connections (an inout port that is not one whole net).
void Sim::joinBits(uint32_t scope, uint32_t node, const std::vector<Terminal>& a, const std::vector<Terminal>& b) {
  for (size_t k = 0; k < a.size() && k < b.size(); ++k) {
    if (a[k].obj == kNone32 || b[k].obj == kNone32) continue;
    SwitchRt sw;
    sw.scope = scope;
    sw.node = node;
    sw.a = a[k];
    sw.b = b[k];
    sw.state = 1;
    sw.isPort = true;
    uint32_t id = static_cast<uint32_t>(switches.size());
    switches.push_back(sw);
    for (uint32_t o : {sw.a.obj, sw.b.obj}) {
      if (objSwitches.size() <= o) objSwitches.resize(objects.size());
      objSwitches[o].push_back(id);
    }
  }
}

// `.q(q[W-1:0])`, all the bits of a net: the net.
uint32_t Sim::wholeNet(uint32_t lval) {
  LVal& l = lvals[lval];
  if (l.op == LOp::Part && !l.isReal && l.a == 0 && l.obj != kNone32 && objects[l.obj].dims.empty() && l.width == objects[l.obj].width) l.op = LOp::Whole;
  return lval;
}

void Sim::bindPortConnections(uint32_t parent, uint32_t child, uint32_t) {
  const std::vector<PortInfo> ports = modulePorts[child];
  // The pairing of ports and connections is the elaborator's (Scope::bindings).
  std::vector<uint32_t> actual(ports.size(), 0);
  for (const elab::PortBinding& pb : scopes[child].bindings)
    if (pb.port < actual.size()) actual[pb.port] = pb.actual;
  uint32_t arrayIndex = scopes[child].arrayPos, arrayCount = scopes[child].arrayCount;
  for (size_t i = 0; i < ports.size(); ++i) {
    if (actual[i] == 0) {
      // Left unconnected. Under `unconnected_drive an input port is pulled (19.9).
      const PortInfo& port = ports[i];
      uint8_t pull = scopes[child].unconnectedDrive;
      if (pull && port.obj != kNone32 && objects[port.obj].dir == PortDir::Input && objects[port.obj].kind == ObjKind::Net) {
        LVal lv;
        lv.op = LOp::Whole;
        lv.obj = port.obj;
        lv.width = objects[port.obj].width;
        lv.node = port.node;
        lvals.push_back(lv);
        uint32_t e = addConst(LogicVec::filled(lv.width, pull == 1 ? Bit::Zero : Bit::One), false, port.node);
        makeContAssign(child, static_cast<uint32_t>(lvals.size() - 1), e, port.node, 5, 5);
      }
      continue;
    }
    const PortInfo& port = ports[i];
    // The port as seen from inside: an object, or an expression of the module.
    PortDir dir = PortDir::None;
    uint32_t width = 1;
    bool real = false;
    std::vector<uint32_t> inside;
    if (port.obj != kNone32) {
      dir = objects[port.obj].dir;
      width = objects[port.obj].width;
      real = objects[port.obj].kind == ObjKind::Real;
    } else if (port.exprNode != 0) {
      uint32_t probe = bindLval(child, port.exprNode, false, false);
      width = lvals[probe].width;
      collectLvalReads(probe, inside);
      // The direction of the names in the port expression.
      std::vector<PathComp> comps;
      std::vector<uint32_t> stack{port.exprNode};
      while (!stack.empty()) {
        uint32_t n = unwrap(stack.back());
        stack.pop_back();
        if (kind(n) == NodeKind::Ident) {
          auto it = scopes[child].names.find(tokSym(ast.mainToken(NodeId(n))).v);
          if (it != scopes[child].names.end() && it->second.kind == Entity::Object) {
            PortDir d = objects[it->second.id].dir;
            if (dir == PortDir::None) dir = d;
            else if (d != PortDir::None && d != dir) dir = PortDir::Inout;   // mixed directions: joined bit to bit
          }
          continue;
        }
        ast.forEachChild(NodeId(n), [&](NodeId c) { stack.push_back(c.v); });
      }
    } else {
      continue;   // `.name()` in the header: a port with nothing behind it
    }
    uint32_t actualNode = actual[i];
    // Verilog-AMS 6.5.7.1: "The sizes of the ports and net must match": a net port joined
    // to a whole net. (IEEE 1364-2005 12.3.9.2 instead pads or truncates; --std=1364-*.)
    if (options.vamsRules && arrayCount <= 1 && port.obj != kNone32 && objects[port.obj].kind == ObjKind::Net && kind(unwrap(actualNode)) == NodeKind::Ident) {
      auto it = scopes[parent].names.find(tokSym(ast.mainToken(NodeId(unwrap(actualNode)))).v);
      if (it != scopes[parent].names.end() && it->second.kind == Entity::Object) {
        const Object& net = objects[it->second.id];
        if (net.kind == ObjKind::Net && !net.implicit && net.width != width) {
          err(DiagId::DigPortRule, actualNode).arg(symText(port.name))
              .arg("the sizes of the port (" + std::to_string(width) + " bits) and the net connected to it (" + std::to_string(net.width) +
                   ") shall match (Verilog-AMS 6.5.7.1; IEEE 1364-2005 12.3.9.2 extends or truncates under --std=1364-2005)");
          continue;
        }
      }
    }
    bool savedImplicit = implicitNetsAllowed;
    implicitNetsAllowed = true;
    if (dir == PortDir::Input) {
      // Like `assign port = expression` (12.3.9.1).
      uint32_t self = bindSelf(parent, actualNode, false);
      uint32_t e;
      uint32_t aw = exprs[self].width;
      if (!real && exprs[self].isReal() && arrayIndex == 0) {
        err(DiagId::DigPortRule, actualNode).arg(symText(port.name)).arg("a real expression cannot be connected to a port: pass it with $realtobits and $bitstoreal (IEEE 1364-2005 12.3.7)");
        implicitNetsAllowed = savedImplicit;
        continue;
      }
      if (arrayCount > 1 && !real && !exprs[self].isReal() && aw != width && uint64_t(aw) != uint64_t(width) * arrayCount && !(exprs[self].op == EOp::Const && (exprs[self].flags & EF_Unsized))) {
        if (arrayIndex == 0)
          err(DiagId::DigPortRule, actualNode).arg(symText(port.name)).arg("a connection to an array of instances is as wide as the port (" + std::to_string(width) + ") or as the port times the array size (" + std::to_string(uint64_t(width) * arrayCount) + "), not " + std::to_string(aw) + " bits (IEEE 1364-2005 12.1.2)");
        implicitNetsAllowed = savedImplicit;
        continue;
      }
      if (arrayCount > 1 && !exprs[self].isReal() && aw == width * arrayCount) {
        // An array of instances: each takes its slice, the leftmost instance the high bits (7.1.6).
        self = finish(self);
        Expr part;
        part.op = EOp::PartSel;
        part.width = width;
        part.a = self;
        part.b = static_cast<uint32_t>((arrayCount - 1 - arrayIndex) * width);
        part.node = actualNode;
        e = addExpr(part);
      } else if (real) {
        e = toRealExpr(self);
      } else if (exprs[self].isReal()) {
        e = toVecExpr(self, width, true);
      } else {
        e = fixWidth(self, std::max(width, aw), exprs[self].isSigned());
      }
      uint32_t l;
      if (port.obj != kNone32) {
        if (objects[port.obj].kind != ObjKind::Net) {
          err(DiagId::DigPortRule, port.node).arg(symText(port.name)).arg("an input port is a net; it cannot be declared as a variable (IEEE 1364-2005 12.3.3)");
          implicitNetsAllowed = savedImplicit;
          continue;
        }
        LVal lv;
        lv.op = LOp::Whole;
        lv.obj = port.obj;
        lv.width = width;
        lv.isReal = real;
        lv.node = actualNode;
        lvals.push_back(lv);
        l = static_cast<uint32_t>(lvals.size() - 1);
      } else {
        l = bindLval(child, port.exprNode, true, false);
      }
      makeContAssign(parent, l, e, actualNode);
      assigns.back().isPort = true;
      // A whole net or vector variable of the port's width, read as it is (no extension):
      // a candidate for collapsing the port onto it (collapseInputPorts).
      const uint32_t all = exprs[e].op == EOp::PartSel && exprs[e].b == 0 && exprs[exprs[e].a].op == EOp::Read && exprs[exprs[e].a].width == exprs[e].width ? exprs[e].a : e;   // `x[W-1:0]`
      if (port.obj != kNone32 && arrayCount <= 1 && !real && e == self && exprs[all].op == EOp::Read && exprs[all].width == width) {
        const Object& act = objects[exprs[all].a];
        if ((act.kind == ObjKind::Net || act.kind == ObjKind::Var) && act.dims.empty() && act.width == width && !act.isAuto)
          inputCandidates.push_back(PortCandidate{static_cast<uint32_t>(assigns.size() - 1), port.obj, exprs[all].a});
      }
    } else if (dir == PortDir::Output) {
      // Like `assign actual = port` (12.3.9.2): the actual is a net lvalue.
      uint32_t l = wholeNet(bindLval(parent, actualNode, true, false));
      // A net port on a whole net of its width collapses into one net (12.3.10), so drivers
      // keep their strengths across the port; not when specify paths delay the port.
      if (port.obj != kNone32 && objects[port.obj].kind == ObjKind::Net && arrayCount <= 1 && lvals[l].op == LOp::Whole && lvals[l].obj != kNone32 &&
          objects[lvals[l].obj].kind == ObjKind::Net && objects[lvals[l].obj].dims.empty() && lvals[l].width == width && !hasSpecify(child)) {
        aliasNets(port.obj, lvals[l].obj);
        implicitNetsAllowed = savedImplicit;
        continue;
      }
      uint32_t src;
      if (port.obj != kNone32) src = readExpr(port.obj, actualNode);
      else src = bindSelf(child, port.exprNode, false);
      if (arrayCount > 1 && !lvals[l].isReal && lvals[l].width != width && uint64_t(lvals[l].width) != uint64_t(width) * arrayCount) {
        if (arrayIndex == 0)
          err(DiagId::DigPortRule, actualNode).arg(symText(port.name)).arg("a connection to an array of instances is as wide as the port (" + std::to_string(width) + ") or as the port times the array size (" + std::to_string(uint64_t(width) * arrayCount) + "), not " + std::to_string(lvals[l].width) + " bits (IEEE 1364-2005 12.1.2)");
        implicitNetsAllowed = savedImplicit;
        continue;
      }
      if (arrayCount > 1 && lvals[l].width == width * arrayCount)
        if (uint32_t mine = sliceLval(l, (arrayCount - 1 - arrayIndex) * width, width); mine != kNone32) l = mine;
      uint32_t e;
      if (lvals[l].isReal) e = toRealExpr(src);
      else if (exprs[src].isReal()) e = toVecExpr(src, lvals[l].width, true);
      else e = fixWidth(src, std::max(lvals[l].width, exprs[src].width), exprs[src].isSigned());
      makeContAssign(parent, l, e, actualNode);
      assigns.back().isPort = true;
      if (port.obj != kNone32) assigns.back().pathOut = port.obj;
    } else if (dir == PortDir::Inout) {
      // Both sides are one net (12.3.9.3): the port is collapsed onto the actual. A select,
      // a concatenation or a port expression joins bit to bit, both ways, like a tran.
      uint32_t l = wholeNet(bindLval(parent, actualNode, true, false));
      if (port.obj != kNone32 && lvals[l].op == LOp::Whole && lvals[l].obj != kNone32 && lvals[l].width == width && arrayCount <= 1 &&
          objects[lvals[l].obj].dims.empty() && objects[port.obj].kind == ObjKind::Net && objects[lvals[l].obj].kind == ObjKind::Net) {
        aliasNets(port.obj, lvals[l].obj);
      } else {
        uint32_t inner;
        if (port.obj != kNone32) {
          LVal lv;
          lv.op = LOp::Whole;
          lv.obj = port.obj;
          lv.width = width;
          lv.node = port.node;
          lvals.push_back(lv);
          inner = static_cast<uint32_t>(lvals.size() - 1);
        } else {
          inner = bindLval(child, port.exprNode, true, false);
        }
        if (arrayCount > 1 && lvals[l].width == width * arrayCount) {   // this element's slice of the actual
          std::vector<Terminal> all = lvalBits(l);
          std::vector<Terminal> mine(all.begin() + std::min<size_t>(all.size(), size_t(arrayCount - 1 - arrayIndex) * width),
                                     all.begin() + std::min<size_t>(all.size(), size_t(arrayCount - arrayIndex) * width));
          joinBits(child, actualNode, lvalBits(inner), mine);
        } else {
          joinBits(child, actualNode, lvalBits(inner), lvalBits(l));
        }
      }
    }
    implicitNetsAllowed = savedImplicit;
    (void)inside;
  }
}

// ---- gate primitives (clause 7) -----------------------------------------------------------------------------
void Sim::bindGate(uint32_t scope, uint32_t node) {
  TK kw = tokKind(ast.mainToken(NodeId(node)));
  GateKind gk;
  switch (kw) {
    case TK::KwAnd: gk = GateKind::And; break;
    case TK::KwNand: gk = GateKind::Nand; break;
    case TK::KwOr: gk = GateKind::Or; break;
    case TK::KwNor: gk = GateKind::Nor; break;
    case TK::KwXor: gk = GateKind::Xor; break;
    case TK::KwXnor: gk = GateKind::Xnor; break;
    case TK::KwBuf: gk = GateKind::Buf; break;
    case TK::KwNot: gk = GateKind::Not; break;
    case TK::KwBufif0: gk = GateKind::Bufif0; break;
    case TK::KwBufif1: gk = GateKind::Bufif1; break;
    case TK::KwNotif0: gk = GateKind::Notif0; break;
    case TK::KwNotif1: gk = GateKind::Notif1; break;
    case TK::KwPullup: gk = GateKind::Pullup; break;
    case TK::KwPulldown: gk = GateKind::Pulldown; break;
    case TK::KwNmos: gk = GateKind::Nmos; break;
    case TK::KwPmos: gk = GateKind::Pmos; break;
    case TK::KwRnmos: gk = GateKind::Rnmos; break;
    case TK::KwRpmos: gk = GateKind::Rpmos; break;
    case TK::KwCmos: gk = GateKind::Cmos; break;
    case TK::KwRcmos: gk = GateKind::Rcmos; break;
    case TK::KwTran:
    case TK::KwRtran:
    case TK::KwTranif0:
    case TK::KwTranif1:
    case TK::KwRtranif0:
    case TK::KwRtranif1:
      bindSwitch(scope, node, kw);
      return;
    default:
      err(DiagId::DigUnsupported, node).arg("the switch primitive `" + std::string(tokText(ast.mainToken(NodeId(node)))) + "`");
      return;
  }
  uint8_t s0 = 6, s1 = 6;
  if (gk == GateKind::Pullup || gk == GateKind::Pulldown) s0 = s1 = 5;
  uint32_t delayNode = 0;
  bool saved = implicitNetsAllowed;
  implicitNetsAllowed = true;
  bool mos = gk == GateKind::Nmos || gk == GateKind::Pmos || gk == GateKind::Rnmos || gk == GateKind::Rpmos || gk == GateKind::Cmos || gk == GateKind::Rcmos;
  bool pull = gk == GateKind::Pullup || gk == GateKind::Pulldown;
  std::string kwText(tokText(ast.mainToken(NodeId(node))));
  std::vector<Symbol> instNames;   // an instance name is used once in the statement (7.1.5)
  for (uint32_t c : ast.list(NodeId(node))) {
    if (kind(c) == NodeKind::Strength && mos) {
      err(DiagId::DigNotAllowed, c).arg("a drive strength").arg("on `" + kwText + "`: a MOS switch passes the strength of its input (IEEE 1364-2005 7.1)");
      continue;
    }
    if (kind(c) == NodeKind::Strength && !checkDriveStrength(c, pull)) continue;
    if (kind(c) == NodeKind::Strength && pull && ast.lhs(NodeId(c)) == ast.rhs(NodeId(c))) {
      // A.3.2: `pullup (strength1)`, `pulldown (strength0)`.
      TK k = tokKind(ast.lhs(NodeId(c)));
      bool one = k == TK::KwSupply1 || k == TK::KwStrong1 || k == TK::KwPull1 || k == TK::KwWeak1 || k == TK::KwHighz1;
      if (one != (gk == GateKind::Pullup)) {
        err(DiagId::DigNotAllowed, c).arg("this strength").arg("on `" + kwText + "`: a single strength names the value the gate drives, " + (gk == GateKind::Pullup ? "a 1-strength" : "a 0-strength") + " (IEEE 1364-2005 A.3.2)");
        continue;
      }
    }
    if (kind(c) == NodeKind::Delay) {
      // 7.14: two delays (rise, fall) for logic gates, three for three-state gates and
      // MOS switches, none for pullup and pulldown.
      size_t n = ast.list(NodeId(c)).size();
      size_t most = pull ? 0 : (gk == GateKind::Bufif0 || gk == GateKind::Bufif1 || gk == GateKind::Notif0 || gk == GateKind::Notif1 || mos) ? 3 : 2;
      if (n > most) {
        err(DiagId::DigNotAllowed, c).arg(pull ? std::string("a delay") : std::to_string(n) + " delays").arg("on `" + kwText + "` (IEEE 1364-2005 7.14: it takes " + std::to_string(most) + ")");
        continue;
      }
    }
    if (kind(c) == NodeKind::InstanceBody && tokKind(ast.mainToken(NodeId(c))) == TK::Identifier) {
      Symbol nm = tokSym(ast.mainToken(NodeId(c)));
      if (std::find(instNames.begin(), instNames.end(), nm) != instNames.end()) {
        err(DiagId::DigInstanceRule, c).arg(tokText(ast.mainToken(NodeId(c)))).arg("the instance name is used twice: an array of instances is one range (IEEE 1364-2005 7.1.5)");
        continue;
      }
      instNames.push_back(nm);
    }
    if (kind(c) == NodeKind::Strength) {
      if (gk == GateKind::Pullup || gk == GateKind::Pulldown) {
        uint8_t a = 9, b = 9;
        strengthOf(c, a, b);
        // A pull gate takes the strength of its own direction; the other one is ignored (7.9).
        if (gk == GateKind::Pullup && b != 9) s1 = b;
        if (gk == GateKind::Pulldown && a != 9) s0 = a;
      } else {
        strengthOf(c, s0, s1);
      }
      continue;
    }
    if (kind(c) == NodeKind::Delay) {
      delayNode = c;
      continue;
    }
    if (kind(c) != NodeKind::InstanceBody) continue;
    std::vector<uint32_t> terms;
    uint32_t rangeNode = 0;
    for (uint32_t t : ast.list(NodeId(c))) {
      if (kind(t) == NodeKind::Range) rangeNode = t;
      else terms.push_back(t);
    }
    std::string name = tokKind(ast.mainToken(NodeId(c))) == TK::Identifier ? std::string(tokText(ast.mainToken(NodeId(c)))) : std::string(tokText(ast.mainToken(NodeId(node))));
    size_t nOut = 1, minTerms = 2, maxTerms = SIZE_MAX;
    switch (gk) {
      case GateKind::Buf:
      case GateKind::Not: nOut = terms.empty() ? 0 : terms.size() - 1; break;
      case GateKind::Bufif0:
      case GateKind::Bufif1:
      case GateKind::Notif0:
      case GateKind::Notif1:
      case GateKind::Nmos:
      case GateKind::Pmos:
      case GateKind::Rnmos:
      case GateKind::Rpmos: minTerms = maxTerms = 3; break;
      case GateKind::Cmos:
      case GateKind::Rcmos: minTerms = maxTerms = 4; break;
      case GateKind::Pullup:
      case GateKind::Pulldown: minTerms = maxTerms = 1; break;
      default: break;
    }
    bool blank = false;
    for (uint32_t t : terms) blank = blank || kind(t) == NodeKind::EmptyArg || kind(t) == NodeKind::PortConn;
    if (terms.size() < minTerms || terms.size() > maxTerms || blank) {
      err(DiagId::DigInstanceRule, c).arg(name).arg(blank ? "every terminal of a gate needs an expression, connected by position (IEEE 1364-2005 7.1)"
                                                           : "the gate has " + std::to_string(terms.size()) + " terminal(s); this primitive needs " +
                                                                 (maxTerms == SIZE_MAX ? "at least " + std::to_string(minTerms) : std::to_string(minTerms)) + " (IEEE 1364-2005 7.2 to 7.9)");
      continue;
    }
    // An array of instances drives and reads bit by bit (7.1.6).
    uint32_t count = 1;
    if (rangeNode) {
      Dim r;
      if (!evalRange(scope, rangeNode, r)) continue;
      count = r.size();
    }
    for (uint32_t k = 0; k < count; ++k) {
      Gate g;
      g.kind = gk;
      g.scope = scope;
      g.node = c;
      g.str0 = s0;
      g.str1 = s1;
      bool ok = true;
      for (size_t t = 0; t < terms.size(); ++t) {
        if (t < nOut) {
          uint32_t l = bindLval(scope, terms[t], true, false);
          if (lvals[l].obj == kNone32) {
            ok = false;
            continue;
          }
          uint32_t bit = count > 1 && lvals[l].width == count ? sliceLval(l, count - 1 - k, 1) : kNone32;
          if (bit != kNone32) {
            l = bit;
          } else if (lvals[l].width != 1) {
            if (k == 0) err(DiagId::DigInstanceRule, terms[t]).arg(name).arg(count > 1 ? "an output terminal of an array of gates has one bit per gate (IEEE 1364-2005 7.1.6)" : "an output terminal of a gate is a scalar net (IEEE 1364-2005 7.1.6)");
            ok = false;
            continue;
          }
          g.outputs.push_back(l);
        } else {
          uint32_t e = noString(bindSelf(scope, terms[t], false), "as a number");
          if (exprs[e].isReal()) {
            err(DiagId::DigRealOperand, terms[t]).arg(tokText(ast.mainToken(NodeId(node)))).label("a gate terminal cannot be a real");
            ok = false;
            continue;
          }
          e = finish(e);
          if (count > 1 && exprs[e].width != 1 && exprs[e].width != count) {
            if (k == 0) err(DiagId::DigInstanceRule, terms[t]).arg(name).arg("a gate's input terminal is one bit, or one per instance of an array (IEEE 1364-2005 7.1.6)");
            ok = false;
            continue;
          }
          // A wider expression: its slice for an array of instances, else its least significant bit.
          if (count == 1) wideTerminal(terms[t], e);
          uint32_t lo = count > 1 && exprs[e].width == count ? count - 1 - k : 0;
          if (exprs[e].width != 1) {
            Expr part;
            part.op = EOp::PartSel;
            part.width = 1;
            part.a = e;
            part.b = lo;
            part.node = terms[t];
            e = addExpr(part);
          }
          g.inputs.push_back(e);
        }
      }
      if (!ok) continue;
      if (delayNode) g.delays = static_cast<uint8_t>(delayExprs(scope, delayNode, g.delay));
      driverScope = scope;
      for (uint32_t l : g.outputs) makeDrivers(l, g.outDrivers, g.str0, g.str1);
      uint32_t id = static_cast<uint32_t>(gates.size());
      std::vector<uint32_t> objs;
      for (uint32_t e : g.inputs) collectReads(e, objs);
      gates.push_back(std::move(g));
      std::sort(objs.begin(), objs.end());
      objs.erase(std::unique(objs.begin(), objs.end()), objs.end());
      for (uint32_t o : objs) watch(o, Watch{Watch::Gate, id});
    }
  }
  implicitNetsAllowed = saved;
}

// An instance of a user-defined primitive (8.6): like a gate whose function is the table.
void Sim::bindUdpInstance(uint32_t scope, uint32_t instNode, uint32_t body, uint32_t udpIndex) {
  const elab::Udp& u = udps[udpIndex];
  std::string udpName(symText(u.name));
  if (kind(body) != NodeKind::InstanceBody) return;
  // Strength and delays: `udp (strong0, weak1) #(1, 2) u (...)`.
  uint8_t s0 = 6, s1 = 6;
  uint32_t delay[3] = {kNone32, kNone32, kNone32};
  uint8_t nDelays = 0;
  if (uint32_t l = ast.lhs(NodeId(instNode)); l != 0) {
    if (kind(l) == NodeKind::Delay) {
      nDelays = static_cast<uint8_t>(delayExprs(scope, l, delay));
    } else if (kind(l) == NodeKind::ParamAssigns) {
      for (uint32_t c : ast.list(NodeId(l))) {
        if (kind(c) == NodeKind::Strength) {
          strengthOf(c, s0, s1);
        } else if (kind(c) == NodeKind::Delay) {
          nDelays = static_cast<uint8_t>(delayExprs(scope, c, delay));
        } else if (kind(c) == NodeKind::ParamAssign) {
          err(DiagId::DigInstanceRule, c).arg(udpName).arg("a UDP has no parameters (IEEE 1364-2005 8.6)");
          return;
        } else if (nDelays < 3) {
          uint32_t e = noString(bindSelf(scope, c, false), "as a number");
          delay[nDelays++] = exprs[e].isReal() ? e : finish(e);
        }
      }
    }
  }
  if (nDelays > 2) {
    err(DiagId::DigInstanceRule, instNode).arg(udpName).arg("a UDP instance takes at most two delays, rise and fall (IEEE 1364-2005 8.6)");
    return;
  }
  if (!u.valid) return;   // its definition was refused
  std::vector<uint32_t> terms;
  uint32_t rangeNode = 0;
  for (uint32_t t : ast.list(NodeId(body))) {
    if (kind(t) == NodeKind::Range) rangeNode = t;
    else terms.push_back(t);
  }
  std::string name = tokKind(ast.mainToken(NodeId(body))) == TK::Identifier ? std::string(tokText(ast.mainToken(NodeId(body)))) : udpName;
  for (uint32_t t : terms)
    if (kind(t) == NodeKind::PortConn) {
      err(DiagId::DigInstanceRule, t).arg(name).arg("the terminals of a UDP instance are connected by position (IEEE 1364-2005 8.6)");
      return;
    }
  if (terms.size() != u.inputs + 1) {
    err(DiagId::DigInstanceRule, body).arg(name).arg("the UDP `" + udpName + "` has " + std::to_string(u.inputs + 1) + " terminal(s), " + std::to_string(terms.size()) +
                                                    " are connected (IEEE 1364-2005 8.6)");
    return;
  }
  uint32_t count = 1;
  if (rangeNode) {
    Dim r;
    if (!evalRange(scope, rangeNode, r)) return;
    count = r.size();
  }
  bool saved = implicitNetsAllowed;
  implicitNetsAllowed = true;
  for (uint32_t k = 0; k < count; ++k) {
    Gate g;
    g.kind = GateKind::Udp;
    g.udp = udpIndex;
    g.scope = scope;
    g.node = body;
    g.str0 = s0;
    g.str1 = s1;
    g.delays = nDelays;
    for (int i = 0; i < 3; ++i) g.delay[i] = delay[i];
    g.state = u.sequential ? u.initial : Bit::X;
    g.udpState = g.state;
    bool ok = true;
    for (size_t t = 0; t < terms.size(); ++t) {
      if (kind(terms[t]) == NodeKind::EmptyArg) {
        err(DiagId::DigInstanceRule, body).arg(name).arg("every terminal of a UDP instance is an expression (IEEE 1364-2005 8.6, A.5.4)");
        ok = false;
        break;
      }
      if (t == 0) {
        uint32_t l = bindLval(scope, terms[t], true, false);
        if (lvals[l].obj == kNone32) {
          ok = false;
          continue;
        }
        uint32_t bit = count > 1 && lvals[l].width == count ? sliceLval(l, count - 1 - k, 1) : kNone32;
        if (bit != kNone32) {
          l = bit;
        } else if (lvals[l].width != 1) {
          err(DiagId::DigInstanceRule, terms[t]).arg(name).arg("the output terminal of a UDP is a scalar net (IEEE 1364-2005 8.6)");
          ok = false;
          continue;
        }
        g.outputs.push_back(l);
        continue;
      }
      uint32_t e = noString(bindSelf(scope, terms[t], false), "as a number");
      if (exprs[e].isReal()) {
        err(DiagId::DigRealOperand, terms[t]).arg(udpName).label("a UDP terminal cannot be a real");
        ok = false;
        continue;
      }
      e = finish(e);
      if (count > 1 && exprs[e].width != 1 && exprs[e].width != count) {
        if (k == 0) err(DiagId::DigInstanceRule, terms[t]).arg(name).arg("an input terminal of a UDP is one bit, or one per instance of an array (IEEE 1364-2005 7.1.6)");
        ok = false;
        continue;
      }
      if (count == 1) wideTerminal(terms[t], e);
      uint32_t lo = count > 1 && exprs[e].width == count ? count - 1 - k : 0;
      if (exprs[e].width != 1) {
        Expr part;
        part.op = EOp::PartSel;
        part.width = 1;
        part.a = e;
        part.b = lo;
        part.node = terms[t];
        e = addExpr(part);
      }
      g.inputs.push_back(e);
    }
    if (!ok) continue;
    g.lastInputs.assign(g.inputs.size(), Bit::X);
    driverScope = scope;
    for (uint32_t l : g.outputs) makeDrivers(l, g.outDrivers, g.str0, g.str1);
    uint32_t id = static_cast<uint32_t>(gates.size());
    std::vector<uint32_t> objs;
    for (uint32_t e : g.inputs) collectReads(e, objs);
    gates.push_back(std::move(g));
    std::sort(objs.begin(), objs.end());
    objs.erase(std::unique(objs.begin(), objs.end()), objs.end());
    for (uint32_t o : objs) watch(o, Watch{Watch::Gate, id});
  }
  implicitNetsAllowed = saved;
}

}  // namespace vams::dig
