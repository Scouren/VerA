// Bound expressions to signals, and assignment to variables (gen.h).
#include <algorithm>
#include <bit>
#include <cstdlib>

#include "gen.h"

namespace vams::rtlil {

using elab::Sys;

namespace {
struct At {  // new cells belong to this syntax node
  Net& net;
  uint32_t saved;
  At(Net& n, uint32_t node) : net(n), saved(n.node) {
    if (node) n.node = node;
  }
  ~At() { net.node = saved; }
};
constexpr uint32_t bitsFor(uint64_t v) {
  return static_cast<uint32_t>(std::max(1, 64 - std::countl_zero(v)));
}

// System functions whose value depends on their arguments only.
bool pureFunction(uint32_t id) {
  switch (static_cast<Sys>(id)) {
    case Sys::Rtoi:
    case Sys::Itor:
    case Sys::Realtobits:
    case Sys::Bitstoreal:
    case Sys::Signed:
    case Sys::Unsigned:
    case Sys::Clog2:
    case Sys::Ln:
    case Sys::Log10:
    case Sys::Exp:
    case Sys::Sqrt:
    case Sys::Pow:
    case Sys::Floor:
    case Sys::Ceil:
    case Sys::Sin:
    case Sys::Cos:
    case Sys::Tan:
    case Sys::Asin:
    case Sys::Acos:
    case Sys::Atan:
    case Sys::Atan2:
    case Sys::Hypot:
    case Sys::Sinh:
    case Sys::Cosh:
    case Sys::Tanh:
    case Sys::Asinh:
    case Sys::Acosh:
    case Sys::Atanh: return true;
    default: return false;
  }
}
}  // namespace

bool ModuleGen::constantOnly(uint32_t id) const {
  return sim.isConstExpr(id, pureFunction);
}

// ---- reads ------------------------------------------------------------------------------------
bool ModuleGen::usable(uint32_t obj, uint32_t node) {
  const Decl& o = decl(obj);
  if (o.kind == ObjKind::Real) {
    refuse(node, "the real variable `" + std::string(sim.symText(o.name)) + "`");
    return false;
  }
  if (o.kind == ObjKind::Event) {
    refuse(node, "the named event `" + std::string(sim.symText(o.name)) + "`");
    return false;
  }
  if (!isLocal(obj) && D.moduleScope(o.scope) != M) {
    refuse(node,
           "a hierarchical reference to `" + sim.scopePath(o.scope) + "." + std::string(sim.symText(o.name)) +
               "`, which is in another module,",
           "connect it through a port");
    return false;
  }
  return true;
}

Sig ModuleGen::read(uint32_t obj, uint32_t node) {
  const Decl& o = decl(obj);
  if (!usable(obj, node)) return net.filled(std::max(1u, o.width), 'x');
  if (o.kind == ObjKind::Net && (o.net == NetType::Supply0 || o.net == NetType::Supply1))
    return net.filled(o.width, o.net == NetType::Supply0 ? '0' : '1');
  const uint32_t key = obj * 2;
  if (cur[key].width) return cur[key];
  if (isLocal(obj)) return base(key);
  if (mode == Mode::Initial) {
    if (auto it = initVal.find(obj); it != initVal.end()) return net.constant(it->second);
    if (o.kind == ObjKind::Net) {
      refuse(node, "an initial block that reads the net `" + nameOf(obj) + "`", "an initial value is a constant");
      live = false;
    }
    return net.filled(totalWidth(obj), 'x');
  }
  (callDepth ? hiddenReads : outsideReads).insert(obj);
  return base(key);
}

Sig ModuleGen::readElement(uint32_t obj, uint32_t indices, uint32_t node) {
  const Decl& o = decl(obj);
  if (!usable(obj, node)) return net.filled(std::max(1u, o.width), 'x');
  if (!ob(obj).memory) {
    const Sig all = read(obj, node);
    const Offset e = elementOffset(obj, indices, nullptr);
    const Offset lo = scale(e, o.width);
    return net.shiftx(all, lo.sig, lo.sgn, o.width);
  }
  Sig valid = net.bit(true);
  const Sig addr = memoryAddress(obj, indices, &valid);
  if (net.isFilled(valid, '0') || net.hasUnknown(addr)) return net.filled(o.width, 'x');
  if (mode == Mode::Initial) {
    auto it = memInit.find(obj);
    uint64_t at = 0;
    if (it == memInit.end() || !net.isConst(addr) || !lv::toUint64(net.value(addr), at))
      return net.filled(o.width, 'x');
    if (o.dims.size() == 1)
      at -= static_cast<uint64_t>(std::max<int64_t>(0, std::min(o.dims[0].left, o.dims[0].right)));
    const uint32_t p = static_cast<uint32_t>(net.bits.size());
    net.bits.append(it->second, at * o.width, o.width);
    return net.make({Chunk{kConstWire, p, o.width}});
  }
  for (const MemWrite& w : memWrites)
    if (w.obj == obj && w.blocking) {
      toRegisters(obj, node, "is read after a blocking assignment of the same process");
      return net.filled(o.width, 'x');
    }
  (callDepth ? hiddenReads : outsideReads).insert(obj);
  return net.memrd(obj, addr, o.width);
}

// ---- indices ----------------------------------------------------------------------------------
ModuleGen::Offset ModuleGen::indexOf(uint32_t expr) {
  Offset r{ev(expr), sim.exprs[expr].isSigned()};
  if (r.sgn && net.bitAt(r.sig, r.sig.width - 1) == '0') r.sgn = false;
  return r;
}

ModuleGen::Offset ModuleGen::addTo(Offset i, int64_t k, bool negate) {
  if (!negate && k == 0) return i;
  if (net.hasUnknown(i.sig)) return {net.filled(i.sig.width, 'x'), false};
  const uint64_t mag = k < 0 ? 0 - static_cast<uint64_t>(k) : static_cast<uint64_t>(k);
  const uint32_t w = std::max(i.sig.width + (i.sgn ? 0 : 1), bitsFor(mag) + 1) + 1;
  const Sig x = net.extend(i.sig, w, i.sgn), c = net.constant(lv::resize(LogicVec::fromInt(64, k), w, true));
  Offset r{negate ? net.arith(Op::Sub, c, x, true) : net.arith(Op::Add, x, c, true), true};
  if (net.bitAt(r.sig, w - 1) == '0') r.sgn = false;
  return r;
}

ModuleGen::Offset ModuleGen::scale(Offset i, uint64_t k) {
  if (k == 1) return i;
  const uint32_t w = i.sig.width + bitsFor(k);
  return {net.arith(Op::Mul, net.extend(i.sig, w, i.sgn), net.number(w, k), i.sgn), i.sgn};
}

ModuleGen::Offset ModuleGen::bitOffset(uint32_t index, Dim r) {
  const Offset i = indexOf(index);
  return r.left >= r.right ? addTo(i, -r.right, false) : addTo(i, r.right, true);
}

ModuleGen::Offset ModuleGen::partOffset(uint32_t from, Dim r, uint32_t width, bool down) {
  const Offset i = indexOf(from);
  const int64_t more = static_cast<int64_t>(width) - 1;
  if (r.left >= r.right) return addTo(i, (down ? -more : 0) - r.right, false);
  return addTo(i, r.right - (down ? 0 : more), true);
}

bool ModuleGen::constantIndices(uint32_t indices) {
  for (uint32_t i = 0; i < sim.extra[indices]; ++i)
    if (!constantOnly(sim.extra[indices + 1 + i])) return false;
  return true;
}

// Which element: elements are counted by ascending index in every dimension, the last one
// fastest. `valid`: every index is inside its range.
ModuleGen::Offset ModuleGen::elementOffset(uint32_t obj, uint32_t indices, Sig* valid) {
  const std::vector<Dim> dims = decl(obj).dims;
  const uint32_t count = decl(obj).count, w = bitsFor(count) + 1;
  Offset sum;
  for (size_t d = 0; d < dims.size(); ++d) {
    const Offset rel = addTo(indexOf(sim.extra[indices + 1 + d]), -std::min(dims[d].left, dims[d].right), false);
    const uint32_t size = dims[d].size();
    if (valid) {
      const uint32_t wide = std::max(rel.sig.width, bitsFor(size)) + 1;
      const Sig x = net.extend(rel.sig, wide, rel.sgn);  // a negative index becomes a large one
      *valid = net.andBit(*valid, net.compare(Op::Lt, x, net.number(wide, size), false));
    }
    if (dims.size() == 1) return rel;
    const Sig here = net.extend(rel.sig, w, rel.sgn);
    sum.sig = d == 0 ? here : net.arith(Op::Add, net.arith(Op::Mul, sum.sig, net.number(w, size), false), here, false);
  }
  return sum;
}

// The address of a word: its index where the memory has one dimension from 0 up (RTLIL's
// memory has the same `offset`), else its number. Too large an address is no word.
Sig ModuleGen::memoryAddress(uint32_t obj, uint32_t indices, Sig* valid) {
  const Decl& o = decl(obj);
  if (o.dims.size() == 1 && std::min(o.dims[0].left, o.dims[0].right) >= 0) {
    const uint64_t lo = static_cast<uint64_t>(std::min(o.dims[0].left, o.dims[0].right)),
                   hi = static_cast<uint64_t>(std::max(o.dims[0].left, o.dims[0].right));
    const uint32_t need = bitsFor(hi);
    Offset i = indexOf(sim.extra[indices + 1]);
    if (net.isConst(i.sig)) {
      int64_t v = 0;
      if (net.hasUnknown(i.sig)) return net.filled(need, 'x');
      if (!net.toInt(i.sig, i.sgn, v) || v < 0 || static_cast<uint64_t>(v) < lo || static_cast<uint64_t>(v) > hi) {
        *valid = net.bit(false);
        return net.number(need, lo);
      }
      return net.number(need, static_cast<uint64_t>(v));
    }
    if (!i.sgn) {
      uint32_t w = i.sig.width;  // an index that was only extended keeps its own width
      while (w > 1 && net.bitAt(i.sig, w - 1) == '0') --w;
      return net.slice(i.sig, 0, w);
    }
    return i.sig.width > need ? i.sig : net.extend(i.sig, need + 1, true);
  }
  const Offset e = elementOffset(obj, indices, valid);
  if (net.isFilled(*valid, '0')) return net.number(1, 0);
  return net.extend(e.sig, bitsFor(o.count - 1), e.sgn);
}

// ---- expressions ------------------------------------------------------------------------------
Sig ModuleGen::ev(uint32_t id) {
  const Expr e = sim.exprs[id];
  const At at(net, e.node);
  auto isRealOp = [&](uint32_t x) {
    return sim.exprs[x].isReal();
  };
  // Arithmetic on reals happens in constant expressions only.
  auto constant = [&]() -> Sig {
    if (constantOnly(id)) {
      elab::Value v = sim.constEval->eval(id);
      if (v.isReal) return net.constant(lv::fromReal(v.r, e.width));
      return net.constant(v.v);
    }
    refuse(e.node, "an expression on real numbers");
    return net.filled(std::max(1u, e.width), 'x');
  };
  if (e.isReal() || e.op == EOp::ToVec) return constant();
  switch (e.op) {
    case EOp::Const: return net.constant(sim.consts[e.a]);
    case EOp::Read: return read(e.a, e.node);
    case EOp::ReadElem: return readElement(e.a, e.b, e.node);
    case EOp::BitSel: {
      const Sig a = ev(e.a);
      const Offset lo = bitOffset(e.b, elab::dimAt(sim.extra, e.c));
      return net.shiftx(a, lo.sig, lo.sgn, 1);
    }
    case EOp::PartSel: return net.select(ev(e.a), static_cast<int32_t>(e.b), e.width);
    case EOp::IdxPartSel: {
      const Sig a = ev(e.a);
      const Offset lo = partOffset(e.b, elab::dimAt(sim.extra, e.c), e.width, sim.extra[e.c + 4] != 0);
      return net.shiftx(a, lo.sig, lo.sgn, e.width);
    }
    case EOp::Concat: {
      std::vector<Sig> parts(sim.extra[e.a]);
      const size_t n = parts.size();
      for (size_t i = 0; i < n; ++i) parts[n - 1 - i] = ev(sim.extra[e.a + 1 + i]);
      return net.concat(parts);
    }
    case EOp::Repl: return e.a ? net.repeat(ev(e.b), e.a) : Sig{};
    case EOp::Neg: return net.neg(ev(e.a));
    case EOp::BitNot: return net.bitNot(ev(e.a));
    case EOp::LogNot: {
      if (isRealOp(e.a)) return constant();
      const Sig a = ev(e.a);
      return net.bitNot(net.truth(a));
    }
    case EOp::RedAnd: return net.reduce(Op::ReduceAnd, ev(e.a));
    case EOp::RedNand: return net.bitNot(net.reduce(Op::ReduceAnd, ev(e.a)));
    case EOp::RedOr: return net.reduce(Op::ReduceOr, ev(e.a));
    case EOp::RedNor: return net.bitNot(net.reduce(Op::ReduceOr, ev(e.a)));
    case EOp::RedXor: return net.reduce(Op::ReduceXor, ev(e.a));
    case EOp::RedXnor: return net.bitNot(net.reduce(Op::ReduceXor, ev(e.a)));
    case EOp::Add:
    case EOp::Sub:
    case EOp::Mul:
    case EOp::Div:
    case EOp::Mod: {
      const Sig a = ev(e.a), b = ev(e.b);
      const Op op = e.op == EOp::Add   ? Op::Add
                    : e.op == EOp::Sub ? Op::Sub
                    : e.op == EOp::Mul ? Op::Mul
                    : e.op == EOp::Div ? Op::Div
                                       : Op::Mod;
      return net.arith(op, a, b, e.isSigned());
    }
    case EOp::Pow: {
      const Sig a = ev(e.a), b = ev(e.b);
      return net.power(a, e.isSigned(), b, e.c != 0);
    }
    case EOp::BitAnd:
    case EOp::BitOr:
    case EOp::BitXor:
    case EOp::BitXnor: {
      const Sig a = ev(e.a), b = ev(e.b);
      return net.bitwise(e.op == EOp::BitAnd   ? Op::And
                         : e.op == EOp::BitOr  ? Op::Or
                         : e.op == EOp::BitXor ? Op::Xor
                                               : Op::Xnor,
                         a, b);
    }
    case EOp::LogAnd:
    case EOp::LogOr: {
      if (isRealOp(e.a) || isRealOp(e.b)) return constant();
      const bool isAnd = e.op == EOp::LogAnd;
      const Sig a = condition(e.a);
      if (net.isFilled(a, isAnd ? '0' : '1')) return a;  // the other operand is not evaluated
      const Sig b = condition(e.b);
      return isAnd ? net.andBit(a, b) : net.orBit(a, b);
    }
    case EOp::Lt:
    case EOp::Le:
    case EOp::Gt:
    case EOp::Ge:
    case EOp::Eq:
    case EOp::Ne:
    case EOp::CaseEq:
    case EOp::CaseNe: {
      if (e.c == 2) return constant();
      const Sig a = ev(e.a), b = ev(e.b);
      if ((e.op == EOp::CaseEq || e.op == EOp::CaseNe) && !(net.isConst(a) && net.isConst(b)) &&
          (net.hasUnknown(a) || net.hasUnknown(b)))
        mismatch(e.node, "a comparison with x or z by `" + std::string(e.op == EOp::CaseEq ? "===" : "!==") +
                             "`: a signal of the netlist is 0 or 1, so the comparison is constant there");
      const Op op = e.op == EOp::Lt       ? Op::Lt
                    : e.op == EOp::Le     ? Op::Le
                    : e.op == EOp::Gt     ? Op::Gt
                    : e.op == EOp::Ge     ? Op::Ge
                    : e.op == EOp::Eq     ? Op::Eq
                    : e.op == EOp::Ne     ? Op::Ne
                    : e.op == EOp::CaseEq ? Op::Eqx
                                          : Op::Nex;
      return net.compare(op, a, b, e.c == 1);
    }
    case EOp::Shl:
    case EOp::AShl:
    case EOp::Shr:
    case EOp::AShr: {
      const Sig a = ev(e.a), b = ev(e.b);
      return net.shift(e.op == EOp::Shl || e.op == EOp::AShl ? Op::Shl
                       : e.op == EOp::AShr && e.isSigned()   ? Op::Sshr
                                                             : Op::Shr,
                       a, b);
    }
    case EOp::Cond: {
      if (isRealOp(e.a)) return constant();
      const Sig c = condition(e.a);
      if (net.isConst(c) && !net.hasUnknown(c)) return ev(net.bitAt(c, 0) == '1' ? e.b : e.c);
      const Sig b = ev(e.b), z = ev(e.c);
      return net.mux(c, z, b);
    }
    case EOp::Resize: return net.extend(ev(e.a), e.width, e.isSigned());
    case EOp::Call: return call(e);
    case EOp::SysCall: return systemCall(e);
    default: break;
  }
  refuse(e.node, "this expression");
  return net.filled(std::max(1u, e.width), 'x');
}

Sig ModuleGen::call(const Expr& e) {
  const uint32_t r = e.a;
  const elab::Routine& f = sim.routines[r];
  std::vector<Sig> args, outs;
  for (uint32_t i = 0; i < sim.extra[e.b]; ++i) {
    const uint32_t x = sim.extra[e.b + 1 + i];
    args.push_back(
        net.slice(net.extend(ev(x), std::max(decl(f.ports[i]).width, sim.exprs[x].width), sim.exprs[x].isSigned()), 0,
                  decl(f.ports[i]).width));
  }
  const std::vector<uint32_t> ports = f.ports;
  const uint32_t result = f.result;
  callBody(r, ports, args, outs, std::span<const uint32_t>(&result, 1));
  if (outs.empty()) return net.filled(e.width, 'x');
  return net.extend(outs[0], e.width, e.isSigned());
}

Sig ModuleGen::systemCall(const Expr& e) {
  const Sys id = static_cast<Sys>(e.a);
  if (!(e.a & elab::kUserSys) && (id == Sys::Signed || id == Sys::Unsigned))
    return net.extend(ev(sim.extra[e.b + 1]), e.width, false);
  if (!(e.a & elab::kUserSys) && id == Sys::Clog2 && sim.extra[e.b] == 1 && !sim.exprs[sim.extra[e.b + 1]].isReal()) {
    const Sig a = ev(sim.extra[e.b + 1]);
    if (net.isConst(a)) {  // of a loop variable or a function's argument, say
      Expr k;
      k.op = EOp::Const;
      k.a = static_cast<uint32_t>(sim.consts.size());
      k.width = a.width;
      sim.consts.push_back(net.value(a));
      Expr c = e;
      c.b = sim.addExtra({sim.addExpr(k)});
      return net.constant(sim.constEval->eval(sim.addExpr(c)).v);
    }
  }
  bool pure = !(e.a & elab::kUserSys) && pureFunction(e.a);
  for (uint32_t i = 0; pure && i < sim.extra[e.b]; ++i) pure = constantOnly(sim.extra[e.b + 1 + i]);
  if (pure) {
    const elab::Value v = sim.constEval->eval(sim.addExpr(e));
    return net.constant(v.isReal ? lv::fromReal(v.r, e.width) : v.v);
  }
  refuse(e.node,
         "the system function `" +
             (e.a & elab::kUserSys ? std::string("of a VPI application") : std::string(elab::kSysTable[e.a].name)) +
             "`");
  if (mode == Mode::Initial) live = false;
  return net.filled(std::max(1u, e.width), 'x');
}

// ---- assignment -------------------------------------------------------------------------------
// 1 where the index is `at`: one comparison, or 0 where it never is.
Sig ModuleGen::indexIs(const Net::Affine& i, int64_t at) {
  const int64_t v = (at - i.c) / i.k;
  if ((at - i.c) % i.k != 0 || (i.of.width <= 40 && (v < i.least() || v > i.most()))) return net.bit(false);
  return net.compare(Op::Eq, i.of, net.constant(lv::resize(LogicVec::fromInt(64, v), i.of.width, true)), false);
}

// `old` with `val` at a position that is not constant; what falls outside is dropped.
Sig ModuleGen::writeAt(Sig old, Offset lo, Sig val, bool bitByBit) {
  if (net.isConst(lo.sig)) {
    int64_t at = 0;
    if (!net.toInt(lo.sig, lo.sgn, at) || at >= old.width || at + int64_t(val.width) <= 0) return old;
    const uint32_t from = at < 0 ? static_cast<uint32_t>(-at) : 0, to = static_cast<uint32_t>(std::max<int64_t>(at, 0));
    const uint32_t w = std::min(val.width - from, old.width - to);
    return net.replace(old, to, net.slice(val, from, w));
  }
  const uint32_t n = old.width;
  if (const Net::Affine p = net.affine(lo.sig, lo.sgn); std::abs(p.k) >= val.width) {
    // Positions that do not overlap: one comparison each.
    const int64_t step = std::abs(p.k), lowest = 1 - int64_t(val.width);
    std::vector<Sig> out;
    uint32_t done = 0;
    for (int64_t at = lowest + ((p.c - lowest) % step + step) % step; at < n; at += step) {
      const uint32_t from = static_cast<uint32_t>(std::max<int64_t>(at, 0)),
                     to = static_cast<uint32_t>(std::min<int64_t>(at + val.width, n));
      const Sig part = net.slice(val, static_cast<uint32_t>(from - at), to - from);
      out.push_back(net.slice(old, done, from - done));
      out.push_back(net.mux(indexIs(p, at), net.slice(old, from, to - from), part));
      done = to;
    }
    out.push_back(net.slice(old, done, n - done));
    return net.concat(out);
  }
  // Any position: the value and a mask, shifted. The amount is counted from `width` bits
  // below the vector, so that a part that begins below it keeps its upper bits.
  const uint32_t below = lo.sgn ? val.width : 0, space = n + 2 * val.width;
  Sig amount = lo.sig;
  if (lo.sgn) {
    const uint32_t w = std::max(lo.sig.width, bitsFor(space)) + 2;
    amount = net.arith(Op::Add, net.extend(lo.sig, w, true), net.number(w, below), true);  // negative: a large one
  }
  const Sig mask =
      net.slice(net.shift(Op::Shl, net.extend(net.filled(val.width, '1'), space, false), amount), below, n);
  const Sig data = net.slice(net.shift(Op::Shl, net.extend(val, space, false), amount), below, n);
  if (!bitByBit) return net.bitwise(Op::Or, net.bitwise(Op::And, old, net.bitNot(mask)), data);
  std::vector<Sig> out;
  for (uint32_t i = 0; i < n; ++i)
    out.push_back(net.mux(net.slice(mask, i, 1), net.slice(old, i, 1), net.slice(data, i, 1)));
  return net.concat(out);
}

// The parts of a target from the left, their indices evaluated: before any of them is written.
void ModuleGen::places(uint32_t lval, bool later, uint32_t node, std::vector<Place>& out) {
  const dig::LVal l = sim.lvals[lval];
  if (l.op == dig::LOp::Concat) {
    for (uint32_t i = 0; i < sim.extra[l.a]; ++i) places(sim.extra[l.a + 1 + i], later, node, out);
    return;
  }
  Place p;
  p.width = l.width;
  const uint32_t obj = l.obj;
  if (obj == kNone32 || !usable(obj, node)) return out.push_back(p);
  const Decl& o = decl(obj);
  if (mode == Mode::Expression && !isLocal(obj)) {
    refuse(node, "a function that assigns `" + nameOf(obj) + "`, a variable outside it, called where no process runs,");
    return out.push_back(p);
  }
  if (later && isLocal(obj)) {
    refuse(node, "a non-blocking assignment to `" + std::string(sim.symText(o.name)) + "`, a variable of a task,");
    return out.push_back(p);
  }
  // Which bits of the element.
  p.part = l.op != dig::LOp::Whole && l.op != dig::LOp::Elem;
  if (l.op == dig::LOp::Bit)
    p.bit = bitOffset(l.a, o.range);
  else if (l.op == dig::LOp::Part)
    p.bit = Offset{net.constant(LogicVec::fromInt(40, static_cast<int32_t>(l.a))), true};
  else if (l.op == dig::LOp::IdxPart)
    p.bit = partOffset(l.a, o.range, l.width, l.b != 0);
  // Which element; an index that is unknown or outside its range writes nothing (5.2.2).
  p.valid = net.bit(true);
  if (ob(obj).memory)
    p.element.sig = memoryAddress(obj, l.index, &p.valid);
  else if (!o.dims.empty())
    p.element = elementOffset(obj, l.index, o.dims.size() > 1 ? &p.valid : nullptr);
  if (!net.isFilled(p.valid, '0') && !(p.element.sig.width && net.hasUnknown(p.element.sig))) p.obj = obj;
  out.push_back(p);
}

// Where two parts of a concatenation name one bit, the left one wins, as in the simulator.
void ModuleGen::assign(uint32_t lval, Sig val, bool later, uint32_t node) {
  std::vector<Place> to;
  places(lval, later, node, to);
  uint32_t at = 0;
  for (size_t i = to.size(); i-- > 0; at += to[i].width) {
    if (to[i].obj == kNone32) continue;
    const Sig part = net.slice(val, at, to[i].width);
    if (!ob(to[i].obj).memory)
      storeVariable(to[i], part, later);
    else if (mode == Mode::Initial)
      storeInitialWord(to[i], part, node);
    else
      storeWord(to[i], part, later, node);
  }
}

// A word of a memory in an initial block.
void ModuleGen::storeInitialWord(const Place& p, Sig val, uint32_t node) {
  const Decl& o = decl(p.obj);
  std::string& words = memInit[p.obj];
  if (words.empty()) words.assign(size_t(o.width) * o.count, 'x');
  uint64_t at = 0;
  if (!net.isConst(p.element.sig) || !net.isConst(val) || !lv::toUint64(net.value(p.element.sig), at)) {
    refuse(node, "an initial value of `" + nameOf(p.obj) + "` that is not a constant");
    live = false;
    return;
  }
  if (o.dims.size() == 1) at -= static_cast<uint64_t>(std::max<int64_t>(0, std::min(o.dims[0].left, o.dims[0].right)));
  Sig word = val;
  if (p.part) {
    const uint32_t old = static_cast<uint32_t>(net.bits.size());
    net.bits.append(words, at * o.width, o.width);
    word = writeAt(net.make({Chunk{kConstWire, old, o.width}}), p.bit, val, false);
  }
  size_t to = at * o.width;
  for (const Chunk& c : net.of(word)) {
    std::copy_n(net.bits.begin() + c.lo, c.width, words.begin() + static_cast<ptrdiff_t>(to));
    to += c.width;
  }
}

// ... and in a clocked process: a write port.
void ModuleGen::storeWord(const Place& p, Sig val, bool later, uint32_t node) {
  if (mode != Mode::Clocked) return toRegisters(p.obj, node, "is written without a clock");
  const uint32_t width = decl(p.obj).width;
  Sig en = net.filled(width, '1'), data = val;
  if (p.part) {
    en = writeAt(net.filled(width, '0'), p.bit, net.filled(val.width, '1'), false);
    data = writeAt(net.filled(width, 'x'), p.bit, val, true);
  }
  if (!net.isFilled(p.valid, '1')) en = net.bitwise(Op::And, en, net.repeat(p.valid, width));
  if (!net.isConst(p.element.sig)) memVariable[p.obj] = true;
  MemWrite w{p.obj, static_cast<uint32_t>(cur.size()), node, !later};
  cur.resize(cur.size() + 3);
  stampOf.resize(cur.size(), 0), slotOf.resize(cur.size(), 0);
  memWrites.push_back(w);
  set(w.key, en), set(w.key + 1, p.element.sig), set(w.key + 2, data);
}

void ModuleGen::storeVariable(const Place& p, Sig val, bool later) {
  const uint32_t obj = p.obj;
  const Decl& o = decl(obj);
  const uint32_t width = o.width;
  if (mode == Mode::Clocked && !later && !isLocal(obj)) ob(obj).blockingIn = processId;
  const uint32_t key = obj * 2 + (later ? 1 : 0);
  Sig old;
  if (mode == Mode::Initial && !cur[key].width && !isLocal(obj)) {
    auto it = initVal.find(obj);
    old = it != initVal.end() ? net.constant(it->second) : net.filled(totalWidth(obj), 'x');
  } else {
    old = get(key);
  }
  const bool holes = mode == Mode::Level || (mode == Mode::Clocked && old.width <= 1024);
  if (o.dims.empty()) {
    set(key, p.part ? writeAt(old, p.bit, val, holes && !isLocal(obj)) : val);
    return;
  }
  const auto stored = [&](uint32_t e) {  // element `e` as the assignment leaves it
    return p.part ? writeAt(net.slice(old, e * width, width), p.bit, val, holes) : val;
  };
  Sig now;
  if (net.isConst(p.element.sig)) {
    int64_t e = 0;
    if (!net.toInt(p.element.sig, p.element.sgn, e) || e < 0 || e >= o.count) return;
    now = net.replace(old, static_cast<uint32_t>(e) * width, stored(static_cast<uint32_t>(e)));
  } else {
    const Net::Affine index = net.affine(p.element.sig, p.element.sgn);
    std::vector<Sig> out;
    for (uint32_t e = 0; e < o.count; ++e)
      out.push_back(net.mux(indexIs(index, e), net.slice(old, e * width, width), stored(e)));
    now = net.concat(out);
  }
  set(key, net.isFilled(p.valid, '1') ? now : net.mux(p.valid, old, now));
}

}  // namespace vams::rtlil
