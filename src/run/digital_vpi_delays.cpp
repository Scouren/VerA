// The digital VPI host (digital_vpi.h). Delays of nets, primitives and continuous assignments: vpi_get_delays, vpi_put_delays (IEEE 1364-2005 27.8, 27.29).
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

void Sim::VpiHost::getDelays(Obj* o, p_vpi_delay d) {
  if (specifyDelays(o, d, false)) return;
  if (o->type == vpiDelayControl) {  // Verilog-AMS 12.11: a delay control has its one delay
    Obj* e = handle(vpiDelay, o);
    V().clearError();
    if (!e || !isExprHandle(e)) {
      fail("VPI-DELAY", "vpi_get_delays: this delay control's delay is not a constant");
      return;
    }
    if (d->no_of_delays != 1) {
      fail("VPI-DELAY", "vpi_get_delays: a delay control has 1 delay");
      return;
    }
    uint32_t sc = scopeOf(e);
    setDelay(d, 0, s.delayOf(static_cast<uint32_t>(e->a), sc), sc);
    return;
  }
  const uint32_t* exprs3 = nullptr;
  uint8_t n = 0;
  uint32_t scope = 0;
  const bool net = isObject(o) && s.objects[o->a].kind == ObjKind::Net;
  if (isPrim(o)) {
    std::tie(exprs3, n, scope) = delaysOf(isPass(o) ? 3 : 1, static_cast<uint32_t>(o->a));
  } else if (o->type == vpiContAssign || o->type == vpiContAssignBit) {
    std::tie(exprs3, n, scope) = delaysOf(2, static_cast<uint32_t>(o->a));
  } else if (net) {  // 26.6.6: the net's own delay (7.14)
    if (s.netDelays.count(static_cast<uint32_t>(o->a)))
      std::tie(exprs3, n, scope) = delaysOf(4, static_cast<uint32_t>(o->a));
  } else if (o->type == vpiModPath) {
    const PathRt& p = s.paths[o->a];
    int k = d->no_of_delays;
    if (k != 1 && k != 2 && k != 3 && k != 6 && k != 12) {
      fail("VPI-DELAY", "vpi_get_delays: a module path has 1, 2, 3, 6 or 12 delays");
      return;
    }
    static const int idx[13][12] = {{},
                                    {0},
                                    {0, 1},
                                    {0, 1, 2},
                                    {},
                                    {},
                                    {0, 1, 2, 3, 4, 5},
                                    {},
                                    {},
                                    {},
                                    {},
                                    {},
                                    {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11}};
    for (int i = 0; i < k; ++i) setDelay(d, i, p.delay[idx[k][i]], p.scope);
    return;
  } else {
    fail("VPI-DELAY", "vpi_get_delays: this object has no delays");
    return;
  }
  if (n == 0) {
    fail("VPI-DELAY", "vpi_get_delays: this object was written without a delay");
    return;
  }
  int k = d->no_of_delays;
  // 27.8: a primitive has 2 or 3 delays; a continuous assignment 1 to 3 (Verilog-AMS 12.11).
  if (k < (isPrim(o) ? 2 : 1) || k > 3) {
    fail("VPI-DELAY", !isPrim(o) ? "vpi_get_delays: a continuous assignment has 1, 2 or 3 delays (Verilog-AMS 12.11)"
                                 : "vpi_get_delays: a primitive has 2 or 3 delays (IEEE 1364-2005 27.8)");
    return;
  }
  for (int i = 0; i < k; ++i) {
    uint64_t ticks = 0;
    uint32_t e = kNone32;
    if (n == 1)
      e = exprs3[0];
    else if (n >= 2)
      e = i < n ? exprs3[i] : kNone32;
    auto source = [&](uint32_t expr) {
      const uint64_t inUse = s.delayOf(expr, scope);
      const auto node = s.mtmDelays.find(expr);
      return node == s.mtmDelays.end() ? Mtm::all(inUse) : written(node->second.first, node->second.second, inUse);
    };
    Mtm m = Mtm::all(ticks);
    if (n == 2 && i == 2) {  // turn-off: the smaller of rise and fall
      const Mtm a = mtmOf(o, 0, source(exprs3[0])), b = mtmOf(o, 1, source(exprs3[1]));
      m = {std::min(a.min, b.min), std::min(a.typ, b.typ), std::min(a.max, b.max)};
    } else if (e != kNone32) {
      m = mtmOf(o, n == 1 ? 0 : i, source(e));
    }
    setDelay(d, i, m, scope);
  }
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
  uint32_t* exprs3 = nullptr;
  uint8_t* n = nullptr;
  uint32_t scope = 0;
  if (isPrim(o) && isPass(o)) {
    exprs3 = s.switches[o->a].delay;
    n = &s.switches[o->a].delays;
    scope = s.switches[o->a].scope;
  } else if (isPrim(o)) {
    exprs3 = s.gates[o->a].delay;
    n = &s.gates[o->a].delays;
    scope = s.gates[o->a].scope;
  } else if (o->type == vpiContAssign) {
    exprs3 = s.assigns[o->a].delay;
    n = &s.assigns[o->a].delays;
    scope = s.assigns[o->a].scope;
  } else {
    fail("VPI-DELAY", "vpi_put_delays: this object's delays cannot be changed here");
    return;
  }
  int k = d->no_of_delays;
  if (k < (o->type == vpiContAssign ? 1 : 2) || k > 3) {
    fail("VPI-DELAY", o->type == vpiContAssign
                          ? "vpi_put_delays: a continuous assignment takes 1, 2 or 3 delays (Verilog-AMS 12.29)"
                          : "vpi_put_delays: a primitive takes 2 or 3 delays (Verilog-AMS 12.29)");
    return;
  }
  int per = (d->mtm_flag ? 3 : 1) * (d->pulsere_flag ? 3 : 1);
  int pick = d->mtm_flag ? 1 : 0;  // the typical value
  for (int i = 0; i < k; ++i) {
    const s_vpi_time& t = d->da[i * per + pick];
    double units = d->time_type == vpiSimTime ? static_cast<double>((uint64_t(t.high) << 32) | t.low) *
                                                    std::pow(10.0, s.precision - s.scopes[scope].timeUnit)
                                              : t.real;
    if (d->append_flag && i < *n)
      units +=
          static_cast<double>(s.delayOf(exprs3[i], scope)) * std::pow(10.0, s.precision - s.scopes[scope].timeUnit);
    const uint64_t old = i < *n ? s.delayOf(exprs3[i], scope) : 0;
    exprs3[i] = s.addRealConst(units, 0);
    notePut(o, i, d, scope, s.delayOf(exprs3[i], scope), old);
  }
  *n = static_cast<uint8_t>(k);
}

}  // namespace vams::dig
