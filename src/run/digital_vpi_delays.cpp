// The digital VPI host (digital_vpi.h). Delays of nets, primitives and continuous assignments: vpi_get_delays,
// vpi_put_delays (IEEE 1364-2005 27.8, 27.29).
#include "digital_vpi.h"

namespace vams::dig {

// One element of a delay array: 27.9, the format is the delay structure's time_type, whatever the
// elements say. With append_flag the value is added to `old`.
uint64_t Sim::VpiHost::putTicks(const s_vpi_delay* d, size_t i, uint32_t scope, uint64_t old) const {
  s_vpi_time t = d->da[i];
  t.type = d->time_type;
  return ticksOf(t, scope) + (d->append_flag ? old : 0);
}

uint64_t Sim::VpiHost::constTicks(uint32_t scope, uint32_t node, uint64_t otherwise) {
  Value v;
  bool sg = false;
  s.quiet++;
  const bool ok = node && s.constValue(scope, node, v, true, &sg);
  s.quiet--;
  int64_t k = 0;
  if (!ok || (!v.isReal && !lv::toInt64(v.v, sg, k))) return otherwise;
  return s.delayTicks(v.isReal ? v.r : static_cast<double>(k), scope);
}

Sim::VpiHost::Mtm Sim::VpiHost::written(uint32_t scope, uint32_t node, uint64_t inUse) {
  node = s.unwrap(node);
  if (!node || s.kind(node) != NodeKind::MinTypMax) return Mtm::all(inUse);
  const uint32_t rest = s.ast.rhs(NodeId(node));
  return Mtm::of({constTicks(scope, s.ast.lhs(NodeId(node)), inUse), constTicks(scope, s.ast.extra[rest], inUse),
                  constTicks(scope, s.ast.extra[rest + 1], inUse)},
                 inUse);
}

Sim::VpiHost::Mtm Sim::VpiHost::mtmOf(const Obj* o, int i, Mtm source) {
  const auto put = putMtm_.find({o->type, o->a, i});
  return put != putMtm_.end() && put->second.typ == source.typ ? put->second : source;
}

void Sim::VpiHost::notePut(const Obj* o, int i, const s_vpi_delay* d, uint32_t scope, uint64_t inUse, uint64_t old) {
  const int per = 3 * (d->pulsere_flag ? 3 : 1);
  if (d->mtm_flag)
    putMtm_[{o->type, o->a, i}] = {putTicks(d, static_cast<size_t>(i * per), scope, old), inUse,
                                   putTicks(d, static_cast<size_t>(i * per + 2), scope, old)};
  else
    putMtm_.erase({o->type, o->a, i});
}

uint64_t Sim::VpiHost::ticksOf(const s_vpi_time& t, uint32_t scope) const {
  if (t.type == vpiSimTime) return (uint64_t(t.high) << 32) | t.low;
  double x = t.real * std::pow(10.0, s.scopes[scope].timeUnit - s.precision);
  return x <= 0 ? 0 : static_cast<uint64_t>(std::llround(x));
}

// 26.3.4: the delay of a primitive (kind 1) or continuous assignment (2): none, the
// one expression, or a vpiListOp operation of them (vpiOperation c = 11, a = the object, b = kind).
std::tuple<const uint32_t*, uint8_t, uint32_t> Sim::VpiHost::delaysOf(uint32_t kind, uint32_t i) const {
  if (kind == 1) return {s.gates[i].delay, s.gates[i].delays, s.gates[i].scope};
  if (kind == 3) return {s.switches[i].delay, s.switches[i].delays, s.switches[i].scope};
  if (kind == 4) {  // a net's own (7.14)
    const auto it = s.netDelays.find(i);
    return {it->second.delay, it->second.n, it->second.scope};
  }
  return {s.assigns[i].delay, s.assigns[i].delays, s.assigns[i].scope};
}

Obj* Sim::VpiHost::delayHandle(uint32_t kind, uint32_t i) {
  auto [d, n, sc] = delaysOf(kind, i);
  if (n == 0) return nullptr;
  if (n == 1) return exprHandle(d[0], sc);
  return make(vpiOperation, i, kind, kDelays);
}

uint64_t Sim::VpiHost::ticksOf(const s_vpi_time* t, uint32_t scope) {
  if (t->type == vpiSimTime) return (uint64_t(t->high) << 32) | t->low;
  if (t->type == vpiScaledRealTime) {
    if (scope == kNone32) {
      double ticks = std::round(t->real);
      return !(ticks > 0) ? 0 : ticks >= 0x1p64 ? UINT64_MAX : static_cast<uint64_t>(ticks);
    }
    return s.delayTicks(t->real, scope);
  }
  return 0;
}

// Delay `i` (0 rise, 1 fall, 2 turn-off) of an object with the `n` delays `d` (7.14.1): one is all of them, and of two
// the smaller is the third.
Sim::VpiHost::Mtm Sim::VpiHost::delayAt(const Obj* o, const uint32_t* d, uint8_t n, uint32_t scope, int i) {
  auto own = [&](int k) {
    if (d[k] == kNone32) return Mtm::all(0);  // a trireg net with a charge decay time alone (Annex D.1)
    const uint64_t inUse = s.delayOf(d[k], scope);
    const auto node = s.mtmDelays.find(d[k]);
    return mtmOf(o, k,
                 node == s.mtmDelays.end() ? Mtm::all(inUse) : written(node->second.first, node->second.second, inUse));
  };
  if (n == 0) return Mtm::all(0);
  if (n == 1 || i < n) return own(n == 1 ? 0 : i);
  const Mtm a = own(0), b = own(1);
  return {std::min(a.min, b.min), std::min(a.typ, b.typ), std::min(a.max, b.max)};
}

void Sim::VpiHost::getDelays(Obj* o, p_vpi_delay d) {
  if (specifyDelays(o, d, false)) return;
  auto refuse = [&](const char* why) {
    fail("VPI-DELAY", std::string("vpi_get_delays: ") + why);
  };
  if (o->type == vpiDelayControl) {  // Verilog-AMS 12.11: a delay control has its one delay
    Obj* e = handle(vpiDelay, o);
    V().clearError();
    if (!e || !isExprHandle(e)) return refuse("this delay control's delay is not a constant");
    if (d->no_of_delays != 1) return refuse("a delay control has 1 delay");
    const uint32_t sc = scopeOf(e);
    return setDelay(d, 0, s.delayOf(static_cast<uint32_t>(e->a), sc), sc);
  }
  const uint32_t id = static_cast<uint32_t>(o->a);
  uint32_t kind = 0;  // of delaysOf
  if (isPrim(o))
    kind = isPass(o) ? 3 : 1;
  else if (o->type == vpiContAssign || o->type == vpiContAssignBit)
    kind = 2;
  else if (isObject(o) && s.objects[id].kind == ObjKind::Net)  // 26.6.6: the net's own delay (7.14)
    kind = 4;
  else
    return refuse("this object has no delays");
  if (kind == 4 && !s.netDelays.count(id)) return refuse("this object was written without a delay");
  const auto [exprs, n, scope] = delaysOf(kind, id);
  if (n == 0) return refuse("this object was written without a delay");
  // 27.8: a primitive has 2 or 3 delays; a continuous assignment 1 to 3 (Verilog-AMS 12.11).
  const int k = d->no_of_delays;
  if (k < (isPrim(o) ? 2 : 1) || k > 3)
    return refuse(isPrim(o) ? "a primitive has 2 or 3 delays (IEEE 1364-2005 27.8)"
                            : "a continuous assignment has 1, 2 or 3 delays (Verilog-AMS 12.11)");
  for (int i = 0; i < k; ++i) setDelay(d, i, delayAt(o, exprs, n, scope, i), scope);
}

void Sim::VpiHost::setDelay(p_vpi_delay d, int i, const Mtm& m, uint32_t scope) {
  int per = (d->mtm_flag ? 3 : 1) * (d->pulsere_flag ? 3 : 1);
  for (int j = 0; j < per; ++j) {
    s_vpi_time& t = d->da[i * per + j];
    t.type = d->time_type;
    fillTime(t, !d->mtm_flag || j % 3 == 1 ? m.typ : j % 3 == 0 ? m.min : m.max, scope);
  }
}

void Sim::VpiHost::putDelays(Obj* o, p_vpi_delay d) {
  if (!d || !d->da) {
    fail("VPI-ARG",
         std::string("vpi_put_delays: ") + (d ? "the delay array (da) is NULL" : "the delay structure is NULL"));
    return;
  }
  if (d->time_type != vpiScaledRealTime && d->time_type != vpiSimTime) {
    fail("VPI-ARG", "vpi_put_delays: time_type is vpiScaledRealTime or vpiSimTime");
    return;
  }
  if (specifyDelays(o, d, true)) return;
  auto change = [&](auto& of) {  // a gate, a switch or an assignment
    const bool assignment = o->type == vpiContAssign;
    const int k = d->no_of_delays;
    if (k < (assignment ? 1 : 2) || k > 3) {
      fail("VPI-DELAY", assignment
                            ? "vpi_put_delays: a continuous assignment takes 1, 2 or 3 delays (Verilog-AMS 12.29)"
                            : "vpi_put_delays: a primitive takes 2 or 3 delays (Verilog-AMS 12.29)");
      return;
    }
    const double unit = std::pow(10.0, s.precision - s.scopes[of.scope].timeUnit);
    const int per = (d->mtm_flag ? 3 : 1) * (d->pulsere_flag ? 3 : 1), typical = d->mtm_flag ? 1 : 0;
    uint64_t old[3];
    for (int i = 0; i < k; ++i) old[i] = delayAt(o, of.delay, of.delays, of.scope, i).typ;
    for (int i = 0; i < k; ++i) {
      const uint64_t ticks = putTicks(d, static_cast<size_t>(i * per + typical), of.scope, old[i]);
      of.delay[i] = s.addRealConst(static_cast<double>(ticks) * unit, 0);
      notePut(o, i, d, of.scope, ticks, old[i]);
    }
    of.delays = static_cast<uint8_t>(k);
  };
  if (isPrim(o) && isPass(o))
    change(s.switches[o->a]);
  else if (isPrim(o))
    change(s.gates[o->a]);
  else if (o->type == vpiContAssign)
    change(s.assigns[o->a]);
  else
    fail("VPI-DELAY", "vpi_put_delays: this object's delays cannot be changed here");
}

}  // namespace vams::dig
