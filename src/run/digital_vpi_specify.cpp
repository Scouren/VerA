// The digital VPI host (digital_vpi.h). Module paths, timing checks and inter-module paths (IEEE 1364-2005 26.6.15,
// 26.6.16; 27.8, 27.29).
#include "digital_vpi.h"

namespace vams::dig {

Sim::VpiHost::PathShape Sim::VpiHost::pathShape(uint32_t node) const {
  PathShape r;
  r.full = s.tokKind(s.ast.mainToken(NodeId(node))) == TK::StarGt;
  std::vector<uint32_t> terms;
  for (uint32_t c : s.ast.list(NodeId(node))) {
    switch (s.kind(c)) {
      case NodeKind::PathTerms: terms.push_back(c); break;
      case NodeKind::Modifier: {
        TK m = s.tokKind(s.ast.mainToken(NodeId(c)));
        if (m == TK::KwPosedge)
          r.edge = vpiPosedge;
        else if (m == TK::KwNegedge)
          r.edge = vpiNegedge;
        else
          (terms.size() < 2 ? r.polarity : r.dataPolarity) = m == TK::Minus ? vpiNegative : vpiPositive;
        break;
      }
      case NodeKind::Delay: break;
      default:
        if (terms.size() == 2) r.data = c;
        break;
    }
  }
  if (terms.size() == 2) {
    for (uint32_t t : s.ast.list(NodeId(terms[0]))) r.ins.push_back(t);
    for (uint32_t t : s.ast.list(NodeId(terms[1]))) r.outs.push_back(t);
  }
  return r;
}

bool Sim::VpiHost::firstOfPath(uint32_t p) const {
  return p == 0 || s.paths[p - 1].node != s.paths[p].node || s.paths[p - 1].scope != s.paths[p].scope;
}

std::vector<uint32_t> Sim::VpiHost::pathGroup(uint32_t p) const {
  while (!firstOfPath(p)) --p;
  std::vector<uint32_t> r{p};
  while (++p < s.paths.size() && !firstOfPath(p)) r.push_back(p);
  return r;
}

Sim::VpiHost::TchkShape Sim::VpiHost::tchkShape(const TimingCheckRt& t) const {
  TchkShape r;
  std::vector<uint32_t> args;
  for (uint32_t c : s.ast.list(NodeId(t.node))) args.push_back(s.unwrap(c));
  const CheckForm& form = *checkForm(t.name);
  r.limits = form.limits;
  if (!args.empty()) r.ref = args[0];
  if (form.hasData && args.size() > 1) r.data = args[1];
  if (form.kind == sim::TimingCheckKind::Setup) std::swap(r.ref, r.data);  // $setup(data, reference, ...)
  size_t at = (form.hasData ? 2u : 1u) + form.limits + (form.kind == sim::TimingCheckKind::Width ? 1u : 0u);
  if (at < args.size() && s.kind(args[at]) != NodeKind::EmptyArg) r.notifier = args[at];
  return r;
}

std::vector<uint32_t> Sim::VpiHost::tchkLimits(const TimingCheckRt& t) const {
  std::vector<uint32_t> args, r;
  for (uint32_t c : s.ast.list(NodeId(t.node))) args.push_back(s.unwrap(c));
  const CheckForm& form = *checkForm(t.name);
  const size_t events = form.hasData ? 2 : 1, n = form.limits;
  for (size_t i = events; i < args.size() && i < events + n; ++i)
    if (s.kind(args[i]) != NodeKind::EmptyArg) r.push_back(args[i]);
  return r;
}

// The signal of a timing check terminal (`posedge clk &&& en` -> clk) and its edge.
std::pair<uint32_t, int32_t> Sim::VpiHost::tchkSignal(uint32_t n) const {
  if (s.kind(n) != NodeKind::TimingEvent) return {n, vpiNoEdge};
  uint32_t sig = 0;
  int32_t edge = vpiNoEdge;
  for (uint32_t c : s.ast.list(NodeId(n))) {
    NodeKind k = s.kind(c);
    if (k == NodeKind::Modifier) {
      TK m = s.tokKind(s.ast.mainToken(NodeId(c)));
      edge = m == TK::KwPosedge ? vpiPosedge : m == TK::KwNegedge ? vpiNegedge : vpiAnyEdge;
    } else if (k != NodeKind::EdgeList && !sig) {
      sig = c;
    }
  }
  return {sig, edge};
}

uint64_t Sim::VpiHost::limitOf(const TimingCheckRt& t, int i) const {
  const sim::TimingCheckSpec& sp = t.check.spec();
  if (tchkType(t) == vpiWidth) return sp.limit;
  if (tchkType(t) == vpiNoChange)
    return static_cast<uint64_t>(std::max<int64_t>(i == 0 ? sp.startOffset : sp.endOffset, 0));
  return i == 0 ? sp.limit : sp.limit2;
}

Obj* Sim::VpiHost::handleMulti(int32_t type, Obj* a, Obj* b) {
  if (type != vpiInterModPath)
    return failObj("VPI-REL",
                   "vpi_handle_multi: no relationship " + std::to_string(type) + " here (only vpiInterModPath)");
  if (a->type != vpiPort || b->type != vpiPort)
    return failObj(
        "VPI-ARG",
        "vpi_handle_multi(vpiInterModPath): the handles are an output port and an input port (Verilog-AMS 12.22)");
  if (get(vpiDirection, a) != vpiOutput || get(vpiDirection, b) != vpiInput)
    return failObj(
        "VPI-ARG",
        "vpi_handle_multi(vpiInterModPath): the first port is an output, the second an input (Verilog-AMS 12.22)");
  if (get(vpiSize, a) != get(vpiSize, b))
    return failObj("VPI-ARG", "vpi_handle_multi(vpiInterModPath): the ports are of the same size (Verilog-AMS 12.22)");
  Obj* ha = handle(vpiHighConn, a);
  Obj* hb = handle(vpiHighConn, b);
  if (a->a == b->a || !ha || !hb || !isObject(ha) || !isObject(hb) ||
      s.rep(static_cast<uint32_t>(ha->a)) != s.rep(static_cast<uint32_t>(hb->a)))
    return failObj("VPI-PATH",
                   "vpi_handle_multi(vpiInterModPath): no net joins these ports of two instances, so there is no "
                   "inter-module path between them");
  for (uint32_t i = 0; i < interMods.size(); ++i)
    if (interMods[i].outScope == a->a && interMods[i].outPort == a->b && interMods[i].inScope == b->a &&
        interMods[i].inPort == b->b)
      return make(vpiInterModPath, i);
  interMods.push_back(InterMod{static_cast<uint32_t>(a->a), static_cast<uint32_t>(a->b), static_cast<uint32_t>(b->a),
                               static_cast<uint32_t>(b->b)});
  return make(vpiInterModPath, interMods.size() - 1);
}

// of `min:typ:max` the typical value, the one in use
Obj* Sim::VpiHost::delayExpr(uint32_t scope, uint32_t node) {
  uint32_t e = s.unwrap(node);
  if (s.kind(e) == NodeKind::MinTypMax) e = s.ast.extra[s.ast.rhs(NodeId(e))];
  return nodeExpr(scope, e);
}

bool Sim::VpiHost::specifyHandle(int32_t type, Obj* ref, Obj*& out) {
  if (ref->type == vpiIODecl && ref->c == kModIo) {  // 26.6.4: of a module: a = its scope, b = the declaration
    const Object& ob = s.objects[ref->b];
    if (type == vpiExpr) return out = objHandle(static_cast<uint32_t>(ref->b)), true;
    if (type == vpiModule || type == vpiScope) return out = scopeHandle(static_cast<uint32_t>(ref->a)), true;
    if (type == vpiLeftRange || type == vpiRightRange)
      return out = ob.hasRange
                       ? constHandle(LogicVec::fromInt(32, type == vpiLeftRange ? ob.range.left : ob.range.right), true)
                       : nullptr,
             true;
    return out = failObj("VPI-REL", "vpi_handle: an IO declaration has no relationship " + std::to_string(type)), true;
  }
  switch (ref->type) {
    case vpiIODecl: {
      const auto* r = routineOf(static_cast<uint32_t>(ref->a));
      if (type == vpiExpr) return out = objHandle(r->ports[ref->b]), true;
      if (type == vpiScope) return out = scopeHandle(static_cast<uint32_t>(ref->a)), true;
      if (type == vpiModule) return out = scopeHandle(moduleOf(static_cast<uint32_t>(ref->a))), true;
      if (type == vpiLeftRange || type == vpiRightRange) {
        const Object& ob = s.objects[r->ports[ref->b]];
        return out =
                   ob.hasRange
                       ? constHandle(LogicVec::fromInt(32, type == vpiLeftRange ? ob.range.left : ob.range.right), true)
                       : nullptr,
               true;
      }
      return false;
    }
    case vpiModPath: {
      const PathRt& p = s.paths[ref->a];
      if (type == vpiModule || type == vpiScope) return out = scopeHandle(moduleOf(p.scope)), true;
      if (type == vpiCondition) return out = p.condNode ? nodeExpr(p.scope, p.condNode) : nullptr, true;
      if (type == vpiModDataPathIn)
        return out = pathShape(p.node).data ? make(vpiPathTerm, ref->a, 0, 3) : nullptr, true;
      if (type == vpiDelay) {  // the delay as written: its first value (Table 14-3 orders the rest)
        std::span<const uint32_t> list = s.ast.list(NodeId(p.delayNode));
        if (list.size() > 1)
          return out = make(vpiOperation, p.delayNode, p.scope, kPathDelays), true;  // 26.3.4: a vpiListOp
        return out = list.empty() ? nullptr : delayExpr(p.scope, list[0]), true;
      }
      return false;
    }
    case vpiPathTerm: {
      const PathRt& p = s.paths[ref->a];
      if (type == vpiModPath) return out = make(vpiModPath, ref->a), true;
      if (type == vpiModule) return out = scopeHandle(moduleOf(p.scope)), true;
      if (type == vpiExpr) {
        PathShape sh = pathShape(p.node);
        const std::vector<uint32_t>& list = ref->c == 1 ? sh.ins : sh.outs;
        uint32_t n = ref->c == 3 ? sh.data : ref->b < list.size() ? list[ref->b] : 0;
        return out = n ? nodeExpr(p.scope, n) : nullptr, true;
      }
      return false;
    }
    case vpiTchk: {
      const TimingCheckRt& t = s.timingChecks[ref->a];
      TchkShape sh = tchkShape(t);
      if (type == vpiModule || type == vpiScope) return out = scopeHandle(moduleOf(t.scope)), true;
      if (type == vpiTchkRefTerm) return out = make(vpiTchkTerm, ref->a, 1), true;
      if (type == vpiTchkDataTerm) return out = sh.data ? make(vpiTchkTerm, ref->a, 2) : nullptr, true;
      if (type == vpiDelay) {  // the limits as written (26.3.4)
        std::vector<uint32_t> l = tchkLimits(t);
        if (l.size() > 1) return out = make(vpiOperation, ref->a, t.scope, kCheckLimits), true;
        return out = l.empty() ? nullptr : delayExpr(t.scope, l[0]), true;
      }
      if (type == vpiTchkNotifier) return out = sh.notifier ? nodeExpr(t.scope, sh.notifier) : nullptr, true;
      return false;
    }
    case vpiTchkTerm: {
      const TimingCheckRt& t = s.timingChecks[ref->a];
      if (type == vpiTchk) return out = make(vpiTchk, ref->a), true;
      if (type == vpiModule) return out = scopeHandle(moduleOf(t.scope)), true;
      if (type == vpiCondition) {  // what follows `&&&`
        TchkShape sh = tchkShape(t);
        const uint32_t ev = ref->b == 1 ? sh.ref : sh.data;
        uint32_t cond = 0;
        int seen = 0;
        if (s.kind(ev) == NodeKind::TimingEvent)
          for (uint32_t c : s.ast.list(NodeId(ev)))
            if (NodeKind k = s.kind(c); k != NodeKind::Modifier && k != NodeKind::EdgeList && ++seen == 2) cond = c;
        return out = cond ? nodeExpr(t.scope, cond) : nullptr, true;
      }
      if (type == vpiExpr) {
        TchkShape sh = tchkShape(t);
        uint32_t sig = tchkSignal(ref->b == 1 ? sh.ref : sh.data).first;
        return out = sig ? nodeExpr(t.scope, sig) : nullptr, true;
      }
      return false;
    }
    default: return false;
  }
}

bool Sim::VpiHost::specifyIterate(int32_t type, Obj* ref, std::vector<Obj*>& out) {
  if (type == vpiIODecl && ref->type == vpiModule) {
    for (uint32_t i : inScope(objectsIn_, s.objects, static_cast<uint32_t>(ref->a)))
      if (s.objects[i].portDecl && s.objects[i].dir != PortDir::None) out.push_back(make(vpiIODecl, ref->a, i, kModIo));
    return true;
  }
  if (type == vpiIODecl && (ref->type == vpiTask || ref->type == vpiFunction)) {
    if (const auto* r = routineOf(static_cast<uint32_t>(ref->a)))
      for (uint32_t i = 0; i < r->ports.size(); ++i) out.push_back(make(vpiIODecl, ref->a, i));
    return true;
  }
  if (ref->type == vpiTchk && type == vpiExpr) {  // 26.6.17 b: the arguments, the events as timing check terms
    const TimingCheckRt& t = s.timingChecks[ref->a];
    TchkShape sh = tchkShape(t);
    for (uint32_t c : s.ast.list(NodeId(t.node))) {
      uint32_t a = s.unwrap(c);
      if (s.kind(a) == NodeKind::EmptyArg) continue;
      if (a == sh.ref)
        out.push_back(make(vpiTchkTerm, ref->a, 1));
      else if (a == sh.data)
        out.push_back(make(vpiTchkTerm, ref->a, 2));
      else if (Obj* e = nodeExpr(t.scope, a))
        out.push_back(e);
    }
    return true;
  }
  if (ref->type != vpiModPath || (type != vpiModPathIn && type != vpiModPathOut && type != vpiModDataPathIn))
    return false;
  PathShape sh = pathShape(s.paths[ref->a].node);
  if (type == vpiModDataPathIn) {
    if (sh.data) out.push_back(make(vpiPathTerm, ref->a, 0, 3));
    return true;
  }
  const std::vector<uint32_t>& list = type == vpiModPathIn ? sh.ins : sh.outs;
  for (uint32_t i = 0; i < list.size(); ++i) out.push_back(make(vpiPathTerm, ref->a, i, type == vpiModPathIn ? 1 : 2));
  return true;
}

bool Sim::VpiHost::specifyGet(int32_t prop, Obj* o, int32_t& out) {
  switch (o->type) {
    case vpiIODecl: {
      const auto* r = o->c == kModIo ? nullptr : routineOf(static_cast<uint32_t>(o->a));
      const Object& ob = s.objects[r ? r->ports[o->b] : o->b];
      PortDir d = r ? r->portDirs[o->b] : ob.dir;
      switch (prop) {
        case vpiDirection:
          return out = d == PortDir::Output ? vpiOutput : d == PortDir::Inout ? vpiInout : vpiInput, true;
        case vpiSize: return out = static_cast<int32_t>(ob.width), true;
        case vpiSigned:
          return out =
                     ob.isSigned || ob.kind == ObjKind::Real || (ob.kind == ObjKind::Var && ob.var == VarType::Integer),
                 true;
        case vpiScalar: return out = ob.width == 1, true;
        case vpiVector: return out = ob.width > 1, true;
        default: return false;
      }
    }
    case vpiModPath: {
      PathShape sh = pathShape(s.paths[o->a].node);
      if (prop == vpiPathType) return out = sh.full ? vpiPathFull : vpiPathParallel, true;
      if (prop == vpiPolarity) return out = sh.polarity, true;
      if (prop == vpiDataPolarity) return out = sh.dataPolarity, true;
      if (prop == vpiModPathHasIfNone) return out = s.paths[o->a].ifnone, true;
      return false;
    }
    case vpiPathTerm: {
      PathShape sh = pathShape(s.paths[o->a].node);
      if (prop == vpiDirection) return out = o->c == 2 ? vpiOutput : vpiInput, true;
      if (prop == vpiEdge) return out = o->c == 1 ? sh.edge : vpiNoEdge, true;
      return false;
    }
    case vpiTchkTerm: {
      const TimingCheckRt& t = s.timingChecks[o->a];
      TchkShape sh = tchkShape(t);
      if (prop == vpiEdge) return out = tchkSignal(o->b == 1 ? sh.ref : sh.data).second, true;
      return false;
    }
    default: return false;
  }
}

// 27.8, 27.29: the delays of a module path, in the order of Table 14-3.
void Sim::VpiHost::pathDelays(Obj* o, p_vpi_delay d, bool put) {
  const char* routine = put ? "vpi_put_delays" : "vpi_get_delays";
  const int k = d->no_of_delays, per = (d->mtm_flag ? 3 : 1) * (d->pulsere_flag ? 3 : 1);
  if (k != 1 && k != 2 && k != 3 && k != 6 && k != 12) {
    fail("VPI-DELAY", std::string(routine) + ": a module path has 1, 2, 3, 6 or 12 delays (Verilog-AMS 12.11, 12.29)");
    return;
  }
  PathRt& p = s.paths[o->a];
  if (!put) {
    uint64_t low[12], typical[12], high[12];  // as written, in the order of Table 14-3
    {
      std::vector<uint64_t> a, b, c;
      for (uint32_t n : s.ast.list(NodeId(p.delayNode))) {
        const uint64_t t = constTicks(p.scope, s.unwrap(n), 0);
        const Mtm m = written(p.scope, n, t);
        a.push_back(m.min), b.push_back(t), c.push_back(m.max);
      }
      if (a.empty()) a = b = c = {0};
      s.spreadDelays(a, low), s.spreadDelays(b, typical), s.spreadDelays(c, high);
    }
    for (int i = 0; i < k; ++i)
      for (int j = 0; j < per; ++j) {
        int which = d->pulsere_flag ? j / (d->mtm_flag ? 3 : 1) : 0;  // 0 delay, 1 reject, 2 error
        uint64_t ticks = p.delay[i];
        const Mtm m = mtmOf(o, i, Mtm::of({low[i], typical[i], high[i]}, ticks));
        if (d->mtm_flag) ticks = j % 3 == 0 ? m.min : j % 3 == 1 ? m.typ : m.max;
        if (which && !p.limits.empty()) ticks = p.limits[static_cast<size_t>((which - 1) * 12 + i)];
        s_vpi_time& t = d->da[i * per + j];
        t.type = d->time_type;
        fillTime(t, ticks, p.scope);
      }
    return;
  }
  // The values are per delay the delay, then its reject and its error limit (`group`), each min, typical, max
  // (`which`).
  const int stride = d->mtm_flag ? 3 : 1, typical = d->mtm_flag ? 1 : 0;
  auto values = [&](int group, int which, const uint64_t* old, uint64_t(&out)[12]) {
    std::vector<uint64_t> given;
    for (int i = 0; i < k; ++i)
      given.push_back(putTicks(d, static_cast<size_t>(i * per + group * stride + which), p.scope, old[i]));
    s.spreadDelays(given, out);
  };
  uint64_t delay[12];
  values(0, typical, p.delay, delay);
  if (d->mtm_flag) {
    uint64_t low[12], high[12];
    values(0, 0, p.delay, low);
    values(0, 2, p.delay, high);
    for (int i = 0; i < 12; ++i) putMtm_[{o->type, o->a, i}] = {low[i], delay[i], high[i]};
  } else {
    for (int i = 0; i < 12; ++i) putMtm_.erase({o->type, o->a, i});
  }
  std::vector<uint64_t> limits(24);
  if (d->pulsere_flag) {
    uint64_t reject[12], error[12];
    values(1, typical, p.limits.empty() ? p.delay : p.limits.data(), reject);
    values(2, typical, p.limits.empty() ? p.delay : p.limits.data() + 12, error);
    std::ranges::copy(reject, limits.begin());
    std::ranges::copy(error, limits.begin() + 12);
  }
  for (uint32_t q : pathGroup(static_cast<uint32_t>(o->a))) {
    PathRt& path = s.paths[q];
    if (d->pulsere_flag) {
      path.limits = limits;
    } else if (path.limits.empty()) {  // 27.30: the pulse limits stay what they were: the old delays
      path.limits.assign(path.delay, path.delay + 12);
      path.limits.insert(path.limits.end(), path.delay, path.delay + 12);
    }
    std::ranges::copy(delay, path.delay);
  }
}

// ... of an inter-module path (Verilog-AMS 12.11, 12.29).
void Sim::VpiHost::interModuleDelays(Obj* o, p_vpi_delay d, bool put) {
  const char* routine = put ? "vpi_put_delays" : "vpi_get_delays";
  const int k = d->no_of_delays, per = (d->mtm_flag ? 3 : 1) * (d->pulsere_flag ? 3 : 1);
  if (k != 2 && k != 3) {
    fail("VPI-DELAY", std::string(routine) + ": an inter-module path has 2 or 3 delays (Verilog-AMS 12.11, 12.29)");
    return;
  }
  InterMod& im = interMods[o->a];
  uint32_t scope = im.inScope;
  if (!put) {
    for (int i = 0; i < k; ++i) setDelay(d, i, mtmOf(o, i, Mtm::all(im.delay[i])), scope);
    return;
  }
  int typ = d->mtm_flag ? 1 : 0;
  for (int i = 0; i < k; ++i) {
    const uint64_t old = im.delay[i];
    im.delay[i] = putTicks(d, static_cast<size_t>(i * per + typ), scope, old);
    notePut(o, i, d, scope, im.delay[i], old);
  }
  if (k == 2) im.delay[2] = std::min(im.delay[0], im.delay[1]);
  // From now on what leaves the output port takes this time into the input port (as an SDF INTERCONNECT, IEEE 1364-2005
  // 16.2.4).
  uint32_t from = s.modulePorts[im.outScope][im.outPort].obj, to = s.modulePorts[im.inScope][im.inPort].obj;
  if (from != kNone32 && to != kNone32)
    for (ContAssign& a : s.assigns)
      if (a.isPort && a.pathOut == kNone32 && s.lvals[a.lval].obj != kNone32 && s.rep(s.lvals[a.lval].obj) == s.rep(to))
        s.spreadDelays({im.delay[0], im.delay[1], im.delay[2]}, s.loadDelay(a, from, 0, 0).ticks);
}

// ... of a module's input port (26.6.5: mipd).
void Sim::VpiHost::portDelays(Obj* o, p_vpi_delay d, bool put) {
  const char* routine = put ? "vpi_put_delays" : "vpi_get_delays";
  const int k = d->no_of_delays, per = (d->mtm_flag ? 3 : 1) * (d->pulsere_flag ? 3 : 1);
  const uint32_t sc = static_cast<uint32_t>(o->a), port = static_cast<uint32_t>(o->b);
  const uint32_t obj = s.modulePorts[sc][port].obj;
  if (k < 1 || k > 3) {
    fail("VPI-DELAY", std::string(routine) + ": a port has 1, 2 or 3 delays");
    return;
  }
  if (obj == kNone32 || portDirection(sc, port) == vpiOutput) {
    fail("VPI-DELAY", std::string(routine) + ": only an input or inout port has a delay (IEEE 1364-2005 26.6.5)");
    return;
  }
  const uint32_t lo = o->type == vpiPortBit ? static_cast<uint32_t>(o->c - 1) : 0,
                 width = o->type == vpiPortBit ? 1 : 0;
  ContAssign* into = nullptr;
  for (ContAssign& a : s.assigns)
    if (a.isPort && a.pathOut == kNone32 && s.lvals[a.lval].obj != kNone32 &&
        s.rep(s.lvals[a.lval].obj) == s.rep(obj) && s.moduleOfScope(s.objects[s.lvals[a.lval].obj].scope) == sc)
      into = &a;
  if (!into) {
    fail("VPI-DELAY", std::string(routine) + ": nothing is connected to the port, so it has no delay");
    return;
  }
  const LoadDelay* have = nullptr;
  for (const LoadDelay& l : into->loads)
    if (l.src == kNone32 && l.lo == lo && l.width == width) have = &l;
  if (!put) {
    for (int i = 0; i < k; ++i) setDelay(d, i, have ? have->ticks[i] : 0, sc);
    return;
  }
  const int typ = d->mtm_flag ? 1 : 0;
  std::vector<uint64_t> v;
  for (int i = 0; i < k; ++i)
    v.push_back(putTicks(d, static_cast<size_t>(i * per + typ), sc, have ? have->ticks[i] : 0));
  s.spreadDelays(v, s.loadDelay(*into, kNone32, lo, width).ticks);
}

// ... the limits of a timing check.
void Sim::VpiHost::checkLimits(Obj* o, p_vpi_delay d, bool put) {
  const char* routine = put ? "vpi_put_delays" : "vpi_get_delays";
  const int k = d->no_of_delays, per = (d->mtm_flag ? 3 : 1) * (d->pulsere_flag ? 3 : 1);
  TimingCheckRt& t = s.timingChecks[o->a];
  TchkShape sh = tchkShape(t);
  if (k != sh.limits) {
    fail("VPI-DELAY", std::string(routine) + ": this timing check has " + std::to_string(sh.limits) + " limit" +
                          (sh.limits == 1 ? "" : "s") + " (Verilog-AMS 12.11, 12.29)");
    return;
  }
  if (!put) {
    const std::vector<uint32_t> nodes = tchkLimits(t);
    for (int i = 0; i < k; ++i)
      setDelay(d, i,
               mtmOf(o, i,
                     written(t.scope, static_cast<size_t>(i) < nodes.size() ? nodes[static_cast<size_t>(i)] : 0,
                             limitOf(t, i))),
               t.scope);
    return;
  }
  sim::TimingCheckSpec sp = t.check.spec();
  int typ = d->mtm_flag ? 1 : 0;
  for (int i = 0; i < k; ++i) {
    uint64_t ticks = putTicks(d, static_cast<size_t>(i * per + typ), t.scope, limitOf(t, i));
    notePut(o, i, d, t.scope, ticks, limitOf(t, i));
    if (tchkType(t) == vpiWidth)
      sp.limit = ticks;
    else if (tchkType(t) == vpiNoChange)
      (i == 0 ? sp.startOffset : sp.endOffset) = static_cast<int64_t>(ticks);
    else
      (i == 0 ? sp.limit : sp.limit2) = ticks;
  }
  t.check.setSpec(sp);
}

// vpi_get_delays and vpi_put_delays of what a specify block or the wires between modules delay. False: `o` is something
// else.
bool Sim::VpiHost::specifyDelays(Obj* o, p_vpi_delay d, bool put) {
  switch (o->type) {
    case vpiModPath: pathDelays(o, d, put); return true;
    case vpiInterModPath: interModuleDelays(o, d, put); return true;
    case vpiPort:
    case vpiPortBit: portDelays(o, d, put); return true;
    case vpiTchk: checkLimits(o, d, put); return true;
    default: return false;
  }
}

// Path and timing-check terminals of a net or variable (26.6.6, 26.6.7).
void Sim::VpiHost::specifyTerms(int32_t type, uint32_t id, std::vector<Obj*>& out) {
  auto mine = [&](uint32_t scope, uint32_t n) {
    Obj* e = n ? nodeExpr(scope, n) : nullptr;
    if (e && isExprHandle(e)) return reads(static_cast<uint32_t>(e->a), {.obj = id, .local = true});
    return e && isObject(e) && e->a == id;
  };
  const uint32_t sc = s.objects[id].scope;  // the terminals of a specify block are its module's ports and signals
  if (type == vpiPathTerm) {
    for (uint32_t p : inScope(pathsIn_, s.paths, sc)) {
      if (!firstOfPath(p)) continue;
      PathShape sh = pathShape(s.paths[p].node);
      for (uint32_t i = 0; i < sh.ins.size(); ++i)
        if (mine(s.paths[p].scope, sh.ins[i])) out.push_back(make(vpiPathTerm, p, i, 1));
      for (uint32_t i = 0; i < sh.outs.size(); ++i)
        if (mine(s.paths[p].scope, sh.outs[i])) out.push_back(make(vpiPathTerm, p, i, 2));
      if (mine(s.paths[p].scope, sh.data)) out.push_back(make(vpiPathTerm, p, 0, 3));
    }
    return;
  }
  for (uint32_t t : inScope(checksIn_, s.timingChecks, sc)) {
    TchkShape sh = tchkShape(s.timingChecks[t]);
    if (mine(s.timingChecks[t].scope, tchkSignal(sh.ref).first)) out.push_back(make(vpiTchkTerm, t, 1));
    if (sh.data && mine(s.timingChecks[t].scope, tchkSignal(sh.data).first)) out.push_back(make(vpiTchkTerm, t, 2));
  }
}

int32_t Sim::VpiHost::tchkType(const TimingCheckRt& t) const {
  using K = sim::TimingCheckKind;
  switch (t.check.spec().kind) {
    case K::Setup: return vpiSetup;
    case K::Hold: return vpiHold;
    case K::Setuphold: return vpiSetupHold;
    case K::Recovery: return vpiRecovery;
    case K::Removal: return vpiRemoval;
    case K::Recrem: return vpiRecrem;
    case K::Skew: return vpiSkew;
    case K::Timeskew: return vpiTimeskew;
    case K::Fullskew: return vpiFullskew;
    case K::Period: return vpiPeriod;
    case K::Width: return vpiWidth;
    case K::Nochange: return vpiNoChange;
  }
  return vpiSetup;
}

}  // namespace vams::dig
