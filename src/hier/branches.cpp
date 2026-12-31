// Access functions and contributions in a flat module (LRM 5.4, 5.6): an unnamed branch belongs to the instance
// that writes it, and lowering knows only the branch between two nets.
#include "flattener.h"

#include <algorithm>
#include <functional>

namespace vams::hier {

// The nets of a branch as a pair without direction: ground second, else in order of the names.
std::pair<Symbol, Symbol> Flattener::pairOf(Symbol a, Symbol b) const {
  if (!groundNets_.empty()) {
    if (groundNets_.count(a.v)) a = Symbol();
    if (groundNets_.count(b.v)) b = Symbol();
  }
  if (!a.valid() || (b.valid() && c.strings.str(b) < c.strings.str(a))) std::swap(a, b);
  return {a, b};
}

// Sets hierAccesses_.
void Flattener::findHierAccesses() {
  hierAccesses_ = false;
  for (uint32_t i = 1; i < ast.size() && !hierAccesses_; ++i)
    if (ast.kind(NodeId(i)) == NodeKind::Call)
      for (uint32_t a : ast.list(NodeId(i))) {
        while (ast.kind(NodeId(a)) == NodeKind::Index) a = ast.lhs(NodeId(a));
        hierAccesses_ |= ast.kind(NodeId(a)) == NodeKind::Member || ast.kind(NodeId(a)) == NodeKind::HierCall;
      }
}

// `I(a,b) <+ e` in an instance with $mfactor m: the contribution is m copies of it (6.3.6).
void Flattener::contribution(uint32_t node, uint32_t scope) {
  NodeId n(node);
  uint32_t target = ast.lhs(n), value = ast.rhs(n);
  const Geo* m = mOf(scope);
  if (m && isFlowAccess(target)) {
    auto [a, b] = extents_.expression(value);
    replace(a, b, [this, a, b, m](size_t level) {
      push(TK::LParen, a);
      emitGeo(*m, 0, a);
      push(TK::RParen, a);
      push(TK::Star, a);
      push(TK::LParen, a);
      emitRange(a, b, level + 1);
      push(TK::RParen, a);
    });
  }
  if (collectTarget(target, scope)) {
    auto [a, b] = extents_.expression(value);
    replace(a, b, [this, a, b](size_t level) {
      push(TK::LParen, a);
      push(TK::Minus, a);
      push(TK::LParen, a);
      emitRange(a, b, level + 1);
      push(TK::RParen, a);
      push(TK::RParen, a);
    });
  }
  collect(value, scope);
}

bool Flattener::collectTarget(uint32_t target, uint32_t scope) {  // true: the flat target runs the other way
  NodeId t(target);
  if (ast.kind(t) == NodeKind::Call &&
      (isPotentialName(ast.mainToken(t)) || isFlowName(ast.mainToken(t)) ||
       ts.kind(ast.mainToken(t)) == TK::Identifier)) {  // the access function itself is not a probe
    const uint32_t callee = ast.mainToken(t);
    bool potential = isPotentialName(callee);
    Source src;
    src.potential = potential;
    src.owner = d.scopes[scope].module;
    src.node = target;
    if (potential || isFlowName(callee)) {
      bool done = accessCall(target, scope, &src);
      if (recordSources_ && src.resolved) {
        if (hierAccesses_ && !src.tied) sources_.push_back(src);
      } else if (recordSources_) {
        recordPlain(target, scope, src);
      }
      if (done) return src.reversed;
    }
    for (uint32_t a : ast.list(t)) collect(a, scope);
    return false;
  }
  collect(target, scope);
  return false;
}

// A contribution to a named branch or to an unnamed branch of the top's own nets.
void Flattener::recordPlain(uint32_t target, uint32_t scope, Source src) {
  std::span<const uint32_t> args = ast.list(NodeId(target));
  if (args.size() == 1 &&
      (ast.kind(NodeId(args[0])) == NodeKind::Ident || ast.kind(NodeId(args[0])) == NodeKind::Member)) {
    const auto [e, found, comps, used] = resolveQuietly(args[0], scope);
    if (e.kind == elab::Entity::Branch && used == comps.size()) {
      if (hierAccesses_) {
        src.branch = flatName(d.branches[e.id].scope, d.branches[e.id].name);
        src.named = true;
        src.hier = ast.kind(NodeId(args[0])) == NodeKind::Member;
        sources_.push_back(src);
      }
      // A contribution to a named branch is a use of its two nets, for isolateBranches.
      const elab::Branch& br = d.branches[e.id];
      Symbol nets[2];
      Symbol disc;
      bool ok = true;
      for (int side = 0; side < 2 && ok; ++side) {
        uint32_t end = side ? ast.rhs(NodeId(br.node)) : ast.lhs(NodeId(br.node));
        if (end == 0) continue;
        if (ast.kind(NodeId(end)) != NodeKind::Ident) {
          ok = false;
          break;
        }
        elab::Entity ne = d.lookupLexical(br.scope, el.tokSym(ast.mainToken(NodeId(end))));
        if (ne.kind != elab::Entity::Object || d.objects[ne.id].kind != elab::ObjKind::Net) {
          ok = false;
          break;
        }
        Alias t = netTarget(ne.id);
        nets[side] = bitSym(t);
        if (auto cd = classDisc_.find(t.obj); cd != classDisc_.end() && !disc.valid()) disc = cd->second;
      }
      if (ok && nets[0].valid())
        accesses_.push_back(
            Access{nets[0], nets[1], d.scopes[br.scope].module, src.potential, true, disc, false, src.owner, kNone32});
      return;
    }
  }
  if (!hierAccesses_) return;
  Symbol nets[2];
  for (size_t i = 0; i < args.size() && i < 2; ++i) {
    NodeId an(args[i]);
    if (ast.kind(an) != NodeKind::Ident) return;
    elab::Entity e = d.lookupLexical(scope, el.tokSym(ast.mainToken(an)));
    if (e.kind != elab::Entity::Object || d.objects[e.id].kind != elab::ObjKind::Net) return;
    Alias t = netTarget(e.id);
    nets[i] = bitSym(t);
  }
  src.a = nets[0];
  src.b = nets[1];
  const auto [a, b] = pairOf(src.a, src.b);
  src.branch = branchName("", a, b);
  src.named = false;
  src.hier = false;
  sources_.push_back(src);
}

std::string Flattener::branchName(std::string_view path, Symbol a, Symbol b) const {  // `path.branch(a,b)`
  std::string r(path);
  r += path.empty() ? "branch(" : ".branch(";
  if (a.valid()) r += c.strings.str(a);
  if (b.valid()) r.append(",").append(c.strings.str(b));
  return r + ")";
}

// `inst.branch(a, b)` or `inst.branch(a)`, the argument of an access function (LRM 5.4.1): the instance and the
// nodes of the nets.
std::optional<Flattener::InstanceBranch> Flattener::instanceBranch(uint32_t argument, uint32_t scope) {
  if (ast.kind(NodeId(argument)) != NodeKind::HierCall) return std::nullopt;
  const std::span<const uint32_t> parts = ast.list(NodeId(argument));
  if (parts.size() < 2 || parts.size() > 3 || ast.kind(NodeId(parts[0])) != NodeKind::Member ||
      el.tokText(ast.mainToken(NodeId(parts[0]))) != "branch")
    return std::nullopt;
  const Resolved inst = resolveQuietly(ast.lhs(NodeId(parts[0])), scope);
  if (inst.entity.kind != elab::Entity::Scope || !inst.whole()) return std::nullopt;
  return InstanceBranch{inst.entity.id, parts.subspan(1)};
}

// A contribution to a named branch is one to its terminals.
void Flattener::contributedTerminals(const elab::Branch& br, uint32_t branchTok) {
  for (uint32_t t : {ast.lhs(NodeId(br.node)), ast.rhs(NodeId(br.node))}) {
    while (t && ast.kind(NodeId(t)) == NodeKind::Index) t = ast.lhs(NodeId(t));
    if (!t || ast.kind(NodeId(t)) != NodeKind::Ident) continue;
    const uint32_t tok = ast.mainToken(NodeId(t));
    if (const elab::Entity net = d.lookupLexical(br.scope, el.tokSym(tok)); net.kind == elab::Entity::Object)
      contributedNet(net.id, tok, branchTok);
  }
}

// The access function is one of the net's own discipline, as its module declares it (LRM 4.4, 5.4.1), whatever
// discipline its connections give the node. False: reported.
bool Flattener::checkAccessFunction(uint32_t callee, uint32_t net) {
  const Symbol disc = declDisc(net);
  if (ts.kind(callee) != TK::Identifier || !disc.valid() || oocClass(net)) return true;
  // a SPICE primitive's body is written for any discipline (E.3.2.1)
  if (isPrimitive(d.objects[net].scope)) return true;
  const DiscInfo* di = disciplines_.find(disc);
  if (!di || disciplines_.ownAccess(*di, el.tokSym(callee)) || (!isPotentialName(callee) && !isFlowName(callee)))
    return true;
  sink()
      .report(DiagId::SemaNotAccessFunction, DiagSpan::token(callee))
      .arg(el.tokText(callee))
      .arg(c.strings.str(disc))
      .label("not an access function of the net's discipline");
  failed_ = true;
  return false;
}

// The nets of the access `node`, as its module names them and in the flat module.
Flattener::AccessKind Flattener::accessNets(uint32_t node, uint32_t scope, bool contribution, AccessNets& out) {
  const std::span<const uint32_t> args = ast.list(NodeId(node));
  if (args.empty() || args.size() > 2) return AccessKind::Other;
  uint32_t netScope = scope;
  out.nodes = args;
  out.owner = d.scopes[scope].module;
  if (args.size() == 1 && ast.kind(NodeId(args[0])) == NodeKind::HierCall) {
    const std::optional<InstanceBranch> named = instanceBranch(args[0], scope);
    if (!named) return AccessKind::Other;
    netScope = named->scope;
    out.nodes = named->nets;
    out.owner = d.scopes[named->scope].module;
    out.instanceNamed = out.hier = true;
  }
  out.two = out.nodes.size() > 1;
  for (size_t side = 0; side < out.nodes.size(); ++side) {
    const NodeId a(out.nodes[side]);
    const NodeKind k = ast.kind(a);
    if (k != NodeKind::Ident && k != NodeKind::Member && k != NodeKind::Index) return AccessKind::Other;
    const Resolved r = resolveQuietly(a.v, netScope);
    const elab::Entity e = r.entity;
    if (contribution && e.kind == elab::Entity::Branch) contributedTerminals(d.branches[e.id], ast.mainToken(a));
    if (e.kind != elab::Entity::Object || d.objects[e.id].kind != elab::ObjKind::Net) return AccessKind::Other;
    int64_t index = kWhole;
    if (r.used + 1 == r.comps.size() && r.comps.back().isIndex) {
      ++el.quiet;  // an index that is no constant (an analog genvar loop's): left to sema
      const bool known = el.constInt(netScope, r.comps.back().node, index, "an index");
      --el.quiet;
      if (!known) return AccessKind::Other;
    } else if (!r.whole()) {
      return AccessKind::Other;
    }
    if (k == NodeKind::Member || (k == NodeKind::Index && ast.kind(ast.lhsNode(a)) == NodeKind::Member)) {
      if (!pathRules(a.v, netScope, r.comps, e)) return AccessKind::Refused;
      out.hier = true;
      if (out.hierTarget == kNone32) out.hierTarget = d.scopes[d.objects[e.id].scope].module;
    }
    checkBehaviouralNet(e, ast.mainToken(a));
    if (contribution) contributedNet(e.id, ast.mainToken(a));
    if (!out.hier && !checkAccessFunction(ast.mainToken(NodeId(node)), e.id)) return AccessKind::Refused;
    const bool bus = elems_.contains(e.id);
    if (index == kWhole && bus) return AccessKind::Other;
    out.written[side] = Alias{e.id, index};
    Alias t = netTarget(e.id);
    if (index != kWhole) {
      if (t.index != kWhole && !bus) return AccessKind::Other;
      t = elemTarget(e.id, index);
    }
    out.target[side] = t;
    out.refs[side] = netRef(t);
    out.flat[side] = bitSym(t);
  }
  return AccessKind::Nets;
}

// Whether the parent connects the two terminals of an access, or its one, to one net or to ground (TiedBranch).
bool Flattener::tiedTerminals(const AccessNets& n, bool needsBranch) const {
  auto reference = [&](Symbol net) {
    return !net.valid() || groundNets_.contains(net.v);
  };
  auto declaredGround = [&](const Alias& written) {
    return groundObjs_.contains(written.obj);
  };
  if (!n.two) return reference(n.flat[0]) && !declaredGround(n.written[0]) && needsBranch;
  return (n.flat[0] == n.flat[1] || (reference(n.flat[0]) && reference(n.flat[1]))) && n.written[0] != n.written[1] &&
         !(declaredGround(n.written[0]) && declaredGround(n.written[1]));
}

// The branch of `owner` between terminals that are one net outside; `reversed`: the access runs against it.
const Flattener::TiedBranch& Flattener::tiedBranch(uint32_t owner, AccessNets n, bool& reversed) {
  reversed = n.two && n.written[1] < n.written[0];
  if (reversed) {
    std::swap(n.written[0], n.written[1]);
    std::swap(n.refs[0], n.refs[1]);
  }
  TiedBranch& branch = tied_[{owner, n.written}];
  if (branch.name.valid()) return branch;
  std::string terminals;
  for (const Alias& w : std::span(n.written).first(n.two ? 2 : 1)) {
    const elab::Decl& o = d.objects[w.obj];
    if (!terminals.empty()) terminals += ",";
    terminals += d.scopes[o.scope].module == owner ? std::string(c.strings.str(o.name)) : netName(w.obj);
    if (w.index != kWhole) terminals += "[" + std::to_string(w.index) + "]";
  }
  branch = TiedBranch{c.strings.intern(instanceName(owner) + ".tied(" + terminals + ")"), n.refs[0], n.refs[1], n.two,
                      ast.mainToken(NodeId(d.scopes[owner].defNode))};
  return branch;
}

// The branch by name, without its direction, for the rules across instances (crossInstanceRules).
std::string Flattener::spelledBranch(const AccessNets& n, uint32_t writer) const {
  if (n.owner == top_ && !n.hier) {
    const auto [a, b] = pairOf(n.flat[0], n.flat[1]);
    return branchName("", a, b);
  }
  // (between nets it names hierarchically, the writer creates a branch of its own, LRM 5.6.8.1)
  const std::string_view path = relPath(n.hier && !n.instanceNamed ? writer : n.owner);
  std::vector<std::string> nets;
  for (uint32_t node : n.nodes) {
    const auto [first, last] = extents_.expression(node);
    std::string& net = nets.emplace_back();
    for (uint32_t t = first; t <= last; ++t) net += el.tokText(t);
  }
  std::ranges::sort(nets);
  return std::string(path) + (path.empty() ? "branch(" : ".branch(") + nets[0] +
         (nets.size() > 1 ? "," + nets[1] : "") + ")";
}

// The access function that the flat net has for what `callee` asks of net `obj`; invalid: `callee` itself.
Symbol Flattener::flatAccessFunction(uint32_t callee, uint32_t obj, uint32_t scope) const {
  // its V and I are the potential and flow of whatever its nets have (E.3.2)
  if (isPrimitive(d.scopes[scope].module)) {
    const DiscInfo* di = disciplines_.find(netClassDisc(obj));
    return !di ? Symbol() : isPotentialName(callee) ? di->potentialAccess : di->flowAccess;
  }
  // A segment of a compatible discipline other than the flat net's (7.2.3): `V(port)` of an electrical port on a
  // net of another discipline with units V and A.
  const Symbol segment = declDisc(obj);
  const auto flat = classDisc_.find(netTarget(obj).obj);
  if (!segment.valid() || flat == classDisc_.end() || flat->second == segment) return Symbol();
  const DiscInfo *own = disciplines_.find(segment), *node = disciplines_.find(flat->second);
  if (!own || !node) return Symbol();
  const Symbol called = el.tokSym(callee);
  return called == own->potentialAccess ? node->potentialAccess
         : called == own->flowAccess    ? node->flowAccess
                                        : Symbol();
}

// `F(a, b)` / `F(a)` on nets, or `F(inst.branch(a, b))`: in an instance other than the top, or with a net named
// hierarchically, the access is written on the flat nets, or on the tied or isolated branch that stands for them.
// True: nothing in it is left to collect. (Lowering keys an unnamed branch by its two nets.)
// EXTEND(hierarchy): a branch of its own per instance once lowering keys branches by declaration (docs/analog.md).
bool Flattener::accessCall(uint32_t node, uint32_t scope, Source* src) {
  AccessNets n;
  if (const AccessKind kind = accessNets(node, scope, src != nullptr, n); kind != AccessKind::Nets)
    return kind == AccessKind::Refused;
  const uint32_t callee = ast.mainToken(NodeId(node)), writer = d.scopes[scope].module;
  const bool potential = isPotentialName(callee), tied = tiedTerminals(n, src || !potential);
  const Symbol fa = n.flat[0], fb = n.flat[1];
  // Whose branch it is: `inst.branch(a, b)` names it; nets named hierarchically are the
  // writer's own new branch when the writer contributes to it (LRM 5.6.8.1), else the
  // branch of the instance the nets belong to; otherwise the writer's.
  uint32_t branchOwner = n.instanceNamed ? n.owner : writer;
  if (n.hier && !n.instanceNamed) {
    std::array<Alias, 2> ends = n.written;
    if (n.two && ends[1] < ends[0]) std::swap(ends[0], ends[1]);  // (as tiedBranch has them)
    const std::pair tie{writer, ends};
    const std::pair pair{writer, pairKey(fa, fb)};
    if (src && tied) writerTies_.insert(tie);
    if (src && !tied) writerContributes_.insert(pair);
    if (tied ? !writerTies_.contains(tie) : !writerContributes_.contains(pair)) branchOwner = n.hierTarget;
  }
  if (recordSources_ && !tied) {
    const auto disc = classDisc_.find(n.target[0].obj);
    accesses_.push_back(Access{fa, fb, branchOwner, potential, src != nullptr,
                               disc != classDisc_.end() ? disc->second : Symbol(), n.hier && !src, writer,
                               n.hierTarget});
  }
  AccessRepl to{callee, Symbol(), n.refs[0], n.refs[1], n.two, false};
  bool rewritten = n.owner != top_ || n.hier || tied;
  if (tied) {
    bool reversed = false;
    to.a = NetRef{tiedBranch(branchOwner, n, reversed).name};
    to.two = false;
    to.minus = reversed && !src && !potential;  // (the potential is 0)
    if (src) {
      src->resolved = src->tied = true;
      src->reversed = reversed;
    }
  } else {
    if (src) {
      src->resolved = true;
      if (hierAccesses_) src->branch = spelledBranch(n, writer);
      src->a = fa;
      src->b = fb;
      src->hier = n.hier;
      src->named = false;
      src->owner = writer;
    }
    // A branch whose two nets another instance uses too goes through a net of its own (isolateBranches).
    if (auto it = iso_.find({branchOwner, pairKey(fa, fb)}); it != iso_.end()) {
      const NetRef own{it->second.net};
      const Symbol replaced = it->second.replaced;
      if (fb.valid() && replaced != fb && (replaced.valid() || !groundNets_.contains(fb.v))) {
        to.a = own;
      } else {  // the ground side of (out) or (out, gnd), or the net replaced
        to.b = own;
        to.two = true;
      }
      rewritten = true;
    }
  }
  if (!rewritten) return false;
  const Symbol access = flatAccessFunction(callee, n.written[0].obj, scope);
  to.access = access.valid() ? access : el.tokSym(callee);
  accessCalls_.push_back(to);
  const auto [first, last] = extents_.expression(node);
  replace(first, last, [this, at = accessCalls_.size() - 1](size_t) { writeAccess(accessCalls_[at]); });
  return true;
}

void Flattener::writeAccess(const AccessRepl& r) {
  if (r.minus) {
    push(TK::LParen, r.callee);
    push(TK::Minus, r.callee);
  }
  if (r.access == el.tokSym(r.callee))
    copy(r.callee);
  else
    name(r.access, r.callee);
  push(TK::LParen, r.callee);
  net(r.a, r.callee);
  if (r.two) {
    push(TK::Comma, r.callee);
    net(r.b, r.callee);
  }
  push(TK::RParen, r.callee);
  if (r.minus) push(TK::RParen, r.callee);
}

// Lowering keys an unnamed branch by its two nets (lower_amir.cpp), so the branches two
// instances have between the same two nets would be one branch of the flat module, and a
// potential source of one would take over the flow contributions of the others (a switch
// branch). Where an instance contributes a potential to a pair other instances use too,
// every instance but the source's (the top's, if it is the top's) reaches the pair through
// a net of its own, tied to the pair by a 0 V source: its branch is then its own, and the
// circuit is the same. (A run without `solve` holds that net at 0, like every net the
// testbench does not name.) An instance that only reads the potential of the pair reads it directly.
// EXTEND(hierarchy): not needed once lowering keys branches by declaration.
void Flattener::isolateBranches() {
  struct Info {
    // users: owners that do more than read the potential
    std::vector<uint32_t> potentialOwners, users, contributors, flowReaders;
    bool potential = false;
  };
  // Which of the lists of a pair an owner is in: thousands of instances may share one pair of nets.
  enum Role : uint8_t { kUser = 1, kContributor = 2, kFlowReader = 4, kPotentialOwner = 8 };
  std::unordered_map<uint32_t, uint8_t> roles;
  const auto add = [&](std::vector<uint32_t>& to, uint32_t owner, Role role) {
    uint8_t& has = roles[owner];
    if (!(has & role)) to.push_back(owner);
    has |= role;
  };
  const auto is = [&](uint32_t owner, Role role) {
    const auto it = roles.find(owner);
    return it != roles.end() && (it->second & role) != 0;
  };
  for (Access& acc : accesses_)
    if (acc.hierProbe)
      acc.owner = writerContributes_.count({acc.writer, pairKey(acc.a, acc.b)}) ? acc.writer : acc.target;
  // The accesses grouped by pair, in their own order within a pair.
  std::vector<std::pair<uint64_t, uint32_t>> byPair(accesses_.size());
  for (uint32_t i = 0; i < accesses_.size(); ++i) byPair[i] = {pairKey(accesses_[i].a, accesses_[i].b), i};
  std::ranges::sort(byPair);
  for (size_t first = 0, end; first < byPair.size(); first = end) {
    const uint64_t key = byPair[first].first;
    const uint32_t firstOwner = accesses_[byPair[first].second].owner;
    bool several = false;
    for (end = first; end < byPair.size() && byPair[end].first == key; ++end)
      several |= accesses_[byPair[end].second].owner != firstOwner;
    if (!several) continue;  // one instance's own branch
    Info in;
    roles.clear();
    for (size_t k = first; k < end; ++k) {
      const Access& acc = accesses_[byPair[k].second];
      if (acc.contribution || !acc.potential) add(in.users, acc.owner, kUser);
      if (acc.contribution) add(in.contributors, acc.owner, kContributor);
      if (!acc.potential && !acc.contribution) add(in.flowReaders, acc.owner, kFlowReader);
      if (acc.potential && acc.contribution) add(in.potentialOwners, acc.owner, kPotentialOwner), in.potential = true;
    }
    // A potential source, or a flow that is read back, is each instance's own branch: an
    // unnamed branch belongs to the module that writes it (LRM 5.4.2, 5.6.8.1), so a probe
    // of the pair inside an instance reads that instance's flow, not the sum of parallel ones.
    // (A flow written by one instance and read elsewhere stays one branch.)
    bool flowsMeet = !in.potential && in.contributors.size() >= 2 &&
                     std::ranges::any_of(in.flowReaders, [&](uint32_t r) { return is(r, kContributor); });
    if (!(in.potential || flowsMeet)) continue;
    const Access& acc = accesses_[byPair[first].second];
    const auto [a, b] = pairOf(acc.a, acc.b);
    uint32_t keeper = !in.potentialOwners.empty() ? (is(top_, kPotentialOwner) ? top_ : in.potentialOwners[0])
                                                  : (is(top_, kContributor) ? top_ : in.contributors[0]);
    // reading the pair's potential is the same through either branch
    for (uint32_t o : in.potential ? in.users : in.contributors) {
      if (o == keeper || o >= d.scopes.size()) continue;
      std::string_view rp = relPath(o);
      const std::string net = branchName(rp.empty() ? c.strings.str(d.scopes[o].name) : rp, a, b);
      iso_[{o, key}] = Iso{c.strings.intern(net), b, acc.disc, ast.mainToken(NodeId(d.scopes[o].defNode))};
    }
  }
  std::vector<std::tuple<uint32_t, std::string, const Iso*>> order;
  for (const auto& [at, iso] : iso_) {
    Symbol a(static_cast<uint32_t>(at.second >> 32)), b(static_cast<uint32_t>(at.second));
    order.emplace_back(at.first,
                       (a.valid() ? std::string(c.strings.str(a)) : std::string()) + "|" +
                           (b.valid() ? std::string(c.strings.str(b)) : std::string()),
                       &iso);
  }
  std::ranges::sort(order);
  isoOrder_.clear();
  for (const auto& [owner, names, iso] : order) isoOrder_.push_back(iso);
}

// Contributions that meet across instances (LRM 5.6.8.1).
void Flattener::crossInstanceRules() {
  if (sources_.empty()) return;
  // A branch with potential contributions from one instance and flow contributions from
  // another would be a switch branch across the hierarchy.
  std::unordered_map<std::string, std::vector<const Source*>> byBranch;
  for (const Source& src : sources_) byBranch[src.branch].push_back(&src);
  for (auto& [branch, list] : byBranch) {
    for (const Source* x : list) {
      if (!x->potential) continue;
      for (const Source* y : list)
        if (!y->potential && x->owner != y->owner && (x->hier || y->hier)) {
          const Source* h = y->hier ? y : x;
          const Source* o = h == y ? x : y;
          rule(h->node, "this " + std::string(h->potential ? "potential" : "flow") + " contribution and the " +
                            (o->potential ? "potential" : "flow") + " contribution of `" + instanceName(o->owner) +
                            "` would make the branch a switch branch across the hierarchy (LRM 5.6.8.1)");
          return;
        }
    }
  }
  // A potential source the writer creates between nets of another instance must not close
  // a loop of potential sources.
  std::unordered_map<uint32_t, uint32_t> parent;  // by the nets' names
  std::function<uint32_t(uint32_t)> find = [&](uint32_t x) -> uint32_t {
    auto it = parent.find(x);
    if (it == parent.end() || it->second == x) return x;
    return it->second = find(it->second);
  };
  // A loop whose sources are all written in one module is that module's own (its author sees
  // it): only a loop that also holds another instance's source is refused.
  std::unordered_map<uint32_t, std::vector<uint32_t>> ownersOf;  // a component -> the instances with a source in it
  auto join = [&](uint32_t a, uint32_t b, uint32_t owner) {
    std::vector<uint32_t> merged = ownersOf[b];
    if (a != b)
      for (uint32_t o : ownersOf[a])
        if (!std::ranges::contains(merged, o)) merged.push_back(o);
    if (!std::ranges::contains(merged, owner)) merged.push_back(owner);
    parent[a] = b;
    ownersOf[b] = std::move(merged);
  };
  std::unordered_set<std::string> seenBranch;
  for (const Source& src : sources_) {
    if (!src.potential || src.named || src.hier) continue;
    if (!seenBranch.insert(src.branch).second) continue;
    join(find(src.a.v), find(src.b.v), src.owner);
  }
  for (const Source& src : sources_) {
    if (!src.potential || src.named || !src.hier) continue;
    const uint32_t a = find(src.a.v), b = find(src.b.v);
    if (a == b) {
      uint32_t other = kNone32;
      for (uint32_t o : ownersOf[a])
        if (o != src.owner && other == kNone32) other = o;
      if (other != kNone32) {
        const std::string who = instanceName(other);
        rule(src.node, "this potential contribution closes a loop of potential sources with a contribution from `" +
                           who + "` (LRM 5.6.8.1)");
        return;
      }
    }
    join(a, b, src.owner);
  }
}

}  // namespace vams::hier
