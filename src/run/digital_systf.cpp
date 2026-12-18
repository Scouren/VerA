// The digital simulator: system tasks and functions (IEEE 1364-2005 clause 17).
// The table is include/vams/defs/digital_systf.def; formatting is sim/logic_format.h and
// the distribution functions are sim/dist.h, both shared with compiled code.
#include <cmath>
#include <cstring>

#include "digital_sim.h"
#include "vams/sim/dist.h"

namespace vams::dig {

namespace {
enum class Sys : uint32_t {
#define DSYS(e, n, k, w, f) e,
#include "vams/defs/digital_systf.def"
#undef DSYS
  Count
};
constexpr bool kKind_T = false, kKind_F = true;
constexpr uint8_t kFlag_S = EF_Signed, kFlag_R = EF_Real | EF_Signed, kFlag_U = 0;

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

const SysInfo kSysTable[] = {
#define DSYS(e, n, k, w, f) {n, kKind_##k, w, kFlag_##f},
#include "vams/defs/digital_systf.def"
#undef DSYS
};
const size_t kNumSys = sizeof(kSysTable) / sizeof(kSysTable[0]);

uint32_t Sim::sysTaskId(std::string_view name) const {
  for (size_t i = 0; i < kNumSys; ++i)
    if (!kSysTable[i].isFunction && kSysTable[i].name == name) return static_cast<uint32_t>(i);
  return kNone32;
}
uint32_t Sim::sysFuncId(std::string_view name) const {
  for (size_t i = 0; i < kNumSys; ++i)
    if (kSysTable[i].isFunction && kSysTable[i].name == name) return static_cast<uint32_t>(i);
  return kNone32;
}

std::string Sim::unescape(std::string_view literal) const { return unescapeVerilogString(literal); }

double Sim::scaledTime(uint32_t scope) const {
  int unit = scope < scopes.size() ? scopes[scope].timeUnit : 0;
  return static_cast<double>(now) * std::pow(10.0, precision - unit);
}

// The characters of an argument that names something: a file, a format, a suffix.
std::string Sim::stringArg(uint32_t expr) {
  const Expr& e = exprs[expr];
  if (e.op == EOp::Empty) return "";
  if (e.isReal()) return "";
  LogicVec v = evalVec(expr);
  std::string all = lv::toChars(v), s;
  for (char c : all)
    if (c != '\0') s += c;
  return s;
}

uint32_t Sim::fdArg(uint32_t expr) {
  int64_t v = 0;
  if (!evalInt(expr, v)) return 0;
  return static_cast<uint32_t>(v);
}

FileState* Sim::fileOf(uint32_t fd) {
  for (FileState& f : files)
    if (f.id == fd && f.f) return &f;
  return nullptr;
}

// 17.2.1: a multichannel descriptor writes to every channel whose bit is set (bit 0 is
// the standard output); a file descriptor (bit 31 set) names one file, 1 and 2 being the
// standard output and error.
void Sim::display(uint32_t fd, const std::string& text) {
  if (fd & 0x80000000u) {
    uint32_t n = fd & 0x7fffffffu;
    if (n == 1) out += text;
    else if (n == 2) std::fwrite(text.data(), 1, text.size(), stderr);
    else if (FileState* f = fileOf(fd)) std::fwrite(text.data(), 1, text.size(), f->f);
    return;
  }
  if (fd & 1u) out += text;
  for (FileState& f : files)
    if (f.isMcd && f.f && (f.id & fd)) std::fwrite(text.data(), 1, text.size(), f.f);
}

void Sim::flushFiles() {
  for (FileState& f : files)
    if (f.f) {
      std::fclose(f.f);
      f.f = nullptr;
    }
  files.clear();
}

// An output argument of a system task or function: a variable, an array element, or a
// bit- or part-select of one.
bool Sim::assignToArg(uint32_t expr, const Value& v) {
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
      Dim d;
      d.left = static_cast<int32_t>(extra[e.c]);
      d.right = static_cast<int32_t>(extra[e.c + 1]);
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
std::string Sim::formatArgs(uint32_t sysId, uint32_t argList, size_t first, uint32_t scope, uint32_t node, bool sformat) {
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
    if (e.op == EOp::Const && (e.flags & EF_String)) {
      std::string all = lv::toChars(consts[e.a]), s;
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
    LogicArg a = LogicArg::vector(held.back().v, e.isSigned(), (e.flags & EF_String) != 0);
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

void Sim::strobe(const Event& ev) {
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
bool Sim::monitorDue(MonitorState& m, std::string& text) {
  uint32_t n = extra[m.args];
  std::vector<Value> cur;
  bool differs = m.first;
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
      if (k >= m.last.size() || m.last[k].isReal != v.isReal || (v.isReal ? m.last[k].r != v.r : !(m.last[k].v == v.v))) differs = true;
    }
    cur.push_back(std::move(v));
  }
  curScope = savedScope;
  if (!differs) return false;
  m.last = std::move(cur);
  m.first = false;
  text = formatArgs(m.sysTask, m.args, m.firstArg, m.scope, m.node);
  return true;
}

void Sim::checkMonitors() {
  std::string text;
  if (monitor.active && monitor.enabled && monitorDue(monitor, text)) display(monitor.fd, text + "\n");
  for (MonitorState& m : fmonitors)
    if (m.active && monitorDue(m, text)) display(m.fd, text + "\n");
}

// ---- system tasks ------------------------------------------------------------------------------------
void Sim::execSysTask(const Instr& in, Thread*) {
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
      if (!monitor.enabled) monitor.first = true;   // displays at the end of this step, changed or not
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
    case Sys::Fclose: {
      if (n == 0) return;
      uint32_t fd = fdArg(arg(0));
      for (FileState& f : files)
        if (f.f && (f.id == fd || (f.isMcd && !(fd & 0x80000000u) && (f.id & fd)))) {
          std::fclose(f.f);
          f.f = nullptr;
        }
      fmonitors.erase(std::remove_if(fmonitors.begin(), fmonitors.end(), [&](const MonitorState& m) { return m.fd == fd; }), fmonitors.end());
      return;
    }
    case Sys::Fflush:
      for (FileState& f : files)
        if (f.f) std::fflush(f.f);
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
      if (present(0) && exprs[arg(0)].op == EOp::Scope) scope = exprs[arg(0)].a;
      while (scopes[scope].kind != ScopeKind::Module && scopes[scope].parent != kNone32) scope = scopes[scope].parent;
      out += "Time scale of (" + scopes[scope].path + ") is " + timeUnitText(scopes[scope].timeUnit) + " / " + timeUnitText(scopes[scope].timePrec) + "\n";
      return;
    }
    case Sys::Readmemb:
    case Sys::Readmemh:
      runTimeError(in.node, "`" + std::string(kSysTable[in.a].name) + "` is not implemented yet");
      finished = true;
      return;
    case Sys::Dumpfile:
    case Sys::Dumpvars:
    case Sys::Dumpoff:
    case Sys::Dumpon:
    case Sys::Dumpall:
    case Sys::Dumplimit:
    case Sys::Dumpflush:
      return;   // value change dumps are not written yet
    default:
      runTimeError(in.node, "`" + std::string(kSysTable[in.a].name) + "` cannot be enabled as a task here");
      return;
  }
}

// ---- system functions ----------------------------------------------------------------------------------
Value Sim::evalSysCall(const Expr& e) {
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
  auto realArg = [&](uint32_t i) -> double {
    if (!present(i)) return 0.0;
    uint32_t x = arg(i);
    return exprs[x].isReal() ? evalReal(x) : lv::toReal(evalVec(x), exprs[x].isSigned());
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
    case Sys::Rtoi: return integer(static_cast<int64_t>(std::trunc(realArg(0))));
    case Sys::Itor: return real(realArg(0));
    case Sys::Realtobits: {
      double d = realArg(0);
      uint64_t bits;
      std::memcpy(&bits, &d, sizeof bits);
      r.v = LogicVec(64, bits);
      return r;
    }
    case Sys::Bitstoreal: {
      uint64_t bits = 0;
      if (present(0) && !exprs[arg(0)].isReal()) {
        LogicVec v = lv::resize(evalVec(arg(0)), 64, false);
        bits = v.a()[0] & ~v.b()[0];
      }
      double d;
      std::memcpy(&d, &bits, sizeof d);
      return real(d);
    }
    case Sys::Signed:
    case Sys::Unsigned:
      if (present(0)) r.v = evalVec(arg(0));
      else r.v = LogicVec::filled(1, Bit::X);
      return r;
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
    case Sys::Clog2: {
      if (!present(0)) return integer(0);
      LogicVec v = exprs[arg(0)].isReal() ? lv::fromReal(evalReal(arg(0)), 64) : evalVec(arg(0));
      if (v.hasUnknown()) {
        r.v = LogicVec::filled(32, Bit::X);
        return r;
      }
      // ceil(log2(v)) of the value read as unsigned: the position above the top bit of v - 1.
      if (v.isZero()) return integer(0);
      LogicVec m = lv::sub(v, LogicVec(v.width(), 1));
      int64_t bits = 0;
      for (uint32_t i = m.width(); i-- > 0;)
        if (m.bit(i) == Bit::One) {
          bits = i + 1;
          break;
        }
      return integer(bits);
    }
    case Sys::Ln: return real(std::log(realArg(0)));
    case Sys::Log10: return real(std::log10(realArg(0)));
    case Sys::Exp: return real(std::exp(realArg(0)));
    case Sys::Sqrt: return real(std::sqrt(realArg(0)));
    case Sys::Pow: return real(std::pow(realArg(0), realArg(1)));
    case Sys::Floor: return real(std::floor(realArg(0)));
    case Sys::Ceil: return real(std::ceil(realArg(0)));
    case Sys::Sin: return real(std::sin(realArg(0)));
    case Sys::Cos: return real(std::cos(realArg(0)));
    case Sys::Tan: return real(std::tan(realArg(0)));
    case Sys::Asin: return real(std::asin(realArg(0)));
    case Sys::Acos: return real(std::acos(realArg(0)));
    case Sys::Atan: return real(std::atan(realArg(0)));
    case Sys::Atan2: return real(std::atan2(realArg(0), realArg(1)));
    case Sys::Hypot: return real(std::hypot(realArg(0), realArg(1)));
    case Sys::Sinh: return real(std::sinh(realArg(0)));
    case Sys::Cosh: return real(std::cosh(realArg(0)));
    case Sys::Tanh: return real(std::tanh(realArg(0)));
    case Sys::Asinh: return real(std::asinh(realArg(0)));
    case Sys::Acosh: return real(std::acosh(realArg(0)));
    case Sys::Atanh: return real(std::atanh(realArg(0)));
    case Sys::Fopen: {
      // 17.2.1: one argument opens a multichannel descriptor (the lowest free bit from 1);
      // with a type argument, a file descriptor (bit 31 set).
      if (!present(0)) return integer(0);
      std::string name = stringArg(arg(0));
      std::string mode = present(1) ? stringArg(arg(1)) : std::string();
      bool forRead = !mode.empty() && mode[0] == 'r';
      std::string path = name;
      if (!name.empty() && name[0] != '/') {
        if (!options.workDir.empty()) path = options.workDir + "/" + name;
        if (forRead) {
          FILE* probe = std::fopen(path.c_str(), "rb");
          if (probe) std::fclose(probe);
          else if (!options.sourceDir.empty()) path = options.sourceDir + "/" + name;
        }
      }
      FileState f;
      f.name = name;
      if (!present(1)) {
        uint32_t used = 1;
        for (const FileState& o : files)
          if (o.isMcd && o.f) used |= o.id;
        uint32_t bit = 1;
        while (bit < 31 && (used & (1u << bit))) ++bit;
        if (bit >= 31) return integer(0);
        f.isMcd = true;
        f.id = 1u << bit;
        f.f = std::fopen(path.c_str(), "w");
      } else {
        f.id = 0x80000000u | nextFd++;
        f.f = std::fopen(path.c_str(), mode.c_str());
      }
      if (!f.f) return integer(0);
      uint32_t fd = f.id;
      files.push_back(std::move(f));
      r.v = LogicVec(32, fd);
      return r;
    }
    case Sys::TestPlusargs: {
      std::string want = present(0) ? stringArg(arg(0)) : std::string();
      for (const std::string& p : options.plusargs)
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
      for (const std::string& p : options.plusargs) {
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
      runTimeError(e.node, "`" + std::string(kSysTable[e.a].name) + "` is not implemented yet");
      finished = true;
      return integer(-1);
    default:
      // A task's enumerator cannot reach here: bindSysCall only binds functions.
      r.v = LogicVec::filled(std::max<uint32_t>(e.width, 1), Bit::X);
      return r;
  }
}

}  // namespace vams::dig
