// Code for the bodies of a straight-line kernel and for `admit` (emit.h).
#include "emit.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <queue>

namespace vams::be {
namespace {

// The operation of a node on `lanes` values, for what both a body and `admit` have.
LLVMValueRef comparison(LLVMBuilderRef b, AOp op, LLVMValueRef a, LLVMValueRef c) {
  const LLVMRealPredicate how = op == AOp::CmpLt   ? LLVMRealOLT
                                : op == AOp::CmpLe ? LLVMRealOLE
                                : op == AOp::CmpGt ? LLVMRealOGT
                                : op == AOp::CmpGe ? LLVMRealOGE
                                : op == AOp::CmpEq ? LLVMRealOEQ
                                                   : LLVMRealUNE;
  return LLVMBuildFCmp(b, how, a, c, "");
}

// `positive`: the operand of a logarithm is over 0 by its form. In `admit` the functions are the model's own, to the bit.
LLVMValueRef straightFunction(Unit& x, Builtin f, LLVMValueRef a, bool positive, unsigned lanes) {
  const std::string_view name = f == Builtin::Exp ? kExpStraight : positive ? kLogStraightPositive : kLogStraight;
  return callMath(x, name, a, nullptr, lanes);
}
LLVMValueRef function(Unit& x, Builtin f, LLVMValueRef a, LLVMValueRef c, unsigned lanes) {
  LLVMBuilderRef b = x.b;
  switch (f) {
    case Builtin::Sqrt: return x.intrinsic("llvm.sqrt", {a});
    case Builtin::Abs: return x.intrinsic("llvm.fabs", {a});
    case Builtin::Floor: return x.intrinsic("llvm.floor", {a});
    case Builtin::Ceil: return x.intrinsic("llvm.ceil", {a});
    case Builtin::Min: return LLVMBuildSelect(b, LLVMBuildFCmp(b, LLVMRealOLT, a, c, ""), a, c, "");
    case Builtin::Max: return LLVMBuildSelect(b, LLVMBuildFCmp(b, LLVMRealOGT, a, c, ""), a, c, "");
    default:
      if (mathName(f).empty()) throw Refused("`" + std::string(info(f).spelling) + "`", 0);
      return callMath(x, mathName(f), a, c, lanes);
  }
}

}  // namespace

StraightCode::StraightCode(Unit& unit, const StraightKernel& kernel, const CardPlaces& card, uint32_t fields)
    : x(unit), b(unit.b), k(kernel), g(kernel.g), card_(card), fields_(fields) {
  planFusion();
}

// One plan for all bodies, so that they agree to the bit: a product with one reader in all of them together goes into the sum
// that reads it.
void StraightCode::planFusion() {
  std::vector<uint32_t> uses(g.size(), 0);
  std::vector<uint8_t> seen(g.size(), 0);
  std::vector<NodeRef> work = k.outputs(true);
  work.insert(work.end(), k.accepted.begin(), k.accepted.end());
  work.insert(work.end(), k.limited.begin(), k.limited.end());
  for (NodeRef n : work) ++uses[n];
  while (!work.empty()) {
    const NodeRef n = work.back();
    work.pop_back();
    if (seen[n] || g[n].uniform || g[n].leaf != Leaf::None) continue;
    seen[n] = 1;
    for (NodeRef o : {g[n].a, g[n].b, g[n].c})
      if (o != kNone32) ++uses[o], work.push_back(o);
  }
  fused_.assign(g.size(), 0);
  for (NodeRef n = 0; n < g.size(); ++n) {
    if (!seen[n] || (g[n].op != AOp::Add && g[n].op != AOp::Sub)) continue;
    for (NodeRef o : {g[n].b, g[n].a})
      if (!g[o].uniform && g[o].op == AOp::Mul && g[o].leaf == Leaf::None && uses[o] == 1) {
        fused_[o] = 1;
        break;
      }
  }
}

uint32_t StraightCode::entryOf(NodeRef n) {
  const auto [at, fresh] = entry_.try_emplace(n, static_cast<uint32_t>(table_.size()));
  if (fresh) table_.push_back(n);
  return at->second;
}

StraightCode::Columns StraightCode::begin(const std::string& name) {
  std::array<LLVMTypeRef, 4> types{x.ptr, x.ptr, x.ptr, x.i64};
  LLVMValueRef fn = LLVMAddFunction(x.mod, name.c_str(), LLVMFunctionType(x.i1, types.data(), 4, 0));
  LLVMSetLinkage(fn, LLVMInternalLinkage);
  for (unsigned p : {1u, 2u, 3u}) x.attr(fn, p, "readonly");
  LLVMPositionBuilderAtEnd(b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
  return {fn, LLVMGetParam(fn, 0), LLVMGetParam(fn, 1), LLVMGetParam(fn, 2), LLVMGetParam(fn, 3)};
}
LLVMValueRef StraightCode::load(LLVMTypeRef type, LLVMValueRef from) {
  LLVMValueRef v = LLVMBuildLoad2(b, type, from, "");
  LLVMSetAlignment(v, 8);
  return v;
}
LLVMValueRef StraightCode::element(LLVMValueRef columns, uint32_t column, LLVMValueRef at) {
  LLVMValueRef c = x.ci64(column);
  return LLVMBuildGEP2(b, x.f64, load(x.ptr, LLVMBuildGEP2(b, x.ptr, columns, &c, 1, "")), &at, 1, "");
}

// The nodes of a body in the order they are written. What a processor cannot do is look far ahead (some 200 instructions), and a
// chain of roots, divisions and exponentials keeps it waiting while other chains stand further down. So the order is the one in
// which a machine without that limit would begin them: of what is ready, first what the outputs ask for first.
std::vector<NodeRef> StraightCode::schedule(std::span<const NodeRef> outputs) const {
  std::vector<NodeRef> order;  // as the outputs need them
  std::vector<uint32_t> place(g.size(), kNone32);
  std::vector<std::pair<NodeRef, bool>> work;
  for (NodeRef root : outputs) {
    work.emplace_back(root, false);
    while (!work.empty()) {
      const auto [r, ready] = work.back();
      work.pop_back();
      if (place[r] != kNone32) continue;
      const bool leaf = g[r].uniform || g[r].leaf != Leaf::None;
      if (ready || leaf) {
        place[r] = static_cast<uint32_t>(order.size()), order.push_back(r);
        continue;
      }
      work.emplace_back(r, true);
      for (NodeRef o : {g[r].c, g[r].b, g[r].a})
        if (o != kNone32 && place[o] == kNone32) work.emplace_back(o, false);
    }
  }
  constexpr double per = 4.0;  // operations that begin in a cycle
  // How many operations a node is, and after how many cycles its value is there: a 2020 x86-64's, to about a half. (Twice or
  // half of `per`, or other numbers for an exponential, move the time of a kernel by 2 %; no order at all, by 25 %.)
  auto cost = [&](NodeRef r) -> std::pair<double, double> {
    const GraphNode& d = g[r];
    if (d.uniform || d.leaf != Leaf::None || (d.op == AOp::Mul && fused_[r])) return {0.0, 0.0};
    switch (d.op) {
      case AOp::Add:
      case AOp::Sub: return {1.0, fused_[d.a] || fused_[d.b] ? 5.0 : 3.0};
      case AOp::Mul: return {1.0, 3.0};
      case AOp::Div: return {1.0, 13.0};
      case AOp::Call: return d.function == Builtin::Sqrt ? std::pair(1.0, 20.0) : std::pair(20.0, 55.0);
      default: return {1.0, 1.0};
    }
  };
  std::vector<uint32_t> waits(g.size(), 0);
  std::vector<std::vector<NodeRef>> users(g.size());
  std::vector<double> known(g.size(), 0.0);
  using At = std::pair<double, uint32_t>;
  std::priority_queue<At, std::vector<At>, std::greater<>> later;              // by the time they are ready
  std::priority_queue<uint32_t, std::vector<uint32_t>, std::greater<>> ready;  // by their place
  for (NodeRef r : order) {
    if (!g[r].uniform && g[r].leaf == Leaf::None)
      for (NodeRef o : {g[r].a, g[r].b, g[r].c})
        if (o != kNone32) ++waits[r], users[o].push_back(r);
    if (waits[r] == 0) later.emplace(0.0, place[r]);
  }
  std::vector<NodeRef> out;
  double now = 0.0;
  while (out.size() < order.size()) {
    if (ready.empty()) now = std::max(now, later.top().first);
    for (; !later.empty() && later.top().first <= now; later.pop()) ready.push(later.top().second);
    const NodeRef r = order[ready.top()];
    ready.pop();
    const auto [slots, latency] = cost(r);
    out.push_back(r);
    now += slots / per;
    for (NodeRef u : users[r]) {
      known[u] = std::max(known[u], now + latency);
      if (--waits[u] == 0) later.emplace(known[u], place[u]);
    }
  }
  return out;
}

LLVMValueRef StraightCode::any(LLVMValueRef mask, unsigned width) {
  if (width == 1) return mask;
  LLVMTypeRef bits = LLVMIntTypeInContext(x.c, width);
  return LLVMBuildICmp(b, LLVMIntNE, LLVMBuildBitCast(b, mask, bits, ""), LLVMConstInt(bits, 0, 0), "");
}

// Every conductance takes its share of its column's way, a floating column's against the reference's.
LLVMValueRef StraightCode::carry(const std::string& name, unsigned width) {
  const auto [fn, iterate, in, out, at] = begin(name);
  const LLVMTypeRef vector = x.vec(width);
  std::map<uint32_t, LLVMValueRef> ways;
  auto way = [&](uint32_t u) {
    LLVMValueRef& w = ways[u];
    if (!w) w = LLVMBuildFSub(b, load(vector, element(iterate, u, at)), load(vector, element(in, u, at)), "");
    return w;
  };
  const auto currents = static_cast<uint32_t>(k.currents.size());
  for (uint32_t row = 0; row < currents; ++row) {
    LLVMValueRef from = element(out, row, at), sum = load(vector, from);
    for (uint32_t e = 0; e < k.conductances.size(); ++e) {
      const StraightKernel::Entry& g_ = k.conductances[e];
      if (g_.row != k.currents[row].row) continue;
      LLVMValueRef step = way(g_.column);
      if (k.reference != 255 && k.floating >> g_.column & 1) step = LLVMBuildFSub(b, step, way(k.reference), "");
      sum = LLVMBuildFAdd(b, sum, LLVMBuildFMul(b, load(vector, element(out, currents + e, at)), step, ""), "");
    }
    LLVMSetAlignment(LLVMBuildStore(b, sum, from), 8);
  }
  LLVMBuildRet(b, LLVMConstInt(x.i1, 0, 0));
  return fn;
}

LLVMValueRef StraightCode::body(const std::string& name, Of of, std::span<const NodeRef> outputs, unsigned width,
                                bool mixed) {
  const bool limits = of == Of::Limit;
  const auto [fn, table, in, out, at] = begin(name);
  // One element goes as two equal lanes: of a scalar choice x86-64 makes a branch, and a wrong guess costs more than all of it.
  const unsigned lanes = std::max(width, 2u);
  const LLVMTypeRef vector = x.vec(lanes);
  auto address = [&](LLVMValueRef base, LLVMTypeRef type, LLVMValueRef index) {
    return LLVMBuildGEP2(b, type, base, &index, 1, "");
  };
  auto read = [&, in = in, at = at](uint32_t c) {
    LLVMValueRef from = element(in, c, at);
    return width == 1 ? x.splat(load(x.f64, from), lanes) : load(vector, from);
  };
  auto write = [&, out = out, at = at](uint32_t i, LLVMValueRef v) {
    if (width == 1) v = LLVMBuildExtractElement(b, v, x.ci32(0), "");
    LLVMSetAlignment(LLVMBuildStore(b, v, element(out, i, at)), 8);
  };
  const auto n = static_cast<uint32_t>(k.unknowns.size()), first = limits ? n : 0;  // where the point's columns begin

  std::vector<LLVMValueRef> made(g.size(), nullptr);
  LLVMValueRef taint = nullptr;
  auto leaf = [&, table = table](NodeRef r) -> LLVMValueRef {
    const GraphNode& d = g[r];
    if (d.uniform) {
      if (d.op == AOp::Const && d.leaf == Leaf::None) return x.constF(d.value, lanes);
      const uint32_t e = entryOf(r);
      LLVMValueRef v = mixed ? load(vector, address(table, x.f64, x.ci64(uint64_t(e) * lanes)))
                             : x.splat(load(x.f64, address(table, x.f64, x.ci64(e))), lanes);
      return d.boolean ? LLVMBuildFCmp(b, LLVMRealUNE, v, x.constF(0.0, lanes), "") : v;
    }
    if (d.leaf == Leaf::Field) return read(first + n + d.a);
    if (d.leaf == Leaf::Taint) return taint;
    if (d.leaf == Leaf::Iterate || d.leaf == Leaf::Before) return read(d.leaf == Leaf::Before ? n + d.a : d.a);
    if (d.leaf == Leaf::State)
      return read(first + n + fields_ + static_cast<uint32_t>(std::ranges::find(k.states, d.a) - k.states.begin()));
    LLVMValueRef v = read(first + d.a);
    if (k.reference == 255 || !(k.floating >> d.a & 1)) return v;
    return LLVMBuildFSub(b, v, read(first + k.reference), "");
  };
  auto operation = [&](NodeRef r) -> LLVMValueRef {
    const GraphNode& d = g[r];
    auto v = [&](NodeRef o) {
      return made[o];
    };
    auto truth = [&](NodeRef o) {
      return g[o].boolean ? made[o] : LLVMBuildFCmp(b, LLVMRealUNE, made[o], x.constF(0.0, lanes), "");
    };
    switch (d.op) {
      case AOp::Add:
        if (fused_[d.b]) return x.intrinsic("llvm.fma", {v(g[d.b].a), v(g[d.b].b), v(d.a)});
        if (fused_[d.a]) return x.intrinsic("llvm.fma", {v(g[d.a].a), v(g[d.a].b), v(d.b)});
        return LLVMBuildFAdd(b, v(d.a), v(d.b), "");
      case AOp::Sub:
        if (fused_[d.b]) return x.intrinsic("llvm.fma", {LLVMBuildFNeg(b, v(g[d.b].a), ""), v(g[d.b].b), v(d.a)});
        if (fused_[d.a]) return x.intrinsic("llvm.fma", {v(g[d.a].a), v(g[d.a].b), LLVMBuildFNeg(b, v(d.b), "")});
        return LLVMBuildFSub(b, v(d.a), v(d.b), "");
      case AOp::Mul: return LLVMBuildFMul(b, v(d.a), v(d.b), "");
      case AOp::Div: return LLVMBuildFDiv(b, v(d.a), v(d.b), "");
      case AOp::Neg: return LLVMBuildFNeg(b, v(d.a), "");
      case AOp::Select: return LLVMBuildSelect(b, truth(d.a), v(d.b), v(d.c), "");
      case AOp::LogAnd: return LLVMBuildAnd(b, truth(d.a), truth(d.b), "");
      case AOp::LogOr: return LLVMBuildOr(b, truth(d.a), truth(d.b), "");
      case AOp::LogNot: return LLVMBuildNot(b, truth(d.a), "");
      case AOp::Call:
        if (d.function == Builtin::Exp || d.function == Builtin::Ln)
          return straightFunction(x, d.function, v(d.a), g.positive(d.a), lanes);
        return function(x, d.function, v(d.a), d.b == kNone32 ? nullptr : v(d.b), lanes);
      case AOp::CmpLt:
      case AOp::CmpLe:
      case AOp::CmpGt:
      case AOp::CmpGe:
      case AOp::CmpEq:
      case AOp::CmpNe: return comparison(b, d.op, v(d.a), v(d.b));
      default: throw Refused("`" + std::string(kAmirOps[idx(d.op)].mnemonic) + "` on what depends on the bias", 0);
    }
  };
  auto make = [&](NodeRef r) {
    if (!made[r] && !(g[r].op == AOp::Mul && fused_[r]))
      made[r] = g[r].uniform || g[r].leaf != Leaf::None ? leaf(r) : operation(r);
  };
  // (a truth that is an output is 1 or 0)
  auto output = [&](uint32_t i) {
    return g[outputs[i]].boolean ? LLVMBuildUIToFP(b, made[outputs[i]], vector, "") : made[outputs[i]];
  };
  if (limits) {  // the point may be written where the iterate stands: after everything is read
    LLVMValueRef moved = nullptr;
    std::vector<LLVMValueRef> values;
    for (NodeRef r : schedule(outputs)) make(r);
    for (uint32_t i = 0; i < outputs.size(); ++i) values.push_back(output(i));
    for (uint32_t i = 0; i < outputs.size(); ++i) {
      if (g[outputs[i]].leaf == Leaf::None) {
        LLVMValueRef d = LLVMBuildFCmp(b, LLVMRealUNE, values[i], read(i), "");
        moved = moved ? LLVMBuildOr(b, moved, d, "") : d;
      }
    }
    for (uint32_t i = 0; i < outputs.size(); ++i) write(i, values[i]);
    LLVMBuildRet(b, moved ? any(moved, lanes) : LLVMConstInt(x.i1, 0, 0));
    return fn;
  }
  // An infinity or a NaN times 0 is a NaN, which stays one in the sum. It begins with the unknowns (Leaf::Taint).
  // Four sums side by side: one alone would be the longest chain of a small model.
  LLVMValueRef zero = x.constF(0.0, lanes);
  std::array<LLVMValueRef, 4> sums;
  sums.fill(zero);
  uint32_t terms = 0;
  auto total = [&] {
    return LLVMBuildFAdd(b, LLVMBuildFAdd(b, sums[0], sums[1], ""), LLVMBuildFAdd(b, sums[2], sums[3], ""), "");
  };
  auto watch = [&](LLVMValueRef v) {
    LLVMValueRef& sum = sums[terms++ % 4];
    sum = x.intrinsic("llvm.fma", {v, zero, sum});
  };
  for (uint32_t u = 0; u < n; ++u) watch(read(u));
  taint = total();
  std::multimap<NodeRef, uint32_t> outputsOf;
  for (uint32_t i = 0; i < outputs.size(); ++i) outputsOf.emplace(outputs[i], i);
  for (NodeRef r : schedule(outputs)) {
    make(r);
    for (auto [o, end] = outputsOf.equal_range(r); o != end; ++o) {
      LLVMValueRef v = output(o->second);
      write(o->second, v);
      if (!g[r].uniform) watch(v);
    }
  }
  LLVMBuildRet(b, any(LLVMBuildFCmp(b, LLVMRealUNO, total(), zero, ""), lanes));
  return fn;
}

LLVMValueRef StraightCode::admit(const std::string& name) {
  std::array<LLVMTypeRef, 2> types{x.ptr, x.ptr};
  LLVMValueRef fn = LLVMAddFunction(x.mod, name.c_str(), LLVMFunctionType(x.i1, types.data(), 2, 0));
  LLVMSetLinkage(fn, LLVMInternalLinkage);
  LLVMPositionBuilderAtEnd(b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
  LLVMValueRef card = LLVMGetParam(fn, 0), table = LLVMGetParam(fn, 1);
  std::vector<uint8_t> needed(g.size(), 0);
  for (NodeRef n : table_) needed[n] = 1;
  for (const Graph::Check& c : g.checks()) needed[c.node] = 1;
  for (NodeRef n = g.size(); n-- > 0;)
    if (needed[n] && g[n].leaf == Leaf::None)
      for (NodeRef o : {g[n].a, g[n].b, g[n].c})
        if (o != kNone32) needed[o] = 1;
  auto word = [&](uint32_t at) {
    LLVMValueRef i = x.ci64(at);
    return LLVMBuildLoad2(b, x.f64, LLVMBuildGEP2(b, x.f64, card, &i, 1, ""), "");
  };
  const LLVMValueRef zero = x.constF(0.0, 1);
  auto whole = [&](LLVMValueRef v, LLVMTypeRef type) {  // saturating, NaN is 0
    std::array<LLVMTypeRef, 2> over{type, x.f64};
    LLVMValueRef to = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID("llvm.fptosi.sat", 15), over.data(), 2);
    return LLVMBuildCall2(b, LLVMGlobalGetValueType(to), to, &v, 1, "");
  };
  auto real = [&](LLVMValueRef v) {
    return LLVMBuildSIToFP(b, v, x.f64, "");
  };
  auto wrapped = [&](LLVMValueRef v) {
    return real(LLVMBuildTrunc(b, v, x.i32, ""));
  };
  std::vector<LLVMValueRef> made(g.size(), nullptr);
  for (NodeRef r = 0; r < g.size(); ++r) {
    if (!needed[r]) continue;
    const GraphNode& d = g[r];
    auto number = [&](NodeRef o) {
      return g[o].boolean ? LLVMBuildUIToFP(b, made[o], x.f64, "") : made[o];
    };
    auto truth = [&](NodeRef o) {
      return g[o].boolean ? made[o] : LLVMBuildFCmp(b, LLVMRealUNE, made[o], zero, "");
    };
    LLVMValueRef& v = made[r];
    switch (d.leaf) {
      case Leaf::None: break;
      case Leaf::Param: v = word(d.a); continue;
      case Leaf::Temperature: v = word(card_.temperature); continue;
      case Leaf::Simparam: v = word(card_.simparams + d.a); continue;
      case Leaf::Given: {
        LLVMValueRef i = x.ci64(uint64_t(card_.given) * 8 + d.a);
        LLVMValueRef flag = LLVMBuildLoad2(b, x.i8, LLVMBuildGEP2(b, x.i8, card, &i, 1, ""), "");
        v = LLVMBuildUIToFP(b, LLVMBuildICmp(b, LLVMIntNE, flag, LLVMConstInt(x.i8, 0, 0), ""), x.f64, "");
        continue;
      }
      default: throw Refused("a value of the card that depends on the bias (a compiler bug)", 0);
    }
    if (d.op == AOp::Const) {
      v = x.constF(d.value, 1);
      continue;
    }
    if (d.op == AOp::Call || d.op == AOp::CallN) {
      v = function(x, d.function, number(d.a), d.b == kNone32 ? nullptr : number(d.b), 1);
      continue;
    }
    const bool integer = d.type == Type::Integer;
    if (d.type != Type::Integer && d.type != Type::Real) throw Refused("a 64-bit integer", 0);
    if (d.op == AOp::Select) {
      v = LLVMBuildSelect(b, truth(d.a), number(d.b), number(d.c), "");
      continue;
    }
    if (d.op == AOp::LogNot || d.op == AOp::LogAnd || d.op == AOp::LogOr) {
      v = d.op == AOp::LogNot   ? LLVMBuildNot(b, truth(d.a), "")
          : d.op == AOp::LogAnd ? LLVMBuildAnd(b, truth(d.a), truth(d.b), "")
                                : LLVMBuildOr(b, truth(d.a), truth(d.b), "");
      continue;
    }
    LLVMValueRef a = number(d.a), c = d.b == kNone32 ? nullptr : number(d.b);
    switch (d.op) {
      case AOp::CmpLt:
      case AOp::CmpLe:
      case AOp::CmpGt:
      case AOp::CmpGe:
      case AOp::CmpEq:
      case AOp::CmpNe: v = comparison(b, d.op, a, c); break;
      case AOp::Neg: v = LLVMBuildFNeg(b, a, ""), v = integer ? wrapped(whole(v, x.i64)) : v; break;
      case AOp::Add: v = LLVMBuildFAdd(b, a, c, ""), v = integer ? wrapped(whole(v, x.i64)) : v; break;
      case AOp::Sub: v = LLVMBuildFSub(b, a, c, ""), v = integer ? wrapped(whole(v, x.i64)) : v; break;
      case AOp::Mul:
        v = integer ? wrapped(LLVMBuildMul(b, whole(a, x.i64), whole(c, x.i64), "")) : LLVMBuildFMul(b, a, c, "");
        break;
      case AOp::Div:
        v = LLVMBuildFDiv(b, a, c, "");
        if (integer)
          v = LLVMBuildSelect(b, LLVMBuildFCmp(b, LLVMRealOEQ, c, zero, ""), zero,
                              wrapped(whole(x.intrinsic("llvm.trunc", {v}), x.i64)), "");
        break;
      case AOp::Pow:
        if (integer) throw Refused("a power of integers", 0);
        v = callMath(x, "pow", a, c, 1);
        break;
      case AOp::Mod: v = callMath(x, "fmod", a, c, 1), v = integer ? LLVMBuildFAdd(b, v, zero, "") : v; break;
      case AOp::IntToReal: v = a; break;
      case AOp::RealToInt: v = x.intrinsic("llvm.round", {a}), v = integer ? real(whole(v, x.i32)) : v; break;
      case AOp::BitAnd: v = real(LLVMBuildAnd(b, whole(a, x.i64), whole(c, x.i64), "")); break;
      case AOp::BitOr: v = real(LLVMBuildOr(b, whole(a, x.i64), whole(c, x.i64), "")); break;
      case AOp::BitXor: v = real(LLVMBuildXor(b, whole(a, x.i64), whole(c, x.i64), "")); break;
      default: throw Refused("`" + std::string(kAmirOps[idx(d.op)].mnemonic) + "` of the card", 0);
    }
  }
  for (uint32_t e = 0; e < table_.size(); ++e) {
    LLVMValueRef i = x.ci64(e), v = made[table_[e]];
    if (g[table_[e]].boolean) v = LLVMBuildUIToFP(b, v, x.f64, "");
    LLVMBuildStore(b, v, LLVMBuildGEP2(b, x.f64, table, &i, 1, ""));
  }
  LLVMValueRef holds = LLVMConstInt(x.i1, 1, 0);
  for (const Graph::Check& c : g.checks()) {
    LLVMValueRef v = made[c.node], ok;
    if (g[c.node].boolean)
      ok = c.value != 0.0 ? v : LLVMBuildNot(b, v, "");
    else if (c.truth)
      ok = LLVMBuildFCmp(b, c.value != 0.0 ? LLVMRealONE : LLVMRealOEQ, v, zero, "");
    else
      ok = LLVMBuildFCmp(b, LLVMRealOEQ, v, x.constF(c.value, 1), "");
    holds = LLVMBuildAnd(b, holds, ok, "");
  }
  LLVMBuildRet(b, holds);
  return fn;
}

}  // namespace vams::be
