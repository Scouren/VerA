// The statements of a component's program (digital_flow_body.h): where the logic that they read is evaluated, writes,
// `case` tables, a body, and a process as a function.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <numeric>

#include "digital_flow_body.h"

namespace vams::be::cyc {

void FlowBody::unit(uint32_t u) {
  if (evaluated.count(u)) return;
  if (auto it = wires.find(u);
      it != wires.end() && (!making.count(u) || evaluating.count(u))) {  // somebody else has (or it reads what it was)
    reads.wires.insert(u);
    const std::vector<Driver> all = given(u);
    for (size_t i = 0; i < all.size(); ++i) {
      const Driver& r = all[i];
      nets[Ref{k.rep(r.obj), r.elem}].push_back(
          Seg{static_cast<uint32_t>(r.lo),
              V{loadCell(bytePtr(st, it->second[i]), r.width),
                slow ? loadCell(bytePtr(st, it->second[i] + wirePlanes), r.width) : nullptr, r.width,
                checked ? nonzero(loadCell(bytePtr(st, it->second[i] + wirePlanes), r.width)) : nullptr,
                !slow && r.width > kWideV ? bytePtr(st, it->second[i]) : nullptr}});
    }
    evaluated.insert(u);
    return;
  }
  if (!evaluating.insert(u).second) throw Refuse{"a loop of combinational logic", kNone32, true};
  Body mine, *outer = body;
  mine.where = InNet;
  body = &mine;
  const Plan::Unit& un = k.plan.units[u];
  if (un.proc) {
    const Code& code = d.codeOf(un.id);
    const uint32_t outside = std::exchange(running, bodyOf.at(u));
    evaluateAt(0);
    keeps = d.holds(u) ? &kept.at(u) : nullptr;
    run(code, nullptr);
    running = outside;
    for (uint32_t i = 0; i < mine.vars.size(); ++i)
      if (!borrowed.contains(mine.vars[i].ref)) nets[mine.vars[i].ref].push_back(Seg{0, readVar(i)});
  } else {
    const ContAssign& a = k.assigns[un.id];
    uint32_t pos = k.lvals[a.lval].width;
    V v = resized(exZ(a.expr), pos);
    for (uint32_t x1 : a.drivers) {
      const Driver& r = k.drivers[x1];
      pos -= r.width;
      if (const Ref to1{k.rep(r.obj), r.elem}; !borrowed.contains(to1))
        nets[to1].push_back(Seg{static_cast<uint32_t>(r.lo), part(v, pos, r.width)});
    }
  }
  body = outer;
  evaluated.insert(u);
}

void FlowBody::forgetNeeds() {
  texts.assign(1, Text{}), bodyOf.clear(), processText.clear(), readersOf.clear(), placeOf.clear(), unitsAt.clear(),
      inputsFirst.clear(), borrowed.clear();
  running = 0;
}

std::vector<Driver> FlowBody::given(uint32_t u) {
  std::vector<Driver> all = d.drivenBy(u);
  if (filtered && k.plan.units[u].proc && !d.holds(u) && !d.sticks(u))
    std::erase_if(all, [&](const Driver& r) { return !readOut.contains(Ref{k.rep(r.obj), r.elem}); });
  return all;
}

void FlowBody::needUnit(uint32_t u, Reader by) {
  auto [it, isNew] = readersOf.try_emplace(u);
  it->second.push_back(by);
  if (!isNew) return;
  const Plan::Unit& un = k.plan.units[u];
  if (wires.count(u) && !making.count(u)) {
  } else if (!un.proc) {
    demand(k.assigns[un.id].expr, [&](uint32_t v, uint32_t o, uint32_t elem) {
      if (collecting) readOut.insert(Ref{o, elem});
      needUnit(v, Reader{{}, u});
    });
  } else {
    bodyOf[u] = needText(d.codeOf(un.id), u);
    if (d.listed(u))  // it looks at what it waits for (Flow::listed), before all else
      for (const EventItem& i : d.itemsOf(un.id))
        demand(i.expr, [&](uint32_t v, uint32_t o, uint32_t elem) {
          if (collecting) readOut.insert(Ref{o, elem});
          needUnit(v, Reader{{0, 0}, kNone32});
        });
  }
  inputsFirst.push_back(u);
}

uint32_t FlowBody::needText(const Code& code, uint32_t unit1) {
  const uint32_t number = static_cast<uint32_t>(texts.size());
  texts.push_back(Text{&code, unit1, {}});
  const std::set<Ref> own = assigned(code);
  for (uint32_t pc = 1; pc + 1 < code.ins.size(); ++pc)
    demandInstr(code, code.ins[pc], [&](uint32_t u, uint32_t o, uint32_t elem) {
      if (own.contains(Ref{o, elem})) return;
      if (collecting) readOut.insert(Ref{o, elem});
      needUnit(u, Reader{{number, pc}, kNone32});
    });
  return number;
}

uint32_t FlowBody::meet(Text& t, uint32_t a, uint32_t b) {
  if (t.above.empty()) {
    const size_t n = t.code->ins.size();
    t.above.assign(n, kNone32);
    t.above[1] = 0;
    auto from = [&](uint32_t pc, uint32_t to) {
      if (to >= n) return;
      if (t.above[to] == kNone32) {
        t.above[to] = pc;
        return;
      }
      uint32_t x1 = t.above[to], y1 = pc;  // (jumps go forward: what is above has a smaller number)
      while (x1 != y1) x1 > y1 ? x1 = t.above[x1] : y1 = t.above[y1];
      t.above[to] = x1;
    };
    for (uint32_t pc = 1; pc + 1 < n; ++pc) {
      if (t.above[pc] == kNone32) continue;
      const Instr& in = t.code->ins[pc];
      if (in.op == SOp::Jump) {
        from(pc, in.a);
      } else if (in.op == SOp::Case) {
        const std::vector<uint32_t>& items = t.code->caseTables[in.b];
        for (uint32_t i = 0; i < items[0]; i += 2) from(pc, items[2 + i]);
        from(pc, in.c);
      } else {
        from(pc, pc + 1);
        if (in.op == SOp::JumpIfNot) from(pc, in.a);
      }
    }
  }
  if (t.above[a] == kNone32) return b;  // never reached
  if (t.above[b] == kNone32) return a;
  while (a != b) a > b ? a = t.above[a] : b = t.above[b];
  return a;
}

FlowBody::Place FlowBody::meet(Place p, Place q) {
  while (p.text != q.text) {  // out of the body that is made later, to where its unit stands
    Place& in = p.text > q.text ? p : q;
    const uint32_t u = texts[in.text].unit;
    if (u == kNone32) {  // two processes: before the first
      return Place{std::min(p.text, q.text) ? std::min(outermost(p).text, outermost(q).text) : 0, 0};
    }
    in = placeOf.at(u);
  }
  return p.pc == q.pc || !p.pc || !q.pc ? Place{p.text, std::min(p.pc, q.pc)}
                                        : Place{p.text, meet(texts[p.text], p.pc, q.pc)};
}

FlowBody::Place FlowBody::outermost(Place p) const {
  while (texts[p.text].unit != kNone32) p = placeOf.at(texts[p.text].unit);
  return p;
}

FlowBody::Place FlowBody::whereRead(const std::vector<Reader>& rs) {
  Place at1;
  bool some = false;
  for (const Reader& r : rs) {
    const Place p = r.unit == kNone32 ? r.place : placeOf.at(r.unit);
    at1 = some ? meet(at1, p) : p, some = true;
  }
  return at1;
}

void FlowBody::settleNeeds() {
  for (size_t i = inputsFirst.size(); i-- > 0;) {
    const uint32_t u = inputsFirst[i];
    for (const Reader& r : readersOf[u])
      if (r.unit != kNone32 && !placeOf.count(r.unit)) throw Refuse{"a loop of combinational logic", kNone32, true};
    for (const Reader& r : readersOf[u])
      if (r.unit == kNone32 && texts[r.place.text].unit != kNone32 && !placeOf.count(texts[r.place.text].unit))
        throw Refuse{"a loop of combinational logic", kNone32, true};
    placeOf[u] = whereRead(readersOf[u]);
  }
  for (uint32_t u : inputsFirst) unitsAt[placeOf[u]].push_back(u);
}

void FlowBody::evaluateHere() {
  for (const Ref& r : borrowed) {
    const Lent& l = lent.at(r);
    const uint32_t w = k.objects[r.obj].width;
    LLVMValueRef b = loadCell(bytePtr(st, l.plane), w), u = nullptr;
    if (!slow) u = nonzero(std::exchange(b, nullptr));
    if (!slow && !checked)
      giveUp(std::exchange(u, nullptr));  // (the registers are all known, so this is, too, for the most part)
    nets[r].push_back(Seg{0, V{loadCell(bytePtr(st, l.at), w), b, w, u}});
  }
  if (auto it = unitsAt.find(Place{0, 0}); it != unitsAt.end())
    for (uint32_t u : it->second) unit(u);
}

void FlowBody::evaluateAt(uint32_t pc) {
  if (auto it = unitsAt.find(Place{running, pc}); it != unitsAt.end())
    for (uint32_t u : it->second) unit(u);
}

void FlowBody::assignedBy(const Instr& in, std::set<Ref>& all) const {
  d.leaves(in.a, [&](const LVal& l) {
    if (const uint32_t o = k.rep(l.obj); !d.memory[o]) d.eachElement(l, [&](uint32_t e) { all.insert(Ref{o, e}); });
  });
}

std::set<Ref> FlowBody::assigned(const Code& code) const {
  std::set<Ref> own;
  for (const Instr& in : code.ins)
    if (in.op == SOp::Assign) assignedBy(in, own);
  return own;
}

V FlowBody::merge(const LVal& l, uint32_t o, const std::function<V()>& old, V v, LLVMValueRef& valid,
                  LLVMValueRef& bits) {
  const Object& x1 = k.objects[o];
  const uint32_t all = x1.width;
  valid = num(1, 1), bits = nullptr;
  if (l.op == LOp::Whole || l.op == LOp::Elem) return v;
  int64_t at = static_cast<int32_t>(l.a);
  bool fixed = l.op == LOp::Part;
  if (!fixed && d.constant(l.a, at)) {
    at = at == INT64_MIN ? -1 : l.op == LOp::Bit ? x1.range.offset(at) : x1.range.indexedLow(at, l.width, l.b != 0);
    fixed = true;
  }
  LLVMValueRef sa, sb;
  if (fixed) {
    if (at < 0 || at + int64_t(l.width) > int64_t(all)) throw Refuse{"a write outside its variable"};
    if (at == 0 && l.width == all) return v;
    const uint32_t lo = static_cast<uint32_t>(at);
    bits = up(onesIn(l.width, all), lo);
    sa = up(fit(v.a, l.width, all), lo), sb = v.b ? up(fit(v.b, l.width, all), lo) : nullptr;
  } else {
    Dim base = x1.range;
    const uint32_t w = l.width;
    if (l.op == LOp::IdxPart && l.b) base.left += int64_t(w) - 1, base.right += int64_t(w) - 1;
    LLVMValueRef off = offset(l.a, base, w, valid, false, Use::Write);
    if (w > 1 && !full(valid) && slow) {  // some of its bits may lie outside
      const uint32_t more = all + 2 * w;
      valid = num(1, 1);
      LLVMValueRef at1 = partlyAt(l.a, base, w, all, valid);
      LLVMValueRef n1 = bitsFor(more) == 64  ? at1
                        : bitsFor(more) < 64 ? LLVMBuildTrunc(B(), at1, ty(more), "")
                                             : LLVMBuildZExt(B(), at1, ty(more), "");
      auto put = [&](LLVMValueRef p) -> LLVMValueRef {
        return p ? part(V{cut(LLVMBuildShl(B(), p, n1, ""), more), nullptr, more}, w, all).a : nullptr;
      };
      bits = put(onesIn(w, more));
      return merged(old(), put(fit(v.a, w, more)), put(fit(v.b, w, more)), bits, all, nullptr);
    }
    if (w > 1 && !full(valid)) giveUp(Not(valid, 1));  // x, outside, or partly outside
    if (all == 1) return v;
    if (!full(valid)) off = sel(valid, off, x.ci64(0));
    LLVMValueRef n = bitsFor(all) == 64  ? off
                     : bitsFor(all) < 64 ? LLVMBuildTrunc(B(), off, ty(all), "")
                                         : LLVMBuildZExt(B(), off, ty(all), "");
    bits = LLVMBuildShl(B(), onesIn(w, all), n, "");
    sa = LLVMBuildShl(B(), fit(v.a, w, all), n, ""), sb = v.b ? LLVMBuildShl(B(), fit(v.b, w, all), n, "") : nullptr;
  }
  return merged(old(), sa, sb, bits, all, v.u);
}

V FlowBody::merged(V was, LLVMValueRef sa, LLVMValueRef sb, LLVMValueRef bits, uint32_t all, LLVMValueRef u) {
  LLVMValueRef keep = Not(bits, all);
  LLVMValueRef b = was.b ? And(was.b, keep) : nullptr;
  return V{Or(And(was.a, keep), sa), Or(b, sb), all, Or(was.u, u)};
}

void FlowBody::write(uint32_t lval, V v, bool nba) {
  const LVal& l = k.lvals[lval];
  v = resized(v, l.width);
  if (l.op == LOp::Concat) {
    uint32_t pos = 0;
    for (uint32_t i = k.extra[l.a]; i-- > 0;) {
      const uint32_t p = k.extra[l.a + 1 + i], w = k.lvals[p].width;
      write(p, part(v, pos, w), nba);
      pos += w;
    }
    return;
  }
  const uint32_t o = k.rep(l.obj);
  LLVMValueRef valid, bits;
  if (d.memory[o]) {
    const uint32_t mi = memOf[refOf(o, kNone32)];
    const Mem& m = mems[mi];
    if (inLoop) throw Refuse{"a memory written in a loop whose length the text does not give"};
    if (!nba) direct.insert(mi);
    LLVMValueRef good, at = word(o, l.index, good, Use::Write);
    V value = merge(l, o, [&] { return lit(0, m.w); }, v, valid, bits);
    LLVMValueRef on = And(good, valid);
    Site s;
    if (siteCells) {
      s = siteCells(mi, bits);
    }
    if (!s.on) {
      LLVMTypeRef t = intTy(8 * cellBytes(m.w));
      s = Site{mi,
               cell(x.i8, LLVMConstNull(x.i8)),
               cell(x.i64, LLVMGetPoison(x.i64)),
               cell(t, LLVMGetPoison(t)),
               slow ? cell(t, LLVMGetPoison(t)) : nullptr,
               bits ? cell(t, LLVMGetPoison(t)) : nullptr};
    }
    storeCell(on, s.on, 1), store(at, s.at), storeCell(value.a, s.a, m.w);
    if (s.bits) storeCell(bits ? bits : onesOf(m.w), s.bits, m.w);
    if (slow)
      storeCell(value.b ? value.b : num(m.w, 0), s.b, m.w);
    else if (value.u)
      giveUp(And(on, value.u));
    sites.push_back(s);
    return;
  }
  uint32_t elem = 0;
  if (l.index != kNone32 && !d.element(o, l.index, elem)) {  // (varies) every element: what it was, or this
    if (nba) throw Refuse{"an array written with <= and = at a variable index"};
    LLVMValueRef there, at = word(o, l.index, there, Use::Write);
    for (uint32_t n = 0; n < k.objects[o].count; ++n) {
      const uint32_t i = static_cast<uint32_t>(varOf(Ref{o, n}));
      const V was = readVar(i);
      V now = merge(l, o, [&] { return was; }, v, valid, bits);
      giveVar(i, select(And(And(there, valid), cmp(LLVMIntEQ, at, x.ci64(n))), now, was));
    }
    return;
  }
  if (elem >= k.objects[o].count) return;  // no such element
  if (nba) {
    const uint32_t r = regOf[refOf(o, elem)], w = regs[r].w;
    V now = merge(
        l, o,
        [&] {
          return slow ? V{loadCell(next(r), w), loadCell(nextB(r), w), w}
                      : V{loadCell(next(r), w), nullptr, w, besideB[r] ? load(x.i1, besideB[r]) : nullptr};
        },
        v, valid, bits);
    if (!full(valid)) {  // an index that names no bit writes nothing
      LLVMBasicBlockRef in = block(), out1 = block();
      LLVMBuildCondBr(B(), valid, in, out1);
      to(in);
      writeReg(r, now);
      LLVMBuildBr(B(), out1);
      to(out1);
    } else {
      writeReg(r, now);
    }
    return;
  }
  const int i = varOf(Ref{o, elem});
  V now = merge(l, o, [&] { return readVar(static_cast<uint32_t>(i)); }, v, valid, bits);
  if (!full(valid)) now = select(valid, now, readVar(static_cast<uint32_t>(i)));
  giveVar(static_cast<uint32_t>(i), now);
}

void FlowBody::giveVar(uint32_t i, V now) {
  const Var& var = body->vars[i];
  LLVMValueRef b = slow ? now.b : now.u;
  store(now.a, var.a);
  store(b ? b : num(slow ? var.w : 1, 0), var.b);
  body->now[i] = b ? Some : All;
}

void FlowBody::writeReg(uint32_t r, V v) {
  if (onWrite) onWrite(r, v);
  wrote[r] = 1;
  storeCell(v.a, next(r), v.w);
  if (slow) {
    storeCell(v.b ? v.b : num(v.w, 0), nextB(r), v.w);
    return;
  }
  if (v.u && !besideB[r]) besideB[r] = cell(x.i1, num(1, 0)), stops = true;
  if (besideB[r]) store(v.u ? v.u : num(1, 0), besideB[r]);
}

std::vector<V> FlowBody::fixedItems(const std::vector<uint32_t>& t) {
  const bool planes = std::exchange(slow, true);
  std::vector<V> fixed(t[0] / 2);
  for (uint32_t i = 0; i < t[0]; i += 2)
    if (k.exprs[t[1 + i]].op == EOp::Const) fixed[i / 2] = ex(t[1 + i]);
  slow = planes;
  return fixed;
}

LLVMValueRef FlowBody::matches(uint8_t kind, V s, V v) {
  if (kind == 0 || (!s.b && !v.b)) return Not(differ(s, v), 1);
  LLVMValueRef sb = s.b ? s.b : num(s.w, 0), vb = v.b ? v.b : num(s.w, 0);
  auto z = [&](LLVMValueRef a, LLVMValueRef b) {
    return And(Not(a, s.w), b);
  };
  LLVMValueRef dont = kind == 2 ? Or(sb, vb) : Or(z(s.a, sb), z(v.a, vb));
  return Not(nonzero(And(Or(Xor(s.a, v.a), Xor(sb, vb)), Not(dont, s.w))), 1);
}

namespace {
// Whether the loop that ends at `pc` (dig::backJump) cannot go on for ever: `while (v != 0) begin ... v = v >> 1; end`, as in the clogb2 of IEEE 1364-2005 10.4.5.
// Without a count of its turns LLVM knows it (LoopIdiomRecognize) and counts the zeros instead.
bool shiftsToZero(const dig::Kernel& k, const Code& code, uint32_t pc) {
  const uint32_t test = code.ins[pc].a;
  const auto zero = [&](uint32_t e) {
    return k.exprs[e].op == EOp::Const && k.consts[k.exprs[e].a].isZero();
  };
  uint32_t e = dig::selector(k, code.ins[test].b);
  if (const Expr& x = k.exprs[e]; ((x.op == EOp::Ne || x.op == EOp::Gt) && zero(x.b)) || x.op == EOp::RedOr)
    e = dig::selector(k, x.a);
  if (k.exprs[e].op != EOp::Read) return false;
  const uint32_t v = k.rep(k.exprs[e].a);
  bool shifted = false;
  for (uint32_t i = test + 1; i < pc; ++i) {
    const Instr& in = code.ins[i];
    if (in.op != SOp::Assign) return false;
    const LVal& l = k.lvals[in.a];
    if (l.op == LOp::Concat) return false;
    if (k.rep(l.obj) != v) continue;
    const Expr& by = k.exprs[in.b];
    if (l.op != LOp::Whole || l.index != kNone32 || shifted || by.op != EOp::Shr || by.width != l.width ||
        k.exprs[by.a].op != EOp::Read || k.rep(k.exprs[by.a].a) != v || k.exprs[by.b].op != EOp::Const ||
        k.consts[k.exprs[by.b].a].hasUnknown() || zero(by.b))
      return false;
    shifted = true;
  }
  return shifted;
}
}  // namespace

void FlowBody::run(const Code& code, LLVMValueRef enable) {
  const size_t n = code.ins.size();
  Body& me = *body;
  const std::vector<uint32_t>* keep = std::exchange(keeps, nullptr);
  const std::set<Ref> own = assigned(code);
  for (const Ref& r : own) {
    const uint32_t w = k.objects[r.obj].width;
    Var v{r, cell(ty(w), nullptr), cell(slow ? ty(w) : x.i1, nullptr), w};
    if (d.cls[r.obj] == Class::State) {
      const V now = loadReg(regOf[refOf(r.obj, r.elem)]);
      store(now.a, v.a), store(slow ? now.b : num(1, 0), v.b);
      me.now.push_back(slow ? Some : All);
    } else if (keep) {  // (in the order of Design::drivenBy)
      LLVMValueRef p = bytePtr(st, (*keep)[me.vars.size()]);
      store(loadCell(p, w), v.a),
          store(slow ? loadCell(bytePtr(st, (*keep)[me.vars.size()] + wirePlanes), w) : num(1, 0), v.b);
      me.now.push_back(slow ? Some : All);
    } else {
      // The plan has seen to it that every bit is written before it is read (writesFirst). One bit `u` for all cannot
      // say that, when they are written one after the other: it says from the beginning that nothing is unknown.
      store(onesOf(w), v.a), store(slow ? onesOf(w) : num(1, 0), v.b);
      me.now.push_back(None);
    }
    me.at[r] = static_cast<uint32_t>(me.vars.size());
    me.vars.push_back(v);
  }
  std::vector<LLVMBasicBlockRef> blocks(n, nullptr);
  std::vector<std::vector<uint8_t>> at(n);
  std::vector<uint8_t> came(n, 0);
  LLVMBasicBlockRef last = block();
  auto arrive = [&](uint32_t pc) {  // from here to pc: what is known there
    if (pc >= n - 1) pc = static_cast<uint32_t>(n - 1);
    if (!blocks[pc]) blocks[pc] = pc == n - 1 ? last : block();
    came[pc] = 1;
    if (at[pc].empty())
      at[pc] = me.now;
    else
      for (size_t i = 0; i < me.now.size(); ++i)
        if (at[pc][i] != me.now[i]) at[pc][i] = Some;
    return blocks[pc];
  };
  if (enable) {
    LLVMBasicBlockRef in = block();
    LLVMBuildCondBr(B(), enable, in, arrive(static_cast<uint32_t>(n - 1)));
    to(in);
  }
  std::map<uint32_t, uint32_t> loopEnds;  // the test of a loop that stays one -> the jump back to it (dig::backJump)
  for (uint32_t pc = 1; pc + 1 < n; ++pc)
    if (backJump(code, pc)) loopEnds[code.ins[pc].a] = pc;
  uint32_t loopsEnd = 0;
  bool open1 = true;
  for (uint32_t pc = 1; pc + 1 < n; ++pc) {
    const auto loop = loopEnds.find(pc);
    if (loop != loopEnds.end() && !blocks[pc]) blocks[pc] = block("loop");
    if (blocks[pc]) {
      if (open1) LLVMBuildBr(B(), arrive(pc));
      to(blocks[pc]);
      if (!came[pc]) {  // nobody comes here
        LLVMBuildUnreachable(B());
        open1 = false;
        continue;
      }
      me.now = at[pc];
      open1 = true;
    }
    if (!open1) continue;
    if (loop != loopEnds.end()) {  // the second time there is what the first has left
      loopsEnd = std::max(loopsEnd, loop->second);
      for (uint32_t i = pc; i < loop->second; ++i) {
        std::set<Ref> writes;
        if (code.ins[i].op == SOp::Assign) assignedBy(code.ins[i], writes);
        for (const Ref& w : writes)
          if (const int v = varOf(w); v >= 0) me.now[static_cast<size_t>(v)] = Some;
        if (code.ins[i].op == SOp::AssignNB && !asked) eachReg(code.ins[i].a, [&](uint32_t r) { wrote[r] = 1; });
      }
    }
    inLoop = pc < loopsEnd;
    if (onPlace) onPlace(Place{running, pc});
    evaluateAt(pc);
    const Instr& in = code.ins[pc];
    switch (in.op) {
      case SOp::Assign: write(in.a, ex(in.b), false); break;
      case SOp::AssignNB:
        if (!asked) write(in.a, ex(in.b), true);
        break;
      case SOp::SysTask:  // Kernel::sayOnly has done it, if this cycle comes here
        if (asked) {
          auto it = asked->find(pc);
          const FlowKernel::Say& s = *(it == asked->end() ? asked->at(0) : it->second);
          for (const auto& [e, at] : s.args) {
            const V v = decided(ex(e));
            const uint32_t w = k.exprs[e].width;
            storeWords(v.a, bytePtr(st, at), w);
            storeWords(v.b ? v.b : num(w, 0), bytePtr(st, at + 8 * ((w + 63) / 64)), w);
          }
          storeCell(num(1, 1), bytePtr(st, s.on), 1);
        }
        break;
      case SOp::Jump:
        if (in.a < pc && shiftsToZero(k, code, pc)) {
          LLVMBuildBr(B(), blocks[in.a]);
        } else if (in.a < pc) {
          LLVMValueRef turns = cell(x.i64, x.ci64(0)), n1 = LLVMBuildAdd(B(), load(x.i64, turns), x.ci64(1), "");
          store(n1, turns);
          LLVMBasicBlockRef stuck = block("stuck");
          LLVMBuildCondBr(B(), cmp(LLVMIntULT, n1, x.ci64(uint64_t(1) << 26)), blocks[in.a], stuck);
          to(stuck);
          LLVMTypeRef params[] = {x.i32}, type = LLVMFunctionType(x.voidTy, params, 1, 0);
          LLVMValueRef f = LLVMGetNamedFunction(x.mod, "vd_stuck"), args[] = {x.ci32(in.node)};
          LLVMBuildCall2(B(), type, f ? f : LLVMAddFunction(x.mod, "vd_stuck", type), args, 1, "");
          LLVMBuildBr(B(), arrive(pc + 1));  // (in a library: out of the loop, the run is over)
        } else {
          LLVMBuildBr(B(), arrive(in.a));
        }
        open1 = false;
        break;
      case SOp::JumpIfNot: {
        LLVMValueRef one, z;
        truth(decided(ex(in.b)), one, z);
        if (loop != loopEnds.end() && !slow && bail)
          one = And(one, Not(load(x.i1, bail), 1));  // given up: not on and on with some value
        LLVMBasicBlockRef then = block();
        LLVMBuildCondBr(B(), one, then, arrive(in.a));
        to(then);
        break;
      }
      case SOp::Case:
        choose(code, in, arrive);
        open1 = false;
        break;
      default: break;
    }
  }
  inLoop = false;
  if (open1) LLVMBuildBr(B(), arrive(static_cast<uint32_t>(n - 1)));
  to(last);
  if (!at[n - 1].empty()) me.now = at[n - 1];
}

LLVMValueRef FlowBody::tableOf(const std::vector<uint64_t>& rows, uint32_t bytes) {
  LLVMValueRef& all =
      tables[std::string(reinterpret_cast<const char*>(rows.data()), rows.size() * 8) + static_cast<char>(bytes)];
  if (!all) {
    std::vector<LLVMValueRef> es;
    for (uint64_t v : rows) es.push_back(LLVMConstInt(intTy(8 * bytes), v, 0));
    all = x.privateConstant(LLVMConstArray2(intTy(8 * bytes), es.data(), es.size()), "vd_case");
  }
  return all;
}

bool FlowBody::plainItems(const std::vector<uint32_t>& t) const {
  for (uint32_t i = 0; i < t[0]; i += 2)
    if (k.consts[k.exprs[t[1 + i]].a].hasUnknown()) return false;
  return true;
}

void FlowBody::process(uint32_t pi, LLVMValueRef enable) {
  const Code& code = d.codeOf(pi);
  Body mine;
  body = &mine;
  if (!trial)  // what this process writes first, and somebody reads later
    for (const Instr& in : code.ins)
      if (in.op == SOp::AssignNB || in.op == SOp::Assign)
        eachReg(in.a, [&](uint32_t r) {
          if (late[r] && !old[r].a) old[r] = loadReg(r);
        });
  running = processText.at(pi);
  evaluateAt(0);
  run(code, enable);
  running = 0;
  for (uint32_t i = 0; i < mine.vars.size(); ++i) {
    const Ref& r = mine.vars[i].ref;
    if (d.cls[r.obj] == Class::State && !asked) writeReg(regOf[refOf(r.obj, r.elem)], readVar(i));
  }
  body = nullptr;
}

void FlowBody::begin(const std::string& name, LLVMTypeRef result, std::vector<LLVMTypeRef> params) {
  params.insert(params.begin(), {x.ptr, x.ptr});
  fn = LLVMAddFunction(x.mod, name.c_str(),
                       LLVMFunctionType(result, params.data(), static_cast<unsigned>(params.size()), 0));
  LLVMSetLinkage(fn, LLVMInternalLinkage);
  x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
  x.attr(fn, slow ? kSlowCycleFunction : kCycleFunction, "");
  x.attr(fn, 1, "noalias"), x.attr(fn, 2, "noalias");
  st = LLVMGetParam(fn, 0), uni = LLVMGetParam(fn, 1);
  allocas = block("entry");
  first = block("start");
  to(first);
  for (auto* v : {&homes, &homesB, &beside, &besideB}) v->assign(regs.size(), nullptr);
  old.assign(regs.size(), V{}), wrote.assign(regs.size(), 0);
  nets.clear(), evaluated.clear(), evaluating.clear(), sites.clear(), direct.clear();
  reads = Reads();
  stops = false;
  bail = nullptr;
  body = nullptr;
}

LLVMValueRef FlowBody::end() {
  to(allocas);
  LLVMBuildBr(B(), first);
  return std::exchange(fn, nullptr);
}

void FlowBody::check() {
  if (!stops || slow) return;
  LLVMValueRef bad = load(x.i1, bail);
  for (uint32_t r = 0; r < regs.size(); ++r)
    if (besideB[r]) bad = Or(bad, load(x.i1, besideB[r]));
  LLVMBasicBlockRef stop = block("stop"), go = block("go");
  LLVMBuildCondBr(B(), bad, stop, go);
  to(stop);
  LLVMBuildRet(B(), num(1, 0));
  to(go);
}

void FlowBody::put(const Site& s) {
  const Mem& m = mems[s.mem];
  LLVMValueRef at = load(x.i64, s.at), p = wordPtr(m, at, false), q = wordPtr(m, at, true), v = loadCell(s.a, m.w),
               u = slow ? loadCell(s.b, m.w) : num(m.w, 0);
  if (s.bits) {
    LLVMValueRef keep = Not(loadCell(s.bits, m.w), m.w);
    v = Or(And(loadCell(p, m.w), keep), v);
    u = Or(And(loadCell(q, m.w), keep), u);
  }
  storeCell(u, q, m.w);
  storeCell(v, p, m.w);
}

}  // namespace vams::be::cyc
