// The digital simulator: elaboration. The design is built by the language-neutral
// elaborator (src/elab/); this binds its Items into run-time objects: processes,
// continuous assignments, port connections, primitives (digital_stmt.cpp).
#include "digital_sim.h"

namespace vams::dig {

Sim::Sim(const Ast& a, const TokenStream& t, const SourceManager& s, StringInterner& st, const TokenValues& tv, const DigitalRunOptions& o, DiagSink& d,
         std::string& output)
    : elab::Elaborator(a, t, s, st, tv, elab::Options{o.top}, d), elab::ExprEval(design), options(o), out(output) {
  fio.toStdout = [this](std::string_view text) { out += text; };
  fio.workDir = o.workDir;
  fio.sourceDir = o.sourceDir;
}

bool Sim::elaborate() {
  Elaborator::elaborate();
  if (!built) return false;
  bindBehaviour();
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
}

}  // namespace vams::dig
