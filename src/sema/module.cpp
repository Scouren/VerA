// A module: its items in the order they are analysed, the names they declare, the scopes of blocks
// and functions, attributes, and the checks at its end. runModule is the entry.
#include "analyzer.h"

#include <functional>
#include "vams/base/thread_pool.h"
#include "vams/source/file_table.h"

namespace vams::sema {

std::string aType(Type t) {
  std::string_view name = typeName(t);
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
  Ctx cc;
  cc.mode = Ctx::Constant;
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
      k = TK::KwInteger;  // 1364 4.9: `time` holds integers (EXTEND: 64 bits, unsigned)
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

// The standard attributes of a declaration (LRM 3.2.1, 3.4.1): desc, units and
// type = "instance" go to the parameters and variables the item declared (from index
// `params` / `vars` on); a module-level variable with desc or units is an output variable.
void Analyzer::keepAttributes(NodeId item, size_t params, size_t vars) {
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
  Ctx c;
  c.mode = Ctx::Constant;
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

bool Analyzer::isModuleName(std::string_view name) const {
  for (uint32_t item : ast_.list(NodeId(0)))
    if ((ast_.kind(NodeId(item)) == NodeKind::Module || ast_.kind(NodeId(item)) == NodeKind::Paramset) &&
        text(ast_.mainToken(NodeId(item))) == name)
      return true;
  return false;
}

// EXTEND(syntax): a new module-level declaration gets a `case` here.
void Analyzer::runModule(NodeId node, uint64_t stableId) {
  ModuleView mv{ast_, node};
  const uint32_t errorsBefore = c_.diags.errorCount();
  for (const TokenStream::Mark& m : c_.ts.marks)  // LRM 10.3: `default_transition stands outside modules
    if (m.kind == TokenStream::Mark::DefaultTransition && m.token > ast_.firstToken(node) &&
        m.token <= ast_.lastToken(node))
      c_.diags.report(DiagId::SemaWrongContext, DiagSpan::token(m.token))
          .arg("the `default_transition directive")
          .arg("a module")
          .label("the directive before this token is inside module `" + std::string(text(mv.nameToken())) + "`");
  m_.name = sym(mv.nameToken());
  m_.node = node;
  m_.stableId = stableId;
  if (mv.portList().valid()) {
    // A port is a name, or a port expression: `{a, b}`, `.ext(inner)`, `.ext()`, or blank
    // (LRM 6.5.1, A.1.3): the nets it names are ports.
    for (uint32_t p : ast_.list(mv.portList())) portExpr(NodeId(p));
  }

  bool hasFunction = false;
  bool analogOnly = c_.language == Language::VerilogAMS, digital = false;  // no digital process
  for (uint32_t child : mv.children()) {
    NodeKind k = ast_.kind(unwrap(NodeId(child)));
    if (k == NodeKind::AnalogBlock) analogOnly = true;
    if (k == NodeKind::FunctionDecl) hasFunction = true;
    if (k == NodeKind::AlwaysBlock || k == NodeKind::InitialBlock || k == NodeKind::ContinuousAssign ||
        k == NodeKind::AssignGroup || k == NodeKind::GateInst)
      digital = true;
  }
  analogOnly = analogOnly && !digital;
  ScratchVec<uint32_t> reordered;
  if (hasFunction) itemOrder(mv.children(), reordered);
  for (uint32_t child : reordered.empty() ? mv.children() : std::span<const uint32_t>(reordered)) {
    NodeId n = unwrap(NodeId(child));
    size_t paramsBefore = m_.params.size(), varsBefore = m_.vars.size();
    struct AttrsAfter {  // desc / units / type of the declarations of this item
      Analyzer& a;
      NodeId item;
      size_t params, vars;
      ~AttrsAfter() { a.keepAttributes(item, params, vars); }
    } attrsAfter{*this, NodeId(child), paramsBefore, varsBefore};
    uint32_t mainTok = ast_.mainToken(n);
    switch (ast_.kind(n)) {
      case NodeKind::PortList: break;  // handled above
      case NodeKind::PortDecl: {
        TK k = c_.ts.kind(mainTok);
        PortDir dir = k == TK::KwInput ? PortDir::Input : k == TK::KwOutput ? PortDir::Output : PortDir::Inout;
        std::optional<HDim> range;
        const HGlobals::Decl* portDisc =
            nullptr;  // `inout electrical p;` (LRM A.2.1.2: a discipline in the port declaration)
        bool varPort = false;
        for (uint32_t id : ast_.list(n)) {
          if (ast_.kind(NodeId(id)) == NodeKind::Range) {  // inout [3:0] b;
            HDim dim;
            if (constDim(NodeId(id), dim)) range = dim;
            continue;
          }
          if (ast_.kind(NodeId(id)) == NodeKind::Modifier && c_.ts.kind(ast_.mainToken(NodeId(id))) == TK::Identifier)
            if (const HGlobals::Decl* d = g_.findDiscipline(sym(ast_.mainToken(NodeId(id))))) {
              portDisc = d;
              continue;
            }
          // `output integer o;` (A.2.1.2 output_variable_type, IEEE 1364 12.3.3): a port that
          // is a variable of the digital world; analog code neither reads nor assigns it.
          if (TK mk = c_.ts.kind(ast_.mainToken(NodeId(id)));
              ast_.kind(NodeId(id)) == NodeKind::Modifier && dir == PortDir::Output &&
              (mk == TK::KwInteger || mk == TK::KwTime || mk == TK::KwReg)) {
            varPort = true;
            continue;
          }
          if (!plainName(NodeId(id))) continue;
          uint32_t tok = ast_.mainToken(NodeId(id));
          const Entity* e = scope_.find(sym(tok));
          if (e && e->kind == Entity::Net &&
              m_.nets[e->index].isPort) {  // IEEE 1364-2005 12.3.3: a port is declared once
            auto b = buses_.find(sym(tok).v);
            if (m_.nets[b != buses_.end() && !b->second.nets.empty() ? b->second.nets[0] : e->index].dir !=
                PortDir::None) {
              c_.diags.report(DiagId::SemaRedefinition, DiagSpan::token(tok))
                  .arg("port")
                  .arg(text(tok))
                  .label("its direction is declared already");
              continue;
            }
          }
          if (e && e->kind == Entity::Net && m_.nets[e->index].isPort && portDisc && !range &&
              !buses_.count(sym(tok).v)) {
            HNet& hn = m_.nets[e->index];
            if (hn.kind != NetKind::Unknown)
              c_.diags.report(DiagId::SemaRedefinition, span(NodeId(id)))
                  .arg("net")
                  .arg(str(hn.name))
                  .label("already has a discipline or type")
                  .secondary(span(hn.node), "first declared here");
            hn.kind = NetKind::Analog;
            hn.discipline = portDisc->id;
          } else if (e && e->kind == Entity::Net && m_.nets[e->index].isPort && portDisc && range &&
                     !buses_.count(sym(tok).v)) {  // `inout electrical [0:2] p;`
            HNet& hn = m_.nets[e->index];
            hn.kind = NetKind::Analog;
            hn.discipline = portDisc->id;
            busify(e->index, *range);
          } else if (portDisc) {
            unimplemented(NodeId(id));  // EXTEND: a vector port with a discipline in its declaration
          }
          if (e && e->kind == Entity::Net && m_.nets[e->index].isPort && varPort) {
            m_.nets[e->index].kind = NetKind::Reg;
            m_.nets[e->index].dir = dir;
            continue;
          }
          if (e && e->kind == Entity::Net && m_.nets[e->index].isPort) {
            if (range && !buses_.count(sym(tok).v)) {
              portRanges_.push_back(PortRange{sym(tok), *range, NodeId(id), false});
              // `inout [1:0] b; electrical g; electrical b;`: the bits of a port come before
              // the module's own nets, as the ports of an OSDI device must.
              if (const HNet& hn = m_.nets[e->index];
                  hn.kind == NetKind::Unknown && disciplineFollows(mv.children(), sym(tok)))
                busify(e->index, *range);
            }
            if (auto b = buses_.find(sym(tok).v); b != buses_.end())
              for (uint32_t net : b->second.nets) m_.nets[net].dir = dir;
            else
              m_.nets[e->index].dir = dir;
            continue;
          }
          c_.diags.report(DiagId::SemaNotAPort, DiagSpan::token(tok))
              .arg(text(tok))
              .arg(str(m_.name))
              .label("not in the port list")
              .secondary(DiagSpan::token(mv.nameToken()), "ports are listed after the module name")
              .help("add `" + std::string(text(tok)) + "` to the port list, or remove this direction");
          if (!e)
            if (uint32_t net = declareNet(tok, NodeId(id), false); net != kNone32)
              m_.nets[net].reported = true;  // avoid follow-up errors
        }
        break;
      }
      case NodeKind::NetDecl: {
        if (c_.ts.kind(mainTok) == TK::KwGround) {  // ground [discipline] a, b;
          groundDecl(n);
          break;
        }
        const HGlobals::Decl* d = g_.findDiscipline(sym(mainTok));
        if (!d && !ast_.list(n).empty() &&
            isModuleName(text(mainTok))) {  // `child c1;`: an instance needs its parentheses (A.4.1)
          uint32_t instTok = ast_.mainToken(NodeId(ast_.list(n)[0]));
          c_.diags.report(DiagId::DigInstanceRule, DiagSpan::token(instTok))
              .arg(text(instTok))
              .arg("the port connections are missing: `" + std::string(text(mainTok)) +
                   "` is a module, and an instance needs `()` even when it connects nothing (LRM A.4.1)")
              .label("no `(` after this name");
          break;
        }
        if (!d) {
          auto b = c_.diags.report(DiagId::SemaUnknownName, DiagSpan::token(mainTok));
          b.arg("discipline").arg(text(mainTok)).label("no discipline with this name");
          std::vector<std::string_view> names;
          for (const HGlobals::Decl& x : g_.disciplines) names.push_back(c_.strings.str(x.name));
          std::string guess = closest(text(mainTok), names);
          if (!guess.empty())
            b.help("a similar name exists: `" + guess + "`");
          else
            b.help("the standard disciplines (`electrical`, ...) come from `include \"disciplines.vams\"");
        }
        if (d && c_.language == Language::VerilogA && !c_.pool.discipline(d->id).continuous)  // LRM C.4, C.17
          c_.diags.report(DiagId::ParseNotInLanguage, DiagSpan::token(mainTok))
              .arg("a net of a discrete discipline (`" + std::string(text(mainTok)) + "`)")
              .arg("Verilog-A")
              .label("Verilog-A has continuous disciplines only (LRM C.4)");
        std::optional<HDim> range;
        {  // A.2.1.3: names with nodesets and bare names are two kinds of list, not one
          bool assigned = false, bare = false;
          for (uint32_t id : ast_.list(n)) {
            NodeKind k = ast_.kind(NodeId(id));
            if (k == NodeKind::Declarator) assigned = true;
            if (k == NodeKind::Ident || k == NodeKind::Member) bare = true;
          }
          if (assigned && bare)
            c_.diags.report(DiagId::SemaWrongContext, span(n))
                .arg("a net declaration that mixes names with nodesets and bare names")
                .arg("one list (LRM A.2.1.3)")
                .help("declare the nets with nodesets in a declaration of their own");
          if (assigned && d && !c_.pool.discipline(d->id).continuous)
            c_.diags.report(DiagId::SemaWrongContext, span(n))
                .arg("a nodeset")
                .arg("a net of the discrete discipline `" + std::string(text(mainTok)) + "` (LRM 3.6.3.2)");
        }
        for (uint32_t id : ast_.list(n)) {
          if (ast_.kind(NodeId(id)) == NodeKind::Range) {  // electrical [3:0] b;
            HDim dim;
            if (constDim(NodeId(id), dim)) range = dim;
            continue;
          }
          if (ast_.kind(NodeId(id)) == NodeKind::Member ||
              (ast_.kind(NodeId(id)) == NodeKind::Declarator && ast_.list(NodeId(id)).size() == 2 &&
               ast_.kind(NodeId(ast_.list(NodeId(id))[0])) == NodeKind::Member)) {
            c_.diags.report(DiagId::SemaUnknownName, span(NodeId(id)))
                .arg("instance net")
                .arg(std::string(text(ast_.firstToken(NodeId(id)))) + "...")
                .label("an out-of-context declaration names a net of an instance of this module (LRM 3.10)");
            continue;
          }
          NodeId nodesetValue;
          if (ast_.kind(NodeId(id)) == NodeKind::Declarator && !ast_.list(NodeId(id)).empty())
            nodesetValue = NodeId(ast_.list(NodeId(id)).back());
          else if (!plainName(NodeId(id)))
            continue;
          uint32_t net = netForDecl(NodeId(id), "net");
          if (net == kNone32) continue;
          Symbol nm = sym(ast_.mainToken(NodeId(id)));
          if (nodesetValue.valid()) pendingNodesets_.push_back({nm, nodesetValue});
          bool rangeBad = false;
          for (PortRange& pr : portRanges_)  // `inout [3:0] b; electrical b;`
            if (pr.name == nm && !pr.used) {
              if (!range)
                range = pr.dim;
              else if (range->left != pr.dim.left || range->right != pr.dim.right)
                rangeBad = true;
            }
          if (rangeBad) {  // LRM 3.6.3: the port and its net declaration give one range
            c_.diags.report(DiagId::SemaRedefinition, span(NodeId(id)))
                .arg("net")
                .arg(str(nm))
                .label("declared with another range in its port declaration");
            for (PortRange& pr : portRanges_)
              if (pr.name == nm) pr.used = true;
            continue;
          }
          for (PortRange& pr : portRanges_)
            if (pr.name == nm) pr.used = true;
          if (range && !buses_.count(nm.v)) {
            if (m_.nets[net].kind != NetKind::Unknown) {
              c_.diags.report(DiagId::SemaRedefinition, span(NodeId(id)))
                  .arg("net")
                  .arg(str(nm))
                  .label("already declared as a scalar net");
              continue;
            }
            busify(net, *range);
          } else if (range && shapeOf({buses_[nm.v].dim}) != shapeOf({*range})) {
            c_.diags.report(DiagId::SemaRedefinition, span(NodeId(id)))
                .arg("net")
                .arg(str(nm))
                .label("declared before with another range");
            continue;
          }
          if (auto bus = buses_.find(nm.v); bus != buses_.end()) {
            for (uint32_t elem : bus->second.nets) {
              HNet& hn = m_.nets[elem];
              if (hn.kind != NetKind::Unknown) continue;
              hn.kind = NetKind::Analog;
              hn.discipline = d ? d->id : InternId();
              hn.reported = d == nullptr;
            }
            continue;
          }
          HNet& hn = m_.nets[net];
          if (hn.kind != NetKind::Unknown) {
            c_.diags.report(DiagId::SemaRedefinition, span(NodeId(id)))
                .arg("net")
                .arg(str(hn.name))
                .label("already has a discipline or type")
                .secondary(span(hn.node), "first declared here");
            continue;
          }
          hn.kind = NetKind::Analog;
          hn.discipline = d ? d->id : InternId();
          hn.reported = d == nullptr;
        }
        break;
      }
      case NodeKind::WireDecl:
        if (c_.ts.kind(mainTok) != TK::KwReg && c_.ts.kind(mainTok) != TK::KwWire &&
            (c_.language != Language::VerilogAMS || !isKeyword(c_.ts.kind(mainTok)) ||
             defaultDisciplineAt(c_.ts, mainTok, kTokenInfo[idx(c_.ts.kind(mainTok))].spelling)
                 .empty())) {  // tri, wand, supply0, ... without a `default_discipline for them
          unimplemented(n);
          break;
        }
        for (uint32_t id : ast_.list(n)) {
          // In a module with analog behaviour and no digital process (one with processes
          // is split, src/mixed): the digital side's range, `signed`, strength or delay.
          // Analog code cannot read the net, so its width does not matter here.
          if (NodeKind k = ast_.kind(NodeId(id)); analogOnly && (k == NodeKind::Range || k == NodeKind::Modifier ||
                                                                 k == NodeKind::Strength || k == NodeKind::Delay))
            continue;
          if (!plainName(NodeId(id))) continue;
          uint32_t net = netForDecl(NodeId(id), "signal");
          if (net == kNone32) continue;
          HNet& hn = m_.nets[net];
          if (hn.kind != NetKind::Unknown) {
            c_.diags.report(DiagId::SemaRedefinition, span(NodeId(id)))
                .arg("net")
                .arg(str(hn.name))
                .label("already has a discipline or type")
                .secondary(span(hn.node), "first declared here");
            continue;
          }
          hn.kind = c_.ts.kind(mainTok) == TK::KwReg ? NetKind::Reg : NetKind::Wire;
        }
        break;
      case NodeKind::ParamGroup: {
        // parameter and localparam alike; a type qualifier applies to every name of the group.
        if (c_.ts.kind(mainTok) == TK::KwSpecparam && c_.language != Language::VerilogAMS) {
          unimplemented(n);
          break;
        }
        TK typeTok = TK::Eof;
        rangeWidth_ = 0;
        rangeSigned_ = false;
        for (uint32_t pc : ast_.list(n)) {
          NodeId pn(pc);
          if (ast_.kind(pn) == NodeKind::ParamDecl) {
            localGroup_ =
                c_.ts.kind(mainTok) == TK::KwLocalparam ||
                c_.ts.kind(mainTok) == TK::KwSpecparam;  // a specparam is a constant of the module (IEEE 1364 4.10.3)
            paramInit_ = true;
            paramDecl(pn, typeTok);
            localGroup_ = paramInit_ = false;
          } else if (ast_.kind(pn) == NodeKind::Modifier &&
                     (c_.ts.kind(ast_.mainToken(pn)) == TK::KwReal || c_.ts.kind(ast_.mainToken(pn)) == TK::KwInteger ||
                      c_.ts.kind(ast_.mainToken(pn)) == TK::KwString ||
                      (c_.language != Language::Verilog && (c_.ts.kind(ast_.mainToken(pn)) == TK::KwTime ||
                                                            c_.ts.kind(ast_.mainToken(pn)) == TK::KwRealtime)))) {
            // `time` is an integer, `realtime` a real (1364 4.10.1, 12.2)
            TK k = c_.ts.kind(ast_.mainToken(pn));
            typeTok = k == TK::KwTime ? TK::KwInteger : k == TK::KwRealtime ? TK::KwReal : k;
          } else if (ast_.kind(pn) == NodeKind::Modifier && c_.ts.kind(ast_.mainToken(pn)) == TK::KwSigned &&
                     typeTok == TK::Eof && c_.language != Language::Verilog) {
            typeTok = TK::KwInteger;  // `parameter signed p = 5`: a signed integer
            rangeSigned_ = true;
          } else if (ast_.kind(pn) == NodeKind::Range && (typeTok == TK::Eof || typeTok == TK::KwInteger) &&
                     c_.language != Language::Verilog) {
            // `parameter [7:0] p` (1364 12.2): an integer of the range's width, unsigned
            // unless `signed`; its value is reduced to that width.
            int64_t l = 0, r = 0;
            if (genvarValue(ast_.lhsNode(pn), l) && genvarValue(ast_.rhsNode(pn), r)) {
              uint64_t w = static_cast<uint64_t>(l > r ? l - r : r - l) + 1;
              if (w > 64)
                unimplemented(pn);  // EXTEND: integers of more than 64 bits
              else
                rangeWidth_ = static_cast<uint32_t>(w), typeTok = TK::KwInteger;
            }
          } else {
            unimplemented(pn);  // signed, a range, time, realtime
          }
        }
        break;
      }
      case NodeKind::VarDecl: varDecl(n, SIZE_MAX, kNone32); break;
      case NodeKind::FunctionDecl: functionDecl(n); break;
      case NodeKind::
          TaskDecl:  // a digital task (A.2.7): nothing of the analog program; an analog enable of it is refused
        break;
      case NodeKind::AliasParam: aliasDecl(n); break;
      case NodeKind::GenvarDecl:
        for (uint32_t id : ast_.list(n)) {
          if (ast_.kind(NodeId(id)) != NodeKind::Ident) continue;
          uint32_t tok = ast_.mainToken(NodeId(id));
          if (declare(sym(tok), Entity{Entity::Genvar, static_cast<uint32_t>(genvars_.size()), tok}, "genvar"))
            genvars_.push_back(Genvar{sym(tok), false, 0});
        }
        break;
      case NodeKind::
          EventDecl:  // Verilog-A only: a Verilog-AMS design's named events belong to its digital half (src/mixed/split.cpp)
        if (c_.language != Language::VerilogA) {
          unimplemented(n);
          break;
        }
        for (uint32_t id : ast_.list(n)) {
          if (ast_.kind(NodeId(id)) != NodeKind::Ident && ast_.kind(NodeId(id)) != NodeKind::Declarator) continue;
          uint32_t tok = ast_.mainToken(NodeId(id));
          if (ast_.kind(NodeId(id)) == NodeKind::Declarator &&
              !ast_.list(NodeId(id)).empty()) {  // EXTEND: arrays of events
            unimplemented(NodeId(id));
            continue;
          }
          if (!declare(sym(tok), Entity{Entity::Event, static_cast<uint32_t>(namedEvents_.size()), tok}, "event"))
            continue;
          namedEvents_.push_back(hiddenVar(Type::Integer, NodeId(id), kNone32));
          newEvents_.push_back(namedEvents_.back());
        }
        break;
      case NodeKind::BranchDecl: branchDecl(n, NodeId(0)); break;
      case NodeKind::BranchArray:  // branch (p, n) b[l:r];  (A.2.3)
        branchDecl(ast_.lhsNode(n), ast_.rhsNode(n));
        break;
      case NodeKind::Instance: instanceDecl(n); break;
      case NodeKind::AnalogBlock:
        if (c_.ts.kind(ast_.mainToken(n) + 1) == TK::KwInitial)
          analogInitial(n);
        else
          process(ProcessKind::Analog, n, ast_.lhsNode(n), NodeId());
        break;
      case NodeKind::InitialBlock: process(ProcessKind::Initial, n, ast_.lhsNode(n), NodeId()); break;
      case NodeKind::AlwaysBlock: process(ProcessKind::Always, n, ast_.rhsNode(n), ast_.lhsNode(n)); break;
      case NodeKind::ContinuousAssign: {
        // `assign w = e;` is a process whose body is one blocking drive of a wire.
        NodeId targetNode = ast_.lhsNode(n);
        if (ast_.kind(targetNode) != NodeKind::Ident) unimplemented(targetNode);  // selects, concatenations
        Ctx c;
        c.mode = Ctx::Digital;
        HExprId value = toInt(expr(ast_.rhsNode(n), c));
        HProcess p;
        p.kind = ProcessKind::Assign;
        p.node = n;
        p.body = addStmt(HStmtKind::Error, 0, 0, 0, n);
        if (ast_.kind(targetNode) == NodeKind::Ident) {
          uint32_t tok = ast_.mainToken(targetNode);
          const Entity* e = scope_.find(sym(tok));
          if (!e)
            unknownName("signal", tok);
          else if (e->kind != Entity::Net || m_.nets[e->index].kind == NetKind::Reg ||
                   m_.nets[e->index].kind == NetKind::Analog)
            c_.diags.report(DiagId::SemaDigitalTarget, DiagSpan::token(tok))
                .arg("continuous")
                .arg(text(tok))
                .arg(e->kind != Entity::Net                   ? kindName(e->kind)
                     : m_.nets[e->index].kind == NetKind::Reg ? "reg"
                                                              : "analog net")
                .label("`assign` drives wires")
                .secondary(DiagSpan::token(e->tok), "declared here");
          else if (!isError(value))
            p.body = addStmt(HStmtKind::SignalAssign, e->index, value.v, 0, n);
        }
        m_.processes.push_back(std::move(p));
        break;
      }
      default: unimplemented(n); break;
    }
  }

  checkProvisional();
  applyNodesets();
  appendMonitorChecks();
  insertSeedInits();
  checkIndirect();
  if (c_.diags.errorCount() == errorsBefore) checkProbeBranches();  // a refused contribution would look like a read
  // An erroneous statement is left out of the program: without a diagnostic it would vanish.
  if (!c_.diags.hasErrors())
    for (uint32_t k = 0; k < m_.stmts.size(); ++k)
      if (m_.stmts.at<HModule::SKind>(k) == HStmtKind::Error &&
          ast_.kind(NodeId(m_.stmts.at<HModule::SNode>(k))) !=
              NodeKind::ContinuousAssign) {  // (one stands for a digital assignment until it is bound)
        const NodeId bad(m_.stmts.at<HModule::SNode>(k));
        c_.diags.report(DiagId::Unimplemented, span(bad))
            .arg("this construct (`" + std::string(info(ast_.kind(bad)).dumpName) + "`)");
        break;
      }
  // End-of-module checks. Attribute instances start with a `(*` token: without one in
  // the token stream there is nothing to check, and the walk over the module is skipped.
  if (c_.values.attributes) checkAttributes(node);
  if (c_.language == Language::VerilogAMS) {  // `output [3:0] q;` without a discipline: a vector of wires (IEEE 1364-2005 12.3.3)
    for (PortRange& pr : portRanges_) {
      if (pr.used) continue;
      const auto net = std::ranges::find(m_.nets, pr.name, &HNet::name);
      if (net == m_.nets.end()) continue;  // a vector already
      pr.used = true;
      busify(static_cast<uint32_t>(net - m_.nets.begin()), pr.dim);
    }
  }
  for (HNet& net : m_.nets) {
    if (net.isPort && net.dir == PortDir::Inout && net.kind == NetKind::Analog &&
        net.discipline.valid()) {  // LRM 1.3.4.1
      InternPool::DisciplineKey dk = c_.pool.discipline(net.discipline);
      if (dk.continuous && (dk.potential.valid() != dk.flow.valid()))
        c_.diags.report(DiagId::SemaWrongContext, directionOf(net))
            .arg("a net of signal-flow discipline `" + str(dk.name) + "`")
            .arg("an `inout` port")
            .label("signal-flow ports have a direction")
            .help("declare `" + str(net.name) + "` as `input` or `output`");
    }
    if (net.isPort && net.dir == PortDir::None)
      c_.diags.report(DiagId::SemaPortMissingDirection, span(net.node))
          .arg(str(net.name))
          .label("listed as a port here")
          .help("add `inout " + str(net.name) + ";` (or `input` / `output`) inside the module");
    defaultDiscipline(net);
    if (net.kind != NetKind::Unknown) continue;
    if (c_.language == Language::VerilogA) {
      if (!net.reported)
        c_.diags.report(DiagId::SemaNetNoDiscipline, span(net.node))
            .arg(str(net.name))
            .label("declared without a discipline")
            .help("declare it with a discipline, e.g. `electrical " + str(net.name) +
                  ";` after `include \"disciplines.vams\"");
    } else {
      net.kind = NetKind::Wire;  // Verilog rule: an undeclared port is a wire
    }
  }
  for (const PortRange& pr : portRanges_)
    if (!pr.used) unimplemented(pr.node);     // EXTEND: digital vector ports
  for (const auto& [port, bits] : portBits_)  // never declared as a vector
    c_.diags.report(DiagId::SemaWrongContext, span(m_.nets[bits[0].second].node))
        .arg("a bit of `" + str(Symbol(port)) + "`, which is not declared as a vector,")
        .arg("the port list")
        .label("selected in the port list");
  for (const HNet& net : m_.nets)  // LRM 3.6.4: the reference node of a continuous discipline
    if (net.ground && net.discipline.valid() && !c_.pool.discipline(net.discipline).continuous)
      c_.diags.report(DiagId::SemaWrongContext, span(net.node))
          .arg("a ground declaration")
          .arg("a net of discrete discipline `" + str(c_.pool.discipline(net.discipline).name) + "`")
          .label("ground is the reference of a continuous discipline");
  for (const HVar& v : m_.vars)
    if (!v.read && !v.output && v.function == kNone32 &&
        str(v.name).find("$mx") == std::string::npos)  // (not a cell the mixed-signal split declares)
      c_.diags.report(DiagId::SemaUnusedVariable, span(v.node))
          .arg(str(v.name))
          .label("declared here")
          .help("remove it, or check for a misspelled use");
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

}  // namespace vams
