// The digital simulator: storage, writing lvalues, calling functions. Expressions are
// evaluated by elab::ExprEval (src/elab/eval.cpp), which reads through objVal / objReal.
#include <cmath>

#include "vams/dig/kernel.h"

namespace vams::dig {

// ---- storage ---------------------------------------------------------------------------------------
void Kernel::initObject(uint32_t id) {
  // A net starts at z until its drivers are resolved; a variable at x; a real at 0 (4.2.2).
  const Object& o = objects[id];
  ObjRt& rt = ort(id);
  rt.ready = true;
  if (o.isAuto) return;
  if (o.kind == ObjKind::Real) {
    if (rt.slot == kNone32) {
      rt.slot = static_cast<uint32_t>(reals.size());
      reals.resize(reals.size() + o.count, 0.0);
    }
    for (uint32_t i = 0; i < o.count; ++i) reals[rt.slot + i] = 0.0;
    return;
  }
  if (rt.slot == kNone32) {
    rt.slot = static_cast<uint32_t>(vals.size());
    vals.resize(vals.size() + o.count);
  }
  LogicVec init = o.kind == ObjKind::Event ? LogicVec(32, 0) : LogicVec::filled(o.width, o.kind == ObjKind::Net ? Bit::Z : Bit::X);
  for (uint32_t i = 0; i < o.count; ++i) vals[rt.slot + i] = init;
}

// A slot for every non-automatic declaration that has none yet, in declaration order (one
// instance's declarations next to each other): a compiled program's code addresses them.
void Kernel::allocateStorage() {
  for (uint32_t id = 0; id < objects.size(); ++id) {
    const Object& o = objects[id];
    ObjRt& rt = ort(id);
    if (o.isAuto || rt.slot != kNone32) continue;
    if (o.kind == ObjKind::Real) {
      rt.slot = static_cast<uint32_t>(reals.size());
      reals.resize(reals.size() + o.count, 0.0);
    } else {
      rt.slot = static_cast<uint32_t>(vals.size());
      vals.resize(vals.size() + o.count);
    }
  }
}

namespace {
Frame* frameOf(std::vector<std::shared_ptr<Frame>>* frames, uint32_t routine) {
  if (!frames) return nullptr;
  for (size_t i = frames->size(); i-- > 0;)
    if ((*frames)[i]->routine == routine) return (*frames)[i].get();
  return nullptr;
}
}  // namespace

LogicVec& Kernel::objValSlow(uint32_t id, uint32_t elem) {
  const Object& o = objects[id];
  ObjRt& rt = ort(id);
  if (o.isAuto) {
    Frame* f = frameOf(curFrames, o.routine);
    static LogicVec dummy;
    if (!f || rt.slot + elem >= f->vals.size()) {
      dummy = LogicVec::filled(o.width, Bit::X);   // read outside any activation (a hierarchical reference): x
      return dummy;
    }
    return f->vals[rt.slot + elem];
  }
  if (!rt.ready) initObject(id);
  return vals[objRt[id].slot + elem];
}

double& Kernel::objReal(uint32_t id, uint32_t elem) {
  const Object& o = objects[id];
  ObjRt& rt = ort(id);
  if (o.isAuto) {
    Frame* f = frameOf(curFrames, o.routine);
    static double dummy;
    if (!f || rt.slot + elem >= f->reals.size()) {
      dummy = 0.0;
      return dummy;
    }
    return f->reals[rt.slot + elem];
  }
  if (!rt.ready) initObject(id);
  return reals[objRt[id].slot + elem];
}

// ---- writing -----------------------------------------------------------------------------------------
void Kernel::resolveLval(uint32_t lval, std::vector<ResolvedLval>& out) {
  const LVal l = lvals[lval];
  if (l.op == LOp::Concat) {
    for (uint32_t i = 0; i < extra[l.a]; ++i) resolveLval(extra[l.a + 1 + i], out);
    return;
  }
  ResolvedLval r{l.obj, 0, 0, l.width, l.obj != kNone32, l.isReal};
  if (!r.valid) {
    out.push_back(r);
    return;
  }
  r.obj = rep(l.obj);
  const Object& o = objects[r.obj];
  if (l.index != kNone32 && !elemIndex(o, l.index, r.elem)) r.valid = false;   // an invalid index: the write has no effect (5.2.2)
  int64_t i = 0;
  elab::I128 wi = 0;
  (void)i;
  switch (l.op) {
    case LOp::Bit:
      if (evalIndex(l.a, wi) && o.range.offset(wi) >= 0) r.lo = o.range.offset(wi);
      else r.valid = false;
      break;
    case LOp::Part:
      r.lo = static_cast<int32_t>(l.a);
      break;
    case LOp::IdxPart:
      if (evalIndex(l.a, wi)) {
        r.lo = o.range.indexedLow(wi, l.width, l.b != 0);
      } else {
        r.valid = false;
      }
      break;
    default:
      break;
  }
  out.push_back(r);
}

void Kernel::assign(uint32_t lval, const Value& v) {
  const LVal& l = lvals[lval];
  if (l.op != LOp::Concat) {
    std::vector<ResolvedLval> one;
    resolveLval(lval, one);
    const ResolvedLval& r = one[0];
    if (!r.valid) return;
    if (r.isReal) writeReal(r.obj, r.elem, v.isReal ? v.r : lv::toReal(v.v, true));
    else writeBits(r.obj, r.elem, r.lo, v.isReal ? lv::fromReal(v.r, r.width) : (v.v.width() == r.width ? v.v : lv::resize(v.v, r.width, false)), true);
    return;
  }
  // A concatenation: the rightmost target takes the least significant bits (9.2).
  std::vector<ResolvedLval> parts;
  resolveLval(lval, parts);
  LogicVec whole = v.isReal ? lv::fromReal(v.r, l.width) : v.v;
  int64_t pos = 0;
  for (size_t i = parts.size(); i-- > 0;) {
    const ResolvedLval& r = parts[i];
    if (r.valid && !r.isReal) writeBits(r.obj, r.elem, r.lo, lv::select(whole, pos, r.width), true);
    pos += r.width;
  }
}

void Kernel::writeBits(uint32_t obj, uint32_t elem, int64_t lo, const LogicVec& v, bool) {
  const Object& o = objects[obj];
  // A variable held by assign or force ignores procedural writes (9.3).
  if (!overrideWriting && !objOverrides.empty() && o.kind != ObjKind::Net && variableHeld(obj, elem)) return;
  if (!accessVarWatch.empty()) [[unlikely]]   // Verilog-AMS 9.22.5: an assignment is a driver update, a new value or not
    if (auto it = accessVarWatch.find(obj); it != accessVarWatch.end()) bumpDriverUpdates(it->second);
  LogicVec& cur = objVal(obj, elem);
  if (lo == 0 && v.width() == cur.width()) {
    if (cur == v) return;
    cur = v;
  } else {
    LogicVec next = cur;
    lv::assignPart(next, lo, v);
    if (next == cur) return;
    cur = std::move(next);
  }
  changedIn(obj);
}

void Kernel::writeReal(uint32_t obj, uint32_t elem, double r) {
  if (!overrideWriting && !objOverrides.empty() && variableHeld(obj, elem)) return;
  double& cur = objReal(obj, elem);
  // A change is a different value; the bits are stored either way (-0.0 and 0.0 differ in bits only).
  bool differs = cur != r && !(std::isnan(cur) && std::isnan(r));
  cur = r;
  if (differs) changedIn(obj);
}

// A variable of an automatic task or function changed: only waiters of the same
// activation can see it (9.7.3: each activation has its own copy).
void Kernel::changedIn(uint32_t obj) {
  const Object& o = objects[obj];
  if (!o.isAuto) {
    changed(obj);
    return;
  }
  Frame* saved = notifyFrame;
  notifyFrame = frameOf(curFrames, o.routine);
  if (notifyFrame) {
    notifyRoutine = o.routine;
    changed(obj);
  }
  notifyFrame = saved;
}

void Kernel::changed(uint32_t obj) {
  if (elaborating) return;
  notify(obj);
  if (vpiWatching) vpiChanged(obj);
}

// ---- functions (10.4) -----------------------------------------------------------------------------------
Value Kernel::callFunction(uint32_t rid, uint32_t argList, uint32_t node) {
  if (!rrt(rid).compiled && !ensureCompiled(rid, node)) return Value{LogicVec::filled(objects[routines[rid].result].width, Bit::X), 0.0, false};
  const Routine& r = routines[rid];
  const RoutineRt& rt = rrt(rid);
  const Object& result = objects[r.result];
  if (++callDepth > kMaxCallDepth) {
    --callDepth;
    runTimeError(node, "function `" + std::string(symText(r.name)) + "` recursed more than " + std::to_string(kMaxCallDepth) + " levels deep");
    finished = true;
    return Value{LogicVec::filled(result.width, Bit::X), 0.0, result.kind == ObjKind::Real};
  }
  // Arguments are evaluated in the caller's context, then the activation starts.
  uint32_t n = extra[argList];
  std::vector<Value> args(n);
  for (uint32_t i = 0; i < n; ++i) args[i] = eval(extra[argList + 1 + i]);
  Thread th;
  // Only the newest frame of each routine is ever looked up (frameOf), so a deep recursion
  // copies a few frames per call, not the whole chain.
  if (curFrames)
    for (size_t i = 0; i < curFrames->size(); ++i) {
      bool newest = true;
      for (size_t k = i + 1; k < curFrames->size() && newest; ++k) newest = (*curFrames)[k]->routine != (*curFrames)[i]->routine;
      if (newest) th.frames.push_back((*curFrames)[i]);
    }
  if (r.automatic) {
    auto f = std::make_shared<Frame>();
    f->routine = rid;
    f->vals.resize(rt.frameVals);
    f->reals.assign(rt.frameReals, 0.0);
    for (uint32_t oid : r.autoObjects) {
      const Object& o = objects[oid];
      if (o.kind != ObjKind::Real)
        for (uint32_t k = 0; k < o.count; ++k) f->vals[ort(oid).slot + k] = LogicVec::filled(o.width, o.kind == ObjKind::Event ? Bit::Zero : Bit::X);   // an event counts its triggers from 0
    }
    th.frames.push_back(std::move(f));
  }
  std::vector<std::shared_ptr<Frame>>* savedFrames = curFrames;
  uint32_t savedThread = curThread, savedScope = curScope;
  curFrames = &th.frames;
  for (uint32_t i = 0; i < n && i < r.ports.size(); ++i) {
    const Object& p = objects[r.ports[i]];
    if (p.kind == ObjKind::Real) objReal(r.ports[i], 0) = args[i].isReal ? args[i].r : lv::toReal(args[i].v, true);
    else objVal(r.ports[i], 0) = args[i].isReal ? lv::fromReal(args[i].r, p.width) : lv::resize(args[i].v, p.width, false);
  }
  th.code = rt.code;
  th.pc = 0;
  th.tid = kNone32;
  th.homeScope = r.scope;
  // The body runs to its Return; a function cannot suspend (10.4.4). A body that runs more
  // statements than a time slot may is a runaway.
  uint64_t savedBudget = stepBudget;
  stepBudget = statements + eventBudget;
  if (!finished && runCode(th) == 2) {
    runTimeError(node, "function `" + std::string(symText(r.name)) + "` does not return");
    finished = true;
  }
  stepBudget = savedBudget;
  Value out;
  if (result.kind == ObjKind::Real) {
    out.isReal = true;
    out.r = objReal(r.result, 0);
  } else {
    out.v = objVal(r.result, 0);
  }
  curFrames = savedFrames;
  curThread = savedThread;
  curScope = savedScope;
  --callDepth;
  return out;
}

}  // namespace vams::dig
