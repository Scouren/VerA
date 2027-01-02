// A loop of a bench's thread with the kernels in it (Gen::Express in digital_code.h): what can be written so, the way
// in and out, writes of inputs and clocks, reads of what the components hold, and what a delay does (`waitExpress`, in
// the order of step_order.h).
#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>

#include "digital_code.h"

namespace vams::be::digital {

// The steps of step_order.h for a thread that is all there is: nothing else wakes, so no cycle is ever queued, and
// what it has woken is known when it waits.
struct Gen::ExpressStep {
  Gen& g;
  Express& e;
  LLVMValueRef written = nullptr;  // the inputs written since the logic settled
  using Bool = LLVMValueRef;
  LLVMBuilderRef B() const { return g.B(); }
  LLVMValueRef c32(uint32_t v) const { return g.x.ci32(v); }
  LLVMValueRef nonzero(LLVMValueRef v) const { return LLVMBuildICmp(B(), LLVMIntNE, v, c32(0), ""); }
  LLVMValueRef both(LLVMValueRef p, LLVMValueRef q) const { return LLVMBuildAnd(B(), p, q, ""); }
  LLVMValueRef pending() const { return g.get(g.x.i32, e.pending); }
  LLVMValueRef call(const CycleComponent& c, LLVMValueRef f, std::vector<LLVMValueRef> more) const {
    std::vector<LLVMValueRef> args{g.at(g.get(g.x.ptr, e.state), c.at), g.get(g.x.ptr, e.uniforms)};
    args.insert(args.end(), more.begin(), more.end());
    return LLVMBuildCall2(B(), LLVMGlobalGetValueType(f), f, args.data(), static_cast<unsigned>(args.size()), "");
  }
  template <class Fn>
  void when(Bool c, Fn&& then) {
    if (LLVMIsAConstantInt(c)) {
      if (LLVMConstIntGetZExtValue(c)) then();
      return;
    }
    LLVMBasicBlockRef yes = g.block("when"), after = g.block("after");
    LLVMBuildCondBr(B(), c, yes, after);
    LLVMPositionBuilderAtEnd(B(), yes);
    then();
    LLVMBuildBr(B(), after);
    LLVMPositionBuilderAtEnd(B(), after);
  }
  template <class Then, class Else>
  void either(Bool c, Then&&, Else&& other) {  // (cycleIsToCome)
    (void)c;
    other();
  }
  Bool no(Bool c) { return LLVMBuildNot(B(), c, ""); }

  Bool cycleIsToCome() { return LLVMConstNull(g.x.i1); }
  void keepOlderNets() {}
  void takeNets() {
    written = g.get(g.x.i32, e.unsettled);
    g.takeInputs(e, true);
  }
  void settle() {
    for (auto& [o, v] : e.vars)
      if (v.sa) g.set(v.sa, g.get(g.x.i64, v.a)), g.set(v.sb, g.get(g.x.i64, v.b));
    g.set(e.unsettled, c32(0)), g.set(e.netFirst, c32(0));
    g.forgetViews(e);
  }
  void fireOwnClocks(dig::OwnClocks which) {
    if (which != dig::kNets || !e.clockInputs)
      return;  // (those that a cycle moves: CycleComponent::step has gone on with them)
    when(nonzero(both(written, c32(e.clockInputs))), [&] {
      for (const CycleComponent& c : g.cycles->comps)
        if (!c.clockInputs.empty())
          g.set(e.pending,
                LLVMBuildOr(B(), pending(),
                            LLVMBuildTrunc(B(), call(c, c.edges, {g.c64(1), g.c64(dig::kNets), c32(0)}), g.x.i32, ""),
                            ""));
    });
  }

  template <class Fn>
  void eachFired(LLVMValueRef groups, Fn&& fn) {  // the components with one of these groups
    for (const CycleComponent& c : g.cycles->comps) {
      if (!(c.groups & e.fires) && c.clockInputs.empty()) continue;
      LLVMValueRef fired = both(groups, c32(c.groups));
      when(nonzero(fired), [&] { fn(c, fired); });
    }
  }
  LLVMValueRef oneOf(LLVMValueRef v, uint32_t mask) const {  // ... of these bits at most
    LLVMValueRef mine = both(v, c32(mask));
    return LLVMBuildICmp(B(), LLVMIntEQ, both(mine, LLVMBuildSub(B(), mine, c32(1), "")), c32(0), "");
  }
  void unlessStopped(LLVMValueRef groups, uint32_t pc, const std::vector<LLVMBasicBlockRef>& back) {
    eachFired(groups, [&](const CycleComponent& c, LLVMValueRef fired) {
      if (!c.check) return;
      g.unless(LLVMBuildICmp(B(), LLVMIntEQ, call(c, c.check, {g.c64(c.tiles), g.c64(1), fired}), g.c64(1), ""), pc,
               back);
    });
  }
  Bool nothingElse() { return LLVMConstInt(g.x.i1, 1, 0); }
  void runKernels(Bool) {
    LLVMValueRef p = pending();
    when(nonzero(g.get(g.x.i32, e.looked)), [&] {
      for (const CycleComponent& c : g.cycles->comps)
        if (c.wake) call(c, c.wake, {});
      g.set(e.looked, c32(0));
    });
    eachFired(p, [&](const CycleComponent& c, LLVMValueRef fired) {
      if (c.step)
        call(c, c.step, {fired});
      else
        call(c, c.run, {g.c64(c.tiles), g.c64(1), fired});
    });
    g.set(e.count, LLVMBuildAdd(B(), g.get(g.x.i64, e.count), g.c64(1), ""));
    g.set(e.pending, c32(0));
    g.forgetViews(e);
  }
  void tellWaiters() {}
  Bool keptOlderNets() { return LLVMConstNull(g.x.i1); }
  void takeSettledNets() {}
  void queueLogicForNets() {}
};

bool Gen::canRead(uint32_t o, uint32_t elem) {
  if (!isDerived(o)) return true;
  auto [it, isNew] = readable.try_emplace({o, elem}, 2);
  if (!isNew) return it->second == 1;
  bool good = true;
  if (elem == kNone32) {
    const uint32_t n = img.objects[o].count;
    auto first = cycles->places.find({o, 0});
    good = n <= 4096 && first != cycles->places.end();
    for (uint32_t i = 1; i < n && good; ++i) {
      auto p = cycles->places.find({o, i});
      good = p != cycles->places.end() && p->second.comp == first->second.comp &&
             p->second.view == first->second.view && p->second.bytes == first->second.bytes &&
             p->second.width == first->second.width &&
             p->second.plane - p->second.offset == first->second.plane - first->second.offset;
    }
    if (!good && n <= 64) {  // each by itself, then one is chosen
      good = true;
      for (uint32_t i = 0; i < n && good; ++i) good = canRead(o, i);
      if (good) apart.insert(o);
    }
  } else if (!cycles->places.count({o, elem})) {
    if (netUnits.empty()) {
      netUnits.resize(img.objects.size());
      for (uint32_t u = 0; u < img.plan.units.size(); ++u)
        if (const dig::Plan::Unit& un = img.plan.units[u]; un.id != kNone32 && !un.proc) {
          for (uint32_t d : img.assigns[un.id].drivers)
            if (std::vector<uint32_t>& us = netUnits[rep(img.drivers[d].obj)]; us.empty() || us.back() != u)
              us.push_back(u);
        } else if (un.id != kNone32) {
          for (const dig::Instr& in : img.codes[img.processes[un.id].first].ins)
            if (in.op == dig::SOp::Assign) eachTarget(in.a, [&](uint32_t t) { netUnits[t].push_back(kNone32); });
        }
    }
    good = img.objects[o].width <= 64;
    for (uint32_t u : netUnits[o]) {
      good = good && u != kNone32 && u >= img.plan.queuedUnits;
      if (!good) break;
      if (drives(u, o, elem)) good = canExpress(img.assigns[img.plan.units[u].id].expr);
    }
  }
  readable[{o, elem}] = good;
  return good;
}

bool Gen::drives(uint32_t u, uint32_t o, uint32_t elem) const {
  for (uint32_t d : img.assigns[img.plan.units[u].id].drivers)
    if (rep(img.drivers[d].obj) == o && img.drivers[d].elem == elem) return true;
  return false;
}

bool Gen::canExpress(uint32_t id) {
  if (!narrow(id) || !compiled(id)) return false;
  bool good = true;
  dig::eachRead(
      img, id, [&](uint32_t o, uint32_t elem) { good = good && canRead(o, elem); },
      [&](const Expr& e) {
        good = good && e.op == EOp::SysCall &&
               (static_cast<dig::Sys>(e.a) == dig::Sys::Signed || static_cast<dig::Sys>(e.a) == dig::Sys::Unsigned ||
                static_cast<dig::Sys>(e.a) == dig::Sys::Random);
      });
  if (good) eachSeed(id, [&](uint32_t o) { good = good && canWrite(o); });
  return good;
}

bool Gen::canWrite(const dig::LVal& l) const {
  if (l.op != dig::LOp::Whole || l.isReal || l.obj == kNone32 || l.index != kNone32) return false;
  return img.objects[rep(l.obj)].width == l.width && canWrite(rep(l.obj));
}

bool Gen::canWrite(uint32_t o) const {
  const elab::Decl& d = img.objects[o];
  if (d.isAuto || (d.kind != elab::ObjKind::Var && !(fusing && d.kind == elab::ObjKind::Event)) || d.width > 64 ||
      d.count != 1 || img.objRt[o].slot == kNone32 || isDerived(o) || cycles->perLane[o] ||
      img.accessVarWatch.contains(o))
    return false;
  for (const dig::Plan::Sense* s = img.plan.senses.begin(o); s != img.plan.senses.end(o); ++s)
    if (s->target >= img.plan.groups.size() ? !fusing : s->target >= (img.plan.wide() ? 31u : 32u)) return false;
  for (const dig::Plan::Fan* f = img.plan.objFan.begin(o); f != img.plan.objFan.end(o); ++f)
    if (f->unit < img.plan.queuedUnits) return false;
  return img.plan.cellBase[o] == kNone32;
}

bool Gen::canDo(uint32_t code, uint32_t pc) {
  const dig::Instr& in = img.codes[code].ins[pc];
  switch (in.op) {
    case dig::SOp::Delay:
      return img.exprs[in.b].op == EOp::Const &&
             (img.plan.delays.on ||  // (settleExpress looks at the time)
              const_cast<dig::Kernel&>(img).delayOf(in.b, in.scope) >
                  reach());  // (what a cycle writes with `<= #d` is written in that time)
    case dig::SOp::Assign: return canWrite(img.lvals[in.a]) && canExpress(in.b);
    case dig::SOp::Show:
      return true;  // (nobody dumps while the threads are one function, or a loop has the kernels in it)
    case dig::SOp::Jump: return !(in.flags & 1);
    case dig::SOp::JumpIfNot: return canExpress(in.b);
    case dig::SOp::RepeatBegin: return canExpress(in.b);
    case dig::SOp::RepeatTest: return !clockHead(code, pc);
    case dig::SOp::Case: {
      if (!canExpress(in.a)) return false;
      for (uint32_t k = 0; k < img.extra[in.b]; k += 2)
        if (const uint32_t item = img.extra[in.b + 1 + k];
            !canExpress(item) || img.exprs[item].width != img.exprs[in.a].width)
          return false;
      return true;
    }
    case dig::SOp::SysTask: {
      uint64_t given;
      return canPrint(in, true, given);
    }
    default: return false;
  }
}

uint64_t Gen::reach() const {
  return img.plan.reach(cycles &&
                        std::ranges::any_of(cycles->comps, [](const CycleComponent& c) { return c.edges != nullptr; }));
}

std::vector<Gen::Express> Gen::findExpress(uint32_t code) {
  std::vector<Express> all;
  if (!cycles || !cycles->closed || fused) return all;
  bool thread = false;
  for (uint32_t i = 0; i < img.processes.size(); ++i)
    thread = thread || (img.processes[i].first == code && img.plan.mode[i] == dig::Plan::Mode::Thread);
  if (!thread) return all;
  const std::vector<dig::Instr>& ins = img.codes[code].ins;
  std::vector<std::pair<uint32_t, uint32_t>> loops;
  for (uint32_t pc = 0; pc < ins.size(); ++pc)
    if (ins[pc].op == dig::SOp::Jump && ins[pc].a <= pc) loops.emplace_back(ins[pc].a, pc);
  std::sort(loops.begin(), loops.end());
  for (auto [from, to] : loops) {
    if (!all.empty() && from <= all.back().last) {
      all.back().last = std::max(all.back().last, to);
      continue;
    }
    Express e;
    e.code = code, e.first = from, e.last = to;
    all.push_back(std::move(e));
  }
  if (img.plan.delays.on && std::ranges::any_of(cycles->comps, [](const CycleComponent& c) {
        return c.edges && c.check;  // (Kernel::settles)
      }))
    return {};
  const bool tell = std::getenv("VERA_DIG_STATS");
  std::erase_if(all, [&](Express& e) {
    uint32_t waits = 0, others = 0;
    std::set<uint32_t> written;
    for (uint32_t pc = e.first; pc <= e.last; ++pc) {
      if (!canDo(code, pc)) {
        ++others;
        if (tell)
          std::fprintf(stderr, "vera digital: loop %u..%u of body %u: statement %u (op %d) is left to the body\n",
                       e.first, e.last, code, pc, static_cast<int>(ins[pc].op));
        continue;
      }
      waits += ins[pc].op == dig::SOp::Delay;
      if (ins[pc].op == dig::SOp::Assign) {
        written.insert(rep(img.lvals[ins[pc].a].obj));
        eachSeed(ins[pc].b, [&](uint32_t o) { written.insert(o); });
      }
    }
    if (!waits || others > (e.last - e.first + 1) / 2) return true;
    std::set<uint32_t> read;
    for (const auto& u : cycles->uniformList) read.insert(u[1]);
    for (uint32_t o : written)
      if (img.plan.goesBy(o) || img.plan.toLogic(o) || read.count(o)) e.vars[o].input = e.inputs++, e.objs.push_back(o);
    for (uint32_t o : written) {
      if (!e.vars.count(o)) e.vars[o], e.objs.push_back(o);
      for (const dig::Plan::Sense* s = img.plan.senses.begin(o); s != img.plan.senses.end(o); ++s)
        e.fires |= 1u << s->target;
    }
    if (tell)
      std::fprintf(
          stderr,
          "vera digital: loop %u..%u of body %u: %u waits, %u statements left to the body, %u inputs, wakes %x\n",
          e.first, e.last, code, waits, others, e.inputs, e.fires);
    bool way = false;  // a head where it can be entered
    for (auto [from, to] : loops) way = way || (from >= e.first && to <= e.last && !clockHead(code, from));
    for (const CycleComponent& c : cycles->comps)
      for (uint32_t o : c.clockInputs)
        if (auto v = e.vars.find(o); v != e.vars.end() && v->second.input < 32) e.clockInputs |= 1u << v->second.input;
    for (const CycleComponent& c : cycles->comps)
      way = way && !(c.ordered & e.fires);  // (`pending` does not say who came first)
    return !way || e.inputs > 32 || !(e.fires || e.clockInputs);
  });
  return all;
}

LLVMValueRef Gen::slotOf(LLVMTypeRef ty, const char* name) {
  LLVMBuilderRef eb = LLVMCreateBuilderInContext(x.c);
  LLVMBasicBlockRef entry = LLVMGetEntryBasicBlock(fn);
  if (LLVMValueRef first = LLVMGetFirstInstruction(entry))
    LLVMPositionBuilderBefore(eb, first);
  else
    LLVMPositionBuilderAtEnd(eb, entry);
  LLVMValueRef v = LLVMBuildAlloca(eb, ty, name);
  LLVMDisposeBuilder(eb);
  return v;
}

void Gen::openExpress(Express& e) {
  const uint32_t n = fusing ? 0 : e.last - e.first + 1;
  e.bb.resize(n), e.out.assign(n, nullptr);
  for (uint32_t i = 0; i < n; ++i) e.bb[i] = block(std::format("x{}", e.first + i).c_str());
  e.e = slotOf(x.ptr, "loop"), e.state = slotOf(x.ptr, "tiles"), e.uniforms = slotOf(x.ptr, "uniforms"),
  e.until = slotOf(x.i64, "until");
  e.now = slotOf(x.i64, "now"), e.count = slotOf(x.i64, "cycles"), e.steps = slotOf(x.i64, "steps");
  e.looked = slotOf(x.i32, "looked");
  e.pending = slotOf(x.i32, "pending"), e.unsettled = slotOf(x.i32, "unsettled"),
  e.netFirst = slotOf(x.i32, "netfirst");
  for (auto& [o, v] : e.vars) {
    v.a = slotOf(x.i64, "a"), v.b = slotOf(x.i64, "b");
    if (v.input != kNone32) v.sa = slotOf(x.i64, "sa"), v.sb = slotOf(x.i64, "sb");
  }
  for (const CycleComponent& c : cycles->comps)
    e.viewed.push_back(slotOf(LLVMArrayType2(x.i32, c.views.size()), "viewed"));
}

void Gen::tryExpress(Express& e, uint32_t pc) {
  LLVMTypeRef params[] = {x.ptr, x.ptr, x.i32, x.i32};
  LLVMTypeRef ty = LLVMFunctionType(x.ptr, params, 4, 0);
  LLVMValueRef f = LLVMGetNamedFunction(x.mod, "vd_loop_enter");
  if (!f) f = LLVMAddFunction(x.mod, "vd_loop_enter", ty);
  std::vector<LLVMValueRef> ids;
  for (uint32_t o : e.objs) ids.push_back(x.ci32(o));
  LLVMValueRef args[] = {h, x.privateConstant(LLVMConstArray2(x.i32, ids.data(), ids.size()), ".written"),
                         x.ci32(e.inputs), x.ci32(static_cast<uint32_t>(ids.size()))};
  LLVMValueRef p = LLVMBuildCall2(B(), ty, f, args, 4, "loop");
  LLVMBasicBlockRef go = block("express"), stay = block("body");
  LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntEQ, p, LLVMConstNull(x.ptr), ""), stay, go);
  LLVMPositionBuilderAtEnd(B(), go);
  set(e.e, p);
  set(e.state, get(x.ptr, at(p, offsetof(dig::vd_loop, state))));
  set(e.uniforms, get(x.ptr, at(p, offsetof(dig::vd_loop, uniforms))));
  set(e.until, get(x.i64, at(p, offsetof(dig::vd_loop, until))));
  set(e.now, get(x.i64, at(p, offsetof(dig::vd_loop, now))));
  set(e.count, c64(0)), set(e.steps, c64(0));
  set(e.pending, get(x.i32, at(p, offsetof(dig::vd_loop, pending)))),
      set(e.unsettled, get(x.i32, at(p, offsetof(dig::vd_loop, unsettled))));
  set(e.netFirst, get(x.i32, at(p, offsetof(dig::vd_loop, netFirst)))), set(e.looked, x.ci32(1));
  for (auto& [o, v] : e.vars) {
    LLVMValueRef cell = cellOf(o), a = get(x.i64, cell), b = get(x.i64, at(cell, 8));
    set(v.a, a), set(v.b, b);
    if (!v.sa) continue;
    const size_t was = offsetof(dig::vd_loop, before) + 16 * size_t(v.input);
    set(v.sa, get(x.i64, at(p, was))), set(v.sb, get(x.i64, at(p, was + 8)));
  }
  forgetViews(e);
  LLVMBuildBr(B(), e.bb[pc - e.first]);
  LLVMPositionBuilderAtEnd(B(), stay);
}

void Gen::forgetViews(Express& e) {
  for (size_t c = 0; c < e.viewed.size(); ++c)
    LLVMBuildMemSet(B(), e.viewed[c], LLVMConstNull(x.i8), c64(4 * cycles->comps[c].views.size()), 4);
}

LLVMValueRef Gen::viewMark(LLVMValueRef marks, uint32_t view) {
  LLVMValueRef i = c64(view);
  return LLVMBuildInBoundsGEP2(B(), x.i32, marks, &i, 1, "");
}

// void(tile, uniforms, marks): of a `flow`, which has one tile.
LLVMValueRef Gen::lookFunction(uint32_t comp, uint32_t view) {
  LLVMValueRef& f = lookFns[{comp, view}];
  if (f) return f;
  const CycleComponent& c = cycles->comps[comp];
  std::vector<uint32_t> order;
  std::set<uint32_t> seen;
  auto put = [&](uint32_t v, auto&& self) -> void {
    if (!seen.insert(v).second) return;
    for (uint32_t before : c.needs[v]) self(before, self);
    order.push_back(v);
  };
  put(view, put);
  LLVMTypeRef params[] = {x.ptr, x.ptr, x.ptr}, ofView[] = {x.ptr, x.ptr, x.i64, x.i64, x.i32};
  f = LLVMAddFunction(x.mod, std::format("vd_look_{}_{}", comp, view).c_str(),
                      LLVMFunctionType(x.voidTy, params, 3, 0));
  LLVMSetLinkage(f, LLVMInternalLinkage);
  x.attr(f, LLVMAttributeFunctionIndex, "nounwind");
  const LLVMBasicBlockRef was = LLVMGetInsertBlock(B());
  LLVMPositionBuilderAtEnd(B(), LLVMAppendBasicBlockInContext(x.c, f, "entry"));
  for (uint32_t v : order) {
    LLVMBasicBlockRef run = LLVMAppendBasicBlockInContext(x.c, f, ""), have = LLVMAppendBasicBlockInContext(x.c, f, "");
    LLVMValueRef mark = viewMark(LLVMGetParam(f, 2), v);
    LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntEQ, get(x.i32, mark), x.ci32(0), ""), run, have);
    LLVMPositionBuilderAtEnd(B(), run);
    LLVMValueRef args[] = {LLVMGetParam(f, 0), LLVMGetParam(f, 1), c64(1), c64(1), x.ci32(0)};
    LLVMBuildCall2(B(), LLVMFunctionType(x.i64, ofView, 5, 0), c.views[v], args, 5, "");
    set(mark, x.ci32(1));
    LLVMBuildBr(B(), have);
    LLVMPositionBuilderAtEnd(B(), have);
  }
  LLVMBuildRetVoid(B());
  LLVMPositionBuilderAtEnd(B(), was);
  return f;
}

LLVMBasicBlockRef Gen::leaveAt(uint32_t pc, const std::vector<LLVMBasicBlockRef>& back) {
  Express& e = *xp;
  if (e.leave) return e.leave(pc);
  LLVMBasicBlockRef fresh = nullptr, &b = pc >= e.first && pc <= e.last ? e.out[pc - e.first] : fresh;
  if (b) return b;
  b = block("leave");
  LLVMBasicBlockRef here = LLVMGetInsertBlock(B());
  LLVMPositionBuilderAtEnd(B(), b);
  LLVMValueRef p = get(x.ptr, e.e);
  set(at(p, offsetof(dig::vd_loop, now)), get(x.i64, e.now));
  set(at(p, offsetof(dig::vd_loop, cycles)), get(x.i64, e.count));
  set(at(p, offsetof(dig::vd_loop, steps)), get(x.i64, e.steps));
  set(at(p, offsetof(dig::vd_loop, pending)), get(x.i32, e.pending));
  set(at(p, offsetof(dig::vd_loop, unsettled)), get(x.i32, e.unsettled));
  set(at(p, offsetof(dig::vd_loop, netFirst)), get(x.i32, e.netFirst));
  storeExpress(e);
  for (auto& [o, v] : e.vars)
    if (v.sa) {
      set(at(p, offsetof(dig::vd_loop, before) + 16 * size_t(v.input)), get(x.i64, v.sa));
      set(at(p, offsetof(dig::vd_loop, before) + 16 * size_t(v.input) + 8), get(x.i64, v.sb));
    }
  LLVMTypeRef ty = LLVMFunctionType(x.voidTy, &x.ptr, 1, 0);
  LLVMValueRef f = LLVMGetNamedFunction(x.mod, "vd_loop_leave");
  if (!f) f = LLVMAddFunction(x.mod, "vd_loop_leave", ty);
  LLVMBuildCall2(B(), ty, f, &h, 1, "");
  LLVMBuildBr(B(), back[pc]);
  LLVMPositionBuilderAtEnd(B(), here);
  return b;
}

void Gen::unless(LLVMValueRef good, uint32_t pc, const std::vector<LLVMBasicBlockRef>& back) {
  LLVMBasicBlockRef go = block("go"), leave = leaveAt(pc, back);
  LLVMBuildCondBr(B(), good, go, leave);
  LLVMPositionBuilderAtEnd(B(), go);
}

void Gen::writeExpress(uint32_t o, Val v, uint32_t vw, uint32_t pc, const std::vector<LLVMBasicBlockRef>* back) {
  Express& e = *xp;
  if (e.write) return e.write(o, v, vw);
  const Express::Var& var = e.vars.at(o);
  const uint32_t w = img.objects[o].width;
  if (vw > w) v = Val{And(v.a, c64(maskOf(w))), And(v.b, c64(maskOf(w)))};
  const dig::Plan::Sense *s = img.plan.senses.begin(o), *end = img.plan.senses.end(o);
  if (s != end) unless(eq0(And(v.b, c64(1))), pc, *back);
  LLVMValueRef oa = get(x.i64, var.a), ob = get(x.i64, var.b);
  LLVMValueRef changed = ne0(Or(Xor(oa, v.a), Xor(ob, v.b)));
  if (var.input != kNone32 && img.plan.names(o))
    unless(
        LLVMBuildNot(
            B(),
            LLVMBuildAnd(B(), changed,
                         ne0(LLVMBuildZExt(B(), LLVMBuildAnd(B(), get(x.i32, e.unsettled), x.ci32(1u << var.input), ""),
                                           x.i64, "")),
                         ""),
            ""),
        pc, *back);
  LLVMValueRef woken = nullptr;
  if (s != end) {
    uint32_t masks[3] = {0, 0, 0};
    for (; s != end; ++s) masks[s->edge] |= 1u << s->target;
    LLVMValueRef from = ne0(And(oa, c64(1))), to = ne0(And(v.a, c64(1)));
    woken = x.ci32(0);
    LLVMValueRef when[3] = {changed, LLVMBuildAnd(B(), LLVMBuildNot(B(), from, ""), to, ""),
                            LLVMBuildAnd(B(), from, LLVMBuildNot(B(), to, ""), "")};
    for (int i = 0; i < 3; ++i)
      if (masks[i]) woken = LLVMBuildOr(B(), woken, LLVMBuildSelect(B(), when[i], x.ci32(masks[i]), x.ci32(0), ""), "");
    LLVMValueRef p = get(x.i32, e.pending);
    uint32_t nets = 0;
    for (auto& [o1, v1] : e.vars)
      if (v1.input != kNone32 && img.plan.toLogic(o1)) nets |= 1u << v1.input;
    if (nets && !img.plan.late) {  // one group, then the logic, then another group: `netFirst` knows two orders only
      LLVMValueRef between =
          ne0(LLVMBuildZExt(B(), LLVMBuildAnd(B(), get(x.i32, e.unsettled), x.ci32(nets), ""), x.i64, ""));
      LLVMValueRef more = ne0(LLVMBuildZExt(B(), LLVMBuildAnd(B(), woken, LLVMBuildNot(B(), p, ""), ""), x.i64, ""));
      LLVMValueRef late = LLVMBuildAnd(B(), ne0(LLVMBuildZExt(B(), p, x.i64, "")),
                                       LLVMBuildICmp(B(), LLVMIntEQ, get(x.i32, e.netFirst), x.ci32(0), ""), "");
      unless(LLVMBuildNot(B(), LLVMBuildAnd(B(), LLVMBuildAnd(B(), between, more, ""), late, ""), ""), pc, *back);
    }
  }
  if (var.input != kNone32 && img.plan.toLogic(o)) {
    LLVMValueRef first =
        LLVMBuildAnd(B(), changed, LLVMBuildICmp(B(), LLVMIntEQ, get(x.i32, e.pending), x.ci32(0), ""), "");
    if (!img.plan.late)
      set(e.netFirst, LLVMBuildOr(B(), get(x.i32, e.netFirst), LLVMBuildZExt(B(), first, x.i32, ""), ""));
  }
  if (var.input != kNone32)
    set(e.unsettled, LLVMBuildOr(B(), get(x.i32, e.unsettled),
                                 LLVMBuildSelect(B(), changed, x.ci32(1u << var.input), x.ci32(0), ""), ""));
  if (woken) set(e.pending, LLVMBuildOr(B(), get(x.i32, e.pending), woken, ""));
  set(var.a, v.a), set(var.b, v.b);  // (vals: when the loop is left)
}

void Gen::takeInputs(Express& e, bool net, uint32_t which) {
  LLVMValueRef us = get(x.ptr, e.uniforms);
  for (uint32_t u = 0; u < cycles->uniformList.size(); ++u) {
    auto it = e.vars.find(cycles->uniformList[u][1]);
    if (it != e.vars.end() && (cycles->uniformList[u][3] != 0) == net && which >> it->second.input & 1)
      set(at(us, 8 * size_t(u)), get(x.i64, it->second.a));
  }
  set(e.looked, x.ci32(1));
}

void Gen::waitExpress(uint64_t ticks, uint32_t pc, const std::vector<LLVMBasicBlockRef>& back) {
  Express& e = *xp;
  ExpressStep step{*this, e};
  LLVMValueRef now = get(x.i64, e.now), moved = LLVMBuildOr(B(), step.pending(), get(x.i32, e.unsettled), "");
  LLVMValueRef good = LLVMBuildICmp(B(), LLVMIntULT, c64(ticks), LLVMBuildSub(B(), get(x.i64, e.until), now, ""), "");
  for (auto& [o, v] : e.vars)
    if (v.sa) good = LLVMBuildAnd(B(), good, eq0(get(x.i64, v.b)), "");
  unless(good, pc, back);
  if (img.plan.delays.on) {
    LLVMValueRef some = LLVMBuildOr(B(), get(x.i32, e.unsettled), step.pending(), "");
    if (ticks <= img.plan.delays.looks ||
        std::min(untilClock(e.code, pc + 1), UINT64_MAX - ticks) + ticks <= img.plan.delays.reach)
      unless(LLVMBuildNot(B(), step.nonzero(some), ""), pc, back);
    settleExpress(pc, back);
    set(e.now, LLVMBuildAdd(B(), now, c64(ticks), ""));
    set(e.steps, c64(0));
    return;
  }
  if (e.inputs) {
    LLVMValueRef us = get(x.i32, e.unsettled), none = LLVMBuildNot(B(), step.nonzero(step.pending()), "");
    LLVMValueRef before = LLVMBuildOr(B(), step.nonzero(get(x.i32, e.netFirst)), none,
                                      "");  // the logic settles before the groups that were woken run
    if (e.clockInputs)                      // else: a clock would move while they have run and not written yet
      unless(LLVMBuildOr(B(), before, LLVMBuildNot(B(), step.nonzero(step.both(us, x.ci32(e.clockInputs))), ""), ""),
             pc, back);
    step.when(step.nonzero(us), [&] { takeInputs(e, false); });
    step.when(step.both(step.nonzero(us), before), [&] { dig::logicSettles(step); });
  }
  LLVMValueRef p = step.pending();
  if (img.plan.apart & e.fires)  // (clashes: no two of them; the `ordered` ones are not here at all: findExpress)
    unless(step.oneOf(p, img.plan.apart), pc, back);
  step.when(step.nonzero(p), [&] {
    step.unlessStopped(p, pc, back);
    dig::cycleRuns(step);
  });
  if (e.inputs) step.when(step.nonzero(get(x.i32, e.unsettled)), [&] { dig::logicSettles(step); });
  if (dumps)
    step.when(step.nonzero(get(x.i32, at(get(x.ptr, e.e), offsetof(dig::vd_loop, dumps)))),
              [&] { showDump(e, moved); });
  set(e.now, LLVMBuildAdd(B(), now, c64(ticks), ""));
  set(e.steps, c64(0));
}

// The variables of the loop, to where the kernel has them.
void Gen::storeExpress(Express& e) {
  for (auto& [o, v] : e.vars) {
    LLVMValueRef cell = cellOf(o);
    set(cell, get(x.i64, v.a)), set(at(cell, 8), get(x.i64, v.b));
  }
}

void Gen::showDump(Express& e, LLVMValueRef moved) {
  storeExpress(e);
  LLVMTypeRef params[] = {x.ptr, x.i64, x.i32}, ty = LLVMFunctionType(x.voidTy, params, 3, 0);
  LLVMValueRef f = LLVMGetNamedFunction(x.mod, "vd_dump"), args[] = {h, get(x.i64, e.now), moved};
  if (!f) f = LLVMAddFunction(x.mod, "vd_dump", ty);
  LLVMBuildCall2(B(), ty, f, args, 3, "");
}

// The least time in which a thread that is at statement `pc` may move a clock of a design with delays, or do what cannot
// be told.
uint64_t Gen::untilClock(uint32_t code, uint32_t pc) const {
  const std::vector<dig::Instr>& ins = img.codes[code].ins;
  std::vector<uint64_t> at(ins.size(), UINT64_MAX);
  std::vector<uint32_t> todo;
  uint64_t least = UINT64_MAX;
  auto go = [&](uint32_t to, uint64_t when) {
    if (to < at.size() && when < std::min(at[to], least)) at[to] = when, todo.push_back(to);
  };
  go(pc, 0);
  while (!todo.empty()) {
    const uint32_t i = todo.back();
    const uint64_t now = at[i];
    todo.pop_back();
    const dig::Instr& in = ins[i];
    bool moves = false;
    switch (in.op) {
      case dig::SOp::Assign:
      case dig::SOp::AssignNB:
      case dig::SOp::Trigger:
        eachTarget(in.a, [&](uint32_t o) { moves = moves || (img.plan.delays.root[o] & dig::Plan::Delays::kClock); });
        break;
      case dig::SOp::SysTask: moves = !dig::prints(in); break;
      case dig::SOp::Jump: go(in.a, now); continue;
      case dig::SOp::JumpIfNot:
      case dig::SOp::RepeatTest: go(in.a, now); break;
      case dig::SOp::Case:
        for (uint32_t k = 0; k < img.extra[in.b]; k += 2) go(img.extra[in.b + 2 + k], now);
        go(in.c, now);
        continue;
      case dig::SOp::Delay: {
        const bool constant = img.exprs[in.b].op == EOp::Const || img.exprs[in.b].op == EOp::RealConst;
        go(i + 1, now + (constant ? const_cast<dig::Kernel&>(img).delayOf(in.b, in.scope) : 0));
        continue;
      }
      case dig::SOp::Fork:
        for (uint32_t k = 0; k < img.extra[in.a]; ++k) go(img.extra[in.a + 1 + k], now);
        go(in.b, now);
        continue;
      case dig::SOp::EndThread:  // (of a branch: the thread with the `fork` goes on)
        moves = std::ranges::any_of(ins, [](const dig::Instr& f) { return f.op == dig::SOp::Fork; });
        if (!moves) continue;
        break;
      case dig::SOp::WaitEvent:
      case dig::SOp::WaitCond:
      case dig::SOp::RepeatBegin:
      case dig::SOp::ScopeEnter:
      case dig::SOp::ScopeLeave:
      case dig::SOp::Show:
      case dig::SOp::Eval: break;
      default: moves = true;
    }
    if (moves)
      least = std::min(least, now);
    else
      go(i + 1, now);
  }
  return least;
}

uint32_t Gen::rootInputs(const Express& e, uint8_t is) const {
  uint32_t mask = 0;
  for (auto& [o, v] : e.vars)
    if (v.input != kNone32 && (img.plan.delays.root[o] & is)) mask |= 1u << v.input;
  return mask;
}

// Kernel::settledStep as code: the delays of the design are over before the thread goes on. The clock first, with the
// other inputs as they were; then those.
void Gen::settleExpress(uint32_t pc, const std::vector<LLVMBasicBlockRef>& back, LLVMValueRef runDirty) {
  using Delays = dig::Plan::Delays;
  Express& e = *xp;
  ExpressStep step{*this, e};
  LLVMValueRef changed = get(x.i32, e.unsettled), woken = step.pending();
  auto some = [&](LLVMValueRef v, uint32_t mask) {
    return step.nonzero(step.both(v, x.ci32(mask)));
  };
  const uint32_t clocks = rootInputs(e, Delays::kClock), overLogic = rootInputs(e, Delays::kOverLogic),
                 early = rootInputs(e, Delays::kEarly);
  if (std::popcount(clocks) > 1) unless(step.oneOf(changed, clocks), pc, back);
  if (img.plan.apart & e.fires) unless(step.oneOf(woken, img.plan.apart), pc, back);
  if (early) {
    LLVMValueRef logicFirst = LLVMBuildAnd(B(), step.nonzero(woken), step.nonzero(get(x.i32, e.netFirst)), "");
    LLVMValueRef late = LLVMBuildOr(B(), some(changed, overLogic), logicFirst, "");
    unless(LLVMBuildNot(B(), LLVMBuildAnd(B(), some(changed, early), late, ""), ""), pc, back);
  }
  if (!runDirty) {
    step.unlessStopped(woken, pc, back);
    step.when(step.nonzero(changed), [&] { takeInputs(e, false); });
  }
  if (overLogic)
    step.when(some(changed, overLogic), [&] {
      if (runDirty)  // what these read themselves is what it is now
        step.when(step.nonzero(get(x.i32, runDirty)), [&] {
          unless(LLVMBuildNot(B(), step.nonzero(woken), ""), pc, back);
          takeInputs(e, false);
          set(runDirty, x.ci32(0));
        });
      step.written = changed;
      takeInputs(e, true, clocks);
      step.fireOwnClocks(dig::kNets);
    });
  step.when(step.nonzero(step.pending()), [&] { step.runKernels(nullptr); });
  step.when(step.nonzero(changed), [&] {
    takeInputs(e, true);
    step.settle();
  });
}

void Gen::viewExpress(const CyclePlace& p, LLVMValueRef tile) {
  if (p.view == ~0u) return;
  const CycleComponent& c = cycles->comps[p.comp];
  LLVMValueRef marks = xp->viewed[p.comp], mark = viewMark(marks, p.view),
               number = LLVMBuildAdd(B(), tile, x.ci32(1), "");
  LLVMBasicBlockRef run = block("view"), have = block("viewed");
  LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntEQ, get(x.i32, mark), number, ""), have, run);
  LLVMPositionBuilderAtEnd(B(), run);
  LLVMTypeRef params[] = {x.ptr, x.ptr, x.i64, x.i64, x.i32};
  LLVMValueRef off =
      LLVMBuildAdd(B(), LLVMBuildMul(B(), LLVMBuildZExt(B(), tile, x.i64, ""), c64(c.tileBytes), ""), c64(c.at), "");
  LLVMValueRef args[] = {LLVMBuildGEP2(B(), x.i8, get(x.ptr, xp->state), &off, 1, ""), get(x.ptr, xp->uniforms), c64(1),
                         c64(1), x.ci32(0)};
  if (c.needs.empty() || c.needs[p.view].empty()) {
    LLVMBuildCall2(B(), LLVMFunctionType(x.i64, params, 5, 0), c.views[p.view], args, 5, "");
  } else {
    LLVMValueRef f = lookFunction(p.comp, p.view);
    args[2] = marks;
    LLVMBuildCall2(B(), LLVMGlobalGetValueType(f), f, args, 3, "");
  }
  set(mark, number);
  LLVMBuildBr(B(), have);
  LLVMPositionBuilderAtEnd(B(), have);
}

Val Gen::loadPlace(const CyclePlace& p, LLVMValueRef offset, LLVMValueRef shift) {
  auto one = [&](LLVMValueRef off) {
    LLVMTypeRef ty = p.bytes ? LLVMIntTypeInContext(x.c, p.bytes * 8) : x.i8;
    LLVMValueRef v = LLVMBuildLoad2(B(), ty, LLVMBuildGEP2(B(), x.i8, get(x.ptr, xp->state), &off, 1, ""), "");
    LLVMSetAlignment(v, 1);
    return And(LLVMBuildLShr(B(), LLVMBuildZExt(B(), v, x.i64, ""), shift, ""), c64(maskOf(p.width)));
  };
  return Val{one(offset), p.plane ? one(LLVMBuildAdd(B(), offset, c64(p.plane - p.offset), "")) : c64(0)};
}

Val Gen::readExpress(uint32_t o, uint32_t elem) {
  if (auto it = cycles->places.find({o, elem}); it != cycles->places.end()) {
    viewExpress(it->second, x.ci32(it->second.tile));
    return loadPlace(it->second, c64(it->second.offset), c64(it->second.shift));
  }
  const bool saved = std::exchange(settledReads, true);
  LLVMValueRef off = c64((size_t(img.objRt[o].slot) + elem) * sizeof(LogicVec) + planeOffset());
  LLVMValueRef cell =
      LLVMBuildGEP2(B(), x.i8, LLVMBuildLoad2(B(), x.ptr, hotField(offsetof(dig::vd_hot, vals)), "vals"), &off, 1, "");
  uint64_t driven = 0;
  LLVMValueRef a = c64(0), b = c64(0);
  for (uint32_t u : netUnits[o]) {
    if (!drives(u, o, elem)) continue;
    const dig::ContAssign& as = img.assigns[img.plan.units[u].id];
    Val v = ex(as.expr);
    uint32_t pos = img.lvals[as.lval].width;
    for (uint32_t d : as.drivers) {
      const dig::Driver& dr = img.drivers[d];
      pos -= dr.width;
      if (rep(dr.obj) != o || dr.elem != elem) continue;
      const uint64_t m = maskOf(dr.width);
      auto piece = [&](LLVMValueRef p) {
        return LLVMBuildShl(B(), And(pos ? LLVMBuildLShr(B(), p, c64(pos), "") : p, c64(m)),
                            c64(static_cast<uint64_t>(dr.lo)), "");
      };
      a = Or(a, piece(v.a)), b = Or(b, piece(v.b));
      driven |= m << dr.lo;
    }
  }
  settledReads = saved;
  if (const uint64_t rest = maskOf(img.objects[o].width) & ~driven) {  // what nobody drives stays as it is
    a = Or(a, And(get(x.i64, cell), c64(rest)));
    b = Or(b, And(get(x.i64, at(cell, 8)), c64(rest)));
  }
  return Val{a, b};
}

Val Gen::readExpress(uint32_t o, LLVMValueRef elem) {
  const uint32_t n = img.objects[o].count;
  if (apart.count(o)) {
    Val r = readExpress(o, uint32_t(0));
    for (uint32_t i = 1; i < n; ++i) {
      const Val one = readExpress(o, i);
      LLVMValueRef hit = LLVMBuildICmp(B(), LLVMIntEQ, elem, c64(i), "");
      r = Val{sel(hit, one.a, r.a), sel(hit, one.b, r.b)};
    }
    return r;
  }
  const CyclePlace& p0 = cycles->places.at({o, 0});
  std::vector<LLVMValueRef> offs, tiles, shifts;
  for (uint32_t i = 0; i < n; ++i) {
    const CyclePlace& p = cycles->places.at({o, i});
    offs.push_back(c64(p.offset)), tiles.push_back(x.ci32(p.tile)), shifts.push_back(LLVMConstInt(x.i8, p.shift, 0));
  }
  auto pick = [&](std::vector<LLVMValueRef>& v, LLVMTypeRef ty) {
    return LLVMBuildLoad2(
        B(), ty,
        LLVMBuildGEP2(B(), ty, x.privateConstant(LLVMConstArray2(ty, v.data(), v.size()), ".places"), &elem, 1, ""),
        "");
  };
  if (p0.view != ~0u) viewExpress(p0, pick(tiles, x.i32));
  return loadPlace(p0, pick(offs, x.i64), LLVMBuildZExt(B(), pick(shifts, x.i8), x.i64, ""));
}

}  // namespace vams::be::digital
