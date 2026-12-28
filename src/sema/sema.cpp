#include "vams/hier/flatten.h"
#include "vams/sema/sema.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <ranges>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include "vams/ast/ast_views.h"
#include "vams/base/arena.h"
#include "vams/base/int_semantics.h"
#include "vams/base/pair_table.h"
#include "vams/base/thread_pool.h"
#include "vams/elab/systf.h"  // the names of IEEE 1364 clause 17
#include "vams/sema/const_eval.h"
#include "vams/sim/device.h"  // kPublishedSimParams: the names $simparam publishes
#include "vams/sim/format.h"
#include "vams/source/file_table.h"
#include "../vpi/analog_systf.h"  // VPI hook: calls of analog system tasks and functions an application registered

namespace vams {
namespace {
// "an integer", "a real": a type with its article, for messages.
std::string aType(Type t) {
  std::string_view name = typeName(t);
  bool vowel = !name.empty() && std::string_view("aeiou").find(name[0]) != std::string_view::npos;
  return std::string(vowel ? "an " : "a ") + std::string(name);
}

using TK = TokenKind;

struct Entity {
  enum Kind : uint8_t {
    Net,
    Param,
    Var,
    Branch,
    Instance,
    Function,
    Alias,
    Genvar,
    Event,
    Const
  } kind;  // Const: a block's or function's parameter
  uint32_t index;
  uint32_t tok;  // declaring token, for "previous declaration here"
};
const char* kindName(Entity::Kind k) {
  static const char* const names[] = {"net",      "parameter",       "variable", "branch", "instance",
                                      "function", "parameter alias", "genvar",   "event",  "parameter"};
  return names[k];
}

// Expression context: decides what is legal where.
struct Ctx {
  enum Mode : uint8_t { Constant, Analog, Digital } mode = Analog;
  uint32_t condDepth = 0;  // number of enclosing conditionals whose condition is not constant
  uint32_t condTok = 0;    // the innermost such conditional
  uint32_t provisional =
      kNone32;  // the innermost conditional whose condition reads variables that hold parameter values (Analyzer::provisional_)
  bool inEvent = false;         // inside the event expression of `@(...)`: event functions are legal here
  uint32_t eventTok = 0;        // the `@` of the enclosing event-controlled statement (0 = none)
  uint32_t loopTok = 0;         // the keyword of the innermost loop with a run-time trip count (0 = none)
  bool dead = false;            // an operand that is never evaluated (`0 && x`, `1 ? a : x`): no value checks
  uint32_t function = kNone32;  // inside the body of this analog function
  uint32_t initialTok = 0;      // the `initial` of the enclosing analog initial block (LRM 5.2.1; 0 = none)
  bool lowBits =
      false;  // the value of an assignment to an integer variable: a concatenation of more than 64 bits may be cut
  bool wide =
      false;  // an operand of an operator that takes a concatenation or a literal of more than 64 bits (Analyzer::wide_)
  bool fourState = false;  // an operand of `===`, `!==` or `case` with x or z in it (Analyzer::planes)
  uint32_t analysisTok =
      0;  // the innermost `if` whose condition calls analysis() (LRM 5.6.7: no indirect assignment under it)
};

// A set of ids that is empty in nearly every module: one test then, a hash set else.
class IdSet {
 public:
  bool insert(uint32_t id) { return set_.insert(id).second; }  // true if it is new
  size_t count(uint32_t id) const { return set_.empty() ? 0 : set_.count(id); }
  bool empty() const { return set_.empty(); }

 private:
  std::unordered_set<uint32_t, std::hash<uint32_t>, std::equal_to<uint32_t>, ScratchAlloc<uint32_t>> set_;
};

// What the checks ask about an expression, worked out once, when it is made, from what is
// known about its operands. (They used to walk the expression: every level of a nested
// expression walked everything below it again.)
enum ExprFact : uint8_t {
  kVarying = 1,       // its value can change during a simulation: not a constant expression
  kReadsParam = 2,    // it reads a parameter (whose value an instance may override)
  kReadsMore = 4,     // it reads something that is no constant, parameter or variable
  kAsksAnalysis = 8,  // it calls analysis()
  kSized = 16,   // an Integer that is, or is computed from, one of another shape than a 32-bit signed integer (shapeOf)
  kNumber = 32,  // it is not just the 0 or 1 of comparisons and logical operations
};
constexpr auto kLeafFacts = [] {  // per HIR op: its own share, and which operands are expressions
  std::array<uint8_t, idx(HOp::Count_)> t{};
  for (HOp op : {HOp::Error, HOp::VarIndex, HOp::UserCall, HOp::SignalRef, HOp::NetRef, HOp::Potential, HOp::Flow,
                 HOp::PortFlow})
    t[idx(op)] = kVarying | kReadsMore;
  t[idx(HOp::VarRef)] = kVarying;
  t[idx(HOp::ParamRef)] = kReadsParam;
  for (size_t i = 0; i < t.size(); ++i) {
    const HOp op = static_cast<HOp>(i);
    const bool truth = op == HOp::CmpLt || op == HOp::CmpLe || op == HOp::CmpGt || op == HOp::CmpGe ||
                       op == HOp::CmpEq || op == HOp::CmpNe || op == HOp::LogAnd || op == HOp::LogOr ||
                       op == HOp::LogNot;
    const bool ofOperands =
        op == HOp::BitAnd || op == HOp::BitOr || op == HOp::BitXor || op == HOp::Select || op == HOp::Cvt;
    if (!truth && !ofOperands) t[i] |= kNumber;
  }
  return t;
}();
constexpr auto kOperandMask =
    [] {  // what an operation takes over from each of its operand columns; 0: no expression there
      std::array<std::array<uint8_t, 2>, idx(HOp::Count_)> t{};
      for (size_t i = 0; i < t.size(); ++i) {
        HShape shape = info(static_cast<HOp>(i)).shape;
        t[i] = {static_cast<uint8_t>(shape == HShape::Unary || shape == HShape::Binary || i == idx(HOp::Select) ||
                                             i == idx(HOp::LongNorm)
                                         ? 0xFF
                                         : 0),
                static_cast<uint8_t>(shape == HShape::Binary || i == idx(HOp::VarIndex) ? 0xFF : 0)};
      }
      t[idx(HOp::VarIndex)][1] &= static_cast<uint8_t>(~kAsksAnalysis);
      t[idx(HOp::LongNorm)][0] &= static_cast<uint8_t>(~kAsksAnalysis);
      for (size_t i = 0; i < t.size(); ++i) {  // the shape of the operands is that of the result of these alone
        const HOp op = static_cast<HOp>(i);
        const bool arithmetic = op == HOp::Neg || op == HOp::BitNot || (op >= HOp::Add && op <= HOp::Mod) ||
                                op == HOp::BitAnd || op == HOp::BitOr || op == HOp::BitXor;
        const uint8_t drop = arithmetic ? 0 : op == HOp::Cvt ? kSized : kSized | kNumber;
        for (uint8_t& mask : t[i]) mask &= static_cast<uint8_t>(~drop);
      }
      return t;
    }();

class Analyzer {
 public:
  Analyzer(SemaContext& c, const HGlobals& g, HModule& m, ScopeTable<Entity>& scope)
      : c_(c), g_(g), m_(m), ast_(c.ast), scope_(scope) {
    scope_.clear();
  }

  // ---- small helpers --------------------------------------------------------------------
  std::string_view text(uint32_t tok) const { return tokenText(c_.ts, c_.sm, tok); }
  Symbol sym(uint32_t tok) const { return Symbol(c_.values.value[tok]); }  // resolved by resolveTokens
  // Is this identifier written with a backslash? (Its Symbol does not say so.)
  bool escaped(uint32_t tok) const {
    return c_.values.escaped && c_.ts.kind(tok) == TK::Identifier && text(tok).starts_with('\\');
  }
  // The name a call or an access is made with, and the built-in it spells (kNone32: none).
  // A name the flattener wrote (`floor` in a geometry value, LRM 9.18) has its symbol, not
  // the text at its location; an escaped identifier keeps its spelling, and is never a built-in.
  std::string_view calleeName(uint32_t tok) const { return escaped(tok) ? text(tok) : c_.strings.str(sym(tok)); }
  uint32_t builtinNamed(uint32_t tok) const {
    if (escaped(tok)) return kNone32;
    uint8_t b = c_.values.name(sym(tok), c_.strings).builtin;
    return b == TokenValues::NameInfo::kNoBuiltin ? kNone32 : b;
  }
  std::string str(Symbol s) const { return std::string(c_.strings.str(s)); }
  DiagSpan span(NodeId n) const { return tokenSpan(ast_, n); }
  HExprId add(HOp op, Type t, uint32_t a, uint32_t b, NodeId n) {
    // Operand columns that hold no expression read entry 0 and are masked out.
    const std::array<uint8_t, 2> mask = kOperandMask[idx(op)];
    const uint8_t of = static_cast<uint8_t>((factOf(mask[0] ? a : 0) & mask[0]) | (factOf(mask[1] ? b : 0) & mask[1]));
    uint8_t f = static_cast<uint8_t>(kLeafFacts[idx(op)] | of);
    if (op == HOp::Select || op == HOp::Call || op == HOp::UserCall)
      f |= listFacts(op, a, b);  // their operands are in `extra` by now
    facts_.push_back(f);
    return HExprId(m_.exprs.push(op, t, a, b, n.v));
  }
  ScratchVec<uint8_t> facts_;  // ExprFact bits, per expression
  uint8_t factOf(uint32_t e) const { return e < facts_.size() ? facts_[e] : 0; }
  bool has(HExprId e, ExprFact f) const { return (facts_[e.v] & f) != 0; }
  uint8_t listFacts(HOp op, uint32_t a, uint32_t b) const {
    if (op == HOp::Select) return factOf(m_.extra[b]) | factOf(m_.extra[b + 1]);
    uint8_t args = 0;
    for (uint32_t i = 0; i < m_.extra[b]; ++i)
      args |= factOf(m_.extra[b + 1 + i]);              // an omitted argument is no expression
    args &= static_cast<uint8_t>(~(kSized | kNumber));  // (the call itself is a number: kLeafFacts)
    if (op == HOp::UserCall) return args & static_cast<uint8_t>(~kAsksAnalysis);
    const Builtin callee = static_cast<Builtin>(a);
    if (callee == Builtin::Analysis) args |= kAsksAnalysis;
    // analysis() and $param_given() are fixed for a whole analysis (LRM 5.8.1: a condition
    // built from them may guard an analog operator); $mfactor by the card (LRM 6.3.6).
    if (callee == Builtin::ParamGiven || callee == Builtin::PortConnected || callee == Builtin::Mfactor)
      return args & static_cast<uint8_t>(~(kVarying | kReadsMore));
    if (!isPureMath(callee) && callee != Builtin::Analysis) return args | kVarying | kReadsMore;
    return args & kVarying ? args | kReadsMore : args;  // a call is a constant or unknown: never "a variable's value"
  }
  HExprId errorExpr(NodeId n) { return add(HOp::Error, Type::Error, 0, 0, n); }
  HStmtId addStmt(HStmtKind k, uint32_t a, uint32_t b, uint32_t c, NodeId n) {
    return HStmtId(m_.stmts.push(k, a, b, c, n.v));
  }
  // Whether an expression reads the solution: a probe, an analog operator, or a variable
  // assigned from one (so far). One rare check asks, so the assignments are looked at
  // when it does, in their order.
  IdSet solutionVars_;
  uint32_t solutionStmts_ = 0;  // the statements solutionVars_ accounts for
  bool readsSolution(HExprId e) {
    for (; solutionStmts_ < m_.stmts.size(); ++solutionStmts_) {
      HStmtKind k = m_.stmts.at<HModule::SKind>(solutionStmts_);
      HExprId value(m_.stmts.at<HModule::SB>(solutionStmts_));
      if ((k == HStmtKind::Assign || k == HStmtKind::AssignIndex) && value.valid() && readsSolution(value, 0))
        solutionVars_.insert(m_.stmts.at<HModule::SA>(solutionStmts_));
    }
    return readsSolution(e, 0);
  }
  bool readsSolution(HExprId e, int depth) const {
    if (!e.valid() || depth > 256) return false;
    switch (m_.op(e)) {
      case HOp::Potential:
      case HOp::Flow:
      case HOp::PortFlow: return true;
      case HOp::VarRef:
      case HOp::VarIndex:
        return solutionVars_.count(m_.a(e)) != 0 ||
               (m_.op(e) == HOp::VarIndex && readsSolution(HExprId(m_.b(e)), depth + 1));
      case HOp::Call:
      case HOp::UserCall: {
        uint32_t x = m_.b(e);
        if (x >= m_.extra.size()) return false;
        for (uint32_t k = 0; k < m_.extra[x]; ++k)
          if (readsSolution(HExprId(m_.extra[x + 1 + k]), depth + 1)) return true;
        return false;
      }
      case HOp::Select: {  // a = condition, b = extra -> (then, else)
        uint32_t x = m_.b(e);
        return readsSolution(HExprId(m_.a(e)), depth + 1) ||
               (x + 1 < m_.extra.size() &&
                (readsSolution(HExprId(m_.extra[x]), depth + 1) || readsSolution(HExprId(m_.extra[x + 1]), depth + 1)));
      }
      default: break;
    }
    HShape s = info(m_.op(e)).shape;
    if (s == HShape::Unary) return readsSolution(HExprId(m_.a(e)), depth + 1);
    if (s == HShape::Binary)
      return readsSolution(HExprId(m_.a(e)), depth + 1) || readsSolution(HExprId(m_.b(e)), depth + 1);
    return false;
  }
  bool isError(HExprId e) const { return m_.type(e) == Type::Error; }
  // Syntax the parser accepts for all three languages but this (compiled) path has no
  // meaning for yet. Reported once, at the node; the result is poisoned like any error.
  void unimplemented(NodeId n) {
    if (ast_.kind(n) == NodeKind::Error) return;  // already reported by the parser
    c_.diags.report(DiagId::Unimplemented, span(n))
        .arg("this construct (`" + std::string(info(ast_.kind(n)).dumpName) + "`)")
        .label("parsed, but not supported by semantic analysis yet");
  }
  // LRM 5.2.1: what an analog initial block shall not contain. True (and reported) if `c` is
  // inside one.
  bool inAnalogInitial(const Ctx& c, DiagSpan at, const std::string& what) {
    if (c.initialTok == 0) return false;
    c_.diags.report(DiagId::SemaWrongContext, at)
        .arg(what)
        .arg("an analog initial block")
        .secondary(DiagSpan::token(c.initialTok), "the analog initial block")
        .note(
            "an analog initial block runs before any solution exists: it has no access functions, analog operators, "
            "contributions or event controls (LRM 5.2.1)");
    return true;
  }
  NodeId unwrap(NodeId n) const {  // attribute instances carry no meaning here
    while (ast_.kind(n) == NodeKind::Attributed) n = ast_.rhsNode(n);
    return n;
  }
  // A declared name in its plain form; ranges, dimensions, initial values and qualifiers
  // are reported as not implemented.
  bool plainName(NodeId child) {
    if (ast_.kind(child) == NodeKind::Ident) return true;
    unimplemented(child);
    return false;
  }

  // ---- nested scopes: a block or a function body declares names that end with it ---------
  struct Shadow {
    Symbol s;
    bool had;
    Entity prev;
  };
  ScratchVec<Shadow> shadows_;
  size_t scopeMark() const { return shadows_.size(); }
  void declareLocal(Symbol s, Entity e, size_t mark) {
    if (!c_.values.name(s, c_.strings).newKeyword && reservedName(s, e.tok))
      return;  // (a function result: see declare)
    for (size_t k = mark; k < shadows_.size(); ++k)
      if (shadows_[k].s == s) {
        c_.diags.report(DiagId::SemaRedefinition, DiagSpan::token(e.tok))
            .arg(kindName(e.kind))
            .arg(str(s))
            .label("already declared in this block");
        return;
      }
    const Entity* prev = scope_.find(s);
    shadows_.push_back(Shadow{s, prev != nullptr, prev ? *prev : Entity{Entity::Var, 0, 0}});
    scope_.insert(s, e);
  }
  void leaveScope(size_t mark) {
    while (shadows_.size() > mark) {
      const Shadow& sh = shadows_.back();
      if (sh.had)
        scope_.insert(sh.s, sh.prev);
      else
        scope_.erase(sh.s);
      shadows_.pop_back();
    }
  }
  HExprId intImm(int32_t v, NodeId n) { return add(HOp::IntImm, Type::Integer, static_cast<uint32_t>(v), 0, n); }
  uint32_t hiddenVar(Type type, NodeId n,
                     uint32_t function) {  // a temporary the compiler needs (a case selector, a repeat count)
    HVar v;
    v.type = type;
    v.node = n;
    v.read = true;
    v.function = function;
    m_.vars.push_back(v);
    return static_cast<uint32_t>(m_.vars.size() - 1);
  }

  // The dimensions and the initial value of one declared name (a Declarator's children).
  void declarator(NodeId d, HVar& v) {
    if (ast_.kind(d) != NodeKind::Declarator) return;
    Ctx cc;
    cc.mode = Ctx::Constant;
    for (uint32_t ch : ast_.list(d)) {
      NodeId cn(ch);
      if (ast_.kind(cn) == NodeKind::Range) {
        HDim dim;
        if (constDim(cn, dim))
          v.dims.push_back(dim);
        else
          v.dims.push_back(HDim{});  // keeps the rank; the error is reported
        setArrayShape(v, cn);
      } else if (v.isArray) {  // real x[0:2] = '{1, 2, 3};
        ArrayVal a = arrayValue(cn, cc);
        if (!fitArray(a, v.type, shapeOf(v.dims), cn, "variable `" + str(v.name) + "`")) continue;
        v.inits.clear();
        for (HExprId e : a.elems) {
          ConstValue iv;
          v.inits.push_back(constValue(e, iv) ? convertConst(iv, v.type) : ConstValue{});
        }
      } else if (blockInitCtx_) {
        // A declaration of a named analog block: an initializer known only during
        // simulation is an assignment where the declaration stands (`real w =
        // white_noise(p);`, LRM 4.6.4.6, 5.3); a constant one is the initial value.
        HExprId init = toType(expr(cn, *blockInitCtx_), v.type);
        ConstValue iv;
        if (isError(init)) continue;
        if (isConstant(init) && !usesParam(init) && constValue(init, iv))
          v.init = convertConst(iv, v.type);
        else
          pendingInit_ = init;
      } else {
        HExprId init = toType(expr(cn, cc), v.type);
        ConstValue iv;
        if (constValue(init, iv)) v.init = convertConst(iv, v.type);
      }
    }
  }
  Ctx* blockInitCtx_ = nullptr;                          // varDecl in a named analog block: the block's context
  HExprId pendingInit_;                                  // ... and the initializer to assign
  ScratchVec<std::pair<uint32_t, HExprId>> blockInits_;  // (variable, initializer) of the declarations being read
  // The bounds of one dimension `[left:right]`: constant integers (VA0616 otherwise).
  bool constDim(NodeId range, HDim& out) {
    Ctx cc;
    cc.mode = Ctx::Constant;
    HExprId le = toInt(expr(ast_.lhsNode(range), cc)), re = toInt(expr(ast_.rhsNode(range), cc));
    ConstValue l, r;
    if (!constValue(le, l) || !constValue(re, r)) return false;
    out = HDim{l.i, r.i};
    return true;
  }
  // The LRM sets no bound on the size of an array or a vector net; the compiler does.
  static constexpr uint64_t kMaxArrayElements = uint64_t(1) << 24;  // 128 MiB per copy of the storage
  static constexpr uint64_t kMaxVectorNet = uint64_t(1) << 20;
  bool tooManyElements(uint64_t n, uint64_t most, Symbol name, NodeId where) {
    if (n <= most) return false;
    c_.diags.report(DiagId::SemaArrayBounds, span(where))
        .arg(str(name))
        .arg("it would have " + std::to_string(n) + " elements")
        .label("too large: at most " + std::to_string(most));
    return true;
  }
  // After a dimension was added: the flat storage of the array (one dimension keeps its
  // bounds; several are stored row-major from 0).
  void setArrayShape(HVar& v, NodeId where) {
    uint64_t before = 1;  // the elements without this dimension
    for (size_t k = 0; k + 1 < v.dims.size(); ++k) before *= v.dims[k].size();
    uint64_t n = before * v.dims.back().size();
    if (tooManyElements(n, kMaxArrayElements, v.name, where)) {
      v.dims.back() = HDim{};
      n = before;
    }
    v.isArray = true;
    v.count = static_cast<uint32_t>(n);
    if (v.dims.size() == 1) {
      v.left = v.dims[0].left;
      v.descending = v.dims[0].descending();
    } else {
      v.left = 0;
      v.descending = false;
    }
  }

  // ---- arrays as values (LRM 3.2, 3.4.4, 4.2.14) ---------------------------------------------
  // An array value: an assignment pattern, an array variable or an array parameter,
  // flattened row-major, with its shape (elements per dimension, outermost first).
  struct ArrayVal {
    bool ok = false;
    ScratchVec<HExprId> elems;
    ScratchVec<uint32_t> shape;
    Type arrayType = Type::Error;  // the element type of a named array (a pattern has none)
  };
  static ScratchVec<uint32_t> shapeOf(const std::vector<HDim>& dims) {
    ScratchVec<uint32_t> s;
    for (const HDim& d : dims) s.push_back(d.count());
    return s;
  }
  static std::string shapeText(const ScratchVec<uint32_t>& s) {
    std::string t;
    for (uint32_t k : s) t += (t.empty() ? "" : "x") + std::to_string(k);
    return t;
  }
  bool isPattern(NodeId n) const {
    return ast_.kind(n) == NodeKind::AssignPattern || ast_.kind(n) == NodeKind::PatternRepeat;
  }
  void arrayError(NodeId n, const std::string& what, const char* label) {
    c_.diags.report(DiagId::SemaArrayValue, span(n)).arg(what).label(label);
  }

  ArrayVal arrayValue(NodeId n, Ctx& c) {
    n = unwrap(n);
    ArrayVal out;
    switch (ast_.kind(n)) {
      case NodeKind::Error: return out;
      case NodeKind::AssignPattern: {
        std::span<const uint32_t> kids = ast_.list(n);
        bool ok = true, nested = false, scalar = false;
        ScratchVec<uint32_t> sub;
        for (uint32_t k : kids) {
          NodeId kn = unwrap(NodeId(k));
          if (isPattern(kn)) {
            ArrayVal inner = arrayValue(kn, c);
            if (!inner.ok) {
              ok = false;
              continue;
            }
            if (scalar || (nested && inner.shape != sub)) {
              arrayError(kn,
                         "the elements of an assignment pattern must all be values, or all be patterns of one shape",
                         "this one differs");
              ok = false;
              continue;
            }
            nested = true;
            sub = inner.shape;
            out.elems.insert(out.elems.end(), inner.elems.begin(), inner.elems.end());
          } else {
            if (nested) {
              arrayError(kn,
                         "the elements of an assignment pattern must all be values, or all be patterns of one shape",
                         "this one differs");
              ok = false;
              continue;
            }
            scalar = true;
            HExprId e = expr(kn, c);
            if (isError(e)) ok = false;
            out.elems.push_back(e);
          }
        }
        out.shape.push_back(static_cast<uint32_t>(kids.size()));
        out.shape.insert(out.shape.end(), sub.begin(), sub.end());
        out.ok = ok;
        return out;
      }
      case NodeKind::PatternRepeat: {  // '{n{a, b}}: the list n times
        Ctx cc;
        cc.mode = Ctx::Constant;
        HExprId count = toInt(expr(ast_.lhsNode(n), cc));
        ConstValue cv;
        ArrayVal inner = arrayValue(ast_.rhsNode(n), c);
        if (!constValue(count, cv) || !inner.ok) return out;
        if (cv.i < 1 || cv.i * static_cast<int64_t>(inner.elems.size()) > (1 << 20)) {
          arrayError(ast_.lhsNode(n), "the replication count of an assignment pattern is " + std::to_string(cv.i),
                     "must be a positive constant of sensible size");
          return out;
        }
        out.shape = inner.shape;
        out.shape[0] *= static_cast<uint32_t>(cv.i);
        for (int64_t k = 0; k < cv.i; ++k) out.elems.insert(out.elems.end(), inner.elems.begin(), inner.elems.end());
        out.ok = true;
        return out;
      }
      case NodeKind::Ident: {
        uint32_t tok = ast_.mainToken(n);
        const Entity* e = scope_.find(sym(tok));
        if (e && e->kind == Entity::Param && m_.params[e->index].isArray()) {
          const HParam& p = m_.params[e->index];
          out.elems.assign(p.elems.begin(), p.elems.end());
          out.shape = shapeOf(p.dims);
          out.arrayType = p.type;
          out.ok = true;
          return out;
        }
        if (e && e->kind == Entity::Var && m_.vars[e->index].isArray) {
          if (c.mode == Ctx::Constant) {
            c_.diags.report(DiagId::ConstNotConstant, span(n))
                .arg("variable `" + str(m_.vars[e->index].name) + "`")
                .label("its value is only known during simulation");
            return out;
          }
          if (c.function != kNone32 && m_.vars[e->index].function != c.function) {  // LRM 4.7.1
            c_.diags.report(DiagId::SemaFunctionScope, DiagSpan::token(tok))
                .arg("variable")
                .arg(text(tok))
                .label("declared in the module, outside the function");
            return out;
          }
          HVar& v = m_.vars[e->index];
          v.read = true;
          for (uint32_t k = 0; k < v.count; ++k) out.elems.push_back(cellElement(e->index, cellIndexExpr(v, k, n), n));
          out.shape = shapeOf(v.dims);
          out.arrayType = v.type;
          out.ok = true;
          return out;
        }
        if (!e) {
          unknownName("array", tok);
          return out;
        }
        break;
      }
      case NodeKind::
          RangeSelect: {  // `a[l:r]`: a part of a one-dimensional array (a filter's coefficients, LRM 4.5.11)
        if (ast_.kind(unwrap(ast_.lhsNode(n))) != NodeKind::Ident) break;
        uint32_t tok = ast_.mainToken(unwrap(ast_.lhsNode(n)));
        const Entity* e = scope_.find(sym(tok));
        const bool isParam = e && e->kind == Entity::Param && m_.params[e->index].isArray();
        const bool isVar = e && e->kind == Entity::Var && m_.vars[e->index].isArray;
        if (!isParam && !isVar) break;
        const std::vector<HDim>& dims = isParam ? m_.params[e->index].dims : m_.vars[e->index].dims;
        if (dims.size() != 1) {
          arrayError(n,
                     "a part-select of `" + std::string(text(tok)) + "`, which has " + std::to_string(dims.size()) +
                         " dimensions",
                     "select from a one-dimensional array");
          return out;
        }
        Ctx cc;
        cc.mode = Ctx::Constant;
        uint32_t bounds = ast_.rhs(n);
        auto lo = quietConst(toInt(expr(ast_.pairFirst(bounds), cc))),
             hi = quietConst(toInt(expr(ast_.pairSecond(bounds), cc)));
        if (!lo || !hi) {
          arrayError(n, "the bounds of a part-select of array `" + std::string(text(tok)) + "` are not constant",
                     "give constant bounds");
          return out;
        }
        int64_t cl = dims[0].cell(lo->i), cr = dims[0].cell(hi->i);
        if (cl < 0 || cr < 0 || (dims[0].descending() ? lo->i < hi->i : lo->i > hi->i)) {
          arrayError(n,
                     "the part-select [" + std::to_string(lo->i) + ":" + std::to_string(hi->i) +
                         "] is not inside array `" + std::string(text(tok)) + "` [" + std::to_string(dims[0].left) +
                         ":" + std::to_string(dims[0].right) + "] in its direction",
                     "select elements inside the array");
          return out;
        }
        if (isVar && c.mode == Ctx::Constant) {
          c_.diags.report(DiagId::ConstNotConstant, span(n))
              .arg("variable `" + std::string(text(tok)) + "`")
              .label("its value is only known during simulation");
          return out;
        }
        for (int64_t k = cl; k <= cr; ++k) {
          if (isParam) {
            out.elems.push_back(m_.params[e->index].elems[static_cast<size_t>(k)]);
          } else {
            HVar& v = m_.vars[e->index];
            v.read = true;
            out.elems.push_back(cellElement(e->index, cellIndexExpr(v, static_cast<uint32_t>(k), n), n));
          }
        }
        out.shape.push_back(static_cast<uint32_t>(cr - cl + 1));
        out.arrayType = isParam ? m_.params[e->index].type : m_.vars[e->index].type;
        out.ok = true;
        return out;
      }
      case NodeKind::Index: {  // a slice `m[i]` of a multi-dimensional array variable (LRM 5.7, 4.7.2)
        ScratchVec<NodeId> idx;
        NodeId base = indexChain(n, idx);
        const Entity* e = ast_.kind(base) == NodeKind::Ident ? scope_.find(sym(ast_.mainToken(base))) : nullptr;
        if (!e || e->kind != Entity::Var || !m_.vars[e->index].isArray || idx.size() >= m_.vars[e->index].dims.size())
          break;
        if (c.mode == Ctx::Constant) {
          c_.diags.report(DiagId::ConstNotConstant, span(n))
              .arg("variable `" + str(m_.vars[e->index].name) + "`")
              .label("its value is only known during simulation");
          return out;
        }
        if (c.function != kNone32 && m_.vars[e->index].function != c.function) {  // LRM 4.7.1
          c_.diags.report(DiagId::SemaFunctionScope, DiagSpan::token(ast_.mainToken(base)))
              .arg("variable")
              .arg(text(ast_.mainToken(base)))
              .label("declared in the module, outside the function");
          return out;
        }
        ScratchVec<HExprId> cells;
        if (!sliceCells(n, e->index, idx, c, cells, out.shape)) return out;
        HVar& v = m_.vars[e->index];
        v.read = true;
        for (HExprId cell : cells) out.elems.push_back(cellElement(e->index, cell, n));
        out.arrayType = v.type;
        out.ok = true;
        return out;
      }
      default: break;
    }
    HExprId e = expr(n, c);
    if (!isError(e))
      arrayError(n, "an array is expected here",
                 "a single value: write an assignment pattern `'{...}` or the name of an array");
    return out;
  }
  // The index expression that addresses flat cell k of an array variable (what the
  // lowering's cell mapping turns back into k).
  HExprId cellIndexExpr(const HVar& v, uint32_t k, NodeId n) {
    int64_t i = v.dims.size() == 1 ? (v.descending ? v.left - k : v.left + k) : k;
    return intImm(static_cast<int32_t>(i), n);
  }
  // Checks an array value against the shape of its destination and converts its elements.
  bool fitArray(ArrayVal& a, Type t, const ScratchVec<uint32_t>& shape, NodeId where, const std::string& what) {
    if (!a.ok) return false;
    uint64_t want = 1;
    for (uint32_t k : shape) want *= k;
    bool same = a.shape == shape || (a.shape.size() == 1 && shape.size() == 1 && a.shape[0] == shape[0]);
    if (!same) {
      arrayError(where,
                 what + " has " + std::to_string(want) + " element(s)" +
                     (shape.size() > 1 ? " (" + shapeText(shape) + ")" : "") + ", but the value has " +
                     std::to_string(a.elems.size()) + (a.shape.size() > 1 ? " (" + shapeText(a.shape) + ")" : ""),
                 "one value is needed for every element");
      return false;
    }
    if (a.arrayType != Type::Error && t != Type::Error &&
        a.arrayType != t) {  // LRM 5.7: array assignment needs equal element types
      arrayError(where,
                 what + " has " + std::string(typeName(t)) + " elements, but the array assigned to it has " +
                     std::string(typeName(a.arrayType)) + " elements",
                 "the element types differ");
      return false;
    }
    bool ok = true;
    for (HExprId& e : a.elems) {
      e = toType(e, t);
      ok = ok && !isError(e);
    }
    return ok;
  }
  // The flat cell of indices `idx` into an array with dimensions `dims` (row-major), or
  // -1 if one index is outside its dimension.
  HExprId flatIndex(const std::vector<HDim>& dims, const ScratchVec<HExprId>& idx, NodeId n) {
    HExprId flat, valid;
    for (size_t k = 0; k < dims.size(); ++k) {
      HExprId left = intImm(static_cast<int32_t>(dims[k].left), n);
      HExprId cell = dims[k].descending() ? add(HOp::Sub, Type::Integer, left.v, idx[k].v, n)
                                          : add(HOp::Sub, Type::Integer, idx[k].v, left.v, n);
      HExprId ok =
          add(HOp::LogAnd, Type::Integer, add(HOp::CmpGe, Type::Integer, cell.v, intImm(0, n).v, n).v,
              add(HOp::CmpLt, Type::Integer, cell.v, intImm(static_cast<int32_t>(dims[k].count()), n).v, n).v, n);
      flat = k == 0 ? cell
                    : add(HOp::Add, Type::Integer,
                          add(HOp::Mul, Type::Integer, flat.v, intImm(static_cast<int32_t>(dims[k].count()), n).v, n).v,
                          cell.v, n);
      valid = k == 0 ? ok : add(HOp::LogAnd, Type::Integer, valid.v, ok.v, n);
    }
    return select(valid, flat, intImm(-1, n), Type::Integer, n);
  }
  // `a[i][j]...`: the base and the index expressions, outermost first.
  NodeId indexChain(NodeId n, ScratchVec<NodeId>& idx) {
    while (ast_.kind(n) == NodeKind::Index) {
      idx.push_back(ast_.rhsNode(n));
      n = unwrap(ast_.lhsNode(n));
    }
    std::reverse(idx.begin(), idx.end());
    return n;
  }
  bool rankOk(size_t want, size_t got, NodeId n, Symbol name, const char* what) {
    if (want == got) return true;
    arrayError(n,
               std::string(what) + " `" + str(name) + "` has " + std::to_string(want) + " dimension(s), but " +
                   std::to_string(got) + " index(es) are given",
               got < want ? "select one element: give an index for every dimension" : "too many indices");
    return false;
  }
  // An element of an array variable: one index per dimension.
  HExprId varElement(NodeId n, uint32_t var, const ScratchVec<NodeId>& idxNodes, Ctx& c) {
    const Symbol name = m_.vars[var].name;  // (an index may add hidden variables: no reference into the table)
    if (!rankOk(m_.vars[var].dims.size(), idxNodes.size(), n, name, "array")) return errorExpr(n);
    ScratchVec<HExprId> idx;
    bool bad = false;
    for (NodeId in : idxNodes) {
      HExprId raw = expr(in, c);
      ConstValue cv;
      if (!isError(raw) && isConstant(raw) && m_.type(raw) == Type::Real &&
          (!constValue(raw, cv) || !std::isfinite(cv.r))) {
        if (!isError(raw) && cv.type == Type::Real)
          arrayError(in, "the index of array `" + str(name) + "` is not a finite number", "an index must be finite");
        return errorExpr(n);
      }
      HExprId e = toInt(raw);
      bad = bad || isError(e);
      idx.push_back(e);
    }
    if (bad) return errorExpr(n);
    return idx.size() == 1 ? idx[0] : flatIndex(m_.vars[var].dims, idx, n);
  }
  // The flat cells of the slice `v[i]...` (fewer indices than dimensions, LRM 5.7): one per
  // element of the remaining dimensions, row-major; -1 (no cell) when a leading index is
  // outside its dimension. `shape` gets the slice's dimensions.
  bool sliceCells(NodeId n, uint32_t var, const ScratchVec<NodeId>& idxNodes, Ctx& c, ScratchVec<HExprId>& cells,
                  ScratchVec<uint32_t>& shape) {
    const std::vector<HDim> dims = m_.vars[var].dims;
    ScratchVec<HExprId> idx;
    for (NodeId in : idxNodes) {
      HExprId e = toInt(expr(in, c));
      if (isError(e)) return false;
      idx.push_back(e);
    }
    std::vector<HDim> lead(dims.begin(), dims.begin() + static_cast<std::ptrdiff_t>(idx.size()));
    HExprId at = flatIndex(lead, idx, n);
    uint32_t rest = 1;
    for (size_t k = idx.size(); k < dims.size(); ++k) {
      rest *= dims[k].count();
      shape.push_back(dims[k].count());
    }
    HExprId inside = add(HOp::CmpGe, Type::Integer, at.v, intImm(0, n).v, n);
    HExprId base = add(HOp::Mul, Type::Integer, at.v, intImm(static_cast<int32_t>(rest), n).v, n);
    for (uint32_t r = 0; r < rest; ++r)
      cells.push_back(select(inside, add(HOp::Add, Type::Integer, base.v, intImm(static_cast<int32_t>(r), n).v, n),
                             intImm(-1, n), Type::Integer, n));
    return true;
  }
  // An element of an array parameter: the element's own expression for constant
  // indices, else a selection among the elements (0 outside the array).
  HExprId paramElement(NodeId n, uint32_t pi, const ScratchVec<NodeId>& idxNodes, Ctx& c) {
    const HParam& p = m_.params[pi];
    if (!rankOk(p.dims.size(), idxNodes.size(), n, p.name, "parameter array")) return errorExpr(n);
    ScratchVec<HExprId> idx;
    bool bad = false, allConst = true;
    int64_t flat = 0;
    for (size_t k = 0; k < idxNodes.size(); ++k) {
      HExprId raw = expr(idxNodes[k], c);
      ConstValue cv;
      if (!isError(raw) && isConstant(raw) && m_.type(raw) == Type::Real &&
          (!constValue(raw, cv) || !std::isfinite(cv.r))) {
        if (cv.type == Type::Real)
          arrayError(idxNodes[k], "the index of parameter array `" + str(p.name) + "` is not a finite number",
                     "an index must be finite");
        return errorExpr(n);
      }
      HExprId e = toInt(raw);
      bad = bad || isError(e);
      idx.push_back(e);
      if (bad) continue;
      if (auto v = quietConst(e); v && isConstant(e)) {
        int64_t cell = p.dims[k].cell(v->i);
        if (cell < 0) {
          arrayError(idxNodes[k],
                     "index " + std::to_string(v->i) + " is outside parameter array `" + str(p.name) + "` [" +
                         std::to_string(p.dims[k].left) + ":" + std::to_string(p.dims[k].right) + "]",
                     "outside the array");
          return errorExpr(n);
        }
        flat = flat * p.dims[k].count() + cell;
      } else {
        allConst = false;
      }
    }
    if (bad || p.elems.size() != shapeCount(p.dims)) return errorExpr(n);
    if (allConst) return p.elems[static_cast<size_t>(flat)];
    HExprId f = flatIndex(p.dims, idx, n);
    HExprId result = toType(intImm(0, n), p.type == Type::String ? Type::Real : p.type);
    if (p.type == Type::String)
      result = add(HOp::Const, Type::String, c_.pool.getString(c_.strings.intern("")).v, 0, n);
    for (size_t k = p.elems.size(); k-- > 0;)
      result = select(add(HOp::CmpEq, Type::Integer, f.v, intImm(static_cast<int32_t>(k), n).v, n), p.elems[k], result,
                      p.type, n);
    return result;
  }
  static size_t shapeCount(const std::vector<HDim>& dims) {
    size_t n = 1;
    for (const HDim& d : dims) n *= d.count();
    return n;
  }

  // `real a, b[0:3], c = 1.0;` at module level, in a block or in a function body.
  // `mark` is the scope a local name is declared in (SIZE_MAX: the module scope).
  void varDecl(NodeId n, size_t mark, uint32_t function) {
    uint32_t mainTok = ast_.mainToken(n);
    TK k = c_.ts.kind(mainTok);
    if (c_.language != Language::Verilog) {  // (a Verilog design's are the digital lowering's: 64 bits)
      if (k == TK::KwTime)
        k = TK::KwInteger;  // 1364 4.9: `time` holds integers (EXTEND: 64 bits, unsigned)
      else if (k == TK::KwRealtime)
        k = TK::KwReal;  // 1364 4.9: `realtime` is `real`
    }
    if (k != TK::KwInteger && k != TK::KwReal && k != TK::KwString) {
      unimplemented(n);
      return;
    }
    for (uint32_t id : ast_.list(n)) {
      NodeId d(id);
      if (ast_.kind(d) != NodeKind::Ident && ast_.kind(d) != NodeKind::Declarator) {
        unimplemented(d);
        continue;
      }
      uint32_t tok = ast_.mainToken(d);
      HVar v;
      v.name = sym(tok);
      v.type = k == TK::KwInteger ? Type::Integer : k == TK::KwString ? Type::String : Type::Real;
      v.node = d;
      v.function = function;
      // A formal of the function being declared gets its type here (`input x; real x;`).
      if (function != kNone32)
        if (const Entity* e = scope_.find(v.name);
            e && e->kind == Entity::Var && m_.vars[e->index].function == function && !m_.vars[e->index].node.valid()) {
          HVar& formal = m_.vars[e->index];
          formal.type = v.type;
          formal.node = d;
          std::vector<HDim> fromPort = formal.dims;  // `inout [0:1] a;` gives the dimensions too
          formal.dims.clear();
          formal.isArray = false;
          declarator(d, formal);
          if (formal.dims.empty() && !fromPort.empty()) {
            formal.dims = fromPort;
            setArrayShape(formal, d);
          } else if (!fromPort.empty() && shapeOf(formal.dims) != shapeOf(fromPort)) {
            arrayError(d,
                       "argument `" + str(formal.name) + "` is declared with dimensions " +
                           shapeText(shapeOf(fromPort)) + " and " + shapeText(shapeOf(formal.dims)),
                       "the two declarations differ");
          }
          if (e->index == m_.functions.back().result) m_.functions.back().type = v.type;
          continue;
        }
      pendingInit_ = HExprId();
      declarator(d, v);
      Entity e{Entity::Var, static_cast<uint32_t>(m_.vars.size()), tok};
      if (mark != SIZE_MAX) {
        declareLocal(v.name, e, mark);
        if (pendingInit_.valid()) blockInits_.emplace_back(e.index, pendingInit_);
        pendingInit_ = HExprId();
        m_.vars.push_back(v);
      } else if (declare(v.name, e, "variable")) {
        m_.vars.push_back(v);
      }
    }
  }

  // ---- analog functions (LRM 4.7) ----------------------------------------------------------
  // analog function [type] name; input/output/inout a, b; type a, b; locals; statement endfunction
  // Inside the body the function's name is the variable that holds the result.
  void functionDecl(NodeId n) {
    uint32_t nameTok = ast_.mainToken(n);
    std::span<const uint32_t> children = ast_.list(n);
    bool analog = false;
    Type rtype = Type::Real;
    for (uint32_t ch : children) {
      NodeId cn = unwrap(NodeId(ch));
      if (ast_.kind(cn) != NodeKind::Modifier) continue;
      TK k = c_.ts.kind(ast_.mainToken(cn));
      if (k == TK::KwAnalog)
        analog = true;
      else if (k == TK::KwInteger)
        rtype = Type::Integer;
      else if (k == TK::KwString)
        rtype = Type::String;  // LRM A.2.6 analog_function_type
      else if (k != TK::KwReal)
        unimplemented(cn);
    }
    if (!analog) {  // a digital function: the digital half's (an analog block cannot call it, mixed::check)
      // IEEE 1364 10.4.1, LRM A.2.6: a function's formals are inputs.
      for (uint32_t ch : children) {
        NodeId cn = unwrap(NodeId(ch));
        if (ast_.kind(cn) == NodeKind::PortDecl && c_.ts.kind(ast_.mainToken(cn)) != TK::KwInput)
          c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(ast_.mainToken(cn)))
              .arg("an `" + std::string(text(ast_.mainToken(cn))) + "` formal")
              .arg("a function")
              .label("a function's formals are inputs (IEEE 1364-2005 10.4.1, LRM A.2.6)");
      }
      return;
    }
    uint32_t fi = static_cast<uint32_t>(m_.functions.size());
    m_.functions.emplace_back();
    m_.functions[fi].name = sym(nameTok);
    m_.functions[fi].type = rtype;
    m_.functions[fi].node = n;
    m_.functions[fi].firstVar = static_cast<uint32_t>(m_.vars.size());
    size_t mark = scopeMark();
    HVar result;
    result.name = sym(nameTok);
    result.type = rtype;
    result.node = n;
    result.read = true;
    result.function = fi;
    m_.functions[fi].result = static_cast<uint32_t>(m_.vars.size());
    declareLocal(result.name, Entity{Entity::Var, static_cast<uint32_t>(m_.vars.size()), nameTok}, mark);
    m_.vars.push_back(result);
    // Formals first (their type declarations may come in any order after them).
    for (uint32_t ch : children) {
      NodeId cn = unwrap(NodeId(ch));
      if (ast_.kind(cn) != NodeKind::PortDecl) continue;
      TK k = c_.ts.kind(ast_.mainToken(cn));
      PortDir dir = k == TK::KwInput ? PortDir::Input : k == TK::KwOutput ? PortDir::Output : PortDir::Inout;
      std::vector<HDim> dims;
      for (uint32_t id : ast_.list(cn)) {
        NodeId d(id);
        if (ast_.kind(d) == NodeKind::Range) {  // input [0:1] a: an array argument
          HDim dim;
          if (constDim(d, dim)) dims.push_back(dim);
          continue;
        }
        if (ast_.kind(d) != NodeKind::Ident) {
          unimplemented(d);
          continue;
        }
        HVar v;
        v.name = sym(ast_.mainToken(d));
        v.read = true;
        if (!dims.empty()) {
          v.dims = dims;
          setArrayShape(v, d);
        }
        v.function = fi;  // node stays 0 until its type declaration is seen
        m_.functions[fi].args.push_back(HFunction::Arg{static_cast<uint32_t>(m_.vars.size()), dir});
        declareLocal(v.name, Entity{Entity::Var, static_cast<uint32_t>(m_.vars.size()), ast_.mainToken(d)}, mark);
        m_.vars.push_back(v);
      }
    }
    for (size_t i = 0; i + 1 < children.size(); ++i) {
      NodeId cn = unwrap(NodeId(children[i]));
      if (ast_.kind(cn) == NodeKind::VarDecl)
        varDecl(cn, mark, fi);
      else if (ast_.kind(cn) == NodeKind::ParamGroup)
        localParamGroup(cn, mark, Symbol{});
      else if (ast_.kind(cn) == NodeKind::WireDecl || ast_.kind(cn) == NodeKind::NetDecl ||
               ast_.kind(cn) == NodeKind::EventDecl)  // A.2.6: integer, real, string, parameter only
        c_.diags.report(DiagId::SemaFunctionScope, span(cn))
            .arg("a declaration of kind")
            .arg(text(ast_.mainToken(cn)))
            .label("an analog function declares integer, real, string and parameter items only (LRM A.2.6, A.2.8)");
      else if (ast_.kind(cn) != NodeKind::PortDecl && ast_.kind(cn) != NodeKind::Modifier)
        unimplemented(cn);
    }
    if (m_.functions[fi].args.empty())  // LRM 4.7.1: an analog function has at least one input
      c_.diags.report(DiagId::SemaFunctionRule, DiagSpan::token(nameTok))
          .arg(text(nameTok))
          .arg("it has no formal argument")
          .label("declare at least one, with its direction (LRM 4.7.1)");
    for (const HFunction::Arg& a : m_.functions[fi].args)
      if (!m_.vars[a.var].node.valid()) {  // LRM 4.7.1: every formal is declared with a type
        c_.diags.report(DiagId::SemaFunctionRule, DiagSpan::token(nameTok))
            .arg(text(nameTok))
            .arg("its argument `" + str(m_.vars[a.var].name) + "` has no type")
            .label("declare it `real` or `integer` (LRM 4.7.1)");
        m_.vars[a.var].node = n;
      }
    Ctx c;
    c.mode = Ctx::Analog;
    c.function = fi;
    ScratchVec<JumpTarget> outer = std::move(jumps_);
    jumps_.assign(1, JumpTarget{JumpTarget::Function, Symbol()});
    if (!children.empty()) m_.functions[fi].body = stmt(NodeId(children.back()), c);
    if (uint32_t r = jumps_.front().flag; r != kNone32 && !children.empty()) {  // `return`: reset at the entry
      resolvedFlags_.insert(r);
      m_.functions[fi].body = blockOf({setFlag(r, 0, n).v, m_.functions[fi].body.v}, n);
    }
    jumps_ = std::move(outer);
    m_.functions[fi].numVars = static_cast<uint32_t>(m_.vars.size()) - m_.functions[fi].firstVar;
    leaveScope(mark);
    declare(m_.functions[fi].name, Entity{Entity::Function, fi, nameTok}, "function");
  }

  // A call of an analog function. An argument for an `output` or `inout` formal is a variable.
  HExprId userCall(NodeId n, uint32_t fi, Ctx& c) {
    const HFunction f = m_.functions[fi];
    std::span<const uint32_t> args = ast_.list(n);
    uint32_t tok = ast_.mainToken(n);
    if (c.mode != Ctx::Analog) {
      c_.diags.report(c.mode == Ctx::Constant ? DiagId::ConstNotConstant : DiagId::SemaWrongContext, span(n))
          .arg("a call of analog function `" + str(f.name) + "`")
          .arg("a digital process");
      return errorExpr(n);
    }
    if (args.size() != f.args.size()) {
      c_.diags.report(DiagId::SemaArgCount, span(n))
          .arg(text(tok))
          .arg(std::to_string(f.args.size()))
          .arg(static_cast<long long>(args.size()))
          .label("wrong number of arguments")
          .secondary(DiagSpan::token(ast_.mainToken(f.node)), "function declared here");
      for (uint32_t a : args) expr(NodeId(a), c);
      return errorExpr(n);
    }
    // One entry per cell of each formal: an array formal takes as many as it has elements
    // (LRM 4.7.2: an array argument is copied in and out element by element).
    ScratchVec<uint32_t> ids;
    bool bad = false;
    for (size_t i = 0; i < args.size(); ++i) {
      NodeId an = unwrap(NodeId(args[i]));
      const HVar formal = m_.vars[f.args[i].var];
      if (formal.isArray) {
        ArrayVal a = arrayValue(an, c);
        if (!fitArray(a, formal.type, shapeOf(formal.dims), an,
                      "argument `" + str(formal.name) + "` of `" + str(f.name) + "`")) {
          bad = true;
          continue;
        }
        if (f.args[i].dir != PortDir::Input)
          for (HExprId e : a.elems)
            if (m_.op(e) != HOp::VarRef && m_.op(e) != HOp::VarIndex) {  // LRM 4.7.2
              c_.diags.report(DiagId::SemaAssignTarget, span(m_.nodeOf(e)))
                  .arg("expression")
                  .arg(text(ast_.mainToken(m_.nodeOf(e))))
                  .label("an element of an `output` or `inout` array argument must be a variable")
                  .secondary(DiagSpan::token(ast_.mainToken(f.node)), "function declared here");
              bad = true;
              break;
            }
        for (HExprId e : a.elems) ids.push_back(e.v);
        continue;
      }
      if (isPattern(an)) {
        arrayError(an, "argument `" + str(formal.name) + "` of `" + str(f.name) + "` is not an array",
                   "a single value is expected here");
        bad = true;
        continue;
      }
      HExprId e;
      if (f.args[i].dir == PortDir::Input) {
        e = toType(expr(an, c), formal.type);
      } else {
        e = expr(an, c);
        if (!isError(e) && m_.op(e) != HOp::VarRef && m_.op(e) != HOp::VarIndex) {  // LRM 4.7.2
          c_.diags.report(DiagId::SemaAssignTarget, span(an))
              .arg("expression")
              .arg(text(ast_.mainToken(an)))
              .label("an `output` or `inout` argument must be a variable")
              .secondary(DiagSpan::token(ast_.mainToken(f.node)), "function declared here");
          e = errorExpr(an);
        } else if (!isError(e) && (m_.type(e) == Type::String) != (formal.type == Type::String) &&
                   formal.type != Type::Error) {  // it is assigned the formal's value
          c_.diags.report(DiagId::SemaTypeMismatch, span(an))
              .arg(aType(formal.type) + " variable")
              .arg(aType(m_.type(e)) + " variable")
              .label("argument `" + str(formal.name) + "` of `" + str(f.name) + "` is assigned to it");
          e = errorExpr(an);
        }
      }
      bad = bad || isError(e);
      ids.push_back(e.v);
    }
    if (bad) return errorExpr(n);
    uint32_t x = static_cast<uint32_t>(m_.extra.size());
    m_.extra.push_back(static_cast<uint32_t>(ids.size()));
    m_.extra.insert(m_.extra.end(), ids.begin(), ids.end());
    return add(HOp::UserCall, f.type, fi, x, n);
  }

  template <class Names>
  static std::string closest(std::string_view name, const Names& names) {
    std::string best;
    size_t bestDist = name.size() < 6 ? 1 : 2;  // short names: one edit at most
    for (const auto& cand : names) {
      size_t d = editDistance(name, cand);
      if (d > 0 && (d < bestDist || (d == bestDist && best.empty()))) {  // the first of equally close names
        bestDist = d;
        best = std::string(cand);
      }
    }
    return best;
  }
  std::string closestInScope(std::string_view name) const {
    std::vector<std::string_view> names;
    for (uint32_t s : scope_.symbols()) names.push_back(c_.strings.str(Symbol(s)));
    return closest(name, names);
  }
  void unknownName(const char* what, uint32_t tok) {
    auto b = c_.diags.report(DiagId::SemaUnknownName, DiagSpan::token(tok));
    b.arg(what).arg(text(tok)).label("not declared");
    std::string guess = closestInScope(text(tok));
    if (!guess.empty()) b.help("a similar name exists: `" + guess + "`");
  }
  // Annex B: the analog operators, the math and event functions and `break`, `continue`,
  // `return` are keywords of Verilog-A/AMS (spelled without `$`): no declaration takes them.
  bool reservedName(Symbol s, uint32_t tok) {
    if (c_.language == Language::Verilog || c_.ts.kind(tok) != TK::Identifier) return false;
    const bool reserved = c_.values.name(s, c_.strings).reserved;
    std::string_view t = c_.strings.str(s);
    if (!reserved && (c_.ts.marks.empty() || t != "net_resolution")) return false;
    if (std::string_view written = text(tok); !written.empty() && written[0] == '\\')
      return false;      // an escaped identifier is no keyword
    int keywordSet = 1;  // in a `begin_keywords region of an IEEE 1364 set the Verilog-AMS words are names (LRM 10.6)
    for (const TokenStream::Mark& mk : c_.ts.marks)
      if (mk.kind == TokenStream::Mark::KeywordSet && mk.token <= tok) keywordSet = mk.a;
    if (!inKeywordSet(t, reserved, keywordSet)) return false;
    c_.diags.report(DiagId::SemaReservedName, DiagSpan::token(tok)).arg(t).label("a reserved word");
    return true;
  }
  bool declare(Symbol s, Entity e, const char* what) {
    // A function of its own named after a 2023 addition (expm1, ln1p) still compiles (LRM 10.6).
    if (!(e.kind == Entity::Function && c_.values.name(s, c_.strings).newKeyword) && reservedName(s, e.tok))
      return false;
    if (const Entity* prev = scope_.find(s)) {
      c_.diags.report(DiagId::SemaRedefinition, DiagSpan::token(e.tok))
          .arg(what)
          .arg(str(s))
          .label("already declared")
          .secondary(DiagSpan::token(prev->tok), std::string("previous declaration, as a ") + kindName(prev->kind));
      return false;
    }
    scope_.insert(s, e);
    return true;
  }

  // ---- type conversion ------------------------------------------------------------------
  bool numeric(HExprId e) {
    Type t = m_.type(e);
    if (t == Type::Real || t == Type::Integer || t == Type::Long) return true;
    if (t != Type::Error)
      c_.diags.report(DiagId::SemaTypeMismatch, span(m_.nodeOf(e)))
          .arg("a number")
          .arg(aType(t))
          .label("this is not numeric");
    return false;
  }
  // A string literal used as a number is the integer of its bytes, the first character
  // the most significant (LRM 3.7, 1364 3.6): "A" is 65; wider than 32 bits it keeps the
  // low 32 bits.
  HExprId literalAsInt(HExprId e) {
    if (!isStringLiteral(e)) return e;
    std::string_view text = c_.strings.str(c_.pool.value(InternId(m_.a(e))).s);
    uint32_t v = 0;
    for (unsigned char ch : text) v = (v << 8) | ch;
    return add(HOp::Const, Type::Integer, c_.pool.getInt(static_cast<int32_t>(v)).v, 0, m_.nodeOf(e));
  }

  HExprId toReal(HExprId e) {
    if (m_.type(e) == Type::Real) return e;
    e = literalAsInt(e);
    if (isError(e)) return e;
    return numeric(e) ? integerToReal(e) : errorExpr(m_.nodeOf(e));
  }
  // An integer of 32 bits: a value on its own (an index, a count). See assignedInteger for one that is assigned.
  HExprId toInt(HExprId e) {
    e = literalAsInt(e);
    if (paramInit_ && m_.type(e) == Type::Real && !usesParam(e) &&
        isConstant(e))  // a parameter's value: rounded, its low 32 bits (the suite's model)
      if (auto v = quietConst(e); v && v->type == Type::Real)
        return intImm(static_cast<int32_t>(wrapInt32(realToInt64(v->r))), m_.nodeOf(e));
    if (paramInit_ && m_.type(e) == Type::Real && usesParam(e))  // the same at set-up time: through 64 bits
      return add(HOp::Cvt, Type::Integer, add(HOp::Cvt, Type::Long, e.v, 0, m_.nodeOf(e)).v, 0, m_.nodeOf(e));
    if (m_.type(e) == Type::Long) return fold(add(HOp::Cvt, Type::Integer, e.v, 0, m_.nodeOf(e)));  // the low 32 bits
    if (m_.type(e) == Type::Integer || isError(e)) return e;
    if (!numeric(e)) return errorExpr(m_.nodeOf(e));
    return add(HOp::RealToInt, Type::Integer, e.v, 0, m_.nodeOf(e));
  }
  HExprId toType(HExprId e, Type t) {
    if (t == Type::Real) return toReal(e);
    if (t == Type::Integer) return integral(e) ? assignedInteger(e) : toInt(e);
    if (m_.type(e) == t || isError(e)) return e;
    c_.diags.report(DiagId::SemaTypeMismatch, span(m_.nodeOf(e))).arg(aType(t)).arg(aType(m_.type(e)));
    return errorExpr(m_.nodeOf(e));
  }

  // ---- integer expressions: width and signedness (IEEE 1364-2005 5.4, 5.5; LRM 3.2, 4.2) ----------
  // An integer expression has a shape: its width in bits | kSignedShape. Up to 32 bits its type is
  // Integer (the value held as 32 two's complement bits, extended from the width by the signedness),
  // beyond that Type::Long (the same with 64 bits).
  //
  // An operation is first computed at the width and signedness of its own operands. Inside a wider
  // or unsigned expression, or assigned to an integer variable, it is made again from its operands
  // in that context (5.4.1, 5.5.2; `inContext`). Two rules of the analog language differ from 1364:
  //   - in arithmetic the result of a comparison or a logical operation is an integer value, 0 or 1
  //     (LRM 4.2.1, 4.2.5): `-5 * (a > b)` is -5 or 0. (Compared itself, in a concatenation and in a
  //     display field it is one unsigned bit.) A discrete value read in an analog block is an integer
  //     too (LRM 7.3.1);
  //   - a 32-bit operation is that of `integer` operands (LRM 3.2): beyond 32 bits its value is
  //     extended (LRM 4.2.9), the operation is not widened.
  static constexpr uint32_t kSignedShape = HModule::kSignedShape;
  static constexpr uint32_t kIntegerShape = 32 | kSignedShape;  // of an `integer`
  static constexpr uint32_t kLongShape = 64 | kSignedShape;
  static constexpr uint32_t widthOf(uint32_t shape) { return HModule::widthOf(shape); }
  static constexpr bool isSignedShape(uint32_t shape) { return (shape & kSignedShape) != 0; }
  static constexpr uint32_t commonShape(uint32_t x, uint32_t y) { return HModule::commonShape(x, y); }
  static constexpr uint32_t lowMask(uint32_t width) { return width >= 32 ? ~uint32_t(0) : (uint32_t(1) << width) - 1; }

  // An operation as it was written, its operands as they are on their own.
  struct IntegerOperation {
    TK op = TK::Eof;  // the operator; TK::Question for `cond ? a : b`; Eof: none
    HExprId a, b;
    HExprId cond = {};
  };
  // The operations whose HIR does not say so itself (see operationOf), by expression.
  std::unordered_map<uint32_t, IntegerOperation> operations_;

  bool integral(HExprId e) const { return m_.type(e) == Type::Integer || m_.type(e) == Type::Long; }
  // An integer variable or parameter that is no array: what a bit or part select names.
  bool integralObject(const Entity& e) const {
    if (e.kind == Entity::Var) return !m_.vars[e.index].isArray && m_.vars[e.index].type == Type::Integer;
    return e.kind == Entity::Param && !m_.params[e.index].isArray() &&
           (m_.params[e.index].type == Type::Integer || m_.params[e.index].type == Type::Long);
  }
  static bool isComparison(HOp op) {
    return op == HOp::CmpLt || op == HOp::CmpLe || op == HOp::CmpGt || op == HOp::CmpGe || op == HOp::CmpEq ||
           op == HOp::CmpNe;
  }
  bool isTruth(HExprId e) const { return m_.type(e) == Type::Integer && !has(e, kNumber); }
  bool isSized(HExprId e) const { return m_.type(e) == Type::Long || has(e, kSized); }
  // The shape of `e` on its own.
  uint32_t shapeOf(HExprId e) const {
    if (m_.type(e) == Type::Integer && !has(e, kSized) && !isKnownBits(e)) return isTruth(e) ? 1 : kIntegerShape;
    return m_.shapeOf(e);
  }
  // Its shape as an operand of an arithmetic operation, a comparison or `?:`.
  uint32_t operandShape(HExprId e) const { return isTruth(e) || isKnownBits(e) ? kIntegerShape : shapeOf(e); }
  HExprId withShape(HExprId e, uint32_t shape) {
    m_.exprShape[e.v] = shape;
    facts_[e.v] |= kSized | kNumber;
    return e;
  }
  // The constant `v` (extended as its shape says) of up to 32 bits.
  HExprId sizedInt(uint32_t v, uint32_t shape, NodeId n) {
    return shape == kIntegerShape ? intImm(static_cast<int32_t>(v), n) : sizedLiteral(v, shape, n);
  }
  // The same as an operand that was written with a size: its own shape even if that is an `integer`'s (a concatenation takes it).
  HExprId sizedLiteral(uint32_t v, uint32_t shape, NodeId n) {
    const HExprId e =
        add(HOp::IntImm, Type::Integer, v, widthOf(shape) | (isSignedShape(shape) ? HModule::kSignedImm : 0), n);
    if (shape != kIntegerShape) facts_[e.v] |= kSized;
    return e;
  }
  HExprId paramRef(uint32_t index, NodeId n) {
    const HParam& p = m_.params[index];
    const HExprId e = add(HOp::ParamRef, p.type, index, 0, n);
    if (p.longShape == 0 || p.longShape == kIntegerShape) return e;
    facts_[e.v] |= kSized;
    return p.ranged && !p.local ? sizedResult(e, p.longShape, true) : e;  // (a card may give more bits)
  }
  HExprId longConst(int64_t v, uint32_t shape, NodeId n) {
    return add(HOp::Const, Type::Long, c_.pool.getLong(v).v, shape, n);
  }
  // A Long expression of constants only (no parameter: a card may change those) becomes its value;
  // so does its conversion.
  HExprId fold(HExprId e) {
    if (isError(e) || usesParam(e) || !isConstant(e)) return e;
    auto r = evalConst(m_, e, paramValues_, c_.pool);
    if (!r) return e;
    if (m_.type(e) == Type::Long) return add(HOp::Const, Type::Long, c_.pool.getLong(r->i).v, shapeOf(e), m_.nodeOf(e));
    if (m_.type(e) == Type::Integer && m_.op(e) == HOp::Cvt) return intImm(static_cast<int32_t>(r->i), m_.nodeOf(e));
    if (m_.type(e) == Type::Real && r->type == Type::Real) return realImm(r->r, m_.nodeOf(e));
    return e;
  }
  HExprId longOp(HOp op, HExprId x, HExprId y, NodeId n) { return fold(add(op, Type::Long, x.v, y.v, n)); }
  HExprId norm(HExprId e, uint32_t shape) { return fold(add(HOp::LongNorm, Type::Long, e.v, shape, m_.nodeOf(e))); }
  // `e` as a Long: the value as it is held, where an unsigned number of 32 bits may be negative ...
  HExprId heldBits(HExprId e) {
    return m_.type(e) == Type::Long ? e : fold(add(HOp::Cvt, Type::Long, e.v, 0, m_.nodeOf(e)));
  }
  // ... the number it stands for ...
  HExprId longValue(HExprId e) {
    if (m_.type(e) == Type::Long || isSignedShape(operandShape(e)) || notNegative(e)) return heldBits(e);
    return norm(heldBits(e), 32);
  }
  // ... and its bits read as an unsigned number.
  HExprId unsignedBits(HExprId e) {
    const uint32_t width = widthOf(shapeOf(e));
    const HExprId x = heldBits(e);
    return width >= 64 || notNegative(e) ? x : norm(x, width);
  }
  // Known not to be negative as an int32 (only what is cheap to see).
  bool notNegative(HExprId e) const {
    if (m_.type(e) != Type::Integer) return false;
    if (isTruth(e)) return true;
    if (auto it = m_.exprShape.find(e.v);
        it != m_.exprShape.end() && !isSignedShape(it->second) && widthOf(it->second) < 32)
      return true;
    if (m_.op(e) == HOp::IntImm) return static_cast<int32_t>(m_.a(e)) >= 0;
    if (m_.op(e) == HOp::Const) return c_.pool.value(InternId(m_.a(e))).i >= 0;
    return m_.op(e) == HOp::BitAnd && (notNegative(HExprId(m_.b(e))) || notNegative(HExprId(m_.a(e))));
  }
  // An unsized constant (and an operation on some): its value is the same in every context.
  bool isUnsized(HExprId e) const {
    switch (m_.op(e)) {
      case HOp::Const: return m_.type(e) == Type::Integer;
      case HOp::Neg:
      case HOp::BitNot: return isUnsized(HExprId(m_.a(e)));
      case HOp::Add:
      case HOp::Sub:
      case HOp::Mul: return isUnsized(HExprId(m_.b(e))) && isUnsized(HExprId(m_.a(e)));
      default: return false;
    }
  }
  IntegerOperation operationOf(HExprId e) const {
    if (auto it = operations_.find(e.v); it != operations_.end()) return it->second;
    if (m_.type(e) != Type::Integer || isTruth(e) || m_.exprShape.contains(e.v)) return {};
    const HExprId a(m_.a(e)), b(m_.b(e));
    switch (m_.op(e)) {
      case HOp::Neg: return {TK::Minus, a, HExprId()};
      case HOp::BitNot: return {TK::Tilde, a, HExprId()};
      case HOp::Add: return {TK::Plus, a, b};
      case HOp::Sub: return {TK::Minus, a, b};
      case HOp::Mul: return {TK::Star, a, b};
      case HOp::Div: return {TK::Slash, a, b};
      case HOp::Mod: return {TK::Percent, a, b};
      case HOp::BitAnd: return {TK::Amp, a, b};
      case HOp::BitOr: return {TK::Pipe, a, b};
      case HOp::BitXor: return {TK::Caret, a, b};
      case HOp::Select: return {TK::Question, HExprId(m_.extra[m_.b(e)]), HExprId(m_.extra[m_.b(e) + 1]), a};
      default: return {};
    }
  }
  // Whether the low bits of `e` are others in an unsigned context: a signed quotient, remainder or
  // `>>>` in it, or an operand narrower than the context (sign-extended there, zero-extended here).
  bool dependsOnSign(HExprId e, uint32_t width) const {
    const uint32_t shape = operandShape(e);
    if (!isSignedShape(shape)) return false;
    const IntegerOperation o = operationOf(e);
    if (o.op == TK::Eof) return widthOf(shape) < width;
    if (o.op == TK::Slash || o.op == TK::Percent || o.op == TK::AShr) return true;
    const bool own = o.op == TK::Shl || o.op == TK::Shr || o.op == TK::StarStar;  // b is an operand on its own
    return (o.b.valid() && !own && dependsOnSign(o.b, width)) || dependsOnSign(o.a, width);
  }
  // `e` as an operand of an expression of the shape `to` (at least as wide as `e`): an Integer for
  // up to 32 bits, else a Long.
  HExprId inContext(HExprId e, uint32_t to) {
    if (isError(e)) return e;
    const uint32_t from = operandShape(e), width = widthOf(from);
    if (from == to) return e;
    const bool widened = width < widthOf(to) && width != 32;
    if (widened || (width == widthOf(to) && dependsOnSign(e, width)))
      if (const IntegerOperation o = operationOf(e); o.op != TK::Eof) return operation(o, to, m_.nodeOf(e));
    const bool zeroExtended = isSignedShape(from) && !isSignedShape(to);
    if (widthOf(to) <= 32) {
      if (!zeroExtended || width == 32) return e;
      return sizedResult(add(HOp::BitAnd, Type::Integer, e.v,
                             intImm(static_cast<int32_t>(lowMask(width)), m_.nodeOf(e)).v, m_.nodeOf(e)),
                         to, false);
    }
    const HExprId x = longValue(e);
    return zeroExtended && width < 64 && !isUnsized(e) ? norm(x, width) : x;
  }
  // The result of an operation at its shape: the bits beyond the width cut off if it may have some.
  HExprId sizedResult(HExprId x, uint32_t shape, bool mayOverflow) {
    const NodeId n = m_.nodeOf(x);
    const uint32_t width = widthOf(shape);
    if (width > 32) return norm(x, shape);
    if (mayOverflow && width < 32) {
      x = add(HOp::BitAnd, Type::Integer, x.v, intImm(static_cast<int32_t>(lowMask(width)), n).v, n);
      if (isSignedShape(shape)) {  // (x ^ top) - top: the top bit extended
        const HExprId top = intImm(int32_t(1) << (width - 1), n);
        x = add(HOp::Sub, Type::Integer, add(HOp::BitXor, Type::Integer, x.v, top.v, n).v, top.v, n);
      }
    }
    if (shape == kIntegerShape) return x;
    if (!usesParam(x))
      if (auto v = quietConst(x)) return sizedInt(static_cast<uint32_t>(v->i), shape, n);
    return withShape(x, shape);
  }
  // The operation `o` at the shape of its context.
  HExprId operation(const IntegerOperation& o, uint32_t shape, NodeId n) {
    const bool isLong = widthOf(shape) > 32, isSigned = isSignedShape(shape);
    const Type type = isLong ? Type::Long : Type::Integer;
    const HExprId a = inContext(o.a, shape);
    if (o.op == TK::Shl || o.op == TK::Shr || o.op == TK::AShl || o.op == TK::AShr)
      return shifted(o.op, a, o.b, shape, n);
    if (o.op == TK::StarStar) return power(a, o.b, shape, n);
    if (!o.b.valid()) return sizedResult(add(o.op == TK::Minus ? HOp::Neg : HOp::BitNot, type, a.v, 0, n), shape, true);
    const HExprId b = inContext(o.b, shape);
    auto result = [&](HOp op, bool mayOverflow) {
      return sizedResult(add(op, type, a.v, b.v, n), shape, mayOverflow);
    };
    switch (o.op) {
      case TK::Question: return sizedResult(select(o.cond, a, b, type, n), shape, false);
      case TK::Plus: return result(HOp::Add, true);
      case TK::Minus: return result(HOp::Sub, true);
      case TK::Star: return result(HOp::Mul, true);
      case TK::Amp: return result(HOp::BitAnd, false);
      case TK::Pipe: return result(HOp::BitOr, false);
      case TK::Caret: return result(HOp::BitXor, false);
      case TK::TildeCaret:
      case TK::CaretTilde:
        return sizedResult(add(HOp::BitNot, type, add(HOp::BitXor, type, a.v, b.v, n).v, 0, n), shape, true);
      case TK::Slash:
      case TK::Percent: {
        const HOp op = o.op == TK::Slash ? HOp::Div : HOp::Mod;
        if (isLong && !isSigned && widthOf(shape) >= 64) return result(op == HOp::Div ? HOp::UDiv : HOp::UMod, false);
        if (isLong || isSigned || widthOf(shape) < 32 || (notNegative(a) && notNegative(b)))
          return result(op, isSigned);
        const HExprId q = longOp(op, unsignedBits(a), unsignedBits(b), n);  // unsigned numbers of 32 bits (1364 5.1.5)
        return sizedResult(add(HOp::Cvt, Type::Integer, q.v, 0, n), shape, false);
      }
      default: return errorExpr(n);
    }
  }
  // `a` shifted by `count`, an unsigned number on its own (1364 5.1.12); `>>` shifts zeros in.
  HExprId shifted(TK tok, HExprId a, HExprId count, uint32_t shape, NodeId n) {
    const bool left = tok == TK::Shl || tok == TK::AShl, arithmetic = tok == TK::AShr && isSignedShape(shape);
    const uint32_t width = widthOf(shape);
    const HExprId by = widthOf(shapeOf(count)) == 32
                           ? heldBits(count)
                           : unsignedBits(count);  // (of 32 bits, a negative one is as good as a huge one)
    HExprId x = heldBits(a);
    if (!left && !arithmetic && width < 64 && !notNegative(a)) x = norm(x, width);
    x = longOp(left ? HOp::Shl : arithmetic ? HOp::AShr : HOp::Shr, x, by, n);
    if (width > 32) return norm(x, shape);
    return sizedResult(fold(add(HOp::Cvt, Type::Integer, x.v, 0, n)), shape, true);
  }
  HExprId power(HExprId a, HExprId exponent, uint32_t shape, NodeId n) {
    if (widthOf(shape) > 32) return sizedResult(longOp(HOp::Pow, a, longValue(exponent), n), shape, true);
    if (m_.type(exponent) == Type::Integer && (isSignedShape(operandShape(exponent)) || notNegative(exponent)))
      return sizedResult(add(HOp::Pow, Type::Integer, a.v, exponent.v, n), shape, true);
    return sizedResult(add(HOp::Cvt, Type::Integer, longOp(HOp::Pow, longValue(a), longValue(exponent), n).v, 0, n),
                       shape, true);
  }
  // The operation `o` on its own: at the common shape of its operands (Table 5-22).
  HExprId integerExpr(const IntegerOperation& o, NodeId n) {
    if (isError(o.a) || (o.b.valid() && isError(o.b))) return errorExpr(n);
    const bool ofLeft = !o.b.valid() || o.op == TK::Shl || o.op == TK::Shr || o.op == TK::AShl || o.op == TK::AShr ||
                        o.op == TK::StarStar;
    const uint32_t shape = ofLeft ? operandShape(o.a) : commonShape(operandShape(o.a), operandShape(o.b));
    const HExprId e = operation(o, shape, n);
    operations_.emplace(e.v, o);
    return e;
  }
  // A comparison of two integers: at their common shape, unsigned unless both are signed (LRM 4.2.9).
  // The result of another comparison is one unsigned bit here (1364 5.5.1).
  HExprId compared(HOp op, HExprId l, HExprId r, NodeId n) {
    if (!isSized(l) && !isSized(r) && !isTruth(l) && !isTruth(r)) return add(op, Type::Integer, l.v, r.v, n);
    auto own = [&](HExprId e) {
      return isKnownBits(e) ? kIntegerShape : shapeOf(e);
    };
    const uint32_t shape = commonShape(own(l), own(r));
    HExprId x = inContext(l, shape), y = inContext(r, shape);
    const bool byOrder =
        !isSignedShape(shape) && op != HOp::CmpEq && op != HOp::CmpNe;  // unsigned: the sign bits flipped
    if (widthOf(shape) <= 32) {
      if (byOrder && widthOf(shape) == 32 && !(notNegative(x) && notNegative(y))) {
        const HExprId flip = intImm(INT32_MIN, n);
        x = add(HOp::BitXor, Type::Integer, x.v, flip.v, n);
        y = add(HOp::BitXor, Type::Integer, y.v, flip.v, n);
      }
      return add(op, Type::Integer, x.v, y.v, n);
    }
    if (byOrder && widthOf(shape) >= 64) {
      const HExprId flip = longConst(INT64_MIN, kLongShape, n);
      x = longOp(HOp::BitXor, x, flip, n);
      y = longOp(HOp::BitXor, y, flip, n);
    }
    return add(HOp::Cvt, Type::Integer, add(op, Type::Long, x.v, y.v, n).v, 0, n);
  }
  // `x != 0` of an integer, as an operand of a logical operation or a condition.
  HExprId truthOf(HExprId e) {
    if (m_.type(e) != Type::Long) return e;
    const NodeId n = m_.nodeOf(e);
    return add(HOp::Cvt, Type::Integer, add(HOp::CmpNe, Type::Long, e.v, longConst(0, kLongShape, n).v, n).v, 0, n);
  }
  // An integer expression as a real: the number it stands for, rounded once.
  HExprId integerToReal(HExprId e) {
    const NodeId n = m_.nodeOf(e);
    if (m_.type(e) == Type::Integer) {
      if (isSignedShape(operandShape(e)) || notNegative(e)) return add(HOp::IntToReal, Type::Real, e.v, 0, n);
      return fold(add(HOp::Cvt, Type::Real, longValue(e).v, 0, n));
    }
    const HExprId r = fold(add(HOp::Cvt, Type::Real, e.v, 0, n));
    const uint32_t shape = shapeOf(e);
    if (isSignedShape(shape) || widthOf(shape) < 64) return r;
    // Unsigned, its top bit set: twice its half, the bit shifted out kept in the lowest one.
    const HExprId one = longConst(1, kLongShape, n);
    const HExprId negative =
        fold(add(HOp::Cvt, Type::Integer, add(HOp::CmpLt, Type::Long, e.v, longConst(0, kLongShape, n).v, n).v, 0, n));
    const HExprId half = longOp(HOp::BitOr, longOp(HOp::Shr, e, one, n), longOp(HOp::BitAnd, e, one, n), n);
    return fold(select(negative,
                       add(HOp::Mul, Type::Real, fold(add(HOp::Cvt, Type::Real, half.v, 0, n)).v, realImm(2.0, n).v, n),
                       r, Type::Real, n));
  }
  // The integer `e` assigned to an `integer`: a context of 32 bits (1364 5.4.1), the low 32 bits kept.
  HExprId assignedInteger(HExprId e) {
    if (m_.type(e) == Type::Long) return fold(add(HOp::Cvt, Type::Integer, e.v, 0, m_.nodeOf(e)));
    return isSized(e) ? inContext(e, 32 | (operandShape(e) & kSignedShape)) : e;
  }
  // `width` bits of `value` from bit `low` on, unsigned; bits it does not have are 0.
  HExprId selectBits(NodeId n, HExprId value, HExprId low, uint32_t width) {
    if (isError(value) || isError(low)) return errorExpr(n);
    const HExprId x = toInt(shifted(TK::Shr, value, low, operandShape(value) & ~kSignedShape, n));
    return width >= 32
               ? x
               : sizedResult(add(HOp::BitAnd, Type::Integer, x.v, intImm(static_cast<int32_t>(lowMask(width)), n).v, n),
                             width, false);
  }

  // True if the expression depends only on literals, parameters and pure math.
  // LRM 4.5.15: a condition "of terms which can not change their value during the course
  // of a simulation": constants, and variables every assignment of which is one (`td =
  // ptf * tf;`). The variables are collected; whether they stay so is checked at the end
  // of the module (`provisional_`).
  ScratchVec<uint8_t> varState_;  // per variable: 0 not assigned yet, 1 only constant values, 2 some other value
  bool paramValued(HExprId e, ScratchVec<uint32_t>& vars) const {
    if (!has(e, kVarying)) return true;
    if (has(e, kReadsMore)) return false;
    switch (m_.op(e)) {  // constants, parameters and at least one variable
      case HOp::VarRef:
        if (m_.a(e) < varState_.size() && varState_[m_.a(e)] == 1) {
          vars.push_back(m_.a(e));
          return true;
        }
        return false;
      case HOp::Select:
        return paramValued(HExprId(m_.a(e)), vars) && paramValued(HExprId(m_.extra[m_.b(e)]), vars) &&
               paramValued(HExprId(m_.extra[m_.b(e) + 1]), vars);
      default:
        return paramValued(HExprId(m_.a(e)), vars) &&
               (info(m_.op(e)).shape != HShape::Binary || paramValued(HExprId(m_.b(e)), vars));
    }
  }
  void noteAssign(uint32_t var, HExprId value) {
    if (varState_.size() <= var) varState_.resize(m_.vars.size() > var ? m_.vars.size() : var + 1, 0);
    ScratchVec<uint32_t> vars;
    bool constant = !isError(value) && paramValued(value, vars);
    varState_[var] = constant && varState_[var] != 2 ? 1 : 2;
  }
  struct Provisional {
    ScratchVec<uint32_t> vars;
    uint32_t condTok = 0;
    uint32_t enclosing = kNone32;  // the one around it
  };
  ScratchVec<Provisional> provisional_;
  struct ProvisionalOp {  // an analog operator under one of them
    uint32_t tok;
    Builtin op;
    uint32_t under;
  };
  ScratchVec<ProvisionalOp> provisionalOps_;
  // `arms`: the context of what runs only if `cond` says so (`if`, `case`, `?:`). An analog operator
  // may be there if the condition cannot change during a simulation (LRM 4.5.15).
  void conditionedBy(HExprId cond, uint32_t condTok, Ctx& arms) {
    if (!isError(cond) && isConstant(cond)) return;
    ScratchVec<uint32_t> vars;
    if (arms.mode == Ctx::Analog && !isError(cond) && paramValued(cond, vars)) {
      provisional_.push_back(Provisional{std::move(vars), condTok, arms.provisional});
      arms.provisional = static_cast<uint32_t>(provisional_.size() - 1);
      return;
    }
    ++arms.condDepth;
    arms.condTok = condTok;
  }
  // At the end of the module: the variables of those conditions that are assigned anything else.
  void checkProvisional() {
    if (provisionalOps_.empty()) return;
    for (uint32_t st = 0; st < m_.stmts.size();
         ++st) {  // every assignment, however it was made (function outputs, tasks)
      const HStmtKind k = m_.stmts.at<HModule::SKind>(st);
      const uint32_t var = m_.stmts.at<HModule::SA>(st);
      if (var >= varState_.size() || varState_[var] != 1) continue;
      ScratchVec<uint32_t> vars;
      if (k == HStmtKind::AssignIndex ||
          (k == HStmtKind::Assign && !paramValued(HExprId(m_.stmts.at<HModule::SB>(st)), vars)))
        varState_[var] = 2;
    }
    auto changes = [&](uint32_t v) {
      return v < varState_.size() && varState_[v] == 2;
    };
    for (const ProvisionalOp& o : provisionalOps_)
      for (uint32_t p = o.under; p != kNone32; p = provisional_[p].enclosing) {
        if (std::ranges::none_of(provisional_[p].vars, changes)) continue;
        c_.diags.report(DiagId::SemaAnalogOpInConditional, DiagSpan::token(o.tok))
            .arg(info(o.op).spelling)
            .label("this operator keeps state between time steps")
            .secondary(DiagSpan::token(provisional_[p].condTok), "so it must not depend on this condition")
            .note("a variable of the condition is assigned a value that can change during the simulation");
        break;
      }
  }
  bool isConstant(HExprId e) const { return !has(e, kVarying); }

  // ---- expressions ------------------------------------------------------------------------
  // EXTEND(syntax): typing rules for a new expression node go here.
  HExprId expr(NodeId n, Ctx& c) {
    n = unwrap(n);
    switch (ast_.kind(n)) {
      // Literal values were interned by resolveTokens; here they are a table read.
      case NodeKind::
          IntLit: {  // beyond an `integer`: a 64-bit signed one (1364 3.5.1: an unsized number has at least 32)
        const uint32_t id = c_.values.value[ast_.mainToken(n)];
        const int64_t v = c_.pool.value(InternId(id)).i;
        return v > INT32_MAX ? longConst(v, kLongShape, n) : add(HOp::Const, Type::Integer, id, 0, n);
      }
      case NodeKind::RealLit: return add(HOp::Const, Type::Real, c_.values.value[ast_.mainToken(n)], 0, n);
      case NodeKind::InfLit: return add(HOp::Const, Type::Real, c_.values.inf.v, 0, n);
      case NodeKind::StringLit: return add(HOp::Const, Type::String, c_.values.value[ast_.mainToken(n)], 0, n);
      case NodeKind::Ident: return identExpr(n, c);
      case NodeKind::Unary: {
        HOp op = kUnaryHops[static_cast<size_t>(c_.ts.kind(ast_.mainToken(n)))];
        if (op == HOp::Error) {  // a reduction operator: operators.def has no HIR operation for it
          if (c.mode == Ctx::Constant)
            return reductionExpr(n, c);  // a parameter's value (LRM 4.2.10: not inside an analog block)
          if (c.mode == Ctx::Analog) {
            expr(ast_.lhsNode(n), c);
            c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(ast_.mainToken(n)))
                .arg("a reduction operator (`" + std::string(text(ast_.mainToken(n))) + "`)")
                .arg("an analog block")
                .label("LRM 4.2.10: reduction operators are not part of analog expressions");
            return errorExpr(n);
          }
          unimplemented(n);
          return errorExpr(n);
        }
        HExprId x = expr(ast_.lhsNode(n), c);
        if (isError(x) || !numeric(x)) return errorExpr(n);
        if (op == HOp::LogNot) return add(HOp::LogNot, Type::Integer, truthOf(x).v, 0, n);
        if (op == HOp::BitNot && !integral(x)) return requireInt(x);
        if (!integral(x) || !isSized(x)) return add(op, m_.type(x), x.v, 0, n);
        if (op == HOp::Neg && m_.op(x) == HOp::Const &&
            c_.pool.value(InternId(m_.a(x))).i == -static_cast<int64_t>(INT32_MIN))
          return intImm(INT32_MIN, n);  // `-2147483648` is an `integer`
        return integerExpr({op == HOp::Neg ? TK::Minus : TK::Tilde, x, HExprId()}, n);
      }
      case NodeKind::Binary: return binaryExpr(n, c);
      case NodeKind::Ternary: {
        HExprId cond = expr(ast_.lhsNode(n), c);
        // An arm is only evaluated when the condition selects it (LRM 4.5.15).
        Ctx arms = c;
        conditionedBy(cond, ast_.mainToken(n), arms);
        Ctx thenC = arms, elseC = arms;
        if (auto v = quietConst(cond); v && v->isNumeric()) (v->asReal() != 0.0 ? elseC : thenC).dead = true;
        HExprId a = expr(ast_.pairFirst(ast_.rhs(n)), thenC), b = expr(ast_.pairSecond(ast_.rhs(n)), elseC);
        if (isError(cond) || isError(a) || isError(b) || !numeric(cond)) return errorExpr(n);
        cond = truthOf(cond);
        Type t = m_.type(a);
        if (integral(a) && integral(b) && (isSized(a) || isSized(b))) return integerExpr({TK::Question, a, b, cond}, n);
        if (m_.type(a) != m_.type(b)) {  // a real and an integer: real (two strings stay strings)
          a = toReal(a);
          b = toReal(b);
          t = Type::Real;
          if (isError(a) || isError(b)) return errorExpr(n);
        }
        return select(cond, a, b, t, n);
      }
      case NodeKind::Call: return callExpr(n, c);
      case NodeKind::MinTypMax:         // min : typ : max: the typical value (IEEE 1364 5.3; LRM 4.1)
        if (c.mode != Ctx::Constant) {  // A.8.4: a constant primary only; an analog primary is ( analog_expression )
          c_.diags.report(DiagId::SemaWrongContext, span(n))
              .arg("a min:typ:max expression")
              .arg("an analog expression")
              .label("constant expressions only (LRM A.8.4)");
          return errorExpr(n);
        }
        return expr(ast_.pairFirst(ast_.rhs(n)), c);
      case NodeKind::BasedLit:
      case NodeKind::SizedLit: {
        // 'hFF, 8'b1010_1010, 'sd5: an integer of up to 32 bits without x or z digits.
        // The value is kept with its width and signedness (they size a display field).
        std::string_view lit = text(ast_.mainToken(n));
        size_t at = lit.find('\'') + 1;
        bool isSigned = at < lit.size() && (lit[at] == 's' || lit[at] == 'S');
        if (isSigned) ++at;
        int base = 0;
        if (at < lit.size()) {
          char bc = static_cast<char>(lit[at] | 0x20);
          base = bc == 'h' ? 16 : bc == 'd' ? 10 : bc == 'o' ? 8 : bc == 'b' ? 2 : 0;
          ++at;
        }
        // The digits as a 128-bit number; beyond that only the low bits are kept (1364 3.5.1).
        __extension__ typedef unsigned __int128 U128;
        U128 value = 0;
        bool wide = false;  // digits beyond 128 bits
        bool ok = base != 0 && at < lit.size();
        for (; ok && at < lit.size(); ++at) {
          char ch = lit[at];
          if (ch == '_' || ch == ' ' || ch == '\t') continue;
          int d = ch >= '0' && ch <= '9'                     ? ch - '0'
                  : (ch | 0x20) >= 'a' && (ch | 0x20) <= 'f' ? (ch | 0x20) - 'a' + 10
                                                             : 99;
          if (d >= base)
            ok = false;  // x, z, ?: four-state values are the digital track's
          else {
            if (value > (~static_cast<U128>(0) - static_cast<unsigned>(d)) / static_cast<unsigned>(base)) wide = true;
            value = value * static_cast<unsigned>(base) + static_cast<unsigned>(d);
          }
        }
        uint32_t bits = 32;
        if (ok && ast_.kind(n) == NodeKind::SizedLit) {
          std::string_view size = text(ast_.lhs(n));
          bits = 0;
          for (char ch : size)
            if (ch >= '0' && ch <= '9' && bits < 100000) bits = bits * 10 + static_cast<uint32_t>(ch - '0');
        }
        if (bits < 128) value &= (static_cast<U128>(1) << bits) - 1;
        if (ok && bits > 32 && bits <= 0xffff && c.mode != Ctx::Digital) {
          // Wider than 32 bits: a Long of this width. A value wider than 64 bits is held as 64
          // bits, sign- or zero-extended, if it is that; else in pieces, where the operator
          // takes them (wide_). EXTEND: integers of more than 64 bits.
          int64_t low = static_cast<int64_t>(static_cast<uint64_t>(value));
          if (bits < 64 && isSigned && (static_cast<uint64_t>(low) >> (bits - 1)) & 1)
            low |= static_cast<int64_t>(~((uint64_t(1) << bits) - 1));
          bool fits = bits <= 64;
          if (!fits && !wide && bits <= 128) {
            U128 extended = static_cast<U128>(low);
            if (bits < 128) extended &= (static_cast<U128>(1) << bits) - 1;
            fits = isSigned ? extended == value : value >> 64 == 0;
          }
          if (fits) return longConst(low, bits | (isSigned ? kSignedShape : 0), n);
          if (c.wide && !wide && !isSigned) {
            ScratchVec<HExprId> pieces;
            for (uint32_t at = 0; at < std::min<uint32_t>(bits, 128); at += 32)
              pieces.push_back(longConst(static_cast<int64_t>(static_cast<uint32_t>(value >> at)), kLongShape, n));
            return wideValue(std::move(pieces), n);
          }
          ok = false;
        }
        if (!ok || bits == 0 || bits > 32 || c.mode == Ctx::Digital) {
          unimplemented(n);
          return errorExpr(n);
        }
        if (isSigned && (value >> (bits - 1)) & 1) value |= ~static_cast<U128>(lowMask(bits));  // sign-extended
        return sizedLiteral(static_cast<uint32_t>(value), bits | (isSigned ? kSignedShape : 0), n);
      }
      case NodeKind::Index: {  // an element of an array variable or an array parameter
        ScratchVec<NodeId> idx;
        NodeId base = indexChain(n, idx);
        const Entity* e = ast_.kind(base) == NodeKind::Ident ? scope_.find(sym(ast_.mainToken(base))) : nullptr;
        if (e && e->kind == Entity::Param && m_.params[e->index].isArray()) return paramElement(n, e->index, idx, c);
        if (e && e->kind == Entity::Var && !m_.vars[e->index].isArray && m_.vars[e->index].type != Type::Integer) {
          arrayError(n, "`" + str(m_.vars[e->index].name) + "` is not an array",
                     m_.vars[e->index].type == Type::String ? "a string variable has no elements"
                                                            : "a real variable has no elements or bits");
          return errorExpr(n);
        }
        if (e && e->kind == Entity::Param && m_.params[e->index].type == Type::Real) {
          arrayError(n, "`" + str(m_.params[e->index].name) + "` is not an array",
                     "a real parameter has no elements or bits");
          return errorExpr(n);
        }
        if (e && e->kind == Entity::Param && m_.params[e->index].type == Type::Error)
          return errorExpr(n);  // reported at its declaration
        if (e && idx.size() == 1 && integralObject(*e)) return selectBits(n, expr(base, c), toInt(expr(idx[0], c)), 1);
        if (!e || e->kind != Entity::Var || !m_.vars[e->index].isArray) {  // elements of a bus
          if (ast_.kind(base) == NodeKind::Ident && !e)
            unknownName("name", ast_.mainToken(base));
          else
            unimplemented(n);
          return errorExpr(n);
        }
        if (c.mode == Ctx::Constant) {
          c_.diags.report(DiagId::ConstNotConstant, span(n))
              .arg("an element of variable `" + str(m_.vars[e->index].name) + "`")
              .label("its value is only known during simulation");
          return errorExpr(n);
        }
        if (c.function != kNone32 && m_.vars[e->index].function != c.function) {  // LRM 4.7.1
          c_.diags.report(DiagId::SemaFunctionScope, DiagSpan::token(ast_.mainToken(base)))
              .arg("variable")
              .arg(text(ast_.mainToken(base)))
              .label("declared in the module, outside the function");
          return errorExpr(n);
        }
        HExprId index = varElement(n, e->index, idx, c);
        if (isError(index)) return errorExpr(n);
        m_.vars[e->index].read = true;
        return add(HOp::VarIndex, m_.vars[e->index].type, e->index, index.v, n);
      }
      case NodeKind::RangeSelect: {  // the bits `i[7:4]`, `i[k +: 4]` of an integer (IEEE 1364-2005 5.2.1)
        NodeId base = unwrap(ast_.lhsNode(n));
        const Entity* e = ast_.kind(base) == NodeKind::Ident ? scope_.find(sym(ast_.mainToken(base))) : nullptr;
        if (!e || !integralObject(*e)) break;
        const uint32_t bounds = ast_.rhs(n);
        const TK how = c_.ts.kind(ast_.mainToken(n));
        Ctx cc;
        cc.mode = Ctx::Constant;
        HExprId a = toInt(expr(ast_.pairFirst(bounds), how == TK::Colon ? cc : c)),
                b = toInt(expr(ast_.pairSecond(bounds), cc));
        ConstValue av, bv;
        if (isError(a) || isError(b) || !constValue(b, bv) || (how == TK::Colon && !constValue(a, av)))
          return errorExpr(n);
        const int64_t width = how == TK::Colon ? av.i - bv.i + 1 : bv.i;
        if (width <= 0 || width > 32) {
          arrayError(n, "a part-select of an integer names 1 to 32 bits, the most significant first",
                     ("this names " + std::to_string(width)).c_str());
          return errorExpr(n);
        }
        HExprId low = how == TK::Colon ? b : a;
        if (how == TK::MinusColon)
          low = add(HOp::Sub, Type::Integer, a.v, intImm(static_cast<int32_t>(width - 1), n).v, n);
        return selectBits(n, expr(base, c), low, static_cast<uint32_t>(width));
      }
      case NodeKind::AssignPattern:
      case NodeKind::PatternRepeat:
        arrayError(n, "an assignment pattern is only allowed where an array is expected", "not an array context");
        return errorExpr(n);
      case NodeKind::Concat:
      case NodeKind::Replicate:
        if (c.mode == Ctx::Digital) break;  // EXTEND: digital vectors are the digital lowering's
        return concatExpr(n, c);
      case NodeKind::Member: {
        if (HExprId e; natureAttribute(n, e)) return e;
        NodeId owner = ast_.lhsNode(n);  // block.name: a variable or parameter of a named block (LRM 6.7)
        if (ast_.kind(owner) == NodeKind::Ident)
          if (auto it = blockMembers_.find({sym(ast_.mainToken(owner)).v, sym(ast_.mainToken(n)).v});
              it != blockMembers_.end()) {
            Entity ent = it->second;
            return identExpr(n, c, &ent);
          }
        break;
      }
      case NodeKind::EmptyArg:  // `'{1.0, , 3.0}`: only a nodeset of a bus may leave an element blank
        arrayError(n, "an element of an assignment pattern is blank", "a value is missing here");
        return errorExpr(n);
      default: break;
    }
    unimplemented(n);
    return errorExpr(n);
  }

  // A reduction operator in a constant expression (LRM 4.2.10, 1364 5.1.11): &, ~&, |, ~|,
  // ^, ~^, ^~ of the bits of an integer of its own width; the result is one bit.
  HExprId reductionExpr(NodeId n, Ctx& c) {
    TK tok = c_.ts.kind(ast_.mainToken(n));
    HExprId x = literalAsInt(expr(ast_.lhsNode(n), c));
    if (isError(x) || !numeric(x)) return errorExpr(n);
    if (m_.type(x) == Type::Real) {
      c_.diags.report(DiagId::SemaTypeMismatch, span(ast_.lhsNode(n)))
          .arg("an integer")
          .arg("a real")
          .label("a reduction operator takes the bits of an integer");
      return errorExpr(n);
    }
    const uint32_t w = widthOf(shapeOf(x));
    const HExprId bits = unsignedBits(x);
    HExprId zero = longConst(0, 64, n);
    auto cmp = [&](HOp op, HExprId a, HExprId b) {
      return add(HOp::Cvt, Type::Integer, add(op, Type::Long, a.v, b.v, n).v, 0, n);
    };
    HExprId r;
    if (tok == TK::Pipe || tok == TK::TildePipe) {
      r = cmp(HOp::CmpNe, bits, zero);
    } else if (tok == TK::Amp || tok == TK::TildeAmp) {
      int64_t all = w >= 64 ? -1 : static_cast<int64_t>((uint64_t(1) << w) - 1);
      r = cmp(HOp::CmpEq, bits, longConst(all, 64, n));
    } else {  // parity: fold the halves together
      HExprId v = bits;
      for (int k : {32, 16, 8, 4, 2, 1})
        v = add(HOp::BitXor, Type::Long, v.v, add(HOp::Shr, Type::Long, v.v, longConst(k, 64, n).v, n).v, n);
      r = cmp(HOp::CmpNe, add(HOp::BitAnd, Type::Long, v.v, longConst(1, 64, n).v, n), zero);
    }
    if (tok == TK::TildeAmp || tok == TK::TildePipe || tok == TK::TildeCaret || tok == TK::CaretTilde)
      r = add(HOp::LogNot, Type::Integer, r.v, 0, n);
    return fold(r);
  }

  // ---- nature attributes of a net (LRM 3.6.1.3): net.potential.abstol, net.flow.units -----
  // False if `n` is no such reference (another member access). The value is the attribute
  // of the nature the net's discipline binds, as the discipline overrides it (3.6.2.5,
  // 3.6.2.7), else as the nature (or the nature it derives from) declares it.
  bool natureAttribute(NodeId n, HExprId& out) {
    NodeId mid = ast_.lhsNode(n);
    if (ast_.kind(mid) != NodeKind::Member) return false;
    TK which = c_.ts.kind(ast_.mainToken(mid));
    if (which != TK::KwPotential && which != TK::KwFlow) return false;
    NodeId base = ast_.lhsNode(mid);
    uint32_t attrTok = ast_.mainToken(n);
    std::string attr(text(attrTok));
    out = errorExpr(n);
    const Entity* e = ast_.kind(base) == NodeKind::Ident ? scope_.find(sym(ast_.mainToken(base))) : nullptr;
    InternId segment;  // the flattener's mark of a segment's own discipline (hier::kSegmentDisciplinePrefix)
    if (!e && ast_.kind(base) == NodeKind::Ident)
      if (std::string t = str(sym(ast_.mainToken(base))); !t.empty() && t[0] == hier::kSegmentDisciplinePrefix)
        if (const HGlobals::Decl* d = g_.findDiscipline(c_.strings.intern(t.substr(1)))) segment = d->id;
    if (!segment.valid() && e && e->kind == Entity::Branch && !(e->index & kBranchArrayBit)) {
      // A named branch's attribute (LRM 3.6.1.3 via 5.4.2): the nature its discipline binds.
      const HBranch& br = m_.branches[e->index];
      for (NetId nt : {br.pos, br.neg})
        if (!segment.valid() && nt.v != kNone32 && nt.v < m_.nets.size()) {
          defaultDiscipline(m_.nets[nt.v]);
          segment = m_.nets[nt.v].discipline;
        }
      if (!segment.valid()) {
        c_.diags.report(DiagId::SemaNetNoDiscipline, span(base)).arg(str(br.name));
        return true;
      }
    }
    if (segment.valid()) {
    } else if (!e || e->kind != Entity::Net) {
      if (ast_.kind(base) == NodeKind::Ident && !e)
        unknownName("net", ast_.mainToken(base));
      else
        c_.diags.report(DiagId::SemaBadNatureAttribute, span(n))
            .arg(attr)
            .arg("the nature attribute of a net: `net.potential." + attr + "`");
      return true;
    }
    InternId discipline = segment;
    if (!segment.valid()) {
      HNet& net = m_.nets[e->index];
      defaultDiscipline(net);
      if (!net.discipline.valid()) {
        c_.diags.report(DiagId::SemaNetNoDiscipline, span(base)).arg(str(net.name));
        return true;
      }
      discipline = net.discipline;
    }
    InternPool::DisciplineKey dk = c_.pool.discipline(discipline);
    InternId nat = which == TK::KwPotential ? dk.potential : dk.flow;
    if (!nat.valid()) {
      c_.diags.report(DiagId::SemaBadNatureAttribute, span(mid))
          .arg(std::string(text(ast_.mainToken(mid))))
          .arg("a nature the discipline `" + str(dk.name) + "` binds");
      return true;
    }
    InternPool::NatureKey nk = c_.pool.nature(nat);
    if (attr == "access" || attr == "ddt_nature" || attr == "idt_nature") {  // names, not values
      c_.diags.report(DiagId::SemaBadNatureAttribute, DiagSpan::token(attrTok))
          .arg(attr)
          .arg("a value: `" + attr + "` names a function or a nature");
      return true;
    }
    if (attr == "abstol" && nk.abstol.valid()) {
      out = add(HOp::Const, Type::Real, nk.abstol.v, 0, n);
      return true;
    }
    if (attr == "units") {
      out = add(HOp::Const, Type::String, c_.pool.getString(nk.units).v, 0, n);
      return true;
    }
    // A user-defined attribute: the discipline's override, else the nature's chain.
    Ctx cc;
    cc.mode = Ctx::Constant;
    if (const HGlobals::Decl* d = g_.findDiscipline(dk.name))
      for (uint32_t ch : ast_.list(d->node)) {
        NodeId a(ch);
        uint32_t t = ast_.mainToken(a);
        if (ast_.kind(a) == NodeKind::NatureAttr && text(t) == attr && t >= 2 && c_.ts.kind(t - 2) == which) {
          out = expr(ast_.lhsNode(a), cc);
          return true;
        }
      }
    Symbol name = nk.name;
    for (int depth = 0; depth < 64; ++depth) {
      const HGlobals::Decl* nd = g_.findNature(name);
      if (!nd) break;
      Symbol parent;
      for (uint32_t ch : ast_.list(nd->node)) {
        NodeId a(ch);
        if (ast_.kind(a) != NodeKind::NatureAttr) continue;
        uint32_t t = ast_.mainToken(a);
        if (c_.ts.kind(t) == TK::Colon) {  // derived: `nature N : parent;` (a nature, or discipline.potential / .flow)
          NodeId p = ast_.lhsNode(a);
          if (ast_.kind(p) == NodeKind::Ident)
            parent = sym(ast_.mainToken(p));
          else if (ast_.kind(p) == NodeKind::Member)
            if (const HGlobals::Decl* pd = g_.findDiscipline(sym(ast_.mainToken(ast_.lhsNode(p))))) {
              InternPool::DisciplineKey pk = c_.pool.discipline(pd->id);
              InternId pn = c_.ts.kind(ast_.mainToken(p)) == TK::KwFlow ? pk.flow : pk.potential;
              if (pn.valid()) parent = c_.pool.nature(pn).name;
            }
          continue;
        }
        if (text(t) == attr) {
          out = expr(ast_.lhsNode(a), cc);
          return true;
        }
      }
      if (!parent.valid()) break;
      name = parent;
    }
    c_.diags.report(DiagId::SemaBadNatureAttribute, DiagSpan::token(attrTok))
        .arg(attr)
        .arg("an attribute of nature `" + str(nk.name) + "`");
    return true;
  }

  // ---- concatenation and replication (LRM 4.2.12, 4.2.13; 1364 5.1.14) ---------------------
  // `{a, b}` and `{n{a, b}}` of strings are a string; of sized integers (and string literals,
  // 8 bits per character) an integer whose bits are the operands' side by side, the first
  // operand the most significant. A replication count is a constant (a real one rounds) not
  // below 0; only a string replication may take a count known at run time.
  // An evaluation of `e` has an effect: a call of an analog function (its output arguments) or of a function that keeps a state.
  bool actsWhenEvaluated(HExprId e) const {
    if (!e.valid()) return false;
    const HOp op = m_.op(e);
    if (op == HOp::UserCall) return true;
    if (op == HOp::Call) {
      if (info(static_cast<Builtin>(m_.a(e))).cls == BuiltinClass::Impure) return true;
      for (uint32_t k = 0; k < m_.extra[m_.b(e)]; ++k)
        if (actsWhenEvaluated(HExprId(m_.extra[m_.b(e) + 1 + k]))) return true;
      return false;
    }
    if (op == HOp::Select)
      return actsWhenEvaluated(HExprId(m_.a(e))) || actsWhenEvaluated(HExprId(m_.extra[m_.b(e)])) ||
             actsWhenEvaluated(HExprId(m_.extra[m_.b(e) + 1]));
    if (op == HOp::LongNorm) return actsWhenEvaluated(HExprId(m_.a(e)));
    if (op == HOp::VarIndex) return actsWhenEvaluated(HExprId(m_.b(e)));
    if (info(op).shape == HShape::Unary) return actsWhenEvaluated(HExprId(m_.a(e)));
    return info(op).shape == HShape::Binary &&
           (actsWhenEvaluated(HExprId(m_.a(e))) || actsWhenEvaluated(HExprId(m_.b(e))));
  }
  struct CatItem {
    HExprId e;
    NodeId node;
    bool noBits = false;  // an operand of a zero replication: evaluated, no bits (1364 5.1.14)
    HExprId xz = {};  // an operand of a four-state comparison: its x and z bits, `e` its bits that are 1 or x (planes)
    uint32_t width = 0;  // ... and how wide it is; 0: as `e` says
  };
  void concatError(NodeId n, const std::string& what, const char* label) {
    c_.diags.report(DiagId::SemaConcat, span(n)).arg(what).label(label);
  }
  bool catItems(NodeId n, Ctx& c, ScratchVec<CatItem>& out) {
    n = unwrap(n);
    if (ast_.kind(n) == NodeKind::Concat) {
      bool ok = true;
      for (uint32_t ch : ast_.list(n)) {
        NodeId cn = unwrap(NodeId(ch));
        if (ast_.kind(cn) == NodeKind::Concat || ast_.kind(cn) == NodeKind::Replicate) {
          ok = catItems(cn, c, out) && ok;
          continue;
        }
        if (c.fourState && fourStateOperand(cn)) {
          Planes p = planes(cn, c);
          if (!p.ok)
            ok = false;
          else
            out.push_back(CatItem{p.a, cn, false, p.b, p.width});
          continue;
        }
        Ctx plain = c;
        plain.fourState = plain.lowBits = plain.wide = false;
        HExprId e = expr(cn, plain);
        if (isError(e))
          ok = false;
        else
          out.push_back(CatItem{e, cn});
      }
      return ok;
    }
    // Replicate: lhs = count, rhs = Concat
    Ctx plain = c;
    plain.fourState = plain.lowBits = plain.wide = false;
    HExprId count = expr(ast_.lhsNode(n), plain);
    ScratchVec<CatItem> inner;
    bool ok = catItems(ast_.rhsNode(n), c, inner);
    if (isError(count) || !ok) return false;
    if (!numeric(count)) return false;
    if (auto v = quietConst(count); v && v->isNumeric() && !usesParam(count)) {
      const int64_t k = v->type == Type::Real ? realToInt64(v->r) : v->i;  // LRM 4.2.1.1
      if (k < 0) {
        concatError(ast_.lhsNode(n), "a replication count is not negative (it is " + std::to_string(k) + ")",
                    "the count");
        return false;
      }
      if (k > 1'000'000 || static_cast<size_t>(k) * inner.size() > 1'000'000) {
        concatError(ast_.lhsNode(n), "a replication of more than 1000000 operands", "the count");
        return false;
      }
      if (k > 1 && !c.fourState && std::ranges::any_of(inner, [&](const CatItem& it) {
            return it.e.valid() && !it.noBits && m_.type(it.e) != Type::String && actsWhenEvaluated(it.e);
          })) {
        // The operands are evaluated once (IEEE 1364-2005 5.1.14): side by side, times the number with a 1 where each copy starts.
        uint32_t w = 0;
        const HExprId once = joinItems(inner, n, true, nullptr, &w);
        if (isError(once)) return false;
        const uint64_t total = static_cast<uint64_t>(w) * static_cast<uint64_t>(k);
        if (total > 64 && !c.lowBits) return tooManyBits(n, total), false;
        uint64_t copies = 0;
        for (uint64_t at = 0, j = 0; j < static_cast<uint64_t>(k) && at < 64; ++j, at += w) copies |= uint64_t(1) << at;
        const uint32_t shape = total > 32 ? 64 : 32;
        const HExprId value =
            shape == 64 ? longOp(HOp::Mul, unsignedBits(once), longConst(static_cast<int64_t>(copies), 64, n), n)
                        : add(HOp::Mul, Type::Integer, once.v, intImm(static_cast<int32_t>(copies), n).v, n);
        out.push_back(CatItem{value, n, false, {}, static_cast<uint32_t>(std::min<uint64_t>(total, 0xffff))});
        return true;
      }
      for (int64_t j = 0; j < k; ++j) out.insert(out.end(), inner.begin(), inner.end());
      if (k == 0) {  // a zero replication: no bits, but it was written, and its operands are evaluated once
        // Of a string that is no literal: the empty string (LRM 3.3, Table 3-3).
        for (const CatItem& it : inner)
          if (it.e.valid() && m_.type(it.e) == Type::String && !isStringLiteral(it.e)) {
            HExprId s = stringCat(inner, n);
            if (isError(s)) return false;
            HExprId none = add(HOp::Const, Type::Integer, c_.pool.getInt(0).v, 0, n);
            uint32_t x = static_cast<uint32_t>(m_.extra.size());
            m_.extra.push_back(2);
            m_.extra.push_back(s.v);
            m_.extra.push_back(none.v);
            out.push_back(CatItem{add(HOp::Call, Type::String, static_cast<uint32_t>(Builtin::StrRepeat), x, n), n});
            return true;
          }
        out.push_back(CatItem{HExprId(), n});
        for (const CatItem& it : inner)
          if (it.e.valid() && m_.type(it.e) != Type::String && !isConstant(it.e))
            out.push_back(CatItem{it.e, it.node, true});
      }
      return true;
    }
    // A count known only at run time (or set by a parameter): strings only.
    if (m_.type(count) != Type::Integer) {
      concatError(ast_.lhsNode(n), "a replication count known only during simulation is an integer",
                  "a real count here");
      return false;
    }
    for (const CatItem& it : inner)
      if (it.e.valid() && m_.type(it.e) != Type::String) {
        concatError(n, "the count of an integer replication is a constant", "known only during simulation");
        return false;
      }
    HExprId s = stringCat(inner, n);
    if (isError(s)) return false;
    uint32_t x = static_cast<uint32_t>(m_.extra.size());
    m_.extra.push_back(2);
    m_.extra.push_back(s.v);
    m_.extra.push_back(count.v);
    out.push_back(CatItem{add(HOp::Call, Type::String, static_cast<uint32_t>(Builtin::StrRepeat), x, n), n});
    return true;
  }
  // The string of string items: folded when every item is a literal, else `$sformat("%s%s..", ...)`.
  HExprId stringCat(const ScratchVec<CatItem>& items, NodeId n) {
    ScratchVec<HExprId> parts;
    bool constant = true;
    for (const CatItem& it : items) {
      if (!it.e.valid() || it.noBits) continue;
      if (m_.type(it.e) != Type::String) {
        concatError(it.node, "a string concatenation has only string operands", "not a string");
        return errorExpr(n);
      }
      parts.push_back(it.e);
      if (!isStringLiteral(it.e)) constant = false;
    }
    if (constant) {
      std::string text;
      for (HExprId p : parts) text += c_.strings.str(c_.pool.value(InternId(m_.a(p))).s);
      return add(HOp::Const, Type::String, c_.pool.getString(c_.strings.intern(text)).v, 0, n);
    }
    std::string fmt;
    for (size_t k = 0; k < parts.size(); ++k) fmt += "%s";
    uint32_t x = static_cast<uint32_t>(m_.extra.size());
    m_.extra.push_back(static_cast<uint32_t>(parts.size() + 1));
    m_.extra.push_back(add(HOp::Const, Type::String, c_.pool.getString(c_.strings.intern(fmt)).v, 0, n).v);
    for (HExprId p : parts) m_.extra.push_back(p.v);
    return add(HOp::Call, Type::String, static_cast<uint32_t>(Builtin::SFormat), x, n);
  }
  // An operand of a four-state comparison as its planes: a, the bits that are 1 or x; b, those that are x or z (invalid: none).
  struct Planes {
    HExprId a, b;
    uint32_t width = 32;
    bool isSigned = false, literal = false, ok = false;
  };
  // The bits of `parts`, the first the most significant, side by side: an Integer of up to 32 bits, a Long of up to 64.
  struct Bits {
    HExprId e;
    uint32_t width;
  };
  HExprId joinBits(const ScratchVec<Bits>& parts, uint64_t total, NodeId n) {
    HExprId acc;
    if (total > 32) {
      for (const Bits& b : parts) {
        HExprId x = b.e;
        if (b.width == 0) {  // evaluated for its effect, no bits
          x = heldBits(add(HOp::BitAnd, Type::Integer, toInt(x).v, intImm(0, n).v, n));
        } else {
          x = heldBits(m_.type(x) == Type::Long ? x : toInt(x));
          if (b.width < 64) x = norm(x, b.width);
          if (acc.valid())
            acc = b.width >= 64 ? longConst(0, 64, n)
                                : fold(add(HOp::Shl, Type::Long, acc.v, longConst(b.width, kLongShape, n).v, n));
        }
        acc = acc.valid() ? fold(add(HOp::BitOr, Type::Long, acc.v, x.v, n)) : x;
      }
      return norm(acc, static_cast<uint32_t>(std::min<uint64_t>(total, 64)));
    }
    for (const Bits& b : parts) {
      HExprId x = toInt(b.e);
      if (b.width == 0) {  // evaluated for its effect, no bits
        x = add(HOp::BitAnd, Type::Integer, x.v, intImm(0, n).v, n);
        acc = acc.valid() ? add(HOp::BitOr, Type::Integer, acc.v, x.v, n) : x;
        continue;
      }
      if (b.width < 32)
        x = add(HOp::BitAnd, Type::Integer, x.v, intImm(static_cast<int32_t>((uint32_t(1) << b.width) - 1), n).v, n);
      if (!acc.valid() || b.width >= 32)
        acc = x;
      else
        acc = add(HOp::BitOr, Type::Integer,
                  add(HOp::Mul, Type::Integer, acc.v, intImm(static_cast<int32_t>(uint32_t(1) << b.width), n).v, n).v,
                  x.v, n);
    }
    if (total == 0) return acc;
    if (total >= 32 && m_.op(acc) != HOp::BitOr)
      acc =
          add(HOp::BitOr, Type::Integer, acc.v, intImm(0, n).v, n);  // `{i}`: an unsigned number, `i` stays what it is
    return sizedResult(acc, static_cast<uint32_t>(total), false);
  }
  // `four`: gets the planes of an operand of `===`.
  HExprId concatExpr(NodeId n, Ctx& c, Planes* four = nullptr) {
    ScratchVec<CatItem> items;
    if (!catItems(n, c, items)) return errorExpr(n);
    return joinItems(items, n, c.lowBits, four, nullptr, c.wide);
  }
  HExprId joinItems(const ScratchVec<CatItem>& items, NodeId n, bool lowBits, Planes* four = nullptr,
                    uint32_t* width = nullptr, bool wide = false) {
    bool anyString = false, anyInteger = false, anyBits = false;
    for (const CatItem& it : items) {
      if (!it.e.valid() || it.noBits) continue;
      anyBits = true;
      if (m_.type(it.e) == Type::String && !isStringLiteral(it.e))
        anyString = true;
      else if (m_.type(it.e) != Type::String)
        anyInteger = true;
    }
    if (!anyBits) {
      concatError(n, "a concatenation of nothing but zero replications has no bits", "size zero");
      return errorExpr(n);
    }
    if (anyString || !anyInteger) {  // a string (string literals alone fold to one literal)
      if (!anyString) {              // literals alone: an empty literal is one zero byte in the bits (1364 3.6)
        std::string text;
        size_t count = 0;
        for (const CatItem& it : items)
          if (it.e.valid() && !it.noBits) ++count;
        for (const CatItem& it : items) {
          if (!it.e.valid() || it.noBits) continue;
          std::string_view t = c_.strings.str(c_.pool.value(InternId(m_.a(it.e))).s);
          text += t.empty() && count > 1 ? std::string_view("\0", 1) : t;
        }
        return add(HOp::Const, Type::String, c_.pool.getString(c_.strings.intern(text)).v, 0, n);
      }
      return stringCat(items, n);
    }
    // Integer bits.
    ScratchVec<Bits> bits, unknown;
    bool constant = true;
    for (const CatItem& it : items) {
      if (!it.e.valid()) continue;
      HExprId e = it.e;
      if (it.noBits) {
        if (m_.type(e) == Type::Real) {
          concatError(it.node, "a real value is not an operand of a concatenation", "a real");
          return errorExpr(n);
        }
        bits.push_back(Bits{e, 0});
        constant = false;
        continue;
      }
      if (it.width) {
        bits.push_back(Bits{e, it.width});
        unknown.push_back(Bits{it.xz.valid() ? it.xz : intImm(0, n), it.width});
        constant = false;
        continue;
      }
      NodeKind k = ast_.kind(it.node);
      if (m_.type(e) == Type::Real) {
        concatError(it.node, "a real value is not an operand of a concatenation", "a real");
        return errorExpr(n);
      }
      if (m_.type(e) == Type::String) {
        if (!isStringLiteral(e)) {
          concatError(it.node, "a string variable is not an operand of an integer concatenation", "a string");
          return errorExpr(n);
        }
        size_t len = c_.strings.str(c_.pool.value(InternId(m_.a(e))).s).size();
        bits.push_back(Bits{literalAsInt(e), static_cast<uint32_t>(8 * std::max<size_t>(len, 1))});
        unknown.push_back(Bits{intImm(0, n), bits.back().width});
        continue;
      }
      uint32_t width = 32;
      if (m_.op(e) == HOp::IntImm && m_.b(e) != 0)
        width = widthOf(shapeOf(e));
      else if (k == NodeKind::IntLit || k == NodeKind::BasedLit ||
               (m_.op(e) == HOp::Const && m_.type(e) == Type::Integer) || m_.op(e) == HOp::IntImm) {
        concatError(it.node, "an unsized constant is not an operand of a concatenation", "give it a size, as in 8'd1");
        return errorExpr(n);
      } else if (auto w = mixedWidth_.find(e.v);
                 w != mixedWidth_.end()) {  // a discrete value, as wide as its declaration
        if (w->second == 0) {
          concatError(it.node,
                      "the width of a discrete value read by a hierarchical name depends on a parameter of its module",
                      "select the bits meant");
          return errorExpr(n);
        }
        width = w->second;
      } else if (integral(e))
        width = std::min<uint32_t>(widthOf(shapeOf(e)),
                                   64);  // a comparison is one bit, a select or a concatenation as wide as it says
      if (!isConstant(e) || usesParam(e)) constant = false;
      bits.push_back(Bits{e, width});
      unknown.push_back(Bits{intImm(0, n), width});
    }
    uint64_t total = 0;
    for (const Bits& b : bits) total += b.width;
    if (total > 64 && wide && !four && std::ranges::all_of(bits, [](const Bits& b) { return b.width != 0; }))
      return wideJoin(bits, total, n);
    if (constant) {
      uint64_t acc = 0;
      bool lost = false;  // a 1 beyond bit 63
      for (const Bits& b : bits) {
        auto v = quietConst(b.e);
        if (!v || !v->isNumeric()) return errorExpr(n);
        uint64_t x = static_cast<uint64_t>(v->i);
        lost = lost || (b.width >= 64 ? acc != 0 : b.width && acc >> (64 - b.width) != 0);
        acc = b.width >= 64 ? x : (acc << b.width) | (x & ((uint64_t(1) << b.width) - 1));
      }
      if (width) *width = static_cast<uint32_t>(total);
      if (total > 64 && !lowBits && (lost || acc >> 63)) return tooManyBits(n, total);
      if (total > 32 && !(lowBits && total > 64))
        return longConst(static_cast<int64_t>(acc), static_cast<uint32_t>(std::min<uint64_t>(total, 0xffff)), n);
      uint32_t w = static_cast<uint32_t>(std::min<uint64_t>(total, 32));
      uint32_t value = static_cast<uint32_t>(w < 32 ? acc & ((uint64_t(1) << w) - 1) : acc);
      return sizedLiteral(value, w, n);
    }
    if (four) {
      if (total > 64) {
        concatError(
            n, "a four-state value of " + std::to_string(total) + " bits in an analog block: at most 64 are compared",
            "compare it in parts");
        return errorExpr(n);
      }
      four->width = static_cast<uint32_t>(total);
      four->b = joinBits(unknown, total, n);
    }
    if (width) *width = static_cast<uint32_t>(std::min<uint64_t>(total, 0xffff));
    if (total > 64 && !lowBits) return tooManyBits(n, total);
    return joinBits(bits, total, n);
  }
  // An unsigned value of more than 64 bits, where an operator takes one: its bits in pieces of 32, the
  // lowest first, each a Long. The expression that stands for it is its real value.
  std::unordered_map<uint32_t, ScratchVec<HExprId>> wide_;
  HExprId wideValue(ScratchVec<HExprId> pieces, NodeId n) {
    HExprId sum;
    for (HExprId piece : pieces | std::views::reverse) {
      const HExprId x = fold(add(HOp::Cvt, Type::Real, piece.v, 0, n));
      sum = sum.valid() ? fold(add(HOp::Add, Type::Real,
                                   add(HOp::Mul, Type::Real, sum.v, realImm(4294967296.0, n).v, n).v, x.v, n))
                        : x;
    }
    wide_.emplace(sum.v, std::move(pieces));
    return sum;
  }
  HExprId wideJoin(const ScratchVec<Bits>& parts, uint64_t total, NodeId n) {
    ScratchVec<HExprId> pieces;
    auto bin = [&](HOp op, HExprId x, HExprId y) {
      return fold(add(op, Type::Long, x.v, y.v, n));
    };
    auto number = [&](int64_t v) {
      return longConst(v, kLongShape, n);
    };
    for (uint64_t low = 0; low < total; low += 32) {
      HExprId piece;
      uint64_t at = 0;  // of the part, from the right
      for (const Bits& part : parts | std::views::reverse) {
        const uint64_t from = std::exchange(at, at + part.width);
        if (from >= low + 32 || at <= low) continue;
        HExprId x = heldBits(m_.type(part.e) == Type::Long ? part.e : toInt(part.e));
        if (part.width < 64) x = norm(x, part.width);
        x = from >= low ? bin(HOp::Shl, x, number(static_cast<int64_t>(from - low)))
                        : bin(HOp::Shr, x, number(static_cast<int64_t>(low - from)));
        x = bin(HOp::BitAnd, x, number(0xffffffff));
        piece = piece.valid() ? bin(HOp::BitOr, piece, x) : x;
      }
      pieces.push_back(piece);
    }
    return wideValue(std::move(pieces), n);
  }
  // A binary operation with an operand of that kind: a comparison and a logical operation, exact; with a real,
  // the real operation (the operand's value). Invalid: go on with the operands as they are.
  HExprId wideBinary(HOp op, HExprId l, HExprId r, NodeId n) {
    auto wl = wide_.find(l.v), wr = wide_.find(r.v);
    if (wl == wide_.end() && wr == wide_.end()) return HExprId();
    auto unsupported = [&] {
      return tooManyBits(n, 32 * (wl != wide_.end() ? wl->second.size() : wr->second.size()));
    };
    auto bin = [&](HOp o, HExprId x, HExprId y) {
      return fold(add(o, Type::Long, x.v, y.v, n));
    };
    auto truth = [&](HExprId e) {
      auto w = wide_.find(e.v);
      if (w == wide_.end()) return truthOf(e);
      HExprId any = w->second[0];
      for (HExprId piece : w->second) any = bin(HOp::BitOr, any, piece);
      return truthOf(any);
    };
    if (op == HOp::LogAnd || op == HOp::LogOr) return add(op, Type::Integer, truth(l).v, truth(r).v, n);
    const HExprId other = wl == wide_.end() ? l : wr == wide_.end() ? r : HExprId();
    if (other.valid() && m_.type(other) == Type::Real) return HExprId();
    if (!isComparison(op) || (other.valid() && !integral(other))) return unsupported();
    auto pieces = [&](HExprId e, auto w) {
      if (w != wide_.end()) return w->second;
      const HExprId x = inContext(e, 64);
      return ScratchVec<HExprId>{bin(HOp::BitAnd, x, longConst(0xffffffff, kLongShape, n)),
                                 bin(HOp::Shr, x, longConst(32, kLongShape, n))};
    };
    ScratchVec<HExprId> x = pieces(l, wl), y = pieces(r, wr);
    while (x.size() < y.size()) x.push_back(longConst(0, kLongShape, n));
    while (y.size() < x.size()) y.push_back(longConst(0, kLongShape, n));
    const bool equality = op == HOp::CmpEq || op == HOp::CmpNe;
    HExprId so = bin(equality ? HOp::CmpEq : op, x[0], y[0]);  // of the pieces up to here
    for (size_t k = 1; k < x.size(); ++k) {
      const HExprId same = bin(HOp::CmpEq, x[k], y[k]);
      so = bin(HOp::BitAnd, same, so);
      if (!equality)
        so = bin(HOp::BitOr, bin(op == HOp::CmpLt || op == HOp::CmpLe ? HOp::CmpLt : HOp::CmpGt, x[k], y[k]), so);
    }
    if (op == HOp::CmpNe) so = fold(add(HOp::LogNot, Type::Long, so.v, 0, n));
    return add(HOp::Cvt, Type::Integer, so.v, 0, n);
  }
  HExprId operand(NodeId n, Ctx& c) {  // of a binary operator: one of more than 64 bits is held in pieces
    n = unwrap(n);
    if (const NodeKind k = ast_.kind(n);
        (k != NodeKind::Concat && k != NodeKind::Replicate && k != NodeKind::SizedLit) || c.mode == Ctx::Digital)
      return expr(n, c);
    Ctx wide = c;
    wide.wide = true;
    return expr(n, wide);
  }
  HExprId tooManyBits(NodeId n, uint64_t bits) {  // never cut silently
    c_.diags.report(DiagId::Unimplemented, span(n))
        .arg("a concatenation of " + std::to_string(bits) + " bits in an analog expression")
        .label(
            "at most 64 are held here (all of them where it is assigned to an integer variable, which takes the low "
            "32)");
    return errorExpr(n);
  }

  HExprId requireInt(HExprId e) {
    if (integral(e) || isError(e)) return e;
    c_.diags.report(DiagId::SemaTypeMismatch, span(m_.nodeOf(e)))
        .arg("an integer")
        .arg(aType(m_.type(e)))
        .label("bitwise operators need integer operands");
    return errorExpr(m_.nodeOf(e));
  }

  HExprId realImm(double v, NodeId n) { return add(HOp::Const, Type::Real, c_.pool.getReal(v).v, 0, n); }
  HExprId select(HExprId cond, HExprId a, HExprId b, Type t, NodeId n) {
    uint32_t x = static_cast<uint32_t>(m_.extra.size());
    m_.extra.push_back(a.v);
    m_.extra.push_back(b.v);
    return add(HOp::Select, t, cond.v, x, n);
  }
  HExprId call1(Builtin b, HExprId arg, Type t, NodeId n) {
    uint32_t x = static_cast<uint32_t>(m_.extra.size());
    m_.extra.push_back(1);
    m_.extra.push_back(arg.v);
    return add(HOp::Call, t, static_cast<uint32_t>(b), x, n);
  }

  // The operators operators.def has no HIR operation for: shifts, xnor, and case equality (no x
  // or z in analog code: plain equality).
  HExprId derivedBinary(TK tok, HExprId l, HExprId r, NodeId n) {
    if (isError(l) || isError(r)) return errorExpr(n);
    l = literalAsInt(l);
    r = literalAsInt(r);
    const bool equality = tok == TK::CaseEq || tok == TK::CaseNe;
    for (HExprId e : {l, r})  // LRM 4.2.1, Table 4-2: not for real operands
      if (!integral(e)) {
        c_.diags.report(DiagId::SemaTypeMismatch, span(m_.nodeOf(e)))
            .arg("an integer")
            .arg(aType(m_.type(e)))
            .label(equality ? "case equality does not take real operands"
                            : "the operands of this operator are integers");
        return errorExpr(n);
      }
    if (equality) return compared(tok == TK::CaseEq ? HOp::CmpEq : HOp::CmpNe, l, r, n);
    return integerExpr({tok, l, r}, n);
  }

  // A literal (LRM 2.6.1, IEEE 1364 3.5.1) as its width and two planes (a: 1 or x; b: x or
  // z) of at most 64 bits; `xz`: it has x or z digits. A sized or based literal's x or z
  // digit is as many bits as the base's digit (one decimal digit: every bit); a leftmost
  // x or z digit pads the literal's width with x or z. False: not a literal of that kind.
  bool literalPlanes(NodeId n, uint32_t& width, bool& isSigned, uint64_t& a, uint64_t& b, bool& xz) {
    n = unwrap(n);
    NodeKind k = ast_.kind(n);
    if (k != NodeKind::SizedLit && k != NodeKind::BasedLit) return false;
    std::string_view lit = text(ast_.mainToken(n));
    size_t at = lit.find('\'');
    if (at == std::string_view::npos) return false;
    ++at;
    isSigned = at < lit.size() && (lit[at] == 's' || lit[at] == 'S');
    if (isSigned) ++at;
    if (at >= lit.size()) return false;
    char bc = static_cast<char>(lit[at] | 0x20);
    int bits = bc == 'h' ? 4 : bc == 'o' ? 3 : bc == 'b' ? 1 : bc == 'd' ? 0 : -1;
    if (bits < 0) return false;
    ++at;
    width = 32;
    if (k == NodeKind::SizedLit) {
      width = 0;
      for (char ch : text(ast_.lhs(n)))
        if (ch >= '0' && ch <= '9' && width < 100000) width = width * 10 + static_cast<uint32_t>(ch - '0');
    }
    if (width == 0 || width > 64) return false;
    std::string digits;
    for (; at < lit.size(); ++at)
      if (lit[at] != '_' && lit[at] != ' ' && lit[at] != '\t') digits += static_cast<char>(lit[at] | 0x20);
    if (digits.empty()) return false;
    uint64_t mask = width == 64 ? ~uint64_t(0) : (uint64_t(1) << width) - 1;
    a = b = 0;
    xz = false;
    if (bits == 0) {  // decimal: one x or z digit, or a number
      if (digits == "x") return a = b = mask, xz = true;
      if (digits == "z" || digits == "?") return b = mask, xz = true, true;
      for (char ch : digits) {
        if (ch < '0' || ch > '9') return false;
        a = a * 10 + static_cast<uint64_t>(ch - '0');
      }
      a &= mask;
      return true;
    }
    uint32_t used = 0;
    uint64_t all = (uint64_t(1) << bits) - 1;
    for (char ch : digits) {
      uint64_t da = 0, db = 0;
      if (ch == 'x')
        da = db = all, xz = true;
      else if (ch == 'z' || ch == '?')
        db = all, xz = true;
      else {
        int d = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : 99;
        if (d > static_cast<int>(all)) return false;
        da = static_cast<uint64_t>(d);
      }
      a = (a << bits) | da;
      b = (b << bits) | db;
      used += static_cast<uint32_t>(bits);
    }
    if (used < width && (digits[0] == 'x' || digits[0] == 'z' || digits[0] == '?')) {  // the leftmost digit pads
      uint64_t pad = mask & ~((uint64_t(1) << used) - 1);
      b |= pad;
      if (digits[0] == 'x') a |= pad;
    }
    a &= mask;
    b &= mask;
    return true;
  }
  // `===` / `!==` with a literal that has x or z digits (LRM 7.3.2, the analog use of a
  // four-state value): the planes compared bit for bit, the operands extended to the wider
  // width. Against anything but a literal (two-state in an analog block) it is never equal.
  // Invalid: no such literal.
  HExprId fourStateCaseEquality(TK tok, NodeId n, Ctx& c) {
    uint32_t wl = 0, wr = 0;
    bool sl = false, sr = false, xl = false, xr = false;
    uint64_t al = 0, bl = 0, ar = 0, br = 0;
    bool litL = literalPlanes(ast_.lhsNode(n), wl, sl, al, bl, xl),
         litR = literalPlanes(ast_.rhsNode(n), wr, sr, ar, br, xr);
    if (!(litL && xl) && !(litR && xr)) return HExprId();
    bool equal = false;
    if (litL && litR) {
      uint32_t w = std::max(wl, wr);
      auto extend = [&](uint64_t& a, uint64_t& b, uint32_t from, bool sgn) {
        if (from >= w || !sgn || !(sl && sr)) return;
        uint64_t top = uint64_t(1) << (from - 1),
                 fill = (w == 64 ? ~uint64_t(0) : (uint64_t(1) << w) - 1) & ~((uint64_t(1) << from) - 1);
        if (a & top) a |= fill;
        if (b & top) b |= fill;
      };
      extend(al, bl, wl, sl);
      extend(ar, br, wr, sr);
      equal = al == ar && bl == br;
    } else {
      HExprId other = expr(litL ? ast_.rhsNode(n) : ast_.lhsNode(n), c);  // checked, never equal
      if (isError(other)) return other;
    }
    return intImm((tok == TK::CaseEq) == equal ? 1 : 0, n);
  }

  // ---- four-state comparisons of discrete values (LRM 7.3.2) ----
  static bool mixedRead(std::string_view name) {
    return name == "$mx$known" || name == "$mx$bit" || name == "$mx$word";
  }
  // `n`, an operand, is or concatenates a discrete value (`literals`: or a literal with x or z digits).
  bool fourStateOperand(NodeId n, bool literals = true) {
    n = unwrap(n);
    switch (ast_.kind(n)) {
      case NodeKind::Call: return mixedRead(text(ast_.mainToken(n)));
      case NodeKind::SizedLit:
      case NodeKind::BasedLit: {
        uint32_t w = 0;
        bool sgn = false, xz = false;
        uint64_t a = 0, b = 0;
        return literals && literalPlanes(n, w, sgn, a, b, xz) && xz;
      }
      case NodeKind::Concat:
        return std::ranges::any_of(ast_.list(n), [&](uint32_t ch) { return fourStateOperand(NodeId(ch), literals); });
      case NodeKind::Replicate: return fourStateOperand(ast_.rhsNode(n), literals);
      default: return false;
    }
  }
  bool readsFourState(NodeId n) {
    n = unwrap(n);
    return fourStateOperand(n, ast_.kind(n) == NodeKind::Concat || ast_.kind(n) == NodeKind::Replicate);
  }
  HExprId bitsConst(uint64_t v, uint32_t width, bool isSigned, NodeId n) {
    if (width <= 32) return sizedLiteral(static_cast<uint32_t>(v), width, n);  // a bit pattern (see planeOp)
    if (isSigned && width < 64 && (v >> (width - 1)) & 1) v |= ~uint64_t(0) << width;
    return longConst(static_cast<int64_t>(v), width | (isSigned ? kSignedShape : 0), n);
  }
  Planes planes(NodeId n, Ctx& c0) {
    n = unwrap(n);
    Ctx c = c0;
    c.fourState = true;
    Planes p;
    uint64_t a = 0, b = 0;
    bool xz = false;
    if (literalPlanes(n, p.width, p.isSigned, a, b, xz)) {
      p.a = bitsConst(a, p.width, p.isSigned, n);
      if (b) p.b = bitsConst(b, p.width, p.isSigned, n);
      p.literal = p.ok = true;
      return p;
    }
    const NodeKind k = ast_.kind(n);
    if ((k == NodeKind::Concat || k == NodeKind::Replicate) && fourStateOperand(n)) {
      p.a = concatExpr(n, c, &p);
      p.ok = !isError(p.a);
      return p;
    }
    if (!fourStateOperand(n)) c.fourState = false;
    HExprId e = expr(n, c);
    if (isError(e)) return p;
    if (m_.type(e) == Type::Real) {  // LRM 4.2.1, table 4-3: not for real operands
      c_.diags.report(DiagId::SemaTypeMismatch, span(n))
          .arg("an integer")
          .arg("a real")
          .label("case equality does not take real operands");
      return p;
    }
    e = literalAsInt(e);
    if (!numeric(e)) return p;
    p.ok = true;
    p.isSigned = isSignedShape(shapeOf(e));
    p.width = widthOf(shapeOf(e));
    p.a = e;
    if (c.fourState && isKnownBits(e)) {
      p.a = HExprId(m_.extra[m_.b(e) + 1]);
      p.b = HExprId(m_.extra[m_.b(e) + 2]);
      if (auto w = mixedWidth_.find(e.v); w != mixedWidth_.end()) {
        p.isSigned = false;
        if (w->second) p.width = w->second;
        if (w->second == 0 && c0.fourState) {  // in a concatenation
          concatError(n,
                      "the width of a discrete value read by a hierarchical name depends on a parameter of its module",
                      "select the bits meant");
          p.ok = false;
        }
      }
    }
    return p;
  }
  // Both operands signed: the shorter, a literal, is extended with its sign, x or z (IEEE 1364-2005 5.5.2).
  void extendLiterals(Planes& x, Planes& y) {
    if (!x.isSigned || !y.isSigned) return;
    const uint32_t w = std::max(x.width, y.width);
    for (Planes* p : {&x, &y}) {
      if (!p->literal || p->width >= w) continue;
      const NodeId n = m_.nodeOf(p->a);
      auto wide = [&](HExprId e) {
        const auto v = quietConst(e);
        uint64_t bits = v ? static_cast<uint64_t>(v->i) : 0;
        if (bits >> (p->width - 1) & 1) bits |= ~uint64_t(0) << p->width;
        return bitsConst(w < 64 ? bits & ((uint64_t(1) << w) - 1) : bits, w, true, n);
      };
      p->a = wide(p->a);
      if (p->b.valid()) p->b = wide(p->b);
      p->width = w;
    }
  }
  // `==`, `&`, `|` or `^` of two planes: up to 32 bits of the patterns as they are.
  HExprId planeOp(TK op, HExprId x, HExprId y, NodeId n) {
    if (m_.type(x) == Type::Long || m_.type(y) == Type::Long)
      return op == TK::EqEq ? compared(HOp::CmpEq, x, y, n) : integerExpr({op, x, y}, n);
    return add(kBinaryHops[idx(op)], Type::Integer, x.v, y.v, n);
  }
  HExprId planeNot(HExprId x, NodeId n) {
    return m_.type(x) == Type::Long ? norm(add(HOp::BitNot, Type::Long, x.v, 0, n), 64)
                                    : add(HOp::BitNot, Type::Integer, x.v, 0, n);
  }
  HExprId planesEqual(bool equalWanted, NodeId n, Ctx& c) {
    Planes l = planes(ast_.lhsNode(n), c), r = planes(ast_.rhsNode(n), c);
    if (!l.ok || !r.ok) return errorExpr(n);
    extendLiterals(l, r);
    const HExprId zero = intImm(0, n);
    HExprId e = planeOp(TK::EqEq, l.a, r.a, n);
    if (l.b.valid() || r.b.valid())
      e = add(HOp::LogAnd, Type::Integer, e.v,
              planeOp(TK::EqEq, l.b.valid() ? l.b : zero, r.b.valid() ? r.b : zero, n).v, n);
    return equalWanted ? e : add(HOp::LogNot, Type::Integer, e.v, 0, n);
  }
  // A `case` over a discrete value, or one of its labels is, or has x or z digits that `casez` and `casex` do not leave out.
  bool fourStateCase(std::span<const uint32_t> parts, TK caseKind) {
    if (readsFourState(NodeId(parts[0]))) return true;
    for (uint32_t it : parts.subspan(1)) {
      const NodeId item = unwrap(NodeId(it));
      if (ast_.kind(item) != NodeKind::CaseItem) continue;
      std::span<const uint32_t> labels = ast_.list(item);
      for (size_t k = 0; k + 1 < labels.size(); ++k) {
        uint64_t care = 0, want = 0;
        if (readsFourState(NodeId(labels[k]))) return true;
        if (fourStateOperand(NodeId(labels[k])) &&
            !(caseKind != TK::KwCase && wildcardLabel(NodeId(labels[k]), caseKind == TK::KwCasex, care, want)))
          return true;
      }
    }
    return false;
  }
  // IEEE 1364-2005 9.5, 9.5.1: the labels in their order; bits that are z (casez), or x or z (casex), on
  // either side are not compared.
  HStmtId planesCase(NodeId n, TK caseKind, Ctx& c) {
    std::span<const uint32_t> parts = ast_.list(n);
    Planes sel = planes(NodeId(parts[0]), c);
    bool bad = !sel.ok;
    ScratchVec<uint32_t> before;  // the selector is evaluated once
    auto keep = [&](HExprId& e) {
      if (!e.valid() || bad) return;
      const uint32_t temp = hiddenVar(m_.type(e), n, c.function);
      before.push_back(addStmt(HStmtKind::Assign, temp, e.v, 0, n).v);
      const uint32_t shape = shapeOf(e);
      e = add(HOp::VarRef, m_.type(e), temp, 0, n);
      if (m_.type(e) == Type::Long)
        e = norm(e, shape);
      else if (shape != kIntegerShape)
        e = withShape(e, shape);
    };
    keep(sel.a);
    keep(sel.b);
    Ctx inner = c;
    ++inner.condDepth;
    inner.condTok = ast_.mainToken(n);
    struct Arm {
      HExprId cond;
      HStmtId body;
    };
    ScratchVec<Arm> arms;
    uint32_t chain = kNone32;
    bool haveDefault = false;
    const HExprId zero = intImm(0, n);
    for (uint32_t it : parts.subspan(1)) {
      const NodeId item = unwrap(NodeId(it));
      if (ast_.kind(item) == NodeKind::CaseDefault) {
        if (haveDefault) {  // LRM 5.8.3: at most one default
          c_.diags.report(DiagId::SemaCaseDefault, span(item)).label("a second `default`");
          bad = true;
        }
        haveDefault = true;
        chain = stmt(ast_.lhsNode(item), inner).v;
        continue;
      }
      if (ast_.kind(item) != NodeKind::CaseItem) continue;
      std::span<const uint32_t> labels = ast_.list(item);
      HExprId cond;
      for (size_t k = 0; k + 1 < labels.size(); ++k) {
        const NodeId at(labels[k]);
        Planes lab = planes(at, c), s = sel;
        if (!lab.ok) bad = true;
        if (bad) continue;
        extendLiterals(s, lab);
        const HExprId sb = s.b.valid() ? s.b : zero, lb = lab.b.valid() ? lab.b : zero;
        HExprId differ = planeOp(TK::Caret, s.a, lab.a, at);
        if (s.b.valid() || lab.b.valid()) differ = planeOp(TK::Pipe, differ, planeOp(TK::Caret, sb, lb, at), at);
        for (int side = 0; caseKind != TK::KwCase && side < 2; ++side) {  // what is not compared
          const HExprId b = side ? lab.b : s.b, a = side ? lab.a : s.a;
          if (!b.valid()) continue;
          differ = planeOp(TK::Amp, differ,
                           planeNot(caseKind == TK::KwCasex ? b : planeOp(TK::Amp, b, planeNot(a, at), at), at), at);
        }
        const HExprId eq = planeOp(TK::EqEq, differ, zero, at);
        cond = cond.valid() ? add(HOp::LogOr, Type::Integer, cond.v, eq.v, at) : eq;
      }
      const HStmtId body = labels.empty() ? addStmt(HStmtKind::Error, 0, 0, 0, n) : stmt(NodeId(labels.back()), inner);
      if (cond.valid()) arms.push_back(Arm{cond, body});
    }
    if (bad) return addStmt(HStmtKind::Error, 0, 0, 0, n);
    for (size_t i = arms.size(); i-- > 0;) chain = addStmt(HStmtKind::If, arms[i].cond.v, arms[i].body.v, chain, n).v;
    if (chain != kNone32) before.push_back(chain);
    return blockOf(before, n);
  }

  HExprId binaryExpr(NodeId n, Ctx& c) {
    const TK tok = c_.ts.kind(ast_.mainToken(n));
    const HOp op = kBinaryHops[idx(tok)];
    if (op == HOp::Error) {
      if (c.mode != Ctx::Digital &&  // EXTEND: digital code needs its own shift and case equality (x and z)
          (tok == TK::Shl || tok == TK::Shr || tok == TK::AShl || tok == TK::AShr || tok == TK::TildeCaret ||
           tok == TK::CaretTilde || tok == TK::CaseEq || tok == TK::CaseNe)) {
        if ((tok == TK::CaseEq || tok == TK::CaseNe) && c_.language == Language::VerilogAMS) {
          if (readsFourState(ast_.lhsNode(n)) || readsFourState(ast_.rhsNode(n)))
            return planesEqual(tok == TK::CaseEq, n, c);
          HExprId folded = fourStateCaseEquality(tok, n, c);
          if (folded.valid()) return folded;
        }
        HExprId l = expr(ast_.lhsNode(n), c), r = expr(ast_.rhsNode(n), c);
        if ((tok == TK::CaseEq || tok == TK::CaseNe) && c_.language == Language::VerilogA) {  // LRM C.5
          c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(ast_.mainToken(n)))
              .arg(std::string("operator `") + (tok == TK::CaseEq ? "===" : "!==") + "`")
              .arg("Verilog-A")
              .label("case equality is Verilog-AMS (LRM C.5)")
              .help(tok == TK::CaseEq ? "write `==`" : "write `!=`");
          return errorExpr(n);
        }
        if ((tok == TK::AShl || tok == TK::AShr) &&
            c.mode != Ctx::Constant) {  // LRM 4.2.11: not in an analog block (a parameter's value may)
          c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(ast_.mainToken(n)))
              .arg(std::string("operator `") + (tok == TK::AShl ? "<<<" : ">>>") + "`")
              .arg("an analog block")
              .label("an arithmetic shift is for digital processes (LRM 4.2.11)")
              .help(tok == TK::AShl ? "write `<<`" : "write `>>` for a logical shift");
          return errorExpr(n);
        }
        return derivedBinary(tok, l, r, n);
      }
      unimplemented(n);
      return errorExpr(n);
    }
    HExprId l = operand(ast_.lhsNode(n), c);
    Ctx rc = c;  // `0 && x`, `1 || x`: x is never evaluated
    if (op == HOp::LogAnd || op == HOp::LogOr)
      if (auto v = quietConst(l); v && v->isNumeric() && ((op == HOp::LogAnd) == (v->asReal() == 0.0))) rc.dead = true;
    HExprId r = operand(ast_.rhsNode(n), rc);
    if (!wide_.empty() && !isError(l) && !isError(r))
      if (const HExprId e = wideBinary(op, l, r, n); e.valid()) return e;
    if (op <= HOp::Div && m_.type(l) == Type::Real && m_.type(r) == Type::Real)
      return add(op, Type::Real, l.v, r.v, n);  // + - * / of two reals: most operations
    if (isError(l) || isError(r)) return errorExpr(n);
    // A string literal next to a number, or two literals, are integers; a literal next to
    // a string expression is a string.
    bool ls = m_.type(l) == Type::String, rs = m_.type(r) == Type::String;
    if ((op == HOp::CmpEq || op == HOp::CmpNe) && isStringLiteral(l) && isStringLiteral(r)) {
      // Two literals are numbers of 8 bits per character, of their full width (IEEE 1364
      // 3.6): equal when the texts are, up to leading NUL characters.
      auto digits = [&](HExprId e) {
        std::string_view t = c_.strings.str(c_.pool.value(InternId(m_.a(e))).s);
        while (!t.empty() && t.front() == '\0') t.remove_prefix(1);
        return t;
      };
      bool same = digits(l) == digits(r);
      return intImm((op == HOp::CmpEq) == same ? 1 : 0, n);
    }
    if ((isStringLiteral(l) && (!rs || isStringLiteral(r))) || (isStringLiteral(r) && !ls)) {
      l = literalAsInt(l);
      r = literalAsInt(r);
    }
    // Strings compare for equality and in lexicographic order (LRM 3.3, 4.2.14): the result is an integer.
    if (m_.type(l) == Type::String && m_.type(r) == Type::String && isComparison(op))
      return add(op, Type::Integer, l.v, r.v, n);
    if (op == HOp::BitAnd || op == HOp::BitOr || op == HOp::BitXor) {
      l = requireInt(l);
      r = requireInt(r);
      return isError(l) || isError(r) ? errorExpr(n) : integerExpr({tok, l, r}, n);
    }
    if (!numeric(l) || !numeric(r)) return errorExpr(n);
    if (op == HOp::LogAnd || op == HOp::LogOr) {
      l = truthOf(l);
      r = truthOf(r);
    }
    const bool real =
        m_.type(l) == Type::Real || m_.type(r) == Type::Real;  // integer ** integer is an integer (LRM 4.2.4)
    if (real) {
      l = toReal(l);
      r = toReal(r);
    }
    // A constant zero divisor of an integer division or of a modulus (LRM 4.2.4).
    if ((op == HOp::Mod || (op == HOp::Div && !real)) && c.mode == Ctx::Analog && !c.dead && !usesParam(r))
      if (auto d = quietConst(r); d && d->isNumeric() && d->asReal() == 0.0) {
        c_.diags.report(DiagId::ConstDivByZero, span(ast_.rhsNode(n)))
            .label(op == HOp::Mod ? "the modulus is 0" : "the divisor is 0");
        return errorExpr(n);
      }
    if (op == HOp::Pow && !c.dead && !powDomainOk(l, r, n, "**")) return errorExpr(n);
    const bool truth = isComparison(op) || op == HOp::LogAnd || op == HOp::LogOr;
    if (real) return add(op, truth ? Type::Integer : Type::Real, l.v, r.v, n);
    if (isComparison(op)) return compared(op, l, r, n);
    return truth ? add(op, Type::Integer, l.v, r.v, n) : integerExpr({tok, l, r}, n);
  }

  // Does the expression read a parameter (whose value an instance may override)?
  bool usesParam(HExprId e) const { return has(e, kReadsParam); }

  // x ** y, pow(x, y) with constant operands: x < 0 needs an integral y, x = 0 a non-negative y (LRM 4.3.1).
  bool powDomainOk(HExprId l, HExprId r, NodeId n, const char* name) {
    auto x = quietConst(l), y = quietConst(r);
    if (!x || !y || !x->isNumeric() || !y->isNumeric()) return true;
    double a = x->asReal(), b = y->asReal();
    const char* why = a < 0.0 && b != std::trunc(b) ? "a negative base needs an integral exponent"
                      : a == 0.0 && b < 0.0         ? "a zero base needs a non-negative exponent"
                                                    : nullptr;
    if (!why) return true;
    c_.diags.report(DiagId::SemaMathDomain, span(n))
        .arg("(" + formatReal(a) + ", " + formatReal(b) + ")")
        .arg(name)
        .arg(why);
    return false;
  }

  // A pure mathematical function of constant arguments outside its domain (LRM 4.3).
  bool mathDomainOk(Builtin b, const ScratchVec<uint32_t>& ids, NodeId n) {
    if (b == Builtin::Pow) return ids.size() < 2 || powDomainOk(HExprId(ids[0]), HExprId(ids[1]), n, "pow");
    if (ids.size() != 1) return true;
    auto v = quietConst(HExprId(ids[0]));
    if (!v || !v->isNumeric()) return true;
    double x = v->asReal();
    const char* why = nullptr;
    switch (b) {
      case Builtin::Ln:
      case Builtin::Log: why = x > 0.0 ? nullptr : "the argument must be positive"; break;
      case Builtin::Ln1p: why = x > -1.0 ? nullptr : "the argument must be greater than -1"; break;
      case Builtin::Sqrt: why = x >= 0.0 ? nullptr : "the argument must not be negative"; break;
      case Builtin::Asin:
      case Builtin::Acos: why = x >= -1.0 && x <= 1.0 ? nullptr : "the argument must be within [-1, 1]"; break;
      case Builtin::Atanh: why = x > -1.0 && x < 1.0 ? nullptr : "the argument must be within (-1, 1)"; break;
      case Builtin::Acosh: why = x >= 1.0 ? nullptr : "the argument must be at least 1"; break;
      default: break;
    }
    if (!why) return true;
    c_.diags.report(DiagId::SemaMathDomain, span(n)).arg(formatReal(x)).arg(info(b).spelling).arg(why);
    return false;
  }

  // LRM 3.11.1: two disciplines are compatible when their potential natures are, and their
  // flow natures are (each absent from both, or of the same units: 3.11.1's units rule).
  bool compatibleDisciplines(InternId a, InternId b) const {
    if (a == b) return true;
    if (!a.valid() || !b.valid()) return false;
    InternPool::DisciplineKey x = c_.pool.discipline(a), y = c_.pool.discipline(b);
    if (x.continuous != y.continuous) return false;
    auto natures = [&](InternId p, InternId q) {
      if (p.valid() != q.valid()) return false;
      if (!p.valid()) return true;
      return p == q || c_.pool.nature(p).units == c_.pool.nature(q).units;
    };
    return natures(x.potential, y.potential) && natures(x.flow, y.flow);
  }

  std::optional<std::unordered_map<uint32_t, uint32_t>>
      netTypes_;  // name -> the net type keyword (`tri q;`) of its last declaration in this module
  // `default_discipline (Verilog-AMS 10.2): a net declared without a discipline (not
  // declared at all, or declared `wire`) takes the default in force where it is declared:
  // the one qualified by its net type, else the unqualified one. The bare directive and
  // `resetall clear every default. True if it gave the net a discipline.
  bool defaultDiscipline(HNet& net) {
    if (net.discipline.valid() || (net.kind != NetKind::Unknown && net.kind != NetKind::Wire) || !net.node.valid())
      return false;
    if (std::ranges::find(c_.ts.marks, TokenStream::Mark::DefaultDiscipline, &TokenStream::Mark::kind) ==
        c_.ts.marks.end())
      return false;
    uint32_t tok = ast_.mainToken(net.node);
    std::string_view netType;  // the net type keyword of its declaration (`tri q;`), if any
    if (net.kind == NetKind::Wire && m_.node.valid()) {
      if (!netTypes_) {
        netTypes_.emplace();
        for (uint32_t item : ast_.list(m_.node)) {
          const NodeId w = unwrap(NodeId(item));
          if (ast_.kind(w) != NodeKind::WireDecl || !isKeyword(c_.ts.kind(ast_.mainToken(w)))) continue;
          for (uint32_t x : ast_.list(w))
            if (ast_.kind(NodeId(x)) == NodeKind::Ident || ast_.kind(NodeId(x)) == NodeKind::Declarator)
              (*netTypes_)[sym(ast_.mainToken(NodeId(x))).v] = ast_.mainToken(w);
        }
      }
      if (const auto at = netTypes_->find(net.name.v); at != netTypes_->end())
        tok = at->second, netType = kTokenInfo[idx(c_.ts.kind(tok))].spelling;
    }
    std::string name = defaultDisciplineAt(
        c_.ts, tok,
        net.kind == NetKind::Wire ? (netType.empty() ? std::string_view("wire") : netType) : std::string_view());
    if (name.empty()) return false;
    const HGlobals::Decl* d = g_.findDiscipline(c_.strings.intern(name));
    if (!d) return false;
    net.kind = NetKind::Analog;
    net.discipline = d->id;
    return true;
  }

  // The name of a port in its direction declaration (`inout p;`), or where the port list has it.
  DiagSpan directionOf(const HNet& net) const {
    for (uint32_t item : ast_.list(m_.node)) {
      NodeId d = unwrap(NodeId(item));
      if (ast_.kind(d) != NodeKind::PortDecl) continue;
      for (uint32_t x : ast_.list(d))
        if (ast_.kind(NodeId(x)) == NodeKind::Ident && c_.strings.find(text(ast_.mainToken(NodeId(x)))) == net.name)
          return span(NodeId(x));
    }
    return span(net.node);
  }
  bool digitalNet(const HNet& net) const {
    return net.kind == NetKind::Wire || net.kind == NetKind::Reg ||
           (net.kind == NetKind::Unknown && c_.language != Language::VerilogA);
  }
  std::string accessHelp(const HNet& net) const {
    if (!net.discipline.valid()) return "write `V(" + str(net.name) + ")` for its potential";
    InternPool::DisciplineKey d = c_.pool.discipline(net.discipline);
    std::string pot = d.potential.valid() ? str(c_.pool.nature(d.potential).access) : "V";
    std::string flow = d.flow.valid() ? str(c_.pool.nature(d.flow).access) : "I";
    return "write `" + pot + "(" + str(net.name) + ")` for its potential or `" + flow + "(" + str(net.name) +
           ")` for its flow";
  }

  HExprId identExpr(NodeId n, Ctx& c, const Entity* named = nullptr) {
    uint32_t tok = ast_.mainToken(n);
    const Entity* e = named ? named : scope_.find(sym(tok));
    if (!e) {
      // `initial_step` and `final_step` are event functions that may be written without parentheses.
      if (uint32_t b = findBuiltin(text(tok)); b != kNone32 && kBuiltins[b].cls == BuiltinClass::Event &&
                                               kBuiltins[b].minArgs == 0 &&
                                               (kBuiltins[b].langs & langBit(c_.language))) {
        if (c.inEvent) {
          uint32_t x = static_cast<uint32_t>(m_.extra.size());
          m_.extra.push_back(0);
          return add(HOp::Call, Type::Integer, b, x, n);
        }
        c_.diags.report(DiagId::SemaEventContext, DiagSpan::token(tok))
            .arg(text(tok))
            .label("not inside the event expression of an `@(...)`");
        return errorExpr(n);
      }
      unknownName("name", tok);
      return errorExpr(n);
    }
    auto notConstant = [&](const char* what) {
      c_.diags.report(DiagId::ConstNotConstant, DiagSpan::token(tok))
          .arg(std::string(what) + " `" + std::string(text(tok)) + "`")
          .label("its value is only known during simulation")
          .secondary(DiagSpan::token(e->tok), "declared here");
      return errorExpr(n);
    };
    switch (e->kind) {
      case Entity::Const:  // a parameter of a named block or an analog function: its constant value
        return localConsts_[e->index];
      case Entity::Param:
        if (m_.params[e->index].isArray()) {
          c_.diags.report(DiagId::SemaNotAValue, DiagSpan::token(tok))
              .arg("array")
              .arg(text(tok))
              .label("an array is read one element at a time")
              .help("write `" + std::string(text(tok)) + "[i]`");
          return errorExpr(n);
        }
        return paramRef(e->index, n);
      case Entity::Function:
        c_.diags.report(DiagId::SemaNotAValue, DiagSpan::token(tok))
            .arg("function")
            .arg(text(tok))
            .label("a function is called with its arguments in parentheses");
        return errorExpr(n);
      case Entity::Var:
        if (c.mode == Ctx::Constant) return notConstant("variable");
        if (m_.vars[e->index].isArray) {  // EXTEND: whole-array values
          c_.diags.report(DiagId::SemaNotAValue, DiagSpan::token(tok))
              .arg("array")
              .arg(text(tok))
              .label("an array is read one element at a time")
              .help("write `" + std::string(text(tok)) + "[i]`");
          return errorExpr(n);
        }
        if (c.function != kNone32 && m_.vars[e->index].function != c.function) {  // LRM 4.7.1
          c_.diags.report(DiagId::SemaFunctionScope, DiagSpan::token(tok))
              .arg("variable")
              .arg(text(tok))
              .label("declared in the module, outside the function")
              .help(
                  "an analog function sees its own arguments and variables, and the module's parameters; pass the "
                  "value in as an argument");
          return errorExpr(n);
        }
        m_.vars[e->index].read = true;
        return add(HOp::VarRef, m_.vars[e->index].type, e->index, 0, n);
      case Entity::Net: {
        if (c.mode == Ctx::Constant) return notConstant("net");
        const HNet& net = m_.nets[e->index];
        if (digitalNet(net)) return add(HOp::SignalRef, Type::Integer, e->index, 0, n);
        c_.diags.report(DiagId::SemaNotAValue, DiagSpan::token(tok))
            .arg("net")
            .arg(text(tok))
            .label("a net has no value by itself")
            .help(accessHelp(net));
        return errorExpr(n);
      }
      case Entity::Branch:
      case Entity::Instance:
      case Entity::Event:
        c_.diags.report(DiagId::SemaNotAValue, DiagSpan::token(tok))
            .arg(kindName(e->kind))
            .arg(text(tok))
            .label("not a value");
        return errorExpr(n);
      case Entity::Genvar: {  // LRM 3.5: the value of the analog for loop it controls
        Genvar& g = genvars_[e->index];
        if (!g.bound) {
          c_.diags.report(DiagId::SemaGenvar, DiagSpan::token(tok))
              .arg(text(tok))
              .arg("it is only read inside the `for` loop that it controls")
              .label("not inside its loop");
          return errorExpr(n);
        }
        return intImm(static_cast<int32_t>(g.value), n);
      }
      case Entity::Alias: {  // LRM 3.4.7: an alias is only a name the card or an instance sets
        const HAlias& al = m_.aliases[e->index];
        std::string target = al.param != kNone32 ? str(m_.params[al.param].name) : str(al.system);
        c_.diags.report(DiagId::SemaParamAlias, DiagSpan::token(tok))
            .arg(text(tok))
            .arg("an alias cannot be read")
            .label("read through the alias")
            .help("read the parameter itself: `" + target + "`");
        return errorExpr(n);
      }
    }
    return errorExpr(n);
  }

  // VPI hook: a call of an analog system task or function a loaded application registered
  // (Verilog-AMS 12.32; src/vpi/analog_systf.h has the scheme). A function call is its
  // value; a task enable (`asTask`) is a statement: the call, then each variable argument
  // takes what the application put on it. Returns the call; `outs` gets the task's
  // assignments.
  HExprId userSystf(NodeId n, const vpi::AnalogSystfFound& u, Ctx& c, bool asTask,
                    ScratchVec<uint32_t>* outs = nullptr) {
    uint32_t tok = ast_.mainToken(n);
    std::string_view name = text(tok);
    if (u.function == asTask) {
      if (asTask)
        c_.diags.report(DiagId::SemaUnknownSysTask, DiagSpan::token(tok))
            .arg(name)
            .label("registered as an analog system function, called as a task (Verilog-AMS 12.32.1)");
      else
        c_.diags.report(DiagId::SemaUnknownFunction, DiagSpan::token(tok))
            .arg(name)
            .label("registered as an analog system task, called as a function (Verilog-AMS 12.32.1)");
      for (uint32_t a : ast_.list(n)) expr(NodeId(a), c);
      return errorExpr(n);
    }
    vpi::AnalogSite site;
    site.systf = u.index;
    site.function = u.function;
    site.integer = u.integer;
    site.name = std::string(name);
    site.module = str(m_.name);
    SourceLoc loc = c_.ts.loc(tok);
    site.line = c_.sm.lineCol(loc).line;
    site.file = c_.sm.path(c_.sm.fileOf(c_.sm.spelling(loc)));
    ScratchVec<uint32_t> ids;
    ScratchVec<std::pair<uint32_t, uint32_t>> vars;  // (argument number, variable)
    bool bad = false;
    for (uint32_t a : ast_.list(n)) {
      NodeId an = unwrap(NodeId(a));
      vpi::AnalogSiteArg arg;
      for (uint32_t t = ast_.firstToken(an); t <= ast_.lastToken(an) && t != 0; ++t) arg.text += text(t);
      if (ast_.kind(an) == NodeKind::EmptyArg) {
        arg.omitted = true;
        arg.type = vpiOperation;
        ids.push_back(toReal(intImm(0, an)).v);
        site.args.push_back(std::move(arg));
        continue;
      }
      HExprId e = expr(an, c);
      bad = bad || isError(e);
      if (bad) continue;
      arg.string = m_.type(e) == Type::String;
      arg.integer = m_.type(e) == Type::Integer;
      switch (m_.op(e)) {
        case HOp::VarRef:
          arg.type = arg.integer ? vpiIntegerVar : arg.string ? vpiStringVar : vpiRealVar;
          arg.var = str(m_.vars[m_.a(e)].name);
          vars.emplace_back(static_cast<uint32_t>(site.args.size() + 1), m_.a(e));
          break;
        case HOp::Const:
        case HOp::IntImm: arg.type = vpiConstant; break;
        case HOp::ParamRef: arg.type = vpiParameter; break;
        case HOp::Potential:
        case HOp::Flow:
        case HOp::PortFlow: arg.type = vpiAccessFunc; break;
        default: arg.type = vpiOperation; break;
      }
      if (auto v = quietConst(e); v && v->isNumeric()) {
        arg.constant = true;
        arg.value = v->asReal();
      } else if (v && v->type == Type::String) {
        arg.constant = true;
        arg.constText = str(v->s);
      }
      ids.push_back(e.v);
      site.args.push_back(std::move(arg));
    }
    if (bad) return errorExpr(n);
    uint32_t id = vpi::addAnalogSite(std::move(site));
    auto callOf = [&](int32_t mode, std::span<const uint32_t> args, Type type) {
      uint32_t x = static_cast<uint32_t>(m_.extra.size());
      m_.extra.push_back(static_cast<uint32_t>(2 + args.size()));
      m_.extra.push_back(intImm(static_cast<int32_t>(id), n).v);
      m_.extra.push_back(intImm(mode, n).v);
      m_.extra.insert(m_.extra.end(), args.begin(), args.end());
      return add(HOp::Call, type, static_cast<uint32_t>(Builtin::VpiSystf), x, n);
    };
    if (!asTask) return callOf(0, ids, u.integer ? Type::Integer : Type::Real);
    HExprId call = callOf(-1, ids, Type::Real);
    if (outs)
      for (auto [k, var] : vars)
        outs->push_back(
            addStmt(HStmtKind::Assign, var, callOf(static_cast<int32_t>(k), {}, m_.vars[var].type).v, 0, n).v);
    return call;
  }

  // LRM 2.8.3: a `$name` is a user-defined system task or function unless a standard
  // defines it. These are the names a standard defines that an analog block cannot call
  // (or that are spelled the old way): calling one stays an error, not a user systf.
  static bool standardSystfName(std::string_view name) {
    if (findBuiltin(name) != kNone32 || findMathAlias(name) != kNone32 || findSysTask(name) != kNone32) return true;
    if (elab::sysTaskId(name) != kNone32 || elab::sysFuncId(name) != kNone32) return true;  // IEEE 1364 clause 17
    static constexpr std::string_view kOther[] = {"$limexp",                                // Verilog-A 1.0 (Annex G)
                                                  // IEEE 1364 15: timing checks
                                                  "$setup", "$hold", "$setuphold", "$recovery", "$removal", "$recrem",
                                                  "$skew", "$timeskew", "$fullskew", "$period", "$width", "$nochange",
                                                  // Verilog-AMS 7.3.4: driver access (digital context)
                                                  "$driver_count", "$driver_state", "$driver_strength", "$driver_delay",
                                                  "$driver_next_state", "$driver_next_strength", "$driver_type",
                                                  // IEEE 1364 Annex C (informative)
                                                  "$countdrivers", "$getpattern", "$input", "$key", "$nokey", "$list",
                                                  "$log", "$nolog", "$reset", "$reset_count", "$reset_value", "$save",
                                                  "$restart", "$incsave", "$scale", "$scope", "$showscopes",
                                                  "$showvars", "$sreadmemb", "$sreadmemh"};
    return std::find(std::begin(kOther), std::end(kOther), name) != std::end(kOther);
  }
  // LRM 2.8.3, 12.32: an analog call of a `$name` no standard defines and no loaded VPI
  // application registered (VA0636, a warning naming it, once per call site). The arguments
  // are checked; a function's value is 0.0; a task enable does nothing (the caller drops it).
  HExprId unregisteredSystf(NodeId n, Ctx& c, bool asTask) {
    uint32_t tok = ast_.mainToken(n);
    std::string_view name = text(tok);
    bool bad = false;
    for (uint32_t a : ast_.list(n))
      if (NodeId an = unwrap(NodeId(a)); ast_.kind(an) != NodeKind::EmptyArg) bad = isError(expr(an, c)) || bad;
    if (vpi::isDigitalSystf(name)) {  // registered, but for digital processes (vpi_register_systf)
      if (asTask)
        c_.diags.report(DiagId::SemaUnknownSysTask, DiagSpan::token(tok))
            .arg(name)
            .label("registered as a digital system task: an analog block cannot call it (Verilog-AMS 12.32)");
      else
        c_.diags.report(DiagId::SemaUnknownFunction, DiagSpan::token(tok))
            .arg(name)
            .label("registered as a digital system function: an analog block cannot call it (Verilog-AMS 12.32)");
      return errorExpr(n);
    }
    auto d = c_.diags.report(DiagId::SemaUnregisteredSystf, DiagSpan::token(tok));
    d.arg(asTask ? "task" : "function")
        .arg(name)
        .label(asTask ? "a user-defined system task (LRM 2.8.3): without an application the call does nothing"
                      : "a user-defined system function (LRM 2.8.3): without an application its value is 0.0");
    std::vector<std::string_view> names;
    for (const BuiltinInfo& bi : kBuiltins)
      if (bi.spelling.starts_with("$")) names.push_back(bi.spelling);
    for (const SysTaskInfo& ti : kSysTasks) names.push_back(ti.spelling);
    if (std::string guess = closest(name, names); !guess.empty())
      d.help("did you mean `" + guess + "`?");
    else
      d.note(
          "an application registers it with vpi_register_analog_systf (Verilog-AMS 12.32): load it with "
          "`--vpi=<lib.so>`");
    if (bad) return errorExpr(n);
    return realImm(0.0, n);
  }

  // $realtobits(r): the 64 bits of a real as an unsigned 64-bit integer; $bitstoreal(b): the
  // real of those bits (LRM 9.11, 1364 17.8). An integer argument of $bitstoreal is extended.
  HExprId bitsCall(NodeId n, bool toBits, Ctx& c) {
    std::span<const uint32_t> args = ast_.list(n);
    if (args.size() != 1) {
      c_.diags.report(DiagId::SemaArgCount, span(n))
          .arg(text(ast_.mainToken(n)))
          .arg("1")
          .arg(static_cast<long long>(args.size()))
          .label("wrong number of arguments");
      for (uint32_t a : args) expr(NodeId(a), c);
      return errorExpr(n);
    }
    HExprId e = literalAsInt(expr(NodeId(args[0]), c));
    if (isError(e) || !numeric(e)) return errorExpr(n);
    if (toBits) return fold(add(HOp::Bitcast, Type::Long, toReal(e).v, 0, n));
    if (m_.type(e) == Type::Real) {
      c_.diags.report(DiagId::SemaTypeMismatch, span(NodeId(args[0])))
          .arg("an integer")
          .arg("a real")
          .label("the argument of `$bitstoreal` is a bit pattern");
      return errorExpr(n);
    }
    return fold(add(HOp::Bitcast, Type::Real, inContext(e, 64).v, 0, n));
  }

  HExprId selectWidth(NodeId n) {  // never a silent error: the statement around it would vanish
    c_.diags.report(DiagId::ConstNotConstant, span(n))
        .arg("the width of a part-select")
        .label("a select of a discrete value has a constant width (IEEE 1364-2005 5.2.1)");
    return errorExpr(n);
  }
  // ---- discrete values in the analog program of a mixed design (src/mixed/split.cpp, struct Read) ----
  // Each is a KnownBits call of its two planes: a, the bits that are 1 or x, and b, those that are x
  // or z. Its value is a (a solution that uses it with any bit in b is an error, LRM 7.3.2).
  // The width a concatenation takes it with, by call: the bits of its declaration, though in an
  // expression it is an analog integer (LRM 7.3.1). 0: not known.
  std::unordered_map<uint32_t, uint32_t> mixedWidth_;
  HExprId knownBits(HExprId a, HExprId b, uint32_t width, NodeId n) {
    if (isError(a) || isError(b)) return errorExpr(n);
    const uint32_t x = static_cast<uint32_t>(m_.extra.size());
    m_.extra.push_back(2);
    m_.extra.push_back(a.v);
    m_.extra.push_back(b.v);
    const HExprId e = add(HOp::Call, Type::Integer, static_cast<uint32_t>(Builtin::KnownBits), x, n);
    if (width != 32) mixedWidth_[e.v] = width;
    return e;
  }
  bool isKnownBits(HExprId e) const {
    return m_.op(e) == HOp::Call && static_cast<Builtin>(m_.a(e)) == Builtin::KnownBits;
  }
  // The width that ends the arguments: the declared bounds, or 0 (not known).
  uint32_t mixedWidthArg(std::span<const uint32_t> args, Ctx& c) {
    if (args.size() < 2) return 0;
    ConstValue l, r;
    if (!constValue(toInt(expr(NodeId(args[0]), c)), l) || !constValue(toInt(expr(NodeId(args[1]), c)), r)) return 0;
    return static_cast<uint32_t>(std::min<int64_t>(std::abs(l.i - r.i) + 1, 0xffff));
  }
  // `$mx$known(a, b, left, right)`, `$mx$known(a, b, 0)`.
  HExprId mixedValue(NodeId n, Ctx& c) {
    std::span<const uint32_t> args = ast_.list(n);
    if (args.size() < 3) return selectWidth(n);
    const HExprId a = expr(NodeId(args[0]), c), b = expr(NodeId(args[1]), c);
    return knownBits(a, b, mixedWidthArg(args.subspan(2), c), n);
  }
  // An element of an array variable; of the cells `x$mxa` of a discrete array, with its x and z bits `x$mxb`.
  HExprId cellElement(uint32_t var, HExprId index, NodeId n) {
    const HExprId value = add(HOp::VarIndex, m_.vars[var].type, var, index.v, n);
    std::string name(str(m_.vars[var].name));
    const size_t at = name.rfind("$mxa");
    if (at == std::string::npos || (at + 4 != name.size() && name.compare(at + 4, std::string::npos, "$1b") != 0))
      return value;
    name[at + 3] = 'b';
    const Symbol other = c_.strings.find(name);
    const Entity* e = other.valid() ? scope_.find(other) : nullptr;
    if (!e || e->kind != Entity::Var || !m_.vars[e->index].isArray) return value;
    m_.vars[e->index].read = true;
    return knownBits(value, add(HOp::VarIndex, Type::Integer, e->index, index.v, n), 0, n);
  }
  // `$mx$bit(low, count, width, a, b, ...)`: `count` bits from the offset `low` of a value of `width`
  // bits, in pairs of cells of 31 bits each (a single pair: 32), or in two arrays of such cells.
  // `$mx$word(count, width, a, b, ..., index..., low)`: the same of a word of an array; the cells are
  // arrays with its dimensions (and one more for the pieces of 31 bits). `$mx$word(0, a, b, index...,
  // left, right)`, `(..., 0)`: the whole word. A bit outside the value, and every bit of a word outside
  // the array, is x (IEEE 1364-2005 5.2.1, 5.2.2).
  HExprId mixedBits(NodeId n, bool isWord, Ctx& c0) {
    Ctx c = c0;
    c.fourState = false;
    std::span<const uint32_t> args = ast_.list(n);
    size_t at = 0;
    auto next = [&] {
      return at < args.size() ? toInt(expr(NodeId(args[at++]), c)) : errorExpr(n);
    };
    auto op = [&](HOp o, HExprId x, HExprId y) {
      return add(o, Type::Integer, x.v, y.v, n);
    };
    auto imm = [&](int64_t v) {
      return intImm(static_cast<int32_t>(v), n);
    };
    HExprId low = isWord ? HExprId() : next();
    const HExprId countExpr = next();
    ConstValue count;
    if ((!isWord && isError(low)) || !constValue(countExpr, count)) return selectWidth(n);
    if (count.i < (isWord ? 0 : 1) || count.i > 31) {
      c_.diags.report(DiagId::MixedRule, span(n))
          .arg("the analog context reads a discrete bit grouping of " + std::to_string(count.i) +
               " bits: 1 to 31 are legal (LRM 7.3.1, Table 7-1)");
      return errorExpr(n);
    }
    const bool wholeWord = isWord && count.i == 0;
    const HExprId width = wholeWord ? HExprId() : next();
    if (!wholeWord && isError(width)) return errorExpr(n);
    ScratchVec<uint32_t> cells;
    for (; at < args.size() && ast_.kind(NodeId(args[at])) == NodeKind::Ident; ++at) {
      const Entity* v = scope_.find(sym(ast_.mainToken(NodeId(args[at]))));
      if (!v || v->kind != Entity::Var || str(m_.vars[v->index].name).find("$mx") == std::string::npos)
        break;  // an index
      m_.vars[v->index].read = true;
      cells.push_back(v->index);
    }
    if (cells.size() < 2 || cells.size() % 2) return selectWidth(n);
    const std::vector<HDim> dims = m_.vars[cells[0]].dims;
    const bool pieces = !wholeWord && cells.size() == 2 && isPieces(cells[0]);  // a dimension for the pieces of 31 bits
    ScratchVec<HExprId> idx;
    HExprId inArray;  // the word is one of the array's
    if (isWord) {
      const size_t rank = dims.size() - pieces;
      for (size_t k = 0; k < rank; ++k) {
        idx.push_back(next());
        if (isError(idx.back())) return errorExpr(n);
      }
      ScratchVec<HExprId> safe;
      for (size_t k = 0; k < rank; ++k) {
        const int64_t lo = std::min(dims[k].left, dims[k].right), hi = std::max(dims[k].left, dims[k].right);
        const HExprId in = op(HOp::LogAnd, op(HOp::CmpGe, idx[k], imm(lo)), op(HOp::CmpLe, idx[k], imm(hi)));
        inArray = k ? op(HOp::LogAnd, inArray, in) : in;
        safe.push_back(select(in, idx[k], imm(lo), Type::Integer, n));
      }
      idx = safe;
    }
    auto cellAt = [&](uint32_t var, HExprId piece) {  // piece: which 31 bits, of an array of them
      if (piece.valid()) idx.push_back(piece);
      const std::vector<HDim>& d = m_.vars[var].dims;
      const HExprId e =
          d.empty() ? add(HOp::VarRef, Type::Integer, var, 0, n)
                    : add(HOp::VarIndex, Type::Integer, var, (d.size() == 1 ? idx[0] : flatIndex(d, idx, n)).v, n);
      if (piece.valid()) idx.pop_back();
      return e;
    };
    if (wholeWord) {
      const uint32_t w = at + 1 < args.size() ? mixedWidthArg(args.subspan(at), c) : 0;
      const int32_t all = w >= 1 && w < 32 ? static_cast<int32_t>((uint32_t(1) << w) - 1) : -1;
      return knownBits(select(inArray, cellAt(cells[0], HExprId()), imm(all), Type::Integer, n),
                       select(inArray, cellAt(cells[1], HExprId()), imm(all), Type::Integer, n), w, n);
    }
    if (isWord) low = next();
    if (isError(low)) return errorExpr(n);
    const uint32_t bits = static_cast<uint32_t>(count.i);
    const int32_t all = static_cast<int32_t>((uint32_t(1) << bits) - 1);
    HExprId plane[2];
    if (cells.size() == 2 && !pieces && !c0.fourState) {  // one pair: the bits at once
      const HExprId inside =
          op(HOp::LogAnd, op(HOp::CmpGe, low, imm(0)), op(HOp::CmpLe, op(HOp::Add, low, imm(bits)), width));
      plane[0] = selectBits(n, cellAt(cells[0], HExprId()), low, bits);
      plane[1] = select(inside, selectBits(n, cellAt(cells[1], HExprId()), low, bits), imm(all), Type::Integer, n);
    } else {
      const int32_t per = cells.size() == 2 && !pieces ? 32 : 31;
      for (uint32_t k = 0; k < bits; ++k) {
        const HExprId where = k ? op(HOp::Add, low, imm(k)) : low;
        const HExprId inside = op(HOp::LogAnd, op(HOp::CmpGe, where, imm(0)), op(HOp::CmpLt, where, width)),
                      safe = select(inside, where, imm(0), Type::Integer, n);
        const HExprId offset = pieces ? op(HOp::Mod, safe, imm(per)) : safe,
                      piece = pieces ? op(HOp::Div, op(HOp::Sub, safe, offset), imm(per)) : HExprId();
        for (int side = 0; side < 2; ++side) {
          HExprId bit = selectBits(n, cellAt(cells[static_cast<size_t>(side)], piece), offset, 1);
          for (size_t j = 2; j < cells.size(); j += 2) {
            const int32_t from = static_cast<int32_t>(j / 2) * per;
            bit = select(op(HOp::CmpGe, safe, imm(from)),
                         selectBits(n, cellAt(cells[j + static_cast<size_t>(side)], HExprId()),
                                    op(HOp::Sub, safe, imm(from)), 1),
                         bit, Type::Integer, n);
          }
          bit = select(inside, bit, imm(1), Type::Integer, n);
          plane[side] = k ? op(HOp::BitOr, plane[side], op(HOp::Mul, bit, imm(int32_t(1) << k))) : bit;
        }
      }
    }
    if (isWord)
      for (HExprId& p : plane) p = select(inArray, p, imm(all), Type::Integer, n);
    plane[0] = sizedResult(plane[0], bits, false);
    return knownBits(plane[0], plane[1], bits, n);
  }
  bool isPieces(uint32_t var) const { return str(m_.vars[var].name).find("$mxo") != std::string::npos; }
  HExprId callExpr(NodeId n, Ctx& c) {
    uint32_t tok = ast_.mainToken(n);
    const TK tk = c_.ts.kind(tok);
    if (!recursiveCalls_.empty() && recursiveCalls_.count(tok)) return errorExpr(n);
    std::string_view name = calleeName(tok);
    const Entity* const fe = scope_.find(sym(tok));
    if (fe && tk == TK::Identifier) {
      if (fe->kind == Entity::Function) return userCall(n, fe->index, c);
      if (fe->kind == Entity::Var && c.function != kNone32 &&
          fe->index == m_.functions[c.function].result) {  // LRM 4.7.1: no recursion
        c_.diags.report(DiagId::SemaFunctionRule, DiagSpan::token(tok))
            .arg(text(tok))
            .arg("it calls itself")
            .label("a recursive call (LRM 4.7.3)");
        for (uint32_t a : ast_.list(n)) expr(NodeId(a), c);
        return errorExpr(n);
      }
    }
    if (fe && fe->kind == Entity::Param && tk == TK::Identifier) {  // LRM 5.5.1: a parameter hides an access function
      c_.diags.report(DiagId::SemaWrongContext, span(n))
          .arg("a call of `" + std::string(name) + "`")
          .arg("this scope, where `" + std::string(name) + "` names a parameter")
          .secondary(DiagSpan::token(fe->tok), "the parameter");
      for (uint32_t a : ast_.list(n)) expr(NodeId(a), c);
      return errorExpr(n);
    }
    const bool system = tk == TK::SystemIdentifier;
    if (system && c.mode == Ctx::Analog)  // VPI hook: Verilog-AMS 12.32
      if (auto u = vpi::findAnalogSystf(name)) return userSystf(n, *u, c, false);
    if (system && name == "$mx$known") return mixedValue(n, c);
    if (system && (name == "$mx$bit" || name == "$mx$word")) return mixedBits(n, name == "$mx$word", c);
    if (system && c.mode != Ctx::Digital && (name == "$realtobits" || name == "$bitstoreal"))
      return bitsCall(n, name == "$realtobits", c);
    const TokenValues::NameInfo known = escaped(tok) ? TokenValues::NameInfo{} : c_.values.name(sym(tok), c_.strings);
    uint32_t b = known.builtin == TokenValues::NameInfo::kNoBuiltin ? kNone32 : known.builtin;
    if (b == static_cast<uint32_t>(Builtin::VpiSystf)) b = kNone32;  // made by userSystf only
    if (b == kNone32) {
      if (name == "absdelta$a2d")
        b = static_cast<uint32_t>(
            Builtin::Absdelta);  // a digital process's absdelta, run by the analog program (src/mixed)
      else if (known.mathAlias != TokenValues::NameInfo::kNoBuiltin)
        b = known.mathAlias;  // $sin, $log10, ...: the system-function spelling (LRM 4.3)
    }
    if (b != kNone32 && (kBuiltins[b].langs & langBit(c_.language))) return builtinCall(n, static_cast<Builtin>(b), c);
    if (c_.ts.kind(tok) == TK::SystemIdentifier && c.mode == Ctx::Analog && !standardSystfName(name))
      return unregisteredSystf(n, c, false);
    if (c_.ts.kind(tok) == TK::KwPotential || c_.ts.kind(tok) == TK::KwFlow)
      return accessExpr(n, c);  // generic access (LRM 5.4.1)
    // A system function of a standard that only the digital context has: `$signed` (LRM Table
    // 9-8), or the driver access functions, which connect modules call (LRM 9.22).
    if (system && c.mode == Ctx::Analog && c_.language != Language::Verilog && b == kNone32 &&
        (elab::sysFuncId(name) != kNone32 || name.starts_with("$driver_"))) {
      const bool driver = name.starts_with("$driver_") || name == "$receiver_count";
      c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(tok))
          .arg((driver ? "the driver access function `" : "the digital system function `") + std::string(name) + "`")
          .arg("an analog block")
          .label(driver ? "only a connect module calls it, in its digital context (LRM 9.22)"
                        : "available in the digital context only (LRM 9.2)");
      return errorExpr(n);
    }
    if (c_.ts.kind(tok) == TK::SystemIdentifier || !looksLikeAccess(n, sym(tok))) {
      auto d = c_.diags.report(DiagId::SemaUnknownFunction, DiagSpan::token(tok));
      d.arg(name).label("no built-in or access function has this name");
      std::vector<std::string_view> names;
      for (const BuiltinInfo& bi : kBuiltins) names.push_back(bi.spelling);
      std::string guess = closest(name, names);
      if (b != kNone32)
        d.note("`" + std::string(name) +
               "` is a built-in of Verilog-A and Verilog-AMS, but this file is being compiled as " +
               displayName(c_.language));
      else if (name == "$limexp")
        d.help("the Verilog-A 1.0 name `$limexp` no longer exists: write `limexp`");
      else if (!guess.empty())
        d.help("did you mean `" + guess + "`?");
      return errorExpr(n);
    }
    return accessExpr(n, c);
  }

  // One argument of a built-in, typed as builtinArgKind says.
  HExprId builtinArg(Builtin b, size_t index, NodeId an, Ctx& c) {
    const BuiltinInfo& bi = info(b);
    switch (builtinArgKind(b, index)) {
      case ArgKind::Real: return toReal(expr(an, c));
      case ArgKind::Integer: {
        HExprId e = expr(an, c);
        // $clog2 (LRM 9.15... 1364 17.11.1) and file descriptors (9.5) take integers, not reals.
        bool strict = b == Builtin::Clog2 ||
                      ((b == Builtin::Fscanf || b == Builtin::Ferror || b == Builtin::Fseek) && index == 0) ||
                      (b == Builtin::Fgets && index == 1) || b == Builtin::Feof || b == Builtin::Ftell ||
                      b == Builtin::Rewind;
        if (strict && !isError(e) && m_.type(e) == Type::Real) {
          c_.diags.report(DiagId::SemaTypeMismatch, span(an))
              .arg("an integer")
              .arg("a real")
              .label(std::string("argument ") + std::to_string(index + 1) + " of `" + std::string(bi.spelling) +
                     "` is an integer");
          return errorExpr(an);
        }
        return toInt(e);
      }
      case ArgKind::Any: return expr(an, c);
      case ArgKind::Seed: {  // LRM 9.13: the seed argument shall be an integer
        HExprId e = literalAsInt(expr(an, c));
        if (!isError(e) && m_.type(e) == Type::Integer && c.mode == Ctx::Analog && c.function == kNone32 && !c.dead) {
          if (auto v = quietConst(e); v && v->isNumeric() && (m_.op(e) == HOp::Const || m_.op(e) == HOp::IntImm)) {
            // A seed that is not a variable draws from a hidden one of this call, which
            // starts at the given value and advances call after call (9.13.2: a constant
            // seed gives the stream the same variable would).
            uint32_t h = hiddenVar(Type::Integer, an, kNone32);
            m_.vars[h].init =
                ConstValue::integer(static_cast<int64_t>(static_cast<int32_t>(static_cast<int64_t>(v->asReal()))));
            return add(HOp::VarRef, Type::Integer, h, 0, an);
          } else if (isConstant(e) && m_.op(e) != HOp::VarRef &&
                     m_.op(e) != HOp::VarIndex) {  // a parameter: set when the analysis starts
            uint32_t h = hiddenVar(Type::Integer, an, kNone32);
            seedInits_.push_back({h, e.v, an});
            return add(HOp::VarRef, Type::Integer, h, 0, an);
          }
        }
        if (isError(e) || m_.type(e) == Type::Integer) return e;
        c_.diags.report(DiagId::SemaTypeMismatch, span(an))
            .arg("an integer")
            .arg(aType(m_.type(e)))
            .label(std::string("the seed argument of `") + std::string(bi.spelling) + "` shall be an integer");
        return errorExpr(an);
      }
      case ArgKind::Tolerance: {  // a constant, or a nature whose abstol is meant (LRM 4.5.4)
        if (ast_.kind(an) == NodeKind::Ident)
          if (const HGlobals::Decl* d = g_.findNature(sym(ast_.mainToken(an)));
              d && !scope_.find(sym(ast_.mainToken(an)))) {
            InternId tol = c_.pool.nature(d->id).abstol;
            double v = tol.valid() ? c_.pool.value(tol).asReal() : 0.0;
            return add(HOp::Const, Type::Real, c_.pool.getReal(v).v, 0, an);
          }
        HExprId e = toReal(expr(an, c));
        if (!isError(e) && !isConstant(e)) {
          c_.diags.report(DiagId::SemaOperatorArgConstant, span(an))
              .arg(bi.spelling)
              .arg("abstol")
              .label("depends on the solution")
              .help("give a constant, a parameter, or the name of a nature");
          return errorExpr(an);
        }
        return e;
      }
      case ArgKind::Literal:
        if (ast_.kind(an) != NodeKind::StringLit && ast_.kind(an) != NodeKind::Error) {
          c_.diags.report(DiagId::SemaTypeMismatch, span(an))
              .arg("a string literal")
              .arg("an expression")
              .label(std::string("argument ") + std::to_string(index + 1) + " of `" + std::string(bi.spelling) +
                     "` names an analysis: write it in quotes");
          expr(an, c);
          return errorExpr(an);
        }
        [[fallthrough]];
      case ArgKind::String: {
        HExprId e = expr(an, c);
        if (isError(e) || m_.type(e) == Type::String) return e;
        c_.diags.report(DiagId::SemaTypeMismatch, span(an))
            .arg("a string")
            .arg(aType(m_.type(e)))
            .label(std::string("argument ") + std::to_string(index + 1) + " of `" + std::string(bi.spelling) +
                   "` is a string");
        return errorExpr(an);
      }
      case ArgKind::Param:
      case ArgKind::Port: {
        bool wantParam = builtinArgKind(b, index) == ArgKind::Param;
        const Entity* e = ast_.kind(an) == NodeKind::Ident ? scope_.find(sym(ast_.mainToken(an))) : nullptr;
        if (e && wantParam && e->kind == Entity::Param)
          return add(HOp::ParamRef, m_.params[e->index].type, e->index, 0, an);
        if (e && !wantParam && e->kind == Entity::Net && m_.nets[e->index].isPort)
          return add(HOp::NetRef, Type::Integer, e->index, 0, an);
        if (ast_.kind(an) != NodeKind::Error)  // LRM 9.19
          c_.diags.report(DiagId::SemaNameArgument, span(an))
              .arg(bi.spelling)
              .arg(wantParam ? "a parameter" : "a port")
              .label(wantParam ? "not the name of a parameter of this module"
                               : "not the name of a port of this module");
        return errorExpr(an);
      }
      case ArgKind::Output:
      case ArgKind::OutputString: {  // a variable the call assigns (LRM 9.5.3, 9.5.4)
        HExprId e = expr(an, c);
        if (isError(e)) return e;
        if (m_.op(e) != HOp::VarRef && m_.op(e) != HOp::VarIndex) {
          c_.diags.report(DiagId::SemaAssignTarget, span(an))
              .arg("expression")
              .arg(text(ast_.mainToken(an)))
              .label(std::string("`") + std::string(bi.spelling) + "` stores a value here: it must be a variable");
          return errorExpr(an);
        }
        if (builtinArgKind(b, index) == ArgKind::OutputString && m_.type(e) != Type::String) {
          c_.diags.report(DiagId::SemaTypeMismatch, span(an))
              .arg("a string variable")
              .arg(aType(m_.type(e)) + " variable")
              .label(std::string("`") + std::string(bi.spelling) + "` stores text here");
          return errorExpr(an);
        }
        return e;
      }
      case ArgKind::Access: {
        if (ast_.kind(an) == NodeKind::Call && builtinNamed(ast_.mainToken(an)) == kNone32 &&
            c_.ts.kind(ast_.mainToken(an)) != TK::SystemIdentifier)
          return accessExpr(an, c);
        if (ast_.kind(an) != NodeKind::Error)  // LRM 4.5.6 (ddx), 9.17.3 ($limit)
          c_.diags.report(DiagId::SemaAccessArgument, span(an))
              .arg(bi.spelling)
              .arg(static_cast<long long>(index + 1))
              .label("not a branch access")
              .help("write an access function of a net potential or a branch flow: `V(a)`, `I(a,b)`");
        return errorExpr(an);
      }
    }
    return errorExpr(an);
  }

  // `default_transition t (LRM 10.3): the rise and fall time of a transition() that gives
  // none, or gives 0. The directive in force is the last one before the call (`resetall
  // ends it).
  void applyDefaultTransition(ScratchVec<uint32_t>& ids, uint32_t tok, NodeId n) {
    double d = 0.0;
    for (const TokenStream::Mark& m : c_.ts.marks) {
      if (m.token > tok) break;
      if (m.kind == TokenStream::Mark::Resetall) d = 0.0;
      if (m.kind == TokenStream::Mark::DefaultTransition)
        d = std::bit_cast<double>(static_cast<uint64_t>(static_cast<uint32_t>(m.a)) |
                                  static_cast<uint64_t>(static_cast<uint32_t>(m.b)) << 32);
    }
    if (!(d > 0.0)) return;
    auto real = [&](double v) {
      return add(HOp::Const, Type::Real, c_.pool.getReal(v).v, 0, n);
    };
    auto orDefault = [&](uint32_t id) {  // e == 0 ? d : e
      HExprId e(id);
      if (!e.valid()) return real(d).v;
      HExprId zero = add(HOp::CmpEq, Type::Integer, e.v, real(0.0).v, n);
      uint32_t x = static_cast<uint32_t>(m_.extra.size());
      m_.extra.push_back(real(d).v);
      m_.extra.push_back(e.v);
      return add(HOp::Select, Type::Real, zero.v, x, n).v;
    };
    if (ids.size() < 2) ids.push_back(real(0.0).v);  // td
    if (ids.size() < 3)
      ids.push_back(real(d).v);
    else
      ids[2] = orDefault(ids[2]);
    if (ids.size() >= 4) ids[3] = orDefault(ids[3]);
  }

  // The value of a constant expression, without diagnostics (nullopt: not constant).
  std::optional<ConstValue> quietConst(HExprId e) {
    if (!e.valid() || isError(e) || !isConstant(e)) return std::nullopt;
    auto r = evalConst(m_, e, paramValues_, c_.pool);
    if (!r) return std::nullopt;
    return *r;
  }

  // Rules on the arguments of system functions, on constant values (LRM 9.5, 9.17.3).
  bool systemFunctionArgsOk(Builtin b, const ScratchVec<uint32_t>& ids, std::span<const uint32_t> nodes, NodeId call,
                            Ctx& c) {
    auto lit = [&](size_t k) -> std::optional<std::string_view> {
      if (k >= ids.size() || !HExprId(ids[k]).valid() || !isStringLiteral(HExprId(ids[k]))) return std::nullopt;
      return literalText(HExprId(ids[k]));
    };
    std::string_view fname = info(b).spelling;
    switch (b) {
      case Builtin::Fopen:  // LRM 9.5.1, table 9-24
        if (auto m = lit(1)) {
          static constexpr std::string_view kModes[] = {"r",   "rb", "w",   "wb",  "a",  "ab",  "r+", "r+b",
                                                        "rb+", "w+", "w+b", "wb+", "a+", "a+b", "ab+"};
          if (std::find(std::begin(kModes), std::end(kModes), *m) == std::end(kModes)) {
            c_.diags.report(DiagId::SemaOperatorArgValue, span(NodeId(nodes[1])))
                .arg(fname)
                .arg("type")
                .arg("must be one of table 9-24 (\"r\", \"w\", \"a\", \"r+\", ...)");
            return false;
          }
        }
        return true;
      case Builtin::
          Limit:  // LRM 9.17.3: $limit(access, "pnjlim", vt, vcrit), $limit(access, "fetlim", vto), or a user function
        if (ids.size() >= 2 && HExprId(ids[1]).valid() && m_.type(HExprId(ids[1])) != Type::String) {
          c_.diags.report(DiagId::SemaTypeMismatch, span(NodeId(nodes[1])))
              .arg("a limiting function name (\"pnjlim\", \"fetlim\" or an analog function)")
              .arg(aType(m_.type(HExprId(ids[1]))));
          return false;
        }
        if (auto f = lit(1)) {
          size_t want = *f == "pnjlim" ? 4 : *f == "fetlim" ? 3 : 0;
          if (want && ids.size() < want) {
            c_.diags.report(DiagId::SemaArgCount, span(call))
                .arg(std::string(fname) + "(..., \"" + std::string(*f) + "\", ...)")
                .arg(std::to_string(want))
                .arg(static_cast<long long>(ids.size()));
            return false;
          }
          // After the function's own arguments: a sign, then the seed, the value the branch
          // starts from before the first iterate (SPICE's initial junction voltage): no
          // solution exists yet, so the seed cannot read one.
          if (want && ids.size() > want + 1 && HExprId(ids[want + 1]).valid() &&
              readsSolution(HExprId(ids[want + 1]))) {
            c_.diags.report(DiagId::SemaOperatorArgValue, span(NodeId(nodes[want + 1])))
                .arg(fname)
                .arg("seed")
                .arg(
                    "cannot depend on the solution: it is the value the branch starts from, before the first iterate "
                    "(LRM 9.17.3)");
            return false;
          }
        }
        return true;
      case Builtin::Realtime:
        if (c.mode ==
            Ctx::Analog) {  // LRM 9.9: $realtime is a function of the digital context; analog code reads $abstime
          c_.diags.report(DiagId::SemaWrongContext, span(call))
              .arg("`$realtime`")
              .arg("the analog context")
              .help("read `$abstime`");
          return false;
        }
        return true;
      case Builtin::SScanf:
      case Builtin::Fscanf:  // LRM 9.5.4: the conversions are lower case
        if (auto f = lit(1)) {
          for (size_t i = 0; i + 1 < f->size(); ++i) {
            if ((*f)[i] != '%') continue;
            size_t j = i + 1;
            if (j < f->size() && (*f)[j] == '%') {
              i = j;
              continue;
            }
            if (j < f->size() && (*f)[j] == '*') ++j;
            while (j < f->size() && (*f)[j] >= '0' && (*f)[j] <= '9') ++j;
            if (j < f->size() && (*f)[j] >= 'A' && (*f)[j] <= 'Z') {
              c_.diags.report(DiagId::SemaFormatSpec, span(NodeId(nodes[1])))
                  .arg(std::string(f->substr(i, j - i + 1)))
                  .arg("a scan conversion is lower case (LRM 9.5.4)");
              return false;
            }
            i = j;
          }
        }
        return true;
      default: return true;
    }
  }

  // EXTEND(builtin): the rules on the control arguments of an analog operator or event
  // function (LRM 4.5, 5.10.3). A rule on a value applies when the value is constant.
  bool operatorArgsOk(Builtin b, const ScratchVec<uint32_t>& ids, std::span<const uint32_t> nodes, NodeId call) {
    const BuiltinInfo& bi = info(b);
    bool ok = true;
    auto has = [&](size_t k) {
      return k < ids.size() && HExprId(ids[k]).valid();
    };
    auto omitted = [&](size_t k) {
      return k < ids.size() && !HExprId(ids[k]).valid();
    };
    auto where = [&](size_t k) {
      return k < nodes.size() ? span(NodeId(nodes[k])) : span(call);
    };
    auto value = [&](size_t k) -> std::optional<double> {
      if (!has(k)) return std::nullopt;
      HExprId e(ids[k]);
      if (m_.op(e) == HOp::RealToInt) e = HExprId(m_.a(e));  // the value as written, before the conversion
      auto v = quietConst(e);
      if (!v || !v->isNumeric()) return std::nullopt;
      return v->asReal();
    };
    auto bad = [&](size_t k, const char* name, std::string what) {
      c_.diags.report(DiagId::SemaOperatorArgValue, where(k)).arg(bi.spelling).arg(name).arg(what);
      ok = false;
    };
    auto required = [&](size_t k, const char* name, std::string why = "") {
      if (!omitted(k)) return;
      c_.diags.report(DiagId::SemaOperatorArgMissing, where(k)).arg(bi.spelling).arg(name).arg(why);
      ok = false;
    };
    auto atLeast0 = [&](size_t k, const char* name) {
      if (auto v = value(k); v && *v < 0.0) bad(k, name, "must be non-negative");
    };
    auto positive = [&](size_t k, const char* name) {
      if (auto v = value(k); v && !(*v > 0.0)) bad(k, name, "must be positive");
    };
    auto direction = [&](size_t k) {
      // LRM 5.10.3.1: an integer; values other than -1, 0 and +1 make the function generate no event.
      if (auto v = value(k); v && *v != std::trunc(*v))
        bad(k, "direction", "must be an integer (-1, 0 or +1 select crossings; any other value none)");
    };
    auto integral = [&](size_t k, const char* name) {
      if (auto v = value(k); v && *v != std::trunc(*v)) bad(k, name, "must be an integer");
    };
    [[maybe_unused]] auto constant = [&](size_t k, const char* name) {
      if (has(k) && !isConstant(HExprId(ids[k]))) {
        c_.diags.report(DiagId::SemaOperatorArgConstant, where(k)).arg(bi.spelling).arg(name);
        ok = false;
      }
    };
    // A string-typed expression where a number is watched (LRM 5.10.3).
    required(0, "expr");
    switch (b) {
      case Builtin::Idtmod: positive(2, "modulus"); break;
      case Builtin::Ddx:  // LRM 4.5.6: the potential of one node or the flow of a branch
        if (has(1) && m_.op(HExprId(ids[1])) == HOp::Potential && m_.b(HExprId(ids[1])) != kNone32)
          bad(1, "the unknown", "must be the potential of a single node, `V(p)`, or a branch flow");
        break;
      case Builtin::InitialStep:
      case Builtin::FinalStep:  // `final_step()`: the parentheses come with analysis names
        if (call.valid() && ast_.kind(call) == NodeKind::Call && nodes.empty())
          bad(0, "the analysis list", "must name an analysis when written with parentheses");
        break;
      case Builtin::Absdelay:
        positive(1, "td");  // maxdelay: a dynamic expression is sampled at the start of the analysis (LRM 4.5.14)
        if (auto td = value(1), mx = value(2); td && mx && *td > *mx) bad(1, "td", "must not exceed maxdelay");
        break;
      case Builtin::Transition:
        atLeast0(1, "td");
        atLeast0(2, "rise_time");
        atLeast0(3, "fall_time");
        atLeast0(4, "time_tol");
        break;
      case Builtin::Slew:
        if (auto v = value(1); v && !(*v > 0.0)) bad(1, "max_pos_slew_rate", "must be greater than 0");
        if (auto v = value(2); v && !(*v < 0.0)) bad(2, "max_neg_slew_rate", "must be less than 0");
        break;
      case Builtin::LastCrossing:  // LRM 4.5.10: +1, -1 or 0
        if (auto v = value(1); v && !(*v == -1.0 || *v == 0.0 || *v == 1.0)) bad(1, "direction", "must be -1, 0 or +1");
        break;
      case Builtin::Cross:
        direction(1);
        atLeast0(2, "time_tol");
        atLeast0(3, "expr_tol");
        integral(4, "enable");
        if (has(2) || has(3)) required(1, "direction", ": a tolerance is given after it");
        if (has(3)) required(2, "time_tol", ": `expr_tol` is given after it");
        break;
      case Builtin::Above:
        atLeast0(1, "time_tol");
        atLeast0(2, "expr_tol");
        integral(3, "enable");
        if (has(2)) required(1, "time_tol", ": `expr_tol` is given after it");
        break;
      case Builtin::Timer:
        atLeast0(2, "time_tol");
        integral(3, "enable");
        break;
      case Builtin::Absdelta:
        atLeast0(1, "delta");
        atLeast0(2, "time_tol");
        atLeast0(3, "expr_tol");
        integral(4, "enable");
        break;
      default: break;
    }
    if (ids.size() > 1 && omitted(ids.size() - 1) &&
        !(isFilter(b) && ids.size() - 1 <= 2)) {  // `timer(0, 1n, 1p, )`: a blank last argument
      c_.diags.report(DiagId::SemaOperatorArgMissing, where(ids.size() - 1))
          .arg(bi.spelling)
          .arg("#" + std::to_string(ids.size()))
          .arg(": a trailing comma leaves it blank");
      return false;
    }
    // Null arguments elsewhere: only the optional controls of cross, above and timer may be blank.
    for (size_t k = 1; k < ids.size(); ++k)
      if (omitted(k) && b != Builtin::Cross && b != Builtin::Above && b != Builtin::Timer &&
          !(isFilter(b) && (k == 1 || k == 2))) {
        c_.diags.report(DiagId::SemaOperatorArgMissing, where(k))
            .arg(bi.spelling)
            .arg("#" + std::to_string(k + 1))
            .arg("");
        ok = false;
      }
    return ok;
  }

  // EXTEND(builtin): context rules of a new class of built-in go here.
  // $table_model(inputs..., source, [control]) (LRM 9.21). The source is a file name (a
  // string) or N + 1 or more arrays (variables, parameters or assignment patterns). The
  // call carries (N, mode, M, inputs..., file | (length, elements...) per array, control);
  // src/sim/table_model.cpp says what it does.
  void tableError(NodeId n, const std::string& what) { c_.diags.report(DiagId::SemaTableModel, span(n)).arg(what); }
  bool isArrayArg(NodeId an) {
    an = unwrap(an);
    if (isPattern(an) || ast_.kind(an) == NodeKind::Concat) return true;  // `{1.0, 3.0}`: a column too (9.21.1:3)
    if (ast_.kind(an) != NodeKind::Ident) return false;
    const Entity* e = scope_.find(sym(ast_.mainToken(an)));
    return e && ((e->kind == Entity::Var && m_.vars[e->index].isArray) ||
                 (e->kind == Entity::Param && m_.params[e->index].isArray()));
  }
  HExprId tableModelCall(NodeId n, Ctx& c) {
    std::span<const uint32_t> args = ast_.list(n);
    size_t s = 0;
    ScratchVec<HExprId> inputs;
    for (; s < args.size(); ++s) {
      NodeId an = unwrap(NodeId(args[s]));
      if (isArrayArg(an)) break;
      HExprId e = expr(an, c);
      if (isError(e)) return errorExpr(n);
      if (m_.type(e) == Type::String) break;
      inputs.push_back(toReal(e));
    }
    if (inputs.empty() || s >= args.size()) {
      tableError(n, inputs.empty() ? "no table inputs before the data source"
                                   : "no data source (a file name or arrays) after the table inputs");
      return errorExpr(n);
    }
    ScratchVec<uint32_t> ids;
    size_t N = inputs.size(), M = 0;
    ids.push_back(intImm(static_cast<int32_t>(N), n).v);
    ScratchVec<HExprId> source;
    size_t next = s;
    std::string fileName;
    bool fileMode = !isArrayArg(NodeId(args[s]));
    ScratchVec<size_t> lengths;
    if (fileMode) {
      HExprId f = expr(NodeId(args[s]), c);
      if (isError(f)) return errorExpr(n);
      if (isStringLiteral(f)) fileName = c_.strings.str(c_.pool.value(InternId(m_.a(f))).s);
      source.push_back(f);
      ++next;
    } else {
      for (; next < args.size() && isArrayArg(NodeId(args[next])); ++next) {
        NodeId an = unwrap(NodeId(args[next]));
        ArrayVal a;
        if (ast_.kind(an) == NodeKind::Concat) {
          a.ok = true;
          for (uint32_t ch : ast_.list(an)) {
            HExprId e = expr(NodeId(ch), c);
            if (isError(e)) return errorExpr(n);
            a.elems.push_back(e);
          }
          a.shape = {static_cast<uint32_t>(a.elems.size())};
        } else {
          a = arrayValue(an, c);
        }
        if (!a.ok) return errorExpr(n);
        // One two-dimensional array (LRM 9.21) holds what a file does: a row per point, its columns
        // the independent and then the dependent variables.
        const bool whole =
            a.shape.size() == 2 && M == 0 && (next + 1 == args.size() || !isArrayArg(NodeId(args[next + 1])));
        if (a.shape.size() != 1 && !whole) {
          tableError(an, "a data array has one dimension, or two if it is the only one");
          return errorExpr(n);
        }
        for (HExprId e : a.elems)
          if (m_.type(e) == Type::String) {
            tableError(an, "a data array holds numbers");
            return errorExpr(n);
          }
        const size_t columns = whole ? a.shape[1] : 1, rows = a.elems.size() / columns;
        for (size_t col = 0; col < columns; ++col) {
          source.push_back(intImm(static_cast<int32_t>(rows), n));
          for (size_t row = 0; row < rows; ++row) source.push_back(toReal(a.elems[row * columns + col]));
          lengths.push_back(rows);
          ++M;
        }
      }
      for (size_t k = 1; k < lengths.size(); ++k)
        if (lengths[k] != lengths[0]) {
          tableError(NodeId(args[s + k]), "the data arrays have different lengths (" + std::to_string(lengths[0]) +
                                              " and " + std::to_string(lengths[k]) + ")");
          return errorExpr(n);
        }
      if (M < 2) {
        tableError(NodeId(args[s]), "a data source of arrays has at least one independent and one dependent array");
        return errorExpr(n);
      }
    }
    HExprId control;
    if (next < args.size()) {
      control = expr(NodeId(args[next]), c);
      if (isError(control)) return errorExpr(n);
      if (m_.type(control) != Type::String) {
        tableError(NodeId(args[next]), "the control string is a string");
        return errorExpr(n);
      }
      ++next;
    }
    if (next != args.size()) {
      tableError(NodeId(args[next]), "unexpected argument after the control string");
      return errorExpr(n);
    }
    // A constant control string is checked here (Table 9-30..9-32).
    if (control.valid() && isStringLiteral(control)) {
      std::string text(c_.strings.str(c_.pool.value(InternId(m_.a(control))).s));
      std::string interp = text, sel;
      if (size_t semi = text.find(';'); semi != std::string::npos)
        interp = text.substr(0, semi), sel = text.substr(semi + 1);
      size_t subs = 0, dims = 0;
      std::string bad;
      if (!interp.empty()) {
        size_t start = 0;
        while (bad.empty()) {
          size_t comma = interp.find(',', start);
          std::string sub = interp.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
          ++subs;
          size_t k = 0;
          bool ignore = !sub.empty() && sub[0] == 'I';
          if (!sub.empty() && std::string_view("ID123").find(sub[0]) != std::string_view::npos) ++k;
          if (!ignore) ++dims;
          if (sub.size() > 3) bad = "the sub-string `" + sub + "` has more than 3 characters (LRM 9.21.2)";
          for (size_t j = k; j < sub.size() && bad.empty(); ++j)
            if (std::string_view("CLE").find(sub[j]) == std::string_view::npos || ignore)
              bad = "`" + std::string(1, sub[j]) + "` in `" + sub +
                    "` is no interpolation or extrapolation character (Table 9-30, 9-31)";
          if (sub.size() - k > 2 && bad.empty())
            bad = "the sub-string `" + sub + "` has more than 2 extrapolation characters";
          if (comma == std::string::npos) break;
          start = comma + 1;
        }
        if (bad.empty() && dims != N)
          bad = "the control string has " + std::to_string(dims) + " dimension(s), but " + std::to_string(N) +
                " table input(s) are given";
      }
      long selector = 1;
      if (bad.empty() && !sel.empty()) {
        char* end = nullptr;
        selector = std::strtol(sel.c_str(), &end, 10);
        if (*end != '\0' || selector < 1) bad = "the dependent selector `" + sel + "` is not a column number from 1";
      }
      size_t columns = fileMode ? 0 : M;
      if (fileMode && !fileName.empty()) {  // the file as it is at compile time, if it is there
        std::string dir;
        if (!c_.ts.files.empty()) {
          std::string root = c_.sm.path(c_.ts.files[0]);
          if (size_t slash = root.rfind('/'); slash != std::string::npos) dir = root.substr(0, slash + 1);
        }
        for (const std::string& path : {fileName, dir + fileName}) {
          const auto text = readSource(path);
          if (!text) continue;
          std::istringstream in(*text);
          for (std::string l; columns == 0 && std::getline(in, l);) {
            if (size_t hash = l.find('#'); hash != std::string::npos) l.erase(hash);
            size_t words = 0;
            bool inWord = false;
            for (char ch : l) {
              bool space = ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r';
              if (!space && !inWord) ++words;
              inWord = !space;
            }
            columns = words;
          }
          break;
        }
      }
      size_t leading = subs ? subs : N;
      if (bad.empty() && columns > 0 && leading + static_cast<size_t>(selector) > columns)
        bad = "dependent variable " + std::to_string(selector) + " names no dependent column: the data has " +
              std::to_string(columns) + " column(s)";
      if (!bad.empty()) {
        tableError(NodeId(args[next - 1]), bad);
        return errorExpr(n);
      }
    } else if (!fileMode && N + 1 > M) {
      tableError(NodeId(args[s]),
                 std::to_string(N) + " table input(s) need at least " + std::to_string(N + 1) + " data arrays");
      return errorExpr(n);
    }
    ids.push_back(intImm(fileMode ? 0 : 1, n).v);
    ids.push_back(intImm(static_cast<int32_t>(M), n).v);
    for (HExprId e : inputs) ids.push_back(e.v);
    for (HExprId e : source) ids.push_back(e.v);
    ids.push_back(control.valid() ? control.v
                                  : add(HOp::Const, Type::String, c_.pool.getString(c_.strings.intern("")).v, 0, n).v);
    if (c.mode != Ctx::Analog) {
      c_.diags.report(DiagId::SemaWrongContext, span(n))
          .arg("`$table_model`")
          .arg(c.mode == Ctx::Constant ? "a constant expression" : "a digital process");
      return errorExpr(n);
    }
    uint32_t x = static_cast<uint32_t>(m_.extra.size());
    m_.extra.push_back(static_cast<uint32_t>(ids.size()));
    m_.extra.insert(m_.extra.end(), ids.begin(), ids.end());
    return add(HOp::Call, Type::Real, static_cast<uint32_t>(Builtin::TableModel), x, n);
  }

  // $analog_node_alias(net, "path"), $analog_port_alias(net, "path") (LRM 9.20): the
  // flattener resolves a call it can (src/hier: the net joins the node the path names, the
  // call is 1); anywhere else the path names nothing of the design and the call is 0.
  IdSet aliasedNets_;
  HExprId aliasCall(NodeId n, Builtin b, Ctx& c) {
    std::string_view fname = info(b).spelling;
    std::span<const uint32_t> args = ast_.list(n);
    auto bad = [&](NodeId at, const std::string& why) {
      c_.diags.report(DiagId::SemaWrongContext, span(at))
          .arg("`" + std::string(fname) + "` " + why)
          .arg("this place (LRM 9.20)");
      return errorExpr(n);
    };
    if (args.size() != 2) {
      c_.diags.report(DiagId::SemaArgCount, span(n)).arg(fname).arg("2").arg(static_cast<long long>(args.size()));
      return errorExpr(n);
    }
    if (c.initialTok == 0) return bad(n, "outside an analog initial block");
    if (c.condDepth > 0) return bad(n, "under a condition that is not constant");
    NodeId a0 = unwrap(NodeId(args[0])), a1 = unwrap(NodeId(args[1]));
    if (ast_.kind(a0) != NodeKind::Ident)
      return bad(a0, "with a first argument that is not a net name (no bit or part selects)");
    const Entity* e = scope_.find(sym(ast_.mainToken(a0)));
    if (!e || e->kind != Entity::Net) {
      if (!e)
        unknownName("net", ast_.mainToken(a0));
      else
        return bad(a0, "with a first argument that is not a net");
      return errorExpr(n);
    }
    if (m_.nets[e->index].isPort)
      return bad(a0, "with a port as its first argument (a local net of the module is aliased)");
    HExprId path = expr(a1, c);
    if (isError(path)) return errorExpr(n);
    if (m_.type(path) != Type::String || (!isStringLiteral(path) && m_.op(path) != HOp::ParamRef))
      return bad(a1, "with a path that is neither a string literal nor a string parameter");
    if (isStringLiteral(path)) {  // a reference to a node that is itself aliased here
      std::string_view t = c_.strings.str(c_.pool.value(InternId(m_.a(path))).s);
      if (const Entity* te = scope_.find(c_.strings.intern(t));
          te && te->kind == Entity::Net && aliasedNets_.count(te->index))
        return bad(a1, "naming `" + std::string(t) + "`, a net that is itself aliased");
    }
    aliasedNets_.insert(e->index);
    uint32_t x = static_cast<uint32_t>(m_.extra.size());
    m_.extra.push_back(0);
    return add(HOp::Call, Type::Integer, static_cast<uint32_t>(b), x, n);
  }

  // $simprobe(instance, name [, fallback]) (LRM 9.16): the flattener replaces a call that
  // names an output variable or parameter of a sibling instance; what reaches sema names
  // nothing of the design and is its fallback (an error without one).
  HExprId simprobeCall(NodeId n, Ctx& c) {
    std::span<const uint32_t> args = ast_.list(n);
    if (args.size() < 2 || args.size() > 3) {
      c_.diags.report(DiagId::SemaArgCount, span(n))
          .arg("$simprobe")
          .arg("2 or 3")
          .arg(static_cast<long long>(args.size()));
      return errorExpr(n);
    }
    for (size_t k = 0; k < 2; ++k) {
      HExprId e = expr(NodeId(args[k]), c);
      if (!isError(e) && m_.type(e) != Type::String) {
        c_.diags.report(DiagId::SemaTypeMismatch, span(NodeId(args[k])))
            .arg("a string")
            .arg(aType(m_.type(e)))
            .label(k == 0 ? "the instance name" : "the name of a parameter or output variable");
        return errorExpr(n);
      }
    }
    if (args.size() < 3) {
      c_.diags.report(DiagId::SemaWrongContext, span(n))
          .arg("a `$simprobe` that names no sibling's parameter or output variable and has no fallback")
          .arg("a module (LRM 9.16)");
      return errorExpr(n);
    }
    return toReal(expr(NodeId(args[2]), c));
  }

  // noise_table(vector | file [, name]), noise_table_log (LRM 4.6.4.3, 4.6.4.4): (frequency,
  // power) pairs from an array parameter (or a part-select of one), an assignment pattern,
  // or a file named by a string literal or string parameter. Zero in every large-signal
  // analysis, like the other noise functions.
  HExprId noiseTableCall(NodeId n, Builtin b, Ctx& c) {
    std::string_view fname = info(b).spelling;
    std::span<const uint32_t> args = ast_.list(n);
    auto bad = [&](NodeId at, const std::string& why) {
      c_.diags.report(DiagId::SemaOperatorArgValue, span(at)).arg(fname).arg("the table").arg(why);
      return errorExpr(n);
    };
    if (args.empty() || args.size() > 2) {
      c_.diags.report(DiagId::SemaArgCount, span(n)).arg(fname).arg("1 or 2").arg(static_cast<long long>(args.size()));
      return errorExpr(n);
    }
    NodeId a0 = unwrap(NodeId(args[0]));
    ScratchVec<HExprId> elems;
    bool file = false;
    if (isPattern(a0)) {
      ArrayVal v = arrayValue(a0, c);
      if (!v.ok) return errorExpr(n);
      elems = v.elems;
    } else if (ast_.kind(a0) == NodeKind::RangeSelect && ast_.kind(ast_.lhsNode(a0)) == NodeKind::Ident) {  // tbl[2:7]
      const Entity* e = scope_.find(sym(ast_.mainToken(ast_.lhsNode(a0))));
      if (!e || e->kind != Entity::Param || !m_.params[e->index].isArray() || m_.params[e->index].dims.size() != 1)
        return bad(a0, "must select from a one-dimensional array parameter");
      const HParam& p = m_.params[e->index];
      Ctx cc;
      cc.mode = Ctx::Constant;
      uint32_t bounds = ast_.rhs(a0);
      auto lo = quietConst(expr(ast_.pairFirst(bounds), cc)), hi = quietConst(expr(ast_.pairSecond(bounds), cc));
      if (!lo || !hi || !lo->isNumeric() || !hi->isNumeric()) return bad(a0, "must have constant bounds");
      int64_t l = static_cast<int64_t>(lo->asReal()), r = static_cast<int64_t>(hi->asReal());
      int64_t cl = p.dims[0].cell(l), cr = p.dims[0].cell(r);
      if (cl < 0 || cr < 0) return bad(a0, "must select elements inside the parameter's range");
      for (int64_t k = std::min(cl, cr); k <= std::max(cl, cr); ++k) elems.push_back(p.elems[static_cast<size_t>(k)]);
    } else if (ast_.kind(a0) == NodeKind::Ident && scope_.find(sym(ast_.mainToken(a0))) &&
               scope_.find(sym(ast_.mainToken(a0)))->kind == Entity::Param &&
               m_.params[scope_.find(sym(ast_.mainToken(a0)))->index].isArray()) {
      const std::vector<HExprId>& all = m_.params[scope_.find(sym(ast_.mainToken(a0)))->index].elems;
      elems.assign(all.begin(), all.end());
    } else {
      HExprId f = expr(a0, c);
      if (isError(f)) return errorExpr(n);
      if (m_.type(f) != Type::String || (!isStringLiteral(f) && m_.op(f) != HOp::ParamRef))
        return bad(a0, "must be an array or a file name (a string literal or string parameter)");
      file = true;
      elems.push_back(f);
    }
    if (!file) {
      if (elems.size() < 2 || elems.size() % 2 != 0) return bad(a0, "must hold (frequency, power) pairs");
      ScratchVec<double> freqs;
      for (size_t k = 0; k < elems.size(); k += 2)
        if (auto v = quietConst(elems[k]); v && v->isNumeric()) {
          double fq = v->asReal();
          if (std::find(freqs.begin(), freqs.end(), fq) != freqs.end()) {
            char buf[40];
            std::snprintf(buf, sizeof buf, "%g", fq);
            return bad(a0, std::string("must not list a frequency twice (") + buf + " appears twice)");
          }
          if (b == Builtin::NoiseTableLog && fq <= 0.0)
            return bad(a0, "must have positive frequencies (a logarithmic table)");
          freqs.push_back(fq);
        }
    }
    HExprId name = add(HOp::Const, Type::String, c_.pool.getString(c_.strings.intern("")).v, 0, n);
    if (args.size() == 2) {
      HExprId nm = expr(NodeId(args[1]), c);
      if (!isError(nm) && m_.type(nm) != Type::String) return bad(NodeId(args[1]), "name must be a string");
      if (!isError(nm)) name = nm;
    }
    if (c.mode != Ctx::Analog) {
      c_.diags.report(DiagId::SemaWrongContext, span(n)).arg("`" + std::string(fname) + "`").arg("this context");
      return errorExpr(n);
    }
    if (c.initialTok != 0 && inAnalogInitial(c, span(n), "the small-signal function `" + std::string(fname) + "`"))
      return errorExpr(n);
    // 0 in every large-signal analysis; the call (name, then the file name or the
    // (frequency, power) elements) is a noise generator of the module (AmirDevice::noise).
    uint32_t x = static_cast<uint32_t>(m_.extra.size());
    m_.extra.push_back(static_cast<uint32_t>(elems.size() + 1));
    m_.extra.push_back(name.v);
    for (HExprId e : elems) m_.extra.push_back((file ? e : toReal(e)).v);
    return add(HOp::Call, Type::Real, static_cast<uint32_t>(b), x, n);
  }

  // LRM 9.13.2: the constant arguments of a distribution. A count (degrees of freedom,
  // Erlang's k) is an integer that 32 bits hold, wherever the call is; a mean or count
  // that is not greater than zero is an error where the call surely runs (not in a dead
  // operand, a conditional or a loop: there it fails the run when it does).
  bool randomArgsOk(Builtin b, const ScratchVec<uint32_t>& ids, std::span<const uint32_t> args, const Ctx& c) {
    std::string_view fname = info(b).spelling;
    size_t countArg = SIZE_MAX, meanArg = SIZE_MAX;
    switch (b) {
      case Builtin::RdistExponential:
      case Builtin::RdistPoisson:
      case Builtin::DistExponential:
      case Builtin::DistPoisson: meanArg = 1; break;
      case Builtin::RdistChiSquare:
      case Builtin::RdistT:
      case Builtin::DistChiSquare:
      case Builtin::DistT: countArg = 1; break;
      case Builtin::RdistErlang:
      case Builtin::DistErlang: countArg = 1, meanArg = 2; break;
      default: return true;
    }
    bool sure = !c.dead && c.condDepth == 0 && c.provisional == kNone32 && c.loopTok == 0 && c.eventTok == 0;
    auto value = [&](size_t k) -> std::optional<double> {
      if (k >= ids.size() || !HExprId(ids[k]).valid()) return std::nullopt;
      auto v = quietConst(HExprId(ids[k]));
      if (!v || !v->isNumeric()) return std::nullopt;
      return v->asReal();
    };
    if (auto v = value(countArg)) {
      const char* what = b == Builtin::RdistErlang || b == Builtin::DistErlang ? "k-stage count" : "degrees of freedom";
      if (*v != std::floor(*v) || std::fabs(*v) > 2147483647.0) {
        c_.diags.report(DiagId::SemaOperatorArgValue, span(NodeId(args[countArg])))
            .arg(fname)
            .arg(what)
            .arg("shall be an integer: a fractional or out-of-range count (LRM 9.13.2)");
        return false;
      }
      if (sure && *v <= 0.0) {
        c_.diags.report(DiagId::SemaOperatorArgValue, span(NodeId(args[countArg])))
            .arg(fname)
            .arg(what)
            .arg("shall be greater than zero (LRM 9.13.2)");
        return false;
      }
    }
    if (auto v = value(meanArg); v && sure && *v <= 0.0) {
      c_.diags.report(DiagId::SemaOperatorArgValue, span(NodeId(args[meanArg])))
          .arg(fname)
          .arg("mean")
          .arg("shall be greater than zero (LRM 9.13.2)");
      return false;
    }
    return true;
  }

  // $limit(access, fn, args...) with fn an analog function (LRM 9.17.3): fn(vnew, vold,
  // args...) limits the iterate. The reference runner does not limit (every $limit is the
  // access itself at a converged point, the value fn returns when vnew == vold), so the
  // call is the built-in's with the access alone, once the function is checked: an
  // analog function with an input for vnew, vold and each further argument.
  HExprId limitUserFunction(NodeId n, uint32_t fi, Ctx& c) {
    std::span<const uint32_t> args = ast_.list(n);
    const HFunction& f = m_.functions[fi];
    NodeId fnNode = unwrap(NodeId(args[1]));
    if (c.mode != Ctx::Analog || c.function != kNone32) {
      c_.diags.report(DiagId::SemaWrongContext, span(n))
          .arg("`$limit`")
          .arg(c.function != kNone32 ? "an analog function" : "this context");
      return errorExpr(n);
    }
    if (c.initialTok != 0 && inAnalogInitial(c, span(n), "`$limit`")) return errorExpr(n);
    bool bad = false;
    if (f.args.size() != args.size()) {
      c_.diags.report(DiagId::SemaArgCount, span(fnNode))
          .arg(str(f.name))
          .arg(std::to_string(f.args.size()))
          .arg(static_cast<long long>(args.size()))
          .label(
              "a limiting function takes the new value, the old value and each further argument of `$limit` (LRM "
              "9.17.3)")
          .secondary(DiagSpan::token(ast_.mainToken(f.node)), "function declared here");
      bad = true;
    }
    for (const HFunction::Arg& a : f.args)
      if (a.dir != PortDir::Input && !bad) {
        c_.diags.report(DiagId::SemaWrongContext, span(fnNode))
            .arg("a limiting function with an `output` or `inout` argument")
            .arg("`$limit` (LRM 9.17.3)");
        bad = true;
      }
    HExprId access = builtinArg(Builtin::Limit, 0, NodeId(args[0]), c);
    for (size_t k = 2; k < args.size(); ++k) {
      HExprId e = expr(NodeId(args[k]), c);
      bad = bad || isError(e) || !numeric(e);
    }
    if (bad || isError(access)) return errorExpr(n);
    uint32_t x = static_cast<uint32_t>(m_.extra.size());
    m_.extra.push_back(1);
    m_.extra.push_back(access.v);
    return add(HOp::Call, Type::Real, static_cast<uint32_t>(Builtin::Limit), x, n);
  }

  // $clog2(n) (LRM 9.14, 1364 17.11.1): the argument is an unsigned number of its own width
  // (`$clog2(4'shf)` is 4), and so is one of more than 32 bits, exactly.
  HExprId clog2Call(NodeId n, Ctx& c) {
    const NodeId an(ast_.list(n)[0]);
    const HExprId e = literalAsInt(expr(an, c));
    if (isError(e) || !numeric(e)) return errorExpr(n);
    if (m_.type(e) == Type::Real) {
      c_.diags.report(DiagId::SemaTypeMismatch, span(an))
          .arg("an integer")
          .arg("a real")
          .label("argument 1 of `$clog2` is an integer");
      return errorExpr(n);
    }
    const uint32_t shape = shapeOf(e), width = widthOf(shape);
    if (m_.type(e) == Type::Integer) {
      const HExprId mask = intImm(static_cast<int32_t>(lowMask(width)), n);
      const bool narrow = isSignedShape(shape) && width < 32;
      return call1(Builtin::Clog2, narrow ? add(HOp::BitAnd, Type::Integer, e.v, mask.v, n) : e, Type::Integer, n);
    }
    // A Long: its low and high halves, one call (Builtin::Clog2 of two integers); or the
    // width for a signed value wider than 64 bits whose held bits are negative (its high bits are ones).
    const HExprId u = unsignedBits(e);
    const HExprId low = fold(add(HOp::Cvt, Type::Integer, u.v, 0, n)),
                  high = fold(add(HOp::Cvt, Type::Integer, longOp(HOp::Shr, u, longConst(32, 64, n), n).v, 0, n));
    const uint32_t x = static_cast<uint32_t>(m_.extra.size());
    m_.extra.insert(m_.extra.end(), {2u, low.v, high.v});
    const HExprId bits = add(HOp::Call, Type::Integer, static_cast<uint32_t>(Builtin::Clog2), x, n);
    if (width <= 64 || !isSignedShape(shape)) return bits;
    const HExprId negative =
        add(HOp::Cvt, Type::Integer, add(HOp::CmpLt, Type::Long, u.v, longConst(0, 64, n).v, n).v, 0, n);
    return select(negative, intImm(static_cast<int32_t>(width), n), bits, Type::Integer, n);
  }

  // LRM 4.5.4: `idt(x)` without an initial condition is, in DC, "contained within a negative
  // feedback loop that forces its argument to zero", its value "generally the DC value":
  // an unknown y of the module's equations, `I(idt$k) <+ ddt(V(idt$k)) - x` on an internal
  // net (in DC x = 0 with y free; in time dy/dt = x), and the call is V(idt$k). The
  // contribution is placed before the statement that holds the call (pendingStmts_).
  ScratchVec<uint32_t> pendingStmts_;
  uint32_t idtNets_ = 0;
  HExprId builtinCall(NodeId n, Builtin b, Ctx& c) {
    HExprId r = builtinCallInner(n, b, c);
    if (b != Builtin::Idt || isError(r) || m_.op(r) != HOp::Call || m_.extra[m_.b(r)] != 1 || c.mode != Ctx::Analog ||
        c.function != kNone32 || c.initialTok != 0 || c.dead)
      return r;
    InternId disc;
    if (const HGlobals::Decl* d = g_.findDiscipline(c_.strings.intern("electrical"));
        d && c_.pool.discipline(d->id).continuous)
      disc = d->id;
    for (const HGlobals::Decl& d : g_.disciplines)
      if (!disc.valid() && c_.pool.discipline(d.id).continuous && c_.pool.discipline(d.id).potential.valid() &&
          c_.pool.discipline(d.id).flow.valid())
        disc = d.id;
    if (!disc.valid()) return r;
    HExprId x = HExprId(m_.extra[m_.b(r) + 1]);
    HNet net;
    net.name = c_.strings.intern("idt$" + std::to_string(idtNets_++));
    net.kind = NetKind::Analog;
    net.discipline = disc;
    net.node = n;
    uint32_t y = static_cast<uint32_t>(m_.nets.size());
    m_.nets.push_back(net);
    HExprId vy = add(HOp::Potential, Type::Real, y, kNone32, n);
    HExprId target = add(HOp::Flow, Type::Real, y, kNone32, n);
    HExprId value = add(HOp::Sub, Type::Real,
                        call1(Builtin::Ddt, add(HOp::Potential, Type::Real, y, kNone32, n), Type::Real, n).v, x.v, n);
    directPairs_.push_back(BranchUse{y, kNone32, n});
    addTarget(target);
    pendingStmts_.push_back(addStmt(HStmtKind::Contribute, target.v, value.v, 0, n).v);
    return vy;
  }
  HExprId builtinCallInner(NodeId n, Builtin b, Ctx& c) {
    if (b == Builtin::Limit && ast_.list(n).size() >= 2)
      if (NodeId fn = unwrap(NodeId(ast_.list(n)[1])); ast_.kind(fn) == NodeKind::Ident)
        if (const Entity* e = scope_.find(sym(ast_.mainToken(fn))); e && e->kind == Entity::Function)
          return limitUserFunction(n, e->index, c);
    if (b == Builtin::NoiseTable || b == Builtin::NoiseTableLog) return noiseTableCall(n, b, c);
    if (b == Builtin::Simprobe) return simprobeCall(n, c);
    if (b == Builtin::TableModel) return tableModelCall(n, c);
    if (b == Builtin::AnalogNodeAlias || b == Builtin::AnalogPortAlias) return aliasCall(n, b, c);
    if (b == Builtin::Clog2 && ast_.list(n).size() == 1 && c.mode != Ctx::Digital) return clog2Call(n, c);
    if ((b == Builtin::Xposition || b == Builtin::Yposition || b == Builtin::Angle || b == Builtin::Hflip ||
         b == Builtin::Vflip) &&
        ast_.list(n).empty())
      if (uint32_t gp = geometryParam(info(b).spelling); gp != kNone32)
        return add(HOp::ParamRef, Type::Real, gp, 0, n);  // set by a card through an alias
    const BuiltinInfo& bi = info(b);
    uint32_t tok = ast_.mainToken(n);
    std::span<const uint32_t> args = ast_.list(n);
    // Event functions exist only in the event expression of `@(...)` (LRM 5.10).
    if (bi.cls == BuiltinClass::Event && !c.inEvent) {
      c_.diags.report(DiagId::SemaEventContext, DiagSpan::token(tok))
          .arg(bi.spelling)
          .label("not inside the event expression of an `@(...)`")
          .help("write `@(" + std::string(bi.spelling) + "(...)) statement;`");
      Ctx quiet = c;
      quiet.inEvent = true;
      for (uint32_t a : args) expr(NodeId(a), quiet);
      return errorExpr(n);
    }
    Ctx inner = c;
    inner.inEvent = false;  // the arguments of an event function are ordinary expressions
    ScratchVec<uint32_t> ids;
    bool bad = false;
    const bool operatorCall = bi.cls == BuiltinClass::AnalogOp || bi.cls == BuiltinClass::Event;
    const bool filter = isFilter(b);
    ArrayVal vecs[2];
    bool vecNull[2] = {false, false};
    for (size_t i = 0; i < args.size(); ++i) {
      if (filter && (i == 1 || i == 2)) {  // a coefficient or root vector: an array (LRM 4.5.11, A.8.2)
        ids.push_back(HExprId().v);
        NodeId an = unwrap(NodeId(args[i]));
        if (ast_.kind(an) == NodeKind::EmptyArg) {
          vecNull[i - 1] = true;
          continue;
        }
        if (ast_.kind(an) == NodeKind::Concat || ast_.kind(an) == NodeKind::Replicate) {
          arrayError(an, "a concatenation is not a coefficient vector",
                     "write the vector as an assignment pattern `'{...}`");
          bad = true;
          continue;
        }
        vecs[i - 1] = arrayValue(an, inner);
        vecs[i - 1].arrayType = Type::Error;  // coefficients of any numeric type
        if (!fitArray(vecs[i - 1], Type::Real, {static_cast<uint32_t>(vecs[i - 1].elems.size())}, an,
                      std::string("argument ") + std::to_string(i + 1) + " of `" + std::string(bi.spelling) + "`") ||
            vecs[i - 1].shape.size() != 1) {
          if (vecs[i - 1].ok && vecs[i - 1].shape.size() != 1)
            arrayError(an, "a coefficient vector has one dimension", "not a vector");
          bad = true;
        }
        continue;
      }
      if (operatorCall && ast_.kind(NodeId(args[i])) == NodeKind::EmptyArg) {  // `cross(x, , , , en)`: a null argument
        ids.push_back(HExprId().v);
        continue;
      }
      HExprId e = builtinArg(b, i, NodeId(args[i]), inner);
      bad = bad || isError(e);
      ids.push_back(e.v);
    }
    if (args.size() < bi.minArgs || args.size() > bi.maxArgs) {
      std::string want = bi.minArgs == bi.maxArgs ? std::to_string(bi.minArgs)
                         : bi.maxArgs == 255      ? "at least " + std::to_string(bi.minArgs)
                                                  : std::to_string(bi.minArgs) + " to " + std::to_string(bi.maxArgs);
      c_.diags.report(DiagId::SemaArgCount, span(n))
          .arg(bi.spelling)
          .arg(want)
          .arg(static_cast<long long>(args.size()))
          .label("wrong number of arguments");
      return errorExpr(n);
    }
    if (!bad && !systemFunctionArgsOk(b, ids, args, n, c)) return errorExpr(n);
    if (!bad && operatorCall && !operatorArgsOk(b, ids, args, n)) return errorExpr(n);
    if (!bad && filter && !filterArgsOk(b, ids, args, vecs, vecNull, n)) return errorExpr(n);
    if (!bad && isPureMath(b) && !c.dead && c.mode == Ctx::Analog && !mathDomainOk(b, ids, n)) return errorExpr(n);
    if (!bad && b == Builtin::Transition) applyDefaultTransition(ids, tok, n);
    if (!bad && !randomArgsOk(b, ids, args, c)) return errorExpr(n);
    if (!bad && b == Builtin::RdistUniform && ids.size() >= 3)  // LRM 9.13.2: start below end
      if (auto lo = quietConst(HExprId(ids[1])), hi = quietConst(HExprId(ids[2]));
          lo && hi && lo->isNumeric() && hi->isNumeric() && !(lo->asReal() < hi->asReal())) {
        c_.diags.report(DiagId::SemaOperatorArgValue, span(NodeId(args[1])))
            .arg(bi.spelling)
            .arg("start")
            .arg("shall be smaller than the end value");
        return errorExpr(n);
      }
    if (!bad) {  // LRM 9.13: the type string of $arandom and $rdist_* ("global", "instance") belongs to a paramset
      size_t typeArg = randomTypeArg(b);
      if (typeArg < args.size()) {
        c_.diags.report(DiagId::SemaWrongContext, span(NodeId(args[typeArg])))
            .arg("the type string of `" + std::string(bi.spelling) + "`")
            .arg("a module: it is only allowed within a paramset")
            .label("\"global\" or \"instance\" selects the random sequence of a paramset");
        return errorExpr(n);
      }
    }
    if (b == Builtin::Limexp && c.mode == Ctx::Constant) {  // LRM 4.3.1: limexp keeps state for the solver
      c_.diags.report(DiagId::ConstNotConstant, span(n))
          .arg("`limexp`")
          .label("limexp limits the step of the solver; it is not a constant function")
          .help("write `exp(...)` in a constant expression");
      return errorExpr(n);
    }
    // `parameter real minr = $simparam("minr", 1.0e-3)` (HICUM/L2): a name this simulator
    // does not publish (kPublishedSimParams, sim/device.h) yields its default, a constant (LRM 9.15); a
    // published one is a simulator option, known only when the simulation runs.
    if (b == Builtin::Simparam && c.mode == Ctx::Constant && args.size() == 2 &&
        ast_.kind(unwrap(NodeId(args[0]))) == NodeKind::StringLit) {
      std::string_view lit = text(ast_.mainToken(unwrap(NodeId(args[0]))));
      std::string_view nm = lit.size() >= 2 ? lit.substr(1, lit.size() - 2) : lit;
      if (!isPublishedSimParam(nm)) return expr(unwrap(NodeId(args[1])), c);
    }
    if (!isPureMath(b)) {
      const char* kind = bi.cls == BuiltinClass::AnalogOp ? "analog operator `"
                         : bi.cls == BuiltinClass::Event  ? "event function `"
                         : bi.cls == BuiltinClass::Noise  ? "small-signal function `"
                                                          : "system function `";
      auto what = [&] {
        return std::string(kind) + std::string(bi.spelling) + "`";
      };  // built only for a diagnostic
      if (c.mode == Ctx::Constant) {
        c_.diags.report(DiagId::ConstNotConstant, span(n))
            .arg(what())
            .label("its value is only known during simulation");
        return errorExpr(n);
      }
      if (c.mode == Ctx::Digital) {
        c_.diags.report(DiagId::SemaWrongContext, span(n))
            .arg(what())
            .arg("a digital process")
            .label("only meaningful in an `analog` block");
        return errorExpr(n);
      }
      if ((bi.cls == BuiltinClass::AnalogOp || bi.cls == BuiltinClass::Event || bi.cls == BuiltinClass::Noise) &&
          c.initialTok != 0 && inAnalogInitial(c, DiagSpan::token(tok), what()))
        return errorExpr(n);
      if (c.function != kNone32 && bi.cls != BuiltinClass::SysFunc &&
          bi.cls != BuiltinClass::Impure) {  // LRM 4.7.1, 4.5.15
        c_.diags.report(DiagId::SemaFunctionScope, DiagSpan::token(tok))
            .arg(bi.cls == BuiltinClass::AnalogOp ? "analog operator" : "the function")
            .arg(bi.spelling)
            .label("not allowed in the body of an analog function");
        return errorExpr(n);
      }
      if (bi.cls == BuiltinClass::AnalogOp && b != Builtin::Limit && b != Builtin::Ddx &&
          c.eventTok != 0) {  // LRM 4.5.15
        c_.diags.report(DiagId::SemaStatementContext, DiagSpan::token(tok))
            .arg("analog operator `" + std::string(bi.spelling) + "`")
            .arg("an event-controlled statement")
            .secondary(DiagSpan::token(c.eventTok), "the event control")
            .note("an analog operator keeps state from one time step to the next and must be evaluated at every one")
            .help("evaluate it unconditionally into a variable before the event control");
        return errorExpr(n);
      }
      if (b == Builtin::Absdelta &&
          text(tok) != "absdelta$a2d") {  // LRM 5.10.3.4: digital initial and always blocks only
        c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(tok))
            .arg("event function `absdelta`")
            .arg("an analog block")
            .label("absdelta samples an analog signal for digital code");
        return errorExpr(n);
      }
      if (bi.cls == BuiltinClass::AnalogOp && b != Builtin::Limit && b != Builtin::Ddx && c.condDepth == 0 &&
          c.provisional != kNone32)
        provisionalOps_.push_back(ProvisionalOp{tok, b, c.provisional});  // decided at the end of the module
      if (bi.cls == BuiltinClass::AnalogOp && b != Builtin::Limit && b != Builtin::Ddx && c.condDepth > 0) {
        c_.diags.report(DiagId::SemaAnalogOpInConditional, DiagSpan::token(tok))
            .arg(bi.spelling)
            .label("this operator keeps state between time steps")
            .secondary(DiagSpan::token(c.condTok), "so it must not depend on this condition")
            .note("an analog operator has to be evaluated on every time step, or its internal state is not updated")
            .help("evaluate it unconditionally into a variable, then use the variable inside the `if`");
        return errorExpr(n);
      }
    }
    if (bad) return errorExpr(n);
    // abs, min and max of integers are integers (LRM 4.3.1, table 4-14).
    Type type = builtinReturnsInteger(b) ? Type::Integer : b == Builtin::SimparamStr ? Type::String : Type::Real;
    if (b == Builtin::Abs || b == Builtin::Min || b == Builtin::Max) {
      bool allInt = true;
      for (uint32_t id : ids) allInt = allInt && m_.op(HExprId(id)) == HOp::IntToReal;
      if (allInt) {
        for (uint32_t& id : ids) id = m_.a(HExprId(id));  // undo the conversion
        type = Type::Integer;
      }
    }
    bool zeroTau = false;
    if (filter && isZiFilter(b) && ids.size() > 4 && HExprId(ids[4]).valid())
      if (auto tau = quietConst(HExprId(ids[4])); tau && tau->isNumeric() && tau->asReal() == 0.0) zeroTau = true;
    if (filter) {  // the vectors flattened: x, length, elements..., length, elements..., the rest
      ScratchVec<uint32_t> flat{ids[0]};
      for (int k = 0; k < 2; ++k) {
        flat.push_back(toReal(intImm(static_cast<int32_t>(vecs[k].elems.size()), n)).v);
        for (HExprId e : vecs[k].elems) flat.push_back(e.v);
      }
      flat.insert(flat.end(), ids.begin() + 3, ids.end());
      ids = flat;
    }
    uint32_t x = static_cast<uint32_t>(m_.extra.size());
    m_.extra.push_back(static_cast<uint32_t>(ids.size()));
    m_.extra.insert(m_.extra.end(), ids.begin(), ids.end());
    HExprId call = add(HOp::Call, type, static_cast<uint32_t>(b), x, n);
    if (zeroTau) ziZeroTau_.insert(call.v);
    return call;
  }
  IdSet ziZeroTau_;  // zi_* calls with an explicit transition time of 0

  static bool isFilter(Builtin b) {
    switch (b) {
      case Builtin::LaplaceZp:
      case Builtin::LaplaceZd:
      case Builtin::LaplaceNp:
      case Builtin::LaplaceNd:
      case Builtin::ZiZp:
      case Builtin::ZiZd:
      case Builtin::ZiNp:
      case Builtin::ZiNd: return true;
      default: return false;
    }
  }
  static bool isZiFilter(Builtin b) {
    return b == Builtin::ZiZp || b == Builtin::ZiZd || b == Builtin::ZiNp || b == Builtin::ZiNd;
  }

  // The rules on the vectors and controls of a Laplace or Z filter (LRM 4.5.11, 4.5.12):
  // only a zero vector may be null; a root vector holds (re, im) pairs, and a complex root
  // comes with its conjugate; a denominator is not zero; T > 0, tau >= 0. A rule on a
  // value applies when the value is constant.
  bool filterArgsOk(Builtin b, const ScratchVec<uint32_t>& ids, std::span<const uint32_t> nodes,
                    const ArrayVal (&vecs)[2], const bool (&vecNull)[2], NodeId call) {
    const BuiltinInfo& bi = info(b);
    bool ok = true;
    bool z = isZiFilter(b);
    bool rootsFirst = b == Builtin::LaplaceZp || b == Builtin::LaplaceZd || b == Builtin::ZiZp || b == Builtin::ZiZd;
    bool rootsSecond = b == Builtin::LaplaceZp || b == Builtin::LaplaceNp || b == Builtin::ZiZp || b == Builtin::ZiNp;
    auto where = [&](size_t k) {
      return k < nodes.size() ? span(NodeId(nodes[k])) : span(call);
    };
    auto bad = [&](size_t k, const char* name, std::string what) {
      c_.diags.report(DiagId::SemaOperatorArgValue, where(k)).arg(bi.spelling).arg(name).arg(what);
      ok = false;
    };
    const char* names[2] = {rootsFirst ? "zeros" : "numerator", rootsSecond ? "poles" : "denominator"};
    for (int k = 0; k < 2; ++k) {
      if (vecNull[k]) {
        if (k == 1 || !rootsFirst) {
          c_.diags.report(DiagId::SemaOperatorArgMissing, where(k + 1))
              .arg(bi.spelling)
              .arg(names[k])
              .arg(k == 0 ? ": only a vector of zeros may be null" : "");
          ok = false;
        }
        continue;
      }
      const ScratchVec<HExprId>& el = vecs[k].elems;
      ScratchVec<std::optional<double>> v;
      for (HExprId e : el) {
        auto cv = quietConst(e);
        v.push_back(cv && cv->isNumeric() ? std::optional<double>(cv->asReal()) : std::nullopt);
      }
      bool roots = k == 0 ? rootsFirst : rootsSecond;
      if (roots) {
        if (el.size() % 2 != 0) {
          bad(k + 1, names[k], "must hold (real, imaginary) pairs: it has an odd number of elements");
          continue;
        }
        // Every complex root needs its conjugate among the others.
        ScratchVec<bool> used(el.size() / 2, false);
        for (size_t i = 0; i < el.size() / 2; ++i) {
          if (used[i] || !v[2 * i] || !v[2 * i + 1] || *v[2 * i + 1] == 0.0) continue;
          bool found = false;
          for (size_t j = 0; j < el.size() / 2 && !found; ++j) {
            if (j == i || used[j] || !v[2 * j] || !v[2 * j + 1]) continue;
            double tol = 1e-9 * std::max(1.0, std::fabs(*v[2 * i]) + std::fabs(*v[2 * i + 1]));
            if (std::fabs(*v[2 * j] - *v[2 * i]) <= tol && std::fabs(*v[2 * j + 1] + *v[2 * i + 1]) <= tol)
              found = used[j] = true;
          }
          used[i] = true;
          if (!found)
            bad(k + 1, names[k],
                "has the complex root " + formatReal(*v[2 * i]) + (*v[2 * i + 1] < 0 ? "" : "+") +
                    formatReal(*v[2 * i + 1]) + "j with no conjugate partner");
        }
      } else if (k == 1) {
        bool allZero = !el.empty();
        for (const auto& x : v) allZero = allZero && x && *x == 0.0;
        if (el.empty() || allZero)
          bad(k + 1, names[k], "must not be zero");
        else if (z && v[0] && *v[0] == 0.0)
          bad(k + 1, names[k], "must have a nonzero first coefficient (the output would depend on itself)");
      }
    }
    if (z) {
      auto value = [&](size_t k) -> std::optional<double> {
        if (k >= ids.size() || !HExprId(ids[k]).valid()) return std::nullopt;
        auto cv = quietConst(HExprId(ids[k]));
        return cv && cv->isNumeric() ? std::optional<double>(cv->asReal()) : std::nullopt;
      };
      if (auto T = value(3); T && !(*T > 0.0)) bad(3, "T", "the sampling period of a Z filter shall be positive");
      if (auto tau = value(4); tau && *tau < 0.0) bad(4, "tau", "the transition time shall not be negative");
    }
    return ok;
  }

  // A call is an access-function candidate if its arguments are net/branch names, or if
  // the callee is the access name of any nature (so `V(typo)` reports the typo, not `V`).
  bool looksLikeAccess(NodeId n, Symbol callee) {
    for (const HGlobals::Decl& d : g_.natures)
      if (c_.pool.nature(d.id).access == callee) return true;
    std::span<const uint32_t> args = ast_.list(n);
    if (args.empty()) return false;
    for (uint32_t a : args) {
      if (ast_.kind(NodeId(a)) != NodeKind::Ident) return false;
      const Entity* e = scope_.find(sym(ast_.mainToken(NodeId(a))));
      if (!e || (e->kind != Entity::Net && e->kind != Entity::Branch)) return false;
    }
    return true;
  }

  HExprId accessExpr(NodeId n, Ctx& c) {
    uint32_t tok = ast_.mainToken(n);
    Symbol callee = sym(tok);
    std::span<const uint32_t> args = ast_.list(n);
    if (c.function != kNone32) {  // LRM 4.7.1: no access functions in an analog function
      c_.diags.report(DiagId::SemaFunctionScope, span(n))
          .arg("branch access")
          .arg(text(tok))
          .label("an analog function cannot read or drive the module's nets")
          .help("read the signal in the analog block and pass its value in as an argument");
      return errorExpr(n);
    }
    if (c.initialTok != 0 && inAnalogInitial(c, span(n), "the access function `" + std::string(text(tok)) + "`"))
      return errorExpr(n);
    if (c.mode != Ctx::Analog) {
      if (c.mode == Ctx::Constant)
        c_.diags.report(DiagId::ConstNotConstant, span(n))
            .arg("a branch access")
            .label("its value is only known during simulation");
      else
        c_.diags.report(DiagId::SemaWrongContext, span(n))
            .arg("a branch access")
            .arg("a digital process")
            .label("only meaningful in an `analog` block");
      return errorExpr(n);
    }
    uint32_t pos = kNone32, neg = kNone32, namedBranch = kNone32;
    bool ok = args.size() == 1 || args.size() == 2;
    bool portFlow = false;
    for (size_t i = 0; ok && i < args.size(); ++i) {
      NodeId a(args[i]);
      if (ast_.kind(a) == NodeKind::PortBranch) {  // I(<p>)  (LRM 5.4.3)
        if (args.size() != 1) {
          ok = false;
          break;
        }
        pos = portBranchNet(a);
        if (pos == kNone32) return errorExpr(n);
        portFlow = true;
        continue;
      }
      if (ast_.kind(a) == NodeKind::Index && args.size() == 1 &&
          ast_.kind(unwrap(ast_.lhsNode(a))) != NodeKind::Index) {  // V(br[i]): an element of a branch array
        NodeId base = unwrap(ast_.lhsNode(a));
        const Entity* be = ast_.kind(base) == NodeKind::Ident ? scope_.find(sym(ast_.mainToken(base))) : nullptr;
        if (be && be->kind == Entity::Branch && (be->index & kBranchArrayBit)) {
          uint32_t br = branchElement(a, be->index & ~kBranchArrayBit);
          if (br == kNone32) return errorExpr(n);
          pos = m_.branches[br].pos.v;
          neg = m_.branches[br].neg.v;
          namedBranch = br;
          portFlow = m_.branches[br].port;
          continue;
        }
      }
      if (ast_.kind(a) == NodeKind::Index) {  // V(b[i]): an element of a vector net
        uint32_t net = netElement(a);
        if (net == kNone32) return errorExpr(n);
        (i == 0 ? pos : neg) = net;
        continue;
      }
      // `$root.m.x` in top-level module m (a design without hierarchy): its own net x.
      if (ast_.kind(a) == NodeKind::Member && ast_.kind(ast_.lhsNode(a)) == NodeKind::Member) {
        NodeId mid = ast_.lhsNode(a), root = ast_.lhsNode(mid);
        if (ast_.kind(root) == NodeKind::Ident && c_.ts.kind(ast_.mainToken(root)) == TK::SystemIdentifier &&
            text(ast_.mainToken(root)) == "$root" && sym(ast_.mainToken(mid)) == m_.name) {
          const Entity* e = scope_.find(sym(ast_.mainToken(a)));
          if (e && e->kind == Entity::Net && !buses_.count(sym(ast_.mainToken(a)).v)) {
            (i == 0 ? pos : neg) = e->index;
            continue;
          }
        }
      }
      // A hierarchical name in a connect module no rule inserted (LRM 7.6): the module is no
      // part of the elaborated design, so the name names nothing and the access is never
      // evaluated (0).
      if (ast_.kind(a) == NodeKind::Member && m_.node.valid() && ast_.mainToken(m_.node) > 0 &&
          c_.ts.kind(ast_.mainToken(m_.node) - 1) == TK::KwConnectmodule) {
        return add(HOp::Const, Type::Real, c_.pool.getReal(0.0).v, 0, n);
      }
      if (ast_.kind(a) != NodeKind::Ident) {
        ok = false;
        break;
      }
      uint32_t atok = ast_.mainToken(a);
      if (findBus(sym(atok).v) != buses_.end()) {
        c_.diags.report(DiagId::SemaBadAccessArgs, span(a))
            .arg(text(tok))
            .label("a vector net: name one element, `" + std::string(text(atok)) + "[i]`");
        return errorExpr(n);
      }
      const Entity* e = scope_.find(sym(atok));
      if (!e) {
        unknownName("net or branch", atok);
        return errorExpr(n);
      }
      if (e->kind == Entity::Branch && (e->index & kBranchArrayBit)) {
        c_.diags.report(DiagId::SemaBadAccessArgs, span(a))
            .arg(text(tok))
            .label("a branch array: name one element, `" + std::string(text(atok)) + "[i]`");
        return errorExpr(n);
      }
      if (e->kind == Entity::Branch && args.size() == 1) {
        pos = m_.branches[e->index].pos.v;
        neg = m_.branches[e->index].neg.v;
        namedBranch = e->index;
        portFlow = m_.branches[e->index].port;
      } else if (e->kind == Entity::Net) {
        (i == 0 ? pos : neg) = e->index;
      } else {
        ok = false;
      }
    }
    if (!ok) {
      c_.diags.report(DiagId::SemaBadAccessArgs, span(n)).arg(text(tok)).label("expected a branch, or one or two nets");
      return errorExpr(n);
    }
    // Both ends must be analog nets of one discipline.
    for (uint32_t net : {pos, neg}) {
      if (net == kNone32) continue;
      HNet& hn = m_.nets[net];
      if (hn.kind == NetKind::Analog && hn.discipline.valid()) continue;
      if (defaultDiscipline(hn) && hn.kind == NetKind::Analog && c_.pool.discipline(hn.discipline).continuous) continue;
      if (!hn.reported) {
        auto d = c_.diags.report(DiagId::SemaNetNoDiscipline, span(n));
        d.arg(str(hn.name))
            .label("an access function needs a net with a discipline")
            .secondary(span(hn.node), "net declared here");
        if (hn.kind == NetKind::Wire || hn.kind == NetKind::Reg)
          d.note("it is a digital net; reading it from analog code needs a connect module, which is not implemented");
        else
          d.help("declare it with a discipline, e.g. `electrical " + str(hn.name) +
                 ";` after `include \"disciplines.vams\"");
        hn.reported = true;
      }
      return errorExpr(n);
    }
    InternId disc = m_.nets[pos].discipline;
    if (neg != kNone32 && !compatibleDisciplines(m_.nets[neg].discipline, disc)) {
      c_.diags.report(DiagId::SemaDisciplineMismatch, span(n))
          .arg(str(m_.nets[pos].name))
          .arg(str(m_.nets[neg].name))
          .arg(str(c_.pool.discipline(disc).name))
          .arg(str(c_.pool.discipline(m_.nets[neg].discipline).name))
          .label("no single potential or flow exists between these nets");
      return errorExpr(n);
    }
    InternPool::DisciplineKey dk = c_.pool.discipline(disc);
    Symbol potAccess = dk.potential.valid() ? c_.pool.nature(dk.potential).access : Symbol();
    Symbol flowAccess = dk.flow.valid() ? c_.pool.nature(dk.flow).access : Symbol();
    if (c_.ts.kind(tok) == TK::KwPotential ||
        c_.ts.kind(tok) == TK::KwFlow) {  // potential(b), flow(a, b): the discipline's own (LRM 5.4.1)
      callee = c_.ts.kind(tok) == TK::KwPotential ? potAccess : flowAccess;
      if (!callee.valid()) {
        c_.diags.report(DiagId::SemaNotAccessFunction, DiagSpan::token(tok))
            .arg(text(tok))
            .arg(str(dk.name))
            .label("this discipline has no " + std::string(text(tok)) + " nature");
        return errorExpr(n);
      }
    }
    if (portFlow) {
      if (callee != flowAccess) {
        c_.diags.report(DiagId::SemaNotAccessFunction, DiagSpan::token(tok))
            .arg(text(tok))
            .arg(str(dk.name))
            .label("a port branch is read with the flow access function")
            .help("write `" + str(flowAccess) + "(<" + str(m_.nets[pos].name) + ">)`");
        return errorExpr(n);
      }
      return add(HOp::PortFlow, Type::Real, pos, kNone32, n);
    }
    if (callee == potAccess || callee == flowAccess) {
      if (pos == neg && namedBranch == kNone32) {  // V(n1, n1): an error (LRM 4.4, Table 4-16)
        c_.diags.report(DiagId::SemaBadAccessArgs, span(n))
            .arg(text(tok))
            .label("both arguments are the net `" + str(m_.nets[pos].name) + "`")
            .note("the two nets of a branch are different ones (LRM 4.4)");
        return errorExpr(n);
      }
      if (pos != kNone32 && m_.nets[pos].ground) pos = kNone32;  // the reference node (LRM 3.6.4)
      if (neg != kNone32 && m_.nets[neg].ground) neg = kNone32;
      HExprId access = add(callee == potAccess ? HOp::Potential : HOp::Flow, Type::Real, pos, neg, n);
      if (namedBranch != kNone32) m_.accessBranch.emplace_back(access.v, namedBranch);
      return access;
    }
    std::string has = dk.potential.valid() ? "`" + str(potAccess) + "` (potential)" : "";
    if (dk.flow.valid()) has += (has.empty() ? "`" : " and `") + str(flowAccess) + "` (flow)";
    auto d = c_.diags.report(DiagId::SemaNotAccessFunction, DiagSpan::token(tok));
    d.arg(text(tok)).arg(str(dk.name)).label("not defined by this discipline");
    if (has.empty())
      d.note("discipline `" + str(dk.name) + "` binds no nature, so a net of it has no access function (LRM 3.6.3)");
    else
      d.help("discipline `" + str(dk.name) + "` provides " + has);
    return errorExpr(n);
  }

  // The branch of an access is one of an instance whose terminals its parent connects to ground
  // (the flattener names those with the instance's path): the instance does not write I(gnd, gnd).
  bool tiedToGround(HExprId access) const {
    return std::ranges::any_of(m_.accessBranch, [&](const auto& on) {
      return on.first == access.v && c_.strings.str(m_.branches[on.second].name).contains('.');
    });
  }

  // ---- statements -------------------------------------------------------------------------
  // EXTEND(syntax): checking rules for a new statement node go here.
  HStmtId stmt(NodeId n, Ctx& c) {  // with the statements its expressions need before it (pendingStmts_)
    size_t mark = pendingStmts_.size();
    HStmtId s = stmtInner(n, c);
    if (pendingStmts_.size() == mark) return s;
    ScratchVec<uint32_t> ids(pendingStmts_.begin() + static_cast<std::ptrdiff_t>(mark), pendingStmts_.end());
    pendingStmts_.resize(mark);
    ids.push_back(s.v);
    return blockOf(ids, unwrap(n));
  }
  HStmtId stmtInner(NodeId n, Ctx& c) {
    n = unwrap(n);
    switch (ast_.kind(n)) {
      case NodeKind::Block: {
        // begin [: name] [declarations] statements end. A variable of the block is
        // static like any other; only its name ends with the block (LRM 5.3).
        size_t mark = scopeMark();
        ScratchVec<uint32_t> ids;
        bool named = false;
        Symbol blockName;
        for (uint32_t s : ast_.list(n))
          if (ast_.kind(unwrap(NodeId(s))) == NodeKind::Label)
            named = true, blockName = sym(ast_.mainToken(unwrap(NodeId(s))));
        if (named && c.function != kNone32 &&
            c.mode == Ctx::Analog)  // LRM 4.7.1: an analog function has no named blocks
          c_.diags.report(DiagId::SemaFunctionScope, span(n))
              .arg("a named block")
              .arg(text(ast_.mainToken(n)))
              .label("not allowed in the body of an analog function");
        if (named) jumps_.push_back(JumpTarget{JumpTarget::Block, blockName});
        size_t blockLevel = jumps_.size();
        uint32_t blockFlag = kNone32;
        for (uint32_t s : ast_.list(n)) {
          NodeId child = unwrap(NodeId(s));
          if (ast_.kind(child) == NodeKind::Label) continue;  // a block's name has no effect here
          if (ast_.kind(child) == NodeKind::VarDecl) {
            if (!named && c.mode == Ctx::Analog)  // LRM 5.3, A.6.3: declarations belong to a named block
              c_.diags.report(DiagId::SemaWrongContext, span(child))
                  .arg("a declaration")
                  .arg("an unnamed block")
                  .help("name the block: `begin : name`");
            if (c.mode == Ctx::Analog && c.function == kNone32) blockInitCtx_ = &c;
            blockInits_.clear();
            varDecl(child, mark, c.function);
            blockInitCtx_ = nullptr;
            for (auto [var, init] : blockInits_) ids.push_back(addStmt(HStmtKind::Assign, var, init.v, 0, child).v);
            blockInits_.clear();
            if (named)
              for (uint32_t id : ast_.list(child))
                if (NodeKind k = ast_.kind(NodeId(id)); k == NodeKind::Ident || k == NodeKind::Declarator)
                  if (const Entity* e = scope_.find(sym(ast_.mainToken(NodeId(id)))); e && e->kind == Entity::Var)
                    blockMembers_[{blockName.v, sym(ast_.mainToken(NodeId(id))).v}] = *e;
          } else if (ast_.kind(child) == NodeKind::ParamGroup) {
            if (!named && c.mode == Ctx::Analog)
              c_.diags.report(DiagId::SemaWrongContext, span(child))
                  .arg("a declaration")
                  .arg("an unnamed block")
                  .help("name the block: `begin : name`");
            localParamGroup(child, mark, blockName);
          } else if (ast_.kind(child) == NodeKind::Block && c_.ts.kind(ast_.mainToken(child)) == TK::Semi &&
                     c.mode == Ctx::Analog && c.condDepth == 0 && c.eventTok == 0 && c.loopTok == 0 &&
                     c.function == kNone32) {
            // LRM A.6.4: a null statement is the arm of a conditional or a case item, nothing else
            c_.diags.report(DiagId::ParseNotInLrm, span(child))
                .arg("a null statement (`;`) in a block")
                .label("only an `if` arm or a case item may be empty (A.6.4)");
          } else {
            ids.push_back(stmt(child, c).v);
          }
        }
        leaveScope(mark);
        if (named) {
          blockFlag = jumps_[blockLevel - 1].flag;
          jumps_.resize(blockLevel - 1);
        }
        ids = guardSeq(std::move(ids), n);
        if (named && blockFlag != kNone32) {  // `disable` of this block: reset at its entry
          resolvedFlags_.insert(blockFlag);
          ids.insert(ids.begin(), setFlag(blockFlag, 0, n).v);
        }
        return blockOf(ids, n);
      }
      case NodeKind::While:
      case NodeKind::For:
      case NodeKind::Repeat:
      case NodeKind::Case:
        if (c.mode != Ctx::Analog) {  // EXTEND: loops and case in digital processes are the digital lowering's
          unimplemented(n);
          return addStmt(HStmtKind::Error, 0, 0, 0, n);
        }
        return analogControl(n, c);
      case NodeKind::If:
      case NodeKind::IfElse: {
        IfView v{ast_, n};
        HExprId cond = expr(v.cond(), c);
        if (!isError(cond)) numeric(cond);
        Ctx inner = c;
        conditionedBy(cond, ast_.mainToken(n), inner);
        if (!isError(cond) && callsAnalysis(cond)) inner.analysisTok = ast_.mainToken(n);
        Ctx thenC = inner, elseC = inner;  // the arm a constant condition never takes: no value checks
        if (auto k = quietConst(cond); k && k->isNumeric()) (k->asReal() != 0.0 ? elseC : thenC).dead = true;
        HStmtId thenS = stmt(v.thenStmt(), thenC);
        uint32_t elseS = v.elseStmt().v != 0 ? stmt(v.elseStmt(), elseC).v : kNone32;
        return addStmt(HStmtKind::If, cond.v, thenS.v, elseS, n);
      }
      case NodeKind::Contribution: {
        if (c_.ts.kind(ast_.mainToken(n)) == TK::Colon) return indirectStmt(n, c);
        if (c.mode != Ctx::Analog) {
          c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(ast_.mainToken(n)))
              .arg("a contribution statement (`<+`)")
              .arg("a digital process")
              .label("contributions belong in an `analog` block");
          return addStmt(HStmtKind::Error, 0, 0, 0, n);
        }
        if (c.initialTok != 0 &&
            inAnalogInitial(c, DiagSpan::token(ast_.mainToken(n)), "a contribution statement (`<+`)"))
          return addStmt(HStmtKind::Error, 0, 0, 0, n);
        if (c.eventTok != 0 || c.loopTok != 0) {  // LRM 5.10, 5.9
          bool event = c.eventTok != 0;
          c_.diags.report(DiagId::SemaStatementContext, DiagSpan::token(ast_.mainToken(n)))
              .arg("a contribution statement")
              .arg(event ? "an event-controlled statement" : "a loop whose trip count is only known during simulation")
              .secondary(DiagSpan::token(event ? c.eventTok : c.loopTok), event ? "the event control" : "the loop")
              .help("contribute unconditionally; set a variable in the " +
                    std::string(event ? "event statement" : "loop") + " and contribute that");
          expr(ast_.rhsNode(n), c);
          return addStmt(HStmtKind::Error, 0, 0, 0, n);
        }
        NodeId targetNode = ast_.lhsNode(n);
        HExprId target = errorExpr(targetNode);
        if (ast_.kind(targetNode) == NodeKind::Call && builtinNamed(ast_.mainToken(targetNode)) == kNone32)
          target = accessExpr(targetNode, c);
        else if (ast_.kind(targetNode) != NodeKind::Error)
          c_.diags.report(DiagId::SemaContribTarget, span(targetNode))
              .label("not a branch access")
              .help("to set a variable use `=`; to drive a net write `V(a,b) <+ ...` or `I(a,b) <+ ...`");
        HExprId value = toReal(expr(ast_.rhsNode(n), c));
        if (!isError(target))  // LRM 1.3.4.1: no contribution to an input port of a signal-flow discipline
          for (uint32_t net : {m_.a(target), m_.b(target)}) {
            if (net == kNone32 || net >= m_.nets.size()) continue;
            const HNet& hn = m_.nets[net];
            if (!hn.isPort || hn.dir != PortDir::Input || !hn.discipline.valid()) continue;
            InternPool::DisciplineKey dk = c_.pool.discipline(hn.discipline);
            if (dk.potential.valid() && dk.flow.valid()) continue;
            c_.diags.report(DiagId::SemaContribRule, span(targetNode))
                .arg("`" + str(hn.name) + "` is an input port of signal-flow discipline `" + str(dk.name) +
                     "` (LRM 1.3.4.1)")
                .note("a signal-flow input only reads its value; contribute to an output instead");
            return addStmt(HStmtKind::Error, 0, 0, 0, n);
          }
        if (!isError(target) && (m_.op(target) == HOp::Flow || m_.op(target) == HOp::Potential) &&
            m_.a(target) == kNone32 && m_.b(target) == kNone32 && !tiedToGround(target)) {  // I(gnd, gnd)
          c_.diags.report(DiagId::SemaContribRule, span(targetNode))
              .arg("both of its ends are the reference node (LRM 1.3.1.1)")
              .note("every ground net is the one reference node, so this branch connects it to itself");
          return addStmt(HStmtKind::Error, 0, 0, 0, n);
        }
        if (!isError(target) && m_.op(target) == HOp::PortFlow) {  // LRM 5.4.3: a port branch is only read
          c_.diags.report(DiagId::SemaPortBranch, span(targetNode))
              .arg(str(m_.nets[m_.a(target)].name))
              .arg("the flow through a port is only read, never contributed to")
              .label("a port branch on the left of `<+`");
          return addStmt(HStmtKind::Error, 0, 0, 0, n);
        }
        if (!isError(value) && ziZeroTau_.count(value.v)) {  // LRM 4.5.12
          c_.diags.report(DiagId::SemaStatementContext, span(ast_.rhsNode(n)))
              .arg("a Z filter with a transition time of 0")
              .arg("a contribution statement")
              .note("its output changes abruptly at every sample: it shall not be directly assigned to a branch")
              .help("give a transition time greater than 0, or assign the filter to a variable first");
          return addStmt(HStmtKind::Error, 0, 0, 0, n);
        }
        if (isError(target) || isError(value)) return addStmt(HStmtKind::Error, 0, 0, 0, n);
        if (m_.op(target) == HOp::Flow || m_.op(target) == HOp::Potential) {
          directPairs_.push_back(BranchUse{m_.a(target), m_.b(target), n});
          addTarget(target);
        }
        return addStmt(HStmtKind::Contribute, target.v, value.v, 0, n);
      }
      case NodeKind::Assign:
      case NodeKind::NonBlockingAssign: return assignStmt(n, c);
      case NodeKind::TaskEnable: return taskEnable(n, c);
      case NodeKind::EventStmt: return analogEvent(n, c);
      case NodeKind::EventTrigger: return eventTrigger(n, c);
      case NodeKind::Jump: return jumpStmt(n, c);
      case NodeKind::Disable: return disableStmt(n, c);
      default: unimplemented(n); return addStmt(HStmtKind::Error, 0, 0, 0, n);
    }
  }

  // ---- indirect branch assignments (LRM 5.6.7): `V(out) : V(in) == 0;` --------------------
  struct BranchUse {
    uint32_t pos, neg;
    NodeId node;
  };
  ScratchVec<BranchUse> directPairs_, indirectPairs_;
  bool callsAnalysis(HExprId e) const { return has(e, kAsksAnalysis); }
  bool isProbe(HExprId e) const {
    HOp op = m_.op(e);
    if (op == HOp::Potential || op == HOp::Flow || op == HOp::PortFlow) return true;
    if (op == HOp::IntToReal || op == HOp::Neg) return isProbe(HExprId(m_.a(e)));
    if (op == HOp::Call) {
      Builtin b = static_cast<Builtin>(m_.a(e));
      uint32_t x = m_.b(e);
      return (b == Builtin::Ddt || b == Builtin::Idt || b == Builtin::Idtmod) && m_.extra[x] >= 1 &&
             isProbe(HExprId(m_.extra[x + 1]));
    }
    return false;
  }
  HStmtId indirectStmt(NodeId n, Ctx& c) {
    uint32_t colon = ast_.mainToken(n);
    auto err = [&] {
      return addStmt(HStmtKind::Error, 0, 0, 0, n);
    };
    if (c.initialTok != 0 && inAnalogInitial(c, DiagSpan::token(colon), "an indirect branch assignment")) return err();
    if (c.mode != Ctx::Analog) {
      c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(colon))
          .arg("an indirect branch assignment")
          .arg("a digital process");
      return err();
    }
    if (c.eventTok != 0 || c.loopTok != 0 || c.condDepth > 0 ||
        c.analysisTok != 0) {  // LRM 5.6.7: not conditional, not under analysis()
      uint32_t why = c.eventTok ? c.eventTok : c.loopTok ? c.loopTok : c.condDepth > 0 ? c.condTok : c.analysisTok;
      c_.diags.report(DiagId::SemaStatementContext, DiagSpan::token(colon))
          .arg("an indirect branch assignment")
          .arg(c.eventTok                      ? "an event-controlled statement"
               : c.analysisTok && !c.condDepth ? "a statement conditional on analysis()"
                                               : "a conditionally executed statement")
          .secondary(DiagSpan::token(why), "here")
          .note("an indirect branch assignment is an equation of the system: it holds at every point (LRM 5.6.7)");
      return err();
    }
    NodeId targetNode = ast_.lhsNode(n);
    HExprId target = errorExpr(targetNode);
    if (ast_.kind(targetNode) == NodeKind::Call && builtinNamed(ast_.mainToken(targetNode)) == kNone32)
      target = accessExpr(targetNode, c);
    else
      c_.diags.report(DiagId::SemaContribTarget, span(targetNode)).label("not a branch access");
    if (!isError(target) && m_.op(target) != HOp::Potential && m_.op(target) != HOp::Flow) {
      c_.diags.report(DiagId::SemaContribTarget, span(targetNode))
          .label("an indirect assignment names a branch: `V(a, b)` or `I(a, b)`");
      target = errorExpr(targetNode);
    }
    NodeId eq = unwrap(ast_.rhsNode(n));
    if (ast_.kind(eq) != NodeKind::Binary || c_.ts.kind(ast_.mainToken(eq)) != TK::EqEq) {
      c_.diags.report(DiagId::SemaWrongContext, span(eq))
          .arg("this expression")
          .arg("an indirect branch assignment, which takes an equation `f == g` (LRM 5.6.7)");
      return err();
    }
    HExprId l = expr(ast_.lhsNode(eq), c), r = expr(ast_.rhsNode(eq), c);
    if (isError(l) || isError(r) || isError(target)) return err();
    if (!isProbe(l)) {
      c_.diags.report(DiagId::SemaWrongContext, span(ast_.lhsNode(eq)))
          .arg("this expression")
          .arg("the left side of an indirect assignment's equation (LRM 5.6.7)")
          .label("not a branch probe")
          .help("write a probe such as `V(in)`, or `ddt(V(in))`, on the left of `==`");
      return err();
    }
    l = toReal(l);
    r = toReal(r);
    if (isError(l) || isError(r)) return err();
    HExprId value = add(HOp::Sub, Type::Real, l.v, r.v, n);
    indirectPairs_.push_back(BranchUse{m_.a(target), m_.b(target), n});
    return addStmt(HStmtKind::Contribute, target.v, value.v, 1, n);
  }
  IdSet targetExprs_;       // contribution targets (not reads)
  size_t flowTargets_ = 0;  // ... that are flows
  void addTarget(HExprId e) {
    if (targetExprs_.insert(e.v)) flowTargets_ += m_.op(e) == HOp::Flow;
  }
  // LRM 5.4.2: a probe branch (no contribution) is read for its potential or its flow, not both.
  void checkProbeBranches() {
    // Most modules read no flow: every flow expression is a contribution's target.
    size_t flows = 0;
    for (HOp op : m_.exprs.column<HModule::EOp>()) flows += op == HOp::Flow;
    if (flows == flowTargets_) return;
    ScratchVec<BranchUse> pot, flo;
    for (uint32_t e = 0; e < m_.exprs.size(); ++e) {
      HExprId x(e);
      if ((m_.op(x) != HOp::Potential && m_.op(x) != HOp::Flow) || targetExprs_.count(e)) continue;
      (m_.op(x) == HOp::Potential ? pot : flo).push_back(BranchUse{m_.a(x), m_.b(x), m_.nodeOf(x)});
    }
    if (flo.empty() || pot.empty()) return;
    PairTable contributed(directPairs_.size() + indirectPairs_.size()), potentials(pot.size());
    for (const BranchUse& d : directPairs_) contributed.add(d.pos, d.neg);
    for (const BranchUse& d : indirectPairs_) contributed.add(d.pos, d.neg);
    ScratchVec<NodeId> firstRead;  // per pair of `potentials`
    for (const BranchUse& p : pot)
      if (potentials.add(p.pos, p.neg) == firstRead.size()) firstRead.push_back(p.node);
    for (const BranchUse& f : flo) {
      if (contributed.find(f.pos, f.neg) != PairTable::kNone || (f.pos == kNone32 && f.neg == kNone32)) continue;
      uint32_t both = potentials.find(f.pos, f.neg);
      if (both == PairTable::kNone) continue;
      c_.diags.report(DiagId::SemaWrongContext, span(firstRead[both]))
          .arg("reading the potential of a probe branch whose flow is also read")
          .arg("one module (LRM 5.4.2)")
          .secondary(span(f.node), "its flow")
          .note("a branch without contributions is a potential probe or a flow probe, not both");
      return;
    }
  }
  void checkIndirect() {  // LRM 5.6.7.2: a branch assigned indirectly has no direct contribution
    if (indirectPairs_.empty()) return;
    PairTable indirect(indirectPairs_.size());
    ScratchVec<NodeId> first;  // per pair of `indirect`
    for (const BranchUse& i : indirectPairs_)
      if (indirect.add(i.pos, i.neg) == first.size()) first.push_back(i.node);
    for (const BranchUse& d : directPairs_)
      if (uint32_t both = indirect.find(d.pos, d.neg); both != PairTable::kNone) {
        c_.diags.report(DiagId::SemaContribRule, span(d.node))
            .arg("it is assigned indirectly (LRM 5.6.7.2)")
            .secondary(span(first[both]), "the indirect assignment");
        return;
      }
  }

  // Loops and case statements of an analog block (LRM 5.8.3, 5.9).
  HStmtId analogControl(NodeId n, Ctx& c) {
    switch (ast_.kind(n)) {
      case NodeKind::While: {
        HExprId cond = expr(ast_.lhsNode(n), c);
        if (!isError(cond)) numeric(cond);
        Ctx inner = loopCtx(c, n);
        jumps_.push_back(JumpTarget{JumpTarget::Loop, Symbol()});
        HStmtId body = stmt(ast_.rhsNode(n), inner);
        JumpTarget t = jumps_.back();
        jumps_.pop_back();
        if (isError(cond)) return addStmt(HStmtKind::Error, 0, 0, 0, n);
        ScratchVec<uint32_t> loop = jumpLoop(cond, body, kNone32, t, n);
        return loop.size() == 1 ? HStmtId(loop[0]) : blockOf(loop, n);
      }
      case NodeKind::For: {  // for (init; cond; step) body  ==  init; while (cond) begin body; step; end
        std::span<const uint32_t> parts = ast_.list(n);
        if (parts.size() != 4) return addStmt(HStmtKind::Error, 0, 0, 0, n);
        if (uint32_t g = genvarOf(NodeId(parts[0])); g != kNone32) return genvarLoop(n, g, c);
        HStmtId init = stmt(NodeId(parts[0]), c);
        HExprId cond = expr(NodeId(parts[1]), c);
        if (!isError(cond)) numeric(cond);
        Ctx inner = loopCtx(c, n);
        jumps_.push_back(JumpTarget{JumpTarget::Loop, Symbol()});
        HStmtId body = stmt(NodeId(parts[3]), inner);
        JumpTarget t = jumps_.back();
        jumps_.pop_back();
        HStmtId step = stmt(NodeId(parts[2]), inner);
        if (isError(cond)) return addStmt(HStmtKind::Error, 0, 0, 0, n);
        ScratchVec<uint32_t> loop = jumpLoop(cond, body, step.v, t, n);
        loop.insert(loop.begin(), init.v);
        return blockOf(loop, n);
      }
      case NodeKind::Repeat: {  // repeat (n) body: the count is evaluated once
        HExprId count = toInt(expr(ast_.lhsNode(n), c));
        Ctx inner = loopCtx(c, n);
        jumps_.push_back(JumpTarget{JumpTarget::Loop, Symbol()});
        HStmtId body = stmt(ast_.rhsNode(n), inner);
        JumpTarget t = jumps_.back();
        jumps_.pop_back();
        if (isError(count)) return addStmt(HStmtKind::Error, 0, 0, 0, n);
        uint32_t counter = hiddenVar(Type::Integer, n, c.function);
        HStmtId init = addStmt(HStmtKind::Assign, counter, count.v, 0, n);
        HExprId left = add(HOp::VarRef, Type::Integer, counter, 0, n);
        HExprId cond = add(HOp::CmpGt, Type::Integer, left.v, intImm(0, n).v, n);
        HExprId less =
            add(HOp::Sub, Type::Integer, add(HOp::VarRef, Type::Integer, counter, 0, n).v, intImm(1, n).v, n);
        HStmtId dec = addStmt(HStmtKind::Assign, counter, less.v, 0, n);
        ScratchVec<uint32_t> loop = jumpLoop(cond, body, dec.v, t, n);
        loop.insert(loop.begin(), init.v);
        return blockOf(loop, n);
      }
      default: return caseStmt(n, c);
    }
  }

  HStmtId blockOf(std::initializer_list<uint32_t> ids, NodeId n) { return blockOf(ScratchVec<uint32_t>(ids), n); }
  HStmtId blockOf(const ScratchVec<uint32_t>& ids, NodeId n) {
    uint32_t x = static_cast<uint32_t>(m_.extra.size());
    m_.extra.push_back(static_cast<uint32_t>(ids.size()));
    m_.extra.insert(m_.extra.end(), ids.begin(), ids.end());
    return addStmt(HStmtKind::Block, x, 0, 0, n);
  }
  // ---- jump statements (LRM 5.11) and analog `disable` (LRM 5.3, A.6.4) ----------------
  // A jump sets a hidden flag (an integer the jump assigns 1; `jumpSets_` are those
  // assignments). Every statement that follows one that may set a pending flag, up to the
  // jump's target, runs under `if (!flag)`; a loop also stops on it. A flag is reset where
  // its target starts (a loop before it, `continue` at each iteration, a named block at its
  // entry, `return` at the function's entry) and is resolved (no longer guards anything)
  // once its target is built. Plain HIR: the interpreter and compiled code run the same.
  struct JumpTarget {
    enum Kind : uint8_t { Loop, GenLoop, Block, Function } kind;
    Symbol name;              // Block: its name
    uint32_t brk = kNone32;   // Loop: the flag of `break`
    uint32_t cont = kNone32;  // Loop: the flag of `continue`
    uint32_t flag = kNone32;  // Block: of `disable`; Function: of `return`
  };
  ScratchVec<JumpTarget> jumps_;
  IdSet jumpSets_, resolvedFlags_;
  void pendingJumps(uint32_t s, ScratchVec<uint32_t>& out) const {
    switch (m_.stmts.at<HModule::SKind>(s)) {
      case HStmtKind::Block: {
        uint32_t x = m_.stmts.at<HModule::SA>(s);
        for (uint32_t i = 0; i < m_.extra[x]; ++i) pendingJumps(m_.extra[x + 1 + i], out);
        return;
      }
      case HStmtKind::If:
        pendingJumps(m_.stmts.at<HModule::SB>(s), out);
        if (uint32_t e = m_.stmts.at<HModule::SC>(s); e != kNone32) pendingJumps(e, out);
        return;
      case HStmtKind::While:
      case HStmtKind::Event: pendingJumps(m_.stmts.at<HModule::SB>(s), out); return;
      case HStmtKind::Assign:
        if (jumpSets_.count(s)) {
          uint32_t v = m_.stmts.at<HModule::SA>(s);
          if (!resolvedFlags_.count(v) && std::find(out.begin(), out.end(), v) == out.end()) out.push_back(v);
        }
        return;
      default: return;
    }
  }
  HExprId anyFlag(const ScratchVec<uint32_t>& flags, NodeId n) {
    HExprId any;
    for (uint32_t f : flags) {
      HExprId r = add(HOp::VarRef, Type::Integer, f, 0, n);
      any = any.valid() ? add(HOp::LogOr, Type::Integer, any.v, r.v, n) : r;
    }
    return any;
  }
  // The statements of a sequence, each after one that may jump guarded by the flags.
  ScratchVec<uint32_t> guardSeq(ScratchVec<uint32_t> ids, NodeId n, uint32_t exclude = kNone32) {
    if (jumpSets_.empty()) return ids;
    for (size_t i = 0; i + 1 < ids.size(); ++i) {
      ScratchVec<uint32_t> p;
      pendingJumps(ids[i], p);
      std::erase(p, exclude);
      if (p.empty()) continue;
      ScratchVec<uint32_t> rest =
          guardSeq(ScratchVec<uint32_t>(ids.begin() + static_cast<ptrdiff_t>(i) + 1, ids.end()), n, exclude);
      HExprId notAny = add(HOp::LogNot, Type::Integer, anyFlag(p, n).v, 0, n);
      ids.resize(i + 1);
      ids.push_back(addStmt(HStmtKind::If, notAny.v, blockOf(rest, n).v, kNone32, n).v);
      break;
    }
    return ids;
  }
  HStmtId setFlag(uint32_t flag, int32_t v, NodeId n) {
    HStmtId s = addStmt(HStmtKind::Assign, flag, intImm(v, n).v, 0, n);
    if (v) jumpSets_.insert(s.v);
    return s;
  }
  // A loop: `while (cond) body` (`step` runs after body unless a break, also after a
  // continue). Returns the statements: the flag resets and the loop.
  ScratchVec<uint32_t> jumpLoop(HExprId cond, HStmtId body, uint32_t step, const JumpTarget& t, NodeId n) {
    ScratchVec<uint32_t> inner;
    if (t.cont != kNone32) inner.push_back(setFlag(t.cont, 0, n).v);
    inner.push_back(body.v);
    if (step != kNone32) inner.push_back(step);
    inner = guardSeq(inner, n, t.cont);
    if (t.brk != kNone32) resolvedFlags_.insert(t.brk);
    if (t.cont != kNone32) resolvedFlags_.insert(t.cont);
    ScratchVec<uint32_t> p;
    pendingJumps(body.v, p);
    if (t.brk != kNone32) p.push_back(t.brk);
    if (!p.empty())
      cond = add(HOp::LogAnd, Type::Integer, add(HOp::LogNot, Type::Integer, anyFlag(p, n).v, 0, n).v, cond.v, n);
    ScratchVec<uint32_t> out;
    if (t.brk != kNone32) out.push_back(setFlag(t.brk, 0, n).v);
    out.push_back(addStmt(HStmtKind::While, cond.v, inner.size() == 1 ? inner[0] : blockOf(inner, n).v, 0, n).v);
    return out;
  }
  HStmtId jumpStmt(NodeId n, Ctx& c) {
    uint32_t tok = ast_.mainToken(n);
    std::string_view w = text(tok);
    auto err = [&] {
      return addStmt(HStmtKind::Error, 0, 0, 0, n);
    };
    if (c.mode != Ctx::Analog) {
      c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(tok))
          .arg("a `" + std::string(w) + "` statement")
          .arg("a digital process");
      return err();
    }
    if (w == "return") {
      if (c.function == kNone32 || jumps_.empty() || jumps_.front().kind != JumpTarget::Function) {
        c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(tok))
            .arg("a `return` statement")
            .arg("an analog block")
            .note("`return` ends an analog function (LRM 5.11)");
        if (ast_.lhs(n)) expr(ast_.lhsNode(n), c);
        return err();
      }
      const HFunction& f = m_.functions[c.function];
      if (!ast_.lhs(n)) {
        c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(tok))
            .arg("a `return` without a value")
            .arg("analog function `" + str(f.name) + "`")
            .note(
                "in a function returning a value, the return statement shall have an expression of the correct type "
                "(LRM 5.11)");
        return err();
      }
      HExprId v = expr(ast_.lhsNode(n), c);
      if (isError(v)) return err();
      if (f.type == Type::String ? m_.type(v) != Type::String : m_.type(v) == Type::String) {
        c_.diags.report(DiagId::SemaTypeMismatch, span(ast_.lhsNode(n)))
            .arg(aType(f.type))
            .arg(aType(m_.type(v)))
            .label("the value `return` gives analog function `" + str(f.name) + "`");
        return err();
      }
      v = toType(v, f.type);
      if (isError(v) || f.result == kNone32) return err();
      JumpTarget& t = jumps_.front();
      if (t.flag == kNone32) t.flag = hiddenVar(Type::Integer, n, c.function);
      return blockOf({addStmt(HStmtKind::Assign, f.result, v.v, 0, n).v, setFlag(t.flag, 1, n).v}, n);
    }
    // break / continue: the innermost loop (LRM 5.11), which shall not be an analog for
    JumpTarget* loop = nullptr;
    for (size_t i = jumps_.size(); i-- > 0;)
      if (jumps_[i].kind == JumpTarget::Loop || jumps_[i].kind == JumpTarget::GenLoop) {
        loop = &jumps_[i];
        break;
      }
    if (!loop) {
      c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(tok))
          .arg("a `" + std::string(w) + "` statement")
          .arg("code outside a loop")
          .note("the continue and break statements can only be used in a loop (LRM 5.11)");
      return err();
    }
    if (loop->kind == JumpTarget::GenLoop) {
      c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(tok))
          .arg("a `" + std::string(w) + "` statement")
          .arg("an analog for loop (a loop over a genvar)")
          .note("the continue and break statements cannot be used inside an analog for loop (LRM 5.11)");
      return err();
    }
    uint32_t& flag = w == "break" ? loop->brk : loop->cont;
    if (flag == kNone32) flag = hiddenVar(Type::Integer, n, c.function);
    return setFlag(flag, 1, n);
  }
  HStmtId disableStmt(NodeId n, Ctx& c) {
    uint32_t tok = ast_.mainToken(n);
    auto err = [&] {
      return addStmt(HStmtKind::Error, 0, 0, 0, n);
    };
    if (c.mode != Ctx::Analog) {
      unimplemented(n);
      return err();
    }
    if (c.eventTok == 0) {  // LRM A.6.4: disable is an analog_event_statement only
      c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(tok))
          .arg("a `disable` statement")
          .arg("an analog statement that is not event-controlled")
          .note(
              "in analog behaviour `disable` is only an event-controlled statement: `@(event) disable name;` (LRM "
              "A.6.4)");
      return err();
    }
    NodeId target = unwrap(ast_.lhsNode(n));
    Symbol name = ast_.kind(target) == NodeKind::Ident ? sym(ast_.mainToken(target)) : Symbol();
    for (size_t i = jumps_.size(); name.valid() && i-- > 0;)
      if (jumps_[i].kind == JumpTarget::Block && jumps_[i].name == name) {
        if (jumps_[i].flag == kNone32) jumps_[i].flag = hiddenVar(Type::Integer, n, c.function);
        return setFlag(jumps_[i].flag, 1, n);
      }
    c_.diags.report(DiagId::SemaWrongContext, span(target))
        .arg("`disable` of something that names no enclosing named block")
        .arg("analog behaviour")
        .note("`disable` names a named block (`begin : name`) that contains it (LRM 5.3, IEEE 1364-2005 10.3)");
    return err();
  }

  // The body of a loop runs a number of times only known at run time: it is conditional
  // code as far as analog operators and event controls are concerned (LRM 5.8.1).
  Ctx loopCtx(const Ctx& c, NodeId n) {
    Ctx inner = c;
    ++inner.condDepth;
    inner.condTok = ast_.mainToken(n);
    inner.loopTok = ast_.mainToken(n);
    return inner;
  }
  // a == b for two expressions of any type (a case item against its selector).
  HExprId equal(HExprId a, HExprId b, NodeId n) {
    if (isError(a) || isError(b)) return errorExpr(n);
    if (m_.type(a) == Type::String || m_.type(b) == Type::String) {
      if (m_.type(a) != m_.type(b)) {
        c_.diags.report(DiagId::SemaTypeMismatch, span(m_.nodeOf(b))).arg(aType(m_.type(a))).arg(aType(m_.type(b)));
        return errorExpr(n);
      }
      return add(HOp::CmpEq, Type::Integer, a.v, b.v, n);
    }
    if (!numeric(a) || !numeric(b)) return errorExpr(n);
    if (integral(a) && integral(b)) return compared(HOp::CmpEq, a, b, n);
    a = toReal(a);
    b = toReal(b);
    return add(HOp::CmpEq, Type::Integer, a.v, b.v, n);
  }
  // The digits of a `casez` (z, ?) or `casex` (also x) label that match anything: `care` has the
  // bits that are compared, `value` theirs. False if there are none, or if `casez` compares an x.
  bool wildcardLabel(NodeId n, bool casex, uint64_t& care, uint64_t& value) {
    uint32_t width = 0;
    bool isSigned = false, xz = false;
    uint64_t a = 0, b = 0;  // planes: 1 or x; x or z
    if (!literalPlanes(n, width, isSigned, a, b, xz) || !xz || (!casex && (a & b) != 0)) return false;
    care = ~b;  // the bits beyond the width are 0 and compared
    value = a & care;
    return true;
  }
  // case (selector) e1, e2: s1  ...  default: sN endcase (LRM 5.8.3): the items are
  // compared in the order given and the first match runs. It becomes: the selector
  // into a temporary, then a chain of `if`s.
  HStmtId caseStmt(NodeId n, Ctx& c) {
    std::span<const uint32_t> parts = ast_.list(n);
    auto err = [&] {
      return addStmt(HStmtKind::Error, 0, 0, 0, n);
    };
    const uint32_t caseTok = ast_.mainToken(n);
    const TK caseKind = c_.ts.kind(caseTok);
    if (caseKind != TK::KwCase && c_.language == Language::VerilogA) {  // LRM C.7
      c_.diags.report(DiagId::ParseNotInLanguage, DiagSpan::token(caseTok))
          .arg("`" + std::string(text(caseTok)) + "`")
          .arg("Verilog-A")
          .label("write `case` (LRM C.7)");
      return err();
    }
    if ((caseKind != TK::KwCase && c_.language != Language::VerilogAMS) ||
        parts.empty()) {  // casex, casez: Verilog-AMS (Annex C)
      unimplemented(n);
      return err();
    }
    if (c_.language == Language::VerilogAMS && fourStateCase(parts, caseKind)) return planesCase(n, caseKind, c);
    HExprId selector = expr(NodeId(parts[0]), c);
    bool bad = isError(selector);
    const uint32_t temp = hiddenVar(bad ? Type::Real : m_.type(selector), n, c.function);
    auto selected = [&] {  // the selector, as wide as it was written
      const HExprId e = add(HOp::VarRef, m_.vars[temp].type, temp, 0, n);
      return integral(selector) && isSized(selector) ? withShape(e, shapeOf(selector)) : e;
    };
    // The arms run if the selector and the labels before them say so (LRM 4.5.15).
    Ctx arms = c;
    conditionedBy(selector, caseTok, arms);
    struct Arm {
      HExprId cond;
      NodeId body;
    };
    ScratchVec<Arm> matches;
    NodeId fallback;
    for (uint32_t it : parts.subspan(1)) {
      const NodeId item = unwrap(NodeId(it));
      if (ast_.kind(item) == NodeKind::CaseDefault) {
        if (fallback.valid()) {  // LRM 5.8.3: at most one default
          c_.diags.report(DiagId::SemaCaseDefault, span(item)).label("a second `default`");
          bad = true;
        }
        fallback = ast_.lhsNode(item);
        continue;
      }
      if (ast_.kind(item) != NodeKind::CaseItem) continue;
      std::span<const uint32_t> labels = ast_.list(item);
      HExprId cond;
      for (size_t k = 0; k + 1 < labels.size(); ++k) {
        const NodeId label(labels[k]);
        uint64_t care = 0, value = 0;
        HExprId match;
        if (caseKind != TK::KwCase &&
            wildcardLabel(label, caseKind == TK::KwCasex, care, value)) {  // IEEE 1364-2005 9.5.1
          if (!bad && !integral(selector)) {
            c_.diags.report(DiagId::SemaTypeMismatch, span(NodeId(parts[0])))
                .arg("an integer")
                .arg(aType(m_.type(selector)))
                .label("the selector of a casex/casez with don't-care labels");
            bad = true;
          }
          if (bad) continue;
          match = m_.type(selector) == Type::Integer && value >> 32 != 0
                      ? intImm(0, n)
                      : planeOp(TK::EqEq, planeOp(TK::Amp, selected(), maskConst(care, selector, n), label),
                                maskConst(value, selector, n), label);
        } else {
          const HExprId e = expr(label, c);
          match = bad ? errorExpr(n) : equal(selected(), e, label);
          bad = bad || isError(match);
          if (!isError(e) && !isConstant(e)) conditionedBy(e, caseTok, arms);
        }
        if (!isError(match)) cond = cond.valid() ? add(HOp::LogOr, Type::Integer, cond.v, match.v, label) : match;
      }
      if (!labels.empty()) matches.push_back(Arm{cond, NodeId(labels.back())});
    }
    // From the last one: each `if` is the `else` of the one before.
    ScratchVec<HStmtId> bodies;
    for (const Arm& arm : matches) bodies.push_back(stmt(arm.body, arms));
    uint32_t chain = fallback.valid() ? stmt(fallback, arms).v : kNone32;
    if (bad) return err();
    for (size_t i = matches.size(); i-- > 0;)
      if (matches[i].cond.valid()) chain = addStmt(HStmtKind::If, matches[i].cond.v, bodies[i].v, chain, n).v;
    const HStmtId assign = addStmt(HStmtKind::Assign, temp, selector.v, 0, n);
    return chain == kNone32 ? blockOf({assign.v}, n) : blockOf({assign.v, chain}, n);
  }
  // A bit pattern as an operand of the type of `like`.
  HExprId maskConst(uint64_t bits, HExprId like, NodeId n) {
    return m_.type(like) == Type::Long ? longConst(static_cast<int64_t>(bits), 64, n)
                                       : intImm(static_cast<int32_t>(static_cast<uint32_t>(bits)), n);
  }

  // ---- analog event control (LRM 5.10) -----------------------------------------------------
  // `@(initial_step or cross(V(a), +1)) statement`: the statement runs when one of the
  // events occurs. The event expression becomes the integer condition of the statement.
  HStmtId analogEvent(NodeId n, Ctx& c) {
    uint32_t atTok = ast_.mainToken(n);
    auto err = [&] {
      return addStmt(HStmtKind::Error, 0, 0, 0, n);
    };
    bool bad = false;
    if (c.mode != Ctx::Analog) {
      c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(atTok))
          .arg("an analog event control")
          .arg("a digital process")
          .label("this `@(...)` is in digital code");
      bad = true;
    }
    if (c.function != kNone32) {  // LRM 5.2.1: no event control in an analog function
      c_.diags.report(DiagId::SemaFunctionScope, DiagSpan::token(atTok))
          .arg("an event control")
          .arg("@")
          .label("not allowed in the body of an analog function");
      bad = true;
    }
    if (c.initialTok != 0 && inAnalogInitial(c, DiagSpan::token(atTok), "an event control statement")) bad = true;
    if (c.eventTok != 0) {  // LRM 5.10: event control statements do not nest
      c_.diags.report(DiagId::SemaEventNested, DiagSpan::token(atTok))
          .label("this event control is inside another one")
          .secondary(DiagSpan::token(c.eventTok), "the enclosing event control");
      bad = true;
    }
    if (c.condDepth > 0) {  // LRM 5.10.3: the event functions keep state, like analog operators
      c_.diags.report(DiagId::SemaEventConditional, DiagSpan::token(atTok))
          .label("this event control is executed conditionally")
          .secondary(DiagSpan::token(c.condTok), "under this condition")
          .note("cross, above and timer watch a signal over time; they must be evaluated at every point");
      bad = true;
    }
    Ctx ec = c;
    ec.inEvent = true;
    HExprId cond;
    NodeId control = ast_.lhsNode(n);
    if (ast_.kind(control) != NodeKind::EventControl || ast_.list(control).empty()) {  // `@*`: not an analog event
      if (ast_.kind(control) != NodeKind::Error)
        c_.diags.report(DiagId::SemaEventExpr, span(control)).label("not an analog event");
      bad = true;
    }
    for (uint32_t en :
         ast_.kind(control) == NodeKind::EventControl ? ast_.list(control) : std::span<const uint32_t>()) {
      NodeId node(en);
      if (ast_.kind(node) == NodeKind::EventExpr) {
        TK edge = c_.ts.kind(ast_.mainToken(node));
        if (edge == TK::KwDriverUpdate) {  // LRM 9.22.5: a digital event of a connect module
          c_.diags.report(DiagId::SemaEventExpr, span(node))
              .label(
                  "`driver_update` is a digital event control of a connect module, not an analog event (LRM 9.22.5)");
          bad = true;
          continue;
        }
        if (edge == TK::KwPosedge || edge == TK::KwNegedge) {  // LRM 5.10.1: edges belong to digital signals
          c_.diags.report(DiagId::SemaEventExpr, span(node))
              .label("`posedge` and `negedge` name the edge of a digital signal")
              .help(
                  "an analog event is `initial_step`, `final_step`, `cross(...)`, `above(...)` or `timer(...)`, "
                  "combined with `or`");
          bad = true;
          continue;
        }
        node = ast_.lhsNode(node);
      }
      if (const Entity* named = ast_.kind(node) == NodeKind::Ident ? scope_.find(sym(ast_.mainToken(node))) : nullptr;
          named && named->kind == Entity::Event) {
        HExprId e = add(HOp::VarRef, Type::Integer, namedEvents_[named->index], 0, node);
        cond = cond.valid() ? add(HOp::LogOr, Type::Integer, cond.v, e.v, node) : e;
        continue;
      }
      HExprId e = expr(node, ec);
      if (isError(e)) {
        bad = true;
        continue;
      }
      if (m_.op(e) != HOp::Call || info(static_cast<Builtin>(m_.a(e))).cls != BuiltinClass::Event) {  // LRM 5.10
        c_.diags.report(DiagId::SemaEventExpr, span(node))
            .label("not an analog event")
            .help(
                "an analog event is `initial_step`, `final_step`, `cross(...)`, `above(...)` or `timer(...)`, combined "
                "with `or`");
        bad = true;
        continue;
      }
      cond = cond.valid() ? add(HOp::LogOr, Type::Integer, cond.v, e.v, node) : e;
    }
    Ctx inner = c;
    inner.eventTok = atTok;
    HStmtId body = stmt(ast_.rhsNode(n), inner);
    if (bad || !cond.valid()) return err();
    return addStmt(HStmtKind::Event, cond.v, body.v, 0, n);
  }

  // ---- system tasks (language-neutral: analog blocks and digital processes alike) --------
  // EXTEND(systask): checks of a new system task's arguments go here.
  HStmtId taskEnable(NodeId n, Ctx& c) {
    NodeId call = ast_.lhsNode(n);
    auto err = [&] {
      return addStmt(HStmtKind::Error, 0, 0, 0, n);
    };
    if (ast_.kind(call) != NodeKind::Call) return err();
    uint32_t tok = ast_.mainToken(call);
    std::string_view name = text(tok);
    std::span<const uint32_t> argNodes = ast_.list(call);
    uint32_t found = c_.ts.kind(tok) == TK::SystemIdentifier ? findSysTask(name) : kNone32;
    if (uint32_t fn = found == kNone32 ? findBuiltin(name) : kNone32;
        fn != kNone32 && kBuiltins[fn].cls == BuiltinClass::Impure && (kBuiltins[fn].langs & langBit(c_.language))) {
      Builtin b = static_cast<Builtin>(fn);
      if (b != Builtin::SFormat && b != Builtin::SWrite) {  // a function called for its effect: the result is dropped
        HExprId value = builtinCall(call, b, c);
        if (isError(value)) return err();
        return addStmt(HStmtKind::Assign, hiddenVar(m_.type(value), n, c.function), value.v, 0, n);
      }
      // $sformat(target, format, args...) / $swrite(target, args...): the text a display
      // task would print is assigned to the string variable `target` (LRM 9.5.3).
      if (argNodes.empty()) {
        c_.diags.report(DiagId::SemaArgCount, span(call))
            .arg(name)
            .arg("at least 1")
            .arg(0LL)
            .label("the string variable to write is missing");
        return err();
      }
      NodeId targetNode = unwrap(NodeId(argNodes[0]));
      HExprId target = expr(targetNode, c);
      if (!isError(target) && m_.op(target) != HOp::VarRef) {
        c_.diags.report(DiagId::SemaAssignTarget, span(targetNode))
            .arg("expression")
            .arg(text(ast_.mainToken(targetNode)))
            .label(std::string("`") + std::string(name) + "` writes into a string variable");
        target = errorExpr(targetNode);
      } else if (!isError(target) && m_.type(target) != Type::String) {
        c_.diags.report(DiagId::SemaTypeMismatch, span(targetNode))
            .arg("a string variable")
            .arg(aType(m_.type(target)) + " variable")
            .label(std::string("`") + std::string(name) + "` writes text here");
        target = errorExpr(targetNode);
      }
      ScratchVec<uint32_t> ids;
      bool bad = isError(target);
      for (size_t i = 1; i < argNodes.size(); ++i) {
        NodeId an = unwrap(NodeId(argNodes[i]));
        HExprId e = ast_.kind(an) == NodeKind::EmptyArg ? HExprId() : displayed(expr(an, c));
        bad = bad || (e.valid() && isError(e));
        ids.push_back(e.v);
      }
      if (b == Builtin::SFormat &&
          (ids.empty() || !HExprId(ids[0]).valid() || (!bad && m_.type(HExprId(ids[0])) != Type::String))) {
        if (!bad)
          c_.diags.report(DiagId::SemaTypeMismatch, span(call))
              .arg("a format string")
              .arg("something else")
              .label("the second argument of `$sformat` is its format string");
        bad = true;
      }
      if (bad || !checkDisplayArgs(ids, b == Builtin::SFormat)) return err();
      uint32_t x = static_cast<uint32_t>(m_.extra.size());
      m_.extra.push_back(static_cast<uint32_t>(ids.size()));
      m_.extra.insert(m_.extra.end(), ids.begin(), ids.end());
      HExprId text = add(HOp::Call, Type::String, fn, x, n);
      return addStmt(HStmtKind::Assign, m_.a(target), text.v, 0, n);
    }
    if (c_.ts.kind(tok) == TK::SystemIdentifier && c.mode == Ctx::Analog)  // VPI hook: Verilog-AMS 12.32
      if (auto u = vpi::findAnalogSystf(name)) {
        ScratchVec<uint32_t> outs;
        HExprId value = userSystf(call, *u, c, true, &outs);
        if (isError(value)) return err();
        ScratchVec<uint32_t> ids{addStmt(HStmtKind::Assign, hiddenVar(Type::Real, n, c.function), value.v, 0, n).v};
        ids.insert(ids.end(), outs.begin(), outs.end());
        uint32_t x = static_cast<uint32_t>(m_.extra.size());
        m_.extra.push_back(static_cast<uint32_t>(ids.size()));
        m_.extra.insert(m_.extra.end(), ids.begin(), ids.end());
        return addStmt(HStmtKind::Block, x, 0, 0, n);
      }
    if (found == kNone32 && c_.ts.kind(tok) == TK::SystemIdentifier && c.mode == Ctx::Analog &&
        !standardSystfName(name)) {
      if (isError(unregisteredSystf(call, c, true))) return err();
      uint32_t x = static_cast<uint32_t>(m_.extra.size());
      m_.extra.push_back(0);
      return addStmt(HStmtKind::Block, x, 0, 0, n);  // nothing runs
    }
    if (found == kNone32 && c_.ts.kind(tok) == TK::Identifier &&
        c.mode == Ctx::Analog) {  // A.6.4: analog statements enable system tasks only
      c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(tok))
          .arg("an enable of the user task `" + std::string(name) + "`")
          .arg("an analog block")
          .label("an analog statement enables only system tasks (LRM A.6.4, A.6.9)");
      for (uint32_t a : argNodes) expr(NodeId(a), c);
      return err();
    }
    if (found == kNone32) {
      auto d = c_.diags.report(DiagId::SemaUnknownSysTask, DiagSpan::token(tok));
      d.arg(name).label("not a system task this compiler knows");
      std::vector<std::string_view> names;
      for (const SysTaskInfo& ti : kSysTasks) names.push_back(ti.spelling);
      std::string guess = closest(name, names);
      if (!guess.empty()) d.help("did you mean `" + guess + "`?");
      for (uint32_t a : argNodes) expr(NodeId(a), c);  // still check the arguments
      return err();
    }
    if (static_cast<SysTask>(found) == SysTask::Stop && c.initialTok != 0 &&
        inAnalogInitial(c, DiagSpan::token(tok), "`$stop`"))
      return err();  // LRM 9.7.2
    SysTask task = static_cast<SysTask>(found);
    const SysTaskInfo& ti = info(task);
    // LRM 9.2: the tables say which tasks exist in the analog and in the digital context.
    bool analogContext = c.mode == Ctx::Analog;
    if ((ti.context == SysTaskContext::Digital && analogContext) ||
        (ti.context == SysTaskContext::Analog && !analogContext)) {
      auto d = c_.diags.report(DiagId::SemaSysTaskContext, DiagSpan::token(tok));
      d.arg(name)
          .arg(analogContext ? "the analog context" : "the digital context")
          .label(analogContext ? "this task exists only in digital processes"
                               : "this task exists only in analog blocks");
      if (ti.kind == SysTaskKind::Display && ti.radix != 'd')
        d.help(std::string("print the value with a `%") + ti.radix + "` conversion of `" +
               std::string(name.substr(0, name.size() - 1)) + "` instead");
      for (uint32_t a : argNodes) expr(NodeId(a), c);
      return err();
    }
    ScratchVec<uint32_t> ids;
    bool bad = false;
    for (uint32_t a : argNodes) {
      NodeId an = unwrap(NodeId(a));
      HExprId e = ast_.kind(an) == NodeKind::EmptyArg ? HExprId() : displayed(expr(an, c));  // `,,`: a null argument
      bad = bad || (e.valid() && isError(e));
      ids.push_back(e.v);
    }
    if (argNodes.size() < ti.minArgs || argNodes.size() > ti.maxArgs) {
      std::string want = ti.minArgs == ti.maxArgs ? std::to_string(ti.minArgs)
                         : ti.maxArgs == 255      ? "at least " + std::to_string(ti.minArgs)
                                                  : std::to_string(ti.minArgs) + " to " + std::to_string(ti.maxArgs);
      c_.diags.report(DiagId::SemaArgCount, span(call))
          .arg(name)
          .arg(want)
          .arg(static_cast<long long>(argNodes.size()))
          .label("wrong number of arguments");
      return err();
    }
    if (bad) return err();
    if (ti.kind == SysTaskKind::Display || ti.kind == SysTaskKind::Severity || ti.kind == SysTaskKind::FileDisplay) {
      // $fatal's first argument is its finish number and a file task's its descriptor: not something printed.
      size_t first = (task == SysTask::Fatal && !ids.empty() && HExprId(ids[0]).valid() &&
                      m_.type(HExprId(ids[0])) != Type::String) ||
                             ti.kind == SysTaskKind::FileDisplay
                         ? 1
                         : 0;
      if (ti.kind == SysTaskKind::FileDisplay && (!HExprId(ids[0]).valid() || !numeric(HExprId(ids[0])))) return err();
      if (ti.kind == SysTaskKind::FileDisplay &&
          m_.type(HExprId(ids[0])) == Type::Real) {  // LRM 9.5.2: a descriptor is an integer
        c_.diags.report(DiagId::SemaTypeMismatch, span(NodeId(argNodes[0])))
            .arg("an integer file descriptor")
            .arg("a real")
            .label("a real is not a descriptor");
        return err();
      }
      if (task == SysTask::Fatal && first == 1)  // LRM 9.7.3, Syntax 9-7: finish_number ::= 0 | 1 | 2
        if (auto v = quietConst(HExprId(ids[0]));
            v && v->isNumeric() && v->asReal() != 0.0 && v->asReal() != 1.0 && v->asReal() != 2.0) {
          c_.diags.report(DiagId::SemaOperatorArgValue, span(NodeId(argNodes[0])))
              .arg(name)
              .arg("finish_number")
              .arg("must be 0, 1 or 2");
          return err();
        }
      if (!checkDisplayArgs(std::span<const uint32_t>(ids).subspan(first), false)) return err();
    } else {
      for (uint32_t id : ids)
        if (!HExprId(id).valid() || !numeric(HExprId(id))) return err();
      if (ti.kind == SysTaskKind::FileControl && !ids.empty() && m_.type(HExprId(ids[0])) == Type::Real) {
        c_.diags.report(DiagId::SemaTypeMismatch, span(NodeId(argNodes[0])))
            .arg("an integer file descriptor")
            .arg("a real")
            .label("a real is not a descriptor");
        return err();
      }
      // LRM 9.17.1, 9.17.2: $discontinuity(degree) takes a constant integer degree >= 0
      // (-1 for a discontinuity of the step); $bound_step a non-negative step.
      if ((task == SysTask::Discontinuity || task == SysTask::BoundStep) && !ids.empty()) {
        HExprId a(ids[0]);
        auto v = quietConst(a);
        if (task == SysTask::Discontinuity && (!isConstant(a) || !v)) {
          c_.diags.report(DiagId::SemaOperatorArgConstant, span(NodeId(argNodes[0]))).arg(name).arg("degree");
          return err();
        }
        if (v && v->isNumeric()) {
          double d = v->asReal();
          if (task == SysTask::Discontinuity && (d < -1.0 || d != std::trunc(d) || d > 2147483647.0)) {
            c_.diags.report(DiagId::SemaOperatorArgValue, span(NodeId(argNodes[0])))
                .arg(name)
                .arg("degree")
                .arg("must be an integer from -1 up");
            return err();
          }
          if (task == SysTask::BoundStep && d < 0.0) {
            c_.diags.report(DiagId::SemaOperatorArgValue, span(NodeId(argNodes[0])))
                .arg(name)
                .arg("max_step")
                .arg("must be non-negative");
            return err();
          }
        }
      }
    }
    uint32_t x = static_cast<uint32_t>(m_.extra.size());
    m_.extra.push_back(static_cast<uint32_t>(ids.size()));
    m_.extra.insert(m_.extra.end(), ids.begin(), ids.end());
    if ((task == SysTask::Monitor || task == SysTask::Fmonitor) && c.mode == Ctx::Analog && c.function == kNone32) {
      // LRM 9.4.1: the statement arms the monitor; its check runs at the end of every
      // evaluation from then on (appended to the analog block, see runModule).
      uint32_t flag = hiddenVar(Type::Integer, n, kNone32);
      monitors_.push_back(Monitor{task, x, flag, n});
      return addStmt(HStmtKind::Assign, flag, intImm(1, n).v, 0, n);
    }
    return addStmt(HStmtKind::SysTask, static_cast<uint32_t>(task), x, c.initialTok != 0 ? 1 : 0, n);
  }

  struct Monitor {
    SysTask task;
    uint32_t args, flag;
    NodeId node;
  };
  ScratchVec<Monitor> monitors_;
  // The hidden seed variables of calls whose seed is a parameter expression: assigned in
  // an `analog initial` of their own, before every analog block.
  struct SeedInit {
    uint32_t var, value;
    NodeId node;
  };
  ScratchVec<SeedInit> seedInits_;
  void insertSeedInits() {
    if (seedInits_.empty()) return;
    NodeId n = seedInits_[0].node;
    ScratchVec<uint32_t> ids;
    for (const SeedInit& si : seedInits_) ids.push_back(addStmt(HStmtKind::Assign, si.var, si.value, 0, si.node).v);
    uint32_t x = static_cast<uint32_t>(m_.extra.size());
    m_.extra.push_back(0);
    HExprId first = add(HOp::Call, Type::Integer, static_cast<uint32_t>(Builtin::AnalogInitial), x, n);
    HProcess p;
    p.kind = ProcessKind::Analog;
    p.node = n;
    for (const HProcess& q : m_.processes)  // a process names its block
      if (q.kind == ProcessKind::Analog) {
        p.node = q.node;
        break;
      }
    p.body = addStmt(HStmtKind::If, first.v, blockOf(ids, n).v, kNone32, n);
    m_.processes.insert(m_.processes.begin(), std::move(p));
    seedInits_.clear();
  }

  void appendMonitorChecks() {
    if (monitors_.empty()) return;
    for (size_t k = m_.processes.size(); k-- > 0;) {
      HProcess& p = m_.processes[k];
      if (p.kind != ProcessKind::Analog || c_.ts.kind(ast_.mainToken(p.node) + 1) == TK::KwInitial) continue;
      ScratchVec<uint32_t> ids{p.body.v};
      for (const Monitor& mo : monitors_) {
        HExprId armed = add(HOp::VarRef, Type::Integer, mo.flag, 0, mo.node);
        HStmtId emit = addStmt(HStmtKind::SysTask, static_cast<uint32_t>(mo.task), mo.args, 2, mo.node);
        ids.push_back(addStmt(HStmtKind::If, armed.v, emit.v, kNone32, mo.node).v);
      }
      p.body = blockOf(ids, p.node);
      break;
    }
    monitors_.clear();
  }
  bool isStringLiteral(HExprId e) const { return e.valid() && m_.op(e) == HOp::Const && m_.type(e) == Type::String; }
  std::string_view literalText(HExprId e) const { return c_.strings.str(c_.pool.value(InternId(m_.a(e))).s); }

  // An argument of a display task: an unsigned number of 32 bits as the Long that holds it.
  HExprId displayed(HExprId e) {
    if (isError(e) || m_.type(e) != Type::Integer || shapeOf(e) != 32) return e;
    return notNegative(e) ? e : norm(heldBits(e), 32);
  }

  // The argument list of a display task (LRM 9.4.1, 9.4.3): every string literal that no
  // conversion consumed is a format string for the arguments after it. With
  // `onlyFirstIsFormat` ($sformat, LRM 9.5.3) args[0] is the one format string.
  // Checked here: every conversion has an argument, of a type it can display, and the
  // specification itself is well formed. Returns false if something was reported.
  bool checkDisplayArgs(std::span<const uint32_t> args, bool onlyFirstIsFormat) {
    bool ok = true;
    for (size_t i = 0; i < args.size();) {
      HExprId a(args[i]);
      bool format = a.valid() && isStringLiteral(a) && (!onlyFirstIsFormat || i == 0);
      ++i;
      if (!format) continue;
      std::string_view fmt = literalText(a);
      DiagSpan where = span(m_.nodeOf(a));
      for (const FormatSpec& spec : parseFormat(fmt)) {
        std::string written(fmt.substr(spec.begin, spec.end - spec.begin));
        if (spec.conversion == '%' && written != "%%") {  // LRM 9.4.2, 1364 17.1.1.1
          c_.diags.report(DiagId::SemaFormatSpec, where)
              .arg(written)
              .arg("`%%` prints one `%` and takes no flag, width or precision")
              .label("in this format string");
          ok = false;
          continue;
        }
        if (spec.width > kMaxFieldWidth || spec.precision > kMaxFieldWidth) {
          c_.diags.report(DiagId::SemaFormatSpec, where)
              .arg(written)
              .arg("a field is at most " + std::to_string(kMaxFieldWidth) + " characters wide")
              .label("in this format string");
          ok = false;
        }
        if (!spec.consumes()) continue;
        if (i >= args.size()) {  // LRM 9.4.3: "a corresponding expression argument shall be supplied after the string"
          c_.diags.report(DiagId::SemaFormatMissingArg, where)
              .arg(written)
              .label("this format string has more conversions than arguments after it")
              .note("every conversion except `%m`, `%l` and `%%` displays one argument");
          return false;
        }
        HExprId operand(args[i++]);
        if (!operand.valid() || isError(operand)) continue;
        Type t = m_.type(operand);
        const char* need = nullptr;
        if (spec.isReal() && t == Type::String)
          need = "a number";
        else if (spec.conversion == 'c' && t == Type::String)
          need = "an integer character code";
        else if (spec.conversion == 's' && t == Type::Real)
          need = "a string";

        if (need) {  // LRM 9.4.3
          c_.diags.report(DiagId::SemaFormatType, span(m_.nodeOf(operand)))
              .arg(written)
              .arg(need)
              .arg(aType(t))
              .label("this argument")
              .secondary(where, "is displayed by `" + written + "` of this format string");
          ok = false;
        }
      }
    }
    return ok;
  }

  // var = array value: every element is computed first (into temporaries when there is
  // more than one, so `x = '{x[1], x[0]}` swaps), then stored.
  HStmtId arrayAssign(uint32_t var, const ArrayVal& a, Ctx& c, NodeId n) {
    const HVar v = m_.vars[var];
    ScratchVec<uint32_t> ids;
    ScratchVec<HExprId> values = a.elems;
    if (values.size() > 1)
      for (HExprId& e : values) {
        if (m_.op(e) == HOp::Const || m_.op(e) == HOp::IntImm || m_.op(e) == HOp::ParamRef) continue;
        uint32_t t = hiddenVar(v.type, n, c.function);
        ids.push_back(addStmt(HStmtKind::Assign, t, e.v, 0, n).v);
        e = add(HOp::VarRef, v.type, t, 0, n);
      }
    for (uint32_t k = 0; k < values.size(); ++k)
      ids.push_back(addStmt(HStmtKind::AssignIndex, var, values[k].v, cellIndexExpr(v, k, n).v, n).v);
    uint32_t x = static_cast<uint32_t>(m_.extra.size());
    m_.extra.push_back(static_cast<uint32_t>(ids.size()));
    m_.extra.insert(m_.extra.end(), ids.begin(), ids.end());
    return addStmt(HStmtKind::Block, x, 0, 0, n);
  }

  HStmtId assignStmt(NodeId n, Ctx& c) {
    bool nonBlocking = ast_.kind(n) == NodeKind::NonBlockingAssign;
    NodeId targetNode = unwrap(ast_.lhsNode(n));
    auto err = [&] {
      return addStmt(HStmtKind::Error, 0, 0, 0, n);
    };
    // A whole array variable takes an array value, element by element (LRM 5.7).
    if (!nonBlocking && ast_.kind(targetNode) == NodeKind::Ident && c.mode != Ctx::Digital)
      if (const Entity* e = scope_.find(sym(ast_.mainToken(targetNode)));
          e && e->kind == Entity::Var && m_.vars[e->index].isArray) {
        if (c.function != kNone32 && m_.vars[e->index].function != c.function) {  // LRM 4.7.1
          c_.diags.report(DiagId::SemaFunctionScope, DiagSpan::token(ast_.mainToken(targetNode)))
              .arg("variable")
              .arg(text(ast_.mainToken(targetNode)))
              .label("declared in the module, outside the function");
          return err();
        }
        ArrayVal a = arrayValue(ast_.rhsNode(n), c);
        const HVar v = m_.vars[e->index];
        if (!fitArray(a, v.type, shapeOf(v.dims), ast_.rhsNode(n), "array `" + str(v.name) + "`")) return err();
        return arrayAssign(e->index, a, c, n);
      }
    // A slice of a multi-dimensional array variable takes an array value (LRM 5.7).
    if (!nonBlocking && ast_.kind(targetNode) == NodeKind::Index && c.mode != Ctx::Digital) {
      ScratchVec<NodeId> idx;
      NodeId base = indexChain(targetNode, idx);
      if (const Entity* e = ast_.kind(base) == NodeKind::Ident ? scope_.find(sym(ast_.mainToken(base))) : nullptr;
          e && e->kind == Entity::Var && m_.vars[e->index].isArray && idx.size() < m_.vars[e->index].dims.size()) {
        if (c.function != kNone32 && m_.vars[e->index].function != c.function) {  // LRM 4.7.1
          c_.diags.report(DiagId::SemaFunctionScope, DiagSpan::token(ast_.mainToken(base)))
              .arg("variable")
              .arg(text(ast_.mainToken(base)))
              .label("declared in the module, outside the function");
          return err();
        }
        ScratchVec<HExprId> cells;
        ScratchVec<uint32_t> shape;
        if (!sliceCells(targetNode, e->index, idx, c, cells, shape)) return err();
        ArrayVal a = arrayValue(ast_.rhsNode(n), c);
        const HVar v = m_.vars[e->index];
        if (!fitArray(a, v.type, shape, ast_.rhsNode(n), "the slice of array `" + str(v.name) + "`")) return err();
        // The value first, then the stores: `m[1] = m[0]` reads before it writes.
        ScratchVec<uint32_t> ids;
        ScratchVec<uint32_t> temps;
        for (size_t k = 0; k < a.elems.size(); ++k) {
          uint32_t t = hiddenVar(v.type, n, c.function);
          temps.push_back(t);
          ids.push_back(addStmt(HStmtKind::Assign, t, a.elems[k].v, 0, n).v);
        }
        for (size_t k = 0; k < cells.size(); ++k)
          ids.push_back(
              addStmt(HStmtKind::AssignIndex, e->index, add(HOp::VarRef, v.type, temps[k], 0, n).v, cells[k].v, n).v);
        uint32_t x = static_cast<uint32_t>(m_.extra.size());
        m_.extra.push_back(static_cast<uint32_t>(ids.size()));
        m_.extra.insert(m_.extra.end(), ids.begin(), ids.end());
        return addStmt(HStmtKind::Block, x, 0, 0, n);
      }
    }
    Ctx valueCtx = c;
    if (const NodeKind k = ast_.kind(unwrap(ast_.rhsNode(n)));
        k == NodeKind::Concat || k == NodeKind::Replicate) {  // an integer variable takes the low 32 bits
      ScratchVec<NodeId> idx;
      const NodeId base = indexChain(targetNode, idx);
      const Entity* e = ast_.kind(base) == NodeKind::Ident ? scope_.find(sym(ast_.mainToken(base))) : nullptr;
      valueCtx.lowBits = e && e->kind == Entity::Var && m_.vars[e->index].type == Type::Integer;
    }
    HExprId value = expr(ast_.rhsNode(n), valueCtx);
    if (nonBlocking && c.mode != Ctx::Digital) {
      c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(ast_.mainToken(n)))
          .arg("a non-blocking assignment (`<=`)")
          .arg("an analog block")
          .label("analog code assigns with `=`");
      return err();
    }
    if (ast_.kind(targetNode) == NodeKind::Index && !nonBlocking) {  // x[i] = value, x[i][j] = value
      ScratchVec<NodeId> idx;
      NodeId base = indexChain(targetNode, idx);
      const Entity* e = ast_.kind(base) == NodeKind::Ident ? scope_.find(sym(ast_.mainToken(base))) : nullptr;
      if (e && e->kind == Entity::Var && m_.vars[e->index].isArray) {
        if (c.function != kNone32 && m_.vars[e->index].function != c.function) {  // LRM 4.7.1
          c_.diags.report(DiagId::SemaFunctionScope, DiagSpan::token(ast_.mainToken(base)))
              .arg("variable")
              .arg(text(ast_.mainToken(base)))
              .label("declared in the module, outside the function");
          return err();
        }
        if (idx.size() < m_.vars[e->index].dims.size() &&
            m_.vars[e->index].dims.size() > 1) {  // a slice takes an array value (LRM 5.7)
          if (!isError(value)) {
            arrayError(ast_.rhsNode(n),
                       "`" + str(m_.vars[e->index].name) + "` with " + std::to_string(idx.size()) +
                           " index(es) is a slice of the array",
                       "an array value is expected here");
          }
          return err();
        }
        HExprId index = varElement(targetNode, e->index, idx, c);
        value = toType(value, m_.vars[e->index].type);
        return isError(value) || isError(index) ? err()
                                                : addStmt(HStmtKind::AssignIndex, e->index, value.v, index.v, n);
      }
      if (e && e->kind == Entity::Var && m_.vars[e->index].type != Type::Integer) {
        arrayError(targetNode, "`" + str(m_.vars[e->index].name) + "` is not an array",
                   "a scalar variable has no elements");
        return err();
      }
      if (e && e->kind == Entity::Var && idx.size() == 1 &&
          !(c.function != kNone32 && m_.vars[e->index].function != c.function)) {
        // A bit of an integer (LRM A.6.2; 1364 5.2.1: one outside its range is no bit): the variable
        // with that bit cleared, and set where the value's bit is.
        const HExprId at = requireInt(expr(idx[0], c));
        value = toInt(value);
        if (isError(at) || isError(value)) return err();
        const uint32_t kept = hiddenVar(Type::Integer, n, c.function);  // the index is evaluated once
        const HExprId mask = derivedBinary(TK::Shl, intImm(1, n), add(HOp::VarRef, Type::Integer, kept, 0, n), n),
                      old = add(HOp::VarRef, Type::Integer, e->index, 0, n);
        const HExprId others =
            add(HOp::BitAnd, Type::Integer, old.v, add(HOp::BitNot, Type::Integer, mask.v, 0, n).v, n);
        value = add(
            HOp::BitOr, Type::Integer, others.v,
            select(add(HOp::BitAnd, Type::Integer, value.v, intImm(1, n).v, n), mask, intImm(0, n), Type::Integer, n).v,
            n);
        if (c.mode == Ctx::Analog) noteAssign(kept, at), noteAssign(e->index, value);
        ScratchVec<uint32_t> both{addStmt(HStmtKind::Assign, kept, at.v, 0, n).v,
                                  addStmt(HStmtKind::Assign, e->index, value.v, 0, n).v};
        return blockOf(both, n);
      }
      c_.diags.report(DiagId::SemaAssignTarget, span(targetNode))
          .arg("expression")
          .arg(text(ast_.mainToken(targetNode)))
          .label("not assignable: a variable, an element of an array or a bit of an integer is (LRM A.6.2)");
      return err();
    }
    if (ast_.kind(targetNode) != NodeKind::Ident) {
      if (ast_.kind(targetNode) != NodeKind::Error)
        c_.diags.report(DiagId::SemaAssignTarget, span(targetNode))
            .arg("expression")
            .arg(text(ast_.mainToken(targetNode)))
            .label("not assignable")
            .help("to drive a branch use a contribution: `V(a,b) <+ ...`");
      return err();
    }
    uint32_t tok = ast_.mainToken(targetNode);
    const Entity* e = scope_.find(sym(tok));
    if (!e) {
      unknownName("variable", tok);
      return err();
    }
    if (e->kind == Entity::Var && !nonBlocking) {
      if (c.function != kNone32 && m_.vars[e->index].function != c.function) {  // LRM 4.7.1
        c_.diags.report(DiagId::SemaFunctionScope, DiagSpan::token(tok))
            .arg("variable")
            .arg(text(tok))
            .label("declared in the module, outside the function");
        return err();
      }
      value = toType(value, m_.vars[e->index].type);
      if (c.mode == Ctx::Analog) noteAssign(e->index, value);
      return isError(value) ? err() : addStmt(HStmtKind::Assign, e->index, value.v, 0, n);
    }
    if (e->kind == Entity::Net && c.mode == Ctx::Digital) {
      const HNet& net = m_.nets[e->index];
      if (net.kind != NetKind::Reg) {
        c_.diags.report(DiagId::SemaDigitalTarget, DiagSpan::token(tok))
            .arg("procedural")
            .arg(text(tok))
            .arg(net.kind == NetKind::Analog ? "analog net" : "wire")
            .label("assigned inside a process")
            .secondary(span(net.node), "declared here")
            .help("declare it with `reg " + str(net.name) + ";`");
        return err();
      }
      value = toInt(value);
      return isError(value)
                 ? err()
                 : addStmt(nonBlocking ? HStmtKind::SignalAssignNB : HStmtKind::SignalAssign, e->index, value.v, 0, n);
    }
    if (e->kind == Entity::Genvar) {  // LRM 3.5
      c_.diags.report(DiagId::SemaGenvar, DiagSpan::token(tok))
          .arg(text(tok))
          .arg("it is only assigned by the header of the `for` loop that it controls")
          .label("assigned here");
      return err();
    }
    auto d = c_.diags.report(DiagId::SemaAssignTarget, DiagSpan::token(tok));
    d.arg(kindName(e->kind))
        .arg(text(tok))
        .label("cannot be assigned")
        .secondary(DiagSpan::token(e->tok), std::string("declared as a ") + kindName(e->kind) + " here");
    if (e->kind == Entity::Param) d.help("parameters are constants; declare a `real` variable for the computed value");
    if (e->kind == Entity::Net)
      d.help("nets are driven with contributions: " + accessHelp(m_.nets[e->index]) + " followed by `<+`");
    return err();
  }

  // The port net of a port branch `<p>` (kNone32 after a diagnostic).
  uint32_t portBranchNet(NodeId pb) {
    uint32_t tok = ast_.mainToken(pb);
    if (ast_.lhs(pb) != 0) {  // `<p[i]>`: the port branch of one bit of a vector port
      uint32_t net = netElementAt(tok, ast_.lhsNode(pb), pb);
      if (net == kNone32) return kNone32;
      if (!m_.nets[net].isPort) {
        c_.diags.report(DiagId::SemaPortBranch, span(pb))
            .arg(text(tok))
            .arg("`" + std::string(text(tok)) + "` is not a port of this module")
            .label("a port branch names a port");
        return kNone32;
      }
      return net;
    }
    const Entity* e = scope_.find(sym(tok));
    if (!e) {
      unknownName("port", tok);
      return kNone32;
    }
    if (e->kind != Entity::Net || !m_.nets[e->index].isPort) {
      c_.diags.report(DiagId::SemaPortBranch, span(pb))
          .arg(text(tok))
          .arg("`" + std::string(text(tok)) + "` is not a port of this module")
          .label("a port branch names a port")
          .note("`<p>` is the branch through which flow enters the module at port p (LRM 5.4.3)");
      return kNone32;
    }
    return e->index;
  }
  // An element `b[i]` of a vector net, with a constant index (kNone32 after a diagnostic).
  // Element `index` of the vector net named by token `tok` (kNone32 after a diagnostic).
  uint32_t netElementAt(uint32_t tok, NodeId in, NodeId where) {
    auto it = findBus(sym(tok).v);
    if (it == buses_.end()) {
      if (!scope_.find(sym(tok)))
        unknownName("net", tok);
      else
        c_.diags.report(DiagId::SemaBadAccessArgs, span(where)).arg(text(tok)).label("only a vector net has elements");
      return kNone32;
    }
    Ctx cc;
    cc.mode = Ctx::Constant;
    HExprId e = toInt(expr(in, cc));
    ConstValue v;
    if (!constValue(e, v)) return kNone32;
    int64_t cell = it->second.dim.cell(v.i);
    if (cell < 0) {
      c_.diags.report(DiagId::SemaArrayValue, span(in))
          .arg("index " + std::to_string(v.i) + " is outside vector net `" + std::string(text(tok)) + "` [" +
               std::to_string(it->second.dim.left) + ":" + std::to_string(it->second.dim.right) + "]")
          .label("outside the vector");
      return kNone32;
    }
    return it->second.nets[static_cast<size_t>(cell)];
  }
  uint32_t netElement(NodeId ix) {
    NodeId base = unwrap(ast_.lhsNode(ix));
    auto it = ast_.kind(base) == NodeKind::Ident ? findBus(sym(ast_.mainToken(base)).v) : buses_.end();
    if (it == buses_.end()) {
      if (ast_.kind(base) == NodeKind::Ident && !scope_.find(sym(ast_.mainToken(base))))
        unknownName("net", ast_.mainToken(base));
      else
        c_.diags.report(DiagId::SemaBadAccessArgs, span(ix))
            .arg(text(ast_.mainToken(base)))
            .label("only a vector net has elements");
      return kNone32;
    }
    Ctx cc;
    cc.mode = Ctx::Constant;
    NodeId in = ast_.rhsNode(ix);
    if (ast_.kind(unwrap(ast_.lhsNode(ix))) == NodeKind::Index) {
      c_.diags.report(DiagId::SemaBadAccessArgs, span(ix))
          .arg(text(ast_.mainToken(base)))
          .label("a vector net has one dimension");
      return kNone32;
    }
    HExprId e = toInt(expr(in, cc));
    ConstValue v;
    if (!constValue(e, v)) return kNone32;
    const Bus& bus = it->second;
    int64_t cell = bus.dim.cell(v.i);
    if (cell < 0) {
      c_.diags.report(DiagId::SemaArrayValue, span(in))
          .arg("index " + std::to_string(v.i) + " is outside vector net `" + std::string(text(ast_.mainToken(base))) +
               "` [" + std::to_string(bus.dim.left) + ":" + std::to_string(bus.dim.right) + "]")
          .label("outside the vector");
      return kNone32;
    }
    return bus.nets[static_cast<size_t>(cell)];
  }

  // ---- branch declarations (LRM 3.12, A.2.1.3, A.2.3) ----
  // A branch over a vector terminal (a vector net or a part of one) is a vector branch, one
  // scalar branch per element, indexed from 0 unless a range is given (3.12); with a scalar
  // terminal the scalar end is shared. A branch array `b[l:r]` over scalar terminals is
  // r-l+1 branches over the one pair. The elements are made when they are first named
  // (`V(b[i])`), as branches `b[i]`.
  static constexpr uint32_t kBranchArrayBit = 0x8000'0000u;
  struct BranchArr {
    Symbol name;
    int64_t left = 0, right = 0;
    ScratchVec<uint32_t> pos, neg;  // per element (k from `left`); neg kNone32: ground
    bool port = false;
    NodeId node;
    std::unordered_map<int64_t, uint32_t> made;  // index -> branch
  };
  ScratchVec<BranchArr> branchArrays_;
  // The nets a vector terminal names, in declaration order; false: not a vector terminal.
  bool vectorTerminal(NodeId end, ScratchVec<uint32_t>& out, bool& bad) {
    if (end.v == 0) return false;
    if (ast_.kind(end) == NodeKind::Ident && findBus(sym(ast_.mainToken(end)).v) != buses_.end()) {
      out = buses_[sym(ast_.mainToken(end)).v].nets;
      return true;
    }
    if (ast_.kind(end) != NodeKind::RangeSelect) return false;
    NodeId base = unwrap(ast_.lhsNode(end));
    auto bus = ast_.kind(base) == NodeKind::Ident ? findBus(sym(ast_.mainToken(base)).v) : buses_.end();
    if (bus == buses_.end()) {
      c_.diags.report(DiagId::SemaBadAccessArgs, span(end)).arg("branch").label("only a vector net has a part");
      bad = true;
      return true;
    }
    const HDim& d = bus->second.dim;
    TK how = c_.ts.kind(ast_.mainToken(end));
    int64_t a, b;
    if (!genvarValue(ast_.pairFirst(ast_.rhs(end)), a) || !genvarValue(ast_.pairSecond(ast_.rhs(end)), b)) {
      bad = true;
      return true;
    }
    int64_t l = a, r = b;  // the part's left and right indices, in the vector's direction
    if (how == TK::PlusColon || how == TK::MinusColon) {  // IEEE 1364 5.2.1: [base +: w], [base -: w]
      if (b <= 0) {
        c_.diags.report(DiagId::SemaArrayValue, span(end))
            .arg("the width of an indexed part-select is positive")
            .label("not a width");
        bad = true;
        return true;
      }
      int64_t lo = how == TK::PlusColon ? a : a - b + 1, hi = how == TK::PlusColon ? a + b - 1 : a;
      l = d.descending() ? hi : lo;
      r = d.descending() ? lo : hi;
    }
    if (d.cell(l) < 0 || d.cell(r) < 0 || (l != r && (l > r) != d.descending())) {
      c_.diags.report(DiagId::SemaArrayValue, span(end))
          .arg("[" + std::to_string(l) + ":" + std::to_string(r) + "] is not a part of vector net `" +
               str(sym(ast_.mainToken(base))) + "` [" + std::to_string(d.left) + ":" + std::to_string(d.right) + "]")
          .label("not a part of the vector");
      bad = true;
      return true;
    }
    for (int64_t k = d.cell(l); k <= d.cell(r); ++k) out.push_back(bus->second.nets[static_cast<size_t>(k)]);
    return true;
  }
  void branchDecl(NodeId n, NodeId range) {
    uint32_t mainTok = ast_.mainToken(n);
    HBranch b;
    b.name = sym(mainTok);
    b.node = n;
    bool ok = true;
    ScratchVec<uint32_t> vec[2];
    bool isVec[2] = {false, false};
    for (int side = 0; side < 2; ++side) {
      NodeId end = side ? ast_.rhsNode(n) : ast_.lhsNode(n);
      if (end.v != 0 && ast_.kind(end) == NodeKind::PortBranch) {  // branch (<p>) b;  (LRM 5.4.3)
        uint32_t net = portBranchNet(end);
        if (net == kNone32 || side) {
          if (net != kNone32)
            c_.diags.report(DiagId::SemaPortBranch, span(end))
                .arg(text(ast_.mainToken(end)))
                .arg("a port branch is the only terminal of its branch")
                .label("not allowed here");
          ok = false;
          continue;
        }
        b.pos = NetId(net);
        b.port = true;
        continue;
      }
      bool bad = false;
      if (vectorTerminal(end, vec[side], bad)) {
        isVec[side] = true;
        if (bad) ok = false;
        continue;
      }
      if (end.v != 0 && ast_.kind(end) != NodeKind::Ident && ast_.kind(end) != NodeKind::Index &&
          ast_.kind(end) != NodeKind::Error) {
        c_.diags.report(DiagId::SemaBadAccessArgs, span(end)).arg("branch").label("a branch connects nets");
        ok = false;
        continue;
      }
      if (end.v != 0 && ast_.kind(end) == NodeKind::Index) {
        uint32_t net = netElement(end);
        if (net == kNone32) {
          ok = false;
          continue;
        }
        (side ? b.neg : b.pos) = NetId(net);
        continue;
      }
      if (end.v == 0 || ast_.kind(end) != NodeKind::Ident) continue;
      const Entity* e = scope_.find(sym(ast_.mainToken(end)));
      if (!e || e->kind != Entity::Net) {
        if (!e)
          unknownName("net", ast_.mainToken(end));
        else
          c_.diags.report(DiagId::SemaNotAValue, span(end))
              .arg(kindName(e->kind))
              .arg(text(ast_.mainToken(end)))
              .label("a branch connects nets");
        ok = false;
        continue;
      }
      (side ? b.neg : b.pos) = NetId(e->index);
    }
    if (ok && isVec[0] && isVec[1] && vec[0].size() != vec[1].size()) {  // 3.12: a vector of the same size
      c_.diags.report(DiagId::SemaArrayValue, span(n))
          .arg("the vector nets of branch `" + str(b.name) + "` have different sizes")
          .label("one element of each per branch");
      ok = false;
    }
    if (!ok) return;
    size_t count = isVec[0] ? vec[0].size() : isVec[1] ? vec[1].size() : 1;
    auto posAt = [&](size_t k) {
      return isVec[0] ? vec[0][k] : b.pos.v;
    };
    auto negAt = [&](size_t k) {
      return isVec[1] ? vec[1][k] : b.neg.valid() ? b.neg.v : kNone32;
    };
    // LRM 3.11.1: the two nets of each element have one discipline.
    for (size_t k = 0; k < count; ++k) {
      uint32_t p = posAt(k), q = negAt(k);
      if (p == kNone32 || q == kNone32) continue;
      const HNet &a = m_.nets[p], &z = m_.nets[q];
      if (a.discipline.valid() && z.discipline.valid() && !compatibleDisciplines(a.discipline, z.discipline)) {
        c_.diags.report(DiagId::SemaDisciplineMismatch, span(n))
            .arg(str(a.name))
            .arg(str(z.name))
            .arg(str(c_.pool.discipline(a.discipline).name))
            .arg(str(c_.pool.discipline(z.discipline).name))
            .label("a branch connects nets of one discipline");
        return;
      }
      if (!isVec[0] && !isVec[1]) break;
    }
    if (posAt(0) == kNone32) return;
    if (range.v == 0 && !isVec[0] && !isVec[1]) {
      if (declare(b.name, Entity{Entity::Branch, static_cast<uint32_t>(m_.branches.size()), mainTok}, "branch"))
        m_.branches.push_back(b);
      return;
    }
    BranchArr arr;
    arr.name = b.name;
    arr.port = b.port;
    arr.node = n;
    arr.left = 0;
    arr.right = static_cast<int64_t>(count) - 1;
    if (range.v != 0) {
      if (!genvarValue(ast_.lhsNode(range), arr.left) || !genvarValue(ast_.rhsNode(range), arr.right)) return;
      uint64_t size = static_cast<uint64_t>(arr.left > arr.right ? arr.left - arr.right : arr.right - arr.left) + 1;
      if ((isVec[0] || isVec[1]) && size != count) {
        c_.diags.report(DiagId::SemaArrayValue, span(range))
            .arg("the range of branch `" + str(b.name) + "` has " + std::to_string(size) +
                 " elements, its vector terminals " + std::to_string(count))
            .label("one element per terminal element");
        return;
      }
      count = static_cast<size_t>(size);
    }
    if (isVec[0] || isVec[1])
      for (size_t k = 0; k < count; ++k) {
        arr.pos.push_back(posAt(k));
        arr.neg.push_back(negAt(k));
      }
    else
      arr.pos.push_back(posAt(0)), arr.neg.push_back(negAt(0));  // one pair for every element
    if (declare(b.name, Entity{Entity::Branch, kBranchArrayBit | static_cast<uint32_t>(branchArrays_.size()), mainTok},
                "branch"))
      branchArrays_.push_back(std::move(arr));
  }
  // Element `ix` (an Index node) of a branch array: its branch, made on first use; kNone32
  // after an error.
  uint32_t branchElement(NodeId ix, uint32_t arrIdx) {
    BranchArr& arr = branchArrays_[arrIdx];
    Ctx cc;
    cc.mode = Ctx::Constant;
    if (ast_.kind(unwrap(ast_.lhsNode(ix))) != NodeKind::Ident) {
      c_.diags.report(DiagId::SemaBadAccessArgs, span(ix)).arg(str(arr.name)).label("a branch array has one dimension");
      return kNone32;
    }
    HExprId e = toInt(expr(ast_.rhsNode(ix), cc));
    ConstValue v;
    if (!constValue(e, v)) return kNone32;
    int64_t k = arr.left <= arr.right ? v.i - arr.left : arr.left - v.i;
    int64_t size = (arr.left > arr.right ? arr.left - arr.right : arr.right - arr.left) + 1;
    if (k < 0 || k >= size) {
      c_.diags.report(DiagId::SemaArrayValue, span(ast_.rhsNode(ix)))
          .arg("index " + std::to_string(v.i) + " is outside branch array `" + str(arr.name) + "` [" +
               std::to_string(arr.left) + ":" + std::to_string(arr.right) + "]")
          .label("outside the array");
      return kNone32;
    }
    if (auto it = arr.made.find(v.i); it != arr.made.end()) return it->second;
    size_t at = arr.pos.size() == 1 ? 0 : static_cast<size_t>(k);
    HBranch b;
    b.name = c_.strings.intern(str(arr.name) + "[" + std::to_string(v.i) + "]");
    b.pos = NetId(arr.pos[at]);
    if (arr.neg[at] != kNone32) b.neg = NetId(arr.neg[at]);
    b.port = arr.port;
    b.node = arr.node;
    m_.branches.push_back(b);
    return arr.made[v.i] = static_cast<uint32_t>(m_.branches.size() - 1);
  }

  // Vector nets (LRM 3.6.3): `electrical [3:0] b;` is the nets b[3] ... b[0]. The name
  // keeps the entity of its first element; this table has all of them.
  struct Bus {
    HDim dim;
    ScratchVec<uint32_t> nets;  // element k is index left -/+ k
  };
  std::unordered_map<uint32_t, Bus> buses_;  // by Symbol
  // The vector net of that name: a declared one, or an instance's vector port whose bits are
  // different nets of the flat module (hier::FlatBus).
  std::unordered_map<uint32_t, Bus>::iterator findBus(uint32_t name) {
    auto it = buses_.find(name);
    if (it != buses_.end() || (!c_.flatBuses || c_.flatBuses->empty())) return it;
    for (const hier::FlatBus& f : *c_.flatBuses) {
      if (f.name.v != name || f.module != m_.name) continue;
      Bus bus;
      bus.dim = HDim{f.left, f.right};
      for (const hier::FlatBus::Bit& b : f.bits) {
        if (auto of = b.element ? buses_.find(b.net.v) : buses_.end(); of != buses_.end()) {
          if (int64_t cell = of->second.dim.cell(b.index); cell >= 0)
            bus.nets.push_back(of->second.nets[static_cast<size_t>(cell)]);
        } else if (const Entity* e = scope_.find(b.net); e && e->kind == Entity::Net) {
          bus.nets.push_back(e->index);
        }
      }
      if (bus.nets.size() == f.bits.size()) return buses_.emplace(name, std::move(bus)).first;
    }
    return buses_.end();
  }
  struct PortRange {  // `inout [3:0] b;`: a vector port, once a discipline declares it
    Symbol name;
    HDim dim;
    NodeId node;
    bool used;
  };
  ScratchVec<PortRange> portRanges_;
  // Makes net `net` (named `name`) a vector: it becomes element `left`, the others are new.
  // Whether a net declaration of a continuous discipline names `port`.
  bool disciplineFollows(std::span<const uint32_t> items, Symbol port) {
    for (uint32_t item : items) {
      const NodeId n = unwrap(NodeId(item));
      if (ast_.kind(n) != NodeKind::NetDecl) continue;
      const HGlobals::Decl* d = g_.findDiscipline(sym(ast_.mainToken(n)));
      if (!d || !c_.pool.discipline(d->id).continuous) continue;
      for (uint32_t id : ast_.list(n))
        if ((ast_.kind(NodeId(id)) == NodeKind::Ident || ast_.kind(NodeId(id)) == NodeKind::Declarator) &&
            sym(ast_.mainToken(NodeId(id))) == port)
          return true;
    }
    return false;
  }
  void busify(uint32_t net, HDim dim) {
    Symbol name = m_.nets[net].name;
    if (tooManyElements(dim.size(), kMaxVectorNet, name, m_.nets[net].node)) dim.right = dim.left;
    Bus bus;
    bus.dim = dim;
    for (const auto& [port, bits] : portBits_) {
      if (std::ranges::none_of(bits, [&](const auto& b) { return b.second == net; })) continue;
      // The port list has made some of the bits; the others are internal.
      name = Symbol(port);
      HNet inner = m_.nets[net];
      inner.isPort = false;
      size_t found = 0;
      for (uint32_t k = 0; k < dim.count(); ++k) {
        const int64_t index = dim.descending() ? dim.left - k : dim.left + k;
        const auto bit = std::ranges::find_if(bits, [&](const auto& b) { return b.first == index; });
        if (bit != bits.end()) {
          HNet& own = m_.nets[bit->second];
          const Symbol called = own.name;
          own = m_.nets[net];
          own.name = called;
          own.isPort = true;
          bus.nets.push_back(bit->second);
          ++found;
          continue;
        }
        inner.name = c_.strings.intern(str(name) + "[" + std::to_string(index) + "]");
        m_.nets.push_back(inner);
        bus.nets.push_back(static_cast<uint32_t>(m_.nets.size() - 1));
      }
      if (found != bits.size())
        c_.diags.report(DiagId::SemaWrongContext, span(m_.nets[net].node))
            .arg("a bit of `" + str(name) + "` outside its range [" + std::to_string(dim.left) + ":" +
                 std::to_string(dim.right) + "]")
            .arg("the port list")
            .label("selected in the port list");
      portBits_.erase(port);
      buses_[name.v] = bus;
      return;
    }
    for (uint32_t k = 0; k < dim.count(); ++k) {
      int64_t index = dim.descending() ? dim.left - k : dim.left + k;
      Symbol elem = c_.strings.intern(str(name) + "[" + std::to_string(index) + "]");
      if (k == 0) {
        m_.nets[net].name = elem;
        bus.nets.push_back(net);
        continue;
      }
      HNet copy = m_.nets[net];
      copy.name = elem;
      m_.nets.push_back(copy);
      bus.nets.push_back(static_cast<uint32_t>(m_.nets.size() - 1));
    }
    buses_[name.v] = bus;
  }

  // The parameter that holds a geometry system parameter of this module (`$xposition`,
  // `$yposition`, `$angle`, `$hflip`, `$vflip`), declared by an alias of it; else kNone32.
  uint32_t geometryParam(std::string_view name) const {
    for (uint32_t i = 0; i < m_.params.size(); ++i)
      if (str(m_.params[i].name) == name) return i;
    return kNone32;
  }
  uint32_t declareGeometryParam(std::string_view name, NodeId where) {
    HParam p;
    p.name = c_.strings.intern(name);
    p.type = Type::Real;
    p.node = where;
    p.rangeNode = where;
    bool flip = name == "$hflip" || name == "$vflip";
    double v = flip ? 1.0 : 0.0;
    p.init = add(HOp::Const, Type::Real, c_.pool.getReal(v).v, 0, where);
    p.value = ConstValue::real(v);
    p.values.push_back(p.value);
    // Table 9-29: 0 <= $angle < 360; a flip is +1 or -1.
    if (name == "$angle") p.ranges.push_back(HValueRange{false, HRange{true, 0.0, 360.0, true, false}});
    if (flip) {
      p.ranges.push_back(HValueRange{false, HRange{true, -1.0, 1.0, true, true}});
      p.ranges.push_back(HValueRange{true, HRange{true, -1.0, 1.0, false, false}});
    }
    if (!p.ranges.empty()) p.range = p.ranges[0].r;
    uint32_t index = static_cast<uint32_t>(m_.params.size());
    m_.params.push_back(p);
    paramValues_.push_back(p.value);
    return index;
  }

  // aliasparam name = target;  (LRM 3.4.7)
  void aliasDecl(NodeId n) {
    uint32_t tok = ast_.mainToken(n);
    NodeId target = unwrap(ast_.lhsNode(n));
    HAlias al;
    al.name = sym(tok);
    al.node = n;
    uint32_t ttok = ast_.mainToken(target);
    if (ast_.kind(target) == NodeKind::Call && c_.ts.kind(ttok) == TK::SystemIdentifier && ast_.list(target).empty()) {
      static constexpr std::string_view kSystem[] = {"$mfactor", "$xposition", "$yposition",
                                                     "$angle",   "$hflip",     "$vflip"};
      if (std::find(std::begin(kSystem), std::end(kSystem), text(ttok)) == std::end(kSystem)) {
        c_.diags.report(DiagId::SemaParamAlias, span(target))
            .arg(text(tok))
            .arg("`" + std::string(text(ttok)) + "` is not a system parameter")
            .label("not a parameter");
        return;
      }
      al.system = sym(ttok);
      // The geometry of a module a card can set through the alias (LRM 3.4.7, 9.18): a
      // parameter `$xposition` (`$angle`, ...) of the module, which the reads of the system
      // function read, so every output (interpreter, compiled models, OSDI) takes it as a
      // parameter. `$mfactor` stays the instance's multiplicity (vams_env.mfactor).
      if (text(ttok) != "$mfactor") {
        uint32_t gp = geometryParam(text(ttok));
        if (gp == kNone32) gp = declareGeometryParam(text(ttok), target);
        al.param = gp;
        al.system = Symbol();
      }
    } else if (ast_.kind(target) == NodeKind::Ident) {
      const Entity* e = scope_.find(sym(ttok));
      if (!e) {
        unknownName("parameter", ttok);
        return;
      }
      if (e->kind != Entity::Param) {
        c_.diags.report(DiagId::SemaParamAlias, span(target))
            .arg(text(tok))
            .arg("`" + std::string(text(ttok)) + "` is a " + kindName(e->kind) + ", not a parameter")
            .label("not a parameter");
        return;
      }
      al.param = e->index;
    } else {
      if (ast_.kind(target) != NodeKind::Error)
        c_.diags.report(DiagId::SemaParamAlias, span(target))
            .arg(text(tok))
            .arg("the target is the name of a parameter")
            .label("not a parameter name");
      return;
    }
    if (declare(al.name, Entity{Entity::Alias, static_cast<uint32_t>(m_.aliases.size()), tok}, "parameter alias"))
      m_.aliases.push_back(al);
  }

  // The standard attributes of a declaration (LRM 3.2.1, 3.4.1): desc, units and
  // type = "instance" go to the parameters and variables the item declared (from index
  // `params` / `vars` on); a module-level variable with desc or units is an output variable.
  void keepAttributes(NodeId item, size_t params, size_t vars) {
    Symbol desc, units;
    bool instance = false, any = false;
    for (NodeId n = item; ast_.kind(n) == NodeKind::Attributed; n = ast_.rhsNode(n))
      for (uint32_t spec : ast_.list(ast_.lhsNode(n))) {
        NodeId s(spec);
        if (ast_.kind(s) != NodeKind::AttrSpec || ast_.lhs(s) == 0 || ast_.kind(ast_.lhsNode(s)) != NodeKind::StringLit)
          continue;
        std::string_view name = text(ast_.mainToken(s)), v = text(ast_.mainToken(ast_.lhsNode(s)));
        if (v.size() >= 2) v = v.substr(1, v.size() - 2);
        if (name == "desc")
          desc = c_.strings.intern(v), any = true;
        else if (name == "units")
          units = c_.strings.intern(v), any = true;
        else if (name == "type" && v == "instance")
          instance = true, any = true;
      }
    if (!any) return;
    // A net's description (LRM 3.6.3.1): on its port or its net declaration, the last wins.
    if (NodeId u = unwrap(item);
        desc.valid() && (ast_.kind(u) == NodeKind::PortDecl || ast_.kind(u) == NodeKind::NetDecl))
      for (uint32_t id : ast_.list(u)) {
        NodeKind k = ast_.kind(NodeId(id));
        if (k != NodeKind::Ident && k != NodeKind::Declarator) continue;
        if (const Entity* e = scope_.find(sym(ast_.mainToken(NodeId(id)))); e && e->kind == Entity::Net)
          m_.nets[e->index].desc = desc;
      }
    for (size_t i = params; i < m_.params.size(); ++i) {
      m_.params[i].desc = desc;
      m_.params[i].units = units;
      m_.params[i].instance = instance;
    }
    for (size_t i = vars; i < m_.vars.size(); ++i) {
      if (m_.vars[i].function != kNone32) continue;
      m_.vars[i].desc = desc;
      m_.vars[i].units = units;
      m_.vars[i].output = desc.valid() || units.valid();
    }
  }

  // ---- genvar loops (LRM 3.5, 5.9.3) ---------------------------------------------------------
  struct Genvar {
    Symbol name;
    bool bound;  // inside the loop it controls: its value is `value`
    int64_t value;
  };
  ScratchVec<Genvar> genvars_;
  // The genvar an assignment `g = ...` assigns, or kNone32.
  uint32_t genvarOf(NodeId assign) const {
    assign = unwrap(assign);
    if (ast_.kind(assign) != NodeKind::Assign) return kNone32;
    NodeId target = unwrap(ast_.lhsNode(assign));
    if (ast_.kind(target) != NodeKind::Ident) return kNone32;
    const Entity* e = scope_.find(sym(ast_.mainToken(target)));
    return e && e->kind == Entity::Genvar ? e->index : kNone32;
  }
  // A constant integer with the genvars bound as they are (false after a diagnostic).
  bool genvarValue(NodeId n, int64_t& out) {
    Ctx cc;
    cc.mode = Ctx::Constant;
    HExprId e = toInt(expr(n, cc));
    ConstValue v;
    if (!constValue(e, v)) return false;
    out = v.i;
    return true;
  }
  // for (g = a; cond; g = step) body, g a genvar: the loop is unrolled here, the body
  // analysed once per value of g with g a constant, so analog operators and contributions
  // may be inside it and g may index nets.
  HStmtId genvarLoop(NodeId n, uint32_t g, Ctx& c) {
    std::span<const uint32_t> parts = ast_.list(n);
    NodeId init = unwrap(NodeId(parts[0])), cond(parts[1]), step = unwrap(NodeId(parts[2])), body(parts[3]);
    auto err = [&] {
      return addStmt(HStmtKind::Error, 0, 0, 0, n);
    };
    if (genvars_[g].bound) {
      c_.diags.report(DiagId::SemaGenvar, span(init))
          .arg(str(genvars_[g].name))
          .arg("it already controls an enclosing loop")
          .label("controls this loop too");
      return err();
    }
    if (genvarOf(step) != g) {
      c_.diags.report(DiagId::SemaGenvar, span(step))
          .arg(str(genvars_[g].name))
          .arg("the step of its loop assigns it")
          .label("the step assigns something else");
      return err();
    }
    int64_t value;
    if (!genvarValue(ast_.rhsNode(init), value)) return err();
    ScratchVec<uint32_t> ids;
    Genvar& gv = genvars_[g];
    gv.bound = true;
    bool ok = true;
    const uint32_t errorsBefore = c_.diags.errorCount();
    jumps_.push_back(JumpTarget{JumpTarget::GenLoop, Symbol()});
    for (int iterations = 0;; ++iterations) {
      gv.value = value;
      int64_t more;
      if (!genvarValue(cond, more)) {
        ok = false;
        break;
      }
      if (!more) break;
      if (iterations == 65536) {
        c_.diags.report(DiagId::SemaGenvar, span(n))
            .arg(str(gv.name))
            .arg("its loop runs more than 65536 times")
            .label("too many iterations");
        ok = false;
        break;
      }
      ids.push_back(stmt(body, c).v);
      if (c_.diags.errorCount() != errorsBefore) {  // the next round would report them again
        ok = false;
        break;
      }
      int64_t next;
      if (!genvarValue(ast_.rhsNode(step), next)) {
        ok = false;
        break;
      }
      value = next;
    }
    genvars_[g].bound = false;
    jumps_.pop_back();
    return ok ? blockOf(guardSeq(std::move(ids), n), n) : err();
  }

  // ---- declarations -------------------------------------------------------------------------
  // `ground [discipline] a, b;` (LRM 3.6.4): the nets are the global reference node. A
  // discipline given here declares them with it, as `discipline a, b;` would.
  void groundDecl(NodeId n) {
    const HGlobals::Decl* d = nullptr;
    bool named = false;  // a discipline is named
    std::optional<HDim> range;
    for (uint32_t id : ast_.list(n)) {
      NodeId cn(id);
      if (ast_.kind(cn) == NodeKind::Modifier) {
        d = g_.findDiscipline(sym(ast_.mainToken(cn)));
        if (!d)
          c_.diags.report(DiagId::SemaUnknownName, span(cn))
              .arg("discipline")
              .arg(text(ast_.mainToken(cn)))
              .label("no discipline with this name");
        named = true;
        continue;
      }
      if (ast_.kind(cn) == NodeKind::Range) {
        HDim dim;
        if (constDim(cn, dim)) range = dim;
        continue;
      }
      if (!plainName(cn)) continue;
      if (!named && !scope_.find(sym(ast_.mainToken(cn))) && findBus(sym(ast_.mainToken(cn)).v) == buses_.end())
        groundsAhead_.push_back(cn);                            // declared further down, or not at all
      if (range && d && !scope_.find(sym(ast_.mainToken(cn))))  // `ground electrical [1:0] g;` declares the vector too
        if (uint32_t net = netForDecl(cn, "net"); net != kNone32) {
          const Symbol nm = sym(ast_.mainToken(cn));
          busify(net, *range);
          for (uint32_t bit : buses_.find(nm.v)->second.nets)
            m_.nets[bit].kind = NetKind::Analog, m_.nets[bit].discipline = d->id;
        }
      if (auto bus = findBus(sym(ast_.mainToken(cn)).v); bus != buses_.end()) {  // every bit of a vector net
        for (uint32_t bit : bus->second.nets) m_.nets[bit].ground = true;
        continue;
      }
      uint32_t net = netForDecl(cn, "net");
      if (net == kNone32) continue;
      HNet& hn = m_.nets[net];
      if (hn.ground) {
        c_.diags.report(DiagId::SemaRedefinition, span(cn))
            .arg("ground net")
            .arg(str(hn.name))
            .label("already declared ground");
        continue;
      }
      hn.ground = true;
      if (d && hn.kind == NetKind::Unknown) {
        hn.kind = NetKind::Analog;
        hn.discipline = d->id;
      }
    }
  }

  uint32_t declareNet(uint32_t tok, NodeId node, bool isPort) {
    Symbol s = sym(tok);
    HNet net;
    net.name = s;
    net.isPort = isPort;
    net.node = node;
    if (!declare(s, Entity{Entity::Net, static_cast<uint32_t>(m_.nets.size()), tok}, isPort ? "port" : "net"))
      return kNone32;
    m_.nets.push_back(net);
    return static_cast<uint32_t>(m_.nets.size() - 1);
  }
  // Finds the net a declaration refers to, creating an internal net if it is new.
  uint32_t netForDecl(NodeId ident, const char* what) {
    uint32_t tok = ast_.mainToken(ident);
    const Entity* e = scope_.find(sym(tok));
    if (!e) return declareNet(tok, ident, false);
    if (e->kind == Entity::Net) return e->index;
    c_.diags.report(DiagId::SemaRedefinition, DiagSpan::token(tok))
        .arg(what)
        .arg(text(tok))
        .label("already declared")
        .secondary(DiagSpan::token(e->tok), std::string("previous declaration, as a ") + kindName(e->kind));
    return kNone32;
  }

  // `typeTok` is the keyword of the group's type qualifier (real, integer, string), or Eof.
  // Parameters of a named block or an analog function (LRM 3.4, A.2.8 block_item_declaration):
  // constants of that scope, not parameters of the module (no card or instance sets them).
  // `block` names the block, for `block.name` from outside it.
  ScratchVec<HExprId> localConsts_;
  std::map<std::pair<uint32_t, uint32_t>, Entity> blockMembers_;  // (block, name) -> entity
  void localParamGroup(NodeId g, size_t mark, Symbol block) {
    if (c_.ts.kind(ast_.mainToken(g)) == TK::KwSpecparam) {
      unimplemented(g);
      return;
    }
    TK typeTok = TK::Eof;
    for (uint32_t pc : ast_.list(g)) {
      NodeId pn(pc);
      if (ast_.kind(pn) == NodeKind::Modifier) {
        TK k = c_.ts.kind(ast_.mainToken(pn));
        if (k == TK::KwReal || k == TK::KwInteger || k == TK::KwString)
          typeTok = k;
        else if (k == TK::KwTime || k == TK::KwRealtime)
          typeTok = k == TK::KwTime ? TK::KwInteger : TK::KwReal;
        else
          unimplemented(pn);
        continue;
      }
      if (ast_.kind(pn) != NodeKind::ParamDecl) {
        unimplemented(pn);
        continue;
      }
      ParamDeclView v{ast_, pn};
      if (v.hasRange()) {  // value ranges, dimensions: a localparam of the module, named `block.name`
        localMark_ = mark;
        localBlock_ = block.valid() ? block : !m_.functions.empty() ? m_.functions.back().name : m_.name;
        localIsBlock_ = block.valid();
        std::swap(localGroup_, localOn_);
        paramDecl(pn, typeTok);
        std::swap(localGroup_, localOn_);
        localMark_ = SIZE_MAX;
        continue;
      }
      Ctx cc;
      cc.mode = Ctx::Constant;
      HExprId init = expr(v.init(), cc);
      Type t = typeTok == TK::KwReal      ? Type::Real
               : typeTok == TK::KwInteger ? Type::Integer
               : typeTok == TK::KwString  ? Type::String
                                          : m_.type(init);
      if (!isError(init)) init = toType(init, t);
      uint32_t tok = v.nameToken();
      Entity ent{Entity::Const, static_cast<uint32_t>(localConsts_.size()), tok};
      localConsts_.push_back(init);
      declareLocal(sym(tok), ent, mark);
      if (block.valid()) blockMembers_[{block.v, sym(tok).v}] = ent;
    }
  }

  bool localGroup_ = false;  // paramDecl: the group is `localparam`
  bool localOn_ = true;      // ... of a block or an analog function, which `localBlock_` names
  size_t localMark_ = SIZE_MAX;
  Symbol localBlock_;
  bool localIsBlock_ = false;
  uint32_t rangeWidth_ = 0;   // paramDecl: the group's `[msb:lsb]` width (0: none)
  bool rangeSigned_ = false;  // ... and `signed`
  bool paramInit_ = false;    // paramDecl: converting a parameter's default
  void paramDecl(NodeId n, TK typeTok) {
    const bool outer = std::exchange(paramDecl_, true);
    declareParam(n, typeTok);
    paramDecl_ = outer;
  }
  void declareParam(NodeId n, TK typeTok) {
    ParamDeclView v{ast_, n};
    uint32_t nameTok = v.nameToken();
    HParam p;
    p.name = sym(nameTok);
    p.node = n;
    Ctx c;
    c.mode = Ctx::Constant;
    // What follows the name: dimensions and value-range clauses (a single `from` interval
    // is the node itself).
    ScratchVec<NodeId> clauses;
    if (v.hasRange()) {
      NodeId r = v.range();
      if (ast_.kind(r) == NodeKind::ParamSpec) {
        for (uint32_t ch : ast_.list(r)) {
          NodeId cn(ch);
          if (ast_.kind(cn) == NodeKind::Range) {
            HDim dim;
            if (constDim(cn, dim))
              p.dims.push_back(dim);
            else
              p.dims.push_back(HDim{});
          } else {
            clauses.push_back(cn);
          }
        }
      } else {
        clauses.push_back(r);
      }
    }
    if (p.isArray()) {  // parameter real p[0:3] = '{...} (LRM 3.4.4)
      if (typeTok == TK::Eof) {
        c_.diags.report(DiagId::SemaArrayValue, DiagSpan::token(nameTok))
            .arg("parameter array `" + str(p.name) + "` has no type")
            .label("an array parameter needs a type")
            .help("write `parameter real " + str(p.name) + "[...] = '{...};`");
        p.dims.clear();
        p.type = Type::Error;
      } else {
        p.type = typeTok == TK::KwReal ? Type::Real : typeTok == TK::KwInteger ? Type::Integer : Type::String;
        ArrayVal a = arrayValue(v.init(), c);
        if (fitArray(a, p.type, shapeOf(p.dims), v.init(), "parameter array `" + str(p.name) + "`")) {
          p.elems.assign(a.elems.begin(), a.elems.end());
          for (HExprId e : p.elems) {
            ConstValue ev;
            p.values.push_back(constValue(e, ev) ? convertConst(ev, p.type) : ConstValue{});
          }
          p.value = p.values.empty() ? ConstValue{} : p.values[0];
        } else {
          p.dims.clear();  // poisoned: later uses report nothing more
          p.type = Type::Error;
        }
      }
    } else {
      if (isPattern(unwrap(v.init()))) {
        arrayValue(v.init(), c);
        arrayError(v.init(), "parameter `" + str(p.name) + "` is not an array",
                   "an assignment pattern initialises an array parameter `p[left:right]`");
      }
      HExprId init = isPattern(unwrap(v.init())) ? errorExpr(v.init()) : expr(v.init(), c);
      p.type = typeTok == TK::KwReal      ? Type::Real
               : typeTok == TK::KwInteger ? Type::Integer
               : typeTok == TK::KwString
                   ? Type::String
                   : (m_.type(init) == Type::Error ? Type::Real : m_.type(init));  // untyped: the default's type
      if (typeTok == TK::Eof && p.type == Type::String &&
          c_.language != Language::Verilog) {  // LRM 3.4.1: a string parameter is declared `string`
        c_.diags.report(DiagId::SemaTypeMismatch, span(v.init()))
            .arg("a number (an untyped parameter is numeric)")
            .arg("a string")
            .help("declare it `parameter string " + str(p.name) + " = ...;`");
        init = errorExpr(v.init());
        p.type = Type::Error;
      }
      if (p.type != Type::String && !isError(init) &&
          m_.type(init) == Type::String) {  // LRM 3.4: a string is no value of a numeric parameter
        c_.diags.report(DiagId::SemaTypeMismatch, span(v.init()))
            .arg(aType(p.type))
            .arg("a string")
            .label("the default of a numeric parameter");
        init = errorExpr(v.init());
      }
      if (rangeWidth_ && p.type == Type::Integer && !isError(init) && m_.type(init) != Type::String) {
        // A ranged parameter: the value at the range's width (zero- or sign-extended).
        const uint32_t shape = rangeWidth_ | (rangeSigned_ ? kSignedShape : 0);
        const HExprId x = m_.type(init) == Type::Real ? toInt(init) : init;
        const uint32_t own = operandShape(x), context = std::max(widthOf(own), rangeWidth_) | (own & kSignedShape);
        const HExprId wide = norm(longValue(inContext(x, context)), shape);
        if (rangeWidth_ > 32) {
          p.type = Type::Long;
          init = wide;
        } else {
          init = fold(add(HOp::Cvt, Type::Integer, wide.v, 0, m_.nodeOf(init)));
        }
        p.longShape = shape;
        p.ranged = true;
      }
      p.init = toType(init, p.type);
      // A parameter without a type or a range takes the width of its value (IEEE 1364
      // 12.2): `parameter p = 4'shf;` is 4 bits, so a self-determined use ($clog2, `%s`)
      // sees 4'hf, not a 32-bit -1.
      if (typeTok == TK::Eof && !rangeWidth_ && p.type == Type::Integer && !isError(init) &&
          m_.type(init) == Type::Integer && isSized(init))
        p.longShape = shapeOf(init);
      if (p.type == Type::Long && !p.longShape) p.longShape = shapeOf(init);
      p.local = localGroup_;
      // A default that divides by zero only through a parameter: an error only if the default
      // is ever used, which a card or an override may prevent (LRM 4.2.4, 6.3.4); the set-up
      // computes it then.
      bool deferred = false;
      if (!isError(p.init) && usesParam(p.init)) {
        auto r = evalConst(m_, p.init, paramValues_, c_.pool);
        deferred = !r && r.error().kind == ConstEvalError::DivByZero;
      }
      if (!deferred && constValue(p.init, p.value)) p.value = convertConst(p.value, p.type);
      p.values.push_back(p.value);
    }
    valueRanges(p, clauses, c);
    for (size_t k = 0; k < p.values.size(); ++k) {
      const ConstValue& val = p.values[k];
      if (val.type == Type::Error || p.allows(val)) continue;
      if (c_.benchParams && c_.benchParams->count(str(p.name)))
        break;  // the run gives another value, which it checks (LRM 3.4.2)
      NodeId where = p.isArray() ? m_.nodeOf(p.elems[k]) : v.init();
      c_.diags.report(DiagId::ConstOutOfRange, span(where))
          .arg(formatConst(val, c_.strings))
          .arg(str(p.name))
          .arg(formatRanges(p, c_.strings))
          .label("this default is outside the range")
          .secondary(span(p.rangeNode), "range declared here")
          .note("`(` and `)` exclude the bound, `[` and `]` include it");
      break;
    }
    uint32_t index = static_cast<uint32_t>(m_.params.size());
    Symbol name = p.name;
    paramValues_.push_back(p.value);
    const Entity ent{Entity::Param, index, nameTok};
    if (localMark_ != SIZE_MAX) {
      p.name = c_.strings.intern(str(localBlock_) + "." + str(name));
      p.local = true;
      m_.params.push_back(std::move(p));
      declareLocal(name, ent, localMark_);
      if (localIsBlock_) blockMembers_[{localBlock_.v, name.v}] = ent;
      return;
    }
    m_.params.push_back(std::move(p));
    declare(name, ent, "parameter");
  }

  // The value-range clauses of a parameter (LRM 3.4.2): intervals and single values for a
  // number, string sets for a string.
  void valueRanges(HParam& p, const ScratchVec<NodeId>& clauses, Ctx& c) {
    for (NodeId cn : clauses) {
      if (!p.rangeNode.valid()) p.rangeNode = cn;
      bool exclude = c_.ts.kind(ast_.mainToken(cn)) == TK::KwExclude;
      if (ast_.kind(cn) == NodeKind::ParamRange) {
        ParamRangeView rv{ast_, cn};
        if (p.type == Type::String) {
          c_.diags.report(DiagId::SemaValueRange, span(cn))
              .arg(str(p.name))
              .arg("an interval does not apply to a string")
              .label("a string parameter")
              .help("restrict a string with a set: `from '{\"a\", \"b\"}`");
          continue;
        }
        HExprId lo = toReal(expr(rv.lo(), c)), hi = toReal(expr(rv.hi(), c));
        ConstValue lov, hiv;
        if (!constValue(lo, lov) || !constValue(hi, hiv)) continue;
        HRange r{true, lov.asReal(), hiv.asReal(), rv.loInclusive(), rv.hiInclusive()};
        if (!usesParam(lo) && !usesParam(hi) && !(r.lo < r.hi)) {
          c_.diags.report(DiagId::SemaValueRange, span(cn))
              .arg(str(p.name))
              .arg("its first bound shall be smaller than the second (LRM 3.4.2)")
              .label("no interval");
          continue;
        }
        if (usesParam(lo)) r.loExpr = lo;
        if (usesParam(hi)) r.hiExpr = hi;
        if (!exclude && !p.range.present) p.range = r;
        p.ranges.push_back(HValueRange{exclude, r});
        continue;
      }
      if (ast_.kind(cn) != NodeKind::ParamValueSet) continue;
      NodeId what = unwrap(ast_.lhsNode(cn));
      if (isPattern(what)) {  // from '{"a", "b"}: strings only (A.2.5)
        ArrayVal a = arrayValue(what, c);
        if (!a.ok) continue;
        bool strings = true;
        for (HExprId e : a.elems) strings = strings && m_.type(e) == Type::String;
        if (!strings || a.shape.size() != 1) {
          c_.diags.report(DiagId::SemaValueRange, span(what))
              .arg(str(p.name))
              .arg("a set `'{...}` holds strings only")
              .label("not a list of strings")
              .help("restrict a number with an interval: `from [lo:hi]`");
          continue;
        }
        if (p.type != Type::String) {
          c_.diags.report(DiagId::SemaValueRange, span(what))
              .arg(str(p.name))
              .arg("a set of strings restricts a string parameter")
              .label(std::string("the parameter is ") + aType(p.type));
          continue;
        }
        std::vector<Symbol>& set = exclude ? p.excludeStrings : p.fromStrings;
        if (!exclude) p.fromStringSet = true;
        for (HExprId e : a.elems) {
          ConstValue sv;
          if (constValue(e, sv)) set.push_back(sv.s);
        }
        continue;
      }
      // exclude value
      HExprId e = expr(what, c);
      if (isError(e)) continue;
      if (p.type == Type::String || m_.type(e) == Type::String) {
        c_.diags.report(DiagId::SemaValueRange, span(what))
            .arg(str(p.name))
            .arg("a single excluded value is a number")
            .label("not a number")
            .help("exclude strings with a set: `exclude '{\"\"}`");
        continue;
      }
      ConstValue ev;
      e = toReal(e);
      if (!constValue(e, ev)) continue;
      HRange r{true, ev.asReal(), ev.asReal(), true, true};
      if (usesParam(e)) r.loExpr = r.hiExpr = e;
      p.ranges.push_back(HValueRange{true, r});
    }
  }

  // A constant whose value shapes the module was computed from parameters: theirs are fixed.
  bool paramDecl_ = false;  // a parameter's default or range: the set-up code computes it again
  void shapedBy(HExprId e) {
    const NodeId n = m_.nodeOf(e);
    if (!n.valid()) return;
    for (uint32_t t = ast_.firstToken(n), last = ast_.lastToken(n); t <= last; ++t)
      if (c_.ts.kind(t) == TK::Identifier)
        if (const Entity* found = scope_.find(sym(t)); found && found->kind == Entity::Param)
          m_.params[found->index].compileTime = true;
  }

  // Evaluates a constant expression, reporting evaluation errors.
  bool constValue(HExprId e, ConstValue& out) {
    if (!e.valid() || isError(e)) return false;
    auto result = evalConst(m_, e, paramValues_, c_.pool);
    if (result) {
      out = *result;
      if (!paramDecl_ && usesParam(e)) shapedBy(e);
      return true;
    }
    const ConstEvalError& err = result.error();
    DiagSpan where = span(m_.nodeOf(err.where.valid() ? err.where : e));
    switch (err.kind) {
      case ConstEvalError::DivByZero:
        c_.diags.report(DiagId::ConstDivByZero, where)
            .label("the divisor evaluates to 0")
            .help("if the divisor is a parameter, exclude zero from its range: `from (0:inf)`");
        break;
      case ConstEvalError::StepLimit:
        c_.diags.report(DiagId::ConstStepLimit, where).arg(static_cast<long long>(kConstEvalStepLimit));
        break;
      case ConstEvalError::NotConstant: c_.diags.report(DiagId::ConstNotConstant, where).arg("this expression"); break;
      case ConstEvalError::None: break;  // poisoned operand: already reported
    }
    return false;
  }

  void instanceDecl(NodeId n) {
    InstanceView v{ast_, n};
    // One named instance with named parameter overrides and ordered connections; the other
    // forms (several instances, arrays, unnamed instances) are not implemented here.
    if (ast_.kind(ast_.rhsNode(n)) != NodeKind::InstanceBody || c_.ts.kind(v.nameToken()) != TK::Identifier) {
      unimplemented(ast_.rhsNode(n));
      return;
    }
    HInstance inst;
    inst.node = n;
    inst.module = sym(v.moduleToken());
    inst.name = sym(v.nameToken());
    Ctx c;
    c.mode = Ctx::Constant;
    if (v.hasOverrides())
      for (uint32_t o : v.overrides()) {
        NodeId on(o);
        if (ast_.kind(on) != NodeKind::ParamAssign || ast_.lhs(on) == 0) {  // an ordered or empty override
          unimplemented(on);
          continue;
        }
        inst.overrides.push_back(HOverride{sym(ast_.mainToken(on)), expr(ast_.lhsNode(on), c), on});
      }
    for (uint32_t cn : v.connections()) {
      NodeId conn(cn);
      if (ast_.kind(conn) == NodeKind::Range || ast_.kind(conn) == NodeKind::PortConn ||
          ast_.kind(conn) == NodeKind::EmptyArg) {
        unimplemented(conn);
        inst.connections.push_back(NetId());
        continue;
      }
      if (ast_.kind(conn) != NodeKind::Ident) {
        if (ast_.kind(conn) != NodeKind::Error)
          c_.diags.report(DiagId::SemaNotAValue, span(conn))
              .arg("expression")
              .arg(text(ast_.mainToken(conn)))
              .label("a port connection must be a net name");
        inst.connections.push_back(NetId());
        continue;
      }
      const Entity* e = scope_.find(sym(ast_.mainToken(conn)));
      if (!e)
        unknownName("net", ast_.mainToken(conn));
      else if (e->kind != Entity::Net)
        c_.diags.report(DiagId::SemaNotAValue, span(conn))
            .arg(kindName(e->kind))
            .arg(text(ast_.mainToken(conn)))
            .label("a port connection must be a net name");
      inst.connections.push_back(e && e->kind == Entity::Net ? NetId(e->index) : NetId());
    }
    declare(inst.name, Entity{Entity::Instance, static_cast<uint32_t>(m_.instances.size()), v.nameToken()}, "instance");
    m_.instances.push_back(std::move(inst));
  }

  void process(ProcessKind kind, NodeId n, NodeId body, NodeId events) {
    HProcess p;
    p.kind = kind;
    p.node = n;
    Ctx c;
    c.mode = kind == ProcessKind::Analog ? Ctx::Analog : Ctx::Digital;
    if (events.valid() && events.v != 0)
      for (uint32_t ev : ast_.list(events)) {
        NodeId en(ev), sig = ast_.lhsNode(en);
        TK edge = c_.ts.kind(ast_.mainToken(en));
        if (!plainName(sig)) continue;
        const Entity* e = scope_.find(sym(ast_.mainToken(sig)));
        if (!e)
          unknownName("signal", ast_.mainToken(sig));
        else if (e->kind != Entity::Net || !digitalNet(m_.nets[e->index]))
          c_.diags.report(DiagId::SemaWrongContext, span(sig))
              .arg(std::string(kindName(e->kind)) + " `" + std::string(text(ast_.mainToken(sig))) + "`")
              .arg("an event list")
              .label("only digital signals can trigger a process");
        else
          p.events.push_back(HEvent{edge == TK::KwPosedge   ? Edge::Pos
                                    : edge == TK::KwNegedge ? Edge::Neg
                                                            : Edge::Any,
                                    NetId(e->index)});
      }
    p.body = stmt(body, c);
    if (kind == ProcessKind::Analog && !newEvents_.empty()) {  // no named event has occurred when an evaluation begins
      ScratchVec<uint32_t> ids;
      for (uint32_t var : newEvents_) ids.push_back(addStmt(HStmtKind::Assign, var, intImm(0, n).v, 0, n).v);
      ids.push_back(p.body.v);
      p.body = blockOf(ids, n);
      newEvents_.clear();
    }
    m_.processes.push_back(std::move(p));
  }

  // Analog named events (LRM 5.10.4): a flag per event, 0 when an evaluation begins, set by
  // `-> ev;` in an analog event statement and read by a later `@(ev)` of the same evaluation.
  std::vector<uint32_t> namedEvents_, newEvents_;  // their hidden variables; those no analog block clears yet
  HStmtId eventTrigger(NodeId n, Ctx& c) {
    uint32_t arrow = ast_.mainToken(n);
    NodeId target = ast_.lhsNode(n);
    auto err = [&] {
      return addStmt(HStmtKind::Error, 0, 0, 0, n);
    };
    if (c.mode != Ctx::Analog || c.function != kNone32 || c.eventTok == 0) {
      c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(arrow))
          .arg("an event trigger")
          .arg("an analog block outside an analog event statement (LRM 5.10.4)")
          .help("trigger it from an event control: `@(timer(1n)) -> ev;`");
      return err();
    }
    const Entity* e = ast_.kind(target) == NodeKind::Ident ? scope_.find(sym(ast_.mainToken(target))) : nullptr;
    if (!e || e->kind != Entity::Event) {
      unknownName("event", ast_.mainToken(target));
      return err();
    }
    return addStmt(HStmtKind::Assign, namedEvents_[e->index], intImm(1, n).v, 0, n);
  }

  // `analog initial statement` (LRM 5.2.1, 8.2): runs before the analog blocks, once per
  // analysis and again when a parameter changes (the internal `$analog_initial$` is 1 until
  // the first accepted point after a reset or a new card). Several such blocks run
  // concatenated, in source order, before every analog block.
  size_t initialBlocks_ = 0;
  void analogInitial(NodeId n) {
    Ctx c;
    c.initialTok = ast_.mainToken(n) + 1;
    HStmtId body = stmt(ast_.lhsNode(n), c);
    uint32_t x = static_cast<uint32_t>(m_.extra.size());
    m_.extra.push_back(0);
    HExprId first = add(HOp::Call, Type::Integer, static_cast<uint32_t>(Builtin::AnalogInitial), x, n);
    HProcess p;
    p.kind = ProcessKind::Analog;
    p.node = n;
    p.body = addStmt(HStmtKind::If, first.v, body.v, kNone32, n);
    size_t at = 0;
    for (size_t k = 0, seen = 0; k < m_.processes.size() && seen < initialBlocks_; ++k, at = k)
      if (m_.processes[k].kind == ProcessKind::Analog) ++seen;
    if (initialBlocks_ == 0) at = 0;
    m_.processes.insert(m_.processes.begin() + static_cast<std::ptrdiff_t>(at), std::move(p));
    ++initialBlocks_;
  }

  // Nodesets (LRM 3.6.3.2): a constant per net, or an assignment pattern per bus element
  // (a blank element sets nothing). Applied once the nets have their final shape.
  struct PendingNodeset {
    Symbol name;
    NodeId value;
  };
  ScratchVec<PendingNodeset> pendingNodesets_;
  ScratchVec<NodeId> groundsAhead_;  // names of `ground` declarations with no declaration before them
  void applyNodesets() {
    for (NodeId g : groundsAhead_)  // LRM 3.6.4: the net is declared with a continuous discipline
      if (const Entity* e = scope_.find(sym(ast_.mainToken(g))); e && e->kind == Entity::Net &&
                                                                 m_.nets[e->index].kind == NetKind::Unknown &&
                                                                 !buses_.count(sym(ast_.mainToken(g)).v)) {
        c_.diags.report(DiagId::SemaUnknownName, span(g))
            .arg("net")
            .arg(text(ast_.mainToken(g)))
            .label("a ground declaration names a net that is declared with a continuous discipline (LRM 3.6.4)");
        m_.nets[e->index].reported = true;
      }
    for (const PendingNodeset& p : pendingNodesets_) {
      const Entity* e = scope_.find(p.name);
      if (!e || e->kind != Entity::Net) continue;
      ScratchVec<uint32_t> nets{e->index};
      if (auto bus = buses_.find(p.name.v); bus != buses_.end()) nets = bus->second.nets;
      NodeId v = unwrap(p.value);
      ScratchVec<NodeId> values;
      if (ast_.kind(v) == NodeKind::AssignPattern) {
        for (uint32_t ch : ast_.list(v)) values.push_back(unwrap(NodeId(ch)));
        while (!values.empty() && values.size() < nets.size())
          values.push_back(
              NodeId());  // the elements a shorter list does not name have no nodeset (the LRM's own `electrical [0:4] bus = '{2.3,4.5,,6.0};`)
        if (values.size() != nets.size()) {
          arrayError(v,
                     "the nodeset of `" + str(p.name) + "` has " + std::to_string(values.size()) +
                         " element(s), the bus " + std::to_string(nets.size()),
                     "one value per net");
          continue;
        }
      } else if (nets.size() == 1) {
        values.push_back(v);
      } else {
        arrayError(v, "the nodeset of the bus `" + str(p.name) + "` is an assignment pattern", "one value per net");
        continue;
      }
      for (size_t k = 0; k < nets.size(); ++k) {
        if (!values[k].valid() || ast_.kind(values[k]) == NodeKind::EmptyArg) continue;
        Ctx cc;
        cc.mode = Ctx::Constant;
        HExprId x = expr(values[k], cc);
        if (isError(x)) continue;
        auto cv = quietConst(x);
        if (!cv || !cv->isNumeric()) {
          c_.diags.report(DiagId::SemaTypeMismatch, span(values[k]))
              .arg("a constant number")
              .arg(aType(m_.type(x)))
              .label("a nodeset is a number");
          continue;
        }
        m_.nets[nets[k]].hasNodeset = true;
        m_.nets[nets[k]].nodeset = cv->asReal();
      }
    }
  }

  // The nets of one entry of the port list. A name listed twice is one port.
  IdSet refusedPorts_;
  std::unordered_map<uint32_t, std::vector<std::pair<int64_t, uint32_t>>>
      portBits_;                        // a vector whose bits the port list names: index, net
  bool portBit(NodeId n, int64_t& v) {  // a number, as the flattener writes it
    n = unwrap(n);
    const bool minus = ast_.kind(n) == NodeKind::Unary && c_.ts.kind(ast_.mainToken(n)) == TK::Minus;
    if (minus) n = unwrap(ast_.lhsNode(n));
    if (ast_.kind(n) != NodeKind::IntLit) return false;
    const ConstValue value = c_.pool.value(InternId(c_.values.value[ast_.mainToken(n)]));
    v = minus ? -value.i : value.i;
    return true;
  }
  void portExpr(NodeId p) {
    switch (ast_.kind(p)) {
      case NodeKind::Ident: {
        Symbol s = sym(ast_.mainToken(p));
        if (portBits_.count(s.v))
          return unimplemented(p);  // `(p[0], p)`: some of its bits are ports of their own already
        if (scope_.find(s) || refusedPorts_.count(s.v)) return;
        if (declareNet(ast_.mainToken(p), p, true) == kNone32) refusedPorts_.insert(s.v);  // reported once
        return;
      }
      case NodeKind::Concat:
        for (uint32_t ch : ast_.list(p)) portExpr(NodeId(ch));
        return;
      case NodeKind::NamedPort:
        if (ast_.lhs(p)) portExpr(ast_.lhsNode(p));
        return;
      case NodeKind::EmptyArg: return;
      case NodeKind::Index:
      case NodeKind::
          RangeSelect: {  // bits of a vector net (IEEE 1364-2005 12.3.1): each is a port, in the order named; the flattener gives numbers
        const bool part = ast_.kind(p) == NodeKind::RangeSelect;
        int64_t left = 0, right = 0;
        const NodeId base = unwrap(ast_.lhsNode(p));
        if (ast_.kind(base) != NodeKind::Ident ||
            !portBit(part ? ast_.pairFirst(ast_.rhs(p)) : ast_.rhsNode(p), left) ||
            (part && !portBit(ast_.pairSecond(ast_.rhs(p)), right)))
          return unimplemented(p);
        if (!part) right = left;
        if (std::abs(left - right) > 65535) return unimplemented(p);
        const Symbol s = sym(ast_.mainToken(base));
        if (scope_.find(s) && !portBits_.count(s.v)) return;  // all of it is a port already
        for (int64_t i = left;; i += left <= right ? 1 : -1) {
          std::vector<std::pair<int64_t, uint32_t>>& bits = portBits_[s.v];
          if (std::ranges::none_of(bits, [&](const auto& b) { return b.first == i; })) {
            uint32_t net = static_cast<uint32_t>(m_.nets.size());
            if (bits.empty()) {
              net = declareNet(ast_.mainToken(base), base, true);
              if (net == kNone32) return;
            } else {
              m_.nets.push_back(m_.nets[bits[0].second]);
            }
            m_.nets[net].name = c_.strings.intern(str(s) + "[" + std::to_string(i) + "]");
            bits.emplace_back(i, net);
          }
          if (i == right) break;
        }
        return;
      }
      case NodeKind::IntLit:
      case NodeKind::SizedLit:
      case NodeKind::BasedLit:
      case NodeKind::RealLit:
      case NodeKind::StringLit:  // A.1.3 port_reference: a port expression names nets
        c_.diags.report(DiagId::SemaWrongContext, span(p))
            .arg("a literal")
            .arg("a port expression")
            .label(
                "a port expression is made of port references: names of nets, or selects of them (IEEE 1364-2005 "
                "12.3.1, LRM A.1.3)");
        return;
      default: unimplemented(p); return;
    }
  }

  bool isModuleName(std::string_view name) const {
    for (uint32_t item : ast_.list(NodeId(0)))
      if ((ast_.kind(NodeId(item)) == NodeKind::Module || ast_.kind(NodeId(item)) == NodeKind::Paramset) &&
          text(ast_.mainToken(NodeId(item))) == name)
        return true;
    return false;
  }

  // The items of a module in the order they are analysed: as written, except that an analog
  // function or an analog block that calls a function declared further down comes after it.
  // LRM 4.7 asks for no order, and a call is resolved while the body around it is analysed.
  // A function that calls itself through others is refused here (4.7.3). `order` stays empty
  // when the written order will do, which is nearly always.
  void itemOrder(std::span<const uint32_t> items, ScratchVec<uint32_t>& order) {
    auto kindOf = [&](uint32_t i) {
      return ast_.kind(unwrap(NodeId(items[i])));
    };
    auto nameOf = [&](uint32_t i) {
      return sym(ast_.mainToken(unwrap(NodeId(items[i]))));
    };
    std::unordered_map<uint32_t, uint32_t> functions;  // name -> position in `items`
    uint32_t lastFunction = 0;
    for (uint32_t i = 0; i < items.size(); ++i)
      if (kindOf(i) == NodeKind::FunctionDecl) functions[nameOf(i).v] = lastFunction = i;
    auto eachCall = [&](uint32_t i, auto&& found) {  // the calls of other functions of the module: (position, token)
      NodeId n = unwrap(NodeId(items[i]));
      for (uint32_t t = ast_.firstToken(n), end = ast_.lastToken(n); t < end; ++t)
        if (c_.ts.kind(t) == TK::Identifier && c_.ts.kind(t + 1) == TK::LParen)
          if (auto f = functions.find(sym(t).v); f != functions.end() && f->second != i) found(f->second, t);
    };
    uint32_t last = 0;  // the last function that something above it calls
    for (uint32_t i = 0; i < lastFunction; ++i)
      if (kindOf(i) == NodeKind::FunctionDecl || kindOf(i) == NodeKind::AnalogBlock)
        eachCall(i, [&](uint32_t f, uint32_t) {
          if (f > i) last = std::max(last, f);
        });
    if (last == 0) return;

    // Up to `last`: the declarations, the functions with every callee before its caller,
    // then the analog blocks. Behind it: as written.
    for (uint32_t i = 0; i <= last; ++i)
      if (kindOf(i) != NodeKind::FunctionDecl && kindOf(i) != NodeKind::AnalogBlock) order.push_back(items[i]);
    enum : uint8_t { New, Open, Done };
    ScratchVec<uint8_t> state(items.size(), New);
    ScratchVec<uint32_t> path;
    auto place = [&](auto&& self, uint32_t i) -> void {
      state[i] = Open;
      path.push_back(i);
      eachCall(i, [&](uint32_t f, uint32_t tok) {
        if (state[f] == New && f <= last) self(self, f);
        if (state[f] != Open) return;
        std::string way;  // f is on the path to here: f -> ... -> i -> f
        for (size_t k = path.size(); k-- > 0 && path[k] != f;)
          way = "`" + str(nameOf(path[k])) + "`" + (way.empty() ? "" : ", ") + way;
        c_.diags.report(DiagId::SemaFunctionRule, DiagSpan::token(tok))
            .arg(str(nameOf(f)))
            .arg("it calls itself through " + way)
            .label("a recursive call (LRM 4.7.3)");
        recursiveCalls_.insert(tok);
      });
      path.pop_back();
      state[i] = Done;
      order.push_back(items[i]);
    };
    for (uint32_t i = 0; i <= last; ++i)
      if (kindOf(i) == NodeKind::FunctionDecl && state[i] == New) place(place, i);
    for (uint32_t i = 0; i <= last; ++i)
      if (kindOf(i) == NodeKind::AnalogBlock) order.push_back(items[i]);
    for (uint32_t i = last + 1; i < items.size(); ++i) order.push_back(items[i]);
  }
  IdSet recursiveCalls_;  // calls (their tokens) refused by itemOrder

  // EXTEND(syntax): a new module-level declaration gets a `case` here.
  void runModule(NodeId node, uint64_t stableId) {
    ModuleView mv{ast_, node};
    const uint32_t errorsBefore = c_.diags.errorCount();
    for (const TokenStream::Mark& m : c_.ts.marks)  // LRM 10.3: `default_transition stands outside modules
      if (m.kind == TokenStream::Mark::DefaultTransition && m.token > ast_.firstToken(node) &&
          m.token <= ast_.lastToken(node))
        c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(m.token))
            .arg("the `default_transition directive")
            .arg("a module")
            .label("the directive before this token is inside module `" + std::string(text(mv.nameToken())) + "`");
    m_.name = sym(mv.nameToken());
    m_.node = node;
    m_.stableId = stableId;
    if (mv.portList().valid()) {
      // A port is a name, or a port expression: `{a, b}`, `.ext(inner)`, `.ext()`, or blank
      // (LRM 6.5.1, A.1.3): the nets it names are ports.
      for (uint32_t p : ast_.list(mv.portList())) portExpr(NodeId(p));
    }

    bool hasFunction = false;
    bool analogOnly = c_.language == Language::VerilogAMS, digital = false;  // no digital process
    for (uint32_t child : mv.children()) {
      NodeKind k = ast_.kind(unwrap(NodeId(child)));
      if (k == NodeKind::AnalogBlock) analogOnly = true;
      if (k == NodeKind::FunctionDecl) hasFunction = true;
      if (k == NodeKind::AlwaysBlock || k == NodeKind::InitialBlock || k == NodeKind::ContinuousAssign ||
          k == NodeKind::AssignGroup || k == NodeKind::GateInst)
        digital = true;
    }
    analogOnly = analogOnly && !digital;
    ScratchVec<uint32_t> reordered;
    if (hasFunction) itemOrder(mv.children(), reordered);
    for (uint32_t child : reordered.empty() ? mv.children() : std::span<const uint32_t>(reordered)) {
      NodeId n = unwrap(NodeId(child));
      size_t paramsBefore = m_.params.size(), varsBefore = m_.vars.size();
      struct AttrsAfter {  // desc / units / type of the declarations of this item
        Analyzer& a;
        NodeId item;
        size_t params, vars;
        ~AttrsAfter() { a.keepAttributes(item, params, vars); }
      } attrsAfter{*this, NodeId(child), paramsBefore, varsBefore};
      uint32_t mainTok = ast_.mainToken(n);
      switch (ast_.kind(n)) {
        case NodeKind::PortList: break;  // handled above
        case NodeKind::PortDecl: {
          TK k = c_.ts.kind(mainTok);
          PortDir dir = k == TK::KwInput ? PortDir::Input : k == TK::KwOutput ? PortDir::Output : PortDir::Inout;
          std::optional<HDim> range;
          const HGlobals::Decl* portDisc =
              nullptr;  // `inout electrical p;` (LRM A.2.1.2: a discipline in the port declaration)
          bool varPort = false;
          for (uint32_t id : ast_.list(n)) {
            if (ast_.kind(NodeId(id)) == NodeKind::Range) {  // inout [3:0] b;
              HDim dim;
              if (constDim(NodeId(id), dim)) range = dim;
              continue;
            }
            if (ast_.kind(NodeId(id)) == NodeKind::Modifier && c_.ts.kind(ast_.mainToken(NodeId(id))) == TK::Identifier)
              if (const HGlobals::Decl* d = g_.findDiscipline(sym(ast_.mainToken(NodeId(id))))) {
                portDisc = d;
                continue;
              }
            // `output integer o;` (A.2.1.2 output_variable_type, IEEE 1364 12.3.3): a port that
            // is a variable of the digital world; analog code neither reads nor assigns it.
            if (TK mk = c_.ts.kind(ast_.mainToken(NodeId(id)));
                ast_.kind(NodeId(id)) == NodeKind::Modifier && dir == PortDir::Output &&
                (mk == TK::KwInteger || mk == TK::KwTime || mk == TK::KwReg)) {
              varPort = true;
              continue;
            }
            if (!plainName(NodeId(id))) continue;
            uint32_t tok = ast_.mainToken(NodeId(id));
            const Entity* e = scope_.find(sym(tok));
            if (e && e->kind == Entity::Net &&
                m_.nets[e->index].isPort) {  // IEEE 1364-2005 12.3.3: a port is declared once
              auto b = buses_.find(sym(tok).v);
              if (m_.nets[b != buses_.end() && !b->second.nets.empty() ? b->second.nets[0] : e->index].dir !=
                  PortDir::None) {
                c_.diags.report(DiagId::SemaRedefinition, DiagSpan::token(tok))
                    .arg("port")
                    .arg(text(tok))
                    .label("its direction is declared already");
                continue;
              }
            }
            if (e && e->kind == Entity::Net && m_.nets[e->index].isPort && portDisc && !range &&
                !buses_.count(sym(tok).v)) {
              HNet& hn = m_.nets[e->index];
              if (hn.kind != NetKind::Unknown)
                c_.diags.report(DiagId::SemaRedefinition, span(NodeId(id)))
                    .arg("net")
                    .arg(str(hn.name))
                    .label("already has a discipline or type")
                    .secondary(span(hn.node), "first declared here");
              hn.kind = NetKind::Analog;
              hn.discipline = portDisc->id;
            } else if (e && e->kind == Entity::Net && m_.nets[e->index].isPort && portDisc && range &&
                       !buses_.count(sym(tok).v)) {  // `inout electrical [0:2] p;`
              HNet& hn = m_.nets[e->index];
              hn.kind = NetKind::Analog;
              hn.discipline = portDisc->id;
              busify(e->index, *range);
            } else if (portDisc) {
              unimplemented(NodeId(id));  // EXTEND: a vector port with a discipline in its declaration
            }
            if (e && e->kind == Entity::Net && m_.nets[e->index].isPort && varPort) {
              m_.nets[e->index].kind = NetKind::Reg;
              m_.nets[e->index].dir = dir;
              continue;
            }
            if (e && e->kind == Entity::Net && m_.nets[e->index].isPort) {
              if (range && !buses_.count(sym(tok).v)) {
                portRanges_.push_back(PortRange{sym(tok), *range, NodeId(id), false});
                // `inout [1:0] b; electrical g; electrical b;`: the bits of a port come before
                // the module's own nets, as the ports of an OSDI device must.
                if (const HNet& hn = m_.nets[e->index];
                    hn.kind == NetKind::Unknown && disciplineFollows(mv.children(), sym(tok)))
                  busify(e->index, *range);
              }
              if (auto b = buses_.find(sym(tok).v); b != buses_.end())
                for (uint32_t net : b->second.nets) m_.nets[net].dir = dir;
              else
                m_.nets[e->index].dir = dir;
              continue;
            }
            c_.diags.report(DiagId::SemaNotAPort, DiagSpan::token(tok))
                .arg(text(tok))
                .arg(str(m_.name))
                .label("not in the port list")
                .secondary(DiagSpan::token(mv.nameToken()), "ports are listed after the module name")
                .help("add `" + std::string(text(tok)) + "` to the port list, or remove this direction");
            if (!e)
              if (uint32_t net = declareNet(tok, NodeId(id), false); net != kNone32)
                m_.nets[net].reported = true;  // avoid follow-up errors
          }
          break;
        }
        case NodeKind::NetDecl: {
          if (c_.ts.kind(mainTok) == TK::KwGround) {  // ground [discipline] a, b;
            groundDecl(n);
            break;
          }
          const HGlobals::Decl* d = g_.findDiscipline(sym(mainTok));
          if (!d && !ast_.list(n).empty() &&
              isModuleName(text(mainTok))) {  // `child c1;`: an instance needs its parentheses (A.4.1)
            uint32_t instTok = ast_.mainToken(NodeId(ast_.list(n)[0]));
            c_.diags.report(DiagId::DigInstanceRule, DiagSpan::token(instTok))
                .arg(text(instTok))
                .arg("the port connections are missing: `" + std::string(text(mainTok)) +
                     "` is a module, and an instance needs `()` even when it connects nothing (LRM A.4.1)")
                .label("no `(` after this name");
            break;
          }
          if (!d) {
            auto b = c_.diags.report(DiagId::SemaUnknownName, DiagSpan::token(mainTok));
            b.arg("discipline").arg(text(mainTok)).label("no discipline with this name");
            std::vector<std::string_view> names;
            for (const HGlobals::Decl& x : g_.disciplines) names.push_back(c_.strings.str(x.name));
            std::string guess = closest(text(mainTok), names);
            if (!guess.empty())
              b.help("a similar name exists: `" + guess + "`");
            else
              b.help("the standard disciplines (`electrical`, ...) come from `include \"disciplines.vams\"");
          }
          if (d && c_.language == Language::VerilogA && !c_.pool.discipline(d->id).continuous)  // LRM C.4, C.17
            c_.diags.report(DiagId::ParseNotInLanguage, DiagSpan::token(mainTok))
                .arg("a net of a discrete discipline (`" + std::string(text(mainTok)) + "`)")
                .arg("Verilog-A")
                .label("Verilog-A has continuous disciplines only (LRM C.4)");
          std::optional<HDim> range;
          {  // A.2.1.3: names with nodesets and bare names are two kinds of list, not one
            bool assigned = false, bare = false;
            for (uint32_t id : ast_.list(n)) {
              NodeKind k = ast_.kind(NodeId(id));
              if (k == NodeKind::Declarator) assigned = true;
              if (k == NodeKind::Ident || k == NodeKind::Member) bare = true;
            }
            if (assigned && bare)
              c_.diags.report(DiagId::SemaWrongContext, span(n))
                  .arg("a net declaration that mixes names with nodesets and bare names")
                  .arg("one list (LRM A.2.1.3)")
                  .help("declare the nets with nodesets in a declaration of their own");
            if (assigned && d && !c_.pool.discipline(d->id).continuous)
              c_.diags.report(DiagId::SemaWrongContext, span(n))
                  .arg("a nodeset")
                  .arg("a net of the discrete discipline `" + std::string(text(mainTok)) + "` (LRM 3.6.3.2)");
          }
          for (uint32_t id : ast_.list(n)) {
            if (ast_.kind(NodeId(id)) == NodeKind::Range) {  // electrical [3:0] b;
              HDim dim;
              if (constDim(NodeId(id), dim)) range = dim;
              continue;
            }
            if (ast_.kind(NodeId(id)) == NodeKind::Member ||
                (ast_.kind(NodeId(id)) == NodeKind::Declarator && ast_.list(NodeId(id)).size() == 2 &&
                 ast_.kind(NodeId(ast_.list(NodeId(id))[0])) == NodeKind::Member)) {
              c_.diags.report(DiagId::SemaUnknownName, span(NodeId(id)))
                  .arg("instance net")
                  .arg(std::string(text(ast_.firstToken(NodeId(id)))) + "...")
                  .label("an out-of-context declaration names a net of an instance of this module (LRM 3.10)");
              continue;
            }
            NodeId nodesetValue;
            if (ast_.kind(NodeId(id)) == NodeKind::Declarator && !ast_.list(NodeId(id)).empty())
              nodesetValue = NodeId(ast_.list(NodeId(id)).back());
            else if (!plainName(NodeId(id)))
              continue;
            uint32_t net = netForDecl(NodeId(id), "net");
            if (net == kNone32) continue;
            Symbol nm = sym(ast_.mainToken(NodeId(id)));
            if (nodesetValue.valid()) pendingNodesets_.push_back({nm, nodesetValue});
            bool rangeBad = false;
            for (PortRange& pr : portRanges_)  // `inout [3:0] b; electrical b;`
              if (pr.name == nm && !pr.used) {
                if (!range)
                  range = pr.dim;
                else if (range->left != pr.dim.left || range->right != pr.dim.right)
                  rangeBad = true;
              }
            if (rangeBad) {  // LRM 3.6.3: the port and its net declaration give one range
              c_.diags.report(DiagId::SemaRedefinition, span(NodeId(id)))
                  .arg("net")
                  .arg(str(nm))
                  .label("declared with another range in its port declaration");
              for (PortRange& pr : portRanges_)
                if (pr.name == nm) pr.used = true;
              continue;
            }
            for (PortRange& pr : portRanges_)
              if (pr.name == nm) pr.used = true;
            if (range && !buses_.count(nm.v)) {
              if (m_.nets[net].kind != NetKind::Unknown) {
                c_.diags.report(DiagId::SemaRedefinition, span(NodeId(id)))
                    .arg("net")
                    .arg(str(nm))
                    .label("already declared as a scalar net");
                continue;
              }
              busify(net, *range);
            } else if (range && shapeOf({buses_[nm.v].dim}) != shapeOf({*range})) {
              c_.diags.report(DiagId::SemaRedefinition, span(NodeId(id)))
                  .arg("net")
                  .arg(str(nm))
                  .label("declared before with another range");
              continue;
            }
            if (auto bus = buses_.find(nm.v); bus != buses_.end()) {
              for (uint32_t elem : bus->second.nets) {
                HNet& hn = m_.nets[elem];
                if (hn.kind != NetKind::Unknown) continue;
                hn.kind = NetKind::Analog;
                hn.discipline = d ? d->id : InternId();
                hn.reported = d == nullptr;
              }
              continue;
            }
            HNet& hn = m_.nets[net];
            if (hn.kind != NetKind::Unknown) {
              c_.diags.report(DiagId::SemaRedefinition, span(NodeId(id)))
                  .arg("net")
                  .arg(str(hn.name))
                  .label("already has a discipline or type")
                  .secondary(span(hn.node), "first declared here");
              continue;
            }
            hn.kind = NetKind::Analog;
            hn.discipline = d ? d->id : InternId();
            hn.reported = d == nullptr;
          }
          break;
        }
        case NodeKind::WireDecl:
          if (c_.ts.kind(mainTok) != TK::KwReg && c_.ts.kind(mainTok) != TK::KwWire &&
              (c_.language != Language::VerilogAMS || !isKeyword(c_.ts.kind(mainTok)) ||
               defaultDisciplineAt(c_.ts, mainTok, kTokenInfo[idx(c_.ts.kind(mainTok))].spelling)
                   .empty())) {  // tri, wand, supply0, ... without a `default_discipline for them
            unimplemented(n);
            break;
          }
          for (uint32_t id : ast_.list(n)) {
            // In a module with analog behaviour and no digital process (one with processes
            // is split, src/mixed): the digital side's range, `signed`, strength or delay.
            // Analog code cannot read the net, so its width does not matter here.
            if (NodeKind k = ast_.kind(NodeId(id)); analogOnly && (k == NodeKind::Range || k == NodeKind::Modifier ||
                                                                   k == NodeKind::Strength || k == NodeKind::Delay))
              continue;
            if (!plainName(NodeId(id))) continue;
            uint32_t net = netForDecl(NodeId(id), "signal");
            if (net == kNone32) continue;
            HNet& hn = m_.nets[net];
            if (hn.kind != NetKind::Unknown) {
              c_.diags.report(DiagId::SemaRedefinition, span(NodeId(id)))
                  .arg("net")
                  .arg(str(hn.name))
                  .label("already has a discipline or type")
                  .secondary(span(hn.node), "first declared here");
              continue;
            }
            hn.kind = c_.ts.kind(mainTok) == TK::KwReg ? NetKind::Reg : NetKind::Wire;
          }
          break;
        case NodeKind::ParamGroup: {
          // parameter and localparam alike; a type qualifier applies to every name of the group.
          if (c_.ts.kind(mainTok) == TK::KwSpecparam && c_.language != Language::VerilogAMS) {
            unimplemented(n);
            break;
          }
          TK typeTok = TK::Eof;
          rangeWidth_ = 0;
          rangeSigned_ = false;
          for (uint32_t pc : ast_.list(n)) {
            NodeId pn(pc);
            if (ast_.kind(pn) == NodeKind::ParamDecl) {
              localGroup_ =
                  c_.ts.kind(mainTok) == TK::KwLocalparam ||
                  c_.ts.kind(mainTok) == TK::KwSpecparam;  // a specparam is a constant of the module (IEEE 1364 4.10.3)
              paramInit_ = true;
              paramDecl(pn, typeTok);
              localGroup_ = paramInit_ = false;
            } else if (ast_.kind(pn) == NodeKind::Modifier &&
                       (c_.ts.kind(ast_.mainToken(pn)) == TK::KwReal ||
                        c_.ts.kind(ast_.mainToken(pn)) == TK::KwInteger ||
                        c_.ts.kind(ast_.mainToken(pn)) == TK::KwString ||
                        (c_.language != Language::Verilog && (c_.ts.kind(ast_.mainToken(pn)) == TK::KwTime ||
                                                              c_.ts.kind(ast_.mainToken(pn)) == TK::KwRealtime)))) {
              // `time` is an integer, `realtime` a real (1364 4.10.1, 12.2)
              TK k = c_.ts.kind(ast_.mainToken(pn));
              typeTok = k == TK::KwTime ? TK::KwInteger : k == TK::KwRealtime ? TK::KwReal : k;
            } else if (ast_.kind(pn) == NodeKind::Modifier && c_.ts.kind(ast_.mainToken(pn)) == TK::KwSigned &&
                       typeTok == TK::Eof && c_.language != Language::Verilog) {
              typeTok = TK::KwInteger;  // `parameter signed p = 5`: a signed integer
              rangeSigned_ = true;
            } else if (ast_.kind(pn) == NodeKind::Range && (typeTok == TK::Eof || typeTok == TK::KwInteger) &&
                       c_.language != Language::Verilog) {
              // `parameter [7:0] p` (1364 12.2): an integer of the range's width, unsigned
              // unless `signed`; its value is reduced to that width.
              int64_t l = 0, r = 0;
              if (genvarValue(ast_.lhsNode(pn), l) && genvarValue(ast_.rhsNode(pn), r)) {
                uint64_t w = static_cast<uint64_t>(l > r ? l - r : r - l) + 1;
                if (w > 64)
                  unimplemented(pn);  // EXTEND: integers of more than 64 bits
                else
                  rangeWidth_ = static_cast<uint32_t>(w), typeTok = TK::KwInteger;
              }
            } else {
              unimplemented(pn);  // signed, a range, time, realtime
            }
          }
          break;
        }
        case NodeKind::VarDecl: varDecl(n, SIZE_MAX, kNone32); break;
        case NodeKind::FunctionDecl: functionDecl(n); break;
        case NodeKind::
            TaskDecl:  // a digital task (A.2.7): nothing of the analog program; an analog enable of it is refused
          break;
        case NodeKind::AliasParam: aliasDecl(n); break;
        case NodeKind::GenvarDecl:
          for (uint32_t id : ast_.list(n)) {
            if (ast_.kind(NodeId(id)) != NodeKind::Ident) continue;
            uint32_t tok = ast_.mainToken(NodeId(id));
            if (declare(sym(tok), Entity{Entity::Genvar, static_cast<uint32_t>(genvars_.size()), tok}, "genvar"))
              genvars_.push_back(Genvar{sym(tok), false, 0});
          }
          break;
        case NodeKind::
            EventDecl:  // Verilog-A only: a Verilog-AMS design's named events belong to its digital half (src/mixed/split.cpp)
          if (c_.language != Language::VerilogA) {
            unimplemented(n);
            break;
          }
          for (uint32_t id : ast_.list(n)) {
            if (ast_.kind(NodeId(id)) != NodeKind::Ident && ast_.kind(NodeId(id)) != NodeKind::Declarator) continue;
            uint32_t tok = ast_.mainToken(NodeId(id));
            if (ast_.kind(NodeId(id)) == NodeKind::Declarator &&
                !ast_.list(NodeId(id)).empty()) {  // EXTEND: arrays of events
              unimplemented(NodeId(id));
              continue;
            }
            if (!declare(sym(tok), Entity{Entity::Event, static_cast<uint32_t>(namedEvents_.size()), tok}, "event"))
              continue;
            namedEvents_.push_back(hiddenVar(Type::Integer, NodeId(id), kNone32));
            newEvents_.push_back(namedEvents_.back());
          }
          break;
        case NodeKind::BranchDecl: branchDecl(n, NodeId(0)); break;
        case NodeKind::BranchArray:  // branch (p, n) b[l:r];  (A.2.3)
          branchDecl(ast_.lhsNode(n), ast_.rhsNode(n));
          break;
        case NodeKind::Instance: instanceDecl(n); break;
        case NodeKind::AnalogBlock:
          if (c_.ts.kind(ast_.mainToken(n) + 1) == TK::KwInitial)
            analogInitial(n);
          else
            process(ProcessKind::Analog, n, ast_.lhsNode(n), NodeId());
          break;
        case NodeKind::InitialBlock: process(ProcessKind::Initial, n, ast_.lhsNode(n), NodeId()); break;
        case NodeKind::AlwaysBlock: process(ProcessKind::Always, n, ast_.rhsNode(n), ast_.lhsNode(n)); break;
        case NodeKind::ContinuousAssign: {
          // `assign w = e;` is a process whose body is one blocking drive of a wire.
          NodeId targetNode = ast_.lhsNode(n);
          if (ast_.kind(targetNode) != NodeKind::Ident) unimplemented(targetNode);  // selects, concatenations
          Ctx c;
          c.mode = Ctx::Digital;
          HExprId value = toInt(expr(ast_.rhsNode(n), c));
          HProcess p;
          p.kind = ProcessKind::Assign;
          p.node = n;
          p.body = addStmt(HStmtKind::Error, 0, 0, 0, n);
          if (ast_.kind(targetNode) == NodeKind::Ident) {
            uint32_t tok = ast_.mainToken(targetNode);
            const Entity* e = scope_.find(sym(tok));
            if (!e)
              unknownName("signal", tok);
            else if (e->kind != Entity::Net || m_.nets[e->index].kind == NetKind::Reg ||
                     m_.nets[e->index].kind == NetKind::Analog)
              c_.diags.report(DiagId::SemaDigitalTarget, DiagSpan::token(tok))
                  .arg("continuous")
                  .arg(text(tok))
                  .arg(e->kind != Entity::Net                   ? kindName(e->kind)
                       : m_.nets[e->index].kind == NetKind::Reg ? "reg"
                                                                : "analog net")
                  .label("`assign` drives wires")
                  .secondary(DiagSpan::token(e->tok), "declared here");
            else if (!isError(value))
              p.body = addStmt(HStmtKind::SignalAssign, e->index, value.v, 0, n);
          }
          m_.processes.push_back(std::move(p));
          break;
        }
        default: unimplemented(n); break;
      }
    }

    checkProvisional();
    applyNodesets();
    appendMonitorChecks();
    insertSeedInits();
    checkIndirect();
    if (c_.diags.errorCount() == errorsBefore) checkProbeBranches();  // a refused contribution would look like a read
    // An erroneous statement is left out of the program: without a diagnostic it would vanish.
    if (!c_.diags.hasErrors())
      for (uint32_t k = 0; k < m_.stmts.size(); ++k)
        if (m_.stmts.at<HModule::SKind>(k) == HStmtKind::Error &&
            ast_.kind(NodeId(m_.stmts.at<HModule::SNode>(k))) !=
                NodeKind::ContinuousAssign) {  // (one stands for a digital assignment until it is bound)
          const NodeId bad(m_.stmts.at<HModule::SNode>(k));
          c_.diags.report(DiagId::Unimplemented, span(bad))
              .arg("this construct (`" + std::string(info(ast_.kind(bad)).dumpName) + "`)");
          break;
        }
    // End-of-module checks. Attribute instances start with a `(*` token: without one in
    // the token stream there is nothing to check, and the walk over the module is skipped.
    if (c_.values.attributes) checkAttributes(node);
    for (HNet& net : m_.nets) {
      if (net.isPort && net.dir == PortDir::Inout && net.kind == NetKind::Analog &&
          net.discipline.valid()) {  // LRM 1.3.4.1
        InternPool::DisciplineKey dk = c_.pool.discipline(net.discipline);
        if (dk.continuous && (dk.potential.valid() != dk.flow.valid()))
          c_.diags.report(DiagId::SemaWrongContext, directionOf(net))
              .arg("a net of signal-flow discipline `" + str(dk.name) + "`")
              .arg("an `inout` port")
              .label("signal-flow ports have a direction")
              .help("declare `" + str(net.name) + "` as `input` or `output`");
      }
      if (net.isPort && net.dir == PortDir::None)
        c_.diags.report(DiagId::SemaPortMissingDirection, span(net.node))
            .arg(str(net.name))
            .label("listed as a port here")
            .help("add `inout " + str(net.name) + ";` (or `input` / `output`) inside the module");
      defaultDiscipline(net);
      if (net.kind != NetKind::Unknown) continue;
      if (c_.language == Language::VerilogA) {
        if (!net.reported)
          c_.diags.report(DiagId::SemaNetNoDiscipline, span(net.node))
              .arg(str(net.name))
              .label("declared without a discipline")
              .help("declare it with a discipline, e.g. `electrical " + str(net.name) +
                    ";` after `include \"disciplines.vams\"");
      } else {
        net.kind = NetKind::Wire;  // Verilog rule: an undeclared port is a wire
      }
    }
    for (const PortRange& pr : portRanges_)
      if (!pr.used) unimplemented(pr.node);     // EXTEND: digital vector ports
    for (const auto& [port, bits] : portBits_)  // never declared as a vector
      c_.diags.report(DiagId::SemaWrongContext, span(m_.nets[bits[0].second].node))
          .arg("a bit of `" + str(Symbol(port)) + "`, which is not declared as a vector,")
          .arg("the port list")
          .label("selected in the port list");
    for (const HNet& net : m_.nets)  // LRM 3.6.4: the reference node of a continuous discipline
      if (net.ground && net.discipline.valid() && !c_.pool.discipline(net.discipline).continuous)
        c_.diags.report(DiagId::SemaWrongContext, span(net.node))
            .arg("a ground declaration")
            .arg("a net of discrete discipline `" + str(c_.pool.discipline(net.discipline).name) + "`")
            .label("ground is the reference of a continuous discipline");
    for (const HVar& v : m_.vars)
      if (!v.read && !v.output && v.function == kNone32 &&
          str(v.name).find("$mx") == std::string::npos)  // (not a cell the mixed-signal split declares)
        c_.diags.report(DiagId::SemaUnusedVariable, span(v.node))
            .arg(str(v.name))
            .label("declared here")
            .help("remove it, or check for a misspelled use");
  }

  // ---- attribute instances (LRM 2.9) -----------------------------------------------------------
  // Every `(* name = value *)` of the module: the value is a constant expression without
  // an attribute instance of its own; the standard attributes take fixed kinds of value.
  void checkAttributes(NodeId n) {
    if (n.v == 0) return;
    if (ast_.kind(n) == NodeKind::Attributes) {
      for (uint32_t a : ast_.list(n)) checkAttrSpec(NodeId(a));
      return;
    }
    ast_.forEachChild(n, [&](NodeId child) { checkAttributes(child); });
  }
  static bool hasAttribute(const Ast& ast, NodeId n) {
    if (n.v == 0) return false;
    if (ast.kind(n) == NodeKind::Attributes || ast.kind(n) == NodeKind::Attributed) return true;
    bool found = false;
    ast.forEachChild(n, [&](NodeId child) { found = found || hasAttribute(ast, child); });
    return found;
  }
  void checkAttrSpec(NodeId spec) {
    if (ast_.kind(spec) != NodeKind::AttrSpec) return;
    NodeId value = ast_.lhsNode(spec);
    std::string_view name = text(ast_.mainToken(spec));
    if (value.v == 0) {  // without a value the attribute is 1 (LRM 2.9:3), which is no string (2.9.2)
      const char* want = name == "desc" || name == "units" ? "a string"
                         : name == "op"                    ? "\"yes\" or \"no\""
                         : name == "multiplicity"          ? "\"multiply\", \"divide\" or \"none\""
                                                           : nullptr;
      if (want)
        c_.diags.report(DiagId::SemaBadNatureAttribute, span(spec))
            .arg(name)
            .arg(want)
            .label("an attribute without a value is 1");
      return;
    }
    if (hasAttribute(ast_, value)) {
      c_.diags.report(DiagId::ConstNotConstant, span(value))
          .arg("an attribute value that holds an attribute instance")
          .label("attribute instances do not nest");
      return;
    }
    auto stringIn = [&](std::initializer_list<std::string_view> allowed, const char* want) {
      std::string_view t = ast_.kind(value) == NodeKind::StringLit ? text(ast_.mainToken(value)) : std::string_view();
      if (t.size() >= 2) t = t.substr(1, t.size() - 2);
      bool ok = ast_.kind(value) == NodeKind::StringLit &&
                (allowed.size() == 0 || std::find(allowed.begin(), allowed.end(), t) != allowed.end());
      if (!ok)
        c_.diags.report(DiagId::SemaBadNatureAttribute, span(value))
            .arg(name)
            .arg(want)
            .label("not allowed for this standard attribute");
    };
    if (name == "desc" || name == "units") return stringIn({}, "a string");
    if (name == "op") return stringIn({"yes", "no"}, "\"yes\" or \"no\"");
    if (name == "multiplicity") return stringIn({"multiply", "divide", "none"}, "\"multiply\", \"divide\" or \"none\"");
    // Any other attribute: a constant expression. Names it does not know are left alone
    // (attributes belong to tools); a variable or a net is not constant.
    bool bad = false;
    std::function<void(NodeId)> walk = [&](NodeId v) {
      if (v.v == 0 || bad) return;
      if (ast_.kind(v) == NodeKind::Ident)
        if (const Entity* e = scope_.find(sym(ast_.mainToken(v))); e && e->kind != Entity::Param) {
          c_.diags.report(DiagId::ConstNotConstant, span(v))
              .arg(std::string(kindName(e->kind)) + " `" + std::string(text(ast_.mainToken(v))) + "`")
              .label("an attribute value is a constant expression");
          bad = true;
          return;
        }
      ast_.forEachChild(v, walk);
    };
    walk(value);
  }

 private:
  SemaContext& c_;
  const HGlobals& g_;
  HModule& m_;
  const Ast& ast_;
  ScopeTable<Entity>& scope_;
  ScratchVec<ConstValue> paramValues_;  // parallel to m_.params: values known so far
};

// The module scope is a direct-mapped table indexed by Symbol. It is reused from module
// to module (cleared in O(entries), never reallocated), one per thread.
ScopeTable<Entity>& scratchScope() {
  thread_local ScopeTable<Entity> scope;
  return scope;
}

}  // namespace

void analyzeGlobals(SemaContext& ctx, HGlobals& out) {
  ScratchScope temporaries;
  const Ast& ast = ctx.ast;
  out.natures.clear();
  out.disciplines.clear();
  if (ast.size() == 0) return;
  HModule scratch;  // holds the expressions of nature attributes while they are evaluated
  Analyzer an(ctx, out, scratch, scratchScope());
  struct Global {
    uint32_t tok;
    const char* what;
  };
  ScopeTable<Global> names;  // natures, disciplines and modules share one namespace
  auto declare = [&](uint32_t tok, const char* what) {
    Symbol s = an.sym(tok);
    if (const Global* prev = names.find(s)) {
      ctx.diags.report(DiagId::SemaRedefinition, DiagSpan::token(tok))
          .arg(what)
          .arg(an.text(tok))
          .label("already declared")
          .secondary(DiagSpan::token(prev->tok), std::string("previous declaration, as a ") + prev->what);
      return false;
    }
    names.insert(s, Global{tok, what});
    return true;
  };

  // ---- natures (LRM 3.6.1) -----------------------------------------------------------------
  // Every nature of the file by name, so that ddt_nature and idt_nature can name one
  // declared later (disciplines.vams does).
  struct NatureInfo {
    NodeId node;
    uint32_t nameTok = 0;
    int parent = -1;         // the nature it is derived from
    int root = -1;           // the base nature at the top of its derivation chain
    int ddt = -1, idt = -1;  // ddt_nature, idt_nature (-1: the nature itself)
    uint32_t ddtTok = 0, idtTok = 0;
    InternPool::NatureKey key;
    bool done = false;
  };
  std::vector<NatureInfo> natInfo;
  ScopeTable<uint32_t> natIndex;
  for (uint32_t child : ast.list(NodeId(0)))
    if (ast.kind(NodeId(child)) == NodeKind::NatureDecl && !natIndex.find(an.sym(ast.mainToken(NodeId(child))))) {
      natIndex.insert(an.sym(ast.mainToken(NodeId(child))), static_cast<uint32_t>(natInfo.size()));
      NatureInfo ni;
      ni.node = NodeId(child);
      ni.nameTok = ast.mainToken(NodeId(child));
      natInfo.push_back(ni);
    }
  ScopeTable<uint32_t> accessNames;  // access function name -> the nature token that defines it
  // The nature a parent expression names: `n` or `discipline.potential` / `discipline.flow`.
  auto parentNature = [&](NodeId value) -> int {
    if (ast.kind(value) == NodeKind::Ident) {
      const uint32_t* k = natIndex.find(an.sym(ast.mainToken(value)));
      if (k && natInfo[*k].done) return static_cast<int>(*k);
      ctx.diags.report(DiagId::SemaUnknownName, an.span(value))
          .arg("nature")
          .arg(an.text(ast.mainToken(value)))
          .label("no nature with this name is declared above");
      return -1;
    }
    if (ast.kind(value) == NodeKind::Member) {
      NodeId base = ast.lhsNode(value);
      const HGlobals::Decl* d = out.findDiscipline(an.sym(ast.mainToken(base)));
      TK which = ctx.ts.kind(ast.mainToken(value));
      if (!d) {
        ctx.diags.report(DiagId::SemaUnknownName, an.span(base))
            .arg("discipline")
            .arg(an.text(ast.mainToken(base)))
            .label("no discipline with this name is declared above");
        return -1;
      }
      if (which != TK::KwPotential && which != TK::KwFlow) {  // LRM 3.6.1.2
        ctx.diags.report(DiagId::SemaBadNatureAttribute, DiagSpan::token(ast.mainToken(value)))
            .arg("parent nature")
            .arg("`potential` or `flow` of the discipline")
            .label("not `potential` or `flow`");
        return -1;
      }
      InternPool::DisciplineKey dk = ctx.pool.discipline(d->id);
      InternId nat = which == TK::KwPotential ? dk.potential : dk.flow;
      if (!nat.valid()) {
        ctx.diags.report(DiagId::SemaBadNatureAttribute, an.span(value))
            .arg("parent nature")
            .arg("a nature the discipline binds")
            .label("the discipline binds no such nature");
        return -1;
      }
      Symbol natName = ctx.pool.nature(nat).name;
      for (size_t k = 0; k < natInfo.size(); ++k)
        if (natInfo[k].done && natInfo[k].key.name == natName) {
          return static_cast<int>(k);
        }
      return -1;
    }
    return -1;
  };
  auto natureDecl = [&](NodeId n) {
    uint32_t idx = *natIndex.find(an.sym(ast.mainToken(n)));
    NatureInfo& ni = natInfo[idx];
    if (ni.node != n) return;  // a second declaration of the same name: already reported
    ni.key.name = an.sym(ni.nameTok);
    ni.root = static_cast<int>(idx);
    bool hasUnits = false, hasAccess = false, hasAbstol = false;
    ScopeTable<uint32_t> seen;  // attribute names given
    InternId parentAbstol;
    for (uint32_t a : ast.list(n)) {
      NodeId attr(a), value = ast.lhsNode(attr);
      if (ast.kind(attr) != NodeKind::NatureAttr) continue;
      uint32_t attrTok = ast.mainToken(attr);
      if (ctx.ts.kind(attrTok) == TK::Colon) {  // derived nature
        int p = parentNature(value);
        if (p < 0) continue;
        if (ast.kind(value) == NodeKind::Member) {  // the discipline may override the abstol it binds
          NodeId base = ast.lhsNode(value);
          InternPool::DisciplineKey dk = ctx.pool.discipline(out.findDiscipline(an.sym(ast.mainToken(base)))->id);
          InternId nat = ctx.ts.kind(ast.mainToken(value)) == TK::KwPotential ? dk.potential : dk.flow;
          parentAbstol = ctx.pool.nature(nat).abstol;
        }
        ni.parent = p;
        ni.root = natInfo[p].root;
        ni.key.access = natInfo[p].key.access;
        ni.key.units = natInfo[p].key.units;
        ni.key.abstol = parentAbstol.valid() ? parentAbstol : natInfo[p].key.abstol;
        ni.ddt = natInfo[p].ddt;
        ni.idt = natInfo[p].idt;
        hasUnits = hasAccess = hasAbstol = true;
        continue;
      }
      Symbol attrName = an.sym(attrTok);
      if (const uint32_t* prev = seen.find(attrName)) {  // LRM 3.6.1.3
        ctx.diags.report(DiagId::SemaRedefinition, DiagSpan::token(attrTok))
            .arg("nature attribute")
            .arg(an.text(attrTok))
            .label("given twice")
            .secondary(DiagSpan::token(*prev), "first given here");
        continue;
      }
      seen.insert(attrName, attrTok);
      auto bad = [&](const char* want) {
        if (ast.kind(value) != NodeKind::Error)
          ctx.diags.report(DiagId::SemaBadNatureAttribute, an.span(value))
              .arg(an.text(attrTok))
              .arg(want)
              .label("wrong kind of value");
      };
      auto immutable = [&]() {  // LRM 3.6.1.2: a derived nature keeps the units and the access of its parent
        ctx.diags.report(DiagId::SemaBadNatureAttribute, DiagSpan::token(attrTok))
            .arg(an.text(attrTok))
            .arg("no new value: a derived nature inherits it from its parent")
            .label("cannot be changed in a derived nature");
      };
      auto natureRef = [&](int& target, uint32_t& tokOut) {
        if (ast.kind(value) != NodeKind::Ident) return bad("the name of a nature");
        const uint32_t* k = natIndex.find(an.sym(ast.mainToken(value)));
        if (!k) {
          ctx.diags.report(DiagId::SemaUnknownName, an.span(value))
              .arg("nature")
              .arg(an.text(ast.mainToken(value)))
              .label("no nature with this name");
          return;
        }
        target = static_cast<int>(*k);
        tokOut = ast.mainToken(value);
      };
      switch (ctx.ts.kind(attrTok)) {
        case TK::KwUnits:
          if (ni.parent >= 0) {
            immutable();
          } else if (ast.kind(value) == NodeKind::StringLit) {
            std::string_view t = an.text(ast.mainToken(value));
            ni.key.units = ctx.strings.intern(t.substr(1, t.size() >= 2 ? t.size() - 2 : 0));
            hasUnits = true;
          } else {
            hasUnits = true;
            bad("a string such as \"V\"");
          }
          break;
        case TK::KwAccess:
          if (ni.parent >= 0) {
            immutable();
          } else if (ast.kind(value) == NodeKind::Ident) {
            ni.key.access = an.sym(ast.mainToken(value));
            hasAccess = true;
            if (const uint32_t* prev = accessNames.find(ni.key.access))  // LRM 3.6.1.2: access names are unique
              ctx.diags.report(DiagId::SemaRedefinition, an.span(value))
                  .arg("access function")
                  .arg(an.text(ast.mainToken(value)))
                  .label("another nature already uses this access function")
                  .secondary(DiagSpan::token(*prev), "that nature");
            else
              accessNames.insert(ni.key.access, ni.nameTok);
          } else
            bad("an identifier such as `V`");
          break;
        case TK::KwAbstol: {
          Ctx c;
          c.mode = Ctx::Constant;
          HExprId e = an.expr(value, c);
          ConstValue v;
          hasAbstol = true;  // a wrong value is reported as such, not as a missing one
          if (!an.isError(e) && scratch.type(e) == Type::String)
            bad("a constant number");
          else if (an.constValue(e, v))
            ni.key.abstol = ctx.pool.getReal(v.asReal());
          break;
        }
        case TK::KwDdtNature: natureRef(ni.ddt, ni.ddtTok); break;
        case TK::KwIdtNature: natureRef(ni.idt, ni.idtTok); break;
        default: {  // a user-defined attribute: any constant expression (LRM 3.6.1.3)
          Ctx c;
          c.mode = Ctx::Constant;
          HExprId e = an.expr(value, c);
          if (!an.isError(e) && scratch.type(e) != Type::String) {
            ConstValue v;
            an.constValue(e, v);
          }
          break;
        }
      }
    }
    if (ni.parent < 0) {  // LRM 3.6.1.2: a base nature defines units, access and abstol
      const char* missing = !hasUnits ? "units" : !hasAccess ? "access" : !hasAbstol ? "abstol" : nullptr;
      if (missing)
        ctx.diags.report(DiagId::SemaNatureMissing, DiagSpan::token(ni.nameTok))
            .arg(an.text(ni.nameTok))
            .arg(missing)
            .label("a base nature defines `units`, `access` and `abstol`");
    }
    ni.done = true;
    out.natures.push_back(HGlobals::Decl{ni.key.name, ctx.pool.getNature(ni.key), n});
  };
  // ddt_nature / idt_nature of a derived nature: related to (derived from the same base
  // nature as) the parent's; a nature without one counts as its own (LRM 3.6.1.2).
  auto checkTimeNatures = [&]() {
    for (NatureInfo& ni : natInfo) {
      if (!ni.done || ni.parent < 0) continue;
      const NatureInfo& p = natInfo[ni.parent];
      auto related = [&](int child, int parentTarget, int parentSelf) {
        int want = parentTarget >= 0 ? parentTarget : parentSelf;
        int c = child;
        return natInfo[c].root == natInfo[want].root;
      };
      if (ni.ddtTok && ni.ddt >= 0 && natInfo[ni.ddt].done && !related(ni.ddt, p.ddt, ni.parent))
        ctx.diags.report(DiagId::SemaBadNatureAttribute, DiagSpan::token(ni.ddtTok))
            .arg("ddt_nature")
            .arg("a nature related to the parent's ddt_nature")
            .label("not derived from the same base nature");
      if (ni.idtTok && ni.idt >= 0 && natInfo[ni.idt].done && !related(ni.idt, p.idt, ni.parent))
        ctx.diags.report(DiagId::SemaBadNatureAttribute, DiagSpan::token(ni.idtTok))
            .arg("idt_nature")
            .arg("a nature related to the parent's idt_nature")
            .label("not derived from the same base nature");
    }
  };

  // ---- disciplines (LRM 3.6.2) --------------------------------------------------------------
  auto disciplineDecl = [&](NodeId n) {
    InternPool::DisciplineKey key;
    key.name = an.sym(ast.mainToken(n));
    uint32_t potTok = 0, flowTok = 0;
    struct Override {
      uint32_t attrTok;
      NodeId value;
    };
    std::vector<Override> overrides;
    std::vector<std::pair<uint64_t, uint32_t>> seen;  // (which nature << 32 | attribute name, token)
    uint32_t domainTok = 0;                           // `domain discrete`
    for (uint32_t i : ast.list(n)) {
      NodeId item(i);
      if (ast.kind(item) == NodeKind::NatureAttr) {
        uint32_t attrTok = ast.mainToken(item);
        bool isOverride = attrTok >= 2 && ctx.ts.kind(attrTok - 1) == TK::Dot;
        uint64_t nameKey =
            (isOverride ? uint64_t(ctx.ts.kind(attrTok - 2) == TK::KwPotential ? 1 : 2) << 32 : 0) | an.sym(attrTok).v;
        auto prev = std::find_if(seen.begin(), seen.end(), [&](const auto& e) { return e.first == nameKey; });
        if (prev != seen.end()) {
          ctx.diags.report(DiagId::SemaRedefinition, DiagSpan::token(attrTok))
              .arg("discipline attribute")
              .arg(an.text(attrTok))
              .label("given twice")
              .secondary(DiagSpan::token(prev->second), "first given here");
          continue;
        }
        seen.emplace_back(nameKey, attrTok);
        if (isOverride) {
          overrides.push_back(Override{attrTok, ast.lhsNode(item)});
          continue;
        }
        Ctx c;  // a user-defined attribute: a constant expression (LRM 3.6.2.7)
        c.mode = Ctx::Constant;
        HExprId e = an.expr(ast.lhsNode(item), c);
        if (!an.isError(e) && scratch.type(e) != Type::String) {
          ConstValue v;
          an.constValue(e, v);
        }
        continue;
      }
      if (ast.kind(item) != NodeKind::DisciplineItem) continue;
      uint32_t valueTok = ast.lhs(item);
      TK what = ctx.ts.kind(ast.mainToken(item));
      if (what == TK::KwDomain) {
        key.continuous = ctx.ts.kind(valueTok) == TK::KwContinuous;
        if (!key.continuous) domainTok = valueTok;
        continue;
      }
      const HGlobals::Decl* nat = out.findNature(an.sym(valueTok));
      if (!nat) {
        auto b = ctx.diags.report(DiagId::SemaUnknownName, DiagSpan::token(valueTok));
        b.arg("nature").arg(an.text(valueTok)).label("no nature with this name is declared above");
        std::vector<std::string_view> cands;
        for (const HGlobals::Decl& d : out.natures) cands.push_back(ctx.strings.str(d.name));
        std::string guess = Analyzer::closest(an.text(valueTok), cands);
        if (!guess.empty()) b.help("a similar name exists: `" + guess + "`");
        continue;
      }
      if (const uint32_t first =
              what == TK::KwPotential ? potTok : flowTok) {  // LRM 3.6.2.1: a discipline binds one nature as each
        ctx.diags.report(DiagId::SemaRedefinition, DiagSpan::token(valueTok))
            .arg(what == TK::KwPotential ? "potential nature" : "flow nature")
            .arg(an.text(valueTok))
            .label("the discipline binds another already")
            .secondary(DiagSpan::token(first), "bound here");
        continue;
      }
      (what == TK::KwPotential ? key.potential : key.flow) = nat->id;
      (what == TK::KwPotential ? potTok : flowTok) = valueTok;
    }
    if (domainTok && !key.continuous && (key.potential.valid() || key.flow.valid()))  // LRM 3.6.2.2
      ctx.diags.report(DiagId::SemaBadNatureAttribute, DiagSpan::token(domainTok))
          .arg("domain")
          .arg("`continuous` for a discipline that binds natures")
          .label("a discrete discipline binds no potential or flow nature (LRM 3.6.2.2)");
    if (key.potential.valid() && key.potential == key.flow)  // LRM 3.6.2.3
      ctx.diags.report(DiagId::SemaBadNatureAttribute, DiagSpan::token(flowTok))
          .arg("flow")
          .arg("a nature other than the potential nature")
          .label("the same nature is bound as potential and as flow")
          .secondary(DiagSpan::token(potTok), "bound as potential here");
    for (const Override& o : overrides) {  // LRM 3.6.2.5: `potential.abstol = ...` changes the bound nature
      bool pot = ctx.ts.kind(o.attrTok - 2) == TK::KwPotential;
      InternId& nat = pot ? key.potential : key.flow;
      if (!nat.valid()) {
        ctx.diags.report(DiagId::SemaBadNatureAttribute, DiagSpan::token(o.attrTok - 2))
            .arg(pot ? "potential" : "flow")
            .arg("a nature bound by this discipline")
            .label(std::string("the discipline binds no ") + (pot ? "potential" : "flow") + " nature");
        continue;
      }
      InternPool::NatureKey nk = ctx.pool.nature(nat);
      if (ctx.ts.kind(o.attrTok) == TK::KwAbstol) {
        Ctx c;
        c.mode = Ctx::Constant;
        HExprId e = an.expr(o.value, c);
        ConstValue v;
        if (an.constValue(e, v) && v.isNumeric()) nk.abstol = ctx.pool.getReal(v.asReal());
        nat = ctx.pool.getNature(nk);
      } else if (ctx.ts.kind(o.attrTok) == TK::KwUnits || ctx.ts.kind(o.attrTok) == TK::KwAccess) {
        ctx.diags.report(DiagId::SemaBadNatureAttribute, DiagSpan::token(o.attrTok))
            .arg(an.text(o.attrTok))
            .arg("no new value: a discipline can override `abstol` and user attributes")
            .label("cannot be overridden");
      }
    }
    out.disciplines.push_back(HGlobals::Decl{key.name, ctx.pool.getDiscipline(key), n});
  };

  for (uint32_t child : ast.list(NodeId(0))) {
    NodeId n(child);
    uint32_t nameTok = ast.mainToken(n);
    switch (ast.kind(n)) {
      case NodeKind::Module: declare(nameTok, "module"); break;
      case NodeKind::NatureDecl: {
        if (!declare(nameTok, "nature")) break;
        natureDecl(n);
        break;
      }
      case NodeKind::DisciplineDecl: {
        if (!declare(nameTok, "discipline")) break;
        disciplineDecl(n);
        break;
      }
      default: break;
    }
  }
  checkTimeNatures();
}

void analyzeModule(SemaContext& ctx, const HGlobals& globals, NodeId moduleNode, uint64_t stableId, HModule& out) {
  ScratchScope scratch;
  // The module is built in tables that every module of the thread reuses, then copied into
  // tables of its exact size: one allocation per table instead of one per doubling.
  static thread_local HModule work;
  Analyzer(ctx, globals, work, scratchScope()).runModule(moduleNode, stableId);
  out = HModule();
  out.takeExact(work);
  constexpr uint32_t kKeptExprs = 1u << 16;  // one huge module does not hold its memory for the rest of the run
  if (out.exprs.size() > kKeptExprs) work = HModule();
}

}  // namespace vams
