// Which net of the flat module each net and port of the hierarchy is (LRM 6.5), and the discipline it has
// (LRM 3.6 to 3.11, 7.4): declared, given from outside, or its connections'.
#include "flattener.h"

#include <functional>
#include <map>
#include <utility>

namespace vams::hier {

Flattener::Resolved Flattener::resolveQuietly(uint32_t node, uint32_t scope) {
  Resolved r;
  if (ast.kind(NodeId(node)) == NodeKind::Ident) {  // most of them: a name declared here has nothing left to select
    r.entity = d.lookupLexical(scope, el.tokSym(ast.mainToken(NodeId(node))), &r.found);
    if (r.entity.kind != elab::Entity::None) return r;
  }
  el.flattenPath(node, r.comps);
  ++el.quiet;
  r.entity = el.resolvePath(scope, r.comps, r.used, &r.found);
  --el.quiet;
  return r;
}

void Flattener::readGroundNets() {
  groundNets_.clear();
  groundObjs_.clear();
  groundsBelow_.clear();
  auto add = [&](const Alias& net, uint32_t scope, uint32_t tok) {
    const Symbol flat = bitSym(net);
    if (groundNets_.insert(flat.v).second && scope != top_) groundsBelow_.emplace_back(flat, tok);
  };
  std::function<void(uint32_t, uint32_t)> read = [&](uint32_t scope, uint32_t item) {
    const NodeId node(el.unwrap(item));
    if (ast.kind(node) == NodeKind::GenerateRegion)
      for (uint32_t ch : ast.list(node)) read(scope, ch);
    if (ast.kind(node) != NodeKind::NetDecl || ts.kind(ast.mainToken(node)) != TK::KwGround) return;
    for (uint32_t ch : ast.list(node)) {
      if (ast.kind(NodeId(ch)) != NodeKind::Ident) continue;
      const uint32_t tok = ast.mainToken(NodeId(ch));
      const elab::Entity e = d.member(scope, el.tokSym(tok));
      if (e.kind != elab::Entity::Object) continue;
      groundObjs_.insert(e.id);
      const elab::Decl& o = d.objects[e.id];
      if (!o.hasRange) add(netTarget(e.id), scope, tok);
      for (int64_t b = o.range.left; o.hasRange; b += o.range.left >= o.range.right ? -1 : 1) {
        add(elemTarget(e.id, b), scope, tok);
        if (b == o.range.right) break;
      }
    }
  };
  for (uint32_t item : scopeItems(top_)) read(top_, item);
  for (uint32_t s : ofFlat(scopesOf_))
    if (s != top_)
      for (uint32_t item : scopeItems(s)) read(s, item);
}

std::span<const uint32_t> Flattener::scopeItems(uint32_t scope) const {
  const elab::Scope& sc = d.scopes[scope];
  const NodeId def(sc.defNode);
  if (sc.kind == elab::ScopeKind::Module && ast.kind(def) == NodeKind::Module) return ast.list(def);
  if (sc.kind != elab::ScopeKind::GenBlock) return {};
  return ast.kind(def) == NodeKind::GenBlock ? ast.list(def) : std::span<const uint32_t>(&sc.defNode, 1);
}

// The net (and element) bit `index` of `obj` is, through the port connections: a whole
// alias keeps the index, a scalar port connected to a bit takes that bit, and a vector
// port whose bits connect to different nets (`elems_`) maps each bit.
Flattener::Alias Flattener::elemTarget(uint32_t obj, int64_t index) const {
  Alias r{obj, index};
  for (int guard = 0; guard < 4096; ++guard) {
    if (r.index != kWhole)
      if (auto it = elems_.find(r.obj); it != elems_.end()) {
        int64_t off = d.objects[r.obj].range.offset(r.index);
        if (off < 0 || off >= static_cast<int64_t>(it->second.size())) break;
        const Alias next = it->second[static_cast<size_t>(off)];
        // a bit of its own (a port expression names only others)
        if (next.obj == r.obj && next.index == r.index) break;
        r = next;
        continue;
      }
    const Alias& a = alias_[r.obj];
    if (a.obj == kNone32) break;
    if (r.index == kWhole) r.index = a.index;
    r.obj = a.obj;
  }
  return r;
}

// The bits a port of instance `sc` gets from its connection, most significant first. The instances of an array
// (LRM 6.2.2, IEEE 1364-2005 7.1.6) share a connection as wide as all their ports together, its left-most bits
// for the left-most instance: the lists are made once and kept until the next array.
bool Flattener::connectedBits(const elab::Scope& sc, uint32_t actual, size_t width, std::vector<Alias>& out,
                              std::string& why, bool variable) {
  if (sc.arrayCount <= 1) return actualBits(sc.parent, actual, out, why, variable);
  if (sharedBy_ != std::pair(sc.parent, sc.instNode)) sharedBy_ = {sc.parent, sc.instNode}, shared_.clear();
  std::vector<Alias>& all = shared_[actual];
  if (all.empty() && !actualBits(sc.parent, actual, all, why, variable)) return shared_.erase(actual), false;
  if (all.size() == width || all.size() != width * sc.arrayCount) return out = all, true;
  const auto from = all.begin() + static_cast<std::ptrdiff_t>(width * sc.arrayPos);
  out.assign(from, from + static_cast<std::ptrdiff_t>(width));
  return true;
}

// The bits a port connection names, most significant first: a net (all its bits), a bit,
// a part-select (`[a:b]`, `[b +: w]`, `[b -: w]`) or a concatenation of these (LRM 6.5.7).
bool Flattener::actualBits(uint32_t scope, uint32_t node, std::vector<Alias>& out, std::string& why, bool variable) {
  node = el.unwrap(node);
  NodeId n(node);
  NodeKind k = ast.kind(n);
  if (k == NodeKind::Concat) {
    for (uint32_t ch : ast.list(n))
      if (!actualBits(scope, ch, out, why, variable)) return false;
    return true;
  }
  uint32_t base = k == NodeKind::RangeSelect ? ast.lhs(n) : node;
  NodeKind bk = ast.kind(NodeId(base));
  if (bk != NodeKind::Ident && bk != NodeKind::Member && bk != NodeKind::Index) return why = "an expression", false;
  const auto [e, found, comps, used] = resolveQuietly(base, scope);
  if (e.kind != elab::Entity::Object || (d.objects[e.id].kind != elab::ObjKind::Net && !variable))
    return why = "it must be connected to a net", false;
  const elab::Decl& net = d.objects[e.id];
  auto inRange = [&](int64_t v) {
    return net.hasRange && net.range.offset(v) >= 0;
  };
  if (used + 1 == comps.size() && comps.back().isIndex) {
    if (k == NodeKind::RangeSelect) return why = "a part-select of a bit", false;
    int64_t v = 0;
    if (!el.constInt(scope, comps.back().node, v, "a port connection index")) return why = "", false;
    if (!inRange(v))
      return why = "the index " + std::to_string(v) + " is outside the range of `" +
                   std::string(c.strings.str(net.name)) + "`",
             false;
    out.push_back(Alias{e.id, v});
    return true;
  }
  if (used != comps.size()) return why = "this port connection", false;
  if (k != NodeKind::RangeSelect) {
    if (!net.hasRange) {
      out.push_back(Alias{e.id, kWhole});
      return true;
    }
    int64_t step = net.range.left >= net.range.right ? -1 : 1;
    for (int64_t i = net.range.left;; i += step) {
      out.push_back(Alias{e.id, i});
      if (i == net.range.right) break;
    }
    return true;
  }
  if (!net.hasRange)
    return why = "`" + std::string(c.strings.str(net.name)) + "` is a scalar net and cannot be selected", false;
  int64_t a = 0, b = 0;
  if (!el.constInt(scope, ast.pairFirst(ast.rhs(n)).v, a, "a part-select bound") ||
      !el.constInt(scope, ast.pairSecond(ast.rhs(n)).v, b, "a part-select bound"))
    return why = "", false;
  bool down = net.range.left >= net.range.right;
  TK op = ts.kind(ast.mainToken(n));
  if (op == TK::PlusColon || op == TK::MinusColon) {  // IEEE 1364-2005 5.2.1
    if (b <= 0) return why = "the width of an indexed part-select is positive", false;
    int64_t lo = op == TK::PlusColon ? a : a - b + 1, hi = lo + b - 1;
    a = down ? hi : lo;
    b = down ? lo : hi;
  }
  if (!inRange(a) || !inRange(b))
    return why = "the part-select is outside the range of `" + std::string(c.strings.str(net.name)) + "`", false;
  if ((a >= b) != down && a != b)
    return why = "the part-select runs against the range of `" + std::string(c.strings.str(net.name)) + "`", false;
  for (int64_t i = a;; i += (b >= a ? 1 : -1)) {
    out.push_back(Alias{e.id, i});
    if (i == b) break;
  }
  return true;
}

// A bit a port expression names (LRM 6.5.1) is the net bit outside; the vector's other bits
// stay nets of the instance.
void Flattener::joinBit(const Alias& in, const Alias& out) {
  if (in.index == kWhole) {
    alias_[in.obj] = out;
    return;
  }
  const elab::Dim& range = d.objects[in.obj].range;
  std::vector<Alias>& bits = elems_[in.obj];
  if (bits.empty()) {
    std::vector<Alias> now;
    for (int64_t k = 0; k < static_cast<int64_t>(range.size()); ++k) {
      const Alias bit{in.obj, range.left >= range.right ? range.right + k : range.right - k};
      const Alias& whole = alias_[in.obj];  // (the vector has been on a port already)
      now.push_back(whole.obj == kNone32 ? bit : Alias{whole.obj, whole.index == kWhole ? bit.index : whole.index});
    }
    bits = std::move(now);
  }
  bits[static_cast<size_t>(range.offset(in.index))] = out;
}

Flattener::Alias Flattener::outside(const Alias& in) const {
  if (auto it = elems_.find(in.obj); it != elems_.end() && in.index != kWhole)
    return it->second[static_cast<size_t>(d.objects[in.obj].range.offset(in.index))];
  const Alias& a = alias_[in.obj];
  return a.obj == kNone32 ? in : Alias{a.obj, a.index == kWhole ? in.index : a.index};
}

void Flattener::noteSameNets(uint32_t scope, const elab::PortInfo& port, std::map<Alias, Alias>& seen) {
  std::vector<Alias> bits;
  std::string why;
  if (port.obj == kNone32) {
    if (port.exprNode == 0 || !actualBits(scope, port.exprNode, bits, why)) return;
  } else if (const elab::Decl& o = d.objects[port.obj]; !o.hasRange) {
    bits.push_back(Alias{port.obj, kWhole});
  } else {
    for (int64_t k = o.range.left;; k += o.range.left >= o.range.right ? -1 : 1) {
      bits.push_back(Alias{port.obj, k});
      if (k == o.range.right) break;
    }
  }
  for (const Alias& in : bits) {
    const Alias out = outside(in);
    if (out == in) continue;
    const auto [it, fresh] = seen.emplace(in, out);
    if (!fresh && it->second != out) sameNet_.emplace_back(it->second, out);
  }
}

void Flattener::joinSameNets() {
  auto fixed = [&](const Alias& a) {
    return d.scopes[d.objects[a.obj].scope].instNode == 0;
  };
  std::map<Alias, Alias> tied;  // a net of the flat module -> one that it is tied to, in a tree
  auto root = [&](Alias a) {
    for (auto it = tied.find(a); it != tied.end(); it = tied.find(a)) a = it->second;
    return a;
  };
  for (const auto& [x, y] : sameNet_) {
    Alias keep = elemTarget(x.obj, x.index), gone = elemTarget(y.obj, y.index);
    if (fixed(gone)) std::swap(keep, gone);
    if (!fixed(gone)) {
      if (keep != gone) joinBit(gone, keep);
    } else if (root(keep) != root(gone)) {
      netTies_.emplace_back(keep, gone);
      tied.emplace(root(gone), root(keep));
    }
  }
}

bool Flattener::ownBits(uint32_t obj) const {  // a vector some of whose bits are nets of their own
  auto it = elems_.find(obj);
  return it != elems_.end() && std::ranges::any_of(it->second, [&](const Alias& a) { return a.obj == obj; });
}

Symbol Flattener::netSym(uint32_t obj) const {
  return flatSymAt(obj, d.objects[obj].scope, d.objects[obj].name);
}

Symbol Flattener::paramSym(uint32_t param) const {
  return flatSymAt(d.objects.size() + param, d.params[param].scope, d.params[param].name);
}

Symbol Flattener::flatSymAt(size_t at, uint32_t scope, Symbol name) const {
  if (flatSyms_.empty()) flatSyms_.resize(d.objects.size() + d.params.size());
  Symbol& s = flatSyms_[at];
  if (!s.valid()) s = flatSym(scope, name), named_.push_back(static_cast<uint32_t>(at));
  return s;
}

Symbol Flattener::bitSym(const Alias& t) const {  // `net` or `net[index]` as one name
  if (t.index == kWhole) return netSym(t.obj);
  const Symbol bit = c.strings.intern(netName(t.obj) + "[" + std::to_string(t.index) + "]");
  bits_[bit.v] = netRef(t);
  return bit;
}

// The nets of module instance or generate block `scope`, for the VPI.
void Flattener::recordNets(uint32_t scope, FlatInstance& fi) const {
  {
    for (uint32_t obj : objectsOf_.of(scope)) {
      const elab::Decl& o = d.objects[obj];
      if (o.kind != elab::ObjKind::Net) continue;
      FlatInstance::Net n;
      n.name = std::string(c.strings.str(o.name));
      n.vector = o.hasRange;
      n.implicit = o.implicit;
      if (o.hasRange) {
        n.left = o.range.left, n.right = o.range.right;
        for (int64_t k = n.left;; k += n.left >= n.right ? -1 : 1) {
          n.bits.emplace_back(c.strings.str(bitSym(elemTarget(obj, k))));
          if (k == n.right) break;
        }
      } else {
        n.bits.emplace_back(c.strings.str(bitSym(netTarget(obj))));
      }
      if (o.declTok < ts.size()) {
        const SourceLoc loc = c.sm.spelling(ts.loc(o.declTok));
        n.file = c.sm.fileOf(loc).v;
        n.line = c.sm.lineCol(loc).line;
      }
      fi.nets.push_back(std::move(n));
    }
  }
}

std::string_view Flattener::relPath(uint32_t scope) const {
  std::string_view p = d.scopes[scope].path;
  if (!el.psPath.empty())
    if (auto ps = el.psPath.find(scope); ps != el.psPath.end()) p = ps->second;
  if (!joined_.empty() && !(p.starts_with(topPath_) && (p.size() == topPath_.size() || p[topPath_.size()] == '.')))
    return p;  // of another top: its own path
  return p.size() <= topPath_.size() ? std::string_view() : p.substr(topPath_.size() + 1);
}

Symbol Flattener::flatSym(uint32_t scope, Symbol s) const {
  std::string_view r = relPath(scope), n = c.strings.str(s);
  if (r.empty()) return s;
  scratchName_.assign(r).push_back('.');
  // A name that is itself an escaped identifier with a period (`\x.y `) must not
  // become the path of a net of a child named x: it keeps its escape.
  if (n.find_first_of(".\\ ") != std::string_view::npos)
    scratchName_.append("\\").append(n).push_back(' ');
  else
    scratchName_.append(n);
  return c.strings.intern(scratchName_);
}

// `inst.branch(<x>)` read in `scope`: the port object x of instance inst, or kNone32.
uint32_t Flattener::branchPortOf(uint32_t hierCall, uint32_t scope) {
  std::span<const uint32_t> hc = ast.list(NodeId(hierCall));
  if (hc.size() != 2 || ast.kind(NodeId(hc[0])) != NodeKind::Member ||
      el.tokText(ast.mainToken(NodeId(hc[0]))) != "branch" || ast.kind(NodeId(hc[1])) != NodeKind::PortBranch ||
      ts.kind(ast.mainToken(NodeId(hc[1]))) != TK::Identifier)
    return kNone32;
  const auto [e, found, comps, used] = resolveQuietly(ast.lhs(NodeId(hc[0])), scope);
  if (e.kind != elab::Entity::Scope || used != comps.size()) return kNone32;
  elab::Entity p = d.lookupLexical(e.id, el.tokSym(ast.mainToken(NodeId(hc[1]))));
  if (p.kind != elab::Entity::Object || !d.objects[p.id].isPort || d.objects[p.id].scope != e.id ||
      d.objects[p.id].hasRange)
    return kNone32;
  return p.id;
}

void Flattener::findPortFlowReads() {
  portFlowIso_.clear();
  if (!ast.mayHave(NodeKind::HierCall) && !ast.mayHave(NodeKind::PortBranch)) return;
  std::unordered_map<uint32_t, bool> reads;  // module -> whether it holds one of the two at all
  std::function<bool(NodeId)> holds = [&](NodeId n) {
    bool found = ast.kind(n) == NodeKind::HierCall || ast.kind(n) == NodeKind::PortBranch;
    ast.forEachChild(n, [&](NodeId ch) { found = found || holds(ch); });
    return found;
  };
  for (uint32_t sc = 0; sc < d.scopes.size(); ++sc) {
    const elab::Scope& scope = d.scopes[sc];
    if (scope.kind != elab::ScopeKind::Module || !scope.defNode || ast.kind(NodeId(scope.defNode)) != NodeKind::Module)
      continue;
    if (auto [it, fresh] = reads.emplace(scope.defNode, false);
        fresh ? !(it->second = holds(NodeId(scope.defNode))) : !it->second)
      continue;
    std::function<void(NodeId)> walk = [&](NodeId n) {
      if (ast.kind(n) == NodeKind::HierCall)
        if (uint32_t obj = branchPortOf(n.v, sc); obj != kNone32 && d.scopes[d.objects[obj].scope].instNode != 0) {
          portFlowIso_.emplace(obj, Alias{});
          return;
        }
      if (ast.kind(n) == NodeKind::PortBranch && ts.kind(ast.mainToken(n)) == TK::Identifier) {
        elab::Entity e = d.lookupLexical(sc, el.tokSym(ast.mainToken(n)));
        if (scope.instNode != 0 && e.kind == elab::Entity::Object && d.objects[e.id].isPort &&
            d.objects[e.id].scope == sc && !d.objects[e.id].hasRange)
          portFlowIso_.emplace(e.id, Alias{});
        return;
      }
      ast.forEachChild(n, walk);
    };
    walk(NodeId(scope.defNode));
  }
}

// Port binding (LRM 6.5): every port of a child instance becomes the net its parent
// connects to it, so the two are one node of the flat module.
bool Flattener::bindPorts() {
  alias_.assign(d.objects.size(), Alias{});
  findPortFlowReads();
  readOutOfContext();
  bool ok = true;
  std::vector<uint32_t> portOf(d.objects.size(), kNone32);  // the instance that has had it on a port
  for (uint32_t s = 0; s < d.scopes.size(); ++s) {
    const elab::Scope& sc = d.scopes[s];
    if (sc.kind != elab::ScopeKind::Module || sc.instNode == 0) continue;
    const std::vector<elab::PortInfo>& ports = d.modulePorts[s];
    bool sharesNets = false;  // whether two of the ports may name one net
    for (const elab::PortInfo& port : ports)
      sharesNets |= port.obj == kNone32 ? port.exprNode != 0 : std::exchange(portOf[port.obj], s) == s;
    std::map<Alias, Alias> seen;
    for (const elab::PortBinding& pb : sc.bindings) {
      if (pb.port >= ports.size() || pb.actual == 0) continue;
      const elab::PortInfo& port = ports[pb.port];
      const uint32_t actual = el.unwrap(pb.actual);
      const NodeKind k = ast.kind(NodeId(actual));
      if (port.obj == kNone32)
        ok = bindPortExpression(s, port, actual) && ok;
      else if (k == NodeKind::RangeSelect || k == NodeKind::Concat)
        ok = bindBits(sc, port, actual) && ok;
      else
        ok = bindNet(sc, port, actual) && ok;
      if (ok && sharesNets) noteSameNets(s, port, seen);
    }
  }
  if (!ok) return false;
  joinSameNets();
  resolveAliases();
  classDisciplines();
  segmentDisciplines();
  resolveOocNodesets();
  return true;
}

// Reports why the port cannot be connected to `actual`; an empty `why` was reported already. Returns false.
bool Flattener::refuseActual(const elab::Scope& sc, const elab::PortInfo& port, uint32_t actual,
                             const std::string& why) {
  if (!why.empty())
    sink()
        .report(DiagId::HierPortActual, el.span(actual))
        .arg(c.strings.str(port.name))
        .arg(c.strings.str(sc.name))
        .arg(why);
  return false;
}

// Whether the disciplines of a port and of the net connected to it are compatible (LRM 3.11); reports that they are not.
bool Flattener::portDisciplines(const elab::Scope& sc, const elab::PortInfo& port, uint32_t inner, uint32_t outer,
                                uint32_t actual) {
  const Symbol own = declDisc(inner), other = declDisc(outer);
  if (disciplines_.compatible(own, other)) return true;
  auto r = sink().report(DiagId::HierPortDiscipline, el.span(actual));
  r.arg(c.strings.str(port.name)).arg(c.strings.str(sc.name)).arg(c.strings.str(own)).arg(c.strings.str(other));
  if (port.obj != kNone32) r.secondary(el.span(d.objects[port.obj].node), "the port's discipline");
  return false;
}

// A port expression (LRM 6.5.1): bit by bit; a null port connects nothing.
bool Flattener::bindPortExpression(uint32_t child, const elab::PortInfo& port, uint32_t actual) {
  const elab::Scope& sc = d.scopes[child];
  if (port.exprNode == 0) return true;
  std::vector<Alias> inner, outer;
  std::string why;
  if (!actualBits(child, port.exprNode, inner, why) || !connectedBits(sc, actual, inner.size(), outer, why))
    return refuseActual(sc, port, actual, why);
  if (inner.size() != outer.size())
    return refuseActual(
        sc, port, actual,
        "the port is " + std::to_string(inner.size()) + " bit(s) wide, the connection " + std::to_string(outer.size()));
  for (size_t b = 0; b < inner.size(); ++b)
    if (!portDisciplines(sc, port, inner[b].obj, outer[b].obj, actual)) return false;
  for (size_t b = 0; b < inner.size(); ++b) joinBit(inner[b], outer[b]);
  return true;
}

// Bits of nets on a port (LRM 6.5.7): a part-select or a concatenation.
bool Flattener::bindBits(const elab::Scope& sc, const elab::PortInfo& port, uint32_t actual) {
  const uint32_t width = d.objects[port.obj].width;
  std::vector<Alias> bits;
  std::string why;
  if (!connectedBits(sc, actual, width, bits, why)) return refuseActual(sc, port, actual, why);
  if (bits.size() != width)
    return refuseActual(
        sc, port, actual,
        "the port is " + std::to_string(width) + " bit(s) wide, the connection " + std::to_string(bits.size()));
  for (const Alias& b : bits)
    if (!portDisciplines(sc, port, port.obj, b.obj, actual)) return false;
  takeBits(port.obj, bits);
  return true;
}
void Flattener::takeBits(uint32_t port, const std::vector<Alias>& bits) {  // most significant first
  if (!d.objects[port].hasRange) alias_[port] = bits[0];
  // by offset from the LSB
  else
    elems_[port].assign(bits.rbegin(), bits.rend());
}

// A net by name, or one bit of it.
bool Flattener::bindNet(const elab::Scope& sc, const elab::PortInfo& pi, uint32_t actual) {
  auto unsupported = [&](const char* what) {
    sink().report(DiagId::HierUnsupported, el.span(actual)).arg(what);
    return false;
  };
  auto quoted = [&](Symbol name) {
    return "`" + std::string(c.strings.str(name)) + "`";
  };
  const NodeKind k = ast.kind(NodeId(actual));
  if (k != NodeKind::Ident && k != NodeKind::Member && k != NodeKind::Index)
    return unsupported("an expression as a port connection");
  const Resolved r = resolveQuietly(actual, sc.parent);
  if (r.entity.kind != elab::Entity::Object) return refuseActual(sc, pi, actual, "it must be connected to a net");
  const uint32_t netId = r.entity.id;
  const elab::Decl &net = d.objects[netId], &port = d.objects[pi.obj];
  if (net.implicit && ts.defaultNettypeNone(ast.mainToken(NodeId(actual))))
    return refuseActual(
        sc, pi, actual,
        quoted(net.name) + " is not declared, and `default_nettype none forbids an implicit net (IEEE 1364-2005 19.2)");
  // A variable may drive a digital input port (IEEE 1364-2005 12.3.9.2): the port reads it.
  const bool digitalInput = port.dir == elab::PortDir::Input && !declDisc(pi.obj).valid() && !net.discipline.valid();
  if (net.kind != elab::ObjKind::Net && !digitalInput)
    return refuseActual(sc, pi, actual,
                        "it is connected to the variable " + quoted(net.name) + ", not to a net (LRM 6.5.4)");
  int64_t index = kWhole;
  if (r.used + 1 == r.comps.size() && r.comps.back().isIndex) {
    if (!el.constInt(sc.parent, r.comps.back().node, index, "a port connection index")) return false;
    if (!net.hasRange) return refuseActual(sc, pi, actual, quoted(net.name) + " is a scalar net and cannot be indexed");
    if (net.range.offset(index) < 0)
      return refuseActual(sc, pi, actual,
                          "the index " + std::to_string(index) + " is outside the range of " + quoted(net.name));
  } else if (!r.whole()) {
    return unsupported("this port connection");
  }
  const uint32_t width = index != kWhole ? 1 : net.width;
  const bool distributed = sc.arrayCount > 1 && width != port.width && width == port.width * sc.arrayCount;
  if (width != port.width && !distributed)
    return refuseActual(
        sc, pi, actual,
        "the port is " + std::to_string(port.width) + " bit(s) wide, the net connected to it " + std::to_string(width));
  if (!portDisciplines(sc, pi, pi.obj, netId, actual)) return false;
  const bool otherRange = index == kWhole && port.hasRange && port.width > 1 &&
                          (port.range.left != net.range.left || port.range.right != net.range.right);
  if (distributed || otherRange) {  // bit by bit, the most significant bits together (LRM 6.5.7)
    std::vector<Alias> bits;
    std::string why;
    if (!connectedBits(sc, actual, port.width, bits, why, digitalInput)) return refuseActual(sc, pi, actual, why);
    takeBits(pi.obj, bits);
  } else if (auto own = portFlowIso_.find(pi.obj); own != portFlowIso_.end() && index == kWhole && !port.hasRange) {
    own->second = Alias{netId, kWhole};
  } else {
    elems_.erase(pi.obj);
    alias_[pi.obj] = Alias{netId, index};
  }
  return true;
}

// The discipline of each net class: the representative's own, else one of its members'.
void Flattener::classDisciplines() {
  // classes with a primitive's port: electrical when nothing else says (E.3.2.2)
  std::unordered_set<uint32_t> primitiveClass;
  for (uint32_t o = 0; o < d.objects.size(); ++o) {
    const elab::Decl& decl = d.objects[o];
    if (decl.kind != elab::ObjKind::Net) continue;
    if (auto el2 = elems_.find(o); el2 != elems_.end()) {  // each bit's net takes the port's discipline
      Symbol disc = declDisc(o);
      for (size_t b = 0; b < el2->second.size(); ++b) {
        uint32_t t = elemTarget(o, decl.range.left >= decl.range.right ? decl.range.right + static_cast<int64_t>(b)
                                                                       : decl.range.right - static_cast<int64_t>(b))
                         .obj;
        if (decl.isPort && isPrimitive(decl.scope)) primitiveClass.insert(t);
        if (disc.valid()) classDisc_.emplace(t, disc);
      }
      continue;
    }
    if (decl.isPort && isPrimitive(decl.scope)) primitiveClass.insert(netTarget(o).obj);
    Symbol disc = declDisc(o);
    if (!disc.valid()) continue;
    Alias t = netTarget(o);
    if (oocDisc_.count(o)) continue;  // an out-of-context declaration decides the class (below)
    auto [it, fresh] = classDisc_.emplace(t.obj, disc);
    if (!fresh && !disciplines_.compatible(it->second, disc)) {
      sink()
          .report(DiagId::HierPortDiscipline, el.span(decl.node))
          .arg(c.strings.str(decl.name))
          .arg(c.strings.str(d.scopes[d.scopes[decl.scope].module].name))
          .arg(c.strings.str(disc))
          .arg(c.strings.str(it->second));
      failed_ = true;
    }
    // The class takes the most specific discipline: one that binds natures wins over a
    // natureless or domainless one (LRM 3.11, 7.x discipline resolution); else the
    // representative's own.
    const bool binds = disciplines_.bindsNature(disc), bound = disciplines_.bindsNature(it->second);
    if (binds > bound || (t.obj == o && binds == bound)) it->second = disc;
  }
  for (const auto& [o, disc] : oocDisc_) {
    const uint32_t net = netTarget(o).obj;
    classDisc_[net] = disc;
    oocNets_.insert(net);
  }
  // the net outside a primitive's own copy of a port is a segment of it too
  for (const auto& [obj, outside] : portFlowIso_)
    if (outside.obj != kNone32 && primitiveClass.count(netTarget(obj).obj))
      primitiveClass.insert(netTarget(outside.obj).obj);
  for (uint32_t rep : primitiveClass) classDisc_.emplace(rep, c.strings.intern("electrical"));
}

// Every continuous segment of a class, for the node's tolerance (LRM 7.2.4).
void Flattener::segmentDisciplines() {
  for (uint32_t o = 0; o < d.objects.size(); ++o) {
    if (d.objects[o].kind != elab::ObjKind::Net) continue;
    Symbol disc = declDisc(o);
    if (!disc.valid()) continue;
    auto join = [&](const Alias& t) {
      std::vector<Symbol>& v = t.index == kWhole ? segDisc_[t.obj] : bitDisc_[{t.obj, t.index}];
      if (std::find(v.begin(), v.end(), disc) == v.end()) v.push_back(disc);
    };
    if (auto bits = elems_.find(o); bits == elems_.end()) join(netTarget(o));
    // a vector port whose bits are different nets
    else
      for (const Alias& t : bits->second)
        if (t.obj != kNone32) join(t);
  }
  for (auto& [bit, v] : bitDisc_)
    if (auto it = classDisc_.find(bit.first);
        it != classDisc_.end() && std::find(v.begin(), v.end(), it->second) == v.end())
      v.push_back(it->second);
  for (auto& [rep, v] : segDisc_)
    if (auto it = classDisc_.find(rep); it != classDisc_.end() && std::find(v.begin(), v.end(), it->second) == v.end())
      v.push_back(it->second);
}

// The discipline of the flat net `obj` stands for: its class's; an instance's own copy of a
// primitive's port whose flow it reads, without an attribute, is a segment of the net
// outside and takes that net's (E.3.2.2).
Symbol Flattener::netClassDisc(uint32_t obj) const {
  if (auto pf = portFlowIso_.find(obj); pf != portFlowIso_.end() && pf->second.obj != kNone32 && !declDisc(obj).valid())
    if (auto it = classDisc_.find(netTarget(pf->second.obj).obj); it != classDisc_.end()) return it->second;
  auto it = classDisc_.find(netTarget(obj).obj);
  return it != classDisc_.end() ? it->second : Symbol();
}

Symbol Flattener::declDisc(uint32_t obj) const {
  if (auto it = oocDisc_.find(obj); it != oocDisc_.end()) return it->second;
  const elab::Decl& o = d.objects[obj];
  if (o.isPort && isPrimitive(o.scope)) {
    if (auto pp = primPortAttr_.find(obj); pp != primPortAttr_.end()) return pp->second;
    auto it = primAttr_.find(o.scope);
    return it != primAttr_.end() ? it->second : Symbol();
  }
  return o.discipline;
}

uint32_t Flattener::scopeDepth(uint32_t s) const {
  uint32_t k = 0;
  for (; d.scopes[s].parent != kNone32; s = d.scopes[s].parent) ++k;
  return k;
}

void Flattener::resolveOocNodesets() {
  for (const OocNodeset& o : oocNodesetDecls_) {
    uint32_t rep = netTarget(o.obj).obj;
    auto [it, fresh] = oocNodeset_.emplace(rep, o);
    if (!fresh && scopeDepth(o.scope) < scopeDepth(it->second.scope)) it->second = o;
  }
}

void Flattener::readOutOfContext() {
  for (uint32_t s = 0; s < d.scopes.size(); ++s) {
    const elab::Scope& sc = d.scopes[s];
    if (sc.kind != elab::ScopeKind::Module) continue;
    for (uint32_t item : ModuleView{ast, NodeId(sc.defNode)}.children()) {
      uint32_t node = el.unwrap(item);
      if (ast.kind(NodeId(node)) != NodeKind::NetDecl) continue;
      Symbol disc = el.tokSym(ast.mainToken(NodeId(node)));
      for (uint32_t ch : ast.list(NodeId(node))) {
        NodeId x(ch);
        if (!oocName(ast, x)) continue;
        uint32_t value = ast.kind(x) == NodeKind::Declarator && ast.list(x).size() > 1 ? ast.list(x).back() : 0;
        if (ast.kind(x) == NodeKind::Declarator) x = NodeId(ast.list(x)[0]);
        std::vector<uint32_t> toks;  // inst, ..., net
        for (NodeId m = x; ast.kind(m) == NodeKind::Member || ast.kind(m) == NodeKind::Ident;
             m = ast.kind(m) == NodeKind::Member ? ast.lhsNode(m) : NodeId()) {
          toks.insert(toks.begin(), ast.mainToken(m));
          if (ast.kind(m) == NodeKind::Ident) break;
        }
        uint32_t cur = s, obj = kNone32;
        size_t k0 = 0;
        if (toks.size() >= 3 && ts.kind(toks[0]) == TK::SystemIdentifier) {  // `$root.top....` (A.9.3)
          cur = kNone32;
          for (uint32_t t : d.topScopes)
            if (d.scopes[t].name == el.tokSym(toks[1])) cur = t;
          k0 = 2;
        }
        for (size_t k = k0; cur != kNone32 && k < toks.size(); ++k) {
          elab::Entity e = d.member(cur, el.tokSym(toks[k]));
          if (k + 1 < toks.size()) {
            if (e.kind != elab::Entity::Scope) break;
            cur = e.id;
          } else if (e.kind == elab::Entity::Object && d.objects[e.id].kind == elab::ObjKind::Net) {
            obj = e.id;
          }
        }
        if (obj == kNone32) {
          rule(x.v, "the out-of-context declaration `" + std::string(el.tokText(toks.front())) +
                        "...` names no net of an instance of this module (LRM 3.10)");
          continue;
        }
        if (value) oocNodesetDecls_.push_back(OocNodeset{obj, value, s});
        // LRM 3.6.2:4: overriding the discipline of a net declared with one needs a compatible discipline.
        if (Symbol own = d.objects[obj].discipline; own.valid() && own != disc && !disciplines_.compatible(own, disc))
          rule(x.v, "the out-of-context declaration gives net `" + std::string(c.strings.str(d.objects[obj].name)) +
                        "`, declared `" + std::string(c.strings.str(own)) + "`, the discipline `" +
                        std::string(c.strings.str(disc)) + "`, which is not compatible with it (LRM 3.6.2, 3.11.1)");
        auto [it, fresh] = oocDisc_.emplace(obj, disc);
        if (!fresh && it->second != disc)
          rule(x.v, "net `" + std::string(c.strings.str(d.objects[obj].name)) +
                        "` is given two disciplines by out-of-context declarations, `" +
                        std::string(c.strings.str(it->second)) + "` and `" + std::string(c.strings.str(disc)) +
                        "` (LRM 7.4.4)");
      }
    }
  }
}

void Flattener::findPrimitives() {
  primitive_.assign(d.scopes.size(), 0);
  std::unordered_set<uint32_t> names;
  for (std::string_view n : {"resistor", "capacitor", "inductor", "iexp", "vexp", "ipulse", "vpulse", "ipwl", "vpwl",
                             "isine", "vsine", "tline", "vccs", "vcvs", "diode", "bjt", "mosfet", "jfet", "mesfet"})
    if (el.spiceNames.count(std::string(n)))
      if (Symbol s = c.strings.find(n); s.valid()) names.insert(s.v);
  if (names.empty()) return;
  for (uint32_t s = 0; s < d.scopes.size(); ++s)
    primitive_[s] = d.scopes[s].kind == elab::ScopeKind::Module && names.count(d.scopes[s].moduleName.v) != 0;
}

// `(* port_discipline = "name" *)` on an instance of a SPICE primitive (LRM E.3.2.1): the
// discipline of its ports. On any other instance the attribute means nothing.
void Flattener::primitiveAttributes() {
  std::unordered_map<uint32_t, uint32_t> attrsOf;  // Instance (or a connection's expression) -> its Attributes
  for (uint32_t i = 1; i < ast.size(); ++i)
    if (ast.kind(NodeId(i)) == NodeKind::Attributed && ast.rhs(NodeId(i)) != 0)
      attrsOf[ast.rhs(NodeId(i))] = ast.lhs(NodeId(i));
  // a connection's: `(* ... *) net` (kept beside the tree)
  for (const auto& [node, attrs] : ast.sideAttributes) attrsOf.emplace(node, attrs);
  auto read = [&](uint32_t attrs) -> Symbol {
    Symbol out;
    for (uint32_t spec : ast.list(NodeId(attrs))) {
      NodeId sp(spec);
      if (ast.kind(sp) != NodeKind::AttrSpec || el.tokText(ast.mainToken(sp)) != "port_discipline") continue;
      NodeId v = ast.lhsNode(sp);
      if (v.v == 0 || ast.kind(v) != NodeKind::StringLit) {
        rule(spec, "the value of `port_discipline` is a string naming a discipline (LRM E.3.2.1)");
        continue;
      }
      std::string_view t = el.tokText(ast.mainToken(v));
      Symbol disc = c.strings.intern(t.substr(1, t.size() >= 2 ? t.size() - 2 : 0));
      const DiscInfo* di = disciplines_.find(disc);
      if (!di) {
        rule(v.v, "`port_discipline` names `" + std::string(c.strings.str(disc)) +
                      "`, which is not a declared discipline (LRM E.3.2.1)");
        continue;
      }
      if (di->discrete) {
        rule(v.v, "`port_discipline` names the discrete discipline `" + std::string(c.strings.str(disc)) +
                      "`; an analog primitive needs a continuous one (LRM E.3.2.1)");
        continue;
      }
      out = disc;
    }
    return out;
  };
  for (uint32_t s = 0; s < d.scopes.size(); ++s) {
    if (!isPrimitive(s) || !d.scopes[s].instanceOf) continue;
    if (auto a = attrsOf.find(d.scopes[s].instanceOf);
        a != attrsOf.end() && ast.kind(NodeId(d.scopes[s].instanceOf)) == NodeKind::Instance)
      if (Symbol disc = read(a->second); disc.valid()) primAttr_[s] = disc;
    // ... or on one connection: `(* port_discipline = "..." *) net` (E.3.2.1).
    const std::vector<elab::PortInfo>& ports = d.modulePorts[s];
    for (const elab::PortBinding& pb : d.scopes[s].bindings)
      if (pb.actual && pb.port < ports.size() && ports[pb.port].obj != kNone32) {
        uint32_t attrs = ast.kind(NodeId(pb.actual)) == NodeKind::Attributed ? ast.lhs(NodeId(pb.actual)) : 0;
        if (!attrs)
          if (auto a = attrsOf.find(pb.actual); a != attrsOf.end()) attrs = a->second;
        if (attrs)
          if (Symbol disc = read(attrs); disc.valid()) primPortAttr_[ports[pb.port].obj] = disc;
      }
  }
}

}  // namespace vams::hier
