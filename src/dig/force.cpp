// The digital simulator: procedural continuous assignments (IEEE 1364-2005 9.3).
//
// `assign` / `deassign` hold a variable at the value of an expression; `force` /
// `release` hold a variable or bits of a net, over any assign and any driver. While one
// is active its expression is re-evaluated whenever what it reads changes (9.3: "the
// assignment is continuous"), and the target ignores procedural writes (a variable) or
// its drivers (the forced bits of a net).
#include "vams/dig/kernel.h"

namespace vams::dig {

bool Kernel::variableHeld(uint32_t obj, uint32_t elem) const {
  auto it = objOverrides.find(obj);
  if (it == objOverrides.end()) return false;
  for (uint32_t id : it->second)
    if (overrides[id].live && overrides[id].elem == elem) return true;
  return false;
}

void Kernel::startOverride(const Instr& in, bool force) {
  std::vector<ResolvedLval> parts;
  resolveLval(in.a, parts);
  uint32_t total = 0;
  for (const ResolvedLval& r : parts) total += r.width;
  int64_t pos = total;   // the rightmost part takes the least significant bits
  for (const ResolvedLval& r : parts) {
    pos -= r.width;
    if (!r.valid) continue;
    uint32_t obj = rep(r.obj);
    bool net = objects[obj].kind == ObjKind::Net;
    // A new assign replaces the variable's assign; a new force the force on the same bits.
    std::vector<uint32_t>& list = objOverrides[obj];
    for (uint32_t id : list) {
      OverrideRt& o = overrides[id];
      if (o.live && o.force == force && o.elem == r.elem && o.lo == r.lo && o.width == r.width) o.live = false;
    }
    OverrideRt ov;
    ov.obj = obj, ov.elem = r.elem, ov.lo = r.lo, ov.width = r.width;
    ov.expr = in.b, ov.offset = static_cast<uint32_t>(pos), ov.scope = in.scope;
    ov.force = force, ov.net = net, ov.isReal = r.isReal, ov.live = true;
    uint32_t id = static_cast<uint32_t>(overrides.size());
    overrides.push_back(ov);
    list.push_back(id);
    std::vector<uint32_t> reads;
    collectReads(in.b, reads);
    for (uint32_t o : reads) watch(o, Watch{Watch::Override, id, 0});
    applyOverride(id);
  }
}

// Evaluates an active override and puts its value on its target.
void Kernel::applyOverride(uint32_t id) {
  OverrideRt& ov = overrides[id];
  ov.pending = false;
  if (!ov.live) return;
  uint32_t savedScope = curScope;
  curScope = ov.scope;
  std::vector<std::shared_ptr<Frame>>* savedFrames = curFrames;
  curFrames = nullptr;
  Value v = eval(ov.expr);
  curFrames = savedFrames;
  curScope = savedScope;
  if (ov.isReal) {
    ov.real = v.isReal ? v.r : lv::toReal(v.v, true);
  } else {
    LogicVec whole = v.isReal ? lv::fromReal(v.r, exprs[ov.expr].width) : v.v;
    ov.value = lv::select(whole, ov.offset, ov.width);
  }
  if (ov.net) {
    resolveNet(ov.obj, ov.elem);
    return;
  }
  // A variable: a force wins over an assign (9.3.2).
  if (!ov.force)
    for (uint32_t other : objOverrides[ov.obj])
      if (overrides[other].live && overrides[other].force && overrides[other].elem == ov.elem) return;
  overrideWriting = true;
  if (ov.isReal) writeReal(ov.obj, ov.elem, ov.real);
  else writeBits(ov.obj, ov.elem, ov.lo, ov.value, true);
  overrideWriting = false;
}

void Kernel::endOverride(const Instr& in, bool force) {
  std::vector<ResolvedLval> parts;
  resolveLval(in.a, parts);
  for (const ResolvedLval& r : parts) {
    if (!r.valid) continue;
    uint32_t obj = rep(r.obj);
    auto it = objOverrides.find(obj);
    if (it == objOverrides.end()) continue;
    bool any = false;
    std::vector<uint32_t>& list = it->second;
    for (size_t i = 0, n = list.size(); i < n; ++i) {
      OverrideRt& o = overrides[list[i]];
      if (!o.live || o.force != force || o.elem != r.elem) continue;
      const int64_t from = r.lo, to = from + int64_t(r.width), oEnd = o.lo + int64_t(o.width);
      if (o.net && !(o.lo < to && from < oEnd)) continue;
      any = true;
      // A release of a select ends the force on those bits of a net: the bits below stay with this
      // override, those above get one of their own.
      const bool below = o.net && o.lo < from, above = o.net && to < oEnd;
      if (above) {
        OverrideRt high = o;
        high.offset += static_cast<uint32_t>(to - o.lo), high.lo = to, high.width = static_cast<uint32_t>(oEnd - to);
        high.value = lv::select(o.value, static_cast<uint32_t>(to - o.lo), high.width);
        if (below) {
          const uint32_t id = static_cast<uint32_t>(overrides.size());
          std::vector<uint32_t> reads;
          collectReads(high.expr, reads);
          for (uint32_t read : reads) watch(read, Watch{Watch::Override, id, 0});
          if (high.pending) {   // what it reads has changed in this time step: it follows too
            Event ev;
            ev.kind = Event::OverrideEval, ev.a = id;
            schedule(now, std::move(ev), 0);
          }
          list.push_back(id);
          overrides.push_back(std::move(high));   // `o` is gone
        } else {
          o = std::move(high);
          continue;
        }
      }
      OverrideRt& low = overrides[list[i]];
      if (below) low.width = static_cast<uint32_t>(from - low.lo), low.value = lv::select(low.value, 0, low.width);
      else low.live = false;
    }
    if (!any) continue;
    if (objects[obj].kind == ObjKind::Net) {
      resolveNet(obj, r.elem);   // the drivers' value returns at once (9.3.2)
    } else if (force) {
      // A released variable keeps its value, unless an assign is active: that takes over.
      for (uint32_t id : it->second)
        if (overrides[id].live && !overrides[id].force && overrides[id].elem == r.elem) applyOverride(id);
    }
  }
}

// The forced bits of a net, over what its drivers give.
void Kernel::applyNetForces(uint32_t obj, uint32_t elem, LogicVec& value) {
  auto it = objOverrides.find(obj);
  if (it == objOverrides.end()) return;
  for (uint32_t id : it->second) {
    const OverrideRt& o = overrides[id];
    if (o.live && o.force && o.elem == elem && o.value.width() == o.width) lv::assignPart(value, o.lo, o.value);
  }
}

}  // namespace vams::dig
