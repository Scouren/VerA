// What the hierarchy decides of the system functions: the system parameters $mfactor, $xposition, ... (LRM 6.3.6,
// Table 9-29), $simprobe (9.16) and $port_connected (9.19).
#include "flattener.h"

#include <algorithm>
#include <cmath>
#include <functional>

namespace vams::hier {

Flattener::GeoSet Flattener::identityGeo() {
  GeoSet g;
  g[0].c = g[4].c = g[5].c = 1;
  return g;
}

const Flattener::Geo* Flattener::geoOf(uint32_t scope, int which) const {
  uint32_t s = d.scopes[scope].module;
  return s < sys_.size() ? &sys_[s][which] : nullptr;
}

// The instance's multiplicity, when it is not 1 (null: 1).
const Flattener::Geo* Flattener::mOf(uint32_t scope) const {
  const Geo* g = geoOf(scope, 0);
  return g && (g->c != 1.0 || !g->terms.empty()) ? g : nullptr;
}

// Writes a value of Table 9-29 as an expression.
void Flattener::emitGeo(const Geo& g, int which, uint32_t loc) {
  if (g.terms.empty()) {
    realLit(g.c, loc);
    return;
  }
  static constexpr std::string_view kNames[] = {"$mfactor", "$xposition", "$yposition", "$angle", "$hflip", "$vflip"};
  bool product = which == 0 || which >= 4;
  auto body = [&] {
    push(TK::LParen, loc);
    realLit(g.c, loc);
    for (const GeoTerm& t : g.terms) {
      push(product ? TK::Star : TK::Plus, loc);
      push(TK::LParen, loc);
      if (t.value == 0) {
        uint32_t k = push(TK::SystemIdentifier, loc);
        patches_->push_back(TokenPatch{k, c.strings.intern(kNames[which]).v});
      } else {
        ReplList saved;  // inside another item's replacement: keep its own
        std::swap(saved, repl_);
        auto [a, b] = extents_.expression(t.value);
        collect(t.value, t.scope);
        emitRange(a, b);
        std::swap(saved, repl_);
      }
      push(TK::RParen, loc);
    }
    push(TK::RParen, loc);
  };
  if (which != 3) {
    body();
    return;
  }
  // (s - 360 * floor(s / 360)): the sum modulo 360 (Table 9-29)
  push(TK::LParen, loc);
  body();
  push(TK::Minus, loc);
  realLit(360.0, loc);
  push(TK::Star, loc);
  name("floor", loc);
  push(TK::LParen, loc);
  body();
  push(TK::Slash, loc);
  realLit(360.0, loc);
  push(TK::RParen, loc);
  push(TK::RParen, loc);
}

// System parameters given to instances (LRM 6.3.6): `.$mfactor(m)` on the instance or
// `.$mfactor = m;` in a paramset. The multiplicity of an instance is the product down
// the hierarchy.
void Flattener::computeSystemParams() {
  // Table 9-29: an override is relative to the parent's value: positions add, angles add
  // modulo 360, flips and the multiplicity multiply.
  static constexpr std::string_view kNames[] = {"$mfactor", "$xposition", "$yposition", "$angle", "$hflip", "$vflip"};
  auto apply = [&](GeoSet& g, uint32_t scope) {
    auto sa = el.sysAssigns.find(scope);
    if (sa == el.sysAssigns.end()) return;
    for (const elab::Elaborator::SysAssign& as : sa->second) {
      std::string nm(kNames[as.which]);
      elab::Value v;
      ++el.quiet;
      bool ok = el.constValue(as.scope, as.value, v, true);
      --el.quiet;
      if (!ok) {
        rule(as.value, "the value of `" + nm + "` is a constant expression (LRM 6.3.6)");
        continue;
      }
      double x = v.isReal ? v.r : lv::toReal(v.v, true);
      // A value that reads a parameter is written out as an expression: a card or a
      // psweep point may give the parameter another value.
      bool dynamic = false;
      std::function<void(uint32_t)> scan = [&](uint32_t node) {
        if (dynamic || node == 0) return;
        NodeKind k = ast.kind(NodeId(node));
        if (k == NodeKind::Ident || k == NodeKind::Member) {
          dynamic = true;
          return;
        }
        ast.forEachChild(NodeId(node), [&](NodeId ch) { scan(ch.v); });
      };
      scan(as.value);
      Geo& t = g[as.which];
      switch (as.which) {
        case 0:
          if (!(x > 0)) rule(as.value, "Table 9-29 allows only $mfactor > 0");
          break;
        case 3:
          if (x < 0 || x >= 360) rule(as.value, "Table 9-29 allows only 0 <= $angle < 360");
          break;
        case 4:
        case 5:
          if (x != 1 && x != -1) rule(as.value, "Table 9-29 allows only +1 and -1 for `" + nm + "`");
          break;
        default: break;
      }
      bool product = as.which == 0 || as.which >= 4;
      if (dynamic)
        t.terms.push_back(GeoTerm{as.value, as.scope});
      else if (product)
        t.c *= x;
      else if (as.which == 3)
        t.c = std::fmod(t.c + x, 360.0);
      else
        t.c += x;
    }
  };
  sys_.assign(d.scopes.size(), identityGeo());
  // The top-level module's own values: a card sets them through an alias (`aliasparam rot
  // = $angle;`, LRM 3.4.7), else Table 9-29's defaults.
  for (uint32_t top : d.topScopes)
    for (uint32_t item :
         d.scopes[top].defNode ? ast.list(NodeId(d.scopes[top].defNode)) : std::span<const uint32_t>()) {
      uint32_t u = el.unwrap(item);
      if (ast.kind(NodeId(u)) != NodeKind::AliasParam) continue;
      NodeId t(ast.lhs(NodeId(u)));
      if (ast.kind(t) != NodeKind::Call || ts.kind(ast.mainToken(t)) != TK::SystemIdentifier) continue;
      int w = elab::Elaborator::systemParamIndex(el.tokText(ast.mainToken(t)));
      if (w > 0 && sys_[top][w].terms.empty()) sys_[top][w].terms.push_back(GeoTerm{0, top});
    }
  for (uint32_t s = 0; s < d.scopes.size(); ++s) {
    const elab::Scope& sc = d.scopes[s];
    if (sc.kind != elab::ScopeKind::Module || sc.instNode == 0) continue;
    GeoSet g = sys_[d.scopes[sc.parent].module];
    // each paramset level reads the values its own level gives
    if (auto pc = el.paramsetChain.find(s); pc != el.paramsetChain.end())
      for (uint32_t ps : pc->second) {
        apply(g, ps);
        sys_[ps] = g;
      }
    apply(g, s);
    sys_[s] = g;
  }
}

// System functions whose value the hierarchy fixes. True: the whole call was replaced.
bool Flattener::systemCall(uint32_t node, uint32_t scope) {
  const NodeId n(node);
  const std::string_view s = el.tokText(ast.mainToken(n));
  const uint32_t module = d.scopes[scope].module;
  const bool isTop = module == top_;
  const std::span<const uint32_t> args = ast.list(n);
  const auto [first, last] = extents_.expression(node);
  if (const int which = elab::Elaborator::systemParamIndex(s); which >= 0 && !isTop && args.empty()) {
    const Geo* g = geoOf(scope, which);
    if (g) replace(first, last, [this, g, which, first](size_t) { emitGeo(*g, which, first); });
    return g != nullptr;
  }
  std::optional<int64_t> number;
  if (s == "$analog_node_alias" || s == "$analog_port_alias") {  // under a condition: sema answers 0
    if (auto it = aliasCalls_.find({scope, node}); it != aliasCalls_.end()) number = it->second;
  } else if (s == "$param_given" && !isTop && args.size() == 1) {
    number = paramGiven(args[0], scope);
  } else if (s == "$port_connected" && !isTop && args.size() == 1) {
    number = portConnected(args[0], scope);
  } else if (s == "$simparam$str" && args.size() == 1) {
    const std::optional<std::string> text = simparamText(args[0], scope);
    if (text) replace(first, last, [this, text = *text, first](size_t) { stringLit(text, first); });
    return text.has_value();
  } else if (s == "$simprobe" && args.size() >= 2) {
    return simprobe(node, scope);
  }
  if (number) replace(first, last, first, Emit{Emit::Int, Symbol(), *number});
  return number.has_value();
}

std::optional<int64_t> Flattener::paramGiven(uint32_t arg, uint32_t scope) const {
  if (ast.kind(NodeId(arg)) != NodeKind::Ident) return std::nullopt;
  const elab::Entity e = d.lookupLexical(scope, el.tokSym(ast.mainToken(NodeId(arg))));
  if (e.kind != elab::Entity::Param) return std::nullopt;  // sema reports what is wrong with the argument
  return d.params[e.id].source != elab::Param::Default;
}

std::optional<int64_t> Flattener::portConnected(uint32_t arg, uint32_t scope) const {
  if (ast.kind(NodeId(arg)) != NodeKind::Ident) return std::nullopt;
  const elab::Entity e = d.lookupLexical(scope, el.tokSym(ast.mainToken(NodeId(arg))));
  if (e.kind != elab::Entity::Object || !d.objects[e.id].isPort) return std::nullopt;
  const uint32_t module = d.scopes[scope].module;
  const std::vector<elab::PortInfo>& ports = d.modulePorts.at(module);
  return std::ranges::any_of(d.scopes[module].bindings, [&](const elab::PortBinding& pb) {
    return pb.port < ports.size() && ports[pb.port].obj == e.id && pb.actual != 0;
  });
}

// $simparam$str("module" | "instance" | "path") (LRM Table 9-28); the run-time library knows the top's own.
std::optional<std::string> Flattener::simparamText(uint32_t arg, uint32_t scope) const {
  if (ast.kind(NodeId(arg)) != NodeKind::StringLit) return std::nullopt;
  const std::string_view what = el.tokText(ast.mainToken(NodeId(arg)));
  const uint32_t module = d.scopes[scope].module;
  const bool isTop = module == top_;
  if (what == "\"module\"" && !isTop) return std::string(c.strings.str(d.scopes[module].moduleName));
  if (what == "\"instance\"" && !isTop) return d.scopes[module].path;
  if (what != "\"path\"") return std::nullopt;
  uint32_t in = scope;  // the scope the call is in: generate blocks included
  while (inRoutine(in) && d.scopes[in].parent != kNone32) in = d.scopes[in].parent;
  if (in == module && isTop) return std::nullopt;
  return d.scopes[in].path;
}

// $simprobe("instance", "item" [, fallback]) (LRM 9.16): a sibling's parameter or variable, by name.
bool Flattener::simprobe(uint32_t node, uint32_t scope) {
  const std::span<const uint32_t> args = ast.list(NodeId(node));
  auto literal = [&](uint32_t arg) {
    arg = el.unwrap(arg);
    const bool isText = ast.kind(NodeId(arg)) == NodeKind::StringLit;
    const std::string_view t = isText ? el.tokText(ast.mainToken(NodeId(arg))) : std::string_view();
    return std::string(t.size() >= 2 ? t.substr(1, t.size() - 2) : std::string_view());
  };
  const std::string inst = literal(args[0]), what = literal(args[1]);
  const uint32_t parent = d.scopes[d.scopes[scope].module].parent;
  if (parent == kNone32) return false;
  if (inst.empty() || what.empty()) {
    if (args.size() == 3) simprobeAtRunTime(node, scope, inst, what);
    return args.size() == 3;
  }
  if (inst.find('.') != std::string::npos) return false;
  const std::optional<std::string> item = siblingItem(parent, inst, what);
  if (!item) return false;
  const auto [first, last] = extents_.expression(node);
  replace(first, last, first, Emit{Emit::Name, c.strings.intern(*item)});
  return true;
}

// The flat name of parameter or variable `what` of instance `inst` in `parent`.
std::optional<std::string> Flattener::siblingItem(uint32_t parent, const std::string& inst, const std::string& what) {
  const elab::Entity sibling = d.member(parent, c.strings.intern(inst));
  if (sibling.kind != elab::Entity::Scope || d.scopes[sibling.id].kind != elab::ScopeKind::Module) return std::nullopt;
  const Symbol name = c.strings.intern(what);
  elab::Entity e = d.member(sibling.id, name);
  // LRM 6.4.3: a variable of the instance's paramset (chain) with a description
  // replaces the module's output variable of that name; one without hides it.
  if (auto chain = el.paramsetChain.find(sibling.id); chain != el.paramsetChain.end())
    for (uint32_t paramset : chain->second) {
      const std::optional<bool> described = paramsetVariable(paramset, what);
      if (!described) continue;
      if (!*described) return std::nullopt;  // hidden: the fallback, or sema's error
      if (const elab::Entity own = d.member(paramset, name); own.kind == elab::Entity::Object) e = own;
    }
  if (e.kind == elab::Entity::Param) return flatName(d.params[e.id].scope, d.params[e.id].name);
  if (e.kind == elab::Entity::Object && d.objects[e.id].kind != elab::ObjKind::Net)
    return flatName(d.objects[e.id].scope, d.objects[e.id].name);
  return std::nullopt;
}

// Whether paramset scope `paramset` declares a variable `name`, and that with a `desc` attribute.
std::optional<bool> Flattener::paramsetVariable(uint32_t paramset, std::string_view name) const {
  auto describes = [&](uint32_t spec) {
    return ast.kind(NodeId(spec)) == NodeKind::AttrSpec && el.tokText(ast.mainToken(NodeId(spec))) == "desc";
  };
  auto declares = [&](uint32_t x) {
    const NodeKind k = ast.kind(NodeId(x));
    return (k == NodeKind::Ident || k == NodeKind::Declarator) && el.tokText(ast.mainToken(NodeId(x))) == name;
  };
  for (uint32_t item : ast.list(NodeId(d.scopes[paramset].defNode)).subspan(2)) {
    const NodeId decl(el.unwrap(item));
    if (ast.kind(decl) != NodeKind::VarDecl || !std::ranges::any_of(ast.list(decl), declares)) continue;
    return ast.kind(NodeId(item)) == NodeKind::Attributed &&
           std::ranges::any_of(ast.list(ast.lhsNode(NodeId(item))), describes);
  }
  return std::nullopt;
}

// A name known only during simulation (a string variable or parameter): a choice among the siblings' numeric
// parameters and variables, compared by name at run time, the fallback when none matches.
void Flattener::simprobeAtRunTime(uint32_t node, uint32_t scope, const std::string& inst, const std::string& what) {
  struct Candidate {
    std::string instance, item;
    Symbol flat;
  };
  std::vector<Candidate> candidates;
  const uint32_t module = d.scopes[scope].module;
  for (uint32_t sibling : d.scopes[d.scopes[module].parent].children) {
    const elab::Scope& sc = d.scopes[sibling];
    if (sc.kind != elab::ScopeKind::Module || sc.instNode == 0 || sibling == module) continue;
    const std::string instance(c.strings.str(sc.name));
    if (!inst.empty() && instance != inst) continue;
    auto candidate = [&](Symbol name) {
      if (const std::string item(c.strings.str(name)); what.empty() || item == what)
        candidates.push_back({instance, item, flatSym(sibling, name)});
    };
    for (uint32_t p : paramsOf_.of(sibling))
      if (!d.params[p].isLocal && !d.params[p].isString) candidate(d.params[p].name);
    for (uint32_t o : objectsOf_.of(sibling))
      if (d.objects[o].kind == elab::ObjKind::Real || d.objects[o].kind == elab::ObjKind::Var)
        candidate(d.objects[o].name);
  }
  const std::span<const uint32_t> args = ast.list(NodeId(node));
  for (uint32_t a : args) collect(a, scope);
  const auto [first, last] = extents_.expression(node);
  // (inst == "I" && what == "W" ? I.W : ... (fallback))
  replace(first, last,
          [this, candidates, args, at = first, anyInstance = inst.empty(), anyItem = what.empty()](size_t) {
            auto argument = [&](uint32_t arg) {
              const auto [a, b] = extents_.expression(arg);
              push(TK::LParen, at);
              emitRange(a, b);
              push(TK::RParen, at);
            };
            auto equals = [&](uint32_t arg, const std::string& text) {
              argument(arg);
              push(TK::EqEq, at);
              stringLit(text, at);
            };
            push(TK::LParen, at);
            for (const Candidate& k : candidates) {
              push(TK::LParen, at);
              if (anyInstance) equals(args[0], k.instance);
              if (anyInstance && anyItem) push(TK::AndAnd, at);
              if (anyItem) equals(args[1], k.item);
              push(TK::RParen, at);
              push(TK::Question, at);
              name(k.flat, at);
              push(TK::Colon, at);
            }
            argument(args[2]);
            push(TK::RParen, at);
          });
}

}  // namespace vams::hier
