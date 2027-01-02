// The digital simulator: extended value change dumps ($dumpports, IEEE 1364-2005 18.3 and 18.4), the ports of module instances
// with their directions and strengths. The file format is dig/evcd.h.
#include <algorithm>
#include <span>

#include "vams/dig/kernel.h"

namespace vams::dig {

void Kernel::dumpPortsTask(const Instr& in) {
  Sys id = static_cast<Sys>(in.a);
  uint32_t n = extra[in.b];
  auto arg = [&](uint32_t i) {
    return extra[in.b + 1 + i];
  };
  auto present = [&](uint32_t i) {
    return i < n && exprs[arg(i)].op != EOp::Empty;
  };
  // The files a control task names: its file argument, or every one (18.3.7).
  auto each = [&](uint32_t fileArg, auto&& fn) {
    if (present(fileArg)) {
      std::string f = stringArg(arg(fileArg));
      for (DumpPorts& d : dumpPorts)
        if (d.file == f) fn(d);
      return;
    }
    for (DumpPorts& d : dumpPorts) fn(d);
  };
  switch (id) {
    case Sys::Dumpports: {
      DumpPorts d;
      d.file = "dumpports.vcd";
      for (uint32_t i = 0; i < n; ++i) {
        const Expr& e = exprs[arg(i)];
        if (e.op == EOp::Scope)
          d.scopes.push_back(e.a);
        else if (e.op != EOp::Empty)
          d.file = stringArg(arg(i));
      }
      if (d.scopes.empty()) d.scopes.push_back(scopes[in.scope].module);
      auto refuse = [&](const std::string& why) {
        runTimeError(in.node, why + " (IEEE 1364-2005 18.3.1)");
        finished = true;
      };
      if (!dumpPorts.empty() && dumpPortsTime != now)
        return refuse("every `$dumpports` executes at the same simulation time");
      dumpPortsTime = now;
      for (const DumpPorts& o : dumpPorts)
        for (uint32_t s : d.scopes)
          if (std::ranges::contains(o.scopes, s))
            return refuse("the ports of `" + scopes[s].path + "` are already dumped by another `$dumpports`");
      for (const DumpPorts& o : dumpPorts)
        if (o.file == d.file) return refuse("the file `" + d.file + "` is already written by another `$dumpports`");
      dumpPorts.push_back(std::move(d));
      return;
    }
    case Sys::Dumpportsoff:
      each(0, [&](DumpPorts& d) {
        if (d.started && !d.off) {
          d.w->time(now);
          d.w->beginSection("$dumpportsoff");
          dumpPortsValues(d, true);
          d.w->endSection();
        }
        d.off = true;
      });
      return;
    case Sys::Dumpportson:
      each(0, [&](DumpPorts& d) {
        if (d.started && d.off) {
          d.w->time(now);
          d.w->beginSection("$dumpportson");
          dumpPortsValues(d, false);
          d.w->endSection();
        }
        d.off = false;
      });
      return;
    case Sys::Dumpportsall:
      each(0, [&](DumpPorts& d) {
        if (d.started && !d.off) {
          d.w->time(now);
          d.w->beginSection("$dumpportsall");
          dumpPortsValues(d, false);
          d.w->endSection();
        }
      });
      return;
    case Sys::Dumpportsflush:
      dumpPortsStep();  // what this time step changed so far
      each(0, [&](DumpPorts& d) { d.w->flush(); });
      return;
    case Sys::Dumpportslimit: {
      int64_t v = 0;
      if (!present(0) || !evalInt(arg(0), v) || v < 0) return;
      each(1, [&](DumpPorts& d) {
        d.limit = static_cast<uint64_t>(v);
        d.w->limit(d.limit);
      });
      return;
    }
    default: return;
  }
}

void Kernel::dumpPortsStart(DumpPorts& d) {
  d.started = true;
  const std::string path = fio.resolve(d.file, false);
  fio.wrote(path, true);
  if (!d.w->open(path)) {
    runTimeWarning(0, "cannot open the extended VCD file `" + d.file + "`");
    return;
  }
  if (d.limit) d.w->limit(d.limit);
  d.w->header("vera $dumpports", unitText(precision));
  for (uint32_t s : d.scopes) {
    d.w->scope(scopes[s].path);
    auto it = modulePorts.find(s);
    if (it != modulePorts.end())
      for (const PortInfo& p : it->second) {
        // An entry for each name of a port expression (18.4.2); a null port has none.
        const elab::PortPart whole{p.obj, 0, p.obj == kNone32 ? 0 : objects[p.obj].width};
        for (const elab::PortPart& part :
             p.obj == kNone32 ? std::span<const elab::PortPart>(p.parts) : std::span<const elab::PortPart>(&whole, 1)) {
          const Object& o = objects[part.obj];
          auto index = [&](uint32_t bit) {
            return std::to_string(o.range.left >= o.range.right ? o.range.right + bit : o.range.right - bit);
          };
          const bool vector = o.hasRange && (part.width > 1 || part.width == o.width);
          std::string size = vector ? "[" + index(part.lo + part.width - 1) + ":" + index(part.lo) + "]" : "1";
          const bool named = p.name.v && (p.obj != kNone32 || p.parts.size() == 1);  // `a`, `.a(b[0])`
          std::string name(symText(named ? p.name : o.name));
          if (!named && o.hasRange && !vector) name += "[" + index(part.lo) + "]";
          d.ports.push_back(DumpPorts::Port{part.obj, part.lo, part.width, s, d.w->port(name, size), o.dir});
        }
      }
    d.w->upscope();
  }
  d.w->endDefinitions();
  d.w->time(now);
  d.w->beginSection("$dumpports");
  dumpPortsValues(d, false);
  d.w->endSection();
  if (d.off) {  // $dumpportsoff in the time step of $dumpports
    d.w->beginSection("$dumpportsoff");
    dumpPortsValues(d, true);
    d.w->endSection();
  }
}

// 18.4.3: the state character of one bit of a port, from what drives it inside the instance
// (the output) and outside it (the input), and the resolved strength range.
char Kernel::portState(const DumpPorts::Port& p, uint32_t k, sim::SRange& all) {
  const uint32_t net = rep(p.obj);
  const Object& o = objects[net];
  const sim::NetKind nk = sim::NetKind::Wire;
  auto inside = [&](uint32_t sc) {
    for (uint32_t u = sc; u != kNone32 && u != 0; u = scopes[u].parent)
      if (u == p.scope) return true;
    return false;
  };
  struct Side {
    sim::SRange range;
    bool driver = false;
    void add(const sim::SRange& r) { range = sim::combine(range, r, sim::NetKind::Wire), driver = true; }
    bool off() const { return range.lo == 0 && range.hi == 0; }
    // 18.4.3.2: pull and above are the strong strengths.
    bool strong() const { return std::max(std::abs(int(range.lo)), std::abs(int(range.hi))) >= 5; }
  } in, out;
  bool forced = false;
  if (auto it = objOverrides.find(net); it != objOverrides.end() && o.kind == ObjKind::Net)
    for (uint32_t id : it->second) {  // a force stands for every driver
      const OverrideRt& ov = overrides[id];
      const int64_t at = int64_t(k) - ov.lo;
      if (!ov.force || ov.elem != 0 || at < 0 || at >= int64_t(ov.width)) continue;
      forced = true;
      (inside(ov.scope) ? out : in).add(sim::rangeOf(ov.value.bit(static_cast<uint32_t>(at)), 6, 6));
    }
  if (forced) {
  } else if (o.kind == ObjKind::Net) {
    if (net < objDrivers.size())
      for (uint32_t di : objDrivers[net]) {
        const Driver& dr = drivers[di];
        const int64_t at = int64_t(k) - dr.lo;
        if (dr.elem != 0 || at < 0 || at >= int64_t(dr.width)) continue;
        Bit b = driven(di).bit(static_cast<uint32_t>(at));
        sim::SRange r = !dr.strength.empty()
                            ? sim::unpackRange(dr.strength[dr.strength.size() == 1 ? 0 : static_cast<size_t>(at)])
                            : sim::rangeOf(b, dr.str0, dr.str1);
        if (!dr.strength.empty() && b == Bit::Z) r = sim::SRange{0, 0};
        (inside(dr.scope) ? out : in).add(r);
      }
    if (net < objSwitches.size() && !objSwitches[net].empty()) {
      auto resolved = [&]() -> sim::SRange {
        if (auto it = netStrength.find(uint64_t(net) << 32); it != netStrength.end() && k < it->second.size())
          return sim::unpackRange(it->second[k]);
        return sim::rangeOf(objVal(net, 0).bit(k), 6, 6);
      };
      // What comes through a switch belongs to the side the switch is on.
      const sim::SRange own = sim::combine(in.range, out.range, nk), whole = resolved();
      const bool more = whole.lo != own.lo || whole.hi != own.hi;
      for (uint32_t sw : objSwitches[net])
        (inside(switches[sw].scope) ? out : in).add(more ? whole : sim::SRange{0, 0});
    }
  } else {  // a variable port: driven from inside
    out.add(sim::rangeOf(objVal(net, 0).bit(k), 6, 6));
  }
  all = sim::combine(in.range, out.range, nk);
  const Bit i = sim::valueOf(in.range), q = sim::valueOf(out.range);
  auto pick = [](Bit b, const char* zeroOneXz) {
    return zeroOneXz[b == Bit::Zero ? 0 : b == Bit::One ? 1 : b == Bit::X ? 2 : 3];
  };
  if (in.off() && out.off())
    return p.dir == PortDir::Input ? 'Z' : p.dir == PortDir::Output ? 'T' : in.driver || out.driver ? 'f' : 'F';
  if (out.off()) return pick(i, "DUNZ");
  if (in.off()) return pick(q, "LHXT");
  // Both sides drive (18.4.3.2): the strong one wins over a weak one.
  if (in.strong() && !out.strong() && i != Bit::X) return pick(i, "duNZ");
  if (out.strong() && !in.strong() && q != Bit::X) return pick(q, "lhXT");
  if (i == Bit::Zero) return pick(q, "0Aaa");
  if (i == Bit::One) return pick(q, "B1bb");
  return pick(q, "Cc??");
}

void Kernel::dumpPortsValues(DumpPorts& d, bool unknown) {
  for (const DumpPorts::Port& p : d.ports) {
    std::string states, s0, s1;
    for (uint32_t k = p.lo + p.width; k-- > p.lo;) {
      if (unknown) {
        states += 'X', s0 += '6', s1 += '6';
        continue;
      }
      sim::SRange all;
      states += portState(p, k, all);
      s0 += static_cast<char>('0' + (all.lo < 0 ? -all.lo : 0));
      s1 += static_cast<char>('0' + (all.hi > 0 ? all.hi : 0));
    }
    d.w->value(p.code, states, s0, s1);
  }
}

void Kernel::dumpPortsStep() {
  for (DumpPorts& d : dumpPorts) {
    if (!d.started) {
      dumpPortsStart(d);
      continue;
    }
    if (d.off || !d.w->isOpen() || d.w->stopped()) continue;
    d.w->time(now);
    dumpPortsValues(d, false);
  }
}

}  // namespace vams::dig
