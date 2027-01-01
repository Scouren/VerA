// CardOnly (card_only.h): what the parameters and the temperature alone decide, and what of a module's state only seems to be kept.
#include <algorithm>
#include <memory>
#include <numeric>
#include <utility>
#include <vector>

#include "card_only.h"
#include "setup_plan.h"

namespace vams::be {

ControlDeps::ControlDeps(const ir::Body& b) : body(b), pdom(b, true) {
  const uint32_t nb = static_cast<uint32_t>(b.blocks.size());
  direct.assign(nb, {});
  memo.assign(nb, {});
  done.assign(nb, 0);
  for (uint32_t s = 0; s < nb; ++s)
    for (uint32_t a : b.blocks[s].pred) {  // edge a -> s
      if (a == kNone32 || a >= nb) continue;
      uint32_t stop = pdom.idom[a];
      for (uint32_t v = s; v != kNone32 && v != stop && v < nb && pdom.reached(v); v = pdom.idom[v])
        if (!std::ranges::contains(direct[v], a)) direct[v].push_back(a);
    }
}

const std::vector<uint32_t>& ControlDeps::of(uint32_t blk) {
  if (done[blk]) return memo[blk];
  done[blk] = 1;
  std::vector<uint32_t> out, todo = direct[blk];
  while (!todo.empty()) {
    uint32_t a = todo.back();
    todo.pop_back();
    if (std::ranges::contains(out, a)) continue;
    out.push_back(a);
    for (uint32_t c : direct[a]) todo.push_back(c);
  }
  memo[blk] = std::move(out);
  return memo[blk];
}

bool CardOnly::operator()(uint32_t i) {
  if (i == kNone32 || i >= memo.size()) return false;
  if (memo[i] >= 0) return memo[i] != 0;
  memo[i] = 0;  // a cycle (through a phi) is not card-only
  const ir::Inst& in = m.body.insts[i];
  bool ok = false;
  switch (static_cast<AOp>(in.op)) {
    case AOp::Const:
    case AOp::Param: ok = true; break;
    case AOp::Phi: ok = phi(i, in); break;
    case AOp::SysQuery:
      ok = static_cast<Builtin>(in.a) == Builtin::Temperature || static_cast<Builtin>(in.a) == Builtin::Vt;
      break;
    case AOp::Neg:
    case AOp::IntToReal:
    case AOp::RealToInt:
    case AOp::LogNot:
    case AOp::BitNot: ok = (*this)(in.a); break;
    case AOp::Add:
    case AOp::Sub:
    case AOp::Mul:
    case AOp::Div:
    case AOp::Mod:
    case AOp::Pow:
    case AOp::CmpLt:
    case AOp::CmpLe:
    case AOp::CmpGt:
    case AOp::CmpGe:
    case AOp::CmpEq:
    case AOp::CmpNe:
    case AOp::LogAnd:
    case AOp::LogOr:
    case AOp::BitAnd:
    case AOp::BitOr:
    case AOp::BitXor: ok = (*this)(in.a) && (*this)(in.b); break;
    case AOp::Select: ok = (*this)(in.a) && (*this)(in.b) && (*this)(in.c); break;
    case AOp::Call: ok = (*this)(in.b) && (in.c == kNone32 || (*this)(in.c)); break;
    case AOp::Arg: ok = in.a == kNone32 || (*this)(in.a); break;
    case AOp::CallOp: ok = atInitialStep && isInitialStep(i); break;
    case AOp::Load: ok = atInitialStep && freshState && plainLoad(m, in); break;
    case AOp::CallN: {
      Builtin b = static_cast<Builtin>(in.a);
      if (!isPureMath(b) && b != Builtin::ParamGiven && b != Builtin::PortConnected && b != Builtin::Vt &&
          b != Builtin::Temperature &&
          !(simparams && b == Builtin::Simparam && (numberWithDefault(m, in) || numberOrError(m, in))))
        break;
      ok = true;
      for (uint32_t c = in.b; c != kNone32 && ok; c = m.body.insts[c].b) ok = (*this)(c);
      break;
    }
    default: break;
  }
  memo[i] = ok ? 1 : 0;
  return ok;
}

// A phi is the card's when its inputs are and every branch that decides between them.
bool CardOnly::runs(uint32_t block) {
  if (!on) on = std::make_shared<ControlDeps>(m.body);
  for (uint32_t a : on->of(block)) {
    const ir::Inst& br = m.body.insts[m.body.blocks[a].first + m.body.blocks[a].count - 1];
    if (static_cast<AOp>(br.op) == AOp::CondBr && !(*this)(br.a)) return false;
  }
  return true;
}

bool CardOnly::settled(uint32_t i, const ir::Inst& in) {
  const auto& insts = m.body.insts;
  if (atInitialStep || in.b >= insts.size() || static_cast<AOp>(insts[in.b].op) != AOp::Load ||
      insts[in.b].b != kNone32)
    return false;
  if (storedOnce.empty()) {
    storedOnce.assign(m.memory.size(), kNone32);
    std::vector<uint8_t> stores(m.memory.size(), 0);
    for (const ir::Inst& s : insts)
      if (static_cast<AOp>(s.op) == AOp::Store) storedOnce[s.a] = stores[s.a]++ == 0 && s.b == kNone32 ? s.c : kNone32;
  }
  if (storedOnce[insts[in.b].a] != i) return false;
  if (!on) on = std::make_shared<ControlDeps>(m.body);
  const auto blk = std::ranges::upper_bound(m.body.blocks, i, {}, &ir::Block::first) - 1;
  const uint32_t self = static_cast<uint32_t>(blk - m.body.blocks.begin());
  const std::vector<uint32_t> own = on->of(self);
  bool event = false;
  for (uint32_t p : blk->pred) {
    if (p == kNone32) return false;
    std::vector<uint32_t> deciding = on->of(p);
    deciding.push_back(p);
    for (uint32_t a : deciding) {
      if (std::ranges::contains(own, a)) continue;
      const ir::Inst& br = insts[m.body.blocks[a].first + m.body.blocks[a].count - 1];
      if (static_cast<AOp>(br.op) != AOp::CondBr) continue;
      if (!isInitialStep(br.a) || br.b == self) return false;
      event = true;
    }
  }
  if (!event) return false;
  if (!initial)
    initial = std::make_shared<CardOnly>(m, true), initial->on = on, initial->freshState = freshState,
    initial->simparams = simparams;
  return (*initial)(in.a);
}

bool CardOnly::phi(uint32_t i, const ir::Inst& in) {
  return settled(i, in) || ((*this)(in.a) && (*this)(in.b) && chooses(i));
}

bool CardOnly::chooses(uint32_t i) {
  if (!on) on = std::make_shared<ControlDeps>(m.body);
  auto blk = std::ranges::upper_bound(m.body.blocks, i, {}, &ir::Block::first) - 1;
  const std::vector<uint32_t> own = on->of(static_cast<uint32_t>(blk - m.body.blocks.begin()));
  for (uint32_t p : blk->pred) {
    if (p == kNone32) return false;
    std::vector<uint32_t> deciding = on->of(p);
    deciding.push_back(p);  // its own terminator, if that branches
    for (uint32_t a : deciding) {
      if (std::ranges::contains(own, a)) continue;
      const ir::Inst& br = m.body.insts[m.body.blocks[a].first + m.body.blocks[a].count - 1];
      if (static_cast<AOp>(br.op) == AOp::CondBr && !(*this)(br.a)) return false;
    }
  }
  return true;
}

std::vector<uint8_t> settledPhis(const AmirModule& m, bool freshState, bool simparams) {
  std::vector<uint8_t> is(m.body.insts.size(), 0);
  CardOnly cardOnly(m);
  cardOnly.freshState = freshState, cardOnly.simparams = simparams;
  for (uint32_t i = 0; i < is.size(); ++i)
    if (const ir::Inst& in = m.body.insts[i]; in.op == ir::kOpPhi) is[i] = cardOnly.settled(i, in);
  return is;
}

std::vector<uint8_t> reachedByThePoint(const AmirModule& m, Reach reach) {
  const std::vector<ir::Inst>& insts = m.body.insts;
  ControlDeps on(m.body);
  std::vector<uint8_t> is(insts.size(), 0), variable = storedFirst(m);
  for (uint8_t& v : variable) v = !v;  // one that is not stored first has what the last point left
  auto runsByIt = [&](uint32_t block) {
    return std::ranges::any_of(on.of(block), [&](uint32_t a) {
      const ir::Inst& last = insts[m.body.blocks[a].first + m.body.blocks[a].count - 1];
      return static_cast<AOp>(last.op) == AOp::CondBr && is[last.a];
    });
  };
  auto comes = [&](const ir::Inst& in) -> bool {
    bool by = false;
    eachOperand(in, [&](uint32_t v) { by = by || is[v]; });
    switch (static_cast<AOp>(in.op)) {
      case AOp::Potential:
      case AOp::FlowUnknown:
      case AOp::FlowProbe:
      case AOp::FlowProbeKeyed:
      case AOp::CallOp:
      case AOp::Ddt: return true;
      case AOp::SysQuery:
        return reach == Reach::Point && static_cast<Builtin>(in.a) != Builtin::Temperature &&
               static_cast<Builtin>(in.a) != Builtin::Vt;
      case AOp::CallN: {
        const Builtin b = static_cast<Builtin>(in.a);
        return by || !(isPureMath(b) || b == Builtin::ParamGiven || b == Builtin::PortConnected || b == Builtin::Vt ||
                       b == Builtin::Temperature ||
                       (reach == Reach::Unknowns && (b == Builtin::Mfactor || b == Builtin::Analysis)) ||
                       (b == Builtin::Simparam && (numberWithDefault(m, in) || numberOrError(m, in))));
      }
      case AOp::Load: return by || variable[in.a];
      default: return by;
    }
  };
  for (bool more = true; more;) {  // (a mark is never taken back)
    more = false;
    for (uint32_t k = 0; k < m.body.blocks.size(); ++k) {
      const ir::Block& b = m.body.blocks[k];
      const bool runs = runsByIt(k);
      for (uint32_t i = b.first; i < b.first + b.count; ++i) {
        const ir::Inst& in = insts[i];
        uint8_t* mark = &is[i];
        bool now = comes(in);
        if (static_cast<AOp>(in.op) == AOp::Store) mark = &variable[in.a], now = now || runs;
        if (in.op == ir::kOpPhi)
          for (uint32_t from : b.pred)
            if (from != kNone32 && !now) {
              const ir::Inst& last = insts[m.body.blocks[from].first + m.body.blocks[from].count - 1];
              now = runsByIt(from) || (static_cast<AOp>(last.op) == AOp::CondBr && is[last.a]);
            }
        if (now && !*mark) *mark = 1, more = true;
      }
    }
  }
  return is;
}

std::vector<uint8_t> blocksOfTheCard(const AmirModule& m, Reach by) {
  const std::vector<uint8_t> reached = reachedByThePoint(m, by);
  ControlDeps on(m.body);
  std::vector<uint8_t> is(m.body.blocks.size(), 0);
  for (uint32_t k = 0; k < is.size(); ++k)
    is[k] = std::ranges::none_of(on.of(k), [&](uint32_t a) {
      const ir::Inst& last = m.body.insts[m.body.blocks[a].first + m.body.blocks[a].count - 1];
      return static_cast<AOp>(last.op) == AOp::CondBr && reached[last.a];
    });
  return is;
}

bool straightInTheUnknowns(const AmirModule& m) {
  const std::vector<ir::Inst>& insts = m.body.insts;
  const std::vector<uint8_t> reached = reachedByThePoint(m, Reach::Unknowns),
                             fixed = blocksOfTheCard(m, Reach::Unknowns);
  std::vector<uint8_t> straight(insts.size(), 1);
  auto isStraight = [&](uint32_t block, const ir::Inst& in) {
    switch (static_cast<AOp>(in.op)) {
      case AOp::Potential:
      case AOp::FlowUnknown: return true;
      case AOp::CallN:  // (a noise is 0 but where it is asked for)
        return static_cast<Builtin>(in.a) == Builtin::WhiteNoise ||
               static_cast<Builtin>(in.a) == Builtin::FlickerNoise ||
               static_cast<Builtin>(in.a) == Builtin::NoiseTable ||
               static_cast<Builtin>(in.a) == Builtin::NoiseTableLog;
      case AOp::Neg:
      case AOp::Ddt: return straight[in.a] != 0;
      case AOp::Add:
      case AOp::Sub: return in.type == Type::Real && straight[in.a] && straight[in.b];
      case AOp::Mul: return (!reached[in.a] && straight[in.b]) || (!reached[in.b] && straight[in.a]);
      case AOp::Div: return !reached[in.b] && straight[in.a];
      case AOp::Select: return !reached[in.a] && straight[in.b] && straight[in.c];
      case AOp::Phi: {
        bool all = true;
        eachOperand(in, [&](uint32_t v) { all = all && straight[v]; });
        for (uint32_t from : m.body.blocks[block].pred) {
          if (from == kNone32) continue;
          const ir::Inst& last = insts[m.body.blocks[from].first + m.body.blocks[from].count - 1];
          all = all && fixed[from] && !(static_cast<AOp>(last.op) == AOp::CondBr && reached[last.a]);
        }
        return all;
      }
      default: return false;
    }
  };
  const std::vector<uint32_t> blockOf = blocksOf(m.body);
  for (bool more = true; more;) {  // (a mark is never given back)
    more = false;
    for (uint32_t i = 0; i < insts.size(); ++i)
      if (straight[i] && reached[i] && !isStraight(blockOf[i], insts[i])) straight[i] = 0, more = true;
  }
  for (uint32_t i = 0; i < insts.size(); ++i) {
    const ir::Inst& in = insts[i];
    const auto task = static_cast<SysTask>(in.a);
    const bool adds = isContribution(static_cast<AOp>(in.op)),
               stops = static_cast<AOp>(in.op) == AOp::SysTask &&
                       (task == SysTask::Fatal || task == SysTask::Finish || task == SysTask::Stop);
    if ((adds || stops) && !fixed[blockOf[i]]) return false;
    if (adds && !straight[in.c]) return false;
  }
  for (uint32_t k = 0; k < m.body.blocks.size(); ++k)  // the head of a loop that too many rounds may end
    if (m.body.blocks[k].pred[1] != kNone32 && m.body.blocks[k].pred[1] >= k && !fixed[k]) return false;
  return true;
}

std::unique_ptr<AmirModule> withoutIdleState(const AmirModule& m) {
  const auto& insts = m.body.insts;
  const uint32_t n = static_cast<uint32_t>(insts.size());
  struct Var {
    uint32_t loads = 0, stores = 0, store = kNone32;
  };
  std::vector<Var> vars(m.memory.size());
  bool any = false;
  for (uint32_t i = 0; i < n; ++i) {
    const AOp op = static_cast<AOp>(insts[i].op);
    if (op == AOp::Load) ++vars[insts[i].a].loads, any = true;
    if (op == AOp::Store) ++vars[insts[i].a].stores, vars[insts[i].a].store = i;
  }
  if (!any) return nullptr;
  std::vector<uint32_t> first(n + 1, 0), users;  // the users of value v: users[first[v] .. first[v + 1])
  for (const ir::Inst& in : insts) eachOperand(in, [&](uint32_t v) { ++first[v + 1]; });
  std::partial_sum(first.begin(), first.end(), first.begin());
  users.resize(first[n]);
  std::vector<uint32_t> at(first.begin(), first.end() - 1);
  for (uint32_t i = 0; i < n; ++i) eachOperand(insts[i], [&](uint32_t v) { users[at[v]++] = i; });
  CardOnly cardOnly(m);
  std::vector<uint32_t> seen(n, kNone32), idle;
  const uint32_t last = m.body.blocks.back().first;
  for (uint32_t i = 0; i < n; ++i) {
    const ir::Inst& in = insts[i];
    if (static_cast<AOp>(in.op) != AOp::Load || in.b != kNone32) continue;
    const AmirModule::MemoryVar& mv = m.memory[in.a];
    const Var& var = vars[in.a];
    if (mv.count != 1 || mv.type == Type::String || var.loads != 1 || var.stores > 1 ||
        (var.stores == 1 && (var.store < last || insts[var.store].b != kNone32)))
      continue;
    const uint32_t left = var.stores ? insts[var.store].c : i;  // what an evaluation leaves in it
    // Everything between the load and `left` chooses by the card, and nothing else looks at it.
    std::vector<uint32_t> work{i};
    seen[i] = i;
    bool ok = true;
    while (!work.empty() && ok) {
      const uint32_t v = work.back();
      work.pop_back();
      if (v == left) continue;
      for (uint32_t k = first[v]; k < first[v + 1] && ok; ++k) {
        const uint32_t u = users[k];
        const ir::Inst& user = insts[u];
        ok = (user.op == ir::kOpPhi && user.a < u && user.b < u && cardOnly.chooses(u)) ||
             (static_cast<AOp>(user.op) == AOp::Select && user.a != v && cardOnly(user.a));
        if (ok && seen[u] != i) seen[u] = i, work.push_back(u);
      }
    }
    if (ok) idle.push_back(i);
  }
  if (idle.empty()) return nullptr;
  auto out = std::make_unique<AmirModule>(m);
  for (uint32_t i : idle) {
    ir::Inst& in = out->body.insts[i];
    const std::vector<double>& init = m.memory[in.a].init;
    in = ir::Inst{static_cast<uint8_t>(AOp::Const),          in.type, 0,
                  static_cast<uint32_t>(out->consts.size()), kNone32, kNone32};
    out->consts.push_back(init.empty() ? 0.0 : init[0]);
  }
  return out;
}

std::vector<uint8_t> storedFirst(const AmirModule& m) {
  std::vector<std::vector<uint32_t>> stores(m.memory.size());
  std::vector<uint8_t> is(m.memory.size(), 0);
  auto each = [&](auto&& f) {
    for (uint32_t k = 0; k < m.body.blocks.size(); ++k)
      for (uint32_t i = m.body.blocks[k].first; i < m.body.blocks[k].first + m.body.blocks[k].count; ++i)
        f(m.body.insts[i], i, k);
  };
  each([&](const ir::Inst& in, uint32_t, uint32_t k) {
    if (static_cast<AOp>(in.op) == AOp::Store && in.b == kNone32 && m.memory[in.a].count == 1 &&
        !std::ranges::contains(stores[in.a], k))
      stores[in.a].push_back(k), is[in.a] = 1;
  });
  const ir::Dominators dom(m.body, false);
  std::vector<uint32_t> block(m.memory.size(), kNone32);  // the block at hand has stored it already
  each([&](const ir::Inst& in, uint32_t, uint32_t k) {
    if (static_cast<AOp>(in.op) == AOp::Store && in.b == kNone32) block[in.a] = k;
    if (static_cast<AOp>(in.op) != AOp::Load || !is[in.a] || block[in.a] == k) return;
    is[in.a] = std::ranges::any_of(stores[in.a], [&](uint32_t b) { return b != k && dom.dominates(b, k); });
  });
  return is;
}

}  // namespace vams::be
