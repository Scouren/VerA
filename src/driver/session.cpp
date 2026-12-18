#include "vams/driver/session.h"

#include <chrono>
#include <format>
#include <fstream>
#include <sstream>
#include <thread>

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
  TokenValues values;
  std::vector<Diagnostic> diags;
  uint64_t fp = 0;
};
struct AstResult {
  Ast ast;
  std::vector<Diagnostic> diags;
  uint64_t fp = 0;
};
struct ItemTreeResult {
  ItemTree tree;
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
  uint64_t fp = 0;
};
struct DmirResult {
  DmirModule module;
  std::vector<Diagnostic> diags;
  uint64_t fp = 0;
};

template <class R>
uint64_t storedFingerprint(const R& r) { return r.fp; }

// The syntax tree, read without recording a dependency. Used only to turn node ids into
// token spans for diagnostics: the fingerprint of module_hir already covers the token
// position of every node a module refers to, so a query that depends on module_hir is
// re-run whenever those positions change.
const Ast& astUntracked(QueryDb& db, uint64_t root);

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
    r.fp = hashCombine(vams::fingerprint(r.ts, s.sm), hashDiagnostics(r.diags));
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

struct ModuleHirQ {
  static constexpr QueryKind kind = QueryKind::ModuleHir;
  using Value = ModuleHirResult;
  static Value compute(QueryDb& db, void* ctx, const QueryKey& key) {
    Impl& s = self(ctx);
    ModuleHirResult r;
    const ItemTreeResult& items = db.get<ItemTreeQ>(s.root.v);
    NodeId node = items.tree.nodeOf(key.a);
    if (!node.valid()) return r;   // the module no longer exists
    const AstResult& ast = db.get<AstQ>(s.root.v);
    const PpResult& pp = db.get<PreprocessedQ>(s.root.v);
    const GlobalsResult& globals = db.get<GlobalsQ>(s.root.v);
    DiagSink sink(&s.options.diag);
    SemaContext sc{ast.ast, pp.ts, s.sm, s.strings, s.pool, sink, s.language, pp.values};
    analyzeModule(sc, globals.globals, node, key.a, r.module);
    r.exists = true;
    r.hasErrors = sink.hasErrors();
    r.diags = sink.take();
    r.fp = hashCombine(vams::fingerprint(r.module, ast.ast, s.strings, s.pool), hashDiagnostics(r.diags));
    return r;
  }
  static uint64_t fingerprint(const Value& v) { return v.fp; }
};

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
    if (h.exists) r.fp = interfaceFingerprint(h.module, db.get<AstQ>(s.root.v).ast, s.strings, s.pool);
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
    // elaboration reads from a module (ports, parameters, instances and their
    // positions), and it is what keeps a body edit from re-running elaboration.
    // The pointer is fetched fresh in every revision: a memo's value object is
    // replaced whenever its query re-runs, even if the fingerprint is unchanged.
    auto moduleOf = [&](uint64_t id) -> const HModule* {
      if (!db.get<ModuleSigQ>(id).exists) return nullptr;
      return db.untracked([&] { return &db.get<ModuleHirQ>(id).module; });
    };
    ElabHost host;
    host.findModule = [&](Symbol name) -> const HModule* {
      for (const Item& it : items.tree.items)
        if (it.kind == ItemKind::Module && it.name == name) return moduleOf(it.stableId);
      return nullptr;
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
    const ModuleHirResult& h = db.get<ModuleHirQ>(key.a);   // the only dependency: one module in, one module out
    AmirResult r;
    if (!h.exists || h.hasErrors || s.language == Language::Verilog) return r;
    DiagSink sink(&s.options.diag);
    lowerModuleToAmir(h.module, astUntracked(db, s.root.v), s.pool, s.strings, sink, r.module);
    if (!sink.hasErrors()) runPasses(r.module, s.options.passes, s.strings, sink, &r.passDump);
    r.diags = sink.take();
    r.fp = hashCombine(vams::fingerprint(r.module), hashDiagnostics(r.diags));
    return r;
  }
  static uint64_t fingerprint(const Value& v) { return v.fp; }
};

struct ModuleDmirQ {
  static constexpr QueryKind kind = QueryKind::ModuleDmir;
  using Value = DmirResult;
  static Value compute(QueryDb& db, void* ctx, const QueryKey& key) {
    Impl& s = self(ctx);
    const ModuleHirResult& h = db.get<ModuleHirQ>(key.a);
    DmirResult r;
    if (!h.exists || h.hasErrors || s.language == Language::VerilogA) return r;
    DiagSink sink(&s.options.diag);
    lowerModuleToDmir(h.module, astUntracked(db, s.root.v), s.pool, sink, r.module);
    r.diags = sink.take();
    r.fp = hashCombine(vams::fingerprint(r.module), hashDiagnostics(r.diags));
    return r;
  }
  static uint64_t fingerprint(const Value& v) { return v.fp; }
};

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

BuildResult IncrementalSession::build(const RenderOptions& render) {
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
    if (!all.hasErrors() && wants(Stage::Items)) {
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
          const ModuleHirResult& h = db.get<ModuleHirQ>(id);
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
          const AmirResult& a = db.get<ModuleAmirQ>(id);
          const DmirResult& d = db.get<ModuleDmirQ>(id);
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
int runWatch(const Options& options, const RenderOptions& render, std::string& out, std::string& err) {
  IncrementalSession session(options);
  // VAMSC_WATCH_BUILDS=<n> stops after n builds (used by tests; unset = run until interrupted).
  const char* limitText = std::getenv("VAMSC_WATCH_BUILDS");
  unsigned long limit = limitText ? std::strtoul(limitText, nullptr, 10) : 0;
  for (unsigned long build = 1;; ++build) {
    BuildResult r = session.build(render);
    std::string status = std::format("[watch] build {}: {} error(s), {} warning(s) in {:.2f} ms; re-ran: {}; reused: {}\n", build, r.errors,
                                     r.warnings, r.ms, r.ranSummary(), r.totalReused());
    std::fputs(r.output.c_str(), stdout);
    std::fputs(r.diagnostics.c_str(), stderr);
    std::fputs(status.c_str(), stderr);
    std::fflush(stdout);
    std::fflush(stderr);
    if (limit && build >= limit) break;
    while (!session.refreshFromDisk()) std::this_thread::sleep_for(std::chrono::milliseconds(150));
  }
  (void)out;
  (void)err;
  return 0;
}

}  // namespace vams
