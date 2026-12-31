// What of a module is live, and its text. Everything is appended to one buffer; a name is
// written where it is used, never built.
#include <charconv>

#include "gen.h"

namespace vams::rtlil {

namespace {
void number(std::string& out, int64_t v) {
  char buf[24];
  out.append(buf, std::to_chars(buf, buf + sizeof buf, v).ptr);
}
struct CellText {
  const char* type;
  enum Kind : uint8_t { Unary, Binary, Mux, Other, Memory, Register } kind;
};
constexpr CellText kCells[] = {
    {"$not", CellText::Unary},       {"$neg", CellText::Unary},        {"$reduce_and", CellText::Unary},
    {"$reduce_or", CellText::Unary}, {"$reduce_xor", CellText::Unary}, {"$reduce_bool", CellText::Unary},
    {"$and", CellText::Binary},      {"$or", CellText::Binary},        {"$xor", CellText::Binary},
    {"$xnor", CellText::Binary},     {"$add", CellText::Binary},       {"$sub", CellText::Binary},
    {"$mul", CellText::Binary},      {"$div", CellText::Binary},       {"$mod", CellText::Binary},
    {"$pow", CellText::Binary},      {"$lt", CellText::Binary},        {"$le", CellText::Binary},
    {"$eq", CellText::Binary},       {"$ne", CellText::Binary},        {"$eqx", CellText::Binary},
    {"$nex", CellText::Binary},      {"$ge", CellText::Binary},        {"$gt", CellText::Binary},
    {"$shl", CellText::Binary},      {"$shr", CellText::Binary},       {"$sshr", CellText::Binary},
    {"$shiftx", CellText::Binary},   {"$mux", CellText::Mux},          {"$pmux", CellText::Mux},
    {"$lut", CellText::Other},       {"$memrd", CellText::Memory},     {"$tribuf", CellText::Other},
    {"$dff", CellText::Register},    {"$sdff", CellText::Register},    {"$adff", CellText::Register},
    {"$aldff", CellText::Register},  {"$dffsr", CellText::Register},   {"$dlatch", CellText::Register},
    {"$memwr", CellText::Memory},
};
static_assert(sizeof kCells / sizeof *kCells == static_cast<size_t>(Op::Memwr) + 1);
bool hasEnable(const Cell& c) {
  return c.op >= Op::Dff && c.op <= Op::Dffsr && c.in[2].width;
}

void parameter(std::string& out, const char* name, int64_t v) {
  out += "    parameter \\";
  out += name;
  out += ' ';
  number(out, v);
  out += '\n';
}
void constant(std::string& out, const LogicVec& v) {
  int64_t small = 0;
  if (v.width() == 32 && lv::toInt64(v, true, small) && small >= 0) return number(out, small);
  number(out, v.width());
  out += '\'';
  for (uint32_t i = v.width(); i-- > 0;) out += bitChar(v.bit(i));
}
}  // namespace

void quoted(std::string& out, std::string_view s) {
  out += '"';
  for (char c : s) {
    if (c == '\n')
      out += "\\n";
    else if (c == '\t')
      out += "\\t";
    else if (c == '"' || c == '\\')
      out += '\\', out += c;
    else if (static_cast<unsigned char>(c) < 32) {
      const char digits[] = {'\\', char('0' + ((c >> 6) & 7)), char('0' + ((c >> 3) & 7)), char('0' + (c & 7))};
      out.append(digits, 4);
    } else
      out += c;
  }
  out += '"';
}

// ---- live -------------------------------------------------------------------------------------
bool ModuleGen::droppable(uint32_t obj) const {
  const Decl& o = decl(obj);
  if (o.kind != ObjKind::Var || directPort.count(obj) || D.attributes.count(o.node)) return false;
  if (o.var != elab::VarType::Reg || sim.scopes[o.scope].kind == elab::ScopeKind::Block) return true;
  const Obj& x = objs[objIndex.at(obj)];
  for (uint32_t d : x.drivers)
    if (drivers_[d].kind == Driver::Latch) return true;  // a temporary not assigned on every path
  return false;
}

void ModuleGen::markSig(Sig s) {
  for (uint32_t i = 0; i < s.n; ++i) {
    const Chunk c = net.chunks[s.at + i];
    if (c.wire == kConstWire) continue;
    const Wire& w = net.wires[c.wire];
    if (w.cell != kNone32) {
      if (!net.cells[w.cell].live) net.cells[w.cell].live = true, pendingCells.push_back(w.cell);
    } else if (w.obj != kNone32) {
      if (reached.insert(w.obj).second) reach(w.obj);
    } else if (looseSeen.insert(c.wire).second) {
      looseWires.push_back(c.wire);
    }
  }
}

void ModuleGen::reach(uint32_t obj) {  // something needs its value: so do its drivers
  if (isLocal(obj)) {
    const uint32_t r = sim.scopes[decl(obj).scope].routine;
    if (!sim.routines[r].automatic)
      mismatch(decl(obj).node, "`" + std::string(sim.symText(decl(obj).name)) + "` of `" +
                                   std::string(sim.symText(sim.routines[r].name)) +
                                   "` is read on a path that has not assigned it: a simulation reads what the call "
                                   "before left there, in the netlist it is any value");
    return;
  }
  for (uint32_t d : ob(obj).drivers)
    if (const uint32_t c = drivers_[d].cell; c != kNone32 && !net.cells[c].live)
      net.cells[c].live = true, pendingCells.push_back(c);
  if (auto it = connectsOf.find(obj); it != connectsOf.end())
    for (uint32_t c : it->second) markSig(connects[c].rhs);
}

void ModuleGen::markPending() {
  while (!pendingCells.empty()) {
    const Cell c = net.cells[pendingCells.back()];
    pendingCells.pop_back();
    if (c.op == Op::Memrd || c.op == Op::Memwr) liveMemories.insert(c.aux);
    for (const Sig& s : c.in)
      if (s.width) markSig(s);
  }
}

void ModuleGen::markLive() {
  net.parallelChoices();
  for (uint32_t i = 0; i < connects.size(); ++i)
    if (connects[i].obj != kNone32) connectsOf[connects[i].obj].push_back(i);
  for (const Connect& c : connects)
    if (c.obj == kNone32) markSig(c.lhs), markSig(c.rhs);
  for (uint32_t i = D.objectsAt[M]; i < D.objectsAt[M + 1]; ++i) {
    const uint32_t obj = D.objects[i];
    const Decl& o = decl(obj);
    if (o.kind == ObjKind::Real || o.kind == ObjKind::Event || ob(obj).memory) continue;
    if (!droppable(obj) && reached.insert(obj).second) reach(obj);
  }
  for (const Instance& i : instances)
    for (const auto& [name, s] : i.ports) markSig(s);
  for (uint32_t i = 0; i < net.cells.size(); ++i)
    if (Op o = net.cells[i].op; o == Op::Memwr || o == Op::Tribuf) net.cells[i].live = true, pendingCells.push_back(i);
  markPending();
  std::unordered_set<uint32_t> told;
  for (uint32_t i = D.objectsAt[M]; i < D.objectsAt[M + 1]; ++i) {
    const uint32_t obj = D.objects[i];
    auto it = objIndex.find(obj);
    if (it == objIndex.end()) continue;
    Obj& x = objs[it->second];
    x.omitted = !x.memory && !reached.count(obj);
    for (uint32_t d : x.drivers) {
      if (drivers_[d].kind != Driver::Latch || x.omitted || !told.insert(obj).second) continue;
      if (sim.kind(drivers_[d].node) == NodeKind::AlwaysBlock)
        sim.err(DiagId::SynthLatch, drivers_[d].node).arg(nameOf(obj));
    }
  }
  // A cell whose output is all that drives a signal of the source writes to it directly.
  for (Connect& c : connects) {
    if (c.obj != kNone32 && !reached.count(c.obj)) {
      c.lhs.width = 0;
      continue;
    }
    if (c.lhs.n != 1 || c.rhs.n != 1) continue;
    const Chunk to = net.of(c.lhs)[0], from = net.of(c.rhs)[0];
    if (from.wire == kConstWire || net.wires[from.wire].cell == kNone32) continue;
    Wire& w = net.wires[from.wire];
    if (w.width != from.width || w.aliasWire != kNone32) continue;
    w.aliasWire = to.wire, w.aliasLo = to.lo;
    c.lhs.width = 0;
  }
}

// ---- signals ----------------------------------------------------------------------------------
std::string ModuleGen::textName(uint32_t obj) const {
  const auto it = renamed.find(obj);
  return it == renamed.end() ? nameOf(obj) : it->second;
}

void ModuleGen::elementName(std::string& out, uint32_t obj, uint32_t elem) const {
  const Decl& o = decl(obj);
  if (renamed.contains(obj)) {
    out += renamed.at(obj);
  } else {
    if (o.scope != M)
      out.append(sim.scopes[o.scope].path, sim.scopes[M].path.size() + 1, std::string::npos), out += '.';
    out += sim.symText(o.name);
  }
  uint32_t stride = o.count;
  for (const Dim& d : o.dims) {
    stride /= d.size();
    out += '[';
    number(out, std::min(d.left, d.right) + int64_t(elem / stride));
    out += ']';
    elem %= stride;
  }
}

void ModuleGen::writeChunk(std::string& out, Chunk c) {
  if (c.wire != kConstWire && net.wires[c.wire].aliasWire != kNone32) {
    c.lo += net.wires[c.wire].aliasLo;
    c.wire = net.wires[c.wire].aliasWire;
  }
  if (c.wire == kConstWire || net.wires[c.wire].stale) {
    number(out, c.width);
    out += '\'';
    const size_t at = out.size();
    out.resize(at + c.width, 'x');
    if (c.wire == kConstWire)
      for (uint32_t i = 0; i < c.width; ++i) out[at + c.width - 1 - i] = net.bits[c.lo + i];
    return;
  }
  const Wire& w = net.wires[c.wire];
  if (w.cell != kNone32) {
    out += kCells[static_cast<size_t>(net.cells[w.cell].op)].type;
    out += '$';
    number(out, cellNumber[w.cell]);
    out += "_Y";
  } else if (w.obj != kNone32) {
    out += '\\';
    elementName(out, w.obj, w.elem);
  } else {
    out += looseNames.at(c.wire);
  }
  if (c.width == w.width) return;
  out += " [";
  number(out, int64_t(c.lo) + c.width - 1);
  if (c.width > 1) out += ':', number(out, c.lo);
  out += ']';
}

void ModuleGen::writeSig(std::string& out, Sig s) {
  if (s.n == 1) return writeChunk(out, net.of(s)[0]);
  out += "{ ";
  for (uint32_t i = s.n; i-- > 0;) writeChunk(out, net.chunks[s.at + i]), out += ' ';
  out += '}';
}

// ---- cells ------------------------------------------------------------------------------------
void ModuleGen::writeConnect(std::string& out, const char* port, Sig s) {
  out += "    connect \\";
  out += port;
  out += ' ';
  writeSig(out, s);
  out += '\n';
}

void ModuleGen::writeCell(std::string& out, const Cell& c, uint32_t id) {
  const CellText& t = kCells[static_cast<size_t>(c.op)];
  if (c.op >= Op::Tribuf && c.op != Op::Memwr) writeAttributes(out, c.node, M, "  ");
  writeSource(out, c.node, "  ");
  out += "  cell ";
  out += t.type;
  if (hasEnable(c)) out += 'e';
  out += ' ';
  out += t.type;
  out += '$';
  number(out, id);
  out += '\n';
  switch (t.kind) {
    case CellText::Memory: writeMemoryPort(out, c); break;
    case CellText::Register: writeRegister(out, c); break;
    default: writeLogic(out, c, t.kind); break;
  }
  out += "  end\n";
}

void ModuleGen::writeLogic(std::string& out, const Cell& c, uint8_t kind) {
  const uint32_t width = c.in[0].width;
  const Sig y = c.out != kNone32 ? net.whole(c.out) : c.y;
  if (kind == CellText::Unary || kind == CellText::Binary) {
    parameter(out, "A_SIGNED", (c.flags & F_Signed) != 0);
    parameter(out, "A_WIDTH", width);
    if (kind == CellText::Binary) parameter(out, "B_SIGNED", (c.flags & F_BSigned) != 0);
    if (kind == CellText::Binary) parameter(out, "B_WIDTH", c.in[1].width);
    parameter(out, "Y_WIDTH", y.width);
  } else {
    parameter(out, "WIDTH", width);
  }
  if (c.op == Op::Pmux) parameter(out, "S_WIDTH", c.in[2].width);
  if (c.op == Op::Lut) {
    out += "    parameter \\LUT ";
    writeSig(out, c.in[1]);
    out += '\n';
  }
  writeConnect(out, "A", c.in[0]);
  if (kind == CellText::Binary || kind == CellText::Mux) writeConnect(out, "B", c.in[1]);
  if (kind == CellText::Mux) writeConnect(out, "S", c.in[2]);
  if (c.op == Op::Tribuf) writeConnect(out, "EN", c.in[1]);
  writeConnect(out, "Y", y);
}

void ModuleGen::writeMemoryPort(std::string& out, const Cell& c) {
  const bool write = c.op == Op::Memwr;
  const Sig address = write ? c.in[2] : c.in[0], data = write ? c.in[3] : net.whole(c.out);
  out += "    parameter \\MEMID ";
  quoted(out, memoryName(c.aux));
  out += '\n';
  parameter(out, "ABITS", address.width);
  parameter(out, "WIDTH", data.width);
  parameter(out, "CLK_ENABLE", write);
  parameter(out, "CLK_POLARITY", write && (c.flags & F_ClkLow) == 0);
  if (write)
    parameter(out, "PRIORITY", memPorts[c.aux]++);
  else
    parameter(out, "TRANSPARENT", 0);
  writeConnect(out, "CLK", write ? c.in[0] : net.filled(1, 'x'));
  writeConnect(out, "EN", write ? c.in[1] : net.bit(true));
  writeConnect(out, "ADDR", address);
  writeConnect(out, "DATA", data);
}

void ModuleGen::writeRegister(std::string& out, const Cell& c) {
  parameter(out, "WIDTH", c.y.width);
  if (c.op == Op::Dlatch) {
    parameter(out, "EN_POLARITY", 1);
    writeConnect(out, "EN", c.in[0]);
    writeConnect(out, "D", c.in[1]);
    return writeConnect(out, "Q", c.y);
  }
  const bool high = (c.flags & F_AsyncLow) == 0;
  parameter(out, "CLK_POLARITY", (c.flags & F_ClkLow) == 0);
  if (hasEnable(c)) parameter(out, "EN_POLARITY", 1);
  if (c.op == Op::Aldff) parameter(out, "ALOAD_POLARITY", high);
  if (c.op == Op::Dffsr) parameter(out, "SET_POLARITY", 1), parameter(out, "CLR_POLARITY", 1);
  if (c.op == Op::Adff || c.op == Op::Sdff) {
    const bool sync = c.op == Op::Sdff;
    parameter(out, sync ? "SRST_POLARITY" : "ARST_POLARITY", high);
    out += sync ? "    parameter \\SRST_VALUE " : "    parameter \\ARST_VALUE ";
    writeSig(out, net.constant(net.value(c.in[4])));  // one piece
    out += '\n';
  }
  writeConnect(out, "CLK", c.in[0]);
  if (hasEnable(c)) writeConnect(out, "EN", c.in[2]);
  if (c.op == Op::Adff) writeConnect(out, "ARST", c.in[3]);
  if (c.op == Op::Sdff) writeConnect(out, "SRST", c.in[3]);
  if (c.op == Op::Aldff) writeConnect(out, "ALOAD", c.in[3]), writeConnect(out, "AD", c.in[4]);
  if (c.op == Op::Dffsr) writeConnect(out, "SET", c.in[3]), writeConnect(out, "CLR", c.in[4]);
  writeConnect(out, "D", c.in[1]);
  writeConnect(out, "Q", c.y);
}

void ModuleGen::writeAttributes(std::string& out, uint32_t node, uint32_t scope, const char* indent) {
  auto it = D.attributes.find(node);
  if (it == D.attributes.end()) return;
  for (uint32_t list : it->second)
    for (uint32_t s : sim.ast.list(NodeId(list))) {
      const std::string_view name = identName(sim.tokText(sim.ast.mainToken(NodeId(s))));
      if (name == "src" || name == "init" || name == "top" || name == "mem2reg")
        continue;  // written by this emitter, or used up
      out += indent;
      out += "attribute \\";
      out += name;
      out += ' ';
      elab::Value v;
      bool isString = false;
      if (sim.ast.lhs(NodeId(s)) == 0 || !sim.constValue(scope, sim.ast.lhs(NodeId(s)), v, true, nullptr, &isString))
        out += '1';
      else if (v.isReal)
        quoted(out, formatReal(v.r));
      else if (isString)
        quoted(out, lv::toChars(v.v));
      else
        constant(out, v.v);
      out += '\n';
    }
}

void ModuleGen::writeParameters(std::string& out, const Instance& i) {
  auto one = [&](std::string_view name, const elab::Value& v, bool sgn, bool isString) {
    out += v.isReal ? "    parameter real \\" : sgn && !isString ? "    parameter signed \\" : "    parameter \\";
    out += name;
    out += ' ';
    if (v.isReal)
      quoted(out, formatReal(v.r));
    else if (isString)
      quoted(out, lv::toChars(v.v));
    else
      constant(out, v.v);
    out += '\n';
  };
  if (i.paramScope != kNone32) {
    for (uint32_t k = D.paramsAt[i.paramScope]; k < D.paramsAt[i.paramScope + 1]; ++k) {
      const elab::Param& p = sim.params[D.params[k]];
      if (p.isLocal || p.specparam || p.source == elab::Param::Default) continue;
      elab::Value v;
      v.isReal = p.isReal, v.r = p.real, v.v = p.value;
      one(sim.symText(p.name), v, p.isSigned, p.isString);
    }
    return;
  }
  if (i.overrides == 0 || sim.kind(i.overrides) != NodeKind::ParamAssigns) return;
  uint32_t position = 0;
  for (uint32_t a : sim.ast.list(NodeId(i.overrides))) {
    std::string name = "$" + std::to_string(++position);
    uint32_t e = a;
    const bool named = sim.kind(a) == NodeKind::ParamAssign;
    if (named) name = identName(sim.tokText(sim.ast.mainToken(NodeId(a)))), e = sim.ast.lhs(NodeId(a));
    elab::Value v;
    bool sgn = false, isString = false;
    if (e == 0 || !sim.constValue(i.overrideScope, e, v, false, &sgn, &isString)) continue;
    if (named)
      one(name, v, sgn, isString);
    else {
      std::string text;
      std::swap(text, out);
      one(name, v, sgn, isString);
      std::swap(text, out);
      text.erase(text.find("\\$"), 1);  // by position: `$1`
      out += text;
    }
  }
}

// ---- the module -------------------------------------------------------------------------------
void ModuleGen::writeSource(std::string& out, uint32_t node, const char* indent) {
  out += indent;
  out += "attribute \\src ";
  out += D.source(node);
  out += '\n';
}

void ModuleGen::write(std::string& out) {
  const ModuleInfo& m = D.modules[self];
  const uint32_t def = sim.scopes[M].defNode;
  if (m.blackbox) ports();
  writeAttributes(out, def, M, "");
  if (m.top) out += "attribute \\top 1\n";
  if (m.name != m.sourceName) out += "attribute \\hdlname ", quoted(out, m.sourceName), out += '\n';
  writeSource(out, def, "");
  out += "module " + m.name + '\n';
  if (m.blackbox) {
    writeBlackBox(out);
  } else {
    writeDeclarations(out);
    writeInternalWires(out);
    writeMemories(out);
    for (size_t i = 0; i < net.cells.size(); ++i)
      if (net.cells[i].live) writeCell(out, net.cells[i], cellNumber[i]);
    for (const Instance& i : instances) writeInstance(out, i);
    for (const Connect& c : connects) {
      if (!c.lhs.width) continue;
      out += "  connect ";
      writeSig(out, c.lhs);
      out += ' ';
      writeSig(out, c.rhs);
      out += '\n';
    }
  }
  out += "end\n";
}

void ModuleGen::writeBlackBox(std::string& out) {
  for (uint32_t k = D.paramsAt[M]; k < D.paramsAt[M + 1]; ++k) {
    const elab::Param& p = sim.params[D.params[k]];
    if (p.isLocal || p.specparam) continue;
    out += "  parameter \\";
    out += sim.symText(p.name);
    if (!p.isReal && p.source == elab::Param::Default) out += ' ', constant(out, p.value);
    out += '\n';
  }
  writeDeclarations(out);
}

// The wires of the source (of a black box its ports), one per element of an array of registers.
void ModuleGen::writeDeclarations(std::string& out) {
  for (uint32_t i = D.objectsAt[M]; i < D.objectsAt[M + 1]; ++i) {
    const uint32_t obj = D.objects[i];
    const Decl& o = decl(obj);
    const auto port = directPort.find(obj);
    const bool isPort = port != directPort.end();
    if (o.kind == ObjKind::Real || o.kind == ObjKind::Event || (D.modules[self].blackbox && !isPort)) continue;
    home(obj);
    const Obj& x = ob(obj);
    if (x.memory || x.omitted) continue;
    const LogicVec init = initOf(obj);
    for (uint32_t e = 0; e < o.count; ++e) {
      writeAttributes(out, o.node, o.scope, "  ");
      if (init.width()) {
        const LogicVec v = lv::select(init, int64_t(e) * o.width, o.width);
        bool known = false;
        for (uint32_t b = 0; b < o.width; ++b) known = known || v.bit(b) == Bit::Zero || v.bit(b) == Bit::One;
        if (known) out += "  attribute \\init ", constant(out, v), out += '\n';
      }
      writeSource(out, o.node ? o.node : sim.scopes[M].defNode, "  ");
      out += "  wire width ";
      number(out, o.width);
      if (o.hasRange) {
        const int64_t low = std::min(o.range.left, o.range.right);
        if (o.range.left < o.range.right) out += " upto";
        if (low != 0) out += " offset ", number(out, low);
      }
      if (o.isSigned) out += " signed";
      if (isPort) {
        out += o.dir == PortDir::Input ? " input " : o.dir == PortDir::Output ? " output " : " inout ";
        number(out, port->second);
      }
      out += ' ';
      writeChunk(out, Chunk{x.home + e, 0, o.width});
      out += '\n';
    }
  }
  for (const ExtraPort& p : extraPorts) {
    looseNames[p.wire] = "\\" + p.name;
    looseSeen.insert(p.wire);
    out += "  wire width ";
    number(out, net.wires[p.wire].width);
    out += p.dir == PortDir::Input ? " input " : " output ";
    number(out, p.number);
    out += " \\" + p.name + "\n";
  }
}

// The initial value of the bits of `obj` that are registers or latches; width 0: none.
LogicVec ModuleGen::initOf(uint32_t obj) {
  const auto it = initVal.find(obj);
  if (it == initVal.end()) return {};
  LogicVec init = LogicVec::filled(it->second.width(), Bit::X);
  for (uint32_t d : ob(obj).drivers) {
    const Driver& r = drivers_[d];
    if (r.kind != Driver::Register && r.kind != Driver::Latch) continue;
    for (uint32_t b = r.lo; b < r.lo + r.val.width; ++b) init.setBit(b, it->second.bit(b));
  }
  return init;
}

// Wires without a declaration, and the outputs of the cells, which get their numbers here.
void ModuleGen::writeInternalWires(std::string& out) {
  auto wire = [&](uint32_t w) {
    out += "  wire width ";
    number(out, net.wires[w].width);
    out += ' ';
    writeChunk(out, Chunk{w, 0, net.wires[w].width});
    out += '\n';
  };
  for (uint32_t w : looseWires)
    if (looseNames.emplace(w, "$wire$" + std::to_string(++D.counter)).second) wire(w);
  cellNumber.assign(net.cells.size(), 0);
  for (size_t i = 0; i < net.cells.size(); ++i) {
    const Cell& c = net.cells[i];
    if (!c.live) continue;
    cellNumber[i] = ++D.counter;
    if (c.out != kNone32 && net.wires[c.out].aliasWire == kNone32) wire(c.out);
  }
}

std::string ModuleGen::memoryName(uint32_t memory) const {
  return memory < kRom ? "\\" + textName(memory) : "$rom$" + std::to_string(memory - kRom + 1);
}

void ModuleGen::writeMemories(std::string& out) {
  for (uint32_t i = 0; i < roms.size(); ++i) {
    if (!liveMemories.contains(kRom + i)) continue;
    writeSource(out, roms[i].node, "  ");
    out += "  memory width ";
    number(out, roms[i].width);
    out += " size ";
    number(out, static_cast<int64_t>(roms[i].words.size() / roms[i].width));
    out += ' ' + memoryName(kRom + i) + '\n';
    writeMemoryContents(out, memoryName(kRom + i), roms[i].width, 0, roms[i].words);
  }
  for (uint32_t i = D.objectsAt[M]; i < D.objectsAt[M + 1]; ++i) {
    const uint32_t obj = D.objects[i];
    if (!ob(obj).memory) continue;
    const Decl& o = decl(obj);
    const int64_t low = o.dims.size() == 1 ? std::max<int64_t>(0, std::min(o.dims[0].left, o.dims[0].right)) : 0;
    writeAttributes(out, o.node, o.scope, "  ");
    writeSource(out, o.node, "  ");
    out += "  memory width ";
    number(out, o.width);
    out += " size ";
    number(out, o.count);
    if (low) out += " offset ", number(out, low);
    out += ' ' + memoryName(obj) + '\n';
    if (const auto it = memInit.find(obj); it != memInit.end())
      writeMemoryContents(out, memoryName(obj), o.width, low, it->second);
  }
}

// One $meminit for each run of words of which something is known.
void ModuleGen::writeMemoryContents(std::string& out, const std::string& name, uint32_t width, int64_t low,
                                    std::string_view words) {
  const uint32_t count = static_cast<uint32_t>(words.size() / width);
  auto known = [&](uint32_t e) {
    return words.substr(size_t(e) * width, width).find_first_not_of('x') != std::string_view::npos;
  };
  uint32_t priority = 0;
  for (uint32_t e = 0; e < count; ++e) {
    uint32_t n = 0;
    while (e + n < count && known(e + n)) ++n;
    if (n == 0) continue;
    out += "  cell $meminit $meminit$";
    number(out, ++D.counter);
    out += "\n    parameter \\MEMID ";
    quoted(out, name);
    out += '\n';
    parameter(out, "ABITS", 32);
    parameter(out, "WIDTH", width);
    parameter(out, "WORDS", n);
    parameter(out, "PRIORITY", priority++);
    out += "    connect \\ADDR ";
    number(out, low + e);
    out += "\n    connect \\DATA ";
    number(out, int64_t(n) * width);
    out += '\'';
    const std::string_view bits = words.substr(size_t(e) * width, size_t(n) * width);
    out.append(bits.rbegin(), bits.rend());
    out += "\n  end\n";
    e += n;
  }
}

void ModuleGen::writeInstance(std::string& out, const Instance& i) {
  writeAttributes(out, i.attrNode, M, "  ");
  writeSource(out, i.node, "  ");
  out += "  cell " + i.type + " \\" + (taken.empty() ? i.name : unique(i.name)) + '\n';
  writeParameters(out, i);
  for (const auto& [port, s] : i.ports) {
    out += "    connect " + port + ' ';
    writeSig(out, s);
    out += '\n';
  }
  out += "  end\n";
}

}  // namespace vams::rtlil
