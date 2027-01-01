// A module: its items in the order they are analysed, the names they declare, the scopes of blocks
// and functions, attributes, and the checks at its end. runModule is the entry.
#include "analyzer.h"

#include <functional>
#include "vams/base/thread_pool.h"
#include "vams/source/file_table.h"

namespace vams::sema {

std::string aType(Type t) {
  std::string_view name = typeName(t == Type::Long ? Type::Integer : t);  // (Long: a width, not a type of the language)
  bool vowel = !name.empty() && std::string_view("aeiou").find(name[0]) != std::string_view::npos;
  return std::string(vowel ? "an " : "a ") + std::string(name);
}

const char* kindName(Entity::Kind k) {
  static const char* const names[] = {"net",      "parameter",       "variable", "branch", "instance",
                                      "function", "parameter alias", "genvar",   "event",  "parameter"};
  return names[k];
}

// The module scope is a direct-mapped table indexed by Symbol. It is reused from module
// to module (cleared in O(entries), never reallocated), one per thread.
ScopeTable<Entity>& scratchScope() {
  thread_local ScopeTable<Entity> scope;
  return scope;
}

// Syntax the parser accepts for all three languages but this (compiled) path has no
// meaning for yet. Reported once, at the node; the result is poisoned like any error.
void Analyzer::unimplemented(NodeId n) {
  if (ast_.kind(n) == NodeKind::Error) return;  // already reported by the parser
  c_.diags.report(DiagId::Unimplemented, span(n))
      .arg("this construct (`" + std::string(info(ast_.kind(n)).dumpName) + "`)")
      .label("parsed, but not supported by semantic analysis yet");
}

// A declared name in its plain form; ranges, dimensions, initial values and qualifiers
// are reported as not implemented.
bool Analyzer::plainName(NodeId child) {
  if (ast_.kind(child) == NodeKind::Ident) return true;
  unimplemented(child);
  return false;
}

void Analyzer::declareLocal(Symbol s, Entity e, size_t mark) {
  if (!c_.values.name(s, c_.strings).newKeyword && reservedName(s, e.tok)) return;  // (a function result: see declare)
  for (size_t k = mark; k < shadows_.size(); ++k)
    if (shadows_[k].s == s) {
      c_.diags.report(DiagId::SemaRedefinition, DiagSpan::token(e.tok))
          .arg(kindName(e.kind))
          .arg(str(s))
          .label("already declared in this block");
      return;
    }
  const Entity* prev = scope_.find(s);
  shadows_.push_back(Shadow{s, prev != nullptr, prev ? *prev : Entity{Entity::Var, 0, 0}});
  scope_.insert(s, e);
}

void Analyzer::leaveScope(size_t mark) {
  while (shadows_.size() > mark) {
    const Shadow& sh = shadows_.back();
    if (sh.had)
      scope_.insert(sh.s, sh.prev);
    else
      scope_.erase(sh.s);
    shadows_.pop_back();
  }
}

uint32_t Analyzer::hiddenVar(Type type, NodeId n,
                             uint32_t function) {  // a temporary the compiler needs (a case selector, a repeat count)
  HVar v;
  v.type = type;
  v.node = n;
  v.read = true;
  v.function = function;
  m_.vars.push_back(v);
  return static_cast<uint32_t>(m_.vars.size() - 1);
}

// The dimensions and the initial value of one declared name (a Declarator's children).
void Analyzer::declarator(NodeId d, HVar& v) {
  if (ast_.kind(d) != NodeKind::Declarator) return;
  Ctx cc = constantCtx();
  for (uint32_t ch : ast_.list(d)) {
    NodeId cn(ch);
    if (ast_.kind(cn) == NodeKind::Range) {
      HDim dim;
      if (constDim(cn, dim))
        v.dims.push_back(dim);
      else
        v.dims.push_back(HDim{});  // keeps the rank; the error is reported
      setArrayShape(v, cn);
    } else if (v.isArray) {  // real x[0:2] = '{1, 2, 3};
      ArrayVal a = arrayValue(cn, cc);
      if (!fitArray(a, v.type, shapeOf(v.dims), cn, "variable `" + str(v.name) + "`")) continue;
      v.inits.clear();
      for (HExprId e : a.elems) {
        ConstValue iv;
        v.inits.push_back(constValue(e, iv) ? convertConst(iv, v.type) : ConstValue{});
      }
    } else if (blockInitCtx_) {
      // A declaration of a named analog block: an initializer known only during
      // simulation is an assignment where the declaration stands (`real w =
      // white_noise(p);`, LRM 4.6.4.6, 5.3); a constant one is the initial value.
      HExprId init = toType(expr(cn, *blockInitCtx_), v.type);
      ConstValue iv;
      if (isError(init)) continue;
      if (isConstant(init) && !usesParam(init) && constValue(init, iv))
        v.init = convertConst(iv, v.type);
      else
        pendingInit_ = init;
    } else {
      HExprId init = toType(expr(cn, cc), v.type);
      ConstValue iv;
      if (constValue(init, iv)) v.init = convertConst(iv, v.type);
    }
  }
}

// `real a, b[0:3], c = 1.0;` at module level, in a block or in a function body.
// `mark` is the scope a local name is declared in (SIZE_MAX: the module scope).
void Analyzer::varDecl(NodeId n, size_t mark, uint32_t function) {
  uint32_t mainTok = ast_.mainToken(n);
  TK k = c_.ts.kind(mainTok);
  if (c_.language != Language::Verilog) {  // (a Verilog design's are the digital lowering's: 64 bits)
    if (k == TK::KwTime)
      k = TK::KwInteger;  // 1364 4.9: `time` holds integers of 64 bits, unsigned
    else if (k == TK::KwRealtime)
      k = TK::KwReal;  // 1364 4.9: `realtime` is `real`
  }
  if (k != TK::KwInteger && k != TK::KwReal && k != TK::KwString) {
    unimplemented(n);
    return;
  }
  for (uint32_t id : ast_.list(n)) {
    NodeId d(id);
    if (ast_.kind(d) != NodeKind::Ident && ast_.kind(d) != NodeKind::Declarator) {
      unimplemented(d);
      continue;
    }
    uint32_t tok = ast_.mainToken(d);
    HVar v;
    v.name = sym(tok);
    v.type = k == TK::KwInteger ? Type::Integer : k == TK::KwString ? Type::String : Type::Real;
    if (c_.ts.kind(mainTok) == TK::KwTime && c_.language == Language::VerilogA) v.type = Type::Long;
    v.node = d;
    v.function = function;
    // A formal of the function being declared gets its type here (`input x; real x;`).
    if (function != kNone32)
      if (const Entity* e = scope_.find(v.name);
          e && e->kind == Entity::Var && m_.vars[e->index].function == function && !m_.vars[e->index].node.valid()) {
        HVar& formal = m_.vars[e->index];
        formal.type = v.type;
        formal.node = d;
        std::vector<HDim> fromPort = formal.dims;  // `inout [0:1] a;` gives the dimensions too
        formal.dims.clear();
        formal.isArray = false;
        declarator(d, formal);
        if (formal.dims.empty() && !fromPort.empty()) {
          formal.dims = fromPort;
          setArrayShape(formal, d);
        } else if (!fromPort.empty() && shapeOf(formal.dims) != shapeOf(fromPort)) {
          arrayError(d,
                     "argument `" + str(formal.name) + "` is declared with dimensions " + shapeText(shapeOf(fromPort)) +
                         " and " + shapeText(shapeOf(formal.dims)),
                     "the two declarations differ");
        }
        if (e->index == m_.functions.back().result) m_.functions.back().type = v.type;
        continue;
      }
    pendingInit_ = HExprId();
    declarator(d, v);
    Entity e{Entity::Var, static_cast<uint32_t>(m_.vars.size()), tok};
    if (mark != SIZE_MAX) {
      declareLocal(v.name, e, mark);
      if (pendingInit_.valid()) blockInits_.emplace_back(e.index, pendingInit_);
      pendingInit_ = HExprId();
      m_.vars.push_back(v);
    } else if (declare(v.name, e, "variable")) {
      m_.vars.push_back(v);
    }
  }
}

// Annex B: the analog operators, the math and event functions and `break`, `continue`,
// `return` are keywords of Verilog-A/AMS (spelled without `$`): no declaration takes them.
bool Analyzer::reservedName(Symbol s, uint32_t tok) {
  if (c_.language == Language::Verilog || c_.ts.kind(tok) != TK::Identifier) return false;
  const bool reserved = c_.values.name(s, c_.strings).reserved;
  std::string_view t = c_.strings.str(s);
  if (!reserved && (c_.ts.marks.empty() || t != "net_resolution")) return false;
  if (std::string_view written = text(tok); !written.empty() && written[0] == '\\')
    return false;      // an escaped identifier is no keyword
  int keywordSet = 1;  // in a `begin_keywords region of an IEEE 1364 set the Verilog-AMS words are names (LRM 10.6)
  for (const TokenStream::Mark& mk : c_.ts.marks)
    if (mk.kind == TokenStream::Mark::KeywordSet && mk.token <= tok) keywordSet = mk.a;
  if (!inKeywordSet(t, reserved, keywordSet)) return false;
  c_.diags.report(DiagId::SemaReservedName, DiagSpan::token(tok)).arg(t).label("a reserved word");
  return true;
}

bool Analyzer::declare(Symbol s, Entity e, const char* what) {
  // A function of its own named after a 2023 addition (expm1, ln1p) still compiles (LRM 10.6).
  if (!(e.kind == Entity::Function && c_.values.name(s, c_.strings).newKeyword) && reservedName(s, e.tok)) return false;
  if (const Entity* prev = scope_.find(s)) {
    c_.diags.report(DiagId::SemaRedefinition, DiagSpan::token(e.tok))
        .arg(what)
        .arg(str(s))
        .label("already declared")
        .secondary(DiagSpan::token(prev->tok), std::string("previous declaration, as a ") + kindName(prev->kind));
    return false;
  }
  scope_.insert(s, e);
  return true;
}

// (* vera_scratch *) before a declaration: for the variables from index `vars` on.
void Analyzer::scratchVariables(NodeId item, size_t vars) {
  bool scratch = false;
  for (NodeId n = item; ast_.kind(n) == NodeKind::Attributed; n = ast_.rhsNode(n))
    for (uint32_t s : ast_.list(ast_.lhsNode(n)))
      if (ast_.kind(NodeId(s)) == NodeKind::AttrSpec && text(ast_.mainToken(NodeId(s))) == "vera_scratch")
        scratch = ast_.lhs(NodeId(s)) == 0 || text(ast_.mainToken(ast_.lhsNode(NodeId(s)))) != "0";
  for (size_t i = vars; scratch && i < m_.vars.size(); ++i) m_.vars[i].scratch = true;
}

// The standard attributes of a declaration (LRM 3.2.1, 3.4.1): desc, units and
// type = "instance" go to the parameters and variables the item declared (from index
// `params` / `vars` on); a module-level variable with desc or units is an output variable.
void Analyzer::keepAttributes(NodeId item, size_t params, size_t vars) {
  scratchVariables(item, vars);
  Symbol desc, units;
  bool instance = false, any = false;
  for (NodeId n = item; ast_.kind(n) == NodeKind::Attributed; n = ast_.rhsNode(n))
    for (uint32_t spec : ast_.list(ast_.lhsNode(n))) {
      NodeId s(spec);
      if (ast_.kind(s) != NodeKind::AttrSpec || ast_.lhs(s) == 0 || ast_.kind(ast_.lhsNode(s)) != NodeKind::StringLit)
        continue;
      std::string_view name = text(ast_.mainToken(s)), v = text(ast_.mainToken(ast_.lhsNode(s)));
      if (v.size() >= 2) v = v.substr(1, v.size() - 2);
      if (name == "desc")
        desc = c_.strings.intern(v), any = true;
      else if (name == "units")
        units = c_.strings.intern(v), any = true;
      else if (name == "type" && v == "instance")
        instance = true, any = true;
    }
  if (!any) return;
  // A net's description (LRM 3.6.3.1): on its port or its net declaration, the last wins.
  if (NodeId u = unwrap(item);
      desc.valid() && (ast_.kind(u) == NodeKind::PortDecl || ast_.kind(u) == NodeKind::NetDecl))
    for (uint32_t id : ast_.list(u)) {
      NodeKind k = ast_.kind(NodeId(id));
      if (k != NodeKind::Ident && k != NodeKind::Declarator) continue;
      if (const Entity* e = scope_.find(sym(ast_.mainToken(NodeId(id)))); e && e->kind == Entity::Net)
        m_.nets[e->index].desc = desc;
    }
  for (size_t i = params; i < m_.params.size(); ++i) {
    m_.params[i].desc = desc;
    m_.params[i].units = units;
    m_.params[i].instance = instance;
  }
  for (size_t i = vars; i < m_.vars.size(); ++i) {
    if (m_.vars[i].function != kNone32) continue;
    m_.vars[i].desc = desc;
    m_.vars[i].units = units;
    m_.vars[i].output = desc.valid() || units.valid();
  }
}

void Analyzer::instanceDecl(NodeId n) {
  InstanceView v{ast_, n};
  // One named instance with named parameter overrides and ordered connections; the other
  // forms (several instances, arrays, unnamed instances) are not implemented here.
  if (ast_.kind(ast_.rhsNode(n)) != NodeKind::InstanceBody || c_.ts.kind(v.nameToken()) != TK::Identifier) {
    unimplemented(ast_.rhsNode(n));
    return;
  }
  HInstance inst;
  inst.node = n;
  inst.module = sym(v.moduleToken());
  inst.name = sym(v.nameToken());
  Ctx c = constantCtx();
  if (v.hasOverrides())
    for (uint32_t o : v.overrides()) {
      NodeId on(o);
      if (ast_.kind(on) != NodeKind::ParamAssign || ast_.lhs(on) == 0) {  // an ordered or empty override
        unimplemented(on);
        continue;
      }
      inst.overrides.push_back(HOverride{sym(ast_.mainToken(on)), expr(ast_.lhsNode(on), c), on});
    }
  for (uint32_t cn : v.connections()) {
    NodeId conn(cn);
    if (ast_.kind(conn) == NodeKind::Range || ast_.kind(conn) == NodeKind::PortConn ||
        ast_.kind(conn) == NodeKind::EmptyArg) {
      unimplemented(conn);
      inst.connections.push_back(NetId());
      continue;
    }
    if (ast_.kind(conn) != NodeKind::Ident) {
      if (ast_.kind(conn) != NodeKind::Error)
        c_.diags.report(DiagId::SemaNotAValue, span(conn))
            .arg("expression")
            .arg(text(ast_.mainToken(conn)))
            .label("a port connection must be a net name");
      inst.connections.push_back(NetId());
      continue;
    }
    const Entity* e = scope_.find(sym(ast_.mainToken(conn)));
    if (!e)
      unknownName("net", ast_.mainToken(conn));
    else if (e->kind != Entity::Net)
      c_.diags.report(DiagId::SemaNotAValue, span(conn))
          .arg(kindName(e->kind))
          .arg(text(ast_.mainToken(conn)))
          .label("a port connection must be a net name");
    inst.connections.push_back(e && e->kind == Entity::Net ? NetId(e->index) : NetId());
  }
  declare(inst.name, Entity{Entity::Instance, static_cast<uint32_t>(m_.instances.size()), v.nameToken()}, "instance");
  m_.instances.push_back(std::move(inst));
}

void Analyzer::runModule(NodeId node, uint64_t stableId) {
  const ModuleView mv{ast_, node};
  const uint32_t errorsBefore = c_.diags.errorCount();
  m_.name = sym(mv.nameToken());
  m_.node = node;
  m_.stableId = stableId;
  reportDefaultTransitionsIn(c_.ts, c_.sm, ast_, node, c_.diags);
  // A port is a name, or a port expression: `{a, b}`, `.ext(inner)`, `.ext()`, or blank
  // (LRM 6.5.1, A.1.3): the nets it names are ports.
  if (mv.portList().valid())
    for (uint32_t p : ast_.list(mv.portList())) portExpr(NodeId(p));

  items_ = mv.children();
  ScratchVec<uint32_t> reordered;
  itemOrder(reordered);
  for (uint32_t item : reordered.empty() ? items_ : std::span<const uint32_t>(reordered)) {
    const size_t params = m_.params.size(), vars = m_.vars.size();
    moduleItem(unwrap(NodeId(item)));
    keepAttributes(NodeId(item), params, vars);
  }

  checkProvisional();
  applyNodesets();
  appendMonitorChecks();
  insertSeedInits();
  checkIndirect();
  if (c_.diags.errorCount() == errorsBefore) checkProbeBranches();  // a refused contribution would look like a read
  checkErrorStatements();
  // Attribute instances start with a `(*` token: without one in the token stream there is
  // nothing to check, and the walk over the module is skipped.
  if (c_.values.attributes) checkAttributes(node);
  finishNets();
  checkUnusedVariables();
}

// EXTEND(syntax): a new module-level declaration gets a `case` here.
void Analyzer::moduleItem(NodeId n) {
  switch (ast_.kind(n)) {
    // The port list has been read (runModule). A digital task (A.2.7) is nothing of the analog program; an analog
    // enable of it is refused.
    case NodeKind::PortList:
    case NodeKind::TaskDecl: break;
    case NodeKind::PortDecl: portDecl(n); break;
    case NodeKind::NetDecl:
      if (c_.ts.kind(ast_.mainToken(n)) == TK::KwGround)
        groundDecl(n);
      else
        netDecl(n);
      break;
    case NodeKind::WireDecl: wireDecl(n); break;
    case NodeKind::ParamGroup: paramGroup(n); break;
    case NodeKind::AliasParam: aliasDecl(n); break;
    case NodeKind::VarDecl: varDecl(n, SIZE_MAX, kNone32); break;
    case NodeKind::FunctionDecl: functionDecl(n); break;
    case NodeKind::GenvarDecl: genvarDecl(n); break;
    case NodeKind::EventDecl: eventDecl(n); break;
    case NodeKind::BranchDecl: branchDecl(n, NodeId(0)); break;
    case NodeKind::BranchArray: branchDecl(ast_.lhsNode(n), ast_.rhsNode(n)); break;  // branch (p, n) b[l:r];  (A.2.3)
    case NodeKind::Instance: instanceDecl(n); break;
    case NodeKind::AnalogBlock:
      if (c_.ts.kind(ast_.mainToken(n) + 1) == TK::KwInitial)
        analogInitial(n);
      else
        process(ProcessKind::Analog, n, ast_.lhsNode(n), NodeId());
      break;
    case NodeKind::InitialBlock: process(ProcessKind::Initial, n, ast_.lhsNode(n), NodeId()); break;
    case NodeKind::AlwaysBlock: process(ProcessKind::Always, n, ast_.rhsNode(n), ast_.lhsNode(n)); break;
    case NodeKind::ContinuousAssign: continuousAssign(n); break;
    default: unimplemented(n); break;
  }
}

// An erroneous statement is left out of the program: without a diagnostic it would vanish.
void Analyzer::checkErrorStatements() {
  if (c_.diags.hasErrors()) return;
  for (uint32_t k = 0; k < m_.stmts.size(); ++k) {
    if (m_.stmts.at<HModule::SKind>(k) != HStmtKind::Error) continue;
    const NodeId bad(m_.stmts.at<HModule::SNode>(k));
    if (ast_.kind(bad) == NodeKind::ContinuousAssign) continue;  // it stands for a digital assignment until it is bound
    c_.diags.report(DiagId::Unimplemented, span(bad))
        .arg("this construct (`" + std::string(info(ast_.kind(bad)).dumpName) + "`)");
    return;
  }
}

void Analyzer::checkUnusedVariables() {
  for (const HVar& v : m_.vars) {
    if (v.read || v.output || v.function != kNone32) continue;
    if (c_.strings.str(v.name).find("$mx") != std::string_view::npos) continue;  // a cell of the mixed-signal split
    c_.diags.report(DiagId::SemaUnusedVariable, span(v.node))
        .arg(str(v.name))
        .label("declared here")
        .help("remove it, or check for a misspelled use");
  }
}

// ---- attribute instances (LRM 2.9) -----------------------------------------------------------
// Every `(* name = value *)` of the module: the value is a constant expression without
// an attribute instance of its own; the standard attributes take fixed kinds of value.
void Analyzer::checkAttributes(NodeId n) {
  if (n.v == 0) return;
  if (ast_.kind(n) == NodeKind::Attributes) {
    for (uint32_t a : ast_.list(n)) checkAttrSpec(NodeId(a));
    return;
  }
  ast_.forEachChild(n, [&](NodeId child) { checkAttributes(child); });
}

bool Analyzer::hasAttribute(const Ast& ast, NodeId n) {
  if (n.v == 0) return false;
  if (ast.kind(n) == NodeKind::Attributes || ast.kind(n) == NodeKind::Attributed) return true;
  bool found = false;
  ast.forEachChild(n, [&](NodeId child) { found = found || hasAttribute(ast, child); });
  return found;
}

void Analyzer::checkAttrSpec(NodeId spec) {
  if (ast_.kind(spec) != NodeKind::AttrSpec) return;
  NodeId value = ast_.lhsNode(spec);
  std::string_view name = text(ast_.mainToken(spec));
  if (value.v == 0) {  // without a value the attribute is 1 (LRM 2.9:3), which is no string (2.9.2)
    const char* want = name == "desc" || name == "units" ? "a string"
                       : name == "op"                    ? "\"yes\" or \"no\""
                       : name == "multiplicity"          ? "\"multiply\", \"divide\" or \"none\""
                                                         : nullptr;
    if (want)
      c_.diags.report(DiagId::SemaBadNatureAttribute, span(spec))
          .arg(name)
          .arg(want)
          .label("an attribute without a value is 1");
    return;
  }
  if (hasAttribute(ast_, value)) {
    c_.diags.report(DiagId::ConstNotConstant, span(value))
        .arg("an attribute value that holds an attribute instance")
        .label("attribute instances do not nest");
    return;
  }
  auto stringIn = [&](std::initializer_list<std::string_view> allowed, const char* want) {
    std::string_view t = ast_.kind(value) == NodeKind::StringLit ? text(ast_.mainToken(value)) : std::string_view();
    if (t.size() >= 2) t = t.substr(1, t.size() - 2);
    bool ok = ast_.kind(value) == NodeKind::StringLit &&
              (allowed.size() == 0 || std::find(allowed.begin(), allowed.end(), t) != allowed.end());
    if (!ok)
      c_.diags.report(DiagId::SemaBadNatureAttribute, span(value))
          .arg(name)
          .arg(want)
          .label("not allowed for this standard attribute");
  };
  if (name == "desc" || name == "units") return stringIn({}, "a string");
  if (name == "op") return stringIn({"yes", "no"}, "\"yes\" or \"no\"");
  if (name == "multiplicity") return stringIn({"multiply", "divide", "none"}, "\"multiply\", \"divide\" or \"none\"");
  // Any other attribute: a constant expression. Names it does not know are left alone
  // (attributes belong to tools); a variable or a net is not constant.
  bool bad = false;
  std::function<void(NodeId)> walk = [&](NodeId v) {
    if (v.v == 0 || bad) return;
    if (ast_.kind(v) == NodeKind::Ident)
      if (const Entity* e = scope_.find(sym(ast_.mainToken(v))); e && e->kind != Entity::Param) {
        c_.diags.report(DiagId::ConstNotConstant, span(v))
            .arg(std::string(kindName(e->kind)) + " `" + std::string(text(ast_.mainToken(v))) + "`")
            .label("an attribute value is a constant expression");
        bad = true;
        return;
      }
    ast_.forEachChild(v, walk);
  };
  walk(value);
}

}  // namespace vams::sema

namespace vams {

void HModule::takeExact(HModule& from) {
  name = from.name;
  node = from.node;
  stableId = from.stableId;
  auto take = [](auto& to, auto& have) {
    to.assign(std::make_move_iterator(have.begin()), std::make_move_iterator(have.end()));
    have.clear();
  };
  take(nets, from.nets);
  take(params, from.params);
  take(vars, from.vars);
  take(branches, from.branches);
  take(instances, from.instances);
  take(processes, from.processes);
  take(functions, from.functions);
  take(aliases, from.aliases);
  take(previous, from.previous);
  take(accessBranch, from.accessBranch);
  exprShape = std::move(from.exprShape);
  from.exprShape.clear();
  anyWide = std::exchange(from.anyWide, false);
  partsTaken = std::move(from.partsTaken);
  from.partsTaken.clear();
  take(extra, from.extra);
  exprs.assignExact(from.exprs);
  from.exprs.clear();
  stmts.assignExact(from.stmts);
  from.stmts.clear();
}

void analyzeModule(SemaContext& ctx, const HGlobals& globals, NodeId moduleNode, uint64_t stableId, HModule& out) {
  ScratchScope scratch;
  // The module is built in tables that every module of the thread reuses, then copied into
  // tables of its exact size: one allocation per table instead of one per doubling.
  static thread_local HModule work;
  sema::Analyzer(ctx, globals, work, sema::scratchScope()).runModule(moduleNode, stableId);
  out = HModule();
  out.takeExact(work);
  constexpr uint32_t kKeptExprs = 1u << 16;  // one huge module does not hold its memory for the rest of the run
  if (out.exprs.size() > kKeptExprs) work = HModule();
}

void reportDefaultTransitionsIn(const TokenStream& ts, const SourceManager& sm, const Ast& ast, NodeId module,
                                DiagSink& diags) {
  for (const TokenStream::Mark& m : ts.marks)
    if (m.kind == TokenStream::Mark::DefaultTransition && m.token > ast.firstToken(module) &&
        m.token <= ast.lastToken(module))
      diags.report(DiagId::SemaWrongContext, DiagSpan::token(m.token))
          .arg("the `default_transition directive")
          .arg("a module")
          .label("the directive before this token is inside module `" +
                 std::string(identName(tokenText(ts, sm, ast.mainToken(module)))) + "`");
}

}  // namespace vams
