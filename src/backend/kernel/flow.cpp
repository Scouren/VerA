// The shape of a kernel: its parameters, blocks, loops, phis, and which values it computes at all.
// Start at emit().
#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <string>
#include <utility>
#include <vector>

#include "../../../runtime/vams_device.h"
#include "../../../runtime/vams_model.h"
#include "../../../runtime/vams_sim.h"
#include "../../ir/domain.h"
#include "vams/ir/runtime_calls.h"
#include "emitter.h"

namespace vams::be {

KernelEmitter::KernelEmitter(Unit& unit, const AmirModule& module, const CfgDeps& deps, const NodeTable* table,
                             Variant variant, const std::string& name, bool lanes, const NoisePlan* noise,
                             Device device)
    : x(unit),
      b(unit.b),
      m(module),
      body(module.body),
      D(deps),
      T_(table),
      v_(variant),
      U(deps.unknowns),
      M(variant == Variant::Setup ? 0 : module.memoryCells()),
      lanes_(lanes),
      device_(device != Device::None),
      dense_(device == Device::Batch),
      noise_(noise) {
  std::vector<LLVMTypeRef> params;
  if (setup())
    params = {x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};
  else if (v_ == Variant::Cache)
    params = {x.ptr, x.f64, x.ptr, x.ptr};
  else if (v_ == Variant::Warm)
    params = {x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr};
  else if (point() && noise_)
    params = {x.ptr, x.ptr, x.f64, x.f64, x.f64, x.i32, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};
  else if (point())
    params = {x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.f64, x.i32, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};
  else if (reactive())
    params = {x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};
  else
    params = {x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};
  const unsigned fields = static_cast<unsigned>(params.size());
  if (dense_) appendGroupFields(x, params);
  if (lanes_) params.insert(params.end(), {x.i64, x.i64});
  if (device_ && !dense_) params.push_back(x.i64);
  if (noise_) params.insert(params.end(), {x.i32, x.ptr, x.ptr});  // probe, sums, args
  fn = LLVMAddFunction(x.mod, name.c_str(),
                       LLVMFunctionType(x.i32, params.data(), static_cast<unsigned>(params.size()), 0));
  if (lanes_) {
    LLVMSetLinkage(fn, LLVMInternalLinkage);
    x.attr(fn, LLVMAttributeFunctionIndex, "alwaysinline");
    const unsigned last = static_cast<unsigned>(params.size()) - (device_ && !dense_ ? 2 : 1);
    lane_ = LLVMGetParam(fn, last - 1);
    envStride_ = stride_ = LLVMGetParam(fn, last);
    if (dense_) {
      envStride_ = LLVMGetParam(fn, fields);
      for (unsigned k = 0; k < std::size(kGroupFields); ++k)
        groupField_[kGroupFields[k].offset] = LLVMGetParam(fn, fields + 2 + k);
    } else if (device_) {
      cardShift_ = LLVMGetParam(fn, last + 1);
    }
  } else {
    x.exported(fn);
  }
  x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
  for (unsigned i = 0; i < params.size(); ++i)
    if (params[i] == x.ptr && !lanes_ && v_ != Variant::Warm) x.attr(fn, i + 1, "noalias");
  // An evaluation only reads X, P and the cache. LLVM does not find that out where one of them is handed on (to `warm`).
  if (!setup() && v_ != Variant::Cache && v_ != Variant::Warm && !lanes_)
    for (unsigned i = 0; i < 3 && params[i] == x.ptr; ++i) x.attr(fn, i + 1, "readonly");
  nameParameters();
  zero = LLVMConstReal(x.f64, 0.0);
  std::array<LLVMTypeRef, 2> str{x.ptr, x.i64};
  strTy = LLVMStructTypeInContext(x.c, str.data(), 2, 0);
  findNeeds();
  one = LLVMConstReal(x.f64, 1.0);
}

// The parameters by their names, in the order of the constructor's lists (runtime/vams_model.h).
void KernelEmitter::nameParameters() {
  unsigned p = 0;
  if (setup()) {  // (in, in_text, given, P, text, refused)
    paramIn_ = LLVMGetParam(fn, p++);
    paramInText_ = LLVMGetParam(fn, p++);
    given = LLVMGetParam(fn, p++);
    P = LLVMGetParam(fn, p++);
    paramText_ = LLVMGetParam(fn, p++);
    refused_ = LLVMGetParam(fn, p++);
  } else if (v_ == Variant::Warm) {  // (the card's block, the instance's, temperature, V(pivot), P, the cells to write)
    cardCache_ = LLVMGetParam(fn, p++);
    cache = LLVMGetParam(fn, p++);
    temperature = LLVMGetParam(fn, p++);
    warmAt_ = LLVMGetParam(fn, p++);
    P = LLVMGetParam(fn, p++);
    warmTo_ = LLVMGetParam(fn, p++);
  } else if (v_ == Variant::Cache) {
    P = LLVMGetParam(fn, p++);
    temperature = LLVMGetParam(fn, p++);
    cache = LLVMGetParam(fn, p++);
    env = LLVMGetParam(fn, p++);
  } else if (point()) {
    X = LLVMGetParam(fn, p++);
    P = LLVMGetParam(fn, p++);
    if (!noise_) ++p;  // the cache: of a circuit made of loops (reroll_point.cpp)
    temperature = LLVMGetParam(fn, p++);
    abstime = LLVMGetParam(fn, p++);
    dt = LLVMGetParam(fn, p++);
    mode_ = LLVMGetParam(fn, p++);  // flags (VAMS_POINT_*); the small-signal mode
    prev = LLVMGetParam(fn, p++);
    next = LLVMGetParam(fn, p++);
    RES = LLVMGetParam(fn, p++);
    JR = LLVMGetParam(fn, p++);
    env = LLVMGetParam(fn, p++);
    if (noise_) {
      noiseProbe_ = LLVMGetParam(fn, p++);
      noiseSums_ = LLVMGetParam(fn, p++);
      noiseArgs_ = LLVMGetParam(fn, p++);
    }
  } else {
    X = LLVMGetParam(fn, p++);
    P = LLVMGetParam(fn, p++);
    cache = LLVMGetParam(fn, p++);
    temperature = LLVMGetParam(fn, p++);
    abstime = LLVMGetParam(fn, p++);
    RES = LLVMGetParam(fn, p++);
    if (reactive()) CHG = LLVMGetParam(fn, p++);
    JR = LLVMGetParam(fn, p++);
    if (reactive()) JQ = LLVMGetParam(fn, p++);
    prev = LLVMGetParam(fn, p++);
    next = LLVMGetParam(fn, p++);
    env = LLVMGetParam(fn, p++);
  }
}

// Domain errors (vams_sys_domain_error, when vams_env.domain_errors asks for them): in the
// point form, and in the node form of a module that has the run-time library anyway (a
// device-contract host sets VAMS_HOST_DOMAIN_ERRORS; an OSDI library has no such host, so
// its kernels are without the tests and the branches they are), or that is compiled with
// --domain-errors (AmirModule::domainErrors).
bool KernelEmitter::checksOperands() const {
  return !device_ && v_ != Variant::Cache && v_ != Variant::Warm &&
         (point() || (!setup() && x.opt.emit != EmitKind::Osdi && cfgNeedsEnv(whole ? *whole : m, x.opt.skipSysTasks)));
}

// What of the run-time library the body needs.
void KernelEmitter::findNeeds() {
  const bool domainForm = checksOperands();
  for (const ir::Inst& in : body.insts) {
    AOp op = static_cast<AOp>(in.op);
    // ($limit has its state from the caller: vams_env.lim_prev, lim_next)
    if (op == AOp::CallOp && runtimeOp(static_cast<Builtin>(in.a)).fn &&
        (point() || static_cast<Builtin>(in.a) != Builtin::Limit) && !std::ranges::contains(opSites_, in.c))
      opSites_.push_back(in.c);
    tells_ = tells_ || (in.flags & ir::kToldLater) != 0;
    usesCtx_ = usesCtx_ || (op == AOp::SysTask && !x.opt.skipSysTasks && !(in.flags & ir::kToldLater)) ||
               (op == AOp::CallOp && info(static_cast<Builtin>(in.a)).cls == BuiltinClass::Impure) ||
               (op == AOp::CallN && (static_cast<Builtin>(in.a) == Builtin::Simparam ||
                                     static_cast<Builtin>(in.a) == Builtin::SimparamStr));
    if (domainForm && !noise_ && domainChecked(in)) domainChecks_ = usesCtx_ = true;
  }
  needsEnv_ = !setup() && !device_ &&
              (cfgNeedsEnv(m, x.opt.skipSysTasks) || domainChecks_);  // set-up code: $param_given reads its argument
  if (device_) usesCtx_ = false;
  H_ = M + (setup() ? 0 : stringCellsOf(m));
}

void KernelEmitter::emit() {
  const uint32_t n = static_cast<uint32_t>(body.insts.size());
  val_.assign(n, nullptr);
  tan_.assign(n, {});
  LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(x.c, fn, "entry");
  entry_ = entry;
  LLVMPositionBuilderAtEnd(b, entry);
  readIntegers();
  computeLiveness();
  computeSpills();
  chooseTangentLanes();
  allocate();
  allocateRows();
  localOutputs();
  if (needsEnv_) openEnvironment();
  if (plan && plan->card) x.fixedArray(cardCache_ = loadField(cache, 0, x.ptr));
  if (plan) chooseWarm();
  if (device_) enterDevice();
  beginEvaluation();
  LLVMBasicBlockRef pass = block("pass");
  LLVMBuildBr(b, pass);
  LLVMPositionBuilderAtEnd(b, pass);
  beginPass();
  std::vector<LLVMBasicBlockRef> first(body.blocks.size());
  for (size_t k = 0; k < body.blocks.size(); ++k) first[k] = block("b");
  finish_ = block("finish");
  last_.assign(body.blocks.size(), nullptr);
  LLVMBuildBr(b, first[0]);
  findTurned();

  for (uint32_t k = 0; k < body.blocks.size(); ++k) emitBlock(k, first);
  joinPhis();
  LLVMPositionBuilderAtEnd(b, finish_);
  finish(pass);
}

// The fields of vams_env, read once; a null env: libvamsdev's scratch one.
void KernelEmitter::openEnvironment() {
  LLVMValueRef given0 = env;
  LLVMValueRef scratch = nullptr;
  {
    LLVMBasicBlockRef from = LLVMGetInsertBlock(b), make = block("scratch_env"), have = block("env");
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, given0, LLVMConstNull(x.ptr), ""), make, have);
    LLVMPositionBuilderAtEnd(b, make);
    scratch = runtime("vams_dev_scratch_env", x.ptr, {x.ci32(static_cast<uint32_t>(m.numStates))});
    LLVMBasicBlockRef madeEnd = LLVMGetInsertBlock(b);
    LLVMBuildBr(b, have);
    LLVMPositionBuilderAtEnd(b, have);
    env = LLVMBuildPhi(b, x.ptr, "env");
    LLVMAddIncoming(env, &given0, &from, 1);
    LLVMAddIncoming(env, &scratch, &madeEnd, 1);
  }
  step = loadField(env, offsetof(vams_env, step), x.ptr);
  ctx = loadField(env, offsetof(vams_env, ctx), x.ptr);
  opAcc = loadField(env, offsetof(vams_env, op_acc), x.ptr);
  opNext = loadField(env, offsetof(vams_env, op_next), x.ptr);
  given = loadField(env, offsetof(vams_env, param_given), x.ptr);
  ports = loadField(env, offsetof(vams_env, port_connected), x.ptr);
}

// What every evaluation starts from, once.
void KernelEmitter::beginEvaluation() {
  store(LLVMConstInt(x.i32, 0, 0), status);
  for (uint32_t k = 0; k < D.probes.size(); ++k) {
    store(zero, probe_[k].value);
    store(zero, probe_[k].ok);
    for (LLVMValueRef t : probe_[k].tangent) store(zero, t);
  }
  store(x.ci32(0), passes);
  LLVMBuildStore(b, x.ci64(0), steps_);
  if (point() && !ss() && !noise_ &&
      m.numStates != 0) {  // the history of each ddt: kept unless this evaluation passes the site
    copy(next, H_, prev, H_, m.numStates);
    storeAt(one, next, H_ + m.numStates);  // "a point was accepted": true once this one is
  }
}

// Every pass starts from nothing contributed and the memory variables as the last accepted point left them, their
// derivatives zero.
void KernelEmitter::beginPass() {
  clearOutputs();
  if (carriedCells() != 0) copy(memory, 0, prev, 0, carriedCells());
  if (carriedCells() != M) clear(memory, carriedCells(), M - carriedCells());
  if (lenCells_ != 0) copy(memLen_, 0, prev, lenBase_, lenCells_);
  for (const MemVar& mv : mem_)
    if (mv.tangents)
      LLVMBuildMemSet(b, mv.tangents, LLVMConstInt(x.i8, 0, 0), x.ci64(8ull * std::max(W_, 1u) * mv.count * mv.deps),
                      8);
  for (Sum& s : branch_) {
    store(zero, s.mode);
    if (s.live) store(zero, s.live);
    store(zero, s.value);
    s.cells([&](LLVMValueRef t, bool vector) {
      if (t) LLVMBuildStore(b, vector ? zeros() : zero, t);
    });
  }
  for (Sum& s : sum_) {
    store(zero, s.value);
    s.cells([&](LLVMValueRef t, bool vector) {
      if (t) LLVMBuildStore(b, vector ? zeros() : zero, t);
    });
  }
  if (needsEnv_) {
    // Every operator site starts from the accepted point; requests are per evaluation.
    for (uint32_t site : opSites_) {
      runtime("vams_op_state_copy", x.voidTy, {opState(opNext, site), opState(opAcc, site)});
      LLVMSetAlignment(
          LLVMBuildStore(b, LLVMConstInt(x.i8, 0, 0), bytes(opState(opNext, site), offsetof(vams_op_state, flags))), 1);
    }
    if (!observes() &&
        (x.opt.emit != EmitKind::Osdi || !opSites_.empty())) {  // (an OSDI instance has them from its set-up)
      store(c(std::nan("")), bytes(env, offsetof(vams_env, retry_at)));
      store(c(INFINITY), bytes(env, offsetof(vams_env, breakpoint)));
    }
    // The context is begun by the first thing that uses it (useCtx): most evaluations have none.
    // What an earlier one left in it is cleared here.
    if ((usesCtx_ || tells_) && !observes())
      whenCtxUsed([&] {
        runtime("vams_ctx_begin", x.voidTy, {ctx, step});
        LLVMSetAlignment(LLVMBuildStore(b, x.ci32(0), bytes(env, offsetof(vams_env, ctx_used))), 4);
      });
    if (tells_) LLVMSetAlignment(LLVMBuildStore(b, x.ci32(0), bytes(env, offsetof(vams_env, untold))), 4);
  }
  if (device_) {  // what the context forgets at vams_ctx_begin; that a $limit moved stays (vams_env.limited)
    store(LLVMBuildAnd(b, LLVMBuildLoad2(b, x.i32, effects_, ""), x.ci32(VAMS_STATUS_LIMITED), ""), effects_);
    store(c(INFINITY), bound_);
  }
  if (says)
    runtime("core.say", x.voidTy, {env, x.ci32(~0u), LLVMConstNull(x.ptr), x.ci32(0)});  // the pass before said nothing
  for (uint32_t i = 0; i < valSlot_.size(); ++i) {  // the interpreter's cells start at zero every pass
    if (!valSlot_[i]) continue;
    LLVMSetAlignment(LLVMBuildStore(b, valueType(i) == strTy ? stringConstant("") : zero, valSlot_[i]), 8);
    for (LLVMValueRef t : tanSlot_[i])
      if (t) LLVMBuildStore(b, W_ ? zeros() : zero, t);
  }
}

// Block k of the body, at first[k].
void KernelEmitter::emitBlock(uint32_t k, const std::vector<LLVMBasicBlockRef>& first) {
  const ir::Block& blk = body.blocks[k];
  LLVMPositionBuilderAtEnd(b, first[k]);
  bool terminated = false;
  uint32_t phiEnd = blk.first;
  while (phiEnd < blk.first + blk.count && body.insts[phiEnd].op == ir::kOpPhi) ++phiEnd;
  auto afterPhis = [&] {
    for (uint32_t p = blk.first; p < phiEnd; ++p) {
      if (const auto whole = wholePhi_.find(p); whole != wholePhi_.end()) val_[p] = ofInt32(whole->second);
      for (size_t u = 0; u < tan_[p].size(); ++u)
        if (isTurned(p, u)) tan_[p][u] = opposite(tan_[p][turned_[p][u]]);
      readCached(p), spillStore(p);
    }
  };
  for (uint32_t i = blk.first; i < blk.first + blk.count && !terminated; ++i) {
    const ir::Inst& in = body.insts[i];
    if (i == phiEnd) afterPhis();
    if (i >= phiEnd && readCached(i)) {
      if (domainChecks_ && domainChecked(in)) checkDomain(i, in);
      spillStore(i);
      continue;
    }
    switch (static_cast<AOp>(in.op)) {
      case AOp::Phi:
        if (!live_[i] || (plan && plan->cached(i))) break;
        if (isInt32(i) && isInt32(in.a) && isInt32(in.b))
          val_[i] = wholePhi_[i] = LLVMBuildPhi(b, x.i32, "");
        else
          val_[i] = LLVMBuildPhi(b, in.type == Type::String ? strTy : x.f64, "");
        if (W_)
          vectors(i, [&](uint32_t) { return LLVMBuildPhi(b, x.vec(W_), ""); });
        else if (tanNeeded_[i])
          for (size_t u = 0; u < D.dep[i].size(); ++u)
            tan_[i].push_back(isTurned(i, u) ? nullptr : LLVMBuildPhi(b, x.f64, ""));
        break;
      case AOp::Br:
        if (in.a <= k) backEdge(k, in.a);
        else if (loopHead(in.a))
          enterLoop(in.a);
        phiInputs(k, in.a);
        last_[k] = LLVMGetInsertBlock(b);
        LLVMBuildBr(b, first[in.a]);
        terminated = true;
        break;
      case AOp::CondBr: {
        if (in.b <= k || in.c <= k) backEdge(k, std::min(in.b, in.c));
        else
          for (uint32_t to : {in.b, in.c})
            if (loopHead(to)) enterLoop(to);
        LLVMValueRef cond = in.b == in.c ? nullptr : truth(i, in.a);
        phiInputs(k, in.b);
        if (in.c != in.b) phiInputs(k, in.c);
        last_[k] = LLVMGetInsertBlock(b);
        if (!cond) {
          LLVMBuildBr(b, first[in.b]);  // one edge, so that a phi there has one input from here
        } else {
          LLVMValueRef br = LLVMBuildCondBr(b, cond, first[in.b], first[in.c]);
          if (plan && plan->likely[i]) x.weigh(br, plan->likely[i] == 1);
        }
        terminated = true;
        break;
      }
      case AOp::Ret:
        last_[k] = LLVMGetInsertBlock(b);
        LLVMBuildBr(b, finish_);
        terminated = true;
        break;
      default:
        if (!live_[i]) break;  // nothing this kernel computes reads it
        inst(i, in);
        spillStore(i);
        break;
    }
  }
  if (phiEnd == blk.first + blk.count && !terminated) afterPhis();
  if (!terminated) {  // a block that runs off its end ends the evaluation
    last_[k] = LLVMGetInsertBlock(b);
    LLVMBuildBr(b, finish_);
  }
}

// The inputs of the phis, now that every value exists.
void KernelEmitter::joinPhis() {
  for (uint32_t k = 0; k < body.blocks.size(); ++k) {
    const ir::Block& blk = body.blocks[k];
    for (uint32_t i = blk.first; i < blk.first + blk.count && body.insts[i].op == ir::kOpPhi; ++i) {
      const ir::Inst& in = body.insts[i];
      if (!live_[i] || (plan && plan->cached(i))) continue;
      for (int side = 0; side < 2; ++side) {
        uint32_t pred = blk.pred[side], source = side == 0 ? in.a : in.b;
        if (pred == kNone32 || (side == 1 && pred == blk.pred[0])) continue;
        LLVMBasicBlockRef from = last_[pred];
        if (!from) {
          fail(std::format("block {} has predecessor {}, which was not emitted", k, pred));
          continue;
        }
        auto pre = phiIn_.find({i, side});
        LLVMValueRef v = pre != phiIn_.end() ? pre->second[0] : value(i, source);
        LLVMValueRef phi = val_[i];
        if (const auto whole = wholePhi_.find(i); whole != wholePhi_.end()) {
          LLVMPositionBuilderBefore(b, LLVMGetBasicBlockTerminator(from));
          phi = whole->second, v = int32(v);
        }
        LLVMAddIncoming(phi, &v, &from, 1);
        for (uint32_t g = 0; W_ && g < vec_[i].size(); ++g) {
          if (!vec_[i][g]) continue;
          LLVMValueRef t = pre != phiIn_.end() ? orZeros(pre->second[1 + g]) : orZeros(vectorOf(source, g));
          LLVMAddIncoming(vec_[i][g], &t, &from, 1);
        }
        for (size_t u = 0; u < tan_[i].size(); ++u) {
          if (isTurned(i, u)) continue;
          LLVMValueRef t = pre != phiIn_.end() ? pre->second[1 + u] : tangent(source, D.dep[i][u]);
          LLVMAddIncoming(tan_[i][u], &t, &from, 1);
        }
      }
    }
  }
}

// ---- values whose definition does not dominate a use ----------------------------------------
// The interpreter keeps one cell per instruction (zero at the start of a pass) and reads
// what the last execution left, so lowering may read a value where its definition does
// not dominate the read (a short-circuit operand, a value of a loop's previous turn). Such
// a value lives in a stack slot, written where it is defined and read where it is used.
void KernelEmitter::computeSpills() {
  const uint32_t nb = static_cast<uint32_t>(body.blocks.size()), n = static_cast<uint32_t>(body.insts.size());
  std::vector<uint32_t> blockOf(n, 0);
  for (uint32_t k = 0; k < nb; ++k)
    for (uint32_t i = body.blocks[k].first; i < body.blocks[k].first + body.blocks[k].count; ++i) blockOf[i] = k;
  ir::Dominators dom(body, false);  // entry = block 0
  spilled_.assign(n, 0);
  auto use = [&](uint32_t def, uint32_t useBlock, uint32_t user) {
    if (def >= n || static_cast<AOp>(body.insts[def].op) == AOp::Const) return;
    uint32_t db = blockOf[def];
    if (!dom.dominates(db, useBlock) || (db == useBlock && user != kNone32 && def >= user)) spilled_[def] = 1;
  };
  for (uint32_t i = 0; i < n; ++i) {
    const ir::Inst& in = body.insts[i];
    if (!live_[i] || (plan && plan->cached(i) && !(domainChecks_ && domainChecked(in)))) continue;
    if (in.op == ir::kOpPhi) {
      const ir::Block& blk = body.blocks[blockOf[i]];
      if (blk.pred[0] != kNone32) use(in.a, blk.pred[0], kNone32);
      if (blk.pred[1] != kNone32) use(in.b, blk.pred[1], kNone32);
      continue;
    }
    eachRead(i, [&](uint32_t v) { use(v, blockOf[i], i); });
  }
}

void KernelEmitter::spillStore(uint32_t i) {
  if (!spilled_[i] || !val_[i]) return;
  LLVMSetAlignment(LLVMBuildStore(b, val_[i], valSlot_[i]), 8);
  for (size_t k = 0; k < tanSlot_[i].size(); ++k) {  // per group, or per unknown
    if (!tanSlot_[i][k]) continue;
    const std::vector<LLVMValueRef>& of = W_ ? vec_[i] : tan_[i];
    LLVMBuildStore(b, k < of.size() && of[k] ? of[k] : W_ ? zeros() : zero, tanSlot_[i][k]);
  }
}

// Before the terminator of block `from`: the spilled inputs its successors' phis take from it.
void KernelEmitter::phiInputs(uint32_t from, uint32_t to) {
  const ir::Block& blk = body.blocks[to];
  for (uint32_t i = blk.first; i < blk.first + blk.count && body.insts[i].op == ir::kOpPhi; ++i)
    for (int side = 0; side < 2; ++side) {
      uint32_t source = side == 0 ? body.insts[i].a : body.insts[i].b;
      if (blk.pred[side] != from || source >= spilled_.size() || !spilled_[source] || !live_[i] ||
          (plan && plan->cached(i)))
        continue;
      std::vector<LLVMValueRef> v{value(i, source)};
      if (W_)
        for (uint32_t g = 0; g < groups_; ++g)
          v.push_back(tanNeeded_[i] && inGroup(D.dep[i], g) ? vectorOf(source, g) : nullptr);
      else if (tanNeeded_[i])
        for (uint32_t u : D.dep[i]) v.push_back(tangent(source, u));
      phiIn_[{i, side}] = std::move(v);
    }
}

void KernelEmitter::computeLiveness() {
  const uint32_t n = static_cast<uint32_t>(body.insts.size());
  live_.assign(n, 0);
  flag_.assign(n, nullptr);
  std::vector<uint32_t> work;
  auto mark = [&](uint32_t v) {
    if (!live_[v]) live_[v] = 1, work.push_back(v);
  };
  // The domain check of an operation is an effect, wherever its value comes from.
  auto checked = [&](const ir::Inst& in) {
    return domainChecks_ && domainChecked(in);
  };
  for (uint32_t i = 0; i < n; ++i) {
    const ir::Inst& in = body.insts[i];
    const AOp op = static_cast<AOp>(in.op);
    if (op == AOp::JacResist || op == AOp::JacReact) continue;               // inst() ignores them
    if (plan && (plan->is[i] || plan->isWarm(i)) && !checked(in)) continue;  // only what reads it wants it
    if (noise_ && isContribution(op) && noise_->keyOf[i] == kNone32 && D.probes.empty())
      continue;  // eval_noise answers with its sums alone
    // An effect, a terminator, a value read from elsewhere, a check. (Pinned: its failure is what counts.)
    if (!skippable(op) || checked(in) || (domainChecks_ && (in.flags & ir::kPinned))) mark(i);
  }
  while (!work.empty()) {
    const uint32_t i = work.back();
    work.pop_back();
    if (plan && plan->cached(i) && !checked(body.insts[i])) continue;  // read, not computed
    eachRead(i, mark);
  }
  findNeededTangents();
}

// The values whose tangents are read: from the effects and operators backwards.
void KernelEmitter::findNeededTangents() {
  const uint32_t n = static_cast<uint32_t>(body.insts.size());
  tanNeeded_.assign(n, 0);
  std::vector<uint32_t> work;
  auto need = [&](uint32_t v) {
    if (!tanNeeded_[v]) tanNeeded_[v] = 1, work.push_back(v);
  };
  // The operands whose tangents instruction i reads: all of them unless the op is known.
  auto readsOf = [&](uint32_t i) {
    const ir::Inst& in = body.insts[i];
    switch (static_cast<AOp>(in.op)) {
      case AOp::Const:
      case AOp::Param:
      case AOp::ParamIn:
      case AOp::Potential:
      case AOp::SysQuery:
      case AOp::LogNot:
      case AOp::BitNot:
      case AOp::RealToInt:
      case AOp::LogAnd:
      case AOp::LogOr:
      case AOp::CmpLt:
      case AOp::CmpLe:
      case AOp::CmpGt:
      case AOp::CmpGe:
      case AOp::CmpEq:
      case AOp::CmpNe:
      case AOp::BitAnd:
      case AOp::BitOr:
      case AOp::BitXor:
      case AOp::Shl:
      case AOp::LShr:
      case AOp::AShr:
      case AOp::UDiv:
      case AOp::UMod:
      case AOp::Cvt:
      case AOp::Bitcast:
      case AOp::Br:
      case AOp::CondBr:
      case AOp::Ret:
      case AOp::SysTask:
      case AOp::ParamSet:
      case AOp::ParamCheck:
      case AOp::JacResist:
      case AOp::JacReact: return;  // no derivative, or no reader in this emitter
      case AOp::Store:
        if (!D.memDep[in.a].empty()) need(in.c);
        return;
      case AOp::Select:  // not the condition
      case AOp::Call:
        need(in.b);
        if (in.c != kNone32) need(in.c);
        return;
      default: eachOperand(in, need); return;
    }
  };
  for (uint32_t i = 0; i < n; ++i)
    if (live_[i] && !skippable(static_cast<AOp>(body.insts[i].op))) {
      tanNeeded_[i] = 1;  // a root keeps its own tangents (a load, an operator's result)
      readsOf(i);
    }
  while (!work.empty()) {
    const uint32_t i = work.back();
    work.pop_back();
    if (live_[i]) readsOf(i);
  }
}

bool KernelEmitter::loopHead(uint32_t k) const {
  return std::ranges::any_of(body.blocks[k].pred, [&](uint32_t from) { return from != kNone32 && from >= k; });
}

// Before a loop. What a loop has counted is where the next one starts, and to know a range of that count LLVM's
// ScalarEvolution goes back through all loops before it, more than one way per loop: twelve loops one after the other
// took a minute. In a body with many loops each starts from a count LLVM does not follow.
void KernelEmitter::enterLoop(uint32_t head) {
  if (LLVMValueRef own = ownSteps(head)) {
    LLVMBuildStore(b, x.ci64(0), own);
    return;
  }
  constexpr uint32_t kFollowed = 4;
  if (loops_ == kNone32) {
    loops_ = 0;
    for (uint32_t k = 0; k < body.blocks.size(); ++k) loops_ += loopHead(k);
  }
  if (loops_ > kFollowed) LLVMBuildStore(b, x.opaque(b, LLVMBuildLoad2(b, x.i64, steps_, "")), steps_);
}

// Elements side by side that share a card share the turns of the loops that the card decides, but not of the others: there each
// loop counts for itself. Null: all count together.
LLVMValueRef KernelEmitter::ownSteps(uint32_t head) {
  if (!x.core || !dense_) return nullptr;
  LLVMValueRef& count = stepsOf_[head];
  if (!count) {
    LLVMBasicBlockRef here = LLVMGetInsertBlock(b);
    LLVMPositionBuilderBefore(b, steps_);
    count = LLVMBuildAlloca(b, x.i64, "steps");
    LLVMPositionBuilderAtEnd(b, here);
  }
  return count;
}

// A back edge from block k to block `to`: the loop's instructions are counted, as the
// interpreter counts every instruction it runs; past its limit the evaluation ends with
// VAMS_STATUS_RUNAWAY ("evaluation did not finish within ... instructions").
void KernelEmitter::backEdge(uint32_t k, uint32_t to) {
  uint64_t n = 0;
  for (uint32_t j = to; j <= k; ++j) n += body.blocks[j].count;
  LLVMValueRef own = ownSteps(to), steps = own ? own : steps_;
  LLVMValueRef s = LLVMBuildAdd(b, LLVMBuildLoad2(b, x.i64, steps, ""), x.ci64(n), "");
  LLVMBuildStore(b, s, steps);
  LLVMBasicBlockRef stop = block(kRunawayBlock), go = block("loop");
  LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntUGT, s, x.ci64(kStepLimit), ""), stop, go);
  LLVMPositionBuilderAtEnd(b, stop);
  store(LLVMBuildOr(b, LLVMBuildLoad2(b, x.i32, status, ""), x.ci32(VAMS_STATUS_RUNAWAY), ""), status);
  LLVMBuildRet(b, finalStatus());
  LLVMPositionBuilderAtEnd(b, go);
}

}  // namespace vams::be
