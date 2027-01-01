// vams_model_<name>, what a host reads of a model (runtime/vams_model.h).
#pragma once
#include "../../runtime/vams_model.h"
#include "llvm_unit.h"

namespace vams::be {

// The analog half of a model: its module, its tables, its kernels.
struct AnalogPart {
  const ModelInput* input = nullptr;     // as given
  const AmirModule* source = nullptr;    // as the kernels compile it: names, counts, defaults
  const NodeTable* nodeTable = nullptr;  // the node form
  LLVMValueRef setup = nullptr, setupEnv = nullptr, nodes = nullptr, nodesResist = nullptr, nodesBatch = nullptr,
               nodesNoise = nullptr;
  bool noiseState = false;                              // nodesNoise reads the state of the last accepted point
  LLVMValueRef point = nullptr, smallSignal = nullptr;  // eval_point, eval_small_signal
  LLVMValueRef pointSetup = nullptr;                    // point_setup: their cache
  uint32_t pointCache = 0;
  std::string pointMissing;  // why there is no eval_point
  uint32_t pointState = 0;
  LLVMValueRef noise = nullptr;  // eval_noise, with its plan
  NoisePlan noisePlan;
  LLVMValueRef paramSetup = nullptr;  // <m>_param_setup
  uint32_t cache = 0;                 // numbers `setup` computes
  bool needsEnv = false;              // the kernels call the run-time library
};

// The types and ranges of the parameters, and which of them the structure depends on. `setUp`: the module's set-up code
// computes the defaults.
std::vector<vams_param_info> paramInfo(const AmirModule& m, const HModule* hir, bool setUp);

// `analog` null: a digital model. `digital`: its vams_digital (ABI 6), or null. `layout`: of its cards and instances.
LLVMValueRef emitDescriptor(Unit& x, const std::string& name, const StringInterner& strings, const AnalogPart* analog,
                            LLVMValueRef digital, vams_dev_layout& layout);

}  // namespace vams::be
