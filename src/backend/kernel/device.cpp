// Kernels without the run-time library (a GPU's, a batch's): what its functions do, with the same bits, in arrays per lane.
#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include "../../../runtime/vams_device.h"
#include "../../../runtime/vams_model.h"
#include "../../../runtime/vams_sim.h"
#include "emitter.h"

namespace vams::be {

// ---- a GPU's kernels: what the run-time library does elsewhere, without it -----------------------
// Each has the bits of the function it stands for (named at each), which test_gpu.cpp compares.
void KernelEmitter::enterDevice() {
  effects_ = LLVMBuildAlloca(b, x.i32, "effects");
  bound_ = slot();
  store(x.ci32(0), effects_);
  given_ = cfgGiven(m).value_or(std::vector<uint32_t>());
  if (x.core && dense_)  // elements side by side may be at different times
    abstime = load(laneAt(x.f64, groupField_.at(offsetof(vams_lane_env, mfactor)), x.ci64(kCoreTime)));
  for (const ir::Inst& in : body.insts)
    usesBound_ = usesBound_ || (static_cast<AOp>(in.op) == AOp::SysTask && !x.opt.skipSysTasks &&
                                static_cast<SysTask>(in.a) == SysTask::BoundStep);
}

LLVMValueRef KernelEmitter::finalStatus() {
  LLVMValueRef s = LLVMBuildLoad2(b, x.i32, status, "");
  if (device_) s = LLVMBuildOr(b, s, LLVMBuildLoad2(b, x.i32, effects_, ""), "");
  if (dense_) store(LLVMBuildUIToFP(b, s, x.f64, ""), laneAt(x.f64, groupField_.at(kStatusField), x.ci64(0)));
  return s;
}

// a 32-bit field of vams_lane_env
LLVMValueRef KernelEmitter::laneWord(size_t field) {
  if (dense_) return groupField_.at(field);
  LLVMValueRef v = LLVMBuildLoad2(b, x.i32, bytes(env, field), "");
  LLVMSetAlignment(v, 4);
  return v;
}

// Element k of this instance in an array of vams_lane_env (shift: from the instance's lane to another).
LLVMValueRef KernelEmitter::laneAt(LLVMTypeRef ty, LLVMValueRef base, LLVMValueRef k, LLVMValueRef shift) {
  LLVMValueRef index = LLVMBuildAdd(b, LLVMBuildMul(b, k, envStride_, ""), lane_, "");
  if (shift) index = LLVMBuildAdd(b, index, shift, "");
  return LLVMBuildGEP2(b, ty, base, &index, 1, "");
}

// Whether the analysis is one of those `names` are (constant texts: gpuGaps): analysisIs, asked
// now for every analysis there is.
LLVMValueRef KernelEmitter::analysisIn(const std::vector<uint32_t>& cells) {
  uint32_t mask = 0;
  for (size_t k = 0; k < cells.size(); ++k) {
    const std::string name = constantText(m, cells[k]).value_or("");
    if (x.core && name == kStaticField)  // a number of the instance, which stands behind its multiplier (CoreField)
      return LLVMBuildFCmp(b, LLVMRealUNE,
                           laneInput(offsetof(vams_lane_env, mfactor), one,
                                     [&](LLVMValueRef a) { return load(laneAt(x.f64, a, x.ci64(kCoreStatic))); }),
                           zero, "");
    if (x.core && name == kFiresField) return LLVMConstInt(x.i1, fires, 0);
    const vams_str text{name.data(), name.size()};
    vams_step at{};
    for (uint32_t a = 0; a < (x.core ? uint32_t(VAMS_ANALYSIS_NOISE_OP) : 32);
         ++a) {  // (a core device's entries: DC or noise)
      at.analysis = static_cast<uint8_t>(a);
      if (vams_sys_analysis(&at, &text, 1)) mask |= 1u << a;
    }
  }
  LLVMValueRef kind = LLVMBuildAnd(b, laneWord(offsetof(vams_lane_env, analysis)), x.ci32(31), "");
  return LLVMBuildICmp(b, LLVMIntNE, LLVMBuildAnd(b, LLVMBuildLShr(b, x.ci32(mask), kind, ""), x.ci32(1), ""),
                       x.ci32(0), "");
}

void KernelEmitter::deviceCall(uint32_t i, Builtin bi, const std::vector<uint32_t>& cells) {
  const ir::Inst& in = body.insts[i];
  auto arg = [&](size_t k) {
    return k < cells.size() ? value(i, cells[k]) : zero;
  };
  auto omitted = [&](size_t k) {
    return k >= cells.size() || body.insts[cells[k]].a == kNone32 || body.insts[cells[k]].type == Type::String;
  };
  switch (bi) {
    case Builtin::Analysis: val_[i] = number(analysisIn(cells)); return;
    case Builtin::InitialStep:
    case Builtin::FinalStep: {
      LLVMValueRef on = flagWord(bi == Builtin::InitialStep ? offsetof(vams_lane_env, initial_step)
                                                            : offsetof(vams_lane_env, final_step));
      val_[i] = number(cells.empty() ? on : LLVMBuildAnd(b, on, analysisIn(cells), ""));
      return;
    }
    case Builtin::AnalogInitial: val_[i] = number(flagWord(offsetof(vams_lane_env, analog_initial))); return;
    case Builtin::Mfactor:
      if (x.core && !cells.empty()) {  // another number of the instance: AmirModule::Core::fields, by its place
        const auto place = static_cast<uint64_t>(m.consts[body.insts[body.insts[cells[0]].a].a]);
        val_[i] = laneInput(offsetof(vams_lane_env, mfactor), zero,
                            [&](LLVMValueRef a) { return load(laneAt(x.f64, a, x.ci64(place))); });
        return;
      }
      val_[i] = laneInput(offsetof(vams_lane_env, mfactor), one, [&](LLVMValueRef a) {
        LLVMValueRef mf = load(laneAt(x.f64, a, x.ci64(0)));
        return select(LLVMBuildFCmp(b, LLVMRealOEQ, mf, zero, ""), one, mf);
      });
      return;
    case Builtin::ParamGiven:
    case Builtin::PortConnected: {
      const bool card = bi == Builtin::ParamGiven;
      if (dense_ && x.core) {  // the card's flags, behind its parameters; every port counts as connected
        val_[i] = one;
        if (!card) return;
        const uint32_t which = constantIndex(m, in);
        if (which == kNone32) return fail("a computed parameter number");
        val_[i] =
            number(LLVMBuildICmp(b, LLVMIntNE, LLVMBuildLoad2(b, x.i8, bytes(P, 8ull * m.params.size() + which), ""),
                                 LLVMConstInt(x.i8, 0, 0), ""));
        return;
      }
      LLVMValueRef k = LLVMBuildFPToUI(b, arg(0), x.i64, "");
      if (dense_) {  // a number per flag that is read (cfgGiven: the index is a constant)
        if (card) k = x.ci64(static_cast<uint64_t>(std::ranges::find(given_, constantIndex(m, in)) - given_.begin()));
        val_[i] = load(laneAt(
            x.f64,
            groupField_.at(card ? offsetof(vams_lane_env, param_given) : offsetof(vams_lane_env, port_connected)), k));
        return;
      }
      val_[i] = laneInput(card ? offsetof(vams_lane_env, param_given) : offsetof(vams_lane_env, port_connected),
                          card ? zero : one, [&](LLVMValueRef a) {
                            LLVMValueRef flag =
                                LLVMBuildLoad2(b, x.i8, laneAt(x.i8, a, k, card ? cardShift_ : nullptr), "");
                            return number(LLVMBuildICmp(b, LLVMIntNE, flag, LLVMConstInt(x.i8, 0, 0), ""));
                          });
      return;
    }
    case Builtin::Simparam: {  // vams_sys_simparam
      const std::string name = cells.empty() ? std::string() : constantText(m, cells[0]).value_or("");
      if (name == "iteration") {
        val_[i] = LLVMBuildSIToFP(b, laneWord(offsetof(vams_lane_env, iteration)), x.f64, "");
        return;
      }
      const std::vector<std::string> names = cfgSimparams(m);
      const uint64_t k = static_cast<uint64_t>(std::ranges::find(names, name) - names.begin());
      LLVMValueRef v = x.core ? loadAt(P, CoreCard(m.params.size()).simparams + k)
                              : laneInput(offsetof(vams_lane_env, simparam), c(std::nan("")),
                                          [&](LLVMValueRef a) { return loadAt(a, k); });
      LLVMValueRef absent = LLVMBuildFCmp(b, LLVMRealUNO, v, v, "");
      if (cells.size() > 1)
        val_[i] = select(absent, omitted(1) ? zero : arg(1), v);
      else {  // no such parameter and no default: the evaluation cannot be used
        if (effects_)
          effect(select(absent, x.ci32(VAMS_STATUS_FATAL), x.ci32(0)));  // (none: a set-up; `finish` has asked)
        val_[i] = select(absent, zero, v);
      }
      return;
    }
    default:
      fail("`" + std::string(kBuiltins[idx(bi)].spelling) + "` in a GPU kernel");
      val_[i] = zero;
      return;
  }
}

bool printsText(const ir::Inst& in) {
  if (static_cast<AOp>(in.op) != AOp::SysTask) return false;
  const SysTaskKind kind = info(static_cast<SysTask>(in.a)).kind;
  return kind == SysTaskKind::Display || kind == SysTaskKind::Severity || kind == SysTaskKind::Control;
}

// core.say(env, which, its numbers, how many): core_entries.h.
void KernelEmitter::say(const ir::Inst& in, const std::vector<uint32_t>& cells) {
  const auto at = std::ranges::lower_bound(*says, static_cast<uint32_t>(&in - body.insts.data()));
  if (at == says->end() || *at != static_cast<uint32_t>(&in - body.insts.data())) return;
  LLVMValueRef to = buffer(BufNums, x.f64, std::max<size_t>(cells.size(), 1), "numbers");
  uint32_t n = 0;
  for (size_t k = static_cast<SysTask>(in.a) == SysTask::Fatal ? 1 : 0; k < cells.size(); ++k) {
    const ir::Inst& a = body.insts[cells[k]];
    if (a.a == kNone32 || (a.c != kNone32 && (a.c & argclass::kNull)) || a.type == Type::String) continue;
    LLVMValueRef v = value(kNone32, cells[k]);
    if (a.type == Type::Long) v = LLVMBuildSIToFP(b, LLVMBuildBitCast(b, v, x.i64, ""), x.f64, "");
    storeAt(v, to, n++);
  }
  runtime("core.say", x.voidTy, {env, x.ci32(static_cast<uint32_t>(at - says->begin())), to, x.ci32(n)});
}

// The system tasks by their effect (vams_sys_severity, _control, _solver, _display); text is the CPU's (VAMS_STATUS_TEXT).
void KernelEmitter::deviceTask(SysTask t, const std::vector<uint32_t>& cells) {
  const SysTaskKind kind = info(t).kind;
  const bool given = !cells.empty() && body.insts[cells[0]].a != kNone32 &&
                     !(body.insts[cells[0]].c != kNone32 && (body.insts[cells[0]].c & argclass::kNull)) &&
                     body.insts[cells[0]].type != Type::String;
  auto first = [&](double fallback) {
    if (!given) return c(fallback);
    LLVMValueRef v = value(kNone32, cells[0]);
    return body.insts[cells[0]].type == Type::Long ? LLVMBuildSIToFP(b, LLVMBuildBitCast(b, v, x.i64, ""), x.f64, "")
                                                   : v;
  };
  uint32_t bits = 0;
  switch (kind) {
    case SysTaskKind::Display: bits = VAMS_STATUS_TEXT; break;
    case SysTaskKind::Severity:
      bits = VAMS_STATUS_TEXT | (t == SysTask::Error ? VAMS_STATUS_ERROR : 0);
      if (t == SysTask::Fatal) {  // the last call's finish number
        store(LLVMBuildAnd(b, LLVMBuildLoad2(b, x.i32, effects_, ""), x.ci32(~VAMS_STATUS_FATAL2), ""), effects_);
        effect(select(LLVMBuildFCmp(b, LLVMRealOEQ, first(1.0), c(2.0), ""),
                      x.ci32(VAMS_STATUS_FATAL | VAMS_STATUS_FATAL2), x.ci32(VAMS_STATUS_FATAL)));
      }
      break;
    case SysTaskKind::Control:
      bits = t == SysTask::Stop ? VAMS_STATUS_STOP : VAMS_STATUS_FINISH;
      effect(select(LLVMBuildFCmp(b, LLVMRealOGE, first(1.0), one, ""), x.ci32(VAMS_STATUS_TEXT), x.ci32(0)));
      break;
    case SysTaskKind::Solver:
      if (t == SysTask::BoundStep) {
        LLVMValueRef v = first(INFINITY), was = load(bound_);
        store(select(LLVMBuildAnd(b, greater(v, zero), less(v, was), ""), v, was), bound_);
        return;
      }
      bits = VAMS_STATUS_DISCONTINUITY;  // a degree that rounds below 0 is a veto: std::round(v) < 0, so v <= -0.5
      effect(select(LLVMBuildFCmp(b, LLVMRealOLE, first(0.0), c(-0.5), ""), x.ci32(VAMS_STATUS_VETO), x.ci32(0)));
      break;
    default: return fail("`" + std::string(info(t).spelling) + "` in a GPU kernel");
  }
  effect(x.ci32(bits));
}

// vams_dev_limit with the built-in limiting functions (runtime/vams_limit.c), without branches.
LLVMValueRef KernelEmitter::deviceLimit(uint32_t site, uint32_t kind, LLVMValueRef access, LLVMValueRef args,
                                        uint32_t n) {
  if (x.core && dense_) {
    LLVMValueRef next = groupField_.at(offsetof(vams_lane_env, lim_next));
    store(one, laneAt(x.f64, next, x.ci64(5 * site)));
    for (uint32_t k = 0; k < std::min(n, 4u); ++k)
      store(loadAt(args, k), laneAt(x.f64, next, x.ci64(5 * site + 1 + k)));
    return access;
  }
  if (x.core) {  // the entries `limit` and `seed` read there: 1, then the first four arguments
    LLVMValueRef next = loadField(env, offsetof(vams_lane_env, lim_next), x.ptr);
    LLVMBasicBlockRef write = block("limit_args"), on = block("limit");
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, next, LLVMConstNull(x.ptr), ""), on, write);
    LLVMPositionBuilderAtEnd(b, write);
    storeAt(one, next, 5 * site);
    for (uint32_t k = 0; k < std::min(n, 4u); ++k) storeAt(loadAt(args, k), next, 5 * site + 1 + k);
    LLVMBuildBr(b, on);
    LLVMPositionBuilderAtEnd(b, on);
    return access;
  }
  LLVMValueRef v = access;
  if (kind < VAMS_LIM_KINDS && n >= kLimitTakes[kind]) {
    LLVMValueRef flags = laneWord(offsetof(vams_lane_env, lim_flags));
    auto has = [&](uint32_t bit) {
      return LLVMBuildICmp(b, LLVMIntNE, LLVMBuildAnd(b, flags, x.ci32(bit), ""), x.ci32(0), "");
    };
    LLVMValueRef init = has(VAMS_LIM_INIT), any = has(VAMS_LIM_INIT | VAMS_LIM_ENABLE);
    LLVMValueRef old = laneInput(offsetof(vams_lane_env, lim_prev), zero,
                                 [&](LLVMValueRef a) { return load(laneAt(x.f64, a, x.ci64(site))); });
    const uint32_t takes = kLimitTakes[kind];  // then a sign and a value to begin at: vams_dev_limit
    LLVMValueRef sign = nullptr, vnew = access;
    if (n > takes) {
      sign = select(less(loadAt(args, takes), zero), c(-1.0), one);
      if (kind == VAMS_LIM_LIMVDS)
        sign = select(init, sign, select(less(old, zero), c(-1.0), select(greater(old, zero), one, sign)));
      vnew = fmul(sign, access), old = fmul(sign, old);
    }
    auto [limited, seed, moved] = limitFunction(kind, vnew, old, args);
    LLVMValueRef begins = init;
    if (n > takes + 1) {
      seed = loadAt(args, takes + 1);
      begins = LLVMBuildAnd(b, init, LLVMBuildFCmp(b, LLVMRealORD, seed, seed, ""), "");
      moved = LLVMBuildAnd(b, moved, LLVMBuildNot(b, init, ""), "");
    }
    LLVMValueRef r = select(init, seed, limited);
    moved = LLVMBuildOr(b, begins, moved, "");
    LLVMValueRef nan = LLVMBuildFCmp(b, LLVMRealUNO, r, r, "");
    r = select(nan, access, sign ? fmul(sign, r) : r);
    moved = LLVMBuildOr(b, moved, LLVMBuildFCmp(b, LLVMRealUNE, r, access, ""), "");
    v = select(any, r, access);
    effect(select(LLVMBuildAnd(b, any, moved, ""), x.ci32(VAMS_STATUS_LIMITED), x.ci32(0)));
  }
  if (dense_) {
    store(v, laneAt(x.f64, groupField_.at(offsetof(vams_lane_env, lim_next)), x.ci64(site)));
    return v;
  }
  LLVMValueRef next = loadField(env, offsetof(vams_lane_env, lim_next), x.ptr);
  LLVMBasicBlockRef write = block("lim_next"), on = block("limited");
  LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, next, LLVMConstNull(x.ptr), ""), on, write);
  LLVMPositionBuilderAtEnd(b, write);
  store(v, laneAt(x.f64, next, x.ci64(site)));
  LLVMBuildBr(b, on);
  LLVMPositionBuilderAtEnd(b, on);
  return v;
}

KernelEmitter::Limited KernelEmitter::limitFunction(uint32_t kind, LLVMValueRef vnew, LLVMValueRef vold,
                                                    LLVMValueRef args) {
  LLVMValueRef no = LLVMConstInt(x.i1, 0, 0);
  auto ge = [&](LLVMValueRef a, LLVMValueRef y) {
    return LLVMBuildFCmp(b, LLVMRealOGE, a, y, "");
  };
  auto le = [&](LLVMValueRef a, LLVMValueRef y) {
    return LLVMBuildFCmp(b, LLVMRealOLE, a, y, "");
  };
  auto ne = [&](LLVMValueRef a, LLVMValueRef y) {
    return LLVMBuildFCmp(b, LLVMRealUNE, a, y, "");
  };
  auto both = [&](LLVMValueRef a, LLVMValueRef y) {
    return LLVMBuildAnd(b, a, y, "");
  };
  switch (kind) {
    case VAMS_LIM_PNJLIM: {  // vams_dev_pnjlim
      LLVMValueRef vt = loadAt(args, 0), vcrit = loadAt(args, 1);
      LLVMValueRef far = both(greater(vnew, vcrit), greater(intrinsic("llvm.fabs", fsub(vnew, vold)), fadd(vt, vt))),
                   forward = greater(vold, zero);
      LLVMValueRef arg = select(forward, fadd(one, fdiv(fsub(vnew, vold), vt)), fdiv(vnew, vt));
      LLVMValueRef step = fmul(vt, libm("log", arg));
      return {select(far, select(forward, select(greater(arg, zero), fadd(vold, step), vcrit), step), vnew), vcrit,
              far};
    }
    case VAMS_LIM_FETLIM: {  // vams_dev_fetlim
      LLVMValueRef vto = loadAt(args, 0);
      LLVMValueRef hi = fadd(intrinsic("llvm.fabs", fmul(c(2.0), fsub(vold, vto))), c(2.0)),
                   lo = fadd(fdiv(hi, c(2.0)), c(2.0)), vtox = fadd(vto, c(3.5));
      LLVMValueRef delta = fsub(vnew, vold), falling = le(delta, zero), down = fneg(delta);
      LLVMValueRef deepFalling = select(ge(vnew, vtox), select(greater(down, lo), fsub(vold, lo), vnew),
                                        select(less(vnew, fadd(vto, c(2.0))), fadd(vto, c(2.0)), vnew));
      LLVMValueRef deep = select(falling, deepFalling, select(ge(delta, hi), fadd(vold, hi), vnew));
      LLVMValueRef middle = select(falling, select(less(vnew, fsub(vto, c(0.5))), fsub(vto, c(0.5)), vnew),
                                   select(greater(vnew, fadd(vto, c(4.0))), fadd(vto, c(4.0)), vnew));
      LLVMValueRef edge = fadd(vto, c(0.5));
      LLVMValueRef off = select(falling, select(greater(down, hi), fsub(vold, hi), vnew),
                                select(le(vnew, edge), select(greater(delta, lo), fadd(vold, lo), vnew), edge));
      LLVMValueRef v = select(ge(vold, vto), select(ge(vold, vtox), deep, middle), off);
      return {v, vto, ne(v, vnew)};
    }
    case VAMS_LIM_LIMVDS: {  // vams_dev_limvds
      LLVMValueRef top = fadd(fmul(c(3.0), vold), c(2.0)), rising = greater(vnew, vold);
      LLVMValueRef high = select(rising, select(greater(vnew, top), top, vnew),
                                 select(both(less(vnew, c(3.5)), less(vnew, c(2.0))), c(2.0), vnew));
      LLVMValueRef low =
          select(rising, select(greater(vnew, c(4.0)), c(4.0), vnew), select(less(vnew, c(-0.5)), c(-0.5), vnew));
      LLVMValueRef v = select(ge(vold, c(3.5)), high, low);
      return {v, zero, ne(v, vnew)};
    }
    case VAMS_LIM_LIMITLOG: {  // vams_dev_limitlog
      LLVMValueRef tol = loadAt(args, 0), upper = fadd(vold, tol), lower = fsub(vold, tol);
      LLVMValueRef up = greater(vnew, upper), down = less(vnew, lower),
                   nan = LLVMBuildFCmp(b, LLVMRealUNO, vnew, vold, "");
      LLVMValueRef k = libm("log10", fdiv(select(up, fsub(vnew, vold), fsub(vold, vnew)), tol));
      LLVMValueRef v = select(nan, zero, select(up, fadd(upper, k), select(down, fsub(lower, k), vnew)));
      return {v, zero, LLVMBuildOr(b, nan, LLVMBuildOr(b, up, down, ""), "")};
    }
    default: return {vnew, vnew, no};
  }
}

}  // namespace vams::be
