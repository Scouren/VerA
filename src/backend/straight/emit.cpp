// Code for the bodies of a straight-line kernel and for `admit` (emit.h).
#include "emit.h"

#include "../../../runtime/vams_core.h"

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

// The nodes that `outputs` hang on, operands first, in the order in which the outputs need them.
std::vector<NodeRef> asNeeded(const Graph& g, std::span<const NodeRef> outputs) {
  std::vector<NodeRef> order;
  std::vector<uint8_t> there(g.size(), 0);
  std::vector<std::pair<NodeRef, bool>> work;
  for (NodeRef root : outputs) {
    work.emplace_back(root, false);
    while (!work.empty()) {
      const auto [r, ready] = work.back();
      work.pop_back();
      if (there[r]) continue;
      const bool leaf = g[r].uniform || g[r].leaf != Leaf::None;
      if (ready || leaf) {
        there[r] = 1, order.push_back(r);
        continue;
      }
      work.emplace_back(r, true);
      for (NodeRef o : {g[r].c, g[r].b, g[r].a})
        if (o != kNone32 && !there[o]) work.emplace_back(o, false);
    }
  }
  return order;
}

}  // namespace

StraightCode::StraightCode(Unit& unit, const StraightKernel& kernel, const CardPlaces& card, uint32_t fields)
    : x(unit), b(unit.b), k(kernel), g(kernel.g), card_(card), fields_(fields) {
  fused_ = k.fused();
  // The table's entries are numbered before any code is made: the same in the host's text and in a graphics card's.
  for (const auto& outputs : {k.outputs(true), k.accepted, k.limited})
    for (NodeRef r : asNeeded(g, outputs))
      if (g[r].uniform && !(g[r].op == AOp::Const && g[r].leaf == Leaf::None) &&
          entry_.try_emplace(r, static_cast<uint32_t>(table_.size())).second)
        table_.push_back(r);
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
// which a machine without that limit would begin them: of what is ready, first what has the longest way to go to an output.
std::vector<NodeRef> StraightCode::schedule(std::span<const NodeRef> outputs) const {
  std::vector<NodeRef> order = asNeeded(g, outputs);
  if (x.target.isCard()) return order;                     // a card has threads for that, and pays for every live value
  std::vector<uint32_t> place(g.size(), kNone32);
  constexpr double per = 4.0;                              // operations that begin in a cycle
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
  for (NodeRef r : order)
    if (!g[r].uniform && g[r].leaf == Leaf::None)
      for (NodeRef o : {g[r].a, g[r].b, g[r].c})
        if (o != kNone32) ++waits[r], users[o].push_back(r);
  std::vector<double> way(g.size(), 0.0);  // to the last output that hangs on it, in cycles
  for (size_t i = order.size(); i-- > 0;) {
    for (NodeRef u : users[order[i]]) way[order[i]] = std::max(way[order[i]], way[u]);
    way[order[i]] += cost(order[i]).second;
  }
  std::ranges::stable_sort(order, std::greater<>(), [&](NodeRef r) { return way[r]; });
  for (uint32_t i = 0; i < order.size(); ++i) {
    place[order[i]] = i;
    if (waits[order[i]] == 0) later.emplace(0.0, i);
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

// The nodes of `outputs` on `lanes` values, in the order of schedule(); `done` gets each output as soon as it is there.
void StraightCode::values(std::span<const NodeRef> outputs, unsigned lanes, const Source& from,
                          const std::function<void(uint32_t, LLVMValueRef)>& done) {
  std::vector<LLVMValueRef> made(g.size(), nullptr);
  auto leaf = [&](NodeRef r) -> LLVMValueRef {
    const GraphNode& d = g[r];
    if (d.uniform) {
      if (d.op == AOp::Const && d.leaf == Leaf::None) return x.constF(d.value, lanes);
      LLVMValueRef v = from.entry(entry_.at(r));
      return d.boolean ? LLVMBuildFCmp(b, LLVMRealUNE, v, x.constF(0.0, lanes), "") : v;
    }
    if (d.leaf != Leaf::Unknown) return from.leaf(d.leaf, d.a);
    LLVMValueRef v = from.leaf(Leaf::Unknown, d.a);
    if (k.reference == 255 || !(k.floating >> d.a & 1)) return v;
    return LLVMBuildFSub(b, v, from.leaf(Leaf::Unknown, k.reference), "");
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
  std::multimap<NodeRef, uint32_t> outputsOf;
  for (uint32_t i = 0; i < outputs.size(); ++i) outputsOf.emplace(outputs[i], i);
  for (NodeRef r : schedule(outputs)) {
    if (g[r].op == AOp::Mul && fused_[r]) continue;
    made[r] = g[r].uniform || g[r].leaf != Leaf::None ? leaf(r) : operation(r);
    // (a truth that is an output is 1 or 0)
    for (auto [o, end] = outputsOf.equal_range(r); o != end; ++o)
      done(o->second, g[r].boolean ? LLVMBuildUIToFP(b, made[r], x.vec(lanes), "") : made[r]);
  }
}

// 0, or no number where one of `values` is none.
LLVMValueRef StraightCode::taintOf(std::span<const LLVMValueRef> values, unsigned lanes) {
  LLVMValueRef zero = x.constF(0.0, lanes), sum = zero;
  for (LLVMValueRef v : values) sum = x.intrinsic("llvm.fma", {v, zero, sum});
  return sum;
}

LLVMValueRef StraightCode::body(const std::string& name, Of of, std::span<const NodeRef> outputs, unsigned width,
                                bool mixed) {
  const bool limits = of == Of::Limit;
  const auto [fn, table, in, out, at] = begin(name);
  // One element goes as two equal lanes: of a scalar choice x86-64 makes a branch, and a wrong guess costs more than all of it.
  // (The fence holds both together up to the store. Without it LLVM takes the operations before it for one lane alone, and
  // their choices are branches again.)
  const unsigned lanes = std::max(width, 2u);
  const LLVMTypeRef vector = x.vec(lanes);
  auto read = [&, in = in, at = at](uint32_t c) {
    LLVMValueRef from = element(in, c, at);
    return width == 1 ? x.splat(load(x.f64, from), lanes) : load(vector, from);
  };
  auto write = [&, out = out, at = at](uint32_t i, LLVMValueRef v) {
    if (width == 1) v = LLVMBuildExtractElement(b, x.intrinsic("llvm.arithmetic.fence", {v}), x.ci32(0), "");
    LLVMSetAlignment(LLVMBuildStore(b, v, element(out, i, at)), 8);
  };
  const auto n = static_cast<uint32_t>(k.unknowns.size()), first = limits ? n : 0;  // where the point's columns begin
  LLVMValueRef taint = nullptr;
  Source from;
  from.entry = [&, table = table](uint32_t e) {
    LLVMValueRef i = x.ci64(mixed ? uint64_t(e) * lanes : e), p = LLVMBuildGEP2(b, x.f64, table, &i, 1, "");
    return mixed ? load(vector, p) : x.splat(load(x.f64, p), lanes);
  };
  from.leaf = [&](Leaf kind, uint32_t number) {
    switch (kind) {
      case Leaf::Taint: return taint;
      case Leaf::Field: return read(first + n + number);
      case Leaf::Iterate: return read(number);
      case Leaf::Before: return read(n + number);
      case Leaf::State:
        return read(first + n + fields_ +
                    static_cast<uint32_t>(std::ranges::find(k.states, number) - k.states.begin()));
      default: return read(first + number);
    }
  };
  if (limits) {  // the point may be written where the iterate stands: after everything is read
    std::vector<LLVMValueRef> made(outputs.size());
    values(outputs, lanes, from, [&](uint32_t i, LLVMValueRef v) { made[i] = v; });
    LLVMValueRef moved = nullptr;
    for (uint32_t i = 0; i < outputs.size(); ++i) {
      if (g[outputs[i]].leaf != Leaf::None) continue;
      LLVMValueRef d = LLVMBuildFCmp(b, LLVMRealUNE, made[i], read(i), "");
      moved = moved ? LLVMBuildOr(b, moved, d, "") : d;
    }
    for (uint32_t i = 0; i < outputs.size(); ++i) write(i, made[i]);
    LLVMBuildRet(b, moved ? any(moved, lanes) : LLVMConstInt(x.i1, 0, 0));
    return fn;
  }
  // (Whether the outputs are finite nobody asks: docs/core.md.)
  std::vector<LLVMValueRef> unknowns;
  for (uint32_t u = 0; u < n; ++u) unknowns.push_back(read(u));
  taint = taintOf(unknowns, lanes);
  values(outputs, lanes, from, write);
  LLVMBuildRet(b, LLVMConstInt(x.i1, 0, 0));
  return fn;
}

LLVMValueRef StraightCode::window(const std::string& name, unsigned threads) {
  const LLVMTypeRef global = threads ? LLVMPointerTypeInContext(x.c, 1) : x.ptr, i32 = x.i32, i64 = x.i64, f64 = x.f64,
                    f32 = LLVMFloatTypeInContext(x.c);
  std::array<LLVMTypeRef, 18> fields;
  std::fill_n(fields.begin(), 11, global), std::fill(fields.begin() + 11, fields.end(), i32);
  const LLVMTypeRef args = LLVMStructTypeInContext(x.c, fields.data(), 18, 0);
  const bool amd = threads && x.target.triple.starts_with("amdgcn");
  // An AMD kernel takes the arguments themselves, one struct; the others an address of them.
  std::array<LLVMTypeRef, 2> types{amd ? args : x.ptr, i64};
  const LLVMValueRef fn =
      LLVMAddFunction(x.mod, name.c_str(), LLVMFunctionType(x.voidTy, types.data(), threads ? 1 : 2, 0));
  if (!threads) LLVMSetLinkage(fn, LLVMInternalLinkage);
  if (amd) {
    constexpr unsigned kAmdGpuKernel = 91;  // llvm::CallingConv::AMDGPU_KERNEL
    LLVMSetFunctionCallConv(fn, kAmdGpuKernel);
  } else if (threads) {
    constexpr unsigned kPtxKernel = 71;  // llvm::CallingConv::PTX_Kernel
    LLVMSetFunctionCallConv(fn, kPtxKernel);
    LLVMAddAttributeAtIndex(fn, 1, LLVMCreateTypeAttribute(x.c, LLVMGetEnumAttributeKindForName("byval", 5), args));
    x.attr(fn, 1, "align", 8);
  }
  auto block = [&](const char* what) {
    return LLVMAppendBasicBlockInContext(x.c, fn, what);
  };
  LLVMBasicBlockRef entry = block("entry"), run = block("run"), mark = block("mark"), marked = block("marked"),
                    done = block("done");
  LLVMPositionBuilderAtEnd(b, entry);
  enum {
    X,
    Last,
    Slot,
    Seed,
    Limited,
    Cells,
    Partials,
    Rows,
    Multiplier,
    Card,
    Tables,
    FirstPoint,
    FirstCell,
    FirstPartial,
    Instances,
    Lanes,
    Live,
    Slots
  };
  auto arg = [&](unsigned f) {
    LLVMValueRef all = LLVMGetParam(fn, 0), v = amd ? LLVMBuildExtractValue(b, all, f, "")
                                                    : LLVMBuildLoad2(b, f < FirstPoint ? global : i32,
                                                                     LLVMBuildStructGEP2(b, args, all, f, ""), "");
    return f < FirstPoint ? v : LLVMBuildZExt(b, v, i64, "");
  };
  auto at = [&](LLVMTypeRef type, LLVMValueRef base, LLVMValueRef index) {
    return LLVMBuildGEP2(b, type, base, &index, 1, "");
  };
  auto get = [&](LLVMTypeRef type, LLVMValueRef base, LLVMValueRef index) {
    return LLVMBuildLoad2(b, type, at(type, base, index), "");
  };
  auto word = [&](LLVMValueRef base, LLVMValueRef index) {
    return LLVMBuildZExt(b, get(i32, base, index), i64, "");
  };
  auto add = [&](LLVMValueRef p, LLVMValueRef q) {
    return LLVMBuildAdd(b, p, q, "");
  };
  auto mul = [&](LLVMValueRef p, LLVMValueRef q) {
    return LLVMBuildMul(b, p, q, "");
  };
  LLVMValueRef element = threads ? nullptr : LLVMGetParam(fn, 1);
  if (threads) {  // the thread's number in the launch
    auto special = [&](std::string_view what) {
      LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID(what.data(), what.size()), nullptr, 0);
      return LLVMBuildZExt(b, LLVMBuildCall2(b, LLVMGlobalGetValueType(f), f, nullptr, 0, ""), i64, "");
    };
    LLVMValueRef in = special(amd ? "llvm.amdgcn.workitem.id.x" : "llvm.nvvm.read.ptx.sreg.tid.x"),
                 group = special(amd ? "llvm.amdgcn.workgroup.id.x" : "llvm.nvvm.read.ptx.sreg.ctaid.x");
    element = add(mul(group, x.ci64(threads)), in);
  }
  const LLVMValueRef lanes = arg(Lanes), instances = arg(Instances), instance = LLVMBuildUDiv(b, element, lanes, ""),
                     lane = LLVMBuildURem(b, element, lanes, "");
  LLVMBuildCondBr(b,
                  LLVMBuildAnd(b, LLVMBuildICmp(b, LLVMIntULT, instance, instances, ""),
                               LLVMBuildICmp(b, LLVMIntULT, lane, arg(Live), ""), ""),
                  run, done);

  // The iterate, and the point it was last evaluated at.
  LLVMPositionBuilderAtEnd(b, run);
  const LLVMValueRef plane = word(arg(Slot), lane), seed = word(arg(Seed), lane), slots = arg(Slots), unknowns = arg(X),
                     last = arg(Last), none = LLVMBuildICmp(b, LLVMIntEQ, seed, x.ci64(VAMS_CORE_NO_SEED), "");
  const auto n = static_cast<uint32_t>(k.unknowns.size());
  std::vector<LLVMValueRef> iterate(n), before(n), point(n), kept(n);
  for (uint32_t u = 0; u < n; ++u) {
    LLVMValueRef own = add(add(arg(FirstPoint), mul(x.ci64(u), instances)), instance);
    LLVMValueRef row = mul(word(arg(Rows), own), slots);
    kept[u] = at(f64, last, add(mul(own, slots), plane));
    iterate[u] = get(f64, unknowns, add(row, plane));
    before[u] = LLVMBuildLoad2(b, f64, LLVMBuildSelect(b, none, kept[u], at(f64, unknowns, add(row, seed)), ""), "");
  }
  const LLVMValueRef m = get(f64, arg(Multiplier), instance),
                     table = at(f64, arg(Tables), mul(word(arg(Card), instance), x.ci64(table_.size())));
  Source from;
  LLVMValueRef taint = nullptr;
  std::vector<LLVMValueRef>* here = &before;  // the potentials that expressions read
  from.entry = [&](uint32_t e) {
    return get(f64, table, x.ci64(e));
  };
  from.leaf = [&](Leaf kind, uint32_t number) {
    switch (kind) {
      case Leaf::Taint: return taint;
      case Leaf::Field: return m;
      case Leaf::Iterate: return iterate[number];
      case Leaf::Before: return before[number];
      default: return (*here)[number];
    }
  };
  point = iterate;
  if (!k.limited.empty()) values(k.limited, 1, from, [&](uint32_t i, LLVMValueRef v) { point[i] = v; });
  here = &point;
  const std::vector<NodeRef> outputs = k.outputs(true);
  std::vector<LLVMValueRef> out(outputs.size());
  taint = taintOf(point, 1);
  values(outputs, 1, from, [&](uint32_t i, LLVMValueRef v) { out[i] = v; });

  // Back to the iterate along the partials; a floating column's way is taken against the reference's.
  std::vector<LLVMValueRef> away(n);
  for (uint32_t u = 0; u < n; ++u) away[u] = LLVMBuildFSub(b, iterate[u], point[u], "");
  const auto currents = static_cast<uint32_t>(k.currents.size()), g0 = currents,
             q0 = g0 + static_cast<uint32_t>(k.conductances.size()), c0 = q0 + static_cast<uint32_t>(k.charges.size());
  auto carry = [&](const std::vector<StraightKernel::Entry>& partials, uint32_t first,
                   const std::vector<StraightKernel::Entry>& rows, uint32_t to) {
    for (uint32_t e = 0; e < partials.size(); ++e) {
      LLVMValueRef step = away[partials[e].column];
      if (k.reference != 255 && k.floating >> partials[e].column & 1)
        step = LLVMBuildFSub(b, step, away[k.reference], "");
      const auto row = std::ranges::find(rows, partials[e].row, &StraightKernel::Entry::row) - rows.begin();
      LLVMValueRef& sum = out[to + static_cast<uint32_t>(row)];
      sum = LLVMBuildFAdd(b, sum, LLVMBuildFMul(b, out[first + e], step, ""), "");
    }
  };
  carry(k.conductances, g0, k.currents, 0);
  carry(k.capacitances, c0, k.charges, q0);

  for (uint32_t u = 0; u < n; ++u) LLVMBuildStore(b, point[u], kept[u]);
  auto put = [&](LLVMValueRef base, unsigned first, LLVMTypeRef type, uint32_t index, LLVMValueRef v) {
    LLVMValueRef row = add(add(arg(first), mul(x.ci64(index), instances)), instance);
    LLVMBuildStore(b, v, at(type, base, add(mul(row, lanes), lane)));
  };
  const LLVMValueRef cells = arg(Cells), partials = arg(Partials);
  for (uint32_t i = 0, cell = 0, partial = 0; i < out.size(); ++i)
    if (i < g0 || (i >= q0 && i < c0))
      put(cells, FirstCell, f64, cell++, out[i]);
    else
      put(partials, FirstPartial, f32, partial++, LLVMBuildFPTrunc(b, out[i], f32, ""));

  // Evaluated elsewhere than at the iterate; where rounding alone moved an unknown it was not.
  LLVMValueRef moved = LLVMConstInt(x.i1, 0, 0);
  for (uint32_t u = 0; u < n; ++u) {
    LLVMValueRef same = LLVMBuildFCmp(b, LLVMRealOEQ, iterate[u], point[u], "");
    for (uint32_t j = 0; j < n; ++j) {
      LLVMValueRef again = LLVMBuildFAdd(b, iterate[j], LLVMBuildFSub(b, iterate[u], iterate[j], ""), "");
      same = LLVMBuildOr(b, same,
                         LLVMBuildAnd(b, LLVMBuildFCmp(b, LLVMRealOEQ, point[j], iterate[j], ""),
                                      LLVMBuildFCmp(b, LLVMRealOEQ, point[u], again, ""), ""),
                         "");
    }
    moved = LLVMBuildOr(b, moved, LLVMBuildNot(b, same, ""), "");
  }
  LLVMBuildCondBr(b, moved, mark, marked);
  LLVMPositionBuilderAtEnd(b, mark);
  LLVMBuildStore(b, x.ci32(1), at(i32, arg(Limited), lane));
  LLVMBuildBr(b, marked);
  LLVMPositionBuilderAtEnd(b, marked);
  LLVMBuildBr(b, done);
  LLVMPositionBuilderAtEnd(b, done);
  LLVMBuildRetVoid(b);
  return fn;
}

LLVMValueRef StraightCode::admit(const std::string& name) {
  std::array<LLVMTypeRef, 2> types{x.ptr, x.ptr};
  LLVMValueRef fn = LLVMAddFunction(x.mod, name.c_str(), LLVMFunctionType(x.i1, types.data(), 2, 0));
  LLVMSetLinkage(fn, LLVMInternalLinkage);
  LLVMPositionBuilderAtEnd(b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
  LLVMValueRef card = LLVMGetParam(fn, 0), table = LLVMGetParam(fn, 1);
  x.attr(fn, 1, "readonly"), x.attr(fn, 2, "noalias");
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
  std::vector<uint8_t> seen(g.size(), 0);
  auto make = [&](NodeRef r) {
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
      case Leaf::Param: v = word(d.a); return;
      case Leaf::Temperature: v = word(card_.temperature); return;
      case Leaf::Simparam: v = word(card_.simparams + d.a); return;
      case Leaf::Given: {
        LLVMValueRef i = x.ci64(uint64_t(card_.given) * 8 + d.a);
        LLVMValueRef flag = LLVMBuildLoad2(b, x.i8, LLVMBuildGEP2(b, x.i8, card, &i, 1, ""), "");
        v = LLVMBuildUIToFP(b, LLVMBuildICmp(b, LLVMIntNE, flag, LLVMConstInt(x.i8, 0, 0), ""), x.f64, "");
        return;
      }
      default: throw Refused("a value of the card that depends on the bias (a compiler bug)", 0);
    }
    if (d.op == AOp::Const) {
      v = x.constF(d.value, 1);
      return;
    }
    if (d.op == AOp::Call || d.op == AOp::CallN) {
      v = function(x, d.function, number(d.a), d.b == kNone32 ? nullptr : number(d.b), 1);
      return;
    }
    const bool integer = d.type == Type::Integer;
    if (d.type != Type::Integer && d.type != Type::Real) throw Refused("a 64-bit integer", 0);
    if (d.op == AOp::Select) {
      v = LLVMBuildSelect(b, truth(d.a), number(d.b), number(d.c), "");
      return;
    }
    if (d.op == AOp::LogNot || d.op == AOp::LogAnd || d.op == AOp::LogOr) {
      v = d.op == AOp::LogNot   ? LLVMBuildNot(b, truth(d.a), "")
          : d.op == AOp::LogAnd ? LLVMBuildAnd(b, truth(d.a), truth(d.b), "")
                                : LLVMBuildOr(b, truth(d.a), truth(d.b), "");
      return;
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
  };
  // What `root` hangs on and is not there yet, operands first.
  auto lacking = [&](NodeRef root) {
    std::vector<NodeRef> list, work{root};
    while (!work.empty()) {
      const NodeRef n = work.back();
      work.pop_back();
      if (made[n] || seen[n]) continue;
      seen[n] = 1, list.push_back(n);
      if (g[n].leaf == Leaf::None)
        for (NodeRef o : {g[n].a, g[n].b, g[n].c})
          if (o != kNone32) work.push_back(o);
    }
    for (NodeRef n : list) seen[n] = 0;
    std::ranges::sort(list);
    return list;
  };
  // A layout has thousands of cards that are none of this shape: what is asked of the parameters as they are comes first, what
  // takes the most work last, and the first few that do not hold end it.
  auto effort = [&](std::span<const NodeRef> nodes) {
    uint32_t sum = 0;
    for (NodeRef n : nodes) sum += g[n].op == AOp::Call || g[n].op == AOp::CallN || g[n].op == AOp::Pow ? 40 : 1;
    return sum;
  };
  std::vector<std::pair<uint32_t, uint32_t>> order;  // (effort, check)
  for (uint32_t c = 0; c < g.checks().size(); ++c) order.emplace_back(effort(lacking(g.checks()[c].node)), c);
  std::ranges::sort(order);
  LLVMBasicBlockRef no = LLVMAppendBasicBlockInContext(x.c, fn, "no");
  LLVMValueRef holds = nullptr;
  uint32_t since = 0;
  auto leave = [&] {
    if (!holds) return;
    LLVMBasicBlockRef next = LLVMAppendBasicBlockInContext(x.c, fn, "holds");
    LLVMBuildCondBr(b, holds, next, no);
    LLVMPositionBuilderAtEnd(b, next);
    holds = nullptr, since = 0;
  };
  for (const auto& [_, number] : order) {
    const Graph::Check& c = g.checks()[number];
    const std::vector<NodeRef> nodes = lacking(c.node);
    const uint32_t more = effort(nodes);
    if (more >= 16) leave();
    for (NodeRef n : nodes) make(n);
    LLVMValueRef v = made[c.node], ok;
    if (g[c.node].boolean)
      ok = c.value != 0.0 ? v : LLVMBuildNot(b, v, "");
    else if (c.truth)
      ok = LLVMBuildFCmp(b, c.value != 0.0 ? LLVMRealONE : LLVMRealOEQ, v, zero, "");
    else
      ok = LLVMBuildFCmp(b, LLVMRealOEQ, v, x.constF(c.value, 1), "");
    holds = holds ? LLVMBuildAnd(b, holds, ok, "") : ok;
    if ((since += more + 1) >= 16) leave();
  }
  leave();
  for (NodeRef n : table_)
    for (NodeRef o : lacking(n)) make(o);
  std::array<LLVMValueRef, 4> finite{zero, zero, zero,
                                     zero};  // (side by side: a chain of hundreds of sums waits for itself)
  for (uint32_t e = 0; e < table_.size(); ++e) {
    LLVMValueRef i = x.ci64(e), v = made[table_[e]];
    if (g[table_[e]].boolean) v = LLVMBuildUIToFP(b, v, x.f64, "");
    LLVMBuildStore(b, v, LLVMBuildGEP2(b, x.f64, table, &i, 1, ""));
    // The bodies take 0 times a number of the card for 0: an entry that is finite on the shape's cards has to be so here.
    if (!g[table_[e]].boolean && g.finite(table_[e]))
      finite[e % 4] = x.intrinsic("llvm.fma", {v, zero, finite[e % 4]});  // (infinity times 0 is no number)
  }
  LLVMValueRef all =
      LLVMBuildFAdd(b, LLVMBuildFAdd(b, finite[0], finite[1], ""), LLVMBuildFAdd(b, finite[2], finite[3], ""), "");
  LLVMBuildRet(b, LLVMBuildFCmp(b, LLVMRealOEQ, all, zero, ""));
  LLVMPositionBuilderAtEnd(b, no);
  LLVMBuildRet(b, LLVMConstInt(x.i1, 0, 0));
  return fn;
}

}  // namespace vams::be
