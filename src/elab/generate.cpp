// Generate constructs (IEEE 1364-2005 12.4): loops, conditions and cases, and the names of their blocks.
#include <algorithm>
#include <unordered_set>

#include "vams/elab/elaborator.h"
#include "vams/elab/eval.h"
#include "vams/lex/lexer.h"
#include "vams/sema/sema.h"

namespace vams::elab {

using TK = TokenKind;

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
