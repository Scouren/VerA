// The image of a bound digital design (dig/image.h), written by the compiler and read by the program.
#include "image_io.h"

namespace vams::dig {
namespace {
using bytes::count;
using bytes::io;
using bytes::Reader;
using bytes::Writer;

template <class A>
void image(A& a, Kernel& k, ProgramInfo& info) {
  auto f = [&](auto&... xs) {
    (io(a, xs), ...);
  };
  uint32_t magic = 0x56444936;  // "VDI6"
  f(magic);
  if (magic != 0x56444936) {
    if constexpr (A::reading) a.ok = false;
    return;
  }
  // the interner: every name, in the order of their symbols
  uint64_t names = k.strings.size();
  if (!count(a, names)) return;
  for (uint32_t i = 1; i < names && a.ok; ++i) {
    std::string s;
    if constexpr (!A::reading) s = std::string(k.strings.str(Symbol(i)));
    io(a, s);
    if constexpr (A::reading) {
      if (k.strings.intern(s).v != i) a.ok = false;  // a name twice: not an image this program wrote
    }
  }
  elab::Design& d = k.design;
  f(d.scopes, d.topScopes, d.objects, d.params, d.routines, d.branches, d.items, d.udps, d.modulePorts, d.moduleDefs,
    d.udpDefs);
  f(d.precision, d.anyTimescale, d.exprs, d.extra, d.consts, d.realConsts);
  f(k.objRt, k.routineRt, k.lvals, k.codes, k.eventControls, k.assigns, k.drivers, k.gates, k.messages, k.processes,
    k.processIsAlways);
  f(k.watchers, k.objDrivers, k.settleFirst, k.switches, k.objSwitches, k.timingChecks, k.paths, k.portPaths,
    k.negativeTiming, k.pulseStyles, k.netDelays, k.paramConsts);
  f(k.fio.sourceDir, k.plusargs, k.eventBudget, k.vamsFormats);
  f(k.plan);
  f(k.connectScope, k.driverUpdates, k.segregated);  // Verilog-AMS 9.22 (driver_access.cpp)
  // storage: the slots' sizes, and the values of the declarations elaboration initialised
  uint64_t nv = k.vals.size(), nr = k.reals.size();
  f(nv, nr);
  if constexpr (A::reading) {
    if (!a.ok || nv > (uint64_t(1) << 32) ||
        nr > (uint64_t(1) << 32)) {  // cells, not bytes: most have no value in the image
      a.ok = false;
      return;
    }
    k.vals.resize(nv);
    k.reals.assign(nr, 0.0);
  }
  for (uint32_t i = 0; i < k.objRt.size() && i < d.objects.size() && a.ok; ++i) {
    const ObjRt& o = k.objRt[i];
    if (!o.ready || d.objects[i].isAuto || o.slot == kNone32) continue;
    for (uint32_t e = 0; e < d.objects[i].count && a.ok; ++e) {
      if (d.objects[i].kind == ObjKind::Real) {
        if (o.slot + e >= k.reals.size())
          a.ok = false;
        else
          f(k.reals[o.slot + e]);
      } else {
        if (o.slot + e >= k.vals.size())
          a.ok = false;
        else
          f(k.vals[o.slot + e]);
      }
    }
  }
  f(info.diagSites, info.noSite, info.stringLiterals, info.nodeText, info.printTimescale, info.compiled,
    info.compiledErrors, info.compiledWarnings);
  f(info.errorLimit, info.inputName, info.mixed, info.prefix, info.elaborationDiags, info.links, info.linkObjs,
    info.linkWreal);
}

}  // namespace

std::string writeImage(const Kernel& k, const ProgramInfo& info) {
  Writer w;
  image(w, const_cast<Kernel&>(k), const_cast<ProgramInfo&>(info));
  return std::move(w.out);
}

bool readImage(const char* data, size_t size, Kernel& k, ProgramInfo& info) {
  Reader r{data, data + size};
  image(r, k, info);
  return r.ok && r.p == r.end;
}

}  // namespace vams::dig
