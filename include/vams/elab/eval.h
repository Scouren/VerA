// Evaluating bound expressions (elab/design.h) on four-state values.
//
// ExprEval implements every operator of IEEE 1364-2005 clause 5 once, over the sized
// expression tree; what an expression reads and calls is the client's: a simulator reads
// its storage, constant evaluation reads the frame of a constant function. A client
// overrides the four hooks.
//
// ConstEval is the client elaboration uses: parameters, genvars and constant functions
// (10.4.5), and the constant system functions ($clog2, $signed, the math functions ...).
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "vams/elab/design.h"

namespace vams::elab {

struct Elaborator;

class ExprEval {
 public:
  explicit ExprEval(const Design& d) : d_(d) {}
  virtual ~ExprEval() = default;

  Value eval(uint32_t expr);
  LogicVec evalVec(uint32_t expr);
  double evalReal(uint32_t expr);
  Bit evalCond(uint32_t expr);                // x and z are not true (9.4)
  bool evalInt(uint32_t expr, int64_t& out);  // false when x/z
  bool evalIndex(uint32_t expr, I128& out);   // an index, exact past 64 bits (clamped at +-2**100); false when x/z
  // The element an index list selects; false when an index is x/z or out of range (5.2.2).
  bool elemIndex(const Decl& o, uint32_t indexList, uint32_t& elem);
  // The system functions whose value depends on their arguments only: conversions
  // (17.8), $signed / $unsigned, $clog2 and the math functions (17.11). False for others.
  bool pureSysCall(const Expr& e, Value& out);

 protected:
  // A vector or event element of declaration `obj` (never a real), and a real element.
  virtual LogicVec readObject(uint32_t obj, uint32_t elem) = 0;
  virtual double readReal(uint32_t obj, uint32_t elem) = 0;
  virtual Value callFunction(const Expr& e) = 0;          // EOp::Call
  virtual Value callSystem(uint32_t expr) = 0;            // EOp::SysCall
  virtual void modulusByZero(const Expr& e) { (void)e; }  // a real `x % 0`: an error (Verilog-AMS LRM 4.2.4)

  const Design& d_;
};

// Constant expressions and constant functions. Errors are reported through the
// Elaborator's sink, at the construct that is not constant.
class ConstEval final : public ExprEval {
 public:
  explicit ConstEval(Elaborator& el);
  bool failed = false;  // an error was reported during the current evaluation

 protected:
  LogicVec readObject(uint32_t obj, uint32_t elem) override;
  double readReal(uint32_t obj, uint32_t elem) override;
  Value callFunction(const Expr& e) override;
  Value callSystem(uint32_t expr) override;
  void modulusByZero(const Expr& e) override;

 private:
  struct Slot {
    std::vector<LogicVec> vals;
    std::vector<double> reals;
  };
  struct Frame {
    uint32_t routine = 0;
    std::unordered_map<uint32_t, Slot> vars;  // declaration -> its elements
  };
  enum class Flow : uint8_t { Normal, Disable, Fail };
  Slot* slotOf(uint32_t obj, uint32_t node);
  Flow exec(uint32_t scope, uint32_t stmt);
  Flow assign(uint32_t scope, uint32_t lhs, uint32_t rhs);
  bool writeLhs(uint32_t scope, uint32_t lhs, const Value& v);
  uint32_t bound(uint32_t scope, uint32_t node, uint32_t ctxWidth, bool ctxReal, int mode);
  const std::vector<uint32_t>& boundCase(uint32_t scope, uint32_t node);
  uint32_t lhsWidth(uint32_t scope, uint32_t lhs, bool& isReal);
  void fail(uint32_t node, const std::string& why);

  Elaborator& el_;
  std::vector<Frame> frames_;
  std::map<std::tuple<uint32_t, uint32_t, uint32_t, int>, uint32_t>
      cache_;  // (scope, node, context width, mode) -> bound expression
  std::map<std::pair<uint32_t, uint32_t>, std::vector<uint32_t>>
      cases_;                         // (scope, case statement) -> its bound expressions
  uint32_t disableTarget_ = kNone32;  // the scope a `disable` leaves
  uint32_t callNode_ = 0;             // the call being evaluated (where errors are reported)
  uint64_t steps_ = 0;
};

}  // namespace vams::elab
