// Ports, nets, vector nets, ground nets, nodesets and branches (LRM 3.6, 3.12, 6.5), and the default discipline of
// a net that is declared without one (10.2).
//
// A branch over a vector terminal (a vector net or a part of one) is a vector branch, one scalar branch per
// element, indexed from 0 unless a range is given (3.12); with a scalar terminal the scalar end is shared. A
// branch array `b[l:r]` over scalar terminals is r-l+1 branches over the one pair. The elements are made when
// they are first named (`V(b[i])`), as branches `b[i]`.
#include "analyzer.h"

#include <algorithm>
#include "vams/hier/flatten.h"
#include "vams/source/file_table.h"

namespace vams::sema {

// LRM 3.11.1: two disciplines are compatible when their potential natures are, and their
// flow natures are (each absent from both, or of the same units: 3.11.1's units rule).
bool Analyzer::compatibleDisciplines(InternId a, InternId b) const {
  if (a == b) return true;
  if (!a.valid() || !b.valid()) return false;
  InternPool::DisciplineKey x = c_.pool.discipline(a), y = c_.pool.discipline(b);
  if (x.continuous != y.continuous) return false;
  auto natures = [&](InternId p, InternId q) {
    if (p.valid() != q.valid()) return false;
    if (!p.valid()) return true;
    return p == q || c_.pool.nature(p).units == c_.pool.nature(q).units;
  };
  return natures(x.potential, y.potential) && natures(x.flow, y.flow);
}

// `default_discipline (Verilog-AMS 10.2): a net declared without a discipline (not
// declared at all, or declared `wire`) takes the default in force where it is declared:
// the one qualified by its net type, else the unqualified one. The bare directive and
// `resetall clear every default. True if it gave the net a discipline.
bool Analyzer::defaultDiscipline(HNet& net) {
  if (net.discipline.valid() || (net.kind != NetKind::Unknown && net.kind != NetKind::Wire) || !net.node.valid())
    return false;
  if (std::ranges::find(c_.ts.marks, TokenStream::Mark::DefaultDiscipline, &TokenStream::Mark::kind) ==
      c_.ts.marks.end())
    return false;
  uint32_t tok = ast_.mainToken(net.node);
  std::string_view netType;  // the net type keyword of its declaration (`tri q;`), if any
  if (net.kind == NetKind::Wire && m_.node.valid()) {
    if (!netTypes_) {
      netTypes_.emplace();
      for (uint32_t item : ast_.list(m_.node)) {
        const NodeId w = unwrap(NodeId(item));
        if (ast_.kind(w) != NodeKind::WireDecl || !isKeyword(c_.ts.kind(ast_.mainToken(w)))) continue;
        for (uint32_t x : ast_.list(w))
          if (ast_.kind(NodeId(x)) == NodeKind::Ident || ast_.kind(NodeId(x)) == NodeKind::Declarator)
            (*netTypes_)[sym(ast_.mainToken(NodeId(x))).v] = ast_.mainToken(w);
      }
    }
    if (const auto at = netTypes_->find(net.name.v); at != netTypes_->end())
      tok = at->second, netType = kTokenInfo[idx(c_.ts.kind(tok))].spelling;
  }
  std::string name = defaultDisciplineAt(
      c_.ts, tok,
      net.kind == NetKind::Wire ? (netType.empty() ? std::string_view("wire") : netType) : std::string_view());
  if (name.empty()) return false;
  const HGlobals::Decl* d = g_.findDiscipline(c_.strings.intern(name));
  if (!d) return false;
  net.kind = NetKind::Analog;
  net.discipline = d->id;
  return true;
}

// The name of a port in its direction declaration (`inout p;`), or where the port list has it.
DiagSpan Analyzer::directionOf(const HNet& net) const {
  for (uint32_t item : ast_.list(m_.node)) {
    NodeId d = unwrap(NodeId(item));
    if (ast_.kind(d) != NodeKind::PortDecl) continue;
    for (uint32_t x : ast_.list(d))
      if (ast_.kind(NodeId(x)) == NodeKind::Ident && c_.strings.find(text(ast_.mainToken(NodeId(x)))) == net.name)
        return span(NodeId(x));
  }
  return span(net.node);
}

bool Analyzer::digitalNet(const HNet& net) const {
  return net.kind == NetKind::Wire || net.kind == NetKind::Reg ||
         (net.kind == NetKind::Unknown && c_.language != Language::VerilogA);
}

std::string Analyzer::accessHelp(const HNet& net) const {
  if (!net.discipline.valid()) return "write `V(" + str(net.name) + ")` for its potential";
  InternPool::DisciplineKey d = c_.pool.discipline(net.discipline);
  std::string pot = d.potential.valid() ? str(c_.pool.nature(d.potential).access) : "V";
  std::string flow = d.flow.valid() ? str(c_.pool.nature(d.flow).access) : "I";
  return "write `" + pot + "(" + str(net.name) + ")` for its potential or `" + flow + "(" + str(net.name) +
         ")` for its flow";
}

// The port net of a port branch `<p>`, or `<p[i]>` of one bit of a vector port (kNone32 after a diagnostic).
uint32_t Analyzer::portBranchNet(NodeId pb) {
  const uint32_t tok = ast_.mainToken(pb);
  const Entity* e = scope_.find(sym(tok));
  uint32_t net = e && e->kind == Entity::Net ? e->index : kNone32;
  if (ast_.lhs(pb) != 0) {
    net = netElementAt(tok, ast_.lhsNode(pb), pb);
    if (net == kNone32) return kNone32;
  } else if (!e) {
    unknownName("port", tok);
    return kNone32;
  }
  if (net != kNone32 && m_.nets[net].isPort) return net;
  c_.diags.report(DiagId::SemaPortBranch, span(pb))
      .arg(text(tok))
      .arg("`" + std::string(text(tok)) + "` is not a port of this module")
      .label("a port branch names a port")
      .note("`<p>` is the branch through which flow enters the module at port p (LRM 5.4.3)");
  return kNone32;
}

// Element `index` of the vector net named by token `tok`, a constant (kNone32 after a diagnostic).
uint32_t Analyzer::netElementAt(uint32_t tok, NodeId index, NodeId where) {
  const auto bus = findBus(sym(tok).v);
  if (bus == buses_.end()) {
    if (!scope_.find(sym(tok)))
      unknownName("net", tok);
    else
      c_.diags.report(DiagId::SemaBadAccessArgs, span(where)).arg(text(tok)).label("only a vector net has elements");
    return kNone32;
  }
  int64_t i = 0;
  if (!genvarValue(index, i)) return kNone32;
  const HDim& dim = bus->second.dim;
  if (const int64_t cell = dim.cell(i); cell >= 0) return bus->second.nets[static_cast<size_t>(cell)];
  c_.diags.report(DiagId::SemaArrayValue, span(index))
      .arg("index " + std::to_string(i) + " is outside vector net `" + std::string(text(tok)) + "` [" +
           std::to_string(dim.left) + ":" + std::to_string(dim.right) + "]")
      .label("outside the vector");
  return kNone32;
}

// An element `b[i]` of a vector net (kNone32 after a diagnostic).
uint32_t Analyzer::netElement(NodeId ix) {
  const NodeId base = unwrap(ast_.lhsNode(ix));
  if (ast_.kind(base) == NodeKind::Ident) return netElementAt(ast_.mainToken(base), ast_.rhsNode(ix), ix);
  c_.diags.report(DiagId::SemaBadAccessArgs, span(ix))
      .arg(text(ast_.firstToken(base)))
      .label(ast_.kind(base) == NodeKind::Index ? "a vector net has one dimension" : "only a vector net has elements");
  return kNone32;
}

// The part `b[l:r]`, `b[base +: w]` or `b[base -: w]` (IEEE 1364 5.2.1) of a vector net, in declaration order.
Analyzer::BranchEnd Analyzer::vectorPart(NodeId part) {
  BranchEnd out;
  out.isVector = true;
  out.ok = false;
  const NodeId base = unwrap(ast_.lhsNode(part));
  const auto bus = ast_.kind(base) == NodeKind::Ident ? findBus(sym(ast_.mainToken(base)).v) : buses_.end();
  if (bus == buses_.end()) {
    c_.diags.report(DiagId::SemaBadAccessArgs, span(part)).arg("branch").label("only a vector net has a part");
    return out;
  }
  const HDim& d = bus->second.dim;
  HDim p;  // the left and right indices of the part, in the vector's direction
  if (!genvarValue(ast_.pairFirst(ast_.rhs(part)), p.left) || !genvarValue(ast_.pairSecond(ast_.rhs(part)), p.right))
    return out;
  if (const TK how = c_.ts.kind(ast_.mainToken(part)); how == TK::PlusColon || how == TK::MinusColon) {
    const int64_t from = p.left, width = p.right;
    if (width <= 0) {
      c_.diags.report(DiagId::SemaArrayValue, span(part))
          .arg("the width of an indexed part-select is positive")
          .label("not a width");
      return out;
    }
    p = how == TK::PlusColon ? HDim{from, from + width - 1} : HDim{from - width + 1, from};
    if (d.descending()) std::swap(p.left, p.right);
  }
  const int64_t first = d.cell(p.left), last = d.cell(p.right);
  if (first < 0 || last < first) {
    c_.diags.report(DiagId::SemaArrayValue, span(part))
        .arg("[" + std::to_string(p.left) + ":" + std::to_string(p.right) + "] is not a part of vector net `" +
             str(sym(ast_.mainToken(base))) + "` [" + std::to_string(d.left) + ":" + std::to_string(d.right) + "]")
        .label("not a part of the vector");
    return out;
  }
  const auto nets = std::span(bus->second.nets).subspan(static_cast<size_t>(first), p.size());
  out.nets.assign(nets.begin(), nets.end());
  out.ok = true;
  return out;
}

// One terminal of a branch declaration.
Analyzer::BranchEnd Analyzer::branchEnd(NodeId end) {
  BranchEnd out;
  if (end.v == 0) return out;
  const uint32_t tok = ast_.mainToken(end);
  uint32_t net = kNone32;
  switch (ast_.kind(end)) {
    case NodeKind::RangeSelect: return vectorPart(end);
    case NodeKind::PortBranch:  // branch (<p>) b;  (LRM 5.4.3)
      out.port = true;
      net = portBranchNet(end);
      break;
    case NodeKind::Index: net = netElement(end); break;
    case NodeKind::Ident:
      if (const auto bus = findBus(sym(tok).v); bus != buses_.end()) {
        out.isVector = true;
        out.nets = bus->second.nets;
        return out;
      }
      if (const Entity* e = scope_.find(sym(tok)); !e)
        unknownName("net", tok);
      else if (e->kind != Entity::Net)
        c_.diags.report(DiagId::SemaNotAValue, span(end))
            .arg(kindName(e->kind))
            .arg(text(tok))
            .label("a branch connects nets");
      else
        net = e->index;
      break;
    case NodeKind::Error: break;
    default: c_.diags.report(DiagId::SemaBadAccessArgs, span(end)).arg("branch").label("a branch connects nets"); break;
  }
  out.ok = net != kNone32;
  out.nets.push_back(net);
  return out;
}

// branch (a, b) name;  `range`: of a branch array, or none
void Analyzer::branchDecl(NodeId n, NodeId range) {
  const uint32_t nameTok = ast_.mainToken(n);
  const Symbol name = sym(nameTok);
  const BranchEnd pos = branchEnd(ast_.lhsNode(n)), neg = branchEnd(ast_.rhsNode(n));
  if (neg.port && neg.ok) {
    c_.diags.report(DiagId::SemaPortBranch, span(ast_.rhsNode(n)))
        .arg(text(ast_.mainToken(ast_.rhsNode(n))))
        .arg("a port branch is the only terminal of its branch")
        .label("not allowed here");
    return;
  }
  if (!pos.ok || !neg.ok || pos.nets.empty()) return;
  if (pos.isVector && neg.isVector && pos.nets.size() != neg.nets.size()) {  // 3.12: a vector of the same size
    c_.diags.report(DiagId::SemaArrayValue, span(n))
        .arg("the vector nets of branch `" + str(name) + "` have different sizes")
        .label("one element of each per branch");
    return;
  }
  BranchArr arr;
  arr.name = name;
  arr.port = pos.port;
  arr.node = n;
  const bool isVector = pos.isVector || neg.isVector;
  const size_t count = std::max(pos.nets.size(), neg.nets.size());
  for (size_t k = 0; k < count; ++k) {
    arr.pos.push_back(pos.nets[pos.isVector ? k : 0]);
    arr.neg.push_back(neg.nets.empty() ? kNone32 : neg.nets[neg.isVector ? k : 0]);
    if (!sameDiscipline(arr.pos[k], arr.neg[k], n)) return;
  }
  if (range.v == 0 && !isVector) {
    HBranch b;
    b.name = name;
    b.node = n;
    b.pos = NetId(arr.pos[0]);
    b.neg = NetId(arr.neg[0]);
    b.port = pos.port;
    if (declare(name, Entity{Entity::Branch, static_cast<uint32_t>(m_.branches.size()), nameTok}, "branch"))
      m_.branches.push_back(b);
    return;
  }
  arr.dim = HDim{0, static_cast<int64_t>(count) - 1};
  if (range.v != 0) {
    if (!genvarValue(ast_.lhsNode(range), arr.dim.left) || !genvarValue(ast_.rhsNode(range), arr.dim.right)) return;
    if (isVector && arr.dim.size() != count) {
      c_.diags.report(DiagId::SemaArrayValue, span(range))
          .arg("the range of branch `" + str(name) + "` has " + std::to_string(arr.dim.size()) +
               " elements, its vector terminals " + std::to_string(count))
          .label("one element per terminal element");
      return;
    }
  }
  if (declare(name, Entity{Entity::Branch, kBranchArrayBit | static_cast<uint32_t>(branchArrays_.size()), nameTok},
              "branch"))
    branchArrays_.push_back(std::move(arr));
}

// LRM 3.11.1: the two nets of a branch have one discipline. A net without one is no fault here.
bool Analyzer::sameDiscipline(uint32_t pos, uint32_t neg, NodeId branch) {
  if (neg == kNone32) return true;
  const HNet &a = m_.nets[pos], &b = m_.nets[neg];
  if (!a.discipline.valid() || !b.discipline.valid() || compatibleDisciplines(a.discipline, b.discipline)) return true;
  c_.diags.report(DiagId::SemaDisciplineMismatch, span(branch))
      .arg(str(a.name))
      .arg(str(b.name))
      .arg(str(c_.pool.discipline(a.discipline).name))
      .arg(str(c_.pool.discipline(b.discipline).name))
      .label("a branch connects nets of one discipline");
  return false;
}

// Element `ix` (an Index node) of a branch array: its branch, made on first use; kNone32
// after an error.
uint32_t Analyzer::branchElement(NodeId ix, uint32_t array) {
  const NodeId index = ast_.rhsNode(ix);
  int64_t i = 0;
  if (!genvarValue(index, i)) return kNone32;
  BranchArr& arr = branchArrays_[array];
  const int64_t cell = arr.dim.cell(i);
  if (cell < 0) {
    c_.diags.report(DiagId::SemaArrayValue, span(index))
        .arg("index " + std::to_string(i) + " is outside branch array `" + str(arr.name) + "` [" +
             std::to_string(arr.dim.left) + ":" + std::to_string(arr.dim.right) + "]")
        .label("outside the array");
    return kNone32;
  }
  const auto [made, isNew] = arr.made.try_emplace(i, static_cast<uint32_t>(m_.branches.size()));
  if (!isNew) return made->second;
  const size_t at = arr.pos.size() == 1 ? 0 : static_cast<size_t>(cell);
  HBranch b;
  b.name = c_.strings.intern(str(arr.name) + "[" + std::to_string(i) + "]");
  b.pos = NetId(arr.pos[at]);
  b.neg = NetId(arr.neg[at]);
  b.port = arr.port;
  b.node = arr.node;
  m_.branches.push_back(b);
  return made->second;
}

// The vector net of that name: a declared one, or an instance's vector port whose bits are
// different nets of the flat module (hier::FlatBus).
Analyzer::Buses::iterator Analyzer::findBus(uint32_t name) {
  auto it = buses_.find(name);
  if (it != buses_.end() || (!c_.flatBuses || c_.flatBuses->empty())) return it;
  for (const hier::FlatBus& f : *c_.flatBuses) {
    if (f.name.v != name || f.module != m_.name) continue;
    Bus bus;
    bus.dim = HDim{f.left, f.right};
    for (const hier::FlatBus::Bit& b : f.bits) {
      if (auto of = b.element ? buses_.find(b.net.v) : buses_.end(); of != buses_.end()) {
        if (int64_t cell = of->second.dim.cell(b.index); cell >= 0)
          bus.nets.push_back(of->second.nets[static_cast<size_t>(cell)]);
      } else if (const Entity* e = scope_.find(b.net); e && e->kind == Entity::Net) {
        bus.nets.push_back(e->index);
      }
    }
    if (bus.nets.size() == f.bits.size()) return buses_.emplace(name, std::move(bus)).first;
  }
  return buses_.end();
}

// Whether a net declaration of a continuous discipline names `port`.
bool Analyzer::disciplineFollows(Symbol port) {
  for (uint32_t item : items_) {
    const NodeId n = unwrap(NodeId(item));
    if (ast_.kind(n) != NodeKind::NetDecl) continue;
    const HGlobals::Decl* d = g_.findDiscipline(sym(ast_.mainToken(n)));
    if (!d || !c_.pool.discipline(d->id).continuous) continue;
    for (uint32_t id : ast_.list(n))
      if ((ast_.kind(NodeId(id)) == NodeKind::Ident || ast_.kind(NodeId(id)) == NodeKind::Declarator) &&
          sym(ast_.mainToken(NodeId(id))) == port)
        return true;
  }
  return false;
}

// Makes net `net` a vector: it becomes element `left`, the others are new.
void Analyzer::busify(uint32_t net, HDim dim) {
  Symbol name = m_.nets[net].name;
  if (tooManyElements(dim.size(), kMaxVectorNet, name, m_.nets[net].node)) dim.right = dim.left;
  Bus bus;
  bus.dim = dim;
  for (const auto& [port, bits] : portBits_) {
    if (std::ranges::none_of(bits, [&](const auto& b) { return b.second == net; })) continue;
    // The port list has made some of the bits; the others are internal.
    name = Symbol(port);
    HNet inner = m_.nets[net];
    inner.isPort = false;
    size_t found = 0;
    for (uint32_t k = 0; k < dim.count(); ++k) {
      const int64_t index = dim.descending() ? dim.left - k : dim.left + k;
      const auto bit = std::ranges::find_if(bits, [&](const auto& b) { return b.first == index; });
      if (bit != bits.end()) {
        HNet& own = m_.nets[bit->second];
        const Symbol called = own.name;
        own = m_.nets[net];
        own.name = called;
        own.isPort = true;
        bus.nets.push_back(bit->second);
        ++found;
        continue;
      }
      inner.name = c_.strings.intern(str(name) + "[" + std::to_string(index) + "]");
      m_.nets.push_back(inner);
      bus.nets.push_back(static_cast<uint32_t>(m_.nets.size() - 1));
    }
    if (found != bits.size())
      c_.diags.report(DiagId::SemaWrongContext, span(m_.nets[net].node))
          .arg("a bit of `" + str(name) + "` outside its range [" + std::to_string(dim.left) + ":" +
               std::to_string(dim.right) + "]")
          .arg("the port list")
          .label("selected in the port list");
    portBits_.erase(port);
    buses_[name.v] = bus;
    return;
  }
  for (uint32_t k = 0; k < dim.count(); ++k) {
    int64_t index = dim.descending() ? dim.left - k : dim.left + k;
    Symbol elem = c_.strings.intern(str(name) + "[" + std::to_string(index) + "]");
    if (k == 0) {
      m_.nets[net].name = elem;
      bus.nets.push_back(net);
      continue;
    }
    HNet copy = m_.nets[net];
    copy.name = elem;
    m_.nets.push_back(copy);
    bus.nets.push_back(static_cast<uint32_t>(m_.nets.size() - 1));
  }
  buses_[name.v] = bus;
}

// ---- the declarations of ports and nets ----------------------------------------------------------

void Analyzer::redeclared(NodeId where, Symbol name, const char* why, const HNet* first) {
  auto d = c_.diags.report(DiagId::SemaRedefinition, span(where));
  d.arg("net").arg(str(name)).label(why);
  if (first) d.secondary(span(first->node), "first declared here");
}

// `inout [3:0] a, b;`, `inout electrical p;` (LRM A.2.1.2), `output integer o;`.
void Analyzer::portDecl(NodeId n) {
  const TK k = c_.ts.kind(ast_.mainToken(n));
  PortForm form;
  form.dir = k == TK::KwInput ? PortDir::Input : k == TK::KwOutput ? PortDir::Output : PortDir::Inout;
  for (uint32_t id : ast_.list(n)) {
    const NodeId child(id);
    const uint32_t tok = ast_.mainToken(child);
    if (ast_.kind(child) == NodeKind::Range) {
      HDim dim;
      if (constDim(child, dim)) form.range = dim;
      continue;
    }
    if (ast_.kind(child) == NodeKind::Modifier) {
      const TK m = c_.ts.kind(tok);
      if (const HGlobals::Decl* d = m == TK::Identifier ? g_.findDiscipline(sym(tok)) : nullptr) {
        form.discipline = d;
        continue;
      }
      // A.2.1.2 output_variable_type, IEEE 1364 12.3.3: a port that is a variable of the
      // digital world; analog code neither reads nor assigns it.
      if (form.dir == PortDir::Output && (m == TK::KwInteger || m == TK::KwTime || m == TK::KwReg)) {
        form.variable = true;
        continue;
      }
    }
    if (plainName(child)) directPort(child, form);
  }
}

// One name of a port declaration.
void Analyzer::directPort(NodeId name, const PortForm& form) {
  const uint32_t tok = ast_.mainToken(name);
  const Symbol s = sym(tok);
  const Entity* e = scope_.find(s);
  if (!e || e->kind != Entity::Net || !m_.nets[e->index].isPort) {
    if (form.discipline) unimplemented(name);
    c_.diags.report(DiagId::SemaNotAPort, DiagSpan::token(tok))
        .arg(text(tok))
        .arg(str(m_.name))
        .label("not in the port list")
        .secondary(DiagSpan::token(ModuleView{ast_, m_.node}.nameToken()), "ports are listed after the module name")
        .help("add `" + std::string(text(tok)) + "` to the port list, or remove this direction");
    if (!e)
      if (uint32_t net = declareNet(tok, name, false); net != kNone32)
        m_.nets[net].reported = true;  // avoid follow-up errors
    return;
  }
  const uint32_t port = e->index;
  auto bus = buses_.find(s.v);
  if (m_.nets[bus != buses_.end() ? bus->second.nets[0] : port].dir != PortDir::None) {  // IEEE 1364-2005 12.3.3
    c_.diags.report(DiagId::SemaRedefinition, DiagSpan::token(tok))
        .arg("port")
        .arg(text(tok))
        .label("its direction is declared already");
    return;
  }
  if (form.discipline && bus != buses_.end()) {
    unimplemented(name);  // EXTEND: a vector port with a discipline in its declaration
  } else if (form.discipline) {
    HNet& hn = m_.nets[port];
    if (hn.kind != NetKind::Unknown && !form.range) redeclared(name, hn.name, "already has a discipline or type", &hn);
    hn.kind = NetKind::Analog;
    hn.discipline = form.discipline->id;
    if (form.range) busify(port, *form.range);
  }
  if (form.variable) {
    m_.nets[port].kind = NetKind::Reg;
    m_.nets[port].dir = form.dir;
    return;
  }
  if (form.range && !buses_.contains(s.v)) {
    portRanges_.push_back(PortRange{s, *form.range, name, false});
    // `inout [1:0] b; electrical g; electrical b;`: the bits of a port come before the
    // module's own nets, as the ports of an OSDI device must.
    if (m_.nets[port].kind == NetKind::Unknown && disciplineFollows(s)) busify(port, *form.range);
  }
  if (auto b = buses_.find(s.v); b != buses_.end())
    for (uint32_t net : b->second.nets) m_.nets[net].dir = form.dir;
  else
    m_.nets[port].dir = form.dir;
}

bool Analyzer::isModuleName(std::string_view name) const {
  for (uint32_t item : ast_.list(NodeId(0)))
    if ((ast_.kind(NodeId(item)) == NodeKind::Module || ast_.kind(NodeId(item)) == NodeKind::Paramset) &&
        text(ast_.mainToken(NodeId(item))) == name)
      return true;
  return false;
}

// The discipline a net declaration names; null after a diagnostic.
const HGlobals::Decl* Analyzer::declaredDiscipline(uint32_t tok) {
  const HGlobals::Decl* d = g_.findDiscipline(sym(tok));
  if (!d) {
    auto b = c_.diags.report(DiagId::SemaUnknownName, DiagSpan::token(tok));
    b.arg("discipline").arg(text(tok)).label("no discipline with this name");
    std::vector<std::string_view> names;
    for (const HGlobals::Decl& x : g_.disciplines) names.push_back(c_.strings.str(x.name));
    std::string guess = closest(text(tok), names);
    if (!guess.empty())
      b.help("a similar name exists: `" + guess + "`");
    else
      b.help("the standard disciplines (`electrical`, ...) come from `include \"disciplines.vams\"");
  } else if (c_.language == Language::VerilogA && !c_.pool.discipline(d->id).continuous) {  // LRM C.4, C.17
    c_.diags.report(DiagId::ParseNotInLanguage, DiagSpan::token(tok))
        .arg("a net of a discrete discipline (`" + std::string(text(tok)) + "`)")
        .arg("Verilog-A")
        .label("Verilog-A has continuous disciplines only (LRM C.4)");
  }
  return d;
}

// A.2.1.3: names with nodesets and bare names are two kinds of list, not one.
void Analyzer::checkNodesetList(NodeId n, const HGlobals::Decl* d) {
  bool assigned = false, bare = false;
  for (uint32_t id : ast_.list(n)) {
    const NodeKind k = ast_.kind(NodeId(id));
    assigned = assigned || k == NodeKind::Declarator;
    bare = bare || k == NodeKind::Ident || k == NodeKind::Member;
  }
  if (assigned && bare)
    c_.diags.report(DiagId::SemaWrongContext, span(n))
        .arg("a net declaration that mixes names with nodesets and bare names")
        .arg("one list (LRM A.2.1.3)")
        .help("declare the nets with nodesets in a declaration of their own");
  if (assigned && d && !c_.pool.discipline(d->id).continuous)
    c_.diags.report(DiagId::SemaWrongContext, span(n))
        .arg("a nodeset")
        .arg("a net of the discrete discipline `" + str(d->name) + "` (LRM 3.6.3.2)");
}

// `electrical [3:0] a, b;`, `electrical n = 1.5;`
void Analyzer::netDecl(NodeId n) {
  const uint32_t tok = ast_.mainToken(n);
  std::span<const uint32_t> list = ast_.list(n);
  if (!g_.findDiscipline(sym(tok)) && !list.empty() && isModuleName(text(tok))) {  // `child c1;` (A.4.1)
    const uint32_t instTok = ast_.mainToken(NodeId(list[0]));
    c_.diags.report(DiagId::DigInstanceRule, DiagSpan::token(instTok))
        .arg(text(instTok))
        .arg("the port connections are missing: `" + std::string(text(tok)) +
             "` is a module, and an instance needs `()` even when it connects nothing (LRM A.4.1)")
        .label("no `(` after this name");
    return;
  }
  const HGlobals::Decl* d = declaredDiscipline(tok);
  checkNodesetList(n, d);
  std::optional<HDim> range;
  for (uint32_t id : list) {
    const NodeId child(id);
    if (ast_.kind(child) == NodeKind::Range) {
      HDim dim;
      if (constDim(child, dim)) range = dim;
      continue;
    }
    std::span<const uint32_t> parts =
        ast_.kind(child) == NodeKind::Declarator ? ast_.list(child) : std::span<const uint32_t>();
    if (ast_.kind(child) == NodeKind::Member ||
        (parts.size() == 2 && ast_.kind(NodeId(parts[0])) == NodeKind::Member)) {
      c_.diags.report(DiagId::SemaUnknownName, span(child))
          .arg("instance net")
          .arg(std::string(text(ast_.firstToken(child))) + "...")
          .label("an out-of-context declaration names a net of an instance of this module (LRM 3.10)");
      continue;
    }
    if (parts.empty() && !plainName(child)) continue;
    const uint32_t net = netForDecl(child, "net");
    if (net == kNone32) continue;
    if (!parts.empty()) pendingNodesets_.push_back({sym(ast_.mainToken(child)), NodeId(parts.back())});
    disciplineNet(child, net, d, range);
  }
}

// One name of a net declaration: net `net` gets the discipline `d` (null: reported), and `range`, which
// also applies to the names after it.
void Analyzer::disciplineNet(NodeId name, uint32_t net, const HGlobals::Decl* d, std::optional<HDim>& range) {
  const Symbol s = sym(ast_.mainToken(name));
  bool sameRange = true;
  for (PortRange& pr : portRanges_) {  // `inout [3:0] b; electrical b;`
    if (pr.name != s) continue;
    if (!pr.used && !range)
      range = pr.dim;
    else if (!pr.used)
      sameRange = sameRange && range->left == pr.dim.left && range->right == pr.dim.right;
    pr.used = true;
  }
  if (!sameRange) return redeclared(name, s, "declared with another range in its port declaration");  // LRM 3.6.3
  auto bus = buses_.find(s.v);
  if (range && bus == buses_.end()) {
    if (m_.nets[net].kind != NetKind::Unknown) return redeclared(name, s, "already declared as a scalar net");
    busify(net, *range);
    bus = buses_.find(s.v);
  } else if (range && bus->second.dim.count() != range->count()) {
    return redeclared(name, s, "declared before with another range");
  }
  auto give = [&](HNet& hn) {
    hn.kind = NetKind::Analog;
    hn.discipline = d ? d->id : InternId();
    hn.reported = d == nullptr;
  };
  if (bus != buses_.end()) {
    for (uint32_t bit : bus->second.nets)
      if (m_.nets[bit].kind == NetKind::Unknown) give(m_.nets[bit]);
    return;
  }
  HNet& hn = m_.nets[net];
  if (hn.kind != NetKind::Unknown) return redeclared(name, hn.name, "already has a discipline or type", &hn);
  give(hn);
}

// `wire w;`, `reg r;`: a digital net. `tri`, `wand`, `supply0`, ... only with a `default_discipline for them.
void Analyzer::wireDecl(NodeId n) {
  const uint32_t tok = ast_.mainToken(n);
  const TK k = c_.ts.kind(tok);
  if (k != TK::KwReg && k != TK::KwWire &&
      (c_.language != Language::VerilogAMS || !isKeyword(k) ||
       defaultDisciplineAt(c_.ts, tok, kTokenInfo[idx(k)].spelling).empty()))
    return unimplemented(n);
  for (uint32_t id : ast_.list(n)) {
    const NodeId child(id);
    const NodeKind part = ast_.kind(child);
    // In a module with analog behaviour and no digital process (one with processes is split,
    // src/mixed): the digital side's range, `signed`, strength or delay. Analog code cannot
    // read the net, so its width does not matter here.
    const bool ofDigital =
        part == NodeKind::Range || part == NodeKind::Modifier || part == NodeKind::Strength || part == NodeKind::Delay;
    if (ofDigital && analogOnly()) continue;
    if (!plainName(child)) continue;
    const uint32_t net = netForDecl(child, "signal");
    if (net == kNone32) continue;
    HNet& hn = m_.nets[net];
    if (hn.kind != NetKind::Unknown)
      redeclared(child, hn.name, "already has a discipline or type", &hn);
    else
      hn.kind = k == TK::KwReg ? NetKind::Reg : NetKind::Wire;
  }
}

bool Analyzer::analogOnly() const {
  bool analog = c_.language == Language::VerilogAMS;
  for (uint32_t item : items_) {
    const NodeKind k = ast_.kind(unwrap(NodeId(item)));
    if (k == NodeKind::AlwaysBlock || k == NodeKind::InitialBlock || k == NodeKind::ContinuousAssign ||
        k == NodeKind::AssignGroup || k == NodeKind::GateInst)
      return false;
    analog = analog || k == NodeKind::AnalogBlock;
  }
  return analog;
}

// At the end of the module: what every net has become.
void Analyzer::finishNets() {
  if (c_.language == Language::VerilogAMS)
    // `output [3:0] q;` without a discipline: a vector of wires (IEEE 1364-2005 12.3.3)
    for (PortRange& pr : portRanges_) {
      if (pr.used) continue;
      const auto net = std::ranges::find(m_.nets, pr.name, &HNet::name);
      if (net == m_.nets.end()) continue;  // a vector already
      pr.used = true;
      busify(static_cast<uint32_t>(net - m_.nets.begin()), pr.dim);
    }
  for (HNet& net : m_.nets) {
    if (net.isPort) checkPort(net);
    defaultDiscipline(net);
    if (net.kind != NetKind::Unknown) continue;
    if (c_.language != Language::VerilogA) {
      net.kind = NetKind::Wire;  // Verilog rule: an undeclared port is a wire
    } else if (!net.reported) {
      c_.diags.report(DiagId::SemaNetNoDiscipline, span(net.node))
          .arg(str(net.name))
          .label("declared without a discipline")
          .help("declare it with a discipline, e.g. `electrical " + str(net.name) +
                ";` after `include \"disciplines.vams\"");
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
}

void Analyzer::checkPort(const HNet& net) {
  if (net.dir == PortDir::None)
    c_.diags.report(DiagId::SemaPortMissingDirection, span(net.node))
        .arg(str(net.name))
        .label("listed as a port here")
        .help("add `inout " + str(net.name) + ";` (or `input` / `output`) inside the module");
  if (net.dir != PortDir::Inout || net.kind != NetKind::Analog || !net.discipline.valid()) return;
  const InternPool::DisciplineKey dk = c_.pool.discipline(net.discipline);
  if (dk.continuous && dk.potential.valid() != dk.flow.valid())  // LRM 1.3.4.1
    c_.diags.report(DiagId::SemaWrongContext, directionOf(net))
        .arg("a net of signal-flow discipline `" + str(dk.name) + "`")
        .arg("an `inout` port")
        .label("signal-flow ports have a direction")
        .help("declare `" + str(net.name) + "` as `input` or `output`");
}

// `ground [discipline] a, b;` (LRM 3.6.4): the nets are the global reference node. A
// discipline given here declares them with it, as `discipline a, b;` would.
void Analyzer::groundDecl(NodeId n) {
  const HGlobals::Decl* d = nullptr;
  bool named = false;  // a discipline is named
  std::optional<HDim> range;
  for (uint32_t id : ast_.list(n)) {
    NodeId cn(id);
    if (ast_.kind(cn) == NodeKind::Modifier) {
      d = g_.findDiscipline(sym(ast_.mainToken(cn)));
      if (!d)
        c_.diags.report(DiagId::SemaUnknownName, span(cn))
            .arg("discipline")
            .arg(text(ast_.mainToken(cn)))
            .label("no discipline with this name");
      named = true;
      continue;
    }
    if (ast_.kind(cn) == NodeKind::Range) {
      HDim dim;
      if (constDim(cn, dim)) range = dim;
      continue;
    }
    if (!plainName(cn)) continue;
    if (!named && !scope_.find(sym(ast_.mainToken(cn))) && findBus(sym(ast_.mainToken(cn)).v) == buses_.end())
      groundsAhead_.push_back(cn);                            // declared further down, or not at all
    if (range && d && !scope_.find(sym(ast_.mainToken(cn))))  // `ground electrical [1:0] g;` declares the vector too
      if (uint32_t net = netForDecl(cn, "net"); net != kNone32) {
        const Symbol nm = sym(ast_.mainToken(cn));
        busify(net, *range);
        for (uint32_t bit : buses_.find(nm.v)->second.nets)
          m_.nets[bit].kind = NetKind::Analog, m_.nets[bit].discipline = d->id;
      }
    if (auto bus = findBus(sym(ast_.mainToken(cn)).v); bus != buses_.end()) {  // every bit of a vector net
      for (uint32_t bit : bus->second.nets) m_.nets[bit].ground = true;
      continue;
    }
    uint32_t net = netForDecl(cn, "net");
    if (net == kNone32) continue;
    HNet& hn = m_.nets[net];
    if (hn.ground) {
      c_.diags.report(DiagId::SemaRedefinition, span(cn))
          .arg("ground net")
          .arg(str(hn.name))
          .label("already declared ground");
      continue;
    }
    hn.ground = true;
    if (d && hn.kind == NetKind::Unknown) {
      hn.kind = NetKind::Analog;
      hn.discipline = d->id;
    }
  }
}

uint32_t Analyzer::declareNet(uint32_t tok, NodeId node, bool isPort) {
  Symbol s = sym(tok);
  HNet net;
  net.name = s;
  net.isPort = isPort;
  net.node = node;
  if (!declare(s, Entity{Entity::Net, static_cast<uint32_t>(m_.nets.size()), tok}, isPort ? "port" : "net"))
    return kNone32;
  m_.nets.push_back(net);
  return static_cast<uint32_t>(m_.nets.size() - 1);
}

// Finds the net a declaration refers to, creating an internal net if it is new.
uint32_t Analyzer::netForDecl(NodeId ident, const char* what) {
  uint32_t tok = ast_.mainToken(ident);
  const Entity* e = scope_.find(sym(tok));
  if (!e) return declareNet(tok, ident, false);
  if (e->kind == Entity::Net) return e->index;
  c_.diags.report(DiagId::SemaRedefinition, DiagSpan::token(tok))
      .arg(what)
      .arg(text(tok))
      .label("already declared")
      .secondary(DiagSpan::token(e->tok), std::string("previous declaration, as a ") + kindName(e->kind));
  return kNone32;
}

// Nodesets (LRM 3.6.3.2): a constant per net, or an assignment pattern per bus element (a blank element sets nothing).
// Applied once the nets have their final shape.
void Analyzer::applyNodesets() {
  for (NodeId g : groundsAhead_)  // LRM 3.6.4: the net is declared with a continuous discipline
    if (const Entity* e = scope_.find(sym(ast_.mainToken(g))); e && e->kind == Entity::Net &&
                                                               m_.nets[e->index].kind == NetKind::Unknown &&
                                                               !buses_.count(sym(ast_.mainToken(g)).v)) {
      c_.diags.report(DiagId::SemaUnknownName, span(g))
          .arg("net")
          .arg(text(ast_.mainToken(g)))
          .label("a ground declaration names a net that is declared with a continuous discipline (LRM 3.6.4)");
      m_.nets[e->index].reported = true;
    }
  for (const PendingNodeset& p : pendingNodesets_) {
    const Entity* e = scope_.find(p.name);
    if (!e || e->kind != Entity::Net) continue;
    ScratchVec<uint32_t> nets{e->index};
    if (auto bus = buses_.find(p.name.v); bus != buses_.end()) nets = bus->second.nets;
    NodeId v = unwrap(p.value);
    ScratchVec<NodeId> values;
    if (ast_.kind(v) == NodeKind::AssignPattern) {
      for (uint32_t ch : ast_.list(v)) values.push_back(unwrap(NodeId(ch)));
      while (!values.empty() && values.size() < nets.size())
        values.push_back(
            NodeId());  // the elements a shorter list does not name have no nodeset (the LRM's own `electrical [0:4] bus = '{2.3,4.5,,6.0};`)
      if (values.size() != nets.size()) {
        arrayError(v,
                   "the nodeset of `" + str(p.name) + "` has " + std::to_string(values.size()) +
                       " element(s), the bus " + std::to_string(nets.size()),
                   "one value per net");
        continue;
      }
    } else if (nets.size() == 1) {
      values.push_back(v);
    } else {
      arrayError(v, "the nodeset of the bus `" + str(p.name) + "` is an assignment pattern", "one value per net");
      continue;
    }
    for (size_t k = 0; k < nets.size(); ++k) {
      if (!values[k].valid() || ast_.kind(values[k]) == NodeKind::EmptyArg) continue;
      Ctx cc = constantCtx();
      HExprId x = expr(values[k], cc);
      if (isError(x)) continue;
      auto cv = quietConst(x);
      if (!cv || !cv->isNumeric()) {
        c_.diags.report(DiagId::SemaTypeMismatch, span(values[k]))
            .arg("a constant number")
            .arg(aType(m_.type(x)))
            .label("a nodeset is a number");
        continue;
      }
      m_.nets[nets[k]].hasNodeset = true;
      m_.nets[nets[k]].nodeset = cv->asReal();
    }
  }
}

bool Analyzer::portBit(NodeId n, int64_t& v) {  // a number, as the flattener writes it
  n = unwrap(n);
  const bool minus = ast_.kind(n) == NodeKind::Unary && c_.ts.kind(ast_.mainToken(n)) == TK::Minus;
  if (minus) n = unwrap(ast_.lhsNode(n));
  if (ast_.kind(n) != NodeKind::IntLit) return false;
  const ConstValue value = c_.pool.value(InternId(c_.values.value[ast_.mainToken(n)]));
  v = minus ? -value.i : value.i;
  return true;
}

// The nets of one entry of the port list. A name listed twice is one port.
void Analyzer::portExpr(NodeId p) {
  switch (ast_.kind(p)) {
    case NodeKind::Ident: {
      Symbol s = sym(ast_.mainToken(p));
      if (portBits_.count(s.v))
        return unimplemented(p);  // `(p[0], p)`: some of its bits are ports of their own already
      if (scope_.find(s) || refusedPorts_.count(s.v)) return;
      if (declareNet(ast_.mainToken(p), p, true) == kNone32) refusedPorts_.insert(s.v);  // reported once
      return;
    }
    case NodeKind::Concat:
      for (uint32_t ch : ast_.list(p)) portExpr(NodeId(ch));
      return;
    case NodeKind::NamedPort:
      if (ast_.lhs(p)) portExpr(ast_.lhsNode(p));
      return;
    case NodeKind::EmptyArg: return;
    case NodeKind::Index:
    case NodeKind::RangeSelect: {
      // Bits of a vector net (IEEE 1364-2005 12.3.1): each is a port, in the order named; the flattener gives numbers.
      const bool part = ast_.kind(p) == NodeKind::RangeSelect;
      int64_t left = 0, right = 0;
      const NodeId base = unwrap(ast_.lhsNode(p));
      if (ast_.kind(base) != NodeKind::Ident || !portBit(part ? ast_.pairFirst(ast_.rhs(p)) : ast_.rhsNode(p), left) ||
          (part && !portBit(ast_.pairSecond(ast_.rhs(p)), right)))
        return unimplemented(p);
      if (!part) right = left;
      if (std::abs(left - right) > 65535) return unimplemented(p);
      const Symbol s = sym(ast_.mainToken(base));
      if (scope_.find(s) && !portBits_.count(s.v)) return;  // all of it is a port already
      for (int64_t i = left;; i += left <= right ? 1 : -1) {
        std::vector<std::pair<int64_t, uint32_t>>& bits = portBits_[s.v];
        if (std::ranges::none_of(bits, [&](const auto& b) { return b.first == i; })) {
          uint32_t net = static_cast<uint32_t>(m_.nets.size());
          if (bits.empty()) {
            net = declareNet(ast_.mainToken(base), base, true);
            if (net == kNone32) return;
          } else {
            m_.nets.push_back(m_.nets[bits[0].second]);
          }
          m_.nets[net].name = c_.strings.intern(str(s) + "[" + std::to_string(i) + "]");
          bits.emplace_back(i, net);
        }
        if (i == right) break;
      }
      return;
    }
    case NodeKind::IntLit:
    case NodeKind::SizedLit:
    case NodeKind::BasedLit:
    case NodeKind::RealLit:
    case NodeKind::StringLit:  // A.1.3 port_reference: a port expression names nets
      c_.diags.report(DiagId::SemaWrongContext, span(p))
          .arg("a literal")
          .arg("a port expression")
          .label(
              "a port expression is made of port references: names of nets, or selects of them (IEEE 1364-2005 "
              "12.3.1, LRM A.1.3)");
      return;
    default: unimplemented(p); return;
  }
}

}  // namespace vams::sema
