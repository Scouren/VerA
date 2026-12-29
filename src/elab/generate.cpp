// Generate constructs (IEEE 1364-2005 12.4): loops, conditions and cases, and the names of their blocks.
#include <algorithm>
#include <unordered_set>
#include <utility>

#include "vams/elab/elaborator.h"
#include "vams/elab/eval.h"
#include "vams/lex/lexer.h"
#include "vams/sema/sema.h"

namespace vams::elab {

using TK = TokenKind;

// A block of a conditional construct, or a begin-end in a generate region (`makeScope` false: without a name, no
// scope).
void Elaborator::elabGenBlock(uint32_t scope, uint32_t node, Symbol name, bool makeScope) {
  const uint32_t n = unwrap(node);  // a GenBlock (begin ... end, or `;`) or a single item
  uint32_t inner = scope;
  if (makeScope) {
    inner = newScope(ScopeKind::GenBlock, name, scope, n);
    const uint32_t label = genLabel(n);
    scopes[inner].unnamedGen = label == 0;
    if (!declare(scope, name, Entity{Entity::Scope, inner}, ast.mainToken(NodeId(label ? label : n)), "generate block"))
      return;
  }
  elabGenItems(inner, n);
}

void Elaborator::elabGenItems(uint32_t scope, uint32_t body) {
  if (kind(body) != NodeKind::GenBlock) return elabItem(scope, body, true);
  registerDefparams(scope, ast.list(NodeId(body)));
  elabModuleItems(scope, ast.list(NodeId(body)), true);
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
      case NodeKind::GenIf:  // the names of the blocks, not what is in them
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
        if (!ast.list(NodeId(n)).empty() && kind(ast.list(NodeId(n))[0]) == NodeKind::Label)
          self(self, ast.list(NodeId(n))[0]);
        break;
      case NodeKind::Ident:
      case NodeKind::Declarator:
      case NodeKind::ParamDecl:
      case NodeKind::Label:
      case NodeKind::InstanceBody:
      case NodeKind::FunctionDecl:
      case NodeKind::TaskDecl:
        if (const uint32_t tok = ast.mainToken(NodeId(n));
            tokKind(tok) == TokenKind::Identifier && identName(tokText(tok)).starts_with("genblk"))
          names.push_back(tokSym(tok).v);
        break;
      default: break;
    }
  };
  ast.forEachChild(NodeId(defNode), [&](NodeId ch) { collect(collect, ch.v); });
  return names;
}

// The label of a generate block (a Label node), or 0.
uint32_t Elaborator::genLabel(uint32_t block) const {
  const uint32_t b = unwrap(block);
  if (kind(b) != NodeKind::GenBlock) return 0;
  std::span<const uint32_t> items = ast.list(NodeId(b));
  return !items.empty() && kind(items[0]) == NodeKind::Label ? items[0] : 0;
}

// The name of a block of the generate construct with this number in its scope: its label, or `genblk<n>` with zeros
// before the number until nothing else in the scope is called so (12.4.3).
Symbol Elaborator::genBlockName(uint32_t scope, uint32_t block, uint32_t number) {
  if (const uint32_t label = genLabel(block)) return tokSym(ast.mainToken(NodeId(label)));
  const std::vector<uint32_t>& declared = declaredGenblks(scopes[scope].defNode);
  std::string digits = std::to_string(number);
  for (;; digits.insert(0, "0"))
    if (const Symbol name = strings.intern("genblk" + digits);
        !scopes[scope].names.count(name.v) && !std::ranges::contains(declared, name.v))
      return name;
}

// 12.4.2: the block names of one construct (its alternatives, through directly nested conditionals) are its own: no
// other generate construct of the scope can use them, nor any other declaration, selected for instantiation or not (LRM
// 6.6.2, 6.8). False after an error.
bool Elaborator::claimBlockNames(uint32_t scope, uint32_t node) {
  std::vector<uint32_t> labels;
  auto collect = [&](auto& self, uint32_t body) -> void {
    if (body == 0) return;
    const uint32_t b = unwrap(body);
    if (kind(b) == NodeKind::GenIf) {
      const uint32_t pair = ast.rhs(NodeId(b));
      self(self, ast.extra[pair]);
      self(self, ast.extra[pair + 1]);
    } else if (kind(b) == NodeKind::GenCase) {
      for (uint32_t item : ast.list(NodeId(b))) {
        if (kind(item) == NodeKind::CaseDefault) self(self, ast.lhs(NodeId(item)));
        if (kind(item) == NodeKind::CaseItem && !ast.list(NodeId(item)).empty())
          self(self, ast.list(NodeId(item)).back());
      }
    } else if (const uint32_t label = genLabel(b)) {
      labels.push_back(label);
    }
  };
  const bool loop = kind(node) == NodeKind::GenFor;
  collect(collect, loop ? ast.list(NodeId(node)).back() : node);
  for (uint32_t label : labels) {
    const uint32_t tok = ast.mainToken(NodeId(label)), name = tokSym(tok).v;
    auto [it, fresh] = genConstructOf.emplace(uint64_t(scope) << 32 | name, node);
    if (!fresh && it->second != node) {
      errTok(DiagId::DigGenerateRule, tok)
          .arg("the block name `" + std::string(tokText(tok)) +
               "` is already used by another generate construct of this scope (IEEE 1364-2005 12.4.2)");
      return false;
    }
    if (fresh && !loop && scopes[scope].names.count(name)) {  // (of a loop: reported there)
      errTok(DiagId::SemaRedefinition, tok)
          .arg("generate block")
          .arg(tokText(tok))
          .label("already declared in this scope");
      return false;
    }
  }
  return true;
}

// What a generate-case selects (12.4.2): the first item with an expression that equals the selector, else the default;
// 0: nothing.
uint32_t Elaborator::chosenGenCase(uint32_t scope, uint32_t node) {
  std::span<const uint32_t> items = ast.list(NodeId(node));
  if (items.empty()) return 0;
  const uint32_t errors = sink().errorCount();
  const bool saved = constantContext;
  constantContext = true;
  const std::vector<uint32_t> bound = bindCase(scope, node, true);
  constantContext = saved;
  Value selector, value;
  if (sink().errorCount() != errors || !evalConst(bound[0], selector)) return 0;
  uint32_t chosen = 0, otherwise = 0;
  size_t next = 1;
  for (uint32_t item : items.subspan(1)) {
    if (kind(item) == NodeKind::CaseDefault) otherwise = ast.lhs(NodeId(item));
    if (kind(item) != NodeKind::CaseItem) continue;
    std::span<const uint32_t> parts = ast.list(NodeId(item));
    for (size_t k = 0; k + 1 < parts.size(); ++k) {
      const uint32_t e = bound[next++];
      if (chosen || !evalConst(e, value)) continue;
      if (selector.isReal ? selector.r == value.r : lv::caseEq(selector.v, value.v)) chosen = parts.back();
    }
  }
  return chosen ? chosen : otherwise;
}

// The genvar of a loop generate construct, checked (12.4.1); kNone32 after an error.
uint32_t Elaborator::loopGenvar(uint32_t scope, uint32_t init, uint32_t step) {
  auto refuse = [&](uint32_t tok, const std::string& why) {
    errTok(DiagId::DigGenerateRule, tok).arg(why + " (IEEE 1364-2005 12.4.1)");
    return kNone32;
  };
  const uint32_t target = ast.lhs(NodeId(init)), again = ast.lhs(NodeId(step)), tok = ast.mainToken(NodeId(target));
  if (kind(target) != NodeKind::Ident) {
    err(DiagId::DigGenerateRule, target).arg("the loop variable must be a genvar (IEEE 1364-2005 12.4.1)");
    return kNone32;
  }
  const Entity genvar = lookupLexical(scope, tokSym(tok), nullptr);
  if (genvar.kind != Entity::Genvar)
    return refuse(tok, "`" + std::string(tokText(tok)) + "` is not declared as a genvar");
  if (kind(again) != NodeKind::Ident || tokSym(ast.mainToken(NodeId(again))) != tokSym(tok)) {
    err(DiagId::DigGenerateRule, step)
        .arg("the iteration must assign the genvar of the initialization (IEEE 1364-2005 12.4.1)");
    return kNone32;
  }
  if (genvarLive[genvar.id])
    return refuse(tok, "the genvar `" + std::string(tokText(tok)) + "` is already the index of an enclosing loop");
  return genvar.id;
}

void Elaborator::elabGenerateLoop(uint32_t scope, uint32_t node, uint32_t number) {
  constexpr uint32_t kMaxBlocks = 1000000;
  std::span<const uint32_t> parts = ast.list(NodeId(node));
  const uint32_t init = parts[0], condition = parts[1], step = parts[2], body = unwrap(parts[3]);
  if (kind(init) != NodeKind::Assign || kind(step) != NodeKind::Assign) return;
  const uint32_t genvar = loopGenvar(scope, init, step);
  if (genvar == kNone32) return;
  const uint32_t genvarTok = ast.mainToken(NodeId(ast.lhs(NodeId(init))));
  const Symbol base = genBlockName(scope, body, number);
  if (scopes[scope].names.count(base.v)) {  // the name of the array is taken in the scope
    errTok(DiagId::SemaRedefinition, genvarTok)
        .arg("generate block")
        .arg(symText(base))
        .label("already declared in this scope");
    return;
  }
  int64_t value = 0;
  if (!constInt(scope, ast.rhs(NodeId(init)), value, "the genvar initialization")) return;
  genvarLive[genvar] = 1;
  std::unordered_set<int64_t> seen;
  for (;;) {
    genvarVals[genvar] = value;
    Value goOn;
    if (!constValue(scope, condition, goOn) || !(goOn.isReal ? goOn.r != 0.0 : lv::truth(goOn.v) == Bit::One)) break;
    if (seen.size() >= kMaxBlocks) {
      err(DiagId::DigGenerateRule, node)
          .arg("the loop does not end after " + std::to_string(kMaxBlocks) + " iterations");
      break;
    }
    if (!seen.insert(value).second) {
      err(DiagId::DigGenerateRule, node)
          .arg("the genvar takes the value " + std::to_string(value) + " twice (IEEE 1364-2005 12.4.1)");
      break;
    }
    const Symbol name = strings.intern(std::string(symText(base)) + "[" + std::to_string(value) + "]");
    const uint32_t block = newScope(ScopeKind::GenBlock, name, scope, body);
    scopes[scope].names.emplace(name.v, Entity{Entity::Scope, block});
    scopes[block].unnamedGen = genLabel(body) == 0;
    // Inside the block the genvar is a localparam with the value of this iteration.
    scopes[block].genvarName = tokSym(genvarTok);
    scopes[block].genvarValue = value;
    scopes[block].names.emplace(tokSym(genvarTok).v, Entity{Entity::GenvarValue, block});
    elabGenItems(block, body);
    genvarVals[genvar] = value;
    if (!constInt(scope, ast.rhs(NodeId(step)), value, "the genvar iteration")) break;
  }
  genvarLive[genvar] = 0;
}

void Elaborator::elabGenerate(uint32_t scope, uint32_t node) {
  const uint32_t number = ++genblkCounter[scope];  // every construct of a scope has one (12.4.3)
  const bool nested = std::exchange(nestedConditional, false);
  const NodeKind k = kind(node);
  if (k == NodeKind::GenFor && ast.list(NodeId(node)).size() != 4) return;  // (a syntax error)
  if (!nested && k != NodeKind::GenBlock && !claimBlockNames(scope, node)) return;
  // A conditional construct nested directly in another one (`else if`) does not open a scope of its own (12.4.2): it is
  // evaluated in place.
  auto conditionalBody = [&](uint32_t body) {
    if (body == 0) return;
    const uint32_t b = unwrap(body);
    if (kind(b) == NodeKind::GenIf || kind(b) == NodeKind::GenCase) {
      --genblkCounter[scope];
      nestedConditional = true;
      elabGenerate(scope, b);
    } else {
      elabGenBlock(scope, b, genBlockName(scope, b, number), true);
    }
  };
  switch (k) {
    case NodeKind::GenBlock:  // a begin-end written directly in a generate region (1364-2001 style)
      if (genLabel(node))
        elabGenBlock(scope, node, genBlockName(scope, node, number), true);
      else
        elabGenBlock(scope, node, Symbol(0), false);
      break;
    case NodeKind::GenIf: {
      Value v;
      if (!constValue(scope, ast.lhs(NodeId(node)), v)) break;
      const bool taken = v.isReal ? v.r != 0.0 : lv::truth(v.v) == Bit::One;
      conditionalBody(ast.extra[ast.rhs(NodeId(node)) + (taken ? 0 : 1)]);
      break;
    }
    case NodeKind::GenCase: conditionalBody(chosenGenCase(scope, node)); break;
    case NodeKind::GenFor: elabGenerateLoop(scope, node, number); break;
    default: break;
  }
}

}  // namespace vams::elab
