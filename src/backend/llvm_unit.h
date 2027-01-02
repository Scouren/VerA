// Shared by the files of the LLVM back end (llvm_codegen.cpp: kernels and descriptors;
// osdi.cpp: the OSDI 0.4 interface): one LLVM module with its context, builder and the
// handful of types and helpers every emitter needs. Not a public header.
#pragma once
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <format>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "../../runtime/vams_device.h"
#include "vams/backend/codegen.h"
#include "vams/backend/llvm_c.h"
#include "vams/ir/noise.h"
#include "vams/sema/builtins.h"

struct vams_dev_layout;  // runtime/vams_device.h

namespace vams::be {

// A switch of the tests: the first character the environment has for `name`, else 0.
inline char testSwitch(const char* name) {
  const char* v = std::getenv(name);
  return v ? v[0] : '\0';
}

void initLlvm();  // initialises the host's LLVM target once (llvm_codegen.cpp)
// LLVM's remarks and warnings (a loop the vectoriser was asked to vectorise and could not,
// kernel/ ) are not the user's business; errors are printed as LLVM
// prints them.
inline void quietDiagnostics(LLVMContextRef c) {
  LLVMContextSetDiagnosticHandler(
      c,
      [](LLVMDiagnosticInfoRef di, void*) {
        if (LLVMGetDiagInfoSeverity(di) != LLVMDSError) return;
        char* text = LLVMGetDiagInfoDescription(di);
        std::fprintf(stderr, "LLVM: %s\n", text ? text : "");
        LLVMDisposeMessage(text);
      },
      nullptr);
}

inline std::string takeMessage(char* message) {
  std::string s = message ? message : "";
  if (message) LLVMDisposeMessage(message);
  return s;
}

struct Unit;
// The math functions of generated code (gm_ir.cpp): VerA's own library as LLVM IR in the
// module that uses it, the same bits as src/gm gives the interpreter, at 1, 2, 4 or 8 lanes.
// Names as in vams_gm.h without the prefix ("exp", "log", "fmod", ...).
std::string_view mathName(Builtin b);  // empty: not a library function (a single instruction, or no function of reals)
LLVMValueRef mathFunction(Unit& x, std::string_view name, unsigned lanes);
// log of a number known to be positive and not subnormal, for lanes: without what the others need. Targets with fma only.
inline constexpr std::string_view kLogPositive = "log_positive";
// Without tables and without most special cases, within 1.1 ulp (gm_kernels.h): for kernels by shape.
inline constexpr std::string_view kExpStraight = "exp_straight", kLogStraight = "log_straight",
                                  kLogStraightPositive = "log_straight_positive";
LLVMValueRef keptMath(Unit& x, std::string_view name, LLVMValueRef a,
                      LLVMValueRef c);                 // one lane, a call that keeps the vector registers, or null
std::string_view mathCallee(std::string_view symbol);  // the function a one-lane callee is ("exp"), or empty
LLVMValueRef callMath(Unit& x, std::string_view name, LLVMValueRef a, LLVMValueRef c,
                      unsigned lanes);  // c: null for one argument
void limitMathInlining(Unit& x);        // before the passes
// llvm_compile.cpp: LLVM's parts of a compilation.
LLVMCodeGenOptLevel codeGenLevel(int optLevel);
LLVMTargetMachineRef targetMachine(const TargetInfo& t, LLVMCodeGenOptLevel level, std::string& error);  // null: error
std::string runPasses(LLVMModuleRef mod, const char* pipeline, LLVMTargetMachineRef tm);                 // the error
std::string invalidity(LLVMModuleRef mod, std::string_view what);  // "" if the verifier finds nothing
std::string textOf(LLVMModuleRef mod);
const std::string& llvmIdentity();  // of a cache key: LLVM's version, its build, its command line
// sqrt and abs are single instructions at any width: LLVM's intrinsic, else null.
const char* mathIntrinsic(Builtin b);

// Metadata of an instruction that gives an address: nothing behind it is written from there to the end of the function. LLVM has no such
// fact for an address that was loaded; order.cpp then moves and repeats the loads through it as those of a readonly argument.
inline constexpr std::string_view kFixedArray = "vera.fixed";
// ---- one LLVM module ------------------------------------------------------------------------
struct Unit {
  std::string tag = "unit";                // a name of this unit's own: symbols its modules share are `vera.<tag>.*`
  std::unordered_set<LLVMValueRef> parts;  // the functions cut out of large ones (llvm_split.cpp)
  uint32_t terminals = kNone32;  // of the module being emitted, for an OSDI library and --emit=core
                                 // (kernel/node_table.cpp directBranches); kNone32: not said
  bool core = false;       // for --emit=core: $limit gives its arguments, not a limited value (KernelEmitter::deviceLimit)
  bool digital = false;    // the kernel and the processes of a design
  bool largeBody = false;  // a kernel is compiled `optnone` (kernel/): the unit's machine code at -O0 too
  const CodegenOptions& opt;
  const TargetInfo& target;
  LLVMContextRef c = LLVMContextCreate();
  LLVMModuleRef mod = LLVMModuleCreateWithNameInContext("vera", c);
  LLVMBuilderRef b = LLVMCreateBuilderInContext(c);
  LLVMTypeRef f64 = LLVMDoubleTypeInContext(c), i1 = LLVMInt1TypeInContext(c), i8 = LLVMInt8TypeInContext(c),
              i32 = LLVMInt32TypeInContext(c), i64 = LLVMInt64TypeInContext(c), ptr = LLVMPointerTypeInContext(c, 0),
              voidTy = LLVMVoidTypeInContext(c);
  mutable std::vector<std::pair<std::string, unsigned>> kinds;  // of attributes: LLVM looks a name up in all it knows

  Unit(const CodegenOptions& o, const TargetInfo& t) : opt(o), target(t) {
    LLVMSetTarget(mod, t.triple.c_str());
    quietDiagnostics(c);
  }
  ~Unit() {
    LLVMDisposeBuilder(b);
    LLVMDisposeModule(mod);
    LLVMContextDispose(c);
  }
  Unit(const Unit&) = delete;

  LLVMTypeRef vec(unsigned lanes) const { return lanes == 1 ? f64 : LLVMVectorType(f64, lanes); }
  LLVMValueRef ci32(uint64_t v) const { return LLVMConstInt(i32, v, 0); }
  LLVMValueRef ci64(uint64_t v) const { return LLVMConstInt(i64, v, 0); }
  LLVMValueRef constF(double v, unsigned lanes) const {
    LLVMValueRef s = LLVMConstReal(f64, v);
    if (lanes == 1) return s;
    std::array<LLVMValueRef, 8> e;
    e.fill(s);
    return LLVMConstVector(e.data(), lanes);
  }
  // --fast-math: every floating-point instruction gets all fast-math flags. Otherwise none gets
  // any: arithmetic is strict IEEE and nothing is contracted, a derivative's neither, so that
  // eval_nodes, eval_nodes_batch, a GPU's kernel and the interpreter compute the same bits on
  // every CPU and with every LLVM (docs/backend.md).
  LLVMValueRef fp(LLVMValueRef v) const {
    if (opt.fastMath && LLVMCanValueUseFastMathFlags(v)) LLVMSetFastMathFlags(v, LLVMFastMathAll);
    return v;
  }
  LLVMValueRef splat(LLVMValueRef scalar, unsigned lanes) const {
    if (lanes == 1) return scalar;
    LLVMValueRef v = LLVMBuildInsertElement(b, LLVMGetPoison(vec(lanes)), scalar, ci32(0), "");
    return LLVMBuildShuffleVector(b, v, LLVMGetPoison(vec(lanes)), LLVMConstNull(LLVMVectorType(i32, lanes)), "");
  }
  void attr(LLVMValueRef fn, unsigned index, std::string_view name, uint64_t value = 0) const {
    auto known = std::ranges::find(kinds, name, &std::pair<std::string, unsigned>::first);
    if (known == kinds.end())
      known = kinds.emplace(known, name, LLVMGetEnumAttributeKindForName(name.data(), name.size()));
    LLVMAddAttributeAtIndex(fn, index, LLVMCreateEnumAttribute(c, known->second, value));
  }
  void attr(LLVMValueRef fn, std::string_view key, std::string_view value) const {
    LLVMAddAttributeAtIndex(fn, LLVMAttributeFunctionIndex,
                            LLVMCreateStringAttribute(c, key.data(), static_cast<unsigned>(key.size()), value.data(),
                                                      static_cast<unsigned>(value.size())));
  }
  // LLVM's intrinsic `name` for the type of its first argument.
  LLVMValueRef intrinsic(std::string_view name, std::vector<LLVMValueRef> args) const {
    LLVMTypeRef over = LLVMTypeOf(args[0]);
    LLVMValueRef fn = LLVMGetIntrinsicDeclaration(mod, LLVMLookupIntrinsicID(name.data(), name.size()), &over, 1);
    return LLVMBuildCall2(b, LLVMGlobalGetValueType(fn), fn, args.data(), static_cast<unsigned>(args.size()), "");
  }
  // The value of a Math built-in on `lanes` lanes.
  LLVMValueRef callMath(Builtin bi, LLVMValueRef a, LLVMValueRef c, unsigned lanes) {
    if (bi == Builtin::Min ||
        bi == Builtin::Max)  // x < y ? x : y, the interpreter's definition; one min/max instruction
      return LLVMBuildSelect(b, fp(LLVMBuildFCmp(b, bi == Builtin::Min ? LLVMRealOLT : LLVMRealOGT, a, c, "")), a, c,
                             "");
    if (const char* name = mathIntrinsic(bi)) return fp(intrinsic(name, {a}));
    if (mathName(bi).empty()) ice("codegen: built-in without a math implementation");
    return be::callMath(*this, mathName(bi), a, c, lanes);
  }

  LLVMValueRef privateConstant(LLVMValueRef init, const char* name) const {
    LLVMValueRef g = LLVMAddGlobal(mod, LLVMTypeOf(init), name);
    LLVMSetInitializer(g, init);
    LLVMSetGlobalConstant(g, 1);
    LLVMSetLinkage(g, LLVMPrivateLinkage);
    LLVMSetUnnamedAddress(g, LLVMGlobalUnnamedAddr);
    return g;
  }
  // A symbol that other objects of the output refer to. An OSDI library exports OSDI's
  // own symbols and nothing else, so there everything VerA adds is hidden.
  void exported(LLVMValueRef global) const {
    if (opt.emit == EmitKind::Osdi) LLVMSetVisibility(global, LLVMHiddenVisibility);
  }
  // Which way a branch is expected to go.
  void weigh(LLVMValueRef br, bool yes, uint32_t odds = 2000) const {
    std::array<LLVMMetadataRef, 3> w{LLVMMDStringInContext2(c, "branch_weights", 14),
                                     LLVMValueAsMetadata(ci32(yes ? odds : 1)),
                                     LLVMValueAsMetadata(ci32(yes ? 1 : odds))};
    LLVMSetMetadata(br, LLVMGetMDKindIDInContext(c, "prof", 4),
                    LLVMMetadataAsValue(c, LLVMMDNodeInContext2(c, w.data(), w.size())));
  }
  void fixedArray(LLVMValueRef address) const {
    LLVMSetMetadata(address, LLVMGetMDKindIDInContext(c, kFixedArray.data(), static_cast<unsigned>(kFixedArray.size())),
                    LLVMMetadataAsValue(c, LLVMMDNodeInContext2(c, nullptr, 0)));
  }
  // The same address or integer, in a register, from where LLVM does not know it.
  LLVMValueRef opaque(LLVMBuilderRef at, LLVMValueRef value) const {
    constexpr std::string_view constraints = "=r,0,~{dirflag},~{fpsr},~{flags}";  // x86 names what every asm changes
    const std::string_view kept = target.triple.starts_with("x86_64") ? constraints : constraints.substr(0, 4);
    LLVMTypeRef arg = LLVMTypeOf(value), ty = LLVMFunctionType(arg, &arg, 1, 0);
    return LLVMBuildCall2(
        at, ty, LLVMGetInlineAsm(ty, "", 0, kept.data(), kept.size(), 0, 0, LLVMInlineAsmDialectATT, 0), &value, 1, "");
  }
  // A table without addresses, laid out as the C structure that reads it (runtime/*.h): one constant of bytes. With an
  // LLVM constant per element LLVM takes twice as long over a design's tables; words of 64 bits are no better than bytes.
  template <class T>
  LLVMValueRef table(const std::vector<T>& v, const char* name, unsigned align = 64) const {
    static_assert(std::is_trivially_copyable_v<T>);
    if (v.empty()) return LLVMConstNull(ptr);
    LLVMValueRef g = privateConstant(LLVMConstStringInContext(c, reinterpret_cast<const char*>(v.data()),
                                                              static_cast<unsigned>(v.size() * sizeof(T)), 1),
                                     name);
    LLVMSetAlignment(g, align);
    return g;
  }
  LLVMValueRef cstring(std::string_view s) const {
    return privateConstant(LLVMConstStringInContext(c, s.data(), static_cast<unsigned>(s.size()), 0), ".str");
  }
};

// The names of a design's nets and parameters, by the ten thousand: one constant of bytes, and addresses in it.
class Texts {
 public:
  explicit Texts(Unit& unit) : x_(unit) {}
  uint32_t put(std::string_view s) {  // where it will stand; before the first at()
    const uint32_t at = static_cast<uint32_t>(bytes_.size());
    bytes_.append(s).push_back('\0');
    return at;
  }
  LLVMValueRef at(uint32_t text) {  // kNone32: null
    if (text == kNone32) return LLVMConstNull(x_.ptr);
    if (!all_)
      all_ = x_.privateConstant(LLVMConstStringInContext(x_.c, bytes_.data(), static_cast<unsigned>(bytes_.size()), 1),
                                ".names");
    LLVMValueRef offset = x_.ci64(text);
    return LLVMConstInBoundsGEP2(x_.i8, all_, &offset, 1);
  }
  LLVMValueRef addresses(const std::vector<uint32_t>& texts, const char* name) {  // char* []
    std::vector<LLVMValueRef> e;
    for (uint32_t t : texts) e.push_back(at(t));
    return e.empty() ? LLVMConstNull(x_.ptr) : x_.privateConstant(LLVMConstArray2(x_.ptr, e.data(), e.size()), name);
  }

 private:
  Unit& x_;
  std::string bytes_;
  LLVMValueRef all_ = nullptr;
};

// The digital part of a module whose descriptor is made with its analog one.
inline std::string digitalPartSymbol(const std::string& model) {
  return "vams_digital_" + model;
}
// vams_model_<name> with only `digital` (ABI 6) set (llvm_codegen.cpp).
LLVMValueRef emitDigitalDescriptor(Unit& x, const std::string& name, const StringInterner& strings,
                                   LLVMValueRef digital);

// Verification, the cut and the partition into modules (llvm_compile.cpp): the objects'
// tasks, or the objects themselves when the cache has them all.
ObjectCode finish(Unit& x, IrDump dump, bool wantObject);
// A module in place through `default<O{optLevel}>` to an object, nothing cached (tests).
std::string compileModuleObject(LLVMModuleRef mod, const TargetInfo& target, int optLevel, std::string& error);
// A module's ThinLTO bitcode to an object, for a link without LTO.
std::string compileThinBitcode(const std::string& bitcode, const TargetInfo& target, const CodegenOptions& options,
                               ObjectCache* cache, std::string& error);

size_t instructionCount(LLVMValueRef function);
// A function with this attribute is never cut into parts (splitLargeFunctions).
inline constexpr std::string_view kWholeFunction = "vera-whole";
bool wholeFunction(LLVMValueRef function);
// No SLP vectoriser (it leaves functions with this attribute alone, in every LLVM); gone again before code generation
// (llvm_compile.cpp).
inline constexpr std::string_view kNoVectoriser = "noimplicitfloat";
// A long function that runs a few times per analysis: a module of its own, optimised lightly and compiled to
// machine code without a register allocator that takes seconds for it (llvm_partition.cpp, llvm_compile.cpp).
inline constexpr std::string_view kColdFunction = "vera-cold";
bool coldFunction(LLVMValueRef function);
// Straight code that runs once per instance and card (<m>_setup_env): cut from kSetupLimit instructions on, into
// parts of about kSetupChunk. LLVM's time for one block of 19,000 (BSIM4) grows faster than its length, and the
// parts are modules that compile next to each other; that their values go through memory costs nothing that counts.
inline constexpr std::string_view kSetupFunction = "vera-setup";
// A kernel of a digital design: cut from kCycleLimit instructions on, into parts of about kCycleChunk. The values it holds in registers are what makes it
// fast, and it is many short blocks: up to there the cut saves no time (docs/digital.md).
inline constexpr std::string_view kCycleFunction = "vera-cycle";
inline constexpr size_t kCycleLimit = 150000, kCycleChunk = 2000;
// Its version for values that may be unknown is two to six times as long: some designs stay in it (a register never given a value).
inline constexpr std::string_view kSlowCycleFunction = "vera-cycle-slow";
inline constexpr size_t kSlowCycleLimit = 40000;
// llvm_split.cpp: every function of more than `limit` instructions has its long blocks cut
// into parts of about `chunk` instructions (functions of their own: x.parts). Returns the
// parts made.
inline constexpr size_t kSplitLimit = 8000;  // instructions of a function that is not cut
size_t splitLargeFunctions(Unit& x, LLVMTargetDataRef td);
// llvm_partition.cpp: the unit as modules, each as bitcode. Image 0 is what stays in the
// unit's own module. The count and the contents depend on the unit only (never on -j).
// The measurements behind the numbers (LLVM instructions of a unit) are in docs/backend.md.
inline constexpr size_t kModuleTarget = 5000;  // a module of code
inline constexpr size_t kWholeUnit = 8000;     // a smaller unit: all its code in one module
inline constexpr size_t kDataApart = 1500;     // a smaller unit: one module, tables and code
// A kernel this long is machine code before the link, in an order of its own (order.cpp), whatever it calls: that the
// link inlines a few calls of the run-time library into it changed BSIM3 and BSIM4 by less than 1 %.
inline constexpr size_t kCompactKernel = 4000;
struct ModuleImage {
  // The bytes of a large string (a design's image). They are beside the bitcode, where the variable is poison: LLVM's
  // writer and reader of bitcode spend a hundred instructions on every one of them.
  struct Table {
    std::string variable, bytes;
  };
  std::string bitcode;
  std::vector<Table> tables;
  bool code = false;          // has functions (else: tables only)
  bool callsRuntime = false;  // calls a function of services->ltoSymbols
  bool cold = false;          // a kColdFunction
  bool compact = false;       // has the kernel of a compact model, longer than kCompactKernel
};
std::vector<ModuleImage> partitionUnit(Unit& x, LLVMTargetDataRef td);

// The number of leading nets that are ports: the terminals of the module, in port-list
// order (sema declares the ports first). 0 without declarations.
inline uint32_t portCount(const HModule* h, uint32_t numNets) {
  uint32_t n = 0;
  while (h && n < numNets && n < h->nets.size() && h->nets[n].isPort) ++n;
  return n;
}

// ---- the node form as the descriptor and OSDI publish it ---------------------------------------
// Nodes: the nets (ports first), then one per branch flow that is an unknown, then one
// implicit unknown per ddt state (kernel/).
struct NodeTable {
  uint32_t nets = 0, flows = 0, implicit = 0;
  std::vector<uint32_t> implicitNode;  // per implicit unknown: the AST node of its ddt
  uint32_t cache = 0;                  // numbers the set-up computes (vams_model.num_cache)
  uint32_t state = 0;                  // doubles of instance state the node kernels read (prev) and write (next)
  bool oneByOne = false;           // the batch kernel takes one instance at a time (unless wfv.cpp made vectors of it)
  std::vector<std::string> names;  // per node
  std::vector<uint8_t> resist, react;  // per node: does a current / a charge reach its row
  std::vector<NodeEntry> entries;      // sorted by (row, col)
  uint32_t resistEntries = 0, reactEntries = 0;
  // OSDI, a compact model: the entries that are not 0 for the default card come first, `dense` of them, sorted as all
  // are; then the others, sorted too. Bit `narrowBit` of the set-up cache says that the card makes every one of those 0
  // (CardPattern): no evaluation stores them and no callback adds them. No bit: one group.
  uint32_t dense = 0, narrowBit = kNone32;
  bool split() const { return narrowBit != kNone32; }
  bool constResist = true, constReact = true;
  std::vector<AmirModule::FlowBranch> flowBranches;
  uint32_t size() const { return nets + flows + implicit; }
  // The device contract's tables (runtime/vams_model.h, ABI 5).
  struct Limit {
    std::string function;
    uint32_t kind = 255, nargs = 0;  // vams_lim_kind
  };
  struct Source {                           // a noise or AC source: a call and the branch it reaches
    std::string name;                       // noise: the label; AC: the analysis name
    uint32_t pos = kNone32, neg = kNone32;  // nodes; kNone32 = ground
    uint32_t kind = 0, site = 0;            // VAMS_NOISE_*; which call (its index among the calls of its kind)
  };
  struct Collapsible {
    uint32_t node = 0, into = kNone32, flow = 0;
    bool direct = false;  // the flow needs no unknown (kernel/node_table.cpp directBranches): VAMS_COLLAPSE_FLOW
  };
  std::vector<Limit> limits;
  std::vector<Source> noise, ac;
  struct NoiseTerm {  // what a contribution adds to the coefficient of a source of `noise`: its slope by the call
    uint32_t contribution, call, source;
    bool reversed;
  };
  std::vector<NoiseTerm> noiseTerms;
  std::vector<Collapsible> collapsible;
  std::vector<uint32_t> stringCells;  // per string memory variable: its first length cell in the node form's state
  struct Dyn {                        // a frequency-dependent term: absdelay call `site` from column col into row
    uint32_t row = 0, col = 0, site = 0;
  };
  std::vector<Dyn> dyn;
  uint32_t dynSites = 0;
  // OSDI, a compact model: the reactive values and the simulator's pointers for them stand without holes, one per
  // entry that has the part. Per entry: its place among those; empty: its own number.
  std::vector<uint32_t> reactPlace;
  uint32_t reactAt(uint32_t e) const { return reactPlace.empty() ? e : reactPlace[e]; }
  uint32_t reactRoom() const { return static_cast<uint32_t>(reactPlace.empty() ? entries.size() : reactEntries); }
  bool readsRow =
      true;            // the kernels read parameters from the row P (false: all they need of the card is in the cache)
  uint32_t early = 0;  // cache cells that an evaluation reads as a rule: the first ones (0: all)
  uint32_t cardCache = 0,
           earlyCard =
               0;  // SetupPlan::card, and how many of those (then `early` counts the other block, its pointer included)
  bool tells = false;  // the observer makes the text of display tasks: an iterate leaves a note (vams_env.untold)
  bool quiet = false;  // ... and nothing else in an iterate uses the run-time context
  uint32_t observed =
      0;  // cells of the memory an observer writes (CfgNodeKernels::observe), of which `state` are the first; 0: there is none
};
// The op-vars of the device contract: the scalar numbers among the variables the compiled
// model keeps in its node form's state. First the output variables (LRM 3.2.1: with a desc or
// units attribute; `outputs` of them), which are what an OSDI library publishes; then the
// others, in memory order.
struct Opvars {
  struct Var {
    const AmirModule::MemoryVar* memory;
    Symbol desc, units;
  };
  std::vector<Var> vars;
  uint32_t outputs = 0;
};
inline Opvars opvarsOf(const AmirModule& m, const NodeTable& t) {
  Opvars out;
  std::vector<uint8_t> listed(m.memory.size(), 0);
  auto add = [&](uint32_t k, Symbol desc, Symbol units) {
    const AmirModule::MemoryVar& mv = m.memory[k];
    if (listed[k] || mv.count != 1 || mv.type == Type::String || mv.first >= std::max(t.state, t.observed)) return;
    listed[k] = 1;
    out.vars.push_back({&mv, desc, units});
  };
  for (const AmirModule::OutputVar& v : m.outputs)
    if (v.memory < m.memory.size()) add(v.memory, v.desc, v.units);
  out.outputs = static_cast<uint32_t>(out.vars.size());
  for (uint32_t k = 0; k < m.memory.size(); ++k) add(k, Symbol(), Symbol());
  return out;
}
// --dump=kernel: the node table, entries and binding times.
std::string describeNodeTable(const NodeTable& t);

// The OSDI side of one analog module (osdi.cpp): its node, Jacobian and parameter tables
// and the callbacks, emitted into the module's codegen unit next to the kernels they
// call. Returns what compileOsdiRegistry needs for the descriptor, or what is missing.
std::expected<OsdiModel, std::string> emitOsdiModel(Unit& x, const std::string& name, const StringInterner& strings,
                                                    const AmirModule& m, const NodeTable& nodes,
                                                    const vams_dev_layout& devLayout, bool needsEnv,
                                                    const ModelInput& in, LLVMValueRef vamsModel, LLVMValueRef observe);

// Whether this major version of LLVM (or lld) miscompiles a masked merge of bits for AVX-512
// (llvm_compile.cpp avoidMaskedMerge). 18 and 20 do, in the same 1,038 of 12,000 random cases, 23 in
// none; 19, 21 and 22 were not at hand and count as wrong: the way round is right on any.
constexpr bool wrongMaskedMerge(unsigned major) {
  return major < 23;
}

// Whether InstCombine of this major version of LLVM can go round for ever on a word that has one value of eight bits or more in several
// places (repeats.cpp). 22.1.8 and 23.1.7 do, in 4 of 1,000 random cases of that kind, 18 to 21 in none.
constexpr bool loopsOnRepeats(unsigned major) {
  return major >= 22;
}
// Keeps such words of `mod` from it, as the first passes (sroa, early-cse) leave them. Returns how many there were.
size_t freezeRepeats(LLVMModuleRef mod);
// A `freeze` in logic of single bits, from the third level on, where three or more others of that logic read it. For each `and` and `or` of bits
// InstCombine asks whether one side says something about the other (isImpliedCondition), and looks for that through six levels of such logic on
// both, once for every reader. Behind foldBits, which has to see that logic whole. With two readers, or with readers of other kinds (branches,
// selects), it saves more and costs some programs up to 2.6 % of a cycle. Returns how many.
size_t freezeDeepBits(LLVMModuleRef mod);

// Whether an opcode is a branch. Up to 22 there is one opcode, 2 (LLVMBr in the headers of the time); LLVM 23 has
// an unconditional and a conditional one, 70 and 71, and the old name is gone from its headers. How many
// successors a branch has tells the two kinds apart in every version.
inline bool isBranch(LLVMOpcode op) {
  static const unsigned major = [] {
    unsigned v = 0, minor = 0, patch = 0;
    LLVMGetVersion(&v, &minor, &patch);
    return v;
  }();
  constexpr int kBranch = 2, kUnconditional = 70, kConditional = 71;
  const int o = static_cast<int>(op);
  return o == kUnconditional || o == kConditional || (o == kBranch && major < 23);
}

// ---- kernels of device models (kernel/) -------------------------------------------------
struct CfgNodeKernels {
  NodeTable table;
  LLVMValueRef nodes = nullptr, resist = nullptr, batch = nullptr;
  LLVMValueRef setup =
      nullptr;  // (P, temperature, cache): what the card determines (table.cache numbers); null: nothing
  LLVMValueRef setupEnv = nullptr;  // the same with a vams_env, if it reads the given flags, the ports or $mfactor
  LLVMValueRef noise = nullptr;     // vams_model.eval_nodes_noise; null: there is none, or every evaluation computes it
  bool noiseState = false;          // it reads the state of the last accepted point
  // OSDI: the op-vars and noise arguments on their own (splitObservers), and the module in the order its memory has
  // then; null: every evaluation computes them.
  LLVMValueRef observe = nullptr;
  std::unique_ptr<AmirModule> whole;
};
// The node form for the instance `lane` of a struct of arrays, for a GPU's thread (internal functions): nodes and resist
// end with (env, lane, stride, the distance to the card's lane), env a vams_lane_env; setup is (P, temperature, cache, env,
// lane, stride), or null: they read no cache.
// Where a card of --emit=core has what stands behind its parameters.
struct CoreCard {
  uint32_t given, temperature,
      simparams;  // a byte per parameter; kelvin; a number per name of cfgSimparams, NaN: not said
  explicit CoreCard(size_t parameters)
      : given(static_cast<uint32_t>(parameters)), temperature(given + (given + 7) / 8), simparams(temperature + 1) {}
};
struct GpuLaneKernels {
  LLVMValueRef nodes = nullptr, resist = nullptr, setup = nullptr;
  NodeTable table;
  uint32_t cache = 0;  // numbers the set-up computes
  std::vector<uint32_t> twin;  // --emit=core, per net: an earlier one whose charge is this one's with the sign turned, or kNone32
  uint32_t returnNet =
      kNone32;  // --emit=core: the net that most contributions of a charge have second; kNone32: none, or two
  // For --emit=core: like `resist`, for what a card alone is asked: which branches it shorts, whether the model refuses it. Null:
  // nothing of the kind. What it writes: a number per node, then one per entry.
  LLVMValueRef check = nullptr;
  uint32_t checkNodes = 0, checkEntries = 0;
  // For --emit=core: like `resist`, for the noise alone, which `nodes` and `resist` do not compute then. It reads no cache.
  LLVMValueRef noise = nullptr;
  // For --emit=core: like `resist`, for the arguments of the $limit calls, and for the state after a point (and the tasks that say
  // something then), alone. Null: `nodes` does it.
  LLVMValueRef limits = nullptr, states = nullptr;
  // For --emit=core: `nodes` and `resist` of four elements of one card, in vectors (wfv.cpp); null: it has something that vectors cannot do
  // (`fourResist`: or `four` does it, in a long model).
  // (x, card, cache, temperature, RES, CHG, JR, JQ, state, next, fields, statuses): of an array element k of lane j at [4 k + j].
  // `fourLimits`, `fourStates`: so for `limits`, with where the arguments go behind the statuses, and `states`.
  LLVMValueRef four = nullptr, fourResist = nullptr, fourLimits = nullptr, fourStates = nullptr;
  LLVMValueRef values = nullptr;  // ... and for the output variables, with CodegenOptions::coreValues
  LLVMValueRef say = nullptr;     // ... and for the numbers in what it prints, with the same (printsText),
  std::vector<uint32_t> messages;  // ... by which statements (instructions)
  LLVMValueRef watch = nullptr;    // ... and for what the module waits for (AmirModule::Core::watches)
  LLVMValueRef knots = nullptr;    // ... and for the knots of its tables of noise (AmirModule::Core::tables)
  std::optional<std::vector<uint32_t>>
      noiseGiven;  // the parameters whose given flag `noise` reads; none: by a computed number
  // For --emit=core: per unknown the unknowns that its current depends on at rest with a card, a program over sets of them
  // (CardPattern) that reads what the set-up computed. kNone32: all that the table declares.
  std::vector<vams_dev_set_op> restOps;
  std::vector<uint64_t> restSets;
  std::vector<uint32_t> restRows;
  std::vector<uint8_t> idle;  // for --emit=core: per entry of the table, its resistive value is 0 for every card and point
  bool straight = false;      // for --emit=core: straightInTheUnknowns
};
std::expected<GpuLaneKernels, std::string> emitGpuLaneKernels(Unit& x, const AmirModule& m,
                                                              const StringInterner& strings, const std::string& name);
bool gpuHasSetup(const AmirModule& m, const CodegenOptions& options);
// The instructions of a body without the derivatives of the autodiff pass, which no kernel reads.
size_t bodySize(const AmirModule& m);
bool printsText(const ir::Inst& in);  // $display and its kind, $info to $fatal, $finish and $stop
bool flattened(const AmirModule& m);  // a circuit of hundreds of instances, not a compact model
// The module as the kernels compile it: with its parameters as constants (--freeze-params) or the simplifier's inexact
// folds (--fast-math). Null: as it is.
std::unique_ptr<AmirModule> kernelModule(const AmirModule& m, const CodegenOptions& options);
std::string gpuImageSymbol(std::string_view module, size_t index);  // gpu_kernel.cpp
// prefetch.cpp: the end of `check` (an open block before `body` in `kernel`'s loop over groups of lanes) asks for
// a later group's lines of the arrays the kernel reads and writes at [constant * stride + index].
struct PrefetchLoop {
  LLVMBasicBlockRef check, body;
  LLVMValueRef instances, index, stride;  // of the whole batch; the first of this group; of the arrays
};
void prefetchColumns(Unit& x, LLVMValueRef kernel, const PrefetchLoop& at);
std::string cfgDeviceGap(const AmirModule& m, const ir::Inst& in, bool& needsEnv);  // a systask, callop or calln
// What the node kernels of a module use of vams_env besides the flags and arrays of numbers.
struct CfgEnvUse {
  bool ctx = false;   // the run-time library's context: tasks, $simparam, files, random numbers
  bool step = false;  // where the evaluation is: the analysis, the first step, whether a point was accepted
  bool numbers =
      false;         // $simparam of a constant name with a default: vams_env.simparam, in an OSDI library never more
  bool ops = false;  // operators with a history: states to commit, breakpoints
};
CfgEnvUse cfgEnvUse(const AmirModule& m, bool skipSysTasks);
// <name>_eval_nodes, _eval_nodes_resist and (if `batch`) _eval_nodes_batch.
// textDefaults: per parameter, a string parameter's default text.
std::expected<CfgNodeKernels, std::string> emitCfgNodeKernels(Unit& x, const AmirModule& m,
                                                              const StringInterner& strings, const std::string& name,
                                                              bool batch, const std::vector<std::string>& textDefaults,
                                                              bool cacheSetup,
                                                              const std::vector<uint8_t>& ownParams = {});
// Per parameter: a simulator's instances have values of their own of it (type = "instance"; without any such
// attribute, what a transistor's instance line usually gives). A guess that decides a layout only.
std::vector<uint8_t> instanceParams(const AmirModule& m, const HModule* hir, const StringInterner& strings);
// <name>_eval_point: one evaluation with the interpreter's meaning.
// <name>_eval_small_signal: eval_point's signature, `dt` the angular frequency, `flags` the
// mode (vams_model.h eval_small_signal).
std::expected<LLVMValueRef, std::string> emitCfgSmallSignalKernel(Unit& x, const AmirModule& m, const std::string& name,
                                                                  const std::vector<std::string>& textDefaults);
// With at least kPointCells unknowns there is a table <name>_point_cells beside it (vams_testbench.jacobian_cells).
constexpr uint32_t kPointCells = 8;
std::expected<LLVMValueRef, std::string> emitCfgPointKernel(Unit& x, const AmirModule& m, const std::string& name,
                                                            const std::vector<std::string>& textDefaults);
uint32_t stringCells(const AmirModule& m);  // string memory cells: each has a length cell in the state
// <name>_param_setup(in, in_text, given, P, text, refused): the module's parameter set-up
// code (AmirModule::setup) compiled: the card's values in, every parameter out (dependent
// defaults evaluated), refused[i] = 1 for a value outside its range.
std::expected<LLVMValueRef, std::string> emitCfgSetupKernel(Unit& x, const AmirModule& setup, const std::string& name);
uint32_t cfgPointState(const AmirModule& m);  // doubles of state eval_point keeps
// The noise generators of a module (keys: sums[k] of eval_noise, sources: its probe numbers)
// and the arguments of the noise calls; eval_noise computes their values at a point.
struct NoisePlan : NoiseStructure {
  std::vector<uint32_t> sourceOf;  // per instruction: its source number, or kNone32
  struct Site {
    uint32_t kind = 0;              // VAMS_NOISE_SITE_*
    uint32_t firstCell = 0;         // args[2 * cell]: its value (a string: pointer bits, then length)
    std::vector<uint8_t> isString;  // per argument cell
  };
  std::vector<Site> sites;  // per source
  uint32_t cells = 0;
  bool empty() const { return sources.empty(); }
};
NoisePlan cfgNoisePlan(const AmirModule& m, const StringInterner& strings);
// <name>_eval_noise (vams_model.eval_noise): the point form with source `probe` 1 (the
// others as in a large-signal evaluation), sums[k] what the contributions to key k add up
// to, args[] the noise calls' arguments; the state is read, next is scratch.
// (V, P, cache, temperature, abstime, prev, env): the AC sources of `m` alone (vams_env.ac), of kernels that leave them out;
// `cache` is not read. Null: they need more than that.
LLVMValueRef emitCfgAcSources(Unit& x, const AmirModule& m, const NodeTable& table, const StringInterner& strings,
                              const std::string& name);
std::expected<LLVMValueRef, std::string> emitCfgNoiseKernel(Unit& x, const AmirModule& m, const std::string& name,
                                                            const std::vector<std::string>& textDefaults,
                                                            const NoisePlan& plan, uint32_t carried = kNone32);
// A body so large (a flattened hierarchy) that it gets one copy of its computation: its
// eval_nodes_resist through eval_nodes (resistThroughNodes) and its eval_nodes_batch one
// instance after the other through eval_nodes (emitLaneLoop, kernel/batch.cpp).
std::string describeCfgNodeForm(const AmirModule& m, const StringInterner& strings);
// The table emitCfgNodeKernels gives the kernels of `m`, without the kernels (reroll.h).
NodeTable cfgNodeTableOf(const AmirModule& m, const StringInterner& strings);
// --dump=kernel: how eval_nodes_batch of a CFG module takes its instances.
std::string describeCfgBatch(const AmirModule& m, const StringInterner& strings, bool skipSysTasks);
// Masked gather and scatter over `ptrs`, elements aligned to `align`. LLVM 18 to 21 take the
// alignment as an argument, newer ones as an attribute of the pointers: asked of the LLVM in use.
LLVMValueRef maskedGather(Unit& x, LLVMBuilderRef b, LLVMTypeRef ty, LLVMValueRef ptrs, unsigned align,
                          LLVMValueRef mask, LLVMValueRef passThrough);
void maskedScatter(Unit& x, LLVMBuilderRef b, LLVMValueRef value, LLVMValueRef ptrs, unsigned align, LLVMValueRef mask);
// wfv.cpp: a lane kernel (CfgFn with lanes) computing `lanes` consecutive instances per call,
// its control-flow graph under masks: the lane kernel's parameters, then the number of
// valid lanes; returns the statuses or'ed. Null (and why) when it cannot.
// The name of the block of a kernel that ends an evaluation whose loops do not: `status` says so, and nothing that comes after it is asked for.
inline constexpr const char* kRunawayBlock = "runaway";
struct LaneBatch {
  LLVMValueRef fn;                      // the batch function, still without a body
  std::vector<LLVMValueRef> arguments;  // what the lane kernel's parameters are in it (the lane's: null)
  LLVMValueRef instances,
      total;  // to compute; in the whole batch, if this is a part of it (null: whole groups, all of it)
};
bool vectorizeLaneKernel(Unit& x, LLVMValueRef lane, unsigned lanes, const LaneBatch& to,
                         std::string& why);  // false: `fn` is of no use

}  // namespace vams::be
