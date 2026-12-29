// CfgFn: the emitter of one kernel. Its methods are in the files named at their declarations.
#pragma once
#include <algorithm>
#include <array>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../../../runtime/vams_batch.h"
#include "../../../runtime/vams_device.h"
#include "../../../runtime/vams_model.h"
#include "../../../runtime/vams_sim.h"
#include "vams/ir/observers.h"
#include "card_pattern.h"

namespace vams::be {

// ... and one this long has more sums in its matrix than a batch has registers for (CfgFn::localOutputs): MEXTRAM (3,000)
// gains 10 % by them, HICUM (5,500) loses 10 to 30 %.
constexpr size_t kManySums = 4096;

constexpr uint64_t kStepLimit = 200'000'000;  // AmirMachine::stepLimit

// SmallSignal: the point form's evaluation as a small-signal one (eval_small_signal): the
// Jacobian has 2 (U + 1) columns (CfgDeps::ss), the `dt` parameter is omega (2 pi f) and the
// `flags` parameter the mode (1: the admittance at omega; 2: its static part only).
enum class Variant : uint8_t { Point, Nodes, NodesResist, Setup, SmallSignal, Cache, Warm };

// The parameters of a vams_group_fn after lane_stride, by the field of vams_lane_env they stand for.
struct GroupField {
  size_t offset;
  bool word;  // a 32-bit integer, else an array
};

constexpr size_t kStatusField = ~size_t(0);

constexpr GroupField kGroupFields[] = {{offsetof(vams_lane_env, analysis), true},
                                       {offsetof(vams_lane_env, initial_step), true},
                                       {offsetof(vams_lane_env, final_step), true},
                                       {offsetof(vams_lane_env, analog_initial), true},
                                       {offsetof(vams_lane_env, iteration), true},
                                       {offsetof(vams_lane_env, lim_flags), true},
                                       {offsetof(vams_lane_env, simparam), false},
                                       {offsetof(vams_lane_env, mfactor), false},
                                       {offsetof(vams_lane_env, param_given), false},
                                       {offsetof(vams_lane_env, port_connected), false},
                                       {offsetof(vams_lane_env, lim_prev), false},
                                       {offsetof(vams_lane_env, lim_next), false},
                                       {offsetof(vams_lane_env, lim_rhs), false},
                                       {offsetof(vams_lane_env, lim_rhs_q), false},
                                       {offsetof(vams_lane_env, noise), false},
                                       {offsetof(vams_lane_env, ac), false},
                                       {offsetof(vams_lane_env, bound_step), false},
                                       {offsetof(vams_lane_env, flow_mode), false},
                                       {kStatusField, false}};

inline void appendGroupFields(Unit& x, std::vector<LLVMTypeRef>& types) {  // lane_stride, total, then those
  types.insert(types.end(), {x.i64, x.i64});
  for (const GroupField& f : kGroupFields) types.push_back(f.word ? x.i32 : x.ptr);
}

class CfgFn {
 public:
  // `lanes`: the node form of one instance of a batch (cfgLanes): every array of the
  // contract is a struct of arrays, element k of this instance at k * stride + lane (two
  // more parameters). wfv.cpp makes one instance per SIMD lane of it.
  // `noise`: eval_noise (the point form probing the noise calls of the plan).
  // `device`: a lane kernel without the run-time library: what vams_env has comes and goes in arrays
  // per instance, effects are status bits. Gpu: `env` is a vams_lane_env (runtime/vams_model.h),
  // and one more parameter is the distance from this lane to its card's (P is already moved by it).
  // Batch: a CPU's (vams_group_fn, runtime/vams_batch.h): the fields are parameters, before the lane
  // and the stride; every array is there, and of doubles.
  enum class Device : uint8_t { None, Gpu, Batch };
  // A part of a module (splitObservers): `prev` has the first `carried` cells of the memory only. Lean: so has
  // `next`, and there is no noise. Observer: `next` has them all; what an evaluation did in the context stays.
  enum class Part : uint8_t { Whole, Lean, Observer };
  unsigned W_ = 0;  // lanes of a tangent vector; 0: tangents are scalars
  uint32_t groups_ = 0;
  std::vector<uint32_t> place_;                 // per unknown: group * W_ + lane
  std::vector<uint8_t> used_;                   // ... which have one
  std::vector<std::vector<LLVMValueRef>> vec_;  // per value and group; null: 0
  std::vector<LLVMValueRef> rowJ_, rowQ_;       // per row and group: allocas
  bool rowsWritten_ = false;
  const SetupPlan* plan = nullptr;  // the node kernels read `cache` for what it caches; null: they compute everything
  Part part = Part::Whole;
  uint32_t carried = kNone32;
  bool classKernel = false;  // of repeated components (reroll.h): only the rows that something is added to are written
  bool matrix = true;        // ... and the entries of the matrix
  LLVMValueRef warmth = nullptr;         // <m>_warm
  const CardPattern* pattern = nullptr;  // <m>_setup_env: decides SetupPlan::narrow
  LLVMValueRef fn = nullptr;
  std::string error;                         // a shape of AMIR this emitter does not expect (a compiler bug upstream)
  std::vector<std::string> textDefaults;     // per parameter: a string parameter's default (main bodies)
  const StringInterner* strings_ = nullptr;  // names for messages

  // ---- flow.cpp: The shape of a kernel
  CfgFn(Unit& unit, const AmirModule& module, const CfgDeps& deps, const NodeTable* table, Variant variant,
        const std::string& name, bool lanes = false, const NoisePlan* noise = nullptr, Device device = Device::None);
  void emit();

  // ---- cache.cpp: What the card decides (SetupPlan)
  void emitCache();
  void potentialTangents(uint32_t i, const ir::Inst& in);
  void linearTangents(uint32_t i);
  LLVMValueRef linearCharge(uint32_t i, uint32_t u);
  LLVMValueRef cardEntry(const SetupPlan::Entry& e, std::span<const uint32_t> contributions);
  void emitWarm();
  void callWarm(LLVMValueRef card, LLVMValueRef own, LLVMValueRef potential, LLVMValueRef to);
  void chooseWarm();
  LLVMValueRef warmCell(uint32_t cell);
  bool readCached(uint32_t i);
  std::pair<LLVMValueRef, uint32_t> cellOf(uint32_t cell) const;
  LLVMValueRef cachedBit(uint32_t k);

  uint32_t carriedCells() const { return std::min(M, carried); }
  bool storedBit(uint32_t id) const { return v_ != Variant::Cache && plan && plan->isBit(id); }
  bool needsEnv() const { return needsEnv_; }
  bool usesCtx() const { return usesCtx_; }

 private:
  // An alloca at the top of the entry block, from anywhere: one per call site, so that
  // SROA turns each into registers; one shared buffer with thousands of stores makes
  // InstCombine quadratic on a module flattened from a large hierarchy.
  // A call site's buffer of `count` elements: its own entry alloca, or in a large body
  // (unoptimised: no SROA, and thousands of allocas would make a huge frame) one buffer
  // per kind shared by every site, each consuming it at once.
  enum Buf { BufNums, BufStrs, BufArgs, BufPartials, BufNames, BufCount };
  // Locals of the evaluation, all in the entry block: LLVM keeps them in registers.
  struct Sum {
    LLVMValueRef mode = nullptr, value = nullptr, ok = nullptr;
    LLVMValueRef live =
        nullptr;  // 1 once a potential source got something else than a constant 0 V (only where flow_mode is wanted)
    std::vector<LLVMValueRef> tangent;  // parallel to the dependence set
    // A branch equation's: with tangents in vectors, per group in place of `tangent`; the charge of the
    // folded ddt values, its tangents likewise (parallel to CfgDeps::branchQ, or per group).
    std::vector<LLVMValueRef> groups, qTangent, qGroups;
    LLVMValueRef charge = nullptr;
    template <class F>
    void cells(F&& f) const {
      if (charge) f(charge, false);
      for (LLVMValueRef t : tangent) f(t, false);
      for (LLVMValueRef t : qTangent) f(t, false);
      for (LLVMValueRef t : groups) f(t, true);
      for (LLVMValueRef t : qGroups) f(t, true);
    }
  };
  struct MemVar {
    uint32_t first = 0, count = 0, deps = 0;
    LLVMValueRef tangents = nullptr;  // [count][deps]; with tangents in vectors: of vectors, one per entry of `groups`
    std::vector<uint32_t> groups;
  };
  // The value of a pure built-in (evalBuiltin, evalBuiltinN) and its partial derivatives
  // (builtinPartials), operation for operation. EXTEND(builtin).
  struct Math {
    LLVMValueRef v = nullptr, dx = nullptr, dy = nullptr;  // dx, dy null: a constant 0 partial
  };
  // What the structure of a value says at every bias, a few levels deep (a NaN aside: then the evaluation is lost).
  // NotNegative: >= 0 (or -0). Positive: at least kLeast.
  enum class Range : uint8_t { Any, NotNegative, Positive };
  // The cell a load or a store addresses. Without an index: known here. With one: the
  // index is checked as the interpreter checks it; outside the variable a load yields the
  // element type's default and a store does nothing (lang-analog2: no error).
  struct Cell {
    uint64_t fixed = 0;                                  // the variable's first cell
    LLVMValueRef dynamic = nullptr, inBounds = nullptr;  // the cell (index within the variable), or null
  };
  // An argument list as vams_arg cells (the interpreter's argOf).
  // An argument list as vams_arg cells (the interpreter's argOf), compactly: a constant
  // template of the cells (kinds, flags, widths, constants) and, for the cells whose value
  // is computed, the value in this call site's own buffers (numbers, strings) at the
  // same index; vams_dev_task / vams_dev_call (runtime/vams_device.c) assemble the cells
  // and call the library. A flattened hierarchy has thousands of such call sites: a few
  // instructions each instead of tens. Returns the template and the count.
  struct ArgList {
    LLVMValueRef tmpl, nums, strs;
    uint32_t n;
  };
  struct Limited {
    LLVMValueRef value, seed, moved;  // the limited value, the first iterate's, whether the function says it moved
  };
  // The charge Q of a value linear in folded ddt values: Q(ddt(x)) = x, Q(u + v) =
  // Q(u) + Q(v), Q(k u) = k Q(u) with k decided by the card, Q(c ? u : v) = c ? Q(u) :
  // Q(v); a value without ddt has none. Tangents parallel to D.qdep.
  struct Charge {
    LLVMValueRef v = nullptr;
    std::vector<LLVMValueRef> t;
    std::vector<LLVMValueRef> g;  // in place of t with tangents in vectors: per group, null for 0
  };
  // What a lane kernel adds up stays in locals until the end: LLVM does not know that two columns of a batch are
  // different memory (the stride is a parameter), so every term of a sum in an array would be loaded and stored. Not in a
  // long model (kManySums).
  std::unordered_map<LLVMValueRef, std::vector<LLVMValueRef>>
      local_;  // per output array: an alloca per element, null: there is none
  // A partial scales a vector per operand and group: one splat per block.
  std::unordered_map<LLVMValueRef, std::pair<LLVMBasicBlockRef, LLVMValueRef>> splats_;
  // Sets the tangents of `i`, one per unknown of its dependence set.
  // A value that reads the nets a and c through V(a, c) alone has d/dV(c) = -d/dV(a): per value and unknown it depends on, the
  // earlier one whose derivative this one's is with its sign turned, or kNone32. Rounding knows no sign, so the bits are those of the
  // derivative computed apart; but for a zero's sign, which the sums of the outputs lose (they start at +0): not with equations, whose
  // rows need not. For lanes: one instance has its derivatives in vectors, where a turned one costs nothing.
  std::vector<Set> turned_;
  static constexpr double kLeast = 1e-100;
  Unit& x;
  LLVMBuilderRef b;
  const AmirModule& m;
  const ir::Body& body;
  const CfgDeps& D;
  const NodeTable* T_;
  Variant v_;
  const uint32_t U, M;
  std::vector<LLVMValueRef> val_;
  std::vector<std::vector<LLVMValueRef>> tan_;  // per instruction, parallel to its dependence set
  // What this kernel emits at all (live_), the values whose tangents something reads
  // (tanNeeded_), and the i1 a 0.0/1.0 was made from (flag_). LLVM would delete the rest,
  // but only after paying for it: a kernel over the split limit (llvm_split.cpp) is cut or
  // optimised less, so unread derivatives cost run time too.
  std::vector<uint8_t> live_, tanNeeded_;
  std::vector<LLVMValueRef> flag_;
  std::vector<LLVMBasicBlockRef> last_;
  LLVMBasicBlockRef finish_ = nullptr;
  bool domainChecks_ =
      false;  // math functions or `%` (point form; node form with the run-time library): vams_sys_domain_error
  LLVMValueRef steps_ = nullptr;  // instructions run in loops in this evaluation (AmirMachine::stepLimit)
  std::vector<MemVar> mem_;
  std::vector<Sum> branch_, probe_, sum_;
  std::vector<uint32_t> opSites_;  // state slots of the operator call sites
  std::vector<uint8_t> spilled_;   // per instruction: lives in a stack slot (computeSpills)
  std::vector<LLVMValueRef> valSlot_;
  std::vector<std::vector<LLVMValueRef>> tanSlot_;
  std::map<std::pair<uint32_t, int>, std::vector<LLVMValueRef>>
      phiIn_;  // (phi, side) -> its input loaded in the predecessor
  bool usesCtx_ = false, needsEnv_ = false;
  bool tells_ = false;  // display tasks that only leave a note (ir::kToldLater)
  bool lanes_ = false, device_ = false, dense_ = false, usesBound_ = false;
  LLVMValueRef envStride_ = nullptr;                     // of the arrays that stand for vams_env
  std::unordered_map<size_t, LLVMValueRef> groupField_;  // dense: the parameter for a field of vams_lane_env
  std::vector<uint32_t> given_;                          // dense: the parameters param_given has a row for
  LLVMValueRef cardShift_ = nullptr, effects_ = nullptr,
               bound_ = nullptr;  // device: VAMS_STATUS_* of tasks and $limit; the smallest $bound_step
  std::vector<std::string> simparams_;
  const NoisePlan* noise_ = nullptr;
  LLVMValueRef lane_ = nullptr, stride_ = nullptr;
  LLVMValueRef mode_ = nullptr;  // point form: the flags parameter (small signal: the mode)
  LLVMTypeRef strTy = nullptr;
  LLVMValueRef cache = nullptr;
  LLVMValueRef env = nullptr, step = nullptr, ctx = nullptr, opAcc = nullptr, opNext = nullptr, given = nullptr,
               ports = nullptr;
  // The contract's outputs (node form): built locally, copied to vams_env at the end.
  LLVMValueRef cardCache_ = nullptr;                     // the block of SetupPlan::card
  LLVMValueRef warmAt_ = nullptr, warmTo_ = nullptr;     // Variant::Warm: V(pivot), the cells it writes
  LLVMValueRef warmCard_ = nullptr, warmOwn_ = nullptr;  // where this evaluation reads the warm cells
  LLVMValueRef limRhs_ = nullptr, limQ_ = nullptr, noiseBuf_ = nullptr, acBuf_ = nullptr, flowBuf_ = nullptr;
  LLVMValueRef noiseProbe_ = nullptr, noiseSums_ = nullptr, noiseArgs_ = nullptr;
  LLVMBasicBlockRef entry_ = nullptr;
  std::array<LLVMValueRef, 5> shared_{};
  LLVMValueRef dynCoef_ = nullptr, dynSite_ = nullptr, dynDx_ = nullptr,
               dynOut_ = nullptr;  // absdelay: [row][site], [site]{td, partial}, [entry]
  // Set-up code (Variant::Setup): the card's values and texts in, the parameter vector and texts out.
  LLVMValueRef paramIn_ = nullptr, paramInText_ = nullptr, paramText_ = nullptr, refused_ = nullptr;
  std::vector<LLVMValueRef> delta_;  // per $limit site: lim - access of this pass
  // String variables that keep their value: their lengths (stringCells)
  LLVMValueRef memLen_ = nullptr;
  uint32_t lenCells_ = 0, lenBase_ = 0;
  uint32_t H_ = 0;  // point form: where the ddt history starts (after the memory and the lengths)
  std::vector<uint32_t> lenOf_;
  LLVMValueRef X = nullptr, P = nullptr, temperature = nullptr, abstime = nullptr, dt = nullptr, prev = nullptr,
               next = nullptr, RES = nullptr, CHG = nullptr, JR = nullptr, JQ = nullptr, zero = nullptr, one = nullptr,
               status = nullptr, passes = nullptr, memory = nullptr;

  // ---- flow.cpp: The shape of a kernel
  void computeSpills();
  void spillStore(uint32_t i);
  void phiInputs(uint32_t from, uint32_t to);
  void computeLiveness();
  void backEdge(uint32_t k, uint32_t to);

  // ---- cache.cpp: What the card decides (SetupPlan)
  const SetupPlan::Entry* cardEntryOf(bool react, const NodeEntry& e) const;

  // ---- memory.cpp: Memory of a kernel
  LLVMValueRef at(LLVMValueRef base, uint64_t element);
  LLVMValueRef address(LLVMValueRef base, uint64_t element);
  bool soa(LLVMValueRef base) const;
  LLVMValueRef element(LLVMValueRef base, uint64_t first, LLVMValueRef k);
  LLVMValueRef aligned(LLVMValueRef access);
  void store(LLVMValueRef v, LLVMValueRef ptr);
  void copy(LLVMValueRef to, uint64_t toAt, LLVMValueRef from, uint64_t fromAt, uint64_t count);
  void clear(LLVMValueRef base, uint64_t first, uint64_t count);
  LLVMValueRef buffer(Buf kind, LLVMTypeRef elem, uint64_t count, const char* name);
  LLVMValueRef entryAlloca(LLVMTypeRef ty, const char* name);
  void add(LLVMValueRef ptr, LLVMValueRef v, bool negative);
  void allocate();
  Cell memoryCell(uint32_t i, const ir::Inst& in);
  LLVMValueRef lengthCell(uint32_t var, const Cell& cell);
  LLVMValueRef loadString(LLVMValueRef cellPtr, LLVMValueRef lenPtr);
  void storeString(LLVMValueRef v, LLVMValueRef cellPtr, LLVMValueRef lenPtr);
  LLVMValueRef memTangent(uint32_t var, const Cell& cell, uint32_t k);
  void loadTangents(uint32_t i, uint32_t var, const Cell& cell);

  // ---- outputs.cpp: What an evaluation answers
  void clearOutputs();
  void localOutputs();
  void writeOutputs();
  LLVMValueRef jacobian(uint32_t row, uint32_t col);
  uint32_t entryOf(uint32_t row, uint32_t col) const;
  void addJacobian(uint32_t row, uint32_t col, LLVMValueRef v, bool negative);
  void auxRow(uint32_t pos, uint32_t neg, uint32_t col, LLVMValueRef t, bool negative);
  void allocateRows();
  void addRow(std::vector<LLVMValueRef>& rows, uint32_t row, uint32_t g, LLVMValueRef v, bool negative);
  void writeRows();
  void finish(LLVMBasicBlockRef pass);
  void copyOut();

  // ---- tangents.cpp: Derivatives in forward mode
  LLVMValueRef value(uint32_t user, uint32_t id);
  LLVMValueRef tangent(uint32_t id, uint32_t u);
  LLVMValueRef vectorOf(uint32_t id, uint32_t g);
  bool inGroup(const Set& d, uint32_t g) const;
  void seal(uint32_t i);
  LLVMValueRef scaledVector(LLVMValueRef k, LLVMValueRef t, bool finite);
  LLVMValueRef splatOf(LLVMValueRef k);
  LLVMValueRef addVector(LLVMValueRef a, LLVMValueRef c, bool minus = false);
  void chooseTangentLanes();
  bool isTurned(uint32_t i, size_t k) const;
  void findTurned();
  LLVMValueRef plus(LLVMValueRef a, LLVMValueRef c, bool minus = false);
  void lin(uint32_t i, uint32_t a, LLVMValueRef ka, bool fa, uint32_t c = kNone32, LLVMValueRef kb = nullptr,
           bool fb = false);
  LLVMValueRef scaled(LLVMValueRef k, LLVMValueRef t, bool finite = false);
  void quotient(uint32_t i, uint32_t a, uint32_t c, LLVMValueRef v, LLVMValueRef y);
  void sum(uint32_t i, uint32_t a, uint32_t c, bool minus);
  void follow(uint32_t i, uint32_t a);
  LLVMValueRef gainColumn(uint32_t a, uint32_t u, LLVMValueRef re, LLVMValueRef im);
  void acGain(uint32_t i, uint32_t a, LLVMValueRef re, LLVMValueRef im);

  // ---- arithmetic.cpp: Arithmetic in LLVM IR with the bits of the interpreter
  LLVMValueRef truth(uint32_t user, uint32_t id);
  LLVMValueRef libm(const char* name, LLVMValueRef a, LLVMValueRef c = nullptr);
  LLVMValueRef intModulus(LLVMValueRef a, LLVMValueRef y);
  LLVMValueRef intrinsic(const char* name, LLVMValueRef v);
  LLVMValueRef select(LLVMValueRef c, LLVMValueRef a, LLVMValueRef e);
  LLVMValueRef wrap32(LLVMValueRef v);
  LLVMValueRef bits(LLVMValueRef v);
  LLVMValueRef realToInt32(LLVMValueRef v);
  bool longArith(uint32_t i, const ir::Inst& in);
  LLVMValueRef powInt32(LLVMValueRef a, LLVMValueRef y);
  LLVMTypeRef powInt64Type();
  LLVMValueRef powInt64();
  LLVMValueRef powSlope(LLVMValueRef a, LLVMValueRef y, LLVMValueRef v);
  static bool finiteSlope(Builtin bi);
  Range range(uint32_t id, int depth = 6) const;
  bool finiteSlope(Builtin bi, uint32_t a, uint32_t y = kNone32) const;
  Math math(Builtin bi, LLVMValueRef a, LLVMValueRef y, bool derivatives, bool second = true, bool positive = false);
  LLVMValueRef flagNumber(uint32_t i, LLVMValueRef flag);

  // ---- instructions.cpp: One AMIR instruction (inst), as AmirMachine
  void inst(uint32_t i, const ir::Inst& in);
  void same(uint32_t i, const ir::Inst& in);
  void compare(uint32_t i, const ir::Inst& in, LLVMRealPredicate p);
  void ddt(uint32_t i, const ir::Inst& in);

  // ---- calls.cpp: Calls of the run-time library (runtime/vams_sim.h, vams_device.h)
  LLVMValueRef bytes(LLVMValueRef base, size_t offset);
  LLVMValueRef loadField(LLVMValueRef base, size_t offset, LLVMTypeRef ty);
  void storeField(LLVMValueRef v, LLVMValueRef base, size_t offset, unsigned align);
  LLVMValueRef runtime(const char* name, LLVMTypeRef result, std::initializer_list<LLVMValueRef> args);
  LLVMValueRef textOf(LLVMValueRef table, uint32_t k, std::string_view fallback = {});
  LLVMValueRef paramText(uint32_t k);
  LLVMValueRef stringConstant(std::string_view text);
  void stringsEqual(uint32_t i, const ir::Inst& in, bool negate);
  std::pair<LLVMValueRef, uint32_t> stringArray(uint32_t i, const std::vector<uint32_t>& cells);
  ArgList argCells(uint32_t i, const std::vector<uint32_t>& cells);
  LLVMValueRef functionAddress(const char* name);
  std::vector<uint32_t> cellsOf(const ir::Inst& in) const;
  void callOp(uint32_t i, const ir::Inst& in);
  void limit(uint32_t i, const std::vector<uint32_t>& cells);
  void tableModel(uint32_t i, const ir::Inst& in, const std::vector<uint32_t>& cells);
  void callImpure(uint32_t i, const ir::Inst& in, const std::vector<uint32_t>& cells);
  bool simparam(uint32_t i, const std::vector<uint32_t>& cells);
  void sysTask(const ir::Inst& in);
  void checkDomain(uint32_t i, const ir::Inst& in);
  void domain(Builtin bi, LLVMValueRef a, LLVMValueRef y);
  void domainCall(uint32_t fn, LLVMValueRef a, LLVMValueRef y);
  void noiseSite(uint32_t i, const ir::Inst& in);
  void callN(uint32_t i, const ir::Inst& in);
  void smallSignal(uint32_t i, Builtin bi, const std::vector<uint32_t>& cells);

  // ---- device.cpp: Kernels without the run-time library (a GPU's, a batch's)
  void enterDevice();
  LLVMValueRef finalStatus();
  LLVMValueRef laneWord(size_t field);
  LLVMValueRef laneAt(LLVMTypeRef ty, LLVMValueRef base, LLVMValueRef k, LLVMValueRef shift = nullptr);
  LLVMValueRef analysisIn(const std::vector<uint32_t>& cells);
  void deviceCall(uint32_t i, Builtin bi, const std::vector<uint32_t>& cells);
  void deviceTask(SysTask t, const std::vector<uint32_t>& cells);
  LLVMValueRef deviceLimit(uint32_t site, uint32_t kind, LLVMValueRef access, LLVMValueRef args, uint32_t n);
  Limited limitFunction(uint32_t kind, LLVMValueRef vnew, LLVMValueRef vold, LLVMValueRef args);

  // ---- branches.cpp: Contributions
  void stamp(uint32_t pos, uint32_t neg, LLVMValueRef v, uint32_t source);
  Charge charge(uint32_t i);
  Charge vectorCharge(uint32_t i, const ir::Inst& in);
  void contribute(const ir::Inst& in, bool flow);
  void contributeIndirect(const ir::Inst& in);
  void addToBranch(uint32_t k, LLVMValueRef same, LLVMValueRef v, uint32_t vi, bool reversed);
  void contributeKeyed(const ir::Inst& in);
  void contributeTo(uint32_t pos, uint32_t neg, uint32_t vi, bool flow, uint32_t k, uint32_t probe, bool reversed);
  void flowMode(uint32_t k);
  void stampBranch(uint32_t k, uint32_t pos, uint32_t neg);

  bool point() const { return v_ == Variant::Point || v_ == Variant::SmallSignal; }
  bool ss() const { return v_ == Variant::SmallSignal; }
  uint32_t cols() const { return ss() ? 2 * (U + 1) : U; }  // point form: Jacobian columns
  bool setup() const { return v_ == Variant::Setup; }
  bool reactive() const { return v_ == Variant::Nodes; }
  void fail(const std::string& why) {
    if (error.empty()) error = why;
  }
  LLVMBasicBlockRef block(const char* name) { return LLVMAppendBasicBlockInContext(x.c, fn, name); }
  LLVMValueRef atDynamic(LLVMValueRef base, LLVMValueRef index) { return LLVMBuildGEP2(b, x.f64, base, &index, 1, ""); }
  LLVMValueRef load(LLVMValueRef ptr) { return aligned(LLVMBuildLoad2(b, x.f64, ptr, "")); }
  LLVMValueRef loadAt(LLVMValueRef base, uint64_t element) { return load(at(base, element)); }
  void storeAt(LLVMValueRef v, LLVMValueRef base, uint64_t element) { store(v, at(base, element)); }
  LLVMValueRef slot() { return LLVMBuildAlloca(b, x.f64, ""); }
  // ---- tangents in vectors ------------------------------------------------------------------------
  // One instance's kernel: the same operation goes along every unknown, so a value's tangent is one
  // vector (or a few) with a lane per unknown, in the same lane for every value: no shuffles between
  // operations. A lane outside a value's dependence set holds 0 and stays 0 (`scaled`), so the numbers are
  // those of the scalar form (a zero's sign aside, which no output keeps: every sum starts at +0).
  // Only values and unknowns that go together share vectors; W_ = 0: scalars (a lane kernel's vectors are its
  // instances, the point form is the interpreter's).
  LLVMValueRef lane(LLVMValueRef v, uint32_t u) {
    return v ? LLVMBuildExtractElement(b, v, x.ci32(place_[u] % W_), "") : zero;
  }
  LLVMValueRef zeros() const { return LLVMConstNull(x.vec(W_)); }
  LLVMValueRef orZeros(LLVMValueRef v) const { return v ? v : zeros(); }
  LLVMValueRef loadVector(LLVMValueRef ptr) { return LLVMBuildLoad2(b, x.vec(W_), ptr, ""); }
  bool usesPlace(uint32_t u) const { return u < used_.size() && used_[u]; }
  LLVMTypeRef valueType(uint32_t id) const { return body.insts[id].type == Type::String ? strTy : x.f64; }
  const Set& deps(uint32_t i) const { return D.dep[i]; }
  LLVMValueRef opposite(LLVMValueRef t) { return !t || isZero(t) ? t : fneg(t); }
  // Type::Long: the 64 bits of a two's complement integer in the double slot (base/int_semantics.h).
  bool isLong(uint32_t id) const { return id < body.insts.size() && body.insts[id].type == Type::Long; }
  LLVMValueRef longOf(LLVMValueRef slot) { return LLVMBuildBitCast(b, slot, x.i64, ""); }
  LLVMValueRef longSlot(LLVMValueRef v) { return LLVMBuildBitCast(b, v, x.f64, ""); }
  LLVMValueRef longFlag(LLVMValueRef flag) { return longSlot(LLVMBuildZExt(b, flag, x.i64, "")); }
  LLVMValueRef number(LLVMValueRef flag) { return LLVMBuildUIToFP(b, flag, x.f64, ""); }  // a C comparison as 0.0 / 1.0
  bool isZero(LLVMValueRef v) const { return LLVMIsAConstantFP(v) && LLVMIsNull(v); }
  LLVMValueRef fdiv(LLVMValueRef a, LLVMValueRef c) { return x.fp(LLVMBuildFDiv(b, a, c, "")); }
  LLVMValueRef fmul(LLVMValueRef a, LLVMValueRef c) { return x.fp(LLVMBuildFMul(b, a, c, "")); }
  LLVMValueRef fadd(LLVMValueRef a, LLVMValueRef c) { return x.fp(LLVMBuildFAdd(b, a, c, "")); }
  LLVMValueRef fsub(LLVMValueRef a, LLVMValueRef c) { return x.fp(LLVMBuildFSub(b, a, c, "")); }
  LLVMValueRef fneg(LLVMValueRef a) { return x.fp(LLVMBuildFNeg(b, a, "")); }
  LLVMValueRef less(LLVMValueRef a, LLVMValueRef c) { return LLVMBuildFCmp(b, LLVMRealOLT, a, c, ""); }
  LLVMValueRef greater(LLVMValueRef a, LLVMValueRef c) { return LLVMBuildFCmp(b, LLVMRealOGT, a, c, ""); }
  LLVMValueRef c(double v) { return LLVMConstReal(x.f64, v); }
  // realToInt64 (i64): rounded half away from zero, saturating, NaN 0 (llvm.fptosi.sat).
  LLVMValueRef realToInt64(LLVMValueRef v) { return bits(intrinsic("llvm.round", v)); }
  LLVMValueRef opState(LLVMValueRef array, uint32_t site) { return bytes(array, size_t(site) * sizeof(vams_op_state)); }
  // Before everything that reads or writes the context: vams_ctx_begin, once per pass (vams_env.ctx_used).
  void useCtx() { runtime("vams_dev_ctx_use", x.voidTy, {env}); }
  void effect(LLVMValueRef bits) { store(LLVMBuildOr(b, LLVMBuildLoad2(b, x.i32, effects_, ""), bits, ""), effects_); }
  LLVMValueRef flagWord(size_t field) { return LLVMBuildICmp(b, LLVMIntNE, laneWord(field), x.ci32(0), ""); }
  // std::max(a, b) as the interpreter writes it: a < b ? b : a.
  LLVMValueRef maxOf(LLVMValueRef a, LLVMValueRef y) { return select(less(a, y), y, a); }
  // count elements one by one (a lane kernel's struct of arrays is not contiguous)
  template <typename F>
  void elements(uint64_t count, F&& each) {
    if (count <= 16) {
      for (uint64_t k = 0; k < count; ++k) each(x.ci64(k));
      return;
    }
    LLVMBasicBlockRef from = LLVMGetInsertBlock(b), loop = block("elements"), after = block("elements.done");
    LLVMBuildBr(b, loop);
    LLVMPositionBuilderAtEnd(b, loop);
    LLVMValueRef k = LLVMBuildPhi(b, x.i64, "k");
    each(k);
    LLVMValueRef k1 = LLVMBuildAdd(b, k, x.ci64(1), ""), zero64 = x.ci64(0);
    LLVMBasicBlockRef end = LLVMGetInsertBlock(b);
    LLVMAddIncoming(k, &zero64, &from, 1);
    LLVMAddIncoming(k, &k1, &end, 1);
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, k1, x.ci64(count), ""), loop, after);
    LLVMPositionBuilderAtEnd(b, after);
  }
  template <class F>
  LLVMValueRef gathered(const Set& d, uint32_t g, F&& scalar) {
    LLVMValueRef v = nullptr;
    for (size_t k = 0; k < d.size(); ++k)
      if (place_[d[k]] / W_ == g) v = LLVMBuildInsertElement(b, orZeros(v), scalar(k), x.ci32(place_[d[k]] % W_), "");
    return v;
  }
  // make(g): group g's vector, or null for 0
  template <class F>
  void vectors(uint32_t i, F&& make) {
    vec_[i].assign(groups_, nullptr);
    if (!tanNeeded_[i]) return;
    for (uint32_t g = 0; g < groups_; ++g)
      if (inGroup(D.dep[i], g)) vec_[i][g] = make(g);
  }
  template <class F>
  void tangents(uint32_t i, F&& make) {
    tan_[i].clear();
    if (!tanNeeded_[i]) return;  // nothing reads a tangent of this value
    const Set& d = D.dep[i];
    for (size_t k = 0; k < d.size(); ++k)
      tan_[i].push_back(isTurned(i, k) ? opposite(tan_[i][turned_[i][k]]) : make(d[k]));
    seal(i);
  }
  template <class F>
  void whenCtxUsed(F&& then) {
    LLVMBasicBlockRef used = block("ctx_used"), go = block("ctx_clean");
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntNE, loadField(env, offsetof(vams_env, ctx_used), x.i32), x.ci32(0), ""),
                    used, go);
    LLVMPositionBuilderAtEnd(b, used);
    then();
    LLVMBuildBr(b, go);
    LLVMPositionBuilderAtEnd(b, go);
  }
  // sum over k of partials[k] * d(cells[k]): the interpreter's accumulation, a zero partial skipped.
  template <class Partial>
  void chain(uint32_t i, const std::vector<uint32_t>& cells, Partial&& partial) {
    tangents(i, [&](uint32_t u) {
      LLVMValueRef t = zero;
      for (size_t k = 0; k < cells.size(); ++k) {
        LLVMValueRef p = partial(k);
        if (!p) continue;
        t = select(LLVMBuildFCmp(b, LLVMRealOEQ, p, zero, ""), t, fadd(t, scaled(p, tangent(cells[k], u))));
      }
      return t;
    });
  }
  // `made(array)` where vams_lane_env has the array, else `fallback`.
  template <class F>
  LLVMValueRef laneInput(size_t field, LLVMValueRef fallback, F&& made) {
    if (dense_) return made(groupField_.at(field));
    LLVMValueRef array = loadField(env, field, x.ptr);
    LLVMBasicBlockRef from = LLVMGetInsertBlock(b), read = block("given"), join = block("input");
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, array, LLVMConstNull(x.ptr), ""), join, read);
    LLVMPositionBuilderAtEnd(b, read);
    LLVMValueRef v = made(array);
    LLVMBasicBlockRef readEnd = LLVMGetInsertBlock(b);
    LLVMBuildBr(b, join);
    LLVMPositionBuilderAtEnd(b, join);
    LLVMValueRef phi = LLVMBuildPhi(b, x.f64, "");
    LLVMAddIncoming(phi, &fallback, &from, 1);
    LLVMAddIncoming(phi, &v, &readEnd, 1);
    return phi;
  }
};

}  // namespace vams::be
