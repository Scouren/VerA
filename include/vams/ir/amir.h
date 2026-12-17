// AMIR: the analog mid-level IR (dialect table: defs/amir_ops.def).
// One AmirModule per module: a CFG in SSA form whose effects are contributions to
// branches. The unknowns of the system are the net potentials; `potential` reads one,
// `ddt` marks a time derivative (with its own state slot), and after the autodiff pass
// every contribution is accompanied by `jac_resist` / `jac_react` instructions giving
// its partial derivatives: together they are the residual/Jacobian form a simulator
// needs.
//
// Lowering and every pass touch only the module they are given, so modules are
// lowered and optimised in parallel.
#pragma once
#include <span>

#include "vams/ir/ir_core.h"
#include "vams/sema/hir.h"

namespace vams {

enum class AOp : uint8_t {
#define AOP(name, mnemonic, a, b, c, flags) name,
#include "vams/defs/amir_ops.def"
  Count_,
  None_ = 255
};
inline constexpr ir::OpInfo kAmirOps[] = {
#define AOP(name, mnemonic, a, b, c, flags) {#name, mnemonic, ir::Operand::a, ir::Operand::b, ir::Operand::c, ir::flags},
#include "vams/defs/amir_ops.def"
};
static_assert(static_cast<uint8_t>(AOp::Phi) == ir::kOpPhi && static_cast<uint8_t>(AOp::Br) == ir::kOpBr &&
              static_cast<uint8_t>(AOp::CondBr) == ir::kOpCondBr && static_cast<uint8_t>(AOp::Ret) == ir::kOpRet,
              "amir_ops.def must start with Phi, Br, CondBr, Ret");
inline constexpr ir::Dialect kAmirDialect{"AMIR", kAmirOps, static_cast<uint8_t>(AOp::Count_)};

struct AmirModule {
  Symbol name;
  uint64_t stableId = 0;
  ir::Body body;
  std::vector<double> consts;                // K operands index this table
  std::vector<Symbol> nets;                  // N operands (same indices as HModule::nets)
  std::vector<Symbol> params;                // P operands
  std::vector<double> paramDefaults;
  uint32_t numStates = 0;                    // S operands: one slot per ddt site
};
struct Amir {
  std::vector<AmirModule> modules;
};

// Emits AMIR instructions with optional on-the-fly simplification (constant folding and
// algebraic identities), on top of the CSE of ir::Builder. Instruction 0 is always
// `const 0`: it dominates everything and serves as the initial value of variables and
// as the zero of derivatives.
class AmirBuilder {
 public:
  AmirBuilder(AmirModule& m, bool simplify);
  uint32_t zero() const { return 0; }
  uint32_t constant(double v, Type type = Type::Real);
  // Value-producing instruction; may return an existing equivalent value.
  uint32_t value(AOp op, Type type, uint32_t a = kNone32, uint32_t b = kNone32, uint32_t c = kNone32, uint32_t origin = 0);
  // Effects and terminators: always appended.
  uint32_t effect(AOp op, uint32_t a = kNone32, uint32_t b = kNone32, uint32_t c = kNone32, uint32_t origin = 0);
  uint32_t startBlock(uint32_t p0 = kNone32, uint32_t p1 = kNone32) { return b_.startBlock(p0, p1); }
  uint32_t currentBlock() const { return b_.currentBlock(); }
  ir::Inst& inst(uint32_t id) { return m_.body.insts[id]; }
  bool isConst(uint32_t id, double* v = nullptr) const;

 private:
  AmirModule& m_;
  ir::Builder b_;
  bool simplify_;
};

// Value of a unary/binary arithmetic, comparison or logic op. The single definition of
// these semantics: used by the simplifier (folding) and by the interpreter.
double evalArith(AOp op, Type type, double x, double y);

void printAmir(const AmirModule& m, const StringInterner& strings, std::string& out);
std::expected<void, std::string> verifyAmir(const AmirModule& m);
uint64_t fingerprint(const AmirModule& m);

// ---- passes (defs/passes.def) --------------------------------------------------------------
struct PassContext {
  DiagSink& diags;
};
#define PASS(name, cli, enabled) void run##name(AmirModule& m, PassContext& ctx);
#include "vams/defs/passes.def"

// ---- code-generation preparation (src/ir/codegen_prep.cpp) -----------------------------------
// Bakes the parameter defaults in as constants (--freeze-params), so that everything
// computed from parameters is folded by the compiler instead of at run time.
void freezeParams(AmirModule& m);

// Division by a set-up-time value becomes multiplication by its cached reciprocal
// (--fast-math only: the last bit of the result may differ).
void reciprocalDivisors(AmirModule& m);

// When a value is first known. The back end computes Const values itself, evaluates
// Param and Temp values once in the generated `setup` function and caches them, and
// leaves only Bias values in `eval`, the function a simulator calls every iteration.
enum class BindingTime : uint8_t {
  Const,   // literals and what folds from them: computed by the compiler
  Param,   // depends on parameters: known when an instance is set up
  Temp,    // also depends on temperature: known once per temperature
  Bias     // depends on potentials, ddt or time: only known inside the iteration
};
std::vector<BindingTime> bindingTimes(const AmirModule& m);

// Packing: groups of independent instructions of the same kind that the back end emits
// as one vector instruction ("superword" vectorisation, planned on AMIR where the
// structure of the model is still visible). Lane k of a pack is one scalar instruction.
struct PackPlan {
  struct Pack {
    uint32_t first = 0, lanes = 0;   // members[first .. first + lanes)
  };
  std::vector<Pack> packs;
  std::vector<uint32_t> members;   // instruction ids, pack after pack
  std::vector<uint32_t> packOf;    // per instruction: its pack, or kNone32
  std::vector<uint8_t> laneOf;     // per instruction: its lane in that pack
  std::vector<uint32_t> depth;     // per instruction: longest operand chain below it
  uint32_t packedInsts = 0, candidateInsts = 0;
};
enum class PackMode : uint8_t { Off, Profitable, All };
struct PackOptions {
  PackMode mode = PackMode::Profitable;
  unsigned maxLanes = 4;   // vector width of the target, in doubles
  // Does the target have a vector version of this math built-in at this width?
  std::function<bool(Builtin, unsigned)> vectorMath;
};
// `m` must be a single block (if-converted). Only Bias-time arithmetic is packed.
PackPlan planPacks(const AmirModule& m, std::span<const BindingTime> bt, const PackOptions& options);
std::expected<void, std::string> verifyPackPlan(const AmirModule& m, const PackPlan& plan);
// --dump=kernel: the prepared AMIR, each value's binding time and the packs.
void printKernelPlan(const AmirModule& m, std::span<const BindingTime> bt, const PackPlan& plan, const StringInterner& strings, std::string& out);

// ---- reference interpreter -----------------------------------------------------------------
// Defines what AMIR means. Used for numeric tests, to check the autodiff pass against
// finite differences, and as the oracle the C back end is compared with.
struct EvalInput {
  std::vector<double> netPotentials;   // indexed like AmirModule::nets
  std::vector<double> params;          // empty = defaults
  std::vector<double> ddt;             // value of each ddt state; empty = all zero (DC)
  double temperature = 300.15;         // kelvin
  double abstime = 0.0;
};
struct EvalOutput {
  struct Contribution {
    uint32_t inst;
    bool flow;
    uint32_t pos, neg;
    double value;
  };
  struct JacEntry {
    uint32_t contribInst, net;
    bool reactive;
    double value;
  };
  std::vector<double> values;          // per instruction
  std::vector<uint8_t> executed;       // per instruction
  std::vector<Contribution> contributions;
  std::vector<JacEntry> jacobian;
};
void evaluate(const AmirModule& m, const EvalInput& in, EvalOutput& out);
// Compares the Jacobian instructions with central finite differences of the interpreter.
bool checkJacobian(const AmirModule& m, const EvalInput& in, double relTolerance, std::string& report);
void dumpEval(const AmirModule& m, const EvalInput& in, const StringInterner& strings, std::string& out);
// "a=1.5,b=0" -> potentials by net name; names that are parameters set parameters.
std::expected<EvalInput, std::string> parseEvalPoint(const AmirModule& m, const StringInterner& strings, std::string_view text);

}  // namespace vams
