// The digital simulator: procedural continuous assignments (IEEE 1364-2005 9.3).
//
// `assign` / `deassign` hold a variable at the value of an expression; `force` /
// `release` hold a variable or bits of a net, over any assign and any driver. While one
// is active its expression is re-evaluated whenever what it reads changes (9.3: "the
// assignment is continuous"), and the target ignores procedural writes (a variable) or
// its drivers (the forced bits of a net).
//
// A slot of `overrides` is used again when its override ends. Whoever remembers one (a
// watch, an event, an evaluation that is under way) remembers its serial number too:
// another one there means that the override has ended.
#include "vams/dig/kernel.h"

namespace vams::dig {

bool Kernel::variableHeld(uint32_t obj, uint32_t elem) const {
  auto it = objOverrides.find(obj);
  if (it == objOverrides.end()) return false;
  for (uint32_t id : it->second)
    if (overrides[id].elem == elem) return true;
  return false;
}

// `ov` becomes an override, at `at` in its object's list; `pending`: it is to be evaluated.
uint32_t Kernel::addOverride(OverrideRt ov, size_t at) {
  uint32_t id = static_cast<uint32_t>(overrides.size());
  if (freeOverrides.empty())
    overrides.emplace_back();
  else
    id = freeOverrides.back(), freeOverrides.pop_back();
  ov.serial = ++overrideSerial;
  if (ov.expr != kNone32) {
    std::vector<uint32_t> reads;
    collectReads(ov.expr, reads);
    for (uint32_t o :
         reads) {  // (not by watch(): the plan need not know, for every change is told while something is held)
      o = rep(o);
      if (watchers.size() <= o) watchers.resize(objects.size());
      if (!notifyDepth_) dropStale(o);
      watchers[o].push_back(Watch{Watch::Override, id, ov.serial});
      noteWatches(o);
    }
  }
  std::vector<uint32_t>& list = objOverrides[ov.obj];
  list.insert(list.begin() + static_cast<std::ptrdiff_t>(std::min(at, list.size())), id);
  if (ov.pending) scheduleOverride(id, ov.serial);
  overrides[id] = std::move(ov);
  return id;
}

void Kernel::scheduleOverride(uint32_t id, uint32_t serial) {
  schedule(now, {.kind = Event::OverrideEval, .a = id, .b = serial});
}

// The assigns, or the forces, on bits [lo, lo + width) of an element end there. On a net the
// bits beside them stay with their force (9.3.2); a variable is held as a whole.
bool Kernel::cutOverrides(uint32_t obj, uint32_t elem, int64_t lo, uint32_t width, bool force) {
  auto it = objOverrides.find(obj);
  if (it == objOverrides.end()) return false;
  const bool net = objects[obj].kind == ObjKind::Net;
  const int64_t to = lo + int64_t(width);
  std::vector<uint32_t>& list = it->second;
  bool any = false;
  for (size_t i = 0; i < list.size();) {
    const uint32_t id = list[i];
    OverrideRt& o = overrides[id];
    const int64_t end = o.lo + int64_t(o.width);
    if (o.force != force || o.elem != elem || (net && !(o.lo < to && lo < end))) {
      ++i;
      continue;
    }
    any = true;
    auto bits = [&](int64_t from, int64_t until) {
      OverrideRt part = o;
      part.lo = from, part.width = static_cast<uint32_t>(until - from);
      part.offset += static_cast<uint32_t>(from - o.lo);
      part.value = lv::select(o.value, from - o.lo, part.width);
      return part;
    };
    std::vector<OverrideRt> rest;
    if (net && to < end) rest.push_back(bits(to, end));
    if (net && o.lo < lo) rest.push_back(bits(o.lo, lo));
    o = OverrideRt{};
    freeOverrides.push_back(id);
    list.erase(list.begin() + static_cast<std::ptrdiff_t>(i));
    for (OverrideRt& part : rest) addOverride(std::move(part), i);
    i += rest.size();
  }
  if (list.empty()) objOverrides.erase(it);
  return any;
}

void Kernel::startOverride(const Instr& in, bool force) {
  leaveAll();
  std::vector<ResolvedLval> parts;
  resolveLval(in.a, parts);
  uint32_t total = 0;
  for (const ResolvedLval& r : parts) total += r.width;
  int64_t pos = total;  // the rightmost part takes the least significant bits
  for (const ResolvedLval& r : parts) {
    pos -= r.width;
    if (!r.valid) continue;
    OverrideRt ov;
    ov.obj = rep(r.obj), ov.elem = r.elem, ov.lo = r.lo, ov.width = r.width, ov.isReal = r.isReal, ov.force = force;
    ov.expr = in.b, ov.offset = static_cast<uint32_t>(pos), ov.scope = in.scope;
    startOverride(std::move(ov));
  }
}

// A new assign replaces the variable's assign; a new force the force on the same bits.
void Kernel::startOverride(OverrideRt ov) {
  if (plan.on && objects[ov.obj].kind == ObjKind::Net && !objOverrides.contains(ov.obj)) keepDrivers(ov.obj);
  if (objects[ov.obj].kind == ObjKind::Net) holdNet(ov.obj);
  cutOverrides(ov.obj, ov.elem, ov.lo, ov.width, ov.force);
  const uint32_t id = addOverride(std::move(ov), SIZE_MAX);
  applyOverride(id, overrides[id].serial);
}

// Evaluates an active override and puts its value on its target.
void Kernel::applyOverride(uint32_t id, uint32_t serial) {
  if (overrides[id].serial != serial) return;
  overrides[id].pending = false;
  if (const uint32_t expr = overrides[id].expr; expr != kNone32) {
    uint32_t savedScope = curScope;
    curScope = overrides[id].scope;
    std::vector<std::shared_ptr<Frame>>* savedFrames = curFrames;
    curFrames = nullptr;
    Value v = eval(expr);
    curFrames = savedFrames;
    curScope = savedScope;
    OverrideRt& ov = overrides[id];
    if (ov.serial != serial) return;  // a function of the expression, or an application, ended it
    if (ov.isReal)
      ov.real = v.isReal ? v.r : lv::toReal(v.v, true);
    else
      ov.value = lv::select(v.isReal ? lv::fromReal(v.r, exprs[expr].width) : v.v, ov.offset, ov.width);
  }
  const OverrideRt ov = overrides[id];  // what its value sets off may end it
  if (objects[ov.obj].kind == ObjKind::Net) {
    resolveNet(ov.obj, ov.elem);
    return;
  }
  // A variable: a force wins over an assign (9.3.2).
  if (!ov.force)
    for (uint32_t other : objOverrides[ov.obj])
      if (overrides[other].force && overrides[other].elem == ov.elem) return;
  overrideWriting = true;  // (the write takes it back)
  if (ov.isReal)
    writeReal(ov.obj, ov.elem, ov.real);
  else
    writeBits(ov.obj, ov.elem, ov.lo, ov.value);
}

void Kernel::endOverride(const Instr& in, bool force) {
  std::vector<ResolvedLval> parts;
  resolveLval(in.a, parts);
  for (const ResolvedLval& r : parts)
    if (r.valid) endOverride(rep(r.obj), r.elem, r.lo, r.width, force);
}

void Kernel::endOverride(uint32_t obj, uint32_t elem, int64_t lo, uint32_t width, bool force) {
  if (!cutOverrides(obj, elem, lo, width, force)) return;
  if (plan.on && objects[obj].kind != ObjKind::Net) {
    // (In --run as well, which never asks: a program may go on from its state.)
    if (cycle.driven.start.empty()) findDrivers();
    for (const uint32_t *u = cycle.driven.begin(obj), *e = cycle.driven.end(obj); u != e; ++u)
      if (!std::ranges::contains(afterForce_, *u)) afterForce_.push_back(*u);
  }
  if (objOverrides.empty()) mayReturn();
  if (objects[obj].kind == ObjKind::Net) {
    resolveNet(obj, elem);  // the drivers' value returns at once (9.3.2)
    if (!objOverrides.contains(obj)) freeNet(obj);
  } else if (force) {
    // A released variable keeps its value, unless an assign is active: that takes over.
    if (auto it = objOverrides.find(obj); it != objOverrides.end())
      for (uint32_t id : it->second)
        if (overrides[id].elem == elem) return applyOverride(id, overrides[id].serial);
  }
}

// The drivers of a net that the sweep evaluates, before the first force on it: they have what the net shows.
void Kernel::keepDrivers(uint32_t obj) {
  if (driverSwept_.empty()) {
    driverSwept_.assign(drivers.size() + 1, 0);
    for (uint32_t i = 0; i < assigns.size(); ++i)
      for (uint32_t d : assigns[i].drivers) driverSwept_[d] = i < plan.swept.size() && plan.swept[i];
  }
  if (obj < objDrivers.size())
    for (uint32_t d : objDrivers[obj])
      if (driverSwept_[d]) drivers[d].value = lv::select(objVal(obj, drivers[d].elem), drivers[d].lo, drivers[d].width);
}
// The sweep gives a driver its bits of `value`, from `pos` on. False: its net is not held (and the drivers are not
// kept).
bool Kernel::driveHeld(uint32_t driver, const LogicVec& value, uint32_t pos) {
  Driver& dr = drivers[driver];
  if (!objOverrides.contains(rep(dr.obj))) return false;
  dr.value = lv::select(value, pos, dr.width);
  resolveNet(rep(dr.obj), dr.elem);
  return true;
}

// The forced bits of a net, over what its drivers give.
void Kernel::applyNetForces(uint32_t obj, uint32_t elem, LogicVec& value) {
  auto it = objOverrides.find(obj);
  if (it == objOverrides.end()) return;
  for (uint32_t id : it->second) {
    const OverrideRt& o = overrides[id];
    if (o.force && o.elem == elem && o.value.width() == o.width) lv::assignPart(value, o.lo, o.value);
  }
}

}  // namespace vams::dig
