// The digital VPI host (digital_vpi.h). Callbacks (IEEE 1364-2005 27.33): what they watch, and the hooks through which the kernel calls them.
#include "digital_vpi.h"

namespace vams::dig {

// Callbacks (27.33)
bool Sim::VpiHost::isTimeReason(int32_t r) {
  return r == cbAtStartOfSimTime || r == cbReadWriteSynch || r == cbReadOnlySynch || r == cbNextSimTime || r == cbAfterDelay || r == cbNBASynch || r == cbAtEndOfSimTime;
}

// 27.33.3: simulator actions and features, found by NULL
bool Sim::VpiHost::isActionReason(int32_t r) {
  return r == cbEndOfCompile || r == cbStartOfSimulation || r == cbEndOfSimulation || r == cbError || r == cbTchkViolation || r == cbStartOfSave ||
         r == cbEndOfSave || r == cbStartOfRestart || r == cbEndOfRestart || r == cbStartOfReset || r == cbEndOfReset || r == cbEnterInteractive ||
         r == cbExitInteractive || r == cbInteractiveScopeChange || r == cbUnresolvedSystf || r == cbPLIError || r == cbSignal;
}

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
      if (stmt) activeForce[key] = stmt;
      else activeForce.erase(key);   // a force from the application replaces the statement's
    } else if (reason == cbRelease) {
      activeForce.erase(key);
    } else if (reason == cbAssign) {
      activeAssign[key] = stmt;
    } else if (reason == cbDeassign) {
      activeAssign.erase(key);
    }
  }
  Vpi& v = V();
  for (size_t i = 0; i < v.callbackCount(); ++i) {
    vpi::Callback* cb = v.callback(static_cast<uint32_t>(i));
    if (!cb || cb->removed || cb->data.reason != reason) continue;
    Obj* on = cb->data.obj ? v.obj(cb->data.obj) : nullptr;
    if (on && (target == kNone32 || s.rep(static_cast<uint32_t>(on->a)) != s.rep(target))) continue;
    if (on && ((on->c && what->c && on->c != what->c) || (on->b && what->b && on->b != what->b))) continue;   // another element or bit
    s_vpi_time t{};
    s_vpi_time* tp = nullptr;
    uint32_t scope = target == kNone32 ? kNone32 : s.objects[target].scope;
    if (!cb->hasTime || cb->time.type != vpiSuppressTime) {
      t.type = cb->hasTime && cb->time.type == vpiScaledRealTime ? vpiScaledRealTime : vpiSimTime;
      fillTime(t, s.now, scope);
      tp = &t;
    }
    s_vpi_value val{};
    s_vpi_value* vp = nullptr;
    if (target != kNone32 && cb->hasValue && cb->value.format != vpiSuppressVal) {   // the resultant value of the target
      val.format = cb->value.format;
      v.clearError();
      getValue(what, &val);
      if (!v.hasError()) vp = &val;
      v.clearError();
    }
    v.fire(*cb, stmt ? stmt : what, tp, vp);
  }
}

void Sim::VpiHost::scopeDisabled(uint32_t scope, Obj* stmt) {
  Vpi& v = V();
  for (size_t i = 0; i < v.callbackCount(); ++i) {
    vpi::Callback* cb = v.callback(static_cast<uint32_t>(i));
    if (!cb || cb->removed || cb->data.reason != cbDisable) continue;
    Obj* on = cb->data.obj ? v.obj(cb->data.obj) : nullptr;
    if (on && on->a != scope) continue;
    s_vpi_time t{};
    t.type = vpiSimTime;
    fillTime(t, s.now, scope);
    v.fire(*cb, stmt ? stmt : scopeHandle(scope), &t, nullptr);
  }
}

void Sim::VpiHost::tchkViolated(uint32_t id) {
  Vpi& v = V();
  for (size_t i = 0; i < v.callbackCount(); ++i) {
    vpi::Callback* cb = v.callback(static_cast<uint32_t>(i));
    if (!cb || cb->removed || cb->data.reason != cbTchkViolation) continue;
    s_vpi_time t{};
    t.type = vpiSimTime;
    fillTime(t, s.now, s.timingChecks[id].scope);
    v.fire(*cb, make(vpiTchk, id), &t, nullptr);
  }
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
  if (!isObject(o) || s.objects[o->a].kind != ObjKind::Net) return {};
  auto it = s.netStrength.find((uint64_t(s.rep(static_cast<uint32_t>(o->a))) << 32) | (o->c ? o->c - 1 : 0));
  if (it == s.netStrength.end()) return {};
  if (o->b) return o->b <= it->second.size() ? std::vector<uint8_t>{it->second[o->b - 1]} : std::vector<uint8_t>{};
  return it->second;
}

bool Sim::VpiHost::addCallback(vpi::Callback& cb) {
  int32_t r = cb.data.reason;
  Obj* obj = cb.data.obj ? V().obj(cb.data.obj) : nullptr;
  if (obj && (isEvSel(obj) || obj->type == vpiAttribute || isUdpObj(obj)))
    return fail("VPI-ARG", std::string("vpi_register_cb: no callback can be placed on a ") + vpi::typeName(obj->type) + " of this kind");
  switch (r) {
    case cbValueChange: {
      if (!obj) return fail("VPI-ARG", "vpi_register_cb: cbValueChange needs an object");
      // No time or value structure: the callback reports neither (as vpiSuppressTime / vpiSuppressVal).
      if (isObject(obj) && s.objects[obj->a].isAuto)
        return fail("VPI-ARG", "vpi_register_cb: a value change callback on an automatic variable is illegal (IEEE 1364-2005 26.6.20)");
      if (obj->type == vpiEventStmt) {   // 27.33.1: each execution of the statement
        eventStmtCbs[static_cast<uint32_t>(obj->a)].push_back(cb.id);
        s.watchStatements();
        s.vpiWatching = true;   // it runs once the event has changed
        return true;
      }
      std::vector<uint32_t> over;   // the objects an expression is made of
      uint32_t id = 0;
      if (isObject(obj)) id = s.rep(static_cast<uint32_t>(obj->a));
      else if (obj->type == vpiPrimTerm || isPrim(obj)) {
        const uint32_t t = obj->type == vpiPrimTerm ? static_cast<uint32_t>(obj->b - 1) : 0;
        if (isPass(obj)) {
          const SwitchRt& w = s.switches[obj->a];
          if (t < 2) over.push_back((t ? w.b : w.a).obj);
          else s.collectReads(w.ctl, over);
        } else if (const Gate& g = s.gates[obj->a]; t < g.outputs.size()) {
          over.push_back(s.lvals[g.outputs[t]].obj);
        } else {
          s.collectReads(g.inputs[t - g.outputs.size()], over);
        }
      } else if (obj->type == vpiContAssign || obj->type == vpiContAssignBit) {   // 26.6.24 b
        s.collectReads(s.assigns[obj->a].expr, over);
      } else if (isExprHandle(obj) && obj->type != vpiConstant) {
        s.collectReads(static_cast<uint32_t>(obj->a), over);
      }
      if (!over.empty()) {
      } else if (isObject(obj)) {
      } else if (obj->type == vpiPort || obj->type == vpiPortBit) {
        const PortInfo& p = s.modulePorts[static_cast<uint32_t>(obj->a)][obj->b];
        for (const elab::PortPart& q : p.parts) over.push_back(q.obj);
        if (p.obj == kNone32 && over.empty()) return fail("VPI-ARG", "vpi_register_cb: a null port has no value");
        if (p.obj != kNone32) id = s.rep(p.obj);
      } else if (obj->type == vpiParameter || obj->type == vpiConstant) {
        return fail("VPI-ARG", "vpi_register_cb: a parameter or constant does not change");
      } else {
        return fail("VPI-ARG", "vpi_register_cb: cbValueChange takes an expression, a terminal, a continuous assignment, a named event or an event statement");
      }
      Watch w;
      w.cb = cb.id;
      w.obj = V().make(obj->type, obj->a, obj->b, obj->c);
      bool sg;
      int32_t k;
      if (isArray(w.obj)) {
        for (uint32_t e = 0; e < s.objects[w.obj->a].count; ++e) {
          Obj el = *w.obj;
          el.type = elemType(static_cast<uint32_t>(w.obj->a));
          el.c = e + 1;
          Value ev;
          read(&el, ev, sg, k);
          w.elems.push_back(ev);
        }
        w.hasLast = true;
      } else {
        w.hasLast = read(w.obj, w.last, sg, k);
      }
      V().clearError();
      if (cb.hasValue && cb.value.format == vpiStrengthVal) w.strength = strengthOfWatch(w.obj), w.hasStrength = true;
      s.vpiWatching = true;
      if (over.empty()) {
        watches[id].push_back(std::move(w));
        return true;
      }
      for (uint32_t& x : over) x = s.rep(x);
      std::ranges::sort(over);
      over.erase(std::unique(over.begin(), over.end()), over.end());
      for (uint32_t x : over) watches[x].push_back(w);
      return true;
    }
    case cbNBASynch:
    case cbAtEndOfSimTime:
    case cbReadWriteSynch:
    case cbReadOnlySynch:
    case cbAfterDelay:
    case cbAtStartOfSimTime: {
      if (!cb.hasTime || (cb.time.type != vpiSimTime && cb.time.type != vpiScaledRealTime))
        return fail("VPI-TIME", "vpi_register_cb: this reason needs a time of type vpiSimTime or vpiScaledRealTime (IEEE 1364-2005 27.33.2)");
      uint64_t ticks = ticksOf(&cb.time, scopeOf(obj));
      const uint64_t at = r == cbAtStartOfSimTime ? ticks : after(ticks);
      if (r == cbAtStartOfSimTime && at < s.now) return fail("VPI-TIME", "vpi_register_cb: cbAtStartOfSimTime for a time that has passed");
      if ((r == cbReadWriteSynch || r == cbNBASynch || r == cbAtEndOfSimTime) && inReadOnly && at == s.now)
        return fail("VPI-TIME", "vpi_register_cb: a synchronisation callback of delay zero from the read-only region of the same time (IEEE 1364-2005 27.33.2)");
      if (r == cbAtStartOfSimTime && at == s.now && !inAtStart && V().host())
        if (!s.elaborating && started)
          return fail("VPI-TIME", "vpi_register_cb: cbAtStartOfSimTime for the current time, from a later region of it (IEEE 1364-2005 27.33.2)");
      cb.when = at;
      (r == cbReadWriteSynch ? readWrite : r == cbNBASynch ? nbaSynch : r == cbAtEndOfSimTime ? atEnd : r == cbReadOnlySynch ? readOnly : atStart).emplace(at, cb.id);
      Event ev;
      ev.kind = Event::VpiMarker;
      s.schedule(at, std::move(ev), 0);
      return true;
    }
    case cbNextSimTime:
      nextTime.emplace_back(cb.id, s.now);   // the time structure is ignored (27.33.2)
      return true;
    case cbStmt: {
      if (!obj) return fail("VPI-ARG", "vpi_register_cb: cbStmt needs a statement, a named block or a module");
      if (isStmt(obj)) stmtCbs[static_cast<uint32_t>(obj->a)].push_back(cb.id);
      else if (obj->type == vpiNamedBegin || obj->type == vpiNamedFork) stmtCbs[s.scopes[obj->a].defNode].push_back(cb.id);
      else if (obj->type == vpiModule) moduleStmtCbs[static_cast<uint32_t>(obj->a)].push_back(cb.id);
      else return fail("VPI-ARG", "vpi_register_cb: cbStmt takes a statement (or a scope of statements), not this object");
      s.watchStatements();
      return true;
    }
    case cbForce:
    case cbRelease:
    case cbAssign:
    case cbDeassign:
      // 27.33.1: obj names the object whose force/assign is reported, NULL every one.
      if (obj && !isObject(obj))
        return fail("VPI-ARG", "vpi_register_cb: the object of a force, release, assign or deassign callback is a net or a variable (or NULL)");
      return true;
    case cbDisable:
      if (obj && !(isScopeType(obj->type) && obj->type != vpiModule))
        return fail("VPI-ARG", "vpi_register_cb: the object of cbDisable is a named block, task or function (or NULL)");
      return true;
    case cbTchkViolation:   // an action (27.33.3): obj is not used to find it
      return true;
    default:
      return fail("VPI-REASON", "vpi_register_cb: reason " + std::to_string(r) + " is not a digital simulation reason");
  }
}

void Sim::VpiHost::removeCallback(vpi::Callback& cb) {
  for (auto& [id, list] : watches) std::erase_if(list, [&](const Watch& w) { return w.cb == cb.id; });
  for (auto* m : {&stmtCbs, &moduleStmtCbs, &eventStmtCbs})
    for (auto& [id, list] : *m) std::erase(list, cb.id);
}

void Sim::VpiHost::fireTimed(std::multimap<uint64_t, uint32_t>& m, uint64_t upTo, bool exact) {
  for (;;) {
    auto it = m.begin();
    if (it == m.end() || it->first > upTo || (exact && it->first != upTo && it->first > s.now)) break;
    uint32_t id = it->second;
    m.erase(it);
    vpi::Callback* cb = V().callback(id);
    if (!cb || cb->removed) continue;
    s_vpi_time t{};
    t.type = cb->time.type == vpiScaledRealTime ? vpiScaledRealTime : vpiSimTime;
    fillTime(t, s.now, scopeOf(cb->data.obj ? V().obj(cb->data.obj) : nullptr));
    V().fire(*cb, nullptr, &t, nullptr);
    cb->removed = true;   // a time callback happens once
    if (s.finished) return;
  }
}

// ---- what the kernel calls ----------------------------------------------------------------------
void Sim::vpiChanged(uint32_t obj) {
  obj = rep(obj);
  if (!vpi->pendingEventStmts.empty() && objects[obj].kind == ObjKind::Event) {   // the event statement has run
    auto list = std::move(vpi->pendingEventStmts);
    vpi->pendingEventStmts.clear();
    for (auto [node, scope] : list)
      for (uint32_t id : std::vector<uint32_t>(vpi->eventStmtCbs[node])) {
        vpi::Callback* cb = Vpi::get().callback(id);
        if (!cb || cb->removed) continue;
        s_vpi_time t{};
        const bool timed = cb->hasTime && cb->time.type != vpiSuppressTime;
        t.type = timed ? cb->time.type : vpiSimTime;
        vpi->fillTime(t, now, scope);
        Vpi::get().fire(*cb, vpi->stmtHandle(node, scope), timed ? &t : nullptr, nullptr);
      }
  }
  auto it = vpi->watches.find(obj);
  if (it == vpi->watches.end() || it->second.empty()) return;
  Vpi& v = Vpi::get();
  // A copy: a callback may register or remove others.
  std::vector<uint32_t> ids;
  for (const VpiHost::Watch& w : it->second) ids.push_back(w.cb);
  bool isEvent = objects[obj].kind == ObjKind::Event;
  for (uint32_t id : ids) {
    auto& list = vpi->watches[obj];
    auto w = std::find_if(list.begin(), list.end(), [&](const VpiHost::Watch& x) { return x.cb == id; });
    if (w == list.end()) continue;
    vpi::Callback* cb = v.callback(id);
    if (!cb || cb->removed) continue;
    // What changed: the watched object, or the elements of a watched array.
    Obj* const on = w->obj;   // (`w` is gone after the first callback: it may register others)
    const bool elements = !w->elems.empty();
    std::vector<std::pair<Obj*, Value>> fired;
    bool sg = false;
    int32_t k = 0;
    if (!w->elems.empty()) {
      for (uint32_t e = 0; e < w->elems.size(); ++e) {
        Obj* el = v.make(vpi->elemType(obj), w->obj->a, 0, e + 1);
        Value cur;
        if (!vpi->read(el, cur, sg, k)) {
          v.clearError();
          continue;
        }
        Value& last = w->elems[e];
        if (!isEvent && cur.isReal == last.isReal && (cur.isReal ? cur.r == last.r : cur.v == last.v)) continue;
        last = cur;
        fired.emplace_back(el, cur);
      }
    } else {
      Value cur;
      if (!vpi->read(w->obj, cur, sg, k)) {
        v.clearError();
        continue;
      }
      const bool same = !isEvent && w->hasLast && cur.isReal == w->last.isReal && (cur.isReal ? cur.r == w->last.r : cur.v == w->last.v);
      if (std::vector<uint8_t> st; w->hasStrength) {
        st = vpi->strengthOfWatch(w->obj);
        if (same && st == w->strength) continue;
        w->strength = std::move(st);
      } else if (same) {
        continue;
      }
      w->last = cur;
      w->hasLast = true;
      // An expression over several objects is watched at each of them: all have seen this value.
      if (vpi->isExprHandle(w->obj) || !vpi->isObject(w->obj))
        for (auto& [other, l] : vpi->watches)
          for (VpiHost::Watch& x : l)
            if (x.cb == id) x.last = cur;
      fired.emplace_back(v.make(w->obj->type, w->obj->a, w->obj->b, w->obj->c), cur);
    }
    for (auto& [what, cur] : fired) {
      s_vpi_time t{};
      s_vpi_time* tp = nullptr;
      if (cb->hasTime && cb->time.type != vpiSuppressTime) {
        t.type = cb->time.type == vpiScaledRealTime ? vpiScaledRealTime : vpiSimTime;
        vpi->fillTime(t, now, vpi->scopeOf(what));
        tp = &t;
      }
      s_vpi_value val{};
      s_vpi_value* vp = nullptr;
      if (cb->hasValue && cb->value.format != vpiSuppressVal && !isEvent) {
        val.format = cb->value.format;
        uint64_t key = objects[obj].kind == ObjKind::Net ? (uint64_t(obj) << 32) | (what->c ? what->c - 1 : 0) : UINT64_MAX;
        if (vpi->format(cur, sg, k, &val, true, key)) vp = &val;
        else v.clearError();
      }
      int32_t index = 0;
      if (elements && what->c) {
        std::string suf = vpi->elemSuffix(obj, static_cast<uint32_t>(what->c - 1));
        index = static_cast<int32_t>(std::strtol(suf.c_str() + suf.rfind('[') + 1, nullptr, 10));   // 27.33.1: of the rightmost range
      }
      // The callback reports the object it was registered on (27.33.1).
      Obj* reported = elements ? v.make(on->type, on->a, 0, 0) : what;
      v.fire(*cb, reported, tp, vp, index);
    }
  }
}

// After a procedural assign, force, deassign or release (27.33.1: cbAssign, cbForce, ...).
void Sim::vpiOverride(const Instr& in) {
  int32_t reason = in.op == SOp::Force ? cbForce : in.op == SOp::Release ? cbRelease : in.op == SOp::ProcAssign ? cbAssign : cbDeassign;
  Obj* stmt = vpi->stmtHandle(in.node, in.scope);
  vpi->overrideDone(reason, stmt, vpi->overrideTarget(stmt));
}

// A disable statement has disabled scope `in.a` (cbDisable).
void Sim::vpiDisabled(const Instr& in) { vpi->scopeDisabled(in.a, vpi->stmtHandle(in.node, in.scope)); }

// A timing check reported a violation (cbTchkViolation, 27.33.3).
void Sim::vpiTchkViolation(uint32_t id) { vpi->tchkViolated(id); }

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
    if (auto f = vpi->moduleStmtCbs.find(vpi->moduleOf(scope)); f != vpi->moduleStmtCbs.end()) ids.insert(ids.end(), f->second.begin(), f->second.end());
    if (auto f = vpi->eventStmtCbs.find(node); f != vpi->eventStmtCbs.end()) vpi->pendingEventStmts.emplace_back(node, scope);
    if (ids.empty()) continue;
    Obj* stmt = vpi->stmtHandle(node, scope);
    for (uint32_t id : ids) {
      vpi::Callback* cb = v.callback(id);
      if (!cb || cb->removed) continue;
      s_vpi_time t{};
      s_vpi_time* tp = nullptr;
      if (!cb->hasTime || cb->time.type != vpiSuppressTime) {
        t.type = cb->hasTime && cb->time.type == vpiScaledRealTime ? vpiScaledRealTime : vpiSimTime;
        vpi->fillTime(t, now, scope);
        tp = &t;
      }
      v.fire(*cb, stmt, tp, nullptr);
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
      if (now > at) ids.push_back(id);
      else keep.emplace_back(id, at);
    }
    vpi->nextTime.swap(keep);
    for (uint32_t id : ids) {
      vpi::Callback* cb = Vpi::get().callback(id);
      if (!cb || cb->removed) continue;
      s_vpi_time t{};
      t.type = cb->hasTime && cb->time.type == vpiScaledRealTime ? vpiScaledRealTime : vpiSimTime;
      vpi->fillTime(t, now, kNone32);
      Vpi::get().fire(*cb, nullptr, &t, nullptr);
      cb->removed = true;
    }
  }
  vpi->inAtStart = true;
  vpi->fireTimed(vpi->atStart, now, false);
  vpi->inAtStart = false;
}

bool Sim::vpiReadWrite() {
  auto it = vpi->readWrite.begin();
  if (it == vpi->readWrite.end() || it->first > now) return false;
  vpi->fireTimed(vpi->readWrite, now, false);
  return true;
}

// $stop (17.4.2) would hand control to the user: the application hears of it (27.33.3); then
// the batch run ends.
bool Sim::vpiResetting() {
  if (Vpi::get().composite()) return false;
  Vpi::get().fireReason(cbStartOfReset);
  Vpi::get().resetRequested = true;
  return true;
}

void Sim::vpiStopped() { Vpi::get().fireReason(cbEnterInteractive); }

bool Sim::vpiSynch(bool atEnd) {
  std::multimap<uint64_t, uint32_t>& m = atEnd ? vpi->atEnd : vpi->nbaSynch;
  if (m.empty() || m.begin()->first > now) return false;
  vpi->fireTimed(m, now, false);
  return true;
}

void Sim::vpiReadOnly() {
  vpi->inReadOnly = true;
  vpi->fireTimed(vpi->readOnly, now, false);
  vpi->inReadOnly = false;
}
}  // namespace vams::dig
