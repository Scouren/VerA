// Elaboration: scopes, declarations, parameters, the instance hierarchy, generate
// constructs and port bindings (IEEE 1364-2005 clauses 4, 7.1.5, 12; elab/elaborator.h).
//
// The hierarchy is walked from the top modules: a scope per instance, generate block,
// task, function and named block; every declaration and every parameter in source
// order. Then every instance's ports are matched with its connections, and the names a
// net may be implied by (4.5) are declared. Behaviour is not bound here: a client binds
// the Items (Design::items) once every declaration of the design exists, which is what
// lets a hierarchical name reach any object wherever it is declared.
#include <bit>
#include <algorithm>
#include <unordered_set>

#include "vams/elab/elaborator.h"

#include <tuple>
#include "vams/elab/eval.h"
#include "vams/lex/lexer.h"
#include "vams/sema/sema.h"
#include "vams/source/file_table.h"

namespace vams::elab {

using TK = TokenKind;

namespace {
NetType netTypeOf(TK k) {
  switch (k) {
    case TK::KwWire: return NetType::Wire;
    case TK::KwTri: return NetType::Tri;
    case TK::KwTri0: return NetType::Tri0;
    case TK::KwTri1: return NetType::Tri1;
    case TK::KwWand: return NetType::Wand;
    case TK::KwTriand: return NetType::Triand;
    case TK::KwWor: return NetType::Wor;
    case TK::KwTrior: return NetType::Trior;
    case TK::KwTrireg: return NetType::Trireg;
    case TK::KwSupply0: return NetType::Supply0;
    case TK::KwSupply1: return NetType::Supply1;
    case TK::KwUwire: return NetType::Uwire;
    default: return NetType::None;
  }
}
void setVarType(Decl& o, TK k) {
  o.dims.clear();
  switch (k) {
    case TK::KwInteger:
      o.kind = ObjKind::Var, o.var = VarType::Integer, o.isSigned = true, o.range = Dim{31, 0}, o.width = 32;
      break;
    case TK::KwTime:
      o.kind = ObjKind::Var, o.var = VarType::Time, o.isSigned = false, o.range = Dim{63, 0}, o.width = 64;
      break;
    case TK::KwReal:
      o.kind = ObjKind::Real, o.var = VarType::Real, o.isSigned = true, o.width = 64;
      break;
    case TK::KwRealtime:
      o.kind = ObjKind::Real, o.var = VarType::Realtime, o.isSigned = true, o.width = 64;
      break;
    case TK::KwString:
      o.kind = ObjKind::Var, o.var = VarType::String, o.isSigned = false, o.range = Dim{31, 0}, o.width = 32;
      break;
    default:
      o.kind = ObjKind::Var, o.var = VarType::Reg;
      break;
  }
}
}  // namespace

// ---- scopes and names --------------------------------------------------------------------------
uint32_t Elaborator::newScope(ScopeKind kind, Symbol name, uint32_t parent, uint32_t defNode) {
  uint32_t id = static_cast<uint32_t>(scopes.size());
  scopes.emplace_back();
  Scope& s = scopes.back();
  s.kind = kind;
  s.name = name;
  s.parent = parent;
  s.defNode = defNode;
  if (parent != kNone32) {
    const Scope& p = scopes[parent];
    s.module = kind == ScopeKind::Module ? id : p.module;
    s.routine = p.routine;
    s.automatic = p.automatic;
    s.timeUnit = p.timeUnit;
    s.timePrec = p.timePrec;
    s.path = p.path.empty() ? std::string(symText(name)) : p.path + "." + std::string(symText(name));
    scopes[parent].children.push_back(id);
    if (kind == ScopeKind::GenBlock && p.config != kNone32) {   // a configuration's names go through generate blocks
      s.config = p.config;
      s.configPath = p.configPath + " " + std::string(symText(name));
      s.configName = p.configName;
      scopeLiblist[id] = scopeLiblist[parent];
    }
  } else {
    s.module = id;
  }
  return id;
}

bool Elaborator::declare(uint32_t scope, Symbol name, Entity e, uint32_t tok, const char* what) {
  auto [it, inserted] = scopes[scope].names.emplace(name.v, e);
  if (inserted) return true;
  errTok(DiagId::SemaRedefinition, tok).arg(what).arg(symText(name)).label("already declared in this scope");
  return false;
}

void Elaborator::flattenPath(uint32_t node, std::vector<PathComp>& out) const {
  node = unwrap(node);
  switch (kind(node)) {
    case NodeKind::Ident:
      out.push_back(PathComp{false, ast.mainToken(NodeId(node)), 0});
      break;
    case NodeKind::Member:
      flattenPath(ast.lhs(NodeId(node)), out);
      out.push_back(PathComp{false, ast.mainToken(NodeId(node)), 0});
      break;
    case NodeKind::Index:
      flattenPath(ast.lhs(NodeId(node)), out);
      out.push_back(PathComp{true, 0, ast.rhs(NodeId(node))});
      break;
    default:
      break;
  }
}

// Resolves the leading components of a hierarchical name; `used` is how many of them
// were consumed (the rest are selects of the object that was found).
Entity Elaborator::resolvePath(uint32_t scope, const std::vector<PathComp>& comps, size_t& used, uint32_t* foundScope) {
  used = 0;
  if (comps.empty() || comps[0].isIndex) return Entity{};
  // `name[index]` as one scope name: a generate-loop block or an element of an instance array.
  auto indexed = [&](size_t i, Symbol& out) -> bool {
    if (i + 1 >= comps.size() || !comps[i + 1].isIndex) return false;
    int64_t v = 0;
    Value cv;
    if (!constValue(scope, comps[i + 1].node, cv, true) || cv.isReal || !lv::toInt64(cv.v, true, v)) return false;
    out = strings.intern(std::string(symText(tokSym(comps[i].tok))) + "[" + std::to_string(v) + "]");
    return true;
  };
  // 12.4.2: an unnamed generate block is a scope, but names inside it are reachable by a
  // hierarchical name only from within it.
  auto hidden = [&](Entity e) {
    if (!hideUnnamedGen || e.kind != Entity::Scope || !scopes[e.id].unnamedGen) return false;
    for (uint32_t s = scope; s != kNone32 && s != 0; s = scopes[s].parent)
      if (s == e.id) return false;
    return true;
  };
  Symbol first = tokSym(comps[0].tok);
  uint32_t fs = kNone32;
  Entity cur;
  size_t i = 1;
  if (tokKind(comps[0].tok) == TokenKind::SystemIdentifier) {   // `$root.top...` (Verilog-AMS 6.7): from a top-level module only
    if (comps.size() < 2 || comps[1].isIndex) return Entity{};
    Symbol top = tokSym(comps[1].tok);
    for (uint32_t t : topScopes)
      if (scopes[t].name == top) cur = Entity{Entity::Scope, t};
    used = 1;
    if (cur.kind == Entity::None) return Entity{};
    i = 2;
  } else {
    cur = lookupLexical(scope, first, &fs);
    if (hidden(cur) && comps.size() > 1) cur = Entity{};
    // 12.6: the first of several names is a scope's; an object of that name does not end the
    // search. (`net.potential.abstol` stays the net's: only a scope that holds the next name counts.)
    if (comps.size() > 1 && !comps[1].isIndex && cur.kind != Entity::None && cur.kind != Entity::Scope && cur.kind != Entity::Task && cur.kind != Entity::Function) {
      auto holds = [&](Entity e) {
        if (e.kind == Entity::Task || e.kind == Entity::Function) e = Entity{Entity::Scope, routines[e.id].scope};
        Symbol withIndex;
        return e.kind == Entity::Scope && e.id && !hidden(e) && (scopes[e.id].names.count(tokSym(comps[1].tok).v) || (indexed(1, withIndex) && scopes[e.id].names.count(withIndex.v)));
      };
      Entity outer;
      for (uint32_t s = fs; s != kNone32 && outer.kind == Entity::None && scopes[s].kind != ScopeKind::Module;) {
        s = scopes[s].parent;
        if (auto it = scopes[s].names.find(first.v); it != scopes[s].names.end() && holds(it->second)) outer = it->second, fs = s;
      }
      if (outer.kind == Entity::None)
        if (const Entity up{Entity::Scope, design.upwardScope(scope, first)}; up.id != kNone32 && holds(up)) outer = up, fs = kNone32;
      if (outer.kind != Entity::None) cur = outer;
    }
  }
  if (cur.kind == Entity::None) {
    Symbol withIndex;
    if (indexed(0, withIndex)) {
      cur = lookupLexical(scope, withIndex, &fs);
      if (hidden(cur) && comps.size() > 2) cur = Entity{};
      if (cur.kind != Entity::None) i = 2;
    }
  }
  if (cur.kind == Entity::None) {
    // Upward name referencing (12.5).
    uint32_t up = design.upwardScope(scope, first);
    if (up != kNone32) cur = Entity{Entity::Scope, up};
    fs = kNone32;
  }
  // A static task or function is a scope: its items have hierarchical names (12.5).
  auto routineScope = [&](Entity& e) {
    if ((e.kind == Entity::Task || e.kind == Entity::Function) && i < comps.size() && !comps[i].isIndex && !routines[e.id].automatic && routines[e.id].scope != 0)
      e = Entity{Entity::Scope, routines[e.id].scope};
  };
  routineScope(cur);
  while (cur.kind == Entity::Scope && i < comps.size() && !comps[i].isIndex) {
    const Scope& sc = scopes[cur.id];
    Symbol name = tokSym(comps[i].tok);
    auto it = sc.names.find(name.v);
    size_t step = 1;
    if (it == sc.names.end()) {
      Symbol withIndex;
      if (indexed(i, withIndex)) {
        it = sc.names.find(withIndex.v);
        step = 2;
      }
    }
    if (it != sc.names.end() && hidden(it->second) && i + step < comps.size()) it = sc.names.end();
    if (it == sc.names.end()) {
      used = i;
      if (foundScope) *foundScope = cur.id;
      return Entity{};   // the caller reports which component is missing
    }
    fs = cur.id;
    cur = it->second;
    i += step;
    routineScope(cur);
  }
  used = i;
  if (foundScope) *foundScope = fs;
  return cur;
}

Entity Elaborator::lookupHier(uint32_t scope, uint32_t node, uint32_t* foundScope, bool quiet) {
  std::vector<PathComp> comps;
  flattenPath(node, comps);
  size_t used = 0;
  Entity e = resolvePath(scope, comps, used, foundScope);
  if (e.kind == Entity::None && !quiet) {
    size_t at = std::min(used, comps.size() - 1);
    err(DiagId::DigHierName, node).arg(pathText(scope, node)).arg("`" + std::string(tokText(comps[at].tok)) + "` is not declared there");
  }
  return e;
}

std::string Elaborator::pathText(uint32_t scope, uint32_t node) {
  std::vector<PathComp> comps;
  flattenPath(node, comps);
  std::string s;
  for (const PathComp& c : comps) {
    if (!c.isIndex) {
      s += (s.empty() ? "" : ".") + std::string(identName(tokText(c.tok)));
      continue;
    }
    Value v;
    int64_t i = 0;
    if (constValue(scope, c.node, v, true) && !v.isReal && lv::toInt64(v.v, true, i)) s += "[" + std::to_string(i) + "]";
    else s += "[?]";
  }
  return s;
}

// ---- top level -------------------------------------------------------------------------------------
void Elaborator::collectDefinitions() {
  auto key = [](Symbol lib, Symbol name) { return (uint64_t(lib.v) << 32) | name.v; };
  std::unordered_set<uint64_t> fromLibrary;   // cells of -y and -v files
  for (uint32_t child : ast.list(NodeId(0))) {
    uint32_t n = unwrap(child);
    if (kind(n) != NodeKind::Module && kind(n) != NodeKind::Primitive) continue;
    Symbol name = tokSym(ast.mainToken(NodeId(n)));
    Symbol lib = libraryOf(n);
    const uint64_t k = key(lib, name);
    const bool known = libCells.count(k) || libUdps.count(k);
    if (!elabOptions.libraryFiles.empty() && elabOptions.libraryFiles.count(fileOf(n))) {
      if (known) continue;   // the sources, or a library named earlier, define it
      fromLibrary.insert(k);
    } else if (known && !fromLibrary.erase(k)) {
      definedTwice(n, kind(n) == NodeKind::Module ? "module" : "primitive", name);
    }
    if (kind(n) == NodeKind::Module) {
      moduleDefs[name.v] = n;   // the last definition of a name is the one used
      moduleLibrary[n] = lib;
      libCells[k] = n;   // in its library, too (13.2.3)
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
        if (c.module) moduleDefs[name.v] = c.module;
        else udpDefs[name.v] = c.udp;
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

Elaborator::Elaborator(const Ast& a, const TokenStream& t, const SourceManager& s, StringInterner& st, const TokenValues& tv, const Options& o, DiagSink& d)
    : ast(a), ts(t), sm(s), strings(st), values(tv), elabOptions(o), diags(d), constEval(std::make_unique<ConstEval>(*this)) {}

Elaborator::~Elaborator() = default;

std::string_view Elaborator::tokText(uint32_t tok) const { return tokenText(ts, sm, tok); }
Symbol Elaborator::tokSym(uint32_t tok) const { return Symbol(values.value[tok]); }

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
  std::vector<uint32_t> modules;                       // in source order
  std::unordered_map<uint32_t, std::vector<uint32_t>> instances;   // module name -> its instance nodes
  for (uint32_t child : ast.list(NodeId(0)))
    if (kind(unwrap(child)) == NodeKind::Module) modules.push_back(unwrap(child));
  size_t at = 0;
  std::vector<std::pair<uint32_t, uint32_t>> byToken;   // (token, instance node)
  for (uint32_t i = 1; i < ast.size(); ++i)
    if (kind(i) == NodeKind::Instance) byToken.emplace_back(ast.mainToken(NodeId(i)), i);
  std::sort(byToken.begin(), byToken.end());
  for (uint32_t m : modules)
    for (const uint32_t first = ast.firstToken(NodeId(m)), last = ast.lastToken(NodeId(m)); at < byToken.size() && byToken[at].first <= last; ++at)
      if (byToken[at].first >= first) instances[tokSym(ast.mainToken(NodeId(m))).v].push_back(byToken[at].second);
  std::unordered_map<uint32_t, int> state;             // 1: on the path, 2: done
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
        err(DiagId::ElabRecursiveInstance, inst).arg(tokText(ast.mainToken(NodeId(inst)))).label("and no module is a top-level module: every one is instantiated (IEEE 1364-2005 12.1.1)");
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
    if (size_t dot = t.find('.'); dot != std::string::npos && libraryDeclared(strings.intern(t.substr(0, dot)))) lib = strings.intern(t.substr(0, dot)), t = t.substr(dot + 1);
    cell = strings.intern(t);
    if (wantConfig || !(lib.v ? findCell(std::span(&lib, 1), cell).module != 0 : moduleDefs.count(cell.v) != 0)) active = findConfig(lib, cell);
  } else {
    // A configuration that no other one binds an instance to.
    for (uint32_t c = 0; c < configs.size() && active == kNone32; ++c) {
      if (findConfig(configs[c].library, configs[c].name) != c) continue;   // defined again later
      bool referenced = false;
      for (const ConfigDef& o : configs)
        for (const ConfigRule& r : o.rules)
          referenced = referenced || (r.use && r.useCell == configs[c].name && (r.useLib.v == 0 || r.useLib == configs[c].library) && (r.useConfig || !moduleDefs.count(r.useCell.v)));
      if (!referenced) active = c;
    }
  }
  if (active != kNone32) {
    const ConfigDef& c = configs[active];
    if (c.design.empty() && !diags.hasErrors()) {
      err(DiagId::DigInstanceRule, c.node).arg(symText(c.name)).arg("the design statement of the configuration names no cell, so the design has no top-level module (IEEE 1364-2005 13.3.1.1)");
      return false;
    }
    for (size_t i = 0; i < c.design.size(); ++i) {
      if (uint32_t def = designCell(c, i)) {
        tops.push_back(def);
        continue;
      }
      std::string name(symText(c.design[i])), in(symText(c.designLibs[i]));
      if (moduleDefs.count(c.design[i].v))
        err(DiagId::DigInstanceRule, c.designNodes[i]).arg(name).arg("library `" + in + "` holds no cell `" + name + "` (IEEE 1364-2005 13.2.3, 13.3.1.1)");
      else
        err(DiagId::ElabUnknownModule, c.designNodes[i]).arg(name).label(findConfig(Symbol(0), c.design[i]) != kNone32 ? "a design statement names modules, not configurations"
                                                                         : udpDefs.count(c.design[i].v) ? "a design statement names modules, not primitives" : "no module with this name");
    }
    return true;
  }
  if (wantConfig) return true;   // none of this name
  if (lib.v) {
    if (uint32_t def = findCell(std::span(&lib, 1), cell).module) tops.push_back(def);
    return true;
  }
  std::unordered_map<uint32_t, bool> instantiated;
  for (uint32_t i = 1; i < ast.size(); ++i)
    if (kind(i) == NodeKind::Instance) instantiated[tokSym(ast.mainToken(NodeId(i))).v] = true;
    else if (kind(i) == NodeKind::Paramset) instantiated[tokSym(ast.mainToken(NodeId(ast.list(NodeId(i))[0]))).v] = true;   // its module (LRM 6.4)
  for (uint32_t child : ast.list(NodeId(0))) {
    uint32_t n = unwrap(child);
    if (kind(n) != NodeKind::Module) continue;
    Symbol name = tokSym(ast.mainToken(NodeId(n)));
    if (auto md = moduleDefs.find(name.v); md == moduleDefs.end() || md->second != n) continue;   // superseded by another definition
    if (cell.v ? name == cell : !instantiated.count(name.v) && !(elabOptions.libraryFiles.size() && elabOptions.libraryFiles.count(fileOf(n)))) tops.push_back(n);
  }
  return true;
}

// Whether a defparam of the design may name what is elaborated before the hierarchy reaches it: its
// path starts neither at an instance nor at a block of the module it is in (12.8.1).
bool Elaborator::defparamsReachBack() const {
  if (!ast.mayHave(NodeKind::Defparam)) return false;
  std::vector<uint32_t> ends;   // the last token of every module, in source order
  for (uint32_t child : ast.list(NodeId(0)))
    if (const uint32_t m = unwrap(child); kind(m) == NodeKind::Module) ends.push_back(ast.lastToken(NodeId(m)));
  auto key = [&](uint32_t tok) {
    const auto module = std::ranges::lower_bound(ends, tok) - ends.begin();
    return uint64_t(module) << 32 | tokSym(tok).v;
  };
  std::unordered_set<uint64_t> own;   // (module, name of an instance or a block)
  for (uint32_t i = 1; i < ast.size(); ++i)
    if (kind(i) == NodeKind::InstanceBody || kind(i) == NodeKind::Label) own.insert(key(ast.mainToken(NodeId(i))));
  for (uint32_t i = 1; i < ast.size(); ++i) {
    if (kind(i) != NodeKind::Defparam) continue;
    for (uint32_t assign : ast.list(NodeId(i)))
      if (!own.contains(key(ast.firstToken(NodeId(assign))))) return true;
  }
  return false;
}

// The values of the defparams that are reached after their targets (12.8.1 b). The hierarchy is
// elaborated on the side with those known so far, until neither one nor a value is new.
std::unordered_map<std::string, Elaborator::PresetDefparam> Elaborator::settledDefparams() const {
  constexpr int kRounds = 16;   // a chain of them settles in a few
  std::unordered_map<std::string, PresetDefparam> known;
  for (int round = 0; round < kRounds; ++round) {
    DiagSink unread;
    Elaborator side(ast, ts, sm, strings, values, elabOptions, unread);
    side.presetDefparams = known;
    side.collectLateDefparams = true;
    side.elaborate();
    auto same = [&](const auto& late) {
      auto at = known.find(late.first);
      return at != known.end() && at->second.assign == late.second.assign && at->second.value == late.second.value;
    };
    const bool settled = std::ranges::all_of(side.lateDefparams, same);
    known = std::move(side.lateDefparams);
    if (settled) break;
  }
  return known;
}

bool Elaborator::elaborate() {
  if (!collectLateDefparams && presetDefparams.empty() && defparamsReachBack()) presetDefparams = settledDefparams();
  collectDefinitions();
  newScope(ScopeKind::Root, Symbol(0), kNone32, 0);
  std::vector<uint32_t> tops;
  uint32_t active = kNone32;
  if (!selectTops(tops, active)) return false;
  if (tops.empty()) {
    if (!strictTop) {   // an analog design may be all paramset targets and testbench cells
      sink().report(DiagId::ElabNoTop);
      return !diags.hasErrors();
    }
    if (!diags.hasErrors() && !(elabOptions.top.empty() && reportInstanceCycle()))
      sink().report(DiagId::DigInstanceRule).arg("<design>").arg(elabOptions.top.empty() ? "no module is a top-level module: every module is instantiated (IEEE 1364-2005 12.1.1)"
                                                                                           : "no module or configuration is named `" + elabOptions.top + "`");
    return false;
  }
  // A top-level module whose defparams name another top-level module goes first, so that
  // its overrides are known when that module is elaborated (12.2.1).
  for (uint32_t n : tops) pendingTops.insert(tokSym(ast.mainToken(NodeId(n))).v);
  {
    auto namesOtherTop = [&](uint32_t n) {
      for (uint32_t child : ast.list(NodeId(n))) {
        uint32_t d = unwrap(child);
        if (kind(d) != NodeKind::Defparam) continue;
        for (uint32_t a : ast.list(NodeId(d))) {
          std::vector<PathComp> comps;
          flattenPath(ast.lhs(NodeId(a)), comps);
          if (comps.size() > 1 && tokSym(comps[0].tok) != tokSym(ast.mainToken(NodeId(n))) && pendingTops.count(tokSym(comps[0].tok).v)) return true;
        }
      }
      return false;
    };
    // A top of parameters only (a library of constants another top's parameter values read
    // hierarchically, `h01_lib.tox`) goes first too: its values exist when they are read.
    auto paramsOnly = [&](uint32_t n) {
      bool any = false;
      for (uint32_t child : ast.list(NodeId(n))) {
        NodeKind k = kind(unwrap(child));
        if (k == NodeKind::ParamGroup) any = true;
        else if (k != NodeKind::PortList && k != NodeKind::ParamPortList) return false;
      }
      return any;
    };
    std::vector<size_t> order;
    for (size_t i = 0; i < tops.size(); ++i)
      if (namesOtherTop(tops[i])) order.push_back(i);
    for (size_t i = 0; i < tops.size(); ++i)
      if (!namesOtherTop(tops[i]) && paramsOnly(tops[i])) order.push_back(i);
    for (size_t i = 0; i < tops.size(); ++i)
      if (!namesOtherTop(tops[i]) && !paramsOnly(tops[i])) order.push_back(i);
    std::vector<uint32_t> t2;
    for (size_t i : order) t2.push_back(tops[i]);
    tops = std::move(t2);
  }
  for (size_t i = 0; i < tops.size(); ++i) {
    uint32_t n = tops[i];
    if (active != kNone32) {
      pendingConfig = active;
      pendingConfigPath = std::string(symText(tokSym(ast.mainToken(NodeId(n)))));
      pendingLiblist = rootLiblist(configs[active], pendingConfigPath, tokSym(ast.mainToken(NodeId(n))));
    }
    uint32_t s = instantiateModule(n, tokSym(ast.mainToken(NodeId(n))), 0, 0, 0, 0);
    topScopes.push_back(s);
  }
  checkConfigRules();
  for (auto& [scope, ports] : modulePorts)
    for (PortInfo& p : ports)
      if (p.obj == kNone32 && p.exprNode) portParts(scope, p.exprNode, p.parts);
  // 12.8.2: "It shall be an error if a hierarchical name in a defparam is resolved before
  // the hierarchy is completely elaborated and that name would resolve differently once
  // the model is completely elaborated."
  bool movedDefparam = false;
  for (const DefparamSeen& d : defparamsSeen) {
    std::string now = defparamPath(d.scope, ast.lhs(NodeId(d.assign)));
    if (now.empty() || now == d.full) continue;
    movedDefparam = true;
    err(DiagId::DigParamRule, ast.lhs(NodeId(d.assign))).arg(pathText(d.scope, ast.lhs(NodeId(d.assign))))
        .arg("the defparam was resolved to `" + d.full + "` before the generate blocks were elaborated, and would resolve differently once the hierarchy is complete: to `" + now + "` (IEEE 1364-2005 12.8.2)");
  }
  for (const auto& [pi, path] : presetScopes)   // a preset defparam's value is read in its scope
    for (uint32_t s = 0; s < scopes.size(); ++s)
      if (scopes[s].path == path) {
        params[pi].valueScope = s;
        break;
      }
  if (!movedDefparam)
    for (auto& [name, where] : paramOverrides) {
      if (!where.pending() || (presetDefparams.count(name) && !collectLateDefparams)) continue;
      // A target elaborated before the defparam was reached: its value for the next
      // elaboration (12.8.1 b). A target that is no parameter stays an error.
      bool exists = false;
      for (const Param& p : params)
        if (!p.isLocal && !p.specparam && scopes[p.scope].kind == ScopeKind::Module && scopes[p.scope].path + "." + std::string(symText(p.name)) == name) exists = true;
      PresetDefparam late{scopes[where.scope].path, where.assign};
      const uint32_t valueNode = ast.rhs(NodeId(where.assign));
      late.fromSimulator = asksSimulator(where.scope, valueNode);
      if (collectLateDefparams && exists &&
          (late.fromSimulator || constValue(where.scope, valueNode, late.value, false, &late.isSigned, &late.isString))) {
        lateDefparams[name] = std::move(late);
        continue;
      }
      err(DiagId::DigParamRule, where.assign).arg(name).arg("the `defparam` names no parameter of the design (IEEE 1364-2005 12.2.1)");
    }
  // 19.8: it is an error if some modules have a `timescale and others do not.
  {
    uint32_t with = kNone32, without = kNone32;
    for (uint32_t s = 0; s < scopes.size(); ++s) {
      if (scopes[s].kind != ScopeKind::Module || scopes[s].parent == kNone32) continue;
      (scopes[s].hasTimescale ? with : without) = s;
    }
    if (with != kNone32 && without != kNone32)
      errTok(DiagId::DigInstanceRule, ast.mainToken(NodeId(scopes[without].defNode)))
          .arg(symText(scopes[without].moduleName))
          .arg("its module has no `timescale while module `" + std::string(symText(scopes[with].moduleName)) + "` has one (IEEE 1364-2005 19.8)");
  }
  // 3.8: an attribute value is a constant expression, in the scope that holds it (a
  // generate block's genvar is a constant there).
  if (ast.mayHave(NodeKind::AttrSpec)) {
    // The definitions of the module and generate scopes, each once (with its first scope), by their
    // first token, an outer one before those in it. They nest: the innermost one around a token
    // is the last that starts at or before it, or one of those around that one.
    struct Extent {
      uint32_t first, last, scope, around;
    };
    std::vector<Extent> extents;
    std::unordered_set<uint32_t> seen;
    for (uint32_t s = 0; s < scopes.size(); ++s)
      if (const uint32_t def = scopes[s].defNode; def && (scopes[s].kind == ScopeKind::Module || scopes[s].kind == ScopeKind::GenBlock) && seen.insert(def).second)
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
      const uint32_t k = innermost(tok, static_cast<uint32_t>(std::ranges::upper_bound(extents, tok, {}, &Extent::first) - extents.begin()) - 1);
      Value v;
      if (k != kNone32 && !constValue(extents[k].scope, ast.lhs(NodeId(i)), v, true))
        err(DiagId::DigNotAllowed, ast.lhs(NodeId(i))).arg("this attribute value").arg("here: an attribute value is a constant expression (IEEE 1364-2005 3.8)");
    }
  }
  if (diags.hasErrors()) return false;
  built = true;
  for (uint32_t s = 0; s < scopes.size(); ++s)
    if (scopes[s].kind == ScopeKind::Module && scopes[s].instNode != 0) bindPorts(s);
  declareImplicitNets();
  return !diags.hasErrors();
}

void Elaborator::applyTimescale(uint32_t scope, uint32_t moduleNode) {
  // The `timescale in force where the module is declared (19.8); 1 s / 1 s without one.
  Scope& s = scopes[scope];
  s.timeUnit = 0;
  s.timePrec = 0;
  s.hasTimescale = false;
  s.unconnectedDrive = 0;
  auto annexD = [&] { s.delayMode = 0, s.triregStrength = -1, s.decayTime = -1.0; };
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
  if (scopes[parent].kind == ScopeKind::GenBlock || !configs.empty()) return false;   // (a configuration may bind another cell further down)
  for (size_t i = instanceStack.size(); i-- > 0;) {
    if (instanceStack[i].module == module) return true;
    if (instanceStack[i].generated) return false;
  }
  return false;
}

// ---- module instances ---------------------------------------------------------------------------------
uint32_t Elaborator::instantiateModule(uint32_t moduleNode, Symbol instName, uint32_t parent, uint32_t instNode, uint32_t overrides, uint32_t overrideScope) {
  uint32_t scope = newScope(ScopeKind::Module, instName, parent, moduleNode);
  scopes[scope].moduleName = tokSym(ast.mainToken(NodeId(moduleNode)));
  scopes[scope].instNode = instNode;
  scopes[scope].library = moduleLibrary.count(moduleNode) ? moduleLibrary[moduleNode] : strings.intern("work");
  scopes[scope].config = pendingConfig;
  scopes[scope].configPath = std::move(pendingConfigPath);
  if (pendingConfig != kNone32) {
    scopeLiblist[scope] = pendingLiblist;
    scopes[scope].configName = strings.intern(std::string(symText(configs[pendingConfig].library)) + "." + std::string(symText(configs[pendingConfig].name)));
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

  if (overrides != 0) {
    OverrideSet os;
    os.scope = overrideScope;
    os.node = overrides;
    for (uint32_t o : ast.list(NodeId(overrides))) {
      if (kind(o) == NodeKind::ParamAssign) {
        for (const auto& [prev, where] : os.named)
          if (prev == tokSym(ast.mainToken(NodeId(o))))
            err(DiagId::DigParamRule, o).arg(tokText(ast.mainToken(NodeId(o)))).arg("a parameter cannot be assigned twice in one instance's parameter value assignment (IEEE 1364-2005 12.2.2.2)");
        os.named.emplace_back(tokSym(ast.mainToken(NodeId(o))), o);
      }
      else if (kind(o) != NodeKind::Strength) os.ordered.push_back(o);
    }
    os.namedUsed.assign(os.named.size(), 0);
    {
      uint32_t t = ast.mainToken(NodeId(overrides));
      if (tokKind(t) == TK::Hash && t + 1 < ts.size() && tokKind(t + 1) != TK::LParen)
        errTok(DiagId::DigInstanceRule, t).arg(symText(instName)).arg("a module instance has no delay: parameter values are written `#(...)` (IEEE 1364-2005 A.4.1)");
    }
    if (!os.named.empty() && !os.ordered.empty())
      err(DiagId::DigParamRule, overrides).arg(symText(instName)).arg("ordered and named parameter overrides cannot be mixed (IEEE 1364-2005 12.2.2)");
    overrideSets[scope] = std::move(os);
  }

  std::span<const uint32_t> items = ast.list(NodeId(moduleNode));
  // Verilog-AMS 3.4.7: an override through a parameter alias (`#(.alias(v))`) sets its target.
  std::vector<std::pair<Symbol, Symbol>> spelled;   // (parameter, the alias the instance's `#()` names it by)
  std::unordered_set<uint32_t> spelledDirectly;
  if (auto it = overrideSets.find(scope); it != overrideSets.end())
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
          if (direct) err(DiagId::DigParamRule, named.second).arg(symText(alias)).arg("parameter `" + std::string(symText(target)) + "` is overridden both directly and through its alias (Verilog-AMS 3.4.7)");
          if (ast.lhs(NodeId(named.second)) != 0) spelled.emplace_back(target, alias);
          named.first = target;
        }
    }
  // One spelling whatever the mechanisms: the instance's `#()` and a defparam (3.4.7).
  auto oneSpelling = [&](Symbol target, Symbol byDefparam, uint32_t where) {
    Symbol other;
    if (byDefparam != target && spelledDirectly.count(target.v)) other = target;
    for (const auto& [t, alias] : spelled)
      if (t == target && alias != byDefparam) other = alias;
    if (other.valid())
      err(DiagId::DigParamRule, where).arg(symText(byDefparam)).arg("parameter `" + std::string(symText(target)) + "` is overridden both by the instance (as `" + std::string(symText(other)) + "`) and by a defparam (as `" + std::string(symText(byDefparam)) + "`) (Verilog-AMS 3.4.7)");
  };
  for (const auto& [target, alias] : spelled)
    if (auto t = paramOverrides.find(scopes[scope].path + "." + std::string(symText(target))); t != paramOverrides.end() && t->second.pending()) oneSpelling(target, target, t->second.assign);
  // A defparam through a parameter alias (`defparam u.alias = v`, Verilog-AMS 3.4.7) sets its target.
  for (uint32_t child : items) {
    uint32_t u = unwrap(child);
    if (kind(u) != NodeKind::AliasParam || kind(ast.lhs(NodeId(u))) != NodeKind::Ident) continue;
    auto a = paramOverrides.find(scopes[scope].path + "." + std::string(symText(tokSym(ast.mainToken(NodeId(u))))));
    if (a == paramOverrides.end() || !a->second.pending()) continue;
    std::string target = scopes[scope].path + "." + std::string(symText(tokSym(ast.mainToken(NodeId(ast.lhs(NodeId(u)))))));
    oneSpelling(tokSym(ast.mainToken(NodeId(ast.lhs(NodeId(u))))), tokSym(ast.mainToken(NodeId(u))), a->second.assign);
    if (auto t = paramOverrides.find(target); t != paramOverrides.end() && t->second.pending())
      err(DiagId::DigParamRule, a->second.assign).arg(symText(tokSym(ast.mainToken(NodeId(u))))).arg("parameter `" + target + "` is set by defparam both directly and through its alias (Verilog-AMS 3.4.7)");
    else
      paramOverrides[target] = a->second;
    a->second.used = true;
  }
  // The system parameters (Verilog-AMS 6.3.6) of an instance of a module: its `#(...)` or
  // the statements of the paramset that selected it, and its defparams.
  if (auto it = overrideSets.find(scope); it != overrideSets.end())
    systemAssigns(scope, items, it->second.named, it->second.scope, scopes[scope].path, true, &it->second.namedUsed);
  else if (instNode)
    systemAssigns(scope, items, {}, scope, scopes[scope].path, true, nullptr);
  registerDefparams(scope, items);
  // The module_parameter_port_list comes first: a port's range may use its parameters (12.1).
  for (uint32_t child : items)
    if (kind(child) == NodeKind::ParamPortList)
      for (uint32_t g : ast.list(NodeId(child)))
        if (kind(g) == NodeKind::ParamGroup) declareParams(scope, g, true);
  declarePorts(scope, moduleNode);
  elabModuleItems(scope, items, false);

  // Every port needs a direction (12.3.3).
  for (const PortInfo& p : modulePorts[scope])
    if (p.obj != kNone32 && !objects[p.obj].portDecl)
      errTok(DiagId::SemaPortMissingDirection, objects[p.obj].declTok).arg(symText(objects[p.obj].name)).label("listed as a port here");
  for (const PortInfo& p : modulePorts[scope])   // ... and so does every name of a port expression (12.3.3)
    if (p.exprNode && p.obj == kNone32) checkPortExpr(scope, p.exprNode);
  if (auto it = overrideSets.find(scope); it != overrideSets.end()) {
    OverrideSet& os = it->second;
    for (size_t i = 0; i < os.named.size(); ++i)
      if (!os.namedUsed[i])   // a system parameter (`.$mfactor(2)`, Verilog-AMS 6.3.6) is marked by systemAssigns
        err(DiagId::ElabUnknownParam, os.named[i].second).arg(symText(scopes[scope].moduleName)).arg(symText(os.named[i].first));
    if (os.nextOrdered < os.ordered.size())
      err(DiagId::DigWarning, os.ordered[os.nextOrdered])
          .arg("module `" + std::string(symText(scopes[scope].moduleName)) + "` has " + std::to_string(os.nextOrdered) + " parameter(s) to override; the extra value(s) are ignored");
  }
  instanceStack.pop_back();
  return scope;
}

void Elaborator::checkPortExpr(uint32_t scope, uint32_t n) {
  n = unwrap(n);
  switch (kind(n)) {
    case NodeKind::Ident: {
      uint32_t tok = ast.mainToken(NodeId(n));
      auto it = scopes[scope].names.find(tokSym(tok).v);
      if (it != scopes[scope].names.end() && it->second.kind == Entity::Object && !objects[it->second.id].portDecl)
        errTok(DiagId::SemaPortMissingDirection, tok).arg(tokText(tok)).label("in a port expression here");
      return;
    }
    case NodeKind::Index:
    case NodeKind::RangeSelect: {
      auto constant = [&](uint32_t e) {
        Value v;
        if (!constValue(scope, e, v, true)) err(DiagId::ConstNotConstant, e).arg("a select of a port expression").label("a constant expression is required here (IEEE 1364-2005 12.3.2)");
      };
      if (kind(n) == NodeKind::Index) constant(ast.rhs(NodeId(n)));
      else for (uint32_t k = 0; k < 2; ++k) constant(ast.extra[ast.rhs(NodeId(n)) + k]);
      checkPortExpr(scope, ast.lhs(NodeId(n)));
      return;
    }
    default:
      ast.forEachChild(NodeId(n), [&](NodeId c) { checkPortExpr(scope, c.v); });
  }
}

void Elaborator::portParts(uint32_t scope, uint32_t node, std::vector<PortPart>& out) {
  const uint32_t n = unwrap(node);
  if (kind(n) == NodeKind::Concat) {
    for (uint32_t c : ast.list(NodeId(n))) portParts(scope, c, out);
    return;
  }
  const bool select = kind(n) == NodeKind::Index || kind(n) == NodeKind::RangeSelect;
  const uint32_t base = select ? unwrap(ast.lhs(NodeId(n))) : n;
  if (kind(base) != NodeKind::Ident) return;
  auto it = scopes[scope].names.find(tokSym(ast.mainToken(NodeId(base))).v);
  if (it == scopes[scope].names.end() || it->second.kind != Entity::Object) return;
  const Decl& d = objects[it->second.id];
  PortPart p{it->second.id, 0, d.width};
  if (select) {
    int64_t at[2] = {0, 0};
    for (uint32_t k = 0; k < 2; ++k) {
      Value v;
      uint32_t e = kind(n) == NodeKind::Index ? ast.rhs(NodeId(n)) : ast.extra[ast.rhs(NodeId(n)) + k];
      int64_t i = 0;
      if (!constValue(scope, e, v, true) || v.isReal || !lv::toInt64(v.v, true, i) || (at[k] = d.range.offset(i)) < 0) return;
    }
    p.lo = static_cast<uint32_t>(std::min(at[0], at[1]));
    p.width = static_cast<uint32_t>(std::max(at[0], at[1])) - p.lo + 1;
  }
  out.push_back(p);
}

namespace {
constexpr std::string_view kSysNames[] = {"$mfactor", "$xposition", "$yposition", "$angle", "$hflip", "$vflip"};
}

int Elaborator::systemParamIndex(std::string_view name) {
  static constexpr std::string_view kNames[] = {"$mfactor", "$xposition", "$yposition", "$angle", "$hflip", "$vflip"};
  for (int k = 0; k < 6; ++k)
    if (name == kNames[k]) return k;
  return -1;
}

void Elaborator::systemAssigns(uint32_t scope, std::span<const uint32_t> items, const std::vector<std::pair<Symbol, uint32_t>>& named, uint32_t valueScope, const std::string& path,
                               bool defparams, std::vector<uint8_t>* used) {
  // The aliases of system parameters the target declares: alias -> which.
  std::vector<std::pair<Symbol, int>> aliases;
  for (uint32_t child : items) {
    uint32_t u = unwrap(child);
    if (kind(u) != NodeKind::AliasParam) continue;
    NodeId t(ast.lhs(NodeId(u)));
    if (kind(t.v) != NodeKind::Call || tokKind(ast.mainToken(t)) != TK::SystemIdentifier || !ast.list(t).empty()) continue;
    if (int w = systemParamIndex(tokText(ast.mainToken(t))); w >= 0) aliases.emplace_back(tokSym(ast.mainToken(NodeId(u))), w);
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
        err(DiagId::DigParamRule, node).arg(tokText(tok)).arg("`" + std::string(tokText(tok)) + "` is not a system parameter of an instance (Verilog-AMS 6.3.6, Table 9-29)");
      }
      continue;
    }
    if (used) (*used)[i] = 1;
    if (!names[w].empty() && names[w] != tokText(tok))
      err(DiagId::DigParamRule, node).arg(tokText(tok)).arg("system parameter `" + std::string(kSysNames[w]) + "` is overridden both directly and through its alias (Verilog-AMS 3.4.7)");
    names[w] = std::string(tokText(tok));
    if (ast.lhs(NodeId(node)) == 0) continue;   // `.$angle()`: the inherited value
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
          err(DiagId::DigParamRule, d->second.assign).arg(sp).arg("system parameter `" + std::string(kSysNames[w]) + "` is set by defparam both directly and through its alias (Verilog-AMS 3.4.7)");
        else if (!names[w].empty() && names[w] != sp)
          err(DiagId::DigParamRule, d->second.assign).arg(sp).arg("system parameter `" + std::string(kSysNames[w]) + "` is overridden both by the instance (as `" + names[w] + "`) and by a defparam (as `" + sp + "`) (Verilog-AMS 3.4.7)");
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
  if (tokKind(comps[0].tok) == TokenKind::SystemIdentifier)   // `$root.top....` (A.9.3): from the root
    return comps.size() < 3 || path.find('.') == std::string::npos ? std::string() : path.substr(path.find('.') + 1);
  // 12.5: the first component is looked up from this scope upward: a name declared in a
  // scope (a generate block, an instance) or the name of a scope on the way up; failing
  // that, a top-level module. Otherwise the path leads down from this scope.
  Symbol first = tokSym(comps[0].tok);
  Symbol firstIndexed = strings.intern(path.substr(0, path.find('.')));
  std::string base = scopes[scope].path;
  bool found = false;
  for (uint32_t s = scope; s != kNone32 && s != 0 && !found; s = scopes[s].parent) {
    if (itemInstances.count((uint64_t(s) << 32) | first.v) || (s != scope && (scopes[s].names.count(first.v) || scopes[s].names.count(firstIndexed.v)))) {
      base = scopes[s].path;
      found = true;
    } else if (s == scope && scopes[s].names.count(first.v) && scopes[s].names.at(first.v).kind == Entity::Scope) {
      found = true;   // a scope declared here (an instance, a generate block): the path leads down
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
  // The instances of the scope are names of it before they are elaborated: a defparam finds them
  // first, not what the scopes around it call the same (12.5, 12.7).
  auto instances = [&](auto&& self, std::span<const uint32_t> list) -> void {
    for (uint32_t child : list) {
      uint32_t n = unwrap(child);
      if (kind(n) == NodeKind::GenerateRegion) self(self, ast.list(NodeId(n)));
      if (kind(n) != NodeKind::Instance) continue;
      uint32_t body = ast.rhs(NodeId(n));
      auto name = [&](uint32_t b) {
        if (kind(b) == NodeKind::InstanceBody && tokKind(ast.mainToken(NodeId(b))) == TokenKind::Identifier) itemInstances[(uint64_t(scope) << 32) | tokSym(ast.mainToken(NodeId(b))).v] = 1;
      };
      if (kind(body) == NodeKind::InstanceBodies)
        for (uint32_t b : ast.list(NodeId(body))) name(b);
      else name(body);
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
        err(DiagId::DigParamRule, target).arg(path).arg("a defparam in a generate block or an array of instances cannot change a parameter outside that generate block instance or array element (IEEE 1364-2005 12.2.1)");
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

// The port list of the header: `module m(a, b)` or `module m(input a, output reg b)`.
void Elaborator::declarePorts(uint32_t scope, uint32_t moduleNode) {
  std::vector<PortInfo>& ports = modulePorts[scope];
  std::span<const uint32_t> children = ast.list(NodeId(moduleNode));
  uint32_t portList = 0;
  for (size_t i = 0; i < children.size() && i < 2; ++i)
    if (kind(children[i]) == NodeKind::PortList) portList = children[i];
  if (portList == 0) return;
  auto placeholder = [&](uint32_t tok) -> uint32_t {
    Symbol name = tokSym(tok);
    if (auto it = scopes[scope].names.find(name.v); it != scopes[scope].names.end() && it->second.kind == Entity::Object) return it->second.id;
    Decl o;
    o.name = name;
    o.scope = scope;
    o.kind = ObjKind::Net;
    o.net = NetType::Wire;
    o.isPort = true;
    o.declTok = tok;
    uint32_t id = static_cast<uint32_t>(objects.size());
    objects.push_back(o);
    scopes[scope].names.emplace(name.v, Entity{Entity::Object, id});
    return id;
  };
  // Names inside a port expression (`.p(a[3:0])`, `{a, b}`) are ports in the sense that they
  // get a direction declaration in the body.
  auto namesIn = [&](auto&& self, uint32_t n) -> void {
    n = unwrap(n);
    if (kind(n) == NodeKind::Ident) {
      placeholder(ast.mainToken(NodeId(n)));
      return;
    }
    if (kind(n) == NodeKind::Index || kind(n) == NodeKind::RangeSelect) {   // the index is a constant expression, not a port
      self(self, ast.lhs(NodeId(n)));
      return;
    }
    ast.forEachChild(NodeId(n), [&](NodeId c) { self(self, c.v); });
  };
  for (uint32_t p : ast.list(NodeId(portList))) {
    switch (kind(p)) {
      case NodeKind::Ident: {
        uint32_t tok = ast.mainToken(NodeId(p));
        // 12.3.2: an implicit port may name the same net twice (`module m(a, a)`).
        ports.push_back(PortInfo{tokSym(tok), placeholder(tok), 0, p});
        break;
      }
      case NodeKind::PortDecl: {
        size_t before = objects.size();
        declareData(scope, p, true);
        for (uint32_t c : ast.list(NodeId(p)))
          if (kind(c) == NodeKind::Ident || kind(c) == NodeKind::Declarator) {
            Symbol name = tokSym(ast.mainToken(NodeId(c)));
            auto it = scopes[scope].names.find(name.v);
            if (it != scopes[scope].names.end() && it->second.kind == Entity::Object) ports.push_back(PortInfo{name, it->second.id, 0, c});
          }
        (void)before;
        break;
      }
      case NodeKind::NamedPort: {
        for (const PortInfo& q : ports)
          if (q.name == tokSym(ast.mainToken(NodeId(p))))
            errTok(DiagId::DigPortRule, ast.mainToken(NodeId(p))).arg(tokText(ast.mainToken(NodeId(p)))).arg("the port name is defined twice (IEEE 1364-2005 12.3.2)");
        uint32_t e = ast.lhs(NodeId(p));
        if (e) namesIn(namesIn, e);
        ports.push_back(PortInfo{tokSym(ast.mainToken(NodeId(p))), kNone32, e, p});
        break;
      }
      case NodeKind::EmptyArg:
        ports.push_back(PortInfo{Symbol(0), kNone32, 0, p});
        break;
      case NodeKind::Error:
        break;
      default:   // a port expression without a name: a select or a concatenation
        namesIn(namesIn, p);
        ports.push_back(PortInfo{Symbol(0), kNone32, p, p});
        break;
    }
  }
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
    case NodeKind::Defparam:   // registered when the scope was opened
      break;
    case NodeKind::ParamPortList:   // declared before the ports (instantiateModule)
      break;
    case NodeKind::ParamGroup:
      if ((inGenerate || scopes[scope].kind == ScopeKind::GenBlock) && tokKind(ast.mainToken(NodeId(node))) == TK::KwParameter) {
        err(DiagId::DigGenerateRule, node).arg("a parameter cannot be declared in a generate region or block; a localparam can (IEEE 1364-2005 12.4, A.1.4)");
        break;
      }
      declareParams(scope, node, false);
      break;
    case NodeKind::PortDecl:
      if (inGenerate || scopes[scope].kind != ScopeKind::Module) {
        err(DiagId::DigPortRule, node).arg(tokText(ast.mainToken(NodeId(node)))).arg("a port declaration cannot appear inside a generate construct (IEEE 1364-2005 12.4)");
        break;
      }
      declareData(scope, node);
      break;
    case NodeKind::WireDecl:
    case NodeKind::VarDecl:
    case NodeKind::EventDecl:
      declareData(scope, node);
      break;
    case NodeKind::GenvarDecl:
      for (uint32_t g : ast.list(NodeId(node))) {
        uint32_t id = static_cast<uint32_t>(genvarVals.size());
        genvarVals.push_back(0);
        genvarLive.push_back(0);
        declare(scope, tokSym(ast.mainToken(NodeId(g))), Entity{Entity::Genvar, id}, ast.mainToken(NodeId(g)), "genvar");
      }
      break;
    case NodeKind::FunctionDecl:
      declareRoutine(scope, node, RoutineKind::Function);
      break;
    case NodeKind::TaskDecl:
      declareRoutine(scope, node, RoutineKind::Task);
      break;
    case NodeKind::Instance:
      elabInstance(scope, node);
      break;
    case NodeKind::GenerateRegion:
      if (inGenerate) {
        err(DiagId::DigGenerateRule, node).arg("a generate region cannot be inside another generate region (IEEE 1364-2005 12.4)");
        break;
      }
      registerDefparams(scope, ast.list(NodeId(node)));
      elabModuleItems(scope, ast.list(NodeId(node)), true);
      break;
    case NodeKind::GenBlock:
      if (scopes[scope].kind == ScopeKind::GenBlock) {
        err(DiagId::DigGenerateRule, node).arg("a begin-end block is not a module item: inside a generate block it needs an `if`, `case` or `for` (IEEE 1364-2005 12.4, A.4.2)");
        break;
      }
      elabGenerate(scope, node);
      break;
    case NodeKind::GenFor:
    case NodeKind::GenIf:
    case NodeKind::GenCase:
      elabGenerate(scope, node);
      break;
    case NodeKind::InitialBlock:
      predeclareBlocks(scope, ast.lhs(NodeId(node)));
      addItem(Item::Process, scope, node);
      break;
    case NodeKind::AlwaysBlock:
      predeclareBlocks(scope, ast.rhs(NodeId(node)));
      addItem(Item::Process, scope, node);
      break;
    case NodeKind::ContinuousAssign:
    case NodeKind::AssignGroup:
      addItem(Item::Assign, scope, node);
      break;
    case NodeKind::GateInst:
      addItem(Item::Gate, scope, node);
      break;
    case NodeKind::NetDecl:   // Verilog-AMS: nets of a discipline
      declareData(scope, node);
      break;
    case NodeKind::AliasParam:   // Verilog-AMS 3.4.7: read where an instance or a defparam overrides through it
      break;
    case NodeKind::BranchDecl:
    case NodeKind::BranchArray: {   // `branch (p, n) b[0:1];`: the name of the whole array
      uint32_t id = static_cast<uint32_t>(design.branches.size());
      if (kind(node) == NodeKind::BranchArray) node = ast.lhs(NodeId(node));
      design.branches.push_back(Branch{tokSym(ast.mainToken(NodeId(node))), scope, node});
      declare(scope, design.branches.back().name, Entity{Entity::Branch, id}, ast.mainToken(NodeId(node)), "branch");
      break;
    }
    case NodeKind::AnalogBlock:
      addItem(Item::Analog, scope, node);
      break;
    case NodeKind::SpecifyBlock:
      for (uint32_t s : ast.list(NodeId(node)))
        if (kind(unwrap(s)) == NodeKind::ParamGroup) declareParams(scope, unwrap(s), false);
      addItem(Item::Specify, scope, node);
      break;
    default:   // kept for a consumer, which reports what it cannot handle
      addItem(Item::Other, scope, node);
      break;
  }
}

// ---- data declarations ---------------------------------------------------------------------------------
bool Elaborator::evalRange(uint32_t scope, uint32_t rangeNode, Dim& out) {
  int64_t l = 0, r = 0;
  bool ok = constInt(scope, ast.lhs(NodeId(rangeNode)), l, "a range bound");
  ok = constInt(scope, ast.rhs(NodeId(rangeNode)), r, "a range bound") && ok;
  if (!ok) return false;
  if ((l > r ? (I128)l - r : (I128)r - l) >= (1ll << 26)) {
    err(DiagId::DigBadRange, rangeNode).arg("the bounds " + std::to_string(l) + " and " + std::to_string(r) + " are outside what this simulator supports");
    return false;
  }
  out = Dim{l, r};
  return true;
}

// The range of a declaration: no specify parameter in it (4.10.3).
bool Elaborator::evalDeclRange(uint32_t scope, uint32_t rangeNode, Dim& out) {
  bool saved = rangeContext;
  rangeContext = true;
  bool ok = evalRange(scope, rangeNode, out);
  rangeContext = saved;
  return ok;
}

std::string_view Elaborator::firstDeclared(uint32_t decl) const {
  for (uint32_t c : ast.list(NodeId(decl)))
    if (kind(c) == NodeKind::Ident || kind(c) == NodeKind::Declarator) return tokText(ast.mainToken(NodeId(c)));
  return tokText(ast.mainToken(NodeId(decl)));
}

// `default_trireg_strength (Annex D.2): its scale in thirds, small, medium, large.
void Elaborator::defaultCharge(Decl& d) const {
  const Scope& m = scopes[scopes[d.scope].module == kNone32 ? d.scope : scopes[d.scope].module];
  if (d.kind == ObjKind::Net && d.net == NetType::Trireg && !d.chargeStrength && m.triregStrength >= 0) d.chargeStrength = m.triregStrength <= 83 ? 1 : m.triregStrength <= 166 ? 2 : 4;
}

void Elaborator::declareData(uint32_t scope, uint32_t node, bool ansiPort) {
  NodeKind k = kind(node);
  TK main = tokKind(ast.mainToken(NodeId(node)));
  Decl proto;
  proto.scope = scope;
  proto.node = node;
  bool typeGiven = false, portDecl = k == NodeKind::PortDecl;
  if (portDecl) {
    proto.dir = main == TK::KwInput ? PortDir::Input : main == TK::KwOutput ? PortDir::Output : PortDir::Inout;
    proto.kind = ObjKind::Net;
    proto.net = NetType::Wire;
  } else if (k == NodeKind::WireDecl) {
    typeGiven = true;
    if (main == TK::KwReg) {
      proto.kind = ObjKind::Var;
      proto.var = VarType::Reg;
    } else {
      proto.kind = ObjKind::Net;
      proto.net = netTypeOf(main);
    }
  } else if (k == NodeKind::VarDecl) {
    typeGiven = true;
    setVarType(proto, main);
  } else if (k == NodeKind::NetDecl) {   // Verilog-AMS: `electrical a, b;`
    typeGiven = true;
    proto.kind = ObjKind::Net;
    proto.net = NetType::Wire;
    if (main != TK::KwGround) proto.discipline = tokSym(ast.mainToken(NodeId(node)));   // `ground [discipline] g;`: the Modifier names it
  } else {
    typeGiven = true;
    proto.kind = ObjKind::Event;
  }
  uint32_t strengthNode = 0, vectoredNode = 0;
  bool rangeGiven = false, anyInit = false;
  // Names declared here may not appear in the declaration's own ranges (they are not
  // constants, and in a function or task a port shadows what is outside it).
  std::vector<Symbol> declaring;
  for (uint32_t c : ast.list(NodeId(node)))
    if (kind(c) == NodeKind::Ident || kind(c) == NodeKind::Declarator) declaring.push_back(tokSym(ast.mainToken(NodeId(c))));
  auto rangeUsesDeclared = [&](uint32_t rangeNode) {
    if (scopes[scope].routine == kNone32) return false;
    bool found = false;
    std::vector<uint32_t> stack{rangeNode};
    while (!stack.empty() && !found) {
      uint32_t n = stack.back();
      stack.pop_back();
      if (kind(n) == NodeKind::Ident && std::find(declaring.begin(), declaring.end(), tokSym(ast.mainToken(NodeId(n)))) != declaring.end()) found = true;
      ast.forEachChild(NodeId(n), [&](NodeId ch) { stack.push_back(ch.v); });
    }
    if (found) err(DiagId::ConstNotConstant, rangeNode).arg("the range").label("it names what is being declared: a constant expression is required here");
    return found;
  };
  for (uint32_t c : ast.list(NodeId(node))) {
    switch (kind(c)) {
      case NodeKind::Modifier: {
        TK m = tokKind(ast.mainToken(NodeId(c)));
        if (m == TK::KwSigned) proto.isSigned = true;
        else if (m == TK::KwUnsigned) proto.isSigned = false;
        else if (m == TK::KwVectored || m == TK::KwScalared) {
          vectoredNode = c;
          if (main == TK::KwReg)
            err(DiagId::DigDeclRule, c).arg("reg").arg("vectored and scalared belong to a net declaration (IEEE 1364-2005 4.3.2, A.2.1.3)");
        } else if (m == TK::KwReg || m == TK::KwInteger || m == TK::KwTime || m == TK::KwReal || m == TK::KwRealtime) {
          if (portDecl && proto.dir != PortDir::Output && scopes[scope].routine == kNone32)
            err(DiagId::DigPortRule, c).arg(firstDeclared(node)).arg("an input or inout port is a net: only an output port can be declared `" + std::string(tokText(ast.mainToken(NodeId(c)))) + "` (IEEE 1364-2005 12.3.3, A.2.1.2)");
          bool sgn = proto.isSigned;
          setVarType(proto, m);
          if (m == TK::KwReg) proto.isSigned = sgn;
          typeGiven = true;
        } else if (netTypeOf(m) != NetType::None) {
          proto.kind = ObjKind::Net;
          proto.net = netTypeOf(m);
          typeGiven = true;
        } else if (m == TK::Identifier) {   // Verilog-AMS: `inout electrical p`, `reg logic r` name the discipline
          if (k != NodeKind::WireDecl) {
            proto.kind = ObjKind::Net;
            proto.net = NetType::Wire;
          }
          proto.discipline = tokSym(ast.mainToken(NodeId(c)));
          typeGiven = true;
        } else {
          err(DiagId::DigUnsupported, c).arg("the qualifier `" + std::string(tokText(ast.mainToken(NodeId(c)))) + "` on a declaration");
        }
        break;
      }
      case NodeKind::Range:
        if (proto.kind == ObjKind::Real || (proto.kind == ObjKind::Var && proto.var != VarType::Reg)) {
          err(DiagId::DigDeclRule, c).arg(tokText(ast.mainToken(NodeId(node)))).arg("an integer, time or real variable takes no vector range (IEEE 1364-2005 4.2.2, 4.8)");
          break;
        }
        if (rangeUsesDeclared(c)) break;
        if (evalDeclRange(scope, c, proto.range)) {
          proto.hasRange = true;
          proto.width = proto.range.size();
          rangeGiven = true;
        }
        break;
      case NodeKind::Strength: {
        strengthNode = c;
        TK s = tokKind(ast.lhs(NodeId(c)));
        if (s == TK::KwSmall) proto.chargeStrength = 1;
        else if (s == TK::KwMedium) proto.chargeStrength = 2;
        else if (s == TK::KwLarge) proto.chargeStrength = 4;
        if (proto.chargeStrength) {
          if (proto.net != NetType::Trireg) err(DiagId::DigDeclRule, c).arg(tokText(ast.mainToken(NodeId(node)))).arg("a charge strength belongs to a trireg net only (IEEE 1364-2005 4.4.1)");
        } else {
          checkDriveStrength(c, false);
        }
        break;
      }
      case NodeKind::Delay:
        if (main == TK::KwReg) err(DiagId::DigDeclRule, c).arg("reg").arg("a delay belongs to a net declaration (IEEE 1364-2005 6.1.3, A.2.1.3)");
        proto.delayNode = c;
        proto.delayScope = scope;
        break;
      case NodeKind::Ident:
      case NodeKind::Declarator: {
        if (k == NodeKind::NetDecl && kind(c) == NodeKind::Declarator && ast.list(NodeId(c)).size() == 2 && kind(ast.list(NodeId(c))[0]) == NodeKind::Member) break;   // Verilog-AMS `electrical inst.net = v;`: out of context (src/hier)
        Decl o = proto;
        defaultCharge(o);
        uint32_t init = 0;
        if (kind(c) == NodeKind::Declarator)
          for (uint32_t d : ast.list(NodeId(c))) {
            if (kind(d) == NodeKind::Range) {
              Dim dim;
              if (evalDeclRange(scope, d, dim)) {
                o.dims.push_back(dim);
                if (uint64_t(o.count) * dim.size() > (1u << 26)) {
                  err(DiagId::DigBadRange, d).arg("the array has more than 2**26 elements");
                  o.count = 1;
                  o.dims.clear();
                  break;
                }
                o.count *= dim.size();
              }
            } else {
              init = d;
              anyInit = true;
            }
          }
        (void)rangeGiven;
        ScopeKind in = scopes[scope].kind;
        if (init && (scopes[scope].routine != kNone32 || in == ScopeKind::Block || in == ScopeKind::Fork)) {
          err(DiagId::DigDeclRule, c).arg(tokText(ast.mainToken(NodeId(c)))).arg("a variable of a task, a function or a block has no declaration assignment (IEEE 1364-2005 6.2.1, A.2.8)");
          break;
        }
        uint32_t nameTok = ast.mainToken(NodeId(c));
        if (k == NodeKind::NetDecl && main == TK::KwGround) {   // Verilog-AMS `ground g;` of a net declared with its discipline (3.6.4)
          auto prev = scopes[scope].names.find(tokSym(nameTok).v);
          if (prev != scopes[scope].names.end() && prev->second.kind == Entity::Object && objects[prev->second.id].kind == ObjKind::Net) break;
        }
        uint32_t id = declareObject(scope, nameTok, o, typeGiven, portDecl, ansiPort);
        if (id == kNone32 || init == 0) break;
        if (k == NodeKind::NetDecl) break;   // Verilog-AMS: a nodeset (3.6.3.2), read by sema; no continuous assignment
        Decl& obj = objects[id];
        if (!obj.dims.empty() && elabOptions.analogMath && obj.kind != ObjKind::Net && (kind(init) == NodeKind::AssignPattern || kind(init) == NodeKind::PatternRepeat)) {
          obj.initialised = true;   // Verilog-AMS 3.2: element by element (Sim::bindItem)
          addItem(Item::VarInit, scope, c, id, strengthNode);
          break;
        }
        if (!obj.dims.empty()) {
          err(DiagId::DigDeclRule, c).arg(tokText(nameTok)).arg("an array cannot have a declaration assignment (IEEE 1364-2005 4.9, 6.2.1)");
          break;
        }
        obj.initialised = true;
        // A net: a continuous assignment (6.1.1). A variable: assigned as by an initial
        // construct (6.2.1), with a constant expression.
        if (obj.kind != ObjKind::Net) {
          Value cv;
          if (!(obj.kind == ObjKind::Var && obj.var == VarType::String) && !constValue(scope, init, cv, true)) {   // (a string's may read others: the examples of Verilog-AMS 3.3)
            err(DiagId::ConstNotConstant, init).arg("the declaration assignment of a variable").label("a constant expression is required here (IEEE 1364-2005 6.2.1)");
            break;
          }
        }
        addItem(obj.kind == ObjKind::Net ? Item::NetInit : Item::VarInit, scope, c, id, strengthNode);
        break;
      }
      default:
        break;
    }
  }
  // A drive strength comes with a declaration assignment (4.4.2, 6.1.2); vectored and
  // scalared with a range (4.3.2).
  if (strengthNode && !anyInit && proto.chargeStrength == 0 && k == NodeKind::WireDecl)
    err(DiagId::DigDeclRule, strengthNode).arg(tokText(ast.mainToken(NodeId(node)))).arg("a drive strength is given only with a declaration assignment (IEEE 1364-2005 6.1.2)");
  if (vectoredNode && !rangeGiven)
    err(DiagId::DigDeclRule, vectoredNode).arg(tokText(ast.mainToken(NodeId(vectoredNode)))).arg("vectored and scalared need a range (IEEE 1364-2005 4.3.2)");
}

// Declares one name, or completes a port that has only its direction or only its type so
// far (12.3.3: `output q; reg q;`).
uint32_t Elaborator::declareObject(uint32_t scope, uint32_t nameTok, Decl proto, bool typeGiven, bool portDecl, bool ansiPort) {
  uint32_t id = declareName(scope, nameTok, std::move(proto), typeGiven, portDecl, ansiPort);
  // Both halves of `input a; reg a;` are known, in either order. Verilog-AMS declares the digital side
  // of a bidirectional connect module so (LRM 7.6).
  if (id != kNone32 && !ansiPort && !elabOptions.analogMath && scopes[scope].kind == ScopeKind::Module) {
    const Decl& o = objects[id];
    if (o.portDecl && (o.dir == PortDir::Input || o.dir == PortDir::Inout) && (o.kind == ObjKind::Var || o.kind == ObjKind::Real))
      errTok(DiagId::DigPortRule, nameTok).arg(symText(o.name)).arg("an input or inout port is a net: only an output port can be a variable (IEEE 1364-2005 12.3.3)");
  }
  return id;
}

uint32_t Elaborator::declareName(uint32_t scope, uint32_t nameTok, Decl proto, bool typeGiven, bool portDecl, bool ansiPort) {
  Symbol name = tokSym(nameTok);
  proto.name = name;
  proto.declTok = nameTok;
  Scope& sc = scopes[scope];
  if (sc.routine != kNone32 && sc.automatic) {
    proto.isAuto = true;
    proto.routine = sc.routine;
  }
  auto it = sc.names.find(name.v);
  if (it != sc.names.end()) {
    if (it->second.kind != Entity::Object) {
      errTok(DiagId::SemaRedefinition, nameTok).arg("name").arg(symText(name)).label("already declared in this scope");
      return kNone32;
    }
    Decl& o = objects[it->second.id];
    bool routinePort = sc.kind == ScopeKind::Function || sc.kind == ScopeKind::Task;
    if (portDecl && (o.isPort || routinePort) && !o.portDecl) {
      // The direction of a port that is in the port list (or was declared by its type first).
      // A range that only the direction or only the discipline has is taken for both (VA0640, src/sema/port_ranges.cpp).
      o.dir = proto.dir;
      o.portDecl = true;
      o.isPort = true;
      bool fixed = o.typeDecl && (o.kind == ObjKind::Real || (o.kind == ObjKind::Var && o.var != VarType::Reg));
      if (o.typeDecl && !routinePort && ((o.hasRange != proto.hasRange && !fixed && !o.discipline.valid()) || (fixed && proto.hasRange)))
        errTok(DiagId::DigPortRule, nameTok).arg(symText(name)).arg("the port declaration differs from its net or variable declaration's range (IEEE 1364-2005 12.3.3)");
      if (proto.hasRange || !o.typeDecl) {
        if (o.typeDecl && o.hasRange && (o.range.left != proto.range.left || o.range.right != proto.range.right))
          errTok(DiagId::DigPortRule, nameTok).arg(symText(name)).arg("the range of the port declaration differs from the range of its net or variable declaration (IEEE 1364-2005 12.3.3)");
        if (!o.typeDecl || proto.hasRange) {
          o.range = proto.range;
          o.hasRange = proto.hasRange;
          o.width = proto.width;
        }
      }
      o.isSigned = o.isSigned || proto.isSigned;
      if (typeGiven) {
        if (o.typeDecl) {
          errTok(DiagId::DigPortRule, nameTok).arg(symText(name)).arg("the port already has a net or variable type (IEEE 1364-2005 12.3.3)");
        } else {
          o.kind = proto.kind, o.net = proto.net, o.var = proto.var, o.typeDecl = true;
          if (proto.discipline.valid() && symText(proto.discipline) != "wreal") o.discipline = proto.discipline;   // `inout electrical a;` (`input wreal a;`: a net type)
          if (proto.kind == ObjKind::Real || proto.var != VarType::Reg) o.range = proto.range, o.width = proto.width, o.isSigned = proto.isSigned;
        }
      }
      return it->second.id;
    }
    if (!portDecl && typeGiven && o.isPort && !o.typeDecl) {
      // The net or variable type of a port.
      bool fixedType = proto.kind == ObjKind::Real || (proto.kind == ObjKind::Var && proto.var != VarType::Reg);
      if (o.portDecl && ((o.hasRange && proto.hasRange && (o.range.left != proto.range.left || o.range.right != proto.range.right)) ||
                         (o.hasRange != proto.hasRange && !fixedType && !proto.discipline.valid()) || (fixedType && o.hasRange)))
        errTok(DiagId::DigPortRule, nameTok).arg(symText(name)).arg("the net or variable declaration differs from its port declaration's range (IEEE 1364-2005 12.3.3)");
      o.kind = proto.kind, o.net = proto.net, o.var = proto.var, o.typeDecl = true;
      if (proto.hasRange || fixedType) o.range = proto.range, o.hasRange = proto.hasRange, o.width = proto.width;
      o.isSigned = o.isSigned || proto.isSigned;
      o.dims = proto.dims, o.count = proto.count;
      o.node = proto.node;
      o.chargeStrength = proto.chargeStrength;
      defaultCharge(o);
      o.delayNode = proto.delayNode, o.delayScope = proto.delayScope;
      if (proto.discipline.valid()) o.discipline = proto.discipline;   // `inout a; electrical a;`
      const bool analogArgument = sc.routine != kNone32 && routines[sc.routine].analog;   // Verilog-AMS 4.7.2.3: an array argument
      if (!proto.dims.empty() && !analogArgument) errTok(DiagId::DigPortRule, nameTok).arg(symText(name)).arg("a port cannot be an array (IEEE 1364-2005 12.3.3)");
      return it->second.id;
    }
    // `wire [1:0] c; ddiscrete [1:0] c;`: a net's type and its discipline in two declarations (LRM 3.6.3).
    if (!portDecl && o.kind == ObjKind::Net && proto.kind == ObjKind::Net && !o.implicit && o.discipline.valid() != proto.discipline.valid() && proto.dims.empty() && o.hasRange == proto.hasRange &&
        o.range.left == proto.range.left && o.range.right == proto.range.right) {
      if (proto.discipline.valid()) o.discipline = proto.discipline;
      else o.net = proto.net, o.chargeStrength = proto.chargeStrength, o.delayNode = proto.delayNode, o.delayScope = proto.delayScope;
      o.isSigned = o.isSigned || proto.isSigned;
      return it->second.id;
    }
    if (o.implicit) {
      errTok(DiagId::DigDeclRule, nameTok).arg(symText(name)).arg("the name was already used as an implicitly declared net (IEEE 1364-2005 4.5)");
      return kNone32;
    }
    auto b = errTok(DiagId::SemaRedefinition, nameTok);
    b.arg(o.isPort ? "port" : "name").arg(symText(name)).label("already declared in this scope").secondary(DiagSpan::token(o.declTok), "previous declaration");
    return kNone32;
  }
  if (portDecl && !ansiPort && sc.kind == ScopeKind::Module) {
    errTok(DiagId::SemaNotAPort, nameTok).arg(symText(name)).arg(symText(sc.moduleName)).label("not in the port list");
    proto.dir = PortDir::None;
    portDecl = false;
  }
  proto.portDecl = portDecl;
  proto.isPort = portDecl;
  proto.typeDecl = typeGiven || ansiPort;
  uint32_t id = static_cast<uint32_t>(objects.size());
  if (proto.isAuto) routines[proto.routine].autoObjects.push_back(id);   // gets a slot in every activation's frame
  objects.push_back(std::move(proto));
  scopes[scope].names.emplace(name.v, Entity{Entity::Object, id});
  return id;
}


// ---- parameters (4.10, 12.2) -----------------------------------------------------------------------------
void Elaborator::declareParams(uint32_t scope, uint32_t group, bool inPortList) {
  TK kw = tokKind(ast.mainToken(NodeId(group)));
  bool isLocal = kw == TK::KwLocalparam, spec = kw == TK::KwSpecparam;
  if (spec && scopes[scope].kind == ScopeKind::GenBlock)
    err(DiagId::DigNotAllowed, group).arg("a specparam").arg("in a generate block (IEEE 1364-2005 12.4)");
  // With a module_parameter_port_list, a `parameter` of the body is a local parameter
  // (4.10.1).
  if (!inPortList && !isLocal && !spec && scopes[scope].kind == ScopeKind::Module) {
    for (uint32_t c : ast.list(NodeId(scopes[scope].defNode)))
      if (kind(c) == NodeKind::ParamPortList && !ast.list(NodeId(c)).empty()) isLocal = true;
  }
  TK type = TK::Eof;
  bool isSigned = false, hasRange = false;
  Dim range;
  for (uint32_t c : ast.list(NodeId(group))) {
    if (kind(c) == NodeKind::Modifier) {
      TK m = tokKind(ast.mainToken(NodeId(c)));
      if (m == TK::KwSigned) isSigned = true;
      else if (m != TK::KwUnsigned) type = m;
    } else if (kind(c) == NodeKind::Range) {
      hasRange = evalDeclRange(scope, c, range);
    }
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
    uint32_t valueNode = ast.lhs(NodeId(c)), valueScope = scope;
    if (overridable) {
      if (auto it = overrideSets.find(scope); it != overrideSets.end()) {
        OverrideSet& os = it->second;
        if (os.nextOrdered < os.ordered.size()) valueNode = os.ordered[os.nextOrdered], valueScope = os.scope, p.source = Param::Ordered;
        ++os.nextOrdered;
        for (size_t i = 0; i < os.named.size(); ++i)
          if (os.named[i].first == p.name) {
            os.namedUsed[i] = 1;
            uint32_t v = ast.lhs(NodeId(os.named[i].second));
            if (v != 0) valueNode = v, valueScope = os.scope, p.source = Param::Named;   // `.P()` keeps the default
          }
      }
    }
    std::string full;   // only a defparam names it
    if (!presetDefparams.empty() || !paramOverrides.empty()) full = scopes[scope].path + "." + std::string(symText(p.name));
    const PresetDefparam* preset = nullptr;
    auto known = paramOverrides.find(full);
    if (known != paramOverrides.end() && !known->second.pending()) known = paramOverrides.end();
    if (auto pr = presetDefparams.find(full); overridable && pr != presetDefparams.end() &&
                                              (known == paramOverrides.end() || laterInText(pr->second.assign, known->second.assign))) {
      preset = &pr->second;
      if (known != paramOverrides.end()) known->second.used = true;
      valueNode = ast.rhs(NodeId(preset->assign));
      valueScope = kNone32;   // the defparam's scope, once it exists (presetScopes)
      p.source = Param::Defparam;
      p.presetDefparam = true;
      presetScopes.push_back({static_cast<uint32_t>(params.size()), preset->scopePath});
    } else if (known != paramOverrides.end()) {
      if (isLocal || spec) {
        err(DiagId::DigParamRule, known->second.assign).arg(symText(p.name)).arg(std::string("a ") + (isLocal ? "localparam" : "specparam") + " cannot be overridden (IEEE 1364-2005 4.10.2)");
      } else {
        valueNode = ast.rhs(NodeId(known->second.assign));
        valueScope = known->second.scope;
        p.source = Param::Defparam;
      }
      known->second.used = true;
    }
    if (overridable == false && isLocal) {
      if (auto it = overrideSets.find(scope); it != overrideSets.end())
        for (size_t i = 0; i < it->second.named.size(); ++i)
          if (it->second.named[i].first == p.name) {
            it->second.namedUsed[i] = 1;
            err(DiagId::DigParamRule, it->second.named[i].second).arg(symText(p.name)).arg("a localparam cannot be overridden (IEEE 1364-2005 4.10.2)");
          }
    }
    Value v;
    bool ok = true, valueSigned = false, valueString = false;
    if (preset) {
      v = preset->value;
      valueSigned = preset->isSigned;
      valueString = preset->isString;
      p.fromSimulator = preset->fromSimulator;
    } else if (kind(unwrap(valueNode)) == NodeKind::Delay) {   // PATHPULSE$ = (reject, error): not a value
      v.v = LogicVec(32, 0);
    } else if (kind(unwrap(valueNode)) == NodeKind::AssignPattern || kind(unwrap(valueNode)) == NodeKind::PatternRepeat) {
      // An array parameter of an analog module (LRM 3.4.4): its elements are the analog
      // front end's (the flattener copies the pattern); here it has no single value.
      v.isReal = type == TK::KwReal || type == TK::KwRealtime;
      v.v = LogicVec(32, 0);
    } else if (asksSimulator(valueScope, valueNode)) {
      p.fromSimulator = true;
      v.isReal = type != TK::KwString;
      v.v = LogicVec(32, 0);
      valueString = type == TK::KwString;
    } else {
      bool savedCtx = paramContext;
      paramContext = !spec;   // a parameter's value cannot use a specparam (4.10.3)
      // A parameter with a range or an integer type sizes its value like an assignment
      // to it (4.10.1, 5.4.1); one without takes the size of its value.
      uint32_t ctx = type == TK::KwInteger ? 32 : type == TK::KwTime ? 64 : (hasRange && type != TK::KwReal && type != TK::KwRealtime) ? range.size() : 0;
      ok = constValue(valueScope, valueNode, v, false, &valueSigned, &valueString, ctx);   // the sign and string-ness of the final value (4.10.1)
      paramContext = savedCtx;
    }
    if (!ok) v = Value{LogicVec::filled(32, Bit::X), 0.0, false};
    if (type == TK::KwReal || type == TK::KwRealtime) {
      p.isReal = true;
      p.real = v.isReal ? v.r : lv::toReal(v.v, valueSigned);
      p.typed = true;
    } else if (type == TK::KwInteger || type == TK::KwTime) {
      p.typed = true;
      uint32_t w = type == TK::KwInteger ? 32 : 64;
      p.isSigned = type == TK::KwInteger;
      p.range = Dim{static_cast<int64_t>(w) - 1, 0};
      p.hasRange = true;
      p.value = v.isReal ? lv::fromReal(v.r, w) : lv::resize(v.v, w, valueSigned);
    } else if (hasRange) {
      // A range: that range, unsigned unless `signed` is written.
      p.typed = true;
      p.hasRange = true;
      p.range = range;
      p.isSigned = isSigned;
      p.value = v.isReal ? lv::fromReal(v.r, range.size()) : lv::resize(v.v, range.size(), valueSigned);
    } else if (v.isReal) {
      p.isReal = true;
      p.real = v.r;
    } else {
      // No type and no range: the type and range of the final value. `signed` alone keeps the range.
      p.value = v.v;
      p.isSigned = isSigned || valueSigned;
      p.isString = valueString;
      p.stringType = type == TK::KwString;
      p.range = Dim{static_cast<int64_t>(v.v.width()) - 1, 0};
    }
    p.resolved = true;
    p.valueNode = valueNode;
    p.valueScope = valueScope;
    uint32_t id = static_cast<uint32_t>(params.size());
    params.push_back(std::move(p));
    declare(scope, params[id].name, Entity{Entity::Param, id}, nameTok, "parameter");
  }
}

// ---- tasks and functions (clause 10) -----------------------------------------------------------------------
void Elaborator::declareRoutine(uint32_t scope, uint32_t node, RoutineKind rk) {
  if (!routinesDeclared.insert((uint64_t(scope) << 32) | node).second) return;   // declared early, at a call before it (10.4.5)
  uint32_t nameTok = ast.mainToken(NodeId(node));
  Symbol name = tokSym(nameTok);
  uint32_t rid = static_cast<uint32_t>(routines.size());
  routines.emplace_back();
  routines[rid].kind = rk;
  routines[rid].name = name;
  routines[rid].node = node;
  if (!declare(scope, name, Entity{rk == RoutineKind::Function ? Entity::Function : Entity::Task, rid}, nameTok, rk == RoutineKind::Function ? "function" : "task")) return;
  uint32_t rs = newScope(rk == RoutineKind::Function ? ScopeKind::Function : ScopeKind::Task, name, scope, node);
  routines[rid].scope = rs;
  std::span<const uint32_t> children = ast.list(NodeId(node));
  Decl result;
  result.kind = ObjKind::Var;
  result.var = VarType::Reg;
  bool automatic = false;
  for (uint32_t c : children) {
    if (kind(c) == NodeKind::Modifier) {
      TK m = tokKind(ast.mainToken(NodeId(c)));
      if (m == TK::KwAutomatic) automatic = true;
      else if (m == TK::KwAnalog) routines[rid].analog = true;   // Verilog-AMS analog function
      else if (m == TK::KwSigned) result.isSigned = true;
      else if (m == TK::KwInteger || m == TK::KwTime || m == TK::KwReal || m == TK::KwRealtime) setVarType(result, m);
      else if (m != TK::KwUnsigned && !routines[rid].analog) err(DiagId::DigUnsupported, c).arg("the qualifier `" + std::string(tokText(ast.mainToken(NodeId(c)))) + "` on a function");
    } else if (kind(c) == NodeKind::Range) {
      if (evalDeclRange(scope, c, result.range)) result.hasRange = true, result.width = result.range.size();
    }
  }
  routines[rid].automatic = automatic;
  scopes[rs].routine = rid;
  scopes[rs].automatic = automatic;
  if (rk == RoutineKind::Function) {
    result.scope = rs;
    result.node = node;
    result.typeDecl = true;
    Decl r = result;
    uint32_t id = declareObject(rs, nameTok, r, true, false, false);
    routines[rid].result = id;
  }
  bool clash = false;
  // Ports and local declarations; the last child is the body.
  for (size_t i = 0; i + 1 < children.size(); ++i) {
    uint32_t c = unwrap(children[i]);
    switch (kind(c)) {
      case NodeKind::PortDecl: {
        size_t before = objects.size();
        declareData(rs, c, true);
        TK d = tokKind(ast.mainToken(NodeId(c)));
        PortDir dir = d == TK::KwInput ? PortDir::Input : d == TK::KwOutput ? PortDir::Output : PortDir::Inout;
        bool typed = false;   // `input real x`, `input integer x`, `input reg x`: complete
        for (uint32_t n : ast.list(NodeId(c)))
          if (kind(n) == NodeKind::Modifier) {
            TK m = tokKind(ast.mainToken(NodeId(n)));
            typed = typed || m == TK::KwReg || m == TK::KwInteger || m == TK::KwTime || m == TK::KwReal || m == TK::KwRealtime;
          }
        for (uint32_t n : ast.list(NodeId(c)))
          if (kind(n) == NodeKind::Ident || kind(n) == NodeKind::Declarator) {
            auto it = scopes[rs].names.find(tokSym(ast.mainToken(NodeId(n))).v);
            if (it == scopes[rs].names.end() || it->second.kind != Entity::Object) continue;
            if (rk == RoutineKind::Function && it->second.id == routines[rid].result) {
              err(DiagId::SemaRedefinition, n).arg("name").arg(symText(name)).label("the function's result is a variable of this name (IEEE 1364-2005 10.4.2)");
              clash = true;
              continue;
            }
            Decl& o = objects[it->second.id];
            // A port of a task or function is a variable: `input [7:0] a` is a reg (10.2.1).
            if (o.kind == ObjKind::Net) o.kind = ObjKind::Var, o.var = VarType::Reg, o.net = NetType::None;
            o.typeDecl = typed;   // `input a; reg [3:0] a;` may still complete it; `input real a; integer a;` may not
            routines[rid].ports.push_back(it->second.id);
            routines[rid].portDirs.push_back(dir);
            if (rk == RoutineKind::Function && dir != PortDir::Input && !routines[rid].analog)   // an analog function has them (LRM 4.7.2.3)
              err(DiagId::DigNotAllowed, n).arg("an `output` or `inout` argument").arg("in a function (IEEE 1364-2005 10.4.4)");
          }
        (void)before;
        break;
      }
      case NodeKind::WireDecl:
      case NodeKind::VarDecl:
      case NodeKind::EventDecl:
        declareData(rs, c);
        break;
      case NodeKind::ParamGroup:
        declareParams(rs, c, false);
        break;
      default:
        break;
    }
  }
  if (!children.empty()) predeclareBlocks(rs, children.back());
  if (rk == RoutineKind::Function && routines[rid].ports.empty() && !routines[rid].analog && !clash)   // an analog one: VA0638, sema
    errTok(DiagId::DigBadCall, nameTok).arg(symText(name)).arg("a function needs at least one input (IEEE 1364-2005 10.4.1)");
}

// Named blocks are scopes that hierarchical names can reach, so they and what they
// declare exist before any statement is bound.
void Elaborator::predeclareBlocks(uint32_t scope, uint32_t stmt) {
  if (stmt == 0) return;
  stmt = unwrap(stmt);
  NodeKind k = kind(stmt);
  if (k == NodeKind::Block || k == NodeKind::ParBlock) {
    std::span<const uint32_t> children = ast.list(NodeId(stmt));
    bool named = !children.empty() && kind(children[0]) == NodeKind::Label;
    bool hasDecls = false;
    for (uint32_t c : children) {
      NodeKind ck = kind(unwrap(c));
      hasDecls = hasDecls || ck == NodeKind::WireDecl || ck == NodeKind::VarDecl || ck == NodeKind::EventDecl || ck == NodeKind::ParamGroup;
    }
    uint32_t inner = scope;
    if (named || hasDecls) {
      inner = blockScope(scope, stmt, k == NodeKind::ParBlock ? ScopeKind::Fork : ScopeKind::Block);
      if (hasDecls && !named)
        err(DiagId::DigDeclRule, stmt).arg("a block item").arg("only a named block can declare variables, events and parameters (IEEE 1364-2005 9.8.1)");
    }
    for (uint32_t c : children) {
      uint32_t n = unwrap(c);
      NodeKind ck = kind(n);
      if (ck == NodeKind::Label || ck == NodeKind::WireDecl || ck == NodeKind::VarDecl || ck == NodeKind::EventDecl || ck == NodeKind::ParamGroup) continue;
      predeclareBlocks(inner, n);
    }
    return;
  }
  // Any other statement: descend into the statements it contains.
  switch (k) {
    case NodeKind::If:
      predeclareBlocks(scope, ast.rhs(NodeId(stmt)));
      break;
    case NodeKind::IfElse:
      predeclareBlocks(scope, ast.extra[ast.rhs(NodeId(stmt))]);
      predeclareBlocks(scope, ast.extra[ast.rhs(NodeId(stmt)) + 1]);
      break;
    case NodeKind::Case:
      for (uint32_t c : ast.list(NodeId(stmt))) {
        if (kind(c) == NodeKind::CaseItem) predeclareBlocks(scope, ast.list(NodeId(c)).back());
        else if (kind(c) == NodeKind::CaseDefault) predeclareBlocks(scope, ast.lhs(NodeId(c)));
      }
      break;
    case NodeKind::For:
      predeclareBlocks(scope, ast.list(NodeId(stmt)).back());
      break;
    case NodeKind::While:
    case NodeKind::Repeat:
    case NodeKind::DelayStmt:
    case NodeKind::EventStmt:
    case NodeKind::Wait:
      predeclareBlocks(scope, ast.rhs(NodeId(stmt)));
      break;
    case NodeKind::Forever:
      predeclareBlocks(scope, ast.lhs(NodeId(stmt)));
      break;
    default:
      break;
  }
}

uint32_t Elaborator::blockScope(uint32_t scope, uint32_t node, ScopeKind kind_) {
  uint64_t key = (uint64_t(scope) << 32) | node;
  if (auto it = blockScopes.find(key); it != blockScopes.end()) return it->second;
  std::span<const uint32_t> children = ast.list(NodeId(node));
  Symbol name;
  uint32_t nameTok = ast.mainToken(NodeId(node));
  if (!children.empty() && kind(children[0]) == NodeKind::Label) {
    nameTok = ast.mainToken(NodeId(children[0]));
    name = tokSym(nameTok);
  } else {
    name = strings.intern("$unnamed" + std::to_string(node));
  }
  uint32_t s = newScope(kind_, name, scope, node);
  declare(scope, name, Entity{Entity::Scope, s}, nameTok, "block");
  blockScopes[key] = s;
  declareBlockItems(s, node);
  return s;
}

void Elaborator::declareBlockItems(uint32_t scope, uint32_t node) {
  for (uint32_t c : ast.list(NodeId(node))) {
    uint32_t n = unwrap(c);
    switch (kind(n)) {
      case NodeKind::WireDecl:
      case NodeKind::VarDecl:
      case NodeKind::EventDecl:
        declareData(scope, n);
        break;
      case NodeKind::ParamGroup:
        declareParams(scope, n, false);
        break;
      default:
        break;
    }
  }
}

// ---- instances (12.1) ------------------------------------------------------------------------------------------
void Elaborator::elabInstance(uint32_t scope, uint32_t node) {
  if (recursionReported) return;   // each instance of an endless hierarchy would end in the same error
  uint32_t modTok = ast.mainToken(NodeId(node));
  Symbol modName = tokSym(modTok);
  uint32_t overrides = ast.lhs(NodeId(node));
  if (overrides != 0 && kind(overrides) == NodeKind::Delay && moduleDefs.count(tokSym(modTok).v)) {
    err(DiagId::DigInstanceRule, overrides).arg(symText(tokSym(modTok))).arg("a module instance takes parameter values, not a delay (IEEE 1364-2005 12.1.2)");
    return;
  }
  uint32_t body = ast.rhs(NodeId(node));
  std::vector<uint32_t> bodies;
  if (kind(body) == NodeKind::InstanceBodies) {
    for (uint32_t b : ast.list(NodeId(body))) bodies.push_back(b);
  } else {
    bodies.push_back(body);
  }
  const bool configured = scopes[scope].config != kNone32;
  if (!configured && !moduleDefs.count(modName.v)) {
    if (auto ud = udpDefs.find(modName.v); ud != udpDefs.end()) {
      addItem(Item::UdpInstance, scope, node, ud->second);   // bound like a gate
      return;
    }
    if (externalInstance(scope, node)) return;   // a client's own kind of definition (a Verilog-AMS paramset, a SPICE model)
    errTok(DiagId::ElabUnknownModule, modTok).arg(symText(modName)).label("no module or primitive with this name");
    return;
  }
  // What body `b`, named `name`, is bound to (clause 13); false: nothing, after an error.
  auto bind = [&](Symbol name, uint32_t b, Cell& cell) {
    bool reported = false;
    cell = bindCell(scope, modName, name, b, reported);
    if (!cell && !reported) errTok(DiagId::ElabUnknownModule, modTok).arg(symText(modName)).label("no module or primitive with this name");
    if (cell.module && configured && overrides != 0 && kind(overrides) == NodeKind::Delay) {
      err(DiagId::DigInstanceRule, overrides).arg(symText(modName)).arg("a module instance takes parameter values, not a delay (IEEE 1364-2005 12.1.2)");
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
    if (configured) {   // a configuration may bind it to a primitive (an array: as a whole)
      if (!bind(instName, b, cell)) return;
      if (cell.udp != kNone32) {
        addItem(Item::UdpInstance, scope, node, cell.udp, b);
        continue;
      }
    }
    if (!named) {
      err(DiagId::DigInstanceRule, b).arg(symText(modName)).arg("an instance of a module needs a name (IEEE 1364-2005 12.1.2)");
      continue;
    }
    if (array) {
      // An array of instances (7.1.5): name[i] for every index of the range.
      Dim range;
      if (!evalRange(scope, conns[0], range)) continue;
      // The array's name is taken in the scope: by one range only.
      if (scopes[scope].names.count(instName.v) || !instanceArrays.insert((uint64_t(scope) << 32) | instName.v).second) {
        errTok(DiagId::SemaRedefinition, nameTok).arg("instance").arg(symText(instName)).label("already declared in this scope (IEEE 1364-2005 7.1.5, 12.7)");
        continue;
      }
      uint32_t n = range.size();
      for (uint32_t k = 0; k < n; ++k) {
        int64_t index = range.left >= range.right ? int64_t(range.left) - k : int64_t(range.left) + k;
        Symbol elemName = strings.intern(std::string(symText(instName)) + "[" + std::to_string(index) + "]");
        if (scopes[scope].names.count(elemName.v)) {
          errTok(DiagId::SemaRedefinition, nameTok).arg("instance").arg(symText(elemName)).label("already declared in this scope");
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
      errTok(DiagId::SemaRedefinition, nameTok).arg("instance").arg(symText(instName)).label("already declared in this scope");
      continue;
    }
    if (!configured && !bind(instName, b, cell)) return;
    uint32_t child = instantiateModule(cell.module, instName, scope, b, overrides, scope);
    scopes[child].instanceOf = node;
    addItem(Item::ModuleInstance, scope, b, child);
  }
}

// ---- generate constructs (12.4) -----------------------------------------------------------------------------
uint32_t Elaborator::elabGenBlock(uint32_t scope, uint32_t node, Symbol name, bool makeScope) {
  // `node` is a GenBlock (begin ... end, or `;`) or a single item.
  uint32_t n = unwrap(node);
  uint32_t inner = scope;
  if (makeScope) {
    inner = newScope(ScopeKind::GenBlock, name, scope, n);
    uint32_t tok = ast.mainToken(NodeId(n));
    if (kind(n) == NodeKind::GenBlock && !ast.list(NodeId(n)).empty() && kind(ast.list(NodeId(n))[0]) == NodeKind::Label) tok = ast.mainToken(NodeId(ast.list(NodeId(n))[0]));
    else scopes[inner].unnamedGen = true;
    if (!declare(scope, name, Entity{Entity::Scope, inner}, tok, "generate block")) return inner;
  }
  if (kind(n) == NodeKind::GenBlock) {
    registerDefparams(inner, ast.list(NodeId(n)));
    elabModuleItems(inner, ast.list(NodeId(n)), true);
  } else {
    elabItem(inner, n, true);
  }
  return inner;
}

// The names a module or a generate block declares, before or after its generate constructs
// (12.4.3), that an unnamed block could take.
const std::vector<uint32_t>& Elaborator::declaredGenblks(uint32_t defNode) {
  auto [at, fresh] = genblkNames.try_emplace(defNode);
  if (!fresh || defNode == 0) return at->second;
  std::vector<uint32_t>& names = at->second;
  auto collect = [&](auto& self, uint32_t written) -> void {
    const uint32_t n = unwrap(written);
    if (n == 0) return;
    switch (kind(n)) {
      case NodeKind::GenIf:   // the names of the blocks, not what is in them
      case NodeKind::GenCase:
      case NodeKind::CaseItem:
      case NodeKind::CaseDefault:
      case NodeKind::GenerateRegion:
      case NodeKind::NetDecl:
      case NodeKind::WireDecl:
      case NodeKind::VarDecl:
      case NodeKind::PortDecl:
      case NodeKind::EventDecl:
      case NodeKind::GenvarDecl:
      case NodeKind::ParamGroup:
      case NodeKind::ParamPortList:
      case NodeKind::PortList:
      case NodeKind::Instance:
      case NodeKind::InstanceBodies: ast.forEachChild(NodeId(n), [&](NodeId ch) { self(self, ch.v); }); break;
      case NodeKind::GenFor:
        if (!ast.list(NodeId(n)).empty()) self(self, ast.list(NodeId(n)).back());
        break;
      case NodeKind::GenBlock:
        if (!ast.list(NodeId(n)).empty() && kind(ast.list(NodeId(n))[0]) == NodeKind::Label) self(self, ast.list(NodeId(n))[0]);
        break;
      case NodeKind::Ident:
      case NodeKind::Declarator:
      case NodeKind::ParamDecl:
      case NodeKind::Label:
      case NodeKind::InstanceBody:
      case NodeKind::FunctionDecl:
      case NodeKind::TaskDecl:
        if (const uint32_t tok = ast.mainToken(NodeId(n)); tokKind(tok) == TokenKind::Identifier && identName(tokText(tok)).starts_with("genblk")) names.push_back(tokSym(tok).v);
        break;
      default: break;
    }
  };
  ast.forEachChild(NodeId(defNode), [&](NodeId ch) { collect(collect, ch.v); });
  return names;
}

void Elaborator::elabGenerate(uint32_t scope, uint32_t node) {
  // Every generate construct of a scope has a number; an unnamed block is `genblk<n>` (12.4.3).
  uint32_t number = ++genblkCounter[scope];
  auto blockName = [&](uint32_t block) -> Symbol {
    uint32_t b = unwrap(block);
    if (kind(b) == NodeKind::GenBlock) {
      std::span<const uint32_t> items = ast.list(NodeId(b));
      if (!items.empty() && kind(items[0]) == NodeKind::Label) return tokSym(ast.mainToken(NodeId(items[0])));
    }
    std::string base = "genblk" + std::to_string(number);
    const std::vector<uint32_t>& declared = declaredGenblks(scopes[scope].defNode);
    while (scopes[scope].names.count(strings.intern(base).v) || std::ranges::contains(declared, strings.intern(base).v)) base = "genblk0" + base.substr(6);   // 12.4.3: add leading zeros until unique
    return strings.intern(base);
  };
  // A conditional construct nested directly in another one (`else if`) does not open a
  // scope of its own (12.4.2): it is evaluated in place.
  auto conditionalBody = [&](uint32_t body) {
    if (body == 0) return;
    uint32_t b = unwrap(body);
    if (kind(b) == NodeKind::GenIf || kind(b) == NodeKind::GenCase) {
      --genblkCounter[scope];
      nestedConditional = true;
      elabGenerate(scope, b);
      return;
    }
    elabGenBlock(scope, b, blockName(b), true);
  };
  // 12.4.2: the block names of one construct (its alternatives, through directly nested
  // conditionals) are its own: no other generate construct of the scope can use them.
  bool nested = nestedConditional;
  nestedConditional = false;
  if (!nested && (kind(node) == NodeKind::GenIf || kind(node) == NodeKind::GenCase || kind(node) == NodeKind::GenFor)) {
    std::vector<uint32_t> labels;
    auto collect = [&](auto& self, uint32_t body) -> void {
      if (body == 0) return;
      uint32_t b = unwrap(body);
      if (kind(b) == NodeKind::GenIf) {
        uint32_t pair = ast.rhs(NodeId(b));
        self(self, ast.extra[pair]);
        self(self, ast.extra[pair + 1]);
      } else if (kind(b) == NodeKind::GenCase) {
        std::span<const uint32_t> items = ast.list(NodeId(b));
        for (size_t i = 1; i < items.size(); ++i) {
          if (kind(items[i]) == NodeKind::CaseDefault) self(self, ast.lhs(NodeId(items[i])));
          else if (kind(items[i]) == NodeKind::CaseItem && !ast.list(NodeId(items[i])).empty()) self(self, ast.list(NodeId(items[i])).back());
        }
      } else if (kind(b) == NodeKind::GenBlock) {
        std::span<const uint32_t> items = ast.list(NodeId(b));
        if (!items.empty() && kind(items[0]) == NodeKind::Label) labels.push_back(items[0]);
      }
    };
    if (kind(node) == NodeKind::GenFor) {
      std::span<const uint32_t> parts = ast.list(NodeId(node));
      if (parts.size() == 4) collect(collect, parts[3]);
    } else {
      collect(collect, node);
    }
    for (uint32_t l : labels) {
      uint64_t key = (uint64_t(scope) << 32) | tokSym(ast.mainToken(NodeId(l))).v;
      auto [it, fresh] = genConstructOf.emplace(key, node);
      if (!fresh && it->second != node) {
        errTok(DiagId::DigGenerateRule, ast.mainToken(NodeId(l))).arg("the block name `" + std::string(tokText(ast.mainToken(NodeId(l)))) + "` is already used by another generate construct of this scope (IEEE 1364-2005 12.4.2)");
        return;
      }
      // Nor any other declaration's name, selected for instantiation or not (LRM 6.6.2, 6.8).
      if (fresh && kind(node) != NodeKind::GenFor && scopes[scope].names.count(tokSym(ast.mainToken(NodeId(l))).v)) {
        errTok(DiagId::SemaRedefinition, ast.mainToken(NodeId(l))).arg("generate block").arg(tokText(ast.mainToken(NodeId(l)))).label("already declared in this scope");
        return;
      }
    }
  }
  switch (kind(node)) {
    case NodeKind::GenBlock: {
      // A begin-end written directly in a generate region (1364-2001 style).
      std::span<const uint32_t> items = ast.list(NodeId(node));
      bool named = !items.empty() && kind(items[0]) == NodeKind::Label;
      if (named) elabGenBlock(scope, node, blockName(node), true);
      else elabGenBlock(scope, node, Symbol(0), false);
      break;
    }
    case NodeKind::GenIf: {
      Value v;
      if (!constValue(scope, ast.lhs(NodeId(node)), v)) break;
      bool taken = v.isReal ? v.r != 0.0 : lv::truth(v.v) == Bit::One;
      uint32_t pair = ast.rhs(NodeId(node));
      conditionalBody(ast.extra[pair + (taken ? 0 : 1)]);
      break;
    }
    case NodeKind::GenCase: {
      std::span<const uint32_t> items = ast.list(NodeId(node));
      if (items.empty()) break;
      const uint32_t errors = sink().errorCount();
      const bool saved = constantContext;
      constantContext = true;
      const std::vector<uint32_t> bound = bindCase(scope, node, true);
      constantContext = saved;
      Value selector, value;
      if (sink().errorCount() != errors || !evalConst(bound[0], selector)) break;
      uint32_t chosen = 0, dflt = 0;
      size_t next = 1;
      for (uint32_t item : items.subspan(1)) {
        if (kind(item) == NodeKind::CaseDefault) dflt = ast.lhs(NodeId(item));
        if (kind(item) != NodeKind::CaseItem) continue;
        std::span<const uint32_t> parts = ast.list(NodeId(item));
        for (size_t k = 0; k + 1 < parts.size(); ++k) {
          const uint32_t e = bound[next++];
          if (!chosen && evalConst(e, value) && (selector.isReal ? selector.r == value.r : lv::caseEq(selector.v, value.v))) chosen = parts.back();
        }
      }
      if (!chosen) chosen = dflt;
      conditionalBody(chosen);
      break;
    }
    case NodeKind::GenFor: {
      std::span<const uint32_t> parts = ast.list(NodeId(node));
      if (parts.size() != 4) break;
      uint32_t init = parts[0], cond = parts[1], step = parts[2], body = parts[3];
      if (kind(init) != NodeKind::Assign || kind(step) != NodeKind::Assign) break;
      uint32_t gvNode = ast.lhs(NodeId(init));
      if (kind(gvNode) != NodeKind::Ident) {
        err(DiagId::DigGenerateRule, gvNode).arg("the loop variable must be a genvar (IEEE 1364-2005 12.4.1)");
        break;
      }
      uint32_t gvTok = ast.mainToken(NodeId(gvNode));
      Entity gv = lookupLexical(scope, tokSym(gvTok), nullptr);
      if (gv.kind != Entity::Genvar) {
        errTok(DiagId::DigGenerateRule, gvTok).arg("`" + std::string(tokText(gvTok)) + "` is not declared as a genvar (IEEE 1364-2005 12.4.1)");
        break;
      }
      if (kind(ast.lhs(NodeId(step))) != NodeKind::Ident || tokSym(ast.mainToken(NodeId(ast.lhs(NodeId(step))))) != tokSym(gvTok)) {
        err(DiagId::DigGenerateRule, step).arg("the iteration must assign the genvar of the initialization (IEEE 1364-2005 12.4.1)");
        break;
      }
      if (genvarLive[gv.id]) {
        errTok(DiagId::DigGenerateRule, gvTok).arg("the genvar `" + std::string(tokText(gvTok)) + "` is already the index of an enclosing loop (IEEE 1364-2005 12.4.1)");
        break;
      }
      Symbol base = blockName(body);
      // The array name is taken in the scope, so nothing else can be called the same.
      if (scopes[scope].names.count(base.v)) {
        errTok(DiagId::SemaRedefinition, gvTok).arg("generate block").arg(symText(base)).label("already declared in this scope");
        break;
      }
      int64_t value = 0;
      if (!constInt(scope, ast.rhs(NodeId(init)), value, "the genvar initialization")) break;
      genvarLive[gv.id] = 1;
      std::unordered_set<int64_t> seen;
      for (uint32_t iterations = 0;; ++iterations) {
        genvarVals[gv.id] = value;
        Value c;
        if (!constValue(scope, cond, c)) break;
        if ((c.isReal ? (c.r != 0.0 ? Bit::One : Bit::Zero) : lv::truth(c.v)) != Bit::One) break;
        if (iterations >= 1000000) {
          err(DiagId::DigGenerateRule, node).arg("the loop does not end after 1000000 iterations");
          break;
        }
        if (!seen.insert(value).second) {
          err(DiagId::DigGenerateRule, node).arg("the genvar takes the value " + std::to_string(value) + " twice (IEEE 1364-2005 12.4.1)");
          break;
        }
        Symbol name = strings.intern(std::string(symText(base)) + "[" + std::to_string(value) + "]");
        uint32_t inner = newScope(ScopeKind::GenBlock, name, scope, unwrap(body));
        {
          uint32_t ub = unwrap(body);
          scopes[inner].unnamedGen = !(kind(ub) == NodeKind::GenBlock && !ast.list(NodeId(ub)).empty() && kind(ast.list(NodeId(ub))[0]) == NodeKind::Label);
        }
        scopes[scope].names.emplace(name.v, Entity{Entity::Scope, inner});
        // Inside the block the genvar is a localparam with the value of this iteration.
        scopes[inner].genvarName = tokSym(gvTok);
        scopes[inner].genvarValue = value;
        scopes[inner].names.emplace(tokSym(gvTok).v, Entity{Entity::GenvarValue, inner});
        uint32_t b = unwrap(body);
        if (kind(b) == NodeKind::GenBlock) {
          registerDefparams(inner, ast.list(NodeId(b)));
          elabModuleItems(inner, ast.list(NodeId(b)), true);
        } else {
          elabItem(inner, b, true);
        }
        genvarVals[gv.id] = value;
        if (!constInt(scope, ast.rhs(NodeId(step)), value, "the genvar iteration")) break;
      }
      genvarLive[gv.id] = 0;
      break;
    }
    default:
      break;
  }
}

}  // namespace vams::elab
