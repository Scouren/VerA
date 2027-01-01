// Elaboration from the top (IEEE 1364-2005 clause 12; elab/elaborator.h): the definitions of the source, the top-level
// modules, the walk of the hierarchy, and what can be checked only once it is complete. Start at Elaborator::elaborate.
//
// The hierarchy is walked from the top modules: a scope per instance, generate block, task, function and named block;
// every declaration and every parameter in source order. Then every instance's ports are matched with its connections,
// and the names a net may be implied by (4.5) are declared. Behaviour is not bound here: a client binds the Items
// (Design::items) once every declaration of the design exists, which is what lets a hierarchical name reach any object
// wherever it is declared.
//
//   names.cpp scopes and names, declarations.cpp, parameters.cpp, instances.cpp, generate.cpp: what an item can be
//   ports.cpp port bindings, implicit nets; config.cpp clause 13; udp.cpp clause 8; bind.cpp, eval.cpp expressions
#include <algorithm>
#include <tuple>
#include <unordered_set>

#include "vams/elab/elaborator.h"
#include "vams/elab/eval.h"
#include "vams/lex/lexer.h"
#include "vams/sema/sema.h"
#include "vams/source/file_table.h"

namespace vams::elab {

using TK = TokenKind;

// ---- top level -------------------------------------------------------------------------------------
void Elaborator::collectDefinitions() {
  auto key = [](Symbol lib, Symbol name) {
    return (uint64_t(lib.v) << 32) | name.v;
  };
  std::unordered_set<uint64_t> fromLibrary;  // cells of -y and -v files
  for (uint32_t child : ast.list(NodeId(0))) {
    uint32_t n = unwrap(child);
    if (kind(n) != NodeKind::Module && kind(n) != NodeKind::Primitive) continue;
    Symbol name = tokSym(ast.mainToken(NodeId(n)));
    Symbol lib = libraryOf(n);
    const uint64_t k = key(lib, name);
    const bool known = libCells.count(k) || libUdps.count(k);
    if (!elabOptions.libraryFiles.empty() && elabOptions.libraryFiles.count(fileOf(n))) {
      if (known) continue;  // the sources, or a library named earlier, define it
      fromLibrary.insert(k);
    } else if (known && !fromLibrary.erase(k)) {
      definedTwice(n, kind(n) == NodeKind::Module ? "module" : "primitive", name);
    }
    if (kind(n) == NodeKind::Module) {
      moduleDefs[name.v] = n;  // the last definition of a name is the one used
      moduleLibrary[n] = lib;
      libCells[k] = n;  // in its library, too (13.2.3)
      libUdps.erase(k);
      udpDefs.erase(name.v);
    } else {
      Udp u;
      u.name = name;
      u.node = n;
      defineUdp(u);
      libUdps[k] = udpDefs[name.v] = static_cast<uint32_t>(udps.size());
      udps.push_back(std::move(u));
      libCells.erase(k);
      moduleDefs.erase(name.v);
    }
  }
  // With a library map an unconfigured instance takes the first library of the search
  // order that holds its cell (13.5.1, 13.7.1).
  if (elabOptions.libraryMap) {
    std::vector<Symbol> names, order = searchOrder();
    for (auto& [name, node] : moduleDefs) names.push_back(Symbol(name));
    for (auto& [name, udp] : udpDefs) names.push_back(Symbol(name));
    for (Symbol name : names)
      if (Cell c = findCell(order, name)) {
        moduleDefs.erase(name.v);
        udpDefs.erase(name.v);
        if (c.module)
          moduleDefs[name.v] = c.module;
        else
          udpDefs[name.v] = c.udp;
      }
  }
  for (uint32_t child : ast.list(NodeId(0)))
    if (kind(unwrap(child)) == NodeKind::Config) collectConfig(unwrap(child));
}

// ---- libraries (13.2) --------------------------------------------------------------------------------
std::string Elaborator::fileOf(uint32_t node) const {
  FileId f = sm.fileOf(SourceLoc{ts.loc(ast.mainToken(NodeId(node))).raw});
  return absolutePath(sm.path(f)).lexically_normal().string();
}

// The library whose file path specification matches the file a cell is in (13.2.3); a file
// `include brings in and no specification matches is in the library of the file it is
// included from.
Symbol Elaborator::libraryOf(uint32_t node) const {
  Symbol work = strings.intern("work");
  if (!elabOptions.libraryMap) return work;
  FileId f = sm.fileOf(SourceLoc{ts.loc(ast.mainToken(NodeId(node))).raw});
  auto [it, fresh] = fileLibraries.emplace(f.v, work);
  if (!fresh) return it->second;
  for (FileId at = f; at.valid();) {
    std::string other, lib = elabOptions.libraryOfFile(absolutePath(sm.path(at)).lexically_normal().string(), other);
    if (!lib.empty()) return it->second = strings.intern(lib);
    SourceLoc from = sm.includedFrom(at);
    at = from.raw ? sm.fileOf(from) : FileId();
  }
  return work;
}

std::vector<Symbol> Elaborator::searchOrder() const {
  std::vector<Symbol> out;
  if (!elabOptions.searchOrder.empty()) {
    for (const std::string& l : elabOptions.searchOrder) out.push_back(strings.intern(l));
    return out;
  }
  for (const std::string& l : elabOptions.libraryOrder) out.push_back(strings.intern(l));
  out.push_back(strings.intern("work"));
  return out;
}

bool Elaborator::libraryDeclared(Symbol lib) const {
  if (symText(lib) == "work") return true;
  for (const std::string& l : elabOptions.libraryOrder)
    if (l == symText(lib)) return true;
  return false;
}

Elaborator::Elaborator(const Ast& a, const TokenStream& t, const SourceManager& s, StringInterner& st,
                       const TokenValues& tv, const Options& o, DiagSink& d)
    : ast(a),
      ts(t),
      sm(s),
      strings(st),
      values(tv),
      elabOptions(o),
      diags(d),
      constEval(std::make_unique<ConstEval>(*this)) {}

Elaborator::~Elaborator() = default;

std::string_view Elaborator::tokText(uint32_t tok) const {
  return tokenText(ts, sm, tok);
}
Symbol Elaborator::tokSym(uint32_t tok) const {
  return Symbol(values.value[tok]);
}

uint32_t Elaborator::addConst(LogicVec v, bool isSigned, uint32_t node, uint8_t moreFlags) {
  Expr e;
  e.op = EOp::Const;
  e.width = v.width();
  e.flags = static_cast<uint8_t>((isSigned ? EF_Signed : 0) | moreFlags);
  e.a = static_cast<uint32_t>(consts.size());
  e.node = node;
  consts.push_back(std::move(v));
  return addExpr(e);
}

uint32_t Elaborator::addRealConst(double r, uint32_t node) {
  Expr e;
  e.op = EOp::RealConst;
  e.width = 64;
  e.flags = EF_Real | EF_Signed;
  e.a = static_cast<uint32_t>(realConsts.size());
  e.node = node;
  realConsts.push_back(r);
  return addExpr(e);
}

uint32_t Elaborator::addExtra(const std::vector<uint32_t>& list) {
  uint32_t at = static_cast<uint32_t>(extra.size());
  extra.push_back(static_cast<uint32_t>(list.size()));
  extra.append(list.begin(), list.end());
  return at;
}

uint32_t Elaborator::addItem(Item::Kind k, uint32_t scope, uint32_t node, uint32_t aux, uint32_t aux2) {
  Item it;
  it.kind = k, it.scope = scope, it.node = node, it.aux = aux, it.aux2 = aux2;
  uint32_t id = static_cast<uint32_t>(design.items.size());
  design.items.push_back(it);
  scopes[scope].items.push_back(id);
  return id;
}

// Every module is instantiated: some module instantiates itself, directly or through others.
// Reports the instance that closes the first such cycle.
bool Elaborator::reportInstanceCycle() {
  std::vector<uint32_t> modules;                                  // in source order
  std::unordered_map<uint32_t, std::vector<uint32_t>> instances;  // module name -> its instance nodes
  for (uint32_t child : ast.list(NodeId(0)))
    if (kind(unwrap(child)) == NodeKind::Module) modules.push_back(unwrap(child));
  size_t at = 0;
  std::vector<std::pair<uint32_t, uint32_t>> byToken;  // (token, instance node)
  for (uint32_t i = 1; i < ast.size(); ++i)
    if (kind(i) == NodeKind::Instance) byToken.emplace_back(ast.mainToken(NodeId(i)), i);
  std::sort(byToken.begin(), byToken.end());
  for (uint32_t m : modules)
    for (const uint32_t first = ast.firstToken(NodeId(m)), last = ast.lastToken(NodeId(m));
         at < byToken.size() && byToken[at].first <= last; ++at)
      if (byToken[at].first >= first) instances[tokSym(ast.mainToken(NodeId(m))).v].push_back(byToken[at].second);
  std::unordered_map<uint32_t, int> state;  // 1: on the path, 2: done
  auto visit = [&](auto&& self, uint32_t name) -> uint32_t {
    state[name] = 1;
    for (uint32_t inst : instances[name]) {
      uint32_t of = tokSym(ast.mainToken(NodeId(inst))).v;
      if (state[of] == 1) return inst;
      if (state[of] == 0)
        if (uint32_t found = self(self, of)) return found;
    }
    state[name] = 2;
    return 0;
  };
  for (uint32_t m : modules)
    if (uint32_t name = tokSym(ast.mainToken(NodeId(m))).v; state[name] == 0)
      if (uint32_t inst = visit(visit, name)) {
        err(DiagId::ElabRecursiveInstance, inst)
            .arg(tokText(ast.mainToken(NodeId(inst))))
            .label("and no module is a top-level module: every one is instantiated (IEEE 1364-2005 12.1.1)");
        return true;
      }
  return false;
}

// The top-level modules: those a configuration's design statement names (13.4.4), else the
// one --top names (`cell`, `library.cell`; a configuration: `cell:config`), else those no
// module instantiates (12.1.1), in source order.
bool Elaborator::selectTops(std::vector<uint32_t>& tops, uint32_t& active) {
  Symbol lib(0), cell(0);
  bool wantConfig = false;
  if (std::string t = elabOptions.top; !t.empty()) {
    if (t.ends_with(":config")) wantConfig = true, t.resize(t.size() - 7);
    if (size_t dot = t.find('.'); dot != std::string::npos && libraryDeclared(strings.intern(t.substr(0, dot))))
      lib = strings.intern(t.substr(0, dot)), t = t.substr(dot + 1);
    cell = strings.intern(t);
    if (wantConfig || !(lib.v ? findCell(std::span(&lib, 1), cell).module != 0 : moduleDefs.count(cell.v) != 0))
      active = findConfig(lib, cell);
  } else {
    // A configuration that no other one binds an instance to.
    for (uint32_t c = 0; c < configs.size() && active == kNone32; ++c) {
      if (findConfig(configs[c].library, configs[c].name) != c) continue;  // defined again later
      bool referenced = false;
      for (const ConfigDef& o : configs)
        for (const ConfigRule& r : o.rules)
          referenced = referenced ||
                       (r.use && r.useCell == configs[c].name && (r.useLib.v == 0 || r.useLib == configs[c].library) &&
                        (r.useConfig || !moduleDefs.count(r.useCell.v)));
      if (!referenced) active = c;
    }
  }
  if (active != kNone32) {
    const ConfigDef& c = configs[active];
    if (c.design.empty() && !diags.hasErrors()) {
      err(DiagId::DigInstanceRule, c.node)
          .arg(symText(c.name))
          .arg(
              "the design statement of the configuration names no cell, so the design has no top-level module (IEEE "
              "1364-2005 13.3.1.1)");
      return false;
    }
    for (size_t i = 0; i < c.design.size(); ++i) {
      if (uint32_t def = designCell(c, i)) {
        tops.push_back(def);
        continue;
      }
      std::string name(symText(c.design[i])), in(symText(c.designLibs[i]));
      if (moduleDefs.count(c.design[i].v))
        err(DiagId::DigInstanceRule, c.designNodes[i])
            .arg(name)
            .arg("library `" + in + "` holds no cell `" + name + "` (IEEE 1364-2005 13.2.3, 13.3.1.1)");
      else
        err(DiagId::ElabUnknownModule, c.designNodes[i])
            .arg(name)
            .label(findConfig(Symbol(0), c.design[i]) != kNone32
                       ? "a design statement names modules, not configurations"
                   : udpDefs.count(c.design[i].v) ? "a design statement names modules, not primitives"
                                                  : "no module with this name");
    }
    return true;
  }
  if (wantConfig) return true;  // none of this name
  if (lib.v) {
    if (uint32_t def = findCell(std::span(&lib, 1), cell).module) tops.push_back(def);
    return true;
  }
  std::unordered_map<uint32_t, bool> instantiated;
  for (uint32_t i = 1; i < ast.size(); ++i)
    if (kind(i) == NodeKind::Instance)
      instantiated[tokSym(ast.mainToken(NodeId(i))).v] = true;
    else if (kind(i) == NodeKind::Paramset)
      instantiated[tokSym(ast.mainToken(NodeId(ast.list(NodeId(i))[0]))).v] = true;  // its module (LRM 6.4)
  for (uint32_t child : ast.list(NodeId(0))) {
    uint32_t n = unwrap(child);
    if (kind(n) != NodeKind::Module) continue;
    Symbol name = tokSym(ast.mainToken(NodeId(n)));
    if (auto md = moduleDefs.find(name.v); md == moduleDefs.end() || md->second != n)
      continue;  // superseded by another definition
    if (cell.v ? name == cell
               : !instantiated.count(name.v) &&
                     !(elabOptions.libraryFiles.size() && elabOptions.libraryFiles.count(fileOf(n))))
      tops.push_back(n);
  }
  return true;
}

// The top-level modules in the order in which they are elaborated: first those whose defparams name another one, so
// that their overrides are known when that one is elaborated (12.2.1); then those of parameters only (a library of
// constants that the others' parameter values read hierarchically, `h01_lib.tox`).
std::vector<uint32_t> Elaborator::elaborationOrder(std::span<const uint32_t> tops) const {
  auto namesOtherTop = [&](uint32_t n) {
    for (uint32_t child : ast.list(NodeId(n))) {
      const uint32_t d = unwrap(child);
      if (kind(d) != NodeKind::Defparam) continue;
      for (uint32_t a : ast.list(NodeId(d))) {
        std::vector<PathComp> comps;
        flattenPath(ast.lhs(NodeId(a)), comps);
        if (comps.size() < 2) continue;
        const Symbol first = tokSym(comps[0].tok);
        if (first != tokSym(ast.mainToken(NodeId(n))) && pendingTops.contains(first.v)) return true;
      }
    }
    return false;
  };
  auto paramsOnly = [&](uint32_t n) {
    bool any = false;
    for (uint32_t child : ast.list(NodeId(n))) {
      const NodeKind k = kind(unwrap(child));
      if (k != NodeKind::ParamGroup && k != NodeKind::PortList && k != NodeKind::ParamPortList) return false;
      any = any || k == NodeKind::ParamGroup;
    }
    return any;
  };
  std::vector<std::pair<int, uint32_t>> ranked;
  for (uint32_t n : tops) ranked.emplace_back(namesOtherTop(n) ? 0 : paramsOnly(n) ? 1 : 2, n);
  std::ranges::stable_sort(ranked, {}, &std::pair<int, uint32_t>::first);
  std::vector<uint32_t> order;
  for (const auto& [rank, n] : ranked) order.push_back(n);
  return order;
}

// Reports the defparams that a generate block elaborated after them has given another meaning.
bool Elaborator::defparamsMoved() {
  // 12.8.2: "It shall be an error if a hierarchical name in a defparam is resolved before
  // the hierarchy is completely elaborated and that name would resolve differently once
  // the model is completely elaborated."
  bool moved = false;
  for (const DefparamSeen& d : defparamsSeen) {
    std::string now = defparamPath(d.scope, ast.lhs(NodeId(d.assign)));
    if (now.empty() || now == d.full) continue;
    moved = true;
    err(DiagId::DigParamRule, ast.lhs(NodeId(d.assign)))
        .arg(pathText(d.scope, ast.lhs(NodeId(d.assign))))
        .arg("the defparam was resolved to `" + d.full +
             "` before the generate blocks were elaborated, and would resolve differently once the hierarchy is "
             "complete: to `" +
             now + "` (IEEE 1364-2005 12.8.2)");
  }
  return moved;
}

// The defparams that no parameter has taken: of a target elaborated before the defparam was reached, its value for the
// next elaboration (12.8.1 b); a target that is no parameter is an error.
void Elaborator::checkUnusedDefparams() {
  for (auto& [name, where] : paramOverrides) {
    if (!where.pending() || (presetDefparams.count(name) && !collectLateDefparams)) continue;
    // A target elaborated before the defparam was reached: its value for the next
    // elaboration (12.8.1 b). A target that is no parameter stays an error.
    const size_t dot = name.rfind('.');
    const uint32_t module = design.findScope(std::string_view(name).substr(0, dot));
    auto target = module == kNone32 || scopes[module].kind != ScopeKind::Module
                      ? params.end()
                      : std::ranges::find_if(params, [&](const Param& p) {
                          return p.scope == module && !p.isLocal && !p.specparam &&
                                 symText(p.name) == std::string_view(name).substr(dot + 1);
                        });
    const uint32_t width = target != params.end() && target->typed && !target->isReal ? target->range.size() : 0;
    PresetDefparam late{scopes[where.scope].path, where.assign, Value{}};
    const uint32_t valueNode = ast.rhs(NodeId(where.assign));
    late.fromSimulator = asksSimulator(where.scope, valueNode);
    if (collectLateDefparams && target != params.end() &&
        (late.fromSimulator ||
         constValue(where.scope, valueNode, late.value, false, &late.isSigned, &late.isString, width))) {
      lateDefparams[name] = std::move(late);
      continue;
    }
    err(DiagId::DigParamRule, where.assign)
        .arg(name)
        .arg("the `defparam` names no parameter of the design (IEEE 1364-2005 12.2.1)");
  }
}

// 19.8: it is an error if some modules have a `timescale and others do not.
void Elaborator::checkTimescales() {
  uint32_t with = kNone32, without = kNone32;
  for (uint32_t s = 0; s < scopes.size(); ++s) {
    if (scopes[s].kind != ScopeKind::Module || scopes[s].parent == kNone32) continue;
    (scopes[s].hasTimescale ? with : without) = s;
  }
  if (with != kNone32 && without != kNone32)
    errTok(DiagId::DigInstanceRule, ast.mainToken(NodeId(scopes[without].defNode)))
        .arg(symText(scopes[without].moduleName))
        .arg("its module has no `timescale while module `" + std::string(symText(scopes[with].moduleName)) +
             "` has one (IEEE 1364-2005 19.8)");
}

// 3.8: an attribute value is a constant expression, in the scope that holds it (a generate block's genvar is a constant
// there).
void Elaborator::checkAttributes() {
  if (!ast.mayHave(NodeKind::AttrSpec)) return;
  // The definitions of the module and generate scopes, each once (with its first scope), by their
  // first token, an outer one before those in it. They nest: the innermost one around a token
  // is the last that starts at or before it, or one of those around that one.
  struct Extent {
    uint32_t first, last, scope, around;
  };
  std::vector<Extent> extents;
  std::unordered_set<uint32_t> seen;
  for (uint32_t s = 0; s < scopes.size(); ++s)
    if (const uint32_t def = scopes[s].defNode;
        def && (scopes[s].kind == ScopeKind::Module || scopes[s].kind == ScopeKind::GenBlock) &&
        seen.insert(def).second)
      extents.push_back({ast.firstToken(NodeId(def)), ast.lastToken(NodeId(def)), s, kNone32});
  std::ranges::sort(extents, {}, [](const Extent& e) { return std::tuple(e.first, ~e.last, ~e.scope); });
  auto innermost = [&](uint32_t tok, uint32_t k) {
    while (k != kNone32 && extents[k].last < tok) k = extents[k].around;
    return k;
  };
  for (uint32_t k = 1; k < extents.size(); ++k) extents[k].around = innermost(extents[k].last, k - 1);
  for (uint32_t i = 1; i < ast.size(); ++i) {
    if (kind(i) != NodeKind::AttrSpec || ast.lhs(NodeId(i)) == 0) continue;
    const uint32_t tok = ast.mainToken(NodeId(i));
    const uint32_t k = innermost(
        tok, static_cast<uint32_t>(std::ranges::upper_bound(extents, tok, {}, &Extent::first) - extents.begin()) - 1);
    Value v;
    if (k != kNone32 && !constValue(extents[k].scope, ast.lhs(NodeId(i)), v, true))
      err(DiagId::DigNotAllowed, ast.lhs(NodeId(i)))
          .arg("this attribute value")
          .arg("here: an attribute value is a constant expression (IEEE 1364-2005 3.8)");
  }
}

bool Elaborator::elaborate() {
  if (!collectLateDefparams && presetDefparams.empty() && defparamsReachBack()) presetDefparams = settledDefparams();
  collectDefinitions();
  newScope(ScopeKind::Root, Symbol(0), kNone32, 0);
  std::vector<uint32_t> tops;
  uint32_t active = kNone32;
  if (!selectTops(tops, active)) return false;
  if (tops.empty()) {
    if (!strictTop || (moduleDefs.empty() &&
                       elabOptions.top.empty())) {  // an analog design may be all paramset targets and testbench
                                                    // cells, a library file all primitives
      sink().report(DiagId::ElabNoTop);
      return !diags.hasErrors();
    }
    if (!diags.hasErrors() && !(elabOptions.top.empty() && reportInstanceCycle()))
      sink()
          .report(DiagId::DigInstanceRule)
          .arg("<design>")
          .arg(elabOptions.top.empty()
                   ? "no module is a top-level module: every module is instantiated (IEEE 1364-2005 12.1.1)"
                   : "no module or configuration is named `" + elabOptions.top + "`");
    return false;
  }
  for (uint32_t n : tops) pendingTops.insert(tokSym(ast.mainToken(NodeId(n))).v);
  for (uint32_t n : elaborationOrder(tops)) {
    const Symbol name = tokSym(ast.mainToken(NodeId(n)));
    if (active != kNone32) {
      pendingConfig = active;
      pendingConfigPath = std::string(symText(name));
      pendingLiblist = rootLiblist(configs[active], pendingConfigPath, name);
    }
    topScopes.push_back(instantiateModule(n, name, 0, 0, 0, 0));
  }
  checkConfigRules();
  for (auto& [scope, ports] : modulePorts)
    for (PortInfo& p : ports)
      if (p.obj == kNone32 && p.exprNode) portParts(scope, p.exprNode, p.parts);
  for (const auto& [param, path] : presetScopes)  // a preset defparam's value is read in its scope
    if (const uint32_t s = design.findScope(path); s != kNone32) params[param].valueScope = s;
  if (!defparamsMoved()) checkUnusedDefparams();
  checkTimescales();
  checkAttributes();
  if (diags.hasErrors()) return false;
  built = true;
  for (uint32_t s = 0; s < scopes.size(); ++s)
    if (scopes[s].kind == ScopeKind::Module && scopes[s].instNode != 0) bindPorts(s);
  declareImplicitNets();
  return !diags.hasErrors();
}

void Elaborator::elabModuleItems(uint32_t scope, std::span<const uint32_t> items, bool inGenerate) {
  for (uint32_t item : items) elabItem(scope, item, inGenerate);
}

void Elaborator::elabItem(uint32_t scope, uint32_t item, bool inGenerate) {
  uint32_t node = unwrap(item);
  switch (kind(node)) {
    case NodeKind::PortList:
    case NodeKind::Label:
    case NodeKind::Error:
    case NodeKind::Defparam:  // registered when the scope was opened
      break;
    case NodeKind::ParamPortList:  // declared before the ports (instantiateModule)
      break;
    case NodeKind::ParamGroup:
      if ((inGenerate || scopes[scope].kind == ScopeKind::GenBlock) &&
          tokKind(ast.mainToken(NodeId(node))) == TK::KwParameter) {
        err(DiagId::DigGenerateRule, node)
            .arg(
                "a parameter cannot be declared in a generate region or block; a localparam can (IEEE 1364-2005 12.4, "
                "A.1.4)");
        break;
      }
      declareParams(scope, node, false);
      break;
    case NodeKind::PortDecl:
      if (inGenerate || scopes[scope].kind != ScopeKind::Module) {
        err(DiagId::DigPortRule, node)
            .arg(tokText(ast.mainToken(NodeId(node))))
            .arg("a port declaration cannot appear inside a generate construct (IEEE 1364-2005 12.4)");
        break;
      }
      declareData(scope, node);
      break;
    case NodeKind::WireDecl:
    case NodeKind::VarDecl:
    case NodeKind::EventDecl: declareData(scope, node); break;
    case NodeKind::GenvarDecl:
      for (uint32_t g : ast.list(NodeId(node))) {
        uint32_t id = static_cast<uint32_t>(genvarVals.size());
        genvarVals.push_back(0);
        genvarLive.push_back(0);
        declare(scope, tokSym(ast.mainToken(NodeId(g))), Entity{Entity::Genvar, id}, ast.mainToken(NodeId(g)),
                "genvar");
      }
      break;
    case NodeKind::FunctionDecl: declareRoutine(scope, node, RoutineKind::Function); break;
    case NodeKind::TaskDecl: declareRoutine(scope, node, RoutineKind::Task); break;
    case NodeKind::Instance: elabInstance(scope, node); break;
    case NodeKind::GenerateRegion:
      if (inGenerate) {
        err(DiagId::DigGenerateRule, node)
            .arg("a generate region cannot be inside another generate region (IEEE 1364-2005 12.4)");
        break;
      }
      registerDefparams(scope, ast.list(NodeId(node)));
      elabModuleItems(scope, ast.list(NodeId(node)), true);
      break;
    case NodeKind::GenBlock:
      if (scopes[scope].kind == ScopeKind::GenBlock) {
        err(DiagId::DigGenerateRule, node)
            .arg(
                "a begin-end block is not a module item: inside a generate block it needs an `if`, `case` or `for` "
                "(IEEE 1364-2005 12.4, A.4.2)");
        break;
      }
      elabGenerate(scope, node);
      break;
    case NodeKind::GenFor:
    case NodeKind::GenIf:
    case NodeKind::GenCase: elabGenerate(scope, node); break;
    case NodeKind::InitialBlock:
      predeclareBlocks(scope, ast.lhs(NodeId(node)));
      addItem(Item::Process, scope, node);
      break;
    case NodeKind::AlwaysBlock:
      predeclareBlocks(scope, ast.rhs(NodeId(node)));
      addItem(Item::Process, scope, node);
      break;
    case NodeKind::ContinuousAssign:
    case NodeKind::AssignGroup: addItem(Item::Assign, scope, node); break;
    case NodeKind::GateInst:
      for (uint32_t body : ast.list(NodeId(node))) declarePrimitive(scope, body);
      addItem(Item::Gate, scope, node);
      break;
    case NodeKind::NetDecl:  // Verilog-AMS: nets of a discipline
      declareData(scope, node);
      break;
    case NodeKind::AliasParam:  // Verilog-AMS 3.4.7: read where an instance or a defparam overrides through it
      break;
    case NodeKind::BranchDecl:
    case NodeKind::BranchArray: {  // `branch (p, n) b[0:1];`: the name of the whole array
      uint32_t id = static_cast<uint32_t>(design.branches.size());
      if (kind(node) == NodeKind::BranchArray) node = ast.lhs(NodeId(node));
      design.branches.push_back(Branch{tokSym(ast.mainToken(NodeId(node))), scope, node});
      declare(scope, design.branches.back().name, Entity{Entity::Branch, id}, ast.mainToken(NodeId(node)), "branch");
      break;
    }
    case NodeKind::AnalogBlock: addItem(Item::Analog, scope, node); break;
    case NodeKind::SpecifyBlock:
      declareSpecparams(scope, node);
      addItem(Item::Specify, scope, node);
      break;
    default:  // kept for a consumer, which reports what it cannot handle
      addItem(Item::Other, scope, node);
      break;
  }
}

}  // namespace vams::elab
