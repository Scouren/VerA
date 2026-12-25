// What the operands of a bound expression, lvalue and instruction are: the comments of EOp
// (elab/design.h), LOp and SOp (dig/kernel.h) as tables. The verifier (src/dig/verify.cpp) checks
// every id by them, and the mutation test of the sharing keys (unittests/test_digital_keys.cpp)
// changes every operand by them. A new operation does not compile until it is here.
#pragma once
#include <array>

#include "vams/dig/kernel.h"

namespace vams::dig {

enum class Arg : uint8_t {
  None,                                   // not used
  Number,                                 // a count, an offset, a flag
  Node,                                   // a syntax node
  Expr, LVal, Object, Scope, Routine, Event, Const, Real, System, Message,   // an id
  Pc,                                     // a place in the same body
  Exprs, LVals,                           // extra -> [n, id...]
  Dim, DimDown,                           // extra -> a range; ... then: descending
  Items,                                  // extra -> [n, (expression, pc)...] (Code::caseTables of an unrolled copy)
  Timing,                                 // kNone32, or extra -> [kind, expression or event, count expression]
  Call,                                   // extra -> [n, inputs..., m, (formal, actual)...]
  Entries,                                // extra -> [n, pc...]
};
using Args = std::array<Arg, 3>;   // a, b, c

constexpr Args argsOf(EOp op) {
  switch (op) {
    case EOp::Const: return {Arg::Const};
    case EOp::RealConst: return {Arg::Real};
    case EOp::Read: return {Arg::Object};
    case EOp::ReadElem: return {Arg::Object, Arg::Exprs};
    case EOp::BitSel: return {Arg::Expr, Arg::Expr, Arg::Dim};
    case EOp::PartSel: return {Arg::Expr, Arg::Number};
    case EOp::IdxPartSel: return {Arg::Expr, Arg::Expr, Arg::DimDown};
    case EOp::Concat: case EOp::Resolve: return {Arg::Exprs};
    case EOp::Repl: return {Arg::Number, Arg::Expr};
    case EOp::Neg: case EOp::BitNot: case EOp::LogNot: case EOp::RedAnd: case EOp::RedNand: case EOp::RedOr: case EOp::RedNor:
    case EOp::RedXor: case EOp::RedXnor: case EOp::Resize: case EOp::ToReal: case EOp::ToVec: return {Arg::Expr};
    case EOp::Add: case EOp::Sub: case EOp::Mul: case EOp::Div: case EOp::Mod: case EOp::BitAnd: case EOp::BitOr: case EOp::BitXor: case EOp::BitXnor:
    case EOp::LogAnd: case EOp::LogOr: case EOp::Shl: case EOp::Shr: case EOp::AShl: case EOp::AShr: return {Arg::Expr, Arg::Expr};
    case EOp::Pow: case EOp::Lt: case EOp::Le: case EOp::Gt: case EOp::Ge: case EOp::Eq: case EOp::Ne: case EOp::CaseEq: case EOp::CaseNe:
      return {Arg::Expr, Arg::Expr, Arg::Number};
    case EOp::Cond: return {Arg::Expr, Arg::Expr, Arg::Expr};
    case EOp::Call: return {Arg::Routine, Arg::Exprs};
    case EOp::SysCall: return {Arg::System, Arg::Exprs, Arg::Node};
    case EOp::Scope: return {Arg::Scope};
    case EOp::Empty: return {};
  }
  return {};
}
constexpr std::array<Arg, 2> argsOf(LOp op) {   // a, b (obj and index: of all but Concat)
  switch (op) {
    case LOp::Whole: case LOp::Elem: return {};
    case LOp::Bit: return {Arg::Expr};
    case LOp::Part: return {Arg::Number};
    case LOp::IdxPart: return {Arg::Expr, Arg::Number};
    case LOp::Concat: return {Arg::LVals};
  }
  return {};
}
// The statement gives the variable or net `a` another value, now or later.
constexpr bool writesTo(SOp op) {
  switch (op) {
    case SOp::Assign: case SOp::AssignNB: case SOp::AssignTemp: case SOp::Trigger: case SOp::Force: case SOp::Release: case SOp::ProcAssign: case SOp::Deassign: return true;
    default: return false;
  }
}
constexpr Args argsOf(SOp op) {
  switch (op) {
    case SOp::Assign: case SOp::Show: case SOp::ProcAssign: case SOp::Force: return {Arg::LVal, Arg::Expr};
    case SOp::AssignNB: return {Arg::LVal, Arg::Expr, Arg::Timing};
    case SOp::Eval: case SOp::RepeatBegin: case SOp::Delay: case SOp::WaitCond: return {Arg::None, Arg::Expr};
    case SOp::AssignTemp: case SOp::Trigger: case SOp::Deassign: case SOp::Release: return {Arg::LVal};
    case SOp::Jump: case SOp::RepeatTest: return {Arg::Pc};
    case SOp::JumpIfNot: return {Arg::Pc, Arg::Expr};
    case SOp::Case: return {Arg::Expr, Arg::Items, Arg::Pc};
    case SOp::WaitEvent: return {Arg::Event};
    case SOp::CallTask: return {Arg::Routine, Arg::Call};
    case SOp::Return: case SOp::EndThread: case SOp::ScopeLeave: return {};
    case SOp::SysTask: return {Arg::System, Arg::Exprs, Arg::Node};
    case SOp::Fork: return {Arg::Entries, Arg::Pc};
    case SOp::ScopeEnter: return {Arg::Scope, Arg::Pc};
    case SOp::Disable: return {Arg::Scope};
    case SOp::Error: return {Arg::Message};
  }
  return {};
}

// What does not hold of the bound design (its ids, its widths) or of its plan (dig/plan.h: what
// Kernel, digital_codegen.cpp and digital_cycle.cpp take for granted); empty: all well.
std::string verifyTables(const Kernel& k);
std::string verifyPlan(const Kernel& k);
void verifyOrEnd(const Kernel& k);   // Kernel::verifier: an internal error ends the compiler

}  // namespace vams::dig
