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
#include <functional>
#include <span>

#include "vams/ir/ir_core.h"
#include "vams/sema/hir.h"
#include "vams/sema/systasks.h"

namespace vams {

enum class AOp : uint8_t {
#define AOP(name, mnemonic, a, b, c, flags) name,
#include "vams/defs/amir_ops.def"
  Count_,
  None_ = 255
};
inline constexpr ir::OpInfo kAmirOps[] = {
#define AOP(name, mnemonic, a, b, c, flags) \
  {#name, mnemonic, ir::Operand::a, ir::Operand::b, ir::Operand::c, ir::flags},
#include "vams/defs/amir_ops.def"
};
static_assert(static_cast<uint8_t>(AOp::Phi) == ir::kOpPhi && static_cast<uint8_t>(AOp::Br) == ir::kOpBr &&
                  static_cast<uint8_t>(AOp::CondBr) == ir::kOpCondBr && static_cast<uint8_t>(AOp::Ret) == ir::kOpRet,
              "amir_ops.def must start with Phi, Br, CondBr, Ret");
inline constexpr auto kAmirTraits = ir::opTraits(kAmirOps, ir::kOpPhi);
inline constexpr ir::Dialect kAmirDialect{"AMIR", kAmirOps, static_cast<uint8_t>(AOp::Count_), kAmirTraits.data()};

struct AmirModule {
  Symbol name;
  uint64_t stableId = 0;
  bool domainErrors = false;  // compiled code reports operands outside a domain (codegen option --domain-errors)
  ir::Body body;
  std::vector<double> consts;  // K operands index this table
  std::vector<Symbol> nets;    // N operands (same indices as HModule::nets)
  std::vector<Symbol> params;  // P operands
  std::vector<double> paramDefaults;
  uint32_t numStates = 0;  // S operands: one slot per ddt site
  struct DdtSite {
    uint32_t state, node;  // its slot; the AST node of the call: one for every inlined or unrolled copy
    double abstol;         // the tolerance it names (LRM 4.5.3; of a parameter, its default), or NaN
    bool unknown;  // its value is no term of a contribution, + and - apart: a host sees an unknown of the equations
  };
  std::vector<DdtSite> ddts;  // by state; of those that are neither an unknown nor name a tolerance nothing is said
  // Branch flows that are unknowns of the system, after the net potentials in the
  // unknown vector: unknown number nets.size() + k is the flow of flows[k]. A branch gets
  // one when the module contributes a potential to it (`V(a,b) <+ ...`: the flow is what
  // the branch equation determines) or reads its flow without contributing to it at all
  // (a probe: a short circuit whose current is measured), LRM 5.4.2.
  struct FlowBranch {
    uint32_t pos = kNone32, neg = kNone32;  // net ids; kNone32 = ground
    bool probeOnly = false;                 // no contribution anywhere: V(pos, neg) = 0
    bool port = false;                      // I(<pos>), LRM 5.4.3: the flow into the module through port pos;
                                            // equation: flow - (the flows the module sends out of pos) = 0
  };
  std::vector<FlowBranch> flows;
  // Branches told apart by their declaration where several share one pair of nets (two
  // named branches, or a named one and the unnamed one, LRM 3.12): their contributions
  // and flow reads name the entry (contrib_keyed, flow_probe_keyed) instead of the nets.
  struct KeyedBranch {
    uint32_t pos = kNone32, neg = kNone32;
    uint32_t flow = kNone32;  // index into flows if its flow is an unknown
  };
  std::vector<KeyedBranch> keyed;
  // Output variables (LRM 3.2.1: a module-level variable with a desc or units attribute):
  // kept in memory, so the value an evaluation leaves is in memory[memory] (all cells).
  struct OutputVar {
    Symbol name, desc, units;
    uint32_t memory = kNone32;
  };
  std::vector<OutputVar> outputs;
  // Memory variables (M operands): what `load` reads and `store` writes. A variable of
  // the source is kept in memory, instead of being an SSA value, when its value can be
  // read before the evaluation has assigned it: then it is what the last accepted point
  // left there (LRM 3.2: a variable holds its value until it is assigned again).
  struct MemoryVar {
    Symbol name;
    Type type = Type::Real;
    uint32_t first = 0, count = 1;  // its cells in the instance's memory
    std::vector<double> init;       // what the cells hold before the first point (empty: zeros)
    bool retained = true;           // false: assigned in every evaluation before it is read (an output variable)
  };
  std::vector<MemoryVar> memory;
  uint32_t memoryCells() const { return memory.empty() ? 0 : memory.back().first + memory.back().count; }
  // String constants: a `const` of type String has a K operand whose table entry is the
  // index into this list (so the constant table stays one array of doubles).
  std::vector<std::string> strings;
  // Parameter set-up (0 or 1 element): a module of its own whose body computes every
  // parameter from the card, in declaration order: for parameter P
  //   v = select($param_given(P), param_in P, <default expression over earlier `param`s>)
  //   param_set P, v
  //   param_check P, <lo <(=) v <(=) hi>          (if P has a range)
  // and then `ret`. It is run once per card; the main body's `param P` reads the values it
  // set. Strings are handles as in the main body. See docs/analog.md.
  std::vector<AmirModule> setup;
  // --emit=core (coreOperators): what the simulator says of an instance beside its multiplier, the time and whether that stands still, and what the
  // module waits for between two points.
  struct Core {
    struct Field {
      std::string name;
      double standard;  // before the simulator says anything
    };
    struct Watch {
      uint8_t kind, site;  // CoreWatch; 255: all of its kind
      uint32_t memory;     // the variable
      double standard;     // where no statement says anything
    };
    struct Delay {
      uint32_t net;          // its output, or kNone32
      uint32_t then, share;  // the places of its fields
    };
    struct Table {      // a noise_table: a white_noise of power 1 stands in its place
      uint32_t source;  // ... which of the module's noise calls
      bool log;
      uint32_t first, count;  // the variables with its knots, frequency and density in turn
    };
    std::vector<Table> tables;
    std::vector<Field> fields;  // from the place kCoreFields on
    std::vector<Watch> watches;
    std::vector<Delay> delays;
    bool sampled = false;  // it has a zi_*: what it does by frequency is no G + j w C
    uint32_t jumped = kNone32,
             fault = kNone32;  // variables: an event has happened; a point that the module gives up at
    std::vector<uint32_t> carried;  // variables that hold what a waveform was at the last point
    // Of the analog half of a mixed design (docs/core-mixed.md):
    bool mixed = false;  // it is one: interface version 16
    std::vector<std::pair<uint32_t, uint32_t>>
        given;                   // cells of the memory that the digital half fills, and the place of the field
    std::vector<uint32_t> told;  // variables that it reads
    std::vector<uint32_t> kept;  // cells that the statement of a digital event assigns
    uint32_t noValue = kNone32;  // the variable that says that a solution used an x or z
    bool knot(uint32_t variable) const {
      for (const Table& t : tables)
        if (variable >= t.first && variable < t.first + t.count) return true;
      return false;
    }
    // Whether a variable is for who asks between two evaluations, and nothing that an evaluation leaves.
    bool asked(uint32_t variable) const {
      for (const Watch& w : watches)
        if (w.memory == variable) return true;
      return knot(variable);
    }
  } core;
  // Of a part of a module (ir/observers.h): cfgSimparams of the whole, whose numbers the simulator's table has.
  std::vector<std::string> simparams;
};

// The cells of a call's argument chain, in source order.
std::vector<uint32_t> argCellsOf(const AmirModule& m, const ir::Inst& in);

// The text of an argument cell that is a string constant, or nullopt.
std::optional<std::string> constantText(const AmirModule& m, uint32_t cell);

// The names $simparam reads, "iteration" aside: the places of the simulator's table.
std::vector<std::string> cfgSimparams(const AmirModule& m);

// each(v) for every value an instruction reads, in the order of its operands (not what a `jac` entry refers to).
template <class F>
void eachOperand(const ir::Inst& in, F&& each) {
  const ir::OpInfo& info = kAmirOps[in.op];
  auto read = [&](ir::Operand kind, uint32_t v) {
    if ((kind == ir::Operand::V || kind == ir::Operand::O) && v != kNone32) each(v);
  };
  read(info.a, in.a);
  read(info.b, in.b);
  read(info.c, in.c);
}

// The U operand of `arg`: how a display task formats the argument when no conversion
// says otherwise (1364 17.1.1.3 sizes the field of an integer by the operand's width).
namespace argclass {
// Integer operands: width in bits (1 for a comparison, 32 for an `integer`), the low 8 bits of it here, the others from bit 16 on.
constexpr uint32_t ofBits(uint32_t width) {
  return (width & 0xff) | (width & 0xff00) << 8;
}
constexpr uint32_t bitsOf(uint32_t cls) {
  return (cls & 0xff) | (cls >> 8 & 0xff00);
}
constexpr uint32_t kSigned = 0x100;   // integer operands: signed
constexpr uint32_t kLiteral = 0x200;  // a string literal: a format string for the arguments after it
constexpr uint32_t kNull = 0x400;     // an omitted argument (`,,`)
constexpr uint32_t kTime = 0x800;     // $abstime / $realtime (a $monitor ignores a change of it alone)
constexpr uint32_t kMore = 0x1000;    // the next 64 bits of the integer operand before
constexpr uint32_t kInteger = 32 | kSigned;
}  // namespace argclass
struct Amir {
  std::vector<AmirModule> modules;
};

// What the simplifier may assume about real arithmetic.
enum class FpModel : uint8_t {
  Exact,  // IEEE 754: a rewrite must give the same bits for every input, infinities, NaN and -0.0 included
  Fast    // the --fast-math permission: no NaN, no infinity, and the sign of a zero does not matter
};

// Emits AMIR instructions with optional on-the-fly simplification (constant folding and
// algebraic identities), on top of the CSE of ir::Builder. Instruction 0 is always
// `const 0`: it dominates everything and serves as the initial value of variables and
// as the zero of derivatives.
//
// The simplifier is exact: under FpModel::Exact (the default) every rewrite yields the
// bits the interpreter computes for the unsimplified instruction, for every input.
//   always:        an operation on constants is folded with evalArith / evalBuiltin, the
//                  interpreter's own functions (1 / 0 becomes the infinity it is);
//                  x * 1, 1 * x, x / 1, pow(x, 1) -> x;   x * -1, x / -1 -> neg x;
//                  x - 0, x + -0, -0 + x -> x;   neg(neg x) -> x;
//                  select on a constant, select and phi of equal arms;
//                  logic with a constant or repeated operand, `x != 0` under a logic op.
//   with a proof:  x + 0, 0 + x, x - -0 -> x   needs "x is not -0.0" (-0 + 0 is +0);
//                  x * 0 -> 0                  needs "x is finite and not negative"
//                  (inf * 0 and NaN * 0 are NaN, -1 * 0 is -0). facts() is the prover.
//   FpModel::Fast: the last two without a proof.
// Never: x - x, x / x, 0 / x, x == x and the like.
class AmirBuilder {
 public:
  // `expected`: about how many instructions will be emitted (sizes the numbering table).
  AmirBuilder(AmirModule& m, bool simplify, FpModel fp = FpModel::Exact, size_t expected = 128);
  uint32_t zero() const { return 0; }
  uint32_t constant(double v, Type type = Type::Real);
  uint32_t stringConstant(std::string_view text);
  // Value-producing instruction; may return an existing equivalent value. `flags` are
  // ir::Inst::flags of a newly created instruction (ir::kTangent: see ir_core.h).
  uint32_t value(AOp op, Type type, uint32_t a = kNone32, uint32_t b = kNone32, uint32_t c = kNone32,
                 uint32_t origin = 0, uint16_t flags = 0);
  // Effects and terminators: always appended.
  uint32_t effect(AOp op, uint32_t a = kNone32, uint32_t b = kNone32, uint32_t c = kNone32, uint32_t origin = 0);
  uint32_t startBlock(uint32_t p0 = kNone32, uint32_t p1 = kNone32) { return b_.startBlock(p0, p1); }
  uint32_t currentBlock() const { return b_.currentBlock(); }
  ir::Inst& inst(uint32_t id) { return m_.body.insts[id]; }
  bool isConst(uint32_t id, double* v = nullptr) const {
    if (id >= m_.body.insts.size()) return false;  // kNone32 included
    const ir::Inst& i = m_.body.insts[id];
    if (static_cast<AOp>(i.op) != AOp::Const || i.type == Type::String)
      return false;  // a string constant is not a number to fold
    if (v) *v = m_.consts[i.a];
    return true;
  }

  // What is known about a value from its structure alone, for every input.
  enum Fact : uint8_t {
    kFinite = 1,      // neither an infinity nor a NaN
    kSignClear = 2,   // if it is not a NaN, its sign bit is clear (so it is not -0.0)
    kNotNegZero = 4,  // it is not -0.0
    kBoolean = 8      // it is +0.0 or 1.0
  };
  uint8_t facts(uint32_t id, int depth = 4) const;

 private:
  uint32_t simplified(AOp op, Type type, uint32_t& a, uint32_t& b, uint32_t& c, uint16_t flags);
  uint32_t tested(uint32_t id) const;
  uint32_t simplifiedSelect(Type type, uint32_t a, uint32_t b, uint32_t c, uint16_t flags);
  uint32_t simplifiedArith(AOp op, Type type, uint32_t a, uint32_t b, const double* ka, const double* kb,
                           uint16_t flags);
  uint32_t truth(uint32_t id, uint16_t flags);  // `id != 0` as a boolean value
  AmirModule& m_;
  ir::Builder b_;
  bool simplify_;
  FpModel fp_;
  IdTable constIndex_;  // bit pattern of a constant -> its index in m_.consts
};

// Value of a unary/binary arithmetic, comparison or logic op. The single definition of
// these semantics: used by the simplifier (folding) and by the interpreter.
double evalArith(AOp op, Type type, double x, double y);
// Value of `cvt` from a value of type `from` (an Integer value is a whole number: an
// unsigned 32-bit literal may exceed the int32 range; Integer -> Long keeps its low 32
// bits, sign-extended).
double evalConvert(Type from, Type to, double x);

void printAmir(const AmirModule& m, const StringInterner& strings, std::string& out);
std::expected<void, std::string> verifyAmir(const AmirModule& m);
// `callop ddx` as the derivative's own instructions, where autodiff has a rule for every
// operation in between (autodiff.cpp); part of lowering.
void expandDdx(AmirModule& m);
// `calln $prev` as variables that keep a value (previous.cpp), named by `names`, a name per call; part of lowering.
void lowerPrevious(AmirModule& m, std::span<const Symbol> names);
// Nets for what OSDI cannot express otherwise (osdi_nets.cpp): a noise call that reaches more than one
// branch, idt, the Laplace filters; with a `padeOrder`, absdelay as a filter of that order. Before the
// passes; the number of nets added.
uint32_t osdiNets(AmirModule& m, const std::function<Symbol(std::string_view)>& intern, uint32_t padeOrder = 0);
// The same for a device of --emit=core: idt and the Laplace filters. Where the initial condition of an idt holds is an input of its
// own there, the instance field `$static`: analysis() of that name asks it.
constexpr std::string_view kStaticField = "$static";
uint32_t coreNets(AmirModule& m, const std::function<Symbol(std::string_view)>& intern);
// The places of an instance's numbers in a device of --emit=core: the multiplier, the time, whether it stands still; then AmirModule::Core::fields.
constexpr uint32_t kCoreTime = 1, kCoreStatic = 2, kCoreFields = 3;
// analysis() of this name: whether an evaluation moves the state (`accept`), so that events happen in it.
constexpr std::string_view kFiresField = "$fires";
// vams_core_watch::kind (runtime/vams_core.h).
enum CoreWatch : uint8_t {
  kCoreLevel,
  kCoreTimeTolerance,
  kCoreValueTolerance,
  kCoreUntil,
  kCoreLongest,
  kCoreDelayed,
  kCoreDelay
};
// Events, $bound_step, transition, slew, absdelay, last_crossing and noise_table in instructions (core_operators.cpp); whether there were any. Before the
// passes, which make their derivatives. `initial`: `@(initial_step)` and `analog initial`, which are left to the end: most of them
// go by themselves (coreModule).
struct CoreOperators {
  bool initial = false, others = false;
  bool nets = false;                                       // the output of an absdelay is an unknown of its own
  std::function<void(const std::string&)> read = nullptr;  // is told the file of a noise_table
  bool analysis = false;  // analysis("tran") and the like by what the simulator writes in `$analysis` and `$static`
};
// Cells of variables that the simulator fills by fields of the instance, `name` and what they are before it does (a digital value in
// a mixed design): at the start of every evaluation. Core::given says which field.
struct CoreGiven {
  uint32_t variable, element;
  std::string name;
  double standard;
};
void coreGiven(AmirModule& m, const std::vector<CoreGiven>& cells);
// Whether a call of analysis() names another one than "noise", of which every entry of a device knows whether it is one.
bool asksForAnalysis(const AmirModule& m, const ir::Inst& call);
bool coreOperators(AmirModule& m, const std::function<Symbol(std::string_view)>& intern, const CoreOperators& which);
// After it: the operator calls whose small-signal answer OSDI's G + j w C cannot hold, as instructions.
std::vector<uint32_t> osdiWithoutSmallSignal(const AmirModule& m);
uint64_t fingerprint(const AmirModule& m);

// ---- passes (defs/passes.def) --------------------------------------------------------------
struct PassContext {
  DiagSink& diags;
  FpModel fp = FpModel::Exact;  // what `simplify` may assume (Fast: only on an explicit --fast-math)
};
#define PASS(name, cli, enabled) void run##name(AmirModule& m, PassContext& ctx);
#include "vams/defs/passes.def"
// simplify, autodiff and dce as one walk over the module: autodiff re-emits every
// instruction through the same simplifying builder, so a separate simplify pass before it
// changes nothing but the time, and dce writes its result straight into tables of the
// right size. The result is the one the three passes give one after the other.
void runDefaultPasses(AmirModule& m, PassContext& ctx);

// ---- code-generation preparation (src/ir/codegen_prep.cpp) -----------------------------------
// Bakes the parameter defaults in as constants (--freeze-params), so that everything
// computed from parameters is folded by the compiler instead of at run time.
void freezeParams(AmirModule& m);

// When a value is first known. The back end computes Const values itself, evaluates
// Param and Temp values once in the generated `setup` function and caches them, and
// leaves only Bias values in `eval`, the function a simulator calls every iteration.
enum class BindingTime : uint8_t {
  Const,  // literals and what folds from them: computed by the compiler
  Param,  // depends on parameters: known when an instance is set up
  Temp,   // also depends on temperature: known once per temperature
  Bias    // depends on potentials, ddt or time: only known inside the iteration
};

// What keeps `m` from being plain computation (runIfConvert's condition): the first construct
// found that is more ("system task `$strobe`", a branch flow, a variable that keeps its value), or empty.
std::string amirKernelGap(const AmirModule& m);

// ---- reference interpreter -----------------------------------------------------------------
// Defines what AMIR means. Used for numeric tests, to check the autodiff pass against
// finite differences, and as the oracle the C back end is compared with.
struct EvalInput {
  std::vector<double> netPotentials;  // indexed like AmirModule::nets
  std::vector<double> params;         // empty = defaults
  std::vector<double> ddt;            // value of each ddt state; empty = all zero (DC)
  double temperature = 300.15;        // kelvin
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
  std::vector<double> values;     // per instruction
  std::vector<uint8_t> executed;  // per instruction
  std::vector<Contribution> contributions;
  std::vector<JacEntry> jacobian;
};
void evaluate(const AmirModule& m, const EvalInput& in, EvalOutput& out);
// Compares the Jacobian instructions with central finite differences of the interpreter.
bool checkJacobian(const AmirModule& m, const EvalInput& in, double relTolerance, std::string& report);
void dumpEval(const AmirModule& m, const EvalInput& in, const StringInterner& strings, std::string& out);
// "a=1.5,b=0" -> potentials by net name; names that are parameters set parameters.
std::expected<EvalInput, std::string> parseEvalPoint(const AmirModule& m, const StringInterner& strings,
                                                     std::string_view text);

}  // namespace vams
