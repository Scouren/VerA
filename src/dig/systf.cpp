// The digital simulator: system tasks and functions (IEEE 1364-2005 clause 17), but for those that print (display.cpp).
// The table is include/vams/defs/digital_systf.def (elab/systf.h); the distribution functions are sim/dist.h, shared
// with compiled code.
#include <cmath>
#include <cstring>

#include "vams/sim/scan.h"
#include "vams/dig/kernel.h"
#include "vams/sim/dist.h"

namespace vams::dig {

std::string unitText(int exponent) {
  static const char* const kUnits[] = {"s", "ms", "us", "ns", "ps", "fs"};
  int group = exponent > 0 ? 0 : (-exponent + 2) / 3;
  if (group > 5) group = 5;
  int rest = exponent + group * 3;  // 0, 1 or 2
  std::string s = rest <= 0 ? "1" : rest == 1 ? "10" : "100";
  return s + kUnits[group];
}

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
  if (!evalInt(expr, v)) return 0;
  return static_cast<uint32_t>(v);
}

// $finish and $stop (17.4), and the VPI's vpiFinish and vpiStop (27.3). A batch run has nobody
// to hand control to: `$stop` ends it like `$finish`. Table 17-12: with a level other than 0 the
// simulation time and the location, on standard error.
void Kernel::endRun(int32_t level, bool stop, uint32_t scope) {
  finished = stop ? 2 : 1;
  if (stop && vpiOn) vpiStopped();
  if (vamsFormats || level == 0) return;
  char t[64];
  std::snprintf(t, sizeof t, "%.15g", static_cast<double>(now) * std::pow(10.0, precision - scopes[scope].timeUnit));
  std::string unit = unitText(scopes[scope].timeUnit);  // `10ns`: the time counts tens of them
  endText = std::string(stop ? "$stop" : "$finish") + " in " + scopes[scope].path + " at time " + t + " (time unit " +
            unit + ")\n";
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
      writeBits(rep(objId), elem, 0, LogicVec(32, stringId(s)));
      return;
    }
    LogicVec bits = v.isReal ? lv::fromReal(v.r, width) : lv::resize(v.v, width, false);
    writeBits(rep(objId), elem, lo, bits);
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
    case EOp::Concat: {  // the output terms of a logic array (17.5.1), the most significant first
      const LogicVec bits = lv::resize(v.isReal ? lv::fromReal(v.r, e.width) : v.v, e.width, false);
      bool all = true;
      for (uint32_t i = 0, below = e.width; i < extra[e.a]; ++i) {
        const uint32_t part = extra[e.a + 1 + i];
        below -= exprs[part].width;
        Value one;
        one.v = lv::select(bits, below, exprs[part].width);
        all = assignToArg(part, one) && all;
      }
      return all;
    }
    default: return false;
  }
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

  if (displayTask(in)) return;
  switch (id) {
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
      fio.write(1, "Time scale of (" + name + ") is " + unitText(scopes[scope].timeUnit) + " / " +
                       unitText(scopes[scope].timePrec) + "\n");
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
