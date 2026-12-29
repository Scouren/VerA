// Natures and disciplines of a compilation unit (LRM 3.6.1, 3.6.2): analyzeGlobals.
#include "analyzer.h"

namespace vams {

using namespace sema;

void analyzeGlobals(SemaContext& ctx, HGlobals& out) {
  ScratchScope temporaries;
  const Ast& ast = ctx.ast;
  out.natures.clear();
  out.disciplines.clear();
  if (ast.size() == 0) return;
  HModule scratch;  // holds the expressions of nature attributes while they are evaluated
  Analyzer an(ctx, out, scratch, sema::scratchScope());
  struct Global {
    uint32_t tok;
    const char* what;
  };
  ScopeTable<Global> names;  // natures, disciplines and modules share one namespace
  auto declare = [&](uint32_t tok, const char* what) {
    Symbol s = an.sym(tok);
    if (const Global* prev = names.find(s)) {
      ctx.diags.report(DiagId::SemaRedefinition, DiagSpan::token(tok))
          .arg(what)
          .arg(an.text(tok))
          .label("already declared")
          .secondary(DiagSpan::token(prev->tok), std::string("previous declaration, as a ") + prev->what);
      return false;
    }
    names.insert(s, Global{tok, what});
    return true;
  };

  // ---- natures (LRM 3.6.1) -----------------------------------------------------------------
  // Every nature of the file by name, so that ddt_nature and idt_nature can name one
  // declared later (disciplines.vams does).
  struct NatureInfo {
    NodeId node;
    uint32_t nameTok = 0;
    int parent = -1;         // the nature it is derived from
    int root = -1;           // the base nature at the top of its derivation chain
    int ddt = -1, idt = -1;  // ddt_nature, idt_nature (-1: the nature itself)
    uint32_t ddtTok = 0, idtTok = 0;
    InternPool::NatureKey key;
    bool done = false;
  };
  std::vector<NatureInfo> natInfo;
  ScopeTable<uint32_t> natIndex;
  for (uint32_t child : ast.list(NodeId(0)))
    if (ast.kind(NodeId(child)) == NodeKind::NatureDecl && !natIndex.find(an.sym(ast.mainToken(NodeId(child))))) {
      natIndex.insert(an.sym(ast.mainToken(NodeId(child))), static_cast<uint32_t>(natInfo.size()));
      NatureInfo ni;
      ni.node = NodeId(child);
      ni.nameTok = ast.mainToken(NodeId(child));
      natInfo.push_back(ni);
    }
  ScopeTable<uint32_t> accessNames;  // access function name -> the nature token that defines it
  // The nature a parent expression names: `n` or `discipline.potential` / `discipline.flow`.
  auto parentNature = [&](NodeId value) -> int {
    if (ast.kind(value) == NodeKind::Ident) {
      const uint32_t* k = natIndex.find(an.sym(ast.mainToken(value)));
      if (k && natInfo[*k].done) return static_cast<int>(*k);
      ctx.diags.report(DiagId::SemaUnknownName, an.span(value))
          .arg("nature")
          .arg(an.text(ast.mainToken(value)))
          .label("no nature with this name is declared above");
      return -1;
    }
    if (ast.kind(value) == NodeKind::Member) {
      NodeId base = ast.lhsNode(value);
      const HGlobals::Decl* d = out.findDiscipline(an.sym(ast.mainToken(base)));
      TK which = ctx.ts.kind(ast.mainToken(value));
      if (!d) {
        ctx.diags.report(DiagId::SemaUnknownName, an.span(base))
            .arg("discipline")
            .arg(an.text(ast.mainToken(base)))
            .label("no discipline with this name is declared above");
        return -1;
      }
      if (which != TK::KwPotential && which != TK::KwFlow) {  // LRM 3.6.1.2
        ctx.diags.report(DiagId::SemaBadNatureAttribute, DiagSpan::token(ast.mainToken(value)))
            .arg("parent nature")
            .arg("`potential` or `flow` of the discipline")
            .label("not `potential` or `flow`");
        return -1;
      }
      InternPool::DisciplineKey dk = ctx.pool.discipline(d->id);
      InternId nat = which == TK::KwPotential ? dk.potential : dk.flow;
      if (!nat.valid()) {
        ctx.diags.report(DiagId::SemaBadNatureAttribute, an.span(value))
            .arg("parent nature")
            .arg("a nature the discipline binds")
            .label("the discipline binds no such nature");
        return -1;
      }
      Symbol natName = ctx.pool.nature(nat).name;
      for (size_t k = 0; k < natInfo.size(); ++k)
        if (natInfo[k].done && natInfo[k].key.name == natName) {
          return static_cast<int>(k);
        }
      return -1;
    }
    return -1;
  };
  auto natureDecl = [&](NodeId n) {
    uint32_t idx = *natIndex.find(an.sym(ast.mainToken(n)));
    NatureInfo& ni = natInfo[idx];
    if (ni.node != n) return;  // a second declaration of the same name: already reported
    ni.key.name = an.sym(ni.nameTok);
    ni.root = static_cast<int>(idx);
    bool hasUnits = false, hasAccess = false, hasAbstol = false;
    ScopeTable<uint32_t> seen;  // attribute names given
    InternId parentAbstol;
    for (uint32_t a : ast.list(n)) {
      NodeId attr(a), value = ast.lhsNode(attr);
      if (ast.kind(attr) != NodeKind::NatureAttr) continue;
      uint32_t attrTok = ast.mainToken(attr);
      if (ctx.ts.kind(attrTok) == TK::Colon) {  // derived nature
        int p = parentNature(value);
        if (p < 0) continue;
        if (ast.kind(value) == NodeKind::Member) {  // the discipline may override the abstol it binds
          NodeId base = ast.lhsNode(value);
          InternPool::DisciplineKey dk = ctx.pool.discipline(out.findDiscipline(an.sym(ast.mainToken(base)))->id);
          InternId nat = ctx.ts.kind(ast.mainToken(value)) == TK::KwPotential ? dk.potential : dk.flow;
          parentAbstol = ctx.pool.nature(nat).abstol;
        }
        ni.parent = p;
        ni.root = natInfo[p].root;
        ni.key.access = natInfo[p].key.access;
        ni.key.units = natInfo[p].key.units;
        ni.key.abstol = parentAbstol.valid() ? parentAbstol : natInfo[p].key.abstol;
        ni.ddt = natInfo[p].ddt;
        ni.idt = natInfo[p].idt;
        hasUnits = hasAccess = hasAbstol = true;
        continue;
      }
      Symbol attrName = an.sym(attrTok);
      if (const uint32_t* prev = seen.find(attrName)) {  // LRM 3.6.1.3
        ctx.diags.report(DiagId::SemaRedefinition, DiagSpan::token(attrTok))
            .arg("nature attribute")
            .arg(an.text(attrTok))
            .label("given twice")
            .secondary(DiagSpan::token(*prev), "first given here");
        continue;
      }
      seen.insert(attrName, attrTok);
      auto bad = [&](const char* want) {
        if (ast.kind(value) != NodeKind::Error)
          ctx.diags.report(DiagId::SemaBadNatureAttribute, an.span(value))
              .arg(an.text(attrTok))
              .arg(want)
              .label("wrong kind of value");
      };
      auto immutable = [&]() {  // LRM 3.6.1.2: a derived nature keeps the units and the access of its parent
        ctx.diags.report(DiagId::SemaBadNatureAttribute, DiagSpan::token(attrTok))
            .arg(an.text(attrTok))
            .arg("no new value: a derived nature inherits it from its parent")
            .label("cannot be changed in a derived nature");
      };
      auto natureRef = [&](int& target, uint32_t& tokOut) {
        if (ast.kind(value) != NodeKind::Ident) return bad("the name of a nature");
        const uint32_t* k = natIndex.find(an.sym(ast.mainToken(value)));
        if (!k) {
          ctx.diags.report(DiagId::SemaUnknownName, an.span(value))
              .arg("nature")
              .arg(an.text(ast.mainToken(value)))
              .label("no nature with this name");
          return;
        }
        target = static_cast<int>(*k);
        tokOut = ast.mainToken(value);
      };
      switch (ctx.ts.kind(attrTok)) {
        case TK::KwUnits:
          if (ni.parent >= 0) {
            immutable();
          } else if (ast.kind(value) == NodeKind::StringLit) {
            std::string_view t = an.text(ast.mainToken(value));
            ni.key.units = ctx.strings.intern(t.substr(1, t.size() >= 2 ? t.size() - 2 : 0));
            hasUnits = true;
          } else {
            hasUnits = true;
            bad("a string such as \"V\"");
          }
          break;
        case TK::KwAccess:
          if (ni.parent >= 0) {
            immutable();
          } else if (ast.kind(value) == NodeKind::Ident) {
            ni.key.access = an.sym(ast.mainToken(value));
            hasAccess = true;
            if (const uint32_t* prev = accessNames.find(ni.key.access))  // LRM 3.6.1.2: access names are unique
              ctx.diags.report(DiagId::SemaRedefinition, an.span(value))
                  .arg("access function")
                  .arg(an.text(ast.mainToken(value)))
                  .label("another nature already uses this access function")
                  .secondary(DiagSpan::token(*prev), "that nature");
            else
              accessNames.insert(ni.key.access, ni.nameTok);
          } else
            bad("an identifier such as `V`");
          break;
        case TK::KwAbstol: {
          Ctx c;
          c.mode = Ctx::Constant;
          HExprId e = an.expr(value, c);
          ConstValue v;
          hasAbstol = true;  // a wrong value is reported as such, not as a missing one
          if (!an.isError(e) && scratch.type(e) == Type::String)
            bad("a constant number");
          else if (an.constValue(e, v))
            ni.key.abstol = ctx.pool.getReal(v.asReal());
          break;
        }
        case TK::KwDdtNature: natureRef(ni.ddt, ni.ddtTok); break;
        case TK::KwIdtNature: natureRef(ni.idt, ni.idtTok); break;
        default: {  // a user-defined attribute: any constant expression (LRM 3.6.1.3)
          Ctx c;
          c.mode = Ctx::Constant;
          HExprId e = an.expr(value, c);
          if (!an.isError(e) && scratch.type(e) != Type::String) {
            ConstValue v;
            an.constValue(e, v);
          }
          break;
        }
      }
    }
    if (ni.parent < 0) {  // LRM 3.6.1.2: a base nature defines units, access and abstol
      const char* missing = !hasUnits ? "units" : !hasAccess ? "access" : !hasAbstol ? "abstol" : nullptr;
      if (missing)
        ctx.diags.report(DiagId::SemaNatureMissing, DiagSpan::token(ni.nameTok))
            .arg(an.text(ni.nameTok))
            .arg(missing)
            .label("a base nature defines `units`, `access` and `abstol`");
    }
    ni.done = true;
    out.natures.push_back(HGlobals::Decl{ni.key.name, ctx.pool.getNature(ni.key), n});
  };
  // ddt_nature / idt_nature of a derived nature: related to (derived from the same base
  // nature as) the parent's; a nature without one counts as its own (LRM 3.6.1.2).
  auto checkTimeNatures = [&]() {
    for (NatureInfo& ni : natInfo) {
      if (!ni.done || ni.parent < 0) continue;
      const NatureInfo& p = natInfo[ni.parent];
      auto related = [&](int child, int parentTarget, int parentSelf) {
        int want = parentTarget >= 0 ? parentTarget : parentSelf;
        int c = child;
        return natInfo[c].root == natInfo[want].root;
      };
      if (ni.ddtTok && ni.ddt >= 0 && natInfo[ni.ddt].done && !related(ni.ddt, p.ddt, ni.parent))
        ctx.diags.report(DiagId::SemaBadNatureAttribute, DiagSpan::token(ni.ddtTok))
            .arg("ddt_nature")
            .arg("a nature related to the parent's ddt_nature")
            .label("not derived from the same base nature");
      if (ni.idtTok && ni.idt >= 0 && natInfo[ni.idt].done && !related(ni.idt, p.idt, ni.parent))
        ctx.diags.report(DiagId::SemaBadNatureAttribute, DiagSpan::token(ni.idtTok))
            .arg("idt_nature")
            .arg("a nature related to the parent's idt_nature")
            .label("not derived from the same base nature");
    }
  };

  // ---- disciplines (LRM 3.6.2) --------------------------------------------------------------
  auto disciplineDecl = [&](NodeId n) {
    InternPool::DisciplineKey key;
    key.name = an.sym(ast.mainToken(n));
    uint32_t potTok = 0, flowTok = 0;
    struct Override {
      uint32_t attrTok;
      NodeId value;
    };
    std::vector<Override> overrides;
    std::vector<std::pair<uint64_t, uint32_t>> seen;  // (which nature << 32 | attribute name, token)
    uint32_t domainTok = 0;                           // `domain discrete`
    for (uint32_t i : ast.list(n)) {
      NodeId item(i);
      if (ast.kind(item) == NodeKind::NatureAttr) {
        uint32_t attrTok = ast.mainToken(item);
        bool isOverride = attrTok >= 2 && ctx.ts.kind(attrTok - 1) == TK::Dot;
        uint64_t nameKey =
            (isOverride ? uint64_t(ctx.ts.kind(attrTok - 2) == TK::KwPotential ? 1 : 2) << 32 : 0) | an.sym(attrTok).v;
        auto prev = std::find_if(seen.begin(), seen.end(), [&](const auto& e) { return e.first == nameKey; });
        if (prev != seen.end()) {
          ctx.diags.report(DiagId::SemaRedefinition, DiagSpan::token(attrTok))
              .arg("discipline attribute")
              .arg(an.text(attrTok))
              .label("given twice")
              .secondary(DiagSpan::token(prev->second), "first given here");
          continue;
        }
        seen.emplace_back(nameKey, attrTok);
        if (isOverride) {
          overrides.push_back(Override{attrTok, ast.lhsNode(item)});
          continue;
        }
        Ctx c;  // a user-defined attribute: a constant expression (LRM 3.6.2.7)
        c.mode = Ctx::Constant;
        HExprId e = an.expr(ast.lhsNode(item), c);
        if (!an.isError(e) && scratch.type(e) != Type::String) {
          ConstValue v;
          an.constValue(e, v);
        }
        continue;
      }
      if (ast.kind(item) != NodeKind::DisciplineItem) continue;
      uint32_t valueTok = ast.lhs(item);
      TK what = ctx.ts.kind(ast.mainToken(item));
      if (what == TK::KwDomain) {
        key.continuous = ctx.ts.kind(valueTok) == TK::KwContinuous;
        if (!key.continuous) domainTok = valueTok;
        continue;
      }
      const HGlobals::Decl* nat = out.findNature(an.sym(valueTok));
      if (!nat) {
        auto b = ctx.diags.report(DiagId::SemaUnknownName, DiagSpan::token(valueTok));
        b.arg("nature").arg(an.text(valueTok)).label("no nature with this name is declared above");
        std::vector<std::string_view> cands;
        for (const HGlobals::Decl& d : out.natures) cands.push_back(ctx.strings.str(d.name));
        std::string guess = closest(an.text(valueTok), cands);
        if (!guess.empty()) b.help("a similar name exists: `" + guess + "`");
        continue;
      }
      if (const uint32_t first =
              what == TK::KwPotential ? potTok : flowTok) {  // LRM 3.6.2.1: a discipline binds one nature as each
        ctx.diags.report(DiagId::SemaRedefinition, DiagSpan::token(valueTok))
            .arg(what == TK::KwPotential ? "potential nature" : "flow nature")
            .arg(an.text(valueTok))
            .label("the discipline binds another already")
            .secondary(DiagSpan::token(first), "bound here");
        continue;
      }
      (what == TK::KwPotential ? key.potential : key.flow) = nat->id;
      (what == TK::KwPotential ? potTok : flowTok) = valueTok;
    }
    if (domainTok && !key.continuous && (key.potential.valid() || key.flow.valid()))  // LRM 3.6.2.2
      ctx.diags.report(DiagId::SemaBadNatureAttribute, DiagSpan::token(domainTok))
          .arg("domain")
          .arg("`continuous` for a discipline that binds natures")
          .label("a discrete discipline binds no potential or flow nature (LRM 3.6.2.2)");
    if (key.potential.valid() && key.potential == key.flow)  // LRM 3.6.2.3
      ctx.diags.report(DiagId::SemaBadNatureAttribute, DiagSpan::token(flowTok))
          .arg("flow")
          .arg("a nature other than the potential nature")
          .label("the same nature is bound as potential and as flow")
          .secondary(DiagSpan::token(potTok), "bound as potential here");
    for (const Override& o : overrides) {  // LRM 3.6.2.5: `potential.abstol = ...` changes the bound nature
      bool pot = ctx.ts.kind(o.attrTok - 2) == TK::KwPotential;
      InternId& nat = pot ? key.potential : key.flow;
      if (!nat.valid()) {
        ctx.diags.report(DiagId::SemaBadNatureAttribute, DiagSpan::token(o.attrTok - 2))
            .arg(pot ? "potential" : "flow")
            .arg("a nature bound by this discipline")
            .label(std::string("the discipline binds no ") + (pot ? "potential" : "flow") + " nature");
        continue;
      }
      InternPool::NatureKey nk = ctx.pool.nature(nat);
      if (ctx.ts.kind(o.attrTok) == TK::KwAbstol) {
        Ctx c;
        c.mode = Ctx::Constant;
        HExprId e = an.expr(o.value, c);
        ConstValue v;
        if (an.constValue(e, v) && v.isNumeric()) nk.abstol = ctx.pool.getReal(v.asReal());
        nat = ctx.pool.getNature(nk);
      } else if (ctx.ts.kind(o.attrTok) == TK::KwUnits || ctx.ts.kind(o.attrTok) == TK::KwAccess) {
        ctx.diags.report(DiagId::SemaBadNatureAttribute, DiagSpan::token(o.attrTok))
            .arg(an.text(o.attrTok))
            .arg("no new value: a discipline can override `abstol` and user attributes")
            .label("cannot be overridden");
      }
    }
    out.disciplines.push_back(HGlobals::Decl{key.name, ctx.pool.getDiscipline(key), n});
  };

  for (uint32_t child : ast.list(NodeId(0))) {
    NodeId n(child);
    uint32_t nameTok = ast.mainToken(n);
    switch (ast.kind(n)) {
      case NodeKind::Module: declare(nameTok, "module"); break;
      case NodeKind::NatureDecl: {
        if (!declare(nameTok, "nature")) break;
        natureDecl(n);
        break;
      }
      case NodeKind::DisciplineDecl: {
        if (!declare(nameTok, "discipline")) break;
        disciplineDecl(n);
        break;
      }
      default: break;
    }
  }
  checkTimeNatures();
}

}  // namespace vams
