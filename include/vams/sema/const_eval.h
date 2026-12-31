// Compile-time evaluation: an interpreter over HIR expressions. This is the compiler's
// "comptime": parameter defaults, parameter ranges, nature attributes and instance
// overrides are all evaluated here, with a step limit, and never by a separate
// constant-folding code path that could disagree with run-time semantics
// (evalBuiltin is shared with the IR evaluator).
#pragma once
#include <expected>

#include "vams/sema/hir.h"

namespace vams {

struct ConstEvalError {
  enum Kind : uint8_t { None, NotConstant, DivByZero, StepLimit } kind = None;
  HExprId where;
};
constexpr uint32_t kConstEvalStepLimit = 100000;

// Evaluates `e` with `params` as the values of the module's parameters (indexed by
// ParamId; only parameters declared before the use need to be present). An error of
// kind None means "an operand was already diagnosed": the caller stays silent. A string that is computed is
// interned in `strings`.
std::expected<ConstValue, ConstEvalError> evalConst(const HModule& m, HExprId e, std::span<const ConstValue> params,
                                                    const InternPool& pool, StringInterner& strings);

// The same of an integer expression of any width: its bits, 32 in a piece, the lowest first. Empty: no constant, or an error.
std::vector<uint32_t> evalBits(const HModule& m, HExprId e, std::span<const ConstValue> params, const InternPool& pool,
                               StringInterner& strings);

struct ParamOverride {
  Symbol name;
  ConstValue value;
};
struct ParamIssue {
  enum Kind : uint8_t { OutOfRange, EvalFailed } kind;
  ParamId param;
  ConstEvalError error;
};
// const_value(module, ParamEnv): every parameter of `m`, in declaration order, with
// `overrides` replacing defaults. Later parameters may depend on earlier ones.
void evalModuleParams(const HModule& m, const InternPool& pool, StringInterner& strings,
                      std::span<const ParamOverride> overrides, std::vector<ConstValue>& out,
                      std::vector<ParamIssue>& issues);

ConstValue convertConst(const ConstValue& v, Type to);

}  // namespace vams
