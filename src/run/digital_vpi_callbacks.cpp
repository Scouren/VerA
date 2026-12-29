// The digital VPI host (digital_vpi.h). Callbacks (IEEE 1364-2005 27.33): what they watch, and the hooks through
// which the kernel calls them.
#include "digital_vpi.h"

namespace vams::dig {

// The time a callback reports: the present one in the unit of `scope`, in the form it was registered with. Nothing with
// vpiSuppressTime, nor without a time structure unless the reason gives one all the same (`always`).
Sim::VpiHost::Moment Sim::VpiHost::momentOf(const vpi::Callback& cb, uint32_t scope, bool always) {
  Moment m;
  m.given = cb.hasTime ? cb.time.type != vpiSuppressTime : always;
  m.time.type = cb.hasTime && cb.time.type == vpiScaledRealTime ? vpiScaledRealTime : vpiSimTime;
  fillTime(m.time, s.now, scope);
  return m;
}

// ---- actions of the run's statements (27.33.1, 27.33.3) --------------------------------------------------
bool Sim::VpiHost::stmtReads(Obj* stmt, uint32_t id) {
  uint32_t node = static_cast<uint32_t>(stmt->a), scope = static_cast<uint32_t>(stmt->b);
  uint32_t rhs = s.ast.rhs(NodeId(node));
  if (!rhs) return false;
  bool found = false;
  auto walk = [&](auto&& self, uint32_t n) -> void {
    if (found || !n) return;
    if (s.kind(n) == NodeKind::Ident) {
      if (Obj* o = nameFrom(scope, std::string(s.tokText(s.ast.mainToken(NodeId(n)))));
          o && isObject(o) && s.rep(static_cast<uint32_t>(o->a)) == s.rep(id))
        found = true;
      return;
    }
    s.ast.forEachChild(NodeId(n), [&](NodeId c) { self(self, c.v); });
  };
  walk(walk, rhs);
  return found;
}

void Sim::VpiHost::overrideDone(int32_t reason, Obj* stmt, Obj* what) {
  const uint32_t target = what ? static_cast<uint32_t>(what->a) : kNone32;
  if (target != kNone32) {
    uint32_t key = s.rep(target);
    if (reason == cbForce) {
      if (stmt)
        activeForce[key] = stmt;
      else  // a force from the application replaces the statement's
        activeForce.erase(key);
    } else if (reason == cbRelease) {
      activeForce.erase(key);
    } else if (reason == cbAssign) {
      activeAssign[key] = stmt;
    } else if (reason == cbDeassign) {
      activeAssign.erase(key);
    }
  }
  Vpi& v = V();
  v.eachCallback([&](vpi::Callback& cb) {
    if (cb.data.reason != reason) return;
    Obj* on = cb.data.obj ? v.obj(cb.data.obj) : nullptr;
    if (on && (target == kNone32 || s.rep(static_cast<uint32_t>(on->a)) != s.rep(target))) return;
    if (on && ((on->c && what->c && on->c != what->c) || (on->b && what->b && on->b != what->b)))
      return;  // another element or bit
    const Moment at = momentOf(cb, target == kNone32 ? kNone32 : s.objects[target].scope, true);
    s_vpi_value val{};
    s_vpi_value* vp = nullptr;
    if (target != kNone32 && cb.hasValue && cb.value.format != vpiSuppressVal) {  // the resultant value of the target
      val.format = cb.value.format;
      v.clearError();
      getValue(what, &val);
      if (!v.hasError()) vp = &val;
      v.clearError();
    }
    v.fire(cb, stmt ? stmt : what, at.get(), vp);
  });
}

void Sim::VpiHost::scopeDisabled(uint32_t scope, Obj* stmt) {
  Vpi& v = V();
  v.eachCallback([&](vpi::Callback& cb) {
    if (cb.data.reason != cbDisable) return;
    Obj* on = cb.data.obj ? v.obj(cb.data.obj) : nullptr;
    if (on && on->a != scope) return;
    s_vpi_time t{};
    t.type = vpiSimTime;
    fillTime(t, s.now, scope);
    v.fire(cb, stmt ? stmt : scopeHandle(scope), &t, nullptr);
  });
}

void Sim::VpiHost::tchkViolated(uint32_t id) {
  Vpi& v = V();
  v.eachCallback([&](vpi::Callback& cb) {
    if (cb.data.reason != cbTchkViolation) return;
    s_vpi_time t{};
    t.type = vpiSimTime;
    fillTime(t, s.now, s.timingChecks[id].scope);
    v.fire(cb, make(vpiTchk, id), &t, nullptr);
  });
}

// The object a procedural assign/force/deassign/release statement targets (of a select its whole vector or array);
// none of a concatenation.
Obj* Sim::VpiHost::overrideTarget(Obj* stmt) {
  Obj* lhs = stmt ? stmtRelation(vpiLhs, stmt) : nullptr;
  if (lhs && !isObject(lhs)) lhs = handle(vpiParent, lhs);
  V().clearError();
  return lhs && isObject(lhs) ? lhs : nullptr;
}

std::vector<uint8_t> Sim::VpiHost::strengthOfWatch(Obj* o) const {
  NetBits n;
  if (!netBits(o, n)) return {};
  auto it = s.netStrength.find((uint64_t(n.net) << 32) | n.elem);
  if (it == s.netStrength.end()) return {};
  if (n.whole) return it->second;
  return n.first < it->second.size() ? std::vector<uint8_t>{it->second[n.first]} : std::vector<uint8_t>{};
}

// The declarations whose changes can change the value of `obj`. False: its changes cannot be watched, and why was
// reported.
bool Sim::VpiHost::madeOf(Obj* obj, std::vector<uint32_t>& on) {
  auto expression = [&](uint32_t e) {
    s.collectReads(e, on);
    return evaluatesFreely(e) || fail("VPI-ARG",
                                      "vpi_register_cb: the expression calls a system function that reads a file, "
                                      "draws a number or changes a variable each time");
  };
  if (isObject(obj)) {
    if (s.objects[obj->a].isAuto)
      return fail(
          "VPI-ARG",
          "vpi_register_cb: a value change callback on an automatic variable is illegal (IEEE 1364-2005 26.6.20)");
    on.push_back(static_cast<uint32_t>(obj->a));
    return true;
  }
  if (obj->type == vpiPrimTerm || isPrim(obj)) {  // of a primitive: its (first) output
    const uint32_t t = obj->type == vpiPrimTerm ? static_cast<uint32_t>(obj->b - 1) : 0;
    if (isPass(obj)) {
      const SwitchRt& w = s.switches[obj->a];
      if (t == 2) return expression(w.ctl);
      on.push_back((t ? w.b : w.a).obj);
      return true;
    }
    const Gate& g = s.gates[obj->a];
    if (t >= g.outputs.size()) return expression(g.inputs[t - g.outputs.size()]);
    if (s.lvals[g.outputs[t]].obj == kNone32) return fail("VPI-ARG", "vpi_register_cb: the terminal is not connected");
    on.push_back(s.lvals[g.outputs[t]].obj);
    return true;
  }
  if (obj->type == vpiPort || obj->type == vpiPortBit) {
    const PortInfo& p = s.modulePorts[static_cast<uint32_t>(obj->a)][obj->b];
    if (p.obj != kNone32) on.push_back(p.obj);
    for (const elab::PortPart& q : p.parts) on.push_back(q.obj);
    return !on.empty() || fail("VPI-ARG", "vpi_register_cb: a null port has no value");
  }
  if (obj->type == vpiParameter || obj->type == vpiConstant)
    return fail("VPI-ARG", "vpi_register_cb: a parameter or constant does not change");
  if (obj->type == vpiContAssign || obj->type == vpiContAssignBit)
    return expression(s.assigns[obj->a].expr);  // 26.6.24 b
  if (isExprHandle(obj))
    return expression(static_cast<uint32_t>(obj->a)) &&
           (!on.empty() || fail("VPI-ARG", "vpi_register_cb: the expression reads nothing that changes"));
  return fail("VPI-ARG",
              "vpi_register_cb: cbValueChange takes an expression, a terminal, a continuous assignment, a named event "
              "or an event statement");
}

// Whether evaluating expression `e` leaves files, seeds and variables as they are.
bool Sim::VpiHost::evaluatesFreely(uint32_t e) const {
  const Expr& x = s.exprs[e];
  auto each = [&](uint32_t list) {
    for (uint32_t i = 0; i < s.extra[list]; ++i)
      if (!evaluatesFreely(s.extra[list + 1 + i])) return false;
    return true;
  };
  switch (x.op) {
    case EOp::Const:
    case EOp::RealConst:
    case EOp::Read:
    case EOp::Scope:
    case EOp::Empty: return true;
    case EOp::ReadElem:
    case EOp::Call: return each(x.b);
    case EOp::SysCall: return ((x.a & kUserSys) || !elab::actsOnCall(x.a)) && each(x.b);
    case EOp::Concat:
    case EOp::Resolve: return each(x.a);
    case EOp::Repl: return evaluatesFreely(x.b);
    case EOp::Cond: return evaluatesFreely(x.a) && evaluatesFreely(x.b) && evaluatesFreely(x.c);
    case EOp::PartSel:
    case EOp::Resize:
    case EOp::ToReal:
    case EOp::ToVec:
    case EOp::Neg:
    case EOp::BitNot:
    case EOp::LogNot:
    case EOp::RedAnd:
    case EOp::RedNand:
    case EOp::RedOr:
    case EOp::RedNor:
    case EOp::RedXor:
    case EOp::RedXnor: return evaluatesFreely(x.a);
    default: return evaluatesFreely(x.a) && evaluatesFreely(x.b);
  }
}

bool Sim::VpiHost::addCallback(vpi::Callback& cb) {
  int32_t r = cb.data.reason;
  Obj* obj = cb.data.obj ? V().obj(cb.data.obj) : nullptr;
  if (obj && (isEvSel(obj) || obj->type == vpiAttribute || isUdpObj(obj)))
    return fail("VPI-ARG", std::string("vpi_register_cb: no callback can be placed on a ") + vpi::typeName(obj->type) +
                               " of this kind");
  switch (r) {
    case cbValueChange: {
      if (!obj) return fail("VPI-ARG", "vpi_register_cb: cbValueChange needs an object");
      // No time or value structure: the callback reports neither (as vpiSuppressTime / vpiSuppressVal).
      if (obj->type == vpiEventStmt) {  // 27.33.1: each execution of the statement
        eventStmtCbs[static_cast<uint32_t>(obj->a)].push_back(cb.id);
        s.watchStatements();
        s.vpiWatching = true;  // it runs once the event has changed
        return true;
      }
      std::vector<uint32_t> on;
      if (!madeOf(obj, on)) return false;
      watch(cb, obj, std::move(on));
      return true;
    }
    case cbNBASynch:
    case cbAtEndOfSimTime:
    case cbReadWriteSynch:
    case cbReadOnlySynch:
    case cbAfterDelay:
    case cbAtStartOfSimTime: {
      if (!cb.hasTime || (cb.time.type != vpiSimTime && cb.time.type != vpiScaledRealTime))
        return fail("VPI-TIME",
                    "vpi_register_cb: this reason needs a time of type vpiSimTime or vpiScaledRealTime (IEEE 1364-2005 "
                    "27.33.2)");
      uint64_t ticks = ticksOf(&cb.time, scopeOf(obj));
      const uint64_t at = r == cbAtStartOfSimTime ? ticks : after(ticks);
      if (r == cbAtStartOfSimTime && at < s.now)
        return fail("VPI-TIME", "vpi_register_cb: cbAtStartOfSimTime for a time that has passed");
      if ((r == cbReadWriteSynch || r == cbNBASynch || r == cbAtEndOfSimTime) && inReadOnly && at == s.now)
        return fail("VPI-TIME",
                    "vpi_register_cb: a synchronisation callback of delay zero from the read-only region of the same "
                    "time (IEEE 1364-2005 27.33.2)");
      if (r == cbAtStartOfSimTime && at == s.now && !inAtStart && V().host())
        if (!s.elaborating && started)
          return fail("VPI-TIME",
                      "vpi_register_cb: cbAtStartOfSimTime for the current time, from a later region of it (IEEE "
                      "1364-2005 27.33.2)");
      cb.when = at;
      (r == cbReadWriteSynch   ? readWrite
       : r == cbNBASynch       ? nbaSynch
       : r == cbAtEndOfSimTime ? atEnd
       : r == cbReadOnlySynch  ? readOnly
                               : atStart)
          .emplace(at, cb.id);
      Event ev;
      ev.kind = Event::VpiMarker;
      s.schedule(at, std::move(ev), 0);
      return true;
    }
    case cbNextSimTime:
      nextTime.emplace_back(cb.id, s.now);  // the time structure is ignored (27.33.2)
      return true;
    case cbStmt: {
      if (!obj) return fail("VPI-ARG", "vpi_register_cb: cbStmt needs a statement, a named block or a module");
      if (isStmt(obj))
        stmtCbs[static_cast<uint32_t>(obj->a)].push_back(cb.id);
      else if (obj->type == vpiNamedBegin || obj->type == vpiNamedFork)
        stmtCbs[s.scopes[obj->a].defNode].push_back(cb.id);
      else if (obj->type == vpiModule)
        moduleStmtCbs[static_cast<uint32_t>(obj->a)].push_back(cb.id);
      else
        return fail("VPI-ARG", "vpi_register_cb: cbStmt takes a statement (or a scope of statements), not this object");
      s.watchStatements();
      return true;
    }
    case cbForce:
    case cbRelease:
    case cbAssign:
    case cbDeassign:
      // 27.33.1: obj names the object whose force/assign is reported, NULL every one.
      if (obj && !isObject(obj))
        return fail("VPI-ARG",
                    "vpi_register_cb: the object of a force, release, assign or deassign callback is a net or a "
                    "variable (or NULL)");
      return true;
    case cbDisable:
      if (obj && !(isScopeType(obj->type) && obj->type != vpiModule))
        return fail("VPI-ARG", "vpi_register_cb: the object of cbDisable is a named block, task or function (or NULL)");
      return true;
    case cbTchkViolation:  // an action (27.33.3): obj is not used to find it
      return true;
    default:
      return fail("VPI-REASON", "vpi_register_cb: reason " + std::to_string(r) + " is not a digital simulation reason");
  }
}

bool Sim::VpiHost::removeCallback(vpi::Callback& cb) {
  const int32_t r = cb.data.reason;
  if (vpi::isTimeReason(r)) return false;  // its time is still to come
  if (r == cbValueChange && !(cb.data.obj && V().obj(cb.data.obj)->type == vpiEventStmt)) {
    if (cb.slot >= watches.size() || watches[cb.slot].cb != cb.id) return true;  // of the design before a reset
    Watch& w = watches[cb.slot];
    for (uint32_t decl : w.on) std::erase(watching[decl], std::pair(cb.slot, cb.id));
    w = Watch{};
    freeWatches.push_back(cb.slot);
  } else if (r == cbValueChange || r == cbStmt) {
    for (auto* m : {&stmtCbs, &moduleStmtCbs, &eventStmtCbs})
      for (auto& [id, list] : *m) std::erase(list, cb.id);
  }
  return true;
}

// The callbacks that are due; false: none was.
bool Sim::VpiHost::fireTimed(std::multimap<uint64_t, uint32_t>& due) {
  if (due.empty() || due.begin()->first > s.now) return false;
  while (!due.empty() && due.begin()->first <= s.now) {
    const uint32_t id = due.begin()->second;
    due.erase(due.begin());
    vpi::Callback* cb = V().callback(id);
    if (!cb->removed)
      V().fire(*cb, nullptr, momentOf(*cb, scopeOf(cb->data.obj ? V().obj(cb->data.obj) : nullptr), true).get(),
               nullptr);
    V().retire(*cb);  // a time callback happens once
    if (s.finished) break;
  }
  return true;
}

// ---- value changes ---------------------------------------------------------------------------------------
// Callback `cb` waits for changes of `obj`, which is, or is made of, the declarations `on`.
void Sim::VpiHost::watch(vpi::Callback& cb, Obj* obj, std::vector<uint32_t> on) {
  for (uint32_t& decl : on) decl = s.rep(decl);
  std::ranges::sort(on);
  on.erase(std::unique(on.begin(), on.end()), on.end());
  Watch w;
  w.cb = cb.id;
  w.obj = obj;
  bool isSigned;
  int32_t kind;
  if (isArray(obj)) {
    w.elems.resize(s.objects[obj->a].count);
    for (uint32_t e = 0; e < w.elems.size(); ++e)
      read(elemHandle(static_cast<uint32_t>(obj->a), e), w.elems[e], isSigned, kind);
  } else {
    w.hasLast = read(obj, w.last, isSigned, kind);
  }
  V().clearError();
  if (cb.hasValue && cb.value.format == vpiStrengthVal) w.strength = strengthOfWatch(obj), w.hasStrength = true;
  if (freeWatches.empty()) freeWatches.push_back(static_cast<uint32_t>(watches.size())), watches.emplace_back();
  cb.slot = freeWatches.back();
  freeWatches.pop_back();
  if (watching.size() < s.objects.size()) watching.resize(s.objects.size());
  for (uint32_t decl : on) watching[decl].emplace_back(cb.slot, cb.id);
  w.on = std::move(on);
  watches[cb.slot] = std::move(w);
  s.vpiWatching = true;
}

// Declaration `decl` changed (its element `elem`; kNone32: any): the callback runs if what it is on has another
// value than it has seen.
void Sim::VpiHost::valueChanged(uint32_t number, uint32_t decl, uint32_t elem) {
  auto differ = [](const Value& a, const Value& b) {
    return a.isReal != b.isReal || (a.isReal ? a.r != b.r : !(a.v == b.v));
  };
  const bool isEvent = s.objects[decl].kind == ObjKind::Event;  // a trigger is the change
  vpi::Callback& cb = *V().callback(watches[number].cb);
  Obj* const obj = watches[number].obj;
  Value now;
  bool isSigned = false;
  int32_t kind = 0;
  if (isArray(obj)) {
    const uint32_t id = static_cast<uint32_t>(obj->a), count = static_cast<uint32_t>(watches[number].elems.size());
    for (uint32_t e = elem == kNone32 ? 0 : elem; e < (elem == kNone32 ? count : elem + 1); ++e) {
      Obj* const what = elemHandle(id, e);
      if (!read(what, now, isSigned, kind)) {
        V().clearError();
        continue;
      }
      Value& last = watches[number].elems[e];
      if (!isEvent && !differ(now, last)) continue;
      last = now;
      const std::string suffix = elemSuffix(id, e);
      // 27.33.1: of the rightmost range
      const int64_t index = std::strtoll(suffix.c_str() + suffix.rfind('[') + 1, nullptr, 10);
      fireChange(cb, what, obj, static_cast<int32_t>(index), now, isSigned, kind);
      if (cb.removed || watches[number].cb != cb.id) return;
    }
    return;
  }
  if (std::exchange(watches[number].reading, true))
    return;  // a call in the expression changed what the expression reads
  const bool valued = read(obj, now, isSigned, kind);
  Watch& w = watches[number];
  w.reading = false;
  if (!valued) {
    V().clearError();
    return;
  }
  const bool same = !isEvent && w.hasLast && !differ(now, w.last);
  if (w.hasStrength) {
    std::vector<uint8_t> strength = strengthOfWatch(obj);
    if (same && strength == w.strength) return;
    w.strength = std::move(strength);
  } else if (same) {
    return;
  }
  w.last = now;
  w.hasLast = true;
  fireChange(cb, obj, obj, 0, now, isSigned, kind);
}

// Reports the new value of `what` to a callback on `reported` (27.33.1), in the formats it was registered with.
void Sim::VpiHost::fireChange(vpi::Callback& cb, Obj* what, Obj* reported, int32_t index, const Value& now,
                              bool isSigned, int32_t kind) {
  const bool isEvent = isObject(what) && s.objects[what->a].kind == ObjKind::Event;
  const Moment at = momentOf(cb, scopeOf(what), false);
  s_vpi_value value{};
  bool valued = cb.hasValue && cb.value.format != vpiSuppressVal && !isEvent;
  if (valued) {
    value.format = cb.value.format;
    valued = format(now, isSigned, kind, &value, true, what);
    if (!valued) V().clearError();
  }
  V().fire(cb, reported, at.get(), valued ? &value : nullptr, index);
}

// The event statements that were about to run have triggered their event (27.33.1).
void Sim::VpiHost::eventStatementsDone() {
  const auto list = std::exchange(pendingEventStmts, {});
  for (auto [node, scope] : list)
    for (uint32_t id : std::vector<uint32_t>(eventStmtCbs[node])) {
      vpi::Callback& cb = *V().callback(id);
      if (!cb.removed) V().fire(cb, stmtHandle(node, scope), momentOf(cb, scope, false).get(), nullptr);
    }
}

// ---- what the kernel calls ----------------------------------------------------------------------
void Sim::vpiChanged(uint32_t obj, uint32_t elem) {
  obj = rep(obj);
  if (!vpi->pendingEventStmts.empty() && objects[obj].kind == ObjKind::Event) vpi->eventStatementsDone();
  if (obj >= vpi->watching.size() || vpi->watching[obj].empty()) return;
  // A copy: a callback may register or remove others.
  const std::vector<std::pair<uint32_t, uint32_t>> list = vpi->watching[obj];
  for (auto [number, cb] : list)
    if (vpi->watches[number].cb == cb) vpi->valueChanged(number, obj, elem);
}

// After a procedural assign, force, deassign or release (27.33.1: cbAssign, cbForce, ...).
void Sim::vpiOverride(const Instr& in) {
  int32_t reason = in.op == SOp::Force        ? cbForce
                   : in.op == SOp::Release    ? cbRelease
                   : in.op == SOp::ProcAssign ? cbAssign
                                              : cbDeassign;
  Obj* stmt = vpi->stmtHandle(in.node, in.scope);
  vpi->overrideDone(reason, stmt, vpi->overrideTarget(stmt));
}

// A disable statement has disabled scope `in.a` (cbDisable).
void Sim::vpiDisabled(const Instr& in) {
  vpi->scopeDisabled(in.a, vpi->stmtHandle(in.node, in.scope));
}

// A timing check reported a violation (cbTchkViolation, 27.33.3).
void Sim::vpiTchkViolation(uint32_t id) {
  vpi->tchkViolated(id);
}

void Sim::watchStatements() {
  hot.stepping = 1;
  if (!program || program == &stepped) return;
  stepped = *program;
  stepped.numCodes = 0;
  program = &stepped;
}

void Sim::vpiStatement(uint32_t code, uint32_t pc, uint32_t scope) {
  const std::vector<std::pair<uint32_t, uint32_t>>& st = codes[code].starts;
  auto it = std::lower_bound(st.begin(), st.end(), std::make_pair(pc, 0u));
  Vpi& v = Vpi::get();
  for (; it != st.end() && it->first == pc; ++it) {
    uint32_t node = it->second;
    std::vector<uint32_t> ids;
    if (auto f = vpi->stmtCbs.find(node); f != vpi->stmtCbs.end()) ids = f->second;
    if (auto f = vpi->moduleStmtCbs.find(vpi->moduleOf(scope)); f != vpi->moduleStmtCbs.end())
      ids.insert(ids.end(), f->second.begin(), f->second.end());
    if (auto f = vpi->eventStmtCbs.find(node); f != vpi->eventStmtCbs.end())
      vpi->pendingEventStmts.emplace_back(node, scope);
    if (ids.empty()) continue;
    Obj* stmt = vpi->stmtHandle(node, scope);
    for (uint32_t id : ids) {
      vpi::Callback& cb = *v.callback(id);
      if (!cb.removed) v.fire(cb, stmt, vpi->momentOf(cb, scope, true).get(), nullptr);
    }
  }
}

void Sim::vpiBeginSlot() {
  vpi->started = true;
  if (vpi::anySignal) Vpi::get().runSignals();
  // cbNextSimTime: the first slot after the time it was registered at (one registered
  // at the start of simulation waits for the queue after time 0's).
  if (!vpi->nextTime.empty()) {
    std::vector<uint32_t> ids;
    std::vector<std::pair<uint32_t, uint64_t>> keep;
    for (auto [id, at] : vpi->nextTime) {
      if (now > at)
        ids.push_back(id);
      else
        keep.emplace_back(id, at);
    }
    vpi->nextTime.swap(keep);
    for (uint32_t id : ids) {
      vpi::Callback* cb = Vpi::get().callback(id);
      if (!cb->removed) Vpi::get().fire(*cb, nullptr, vpi->momentOf(*cb, kNone32, true).get(), nullptr);
      Vpi::get().retire(*cb);
    }
  }
  vpi->inAtStart = true;
  vpi->fireTimed(vpi->atStart);
  vpi->inAtStart = false;
}

bool Sim::vpiReadWrite() {
  return vpi->fireTimed(vpi->readWrite);
}

// $stop (17.4.2) would hand control to the user: the application hears of it (27.33.3); then
// the batch run ends.
bool Sim::vpiResetting() {
  if (Vpi::get().composite()) return false;
  Vpi::get().fireReason(cbStartOfReset);
  Vpi::get().resetRequested = true;
  return true;
}

void Sim::vpiStopped() {
  Vpi::get().fireReason(cbEnterInteractive);
}

bool Sim::vpiSynch(bool atEnd) {
  return vpi->fireTimed(atEnd ? vpi->atEnd : vpi->nbaSynch);
}

void Sim::vpiReadOnly() {
  vpi->inReadOnly = true;
  vpi->fireTimed(vpi->readOnly);
  vpi->inReadOnly = false;
}
}  // namespace vams::dig
