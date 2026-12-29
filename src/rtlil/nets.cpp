// What drives a net or a variable, and the value that several drivers make together (IEEE 1364-2005 4.6,
// 7.10 to 7.13): one driver, wired logic, a tristate buffer, or the strongest one that is on (gen.h).
// Drivers are collected while the items are built (drive, driveSignal); resolve() ends each declaration.
#include <algorithm>
#include <functional>

#include "gen.h"

namespace vams::rtlil {

// ---- collecting -------------------------------------------------------------------------------
void ModuleGen::drive(Driver d) {
  Obj& x = ob(d.obj);
  x.drivers.push_back(static_cast<uint32_t>(drivers_.size()));
  drivers_.push_back(std::move(d));
}

// Every part of `to` that is a wire of the source gets its part of `val`; `like` has the rest of the driver.
void ModuleGen::driveSignal(Sig to, Sig val, const Driver& like) {
  uint32_t at = 0;
  const std::vector<Chunk> chunks(net.of(to).begin(), net.of(to).end());
  for (const Chunk& c : chunks) {
    if (const Wire& w = net.wires[c.wire]; w.obj != kNone32) {
      Driver d = like;
      d.obj = w.obj;
      d.lo = w.elem * decl(w.obj).width + c.lo;
      d.val = net.slice(val, at, c.width);
      drive(std::move(d));
    }
    at += c.width;
  }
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

// ---- resolving --------------------------------------------------------------------------------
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

// The value of bits [lo, lo + width) of a net or variable, all of them driven by `ds`.
void ModuleGen::netRun(uint32_t obj, uint32_t lo, uint32_t width, const std::vector<uint32_t>& ds) {
  const Decl& o = decl(obj);
  const NetType type = o.kind == ObjKind::Net ? o.net : NetType::None;
  const bool pulled = type == NetType::Tri0 || type == NetType::Tri1;
  const char pull = type == NetType::Tri0 ? '0' : '1';
  const Sig to = net.slice(home(obj), lo, width);
  if (ds.empty()) {
    if (pulled && o.dir == PortDir::Inout)
      return refuse(o.node, "the pulled inout port `" + nameOf(obj) + "`",
                    "the net outside may have drivers of its own");
    if (pulled && o.dir != PortDir::Input) connects.push_back({to, net.filled(width, pull), obj});
    return;
  }
  // Registers, latches and instance outputs are on the wire already.
  uint32_t wired = 0, wiredZ = 0;  // ... and those that may let go
  for (uint32_t d : ds)
    if (drivers_[d].kind != Driver::Value) ++wired, wiredZ += drivers_[d].mayZ;
  if (ds.size() == 1 && wired && !(pulled && wiredZ)) return;
  if (o.kind != ObjKind::Net && ds.size() > 1) return conflict(obj, ds, ": a variable is assigned by one process");

  std::vector<Source> sources;
  for (uint32_t d : ds)
    if (drivers_[d].kind == Driver::Value && !addSource(drivers_[d], lo, width, sources)) return;
  // Bits that are always driven apart from those that may be let go.
  uint32_t same = width;
  for (const Source& s : sources) {
    const bool on = net.bitAt(s.en, 0) == '1';
    for (uint32_t b = 1; b < same; ++b)
      if ((net.bitAt(s.en, b) == '1') != on) same = b;
  }
  if (same < width) {
    netRun(obj, lo, same, ds);
    netRun(obj, lo + same, width - same, ds);
    return;
  }

  net.node = drivers_[ds[0]].node;
  const bool inoutPort = directPort.count(obj) && o.dir == PortDir::Inout;
  if (isWiredLogic(type)) {
    if (wired || inoutPort)
      return conflict(
          obj, ds,
          ": a wired net takes drivers of its own module only");  // instance outputs come through a wire of their own
    connects.push_back({to, wiredLogic(sources, width, type == NetType::Wand || type == NetType::Triand), obj});
    return;
  }
  if (pulled) sources.push_back({net.filled(width, pull), net.filled(width, '1'), kPull});
  if (wired > 1 && wiredZ < wired) return conflict(obj, ds, "");
  if (sources.size() == 1 && !wired && net.isFilled(sources[0].en, '1')) {
    connects.push_back({to, sources[0].val, obj});
    return;
  }
  if (type == NetType::Trireg) return refuse(o.node, "the trireg net `" + nameOf(obj) + "`", "it keeps a charge");

  // The strongest that is on decides; two of one strength with different values make x, which is any value.
  const bool shared = wired || inoutPort;  // others outside this list may drive it
  const bool oneStrength =
      std::ranges::all_of(sources, [&](const Source& s) { return s.strength == sources[0].strength; });
  std::ranges::stable_sort(sources, std::greater<>(), &Source::strength);
  if (std::ranges::all_of(sources, [&](const Source& s) { return mayLetGo(s.en); })) {
    if (shared && !oneStrength)
      return conflict(obj, ds, ": drivers of several strengths on a net that is shared with other modules");
    if (wired > wiredZ) return conflict(obj, ds, "");
    return tristate(to, sources);
  }
  if (shared)
    return conflict(obj, ds, pulled || !oneStrength ? ": a pull on a net that is shared with other modules" : "");
  const auto last = std::ranges::find_if(sources, [&](const Source& s) { return net.isFilled(s.en, '1'); });
  if (last == sources.end()) return conflict(obj, ds, "");  // on for some of the bits only
  if (last + 1 != sources.end() && (last + 1)->strength == last->strength) return conflict(obj, ds, "");
  std::vector<Sig> bits;
  forRunsOfEnables({sources.begin(), last}, width, [&](uint32_t i, uint32_t w) {
    Sig v = net.slice(last->val, i, w);
    for (auto s = last; s-- != sources.begin();) v = net.mux(net.slice(s->en, i, 1), v, net.slice(s->val, i, w));
    bits.push_back(v);
  });
  connects.push_back({to, net.concat(bits), obj});
}

void ModuleGen::conflict(uint32_t obj, const std::vector<uint32_t>& ds, const char* why) {
  if (!reported.insert((uint64_t(obj) << 32) | 0xD1u).second) return;  // no syntax node: once per object
  failed = true;
  auto b = sim.err(DiagId::SynthRefused, drivers_[ds.back()].node);
  if (ds.size() == 1) {
    b.arg("`" + nameOf(obj) + "`, a pulled net that an instance may let go,").arg("");
  } else {
    b.arg("`" + nameOf(obj) + "`, which has " + std::to_string(ds.size()) + " drivers,").arg(std::string(why));
    b.secondary(sim.span(drivers_[ds[0]].node), "driven here, too");
  }
}

// A driver's value cut where it may be z; false: refused.
bool ModuleGen::addSource(const Driver& d, uint32_t lo, uint32_t width, std::vector<Source>& out) {
  const Sig val = net.slice(d.val, lo - d.lo, width);
  net.node = d.node;
  std::vector<Sig> data{val}, en{net.filled(width, '1')};
  if (net.mayZ(val)) {
    data.clear(), en.clear();
    for (const Net::Part& p : net.parts(val, Net::Hole{Net::Hole::Z, 0, 0, 0}))
      data.push_back(p.d), en.push_back(net.repeat(p.en, p.width));
  }
  Source s{net.concat(data), net.concat(en), std::max(d.s0, d.s1)};
  if (d.s0 != d.s1) {
    if (d.s0 != 0 && d.s1 != 0) {
      refuse(d.node, "a driver with two strengths");
      return false;
    }
    s.en = net.bitwise(Op::And, s.en, d.s1 == 0 ? net.bitNot(s.val) : s.val);  // the other level is no drive at all
  }
  out.push_back(s);
  return true;
}

Sig ModuleGen::wiredLogic(const std::vector<Source>& sources, uint32_t width, bool isAnd) {
  Sig r = net.filled(width, isAnd ? '1' : '0');
  for (const Source& s : sources)
    r = isAnd ? net.bitwise(Op::And, r, net.bitwise(Op::Or, s.val, net.bitNot(s.en)))
              : net.bitwise(Op::Or, r, net.bitwise(Op::And, s.val, s.en));
  return r;
}

// No bit of it is always 1.
bool ModuleGen::mayLetGo(Sig enable) const {
  for (const Chunk& c : net.of(enable))
    if (c.wire == kConstWire && net.bits.find('1', c.lo) < size_t(c.lo) + c.width) return false;
  return true;
}

// Calls each(position, width) for the runs of bits on which every enable is one signal.
template <class F>
void ModuleGen::forRunsOfEnables(std::span<const Source> sources, uint32_t width, F&& each) {
  for (uint32_t i = 0; i < width;) {
    uint32_t w = width - i;
    for (const Source& s : sources) {
      const Sig e = net.slice(s.en, i, 1);
      uint32_t k = 1;
      while (k < w && net.same(e, net.slice(s.en, i + k, 1))) ++k;
      w = k;
    }
    each(i, w);
    i += w;
  }
}

// One tristate buffer for all drivers of this module.
void ModuleGen::tristate(Sig to, const std::vector<Source>& sources) {
  forRunsOfEnables(sources, to.width, [&](uint32_t i, uint32_t w) {
    Cell c;
    c.op = Op::Tribuf;
    c.y = net.slice(to, i, w);
    c.in[0] = net.filled(w, 'x'), c.in[1] = net.bit(false);
    for (size_t s = sources.size(); s-- > 0;) {
      const Sig e = net.slice(sources[s].en, i, 1);
      c.in[0] = net.mux(e, c.in[0], net.slice(sources[s].val, i, w));
      c.in[1] = net.orBit(e, c.in[1]);
    }
    if (!net.isFilled(c.in[1], '0')) net.addCell(c);
  });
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

}  // namespace vams::rtlil
