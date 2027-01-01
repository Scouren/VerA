// The image of a bound digital design (dig/image.h): one description of every structure
// (`fields`) serves writing (the compiler) and reading (the program).
#include "vams/dig/image.h"

#include <cstring>
#include <type_traits>

namespace vams::dig {
namespace {

struct Writer {
  std::string out;
  static constexpr bool reading = false;
  bool ok = true;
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

template <class T>
struct IsVector : std::false_type {};
template <class T>
struct IsVector<std::vector<T>> : std::true_type {};
template <class T>
struct IsGrowOnly : std::false_type {};
template <class T>
struct IsGrowOnly<GrowOnly<T>> : std::true_type {};
template <class T>
struct IsMap : std::false_type {};
template <class K, class V>
struct IsMap<std::map<K, V>> : std::true_type {};
template <class K, class V>
struct IsMap<std::unordered_map<K, V>> : std::true_type {};
template <>
struct IsMap<elab::ScopeNames> : std::true_type {};
template <class T>
struct IsSet : std::false_type {};
template <class K>
struct IsSet<std::set<K>> : std::true_type {};
template <class T>
struct IsPair : std::false_type {};
template <class K, class V>
struct IsPair<std::pair<K, V>> : std::true_type {};

template <class A, class T>
void io(A& a, T& v);

template <class A>
bool count(A& a, uint64_t& n) {
  a.raw(n);
  if constexpr (A::reading) {
    if (!a.ok || n > uint64_t(a.end - a.p)) {  // every element takes at least one byte
      a.ok = false;
      return false;
    }
  }
  return true;
}

// Every structure with more than scalars: its members in order.
#define F(...) f(__VA_ARGS__)
template <class A, class Fn>
void fields(A&, elab::Dim& d, Fn&& f) {
  F(d.left, d.right);
}
template <class A, class Fn>
void fields(A&, Symbol& s, Fn&& f) {
  F(s.v);
}
template <class A, class Fn>
void fields(A&, elab::Decl& o, Fn&& f) {
  F(o.name, o.scope, o.kind, o.net, o.var, o.dir, o.isSigned, o.hasRange, o.isAuto, o.implicit, o.initialised, o.isPort,
    o.portDecl, o.typeDecl);
  F(o.range, o.width, o.dims, o.count, o.routine, o.node, o.declTok, o.chargeStrength, o.delayNode, o.delayScope,
    o.discipline);
}
template <class A, class Fn>
void fields(A&, elab::PortPart& p, Fn&& f) {
  F(p.obj, p.lo, p.width);
}
template <class A, class Fn>
void fields(A&, elab::PortInfo& p, Fn&& f) {
  F(p.name, p.obj, p.exprNode, p.node, p.parts);
}
template <class A, class Fn>
void fields(A&, elab::PortBinding& p, Fn&& f) {
  F(p.port, p.actual);
}
template <class A, class Fn>
void fields(A&, elab::Param& p, Fn&& f) {
  F(p.name, p.scope, p.isLocal, p.isReal, p.isSigned, p.isString, p.stringType, p.hasRange, p.typed, p.resolved,
    p.specparam, p.range, p.value, p.real);
  F(p.node, p.group, p.valueNode, p.valueScope, p.source);
}
template <class A, class Fn>
void fields(A&, elab::Entity& e, Fn&& f) {
  F(e.kind, e.id);
}
template <class A, class Fn>
void fields(A&, elab::Scope& s, Fn&& f) {
  F(s.kind, s.name, s.parent, s.module, s.defNode, s.routine, s.automatic, s.timeUnit, s.timePrec, s.hasTimescale,
    s.unconnectedDrive, s.delayMode, s.names);
  F(s.children, s.path, s.unnamedGen, s.moduleName, s.genvarValue, s.genvarName, s.instNode, s.instanceOf, s.arrayIndex,
    s.arrayCount, s.arrayPos);
  F(s.bindings, s.library, s.config, s.configPath, s.configName, s.items);
}
template <class A, class Fn>
void fields(A&, elab::Routine& r, Fn&& f) {
  F(r.kind, r.name, r.scope, r.node, r.automatic, r.analog, r.result, r.ports, r.portDirs, r.autoObjects);
}
template <class A, class Fn>
void fields(A&, elab::Branch& b, Fn&& f) {
  F(b.name, b.scope, b.node);
}
template <class A, class Fn>
void fields(A&, elab::Item& i, Fn&& f) {
  F(i.kind, i.scope, i.node, i.aux, i.aux2);
}
template <class A, class Fn>
void fields(A&, elab::Udp& u, Fn&& f) {
  F(u.name, u.node, u.sequential, u.inputs, u.initial, u.hasInitial, u.portNames, u.rows, u.valid);
  if constexpr (A::reading) {
    size_t bad = 0;
    u.table = sim::UdpTable();
    u.table.build(u.inputs, u.sequential, u.rows, bad);
  }
}
template <class A, class Fn>
void fields(A&, elab::Expr& e, Fn&& f) {
  F(e.op, e.flags, e.width, e.a, e.b, e.c, e.node);
}

template <class A, class Fn>
void fields(A&, ObjRt& o, Fn&& f) {
  F(o.slot, o.ready, o.alias);
}
template <class A, class Fn>
void fields(A&, RoutineRt& r, Fn&& f) {
  F(r.compiled, r.compiling, r.code, r.frameVals, r.frameReals);
}
template <class A, class Fn>
void fields(A&, LVal& l, Fn&& f) {
  F(l.op, l.obj, l.width, l.index, l.a, l.b, l.isReal, l.node);
}
template <class A, class Fn>
void fields(A&, Instr& i, Fn&& f) {
  F(i.op, i.flags, i.a, i.b, i.c, i.node, i.scope);
}
template <class A, class Fn>
void fields(A&, Code& c, Fn&& f) {
  F(c.ins, c.starts);
}
template <class A, class Fn>
void fields(A&, EventItem& e, Fn&& f) {
  F(e.expr, e.edge);
}
template <class A, class Fn>
void fields(A&, EventControl& e, Fn&& f) {
  F(e.items, e.deps);
}
template <class A, class Fn>
void fields(A&, Driver& d, Fn&& f) {
  F(d.obj, d.elem, d.lo, d.width, d.value, d.str0, d.str1, d.strength, d.scope);
}
template <class A, class Fn>
void fields(A&, LoadDelay& l, Fn&& f) {
  F(l.src, l.lo, l.width, l.last);
  for (uint64_t& t : l.ticks) F(t);
}
template <class A, class Fn>
void fields(A&, PathBit& b, Fn&& f) {
  F(b.active, b.at, b.src, b.alive);
}
template <class A, class Fn>
void fields(A&, ContAssign& c, Fn&& f) {
  F(c.lval, c.expr, c.scope, c.node, c.drivers, c.delay[0], c.delay[1], c.delay[2], c.delays, c.str0, c.str1, c.isReal,
    c.generation);
  F(c.last, c.hasLast, c.isPort, c.collapsed, c.srcObj, c.pathOut, c.pathInside, c.sdfDelay, c.loads);
  F(c.pathBits, c.driven);
}
template <class A, class Fn>
void fields(A&, Gate& g, Fn&& f) {
  F(g.kind, g.scope, g.node, g.outputs, g.outDrivers, g.inputs, g.delay[0], g.delay[1], g.delay[2], g.delays, g.str0,
    g.str1);
  F(g.udp, g.generation, g.state, g.udpState, g.outStrength, g.lastStrength, g.lastInputs, g.hasLast, g.name);
}
template <class A, class Fn>
void fields(A&, Terminal& t, Fn&& f) {
  F(t.obj, t.elem, t.lo);
}
template <class A, class Fn>
void fields(A&, SwitchRt& s, Fn&& f) {
  F(s.a, s.b, s.ctl, s.enable, s.activeHigh, s.resistive, s.state, s.pendingState, s.hasPending, s.delay[0], s.delay[1],
    s.delay[2]);
  F(s.delays, s.generation, s.scope, s.node, s.isPort);
}
template <class A, class Fn>
void fields(A&, PathRt& p, Fn&& f) {
  F(p.dst, p.dstLo, p.dstWidth, p.full, p.srcs, p.srcExprs, p.srcLo, p.srcWidth);
  for (uint64_t& d : p.delay) F(d);
  F(p.delayNode, p.delayExprs, p.cond, p.ifnone, p.condText, p.limits, p.edge, p.edgeSensitive, p.scope, p.srcTime,
    p.srcLast);
}
template <class A, class Fn>
void fields(A&, TimingCond& c, Fn&& f) {
  F(c.full, c.sig, c.nondeterministic, c.text);
}
template <class A, class Fn>
void fields(A&, TimingCheckRt& t, Fn&& f) {
  sim::TimingCheckSpec s = t.check.spec();
  F(s.kind, s.refEdges, s.dataEdges, s.limit, s.limit2, s.threshold, s.startOffset, s.endOffset, s.eventBased,
    s.remainActive, s.openAtReference);
  if constexpr (A::reading) t.check = sim::TimingCheck(s);
  F(t.scope, t.node, t.name, t.refExpr, t.dataExpr, t.refCond, t.dataCond, t.stampCond, t.checkCond, t.notifier,
    t.lastRef, t.lastData);
  F(t.seenRef, t.seenData, t.timerAt, t.timerGen, t.hasSigned, t.rawLimit, t.rawLimit2, t.refSig, t.dataSig, t.refDelay,
    t.dataDelay);
}
template <class A, class Fn>
void fields(A&, Kernel::NetDelayRt& d, Fn&& f) {
  F(d.delay[0], d.delay[1], d.delay[2], d.n, d.scope);
}
template <class A, class Fn>
void fields(A&, Kernel::PulseStyle& p, Fn&& f) {
  F(p.onDetect, p.showCancelled);
}
template <class A, class Fn>
void fields(A&, Watch& w, Fn&& f) {
  F(w.kind, w.id, w.serial);
}
template <class A, class Fn>
void fields(A&, Plan::Unit& u, Fn&& f) {
  F(u.id, u.proc);
}
template <class A, class Fn>
void fields(A&, Plan::Batch& b, Fn&& f) {
  F(b.first, b.count, b.constant, b.alone);
}
template <class A, class Fn>
void fields(A&, Plan::Fan& x, Fn&& f) {
  F(x.unit, x.mask);
}
template <class A, class Fn>
void fields(A&, Plan::Group& g, Fn&& f) {
  F(g.batches, g.delay, g.derived);
}
template <class A, class Fn>
void fields(A&, Plan::Sense& s, Fn&& f) {
  F(s.target, s.edge);
}
template <class A, class Fn>
void fields(A&, Plan::Clock::Step& s, Fn&& f) {
  F(s.delay, s.value);
}
template <class A, class Fn>
void fields(A&, Plan::Clock& c, Fn&& f) {
  F(c.code, c.head, c.obj, c.scope, c.counted, c.steps);
}
template <class A, class Fn, class T>
void fields(A&, Rows<T>& r, Fn&& f) {
  F(r.start, r.list);
}
template <class A, class Fn>
void fields(A&, Plan::Delays& d, Fn&& f) {
  F(d.on, d.reach, d.looks, d.quiet, d.root);
}
template <class A, class Fn>
void fields(A&, Plan& p, Fn&& f) {
  F(p.on, p.delays, p.shows, p.late, p.shorts, p.keepOf, p.unnamed, p.naming, p.unseen, p.apart, p.made, p.madeObjects,
    p.units, p.queuedUnits, p.batches, p.objFan, p.cellBase, p.cellFan, p.groups, p.members, p.exact, p.senses,
    p.clocks, p.placeOf, p.mode, p.swept, p.observed, p.threadReads, p.midReads, p.dumped);
}
template <class A, class Fn>
void fields(A&, DiagSite& d, Fn&& f) {
  F(d.file, d.offset, d.error, d.warning, d.noProgress);
}
template <class A, class Fn>
void fields(A&, CompiledDiag& d, Fn&& f) {
  F(d.file, d.offset, d.seq, d.severity, d.text);
}
template <class A, class Fn>
void fields(A&, MixedLinks::Link& l, Fn&& f) {
  F(l.cell, l.sig, l.plane, l.first, l.last, l.select, l.sameTime, l.elem, l.text, l.length, l.atEvent);
}
template <class A, class Fn>
void fields(A&, MixedLinks& m, Fn&& f) {
  F(m.inputs, m.flags, m.outputs, m.probes, m.events, m.latched);
}
#undef F

// A vector of these is its bytes: one copy to read it. (Written member by member over the
// bytes of a default one, for the padding to be the same in every image.)
template <class T>
constexpr bool kFlat = std::is_trivially_copyable_v<T> && !std::is_same_v<T, bool>;
template <class T>
void flat(Writer& w, char* bytes, const char* from, T& v) {
  if constexpr (std::is_arithmetic_v<T> || std::is_enum_v<T>)
    std::memcpy(bytes + (reinterpret_cast<const char*>(&v) - from), &v, sizeof v);
  else
    fields(w, v, [&](auto&... xs) { (flat(w, bytes, from, xs), ...); });
}

template <class A, class T>
void io(A& a, T& v) {
  if constexpr (std::is_arithmetic_v<T> || std::is_enum_v<T>) {
    a.raw(v);
  } else if constexpr (std::is_same_v<T, std::string>) {
    uint64_t n = v.size();
    if (!count(a, n)) return;
    if constexpr (A::reading) {
      v.assign(a.p, n);
      a.p += n;
    } else {
      a.out.append(v);
    }
  } else if constexpr (std::is_same_v<T, LogicVec>) {
    uint32_t w = v.width();
    a.raw(w);
    if constexpr (A::reading) {
      if (!a.ok || w > (1u << 28) || uint64_t(w) / 4 > uint64_t(a.end - a.p)) {
        a.ok = false;
        return;
      }
      if (w && w <= 64) {
        uint64_t planes[2];
        a.raw(planes);
        v = LogicVec(w, planes[0], planes[1]);
        return;
      }
      v = LogicVec(w);
    }
    for (uint32_t i = 0; i < v.words(); ++i) a.raw(v.a()[i]);
    for (uint32_t i = 0; i < v.words(); ++i) a.raw(v.b()[i]);
  } else if constexpr (IsGrowOnly<T>::value) {
    io(a, v.vec());
  } else if constexpr (IsVector<T>::value) {
    uint64_t n = v.size();
    if (!count(a, n)) return;
    if constexpr (kFlat<typename T::value_type>) {
      using E = typename T::value_type;
      if constexpr (A::reading) {
        if (n > uint64_t(a.end - a.p) / sizeof(E)) {
          a.ok = false;
          return;
        }
        v.resize(n);
        if (n) std::memcpy(static_cast<void*>(v.data()), a.p, n * sizeof(E));
        a.p += n * sizeof(E);
      } else {
        static const E plain{};
        for (E& e : v) {
          char bytes[sizeof(E)];
          std::memcpy(bytes, &plain, sizeof bytes);
          flat(a, bytes, reinterpret_cast<const char*>(&e), e);
          a.out.append(bytes, sizeof bytes);
        }
      }
      return;
    } else {
      if constexpr (A::reading) v.resize(n);
      for (size_t i = 0; i < n && a.ok; ++i) {
        if constexpr (std::is_same_v<typename T::value_type, bool>) {
          bool b = v[i];
          io(a, b);
          v[i] = b;
        } else {
          io(a, v[i]);
        }
      }
    }
  } else if constexpr (IsMap<T>::value) {
    uint64_t n = v.size();
    if (!count(a, n)) return;
    if constexpr (A::reading) {
      v.clear();
      if constexpr (requires { v.reserve(n); }) v.reserve(n);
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
  } else if constexpr (IsSet<T>::value) {
    uint64_t n = v.size();
    if (!count(a, n)) return;
    if constexpr (A::reading) {
      v.clear();
      for (uint64_t i = 0; i < n && a.ok; ++i) {
        typename T::key_type k{};
        io(a, k);
        v.insert(std::move(k));
      }
    } else {
      for (auto k : v) io(a, k);
    }
  } else if constexpr (IsPair<T>::value) {
    io(a, v.first);
    io(a, v.second);
  } else {
    fields(a, v, [&](auto&... xs) { (io(a, xs), ...); });
  }
}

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
