// The connect rules of a design (LRM 7.7): its disciplines, connect modules, connect statements and `resolveto`
// rules, read from the source and checked (VA1404). Used by connect module insertion (connect.cpp).
#pragma once
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "mixed_impl.h"
#include "vams/driver/compilation.h"

namespace vams::mixed {

enum class Dom : uint8_t { None, Cont, Disc };
enum Dir : int { DNone = 0, DIn = 1, DOut = 2, DInout = 3 };

struct DiscInfo {
  Dom dom = Dom::None;
  std::string pot, flow;
};
struct CmPort {
  std::string name;
  int dir = DNone;
  std::string disc;
};
struct ConnectModule {
  uint32_t node = 0;
  std::vector<CmPort> ports;
  std::unordered_set<std::string> params;
};
struct Rule {  // a connect_insertion, effective
  uint32_t node = 0;
  std::string module;
  bool split = false;
  uint32_t params = 0;  // ParamAssigns node (original tokens) or 0
  // the module's continuous and discrete sides, directions and disciplines as the statement makes them
  CmPort cont, disc;
  bool ok = false;
};
struct Resolution {
  uint32_t node = 0;
  std::vector<std::string> discs;
  std::string result;
  bool exclude = false;
};

struct ConnectRules {
  Compilation& c;
  const Ast& ast;
  const TokenStream& ts;
  explicit ConnectRules(Compilation& comp) : c(comp), ast(comp.ast), ts(comp.tokens) {}

  void read();       // reports what is wrong
  bool any = false;  // connect rules or a hierarchy: worth elaborating

  std::unordered_map<std::string, DiscInfo> discs;
  std::vector<Rule> rules;
  std::vector<Resolution> resolutions;
  Dom dom(const std::string& d) const {
    if (d == "$discrete") return Dom::Disc;
    auto it = discs.find(d);
    return it == discs.end() ? Dom::None : it->second.dom;
  }
  bool compatible(const std::string& a, const std::string& b) const;
  // Resolves a set of disciplines of one domain: one, or a resolveto rule (exact, then one
  // that contains them all). `why` gets the reason when there is none.
  bool resolveSet(std::vector<std::string> set, std::string& out, std::string& why, bool& excluded);
  // The rules that bridge a port of discipline `low` (direction `dir`) on a net of `up`.
  std::vector<const Rule*> candidates(const std::string& low, int dir, const std::string& up, bool exact);

  // A name: an escaped identifier is the same name as the plain one (`\logic` is `logic`).
  std::string text(uint32_t tok) const { return std::string(identName(tokenText(ts, c.sm, tok))); }
  NodeKind kind(uint32_t n) const { return ast.kind(NodeId(n)); }
  uint32_t mainTok(uint32_t n) const { return ast.mainToken(NodeId(n)); }
  uint32_t lhs(uint32_t n) const { return ast.lhs(NodeId(n)); }
  std::span<const uint32_t> list(uint32_t n) const { return ast.list(NodeId(n)); }
  uint32_t unwrap(uint32_t n) const {
    while (n && kind(n) == NodeKind::Attributed) n = ast.rhs(NodeId(n));
    return n;
  }
  void errorTok(uint32_t tok, const std::string& msg) {
    c.diags.report(DiagId::ConnectRule, DiagSpan::token(tok)).arg(msg);
  }
  static const char* dirName(int d) {
    return d == DIn ? "input" : d == DOut ? "output" : d == DInout ? "inout" : "no direction";
  }

 private:
  std::unordered_map<std::string, std::pair<std::string, std::string>> natures;  // name -> (units, parent)
  std::unordered_map<std::string, ConnectModule> cms;
  std::unordered_set<std::string> modules;  // ordinary modules
  std::string unitsOf(const std::string& nature, int depth = 0) const;
  void readConnectModule(uint32_t n);
  void readInsert(uint32_t item);
  void readResolve(uint32_t item);
  void checkResolutions();
  static bool tableDirs(int a, int b) {
    return (a == DIn && b == DOut) || (a == DOut && b == DIn) || (a == DInout && b == DInout);
  }
};

}  // namespace vams::mixed
