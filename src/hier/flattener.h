// Flattening an analog hierarchy into one module per top-level instance (hier/flatten.h): the class that
// writes the flat modules. Private to src/hier/. Read run() in flatten.cpp first; the members are defined by subject:
//   flatten.cpp         the order of the work, and what a flat module has besides its instances' items
//   nets.cpp            which flat net each net and port is, and its discipline
//   node_alias.cpp      $analog_node_alias, and top-level modules that name each other
//   declarations.cpp    the walk over the hierarchy: parameters, nets, variables, behaviour
//   rewrite.cpp         what the names in a copied item become
//   branches.cpp        access functions, contributions, and branches that several instances have in common
//   system_values.cpp   $mfactor, $xposition, ..., $simprobe, $port_connected
//   generate_rules.cpp  the rules of LRM 6.3 and 6.6 that hold for constructs that are not selected too
#pragma once
#include <algorithm>
#include <array>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "disciplines.h"
#include "flat_writer.h"
#include "hier_elab.h"
#include "token_extent.h"
#include "vams/ast/ast_views.h"
#include "vams/diag/render.h"

namespace vams::hier {

class Flattener : FlatWriter {
 public:
  Flattener(Compilation& comp, HierElab& elaborator, DiagSink& sink)
      : FlatWriter(comp, elaborator.ts), el(elaborator), ast(elaborator.ast), d(elaborator.design), diags(sink) {}

  bool run(TokenStream& out, std::vector<TokenPatch>& patches);

  // For the VPI: which scope each analog block of the flat module is of, by its first token; whether a scope is in
  // the flat module written last; the nets of a module instance or generate block.
  std::vector<std::pair<uint32_t, uint32_t>> origins;
  bool inFlat(uint32_t scope) const { return mine(scope); }
  void recordNets(uint32_t scope, FlatInstance& fi) const;

 private:
  HierElab& el;
  const Ast& ast;
  elab::Design& d;
  DiagSink& diags;
  TokenExtents extents_{ast, ts};
  DisciplineTable disciplines_;
  bool inSource(TK kind) const { return std::ranges::contains(ts.toks.column<TokenStream::Kind>(), kind); }
  // Asked for every top module, so read once: whether the source has any `ground` or system name at all.
  const bool groundsInSource_ = inSource(TK::KwGround), systemNamesInSource_ = inSource(TK::SystemIdentifier);

  // What a hierarchical name names in a scope, without a message: the entity, the scope it was found in, the
  // components of the name and how many of them led to it (the rest are selects); of a simple name none and 0.
  struct Resolved {
    elab::Entity entity;
    uint32_t found = kNone32;
    std::vector<elab::Elaborator::PathComp> comps;
    size_t used = 0;
    bool whole() const { return used == comps.size(); }
  };
  Resolved resolveQuietly(uint32_t node, uint32_t scope);

  std::span<const uint32_t> scopeItems(uint32_t scope) const;  // of a module or a generate block, as written
  static std::string textOf(const LogicVec& characters) {      // a string of the elaborator: "" is one byte of zeros
    std::string text = lv::toChars(characters);
    std::erase(text, '\0');
    return text;
  }
  uint32_t firstToken(NodeId n) const { return extents_.subtree(n.v).first; }
  uint32_t lastToken(NodeId n) const { return extents_.subtree(n.v).last; }

  // ---- the flat module being written (flatten.cpp) ----
  uint32_t top_ = 0;
  std::string topPath_;
  std::vector<uint32_t> joined_;  // the other top-level modules that belong to its flat module (joinTops)
  std::vector<uint32_t> topOf_;   // per scope: the top-level module it is below
  std::vector<uint32_t> writer_;  // per top-level module: the top whose flat module holds it, last of all
  bool mine(uint32_t scope) const { return writer_[topOf_[scope]] == top_; }
  // What each top-level module has of something (ascending numbers), and what the flat module being written has of it.
  using ByTop = std::unordered_map<uint32_t, std::vector<uint32_t>>;
  std::vector<uint32_t> ofFlat(const ByTop& by) const;
  ByTop scopesOf_;
  void indexHierarchy();
  bool fits();
  void copyNaturesAndDisciplines();
  bool hasFlatModule(uint32_t top) const;
  void writeTop(uint32_t top);
  elab::RowsByScope objectsOf_, paramsOf_;

  // ---- messages ----
  bool failed_ = false;
  bool quietDiags_ = false;  // the second walk of the behaviour: its diagnostics were reported by the first
  DiagSink scratch_;
  DiagSink& sink() { return quietDiags_ ? scratch_ : diags; }
  void rule(uint32_t node, std::string msg) {
    sink().report(DiagId::HierRule, el.span(node)).arg(std::move(msg));
    failed_ = true;
  }

  // ---- names and nets (nets.cpp) ----
  std::string_view relPath(uint32_t scope) const;
  Symbol flatSym(uint32_t scope, Symbol s) const;
  std::string instanceName(uint32_t scope) const {  // for messages and names: the top by its own
    const std::string_view path = relPath(scope);
    return std::string(path.empty() ? c.strings.str(d.scopes[scope].name) : path);
  }
  std::string flatName(uint32_t scope, Symbol s) const { return std::string(c.strings.str(flatSym(scope, s))); }
  bool inRoutine(uint32_t scope) const {
    elab::ScopeKind k = d.scopes[scope].kind;
    return k == elab::ScopeKind::Function || k == elab::ScopeKind::Task;
  }
  // Port binding: a child's port net is the net its parent connects to it.
  struct Alias {
    uint32_t obj = kNone32;  // kNone32: the object is a net of its own
    int64_t index = kWhole;  // an element of a vector net (declared index), or kWhole for all of it
    auto operator<=>(const Alias&) const = default;
  };
  std::vector<Alias> alias_;  // per object
  // vector port -> per bit (offset from the LSB) the net bit it is
  std::unordered_map<uint32_t, std::vector<Alias>> elems_;
  Alias netTarget(uint32_t obj) const { return elemTarget(obj, kWhole); }
  Alias elemTarget(uint32_t obj, int64_t index) const;
  bool connectedBits(const elab::Scope& sc, uint32_t actual, size_t width, std::vector<Alias>& out, std::string& why,
                     bool variable = false);  // `variable`: one will do for a net
  bool actualBits(uint32_t scope, uint32_t node, std::vector<Alias>& out, std::string& why, bool variable = false);
  void joinBit(const Alias& in, const Alias& out);
  Alias outside(const Alias& in) const;  // the net that a port has given it; itself: none
  // Nets outside that several ports join to one net inside (IEEE 1364-2005 12.3.3: `module same_port (.a(i), .b(i))`) are one net; two
  // of the flat module's own, whose declarations it has as they are written, a 0 V source makes one.
  std::vector<std::pair<Alias, Alias>> sameNet_, netTies_;
  void noteSameNets(uint32_t scope, const elab::PortInfo& port, std::map<Alias, Alias>& seen);
  void joinSameNets();
  bool ownBits(uint32_t obj) const;
  std::pair<uint32_t, uint32_t> sharedBy_{kNone32, kNone32};  // connectedBits: the array: its parent, its syntax node
  std::unordered_map<uint32_t, std::vector<Alias>> shared_;   // ... connection -> its bits
  bool bindPorts();
  bool bindPortExpression(uint32_t child, const elab::PortInfo& port, uint32_t actual);
  bool bindBits(const elab::Scope& sc, const elab::PortInfo& port, uint32_t actual);
  bool bindNet(const elab::Scope& sc, const elab::PortInfo& port, uint32_t actual);
  void takeBits(uint32_t port, const std::vector<Alias>& bits);
  bool refuseActual(const elab::Scope& sc, const elab::PortInfo& port, uint32_t actual, const std::string& why);
  bool portDisciplines(const elab::Scope& sc, const elab::PortInfo& port, uint32_t inner, uint32_t outer,
                       uint32_t actual);
  // Ports of an instance that reads its own port flow `I(<p>)` inside (LRM 5.4.3): such a
  // port is a net of its own, joined to the net outside (the value) by a 0 V source.
  std::unordered_map<uint32_t, Alias> portFlowIso_;
  void findPortFlowReads();
  uint32_t branchPortOf(uint32_t hierCall, uint32_t scope);
  // The flat name of a net, and of one bit of it.
  Symbol netSym(uint32_t obj) const;
  Symbol bitSym(const Alias& t) const;
  std::string netName(uint32_t obj) const { return std::string(c.strings.str(netSym(obj))); }
  NetRef netRef(const Alias& t) const { return NetRef{netSym(t.obj), t.index}; }
  Symbol paramSym(uint32_t param) const;
  Symbol flatSymAt(size_t at, uint32_t scope, Symbol name) const;
  mutable std::vector<Symbol> flatSyms_;               // per object, then per parameter: its flat name under topPath_
  mutable std::vector<uint32_t> named_;                // those that were asked for
  mutable std::unordered_map<uint32_t, NetRef> bits_;  // what bitSym() made a name for
  mutable std::string scratchName_;
  // vector ports named as such in this flat module although their bits are different nets
  std::set<uint32_t> usedBuses_;

  // ---- disciplines of nets (nets.cpp) ----
  Symbol netClassDisc(uint32_t obj) const;
  Symbol declDisc(uint32_t obj) const;
  void classDisciplines();
  void segmentDisciplines();
  std::unordered_map<uint32_t, Symbol> classDisc_;  // representative net -> discipline of the class
  // The disciplines of the segments of a net, and of those on one bit of a vector net (LRM 7.2.4).
  std::unordered_map<uint32_t, std::vector<Symbol>> segDisc_;
  std::map<std::pair<uint32_t, int64_t>, std::vector<Symbol>> bitDisc_;
  // Out-of-context declarations (LRM 3.10, F.2): `electrical inst.net;` in a parent gives
  // the instance's net that discipline, over the one the net declares.
  std::unordered_map<uint32_t, Symbol> oocDisc_;  // object -> discipline
  std::unordered_set<uint32_t> oocNets_;          // the flat nets of these objects
  bool oocClass(uint32_t obj) const { return oocDisc_.contains(obj) || oocNets_.contains(netTarget(obj).obj); }
  // Hierarchical nodesets (LRM 3.6.3.2, F.2.1): `electrical inst.net = v;`. The one written
  // highest in the hierarchy wins over the others and over the net's own nodeset.
  struct OocNodeset {
    uint32_t obj, value, scope;
  };
  std::vector<OocNodeset> oocNodesetDecls_;
  std::unordered_map<uint32_t, OocNodeset> oocNodeset_;  // class representative -> the winning one
  uint32_t scopeDepth(uint32_t s) const;
  void resolveOocNodesets();
  void readOutOfContext();
  static bool oocName(const Ast& a, NodeId x) {
    if (a.kind(x) == NodeKind::Member) return true;
    return a.kind(x) == NodeKind::Declarator && a.list(x).size() == 2 &&
           a.kind(NodeId(a.list(x)[0])) == NodeKind::Member;
  }
  // Declared ground nets (LRM 3.6.4): a branch to one is the branch to the reference.
  std::unordered_set<uint32_t> groundNets_;                // flat names of ground nets
  std::unordered_set<uint32_t> groundObjs_;                // the declarations that say `ground`
  std::vector<std::pair<Symbol, uint32_t>> groundsBelow_;  // those a scope below the top declares, and where
  void readGroundNets();
  // SPICE primitives (LRM E.3.2).
  std::vector<uint8_t> primitive_;                     // per scope: an instance of a SPICE primitive
  std::unordered_map<uint32_t, Symbol> primAttr_;      // primitive instance scope -> its port_discipline attribute
  std::unordered_map<uint32_t, Symbol> primPortAttr_;  // its port -> the attribute on the port's connection
  bool isPrimitive(uint32_t scope) const { return primitive_[scope] != 0; }
  void findPrimitives();
  void primitiveAttributes();

  // ---- node aliases and joined top-level modules (node_alias.cpp) ----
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
  std::unordered_set<uint32_t> connected_;                   // nets that a port of an instance is connected to
  std::unordered_set<uint32_t> aliasNets_;                   // the first arguments of the alias calls ...
  std::vector<std::pair<uint32_t, uint32_t>> aliasTargets_;  // ... and what they reach, with the argument that says so
  std::unordered_map<uint32_t, std::vector<uint32_t>> joins_;  // top -> the tops its hierarchy names
  std::unordered_set<uint32_t> absorbed_;                      // the tops that another one's flat module holds
  bool readsName(uint32_t node) const;
  void aliasCallsIn(uint32_t scope, uint32_t node, std::vector<std::pair<uint32_t, Alias>>& joins);
  void aliasCall(uint32_t scope, uint32_t call, std::vector<std::pair<uint32_t, Alias>>& joins);
  std::optional<std::string> aliasPath(uint32_t scope, uint32_t node);
  std::optional<Alias> nodeNamed(uint32_t scope, std::string_view path) const;
  void resolveAliases();
  void joinTops();
  void joinDesign();

  // ---- the walk over the hierarchy (declarations.cpp) ----
  enum class Pass { Params, Nets, Decls, Behaviour };
  void walkFlat(Pass pass);
  // (parent scope, syntax node) -> generate blocks, instances
  std::unordered_map<uint64_t, std::vector<uint32_t>> byDef_, byInst_;
  std::unordered_map<uint32_t, uint32_t> psModuleOf_;  // paramset scope -> the module instance it leads to
  std::unordered_set<uint32_t> ansiPorts_;             // ports of the top declared in its header
  void walkModule(uint32_t scope, Pass pass);
  void walkItems(uint32_t scope, std::span<const uint32_t> items, Pass pass, bool isTopScope);
  void walkItem(uint32_t scope, uint32_t item, Pass pass, bool isTopScope);
  void walkNetDecl(uint32_t scope, uint32_t item, Pass pass, bool isTopScope);
  void walkInstance(uint32_t scope, uint32_t node, Pass pass);
  void walkGenerate(uint32_t scope, uint32_t node, Pass pass);
  void walkGenArm(uint32_t scope, uint32_t arm, Pass pass);
  void walkParamset(uint32_t scope, Pass pass);
  void declAttributes(uint32_t item);
  void params(uint32_t scope, uint32_t group, uint32_t item = 0);
  void netDecl(uint32_t obj, uint32_t locTok);
  void netsOfScope(uint32_t scope);
  void topHeader(uint32_t moduleNode);

  // ---- names in a copied item (rewrite.cpp) ----
  bool inAnalog_ = false;                // copying analog behaviour: nets need a discipline of their own
  bool inParamValue_ = false;            // copying a parameter's default: no hierarchical names
  uint32_t psModule_ = kNone32;          // walking a paramset's statements: the module instance (`.name`)
  std::multiset<uint32_t> liveGenvars_;  // genvars that index an analog `for` being collected
  std::set<std::pair<uint32_t, uint32_t>> usedGenvars_;  // (scope, genvar) read by analog behaviour
  std::string blockPath_;  // `.a.b`: the named blocks around the statement being collected
  bool declaresVariable(uint32_t scope, uint32_t tok) const;
  Emit entityEmitter(elab::Entity e, uint32_t found, Symbol orig);
  bool inFunction(uint32_t scope) const;
  void resolveIdent(uint32_t scope, uint32_t tok);
  void collect(uint32_t node, uint32_t scope);
  void collectFormat(uint32_t node, uint32_t scope);
  void collectFor(uint32_t node, uint32_t scope);
  void collectBlock(uint32_t node, uint32_t scope);
  void collectVariables(uint32_t node, uint32_t scope);
  void collectCall(uint32_t node, uint32_t scope);
  void collectMember(uint32_t node, uint32_t scope);
  void collectIndex(uint32_t node, uint32_t scope);
  void collectName(uint32_t node, uint32_t scope);
  void collectPortBranch(uint32_t node, uint32_t scope);
  bool ownPortFlow(uint32_t port, uint32_t first, uint32_t last);
  bool pathRules(uint32_t node, uint32_t scope, const std::vector<elab::Elaborator::PathComp>& comps, elab::Entity e);
  void copyNode(uint32_t node, uint32_t scope, uint32_t a, uint32_t b);
  void emitExprOf(uint32_t node, uint32_t scope);
  // Whether a net may be used in analog behaviour, or contributed to.
  void checkBehaviouralNet(elab::Entity e, uint32_t tok);
  bool disciplineFromBelow(uint32_t obj);
  void giveUpward(uint32_t at, uint32_t segment);
  void contributedNet(uint32_t obj, uint32_t tok, uint32_t branchTok = kNone32);
  std::vector<uint8_t> fromBelow_;  // per object, made when first asked for
  std::unordered_set<uint32_t> reportedNoDisc_, reportedContribution_;

  // ---- branches (branches.cpp) ----
  bool isPotentialName(uint32_t tok) const {  // an access function, or the generic `potential` and `flow` (LRM 5.4.1)
    const TK k = ts.kind(tok);
    return k == TK::KwPotential || (k == TK::Identifier && disciplines_.potentialAccess(el.tokSym(tok)));
  }
  bool isFlowName(uint32_t tok) const {
    const TK k = ts.kind(tok);
    return k == TK::KwFlow || (k == TK::Identifier && disciplines_.flowAccess(el.tokSym(tok)));
  }
  bool isFlowAccess(uint32_t node) const {
    NodeId n(node);
    return ast.kind(n) == NodeKind::Call && isFlowName(ast.mainToken(n));
  }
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
  std::vector<Access> accesses_;
  std::set<std::pair<uint32_t, uint64_t>> writerContributes_;  // (instance, pairKey)
  struct AccessRepl {                                          // an access function and the flat nets of its call
    uint32_t callee;
    Symbol access;
    NetRef a, b;  // (a tied branch: its name)
    bool two, minus;
  };
  std::vector<AccessRepl> accessCalls_;  // of the item being copied (a callback holds an index: no allocation)
  // The net of its own through which an instance reaches a pair of nets that others use too (isolateBranches).
  struct Iso {
    Symbol net, replaced;  // the instance's own net, and the net of the pair it stands for (invalid: ground)
    Symbol disc;
    uint32_t loc;
  };
  std::map<std::pair<uint32_t, uint64_t>, Iso> iso_;  // by (instance, pairKey)
  std::vector<const Iso*> isoOrder_;                  // ... in order of the instance and the names of the nets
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
  std::set<std::pair<uint32_t, std::array<Alias, 2>>> writerTies_;        // as writerContributes_, to a tied branch
  std::pair<Symbol, Symbol> pairOf(Symbol a, Symbol b) const;
  static uint64_t keyOf(std::pair<Symbol, Symbol> p) { return (uint64_t(p.first.v) << 32) | p.second.v; }
  uint64_t pairKey(Symbol a, Symbol b) const { return keyOf(pairOf(a, b)); }
  void findHierAccesses();
  void contribution(uint32_t node, uint32_t scope);
  bool collectTarget(uint32_t target, uint32_t scope);
  void recordPlain(uint32_t target, uint32_t scope, Source src);
  std::string branchName(std::string_view path, Symbol a, Symbol b) const;
  struct AccessNets {  // the one or two nets of an access function's call
    std::span<const uint32_t> nodes;
    std::array<Alias, 2> written, target;  // as the module names them; the net or bit each is
    std::array<NetRef, 2> refs;            // ... in the flat module
    std::array<Symbol, 2> flat;            // ... as one name each
    bool two = false;
    bool hier = false, instanceNamed = false;  // a net is named hierarchically; `inst.branch(a, b)` names the instance
    uint32_t owner = 0;                        // the instance that is named, else the one that is written in
    uint32_t hierTarget = kNone32;             // the instance the first net named hierarchically belongs to
  };
  enum class AccessKind { Nets, Other, Refused };  // Other: a named branch, a run-time index, ...: sema's
  AccessKind accessNets(uint32_t node, uint32_t scope, bool contribution, AccessNets& out);
  struct InstanceBranch {
    uint32_t scope;
    std::span<const uint32_t> nets;
  };
  std::optional<InstanceBranch> instanceBranch(uint32_t argument, uint32_t scope);
  void contributedTerminals(const elab::Branch& br, uint32_t branchTok);
  bool checkAccessFunction(uint32_t callee, uint32_t net);
  bool tiedTerminals(const AccessNets& n, bool needsBranch) const;
  const TiedBranch& tiedBranch(uint32_t owner, AccessNets n, bool& reversed);
  std::string spelledBranch(const AccessNets& n, uint32_t writer) const;
  Symbol flatAccessFunction(uint32_t callee, uint32_t obj, uint32_t scope) const;
  void writeAccess(const AccessRepl& r);
  bool accessCall(uint32_t node, uint32_t scope, Source* src);
  void isolateBranches();
  void crossInstanceRules();

  // ---- what a flat module has besides its instances' items (flatten.cpp) ----
  // The rows of a table about nets by the top-level module they belong to.
  template <class Row>
  struct RowsByTop {
    std::vector<const Row*> row;
    ByTop byTop;
  };
  RowsByTop<decltype(segDisc_)::value_type> segments_;
  RowsByTop<decltype(bitDisc_)::value_type> bitSegments_;
  RowsByTop<decltype(portFlowIso_)::value_type> portFlows_;
  RowsByTop<CondTie> ties_;
  void groupByTop();
  bool studyBranches(TokenStream& behaviour, std::vector<TokenPatch>& behaviourPatches);
  void addedDeclarations();
  Symbol potentialAccessOf(uint32_t obj) const;
  void potentialSource(Symbol access, NetRef a, NetRef b, double volts, uint32_t loc);
  void contributePotential(Symbol access, NetRef a, NetRef b, double volts, uint32_t loc);
  void driveUnconnectedPorts();
  void tieAddedNets();
  void tellSegmentsAndBuses();

  // ---- $mfactor and the other values the hierarchy gives (system_values.cpp) ----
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
  std::vector<GeoSet> sys_;           // per module or paramset scope
  static GeoSet identityGeo();
  void computeSystemParams();
  const Geo* geoOf(uint32_t scope, int which) const;
  const Geo* mOf(uint32_t scope) const;
  void emitGeo(const Geo& g, int which, uint32_t loc);
  bool systemCall(uint32_t node, uint32_t scope);
  std::optional<int64_t> paramGiven(uint32_t arg, uint32_t scope) const;
  std::optional<int64_t> portConnected(uint32_t arg, uint32_t scope) const;
  std::optional<std::string> simparamText(uint32_t arg, uint32_t scope) const;
  bool simprobe(uint32_t node, uint32_t scope);
  void simprobeAtRunTime(uint32_t node, uint32_t scope, const std::string& inst, const std::string& what);
  std::optional<std::string> siblingItem(uint32_t parent, const std::string& inst, const std::string& what);
  std::optional<bool> paramsetVariable(uint32_t paramset, std::string_view name) const;

  // ---- rules of constructs that are not selected too (generate_rules.cpp) ----
  void generateRules();
  void bodyParameterRules();
  void generateItems(std::span<const uint32_t> items, bool inRegion, std::unordered_map<uint32_t, uint32_t>& labels);
};

}  // namespace vams::hier
