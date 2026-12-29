// The event-driven digital model of the device contract (vams_digital, runtime/vams_model.h,
// ABI 6): an instance of a compiled Verilog design that a host drives through its top
// module's ports, as the mixed-signal runner drives a digital half (vams_dig_mixed.cpp).
#include <cmath>
#include <cstring>

#include "vams_dig.h"
#include "vams_model.h"

namespace vams::dig {
namespace {

struct Instance {
  ProgramKernel* rt;
  const vams_digital* d;
  bool started = false;
  std::string diagnostics;
};

void startOnce(Instance& in) {
  if (in.started) return;
  in.started = true;
  in.rt->start();
}

LogicVec fromPlanes(uint32_t width, const uint64_t* a, const uint64_t* b) {
  LogicVec v(width);
  for (uint32_t i = 0; i < v.words(); ++i) v.a()[i] = a[i], v.b()[i] = b[i];
  v.normalize();
  return v;
}

}  // namespace
}  // namespace vams::dig

using namespace vams;
using namespace vams::dig;

extern "C" {

void* vd_lib_create(const vams_digital* d) {
  ProgramKernel* rt = makeKernel(static_cast<const vd_program*>(d->program));
  if (!rt) return nullptr;
  // the digital half of a split design: as `vamsc --run` reports its run
  if (rt->info.elaborationDiags) rt->reportElaboration();
  return new Instance{rt, d, false, {}};
}
void vd_lib_destroy(void* p) {
  auto* in = static_cast<Instance*>(p);
  if (!in) return;
  in->rt->flushFiles();
  delete in->rt;
  delete in;
}
void vd_lib_set(void* p, uint32_t port, const uint64_t* a, const uint64_t* b, uint64_t at) {
  auto* in = static_cast<Instance*>(p);
  Kernel& rt = *in->rt;
  startOnce(*in);
  if (port >= in->d->num_ports) return;
  uint32_t obj = rt.rep(in->d->port_decl[port]);
  const elab::Decl& o = rt.objects[obj];
  if (o.kind == ObjKind::Real) {
    double r;
    std::memcpy(&r, a, sizeof r);
    if (at <= rt.now)
      rt.writeReal(obj, 0, r);
    else {
      Event ev;
      ev.kind = Event::NbaReal, ev.a = obj, ev.real = r;
      rt.schedule(at, std::move(ev), 0);
    }
    return;
  }
  LogicVec v = fromPlanes(o.width, a, b);
  if (at <= rt.now) {
    rt.writeBits(obj, 0, 0, v, true);
    return;
  }
  Event ev;
  ev.kind = Event::Nba, ev.a = obj, ev.lo = 0, ev.width = o.width, ev.value = std::move(v);
  rt.schedule(at, std::move(ev), 0);
}
void vd_lib_get(void* p, uint32_t port, uint64_t* a, uint64_t* b) {
  auto* in = static_cast<Instance*>(p);
  Kernel& rt = *in->rt;
  if (port >= in->d->num_ports) return;
  uint32_t obj = rt.rep(in->d->port_decl[port]);
  const elab::Decl& o = rt.objects[obj];
  if (o.kind == ObjKind::Real) {
    double r = rt.objReal(obj, 0);
    std::memcpy(a, &r, sizeof r);
    b[0] = 0;
    return;
  }
  const LogicVec& v = rt.objVal(obj, 0);
  for (uint32_t i = 0; i < v.words(); ++i) a[i] = v.a()[i], b[i] = v.b()[i];
}
int vd_lib_next_time(void* p, uint64_t* t) {
  auto* in = static_cast<Instance*>(p);
  startOnce(*in);
  return !in->rt->finished && in->rt->sched.nextTime(*t) ? 1 : 0;
}
void vd_lib_run_until(void* p, uint64_t t) {
  auto* in = static_cast<Instance*>(p);
  startOnce(*in);
  Kernel& rt = *in->rt;
  rt.runUntil(t);
  if (rt.finished) rt.checkMonitors();
}
uint64_t vd_lib_now(void* p) {
  return static_cast<Instance*>(p)->rt->now;
}
int vd_lib_finished(void* p) {
  Kernel& rt = *static_cast<Instance*>(p)->rt;
  return rt.exitCode ? rt.exitCode : rt.finished ? 1 : 0;
}
const char* vd_lib_transcript(void* p) {
  return static_cast<Instance*>(p)->rt->out.c_str();
}
const char* vd_lib_diagnostics(void* p) {
  auto* in = static_cast<Instance*>(p);
  in->diagnostics = renderSorted(in->rt->diagList->diags);
  return in->diagnostics.c_str();
}

}  // extern "C"
