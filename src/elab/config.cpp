// Configurations and libraries (IEEE 1364-2005 clause 13): which module, primitive or other
// configuration an instance is bound to.
//
// A cell is a module, a primitive or a configuration in a library; without a library map
// every cell is in `work` (13.2.1). A configuration's design statement names the top-level
// cells (13.4.4). For each instance below them (`bindCell`):
//
//   1. its library list: the liblist of the instance clause that names it, else of the cell
//      clause that names its cell, else the list its parent was given (13.3.1.5: lists are
//      inherited downward), which at the top is the default clause's. No list, or an empty
//      one: the library of the parent's cell;
//   2. a use clause: the instance clause's, else that of a cell clause `lib.cell` when the
//      search would find that cell in that library (13.3.1.4), else that of a cell clause
//      without a library. A `use` without a library means the parent cell's (13.3.1.6);
//   3. else the first library of the list that holds a cell of this name.
//
// A `use` of a configuration starts a new set of rules: its design cell is the instance, and
// names in its instance clauses start there (13.3.2).
#include "vams/elab/elaborator.h"
#include "vams/lex/lexer.h"
#include "vams/sema/sema.h"

namespace vams::elab {

using TK = TokenKind;

namespace {
constexpr char kSep = ' ';  // between the names of a configuration path: no identifier holds a blank
uint64_t cellKey(Symbol lib, Symbol cell) {
  return (uint64_t(lib.v) << 32) | cell.v;
}
std::string shown(std::string path) {
  std::ranges::replace(path, kSep, '.');
  return path;
}
// Whether the instance clause `rule` names `path`, or (below) an instance above it. A name of
// the clause also stands for every element of an array of instances or of a generate loop:
// the clause's grammar has no indices (Syntax 13-6).
bool namesInstance(std::string_view rule, std::string_view path, bool below = false) {
  while (!rule.empty()) {
    if (path.empty()) return false;
    size_t re = std::min(rule.find(kSep), rule.size()), pe = std::min(path.find(kSep), path.size());
    std::string_view r = rule.substr(0, re), q = path.substr(0, pe);
    if (r != q && !(q.starts_with(r) && q.size() > r.size() && q[r.size()] == '[' && q.back() == ']')) return false;
    rule.remove_prefix(std::min(re + 1, rule.size()));
    path.remove_prefix(std::min(pe + 1, path.size()));
  }
  return below || path.empty();
}
std::string pathOf(const Elaborator& el, uint32_t n) {
  n = el.unwrap(n);
  std::string name(identName(el.tokText(el.ast.mainToken(NodeId(n)))));
  return el.kind(n) == NodeKind::Member ? pathOf(el, el.ast.lhs(NodeId(n))) + kSep + name : name;
}
}  // namespace

// `lib.cell` or `cell`: the two names (lib empty when omitted).
bool Elaborator::cellRef(uint32_t n, Symbol& lib, Symbol& cell) {
  n = unwrap(n);
  lib = Symbol(0);
  cell = tokSym(ast.mainToken(NodeId(n)));
  if (kind(n) != NodeKind::Member) return true;
  uint32_t l = unwrap(ast.lhs(NodeId(n)));
  lib = tokSym(ast.mainToken(NodeId(l)));
  if (kind(l) != NodeKind::Member) return true;
  err(DiagId::DigConfigRule, n)
      .arg(shown(pathOf(*this, n)))
      .arg("a cell is written `cell` or `library.cell` (IEEE 1364-2005 13.1.1)");
  return false;
}

void Elaborator::collectConfig(uint32_t node) {
  ConfigDef c;
  c.name = tokSym(ast.mainToken(NodeId(node)));
  c.library = libraryOf(node);
  c.node = node;
  bool sawDefault = false;
  auto libOk = [&](Symbol lib, uint32_t at) {
    if (lib.v == 0 || libraryDeclared(lib)) return;
    err(DiagId::DigConfigRule, at)
        .arg(symText(lib))
        .arg(elabOptions.libraryMap ? "the library map declares no library of this name (IEEE 1364-2005 13.2.1)"
                                    : "no library map declares this library: without one every cell is in library "
                                      "`work` (IEEE 1364-2005 13.2.1)");
  };
  for (uint32_t ch : ast.list(NodeId(node))) {
    if (kind(ch) == NodeKind::ConfigDesign) {
      for (uint32_t d : ast.list(NodeId(ch))) {
        Symbol lib, cell;
        if (!cellRef(d, lib, cell)) continue;
        libOk(lib, d);
        c.design.push_back(cell);
        c.designLibs.push_back(lib.v ? lib : c.library);  // 13.3.1.1: omitted, the library of the config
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
      if (r.kind == 1)
        r.path = pathOf(*this, parts[0]);
      else if (!cellRef(parts[0], r.lib, r.cell))
        continue;
      else
        libOk(r.lib, parts[0]);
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
          err(DiagId::DigConfigRule, p)
              .arg(symText(c.name))
              .arg("a default clause pairs with `liblist`, not with `use` (IEEE 1364-2005 13.3.1.2)");
          continue;
        }
        if (!cellRef(ast.lhs(NodeId(p)), r.useLib, r.useCell)) continue;
        r.use = true;
        r.useConfig = ast.rhs(NodeId(p)) != 0;
        libOk(r.useLib, p);
      }
    }
    if (r.kind == 0) {
      if (sawDefault)
        err(DiagId::DigConfigRule, ch)
            .arg(symText(c.name))
            .arg(
                "a configuration has at most one default liblist (IEEE 1364-2005 13.3.1.2: more than one default "
                "clause)");
      sawDefault = true;
    }
    if (r.kind == 1 && !c.design.empty()) {
      std::string_view top = std::string_view(r.path).substr(0, r.path.find(kSep));
      r.matched = std::ranges::none_of(c.design, [&](Symbol s) { return symText(s) == top; });  // reported here
      if (r.matched)
        err(DiagId::DigConfigRule, parts[0])
            .arg(shown(r.path))
            .arg("the name in an instance clause starts at a cell of the design statement, and `" + std::string(top) +
                 "` is none (IEEE 1364-2005 13.3.1.3)");
    }
    if (r.kind == 2 && r.lib.v != 0 && r.liblist)
      err(DiagId::DigConfigRule, ch)
          .arg(symText(c.name))
          .arg(
              "a cell clause with a library name takes `use`, not a liblist: the library name is already given (IEEE "
              "1364-2005 13.3.1.4)");
    c.rules.push_back(std::move(r));
  }
  // 13.3.2: below an instance bound to another configuration, that configuration's rules
  // apply; this one's cannot reach there. (An instance a cell clause binds to a configuration
  // is known only when it is elaborated: checkConfigRules.)
  for (const ConfigRule& a : c.rules)
    if (a.kind == 1 && a.use && a.useConfig)
      for (ConfigRule& b : c.rules)
        if (b.kind == 1 && b.path.size() > a.path.size() && b.path.starts_with(a.path + kSep)) {
          err(DiagId::DigInstanceRule, b.node)
              .arg(shown(b.path))
              .arg("the instance is inside `" + shown(a.path) +
                   "`, which another config configures (IEEE 1364-2005 13.3.2)");
          b.matched = true;
        }
  if (findConfig(c.library, c.name) != kNone32) definedTwice(node, "configuration", c.name);
  configs.push_back(std::move(c));
}

// 13.2.1.1: of several cells of one name in one library the last one counts, with a warning.
void Elaborator::definedTwice(uint32_t node, const char* what, Symbol name) {
  sink()
      .report(DiagId::DigWarning, DiagSpan::token(ast.mainToken(NodeId(node))))
      .arg(std::string(what) + " `" + std::string(symText(name)) + "` is defined again in library `" +
           std::string(symText(libraryOf(node))) + "`: the last definition is the one used (IEEE 1364-2005 13.2.1.1)");
}

uint32_t Elaborator::findConfig(Symbol lib, Symbol name) const {
  for (uint32_t i = static_cast<uint32_t>(configs.size()); i-- > 0;)
    if (configs[i].name == name && (lib.v == 0 || configs[i].library == lib)) return i;
  return kNone32;
}

uint32_t Elaborator::designCell(const ConfigDef& c, size_t i) const {
  auto it = libCells.find(cellKey(c.designLibs[i], c.design[i]));
  return it == libCells.end() ? 0 : it->second;
}

Elaborator::Cell Elaborator::findCell(std::span<const Symbol> libs, Symbol cell) const {
  for (Symbol l : libs) {
    if (auto it = libCells.find(cellKey(l, cell)); it != libCells.end()) return {it->second, kNone32, l};
    if (auto it = libUdps.find(cellKey(l, cell)); it != libUdps.end()) return {0, it->second, l};
  }
  return {};
}

// The rules a new root (a design cell) starts with: its library list.
const Elaborator::ConfigRule* Elaborator::ownLiblist(const ConfigDef& c, const std::string& path, Symbol cell) const {
  const ConfigRule *byName = nullptr, *byCell = nullptr;
  for (const ConfigRule& r : c.rules) {
    if (!r.liblist) continue;
    if (r.kind == 1 && namesInstance(r.path, path)) byName = &r, r.matched = true;
    if (r.kind == 2 && r.cell == cell) byCell = &r;
  }
  return byName ? byName : byCell;
}

const Elaborator::ConfigRule* Elaborator::rootLiblist(const ConfigDef& c, const std::string& path, Symbol cell) const {
  if (const ConfigRule* own = ownLiblist(c, path, cell)) return own;
  for (const ConfigRule& r : c.rules)
    if (r.kind == 0) return &r;
  return nullptr;
}

// What an instance of `modName` named `instName` (0: none) in `parent` is bound to. For a
// module, pendingConfig, pendingConfigPath and pendingLiblist say what applies below it. An
// error is reported here only when a rule names what does not exist; otherwise nothing found
// is left to the caller.
Elaborator::Cell Elaborator::bindCell(uint32_t parent, Symbol modName, Symbol instName, uint32_t at, bool& reported) {
  uint32_t config = scopes[parent].config;
  if (config == kNone32) {
    if (auto md = moduleDefs.find(modName.v); md != moduleDefs.end()) return {md->second, kNone32, Symbol(0)};
    if (auto ud = udpDefs.find(modName.v); ud != udpDefs.end()) return {0, ud->second, Symbol(0)};
    return {};
  }
  const ConfigDef& c = configs[config];
  std::string path = scopes[parent].configPath + kSep + std::string(symText(instName));
  const ConfigRule* list = ownLiblist(c, path, modName);
  if (!list) list = scopeLiblist[parent];
  const Symbol parentLib = scopes[scopes[parent].module].library;
  std::vector<Symbol> libs = list ? list->libs : std::vector<Symbol>{};
  if (libs.empty()) libs.push_back(parentLib);
  Cell found = findCell(libs, modName);
  const ConfigRule *byName = nullptr, *byLibCell = nullptr, *byCell = nullptr;
  for (const ConfigRule& r : c.rules) {
    if (!r.use) continue;
    if (r.kind == 1 && namesInstance(r.path, path)) byName = &r, r.matched = true;
    if (r.kind != 2 || r.cell != modName) continue;
    if (r.lib.v == 0)
      byCell = &r;
    else if (found && r.lib == found.library)
      byLibCell = &r;
  }
  if (const ConfigRule* use = byName ? byName : byLibCell ? byLibCell : byCell) {
    auto fail = [&](const std::string& why) {
      err(DiagId::DigInstanceRule, at)
          .arg(shown(path))
          .arg(why)
          .note("the configuration `" + std::string(symText(c.name)) + "` binds it with a use clause");
      reported = true;
      return Cell{};
    };
    const Symbol lib = use->useLib.v ? use->useLib : parentLib;
    const std::string name = std::string(symText(lib)) + "." + std::string(symText(use->useCell));
    found = use->useConfig ? Cell{} : findCell(std::span(&lib, 1), use->useCell);
    if (!found) {
      // `:config` is needed only when a module or primitive has the same name (13.3.1.6).
      uint32_t sub = findConfig(lib, use->useCell);
      if (sub == kNone32)
        return fail(use->useConfig ? "there is no configuration `" + name + "` (IEEE 1364-2005 13.3.2)"
                                   : "there is no cell `" + name + "` (IEEE 1364-2005 13.3.1.6)");
      const ConfigDef& s = configs[sub];
      if (s.design.size() != 1)
        return fail("the design statement of configuration `" + name + "` names " + std::to_string(s.design.size()) +
                    " cells: to bind an instance it names one (IEEE 1364-2005 13.3.2)");
      uint32_t def = designCell(s, 0);
      if (!def) return fail("the design cell of configuration `" + name + "` does not exist");
      configBoundElsewhere.emplace_back(config, path);
      pendingConfig = sub;
      pendingConfigPath = std::string(symText(s.design[0]));
      pendingLiblist = rootLiblist(s, pendingConfigPath, s.design[0]);
      return {def, kNone32, s.designLibs[0]};
    }
  }
  if (!found) {
    std::string searched;
    for (Symbol l : libs) searched += (searched.empty() ? "`" : ", `") + std::string(symText(l)) + "`";
    if (moduleDefs.count(modName.v) || udpDefs.count(modName.v)) {
      err(DiagId::DigInstanceRule, at)
          .arg(shown(path))
          .arg("none of the libraries searched (" + searched + ") holds a cell `" + std::string(symText(modName)) +
               "` (IEEE 1364-2005 13.3.1.5)");
      reported = true;
    }
    return found;
  }
  pendingConfig = config;
  pendingConfigPath = std::move(path);
  pendingLiblist = list;
  return found;
}

// 13.3.2 and 13.3.1.3: an instance clause names an instance this configuration binds.
void Elaborator::checkConfigRules() {
  std::vector<uint8_t> active(configs.size(), 0);
  for (const Scope& s : scopes)
    if (s.kind == ScopeKind::Module && s.config != kNone32) active[s.config] = 1;
  for (uint32_t i = 0; i < configs.size(); ++i) {
    if (!active[i]) continue;
    for (const ConfigRule& r : configs[i].rules) {
      if (r.kind != 1 || r.matched) continue;
      auto inside = std::ranges::find_if(
          configBoundElsewhere, [&](const auto& b) { return b.first == i && namesInstance(b.second, r.path, true); });
      if (inside != configBoundElsewhere.end())
        err(DiagId::DigInstanceRule, r.node)
            .arg(shown(r.path))
            .arg("the instance is inside `" + shown(inside->second) +
                 "`, which another config configures (IEEE 1364-2005 13.3.2)");
      else
        sink()
            .report(DiagId::DigWarning, span(r.node))
            .arg("the design has no instance `" + shown(r.path) +
                 "`: this instance clause has no effect (IEEE 1364-2005 13.3.1.3)");
    }
  }
}

}  // namespace vams::elab
