// Loops of constant length written out (dig/plan.h, unrollLoops): `for (i = 0; i < 8; i = i + 1)
// r[i] <= 0;` is eight assignments. The loop variable's value is followed through the text: a
// variable is known after an assignment of a constant expression, and forgotten where paths
// meet if one of them wrote it. A loop whose length the text does not give (`while (b != 0)`) stays one: its test, its
// body once, and a jump back to the test (`backJump`).
#include <algorithm>
#include <map>

#include "vams/dig/rewrite.h"
#include "vams/dig/kernel.h"

namespace vams::dig {
namespace {

constexpr size_t kMaxInstrs = 4096;  // that loops may make of a body; a long body without loops is taken as it is

struct Known final : elab::ExprEval {  // evaluates over the known variables
  const Kernel& k;
  std::map<uint32_t, LogicVec> vars;
  uint64_t ever = 0;  // bit o % 64 for each variable o that has been in `vars`: most that are written never were
  bool may(uint32_t obj) const { return ever >> obj % 64 & 1; }
  void learn(uint32_t obj, LogicVec v) {
    ever |= uint64_t(1) << obj % 64;
    vars[obj] = std::move(v);
  }
  void forget(const std::vector<uint32_t>& written) {
    for (uint32_t o : written)
      if (may(o)) vars.erase(o);
  }
  explicit Known(const Kernel& kernel) : ExprEval(kernel.design), k(kernel) {}
  LogicVec readObject(uint32_t obj, uint32_t) override { return vars.at(k.rep(obj)); }
  double readReal(uint32_t, uint32_t) override { return 0.0; }
  Value callFunction(const Expr&) override { return Value{}; }
  Value callSystem(uint32_t expr) override {
    Value v;
    pureSysCall(k.exprs[expr], v);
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
      case EOp::Read: return may(k.rep(x.a)) && vars.contains(k.rep(x.a));
      case EOp::Neg:
      case EOp::BitNot:
      case EOp::LogNot:
      case EOp::RedAnd:
      case EOp::RedNand:
      case EOp::RedOr:
      case EOp::RedNor:
      case EOp::RedXor:
      case EOp::RedXnor:
      case EOp::Resize:
      case EOp::PartSel: return can(x.a);
      case EOp::BitSel:
      case EOp::IdxPartSel: return can(x.a) && can(x.b);
      case EOp::Repl: return can(x.b);
      case EOp::Concat: return list(x.a + 1, k.extra[x.a]);
      case EOp::Cond: return can(x.a) && can(x.b) && can(x.c);
      case EOp::SysCall:
        return (static_cast<Sys>(x.a) == Sys::Signed || static_cast<Sys>(x.a) == Sys::Unsigned) &&
               list(x.b + 1, k.extra[x.b]);
      case EOp::ReadElem:
      case EOp::Call:
      case EOp::RealConst:
      case EOp::ToReal:
      case EOp::ToVec:
      case EOp::Scope:
      case EOp::Empty:
      case EOp::Resolve: return false;
      default: return x.c != 2 && can(x.a) && can(x.b);
    }
  }
};

struct Unroller {
  const Kernel& k;
  const Code& c;
  Code& out;
  Known env;
  std::vector<uint32_t> back;                 // per pc: the jump that comes back to it, or 0
  std::vector<std::vector<uint32_t>> writes;  // per pc: the variables it writes
  Rewriter* edit = nullptr;                   // the values known take the place of the variables
  uint32_t depth = 0;                         // loops written out around this place ...
  size_t made = 0;                            // ... and the instructions copied there
  std::vector<std::pair<size_t, uint32_t>>
      leaving;  // jumps that leave the loops they stand in: a place in `out`, their target in `c`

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
    auto expr = [&](uint32_t e) {
      return edit->copy(e, each);
    };
    if (in.op == SOp::Assign || in.op == SOp::Show || in.op == SOp::AssignNB || in.op == SOp::JumpIfNot)
      in.b = expr(in.b);
    if (in.op == SOp::Assign || in.op == SOp::AssignNB) in.a = edit->copyLval(in.a, [](uint32_t o) { return o; }, expr);
    if (in.op == SOp::Case) in.a = expr(in.a);
    return in;
  }

  Unroller(const Kernel& kernel, const Code& code, Code& o)
      : k(kernel), c(code), out(o), env(kernel), back(code.ins.size(), 0), writes(code.ins.size()) {}

  void targets(uint32_t lval, std::vector<uint32_t>& to) {
    const LVal& l = k.lvals[lval];
    if (l.op == LOp::Concat) {
      for (uint32_t i = 0; i < k.extra[l.a]; ++i) targets(k.extra[l.a + 1 + i], to);
    } else if (l.obj != kNone32) {
      to.push_back(k.rep(l.obj));
    }
  }
  void forget(uint32_t from, uint32_t to) {
    if (env.vars.empty()) return;
    for (uint32_t pc = from; pc < to; ++pc) env.forget(writes[pc]);
  }
  // The turns of the loop [pc, end], one after the other. False: their number is not known, or too large.
  bool turns(uint32_t pc, uint32_t end) {
    const Instr in = c.ins[pc];
    int64_t left = -1;
    if (in.op == SOp::RepeatTest) {
      if (c.ins[pc - 1].op != SOp::RepeatBegin || !env.can(c.ins[pc - 1].b)) return false;
      if (!env.evalInt(c.ins[pc - 1].b, left) || left < 0) left = 0;
      if (in.a != end + 1) return false;
    } else if (in.op != SOp::JumpIfNot || in.a != end + 1) {
      return false;
    }
    for (size_t n = 0;; ++n) {
      if (n > kMaxInstrs) return false;
      if (left >= 0) {
        if (left-- == 0) return true;
      } else {
        if (!env.can(in.b)) return false;
        if (env.evalCond(in.b) != Bit::One) return true;
      }
      if (!range(pc + 1, end) || made > kMaxInstrs) return false;
    }
  }
  // Copies [from, to); a jump to `to` goes to what follows the copy.
  bool range(uint32_t from, uint32_t to) {
    std::vector<uint32_t> at(to - from + 1, kNone32);
    // Per target of the jumps copied so far, the first one: what is written from there on is not known at the target.
    std::vector<uint32_t> source(to - from + 1, kNone32);
    auto jump = [&](uint32_t pc, uint32_t target) {
      source[target - from] = std::min(source[target - from], pc);
    };
    const size_t begin = out.ins.size();
    std::vector<std::pair<size_t, uint32_t>> cases;  // copies of a Case: its table is relocated below
    for (uint32_t pc = from; pc < to;) {
      if (made > kMaxInstrs) return false;
      if (source[pc - from] != kNone32) forget(source[pc - from], pc);
      at[pc - from] = static_cast<uint32_t>(out.ins.size());
      const Instr in = c.ins[pc];
      if (back[pc]) {  // a loop: [pc] is its test, [back] its jump back
        const uint32_t end = back[pc];
        const size_t insWere = out.ins.size(), tablesWere = out.caseTables.size(), madeWas = made,
                     leavingWere = leaving.size();
        const std::map<uint32_t, LogicVec> varsWere = env.vars;
        ++depth;
        const bool all = turns(pc, end);
        --depth;
        if (!all) {
          if (in.op != SOp::JumpIfNot || in.a != end + 1 || madeWas > kMaxInstrs) return false;
          out.ins.resize(insWere), out.caseTables.resize(tablesWere), made = madeWas, env.vars = varsWere,
                                                                      leaving.resize(leavingWere);
          forget(pc, end);  // what it writes is not known at its head
          const Instr head = now(in);
          out.ins.push_back(head);
          if (!range(pc + 1, end) || leaving.size() != leavingWere) return false;
          Instr again = c.ins[end];
          again.a = static_cast<uint32_t>(insWere);
          out.ins.push_back(again);
          out.ins[insWere].a = static_cast<uint32_t>(out.ins.size());
          forget(pc, end);
        }
        for (size_t i = leavingWere; i < leaving.size(); ++i)
          if (leaving[i].second <= to) jump(pc, leaving[i].second);
        pc = end + 1;
        continue;
      }
      if (depth) ++made;
      switch (in.op) {
        case SOp::RepeatBegin: break;  // its count is read at the test
        case SOp::RepeatTest: return false;
        case SOp::Show:  // (to its place in a body, not in the copy that the plan and the kernels go by)
          if (edit) out.ins.push_back(now(in));
          break;
        case SOp::Jump:
        case SOp::JumpIfNot:
          if (in.op == SOp::Jump && in.a > to && depth) {
            leaving.emplace_back(out.ins.size(), in.a);
            out.ins.push_back(in);
            break;
          }
          if (in.a <= pc || in.a > to) return false;
          jump(pc, in.a);
          out.ins.push_back(now(in));
          break;
        case SOp::Case: {
          if (in.c <= pc || in.c > to) return false;
          jump(pc, in.c);
          for (uint32_t i = 0; i < k.extra[in.b]; i += 2) {
            uint32_t t = k.extra[in.b + 2 + i];
            if (t <= pc || t > to) return false;
            jump(pc, t);
          }
          cases.emplace_back(out.ins.size(), pc);
          out.ins.push_back(now(in));
          break;
        }
        case SOp::Assign: {
          const LVal l = k.lvals[in.a];
          bool known = l.op == LOp::Whole && !l.isReal && l.obj != kNone32 && l.index == kNone32 &&
                       !k.objects[k.rep(l.obj)].isAuto && env.can(in.b);
          LogicVec v;
          if (known) v = lv::resize(env.evalVec(in.b), l.width, false);
          const Instr mine = now(in);
          env.forget(writes[pc]);
          if (known) env.learn(k.rep(l.obj), std::move(v));
          out.ins.push_back(mine);
          break;
        }
        default: {
          const Instr mine = now(in);
          env.forget(writes[pc]);
          out.ins.push_back(mine);
          break;
        }
      }
      ++pc;
    }
    if (source[to - from] != kNone32) forget(source[to - from], to);
    at[to - from] = static_cast<uint32_t>(out.ins.size());
    // Copies of inner loops jump inside themselves and are relocated already: only this range's own.
    for (uint32_t pc = from; pc < to; ++pc) {
      const uint32_t n = at[pc - from];
      if (n == kNone32 || n < begin || back[pc]) continue;
      const Instr& in = c.ins[pc];
      if ((in.op == SOp::Jump || in.op == SOp::JumpIfNot) && in.a <= to) out.ins[n].a = at[in.a - from];
      if (in.op == SOp::ScopeEnter && in.b >= from && in.b <= to) out.ins[n].b = at[in.b - from];
    }
    std::erase_if(leaving, [&](const std::pair<size_t, uint32_t>& x) {
      if (x.second < from || x.second > to || x.first < begin) return false;
      out.ins[x.first].a = at[x.second - from];
      return true;
    });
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
  const uint32_t last =
      static_cast<uint32_t>(c.ins.size()) - 1;  // `always @(...) body`: 0 waits, the last jumps back to it
  bool asIs = true;                             // registers alone: no loop, and nothing that is known on the way
  for (uint32_t pc = 1; pc < last && asIs; ++pc)
    asIs = c.ins[pc].op == SOp::AssignNB ||
           ((c.ins[pc].op == SOp::Jump || c.ins[pc].op == SOp::JumpIfNot) && c.ins[pc].a > pc && c.ins[pc].a <= last);
  if (asIs) {
    out.ins = c.ins;
    return true;
  }
  Unroller u(k, c, out);
  u.edit = edit;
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

bool backJump(const Code& flat, uint32_t pc) {
  const Instr& in = flat.ins[pc];
  return in.op == SOp::Jump && !(in.flags & 1) && in.a && in.a < pc && flat.ins[in.a].op == SOp::JumpIfNot &&
         flat.ins[in.a].a == pc + 1;
}

uint32_t selector(const Kernel& k, uint32_t expr) {
  while (k.exprs[expr].op == EOp::Resize && !k.exprs[expr].isSigned() &&
         k.exprs[k.exprs[expr].a].width <= k.exprs[expr].width && !k.exprs[k.exprs[expr].a].isReal())
    expr = k.exprs[expr].a;
  return expr;
}

}  // namespace vams::dig
