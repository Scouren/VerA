// The digital simulator: elaboration. The design is built by the language-neutral
// elaborator (src/elab/); this binds its Items into run-time objects: processes,
// continuous assignments, port connections, primitives (digital_stmt.cpp).
#include "digital_sim.h"

namespace vams::dig {

Sim::Sim(const Ast& a, const TokenStream& t, const SourceManager& s, StringInterner& st, const TokenValues& tv, const DigitalRunOptions& o, DiagSink& d,
         std::string& output, const elab::Options& eo)
    : elab::Elaborator(a, t, s, st, tv, eo, d), elab::ExprEval(design), options(o), out(output) {
  fio.toStdout = [this](std::string_view text) { out += text; };
  fio.workDir = o.workDir;
  fio.sourceDir = o.sourceDir;
  strictTop = true;
  hideUnnamedGen = true;   // 12.4.2: names in an unnamed generate block are not reachable from outside it
}

bool Sim::elaborate() {
  if (!options.vpi.empty()) vpiCreate();
  Elaborator::elaborate();
  if (!built) return false;
  bindBehaviour();
  if (diags.hasErrors()) return false;
  if (vpi && !options.elaborateOnly) vpiEndOfCompile();
  return !diags.hasErrors();
}

void Sim::bindBehaviour() {
  for (size_t i = 0; i < design.items.size(); ++i) {
    elab::Item p = design.items[i];
    switch (p.kind) {
      case elab::Item::Process:
      case elab::Item::Assign:
      case elab::Item::Gate:
      case elab::Item::UdpInstance:
      case elab::Item::Specify:
        bindItem(p.scope, p.node);
        break;
      case elab::Item::ModuleInstance:
        bindPortConnections(p.scope, p.aux, p.node);
        break;
      case elab::Item::NetInit: {   // wire w = expr;
        uint32_t init = ast.list(NodeId(p.node)).back();
        LVal lv;
        lv.op = LOp::Whole;
        lv.obj = p.aux;
        lv.width = objects[p.aux].width;
        lv.node = p.node;
        lvals.push_back(lv);
        uint32_t lval = static_cast<uint32_t>(lvals.size() - 1);
        uint32_t expr = bindAssignRhs(p.scope, init, lv.width, objects[p.aux].kind == ObjKind::Real);
        uint8_t s0 = 6, s1 = 6;
        if (p.aux2 != 0) strengthOf(p.aux2, s0, s1);
        makeContAssign(p.scope, lval, expr, p.node, s0, s1);
        // The declaration's delay is this assignment's, not a net delay (6.1.3).
        if (objects[p.aux].delayNode) {
          ContAssign& a = assigns.back();
          a.delays = static_cast<uint8_t>(delayExprs(objects[p.aux].delayScope, objects[p.aux].delayNode, a.delay));
        }
        break;
      }
      case elab::Item::VarInit:
        compileProcess(p.scope, p.node);   // reg r = expr;  is  initial r = expr;
        break;
      case elab::Item::Analog:
        err(DiagId::DigUnsupported, p.node).arg("an analog block (Verilog-AMS)");
        break;
      case elab::Item::Other:
        err(DiagId::DigUnsupported, p.node).arg("this construct (`" + std::string(info(kind(p.node)).dumpName) + "`)");
        break;
    }
  }
  for (uint32_t r = 0; r < routines.size(); ++r)
    if (!routines[r].analog) compileRoutine(r);
  // 14.2.1, 14.5: a module path destination has one driver inside the module.
  for (auto& [port, ids] : portPaths) {
    uint32_t o = rep(port);
    if (objects[o].kind != ObjKind::Net || o >= objDrivers.size()) continue;
    std::vector<uint32_t> perBit(objects[o].width, 0);
    size_t inside = 0;
    for (uint32_t d : objDrivers[o])
      for (uint32_t b = 0; b < drivers[d].width; ++b) {
        int64_t at = drivers[d].lo + b;
        if (at >= 0 && at < int64_t(perBit.size())) inside = std::max<size_t>(inside, ++perBit[static_cast<size_t>(at)]);
      }
    if (inside > 1)
      errTok(DiagId::DigNotAllowed, objects[port].declTok).arg("`" + std::string(symText(objects[port].name)) + "` with " + std::to_string(inside) + " drivers").arg("as a module path destination: it has one driver inside the module (IEEE 1364-2005 14.5)");
  }
  // 4.6.1? uwire: one driver (4.6.6).
  for (uint32_t i = 0; i < objects.size() && i < objDrivers.size(); ++i) {
    if (objects[i].kind != ObjKind::Net || objects[i].net != NetType::Uwire || objDrivers[i].size() < 2) continue;
    std::vector<uint32_t> perBit(size_t(objects[i].width) * objects[i].count, 0);
    bool twice = false;
    for (uint32_t d : objDrivers[i])
      for (uint32_t b = 0; b < drivers[d].width; ++b) {
        size_t at = size_t(drivers[d].elem) * objects[i].width + static_cast<size_t>(drivers[d].lo + b);
        if (int64_t(drivers[d].lo) + b >= 0 && at < perBit.size()) twice = twice || ++perBit[at] > 1;
      }
    if (twice)
      errTok(DiagId::DigDeclRule, objects[i].declTok).arg(symText(objects[i].name)).arg("a uwire net accepts a single driver (IEEE 1364-2005 4.6.6)");
  }
  // Net delays (7.14); a delay in a net declaration assignment is one too (6.1.3).
  for (uint32_t i = 0; i < objects.size(); ++i) {
    const Object& o = objects[i];
    if (o.kind != ObjKind::Net || o.delayNode == 0 || o.initialised || ort(i).alias != kNone32) continue;
    NetDelayRt d;
    d.scope = o.delayScope;
    d.n = static_cast<uint8_t>(delayExprs(o.delayScope, o.delayNode, d.delay));
    if (d.n) netDelays[i] = d;
  }
}

}  // namespace vams::dig
