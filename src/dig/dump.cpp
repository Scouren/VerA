// The digital simulator: value change dumps (IEEE 1364-2005 clause 18.1). The file format
// is sim/vcd.h; this selects the variables, writes the header at the end of the time step
// of the first $dumpvars (18.1.3), and the changes at the end of every later step.
#include <algorithm>
#include <bit>
#include <cstring>
#include <ctime>
#include <span>

#include "vams/dig/kernel.h"
#include "vams/base/differ.h"

namespace vams::dig {

namespace {
std::string unitText(int e) {
  static const char* const kUnits[] = {"s", "ms", "us", "ns", "ps", "fs"};
  int group = e >= 0 ? 0 : (-e + 2) / 3;
  if (group > 5) group = 5;
  int rest = e + group * 3;
  return std::string(rest <= 0 ? "1" : rest == 1 ? "10" : "100") + kUnits[group];
}
const char* netTypeName(NetType t) {
  switch (t) {
    case NetType::Tri: return "tri";
    case NetType::Tri0: return "tri0";
    case NetType::Tri1: return "tri1";
    case NetType::Wand: return "wand";
    case NetType::Triand: return "triand";
    case NetType::Wor: return "wor";
    case NetType::Trior: return "trior";
    case NetType::Trireg: return "trireg";
    case NetType::Supply0: return "supply0";
    case NetType::Supply1: return "supply1";
    default: return "wire";
  }
}
}  // namespace

void Kernel::dumpTask(const Instr& in) {
  Sys id = static_cast<Sys>(in.a);
  uint32_t n = extra[in.b];
  auto arg = [&](uint32_t i) {
    return extra[in.b + 1 + i];
  };
  auto present = [&](uint32_t i) {
    return i < n && exprs[arg(i)].op != EOp::Empty;
  };
  switch (id) {
    case Sys::Dumpfile:
      if (dump.requested) {
        runTimeWarning(in.node, "`$dumpfile` after `$dumpvars` has no effect (IEEE 1364-2005 18.1.1)");
        return;
      }
      if (present(0)) {
        dump.file = stringArg(arg(0));
        // The header's $version names the task with its argument as written (18.2.3.8).
        uint32_t node = exprs[arg(0)].node;
        dump.fileText = nodeText(node);
      }
      return;
    case Sys::Dumpvars: {
      if (dump.requested && (dump.started || dump.time != now)) {
        runTimeError(in.node, "every `$dumpvars` executes at the same simulation time (IEEE 1364-2005 18.1.2)");
        finished = true;
        return;
      }
      if (plan.shows) leaveAll();
      endQuiet();  // from here on the end of every time step counts
      dump.requested = true;
      dump.time = now;
      int64_t levels = 0;
      if (present(0) && !evalInt(arg(0), levels)) levels = 0;
      if (levels < 0) levels = 0;
      if (n <= 1) {  // no list: the whole model, or that many of its levels
        for (uint32_t t : topScopes) dump.scopes.emplace_back(t, levels);
        return;
      }
      for (uint32_t i = 1; i < n; ++i) {
        const Expr& e = exprs[arg(i)];
        if (e.op == EOp::Scope)
          dump.scopes.emplace_back(e.a, levels);
        else if (e.op == EOp::Read)
          dump.objs.push_back(e.a);
      }
      return;
    }
    // Before any $dumpvars there is nothing to suspend or resume; in its time step the dump
    // starts at the end of the step, and off at once if $dumpoff was the last of the two.
    case Sys::Dumpoff:
      if (dump.started && !dump.off) dumpSection("$dumpoff");
      dump.off = dump.requested;
      mayReturn();
      return;
    case Sys::Dumpon:
      if (plan.shows) leaveAll();
      endQuiet();
      if (dump.started && dump.off) dumpSection("$dumpon");
      dump.off = false;
      return;
    case Sys::Dumpall:
      if (dump.started && !dump.off) dumpSection("$dumpall");
      return;
    case Sys::Dumplimit: {
      int64_t v = 0;
      if (present(0) && evalInt(arg(0), v) && v >= 0)
        vcd.limit(static_cast<uint64_t>(v)), dump.limit = static_cast<uint64_t>(v);
      return;
    }
    case Sys::Dumpflush: vcd.flush(); return;
    default: return;
  }
}

// A checkpoint: every selected variable, as x for $dumpoff, else with its value (18.2.3.9 to
// 18.2.3.12).
void Kernel::dumpSection(const char* keyword) {
  vcd.time(now);
  vcd.beginSection(keyword);
  const bool off = std::string_view(keyword) == "$dumpoff";
  if (off)
    for (const DumpVar& v : dump.vars) vcd.unknown(v.vcd);
  else
    dumpValues(true, std::string_view(keyword) != "$dumpall");
  vcd.endSection();
}

// `all`: inside a checkpoint. An event has no value to show there; what triggered it in this
// time step is still to be marked at its end, unless dumping starts here (`resume`).
void Kernel::dumpValues(bool all, bool resume) {
  if (cycle.stale && !cycle.hide) settleForReaders();
  if (all)
    dumpWatch.good = false;
  else if (dumpFromTiles())
    return;
  for (DumpVar& v : dump.vars) dumpValue(v, all, resume);
}
void Kernel::dumpValue(DumpVar& v, bool all, bool resume) {
  const Object& o = objects[v.obj];
  if (o.kind == ObjKind::Event) {
    if (all && !resume) return;
    uint64_t c = 0;
    lv::toUint64(objVal(v.obj, 0), c);
    if (c != v.events && !all) vcd.event(v.vcd);
    v.events = c;
  } else if (o.kind == ObjKind::Real) {
    vcd.real(v.vcd, objReal(v.obj, 0));
  } else {
    vcd.value(v.vcd, objVal(v.obj, 0));
  }
}

// Where the variables of the dump lie in the components' state.
void Kernel::watchDump() {
  DumpWatch& w = dumpWatch;
  w.made = true;
  w.look.assign((dump.vars.size() + 63) / 64, 0);
  w.cells.assign(dump.vars.size(), {});
  std::vector<std::tuple<const uint8_t*, uint32_t, uint64_t>> at;  // (eight bytes, variable, its bits there)
  std::vector<uint8_t> seen(cycle.viewed.size(), 0);
  for (uint32_t i = 0; i < dump.vars.size(); ++i) {
    const uint32_t obj = dump.vars[i].obj, slot = staticSlot_[obj], out = slot == kNone32 ? 0 : cycle.outOf[slot];
    CycleRun::Cell c;
    if (out) {
      const CycleRun::Net& n = cycle.outs[out - 1];
      if (!std::exchange(seen[n.viewed], 1)) w.views.push_back(out - 1);
      c = outPlace(n);
    } else if (cycle.derived[obj] == 1) {
      c = cellPlace(obj, 0);
    } else if (slot != kNone32 && !cycle.derived[obj] && objects[obj].kind != ObjKind::Event) {
      c = {reinterpret_cast<const uint8_t*>(vals[slot].a()), reinterpret_cast<const uint8_t*>(vals[slot].b()), 0,
           ~uint64_t(0)};
    }
    if (!c.at) {
      w.always.push_back(i);
      continue;
    }
    const uint32_t width = objects[obj].width;
    if (width <= 64) w.cells[i] = c;
    for (const uint8_t* p : {c.at, c.unknown}) {
      if (!p) continue;
      const size_t off = reinterpret_cast<uintptr_t>(p) % 8, from = 8 * off + c.shift, to = from + width;  // bits
      for (size_t k = 0; 64 * k < to; ++k) {
        const uint64_t above = from > 64 * k ? ~uint64_t(0) << (from - 64 * k) : ~uint64_t(0),
                       below = to < 64 * k + 64 ? ~(~uint64_t(0) << (to - 64 * k)) : ~uint64_t(0);
        at.emplace_back(p - off + 8 * k, i, std::endian::native == std::endian::little ? above & below : ~uint64_t(0));
      }
    }
  }
  std::sort(at.begin(), at.end());
  auto place = [&](const uint8_t* p) {
    w.words.push_back(p), w.at.start.push_back(static_cast<uint32_t>(w.at.list.size()));
  };
  auto ofState = [&](const uint8_t* p) {
    return !std::less<>{}(p, cycle.state) && std::less<>{}(p, cycle.state + cycle.bytes);
  };
  for (auto& [k, i, mask] : at) {
    if (w.words.empty() || w.words.back() != k) {
      if (!w.words.empty() && ofState(w.words.back()) && ofState(k) && k - w.words.back() <= 64)
        while (w.words.back() + 8 != k) place(w.words.back() + 8);
      if (w.words.empty() || w.words.back() + 8 != k) w.runs.emplace_back(w.words.size(), 0);
      place(k);
    }
    w.runs.back().second = static_cast<uint32_t>(w.words.size());
    w.at.list.push_back({mask, i});
  }
  w.at.start.push_back(static_cast<uint32_t>(w.at.list.size()));
  w.before.assign(w.words.size(), 0), w.changed.assign(w.words.size() / 64 + 1, 0);
}

// The changes of this time step while vals is behind: only what the state shows to be another is looked at, in the
// order of the file. False: that does not tell (then every variable is).
bool Kernel::dumpFromTiles() {
  DumpWatch& w = dumpWatch;
  if (!cycle.hide || cycle.blind || cycle.netLater || !cycle.before.empty()) return w.good = false;
  if (!w.made) watchDump();
  for (uint32_t n : w.views) view(cycle.outs[n]);
  for (const auto& [from, to] : w.runs) {
    const uint8_t* const is = w.words[from];
    differ(w.before.data() + from, is, to - from, w.changed.data());
    for (uint32_t k = 0; k <= (to - from) / 64; ++k)
      for (uint64_t bits = w.changed[k]; bits; bits &= bits - 1) {
        const uint32_t i = from + 64 * k + static_cast<uint32_t>(std::countr_zero(bits));
        uint64_t now1;
        std::memcpy(&now1, w.words[i], 8);
        const uint64_t other = now1 ^ std::exchange(w.before[i], now1);
        for (const DumpWatch::Part *v = w.at.begin(i), *e = w.at.end(i); v != e; ++v)
          w.look[v->var / 64] |= uint64_t((other & v->mask) != 0) << v->var % 64;
      }
  }
  if (!std::exchange(w.good, true)) return false;  // (the state is that of now: from the next step on)
  for (uint32_t i : w.always) w.look[i / 64] |= uint64_t(1) << i % 64;
  for (size_t k = 0; k < w.look.size(); ++k)
    for (uint64_t bits = std::exchange(w.look[k], 0); bits; bits &= bits - 1) {
      const size_t i = 64 * k + static_cast<size_t>(std::countr_zero(bits));
      const CycleRun::Cell& c = w.cells[i];
      uint64_t a, b = 0;
      if (!c.at) {
        dumpValue(dump.vars[i], false, false);
        continue;
      }
      std::memcpy(&a, c.at, 8);
      if (c.unknown) std::memcpy(&b, c.unknown, 8);
      vcd.bits(dump.vars[i].vcd, a >> c.shift & c.mask, b >> c.shift & c.mask);
    }
  return true;
}

std::vector<uint8_t> Kernel::dumpSelects(const std::vector<std::pair<uint32_t, int64_t>>& from,
                                         const std::vector<uint32_t>& objs) const {
  // What is selected: scope -> levels below it still dumped (0: all).
  std::vector<int64_t> want(scopes.size(), -1);  // -1 not selected
  std::vector<uint8_t> wanted(objects.size(), 0);
  auto mark = [&](auto&& self, uint32_t s, int64_t levels) -> void {
    if (want[s] != -1 && (want[s] == 0 || (levels != 0 && want[s] >= levels))) return;
    want[s] = levels;
    for (uint32_t c : scopes[s].children) {
      bool module = scopes[c].kind == ScopeKind::Module;
      if (!module)
        self(self, c, levels);
      else if (levels == 0)
        self(self, c, 0);
      else if (levels > 1)
        self(self, c, levels - 1);
    }
  };
  for (auto& [s, levels] : from) mark(mark, s, levels);
  for (uint32_t i = 0; i < objects.size(); ++i)
    if (objects[i].scope < want.size() && want[objects[i].scope] != -1) wanted[i] = 1;
  for (uint32_t o : objs) wanted[o] = 1;
  return wanted;
}

// Per net that only an output port drives, which passes on a variable of the module as it is: that variable. Then the
// two are one to the dump, as a net and an input port collapsed onto it are (12.3.10), unless somebody forces the net.
std::vector<uint32_t> Kernel::dumpSame() const {
  std::vector<uint32_t> same(objects.size(), kNone32);
  if (vpiOn) return same;
  auto plain = [&](uint32_t o) {
    const Object& x = objects[o];
    return x.dims.empty() && !x.delayNode &&
           (x.kind == ObjKind::Var || (x.kind == ObjKind::Net && (x.net == NetType::Wire || x.net == NetType::Tri))) &&
           (o >= objSwitches.size() || objSwitches[o].empty());
  };
  for (const ContAssign& a : assigns) {
    if (!a.isPort || a.collapsed || a.delays || a.sdfDelay || a.isReal || a.drivers.size() != 1 ||
        (a.pathOut != kNone32 && (a.pathInside || portPaths.count(a.pathOut))) || lvals[a.lval].op != LOp::Whole)
      continue;
    const Expr& e = exprs[a.expr];
    const uint32_t net = rep(lvals[a.lval].obj);
    if (e.op != EOp::Read || net >= objDrivers.size() || objDrivers[net].size() != 1 || !plain(net) ||
        !plain(rep(e.a)) || objects[net].kind != ObjKind::Net)
      continue;
    if (e.width == objects[net].width && e.width == objects[rep(e.a)].width) same[net] = rep(e.a);
  }
  auto forced = [&](uint32_t lval, auto&& self) -> void {
    const LVal& l = lvals[lval];
    if (l.op != LOp::Concat) return l.obj == kNone32 ? void() : void(same[rep(l.obj)] = kNone32);
    for (uint32_t i = 0; i < extra[l.a]; ++i) self(extra[l.a + 1 + i], self);
  };
  for (const Code& c : codes)
    for (const Instr& in : c.ins)
      if (in.op == SOp::Force) forced(in.a, forced);
  return same;
}

// The header: the selected scopes from the top, each with its variables, then its
// selected child scopes.
void Kernel::dumpStart() {
  dump.started = true;
  if (!vcd.open(fio.resolve(dump.file, false))) {
    runTimeWarning(0, "cannot open the dump file `" + dump.file + "`");
    return;
  }
  if (dump.limit) vcd.limit(dump.limit);
  const std::vector<uint8_t> wanted = dumpSelects(dump.scopes, dump.objs);
  std::vector<uint8_t> show(scopes.size(), 0);  // a scope with something selected in it or below
  std::vector<std::vector<uint32_t>> vars(scopes.size());
  for (uint32_t i = 0; i < objects.size() && i < plan.madeObjects;
       ++i) {  // (what the plan has made is not of the source)
    const Object& o = objects[i];
    if (!wanted[i] || !o.dims.empty() || o.isAuto) continue;
    if (o.kind == ObjKind::Var && o.var == VarType::String)
      continue;  // a VCD file has no variables that hold characters (IEEE 1364-2005 18.2.3.8)
    vars[o.scope].push_back(i);
    for (uint32_t s = o.scope; s != kNone32 && !show[s]; s = scopes[s].parent) show[s] = 1;
  }
  std::time_t now_ = std::time(nullptr);
  char date[64];
  std::strftime(date, sizeof date, "%a %b %d %H:%M:%S %Y", std::localtime(&now_));
  vcd.header(date, "vamsc $dumpfile(" + (dump.fileText.empty() ? "\"" + dump.file + "\"" : dump.fileText) + ")",
             unitText(precision));
  std::vector<uint32_t> codeOf(
      objects.size(), sim::VcdWriter::kNew);  // per net or variable: a port collapsed onto it (12.3.10) has its code
  const std::vector<uint32_t> same = dumpSame();
  auto emit = [&](auto&& self, uint32_t s) -> void {
    const Scope& sc = scopes[s];
    const char* type = sc.kind == ScopeKind::Module     ? "module"
                       : sc.kind == ScopeKind::Task     ? "task"
                       : sc.kind == ScopeKind::Function ? "function"
                       : sc.kind == ScopeKind::Fork     ? "fork"
                                                        : "begin";
    vcd.scope(type, symText(sc.name));
    for (uint32_t i : vars[s]) {
      const Object& o = objects[i];
      std::string range =
          o.hasRange ? "[" + std::to_string(o.range.left) + ":" + std::to_string(o.range.right) + "]" : "";
      std::string typeName;
      sim::VcdWriter::Kind k = sim::VcdWriter::Kind::Vector;
      uint32_t width = o.width;
      switch (o.kind) {
        case ObjKind::Net: typeName = netTypeName(o.net); break;
        case ObjKind::Real:
          typeName = o.var == VarType::Realtime ? "realtime" : "real", k = sim::VcdWriter::Kind::Real, width = 64;
          break;
        case ObjKind::Event: typeName = "event", k = sim::VcdWriter::Kind::Event, width = 1; break;
        default:
          typeName = o.var == VarType::Integer ? "integer" : o.var == VarType::Time ? "time" : "reg";
          if (o.var != VarType::Reg) range.clear();
          break;
      }
      DumpVar dv;
      dv.obj = rep(i);
      while (same[dv.obj] != kNone32) dv.obj = same[dv.obj];
      const uint32_t as = codeOf[dv.obj];
      codeOf[dv.obj] = dv.vcd = vcd.var(typeName, width, symText(o.name), range, k, as);
      if (as != sim::VcdWriter::kNew) continue;
      if (o.kind == ObjKind::Event) lv::toUint64(objVal(dv.obj, 0), dv.events);
      dump.vars.push_back(dv);
    }
    for (uint32_t c : sc.children)
      if (show[c]) self(self, c);
    vcd.upscope();
  };
  for (uint32_t t : topScopes)
    if (show[t]) emit(emit, t);
  vcd.endDefinitions();
  dumpSection("$dumpvars");
  if (dump.off) dumpSection("$dumpoff");
}

// At the end of every time step.
void Kernel::dumpStep() {
  if (!dump.requested) return;
  if (!dump.started) {
    dumpStart();
    return;
  }
  if (dump.off || !vcd.isOpen() || vcd.stopped()) return;
  vcd.time(now);
  dumpValues(false);
}

// ---- extended VCD (18.3, 18.4) -------------------------------------------------------------------------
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
  if (!d.w->open(fio.resolve(d.file, false))) {
    runTimeWarning(0, "cannot open the extended VCD file `" + d.file + "`");
    return;
  }
  if (d.limit) d.w->limit(d.limit);
  std::time_t now_ = std::time(nullptr);
  char date[64];
  std::strftime(date, sizeof date, "%a %b %d %H:%M:%S %Y", std::localtime(&now_));
  d.w->header(date, "vamsc $dumpports", unitText(precision));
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
