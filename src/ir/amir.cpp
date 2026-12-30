#include "vams/ir/amir.h"

#include "vams/base/int_semantics.h"
#include "vams_gm.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>

namespace vams {

using ir::Operand;

// ---- semantics of the arithmetic ops ---------------------------------------------------------
namespace {
// The integer a bitwise op works on. Defined for every double, so that folding or
// interpreting `~x` can never be undefined behaviour inside the compiler: NaN gives 0,
// values beyond 64 bits saturate.
long long bitsOperand(double x) {
  if (!(x == x)) return 0;
  if (x >= 9223372036854775808.0) return std::numeric_limits<long long>::max();
  if (x <= -9223372036854775808.0) return std::numeric_limits<long long>::min();
  return static_cast<long long>(x);
}
}  // namespace

// EXTEND(amir-op): the value of a new arithmetic AMIR op.
namespace {
int64_t evalLong(AOp op, int64_t x, int64_t y) {
  switch (op) {
    case AOp::Neg: return subInt64(0, x);
    case AOp::LogNot: return x == 0;
    case AOp::BitNot: return ~x;
    case AOp::Add: return addInt64(x, y);
    case AOp::Sub: return subInt64(x, y);
    case AOp::Mul: return mulInt64(x, y);
    case AOp::Div: return divInt64(x, y);
    case AOp::Mod: return modInt64(x, y);
    case AOp::Pow: return powInt64(x, y);
    case AOp::CmpLt: return x < y;
    case AOp::CmpLe: return x <= y;
    case AOp::CmpGt: return x > y;
    case AOp::CmpGe: return x >= y;
    case AOp::CmpEq: return x == y;
    case AOp::CmpNe: return x != y;
    case AOp::LogAnd: return x != 0 && y != 0;
    case AOp::LogOr: return x != 0 || y != 0;
    case AOp::BitAnd: return x & y;
    case AOp::BitOr: return x | y;
    case AOp::BitXor: return x ^ y;
    case AOp::Shl: return shlInt64(x, y);
    case AOp::LShr: return lshrInt64(x, y);
    case AOp::AShr: return ashrInt64(x, y);
    case AOp::UDiv: return udivInt64(x, y);
    case AOp::UMod: return umodInt64(x, y);
    default: ice("evalArith: this op has no 64-bit integer value");
  }
}
}  // namespace

double evalConvert(Type from, Type to, double x) {
  if (from == to) return x;
  switch (to) {
    case Type::Long: return longSlot(from == Type::Real ? realToInt64(x) : static_cast<int64_t>(wrapInt32(x)));
    case Type::Integer:
      return from == Type::Long ? static_cast<double>(wrapInt32(longOf(x))) : static_cast<double>(realToInt32(x));
    case Type::Real: return from == Type::Long ? static_cast<double>(longOf(x)) : x;
    default: return x;
  }
}

double evalArith(AOp op, Type type, double x, double y) {
  if (type == Type::Long) return longSlot(evalLong(op, longOf(x), longOf(y)));
  bool integer = type == Type::Integer;
  if (integer) {  // 32-bit two's complement (LRM 3.2)
    switch (op) {
      case AOp::Neg: return wrapInt32(-x);
      case AOp::Add: return wrapInt32(x + y);
      case AOp::Sub: return wrapInt32(x - y);
      case AOp::Mul:
        return wrapInt32(static_cast<double>(wrapInt32(static_cast<int64_t>(x) * static_cast<int64_t>(y))));
      case AOp::Div: return y == 0.0 ? 0.0 : wrapInt32(std::trunc(x / y));
      case AOp::Pow: return static_cast<double>(powInt32(static_cast<int64_t>(x), static_cast<int64_t>(y)));
      case AOp::Mod:
        return vams_gm_fmod(x, y) + 0.0;  // an integer has no -0; NaN by 0, a domain error where one is reported
      case AOp::RealToInt: return static_cast<double>(realToInt32(x));
      default: break;
    }
  }
  switch (op) {
    case AOp::Neg: return -x;
    case AOp::LogNot: return x == 0.0;
    case AOp::BitNot: return static_cast<double>(~bitsOperand(x));
    case AOp::IntToReal: return x;
    case AOp::RealToInt:
      return std::round(x);  // half away from zero, as llvm.round in generated code; defined for every x
    case AOp::Add: return x + y;
    case AOp::Sub: return x - y;
    case AOp::Mul: return x * y;
    case AOp::Div: return integer ? std::trunc(x / y) : x / y;
    case AOp::Mod: return vams_gm_fmod(x, y);
    case AOp::Pow: return vams_gm_pow(x, y);
    case AOp::CmpLt: return x < y;
    case AOp::CmpLe: return x <= y;
    case AOp::CmpGt: return x > y;
    case AOp::CmpGe: return x >= y;
    case AOp::CmpEq: return x == y;
    case AOp::CmpNe: return x != y;
    case AOp::LogAnd: return x != 0.0 && y != 0.0;
    case AOp::LogOr: return x != 0.0 || y != 0.0;
    case AOp::BitAnd: return static_cast<double>(bitsOperand(x) & bitsOperand(y));
    case AOp::BitOr: return static_cast<double>(bitsOperand(x) | bitsOperand(y));
    case AOp::BitXor: return static_cast<double>(bitsOperand(x) ^ bitsOperand(y));
    default: ice("evalArith: this op has no arithmetic value (add a case for a new arithmetic op)");
  }
}

// ---- AmirBuilder -------------------------------------------------------------------------------
namespace {
bool isPosZero(double v) {
  return v == 0.0 && !std::signbit(v);
}
bool isNegZero(double v) {
  return v == 0.0 && std::signbit(v);
}
uint64_t constHash(uint64_t bits) {
  return (bits ^ (bits >> 32)) * 0x9e3779b97f4a7c15ull;
}  // the top bits are used
}  // namespace

AmirBuilder::AmirBuilder(AmirModule& m, bool simplify, FpModel fp, size_t expected)
    : m_(m), b_(m.body, kAmirDialect, true, expected), simplify_(simplify), fp_(fp), constIndex_(32) {
  m_.consts.clear();
  constant(0.0);  // %0 = const 0
  inst(0).flags = ir::kPinned;
}

// The constant table is keyed by bit pattern, so -0.0 and each NaN stay distinct.
uint32_t AmirBuilder::constant(double v, Type type) {
  const uint64_t bits = std::bit_cast<uint64_t>(v);
  const double* consts = m_.consts.data();
  uint32_t& slot =
      constIndex_.probe(constHash(bits), [&](uint32_t i) { return std::bit_cast<uint64_t>(consts[i]) == bits; });
  uint32_t index = slot;
  if (index == IdTable::kEmpty) {
    slot = index = static_cast<uint32_t>(m_.consts.size());
    m_.consts.push_back(v);
    constIndex_.added([this](uint32_t k) { return constHash(std::bit_cast<uint64_t>(m_.consts[k])); });
  }
  return b_.emit(static_cast<uint8_t>(AOp::Const), type, index);
}

uint32_t AmirBuilder::stringConstant(std::string_view text) {
  uint32_t index = kNone32;
  for (uint32_t i = 0; i < m_.strings.size() && index == kNone32; ++i)
    if (m_.strings[i] == text) index = i;
  if (index == kNone32) {
    index = static_cast<uint32_t>(m_.strings.size());
    m_.strings.emplace_back(text);
  }
  return constant(static_cast<double>(index), Type::String);
}

uint32_t AmirBuilder::effect(AOp op, uint32_t a, uint32_t b, uint32_t c, uint32_t origin) {
  return b_.emit(static_cast<uint8_t>(op), Type::Void, a, b, c, origin);
}

// The prover behind the folds that are not legal for every input. It only reads the
// structure of a value (a few levels deep), so a fact holds for every operating point.
// EXTEND(amir-op): what is known about the result of a new op, if anything.
uint8_t AmirBuilder::facts(uint32_t id, int depth) const {
  if (id == kNone32 || id >= m_.body.insts.size()) return 0;
  const ir::Inst& i = m_.body.insts[id];
  AOp op = static_cast<AOp>(i.op);
  if (i.type == Type::Long) return 0;  // bits, not a number
  switch (op) {
    case AOp::Const: {
      double v = m_.consts[i.a];
      uint8_t f = 0;
      if (std::isfinite(v)) f |= kFinite;
      if (std::isnan(v) || !std::signbit(v)) f |= kSignClear;
      if (!isNegZero(v)) f |= kNotNegZero;
      if (isPosZero(v) || v == 1.0) f |= kBoolean;
      return f;
    }
    case AOp::CmpLt:
    case AOp::CmpLe:
    case AOp::CmpGt:
    case AOp::CmpGe:
    case AOp::CmpEq:
    case AOp::CmpNe:
    case AOp::LogAnd:
    case AOp::LogOr:
    case AOp::Same:
    case AOp::Turn:                                                          // its value is 0
    case AOp::LogNot: return kFinite | kSignClear | kNotNegZero | kBoolean;  // +0.0 or 1.0
    case AOp::BitAnd:
    case AOp::BitOr:
    case AOp::BitXor:
    case AOp::BitNot: return kFinite | kNotNegZero;  // converted from a 64-bit integer
    default: break;
  }
  if (depth <= 0) return 0;
  auto of = [&](uint32_t v) {
    return facts(v, depth - 1);
  };
  switch (op) {
    case AOp::IntToReal: return of(i.a);
    case AOp::Phi: return of(i.a) & of(i.b);
    case AOp::Select: return of(i.b) & of(i.c);  // one of its arms
    case AOp::Add: {                             // a sum is -0.0 only if both terms are
      uint8_t fa = of(i.a), fb = of(i.b);
      uint8_t f = fa & fb & kSignClear;
      return ((fa | fb) & kNotNegZero) ? f | kNotNegZero : f;
    }
    case AOp::Mul:
      if (i.a == i.b) return kSignClear | kNotNegZero;  // a square
      return (of(i.a) & of(i.b) & kSignClear) ? kSignClear | kNotNegZero : 0;
    case AOp::Call:
      switch (static_cast<Builtin>(i.a)) {
        case Builtin::Abs: return static_cast<uint8_t>(kSignClear | kNotNegZero | (of(i.b) & kFinite));
        case Builtin::Exp:
        case Builtin::Limexp: return kSignClear | kNotNegZero;
        case Builtin::Min:
        case Builtin::Max: return of(i.b) & of(i.c);  // one of its arguments
        default: return 0;
      }
    default: return 0;
  }
}

// `id != 0` as a value that is +0.0 or 1.0.
uint32_t AmirBuilder::truth(uint32_t id, uint16_t flags) {
  if (facts(id) & kBoolean) return id;
  return value(AOp::CmpNe, Type::Integer, id, zero(), kNone32, 0, flags);
}

// A logic operand and a select condition are only tested against zero, so `x != 0` in that position is x.
uint32_t AmirBuilder::tested(uint32_t id) const {
  for (;;) {
    const ir::Inst& i = m_.body.insts[id];
    double zero = 1.0;
    if (static_cast<AOp>(i.op) != AOp::CmpNe || i.type == Type::Long) return id;
    if (isConst(i.b, &zero) && zero == 0.0)
      id = i.a;
    else if (isConst(i.a, &zero) && zero == 0.0)
      id = i.b;
    else
      return id;
  }
}

// EXTEND(amir-op): folding rules and algebraic identities for a new op go here. Every
// rule must hold bit for bit for all inputs (see the class comment in amir.h), or ask
// facts() / fp_ first. Returns the replacement, or kNone32 to emit the instruction
// (whose operands it may have replaced by equivalent ones). A replacement that is a new
// instruction gets the request's `flags`.
uint32_t AmirBuilder::simplified(AOp op, Type type, uint32_t& a, uint32_t& b, uint32_t& c, uint16_t flags) {
  const ir::OpInfo& oi = kAmirOps[idx(op)];
  const bool logic = op == AOp::LogAnd || op == AOp::LogOr || op == AOp::LogNot || op == AOp::Select;
  if (logic) a = tested(a);
  if (op == AOp::LogAnd || op == AOp::LogOr) b = tested(b);
  double x = 0, y = 0;
  const bool ca = oi.a == Operand::V && isConst(a, &x), cb = oi.b == Operand::V && isConst(b, &y);
  const bool unary = oi.a == Operand::V && oi.b == Operand::X;
  const bool binary = oi.a == Operand::V && oi.b == Operand::V && oi.c == Operand::X;
  // Conversions and 64-bit integers (bits in the double slot): constants fold, nothing else.
  if (op == AOp::Cvt) return ca ? constant(evalConvert(m_.body.insts[a].type, type, x), type) : kNone32;
  if (op == AOp::Bitcast) return ca ? constant(x, type) : kNone32;
  if (op == AOp::Same)
    return ca && cb ? constant(std::bit_cast<uint64_t>(x) == std::bit_cast<uint64_t>(y) ? 1.0 : 0.0, type) : kNone32;
  if (type == Type::Long && op != AOp::Phi && op != AOp::Select) {
    if (unary && ca) return constant(evalArith(op, type, x, 0), type);
    if (binary && ca && cb) return constant(evalArith(op, type, x, y), type);
    return kNone32;
  }
  if (!ca && !cb && !logic) {  // only a phi and a negation have a rule without a constant operand
    if (op == AOp::Phi) return a == b ? a : kNone32;
    if (op == AOp::Neg && static_cast<AOp>(m_.body.insts[a].op) == AOp::Neg) return m_.body.insts[a].a;
    return kNone32;
  }

  switch (op) {
    case AOp::Phi: return a == b ? a : kNone32;
    case AOp::Select: return simplifiedSelect(type, a, b, c, flags);
    case AOp::Call: {
      const Builtin bi = static_cast<Builtin>(a);
      double p = 0, q = 0;
      if (info(bi).cls != BuiltinClass::Math || !isConst(b, &p) || (c != kNone32 && !isConst(c, &q))) return kNone32;
      const double v = evalBuiltin(bi, p, q);
      // As AmirMachine: abs(-2147483648) is itself.
      return constant(type == Type::Integer ? wrapInt32(std::trunc(v)) : v, type);
    }
    case AOp::Ddt: return kNone32;  // never folded: its state must exist even for a constant operand
    case AOp::LogAnd:
    case AOp::LogOr:
      if (ca && cb) return constant(evalArith(op, type, x, y), type);
      if (ca || cb) {  // the constant decides, or leaves the other operand's truth
        const bool decides = ((ca ? x : y) != 0.0) == (op == AOp::LogOr);
        return decides ? constant(op == AOp::LogOr ? 1.0 : 0.0, type) : truth(ca ? b : a, flags);
      }
      return a == b ? truth(a, flags) : kNone32;
    default:
      // An operation on constants is a constant, whatever it yields: 1 / 0 is the
      // infinity and ln(-1) the NaN the model would compute. (The back end relies on
      // this: a value known at compile time must be a `const` when it gets there.)
      if (unary && ca) return constant(evalArith(op, type, x, 0), type);
      if (binary && ca && cb) return constant(evalArith(op, type, x, y), type);
      return simplifiedArith(op, type, a, b, ca ? &x : nullptr, cb ? &y : nullptr, flags);
  }
}

uint32_t AmirBuilder::simplifiedSelect(Type type, uint32_t a, uint32_t b, uint32_t c, uint16_t flags) {
  double x = 0, arm = 0;
  if (isConst(a, &x)) return (m_.body.insts[a].type == Type::Long ? longOf(x) != 0 : x != 0.0) ? b : c;
  if (b == c) return b;
  if (type == Type::Integer) {  // logic written as a choice (what if-conversion makes of && and ||)
    if (isConst(c, &arm) && isPosZero(arm) && (facts(b) & kBoolean))
      return value(AOp::LogAnd, type, a, b, kNone32, 0, flags);  // a ? b : 0
    if (isConst(b, &arm) && arm == 1.0 && (facts(c) & kBoolean))
      return value(AOp::LogOr, type, a, c, kNone32, 0, flags);  // a ? 1 : c
  }
  return kNone32;
}

// A real or 32-bit operation with one constant operand: `ka` or `kb`, null for the other.
uint32_t AmirBuilder::simplifiedArith(AOp op, Type type, uint32_t a, uint32_t b, const double* ka, const double* kb,
                                      uint16_t flags) {
  const bool ca = ka != nullptr, cb = kb != nullptr;
  const double x = ca ? *ka : 0.0, y = cb ? *kb : 0.0;
  auto dropsPosZero = [&](uint32_t other) {
    return fp_ == FpModel::Fast || (facts(other) & kNotNegZero) != 0;
  };
  auto zeroProduct = [&](uint32_t other) {
    return fp_ == FpModel::Fast || (facts(other) & (kFinite | kSignClear)) == (kFinite | kSignClear);
  };
  switch (op) {
    case AOp::Add:
      if (ca && isNegZero(x)) return b;  // -0 + b is b, for every b
      if (cb && isNegZero(y)) return a;
      if (ca && isPosZero(x) && dropsPosZero(b)) return b;  // +0 + b is b unless b is -0
      if (cb && isPosZero(y) && dropsPosZero(a)) return a;
      break;
    case AOp::Sub:
      if (cb && isPosZero(y)) return a;                     // a - +0 is a, for every a
      if (cb && isNegZero(y) && dropsPosZero(a)) return a;  // a - -0 is a + +0
      break;
    case AOp::Mul:
      if (ca && x == 1.0) return b;
      if (cb && y == 1.0) return a;
      if (ca && x == -1.0) return value(AOp::Neg, type, b, kNone32, kNone32, 0, flags);
      if (cb && y == -1.0) return value(AOp::Neg, type, a, kNone32, kNone32, 0, flags);
      if (ca && x == 0.0 && zeroProduct(b)) return constant(x, type);  // keeps the sign of the zero
      if (cb && y == 0.0 && zeroProduct(a)) return constant(y, type);
      break;
    case AOp::Div:
      // An Integer division truncates: x / 1 is x only for an operand that is an integer.
      if (type == Type::Integer && m_.body.insts[a].type != Type::Integer) break;
      if (cb && y == 1.0) return a;
      if (cb && y == -1.0) return value(AOp::Neg, type, a, kNone32, kNone32, 0, flags);
      break;
    case AOp::Pow:
      if (cb && y == 1.0) return a;
      break;
    default: break;
  }
  return kNone32;
}

namespace {
// Which instructions the simplifier has a rule for, per op: one without a constant
// operand (bit 0), or one with a constant in slot a (bit 1) or b (bit 2).
constexpr auto kRules = [] {
  std::array<uint8_t, idx(AOp::Count_)> t{};
  for (size_t i = 0; i < t.size(); ++i)
    t[i] = static_cast<uint8_t>((kAmirOps[i].a == Operand::V ? 2 : 0) | (kAmirOps[i].b == Operand::V ? 4 : 0));
  for (AOp op : {AOp::Phi, AOp::Neg, AOp::Select, AOp::LogAnd, AOp::LogOr, AOp::LogNot}) t[idx(op)] |= 1;
  return t;
}();
}  // namespace

uint32_t AmirBuilder::value(AOp op, Type type, uint32_t a, uint32_t b, uint32_t c, uint32_t origin, uint16_t flags) {
  if (simplify_) {
    const uint32_t rules = kRules[idx(op)];
    const ir::Inst* insts = m_.body.insts.data();
    auto constant = [&](uint32_t id) {
      return static_cast<uint32_t>(static_cast<AOp>(insts[id].op) == AOp::Const);
    };
    // Slots that hold no value look at instruction 0 instead: one test, no chain of branches.
    const uint32_t constA = constant(rules & 2 ? a : 0) << 1, constB = constant(rules & 4 ? b : 0) << 2;
    if (rules & (1 | constA | constB))
      if (uint32_t replacement = simplified(op, type, a, b, c, flags); replacement != kNone32) return replacement;
  }
  return b_.emit(static_cast<uint8_t>(op), type, a, b, c, origin, flags);
}

namespace {

// A string constant as it is printed in a dump: quoted, with the escapes of a literal.
std::string quoteString(std::string_view s) {
  std::string out = "\"";
  for (char c : s) {
    if (c == '\n')
      out += "\\n";
    else if (c == '\t')
      out += "\\t";
    else if (c == '"' || c == '\\')
      (out += '\\') += c;
    else
      out += c;
  }
  return out + "\"";
}

ir::DialectHooks amirHooks(const AmirModule& m, const StringInterner* strings) {
  ir::DialectHooks hooks;
  hooks.limit = [&m](Operand k) -> uint32_t {
    switch (k) {
      case Operand::K: return static_cast<uint32_t>(m.consts.size());
      case Operand::P: return static_cast<uint32_t>(m.params.size());
      case Operand::N: return static_cast<uint32_t>(m.nets.size());
      case Operand::B: return static_cast<uint32_t>(kNumBuiltins);
      case Operand::S: return m.numStates;
      case Operand::T: return static_cast<uint32_t>(kNumSysTasks);
      case Operand::F: return static_cast<uint32_t>(m.flows.size());
      case Operand::M: return static_cast<uint32_t>(m.memory.size());
      default: return kNone32;
    }
  };
  hooks.print = [&m, strings](Operand k, uint32_t v, const ir::Inst& inst, std::string& out) {
    switch (k) {
      case Operand::K:
        if (inst.type == Type::String)
          out += quoteString(m.strings[static_cast<size_t>(m.consts[v])]);
        else
          out += formatReal(m.consts[v]);
        break;
      case Operand::T: out += std::string(kSysTasks[v].spelling); break;
      case Operand::M:
        out +=
            m.memory[v].name.valid() ? "$" + std::string(strings->str(m.memory[v].name)) : "$tmp" + std::to_string(v);
        break;
      case Operand::F: {
        auto net = [&](uint32_t n) {
          return n == kNone32 ? std::string("gnd") : std::string(strings->str(m.nets[n]));
        };
        out += "I(" + net(m.flows[v].pos) + ", " + net(m.flows[v].neg) + ")";
        break;
      }
      case Operand::P: out += std::string(strings->str(m.params[v])); break;
      case Operand::N: out += v == kNone32 ? std::string("gnd") : std::string(strings->str(m.nets[v])); break;
      case Operand::B: out += std::string(kBuiltins[v].spelling); break;
      case Operand::S: out += "state" + std::to_string(v); break;
      default: out += std::to_string(v); break;
    }
  };
  return hooks;
}

}  // namespace

void printAmir(const AmirModule& m, const StringInterner& strings, std::string& out) {
  out += "module " + std::string(strings.str(m.name)) + "  nets(";
  for (size_t i = 0; i < m.nets.size(); ++i) out += (i ? ", " : "") + std::string(strings.str(m.nets[i]));
  out += ")  params(";
  for (size_t i = 0; i < m.params.size(); ++i)
    out += (i ? ", " : "") + std::string(strings.str(m.params[i])) + "=" + formatReal(m.paramDefaults[i]);
  out += ")  states(" + std::to_string(m.numStates) + ")\n";
  ir::print(m.body, kAmirDialect, amirHooks(m, &strings), 2, out);
}

std::expected<void, std::string> verifyAmir(const AmirModule& m) {
  if (auto ok = ir::verify(m.body, kAmirDialect, amirHooks(m, nullptr)); !ok) return ok;
  const ir::Inst& zero = m.body.insts[0];
  if (static_cast<AOp>(zero.op) != AOp::Const || !(zero.flags & ir::kPinned) || m.consts.empty() ||
      m.consts[zero.a] != 0.0)
    return std::unexpected("AMIR: %0 must be the pinned `const 0`");
  return {};
}

uint64_t fingerprint(const AmirModule& m) {
  uint64_t h = ir::fingerprint(m.body);
  h = hashBytes(m.consts.data(), m.consts.size() * sizeof(double), h);
  h = hashBytes(m.paramDefaults.data(), m.paramDefaults.size() * sizeof(double), h);
  for (const std::string& s : m.strings) h = hashBytes(s.data(), s.size(), hashCombine(h, s.size()));
  for (const AmirModule::MemoryVar& v : m.memory)
    h = hashCombine(h, (uint64_t(v.name.v) << 32) ^ (uint64_t(v.count) << 8) ^ static_cast<uint64_t>(v.type));
  for (const AmirModule::FlowBranch& f : m.flows)
    h = hashCombine(h, (uint64_t(f.pos) << 32) ^ (uint64_t(f.neg) << 1) ^ f.probeOnly);
  return hashCombine(h, (uint64_t(m.numStates) << 32) | m.nets.size());
}

bool hasContributions(const AmirModule& m) {
  return std::ranges::any_of(m.body.insts, [](const ir::Inst& i) {
    const AOp op = static_cast<AOp>(i.op);
    return op == AOp::ContribFlow || op == AOp::ContribPotential || op == AOp::ContribKeyed ||
           op == AOp::ContribIndirect;
  });
}

}  // namespace vams
