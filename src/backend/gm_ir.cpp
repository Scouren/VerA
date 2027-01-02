// The math library (src/gm/gm_kernels.h) as LLVM IR: the same template as the constant folder's
// and the interpreter's, over values of 1, 2, 4 or 8 lanes. A function is written into the module
// that first calls it (mathFunction) as `vera_gm_<name>[_v<lanes>]`, internal, so LLVM inlines it
// or keeps one copy; llvm_partition.cpp copies it with its callers. One lane on a CPU is a call of
// the native library instead (libvamsdev): the same bits, as fast, and nothing to compile; one
// lane of IR is what a GPU's thread runs.
//
// Only what a target does faster with the same bits depends on the target: a two-register
// permutation for a table of 16, vscalef for a power of two. A target without a fused
// multiply-add (x86-64 below v3) calls the native library instead, lane by lane: it uses the
// instruction when the CPU it runs on has it. tools/vera-gm compares every function at every
// width on every level of x86-64 with the native library, bit for bit.
#include <span>

#include "../gm/gm_kernels.h"
#include "llvm_unit.h"

namespace vams::be {
namespace {

struct Build {  // the function being written
  Unit& x;
  LLVMBuilderRef b;
  unsigned W;
  LLVMTypeRef f, i, m;
  bool branches = false;          // one lane on a CPU, with the library's own branches (keptMath)
  LLVMValueRef tables = nullptr;  // then: where kKept are
};
thread_local Build* cur = nullptr;

LLVMTypeRef lanesOf(LLVMTypeRef scalar, unsigned W) {
  return W == 1 ? scalar : LLVMVectorType(scalar, W);
}
LLVMValueRef splatConst(LLVMValueRef s, unsigned W) {
  if (W == 1) return s;
  std::array<LLVMValueRef, 8> e;
  e.fill(s);
  return LLVMConstVector(e.data(), W);
}

struct IrM {
  LLVMValueRef v = nullptr;
  static IrM of(LLVMValueRef v) { return {v}; }
  friend IrM operator&(IrM a, IrM c) { return {LLVMBuildAnd(cur->b, a.v, c.v, "")}; }
  friend IrM operator|(IrM a, IrM c) { return {LLVMBuildOr(cur->b, a.v, c.v, "")}; }
  friend IrM operator^(IrM a, IrM c) { return {LLVMBuildXor(cur->b, a.v, c.v, "")}; }
  friend IrM operator!(IrM a) { return {LLVMBuildNot(cur->b, a.v, "")}; }
};
struct IrF {
  LLVMValueRef v = nullptr;
  IrF() = default;
  IrF(double d) : v(splatConst(LLVMConstReal(cur->x.f64, d), cur->W)) {}
  static IrF of(LLVMValueRef v) {
    IrF r;
    r.v = v;
    return r;
  }
  friend IrF operator+(IrF a, IrF c) { return of(LLVMBuildFAdd(cur->b, a.v, c.v, "")); }
  friend IrF operator-(IrF a, IrF c) { return of(LLVMBuildFSub(cur->b, a.v, c.v, "")); }
  friend IrF operator*(IrF a, IrF c) { return of(LLVMBuildFMul(cur->b, a.v, c.v, "")); }
  friend IrF operator/(IrF a, IrF c) { return of(LLVMBuildFDiv(cur->b, a.v, c.v, "")); }
  friend IrF operator-(IrF a) { return of(LLVMBuildFNeg(cur->b, a.v, "")); }
  static IrM cmp(LLVMRealPredicate p, IrF a, IrF c) { return {LLVMBuildFCmp(cur->b, p, a.v, c.v, "")}; }
  friend IrM operator<(IrF a, IrF c) { return cmp(LLVMRealOLT, a, c); }
  friend IrM operator<=(IrF a, IrF c) { return cmp(LLVMRealOLE, a, c); }
  friend IrM operator>(IrF a, IrF c) { return cmp(LLVMRealOGT, a, c); }
  friend IrM operator>=(IrF a, IrF c) { return cmp(LLVMRealOGE, a, c); }
  friend IrM operator==(IrF a, IrF c) { return cmp(LLVMRealOEQ, a, c); }
  friend IrM operator!=(IrF a, IrF c) { return cmp(LLVMRealUNE, a, c); }
};
struct IrI {
  LLVMValueRef v = nullptr;
  IrI() = default;
  explicit IrI(uint64_t k) : v(splatConst(cur->x.ci64(k), cur->W)) {}
  static IrI of(LLVMValueRef v) {
    IrI r;
    r.v = v;
    return r;
  }
  friend IrI operator+(IrI a, IrI c) { return of(LLVMBuildAdd(cur->b, a.v, c.v, "")); }
  friend IrI operator-(IrI a, IrI c) { return of(LLVMBuildSub(cur->b, a.v, c.v, "")); }
  friend IrI operator*(IrI a, IrI c) { return of(LLVMBuildMul(cur->b, a.v, c.v, "")); }
  friend IrI operator&(IrI a, IrI c) { return of(LLVMBuildAnd(cur->b, a.v, c.v, "")); }
  friend IrI operator|(IrI a, IrI c) { return of(LLVMBuildOr(cur->b, a.v, c.v, "")); }
  friend IrI operator^(IrI a, IrI c) { return of(LLVMBuildXor(cur->b, a.v, c.v, "")); }
  friend IrI operator<<(IrI a, IrI n) { return of(LLVMBuildShl(cur->b, a.v, n.v, "")); }
  friend IrI operator>>(IrI a, IrI n) { return of(LLVMBuildLShr(cur->b, a.v, n.v, "")); }
  friend IrI operator<<(IrI a, int n) { return a << IrI(static_cast<uint64_t>(n)); }
  friend IrI operator>>(IrI a, int n) { return a >> IrI(static_cast<uint64_t>(n)); }
};

LLVMValueRef intrinsic(const char* name, std::span<LLVMTypeRef> over, std::span<LLVMValueRef> args) {
  LLVMValueRef fn =
      LLVMGetIntrinsicDeclaration(cur->x.mod, LLVMLookupIntrinsicID(name, std::strlen(name)), over.data(), over.size());
  return LLVMBuildCall2(cur->b, LLVMGlobalGetValueType(fn), fn, args.data(), static_cast<unsigned>(args.size()), "");
}

struct IrOps {
  using F = IrF;
  using I = IrI;
  using M = IrM;
  using K = gm::Kernels<IrOps>;
  static I bits(F x) { return I::of(LLVMBuildBitCast(cur->b, x.v, cur->i, "")); }
  static F dbl(I x) { return F::of(LLVMBuildBitCast(cur->b, x.v, cur->f, "")); }
  static F sel(M m, F a, F c) { return F::of(LLVMBuildSelect(cur->b, m.v, a.v, c.v, "")); }
  static I sel(M m, I a, I c) { return I::of(LLVMBuildSelect(cur->b, m.v, a.v, c.v, "")); }
  static M odd(I x) { return M::of(LLVMBuildICmp(cur->b, LLVMIntNE, (x & I(1)).v, I(0).v, "")); }
  static M isNeg(F x) { return M::of(LLVMBuildICmp(cur->b, LLVMIntSLT, bits(x).v, I(0).v, "")); }
  static F call1(const char* name, F a) {
    std::array<LLVMTypeRef, 1> over{cur->f};
    std::array<LLVMValueRef, 1> args{a.v};
    return F::of(intrinsic(name, over, args));
  }
  static F abs(F x) { return dbl(bits(x) & I(~(1ull << 63))); }
  static F withSign(F y, F x) { return dbl(bits(y) | (bits(x) & I(1ull << 63))); }
  static F sqrt(F x) { return call1("llvm.sqrt", x); }
  static F fma(F a, F b, F c) {
    std::array<LLVMTypeRef, 1> over{cur->f};
    std::array<LLVMValueRef, 3> args{a.v, b.v, c.v};
    return F::of(intrinsic("llvm.fma", over, args));
  }
  static M normalPositive(F x) {
    // (LLVM makes a test of the number's class of the two comparisons: a dozen instructions)
    if (cur->branches) return M::of(LLVMBuildICmp(cur->b, LLVMIntULT, ((bits(x) >> 52) - I(1)).v, I(0x7fe).v, ""));
    return (x >= F(0x1p-1022)) & (x < F(std::numeric_limits<double>::infinity()));
  }
  static M unordered(F a, F c) { return M::of(LLVMBuildFCmp(cur->b, LLVMRealUNO, a.v, c.v, "")); }
  // t >> 52, signed, as a number. One lane: not cvtsi2sd, which waits for its result register.
  static F exponent(I t) {
    LLVMBuilderRef b = cur->b;
    if (cur->branches || (cur->x.target.avx512 && cur->W > 1))
      return F::of(LLVMBuildSIToFP(b, LLVMBuildAShr(b, t.v, I(52).v, ""), cur->f, ""));
    return dbl(((t + I(0x4000000000000000ull)) >> 52) | I(0x4330000000000000ull)) - (0x1p52 + 1024.0);
  }

  // ---- tables ----
  static LLVMValueRef global(LLVMValueRef init, const void* id) {
    std::string name = std::format("vera_gm_tab_{}", tableName(id));
    if (LLVMValueRef g = LLVMGetNamedGlobal(cur->x.mod, name.c_str())) return g;
    LLVMValueRef g = cur->x.privateConstant(init, name.c_str());
    LLVMSetAlignment(g, 64);
    return g;
  }
  static const char* tableName(const void* id) {
    using namespace gm::tab;
    if (id == kExpT) return "exp";
    if (id == kExpTail) return "exp_tail";
    if (id == kLogC) return "log_c";
    if (id == kLogHi) return "log_hi";
    if (id == kLogLo) return "log_lo";
    if (id == kAtanC) return "atan_c";
    if (id == kAtanHi) return "atan_hi";
    if (id == kAtanLo) return "atan_lo";
    if (id == k2oPiBits) return "2opi";
    ice("gm_ir: a table without a name");
  }
  // table[index] per lane
  static LLVMValueRef load(LLVMValueRef table, LLVMTypeRef elem, I index) {
    LLVMBuilderRef b = cur->b;
    if (cur->W >= 4 && cur->x.target.avx2) {
      LLVMTypeRef ty = lanesOf(elem, cur->W);
      return maskedGather(cur->x, b, ty, LLVMBuildGEP2(b, elem, table, &index.v, 1, ""), 8,
                          splatConst(LLVMConstInt(cur->x.i1, 1, 0), cur->W), LLVMGetPoison(ty));
    }
    if (cur->W == 1) return LLVMBuildLoad2(b, elem, LLVMBuildGEP2(b, elem, table, &index.v, 1, ""), "");
    LLVMValueRef r = LLVMGetPoison(lanesOf(elem, cur->W));
    for (unsigned l = 0; l < cur->W; ++l) {
      LLVMValueRef at = LLVMBuildExtractElement(b, index.v, cur->x.ci32(l), "");
      r = LLVMBuildInsertElement(b, r, LLVMBuildLoad2(b, elem, LLVMBuildGEP2(b, elem, table, &at, 1, ""), ""),
                                 cur->x.ci32(l), "");
    }
    return r;
  }
  static LLVMValueRef resize(LLVMValueRef v, unsigned from, unsigned to) {  // the first lanes; more: poison
    if (from == to) return v;
    std::array<LLVMValueRef, 8> mask;
    for (unsigned l = 0; l < to; ++l) mask[l] = l < from ? cur->x.ci32(l) : LLVMGetPoison(cur->x.i32);
    return LLVMBuildShuffleVector(cur->b, v, LLVMGetPoison(LLVMTypeOf(v)), LLVMConstVector(mask.data(), to), "");
  }
  // The tables of exp, log and pow behind one address, in a register: five addresses would take five.
  static constexpr const double* kKept[] = {gm::tab::kExpT, gm::tab::kExpTail, gm::tab::kLogC, gm::tab::kLogHi,
                                            gm::tab::kLogLo};
  static LLVMValueRef keptTables() {
    Unit& x = cur->x;
    if (LLVMValueRef g = LLVMGetNamedGlobal(x.mod, "vera_gm_tab_kept")) return g;
    std::vector<LLVMValueRef> e;
    for (const double* t : kKept)
      for (unsigned k = 0; k < 16; ++k) e.push_back(LLVMConstReal(x.f64, t[k]));
    LLVMValueRef g = x.privateConstant(LLVMConstArray2(x.f64, e.data(), e.size()), "vera_gm_tab_kept");
    LLVMSetAlignment(g, 64);
    return g;
  }
  static F table16(const double (&t)[16], I index) {
    if (cur->tables)
      for (size_t k = 0; k < std::size(kKept); ++k) {
        if (kKept[k] != t) continue;
        LLVMValueRef in = (index & I(15)).v, off = cur->x.ci64(16 * k);
        LLVMValueRef row = LLVMBuildGEP2(cur->b, cur->x.f64, cur->tables, &in, 1, "");
        return F::of(LLVMBuildLoad2(cur->b, cur->x.f64, LLVMBuildGEP2(cur->b, cur->x.f64, row, &off, 1, ""), ""));
      }
    std::array<LLVMValueRef, 16> e;
    for (unsigned k = 0; k < 16; ++k) e[k] = LLVMConstReal(cur->x.f64, t[k]);
    // Two registers of constants. Not for two lanes: a 512-bit operation takes a port from the
    // 128-bit ones around it, and two loads are as fast.
    if (cur->W > 2 && cur->x.target.avx512) {
      std::array<LLVMValueRef, 3> args{LLVMConstVector(e.data(), 8), resize(index.v, cur->W, 8),
                                       LLVMConstVector(e.data() + 8, 8)};
      return F::of(resize(intrinsic("llvm.x86.avx512.vpermi2var.pd.512", {}, args), 8, cur->W));
    }
    return F::of(load(global(LLVMConstArray2(cur->x.f64, e.data(), 16), t), cur->x.f64, index & I(15)));
  }
  template <unsigned N>
  static I table(const uint64_t (&t)[N], I index) {
    std::array<LLVMValueRef, N> e;
    for (unsigned k = 0; k < N; ++k) e[k] = cur->x.ci64(t[k]);
    return I::of(load(global(LLVMConstArray2(cur->x.i64, e.data(), N), t), cur->x.i64, index));
  }

  static F scale16(F m, F kd, I ki) {
    Unit& x = cur->x;
    if (x.target.avx512) {  // vscalef: m 2^floor(k / 16), rounded once
      const unsigned W = cur->W;
      F k = kd * 0.0625;
      if (W == 1) {
        LLVMTypeRef v2 = LLVMVectorType(x.f64, 2);
        auto low = [&](F v) {
          return LLVMBuildInsertElement(cur->b, LLVMGetPoison(v2), v.v, x.ci32(0), "");
        };
        LLVMValueRef a = low(m);
        std::array<LLVMValueRef, 5> args{a, low(k), a, LLVMConstInt(x.i8, 0xff, 0), x.ci32(4)};
        return F::of(
            LLVMBuildExtractElement(cur->b, intrinsic("llvm.x86.avx512.mask.scalef.sd", {}, args), x.ci32(0), ""));
      }
      std::array<LLVMValueRef, 5> args{m.v, k.v, m.v, LLVMConstInt(x.i8, 0xff, 0), x.ci32(4)};
      const char* name = W == 8   ? "llvm.x86.avx512.mask.scalef.pd.512"
                         : W == 4 ? "llvm.x86.avx512.mask.scalef.pd.256"
                                  : "llvm.x86.avx512.mask.scalef.pd.128";
      return F::of(intrinsic(name, {}, std::span(args).first(W == 8 ? 5 : 4)));
    }
    I k = ((ki + I(2048u << 4)) >> 4) & I(0xfff), k1 = k >> 1, k2 = k - k1;
    return m * dbl((k1 - I(1)) << 52) * dbl((k2 - I(1)) << 52);
  }

  // ---- rare lanes ----
  static LLVMValueRef any(M m) {
    if (cur->W == 1) return m.v;
    std::array<LLVMTypeRef, 1> over{cur->m};
    std::array<LLVMValueRef, 1> args{m.v};
    return intrinsic("llvm.vector.reduce.or", over, args);
  }
  static LLVMBasicBlockRef block(const char* name) {
    LLVMValueRef fn = LLVMGetBasicBlockParent(LLVMGetInsertBlock(cur->b));
    return LLVMAppendBasicBlockInContext(cur->x.c, fn, name);
  }
  static K::Reduced reduceRare(M large, const K::Reduced& fast, F arg);
  // Every lane runs the special cases too: no branch, on a GPU's threads neither. A scalar function for a
  // CPU branches where the library does.
  static bool branches() { return cur->branches; }
  // Several lanes: the ordinary arguments in line, and where any lane is `rare`, a call of the whole
  // function (every special case) for those.
  static bool several() { return cur->W > 1; }
  template <class... A>
  static F rareLanes(M rare, F fast, const char* name, F (*full)(A...), A... args);
  template <class A, class B>
  static F choose(M m, A&& likely, B&& other) {
    LLVMBuilderRef b = cur->b;
    LLVMBasicBlockRef yes = block("likely"), no = block("other"), on = block("chosen");
    LLVMValueRef br = LLVMBuildCondBr(b, m.v, yes, no);
    cur->x.weigh(br, true);
    std::array<LLVMValueRef, 2> v;
    std::array<LLVMBasicBlockRef, 2> from;
    LLVMPositionBuilderAtEnd(b, yes);
    v[0] = likely().v, from[0] = LLVMGetInsertBlock(b);
    LLVMBuildBr(b, on);
    LLVMPositionBuilderAtEnd(b, no);
    v[1] = other().v, from[1] = LLVMGetInsertBlock(b);
    LLVMBuildBr(b, on);
    LLVMPositionBuilderAtEnd(b, on);
    LLVMValueRef r = LLVMBuildPhi(b, cur->f, "");
    LLVMAddIncoming(r, v.data(), from.data(), 2);
    return F::of(r);
  }
  template <class... A>
  static F outOfLine(const char* name, F (*)(A...), A... args);  // the library's function
  static K::Rem remLoop(const K::Rem& start) {
    LLVMBuilderRef b = cur->b;
    LLVMBasicBlockRef from = LLVMGetInsertBlock(b), loop = block("more"), done = block("done");
    LLVMBuildCondBr(b, any(K::remMore(start)), loop, done);
    LLVMPositionBuilderAtEnd(b, loop);
    std::array<LLVMValueRef, 3> first{start.a.v, start.b.v, start.back.v}, in, out;
    for (LLVMValueRef& p : in) p = LLVMBuildPhi(b, cur->f, "");
    K::Rem next = K::remStep({F::of(in[0]), F::of(in[1]), F::of(in[2])});
    std::array<LLVMValueRef, 3> after{next.a.v, next.b.v, next.back.v};
    LLVMValueRef again = any(K::remMore(next));
    LLVMBasicBlockRef latch = LLVMGetInsertBlock(b);
    LLVMBuildCondBr(b, again, loop, done);
    LLVMPositionBuilderAtEnd(b, done);
    for (size_t k = 0; k < 3; ++k) {
      LLVMAddIncoming(in[k], &first[k], &from, 1);
      LLVMAddIncoming(in[k], &after[k], &latch, 1);
      out[k] = LLVMBuildPhi(b, cur->f, "");
      LLVMAddIncoming(out[k], &first[k], &from, 1);
      LLVMAddIncoming(out[k], &after[k], &latch, 1);
    }
    return {F::of(out[0]), F::of(out[1]), F::of(out[2])};
  }
};

std::string laneName(std::string_view name, unsigned W) {
  return W == 1 ? std::format("vera_gm_{}", name) : std::format("vera_gm_{}_v{}", name, W);
}

// The function `name` of type `ty`, its body written by body() on first use.
template <class Body>
LLVMValueRef define(Unit& x, const std::string& name, LLVMTypeRef ty, unsigned W, Body&& body) {
  if (LLVMValueRef f = LLVMGetNamedFunction(x.mod, name.c_str())) return f;
  LLVMValueRef fn = LLVMAddFunction(x.mod, name.c_str(), ty);
  LLVMSetLinkage(fn, LLVMInternalLinkage);
  for (const char* a : {"nounwind", "willreturn", "nosync", "nofree"}) x.attr(fn, LLVMAttributeFunctionIndex, a);
  x.attr(fn, LLVMAttributeFunctionIndex, "memory", 0);  // reads constant tables only
  LLVMBuilderRef b = LLVMCreateBuilderInContext(x.c);
  LLVMPositionBuilderAtEnd(b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
  Build here{x, b, W, lanesOf(x.f64, W), lanesOf(x.i64, W), lanesOf(x.i1, W)};
  Build* outer = cur;
  cur = &here;
  LLVMBuildRet(b, body(fn));
  cur = outer;
  LLVMDisposeBuilder(b);
  return fn;
}

template <class... A>
IrF IrOps::rareLanes(M rare, F fast, const char* name, F (*full)(A...), A... args) {
  LLVMBuilderRef b = cur->b;
  Unit& x = cur->x;
  std::array<LLVMTypeRef, sizeof...(A)> types;
  types.fill(cur->f);
  LLVMTypeRef ty = LLVMFunctionType(cur->f, types.data(), sizeof...(A), 0);
  LLVMValueRef slow = define(x, laneName(name, cur->W), ty, cur->W, [&](LLVMValueRef fn) {
    x.attr(fn, LLVMAttributeFunctionIndex, "noinline");
    x.attr(fn, LLVMAttributeFunctionIndex, "cold");
    if constexpr (sizeof...(A) == 1)
      return full(F::of(LLVMGetParam(fn, 0))).v;
    else
      return full(F::of(LLVMGetParam(fn, 0)), F::of(LLVMGetParam(fn, 1))).v;
  });
  LLVMBasicBlockRef from = LLVMGetInsertBlock(b), some = block("rare"), on = block("common");
  LLVMBuildCondBr(b, any(rare), some, on);
  LLVMPositionBuilderAtEnd(b, some);
  std::array<LLVMValueRef, sizeof...(A)> v{args.v...};
  LLVMValueRef merged = LLVMBuildSelect(b, rare.v, LLVMBuildCall2(b, ty, slow, v.data(), sizeof...(A), ""), fast.v, "");
  LLVMBuildBr(b, on);
  LLVMPositionBuilderAtEnd(b, on);
  LLVMValueRef r = LLVMBuildPhi(b, cur->f, "");
  LLVMAddIncoming(r, &fast.v, &from, 1);
  LLVMAddIncoming(r, &merged, &some, 1);
  return F::of(r);
}

// A function that keeps the vector registers (llvm::CallingConv::PreserveAll). LLVM (18 and 23) restores them
// and then clears their upper halves with the vzeroupper it puts before every return: not in these.
constexpr unsigned kPreserveAll = 15;
void keepRegisters(Unit& x, LLVMValueRef fn) {
  x.attr(fn, LLVMAttributeFunctionIndex, "noinline");
  LLVMSetFunctionCallConv(fn, kPreserveAll);
  x.attr(fn, "target-features", x.target.features + (x.target.features.empty() ? "-vzeroupper" : ",-vzeroupper"));
}

template <class... A>
IrF IrOps::outOfLine(const char* name, F (*full)(A...), A... args) {
  Unit& x = cur->x;
  std::string_view base(name);
  base.remove_suffix(std::string_view("_full").size());
  std::array<LLVMTypeRef, sizeof...(A)> types;
  types.fill(cur->f);
  LLVMTypeRef ty = LLVMFunctionType(cur->f, types.data(), sizeof...(A), 0);
  if (x.core) {  // there is no library behind a text of --emit=core
    LLVMValueRef rare = define(x, std::format("vera_gm_{}", name), ty, 1, [&](LLVMValueRef fn) {
      for (const char* a : {"noinline", "cold"}) x.attr(fn, LLVMAttributeFunctionIndex, a);
      if constexpr (sizeof...(A) == 1)
        return full(F::of(LLVMGetParam(fn, 0))).v;
      else
        return full(F::of(LLVMGetParam(fn, 0)), F::of(LLVMGetParam(fn, 1))).v;
    });
    std::array<LLVMValueRef, sizeof...(A)> v{args.v...};
    return F::of(LLVMBuildCall2(cur->b, ty, rare, v.data(), sizeof...(A), ""));
  }
  // It keeps the registers that its caller promised to keep, and only it pays for that.
  LLVMValueRef rare = define(x, std::format("vera_gm_{}_rare", base), ty, 1, [&](LLVMValueRef fn) {
    x.attr(fn, LLVMAttributeFunctionIndex, "cold");
    keepRegisters(x, fn);
    LLVMValueRef library = mathFunction(x, base, 1);
    std::array<LLVMValueRef, 2> p{LLVMGetParam(fn, 0), sizeof...(A) == 2 ? LLVMGetParam(fn, 1) : nullptr};
    return LLVMBuildCall2(cur->b, ty, library, p.data(), sizeof...(A), "");
  });
  std::array<LLVMValueRef, sizeof...(A)> v{args.v...};
  LLVMValueRef call = LLVMBuildCall2(cur->b, ty, rare, v.data(), sizeof...(A), "");
  LLVMSetInstructionCallConv(call, kPreserveAll);
  return F::of(call);
}

// The reduction of large arguments is a function of its own, called when a lane needs it.
IrOps::K::Reduced IrOps::reduceRare(M large, const K::Reduced& fast, F arg) {
  LLVMBuilderRef b = cur->b;
  Unit& x = cur->x;
  std::array<LLVMTypeRef, 3> parts{cur->f, cur->f, cur->i};
  LLVMTypeRef out = LLVMStructTypeInContext(x.c, parts.data(), 3, 0), ty = LLVMFunctionType(out, &cur->f, 1, 0);
  LLVMValueRef slow = define(x, laneName("reduce", cur->W), ty, cur->W, [&](LLVMValueRef fn) {
    x.attr(fn, LLVMAttributeFunctionIndex, "noinline");
    x.attr(fn, LLVMAttributeFunctionIndex, "cold");
    K::Reduced r = K::reduceLarge(F::of(LLVMGetParam(fn, 0)));
    LLVMValueRef v = LLVMGetPoison(out);
    v = LLVMBuildInsertValue(cur->b, v, r.r.v, 0, "");
    v = LLVMBuildInsertValue(cur->b, v, r.rl.v, 1, "");
    return LLVMBuildInsertValue(cur->b, v, r.n.v, 2, "");
  });
  LLVMBasicBlockRef from = LLVMGetInsertBlock(b), rare = block("large"), on = block("reduced");
  LLVMBuildCondBr(b, any(large), rare, on);
  LLVMPositionBuilderAtEnd(b, rare);
  LLVMValueRef s = LLVMBuildCall2(b, ty, slow, &arg.v, 1, "");
  std::array<LLVMValueRef, 3> quick{fast.r.v, fast.rl.v, fast.n.v}, merged, r;
  for (unsigned k = 0; k < 3; ++k)
    merged[k] = LLVMBuildSelect(b, large.v, LLVMBuildExtractValue(b, s, k, ""), quick[k], "");
  LLVMBuildBr(b, on);
  LLVMPositionBuilderAtEnd(b, on);
  for (unsigned k = 0; k < 3; ++k) {
    r[k] = LLVMBuildPhi(b, k == 2 ? cur->i : cur->f, "");
    LLVMAddIncoming(r[k], &quick[k], &from, 1);
    LLVMAddIncoming(r[k], &merged[k], &rare, 1);
  }
  return {F::of(r[0]), F::of(r[1]), I::of(r[2])};
}

using IrK = gm::Kernels<IrOps>;
struct Entry {
  std::string_view name;
  unsigned args;
  IrF (*one)(IrF);
  IrF (*two)(IrF, IrF);
};
#define VAMS_GM_ENTRY1(fn) {#fn, 1, &IrK::fn, nullptr},
#define VAMS_GM_ENTRY2(fn) {#fn, 2, nullptr, &IrK::fn},
#define VAMS_GM_ENTRY(fn, args) VAMS_GM_ENTRY##args(fn)
const Entry kEntries[] = {VAMS_GM_FUNCTIONS(VAMS_GM_ENTRY){kLogPositive, 1, &IrK::logPositive, nullptr},
                          {kExpStraight, 1, &IrK::expStraight, nullptr},
                          {kLogStraight, 1, &IrK::logStraight, nullptr},
                          {kLogStraightPositive, 1, &IrK::logStraightPositive, nullptr}};

constexpr std::string_view kNative = "vams_gm_", kNativeFma = "vams_gm_fma_";

}  // namespace

std::string_view mathName(Builtin b) {
  switch (b) {
    case Builtin::Exp:
    case Builtin::Limexp: return "exp";
    case Builtin::Ln: return "log";
    case Builtin::Log: return "log10";
    case Builtin::Ln1p: return "log1p";
    case Builtin::Expm1: return "expm1";
    case Builtin::Pow: return "pow";
    case Builtin::Sin: return "sin";
    case Builtin::Cos: return "cos";
    case Builtin::Tan: return "tan";
    case Builtin::Asin: return "asin";
    case Builtin::Acos: return "acos";
    case Builtin::Atan: return "atan";
    case Builtin::Atan2: return "atan2";
    case Builtin::Sinh: return "sinh";
    case Builtin::Cosh: return "cosh";
    case Builtin::Tanh: return "tanh";
    case Builtin::Asinh: return "asinh";
    case Builtin::Acosh: return "acosh";
    case Builtin::Atanh: return "atanh";
    case Builtin::Hypot: return "hypot";
    default: return {};
  }
}

std::string_view mathCallee(std::string_view symbol) {
  for (std::string_view prefix : {kNativeFma, kNative})
    if (symbol.starts_with(prefix)) return symbol.substr(prefix.size());
  for (const Entry& e : kEntries)
    if (symbol == laneName(e.name, 1)) return e.name;
  return {};
}

LLVMValueRef mathFunction(Unit& x, std::string_view name, unsigned lanes) {
  for (const Entry& e : kEntries) {
    if (e.name != name) continue;
    std::array<LLVMTypeRef, 2> params{x.vec(lanes), x.vec(lanes)};
    if (lanes == 1 && !x.target.gpu && name != kLogPositive) {
      // x86-64 with the instruction: past the library's question which CPU this is
      const std::string native =
          std::format("{}{}", x.target.fma && x.target.triple.starts_with("x86_64") ? kNativeFma : kNative, name);
      if (LLVMValueRef f = LLVMGetNamedFunction(x.mod, native.c_str())) return f;
      LLVMValueRef f = LLVMAddFunction(x.mod, native.c_str(), LLVMFunctionType(x.f64, params.data(), e.args, 0));
      for (const char* a : {"nounwind", "willreturn"}) x.attr(f, LLVMAttributeFunctionIndex, a);
      x.attr(f, LLVMAttributeFunctionIndex, "memory", 0);
      return f;
    }
    if (!x.target.fma) ice("gm_ir: a vector function for a target without a fused multiply-add");
    return define(x, laneName(name, lanes), LLVMFunctionType(x.vec(lanes), params.data(), e.args, 0), lanes,
                  [&](LLVMValueRef fn) {
                    // Two lanes (packs of the scalar kernels): a call costs what the inlined copy does, and the
                    // copies cost compile time. Wide vectors: see limitMathInlining.
                    if (lanes == 2 && !name.contains("straight")) x.attr(fn, LLVMAttributeFunctionIndex, "noinline");
                    // One lane on a processor branches where the library does; a card's threads run the special cases too.
                    cur->branches = x.core && lanes == 1 && !x.target.isCard();
                    IrF a = IrF::of(LLVMGetParam(fn, 0));
                    return (e.args == 1 ? e.one(a) : e.two(a, IrF::of(LLVMGetParam(fn, 1)))).v;
                  });
  }
  ice("gm_ir: no such math function");
}

// exp, log and pow of one lane, called often by functions with many live values: the library's body in the
// module. A library call has to be taken as one that changes all vector registers, so everything alive across it would go
// through memory. With AVX-512 a calling convention keeps them. With 16 registers saving the four that the callee uses costs
// what it saves (PSP103 for x86-64-v3 ran 7 % more instructions): there the caller is told which it uses (-enable-ipra,
// initLlvm), and keeps its numbers in the others. Null: another function, or a target without the instruction.
LLVMValueRef keptMath(Unit& x, std::string_view name, LLVMValueRef a, LLVMValueRef c) {
  if (!x.target.fma || x.target.gpu || !x.target.triple.starts_with("x86_64") ||
      !(name == "exp" || name == "log" || name == "pow"))
    return nullptr;
  for (const Entry& e : kEntries) {
    if (e.name != name) continue;
    const bool keeps = x.target.avx512;
    std::array<LLVMTypeRef, 2> params{x.f64, x.f64};
    LLVMValueRef fn = define(x, std::format("vera_gm_kept_{}", name), LLVMFunctionType(x.f64, params.data(), e.args, 0),
                             1, [&](LLVMValueRef f) {
                               if (keeps)
                                 keepRegisters(x, f);
                               else
                                 x.attr(f, LLVMAttributeFunctionIndex, "noinline");
                               cur->branches = true;
                               cur->tables = x.opaque(cur->b, IrOps::keptTables());
                               IrF p = IrF::of(LLVMGetParam(f, 0));
                               return (e.args == 1 ? e.one(p) : e.two(p, IrF::of(LLVMGetParam(f, 1)))).v;
                             });
    std::array<LLVMValueRef, 2> args{a, c};
    LLVMValueRef call = LLVMBuildCall2(x.b, LLVMGlobalGetValueType(fn), fn, args.data(), e.args, "");
    if (keeps) LLVMSetInstructionCallConv(call, kPreserveAll);
    return call;
  }
  return nullptr;
}

// A function with many math calls keeps them as calls: inlined, they gained nothing there
// (docs/backend.md) and took a third of the compile time.
void limitMathInlining(Unit& x) {
  const size_t kInlinedCalls = x.target.gpu ? 16 : 64;  // a GPU target inlines far larger functions than a CPU's
  std::vector<LLVMValueRef> calls;
  for (LLVMValueRef f = LLVMGetFirstFunction(x.mod); f; f = LLVMGetNextFunction(f)) {
    calls.clear();
    for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(f); bb; bb = LLVMGetNextBasicBlock(bb))
      for (LLVMValueRef i = LLVMGetFirstInstruction(bb); i; i = LLVMGetNextInstruction(i)) {
        if (LLVMGetInstructionOpcode(i) != LLVMCall) continue;
        size_t len = 0;
        const char* name = LLVMGetValueName2(LLVMGetCalledValue(i), &len);
        if (name && std::string_view(name, len).starts_with("vera_gm_")) calls.push_back(i);
      }
    if (calls.size() <= kInlinedCalls) continue;
    LLVMAttributeRef noinline_ = LLVMCreateEnumAttribute(x.c, LLVMGetEnumAttributeKindForName("noinline", 8), 0);
    for (LLVMValueRef i : calls) LLVMAddCallSiteAttribute(i, LLVMAttributeFunctionIndex, noinline_);
  }
}

LLVMValueRef callMath(Unit& x, std::string_view name, LLVMValueRef a, LLVMValueRef c, unsigned lanes) {
  const unsigned n = c ? 2 : 1;
  if (name == "pow") {  // a literal exponent 2, as the library has it
    LLVMValueRef e = lanes > 1 && LLVMIsAConstant(c) ? LLVMGetAggregateElement(c, 0) : c;
    bool same = e && LLVMIsAConstantFP(e);
    for (unsigned l = 1; same && l < lanes; ++l) same = LLVMGetAggregateElement(c, l) == e;
    LLVMBool lost = 0;
    if (same && LLVMConstRealGetDouble(e, &lost) == 2.0) return LLVMBuildFMul(x.b, a, a, "");
  }
  if (lanes > 1 && (!x.target.fma || !x.opt.vectorMath)) {  // once per lane
    LLVMValueRef result = LLVMGetPoison(x.vec(lanes));
    for (unsigned l = 0; l < lanes; ++l) {
      LLVMValueRef y = c ? LLVMBuildExtractElement(x.b, c, x.ci32(l), "") : nullptr;
      result = LLVMBuildInsertElement(
          x.b, result, callMath(x, name, LLVMBuildExtractElement(x.b, a, x.ci32(l), ""), y, 1), x.ci32(l), "");
    }
    return result;
  }
  LLVMValueRef fn = mathFunction(x, name, lanes);
  std::array<LLVMValueRef, 2> args{a, c};
  return LLVMBuildCall2(x.b, LLVMGlobalGetValueType(fn), fn, args.data(), n, "");
}

}  // namespace vams::be

namespace vams {

std::string compileMathTest(const TargetInfo& target, std::span<const unsigned> lanes, std::string* ir,
                            std::string& error) {
  using namespace be;
  initLlvm();
  CodegenOptions options;
  options.emit = EmitKind::SharedLib;
  TargetInfo thread = target;  // one lane: what a GPU's thread runs
  thread.gpu = true;
  Unit x(options, thread);
  for (const Entry& e : kEntries)
    for (unsigned W : lanes) {
      std::array<LLVMTypeRef, 4> params{x.ptr, x.ptr, x.ptr, x.i64};
      LLVMValueRef fn = LLVMAddFunction(x.mod, std::format("gmt_{}_{}", e.name, W).c_str(),
                                        LLVMFunctionType(x.voidTy, params.data(), 4, 0));
      x.attr(fn, 3, "noalias");
      LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(x.c, fn, "entry"),
                        loop = LLVMAppendBasicBlockInContext(x.c, fn, "loop"),
                        done = LLVMAppendBasicBlockInContext(x.c, fn, "done");
      LLVMPositionBuilderAtEnd(x.b, entry);
      LLVMBuildBr(x.b, loop);
      LLVMPositionBuilderAtEnd(x.b, loop);
      LLVMValueRef i = LLVMBuildPhi(x.b, x.i64, "i");
      auto at = [&](unsigned p) {
        return LLVMBuildGEP2(x.b, x.f64, LLVMGetParam(fn, p), &i, 1, "");
      };
      auto load = [&](unsigned p) {
        LLVMValueRef v = LLVMBuildLoad2(x.b, x.vec(W), at(p), "");
        LLVMSetAlignment(v, 8);
        return v;
      };
      LLVMValueRef a = load(0), v = callMath(x, e.name, a, e.args == 2 ? load(1) : nullptr, W);
      LLVMSetAlignment(LLVMBuildStore(x.b, v, at(2)), 8);
      LLVMValueRef next = LLVMBuildAdd(x.b, i, x.ci64(W), ""), zero = x.ci64(0);
      LLVMAddIncoming(i, &zero, &entry, 1);
      LLVMAddIncoming(i, &next, &loop, 1);
      LLVMBuildCondBr(x.b, LLVMBuildICmp(x.b, LLVMIntULT, next, LLVMGetParam(fn, 3), ""), loop, done);
      LLVMPositionBuilderAtEnd(x.b, done);
      LLVMBuildRetVoid(x.b);
    }
  if (ir) {
    ObjectCode code = finish(x, IrDump::Optimized, false);
    *ir = std::move(code.ir);
    error = code.error;
    return {};
  }
  LLVMTargetRef t = nullptr;
  char* message = nullptr;
  if (LLVMGetTargetFromTriple(target.triple.c_str(), &t, &message)) {
    error = takeMessage(message);
    return {};
  }
  return compileModuleObject(x.mod, target, 2, error);
}

// ---- masked gather and scatter (llvm_unit.h) ---------------------------------------------------
namespace be {
namespace {
LLVMValueRef maskedCall(Unit& x, LLVMBuilderRef b, const char* name, std::array<LLVMTypeRef, 2> over,
                        std::vector<LLVMValueRef> args, unsigned ptrs, unsigned align) {
  LLVMValueRef fn = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID(name, std::strlen(name)), over.data(), 2);
  const bool argument = LLVMCountParams(fn) == args.size() + 1;
  if (argument) args.insert(args.begin() + ptrs + 1, x.ci32(align));
  LLVMValueRef call =
      LLVMBuildCall2(b, LLVMGlobalGetValueType(fn), fn, args.data(), static_cast<unsigned>(args.size()), "");
  if (!argument)
    LLVMAddCallSiteAttribute(call, ptrs + 1,
                             LLVMCreateEnumAttribute(x.c, LLVMGetEnumAttributeKindForName("align", 5), align));
  return call;
}
// The same element by element, for a text that another LLVM reads: how the alignment is given has changed between two versions, and
// neither takes the other's. `each(pointer, element)`: the pointer of an element that is masked off is a place of its own.
template <class Each>
void apart(Unit& x, LLVMBuilderRef b, LLVMTypeRef ty, LLVMValueRef ptrs, LLVMValueRef mask, Each&& each) {
  const LLVMBasicBlockRef entry = LLVMGetEntryBasicBlock(LLVMGetBasicBlockParent(LLVMGetInsertBlock(b)));
  const LLVMBuilderRef top = LLVMCreateBuilderInContext(x.c);
  LLVMPositionBuilderBefore(top, LLVMGetFirstInstruction(entry));
  const LLVMValueRef nowhere = LLVMBuildAlloca(top, LLVMGetElementType(ty), "");
  LLVMDisposeBuilder(top);
  for (unsigned l = 0; l < LLVMGetVectorSize(ty); ++l)
    each(LLVMBuildSelect(b, LLVMBuildExtractElement(b, mask, x.ci32(l), ""),
                         LLVMBuildExtractElement(b, ptrs, x.ci32(l), ""), nowhere, ""),
         x.ci32(l));
}
}  // namespace

LLVMValueRef maskedGather(Unit& x, LLVMBuilderRef b, LLVMTypeRef ty, LLVMValueRef ptrs, unsigned align,
                          LLVMValueRef mask, LLVMValueRef passThrough) {
  if (x.core) {
    LLVMValueRef all = LLVMGetPoison(ty);
    apart(x, b, ty, ptrs, mask, [&](LLVMValueRef p, LLVMValueRef l) {
      const LLVMValueRef v = LLVMBuildLoad2(b, LLVMGetElementType(ty), p, "");
      LLVMSetAlignment(v, align);
      all = LLVMBuildInsertElement(b, all, v, l, "");
    });
    return LLVMBuildSelect(b, mask, all, passThrough, "");
  }
  return maskedCall(x, b, "llvm.masked.gather", {ty, LLVMTypeOf(ptrs)}, {ptrs, mask, passThrough}, 0, align);
}
void maskedScatter(Unit& x, LLVMBuilderRef b, LLVMValueRef value, LLVMValueRef ptrs, unsigned align,
                   LLVMValueRef mask) {
  if (x.core)
    return apart(x, b, LLVMTypeOf(value), ptrs, mask, [&](LLVMValueRef p, LLVMValueRef l) {
      LLVMSetAlignment(LLVMBuildStore(b, LLVMBuildExtractElement(b, value, l, ""), p), align);
    });
  maskedCall(x, b, "llvm.masked.scatter", {LLVMTypeOf(value), LLVMTypeOf(ptrs)}, {value, ptrs, mask}, 1, align);
}
}  // namespace be

}  // namespace vams
