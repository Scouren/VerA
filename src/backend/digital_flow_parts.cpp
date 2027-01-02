// A component's program (digital_flow.h): its functions. A part computes and marks who reads what changed; a commit
// writes what had to wait; `step` is a cycle; `tick` chooses the version; `edges` finds what the design's own clocks
// wake; a window is many cycles.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <numeric>

#include "digital_flow.h"

namespace vams::be::cyc {

LLVMValueRef Flow::partFunction(Part& p, uint32_t number, bool isSlow, bool isTrial) {
  slow = isSlow, trial = isTrial;
  mineRegs = std::set<uint32_t>(p.regs.begin(), p.regs.end());
  forgetNeeds();
  for (uint32_t pi : p.procs) needProcess(pi);
  settleNeeds();
  if (split && isTrial && isSlow) findGuard(p);
  begin(std::format("{}_{}{}", name, number, isSlow ? "_slow" : ""), x.i1, rowTy());
  LLVMBasicBlockRef mine = block();
  to(mine);
  bail = cell(x.i1, num(1, 0));
  const bool keep = split && !isTrial;  // the final function of one part of several
  accs.clear();
  const uint32_t bytes = p.to - p.from;
  uint32_t backup = 0;
  if (keep) {
    if (!slow && p.stops[0] && bytes) copy(p.from, backup = moreOfEach(bytes, 64), bytes);
    for (uint32_t r : p.shadows) {
      LLVMTypeRef t = intTy(8 * cellBytes(regs[r].w));
      auto copyOf = [&](LLVMValueRef from) {
        LLVMValueRef q = cell(t, nullptr), v = load(t, from);
        LLVMSetAlignment(v, std::min(8u, cellBytes(regs[r].w)));
        store(v, q);
        return q;
      };
      beside[r] = copyOf(cur(r));
      if (slow) besideB[r] = copyOf(curB(r));
    }
    uint32_t n = 0;
    siteCells = [&, n](uint32_t mem, bool) mutable {
      if (!p.late.count(mem)) return Site{};
      if (n == p.log.size()) {
        const uint32_t w = mems[mem].w, size = cellBytes(w), align = std::min(8u, size);
        // (one version may write all its bits, the other not)
        const Part::Log l{mem,
                          moreOfEach(1, 1),
                          moreOfEach(8, 8),
                          moreOfEach(size, align),
                          moreOfEach(size, align),
                          moreOfEach(size, align)};
        p.log.push_back(l);
        if (shared) logOfEach(l);
      }
      LLVMBasicBlockRef here =
          LLVMGetInsertBlock(B());  // its places are asked for at the end, too: made where everything sees them
      to(first);
      const Site s = siteOfLog(p.log[n++]);
      to(here);
      return s;
    };
    const std::set<uint32_t> waits(p.shadows.begin(), p.shadows.end());
    top = mine;
    opened = nullptr;
    if (p.guarded) {
      opened = cell(x.i1, num(1, 0));
      onPlace = [&](Place at1) {
        if (at1 == p.guard) store(num(1, 1), opened);
      };
    }
    onWrite = [&, waits](uint32_t r, V v) {
      if (!waits.count(r)) changes1(r, v, next(r), slow ? nextB(r) : nullptr);
    };
  }
  for (uint32_t pi : p.procs) {
    try {
      process(pi, nullptr);
    } catch (Refuse& r) {
      r.process = pi;
      throw;
    }
  }
  siteCells = nullptr, onWrite = nullptr, onPlace = nullptr;
  LLVMBasicBlockRef after = LLVMGetInsertBlock(B());
  to(first);
  std::vector<Site> mineSites, lateSites;
  for (const Site& s : sites) (keep && p.late.count(s.mem) ? lateSites : mineSites).push_back(s);
  for (const Site& s : mineSites) storeCell(num(1, 0), s.on, 1);
  LLVMBuildBr(B(), mine);
  to(after);
  if (stops && !slow) {
    LLVMValueRef bad = load(x.i1, bail);
    for (uint32_t r = 0; r < regs.size(); ++r)
      if (besideB[r]) bad = Or(bad, load(x.i1, besideB[r]));
    LLVMBasicBlockRef stop = block("stop"), go = block("go");
    LLVMBuildCondBr(B(), bad, stop, go);
    to(stop);
    if (backup) copy(backup, p.from, bytes);
    for (const Site& s : lateSites) storeCell(num(1, 0), s.on, 1);
    LLVMBuildRet(B(), num(1, 0));
    to(go);
  }
  for (const Site& s : mineSites)
    when(loadCell(s.on, 1), [&] {
      put(s);
      if (keep) markMem(s.mem);
    });
  if (keep) {
    if (!p.shadows.empty() || !lateSites.empty()) {
      LLVMValueRef any1 = nullptr;
      for (const Site& s : lateSites) any1 = Or(any1, loadCell(s.on, 1));
      for (uint32_t r : p.shadows) {
        any1 = Or(any1, cmp(LLVMIntNE, loadCell(next(r), regs[r].w), loadCell(cur(r), regs[r].w)));
        if (slow) any1 = Or(any1, cmp(LLVMIntNE, loadCell(nextB(r), regs[r].w), loadCell(curB(r), regs[r].w)));
      }
      when(any1, [&] {
        for (uint32_t r : p.shadows) {
          storeCell(loadCell(next(r), regs[r].w), shadowPtr(p, r, false), regs[r].w);
          if (slow) storeCell(loadCell(nextB(r), regs[r].w), shadowPtr(p, r, true), regs[r].w);
        }
        putBit(pendAt, p, num(1, 1));
        if (slow) putBit(murkyAt, p, num(1, 1));
      });
    }
    if (p.guarded) {
      putBit(openAt, p, load(x.i1, opened));
    }
    if (slow) settleDim(p);
    markChanges();
  }
  LLVMBuildRet(B(), num(1, 1));
  if (isTrial) p.stops[isSlow] = stops, p.again[isSlow] = late;
  return finish(p);
}

LLVMValueRef Flow::shadowPtr(const Part& p, uint32_t r, bool plane) {
  return bytePtr(st, p.shadowAt + (regs[r].at - p.from) + (plane ? span(p) : 0));
}

Flow::Site Flow::siteOfLog(const Part::Log& l) {
  return Site{l.mem,
              bytePtr(st, l.on),
              bytePtr(st, l.at),
              bytePtr(st, l.a),
              bytePtr(st, l.b),
              l.bits ? bytePtr(st, l.bits) : nullptr};
}

void Flow::putBit(uint32_t base, const Part& p, LLVMValueRef on) {
  LLVMValueRef w, bit;
  if (shared) {
    w = farPtr(column([&](uint32_t m) { return base + 8 * uint64_t(parts[shared->members[m]].place / 64); }));
    bit = column([&](uint32_t m) { return uint64_t(1) << parts[shared->members[m]].place % 64; });
  } else {
    w = bitWord(base, p), bit = x.ci64(uint64_t(1) << p.place % 64);
  }
  store(Or(And(load(x.i64, w), LLVMBuildNot(B(), bit, "")), sel(on, bit, x.ci64(0))), w);
}

void Flow::settleDim(const Part& p) {
  LLVMValueRef some = nullptr;
  auto plane = [&](LLVMValueRef at1, uint32_t w) {
    LLVMValueRef b = loadCell(at1, w);
    b = w > 64                   ? LLVMBuildZExt(B(), nonzero(b), x.i64, "")
        : LLVMTypeOf(b) == x.i64 ? b
                                 : LLVMBuildZExt(B(), b, x.i64, "");
    some = Or(some, b);
  };
  std::set<uint32_t> mine(p.reads.regs.begin(), p.reads.regs.end());
  mine.insert(p.regs.begin(), p.regs.end());
  for (uint32_t r : mine) plane(curB(r), regs[r].w);
  for (uint32_t r : p.shadows) plane(nextB(r), regs[r].w);
  auto wire = [&](uint32_t u) {
    const std::vector<Driver> all = given(u);
    for (size_t i = 0; i < all.size(); ++i) plane(bytePtr(st, wires.at(u)[i] + wirePlanes), all[i].width);
  };
  for (uint32_t u : p.reads.wires) wire(u);
  for (uint32_t u : p.units) wire(u);
  for (uint32_t u : p.reads.inputs) some = Or(some, load(x.i64, inputPtr(u, true)));
  putBit(dimAt, p, some ? nonzero(some) : num(1, 0));
}

void Flow::changes1(uint32_t r, V v, LLVMValueRef was, LLVMValueRef wasB) {
  const std::vector<Readers> who = whoReads(Kind::Reg, r);
  if (std::ranges::all_of(who, &Readers::empty)) return;
  LLVMValueRef& acc = accs[who];
  if (!acc) acc = cell(x.i64, x.ci64(0));
  auto wide64 = [&](LLVMValueRef p) {
    return LLVMTypeOf(p) == x.i64 ? p : LLVMBuildZExt(B(), p, x.i64, "");
  };
  LLVMValueRef diff;
  if (v.w > 64 && (v.w > 128 || slow) && LLVMGetInsertBlock(B()) != top) {
    diff = x.ci64(1);  // under a condition: most likely it did
  } else {
    diff = Xor(loadCell(was, v.w), v.a);
    if (wasB) diff = Or(diff, v.b ? Xor(loadCell(wasB, v.w), v.b) : loadCell(wasB, v.w));
    diff = v.w > 64 ? LLVMBuildZExt(B(), nonzero(diff), x.i64, "") : wide64(diff);
  }
  store(Or(load(x.i64, acc), diff), acc);
  if (wasB && v.b) dim(who, LLVMBuildZExt(B(), nonzero(v.b), x.i64, ""));
}

void Flow::dim(const std::vector<Readers>& who, LLVMValueRef some) {
  LLVMValueRef& acc = dims[who];
  if (!acc) acc = cell(x.i64, x.ci64(0));
  store(Or(load(x.i64, acc), some), acc);
}

void Flow::markChanges() {
  if (shared) return markFor();
  std::map<uint32_t, LLVMValueRef> words, open1;
  for (auto& [all, acc] : accs) {
    const Readers& who = all[0];
    LLVMValueRef some = LLVMIsConstant(acc) ? num(1, 1) : nonzero(load(x.i64, acc));
    for (uint32_t w = 0; w < std::max(who.always.size(), who.open.size()); ++w) {
      const uint64_t a = w < who.always.size() ? who.always[w] : 0, o = w < who.open.size() ? who.open[w] : 0;
      LLVMValueRef m = x.ci64(a);
      if (o) {
        if (!open1[w]) open1[w] = load(x.i64, bytePtr(st, openAt + 8 * uint64_t(w)));
        m = Or(And(open1[w], x.ci64(o)), m);
      }
      if (a || o) words[w] = Or(words[w], sel(some, m, x.ci64(0)));
    }
  }
  for (auto& [w, v] : words) store(Or(load(x.i64, actPtr(w)), v), actPtr(w));
  for (auto& [all, acc] : dims)
    when(nonzero(load(x.i64, acc)), [&] {
      for (const Bits* bits : {&all[0].always, &all[0].open})
        for (uint32_t w = 0; w < bits->size(); ++w)
          if (LLVMValueRef q = bytePtr(st, dimAt + 8 * uint64_t(w)); (*bits)[w])
            store(Or(load(x.i64, q), x.ci64((*bits)[w])), q);
    });
  accs.clear(), dims.clear();
}

LLVMValueRef Flow::commitFunction(Part& p, uint32_t number, bool isSlow) {
  slow = isSlow;
  begin(std::format("{}_{}_commit{}", name, number, isSlow ? "_slow" : ""), x.voidTy, rowTy());
  accs.clear();
  top = first;
  for (uint32_t r : p.shadows) {
    const uint32_t w = regs[r].w;
    V v{loadCell(shadowPtr(p, r, false), w), slow ? loadCell(shadowPtr(p, r, true), w) : nullptr, w};
    changes1(r, v, cur(r), slow ? curB(r) : nullptr);
    storeCell(v.a, cur(r), w);
    if (slow) storeCell(v.b, curB(r), w), storeCell(num(w, 0), shadowPtr(p, r, true), w);
  }
  for (const Part::Log& l : p.log) {
    const Site s = siteOfLog(l);
    when(loadCell(s.on, 1), [&] {
      storeCell(num(1, 0), s.on, 1);
      put(s);
      markMem(l.mem);
    });
  }
  if (slow) putBit(murkyAt, p, num(1, 0));
  markChanges();
  LLVMBuildRetVoid(B());
  LLVMValueRef f = end();
  x.attr(f, LLVMAttributeFunctionIndex, "noinline");
  if (slow) x.attr(f, LLVMAttributeFunctionIndex, "optsize");
  out.made.push_back(f);
  return f;
}

LLVMValueRef Flow::finish(Part& p) {
  mineRegs.clear();
  p.reads.regs.insert(reads.regs.begin(), reads.regs.end());
  p.reads.mems.insert(reads.mems.begin(), reads.mems.end());
  p.reads.inputs.insert(reads.inputs.begin(), reads.inputs.end());
  p.reads.wires.insert(reads.wires.begin(), reads.wires.end());
  LLVMValueRef f = end();
  x.attr(f, LLVMAttributeFunctionIndex, "noinline");
  if (slow) x.attr(f, LLVMAttributeFunctionIndex, "optsize");
  out.made.push_back(f);
  return f;
}

const std::pair<uint32_t, std::vector<Flow::Listed>>* Flow::listed(uint32_t u) {
  if (!d.listed(u)) return nullptr;
  auto [it, isNew] = shorts.try_emplace(u);
  if (isNew) {
    it->second.first = more(8, 8);
    out.fields.push_back(Field{vd_field::Const, it->second.first, 8, 64, 1, kNone32, 0, {}});
    out.fields.back().row = 1;
    for (const EventItem& i : d.itemsOf(k.plan.units[u].id)) {
      if (std::ranges::contains(d.drivers[k.rep(k.exprs[i.expr].a)], u))
        continue;  // what it writes itself does not wake it: it is not waiting then
      const uint32_t size = cellBytes(k.exprs[i.expr].width), align = std::min(8u, size);
      const uint32_t at = more(size, align);
      it->second.second.push_back({i.expr, at, more(size, align)});
    }
  }
  return &it->second;
}

LLVMValueRef Flow::logicFunction(Part& p, uint32_t number, bool isSlow, bool isTrial) {
  slow = isSlow, trial = true;
  std::map<uint32_t, std::vector<uint32_t>> mine;  // the places of what it makes
  for (uint32_t u : p.units)
    if (d.sticks(u))
      mine[u] = wires.at(u);
    else
      mine.insert(wires.extract(u));
  making.clear();
  for (uint32_t u : p.units)
    if (d.sticks(u)) making.insert(u);
  forgetNeeds();
  for (uint32_t u : p.units) needHere(u);
  settleNeeds();
  begin(std::format("{}_{}{}", name, number, isSlow ? "_slow" : ""), x.i1, rowTy());
  bail = cell(x.i1, num(1, 0));
  accs.clear();
  if (p.open.obj != kNone32 && d.cls[p.open.obj] == Class::Ext) {  // closed latches: nothing changes
    const V v = readRef(p.open.obj, 0, 0, 1);
    LLVMValueRef closed = p.open.high ? Not(v.a, 1) : v.a;
    for (LLVMValueRef unknown : {v.b, v.u})
      if (unknown) closed = And(closed, Not(unknown, 1));
    LLVMBasicBlockRef shut = block("shut"), look = block();
    LLVMBuildCondBr(B(), closed, shut, look);
    to(shut);
    LLVMBuildRet(B(), num(1, 1));
    to(look);
  }
  const bool bits = p.cost >= 1u << 20;  // findShared: single bits
  if (bits && !p.wordAt) p.wordAt = more(8, 8);
  LLVMValueRef word = nullptr;
  evaluateHere();
  // All of it first: the fast version gives up, before it has stored anything, when a value has an unknown bit. (The
  // slow one marks who reads that value to run their slow versions, too.)
  std::map<std::pair<uint32_t, uint32_t>, V> values;  // (unit, driver)
  std::vector<std::pair<Listed, V>> named;
  std::vector<uint32_t> begun;
  for (uint32_t u : p.units) {
    unit(u);
    const std::vector<Driver> driven = given(u);
    for (uint32_t i = 0; i < driven.size(); ++i)
      for (const Seg& s : nets[Ref{k.rep(driven[i].obj), driven[i].elem}])
        if (s.lo == static_cast<uint32_t>(driven[i].lo) && s.v.w == driven[i].width)
          values[{u, i}] = slow ? s.v : decided(plain(s.v));
    if (const auto* list = listed(u)) {
      LLVMValueRef open = nullptr;
      for (const Listed& l : list->second) {
        const uint32_t w = k.exprs[l.expr].width;
        V v = slow ? ex(l.expr) : decided(plain(ex(l.expr)));
        if (slow && !v.b) v.b = num(w, 0);
        open = Or(open, Or(cmp(LLVMIntNE, loadCell(bytePtr(st, l.at), w), v.a),
                           slow ? cmp(LLVMIntNE, loadCell(bytePtr(st, l.plane), w), v.b)
                                : nonzero(loadCell(bytePtr(st, l.plane), w))));
        named.emplace_back(l, v);
      }
      open = And(open, cmp(LLVMIntEQ, load(x.i64, bytePtr(st, list->first)), x.ci64(0)));
      begun.push_back(list->first);
      for (uint32_t i = 0; i < driven.size(); ++i) {
        V& v = values.at({u, i});
        LLVMValueRef q = bytePtr(st, mine.at(u)[i]), plane = loadCell(bytePtr(st, mine.at(u)[i] + wirePlanes), v.w);
        if (!slow) giveUp(And(Not(open, 1), nonzero(plane)));
        v = V{sel(open, v.a, loadCell(q, v.w)), slow ? sel(open, v.b ? v.b : num(v.w, 0), plane) : nullptr, v.w};
      }
    }
  }
  if (!slow && stops) {
    LLVMBasicBlockRef stop = block("stop"), go = block("go");
    LLVMBuildCondBr(B(), load(x.i1, bail), stop, go);
    to(stop);
    LLVMBuildRet(B(), num(1, 0));
    to(go);
  }
  for (auto& [l, v] : named)
    storeCell(v.a, bytePtr(st, l.at), v.w), storeCell(slow ? v.b : num(v.w, 0), bytePtr(st, l.plane), v.w);
  for (uint32_t at1 : begun) store(x.ci64(0), bytePtr(st, at1));
  for (uint32_t at1 = 0; at1 < p.units.size(); ++at1) {
    const uint32_t u = p.units[at1];
    const std::vector<Driver> driven = given(u);
    LLVMValueRef changed = nullptr;
    if (bits) {
      const V v = values.at({u, 0});
      word = Or(word, up(LLVMBuildZExt(B(), v.a, x.i64, ""), at1));
      if (!slow) continue;
    }
    for (size_t i = 0; i < driven.size(); ++i) {
      const Driver& r = driven[i];
      const V& v = values.at({u, static_cast<uint32_t>(i)});
      LLVMValueRef q = bytePtr(st, mine.at(u)[i]);
      changed = Or(changed, cmp(LLVMIntNE, loadCell(q, r.width), v.a));
      storeCell(v.a, q, r.width);
      if (!slow) continue;
      q = bytePtr(st, mine.at(u)[i] + wirePlanes);
      LLVMValueRef b = v.b ? v.b : num(r.width, 0);
      changed = Or(changed, cmp(LLVMIntNE, loadCell(q, r.width), b));
      storeCell(b, q, r.width);
      if (!isTrial) dim(whoReads(Kind::Wire, u), LLVMBuildZExt(B(), nonzero(b), x.i64, ""));
    }
    if (isTrial || !changed) continue;
    if (clocking.count(u)) {
      LLVMValueRef q = bytePtr(st, movedAt);
      store(Or(load(x.i8, q), LLVMBuildZExt(B(), changed, x.i8, "")), q);
    }
    LLVMValueRef& acc = accs[whoReads(Kind::Wire, u)];
    if (!acc) acc = cell(x.i64, x.ci64(0));
    store(Or(load(x.i64, acc), LLVMBuildZExt(B(), changed, x.i64, "")), acc);
  }
  if (bits) {
    LLVMValueRef was = load(x.i64, bytePtr(st, p.wordAt)), diff = Xor(was, word);
    if (slow)
      store(word, bytePtr(st, p.wordAt));
    else
      when(nonzero(diff), [&] {
        store(word, bytePtr(st, p.wordAt));
        for (size_t i = 0; i < p.units.size(); ++i)
          when(LLVMBuildTrunc(B(), down(diff, static_cast<uint32_t>(i)), x.i1, ""), [&] {
            storeCell(LLVMBuildTrunc(B(), down(word, static_cast<uint32_t>(i)), x.i1, ""),
                      bytePtr(st, mine.at(p.units[i])[0]), 1);
            if (isTrial) return;
            accs[whoReads(Kind::Wire, p.units[i])] = x.ci64(1);
            markChanges();
          });
      });
  }
  wires.merge(mine);
  making.clear();
  for (uint32_t u : reads.wires)
    if (!d.settles && madeBy.at(u) >= number) throw Refuse{"shared logic in a loop", kNone32, true};
  if (slow && !isTrial) settleDim(p);
  markChanges();
  LLVMBuildRet(B(), num(1, 1));
  return finish(p);
}

void Flow::copy(uint32_t from, uint32_t to1, uint32_t bytes) {
  LLVMBuildMemCpy(B(), bytePtr(st, to1), 64, bytePtr(st, from), 64, x.ci64(bytes));
}

void Flow::whole(LLVMValueRef f, std::vector<LLVMValueRef> more1, LLVMValueRef* result) {
  more1.insert(more1.begin(), {st, uni});
  LLVMValueRef r =
      LLVMBuildCall2(B(), LLVMGlobalGetValueType(f), f, more1.data(), static_cast<unsigned>(more1.size()), "");
  if (result) *result = r;
}

LLVMValueRef Flow::call(LLVMValueRef f, std::vector<LLVMValueRef> args) {
  LLVMValueRef r;
  whole(f, std::move(args), &r);
  return r;
}

void Flow::findTasks(Part& p, uint32_t pi) {
  const Code &flat = d.codeOf(pi), &code = k.codes[k.processes[pi].first];
  std::vector<FlowKernel::Say> all;
  std::vector<uint32_t> pcs;
  bool each = true;
  for (uint32_t pc = 1; pc + 1 < flat.ins.size() && each; ++pc) {
    const Instr& in = flat.ins[pc];
    if (in.op != SOp::SysTask) continue;
    FlowKernel::Say s{pi, 0, 0, 0, {}};
    while (s.pc < code.ins.size() &&
           !(code.ins[s.pc].op == SOp::SysTask && code.ins[s.pc].b == in.b && code.ins[s.pc].node == in.node))
      ++s.pc;
    const auto id = static_cast<Sys>(in.a);
    const bool later = (id >= Sys::Strobe && id <= Sys::Strobeh) ||
                       (id >= Sys::Fstrobe && id <= Sys::Fstrobeh);  // it reads them at the end of the step
    const bool writes = (id >= Sys::Display && id <= Sys::Writeh) || (id >= Sys::Fdisplay && id <= Sys::Fwriteh);
    each = s.pc < code.ins.size() && std::none_of(flat.ins.begin() + 1, flat.ins.end() - 1, [&](const Instr& j) {
             return j.op == SOp::Jump && j.a < static_cast<uint32_t>(&j - flat.ins.data());
           });
    for (uint32_t i = 0; i < k.extra[in.b] && each && !later; ++i) {
      const uint32_t e = k.extra[in.b + 1 + i];
      std::vector<uint32_t> objs;
      k.collectReads(e, objs);
      if (objs.empty()) continue;
      each = writes && i < 64 && !(k.exprs[e].flags & elab::EF_StrId) && known(e);
      s.given |= uint64_t(1) << i % 64;
      s.args.push_back({e, 0});
    }
    all.push_back(std::move(s)), pcs.push_back(pc);
  }
  if (all.empty()) return;
  if (!each && std::getenv("VERA_DIG_STATS"))
    std::fprintf(stderr, "vera digital: process %u: the interpreter finds the values of its system tasks\n", pi);
  p.says.push_back(pi);
  if (!each || all.size() > 256) all.assign(1, FlowKernel::Say{pi, 0, kNone32, 0, {}}), pcs.assign(1, 0);
  for (size_t i = 0; i < all.size(); ++i) {
    all[i].on = more(1, 1);
    for (auto& [e, at] : all[i].args) at = more(16 * ((k.exprs[e].width + 63) / 64), 8);  // (without gaps)
    p.tasks.push_back(out.says.size()), flatPc[out.says.size()] = pcs[i];
    out.says.push_back(std::move(all[i]));
  }
}

LLVMValueRef Flow::askFunction(Part& p, uint32_t number, bool isSlow) {
  slow = isSlow, trial = true;
  std::map<uint32_t, std::map<uint32_t, FlowKernel::Say*>> of;
  for (size_t i : p.tasks) of[out.says[i].process][flatPc.at(i)] = &out.says[i];
  forgetNeeds();
  for (uint32_t pi : p.says) asked = &of.at(pi), needProcess(pi);
  asked = nullptr;
  settleNeeds();
  begin(std::format("{}_{}_ask{}", name, number, isSlow ? "_slow" : ""), x.i1, {});
  bail = cell(x.i1, num(1, 0));
  checked = split && !slow;  // the arguments may be of registers that the part itself does not read: it is not told
                             // when these have unknown bits
  for (size_t i : p.tasks) storeCell(num(1, 0), bytePtr(st, out.says[i].on), 1);
  for (uint32_t pi : p.says) {
    asked = &of.at(pi);
    process(pi, nullptr);
    asked = nullptr;
  }
  checked = false;
  LLVMBuildRet(B(), slow || !stops ? num(1, 1) : Not(load(x.i1, bail), 1));
  LLVMValueRef f = end();
  x.attr(f, LLVMAttributeFunctionIndex, "noinline");
  if (slow) x.attr(f, LLVMAttributeFunctionIndex, "optsize");
  out.made.push_back(f);
  return f;
}

LLVMValueRef Flow::checkFunction(LLVMValueRef wake, LLVMValueRef logic) {
  begin(name + "_check", x.i64, {x.i64, x.i64, x.i32});
  LLVMValueRef fired = LLVMGetParam(fn, 4), some = cell(x.i8, LLVMConstNull(x.i8));
  if (wake) call(wake);
  if (logic) call(logic, {fired});
  for (const Part& p : parts) {
    if (p.says.empty()) continue;
    auto any1 = [&] {
      LLVMValueRef v = nullptr;
      for (size_t i : p.tasks) v = Or(v, load(x.i8, bytePtr(st, out.says[i].on)));
      return v;
    };
    LLVMValueRef mine = LLVMBuildTrunc(B(), LLVMBuildLShr(B(), fired, x.ci32(bitOf(p.group)), ""), x.i1, "");
    if (beyond(p.group))
      mine = And(mine, nonzero(And(load(x.i64, wokenPtr(p.group)), x.ci64(uint64_t(1) << (p.group - 31) % 64))));
    when(mine, [&] {
      LLVMValueRef dim1 = nullptr, look = num(1, 1);
      if (split) {
        auto bitOf = [&](uint32_t base) {
          return nonzero(
              And(load(x.i64, bytePtr(st, base + 8 * uint64_t(p.place / 64))), x.ci64(uint64_t(1) << p.place % 64)));
        };
        look = Or(bitOf(actAt), nonzero(any1()));
        dim1 = bitOf(dimAt);
      } else {
        dim1 = nonzero(Or(Or(load(x.i64, bytePtr(st, kUnknown)), load(x.i64, bytePtr(st, kLeft))),
                          load(x.i64, bytePtr(st, kInputs))));
      }
      if (test == '3') dim1 = num(1, 1);
      when(look, [&] {
        LLVMBasicBlockRef quick = block("quick"), full1 = block("full"), done = block("done");
        LLVMBuildCondBr(B(), dim1, full1, quick);
        to(quick);
        LLVMBuildCondBr(B(), call(p.ask[0]), done, full1);
        to(full1);
        call(p.ask[1]);
        LLVMBuildBr(B(), done);
        to(done);
        store(Or(load(x.i8, some), any1()), some);
      });
    });
  }
  LLVMBuildRet(B(), sel(nonzero(load(x.i8, some)), x.ci64(2), x.ci64(1)));
  LLVMValueRef f = end();
  out.made.push_back(f);
  return f;
}

LLVMValueRef Flow::undoFunction() {
  begin(name + "_undo", x.voidTy, {});
  for (const Part& p : parts)
    for (const Part::Log& l : p.log) storeCell(num(1, 0), bytePtr(st, l.on), 1);
  for (const Part& p : parts)
    if (!p.shadows.empty())
      LLVMBuildMemSet(B(), bytePtr(st, p.shadowAt + span(p)), LLVMConstInt(x.i8, 0, 0), x.ci64(span(p)), 64);
  std::vector<uint64_t> all(actWords(), 0);
  for (const Part& p : parts) all[p.place / 64] |= uint64_t(1) << p.place % 64;
  for (uint32_t w = 0; w < actWords(); ++w)
    store(x.ci64(all[w]), actPtr(w)), store(x.ci64(0), bytePtr(st, pendAt + 8 * uint64_t(w))),
        store(x.ci64(all[w]), bytePtr(st, openAt + 8 * uint64_t(w))),
        store(x.ci64(all[w]), bytePtr(st, dimAt + 8 * uint64_t(w))),
        store(x.ci64(0), bytePtr(st, murkyAt + 8 * uint64_t(w)));
  LLVMBuildRetVoid(B());
  LLVMValueRef f = end();
  x.attr(f, LLVMAttributeFunctionIndex, "noinline"), x.attr(f, LLVMAttributeFunctionIndex, "cold");
  out.made.push_back(f);
  return f;
}

LLVMValueRef Flow::tableOf(const char* suffix, auto&& of) {
  std::vector<LLVMValueRef> fs(actWords() * size_t(64), LLVMConstNull(x.ptr));
  for (const Part& p : parts)
    if (LLVMValueRef f = of(p)) fs[p.place] = f;
  return x.privateConstant(LLVMConstArray2(x.ptr, fs.data(), fs.size()), (name + suffix).c_str());
}

LLVMValueRef Flow::stepFunction(bool logicOnly) {
  LLVMValueRef fast = tableOf("_fast", [](const Part& p) { return p.fast; }),
               other = tableOf("_slow", [](const Part& p) { return p.slow; });
  LLVMValueRef commits = tableOf("_commit", [](const Part& p) { return p.commit[0]; }),
               commitsSlow = tableOf("_commit_slow", [](const Part& p) { return p.commit[1]; });
  const bool some = std::any_of(parts.begin(), parts.end(), [](const Part& p) { return p.commit[0]; });
  std::vector<uint32_t> groups;
  for (const Part& p : parts)
    if (p.group != kNone32 && std::find(groups.begin(), groups.end(), p.group) == groups.end())
      groups.push_back(p.group);
  begin(name + (logicOnly ? "_logic" : "_step"), x.voidTy, {x.i32});
  LLVMValueRef fired = LLVMGetParam(fn, 2);
  const unsigned numArgs = twins.empty() ? 2 : 3;  // ... and the part's row
  LLVMTypeRef partTy = LLVMFunctionType(x.i1, std::array<LLVMTypeRef, 3>{x.ptr, x.ptr, x.ptr}.data(), numArgs, 0),
              commitTy = LLVMFunctionType(x.voidTy, std::array<LLVMTypeRef, 3>{x.ptr, x.ptr, x.ptr}.data(), numArgs, 0);
  LLVMValueRef rows1 = twins.empty() ? nullptr : rowTable();
  auto entry = [&](LLVMValueRef t, LLVMValueRef i) {
    return load(x.ptr, LLVMBuildInBoundsGEP2(B(), x.ptr, t, &i, 1, ""));
  };
  // Whether bit i of the words at `base` is set.
  auto bitOf = [&](uint32_t base, LLVMValueRef i) {
    LLVMValueRef w = down(i, 6), word = load(x.i64, LLVMBuildInBoundsGEP2(B(), x.i64, bytePtr(st, base), &w, 1, ""));
    return LLVMBuildTrunc(B(), LLVMBuildLShr(B(), word, And(i, x.ci64(63)), ""), x.i1, "");
  };
  auto run1 = [&](LLVMValueRef i) {
    LLVMValueRef args[] = {st, uni, rows1 ? entry(rows1, i) : nullptr},
                 by = test == '3' ? other : sel(bitOf(dimAt, i), other, fast),
                 ok = LLVMBuildCall2(B(), partTy, entry(by, i), args, numArgs, "");
    LLVMBasicBlockRef stop = block("stop"), done = block("done");
    LLVMBuildCondBr(B(), ok, done, stop);
    to(stop);
    LLVMBuildCall2(B(), partTy, entry(other, i), args, numArgs, "");
    LLVMBuildBr(B(), done);
    to(done);
  };
  auto lowest = [&](LLVMValueRef m) {
    return x.intrinsic("llvm.cttz", {m, num(1, 1)});
  };
  auto less = [&](LLVMValueRef m) {
    return And(m, LLVMBuildSub(B(), m, x.ci64(1), ""));
  };  // without its lowest bit
  if (d.settles) settleLogic(run1, lowest);
  for (uint32_t w = 0; w < (numLogic + 63) / 64 && !d.settles; ++w) {  // the logic: what one marks comes after it
    LLVMBasicBlockRef look = block("logic"), go = block("go"), done = block("done");
    LLVMBuildBr(B(), look);
    to(look);
    LLVMValueRef m = load(x.i64, actPtr(w));
    LLVMBuildCondBr(B(), cmp(LLVMIntNE, m, x.ci64(0)), go, done);
    to(go);
    store(less(m), actPtr(w));
    run1(LLVMBuildAdd(B(), lowest(m), x.ci64(64 * uint64_t(w)), ""));
    LLVMBuildBr(B(), look);
    to(done);
  }
  if (logicOnly) {
    LLVMBuildRetVoid(B());
    LLVMValueRef f = end();
    out.made.push_back(f);
    return f;
  }
  // The processes' parts, a word of marks after the other: those of the groups that fired.
  const uint32_t from = firstPlace() / 64, n = actWords() - from;
  std::vector<LLVMValueRef> rows;
  std::map<uint32_t, uint32_t> rowOf;
  for (uint32_t g : groups) {
    std::vector<uint64_t> bits(n, 0);
    for (const Part& p : parts)
      if (p.group == g) bits[p.place / 64 - from] |= uint64_t(1) << p.place % 64;
    rowOf[g] = static_cast<uint32_t>(rows.size() / n);
    for (uint64_t b : bits) rows.push_back(x.ci64(b));
  }
  LLVMValueRef masks =
      groups.size() > 1 || k.plan.wide()
          ? x.privateConstant(LLVMConstArray2(x.i64, rows.data(), rows.size()), (name + "_groups").c_str())
          : nullptr;
  // The groups beyond the bits of `fired`: their rows, put together in the state.
  std::vector<uint32_t> few;
  for (uint32_t g : groups)
    if (!beyond(g)) few.push_back(g);
  if (few.size() < groups.size()) {
    if (!maskAt) maskAt = more(8 * n, 64);
    std::vector<LLVMValueRef> rowsOf;
    for (uint32_t g = 31; g < k.plan.groups.size(); ++g)
      for (uint32_t w = 0; w < n; ++w) rowsOf.push_back(rowOf.count(g) ? rows[size_t(rowOf[g]) * n + w] : x.ci64(0));
    LLVMValueRef table =
        x.privateConstant(LLVMConstArray2(x.i64, rowsOf.data(), rowsOf.size()), (name + "_others").c_str());
    for (uint32_t w = 0; w < n; ++w) store(x.ci64(0), bytePtr(st, maskAt + 8 * uint64_t(w)));
    when(nonzero(And(fired, x.ci32(1u << 31))), [&] {
      for (uint32_t g = 31; g < k.plan.groups.size(); g += 64) {
        LLVMValueRef left = cell(x.i64, nullptr);
        store(load(x.i64, wokenPtr(g)), left);
        store(x.ci64(0), wokenPtr(g));
        LLVMBasicBlockRef look = block("other"), go = block(), over = block();
        LLVMBuildBr(B(), look);
        to(look);
        LLVMValueRef m = load(x.i64, left);
        LLVMBuildCondBr(B(), nonzero(m), go, over);
        to(go);
        store(less(m), left);
        LLVMValueRef row = LLVMBuildMul(B(), LLVMBuildAdd(B(), lowest(m), x.ci64(g - 31), ""), x.ci64(n), "");
        for (uint32_t w = 0; w < n; ++w) {
          LLVMValueRef j = LLVMBuildAdd(B(), row, x.ci64(w), ""), q = bytePtr(st, maskAt + 8 * uint64_t(w));
          store(Or(load(x.i64, q), load(x.i64, LLVMBuildInBoundsGEP2(B(), x.i64, table, &j, 1, ""))), q);
        }
        LLVMBuildBr(B(), look);
        to(over);
      }
    });
  }
  std::vector<LLVMValueRef> on;
  for (uint32_t g : few) on.push_back(LLVMBuildTrunc(B(), LLVMBuildLShr(B(), fired, x.ci32(g), ""), x.i1, ""));
  auto each = [&](uint32_t base, bool grouped,
                  auto&& body1) {  // body1(place) for every bit of the words at `base`, which are cleared
    LLVMValueRef wp = cell(x.i64, nullptr), mp = cell(x.i64, nullptr);
    store(x.ci64(0), wp);
    LLVMBasicBlockRef head = block("word"), bit = block("bit"), nextWord = block("next"), done = block("over");
    LLVMBuildBr(B(), head);
    to(head);
    LLVMValueRef w = load(x.i64, wp),
                 at1 = LLVMBuildInBoundsGEP2(B(), x.i64, bytePtr(st, base + 8 * uint64_t(from)), &w, 1, ""),
                 all = load(x.i64, at1), m = all;
    if (grouped && masks) {
      LLVMValueRef mask = nullptr;
      if (few.size() < groups.size())
        mask = load(x.i64, LLVMBuildInBoundsGEP2(B(), x.i64, bytePtr(st, maskAt), &w, 1, ""));
      for (size_t i = 0; i < few.size(); ++i) {
        LLVMValueRef j = LLVMBuildAdd(B(), w, x.ci64(uint64_t(rowOf[few[i]]) * n), "");
        mask = Or(mask, sel(on[i], load(x.i64, LLVMBuildInBoundsGEP2(B(), x.i64, masks, &j, 1, "")), x.ci64(0)));
      }
      m = And(all, mask);
    }
    store(Xor(all, m), at1);
    store(m, mp);
    LLVMBuildCondBr(B(), cmp(LLVMIntNE, m, x.ci64(0)), bit, nextWord);
    to(bit);
    LLVMValueRef m1 = load(x.i64, mp), w1 = load(x.i64, wp);
    LLVMValueRef rest = less(m1);
    store(rest, mp);
    body1(LLVMBuildAdd(B(), LLVMBuildAdd(B(), lowest(m1), up(w1, 6), ""), x.ci64(firstPlace()), ""));
    LLVMBuildCondBr(B(), cmp(LLVMIntNE, rest, x.ci64(0)), bit, nextWord);
    to(nextWord);
    LLVMValueRef w2 = LLVMBuildAdd(B(), load(x.i64, wp), x.ci64(1), "");
    store(w2, wp);
    LLVMBuildCondBr(B(), cmp(LLVMIntULT, w2, x.ci64(n)), head, done);
    to(done);
  };
  each(actAt, true, run1);
  if (some)
    each(pendAt, false, [&](LLVMValueRef i) {
      LLVMValueRef args[] = {st, uni, rows1 ? entry(rows1, i) : nullptr};
      LLVMBuildCall2(B(), commitTy, entry(sel(bitOf(murkyAt, i), commitsSlow, commits), i), args, numArgs, "");
    });
  LLVMBuildRetVoid(B());
  LLVMValueRef f = end();
  x.attr(f, LLVMAttributeFunctionIndex, "noinline");
  out.made.push_back(f);
  return f;
}

void Flow::lookForUnknown() {
  LLVMValueRef i0 = cell(x.i64, x.ci64(0)), u = cell(x.i64, nullptr);
  store(load(x.i64, bytePtr(st, kInputs)), u);
  LLVMBasicBlockRef loop = block(), done = block();
  LLVMBuildBr(B(), loop);
  to(loop);
  LLVMValueRef i = load(x.i64, i0), p = bytePtr(st, regsAt + regBytes);
  store(Or(load(x.i64, u), load(x.i64, LLVMBuildInBoundsGEP2(B(), x.i64, p, &i, 1, ""))), u);
  LLVMValueRef n = LLVMBuildAdd(B(), i, x.ci64(1), "");
  store(n, i0);
  LLVMBuildCondBr(B(), cmp(LLVMIntULT, n, x.ci64(regBytes / 8)), loop, done);
  to(done);
  store(load(x.i64, u), bytePtr(st, kUnknown));
  if (wires.empty()) return;  // else: when no register has an unknown bit, that logic has none either
  LLVMBasicBlockRef clear = block(), after = block();
  LLVMBuildCondBr(B(), cmp(LLVMIntEQ, load(x.i64, u), x.ci64(0)), clear, after);
  to(clear);
  uint32_t from = UINT32_MAX;
  for (auto& [unit1, at] : wires) from = std::min(from, *std::min_element(at.begin(), at.end()));
  LLVMBuildMemSet(B(), bytePtr(st, uint64_t(from) + wirePlanes), LLVMConstInt(x.i8, 0, 0), x.ci64(wirePlanes), 64);
  LLVMBuildBr(B(), after);
  to(after);
}

LLVMValueRef Flow::tickFunction(LLVMValueRef fast, LLVMValueRef other) {
  begin(name + "_tick", x.voidTy, {x.i32});
  auto head = [&](uint32_t h) {
    return bytePtr(st, h);
  };
  LLVMBasicBlockRef quick = block("quick"), stop = block("stop"), by = block("by"), done = block("done");
  LLVMValueRef now = LLVMBuildAdd(B(), load(x.i64, head(kTicks)), x.ci64(1), "");
  store(now, head(kTicks));
  LLVMBuildCondBr(
      B(),
      test == '3'
          ? num(1, 0)
          : cmp(LLVMIntEQ, Or(Or(load(x.i64, head(kUnknown)), load(x.i64, head(kLeft))), load(x.i64, head(kInputs))),
                x.ci64(0)),
      quick, by);
  to(quick);
  // The copy is made here: beside the cycle's code LLVM would take the registers out of the vectors.
  if (fastStops) copy(regsAt, regsAt + 2 * regBytes, regBytes);
  LLVMBuildCondBr(B(), call(fast), done, stop);
  to(stop);
  if (fastStops) copy(regsAt + 2 * regBytes, regsAt, regBytes);
  LLVMValueRef hold = load(x.i64, head(kHold)), twice = up(hold, 1),
               ran = LLVMBuildSub(B(), now, load(x.i64, head(kStopped)), "");
  twice = sel(cmp(LLVMIntULT, twice, x.ci64(1024)), twice, x.ci64(1024));
  hold = sel(cmp(LLVMIntULT, ran, up(hold, 2)), twice, x.ci64(1));
  store(hold, head(kHold)), store(hold, head(kLeft)), store(now, head(kStopped));
  LLVMBuildBr(B(), by);
  to(by);
  LLVMValueRef left = load(x.i64, head(kLeft));
  store(sel(cmp(LLVMIntEQ, left, x.ci64(0)), left, LLVMBuildSub(B(), left, x.ci64(1), "")), head(kLeft));
  call(other);
  LLVMBuildBr(B(), done);
  to(done);
  LLVMBuildRetVoid(B());
  LLVMValueRef f = end();
  out.made.push_back(f);
  return f;
}

// The clocks of a window: which groups their edges wake, as bits of `fired`; those beyond it are noted in the state.
LLVMValueRef Flow::lookAtWindow(uint32_t window) {
  const ClockWindow& w = windows[window];
  LLVMTypeRef bytes = LLVMVectorType(x.i8, w.bytes), bits = LLVMIntTypeInContext(x.c, w.bytes);
  auto all = [&](uint64_t v) {
    return LLVMConstVector(std::vector<LLVMValueRef>(w.bytes, LLVMConstInt(x.i8, v, 0)).data(), w.bytes);
  };
  auto read = [&](uint32_t at) {
    LLVMValueRef v = load(bytes, bytePtr(st, at));
    LLVMSetAlignment(v, 1);
    return v;
  };
  std::vector<LLVMValueRef> mine(w.bytes, LLVMConstNull(x.i8));
  // A group's bit of the result is a clock's bit moved by a distance: the clocks of one distance go at once. A clock that
  // wakes many gives all of theirs.
  constexpr int kMany = 3;
  std::map<std::tuple<uint32_t, uint8_t, int>, uint64_t> wakes;  // (word, edge, clock) -> groups; word 0: the result
  std::map<std::tuple<uint32_t, uint8_t, int>, uint64_t> woken;  // (word, edge, distance) -> clocks
  for (const Clock& x1 : clocks) {
    if (x1.window != window) continue;
    const int at = static_cast<int>(x1.last - w.last);
    mine[static_cast<size_t>(at)] = LLVMConstInt(x.i8, 3, 0);
    for (auto& [g, edge] : x1.senses)
      wakes[{beyond(g) ? 1 + (g - 31) / 64 : 0, edge, at}] |= uint64_t(1) << (beyond(g) ? (g - 31) % 64 : bitOf(g));
  }
  for (auto& [from, groups] : wakes)
    for (uint64_t left = std::popcount(groups) < kMany ? groups : 0; left; left &= left - 1) {
      const auto [word, edge, at] = from;
      woken[{word, edge, std::countr_zero(left) - at}] |= uint64_t(1) << at;
    }
  LLVMValueRef was = read(w.last), now = And(Or(And(read(w.at), all(1)), LLVMBuildShl(B(), read(w.plane), all(1), "")),
                                             LLVMConstVector(mine.data(), w.bytes));
  auto bitsOf1 = [&](LLVMValueRef v) {
    return LLVMBuildZExtOrBitCast(B(), LLVMBuildBitCast(B(), v, bits, ""), x.i64, "");
  };
  LLVMBasicBlockRef still = LLVMGetInsertBlock(B()), moved = block(), done = block();
  LLVMValueRef diff = cmp(LLVMIntNE, now, was);
  LLVMBuildCondBr(B(), cmp(LLVMIntNE, bitsOf1(diff), x.ci64(0)), moved, done);
  to(moved);
  LLVMSetAlignment(LLVMBuildStore(B(), now, bytePtr(st, w.last)), 1);
  auto is = [&](LLVMValueRef v, uint64_t bit) {
    return cmp(LLVMIntEQ, v, all(bit));
  };
  LLVMValueRef edges = And(diff, cmp(LLVMIntULT, And(now, was), all(2)));  // Table 9-2: x to z is no edge
  LLVMValueRef by[3] = {bitsOf1(diff), bitsOf1(And(edges, Or(is(was, 0), is(now, 1)))),
                        bitsOf1(And(edges, Or(is(was, 1), is(now, 0))))};
  std::map<uint32_t, LLVMValueRef> words;
  for (auto& [to1, clocks1] : woken) {
    const auto& [word, edge, by1] = to1;
    LLVMValueRef v = And(by[edge == 1 || edge == 2 ? edge : 0], x.ci64(clocks1));
    if (by1)
      v = by1 > 0 ? LLVMBuildShl(B(), v, x.ci64(static_cast<uint64_t>(by1)), "")
                  : LLVMBuildLShr(B(), v, x.ci64(static_cast<uint64_t>(-by1)), "");
    words[word] = words.count(word) ? Or(words[word], v) : v;
  }
  for (auto& [from, groups] : wakes) {
    if (std::popcount(groups) < kMany) continue;
    const auto [word, edge, at] = from;
    LLVMValueRef on = And(down(by[edge == 1 || edge == 2 ? edge : 0], static_cast<uint32_t>(at)), x.ci64(1)),
                 v = And(LLVMBuildSub(B(), x.ci64(0), on, ""), x.ci64(groups));
    words[word] = words.count(word) ? Or(words[word], v) : v;
  }
  LLVMValueRef fired = words.count(0) ? LLVMBuildTrunc(B(), words[0], x.i32, "") : x.ci32(0);
  for (auto& [word, v] : words) {
    if (!word) continue;
    LLVMValueRef p = wokenPtr(31 + 64 * (word - 1));
    store(Or(load(x.i64, p), v), p);
    fired = Or(fired, sel(nonzero(v), x.ci32(1u << 31), x.ci32(0)));
  }
  LLVMBasicBlockRef end1 = LLVMGetInsertBlock(B());
  LLVMBuildBr(B(), done);
  to(done);
  LLVMValueRef phi = LLVMBuildPhi(B(), x.i32, "");
  LLVMValueRef in[] = {x.ci32(0), fired};
  LLVMBasicBlockRef from[] = {still, end1};
  LLVMAddIncoming(phi, in, from, 2);
  return phi;
}

// One clock by itself, whatever makes it: the groups that it wakes are added to `mask`.
void Flow::lookAtClock(const Clock& x1, Body& mine, LLVMValueRef mask) {
  nets.clear(), evaluated.clear(), evaluating.clear();
  body = &mine;
  if (x1.net) evaluateHere();
  V v = readRef(x1.obj, 0, 0, 1);
  body = nullptr;
  LLVMValueRef now = LLVMBuildZExt(B(), v.a, x.i8, ""), was = load(x.i8, bytePtr(st, x1.last));
  if (v.b) now = Or(now, up(LLVMBuildZExt(B(), v.b, x.i8, ""), 1));
  when(cmp(LLVMIntNE, now, was), [&] {
    store(now, bytePtr(st, x1.last));
    auto is = [&](LLVMValueRef p, uint64_t bit) {
      return cmp(LLVMIntEQ, p, LLVMConstInt(x.i8, bit, 0));
    };
    LLVMValueRef both = And(cmp(LLVMIntUGE, now, LLVMConstInt(x.i8, 2, 0)),
                            cmp(LLVMIntUGE, was, LLVMConstInt(x.i8, 2, 0)));  // Table 9-2: x to z is no edge
    LLVMValueRef rises = And(Or(is(was, 0), is(now, 1)), Not(both, 1)),
                 falls = And(Or(is(was, 1), is(now, 0)), Not(both, 1));
    LLVMValueRef m = load(x.i32, mask);
    for (auto& [g, edge] : x1.senses) {
      LLVMValueRef is1 = edge == 1 ? rises : edge == 2 ? falls : num(1, 1);
      m = Or(m, sel(is1, x.ci32(1u << bitOf(g)), x.ci32(0)));
      if (beyond(g))
        store(Or(load(x.i64, wokenPtr(g)), sel(is1, x.ci64(uint64_t(1) << (g - 31) % 64), x.ci64(0))), wokenPtr(g));
    }
    store(m, mask);
  });
}

LLVMValueRef Flow::edgesFunction(LLVMValueRef wake, LLVMValueRef logic) {
  slow = true, trial = true;
  forgetNeeds();
  std::map<uint32_t, std::vector<uint32_t>> none;
  if (!d.settles) std::swap(none, wires);  // everything from the registers: the shared logic may be behind
  for (const Clock& x1 : clocks)
    for (uint32_t u : d.drivers[x1.obj])
      if (x1.net) needHere(u);
  settleNeeds();
  begin(name + "_edges", x.i64, {x.i64, x.i64, x.i32});
  if (d.settles)  // (1 alone: something it reads may still change in this time step, and a latch must not see the
                  // state between)
    when(nonzero(And(LLVMGetParam(fn, 3), x.ci64(2))), [&] {
      call(wake);
      if (logic) call(logic, {x.ci32(0)});
    });
  LLVMValueRef which = LLVMGetParam(fn, 3), mask = cell(x.i32, x.ci32(0));
  LLVMValueRef registers = nonzero(And(which, x.ci64(1))), logicToo = nonzero(And(which, x.ci64(2)));
  Body mine;
  mine.where = InNet;
  const auto shared = [&](const Clock& x1) {  // what makes it is evaluated when it changes (Flow::clocking)
    return x1.net && d.settles && std::ranges::all_of(d.drivers[x1.obj], [&](uint32_t u) { return clocking.count(u); });
  };
  const auto look = [&](bool those, LLVMValueRef onlyIf) {
    for (const Clock& x1 : clocks)
      if (x1.window == kNone32 && shared(x1) == those)
        when(onlyIf ? onlyIf : x1.net ? logicToo : registers, [&] { lookAtClock(x1, mine, mask); });
  };
  const auto lookAtWindows = [&](bool net) {
    for (uint32_t i = 0; i < windows.size(); ++i)
      if (windows[i].net == net) store(Or(load(x.i32, mask), lookAtWindow(i)), mask);
  };
  look(false, nullptr);
  if (std::ranges::any_of(windows, [](const ClockWindow& w) { return !w.net; }))
    when(registers, [&] { lookAtWindows(false); });
  if (std::ranges::any_of(clocks, shared)) {
    LLVMValueRef moved = bytePtr(st, movedAt);
    when(And(logicToo, cmp(LLVMIntNE, load(x.i8, moved), LLVMConstNull(x.i8))), [&] {
      store(LLVMConstNull(x.i8), moved);
      look(true, num(1, 1));
      lookAtWindows(true);
    });
  }
  LLVMBuildRet(B(), LLVMBuildZExt(B(), load(x.i32, mask), x.i64, ""));
  if (!d.settles) std::swap(none, wires);
  LLVMValueRef f = end();
  out.made.push_back(f);
  return f;
}

LLVMValueRef Flow::wakeFunction(LLVMValueRef undo) {
  if (!split) return nullptr;
  std::map<uint32_t, uint32_t> seen;
  for (auto& [u, who] : inputReaders) seen[u] = more(16, 8);
  begin(name + "_wake", x.voidTy, {});
  LLVMBasicBlockRef fresh = block(), go = block();
  LLVMBuildCondBr(B(), cmp(LLVMIntNE, load(x.i64, bytePtr(st, kFresh)), x.ci64(0)), fresh, go);
  to(fresh);
  store(x.ci64(0), bytePtr(st, kFresh));
  call(undo);
  LLVMBuildBr(B(), go);
  to(go);
  for (auto& [u, who] : inputReaders) {
    LLVMValueRef i = x.ci64(u), now = load(x.i64, LLVMBuildInBoundsGEP2(B(), x.i64, uni, &i, 1, "")),
                 p = bytePtr(st, seen[u]);
    LLVMBasicBlockRef then = block(), done = block();
    LLVMBuildCondBr(B(), cmp(LLVMIntNE, now, load(x.i64, p)), then, done);
    to(then);
    store(now, p);
    mark(who);
    LLVMBuildBr(B(), done);
    to(done);
  }
  // Their unknown bits, seldom any: who reads such a one runs its slow version.
  LLVMValueRef are = load(x.i64, bytePtr(st, kInputs));
  LLVMBasicBlockRef look = block(), over = block();
  LLVMBuildCondBr(B(), cmp(LLVMIntEQ, Or(are, load(x.i64, bytePtr(st, kInputsWere))), x.ci64(0)), over, look);
  to(look);
  store(are, bytePtr(st, kInputsWere));
  for (auto& [u, who] : inputReaders) {
    LLVMValueRef i = x.ci64(~uint64_t(u)), now = load(x.i64, LLVMBuildInBoundsGEP2(B(), x.i64, uni, &i, 1, "")),
                 p = bytePtr(st, seen[u] + 8);
    LLVMBasicBlockRef then = block(), done = block();
    LLVMBuildCondBr(B(), cmp(LLVMIntNE, now, load(x.i64, p)), then, done);
    to(then);
    store(now, p);
    mark(who);
    for (uint32_t w = 0; w < who.size(); ++w)
      if (LLVMValueRef q = bytePtr(st, dimAt + 8 * uint64_t(w)); who[w]) store(Or(load(x.i64, q), x.ci64(who[w])), q);
    LLVMBuildBr(B(), done);
    to(done);
  }
  LLVMBuildBr(B(), over);
  to(over);
  LLVMBuildRetVoid(B());
  LLVMValueRef f = end();
  out.made.push_back(f);
  return f;
}

void Flow::chain(LLVMValueRef edges, LLVMValueRef tick, LLVMValueRef fired) {
  if (!d.settles && (clocks.empty() || !influences)) return;
  LLVMBasicBlockRef look = block(), more1 = block(), done = block();
  LLVMValueRef m = cell(x.i32, nullptr);
  const uint32_t mask = d.settles ? ~0u : influences;
  LLVMBuildCondBr(B(), nonzero(And(fired, x.ci32(mask))), look, done);
  to(look);
  LLVMValueRef woken = LLVMBuildTrunc(B(), call(edges, {x.ci64(1), x.ci64(3), x.ci32(0)}), x.i32, "");
  store(woken, m);
  LLVMBuildCondBr(B(), nonzero(woken), more1, done);
  to(more1);
  call(tick, {load(x.i32, m)});
  LLVMBuildCondBr(B(), nonzero(And(load(x.i32, m), x.ci32(mask))), look, done);
  to(done);
}

LLVMValueRef Flow::runFunction(const std::string& suffix, bool alone, LLVMValueRef wake, LLVMValueRef tick,
                               LLVMValueRef edges, LLVMValueRef check1) {
  begin(name + suffix, x.i64, {x.i64, x.i64, x.i32});
  LLVMValueRef cycles = LLVMGetParam(fn, 3), fired = LLVMGetParam(fn, 4), n = cell(x.i64, x.ci64(0));
  if (wake) call(wake);
  LLVMBasicBlockRef loop = block("cycle"), done = block("done");
  LLVMBuildBr(B(), loop);
  to(loop);
  call(tick, {fired});
  if (alone) chain(edges, tick, fired);
  LLVMValueRef n1 = LLVMBuildAdd(B(), load(x.i64, n), x.ci64(1), "");
  store(n1, n);
  if (check1) {
    LLVMBasicBlockRef more1 = block("more");
    LLVMBuildCondBr(B(), cmp(LLVMIntULT, n1, cycles), more1, done);
    to(more1);
    LLVMBuildCondBr(B(), cmp(LLVMIntEQ, call(check1, {x.ci64(1), x.ci64(1), fired}), x.ci64(1)), loop, done);
  } else {
    LLVMBuildCondBr(B(), cmp(LLVMIntULT, n1, cycles), loop, done);
  }
  to(done);
  LLVMBuildRet(B(), check1 ? load(x.i64, n) : cycles);
  LLVMValueRef f = end();
  out.made.push_back(f);
  return f;
}

LLVMValueRef Flow::stepOf(LLVMValueRef tick, LLVMValueRef edges) {
  if (!d.settles && (clocks.empty() || !influences)) return tick;
  begin(name + "_chain", x.voidTy, {x.i32});
  LLVMValueRef fired = LLVMGetParam(fn, 2);
  call(tick, {fired});
  chain(edges, tick, fired);
  LLVMBuildRetVoid(B());
  LLVMValueRef f = end();
  out.made.push_back(f);
  return f;
}

LLVMValueRef Flow::windowFunction(LLVMValueRef wake, LLVMValueRef tick, LLVMValueRef edges) {
  begin(name + "_window", x.voidTy, {x.ptr});
  LLVMValueRef w = LLVMGetParam(fn, 2);
  auto field = [&](LLVMTypeRef t, size_t at) {
    return load(t, bytePtr(w, at));
  };
  LLVMValueRef cycles = field(x.i64, offsetof(vd_steps, cycles)), steps = field(x.i64, offsetof(vd_steps, steps)),
               firedAt = field(x.ptr, offsetof(vd_steps, fired)), values = field(x.ptr, offsetof(vd_steps, values));
  LLVMValueRef at1[] = {field(x.i64, offsetof(vd_steps, run)), field(x.i64, offsetof(vd_steps, net))};
  LLVMValueRef run1 = LLVMBuildInBoundsGEP2(B(), x.i64, uni, &at1[0], 1, ""),
               net = LLVMBuildInBoundsGEP2(B(), x.i64, uni, &at1[1], 1, "");
  LLVMValueRef n = cell(x.i64, x.ci64(0)), s = cell(x.i64, nullptr);
  bool outside = d.settles;
  for (const Clock& x1 : clocks) outside = outside || (x1.net && x1.outside);
  if (wake) call(wake);
  LLVMBasicBlockRef cycle1 = block("cycle"), step = block("step"), go = block(), next1 = block(), last = block(),
                    done = block("done");
  LLVMBuildBr(B(), cycle1);
  to(cycle1);
  store(x.ci64(0), s);
  LLVMBuildBr(B(), step);
  to(step);
  LLVMValueRef i = load(x.i64, s), v = load(x.i64, LLVMBuildInBoundsGEP2(B(), x.i64, values, &i, 1, ""));
  store(v, run1), store(v, net);
  if (wake) call(wake);
  LLVMValueRef fired = load(x.i32, LLVMBuildInBoundsGEP2(B(), x.i32, firedAt, &i, 1, ""));
  if (outside) fired = Or(fired, LLVMBuildTrunc(B(), call(edges, {x.ci64(1), x.ci64(2), x.ci32(0)}), x.i32, ""));
  LLVMBuildCondBr(B(), nonzero(fired), go, next1);
  to(go);
  call(tick, {fired});
  chain(edges, tick, fired);
  LLVMBuildBr(B(), next1);
  to(next1);
  LLVMValueRef i1 = LLVMBuildAdd(B(), load(x.i64, s), x.ci64(1), "");
  store(i1, s);
  LLVMBuildCondBr(B(), cmp(LLVMIntULT, i1, steps), step, last);
  to(last);
  LLVMValueRef n1 = LLVMBuildAdd(B(), load(x.i64, n), x.ci64(1), "");
  store(n1, n);
  LLVMBuildCondBr(B(), cmp(LLVMIntULT, n1, cycles), cycle1, done);
  to(done);
  LLVMBuildRetVoid(B());
  LLVMValueRef f = end();
  out.made.push_back(f);
  return f;
}

// The start of a view: it goes on only if something that it reads is not what it was the last time. The state has a copy.
void Flow::unlessMoved(LLVMBasicBlockRef go) {
  constexpr uint32_t kChunk = 32;
  std::vector<std::array<uint32_t, 3>> bytes;  // of the state: (which distance, first, end)
  auto add = [&](uint32_t at, uint32_t size) {
    bytes.push_back({shared ? std::prev(shared->spans.upper_bound(at))->second.by : 0, at, at + size});
  };
  for (uint32_t r : reads.regs) add(regs[r].at, cellBytes(regs[r].w)), add(regs[r].plane, cellBytes(regs[r].w));
  for (uint32_t u : reads.wires) {
    const std::vector<Driver> all = given(u);
    for (size_t i = 0; i < all.size(); ++i)
      add(wires.at(u)[i], cellBytes(all[i].width)), add(wires.at(u)[i] + wirePlanes, cellBytes(all[i].width));
  }
  for (const Ref& r : borrowed)
    for (uint32_t at : {lent.at(r).at, lent.at(r).plane}) add(at, cellBytes(k.objects[r.obj].width));
  std::ranges::sort(bytes);
  std::vector<std::pair<LLVMValueRef, uint32_t>> pieces;  // where, how many bytes
  for (size_t i = 0; i < bytes.size();) {
    auto [by, from, end1] = bytes[i];
    for (++i; i < bytes.size() && bytes[i][0] == by && bytes[i][1] <= end1; ++i) end1 = std::max(end1, bytes[i][2]);
    for (uint32_t size = kChunk; from < end1; from += size) {
      while (size > end1 - from) size /= 2;
      pieces.emplace_back(bytePtr(st, from), size);
    }
  }
  for (uint32_t u : reads.inputs)
    for (bool plane : {false, true}) pieces.emplace_back(inputPtr(u, plane), 8);
  if (!reads.mems.empty() || 4 * pieces.size() > instructionCount(fn)) return void(LLVMBuildBr(B(), go));
  uint32_t room = 8;
  for (auto& [p, size] : pieces) room += size;
  const uint32_t valid = moreOfEach(room, 8);
  LLVMValueRef same = cmp(LLVMIntNE, load(x.i64, bytePtr(st, valid)), x.ci64(0));
  uint32_t at = valid + 8;
  std::vector<std::pair<LLVMValueRef, uint32_t>> copies;
  for (auto& [p, size] : pieces) {
    LLVMTypeRef t = intTy(8 * size);
    LLVMValueRef is = load(t, p), was = load(t, bytePtr(st, at));
    LLVMSetAlignment(is, 1), LLVMSetAlignment(was, 1);
    same = And(same, cmp(LLVMIntEQ, is, was));
    copies.emplace_back(is, at), at += size;
  }
  LLVMBasicBlockRef rest = block("rest"), moved = block("moved");
  LLVMBuildCondBr(B(), same, rest, moved);
  to(moved);
  store(x.ci64(1), bytePtr(st, valid));
  for (auto& [v, to1] : copies) LLVMSetAlignment(LLVMBuildStore(B(), v, bytePtr(st, to1)), 1);
  LLVMBuildBr(B(), go);
  to(rest);
  LLVMBuildRet(B(), x.ci64(1));
}

LLVMValueRef Flow::viewFunction(uint32_t part) {
  slow = true, trial = true, inView = true, rank = ranks[part];
  forgetNeeds();
  std::map<uint32_t, std::vector<uint32_t>>
      kept1;  // what hangs on its past; of other logic the parts have kept what they read, not all it drives
  for (auto& [u, at1] : wires)
    if (d.sticks(u) || (d.settles && d.holds(u))) kept1.emplace(u, at1);
  std::swap(kept1, wires);
  std::vector<const Field*> mine;
  for (size_t i = 0; i < views[part].size(); ++i) mine.push_back(&out.fields[viewFields[part] + 2 * i]);
  for (const Field* f : mine) {
    const auto [obj, elem] = c.refs[f->ref];
    for (uint32_t u : d.driversOf(obj, elem, 0, f->width))
      if (c.drives(u, obj, elem, 0, f->width)) needHere(u);
  }
  settleNeeds();
  for (const Ref& r : borrowed)
    for (size_t m = 0; m < (shared ? shared->members.size() : 1); ++m) {
      const Ref& its = shared ? c.refs[shared->refs[m][shared->refN.at(refOf(r.obj, r.elem))]] : r;
      out.needs[shared ? shared->members[m] : part].insert(lent.at(its).view);
    }
  if (shared)
    begin(std::format("{}_view_{}_all", name, part), x.i64, {x.ptr});
  else
    begin(std::format("{}_view_{}", name, part), x.i64, {x.i64, x.i64, x.i32});
  const LLVMBasicBlockRef start = LLVMGetInsertBlock(B()), go = block("go");
  to(go);
  // While no register has an unknown bit: without their planes, unless one comes from elsewhere.
  LLVMBasicBlockRef quick = block("quick"), full1 = block("full"), good = block("good");
  if (split)
    LLVMBuildBr(B(), quick);  // (each value it loads says whether it is known)
  else
    LLVMBuildCondBr(
        B(), cmp(LLVMIntEQ, Or(load(x.i64, bytePtr(st, kUnknown)), load(x.i64, bytePtr(st, kInputs))), x.ci64(0)),
        quick, full1);
  to(quick);
  checked = split;
  slow = false;
  bail = cell(x.i1, num(1, 0));
  LLVMValueRef bad = nullptr;
  std::vector<V> vs;
  evaluateHere();
  for (const Field* f : mine) {
    vs.push_back(netBits(c.refs[f->ref].obj, c.refs[f->ref].elem, 0, f->width));
    bad = Or(bad, vs.back().u);
  }
  bad = Or(bad, load(x.i1, bail));
  slow = true, checked = false, bail = nullptr;
  LLVMBuildCondBr(B(), bad, full1, good);
  to(good);
  for (size_t i = 0; i < mine.size(); ++i) {
    storeCell(vs[i].a, bytePtr(st, mine[i]->offset), mine[i]->width);
    storeCell(num(mine[i]->width, 0), bytePtr(st, mine[i][1].offset), mine[i]->width);
  }
  LLVMBuildRet(B(), x.ci64(1));
  to(full1);
  nets.clear(), evaluated.clear(), evaluating.clear();
  evaluateHere();
  for (const Field* f : mine) {
    const Ref& r = c.refs[f->ref];
    V v = netBits(r.obj, r.elem, 0, f->width);
    storeCell(v.a, bytePtr(st, f->offset), f->width);
    storeCell(v.b ? v.b : num(f->width, 0), bytePtr(st, f[1].offset), f->width);
  }
  LLVMBuildRet(B(), x.ci64(1));
  to(start);
  if (rests[part])
    unlessMoved(go);
  else
    LLVMBuildBr(B(), go);
  std::swap(kept1, wires);
  inView = false, rank = 0;
  return endView();
}

LLVMValueRef Flow::endView() {
  LLVMValueRef f = end();
  x.attr(f, LLVMAttributeFunctionIndex, "optsize");
  out.made.push_back(f);
  return f;
}

}  // namespace vams::be::cyc
