// Module instances (IEEE 1364-2005 12.1) and arrays of them (7.1.5): what an instance is bound to, its parameters and
// ports, then the items of its module.
#include <algorithm>
#include <bit>

#include "vams/elab/elaborator.h"
#include "vams/lex/lexer.h"
#include "vams/sema/sema.h"

namespace vams::elab {

using TK = TokenKind;

// The directives in force where the module is declared: `timescale (19.8; 1 s / 1 s without one), `unconnected_drive
// (19.9), those of Annex D.
void Elaborator::applyTimescale(uint32_t scope, uint32_t moduleNode) {
  Scope& s = scopes[scope];
  if (const auto [first, fresh] = directivesOf.try_emplace(moduleNode, scope); !fresh) {
    const Scope& known = scopes[first->second];
    s.timeUnit = known.timeUnit, s.timePrec = known.timePrec, s.hasTimescale = known.hasTimescale;
    s.unconnectedDrive = known.unconnectedDrive;
    s.delayMode = known.delayMode, s.triregStrength = known.triregStrength, s.decayTime = known.decayTime;
    return;
  }
  s.timeUnit = 0;
  s.timePrec = 0;
  s.hasTimescale = false;
  s.unconnectedDrive = 0;
  auto annexD = [&] {
    s.delayMode = 0, s.triregStrength = -1, s.decayTime = -1.0;
  };
  annexD();
  uint32_t tok = ast.mainToken(NodeId(moduleNode));
  for (const TokenStream::Mark& m : ts.marks) {
    if (m.token > tok) break;
    if (m.kind == TokenStream::Mark::Timescale) {
      s.timeUnit = static_cast<int8_t>(m.a);
      s.timePrec = static_cast<int8_t>(m.b);
      s.hasTimescale = true;
    } else if (m.kind == TokenStream::Mark::Resetall) {
      s.timeUnit = s.timePrec = 0;
      s.hasTimescale = false;
      s.unconnectedDrive = 0;
      annexD();
    } else if (m.kind == TokenStream::Mark::DelayMode) {
      s.delayMode = static_cast<uint8_t>(m.a);
    } else if (m.kind == TokenStream::Mark::TriregStrength) {
      s.triregStrength = static_cast<int16_t>(m.a);
    } else if (m.kind == TokenStream::Mark::DecayTime) {
      s.decayTime = std::bit_cast<double>((uint64_t(static_cast<uint32_t>(m.b)) << 32) | static_cast<uint32_t>(m.a));
    } else if (m.kind == TokenStream::Mark::UnconnectedDrive) {
      s.unconnectedDrive = static_cast<TK>(m.a) == TK::KwPull0 ? 1 : 2;
    } else if (m.kind == TokenStream::Mark::NoUnconnectedDrive) {
      s.unconnectedDrive = 0;
    }
  }
  if (elabOptions.delayMode != 0) s.delayMode = elabOptions.delayMode;
  if (s.hasTimescale) {
    if (!design.anyTimescale || s.timePrec < design.precision) design.precision = s.timePrec;
    design.anyTimescale = true;
  }
}

// Whether instantiating `module` in `parent` does not end: it is inside an instance of itself and no
// generate construct in between could have left the instance out; or the instances are nested deeper than
// any design is. A recursive module that a generate condition ends is legal (12.4).
bool Elaborator::endlessInstances(uint32_t module, uint32_t parent) const {
  constexpr size_t kMaxDepth = 4000;
  if (instanceStack.size() >= kMaxDepth) return true;
  if (scopes[parent].kind == ScopeKind::GenBlock || !configs.empty())
    return false;  // (a configuration may bind another cell further down)
  for (size_t i = instanceStack.size(); i-- > 0;) {
    if (instanceStack[i].module == module) return true;
    if (instanceStack[i].generated) return false;
  }
  return false;
}

void Elaborator::OverrideSet::sortNames() {
  byName.resize(named.size());
  for (uint32_t i = 0; i < byName.size(); ++i) byName[i] = i;
  std::ranges::sort(byName, {}, [&](uint32_t i) { return std::pair(named[i].first.v, i); });
}

std::span<const uint32_t> Elaborator::OverrideSet::of(Symbol name) const {
  return std::ranges::equal_range(byName, name.v, {}, [&](uint32_t i) { return named[i].first.v; });
}

// The parameter value assignment of an instance (12.2.2), checked: for module scope `scope`.
void Elaborator::takeOverrides(uint32_t scope, Symbol instName, uint32_t overrides, uint32_t overrideScope) {
  OverrideSet os;
  os.scope = overrideScope;
  os.node = overrides;
  for (uint32_t o : ast.list(NodeId(overrides))) {
    if (kind(o) == NodeKind::ParamAssign)
      os.named.emplace_back(tokSym(ast.mainToken(NodeId(o))), o);
    else if (kind(o) != NodeKind::Strength)
      os.ordered.push_back(o);
  }
  os.namedUsed.assign(os.named.size(), 0);
  os.sortNames();
  const auto nameOf = [&](uint32_t i) {
    return os.named[i].first.v;
  };
  const bool twice = std::ranges::adjacent_find(os.byName, {}, nameOf) != os.byName.end();
  for (uint32_t i = 0; twice && i < os.named.size(); ++i)
    for (uint32_t earlier : os.of(os.named[i].first)) {
      if (earlier >= i) break;
      if (ast.lhs(NodeId(os.named[earlier].second)) == 0 || ast.lhs(NodeId(os.named[i].second)) == 0)
        continue;  // `.P()` assigns nothing
      err(DiagId::DigParamRule, os.named[i].second)
          .arg(tokText(ast.mainToken(NodeId(os.named[i].second))))
          .arg(
              "a parameter cannot be assigned twice in one instance's parameter value assignment (IEEE 1364-2005 "
              "12.2.2.2)");
    }
  {
    uint32_t t = ast.mainToken(NodeId(overrides));
    if (tokKind(t) == TK::Hash && t + 1 < ts.size() && tokKind(t + 1) != TK::LParen)
      errTok(DiagId::DigInstanceRule, t)
          .arg(symText(instName))
          .arg("a module instance has no delay: parameter values are written `#(...)` (IEEE 1364-2005 A.4.1)");
  }
  if (!os.named.empty() && !os.ordered.empty())
    err(DiagId::DigParamRule, overrides)
        .arg(symText(instName))
        .arg("ordered and named parameter overrides cannot be mixed (IEEE 1364-2005 12.2.2)");
  overrideSets[scope] = std::move(os);
}

// Parameters that are overridden through their aliases (Verilog-AMS 3.4.7), by the instance or by a defparam: the
// override becomes one of the parameter itself.
void Elaborator::resolveAliasedOverrides(uint32_t scope, std::span<const uint32_t> items) {
  if (!ast.mayHave(NodeKind::AliasParam)) return;
  // Verilog-AMS 3.4.7: an override through a parameter alias (`#(.alias(v))`) sets its target.
  std::vector<std::pair<Symbol, Symbol>> spelled;  // (parameter, the alias the instance's `#()` names it by)
  std::unordered_set<uint32_t> spelledDirectly;    // asked for only where there are defparams
  if (auto it = overrideSets.find(scope); it != overrideSets.end() && !paramOverrides.empty())
    for (const auto& named : it->second.named)
      if (ast.lhs(NodeId(named.second)) != 0) spelledDirectly.insert(named.first.v);
  if (auto it = overrideSets.find(scope); it != overrideSets.end())
    for (uint32_t child : items) {
      uint32_t u = unwrap(child);
      if (kind(u) != NodeKind::AliasParam || kind(ast.lhs(NodeId(u))) != NodeKind::Ident) continue;
      Symbol alias = tokSym(ast.mainToken(NodeId(u))), target = tokSym(ast.mainToken(NodeId(ast.lhs(NodeId(u)))));
      bool direct = false;
      for (auto& named : it->second.named) direct = direct || named.first == target;
      for (auto& named : it->second.named)
        if (named.first == alias) {
          if (direct)
            err(DiagId::DigParamRule, named.second)
                .arg(symText(alias))
                .arg("parameter `" + std::string(symText(target)) +
                     "` is overridden both directly and through its alias (Verilog-AMS 3.4.7)");
          if (ast.lhs(NodeId(named.second)) != 0) spelled.emplace_back(target, alias);
          named.first = target;
          it->second.sortNames();
        }
    }
  if (paramOverrides.empty()) return;
  // One spelling whatever the mechanisms: the instance's `#()` and a defparam (3.4.7).
  auto oneSpelling = [&](Symbol target, Symbol byDefparam, uint32_t where) {
    Symbol other;
    if (byDefparam != target && spelledDirectly.count(target.v)) other = target;
    for (const auto& [t, alias] : spelled)
      if (t == target && alias != byDefparam) other = alias;
    if (other.valid())
      err(DiagId::DigParamRule, where)
          .arg(symText(byDefparam))
          .arg("parameter `" + std::string(symText(target)) + "` is overridden both by the instance (as `" +
               std::string(symText(other)) + "`) and by a defparam (as `" + std::string(symText(byDefparam)) +
               "`) (Verilog-AMS 3.4.7)");
  };
  for (const auto& [target, alias] : spelled)
    if (auto t = paramOverrides.find(scopes[scope].path + "." + std::string(symText(target)));
        t != paramOverrides.end() && t->second.pending())
      oneSpelling(target, target, t->second.assign);
  // A defparam through a parameter alias (`defparam u.alias = v`, Verilog-AMS 3.4.7) sets its target.
  for (uint32_t child : items) {
    uint32_t u = unwrap(child);
    if (kind(u) != NodeKind::AliasParam || kind(ast.lhs(NodeId(u))) != NodeKind::Ident) continue;
    auto a = paramOverrides.find(scopes[scope].path + "." + std::string(symText(tokSym(ast.mainToken(NodeId(u))))));
    if (a == paramOverrides.end() || !a->second.pending()) continue;
    std::string target =
        scopes[scope].path + "." + std::string(symText(tokSym(ast.mainToken(NodeId(ast.lhs(NodeId(u)))))));
    oneSpelling(tokSym(ast.mainToken(NodeId(ast.lhs(NodeId(u))))), tokSym(ast.mainToken(NodeId(u))), a->second.assign);
    const DefparamValue value = a->second;
    a->second.used = true;
    if (auto t = paramOverrides.find(target); t != paramOverrides.end() && t->second.pending())
      err(DiagId::DigParamRule, value.assign)
          .arg(symText(tokSym(ast.mainToken(NodeId(u)))))
          .arg("parameter `" + target + "` is set by defparam both directly and through its alias (Verilog-AMS 3.4.7)");
    else
      paramOverrides[target] = value;
  }
}

// What can be said of a module instance once its items are elaborated: its ports have directions, and every override
// has found its parameter.
void Elaborator::checkInstance(uint32_t scope) {
  // Every port needs a direction (12.3.3).
  for (const PortInfo& p : modulePorts[scope])
    if (p.obj != kNone32 && !objects[p.obj].portDecl)
      errTok(DiagId::SemaPortMissingDirection, objects[p.obj].declTok)
          .arg(symText(objects[p.obj].name))
          .label("listed as a port here");
  for (const PortInfo& p : modulePorts[scope])  // ... and so does every name of a port expression (12.3.3)
    if (p.exprNode && p.obj == kNone32) checkPortExpr(scope, p.exprNode);
  if (auto it = overrideSets.find(scope); it != overrideSets.end()) {
    OverrideSet& os = it->second;
    for (size_t i = 0; i < os.named.size(); ++i)
      if (!os.namedUsed[i])  // a system parameter (`.$mfactor(2)`, Verilog-AMS 6.3.6) is marked by systemAssigns
        err(DiagId::ElabUnknownParam, os.named[i].second)
            .arg(symText(scopes[scope].moduleName))
            .arg(symText(os.named[i].first));
    if (os.nextOrdered < os.ordered.size())
      err(DiagId::DigWarning, os.ordered[os.nextOrdered])
          .arg("module `" + std::string(symText(scopes[scope].moduleName)) + "` has " + std::to_string(os.nextOrdered) +
               " parameter(s) to override; the extra value(s) are ignored");
  }
}

uint32_t Elaborator::instantiateModule(uint32_t moduleNode, Symbol instName, uint32_t parent, uint32_t instNode,
                                       uint32_t overrides, uint32_t overrideScope) {
  uint32_t scope = newScope(ScopeKind::Module, instName, parent, moduleNode);
  scopes[scope].moduleName = tokSym(ast.mainToken(NodeId(moduleNode)));
  scopes[scope].instNode = instNode;
  scopes[scope].library = moduleLibrary.count(moduleNode) ? moduleLibrary[moduleNode] : strings.intern("work");
  scopes[scope].config = pendingConfig;
  scopes[scope].configPath = std::move(pendingConfigPath);
  if (pendingConfig != kNone32) {
    scopeLiblist[scope] = pendingLiblist;
    scopes[scope].configName = strings.intern(std::string(symText(configs[pendingConfig].library)) + "." +
                                              std::string(symText(configs[pendingConfig].name)));
  }
  pendingConfig = kNone32;
  pendingConfigPath.clear();
  pendingLiblist = nullptr;
  scopes[scope].arrayCount = pendingArrayCount;
  pendingArrayCount = 0;
  scopes[scope].routine = kNone32;
  scopes[scope].automatic = false;
  if (parent != 0 && parent != kNone32) scopes[parent].names.emplace(instName.v, Entity{Entity::Scope, scope});
  applyTimescale(scope, moduleNode);
  if (endlessInstances(moduleNode, parent)) {
    err(DiagId::ElabRecursiveInstance, instNode ? instNode : moduleNode).arg(symText(scopes[scope].moduleName));
    recursionReported = true;
    return scope;
  }
  instanceStack.push_back({moduleNode, scopes[parent].kind == ScopeKind::GenBlock});

  if (overrides != 0) takeOverrides(scope, instName, overrides, overrideScope);
  std::span<const uint32_t> items = ast.list(NodeId(moduleNode));
  resolveAliasedOverrides(scope, items);
  // The system parameters (Verilog-AMS 6.3.6) of an instance of a module: its `#(...)` or
  // the statements of the paramset that selected it, and its defparams.
  if (auto it = overrideSets.find(scope); it != overrideSets.end())
    systemAssigns(scope, items, it->second.named, it->second.scope, scopes[scope].path, true, &it->second.namedUsed);
  else if (instNode)
    systemAssigns(scope, items, {}, scope, scopes[scope].path, true, nullptr);
  registerDefparams(scope, items);
  // The module_parameter_port_list comes first: a port's range may use its parameters (12.1).
  if (!items.empty() && kind(items[0]) == NodeKind::ParamPortList)
    for (uint32_t g : ast.list(NodeId(items[0])))
      if (kind(g) == NodeKind::ParamGroup) declareParams(scope, g, true);
  declarePorts(scope, moduleNode);
  elabModuleItems(scope, items, false);

  checkInstance(scope);
  instanceStack.pop_back();
  return scope;
}

void Elaborator::elabInstance(uint32_t scope, uint32_t node) {
  if (recursionReported) return;  // each instance of an endless hierarchy would end in the same error
  uint32_t modTok = ast.mainToken(NodeId(node));
  Symbol modName = tokSym(modTok);
  uint32_t overrides = ast.lhs(NodeId(node));
  if (overrides != 0 && kind(overrides) == NodeKind::Delay && moduleDefs.count(tokSym(modTok).v)) {
    err(DiagId::DigInstanceRule, overrides)
        .arg(symText(tokSym(modTok)))
        .arg("a module instance takes parameter values, not a delay (IEEE 1364-2005 12.1.2)");
    return;
  }
  const uint32_t body = ast.rhs(NodeId(node));
  const std::span bodies = kind(body) == NodeKind::InstanceBodies ? ast.list(NodeId(body)) : std::span(&body, 1);
  const bool configured = scopes[scope].config != kNone32;
  if (!configured && !moduleDefs.count(modName.v)) {
    if (auto ud = udpDefs.find(modName.v); ud != udpDefs.end()) {
      for (uint32_t b : bodies) declarePrimitive(scope, b);
      addItem(Item::UdpInstance, scope, node, ud->second);  // bound like a gate
      return;
    }
    if (externalInstance(scope, node))
      return;  // a client's own kind of definition (a Verilog-AMS paramset, a SPICE model)
    errTok(DiagId::ElabUnknownModule, modTok).arg(symText(modName)).label("no module or primitive with this name");
    return;
  }
  // What body `b`, named `name`, is bound to (clause 13); false: nothing, after an error.
  auto bind = [&](Symbol name, uint32_t b, Cell& cell) {
    bool reported = false;
    cell = bindCell(scope, modName, name, b, reported);
    if (!cell && !reported)
      errTok(DiagId::ElabUnknownModule, modTok).arg(symText(modName)).label("no module or primitive with this name");
    if (cell.module && configured && overrides != 0 && kind(overrides) == NodeKind::Delay) {
      err(DiagId::DigInstanceRule, overrides)
          .arg(symText(modName))
          .arg("a module instance takes parameter values, not a delay (IEEE 1364-2005 12.1.2)");
      return false;
    }
    return bool(cell);
  };
  for (uint32_t b : bodies) {
    if (kind(b) != NodeKind::InstanceBody) continue;
    uint32_t nameTok = ast.mainToken(NodeId(b));
    const bool named = tokKind(nameTok) == TK::Identifier;
    Symbol instName = named ? tokSym(nameTok) : Symbol(0);
    std::span<const uint32_t> conns = ast.list(NodeId(b));
    const bool array = !conns.empty() && kind(conns[0]) == NodeKind::Range;
    Cell cell;
    if (configured) {  // a configuration may bind it to a primitive (an array: as a whole)
      if (!bind(instName, b, cell)) return;
      if (cell.udp != kNone32) {
        declarePrimitive(scope, b);
        addItem(Item::UdpInstance, scope, node, cell.udp, b);
        continue;
      }
    }
    if (!named) {
      err(DiagId::DigInstanceRule, b)
          .arg(symText(modName))
          .arg("an instance of a module needs a name (IEEE 1364-2005 12.1.2)");
      continue;
    }
    if (array) {
      // An array of instances (7.1.5): name[i] for every index of the range.
      Dim range;
      if (!evalRange(scope, conns[0], range)) continue;
      // The array's name is taken in the scope: by one range only.
      if (scopes[scope].names.count(instName.v) ||
          !instanceArrays.insert((uint64_t(scope) << 32) | instName.v).second) {
        errTok(DiagId::SemaRedefinition, nameTok)
            .arg("instance")
            .arg(symText(instName))
            .label("already declared in this scope (IEEE 1364-2005 7.1.5, 12.7)");
        continue;
      }
      uint32_t n = range.size();
      for (uint32_t k = 0; k < n; ++k) {
        int64_t index = range.left >= range.right ? int64_t(range.left) - k : int64_t(range.left) + k;
        Symbol elemName = strings.intern(std::string(symText(instName)) + "[" + std::to_string(index) + "]");
        if (scopes[scope].names.count(elemName.v)) {
          errTok(DiagId::SemaRedefinition, nameTok)
              .arg("instance")
              .arg(symText(elemName))
              .label("already declared in this scope");
          continue;
        }
        if (!bind(elemName, b, cell)) return;
        pendingArrayCount = n;
        uint32_t child = instantiateModule(cell.module, elemName, scope, b, overrides, scope);
        scopes[child].instanceOf = node;
        scopes[child].arrayIndex = index;
        scopes[child].arrayCount = n;
        scopes[child].arrayPos = k;
        addItem(Item::ModuleInstance, scope, b, child);
      }
      continue;
    }
    if (scopes[scope].names.count(instName.v)) {
      errTok(DiagId::SemaRedefinition, nameTok)
          .arg("instance")
          .arg(symText(instName))
          .label("already declared in this scope");
      continue;
    }
    if (!configured && !bind(instName, b, cell)) return;
    uint32_t child = instantiateModule(cell.module, instName, scope, b, overrides, scope);
    scopes[child].instanceOf = node;
    addItem(Item::ModuleInstance, scope, b, child);
  }
}

}  // namespace vams::elab
