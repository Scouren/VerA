// System tasks and functions of compiled digital Verilog: src/run/digital_systf.cpp,
// digital_files.cpp, digital_pla.cpp and digital_dump.cpp of the reference simulator,
// without the syntax tree (what they read of it the compiler resolved: vams_dig.h,
// `Image`). Keep them in step.
#include <cmath>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sstream>

#include "vams_dig.h"
#include "vams/sim/dist.h"
#include "vams/sim/pla.h"
#include "vams/sim/readmem.h"

namespace vams::vd {
// ---- from src/run/digital_systf.cpp ----


namespace {
struct DispKind {
  bool file = false;
  char radix = 'd';
  uint8_t mode = 0;   // 0 display, 1 write, 2 strobe, 3 monitor, 4 swrite
};
bool dispKind(Sys id, DispKind& k) {
#define FAMILY(Base, m, f)                               \
  case Sys::Base: k = DispKind{f, 'd', m}; return true;  \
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
  int rest = exponent + group * 3;   // 0, 1 or 2
  std::string s = rest <= 0 ? "1" : rest == 1 ? "10" : "100";
  return s + kUnits[group];
}
}  // namespace

double Rt::scaledTime(uint32_t scope) const {
  int unit = scope < scopes.size() ? scopes[scope].timeUnit : 0;
  return static_cast<double>(now) * std::pow(10.0, precision - unit);
}

// The characters of an argument that names something: a file, a format, a suffix.
std::string Rt::stringArg(uint32_t expr) {
  const Expr& e = exprs[expr];
  if (e.op == EOp::Empty) return "";
  if (e.isReal()) return "";
  LogicVec v = evalVec(expr);
  std::string all = lv::toChars(v), s;
  for (char c : all)
    if (c != '\0') s += c;
  return s;
}

uint32_t Rt::fdArg(uint32_t expr) {
  int64_t v = 0;
  if (!evalInt(expr, v)) return 0;
  return static_cast<uint32_t>(v);
}

// 17.2.1: a multichannel descriptor writes to every channel whose bit is set (bit 0 is
// the standard output); a file descriptor (bit 31 set) names one file, 1 and 2 being the
// standard output and error (sim/fileio.h).

void Rt::flushFiles() {
  fio.closeAll();
  vcd.close();
}

// An output argument of a system task or function: a variable, an array element, or a
// bit- or part-select of one.
bool Rt::assignToArg(uint32_t expr, const Value& v) {
  const Expr e = exprs[expr];
  auto store = [&](uint32_t objId, uint32_t elem, int64_t lo, uint32_t width) {
    const Object& o = objects[rep(objId)];
    if (o.kind == ObjKind::Real) {
      writeReal(rep(objId), elem, v.isReal ? v.r : lv::toReal(v.v, true));
      return;
    }
    LogicVec bits = v.isReal ? lv::fromReal(v.r, width) : lv::resize(v.v, width, false);
    writeBits(rep(objId), elem, lo, bits, true);
  };
  switch (e.op) {
    case EOp::Read:
      store(e.a, 0, 0, objects[rep(e.a)].width);
      return true;
    case EOp::ReadElem: {
      const Object& o = objects[rep(e.a)];
      uint32_t elem = 0;
      if (!elemIndex(o, e.b, elem)) return true;   // an invalid index: nothing is written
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
    case EOp::Resize:
      return assignToArg(e.a, v);
    default:
      return false;
  }
}

// ---- the display family ---------------------------------------------------------------------------
std::string Rt::formatArgs(uint32_t sysId, uint32_t argList, size_t first, uint32_t scope, uint32_t node, bool sformat) {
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
  if (sformat && first < n) {   // $sformat: this argument is the format, whatever it is (17.2.3)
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
    if (e.op == EOp::Const && (e.flags & EF_String) && img.stringLiteral[x]) {   // a literal, not a parameter holding a string (17.1.1)
      std::string all = lv::toChars(design.consts[e.a]), s;
      for (char c : all)
        if (c != '\0') s += c;
      texts.push_back(std::move(s));
      args.push_back(LogicArg::literal(texts.back()));
      continue;
    }
    held.push_back(eval(x));
    if (held.back().isReal) {
      args.push_back(LogicArg::realValue(held.back().r));
      continue;
    }
    LogicArg a = LogicArg::vector(held.back().v, e.isSigned(), false);   // a string parameter is a number (17.1.1)
    if (e.op == EOp::Read) {
      auto it = netStrength.find((uint64_t(rep(e.a)) << 32));
      if (it != netStrength.end() && !it->second.empty()) a.strength = it->second.data();
    }
    args.push_back(a);
  }
  curScope = savedScope;
  LogicFormatContext ctx;
  ctx.radix = dk.radix;
  ctx.hierName = scopes[scope].path;
  uint32_t ms = scopes[scope].module;
  std::string libCell = ms < scopes.size() ? scopes[ms].library + "." + scopes[ms].moduleName : std::string();
  ctx.libraryCell = libCell;
  ctx.timeUnit = scopes[scope].timeUnit;
  ctx.precision = precision;
  ctx.timeFormatSet = timeFormatUnit != 127;
  ctx.tfUnit = timeFormatUnit;
  ctx.tfPrecision = timeFormatPrecision;
  ctx.tfWidth = timeFormatWidth;
  ctx.tfSuffix = timeFormatSuffix;
  std::string text;
  std::vector<std::string> issues;
  if (sformat) formatLogicString(format, args, ctx, text, &issues);
  else formatLogic(args, ctx, text, &issues);
  for (const std::string& i : issues) runTimeWarning(node, i);
  return text;
}

void Rt::strobe(const Event& ev) {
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
bool Rt::monitorValues(MonitorState& m, std::vector<Value>& cur) {
  uint32_t n = extra[m.args];
  bool differs = false;
  uint32_t savedScope = curScope;
  curScope = m.scope;
  for (uint32_t i = m.firstArg; i < n; ++i) {
    uint32_t x = extra[m.args + 1 + i];
    const Expr e = exprs[x];
    if (e.op == EOp::Empty || e.op == EOp::Scope || e.op == EOp::Const || e.op == EOp::RealConst) continue;
    bool timeFn = e.op == EOp::SysCall && (static_cast<Sys>(e.a) == Sys::Time || static_cast<Sys>(e.a) == Sys::Stime || static_cast<Sys>(e.a) == Sys::Realtime);
    Value v = eval(x);
    if (!timeFn) {
      size_t k = cur.size();
      if (k >= m.seen.size() || m.seen[k].isReal != v.isReal || (v.isReal ? m.seen[k].r != v.r : !(m.seen[k].v == v.v))) differs = true;
    }
    cur.push_back(std::move(v));
  }
  curScope = savedScope;
  return differs;
}

// An object a monitor reads changed: 17.1.3 displays when an argument changes value, so a
// change that is undone within the same time step still counts.
void Rt::monitorTouched(uint32_t which, uint32_t serial) {
  MonitorState* m = which == 0 ? &monitor : which - 1 < fmonitors.size() ? &fmonitors[which - 1] : nullptr;
  if (!m || !m->active || m->serial != serial) return;
  std::vector<Value> cur;
  if (monitorValues(*m, cur)) {
    m->changed = true;
    m->seen = std::move(cur);
  }
}

bool Rt::monitorDue(MonitorState& m, std::string& text) {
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

void Rt::checkMonitors() {
  dumpStep();
  std::string text;
  if (monitor.active && monitor.enabled && monitorDue(monitor, text)) display(monitor.fd, text + "\n");
  for (MonitorState& m : fmonitors)
    if (m.active && monitorDue(m, text)) display(m.fd, text + "\n");
}

// ---- system tasks ------------------------------------------------------------------------------------
void Rt::execSysTask(const Instr& in, Thread*) {
  Sys id = static_cast<Sys>(in.a);
  uint32_t n = extra[in.b];
  auto arg = [&](uint32_t i) { return extra[in.b + 1 + i]; };
  auto present = [&](uint32_t i) { return i < n && exprs[arg(i)].op != EOp::Empty; };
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
      case 0:
        display(fd, formatArgs(in.a, in.b, first, in.scope, in.node) + "\n");
        return;
      case 1:
        display(fd, formatArgs(in.a, in.b, first, in.scope, in.node));
        return;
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
        if (dk.file) fmonitors.push_back(std::move(m));
        else {
          m.enabled = monitor.enabled;
          monitor = std::move(m);
        }
        return;
      }
      default: {   // $swrite: the first argument receives the text
        if (n == 0) return;
        Value v;
        v.v = LogicVec::fromString(formatArgs(in.a, in.b, 1, in.scope, in.node));
        if (!assignToArg(arg(0), v)) runTimeError(in.node, "the first argument of the task must be a variable (IEEE 1364-2005 17.2.3)");
        return;
      }
    }
  }

  switch (id) {
    case Sys::Sformat: {
      if (n < 2) return;
      Value v;
      v.v = LogicVec::fromString(formatArgs(in.a, in.b, 1, in.scope, in.node, true));
      if (!assignToArg(arg(0), v)) runTimeError(in.node, "the first argument of `$sformat` must be a variable (IEEE 1364-2005 17.2.3)");
      return;
    }
    case Sys::Monitoron:
      monitor.first = true;   // displays at the end of this step, changed or not, enabled before or not (17.1.3)
      monitor.enabled = true;
      return;
    case Sys::Monitoroff:
      monitor.enabled = false;
      return;
    case Sys::Finish:
    case Sys::Stop:
      // A batch run has nobody to hand control to: `$stop` ends it like `$finish` (17.4).
      finished = true;
      return;
    case Sys::Fclose:
      if (n == 0) return;
      {
        uint32_t fd = fdArg(arg(0));
        fio.close(fd);
        fmonitors.erase(std::remove_if(fmonitors.begin(), fmonitors.end(), [&](const MonitorState& m) { return m.fd == fd; }), fmonitors.end());
      }
      return;
    case Sys::Fflush:
      fio.flush(present(0) ? fdArg(arg(0)) : 0);
      return;
    case Sys::Timeformat: {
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
    case Sys::Printtimescale: {
      uint32_t scope = in.scope;
      std::string name;
      if (present(0) && exprs[arg(0)].op == EOp::Scope) {
        scope = exprs[arg(0)].a;
      } else if (present(0)) {   // an object: its own hierarchical name, its module's time scale
        // The compiler looked the name up (Elaborator::lookupHier).
        auto it = img.printTimescale.find(exprs[arg(0)].node);
        if (it != img.printTimescale.end()) {
          scope = it->second.first;
          name = it->second.second;
        }
      }
      while (scopes[scope].kind != ScopeKind::Module && scopes[scope].parent != kNone) scope = scopes[scope].parent;
      if (name.empty()) name = scopes[scope].path;
      fio.toStdout("Time scale of (" + name + ") is " + timeUnitText(scopes[scope].timeUnit) + " / " + timeUnitText(scopes[scope].timePrec) + "\n");   // the transcript (Sim: `out +=`)
      return;
    }
    case Sys::Readmemb:
    case Sys::Readmemh:
      readmem(in, id == Sys::Readmemh);
      return;
    case Sys::Dumpfile:
    case Sys::Dumpvars:
    case Sys::Dumpoff:
    case Sys::Dumpon:
    case Sys::Dumpall:
    case Sys::Dumplimit:
    case Sys::Dumpflush:
      dumpTask(in);
      return;
    case Sys::QInitialize:
    case Sys::QAdd:
    case Sys::QRemove:
    case Sys::QExam:
      queueTask(in);
      return;
    default:
      if (in.a >= static_cast<uint32_t>(Sys::PlaSyncAndArray) && in.a <= static_cast<uint32_t>(Sys::PlaAsyncNorPlane)) {
        plaTask(in);
        return;
      }
      runTimeError(in.node, "`" + std::string(kSysTable[in.a].name) + "` cannot be enabled as a task here");
      return;
  }
}

// ---- system functions ----------------------------------------------------------------------------------
Value Rt::evalSysCall(const Expr& e) {
  Sys id = static_cast<Sys>(e.a);
  uint32_t n = extra[e.b];
  auto arg = [&](uint32_t i) { return extra[e.b + 1 + i]; };
  auto present = [&](uint32_t i) { return i < n && exprs[arg(i)].op != EOp::Empty; };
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
  auto withSeed = [&](auto&& draw) {
    int32_t seed = present(0) ? intArg(0) : hiddenSeed;
    int32_t v = draw(seed);
    if (present(0)) {
      Value s;
      s.v = LogicVec::fromInt(32, seed);
      assignToArg(arg(0), s);
    } else {
      hiddenSeed = seed;
    }
    return integer(v);
  };
  auto domain = [&](bool ok, const char* what) {
    if (!ok) runTimeWarning(e.node, std::string(what) + " (IEEE 1364-2005 17.9.2)");
  };
  if (pureSysCall(e, r)) return r;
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
    case Sys::Fopen: {
      // 17.2.1: one argument opens a multichannel descriptor (the lowest free bit from 1);
      // with a type argument, a file descriptor (bit 31 set).
      if (!present(0)) return integer(0);
      std::string name = stringArg(arg(0));
      uint32_t fd = present(1) ? fio.open(name, stringArg(arg(1))) : fio.openMcd(name);
      r.v = LogicVec(32, fd);
      return r;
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
      for (const std::string& p : img.plusargs)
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
      for (const std::string& p : img.plusargs) {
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
          bool negative = base == 10 && !rest.empty() && rest[0] == '-';
          LogicVec digits;
          char bad = 0;
          if (!lv::parseDigits(negative ? std::string_view(rest).substr(1) : std::string_view(rest), base, digits, bad)) digits = LogicVec::filled(32, Bit::X);
          v.v = negative ? lv::neg(lv::resize(digits, std::max<uint32_t>(digits.width() + 1, 32), false)) : digits;
          if (negative) v.v = lv::resize(v.v, std::max<uint32_t>(v.v.width(), exprs[arg(1)].width), true);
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
    case Sys::Ferror:
      return fileFunction(e);
    default:
      // A task's enumerator cannot reach here: bindSysCall only binds functions.
      r.v = LogicVec::filled(std::max<uint32_t>(e.width, 1), Bit::X);
      return r;
  }
}


// ---- from src/run/digital_files.cpp ----


namespace {
struct FileSource final : sim::CharSource {
  sim::FileTable& t;
  uint32_t fd;
  FileSource(sim::FileTable& table, uint32_t d) : t(table), fd(d) {}
  int get() override { return t.getc(fd); }
  void unget(int c) override {
    if (c >= 0) t.ungetc(c, fd);
  }
};
}  // namespace

// $readmemb / $readmemh (17.2.8): file, memory [, start [, finish]].
void Rt::readmem(const Instr& in, bool hex) {
  uint32_t n = extra[in.b];
  auto arg = [&](uint32_t i) { return extra[in.b + 1 + i]; };
  auto present = [&](uint32_t i) { return i < n && exprs[arg(i)].op != EOp::Empty; };
  std::string task(kSysTable[in.a].name);
  if (n < 2 || exprs[arg(1)].op != EOp::Read || objects[exprs[arg(1)].a].dims.empty()) {
    runTimeError(in.node, "`" + task + "` takes a file name and a memory (IEEE 1364-2005 17.2.8)");
    return;
  }
  std::string name = stringArg(arg(0));
  uint32_t mem = rep(exprs[arg(1)].a);
  const Object& o = objects[mem];
  const Dim d = o.dims[0];
  int64_t lo = std::min(d.left, d.right), hi = std::max(d.left, d.right);
  int64_t start = lo, finish = hi;
  bool hasStart = present(2), hasFinish = present(3);
  if (hasStart && !evalInt(arg(2), start)) return;
  if (hasFinish && !evalInt(arg(3), finish)) return;
  if (hasStart && !hasFinish) finish = start <= hi ? hi : lo;
  if (start < lo || start > hi || finish < lo || finish > hi) {
    runTimeWarning(in.node, "`" + task + "`: the address range [" + std::to_string(start) + ":" + std::to_string(finish) + "] is outside the memory [" +
                                std::to_string(d.left) + ":" + std::to_string(d.right) + "] (IEEE 1364-2005 17.2.8)");
    start = std::clamp(start, lo, hi);
    finish = std::clamp(finish, lo, hi);
  }
  std::ifstream file(fio.resolve(name, true), std::ios::binary);
  if (!file) {
    runTimeWarning(in.node, "`" + task + "`: cannot open `" + name + "`");
    return;
  }
  std::stringstream ss;
  ss << file.rdbuf();
  std::string text = ss.str();
  std::vector<sim::ReadmemItem> items;
  std::string why = sim::parseReadmem(text, hex, o.width, items);
  struct Report {   // a malformed file is reported once the words before the error are loaded
    Rt& s;
    const Instr& in;
    std::string text;
    ~Report() {
      if (!text.empty()) s.runTimeError(in.node, text);
    }
  } report{*this, in, why.empty() ? std::string() : "`" + task + "`: `" + name + "`: " + why};
  bool addressed = false;
  for (const sim::ReadmemItem& it : items) addressed = addressed || it.isAddress;
  int64_t step = start <= finish ? 1 : -1;
  int64_t addr = start, words = 0;
  bool done = false;
  for (const sim::ReadmemItem& it : items) {
    if (it.isAddress) {
      int64_t a = static_cast<int64_t>(it.address);
      if (step > 0 ? (a < start || a > finish) : (a > start || a < finish)) {
        runTimeError(in.node, "`" + task + "`: `" + name + "` line " + std::to_string(it.line) + ": address " + std::to_string(a) + " is outside the range being loaded [" +
                                  std::to_string(start) + ":" + std::to_string(finish) + "] (IEEE 1364-2005 17.2.8)");
        return;
      }
      addr = a;
      done = false;
      continue;
    }
    if (done) {
      ++words;   // counted for the warning below; nothing is written outside the range
      continue;
    }
    int64_t off = d.offset(addr);
    if (off >= 0) {
      uint32_t elem = d.size() - 1 - static_cast<uint32_t>(off);
      uint32_t inner = o.count / d.size();
      if (o.kind == ObjKind::Real) writeReal(mem, elem * inner, lv::toReal(it.value, false));
      else writeBits(mem, elem * inner, 0, it.value, true);
    }
    ++words;
    if (addr == finish) done = true;
    else addr += step;
  }
  int64_t span = (finish >= start ? finish - start : start - finish) + 1;
  if (!addressed && why.empty() && words != span)
    runTimeWarning(in.node, "`" + task + "`: `" + name + "` holds " + std::to_string(words) + " word(s) for the " + std::to_string(span) +
                                " of the address range [" + std::to_string(start) + ":" + std::to_string(finish) + "] (IEEE 1364-2005 17.2.9)");
}

// $fgetc, $ungetc, $fgets, $fscanf, $sscanf, $fread, $ftell, $fseek, $rewind, $feof, $ferror.
Value Rt::fileFunction(const Expr& e) {
  Sys id = static_cast<Sys>(e.a);
  uint32_t n = extra[e.b];
  auto arg = [&](uint32_t i) { return extra[e.b + 1 + i]; };
  auto present = [&](uint32_t i) { return i < n && exprs[arg(i)].op != EOp::Empty; };
  auto integer = [](int64_t v) {
    Value r;
    r.v = LogicVec::fromInt(32, v);
    return r;
  };
  auto intArg = [&](uint32_t i) -> int64_t {
    int64_t v = 0;
    if (!present(i) || !evalInt(arg(i), v)) return 0;
    return v;
  };
  switch (id) {
    case Sys::Fgetc: return integer(present(0) ? fio.getc(fdArg(arg(0))) : -1);
    case Sys::Ungetc:   // 17.2.4.3: EOF on an error, else zero
      return integer(n >= 2 && fio.ungetc(static_cast<int>(intArg(0) & 0xff), fdArg(arg(1))) != sim::FileTable::kEof ? 0 : -1);
    case Sys::Fgets: {
      if (n < 2) return integer(0);
      uint32_t width = exprs[arg(0)].width;
      if (width < 8) return integer(0);   // the target holds no whole character: nothing is read
      std::string s = fio.gets(fdArg(arg(1)), width / 8);
      if (s.empty()) return integer(0);
      Value v;
      v.v = lv::resize(LogicVec::fromString(s), width, false);
      assignToArg(arg(0), v);
      return integer(static_cast<int64_t>(s.size()));
    }
    case Sys::Fscanf:
    case Sys::Sscanf: {
      if (n < 2) return integer(-1);
      // An input string or a format with x or z bits cannot be read: EOF (17.2.4.3).
      for (uint32_t k = id == Sys::Sscanf ? 0 : 1; k < 2; ++k) {
        if (exprs[arg(k)].isReal()) continue;
        Value probe = eval(arg(k));
        if (!probe.isReal && probe.v.hasUnknown()) return integer(-1);
      }
      std::string fmt = stringArg(arg(1));
      std::vector<uint32_t> widths;
      for (uint32_t i = 2; i < n; ++i) widths.push_back(exprs[arg(i)].width);
      std::vector<sim::ScanItem> items;
      int count;
      std::string text;
      if (id == Sys::Sscanf) {
        text = stringArg(arg(0));
        sim::StringSource src(text);
        count = sim::scan(src, fmt, widths, items);
      } else {
        FileSource src(fio, fdArg(arg(0)));
        count = sim::scan(src, fmt, widths, items);
      }
      for (size_t k = 0; k < items.size() && k + 2 < n; ++k) {
        Value v;
        if (items[k].conv == 'm') v.v = LogicVec::fromString(scopes[curScope].path);
        else if (items[k].isReal && items[k].conv == 't') {
          // %t reads a time in the $timeformat units, rounded to its precision, and gives it in
          // the time unit of the module (17.2.4.3, 17.3.2).
          double scale = std::pow(10.0, timeFormatPrecision);
          double r = std::round(items[k].real * scale) / scale;
          uint32_t m = curScope;
          while (scopes[m].kind != ScopeKind::Module && scopes[m].parent != kNone) m = scopes[m].parent;
          v.isReal = true, v.r = r * std::pow(10.0, timeFormatUnit - scopes[m].timeUnit);
        } else if (items[k].isReal) v.isReal = true, v.r = items[k].real;
        else v.v = items[k].value;
        if (!v.isReal && exprs[arg(static_cast<uint32_t>(k) + 2)].isReal()) v = Value{LogicVec(), lv::toReal(v.v, items[k].conv == 'd'), true};
        assignToArg(arg(static_cast<uint32_t>(k) + 2), v);
      }
      return integer(count);
    }
    case Sys::Fread: {
      // $fread(reg or memory, fd [, start [, count]]): big-endian bytes (17.2.4.4).
      if (n < 2) return integer(0);
      uint32_t fd = fdArg(arg(1));
      const Expr& dst = exprs[arg(0)];
      int64_t total = 0;
      auto readWord = [&](uint32_t width, LogicVec& out) -> bool {
        uint32_t bytes = (width + 7) / 8;
        std::vector<uint8_t> buf(bytes);
        size_t got = fio.read(fd, buf.data(), bytes);
        total += static_cast<int64_t>(got);
        if (got < bytes) return false;
        out = LogicVec(width);
        for (uint32_t k = 0; k < bytes; ++k)
          for (uint32_t b = 0; b < 8; ++b) {
            uint32_t bit = (bytes - 1 - k) * 8 + b;
            if (bit < width) out.setBit(bit, (buf[k] >> b & 1) ? Bit::One : Bit::Zero);
          }
        return true;
      };
      if (dst.op == EOp::Read && !objects[dst.a].dims.empty()) {
        uint32_t mem = rep(dst.a);
        const Object& o = objects[mem];
        const Dim d = o.dims[0];
        int64_t lo = std::min(d.left, d.right), hi = std::max(d.left, d.right);
        int64_t start = present(2) ? intArg(2) : lo, count = present(3) ? intArg(3) : hi - start + 1;
        for (int64_t a = start; a <= hi && count > 0; ++a, --count) {
          int64_t off = d.offset(a);
          if (off < 0) continue;
          LogicVec w;
          if (!readWord(o.width, w)) break;
          writeBits(mem, d.size() - 1 - static_cast<uint32_t>(off), 0, w, true);
        }
      } else {
        LogicVec w;
        if (readWord(dst.width, w)) {
          Value v;
          v.v = w;
          assignToArg(arg(0), v);
        }
      }
      return integer(total);
    }
    case Sys::Ftell: return integer(present(0) ? fio.tell(fdArg(arg(0))) : -1);
    case Sys::Fseek: return integer(n >= 3 ? fio.seek(fdArg(arg(0)), intArg(1), static_cast<int>(intArg(2))) : -1);
    case Sys::Rewind: return integer(present(0) ? fio.seek(fdArg(arg(0)), 0, 0) : -1);
    case Sys::Feof: return integer(present(0) && fio.eof(fdArg(arg(0))) ? 1 : 0);
    case Sys::Ferror: {
      std::string msg;
      int code = present(0) ? fio.error(fdArg(arg(0)), msg) : 0;
      if (present(1)) {
        Value v;
        v.v = lv::resize(LogicVec::fromString(msg), std::max<uint32_t>(exprs[arg(1)].width, 8), false);
        assignToArg(arg(1), v);
      }
      return integer(code);
    }
    default: return integer(-1);
  }
}


// ---- from src/run/digital_pla.cpp ----


void Rt::plaTask(const Instr& in) {
  uint32_t idx = in.a - static_cast<uint32_t>(Sys::PlaSyncAndArray);
  uint32_t n = extra[in.b];
  auto arg = [&](uint32_t i) { return extra[in.b + 1 + i]; };
  std::string name(kSysTable[in.a].name);
  if (n != 3 || exprs[arg(0)].op != EOp::Read || objects[exprs[arg(0)].a].dims.size() != 1) {
    runTimeError(in.node, "`" + name + "` takes a memory, the input terms and the output terms (IEEE 1364-2005 17.5.1)");
    return;
  }
  PlaRt p;
  p.mem = rep(exprs[arg(0)].a);
  p.inputs = arg(1);
  p.outputs = arg(2);
  p.gate = static_cast<sim::PlaGate>((idx % 8) / 2);
  p.plane = idx % 2 == 1;
  p.scope = in.scope;
  bool async = idx >= 8;
  if (!async) {
    plaEvaluate(p);
    return;
  }
  // Asynchronous: evaluated now and whenever the inputs or the memory change (17.5.1).
  uint32_t id = static_cast<uint32_t>(plas.size());
  plas.push_back(p);
  std::vector<uint32_t> objs{p.mem};
  collectReads(p.inputs, objs);
  for (uint32_t o : objs) watch(o, Watch{Watch::Pla, id});
  plaEvaluate(plas[id]);
}

void Rt::plaEvaluate(PlaRt& p) {
  p.pending = false;
  uint32_t savedScope = curScope;
  curScope = p.scope;
  const Object& m = objects[p.mem];
  std::vector<LogicVec> rows;
  for (uint32_t e = 0; e < m.count; ++e) rows.push_back(objVal(p.mem, e));
  LogicVec r = sim::evaluatePla(rows, evalVec(p.inputs), p.gate, p.plane);
  Value v;
  v.v = lv::resize(r, exprs[p.outputs].width, false);
  if (r.width() > exprs[p.outputs].width) v.v = lv::select(r, r.width() - exprs[p.outputs].width, exprs[p.outputs].width);   // the first rows
  else if (r.width() < exprs[p.outputs].width) v.v = lv::concat(std::vector<LogicVec>{r, LogicVec::filled(exprs[p.outputs].width - r.width(), Bit::X)});
  assignToArg(p.outputs, v);
  curScope = savedScope;
}

void Rt::queueTask(const Instr& in) {
  Sys id = static_cast<Sys>(in.a);
  uint32_t n = extra[in.b];
  auto arg = [&](uint32_t i) { return extra[in.b + 1 + i]; };
  auto intArg = [&](uint32_t i) -> int32_t {
    int64_t v = 0;
    if (i >= n || !evalInt(arg(i), v)) return 0;
    return static_cast<int32_t>(v);
  };
  auto out = [&](uint32_t i, int64_t v) {
    if (i >= n) return;
    Value val;
    val.v = LogicVec::fromInt(32, v);
    assignToArg(arg(i), val);
  };
  double t = scaledTime(in.scope);
  switch (id) {
    case Sys::QInitialize: out(3, queues.initialize(intArg(0), intArg(1), intArg(2))); return;
    case Sys::QAdd: out(3, queues.add(intArg(0), intArg(1), intArg(2), t)); return;
    case Sys::QRemove: {
      int32_t job = 0, inform = 0;
      sim::QueueSet::Status s = queues.remove(intArg(0), job, inform, t);
      if (s == sim::QueueSet::Ok) out(1, job), out(2, inform);
      out(3, s);
      return;
    }
    case Sys::QExam: {
      double v = 0;
      sim::QueueSet::Status s = queues.exam(intArg(0), intArg(1), t, v);
      if (s == sim::QueueSet::Ok) out(2, static_cast<int64_t>(std::llround(v)));
      out(3, s);
      return;
    }
    default: return;
  }
}


// ---- from src/run/digital_dump.cpp ----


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

void Rt::dumpTask(const Instr& in) {
  Sys id = static_cast<Sys>(in.a);
  uint32_t n = extra[in.b];
  auto arg = [&](uint32_t i) { return extra[in.b + 1 + i]; };
  auto present = [&](uint32_t i) { return i < n && exprs[arg(i)].op != EOp::Empty; };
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
        auto text = img.nodeText.find(node);
        dump.fileText = text != img.nodeText.end() ? text->second : std::string();
      }
      return;
    case Sys::Dumpvars: {
      if (dump.requested && (dump.started || dump.time != now)) {
        runTimeError(in.node, "every `$dumpvars` executes at the same simulation time (IEEE 1364-2005 18.1.2)");
        finished = true;
        return;
      }
      dump.requested = true;
      dump.time = now;
      int64_t levels = 0;
      if (present(0) && !evalInt(arg(0), levels)) levels = 0;
      if (n <= 1) {
        for (uint32_t t : img.topScopes) dump.scopes.emplace_back(t, 0);
        return;
      }
      for (uint32_t i = 1; i < n; ++i) {
        const Expr& e = exprs[arg(i)];
        if (e.op == EOp::Scope) dump.scopes.emplace_back(e.a, levels < 0 ? 0 : levels);
        else if (e.op == EOp::Read) dump.objs.push_back(rep(e.a));
      }
      return;
    }
    case Sys::Dumpoff:
      if (dump.started && !dump.off) {
        vcd.time(now);
        vcd.beginSection("$dumpoff");
        for (const DumpVar& v : dump.vars) vcd.unknown(v.vcd);
        vcd.endSection();
      }
      dump.off = true;
      return;
    case Sys::Dumpon:
      if (dump.started && dump.off) {
        vcd.time(now);
        vcd.beginSection("$dumpon");
        dumpValues(true);
        vcd.endSection();
      }
      dump.off = false;
      return;
    case Sys::Dumpall:
      if (dump.started && !dump.off) {
        vcd.time(now);
        vcd.beginSection("$dumpall");
        dumpValues(true);
        vcd.endSection();
      }
      return;
    case Sys::Dumplimit: {
      int64_t v = 0;
      if (present(0) && evalInt(arg(0), v) && v >= 0) vcd.limit(static_cast<uint64_t>(v)), dump.limit = static_cast<uint64_t>(v);
      return;
    }
    case Sys::Dumpflush:
      vcd.flush();
      return;
    default:
      return;
  }
}

void Rt::dumpValues(bool all) {
  for (DumpVar& v : dump.vars) {
    const Object& o = objects[v.obj];
    if (o.kind == ObjKind::Event) {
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
}

// The header: the selected scopes from the top, each with its variables, then its
// selected child scopes.
void Rt::dumpStart() {
  dump.started = true;
  if (!vcd.open(fio.resolve(dump.file, false))) {
    runTimeWarning(0, "cannot open the dump file `" + dump.file + "`");
    return;
  }
  if (dump.limit) vcd.limit(dump.limit);
  // What is selected: scope -> levels below it still dumped (0: all).
  std::vector<int64_t> want(scopes.size(), -1);   // -1 not selected
  std::vector<uint8_t> wanted(objects.size(), 0);
  auto mark = [&](auto&& self, uint32_t s, int64_t levels) -> void {
    if (want[s] != -1 && (want[s] == 0 || (levels != 0 && want[s] >= levels))) return;
    want[s] = levels;
    for (uint32_t c : scopes[s].children) {
      bool module = scopes[c].kind == ScopeKind::Module;
      if (!module) self(self, c, levels);
      else if (levels == 0) self(self, c, 0);
      else if (levels > 1) self(self, c, levels - 1);
    }
  };
  for (auto& [s, levels] : dump.scopes) mark(mark, s, levels);
  for (uint32_t i = 0; i < objects.size(); ++i)
    if (objects[i].scope < want.size() && want[objects[i].scope] != -1) wanted[i] = 1;
  for (uint32_t o : dump.objs) wanted[o] = 1;
  std::vector<uint8_t> show(scopes.size(), 0);   // a scope with something selected in it or below
  std::vector<std::vector<uint32_t>> vars(scopes.size());
  for (uint32_t i = 0; i < objects.size(); ++i) {
    const Object& o = objects[i];
    if (!wanted[i] || !o.dims.empty() || o.isAuto) continue;
    vars[o.scope].push_back(i);
    for (uint32_t s = o.scope; s != kNone && !show[s]; s = scopes[s].parent) show[s] = 1;
  }
  std::time_t now_ = std::time(nullptr);
  char date[64];
  std::strftime(date, sizeof date, "%a %b %d %H:%M:%S %Y", std::localtime(&now_));
  vcd.header(date, "vamsc $dumpfile(" + (dump.fileText.empty() ? "\"" + dump.file + "\"" : dump.fileText) + ")", unitText(precision));
  auto emit = [&](auto&& self, uint32_t s) -> void {
    const ScopeImg& sc = scopes[s];
    const char* type = sc.kind == ScopeKind::Module ? "module" : sc.kind == ScopeKind::Task ? "task" : sc.kind == ScopeKind::Function ? "function" : sc.kind == ScopeKind::Fork ? "fork" : "begin";
    vcd.scope(type, sc.name);
    for (uint32_t i : vars[s]) {
      const Object& o = objects[i];
      std::string range = o.hasRange ? "[" + std::to_string(o.range.left) + ":" + std::to_string(o.range.right) + "]" : "";
      std::string typeName;
      sim::VcdWriter::Kind k = sim::VcdWriter::Kind::Vector;
      uint32_t width = o.width;
      switch (o.kind) {
        case ObjKind::Net: typeName = netTypeName(o.net); break;
        case ObjKind::Real: typeName = o.var == VarType::Realtime ? "realtime" : "real", k = sim::VcdWriter::Kind::Real, width = 64; break;
        case ObjKind::Event: typeName = "event", k = sim::VcdWriter::Kind::Event, width = 1; break;
        default:
          typeName = o.var == VarType::Integer ? "integer" : o.var == VarType::Time ? "time" : "reg";
          if (o.var != VarType::Reg) range.clear();
          break;
      }
      DumpVar dv;
      dv.obj = rep(i);
      dv.vcd = vcd.var(typeName, width, img.objNames[i], range, k);
      if (o.kind == ObjKind::Event) lv::toUint64(objVal(dv.obj, 0), dv.events);
      dump.vars.push_back(dv);
    }
    for (uint32_t c : sc.children)
      if (show[c]) self(self, c);
    vcd.upscope();
  };
  for (uint32_t t : img.topScopes)
    if (show[t]) emit(emit, t);
  vcd.endDefinitions();
  vcd.time(now);
  vcd.beginSection("$dumpvars");
  dumpValues(true);
  vcd.endSection();
}

// At the end of every time step.
void Rt::dumpStep() {
  if (!dump.requested) return;
  if (!dump.started) {
    dumpStart();
    return;
  }
  if (dump.off || !vcd.isOpen() || vcd.stopped()) return;
  vcd.time(now);
  dumpValues(false);
}


}  // namespace vams::vd
