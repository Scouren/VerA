// $limit (LRM 9.17.3) of a device of --emit=core: one point of unknowns, not a value per call.
//
// The clamps are ngspice's (devsup.c); which arguments a call has, VerA 0.23's: those of the algorithm, a sign (the clamp runs in
// its frame, as SPICE's `type`), the value a cold start begins at. In the order of the source each call moves what hangs on
// one end of its branch: the second node's side, or the first one's where a port or ground hangs on the second. A side is
// what the calls before have tied to that node, so that what they limited stays as it is. Dropped, and named: a call whose
// branch the ones before have fixed already, one between two ports, one of an algorithm nobody knows.
//
// A MOS transistor (`fetlimds` on both gate legs, `limvds` on the channel, `pnjlimds` on both bulk legs) is one ladder, as
// SPICE's loads have it: the leg that conducts is limited, then the channel, then the bulk's leg; the others follow.
#include "core_limit.h"

#include <algorithm>
#include <map>
#include <numeric>
#include <optional>

#include "kernel/deps.h"

namespace vams::be {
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

  CoreLimits make() {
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
    const char* direction = "-1.0";
    if (moved & held) moved = ties.side(s.first, s.second), direction = "1.0";
    if (moved & held) return drop(s, "no node of the device's own can move for it");
    out.steps += std::format(
        "  call void @core.clamp(ptr %x, ptr %old, ptr %args, i32 {}, i32 {}, i32 {}, i32 {}, i32 {}, i64 {}, double "
        "{})\n",
        uint32_t(s.is), s.first, s.second, s.number, s.sign, moved, direction);
    out.plan.push_back({.kind = LimitStep::Clamp,
                        .first = s.first,
                        .second = s.second,
                        .sign = s.sign,
                        .algorithm = s.is,
                        .site = s.number,
                        .moved = moved,
                        .direction = direction[0] == '-' ? -1.0 : 1.0});
    out.pnjlim |= s.is == kPnjlim;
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
  std::string nodes(const Pair& p) const {
    return std::format("i32 {}, i32 {}, i32 {}, i32 {}, i32 {}, i32 {}, i32 {}, i32 {}", p.source->first,
                       p.source->second, p.drain->second, p.source->number, p.drain->number, p.channel->number,
                       p.source->sign, p.channel->sign);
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
    out.steps += "  call void @core.ladder(ptr %x, ptr %old, ptr %args, " + nodes(*p) + ")\n";
    out.plan.push_back(stepOf(LimitStep::Ladder, *p));
    ties.edges.emplace_back(p->source->first, source);
    ties.edges.emplace_back(source, drain);
  }
  void rung(Site& s) {
    const auto p = pairOf(s);
    s.used = true;
    if (!p) return drop(s, "`pnjlimds` limits both legs of a bulk, with `limvds` on the channel between them");
    p->source->used = p->drain->used = true;
    out.steps += "  call void @core.rung(ptr %x, ptr %cur, ptr %old, ptr %args, " + nodes(*p) + ")\n";
    out.plan.push_back(stepOf(LimitStep::Rung, *p));
    out.pnjlim = true;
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
          out.seedSteps += std::format(
              "  call void @core.start(ptr %s, ptr %args, i32 {}, i32 {}, i32 {}, i32 {}, i32 {}, double {})\n",
              second ? b : a, second ? a : b, to.site->number, to.argument, to.site->sign, second ? "-1.0" : "1.0");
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
  CoreLimits out;
};

}  // namespace

CoreLimits planCoreLimits(const AmirModule& m, std::span<const uint8_t> unknownOf, uint32_t unknowns,
                          uint32_t terminals) {
  return Plan(m, unknownOf, unknowns, terminals).make();
}

}  // namespace vams::be
