// The walk over the hierarchy, once for each part of a flat module: parameters, nets, other declarations,
// behaviour.
#include "flattener.h"

#include <functional>

namespace vams::hier {

// ---- declarations ----------------------------------------------------------------------------------
void Flattener::netDecl(uint32_t obj, uint32_t locTok) {
  const elab::Decl& o = d.objects[obj];
  Symbol disc = o.discipline;
  if (Symbol cd = netClassDisc(obj); cd.valid()) disc = cd;
  if (disc.valid()) name(c.strings.str(disc), locTok);
  // no discipline anywhere: sema reports the uses
  else if (c.language == Language::VerilogA)
    return;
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
  // The header, `parameter real [range]`, and the declarations it is of.
  const std::span<const uint32_t> parts = ast.list(g);
  const auto isDecl = [&](uint32_t p) {
    return ast.kind(NodeId(p)) == NodeKind::ParamDecl;
  };
  const auto head = static_cast<size_t>(std::ranges::find_if(parts, isDecl) - parts.begin());
  if (head == parts.size()) return;
  uint32_t headA = ast.mainToken(g), headB = ast.mainToken(NodeId(parts[head])) - 1;
  for (uint32_t p : parts.subspan(head)) {
    if (!isDecl(p)) continue;
    const NodeId pd(p);
    uint32_t nameTok = ast.mainToken(pd);
    elab::Entity e = d.member(scope, el.tokSym(nameTok));
    if (e.kind != elab::Entity::Param) continue;  // the elaborator reported it
    const elab::Param& prm = d.params[e.id];
    repl_.clear();
    for (uint32_t h : parts.first(head)) collect(h, scope);
    if (item) declAttributes(item);
    emitRange(headA, headB);
    repl_.clear();
    name(paramSym(e.id), nameTok);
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
      auto [a, b] = extents_.expression(valueNode);
      bool drawn = false;  // a random draw (a paramset statement's $arandom, $rdist_*): the elaborator's value
      for (uint32_t t = a; t <= b && !drawn; ++t)
        drawn =
            ts.kind(t) == TK::SystemIdentifier && (el.tokText(t) == "$arandom" || el.tokText(t).starts_with("$rdist_"));
      // A defparam reached after its target (12.8.1 b) gives the value it had then: the
      // value's own parameters may be declared after the target in the flat module.
      // A paramset's or instance's value naming a parameter hierarchically (`h01_lib.tox`,
      // LRM 6.7.1:1002) is the elaborated value: the flat module has no such name.
      bool hier = false;
      if (prm.source != elab::Param::Default && prm.source != elab::Param::Defparam && ast.mayHave(NodeKind::Member)) {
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
        else if (prm.isString)
          stringLit(textOf(prm.value), nameTok);
        else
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

void Flattener::walkInstance(uint32_t scope, uint32_t node, Pass pass) {
  const NodeId n(node);
  if (d.udpDefs.count(el.tokSym(ast.mainToken(n)).v)) {  // a UDP instance: digital behaviour, for sema
    if (pass == Pass::Behaviour) copyNode(node, scope, extents_.itemStart(node), extents_.itemEnd(node));
    return;
  }
  const uint32_t body = ast.rhs(n);
  const bool several = ast.kind(NodeId(body)) == NodeKind::InstanceBodies;
  for (uint32_t b : several ? ast.list(NodeId(body)) : std::span(&body, 1)) {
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
}

void Flattener::walkNetDecl(uint32_t scope, uint32_t item, Pass pass, bool isTopScope) {
  const uint32_t node = el.unwrap(item);
  const NodeId n(node);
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
    emitRange(extents_.itemStart(node), extents_.itemEnd(node));
    repl_.clear();
  }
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
        copyNode(node, scope, extents_.itemStart(node), extents_.itemEnd(node));
      }
      return;
    case NodeKind::NetDecl: walkNetDecl(scope, item, pass, isTopScope); return;
    case NodeKind::WireDecl:
      if (ts.kind(ast.mainToken(n)) == TK::KwReg) {
        if (pass == Pass::Decls) copyNode(node, scope, extents_.itemStart(node), extents_.itemEnd(node));
      } else if (pass == Pass::Nets && isTopScope) {
        copyNode(node, scope, extents_.itemStart(node), extents_.itemEnd(node));
      }
      return;
    case NodeKind::VarDecl:
    case NodeKind::BranchDecl:  // `branch (p, n) a, b;` is one item per name: the first copies the whole list
    case NodeKind::BranchArray:
      if (pass == Pass::Decls && ts.kind(ast.mainToken(n) - 1) != TK::Comma) {
        repl_.clear();
        collect(node, scope);
        const uint32_t end = extents_.itemEnd(node);
        for (uint32_t t = ast.mainToken(n) + 2; t < end && ts.kind(t) == TK::Identifier && ts.kind(t - 1) == TK::Comma;
             t += 2)
          resolveIdent(scope, t);
        if (isTopScope && ast.kind(n) == NodeKind::VarDecl) declAttributes(item);
        emitRange(extents_.itemStart(node), end);
        repl_.clear();
      }
      return;
    case NodeKind::FunctionDecl:
    case NodeKind::TaskDecl:
    case NodeKind::EventDecl:
      if (pass == Pass::Decls) copyNode(node, scope, extents_.itemStart(node), extents_.itemEnd(node));
      return;
    case NodeKind::Instance: walkInstance(scope, node, pass); return;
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
      if (pass == Pass::Params && isTopScope) copyNode(node, scope, extents_.itemStart(node), extents_.itemEnd(node));
      return;
    default:  // behaviour: analog blocks, processes, and what sema reports
      if (pass == Pass::Behaviour) {
        inAnalog_ = ast.kind(n) == NodeKind::AnalogBlock;
        if (inAnalog_) origins.emplace_back(out_->size(), scope);
        copyNode(node, scope, extents_.itemStart(node), extents_.itemEnd(node));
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
      if (pass == Pass::Decls) copyNode(n, scope, extents_.itemStart(n), extents_.itemEnd(n));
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
    copyNode(n, scope, extents_.itemStart(n), extents_.statementEnd(n));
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

}  // namespace vams::hier
