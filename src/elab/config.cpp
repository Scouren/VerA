// Configurations (IEEE 1364-2005 clause 13): which module an instance is bound to.
//
// Without a library map every cell is in library `work` (13.2.1). A configuration's
// design statement names the top-level cells (13.4.4); its rules bind an instance (by
// its hierarchical name from the design cell) or every instance of a cell to a named
// cell, or to another configuration (`:config`, 13.3.2), whose own rules then apply
// below that instance. Liblists name libraries to search; with one library they change
// nothing but must name a library that exists.
#include "vams/elab/elaborator.h"
#include "vams/lex/lexer.h"
#include "vams/sema/sema.h"

namespace vams::elab {

using TK = TokenKind;

namespace {
// `lib.cell` or `cell`: the two names (lib empty when omitted).
void cellRef(const Elaborator& el, uint32_t n, Symbol& lib, Symbol& cell) {
  n = el.unwrap(n);
  if (el.kind(n) == NodeKind::Member) {
    lib = el.tokSym(el.ast.mainToken(NodeId(el.ast.lhs(NodeId(n)))));
    cell = el.tokSym(el.ast.mainToken(NodeId(n)));
  } else {
    lib = Symbol(0);
    cell = el.tokSym(el.ast.mainToken(NodeId(n)));
  }
}
std::string pathOf(const Elaborator& el, uint32_t n) {
  n = el.unwrap(n);
  if (el.kind(n) == NodeKind::Member) return pathOf(el, el.ast.lhs(NodeId(n))) + "." + std::string(el.tokText(el.ast.mainToken(NodeId(n))));
  return std::string(el.tokText(el.ast.mainToken(NodeId(n))));
}
}  // namespace

void Elaborator::collectConfig(uint32_t node) {
  ConfigDef c;
  c.name = tokSym(ast.mainToken(NodeId(node)));
  c.node = node;
  Symbol work = strings.intern("work");
  bool sawDefault = false;
  auto libOk = [&](Symbol lib, uint32_t at) {
    if (elabOptions.libraryMap) {
      if (lib.v != 0 && !libraryDeclared(lib)) {
        err(DiagId::DigInstanceRule, at).arg(symText(lib)).arg("the library map declares no library of this name (IEEE 1364-2005 13.2.1)");
        return false;
      }
      return true;
    }
    if (lib.v != 0 && lib != work) {
      err(DiagId::DigInstanceRule, at).arg(symText(lib)).arg("no library map declares this library: without one every cell is in library `work` (IEEE 1364-2005 13.2.1)");
      return false;
    }
    return true;
  };
  for (uint32_t ch : ast.list(NodeId(node))) {
    if (kind(ch) == NodeKind::ConfigDesign) {
      for (uint32_t d : ast.list(NodeId(ch))) {
        Symbol lib, cell;
        cellRef(*this, d, lib, cell);
        libOk(lib, d);
        c.design.push_back(cell);
        c.designLibs.push_back(lib);
        c.designNodes.push_back(d);
      }
      continue;
    }
    if (kind(ch) != NodeKind::ConfigRule) continue;
    ConfigRule r;
    TK k = tokKind(ast.mainToken(NodeId(ch)));
    r.kind = k == TK::KwDefault ? 0 : k == TK::KwInstance ? 1 : 2;
    r.node = ch;
    std::span<const uint32_t> parts = ast.list(NodeId(ch));
    size_t at = 0;
    if (r.kind != 0 && !parts.empty()) {
      if (r.kind == 1) r.path = pathOf(*this, parts[0]);
      else cellRef(*this, parts[0], r.lib, r.cell);
      at = 1;
    }
    for (; at < parts.size(); ++at) {
      uint32_t p = parts[at];
      if (kind(p) == NodeKind::ConfigLiblist) {
        r.liblist = true;
        for (uint32_t l : ast.list(NodeId(p))) {
          libOk(tokSym(ast.mainToken(NodeId(l))), l);
          r.libs.push_back(tokSym(ast.mainToken(NodeId(l))));
        }
      } else if (kind(p) == NodeKind::ConfigUse) {
        if (r.kind == 0) {
          err(DiagId::DigInstanceRule, p).arg(symText(c.name)).arg("a default clause pairs with `liblist`, not with `use` (IEEE 1364-2005 13.3.1.2)");
          continue;
        }
        r.use = true;
        cellRef(*this, ast.lhs(NodeId(p)), r.useLib, r.useCell);
        r.useConfig = ast.rhs(NodeId(p)) != 0;
        libOk(r.useLib, p);
      }
    }
    if (r.kind == 0) {
      if (sawDefault) err(DiagId::DigInstanceRule, ch).arg(symText(c.name)).arg("a configuration has at most one default liblist (IEEE 1364-2005 13.3.1.2: more than one default clause)");
      sawDefault = true;
    }
    if (r.kind == 2 && r.lib.v != 0 && r.liblist)
      err(DiagId::DigInstanceRule, ch).arg(symText(c.name)).arg("a cell clause with a library name takes `use`, not a liblist: the library name is already given (IEEE 1364-2005 13.3.1.4)");
    c.rules.push_back(r);
  }
  // 13.3.2: below an instance bound to another configuration, that configuration's rules
  // apply; this one's cannot reach there.
  for (const ConfigRule& a : c.rules)
    if (a.kind == 1 && a.use && a.useConfig)
      for (const ConfigRule& b : c.rules)
        if (b.kind == 1 && b.path.size() > a.path.size() && b.path.compare(0, a.path.size() + 1, a.path + ".") == 0)
          err(DiagId::DigInstanceRule, b.node).arg(b.path).arg("the instance is inside `" + a.path + "`, which another config configures (IEEE 1364-2005 13.3.2)");
  configs.push_back(std::move(c));
}

uint32_t Elaborator::findConfig(Symbol name) const {
  for (uint32_t i = 0; i < configs.size(); ++i)
    if (configs[i].name == name) return i;
  return kNone32;
}

uint32_t Elaborator::designCell(const ConfigDef& c, size_t i) const {
  if (elabOptions.libraryMap) {
    if (c.designLibs[i].v != 0) {
      auto it = libCells.find((uint64_t(c.designLibs[i].v) << 32) | c.design[i].v);
      return it == libCells.end() ? 0 : it->second;
    }
    return searchLibraries(searchOrder(), c.design[i]);
  }
  auto md = moduleDefs.find(c.design[i].v);
  return md == moduleDefs.end() ? 0 : md->second;
}

// The module an instance of `modName` named `instName` in `parent` binds to, and the
// configuration and configuration path of the new instance. With a library map the
// cell is searched in a library list (13.3.1.5): the instance clause's (inherited by the
// instances below it), else the cell clause's, else the default one; with none, or an
// empty one, the library of the parent cell.
uint32_t Elaborator::bindCell(uint32_t parent, Symbol modName, Symbol instName, uint32_t at, uint32_t& config, std::string& configPath) {
  config = scopes[parent].config;
  configPath.clear();
  if (config == kNone32) {
    auto md = moduleDefs.find(modName.v);
    return md == moduleDefs.end() ? 0 : md->second;
  }
  const ConfigDef& c = configs[config];
  configPath = scopes[parent].configPath + "." + std::string(symText(instName));
  const ConfigRule* use = nullptr;
  for (const ConfigRule& r : c.rules)
    if (r.kind == 1 && r.use && r.path == configPath) use = &r;
  if (!use)
    for (const ConfigRule& r : c.rules)
      if (r.kind == 2 && r.use && r.cell == modName) use = &r;
  Symbol cell = use ? use->useCell : modName;
  if (use && use->useConfig) {
    uint32_t sub = findConfig(cell);
    if (sub == kNone32 || configs[sub].design.empty()) {
      err(DiagId::ElabUnknownModule, at).arg(std::string(symText(cell)) + ":config").label("no configuration with this name");
      return 0;
    }
    config = sub;
    configPath = std::string(symText(configs[sub].design[0]));
    return designCell(configs[sub], 0);
  }
  if (use) {
    auto md = moduleDefs.find(cell.v);
    if (md == moduleDefs.end() && findConfig(cell) != kNone32)
      err(DiagId::DigInstanceRule, at).arg(symText(instName)).arg("`" + std::string(symText(cell)) + "` is a configuration: binding to one is written `use " + std::string(symText(cell)) + ":config` (IEEE 1364-2005 13.3.1.6)");
  }
  if (!elabOptions.libraryMap) {
    auto md = moduleDefs.find(cell.v);
    return md == moduleDefs.end() ? 0 : md->second;
  }
  if (use && use->useLib.v != 0) {
    auto it = libCells.find((uint64_t(use->useLib.v) << 32) | cell.v);
    return it == libCells.end() ? 0 : it->second;
  }
  // The library list.
  const ConfigRule* list = nullptr;
  size_t longest = 0;
  for (const ConfigRule& r : c.rules)
    if (r.kind == 1 && r.liblist && (r.path == configPath || configPath.compare(0, r.path.size() + 1, r.path + ".") == 0) && r.path.size() >= longest)
      list = &r, longest = r.path.size();
  if (!list)
    for (const ConfigRule& r : c.rules)
      if (r.kind == 2 && r.liblist && r.cell == modName) list = &r;
  if (!list)
    for (const ConfigRule& r : c.rules)
      if (r.kind == 0) list = &r;
  std::vector<Symbol> libs = list ? list->libs : std::vector<Symbol>{};
  if (libs.empty()) libs.push_back(scopes[scopes[parent].module].library);
  return searchLibraries(libs, cell);
}

}  // namespace vams::elab
