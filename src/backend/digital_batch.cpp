// The two-state batch of a library's model (digital_batch.h).
#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>

#include "digital_batch.h"

namespace vams::be::digital {

bool BatchGen::refuse(std::string w) {
  if (why.empty()) why = std::move(w);
  return false;
}

bool BatchGen::hold(uint32_t o) {
  o = g.rep(o);
  if (o < word.size() && word[o] != kNone32) return true;
  const elab::Decl& d = img.objects[o];
  if (d.isAuto || !d.dims.empty() || d.count != 1 || d.width == 0 || d.width > 64 ||
      (d.kind != elab::ObjKind::Net && d.kind != elab::ObjKind::Var))
    return refuse("`" + std::string(img.strings.str(d.name)) + "` (a memory, a real, an event or wider than 64 bits)");
  if (d.kind == elab::ObjKind::Net && d.net != elab::NetType::Wire && d.net != elab::NetType::Tri &&
      d.net != elab::NetType::None && d.net != elab::NetType::Uwire)
    return refuse("the net type of `" + std::string(img.strings.str(d.name)) + "`");
  if (word.size() <= o) word.resize(img.objects.size(), kNone32);
  word[o] = words++;
  return true;
}

bool BatchGen::exprOk(uint32_t e, std::vector<uint32_t>& reads) {
  if (!g.narrow(e)) return refuse("an expression wider than 64 bits or real");
  std::vector<uint32_t> objs;
  img.collectReads(e, objs);
  for (uint32_t o : objs) {
    if (!hold(o)) return false;
    reads.push_back(g.rep(o));
  }
  if (!g.compiled(e))
    return refuse("an expression the batch cannot compute (a function call, a system function, a memory read, a real)");
  return true;
}

bool BatchGen::lvalOk(uint32_t l, std::vector<uint32_t>& writes) {
  const dig::LVal& lv = img.lvals[l];
  if (lv.op == dig::LOp::Concat) {
    for (uint32_t i = 0; i < img.extra[lv.a]; ++i)
      if (!lvalOk(img.extra[lv.a + 1 + i], writes)) return false;
    return true;
  }
  if (lv.isReal || lv.obj == kNone32 || lv.index != kNone32 || (lv.op != dig::LOp::Whole && lv.op != dig::LOp::Part))
    return refuse("an assignment to a select of a variable index, a memory word or a real");
  if (!hold(lv.obj)) return false;
  uint32_t o = g.rep(lv.obj), w = img.objects[o].width;
  if (lv.op == dig::LOp::Part &&
      (static_cast<int32_t>(lv.a) < 0 || uint64_t(static_cast<int32_t>(lv.a)) + lv.width > w))
    return refuse("a part select outside its variable");
  if (lv.op == dig::LOp::Whole && lv.width != w) return refuse("an assignment narrower than its target");
  writes.push_back(o);
  return true;
}

bool BatchGen::bodyOk(uint32_t k, uint32_t first, uint32_t last, std::vector<uint32_t>& reads,
                      std::vector<uint32_t>& blocking, std::vector<uint32_t>& nba) {
  const dig::Code& c = img.codes[k];
  for (uint32_t pc = first; pc < last; ++pc) {
    const dig::Instr& in = c.ins[pc];
    switch (in.op) {
      case dig::SOp::Assign:
        if (!exprOk(in.b, reads) || !lvalOk(in.a, blocking)) return false;
        break;
      case dig::SOp::AssignNB:
        if (in.c != kNone32) return refuse("a non-blocking assignment with a timing control");
        if (!exprOk(in.b, reads) || !lvalOk(in.a, nba)) return false;
        break;
      case dig::SOp::JumpIfNot:
        if (in.a <= pc || in.a > last) return refuse("a loop");
        if (!exprOk(in.b, reads)) return false;
        break;
      case dig::SOp::Jump:
        if ((in.flags & 1) || in.a <= pc || in.a > last) return refuse("a loop");
        break;
      case dig::SOp::Case: {
        if (!exprOk(in.a, reads)) return false;
        uint32_t m = img.extra[in.b];
        for (uint32_t i = 0; i < m; i += 2) {
          uint32_t item = img.extra[in.b + 1 + i], to = img.extra[in.b + 2 + i];
          if (!exprOk(item, reads)) return false;
          if (img.exprs[item].width != img.exprs[in.a].width) return refuse("case items of another width");
          if (to <= pc || to > last) return refuse("a loop");
        }
        if (in.c <= pc || in.c > last) return refuse("a loop");
        break;
      }
      case dig::SOp::ScopeEnter:
      case dig::SOp::ScopeLeave: break;
      default:
        return refuse(
            "a statement the batch does not run (a timing control, a task or system task call, fork, disable, force "
            "...)");
    }
  }
  return true;
}

bool BatchGen::analyse(const DigitalModelSpec& model) {
  if (!img.gates.empty() || !img.switches.empty() || !img.plas.empty() || !img.timingChecks.empty() ||
      !img.paths.empty() || !img.netDelays.empty())
    return refuse("primitives, switches, logic arrays, specify blocks or net delays");
  for (uint32_t p : model.portDecl)
    if (!hold(p)) return false;
  // Who writes what: one writer per object (initial processes aside).
  std::unordered_map<uint32_t, uint32_t> writer;  // object -> entity (assign id | proc index << 1 | 1)
  std::unordered_map<uint32_t, std::vector<uint32_t>> readsOf, blockingOf;
  auto claim = [&](uint32_t o, uint32_t who) {
    auto [it, isNew] = writer.try_emplace(o, who);
    return isNew || it->second == who
               ? true
               : refuse("`" + std::string(img.strings.str(img.objects[o].name)) + "` has more than one writer");
  };
  for (uint32_t i = 0; i < img.assigns.size(); ++i) {
    const dig::ContAssign& a = img.assigns[i];
    if (a.collapsed) continue;
    if (a.delays || a.sdfDelay || a.isReal || a.str0 != 6 || a.str1 != 6)
      return refuse("a continuous assignment with a delay, a strength or a real value");
    std::vector<uint32_t> r, w;
    if (!exprOk(a.expr, r) || !lvalOk(a.lval, w)) return false;
    uint32_t who = i << 1;
    for (uint32_t o : w)
      if (!claim(o, who)) return false;
    combWritten.insert(combWritten.end(), w.begin(), w.end());
    readsOf[who] = r;
    combs.push_back(Ent{true, i});
  }
  for (uint32_t pi = 0; pi < img.processes.size(); ++pi) {
    uint32_t k = img.processes[pi].first;
    const dig::Code& c = img.codes[k];
    Proc p;
    p.code = k;
    bool always = pi < img.processIsAlways.size() && img.processIsAlways[pi];
    if (c.ins.empty()) continue;
    std::vector<uint32_t> r, b, n;
    if (always) {
      if (c.ins.size() < 2 || c.ins[0].op != dig::SOp::WaitEvent || c.ins.back().op != dig::SOp::Jump ||
          c.ins.back().a != 0)
        return refuse("an always construct without an event control at its head");
      const dig::EventControl& ec = img.eventControls[c.ins[0].a];
      bool edges = true, star = true;
      for (const dig::EventItem& it : ec.items)
        edges = edges && (it.edge == 1 || it.edge == 2), star = star && it.edge == 4;
      if (ec.items.empty() || (!edges && !star)) return refuse("an event control other than edges or @*");
      p.kind = edges ? Proc::Edge : Proc::Comb;
      p.first = 1;
      p.last = static_cast<uint32_t>(c.ins.size() - 1);
      if (edges)
        for (const dig::EventItem& it : ec.items) {
          if (!exprOk(it.expr, r)) return false;
          p.trigs.push_back(Trig{it.expr, 0, it.edge});
        }
    } else {
      if (c.ins.back().op != dig::SOp::EndThread) return refuse("an initial construct that does not end");
      p.kind = Proc::Init;
      p.first = 0;
      p.last = static_cast<uint32_t>(c.ins.size() - 1);
    }
    if (!bodyOk(k, p.first, p.last, r, b, n)) return false;
    uint32_t who = static_cast<uint32_t>(procs.size()) << 1 | 1;
    if (p.kind != Proc::Init) {
      if (p.kind == Proc::Comb && !n.empty()) return refuse("a non-blocking assignment in an always @* block");
      for (uint32_t o : b)
        if (!claim(o, who)) return false;
      for (uint32_t o : n)
        if (!claim(o, who)) return false;
      if (p.kind == Proc::Edge) {
        std::sort(b.begin(), b.end());
        for (uint32_t o : n)
          if (std::binary_search(b.begin(), b.end(), o))
            return refuse("blocking and non-blocking assignments to one variable");
        blockingOf[who] = b;
      }
      if (p.kind == Proc::Comb) {
        // An always @* block runs again whenever the batch settles, the event-driven model only
        // when something it reads changes: the same only if it never reads what it writes
        // before writing all of it (its leading whole assignments).
        std::vector<uint32_t> defined;
        for (uint32_t pc = p.first; pc < p.last; ++pc) {
          const dig::Instr& in = c.ins[pc];
          std::vector<uint32_t> rd, wr;
          if (in.op == dig::SOp::Assign) {
            exprOk(in.b, rd);
            for (uint32_t o : rd)
              if (std::find(b.begin(), b.end(), o) != b.end() &&
                  std::find(defined.begin(), defined.end(), o) == defined.end())
                return refuse("an always @* block that reads `" + std::string(img.strings.str(img.objects[o].name)) +
                              "` before it assigns it");
            const dig::LVal& lv = img.lvals[in.a];
            if (lv.op == dig::LOp::Whole) defined.push_back(g.rep(lv.obj));
            continue;
          }
          for (uint32_t q = pc; q < p.last;
               ++q) {  // past the leading assignments: every read must be of something defined
            const dig::Instr& j = c.ins[q];
            std::vector<uint32_t> rr;
            if (j.op == dig::SOp::Assign || j.op == dig::SOp::JumpIfNot) exprOk(j.b, rr);
            if (j.op == dig::SOp::Case) {
              exprOk(j.a, rr);
              for (uint32_t i = 0; i < img.extra[j.b]; i += 2) exprOk(img.extra[j.b + 1 + i], rr);
            }
            if (j.op == dig::SOp::Assign && img.lvals[j.a].op != dig::LOp::Whole) {  // a part write reads the rest
              std::vector<uint32_t> w2;
              lvalOk(j.a, w2);
              rr.insert(rr.end(), w2.begin(), w2.end());
            }
            for (uint32_t o : rr)
              if (std::find(b.begin(), b.end(), o) != b.end() &&
                  std::find(defined.begin(), defined.end(), o) == defined.end())
                return refuse("an always @* block that may read `" + std::string(img.strings.str(img.objects[o].name)) +
                              "` before it assigns it");
          }
          break;
        }
        // Its own outputs are no input of it.
        std::vector<uint32_t> outside;
        for (uint32_t o : r)
          if (std::find(b.begin(), b.end(), o) == b.end()) outside.push_back(o);
        r = std::move(outside);
        combWritten.insert(combWritten.end(), b.begin(), b.end());
        combs.push_back(Ent{false, static_cast<uint32_t>(procs.size())});
      }
      readsOf[who] = r;
    }
    procs.push_back(std::move(p));
  }
  // A clocked process's blocking writes are its own: nothing else reads them.
  for (auto& [who, b] : blockingOf)
    for (auto& [other, r] : readsOf) {
      if (other == who) continue;
      for (uint32_t o : r)
        if (std::binary_search(b.begin(), b.end(), o))
          return refuse("`" + std::string(img.strings.str(img.objects[o].name)) +
                        "`, written by a blocking assignment in a clocked process, is read elsewhere");
    }
  // The settling order: writers before readers when there is no cycle.
  std::vector<uint32_t> key(combs.size());
  std::unordered_map<uint32_t, uint32_t> entOf;
  for (uint32_t i = 0; i < combs.size(); ++i)
    key[i] = combs[i].assign ? combs[i].id << 1 : combs[i].id << 1 | 1, entOf[key[i]] = i;
  std::vector<std::vector<uint32_t>> next(combs.size());
  std::vector<uint32_t> indeg(combs.size(), 0);
  for (uint32_t i = 0; i < combs.size(); ++i)
    for (uint32_t o : readsOf[key[i]]) {
      auto w = writer.find(o);
      if (w == writer.end()) continue;
      auto e = entOf.find(w->second);
      if (e == entOf.end()) continue;
      next[e->second].push_back(i);
      ++indeg[i];
    }
  std::vector<uint32_t> order, ready;
  for (uint32_t i = combs.size(); i-- > 0;)
    if (!indeg[i]) ready.push_back(i);
  while (!ready.empty()) {
    uint32_t i = ready.back();
    ready.pop_back();
    order.push_back(i);
    for (uint32_t j : next[i])
      if (--indeg[j] == 0) ready.push_back(j);
  }
  if (order.size() == combs.size()) {
    std::vector<Ent> sorted;
    for (uint32_t i : order) sorted.push_back(combs[i]);
    combs = std::move(sorted);
  } else {
    acyclic = false;
  }
  for (Proc& p : procs)
    for (Trig& t : p.trigs) t.prevWord = words++;
  return true;
}

LLVMValueRef BatchGen::wordPtr(uint32_t w) {
  LLVMValueRef at = LLVMBuildAdd(B(), LLVMBuildMul(B(), g.c64(w), stride, ""), idx, "");
  return LLVMBuildGEP2(B(), x.i64, state, &at, 1, "");
}

LLVMValueRef BatchGen::loadWord(uint32_t w) {
  LLVMValueRef v = LLVMBuildLoad2(B(), g.vt, wordPtr(w), "");
  LLVMSetAlignment(v, 8);
  return v;
}

void BatchGen::storeWord(uint32_t w, LLVMValueRef v) {
  LLVMValueRef st = LLVMBuildStore(B(), v, wordPtr(w));
  LLVMSetAlignment(st, 8);
}

LLVMValueRef BatchGen::ones() {
  std::vector<LLVMValueRef> e(W, LLVMConstInt(x.i1, 1, 0));
  return LLVMConstVector(e.data(), W);
}

LLVMValueRef BatchGen::any(LLVMValueRef m) {
  LLVMTypeRef ty = LLVMTypeOf(m);
  const char* name = "llvm.vector.reduce.or";
  LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID(name, std::strlen(name)), &ty, 1);
  LLVMValueRef args[] = {m};
  return LLVMBuildCall2(B(), LLVMFunctionType(x.i1, &ty, 1, 0), f, args, 1, "");
}

void BatchGen::put(uint32_t o, LLVMValueRef nv, LLVMValueRef mask) {
  uint32_t w = word[o];
  LLVMValueRef old = loadWord(w);
  LLVMValueRef v = mask ? LLVMBuildSelect(B(), mask, nv, old, "") : nv;
  storeWord(w, v);
}

void BatchGen::parts(uint32_t l, std::vector<std::array<uint32_t, 3>>& out) {
  const dig::LVal& lv = img.lvals[l];
  if (lv.op == dig::LOp::Concat) {
    for (uint32_t i = img.extra[lv.a]; i-- > 0;) parts(img.extra[lv.a + 1 + i], out);
    return;
  }
  out.push_back({g.rep(lv.obj), lv.op == dig::LOp::Part ? lv.a : 0u, lv.width});
}

void BatchGen::write(uint32_t l, LLVMValueRef v, LLVMValueRef mask, bool nba) {
  std::vector<std::array<uint32_t, 3>> ps;
  parts(l, ps);
  uint32_t pos = 0;
  for (auto [o, lo, w] : ps) {
    LLVMValueRef piece = g.And(pos ? LLVMBuildLShr(B(), v, g.cv(pos), "") : v, g.cv(Gen::maskOf(w)));
    pos += w;
    uint64_t field = Gen::maskOf(w) << lo;
    LLVMValueRef sh = lo ? LLVMBuildShl(B(), piece, g.cv(lo), "") : piece;
    if (nba) {
      LLVMValueRef sel = mask ? LLVMBuildSelect(B(), mask, g.cv(field), g.cv(0), "") : g.cv(field);
      auto [it, isNew] = shadows.try_emplace(o, Shadow{g.cv(0), g.cv(0)});
      if (isNew) shadowOrder.push_back(o);
      it->second.val = g.Or(g.And(it->second.val, g.Not(sel)), g.And(sh, sel));
      it->second.bits = g.Or(it->second.bits, sel);
      continue;
    }
    LLVMValueRef nv = sh;
    if (field != Gen::maskOf(img.objects[o].width)) nv = g.Or(g.And(loadWord(word[o]), g.cv(~field)), sh);
    put(o, nv, mask);
  }
}

void BatchGen::commit() {
  for (uint32_t o : shadowOrder) {
    Shadow s = shadows[o];
    LLVMValueRef old = loadWord(word[o]);
    storeWord(word[o], g.Or(g.And(old, g.Not(s.bits)), g.And(s.val, s.bits)));
  }
  shadows.clear();
  shadowOrder.clear();
}

void BatchGen::body(const Proc& p, LLVMValueRef entry) {
  const dig::Code& c = img.codes[p.code];
  std::vector<LLVMValueRef> m(p.last + 1, nullptr);
  bool all = entry == nullptr;
  LLVMValueRef everyLane = ones();
  m[p.first] = all ? everyLane : entry;
  for (uint32_t pc = p.first; pc < p.last; ++pc) {
    LLVMValueRef mk = m[pc];
    if (!mk) continue;
    LLVMValueRef wm = mk == everyLane ? nullptr : mk;
    const dig::Instr& in = c.ins[pc];
    auto go = [&](uint32_t to, LLVMValueRef lanes) {
      m[to] = m[to] == everyLane ? everyLane : lanes == everyLane && !m[to] ? everyLane : orMask(m[to], lanes);
    };
    switch (in.op) {
      case dig::SOp::Assign:
      case dig::SOp::AssignNB: {
        Val v = g.ex(in.b);
        write(in.a, bits(v, img.exprs[in.b].width), wm, in.op == dig::SOp::AssignNB);
        go(pc + 1, mk);
        break;
      }
      case dig::SOp::JumpIfNot: {
        LLVMValueRef cnd = g.cond(in.b);
        go(pc + 1, LLVMBuildAnd(B(), mk, cnd, ""));
        go(in.a, LLVMBuildAnd(B(), mk, LLVMBuildNot(B(), cnd, ""), ""));
        break;
      }
      case dig::SOp::Jump: go(in.a, mk); break;
      case dig::SOp::Case: {
        Val sv = g.ex(in.a);
        LLVMValueRef left = mk;
        uint32_t items = img.extra[in.b];
        for (uint32_t k = 0; k < items; k += 2) {
          Val iv = g.ex(img.extra[in.b + 1 + k]);
          LLVMValueRef match;
          if (in.flags == 0) {
            match = g.And(LLVMBuildICmp(B(), LLVMIntEQ, sv.a, iv.a, ""), LLVMBuildICmp(B(), LLVMIntEQ, sv.b, iv.b, ""));
          } else {
            LLVMValueRef dont =
                in.flags == 2 ? g.Or(sv.b, iv.b) : g.Or(g.And(g.Not(sv.a), sv.b), g.And(g.Not(iv.a), iv.b));
            match = g.eq0(g.And(g.Or(g.Xor(sv.a, iv.a), g.Xor(sv.b, iv.b)), g.Not(dont)));
          }
          go(img.extra[in.b + 2 + k], LLVMBuildAnd(B(), left, match, ""));
          left = LLVMBuildAnd(B(), left, LLVMBuildNot(B(), match, ""), "");
        }
        go(in.c, left);
        break;
      }
      default: go(pc + 1, mk); break;  // ScopeEnter, ScopeLeave
    }
  }
}

void BatchGen::settleOnce() {
  for (const Ent& e : combs) {
    if (e.assign) {
      const dig::ContAssign& a = img.assigns[e.id];
      write(a.lval, bits(g.ex(a.expr), img.exprs[a.expr].width), nullptr, false);
    } else {
      body(procs[e.id], nullptr);
    }
  }
}

void BatchGen::settle(LLVMValueRef fnv, LLVMValueRef errSlot) {
  if (acyclic) {
    settleOnce();
    return;
  }
  LLVMBasicBlockRef loop = LLVMAppendBasicBlockInContext(x.c, fnv, "settle"),
                    out = LLVMAppendBasicBlockInContext(x.c, fnv, "settled"),
                    again = LLVMAppendBasicBlockInContext(x.c, fnv, "unsettled"),
                    stuck = LLVMAppendBasicBlockInContext(x.c, fnv, "stuck");
  LLVMBasicBlockRef from = LLVMGetInsertBlock(B());
  LLVMBuildBr(B(), loop);
  LLVMPositionBuilderAtEnd(B(), loop);
  LLVMValueRef n = LLVMBuildPhi(B(), x.i32, "passes");
  // A pass changed something when a written word differs from what it was before the pass
  // (not at each write: a block may write a signal twice).
  std::sort(combWritten.begin(), combWritten.end());
  combWritten.erase(std::unique(combWritten.begin(), combWritten.end()), combWritten.end());
  std::vector<LLVMValueRef> before;
  for (uint32_t o : combWritten) before.push_back(loadWord(word[o]));
  settleOnce();
  LLVMValueRef ch = LLVMConstInt(x.i1, 0, 0);
  for (size_t i = 0; i < combWritten.size(); ++i)
    ch = LLVMBuildOr(B(), ch, any(LLVMBuildICmp(B(), LLVMIntNE, loadWord(word[combWritten[i]]), before[i], "")), "");
  LLVMBuildCondBr(B(), ch, again, out);
  LLVMPositionBuilderAtEnd(B(), again);
  LLVMValueRef n1 = LLVMBuildAdd(B(), n, x.ci32(1), "");
  LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntULT, n1, x.ci32(1000), ""), loop, stuck);
  LLVMValueRef in0 = x.ci32(0);
  LLVMAddIncoming(n, &in0, &from, 1);
  LLVMAddIncoming(n, &n1, &again, 1);
  LLVMPositionBuilderAtEnd(B(), stuck);
  LLVMBuildStore(B(), x.ci32(1), errSlot);
  LLVMBuildBr(B(), out);
  LLVMPositionBuilderAtEnd(B(), out);
}

LLVMValueRef BatchGen::function(const std::string& name, bool eval) {
  LLVMTypeRef params[] = {x.i64, x.i64, x.ptr};
  LLVMValueRef fnv = LLVMAddFunction(x.mod, name.c_str(), LLVMFunctionType(x.i32, params, 3, 0));
  LLVMSetLinkage(fnv, LLVMInternalLinkage);
  x.attr(fnv, LLVMAttributeFunctionIndex, "nounwind");
  g.fn = fnv;
  g.h = nullptr;
  LLVMValueRef n = LLVMGetParam(fnv, 0);
  stride = LLVMGetParam(fnv, 1);
  state = LLVMGetParam(fnv, 2);
  LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(x.c, fnv, "entry"),
                    head = LLVMAppendBasicBlockInContext(x.c, fnv, "group"),
                    bodyBB = LLVMAppendBasicBlockInContext(x.c, fnv, "lanes"),
                    done = LLVMAppendBasicBlockInContext(x.c, fnv, "done");
  LLVMPositionBuilderAtEnd(B(), entry);
  LLVMValueRef err = LLVMBuildAlloca(B(), x.i32, "err");
  LLVMBuildStore(B(), x.ci32(0), err);
  LLVMBuildBr(B(), head);
  LLVMPositionBuilderAtEnd(B(), head);
  idx = LLVMBuildPhi(B(), x.i64, "i");
  LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntULT, idx, n, ""), bodyBB, done);
  LLVMPositionBuilderAtEnd(B(), bodyBB);
  if (!eval) {
    for (uint32_t w = 0; w < words; ++w) storeWord(w, g.cv(0));
    for (const Proc& p : procs)
      if (p.kind == Proc::Init) {
        body(p, nullptr);
        commit();
      }
    settle(fnv, err);
    for (const Proc& p : procs)
      for (const Trig& t : p.trigs) storeWord(t.prevWord, bit0(t.expr));
  } else {
    LLVMBasicBlockRef iter = LLVMAppendBasicBlockInContext(x.c, fnv, "iteration"),
                      run = LLVMAppendBasicBlockInContext(x.c, fnv, "edges"),
                      stuck = LLVMAppendBasicBlockInContext(x.c, fnv, "stuck"),
                      quiet = LLVMAppendBasicBlockInContext(x.c, fnv, "quiet");
    LLVMBasicBlockRef from = LLVMGetInsertBlock(B());
    LLVMBuildBr(B(), iter);
    LLVMPositionBuilderAtEnd(B(), iter);
    LLVMValueRef k = LLVMBuildPhi(B(), x.i32, "k");
    settle(fnv, err);
    // Every edge first (all processes see the values before any of them runs).
    std::vector<LLVMValueRef> fire(procs.size(), nullptr);
    LLVMValueRef anyEdge = nullptr;
    for (size_t pi = 0; pi < procs.size(); ++pi)
      for (const Trig& t : procs[pi].trigs) {
        LLVMValueRef cur = bit0(t.expr), prev = loadWord(t.prevWord);
        LLVMValueRef e = t.edge == 1 ? g.And(g.Not(prev), cur) : g.And(prev, g.Not(cur));
        storeWord(t.prevWord, cur);
        LLVMValueRef f = g.ne0(e);
        fire[pi] = orMask(fire[pi], f);
        anyEdge = orMask(anyEdge, f);
      }
    LLVMBasicBlockRef cur = LLVMGetInsertBlock(B());
    if (anyEdge)
      LLVMBuildCondBr(B(), any(anyEdge), run, quiet);
    else
      LLVMBuildBr(B(), quiet);
    LLVMPositionBuilderAtEnd(B(), run);
    for (size_t pi = 0; pi < procs.size(); ++pi)
      if (fire[pi]) {
        // Skip a process no lane triggered.
        LLVMBasicBlockRef go = LLVMAppendBasicBlockInContext(x.c, fnv, "process"),
                          after = LLVMAppendBasicBlockInContext(x.c, fnv, "next");
        LLVMBuildCondBr(B(), any(fire[pi]), go, after);
        LLVMPositionBuilderAtEnd(B(), go);
        // The shadows of non-blocking writes live across processes: in memory-free SSA
        // they would need phis, so each process commits into allocas of its own targets.
        body(procs[pi], fire[pi]);
        stash(fnv);
        LLVMBuildBr(B(), after);
        LLVMPositionBuilderAtEnd(B(), after);
      }
    flush();
    LLVMValueRef k1 = LLVMBuildAdd(B(), k, x.ci32(1), "");
    LLVMBasicBlockRef last = LLVMGetInsertBlock(B());
    LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntULT, k1, x.ci32(1000), ""), iter, stuck);
    LLVMValueRef k0 = x.ci32(0);
    LLVMAddIncoming(k, &k0, &from, 1);
    LLVMAddIncoming(k, &k1, &last, 1);
    LLVMPositionBuilderAtEnd(B(), stuck);
    LLVMBuildStore(B(), x.ci32(1), err);
    LLVMBuildBr(B(), quiet);
    LLVMPositionBuilderAtEnd(B(), quiet);
    (void)cur;
  }
  LLVMValueRef next = LLVMBuildAdd(B(), idx, g.c64(W), "");
  LLVMBasicBlockRef tail = LLVMGetInsertBlock(B());
  LLVMBuildBr(B(), head);
  LLVMValueRef z = g.c64(0);
  LLVMAddIncoming(idx, &z, &entry, 1);
  LLVMAddIncoming(idx, &next, &tail, 1);
  LLVMPositionBuilderAtEnd(B(), done);
  LLVMBuildRet(B(), LLVMBuildLoad2(B(), x.i32, err, ""));
  return fnv;
}

LLVMValueRef BatchGen::entryAlloca(LLVMValueRef fnv, const char* name) {
  LLVMBuilderRef eb = LLVMCreateBuilderInContext(x.c);
  LLVMBasicBlockRef e = LLVMGetEntryBasicBlock(fnv);
  LLVMValueRef first = LLVMGetFirstInstruction(e);
  if (first)
    LLVMPositionBuilderBefore(eb, first);
  else
    LLVMPositionBuilderAtEnd(eb, e);
  LLVMValueRef a = LLVMBuildAlloca(eb, g.vt, name);
  LLVMBuildStore(eb, g.cv(0), a);
  LLVMDisposeBuilder(eb);
  return a;
}

void BatchGen::stash(LLVMValueRef fnv) {
  for (uint32_t o : shadowOrder) {
    auto [it, isNew] = slots.try_emplace(o);
    if (isNew) {
      it->second = {entryAlloca(fnv, "nba"), entryAlloca(fnv, "nbabits")};
      slotOrder.push_back(o);
    }
    Shadow s = shadows[o];
    LLVMBuildStore(B(), s.val, it->second.first);
    LLVMBuildStore(B(), s.bits, it->second.second);
  }
  shadows.clear();
  shadowOrder.clear();
}

void BatchGen::flush() {
  for (uint32_t o : slotOrder) {
    auto [vp, bp] = slots[o];
    LLVMValueRef v = LLVMBuildLoad2(B(), g.vt, vp, ""), b = LLVMBuildLoad2(B(), g.vt, bp, "");
    LLVMValueRef old = loadWord(word[o]);
    storeWord(word[o], g.Or(g.And(old, g.Not(b)), g.And(v, b)));
    LLVMBuildStore(B(), g.cv(0), bp);
  }
}

}  // namespace vams::be::digital
