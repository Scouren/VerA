// The digital simulator: value change dumps (IEEE 1364-2005 clause 18.1). The file format
// is dig/vcd.h; this selects the variables, writes the header at the end of the time step
// of the first $dumpvars (18.1.3), and has the changes written at the end of every later step
// (dump_values.cpp).
#include <algorithm>

#include "vams/dig/kernel.h"

namespace vams::dig {

namespace {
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
    for (uint32_t i = 0; i < dump.vars.size(); ++i) vcd.unknown(i);
  else
    dumpValues(true, std::string_view(keyword) != "$dumpall");
  vcd.endSection();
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
  const std::string path = fio.resolve(dump.file, false);
  fio.wrote(path, true);
  if (!vcd.open(path)) {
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
  vcd.header("vera $dumpfile(" + (dump.fileText.empty() ? "\"" + dump.file + "\"" : dump.fileText) + ")",
             unitText(precision));
  std::vector<uint32_t> codeOf(
      objects.size(), VcdWriter::kNew);  // per net or variable: a port collapsed onto it (12.3.10) has its code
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
      VcdWriter::Kind k = VcdWriter::Kind::Vector;
      uint32_t width = o.width;
      switch (o.kind) {
        case ObjKind::Net: typeName = netTypeName(o.net); break;
        case ObjKind::Real:
          typeName = o.var == VarType::Realtime ? "realtime" : "real", k = VcdWriter::Kind::Real, width = 64;
          break;
        case ObjKind::Event: typeName = "event", k = VcdWriter::Kind::Event, width = 1; break;
        default:
          typeName = o.var == VarType::Integer ? "integer" : o.var == VarType::Time ? "time" : "reg";
          if (o.var != VarType::Reg) range.clear();
          break;
      }
      DumpVar dv;
      dv.obj = rep(i);
      while (same[dv.obj] != kNone32) dv.obj = same[dv.obj];
      const uint32_t as = codeOf[dv.obj];
      codeOf[dv.obj] = vcd.var(typeName, width, symText(o.name), range, k, as);  // (the next place in dump.vars)
      if (as != VcdWriter::kNew) continue;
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
  startDumpWatch();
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

}  // namespace vams::dig
