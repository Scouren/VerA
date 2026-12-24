// Loops of constant length written out (dig/plan.h, unrollLoops): `for (i = 0; i < 8; i = i + 1)
// r[i] <= 0;` is eight assignments. The loop variable's value is followed through the text: a
// variable is known after an assignment of a constant expression, and forgotten where paths
// meet if one of them wrote it.
#include <algorithm>
#include <map>

#include "vams/dig/rewrite.h"
#include "vams/dig/kernel.h"

namespace vams::dig {
namespace {

constexpr size_t kMaxInstrs = 4096;

struct Known final : elab::ExprEval {   // evaluates over the known variables
  const Kernel& k;
  std::map<uint32_t, LogicVec> vars;
  explicit Known(const Kernel& kernel) : ExprEval(kernel.design), k(kernel) {}
  LogicVec readObject(uint32_t obj, uint32_t) override { return vars.at(k.rep(obj)); }
  double readReal(uint32_t, uint32_t) override { return 0.0; }
  Value callFunction(const Expr&) override { return Value{}; }
  Value callSystem(const Expr& e) override {
    Value v;
    pureSysCall(e, v);
    return v;
  }
  bool can(uint32_t e) const {
    const Expr& x = k.exprs[e];
    if (x.isReal()) return false;
    auto list = [&](uint32_t at, uint32_t n) {
      for (uint32_t i = 0; i < n; ++i)
        if (!can(k.extra[at + i])) return false;
      return true;
    };
    switch (x.op) {
      case EOp::Const: return true;
      case EOp::Read: return vars.count(k.rep(x.a)) != 0;
      case EOp::Neg: case EOp::BitNot: case EOp::LogNot: case EOp::RedAnd: case EOp::RedNand: case EOp::RedOr: case EOp::RedNor: case EOp::RedXor:
      case EOp::RedXnor: case EOp::Resize: case EOp::PartSel: return can(x.a);
      case EOp::BitSel: case EOp::IdxPartSel: return can(x.a) && can(x.b);
      case EOp::Repl: return can(x.b);
      case EOp::Concat: return list(x.a + 1, k.extra[x.a]);
      case EOp::Cond: return can(x.a) && can(x.b) && can(x.c);
      case EOp::SysCall: return (static_cast<Sys>(x.a) == Sys::Signed || static_cast<Sys>(x.a) == Sys::Unsigned) && list(x.b + 1, k.extra[x.b]);
      case EOp::ReadElem: case EOp::Call: case EOp::RealConst: case EOp::ToReal: case EOp::ToVec: case EOp::Scope: case EOp::Empty: return false;
      default: return x.c != 2 && can(x.a) && can(x.b);
    }
  }
};

struct Unroller {
  const Kernel& k;
  const Code& c;
  Code& out;
  Known env;
  std::vector<uint32_t> back;                  // per pc: the jump that comes back to it, or 0
  std::vector<std::vector<uint32_t>> writes;   // per pc: the variables it writes
  Rewriter* edit = nullptr;                    // the values known take the place of the variables

  // The statement as it is where `env` stands.
  Instr now(Instr in) {
    if (!edit) return in;
    const std::function<uint32_t(uint32_t)> each = [&](uint32_t id) {
      const elab::Expr e = k.exprs[id];
      if (e.op == EOp::Const || !env.can(id)) return kNone32;
      const uint32_t c1 = edit->constant(env.evalVec(id));
      edit->k.exprs[c1].flags = e.flags, edit->k.exprs[c1].node = e.node;
      return c1;
    };
    auto expr = [&](uint32_t e) { return edit->copy(e, each); };
    if (in.op == SOp::Assign || in.op == SOp::AssignNB || in.op == SOp::JumpIfNot) in.b = expr(in.b);
    if (in.op == SOp::Assign || in.op == SOp::AssignNB) in.a = edit->copyLval(in.a, [](uint32_t o) { return o; }, expr);
    if (in.op == SOp::Case) in.a = expr(in.a);
    return in;
  }

  Unroller(const Kernel& kernel, const Code& code, Code& o) : k(kernel), c(code), out(o), env(kernel), back(code.ins.size(), 0), writes(code.ins.size()) {}

  void targets(uint32_t lval, std::vector<uint32_t>& to) {
    const LVal& l = k.lvals[lval];
    if (l.op == LOp::Concat) {
      for (uint32_t i = 0; i < k.extra[l.a]; ++i) targets(k.extra[l.a + 1 + i], to);
    } else if (l.obj != kNone32) {
      to.push_back(k.rep(l.obj));
    }
  }
  void forget(uint32_t from, uint32_t to) {
    for (uint32_t pc = from; pc < to; ++pc)
      for (uint32_t o : writes[pc]) env.vars.erase(o);
  }
  // Copies [from, to); a jump to `to` goes to what follows the copy.
  bool range(uint32_t from, uint32_t to) {
    std::vector<uint32_t> at(to - from + 1, kNone32);
    std::vector<std::pair<uint32_t, uint32_t>> forward;   // (source, target) of the jumps copied so far
    const size_t begin = out.ins.size();
    std::vector<std::pair<size_t, uint32_t>> cases;       // copies of a Case: its table is relocated below
    for (uint32_t pc = from; pc < to;) {
      if (out.ins.size() > kMaxInstrs) return false;
      for (auto& [s, t] : forward)
        if (t == pc) forget(s, pc);
      at[pc - from] = static_cast<uint32_t>(out.ins.size());
      const Instr in = c.ins[pc];
      if (back[pc]) {   // a loop: [pc] is its test, [back] its jump back
        const uint32_t end = back[pc];
        int64_t left = -1;
        if (in.op == SOp::RepeatTest) {
          if (pc == from || c.ins[pc - 1].op != SOp::RepeatBegin || !env.can(c.ins[pc - 1].b)) return false;
          if (!env.evalInt(c.ins[pc - 1].b, left) || left < 0) left = 0;
          if (in.a != end + 1) return false;
        } else if (in.op != SOp::JumpIfNot || in.a != end + 1) {
          return false;
        }
        for (size_t turns = 0;; ++turns) {
          if (turns > kMaxInstrs) return false;
          if (left >= 0) {
            if (left-- == 0) break;
          } else {
            if (!env.can(in.b)) return false;
            if (env.evalCond(in.b) != Bit::One) break;
          }
          if (!range(pc + 1, end) || out.ins.size() > kMaxInstrs) return false;
        }
        pc = end + 1;
        continue;
      }
      switch (in.op) {
        case SOp::RepeatBegin: break;   // its count is read at the test
        case SOp::RepeatTest: return false;
        case SOp::Jump:
        case SOp::JumpIfNot:
          if (in.a <= pc || in.a > to) return false;
          forward.emplace_back(pc, in.a);
          out.ins.push_back(now(in));
          break;
        case SOp::Case: {
          if (in.c <= pc || in.c > to) return false;
          forward.emplace_back(pc, in.c);
          for (uint32_t i = 0; i < k.extra[in.b]; i += 2) {
            uint32_t t = k.extra[in.b + 2 + i];
            if (t <= pc || t > to) return false;
            forward.emplace_back(pc, t);
          }
          cases.emplace_back(out.ins.size(), pc);
          out.ins.push_back(now(in));
          break;
        }
        case SOp::Assign: {
          const LVal l = k.lvals[in.a];
          bool known = l.op == LOp::Whole && !l.isReal && l.obj != kNone32 && l.index == kNone32 && !k.objects[k.rep(l.obj)].isAuto && env.can(in.b);
          LogicVec v;
          if (known) v = lv::resize(env.evalVec(in.b), l.width, false);
          const Instr mine = now(in);
          for (uint32_t o : writes[pc]) env.vars.erase(o);
          if (known) env.vars[k.rep(l.obj)] = std::move(v);
          out.ins.push_back(mine);
          break;
        }
        default: {
          const Instr mine = now(in);
          for (uint32_t o : writes[pc]) env.vars.erase(o);
          out.ins.push_back(mine);
          break;
        }
      }
      ++pc;
    }
    for (auto& [s, t] : forward)
      if (t == to) forget(s, to);
    at[to - from] = static_cast<uint32_t>(out.ins.size());
    // Copies of inner loops jump inside themselves and are relocated already: only this range's own.
    for (uint32_t pc = from; pc < to; ++pc) {
      const uint32_t n = at[pc - from];
      if (n == kNone32 || n < begin || back[pc]) continue;
      const Instr& in = c.ins[pc];
      if (in.op == SOp::Jump || in.op == SOp::JumpIfNot) out.ins[n].a = at[in.a - from];
      if (in.op == SOp::ScopeEnter && in.b >= from && in.b <= to) out.ins[n].b = at[in.b - from];
    }
    for (auto& [n, pc] : cases) {
      const Instr& in = c.ins[pc];
      std::vector<uint32_t> table(k.extra.begin() + in.b, k.extra.begin() + in.b + 1 + k.extra[in.b]);
      for (uint32_t i = 0; i < table[0]; i += 2) table[2 + i] = at[table[2 + i] - from];
      out.ins[n].c = at[in.c - from];
      out.ins[n].b = static_cast<uint32_t>(out.caseTables.size());
      out.caseTables.push_back(std::move(table));
    }
    return true;
  }
};

}  // namespace

bool unrollLoops(const Kernel& k, const Code& c, Code& out, Rewriter* edit) {
  out = Code();
  Unroller u(k, c, out);
  u.edit = edit;
  const uint32_t last = static_cast<uint32_t>(c.ins.size()) - 1;   // `always @(...) body`: 0 waits, the last jumps back to it
  for (uint32_t pc = 1; pc < last; ++pc) {
    const Instr& in = c.ins[pc];
    if (in.op == SOp::Jump && in.a <= pc) {
      if (in.a == 0 || u.back[in.a]) return false;
      u.back[in.a] = pc;
    }
    if (in.op == SOp::Assign || in.op == SOp::AssignTemp) u.targets(in.a, u.writes[pc]);
  }
  out.ins.push_back(c.ins[0]);
  if (!u.range(1, last)) return false;
  out.ins.push_back(c.ins[last]);
  return true;
}

uint32_t selector(const Kernel& k, uint32_t expr) {
  while (k.exprs[expr].op == EOp::Resize && !k.exprs[expr].isSigned() && k.exprs[k.exprs[expr].a].width <= k.exprs[expr].width && !k.exprs[k.exprs[expr].a].isReal()) expr = k.exprs[expr].a;
  return expr;
}

}  // namespace vams::dig
