// Statements and bodies of a digital design as machine code (digital_code.h): writes, the state machine of a body with
// a block for each instruction, and the function of an expression that is evaluated by itself.
#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>

#include "digital_code.h"

namespace vams::be::digital {

LLVMValueRef Gen::cv(uint64_t v) const {
  if (!lanes) return c64(v);
  std::vector<LLVMValueRef> e(lanes, c64(v));
  return LLVMConstVector(e.data(), lanes);
}

LLVMValueRef Gen::at(LLVMValueRef base, size_t off) const {
  LLVMValueRef idx = c64(off);
  return LLVMBuildGEP2(B(), x.i8, base, &idx, 1, "");
}

LLVMValueRef Gen::relLoad(uint32_t index) {
  LLVMValueRef idx = c64(index);
  return LLVMBuildLoad2(B(), x.i32, LLVMBuildGEP2(B(), x.i32, tab, &idx, 1, ""), "");
}

LLVMValueRef Gen::idOf(const Canon::Names& m, size_t base, uint32_t id) {
  if (!rel) return x.ci32(id);
  const uint32_t* n = m.find(id);
  if (!n) {
    std::fprintf(stderr, "vamsc: internal error: digital codegen: an id outside the shared body's table\n");
    std::abort();
  }
  return relLoad(static_cast<uint32_t>(base + *n));
}

LLVMValueRef Gen::exprId(uint32_t e) {
  return idOf(rel ? rel->exprN : noIds, rel ? 2 * rel->objs.size() + rel->lvals.size() : 0, e);
}

LLVMValueRef Gen::scopeId(uint32_t sc) {
  return idOf(rel ? rel->scopeN : noIds, rel ? 2 * rel->objs.size() + rel->lvals.size() + rel->exprs.size() : 0, sc);
}

LLVMValueRef Gen::slotBytes(uint32_t o, size_t cell, size_t extra) {
  if (!rel) return c64(size_t(img.objRt[o].slot) * cell + extra);
  LLVMValueRef sl = LLVMBuildZExt(B(), idOf(rel->objN, 0, o), x.i64, "");
  return LLVMBuildAdd(B(), LLVMBuildMul(B(), sl, c64(cell), ""), c64(extra), "");
}

LLVMValueRef Gen::cellAt(LLVMValueRef base, uint32_t o, size_t cell, size_t extra) {
  LLVMValueRef off = slotBytes(o, cell, extra);
  return LLVMBuildGEP2(B(), x.i8, base, &off, 1, "");
}

bool Gen::directTarget(const dig::LVal& l) const {
  if (l.op != dig::LOp::Whole || l.isReal || l.obj == kNone32 || l.index != kNone32) return false;
  uint32_t o = rep(l.obj);
  const elab::Decl& d = img.objects[o];
  return !d.isAuto && d.kind == elab::ObjKind::Var && d.width <= 64 && d.width == l.width &&
         img.objRt[o].slot != kNone32 && (!derived || derived->empty() || !(*derived)[o]) &&
         !img.accessVarWatch.contains(
             o);  // Verilog-AMS 9.22.5: every write to it is a driver update (src/dig/driver_access.cpp)
}

bool Gen::quietPart(const dig::LVal& l, int64_t& lo) const {
  if ((l.op != dig::LOp::Bit && l.op != dig::LOp::Part) || l.isReal || l.obj == kNone32 || l.index != kNone32 ||
      !img.plan.quiet(rep(l.obj)))
    return false;
  const elab::Decl& d = img.objects[rep(l.obj)];
  if (d.isAuto || d.kind != elab::ObjKind::Var || d.width > 64 || img.objRt[rep(l.obj)].slot == kNone32 ||
      (derived && !derived->empty() && (*derived)[rep(l.obj)]))
    return false;
  lo = static_cast<int32_t>(l.a);
  if (l.op == dig::LOp::Bit) {
    const Expr& i = img.exprs[l.a];
    if (i.op != EOp::Const || i.width > 63 || img.consts[i.a].b()[0]) return false;
    int64_t v = static_cast<int64_t>(img.consts[i.a].a()[0]);
    if (i.isSigned() && v >> (i.width - 1) & 1) v -= int64_t(1) << i.width;
    lo = d.range.offset(v);
  }
  return lo >= 0 && lo + int64_t(l.width) <= int64_t(d.width);
}

void Gen::storePart(uint32_t o, uint32_t lo, uint32_t w, Val v) {
  LLVMValueRef cell = cellAt(LLVMBuildLoad2(B(), x.ptr, hotField(offsetof(dig::vd_hot, vals)), "vals"), o,
                             sizeof(LogicVec), planeOffset());
  auto put = [&](LLVMValueRef p, LLVMValueRef bits) {
    LLVMValueRef was = LLVMBuildLoad2(B(), x.i64, p, "");
    LLVMBuildStore(B(),
                   Or(And(was, c64(~(maskOf(w) << lo))), LLVMBuildShl(B(), And(bits, c64(maskOf(w))), c64(lo), "")), p);
  };
  put(cell, v.a), put(at(cell, 8), v.b);
}

void Gen::storeWhole(const dig::LVal& l, Val v, uint32_t vw, uint32_t lval) {
  uint32_t o = rep(l.obj), w = l.width;
  if (vw > w) v = Val{And(v.a, c64(maskOf(w))), And(v.b, c64(maskOf(w)))};
  if (img.plan.quiet(o)) {
    LLVMValueRef cell = cellAt(LLVMBuildLoad2(B(), x.ptr, hotField(offsetof(dig::vd_hot, vals)), "vals"), o,
                               sizeof(LogicVec), planeOffset());
    LLVMBuildStore(B(), v.a, cell);
    LLVMBuildStore(B(), v.b, at(cell, 8));
    return;
  }
  LLVMBasicBlockRef held = block("held"), fast = block("fast"), write = block("write"), done = block("written");
  LLVMValueRef hArgs[] = {h};
  LLVMValueRef any = LLVMBuildCall2(B(), overridesTy, overridesFn, hArgs, 1, "");
  LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntNE, any, x.ci32(0), ""), held, fast);
  LLVMPositionBuilderAtEnd(B(), held);
  LLVMValueRef args[] = {h, lvalId(lval), v.a, v.b, x.ci32(vw > w ? w : vw)};
  LLVMBuildCall2(B(), assignBitsTy, assignBitsFn, args, 5, "");
  LLVMBuildBr(B(), done);
  LLVMPositionBuilderAtEnd(B(), fast);
  LLVMValueRef vals = LLVMBuildLoad2(B(), x.ptr, hotField(offsetof(dig::vd_hot, vals)), "vals");
  LLVMValueRef cell = cellAt(vals, o, sizeof(LogicVec), planeOffset());
  LLVMValueRef ca = LLVMBuildLoad2(B(), x.i64, cell, ""), cb = LLVMBuildLoad2(B(), x.i64, at(cell, 8), "");
  LLVMValueRef same = And(LLVMBuildICmp(B(), LLVMIntEQ, ca, v.a, ""), LLVMBuildICmp(B(), LLVMIntEQ, cb, v.b, ""));
  LLVMBuildCondBr(B(), same, done, write);
  LLVMPositionBuilderAtEnd(B(), write);
  LLVMBuildStore(B(), v.a, cell);
  LLVMBuildStore(B(), v.b, at(cell, 8));
  LLVMValueRef cArgs[] = {h, objId(o)};
  LLVMBuildCall2(B(), changedTy, changedFn, cArgs, 2, "");
  LLVMBuildBr(B(), done);
  LLVMPositionBuilderAtEnd(B(), done);
}

LLVMValueRef Gen::caseHit(uint8_t kind, Val s, Val v) {
  if (kind == 0) return And(LLVMBuildICmp(B(), LLVMIntEQ, s.a, v.a, ""), LLVMBuildICmp(B(), LLVMIntEQ, s.b, v.b, ""));
  LLVMValueRef dont = kind == 2 ? Or(s.b, v.b) : Or(And(Not(s.a), s.b), And(Not(v.a), v.b));
  return eq0(And(Or(Xor(s.a, v.a), Xor(s.b, v.b)), Not(dont)));
}

void Gen::count() {
  if (xp) return;
  LLVMValueRef p = hotField(offsetof(dig::vd_hot, statements));
  LLVMBuildStore(B(), LLVMBuildAdd(B(), LLVMBuildLoad2(B(), x.i64, p, ""), c64(1), ""), p);
}

void Gen::setScope(uint32_t scope) {
  if (xp) return;
  LLVMBuildStore(B(), scopeId(scope), hotField(offsetof(dig::vd_hot, curScope)));
}

LLVMValueRef Gen::overBudget() {
  LLVMValueRef s = LLVMBuildLoad2(B(), x.i64, hotField(offsetof(dig::vd_hot, statements)), "");
  LLVMValueRef b = LLVMBuildLoad2(B(), x.i64, hotField(offsetof(dig::vd_hot, stepBudget)), "");
  return LLVMBuildICmp(B(), LLVMIntUGT, s, b, "");
}

void Gen::cont(uint32_t pc, LLVMBasicBlockRef target, bool checkFinished, bool back) {
  if (xp) {  // nothing it does ends the run; a loop that never waits goes back to the body, which counts
    if (pc <= xp->at) {
      LLVMValueRef s = LLVMBuildAdd(B(), get(x.i64, xp->steps), c64(xp->at - pc + 1), "");
      set(xp->steps, s);
      LLVMBasicBlockRef go = block("again");
      LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntULT, s, c64(100000), ""), go, leaveAt(pc, *xpBack));
      LLVMPositionBuilderAtEnd(B(), go);
    }
    LLVMBuildBr(B(), target);
    return;
  }
  if (checkFinished) {
    LLVMValueRef f = LLVMBuildLoad2(B(), x.i8, hotField(offsetof(dig::vd_hot, finished)), "");
    LLVMBasicBlockRef stop = block("stop"), go = block("go");
    LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntNE, f, LLVMConstInt(x.i8, 0, 0), ""), stop, go);
    LLVMPositionBuilderAtEnd(B(), stop);
    storePc(pc);
    ret(0);
    LLVMPositionBuilderAtEnd(B(), go);
  }
  if (!back) {  // (no runaway without a way back)
    LLVMBuildBr(B(), target);
    return;
  }
  LLVMBasicBlockRef spent = block("spent");
  LLVMBuildCondBr(B(), overBudget(), spent, target);
  LLVMPositionBuilderAtEnd(B(), spent);
  storePc(pc);
  ret(2);
}

bool Gen::mayFinish(uint32_t id) const {
  bool some = false;
  dig::eachRead(
      img, id, [](uint32_t, uint32_t) {},
      [&](const Expr& e) { some = some || e.op == EOp::Call || e.op == EOp::SysCall || e.op == EOp::Mod; });
  return some;
}

bool Gen::canPrint(const dig::Instr& in, bool inLoop, uint64_t& given) {
  using elab::Sys;
  const Sys task = static_cast<Sys>(in.a);
  const bool file = task >= Sys::Fdisplay && task <= Sys::Fwriteh;
  const uint32_t n = img.extra[in.b];
  given = 0;
  if ((in.a & elab::kUserSys) || rel || n > 64 || (!file && !(task >= Sys::Display && task <= Sys::Writeh)))
    return false;
  for (uint32_t i = 0; i < n; ++i) {
    const uint32_t id = img.extra[in.b + 1 + i];
    const Expr& e = img.exprs[id];
    if (e.op == EOp::Empty || e.op == EOp::Scope || e.op == EOp::Const) continue;
    bool pure = true, reads = false;  // it calls nothing but the clock; it looks at a variable
    dig::eachRead(
        img, id, [&](uint32_t, uint32_t) { reads = true; },
        [&](const Expr& c) {
          const Sys f = static_cast<Sys>(c.a);
          pure = pure && c.op == EOp::SysCall &&
                 (f == Sys::Time || f == Sys::Stime || f == Sys::Realtime || f == Sys::Signed || f == Sys::Unsigned);
        });
    if (!e.isReal() && !(e.flags & elab::EF_StrId) && narrow(id) && (inLoop ? pure && canExpress(id) : compiled(id)))
      given |= uint64_t(1) << i;
    else if (!pure || (reads && inLoop))
      return false;
  }
  return true;
}

void Gen::print(uint32_t code, uint32_t pc, uint64_t given) {
  const dig::Instr& in = img.codes[code].ins[pc];
  LLVMValueRef values = LLVMConstNull(x.ptr);
  if (given) values = slotOf(LLVMArrayType2(x.i64, 2 * static_cast<uint64_t>(std::popcount(given))), "shown");
  size_t to = 0;
  for (uint32_t i = 0; i < img.extra[in.b]; ++i) {
    if (!(given >> i & 1)) continue;
    const Val v = ex(img.extra[in.b + 1 + i]);
    set(at(values, to), v.a), set(at(values, to + 8), v.b);
    to += 16;
  }
  LLVMValueRef args[] = {h, x.ci32(code), x.ci32(pc), c64(given), values, xp ? get(x.i64, xp->now) : nullptr};
  if (xp)
    LLVMBuildCall2(B(), showAtTy, showAtFn, args, 6, "");
  else
    LLVMBuildCall2(B(), showTy, showFn, args, 5, "");
}

bool Gen::clockHead(uint32_t code, uint32_t pc) const {
  if (clocks)
    for (const dig::Plan::Clock& c : img.plan.clocks)
      if (c.code == code && c.head == pc) return true;
  return false;
}

LLVMValueRef Gen::body(uint32_t k, const Canon* shared) {
  const dig::Code& code = img.codes[k];
  LLVMTypeRef params[] = {x.ptr, x.ptr};
  fn = LLVMAddFunction(x.mod, std::format("vd_code_{}{}", shared ? "shared_" : "", k).c_str(),
                       LLVMFunctionType(x.i32, params, 2, 0));
  LLVMSetLinkage(fn, LLVMInternalLinkage);
  x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
  h = LLVMGetParam(fn, 0);
  th = LLVMGetParam(fn, 1);
  LLVMBasicBlockRef entry = block("entry"), dispatch = block("dispatch"), end = block("end");
  LLVMPositionBuilderAtEnd(B(), entry);
  // The code this thread runs (a shared body serves several): its table, and what a step compares.
  LLVMValueRef codeId = LLVMBuildLoad2(B(), x.i32, at(th, offsetof(dig::Thread, code)), "code");
  rel = shared;
  tab = nullptr;
  if (shared) {
    LLVMValueRef ci = LLVMBuildZExt(B(), codeId, x.i64, "");
    LLVMValueRef off = LLVMBuildLoad2(B(), x.i32, LLVMBuildGEP2(B(), x.i32, relCode, &ci, 1, ""), "");
    LLVMValueRef o64 = LLVMBuildZExt(B(), off, x.i64, "");
    tab = LLVMBuildGEP2(B(), x.i32, relData, &o64, 1, "tab");
  }
  LLVMBuildBr(B(), dispatch);
  inBody = true;
  size_t n = code.ins.size();
  std::vector<LLVMBasicBlockRef> bb(n);
  for (size_t i = 0; i < n; ++i) bb[i] = block(std::format("i{}", i).c_str());
  // The loops with the kernels in them: written after the body, statement by statement, by the
  // same code. `inner[pc]`: where they come back to (past the way in, which is at a loop's head).
  std::vector<Express> express;
  if (!shared) express = findExpress(k);
  std::vector<LLVMBasicBlockRef> inner = bb;
  inner.push_back(end);
  auto expressAt = [&](uint32_t pc) -> Express* {
    for (Express& e : express)
      if (pc >= e.first && pc <= e.last) return &e;
    return nullptr;
  };
  auto target = [&](uint32_t pc) {
    if (xp) return pc >= xp->first && pc <= xp->last ? xp->bb[pc - xp->first] : leaveAt(pc, inner);
    return pc < n ? bb[pc] : end;
  };
  LLVMPositionBuilderAtEnd(B(), dispatch);
  LLVMValueRef pc = LLVMBuildLoad2(B(), x.i32, at(th, offsetof(dig::Thread, pc)), "pc");
  // Where it can come in: at its start, and where something stopped it or did a statement for it. (Every statement as
  // a place to come in keeps LLVM from taking any two together.) Elsewhere the interpreter goes on until it is at
  // one.
  LLVMBasicBlockRef between = block("between");
  LLVMValueRef sw = LLVMBuildSwitch(B(), pc, between, 16);
  std::vector<uint8_t> comesIn(n + 1, 0);
  auto comeIn = [&](uint32_t i) {
    if (i < n && !std::exchange(comesIn[i], 1)) LLVMAddCase(sw, x.ci32(i), bb[i]);
  };
  comeIn(0), comeIn(1);
  if (auto it = comesBack.find(k); it != comesBack.end())
    for (uint32_t i : it->second) comeIn(i);
  LLVMPositionBuilderAtEnd(B(), between);
  LLVMBasicBlockRef past = block("strange");
  LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntUGE, pc, x.ci32(static_cast<uint32_t>(n)), ""), end, past);
  LLVMPositionBuilderAtEnd(B(), end);  // past the last instruction: the body is done (Sim::step)
  LLVMValueRef dargs[] = {h, th};
  LLVMBuildCall2(B(), doneTy, doneFn, dargs, 2, "");
  ret(0);

  auto stepNow = [&] {  // ... at the thread's pc, and on from where that leaves it
    LLVMValueRef args[] = {h, th};
    LLVMValueRef r = LLVMBuildCall2(B(), stepTy, stepFn, args, 2, "");
    LLVMBasicBlockRef stopped = block("stopped"), went = block("went"), spent = block("spent"), same = block("same"),
                      other = block("other");
    LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntEQ, r, x.ci32(0), ""), stopped, went);
    LLVMPositionBuilderAtEnd(B(), stopped);
    ret(0);
    LLVMPositionBuilderAtEnd(B(), went);
    LLVMBuildCondBr(B(), overBudget(), spent, same);
    LLVMPositionBuilderAtEnd(B(), spent);
    ret(2);
    LLVMPositionBuilderAtEnd(B(), same);
    LLVMValueRef codeNow = LLVMBuildLoad2(B(), x.i32, at(th, offsetof(dig::Thread, code)), "");
    LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntEQ, codeNow, codeId, ""), dispatch, other);
    LLVMPositionBuilderAtEnd(B(), other);
    ret(1);
  };
  LLVMPositionBuilderAtEnd(B(), past);
  stepNow();
  // The kernel's interpreter takes the instruction at pc i (Sim::step).
  auto stepAt = [&](uint32_t i, bool counted = true) {
    if (counted) {
      ++steppedInstrs;
      ++steppedOps[static_cast<size_t>(code.ins[i].op)];
    }
    const dig::Instr& in = code.ins[i];
    comeIn(i + 1);
    if (in.op == dig::SOp::Jump || in.op == dig::SOp::JumpIfNot || in.op == dig::SOp::RepeatTest) comeIn(in.a);
    if (in.op == dig::SOp::Fork || in.op == dig::SOp::ScopeEnter) comeIn(in.b);
    if (in.op == dig::SOp::Case) {
      comeIn(in.c);
      for (uint32_t j = 0; j < img.extra[in.b]; j += 2) comeIn(img.extra[in.b + 2 + j]);
    }
    storePc(i);
    stepNow();
  };
  std::vector<uint8_t> head(n, 0);
  for (uint32_t i = 0; i < n; ++i)
    if (code.ins[i].op == dig::SOp::Jump && code.ins[i].a <= i) head[code.ins[i].a] = 1;
  for (Express& e : express) openExpress(e);
  std::vector<std::pair<Express*, uint32_t>> todo;
  for (uint32_t i = 0; i < n; ++i) todo.emplace_back(nullptr, i);
  for (Express& e : express)
    for (uint32_t i = e.first; i <= e.last; ++i) todo.emplace_back(&e, i);
  struct Done {
    Gen& g;
    ~Done() { g.xp = nullptr, g.xpBack = nullptr; }
  } doneExpress{*this};
  for (auto [express1, i] : todo) {
    const dig::Instr& in = code.ins[i];
    xp = express1, xpBack = &inner;
    LLVMPositionBuilderAtEnd(B(), xp ? xp->bb[i - xp->first] : bb[i]);
    if (xp) {
      xp->at = i;
      if (!canDo(k, i)) {
        LLVMBuildBr(B(), leaveAt(i, inner));
        continue;
      }
      if (in.op == dig::SOp::Delay) {
        waitExpress(const_cast<dig::Kernel&>(img).delayOf(in.b, in.scope), i, inner);
        LLVMBuildBr(B(), target(i + 1));
        continue;
      }
      if (in.op == dig::SOp::Assign) {
        eachSeed(in.b, [&](uint32_t o) { unless(eq0(get(x.i64, xp->vars.at(o).b)), i, inner); });
        writeExpress(rep(img.lvals[in.a].obj), ex(in.b), img.exprs[in.b].width, i, &inner);
        LLVMBuildBr(B(), target(i + 1));
        continue;
      }
    } else if (head[i]) {
      if (Express* e = expressAt(i); e && !clockHead(k, i)) {
        tryExpress(*e, i);
        inner[i] = LLVMGetInsertBlock(B());
      }
    }
    if (i == 0 && staticCode[k]) {
      storePc(0);
      ret(0);
      continue;
    }
    if (std::ranges::contains(code.starts, i,
                              &std::pair<uint32_t, uint32_t>::first)) {  // with VPI applications: a statement, which
                                                                         // a cbStmt may ask for
      LLVMValueRef told = LLVMBuildLoad2(B(), x.i8, hotField(offsetof(dig::vd_hot, stepping)), "");
      LLVMBasicBlockRef interpreted = block("interpreted"), go = block("go");
      LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntNE, told, LLVMConstInt(x.i8, 0, 0), ""), interpreted, go);
      LLVMPositionBuilderAtEnd(B(), interpreted);
      storePc(i);
      ret(1);
      LLVMPositionBuilderAtEnd(B(), go);
    }
    if (clockHead(k, i)) {
      comeIn(i);
      storePc(i);
      LLVMValueRef args[] = {h, th};
      LLVMValueRef r = LLVMBuildCall2(B(), windowTy, windowFn, args, 2, "");
      LLVMBasicBlockRef slept = block("slept"), awake = block("awake");
      LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntNE, r, x.ci32(0), ""), slept, awake);
      LLVMPositionBuilderAtEnd(B(), slept);
      ret(0);
      LLVMPositionBuilderAtEnd(B(), awake);
    }
    switch (in.op) {
      case dig::SOp::Delay: {
        const Expr& d = img.exprs[in.b];
        comeIn(i + 1);
        bool real = d.isReal() && realCompiled(in.b), vec = !d.isReal() && narrow(in.b) && compiled(in.b);
        if (!real && !vec) break;
        // A delay in a function body is an error the kernel reports.
        LLVMBasicBlockRef inFn = block("infunction"), go = block("delay");
        LLVMValueRef tid = LLVMBuildLoad2(B(), x.i32, at(th, offsetof(dig::Thread, tid)), "");
        LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntEQ, tid, x.ci32(kNone32), ""), inFn, go);
        LLVMPositionBuilderAtEnd(B(), inFn);
        stepAt(i, false);
        LLVMPositionBuilderAtEnd(B(), go);
        count();
        setScope(in.scope);
        if (d.op == EOp::Const && !shared) {  // a number of ticks known here
          LLVMValueRef args[] = {h, th, c64(const_cast<dig::Kernel&>(img).delayOf(in.b, in.scope)), x.ci32(i + 1)};
          LLVMValueRef r = LLVMBuildCall2(B(), waitTy, waitFn, args, 4, "");
          LLVMBasicBlockRef slept = block("slept");
          LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntNE, r, x.ci32(0), ""), target(i + 1), slept);
          LLVMPositionBuilderAtEnd(B(), slept);
          ret(0);
          ++compiledInstrs;
          continue;
        }
        if (real) {  // Kernel::delayOf, from the value
          LLVMValueRef args[] = {h, th, rex(in.b), scopeId(in.scope), x.ci32(i + 1)};
          LLVMBuildCall2(B(), delayRealTy, delayRealFn, args, 5, "");
        } else {
          Val v = ex(in.b);
          LLVMValueRef args[] = {
              h, th, v.a, v.b, x.ci32(d.width), x.ci32(d.isSigned() ? 1 : 0), scopeId(in.scope), x.ci32(i + 1)};
          LLVMBuildCall2(B(), delayTy, delayFn, args, 8, "");
        }
        ret(0);
        ++compiledInstrs;
        continue;
      }
      case dig::SOp::AssignNB: {
        const Expr& v = img.exprs[in.b];
        uint64_t ticks = 0;
        if (in.c != kNone32) {  // a delay that is known here
          const uint32_t d = img.extra[in.c + 2];
          if (img.extra[in.c + 1] != 1 || img.exprs[d].op != EOp::Const || shared || v.isReal()) break;
          ticks = const_cast<dig::Kernel&>(img).delayOf(d, in.scope);
        }
        if (v.isReal() ? !realCompiled(in.b) : !(narrow(in.b) && compiled(in.b))) break;
        count();
        setScope(in.scope);
        if (v.isReal()) {
          LLVMValueRef args[] = {h, lvalId(in.a), rex(in.b)};
          LLVMBuildCall2(B(), nbaRealTy, nbaRealFn, args, 3, "");
        } else {
          Val val = ex(in.b);
          LLVMValueRef args[] = {h,         lvalId(in.a), val.a, val.b, x.ci32(v.width), x.ci32(v.isSigned() ? 1 : 0),
                                 c64(ticks)};
          LLVMBuildCall2(B(), nbaBitsTy, nbaBitsFn, args, 7, "");
        }
        cont(i + 1, target(i + 1), false, false);
        ++compiledInstrs;
        continue;
      }
      case dig::SOp::Jump:
        if (in.flags & 1) break;
        count();
        cont(in.a, target(in.a), false, in.a <= i);
        ++compiledInstrs;
        continue;
      case dig::SOp::RepeatBegin: {
        if (!narrow(in.b) || !compiled(in.b)) break;
        count();
        setScope(in.scope);
        Val v = ex(in.b);
        LLVMTypeRef params2[] = {x.ptr, x.ptr, x.i64, x.i64}, ty = LLVMFunctionType(x.voidTy, params2, 4, 0);
        LLVMValueRef f = LLVMGetNamedFunction(x.mod, "vd_repeat_begin");
        if (!f) f = LLVMAddFunction(x.mod, "vd_repeat_begin", ty);
        LLVMValueRef n = v.a;
        if (img.exprs[in.b].isSigned())
          n = sext(v.a, img.exprs[in.b].width);
        else if (img.exprs[in.b].width == 64)
          n = sel(LLVMBuildICmp(B(), LLVMIntSLT, n, c64(0), ""), c64(INT64_MAX), n);  // as evalInt
        LLVMValueRef args[] = {h, th, n, v.b};
        LLVMBuildCall2(B(), ty, f, args, 4, "");
        cont(i + 1, target(i + 1), false, false);
        ++compiledInstrs;
        continue;
      }
      case dig::SOp::RepeatTest: {
        count();
        setScope(in.scope);
        LLVMValueRef args[] = {h, th};
        LLVMValueRef more =
            LLVMBuildICmp(B(), LLVMIntNE, LLVMBuildCall2(B(), repeatTy, repeatFn, args, 2, ""), x.ci32(0), "");
        LLVMBasicBlockRef t = block("turn"), f = block("leave");
        LLVMBuildCondBr(B(), more, t, f);
        LLVMPositionBuilderAtEnd(B(), t);
        cont(i + 1, target(i + 1), false, false);
        LLVMPositionBuilderAtEnd(B(), f);
        cont(in.a, target(in.a), false, in.a <= i);
        ++compiledInstrs;
        continue;
      }
      case dig::SOp::JumpIfNot: {
        count();
        setScope(in.scope);
        LLVMValueRef c = cond(in.b);
        LLVMBasicBlockRef t = block("then"), f = block("else");
        LLVMBuildCondBr(B(), c, t, f);
        LLVMPositionBuilderAtEnd(B(), t);
        cont(i + 1, target(i + 1), mayFinish(in.b), false);
        LLVMPositionBuilderAtEnd(B(), f);
        cont(in.a, target(in.a), mayFinish(in.b), in.a <= i);
        ++compiledInstrs;
        continue;
      }
      case dig::SOp::Show:
      case dig::SOp::Assign: {
        count();
        setScope(in.scope);
        const dig::LVal& l = img.lvals[in.a];
        if (int64_t lo; quietPart(l, lo) && narrow(in.b)) {
          storePart(rep(l.obj), static_cast<uint32_t>(lo), l.width, ex(in.b));
        } else if (directTarget(l) && narrow(in.b)) {
          storeWhole(l, ex(in.b), img.exprs[in.b].width, in.a);
        } else if (!l.isReal && narrow(in.b)) {
          Val v = ex(in.b);
          LLVMValueRef args[] = {h, lvalId(in.a), v.a, v.b, x.ci32(img.exprs[in.b].width)};
          LLVMBuildCall2(B(), assignBitsTy, assignBitsFn, args, 5, "");
        } else {
          LLVMValueRef args[] = {h, lvalId(in.a), exprId(in.b)};
          LLVMBuildCall2(B(), assignExprTy, assignExprFn, args, 3, "");
        }
        cont(i + 1, target(i + 1),
             mayFinish(in.b) || l.isReal || !narrow(in.b) || (l.op == dig::LOp::Concat) || (l.index != kNone32) ||
                 ((l.op == dig::LOp::Bit || l.op == dig::LOp::IdxPart) && mayFinish(l.a)),
             false);
        ++compiledInstrs;
        continue;
      }
      case dig::SOp::SysTask: {
        uint64_t given;
        if (!canPrint(in, xp != nullptr, given)) break;
        count();
        setScope(in.scope);
        print(k, i, given);
        bool stops = false;
        for (uint32_t a = 0; a < img.extra[in.b]; ++a)
          stops = stops || (given >> a & 1 && mayFinish(img.extra[in.b + 1 + a]));
        cont(i + 1, target(i + 1), stops, false);
        ++compiledInstrs;
        continue;
      }
      case dig::SOp::Case: {
        if (!narrow(in.a) || !compiled(in.a)) break;
        uint32_t nItems = img.extra[in.b];
        bool all = true;
        for (uint32_t k = 0; k < nItems; k += 2)
          all = all && narrow(img.extra[in.b + 1 + k]) && compiled(img.extra[in.b + 1 + k]) &&
                img.exprs[img.extra[in.b + 1 + k]].width == img.exprs[in.a].width;
        if (!all) break;
        count();
        setScope(in.scope);
        Val sv = ex(in.a);
        for (uint32_t k = 0; k < nItems; k += 2) {
          Val iv = ex(img.extra[in.b + 1 + k]);
          LLVMValueRef match = caseHit(in.flags, sv, iv);
          uint32_t tpc = img.extra[in.b + 2 + k];
          LLVMBasicBlockRef hit = block("hit"), next = block("next");
          LLVMBuildCondBr(B(), match, hit, next);
          LLVMPositionBuilderAtEnd(B(), hit);
          cont(tpc, target(tpc), true, tpc <= i);
          LLVMPositionBuilderAtEnd(B(), next);
        }
        cont(in.c, target(in.c), true, in.c <= i);
        ++compiledInstrs;
        continue;
      }
      default: break;
    }
    stepAt(i);
  }
  ++compiledCodes;
  rel = nullptr;
  inBody = false;
  return fn;
}

LLVMValueRef Gen::exprFn(uint32_t id, const Canon* shared) {
  LLVMTypeRef params[] = {x.ptr, x.ptr};
  fn = LLVMAddFunction(x.mod, std::format("vd_x_{}{}", shared ? "shared_" : "", id).c_str(),
                       LLVMFunctionType(x.voidTy, params, 2, 0));
  LLVMSetLinkage(fn, LLVMInternalLinkage);
  x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
  h = LLVMGetParam(fn, 0);
  th = nullptr;
  LLVMValueRef out = LLVMGetParam(fn, 1);
  LLVMPositionBuilderAtEnd(B(), block("entry"));
  rel = shared;
  tab = nullptr;
  if (shared) {  // the expression the kernel calls it for: vd_hot::xid
    LLVMValueRef xi =
        LLVMBuildZExt(B(), LLVMBuildLoad2(B(), x.i32, hotField(offsetof(dig::vd_hot, xid)), "xid"), x.i64, "");
    LLVMValueRef off = LLVMBuildLoad2(B(), x.i32, LLVMBuildGEP2(B(), x.i32, relExpr, &xi, 1, ""), "");
    LLVMValueRef o64 = LLVMBuildZExt(B(), off, x.i64, "");
    tab = LLVMBuildGEP2(B(), x.i32, relData, &o64, 1, "tab");
  }
  Val v = ex(id);
  rel = nullptr;
  LLVMBuildStore(B(), v.a, out);
  LLVMBuildStore(B(), v.b, at(out, 8));
  LLVMBuildRetVoid(B());
  ++compiledExprs;
  return fn;
}

}  // namespace vams::be::digital
