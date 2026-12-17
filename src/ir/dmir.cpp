#include "vams/ir/dmir.h"

namespace vams {
namespace {

using ir::Operand;

ir::DialectHooks dmirHooks(const DmirModule& m, const StringInterner* strings) {
  ir::DialectHooks hooks;
  hooks.limit = [&m](Operand k) -> uint32_t { return k == Operand::G ? static_cast<uint32_t>(m.signals.size()) : kNone32; };
  hooks.print = [&m, strings](Operand k, uint32_t v, const ir::Inst&, std::string& out) {
    if (k == Operand::G) out += std::string(strings->str(m.signals[v]));
    else out += std::to_string(static_cast<int32_t>(v));
  };
  return hooks;
}

}  // namespace

void printDmir(const DmirModule& m, const StringInterner& strings, std::string& out) {
  out += "module " + std::string(strings.str(m.name)) + "  signals(";
  for (size_t i = 0; i < m.signals.size(); ++i) out += (i ? ", " : "") + std::string(strings.str(m.signals[i])) + (m.isReg[i] ? ":reg" : ":wire");
  out += ")\n";
  for (size_t p = 0; p < m.processes.size(); ++p) {
    const DmirProcess& proc = m.processes[p];
    static const char* const kinds[] = {"analog", "assign", "always", "initial"};
    out += "  process " + std::to_string(p) + ": " + kinds[idx(proc.kind)];
    if (proc.kind == ProcessKind::Always) {
      out += " @(";
      if (proc.events.empty()) out += "*";
      for (size_t i = 0; i < proc.events.size(); ++i)
        out += std::string(i ? ", " : "") + (proc.events[i].edge == Edge::Pos ? "posedge " : proc.events[i].edge == Edge::Neg ? "negedge " : "") +
               std::string(strings.str(m.signals[proc.events[i].net.v]));
      out += ")";
    }
    out += "\n";
    ir::print(proc.body, kDmirDialect, dmirHooks(m, &strings), 4, out);
  }
}

std::expected<void, std::string> verifyDmir(const DmirModule& m) {
  for (const DmirProcess& p : m.processes)
    if (auto ok = ir::verify(p.body, kDmirDialect, dmirHooks(m, nullptr)); !ok) return ok;
  return {};
}

uint64_t fingerprint(const DmirModule& m) {
  uint64_t h = m.processes.size();
  for (const DmirProcess& p : m.processes) h = hashCombine(h, ir::fingerprint(p.body));
  return h;
}

}  // namespace vams
