// The LLVM back end. AMIR goes straight into LLVM IR in memory (through LLVM's C API),
// is optimised and turned into machine code in the same process; there is no
// intermediate text. One codegen unit (a group of modules) is one LLVM module in its
// own LLVMContext, so units are compiled on separate threads.
//
// For every analog module the back end emits (ABI: runtime/vams_model.h):
//   <name>_setup       parameter- and temperature-only values, computed once, cached
//   <name>_eval        one instance; packed vector math where planPacks() found packs
//   <name>_eval_batch  many instances; every operation is a full-width vector, one
//                      instance per lane (math functions call the vector math library)
//   vams_model_<name>  the descriptor
// and for every module with digital processes, compiled the way Verilator does it (a
// flat state array and a statically scheduled eval, not an event queue over a netlist):
//   <name>_dinit        zero the state, run `initial`
//   <name>_deval        settle combinational logic, run clocked processes, commit `<=`
//   <name>_deval_batch  the same for many instances, one instance per SIMD lane
// Both parts share the descriptor, the codegen units, the optimisation pipeline and the
// link step: one library serves the analog and the digital side of a simulator.
#pragma once
#include <expected>
#include <span>
#include <string>
#include <vector>

#include "vams/ir/amir.h"
#include "vams/ir/dmir.h"

namespace vams {

// Osdi: an OSDI 0.4 shared library (for ngspice). Rtlil: Yosys RTLIL text for a
// digital-only design (written by src/backend/rtlil.cpp, not through LLVM).
enum class EmitKind : uint8_t { None, Executable, StaticLib, SharedLib, Osdi, Rtlil };

struct CodegenOptions {
  int optLevel = 2;              // -O0 .. -O3: LLVM's pipeline on top of the AMIR passes
  std::string cpu = "native";    // --target-cpu: native, x86-64, x86-64-v2/-v3/-v4, or an LLVM CPU name
  unsigned vectorWidth = 0;      // --vector-width: doubles per vector; 0 = the widest the CPU has
  bool fastMath = false;         // --fast-math
  bool vectorMath = true;        // --no-vector-math: do not call libmvec from vector code
  PackMode pack = PackMode::Profitable;   // --pack=off|profitable|all
  bool freezeParams = false;     // --freeze-params
  unsigned units = 0;            // --codegen-units: 0 = 16 (fixed, so the output does not depend on -j)
  std::string linker = "cc";     // --linker: the driver used to link executables and shared libraries
  std::string archiver = "ar";   // --ar
  std::string runtimeDir;        // where libvamsrt.a is; empty = next to the compiler
};

struct TargetInfo {
  std::string triple, cpu, features, llvmVersion;
  unsigned vectorWidth = 2;      // doubles per vector for batch kernels
  bool avx2 = false, avx512 = false, libmvec = false;
};
std::expected<TargetInfo, std::string> resolveTarget(const CodegenOptions& options);
// Does the target have a vector version of this math built-in at this width?
bool hasVectorMath(const TargetInfo& target, Builtin b, unsigned lanes);

// A module as the back end sees it: if-converted, simplified, annotated.
struct KernelPlan {
  AmirModule m;
  std::vector<BindingTime> bt;
  PackPlan packs;
  std::string error;   // verification failure: a compiler bug
};
KernelPlan prepareKernel(const AmirModule& m, const CodegenOptions& options, const TargetInfo& target);

// One module to generate code for: its analog part, its digital part, or both.
struct ModelInput {
  const AmirModule* analog = nullptr;    // null without analog contributions
  const DmirModule* digital = nullptr;   // null without digital processes
  Symbol name() const { return analog ? analog->name : digital->name; }
};

struct ObjectCode {
  std::string object;   // a relocatable object file, in memory
  std::string ir;       // --dump=llvm / llvm-opt
  std::string error;
  std::string unimplemented;   // the input uses something the back end does not support yet (not a bug)
};
enum class IrDump : uint8_t { None, Emitted, Optimized };
// Compiles one codegen unit. Thread-safe: every call uses its own LLVMContext.
ObjectCode compileModels(std::span<const ModelInput> models, const StringInterner& strings, const CodegenOptions& options,
                         const TargetInfo& target, IrDump dump, bool wantObject);
// The table of all models (vams_models, vams_model_count) and, for executables, vams_top.
ObjectCode compileRegistry(std::span<const std::string> modelNames, const std::string& top, const CodegenOptions& options, const TargetInfo& target);

// Writes the objects to a temporary directory and produces the output file: `ar` for a
// static library, the C compiler driver for a shared library or an executable (which
// also links libvamsrt.a, the small runtime that provides main).
std::expected<void, std::string> linkOutput(EmitKind kind, std::span<const std::string> objects, const std::string& output,
                                            const CodegenOptions& options, const TargetInfo& target);
// lib<stem>.a, lib<stem>.so or <stem>, next to the current directory.
std::string defaultOutputName(EmitKind kind, const std::string& firstInput);

uint32_t contributionCount(const AmirModule& m);

}  // namespace vams
