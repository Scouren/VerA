// Scopes and names (IEEE 1364-2005 12.4 to 12.8; elab/elaborator.h): opening a scope, declaring a name in it, and
// resolving a hierarchical name from where it is written. Start at resolvePath.
#include "vams/elab/elaborator.h"
#include "vams/elab/eval.h"
#include "vams/lex/lexer.h"
#include "vams/sema/sema.h"

namespace vams::elab {

using TK = TokenKind;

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
    const std::string_view own = symText(name);
    s.path.reserve(p.path.size() + 1 + own.size());
    if (!p.path.empty()) s.path.append(p.path).push_back('.');
    s.path += own;
    scopes[parent].children.push_back(id);
    if (kind == ScopeKind::GenBlock && p.config != kNone32) {  // a configuration's names go through generate blocks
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

// The name of an instance of a gate or of a UDP hides one of the scopes around it (4.11, 12.6). Used twice in a scope it is told where the
// instance is bound.
void Elaborator::declarePrimitive(uint32_t scope, uint32_t body) {
  if (kind(body) != NodeKind::InstanceBody || tokKind(ast.mainToken(NodeId(body))) != TokenKind::Identifier) return;
  scopes[scope].names.emplace(tokSym(ast.mainToken(NodeId(body))).v, Entity{Entity::Primitive, body});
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
    case NodeKind::Ident: out.push_back(PathComp{false, ast.mainToken(NodeId(node)), 0}); break;
    case NodeKind::Member:
      flattenPath(ast.lhs(NodeId(node)), out);
      out.push_back(PathComp{false, ast.mainToken(NodeId(node)), 0});
      break;
    case NodeKind::Index:
      flattenPath(ast.lhs(NodeId(node)), out);
      out.push_back(PathComp{true, 0, ast.rhs(NodeId(node))});
      break;
    default: break;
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
  auto hidesOuter = [&](Entity e, uint32_t tok) {  // (one that stands further down does not hide anything yet)
    return e.kind == Entity::Primitive && ast.mainToken(NodeId(e.id)) < tok;
  };
  Symbol first = tokSym(comps[0].tok);
  uint32_t fs = kNone32;
  Entity cur;
  size_t i = 1;
  if (tokKind(comps[0].tok) ==
      TokenKind::SystemIdentifier) {  // `$root.top...` (Verilog-AMS 6.7): from a top-level module only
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
    // search. (`net.potential.abstol` stays the net's: only a scope that holds the next name counts.) An instance of a primitive does end
    // it: "until the name is found" (12.6 a), and the nearest instance is the one that is meant.
    if (comps.size() > 1 && !comps[1].isIndex && cur.kind != Entity::None && cur.kind != Entity::Scope &&
        cur.kind != Entity::Task && cur.kind != Entity::Function && !hidesOuter(cur, comps[0].tok)) {
      auto holds = [&](Entity e) {
        if (e.kind == Entity::Task || e.kind == Entity::Function) e = Entity{Entity::Scope, routines[e.id].scope};
        Symbol withIndex;
        return e.kind == Entity::Scope && e.id && !hidden(e) &&
               (scopes[e.id].names.count(tokSym(comps[1].tok).v) ||
                (indexed(1, withIndex) && scopes[e.id].names.count(withIndex.v)));
      };
      Entity outer;
      for (uint32_t s = fs; s != kNone32 && outer.kind == Entity::None && scopes[s].kind != ScopeKind::Module;) {
        s = scopes[s].parent;
        if (auto it = scopes[s].names.find(first.v); it != scopes[s].names.end() && holds(it->second))
          outer = it->second, fs = s;
      }
      if (outer.kind == Entity::None)
        if (const Entity up{Entity::Scope, design.upwardScope(scope, first)}; up.id != kNone32 && holds(up))
          outer = up, fs = kNone32;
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
    if ((e.kind == Entity::Task || e.kind == Entity::Function) && i < comps.size() && !comps[i].isIndex &&
        !routines[e.id].automatic && routines[e.id].scope != 0)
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
      return Entity{};  // the caller reports which component is missing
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
    err(DiagId::DigHierName, node)
        .arg(pathText(scope, node))
        .arg("`" + std::string(tokText(comps[at].tok)) + "` is not declared there");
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
    if (constValue(scope, c.node, v, true) && !v.isReal && lv::toInt64(v.v, true, i))
      s += "[" + std::to_string(i) + "]";
    else
      s += "[?]";
  }
  return s;
}

}  // namespace vams::elab
