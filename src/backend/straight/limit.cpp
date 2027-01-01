// The clamps of $limit (core_limit_entries.h has them with branches, for the whole model) as a graph: every arm, one logarithm.
#include "kernel.h"

namespace vams::be {
namespace {

class Clamps {
 public:
  Clamps(Graph& graph, const std::vector<std::array<NodeRef, 5>>& sites) : g(graph), args(sites) {}

  std::vector<NodeRef> run(const std::vector<LimitStep>& steps, const std::vector<NodeRef>& iterate,
                           const std::vector<NodeRef>& before) {
    cur = x = iterate, old = before;
    for (const LimitStep& s : steps) switch (s.kind) {
        case LimitStep::Clamp: clamp(s); break;
        case LimitStep::Ladder: ladder(s); break;
        case LimitStep::Rung: rung(s); break;
      }
    return x;
  }

 private:
  NodeRef c(double v) { return g.constant(v); }
  NodeRef less(NodeRef a, NodeRef b) { return g.make(AOp::CmpLt, a, b); }
  NodeRef atLeast(NodeRef a, NodeRef b) { return g.make(AOp::CmpGe, a, b); }
  NodeRef both(NodeRef a, NodeRef b) { return g.make(AOp::LogAnd, a, b); }
  NodeRef least(NodeRef a, NodeRef b) { return g.select(less(b, a), b, a); }
  NodeRef most(NodeRef a, NodeRef b) { return g.select(less(a, b), b, a); }

  NodeRef pnjlim(NodeRef now, NodeRef was, NodeRef vt, NodeRef critical) {
    const NodeRef step = g.sub(now, was), forward = less(0, was);
    const NodeRef damps = both(less(critical, now), less(g.add(vt, vt), g.call(Builtin::Abs, step)));
    const NodeRef floor = g.select(forward, g.sub(g.neg(was), c(1.0)), g.sub(g.mul(c(2.0), was), c(1.0)));
    const NodeRef near = g.select(both(less(now, 0), less(now, floor)), floor, now);
    const NodeRef part = g.reciprocal(vt), way = g.mul(step, part), up = less(0, way);
    const NodeRef log =
        g.call(Builtin::Ln, g.select(forward, g.select(up, g.sub(way, c(2.0)), g.sub(c(2.0), way)), g.mul(now, part)));
    const NodeRef change = g.mul(vt, g.add(c(2.0), log));
    const NodeRef damped = g.select(forward, g.select(up, g.add(was, change), g.sub(was, change)), g.mul(vt, log));
    return g.select(damps, damped, near);
  }

  NodeRef fetlim(NodeRef now, NodeRef was, NodeRef vto) {
    const NodeRef high = g.add(g.call(Builtin::Abs, g.mul(c(2.0), g.sub(was, vto))), c(2.0));
    const NodeRef low = g.add(g.mul(high, c(0.5)), c(2.0)), deep = g.add(vto, c(3.5));
    const NodeRef falls = g.make(AOp::CmpLe, now, was);
    const NodeRef deepFalls = g.select(atLeast(now, deep), most(now, g.sub(was, low)), most(now, g.add(vto, c(2.0))));
    const NodeRef wasDeep = g.select(falls, deepFalls, least(now, g.add(was, high)));
    const NodeRef middle = g.select(falls, most(now, g.sub(vto, c(0.5))), least(now, g.add(vto, c(4.0))));
    const NodeRef ceiling = g.add(vto, c(0.5));
    const NodeRef rises = g.select(g.make(AOp::CmpLe, now, ceiling), least(now, g.add(was, low)), ceiling);
    const NodeRef off = g.select(falls, most(now, g.sub(was, high)), rises);
    return g.select(atLeast(was, vto), g.select(atLeast(was, deep), wasDeep, middle), off);
  }

  NodeRef limvds(NodeRef now, NodeRef was) {
    const NodeRef rises = less(was, now);
    const NodeRef large = g.select(rises, least(now, g.add(g.mul(c(3.0), was), c(2.0))), most(now, c(2.0)));
    const NodeRef small = g.select(rises, least(now, c(4.0)), most(now, c(-0.5)));
    return g.select(atLeast(was, c(3.5)), large, small);
  }

  NodeRef ran(uint32_t site) { return g.truth(args[site][0]); }
  NodeRef sign(uint32_t site, uint32_t k) {
    return k == 0 ? c(1.0) : g.select(less(args[site][k], 0), c(-1.0), c(1.0));
  }

  void clamp(const LimitStep& s) {
    const NodeRef v = g.sub(x[s.first], x[s.second]), was = g.sub(old[s.first], old[s.second]);
    NodeRef frame = sign(s.site, s.sign);
    if (s.algorithm == kLimvds) frame = g.select(less(was, 0), c(-1.0), g.select(less(0, was), c(1.0), frame));
    const NodeRef now = g.mul(frame, v), then = g.mul(frame, was), a = args[s.site][1], b = args[s.site][2];
    const NodeRef kept = s.algorithm == kPnjlim   ? pnjlim(now, then, a, b)
                         : s.algorithm == kFetlim ? fetlim(now, then, a)
                         : s.algorithm == kLimvds
                             ? limvds(now, then)
                             : g.select(less(g.add(then, a), now), g.add(then, a), most(now, g.sub(then, a)));
    const NodeRef change = g.select(ran(s.site), g.mul(c(s.direction), g.sub(g.mul(frame, kept), v)), 0);
    for (uint32_t u = 0; u < x.size(); ++u)
      if (s.moved >> u & 1) x[u] = g.add(x[u], change);
  }

  void ladder(const LimitStep& s) {
    const NodeRef did = ran(s.sourceSite), frame = sign(s.channelSite, s.channelSign),
                  channelWas = g.sub(old[s.drain], old[s.source]);
    const NodeRef normal = atLeast(g.mul(frame, channelWas), 0);
    auto leg = [&](NodeRef a, NodeRef b) {
      return g.select(normal, a, b);
    };
    const NodeRef v = g.sub(x[s.first], leg(x[s.source], x[s.drain])),
                  was = g.sub(old[s.first], leg(old[s.source], old[s.drain]));
    const NodeRef side = leg(sign(s.sourceSite, s.sign), sign(s.drainSite, s.sign));
    const NodeRef kept = fetlim(g.mul(side, v), g.mul(side, was), leg(args[s.sourceSite][1], args[s.drainSite][1]));
    const NodeRef back = g.select(did, g.sub(g.mul(side, kept), v), 0);
    x[s.source] = g.sub(x[s.source], leg(back, 0)), x[s.drain] = g.sub(x[s.drain], leg(0, back));
    const NodeRef channel = g.sub(x[s.drain], x[s.source]), own = leg(frame, g.neg(frame));
    const NodeRef limited = g.mul(own, limvds(g.mul(own, channel), g.mul(own, channelWas)));
    const NodeRef change = g.select(did, g.sub(limited, channel), 0);
    x[s.drain] = g.add(x[s.drain], leg(change, 0)), x[s.source] = g.sub(x[s.source], leg(0, change));
  }

  void rung(const LimitStep& s) {
    const NodeRef frame = sign(s.channelSite, s.channelSign),
                  normal = atLeast(g.mul(frame, g.sub(x[s.drain], x[s.source])), 0);
    auto leg = [&](NodeRef a, NodeRef b) {
      return g.select(normal, a, b);
    };
    const NodeRef v = g.sub(cur[s.first], leg(cur[s.source], cur[s.drain])),
                  was = g.sub(old[s.first], leg(old[s.source], old[s.drain]));
    const NodeRef side = leg(sign(s.sourceSite, s.sign), sign(s.drainSite, s.sign));
    const NodeRef kept = pnjlim(g.mul(side, v), g.mul(side, was), leg(args[s.sourceSite][1], args[s.drainSite][1]),
                                leg(args[s.sourceSite][2], args[s.drainSite][2]));
    x[s.first] = g.select(ran(s.sourceSite), g.add(leg(x[s.source], x[s.drain]), g.mul(side, kept)), x[s.first]);
  }

  Graph& g;
  const std::vector<std::array<NodeRef, 5>>& args;
  std::vector<NodeRef> x, cur, old;  // per unknown of the model
};

}  // namespace

// A point of the kernel is the model's with merged unknowns alike; of those the clamps move one, and that is where all go.
void limitPoint(StraightKernel& k, const std::vector<LimitStep>& steps, std::span<const uint8_t> placeOf) {
  Graph& g = k.g;
  std::vector<NodeRef> iterate, before;
  for (const uint8_t p : placeOf) {
    iterate.push_back(p == 255 ? 0 : g.leaf(Leaf::Iterate, p));
    before.push_back(p == 255 ? 0 : g.leaf(Leaf::Before, p));
  }
  iterate.push_back(0), before.push_back(0);  // ground
  const std::vector<NodeRef> x = Clamps(g, k.limits).run(steps, iterate, before);
  for (uint32_t u = 0; u < k.unknowns.size(); ++u) k.limited.push_back(g.leaf(Leaf::Iterate, u));
  for (uint32_t u = 0; u < placeOf.size(); ++u) {
    if (placeOf[u] == 255 || x[u] == iterate[u]) continue;
    NodeRef& to = k.limited[placeOf[u]];
    to = to == iterate[u] ? x[u] : g.select(g.make(AOp::CmpNe, x[u], iterate[u]), x[u], to);
  }
}

}  // namespace vams::be
