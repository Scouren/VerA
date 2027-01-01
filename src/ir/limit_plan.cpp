// The plan of $limit (limit_plan.h).
//
// The clamps are ngspice's (devsup.c); which arguments a call has, VerA 0.23's: those of the algorithm, a sign (the clamp runs in
// its frame, as SPICE's `type`), the value a cold start begins at. In the order of the source each call moves what hangs on
// one end of its branch: the second node's side, or the first one's where a port or ground hangs on the second. A side is
// what the calls before have tied to that node, so that what they limited stays as it is. Dropped, and named: a call whose
// branch the ones before have fixed already, one between two ports, one of an algorithm nobody knows.
//
// A MOS transistor (`fetlimds` on both gate legs, `limvds` on the channel, `pnjlimds` on both bulk legs) is one ladder, as
// SPICE's loads have it: the leg that conducts is limited, then the channel, then the bulk's leg; the others follow.
#include "vams/ir/limit_plan.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <optional>

#include "vams_gm.h"

namespace vams {
namespace {

struct Known {
  std::string_view name;
  LimitAlgorithm is;
  uint32_t arguments;
};
constexpr Known kKnown[] = {{"pnjlim", kPnjlim, 2},    {"fetlim", kFetlim, 1},   {"limvds", kLimvds, 0},
                            {"vdslim", kLimvds, 0},    {"steplim", kSteplim, 1}, {"pnjlimds", kPnjlimds, 2},
                            {"fetlimds", kFetlimds, 1}};

struct Site {
  LimitAlgorithm is;
  uint32_t number;              // of the call, in the order of the module: where its arguments stand
  uint32_t first, second;       // V(first, second), unknowns
  uint32_t sign = 0, seed = 0;  // which argument, from 1; 0: none
  uint32_t origin;
  bool used = false;  // by a ladder
};

// Nodes that calls have tied to each other.
struct Ties {
  std::vector<std::pair<uint32_t, uint32_t>> edges;
  // What hangs on `node`, not counting the edges between `node` and `without`: a bit per unknown.
  uint64_t side(uint32_t node, uint32_t without) const {
    uint64_t in = uint64_t(1) << node;
    for (bool more = true; more;) {
      more = false;
      for (const auto& [a, b] : edges) {
        if (std::minmax(a, b) == std::minmax(node, without)) continue;
        const uint64_t both = uint64_t(1) << a | uint64_t(1) << b;
        if ((in & both) != 0 && (in & both) != both) in |= both, more = true;
      }
    }
    return in;
  }
  bool has(uint32_t a, uint32_t b) const {
    return std::ranges::any_of(edges,
                               [&](const auto& e) { return std::minmax(e.first, e.second) == std::minmax(a, b); });
  }
};

class Plan {
 public:
  Plan(const AmirModule& module, std::span<const uint8_t> unknown, uint32_t unknowns, uint32_t terminals)
      : m(module),
        unknownOf(unknown),
        ground(unknowns),
        held(((uint64_t(1) << terminals) - 1) | uint64_t(1) << unknowns) {}

  LimitPlan make() {
    readSites();
    if (sites.empty()) return std::move(out);
    for (Site& s : sites) {
      if (s.used) continue;
      if (s.is == kFetlimds)
        ladder(s);
      else if (s.is == kPnjlimds)
        ;  // behind its channel, below
      else if (s.is != kLimvds || !channelOfLadder(s))
        clamp(s);
    }
    for (Site& s : sites)
      if (s.is == kPnjlimds && !s.used) rung(s);
    seeds();
    return std::move(out);
  }

 private:
  void drop(const Site& s, const std::string& why) { drop(s.origin, why); }
  void drop(uint32_t origin, const std::string& why) { out.dropped.push_back({why, origin}); }

  void readSites() {
    for (uint32_t i = 0; i < m.body.insts.size(); ++i) {
      const ir::Inst& in = m.body.insts[i];
      if (static_cast<AOp>(in.op) != AOp::CallOp || static_cast<Builtin>(in.a) != Builtin::Limit) continue;
      const uint32_t number = out.sites++, origin = i < m.body.origin.size() ? m.body.origin[i] : 0;
      const std::vector<uint32_t> cells = argCellsOf(m, in);
      const std::string name = cells.size() > 1 ? constantText(m, cells[1]).value_or("") : "";
      const Known* known = std::ranges::find(kKnown, name, &Known::name);
      const ir::Inst* access =
          cells.empty() || m.body.insts[cells[0]].a == kNone32 ? nullptr : &m.body.insts[m.body.insts[cells[0]].a];
      const uint32_t given = cells.size() > 2 ? static_cast<uint32_t>(cells.size()) - 2 : 0;
      if (known == std::end(kKnown))
        drop(origin, name.empty() ? "a function of the model's own limits it" : "no algorithm `" + name + "` is known");
      else if (!access || static_cast<AOp>(access->op) != AOp::Potential)
        drop(origin, "it limits something else than the potential of a branch");
      else if (given < known->arguments || given > known->arguments + 2)
        drop(origin, "`" + name + "` takes " + std::to_string(known->arguments) +
                         " arguments, then a sign and a value to begin at");
      else
        sites.push_back({.is = known->is,
                         .number = number,
                         .first = unknown(access->a),
                         .second = unknown(access->b),
                         .sign = given > known->arguments ? known->arguments + 1 : 0,
                         .seed = given > known->arguments + 1 ? known->arguments + 2 : 0,
                         .origin = origin});
    }
  }
  uint32_t unknown(uint32_t net) const { return net == kNone32 ? ground : unknownOf[net]; }

  // ---- one call --------------------------------------------------------------------------------
  void clamp(const Site& s) {
    const bool again = ties.has(s.first, s.second);  // the same branch once more: the clamps follow each other
    if (!again && (ties.side(s.second, ground + 1) >> s.first & 1))
      return drop(s, "the limits before it have fixed its branch");
    uint64_t moved = ties.side(s.second, s.first);
    double direction = -1.0;
    if (moved & held) moved = ties.side(s.first, s.second), direction = 1.0;
    if (moved & held) return drop(s, "no node of the device's own can move for it");
    out.steps.push_back({.kind = LimitStep::Clamp,
                         .first = s.first,
                         .second = s.second,
                         .sign = s.sign,
                         .algorithm = s.is,
                         .site = s.number,
                         .moved = moved,
                         .direction = direction});
    if (!again) ties.edges.emplace_back(s.first, s.second);
  }

  // ---- a MOS transistor --------------------------------------------------------------------------
  struct Pair {
    Site *source, *drain, *channel;  // the legs to the channel's second and first node
  };
  // The other leg of `s` and the channel between them.
  std::optional<Pair> pairOf(Site& s) {
    for (Site& other : sites)
      if (&other != &s && other.is == s.is && other.first == s.first)
        for (Site& channel : sites) {
          if (channel.is != kLimvds) continue;
          if (channel.first == other.second && channel.second == s.second) return Pair{&s, &other, &channel};
          if (channel.first == s.second && channel.second == other.second) return Pair{&other, &s, &channel};
        }
    return std::nullopt;
  }
  bool channelOfLadder(const Site& s) {
    return std::ranges::any_of(sites, [&](Site& leg) {
      if (leg.is != kFetlimds) return false;
      const auto pair = pairOf(leg);
      return pair && pair->channel == &s;
    });
  }
  static LimitStep stepOf(LimitStep::Kind kind, const Pair& p) {
    return {.kind = kind,
            .first = p.source->first,
            .sign = p.source->sign,
            .source = p.source->second,
            .drain = p.drain->second,
            .sourceSite = p.source->number,
            .drainSite = p.drain->number,
            .channelSite = p.channel->number,
            .channelSign = p.channel->sign};
  }
  void ladder(Site& s) {
    const auto p = pairOf(s);
    s.used = true;
    if (!p) return drop(s, "`fetlimds` limits both legs of a gate, with `limvds` on the channel between them");
    p->source->used = p->drain->used = p->channel->used = true;
    const uint32_t source = p->source->second, drain = p->drain->second;
    if ((held >> source & 1) || (held >> drain & 1))
      return drop(s, "the ends of its channel are no nodes of the device's own");
    out.steps.push_back(stepOf(LimitStep::Ladder, *p));
    ties.edges.emplace_back(p->source->first, source);
    ties.edges.emplace_back(source, drain);
  }
  void rung(Site& s) {
    const auto p = pairOf(s);
    s.used = true;
    if (!p) return drop(s, "`pnjlimds` limits both legs of a bulk, with `limvds` on the channel between them");
    p->source->used = p->drain->used = true;
    out.steps.push_back(stepOf(LimitStep::Rung, *p));
  }

  // ---- a cold start ------------------------------------------------------------------------------
  // Branches that begin at a value: those a call gives one, and the junctions at their critical voltage. A tree of them per
  // group of nodes, from ground, the lowest port or the lowest node at 0 V. The leg to the drain follows from the channel.
  void seeds() {
    struct Start {
      const Site* site;
      uint32_t argument;
    };
    std::vector<Start> starts;
    bool given = false;
    auto add = [&](const Site& s, uint32_t argument) {
      if (edges.side(s.first, ground + 1) >> s.second & 1) return;  // the branch has its value from others
      edges.edges.emplace_back(s.first, s.second);
      starts.push_back({&s, argument});
    };
    auto toDrain = [&](Site& s) {
      const auto p = s.is == kFetlimds || s.is == kPnjlimds ? pairOf(s) : std::nullopt;
      return p && p->drain == &s;
    };
    for (Site& s : sites) given |= s.seed != 0 || s.is == kPnjlimds;
    for (Site& s : sites)
      if (s.seed && !toDrain(s)) add(s, s.seed);
    for (Site& s : sites)
      if ((s.is == kPnjlim || s.is == kPnjlimds) && !s.seed && !toDrain(s)) add(s, 2);
    uint64_t placed = 0;
    for (const Start& start : starts) {
      const uint64_t group = edges.side(start.site->first, ground + 1);
      if (group & placed) continue;
      // (without a value of the model's own: the ends of the junctions move, from their first nodes at 0)
      const uint32_t root = group >> ground & 1       ? ground
                            : given || (group & held) ? static_cast<uint32_t>(std::countr_zero(group))
                                                      : start.site->first;
      placed |= uint64_t(1) << root;
      if (given && root != ground) out.seeds |= uint64_t(1) << root;  // (at 0 as everything is)
      for (bool more = true; more;) {
        more = false;
        for (const Start& to : starts) {
          const uint32_t a = to.site->first, b = to.site->second;
          if ((placed >> a & 1) == (placed >> b & 1)) continue;
          const bool second = placed >> a & 1;  // the node to place
          out.starts.push_back({.node = second ? b : a,
                                .from = second ? a : b,
                                .site = to.site->number,
                                .argument = to.argument,
                                .sign = to.site->sign,
                                .direction = second ? -1.0 : 1.0});
          placed |= uint64_t(1) << (second ? b : a);
          out.seeds |= uint64_t(1) << (second ? b : a);
          more = true;
        }
      }
    }
  }

  const AmirModule& m;
  std::span<const uint8_t> unknownOf;
  const uint32_t ground;
  const uint64_t held;  // the ports and ground
  std::vector<Site> sites;
  Ties ties, edges;
  LimitPlan out;
};

}  // namespace

LimitPlan planLimits(const AmirModule& m, std::span<const uint8_t> unknownOf, uint32_t unknowns, uint32_t terminals) {
  return Plan(m, unknownOf, unknowns, terminals).make();
}

// ---- the plan on numbers: ngspice's clamps (devsup.c), as core_limit_entries.h has them ----------------------
namespace {

double pnjlim(double now, double was, double vt, double critical) {
  const double step = now - was;
  if (now > critical && std::fabs(step) > vt + vt) {
    if (!(was > 0.0)) return vt * vams_gm_log(now / vt);
    const double arg = step / vt;
    return arg > 0.0 ? was + vt * (2.0 + vams_gm_log(arg - 2.0)) : was - vt * (2.0 + vams_gm_log(2.0 - arg));
  }
  return now < 0.0 ? std::max(now, was > 0.0 ? -was - 1.0 : 2.0 * was - 1.0) : now;
}
double fetlim(double now, double was, double vto) {
  const double high = std::fabs(2.0 * (was - vto)) + 2.0, low = high / 2.0 + 2.0;
  const bool falls = now - was <= 0.0;
  if (was >= vto + 3.5 && was >= vto) {
    if (!falls) return std::min(now, was + high);
    return now >= vto + 3.5 ? std::max(now, was - low) : std::max(now, vto + 2.0);
  }
  if (was >= vto) return falls ? std::max(now, vto - 0.5) : std::min(now, vto + 4.0);
  if (falls) return std::max(now, was - high);
  return now <= vto + 0.5 ? std::min(now, was + low) : vto + 0.5;
}
double limvds(double now, double was) {
  if (was >= 3.5) return now > was ? std::min(now, 3.0 * was + 2.0) : std::max(now, 2.0);
  return now > was ? std::min(now, 4.0) : std::max(now, -0.5);
}

struct Numbers {
  const LimitArguments& args;
  std::span<const double> cur, old;
  std::vector<double> x;

  double sign(uint32_t site, uint32_t k) const { return k != 0 && args[site][k] < 0.0 ? -1.0 : 1.0; }
  void clamp(const LimitStep& s) {
    if (args[s.site][0] == 0.0) return;
    const double v = x[s.first] - x[s.second], was = old[s.first] - old[s.second];
    double frame = sign(s.site, s.sign);
    if (s.algorithm == kLimvds && was != 0.0) frame = was < 0.0 ? -1.0 : 1.0;
    const double now = frame * v, then = frame * was, a = args[s.site][1], b = args[s.site][2];
    const double kept = s.algorithm == kPnjlim   ? pnjlim(now, then, a, b)
                        : s.algorithm == kFetlim ? fetlim(now, then, a)
                        : s.algorithm == kLimvds ? limvds(now, then)
                                                 : std::clamp(now, then - a, then + a);
    const double change = s.direction * (frame * kept - v);
    for (uint32_t u = 0; u < x.size(); ++u)
      if (s.moved >> u & 1) x[u] += change;
  }
  void ladder(const LimitStep& s) {
    if (args[s.sourceSite][0] == 0.0) return;
    const double frame = sign(s.channelSite, s.channelSign), channelWas = old[s.drain] - old[s.source];
    const bool normal = frame * channelWas >= 0.0;
    const uint32_t lead = normal ? s.source : s.drain, follow = normal ? s.drain : s.source,
                   site = normal ? s.sourceSite : s.drainSite;
    const double v = x[s.first] - x[lead], was = old[s.first] - old[lead], side = sign(site, s.sign);
    x[lead] -= side * fetlim(side * v, side * was, args[site][1]) - v;
    const double channel = x[s.drain] - x[s.source], own = normal ? frame : -frame;
    const double change = own * limvds(own * channel, own * channelWas) - channel;
    x[follow] += normal ? change : -change;
  }
  void rung(const LimitStep& s) {
    if (args[s.sourceSite][0] == 0.0) return;
    const bool normal = sign(s.channelSite, s.channelSign) * (x[s.drain] - x[s.source]) >= 0.0;
    const uint32_t lead = normal ? s.source : s.drain, site = normal ? s.sourceSite : s.drainSite;
    const double v = cur[s.first] - cur[lead], was = old[s.first] - old[lead], side = sign(site, s.sign);
    x[s.first] = x[lead] + side * pnjlim(side * v, side * was, args[site][1], args[site][2]);
  }
};

}  // namespace

std::vector<double> limitPoint(const LimitPlan& plan, const LimitArguments& args, std::span<const double> now,
                               std::span<const double> before) {
  Numbers n{args, now, before, {now.begin(), now.end()}};
  for (const LimitStep& s : plan.steps) switch (s.kind) {
      case LimitStep::Clamp: n.clamp(s); break;
      case LimitStep::Ladder: n.ladder(s); break;
      case LimitStep::Rung: n.rung(s); break;
    }
  return std::move(n.x);
}

std::vector<double> seedPoint(const LimitPlan& plan, const LimitArguments& args, uint32_t unknowns) {
  std::vector<double> x(unknowns + 1, 0.0);
  for (const SeedStep& s : plan.starts) {
    const double sign = s.sign != 0 && args[s.site][s.sign] < 0.0 ? -1.0 : 1.0;
    x[s.node] = x[s.from] + s.direction * sign * args[s.site][s.argument];
  }
  return x;
}

}  // namespace vams
