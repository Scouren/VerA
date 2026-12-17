#include "vams/ir/amir.h"

#include <cmath>

namespace vams {

using ir::Operand;

// ---- semantics of the arithmetic ops ---------------------------------------------------------
// EXTEND(amir-op): the value of a new arithmetic AMIR op.
double evalArith(AOp op, Type type, double x, double y) {
  bool integer = type == Type::Integer;
  switch (op) {
    case AOp::Neg: return -x;
    case AOp::LogNot: return x == 0.0;
    case AOp::BitNot: return static_cast<double>(~static_cast<long long>(x));
    case AOp::IntToReal: return x;
    case AOp::RealToInt: return static_cast<double>(std::llround(x));
    case AOp::Add: return x + y;
    case AOp::Sub: return x - y;
    case AOp::Mul: return x * y;
    case AOp::Div: return integer ? std::trunc(x / y) : x / y;
    case AOp::Mod: return std::fmod(x, y);
    case AOp::Pow: return std::pow(x, y);
    case AOp::CmpLt: return x < y;
    case AOp::CmpLe: return x <= y;
    case AOp::CmpGt: return x > y;
    case AOp::CmpGe: return x >= y;
    case AOp::CmpEq: return x == y;
    case AOp::CmpNe: return x != y;
    case AOp::LogAnd: return x != 0.0 && y != 0.0;
    case AOp::LogOr: return x != 0.0 || y != 0.0;
    case AOp::BitAnd: return static_cast<double>(static_cast<long long>(x) & static_cast<long long>(y));
    case AOp::BitOr: return static_cast<double>(static_cast<long long>(x) | static_cast<long long>(y));
    case AOp::BitXor: return static_cast<double>(static_cast<long long>(x) ^ static_cast<long long>(y));
    default: ice("evalArith: this op has no arithmetic value (add a case for a new arithmetic op)");
  }
}

// ---- AmirBuilder -------------------------------------------------------------------------------
AmirBuilder::AmirBuilder(AmirModule& m, bool simplify) : m_(m), b_(m.body, kAmirDialect, true), simplify_(simplify) {
  m_.consts.clear();
  m_.consts.push_back(0.0);
  b_.emit(static_cast<uint8_t>(AOp::Const), Type::Real, 0, kNone32, kNone32, 0, ir::kPinned);   // %0 = const 0
}

uint32_t AmirBuilder::constant(double v, Type type) {
  uint32_t index = kNone32;
  for (uint32_t i = 0; i < m_.consts.size() && index == kNone32; ++i)
    if (std::bit_cast<uint64_t>(m_.consts[i]) == std::bit_cast<uint64_t>(v)) index = i;   // bitwise: keeps -0.0 and NaN distinct
  if (index == kNone32) {
    index = static_cast<uint32_t>(m_.consts.size());
    m_.consts.push_back(v);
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

bool AmirBuilder::isConst(uint32_t id, double* v) const {
  if (id == kNone32 || id >= m_.body.insts.size()) return false;
  const ir::Inst& i = m_.body.insts[id];
  if (static_cast<AOp>(i.op) != AOp::Const || i.type == Type::String) return false;   // a string constant is not a number to fold
  if (v) *v = m_.consts[i.a];
  return true;
}

uint32_t AmirBuilder::effect(AOp op, uint32_t a, uint32_t b, uint32_t c, uint32_t origin) {
  return b_.emit(static_cast<uint8_t>(op), Type::Void, a, b, c, origin);
}

// EXTEND(amir-op): folding rules and algebraic identities for a new op go here.
uint32_t AmirBuilder::value(AOp op, Type type, uint32_t a, uint32_t b, uint32_t c, uint32_t origin) {
  if (simplify_) {
    double x = 0, y = 0;
    const ir::OpInfo& oi = kAmirOps[idx(op)];
    bool ca = oi.a == Operand::V && isConst(a, &x);
    bool cb = oi.b == Operand::V && isConst(b, &y);
    bool unary = oi.a == Operand::V && oi.b == Operand::X;
    bool binary = oi.a == Operand::V && oi.b == Operand::V && oi.c == Operand::X;
    switch (op) {
      case AOp::Phi:
        if (a == b) return a;
        break;
      case AOp::Select:
        if (ca) return x != 0.0 ? b : c;
        if (b == c) return b;
        break;
      case AOp::Call: {
        Builtin bi = static_cast<Builtin>(a);
        double p = 0, q = 0;
        if (info(bi).cls == BuiltinClass::Math && isConst(b, &p) && (c == kNone32 || isConst(c, &q))) return constant(evalBuiltin(bi, p, q), type);
        break;
      }
      case AOp::Ddt:
        break;   // never folded: its state must exist even for a constant operand
      default:
        if (unary && ca) return constant(evalArith(op, type, x, 0), type);
        if (binary && ca && cb && !((op == AOp::Div || op == AOp::Mod) && y == 0.0)) return constant(evalArith(op, type, x, y), type);
        if (op == AOp::Add && ca && x == 0.0) return b;
        if ((op == AOp::Add || op == AOp::Sub) && cb && y == 0.0) return a;
        if (op == AOp::Mul && ca && x == 1.0) return b;
        if ((op == AOp::Mul || op == AOp::Div || op == AOp::Pow) && cb && y == 1.0) return a;
        if (op == AOp::Mul && ((ca && x == 0.0) || (cb && y == 0.0))) return constant(0.0, type);
        break;
    }
  }
  return b_.emit(static_cast<uint8_t>(op), type, a, b, c, origin);
}

namespace {

// A string constant as it is printed in a dump: quoted, with the escapes of a literal.
std::string quoteString(std::string_view s) {
  std::string out = "\"";
  for (char c : s) {
    if (c == '\n') out += "\\n";
    else if (c == '\t') out += "\\t";
    else if (c == '"' || c == '\\') (out += '\\') += c;
    else out += c;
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
        if (inst.type == Type::String) out += quoteString(m.strings[static_cast<size_t>(m.consts[v])]);
        else out += formatReal(m.consts[v]);
        break;
      case Operand::T: out += std::string(kSysTasks[v].spelling); break;
      case Operand::M: out += "$" + std::string(strings->str(m.memory[v].name)); break;
      case Operand::F: {
        auto net = [&](uint32_t n) { return n == kNone32 ? std::string("gnd") : std::string(strings->str(m.nets[n])); };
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
  for (size_t i = 0; i < m.params.size(); ++i) out += (i ? ", " : "") + std::string(strings.str(m.params[i])) + "=" + formatReal(m.paramDefaults[i]);
  out += ")  states(" + std::to_string(m.numStates) + ")\n";
  ir::print(m.body, kAmirDialect, amirHooks(m, &strings), 2, out);
}

std::expected<void, std::string> verifyAmir(const AmirModule& m) {
  if (auto ok = ir::verify(m.body, kAmirDialect, amirHooks(m, nullptr)); !ok) return ok;
  const ir::Inst& zero = m.body.insts[0];
  if (static_cast<AOp>(zero.op) != AOp::Const || !(zero.flags & ir::kPinned) || m.consts.empty() || m.consts[zero.a] != 0.0)
    return std::unexpected("AMIR: %0 must be the pinned `const 0`");
  return {};
}

uint64_t fingerprint(const AmirModule& m) {
  uint64_t h = ir::fingerprint(m.body);
  h = hashBytes(m.consts.data(), m.consts.size() * sizeof(double), h);
  h = hashBytes(m.paramDefaults.data(), m.paramDefaults.size() * sizeof(double), h);
  for (const std::string& s : m.strings) h = hashBytes(s.data(), s.size(), hashCombine(h, s.size()));
  for (const AmirModule::MemoryVar& v : m.memory) h = hashCombine(h, (uint64_t(v.name.v) << 32) ^ (uint64_t(v.count) << 8) ^ static_cast<uint64_t>(v.type));
  for (const AmirModule::FlowBranch& f : m.flows) h = hashCombine(h, (uint64_t(f.pos) << 32) ^ (uint64_t(f.neg) << 1) ^ f.probeOnly);
  return hashCombine(h, (uint64_t(m.numStates) << 32) | m.nets.size());
}

}  // namespace vams
