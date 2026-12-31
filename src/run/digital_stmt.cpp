// Digital elaboration, part 3: behaviour. Statements become flat instruction lists (one per process, task and
// function) that the kernel interprets and can suspend at any timing control (IEEE 1364-2005 clauses 9 and 10). Start
// at compileProcess; continuous assignments and ports: digital_ports.cpp, primitives: digital_gates.cpp.
#include <algorithm>
#include <numeric>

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
      err(DiagId::DigNotAllowed, d)
          .arg("a fourth delay value")
          .arg("here: a delay has at most three values (IEEE 1364-2005 7.14)");
      break;
    }
    uint32_t e = noString(bindSelf(scope, d, false), "as a number");
    out[n] = exprs[e].isReal() ? e : finish(e);
    if (vpiOn && kind(unwrap(d)) == NodeKind::MinTypMax)
      mtmDelays[out[n]] = {scope, unwrap(d)};  // VPI hook: vpi_get_delays with mtm_flag
    ++n;
  }
  // Annex D.3 to D.6: gates, continuous assignments and nets of the module.
  const uint32_t module = moduleOfScope(scope);
  const uint8_t mode = structural ? scopes[module].delayMode : 0;
  if (mode == 4 || (mode == 1 && hasPaths(module))) {
    n = 0;
  } else if (mode == 3) {  // one simulation time unit, unless the delay is 0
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
    case NodeKind::AlwaysBlock: compileProcess(scope, node); break;
    case NodeKind::ContinuousAssign: bindContAssign(scope, node, 0, 0); break;
    case NodeKind::AssignGroup: {
      uint32_t strength = 0, delay = 0;
      for (uint32_t c : ast.list(NodeId(node))) {
        if (kind(c) == NodeKind::Strength) {
          strength = c;
          if (!checkDriveStrength(c, false)) return;
        } else if (kind(c) == NodeKind::Delay)
          delay = c;
        else if (kind(c) == NodeKind::ContinuousAssign)
          bindContAssign(scope, c, strength, delay);
      }
      break;
    }
    case NodeKind::GateInst: bindGate(scope, node); break;
    case NodeKind::SpecifyBlock: bindSpecify(scope, node); break;
    default: break;
  }
}

// What the instructions from `from` on read: the operands of the statement they were made of (9.7.5).
std::vector<uint32_t> Sim::readsOf(const Code& code, size_t from) const {
  std::vector<uint32_t> objs;
  for (size_t i = from; i < code.ins.size(); ++i) readsOf(code.ins[i], objs);
  return objs;
}
void Sim::readsOf(const Instr& in, std::vector<uint32_t>& objs) const {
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
    case SOp::WaitCond: collectReads(in.b, objs); break;
    case SOp::AssignTemp: collectLvalReads(in.a, objs); break;
    case SOp::Case:  // the selector; [n, (expression, target) ...]
      collectReads(in.a, objs);
      for (uint32_t k = 0; k < extra[in.b]; k += 2) collectReads(extra[in.b + 1 + k], objs);
      break;
    case SOp::SysTask:
      for (uint32_t k = 0; k < extra[in.b]; ++k) collectReads(extra[in.b + 1 + k], objs);
      break;
    case SOp::CallTask:  // [n, (port, argument) ...]
      for (uint32_t k = 0; k < extra[in.b]; ++k) collectReads(extra[in.b + 1 + 2 * k + 1], objs);
      break;
    default: break;
  }
}

// The event control of `@*`: a change of any of `objs` (9.7.5).
void Sim::implicitEvents(uint32_t control, std::vector<uint32_t> objs, uint32_t node) {
  std::ranges::sort(objs);
  objs.erase(std::unique(objs.begin(), objs.end()), objs.end());
  EventControl& c = eventControls[control];
  for (uint32_t o : objs) {
    c.items.push_back(EventItem{readExpr(o, node), 4});
    c.deps.push_back({o});
  }
}

// Whether `always @(list)` is `always @*` with the list written out: it names whatever the statement reads and no edge, and the
// statement does nothing but compute with `=`. What it has written itself it may read. (A count of the changes, `n = n + 1`, reads
// first, and is none.)
bool Sim::isWrittenOutStar(uint32_t control, const Code& code, size_t from) const {
  std::vector<uint32_t> known, reads;
  for (const EventItem& it : eventControls[control].items)
    if (it.edge != 0) return false;
  for (const std::vector<uint32_t>& deps : eventControls[control].deps)
    known.insert(known.end(), deps.begin(), deps.end());
  if (std::ranges::any_of(known, [&](uint32_t o) { return objects[o].kind == ObjKind::Event; })) return false;
  auto writes = [&](auto&& self, uint32_t lval) -> void {
    const LVal& l = lvals[lval];
    if (l.op != LOp::Concat) return known.push_back(l.obj);
    for (uint32_t i = 0; i < extra[l.a]; ++i) self(self, extra[l.a + 1 + i]);
  };
  bool some = false;
  for (size_t i = from; i < code.ins.size(); ++i) {
    const Instr& in = code.ins[i];
    switch (in.op) {
      case SOp::Assign:
      case SOp::Jump:
      case SOp::JumpIfNot:
      case SOp::Case:
      case SOp::RepeatBegin:
      case SOp::RepeatTest:
      case SOp::ScopeEnter:
      case SOp::ScopeLeave: break;
      default: return false;
    }
    reads.clear();
    readsOf(in, reads);
    some = some || !reads.empty();
    if (!std::ranges::all_of(reads, [&](uint32_t o) { return std::ranges::contains(known, o); })) return false;
    if (in.op == SOp::Assign) writes(writes, in.a);
  }
  return some;
}

void Sim::compileProcess(uint32_t scope, uint32_t node) {
  Code code;
  currentRoutine = kNone32;
  inFunction = false;
  uint8_t always = 0;
  switch (kind(node)) {
    case NodeKind::InitialBlock:
      compileStmt(scope, ast.lhs(NodeId(node)), code);
      emit(code, SOp::EndThread, scope, node);
      break;
    case NodeKind::AlwaysBlock: {
      always = 1;
      uint32_t ec = ast.lhs(NodeId(node)), body = ast.rhs(NodeId(node));
      if (ec != 0) {
        uint32_t wait = emit(code, SOp::WaitEvent, scope, node);
        uint32_t from = static_cast<uint32_t>(code.ins.size());
        compileStmt(scope, body, code);
        code.ins[wait].a = compileEventControl(scope, ec);
        if (ast.list(NodeId(ec)).empty())
          implicitEvents(code.ins[wait].a, readsOf(code, from), node), always = kRunsAtStart;
        else if (isWrittenOutStar(code.ins[wait].a, code, from))
          always = kRunsAtStart;
      } else {
        compileStmt(scope, body, code);
      }
      emit(code, SOp::Jump, scope, node, 0);
      break;
    }
    case NodeKind::Declarator:  // reg r = value;  (6.2.1: as if by an initial construct)
      compileInitialValue(scope, node, code);
      emit(code, SOp::EndThread, scope, node);
      break;
    default: return;
  }
  startsAs.push_back(kind(node) == NodeKind::Declarator ? Start::Value
                     : !always                          ? Start::Initial
                     : ast.lhs(NodeId(node)) != 0       ? Start::Waiting
                                                        : Start::Running);
  codes.push_back(std::move(code));
  processes.emplace_back(static_cast<uint32_t>(codes.size() - 1), scope);
  processIsAlways.push_back(always);
}

// In what order the processes start at time 0. The standard leaves it open (11.4.2); this is Verilator's order: the values of
// declarations, which are no edges; every `always @(...)`, which then sees what an `initial` changes, wherever the two stand; the
// `initial` blocks; every other `always` (`always begin @(...) ... end` too). Within each of the four in the order of the source.
void Sim::orderProcesses() {
  std::vector<uint32_t> order(processes.size());
  std::iota(order.begin(), order.end(), 0u);
  std::ranges::stable_sort(order, {}, [&](uint32_t i) { return startsAs[i]; });
  const auto was = processes;
  const std::vector<uint8_t> wasAlways = processIsAlways;
  for (size_t i = 0; i < order.size(); ++i) processes[i] = was[order[i]], processIsAlways[i] = wasAlways[order[i]];
  startsAs.clear();
}

void Sim::compileInitialValue(uint32_t scope, uint32_t node, Code& code) {
  auto it = scopes[scope].names.find(tokSym(ast.mainToken(NodeId(node))).v);
  if (it == scopes[scope].names.end() || it->second.kind != Entity::Object) return;
  const uint32_t obj = it->second.id, value = ast.list(NodeId(node)).back();
  if (kind(value) == NodeKind::AssignPattern || kind(value) == NodeKind::PatternRepeat) {
    std::vector<uint32_t> index(objects[obj].dims.size());
    assignPattern(scope, node, value, obj, index, 0, code);
    return;
  }
  const uint32_t to = wholeLval(obj, node);
  emit(code, SOp::Assign, scope, node, to,
       bindAssignRhs(scope, value, lvals[to].width, lvals[to].isReal, lvals[to].isString));
}

// Verilog-AMS 3.2, 4.2.14: the elements of array `obj` below index[0, level) from an assignment pattern, one assignment
// each. False after an error.
bool Sim::assignPattern(uint32_t scope, uint32_t node, uint32_t pattern, uint32_t obj, std::vector<uint32_t>& index,
                        size_t level, Code& code) {
  const elab::Dim dim = objects[obj].dims[level];
  const std::string name(symText(objects[obj].name));
  std::vector<uint32_t> items;
  if (kind(pattern) == NodeKind::PatternRepeat) {
    int64_t n = 0;
    if (!constInt(scope, ast.lhs(NodeId(pattern)), n, "the count of an assignment pattern")) return false;
    std::span<const uint32_t> one = ast.list(NodeId(ast.rhs(NodeId(pattern))));
    if (n > 0 && n <= dim.size() && static_cast<uint64_t>(n) * one.size() <= dim.size())
      for (int64_t i = 0; i < n; ++i) items.insert(items.end(), one.begin(), one.end());
  } else {
    std::span<const uint32_t> all = ast.list(NodeId(pattern));
    items.assign(all.begin(), all.end());
  }
  if (items.size() != dim.size()) {
    err(DiagId::DigDeclRule, pattern)
        .arg(name)
        .arg("its assignment pattern has another number of elements than the array dimension, " +
             std::to_string(dim.size()) + " (LRM 4.2.14)");
    return false;
  }
  const size_t dims = index.size();
  for (size_t i = 0; i < items.size(); ++i) {
    const int64_t at = dim.left + (dim.left <= dim.right ? 1 : -1) * static_cast<int64_t>(i);
    index[level] = addConst(LogicVec::fromInt(32, at), true, items[i]);
    const bool nested = kind(items[i]) == NodeKind::AssignPattern || kind(items[i]) == NodeKind::PatternRepeat;
    if (nested != (level + 1 < dims)) {
      err(DiagId::DigDeclRule, items[i])
          .arg(name)
          .arg("its assignment pattern is not nested as the array has dimensions, " + std::to_string(dims) +
               " (LRM 4.2.14)");
      return false;
    }
    if (nested) {
      if (!assignPattern(scope, node, items[i], obj, index, level + 1, code)) return false;
      continue;
    }
    const uint32_t to = wholeLval(obj, node);
    Value v;
    if (!lvals[to].isString && !constValue(scope, items[i], v, true)) {
      err(DiagId::ConstNotConstant, items[i])
          .arg("the declaration assignment of a variable")
          .label("a constant expression is required here (LRM 3.2)");
      return false;
    }
    lvals[to].op = LOp::Elem;
    lvals[to].index = addExtra(index);
    emit(code, SOp::Assign, scope, node, to,
         bindAssignRhs(scope, items[i], lvals[to].width, lvals[to].isReal, lvals[to].isString));
  }
  return true;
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
      if (obj.kind == ObjKind::Real)
        ort(o).slot = nr, nr += obj.count;
      else
        ort(o).slot = nv, nv += obj.count;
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
  err(DiagId::DigNotAllowed, node)
      .arg(what)
      .arg("in a function: a function executes in zero simulation time (IEEE 1364-2005 10.4.4)");
  return false;
}

bool Sim::continuousInFunction(uint32_t node) {
  if (inFunction)
    err(DiagId::DigNotAllowed, node)
        .arg("a procedural continuous assignment")
        .arg("in a function (IEEE 1364-2005 10.4.4)");
  return inFunction;
}

// @(a or posedge b), @name; of @* the list is empty: implicitEvents.
uint32_t Sim::compileEventControl(uint32_t scope, uint32_t node) {
  EventControl ec;
  for (uint32_t item : ast.list(NodeId(node))) {
    if (kind(item) != NodeKind::EventExpr) continue;
    TK first = tokKind(ast.mainToken(NodeId(item)));
    if (first == TK::KwDriverUpdate) {  // Verilog-AMS 9.22.5 (src/dig/driver_access.cpp)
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
    if (!exprs[e].isReal())
      e = finish(e);
    else if (it.edge != 0)
      err(DiagId::DigNotAllowed, item)
          .arg("an edge of a real expression")
          .arg("in an event control (IEEE 1364-2005 9.7.2)");
    it.expr = e;
    std::vector<uint32_t> deps;
    collectReads(e, deps);
    ec.items.push_back(it);
    ec.deps.push_back(std::move(deps));
  }
  eventControls.push_back(std::move(ec));
  return static_cast<uint32_t>(eventControls.size() - 1);
}

void Sim::compileTrigger(uint32_t scope, uint32_t node, Code& code) {
  if (inFunction) {
    err(DiagId::DigNotAllowed, node).arg("an event trigger").arg("in a function (IEEE 1364-2005 10.4.4)");
    return;
  }
  bool savedEv = eventContext;
  eventContext = true;
  uint32_t l = bindLval(scope, ast.lhs(NodeId(node)), false, false);
  eventContext = savedEv;
  if (lvals[l].obj != kNone32 && objects[lvals[l].obj].kind != ObjKind::Event)
    err(DiagId::DigNotAllowed, node)
        .arg("triggering `" + std::string(symText(objects[lvals[l].obj].name)) + "`")
        .arg("because it is not a named event (IEEE 1364-2005 9.7.3)");
  else if (lvals[l].obj != kNone32)
    eventDeclared(scope, ast.lhs(NodeId(node)), objects[lvals[l].obj]);
  emit(code, SOp::Trigger, scope, node, l);
}

void Sim::compileDisable(uint32_t scope, uint32_t node, Code& code) {
  Entity e = lookupHier(scope, ast.lhs(NodeId(node)), nullptr, false);
  if (e.kind == Entity::Task) e = Entity{Entity::Scope, routines[e.id].scope};
  if (e.kind == Entity::Function) {
    err(DiagId::DigNotAllowed, node).arg("disabling a function").arg("(IEEE 1364-2005 9.6.2: a task or a named block)");
    return;
  }
  if (e.kind != Entity::Scope) {
    if (e.kind != Entity::None)
      err(DiagId::DigNotAllowed, node)
          .arg("disabling `" + pathText(scope, ast.lhs(NodeId(node))) + "`")
          .arg("because it is not a task or a named block (IEEE 1364-2005 9.6.2)");
    return;
  }
  emit(code, SOp::Disable, scope, node, e.id);
}

void Sim::compileRepeat(uint32_t scope, uint32_t node, Code& code) {
  uint32_t count = noString(bindSelf(scope, ast.lhs(NodeId(node)), false), "as a number");
  emit(code, SOp::RepeatBegin, scope, node, 0, exprs[count].isReal() ? count : finish(count));
  uint32_t test = emit(code, SOp::RepeatTest, scope, node);
  if (vpi) {  // cbStmt: on every iteration after the first (Table 27-6), so these have a place of their own
    const uint32_t body = static_cast<uint32_t>(code.ins.size());
    compileStmt(scope, ast.rhs(NodeId(node)), code);
    const uint32_t again = emit(code, SOp::RepeatTest, scope, node);
    code.starts.emplace_back(static_cast<uint32_t>(code.ins.size()), node);
    emit(code, SOp::Jump, scope, node, body);
    code.ins[test].a = code.ins[again].a = static_cast<uint32_t>(code.ins.size());
    return;
  }
  compileStmt(scope, ast.rhs(NodeId(node)), code);
  emit(code, SOp::Jump, scope, node, test);
  code.ins[test].a = static_cast<uint32_t>(code.ins.size());
}

// ---- statements --------------------------------------------------------------------------------------
void Sim::compileStmt(uint32_t scope, uint32_t node, Code& code) {
  if (node == 0) return;
  node = unwrap(node);
  if (vpi) code.starts.emplace_back(static_cast<uint32_t>(code.ins.size()), node);
  switch (kind(node)) {
    case NodeKind::Block:
    case NodeKind::ParBlock: compileBlock(scope, node, code); break;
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
    case NodeKind::Case: compileCase(scope, node, code); break;
    case NodeKind::For: {
      std::span<const uint32_t> parts = ast.list(NodeId(node));
      if (parts.size() != 4) break;
      compileStmt(scope, parts[0], code);
      uint32_t top = static_cast<uint32_t>(code.ins.size());
      uint32_t jf = emit(code, SOp::JumpIfNot, scope, node, 0, bindCondition(scope, parts[1]));
      compileStmt(scope, parts[3], code);
      if (vpi)
        code.starts.emplace_back(static_cast<uint32_t>(code.ins.size()),
                                 node);  // cbStmt: before each increment, too (Table 27-6)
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
    case NodeKind::Repeat: compileRepeat(scope, node, code); break;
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
      code.ins[wait].a = compileEventControl(scope, ecNode);
      if (ast.list(NodeId(ecNode)).empty()) implicitEvents(code.ins[wait].a, readsOf(code, from), node);
      break;
    }
    case NodeKind::Wait: {
      timingAllowed(node, "a `wait` statement");
      emit(code, SOp::WaitCond, scope, node, 0, bindCondition(scope, ast.lhs(NodeId(node))));
      compileStmt(scope, ast.rhs(NodeId(node)), code);
      break;
    }
    case NodeKind::Assign:
    case NodeKind::NonBlockingAssign: compileAssign(scope, node, code); break;
    case NodeKind::EventTrigger: compileTrigger(scope, node, code); break;
    case NodeKind::Disable: compileDisable(scope, node, code); break;
    case NodeKind::ProcAssign:
    case NodeKind::Force: {
      bool force = kind(node) == NodeKind::Force;
      if (continuousInFunction(node)) break;
      uint32_t l = bindLval(scope, ast.lhs(NodeId(node)), false, !force);
      if (!checkContinuousTarget(l, force, node)) break;
      uint32_t e = bindAssignRhs(scope, ast.rhs(NodeId(node)), lvals[l].width, lvals[l].isReal, lvals[l].isString);
      if (readsAutomatic(e)) {
        err(DiagId::DigNotAllowed, node)
            .arg(std::string(force ? "a force" : "a procedural continuous assignment") +
                 " that reads an automatic variable")
            .arg("(IEEE 1364-2005 10.2.3: it cannot name a variable of an automatic task or function)");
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
    case NodeKind::TaskEnable: compileCall(scope, node, code); break;
    case NodeKind::Error: break;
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
    if (ck == NodeKind::Label || ck == NodeKind::WireDecl || ck == NodeKind::VarDecl || ck == NodeKind::EventDecl ||
        ck == NodeKind::ParamGroup)
      continue;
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
    code.ins[enter].b = static_cast<uint32_t>(code.ins.size());  // a disable continues after the block
  }
}

void Sim::compileCase(uint32_t scope, uint32_t node, Code& code) {
  std::span<const uint32_t> items = ast.list(NodeId(node));
  if (items.empty()) return;
  TK kw = tokKind(ast.mainToken(NodeId(node)));
  const std::vector<uint32_t> all = bindCase(scope, node, false);
  std::vector<std::pair<size_t, uint32_t>> itemExprs;  // (index in `all`, statement)
  uint32_t defaultStmt = 0;
  bool hasDefault = false;
  for (uint32_t item : items.subspan(1)) {
    if (kind(item) == NodeKind::CaseDefault) {
      if (hasDefault)
        err(DiagId::DigNotAllowed, item).arg("a second `default`").arg("in a case statement (IEEE 1364-2005 9.5)");
      hasDefault = true;
      defaultStmt = ast.lhs(NodeId(item));
      continue;
    }
    if (kind(item) != NodeKind::CaseItem) continue;
    std::span<const uint32_t> parts = ast.list(NodeId(item));
    for (size_t k = 0; k + 1 < parts.size(); ++k) itemExprs.emplace_back(itemExprs.size() + 1, parts.back());
  }
  uint32_t ci = emit(code, SOp::Case, scope, node, all[0], 0, 0,
                     static_cast<uint8_t>(kw == TK::KwCasez   ? 1
                                          : kw == TK::KwCasex ? 2
                                                              : 0));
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
  bool element =
      !o.dims.empty() && constIndex &&
      (lv.op == LOp::Elem || ((lv.op == LOp::Bit || lv.op == LOp::Part) && (lv.op == LOp::Part || isConstExpr(lv.a))));
  bool ok = o.kind == ObjKind::Net ? (force && (whole || element ||
                                                ((lv.op == LOp::Bit || lv.op == LOp::Part) && o.dims.empty() &&
                                                 (lv.op == LOp::Part || isConstExpr(lv.a)))))
                                   : whole;
  if (!ok) {
    err(DiagId::DigAssignTarget, node)
        .arg(force ? "force or release" : "procedural continuous assignment")
        .arg(symText(o.name))
        .arg(force ? "not a whole variable, nor a net or a constant select of one (IEEE 1364-2005 9.3.2)"
                   : "not a whole variable: assign names one whole variable or a concatenation of them (IEEE 1364-2005 "
                     "9.3.1)");
    return false;
  }
  if (o.isAuto) {
    err(DiagId::DigNotAllowed, node)
        .arg("a procedural continuous assignment to an automatic variable")
        .arg("(IEEE 1364-2005 10.2.3)");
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
      err(DiagId::DigNotAllowed, node)
          .arg("a non-blocking assignment to an automatic variable")
          .arg("(IEEE 1364-2005 10.2.3, 10.4.2)");
  }
  if (timing == 0) {
    emit(code, nb ? SOp::AssignNB : SOp::Assign, scope, node, l, e, kNone32);
    return;
  }
  timingAllowed(node, "an intra-assignment timing control");
  // The right-hand side is evaluated first, the timing control runs, then the value is
  // assigned (9.2.1). Non-blocking: the same, without holding the process up (9.2.2).
  uint32_t tk = 0, a = 0, b = 0;  // kind: 1 delay, 2 event, 3 repeat event
  switch (kind(timing)) {
    case NodeKind::Delay: {
      uint32_t d[3];
      if (delayExprs(scope, timing, d, false) == 0) return;
      tk = 1, a = d[0];
      break;
    }
    case NodeKind::EventControl:
      tk = 2, a = compileEventControl(scope, timing);
      for (const EventItem& it : eventControls[a].items)
        if (readsAutomatic(it.expr))
          err(DiagId::DigNotAllowed, timing)
              .arg("an intra-assignment event control that reads an automatic variable")
              .arg("(IEEE 1364-2005 10.2.3: it cannot name a variable of an automatic task or function)");
      break;
    case NodeKind::RepeatEvent: {
      uint32_t count = noString(bindSelf(scope, ast.lhs(NodeId(timing)), false), "as a number");
      tk = 3, a = compileEventControl(scope, ast.rhs(NodeId(timing))),
      b = exprs[count].isReal() ? count : finish(count);
      break;
    }
    default: return;
  }
  // `x = @* a + b;`, `y = repeat (2) @(*) b;`: the implicit list is what the assignment
  // reads, the right-hand side and the indices of the left (IEEE 1364-2005 9.7.5).
  if (uint32_t ec = kind(timing) == NodeKind::RepeatEvent ? ast.rhs(NodeId(timing)) : timing;
      (tk == 2 || tk == 3) && ast.list(NodeId(ec)).empty()) {
    std::vector<uint32_t> objs;
    collectReads(e, objs);
    collectLvalReads(l, objs);
    implicitEvents(a, std::move(objs), node);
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

// The value of a function enabled as a task is dropped.
void Sim::dropValue(uint32_t scope, uint32_t node, uint32_t expr, Code& code) {
  emit(code, SOp::Eval, scope, node, 0, expr);
  emit(code, SOp::Jump, scope, node, static_cast<uint32_t>(code.ins.size() + 1), 0, 0,
       1);  // flags 1: pop the temporary
}

// A system task or function of a VPI application (27.34). Its arguments are bound but evaluated only when the
// application reads them (26.6.19).
void Sim::compileUserSystf(uint32_t scope, uint32_t node, const UserSys& u, Code& code) {
  const uint32_t call = ast.lhs(NodeId(node));
  if (u.isFunction)
    return dropValue(scope, node, bindUserSysCall(scope, call, u, tokText(ast.mainToken(NodeId(call))), false), code);
  const uint32_t list = addExtra(bindSysArgs(scope, call, false, "as an argument of a VPI application's task"));
  emit(code, SOp::SysTask, scope, node, kUserSys | u.index, list, vpiTaskSite(scope, call, u.index, list));
}

void Sim::compileSysTask(uint32_t scope, uint32_t node, Code& code) {
  const uint32_t call = ast.lhs(NodeId(node)), nameTok = ast.mainToken(NodeId(call));
  const std::string_view name = tokText(nameTok);
  if (const UserSys* u = userSystf(name)) return compileUserSystf(scope, node, *u, code);
  const uint32_t id = sysTaskId(name);
  if (id == kNone32) {
    if (sysFuncId(name) != kNone32)
      dropValue(scope, node, bindSysCall(scope, call, false), code);
    else if (checkForm(name))
      errTok(DiagId::DigNotAllowed, nameTok)
          .arg("the timing check `" + std::string(name) + "`")
          .arg("in a procedure: timing checks are written in specify blocks (IEEE 1364-2005 15.1)");
    else
      errTok(DiagId::DigUnsupported, nameTok)
          .arg("the system task `" + std::string(name) + "`")
          .help("the task of a VPI application is known with --vpi=<lib.so>");
    return;
  }
  const Sys task = static_cast<Sys>(id);
  routineArgs = task == Sys::List || task == Sys::SetScope;
  const std::vector<uint32_t> bound = bindSysArgs(scope, call, false);
  routineArgs = false;
  checkSystemCall(call, id, bound);
  const bool monitor = task == Sys::Monitor || task == Sys::Monitorb || task == Sys::Monitoro ||
                       task == Sys::Monitorh || task == Sys::Fmonitor || task == Sys::Fmonitorb ||
                       task == Sys::Fmonitoro || task == Sys::Fmonitorh;
  if (monitor)
    for (uint32_t b : bound)
      if (exprs[b].op != EOp::Empty && exprs[b].op != EOp::Scope && readsAutomatic(b)) {
        err(DiagId::DigNotAllowed, exprs[b].node)
            .arg("an automatic variable in `" + std::string(name) + "`")
            .arg("(IEEE 1364-2005 10.2.3: it may be gone when the monitor looks)");
        break;
      }
  emit(code, SOp::SysTask, scope, node, id, addExtra(bound), call);
}

// A task enable: a system task or a user task.
void Sim::compileCall(uint32_t scope, uint32_t node, Code& code) {
  uint32_t call = ast.lhs(NodeId(node));
  uint32_t nameTok = ast.mainToken(NodeId(call));
  if (kind(call) == NodeKind::Call && tokKind(nameTok) == TK::SystemIdentifier)
    return compileSysTask(scope, node, code);
  std::span<const uint32_t> args = ast.list(NodeId(call));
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
    err(DiagId::DigBadCall, node)
        .arg(nameText)
        .arg(ent.kind == Entity::Function
                 ? "a function is called in an expression; it cannot be enabled like a task (IEEE 1364-2005 10.4.3)"
                 : "it is not a task");
    return;
  }
  if (inFunction) {
    err(DiagId::DigNotAllowed, node).arg("enabling a task").arg("in a function (IEEE 1364-2005 10.4.4)");
    return;
  }
  const Routine r = routines[ent.id];
  if (args.size() != r.ports.size()) {
    err(DiagId::DigBadCall, node)
        .arg(nameText)
        .arg("it has " + std::to_string(r.ports.size()) + " port(s), but " + std::to_string(args.size()) +
             " argument(s) are given (IEEE 1364-2005 10.2.2)");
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
  extra.append(list.begin(), list.end());
  emit(code, SOp::CallTask, scope, node, ent.id, at);
}

}  // namespace vams::dig
