// Flattening an analog hierarchy into one module per top-level instance (hier/flatten.h).
#include "vams/hier/flatten.h"

#include <cmath>
#include <format>
#include <functional>
#include <map>
#include <set>
#include <array>
#include <optional>
#include <unordered_map>
#include <unordered_set>

#include "vams/ast/ast_views.h"
#include "vams/driver/compilation.h"
#include "vams/elab/elaborator.h"
#include "hier_elab.h"
#include "spice.h"
#include "token_extent.h"
#include "vams/diag/render.h"
#include "vams/sim/testbench.h"
#include "../mixed/mixed_impl.h"

namespace vams::hier {
namespace {

using TK = TokenKind;

uint32_t el_unwrap(const Ast& ast, uint32_t n) {
  while (ast.kind(NodeId(n)) == NodeKind::Attributed) n = ast.rhs(NodeId(n));
  return n;
}

// A discipline as written in the source: what compatibility (LRM 3.11) needs.
struct DiscInfo {
  Symbol potential, flow;  // base natures (derived natures followed to their root)
  Symbol potentialAccess, flowAccess;
  bool discrete = false;
  bool known = false;
};

bool showsScope(std::string_view literal) {
  return literal.find("%m") != std::string_view::npos || literal.find("%M") != std::string_view::npos;
}

class Flattener {
 public:
  Flattener(Compilation& comp, HierElab& elaborator, DiagSink& sink)
      : c(comp), el(elaborator), ast(elaborator.ast), ts(elaborator.ts), d(elaborator.design), diags(sink) {}

  bool run(TokenStream& out, std::vector<TokenPatch>& patches);

  bool inFlat(uint32_t scope) const { return mine(scope); }
  // Which scope each analog block of the flat module is of, by its first token (for the VPI).
  std::vector<std::pair<uint32_t, uint32_t>> origins;
  // The nets of module instance or generate block `scope`, for the VPI.
  void recordNets(uint32_t scope, FlatInstance& fi) const {
    {
      for (uint32_t obj : objectsOf_.of(scope)) {
        const elab::Decl& o = d.objects[obj];
        if (o.kind != elab::ObjKind::Net) continue;
        FlatInstance::Net n;
        n.name = std::string(c.strings.str(o.name));
        n.vector = o.hasRange;
        n.implicit = o.implicit;
        if (o.hasRange) {
          n.left = o.range.left, n.right = o.range.right;
          for (int64_t k = n.left;; k += n.left >= n.right ? -1 : 1) {
            n.bits.emplace_back(c.strings.str(bitSym(elemTarget(obj, k))));
            if (k == n.right) break;
          }
        } else {
          n.bits.emplace_back(c.strings.str(bitSym(netTarget(obj))));
        }
        if (o.declTok < ts.size()) {
          const SourceLoc loc = c.sm.spelling(ts.loc(o.declTok));
          n.file = c.sm.fileOf(loc).v;
          n.line = c.sm.lineCol(loc).line;
        }
        fi.nets.push_back(std::move(n));
      }
    }
  }

 private:
  Compilation& c;
  HierElab& el;
  const Ast& ast;
  const TokenStream& ts;
  elab::Design& d;
  DiagSink& diags;

  TokenStream* out_ = nullptr;
  std::vector<TokenPatch>* patches_ = nullptr;
  uint32_t top_ = 0;
  std::string topPath_;
  std::vector<uint32_t> joined_;  // the other top-level modules that belong to its flat module (joinTops)
  std::unordered_map<uint32_t, std::vector<uint32_t>> joins_;  // top -> the tops its hierarchy names
  std::vector<uint32_t> topOf_;                                // per scope: the top-level module it is below
  std::vector<uint32_t> writer_;  // per top-level module: the top whose flat module holds it, last of all
  // Whether the scope is in the flat module being written.
  bool mine(uint32_t scope) const { return writer_[topOf_[scope]] == top_; }
  // What each top-level module has of something (ascending numbers), and what the flat module being written has of it.
  using ByTop = std::unordered_map<uint32_t, std::vector<uint32_t>>;
  std::vector<uint32_t> ofFlat(const ByTop& by) const {
    std::vector<uint32_t> all;
    auto take = [&](uint32_t top) {
      if (auto at = by.find(top); at != by.end()) all.insert(all.end(), at->second.begin(), at->second.end());
    };
    take(top_);
    for (uint32_t t : joined_) take(t);
    if (!joined_.empty()) std::ranges::sort(all);
    return all;
  }
  ByTop scopesOf_;
  elab::RowsByScope objectsOf_, paramsOf_;

  // Port binding: a child's port net is the net its parent connects to it.
  static constexpr int64_t kWhole = INT64_MIN;  // no element of a vector net (a declared index may be negative)
  struct Alias {
    uint32_t obj = kNone32;  // kNone32: the object is a net of its own
    int64_t index = kWhole;  // an element of a vector net (declared index), or kWhole for all of it
    auto operator<=>(const Alias&) const = default;
  };
  struct NetRef {  // a flat net, or an element of one
    Symbol net;
    int64_t index = kWhole;
  };
  std::vector<Alias> alias_;
  std::unordered_map<uint32_t, Symbol> classDisc_;  // representative net -> discipline of the class
  std::map<std::pair<uint32_t, int64_t>, std::vector<Symbol>>
      bitDisc_;  // ... and of the segments on one bit of a vector net
  std::unordered_map<uint32_t, std::vector<Symbol>>
      segDisc_;                                   // representative net -> the disciplines of its segments (LRM 7.2.4)
  std::unordered_map<uint32_t, DiscInfo> discs_;  // discipline Symbol -> what it binds
  std::unordered_map<uint32_t, uint32_t> natureParent_;  // nature Symbol -> parent nature Symbol
  std::unordered_set<uint32_t> flowAccess_;              // access functions of natures bound as a flow
  std::unordered_set<uint32_t> potentialAccess_;         // ... as a potential
  // Contributions, for the rules that span instances.
  struct Source {
    std::string branch;
    Symbol a, b;  // flat names; b invalid: ground
    bool potential = false, hier = false, named = false;
    uint32_t owner = 0, node = 0;
    bool resolved = false;                // accessCall knew its nets
    bool tied = false, reversed = false;  // to a tied branch (TiedBranch), written against its direction
  };
  std::vector<Source> sources_;
  bool recordSources_ = false;
  // Whether any access names nets of another instance: only then can contributions meet
  // across instances, and only then are `sources_` recorded.
  bool hierAccesses_ = false;
  struct Access {
    Symbol a, b;  // flat nets; b invalid: ground
    uint32_t owner;
    bool potential, contribution;
    Symbol disc;
    bool hierProbe;  // decided once every contribution is known
    uint32_t writer, target;
  };
  std::set<std::pair<uint32_t, uint64_t>> writerContributes_;  // (instance, pairKey)
  std::set<std::pair<uint32_t, uint32_t>> usedGenvars_;        // (scope, genvar) read by analog behaviour
  std::vector<Access> accesses_;
  struct Iso {
    Symbol net, replaced;  // the instance's own net, and the net of the pair it stands for (invalid: ground)
    Symbol disc;
    uint32_t loc;
  };
  std::map<std::pair<uint32_t, uint64_t>, Iso> iso_;  // by (instance, pairKey)
  std::vector<const Iso*> isoOrder_;                  // ... in order of the instance and the names of the nets
  // A branch to a `ground` net is the branch to the reference: (out, gnd) is (out).
  std::unordered_set<uint32_t> groundNets_;  // flat names of ground nets
  std::unordered_set<uint32_t> groundObjs_;  // the declarations that say `ground`
  // A branch between two terminals of an instance that its parent connects to one net (a
  // diode-connected transistor) or to ground: a named branch of the flat module from the node to
  // itself. Its potential is 0 and its flow the instance's own. (LRM 4.4 refuses V(n, n) as a
  // module writes it, not what a connection makes of V(d, g).)
  struct TiedBranch {
    Symbol name;
    NetRef a, b;
    bool two;
    uint32_t loc;
  };
  std::map<std::pair<uint32_t, std::array<Alias, 2>>, TiedBranch> tied_;  // by the instance and the terminals
  // The nets of a branch as a pair without direction: ground second, else in order of the names.
  std::pair<Symbol, Symbol> pairOf(Symbol a, Symbol b) const {
    if (!groundNets_.empty()) {
      if (groundNets_.count(a.v)) a = Symbol();
      if (groundNets_.count(b.v)) b = Symbol();
    }
    if (!a.valid() || (b.valid() && c.strings.str(b) < c.strings.str(a))) std::swap(a, b);
    return {a, b};
  }
  static uint64_t keyOf(std::pair<Symbol, Symbol> p) { return (uint64_t(p.first.v) << 32) | p.second.v; }
  uint64_t pairKey(Symbol a, Symbol b) const { return keyOf(pairOf(a, b)); }
  std::vector<std::pair<Symbol, uint32_t>>
      groundsBelow_;  // those a scope below the top declares ground (LRM 3.6.4), and where
  void readGroundNets() {
    groundNets_.clear();
    groundObjs_.clear();
    groundsBelow_.clear();
    auto read = [&](uint32_t s) {
      auto item = [&](auto&& self, uint32_t written) -> void {
        const uint32_t node = el.unwrap(written);
        const NodeKind k = ast.kind(NodeId(node));
        if (k == NodeKind::GenerateRegion) {
          for (uint32_t ch : ast.list(NodeId(node))) self(self, ch);
          return;
        }
        if (k != NodeKind::NetDecl || ts.kind(ast.mainToken(NodeId(node))) != TK::KwGround) return;
        for (uint32_t ch : ast.list(NodeId(node))) {
          if (ast.kind(NodeId(ch)) != NodeKind::Ident) continue;
          const uint32_t tok = ast.mainToken(NodeId(ch));
          elab::Entity e = d.member(s, el.tokSym(tok));
          if (e.kind != elab::Entity::Object) continue;
          auto add = [&](const Alias& t) {
            const Symbol flat = bitSym(t);
            if (groundNets_.insert(flat.v).second && s != top_) groundsBelow_.emplace_back(flat, tok);
          };
          const elab::Decl& o = d.objects[e.id];
          groundObjs_.insert(e.id);
          if (!o.hasRange)
            add(netTarget(e.id));
          else
            for (int64_t b = o.range.left;; b += o.range.left >= o.range.right ? -1 : 1) {
              add(elemTarget(e.id, b));
              if (b == o.range.right) break;
            }
        }
      };
      const NodeId def(d.scopes[s].defNode);
      if (const NodeKind k = ast.kind(def); k == NodeKind::Module || k == NodeKind::GenBlock)
        for (uint32_t it : ast.list(def)) item(item, it);
      else
        item(item, def.v);
    };
    read(top_);
    for (uint32_t s : ofFlat(scopesOf_))
      if (const elab::ScopeKind k = d.scopes[s].kind;
          s != top_ && d.scopes[s].defNode && (k == elab::ScopeKind::Module || k == elab::ScopeKind::GenBlock))
        read(s);
  }
  void isolateBranches();
  std::unordered_map<uint32_t, uint32_t> accessOf_;    // nature Symbol -> access function Symbol
  std::unordered_map<uint32_t, std::string> unitsOf_;  // nature Symbol -> its `units` (as written)
  std::vector<std::pair<Symbol, uint32_t>>
      pendingDerived_;  // `nature n : disc.flow`: resolved once disciplines are read
  std::unordered_map<uint64_t, std::vector<uint32_t>> byDef_, byInst_;
  // Table 9-29's values of one system parameter at a scope: the constant part `c` and the
  // terms that depend on parameters (a card or a psweep may change them, so they are
  // written out as expressions): positions add (c + terms), the angle adds modulo 360,
  // flips and $mfactor multiply (c * terms). A term is a value expression read in its
  // scope, or (value 0) the top-level module's own `$xposition` (`$angle`, ...), which a
  // card sets through an alias.
  struct GeoTerm {
    uint32_t value = 0, scope = 0;
  };
  struct Geo {
    double c = 0;
    std::vector<GeoTerm> terms;
  };
  using GeoSet = std::array<Geo, 6>;  // $mfactor, $xposition, $yposition, $angle, $hflip, $vflip
  static GeoSet identityGeo() {
    GeoSet g;
    g[0].c = g[4].c = g[5].c = 1;
    return g;
  }
  std::vector<GeoSet> sys_;  // per module or paramset scope
  const Geo* geoOf(uint32_t scope, int which) const {
    uint32_t s = d.scopes[scope].module;
    return s < sys_.size() ? &sys_[s][which] : nullptr;
  }
  // Writes a value of Table 9-29 as an expression.
  void emitGeo(const Geo& g, int which, uint32_t loc) {
    if (g.terms.empty()) {
      realLit(g.c, loc);
      return;
    }
    static constexpr std::string_view kNames[] = {"$mfactor", "$xposition", "$yposition", "$angle", "$hflip", "$vflip"};
    bool product = which == 0 || which >= 4;
    auto body = [&] {
      push(TK::LParen, loc);
      realLit(g.c, loc);
      for (const GeoTerm& t : g.terms) {
        push(product ? TK::Star : TK::Plus, loc);
        push(TK::LParen, loc);
        if (t.value == 0) {
          uint32_t k = push(TK::SystemIdentifier, loc);
          patches_->push_back(TokenPatch{k, c.strings.intern(kNames[which]).v});
        } else {
          ReplList saved;  // inside another item's replacement: keep its own
          std::swap(saved, repl_);
          auto [a, b] = exprExtent(t.value);
          collect(t.value, t.scope);
          emitRange(a, b);
          std::swap(saved, repl_);
        }
        push(TK::RParen, loc);
      }
      push(TK::RParen, loc);
    };
    if (which != 3) {
      body();
      return;
    }
    // (s - 360 * floor(s / 360)): the sum modulo 360 (Table 9-29)
    push(TK::LParen, loc);
    body();
    push(TK::Minus, loc);
    realLit(360.0, loc);
    push(TK::Star, loc);
    name("floor", loc);
    push(TK::LParen, loc);
    body();
    push(TK::Slash, loc);
    realLit(360.0, loc);
    push(TK::RParen, loc);
    push(TK::RParen, loc);
  }

  // Replacements of token ranges while one item is copied (outermost first per token).
  // Most are a name, a bit of a net or a number: plain data. `call` does the others.
  struct Emit {
    enum Kind : uint8_t { None, Name, NetBit, Int } kind = None;
    Symbol name;
    int64_t value = 0;
  };
  struct Repl {
    uint32_t tok, end;  // the tokens [tok, end] ...
    uint32_t loc = 0;   // ... become `what`, located at `loc`
    Emit what;
    std::function<void(size_t level)> call;
  };
  // The replacements of the item being copied, by first token, in the order they were made.
  class ReplList {
   public:
    void add(Repl r) {
      sorted_ = sorted_ && (list_.empty() || list_.back().tok <= r.tok);
      list_.push_back(std::move(r));
    }
    void addFirst(Repl r) { list_.insert(list_.begin() + static_cast<ptrdiff_t>(from(r.tok)), std::move(r)); }
    size_t from(uint32_t tok) {  // the first one at or after `tok`
      if (!sorted_) {
        std::ranges::stable_sort(list_, {}, &Repl::tok);
        sorted_ = true;
      }
      return static_cast<size_t>(std::ranges::lower_bound(list_, tok, {}, &Repl::tok) - list_.begin());
    }
    size_t size() const { return list_.size(); }
    const Repl& operator[](size_t i) const { return list_[i]; }
    void clear() {
      list_.clear();
      sorted_ = true;
    }

   private:
    std::vector<Repl> list_;
    bool sorted_ = true;
  };
  ReplList repl_;
  void replace(uint32_t tok, uint32_t end, std::function<void(size_t)> call) {
    repl_.add(Repl{tok, end, tok, {}, std::move(call)});
  }
  void replace(uint32_t tok, uint32_t end, uint32_t loc, Emit what) {
    if (what.kind != Emit::None) repl_.add(Repl{tok, end, loc, what, nullptr});
  }

  enum class Pass { Params, Nets, Decls, Behaviour };
  bool quietDiags_ = false;  // the second walk of the behaviour: its diagnostics were reported by the first
  DiagSink scratch_;
  DiagSink& sink() { return quietDiags_ ? scratch_ : diags; }
  bool inAnalog_ = false;      // copying analog behaviour: nets need a discipline of their own
  bool inParamValue_ = false;  // copying a parameter's default: no hierarchical names
  bool failed_ = false;
  void rule(uint32_t node, std::string msg) {
    sink().report(DiagId::HierRule, el.span(node)).arg(std::move(msg));
    failed_ = true;
  }

  // ---- tokens out ----
  uint32_t push(TK k, uint32_t locTok) {
    out_->toks.push(k, ts.loc(std::min(locTok, ts.size() - 1)).raw);
    return out_->size() - 1;
  }
  void copy(uint32_t t) { out_->toks.push(ts.kind(t), ts.loc(t).raw); }
  void copy(uint32_t first, uint32_t end) {  // [first, end)
    const uint32_t at = out_->toks.grow(end - first);
    std::copy_n(ts.toks.col<TokenStream::Kind>() + first, end - first, out_->toks.col<TokenStream::Kind>() + at);
    std::copy_n(ts.toks.col<TokenStream::Loc>() + first, end - first, out_->toks.col<TokenStream::Loc>() + at);
  }
  void name(Symbol s, uint32_t locTok) {
    uint32_t t = push(TK::Identifier, locTok);
    patches_->push_back(TokenPatch{t, s.v});
  }
  void name(std::string_view s, uint32_t locTok) { name(c.strings.intern(s), locTok); }
  void net(NetRef n, uint32_t locTok) {
    name(n.net, locTok);
    if (n.index == kWhole) return;
    push(TK::LBracket, locTok);
    intLit(n.index, locTok);
    push(TK::RBracket, locTok);
  }
  void emit(const Emit& e, uint32_t locTok) {
    switch (e.kind) {
      case Emit::None: break;
      case Emit::Name: name(e.name, locTok); break;
      case Emit::NetBit: net(NetRef{e.name, e.value}, locTok); break;
      case Emit::Int: intLit(e.value, locTok); break;
    }
  }
  void intLit(int64_t v, uint32_t locTok) {
    if (v < 0) {
      push(TK::LParen, locTok);
      push(TK::Minus, locTok);
    }
    uint32_t t = push(TK::IntLiteral, locTok);
    patches_->push_back(TokenPatch{t, c.pool.getInt(v < 0 ? -v : v).v});
    if (v < 0) push(TK::RParen, locTok);
  }
  void stringLit(const std::string& v, uint32_t locTok) {
    uint32_t t = push(TK::StringLiteral, locTok);
    patches_->push_back(TokenPatch{t, c.pool.getString(c.strings.intern(v)).v});
  }
  void realLit(double v, uint32_t locTok) {
    if (v < 0 || std::signbit(v)) {
      push(TK::LParen, locTok);
      push(TK::Minus, locTok);
    }
    uint32_t t = push(TK::RealLiteral, locTok);
    patches_->push_back(TokenPatch{t, c.pool.getReal(std::fabs(v)).v});
    if (v < 0 || std::signbit(v)) push(TK::RParen, locTok);
  }

  // Copies tokens [a, b], applying the replacements (skipping the first `skip` at a).
  void emitRange(uint32_t a, uint32_t b, size_t skip = 0) {
    size_t i = repl_.from(a);
    for (uint32_t t = a; t <= b;) {
      while (i < repl_.size() && repl_[i].tok < t) ++i;
      const size_t k = i + (t == a ? skip : 0);
      if (k < repl_.size() && repl_[k].tok == t) {
        const Repl& r = repl_[k];
        const uint32_t end = r.end;
        if (r.call)
          r.call(k - i);
        else
          emit(r.what, r.loc);
        t = end + 1;
        continue;
      }
      while (i < repl_.size() && repl_[i].tok == t) ++i;
      const uint32_t next = i < repl_.size() ? std::min(repl_[i].tok, b + 1) : b + 1;
      copy(t, next);
      t = next;
    }
  }

  // ---- token extents ----
  uint32_t nextSemi(uint32_t t) const {
    while (t + 1 < ts.size() && ts.kind(t) != TK::Semi) ++t;
    return t;
  }
  uint32_t forward(uint32_t t, TK k) const {
    while (t + 1 < ts.size() && ts.kind(t) != k) ++t;
    return t;
  }
  uint32_t backward(uint32_t t, TK k) const {
    while (t > 0 && ts.kind(t) != k) --t;
    return t;
  }
  uint32_t matching(uint32_t t, TK open, TK close) const {  // t is at `open`
    int depth = 0;
    for (; t + 1 < ts.size(); ++t) {
      if (ts.kind(t) == open)
        ++depth;
      else if (ts.kind(t) == close && --depth == 0)
        return t;
    }
    return t;
  }
  uint32_t matchingEnd(uint32_t t) const {  // from a `begin` to its `end`
    t = forward(t, TK::KwBegin);
    return matching(t, TK::KwBegin, TK::KwEnd);
  }
  uint32_t matchingEndcase(uint32_t t) const {
    int depth = 0;
    for (; t + 1 < ts.size(); ++t) {
      TK k = ts.kind(t);
      if (k == TK::KwCase || k == TK::KwCasex || k == TK::KwCasez)
        ++depth;
      else if (k == TK::KwEndcase && --depth == 0)
        return t;
    }
    return t;
  }
  TokenExtents extents_{ast, ts};
  uint32_t firstToken(NodeId n) const { return extents_.subtree(n.v).first; }
  uint32_t lastToken(NodeId n) const { return extents_.subtree(n.v).last; }
  TokenExtent exprExtent(uint32_t node) const { return extents_.expression(node); }
  uint32_t stmtEnd(uint32_t node) const {
    if (node == 0) return 0;
    NodeId n(node);
    switch (ast.kind(n)) {
      case NodeKind::Block:
      case NodeKind::ParBlock: {
        uint32_t m = ast.mainToken(n);
        if (ts.kind(m) == TK::Semi) return m;
        if (ast.kind(n) == NodeKind::ParBlock) return forward(m, TK::KwJoin);
        return matchingEnd(m);
      }
      case NodeKind::If: return stmtEnd(ast.rhs(n));
      case NodeKind::IfElse: return stmtEnd(ast.pairSecond(ast.rhs(n)).v);
      case NodeKind::Case: return matchingEndcase(ast.mainToken(n));
      case NodeKind::For: return stmtEnd(ast.list(n).back());
      case NodeKind::While:
      case NodeKind::Repeat:
      case NodeKind::DelayStmt:
      case NodeKind::Wait:
      case NodeKind::EventStmt:
      case NodeKind::Attributed:
        if (ast.rhs(n) == 0) return nextSemi(lastToken(n));
        return stmtEnd(ast.rhs(n));
      case NodeKind::Forever: return stmtEnd(ast.lhs(n));
      default: return nextSemi(lastToken(n));
    }
  }
  // The last token of a module item (declarations end in `;`, blocks in their keyword).
  uint32_t itemEnd(uint32_t node) const {
    NodeId n(node);
    switch (ast.kind(n)) {
      case NodeKind::Attributed: return itemEnd(ast.rhs(n));
      case NodeKind::FunctionDecl: return forward(ast.mainToken(n), TK::KwEndfunction);
      case NodeKind::TaskDecl: return forward(ast.mainToken(n), TK::KwEndtask);
      case NodeKind::AnalogBlock:
      case NodeKind::InitialBlock: return stmtEnd(ast.lhs(n));
      case NodeKind::AlwaysBlock: return stmtEnd(ast.rhs(n));
      case NodeKind::GenerateRegion: return forward(lastToken(n), TK::KwEndgenerate);
      case NodeKind::GenBlock: {
        uint32_t m = ast.mainToken(n);
        if (ts.kind(m) == TK::Semi) return m;
        return matchingEnd(m);
      }
      case NodeKind::GenFor: return itemEnd(ast.list(n).back());
      case NodeKind::GenIf: {
        uint32_t e = ast.pairSecond(ast.rhs(n)).v;
        return itemEnd(e ? e : ast.pairFirst(ast.rhs(n)).v);
      }
      case NodeKind::GenCase: return matchingEndcase(ast.mainToken(n));
      default: return nextSemi(lastToken(n));
    }
  }
  // The first token of a module item that is not an Attributed wrapper.
  uint32_t itemStart(uint32_t node) const {
    NodeId n(node);
    uint32_t first = firstToken(n);
    switch (ast.kind(n)) {
      case NodeKind::BranchDecl:
      case NodeKind::BranchArray: return backward(first, TK::KwBranch);
      case NodeKind::FunctionDecl: {
        if (ts.kind(first) == TK::KwAnalog || ts.kind(first) == TK::KwFunction) return first;
        uint32_t f = backward(first, TK::KwFunction);
        return f > 0 && ts.kind(f - 1) == TK::KwAnalog ? f - 1 : f;
      }
      case NodeKind::AnalogBlock: return backward(first, TK::KwAnalog);
      case NodeKind::AliasParam: return backward(first, TK::KwAliasparam);
      case NodeKind::InitialBlock: return backward(first, TK::KwInitial);
      case NodeKind::AlwaysBlock: return backward(first, TK::KwAlways);
      case NodeKind::ContinuousAssign:
      case NodeKind::AssignGroup: return backward(first, TK::KwAssign);
      default: return std::min(first, ast.mainToken(n));
    }
  }

  // ---- names ----
  std::string_view relPath(uint32_t scope) const {
    std::string_view p = d.scopes[scope].path;
    if (!el.psPath.empty())
      if (auto ps = el.psPath.find(scope); ps != el.psPath.end()) p = ps->second;
    if (!joined_.empty() && !(p.starts_with(topPath_) && (p.size() == topPath_.size() || p[topPath_.size()] == '.')))
      return p;  // of another top: its own path
    return p.size() <= topPath_.size() ? std::string_view() : p.substr(topPath_.size() + 1);
  }
  // The flat module's name of `s` declared in `scope`.
  mutable std::string scratchName_;
  Symbol flatSym(uint32_t scope, Symbol s) const {
    std::string_view r = relPath(scope), n = c.strings.str(s);
    if (r.empty()) return s;
    scratchName_.assign(r).push_back('.');
    // A name that is itself an escaped identifier with a period (`\x.y `) must not
    // become the path of a net of a child named x: it keeps its escape.
    if (n.find_first_of(".\\ ") != std::string_view::npos)
      scratchName_.append("\\").append(n).push_back(' ');
    else
      scratchName_.append(n);
    return c.strings.intern(scratchName_);
  }
  std::string flatName(uint32_t scope, Symbol s) const { return std::string(c.strings.str(flatSym(scope, s))); }
  bool inRoutine(uint32_t scope) const {
    elab::ScopeKind k = d.scopes[scope].kind;
    return k == elab::ScopeKind::Function || k == elab::ScopeKind::Task;
  }
  Alias netTarget(uint32_t obj) const { return elemTarget(obj, kWhole); }
  // The net (and element) bit `index` of `obj` is, through the port connections: a whole
  // alias keeps the index, a scalar port connected to a bit takes that bit, and a vector
  // port whose bits connect to different nets (`elems_`) maps each bit.
  Alias elemTarget(uint32_t obj, int64_t index) const {
    Alias r{obj, index};
    for (int guard = 0; guard < 4096; ++guard) {
      if (r.index != kWhole)
        if (auto it = elems_.find(r.obj); it != elems_.end()) {
          int64_t off = d.objects[r.obj].range.offset(r.index);
          if (off < 0 || off >= static_cast<int64_t>(it->second.size())) break;
          const Alias next = it->second[static_cast<size_t>(off)];
          if (next.obj == r.obj && next.index == r.index)
            break;  // a bit of its own (a port expression names only others)
          r = next;
          continue;
        }
      const Alias& a = alias_[r.obj];
      if (a.obj == kNone32) break;
      if (r.index == kWhole) r.index = a.index;
      r.obj = a.obj;
    }
    return r;
  }
  // The bits a port of instance `sc` gets from its connection, most significant first. The instances of an array
  // (LRM 6.2.2, IEEE 1364-2005 7.1.6) share a connection as wide as all their ports together, its left-most bits
  // for the left-most instance: the lists are made once and kept until the next array.
  bool connectedBits(const elab::Scope& sc, uint32_t actual, size_t width, std::vector<Alias>& out, std::string& why) {
    if (sc.arrayCount <= 1) return actualBits(sc.parent, actual, out, why);
    if (sharedBy_ != std::pair(sc.parent, sc.instNode)) sharedBy_ = {sc.parent, sc.instNode}, shared_.clear();
    std::vector<Alias>& all = shared_[actual];
    if (all.empty() && !actualBits(sc.parent, actual, all, why)) return shared_.erase(actual), false;
    if (all.size() == width || all.size() != width * sc.arrayCount) return out = all, true;
    const auto from = all.begin() + static_cast<std::ptrdiff_t>(width * sc.arrayPos);
    out.assign(from, from + static_cast<std::ptrdiff_t>(width));
    return true;
  }
  std::pair<uint32_t, uint32_t> sharedBy_{kNone32, kNone32};  // the array: its parent, its syntax node
  std::unordered_map<uint32_t, std::vector<Alias>> shared_;   // connection -> its bits
  // The bits a port connection names, most significant first: a net (all its bits), a bit,
  // a part-select (`[a:b]`, `[b +: w]`, `[b -: w]`) or a concatenation of these (LRM 6.5.7).
  bool actualBits(uint32_t scope, uint32_t node, std::vector<Alias>& out, std::string& why) {
    node = el.unwrap(node);
    NodeId n(node);
    NodeKind k = ast.kind(n);
    if (k == NodeKind::Concat) {
      for (uint32_t ch : ast.list(n))
        if (!actualBits(scope, ch, out, why)) return false;
      return true;
    }
    uint32_t base = k == NodeKind::RangeSelect ? ast.lhs(n) : node;
    NodeKind bk = ast.kind(NodeId(base));
    if (bk != NodeKind::Ident && bk != NodeKind::Member && bk != NodeKind::Index) return why = "an expression", false;
    std::vector<elab::Elaborator::PathComp> comps;
    el.flattenPath(base, comps);
    size_t used = 0;
    uint32_t found = kNone32;
    ++el.quiet;
    elab::Entity e = el.resolvePath(scope, comps, used, &found);
    --el.quiet;
    if (e.kind != elab::Entity::Object || d.objects[e.id].kind != elab::ObjKind::Net)
      return why = "it must be connected to a net", false;
    const elab::Decl& net = d.objects[e.id];
    auto inRange = [&](int64_t v) {
      return net.hasRange && net.range.offset(v) >= 0;
    };
    if (used + 1 == comps.size() && comps.back().isIndex) {
      if (k == NodeKind::RangeSelect) return why = "a part-select of a bit", false;
      int64_t v = 0;
      if (!el.constInt(scope, comps.back().node, v, "a port connection index")) return why = "", false;
      if (!inRange(v))
        return why = "the index " + std::to_string(v) + " is outside the range of `" +
                     std::string(c.strings.str(net.name)) + "`",
               false;
      out.push_back(Alias{e.id, v});
      return true;
    }
    if (used != comps.size()) return why = "this port connection", false;
    if (k != NodeKind::RangeSelect) {
      if (!net.hasRange) {
        out.push_back(Alias{e.id, kWhole});
        return true;
      }
      int64_t step = net.range.left >= net.range.right ? -1 : 1;
      for (int64_t i = net.range.left;; i += step) {
        out.push_back(Alias{e.id, i});
        if (i == net.range.right) break;
      }
      return true;
    }
    if (!net.hasRange)
      return why = "`" + std::string(c.strings.str(net.name)) + "` is a scalar net and cannot be selected", false;
    int64_t a = 0, b = 0;
    if (!el.constInt(scope, ast.pairFirst(ast.rhs(n)).v, a, "a part-select bound") ||
        !el.constInt(scope, ast.pairSecond(ast.rhs(n)).v, b, "a part-select bound"))
      return why = "", false;
    bool down = net.range.left >= net.range.right;
    TK op = ts.kind(ast.mainToken(n));
    if (op == TK::PlusColon || op == TK::MinusColon) {  // IEEE 1364-2005 5.2.1
      if (b <= 0) return why = "the width of an indexed part-select is positive", false;
      int64_t lo = op == TK::PlusColon ? a : a - b + 1, hi = lo + b - 1;
      a = down ? hi : lo;
      b = down ? lo : hi;
    }
    if (!inRange(a) || !inRange(b))
      return why = "the part-select is outside the range of `" + std::string(c.strings.str(net.name)) + "`", false;
    if ((a >= b) != down && a != b)
      return why = "the part-select runs against the range of `" + std::string(c.strings.str(net.name)) + "`", false;
    for (int64_t i = a;; i += (b >= a ? 1 : -1)) {
      out.push_back(Alias{e.id, i});
      if (i == b) break;
    }
    return true;
  }
  // A bit a port expression names (LRM 6.5.1) is the net bit outside; the vector's other bits
  // stay nets of the instance.
  void joinBit(const Alias& in, const Alias& out) {
    if (in.index == kWhole) {
      alias_[in.obj] = out;
      return;
    }
    const elab::Dim& range = d.objects[in.obj].range;
    std::vector<Alias>& bits = elems_[in.obj];
    if (bits.empty())
      for (int64_t k = 0; k < static_cast<int64_t>(range.size()); ++k)
        bits.push_back(Alias{in.obj, range.left >= range.right ? range.right + k : range.right - k});
    bits[static_cast<size_t>(range.offset(in.index))] = out;
  }
  bool ownBits(uint32_t obj) const {  // a vector some of whose bits are nets of their own
    auto it = elems_.find(obj);
    return it != elems_.end() && std::ranges::any_of(it->second, [&](const Alias& a) { return a.obj == obj; });
  }
  // Ports of an instance that reads its own port flow `I(<p>)` inside (LRM 5.4.3): such a
  // port is a net of its own, joined to the net outside (the value) by a 0 V source.
  std::unordered_map<uint32_t, Alias> portFlowIso_;
  void findPortFlowReads();
  uint32_t branchPortOf(uint32_t hierCall, uint32_t scope);
  std::set<uint32_t>
      usedBuses_;  // vector ports named as such in this flat module although their bits are different nets
  std::unordered_map<uint32_t, std::vector<Alias>>
      elems_;                            // vector port -> per bit (offset from the LSB) the net bit it is
  mutable std::vector<Symbol> netSyms_;  // per object: its flat name under topPath_, once asked for
  mutable std::vector<uint32_t> named_;  // the objects that have one
  Symbol netSym(uint32_t obj) const {
    if (netSyms_.empty()) netSyms_.resize(d.objects.size());
    Symbol& s = netSyms_[obj];
    if (!s.valid()) s = flatSym(d.objects[obj].scope, d.objects[obj].name), named_.push_back(obj);
    return s;
  }
  std::string netName(uint32_t obj) const { return std::string(c.strings.str(netSym(obj))); }
  NetRef netRef(const Alias& t) const { return NetRef{netSym(t.obj), t.index}; }
  Symbol bitSym(const Alias& t) const {  // `net` or `net[index]` as one name
    if (t.index == kWhole) return netSym(t.obj);
    const Symbol bit = c.strings.intern(netName(t.obj) + "[" + std::to_string(t.index) + "]");
    bits_[bit.v] = netRef(t);
    return bit;
  }
  mutable std::unordered_map<uint32_t, NetRef> bits_;  // what bitSym() made a name for
  // A net or a bit by the name bitSym() gives it.
  void netNamed(Symbol s, uint32_t locTok) {
    auto bit = bits_.find(s.v);
    net(bit == bits_.end() ? NetRef{s, kWhole} : bit->second, locTok);
  }

  static Emit nameUnless(Symbol orig, Symbol s) { return s == orig ? Emit{} : Emit{Emit::Name, s, 0}; }
  // What a simple name means where it is read: what replaces it, or None.
  Emit entityEmitter(elab::Entity e, uint32_t found, Symbol orig) {
    auto nameEmitter = [&](Symbol s) {
      return nameUnless(orig, s);
    };
    switch (e.kind) {
      case elab::Entity::Object: {
        const elab::Decl& o = d.objects[e.id];
        if (found != kNone32 && inRoutine(found)) {
          uint32_t r = d.scopes[found].routine;
          if (r != kNone32 && d.routines[r].result == e.id)
            return nameEmitter(flatSym(d.scopes[d.routines[r].scope].parent, d.routines[r].name));
          return {};  // a formal or a local of a function keeps its name
        }
        if (o.kind == elab::ObjKind::Net) {
          if (elems_.count(e.id)) {  // the bits are different nets: sema reads the name as that list (FlatBus)
            usedBuses_.insert(e.id);
            return nameEmitter(netSym(e.id));
          }
          Alias t = netTarget(e.id);
          if (t.index == kWhole) return nameEmitter(netSym(t.obj));
          return Emit{Emit::NetBit, netSym(t.obj), t.index};
        }
        return nameEmitter(netSym(e.id));
      }
      case elab::Entity::Param: return nameEmitter(flatSym(d.params[e.id].scope, d.params[e.id].name));
      case elab::Entity::
          Genvar: {  // a genvar as the index of an analog `for` (unrolled): an integer of the flat module
        if (recordSources_) usedGenvars_.insert({found, orig.v});
        return Emit{Emit::Name, flatSym(found, orig), 0};
      }
      case elab::Entity::GenvarValue: return Emit{Emit::Int, Symbol(), d.scopes[e.id].genvarValue};
      case elab::Entity::Branch: return nameEmitter(flatSym(d.branches[e.id].scope, d.branches[e.id].name));
      case elab::Entity::Function:
      case elab::Entity::Task: {
        const elab::Routine& r = d.routines[e.id];
        return nameEmitter(flatSym(d.scopes[r.scope].parent, r.name));
      }
      default: return {};
    }
  }
  void replaceToken(uint32_t tok, Emit what) { replace(tok, tok, tok, what); }
  bool inFunction(uint32_t scope) const {
    for (; scope != kNone32; scope = d.scopes[scope].parent)
      if (d.scopes[scope].kind == elab::ScopeKind::Function) return true;
    return false;
  }
  void resolveIdent(uint32_t scope, uint32_t tok) {
    uint32_t found = kNone32;
    Symbol s = el.tokSym(tok);
    elab::Entity e = d.lookupLexical(scope, s, &found);
    // A paramset variable of the same name hides the module's own from outside only (LRM
    // 6.4.3): inside the module the name is the module's declaration.
    if (e.kind == elab::Entity::Object && found != kNone32 && d.objects[e.id].scope != found &&
        d.scopes[found].kind == elab::ScopeKind::Module)
      for (uint32_t o : objectsOf_.of(found))
        if (d.objects[o].name == s) {
          e.id = o;
          break;
        }
    checkBehaviouralNet(e, tok);
    if (e.kind == elab::Entity::Genvar && !liveGenvars_.count(e.id)) {
      if (inFunction(scope))
        sink()
            .report(DiagId::SemaFunctionScope, DiagSpan::token(tok))
            .arg("genvar")
            .arg(c.strings.str(s))
            .label("an analog function reads its own variables and arguments, and parameters (LRM 4.7.1)");
      else
        sink()
            .report(DiagId::HierRule, DiagSpan::token(tok))
            .arg("the genvar `" + std::string(c.strings.str(s)) +
                 "` is used outside a loop that has it as its index (LRM 6.6)");
      failed_ = true;
    }
    replaceToken(tok, entityEmitter(e, found, s));
  }
  std::unordered_map<uint32_t, uint32_t> psModuleOf_;  // paramset scope -> the module instance it leads to
  uint32_t psModule_ = kNone32;                        // walking a paramset's statements: the module instance (`.name`)
  std::multiset<uint32_t> liveGenvars_;                // genvars that index an analog `for` being collected
  // LRM 3.6.2.4: a net without a discipline of its own (a port that only passes a
  // connection on) cannot be used in analog behaviour, whatever it is connected to.
  // A contribution wants more (LRM 5.6.1): contributedNet().
  void checkBehaviouralNet(elab::Entity e, uint32_t tok) {
    if (!inAnalog_ || e.kind != elab::Entity::Object) return;
    const elab::Decl& o = d.objects[e.id];
    if (o.kind != elab::ObjKind::Net || o.discipline.valid() || oocDisc_.count(e.id))
      return;  // an out-of-context declaration gives it one (LRM 3.10)
    if (o.implicit && classDisc_.count(e.id))
      return;  // an implicit net takes the discipline of the ports it connects (discipline resolution)
    if (disciplineFromBelow(e.id)) return;
    if (!reportedNoDisc_.insert(e.id).second) return;
    sink()
        .report(DiagId::SemaNetNoDiscipline, DiagSpan::token(tok))
        .arg(c.strings.str(o.name))
        .label("used in analog behaviour here")
        .secondary(el.span(o.node), "declared without a discipline")
        .help("declare it with a discipline, e.g. `electrical " + std::string(c.strings.str(o.name)) + ";`");
    failed_ = true;
  }
  // A net declared without a discipline takes one from its lower connections (Annex F.2
  // step 4: a child's port segment, its own or set out of context), not from above.
  bool disciplineFromBelow(uint32_t obj) {
    if (fromBelow_.empty()) {
      fromBelow_.assign(d.objects.size(), 0);
      for (uint32_t k = 0; k < d.objects.size(); ++k)
        if (d.objects[k].kind == elab::ObjKind::Net && declDisc(k).valid()) giveUpward(k, k);
    }
    return fromBelow_[obj] != 0;
  }
  // Marks the nets that `at` is connected to, upward, as given a discipline by `segment`.
  void giveUpward(uint32_t at, uint32_t segment) {
    auto up = [&](const Alias& outside) {
      if (outside.obj == kNone32 || outside.obj == at || fromBelow_[outside.obj]) return;
      const std::string& here = d.scopes[d.objects[outside.obj].scope].path;
      const std::string& below = d.scopes[d.objects[segment].scope].path;
      fromBelow_[outside.obj] = below.size() > here.size() && below.starts_with(here) && below[here.size()] == '.';
      if (fromBelow_[outside.obj]) giveUpward(outside.obj, segment);
    };
    if (auto bits = elems_.find(at); bits != elems_.end())
      for (const Alias& bit : bits->second) up(bit);
    else
      up(alias_[at]);
  }
  std::vector<uint8_t> fromBelow_;  // per object, made when first asked for
  std::unordered_set<uint32_t> reportedNoDisc_, reportedContribution_;
  // LRM 5.6.1: a contribution is made to a net declared with a continuous discipline: in its
  // declaration, by an out-of-context one (3.10) or by `default_discipline (10.2). One that
  // only discipline resolution gave a discipline (7.4) is accepted with a warning, VA0639.
  void contributedNet(uint32_t obj, uint32_t tok, uint32_t branchTok = kNone32) {
    const elab::Decl& o = d.objects[obj];
    if (o.kind != elab::ObjKind::Net) return;
    if (o.discipline.valid()) {
      if (c.resolvedNets.empty() ||
          !c.resolvedNets.contains(Compilation::netKey(
              el.tokSym(ast.mainToken(NodeId(d.scopes[d.scopes[o.scope].module].defNode))), o.name)))
        return;
    } else if (!classDisc_.count(netTarget(obj).obj)) {
      return;  // it has none at all: VA0313
    }
    if (isPrimitive(o.scope) || oocClass(obj) ||
        !defaultDisciplineAt(ts, o.implicit ? tok : o.declTok, !o.implicit && o.typeDecl ? "wire" : "").empty())
      return;
    if (!reportedContribution_.insert(obj).second) return;
    const std::string net(c.strings.str(o.name));
    auto r = sink().report(DiagId::ContributionNet, DiagSpan::token(tok));
    r.arg(net)
        .label("a contribution needs a net declared with a continuous discipline (LRM 5.6.1)")
        .help("declare it, e.g. `electrical " + net + ";`");
    r.note("it has the discipline that its connections give it (LRM 7.4)");
    if (branchTok != kNone32) r.secondary(DiagSpan::token(branchTok), "through this branch");
  }
  std::unordered_set<uint32_t> ansiPorts_;  // ports of the top declared in its header
  std::unordered_map<uint64_t, uint32_t>
      declByTok_;  // (scope, name token) -> the declaration it declares (module-level variables)

  std::string blockPath_;  // `.a.b`: the named blocks around the statement being collected
  // Collects the replacements of a subtree read in `scope`.
  void collect(uint32_t node, uint32_t scope) {
    if (node == 0) return;
    NodeId n(node);
    NodeKind k = ast.kind(n);
    switch (k) {
      case NodeKind::Ident:
        if (uint32_t tok = ast.mainToken(n);
            psModule_ != kNone32 && tok > 0 &&
            ts.kind(tok - 1) == TK::Dot) {  // `.gm`: the module's output variable (LRM 6.4.1)
          Symbol s = el.tokSym(tok);
          uint32_t obj = kNone32;
          for (uint32_t o : objectsOf_.of(psModule_))
            if (obj == kNone32 && d.objects[o].name == s && d.objects[o].kind != elab::ObjKind::Net) obj = o;
          if (obj == kNone32) {
            rule(node, "`." + std::string(c.strings.str(s)) + "` names no variable of the module `" +
                           std::string(c.strings.str(d.scopes[psModule_].moduleName)) + "` (LRM 6.4.1)");
            return;
          }
          replace(tok - 1, tok, tok, Emit{Emit::Name, netSym(obj), 0});
          return;
        }
        if (ts.kind(ast.mainToken(n)) == TK::Identifier) resolveIdent(scope, ast.mainToken(n));
        return;
      case NodeKind::Index:  // a bit of a vector port whose bits connect to different nets
        if (NodeId b = ast.lhsNode(n); ast.kind(b) == NodeKind::Ident && !elems_.empty()) {
          elab::Entity e = d.lookupLexical(scope, el.tokSym(ast.mainToken(b)));
          if (e.kind == elab::Entity::Object && elems_.count(e.id)) {
            int64_t v = 0;
            ++el.quiet;
            bool known = el.constInt(scope, ast.rhs(n), v, "an index");
            --el.quiet;
            if (known && d.objects[e.id].range.offset(v) >= 0) {
              Alias t = elemTarget(e.id, v);
              auto [a, z] = exprExtent(node);
              replace(a, z, a, Emit{Emit::NetBit, netSym(t.obj), t.index});
              return;
            }
          }
        }
        ast.forEachChild(n, [&](NodeId ch) { collect(ch.v, scope); });
        return;
      case NodeKind::HierCall:  // `inst.branch(<p>)`: the instance's own port flow (see PortBranch below)
        if (uint32_t obj = branchPortOf(node, scope); obj != kNone32)
          if (auto it = portFlowIso_.find(obj); it != portFlowIso_.end() && it->second.obj != kNone32) {
            Symbol outside = netSym(netTarget(it->second.obj).obj), inside = netSym(obj);
            auto [a, z] = exprExtent(node);
            replace(a, z, [this, a, outside, inside](size_t) {
              name(outside, a);
              push(TK::Comma, a);
              name(inside, a);
            });
            return;
          }
        ast.forEachChild(n, [&](NodeId ch) { collect(ch.v, scope); });
        return;
      case NodeKind::
          PortBranch:  // `I(<p>)`: p as the flat module names it (a port of the top, or a net aliased to one, LRM 9.20)
        if (ts.kind(ast.mainToken(n)) == TK::Identifier) {
          uint32_t tok = ast.mainToken(n);
          elab::Entity e = d.lookupLexical(scope, el.tokSym(tok));
          if (e.kind == elab::Entity::Object)
            if (auto it = portFlowIso_.find(e.id); it != portFlowIso_.end() && it->second.obj != kNone32 && tok > 0 &&
                                                   ts.kind(tok - 1) == TK::Lt && ts.kind(tok + 1) == TK::Gt) {
              // An instance's own port flow (LRM 5.4.3): the flow of the 0 V source between
              // the net outside and the instance's own copy of the port (see bindPorts).
              Symbol outside = netSym(netTarget(it->second.obj).obj), inside = netSym(e.id);
              replace(tok - 1, tok + 1, [this, tok, outside, inside](size_t) {
                name(outside, tok);
                push(TK::Comma, tok);
                name(inside, tok);
              });
              return;
            }
          resolveIdent(scope, tok);
          if (ast.lhs(n) != 0) collect(ast.lhs(n), scope);  // `<p[i]>`
        }
        return;
      case NodeKind::Member: {
        std::vector<elab::Elaborator::PathComp> comps;
        el.flattenPath(node, comps);
        size_t used = 0;
        uint32_t found = kNone32;
        ++el.quiet;
        elab::Entity e = el.resolvePath(scope, comps, used, &found);
        --el.quiet;
        if (e.kind == elab::Entity::None && !comps.empty() &&
            ts.kind(comps[0].tok) == TK::SystemIdentifier) {  // `$root.` names a top-level module (LRM 6.7)
          size_t at = std::min(std::max<size_t>(used, 1), comps.size() - 1);
          sink()
              .report(DiagId::DigHierName, el.span(node))
              .arg(el.pathText(scope, node))
              .arg("`" + std::string(el.tokText(comps[at].tok)) + "` is not declared there");
          failed_ = true;
          return;
        }
        // `p.potential.abstol` in a scope whose `p` is a segment of another discipline than
        // the flat net's: the attribute of the segment's own discipline (LRM 7.2.4, 3.6.1.3).
        if (comps.size() == 3 && !comps[0].isIndex &&
            (ts.kind(comps[1].tok) == TK::KwPotential || ts.kind(comps[1].tok) == TK::KwFlow))
          if (elab::Entity ne = d.lookupLexical(scope, el.tokSym(comps[0].tok));
              ne.kind == elab::Entity::Object && d.objects[ne.id].kind == elab::ObjKind::Net) {
            Symbol seg = declDisc(ne.id);
            auto cd = classDisc_.find(netTarget(ne.id).obj);
            // (a vector port whose bits are different nets has no flat net of its own: always its segment's)
            if (seg.valid() && (elems_.count(ne.id) || (cd != classDisc_.end() && cd->second != seg))) {
              std::string marked = std::string(1, kSegmentDisciplinePrefix) + std::string(c.strings.str(seg));
              replaceToken(comps[0].tok, Emit{Emit::Name, c.strings.intern(marked), 0});
              return;
            }
          }
        // A name whose first component names nothing here or upward (IEEE 1364 12.5): an
        // unselected generate block's name, say (LRM 6.6.3) is no scope of the design.
        if (e.kind == elab::Entity::None && used == 0 && inAnalog_ && comps.size() >= 2 && !comps[0].isIndex &&
            ts.kind(comps[0].tok) == TK::Identifier && ts.kind(comps[1].tok) != TK::KwPotential &&
            ts.kind(comps[1].tok) != TK::KwFlow &&
            d.lookupLexical(scope, el.tokSym(comps[0].tok)).kind == elab::Entity::None &&
            d.upwardScope(scope, el.tokSym(comps[0].tok)) == kNone32) {
          sink()
              .report(DiagId::DigHierName, el.span(node))
              .arg(el.pathText(scope, node))
              .arg("`" + std::string(el.tokText(comps[0].tok)) +
                   "` is not declared there or above (IEEE 1364-2005 12.5)");
          failed_ = true;
          return;
        }
        // `gb.k` whose `gb` the upward search finds but whose next component the scope does
        // not declare (a generate block the scheme deselected has no members, LRM 6.6.2).
        if (e.kind == elab::Entity::None && used >= 1 && used < comps.size() && inAnalog_ && !comps[used].isIndex &&
            ts.kind(comps[used].tok) == TK::Identifier && ts.kind(comps[0].tok) == TK::Identifier &&
            ts.kind(comps[1].tok) != TK::KwPotential && ts.kind(comps[1].tok) != TK::KwFlow) {
          sink()
              .report(DiagId::DigHierName, el.span(node))
              .arg(el.pathText(scope, node))
              .arg("`" + std::string(el.tokText(comps[used].tok)) + "` is not declared there");
          failed_ = true;
          return;
        }
        if (e.kind == elab::Entity::None || e.kind == elab::Entity::Scope || used != comps.size()) {
          ast.forEachChild(n, [&](NodeId ch) { collect(ch.v, scope); });
          return;
        }
        if (!pathRules(node, scope, comps, e)) return;
        checkBehaviouralNet(e, ast.mainToken(n));
        uint32_t a = firstToken(n);
        replace(a, lastToken(n), a, entityEmitter(e, found, Symbol()));
        return;
      }
      case NodeKind::Call: {
        uint32_t tok = ast.mainToken(n);
        // A noise source in an instance with $mfactor m is m uncorrelated copies (LRM 6.3.6):
        // its power is m times a flow source's and 1/m a potential source's. A flow
        // contribution is scaled by m (contribution()), a potential one is not: both come out
        // right when the source itself is divided by sqrt(m) (its value is 0 at every
        // large-signal point).
        if (const Geo* m = mOf(scope);
            m && ts.kind(tok) == TK::Identifier && !d.lookupLexical(scope, el.tokSym(tok)).kind)
          if (std::string_view fn = el.tokText(tok);
              fn == "white_noise" || fn == "flicker_noise" || fn == "noise_table" || fn == "noise_table_log") {
            auto [a, b] = exprExtent(node);
            replace(a, b, [this, a, b, m](size_t level) {
              push(TK::LParen, a);
              emitRange(a, b, level + 1);
              push(TK::Slash, a);
              if (m->terms.empty())
                realLit(std::sqrt(m->c), a);
              else {
                name("sqrt", a);
                push(TK::LParen, a);
                emitGeo(*m, 0, a);
                push(TK::RParen, a);
              }
              push(TK::RParen, a);
            });
          }
        if (const TK callee = ts.kind(tok);
            callee == TK::Identifier || callee == TK::KwPotential || callee == TK::KwFlow) {
          uint32_t found = kNone32;
          Symbol s = el.tokSym(tok);
          elab::Entity e = callee == TK::Identifier ? d.lookupLexical(scope, s, &found) : elab::Entity{};
          if (e.kind == elab::Entity::Function)
            replaceToken(tok, entityEmitter(e, found, s));
          else if (e.kind == elab::Entity::None && (isPotentialName(tok) || isFlowName(tok))) {
            // A flow probe in an instance with $mfactor m reads one copy's flow: 1/m of it (LRM 6.3.6).
            if (const Geo* m = mOf(scope); m && isFlowName(tok)) {
              auto [a, b] = exprExtent(node);
              replace(a, b, [this, a, b, m](size_t level) {
                push(TK::LParen, a);
                emitRange(a, b, level + 1);
                push(TK::Slash, a);
                emitGeo(*m, 0, a);
                push(TK::RParen, a);
              });
            }
            if (accessCall(node, scope, nullptr)) return;
          }
        } else if (ts.kind(tok) == TK::SystemIdentifier && systemCall(node, scope)) {
          return;
        }
        for (uint32_t a : ast.list(n)) collect(a, scope);
        return;
      }
      case NodeKind::VarDecl:
        // The names it declares are its own (a paramset variable of the same name hides
        // a module's from outside only).
        for (uint32_t ch : ast.list(n)) {
          NodeId x(ch);
          auto own = declByTok_.find((uint64_t(scope) << 32) | ast.mainToken(x));
          if ((ast.kind(x) == NodeKind::Ident || ast.kind(x) == NodeKind::Declarator) && !inRoutine(scope) &&
              own != declByTok_.end()) {
            uint32_t tok = ast.mainToken(x);
            replaceToken(tok, nameUnless(el.tokSym(tok), flatSym(d.objects[own->second].scope, el.tokSym(tok))));
            if (ast.kind(x) == NodeKind::Declarator) ast.forEachChild(x, [&](NodeId g) { collect(g.v, scope); });
          } else {
            collect(ch, scope);
          }
        }
        return;
      case NodeKind::Declarator:
      case NodeKind::ParamDecl:
      case NodeKind::BranchDecl:
      case NodeKind::BranchArray:
        resolveIdent(scope, ast.mainToken(n));
        ast.forEachChild(n, [&](NodeId ch) { collect(ch.v, scope); });
        return;
      case NodeKind::FunctionDecl:
      case NodeKind::TaskDecl: {
        uint32_t found = kNone32;
        Symbol s = el.tokSym(ast.mainToken(n));
        elab::Entity e = d.lookupLexical(scope, s, &found);
        replaceToken(ast.mainToken(n), entityEmitter(e, found, s));
        uint32_t inner = scope;
        if (e.kind == elab::Entity::Function || e.kind == elab::Entity::Task) inner = d.routines[e.id].scope;
        ast.forEachChild(n, [&](NodeId ch) { collect(ch.v, inner); });
        return;
      }
      case NodeKind::Block:
      case NodeKind::ParBlock: {
        std::span<const uint32_t> items = ast.list(n);
        const size_t around = blockPath_.size();
        if (!items.empty() && ast.kind(NodeId(items[0])) == NodeKind::Label) {  // a named block: renamed per instance
          uint32_t tok = ast.mainToken(NodeId(items[0]));
          replaceToken(tok, nameUnless(el.tokSym(tok), flatSym(scope, el.tokSym(tok))));
          blockPath_.append(".").append(c.strings.str(el.tokSym(tok)));
        }
        for (uint32_t ch : items) collect(ch, scope);
        blockPath_.resize(around);
        return;
      }
      case NodeKind::Disable:  // `disable name` in analog behaviour: the named block, renamed like its label
        if (NodeId t = ast.lhsNode(n); ast.kind(t) == NodeKind::Ident && inAnalog_) {
          uint32_t tok = ast.mainToken(t);
          replaceToken(tok, nameUnless(el.tokSym(tok), flatSym(scope, el.tokSym(tok))));
          return;
        }
        ast.forEachChild(n, [&](NodeId ch) { collect(ch.v, scope); });
        return;
      case NodeKind::Contribution: contribution(node, scope); return;
      case NodeKind::For: {  // `for (i = ...)` with a genvar i: the loop is unrolled, i lives in it
        std::span<const uint32_t> parts = ast.list(n);
        uint32_t live = kNone32;
        if (!parts.empty() && ast.kind(NodeId(parts[0])) == NodeKind::Assign &&
            ast.kind(ast.lhsNode(NodeId(parts[0]))) == NodeKind::Ident) {
          elab::Entity g = d.lookupLexical(scope, el.tokSym(ast.mainToken(ast.lhsNode(NodeId(parts[0])))));
          if (g.kind == elab::Entity::Genvar) live = g.id;
        }
        if (live != kNone32) liveGenvars_.insert(live);
        for (uint32_t ch : parts) collect(ch, scope);
        if (live != kNone32) liveGenvars_.erase(liveGenvars_.find(live));
        return;
      }
      case NodeKind::AttrSpec:
      case NodeKind::NatureAttr:
      case NodeKind::PortConn:
      case NodeKind::ParamAssign:
        if (ast.lhs(n) != 0) collect(ast.lhs(n), scope);
        return;
      case NodeKind::StringLit: {
        if (scope == top_ && blockPath_.empty()) return;  // the run-time library knows the name of the top-level module
        uint32_t tok = ast.mainToken(n);
        std::string_view t = el.tokText(tok);
        if (!showsScope(t)) return;
        std::string v = el.unescape(t.substr(1, t.size() >= 2 ? t.size() - 2 : 0)), r;
        const std::string path =
            d.scopes[scope].path + blockPath_;  // `%m`: of the scope or named block around it (LRM 9.4.4)
        for (size_t i = 0; i < v.size(); ++i) {
          if (v[i] == '%' && i + 1 < v.size() && v[i + 1] == '%') {
            r += "%%";
            ++i;
          } else if (v[i] == '%' && i + 1 < v.size() && (v[i + 1] == 'm' || v[i + 1] == 'M')) {
            r += path;
            ++i;
          } else {
            r += v[i];
          }
        }
        replace(tok, tok, [this, r, tok](size_t) { stringLit(r, tok); });
        return;
      }
      default: ast.forEachChild(n, [&](NodeId ch) { collect(ch.v, scope); }); return;
    }
  }

  // The rules of LRM 6.7.1 and 6.6.3 for an out-of-module reference that resolved.
  bool pathRules(uint32_t node, uint32_t scope, const std::vector<elab::Elaborator::PathComp>& comps, elab::Entity e) {
    std::string text = el.pathText(scope, node);
    if (inParamValue_) {
      rule(node, "a parameter's value cannot use the hierarchical name `" + text + "` (LRM 6.7.1)");
      return false;
    }
    if (e.kind == elab::Entity::Object && d.objects[e.id].kind != elab::ObjKind::Net) {
      rule(node, "the variable `" + text + "` cannot be referenced from outside its module (LRM 6.7.1)");
      return false;
    }
    if (e.kind == elab::Entity::Task) {  // an analog function can be called hierarchically (6.7.1:1003)
      rule(node, "the task `" + text + "` cannot be called from outside its module (LRM 6.7.1)");
      return false;
    }
    // Upward references name an instance, not a module (LRM 6.7.1).
    Symbol first = el.tokSym(comps[0].tok);
    if (d.lookupLexical(scope, first).kind == elab::Entity::None) {
      uint32_t up = d.upwardScope(scope, first);
      if (up != kNone32 && d.scopes[up].name != first) {
        rule(node, "`" + std::string(c.strings.str(first)) +
                       "` is the name of a module; an upward reference names an instance (LRM 6.7.1)");
        return false;
      }
    }
    // An unnamed generate block has no name that can be used from outside it (LRM 6.6.3).
    uint32_t cur = kNone32;
    for (size_t i = 0; i < comps.size(); ++i) {
      if (comps[i].isIndex) continue;
      Symbol nm = el.tokSym(comps[i].tok);
      elab::Entity x = cur == kNone32 ? d.lookupLexical(scope, nm) : d.member(cur, nm);
      if (x.kind == elab::Entity::None && cur == kNone32) {
        uint32_t up = d.upwardScope(scope, nm);
        if (up != kNone32) x = elab::Entity{elab::Entity::Scope, up};
      }
      if (x.kind != elab::Entity::Scope) break;
      const elab::Scope& sc = d.scopes[x.id];
      if (sc.kind == elab::ScopeKind::GenBlock) {
        NodeId def(sc.defNode);
        bool named = ast.kind(def) == NodeKind::GenBlock && !ast.list(def).empty() &&
                     ast.kind(NodeId(ast.list(def)[0])) == NodeKind::Label;
        if (!named) {
          rule(node, "`" + std::string(c.strings.str(nm)) +
                         "` is the implicit name of an unnamed generate block, which cannot be referenced (LRM 6.6.3)");
          return false;
        }
      }
      cur = x.id;
    }
    return true;
  }

  // The instance's multiplicity, when it is not 1 (null: 1).
  const Geo* mOf(uint32_t scope) const {
    const Geo* g = geoOf(scope, 0);
    return g && (g->c != 1.0 || !g->terms.empty()) ? g : nullptr;
  }
  // `I(a,b) <+ e` in an instance with $mfactor m: the contribution is m copies of it (6.3.6).
  void contribution(uint32_t node, uint32_t scope) {
    NodeId n(node);
    uint32_t target = ast.lhs(n), value = ast.rhs(n);
    const Geo* m = mOf(scope);
    if (m && isFlowAccess(target)) {
      auto [a, b] = exprExtent(value);
      replace(a, b, [this, a, b, m](size_t level) {
        push(TK::LParen, a);
        emitGeo(*m, 0, a);
        push(TK::RParen, a);
        push(TK::Star, a);
        push(TK::LParen, a);
        emitRange(a, b, level + 1);
        push(TK::RParen, a);
      });
    }
    if (collectTarget(target, scope)) {
      auto [a, b] = exprExtent(value);
      replace(a, b, [this, a, b](size_t level) {
        push(TK::LParen, a);
        push(TK::Minus, a);
        push(TK::LParen, a);
        emitRange(a, b, level + 1);
        push(TK::RParen, a);
        push(TK::RParen, a);
      });
    }
    collect(value, scope);
  }
  bool collectTarget(uint32_t target, uint32_t scope) {  // true: the flat target runs the other way
    NodeId t(target);
    if (ast.kind(t) == NodeKind::Call &&
        (isPotentialName(ast.mainToken(t)) || isFlowName(ast.mainToken(t)) ||
         ts.kind(ast.mainToken(t)) == TK::Identifier)) {  // the access function itself is not a probe
      const uint32_t callee = ast.mainToken(t);
      bool potential = isPotentialName(callee);
      Source src;
      src.potential = potential;
      src.owner = d.scopes[scope].module;
      src.node = target;
      if (potential || isFlowName(callee)) {
        bool done = accessCall(target, scope, &src);
        if (recordSources_ && src.resolved) {
          if (hierAccesses_ && !src.tied) sources_.push_back(src);
        } else if (recordSources_) {
          recordPlain(target, scope, src);
        }
        if (done) return src.reversed;
      }
      for (uint32_t a : ast.list(t)) collect(a, scope);
      return false;
    }
    collect(target, scope);
    return false;
  }
  // A contribution to a named branch or to an unnamed branch of the top's own nets.
  void recordPlain(uint32_t target, uint32_t scope, Source src) {
    std::span<const uint32_t> args = ast.list(NodeId(target));
    if (args.size() == 1 &&
        (ast.kind(NodeId(args[0])) == NodeKind::Ident || ast.kind(NodeId(args[0])) == NodeKind::Member)) {
      std::vector<elab::Elaborator::PathComp> comps;
      el.flattenPath(args[0], comps);
      size_t used = 0;
      uint32_t found = kNone32;
      ++el.quiet;
      elab::Entity e = el.resolvePath(scope, comps, used, &found);
      --el.quiet;
      if (e.kind == elab::Entity::Branch && used == comps.size()) {
        if (hierAccesses_) {
          src.branch = flatName(d.branches[e.id].scope, d.branches[e.id].name);
          src.named = true;
          src.hier = ast.kind(NodeId(args[0])) == NodeKind::Member;
          sources_.push_back(src);
        }
        // A contribution to a named branch is a use of its two nets, for isolateBranches.
        const elab::Branch& br = d.branches[e.id];
        Symbol nets[2];
        Symbol disc;
        bool ok = true;
        for (int side = 0; side < 2 && ok; ++side) {
          uint32_t end = side ? ast.rhs(NodeId(br.node)) : ast.lhs(NodeId(br.node));
          if (end == 0) continue;
          if (ast.kind(NodeId(end)) != NodeKind::Ident) {
            ok = false;
            break;
          }
          elab::Entity ne = d.lookupLexical(br.scope, el.tokSym(ast.mainToken(NodeId(end))));
          if (ne.kind != elab::Entity::Object || d.objects[ne.id].kind != elab::ObjKind::Net) {
            ok = false;
            break;
          }
          Alias t = netTarget(ne.id);
          nets[side] = bitSym(t);
          if (auto cd = classDisc_.find(t.obj); cd != classDisc_.end() && !disc.valid()) disc = cd->second;
        }
        if (ok && nets[0].valid())
          accesses_.push_back(Access{nets[0], nets[1], d.scopes[br.scope].module, src.potential, true, disc, false,
                                     src.owner, kNone32});
        return;
      }
    }
    if (!hierAccesses_) return;
    Symbol nets[2];
    for (size_t i = 0; i < args.size() && i < 2; ++i) {
      NodeId an(args[i]);
      if (ast.kind(an) != NodeKind::Ident) return;
      elab::Entity e = d.lookupLexical(scope, el.tokSym(ast.mainToken(an)));
      if (e.kind != elab::Entity::Object || d.objects[e.id].kind != elab::ObjKind::Net) return;
      Alias t = netTarget(e.id);
      nets[i] = bitSym(t);
    }
    src.a = nets[0];
    src.b = nets[1];
    src.branch = branchName("", src.a, src.b);
    src.named = false;
    src.hier = false;
    sources_.push_back(src);
  }

  std::string branchName(std::string_view path, Symbol a, Symbol b) const {  // `path.branch(a,b)`
    std::string r(path);
    r += path.empty() ? "branch(" : ".branch(";
    if (a.valid()) r += c.strings.str(a);
    if (b.valid()) r.append(",").append(c.strings.str(b));
    return r + ")";
  }

  // `acc` is an access function of the discipline (of its natures or the natures they derive from).
  bool ownAccess(const DiscInfo& di, Symbol acc) const {
    if (acc == di.potentialAccess || acc == di.flowAccess) return true;
    for (Symbol n : {di.potential, di.flow})
      if (n.valid())
        if (auto it = accessOf_.find(n.v); it != accessOf_.end() && Symbol(it->second) == acc) return true;
    return false;
  }
  // An out-of-context declaration (LRM 3.10) decides the net's discipline.
  bool oocClass(uint32_t obj) const { return oocDisc_.contains(obj) || oocNets_.contains(netTarget(obj).obj); }
  std::unordered_set<uint32_t> oocNets_;  // the flat nets of oocDisc_'s objects
  struct AccessRepl {                     // an access function and the flat nets of its call
    uint32_t callee;
    Symbol access;
    NetRef a, b;  // (a tied branch: its name)
    bool two, minus;
  };
  std::vector<AccessRepl> accessCalls_;  // of the item being copied (a callback holds an index: no allocation)
  // `F(a, b)` / `F(a)` on nets, or `F(inst.branch(a, b))`: in an instance other than the
  // top, or with a net named hierarchically, the branch is a named branch of the flat
  // module that belongs to the instance that writes it (or that the path names).
  bool accessCall(uint32_t node, uint32_t scope, Source* src) {
    NodeId n(node);
    std::span<const uint32_t> args = ast.list(n);
    if (args.empty() || args.size() > 2) return false;
    uint32_t owner = d.scopes[scope].module, netScope = scope;
    bool hier = false;
    std::span<const uint32_t> netNodes = args;                                  // one or two
    if (args.size() == 1 && ast.kind(NodeId(args[0])) == NodeKind::HierCall) {  // inst.branch(a, b)
      std::span<const uint32_t> hc = ast.list(NodeId(args[0]));
      if (hc.size() < 2 || hc.size() > 3 || ast.kind(NodeId(hc[0])) != NodeKind::Member ||
          el.tokText(ast.mainToken(NodeId(hc[0]))) != "branch")
        return false;
      std::vector<elab::Elaborator::PathComp> comps;
      el.flattenPath(ast.lhs(NodeId(hc[0])), comps);
      size_t used = 0;
      uint32_t found = kNone32;
      ++el.quiet;
      elab::Entity e = el.resolvePath(scope, comps, used, &found);
      --el.quiet;
      if (e.kind != elab::Entity::Scope || used != comps.size()) return false;
      netScope = e.id;
      owner = d.scopes[e.id].module;
      netNodes = hc.subspan(1);
      hier = true;
    }
    NetRef refs[2];
    Symbol flat[2];
    std::array<Alias, 2> written;  // the nets as the module names them
    elab::Entity firstNet;
    uint32_t firstRep = kNone32, hierTarget = kNone32;
    for (size_t side = 0; side < netNodes.size(); ++side) {
      const uint32_t an = netNodes[side];
      NodeId a(an);
      NodeKind k = ast.kind(a);
      if (k != NodeKind::Ident && k != NodeKind::Member && k != NodeKind::Index) return false;
      std::vector<elab::Elaborator::PathComp> comps;
      el.flattenPath(an, comps);
      size_t used = 0;
      uint32_t found = kNone32;
      ++el.quiet;
      elab::Entity e = el.resolvePath(netScope, comps, used, &found);
      --el.quiet;
      if (src && e.kind == elab::Entity::Branch) {  // its terminals
        const elab::Branch& br = d.branches[e.id];
        for (uint32_t t : {ast.lhs(NodeId(br.node)), ast.rhs(NodeId(br.node))}) {
          while (t && ast.kind(NodeId(t)) == NodeKind::Index) t = ast.lhs(NodeId(t));
          if (!t || ast.kind(NodeId(t)) != NodeKind::Ident) continue;
          if (elab::Entity net = d.lookupLexical(br.scope, el.tokSym(ast.mainToken(NodeId(t))));
              net.kind == elab::Entity::Object)
            contributedNet(net.id, ast.mainToken(NodeId(t)), ast.mainToken(a));
        }
      }
      if (e.kind != elab::Entity::Object || d.objects[e.id].kind != elab::ObjKind::Net) return false;
      int64_t index = kWhole;
      if (used + 1 == comps.size() && comps.back().isIndex) {
        ++el.quiet;  // an index that is no constant (an analog genvar loop's): left to sema
        bool known = el.constInt(netScope, comps.back().node, index, "an index");
        --el.quiet;
        if (!known) return false;
      } else if (used != comps.size()) {
        return false;
      }
      if (k == NodeKind::Member || (k == NodeKind::Index && ast.kind(ast.lhsNode(a)) == NodeKind::Member)) {
        if (!pathRules(an, netScope, comps, e)) return true;
        hier = true;
        if (hierTarget == kNone32) hierTarget = d.scopes[d.objects[e.id].scope].module;
      }
      checkBehaviouralNet(e, ast.mainToken(a));
      if (src) contributedNet(e.id, ast.mainToken(a));
      // The access function is one of the net's own discipline, as its module declares it
      // (LRM 4.4, 5.4.1), whatever discipline its connections give the node.
      if (uint32_t ct = ast.mainToken(n); ts.kind(ct) == TK::Identifier && !hier)
        if (Symbol dd = declDisc(e.id);
            dd.valid() && !oocClass(e.id) &&
            !isPrimitive(d.objects[e.id].scope))  // a SPICE primitive's body is written for any discipline (E.3.2.1)
          if (auto di = discs_.find(dd.v);
              di != discs_.end() && di->second.known && !ownAccess(di->second, el.tokSym(ct)) &&
              (potentialAccess_.count(el.tokSym(ct).v) || flowAccess_.count(el.tokSym(ct).v))) {
            sink()
                .report(DiagId::SemaNotAccessFunction, DiagSpan::token(ct))
                .arg(el.tokText(ct))
                .arg(c.strings.str(dd))
                .label("not an access function of the net's discipline");
            failed_ = true;
            return true;
          }
      if (index == kWhole && elems_.count(e.id)) return false;
      written[side] = Alias{e.id, index};
      Alias t = netTarget(e.id);
      if (index != kWhole) {
        if (t.index != kWhole && !elems_.count(e.id)) return false;
        t = elemTarget(e.id, index);
      }
      if (side == 0) firstRep = t.obj, firstNet = e;
      refs[side] = netRef(t);
      flat[side] = bitSym(t);
    }
    const bool two = netNodes.size() > 1;
    // Whose branch it is: `inst.branch(a, b)` names it; nets named hierarchically are the
    // writer's own new branch when the writer contributes to it (LRM 5.6.8.1), else the
    // branch of the instance the nets belong to; otherwise the writer's.
    const Symbol fa = flat[0], fb = flat[1];
    uint32_t writer = d.scopes[scope].module;
    uint32_t branchOwner = writer;
    auto reference = [&](Symbol net) {
      return !net.valid() || groundNets_.count(net.v) != 0;
    };
    const bool tied =
        two ? (fa == fb || (reference(fa) && reference(fb))) && written[0] != written[1] &&
                  !(groundObjs_.count(written[0].obj) && groundObjs_.count(written[1].obj))
            : reference(fa) && !groundObjs_.count(written[0].obj) && (src || !isPotentialName(ast.mainToken(n)));
    const uint64_t pair =
        tied ? keyOf({netSym(written[0].obj), two ? netSym(written[1].obj) : Symbol()}) : pairKey(fa, fb);
    if (args.size() == 1 && ast.kind(NodeId(args[0])) == NodeKind::HierCall)
      branchOwner = owner;
    else if (hier) {
      if (src) writerContributes_.insert({writer, pair});
      branchOwner = writerContributes_.count({writer, pair}) ? writer : hierTarget;
    }
    if (recordSources_ && !tied) {
      Symbol disc;
      if (auto cd = classDisc_.find(firstRep); cd != classDisc_.end()) disc = cd->second;
      accesses_.push_back(Access{fa, fb, branchOwner, isPotentialName(ast.mainToken(n)), src != nullptr, disc,
                                 hier && !src, writer, hierTarget});
    }
    // Lowering keys an unnamed branch by its two nets, so the access is written on the
    // flat nets.
    // EXTEND(hierarchy): a branch of its own per instance once lowering keys branches by
    // declaration (see docs/notes/analog-hier.md).
    NetRef ea = refs[0], eb = refs[1];
    bool second = two, minus = false;
    if (tied) {
      const bool reversed = two && written[1] < written[0];
      if (reversed) std::swap(written[0], written[1]), std::swap(ea, eb);
      TiedBranch& branch = tied_[{branchOwner, written}];
      if (!branch.name.valid()) {
        std::string spelled;
        for (const Alias& w : std::span(written).first(two ? 2 : 1)) {
          const elab::Decl& o = d.objects[w.obj];
          spelled += (spelled.empty() ? "" : ",") +
                     (d.scopes[o.scope].module == branchOwner ? std::string(c.strings.str(o.name)) : netName(w.obj)) +
                     (w.index == kWhole ? "" : "[" + std::to_string(w.index) + "]");
        }
        const std::string_view path = relPath(branchOwner);
        branch =
            TiedBranch{c.strings.intern(std::string(path.empty() ? c.strings.str(d.scopes[branchOwner].name) : path) +
                                        ".tied(" + spelled + ")"),
                       ea, eb, two, ast.mainToken(NodeId(d.scopes[branchOwner].defNode))};
      }
      ea = NetRef{branch.name, kWhole};
      second = false;
      minus = reversed && !src && !isPotentialName(ast.mainToken(n));  // (the potential is 0)
      if (src) src->resolved = src->tied = true, src->reversed = reversed;
    } else if (src) {
      src->resolved = true;
      if (hierAccesses_) {  // the branch by name, for the rules across instances
        const bool named = args.size() == 1 && ast.kind(NodeId(args[0])) == NodeKind::HierCall;
        std::string_view path = relPath(
            hier && !named ? d.scopes[scope].module
                           : owner);  // (or one the writer creates between nets it names hierarchically, LRM 5.6.8.1)
        std::string spelled;
        for (uint32_t an : netNodes) {
          auto [x, y] = exprExtent(an);
          if (!spelled.empty()) spelled += ",";
          for (uint32_t t = x; t <= y; ++t) spelled += el.tokText(t);
        }
        src->branch = owner == top_ && !hier
                          ? branchName("", fa, fb)
                          : std::string(path) + (path.empty() ? "branch(" : ".branch(") + spelled + ")";
      }
      src->a = fa;
      src->b = fb;
      src->hier = hier;
      src->named = false;
      src->owner = d.scopes[scope].module;
    }
    // A branch of an instance whose two nets another instance uses too gets a net of its own
    // (see isolateBranches).
    bool isolated = false;
    if (auto it = iso_.empty() || tied ? iso_.end() : iso_.find({branchOwner, pairKey(fa, fb)}); it != iso_.end()) {
      const NetRef own{it->second.net, kWhole};
      const Symbol replaced = it->second.replaced;
      if (fb.valid() && replaced != fb && (replaced.valid() || !groundNets_.count(fb.v)))
        ea = own;
      else
        eb = own, second = true;  // the ground side of (out) or (out, gnd), or the net replaced
      isolated = true;
    }
    if (owner == top_ && !hier && !isolated && !tied) return false;
    uint32_t callee = ast.mainToken(n);
    // A primitive's V and I are the potential and flow of whatever discipline its nets have (E.3.2).
    Symbol access;
    if (isPrimitive(d.scopes[scope].module) && !netNodes.empty()) {
      if (firstNet.kind == elab::Entity::Object)
        if (Symbol cdisc = netClassDisc(firstNet.id); cdisc.valid())
          if (auto di = discs_.find(cdisc.v); di != discs_.end()) {
            bool pot = isPotentialName(callee);
            access = pot ? di->second.potentialAccess : di->second.flowAccess;
          }
    } else if (!netNodes.empty()) {
      // A segment of a compatible discipline other than the flat net's (7.2.3): its own
      // access functions name the flat net's (`V(port)` of an electrical port on a net of
      // another discipline with units V and A).
      if (firstNet.kind == elab::Entity::Object && d.objects[firstNet.id].kind == elab::ObjKind::Net)
        if (Symbol seg = declDisc(firstNet.id); seg.valid())
          if (auto cd = classDisc_.find(netTarget(firstNet.id).obj); cd != classDisc_.end() && cd->second != seg) {
            auto ds = discs_.find(seg.v), dc = discs_.find(cd->second.v);
            Symbol called = el.tokSym(callee);
            if (ds != discs_.end() && dc != discs_.end()) {
              if (called == ds->second.potentialAccess && dc->second.potentialAccess.valid())
                access = dc->second.potentialAccess;
              else if (called == ds->second.flowAccess && dc->second.flowAccess.valid())
                access = dc->second.flowAccess;
            }
          }
    }
    auto [a, b] = exprExtent(node);
    accessCalls_.push_back(AccessRepl{callee, access.valid() ? access : el.tokSym(callee), ea, eb, second, minus});
    replace(a, b, [this, at = accessCalls_.size() - 1](size_t) {
      const AccessRepl& r = accessCalls_[at];
      if (r.minus) push(TK::LParen, r.callee), push(TK::Minus, r.callee);
      if (r.access == el.tokSym(r.callee))
        copy(r.callee);
      else
        name(r.access, r.callee);
      push(TK::LParen, r.callee);
      net(r.a, r.callee);
      if (r.two) {
        push(TK::Comma, r.callee);
        net(r.b, r.callee);
      }
      push(TK::RParen, r.callee);
      if (r.minus) push(TK::RParen, r.callee);
    });
    return true;
  }
  // The access functions of the natures, and the generic `potential` and `flow` (LRM 5.4.1).
  bool isPotentialName(uint32_t tok) const {
    const TK k = ts.kind(tok);
    return k == TK::KwPotential || (k == TK::Identifier && potentialAccess_.count(el.tokSym(tok).v));
  }
  bool isFlowName(uint32_t tok) const {
    const TK k = ts.kind(tok);
    return k == TK::KwFlow || (k == TK::Identifier && flowAccess_.count(el.tokSym(tok).v));
  }
  bool isFlowAccess(uint32_t node) const {
    NodeId n(node);
    return ast.kind(n) == NodeKind::Call && isFlowName(ast.mainToken(n));
  }
  // System functions whose value the hierarchy fixes. True: the whole call was replaced.
  bool systemCall(uint32_t node, uint32_t scope) {
    NodeId n(node);
    uint32_t tok = ast.mainToken(n);
    std::string_view s = el.tokText(tok);
    uint32_t module = d.scopes[scope].module;
    bool isTop = module == top_;
    if (int which = elab::Elaborator::systemParamIndex(s);
        which >= 0 && !isTop && ast.list(n).empty() && module < sys_.size()) {
      const Geo* g = geoOf(scope, which);
      auto [a, b] = exprExtent(node);
      replace(a, b, [this, g, which, a](size_t) { emitGeo(*g, which, a); });
      return true;
    }
    if (s == "$simparam$str" && ast.list(n).size() == 1 && ast.kind(NodeId(ast.list(n)[0])) == NodeKind::StringLit) {
      std::string_view what = el.tokText(ast.mainToken(NodeId(ast.list(n)[0])));
      std::string value;
      if (what == "\"module\"" && !isTop)
        value = c.strings.str(d.scopes[module].moduleName);
      else if (what == "\"instance\"" && !isTop)
        value = d.scopes[module].path;
      else if (what == "\"path\"") {  // the hierarchical path of the scope the call is in: generate blocks included
        uint32_t sc = scope;
        while (inRoutine(sc) && d.scopes[sc].parent != kNone32) sc = d.scopes[sc].parent;
        value = d.scopes[sc].path;
        if (sc == module && isTop) return false;
      } else
        return false;
      auto [a, b] = exprExtent(node);
      replace(a, b, [this, value, a](size_t) { stringLit(value, a); });
      return true;
    }
    if (s == "$param_given" && !isTop && ast.list(n).size() == 1) {
      uint32_t arg = ast.list(n)[0];
      if (ast.kind(NodeId(arg)) != NodeKind::Ident) return false;
      elab::Entity e = d.lookupLexical(scope, el.tokSym(ast.mainToken(NodeId(arg))));
      if (e.kind != elab::Entity::Param) return false;  // sema reports what is wrong with the argument
      int64_t given = d.params[e.id].source != elab::Param::Default;
      auto [a, b] = exprExtent(node);
      replace(a, b, [this, given, a](size_t) { intLit(given, a); });
      return true;
    }
    if (s == "$simprobe" && ast.list(n).size() >= 2) {  // LRM 9.16: a sibling's parameter or variable, by name
      std::span<const uint32_t> args = ast.list(n);
      auto lit = [&](uint32_t a) -> std::string {
        a = el.unwrap(a);
        if (ast.kind(NodeId(a)) != NodeKind::StringLit) return {};
        std::string t(el.tokText(ast.mainToken(NodeId(a))));
        return t.size() >= 2 ? t.substr(1, t.size() - 2) : std::string();
      };
      std::string inst = lit(args[0]), what = lit(args[1]);
      uint32_t parent = d.scopes[module].parent;
      if ((inst.empty() || what.empty()) && parent != kNone32 && args.size() == 3) {
        // A name known only during simulation (a string variable or parameter): a choice
        // among the siblings' numeric parameters and variables, compared by name at run
        // time, the fallback when none matches (LRM 9.16).
        std::vector<std::tuple<std::string, std::string, std::string>> cands;  // (instance, item, flat name)
        for (uint32_t ch : d.scopes[parent].children) {
          const elab::Scope& sc = d.scopes[ch];
          if (sc.kind != elab::ScopeKind::Module || sc.instNode == 0 || ch == module) continue;
          std::string iname(c.strings.str(sc.name));
          if (!inst.empty() && iname != inst) continue;
          for (uint32_t p : paramsOf_.of(ch))
            if (const elab::Param& prm = d.params[p];
                !prm.isLocal && !prm.isString && (what.empty() || c.strings.str(prm.name) == what))
              cands.emplace_back(iname, std::string(c.strings.str(prm.name)), flatName(ch, prm.name));
          for (uint32_t o : objectsOf_.of(ch))
            if (const elab::Decl& var = d.objects[o];
                (var.kind == elab::ObjKind::Real || var.kind == elab::ObjKind::Var) &&
                (what.empty() || c.strings.str(var.name) == what))
              cands.emplace_back(iname, std::string(c.strings.str(var.name)), flatName(ch, var.name));
        }
        for (uint32_t a : args) collect(a, scope);
        auto [a, b] = exprExtent(node);
        auto [i0, i1] = exprExtent(args[0]);
        auto [w0, w1] = exprExtent(args[1]);
        auto [f0, f1] = exprExtent(args[2]);
        bool instLit = !inst.empty(), whatLit = !what.empty();
        replace(a, b, [this, cands, a, i0, i1, w0, w1, f0, f1, instLit, whatLit](size_t) {
          push(TK::LParen, a);
          for (const auto& [ci, cw, flat] : cands) {
            push(TK::LParen, a);
            if (!instLit) {
              push(TK::LParen, a);
              emitRange(i0, i1);
              push(TK::RParen, a);
              push(TK::EqEq, a);
              stringLit(ci, a);
            }
            if (!instLit && !whatLit) push(TK::AndAnd, a);
            if (!whatLit) {
              push(TK::LParen, a);
              emitRange(w0, w1);
              push(TK::RParen, a);
              push(TK::EqEq, a);
              stringLit(cw, a);
            }
            push(TK::RParen, a);
            push(TK::Question, a);
            name(flat, a);
            push(TK::Colon, a);
          }
          push(TK::LParen, a);
          emitRange(f0, f1);
          push(TK::RParen, a);
          push(TK::RParen, a);
        });
        return true;
      }
      if (inst.empty() || what.empty() || parent == kNone32 || inst.find('.') != std::string::npos) return false;
      elab::Entity sib = d.member(parent, c.strings.intern(inst));
      if (sib.kind != elab::Entity::Scope || d.scopes[sib.id].kind != elab::ScopeKind::Module) return false;
      elab::Entity e = d.member(sib.id, c.strings.intern(what));
      // LRM 6.4.3: a variable of the instance's paramset (chain) with a description
      // replaces the module's output variable of that name; one without hides it.
      if (auto pc = el.paramsetChain.find(sib.id); pc != el.paramsetChain.end())
        for (uint32_t ps : pc->second) {
          std::span<const uint32_t> items = ast.list(NodeId(d.scopes[ps].defNode));
          for (size_t i = 2; i < items.size(); ++i) {
            uint32_t item = items[i];
            bool desc = false;
            if (ast.kind(NodeId(item)) == NodeKind::Attributed) {
              for (uint32_t as : ast.list(ast.lhsNode(NodeId(item))))
                if (ast.kind(NodeId(as)) == NodeKind::AttrSpec && el.tokText(ast.mainToken(NodeId(as))) == "desc")
                  desc = true;
              item = el.unwrap(item);
            }
            if (ast.kind(NodeId(item)) != NodeKind::VarDecl) continue;
            for (uint32_t x : ast.list(NodeId(item))) {
              NodeKind xk = ast.kind(NodeId(x));
              if ((xk != NodeKind::Ident && xk != NodeKind::Declarator) || el.tokText(ast.mainToken(NodeId(x))) != what)
                continue;
              if (!desc) return false;  // hidden: the fallback, or sema's error
              if (elab::Entity pe = d.member(ps, c.strings.intern(what)); pe.kind == elab::Entity::Object) e = pe;
            }
          }
        }
      std::string flat;
      if (e.kind == elab::Entity::Param)
        flat = flatName(d.params[e.id].scope, d.params[e.id].name);
      else if (e.kind == elab::Entity::Object && d.objects[e.id].kind != elab::ObjKind::Net)
        flat = flatName(d.objects[e.id].scope, d.objects[e.id].name);
      else
        return false;
      auto [a, b] = exprExtent(node);
      replace(a, b, [this, flat, a](size_t) { name(flat, a); });
      return true;
    }
    if (s == "$analog_node_alias" || s == "$analog_port_alias") {  // resolved by resolveAliases
      auto it = aliasCalls_.find({scope, node});
      if (it == aliasCalls_.end()) return false;  // under a condition: sema answers 0
      int64_t v = it->second;
      auto [a, b] = exprExtent(node);
      replace(a, b, [this, v, a](size_t) { intLit(v, a); });
      return true;
    }
    if (s == "$port_connected" && !isTop && ast.list(n).size() == 1) {
      uint32_t arg = ast.list(n)[0];
      if (ast.kind(NodeId(arg)) != NodeKind::Ident) return false;
      elab::Entity e = d.lookupLexical(scope, el.tokSym(ast.mainToken(NodeId(arg))));
      if (e.kind != elab::Entity::Object || !d.objects[e.id].isPort) return false;
      int64_t connected = 0;
      const std::vector<elab::PortInfo>& ports = d.modulePorts[module];
      for (const elab::PortBinding& pb : d.scopes[module].bindings)
        if (pb.port < ports.size() && ports[pb.port].obj == e.id && pb.actual != 0) connected = 1;
      auto [a, b] = exprExtent(node);
      replace(a, b, [this, connected, a](size_t) { intLit(connected, a); });
      return true;
    }
    return false;
  }

  // Copies [a, b] of a subtree read in `scope`.
  void copyNode(uint32_t node, uint32_t scope, uint32_t a, uint32_t b) {
    repl_.clear();
    accessCalls_.clear();
    collect(node, scope);
    emitRange(a, b);
    repl_.clear();
  }

  // ---- the walk ----
  void walkModule(uint32_t scope, Pass pass);
  void walkItems(uint32_t scope, std::span<const uint32_t> items, Pass pass, bool isTopScope);
  void walkItem(uint32_t scope, uint32_t item, Pass pass, bool isTopScope);
  void walkGenerate(uint32_t scope, uint32_t node, Pass pass);
  void walkGenArm(uint32_t scope, uint32_t arm, Pass pass);
  void walkParamset(uint32_t scope, Pass pass);
  void declAttributes(uint32_t item);
  void params(uint32_t scope, uint32_t group, uint32_t item = 0);
  void netDecl(uint32_t obj, uint32_t locTok);
  void netsOfScope(uint32_t scope);
  void topHeader(uint32_t moduleNode);

  // ---- SPICE primitives (LRM E.3.2) ----
  std::unordered_map<uint32_t, Symbol> primAttr_;  // primitive instance scope -> its port_discipline attribute
  std::unordered_map<uint32_t, Symbol>
      primPortAttr_;                // a port of a primitive instance -> the attribute on its connection
  std::vector<uint8_t> primitive_;  // per scope: an instance of a SPICE primitive
  bool isPrimitive(uint32_t scope) const { return primitive_[scope] != 0; }
  void findPrimitives() {
    primitive_.assign(d.scopes.size(), 0);
    std::unordered_set<uint32_t> names;
    for (std::string_view n : {"resistor", "capacitor", "inductor", "iexp", "vexp", "ipulse", "vpulse", "ipwl", "vpwl",
                               "isine", "vsine", "tline", "vccs", "vcvs", "diode", "bjt", "mosfet", "jfet", "mesfet"})
      if (el.spiceNames.count(std::string(n)))
        if (Symbol s = c.strings.find(n); s.valid()) names.insert(s.v);
    if (names.empty()) return;
    for (uint32_t s = 0; s < d.scopes.size(); ++s)
      primitive_[s] = d.scopes[s].kind == elab::ScopeKind::Module && names.count(d.scopes[s].moduleName.v) != 0;
  }
  // Sets hierAccesses_.
  void findHierAccesses() {
    hierAccesses_ = false;
    for (uint32_t i = 1; i < ast.size() && !hierAccesses_; ++i)
      if (ast.kind(NodeId(i)) == NodeKind::Call)
        for (uint32_t a : ast.list(NodeId(i))) {
          while (ast.kind(NodeId(a)) == NodeKind::Index) a = ast.lhs(NodeId(a));
          hierAccesses_ |= ast.kind(NodeId(a)) == NodeKind::Member || ast.kind(NodeId(a)) == NodeKind::HierCall;
        }
  }
  // The discipline a declaration contributes to its net: a primitive's ports take the
  // discipline of the net (E.3.2.2), or the instance's port_discipline attribute (E.3.2.1).
  // Out-of-context declarations (LRM 3.10, F.2): `electrical inst.net;` in a parent gives
  // the instance's net that discipline, over the one the net declares.
  std::unordered_map<uint32_t, Symbol> oocDisc_;  // object -> discipline
  // Hierarchical nodesets (LRM 3.6.3.2, F.2.1): `electrical inst.net = v;`. The one written
  // highest in the hierarchy wins over the others and over the net's own nodeset.
  struct OocNodeset {
    uint32_t obj, value, scope;
  };
  std::vector<OocNodeset> oocNodesetDecls_;
  std::unordered_map<uint32_t, OocNodeset> oocNodeset_;  // class representative -> the winning one
  uint32_t scopeDepth(uint32_t s) const {
    uint32_t k = 0;
    for (; d.scopes[s].parent != kNone32; s = d.scopes[s].parent) ++k;
    return k;
  }
  void resolveOocNodesets() {
    for (const OocNodeset& o : oocNodesetDecls_) {
      uint32_t rep = netTarget(o.obj).obj;
      auto [it, fresh] = oocNodeset_.emplace(rep, o);
      if (!fresh && scopeDepth(o.scope) < scopeDepth(it->second.scope)) it->second = o;
    }
  }
  static bool oocName(const Ast& a, NodeId x) {
    if (a.kind(x) == NodeKind::Member) return true;
    return a.kind(x) == NodeKind::Declarator && a.list(x).size() == 2 &&
           a.kind(NodeId(a.list(x)[0])) == NodeKind::Member;
  }
  void readOutOfContext() {
    for (uint32_t s = 0; s < d.scopes.size(); ++s) {
      const elab::Scope& sc = d.scopes[s];
      if (sc.kind != elab::ScopeKind::Module) continue;
      for (uint32_t item : ModuleView{ast, NodeId(sc.defNode)}.children()) {
        uint32_t node = el.unwrap(item);
        if (ast.kind(NodeId(node)) != NodeKind::NetDecl) continue;
        Symbol disc = el.tokSym(ast.mainToken(NodeId(node)));
        for (uint32_t ch : ast.list(NodeId(node))) {
          NodeId x(ch);
          if (!oocName(ast, x)) continue;
          uint32_t value = ast.kind(x) == NodeKind::Declarator && ast.list(x).size() > 1 ? ast.list(x).back() : 0;
          if (ast.kind(x) == NodeKind::Declarator) x = NodeId(ast.list(x)[0]);
          std::vector<uint32_t> toks;  // inst, ..., net
          for (NodeId m = x; ast.kind(m) == NodeKind::Member || ast.kind(m) == NodeKind::Ident;
               m = ast.kind(m) == NodeKind::Member ? ast.lhsNode(m) : NodeId()) {
            toks.insert(toks.begin(), ast.mainToken(m));
            if (ast.kind(m) == NodeKind::Ident) break;
          }
          uint32_t cur = s, obj = kNone32;
          size_t k0 = 0;
          if (toks.size() >= 3 && ts.kind(toks[0]) == TK::SystemIdentifier) {  // `$root.top....` (A.9.3)
            cur = kNone32;
            for (uint32_t t : d.topScopes)
              if (d.scopes[t].name == el.tokSym(toks[1])) cur = t;
            k0 = 2;
          }
          for (size_t k = k0; cur != kNone32 && k < toks.size(); ++k) {
            elab::Entity e = d.member(cur, el.tokSym(toks[k]));
            if (k + 1 < toks.size()) {
              if (e.kind != elab::Entity::Scope) break;
              cur = e.id;
            } else if (e.kind == elab::Entity::Object && d.objects[e.id].kind == elab::ObjKind::Net) {
              obj = e.id;
            }
          }
          if (obj == kNone32) {
            rule(x.v, "the out-of-context declaration `" + std::string(el.tokText(toks.front())) +
                          "...` names no net of an instance of this module (LRM 3.10)");
            continue;
          }
          if (value) oocNodesetDecls_.push_back(OocNodeset{obj, value, s});
          // LRM 3.6.2:4: overriding the discipline of a net declared with one needs a compatible discipline.
          if (Symbol own = d.objects[obj].discipline; own.valid() && own != disc && !compatible(own, disc))
            rule(x.v, "the out-of-context declaration gives net `" + std::string(c.strings.str(d.objects[obj].name)) +
                          "`, declared `" + std::string(c.strings.str(own)) + "`, the discipline `" +
                          std::string(c.strings.str(disc)) + "`, which is not compatible with it (LRM 3.6.2, 3.11.1)");
          auto [it, fresh] = oocDisc_.emplace(obj, disc);
          if (!fresh && it->second != disc)
            rule(x.v, "net `" + std::string(c.strings.str(d.objects[obj].name)) +
                          "` is given two disciplines by out-of-context declarations, `" +
                          std::string(c.strings.str(it->second)) + "` and `" + std::string(c.strings.str(disc)) +
                          "` (LRM 7.4.4)");
        }
      }
    }
  }
  // $analog_node_alias / $analog_port_alias (LRM 9.20) in analog initial blocks: the call's
  // value per (scope, call node), and the nets they join to the node the path names.
  std::map<std::pair<uint32_t, uint32_t>, int64_t> aliasCalls_;
  // A condition an alias call is under: `cond` read in `scope`, taken when `then`.
  struct AliasCond {
    uint32_t cond = 0, scope = 0;
    bool then = true;
  };
  // A call under conditions that read parameters (a card or a psweep point may change
  // them, LRM 9.20:10): the local net is tied to its target by a 0 V source under them.
  struct CondTie {
    uint32_t local = 0, target = 0;
    std::vector<AliasCond> conds;
  };
  std::vector<CondTie> condTies_;
  std::vector<AliasCond> aliasConds_;
  bool readsName(uint32_t node) const {
    if (!node) return false;
    NodeKind k = ast.kind(NodeId(node));
    if (k == NodeKind::Ident || k == NodeKind::Member) return true;
    bool any = false;
    ast.forEachChild(NodeId(node), [&](NodeId ch) { any = any || readsName(ch.v); });
    return any;
  }
  // Writes an expression of `scope` (renamed as the flat module names things).
  void emitExprOf(uint32_t node, uint32_t scope) {
    ReplList saved;
    std::swap(saved, repl_);
    auto [a, b] = exprExtent(node);
    collect(node, scope);
    emitRange(a, b);
    std::swap(saved, repl_);
  }
  void aliasCallsIn(uint32_t scope, uint32_t node, std::vector<std::pair<uint32_t, Alias>>& joins) {
    if (!node) return;
    NodeId n(node);
    NodeKind k = ast.kind(n);
    if (k == NodeKind::If ||
        k == NodeKind::IfElse) {  // a constant condition picks its arm; another: neither is resolved
      IfView v{ast, n};
      aliasCallsIn(scope, v.cond().v, joins);  // `if ($analog_node_alias(n, "...") == 0) $error(...);` (7.8.6)
      elab::Value cv;
      ++el.quiet;
      bool known = el.constValue(scope, v.cond().v, cv, true);
      --el.quiet;
      if (!known) return;
      if (readsName(v.cond().v)) {  // a parameter's: both arms, each under its condition
        aliasConds_.push_back(AliasCond{v.cond().v, scope, true});
        aliasCallsIn(scope, v.thenStmt().v, joins);
        aliasConds_.back().then = false;
        aliasCallsIn(scope, v.elseStmt().v, joins);
        aliasConds_.pop_back();
        return;
      }
      bool taken = cv.isReal ? cv.r != 0.0 : lv::truth(cv.v) == Bit::One;
      aliasCallsIn(scope, taken ? v.thenStmt().v : v.elseStmt().v, joins);
      return;
    }
    if (k == NodeKind::Call && ts.kind(ast.mainToken(n)) == TK::SystemIdentifier) {
      std::string_view fn = el.tokText(ast.mainToken(n));
      std::span<const uint32_t> args = ast.list(n);
      if ((fn == "$analog_node_alias" || fn == "$analog_port_alias") && args.size() == 2) {
        int64_t result = 0;
        uint32_t target = kNone32;
        uint32_t a0 = el.unwrap(args[0]), a1 = el.unwrap(args[1]);
        elab::Entity local = ast.kind(NodeId(a0)) == NodeKind::Ident
                                 ? d.lookupLexical(scope, el.tokSym(ast.mainToken(NodeId(a0))))
                                 : elab::Entity{};
        // The path: a string literal, or a constant string expression (a string parameter
        // a connect rule sets, LRM 7.7.3): its bytes, most significant first.
        bool known = ast.kind(NodeId(a1)) == NodeKind::StringLit;
        std::string path;
        if (known) {
          path = el.tokText(ast.mainToken(NodeId(a1)));
          path = path.size() >= 2 ? path.substr(1, path.size() - 2) : std::string();
        } else {
          elab::Value cv;
          ++el.quiet;
          known = el.constValue(scope, a1, cv, true) && !cv.isReal && cv.v.width() % 8 == 0;
          --el.quiet;
          for (uint32_t b = known ? cv.v.width() / 8 : 0; b-- > 0;) {
            unsigned ch = 0;
            for (uint32_t i = 0; i < 8; ++i) ch |= (cv.v.bit(b * 8 + i) == Bit::One ? 1u : 0u) << i;
            if (ch) path.push_back(static_cast<char>(ch));
          }
        }
        if (local.kind == elab::Entity::Object && d.objects[local.id].kind == elab::ObjKind::Net &&
            !d.objects[local.id].isPort && d.objects[local.id].dims.empty() && !elems_.count(local.id) && known) {
          const bool rooted = path.starts_with("$root.");
          if (rooted) path = path.substr(6);
          std::vector<std::string> comps;
          for (size_t at = 0; at <= path.size();) {
            size_t dot = path.find('.', at);
            comps.push_back(path.substr(at, dot == std::string::npos ? std::string::npos : dot - at));
            if (dot == std::string::npos) break;
            at = dot + 1;
          }
          // The first component is the top-level module; then instances; then the net
          // (a scalar, or an element `bus[k]` of a vector).
          uint32_t cur = kNone32, obj = kNone32;
          int64_t index = kWhole;
          if (!rooted && comps.size() >= 2) {  // the search of 6.7: from the module that calls it, upward
            const Symbol first = c.strings.intern(comps[0]);
            if (elab::Entity e = d.lookupLexical(scope, first); e.kind == elab::Entity::Scope)
              cur = e.id;
            else if (uint32_t up = d.upwardScope(scope, first); up != kNone32)
              cur = up;
          }
          for (uint32_t t : cur == kNone32 ? d.topScopes : decltype(d.topScopes){})
            if (comps.size() >= 2 &&
                (comps[0] == c.strings.str(d.scopes[t].name) || comps[0] == c.strings.str(d.scopes[t].moduleName)))
              cur = t;
          bool ok = cur != kNone32;
          for (size_t i = 1; ok && i < comps.size(); ++i) {
            std::string nm = comps[i];
            if (i + 1 < comps.size()) {
              elab::Entity e = d.member(cur, c.strings.intern(nm));
              ok = e.kind == elab::Entity::Scope;
              if (ok) cur = e.id;
              continue;
            }
            if (size_t br = nm.find('['); br != std::string::npos && nm.back() == ']') {
              index = std::strtoll(nm.c_str() + br + 1, nullptr, 10);
              nm = nm.substr(0, br);
            }
            elab::Entity e = d.member(cur, c.strings.intern(nm));
            ok = e.kind == elab::Entity::Object && d.objects[e.id].kind == elab::ObjKind::Net;
            if (ok) obj = e.id;
          }
          if (ok) {
            const elab::Decl& t = d.objects[obj];
            if (t.hasRange != (index != kWhole)) ok = false;  // a whole vector, or a bit of a scalar
            if (ok && index != kWhole &&
                (index < std::min(t.range.left, t.range.right) || index > std::max(t.range.left, t.range.right)))
              ok = false;
            if (ok && fn == "$analog_port_alias" && !t.isPort) ok = false;
            Symbol dl = declDisc(local.id), dt = declDisc(obj);
            if (ok && dl.valid() && dt.valid() && !compatible(dl, dt)) ok = false;
            if (ok && netTarget(obj).obj == netTarget(local.id).obj) ok = false;
            if (ok && d.objects[local.id].hasRange && index != kWhole)
              ok = false;  // a whole local vector joins a scalar node only
          }
          if (ok) {
            result = 1;
            target = obj;
            if (!aliasConds_.empty() && index == kWhole && !d.objects[local.id].hasRange)
              condTies_.push_back(CondTie{local.id, obj, aliasConds_});
            else
              joins.emplace_back(local.id, Alias{obj, index});  // the last call for a net wins
          }
        }
        const std::string name(fn);
        if (local.kind != elab::Entity::Object || d.objects[local.id].kind != elab::ObjKind::Net) {
          rule(a0, "the first argument of `" + name +
                       "` is a net the module declares with a continuous discipline (LRM 9.20)");
        } else if (d.objects[local.id].isPort || connected_.contains(local.id)) {
          rule(a0, "the first argument of `" + name + "`, `" + std::string(c.strings.str(d.objects[local.id].name)) +
                       "`, is a port or connected to one: it must be a net of the module alone (LRM 9.20)");
        } else if (!known) {
          rule(a1, "the second argument of `" + name +
                       "` is a constant string: a literal or a string parameter (LRM 9.20)");
        } else {
          aliasNets_.insert(local.id);
          if (result) aliasTargets_.emplace_back(target, a1);
        }
        aliasCalls_[{scope, node}] = result;
        return;
      }
    }
    ast.forEachChild(n, [&](NodeId ch) { aliasCallsIn(scope, ch.v, joins); });
  }
  // Several top-level modules (LRM 6.2.1) are one system where one names what is in another
  // (`$root.supply.vdd`, 7.8.6): the flat module of the one that names it holds the others
  // too, under their own names. Of tops that name each other the last one is kept.
  std::unordered_set<uint32_t> absorbed_;
  void joinTops() {
    if (d.topScopes.size() < 2) return;
    std::unordered_map<uint32_t, std::vector<uint32_t>> names;  // top -> the tops named directly
    auto join = [&](uint32_t from, uint32_t to) {
      from = topOf_[from], to = topOf_[to];
      if (from != to && d.scopes[from].parent == 0 && d.scopes[to].parent == 0 &&
          !std::ranges::contains(names[from], to))
        names[from].push_back(to);
    };
    for (uint32_t o = 0; o < d.objects.size(); ++o)
      if (d.objects[o].kind == elab::ObjKind::Net && alias_[o].obj != kNone32)
        join(d.objects[o].scope, d.objects[alias_[o].obj].scope);
    for (const auto& [obj, bits] : elems_)
      for (const Alias& bit : bits)
        if (bit.obj != kNone32) join(d.objects[obj].scope, d.objects[bit.obj].scope);
    for (const CondTie& t : condTies_) join(d.objects[t.local].scope, d.objects[t.target].scope);
    if (ast.mayHave(NodeKind::Member))
      for (uint32_t s = 0; s < d.scopes.size(); ++s) {
        if (d.scopes[s].kind != elab::ScopeKind::Module || !d.scopes[s].defNode) continue;
        std::function<void(NodeId)> walk = [&](NodeId n) {
          if (ast.kind(n) != NodeKind::Member) return ast.forEachChild(n, walk);
          std::vector<elab::Elaborator::PathComp> comps;
          el.flattenPath(n.v, comps);
          size_t used = 0;
          uint32_t found = kNone32;
          ++el.quiet;
          const elab::Entity e = el.resolvePath(s, comps, used, &found);
          --el.quiet;
          if (e.kind == elab::Entity::Object)
            join(s, d.objects[e.id].scope);
          else if (e.kind == elab::Entity::Param)
            join(s, d.params[e.id].scope);
          else if (e.kind == elab::Entity::Branch)
            join(s, d.branches[e.id].scope);
          else if (e.kind == elab::Entity::Scope)
            join(s, e.id);
        };
        walk(NodeId(d.scopes[s].defNode));
      }
    if (names.empty()) return joinDesign();
    for (uint32_t t : d.topScopes) {
      std::vector<uint32_t> all;
      std::function<void(uint32_t)> reach = [&](uint32_t from) {
        for (uint32_t to : names[from])
          if (to != t && !std::ranges::contains(all, to)) all.push_back(to), reach(to);
      };
      reach(t);
      if (!all.empty()) joins_[t] = std::move(all);
    }
    for (const auto& [by, held] : joins_)
      for (uint32_t t : held) {
        const auto back = joins_.find(t);
        const bool both = back != joins_.end() && std::ranges::contains(back->second, by);
        if (!both || by > t) absorbed_.insert(t);
      }
    joinDesign();
  }
  // A run simulates the design: every module nobody instantiates (6.2.1), related to the others or
  // not. The one the testbench is of holds them. (A library has a device for each instead.)
  void joinDesign() {
    if (!runsDesign(c)) return;
    const uint32_t main = testbenchTop(c);
    uint32_t holder = kNone32;
    std::vector<uint32_t> tops;
    const std::unordered_set<uint32_t> design = designTops(c);
    for (uint32_t t : d.topScopes) {
      if (!design.contains(d.scopes[t].defNode) ||
          el.spiceNames.count(std::string(c.strings.str(d.scopes[t].moduleName))))
        continue;
      tops.push_back(t);
      if (d.scopes[t].defNode == main) holder = t;
    }
    if (holder == kNone32 || tops.size() < 2) return;
    std::vector<uint32_t>& held = joins_[holder];
    const std::unordered_set<uint32_t> named(held.begin(), held.end());
    for (uint32_t t : tops) {
      if (t == holder) continue;
      if (!named.contains(t)) held.push_back(t);
      absorbed_.insert(t);
    }
    absorbed_.erase(holder);
    if (c.mixed)
      for (uint32_t t : held) c.mixed->joinedTops.insert(d.scopes[t].path);
  }
  std::unordered_set<uint32_t> connected_;                   // nets that a port of an instance is connected to
  std::unordered_set<uint32_t> aliasNets_;                   // the first arguments of the alias calls ...
  std::vector<std::pair<uint32_t, uint32_t>> aliasTargets_;  // ... and what they reach, with the argument that says so
  // The items of a module or a generate block, as written.
  std::span<const uint32_t> scopeItems(const elab::Scope& sc) const {
    if (sc.kind == elab::ScopeKind::Module && sc.defNode) return ast.list(NodeId(sc.defNode));
    if (sc.kind != elab::ScopeKind::GenBlock) return {};
    if (ast.kind(NodeId(sc.defNode)) == NodeKind::GenBlock) return ast.list(NodeId(sc.defNode));
    return std::span<const uint32_t>(&sc.defNode, 1);
  }
  void resolveAliases() {
    std::vector<std::pair<uint32_t, Alias>> joins;
    if (ts.toks.size() && std::ranges::contains(ts.toks.column<TokenStream::Kind>(), TK::SystemIdentifier)) {
      for (const Alias& a : alias_)
        if (a.obj != kNone32) connected_.insert(a.obj);
      for (const auto& [obj, bits] : elems_)
        for (const Alias& bit : bits)
          if (bit.obj != kNone32) connected_.insert(bit.obj);
    }
    for (uint32_t s = 0; s < d.scopes.size(); ++s) {
      const elab::Scope& sc = d.scopes[s];
      for (uint32_t item : scopeItems(sc)) {
        uint32_t node = el.unwrap(item);
        if (ast.kind(NodeId(node)) == NodeKind::AnalogBlock &&
            ts.kind(ast.mainToken(NodeId(node)) + 1) == TK::KwInitial)
          aliasCallsIn(s, ast.lhs(NodeId(node)), joins);
      }
    }
    for (const auto& [target, node] : aliasTargets_)
      if (aliasNets_.contains(target))
        rule(node, "`" + std::string(c.strings.str(d.objects[target].name)) +
                       "` is itself the net of an alias call: an alias refers to a node that is none (LRM 9.20)");
    std::unordered_map<uint32_t, Alias> last;
    for (const auto& [local, target] : joins) last[local] = target;
    std::erase_if(condTies_, [&](const CondTie& t) { return last.count(t.local) != 0; });  // an unconditional call wins
    for (const auto& [local, target] : last) {
      if (d.objects[local].hasRange) {  // a whole vector: every bit joins the node (LRM 9.20)
        elems_[local].assign(static_cast<size_t>(d.objects[local].range.size()), target);
        continue;
      }
      if (alias_[local].obj == kNone32) alias_[local] = target;
    }
  }
  // The discipline of the flat net `obj` stands for: its class's; an instance's own copy of a
  // primitive's port whose flow it reads, without an attribute, is a segment of the net
  // outside and takes that net's (E.3.2.2).
  Symbol netClassDisc(uint32_t obj) const {
    if (auto pf = portFlowIso_.find(obj);
        pf != portFlowIso_.end() && pf->second.obj != kNone32 && !declDisc(obj).valid())
      if (auto it = classDisc_.find(netTarget(pf->second.obj).obj); it != classDisc_.end()) return it->second;
    auto it = classDisc_.find(netTarget(obj).obj);
    return it != classDisc_.end() ? it->second : Symbol();
  }
  Symbol declDisc(uint32_t obj) const {
    if (auto it = oocDisc_.find(obj); it != oocDisc_.end()) return it->second;
    const elab::Decl& o = d.objects[obj];
    if (o.isPort && isPrimitive(o.scope)) {
      if (auto pp = primPortAttr_.find(obj); pp != primPortAttr_.end()) return pp->second;
      auto it = primAttr_.find(o.scope);
      return it != primAttr_.end() ? it->second : Symbol();
    }
    return o.discipline;
  }
  void primitiveAttributes();

  // ---- setup ----
  void computeSystemParams();
  void crossInstanceRules();
  void generateRules();
  void generateItems(std::span<const uint32_t> items, bool inRegion, std::unordered_map<uint32_t, uint32_t>& labels);
  void readDisciplines();
  bool bindPorts();
  bool compatible(Symbol a, Symbol b) const;
  int strength(Symbol disc) const;
  Symbol baseNature(Symbol n) const {
    for (int guard = 0; guard < 64; ++guard) {
      auto it = natureParent_.find(n.v);
      if (it == natureParent_.end()) return n;
      n = Symbol(it->second);
    }
    return n;
  }
};

void Flattener::readDisciplines() {
  for (uint32_t child : ast.list(NodeId(0))) {
    NodeId n(child);
    while (ast.kind(n) == NodeKind::Attributed) n = ast.rhsNode(n);
    if (ast.kind(n) == NodeKind::NatureDecl) {
      Symbol name = el.tokSym(ast.mainToken(n));
      for (uint32_t a : ast.list(n)) {
        NodeId attr(a);
        if (ast.kind(attr) != NodeKind::NatureAttr) continue;
        uint32_t tok = ast.mainToken(attr);
        NodeId value = ast.lhsNode(attr);
        if (ts.kind(tok) == TK::Colon && value.v != 0) {  // derived nature
          if (ast.kind(value) == NodeKind::Ident)
            natureParent_[name.v] = el.tokSym(ast.mainToken(value)).v;
          else if (ast.kind(value) == NodeKind::Member) {  // discipline.potential / .flow: resolved below
            natureParent_[name.v] = 0;
            pendingDerived_.push_back({name, value.v});
          }
        }
        if (ts.kind(tok) == TK::KwAccess && value.v != 0 && ast.kind(value) == NodeKind::Ident)
          accessOf_[name.v] = el.tokSym(ast.mainToken(value)).v;
        if (ts.kind(tok) == TK::KwUnits && value.v != 0)
          unitsOf_[name.v] = std::string(tokenText(ts, c.sm, ast.mainToken(value)));
      }
    } else if (ast.kind(n) == NodeKind::DisciplineDecl) {
      DiscInfo di;
      di.known = true;
      for (uint32_t a : ast.list(n)) {
        NodeId item(a);
        if (ast.kind(item) != NodeKind::DisciplineItem) continue;
        TK k = ts.kind(ast.mainToken(item));
        uint32_t v = ast.lhs(item);
        if (k == TK::KwPotential)
          di.potential = el.tokSym(v);
        else if (k == TK::KwFlow)
          di.flow = el.tokSym(v);
        else if (k == TK::KwDomain)
          di.discrete = ts.kind(v) == TK::KwDiscrete;
      }
      discs_[el.tokSym(ast.mainToken(n)).v] = di;
    }
  }
  for (auto& [nature, member] : pendingDerived_) {
    NodeId m(member);
    Symbol disc = el.tokSym(ast.mainToken(ast.lhsNode(m)));
    auto it = discs_.find(disc.v);
    if (it == discs_.end()) {
      natureParent_.erase(nature.v);
      continue;
    }
    bool pot = ts.kind(ast.mainToken(m)) == TK::KwPotential || el.tokText(ast.mainToken(m)) == "potential";
    Symbol parent = pot ? it->second.potential : it->second.flow;
    if (parent.valid())
      natureParent_[nature.v] = parent.v;
    else
      natureParent_.erase(nature.v);
  }
  auto accessFunction = [&](Symbol nature) {  // its own, or the one it inherits from its parent (LRM 3.6.1.2)
    for (int guard = 0; nature.valid() && guard < 64; ++guard) {
      if (auto own = accessOf_.find(nature.v); own != accessOf_.end()) return Symbol(own->second);
      auto parent = natureParent_.find(nature.v);
      nature = parent == natureParent_.end() ? Symbol() : Symbol(parent->second);
    }
    return Symbol();
  };
  for (auto& [name, di] : discs_) {
    if ((di.potentialAccess = accessFunction(di.potential)).valid()) potentialAccess_.insert(di.potentialAccess.v);
    if ((di.flowAccess = accessFunction(di.flow)).valid()) flowAccess_.insert(di.flowAccess.v);
    di.potential = di.potential.valid() ? baseNature(di.potential) : di.potential;
    di.flow = di.flow.valid() ? baseNature(di.flow) : di.flow;
  }
}

// `(* port_discipline = "name" *)` on an instance of a SPICE primitive (LRM E.3.2.1): the
// discipline of its ports. On any other instance the attribute means nothing.
void Flattener::primitiveAttributes() {
  std::unordered_map<uint32_t, uint32_t> attrsOf;  // Instance (or a connection's expression) -> its Attributes
  for (uint32_t i = 1; i < ast.size(); ++i)
    if (ast.kind(NodeId(i)) == NodeKind::Attributed && ast.rhs(NodeId(i)) != 0)
      attrsOf[ast.rhs(NodeId(i))] = ast.lhs(NodeId(i));
  for (const auto& [node, attrs] : ast.sideAttributes)
    attrsOf.emplace(node, attrs);  // a connection's: `(* ... *) net` (kept beside the tree)
  auto read = [&](uint32_t attrs) -> Symbol {
    Symbol out;
    for (uint32_t spec : ast.list(NodeId(attrs))) {
      NodeId sp(spec);
      if (ast.kind(sp) != NodeKind::AttrSpec || el.tokText(ast.mainToken(sp)) != "port_discipline") continue;
      NodeId v = ast.lhsNode(sp);
      if (v.v == 0 || ast.kind(v) != NodeKind::StringLit) {
        rule(spec, "the value of `port_discipline` is a string naming a discipline (LRM E.3.2.1)");
        continue;
      }
      std::string_view t = el.tokText(ast.mainToken(v));
      Symbol disc = c.strings.intern(t.substr(1, t.size() >= 2 ? t.size() - 2 : 0));
      auto di = discs_.find(disc.v);
      if (di == discs_.end()) {
        rule(v.v, "`port_discipline` names `" + std::string(c.strings.str(disc)) +
                      "`, which is not a declared discipline (LRM E.3.2.1)");
        continue;
      }
      if (di->second.discrete) {
        rule(v.v, "`port_discipline` names the discrete discipline `" + std::string(c.strings.str(disc)) +
                      "`; an analog primitive needs a continuous one (LRM E.3.2.1)");
        continue;
      }
      out = disc;
    }
    return out;
  };
  for (uint32_t s = 0; s < d.scopes.size(); ++s) {
    if (!isPrimitive(s) || !d.scopes[s].instanceOf) continue;
    if (auto a = attrsOf.find(d.scopes[s].instanceOf);
        a != attrsOf.end() && ast.kind(NodeId(d.scopes[s].instanceOf)) == NodeKind::Instance)
      if (Symbol disc = read(a->second); disc.valid()) primAttr_[s] = disc;
    // ... or on one connection: `(* port_discipline = "..." *) net` (E.3.2.1).
    const std::vector<elab::PortInfo>& ports = d.modulePorts[s];
    for (const elab::PortBinding& pb : d.scopes[s].bindings)
      if (pb.actual && pb.port < ports.size() && ports[pb.port].obj != kNone32) {
        uint32_t attrs = ast.kind(NodeId(pb.actual)) == NodeKind::Attributed ? ast.lhs(NodeId(pb.actual)) : 0;
        if (!attrs)
          if (auto a = attrsOf.find(pb.actual); a != attrsOf.end()) attrs = a->second;
        if (attrs)
          if (Symbol disc = read(attrs); disc.valid()) primPortAttr_[ports[pb.port].obj] = disc;
      }
  }
}

// System parameters given to instances (LRM 6.3.6): `.$mfactor(m)` on the instance or
// `.$mfactor = m;` in a paramset. The multiplicity of an instance is the product down
// the hierarchy.
void Flattener::computeSystemParams() {
  // Table 9-29: an override is relative to the parent's value: positions add, angles add
  // modulo 360, flips and the multiplicity multiply.
  static constexpr std::string_view kNames[] = {"$mfactor", "$xposition", "$yposition", "$angle", "$hflip", "$vflip"};
  auto apply = [&](GeoSet& g, uint32_t scope) {
    auto sa = el.sysAssigns.find(scope);
    if (sa == el.sysAssigns.end()) return;
    for (const elab::Elaborator::SysAssign& as : sa->second) {
      std::string nm(kNames[as.which]);
      elab::Value v;
      ++el.quiet;
      bool ok = el.constValue(as.scope, as.value, v, true);
      --el.quiet;
      if (!ok) {
        rule(as.value, "the value of `" + nm + "` is a constant expression (LRM 6.3.6)");
        continue;
      }
      double x = v.isReal ? v.r : lv::toReal(v.v, true);
      // A value that reads a parameter is written out as an expression: a card or a
      // psweep point may give the parameter another value.
      bool dynamic = false;
      std::function<void(uint32_t)> scan = [&](uint32_t node) {
        if (dynamic || node == 0) return;
        NodeKind k = ast.kind(NodeId(node));
        if (k == NodeKind::Ident || k == NodeKind::Member) {
          dynamic = true;
          return;
        }
        ast.forEachChild(NodeId(node), [&](NodeId ch) { scan(ch.v); });
      };
      scan(as.value);
      Geo& t = g[as.which];
      switch (as.which) {
        case 0:
          if (!(x > 0)) rule(as.value, "Table 9-29 allows only $mfactor > 0");
          break;
        case 3:
          if (x < 0 || x >= 360) rule(as.value, "Table 9-29 allows only 0 <= $angle < 360");
          break;
        case 4:
        case 5:
          if (x != 1 && x != -1) rule(as.value, "Table 9-29 allows only +1 and -1 for `" + nm + "`");
          break;
        default: break;
      }
      bool product = as.which == 0 || as.which >= 4;
      if (dynamic)
        t.terms.push_back(GeoTerm{as.value, as.scope});
      else if (product)
        t.c *= x;
      else if (as.which == 3)
        t.c = std::fmod(t.c + x, 360.0);
      else
        t.c += x;
    }
  };
  sys_.assign(d.scopes.size(), identityGeo());
  // The top-level module's own values: a card sets them through an alias (`aliasparam rot
  // = $angle;`, LRM 3.4.7), else Table 9-29's defaults.
  for (uint32_t top : d.topScopes)
    for (uint32_t item :
         d.scopes[top].defNode ? ast.list(NodeId(d.scopes[top].defNode)) : std::span<const uint32_t>()) {
      uint32_t u = el.unwrap(item);
      if (ast.kind(NodeId(u)) != NodeKind::AliasParam) continue;
      NodeId t(ast.lhs(NodeId(u)));
      if (ast.kind(t) != NodeKind::Call || ts.kind(ast.mainToken(t)) != TK::SystemIdentifier) continue;
      int w = elab::Elaborator::systemParamIndex(el.tokText(ast.mainToken(t)));
      if (w > 0 && sys_[top][w].terms.empty()) sys_[top][w].terms.push_back(GeoTerm{0, top});
    }
  for (uint32_t s = 0; s < d.scopes.size(); ++s) {
    const elab::Scope& sc = d.scopes[s];
    if (sc.kind != elab::ScopeKind::Module || sc.instNode == 0) continue;
    GeoSet g = sys_[d.scopes[sc.parent].module];
    if (auto pc = el.paramsetChain.find(s); pc != el.paramsetChain.end())
      for (uint32_t ps : pc->second) {  // each paramset level reads the values its own level gives
        apply(g, ps);
        sys_[ps] = g;
      }
    apply(g, s);
    sys_[s] = g;
  }
}

// Lowering keys an unnamed branch by its two nets (lower_amir.cpp), so the branches two
// instances have between the same two nets would be one branch of the flat module, and a
// potential source of one would take over the flow contributions of the others (a switch
// branch). Where an instance contributes a potential to a pair other instances use too,
// every instance but the source's (the top's, if it is the top's) reaches the pair through
// a net of its own, tied to the pair by a 0 V source: its branch is then its own, and the
// circuit is the same. (A run without `solve` holds that net at 0, like every net the
// testbench does not name.) An instance that only reads the potential of the pair reads it directly.
// EXTEND(hierarchy): not needed once lowering keys branches by declaration.
void Flattener::isolateBranches() {
  struct Info {
    std::vector<uint32_t> owners, potentialOwners, users, contributors,
        flowReaders;  // users: owners that do more than read the potential
    bool potential = false;
  };
  auto add = [](std::vector<uint32_t>& to, uint32_t owner) {
    if (!std::ranges::contains(to, owner)) to.push_back(owner);
  };
  for (Access& acc : accesses_)
    if (acc.hierProbe)
      acc.owner = writerContributes_.count({acc.writer, pairKey(acc.a, acc.b)}) ? acc.writer : acc.target;
  // The accesses grouped by pair, in their own order within a pair.
  std::vector<std::pair<uint64_t, uint32_t>> byPair(accesses_.size());
  for (uint32_t i = 0; i < accesses_.size(); ++i) byPair[i] = {pairKey(accesses_[i].a, accesses_[i].b), i};
  std::ranges::sort(byPair);
  for (size_t first = 0, end; first < byPair.size(); first = end) {
    const uint64_t key = byPair[first].first;
    const uint32_t firstOwner = accesses_[byPair[first].second].owner;
    bool several = false;
    for (end = first; end < byPair.size() && byPair[end].first == key; ++end)
      several |= accesses_[byPair[end].second].owner != firstOwner;
    if (!several) continue;  // one instance's own branch
    Info in;
    for (size_t k = first; k < end; ++k) {
      const Access& acc = accesses_[byPair[k].second];
      add(in.owners, acc.owner);
      if (acc.contribution || !acc.potential) add(in.users, acc.owner);
      if (acc.contribution) add(in.contributors, acc.owner);
      if (!acc.potential && !acc.contribution) add(in.flowReaders, acc.owner);
      if (acc.potential && acc.contribution) add(in.potentialOwners, acc.owner), in.potential = true;
    }
    // A potential source, or a flow that is read back, is each instance's own branch: an
    // unnamed branch belongs to the module that writes it (LRM 5.4.2, 5.6.8.1), so a probe
    // of the pair inside an instance reads that instance's flow, not the sum of parallel ones.
    // (A flow written by one instance and read elsewhere stays one branch.)
    bool flowsMeet =
        !in.potential && in.contributors.size() >= 2 &&
        std::ranges::any_of(in.flowReaders, [&](uint32_t r) { return std::ranges::contains(in.contributors, r); });
    if (!(in.potential || flowsMeet)) continue;
    const Access& acc = accesses_[byPair[first].second];
    const auto [a, b] = pairOf(acc.a, acc.b);
    uint32_t keeper = !in.potentialOwners.empty()
                          ? (std::ranges::contains(in.potentialOwners, top_) ? top_ : in.potentialOwners[0])
                          : (std::ranges::contains(in.contributors, top_) ? top_ : in.contributors[0]);
    for (uint32_t o :
         in.potential ? in.users : in.contributors) {  // reading the pair's potential is the same through either branch
      if (o == keeper || o >= d.scopes.size()) continue;
      std::string_view rp = relPath(o);
      const std::string net = branchName(rp.empty() ? c.strings.str(d.scopes[o].name) : rp, a, b);
      iso_[{o, key}] = Iso{c.strings.intern(net), b, acc.disc, ast.mainToken(NodeId(d.scopes[o].defNode))};
    }
  }
  std::vector<std::tuple<uint32_t, std::string, const Iso*>> order;
  for (const auto& [at, iso] : iso_) {
    Symbol a(static_cast<uint32_t>(at.second >> 32)), b(static_cast<uint32_t>(at.second));
    order.emplace_back(at.first,
                       (a.valid() ? std::string(c.strings.str(a)) : std::string()) + "|" +
                           (b.valid() ? std::string(c.strings.str(b)) : std::string()),
                       &iso);
  }
  std::ranges::sort(order);
  isoOrder_.clear();
  for (const auto& [owner, names, iso] : order) isoOrder_.push_back(iso);
}

// Contributions that meet across instances (LRM 5.6.8.1).
void Flattener::crossInstanceRules() {
  if (sources_.empty()) return;
  // A branch with potential contributions from one instance and flow contributions from
  // another would be a switch branch across the hierarchy.
  std::unordered_map<std::string, std::vector<const Source*>> byBranch;
  for (const Source& src : sources_) byBranch[src.branch].push_back(&src);
  for (auto& [branch, list] : byBranch) {
    for (const Source* x : list) {
      if (!x->potential) continue;
      for (const Source* y : list)
        if (!y->potential && x->owner != y->owner && (x->hier || y->hier)) {
          const Source* h = y->hier ? y : x;
          const Source* o = h == y ? x : y;
          rule(h->node,
               "this " + std::string(h->potential ? "potential" : "flow") + " contribution and the " +
                   (o->potential ? "potential" : "flow") + " contribution of `" +
                   std::string(relPath(o->owner).empty() ? c.strings.str(d.scopes[o->owner].name) : relPath(o->owner)) +
                   "` would make the branch a switch branch across the hierarchy (LRM 5.6.8.1)");
          return;
        }
    }
  }
  // A potential source the writer creates between nets of another instance must not close
  // a loop of potential sources.
  std::unordered_map<uint32_t, uint32_t> parent;  // by the nets' names
  std::function<uint32_t(uint32_t)> find = [&](uint32_t x) -> uint32_t {
    auto it = parent.find(x);
    if (it == parent.end() || it->second == x) return x;
    return it->second = find(it->second);
  };
  // A loop whose sources are all written in one module is that module's own (its author sees
  // it): only a loop that also holds another instance's source is refused.
  std::unordered_map<uint32_t, std::vector<uint32_t>> ownersOf;  // a component -> the instances with a source in it
  auto join = [&](uint32_t a, uint32_t b, uint32_t owner) {
    std::vector<uint32_t> merged = ownersOf[b];
    if (a != b)
      for (uint32_t o : ownersOf[a])
        if (!std::ranges::contains(merged, o)) merged.push_back(o);
    if (!std::ranges::contains(merged, owner)) merged.push_back(owner);
    parent[a] = b;
    ownersOf[b] = std::move(merged);
  };
  std::unordered_set<std::string> seenBranch;
  for (const Source& src : sources_) {
    if (!src.potential || src.named || src.hier) continue;
    if (!seenBranch.insert(src.branch).second) continue;
    join(find(src.a.v), find(src.b.v), src.owner);
  }
  for (const Source& src : sources_) {
    if (!src.potential || src.named || !src.hier) continue;
    const uint32_t a = find(src.a.v), b = find(src.b.v);
    if (a == b) {
      uint32_t other = kNone32;
      for (uint32_t o : ownersOf[a])
        if (o != src.owner && other == kNone32) other = o;
      if (other != kNone32) {
        std::string who(relPath(other).empty() ? c.strings.str(d.scopes[other].name) : relPath(other));
        rule(src.node, "this potential contribution closes a loop of potential sources with a contribution from `" +
                           who + "` (LRM 5.6.8.1)");
        return;
      }
    }
    join(a, b, src.owner);
  }
}

// Rules of LRM 6.6 that hold for every module, whether or not a construct is selected.
void Flattener::generateRules() {
  for (uint32_t child : ast.list(NodeId(0))) {
    NodeId m(el.unwrap(child));
    if (ast.kind(m) != NodeKind::Module) continue;
    std::unordered_map<uint32_t, uint32_t> labels;
    generateItems(ast.list(m), false, labels);
    // A parameter port list declares at least one parameter, and no localparam (LRM 6.2, A.1.3).
    std::span<const uint32_t> items = ast.list(m);
    if (!items.empty() && ast.kind(NodeId(items[0])) == NodeKind::ParamPortList) {
      std::span<const uint32_t> groups = ast.list(NodeId(items[0]));
      if (groups.empty()) rule(items[0], "a parameter port list `#()` declares at least one parameter (LRM 6.2)");
      for (uint32_t g : groups)
        if (ast.kind(NodeId(g)) == NodeKind::ParamGroup && ts.kind(ast.mainToken(NodeId(g))) == TK::KwLocalparam)
          rule(g, "a parameter port list declares parameters, not localparams (LRM 6.2)");
    }
  }
  for (uint32_t i = 1; i < ast.size(); ++i) {
    NodeId n(i);
    if (ast.kind(n) == NodeKind::Instance && ast.lhs(n) && ast.kind(ast.lhsNode(n)) == NodeKind::ParamAssigns) {
      std::span<const uint32_t> list = ast.list(ast.lhsNode(n));
      if (list.empty() && ts.kind(ast.mainToken(ast.lhsNode(n))) != TK::Hash)
        rule(ast.lhs(n), "a parameter override `#()` gives at least one value (LRM 6.3.2)");
      std::unordered_set<uint32_t> seen;
      for (uint32_t o : list)
        if (ast.kind(NodeId(o)) == NodeKind::ParamAssign && !seen.insert(el.tokSym(ast.mainToken(NodeId(o))).v).second)
          rule(o, "the parameter `" + std::string(el.tokText(ast.mainToken(NodeId(o)))) +
                      "` is overridden twice in one instance (LRM 6.3.2)");
    }
    // $mfactor multiplying a flow contribution scales it twice (LRM 6.3.6).
    if (ast.kind(n) == NodeKind::Contribution && isFlowAccess(ast.lhs(n))) {
      std::function<bool(uint32_t)> factor = [&](uint32_t e) -> bool {
        NodeId x(e);
        NodeKind k = ast.kind(x);
        if (k == NodeKind::Call && ts.kind(ast.mainToken(x)) == TK::SystemIdentifier &&
            el.tokText(ast.mainToken(x)) == "$mfactor")
          return true;
        if (k == NodeKind::Binary && ts.kind(ast.mainToken(x)) == TK::Star)
          return factor(ast.lhs(x)) || factor(ast.rhs(x));
        if (k == NodeKind::Binary && ts.kind(ast.mainToken(x)) == TK::Slash) return factor(ast.lhs(x));
        if (k == NodeKind::Unary) return factor(ast.lhs(x));
        return false;
      };
      if (factor(ast.rhs(n)))
        rule(ast.rhs(n),
             "a flow contribution is multiplied by $mfactor already; multiplying it by $mfactor again scales it twice "
             "(LRM 6.3.6)");
    }
  }
}

void Flattener::generateItems(std::span<const uint32_t> items, bool inRegion,
                              std::unordered_map<uint32_t, uint32_t>& labels) {
  auto labelOf = [&](uint32_t arm) -> uint32_t {
    uint32_t b = el.unwrap(arm);
    if (b && ast.kind(NodeId(b)) == NodeKind::GenBlock && !ast.list(NodeId(b)).empty() &&
        ast.kind(NodeId(ast.list(NodeId(b))[0])) == NodeKind::Label)
      return ast.mainToken(NodeId(ast.list(NodeId(b))[0]));
    return 0;
  };
  // The arms of one construct may share a name (only one exists); two constructs may not.
  std::function<void(uint32_t, std::vector<uint32_t>&)> arms = [&](uint32_t node, std::vector<uint32_t>& out) {
    uint32_t n = el.unwrap(node);
    if (!n) return;
    switch (ast.kind(NodeId(n))) {
      case NodeKind::GenIf:
        arms(ast.pairFirst(ast.rhs(NodeId(n))).v, out);
        arms(ast.pairSecond(ast.rhs(NodeId(n))).v, out);
        return;
      case NodeKind::GenCase:
        for (uint32_t it : ast.list(NodeId(n))) {
          if (ast.kind(NodeId(it)) == NodeKind::CaseItem)
            arms(ast.list(NodeId(it)).back(), out);
          else if (ast.kind(NodeId(it)) == NodeKind::CaseDefault)
            arms(ast.lhs(NodeId(it)), out);
        }
        return;
      default: out.push_back(n); return;
    }
  };
  auto body = [&](uint32_t arm) {
    uint32_t b = el.unwrap(arm);
    if (!b) return;
    std::unordered_map<uint32_t, uint32_t> inner;
    if (ast.kind(NodeId(b)) == NodeKind::GenBlock) {
      for (uint32_t it : ast.list(NodeId(b))) {
        uint32_t x = el.unwrap(it);
        if (ast.kind(NodeId(x)) == NodeKind::ParamGroup && ts.kind(ast.mainToken(NodeId(x))) == TK::KwParameter)
          rule(x, "a generate block can declare a `localparam`, not a `parameter` (LRM 6.6)");
      }
      generateItems(ast.list(NodeId(b)), true, inner);
    } else {
      generateItems(std::span<const uint32_t>(&b, 1), true, inner);
    }
  };
  for (uint32_t item : items) {
    uint32_t n = el.unwrap(item);
    switch (ast.kind(NodeId(n))) {
      case NodeKind::GenerateRegion:
        if (inRegion) rule(n, "a generate region cannot contain another generate region (LRM 6.6)");
        generateItems(ast.list(NodeId(n)), true, labels);
        break;
      case NodeKind::GenBlock:
        rule(n, "a generate block must be the body of a loop or conditional generate construct (LRM 6.6)");
        break;
      case NodeKind::GenIf:
      case NodeKind::GenCase:
      case NodeKind::GenFor: {
        std::vector<uint32_t> list;
        if (ast.kind(NodeId(n)) == NodeKind::GenFor) {
          std::span<const uint32_t> parts = ast.list(NodeId(n));
          if (parts.size() == 4) list.push_back(el.unwrap(parts[3]));
        } else {
          arms(n, list);
        }
        std::unordered_set<uint32_t> mine;
        for (uint32_t a : list) {
          uint32_t tok = labelOf(a);
          if (tok) {
            Symbol s = el.tokSym(tok);
            if (!mine.count(s.v)) {
              if (auto it = labels.find(s.v); it != labels.end()) {
                sink()
                    .report(DiagId::SemaRedefinition, DiagSpan::token(tok))
                    .arg("generate block")
                    .arg(c.strings.str(s))
                    .label("another generate construct of this scope has this name")
                    .secondary(DiagSpan::token(it->second), "first used here");
                failed_ = true;
              } else {
                labels.emplace(s.v, tok);
              }
              mine.insert(s.v);
            }
          }
          body(a);
        }
        break;
      }
      default: break;
    }
  }
}

int Flattener::strength(Symbol disc) const {
  auto it = discs_.find(disc.v);
  if (it == discs_.end()) return 1;
  return it->second.potential.valid() || it->second.flow.valid() ? 2 : 1;
}

bool Flattener::compatible(Symbol a, Symbol b) const {
  if (a == b || !a.valid() || !b.valid()) return true;
  auto ia = discs_.find(a.v), ib = discs_.find(b.v);
  if (ia == discs_.end() || ib == discs_.end()) return true;  // sema reports an unknown discipline
  const DiscInfo &x = ia->second, &y = ib->second;
  if (x.discrete != y.discrete) return false;
  // LRM 3.11.1: natures are compatible when their units are (the Units Value Rule).
  auto units = [&](Symbol n) {
    uint32_t v = n.v;
    for (int depth = 0; depth < 16; ++depth) {
      auto u = unitsOf_.find(v);
      if (u != unitsOf_.end()) return u->second;
      auto p = natureParent_.find(v);
      if (p == natureParent_.end() || p->second == 0) break;
      v = p->second;
    }
    return std::string();
  };
  auto same = [&](Symbol p, Symbol q) {
    return !p.valid() || !q.valid() || p == q || (!units(p).empty() && units(p) == units(q));
  };
  return same(x.potential, y.potential) && same(x.flow, y.flow);
}

// Port binding (LRM 6.5): every port of a child instance becomes the net its parent
// connects to it, so the two are one node of the flat module.
// `inst.branch(<x>)` read in `scope`: the port object x of instance inst, or kNone32.
uint32_t Flattener::branchPortOf(uint32_t hierCall, uint32_t scope) {
  std::span<const uint32_t> hc = ast.list(NodeId(hierCall));
  if (hc.size() != 2 || ast.kind(NodeId(hc[0])) != NodeKind::Member ||
      el.tokText(ast.mainToken(NodeId(hc[0]))) != "branch" || ast.kind(NodeId(hc[1])) != NodeKind::PortBranch ||
      ts.kind(ast.mainToken(NodeId(hc[1]))) != TK::Identifier)
    return kNone32;
  std::vector<elab::Elaborator::PathComp> comps;
  el.flattenPath(ast.lhs(NodeId(hc[0])), comps);
  size_t used = 0;
  uint32_t found = kNone32;
  ++el.quiet;
  elab::Entity e = el.resolvePath(scope, comps, used, &found);
  --el.quiet;
  if (e.kind != elab::Entity::Scope || used != comps.size()) return kNone32;
  elab::Entity p = d.lookupLexical(e.id, el.tokSym(ast.mainToken(NodeId(hc[1]))));
  if (p.kind != elab::Entity::Object || !d.objects[p.id].isPort || d.objects[p.id].scope != e.id ||
      d.objects[p.id].hasRange)
    return kNone32;
  return p.id;
}

void Flattener::findPortFlowReads() {
  portFlowIso_.clear();
  if (!ast.mayHave(NodeKind::HierCall) && !ast.mayHave(NodeKind::PortBranch)) return;
  std::unordered_map<uint32_t, bool> reads;  // module -> whether it holds one of the two at all
  std::function<bool(NodeId)> holds = [&](NodeId n) {
    bool found = ast.kind(n) == NodeKind::HierCall || ast.kind(n) == NodeKind::PortBranch;
    ast.forEachChild(n, [&](NodeId ch) { found = found || holds(ch); });
    return found;
  };
  for (uint32_t sc = 0; sc < d.scopes.size(); ++sc) {
    const elab::Scope& scope = d.scopes[sc];
    if (scope.kind != elab::ScopeKind::Module || !scope.defNode || ast.kind(NodeId(scope.defNode)) != NodeKind::Module)
      continue;
    if (auto [it, fresh] = reads.emplace(scope.defNode, false);
        fresh ? !(it->second = holds(NodeId(scope.defNode))) : !it->second)
      continue;
    std::function<void(NodeId)> walk = [&](NodeId n) {
      if (ast.kind(n) == NodeKind::HierCall)
        if (uint32_t obj = branchPortOf(n.v, sc); obj != kNone32 && d.scopes[d.objects[obj].scope].instNode != 0) {
          portFlowIso_.emplace(obj, Alias{});
          return;
        }
      if (ast.kind(n) == NodeKind::PortBranch && ts.kind(ast.mainToken(n)) == TK::Identifier) {
        elab::Entity e = d.lookupLexical(sc, el.tokSym(ast.mainToken(n)));
        if (scope.instNode != 0 && e.kind == elab::Entity::Object && d.objects[e.id].isPort &&
            d.objects[e.id].scope == sc && !d.objects[e.id].hasRange)
          portFlowIso_.emplace(e.id, Alias{});
        return;
      }
      ast.forEachChild(n, walk);
    };
    walk(NodeId(scope.defNode));
  }
}

bool Flattener::bindPorts() {
  bool ok = true;
  alias_.assign(d.objects.size(), Alias{});
  findPortFlowReads();
  readOutOfContext();
  for (uint32_t s = 0; s < d.scopes.size(); ++s) {
    const elab::Scope& sc = d.scopes[s];
    if (sc.kind != elab::ScopeKind::Module || sc.instNode == 0) continue;
    uint32_t parent = sc.parent;
    const std::vector<elab::PortInfo>& ports = d.modulePorts[s];
    std::string inst(c.strings.str(sc.name));
    for (const elab::PortBinding& pb : sc.bindings) {
      if (pb.port >= ports.size() || pb.actual == 0) continue;
      const elab::PortInfo& pi = ports[pb.port];
      std::string portName(c.strings.str(pi.name));
      uint32_t actual = el.unwrap(pb.actual);
      if (pi.obj == kNone32) {  // a port expression (LRM 6.5.1): bit by bit; a null port connects nothing
        if (pi.exprNode == 0) continue;
        std::vector<Alias> inner, outer;
        std::string why;
        bool good = actualBits(s, pi.exprNode, inner, why);
        if (good) good = connectedBits(sc, actual, inner.size(), outer, why);
        if (good && inner.size() != outer.size())
          good = false, why = "the port is " + std::to_string(inner.size()) + " bit(s) wide, the connection " +
                              std::to_string(outer.size());
        for (size_t b = 0; good && b < inner.size(); ++b) {
          if (!compatible(declDisc(inner[b].obj), declDisc(outer[b].obj))) {
            sink()
                .report(DiagId::HierPortDiscipline, el.span(actual))
                .arg(portName)
                .arg(inst)
                .arg(c.strings.str(declDisc(inner[b].obj)))
                .arg(c.strings.str(declDisc(outer[b].obj)));
            good = false;
            why.clear();
            break;
          }
        }
        if (!good) {
          if (!why.empty()) sink().report(DiagId::HierPortActual, el.span(actual)).arg(portName).arg(inst).arg(why);
          ok = false;
          continue;
        }
        for (size_t b = 0; b < inner.size(); ++b) joinBit(inner[b], outer[b]);
        continue;
      }
      NodeKind k = ast.kind(NodeId(actual));
      if (k == NodeKind::RangeSelect || k == NodeKind::Concat) {  // bit by bit (LRM 6.5.7)
        const elab::Decl& port = d.objects[pi.obj];
        std::vector<Alias> bits;
        std::string why;
        if (!connectedBits(sc, actual, port.width, bits, why)) {
          if (!why.empty()) sink().report(DiagId::HierPortActual, el.span(actual)).arg(portName).arg(inst).arg(why);
          ok = false;
          continue;
        }
        if (bits.size() != port.width) {
          sink()
              .report(DiagId::HierPortActual, el.span(actual))
              .arg(portName)
              .arg(inst)
              .arg("the port is " + std::to_string(port.width) + " bit(s) wide, the connection " +
                   std::to_string(bits.size()));
          ok = false;
          continue;
        }
        bool good = true;
        for (const Alias& b : bits)
          if (!compatible(declDisc(pi.obj), declDisc(b.obj))) {
            sink()
                .report(DiagId::HierPortDiscipline, el.span(actual))
                .arg(portName)
                .arg(inst)
                .arg(c.strings.str(declDisc(pi.obj)))
                .arg(c.strings.str(declDisc(b.obj)))
                .secondary(el.span(port.node), "the port's discipline");
            good = false;
            break;
          }
        if (!good) {
          ok = false;
          continue;
        }
        if (!port.hasRange)
          alias_[pi.obj] = bits[0];
        else
          elems_[pi.obj].assign(bits.rbegin(), bits.rend());  // by offset from the LSB
        continue;
      }
      if (k != NodeKind::Ident && k != NodeKind::Member && k != NodeKind::Index) {
        sink().report(DiagId::HierUnsupported, el.span(actual)).arg("an expression as a port connection");
        ok = false;
        continue;
      }
      std::vector<elab::Elaborator::PathComp> comps;
      el.flattenPath(actual, comps);
      size_t used = 0;
      uint32_t found = kNone32;
      ++el.quiet;
      elab::Entity e = el.resolvePath(parent, comps, used, &found);
      --el.quiet;
      if (e.kind != elab::Entity::Object) {
        sink()
            .report(DiagId::HierPortActual, el.span(actual))
            .arg(portName)
            .arg(inst)
            .arg("it must be connected to a net");
        ok = false;
        continue;
      }
      const elab::Decl& net = d.objects[e.id];
      if (net.implicit && ts.defaultNettypeNone(ast.mainToken(NodeId(actual)))) {
        sink()
            .report(DiagId::HierPortActual, el.span(actual))
            .arg(portName)
            .arg(inst)
            .arg("`" + std::string(c.strings.str(net.name)) +
                 "` is not declared, and `default_nettype none forbids an implicit net (IEEE 1364-2005 19.2)");
        ok = false;
        continue;
      }
      // A variable may drive a digital input port (IEEE 1364-2005 12.3.9.2): the port reads it.
      bool digitalInput =
          d.objects[pi.obj].dir == elab::PortDir::Input && !declDisc(pi.obj).valid() && !net.discipline.valid();
      if (net.kind != elab::ObjKind::Net && !digitalInput) {
        sink()
            .report(DiagId::HierPortActual, el.span(actual))
            .arg(portName)
            .arg(inst)
            .arg("it is connected to the variable `" + std::string(c.strings.str(net.name)) +
                 "`, not to a net (LRM 6.5.4)");
        ok = false;
        continue;
      }
      const elab::Decl& port = d.objects[pi.obj];
      int64_t index = kWhole;
      if (used + 1 == comps.size() && comps.back().isIndex) {
        int64_t v = 0;
        if (!el.constInt(parent, comps.back().node, v, "a port connection index")) {
          ok = false;
          continue;
        }
        if (!net.hasRange || net.range.offset(v) < 0) {
          sink()
              .report(DiagId::HierPortActual, el.span(actual))
              .arg(portName)
              .arg(inst)
              .arg(net.hasRange
                       ? "the index " + std::to_string(v) + " is outside the range of `" +
                             std::string(c.strings.str(net.name)) + "`"
                       : "`" + std::string(c.strings.str(net.name)) + "` is a scalar net and cannot be indexed");
          ok = false;
          continue;
        }
        index = v;
      } else if (used != comps.size()) {
        sink().report(DiagId::HierUnsupported, el.span(actual)).arg("this port connection");
        ok = false;
        continue;
      }
      uint32_t width = index != kWhole ? 1 : net.width;
      const bool distributed = sc.arrayCount > 1 && width != port.width && width == port.width * sc.arrayCount;
      if (distributed) width = port.width;
      if (width != port.width) {
        sink()
            .report(DiagId::HierPortActual, el.span(actual))
            .arg(portName)
            .arg(inst)
            .arg("the port is " + std::to_string(port.width) + " bit(s) wide, the net connected to it " +
                 std::to_string(width));
        ok = false;
        continue;
      }
      bool otherRange =
          distributed || (index == kWhole && port.hasRange &&
                          (port.range.left != net.range.left || port.range.right != net.range.right) && port.width > 1);
      if (!compatible(declDisc(pi.obj), declDisc(e.id))) {
        sink()
            .report(DiagId::HierPortDiscipline, el.span(actual))
            .arg(portName)
            .arg(inst)
            .arg(c.strings.str(declDisc(pi.obj)))
            .arg(c.strings.str(declDisc(e.id)))
            .secondary(el.span(port.node), "the port's discipline");
        ok = false;
        continue;
      }
      if (otherRange) {  // bit by bit, the most significant bits together (LRM 6.5.7)
        std::vector<Alias> bits;
        std::string why;
        connectedBits(sc, actual, port.width, bits, why);
        if (!port.hasRange)
          alias_[pi.obj] = bits[0];
        else
          elems_[pi.obj].assign(bits.rbegin(), bits.rend());
        continue;
      }
      if (auto it = portFlowIso_.find(pi.obj); it != portFlowIso_.end() && index == kWhole && !port.hasRange) {
        it->second = Alias{e.id, kWhole};
        continue;
      }
      alias_[pi.obj] = Alias{e.id, index};
    }
  }
  if (!ok) return false;
  resolveAliases();
  // The discipline of each net class: the representative's own, else one of its members'.
  std::unordered_set<uint32_t>
      primitiveClass;  // classes with a primitive's port: electrical when nothing else says (E.3.2.2)
  for (uint32_t o = 0; o < d.objects.size(); ++o) {
    const elab::Decl& decl = d.objects[o];
    if (decl.kind != elab::ObjKind::Net) continue;
    if (auto el2 = elems_.find(o); el2 != elems_.end()) {  // each bit's net takes the port's discipline
      Symbol disc = declDisc(o);
      for (size_t b = 0; b < el2->second.size(); ++b) {
        uint32_t t = elemTarget(o, decl.range.left >= decl.range.right ? decl.range.right + static_cast<int64_t>(b)
                                                                       : decl.range.right - static_cast<int64_t>(b))
                         .obj;
        if (decl.isPort && isPrimitive(decl.scope)) primitiveClass.insert(t);
        if (disc.valid()) classDisc_.emplace(t, disc);
      }
      continue;
    }
    if (decl.isPort && isPrimitive(decl.scope)) primitiveClass.insert(netTarget(o).obj);
    Symbol disc = declDisc(o);
    if (!disc.valid()) continue;
    Alias t = netTarget(o);
    if (oocDisc_.count(o)) continue;  // an out-of-context declaration decides the class (below)
    auto [it, fresh] = classDisc_.emplace(t.obj, disc);
    if (!fresh && !compatible(it->second, disc)) {
      sink()
          .report(DiagId::HierPortDiscipline, el.span(decl.node))
          .arg(c.strings.str(decl.name))
          .arg(c.strings.str(d.scopes[d.scopes[decl.scope].module].name))
          .arg(c.strings.str(disc))
          .arg(c.strings.str(it->second));
      ok = false;
    }
    // The class takes the most specific discipline: one that binds natures wins over a
    // natureless or domainless one (LRM 3.11, 7.x discipline resolution); else the
    // representative's own.
    if (strength(disc) > strength(it->second) || (t.obj == o && strength(disc) == strength(it->second)))
      it->second = disc;
  }
  for (const auto& [o, disc] : oocDisc_) {
    const uint32_t net = netTarget(o).obj;
    classDisc_[net] = disc;
    oocNets_.insert(net);
  }
  // Every continuous segment of a class, for the node's tolerance (LRM 7.2.4).
  for (uint32_t o = 0; o < d.objects.size(); ++o) {
    if (d.objects[o].kind != elab::ObjKind::Net) continue;
    Symbol disc = declDisc(o);
    if (!disc.valid()) continue;
    auto join = [&](const Alias& t) {
      std::vector<Symbol>& v = t.index == kWhole ? segDisc_[t.obj] : bitDisc_[{t.obj, t.index}];
      if (std::find(v.begin(), v.end(), disc) == v.end()) v.push_back(disc);
    };
    if (auto bits = elems_.find(o); bits == elems_.end())
      join(netTarget(o));
    else
      for (const Alias& t : bits->second)  // a vector port whose bits are different nets
        if (t.obj != kNone32) join(t);
  }
  for (auto& [bit, v] : bitDisc_)
    if (auto it = classDisc_.find(bit.first);
        it != classDisc_.end() && std::find(v.begin(), v.end(), it->second) == v.end())
      v.push_back(it->second);
  for (auto& [rep, v] : segDisc_)
    if (auto it = classDisc_.find(rep); it != classDisc_.end() && std::find(v.begin(), v.end(), it->second) == v.end())
      v.push_back(it->second);
  resolveOocNodesets();
  for (const auto& [obj, outside] :
       portFlowIso_)  // the net outside a primitive's own copy of a port is a segment of it too
    if (outside.obj != kNone32 && primitiveClass.count(netTarget(obj).obj))
      primitiveClass.insert(netTarget(outside.obj).obj);
  for (uint32_t rep : primitiveClass) classDisc_.emplace(rep, c.strings.intern("electrical"));
  return ok;
}

// ---- declarations ----------------------------------------------------------------------------------
void Flattener::netDecl(uint32_t obj, uint32_t locTok) {
  const elab::Decl& o = d.objects[obj];
  Symbol disc = o.discipline;
  if (Symbol cd = netClassDisc(obj); cd.valid()) disc = cd;
  if (disc.valid())
    name(c.strings.str(disc), locTok);
  else if (c.language == Language::VerilogA)
    return;  // no discipline anywhere: sema reports the uses
  else
    push(TK::KwWire, locTok);
  if (o.hasRange) {
    push(TK::LBracket, locTok);
    intLit(o.range.left, locTok);
    push(TK::Colon, locTok);
    intLit(o.range.right, locTok);
    push(TK::RBracket, locTok);
  }
  name(netSym(obj), locTok);
  for (const elab::Dim& dim : o.dims) {
    push(TK::LBracket, locTok);
    intLit(dim.left, locTok);
    push(TK::Colon, locTok);
    intLit(dim.right, locTok);
    push(TK::RBracket, locTok);
  }
  // A nodeset (LRM 3.6.3.2): `electrical n = v;` keeps its value, read in the net's scope;
  // a hierarchical one wins.
  if (auto h = oocNodeset_.find(obj); h != oocNodeset_.end()) {
    push(TK::Assign, locTok);
    copyNode(h->second.value, h->second.scope, firstToken(NodeId(h->second.value)), lastToken(NodeId(h->second.value)));
  } else if (ast.kind(NodeId(o.node)) == NodeKind::NetDecl)
    for (uint32_t ch : ast.list(NodeId(o.node))) {
      NodeId x(ch);
      if (ast.kind(x) != NodeKind::Declarator || el.tokSym(ast.mainToken(x)) != o.name || ast.list(x).empty()) continue;
      uint32_t v = ast.list(x).back();
      push(TK::Assign, locTok);
      copyNode(v, o.scope, firstToken(NodeId(v)), lastToken(NodeId(v)));
    }
  push(TK::Semi, locTok);
}

// The nets a scope declares that are nets of their own (not a child's port).
void Flattener::netsOfScope(uint32_t scope) {
  bool topModule = scope == top_;
  for (uint32_t o : objectsOf_.of(scope)) {
    const elab::Decl& decl = d.objects[o];
    if (decl.kind != elab::ObjKind::Net || alias_[o].obj != kNone32 || (elems_.count(o) && !ownBits(o))) continue;
    uint32_t loc = decl.declTok ? decl.declTok : ast.mainToken(NodeId(decl.node));
    if (topModule && ansiPorts_.count(o)) {
      push(decl.dir == elab::PortDir::Input    ? TK::KwInput
           : decl.dir == elab::PortDir::Output ? TK::KwOutput
                                               : TK::KwInout,
           loc);
      name(netSym(o), loc);
      push(TK::Semi, loc);
      netDecl(o, loc);
      continue;
    }
    if (topModule) {
      // The top's declarations are copied as written; add the discipline a port
      // connection gives a net that was declared without one.
      if (decl.discipline.valid() || (decl.typeDecl && !decl.implicit)) continue;
      auto it = classDisc_.find(netTarget(o).obj);
      if (it == classDisc_.end() && !decl.implicit) continue;
      if (it == classDisc_.end() && c.language == Language::VerilogA) continue;
      netDecl(o, loc);
      continue;
    }
    netDecl(o, loc);
  }
}

// `(* desc="...", units="...", type="instance" *)` of a declaration of the top module: its
// parameters', nets' and output variables' (LRM 3.2.1, 3.4.1) hold for the flat module too.
void Flattener::declAttributes(uint32_t item) {
  bool any = false;
  uint32_t last = 0;
  for (NodeId n(item); ast.kind(n) == NodeKind::Attributed; n = ast.rhsNode(n))
    for (uint32_t spec : ast.list(ast.lhsNode(n))) {
      NodeId s(spec);
      if (ast.kind(s) != NodeKind::AttrSpec || !ast.lhs(s) || ast.kind(ast.lhsNode(s)) != NodeKind::StringLit) continue;
      const uint32_t nameTok = ast.mainToken(s), value = ast.mainToken(ast.lhsNode(s));
      if (std::string_view t = el.tokText(nameTok); t != "desc" && t != "units" && t != "type") continue;
      push(any ? TK::Comma : TK::AttrOpen, nameTok);
      copy(nameTok);
      push(TK::Assign, nameTok);
      copy(value);
      any = true;
      last = value;
    }
  if (any) push(TK::AttrClose, last);
}

void Flattener::params(uint32_t scope, uint32_t group, uint32_t item) {
  NodeId g(group);
  std::span<const uint32_t> parts = ast.list(g);
  uint32_t firstDecl = 0;
  for (uint32_t p : parts)
    if (ast.kind(NodeId(p)) == NodeKind::ParamDecl) {
      firstDecl = p;
      break;
    }
  if (!firstDecl) return;
  uint32_t headA = ast.mainToken(g), headB = ast.mainToken(NodeId(firstDecl)) - 1;
  for (uint32_t p : parts) {
    NodeId pd(p);
    if (ast.kind(pd) != NodeKind::ParamDecl) continue;
    uint32_t nameTok = ast.mainToken(pd);
    elab::Entity e = d.member(scope, el.tokSym(nameTok));
    if (e.kind != elab::Entity::Param) continue;  // the elaborator reported it
    const elab::Param& prm = d.params[e.id];
    // The header: `parameter real [range]`.
    repl_.clear();
    for (uint32_t h : parts)
      if (ast.kind(NodeId(h)) != NodeKind::ParamDecl) collect(h, scope);
    if (item) declAttributes(item);
    emitRange(headA, headB);
    repl_.clear();
    name(flatSym(scope, prm.name), nameTok);
    // An array parameter's dimensions (LRM 3.4.4), as declared: `[l:r]...` after the name.
    for (uint32_t t = nameTok + 1; t < ts.size() && ts.kind(t) == TK::LBracket;) {
      const uint32_t end = extents_.matching(t);
      copyNode(p, scope, t, end);
      t = end + 1;
    }
    // The value: the expression of the final value, read where it was written.
    uint32_t valueNode = prm.source == elab::Param::Default ? ast.lhs(pd) : prm.valueNode;
    uint32_t valueScope = prm.source == elab::Param::Default ? scope : prm.valueScope;
    if (valueNode != 0) {
      push(TK::Assign, nameTok);
      auto [a, b] = exprExtent(valueNode);
      bool drawn = false;  // a random draw (a paramset statement's $arandom, $rdist_*): the elaborator's value
      for (uint32_t t = a; t <= b && !drawn; ++t)
        drawn =
            ts.kind(t) == TK::SystemIdentifier && (el.tokText(t) == "$arandom" || el.tokText(t).starts_with("$rdist_"));
      // A defparam reached after its target (12.8.1 b) gives the value it had then: the
      // value's own parameters may be declared after the target in the flat module.
      // A paramset's or instance's value naming a parameter hierarchically (`h01_lib.tox`,
      // LRM 6.7.1:1002) is the elaborated value: the flat module has no such name.
      bool hier = false;
      if (prm.source != elab::Param::Default && prm.source != elab::Param::Defparam) {
        std::function<void(uint32_t)> scan = [&](uint32_t x) {
          if (hier || x == 0) return;
          if (ast.kind(NodeId(x)) == NodeKind::Member) {
            hier = true;
            // LRM 6.4.1: a paramset statement reaches out of its module only to local parameters.
            std::vector<elab::Elaborator::PathComp> comps;
            el.flattenPath(x, comps);
            size_t used = 0;
            ++el.quiet;
            uint32_t foundAt = kNone32;
            elab::Entity pe = el.resolvePath(valueScope, comps, used, &foundAt);
            --el.quiet;
            if (pe.kind == elab::Entity::Param && !d.params[pe.id].isLocal &&
                d.scopes[valueScope].kind == elab::ScopeKind::Module && el.psPath.count(valueScope))
              rule(x, "`" + el.pathText(valueScope, x) +
                          "` is a parameter: a paramset reads only local parameters of another module (LRM 6.4.1)");
          }
          ast.forEachChild(NodeId(x), [&](NodeId ch) { scan(ch.v); });
        };
        scan(valueNode);
      }
      if ((drawn && prm.source != elab::Param::Default) || prm.presetDefparam || hier) {
        if (prm.isReal)
          realLit(prm.real, nameTok);
        else if (prm.isString) {
          std::string text = lv::toChars(prm.value);
          std::erase(text, '\0');  // "" is one byte of zeros
          stringLit(text, nameTok);
        } else
          intLit(static_cast<int64_t>(lv::toReal(prm.value, prm.isSigned)), nameTok);
      } else {
        inParamValue_ = prm.source == elab::Param::Default || prm.source == elab::Param::Defparam;
        copyNode(valueNode, valueScope, a, b);
        inParamValue_ = false;
      }
    }
    // The range of allowed values, as written: from the first `from` or `exclude` outside brackets to the
    // end of the declaration (a `,`, a `;`, or the `)` of a parameter port list).
    const uint32_t end = extents_.operandEnd(nameTok);
    for (uint32_t t = nameTok; t <= end; ++t) {
      const TK k = ts.kind(t);
      if (TokenExtents::opens(k)) t = extents_.matching(t);
      if (k != TK::KwFrom && k != TK::KwExclude) continue;
      copyNode(p, scope, t, end);
      break;
    }
    push(TK::Semi, nameTok);
  }
}

void Flattener::topHeader(uint32_t moduleNode) {
  // `module name(p, n);`: the port names only. Ports declared in the header (ANSI style)
  // get their direction and discipline declarations in the body (netsOfScope).
  NodeId m(moduleNode);
  uint32_t nameTok = ast.mainToken(m);
  push(TK::KwModule, nameTok);
  copy(nameTok);
  ansiPorts_.clear();
  ModuleView mv{ast, m};
  if (mv.portList().valid()) {
    push(TK::LParen, nameTok);
    bool first = true;
    auto port = [&](uint32_t tok) {
      if (!first) push(TK::Comma, tok);
      first = false;
      copy(tok);
    };
    for (uint32_t p : ast.list(mv.portList())) {
      NodeId pn(p);
      switch (ast.kind(pn)) {
        case NodeKind::Ident: port(ast.mainToken(pn)); break;
        case NodeKind::EmptyArg: break;  // a null port connects nothing (LRM 6.5.1)
        case NodeKind::NamedPort:
        case NodeKind::Index:
        case NodeKind::RangeSelect:
        case NodeKind::Concat: {  // a port expression: the nets it names are ports of the flat module
          std::function<void(NodeId)> names = [&](NodeId x) {
            if (ast.kind(x) == NodeKind::Ident)
              port(ast.mainToken(x));
            else if ((ast.kind(x) == NodeKind::Index || ast.kind(x) == NodeKind::RangeSelect) &&
                     ast.kind(ast.lhsNode(x)) == NodeKind::Ident) {  // bits of a vector: with their values
              const bool part = ast.kind(x) == NodeKind::RangeSelect;
              const uint32_t base = ast.mainToken(ast.lhsNode(x)),
                             left = part ? ast.pairFirst(ast.rhs(x)).v : ast.rhs(x),
                             right = part ? ast.pairSecond(ast.rhs(x)).v : 0;
              int64_t l = 0, r = 0;
              if ((part && ts.kind(ast.mainToken(x)) != TK::Colon) || !el.constInt(top_, left, l, "a bit of a port") ||
                  (part && !el.constInt(top_, right, r, "a bit of a port"))) {
                rule(x.v, "a port expression selects bits by constants (IEEE 1364-2005 12.3.1)");
                return;
              }
              port(base);
              push(TK::LBracket, base);
              intLit(l, base);
              if (part) push(TK::Colon, base), intLit(r, base);
              push(TK::RBracket, base);
            } else if (ast.kind(x) == NodeKind::Concat)
              for (uint32_t ch : ast.list(x)) names(NodeId(ch));
            else if (ast.kind(x) == NodeKind::NamedPort && ast.lhs(x))
              names(ast.lhsNode(x));
            else if (ast.kind(x) != NodeKind::NamedPort)
              rule(x.v, "this kind of port of a top-level module is not supported yet");
          };
          names(pn);
          break;
        }
        case NodeKind::PortDecl:
          for (uint32_t x : ast.list(pn))
            if (ast.kind(NodeId(x)) == NodeKind::Ident || ast.kind(NodeId(x)) == NodeKind::Declarator) {
              port(ast.mainToken(NodeId(x)));
              elab::Entity e = d.member(top_, el.tokSym(ast.mainToken(NodeId(x))));
              if (e.kind == elab::Entity::Object) ansiPorts_.insert(e.id);
            }
          break;
        default: rule(p, "this kind of port of a top-level module is not supported yet"); break;
      }
    }
    push(TK::RParen, nameTok);
  }
  push(TK::Semi, nameTok);
}

void Flattener::walkModule(uint32_t scope, Pass pass) {
  const elab::Scope& sc = d.scopes[scope];
  ModuleView mv{ast, NodeId(sc.defNode)};
  if (pass == Pass::Nets) netsOfScope(scope);
  walkItems(scope, mv.children(), pass, scope == top_);
}

void Flattener::walkItems(uint32_t scope, std::span<const uint32_t> items, Pass pass, bool isTopScope) {
  for (uint32_t item : items) walkItem(scope, item, pass, isTopScope);
}

void Flattener::walkItem(uint32_t scope, uint32_t item, Pass pass, bool isTopScope) {
  uint32_t node = el.unwrap(item);
  NodeId n(node);
  switch (ast.kind(n)) {
    case NodeKind::ParamPortList:
      if (pass == Pass::Params)
        for (uint32_t g : ast.list(n))
          if (NodeId u(el.unwrap(g)); ast.kind(u) == NodeKind::ParamGroup) params(scope, u.v, isTopScope ? g : 0);
      return;
    case NodeKind::ParamGroup:
      if (pass == Pass::Params) params(scope, node, isTopScope ? item : 0);
      return;
    case NodeKind::PortDecl:
      if (pass == Pass::Nets && isTopScope) {
        declAttributes(item);
        copyNode(node, scope, itemStart(node), itemEnd(node));
      }
      return;
    case NodeKind::NetDecl:
      if (std::ranges::all_of(ast.list(n), [&](uint32_t ch) {
            return ast.kind(NodeId(ch)) == NodeKind::Range || oocName(ast, NodeId(ch));
          }))
        return;  // out of context: read by bindPorts
      if (pass == Pass::Nets && isTopScope) {
        // The discipline the class resolved to, when every net of the declaration has it.
        uint32_t discTok = ast.mainToken(n);
        Symbol declared = el.tokSym(discTok), resolved;
        bool same = true;
        for (uint32_t id : ast.list(n)) {
          NodeId x(id);
          if (ast.kind(x) != NodeKind::Ident && ast.kind(x) != NodeKind::Declarator) continue;
          elab::Entity e = d.member(scope, el.tokSym(ast.mainToken(x)));
          if (e.kind != elab::Entity::Object) continue;
          auto it = classDisc_.find(e.id);
          Symbol r = it != classDisc_.end() ? it->second : declared;
          if (!resolved.valid()) resolved = r;
          same = same && r == resolved;
        }
        repl_.clear();
        collect(node, scope);
        // A hierarchical nodeset written at the top replaces the net's own (raw tokens: the
        // top's names are the flat module's).
        for (uint32_t id : ast.list(n)) {
          NodeId x(id);
          if (ast.kind(x) != NodeKind::Ident && ast.kind(x) != NodeKind::Declarator) continue;
          elab::Entity e = d.member(scope, el.tokSym(ast.mainToken(x)));
          if (e.kind != elab::Entity::Object) continue;
          auto h = oocNodeset_.find(e.id);
          if (h == oocNodeset_.end() || h->second.scope != top_) continue;
          uint32_t va = firstToken(NodeId(h->second.value)), vb = lastToken(NodeId(h->second.value));
          uint32_t nameTok = ast.mainToken(x);
          if (ast.kind(x) == NodeKind::Ident) {
            replace(nameTok, nameTok, [this, nameTok, va, vb](size_t) {
              copy(nameTok);
              push(TK::Assign, nameTok);
              copy(va, vb + 1);
            });
          } else if (ast.list(x).size() >= 1) {
            NodeId v(ast.list(x).back());
            repl_.addFirst(Repl{firstToken(v), lastToken(v), 0, {}, [this, va, vb](size_t) {
                                  copy(va, vb + 1);
                                }});
          }
        }
        if (same && resolved.valid() && resolved != declared && ts.kind(discTok) != TK::KwGround) {
          repl_.addFirst(Repl{discTok, discTok, discTok, Emit{Emit::Name, resolved, 0}, nullptr});
        }
        declAttributes(item);
        emitRange(itemStart(node), itemEnd(node));
        repl_.clear();
      }
      return;
    case NodeKind::WireDecl:
      if (ts.kind(ast.mainToken(n)) == TK::KwReg) {
        if (pass == Pass::Decls) copyNode(node, scope, itemStart(node), itemEnd(node));
      } else if (pass == Pass::Nets && isTopScope) {
        copyNode(node, scope, itemStart(node), itemEnd(node));
      }
      return;
    case NodeKind::VarDecl:
    case NodeKind::BranchDecl:  // `branch (p, n) a, b;` is one item per name: the first copies the whole list
    case NodeKind::BranchArray:
      if (pass == Pass::Decls && ts.kind(ast.mainToken(n) - 1) != TK::Comma) {
        repl_.clear();
        collect(node, scope);
        for (uint32_t t = ast.mainToken(n) + 2;
             t < itemEnd(node) && ts.kind(t) == TK::Identifier && ts.kind(t - 1) == TK::Comma; t += 2)
          resolveIdent(scope, t);
        if (isTopScope && ast.kind(n) == NodeKind::VarDecl) declAttributes(item);
        emitRange(itemStart(node), itemEnd(node));
        repl_.clear();
      }
      return;
    case NodeKind::FunctionDecl:
    case NodeKind::TaskDecl:
    case NodeKind::EventDecl:
      if (pass == Pass::Decls) copyNode(node, scope, itemStart(node), itemEnd(node));
      return;
    case NodeKind::Instance: {
      if (d.udpDefs.count(el.tokSym(ast.mainToken(n)).v)) {  // a UDP instance: digital behaviour, for sema
        if (pass == Pass::Behaviour) copyNode(node, scope, itemStart(node), itemEnd(node));
        return;
      }
      uint32_t body = ast.rhs(n);
      std::vector<uint32_t> bodies;
      if (ast.kind(NodeId(body)) == NodeKind::InstanceBodies)
        for (uint32_t b : ast.list(NodeId(body))) bodies.push_back(b);
      else
        bodies.push_back(body);
      for (uint32_t b : bodies) {
        auto it = byInst_.find((uint64_t(scope) << 32) | b);
        if (it == byInst_.end()) continue;
        for (uint32_t child : it->second) {
          // The paramset's statements run after the module's behaviour: they may read the
          // module's output variables (`.gm`, LRM 6.4.1).
          auto pc = el.paramsetChain.find(child);
          if (pc != el.paramsetChain.end() && pass != Pass::Behaviour)
            for (uint32_t ps : pc->second) walkParamset(ps, pass);
          walkModule(child, pass);
          if (pc != el.paramsetChain.end() && pass == Pass::Behaviour)
            for (uint32_t ps : pc->second) walkParamset(ps, pass);
        }
      }
      return;
    }
    case NodeKind::GenerateRegion: walkItems(scope, ast.list(n), pass, isTopScope); return;
    case NodeKind::GenFor:
    case NodeKind::GenIf:
    case NodeKind::GenCase:
    case NodeKind::GenBlock: walkGenerate(scope, node, pass); return;
    case NodeKind::GenvarDecl:
      if (pass == Pass::Decls)
        for (uint32_t g : ast.list(n)) {
          Symbol gs = el.tokSym(ast.mainToken(NodeId(g)));
          if (!usedGenvars_.count({scope, gs.v})) continue;
          push(TK::KwGenvar, ast.mainToken(NodeId(g)));  // sema unrolls the analog loops it indexes (LRM 5.9.3)
          name(flatSym(scope, gs), ast.mainToken(NodeId(g)));
          push(TK::Semi, ast.mainToken(NodeId(g)));
        }
      return;
    case NodeKind::PortList:
    case NodeKind::Label:
    case NodeKind::Error:
    case NodeKind::Defparam: return;
    case NodeKind::AliasParam:  // the top's aliases name card parameters; an instance's were applied by the elaborator
      if (pass == Pass::Params && isTopScope) copyNode(node, scope, itemStart(node), itemEnd(node));
      return;
    default:  // behaviour: analog blocks, processes, and what sema reports
      if (pass == Pass::Behaviour) {
        inAnalog_ = ast.kind(n) == NodeKind::AnalogBlock;
        if (inAnalog_) origins.emplace_back(out_->size(), scope);
        copyNode(node, scope, itemStart(node), itemEnd(node));
        inAnalog_ = false;
      }
      return;
  }
}

// A paramset the elaborator selected: its parameters, its variables, and its statements
// (which compute the variables) as an analog block of the flat module.
void Flattener::walkParamset(uint32_t scope, Pass pass) {
  NodeId p(d.scopes[scope].defNode);
  std::span<const uint32_t> items = ast.list(p);
  std::vector<uint32_t> stmts;
  for (size_t i = 2; i < items.size(); ++i) {
    uint32_t n = el.unwrap(items[i]);
    NodeKind k = ast.kind(NodeId(n));
    if (k == NodeKind::ParamGroup) {
      if (pass == Pass::Params) params(scope, n);
    } else if (k == NodeKind::VarDecl) {
      if (pass == Pass::Decls) copyNode(n, scope, itemStart(n), itemEnd(n));
    } else if (k != NodeKind::Error && k != NodeKind::AliasParam) {  // an alias was applied by the elaborator
      stmts.push_back(n);
    }
  }
  if (pass != Pass::Behaviour || stmts.empty()) return;
  auto leadsTo = psModuleOf_.find(scope);
  psModule_ = leadsTo != psModuleOf_.end() ? leadsTo->second : kNone32;
  uint32_t loc = ast.mainToken(p);
  origins.emplace_back(out_->size(), psModule_ != kNone32 ? psModule_ : scope);
  push(TK::KwAnalog, loc);
  push(TK::KwBegin, loc);
  inAnalog_ = true;
  for (uint32_t n : stmts) {
    copyNode(n, scope, itemStart(n), stmtEnd(n));
  }
  inAnalog_ = false;
  psModule_ = kNone32;
  push(TK::KwEnd, loc);
}

void Flattener::walkGenArm(uint32_t scope, uint32_t arm, Pass pass) {
  if (arm == 0) return;
  uint32_t b = el.unwrap(arm);
  NodeKind k = ast.kind(NodeId(b));
  if (k == NodeKind::GenIf || k == NodeKind::GenCase) {
    // The body of a generate loop without begin/end: each iteration is a scope of its own
    // (`genblk4[0]`, IEEE 1364 12.4.3), in which the conditional is evaluated.
    if (auto loop = byDef_.find((uint64_t(scope) << 32) | b); loop != byDef_.end()) {
      for (uint32_t inner : loop->second) {
        if (pass == Pass::Nets) netsOfScope(inner);
        walkGenerate(inner, b, pass);
      }
      return;
    }
    walkGenerate(scope, b, pass);  // `else if`: evaluated in place
    return;
  }
  auto it = byDef_.find((uint64_t(scope) << 32) | b);
  if (it == byDef_.end()) return;
  for (uint32_t inner : it->second) {
    if (pass == Pass::Nets) netsOfScope(inner);
    if (k == NodeKind::GenBlock)
      walkItems(inner, ast.list(NodeId(b)), pass, false);
    else
      walkItem(inner, b, pass, false);
  }
}

void Flattener::walkGenerate(uint32_t scope, uint32_t node, Pass pass) {
  NodeId n(node);
  switch (ast.kind(n)) {
    case NodeKind::GenBlock: {
      std::span<const uint32_t> items = ast.list(n);
      bool named = !items.empty() && ast.kind(NodeId(items[0])) == NodeKind::Label;
      if (named)
        walkGenArm(scope, node, pass);
      else
        walkItems(scope, items, pass, scope == top_);
      return;
    }
    case NodeKind::GenIf:
      walkGenArm(scope, ast.pairFirst(ast.rhs(n)).v, pass);
      walkGenArm(scope, ast.pairSecond(ast.rhs(n)).v, pass);
      return;
    case NodeKind::GenCase:
      for (uint32_t it : ast.list(n)) {
        NodeId ci(it);
        if (ast.kind(ci) == NodeKind::CaseItem)
          walkGenArm(scope, ast.list(ci).back(), pass);
        else if (ast.kind(ci) == NodeKind::CaseDefault)
          walkGenArm(scope, ast.lhs(ci), pass);
      }
      return;
    case NodeKind::GenFor: {
      std::span<const uint32_t> parts = ast.list(n);
      if (parts.size() == 4) walkGenArm(scope, parts[3], pass);
      return;
    }
    default: return;
  }
}

bool Flattener::run(TokenStream& out, std::vector<TokenPatch>& patches) {
  out_ = &out;
  patches_ = &patches;
  c.netSegments.clear();
  c.flatBuses.clear();
  readDisciplines();
  for (uint32_t s = 1; s < d.scopes.size(); ++s) {
    const elab::Scope& sc = d.scopes[s];
    if (sc.parent == kNone32) continue;
    if (sc.kind == elab::ScopeKind::GenBlock) byDef_[(uint64_t(sc.parent) << 32) | sc.defNode].push_back(s);
    if (sc.kind == elab::ScopeKind::Module && sc.instNode)
      byInst_[(uint64_t(sc.parent) << 32) | sc.instNode].push_back(s);
  }
  objectsOf_ = elab::RowsByScope(d.objects, d.scopes.size());
  paramsOf_ = elab::RowsByScope(d.params, d.scopes.size());
  findPrimitives();
  findHierAccesses();
  for (const auto& [child, chain] : el.paramsetChain)
    for (uint32_t ps : chain) psModuleOf_[ps] = child;
  primitiveAttributes();
  for (uint32_t o = 0; o < d.objects.size(); ++o)
    if (d.objects[o].kind != elab::ObjKind::Net && !inRoutine(d.objects[o].scope))
      declByTok_[(uint64_t(d.objects[o].scope) << 32) | d.objects[o].declTok] = o;
  computeSystemParams();
  if (!bindPorts()) failed_ = true;  // the other rules are still checked
  generateRules();
  // A module with a parameter port list: the `parameter`s of its body are local (LRM 3.4.5).
  for (const elab::Param& prm : d.params) {
    if (prm.source != elab::Param::Named && prm.source != elab::Param::Ordered) continue;
    const elab::Scope& sc = d.scopes[prm.scope];
    if (sc.kind != elab::ScopeKind::Module) continue;
    std::span<const uint32_t> items = ast.list(NodeId(sc.defNode));
    bool header =
        !items.empty() && ast.kind(NodeId(items[0])) == NodeKind::ParamPortList && !ast.list(NodeId(items[0])).empty();
    bool inHeader = false;
    if (header)
      for (uint32_t g : ast.list(NodeId(items[0]))) inHeader = inHeader || g == prm.group;
    if (header && !inHeader)
      rule(prm.valueNode, "`" + std::string(c.strings.str(prm.name)) + "` is declared in the body of module `" +
                              std::string(c.strings.str(sc.moduleName)) +
                              "`, which has a parameter port list: it is local and cannot be overridden (LRM 3.4.5)");
  }

  // Every instance is a copy of its module's tokens: refuse a design whose flat form
  // would not fit (an instance tree that doubles at every level, a huge generate loop).
  uint64_t total = 0;
  for (const elab::Scope& sc : d.scopes)
    if (sc.kind == elab::ScopeKind::Module && sc.defNode && ast.kind(NodeId(sc.defNode)) == NodeKind::Module)
      total += lastToken(NodeId(sc.defNode)) - firstToken(NodeId(sc.defNode)) + 1;
  if (total > (uint64_t(1) << 24)) {
    sink()
        .report(DiagId::HierUnsupported, DiagSpan())
        .arg("a design of " + std::to_string(total) + " tokens once flattened (more than 16777216)");
    return false;
  }
  out.files = ts.files;
  // Natures and disciplines, as written.
  for (uint32_t child : ast.list(NodeId(0))) {
    NodeId n(el.unwrap(child));
    if (ast.kind(n) == NodeKind::NatureDecl)
      emitRange(backward(ast.mainToken(n), TK::KwNature), forward(ast.mainToken(n), TK::KwEndnature));
    else if (ast.kind(n) == NodeKind::DisciplineDecl)
      emitRange(backward(ast.mainToken(n), TK::KwDiscipline), forward(ast.mainToken(n), TK::KwEnddiscipline));
  }
  topOf_.resize(d.scopes.size());
  for (uint32_t s = 0; s < d.scopes.size(); ++s) {
    const uint32_t parent = d.scopes[s].parent;
    topOf_[s] = parent == kNone32 || parent == 0 ? s : topOf_[parent];
    scopesOf_[topOf_[s]].push_back(s);
  }
  joinTops();
  // The rows of the design's tables by the top-level module of the object they are about.
  auto byTop = [&]<class Table>(const Table& table, auto&& objectOf) {
    std::pair<std::vector<const typename Table::value_type*>, ByTop> out;
    for (const auto& row : table)
      if (const uint32_t obj = objectOf(row); obj != kNone32)
        out.second[topOf_[d.objects[obj].scope]].push_back(static_cast<uint32_t>(out.first.size())),
            out.first.push_back(&row);
    return out;
  };
  const auto [segments, segmentsOf] =
      byTop(segDisc_, [](const auto& row) { return row.second.size() < 2 ? kNone32 : row.first; });
  const auto [bitSegments, bitSegmentsOf] =
      byTop(bitDisc_, [](const auto& row) { return row.second.size() < 2 ? kNone32 : row.first.first; });
  const auto [portFlows, portFlowsOf] =
      byTop(portFlowIso_, [](const auto& row) { return row.second.obj == kNone32 ? kNone32 : row.first; });
  const auto [ties, tiesOf] = byTop(condTies_, [](const CondTie& t) { return t.local; });
  writer_.assign(d.scopes.size(), kNone32);
  const bool grounds = std::ranges::contains(ts.toks.column<TokenStream::Kind>(), TK::KwGround);
  for (uint32_t top : d.topScopes) {
    if (absorbed_.contains(top)) continue;
    if (el.spiceNames.count(std::string(c.strings.str(d.scopes[top].moduleName))))
      continue;  // a SPICE definition nobody uses
    if (uint32_t mt = ast.mainToken(NodeId(d.scopes[top].defNode)); mt > 0 && ts.kind(mt - 1) == TK::KwConnectmodule)
      continue;  // a connect module no rule inserted (7.8): no part of the design
    top_ = top;
    topPath_ = d.scopes[top].path;
    joined_.clear();
    if (auto j = joins_.find(top); j != joins_.end()) joined_ = j->second;
    writer_[top] = top;
    for (uint32_t t : joined_) writer_[t] = top;
    for (uint32_t obj : named_) netSyms_[obj] = Symbol();
    named_.clear();
    bits_.clear();
    usedBuses_.clear();
    uint32_t moduleNode = d.scopes[top].defNode;
    // A first walk of the behaviour collects the contributions for the rules across
    // instances; its tokens are thrown away, and the second walk reports nothing again.
    {
      TokenStream scratch;
      std::vector<TokenPatch> scratchPatches;
      out_ = &scratch;
      patches_ = &scratchPatches;
      sources_.clear();
      accesses_.clear();
      iso_.clear();
      tied_.clear();
      writerContributes_.clear();
      if (grounds) readGroundNets();  // flat names: top_ is the top being flattened
      recordSources_ = true;
      walkModule(top, Pass::Behaviour);
      for (uint32_t t : joined_) walkModule(t, Pass::Behaviour);
      recordSources_ = false;
      isolateBranches();
      out_ = &out;
      patches_ = &patches;
      crossInstanceRules();
    }
    topHeader(moduleNode);
    for (Pass p : {Pass::Params, Pass::Nets, Pass::Decls}) {
      walkModule(top, p);
      for (uint32_t t : joined_) walkModule(t, p);
      if (p != Pass::Nets) continue;
      for (const Iso* isolated : isoOrder_) {
        const Iso& iso = *isolated;
        if (iso.disc.valid())
          name(iso.disc, iso.loc);
        else
          name("electrical", iso.loc);
        name(iso.net, iso.loc);
        push(TK::Semi, iso.loc);
      }
      for (const auto& [at, branch] : tied_) {
        push(TK::KwBranch, branch.loc);
        push(TK::LParen, branch.loc);
        net(branch.a, branch.loc);
        if (branch.two) push(TK::Comma, branch.loc), net(branch.b, branch.loc);
        push(TK::RParen, branch.loc);
        name(branch.name, branch.loc);
        push(TK::Semi, branch.loc);
      }
      for (auto [net, loc] : groundsBelow_) {
        push(TK::KwGround, loc);
        if (auto bit = bits_.find(net.v); bit == bits_.end() || bit->second.index == kWhole) {
          name(net, loc);
        } else {  // one bit of a vector: the declaration names a vector of that bit alone
          FlatBus one;
          one.module = d.scopes[top].moduleName;
          one.name = c.strings.intern("ground(" + std::string(c.strings.str(net)) + ")");
          one.bits.push_back({bit->second.net, true, bit->second.index});
          name(one.name, loc);
          c.flatBuses.push_back(std::move(one));
        }
        push(TK::Semi, loc);
      }
    }
    quietDiags_ = true;
    walkModule(top, Pass::Behaviour);
    for (uint32_t t : joined_) walkModule(t, Pass::Behaviour);
    quietDiags_ = false;
    // `unconnected_drive (1364 19.9): an input port of an instance left unconnected, of a
    // module declared under pull0 / pull1, is held at 0 / 1 (a potential source to ground).
    for (uint32_t s : ofFlat(scopesOf_)) {
      const elab::Scope& sc = d.scopes[s];
      if (sc.kind != elab::ScopeKind::Module || sc.instNode == 0 || sc.unconnectedDrive == 0) continue;
      const std::vector<elab::PortInfo>& ports = d.modulePorts[s];
      std::vector<uint8_t> bound(ports.size(), 0);
      for (const elab::PortBinding& pb : sc.bindings)
        if (pb.port < ports.size() && pb.actual != 0) bound[pb.port] = 1;
      for (size_t k = 0; k < ports.size(); ++k) {
        uint32_t obj = ports[k].obj;
        if (bound[k] || obj == kNone32 || d.objects[obj].dir != elab::PortDir::Input || d.objects[obj].hasRange)
          continue;
        Symbol disc = declDisc(obj);
        if (auto it = classDisc_.find(obj); it != classDisc_.end()) disc = it->second;
        auto di = disc.valid() ? discs_.find(disc.v) : discs_.end();
        if (di == discs_.end() || !di->second.potentialAccess.valid()) continue;
        uint32_t loc = ast.mainToken(NodeId(sc.instNode));
        push(TK::KwAnalog, loc);
        name(di->second.potentialAccess, loc);
        push(TK::LParen, loc);
        name(netSym(obj), loc);
        push(TK::RParen, loc);
        push(TK::Contrib, loc);
        realLit(sc.unconnectedDrive == 2 ? 1.0 : 0.0, loc);
        push(TK::Semi, loc);
      }
    }
    for (uint32_t k : ofFlat(segmentsOf)) {  // the segments of each net of this top (LRM 7.2.4)
      const auto& [rep, discs] = *segments[k];
      c.netSegments.push_back(NetSegments{std::string(c.strings.str(d.scopes[top].moduleName)), netName(rep), discs});
    }
    for (uint32_t k : ofFlat(bitSegmentsOf)) {
      const auto& [bit, discs] = *bitSegments[k];
      c.netSegments.push_back(NetSegments{std::string(c.strings.str(d.scopes[top].moduleName)),
                                          netName(bit.first) + "[" + std::to_string(bit.second) + "]", discs});
    }
    for (uint32_t obj : usedBuses_) {
      const elab::Decl& o = d.objects[obj];
      if (!mine(o.scope)) continue;
      FlatBus bus{d.scopes[top].moduleName, netSym(obj), o.range.left, o.range.right, {}};
      for (int64_t k = o.range.left;; k += o.range.left >= o.range.right ? -1 : 1) {
        const Alias t = elemTarget(obj, k);
        bus.bits.push_back(FlatBus::Bit{netSym(t.obj), t.index != kWhole, t.index != kWhole ? t.index : 0});
        if (k == o.range.right) break;
      }
      c.flatBuses.push_back(std::move(bus));
    }
    for (uint32_t k : ofFlat(portFlowsOf)) {  // an instance's own copy of a port whose flow it reads
      const auto& [obj, outside] = *portFlows[k];
      Symbol disc = declDisc(obj);
      if (Symbol cd = netClassDisc(obj); cd.valid()) disc = cd;
      auto di = disc.valid() ? discs_.find(disc.v) : discs_.end();
      Symbol pot =
          di != discs_.end() && di->second.potentialAccess.valid() ? di->second.potentialAccess : c.strings.intern("V");
      uint32_t loc = ast.mainToken(NodeId(d.scopes[d.objects[obj].scope].instNode));
      push(TK::KwAnalog, loc);
      name(pot, loc);
      push(TK::LParen, loc);
      name(netSym(netTarget(outside.obj).obj), loc);
      push(TK::Comma, loc);
      name(netSym(obj), loc);
      push(TK::RParen, loc);
      push(TK::Contrib, loc);
      realLit(0.0, loc);
      push(TK::Semi, loc);
    }
    for (const Iso* isolated : isoOrder_) {
      const Iso& iso = *isolated;  // the instance's net is the net it stands for: a 0 V source
      Symbol pot = c.strings.intern("V");
      if (auto di = discs_.find(iso.disc.v); di != discs_.end() && di->second.potentialAccess.valid())
        pot = di->second.potentialAccess;
      push(TK::KwAnalog, iso.loc);
      name(pot, iso.loc);
      push(TK::LParen, iso.loc);
      name(iso.net, iso.loc);
      if (iso.replaced.valid()) {
        push(TK::Comma, iso.loc);
        netNamed(iso.replaced, iso.loc);
      }
      push(TK::RParen, iso.loc);
      push(TK::Contrib, iso.loc);
      realLit(0.0, iso.loc);
      push(TK::Semi, iso.loc);
    }
    for (uint32_t k : ofFlat(tiesOf)) {  // `$analog_node_alias` under a parameter's condition (LRM 9.20:10)
      const CondTie& t = *ties[k];
      Symbol disc = declDisc(t.local);
      if (Symbol cd = netClassDisc(t.local); cd.valid()) disc = cd;
      auto di = disc.valid() ? discs_.find(disc.v) : discs_.end();
      Symbol pot =
          di != discs_.end() && di->second.potentialAccess.valid() ? di->second.potentialAccess : c.strings.intern("V");
      uint32_t loc = ast.mainToken(NodeId(t.conds[0].cond));
      push(TK::KwAnalog, loc);
      push(TK::KwIf, loc);
      push(TK::LParen, loc);
      for (size_t k = 0; k < t.conds.size(); ++k) {
        if (k) push(TK::AndAnd, loc);
        if (!t.conds[k].then) push(TK::Bang, loc);
        push(TK::LParen, loc);
        emitExprOf(t.conds[k].cond, t.conds[k].scope);
        push(TK::RParen, loc);
      }
      push(TK::RParen, loc);
      name(pot, loc);
      push(TK::LParen, loc);
      name(netSym(netTarget(t.local).obj), loc);
      push(TK::Comma, loc);
      name(netSym(netTarget(t.target).obj), loc);
      push(TK::RParen, loc);
      push(TK::Contrib, loc);
      realLit(0.0, loc);
      push(TK::Semi, loc);
    }
    push(TK::KwEndmodule, forward(lastToken(NodeId(moduleNode)), TK::KwEndmodule));
  }
  out.toks.push(TK::Eof, ts.loc(ts.size() - 1).raw);
  return !failed_;
}

// `--dump=flat`: the flat design as source text, one item per line where the source had one.
void dumpFlat(Compilation& c) {
  std::unordered_map<uint32_t, uint32_t> patched;
  for (const TokenPatch& p : c.tokenPatches) patched[p.tok] = p.value;
  std::string line;
  int depth = 0;
  auto flush = [&] {
    if (!line.empty()) c.output += std::string(size_t(std::max(depth, 0)) * 2, ' ') + line + "\n";
    line.clear();
  };
  for (uint32_t t = 0; t + 1 < c.tokens.size(); ++t) {
    TK k = c.tokens.kind(t);
    std::string text;
    if (auto it = patched.find(t); it != patched.end()) {
      if (k == TK::Identifier) {
        std::string_view s = c.strings.str(Symbol(it->second));
        bool plain = !s.empty() && (std::isalpha(static_cast<unsigned char>(s[0])) || s[0] == '_');
        for (char ch : s) plain = plain && (std::isalnum(static_cast<unsigned char>(ch)) || ch == '_' || ch == '$');
        text = plain ? std::string(s) : "\\" + std::string(s) + " ";
      } else {
        text = formatConst(c.pool.value(InternId(it->second)), c.strings);
      }
    } else if (!info(k).spelling.empty()) {
      text = std::string(info(k).spelling);
    } else {
      text = std::string(tokenText(c.tokens, c.sm, t));
    }
    if (k == TK::KwEnd || k == TK::KwEndmodule || k == TK::KwEndnature || k == TK::KwEnddiscipline ||
        k == TK::KwEndfunction || k == TK::KwEndcase) {
      flush();
      --depth;
    }
    if (!line.empty() && k != TK::Semi && k != TK::Comma && k != TK::RParen && k != TK::RBracket &&
        line.back() != '(' && line.back() != '[')
      line += ' ';
    line += text;
    if (k == TK::Semi || k == TK::KwBegin || k == TK::KwEnd || k == TK::KwEndmodule || k == TK::KwEndnature ||
        k == TK::KwEnddiscipline || k == TK::KwEndfunction) {
      flush();
    }
    if (k == TK::KwBegin || k == TK::KwModule || k == TK::KwNature || k == TK::KwDiscipline || k == TK::KwFunction ||
        k == TK::KwCase)
      ++depth;
  }
  flush();
}

}  // namespace

bool runsDesign(const Compilation& c) {
  return (c.options.run || c.options.emit == EmitKind::Executable || c.options.codegen.testbenchDevice) &&
         c.root.valid();
}

std::unordered_set<uint32_t> designTops(const Compilation& c) {
  const Ast& ast = c.ast;
  auto text = [&](uint32_t tok) {
    return std::string(identName(tokenText(c.tokens, c.sm, tok)));
  };
  std::unordered_set<std::string> used;
  if (ast.mayHave(NodeKind::Instance) || ast.mayHave(NodeKind::Paramset))
    for (uint32_t i = 1; i < ast.size(); ++i) {
      if (ast.kind(NodeId(i)) == NodeKind::Instance)
        used.insert(text(ast.mainToken(NodeId(i))));
      else if (ast.kind(NodeId(i)) == NodeKind::Paramset && !ast.list(NodeId(i)).empty())
        used.insert(text(ast.mainToken(
            NodeId(ast.list(NodeId(i))[0]))));  // the module a paramset leads to is a device of a library, no top
    }
  std::unordered_set<uint32_t> tops;
  for (uint32_t child : ast.list(NodeId(0))) {
    NodeId n(child);
    while (ast.kind(n) == NodeKind::Attributed) n = ast.rhsNode(n);
    if (ast.kind(n) != NodeKind::Module) continue;
    if (const uint32_t t = ast.mainToken(n); t > 0 && c.tokens.kind(t - 1) == TK::KwConnectmodule)
      continue;  // placed by insertion only (7.6)
    const std::string name = text(ast.mainToken(n));
    if (!c.options.top.empty() ? name == c.options.top : !used.count(name)) tops.insert(n.v);
  }
  return tops;
}

uint32_t testbenchTop(const Compilation& c) {
  const Ast& ast = c.ast;
  const std::unordered_set<uint32_t> tops = designTops(c);
  if (tops.empty()) return 0;
  auto text = [&](uint32_t tok) {
    return std::string(identName(tokenText(c.tokens, c.sm, tok)));
  };
  std::unordered_map<std::string, uint32_t> modules;
  std::vector<uint32_t> order;  // the tops, as written
  for (uint32_t child : ast.list(NodeId(0))) {
    NodeId n(child);
    while (ast.kind(n) == NodeKind::Attributed) n = ast.rhsNode(n);
    if (ast.kind(n) != NodeKind::Module) continue;
    modules[text(ast.mainToken(n))] = n.v;
    if (tops.contains(n.v)) order.push_back(n.v);
  }
  if (order.size() == 1) return order[0];
  // Analog behaviour, its own or of what it instantiates.
  std::unordered_map<uint32_t, bool> analog;
  std::function<bool(uint32_t)> hasAnalog = [&](uint32_t module) {
    auto [it, fresh] = analog.try_emplace(module, false);
    if (!fresh) return it->second;
    bool found = false;
    std::function<void(NodeId)> look = [&](NodeId n) {
      if (found) return;
      if (ast.kind(n) == NodeKind::AnalogBlock)
        found = true;
      else if (ast.kind(n) == NodeKind::Instance) {
        auto m = modules.find(text(ast.mainToken(n)));
        found = m == modules.end() || hasAnalog(m->second);  // a paramset or a SPICE name: analog
      } else
        ast.forEachChild(n, look);
    };
    ast.forEachChild(NodeId(module), look);
    return analog[module] = found;
  };
  const auto tb = parseTestbench(c.sm.text(c.root));
  auto namesFit =
      [&](uint32_t
              module) {  // it has the nets that `bias`, `sweep` and `wave` name (one that is defined but used by a SPICE name only has not, E.2.1)
        if (!tb) return true;
        std::unordered_set<std::string> names;
        std::function<void(NodeId)> look = [&](NodeId n) {
          if (const NodeKind k = ast.kind(n);
              k == NodeKind::Ident || k == NodeKind::Declarator || k == NodeKind::PortConn)
            names.insert(text(ast.mainToken(n)));
          ast.forEachChild(n, look);
        };
        look(NodeId(module));
        auto has = [&](const std::string& n) {
          return n.empty() || n == "gnd" || (n.front() == '<' && n.back() == '>') ||
                 names.contains(n.substr(0, n.find_first_of(".["))) || names.contains(n) ||
                 modules.contains(n.substr(0, n.find('.')));
        };
        for (const auto* list : {&tb->biases, &tb->sweeps, &tb->waves})
          for (const TbBinding& b : *list)
            if (b.unknown.kind != TbUnknown::PortFlow && (!has(b.unknown.a) || !has(b.unknown.b))) return false;
        return true;
      };
  for (const bool fit : {true, false})
    for (size_t i = order.size(); i-- > 0;)
      if (hasAnalog(order[i]) && (!fit || namesFit(order[i]))) return order[i];
  return order.back();
}

bool needsFlattening(const Compilation& c) {
  if (c.language != Language::Verilog && runsDesign(c) && designTops(c).size() > 1)
    return true;  // one system of all of them (6.2.1)
  return needsFlattening(c.language, c.ast, c.tokens, c.sm, c.root.valid() ? c.sm.text(c.root) : std::string_view());
}
bool needsFlattening(Language language, const Ast& ast, const TokenStream& tokens, const SourceManager& sm,
                     std::string_view source) {
  if (language == Language::Verilog) return false;
  if (hasSpiceNetlist(source)) return true;
  for (NodeKind k : {NodeKind::Instance, NodeKind::GenerateRegion, NodeKind::GenFor, NodeKind::GenIf, NodeKind::GenCase,
                     NodeKind::GenvarDecl, NodeKind::Defparam, NodeKind::Paramset, NodeKind::ParamPortList})
    if (ast.mayHave(k)) {  // (a tree whose kinds are not known is searched)
      const std::span<const NodeKind> kinds = ast.nodes.column<Ast::Kind>();
      if (std::ranges::contains(kinds, k)) return true;
    }
  // A name of another top-level module (LRM 6.2.1): `$root.supply.vdd`, `supply.vdd`.
  if (ast.mayHave(NodeKind::Member)) {
    std::unordered_set<std::string_view> modules;
    for (uint32_t it : ast.list(NodeId(0))) {
      NodeId n(it);
      while (ast.kind(n) == NodeKind::Attributed) n = ast.rhsNode(n);
      if (ast.kind(n) == NodeKind::Module) modules.insert(tokenText(tokens, sm, ast.mainToken(n)));
    }
    if (modules.size() > 1)
      for (uint32_t i = 1; i < ast.size(); ++i)
        if (ast.kind(NodeId(i)) == NodeKind::Member && ast.lhs(NodeId(i)) &&
            ast.kind(ast.lhsNode(NodeId(i))) == NodeKind::Ident)
          if (std::string_view t = tokenText(tokens, sm, ast.mainToken(ast.lhsNode(NodeId(i))));
              t == "$root" || modules.contains(t))
            return true;
  }
  auto eachOf = [](const auto* column, size_t n, auto kind,
                   auto&& f) {  // f(index) for every row of this kind until one says true
    static_assert(sizeof(kind) == 1);
    for (const auto *p = column, *end = column + n;
         (p = static_cast<decltype(p)>(std::memchr(p, static_cast<int>(kind), static_cast<size_t>(end - p)))) !=
         nullptr;
         ++p)
      if (f(static_cast<uint32_t>(p - column))) return true;
    return false;
  };
  // `%m` in a named block: the block's name (LRM 9.4.4).
  if (ast.mayHave(NodeKind::Label) && eachOf(tokens.toks.col<TokenStream::Kind>(), tokens.size(), TK::StringLiteral,
                                             [&](uint32_t t) { return showsScope(tokenText(tokens, sm, t)); }))
    return true;
  // Ports declared in the module header.
  if (ast.mayHave(NodeKind::PortDecl) && ast.mayHave(NodeKind::PortList) &&
      eachOf(ast.nodes.col<Ast::Kind>(), ast.size(), NodeKind::PortList, [&](uint32_t i) {
        return std::ranges::any_of(ast.list(NodeId(i)),
                                   [&](uint32_t p) { return ast.kind(NodeId(p)) == NodeKind::PortDecl; });
      }))
    return true;
  // Bits of a vector in the port list (`module m(p[1:0], p[N]);`): the flat module's list has their numbers.
  if (ast.mayHave(NodeKind::PortList) && (ast.mayHave(NodeKind::Index) || ast.mayHave(NodeKind::RangeSelect)) &&
      eachOf(ast.nodes.col<Ast::Kind>(), ast.size(), NodeKind::PortList, [&](uint32_t i) {
        std::function<bool(NodeId)> bits = [&](NodeId n) {
          if (!n.valid() || !n.v) return false;
          const NodeKind k = ast.kind(n);
          if (k == NodeKind::Index || k == NodeKind::RangeSelect) return true;
          if (k == NodeKind::NamedPort) return ast.lhs(n) != 0 && bits(ast.lhsNode(n));
          return k == NodeKind::Concat &&
                 std::ranges::any_of(ast.list(n), [&](uint32_t ch) { return bits(NodeId(ch)); });
        };
        return std::ranges::any_of(ast.list(NodeId(i)), [&](uint32_t p) { return bits(NodeId(p)); });
      }))
    return true;
  // $mfactor: looked for among the system names first, of which there are few.
  bool named = eachOf(tokens.toks.col<TokenStream::Kind>(), tokens.size(), TK::SystemIdentifier,
                      [&](uint32_t t) { return tokenText(tokens, sm, t) == "$mfactor"; });
  if (!named) return false;
  for (uint32_t i = 1; i < ast.size(); ++i)
    if (ast.kind(NodeId(i)) == NodeKind::Call && tokens.kind(ast.mainToken(NodeId(i))) == TK::SystemIdentifier &&
        tokenText(tokens, sm, ast.mainToken(NodeId(i))) == "$mfactor")
      return true;
  return false;
}

namespace {
// `vamsc --run`: a value the testbench (`//! param`) or `--param` gives a parameter of the
// top module is that parameter's value at elaboration, so a generate construct or an
// instance that depends on it is the one the run sees (LRM 6.3.3: a top-level parameter
// is set by the simulator). It enters as a defparam of a module of its own.
// An executable built from a testbench (`--emit=exe`, runtime/vams_tb.cpp) runs the same
// testbench, so it is elaborated with the same values (backend-digital hook).
void addTestbenchOverrides(Compilation& c, const std::unordered_set<std::string>* only = nullptr) {
  const bool runs = runsDesign(c);  // a library has no testbench: `--param` sets the defaults of its top modules
  if (!runs && c.options.runParams.empty()) return;
  std::vector<std::pair<std::string, double>> values;
  if (auto tb = parseTestbench(c.sm.text(c.root)); runs && tb)
    for (const TbParam& p : tb->params)
      if (!p.values.empty()) values.emplace_back(p.name, p.values[0]);
  if (only && runs)  // a psweep value with a fraction decides an untyped parameter's type
    if (auto tb = parseTestbench(c.sm.text(c.root)))
      for (const TbParam& p : tb->psweeps)
        for (double v : p.values)
          if (v != std::trunc(v) && std::ranges::none_of(values, [&](const auto& pv) { return pv.first == p.name; }))
            values.emplace_back(p.name, v);
  for (const auto& pv : c.options.runParams) values.push_back(pv);
  if (only) std::erase_if(values, [&](const auto& pv) { return !only->count(pv.first); });
  if (values.empty()) return;
  const Ast& ast = c.ast;
  auto text = [&](uint32_t tok) {
    return identName(tokenText(c.tokens, c.sm, tok));
  };
  std::unordered_set<uint32_t> tops;
  if (!runs)
    tops = designTops(c);
  else if (const uint32_t top = testbenchTop(c))
    tops.insert(top);
  // The default of each parameter the testbench sets: replaced by the value (a token
  // range of the root stream -> a literal lexed from a file of its own).
  std::map<uint32_t, std::pair<uint32_t, std::string>> replace;  // first token -> (last token, text)
  std::function<void(NodeId)> scan = [&](NodeId n) {
    NodeKind k = ast.kind(n);
    if (k == NodeKind::ParamPortList)
      for (uint32_t g : ast.list(n)) scan(NodeId(g));
    if (k != NodeKind::ParamGroup || c.tokens.kind(ast.mainToken(n)) != TK::KwParameter) return;
    for (uint32_t p : ast.list(n)) {
      NodeId pd(p);
      if (ast.kind(pd) != NodeKind::ParamDecl || ast.lhs(pd) == 0) continue;
      std::string name(text(ast.mainToken(pd)));
      for (const auto& [want, v] : values)
        if (want == name) {
          // The default runs from after `=` to the `from`, `exclude`, `,` or `;` at depth 0.
          uint32_t a = ast.mainToken(pd) + 2, b = a;
          int depth = 0;
          for (; b + 1 < c.tokens.size(); ++b) {
            TK tk = c.tokens.kind(b);
            if (tk == TK::LParen || tk == TK::LBracket || tk == TK::LBrace)
              ++depth;
            else if (tk == TK::RParen || tk == TK::RBracket || tk == TK::RBrace)
              --depth;
            else if (depth == 0 && (tk == TK::Comma || tk == TK::Semi || tk == TK::KwFrom || tk == TK::KwExclude))
              break;
          }
          if (b > a) replace[a] = {b - 1, std::format("({:.17g})", v)};
        }
    }
  };
  for (uint32_t top : tops)
    for (uint32_t item : ast.list(NodeId(top))) scan(NodeId(el_unwrap(ast, item)));
  if (replace.empty()) return;
  std::string src;
  for (auto& [first, r] : replace) src += r.second + "\n";
  FileId f = c.sm.addVirtualFile("<testbench parameters>", src);
  RawTokens raw;
  lex(c.sm, f, LexOptions{}, c.diags, raw);
  PpOptions pp;
  pp.language = c.language;
  PpHost host;
  host.tokens = [&](FileId) -> const RawTokens& {
    return raw;
  };
  host.openFile = [](const std::string&) {
    return FileId();
  };
  TokenStream extra;
  preprocess(c.sm, f, pp, host, c.diags, extra);
  TokenStream joined;
  joined.files = c.tokens.files;
  uint32_t x = 0;  // next token of `extra`: the literals, in order, each `( value )`
  for (uint32_t t = 0; t < c.tokens.size(); ++t) {
    auto it = replace.find(t);
    if (it == replace.end()) {
      joined.toks.push(c.tokens.kind(t), c.tokens.loc(t).raw);
      continue;
    }
    int depth = 0;
    for (; x + 1 < extra.size(); ++x) {
      TK tk = extra.kind(x);
      joined.toks.push(tk, extra.loc(x).raw);
      if (tk == TK::LParen)
        ++depth;
      else if (tk == TK::RParen && --depth == 0) {
        ++x;
        break;
      }
    }
    t = it->second.first;
  }
  c.diags.pinSpans(DiagContext{c.sm, &c.tokens});
  c.tokens = std::move(joined);  // the marks (`timescale) index tokens: a value is short, keep them
  c.ast = Ast();
  reparse(c.tokens, c.sm, c.language, c.diags, c.ast);
}

// E.2.1: an instance of a name no module or paramset defines exactly takes the SPICE
// definition of that name in any case. Its name token is given the definition's symbol.
void resolveSpiceNames(Compilation& c, const SpiceNames& names, TokenValues& values) {
  const Ast& ast = c.ast;
  std::set<std::string> exact;
  for (uint32_t child : ast.list(NodeId(0))) {
    NodeId n(child);
    while (ast.kind(n) == NodeKind::Attributed) n = ast.rhsNode(n);
    if (ast.kind(n) == NodeKind::Module || ast.kind(n) == NodeKind::Paramset || ast.kind(n) == NodeKind::Primitive)
      exact.insert(std::string(identName(tokenText(c.tokens, c.sm, ast.mainToken(n)))));
  }
  for (uint32_t i = 1; i < ast.size(); ++i) {
    if (ast.kind(NodeId(i)) != NodeKind::Instance) continue;
    uint32_t tok = ast.mainToken(NodeId(i));
    std::string name(identName(tokenText(c.tokens, c.sm, tok)));
    std::string low = name;
    for (char& ch : low) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (auto u = names.unsupportedModels.find(low); u != names.unsupportedModels.end() && !exact.count(name)) {
      c.diags.report(DiagId::HierRule, DiagSpan::token(tok))
          .arg("`" + low + "` is a SPICE `.MODEL` of type `" + u->second +
               "`, which no primitive or module implements (LRM E.2; level 1 of the semiconductors is built in)");
      continue;
    }
    if (exact.count(name) || !names.spice.count(low) || name == low) continue;
    values.value[tok] = c.strings.intern(low).v;
  }
}

}  // namespace

// f(name, value) for every value the testbench of this run gives a parameter.
template <typename F>
static void eachBenchValue(const Compilation& c, F&& f) {
  if (auto tb = parseTestbench(c.sm.text(c.root)))
    for (const std::vector<TbParam>* list : {&tb->params, &tb->psweeps})
      for (const TbParam& p : *list)
        for (double v : p.values) f(p.name, v);
  for (const auto& [name, v] : c.options.runParams) f(name, v);
}

void collectBenchParams(Compilation& c) {
  if (c.language == Language::Verilog || !runsDesign(c)) return;
  if (c.options.runParams.empty() && c.sm.text(c.root).find("//! p") == std::string_view::npos) return;
  eachBenchValue(c, [&](const std::string& name, double) { c.benchParams.insert(name); });
}

// The parameters without a type that the testbench gives a value with a fraction: the type
// is the final value's (LRM 3.4.1), so the default's is not known to be right before.
static void realValuedParams(Compilation& c, std::unordered_set<std::string>& out) {
  std::unordered_set<std::string> fractions;
  eachBenchValue(c, [&](const std::string& name, double v) {
    if (v != std::trunc(v)) fractions.insert(name);
  });
  if (fractions.empty()) return;
  const Ast& ast = c.ast;
  for (uint32_t i = 1; i < ast.size(); ++i) {
    if (ast.kind(NodeId(i)) != NodeKind::ParamGroup) continue;
    std::span<const uint32_t> parts = ast.list(NodeId(i));
    if (std::ranges::any_of(parts, [&](uint32_t p) { return ast.kind(NodeId(p)) != NodeKind::ParamDecl; }))
      continue;  // a type, a range
    for (uint32_t p : parts)
      if (std::string name(identName(tokenText(c.tokens, c.sm, ast.mainToken(NodeId(p))))); fractions.count(name))
        out.insert(name);
  }
}

void applyTestbenchOverrides(Compilation& c) {
  if (c.language == Language::Verilog || !c.root.valid()) return;
  if (!c.options.run && c.options.emit != EmitKind::None && !c.options.runParams.empty())
    return addTestbenchOverrides(c);
  if (!c.benchParams.empty()) {
    std::unordered_set<std::string> fractions;
    realValuedParams(c, fractions);
    if (!fractions.empty()) addTestbenchOverrides(c, &fractions);
  }
  if (!c.ast.mayHave(NodeKind::Declarator)) return;
  // Only the parameters an array dimension names: the rest the run sets when it binds the
  // card, which also checks the declared ranges.
  std::unordered_set<std::string> dims;
  const Ast& ast = c.ast;
  std::function<void(NodeId)> names = [&](NodeId n) {
    if (ast.kind(n) == NodeKind::Ident)
      dims.insert(std::string(identName(tokenText(c.tokens, c.sm, ast.mainToken(n)))));
    ast.forEachChild(n, names);
  };
  for (uint32_t i = 1; i < ast.size(); ++i)
    if (ast.kind(NodeId(i)) == NodeKind::Declarator)
      for (uint32_t ch : ast.list(NodeId(i)))
        if (ast.kind(NodeId(ch)) == NodeKind::Range) names(NodeId(ch));
  if (!dims.empty()) addTestbenchOverrides(c, &dims);
}

namespace {
// The module instances, pre-order, for the VPI's object model of an analog run.
void recordInstances(Compilation& c, const elab::Design& d, const Flattener& f) {
  std::unordered_map<uint32_t, uint32_t> index;  // scope -> flatInstances index
  for (uint32_t i = 0; i < d.scopes.size(); ++i) {
    const elab::Scope& sc = d.scopes[i];
    const bool generate = sc.kind == elab::ScopeKind::GenBlock;
    if (!sc.defNode ||
        (!generate && (sc.kind != elab::ScopeKind::Module || c.ast.kind(NodeId(sc.defNode)) != NodeKind::Module)))
      continue;
    FlatInstance fi;
    fi.path = sc.path;
    fi.node = sc.defNode;
    fi.inFlat = f.inFlat(i);
    if (generate) {
      fi.generate = true, fi.unnamed = sc.unnamedGen;
      if (sc.genvarName.valid()) fi.genvar = std::string(c.strings.str(sc.genvarName)), fi.genvarValue = sc.genvarValue;
    } else {
      fi.module = std::string(c.strings.str(sc.moduleName));
    }
    for (uint32_t up = sc.parent; up != kNone32; up = d.scopes[up].parent)
      if (auto it = index.find(up); it != index.end()) {
        fi.parent = it->second;
        break;
      }
    fi.file = c.sm.fileOf(c.sm.spelling(c.tokens.loc(c.ast.firstToken(NodeId(sc.defNode))))).v;
    fi.line = c.sm.lineCol(c.tokens.loc(sc.instNode ? c.ast.firstToken(NodeId(sc.instNode))
                                                    : c.ast.firstToken(NodeId(sc.defNode))))
                  .line;
    f.recordNets(i, fi);
    index[i] = static_cast<uint32_t>(c.flatInstances.size());
    c.flatInstances.push_back(std::move(fi));
  }
  c.flatOrigins.clear();
  for (auto [token, scope] : f.origins)
    if (auto it = index.find(scope); it != index.end()) c.flatOrigins.emplace_back(token, it->second);
}
}  // namespace

// The parameters the structure of a design depends on: those in a generate construct, the
// range of an array, a bus or an instance array, the head of a genvar loop and the path of an
// `$analog_node_alias`, and those the values of
// these are computed from: through defaults, overrides, defparam, paramsets and aliases. By module and
// name (`module.name`). A card that changes one is refused; where an expression names something of
// another module, every parameter of that name counts.
void collectShapeNames(Compilation& c) {
  const Ast& ast = c.ast;
  if (std::ranges::none_of(std::array{NodeKind::Range, NodeKind::GenIf, NodeKind::GenCase, NodeKind::GenFor,
                                      NodeKind::GenvarDecl, NodeKind::Call},
                           [&](NodeKind k) { return ast.mayHave(k); }))
    return;
  const auto kinds = ast.nodes.column<Ast::Kind>();
  auto nameAt = [&](uint32_t tok) {
    return std::string(identName(tokenText(c.tokens, c.sm, tok)));
  };
  std::map<uint32_t, std::pair<uint32_t, std::string>>
      homes;  // first token -> last token, name: the modules and paramsets
  std::unordered_set<std::string> genvars;
  std::unordered_map<std::string, std::vector<std::string>> ordered;  // module -> its parameters in order
  std::unordered_multimap<std::string, std::string> declared;         // parameter -> the modules that declare it
  auto homeOf = [&](NodeId n) {
    const uint32_t tok = ast.mainToken(n);
    auto at = homes.upper_bound(tok);
    return at == homes.begin() || std::prev(at)->second.first < tok ? std::string() : std::prev(at)->second.second;
  };
  for (uint32_t i = 1; i < kinds.size(); ++i) {
    const NodeId n(i);
    if (kinds[i] == NodeKind::Module || kinds[i] == NodeKind::Paramset)
      homes[ast.mainToken(n)] = {ast.lastToken(n), nameAt(ast.mainToken(n))};
    if (kinds[i] == NodeKind::GenvarDecl)
      ast.forEachChild(n, [&](NodeId g) { genvars.insert(nameAt(ast.mainToken(g))); });
  }
  auto readParams = [&] {  // once something asks for them
    if (!declared.empty()) return;
    for (uint32_t i = 1; i < kinds.size(); ++i) {
      const NodeId n(i);
      if (kinds[i] == NodeKind::ParamDecl || kinds[i] == NodeKind::AliasParam)
        declared.emplace(nameAt(ast.mainToken(n)), homeOf(n));
      if (kinds[i] == NodeKind::ParamGroup && c.tokens.kind(ast.mainToken(n)) == TK::KwParameter)
        ast.forEachChild(n, [&](NodeId p) {
          if (ast.kind(p) == NodeKind::ParamDecl) ordered[homeOf(n)].push_back(nameAt(ast.mainToken(p)));
        });
    }
  };
  std::vector<std::string> work;
  auto shaped = [&](const std::string& home, const std::string& name) {
    if (c.shapeNames.insert(home + "." + name).second) work.push_back(home + "." + name);
  };
  auto shapedBy = [&](NodeId n) {  // `n` decides the structure, or the value of a parameter that does
    if (!n.valid()) return;
    const std::string home = homeOf(n);
    for (uint32_t t = ast.firstToken(n), last = ast.lastToken(n); t <= last; ++t) {
      if (c.tokens.kind(t) != TK::Identifier) continue;
      const std::string name = nameAt(t);
      if (t > 0 && c.tokens.kind(t - 1) == TK::Dot)
        for (auto [it, end] = (readParams(), declared).equal_range(name); it != end; ++it) shaped(it->second, name);
      else
        shaped(home, name);
    }
  };
  // What the structure reads.
  for (uint32_t i = 1; i < kinds.size(); ++i) {
    const NodeId n(i);
    switch (kinds[i]) {
      case NodeKind::Range: shapedBy(n); break;
      case NodeKind::Call:  // the net a path names (LRM 9.20)
        if (c.tokens.kind(ast.mainToken(n)) == TK::SystemIdentifier && ast.list(n).size() == 2)
          if (const std::string_view f = tokenText(c.tokens, c.sm, ast.mainToken(n));
              f == "$analog_node_alias" || f == "$analog_port_alias")
            shapedBy(NodeId(ast.list(n)[1]));
        break;
      case NodeKind::GenIf: shapedBy(NodeId(ast.lhs(n))); break;
      case NodeKind::GenCase: {
        bool selector = true;
        ast.forEachChild(n, [&](NodeId k) {
          if (std::exchange(selector, false)) return shapedBy(k);
          if (ast.kind(k) != NodeKind::CaseItem) return;
          const NodeId body = ast.list(k).empty() ? NodeId() : NodeId(ast.list(k).back());
          ast.forEachChild(k, [&](NodeId label) {
            if (label.v != body.v) shapedBy(label);
          });
        });
        break;
      }
      case NodeKind::GenFor:
      case NodeKind::For: {
        const auto parts = ast.list(n);
        if (parts.size() < 3) break;
        const uint32_t target = ast.firstToken(NodeId(parts[0]));
        if (kinds[i] == NodeKind::For && (c.tokens.kind(target) != TK::Identifier || !genvars.contains(nameAt(target))))
          break;
        for (size_t k = 0; k < 3; ++k) shapedBy(NodeId(parts[k]));
        break;
      }
      default: break;
    }
  }
  if (work.empty()) return;
  // A parameter -> the expressions it takes its value from.
  readParams();
  std::unordered_multimap<std::string, NodeId> values;
  for (uint32_t i = 1; i < kinds.size(); ++i) {
    const NodeId n(i);
    switch (kinds[i]) {
      case NodeKind::ParamDecl:
      case NodeKind::AliasParam:
        if (ast.lhs(n)) values.emplace(homeOf(n) + "." + nameAt(ast.mainToken(n)), NodeId(ast.lhs(n)));
        break;
      case NodeKind::DefparamAssign: {
        const std::string name = nameAt(ast.lastToken(NodeId(ast.lhs(n))));
        for (auto [it, end] = declared.equal_range(name); it != end; ++it)
          values.emplace(it->second + "." + name, NodeId(ast.rhs(n)));
        break;
      }
      case NodeKind::Paramset:  // `.name = value;` sets the module's (or the next paramset's) parameter
        if (ast.list(n).size() > 1)
          ast.forEachChild(NodeId(ast.list(n)[1]), [&](NodeId v) {
            if (ast.kind(v) == NodeKind::ParamAssign && ast.lhs(v))
              values.emplace(nameAt(ast.mainToken(NodeId(ast.list(n)[0]))) + "." + nameAt(ast.mainToken(v)),
                             NodeId(ast.lhs(v)));
          });
        break;
      case NodeKind::Instance: {
        const NodeId given(ast.lhs(n));
        if (!given.valid() || ast.kind(given) != NodeKind::ParamAssigns) break;
        const std::string module = nameAt(ast.mainToken(n));
        const std::vector<std::string>& names = ordered[module];
        size_t k = 0;
        ast.forEachChild(given, [&](NodeId v) {
          const bool named = ast.kind(v) == NodeKind::ParamAssign;
          const NodeId value = named ? NodeId(ast.lhs(v)) : v;
          if (value.valid() && (named || k < names.size()))
            values.emplace(module + "." + (named ? nameAt(ast.mainToken(v)) : names[k]), value);
          k += !named;
        });
        break;
      }
      default: break;
    }
  }
  while (!work.empty()) {
    const std::string name = std::move(work.back());
    work.pop_back();
    for (auto [it, end] = values.equal_range(name); it != end; ++it) shapedBy(it->second);
  }
}

void flatten(Compilation& c) {
  collectShapeNames(c);
  for (NodeKind k : {NodeKind::Instance, NodeKind::GenFor, NodeKind::GenIf, NodeKind::GenCase, NodeKind::Defparam,
                     NodeKind::Paramset})
    c.shapedByParams |= c.ast.mayHave(k) && std::ranges::contains(c.ast.nodes.column<Ast::Kind>(), k);
  for (uint32_t i = 1; i < c.ast.size() && !c.shapedByParams;
       ++i)  // a bus with bounds that are computed (sema sees those of a variable)
    if (NodeKind k = c.ast.kind(NodeId(i));
        k == NodeKind::NetDecl || k == NodeKind::PortDecl || k == NodeKind::BranchDecl || k == NodeKind::BranchArray)
      c.ast.forEachChild(NodeId(i), [&](NodeId n) {
        if (c.ast.kind(n) != NodeKind::Range) return;
        for (uint32_t t = c.ast.firstToken(n); t <= c.ast.lastToken(n); ++t)
          c.shapedByParams |= c.tokens.kind(t) == TK::Identifier;
      });
  addTestbenchOverrides(c);
  if (c.diags.hasErrors()) return;
  SpiceNames spice;
  addSpiceDefinitions(c, spice);
  if (c.diags.hasErrors()) return;
  TokenValues values;
  resolveTokens(c.tokens, c.sm, c.strings, c.pool, values);
  resolveSpiceNames(c, spice, values);
  if (c.diags.hasErrors()) return;
  std::unique_ptr<DiagSink> sinkOwner;
  TokenStream flat;
  std::vector<TokenPatch> patches;
  {
    elab::Options eo{c.options.top};
    eo.analogMath = c.language != Language::Verilog;
    eo.givenAtTop = &c.benchParams;
    // A defparam whose target was elaborated before it was reached (IEEE 1364 12.8.1 b):
    // the hierarchy is elaborated again with its value known from the start, until no such
    // defparam is new (a chain of them settles in a few rounds).
    std::unique_ptr<HierElab> elOwner;
    std::unordered_map<std::string, elab::Elaborator::PresetDefparam> presets;
    for (int round = 0;; ++round) {
      sinkOwner = std::make_unique<DiagSink>(&c.options.diag);
      elOwner = std::make_unique<HierElab>(c.ast, c.tokens, c.sm, c.strings, values, eo, *sinkOwner);
      elOwner->spiceNames = spice.spice;
      elOwner->presetDefparams = presets;
      elOwner->collectLateDefparams = round < 16;
      elOwner->collectParamsets();
      elOwner->elaborate();
      bool again = false;
      for (auto& [name, pd] : elOwner->lateDefparams)
        if (!presets.count(name)) presets[name] = pd, again = true;
      if (!again) break;
    }
    DiagSink& sink = *sinkOwner;
    HierElab& el = *elOwner;
    if (!el.built || sink.hasErrors()) {
      for (const Diagnostic& dg : sink.all())
        if (dg.severity >= Severity::Error) c.diags.append({dg});
      return;
    }
    Flattener f(c, el, sink);
    const bool flattened = f.run(flat, patches);
    for (const Diagnostic& dg : sink.all())  // a warning: the options decide
      if (dg.id == DiagId::ContributionNet || dg.id == DiagId::DigWarning) c.diags.append({dg}, true);
    if (c.diags.hasErrors()) return;
    if (!flattened || sink.hasErrors()) {
      for (const Diagnostic& dg : sink.all())
        if (dg.severity >= Severity::Error) c.diags.append({dg});
      return;
    }
    // VPI hook: the instances, for the VPI's object model of an analog run.
    c.flatInstances.clear();
    if (c.options.vpiAccess) recordInstances(c, el.design, f);
  }
  c.diags.pinSpans(DiagContext{c.sm, &c.tokens});
  if (c.options.vpiAccess) {  // the VPI's object model reads the design as written (src/vpi/analog_host.cpp)
    c.sourceTokens = std::make_shared<TokenStream>(std::move(c.tokens));
    c.sourceAst = std::make_shared<Ast>(std::move(c.ast));
  }
  c.tokens = std::move(flat);
  c.tokenPatches = std::move(patches);
  if (c.options.dump == "flat") dumpFlat(c);
  c.ast = Ast();
  reparse(c.tokens, c.sm, c.language, c.diags, c.ast);
}

void applyTokenPatches(const std::vector<TokenPatch>& patches, TokenValues& values) {
  for (const TokenPatch& p : patches)
    if (p.tok < values.value.size()) values.value[p.tok] = p.value;
}

}  // namespace vams::hier
