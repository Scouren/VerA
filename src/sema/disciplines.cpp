// Natures and disciplines of a compilation unit (LRM 3.6.1, 3.6.2): analyzeGlobals.
#include "analyzer.h"

#include <algorithm>

namespace vams::sema {
namespace {

class GlobalsAnalyzer {
 public:
  GlobalsAnalyzer(SemaContext& c, HGlobals& out)
      : c_(c), ast_(c.ast), out_(out), an_(c, out, scratch_, scratchScope()) {}
  void run();

 private:
  struct Global {
    uint32_t tok;
    const char* what;
  };
  struct Nature {
    NodeId node;
    uint32_t nameTok = 0;
    int parent = -1;         // the nature it is derived from
    int root = -1;           // the base nature at the top of its derivation chain
    int ddt = -1, idt = -1;  // ddt_nature, idt_nature (-1: the nature itself)
    uint32_t ddtTok = 0, idtTok = 0;
    InternPool::NatureKey key;
    bool hasUnits = false, hasAccess = false, hasAbstol = false;
    bool done = false;
  };
  using SeenAttributes = std::vector<std::pair<uint64_t, uint32_t>>;  // (what it is, its token)

  SemaContext& c_;
  const Ast& ast_;
  HGlobals& out_;
  HModule scratch_;  // holds the expressions of attributes while they are evaluated
  Analyzer an_;
  ScopeTable<Global> names_;  // natures, disciplines and modules share one namespace
  // Every nature of the file, so that ddt_nature and idt_nature can name one declared later (disciplines.vams does).
  std::vector<Nature> natures_;
  ScopeTable<uint32_t> natureIndex_;
  ScopeTable<uint32_t> accessNames_;  // access function name -> the nature token that defines it

  TK keyword(uint32_t tok) const { return c_.ts.kind(tok); }
  int find(NodeId name) const {  // -1: no such nature
    const uint32_t* k = natureIndex_.find(an_.sym(ast_.mainToken(name)));
    return k ? static_cast<int>(*k) : -1;
  }
  bool declare(uint32_t tok, const char* what);
  void indexNatures();
  void badAttribute(DiagSpan at, std::string_view name, std::string_view want, const std::string& label);
  void unknown(const char* what, NodeId name, const char* label);
  bool givenTwice(SeenAttributes& seen, uint64_t key, uint32_t tok, const char* what);
  std::optional<double> number(NodeId value, uint32_t attrTok);
  void userAttribute(NodeId value);

  InternId boundNature(NodeId ref);
  int parentNature(NodeId ref);
  void derive(Nature& n, NodeId ref);
  void natureDecl(NodeId n);
  void natureAttribute(Nature& n, uint32_t attrTok, NodeId value);
  void accessFunction(Nature& n, uint32_t attrTok, NodeId value);
  void timeNature(int& target, uint32_t& tok, uint32_t attrTok, NodeId value);
  void checkTimeNatures();

  void disciplineDecl(NodeId n);
  InternId natureNamed(uint32_t tok);
  void checkBindings(const InternPool::DisciplineKey& key, uint32_t potentialTok, uint32_t flowTok,
                     uint32_t discreteTok);
  void overrideAttribute(InternPool::DisciplineKey& key, NodeId attr);
};

void GlobalsAnalyzer::run() {
  indexNatures();
  for (uint32_t child : ast_.list(NodeId(0))) {
    const NodeId n(child);
    const uint32_t name = ast_.mainToken(n);
    switch (ast_.kind(n)) {
      case NodeKind::Module: declare(name, "module"); break;
      case NodeKind::NatureDecl:
        if (declare(name, "nature")) natureDecl(n);
        break;
      case NodeKind::DisciplineDecl:
        if (declare(name, "discipline")) disciplineDecl(n);
        break;
      default: break;
    }
  }
  checkTimeNatures();
}

bool GlobalsAnalyzer::declare(uint32_t tok, const char* what) {
  const Symbol s = an_.sym(tok);
  if (const Global* prev = names_.find(s)) {
    c_.diags.report(DiagId::SemaRedefinition, DiagSpan::token(tok))
        .arg(what)
        .arg(an_.text(tok))
        .label("already declared")
        .secondary(DiagSpan::token(prev->tok), std::string("previous declaration, as a ") + prev->what);
    return false;
  }
  names_.insert(s, Global{tok, what});
  return true;
}

void GlobalsAnalyzer::indexNatures() {
  for (uint32_t child : ast_.list(NodeId(0))) {
    const NodeId n(child);
    if (ast_.kind(n) != NodeKind::NatureDecl || find(n) >= 0) continue;
    natureIndex_.insert(an_.sym(ast_.mainToken(n)), static_cast<uint32_t>(natures_.size()));
    Nature& nature = natures_.emplace_back();
    nature.node = n;
    nature.nameTok = ast_.mainToken(n);
  }
}

void GlobalsAnalyzer::badAttribute(DiagSpan at, std::string_view name, std::string_view want,
                                   const std::string& label) {
  c_.diags.report(DiagId::SemaBadNatureAttribute, at).arg(name).arg(want).label(label);
}

void GlobalsAnalyzer::unknown(const char* what, NodeId name, const char* label) {
  c_.diags.report(DiagId::SemaUnknownName, an_.span(name)).arg(what).arg(an_.text(ast_.mainToken(name))).label(label);
}

// LRM 3.6.1.3: an attribute is given once. `key`: which one.
bool GlobalsAnalyzer::givenTwice(SeenAttributes& seen, uint64_t key, uint32_t tok, const char* what) {
  const auto prev = std::ranges::find(seen, key, &SeenAttributes::value_type::first);
  if (prev == seen.end()) {
    seen.emplace_back(key, tok);
    return false;
  }
  c_.diags.report(DiagId::SemaRedefinition, DiagSpan::token(tok))
      .arg(what)
      .arg(an_.text(tok))
      .label("given twice")
      .secondary(DiagSpan::token(prev->second), "first given here");
  return true;
}

// The value of a numeric attribute; none after a diagnostic.
std::optional<double> GlobalsAnalyzer::number(NodeId value, uint32_t attrTok) {
  Ctx c = constantCtx();
  const HExprId e = an_.expr(value, c);
  ConstValue v;
  if (an_.isError(e)) return std::nullopt;
  if (scratch_.type(e) == Type::String) {
    badAttribute(an_.span(value), an_.text(attrTok), "a constant number", "wrong kind of value");
    return std::nullopt;
  }
  return an_.constValue(e, v) ? std::optional(v.asReal()) : std::nullopt;
}

// A user-defined attribute: any constant expression (LRM 3.6.1.3, 3.6.2.7)
void GlobalsAnalyzer::userAttribute(NodeId value) {
  Ctx c = constantCtx();
  const HExprId e = an_.expr(value, c);
  ConstValue v;
  if (!an_.isError(e) && scratch_.type(e) != Type::String) an_.constValue(e, v);
}

// ---- natures (LRM 3.6.1) -------------------------------------------------------------------

// The nature that `discipline.potential` or `discipline.flow` names; invalid after a diagnostic.
InternId GlobalsAnalyzer::boundNature(NodeId ref) {
  const NodeId base = ast_.lhsNode(ref);
  const HGlobals::Decl* d = out_.findDiscipline(an_.sym(ast_.mainToken(base)));
  if (!d) {
    unknown("discipline", base, "no discipline with this name is declared above");
    return {};
  }
  const TK which = keyword(ast_.mainToken(ref));
  if (which != TK::KwPotential && which != TK::KwFlow) {  // LRM 3.6.1.2
    badAttribute(DiagSpan::token(ast_.mainToken(ref)), "parent nature", "`potential` or `flow` of the discipline",
                 "not `potential` or `flow`");
    return {};
  }
  const InternPool::DisciplineKey dk = c_.pool.discipline(d->id);
  const InternId bound = which == TK::KwPotential ? dk.potential : dk.flow;
  if (!bound.valid())
    badAttribute(an_.span(ref), "parent nature", "a nature the discipline binds",
                 "the discipline binds no such nature");
  return bound;
}

// The nature after the colon of `nature N : parent`; -1 after a diagnostic.
int GlobalsAnalyzer::parentNature(NodeId ref) {
  if (ast_.kind(ref) == NodeKind::Ident) {
    if (const int k = find(ref); k >= 0 && natures_[k].done) return k;
    unknown("nature", ref, "no nature with this name is declared above");
    return -1;
  }
  const InternId bound = ast_.kind(ref) == NodeKind::Member ? boundNature(ref) : InternId();
  if (!bound.valid()) return -1;
  const uint32_t* k = natureIndex_.find(c_.pool.nature(bound).name);
  return k ? static_cast<int>(*k) : -1;
}

void GlobalsAnalyzer::derive(Nature& n, NodeId ref) {
  const int parent = parentNature(ref);
  if (parent < 0) return;
  const Nature& p = natures_[parent];
  n.parent = parent;
  n.root = p.root;
  n.ddt = p.ddt;
  n.idt = p.idt;
  n.key.access = p.key.access;
  n.key.units = p.key.units;
  n.key.abstol = p.key.abstol;
  if (ast_.kind(ref) == NodeKind::Member)  // the discipline may override the abstol it binds
    if (const InternId abstol = c_.pool.nature(boundNature(ref)).abstol; abstol.valid()) n.key.abstol = abstol;
  n.hasUnits = n.hasAccess = n.hasAbstol = true;
}

void GlobalsAnalyzer::natureDecl(NodeId n) {
  const int index = find(n);
  Nature& nature = natures_[index];
  nature.key.name = an_.sym(nature.nameTok);
  nature.root = index;
  SeenAttributes seen;
  for (uint32_t child : ast_.list(n)) {
    const NodeId attr(child), value = ast_.lhsNode(attr);
    if (ast_.kind(attr) != NodeKind::NatureAttr) continue;
    const uint32_t tok = ast_.mainToken(attr);
    if (keyword(tok) == TK::Colon)
      derive(nature, value);
    else if (!givenTwice(seen, an_.sym(tok).v, tok, "nature attribute"))
      natureAttribute(nature, tok, value);
  }
  const char* missing = !nature.hasUnits    ? "units"
                        : !nature.hasAccess ? "access"
                        : !nature.hasAbstol ? "abstol"
                                            : nullptr;
  if (missing)  // LRM 3.6.1.2
    c_.diags.report(DiagId::SemaNatureMissing, DiagSpan::token(nature.nameTok))
        .arg(an_.text(nature.nameTok))
        .arg(missing)
        .label("a base nature defines `units`, `access` and `abstol`");
  nature.done = true;
  out_.natures.push_back(HGlobals::Decl{nature.key.name, c_.pool.getNature(nature.key), n});
}

void GlobalsAnalyzer::natureAttribute(Nature& n, uint32_t attrTok, NodeId value) {
  const TK which = keyword(attrTok);
  if (n.parent >= 0 && (which == TK::KwUnits || which == TK::KwAccess))  // LRM 3.6.1.2
    return badAttribute(DiagSpan::token(attrTok), an_.text(attrTok),
                        "no new value: a derived nature inherits it from its parent",
                        "cannot be changed in a derived nature");
  // A wrong value is reported as such, not as a missing one.
  switch (which) {
    case TK::KwUnits:
      n.hasUnits = true;
      if (ast_.kind(value) == NodeKind::StringLit) {
        const std::string_view quoted = an_.text(ast_.mainToken(value));
        n.key.units = c_.strings.intern(quoted.substr(1, quoted.size() >= 2 ? quoted.size() - 2 : 0));
      } else if (ast_.kind(value) != NodeKind::Error) {
        badAttribute(an_.span(value), an_.text(attrTok), "a string such as \"V\"", "wrong kind of value");
      }
      break;
    case TK::KwAccess: accessFunction(n, attrTok, value); break;
    case TK::KwAbstol:
      n.hasAbstol = true;
      if (const auto v = number(value, attrTok)) n.key.abstol = c_.pool.getReal(*v);
      break;
    case TK::KwDdtNature: timeNature(n.ddt, n.ddtTok, attrTok, value); break;
    case TK::KwIdtNature: timeNature(n.idt, n.idtTok, attrTok, value); break;
    default: userAttribute(value); break;
  }
}

void GlobalsAnalyzer::accessFunction(Nature& n, uint32_t attrTok, NodeId value) {
  n.hasAccess = true;
  if (ast_.kind(value) == NodeKind::Error) return;
  if (ast_.kind(value) != NodeKind::Ident)
    return badAttribute(an_.span(value), an_.text(attrTok), "an identifier such as `V`", "wrong kind of value");
  n.key.access = an_.sym(ast_.mainToken(value));
  const uint32_t* prev = accessNames_.find(n.key.access);
  if (!prev) return accessNames_.insert(n.key.access, n.nameTok);
  c_.diags
      .report(DiagId::SemaRedefinition, an_.span(value))  // LRM 3.6.1.2: access names are unique
      .arg("access function")
      .arg(an_.text(ast_.mainToken(value)))
      .label("another nature already uses this access function")
      .secondary(DiagSpan::token(*prev), "that nature");
}

// ddt_nature or idt_nature
void GlobalsAnalyzer::timeNature(int& target, uint32_t& tok, uint32_t attrTok, NodeId value) {
  if (ast_.kind(value) == NodeKind::Error) return;
  if (ast_.kind(value) != NodeKind::Ident)
    return badAttribute(an_.span(value), an_.text(attrTok), "the name of a nature", "wrong kind of value");
  const int k = find(value);
  if (k < 0) return unknown("nature", value, "no nature with this name");
  target = k;
  tok = ast_.mainToken(value);
}

// ddt_nature and idt_nature of a derived nature: related to (derived from the same base
// nature as) the parent's; a nature without one counts as its own (LRM 3.6.1.2).
void GlobalsAnalyzer::checkTimeNatures() {
  for (const Nature& n : natures_) {
    if (!n.done || n.parent < 0) continue;
    auto check = [&](int own, uint32_t tok, int ofParent, const std::string& name) {
      if (tok == 0 || own < 0 || !natures_[own].done) return;
      if (natures_[own].root == natures_[ofParent >= 0 ? ofParent : n.parent].root) return;
      badAttribute(DiagSpan::token(tok), name, "a nature related to the parent's " + name,
                   "not derived from the same base nature");
    };
    check(n.ddt, n.ddtTok, natures_[n.parent].ddt, "ddt_nature");
    check(n.idt, n.idtTok, natures_[n.parent].idt, "idt_nature");
  }
}

// ---- disciplines (LRM 3.6.2) ---------------------------------------------------------------

void GlobalsAnalyzer::disciplineDecl(NodeId n) {
  InternPool::DisciplineKey key;
  key.name = an_.sym(ast_.mainToken(n));
  uint32_t potentialTok = 0, flowTok = 0, discreteTok = 0;
  std::vector<NodeId> overrides;
  SeenAttributes seen;
  for (uint32_t child : ast_.list(n)) {
    const NodeId item(child);
    const uint32_t tok = ast_.mainToken(item);
    if (ast_.kind(item) == NodeKind::NatureAttr) {
      const bool ofNature = tok >= 2 && keyword(tok - 1) == TK::Dot;  // `potential.abstol = ...`
      const uint64_t nature = !ofNature ? 0 : keyword(tok - 2) == TK::KwPotential ? 1 : 2;
      if (givenTwice(seen, nature << 32 | an_.sym(tok).v, tok, "discipline attribute")) continue;
      if (ofNature)
        overrides.push_back(item);
      else
        userAttribute(ast_.lhsNode(item));
      continue;
    }
    if (ast_.kind(item) != NodeKind::DisciplineItem) continue;
    const uint32_t valueTok = ast_.lhs(item);
    if (keyword(tok) == TK::KwDomain) {
      key.continuous = keyword(valueTok) == TK::KwContinuous;
      if (!key.continuous) discreteTok = valueTok;
      continue;
    }
    const InternId nature = natureNamed(valueTok);
    if (!nature.valid()) continue;
    const bool potential = keyword(tok) == TK::KwPotential;
    uint32_t& bound = potential ? potentialTok : flowTok;
    if (bound != 0) {  // LRM 3.6.2.1: a discipline binds one nature as each
      c_.diags.report(DiagId::SemaRedefinition, DiagSpan::token(valueTok))
          .arg(potential ? "potential nature" : "flow nature")
          .arg(an_.text(valueTok))
          .label("the discipline binds another already")
          .secondary(DiagSpan::token(bound), "bound here");
      continue;
    }
    bound = valueTok;
    (potential ? key.potential : key.flow) = nature;
  }
  checkBindings(key, potentialTok, flowTok, discreteTok);
  for (NodeId attr : overrides) overrideAttribute(key, attr);
  out_.disciplines.push_back(HGlobals::Decl{key.name, c_.pool.getDiscipline(key), n});
}

InternId GlobalsAnalyzer::natureNamed(uint32_t tok) {
  if (const HGlobals::Decl* d = out_.findNature(an_.sym(tok))) return d->id;
  auto b = c_.diags.report(DiagId::SemaUnknownName, DiagSpan::token(tok));
  b.arg("nature").arg(an_.text(tok)).label("no nature with this name is declared above");
  std::vector<std::string_view> names;
  for (const HGlobals::Decl& d : out_.natures) names.push_back(c_.strings.str(d.name));
  if (const std::string guess = closest(an_.text(tok), names); !guess.empty())
    b.help("a similar name exists: `" + guess + "`");
  return {};
}

void GlobalsAnalyzer::checkBindings(const InternPool::DisciplineKey& key, uint32_t potentialTok, uint32_t flowTok,
                                    uint32_t discreteTok) {
  if (discreteTok != 0 && !key.continuous && (key.potential.valid() || key.flow.valid()))
    badAttribute(DiagSpan::token(discreteTok), "domain", "`continuous` for a discipline that binds natures",
                 "a discrete discipline binds no potential or flow nature (LRM 3.6.2.2)");
  if (key.potential.valid() && key.potential == key.flow)  // LRM 3.6.2.3
    c_.diags.report(DiagId::SemaBadNatureAttribute, DiagSpan::token(flowTok))
        .arg("flow")
        .arg("a nature other than the potential nature")
        .label("the same nature is bound as potential and as flow")
        .secondary(DiagSpan::token(potentialTok), "bound as potential here");
}

// LRM 3.6.2.5: `potential.abstol = ...` changes the nature as this discipline binds it. A user attribute is read where
// it is used (Analyzer::declaredAttribute).
void GlobalsAnalyzer::overrideAttribute(InternPool::DisciplineKey& key, NodeId attr) {
  const uint32_t tok = ast_.mainToken(attr);
  const bool potential = keyword(tok - 2) == TK::KwPotential;
  const std::string which = potential ? "potential" : "flow";
  InternId& bound = potential ? key.potential : key.flow;
  if (!bound.valid())
    return badAttribute(DiagSpan::token(tok - 2), which, "a nature bound by this discipline",
                        "the discipline binds no " + which + " nature");
  if (keyword(tok) == TK::KwUnits || keyword(tok) == TK::KwAccess)
    return badAttribute(DiagSpan::token(tok), an_.text(tok),
                        "no new value: a discipline can override `abstol` and user attributes", "cannot be overridden");
  if (keyword(tok) != TK::KwAbstol) return;
  InternPool::NatureKey nature = c_.pool.nature(bound);
  if (const auto v = number(ast_.lhsNode(attr), tok)) nature.abstol = c_.pool.getReal(*v);
  bound = c_.pool.getNature(nature);
}

}  // namespace
}  // namespace vams::sema

namespace vams {

void analyzeGlobals(SemaContext& ctx, HGlobals& out) {
  ScratchScope temporaries;
  out.natures.clear();
  out.disciplines.clear();
  if (ctx.ast.size() != 0) sema::GlobalsAnalyzer(ctx, out).run();
}

}  // namespace vams
