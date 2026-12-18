// The digital simulator: value change dumps (IEEE 1364-2005 clause 18.1). The file format
// is sim/vcd.h; this selects the variables, writes the header at the end of the time step
// of the first $dumpvars (18.1.3), and the changes at the end of every later step.
#include <ctime>

#include "digital_sim.h"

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

void Sim::dumpTask(const Instr& in) {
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
        dump.fileText.clear();
        for (uint32_t t = ast.firstToken(NodeId(node)); t <= ast.lastToken(NodeId(node)); ++t) dump.fileText += tokText(t);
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
        for (uint32_t t : topScopes) dump.scopes.emplace_back(t, 0);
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

void Sim::dumpValues(bool all) {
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
void Sim::dumpStart() {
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
    for (uint32_t s = o.scope; s != kNone32 && !show[s]; s = scopes[s].parent) show[s] = 1;
  }
  std::time_t now_ = std::time(nullptr);
  char date[64];
  std::strftime(date, sizeof date, "%a %b %d %H:%M:%S %Y", std::localtime(&now_));
  vcd.header(date, "vamsc $dumpfile(" + (dump.fileText.empty() ? "\"" + dump.file + "\"" : dump.fileText) + ")", unitText(precision));
  auto emit = [&](auto&& self, uint32_t s) -> void {
    const Scope& sc = scopes[s];
    const char* type = sc.kind == ScopeKind::Module ? "module" : sc.kind == ScopeKind::Task ? "task" : sc.kind == ScopeKind::Function ? "function" : sc.kind == ScopeKind::Fork ? "fork" : "begin";
    vcd.scope(type, symText(sc.name));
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
      dv.vcd = vcd.var(typeName, width, symText(o.name), range, k);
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
  vcd.time(now);
  vcd.beginSection("$dumpvars");
  dumpValues(true);
  vcd.endSection();
}

// At the end of every time step.
void Sim::dumpStep() {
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
