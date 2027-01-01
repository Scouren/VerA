// Derivatives in forward mode: a value's tangents, one per unknown it depends on, as scalars or in vectors (W_), and the rules
// that make them.
#include <algorithm>
#include <array>
#include <format>
#include <utility>
#include <vector>

#include "emitter.h"

namespace vams::be {

// ---- values and tangents ----------------------------------------------------------------------
LLVMValueRef KernelEmitter::value(uint32_t user, uint32_t id) {
  if (storedBit(id)) return number(cachedBit(plan->slot[id]));
  if (id < spilled_.size() && spilled_[id]) return LLVMBuildLoad2(b, valueType(id), valSlot_[id], "");
  if (id >= val_.size() || !val_[id]) {
    fail(std::format("%{} uses %{} before it is defined in layout order", user, id));
    return zero;
  }
  return val_[id];
}

// The tangent of value `id` with respect to unknown `u`: zero (a constant) outside its
// dependence set.
LLVMValueRef KernelEmitter::tangent(uint32_t id, uint32_t u) {
  if (id >= tan_.size()) return zero;
  const Set& d = D.dep[id];
  auto it = std::ranges::lower_bound(d, u);
  if (it == d.end() || *it != u) return zero;
  size_t k = static_cast<size_t>(it - d.begin());
  if (!tanNeeded_[id]) {  // the liveness analysis missed a reader of this tangent (a bug in it)
    fail(std::format("the tangent of %{} is read but was not marked as needed", id));
    return zero;
  }
  if (W_) return lane(vectorOf(id, place_[u] / W_), u);
  if (spilled_[id]) return load(tanSlot_[id][k]);
  return k < tan_[id].size() && tan_[id][k] ? tan_[id][k] : zero;
}

// The tangent of `id` along the unknowns of group g; null: 0.
LLVMValueRef KernelEmitter::vectorOf(uint32_t id, uint32_t g) {
  if (id >= tan_.size() || !inGroup(D.dep[id], g)) return nullptr;
  if (!tanNeeded_[id]) {
    fail(std::format("the tangent of %{} is read but was not marked as needed", id));
    return nullptr;
  }
  if (spilled_[id]) return loadVector(tanSlot_[id][g]);
  return g < vec_[id].size() ? vec_[id][g] : nullptr;
}

bool KernelEmitter::inGroup(const Set& d, uint32_t g) const {
  return std::ranges::any_of(d, [&](uint32_t u) { return place_[u] / W_ == g; });
}

// tan_[i], computed one by one, as vectors
void KernelEmitter::seal(uint32_t i) {
  if (!W_ || tan_[i].empty()) return;
  std::vector<LLVMValueRef> t = std::move(tan_[i]);
  tan_[i].clear();
  vectors(i, [&](uint32_t g) {
    return gathered(D.dep[i], g, [&](size_t k) { return k < t.size() && t[k] ? t[k] : zero; });
  });
}

// `scaled`, lane by lane
LLVMValueRef KernelEmitter::scaledVector(LLVMValueRef k, LLVMValueRef t, bool finite) {
  if (!t) return nullptr;
  if (finite && k == one) return t;
  LLVMValueRef p = fmul(splatOf(k), t);
  return finite ? p : LLVMBuildSelect(b, LLVMBuildFCmp(b, LLVMRealOEQ, t, zeros(), ""), zeros(), p, "");
}

LLVMValueRef KernelEmitter::splatOf(LLVMValueRef k) {
  if (LLVMIsConstant(k)) return x.splat(k, W_);
  auto& [at, v] = splats_[k];
  LLVMBasicBlockRef here = LLVMGetInsertBlock(b);
  if (at != here) at = here, v = x.splat(k, W_);
  return v;
}

LLVMValueRef KernelEmitter::addVector(LLVMValueRef a, LLVMValueRef c, bool minus) {
  if (!c) return a;
  if (!a) return minus ? fneg(c) : c;
  return minus ? fsub(a, c) : fadd(a, c);
}

// Whether this kernel computes derivatives of value i (what the set-up kept has none).
bool KernelEmitter::differentiates(uint32_t i) const {
  return live_[i] && tanNeeded_[i] && !(plan && plan->cached(i) && !plan->isWarm(i));
}

// The unknowns `present` in groups of at most w, each those that most values depend on together.
std::vector<std::vector<uint32_t>> KernelEmitter::laneGroups(const std::vector<uint32_t>& present, unsigned w) const {
  const size_t n = present.size();
  std::unordered_map<uint32_t, size_t> index;
  for (size_t k = 0; k < n; ++k) index[present[k]] = k;
  std::vector<uint32_t> together(n * n, 0);  // values that depend on both
  std::vector<size_t> on;
  for (uint32_t i = 0; i < body.insts.size(); ++i) {
    if (!differentiates(i)) continue;
    on.clear();
    for (uint32_t u : D.dep[i]) on.push_back(index.at(u));
    for (size_t u : on)
      for (size_t v : on) ++together[u * n + v];
  }
  std::vector<std::vector<uint32_t>> groups;
  std::vector<uint8_t> taken(n, 0);
  for (size_t left = n; left != 0;) {
    size_t first = n;
    for (size_t k = 0; k < n; ++k)
      if (!taken[k] && (first == n || together[k * n + k] > together[first * n + first])) first = k;
    std::vector<size_t> own{first};
    taken[first] = 1, --left;
    while (own.size() < w && left != 0) {
      size_t best = n;
      uint64_t most = 0;
      for (size_t k = 0; k < n; ++k) {
        uint64_t sum = 0;
        for (size_t o : own) sum += together[k * n + o];
        if (!taken[k] && (best == n || sum > most)) best = k, most = sum;
      }
      own.push_back(best), taken[best] = 1, --left;
    }
    std::ranges::sort(own);
    groups.emplace_back();
    for (size_t k : own) groups.back().push_back(present[k]);
  }
  return groups;
}

// Which unknowns share a vector: all of them if they fit, else those most values depend on together.
void KernelEmitter::chooseTangentLanes() {
  W_ = 0;
  // (a device of --emit=core is a GPU's kernel for one thread, but its arrays have a stride of 1 and a CPU's vectors; four elements at once
  // have a lane each)
  if (point() || setup() || ((lanes_ || device_) && (!x.core || dense_)) || noise_ || unwieldy(m)) return;
  const uint32_t cols = D.unknowns + static_cast<uint32_t>(D.aux.size());
  std::vector<uint32_t> uses(cols, 0);
  uint64_t scalars = 0, apart = 0;  // apart: without those that are another's with the sign turned
  findTurned();
  for (uint32_t i = 0; i < body.insts.size(); ++i) {
    if (!differentiates(i)) continue;
    for (uint32_t u : D.dep[i]) ++uses[u];
    scalars += D.dep[i].size();
    apart += turned_.empty() || turned_[i].empty() ? D.dep[i].size()
                                                   : static_cast<uint64_t>(std::ranges::count(turned_[i], kNone32));
  }
  std::vector<uint32_t> present;
  for (uint32_t u = 0; u < cols; ++u)
    if (uses[u]) present.push_back(u);
  if (present.size() < 2 || present.size() > 256) return;
  // Four lanes also where eight would do: a compact model has 4 to 10 unknowns, so a 512-bit vector is half
  // empty and costs its two ports whole (PSP103 2.25 us an iterate against 3.0, HICUM 0.86 / 1.05).
  unsigned w = x.core ? 4u : std::min(4u, x.target.vectorWidth);
  while (w > 2 && w / 2 >= present.size()) w /= 2;
  if (w < 2) return;
  std::vector<std::vector<uint32_t>> members{present};
  if (present.size() > w) members = laneGroups(present, w);
  place_.assign(cols, 0);
  for (size_t g = 0; g < members.size(); ++g)
    for (size_t k = 0; k < members[g].size(); ++k) place_[members[g][k]] = static_cast<uint32_t>(g * w + k);
  W_ = w;
  used_.assign(cols, 0);
  for (uint32_t u : present) used_[u] = 1;
  for (uint32_t u = 0; u < T_->size() && u < cols;
       ++u)  // what the kernel itself adds to a row (a branch's flow, an implicit unknown) needs a lane too
    if (!used_[u] && !(u >= D.nets && D.isDirect(u - D.nets))) {
      size_t g = 0;
      while (g < members.size() && members[g].size() == w) ++g;
      if (g == members.size()) members.emplace_back();
      place_[u] = static_cast<uint32_t>(g * w + members[g].size());
      members[g].push_back(u), used_[u] = 1;
    }
  uint64_t vectors = 0;
  for (uint32_t i = 0; i < body.insts.size(); ++i) {
    if (!live_[i] || !tanNeeded_[i] || (plan && plan->cached(i))) continue;
    for (uint32_t g = 0; g < members.size(); ++g) vectors += inGroup(D.dep[i], g);
  }
  groups_ = static_cast<uint32_t>(members.size());
  if (scalars * 10 < vectors * 18 || apart * 10 < vectors * 13)
    W_ = 0;  // too few unknowns per value: what a vector saves goes into the moves in and out
  if (W_) vec_.assign(body.insts.size(), {}), turned_.clear();
}

bool KernelEmitter::isTurned(uint32_t i, size_t k) const {
  return !turned_.empty() && k < turned_[i].size() && turned_[i][k] != kNone32;
}

void KernelEmitter::findTurned() {
  if (!lanes_ || W_ || point() || (!x.core && (D.flows || D.implicit))) return;
  const uint32_t n = static_cast<uint32_t>(body.insts.size());
  turned_.assign(n, {});
  const auto isValue = [](ir::Operand k) {
    return k == ir::Operand::V || k == ir::Operand::O;
  };
  for (uint32_t i = 0; i < n; ++i) {
    const ir::Inst& in = body.insts[i];
    const Set& d = D.dep[i];
    if (d.size() < 2) continue;
    if (static_cast<AOp>(in.op) == AOp::Potential) {
      turned_[i] = {kNone32, 0};
      continue;
    }
    std::array<uint32_t, 3> from{};
    size_t count = 0;
    switch (static_cast<AOp>(in.op)) {
      case AOp::Phi:
      case AOp::Neg:
      case AOp::IntToReal:
      case AOp::Add:
      case AOp::Sub:
      case AOp::Mul:
      case AOp::Div:
      case AOp::Mod:
      case AOp::Pow:
      case AOp::Select:
      case AOp::Call: {
        const ir::OpInfo& oi = kAmirOps[in.op];
        for (const auto& [kind, v] : {std::pair(oi.a, in.a), std::pair(oi.b, in.b), std::pair(oi.c, in.c)})
          if (isValue(kind) && v < n &&
              !(static_cast<AOp>(in.op) == AOp::Select && v == in.a && v != in.b && v != in.c))
            from[count++] = v;
        break;
      }
      default: continue;
    }
    if (std::any_of(from.begin(), from.begin() + count, [&](uint32_t v) { return v >= i; })) continue;  // a loop
    const auto at = [&](uint32_t v, uint32_t u) {
      return std::ranges::lower_bound(D.dep[v], u);
    };
    turned_[i].assign(d.size(), kNone32);
    for (size_t k = 1; k < d.size(); ++k)
      for (size_t to = 0; to < k && turned_[i][k] == kNone32; ++to) {
        if (turned_[i][to] != kNone32) continue;
        bool all = true;
        for (size_t f = 0; f < count && all; ++f) {
          const Set& o = D.dep[from[f]];
          const auto a = at(from[f], d[to]), c = at(from[f], d[k]);
          const bool hasA = a != o.end() && *a == d[to], hasC = c != o.end() && *c == d[k];
          all = hasA == hasC &&
                (!hasA || (!turned_[from[f]].empty() && turned_[from[f]][static_cast<size_t>(c - o.begin())] ==
                                                            static_cast<uint32_t>(a - o.begin())));
        }
        if (all) turned_[i][k] = static_cast<uint32_t>(to);
      }
  }
}

// a + c or a - c of two tangents (or charges' tangents), one of which may be the constant 0. The sign of a zero is not
// the interpreter's then; no output of the node form keeps it (every sum of the outputs starts at +0).
LLVMValueRef KernelEmitter::plus(LLVMValueRef a, LLVMValueRef c, bool minus) {
  if (!point()) {
    if (isZero(c)) return a;
    if (isZero(a)) return minus ? fneg(c) : c;
  }
  return minus ? fsub(a, c) : fadd(a, c);
}

// d(out)/dx = ka * d(a)/dx [+ kb * d(c)/dx]: the interpreter's `lin`. fa, fb: ka (kb) is finite whenever
// the value itself is (scaled()).
void KernelEmitter::lin(uint32_t i, uint32_t a, LLVMValueRef ka, bool fa, uint32_t c, LLVMValueRef kb, bool fb) {
  if (W_)
    return vectors(i, [&](uint32_t g) {
      LLVMValueRef t = LLVMIsNull(ka) ? nullptr : scaledVector(ka, vectorOf(a, g), fa);
      return c == kNone32 || LLVMIsNull(kb) ? t : addVector(t, scaledVector(kb, vectorOf(c, g), fb));
    });
  tangents(i, [&](uint32_t u) {
    LLVMValueRef t = scaled(ka, tangent(a, u), fa);
    return c == kNone32 ? t : plus(t, scaled(kb, tangent(c, u), fb));
  });
}

// k * t, but 0 where t is 0 whatever k is: the interpreter keeps an infinite or NaN slope
// out of a column the operand does not depend on. `finite`: a slope that is infinite or NaN only where the
// value it belongs to is (a factor of a product, exp): then the evaluation is lost with or without the
// test, which costs a mask per product and most of LLVM's time in instcombine. What it also did, a 0.0
// for a -0.0, the sums the tangents end in do: they start from 0.0.
LLVMValueRef KernelEmitter::scaled(LLVMValueRef k, LLVMValueRef t, bool finite) {
  {  // what LLVM would fold is not emitted in the first place (the same IEEE results)
    if (LLVMIsAConstantFP(t)) {
      LLVMBool lost = 0;
      double v = LLVMConstRealGetDouble(t, &lost);
      if (v == 0.0) return zero;      // t == 0: 0 whatever k is
      if (v == 1.0) return k;         // k * 1.0 is k
      if (v == v) return fmul(k, t);  // a non-zero constant: no test
    }
    if (finite) return k == one ? t : fmul(k, t);
    if (k == one)
      return LLVMBuildSelect(b, LLVMBuildFCmp(b, LLVMRealOEQ, t, zero, ""), zero, t,
                             "");  // 1.0 * t is t; -0.0 still becomes 0.0
  }
  return select(LLVMBuildFCmp(b, LLVMRealOEQ, t, zero, ""), zero, fmul(k, t));
}

// d(a / c) = (da - dc * v) * (1 / c), as autodiff.cpp has it: one division however many unknowns there are.
// No test for a zero tangent: where 1 / c or v is infinite the value is lost anyway.
void KernelEmitter::quotient(uint32_t i, uint32_t a, uint32_t c, LLVMValueRef v, LLVMValueRef y) {
  const uint32_t cell = plan && v_ != Variant::Cache ? plan->reciprocalOf(c) : kNone32;
  LLVMValueRef r = nullptr;
  if (cell == kNone32) {
    r = fdiv(one, y);
  } else {
    const auto [base, element] = cellOf(cell);
    r = loadAt(base, element);
  }
  if (W_)
    return vectors(i, [&](uint32_t g) -> LLVMValueRef {
      LLVMValueRef t = addVector(vectorOf(a, g), scaledVector(v, vectorOf(c, g), true), true);
      return t ? scaledVector(r, t, true) : nullptr;
    });
  tangents(i, [&](uint32_t u) {
    LLVMValueRef s = tangent(a, u), t = scaled(v, tangent(c, u), true);
    if (LLVMIsAConstantFP(t) && LLVMIsNull(t)) return scaled(r, s, true);
    return scaled(r, LLVMIsAConstantFP(s) && LLVMIsNull(s) ? fneg(t) : fsub(s, t), true);
  });
}

// a + c or a - c: no test for a zero tangent, as nothing is multiplied
void KernelEmitter::sum(uint32_t i, uint32_t a, uint32_t c, bool minus) {
  if (W_) return vectors(i, [&](uint32_t g) { return addVector(vectorOf(a, g), vectorOf(c, g), minus); });
  tangents(i, [&](uint32_t u) {
    LLVMValueRef s = tangent(a, u), t = tangent(c, u);
    if (LLVMIsAConstantFP(t) && LLVMIsNull(t)) return s;
    if (LLVMIsAConstantFP(s) && LLVMIsNull(s)) return minus ? fneg(t) : t;
    return minus ? fsub(s, t) : fadd(s, t);
  });
}

// lin(i, a, 1.0): 1.0 * t is t
void KernelEmitter::follow(uint32_t i, uint32_t a) {
  if (W_) return vectors(i, [&](uint32_t g) { return vectorOf(a, g); });
  tangents(i, [&](uint32_t u) { return tangent(a, u); });
}

// Small signal: d(out) = (re + j im) d(a), the interpreter's acGain (columns u < W are
// real parts, W + u imaginary ones).
LLVMValueRef KernelEmitter::gainColumn(uint32_t a, uint32_t u, LLVMValueRef re, LLVMValueRef im) {
  const uint32_t W = D.W;
  auto term = [&](LLVMValueRef k, LLVMValueRef t) {
    return select(LLVMBuildFCmp(b, LLVMRealUNE, t, zero, ""), fmul(k, t), zero);
  };
  if (u < W) return fsub(term(re, tangent(a, u)), term(im, tangent(a, u + W)));
  return fadd(term(re, tangent(a, u)), term(im, tangent(a, u - W)));
}

void KernelEmitter::acGain(uint32_t i, uint32_t a, LLVMValueRef re, LLVMValueRef im) {
  tangents(i, [&](uint32_t u) { return gainColumn(a, u, re, im); });
}

}  // namespace vams::be
