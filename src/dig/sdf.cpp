// $sdf_annotate (IEEE 1364-2005 clause 16, 17.2.10): back-annotation from a Standard
// Delay Format file. What is mapped (16.2): IOPATH and DEVICE to module path delays, PATHPULSE to
// their pulse limits, INTERCONNECT, PORT and NETDELAY to the delay of an input port's connection,
// the timing checks to their limits, LABEL to specparams (whose paths are re-evaluated).
// ABSOLUTE replaces a value, INCREMENT adds to it, in the order of the file.
#include <algorithm>
#include <cmath>
#include <fstream>
#include <sstream>

#include "vams/dig/kernel.h"

namespace vams::dig {

namespace {

struct SNode {
  bool list = false;
  std::string atom;  // an atom, or a string with its quotes removed (quoted = true)
  bool quoted = false;
  std::vector<SNode> kids;
  const std::string& head() const {
    static const std::string none;
    return list && !kids.empty() && !kids[0].list ? kids[0].atom : none;
  }
};

bool parseSdf(const std::string& text, SNode& root, std::string& why) {
  std::vector<SNode*> stack;
  root.list = true;
  stack.push_back(&root);
  for (size_t i = 0; i < text.size();) {
    char c = text[i];
    if (std::isspace(static_cast<unsigned char>(c))) {
      ++i;
    } else if (text.compare(i, 2, "//") == 0) {
      while (i < text.size() && text[i] != '\n') ++i;
    } else if (text.compare(i, 2, "/*") == 0) {
      size_t e = text.find("*/", i + 2);
      i = e == std::string::npos ? text.size() : e + 2;
    } else if (c == '(') {
      stack.back()->kids.emplace_back();
      stack.back()->kids.back().list = true;
      stack.push_back(&stack.back()->kids.back());
      ++i;
    } else if (c == ')') {
      if (stack.size() <= 1) {
        why = "an unmatched `)`";
        return false;
      }
      stack.pop_back();
      ++i;
    } else if (c == '"') {
      size_t e = text.find('"', i + 1);
      SNode a;
      a.atom = text.substr(i + 1, (e == std::string::npos ? text.size() : e) - i - 1);
      a.quoted = true;
      stack.back()->kids.push_back(std::move(a));
      i = e == std::string::npos ? text.size() : e + 1;
    } else {
      size_t s = i;
      while (i < text.size() && !std::isspace(static_cast<unsigned char>(text[i])) && text[i] != '(' &&
             text[i] != ')') {
        if (text[i] == '\\' && i + 1 < text.size()) ++i;  // an escaped character of an identifier
        ++i;
      }
      SNode a;
      a.atom = text.substr(s, i - s);
      stack.back()->kids.push_back(std::move(a));
    }
  }
  if (stack.size() != 1) {
    why = "an unclosed `(`";
    return false;
  }
  return true;
}

std::string upper(std::string s) {
  for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  return s;
}

std::string textOf(const SNode& n) {
  if (!n.list) return n.atom;
  std::string s;
  for (const SNode& k : n.kids) s += (s.empty() ? "" : " ") + textOf(k);
  return "(" + s + ")";
}

// The condition of (COND ["name"] condition last) without blanks and parentheses, as
// PathRt::condText has it.
std::string conditionOf(const SNode& n) {
  std::string s;
  auto add = [&](auto&& self, const SNode& k) -> void {
    if (!k.list) {
      for (char c : k.atom)
        if (c != '\\') s += c;
      return;
    }
    for (const SNode& x : k.kids) self(self, x);
  };
  for (size_t i = 1; i + 1 < n.kids.size(); ++i)
    if (!n.kids[i].quoted) add(add, n.kids[i]);
  return Kernel::normalCondition(s);
}

}  // namespace

std::string Kernel::normalCondition(const std::string& text) {
  auto word = [](char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$' || c == '?';
  };
  std::string s;
  for (size_t i = 0; i < text.size(); ++i) {
    size_t q = i;
    if (text[q] == '1') ++q;
    const bool starts = i == 0 || !word(text[i - 1]);
    if (starts && q + 2 < text.size() && text[q] == '\'' && (text[q + 1] | 0x20) == 'b' &&
        (text[q + 2] == '0' || text[q + 2] == '1') && (q + 3 == text.size() || !word(text[q + 3]))) {
      s += text[q + 2];
      i = q + 2;
    } else {
      s += text[i];
    }
  }
  return s;
}

void Kernel::sdfAnnotate(const Instr& in) {
  if (!std::exchange(annotated, true)) digest = designDigest();
  dissolveNetlist();  // it goes by delays and paths
  annotate(in);
  makeNetlist();
}

void Kernel::annotate(const Instr& in) {
  uint32_t n = extra[in.b];
  auto arg = [&](uint32_t i) {
    return extra[in.b + 1 + i];
  };
  auto present = [&](uint32_t i) {
    return i < n && exprs[arg(i)].op != EOp::Empty;
  };
  if (!present(0)) {
    runTimeError(in.node, "`$sdf_annotate` needs the name of an SDF file (IEEE 1364-2005 17.2.10)");
    return;
  }
  std::string file = stringArg(arg(0));
  uint32_t root = scopes[in.scope].module;
  if (present(1)) {
    if (exprs[arg(1)].op != EOp::Scope) {
      runTimeError(in.node, "the second argument of `$sdf_annotate` is a module instance (IEEE 1364-2005 17.2.10)");
      return;
    }
    root = exprs[arg(1)].a;
  }
  int mtm = 1;  // MINIMUM, TYPICAL, MAXIMUM
  if (present(4)) {
    std::string m = upper(stringArg(arg(4)));
    mtm = m == "MINIMUM" ? 0 : m == "MAXIMUM" ? 2 : 1;
  }
  double scale[3] = {1.0, 1.0, 1.0};
  if (present(5)) {
    std::string f = stringArg(arg(5));
    std::stringstream ss(f);
    std::string part;
    for (int k = 0; k < 3 && std::getline(ss, part, ':'); ++k) scale[k] = std::strtod(part.c_str(), nullptr);
  }
  std::string path = fio.resolve(file, true);
  std::ifstream inFile(path);
  if (!inFile) {
    runTimeError(in.node, "cannot open the SDF file `" + file + "` (IEEE 1364-2005 17.2.10)");
    return;
  }
  std::stringstream text;
  text << inFile.rdbuf();
  SNode top;
  std::string why;
  if (!parseSdf(text.str(), top, why) || top.kids.empty() || upper(top.kids[0].head()) != "DELAYFILE") {
    runTimeError(in.node, "`" + file + "` is not an SDF file: " +
                              (why.empty() ? "it does not start with (DELAYFILE" : why) + " (IEEE 1364-2005 16)");
    return;
  }
  const SNode& df = top.kids[0];
  double unit = 1e-9;  // TIMESCALE (16.2.1: default 1 ns)
  char divider = '.';
  for (const SNode& h : df.kids) {
    std::string k = upper(h.head());
    if (k == "TIMESCALE") {
      std::string v;
      for (size_t i = 1; i < h.kids.size(); ++i) v += h.kids[i].atom;
      size_t p = 0;
      while (p < v.size() && (std::isdigit(static_cast<unsigned char>(v[p])) || v[p] == '.')) ++p;
      double num = p ? std::strtod(v.substr(0, p).c_str(), nullptr) : 1.0;
      std::string u = v.substr(p);
      double base = u == "s"    ? 1
                    : u == "ms" ? 1e-3
                    : u == "us" ? 1e-6
                    : u == "ns" ? 1e-9
                    : u == "ps" ? 1e-12
                    : u == "fs" ? 1e-15
                                : 1e-9;
      unit = num * base;
    } else if (k == "DIVIDER" && h.kids.size() > 1 && !h.kids[1].atom.empty()) {
      divider = h.kids[1].atom[0];
    }
  }
  // A value: (v), (min:typ:max) or () which leaves the value as it is; a delay may carry its pulse
  // limits, ((delay) (reject) (error)) (16.5).
  struct Value3 {
    bool empty = true;
    int64_t v = 0;
  };
  struct DelVal {
    Value3 d, r, e;
    bool limits = false;
  };
  int from = 3;  // scale_type (17.2.10): which of the three values the factors apply to; 3: each to its own
  if (present(6)) {
    std::string m = upper(stringArg(arg(6)));
    from = m == "FROM_MINIMUM" ? 0 : m == "FROM_TYPICAL" ? 1 : m == "FROM_MAXIMUM" ? 2 : 3;
  }
  int grid = precision;  // values are rounded to this power of ten: a delay to the precision of its module (19.8)
  auto value = [&](const SNode& r) -> Value3 {
    std::string a;
    for (const SNode& k : r.kids) a += k.atom;
    if (r.kids.empty() || r.kids[0].list) return {};
    std::vector<std::string> parts(1);
    for (char c : a) {
      if (c == ':')
        parts.emplace_back();
      else
        parts.back() += c;
    }
    const std::string& pick = parts[parts.size() == 3 ? static_cast<size_t>(from == 3 ? mtm : from) : 0];
    if (pick.empty()) return {};
    const double steps = std::round(std::strtod(pick.c_str(), nullptr) * scale[mtm] * unit / std::pow(10.0, grid));
    return Value3{false, std::llround(steps * std::pow(10.0, grid - precision))};
  };
  auto values = [&](const SNode& e, size_t first) {
    std::vector<DelVal> out;
    for (size_t k = first; k < e.kids.size(); ++k) {
      const SNode& x = e.kids[k];
      if (!x.list || upper(x.head()) == "RETAIN") continue;  // RETAIN has no place in a module path (16.2.1)
      DelVal d;
      if (!x.kids.empty() && x.kids[0].list) {
        d.limits = x.kids.size() > 1;
        d.d = value(x.kids[0]);
        if (d.limits) d.r = d.e = value(x.kids[1]);
        if (x.kids.size() > 2) d.e = value(x.kids[2]);
      } else {
        d.d = value(x);
      }
      out.push_back(d);
    }
    return out;
  };
  // The instance a CELL names, below `root`.
  auto instances = [&](const SNode& cell, std::vector<uint32_t>& out) {
    std::string type, inst;
    bool wildcard = false, haveInst = false;
    for (const SNode& c : cell.kids) {
      std::string k = upper(c.head());
      if (k == "CELLTYPE" && c.kids.size() > 1) type = c.kids[1].atom;
      if (k == "INSTANCE") {
        haveInst = true;
        if (c.kids.size() > 1) inst = c.kids[1].atom, wildcard = inst == "*";
      }
    }
    if (!haveInst) return;
    if (wildcard) {
      for (uint32_t s = 0; s < scopes.size(); ++s) {
        if (scopes[s].kind != ScopeKind::Module || symText(scopes[s].moduleName) != type) continue;
        for (uint32_t u = s; u != kNone32 && u != 0; u = scopes[u].parent)
          if (u == root) {
            out.push_back(s);
            break;
          }
      }
      return;
    }
    uint32_t s = root;
    std::string part;
    for (size_t i = 0; i <= inst.size() && s != kNone32; ++i) {
      if (i < inst.size() && inst[i] != divider) {
        if (inst[i] == '\\' && i + 1 < inst.size()) ++i;  // an escaped character is one of the name, a divider too
        part += inst[i];
        continue;
      }
      if (part.empty()) continue;
      auto it = scopes[s].names.find(strings.intern(part).v);
      s = it != scopes[s].names.end() && it->second.kind == Entity::Scope ? it->second.id : kNone32;
      part.clear();
    }
    if (s == kNone32) {
      runTimeWarning(in.node, "SDF: no instance `" + inst + "` below `" + scopes[root].path +
                                  "`; its CELL entry is ignored (IEEE 1364-2005 16.2)");
      return;
    }
    if (!type.empty() && symText(scopes[s].moduleName) != type) {
      runTimeWarning(in.node, "SDF: `" + scopes[s].path + "` is a `" + std::string(symText(scopes[s].moduleName)) +
                                  "`, not a `" + type + "`; its CELL entry is ignored (IEEE 1364-2005 16.2)");
      return;
    }
    out.push_back(s);
  };
  // A port as SDF names it: `[inst.]name[bit]`, `name[msb:lsb]`, (edge port), (COND condition port).
  struct Port {
    std::string name, cond;
    bool hasCond = false, ranged = false;
    int64_t left = 0, right = 0;
    sim::EdgeSet edges = 0;  // 0: none given, which matches any
  };
  auto portOf = [&](const SNode& node) {
    Port p;
    const SNode* n = &node;
    while (n->list && !n->kids.empty()) {
      std::string k = upper(n->head());
      if (k == "COND")
        p.hasCond = true, p.cond = conditionOf(*n);
      else if (k == "POSEDGE")
        p.edges = sim::kPosedge;
      else if (k == "NEGEDGE")
        p.edges = sim::kNegedge;
      else if (k.size() == 2)
        p.edges = sim::edgeDescriptor(static_cast<char>(std::tolower(k[0])), static_cast<char>(std::tolower(k[1])));
      n = &n->kids.back();
    }
    const std::string& a = n->atom;
    size_t i = 0;
    for (; i < a.size() && a[i] != '['; ++i) {
      if (a[i] == '\\' && i + 1 < a.size()) ++i;
      p.name += a[i];
    }
    if (i < a.size()) {
      p.ranged = true;
      p.left = p.right = std::strtoll(a.c_str() + i + 1, nullptr, 10);
      if (size_t c = a.find(':', i); c != std::string::npos) p.right = std::strtoll(a.c_str() + c + 1, nullptr, 10);
    }
    return p;
  };
  // The bits [lo, lo + width) of `obj` that a port names; false: outside it.
  auto bitsOf = [&](const Port& p, uint32_t obj, uint32_t& lo, uint32_t& width) {
    lo = 0, width = objects[obj].width;
    if (!p.ranged) return true;
    int64_t a = objects[obj].range.offset(p.left), b = objects[obj].range.offset(p.right);
    if (a < 0 || b < 0) return false;
    lo = static_cast<uint32_t>(std::min(a, b)), width = static_cast<uint32_t>(std::max(a, b)) - lo + 1;
    return true;
  };
  auto objectIn = [&](uint32_t scope, const std::string& pathText) -> uint32_t {
    uint32_t s = scope;
    std::string part;
    for (size_t i = 0; i < pathText.size(); ++i) {
      if (pathText[i] != divider) {
        part += pathText[i];
        continue;
      }
      auto it = scopes[s].names.find(strings.intern(part).v);
      if (it == scopes[s].names.end() || it->second.kind != Entity::Scope) return kNone32;
      s = it->second.id;
      part.clear();
    }
    auto it = scopes[s].names.find(strings.intern(part).v);
    return it != scopes[s].names.end() && it->second.kind == Entity::Object ? it->second.id : kNone32;
  };
  // 16.2.1: the module paths an entry annotates. Without a condition all paths between the ports,
  // with one those that have the same; CONDELSE the ifnone path. An edge asks for that edge. A path
  // of vectors is split when the entry names only some of its bits. No `from`: every path to `to`.
  enum class Which { All, Cond, Else };
  auto pathsOf = [&](uint32_t scope, const Port* src, const Port* dst, Which which, const std::string& cond) {
    std::vector<uint32_t> out;
    auto cover = [&](const Port& p, uint32_t obj, uint32_t lo,
                     uint32_t width) {  // 0 apart, 1 some bits of the path, 2 all
      uint32_t l = 0, w = 0;
      if (symText(objects[obj].name) != p.name || !bitsOf(p, obj, l, w) || l + w <= lo || lo + width <= l) return 0;
      return l <= lo && lo + width <= l + w ? 2 : 1;
    };
    for (uint32_t i = 0; i < paths.size(); ++i) {
      if (paths[i].scope != scope) continue;
      if (which == Which::Cond ? paths[i].condText != cond || paths[i].cond == kNone32
                               : which == Which::Else && !paths[i].ifnone)
        continue;
      if (src && src->edges &&
          src->edges != (paths[i].edge == 1   ? sim::kPosedge
                         : paths[i].edge == 2 ? sim::kNegedge
                                              : 0))
        continue;
      int d = dst ? cover(*dst, paths[i].dst, paths[i].dstLo, paths[i].dstWidth) : 2;
      if (!d) continue;
      bool all = d == 2, some = !src;
      for (size_t k = 0; src && k < paths[i].srcs.size(); ++k) {
        int c = cover(*src, paths[i].srcs[k], paths[i].srcLo[k], paths[i].srcWidth[k]);
        some = some || c;
        all = all && (c == 2 || paths[i].edge != 0);
      }
      if (!some) continue;
      if (all) {
        out.push_back(i);
        continue;
      }
      splitPath(i);  // the pieces follow at the end of the list; this one is looked at again
      --i;
    }
    return out;
  };
  // 16.6: which of the 1, 2, 3 or 6 values a transition takes; the transitions of x follow from the first six.
  auto valueOf = [](size_t n, size_t slot) -> size_t {
    static const uint8_t two[6] = {0, 1, 0, 0, 1, 1}, three[6] = {0, 1, 2, 0, 2, 1};
    return n == 1 ? 0 : n == 2 ? two[slot] : n < 6 ? std::min<size_t>(three[slot], n - 1) : slot;
  };
  auto annotate = [&](uint64_t delay[12], const std::vector<DelVal>& v, bool increment) {
    auto put = [&](uint64_t& t, const Value3& x) {
      if (!x.empty) t = static_cast<uint64_t>(std::max<int64_t>((increment ? static_cast<int64_t>(t) : 0) + x.v, 0));
    };
    if (v.size() >= 12) {
      for (size_t k = 0; k < 12; ++k) put(delay[k], v[k].d);
      return;
    }
    std::vector<uint64_t> six(delay, delay + 6);
    for (size_t k = 0; k < 6; ++k) put(six[k], v[valueOf(v.size(), k)].d);
    spreadDelays(six, delay);
  };
  auto applyPath = [&](PathRt& p, const std::vector<DelVal>& v, bool increment) {
    if (v.empty()) return;
    annotate(p.delay, v, increment);
    p.delayExprs.clear();  // a LABEL re-evaluates only what the source computed
    if (std::none_of(v.begin(), v.end(), [](const DelVal& d) { return d.limits; })) return;
    std::vector<DelVal> r = v, e = v;
    for (size_t k = 0; k < v.size(); ++k) {
      r[k].d = v[k].limits ? v[k].r : v[k].d;
      e[k].d = v[k].limits ? v[k].e : v[k].d;
    }
    uint64_t rej[12], err[12];
    for (size_t k = 0; k < 12; ++k)
      rej[k] = p.limits.empty() ? p.delay[k] : p.limits[k], err[k] = p.limits.empty() ? p.delay[k] : p.limits[k + 12];
    annotate(rej, r, increment);
    annotate(err, e, increment);
    p.limits.assign(rej, rej + 12);
    p.limits.insert(p.limits.end(), err, err + 12);
  };
  // 16.2.4: the input ports an INTERCONNECT, PORT or NETDELAY entry delays.
  auto delayInputs = [&](uint32_t port, uint32_t src, const Port& p, const std::vector<DelVal>& v, bool increment) {
    uint32_t lo = 0, width = 0;
    bool any = false;
    if (v.empty() || !bitsOf(p, port, lo, width)) return false;
    if (!p.ranged) width = 0;
    for (ContAssign& a : assigns) {
      if (!a.isPort || a.pathOut != kNone32 || lvals[a.lval].obj == kNone32 || rep(lvals[a.lval].obj) != rep(port))
        continue;
      annotate(loadDelay(a, src, lo, width).ticks, v, increment);
      any = true;
    }
    return any;
  };
  // DEVICE (16.2.1): all module paths to the output, or to every output; without paths, the
  // primitives and assignments that drive the module's outputs.
  auto device = [&](uint32_t scope, const Port* out, const std::vector<DelVal>& v, bool increment) {
    std::vector<uint32_t> ids = pathsOf(scope, nullptr, out, Which::All, "");
    for (uint32_t id : ids) applyPath(paths[id], v, increment);
    if (!ids.empty() || v.empty()) return;
    const double inUnit = std::pow(10.0, precision - scopes[scope].timeUnit);
    auto constants = [&](uint32_t delay[3], uint8_t& n) {
      uint32_t fresh[3];
      for (size_t k = 0; k < 3; ++k) {  // rise, fall, turn-off: the transitions 01, 10, 0z
        const Value3& x = v[valueOf(v.size(), k)].d;
        double old = k < n && delay[k] != kNone32 ? static_cast<double>(delayOf(delay[k], scope))
                     : n == 2 ? static_cast<double>(std::min(delayOf(delay[0], scope), delayOf(delay[1], scope)))
                     : n == 1 ? static_cast<double>(delayOf(delay[0], scope))
                              : 0.0;
        double t = x.empty ? old : std::max(0.0, (increment ? old : 0.0) + static_cast<double>(x.v));
        Expr e;
        e.op = EOp::RealConst;
        e.flags = elab::EF_Real;
        e.width = 64;
        e.a = static_cast<uint32_t>(realConsts.size());
        realConsts.push_back(t * inUnit);
        exprs.push_back(e);
        fresh[k] = static_cast<uint32_t>(exprs.size() - 1);
      }
      std::copy(fresh, fresh + 3, delay);
      n = 3;
    };
    auto drivesOutput = [&](const std::vector<uint32_t>& list) {
      for (uint32_t d : list) {
        if (drivers[d].obj == kNone32) continue;
        for (const auto& [name, ent] : scopes[scope].names)
          if (ent.kind == Entity::Object && objects[ent.id].isPort && objects[ent.id].dir != elab::PortDir::Input &&
              rep(ent.id) == drivers[d].obj && (!out || symText(objects[ent.id].name) == out->name))
            return true;
      }
      return false;
    };
    for (Gate& g : gates)
      if (g.scope == scope && drivesOutput(g.outDrivers)) constants(g.delay, g.delays);
    for (ContAssign& a : assigns)
      if (a.scope == scope && !a.isPort && drivesOutput(a.drivers)) constants(a.delay, a.delays);
  };
  std::ofstream log;  // the log_file argument: a line for each annotation
  if (present(3))
    if (std::string f = stringArg(arg(3)); !f.empty()) log.open(fio.resolve(f, false), std::ios::app);
  auto logged = [&](uint32_t scope, const SNode& e, size_t count) {
    if (log)
      log << scopes[scope].path << ": " << e.head() << ' ' << (e.kids.size() > 1 ? textOf(e.kids[1]) : "") << ' '
          << (e.kids.size() > 2 ? textOf(e.kids[2]) : "") << ": " << count << " annotated\n";
  };
  auto delayEntry = [&](uint32_t scope, const SNode& e, bool increment) {
    std::string ek = upper(e.head());
    Which which = Which::All;
    std::string cond;
    const SNode* io = &e;
    if (ek == "COND" || ek == "CONDELSE") {
      which = ek == "COND" ? Which::Cond : Which::Else;
      if (ek == "COND") cond = conditionOf(e);
      if (e.kids.size() < 2 || !e.kids.back().list) return;
      io = &e.kids.back();
      ek = upper(io->head());
    }
    if (ek == "IOPATH") {
      if (io->kids.size() < 4) return;
      Port a = portOf(io->kids[1]), b = portOf(io->kids[2]);
      std::vector<uint32_t> ids = pathsOf(scope, &a, &b, which, cond);
      if (ids.empty())
        runTimeWarning(in.node, "SDF: `" + scopes[scope].path + "` has no module path from `" + a.name + "` to `" +
                                    b.name + "`" + (which == Which::Cond ? " with this condition" : "") +
                                    " (IEEE 1364-2005 16.2.1)");
      std::vector<DelVal> v = values(*io, 3);
      for (uint32_t id : ids) applyPath(paths[id], v, increment);
      logged(scope, *io, ids.size());
    } else if (ek == "DEVICE") {
      bool named = e.kids.size() > 1 && !e.kids[1].list;
      Port out;
      if (named) out = portOf(e.kids[1]);
      device(scope, named ? &out : nullptr, values(e, named ? 2 : 1), increment);
      logged(scope, e, 1);
    } else if (ek == "INTERCONNECT" || ek == "PORT") {
      size_t at = ek == "INTERCONNECT" ? 2 : 1;
      if (e.kids.size() <= at + 1) return;
      Port to = portOf(e.kids[at]);
      uint32_t src = kNone32, dst = objectIn(scope, to.name);
      if (at == 2) src = objectIn(scope, portOf(e.kids[1]).name);
      if (dst == kNone32 || !delayInputs(dst, src, to, values(e, at + 1), increment))
        runTimeWarning(
            in.node, "SDF: no input port `" + to.name + "` below `" + scopes[scope].path + "` (IEEE 1364-2005 16.2.4)");
      logged(scope, e, 1);
    } else if (ek == "NETDELAY") {  // every input port on the net
      if (e.kids.size() < 3) return;
      Port n = portOf(e.kids[1]);
      uint32_t net = objectIn(scope, n.name);
      std::vector<DelVal> v = values(e, 2);
      if (net == kNone32 || v.empty()) {
        runTimeWarning(in.node,
                       "SDF: no net `" + n.name + "` below `" + scopes[scope].path + "` (IEEE 1364-2005 16.2.4)");
        return;
      }
      for (ContAssign& a : assigns) {  // an output port names the net outside it
        if (a.pathOut == net && lvals[a.lval].op == LOp::Whole) net = lvals[a.lval].obj;
      }
      for (ContAssign& a : assigns)
        if (a.isPort && a.pathOut == kNone32 && exprs[a.expr].op == EOp::Read && rep(exprs[a.expr].a) == rep(net))
          annotate(loadDelay(a, kNone32, 0, 0).ticks, v, increment);
      logged(scope, e, 1);
    }
  };
  auto pulseEntry = [&](uint32_t scope, const SNode& e, bool percent) {
    bool named = e.kids.size() > 2 && !(e.kids[1].list && value(e.kids[1]).empty == false) &&
                 !(e.kids[1].list && e.kids[1].kids.empty());
    Port a, b;
    if (named) a = portOf(e.kids[1]), b = portOf(e.kids[2]);
    std::vector<DelVal> v = values(e, named ? 3 : 1);
    if (v.empty()) return;
    for (uint32_t id : pathsOf(scope, named ? &a : nullptr, named ? &b : nullptr, Which::All, "")) {
      PathRt& p = paths[id];
      if (p.limits.empty())
        p.limits.assign(p.delay, p.delay + 12), p.limits.insert(p.limits.end(), p.delay, p.delay + 12);
      for (size_t k = 0; k < 12; ++k) {
        auto limit = [&](const Value3& x) {  // a percentage was read as a time
          return static_cast<uint64_t>(
              std::max<int64_t>(percent ? std::llround(static_cast<double>(p.delay[k]) * static_cast<double>(x.v) *
                                                       std::pow(10.0, precision) / unit / 100.0)
                                        : x.v,
                                0));
        };
        if (!v[0].d.empty) p.limits[k] = limit(v[0].d);
        const Value3& last = v.back().d;
        if (!last.empty) p.limits[k + 12] = std::max(p.limits[k], limit(last));
      }
    }
  };
  // Table 16-2: an entry sets the checks of its own kind and the combined ones that hold its limit.
  auto checkEntry = [&](uint32_t scope, const SNode& e) {
    using K = sim::TimingCheckKind;
    struct Map {
      std::string_view name;
      K kind;
      int first, second;  // which value is the check's first and second limit; -1: left as it is
    };
    static const Map kMap[] = {
        {"SETUP", K::Setup, 0, -1},          {"SETUP", K::Setuphold, 0, -1},   {"HOLD", K::Hold, 0, -1},
        {"HOLD", K::Setuphold, -1, 0},       {"SETUPHOLD", K::Setup, 0, -1},   {"SETUPHOLD", K::Hold, 1, -1},
        {"SETUPHOLD", K::Setuphold, 0, 1},   {"RECOVERY", K::Recovery, 0, -1}, {"RECOVERY", K::Recrem, 0, -1},
        {"REMOVAL", K::Removal, 0, -1},      {"REMOVAL", K::Recrem, -1, 0},    {"RECREM", K::Recovery, 0, -1},
        {"RECREM", K::Removal, 1, -1},       {"RECREM", K::Recrem, 0, 1},      {"SKEW", K::Skew, 0, -1},
        {"BIDIRECTSKEW", K::Fullskew, 0, 1}, {"WIDTH", K::Width, 0, -1},       {"PERIOD", K::Period, 0, -1},
        {"NOCHANGE", K::Nochange, 0, 1},
    };
    std::string ek = upper(e.head());
    const bool one = ek == "WIDTH" || ek == "PERIOD";
    if (e.kids.size() < (one ? 3u : 4u)) return;
    // SDF names the data before the clock, the control before the clock, or the reference before the
    // data: the ports are told apart by what the check calls them.
    Port first = portOf(e.kids[1]), second = one ? Port{} : portOf(e.kids[2]);
    std::vector<DelVal> v = values(e, one ? 2 : 3);
    size_t count = 0;
    for (const Map& m : kMap) {
      if (m.name != ek) continue;
      for (TimingCheckRt& t : timingChecks) {
        if (t.scope != scope || t.check.spec().kind != m.kind) continue;
        auto matches = [&](const Port& p, uint32_t sig, sim::EdgeSet edges, const TimingCond& c) {
          return sig != kNone32 && symText(objects[sig].name) == p.name && (!p.edges || p.edges == edges) &&
                 (!p.hasCond || p.cond == c.text);
        };
        auto asRef = [&](const Port& p) {
          return matches(p, t.refSig, t.check.spec().refEdges, t.refCond);
        };
        auto asData = [&](const Port& p) {
          return matches(p, t.dataSig, t.check.spec().dataEdges, t.dataCond);
        };
        if (one ? !asRef(first) : !(asRef(first) && asData(second)) && !(asData(first) && asRef(second))) continue;
        sim::TimingCheckSpec spec = t.check.spec();
        auto limit = [&](int which, int64_t& raw, uint64_t& field) {
          if (which < 0 || static_cast<size_t>(which) >= v.size() || v[static_cast<size_t>(which)].d.empty) return;
          raw = v[static_cast<size_t>(which)].d.v;
          field = static_cast<uint64_t>(std::max<int64_t>(raw, 0));
        };
        limit(m.first, t.rawLimit, spec.limit);
        limit(m.second, t.rawLimit2, spec.limit2);
        if (m.kind == K::Nochange) spec.startOffset = t.rawLimit, spec.endOffset = t.rawLimit2;
        t.check.setSpec(spec);
        ++count;
      }
    }
    if (!count)
      runTimeWarning(in.node, "SDF: `" + scopes[scope].path + "` has no timing check for the " + ek + " entry of `" +
                                  first.name + "` (IEEE 1364-2005 16.2.2)");
    logged(scope, e, count);
  };
  auto labelEntry = [&](uint32_t scope, const SNode& e, bool increment) {
    // (name value): a specparam of the cell; its paths are re-evaluated (16.2.3).
    if (!e.list || e.kids.size() < 2) return;
    const std::string& name = e.kids[0].atom;
    auto it = scopes[scope].names.find(strings.intern(name).v);
    if (it == scopes[scope].names.end() || it->second.kind != Entity::Param) {
      runTimeWarning(in.node,
                     "SDF: `" + scopes[scope].path + "` has no specparam `" + name + "` (IEEE 1364-2005 16.2.3)");
      return;
    }
    Value3 x = value(e.kids[1]);
    if (x.empty) return;
    Param& pr = params[it->second.id];
    double inModule = static_cast<double>(x.v) * std::pow(10.0, precision - scopes[scope].timeUnit);
    double old = pr.isReal ? pr.real : lv::toReal(pr.value, pr.isSigned);
    double nv = increment ? old + inModule : inModule;
    if (pr.isReal)
      pr.real = nv;
    else
      pr.value = lv::fromReal(nv, std::max<uint32_t>(pr.value.width(), 32));
    for (PathRt& p : paths)
      if (p.scope == scope && !p.delayExprs.empty()) pathDelayValues(p);
  };
  for (const SNode& cell : df.kids) {
    if (upper(cell.head()) != "CELL") continue;
    std::vector<uint32_t> targets;
    instances(cell, targets);
    for (uint32_t scope : targets)
      for (const SNode& sec : cell.kids) {
        std::string kind = upper(sec.head());
        if (kind == "TIMINGCHECK") {
          grid = scopes[scope].timePrec;
          for (const SNode& e : sec.kids)
            if (e.list) checkEntry(scope, e);
          grid = precision;
          if (!negativeTiming) continue;
          size_t first = 0;
          while (first < timingChecks.size() && timingChecks[first].scope != scope) ++first;
          size_t last = first;
          while (last < timingChecks.size() && timingChecks[last].scope == scope) ++last;
          negativeTimingDelays(first, last);
        } else if (kind == "DELAY" || kind == "LABEL") {
          for (const SNode& mode : sec.kids) {
            std::string m = upper(mode.head());
            if (m == "PATHPULSE" || m == "PATHPULSEPERCENT")
              pulseEntry(scope, mode, m == "PATHPULSEPERCENT");  // directly under DELAY
            if (m != "ABSOLUTE" && m != "INCREMENT") continue;
            for (const SNode& e : mode.kids) {
              if (!e.list) continue;
              if (kind == "LABEL")
                labelEntry(scope, e, m == "INCREMENT");
              else {
                grid = scopes[scope].timePrec;
                delayEntry(scope, e, m == "INCREMENT");
                grid = precision;
              }
            }
          }
        }
      }
  }
}

}  // namespace vams::dig
