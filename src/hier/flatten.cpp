// Flattening an analog hierarchy into one module per top-level instance (hier/flatten.h): the order of the
// work. Start with flatten() at the end, then Flattener::run().
#include "vams/hier/flatten.h"

#include <memory>
#include <utility>

#include "flattener.h"
#include "source_facts.h"
#include "spice.h"
#include "vams/sema/sema.h"

namespace vams::hier {

bool Flattener::run(TokenStream& out, std::vector<TokenPatch>& patches) {
  out_ = &out;
  patches_ = &patches;
  c.netSegments.clear();
  c.flatBuses.clear();
  disciplines_.read(el);
  indexHierarchy();
  findPrimitives();
  findHierAccesses();
  primitiveAttributes();
  computeSystemParams();
  if (!bindPorts()) failed_ = true;  // the other rules are still checked
  generateRules();
  bodyParameterRules();
  if (!fits()) return false;
  out.files = ts.files;
  copyNaturesAndDisciplines();
  joinTops();
  groupByTop();
  writer_.assign(d.scopes.size(), kNone32);
  for (uint32_t top : d.topScopes)
    if (hasFlatModule(top)) writeTop(top);
  out.toks.push(TK::Eof, ts.loc(ts.size() - 1).raw);
  return !failed_;
}

void Flattener::indexHierarchy() {
  topOf_.resize(d.scopes.size());
  for (uint32_t s = 0; s < d.scopes.size(); ++s) {
    const elab::Scope& sc = d.scopes[s];
    topOf_[s] = sc.parent == kNone32 || sc.parent == 0 ? s : topOf_[sc.parent];
    scopesOf_[topOf_[s]].push_back(s);
    if (sc.parent == kNone32) continue;
    if (sc.kind == elab::ScopeKind::GenBlock) byDef_[(uint64_t(sc.parent) << 32) | sc.defNode].push_back(s);
    if (sc.kind == elab::ScopeKind::Module && sc.instNode)
      byInst_[(uint64_t(sc.parent) << 32) | sc.instNode].push_back(s);
  }
  objectsOf_ = elab::RowsByScope(d.objects, d.scopes.size());
  paramsOf_ = elab::RowsByScope(d.params, d.scopes.size());
  for (const auto& [child, chain] : el.paramsetChain)
    for (uint32_t ps : chain) psModuleOf_[ps] = child;
}

// Every instance is a copy of its module's tokens: refuse a design whose flat form
// would not fit (an instance tree that doubles at every level, a huge generate loop).
bool Flattener::fits() {
  constexpr uint64_t kMostTokens = uint64_t(1) << 24;
  uint64_t total = 0;
  for (const elab::Scope& sc : d.scopes)
    if ((sc.kind == elab::ScopeKind::Module && sc.defNode && ast.kind(NodeId(sc.defNode)) == NodeKind::Module) ||
        (sc.kind == elab::ScopeKind::GenBlock && sc.defNode))
      total += lastToken(NodeId(sc.defNode)) - firstToken(NodeId(sc.defNode)) + 1;
  if (total <= kMostTokens) return true;
  sink()
      .report(DiagId::HierUnsupported, DiagSpan())
      .arg("a design of " + std::to_string(total) + " tokens once flattened (more than " + std::to_string(kMostTokens) +
           ")");
  return false;
}

void Flattener::copyNaturesAndDisciplines() {
  for (uint32_t child : ast.list(NodeId(0))) {
    const NodeId n(el.unwrap(child));
    const uint32_t tok = ast.mainToken(n);
    if (ast.kind(n) == NodeKind::NatureDecl)
      emitRange(extents_.backward(tok, TK::KwNature), extents_.forward(tok, TK::KwEndnature));
    else if (ast.kind(n) == NodeKind::DisciplineDecl)
      emitRange(extents_.backward(tok, TK::KwDiscipline), extents_.forward(tok, TK::KwEnddiscipline));
  }
}

std::vector<uint32_t> Flattener::ofFlat(const ByTop& by) const {
  std::vector<uint32_t> all;
  auto take = [&](uint32_t top) {
    if (auto at = by.find(top); at != by.end()) all.insert(all.end(), at->second.begin(), at->second.end());
  };
  take(top_);
  for (uint32_t t : joined_) take(t);
  if (!joined_.empty()) std::ranges::sort(all);
  return all;
}

void Flattener::groupByTop() {
  auto group = [&](const auto& table, auto& rows, auto&& objectOf) {
    for (const auto& row : table) {
      const uint32_t obj = objectOf(row);
      if (obj == kNone32) continue;
      rows.byTop[topOf_[d.objects[obj].scope]].push_back(static_cast<uint32_t>(rows.row.size()));
      rows.row.push_back(&row);
    }
  };
  group(segDisc_, segments_, [](const auto& row) { return row.second.size() < 2 ? kNone32 : row.first; });
  group(bitDisc_, bitSegments_, [](const auto& row) { return row.second.size() < 2 ? kNone32 : row.first.first; });
  group(portFlowIso_, portFlows_, [](const auto& row) { return row.second.obj == kNone32 ? kNone32 : row.first; });
  group(condTies_, ties_, [](const CondTie& t) { return t.local; });
}

bool Flattener::hasFlatModule(uint32_t top) const {
  if (absorbed_.contains(top)) return false;
  // a SPICE definition nobody uses
  if (el.spiceNames.count(std::string(c.strings.str(d.scopes[top].moduleName)))) return false;
  const uint32_t name = ast.mainToken(NodeId(d.scopes[top].defNode));
  // one that no rule inserted (7.8) is no part of the design
  return name == 0 || ts.kind(name - 1) != TK::KwConnectmodule;
}

void Flattener::walkFlat(Pass pass) {
  walkModule(top_, pass);
  for (uint32_t t : joined_) walkModule(t, pass);
}

void Flattener::writeTop(uint32_t top) {
  top_ = top;
  topPath_ = d.scopes[top].path;
  joined_.clear();
  if (auto j = joins_.find(top); j != joins_.end()) joined_ = j->second;
  writer_[top] = top;
  for (uint32_t t : joined_) writer_[t] = top;
  for (uint32_t at : named_) flatSyms_[at] = Symbol();
  named_.clear();
  bits_.clear();
  usedBuses_.clear();
  const size_t studied = origins.size();

  TokenStream behaviour;
  std::vector<TokenPatch> behaviourPatches;
  const bool asStudied = studyBranches(behaviour, behaviourPatches);
  const uint32_t moduleNode = d.scopes[top].defNode;
  topHeader(moduleNode);
  walkFlat(Pass::Params);
  walkFlat(Pass::Nets);
  addedDeclarations();
  walkFlat(Pass::Decls);
  if (asStudied) {
    for (size_t i = studied; i < origins.size(); ++i) origins[i].first += out_->size();
    append(behaviour, behaviourPatches);
  } else {
    origins.resize(studied);
    quietDiags_ = true;
    walkFlat(Pass::Behaviour);
    quietDiags_ = false;
  }
  driveUnconnectedPorts();
  tieAddedNets();
  tellSegmentsAndBuses();
  push(TK::KwEndmodule, extents_.forward(lastToken(NodeId(moduleNode)), TK::KwEndmodule));
}

// A first walk of the behaviour, into `behaviour`, collects the contributions for the rules across instances. True:
// they change nothing in what was written. Else a second walk writes it, and reports nothing again.
bool Flattener::studyBranches(TokenStream& behaviour, std::vector<TokenPatch>& behaviourPatches) {
  TokenStream* const out = std::exchange(out_, &behaviour);
  std::vector<TokenPatch>* const patches = std::exchange(patches_, &behaviourPatches);
  sources_.clear();
  accesses_.clear();
  iso_.clear();
  tied_.clear();
  writerContributes_.clear();
  if (groundsInSource_) readGroundNets();
  recordSources_ = true;
  walkFlat(Pass::Behaviour);
  recordSources_ = false;
  isolateBranches();
  out_ = out;
  patches_ = patches;
  crossInstanceRules();
  return iso_.empty() && writerContributes_.empty();  // all that accessCall() reads of the contributions
}

// The nets and branches that only the flat module has: those of isolated and tied branches, and the grounds
// that a scope below the top declares.
void Flattener::addedDeclarations() {
  for (const Iso* iso : isoOrder_) {
    name(iso->disc.valid() ? iso->disc : c.strings.intern("electrical"), iso->loc);
    name(iso->net, iso->loc);
    push(TK::Semi, iso->loc);
  }
  for (const auto& [at, branch] : tied_) {
    push(TK::KwBranch, branch.loc);
    push(TK::LParen, branch.loc);
    net(branch.a, branch.loc);
    if (branch.two) {
      push(TK::Comma, branch.loc);
      net(branch.b, branch.loc);
    }
    push(TK::RParen, branch.loc);
    name(branch.name, branch.loc);
    push(TK::Semi, branch.loc);
  }
  for (auto [ground, loc] : groundsBelow_) {
    push(TK::KwGround, loc);
    if (auto bit = bits_.find(ground.v); bit == bits_.end() || bit->second.index == kWhole) {
      name(ground, loc);
    } else {  // one bit of a vector: the declaration names a vector of that bit alone
      FlatBus one;
      one.module = d.scopes[top_].moduleName;
      one.name = c.strings.intern("ground(" + std::string(c.strings.str(ground)) + ")");
      one.bits.push_back({bit->second.net, true, bit->second.index});
      name(one.name, loc);
      c.flatBuses.push_back(std::move(one));
    }
    push(TK::Semi, loc);
  }
}

// The access function of the potential of net `obj`, as the flat module declares it; invalid: it has none.
Symbol Flattener::potentialAccessOf(uint32_t obj) const {
  Symbol disc = netClassDisc(obj);
  if (!disc.valid()) disc = declDisc(obj);
  const DiscInfo* di = disc.valid() ? disciplines_.find(disc) : nullptr;
  return di ? di->potentialAccess : Symbol();
}

// `analog V(a, b) <+ volts;`, or `V(a)` with an invalid b.
void Flattener::potentialSource(Symbol access, NetRef a, NetRef b, double volts, uint32_t loc) {
  push(TK::KwAnalog, loc);
  contributePotential(access, a, b, volts, loc);
}
void Flattener::contributePotential(Symbol access, NetRef a, NetRef b, double volts, uint32_t loc) {
  name(access.valid() ? access : c.strings.intern("V"), loc);
  push(TK::LParen, loc);
  net(a, loc);
  if (b.net.valid()) {
    push(TK::Comma, loc);
    net(b, loc);
  }
  push(TK::RParen, loc);
  push(TK::Contrib, loc);
  realLit(volts, loc);
  push(TK::Semi, loc);
}

// `unconnected_drive (1364 19.9): an input port of an instance left unconnected, of a
// module declared under pull0 / pull1, is held at 0 / 1 (a potential source to ground).
void Flattener::driveUnconnectedPorts() {
  constexpr uint8_t kPull1 = 2;
  for (uint32_t s : ofFlat(scopesOf_)) {
    const elab::Scope& sc = d.scopes[s];
    if (sc.kind != elab::ScopeKind::Module || sc.instNode == 0 || sc.unconnectedDrive == 0) continue;
    const std::vector<elab::PortInfo>& ports = d.modulePorts[s];
    std::vector<uint8_t> bound(ports.size(), 0);
    for (const elab::PortBinding& pb : sc.bindings)
      if (pb.port < ports.size() && pb.actual != 0) bound[pb.port] = 1;
    for (size_t k = 0; k < ports.size(); ++k) {
      const uint32_t obj = ports[k].obj;
      if (bound[k] || obj == kNone32 || d.objects[obj].dir != elab::PortDir::Input || d.objects[obj].hasRange) continue;
      if (const Symbol access = potentialAccessOf(obj); access.valid())
        potentialSource(access, NetRef{netSym(obj)}, NetRef{}, sc.unconnectedDrive == kPull1 ? 1.0 : 0.0,
                        ast.mainToken(NodeId(sc.instNode)));
    }
  }
}

// The 0 V sources between the nets that only the flat module has and the nets they stand for.
void Flattener::tieAddedNets() {
  for (uint32_t k : ofFlat(portFlows_.byTop)) {  // an instance's own copy of a port whose flow it reads
    const auto& [obj, outside] = *portFlows_.row[k];
    const uint32_t loc = ast.mainToken(NodeId(d.scopes[d.objects[obj].scope].instNode));
    potentialSource(potentialAccessOf(obj), NetRef{netSym(netTarget(outside.obj).obj)}, NetRef{netSym(obj)}, 0.0, loc);
  }
  for (const Iso* iso : isoOrder_) {  // the instance's net is the net it stands for
    const DiscInfo* di = disciplines_.find(iso->disc);
    NetRef replaced;
    if (iso->replaced.valid()) {
      auto bit = bits_.find(iso->replaced.v);
      replaced = bit == bits_.end() ? NetRef{iso->replaced} : bit->second;
    }
    potentialSource(di ? di->potentialAccess : Symbol(), NetRef{iso->net}, replaced, 0.0, iso->loc);
  }
  for (const auto& [a, b] : netTies_)  // nets of this module that an instance joins (the digital half has its own)
    if (mine(d.objects[a.obj].scope) && disciplines_.bindsNature(netClassDisc(a.obj)))
      potentialSource(potentialAccessOf(a.obj), NetRef{netSym(a.obj), a.index}, NetRef{netSym(b.obj), b.index}, 0.0,
                      ast.mainToken(NodeId(d.scopes[d.objects[a.obj].scope].defNode)));
  for (uint32_t k : ofFlat(ties_.byTop)) {  // `$analog_node_alias` under a parameter's condition (LRM 9.20:10)
    const CondTie& t = *ties_.row[k];
    const uint32_t loc = ast.mainToken(NodeId(t.conds[0].cond));
    push(TK::KwAnalog, loc);
    push(TK::KwIf, loc);
    push(TK::LParen, loc);
    for (const AliasCond& cond : t.conds) {
      if (&cond != &t.conds[0]) push(TK::AndAnd, loc);
      if (!cond.then) push(TK::Bang, loc);
      push(TK::LParen, loc);
      emitExprOf(cond.cond, cond.scope);
      push(TK::RParen, loc);
    }
    push(TK::RParen, loc);
    contributePotential(potentialAccessOf(t.local), NetRef{netSym(netTarget(t.local).obj)},
                        NetRef{netSym(netTarget(t.target).obj)}, 0.0, loc);
  }
}

// What sema has to know besides the tokens: the segments of each net (LRM 7.2.4), and the vector ports whose
// bits are different nets.
void Flattener::tellSegmentsAndBuses() {
  const Symbol moduleName = d.scopes[top_].moduleName;
  const std::string module(c.strings.str(moduleName));
  for (uint32_t k : ofFlat(segments_.byTop)) {
    const auto& [rep, discs] = *segments_.row[k];
    c.netSegments.push_back(NetSegments{module, netName(rep), discs});
  }
  for (uint32_t k : ofFlat(bitSegments_.byTop)) {
    const auto& [bit, discs] = *bitSegments_.row[k];
    c.netSegments.push_back(NetSegments{module, netName(bit.first) + "[" + std::to_string(bit.second) + "]", discs});
  }
  for (uint32_t obj : usedBuses_) {
    const elab::Decl& o = d.objects[obj];
    if (!mine(o.scope)) continue;
    FlatBus bus{moduleName, netSym(obj), o.range.left, o.range.right, {}};
    for (int64_t k = o.range.left;; k += o.range.left >= o.range.right ? -1 : 1) {
      const Alias t = elemTarget(obj, k);
      bus.bits.push_back(FlatBus::Bit{netSym(t.obj), t.index != kWhole, t.index != kWhole ? t.index : 0});
      if (k == o.range.right) break;
    }
    c.flatBuses.push_back(std::move(bus));
  }
}

namespace {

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

// `default_transition (LRM 10.3) holds for the transition filters after it in the source. A module of the source is
// copied to where its instances stand: each filter whose default is another one than that of the filter before it gets
// a mark.
void keepDefaultTransitions(const Compilation& c, TokenStream& flat) {
  using Mark = TokenStream::Mark;
  const std::vector<Mark>& marks = c.tokens.marks;
  if (std::ranges::none_of(marks, [](const Mark& m) { return m.kind == Mark::DefaultTransition; })) return;
  const auto isFilter = [&](const TokenStream& ts, uint32_t t) {
    return tokenText(ts, c.sm, t) == "transition";
  };
  const Mark none{Mark::FlatTransition, 0, 0, 0};
  std::unordered_map<uint32_t, Mark> defaults;  // by the location of the filter
  Mark now = none;
  auto next = marks.begin();
  for (uint32_t t = 0; t < c.tokens.size(); ++t) {
    for (; next != marks.end() && next->token <= t; ++next) {
      if (next->kind == Mark::Resetall) now = none;
      if (next->kind == Mark::DefaultTransition) now.a = next->a, now.b = next->b;
    }
    if (isFilter(c.tokens, t)) defaults[c.tokens.loc(t).raw] = now;
  }
  Mark last = none;
  for (uint32_t t = 0; t < flat.size(); ++t) {
    if (!isFilter(flat, t)) continue;
    const auto found = defaults.find(flat.loc(t).raw);
    if (found == defaults.end() || (found->second.a == last.a && found->second.b == last.b)) continue;
    last = found->second;
    last.token = t;
    flat.marks.push_back(last);
  }
}

// The directive stands outside modules (LRM 10.3): sema looks at a module as it is written, here it no longer is.
void checkDefaultTransitions(Compilation& c) {
  for (uint32_t item : c.ast.list(NodeId(0))) {
    NodeId n(item);
    while (c.ast.kind(n) == NodeKind::Attributed) n = c.ast.rhsNode(n);
    if (c.ast.kind(n) == NodeKind::Module) reportDefaultTransitionsIn(c.tokens, c.sm, c.ast, n, c.diags);
  }
}

}  // namespace

void flatten(Compilation& c) {
  collectShapeNames(c);
  checkDefaultTransitions(c);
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
    // the hierarchy is elaborated again with its value known from the start, until neither such a
    // defparam nor its value is new (a chain of them settles in a few rounds).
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
      if (elOwner->lateAsPreset()) break;
      presets = std::move(elOwner->lateDefparams);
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
  keepDefaultTransitions(c, flat);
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
