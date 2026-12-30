// The digital simulator: storage, writing lvalues, calling functions. Expressions are
// evaluated by elab::ExprEval (src/elab/eval.cpp), which reads through objVal / objReal.
#include <cmath>
#include <unordered_map>

#include "vams/base/stack_limit.h"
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
  LogicVec init =
      o.kind == ObjKind::Event ? LogicVec(32, 0) : LogicVec::filled(o.width, o.kind == ObjKind::Net ? Bit::Z : Bit::X);
  for (uint32_t i = 0; i < o.count; ++i) vals[rt.slot + i] = init;
}

// A slot for every non-automatic declaration that has none yet: a compiled program's code
// addresses them. Structure of arrays: the k-th declaration of every instance of a module
// (same name, width and size) takes consecutive slots, so the instances' copies of one
// variable are one array (the code shared by the instances reads its slots from a table
// per instance, src/backend/digital_codegen.cpp). VAMSC_DIG_SOA=0: declaration order.
void Kernel::allocateStorage() {
  auto give = [&](uint32_t id) {
    const Object& o = objects[id];
    ObjRt& rt = ort(id);
    if (o.kind == ObjKind::Real) {
      rt.slot = static_cast<uint32_t>(reals.size());
      reals.resize(reals.size() + o.count, 0.0);
    } else {
      rt.slot = static_cast<uint32_t>(vals.size());
      vals.resize(vals.size() + o.count);
      if (o.kind == ObjKind::Var && o.var == VarType::String)  // the empty string, not x (Verilog-AMS 3.3)
        for (uint32_t k = 0; k < o.count; ++k) vals[rt.slot + k] = decltype(vals)::value_type(LogicVec(32, 0));
    }
  };
  auto wanted = [&](uint32_t id) {
    return !objects[id].isAuto && ort(id).slot == kNone32;
  };
  const char* soa = std::getenv("VAMSC_DIG_SOA");
  if (soa && soa[0] == '0') {
    for (uint32_t id = 0; id < objects.size(); ++id)
      if (wanted(id)) give(id);
    return;
  }
  // The group of an object: its module's definition, its position among the instance's
  // declarations, its name and shape.
  struct Key {
    uint32_t def, pos, name, width, count;
    uint8_t kind;
    bool operator==(const Key&) const = default;
  };
  struct KeyHash {
    size_t operator()(const Key& k) const {
      uint64_t h = k.def;
      for (uint64_t v : {uint64_t(k.pos), uint64_t(k.name), uint64_t(k.width), uint64_t(k.count), uint64_t(k.kind)})
        h = (h ^ v) * 0x9E3779B97F4A7C15ull;
      return static_cast<size_t>(h);
    }
  };
  std::unordered_map<uint32_t, uint32_t> seen;  // module instance scope -> declarations met so far
  std::unordered_map<Key, std::vector<uint32_t>, KeyHash> groups;
  std::vector<const std::vector<uint32_t>*> order;
  std::vector<uint32_t> loose;
  for (uint32_t id = 0; id < objects.size(); ++id) {
    const Object& o = objects[id];
    uint32_t inst = o.scope < scopes.size() ? scopes[o.scope].module : kNone32;
    uint32_t pos = inst == kNone32 ? 0 : seen[inst]++;
    if (!wanted(id)) continue;
    if (inst == kNone32 || inst >= scopes.size()) {
      loose.push_back(id);
      continue;
    }
    Key k{scopes[inst].defNode, pos, o.name.v, o.width, o.count, static_cast<uint8_t>(o.kind)};
    auto [it, isNew] = groups.try_emplace(k);
    if (isNew) order.push_back(&it->second);
    it->second.push_back(id);
  }
  for (uint32_t id : loose) give(id);
  for (const std::vector<uint32_t>* g : order)
    for (uint32_t id : *g) give(id);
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
    static thread_local LogicVec dummy;  // (a library runs its devices on several threads)
    if (!f || rt.slot + elem >= f->vals.size()) {
      dummy = LogicVec::filled(o.width, Bit::X);  // read outside any activation (a hierarchical reference): x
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
    static thread_local double dummy;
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
  if (l.op != LOp::Concat) return out.push_back(resolveLeaf(lval));
  for (uint32_t i = 0; i < extra[l.a]; ++i) resolveLval(extra[l.a + 1 + i], out);
}

// ... of one that is no concatenation.
Kernel::ResolvedLval Kernel::resolveLeaf(uint32_t lval) {
  const LVal l = lvals[lval];
  ResolvedLval r{l.obj, 0, 0, l.width, l.obj != kNone32, l.isReal};
  if (!r.valid) return r;
  r.obj = rep(l.obj);
  const Object& o = objects[l.obj];  // its own ranges: a net joined to it through a port may have others
  if (l.index != kNone32 && !elemIndex(o, l.index, r.elem))
    r.valid = false;  // an invalid index: the write has no effect (5.2.2)
  elab::I128 wi = 0;
  switch (l.op) {
    case LOp::Bit:
      if (evalIndex(l.a, wi) && o.range.offset(wi) >= 0)
        r.lo = o.range.offset(wi);
      else
        r.valid = false;
      break;
    case LOp::Part: r.lo = static_cast<int32_t>(l.a); break;
    case LOp::IdxPart:
      if (evalIndex(l.a, wi)) {
        r.lo = o.range.indexedLow(wi, l.width, l.b != 0);
      } else {
        r.valid = false;
      }
      break;
    default: break;
  }
  return r;
}

void Kernel::assign(uint32_t lval, const Value& v) {
  const LVal& l = lvals[lval];
  if (l.op != LOp::Concat) {
    const ResolvedLval r = resolveLeaf(lval);
    if (!r.valid) return;
    if (r.isReal)
      writeReal(r.obj, r.elem, v.isReal ? v.r : lv::toReal(v.v, true));
    else if (!v.isReal && v.v.width() == r.width)
      writeBits(r.obj, r.elem, r.lo, v.v);
    else
      writeBits(r.obj, r.elem, r.lo, v.isReal ? lv::fromReal(v.r, r.width) : lv::resize(v.v, r.width, false));
    return;
  }
  // A concatenation: the rightmost target takes the least significant bits (9.2).
  std::vector<ResolvedLval> parts;
  resolveLval(lval, parts);
  LogicVec whole = v.isReal ? lv::fromReal(v.r, l.width) : v.v;
  int64_t pos = 0;
  for (size_t i = parts.size(); i-- > 0;) {
    const ResolvedLval& r = parts[i];
    if (r.valid && !r.isReal) writeBits(r.obj, r.elem, r.lo, lv::select(whole, pos, r.width));
    pos += r.width;
  }
}

// Does a write of a variable or net have an effect? One held by assign or force ignores procedural writes (9.3).
bool Kernel::takesWrite(uint32_t obj, uint32_t elem) {
  if (overrideWriting) [[unlikely]]
    overrideWriting = false;
  else if (!objOverrides.empty() && objects[obj].kind != ObjKind::Net && variableHeld(obj, elem))
    return false;
  if (!accessVarWatch.empty()) [[unlikely]]  // Verilog-AMS 9.22.5: an assignment is a driver update, a new value or not
    if (auto it = accessVarWatch.find(obj); it != accessVarWatch.end()) bumpDriverUpdates(it->second);
  return true;
}

void Kernel::writeBits(uint32_t obj, uint32_t elem, int64_t lo, const LogicVec& v) {
  if (v.isInline()) return writeNarrow(obj, elem, lo, v.width(), {v.inlineA(), v.inlineB()});
  if (!takesWrite(obj, elem)) return;
  LogicVec& cur = objVal(obj, elem);
  LogicVec next = cur;
  lv::assignPart(next, lo, v);
  if (next == cur) return;
  if (hot.lazy || cycle.dry) keepForLogic(obj, elem);
  cur = std::move(next);
  changedIn(obj, {elem});
}

// ... of at most 64 bits; those outside the variable are lost (5.2.1).
void Kernel::writeNarrow(uint32_t obj, uint32_t elem, int64_t lo, uint32_t width, Planes v) {
  if (!takesWrite(obj, elem)) return;
  LogicVec& cur = objVal(obj, elem);
  if (lo < 0) {
    if (lo + width <= 0) return;
    v = {v.a >> -lo, v.b >> -lo};
    width += lo, lo = 0;
  }
  if (lo >= cur.width()) return;
  width = std::min<int64_t>(width, cur.width() - lo);
  const uint64_t mask = lowBits(width);
  const uint64_t a = bitsAt(cur.a(), lo, width) ^ (v.a & mask), b = bitsAt(cur.b(), lo, width) ^ (v.b & mask);
  if (!(a | b)) return;
  if (hot.lazy || cycle.dry) keepForLogic(obj, elem);
  flipBits(cur.a(), lo, width, a);
  flipBits(cur.b(), lo, width, b);
  changedIn(obj, {elem, static_cast<uint32_t>(lo), a | b});
}

void Kernel::writeReal(uint32_t obj, uint32_t elem, double r) {
  if (overrideWriting) [[unlikely]]
    overrideWriting = false;
  else if (!objOverrides.empty() && variableHeld(obj, elem))
    return;
  double& cur = objReal(obj, elem);
  // A change is a different value; the bits are stored either way (-0.0 and 0.0 differ in bits only).
  bool differs = cur != r && !(std::isnan(cur) && std::isnan(r));
  cur = r;
  if (differs) changedIn(obj);
}

// A variable of an automatic task or function changed: only waiters of the same
// activation can see it (9.7.3: each activation has its own copy).
void Kernel::changedIn(uint32_t obj, const Change& change) {
  const Object& o = objects[obj];
  if (!o.isAuto) {
    changed(obj, change);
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

void Kernel::changed(uint32_t obj, const Change& change) {
  if (elaborating || cycle.dry) return;
  if (quiet_ && notifyPlain(obj)) return;
  notify(obj, change);
  if (vpiWatching) vpiChanged(obj, change.elem);
}

// ---- functions (10.4) -----------------------------------------------------------------------------------
Value Kernel::callFunction(uint32_t rid, uint32_t argList, uint32_t node) {
  endQuiet();  // its system tasks may be anything
  if (!rrt(rid).compiled && !ensureCompiled(rid, node))
    return Value{LogicVec::filled(objects[routines[rid].result].width, Bit::X), 0.0, false};
  const Routine& r = routines[rid];
  const RoutineRt& rt = rrt(rid);
  const Object& result = objects[r.result];
  if (++callDepth > kMaxCallDepth || stackNearlyGone()) {
    --callDepth;  // (how deep the stack allows depends on the build: the text does not say)
    runTimeError(node, "function `" + std::string(symText(r.name)) + "` recursed " +
                           (callDepth == kMaxCallDepth ? "more than " + std::to_string(kMaxCallDepth) + " levels deep"
                                                       : "until its calls took all the stack there is"));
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
      for (size_t k = i + 1; k < curFrames->size() && newest; ++k)
        newest = (*curFrames)[k]->routine != (*curFrames)[i]->routine;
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
        for (uint32_t k = 0; k < o.count; ++k)
          f->vals[ort(oid).slot + k] = LogicVec::filled(
              o.width, o.kind == ObjKind::Event ? Bit::Zero : Bit::X);  // an event counts its triggers from 0
    }
    if (vpiOn && !th.frames.empty()) f->caller = th.frames.back();
    th.frames.push_back(std::move(f));
  }
  std::vector<std::shared_ptr<Frame>>* savedFrames = curFrames;
  uint32_t savedThread = curThread, savedScope = curScope;
  curFrames = &th.frames;
  for (uint32_t i = 0; i < n && i < r.ports.size(); ++i) {
    const Object& p = objects[r.ports[i]];
    if (p.kind == ObjKind::Real)
      objReal(r.ports[i], 0) = args[i].isReal ? args[i].r : lv::toReal(args[i].v, true);
    else
      objVal(r.ports[i], 0) = args[i].isReal ? lv::fromReal(args[i].r, p.width) : lv::resize(args[i].v, p.width, false);
  }
  th.code = rt.code;
  th.pc = 0;
  th.tid = kNone32;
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
