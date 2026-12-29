// $analog_node_alias and $analog_port_alias (LRM 9.20), and top-level modules that belong to one flat module
// because they name each other (6.2.1).
#include "flattener.h"
#include "../mixed/mixed_impl.h"

#include <functional>
#include <ranges>

namespace vams::hier {

bool Flattener::readsName(uint32_t node) const {
  if (!node) return false;
  NodeKind k = ast.kind(NodeId(node));
  if (k == NodeKind::Ident || k == NodeKind::Member) return true;
  bool any = false;
  ast.forEachChild(NodeId(node), [&](NodeId ch) { any = any || readsName(ch.v); });
  return any;
}

void Flattener::aliasCallsIn(uint32_t scope, uint32_t node, std::vector<std::pair<uint32_t, Alias>>& joins) {
  if (!node) return;
  NodeId n(node);
  NodeKind k = ast.kind(n);
  if (k == NodeKind::If || k == NodeKind::IfElse) {  // a constant condition picks its arm; another: neither is resolved
    IfView v{ast, n};
    aliasCallsIn(scope, v.cond().v, joins);  // `if ($analog_node_alias(n, "...") == 0) $error(...);` (7.8.6)
    elab::Value cv;
    ++el.quiet;
    bool known = el.constValue(scope, v.cond().v, cv, true);
    --el.quiet;
    if (!known) return;
    if (readsName(v.cond().v)) {  // a parameter's: both arms, each under its condition
      aliasConds_.push_back(AliasCond{v.cond().v, scope, true});
      aliasCallsIn(scope, v.thenStmt().v, joins);
      aliasConds_.back().then = false;
      aliasCallsIn(scope, v.elseStmt().v, joins);
      aliasConds_.pop_back();
      return;
    }
    bool taken = cv.isReal ? cv.r != 0.0 : lv::truth(cv.v) == Bit::One;
    aliasCallsIn(scope, taken ? v.thenStmt().v : v.elseStmt().v, joins);
    return;
  }
  if (k == NodeKind::Call && ts.kind(ast.mainToken(n)) == TK::SystemIdentifier && ast.list(n).size() == 2)
    if (const std::string_view fn = el.tokText(ast.mainToken(n));
        fn == "$analog_node_alias" || fn == "$analog_port_alias") {
      aliasCall(scope, node, joins);
      return;
    }
  ast.forEachChild(n, [&](NodeId ch) { aliasCallsIn(scope, ch.v, joins); });
}

// One call: its value (1: the net is joined to the node the path names), and the join.
void Flattener::aliasCall(uint32_t scope, uint32_t call, std::vector<std::pair<uint32_t, Alias>>& joins) {
  const std::string fn(el.tokText(ast.mainToken(NodeId(call))));
  const uint32_t net = el.unwrap(ast.list(NodeId(call))[0]), path = el.unwrap(ast.list(NodeId(call))[1]);
  const elab::Entity local = ast.kind(NodeId(net)) == NodeKind::Ident
                                 ? d.lookupLexical(scope, el.tokSym(ast.mainToken(NodeId(net))))
                                 : elab::Entity{};
  int64_t& result = aliasCalls_[{scope, call}];
  result = 0;
  if (local.kind != elab::Entity::Object || d.objects[local.id].kind != elab::ObjKind::Net)
    return rule(
        net, "the first argument of `" + fn + "` is a net the module declares with a continuous discipline (LRM 9.20)");
  const elab::Decl& own = d.objects[local.id];
  if (own.isPort || connected_.contains(local.id))
    return rule(net, "the first argument of `" + fn + "`, `" + std::string(c.strings.str(own.name)) +
                         "`, is a port or connected to one: it must be a net of the module alone (LRM 9.20)");
  const std::optional<std::string> text = aliasPath(scope, path);
  if (!text)
    return rule(path,
                "the second argument of `" + fn + "` is a constant string: a literal or a string parameter (LRM 9.20)");
  aliasNets_.insert(local.id);
  if (!own.dims.empty() || elems_.contains(local.id)) return;
  const std::optional<Alias> target = nodeNamed(scope, *text);
  if (!target) return;
  const elab::Decl& node = d.objects[target->obj];
  const Symbol ownDisc = declDisc(local.id), nodeDisc = declDisc(target->obj);
  if (fn == "$analog_port_alias" && !node.isPort) return;
  if (ownDisc.valid() && nodeDisc.valid() && !disciplines_.compatible(ownDisc, nodeDisc)) return;
  if (netTarget(target->obj).obj == netTarget(local.id).obj) return;
  if (own.hasRange && target->index != kWhole) return;  // a whole local vector joins a scalar node only
  result = 1;
  aliasTargets_.emplace_back(target->obj, path);
  if (!aliasConds_.empty() && target->index == kWhole && !own.hasRange)
    condTies_.push_back(CondTie{local.id, target->obj, aliasConds_});
  else
    joins.emplace_back(local.id, *target);  // the last call for a net wins
}

// The path argument: a string literal, or a constant string expression (a string parameter a connect rule sets,
// LRM 7.7.3).
std::optional<std::string> Flattener::aliasPath(uint32_t scope, uint32_t node) {
  if (ast.kind(NodeId(node)) == NodeKind::StringLit) {
    const std::string_view text = el.tokText(ast.mainToken(NodeId(node)));
    return std::string(text.size() >= 2 ? text.substr(1, text.size() - 2) : std::string_view());
  }
  elab::Value v;
  ++el.quiet;
  const bool known = el.constValue(scope, node, v, true) && !v.isReal && v.v.width() % 8 == 0;
  --el.quiet;
  return known ? std::optional(textOf(v.v)) : std::nullopt;
}

// The node a path names, seen from `scope`: a top-level module (or, as in 6.7, the first scope around `scope` that
// has the first name), then instances, then the net: a scalar, or an element `bus[k]` of a vector.
std::optional<Flattener::Alias> Flattener::nodeNamed(uint32_t scope, std::string_view path) const {
  const bool rooted = path.starts_with("$root.");
  if (rooted) path.remove_prefix(6);
  std::vector<std::string_view> comps;
  for (const auto part : std::views::split(path, '.')) comps.emplace_back(part.begin(), part.end());
  if (comps.size() < 2) return std::nullopt;
  uint32_t cur = kNone32;
  if (!rooted) {
    const Symbol first = c.strings.intern(comps[0]);
    if (const elab::Entity e = d.lookupLexical(scope, first); e.kind == elab::Entity::Scope)
      cur = e.id;
    else
      cur = d.upwardScope(scope, first);
  }
  for (uint32_t t : cur == kNone32 ? std::span<const uint32_t>(d.topScopes) : std::span<const uint32_t>())
    if (comps[0] == c.strings.str(d.scopes[t].name) || comps[0] == c.strings.str(d.scopes[t].moduleName)) cur = t;
  for (size_t i = 1; i + 1 < comps.size() && cur != kNone32; ++i) {
    const elab::Entity e = d.member(cur, c.strings.intern(comps[i]));
    cur = e.kind == elab::Entity::Scope ? e.id : kNone32;
  }
  if (cur == kNone32) return std::nullopt;
  std::string_view net = comps.back();
  int64_t index = kWhole;
  if (const size_t bracket = net.find('['); bracket != std::string_view::npos && net.back() == ']') {
    index = std::strtoll(std::string(net.substr(bracket + 1)).c_str(), nullptr, 10);
    net = net.substr(0, bracket);
  }
  const elab::Entity e = d.member(cur, c.strings.intern(net));
  if (e.kind != elab::Entity::Object || d.objects[e.id].kind != elab::ObjKind::Net) return std::nullopt;
  const elab::Decl& o = d.objects[e.id];
  if (o.hasRange != (index != kWhole)) return std::nullopt;  // a whole vector, or a bit of a scalar
  if (o.hasRange && o.range.offset(index) < 0) return std::nullopt;
  return Alias{e.id, index};
}

void Flattener::resolveAliases() {
  std::vector<std::pair<uint32_t, Alias>> joins;
  if (ts.toks.size() && std::ranges::contains(ts.toks.column<TokenStream::Kind>(), TK::SystemIdentifier)) {
    for (const Alias& a : alias_)
      if (a.obj != kNone32) connected_.insert(a.obj);
    for (const auto& [obj, bits] : elems_)
      for (const Alias& bit : bits)
        if (bit.obj != kNone32) connected_.insert(bit.obj);
  }
  for (uint32_t s = 0; s < d.scopes.size(); ++s) {
    for (uint32_t item : scopeItems(s)) {
      uint32_t node = el.unwrap(item);
      if (ast.kind(NodeId(node)) == NodeKind::AnalogBlock && ts.kind(ast.mainToken(NodeId(node)) + 1) == TK::KwInitial)
        aliasCallsIn(s, ast.lhs(NodeId(node)), joins);
    }
  }
  for (const auto& [target, node] : aliasTargets_)
    if (aliasNets_.contains(target))
      rule(node, "`" + std::string(c.strings.str(d.objects[target].name)) +
                     "` is itself the net of an alias call: an alias refers to a node that is none (LRM 9.20)");
  std::unordered_map<uint32_t, Alias> last;
  for (const auto& [local, target] : joins) last[local] = target;
  std::erase_if(condTies_, [&](const CondTie& t) { return last.count(t.local) != 0; });  // an unconditional call wins
  for (const auto& [local, target] : last) {
    if (d.objects[local].hasRange) {  // a whole vector: every bit joins the node (LRM 9.20)
      elems_[local].assign(static_cast<size_t>(d.objects[local].range.size()), target);
      continue;
    }
    if (alias_[local].obj == kNone32) alias_[local] = target;
  }
}

void Flattener::joinTops() {
  if (d.topScopes.size() < 2) return;
  std::unordered_map<uint32_t, std::vector<uint32_t>> names;  // top -> the tops named directly
  auto join = [&](uint32_t from, uint32_t to) {
    from = topOf_[from], to = topOf_[to];
    if (from != to && d.scopes[from].parent == 0 && d.scopes[to].parent == 0 && !std::ranges::contains(names[from], to))
      names[from].push_back(to);
  };
  for (uint32_t o = 0; o < d.objects.size(); ++o)
    if (d.objects[o].kind == elab::ObjKind::Net && alias_[o].obj != kNone32)
      join(d.objects[o].scope, d.objects[alias_[o].obj].scope);
  for (const auto& [obj, bits] : elems_)
    for (const Alias& bit : bits)
      if (bit.obj != kNone32) join(d.objects[obj].scope, d.objects[bit.obj].scope);
  for (const CondTie& t : condTies_) join(d.objects[t.local].scope, d.objects[t.target].scope);
  if (ast.mayHave(NodeKind::Member))
    for (uint32_t s = 0; s < d.scopes.size(); ++s) {
      if (d.scopes[s].kind != elab::ScopeKind::Module || !d.scopes[s].defNode) continue;
      std::function<void(NodeId)> walk = [&](NodeId n) {
        if (ast.kind(n) != NodeKind::Member) return ast.forEachChild(n, walk);
        const auto [e, found, comps, used] = resolveQuietly(n.v, s);
        if (e.kind == elab::Entity::Object)
          join(s, d.objects[e.id].scope);
        else if (e.kind == elab::Entity::Param)
          join(s, d.params[e.id].scope);
        else if (e.kind == elab::Entity::Branch)
          join(s, d.branches[e.id].scope);
        else if (e.kind == elab::Entity::Scope)
          join(s, e.id);
      };
      walk(NodeId(d.scopes[s].defNode));
    }
  if (names.empty()) return joinDesign();
  for (uint32_t t : d.topScopes) {
    std::vector<uint32_t> all;
    std::function<void(uint32_t)> reach = [&](uint32_t from) {
      for (uint32_t to : names[from])
        if (to != t && !std::ranges::contains(all, to)) all.push_back(to), reach(to);
    };
    reach(t);
    if (!all.empty()) joins_[t] = std::move(all);
  }
  for (const auto& [by, held] : joins_)
    for (uint32_t t : held) {
      const auto back = joins_.find(t);
      const bool both = back != joins_.end() && std::ranges::contains(back->second, by);
      if (!both || by > t) absorbed_.insert(t);
    }
  joinDesign();
}

// A run simulates the design: every module nobody instantiates (6.2.1), related to the others or
// not. The one the testbench is of holds them. (A library has a device for each instead.)
void Flattener::joinDesign() {
  if (!runsDesign(c)) return;
  const uint32_t main = testbenchTop(c);
  uint32_t holder = kNone32;
  std::vector<uint32_t> tops;
  const std::unordered_set<uint32_t> design = designTops(c);
  for (uint32_t t : d.topScopes) {
    if (!design.contains(d.scopes[t].defNode) ||
        el.spiceNames.count(std::string(c.strings.str(d.scopes[t].moduleName))))
      continue;
    tops.push_back(t);
    if (d.scopes[t].defNode == main) holder = t;
  }
  if (holder == kNone32 || tops.size() < 2) return;
  std::vector<uint32_t>& held = joins_[holder];
  const std::unordered_set<uint32_t> named(held.begin(), held.end());
  for (uint32_t t : tops) {
    if (t == holder) continue;
    if (!named.contains(t)) held.push_back(t);
    absorbed_.insert(t);
  }
  absorbed_.erase(holder);
  if (c.mixed)
    for (uint32_t t : held) c.mixed->joinedTops.insert(d.scopes[t].path);
}

}  // namespace vams::hier
