// The digital simulator: the tasks that print (IEEE 1364-2005 17.1, 17.2.2, 17.2.3). $display and $write print when they are
// executed, $strobe and $monitor at the end of the time step, $swrite and $sformat into a variable.
//
// A call is read once, at its first execution (ShownCall): its operands, and the pieces of its line (sim/logic_format.h). To
// print it, the operands are evaluated onto a stack, because one may call a function that prints too, and the line is
// made in one text that keeps its room. A compiled program may bring the values with it (Kernel::Given).
#include <algorithm>
#include <utility>

#include "vams/dig/kernel.h"

namespace vams::dig {

struct DisplayKind {  // which one of the family
  enum Mode : uint8_t { Display, Write, Strobe, Monitor, Swrite, Sformat } mode;
  bool file;  // the first argument is a file descriptor
  char radix;
  uint32_t first() const { return file || mode >= Swrite ? 1 : 0; }  // the argument that the line begins with
  bool wholeLine() const { return mode != Write && mode < Swrite; }
};

namespace {
bool displayKind(Sys id, DisplayKind& k) {
#define FAMILY(Base, mode, file)                                                 \
  case Sys::Base: k = DisplayKind{DisplayKind::mode, file, 'd'}; return true;    \
  case Sys::Base##b: k = DisplayKind{DisplayKind::mode, file, 'b'}; return true; \
  case Sys::Base##o: k = DisplayKind{DisplayKind::mode, file, 'o'}; return true; \
  case Sys::Base##h: k = DisplayKind{DisplayKind::mode, file, 'h'}; return true;
  switch (id) {
    FAMILY(Display, Display, false)
    FAMILY(Write, Write, false)
    FAMILY(Strobe, Strobe, false)
    FAMILY(Monitor, Monitor, false)
    FAMILY(Fdisplay, Display, true)
    FAMILY(Fwrite, Write, true)
    FAMILY(Fstrobe, Strobe, true)
    FAMILY(Fmonitor, Monitor, true)
    FAMILY(Swrite, Swrite, false)
    case Sys::Sformat: k = DisplayKind{DisplayKind::Sformat, false, 'd'}; return true;
    default: return false;
  }
#undef FAMILY
}

std::string withoutNuls(const LogicVec& v) {
  std::string s = lv::toChars(v);
  std::erase(s, '\0');
  return s;
}

}  // namespace

// ---- to read a call -------------------------------------------------------------------------------------
// What does not depend on the values: the operands, what they are, and the names. (Copies: a function that is called while
// the design is elaborated prints too, and the tables still grow then.)
void Kernel::readCall(ShownCall& s, const DisplayCall& c, const DisplayKind& k) {
  const Scope& scope = scopes[c.scope];
  if (scope.module < scopes.size()) {
    const Scope& module = scopes[scope.module];
    s.libraryCell = std::string(symText(module.library)) + "." + std::string(symText(module.moduleName));
  }
  s.hierName = scope.path;
  s.context.radix = k.radix;
  s.context.hierName = s.hierName;
  s.context.libraryCell = s.libraryCell;
  s.context.engineering = vamsFormats;
  s.context.timeUnit = scope.timeUnit;
  s.context.precision = precision;
  uint32_t first = k.first();
  const uint32_t n = extra[c.args];
  if (k.mode == DisplayKind::Sformat && first < n) {  // this argument is the format, whatever it is (17.2.3)
    s.format = extra[c.args + 1 + first++];
    s.sameFormat = exprs[s.format].op == EOp::Const && !(exprs[s.format].flags & EF_StrId);
  }
  // (nothing moves: LogicArg points there)
  s.args.reserve(n), s.operands.reserve(n), s.literals.reserve(2 * size_t(n)), s.constants.reserve(n);
  for (uint32_t i = first; i < n; ++i) readOperand(s, extra[c.args + 1 + i], i);
}

// Argument number `i` of the task: text, a constant, or something to evaluate each time.
void Kernel::readOperand(ShownCall& s, uint32_t x, uint32_t i) {
  using Operand = ShownCall::Operand;
  const Expr& e = exprs[x];
  LogicArg& a = s.args.emplace_back();
  if (e.op == EOp::Empty) return;
  if (e.op == EOp::Scope) {
    a = LogicArg::literal(s.literals.emplace_back(scopes[e.a].path));
    a.verbatim = true;
    return;
  }
  if (e.op == EOp::Const && !(e.flags & EF_StrId)) {
    if ((e.flags & EF_String) && e.node && isStringLiteral(e.node))  // a parameter that holds one is a number (17.1.1)
    {
      const std::string& whole = s.literals.emplace_back(lv::toChars(consts[e.a]));
      a = LogicArg::literal(whole);
      if (whole.contains('\0')) a.whole = whole, a.text = s.literals.emplace_back(withoutNuls(consts[e.a]));
    } else
      a = LogicArg::vector(s.constants.emplace_back(consts[e.a]), e.isSigned()), a.constant = true;
    return;
  }
  Operand::How how = Operand::Vector;
  a.kind = LogicArg::Vector, a.isSigned = e.isSigned(), a.width = e.width;
  if (e.flags & EF_StrId)
    how = Operand::String, a.kind = LogicArg::Literal, a.verbatim = true;
  else if (e.isReal())
    how = Operand::Real, a.kind = LogicArg::Real;
  else if (e.op == EOp::Read && objects[e.a].kind != ObjKind::Real)
    how = Operand::Object;
  s.operands.push_back({x, i, static_cast<uint32_t>(s.args.size() - 1), how});
  (i < 64 ? s.wanted : s.wantedLate) |= uint64_t(1) << i % 64;
}

// ---- to print it ------------------------------------------------------------------------------------------
// The values of the operands that the program has not `given`, from shownValues_[base] on.
void Kernel::evalOperands(const ShownCall& s, const Given& given, size_t base) {
  using Operand = ShownCall::Operand;
  for (size_t k = 0; k < s.operands.size(); ++k) {
    const Operand o = s.operands[k];
    if (given.has(o.argument)) continue;
    if (o.how == Operand::Object) {
      shownValues_[base + k].v = objVal(rep(exprs[o.expr].a), 0);
      continue;
    }
    Value v;  // (the stack may move meanwhile)
    if (o.how == Operand::Real)
      v.r = evalReal(o.expr);
    else
      v.v = evalVec(o.expr);  // (of a string: its number)
    shownValues_[base + k] = std::move(v);
  }
}

void Kernel::fillArguments(ShownCall& s, Given given, size_t base) {
  for (size_t k = 0; k < s.operands.size(); ++k) {
    const ShownCall::Operand& o = s.operands[k];
    LogicArg& a = s.args[o.shown];
    if (const uint64_t* planes = given.take(o.argument, a.width)) {
      a.a = planes, a.b = planes + (a.width + 63) / 64;
      continue;
    }
    const Value& v = shownValues_[base + k];
    if (o.how == ShownCall::Operand::Real)
      a.real = v.r;
    else if (o.how == ShownCall::Operand::String)
      a.text = stringOf(static_cast<uint32_t>(v.v.b()[0] ? 0 : v.v.a()[0]));
    else
      a.width = v.v.width(), a.a = v.v.a(), a.b = v.v.b();
  }
}

// What of the arguments and the context only %v and %t look at.
void Kernel::fillSeldom(ShownCall& s) {
  if (s.line.strengths)
    for (const ShownCall::Operand& o : s.operands)
      if (LogicArg& a = s.args[o.shown]; a.kind == LogicArg::Vector && a.width == 1)
        a.strength = netBitStrength(o.expr);
  if (s.line.times) {
    s.context.timeFormatSet = timeFormatUnit != 127;
    s.context.tfUnit = timeFormatUnit, s.context.tfPrecision = timeFormatPrecision, s.context.tfWidth = timeFormatWidth;
    s.context.tfSuffix = timeFormatSuffix;
  }
}

// The line of a call for the values that its operands have now; it stays until the next one is made.
std::string_view Kernel::displayText(const DisplayCall& c, const DisplayKind& k) {
  const auto [at, isNew] = shown_.try_emplace(uint64_t(c.scope) << 32 | c.args);
  ShownCall& s = at->second;
  if (isNew) readCall(s, c, k);
  const Given given = std::exchange(given_, {});
  const uint32_t savedScope = std::exchange(curScope, c.scope);
  const bool read = !s.made || (s.format != kNone32 && !s.sameFormat);
  const std::string format = read && s.format != kNone32 ? stringArg(s.format) : std::string();
  const size_t base = shownTop_;
  if ((s.wanted & ~given.which) | s.wantedLate) {
    shownTop_ += s.operands.size();
    if (shownValues_.size() < shownTop_) shownValues_.resize(shownTop_);
    evalOperands(s, given, base);
    shownTop_ = base;
  }
  fillArguments(s, given, base);
  if (read) {
    s.line = s.format == kNone32 ? LogicFormat::ofDisplay(s.args, s.context)
                                 : LogicFormat::ofString(format, s.args, s.context);
    if (k.wholeLine()) s.line.text("\n");
    s.made = true;
  }
  if (s.line.strengths || s.line.times) fillSeldom(s);
  curScope = savedScope;
  shownText_.clear();
  s.line.append(s.args, s.context, shownText_);
  for (const std::string& i : s.line.issues) runTimeWarning(c.node, i);
  return shownText_.view();
}

// ---- the tasks ----------------------------------------------------------------------------------------------
// False: `in` is another task.
bool Kernel::displayTask(const Instr& in) {
  DisplayKind k{};
  if (!displayKind(static_cast<Sys>(in.a), k)) return false;
  const DisplayCall c{in.a, in.b, in.scope, in.node};
  const uint32_t n = extra[in.b];
  uint32_t fd = 1;
  if (k.file) {
    if (n == 0) {
      runTimeWarning(in.node, "the task needs a file descriptor as its first argument (IEEE 1364-2005 17.2.2)");
      return true;
    }
    if (const uint64_t* v = given_.take(0, exprs[extra[in.b + 1]].width))
      fd = v[1] ? 0 : static_cast<uint32_t>(v[0]);
    else
      fd = fdArg(extra[in.b + 1]);
  }
  switch (k.mode) {
    case DisplayKind::Display:
    case DisplayKind::Write: fio.write(fd, displayText(c, k)); break;
    case DisplayKind::Strobe: {
      schedule(now, {.kind = Event::Strobe, .a = in.a, .b = in.b, .lo = static_cast<int32_t>(in.scope), .x = in.node},
               sim::Region::Postponed);
      break;
    }
    case DisplayKind::Monitor: startMonitor(c, k.file, fd); break;
    case DisplayKind::Swrite:
    case DisplayKind::Sformat: {  // the first argument receives the text
      if (n < (k.mode == DisplayKind::Sformat ? 2u : 1u)) break;
      Value v;
      v.v = LogicVec::fromString(displayText(c, k));
      if (!assignToArg(extra[in.b + 1], v))
        runTimeError(in.node, "the first argument of " +
                                  std::string(k.mode == DisplayKind::Sformat ? "`$sformat`" : "the task") +
                                  " must be a variable (IEEE 1364-2005 17.2.3)");
      break;
    }
  }
  return true;
}

void Kernel::strobe(const Event& ev) {
  const DisplayCall c{ev.a, ev.b, static_cast<uint32_t>(ev.lo), static_cast<uint32_t>(ev.x)};
  DisplayKind k{};
  if (!displayKind(static_cast<Sys>(c.task), k) || (k.file && extra[c.args] == 0)) return;
  const uint32_t fd = k.file ? fdArg(extra[c.args + 1]) : 1;
  fio.write(fd, displayText(c, k));
}

void Kernel::startMonitor(const DisplayCall& c, bool file, uint32_t fd) {
  MonitorState m;
  m.active = true;
  m.call = c;
  m.firstArg = file ? 1 : 0;
  m.fd = fd;
  m.serial = ++monitorSerial;
  std::vector<uint32_t> objs;
  for (uint32_t i = m.firstArg; i < extra[c.args]; ++i) collectReads(extra[c.args + 1 + i], objs);
  std::sort(objs.begin(), objs.end());
  objs.erase(std::unique(objs.begin(), objs.end()), objs.end());
  const uint32_t which = file ? static_cast<uint32_t>(fmonitors.size()) + 1 : 0;
  for (uint32_t o : objs) watch(o, Watch{Watch::Monitor, which, m.serial});
  if (file) {
    fmonitors.push_back(std::move(m));
  } else {
    m.enabled = monitor.enabled;
    monitor = std::move(m);
  }
}

// 17.1.3: a monitor displays at the end of a time step in which one of its arguments,
// other than $time, $stime and $realtime, changed value. True: one is not as in m.seen, which has the values now.
bool Kernel::monitorValues(MonitorState& m) {
  bool differs = false;
  const uint32_t savedScope = std::exchange(curScope, m.call.scope);
  size_t k = 0;
  for (uint32_t i = m.firstArg; i < extra[m.call.args]; ++i) {
    const uint32_t x = extra[m.call.args + 1 + i];
    const Expr e = exprs[x];
    if (e.op == EOp::Empty || e.op == EOp::Scope || e.op == EOp::Const || e.op == EOp::RealConst) continue;
    const Sys fn = e.op == EOp::SysCall ? static_cast<Sys>(e.a) : Sys::Display;
    if (fn == Sys::Time || fn == Sys::Stime || fn == Sys::Realtime) continue;
    Value v = eval(x);
    if (k == m.seen.size())
      m.seen.push_back(std::move(v)), differs = true;
    else if (!(m.seen[k] == v))
      m.seen[k] = std::move(v), differs = true;
    ++k;
  }
  curScope = savedScope;
  return differs;
}

// An object a monitor reads changed: 17.1.3 displays when an argument changes value, so a
// change that is undone within the same time step still counts.
void Kernel::monitorTouched(uint32_t which, uint32_t serial) {
  MonitorState* m = which == 0 ? &monitor : which - 1 < fmonitors.size() ? &fmonitors[which - 1] : nullptr;
  if (m && m->active && m->serial == serial && monitorValues(*m)) m->changed = true;
}

void Kernel::showMonitor(MonitorState& m) {
  if (!m.active || !m.enabled) return;
  const bool differs = monitorValues(m);
  if (differs || m.first || m.changed) {
    m.changed = m.first = false;
    DisplayKind k{};
    displayKind(static_cast<Sys>(m.call.task), k);
    fio.write(m.fd, displayText(m.call, k));
  }
}

void Kernel::checkMonitors() {
  dumpStep();
  dumpPortsStep();
  showMonitor(monitor);
  for (MonitorState& m : fmonitors) showMonitor(m);
}

}  // namespace vams::dig
