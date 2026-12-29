// The digital simulator: system tasks and functions (IEEE 1364-2005 clause 17).
// The table is include/vams/defs/digital_systf.def (elab/systf.h); formatting is sim/logic_format.h and
// the distribution functions are sim/dist.h, both shared with compiled code.
#include <cmath>
#include <cstring>

#include "vams/sim/scan.h"
#include "vams/dig/kernel.h"
#include "vams/sim/dist.h"

namespace vams::dig {

namespace {
struct DispKind {
  bool file = false;
  char radix = 'd';
  uint8_t mode = 0;  // 0 display, 1 write, 2 strobe, 3 monitor, 4 swrite
};
bool dispKind(Sys id, DispKind& k) {
#define FAMILY(Base, m, f)                                 \
  case Sys::Base: k = DispKind{f, 'd', m}; return true;    \
  case Sys::Base##b: k = DispKind{f, 'b', m}; return true; \
  case Sys::Base##o: k = DispKind{f, 'o', m}; return true; \
  case Sys::Base##h: k = DispKind{f, 'h', m}; return true;
  switch (id) {
    FAMILY(Display, 0, false)
    FAMILY(Write, 1, false)
    FAMILY(Strobe, 2, false)
    FAMILY(Monitor, 3, false)
    FAMILY(Fdisplay, 0, true)
    FAMILY(Fwrite, 1, true)
    FAMILY(Fstrobe, 2, true)
    FAMILY(Fmonitor, 3, true)
    FAMILY(Swrite, 4, false)
    default: return false;
  }
#undef FAMILY
}

std::string timeUnitText(int exponent) {
  static const char* const kUnits[] = {"s", "ms", "us", "ns", "ps", "fs"};
  int group = exponent > 0 ? 0 : (-exponent + 2) / 3;
  if (group > 5) group = 5;
  int rest = exponent + group * 3;  // 0, 1 or 2
  std::string s = rest <= 0 ? "1" : rest == 1 ? "10" : "100";
  return s + kUnits[group];
}
}  // namespace

double Kernel::scaledTime(uint32_t scope) const {
  int unit = scope < scopes.size() ? scopes[scope].timeUnit : 0;
  return static_cast<double>(now) /
         std::pow(10.0, unit - precision);  // a power of ten is exact, its inverse is not: 3 ticks of 0.1 are 0.3
}

// The characters of an argument that names something: a file, a format, a suffix.
std::string Kernel::stringArg(uint32_t expr) {
  const Expr& e = exprs[expr];
  if (e.op == EOp::Empty) return "";
  if (e.flags & EF_StrId) return stringOf(stringIdOf(expr));
  if (e.isReal()) return "";
  LogicVec v = evalVec(expr);
  std::string all = lv::toChars(v), s;
  for (char c : all)
    if (c != '\0') s += c;
  return s;
}

uint32_t Kernel::stringId(std::string_view text) {
  auto [it, isNew] = stringNumbers.try_emplace(std::string(text), static_cast<uint32_t>(stringTable.size()));
  if (isNew) stringTable.push_back(&it->first);
  return it->second;
}
uint32_t Kernel::stringIdOf(uint32_t expr) {
  uint64_t id = 0;
  LogicVec v = evalVec(expr);
  return lv::toUint64(v, id) && id < stringTable.size() ? static_cast<uint32_t>(id) : 0;
}

uint32_t Kernel::fdArg(uint32_t expr) {
  int64_t v = 0;
  if (const LogicVec* x = given_.empty() ? nullptr : given(expr))
    return x->b()[0] ? 0 : static_cast<uint32_t>(x->a()[0]);
  if (!evalInt(expr, v)) return 0;
  return static_cast<uint32_t>(v);
}

// $finish and $stop (17.4), and the VPI's vpiFinish and vpiStop (27.3). A batch run has nobody
// to hand control to: `$stop` ends it like `$finish`. Table 17-12: with a level other than 0 the
// simulation time and the location, on standard error.
void Kernel::endRun(int32_t level, bool stop, uint32_t scope) {
  finished = true;
  if (stop && vpiOn) vpiStopped();
  if (vamsFormats || level == 0) return;
  char t[64];
  std::snprintf(t, sizeof t, "%.15g", static_cast<double>(now) * std::pow(10.0, precision - scopes[scope].timeUnit));
  std::string unit = timeUnitText(scopes[scope].timeUnit);  // `10ns`: the time counts tens of them
  endText = std::string(stop ? "$stop" : "$finish") + " in " + scopes[scope].path + " at time " + t + " (time unit " +
            unit + ")\n";
}

// 17.2.1: a multichannel descriptor writes to every channel whose bit is set (bit 0 is
// the standard output); a file descriptor (bit 31 set) names one file, 1 and 2 being the
// standard output and error (sim/fileio.h).
void Kernel::display(uint32_t fd, const std::string& text) {
  fio.write(fd, text);
}

void Kernel::flushFiles() {
  fio.closeAll();
  vcd.close();
  for (DumpPorts& d : dumpPorts)
    if (d.started) d.w->closeAt(now);
}

// An output argument of a system task or function: a variable, an array element, or a
// bit- or part-select of one.
bool Kernel::assignToArg(uint32_t expr, const Value& v) {
  const Expr e = exprs[expr];
  auto store = [&](uint32_t objId, uint32_t elem, int64_t lo, uint32_t width) {
    const Object& o = objects[rep(objId)];
    if (o.kind == ObjKind::Real) {
      writeReal(rep(objId), elem, v.isReal ? v.r : lv::toReal(v.v, true));
      return;
    }
    if (o.kind == ObjKind::Var && o.var == VarType::String) {  // the characters become a string
      std::string s;
      for (char c : lv::toChars(v.isReal ? lv::fromReal(v.r, 64) : v.v))
        if (c != '\0') s += c;
      writeBits(rep(objId), elem, 0, LogicVec(32, stringId(s)), true);
      return;
    }
    LogicVec bits = v.isReal ? lv::fromReal(v.r, width) : lv::resize(v.v, width, false);
    writeBits(rep(objId), elem, lo, bits, true);
  };
  switch (e.op) {
    case EOp::Read: store(e.a, 0, 0, objects[rep(e.a)].width); return true;
    case EOp::ReadElem: {
      const Object& o = objects[rep(e.a)];
      uint32_t elem = 0;
      if (!elemIndex(o, e.b, elem)) return true;  // an invalid index: nothing is written
      store(e.a, elem, 0, o.width);
      return true;
    }
    case EOp::PartSel: {
      const Expr base = exprs[e.a];
      if (base.op != EOp::Read) return false;
      store(base.a, 0, static_cast<int32_t>(e.b), e.width);
      return true;
    }
    case EOp::BitSel: {
      const Expr base = exprs[e.a];
      if (base.op != EOp::Read) return false;
      int64_t index = 0;
      if (!evalInt(e.b, index)) return true;
      Dim d = dimAt(extra, e.c);
      int64_t off = d.offset(index);
      if (off < 0) return true;
      store(base.a, 0, off, 1);
      return true;
    }
    case EOp::Resize: return assignToArg(e.a, v);
    default: return false;
  }
}

// ---- the display family ---------------------------------------------------------------------------
std::string Kernel::formatArgs(uint32_t sysId, uint32_t argList, size_t first, uint32_t scope, uint32_t node,
                               bool sformat) {
  uint32_t n = extra[argList];
  DispKind dk;
  dispKind(static_cast<Sys>(sysId), dk);
  std::vector<Value> held;
  std::vector<std::string> texts;
  held.reserve(n);
  texts.reserve(n + 1);
  std::vector<LogicArg> args;
  uint32_t savedScope = curScope;
  curScope = scope;
  std::string format;
  if (sformat && first < n) {  // $sformat: this argument is the format, whatever it is (17.2.3)
    format = stringArg(extra[argList + 1 + first]);
    ++first;
  }
  for (size_t i = first; i < n; ++i) {
    uint32_t x = extra[argList + 1 + i];
    const Expr e = exprs[x];
    if (e.op == EOp::Empty) {
      args.push_back(LogicArg{});
      continue;
    }
    if (e.op == EOp::Scope) {
      texts.push_back(scopes[e.a].path);
      held.emplace_back();
      held.back().v = LogicVec::fromString(texts.back());
      args.push_back(LogicArg::vector(held.back().v, false, true));
      continue;
    }
    if (e.op == EOp::Const && (e.flags & EF_String) && e.node &&
        isStringLiteral(e.node)) {                    // a literal, not a parameter holding a string (17.1.1)
      auto [it, isNew] = literals_.try_emplace(e.a);  // (its characters, once)
      if (isNew)
        for (char c : lv::toChars(consts[e.a]))
          if (c != '\0') it->second += c;
      args.push_back(LogicArg::literal(it->second));
      continue;
    }
    if (e.flags & EF_StrId) {
      texts.push_back(stringOf(stringIdOf(x)));
      args.push_back(LogicArg::literal(texts.back()));
      args.back().verbatim = true;
      continue;
    }
    if (const LogicVec* v = given_.empty() ? nullptr : given(x))
      held.push_back(Value{*v, 0.0, false});
    else
      held.push_back(eval(x));
    if (held.back().isReal) {
      args.push_back(LogicArg::realValue(held.back().r));
      continue;
    }
    LogicArg a = LogicArg::vector(held.back().v, e.isSigned(), false);  // a string parameter is a number (17.1.1)
    if (e.width == 1) a.strength = netBitStrength(x);
    args.push_back(a);
  }
  curScope = savedScope;
  LogicFormatContext ctx;
  ctx.radix = dk.radix;
  ctx.hierName = scopes[scope].path;
  uint32_t ms = scopes[scope].module;
  std::string libCell;
  auto asks = [](std::string_view text) {  // for %l
    for (size_t at = text.find('%'); at != std::string_view::npos; at = text.find('%', at + 1))
      if (text.find_first_of("lL", at) != std::string_view::npos) return true;
    return false;
  };
  if (ms < scopes.size() && (asks(format) || std::ranges::any_of(args, [&](const LogicArg& a) {
                               return a.kind == LogicArg::Literal && asks(a.text);
                             })))
    libCell = std::string(symText(scopes[ms].library)) + "." + std::string(symText(scopes[ms].moduleName));
  ctx.libraryCell = libCell;
  ctx.engineering = vamsFormats;
  ctx.timeUnit = scopes[scope].timeUnit;
  ctx.precision = precision;
  ctx.timeFormatSet = timeFormatUnit != 127;
  ctx.tfUnit = timeFormatUnit;
  ctx.tfPrecision = timeFormatPrecision;
  ctx.tfWidth = timeFormatWidth;
  ctx.tfSuffix = timeFormatSuffix;
  std::string text;
  std::vector<std::string> issues;
  if (sformat)
    formatLogicString(format, args, ctx, text, &issues);
  else
    formatLogic(args, ctx, text, &issues);
  for (const std::string& i : issues) runTimeWarning(node, i);
  return text;
}

void Kernel::strobe(const Event& ev) {
  DispKind dk;
  if (!dispKind(static_cast<Sys>(ev.a), dk)) return;
  uint32_t fd = 1;
  size_t first = 0;
  if (dk.file) {
    if (extra[ev.b] == 0) return;
    fd = fdArg(extra[ev.b + 1]);
    first = 1;
  }
  display(fd, formatArgs(ev.a, ev.b, first, static_cast<uint32_t>(ev.lo), ev.width) + "\n");
}

// 17.1.3: a monitor displays at the end of a time step in which one of its arguments,
// other than $time, $stime and $realtime, changed value.
bool Kernel::monitorValues(MonitorState& m, std::vector<Value>& cur) {
  uint32_t n = extra[m.args];
  bool differs = false;
  uint32_t savedScope = curScope;
  curScope = m.scope;
  for (uint32_t i = m.firstArg; i < n; ++i) {
    uint32_t x = extra[m.args + 1 + i];
    const Expr e = exprs[x];
    if (e.op == EOp::Empty || e.op == EOp::Scope || e.op == EOp::Const || e.op == EOp::RealConst) continue;
    bool timeFn = e.op == EOp::SysCall && (static_cast<Sys>(e.a) == Sys::Time || static_cast<Sys>(e.a) == Sys::Stime ||
                                           static_cast<Sys>(e.a) == Sys::Realtime);
    Value v = eval(x);
    if (!timeFn) {
      size_t k = cur.size();
      if (k >= m.seen.size() || m.seen[k].isReal != v.isReal || (v.isReal ? m.seen[k].r != v.r : !(m.seen[k].v == v.v)))
        differs = true;
    }
    cur.push_back(std::move(v));
  }
  curScope = savedScope;
  return differs;
}

// An object a monitor reads changed: 17.1.3 displays when an argument changes value, so a
// change that is undone within the same time step still counts.
void Kernel::monitorTouched(uint32_t which, uint32_t serial) {
  MonitorState* m = which == 0 ? &monitor : which - 1 < fmonitors.size() ? &fmonitors[which - 1] : nullptr;
  if (!m || !m->active || m->serial != serial) return;
  std::vector<Value> cur;
  if (monitorValues(*m, cur)) {
    m->changed = true;
    m->seen = std::move(cur);
  }
}

bool Kernel::monitorDue(MonitorState& m, std::string& text) {
  std::vector<Value> cur;
  bool differs = monitorValues(m, cur) || m.first || m.changed;
  m.seen = cur;
  m.changed = false;
  if (!differs) return false;
  m.last = std::move(cur);
  m.first = false;
  text = formatArgs(m.sysTask, m.args, m.firstArg, m.scope, m.node);
  return true;
}

void Kernel::checkMonitors() {
  dumpStep();
  dumpPortsStep();
  std::string text;
  if (monitor.active && monitor.enabled && monitorDue(monitor, text)) display(monitor.fd, text + "\n");
  for (MonitorState& m : fmonitors)
    if (m.active && monitorDue(m, text)) display(m.fd, text + "\n");
}

// ---- system tasks ------------------------------------------------------------------------------------
void Kernel::execSysTask(const Instr& in, Thread*) {
  if (in.a & kUserSys) {
    vpiCallTask(in);
    return;
  }
  Sys id = static_cast<Sys>(in.a);
  uint32_t n = extra[in.b];
  auto arg = [&](uint32_t i) {
    return extra[in.b + 1 + i];
  };
  auto present = [&](uint32_t i) {
    return i < n && exprs[arg(i)].op != EOp::Empty;
  };
  uint32_t savedScope = curScope;
  curScope = in.scope;
  struct Restore {
    uint32_t& ref;
    uint32_t value;
    ~Restore() { ref = value; }
  } restore{curScope, savedScope};

  DispKind dk;
  if (dispKind(id, dk)) {
    uint32_t fd = 1;
    size_t first = 0;
    if (dk.file) {
      if (n == 0) {
        runTimeWarning(in.node, "the task needs a file descriptor as its first argument (IEEE 1364-2005 17.2.2)");
        return;
      }
      fd = fdArg(arg(0));
      first = 1;
    }
    switch (dk.mode) {
      case 0: {
        std::string text = formatArgs(in.a, in.b, first, in.scope, in.node);
        text += '\n';
        display(fd, text);
      }
        return;
      case 1: display(fd, formatArgs(in.a, in.b, first, in.scope, in.node)); return;
      case 2: {
        Event ev;
        ev.kind = Event::Strobe;
        ev.a = in.a;
        ev.b = in.b;
        ev.lo = in.scope;
        ev.width = in.node;
        schedule(now, std::move(ev), 3);
        return;
      }
      case 3: {
        MonitorState m;
        m.active = true;
        m.sysTask = in.a;
        m.args = in.b;
        m.firstArg = static_cast<uint32_t>(first);
        m.fd = fd;
        m.scope = in.scope;
        m.node = in.node;
        m.serial = ++monitorSerial;
        std::vector<uint32_t> objs;
        for (uint32_t i = static_cast<uint32_t>(first); i < n; ++i) collectReads(arg(i), objs);
        std::sort(objs.begin(), objs.end());
        objs.erase(std::unique(objs.begin(), objs.end()), objs.end());
        uint32_t which = dk.file ? static_cast<uint32_t>(fmonitors.size()) + 1 : 0;
        for (uint32_t o : objs) watch(o, Watch{Watch::Monitor, which, m.serial});
        if (dk.file)
          fmonitors.push_back(std::move(m));
        else {
          m.enabled = monitor.enabled;
          monitor = std::move(m);
        }
        return;
      }
      default: {  // $swrite: the first argument receives the text
        if (n == 0) return;
        Value v;
        v.v = LogicVec::fromString(formatArgs(in.a, in.b, 1, in.scope, in.node));
        if (!assignToArg(arg(0), v))
          runTimeError(in.node, "the first argument of the task must be a variable (IEEE 1364-2005 17.2.3)");
        return;
      }
    }
  }

  switch (id) {
    case Sys::Sformat: {
      if (n < 2) return;
      Value v;
      v.v = LogicVec::fromString(formatArgs(in.a, in.b, 1, in.scope, in.node, true));
      if (!assignToArg(arg(0), v))
        runTimeError(in.node, "the first argument of `$sformat` must be a variable (IEEE 1364-2005 17.2.3)");
      return;
    }
    case Sys::Monitoron:
      monitor.first = true;  // displays at the end of this step, changed or not, enabled before or not (17.1.3)
      monitor.enabled = true;
      return;
    case Sys::Monitoroff: monitor.enabled = false; return;
    case Sys::Finish:
    case Sys::Stop: {
      Value v = present(0) ? eval(arg(0)) : Value{LogicVec::fromInt(32, 1), 0.0, false};
      double level = v.isReal ? v.r : v.v.hasUnknown() ? 1.0 : lv::toReal(v.v, true);
      endRun(static_cast<int32_t>(level != 0.0), static_cast<Sys>(in.a) == Sys::Stop, in.scope);
      return;
    }
    case Sys::Fclose:
      if (n == 0) return;
      {
        uint32_t fd = fdArg(arg(0));
        fio.close(fd);
        fmonitors.erase(
            std::remove_if(fmonitors.begin(), fmonitors.end(), [&](const MonitorState& m) { return m.fd == fd; }),
            fmonitors.end());
      }
      return;
    case Sys::Fflush: fio.flush(present(0) ? fdArg(arg(0)) : 0); return;
    case Sys::Timeformat: {
      activeTimeformat = {in.scope, in.node};  // vpiActiveTimeFormat (IEEE 1364-2005 26.6.15)
      // $timeformat(units, precision, suffix, minimum width); the defaults are the
      // simulation precision, 0, "" and 20 (17.3.2).
      int64_t v = 0;
      timeFormatUnit = precision;
      timeFormatPrecision = 0;
      timeFormatSuffix.clear();
      timeFormatWidth = 20;
      if (present(0) && evalInt(arg(0), v)) timeFormatUnit = static_cast<int32_t>(v);
      if (present(1) && evalInt(arg(1), v)) timeFormatPrecision = static_cast<int32_t>(v);
      if (present(2)) timeFormatSuffix = stringArg(arg(2));
      if (present(3) && evalInt(arg(3), v)) timeFormatWidth = static_cast<int32_t>(v);
      return;
    }
    case Sys::SdfAnnotate: sdfAnnotate(in); return;
    case Sys::Printtimescale: {
      uint32_t scope = in.scope;
      std::string name;
      if (present(0) && exprs[arg(0)].op == EOp::Scope) {
        scope = exprs[arg(0)].a;
      } else if (present(0)) {  // an object: its own hierarchical name, its module's time scale
        uint32_t found = kNone32;
        uint32_t n = exprs[arg(0)].node;
        if (n && printtimescaleName(in.scope, n, found, name)) scope = found;
      }
      while (scopes[scope].kind != ScopeKind::Module && scopes[scope].parent != kNone32) scope = scopes[scope].parent;
      if (name.empty()) name = scopes[scope].path;
      display(1, "Time scale of (" + name + ") is " + timeUnitText(scopes[scope].timeUnit) + " / " +
                     timeUnitText(scopes[scope].timePrec) + "\n");
      return;
    }
    case Sys::Readmemb:
    case Sys::Readmemh: readmem(in, id == Sys::Readmemh); return;
    case Sys::Dumpfile:
    case Sys::Dumpvars:
    case Sys::Dumpoff:
    case Sys::Dumpon:
    case Sys::Dumpall:
    case Sys::Dumplimit:
    case Sys::Dumpflush: dumpTask(in); return;
    case Sys::Dumpports:
    case Sys::Dumpportsoff:
    case Sys::Dumpportson:
    case Sys::Dumpportsall:
    case Sys::Dumpportsflush:
    case Sys::Dumpportslimit: dumpPortsTask(in); return;
    case Sys::QInitialize:
    case Sys::QAdd:
    case Sys::QRemove:
    case Sys::QExam: queueTask(in); return;
    default:
      if (annexTask(in)) return;
      if (in.a >= static_cast<uint32_t>(Sys::PlaSyncAndArray) && in.a <= static_cast<uint32_t>(Sys::PlaAsyncNorPlane)) {
        plaTask(in);
        return;
      }
      runTimeError(in.node, "`" + std::string(kSysTable[in.a].name) + "` cannot be enabled as a task here");
      return;
  }
}

// ---- system functions ----------------------------------------------------------------------------------
Value Kernel::evalSysCall(const Expr& e) {
  Sys id = static_cast<Sys>(e.a);
  uint32_t n = extra[e.b];
  auto arg = [&](uint32_t i) {
    return extra[e.b + 1 + i];
  };
  auto present = [&](uint32_t i) {
    return i < n && exprs[arg(i)].op != EOp::Empty;
  };
  Value r;
  auto integer = [&](int64_t v, uint32_t width = 32) {
    r.v = LogicVec::fromInt(width, v);
    return r;
  };
  auto real = [&](double d) {
    r.isReal = true;
    r.r = d;
    return r;
  };
  auto intArg = [&](uint32_t i) -> int32_t {
    int64_t v = 0;
    if (!present(i) || !evalInt(arg(i), v)) return 0;
    return static_cast<int32_t>(v);
  };
  // A seed argument is read, used and written back (17.9.1).
  auto fromSeed = [&](auto&& draw) {
    int32_t seed = present(0) ? intArg(0) : hiddenSeed;
    const auto v = draw(seed);
    if (present(0)) {
      Value s;
      s.v = LogicVec::fromInt(32, seed);
      assignToArg(arg(0), s);
    } else {
      hiddenSeed = seed;
    }
    return v;
  };
  auto withSeed = [&](auto&& draw) {
    return integer(fromSeed(draw));
  };
  // $arandom, $rdist_*: a constant seed is the first value of a state of the call's own (Verilog-AMS 9.13.1), whose
  // number is the argument after the written ones.
  auto fromAnySeed = [&](auto&& draw) {
    if (n <= elab::drawArguments(e.a)) return fromSeed(draw);
    const auto own = static_cast<uint32_t>(intArg(n - 1));
    if (own >= ownSeeds.size()) ownSeeds.resize(own + 1);
    if (!ownSeeds[own]) ownSeeds[own] = intArg(0);
    return draw(*ownSeeds[own]);
  };
  auto domain = [&](bool ok, const char* what) {
    if (!ok) runTimeWarning(e.node, std::string(what) + " (IEEE 1364-2005 17.9.2)");
  };
  if (pureSysCall(e, r)) return r;
  if (id >= Sys::DriverCount && id <= Sys::ReceiverCount)
    return driverAccessCall(e);  // Verilog-AMS 9.22 (driver_access.cpp)
  switch (id) {
    case Sys::Time: {
      r.v = LogicVec(64, static_cast<uint64_t>(std::llround(scaledTime(curScope))));
      return r;
    }
    case Sys::Stime: {
      r.v = LogicVec(32, static_cast<uint64_t>(std::llround(scaledTime(curScope))));
      return r;
    }
    case Sys::Realtime: return real(scaledTime(curScope));
    case Sys::StrOf: return Value{LogicVec(32, stringId(stringArg(arg(0)))), 0.0, false};
    case Sys::StrCat: {
      std::string s;
      for (uint32_t i = 0; i < extra[e.b]; ++i) s += stringOf(stringIdOf(arg(i)));
      return Value{LogicVec(32, stringId(s)), 0.0, false};
    }
    case Sys::StrRep: {
      int64_t n = 0;
      std::string s;
      const std::string one = stringOf(stringIdOf(arg(1)));
      if (!evalInt(arg(0), n) || n < 0)
        runTimeError(e.node, "a string is repeated a number of times that is negative or unknown (Verilog-AMS 3.3)");
      else if (static_cast<double>(n) * static_cast<double>(one.size()) > static_cast<double>(1 << 26))
        runTimeError(e.node, "the repeated string is too long");
      else
        for (int64_t i = 0; i < n; ++i) s += one;
      return Value{LogicVec(32, stringId(s)), 0.0, false};
    }
    case Sys::StrCmp:
      return integer(stringOf(stringIdOf(arg(0))).compare(stringOf(stringIdOf(arg(1)))) < 0 ? -1
                     : stringIdOf(arg(0)) == stringIdOf(arg(1))                             ? 0
                                                                                            : 1);
    case Sys::Abstime:
      return real(precision < 0 ? static_cast<double>(now) / std::pow(10.0, -precision)
                                : static_cast<double>(now) * std::pow(10.0, precision));  // Verilog-AMS 9.10: seconds
    case Sys::Random: return withSeed([](int32_t& s) { return dist::random(s); });
    case Sys::DistUniform: {
      int32_t a = intArg(1), b = intArg(2);
      return withSeed([&](int32_t& s) { return dist::uniform(s, a, b); });
    }
    case Sys::DistNormal: {
      int32_t a = intArg(1), b = intArg(2);
      return withSeed([&](int32_t& s) { return dist::normal(s, a, b); });
    }
    case Sys::DistExponential: {
      int32_t a = intArg(1);
      bool ok = true;
      Value v = withSeed([&](int32_t& s) { return dist::exponential(s, a, ok); });
      domain(ok, "`$dist_exponential` needs a positive mean");
      return v;
    }
    case Sys::DistPoisson: {
      int32_t a = intArg(1);
      bool ok = true;
      Value v = withSeed([&](int32_t& s) { return dist::poisson(s, a, ok); });
      domain(ok, "`$dist_poisson` needs a positive mean");
      return v;
    }
    case Sys::DistChiSquare: {
      int32_t a = intArg(1);
      bool ok = true;
      Value v = withSeed([&](int32_t& s) { return dist::chiSquare(s, a, ok); });
      domain(ok, "`$dist_chi_square` needs a positive degree of freedom");
      return v;
    }
    case Sys::DistT: {
      int32_t a = intArg(1);
      bool ok = true;
      Value v = withSeed([&](int32_t& s) { return dist::t(s, a, ok); });
      domain(ok, "`$dist_t` needs a positive degree of freedom");
      return v;
    }
    case Sys::DistErlang: {
      int32_t a = intArg(1), b = intArg(2);
      bool ok = true;
      Value v = withSeed([&](int32_t& s) { return dist::erlang(s, a, b, ok); });
      domain(ok, "`$dist_erlang` needs a positive k");
      return v;
    }
    case Sys::Arandom: return integer(fromAnySeed([](int32_t& s) { return dist::random(s); }));
    case Sys::RdistUniform:
    case Sys::RdistNormal:
    case Sys::RdistExponential:
    case Sys::RdistPoisson:
    case Sys::RdistChiSquare:
    case Sys::RdistT:
    case Sys::RdistErlang: {
      const dist::RealDist d = elab::realDist(e.a);
      auto realArg = [&](uint32_t i) {
        const Value v = eval(arg(i));
        return v.isReal ? v.r : lv::toReal(v.v, exprs[arg(i)].isSigned());
      };
      const double a = realArg(1), b = dist::parameterCount(d) > 1 ? realArg(2) : 0.0;
      if (const dist::DomainError wrong = dist::outsideDomain(d, a, b); wrong.argument != 0) {
        runTimeError(e.node, "`" + std::string(kSysTable[e.a].name) + "`: its " + wrong.name + " " + wrong.rule);
        return real(0.0);
      }
      return real(fromAnySeed([&](int32_t& s) { return dist::drawReal(d, s, a, b); }));
    }
    case Sys::Fopen: {
      // 17.2.1: one argument opens a multichannel descriptor (the lowest free bit from 1);
      // with a type argument, a file descriptor (bit 31 set).
      if (!present(0)) return integer(0);
      std::string name = stringArg(arg(0));
      uint32_t fd = present(1) ? fio.open(name, stringArg(arg(1))) : fio.openMcd(name);
      r.v = LogicVec(32, fd);
      return r;
    }
    case Sys::Countdrivers: return countDrivers(e);
    case Sys::ResetCount: return integer(reset.count);
    case Sys::ResetValue: return integer(reset.value);
    case Sys::Scale: {
      Value v = eval(arg(0));
      return real((v.isReal ? v.r : lv::toReal(v.v, exprs[arg(0)].isSigned())) * evalReal(arg(1)));
    }
    case Sys::QFull: {
      int64_t q = 0;
      if (n > 0) evalInt(arg(0), q);
      bool full = false;
      sim::QueueSet::Status s = queues.full(static_cast<int32_t>(q), full);
      if (n > 1) {
        Value st;
        st.v = LogicVec::fromInt(32, s);
        assignToArg(arg(1), st);
      }
      return integer(full ? 1 : 0);
    }
    case Sys::TestPlusargs: {
      std::string want = present(0) ? stringArg(arg(0)) : std::string();
      for (const std::string& p : plusargs)
        if (p.compare(0, want.size(), want) == 0) return integer(1);
      return integer(0);
    }
    case Sys::ValuePlusargs: {
      // 17.10.2: "name%d": the first plusarg that starts with the text before the
      // conversion gives the value, converted as the conversion says.
      std::string fmt = present(0) ? stringArg(arg(0)) : std::string();
      size_t pct = fmt.find('%');
      if (pct == std::string::npos || pct + 1 >= fmt.size() || !present(1)) return integer(0);
      std::string prefix = fmt.substr(0, pct);
      size_t ci = pct + 1;
      while (ci < fmt.size() && fmt[ci] == '0') ++ci;
      char conv = ci < fmt.size() ? fmt[ci] : 'd';
      if (conv >= 'A' && conv <= 'Z') conv = static_cast<char>(conv - 'A' + 'a');
      for (const std::string& p : plusargs) {
        if (p.compare(0, prefix.size(), prefix) != 0) continue;
        std::string rest = p.substr(prefix.size());
        Value v;
        if (conv == 's') {
          v.v = LogicVec::fromString(rest);
        } else if (conv == 'e' || conv == 'f' || conv == 'g') {
          v.isReal = true;
          v.r = std::strtod(rest.c_str(), nullptr);
        } else {
          unsigned base = conv == 'b' ? 2 : conv == 'o' ? 8 : conv == 'h' || conv == 'x' ? 16 : 10;
          const bool negative = base == 10 && rest.starts_with('-');
          char bad = 0;
          if (base == 10)
            v.v = sim::signedDecimal(std::string_view(rest).substr(negative), negative, exprs[arg(1)].width);
          else if (!lv::parseDigits(rest, base, v.v, bad))
            v.v = LogicVec::filled(32, Bit::X);
        }
        assignToArg(arg(1), v);
        return integer(1);
      }
      return integer(0);
    }
    case Sys::Fgetc:
    case Sys::Ungetc:
    case Sys::Fgets:
    case Sys::Fscanf:
    case Sys::Sscanf:
    case Sys::Fread:
    case Sys::Ftell:
    case Sys::Fseek:
    case Sys::Rewind:
    case Sys::Feof:
    case Sys::Ferror: return fileFunction(e);
    default:
      // A task's enumerator cannot reach here: bindSysCall only binds functions.
      r.v = LogicVec::filled(std::max<uint32_t>(e.width, 1), Bit::X);
      return r;
  }
}

}  // namespace vams::dig
