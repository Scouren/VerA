// CardPattern: which entries of the matrix a card makes 0.
#pragma once
#include <algorithm>
#include <array>
#include <map>
#include <unordered_map>
#include <vector>

#include "../../../runtime/vams_device.h"
#include "../../../runtime/vams_model.h"
#include "setup_plan.h"

namespace vams::be {

// Which entries of the matrix a card makes 0. A compact model has rows for every resistor, every charge partition and
// every self-heating network it knows; a card uses some. What decides it are the branches, choices and factors the
// card determines, so the sets of unknowns that the values depend on are followed through the body with those
// decided: a program over sets (vams_dev_set_op), run once per set-up cache, and here for the default card. A
// set holds every unknown along which a value can have a derivative that is not 0: an entry outside the
// set of its row is 0 at every bias.
class CardPattern {
 public:
  using Id = uint32_t;
  std::vector<vams_dev_set_op> ops;
  std::vector<uint64_t> sets;
  CardPattern(const AmirModule& module, const CfgDeps& deps, const SetupPlan& set) : m(module), D(deps), p(set) {
    none_ = is(0), all_ = is(~uint64_t(0));
  }
  // The entries of `t` that are not 0 for the default card go to the front. Whether the rest, `worth` or more, is a group.
  bool split(NodeTable& t, uint32_t worth);
  // In `atRest`, for the cell of a number: a parameter, which stands in the card and not in the cache.
  static constexpr uint32_t kParameter = uint32_t(1) << 31;
  // Per unknown the set that its row's current depends on where nothing changes; kNone32: all that the table declares.
  std::vector<Id> atRest();

 private:
  const AmirModule& m;
  const CfgDeps& D;
  const SetupPlan& p;
  std::vector<Id> of_, charge_, runs_, rows_, branch_;
  std::map<std::array<uint32_t, 3>, Id> known_;
  std::unordered_map<uint64_t, Id> isKnown_;
  std::vector<uint8_t> whole_;  // rows with entries that no value of the body decides
  bool charges_ = true;
  Id none_ = 0, all_ = 0;
  Id is(uint64_t set) {
    auto [at, fresh] = isKnown_.try_emplace(set, static_cast<Id>(ops.size()));
    if (fresh)
      ops.push_back({VAMS_SET_IS, static_cast<uint32_t>(sets.size()), 0}), sets.push_back(set), can_.push_back(set);
    return at->second;
  }
  Id op(uint32_t what, Id a, uint32_t b) {
    auto [at, fresh] = known_.try_emplace({what, a, b}, static_cast<Id>(ops.size()));
    if (fresh) {
      ops.push_back({what, a, b});
      can_.push_back(what == VAMS_SET_OR ? can_[a] | can_[b] : what == VAMS_SET_AND ? can_[a] & can_[b] : can_[a]);
    }
    return at->second;
  }
  const uint64_t* constant(Id a) const { return ops[a].what == VAMS_SET_IS ? &sets[ops[a].a] : nullptr; }
  Id either(Id a, Id b) {
    if (a == b || b == none_ || a == all_) return a;
    if (a == none_ || b == all_) return b;
    if (constant(a) && constant(b)) return is(*constant(a) | *constant(b));
    // both ways out of a branch
    if (const auto &p = ops[a], &q = ops[b];
        p.a == q.a && p.b == q.b &&
        ((p.what == VAMS_SET_IF && q.what == VAMS_SET_UNLESS) || (p.what == VAMS_SET_UNLESS && q.what == VAMS_SET_IF)))
      return p.a;
    return op(VAMS_SET_OR, std::min(a, b), std::max(a, b));
  }
  Id both(Id a, Id b) {
    if (a == b || a == none_ || b == all_) return a;
    if (b == none_ || a == all_) return b;
    if (constant(a) && constant(b)) return is(*constant(a) & *constant(b));
    return op(VAMS_SET_AND, std::min(a, b), std::max(a, b));
  }
  // `a` where the number `k` is not 0: 0 times a derivative is 0 (one that is infinite or NaN is lost with its evaluation, as in KernelEmitter::scaled)
  Id unlessZero(Id a, uint32_t k);
  Id when(Id a, uint32_t condition, bool holds);
  // Where control can go from the end of block `from` to block `to`.
  Id edge(uint32_t from, uint32_t to);
  uint64_t bits(const Set& s) const {
    uint64_t v = 0;
    for (uint32_t u : s)
      if (!D.isAux(u)) v |= uint64_t(1) << u;
    return v;
  }
  void walk();
  void followRows();
  bool isParameter(uint32_t k) const;
  Id of(uint32_t user, uint32_t v) const { return v < of_.size() ? v < user ? of_[v] : all_ : none_; }
  Id charge(uint32_t user, uint32_t v) const { return v < charge_.size() ? v < user ? charge_[v] : all_ : none_; }
  void contribution(const ir::Inst& in, Id v);
  // The sets for the default card; what is not known of it can be anything.
  std::vector<uint64_t> evaluate() const;
  void keepOnly(Id last);
  // Per set: the unknowns that can be in it, whatever the card.
  std::vector<uint64_t> can_;
};

}  // namespace vams::be
