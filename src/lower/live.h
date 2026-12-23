// Which variables carry a value into a turn of a loop: those the turn, a later one or what
// follows the loop can read before assigning them. Only these need a memory cell while the
// loop runs (lower_amir.cpp, While); the temporaries of a loop body stay SSA values, whose
// constants fold and whose derivatives are known one by one.
#pragma once
#include <algorithm>
#include <functional>
#include <unordered_map>

#include "assigned.h"

namespace vams {

class LiveInLoops {
 public:
  // `constant`: the number of an expression that has one whatever the inputs are.
  using Constant = std::function<bool(HExprId, double&)>;
  LiveInLoops(Arena& arena, const HModule& h, Constant constant) : arena_(arena), h_(h), constant_(std::move(constant)), words_((h.vars.size() + 63) / 64), carried_(set()) {}

  VarSet set() {
    VarSet s{arena_.array<uint64_t>(words_)};
    std::fill_n(s.words, words_, 0);
    return s;
  }
  // `live`: what is read after the statement; on return, what is read from its start on.
  void scan(HStmtId s, VarSet live) { statement(s, live); }
  // The live variables where the loop `s` tests its condition.
  bool carried(HStmtId loop, uint32_t var) const {
    auto at = loops_.find(loop.v);
    return at == loops_.end() || at->second.has(var);
  }
  bool carriedByAny(uint32_t var) const { return carried_.has(var); }

 private:
  VarSet copy(VarSet from) {
    VarSet s{arena_.array<uint64_t>(words_)};
    std::copy_n(from.words, words_, s.words);
    return s;
  }
  void join(VarSet into, VarSet from) const {
    for (size_t w = 0; w < words_; ++w) into.words[w] |= from.words[w];
  }

  void reads(HExprId e, VarSet live) const {
    if (!e.valid()) return;
    const HOp op = h_.op(e);
    switch (info(op).shape) {
      case HShape::Leaf:
        if (op == HOp::VarRef) live.insert(h_.a(e));
        return;
      case HShape::Unary: reads(HExprId(h_.a(e)), live); return;
      case HShape::Binary:
        reads(HExprId(h_.a(e)), live);
        reads(HExprId(h_.b(e)), live);
        return;
      case HShape::Special: break;
    }
    const uint32_t x = h_.b(e);
    if (op == HOp::Select) {
      reads(HExprId(h_.a(e)), live);
      reads(HExprId(h_.extra[x]), live);
      reads(HExprId(h_.extra[x + 1]), live);
    } else if (op == HOp::UserCall) {
      uint32_t cell = 0;
      for (const auto& arg : h_.functions[h_.a(e)].args)
        for (uint32_t k = 0; k < h_.vars[arg.var].count; ++k) {
          const HExprId actual(h_.extra[x + 1 + cell++]);
          if (arg.dir == PortDir::Output && actual.valid() && h_.op(actual) == HOp::VarRef) continue;   // only written
          reads(actual, live);
        }
    } else if (op == HOp::Call) {
      for (uint32_t i = 0; i < h_.extra[x]; ++i) reads(HExprId(h_.extra[x + 1 + i]), live);
    } else if (op == HOp::VarIndex) {
      live.insert(h_.a(e));
      reads(HExprId(x), live);
    } else if (op == HOp::LongNorm) {
      reads(HExprId(h_.a(e)), live);
    }
  }

  void statement(HStmtId s, VarSet live) {
    const uint32_t a = h_.stmts.at<HModule::SA>(s.v), b = h_.stmts.at<HModule::SB>(s.v), c = h_.stmts.at<HModule::SC>(s.v);
    switch (h_.stmts.at<HModule::SKind>(s.v)) {
      case HStmtKind::Error:
      case HStmtKind::SignalAssign:
      case HStmtKind::SignalAssignNB: break;
      case HStmtKind::Block:
        for (uint32_t i = h_.extra[a]; i-- > 0;) statement(HStmtId(h_.extra[a + 1 + i]), live);
        break;
      case HStmtKind::Assign:
        if (!h_.vars[a].isArray) live.words[a >> 6] &= ~(uint64_t(1) << (a & 63));
        reads(HExprId(b), live);
        break;
      case HStmtKind::AssignIndex:
        live.insert(a);
        reads(HExprId(b), live);
        reads(HExprId(c), live);
        break;
      case HStmtKind::Contribute:
        reads(HExprId(a), live);
        reads(HExprId(b), live);
        break;
      case HStmtKind::SysTask:
        for (uint32_t i = 0; i < h_.extra[b]; ++i) reads(HExprId(h_.extra[b + 1 + i]), live);
        break;
      case HStmtKind::Event: {
        VarSet inside = copy(live);
        statement(HStmtId(b), inside);
        join(live, inside);
        reads(HExprId(a), live);
        break;
      }
      case HStmtKind::If: {
        double number;
        if (constant_(HExprId(a), number)) {   // the other arm never runs: what it leaves unassigned does not count
          if (number != 0.0) statement(HStmtId(b), live);
          else if (c != kNone32) statement(HStmtId(c), live);
          break;
        }
        VarSet other = copy(live);
        statement(HStmtId(b), live);
        if (c != kNone32) statement(HStmtId(c), other);
        join(live, other);
        reads(HExprId(a), live);
        break;
      }
      case HStmtKind::While: {
        // live = cond + after + body(live). Every statement keeps or drops a variable and adds its
        // reads, so one round reaches the fixed point; the second one shows it to the loops inside.
        reads(HExprId(a), live);
        for (int round = 0; round < 2; ++round) {
          VarSet body = copy(live);
          statement(HStmtId(b), body);
          join(live, body);
        }
        auto [at, fresh] = loops_.try_emplace(s.v, live);
        if (fresh) at->second = copy(live);
        else join(at->second, live);
        join(carried_, live);
        break;
      }
    }
  }

  Arena& arena_;
  const HModule& h_;
  Constant constant_;
  size_t words_;
  VarSet carried_;                              // by some loop
  std::unordered_map<uint32_t, VarSet> loops_;  // by loop statement
};

}  // namespace vams
