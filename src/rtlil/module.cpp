// Items of a module: assignments, gates, instances, processes; what drives a net; how a
// clocked process becomes registers with clock, enable and asynchronous controls (gen.h).
#include <algorithm>

#include "gen.h"

namespace vams::rtlil {

using elab::Item;

// ---- diagnostics ------------------------------------------------------------------------------
void ModuleGen::refuse(uint32_t node, const std::string& what, const std::string& why) {
  failed = true;
  if (restart || !reported.insert((uint64_t(node) << 32) | (std::hash<std::string>{}(what) & 0xFFFF'FFFFu)).second)
    return;
  sim.err(DiagId::SynthRefused, node).arg(what).arg(why.empty() ? std::string() : ": " + why);
}
void ModuleGen::ignored(uint32_t node, const std::string& what) {
  if (!ignoredKinds.insert(what).second) return;
  sim.err(DiagId::SynthIgnored, node).arg(what).arg(sim.symText(sim.scopes[M].moduleName));
}
void ModuleGen::mismatch(uint32_t node, const std::string& what) {
  if (restart || !reported.insert((uint64_t(node) << 32) | (std::hash<std::string>{}(what) & 0xFFFF'FFFFu)).second)
    return;
  sim.err(DiagId::SynthMismatch, node).arg(what);
}

// ---- declarations -----------------------------------------------------------------------------
ModuleGen::Obj& ModuleGen::ob(uint32_t obj) {
  auto [it, fresh] = objIndex.emplace(obj, static_cast<uint32_t>(objs.size()));
  if (fresh) {
    objs.emplace_back();
    const Decl& o = decl(obj);
    objs.back().memory = o.kind == ObjKind::Var && !o.dims.empty() && !isLocal(obj) && !forceRegs.count(obj) &&
                         !D.hasAttribute(o.node, "mem2reg");
  }
  return objs[it->second];
}

Sig ModuleGen::home(uint32_t obj) {
  Obj& x = ob(obj);
  const Decl& o = decl(obj);
  if (x.home == kNone32) {
    x.home = static_cast<uint32_t>(net.wires.size());
    for (uint32_t e = 0; e < o.count; ++e) {
      const uint32_t w = net.addWire(o.width);
      net.wires[w].obj = obj, net.wires[w].elem = e;
      net.wires[w].stale = isLocal(obj);
    }
  }
  if (o.count == 1) return net.whole(x.home);
  std::vector<Chunk> cs(o.count);
  for (uint32_t e = 0; e < o.count; ++e) cs[e] = Chunk{x.home + e, 0, o.width};
  return net.make(cs);
}

std::string ModuleGen::nameOf(uint32_t obj) const {
  const Decl& o = decl(obj);
  std::string s;
  const std::string &path = sim.scopes[o.scope].path, &own = sim.scopes[M].path;
  if (o.scope != M && path.size() > own.size() + 1) s = path.substr(own.size() + 1) + ".";
  return s + std::string(sim.symText(o.name));
}

// An array that turned out not to be a memory: the module is built again with registers.
void ModuleGen::toRegisters(uint32_t obj, uint32_t node, const char* why) {
  if (totalWidth(obj) > (1u << 18)) {
    refuse(node, "the memory `" + nameOf(obj) + "`, which " + why + ",",
           "it would need " + std::to_string(totalWidth(obj)) + " registers");
    live = false;
    return;
  }
  forceRegs.insert(obj);
  restart = true;
}

// ---- drivers ----------------------------------------------------------------------------------
void ModuleGen::drive(Driver d) {
  Obj& x = ob(d.obj);
  x.drivers.push_back(static_cast<uint32_t>(drivers_.size()));
  drivers_.push_back(std::move(d));
}

Sig ModuleGen::targetSig(uint32_t lval, uint32_t node) {
  const dig::LVal l = sim.lvals[lval];
  if (l.op == dig::LOp::Concat) {
    std::vector<Sig> parts(sim.extra[l.a]);
    for (size_t i = 0; i < parts.size(); ++i)
      parts[parts.size() - 1 - i] = targetSig(sim.extra[l.a + 1 + static_cast<uint32_t>(i)], node);
    return net.concat(parts);
  }
  if (l.obj == kNone32 || !usable(l.obj, node)) return net.whole(net.addWire(std::max(1u, l.width)));
  const Decl& o = decl(l.obj);
  Sig s = home(l.obj);
  int64_t at = 0;
  auto constant = [&](Offset i, int64_t& v) {
    return net.toInt(i.sig, i.sgn, v);
  };
  if (!o.dims.empty()) {
    int64_t e = 0;
    Sig valid = net.bit(true);
    if (!constant(elementOffset(l.obj, l.index, &valid), e) || !net.isFilled(valid, '1'))
      return net.whole(net.addWire(l.width));
    s = net.slice(s, static_cast<uint32_t>(e) * o.width, o.width);
  }
  if (l.op == dig::LOp::Whole || l.op == dig::LOp::Elem) return s;
  if (l.op == dig::LOp::Part)
    at = static_cast<int32_t>(l.a);
  else if (!constant(l.op == dig::LOp::Bit ? bitOffset(l.a, o.range) : partOffset(l.a, o.range, l.width, l.b != 0), at))
    return net.whole(net.addWire(l.width));
  if (at >= 0 && at + l.width <= o.width) return net.slice(s, static_cast<uint32_t>(at), l.width);
  std::vector<Sig> bits;  // outside the vector: a wire nobody reads
  for (uint32_t i = 0; i < l.width; ++i)
    bits.push_back(at + i >= 0 && at + i < o.width ? net.slice(s, static_cast<uint32_t>(at + i), 1)
                                                   : net.whole(net.addWire(1)));
  return net.concat(bits);
}

void ModuleGen::driveTarget(uint32_t lval, Sig val, uint32_t node, uint8_t s0, uint8_t s1) {
  const Sig to = targetSig(lval, node);
  uint32_t pos = 0;
  const std::vector<Chunk> cs(net.of(to).begin(), net.of(to).end());
  for (const Chunk& c : cs) {
    const Wire& w = net.wires[c.wire];
    if (w.obj != kNone32) {
      Driver d;
      d.obj = w.obj, d.lo = w.elem * decl(w.obj).width + c.lo, d.val = net.slice(val, pos, c.width), d.node = node,
      d.s0 = s0, d.s1 = s1;
      drive(std::move(d));
    }
    pos += c.width;
  }
}

// ---- nets: one driver, or the value that several make (4.6, 7.10 to 7.13) ---------------------
void ModuleGen::resolve(uint32_t obj) {
  const Decl& o = decl(obj);
  Obj& x = ob(obj);
  const uint32_t total = totalWidth(obj);
  if (o.kind == ObjKind::Net && o.dir == PortDir::Input && directPort.count(obj))
    for (uint32_t d : x.drivers)
      return refuse(drivers_[d].node, "a module that drives its own input `" + nameOf(obj) + "`");
  if (o.net == NetType::Supply0 || o.net == NetType::Supply1) {
    if (o.dir == PortDir::Input) return;
    connects.push_back({home(obj), net.filled(total, o.net == NetType::Supply0 ? '0' : '1'), obj});
    return;
  }
  const bool pulls = o.net == NetType::Tri0 || o.net == NetType::Tri1;
  if (x.drivers.empty() && !pulls) return;
  std::vector<uint32_t> cuts{0, total};
  for (uint32_t d : x.drivers) {
    const uint32_t w = drivers_[d].val.width;
    cuts.push_back(drivers_[d].lo), cuts.push_back(drivers_[d].lo + w);
  }
  std::sort(cuts.begin(), cuts.end());
  cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
  const std::vector<uint32_t> all = x.drivers;
  // Runs of bits with the same drivers; a driver alone on neighbouring runs stays whole.
  size_t from = 0;
  auto on = [&](uint32_t lo) {
    std::vector<uint32_t> ds;
    for (uint32_t d : all)
      if (drivers_[d].lo <= lo && lo < drivers_[d].lo + drivers_[d].val.width) ds.push_back(d);
    return ds;
  };
  if (all.size() > 64) {  // many: sorted, and almost always one per bit
    std::vector<uint32_t> order = all;
    std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return drivers_[a].lo < drivers_[b].lo; });
    bool apart = !pulls;
    for (size_t i = 1; i < order.size(); ++i)
      apart = apart && drivers_[order[i - 1]].lo + drivers_[order[i - 1]].val.width <= drivers_[order[i]].lo;
    if (apart) {
      for (uint32_t d : order) netRun(obj, drivers_[d].lo, drivers_[d].val.width, {d});
      return;
    }
  }
  std::vector<uint32_t> before = on(0);
  for (size_t i = 1; i < cuts.size(); ++i) {
    std::vector<uint32_t> ds = cuts[i] < total ? on(cuts[i]) : std::vector<uint32_t>{};
    if (cuts[i] < total && ds == before) continue;
    netRun(obj, cuts[from], cuts[i] - cuts[from], before);
    from = i;
    before = std::move(ds);
  }
}

void ModuleGen::netRun(uint32_t obj, uint32_t lo, uint32_t width, const std::vector<uint32_t>& ds) {
  const Decl& o = decl(obj);
  const NetType type = o.kind == ObjKind::Net ? o.net : NetType::None;
  const Sig to = net.slice(home(obj), lo, width);
  const bool pulls = type == NetType::Tri0 || type == NetType::Tri1;
  if (ds.empty()) {
    if (pulls && o.dir == PortDir::Inout)
      return refuse(o.node, "the pulled inout port `" + nameOf(obj) + "`",
                    "the net outside may have drivers of its own");
    if (pulls && o.dir != PortDir::Input)
      connects.push_back({to, net.filled(width, type == NetType::Tri0 ? '0' : '1'), obj});
    return;
  }
  // Registers, latches and instance outputs are on the wire already.
  uint32_t values = 0, wired = 0, wiredZ = 0;
  for (uint32_t d : ds) {
    if (drivers_[d].kind == Driver::Value)
      ++values;
    else
      ++wired, wiredZ += drivers_[d].mayZ;
  }
  if (ds.size() == 1 && wired && !(pulls && wiredZ)) return;
  auto many = [&](const char* why) {
    if (reported.insert((uint64_t(obj) << 32) | 0xD1u).second) {
      failed = true;
      auto b = sim.err(DiagId::SynthRefused, drivers_[ds.back()].node);
      if (ds.size() == 1) {
        b.arg("`" + nameOf(obj) + "`, a pulled net that an instance may let go,").arg("");
      } else {
        b.arg("`" + nameOf(obj) + "`, which has " + std::to_string(ds.size()) + " drivers,").arg(std::string(why));
        b.secondary(sim.span(drivers_[ds[0]].node), "driven here, too");
      }
    }
  };
  if (o.kind != ObjKind::Net && ds.size() > 1) return many(": a variable is assigned by one process");
  // Each value cut where it may be z: (value, enable), with the strengths of its two levels.
  struct Source {
    Sig val, en;
    uint8_t strength;
  };
  std::vector<Source> sources;
  for (uint32_t d : ds) {
    const Driver& v = drivers_[d];
    if (v.kind != Driver::Value) continue;
    const Sig val = net.slice(v.val, lo - v.lo, width);
    net.node = v.node;
    std::vector<Sig> data, en;
    if (net.mayZ(val)) {
      for (const Net::Part& p : net.parts(val, Net::Hole{Net::Hole::Z, 0, 0, 0}))
        data.push_back(p.d), en.push_back(net.repeat(p.en, p.width));
    } else {
      data.push_back(val), en.push_back(net.filled(width, '1'));
    }
    Source s{net.concat(data), net.concat(en), std::max(v.s0, v.s1)};
    if (v.s0 != v.s1) {
      if (v.s0 != 0 && v.s1 != 0) return refuse(v.node, "a driver with two strengths");
      s.en = net.bitwise(Op::And, s.en, v.s1 == 0 ? net.bitNot(s.val) : s.val);  // one level is no drive at all
    }
    sources.push_back(s);
  }
  // Bits that are always driven apart from those that may be let go.
  uint32_t same = width;
  for (const Source& x : sources) {
    const bool on = net.bitAt(x.en, 0) == '1';
    for (uint32_t b = 1; b < same; ++b)
      if ((net.bitAt(x.en, b) == '1') != on) same = b;
  }
  if (same < width) {
    netRun(obj, lo, same, ds);
    netRun(obj, lo + same, width - same, ds);
    return;
  }
  net.node = drivers_[ds[0]].node;
  if (type == NetType::Wand || type == NetType::Triand || type == NetType::Wor || type == NetType::Trior) {
    if (wired || (directPort.count(obj) && o.dir == PortDir::Inout))
      return many(
          ": a wired net takes drivers of its own module only");  // instance outputs come through a wire of their own
    const bool isAnd = type == NetType::Wand || type == NetType::Triand;
    Sig r = net.filled(width, isAnd ? '1' : '0');
    for (const Source& s : sources)
      r = net.bitwise(isAnd ? Op::And : Op::Or, r,
                      isAnd ? net.bitwise(Op::Or, s.val, net.bitNot(s.en)) : net.bitwise(Op::And, s.val, s.en));
    connects.push_back({to, r, obj});
    return;
  }
  if (pulls) sources.push_back({net.filled(width, type == NetType::Tri0 ? '0' : '1'), net.filled(width, '1'), 5});
  if (wired && (wired > 1 ? wiredZ < wired : false)) return many("");
  bool level = true, free = true;  // one strength; every driver may let go
  for (const Source& s : sources) {
    level = level && s.strength == sources[0].strength;
    for (const Chunk& c : net.of(s.en))  // no bit of it is always driven
      for (uint32_t i = 0; c.wire == kConstWire && i < c.width; ++i) free = free && net.bits[c.lo + i] != '1';
  }
  if (sources.size() == 1 && !wired && net.isFilled(sources[0].en, '1')) {
    connects.push_back({to, sources[0].val, obj});
    return;
  }
  if (type == NetType::Trireg) return refuse(o.node, "the trireg net `" + nameOf(obj) + "`", "it keeps a charge");
  const bool shared =
      wired || (directPort.count(obj) && o.dir == PortDir::Inout);  // others outside this list may drive it
  // The strongest that is on decides; two of one strength with different values make x,
  // which is any value. One multiplexer per run of bits on which every enable is one signal.
  std::stable_sort(sources.begin(), sources.end(),
                   [](const Source& a, const Source& b) { return a.strength > b.strength; });
  auto runs = [&](size_t count, auto&& each) {
    for (uint32_t i = 0; i < width;) {
      uint32_t w = width - i;
      for (size_t s = 0; s < count; ++s) {
        uint32_t k = 1;
        const Sig e = net.slice(sources[s].en, i, 1);
        while (k < w && net.same(e, net.slice(sources[s].en, i + k, 1))) ++k;
        w = std::min(w, k);
      }
      each(i, w);
      i += w;
    }
  };
  if (free) {  // nothing is always on: one tristate buffer for the drivers of this module
    if (shared && !level) return many(": drivers of several strengths on a net that is shared with other modules");
    if (wired > wiredZ) return many("");
    runs(sources.size(), [&](uint32_t i, uint32_t w) {
      Cell c;
      c.op = Op::Tribuf;
      c.y = net.slice(to, i, w);
      c.in[0] = net.filled(w, 'x'), c.in[1] = net.bit(false);
      for (size_t s = sources.size(); s-- > 0;) {
        const Sig e = net.slice(sources[s].en, i, 1), v = net.slice(sources[s].val, i, w);
        c.in[0] = net.mux(e, c.in[0], v);
        c.in[1] = net.orBit(e, c.in[1]);
      }
      if (!net.isFilled(c.in[1], '0')) net.addCell(c);
    });
    return;
  }
  if (shared) return many(pulls || !level ? ": a pull on a net that is shared with other modules" : "");
  size_t last = 0;
  while (!net.isFilled(sources[last].en, '1')) {
    if (++last == sources.size()) return many("");  // on for some of the bits only
  }
  if (last + 1 < sources.size() && sources[last + 1].strength == sources[last].strength) return many("");
  std::vector<Sig> bits;
  runs(last, [&](uint32_t i, uint32_t w) {
    Sig v = net.slice(sources[last].val, i, w);
    for (size_t s = last; s-- > 0;) v = net.mux(net.slice(sources[s].en, i, 1), v, net.slice(sources[s].val, i, w));
    bits.push_back(v);
  });
  connects.push_back({to, net.concat(bits), obj});
}

// ---- items ------------------------------------------------------------------------------------
// A function or task that reads a signal which is not among its arguments: `@*` and a
// continuous assignment do not wait for it.
void ModuleGen::hidden(uint32_t node) {
  std::vector<uint32_t> names;
  for (uint32_t o : hiddenReads)
    if (!outsideReads.count(o)) names.push_back(o);
  std::sort(names.begin(), names.end());
  std::string text;
  for (uint32_t o : names) text += (text.empty() ? "`" : ", `") + nameOf(o) + "`";
  if (!text.empty())
    mismatch(node,
             "a function or task called here reads " + text +
                 " beside its arguments: a simulation does not run this again when it changes, the netlist follows it");
}

void ModuleGen::item(const Item& it) {
  net.node = it.node;
  mode = Mode::Expression;
  switch (it.kind) {
    case Item::Process: process(it.scope, it.node); break;
    case Item::Assign: {
      if (sim.kind(it.node) != NodeKind::AssignGroup) {
        continuousAssign(it.scope, it.node, 0);
        break;
      }
      uint32_t strength = 0;
      for (uint32_t c : sim.ast.list(NodeId(it.node))) {
        if (sim.kind(c) == NodeKind::Strength)
          strength = c;
        else if (sim.kind(c) == NodeKind::Delay)
          ignored(c, "the delay of a continuous assignment");
        else if (sim.kind(c) == NodeKind::ContinuousAssign)
          continuousAssign(it.scope, c, strength);
      }
      break;
    }
    case Item::NetInit: {  // wire w = expr;
      const Decl& o = decl(it.aux);
      if (o.kind == ObjKind::Real) return refuse(it.node, "a net of type real");
      if (o.delayNode) ignored(o.delayNode, "the delay of a continuous assignment");
      Driver d;
      d.obj = it.aux;
      d.node = it.node;
      if (it.aux2) sim.strengthOf(it.aux2, d.s0, d.s1);
      const uint32_t w = o.width;
      outsideReads.clear(), hiddenReads.clear();
      d.val = net.slice(ev(sim.bindAssignRhs(it.scope, sim.ast.list(NodeId(it.node)).back(), w, false)), 0, w);
      hidden(it.node);
      drive(std::move(d));
      break;
    }
    case Item::VarInit: initialValue(it.scope, it.node, it.aux); break;
    case Item::Gate: gate(it.scope, it.node); break;
    case Item::UdpInstance: {
      const uint32_t body = it.aux2 ? it.aux2 : sim.ast.rhs(NodeId(it.node));
      if (sim.kind(body) == NodeKind::InstanceBodies)
        for (uint32_t b : sim.ast.list(NodeId(body))) udpInstance(it.scope, it.node, b, it.aux);
      else
        udpInstance(it.scope, it.node, body, it.aux);
      break;
    }
    case Item::ModuleInstance: moduleInstance(it.scope, it.aux, it.node); break;
    case Item::Specify: ignored(it.node, "a specify block"); break;
    case Item::Analog: refuse(it.node, "an analog block"); break;
    case Item::Other: refuse(it.node, "this construct"); break;
  }
}

void ModuleGen::continuousAssign(uint32_t scope, uint32_t node, uint32_t strengthNode) {
  const bool saved = sim.implicitNetsAllowed;
  sim.implicitNetsAllowed = true;
  const uint32_t l = sim.bindLval(scope, sim.ast.lhs(NodeId(node)), true, false);
  sim.implicitNetsAllowed = saved;
  if (sim.lvals[l].isReal) return refuse(node, "an assignment to a net of type real");
  uint8_t s0 = 6, s1 = 6;
  if (strengthNode) sim.strengthOf(strengthNode, s0, s1);
  net.node = node;
  outsideReads.clear(), hiddenReads.clear();
  const Sig v = ev(sim.bindAssignRhs(scope, sim.ast.rhs(NodeId(node)), sim.lvals[l].width, false));
  hidden(node);
  driveTarget(l, net.slice(v, 0, sim.lvals[l].width), node, s0, s1);
}

// ---- gates (clause 7) -------------------------------------------------------------------------
// The terminals of `count` gates: first the wires of the outputs, then the inputs, one bit each.
std::vector<std::vector<Sig>> ModuleGen::terminals(uint32_t scope, std::span<const uint32_t> terms, size_t outputs,
                                                   uint32_t count) {
  std::vector<std::vector<Sig>> out(count);
  const bool saved = sim.implicitNetsAllowed;
  sim.implicitNetsAllowed = true;
  for (size_t t = 0; t < terms.size(); ++t) {
    Sig s;
    if (t < outputs)
      s = targetSig(sim.bindLval(scope, terms[t], true, false), terms[t]);
    else
      s = ev(sim.finish(sim.bindSelf(scope, terms[t], false)));
    for (uint32_t k = 0; k < count; ++k)
      out[k].push_back(net.slice(s, count > 1 && s.width == count ? count - 1 - k : 0, 1));
  }
  sim.implicitNetsAllowed = saved;
  return out;
}

void ModuleGen::gate(uint32_t scope, uint32_t node) {
  const TK kw = sim.tokKind(sim.ast.mainToken(NodeId(node)));
  const std::string word(sim.tokText(sim.ast.mainToken(NodeId(node))));
  const bool pull = kw == TK::KwPullup || kw == TK::KwPulldown;
  uint8_t s0 = pull ? 5 : 6, s1 = s0;
  switch (kw) {
    case TK::KwTran:
    case TK::KwRtran:
    case TK::KwTranif0:
    case TK::KwTranif1:
    case TK::KwRtranif0:
    case TK::KwRtranif1: return refuse(node, "the bidirectional switch `" + word + "`");
    case TK::KwRnmos:
    case TK::KwRpmos:
    case TK::KwRcmos: ignored(node, "the lower strength behind the resistive switch `" + word + "`"); break;
    default: break;
  }
  const std::vector<uint32_t> children(sim.ast.list(NodeId(node)).begin(), sim.ast.list(NodeId(node)).end());
  for (uint32_t c : children) {
    if (sim.kind(c) == NodeKind::Delay) {
      ignored(c, "the delay of a gate");
      continue;
    }
    if (sim.kind(c) == NodeKind::Strength) {
      uint8_t a = 9, b = 9;
      sim.strengthOf(c, a, b);
      if (pull)
        s0 = s1 = kw == TK::KwPullup ? (b == 9 ? 5 : b) : (a == 9 ? 5 : a);
      else
        s0 = a == 9 ? 6 : a, s1 = b == 9 ? 6 : b;
      continue;
    }
    if (sim.kind(c) != NodeKind::InstanceBody) continue;
    std::vector<uint32_t> terms;
    uint32_t count = 1;
    for (uint32_t t : sim.ast.list(NodeId(c))) {
      if (sim.kind(t) != NodeKind::Range) {
        terms.push_back(t);
        continue;
      }
      Dim r;
      if (sim.evalRange(scope, t, r)) count = r.size();
    }
    net.node = c;
    const size_t outputs = kw == TK::KwBuf || kw == TK::KwNot ? terms.size() - 1 : 1;
    for (const std::vector<Sig>& t : terminals(scope, terms, outputs, count)) {
      const std::vector<Sig> in(t.begin() + static_cast<ptrdiff_t>(outputs), t.end());
      Sig v;
      const Sig z = net.filled(1, 'z');
      switch (kw) {
        case TK::KwAnd: v = net.reduce(Op::ReduceAnd, net.concat(in)); break;
        case TK::KwNand: v = net.bitNot(net.reduce(Op::ReduceAnd, net.concat(in))); break;
        case TK::KwOr: v = net.reduce(Op::ReduceOr, net.concat(in)); break;
        case TK::KwNor: v = net.bitNot(net.reduce(Op::ReduceOr, net.concat(in))); break;
        case TK::KwXor: v = net.reduce(Op::ReduceXor, net.concat(in)); break;
        case TK::KwXnor: v = net.bitNot(net.reduce(Op::ReduceXor, net.concat(in))); break;
        case TK::KwBuf: v = in[0]; break;
        case TK::KwNot: v = net.bitNot(in[0]); break;
        case TK::KwBufif0: v = net.mux(in[1], in[0], z); break;
        case TK::KwBufif1: v = net.mux(in[1], z, in[0]); break;
        case TK::KwNotif0: v = net.mux(in[1], net.bitNot(in[0]), z); break;
        case TK::KwNotif1: v = net.mux(in[1], z, net.bitNot(in[0])); break;
        case TK::KwNmos:
        case TK::KwRnmos: v = net.mux(in[1], z, in[0]); break;
        case TK::KwPmos:
        case TK::KwRpmos: v = net.mux(in[1], in[0], z); break;
        case TK::KwCmos:
        case TK::KwRcmos: v = net.mux(net.orBit(in[1], net.bitNot(in[2])), z, in[0]); break;
        case TK::KwPullup: v = net.bit(true); break;
        case TK::KwPulldown: v = net.bit(false); break;
        default: return refuse(node, "the primitive `" + word + "`");
      }
      for (size_t o = 0; o < outputs; ++o) {
        const Chunk to = net.of(t[o])[0];
        const Wire& w = net.wires[to.wire];
        if (w.obj == kNone32) continue;
        Driver d;
        d.obj = w.obj, d.lo = w.elem * decl(w.obj).width + to.lo, d.val = v, d.node = c, d.s0 = s0, d.s1 = s1;
        drive(std::move(d));
      }
    }
  }
}

// ---- instances (12.3) -------------------------------------------------------------------------
void ModuleGen::moduleInstance(uint32_t parent, uint32_t child, uint32_t body) {
  const ModuleInfo& m = D.modules[D.moduleOf[child]];
  const std::vector<elab::PortInfo> ports = sim.modulePorts[child];
  const elab::Scope& cs = sim.scopes[child];
  std::vector<uint32_t> actual(ports.size(), 0);
  for (const elab::PortBinding& b : cs.bindings)
    if (b.port < actual.size()) actual[b.port] = b.actual;
  Instance inst;
  inst.type = m.name;
  inst.name = sim.scopes[child].path.substr(sim.scopes[M].path.size() + 1);
  inst.node = body;
  inst.attrNode = cs.instanceOf;
  if (m.blackbox) inst.paramScope = child;
  const uint32_t count = cs.arrayCount, pos = cs.arrayPos;
  const uint8_t pull = cs.unconnectedDrive;
  const bool saved = sim.implicitNetsAllowed;
  sim.implicitNetsAllowed = true;
  for (size_t i = 0; i < ports.size(); ++i) {
    const elab::PortInfo& p = ports[i];
    if (p.obj == kNone32 && p.exprNode == 0) continue;
    PortDir dir = PortDir::None;
    uint32_t width = 0;
    bool sgn = false;
    if (p.obj != kNone32) {
      dir = decl(p.obj).dir, width = decl(p.obj).width, sgn = decl(p.obj).isSigned;
      if (decl(p.obj).kind == ObjKind::Real) {
        refuse(body, "a port of type real");
        continue;
      }
    } else {
      for (const elab::PortPart& part : p.parts) {
        width += part.width;
        const PortDir d = decl(part.obj).dir;
        dir = dir == PortDir::None ? d : dir != d ? PortDir::Inout : dir;
      }
    }
    const std::string name = "\\" + (p.name.v ? std::string(sim.symText(p.name)) : "port$" + std::to_string(i + 1));
    net.node = actual[i] ? actual[i] : body;
    std::vector<elab::PortPart> parts = p.parts;
    if (p.obj != kNone32) parts = {elab::PortPart{p.obj, 0, width}};
    auto pullOf = [&](const elab::PortPart& part) {  // the value of an open input: 4.6.5, 19.9
      const NetType t = decl(part.obj).net;
      return t == NetType::Tri0 ? '0' : t == NetType::Tri1 ? '1' : pull ? (pull == 1 ? '0' : '1') : 'z';
    };
    if (actual[i] == 0) {
      std::vector<Sig> values;
      for (size_t k = parts.size(); k-- > 0;) values.push_back(net.filled(parts[k].width, pullOf(parts[k])));
      const Sig value = net.concat(values);
      if (dir == PortDir::Input && !net.isFilled(value, 'z')) inst.ports.emplace_back(name, value);
      continue;
    }
    if (dir == PortDir::Input) {
      const uint32_t self = sim.bindSelf(parent, actual[i], false);
      const uint32_t aw = sim.exprs[self].width;
      Sig v;
      if (count > 1 && aw == uint64_t(width) * count)
        v = net.slice(ev(sim.finish(self)), (count - 1 - pos) * width, width);
      else
        v = net.slice(ev(sim.fixWidth(self, std::max(width, aw), sim.exprs[self].isSigned())), 0, width);
      if (std::ranges::any_of(parts, [&](const elab::PortPart& part) {
            return decl(part.obj).net == NetType::Tri0 || decl(part.obj).net == NetType::Tri1;
          }))
        pulledInputs.push_back({name.substr(1), v, actual[i]});
      inst.ports.emplace_back(name, v);
      continue;
    }
    // Outputs and inouts: the wires of the actual; a wire between them where the sizes
    // differ or the net is wired logic.
    const uint32_t l = sim.bindLval(parent, actual[i], true, false);
    Sig to = targetSig(l, actual[i]);
    if (count > 1 && to.width == uint64_t(width) * count) to = net.slice(to, (count - 1 - pos) * width, width);
    const std::vector<Chunk> chunks(net.of(to).begin(), net.of(to).end());
    bool direct = to.width == width;
    for (const Chunk& c : chunks)
      if (uint32_t obj = net.wires[c.wire].obj; obj != kNone32 && dir == PortDir::Output) {
        const NetType t = decl(obj).net;
        if (t == NetType::Wand || t == NetType::Triand || t == NetType::Wor || t == NetType::Trior) direct = false;
      }
    if (!direct && dir == PortDir::Inout) {
      refuse(actual[i], "an inout port joined to a net of another size");
      continue;
    }
    const bool mayZ = i < m.portMayZ.size() && m.portMayZ[i];
    Sig port = to;
    if (!direct) {
      port = net.whole(net.addWire(width));
      const Sig v = net.extend(port, to.width, sgn);
      uint32_t at = 0;
      for (const Chunk& c : chunks) {
        if (net.wires[c.wire].obj != kNone32) {
          Driver d;
          d.obj = net.wires[c.wire].obj, d.lo = net.wires[c.wire].elem * decl(d.obj).width + c.lo,
          d.val = net.slice(v, at, c.width), d.node = actual[i];
          drive(std::move(d));
        }
        at += c.width;
      }
      if (mayZ) refuse(actual[i], "a tristate output joined to a net of another size or a wired net");
    } else {
      uint32_t at = 0;
      for (const Chunk& c : chunks) {
        if (net.wires[c.wire].obj != kNone32) {
          Driver d;
          d.kind = Driver::Instance;
          d.obj = net.wires[c.wire].obj, d.lo = net.wires[c.wire].elem * decl(d.obj).width + c.lo,
          d.val = net.slice(to, at, c.width), d.node = actual[i];
          d.mayZ = mayZ || dir == PortDir::Inout;
          drive(std::move(d));
        }
        at += c.width;
      }
    }
    inst.ports.emplace_back(name, port);
  }
  sim.implicitNetsAllowed = saved;
  instances.push_back(std::move(inst));
}

// An instance of a module that nobody defines: a cell by that name, for a library to fill in.
void ModuleGen::unknownInstance(uint32_t scope, uint32_t node) {
  const uint32_t nameTok = sim.ast.mainToken(NodeId(node));
  sim.errTok(DiagId::SynthBlackBox, nameTok).arg(sim.tokText(nameTok));
  std::vector<uint32_t> bodies;
  const uint32_t body = sim.ast.rhs(NodeId(node));
  if (sim.kind(body) == NodeKind::InstanceBodies)
    bodies.assign(sim.ast.list(NodeId(body)).begin(), sim.ast.list(NodeId(body)).end());
  else
    bodies.push_back(body);
  const bool saved = sim.implicitNetsAllowed;
  sim.implicitNetsAllowed = true;
  for (uint32_t b : bodies) {
    const std::vector<uint32_t> conns(sim.ast.list(NodeId(b)).begin(), sim.ast.list(NodeId(b)).end());
    if (!conns.empty() && sim.kind(conns[0]) == NodeKind::Range) {
      refuse(b, "an array of instances of the unknown module `" + std::string(sim.tokText(nameTok)) + "`");
      continue;
    }
    Instance inst;
    inst.type = "\\" + std::string(identName(sim.tokText(nameTok)));
    const std::string prefix =
        scope == M ? std::string() : sim.scopes[scope].path.substr(sim.scopes[M].path.size() + 1) + ".";
    inst.name = prefix + std::string(sim.symText(sim.tokSym(sim.ast.mainToken(NodeId(b)))));
    inst.node = b;
    inst.attrNode = node;
    inst.overrides = sim.ast.lhs(NodeId(node));
    inst.overrideScope = scope;
    for (size_t i = 0; i < conns.size(); ++i) {
      uint32_t e = conns[i];
      std::string name = "$" + std::to_string(i + 1);  // by position, as Yosys writes it
      if (sim.kind(e) == NodeKind::PortConn) {
        name = "\\" + std::string(identName(sim.tokText(sim.ast.mainToken(NodeId(e)))));
        e = sim.ast.lhs(NodeId(e));
      }
      if (e == 0 || sim.kind(e) == NodeKind::EmptyArg) continue;
      net.node = e;
      inst.ports.emplace_back(name, ev(sim.finish(sim.bindSelf(scope, e, false))));
    }
    instances.push_back(std::move(inst));
  }
  sim.implicitNetsAllowed = saved;
}

// ---- ports (12.3.2, 12.3.3) ---------------------------------------------------------------------
void ModuleGen::ports() {
  directPort.clear(), extraPorts.clear(), renamed.clear(), taken.clear();
  uint32_t number = 0;
  const std::vector<elab::PortInfo> infos = sim.modulePorts[M];
  for (size_t i = 0; i < infos.size(); ++i) {
    const elab::PortInfo& p = infos[i];
    if (p.obj == kNone32 && p.exprNode == 0) continue;
    ++number;
    if (p.obj != kNone32 && (!p.name.v || p.name == decl(p.obj).name) && directPort.emplace(p.obj, number).second) {
      if (decl(p.obj).kind == ObjKind::Real) refuse(p.node, "the port `" + nameOf(p.obj) + "` of type real");
      continue;
    }
    if (const elab::Entity net = sim.design.member(M, p.name);
        p.name.v && net.kind == elab::Entity::Object && !directPort.count(net.id))
      renamed[net.id] = std::string(sim.symText(p.name)) + "$net";
    ExtraPort e;
    e.name = p.name.v ? std::string(sim.symText(p.name)) : "port$" + std::to_string(i + 1);
    e.number = number;
    std::vector<elab::PortPart> parts = p.parts;
    if (p.obj != kNone32) parts = {elab::PortPart{p.obj, 0, decl(p.obj).width}};
    std::vector<Sig> sigs;
    for (size_t k = parts.size(); k-- > 0;) {
      sigs.push_back(net.slice(home(parts[k].obj), parts[k].lo, parts[k].width));
      const PortDir d = decl(parts[k].obj).dir;
      e.dir = e.dir == PortDir::None ? d : e.dir != d ? PortDir::Inout : d;
    }
    const Sig inside = net.concat(sigs);
    e.wire = net.addWire(std::max(1u, inside.width));
    if (e.dir == PortDir::Inout) {
      refuse(p.node ? p.node : p.exprNode, "a port expression with an inout port or ports of both directions");
    } else if (e.dir == PortDir::Input) {
      uint32_t at = 0;
      for (size_t k = parts.size(); k-- > 0;) {
        Driver d;
        d.obj = parts[k].obj, d.lo = parts[k].lo, d.val = net.slice(net.whole(e.wire), at, parts[k].width),
        d.node = p.exprNode ? p.exprNode : p.node;
        at += parts[k].width;
        drive(std::move(d));
      }
    } else {
      connects.push_back({net.whole(e.wire), inside, kNone32});
    }
    extraPorts.push_back(std::move(e));
  }
  separateNames();
}

std::string ModuleGen::unique(const std::string& name) {
  std::string s = name;
  for (uint32_t k = 1; !taken.insert(s).second; ++k) s = name + "$" + std::to_string(k);
  return s;
}

// The text's names are flat: element 1 of `m` is `m[1]`, `q` of block `g` is `g.q`. An escaped
// identifier of the source can be the same (3.7.1), and then the other one gets a new name.
void ModuleGen::separateNames() {
  const std::span<const uint32_t> own(D.objects.data() + D.objectsAt[M], D.objectsAt[M + 1] - D.objectsAt[M]);
  auto special = [&](uint32_t obj) {
    return sim.symText(decl(obj).name).find_first_of(".[") != std::string_view::npos;
  };
  if (renamed.empty() && std::ranges::none_of(own, special)) return;  // nearly always
  auto plain = [&](uint32_t obj) {
    return decl(obj).scope == M && decl(obj).dims.empty() && !renamed.contains(obj);
  };
  for (const ExtraPort& p : extraPorts) taken.insert(p.name);
  for (uint32_t obj : own)
    if (plain(obj)) taken.insert(textName(obj));
  for (uint32_t obj : own) {
    if (plain(obj)) continue;
    auto all = [&] {  // its own name and those of its elements
      std::vector<std::string> names{textName(obj)};
      for (uint32_t e = 0; !decl(obj).dims.empty() && e < decl(obj).count; ++e)
        elementName(names.emplace_back(), obj, e);
      return names;
    };
    std::vector<std::string> names = all();
    for (uint32_t k = 1; std::ranges::any_of(names, [&](const std::string& s) { return taken.contains(s); }); ++k) {
      renamed[obj] = nameOf(obj) + "$" + std::to_string(k);
      names = all();
    }
    taken.insert(names.begin(), names.end());
  }
}

std::unordered_set<uint32_t> ModuleGen::tristateNets() const {
  std::unordered_set<uint32_t> nets;
  for (const Cell& c : net.cells)
    if (c.op == Op::Tribuf)
      for (const Chunk& x : net.of(c.y)) nets.insert(net.wires[x.wire].obj);
  for (const Driver& d : drivers_)
    if (d.kind == Driver::Instance && d.mayZ) nets.insert(d.obj);
  return nets;
}

// The pull inside an instance acts where the net it is joined to is let go. RTLIL has no pulls,
// so such a net has to have a driver that is always on.
void ModuleGen::checkPulledInputs() {
  if (pulledInputs.empty()) return;
  const std::unordered_set<uint32_t> tristate = tristateNets();
  auto letGo = [&](const Chunk& c) {
    const uint32_t obj = c.wire == kConstWire ? kNone32 : net.wires[c.wire].obj;
    if (obj == kNone32) return false;
    const bool fromOutside = decl(obj).dir == PortDir::Input && directPort.contains(obj);
    return tristate.contains(obj) || decl(obj).dir == PortDir::Inout ||
           (decl(obj).kind == ObjKind::Net && !fromOutside && ob(obj).drivers.empty());
  };
  for (const PulledInput& p : pulledInputs)
    if (net.mayZ(p.actual) || std::ranges::any_of(net.of(p.actual), letGo))
      refuse(p.node, "a net that may have no value, joined to the pulled input `" + p.name + "`,",
             "drive it always, or pull it here");
}

// Which outputs something inside may leave undriven.
void ModuleGen::portFlags() {
  const std::unordered_set<uint32_t> tristate = tristateNets();
  const std::vector<elab::PortInfo>& infos = sim.modulePorts[M];
  for (size_t i = 0; i < infos.size(); ++i) {
    bool z = infos[i].obj != kNone32 && tristate.count(infos[i].obj);
    for (const elab::PortPart& p : infos[i].parts) z = z || tristate.count(p.obj);
    D.modules[self].portMayZ[i] = z;
  }
}

// ---- processes --------------------------------------------------------------------------------
void ModuleGen::initialValue(uint32_t scope, uint32_t node, uint32_t obj) {
  resetState();
  mode = Mode::Initial;
  if (decl(obj).kind == ObjKind::Real) return;  // refused where it is used
  const uint32_t w = decl(obj).width;
  const Sig v = net.slice(ev(sim.bindAssignRhs(scope, sim.ast.list(NodeId(node)).back(), w, false)), 0, w);
  if (!net.isConst(v))
    refuse(node, "an initial value of `" + nameOf(obj) + "` that is not a constant");
  else
    initVal[obj] = net.value(v);
  resetState();
  mode = Mode::Expression;
}

void ModuleGen::process(uint32_t scope, uint32_t node) {
  resetState();
  const bool failedBefore = failed;  // each process is judged by itself
  failed = false;
  struct Restore {
    bool &now, before;
    ~Restore() { now = now || before; }
  } restore{failed, failedBefore};
  ++processId;
  const bool initial = sim.kind(node) == NodeKind::InitialBlock;
  uint32_t control = 0, body = 0;
  if (initial) {
    body = compile(scope, sim.ast.lhs(NodeId(node)));
  } else {
    control = sim.ast.lhs(NodeId(node));
    if (control == 0) return refuse(node, "an `always` without an event control at its start");
    body = compile(scope, sim.ast.rhs(NodeId(node)));
  }
  std::vector<Event> events;
  bool levels = false;
  if (control)
    for (uint32_t e : sim.ast.list(NodeId(control))) {
      const TK k = sim.tokKind(sim.ast.mainToken(NodeId(e)));
      if (k != TK::KwPosedge && k != TK::KwNegedge) {
        levels = true;
        continue;
      }
      mode = Mode::Expression;
      net.node = e;
      const uint32_t x = sim.bindSelf(scope, sim.ast.lhs(NodeId(e)), false);
      if (sim.exprs[x].isReal()) return refuse(e, "an edge of a real expression");
      Event event{net.slice(ev(sim.finish(x)), 0, 1), k == TK::KwNegedge, e};
      bool twice = false;
      for (const Event& other : events)
        twice = twice || (other.negative == event.negative && net.same(other.sig, event.sig));
      if (!twice) events.push_back(event);
    }
  if (levels && !events.empty()) return refuse(control, "an event control that mixes edges with plain signals");
  outsideReads.clear();
  mode = initial ? Mode::Initial : events.empty() ? Mode::Level : Mode::Clocked;
  if (body) {
    std::unordered_set<uint32_t> blocking, later, seen;
    assignedIn(body, blocking, later, seen);
    for (uint32_t o : later)
      if (blocking.count(o)) mixed.insert(o);
  }
  net.node = node;
  exec(body);
  net.node = node;
  if (!restart && initial) {
    for (uint32_t obj : changedObjects()) {
      const Sig v = finalValue(obj);
      if (net.isConst(v))
        initVal[obj] = net.value(v);
      else
        refuse(node, "an initial value of `" + nameOf(obj) + "` that is not a constant");
    }
  } else if (!restart && !failed) {
    if (events.empty()) {
      if (levels)
        sensitivity(scope, node, control);
      else if (outsideReads.empty() && hiddenReads.empty() && !log.empty())
        mismatch(node, "this process reads no signal: a simulation never runs it, the netlist holds what it assigns");
      if (!levels) hidden(node);
      finishLevel(node);
    } else {
      finishClocked(node, body, std::move(events));
    }
  }
  resetState();
  mode = Mode::Expression;
}

// A list of plain signals is read as `@*`: what is missing from it is worth a warning.
void ModuleGen::sensitivity(uint32_t scope, uint32_t node, uint32_t control) {
  std::unordered_set<uint32_t> listed;
  std::vector<uint32_t> reads;
  for (uint32_t e : sim.ast.list(NodeId(control)))
    sim.collectReads(sim.bindSelf(scope, sim.ast.lhs(NodeId(e)), false), reads);
  listed.insert(reads.begin(), reads.end());
  std::string missing;
  std::vector<uint32_t> outside(outsideReads.begin(), outsideReads.end());
  for (uint32_t o : hiddenReads)
    if (!outsideReads.count(o)) outside.push_back(o);
  std::sort(outside.begin(), outside.end());
  for (uint32_t o : outside)
    if (!listed.count(o) && !cur[o * 2].width && !cur[o * 2 + 1].width)
      missing += (missing.empty() ? "`" : ", `") + nameOf(o) + "`";
  if (!missing.empty())
    mismatch(
        control,
        "the event list leaves out " + missing +
            ", which the process reads: a simulation keeps the old result when it changes, the netlist follows it");
  (void)node;
}

void ModuleGen::finishLevel(uint32_t node) {
  for (uint32_t obj : changedObjects()) {
    const Sig v = finalValue(obj);
    const uint32_t w = decl(obj).width;
    home(obj);
    for (const Net::Part& p : net.parts(v, Net::Hole{Net::Hole::Home, ob(obj).home, decl(obj).count, w})) {
      if (net.isFilled(p.en, '0')) continue;
      Driver d;
      d.obj = obj, d.lo = p.lo, d.node = node;
      if (net.isFilled(p.en, '1')) {
        d.val = p.d;
      } else {
        if (net.mayZ(p.d)) refuse(node, "a latch that holds z (`" + nameOf(obj) + "`)");
        Cell c;
        c.op = Op::Dlatch;
        c.y = net.slice(home(obj), p.lo, p.width);
        c.in[0] = p.en, c.in[1] = p.d;
        d.kind = Driver::Latch;
        d.val = c.y;
        d.cell = net.addCell(c);
      }
      drive(std::move(d));
    }
  }
}

void ModuleGen::finishClocked(uint32_t node, uint32_t body, std::vector<Event> events) {
  std::vector<uint32_t> changed = changedObjects();
  std::vector<Sig> finals;
  for (uint32_t o : changed) finals.push_back(finalValue(o));
  if (changed.empty() && memWrites.empty()) return;
  // The clock is the edge whose signal the statements do not look at (IEEE 1364.1 5.2.2).
  auto single = [&](Sig s) {
    return s.n == 1 && net.of(s)[0].wire != kConstWire;
  };
  size_t clock = 0;
  if (events.size() > 1) {
    std::vector<size_t> unread;
    std::vector<Sig> tests;  // the conditions of the first `if` and of those directly in it
    for (uint32_t s = body; s;) {
      if (stmts[s].kind == Stmt::Block && list[stmts[s].a] == 1)
        s = list[stmts[s].a + 1];
      else if (stmts[s].kind != Stmt::If)
        break;
      else {
        const std::vector<Sig> state = cur;  // as at the start of the process
        for (const Undo& u : log)
          if (u.key < cur.size()) cur[u.key] = Sig{};
        tests.push_back(condition(stmts[s].a));
        cur = state;
        s = stmts[s].c;
      }
    }
    for (size_t i = 0; i < events.size(); ++i) {
      if (!single(events[i].sig)) {
        unread.push_back(i);
        continue;
      }
      const Chunk c = net.of(events[i].sig)[0];
      std::unordered_map<uint32_t, bool> memo;
      bool read = false;
      for (Sig s : tests) read = read || net.dependsOn(s, c.wire, c.lo, memo);
      for (Sig s : finals) read = read || net.dependsOn(s, c.wire, c.lo, memo);
      for (const MemWrite& w : memWrites)
        for (uint32_t k = 0; k < 3; ++k) read = read || net.dependsOn(cur[w.key + k], c.wire, c.lo, memo);
      if (!read) unread.push_back(i);
    }
    if (unread.size() != 1)
      return refuse(
          node,
          unread.empty() ? "a process that looks at every signal it is clocked by"
                         : "a process with more than one clock",
          unread.empty()
              ? "one of the edges has to be a clock"
              : "an edge of an asynchronous set or reset is one whose signal the first `if` of the process tests");
    clock = unread[0];
  }
  const Event clk = events[clock];
  events.erase(events.begin() + static_cast<ptrdiff_t>(clock));
  for (size_t i = 0; i < events.size(); ++i)
    for (size_t k = i + 1; k < events.size(); ++k)
      if (net.same(events[i].sig, events[k].sig)) return refuse(node, "a process that runs at both edges of a signal");
  if (net.isConst(clk.sig)) return refuse(clk.node, "a clock that is a constant");
  const uint8_t clkFlag = clk.negative ? F_ClkLow : 0;
  // At its edge the clock has its new value.
  Net::Cofactor atEdge;
  const bool clkRead = single(clk.sig);
  if (clkRead)
    atEdge.wire = net.of(clk.sig)[0].wire, atEdge.bit = net.of(clk.sig)[0].lo, atEdge.value = clk.negative ? '0' : '1';
  auto edge = [&](Sig s) {
    return clkRead ? net.cofactor(s, atEdge) : s;
  };
  std::vector<Net::Cofactor> active(events.size()), inactive(events.size());
  for (size_t i = 0; i < events.size(); ++i) {
    const Chunk c = net.of(events[i].sig)[0];
    active[i].wire = inactive[i].wire = c.wire, active[i].bit = inactive[i].bit = c.lo;
    active[i].value = events[i].negative ? '0' : '1', inactive[i].value = events[i].negative ? '1' : '0';
  }
  auto literal = [&](size_t i) {
    return events[i].negative ? net.bitNot(events[i].sig) : events[i].sig;
  };

  for (size_t f = 0; f < changed.size(); ++f) {
    const uint32_t obj = changed[f], width = totalWidth(obj);
    const Sig q = home(obj);
    if (net.mayZ(finals[f])) {
      refuse(node, "a register that holds z (`" + nameOf(obj) + "`)", "assign the z where the register is read");
      continue;
    }
    Sig v = finals[f];
    // The value while each asynchronous control is active, the one with priority first.
    struct Control {
      Sig on;  // it is active and none before it is
      size_t event;
      Sig value;
      std::vector<Net::Part> parts;
    };
    std::vector<Control> controls;
    std::vector<size_t> left(events.size());
    for (size_t i = 0; i < left.size(); ++i) left[i] = i;
    Sig before = net.bit(true);
    bool ok = true;
    const Net::Hole hole{Net::Hole::Home, ob(obj).home, decl(obj).count, decl(obj).width};
    while (!left.empty() && ok) {
      ok = false;
      for (size_t i = 0; i < left.size() && !ok; ++i) {
        const Sig a = net.cofactor(v, active[left[i]]);
        bool others = false;
        for (size_t k = 0; k < left.size(); ++k) {
          std::unordered_map<uint32_t, bool> memo;
          const Chunk c = net.of(events[left[k]].sig)[0];
          others = others || (k != i && net.dependsOn(a, c.wire, c.lo, memo));
        }
        if (others) continue;
        controls.push_back({net.andBit(before, literal(left[i])), left[i], a, net.parts(a, hole)});
        before = net.andBit(before, net.bitNot(literal(left[i])));
        v = net.cofactor(v, inactive[left[i]]);
        left.erase(left.begin() + static_cast<ptrdiff_t>(i));
        ok = true;
      }
    }
    if (!ok) {
      refuse(node, "the asynchronous controls of `" + nameOf(obj) + "`", "which of them has priority cannot be told");
      continue;
    }
    v = edge(v);
    const std::vector<Net::Part> sync = net.parts(v, hole);
    // Runs of bits that are one register: one enable, one kind of asynchronous value.
    std::vector<uint32_t> cuts;
    for (const Net::Part& p : sync) cuts.push_back(p.lo);
    for (const Control& c : controls) {
      for (const Net::Part& p : c.parts) cuts.push_back(p.lo);
      uint32_t pos = 0;
      for (const Chunk& x : net.of(c.value)) cuts.push_back(pos), pos += x.width;  // constants apart from signals
    }
    cuts.push_back(width);
    std::sort(cuts.begin(), cuts.end());
    cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
    auto partAt = [](const std::vector<Net::Part>& ps, uint32_t lo) {
      size_t i = 0;
      while (ps[i].lo + ps[i].width <= lo) ++i;
      return &ps[i];
    };
    std::vector<Cell> cells;
    std::vector<uint32_t> los;
    for (size_t i = 0; i + 1 < cuts.size(); ++i) {
      const uint32_t lo = cuts[i], w = cuts[i + 1] - lo;
      const Net::Part* s = partAt(sync, lo);
      Cell c;
      c.flags = clkFlag;
      Sig en = s->en, d = net.slice(s->d, lo - s->lo, w), load = net.bit(false), value = net.filled(w, 'x');
      bool constant = true, sameValue = true;
      size_t loads = 0, only = 0, firstLoad = 0;
      for (size_t k = 0; k < controls.size(); ++k) {
        const Net::Part* a = partAt(controls[k].parts, lo);
        if (net.isFilled(a->en, '0')) {  // not affected: it keeps its value while the control is active
          en = net.andBit(en, net.bitNot(controls[k].on));
          continue;
        }
        if (!net.isFilled(a->en, '1')) {
          refuse(node, "an asynchronous set or reset of `" + nameOf(obj) + "` that depends on another condition");
          break;
        }
        const Sig x = net.slice(a->d, lo - a->lo, w);
        constant = constant && net.isConst(x);
        if (loads == 0)
          value = x, firstLoad = k;
        else
          sameValue = sameValue && net.same(x, value);
        ++loads, only = k;
      }
      if (loads == 0) {
        if (net.isFilled(en, '0')) continue;  // assigned nothing but itself
        c.op = Op::Dff;
      } else if (constant && sameValue) {
        c.op = Op::Adff;
        c.in[4] = value;
      } else if (constant) {
        c.op = Op::Dffsr;
      } else {
        c.op = Op::Aldff;
        for (size_t k = controls.size(); k-- > firstLoad;) {
          const Net::Part* a = partAt(controls[k].parts, lo);
          if (net.isFilled(a->en, '1')) value = net.mux(controls[k].on, value, net.slice(a->d, lo - a->lo, w));
        }
        c.in[4] = value;
      }
      if (loads == 1 && only == 0 && c.op != Op::Dffsr) {  // the signal itself, with its polarity
        c.in[3] = events[controls[0].event].sig;
        if (events[controls[0].event].negative) c.flags |= F_AsyncLow;
      } else if (loads) {
        std::vector<Sig> setBits(w), clrBits(w);
        for (uint32_t b = 0; b < w; ++b) setBits[b] = clrBits[b] = net.bit(false);
        for (const Control& k : controls) {
          const Net::Part* a = partAt(k.parts, lo);
          if (net.isFilled(a->en, '0')) continue;
          load = net.orBit(load, k.on);
          for (uint32_t b = 0; b < w; ++b) {
            Sig& to = net.bitAt(a->d, lo - a->lo + b) == '1' ? setBits[b] : clrBits[b];
            to = net.orBit(to, k.on);
          }
        }
        if (c.op == Op::Dffsr)
          c.in[3] = net.concat(setBits), c.in[4] = net.concat(clrBits);
        else
          c.in[3] = load;
      }
      c.in[0] = clk.sig;
      c.in[1] = net.isFilled(en, '0') ? net.slice(q, lo, w) : d;
      if (!net.isFilled(en, '1') && !net.isFilled(en, '0')) c.in[2] = en;
      c.y = net.slice(q, lo, w);
      if (!cells.empty()) {  // a neighbour with the same controls
        Cell& p = cells.back();
        const bool wide = p.op == Op::Dffsr;
        if (los.back() + p.y.width == lo && p.op == c.op && p.flags == c.flags && p.in[2].width == c.in[2].width &&
            net.same(p.in[2], c.in[2]) && (wide || (p.in[3].width == c.in[3].width && net.same(p.in[3], c.in[3])))) {
          p.in[1] = net.concat({p.in[1], c.in[1]});
          if (wide) p.in[3] = net.concat({p.in[3], c.in[3]});
          if (p.in[4].width) p.in[4] = net.concat({p.in[4], c.in[4]});
          p.y = net.slice(q, los.back(), p.y.width + w);
          continue;
        }
      }
      cells.push_back(c);
      los.push_back(lo);
    }
    for (const Cell& c : cells) {
      if (c.op == Op::Aldff)
        mismatch(node, "`" + nameOf(obj) +
                           "` is loaded asynchronously with a value that is not constant: the netlist follows the "
                           "value while the control is active, a simulation takes it at the edge");
      if (c.op == Op::Dffsr)
        mismatch(node, "`" + nameOf(obj) +
                           "` has an asynchronous set and an asynchronous reset: where one ends while the other is "
                           "still active, a simulation waits for the next edge, the netlist does not");
    }
    for (size_t i = 0; i < cells.size(); ++i) {
      Driver d;
      d.kind = Driver::Register;
      d.obj = obj, d.lo = los[i], d.val = cells[i].y, d.node = node;
      cells[i].node = node;
      d.cell = net.addCell(cells[i]);
      drive(std::move(d));
    }
  }

  // Write ports, in the order of the statements: a later one wins where two hit one word.
  for (const MemWrite& w : memWrites) {
    Sig en = cur[w.key].width ? cur[w.key] : net.filled(decl(w.obj).width, '0');
    for (size_t i = 0; i < events.size(); ++i)
      if (!net.isFilled(net.cofactor(en, active[i]), '0')) {
        toRegisters(w.obj, w.node, "is written by an asynchronous set or reset");
        return;
      }
    en = edge(en);
    if (net.isFilled(en, '0') || !cur[w.key].width) continue;
    Cell c;
    c.op = Op::Memwr;
    c.flags = clkFlag;
    c.node = w.node;
    c.aux = w.obj;
    c.in[0] = clk.sig, c.in[1] = en, c.in[2] = edge(cur[w.key + 1]), c.in[3] = edge(cur[w.key + 2]);
    net.addCell(c);
    ob(w.obj).written = true;
  }
  for (const auto* reads : {&outsideReads, &hiddenReads})
    for (uint32_t o : *reads) clockedReads.emplace_back(o, processId);
}

// ---- the module -------------------------------------------------------------------------------
void ModuleGen::build() {
  net.clear();
  objIndex.clear(), objs.clear(), drivers_.clear(), connects.clear(), instances.clear(), pulledInputs.clear();
  stmts.assign(1, Stmt{}), list.clear(), texts.clear(), routineBody.clear();
  memInit.clear(), memPorts.clear(), memVariable.clear(), initVal.clear(), clockedReads.clear();
  restart = failed = false;
  processId = 0;
  if (cur.size() < sim.objects.size() * 2) {
    cur.resize(sim.objects.size() * 2);
    stampOf.resize(cur.size(), 0), slotOf.resize(cur.size(), 0);
  }
  resetState();
  ports();
  // Initial values first: a process may read what they leave in a memory that is never written.
  const std::span<const uint32_t> items(D.items.data() + D.itemsAt[M], D.itemsAt[M + 1] - D.itemsAt[M]);
  auto isInitial = [&](const Item& it) {
    return it.kind == Item::VarInit || (it.kind == Item::Process && sim.kind(it.node) == NodeKind::InitialBlock);
  };
  for (bool declared : {true, false})  // a declaration's value comes before any initial block's
    for (uint32_t i : items) {
      const Item it = sim.design.items[i];
      if (isInitial(it) && (it.kind == Item::VarInit) == declared && !restart) item(it);
    }
  for (uint32_t i : items) {
    const Item it = sim.design.items[i];
    if (!isInitial(it) && !restart) item(it);
  }
  if (auto it = D.unknown.find(M); it != D.unknown.end())
    for (uint32_t i : it->second)
      if (!restart) unknownInstance(sim.unknown[i].first, sim.unknown[i].second);
  if (restart) return;
  const std::span<const uint32_t> own(D.objects.data() + D.objectsAt[M], D.objectsAt[M + 1] - D.objectsAt[M]);
  // An array that is only ever accessed with constant indices is a set of registers.
  for (uint32_t obj : own) {
    const auto it = objIndex.find(obj);
    if (it == objIndex.end() || !objs[it->second].memory || !objs[it->second].written || totalWidth(obj) > (1u << 12))
      continue;
    bool variable = memVariable.count(obj) != 0;
    for (const Cell& c : net.cells) variable = variable || (c.op == Op::Memrd && c.aux == obj && !net.isConst(c.in[0]));
    if (!variable) toRegisters(obj, decl(obj).node, "");
  }
  if (restart) return;
  for (uint32_t obj : own) {
    const Decl& o = decl(obj);
    if (o.kind == ObjKind::Real || o.kind == ObjKind::Event) continue;
    if (o.kind == ObjKind::Var && o.dir != PortDir::None && !o.isPort) continue;
    if (!ob(obj).memory) resolve(obj);
  }
  constantDrives();
  checkPulledInputs();
  // A variable assigned with `=` at a clock edge and read by another process at one: the
  // simulation may read the new value, the netlist reads the old one.
  for (auto [obj, reader] : clockedReads) {
    Obj& x = ob(obj);
    if (x.blockingIn == kNone32 || x.blockingIn == reader || x.raceReported) continue;
    x.raceReported = true;
    mismatch(decl(obj).node, "`" + nameOf(obj) +
                                 "` is assigned with `=` in one clocked process and read in another: a race in "
                                 "simulation; the netlist reads the value before the edge");
  }
}

// A variable that only initial blocks assign is a constant.
void ModuleGen::constantDrives() {
  for (uint32_t i = D.objectsAt[M]; i < D.objectsAt[M + 1]; ++i) {
    const uint32_t obj = D.objects[i];
    auto it = initVal.find(obj);
    if (it == initVal.end() || ob(obj).memory) continue;
    const uint32_t total = totalWidth(obj);
    std::vector<uint8_t> driven(total, 0);
    for (uint32_t d : ob(obj).drivers)
      for (uint32_t b = 0; b < drivers_[d].val.width; ++b) driven[drivers_[d].lo + b] = 1;
    const Sig v = net.constant(it->second);
    for (uint32_t b = 0; b < total;) {
      uint32_t w = 1;
      while (b + w < total && driven[b + w] == driven[b]) ++w;
      if (!driven[b]) connects.push_back({net.slice(home(obj), b, w), net.slice(v, b, w), obj});
      b += w;
    }
  }
}

void ModuleGen::run(std::string& out) {
  if (D.modules[self].blackbox) {
    write(out);
    return;
  }
  for (int round = 0; round < 1000; ++round) {
    build();
    if (!restart) break;
  }
  D.modules[self].portMayZ.assign(sim.modulePorts[M].size(), 0);
  if (failed) return;
  portFlags();
  markLive();
  write(out);
}

}  // namespace vams::rtlil
