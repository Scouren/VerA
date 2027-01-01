// Parameters and what overrides them (IEEE 1364-2005 4.10, 12.2, 12.8): the values of an instance's `#(...)`,
// defparams in the order of the source text, those that are reached after their targets, and the system parameters of
// an instance (Verilog-AMS 6.3.6).
#include <algorithm>
#include <unordered_set>

#include "vams/elab/elaborator.h"
#include "vams/elab/eval.h"
#include "vams/lex/lexer.h"
#include "vams/sema/sema.h"

namespace vams::elab {

using TK = TokenKind;

// Whether a defparam of the design may name what is elaborated before the hierarchy reaches it: its
// path starts neither at an instance nor at a block of the module it is in (12.8.1).
bool Elaborator::defparamsReachBack() const {
  if (!ast.mayHave(NodeKind::Defparam)) return false;
  std::vector<uint32_t> ends;  // the last token of every module, in source order
  for (uint32_t child : ast.list(NodeId(0)))
    if (const uint32_t m = unwrap(child); kind(m) == NodeKind::Module) ends.push_back(ast.lastToken(NodeId(m)));
  auto key = [&](uint32_t tok) {
    const auto module = std::ranges::lower_bound(ends, tok) - ends.begin();
    return uint64_t(module) << 32 | tokSym(tok).v;
  };
  std::unordered_set<uint64_t> own;  // (module, name of an instance or a block)
  for (uint32_t i = 1; i < ast.size(); ++i)
    if (kind(i) == NodeKind::InstanceBody || kind(i) == NodeKind::Label) own.insert(key(ast.mainToken(NodeId(i))));
  for (uint32_t i = 1; i < ast.size(); ++i) {
    if (kind(i) != NodeKind::Defparam) continue;
    for (uint32_t assign : ast.list(NodeId(i)))
      if (!own.contains(key(ast.firstToken(NodeId(assign))))) return true;
  }
  return false;
}

bool Elaborator::lateAsPreset() const {
  return std::ranges::all_of(lateDefparams, [&](const auto& late) {
    const auto at = presetDefparams.find(late.first);
    return at != presetDefparams.end() && at->second.assign == late.second.assign &&
           at->second.value == late.second.value;
  });
}

// The values of the defparams that are reached after their targets (12.8.1 b). The hierarchy is
// elaborated on the side with those known so far, until neither one nor a value is new.
std::unordered_map<std::string, Elaborator::PresetDefparam> Elaborator::settledDefparams() const {
  constexpr int kRounds = 16;  // a chain of them settles in a few
  std::unordered_map<std::string, PresetDefparam> known;
  for (int round = 0; round < kRounds; ++round) {
    DiagSink unread;
    Elaborator side(ast, ts, sm, strings, values, elabOptions, unread);
    side.presetDefparams = known;
    side.collectLateDefparams = true;
    side.elaborate();
    const bool settled = side.lateAsPreset();
    known = std::move(side.lateDefparams);
    if (settled) break;
  }
  return known;
}

namespace {
constexpr std::string_view kSysNames[] = {"$mfactor", "$xposition", "$yposition", "$angle", "$hflip", "$vflip"};
}

int Elaborator::systemParamIndex(std::string_view name) {
  const auto at = std::ranges::find(kSysNames, name);
  return at == std::end(kSysNames) ? -1 : static_cast<int>(at - kSysNames);
}

void Elaborator::systemAssigns(uint32_t scope, std::span<const uint32_t> items,
                               const std::vector<std::pair<Symbol, uint32_t>>& named, uint32_t valueScope,
                               const std::string& path, bool defparams, std::vector<uint8_t>* used) {
  // The aliases of system parameters the target declares: alias -> which.
  std::vector<std::pair<Symbol, int>> aliases;
  if (!ast.mayHave(NodeKind::AliasParam)) items = {};
  for (uint32_t child : items) {
    uint32_t u = unwrap(child);
    if (kind(u) != NodeKind::AliasParam) continue;
    NodeId t(ast.lhs(NodeId(u)));
    if (kind(t.v) != NodeKind::Call || tokKind(ast.mainToken(t)) != TK::SystemIdentifier || !ast.list(t).empty())
      continue;
    if (int w = systemParamIndex(tokText(ast.mainToken(t))); w >= 0)
      aliases.emplace_back(tokSym(ast.mainToken(NodeId(u))), w);
  }
  auto aliasOf = [&](Symbol s) {
    for (const auto& [a, w] : aliases)
      if (a == s) return w;
    return -1;
  };
  std::string names[6];
  std::vector<SysAssign> out;
  for (size_t i = 0; i < named.size(); ++i) {
    uint32_t node = named[i].second;
    uint32_t tok = ast.mainToken(NodeId(node));
    bool direct = tokKind(tok) == TK::SystemIdentifier;
    int w = direct ? systemParamIndex(tokText(tok)) : aliasOf(tokSym(tok));
    if (w < 0) {
      if (direct) {
        if (used) (*used)[i] = 1;
        err(DiagId::DigParamRule, node)
            .arg(tokText(tok))
            .arg("`" + std::string(tokText(tok)) +
                 "` is not a system parameter of an instance (Verilog-AMS 6.3.6, Table 9-29)");
      }
      continue;
    }
    if (used) (*used)[i] = 1;
    if (!names[w].empty() && names[w] != tokText(tok))
      err(DiagId::DigParamRule, node)
          .arg(tokText(tok))
          .arg("system parameter `" + std::string(kSysNames[w]) +
               "` is overridden both directly and through its alias (Verilog-AMS 3.4.7)");
    names[w] = std::string(tokText(tok));
    if (ast.lhs(NodeId(node)) == 0) continue;  // `.$angle()`: the inherited value
    std::erase_if(out, [&](const SysAssign& a) { return a.which == w; });
    out.push_back(SysAssign{static_cast<uint8_t>(w), ast.lhs(NodeId(node)), valueScope});
  }
  if (defparams && !paramOverrides.empty())
    for (int w = 0; w < 6; ++w) {
      // The defparams of this instance's system parameter, by its name or an alias (3.4.7:
      // one spelling across the mechanisms; a defparam takes precedence over the instance, 6.3).
      std::vector<std::string> spellings{std::string(kSysNames[w])};
      for (const auto& [a, aw] : aliases)
        if (aw == w) spellings.emplace_back(symText(a));
      const DefparamValue* found = nullptr;
      for (const std::string& sp : spellings) {
        auto d = paramOverrides.find(path + "." + sp);
        if (d == paramOverrides.end() || !d->second.pending()) continue;
        if (found)
          err(DiagId::DigParamRule, d->second.assign)
              .arg(sp)
              .arg("system parameter `" + std::string(kSysNames[w]) +
                   "` is set by defparam both directly and through its alias (Verilog-AMS 3.4.7)");
        else if (!names[w].empty() && names[w] != sp)
          err(DiagId::DigParamRule, d->second.assign)
              .arg(sp)
              .arg("system parameter `" + std::string(kSysNames[w]) + "` is overridden both by the instance (as `" +
                   names[w] + "`) and by a defparam (as `" + sp + "`) (Verilog-AMS 3.4.7)");
        else
          found = &d->second;
      }
      for (const std::string& sp : spellings)
        if (auto d = paramOverrides.find(path + "." + sp); d != paramOverrides.end() && d->second.pending()) {
          if (found && &d->second == found) {
            std::erase_if(out, [&](const SysAssign& a) { return a.which == w; });
            out.push_back(SysAssign{static_cast<uint8_t>(w), ast.rhs(NodeId(d->second.assign)), d->second.scope});
          }
          d->second.used = true;
        }
    }
  if (!out.empty()) sysAssigns[scope] = std::move(out);
}

std::string Elaborator::defparamPath(uint32_t scope, uint32_t target) {
  std::vector<PathComp> comps;
  flattenPath(target, comps);
  if (comps.empty()) return {};
  std::string path = pathText(scope, target);
  if (tokKind(comps[0].tok) == TokenKind::SystemIdentifier)  // `$root.top....` (A.9.3): from the root
    return comps.size() < 3 || path.find('.') == std::string::npos ? std::string() : path.substr(path.find('.') + 1);
  // 12.5: the first component is looked up from this scope upward: a name declared in a
  // scope (a generate block, an instance) or the name of a scope on the way up; failing
  // that, a top-level module. Otherwise the path leads down from this scope.
  Symbol first = tokSym(comps[0].tok);
  Symbol firstIndexed = strings.intern(path.substr(0, path.find('.')));
  std::string base = scopes[scope].path;
  bool found = false;
  for (uint32_t s = scope; s != kNone32 && s != 0 && !found; s = scopes[s].parent) {
    if (itemInstances.count((uint64_t(s) << 32) | first.v) ||
        (s != scope && (scopes[s].names.count(first.v) || scopes[s].names.count(firstIndexed.v)))) {
      base = scopes[s].path;
      found = true;
    } else if (s == scope && scopes[s].names.count(first.v) && scopes[s].names.at(first.v).kind == Entity::Scope) {
      found = true;  // a scope declared here (an instance, a generate block): the path leads down
    } else if (scopes[s].name == first || scopes[s].name == firstIndexed) {
      base = scopes[s].parent == 0 || scopes[s].parent == kNone32 ? std::string() : scopes[scopes[s].parent].path;
      found = true;
    } else if (scopes[s].kind == ScopeKind::Module && scopes[s].moduleName == first && comps.size() > 1) {
      // 12.5: an enclosing instance named by its module's name (`defparam dpc_mid.k = 3`)
      base = scopes[s].path;
      path = path.substr(path.find('.') + 1);
      found = true;
    }
  }
  if (!found && pendingTops.count(first.v)) base.clear();
  return base.empty() ? path : base + "." + path;
}

void Elaborator::registerDefparams(uint32_t scope, std::span<const uint32_t> items) {
  if (!ast.mayHave(NodeKind::Defparam)) return;
  // The instances of the scope are names of it before they are elaborated: a defparam finds them
  // first, not what the scopes around it call the same (12.5, 12.7).
  auto instances = [&](auto&& self, std::span<const uint32_t> list) -> void {
    for (uint32_t child : list) {
      uint32_t n = unwrap(child);
      if (kind(n) == NodeKind::GenerateRegion) self(self, ast.list(NodeId(n)));
      if (kind(n) != NodeKind::Instance) continue;
      uint32_t body = ast.rhs(NodeId(n));
      auto name = [&](uint32_t b) {
        if (kind(b) == NodeKind::InstanceBody && tokKind(ast.mainToken(NodeId(b))) == TokenKind::Identifier)
          itemInstances[(uint64_t(scope) << 32) | tokSym(ast.mainToken(NodeId(b))).v] = 1;
      };
      if (kind(body) == NodeKind::InstanceBodies)
        for (uint32_t b : ast.list(NodeId(body))) name(b);
      else
        name(body);
    }
  };
  instances(instances, items);
  for (uint32_t child : items) {
    uint32_t n = unwrap(child);
    if (kind(n) != NodeKind::Defparam) continue;
    for (uint32_t a : ast.list(NodeId(n))) {
      uint32_t target = ast.lhs(NodeId(a));
      std::string full = defparamPath(scope, target);
      if (full.empty()) continue;
      std::string path = pathText(scope, target);
      // 12.2.1: a defparam in or under a generate block or an element of an array of
      // instances changes parameters inside that hierarchy only.
      bool outside = false;
      for (uint32_t s = scope; s != kNone32 && s != 0; s = scopes[s].parent)
        if (scopes[s].kind == ScopeKind::GenBlock || (scopes[s].kind == ScopeKind::Module && scopes[s].arrayCount)) {
          outside = full.compare(0, scopes[s].path.size() + 1, scopes[s].path + ".") != 0;
          break;
        }
      if (outside) {
        err(DiagId::DigParamRule, target)
            .arg(path)
            .arg(
                "a defparam in a generate block or an array of instances cannot change a parameter outside that "
                "generate block instance or array element (IEEE 1364-2005 12.2.1)");
        continue;
      }
      // Of several defparams of one parameter the last in the source text counts, whatever the order in
      // which the hierarchy reaches them (12.2.1).
      auto [at, first] = paramOverrides.try_emplace(full, DefparamValue{scope, a});
      if (!first && !laterInText(at->second.assign, a)) at->second = DefparamValue{scope, a};
      defparamsSeen.push_back(DefparamSeen{scope, a, full});
    }
  }
}

// The value of a parameter that a declaration, an instance or a defparam gives, evaluated as the declaration's type
// asks: with a range or an integer type like an assignment to it (4.10.1, 5.4.1), else in the size of the value.
bool Elaborator::evalParam(const ParamType& type, bool specparam, const ParamSource& from, Param& p, ParamValue& out) {
  const NodeKind form = kind(unwrap(from.node));
  if (from.preset) {
    out.value = from.preset->value;
    out.isSigned = from.preset->isSigned;
    out.isString = from.preset->isString;
    p.fromSimulator = from.preset->fromSimulator;
  } else if (form == NodeKind::Delay) {  // PATHPULSE$ = (reject, error): not a value
    out.value.v = LogicVec(32, 0);
  } else if (form == NodeKind::AssignPattern || form == NodeKind::PatternRepeat) {
    // An array parameter of an analog module (LRM 3.4.4): its elements are the analog front end's (the flattener copies
    // the pattern); here it has no single value.
    out.value.isReal = type.isReal();
    out.value.v = LogicVec(32, 0);
  } else if (asksSimulator(from.scope, from.node)) {
    p.fromSimulator = true;
    out.isString = type.type == TK::KwString;
    out.value.isReal = !out.isString;
    out.value.v = LogicVec(32, 0);
  } else {
    const bool saved = paramContext;
    paramContext = !specparam;  // a parameter's value cannot use a specparam (4.10.3)
    const bool ok = constValue(from.scope, from.node, out.value, false, &out.isSigned, &out.isString, type.width());
    paramContext = saved;
    return ok;
  }
  return true;
}

// Gives the parameter its value, converted to the declared type; without type and range it takes those of the value
// (4.10.1).
void Elaborator::storeParam(const ParamType& type, const ParamValue& from, Param& p) {
  const Value& v = from.value;
  p.typed = type.isReal() || type.width() != 0;
  if (type.isReal() || (!p.typed && v.isReal)) {
    p.isReal = true;
    p.real = v.isReal ? v.r : lv::toReal(v.v, from.isSigned);
  } else if (p.typed) {
    const uint32_t width = type.width();
    p.hasRange = true;
    p.range = type.isWord() ? Dim{static_cast<int64_t>(width) - 1, 0} : type.range;
    p.isSigned =
        type.isWord() ? type.type == TK::KwInteger : type.isSigned;  // a range: unsigned unless `signed` is written
    p.value = v.isReal ? lv::fromReal(v.r, width) : lv::resize(v.v, width, from.isSigned);
  } else {
    p.value = v.v;
    p.isSigned = type.isSigned || from.isSigned;  // `signed` alone keeps the range of the value
    p.isString = from.isString;
    p.stringType = type.type == TK::KwString;
    p.range = Dim{static_cast<int64_t>(v.v.width()) - 1, 0};
  }
}

// Where the value of parameter `p` comes from (12.2): its declaration, the instance's `#(...)`, or a defparam, which
// goes before both. Marks what it takes as used.
Elaborator::ParamSource Elaborator::paramSource(Param& p, bool overridable) {
  ParamSource from{ast.lhs(NodeId(p.node)), p.scope, nullptr};
  if (auto it = overrideSets.find(p.scope); it != overrideSets.end() && (overridable || p.isLocal)) {
    OverrideSet& os = it->second;
    if (overridable) {
      if (os.nextOrdered < os.ordered.size())
        from.node = os.ordered[os.nextOrdered], from.scope = os.scope, p.source = Param::Ordered;
      ++os.nextOrdered;
    }
    for (uint32_t i : os.of(p.name)) {
      os.namedUsed[i] = 1;
      if (!overridable)
        err(DiagId::DigParamRule, os.named[i].second)
            .arg(symText(p.name))
            .arg("a localparam cannot be overridden (IEEE 1364-2005 4.10.2)");
      else if (const uint32_t v = ast.lhs(NodeId(os.named[i].second)); v != 0)  // `.P()` keeps the default
        from.node = v, from.scope = os.scope, p.source = Param::Named;
    }
  }
  if (presetDefparams.empty() && paramOverrides.empty()) return from;
  const std::string full = scopes[p.scope].path + "." + std::string(symText(p.name));
  auto known = paramOverrides.find(full);
  if (known != paramOverrides.end() && !known->second.pending()) known = paramOverrides.end();
  const auto preset = presetDefparams.find(full);
  if (overridable && preset != presetDefparams.end() &&
      (known == paramOverrides.end() || laterInText(preset->second.assign, known->second.assign))) {
    from = {ast.rhs(NodeId(preset->second.assign)), kNone32, &preset->second};  // (its scope: presetScopes)
    p.source = Param::Defparam;
    p.presetDefparam = true;
    presetScopes.push_back({static_cast<uint32_t>(params.size()), preset->second.scopePath});
  } else if (known != paramOverrides.end() && (p.isLocal || p.specparam)) {
    err(DiagId::DigParamRule, known->second.assign)
        .arg(symText(p.name))
        .arg(std::string("a ") + (p.isLocal ? "localparam" : "specparam") +
             " cannot be overridden (IEEE 1364-2005 4.10.2)");
  } else if (known != paramOverrides.end()) {
    from = {ast.rhs(NodeId(known->second.assign)), known->second.scope, nullptr};
    p.source = Param::Defparam;
  }
  if (known != paramOverrides.end()) known->second.used = true;
  return from;
}

void Elaborator::declareParams(uint32_t scope, uint32_t group, bool inPortList) {
  TK kw = tokKind(ast.mainToken(NodeId(group)));
  bool isLocal = kw == TK::KwLocalparam, spec = kw == TK::KwSpecparam;
  if (spec && scopes[scope].kind == ScopeKind::GenBlock)
    err(DiagId::DigNotAllowed, group).arg("a specparam").arg("in a generate block (IEEE 1364-2005 12.4)");
  // With a module_parameter_port_list, a `parameter` of the body is a local parameter
  // (4.10.1).
  if (!inPortList && !isLocal && !spec && scopes[scope].kind == ScopeKind::Module) {
    const std::span<const uint32_t> items = ast.list(NodeId(scopes[scope].defNode));  // (the list is the first of them)
    isLocal = !items.empty() && kind(items[0]) == NodeKind::ParamPortList && !ast.list(NodeId(items[0])).empty();
  }
  ParamType type;
  for (uint32_t c : ast.list(NodeId(group))) {
    if (kind(c) == NodeKind::Range) type.hasRange = evalDeclRange(scope, c, type.range);
    if (kind(c) != NodeKind::Modifier) continue;
    const TK m = tokKind(ast.mainToken(NodeId(c)));
    if (m == TK::KwSigned)
      type.isSigned = true;
    else if (m != TK::KwUnsigned)
      type.type = m;
  }
  // Only the parameters of a module itself can be overridden by its instance; those of a
  // generate block, a task, a function or a named block are local in effect (12.4, 4.10.1).
  bool overridable = !isLocal && !spec && scopes[scope].kind == ScopeKind::Module;
  for (uint32_t c : ast.list(NodeId(group))) {
    if (kind(c) != NodeKind::ParamDecl) continue;
    uint32_t nameTok = ast.mainToken(NodeId(c));
    Param p;
    p.name = tokSym(nameTok);
    p.scope = scope;
    p.isLocal = isLocal;
    p.specparam = spec;
    p.node = c;
    p.group = group;
    const ParamSource from = paramSource(p, overridable);
    ParamValue value;
    if (!evalParam(type, spec, from, p, value)) value = ParamValue{Value{LogicVec::filled(32, Bit::X), 0.0, false}};
    storeParam(type, value, p);
    p.resolved = true;
    anyFromSimulator |= p.fromSimulator;
    p.valueNode = from.node;
    p.valueScope = from.scope;
    uint32_t id = static_cast<uint32_t>(params.size());
    params.push_back(std::move(p));
    declare(scope, params[id].name, Entity{Entity::Param, id}, nameTok, "parameter");
  }
}

// Those of a specify block: one may use another that stands further down (4.10.3 asks only those outside of one to be declared before
// they are referenced). So each group waits for the groups whose names it has.
void Elaborator::declareSpecparams(uint32_t scope, uint32_t block) {
  std::vector<uint32_t> groups;
  std::unordered_map<uint32_t, uint32_t> groupOf;  // by the name of a parameter
  for (uint32_t s : ast.list(NodeId(block))) {
    if (kind(unwrap(s)) != NodeKind::ParamGroup) continue;
    for (uint32_t c : ast.list(NodeId(unwrap(s))))
      if (kind(c) == NodeKind::ParamDecl)
        groupOf.emplace(tokSym(ast.mainToken(NodeId(c))).v, static_cast<uint32_t>(groups.size()));
    groups.push_back(unwrap(s));
  }
  std::vector<uint8_t> begun(groups.size(), 0);
  auto declareOne = [&](uint32_t g, auto&& self) -> void {
    if (std::exchange(begun[g], 1)) return;
    for (uint32_t t = ast.firstToken(NodeId(groups[g])); t <= ast.lastToken(NodeId(groups[g])); ++t)
      if (tokKind(t) == TK::Identifier)
        if (const auto at = groupOf.find(tokSym(t).v); at != groupOf.end()) self(at->second, self);
    const size_t before = params.size();
    declareParams(scope, groups[g], false);
    for (size_t p = before; p < params.size(); ++p) params[p].inSpecify = true;
  };
  for (uint32_t g = 0; g < groups.size(); ++g) declareOne(g, declareOne);
}

}  // namespace vams::elab
