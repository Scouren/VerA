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

// The port net of a port branch `<p>` (kNone32 after a diagnostic).
uint32_t Analyzer::portBranchNet(NodeId pb) {
  uint32_t tok = ast_.mainToken(pb);
  if (ast_.lhs(pb) != 0) {  // `<p[i]>`: the port branch of one bit of a vector port
    uint32_t net = netElementAt(tok, ast_.lhsNode(pb), pb);
    if (net == kNone32) return kNone32;
    if (!m_.nets[net].isPort) {
      c_.diags.report(DiagId::SemaPortBranch, span(pb))
          .arg(text(tok))
          .arg("`" + std::string(text(tok)) + "` is not a port of this module")
          .label("a port branch names a port");
      return kNone32;
    }
    return net;
  }
  const Entity* e = scope_.find(sym(tok));
  if (!e) {
    unknownName("port", tok);
    return kNone32;
  }
  if (e->kind != Entity::Net || !m_.nets[e->index].isPort) {
    c_.diags.report(DiagId::SemaPortBranch, span(pb))
        .arg(text(tok))
        .arg("`" + std::string(text(tok)) + "` is not a port of this module")
        .label("a port branch names a port")
        .note("`<p>` is the branch through which flow enters the module at port p (LRM 5.4.3)");
    return kNone32;
  }
  return e->index;
}

// An element `b[i]` of a vector net, with a constant index (kNone32 after a diagnostic).
// Element `index` of the vector net named by token `tok` (kNone32 after a diagnostic).
uint32_t Analyzer::netElementAt(uint32_t tok, NodeId in, NodeId where) {
  auto it = findBus(sym(tok).v);
  if (it == buses_.end()) {
    if (!scope_.find(sym(tok)))
      unknownName("net", tok);
    else
      c_.diags.report(DiagId::SemaBadAccessArgs, span(where)).arg(text(tok)).label("only a vector net has elements");
    return kNone32;
  }
  Ctx cc;
  cc.mode = Ctx::Constant;
  HExprId e = toInt(expr(in, cc));
  ConstValue v;
  if (!constValue(e, v)) return kNone32;
  int64_t cell = it->second.dim.cell(v.i);
  if (cell < 0) {
    c_.diags.report(DiagId::SemaArrayValue, span(in))
        .arg("index " + std::to_string(v.i) + " is outside vector net `" + std::string(text(tok)) + "` [" +
             std::to_string(it->second.dim.left) + ":" + std::to_string(it->second.dim.right) + "]")
        .label("outside the vector");
    return kNone32;
  }
  return it->second.nets[static_cast<size_t>(cell)];
}

uint32_t Analyzer::netElement(NodeId ix) {
  NodeId base = unwrap(ast_.lhsNode(ix));
  auto it = ast_.kind(base) == NodeKind::Ident ? findBus(sym(ast_.mainToken(base)).v) : buses_.end();
  if (it == buses_.end()) {
    if (ast_.kind(base) == NodeKind::Ident && !scope_.find(sym(ast_.mainToken(base))))
      unknownName("net", ast_.mainToken(base));
    else
      c_.diags.report(DiagId::SemaBadAccessArgs, span(ix))
          .arg(text(ast_.mainToken(base)))
          .label("only a vector net has elements");
    return kNone32;
  }
  Ctx cc;
  cc.mode = Ctx::Constant;
  NodeId in = ast_.rhsNode(ix);
  if (ast_.kind(unwrap(ast_.lhsNode(ix))) == NodeKind::Index) {
    c_.diags.report(DiagId::SemaBadAccessArgs, span(ix))
        .arg(text(ast_.mainToken(base)))
        .label("a vector net has one dimension");
    return kNone32;
  }
  HExprId e = toInt(expr(in, cc));
  ConstValue v;
  if (!constValue(e, v)) return kNone32;
  const Bus& bus = it->second;
  int64_t cell = bus.dim.cell(v.i);
  if (cell < 0) {
    c_.diags.report(DiagId::SemaArrayValue, span(in))
        .arg("index " + std::to_string(v.i) + " is outside vector net `" + std::string(text(ast_.mainToken(base))) +
             "` [" + std::to_string(bus.dim.left) + ":" + std::to_string(bus.dim.right) + "]")
        .label("outside the vector");
    return kNone32;
  }
  return bus.nets[static_cast<size_t>(cell)];
}

// The nets a vector terminal names, in declaration order; false: not a vector terminal.
bool Analyzer::vectorTerminal(NodeId end, ScratchVec<uint32_t>& out, bool& bad) {
  if (end.v == 0) return false;
  if (ast_.kind(end) == NodeKind::Ident && findBus(sym(ast_.mainToken(end)).v) != buses_.end()) {
    out = buses_[sym(ast_.mainToken(end)).v].nets;
    return true;
  }
  if (ast_.kind(end) != NodeKind::RangeSelect) return false;
  NodeId base = unwrap(ast_.lhsNode(end));
  auto bus = ast_.kind(base) == NodeKind::Ident ? findBus(sym(ast_.mainToken(base)).v) : buses_.end();
  if (bus == buses_.end()) {
    c_.diags.report(DiagId::SemaBadAccessArgs, span(end)).arg("branch").label("only a vector net has a part");
    bad = true;
    return true;
  }
  const HDim& d = bus->second.dim;
  TK how = c_.ts.kind(ast_.mainToken(end));
  int64_t a, b;
  if (!genvarValue(ast_.pairFirst(ast_.rhs(end)), a) || !genvarValue(ast_.pairSecond(ast_.rhs(end)), b)) {
    bad = true;
    return true;
  }
  int64_t l = a, r = b;                                 // the part's left and right indices, in the vector's direction
  if (how == TK::PlusColon || how == TK::MinusColon) {  // IEEE 1364 5.2.1: [base +: w], [base -: w]
    if (b <= 0) {
      c_.diags.report(DiagId::SemaArrayValue, span(end))
          .arg("the width of an indexed part-select is positive")
          .label("not a width");
      bad = true;
      return true;
    }
    int64_t lo = how == TK::PlusColon ? a : a - b + 1, hi = how == TK::PlusColon ? a + b - 1 : a;
    l = d.descending() ? hi : lo;
    r = d.descending() ? lo : hi;
  }
  if (d.cell(l) < 0 || d.cell(r) < 0 || (l != r && (l > r) != d.descending())) {
    c_.diags.report(DiagId::SemaArrayValue, span(end))
        .arg("[" + std::to_string(l) + ":" + std::to_string(r) + "] is not a part of vector net `" +
             str(sym(ast_.mainToken(base))) + "` [" + std::to_string(d.left) + ":" + std::to_string(d.right) + "]")
        .label("not a part of the vector");
    bad = true;
    return true;
  }
  for (int64_t k = d.cell(l); k <= d.cell(r); ++k) out.push_back(bus->second.nets[static_cast<size_t>(k)]);
  return true;
}

void Analyzer::branchDecl(NodeId n, NodeId range) {
  uint32_t mainTok = ast_.mainToken(n);
  HBranch b;
  b.name = sym(mainTok);
  b.node = n;
  bool ok = true;
  ScratchVec<uint32_t> vec[2];
  bool isVec[2] = {false, false};
  for (int side = 0; side < 2; ++side) {
    NodeId end = side ? ast_.rhsNode(n) : ast_.lhsNode(n);
    if (end.v != 0 && ast_.kind(end) == NodeKind::PortBranch) {  // branch (<p>) b;  (LRM 5.4.3)
      uint32_t net = portBranchNet(end);
      if (net == kNone32 || side) {
        if (net != kNone32)
          c_.diags.report(DiagId::SemaPortBranch, span(end))
              .arg(text(ast_.mainToken(end)))
              .arg("a port branch is the only terminal of its branch")
              .label("not allowed here");
        ok = false;
        continue;
      }
      b.pos = NetId(net);
      b.port = true;
      continue;
    }
    bool bad = false;
    if (vectorTerminal(end, vec[side], bad)) {
      isVec[side] = true;
      if (bad) ok = false;
      continue;
    }
    if (end.v != 0 && ast_.kind(end) != NodeKind::Ident && ast_.kind(end) != NodeKind::Index &&
        ast_.kind(end) != NodeKind::Error) {
      c_.diags.report(DiagId::SemaBadAccessArgs, span(end)).arg("branch").label("a branch connects nets");
      ok = false;
      continue;
    }
    if (end.v != 0 && ast_.kind(end) == NodeKind::Index) {
      uint32_t net = netElement(end);
      if (net == kNone32) {
        ok = false;
        continue;
      }
      (side ? b.neg : b.pos) = NetId(net);
      continue;
    }
    if (end.v == 0 || ast_.kind(end) != NodeKind::Ident) continue;
    const Entity* e = scope_.find(sym(ast_.mainToken(end)));
    if (!e || e->kind != Entity::Net) {
      if (!e)
        unknownName("net", ast_.mainToken(end));
      else
        c_.diags.report(DiagId::SemaNotAValue, span(end))
            .arg(kindName(e->kind))
            .arg(text(ast_.mainToken(end)))
            .label("a branch connects nets");
      ok = false;
      continue;
    }
    (side ? b.neg : b.pos) = NetId(e->index);
  }
  if (ok && isVec[0] && isVec[1] && vec[0].size() != vec[1].size()) {  // 3.12: a vector of the same size
    c_.diags.report(DiagId::SemaArrayValue, span(n))
        .arg("the vector nets of branch `" + str(b.name) + "` have different sizes")
        .label("one element of each per branch");
    ok = false;
  }
  if (!ok) return;
  size_t count = isVec[0] ? vec[0].size() : isVec[1] ? vec[1].size() : 1;
  auto posAt = [&](size_t k) {
    return isVec[0] ? vec[0][k] : b.pos.v;
  };
  auto negAt = [&](size_t k) {
    return isVec[1] ? vec[1][k] : b.neg.valid() ? b.neg.v : kNone32;
  };
  // LRM 3.11.1: the two nets of each element have one discipline.
  for (size_t k = 0; k < count; ++k) {
    uint32_t p = posAt(k), q = negAt(k);
    if (p == kNone32 || q == kNone32) continue;
    const HNet &a = m_.nets[p], &z = m_.nets[q];
    if (a.discipline.valid() && z.discipline.valid() && !compatibleDisciplines(a.discipline, z.discipline)) {
      c_.diags.report(DiagId::SemaDisciplineMismatch, span(n))
          .arg(str(a.name))
          .arg(str(z.name))
          .arg(str(c_.pool.discipline(a.discipline).name))
          .arg(str(c_.pool.discipline(z.discipline).name))
          .label("a branch connects nets of one discipline");
      return;
    }
    if (!isVec[0] && !isVec[1]) break;
  }
  if (posAt(0) == kNone32) return;
  if (range.v == 0 && !isVec[0] && !isVec[1]) {
    if (declare(b.name, Entity{Entity::Branch, static_cast<uint32_t>(m_.branches.size()), mainTok}, "branch"))
      m_.branches.push_back(b);
    return;
  }
  BranchArr arr;
  arr.name = b.name;
  arr.port = b.port;
  arr.node = n;
  arr.left = 0;
  arr.right = static_cast<int64_t>(count) - 1;
  if (range.v != 0) {
    if (!genvarValue(ast_.lhsNode(range), arr.left) || !genvarValue(ast_.rhsNode(range), arr.right)) return;
    uint64_t size = static_cast<uint64_t>(arr.left > arr.right ? arr.left - arr.right : arr.right - arr.left) + 1;
    if ((isVec[0] || isVec[1]) && size != count) {
      c_.diags.report(DiagId::SemaArrayValue, span(range))
          .arg("the range of branch `" + str(b.name) + "` has " + std::to_string(size) +
               " elements, its vector terminals " + std::to_string(count))
          .label("one element per terminal element");
      return;
    }
    count = static_cast<size_t>(size);
  }
  if (isVec[0] || isVec[1])
    for (size_t k = 0; k < count; ++k) {
      arr.pos.push_back(posAt(k));
      arr.neg.push_back(negAt(k));
    }
  else
    arr.pos.push_back(posAt(0)), arr.neg.push_back(negAt(0));  // one pair for every element
  if (declare(b.name, Entity{Entity::Branch, kBranchArrayBit | static_cast<uint32_t>(branchArrays_.size()), mainTok},
              "branch"))
    branchArrays_.push_back(std::move(arr));
}

// Element `ix` (an Index node) of a branch array: its branch, made on first use; kNone32
// after an error.
uint32_t Analyzer::branchElement(NodeId ix, uint32_t arrIdx) {
  BranchArr& arr = branchArrays_[arrIdx];
  Ctx cc;
  cc.mode = Ctx::Constant;
  if (ast_.kind(unwrap(ast_.lhsNode(ix))) != NodeKind::Ident) {
    c_.diags.report(DiagId::SemaBadAccessArgs, span(ix)).arg(str(arr.name)).label("a branch array has one dimension");
    return kNone32;
  }
  HExprId e = toInt(expr(ast_.rhsNode(ix), cc));
  ConstValue v;
  if (!constValue(e, v)) return kNone32;
  int64_t k = arr.left <= arr.right ? v.i - arr.left : arr.left - v.i;
  int64_t size = (arr.left > arr.right ? arr.left - arr.right : arr.right - arr.left) + 1;
  if (k < 0 || k >= size) {
    c_.diags.report(DiagId::SemaArrayValue, span(ast_.rhsNode(ix)))
        .arg("index " + std::to_string(v.i) + " is outside branch array `" + str(arr.name) + "` [" +
             std::to_string(arr.left) + ":" + std::to_string(arr.right) + "]")
        .label("outside the array");
    return kNone32;
  }
  if (auto it = arr.made.find(v.i); it != arr.made.end()) return it->second;
  size_t at = arr.pos.size() == 1 ? 0 : static_cast<size_t>(k);
  HBranch b;
  b.name = c_.strings.intern(str(arr.name) + "[" + std::to_string(v.i) + "]");
  b.pos = NetId(arr.pos[at]);
  if (arr.neg[at] != kNone32) b.neg = NetId(arr.neg[at]);
  b.port = arr.port;
  b.node = arr.node;
  m_.branches.push_back(b);
  return arr.made[v.i] = static_cast<uint32_t>(m_.branches.size() - 1);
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

// Makes net `net` (named `name`) a vector: it becomes element `left`, the others are new.
// Whether a net declaration of a continuous discipline names `port`.
bool Analyzer::disciplineFollows(std::span<const uint32_t> items, Symbol port) {
  for (uint32_t item : items) {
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

// ---- declarations -------------------------------------------------------------------------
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
      Ctx cc;
      cc.mode = Ctx::Constant;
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
    case NodeKind::
        RangeSelect: {  // bits of a vector net (IEEE 1364-2005 12.3.1): each is a port, in the order named; the flattener gives numbers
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
