#include "vams/driver/session.h"

#include <chrono>
#include <format>
#include <fstream>
#include <sstream>
#include <thread>
#include <unordered_map>

namespace vams {

struct IncrementalSession::Impl {
  Options options;
  Language language = Language::VerilogAMS;
  SourceManager sm;
  StringInterner strings;
  InternPool pool;
  QueryDb db;
  FileId root;
  std::string rootPath;
  std::vector<std::string> lastFiles;

  // Opens an include file and registers it as an input the first time it is seen.
  FileId open(const std::string& path);
  void registerInput(FileId f);
};

namespace {

using Impl = IncrementalSession::Impl;
Impl& self(void* context) { return *static_cast<Impl*>(context); }

double nowMs() {
  using namespace std::chrono;
  return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

// ---- query results. Each carries its own diagnostics (replayed when the memo is
// reused) and a precomputed fingerprint. ------------------------------------------------
struct LexResult {
  RawTokens toks;
  std::vector<Diagnostic> diags;
  uint64_t fp = 0;
};
struct PpResult {
  TokenStream ts;
  std::vector<uint32_t> content;   // per token (fingerprint of a token stream)
  TokenValues values;
  std::vector<Diagnostic> diags;
  uint64_t fp = 0;
};
struct AstResult {
  Ast ast;
  std::vector<Diagnostic> diags;
  uint64_t fp = 0;
};

// Where a module stands: its syntax nodes are [firstNode, node], its tokens [firstToken,
// lastToken]. An edit before a module moves it as a whole: every node and every token by
// the same distance. So what is known about an unchanged module stays right if its node
// ids and diagnostics move along (moveTo below), and nothing about it is computed again.
struct Place {
  uint32_t firstNode = 0, node = 0, firstToken = 0, lastToken = 0;
  bool operator==(const Place&) const = default;
};
struct ItemTreeResult {
  ItemTree tree;
  std::unordered_map<uint64_t, Place> modules;   // by stable id: position data, not fingerprinted
  uint64_t fp = 0;
};
struct ModuleTextResult {
  bool exists = false;
  Place at;           // position data, not fingerprinted: read it untracked
  uint64_t fp = 0;
};
struct ModuleSigResult {
  bool exists = false;
  uint64_t fp = 0;
};
struct GlobalsResult {
  HGlobals globals;
  std::vector<Diagnostic> diags;
  uint64_t fp = 0;
};
struct ModuleHirResult {
  HModule module;
  std::vector<Diagnostic> diags;
  bool exists = false, hasErrors = false;
  Place at;   // where the module stood when `module` and `diags` were last looked at
  uint64_t fp = 0;
};
struct ConstValueResult {
  std::vector<ConstValue> values;
  std::vector<ParamIssue> issues;
  uint64_t fp = 0;
};
struct ElabResult {
  Elaboration elab;
  std::string text;
  std::vector<Diagnostic> diags;
  uint64_t fp = 0;
};
struct AmirResult {
  AmirModule module;
  std::string passDump;
  std::vector<Diagnostic> diags;
  Place at;
  uint64_t fp = 0;
};
struct DmirResult {
  DmirModule module;
  std::vector<Diagnostic> diags;
  Place at;
  uint64_t fp = 0;
};

template <class F>
void forEachSpan(std::vector<Diagnostic>& diags, F&& f) {
  for (Diagnostic& d : diags) {
    f(d.primary.span);
    for (Label& l : d.secondary) f(l.span);
    for (SubDiag& sub : d.subs) f(sub.span);
    for (FixIt& fix : d.fixits) f(fix.span);
  }
}
// Whether every location in `diags` moves with the module at `at`: none is a place in a
// file, or in another item (the declaration of a nature, say).
bool movable(std::vector<Diagnostic>& diags, const Place& at) {
  bool ok = true;
  forEachSpan(diags, [&](const DiagSpan& sp) {
    if (sp.kind == DiagSpan::Source) ok = false;
    else if (sp.kind != DiagSpan::None) ok = ok && sp.a >= at.firstToken && sp.b <= at.lastToken;
  });
  return ok;
}
void moveDiagnostics(std::vector<Diagnostic>& diags, uint32_t distance) {   // modulo 2^32: either way
  forEachSpan(diags, [&](DiagSpan& sp) {
    if (sp.kind == DiagSpan::Tokens || sp.kind == DiagSpan::AfterToken) sp.a += distance, sp.b += distance;
  });
}
// The hash of diagnostics by their place in the module.
uint64_t hashInModule(std::vector<Diagnostic> diags, const Place& at) {
  moveDiagnostics(diags, 0u - at.firstToken);
  return hashDiagnostics(diags);
}

// The syntax tree, read without recording a dependency: by queries about one module, which
// see no more of it than the tokens module_text covers, and to turn node ids into spans.
const Ast& astUntracked(QueryDb& db, uint64_t root);

// The results about one module, moved to where the module stands now.
const ModuleHirResult& hirOf(QueryDb& db, uint64_t module);

// ---- the queries (defs/queries.def) ------------------------------------------------------
}  // namespace

struct SourceQ {
  static constexpr QueryKind kind = QueryKind::Source;
  using Value = uint64_t;   // content hash; the text itself lives in the SourceManager
  [[noreturn]] static Value compute(QueryDb&, void*, const QueryKey&) { ice("source() is an input and must be set"); }
  static uint64_t fingerprint(const Value& v) { return v; }
};

void IncrementalSession::Impl::registerInput(FileId f) { db.setInput<SourceQ>(f.v, sm.contentHash(f)); }
FileId IncrementalSession::Impl::open(const std::string& path) {
  FileId f = sm.loadFile(path).value_or(FileId());
  if (f.valid() && !db.hasInput<SourceQ>(f.v)) registerInput(f);
  return f;
}

namespace {

struct TokensQ {
  static constexpr QueryKind kind = QueryKind::Tokens;
  using Value = LexResult;
  static Value compute(QueryDb& db, void* ctx, const QueryKey& key) {
    Impl& s = self(ctx);
    db.get<SourceQ>(key.a);
    FileId file(static_cast<uint32_t>(key.a));
    DiagSink sink(&s.options.diag);
    LexResult r;
    lex(s.sm, file, LexOptions{}, sink, r.toks);
    r.diags = sink.take();
    r.fp = hashCombine(vams::fingerprint(r.toks, s.sm.text(file)), hashDiagnostics(r.diags));
    return r;
  }
  static uint64_t fingerprint(const Value& v) { return v.fp; }
  static void serialize(const Value& v, std::string& out) { v.toks.toks.serialize(out); }
};

struct PreprocessedQ {
  static constexpr QueryKind kind = QueryKind::Preprocessed;
  using Value = PpResult;
  static Value compute(QueryDb& db, void* ctx, const QueryKey& key) {
    Impl& s = self(ctx);
    PpOptions pp;
    pp.language = s.language;
    pp.includeDirs = s.options.includeDirs;
    pp.defines = s.options.defines;
    pp.std = s.options.std;
    pp.protectKeyFiles = s.options.protectKeyFiles;
    pp.protectKeys = s.options.protectKeys;
    pp.protectIv = s.options.protectIv;
    PpHost host;
    host.tokens = [&](FileId f) -> const RawTokens& {
      if (!db.hasInput<SourceQ>(f.v)) s.registerInput(f);   // e.g. the -D pseudo-file
      return db.get<TokensQ>(f.v).toks;
    };
    host.openFile = [&](const std::string& path) { return s.open(path); };
    DiagSink sink(&s.options.diag);
    PpResult r;
    preprocess(s.sm, FileId(static_cast<uint32_t>(key.a)), pp, host, sink, r.ts);
    resolveTokens(r.ts, s.sm, s.strings, s.pool, r.values);
    r.diags = sink.take();
    r.fp = hashCombine(vams::fingerprint(r.ts, s.sm, &r.content), hashDiagnostics(r.diags));
    return r;
  }
  static uint64_t fingerprint(const Value& v) { return v.fp; }
};

struct AstQ {
  static constexpr QueryKind kind = QueryKind::Ast;
  using Value = AstResult;
  static Value compute(QueryDb& db, void* ctx, const QueryKey& key) {
    Impl& s = self(ctx);
    const PpResult& pp = db.get<PreprocessedQ>(key.a);
    DiagSink sink(&s.options.diag);
    AstResult r;
    parse(pp.ts, s.sm, s.language, sink, r.ast);
    r.diags = sink.take();
    r.fp = hashCombine(r.ast.fingerprint(), hashDiagnostics(r.diags));
    return r;
  }
  static uint64_t fingerprint(const Value& v) { return v.fp; }
  static void serialize(const Value& v, std::string& out) { v.ast.serialize(out); }
};

struct ItemTreeQ {
  static constexpr QueryKind kind = QueryKind::ItemTree;
  using Value = ItemTreeResult;
  static Value compute(QueryDb& db, void* ctx, const QueryKey& key) {
    Impl& s = self(ctx);
    const AstResult& ast = db.get<AstQ>(key.a);
    const PpResult& pp = db.get<PreprocessedQ>(key.a);   // names are read from token text
    ItemTreeResult r;
    buildItemTree(ast.ast, pp.ts, s.sm, s.strings, s.rootPath, r.tree);
    std::unordered_map<uint32_t, uint32_t> firstNode;   // item -> the first node made for it (a node comes after its children)
    uint32_t next = 1;
    for (uint32_t child : ast.ast.list(NodeId(0))) {
      uint32_t node = child;
      while (ast.ast.kind(NodeId(node)) == NodeKind::Attributed) node = ast.ast.rhs(NodeId(node));
      firstNode.emplace(node, next);
      next = child + 1;
    }
    const std::span<const TokenKind> kinds = pp.ts.toks.column<TokenStream::Kind>();
    for (size_t i = 0; i < r.tree.items.size(); ++i) {
      if (r.tree.items[i].kind != ItemKind::Module) continue;
      const NodeId node = r.tree.nodes[i];
      const uint32_t name = ast.ast.mainToken(node);
      const auto end = std::find(kinds.begin() + name, kinds.end() - 1, TokenKind::KwEndmodule);
      r.modules.emplace(r.tree.items[i].stableId, Place{firstNode[node.v], node.v, name > 0 ? name - 1 : 0, static_cast<uint32_t>(end - kinds.begin())});
    }
    r.fp = r.tree.fingerprint();   // positions excluded: this is the firewall
    return r;
  }
  static uint64_t fingerprint(const Value& v) { return v.fp; }
};

struct GlobalsQ {
  static constexpr QueryKind kind = QueryKind::Globals;
  using Value = GlobalsResult;
  static Value compute(QueryDb& db, void* ctx, const QueryKey& key) {
    Impl& s = self(ctx);
    const AstResult& ast = db.get<AstQ>(key.a);
    const PpResult& pp = db.get<PreprocessedQ>(key.a);
    DiagSink sink(&s.options.diag);
    SemaContext sc{ast.ast, pp.ts, s.sm, s.strings, s.pool, sink, s.language, pp.values};
    GlobalsResult r;
    analyzeGlobals(sc, r.globals);
    r.diags = sink.take();
    std::string text;
    dumpGlobals(r.globals, s.strings, s.pool, text);
    r.fp = hashCombine(hashString(text), hashDiagnostics(r.diags));
    for (const HGlobals::Decl& d : r.globals.natures) r.fp = hashCombine(r.fp, ast.ast.mainToken(d.node));
    for (const HGlobals::Decl& d : r.globals.disciplines) r.fp = hashCombine(r.fp, ast.ast.mainToken(d.node));
    return r;
  }
  static uint64_t fingerprint(const Value& v) { return v.fp; }
};

// What a module says, wherever it stands: its tokens and the directives in force in it. The
// queries about a module depend on this, not on the unit's syntax tree, so an edit of one
// module leaves the others alone even where it moves them.
struct ModuleTextQ {
  static constexpr QueryKind kind = QueryKind::ModuleText;
  using Value = ModuleTextResult;
  static Value compute(QueryDb& db, void* ctx, const QueryKey& key) {
    Impl& s = self(ctx);
    db.get<AstQ>(s.root.v);   // the places in the item tree are those of this tree
    const ItemTreeResult& items = db.get<ItemTreeQ>(s.root.v);
    const PpResult& pp = db.get<PreprocessedQ>(s.root.v);
    ModuleTextResult r;
    auto it = items.modules.find(key.a);
    if (it == items.modules.end()) return r;   // the module no longer exists
    r.exists = true;
    r.at = it->second;
    r.fp = hashBytes(pp.content.data() + r.at.firstToken, (r.at.lastToken - r.at.firstToken + 1) * sizeof(uint32_t), r.at.node - r.at.firstNode);
    for (const TokenStream::Mark& m : pp.ts.marks) {
      if (m.token > r.at.lastToken) break;
      const uint32_t inside = m.token >= r.at.firstToken ? m.token - r.at.firstToken + 1 : 0;   // before the module: only the order counts
      r.fp = hashCombine(hashCombine(r.fp, (uint64_t(m.kind) << 32) | inside), (uint64_t(static_cast<uint32_t>(m.a)) << 32) | static_cast<uint32_t>(m.b));
    }
    for (const std::string& t : pp.ts.markTexts) r.fp = hashString(t, r.fp);
    return r;
  }
  static uint64_t fingerprint(const Value& v) { return v.fp; }
};

struct ModuleHirQ {
  static constexpr QueryKind kind = QueryKind::ModuleHir;
  using Value = ModuleHirResult;
  static Value compute(QueryDb& db, void* ctx, const QueryKey& key) {
    Impl& s = self(ctx);
    ModuleHirResult r;
    const ModuleTextResult& text = db.get<ModuleTextQ>(key.a);
    if (!text.exists) return r;
    const GlobalsResult& globals = db.get<GlobalsQ>(s.root.v);
    // module_text covers what the analysis reads of these two.
    const PpResult& pp = db.untracked([&]() -> const PpResult& { return db.get<PreprocessedQ>(s.root.v); });
    const Ast& ast = astUntracked(db, s.root.v);
    DiagSink sink(&s.options.diag);
    SemaContext sc{ast, pp.ts, s.sm, s.strings, s.pool, sink, s.language, pp.values};
    r.at = text.at;
    analyzeModule(sc, globals.globals, NodeId(r.at.node), key.a, r.module);
    r.exists = true;
    r.hasErrors = sink.hasErrors();
    r.diags = sink.take();
    bool moves = movable(r.diags, r.at) && s.options.vpi.empty();   // a call of a VPI application records its line
    forEachNode(r.module, [&](NodeId& n) { moves = moves && (!n.valid() || n.v == 0 || (n.v >= r.at.firstNode && n.v <= r.at.node)); });
    if (!moves) db.get<AstQ>(s.root.v), db.get<PreprocessedQ>(s.root.v);
    r.fp = hashCombine(vams::fingerprint(r.module, s.strings, s.pool), hashInModule(r.diags, r.at));
    return r;
  }
  static uint64_t fingerprint(const Value& v) { return v.fp; }
};

template <class R>
bool moveDiagnosticsTo(R& r, const Place& now) {
  if (r.at == now) return false;
  moveDiagnostics(r.diags, now.firstToken - r.at.firstToken);
  return true;
}
const Place& placeOf(QueryDb& db, uint64_t module) {
  return db.untracked([&]() -> const Place& { return db.get<ModuleTextQ>(module).at; });
}
const ModuleHirResult& hirOf(QueryDb& db, uint64_t module) {
  // A memo's value moves in place: its content, and so its fingerprint, stays the same.
  ModuleHirResult& h = const_cast<ModuleHirResult&>(db.get<ModuleHirQ>(module));
  if (!h.exists) return h;
  const Place& now = placeOf(db, module);
  if (moveDiagnosticsTo(h, now)) {
    forEachNode(h.module, [distance = now.node - h.at.node](NodeId& n) {
      if (n.valid() && n.v != 0) n.v += distance;
    });
    h.at = now;
  }
  return h;
}

// The interface of a module as seen from outside: what elaboration reads. Its
// fingerprint ignores behaviour, so editing a body never re-runs elaboration.
struct ModuleSigQ {
  static constexpr QueryKind kind = QueryKind::ModuleSig;
  using Value = ModuleSigResult;
  static Value compute(QueryDb& db, void* ctx, const QueryKey& key) {
    Impl& s = self(ctx);
    const ModuleHirResult& h = db.get<ModuleHirQ>(key.a);
    ModuleSigResult r;
    r.exists = h.exists;
    if (h.exists) r.fp = interfaceFingerprint(h.module, s.strings, s.pool);
    return r;
  }
  static uint64_t fingerprint(const Value& v) { return v.fp; }
};

const Ast& astUntracked(QueryDb& db, uint64_t root) {
  return db.untracked([&]() -> const Ast& { return db.get<AstQ>(root).ast; });
}

struct ConstValueQ {
  static constexpr QueryKind kind = QueryKind::ConstValue;
  using Value = ConstValueResult;
  static Value compute(QueryDb& db, void* ctx, const QueryKey& key) {
    Impl& s = self(ctx);
    const ModuleHirResult& h = db.get<ModuleHirQ>(key.a);
    std::vector<ParamOverride> overrides;
    std::span<const uint32_t> env = s.pool.words(InternId(static_cast<uint32_t>(key.b)));
    for (size_t i = 0; i + 1 < env.size(); i += 2) overrides.push_back(ParamOverride{Symbol(env[i]), s.pool.value(InternId(env[i + 1]))});
    ConstValueResult r;
    if (h.exists) evalModuleParams(h.module, s.pool, overrides, r.values, r.issues);
    r.fp = r.issues.size();
    for (const ConstValue& v : r.values) r.fp = hashCombine(r.fp, std::bit_cast<uint64_t>(v.r) ^ static_cast<uint64_t>(v.i) ^ (uint64_t(v.type) << 56) ^ v.s.v);
    return r;
  }
  static uint64_t fingerprint(const Value& v) { return v.fp; }
};

struct ElaborateQ {
  static constexpr QueryKind kind = QueryKind::Elaborate;
  using Value = ElabResult;
  static Value compute(QueryDb& db, void* ctx, const QueryKey& key) {
    Impl& s = self(ctx);
    const ItemTreeResult& items = db.get<ItemTreeQ>(key.a);
    // Elaboration depends on each module's *interface* (module_sig), not on its HIR:
    // the dependency is recorded on module_sig, and the HIR itself is then read
    // untracked. That is sound because the interface fingerprint covers everything
    // elaboration reads from a module (ports, parameters, instances), and it is what
    // keeps a body edit from re-running elaboration. Only its diagnostics say where in
    // the unit something stands: with any, it depends on the syntax tree too.
    // The pointer is fetched fresh in every revision: a memo's value object is
    // replaced whenever its query re-runs, even if the fingerprint is unchanged.
    auto moduleOf = [&](uint64_t id) -> const HModule* {
      if (!db.get<ModuleSigQ>(id).exists) return nullptr;
      return db.untracked([&] { return &hirOf(db, id).module; });
    };
    std::unordered_map<uint32_t, uint64_t> byName;   // the first module of a name
    for (const Item& it : items.tree.items)
      if (it.kind == ItemKind::Module) byName.emplace(it.name.v, it.stableId);
    ElabHost host;
    host.findModule = [&](Symbol name) -> const HModule* {
      auto it = byName.find(name.v);
      return it != byName.end() ? moduleOf(it->second) : nullptr;
    };
    host.allModules = [&](std::vector<const HModule*>& out) {
      for (const Item& it : items.tree.items)
        if (it.kind == ItemKind::Module)
          if (const HModule* m = moduleOf(it.stableId)) out.push_back(m);
    };
    host.paramValues = [&](const HModule& m, InternId env, std::span<const ParamOverride>, std::vector<ConstValue>& values, std::vector<ParamIssue>& issues) {
      const ConstValueResult& v = db.get<ConstValueQ>(m.stableId, env.v);
      values = v.values;
      issues = v.issues;
    };
    DiagSink sink(&s.options.diag);
    ElabOptions eo;
    if (!s.options.top.empty()) eo.top = s.strings.intern(s.options.top);
    ElabResult r;
    elaborate(host, astUntracked(db, key.a), s.strings, s.pool, eo, sink, r.elab);
    dumpElaboration(r.elab, host, s.strings, r.text);
    r.diags = sink.take();
    if (!r.diags.empty()) db.get<AstQ>(key.a);
    r.fp = hashCombine(hashString(r.text), hashDiagnostics(r.diags));
    return r;
  }
  static uint64_t fingerprint(const Value& v) { return v.fp; }
};

struct ModuleAmirQ {
  static constexpr QueryKind kind = QueryKind::ModuleAmir;
  using Value = AmirResult;
  static Value compute(QueryDb& db, void* ctx, const QueryKey& key) {
    Impl& s = self(ctx);
    const ModuleHirResult& h = hirOf(db, key.a);   // the only dependency: one module in, one module out
    AmirResult r;
    if (!h.exists || h.hasErrors || s.language == Language::Verilog) return r;
    DiagSink sink(&s.options.diag);
    lowerModuleToAmir(h.module, astUntracked(db, s.root.v), s.pool, s.strings, sink, r.module);
    if (!sink.hasErrors()) runPasses(r.module, s.options.passes, s.strings, sink, &r.passDump);
    r.diags = sink.take();
    r.at = h.at;
    if (!movable(r.diags, r.at)) db.get<AstQ>(s.root.v);
    r.fp = hashCombine(vams::fingerprint(r.module), hashInModule(r.diags, r.at));
    return r;
  }
  static uint64_t fingerprint(const Value& v) { return v.fp; }
};

struct ModuleDmirQ {
  static constexpr QueryKind kind = QueryKind::ModuleDmir;
  using Value = DmirResult;
  static Value compute(QueryDb& db, void* ctx, const QueryKey& key) {
    Impl& s = self(ctx);
    const ModuleHirResult& h = hirOf(db, key.a);
    DmirResult r;
    if (!h.exists || h.hasErrors || s.language == Language::VerilogA) return r;
    DiagSink sink(&s.options.diag);
    lowerModuleToDmir(h.module, astUntracked(db, s.root.v), s.pool, sink, r.module);
    r.diags = sink.take();
    r.at = h.at;
    if (!movable(r.diags, r.at)) db.get<AstQ>(s.root.v);
    r.fp = hashCombine(vams::fingerprint(r.module), hashInModule(r.diags, r.at));
    return r;
  }
  static uint64_t fingerprint(const Value& v) { return v.fp; }
};

// The IR of a module, its diagnostics moved to where the module stands now. (Its `origin`
// column keeps the old node ids: only lowering and the passes, which run on fresh ones, and
// the dumps, which do not print them, read a memo's IR.)
template <class Q>
const typename Q::Value& irOf(QueryDb& db, uint64_t module) {
  auto& r = const_cast<typename Q::Value&>(db.get<Q>(module));
  const Place& now = placeOf(db, module);
  if (moveDiagnosticsTo(r, now)) r.at = now;
  return r;
}

bool readFile(const std::string& path, std::string& text) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  std::ostringstream ss;
  ss << in.rdbuf();
  text = ss.str();
  return true;
}

}  // namespace

// ---- BuildResult ----------------------------------------------------------------------------
std::string BuildResult::ranSummary() const {
  std::string s;
  for (size_t k = 0; k < kNumQueryKinds; ++k)
    if (stats.executed[k]) s += (s.empty() ? "" : " ") + std::string(kQueryNames[k]) + (stats.executed[k] > 1 ? "(" + std::to_string(stats.executed[k]) + ")" : "");
  return s.empty() ? "nothing" : s;
}
uint32_t BuildResult::totalExecuted() const {
  uint32_t n = 0;
  for (uint32_t v : stats.executed) n += v;
  return n;
}
uint32_t BuildResult::totalReused() const {
  uint32_t n = 0;
  for (uint32_t v : stats.reused) n += v;
  return n;
}

// ---- IncrementalSession ----------------------------------------------------------------------
IncrementalSession::IncrementalSession(const Options& options) : impl_(std::make_unique<Impl>()) {
  Impl& s = *impl_;
  s.options = options;
  s.db.setContext(&s);
  if (options.inputs.empty()) return;
  s.rootPath = options.inputs[0];
  s.language = languageFor(options, s.rootPath);
  std::string text;
  if (options.hasSourceText) setSource(s.rootPath, options.sourceText);
  else if (readFile(s.rootPath, text)) setSource(s.rootPath, std::move(text));
}
IncrementalSession::~IncrementalSession() = default;

void IncrementalSession::setSource(const std::string& path, std::string text) {
  Impl& s = *impl_;
  FileId f = s.sm.findFile(path);
  if (f.valid()) s.sm.setText(f, std::move(text));
  else f = s.sm.addVirtualFile(path, std::move(text));
  if (path == s.rootPath) s.root = f;
  s.registerInput(f);
}

bool IncrementalSession::refreshFromDisk() {
  Impl& s = *impl_;
  bool changed = false;
  if (!s.root.valid()) {
    std::string text;
    if (!readFile(s.rootPath, text)) return false;
    setSource(s.rootPath, std::move(text));
    return true;
  }
  for (uint32_t i = 0; i < s.sm.fileCount(); ++i) {
    const std::string path = s.sm.path(FileId(i));
    std::string text;
    if (path.empty() || path[0] == '<' || !readFile(path, text)) continue;
    if (hashString(text) == s.sm.contentHash(FileId(i))) continue;
    setSource(path, std::move(text));
    changed = true;
  }
  return changed;
}

std::vector<std::string> IncrementalSession::filesUsed() const { return impl_->lastFiles; }

bool IncrementalSession::serializeAst(std::string& out) {
  return impl_->root.valid() && impl_->db.serialize<AstQ>(impl_->root.v, 0, out);
}

BuildResult IncrementalSession::build(const RenderOptions& render, bool stopAtHierarchy) {
  Impl& s = *impl_;
  QueryDb& db = s.db;
  const Options& o = s.options;
  BuildResult r;
  double start = nowMs();
  db.resetStats();
  if (!s.root.valid()) {
    r.diagnostics = "error[VA1001]: cannot open `" + s.rootPath + "`\n";
    r.errors = 1;
    return r;
  }
  auto wants = [&](Stage st) { return static_cast<int>(st) <= static_cast<int>(o.stopAfter); };
  // No dump of text decrypted from a protected envelope (IEEE 1364-2005 clause 28).
  auto dumping = [&](std::string_view what) { return o.dump == what && (what == "tokens" || !s.sm.hasProtectedText()); };
  uint64_t root = s.root.v;
  DiagSink all;   // diagnostics are replayed from the memos; options were applied when they were produced

  if (dumping("tokens")) dumpRawTokens(db.get<TokensQ>(root).toks, s.sm, r.output);
  const PpResult* pp = nullptr;
  if (wants(Stage::Preprocess)) {
    pp = &db.get<PreprocessedQ>(root);
    s.lastFiles.clear();
    for (FileId f : pp->ts.files) {
      all.append(db.get<TokensQ>(f.v).diags);
      s.lastFiles.push_back(s.sm.path(f));
    }
    all.append(pp->diags);
    if (dumping("pp")) dumpTokenStream(pp->ts, s.sm, r.output);
  } else {
    all.append(db.get<TokensQ>(root).diags);
  }
  if (pp && wants(Stage::Parse)) {
    const AstResult& ast = db.get<AstQ>(root);
    all.append(ast.diags);
    if (dumping("ast")) dumpAst(ast.ast, pp->ts, s.sm, r.output);
    r.hierarchy = stopAtHierarchy && !all.hasErrors() && (s.language != Language::VerilogA || hier::needsFlattening(s.language, ast.ast, pp->ts, s.sm, s.sm.text(s.root)));
    if (!all.hasErrors() && wants(Stage::Items) && !r.hierarchy) {
      const ItemTreeResult& items = db.get<ItemTreeQ>(root);
      if (dumping("items")) dumpItemTree(items.tree, s.strings, r.output);
      std::vector<uint64_t> modules;
      for (const Item& it : items.tree.items)
        if (it.kind == ItemKind::Module) modules.push_back(it.stableId);
      if (wants(Stage::Sema)) {
        const GlobalsResult& globals = db.get<GlobalsQ>(root);
        all.append(globals.diags);
        if (dumping("hir")) dumpGlobals(globals.globals, s.strings, s.pool, r.output);
        for (uint64_t id : modules) {
          const ModuleHirResult& h = hirOf(db, id);
          all.append(h.diags);
          if (dumping("hir")) dumpModule(h.module, s.strings, s.pool, r.output);
          if (dumping("consts")) dumpParamValues(h.module, s.strings, r.output);
        }
      }
      if (!all.hasErrors() && wants(Stage::Elab)) {
        const ElabResult& e = db.get<ElaborateQ>(root);
        all.append(e.diags);
        if (dumping("elab")) r.output += e.text;
      }
      if (!all.hasErrors() && wants(Stage::Lower)) {
        for (uint64_t id : modules) {
          const AmirResult& a = irOf<ModuleAmirQ>(db, id);
          const DmirResult& d = irOf<ModuleDmirQ>(db, id);
          all.append(a.diags);
          all.append(d.diags);
          r.output += a.passDump;
          if (dumping("amir") && !a.module.body.insts.empty()) printAmir(a.module, s.strings, r.output);
          if (dumping("dmir") && !d.module.processes.empty()) printDmir(d.module, s.strings, r.output);
        }
      }
    }
  }
  std::vector<Diagnostic> ds = all.all();
  DiagContext ctx{s.sm, pp ? &pp->ts : nullptr};
  sortDiagnostics(ds, ctx);
  renderDiagnostics(ds, ctx, render, r.diagnostics);
  r.errors = all.errorCount();
  r.warnings = all.warningCount();
  r.stats = db.stats();
  r.ms = nowMs() - start;
  return r;
}

// ---- --watch ------------------------------------------------------------------------------------
Watcher::Watcher(const Options& options, const RenderOptions& render) : options_(options), render_(render) {
  options_.watch = false;
  for (const std::string& input : options.inputs) {
    Options one = options_;
    one.inputs = {input};
    sessions_.push_back(std::make_unique<IncrementalSession>(one));
  }
}

bool Watcher::refreshFromDisk() {
  bool changed = false;
  for (const auto& session : sessions_) changed |= session->refreshFromDisk();
  return changed;
}

Watcher::Build Watcher::build() {
  Build b;
  BuildResult& all = b.front;
  for (const auto& session : sessions_) {
    BuildResult r = session->build(render_, true);
    all.output += r.output;
    all.diagnostics += r.diagnostics;
    all.errors += r.errors;
    all.warnings += r.warnings;
    all.hierarchy |= r.hierarchy;
    for (size_t k = 0; k < kNumQueryKinds; ++k) all.stats.executed[k] += r.stats.executed[k], all.stats.reused[k] += r.stats.reused[k];
  }
  b.output = all.output;
  b.diagnostics = all.diagnostics;
  b.status = all.errors ? 1 : 0;
  // The queries know flat modules. A design with a hierarchy, and every output, is compiled
  // by the batch pipeline, which takes the machine code of each unit that did not change
  // from the object cache (docs/notes/objcache.md).
  if (all.errors == 0 && (options_.emit != EmitKind::None || options_.run || all.hierarchy)) {
    b.output.clear();
    b.diagnostics.clear();
    b.status = runCompiler(options_, b.output, b.diagnostics);
    b.compiled = true;
  }
  return b;
}

int runWatch(const Options& options, const RenderOptions& render) {
  Watcher watcher(options, render);
  // VAMSC_WATCH_BUILDS=<n> stops after n builds (used by tests; unset = run until interrupted).
  const char* limitText = std::getenv("VAMSC_WATCH_BUILDS");
  unsigned long limit = limitText ? std::strtoul(limitText, nullptr, 10) : 0;
  for (unsigned long build = 1;; ++build) {
    const double start = nowMs();
    Watcher::Build b = watcher.build();
    const BuildResult& r = b.front;
    std::string status = std::format("[watch] build {}: {} error(s), {} warning(s) in {:.2f} ms; re-ran: {}; reused: {}{}\n", build, r.errors, r.warnings, nowMs() - start,
                                     r.ranSummary(), r.totalReused(), b.compiled ? b.status == 0 ? "; compiled" : "; not compiled" : "");
    std::fputs(b.output.c_str(), stdout);
    std::fputs(b.diagnostics.c_str(), stderr);
    std::fputs(status.c_str(), stderr);
    std::fflush(stdout);
    std::fflush(stderr);
    if (limit && build >= limit) break;
    while (!watcher.refreshFromDisk()) std::this_thread::sleep_for(std::chrono::milliseconds(150));
    // An editor empties a file before it writes it: wait until the text stays the same.
    do std::this_thread::sleep_for(std::chrono::milliseconds(20));
    while (watcher.refreshFromDisk());
  }
  return 0;
}

}  // namespace vams
