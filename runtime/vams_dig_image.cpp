// The image of a compiled digital design (vams_dig.h): written by the compiler
// (src/backend/digital_exe.cpp), read by the program. One description of every structure
// (`fields`) serves both directions.
#include <cstring>
#include <type_traits>

#include "vams_dig.h"

namespace vams::vd {
namespace {

struct Writer {
  std::string out;
  static constexpr bool reading = false;
  template <class T>
  void raw(const T& v) {
    out.append(reinterpret_cast<const char*>(&v), sizeof v);
  }
};
struct Reader {
  const char* p;
  const char* end;
  bool ok = true;
  static constexpr bool reading = true;
  template <class T>
  void raw(T& v) {
    if (size_t(end - p) < sizeof v) {
      ok = false;
      std::memset(&v, 0, sizeof v);
      return;
    }
    std::memcpy(&v, p, sizeof v);
    p += sizeof v;
  }
};

template <class A, class T>
void io(A& a, T& v);

template <class A>
void ioString(A& a, std::string& s) {
  uint64_t n = s.size();
  a.raw(n);
  if constexpr (A::reading) {
    if (!a.ok || n > uint64_t(a.end - a.p)) {
      a.ok = false;
      return;
    }
    s.assign(a.p, n);
    a.p += n;
  } else {
    a.out.append(s);
  }
}
template <class A>
void ioLogic(A& a, LogicVec& v) {
  uint32_t w = v.width();
  a.raw(w);
  if constexpr (A::reading) {
    if (!a.ok || w > (1u << 28)) {
      a.ok = false;
      return;
    }
    v = LogicVec(w);
  }
  for (uint32_t i = 0; i < v.words(); ++i) a.raw(v.a()[i]);
  for (uint32_t i = 0; i < v.words(); ++i) a.raw(v.b()[i]);
}

template <class T>
struct IsVector : std::false_type {};
template <class T>
struct IsVector<std::vector<T>> : std::true_type {};
template <class T>
struct IsMap : std::false_type {};
template <class K, class V>
struct IsMap<std::map<K, V>> : std::true_type {};
template <class T>
struct IsPair : std::false_type {};
template <class K, class V>
struct IsPair<std::pair<K, V>> : std::true_type {};

// Every structure with more than scalars: its members in order.
template <class A, class F>
void fields(A& a, Dim& d, F&& f) { f(d.left, d.right); }
template <class A, class F>
void fields(A&, Decl& o, F&& f) {
  f(o.scope, o.kind, o.net, o.var, o.dir, o.isSigned, o.hasRange, o.isAuto, o.implicit, o.initialised, o.isPort);
  f(o.range, o.width, o.dims, o.count, o.routine, o.chargeStrength);
}
template <class A, class F>
void fields(A&, Expr& e, F&& f) { f(e.op, e.flags, e.width, e.a, e.b, e.c, e.node); }
template <class A, class F>
void fields(A&, LVal& l, F&& f) { f(l.op, l.obj, l.width, l.index, l.a, l.b, l.isReal, l.node); }
template <class A, class F>
void fields(A&, Instr& i, F&& f) { f(i.op, i.flags, i.a, i.b, i.c, i.node, i.scope); }
template <class A, class F>
void fields(A&, Code& c, F&& f) { f(c.ins); }
template <class A, class F>
void fields(A&, EventItem& e, F&& f) { f(e.expr, e.edge); }
template <class A, class F>
void fields(A&, EventControl& e, F&& f) { f(e.items, e.deps); }
template <class A, class F>
void fields(A&, Driver& d, F&& f) { f(d.obj, d.elem, d.lo, d.width, d.value, d.str0, d.str1, d.strength); }
template <class A, class F>
void fields(A&, ContAssign& c, F&& f) {
  f(c.lval, c.expr, c.scope, c.node, c.drivers, c.delay[0], c.delay[1], c.delay[2], c.delays, c.str0, c.str1, c.isReal);
  f(c.isPort, c.srcObj, c.pathOut);
}
template <class A, class F>
void fields(A&, Gate& g, F&& f) {
  f(g.kind, g.scope, g.node, g.outputs, g.outDrivers, g.inputs, g.delay[0], g.delay[1], g.delay[2], g.delays, g.str0, g.str1);
  f(g.udp, g.state, g.udpState, g.outStrength, g.lastStrength, g.lastInputs, g.hasLast);
}
template <class A, class F>
void fields(A&, Terminal& t, F&& f) { f(t.obj, t.elem, t.lo); }
template <class A, class F>
void fields(A&, SwitchRt& s, F&& f) {
  f(s.a, s.b, s.ctl, s.enable, s.activeHigh, s.resistive, s.state, s.pendingState, s.hasPending, s.delay[0], s.delay[1], s.delay[2]);
  f(s.delays, s.scope, s.node);
}
template <class A, class F>
void fields(A&, PathRt& p, F&& f) {
  f(p.dst, p.srcs, p.srcExprs);
  for (uint64_t& d : p.delay) f(d);
  f(p.cond, p.ifnone, p.edge, p.edgeSensitive, p.scope, p.srcLast);
}
template <class A, class F>
void fields(A&, TimingCond& c, F&& f) { f(c.full, c.sig, c.nondeterministic); }
template <class A, class F>
void fields(A& a, TimingCheckRt& t, F&& f) {
  sim::TimingCheckSpec s = t.check.spec();
  f(s.kind, s.refEdges, s.dataEdges, s.limit, s.limit2, s.threshold, s.startOffset, s.eventBased, s.remainActive);
  if constexpr (A::reading) t.check = sim::TimingCheck(s);
  f(t.scope, t.node, t.refExpr, t.dataExpr, t.refCond, t.dataCond, t.stampCond, t.checkCond, t.notifier, t.name);
}
template <class A, class F>
void fields(A&, NetDelayRt& d, F&& f) { f(d.delay[0], d.delay[1], d.delay[2], d.n, d.scope); }
template <class A, class F>
void fields(A&, Watch& w, F&& f) { f(w.kind, w.id, w.serial); }
template <class A, class F>
void fields(A&, ScopeImg& s, F&& f) { f(s.kind, s.parent, s.module, s.timeUnit, s.timePrec, s.path, s.name, s.moduleName, s.library, s.children); }
template <class A, class F>
void fields(A&, RoutineImg& r, F&& f) { f(r.kind, r.automatic, r.scope, r.result, r.code, r.frameVals, r.frameReals, r.ports, r.autoObjects, r.portDirs, r.name); }
template <class A, class F>
void fields(A&, UdpImg& u, F&& f) { f(u.inputs, u.sequential, u.rows); }
template <class A, class F>
void fields(A&, DiagSite& d, F&& f) { f(d.file, d.offset, d.error, d.warning, d.noProgress); }
template <class A, class F>
void fields(A&, CompiledDiag& d, F&& f) { f(d.file, d.offset, d.seq, d.severity, d.text); }

template <class A, class T>
void io(A& a, T& v) {
  if constexpr (std::is_arithmetic_v<T> || std::is_enum_v<T>) {
    a.raw(v);
  } else if constexpr (std::is_same_v<T, std::string>) {
    ioString(a, v);
  } else if constexpr (std::is_same_v<T, LogicVec>) {
    ioLogic(a, v);
  } else if constexpr (IsVector<T>::value) {
    uint64_t n = v.size();
    a.raw(n);
    if constexpr (A::reading) {
      if (!a.ok || n > uint64_t(a.end - a.p)) {   // every element takes at least one byte
        a.ok = false;
        return;
      }
      v.resize(n);
    }
    for (auto& x : v) {
      if constexpr (std::is_same_v<std::decay_t<decltype(x)>, bool>) {
        bool b = x;
        io(a, b);
        x = b;
      } else {
        io(a, x);
      }
    }
  } else if constexpr (IsMap<T>::value) {
    uint64_t n = v.size();
    a.raw(n);
    if constexpr (A::reading) {
      v.clear();
      for (uint64_t i = 0; i < n && a.ok; ++i) {
        typename T::key_type k{};
        typename T::mapped_type m{};
        io(a, k);
        io(a, m);
        v.emplace(std::move(k), std::move(m));
      }
    } else {
      for (auto& [k, m] : v) {
        auto key = k;
        io(a, key);
        io(a, m);
      }
    }
  } else if constexpr (IsPair<T>::value) {
    io(a, v.first);
    io(a, v.second);
  } else {
    fields(a, v, [&](auto&... xs) { (io(a, xs), ...); });
  }
}

template <class A>
void image(A& a, Image& m) {
  auto f = [&](auto&... xs) { (io(a, xs), ...); };
  uint32_t magic = 0x56444931;   // "VDI1"
  f(magic);
  if (magic != 0x56444931) {
    if constexpr (A::reading) a.ok = false;
    return;
  }
  f(m.precision, m.objects, m.objNames, m.slot, m.alias, m.numVals, m.numReals, m.scopes, m.topScopes, m.routines, m.udps);
  f(m.exprs, m.extra, m.consts, m.realConsts, m.stringLiteral);
  f(m.lvals, m.codes, m.eventControls, m.assigns, m.drivers, m.gates, m.messages, m.gateNames, m.processCode, m.processScope);
  f(m.switches, m.objSwitches, m.paths, m.portPaths, m.timingChecks, m.netDelays, m.watchers, m.objDrivers, m.settleFirst);
  f(m.nodeText, m.printTimescale, m.eventBudget, m.errorLimit, m.inputName, m.sourceDir, m.plusargs, m.diagSites, m.noSite);
  f(m.compiled, m.compiledErrors, m.compiledWarnings, m.mixed, m.prefix);
}

}  // namespace

std::string Image::serialize() const {
  Writer w;
  image(w, const_cast<Image&>(*this));
  return std::move(w.out);
}

bool Image::deserialize(const char* data, size_t size) {
  Reader r{data, data + size};
  image(r, *this);
  return r.ok && r.p == r.end;
}

}  // namespace vams::vd
