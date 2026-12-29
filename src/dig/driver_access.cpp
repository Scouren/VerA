// The driver access functions and `driver_update` of Verilog-AMS (LRM 9.22, 9.23).
//
// A connect module calls them on a signal: its digital port, standing for the net outside
// it. The signal's drivers are the drivers of that net found in ordinary modules (9.22: a
// process that assigns the net, or the connection of the net to an output port); the
// connect module's own are not counted. They are numbered in elaboration order, fixed for
// the run. A port connection from a variable stands for the process that assigns the
// variable: its state is the variable's, its pending value an assignment scheduled onto it,
// and every assignment to it (a new value or the same one) is an update (9.22.5).
//
// Receiver segregation (9.22.6): when the connect module drives its own input port, the
// ordinary receivers of the signal (input ports of ordinary modules) read what the connect
// module drives, and the port no longer sees the signal's drivers (it reads them through
// the driver access functions); without such a driver, the receivers read the net.
#include <algorithm>
#include <cmath>

#include "vams/dig/kernel.h"

namespace vams::dig {

namespace {
constexpr uint32_t kDelayed = 1, kGate = 2, kUdp = 4, kAssign = 8, kBehavioral = 16, kWor = 512, kWand = 1024;
}  // namespace

// The object an expression reads as a whole, through width changes; kNone32 otherwise.
static uint32_t plainRead(const GrowOnly<Expr>& exprs, uint32_t e) {
  while (e < exprs.size() && exprs[e].op == EOp::Resize) e = exprs[e].a;
  return e < exprs.size() && exprs[e].op == EOp::Read ? exprs[e].a : kNone32;
}

void Kernel::bindDriverAccess() {
  if (accessBound) return;
  accessBound = true;
  bool any = false;
  for (uint8_t c : connectScope) any = any || c;
  if (!any) return;
  auto objConnect = [&](uint32_t o) {
    return o < objects.size() && inConnect(objects[o].scope);
  };
  for (uint32_t a = 0; a < assigns.size(); ++a) {
    const ContAssign& c = assigns[a];
    if (!c.isPort) continue;
    if (c.pathOut != kNone32) {
      if (objConnect(c.pathOut) && lvals[c.lval].op == LOp::Whole) accessNet.emplace(c.pathOut, rep(lvals[c.lval].obj));
      continue;
    }
    uint32_t inner = lvals[c.lval].op == LOp::Whole ? lvals[c.lval].obj : kNone32;
    uint32_t outer = plainRead(exprs, c.expr);
    if (inner == kNone32 || outer == kNone32 || !objConnect(inner) || objConnect(outer)) continue;
    accessNet.emplace(inner, rep(outer));
  }
  for (uint32_t o = 0; o < objects.size() && o < objRt.size(); ++o)
    if (objRt[o].alias != kNone32 && objects[o].isPort && objConnect(o)) accessNet.emplace(o, rep(o));
  // driver_update: what advances each counter.
  for (auto [obj, counter] : driverUpdates) {
    const AccessSignal& s = accessSignals[accessSignal(obj)];
    for (const AccessDriver& d : s.drivers) {
      if (d.srcVar != kNone32)
        accessVarWatch[d.srcVar].push_back(counter);
      else if (d.assign != kNone32)
        accessAssignWatch[d.assign].push_back(counter);
    }
  }
}

// 9.22.6, at binding (a compiled program compiles the receivers as they read here): a
// connect module that drives its input port sets what the ordinary receivers see.
void Kernel::segregateReceivers() {
  bool any = false;
  for (uint8_t c : connectScope) any = any || c;
  if (!any) return;
  auto objConnect = [&](uint32_t o) {
    return o < objects.size() && inConnect(objects[o].scope);
  };
  std::vector<std::pair<uint32_t, uint32_t>> inputs;
  for (uint32_t a = 0; a < assigns.size(); ++a) {
    const ContAssign& c = assigns[a];
    if (!c.isPort || c.pathOut != kNone32 || lvals[c.lval].op != LOp::Whole) continue;
    uint32_t inner = lvals[c.lval].obj, outer = plainRead(exprs, c.expr);
    if (inner != kNone32 && outer != kNone32 && objConnect(inner) && !objConnect(outer)) inputs.emplace_back(inner, a);
  }
  if (objDrivers.size() < objects.size()) objDrivers.resize(objects.size());
  // 9.22.6: a connect module that drives its input port sets what the receivers see.
  for (auto [port, conn] : inputs) {
    uint32_t p = rep(port);
    bool own = false;
    for (uint32_t d : objDrivers[p]) {
      bool fromConn = false;
      for (uint32_t cd : assigns[conn].drivers) fromConn = fromConn || cd == d;
      own = own || !fromConn;
    }
    if (!own) continue;
    uint32_t sig = rep(plainRead(exprs, assigns[conn].expr));
    segregated.emplace_back(port, sig);
    std::vector<uint32_t> keep;
    for (uint32_t d : objDrivers[p]) {
      bool fromConn = false;
      for (uint32_t cd : assigns[conn].drivers) fromConn = fromConn || cd == d;
      if (fromConn)
        drivers[d].obj = kNone32;
      else
        keep.push_back(d);
    }
    objDrivers[p] = std::move(keep);
    for (uint32_t a = 0; a < assigns.size(); ++a) {
      ContAssign& r = assigns[a];
      if (!r.isPort || r.pathOut != kNone32 || lvals[r.lval].op != LOp::Whole || objConnect(lvals[r.lval].obj))
        continue;
      uint32_t read = plainRead(exprs, r.expr);
      if (read == kNone32 || rep(read) != sig) continue;
      // The receiver reads the connect module's port instead: a copy of its expression.
      std::vector<uint32_t> chain;
      for (uint32_t e = r.expr; exprs[e].op == EOp::Resize; e = exprs[e].a) chain.push_back(e);
      Expr leaf = exprs[r.expr];
      for (uint32_t e = r.expr; exprs[e].op == EOp::Resize; e = exprs[e].a) leaf = exprs[exprs[e].a];
      leaf.a = port;
      exprs.push_back(leaf);
      uint32_t top = static_cast<uint32_t>(exprs.size() - 1);
      for (size_t k = chain.size(); k-- > 0;) {
        Expr x = exprs[chain[k]];
        x.a = top;
        exprs.push_back(x);
        top = static_cast<uint32_t>(exprs.size() - 1);
      }
      r.expr = top;
      watch(port, Watch{Watch::Assign, a});
      segregatedAssigns.push_back(a);
    }
  }
}

// What every signal's drivers and receivers are found with, in one pass over the design.
void Kernel::indexAccess() {
  if (!accessAssignOf.empty()) return;
  accessAssignOf.assign(drivers.size() + 1, kNone32);
  accessGateOf.assign(drivers.size() + 1, kNone32);
  accessReceivers.assign(objects.size(), 0);
  accessIndex.assign(objects.size(), kNone32);
  auto objConnect = [&](uint32_t o) {
    return o < objects.size() && inConnect(objects[o].scope);
  };
  for (uint32_t a = 0; a < assigns.size(); ++a)
    for (uint32_t d : assigns[a].drivers) accessAssignOf[d] = a;
  for (uint32_t g = 0; g < gates.size(); ++g)
    for (uint32_t d : gates[g].outDrivers) accessGateOf[d] = g;
  // Receivers (9.22.2): input ports of ordinary module instances on the net, and inout
  // ports collapsed into it.
  std::unordered_map<uint32_t, std::vector<uint32_t>>
      segregatedOf;  // connect module port -> the signals whose receivers read it
  for (auto [port, sig] : segregated) segregatedOf[port].push_back(sig);
  for (const ContAssign& c : assigns) {
    if (!c.isPort || c.pathOut != kNone32 || lvals[c.lval].op != LOp::Whole || objConnect(lvals[c.lval].obj)) continue;
    if (lvals[c.lval].obj < objRt.size() && objRt[lvals[c.lval].obj].alias != kNone32)
      continue;  // collapsed: counted below
    const uint32_t read = plainRead(exprs, c.expr);
    if (read == kNone32) continue;
    const uint32_t net = rep(read);
    ++accessReceivers[net];
    if (auto it = segregatedOf.find(read); it != segregatedOf.end())
      for (size_t k = 0; k < it->second.size(); ++k)
        if (it->second[k] != net && std::find(it->second.begin(), it->second.begin() + static_cast<std::ptrdiff_t>(k),
                                              it->second[k]) == it->second.begin() + static_cast<std::ptrdiff_t>(k))
          ++accessReceivers[it->second[k]];
  }
  for (uint32_t o = 0; o < objects.size() && o < objRt.size(); ++o)
    if (objRt[o].alias != kNone32 && objects[o].isPort &&
        (objects[o].dir == PortDir::Inout || objects[o].dir == PortDir::Input) && !objConnect(o))
      ++accessReceivers[rep(o)];  // an inout port, or an input port collapsed onto the net (src/run collapseInputPorts)
}

// The signal a connect module names by `obj`: its index in accessSignals. Worked out where one is
// asked for: most connect modules ask for none.
uint32_t Kernel::accessSignal(uint32_t obj) {
  indexAccess();
  const auto outside = accessNet.find(obj);
  const uint32_t net = outside != accessNet.end() ? outside->second : rep(obj);
  if (net < accessIndex.size() && accessIndex[net] != kNone32) return accessIndex[net];
  AccessSignal s;
  s.net = net;
  uint32_t netBits = objects[net].net == NetType::Wor || objects[net].net == NetType::Trior     ? kWor
                     : objects[net].net == NetType::Wand || objects[net].net == NetType::Triand ? kWand
                                                                                                : 0;
  if (net < objDrivers.size())
    for (uint32_t d : objDrivers[net]) {
      AccessDriver ad;
      ad.driver = d;
      uint32_t origin = drivers[d].scope;
      if (const uint32_t a = accessAssignOf[d]; a != kNone32) {
        const ContAssign& c = assigns[a];
        ad.assign = a;
        origin = c.isPort && c.pathOut != kNone32 ? objects[c.pathOut].scope : c.scope;
        uint32_t src = c.isPort ? plainRead(exprs, c.expr) : kNone32;
        if (src != kNone32 && objects[src].kind != ObjKind::Net) {
          ad.srcVar = src;
          ad.type = kBehavioral;
        } else if (src != kNone32) {
          // A port connection from a net: the kind of the one driver behind it, if one.
          uint32_t inner = rep(src);
          if (inner < objDrivers.size() && objDrivers[inner].size() == 1) {
            uint32_t d2 = objDrivers[inner][0];
            if (const uint32_t g = accessGateOf[d2]; g != kNone32)
              ad.type = gates[g].kind == GateKind::Udp ? kUdp : kGate;
            else if (const uint32_t a2 = accessAssignOf[d2]; a2 != kNone32 && !assigns[a2].isPort)
              ad.type = kAssign | (assigns[a2].delays ? kDelayed : 0);
          }
        } else {
          ad.type = kAssign | (c.delays || c.sdfDelay ? kDelayed : 0);
        }
      } else if (const uint32_t g = accessGateOf[d]; g != kNone32) {
        ad.gate = g;
        origin = gates[g].scope;
        ad.type = (gates[g].kind == GateKind::Udp ? kUdp : kGate) | (gates[g].delays ? kDelayed : 0);
      }
      if (inConnect(origin)) continue;  // 9.22: a connect module's own drivers are not counted
      if (ad.type) ad.type |= netBits;
      s.drivers.push_back(ad);
    }
  if (net < accessReceivers.size()) s.receivers = accessReceivers[net];
  accessSignals.push_back(std::move(s));
  const uint32_t index = static_cast<uint32_t>(accessSignals.size() - 1);
  if (net < accessIndex.size()) accessIndex[net] = index;
  return index;
}

void Kernel::bumpDriverUpdates(const std::vector<uint32_t>& counters) {
  for (uint32_t c : counters) {
    int64_t n = 0;
    lv::toInt64(objVal(c, 0), true, n);
    writeBits(c, 0, 0, LogicVec::fromInt(32, n + 1), true);
  }
}

Value Kernel::driverAccessCall(const Expr& e) {
  bindDriverAccess();
  Sys id = static_cast<Sys>(e.a);
  uint32_t n = extra[e.b];
  auto arg = [&](uint32_t i) {
    return extra[e.b + 1 + i];
  };
  Value r;
  uint32_t sigObj = n ? plainRead(exprs, arg(0)) : kNone32;
  if (sigObj == kNone32) {
    r.v = LogicVec::filled(e.width, Bit::X);
    return r;
  }
  const AccessSignal& s = accessSignals[accessSignal(sigObj)];
  if (id == Sys::DriverCount) {
    r.v = LogicVec::fromInt(32, static_cast<int64_t>(s.drivers.size()));
    return r;
  }
  if (id == Sys::ReceiverCount) {
    r.v = LogicVec::fromInt(32, s.receivers);
    return r;
  }
  int64_t i = -1;
  if (n < 2 || !evalInt(arg(1), i) || i < 0 || i >= static_cast<int64_t>(s.drivers.size())) {
    if (id == Sys::DriverDelay) {
      r.isReal = true;
      r.r = -1.0;
    } else if (id == Sys::DriverState || id == Sys::DriverNextState) {
      r.v = LogicVec::fromBit(Bit::X);
    } else {
      r.v = LogicVec::fromInt(32, 0);
    }
    return r;
  }
  const AccessDriver& d = s.drivers[static_cast<size_t>(i)];
  const Driver& dr = drivers[d.driver];
  // The bit of the driver on the signal's bit 0.
  uint32_t at = dr.lo <= 0 && dr.lo + int64_t(dr.width) > 0 ? static_cast<uint32_t>(-dr.lo) : 0;
  Bit state = d.srcVar != kNone32 ? objVal(d.srcVar, 0).bit(at) : dr.value.width() > at ? dr.value.bit(at) : Bit::X;
  sim::SRange range = dr.strength.empty() || dr.strength.size() <= at ? sim::rangeOf(state, dr.str0, dr.str1)
                                                                      : sim::unpackRange(dr.strength[at]);
  // The value pending on the driver, if one: an assignment scheduled onto its variable, or
  // the assignment's (or gate's) next output.
  bool pending = false;
  uint64_t when = 0;
  Bit next = state;
  sched.forEachPending([&](uint64_t t, const Event& ev) {
    Bit b = Bit::X;
    if (d.srcVar != kNone32 && ev.kind == Event::Nba && ev.a == d.srcVar && ev.b == 0 && ev.lo <= int64_t(at) &&
        ev.lo + int64_t(ev.width) > int64_t(at))
      b = ev.value.bit(static_cast<uint32_t>(int64_t(at) - ev.lo));
    else if (d.srcVar == kNone32 && d.assign != kNone32 && ev.kind == Event::DriveAssign && ev.a == d.assign &&
             ev.gen == assigns[d.assign].generation)
      b = assigns[d.assign].drivers.size() == 1 && ev.value.width() > at ? ev.value.bit(at) : Bit::X;
    else if (d.srcVar == kNone32 && d.assign != kNone32 && ev.kind == Event::DrivePath && ev.a == d.assign &&
             at < ev.value.width() / 2 && ev.value.bit(ev.value.width() / 2 + at) == Bit::One &&
             ev.gen >= assigns[d.assign].pathBits[at].alive)
      b = ev.value.bit(at);
    else if (d.gate != kNone32 && ev.kind == Event::DriveGate && ev.a == d.gate && ev.gen == gates[d.gate].generation)
      b = ev.value.width() ? ev.value.bit(0) : Bit::X;
    else
      return;
    if (!pending || t < when) {
      pending = true;
      when = t;
      next = b;
    }
  });
  auto strengthOf = [&](sim::SRange rg) {
    return static_cast<int64_t>((std::abs(int(rg.lo)) << 3) | std::abs(int(rg.hi)));
  };
  switch (id) {
    case Sys::DriverState: r.v = LogicVec::fromBit(state); return r;
    case Sys::DriverNextState: r.v = LogicVec::fromBit(next); return r;
    case Sys::DriverStrength: r.v = LogicVec::fromInt(32, strengthOf(range)); return r;
    case Sys::DriverNextStrength: {
      // 9.23.3: the strength of the pending state (0 to 7), else the current one.
      sim::SRange nr = pending ? sim::rangeOf(next, dr.str0, dr.str1) : range;
      r.v = LogicVec::fromInt(32, std::max(std::abs(int(nr.lo)), std::abs(int(nr.hi))));
      return r;
    }
    case Sys::DriverDelay: {
      r.isReal = true;
      int unit = curScope < scopes.size() ? scopes[curScope].timeUnit : 0;
      r.r = pending ? static_cast<double>(when - std::min(when, now)) * std::pow(10.0, precision - unit) : -1.0;
      return r;
    }
    case Sys::DriverType: r.v = LogicVec::fromInt(32, d.type); return r;
    default: r.v = LogicVec::filled(e.width, Bit::X); return r;
  }
}

}  // namespace vams::dig
