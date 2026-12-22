// DMIR: the digital mid-level IR (dialect table: defs/dmir_ops.def).
// A module is a set of event-driven processes; each has a sensitivity list and its own
// CFG body. It shares the instruction format, builder, verifier, printer, DCE and
// dataflow solver with AMIR (ir/ir_core.h); only the op table and the lowering differ.
//
// Status: lowering, printing and verification are implemented. A simulation kernel
// (event queue, non-blocking update region), four-state values and vectors are the
// next steps; see README.md, "Roadmap".
#pragma once
#include "vams/ir/ir_core.h"
#include "vams/sema/hir.h"

namespace vams {

enum class DOp : uint8_t {
#define DOP(name, mnemonic, a, b, c, flags) name,
#include "vams/defs/dmir_ops.def"
  Count_,
  None_ = 255
};
inline constexpr ir::OpInfo kDmirOps[] = {
#define DOP(name, mnemonic, a, b, c, flags) {#name, mnemonic, ir::Operand::a, ir::Operand::b, ir::Operand::c, ir::flags},
#include "vams/defs/dmir_ops.def"
};
static_assert(static_cast<uint8_t>(DOp::Phi) == ir::kOpPhi && static_cast<uint8_t>(DOp::Br) == ir::kOpBr &&
              static_cast<uint8_t>(DOp::CondBr) == ir::kOpCondBr && static_cast<uint8_t>(DOp::Ret) == ir::kOpRet,
              "dmir_ops.def must start with Phi, Br, CondBr, Ret");
inline constexpr auto kDmirTraits = ir::opTraits(kDmirOps, ir::kOpPhi);
inline constexpr ir::Dialect kDmirDialect{"DMIR", kDmirOps, static_cast<uint8_t>(DOp::Count_), kDmirTraits.data()};

struct DmirProcess {
  ProcessKind kind;
  std::vector<HEvent> events;   // sensitivity list; empty on `always` means @(*)
  ir::Body body;
};
struct DmirModule {
  Symbol name;
  uint64_t stableId = 0;
  std::vector<Symbol> signals;    // G operands (same indices as HModule::nets)
  std::vector<uint8_t> isReg;
  std::vector<PortDir> dir;       // port direction of each signal (None for internal ones)
  std::vector<DmirProcess> processes;
};
struct Dmir {
  std::vector<DmirModule> modules;
};

void printDmir(const DmirModule& m, const StringInterner& strings, std::string& out);
std::expected<void, std::string> verifyDmir(const DmirModule& m);
uint64_t fingerprint(const DmirModule& m);

}  // namespace vams
