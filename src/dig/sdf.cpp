// $sdf_annotate (IEEE 1364-2005 clause 16, 17.2.10): back-annotation from a Standard
// Delay Format file. What is mapped (16.2): IOPATH to module path delays, PATHPULSE to
// their pulse limits, INTERCONNECT and PORT to the delay of an input port's connection,
// the timing checks to their limits, LABEL to specparams (whose paths are re-evaluated).
// ABSOLUTE replaces a value, INCREMENT adds to it, in the order of the file.
#include <cmath>
#include <fstream>
#include <sstream>

#include "vams/dig/kernel.h"

namespace vams::dig {

namespace {

struct SNode {
  bool list = false;
  std::string atom;   // an atom, or a string with its quotes removed (quoted = true)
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
      while (i < text.size() && !std::isspace(static_cast<unsigned char>(text[i])) && text[i] != '(' && text[i] != ')') {
        if (text[i] == '\\' && i + 1 < text.size()) ++i;   // an escaped character of an identifier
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

}  // namespace

void Kernel::sdfAnnotate(const Instr& in) {
  fastAssigns_.clear();   // an annotation may give continuous assignments delays: the general path from now on
  uint32_t n = extra[in.b];
  auto arg = [&](uint32_t i) { return extra[in.b + 1 + i]; };
  auto present = [&](uint32_t i) { return i < n && exprs[arg(i)].op != EOp::Empty; };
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
  int mtm = 1;   // MINIMUM, TYPICAL, MAXIMUM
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
    runTimeError(in.node, "`" + file + "` is not an SDF file: " + (why.empty() ? "it does not start with (DELAYFILE" : why) + " (IEEE 1364-2005 16)");
    return;
  }
  const SNode& df = top.kids[0];
  double unit = 1e-9;   // TIMESCALE (16.2.1: default 1 ns)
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
      double base = u == "s" ? 1 : u == "ms" ? 1e-3 : u == "us" ? 1e-6 : u == "ns" ? 1e-9 : u == "ps" ? 1e-12 : u == "fs" ? 1e-15 : 1e-9;
      unit = num * base;
    } else if (k == "DIVIDER" && h.kids.size() > 1 && !h.kids[1].atom.empty()) {
      divider = h.kids[1].atom[0];
    }
  }
  // A value: (v), (min:typ:max), or () which leaves the value as it is.
  auto value = [&](const SNode& r, bool& empty, int which) -> double {
    empty = true;
    if (!r.list || r.kids.empty()) return 0.0;
    std::string a = r.kids[0].atom;
    std::vector<std::string> parts;
    std::stringstream ss(a);
    std::string p;
    while (std::getline(ss, p, ':')) parts.push_back(p);
    if (parts.empty()) return 0.0;
    std::string pick = parts.size() == 3 ? parts[static_cast<size_t>(which)] : parts[0];
    if (pick.empty()) return 0.0;
    empty = false;
    return std::strtod(pick.c_str(), nullptr) * scale[parts.size() == 3 ? which : 1];
  };
  auto ticks = [&](double v) -> int64_t { return std::llround(v * unit / std::pow(10.0, precision)); };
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
        if (inst[i] != '\\') part += inst[i];
        continue;
      }
      if (part.empty()) continue;
      auto it = scopes[s].names.find(strings.intern(part).v);
      s = it != scopes[s].names.end() && it->second.kind == Entity::Scope ? it->second.id : kNone32;
      part.clear();
    }
    if (s == kNone32) {
      runTimeWarning(in.node, "SDF: no instance `" + inst + "` below `" + scopes[root].path + "`; its CELL entry is ignored (IEEE 1364-2005 16.2)");
      return;
    }
    if (!type.empty() && symText(scopes[s].moduleName) != type) {
      runTimeWarning(in.node, "SDF: `" + scopes[s].path + "` is a `" + std::string(symText(scopes[s].moduleName)) + "`, not a `" + type + "`; its CELL entry is ignored (IEEE 1364-2005 16.2)");
      return;
    }
    out.push_back(s);
  };
  // A port of an instance: `name`, `name[3]`, or (edge name); and `inst.port` paths.
  auto portName = [&](const SNode& p) -> std::string {
    std::string a = p.list ? (p.kids.size() > 1 ? p.kids[1].atom : std::string()) : p.atom;
    size_t b = a.find('[');
    return b == std::string::npos ? a : a.substr(0, b);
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
    return it != scopes[s].names.end() && it->second.kind == Entity::Object ? rep(it->second.id) : kNone32;
  };
  auto pathsOf = [&](uint32_t scope, const std::string& from, const std::string& to) {
    std::vector<uint32_t> out;
    for (uint32_t i = 0; i < paths.size(); ++i) {
      const PathRt& p = paths[i];
      if (p.scope != scope || symText(objects[p.dst].name) != to) continue;
      for (uint32_t src : p.srcs)
        if (symText(objects[src].name) == from) {
          out.push_back(i);
          break;
        }
    }
    return out;
  };
  // A delay list: 1, 2, 3, 6 or 12 values onto a path's 12 transition delays.
  auto applyPath = [&](PathRt& p, const std::vector<int64_t>& v, const std::vector<bool>& empty, bool increment) {
    std::vector<uint64_t> base;
    uint64_t now12[12];
    for (int k = 0; k < 12; ++k) now12[k] = p.delay[k];
    // The current values in the order of the list (Table 14-2 slots 0..5, all 12 for 12).
    for (size_t k = 0; k < v.size(); ++k) {
      int64_t cur = static_cast<int64_t>(now12[std::min<size_t>(k, 11)]);
      if (v.size() == 3 && k == 2) cur = static_cast<int64_t>(now12[2]);
      int64_t nv = empty[k] ? cur : increment ? cur + v[k] : v[k];
      base.push_back(static_cast<uint64_t>(std::max<int64_t>(nv, 0)));
    }
    if (base.empty()) return;
    spreadDelays(base, p.delay);
  };
  auto values = [&](const SNode& e, size_t from, std::vector<int64_t>& v, std::vector<bool>& empty) {
    for (size_t k = from; k < e.kids.size(); ++k) {
      if (!e.kids[k].list) continue;
      bool none = false;
      double x = value(e.kids[k], none, mtm);
      v.push_back(ticks(x));
      empty.push_back(none);
    }
  };
  for (const SNode& cell : df.kids) {
    if (upper(cell.head()) != "CELL") continue;
    std::vector<uint32_t> targets;
    instances(cell, targets);
    for (uint32_t scope : targets) {
      for (const SNode& sec : cell.kids) {
        std::string kind = upper(sec.head());
        if (kind == "DELAY" || kind == "LABEL") {
          for (const SNode& mode : sec.kids) {
            std::string m = upper(mode.head());
            bool increment = m == "INCREMENT";
            if (m == "PATHPULSE" || m == "PATHPULSEPERCENT") {   // directly under DELAY
              if (mode.kids.size() < 4) continue;
              std::vector<int64_t> v;
              std::vector<bool> empty;
              values(mode, 3, v, empty);
              for (uint32_t id : pathsOf(scope, portName(mode.kids[1]), portName(mode.kids[2]))) {
                PathRt& p = paths[id];
                uint64_t d = p.delay[0];
                auto lim = [&](size_t k) -> uint64_t { return m == "PATHPULSE" ? static_cast<uint64_t>(std::max<int64_t>(v[k], 0)) : static_cast<uint64_t>(std::llround(double(d) * double(v[k]) / 100.0 * std::pow(10.0, precision) / unit)); };
                if (v.empty() || empty[0]) continue;
                p.hasLimits = true;
                p.reject = lim(0);
                p.error = v.size() > 1 && !empty[1] ? std::max(p.reject, lim(1)) : p.reject;
              }
              continue;
            }
            if (m != "ABSOLUTE" && m != "INCREMENT") continue;
            for (const SNode& e : mode.kids) {
              std::string ek = upper(e.head());
              if (kind == "LABEL") {
                // (name value): a specparam of the cell; its paths are re-evaluated (16.2.4).
                if (!e.list || e.kids.empty() || e.kids.size() < 2) continue;
                std::string name = e.kids[0].atom;
                auto it = scopes[scope].names.find(strings.intern(name).v);
                if (it == scopes[scope].names.end() || it->second.kind != Entity::Param) {
                  runTimeWarning(in.node, "SDF: `" + scopes[scope].path + "` has no specparam `" + name + "` (IEEE 1364-2005 16.2.4)");
                  continue;
                }
                bool none = false;
                double x = value(e.kids[1], none, mtm);
                if (none) continue;
                Param& pr = params[it->second.id];
                double sdfInModule = x * unit / std::pow(10.0, scopes[scope].timeUnit);
                double old = pr.isReal ? pr.real : lv::toReal(pr.value, pr.isSigned);
                double nv = increment ? old + sdfInModule : sdfInModule;
                if (pr.isReal) pr.real = nv;
                else pr.value = lv::fromReal(nv, std::max<uint32_t>(pr.value.width(), 32));
                for (PathRt& p : paths)
                  if (p.scope == scope && !p.delayExprs.empty()) pathDelayValues(p);
                continue;
              }
              if (ek == "IOPATH" || (ek == "COND" && e.kids.size() > 2)) {
                const SNode& io = ek == "COND" ? e.kids.back() : e;
                if (upper(io.head()) != "IOPATH" || io.kids.size() < 3) continue;
                std::vector<int64_t> v;
                std::vector<bool> empty;
                values(io, 3, v, empty);
                if (v.empty()) continue;
                std::vector<uint32_t> ids = pathsOf(scope, portName(io.kids[1]), portName(io.kids[2]));
                if (ids.empty()) runTimeWarning(in.node, "SDF: `" + scopes[scope].path + "` has no module path from `" + portName(io.kids[1]) + "` to `" + portName(io.kids[2]) + "` (IEEE 1364-2005 16.2.2)");
                for (uint32_t id : ids) applyPath(paths[id], v, empty, increment);
              } else if (ek == "INTERCONNECT" || ek == "PORT") {
                // The delay of the connection into an input port (16.2.2).
                size_t at = ek == "INTERCONNECT" ? 2 : 1;
                if (e.kids.size() <= at) continue;
                std::string dst = e.kids[at].list ? portName(e.kids[at]) : e.kids[at].atom;
                uint32_t obj = objectIn(scope, dst);
                std::vector<int64_t> v;
                std::vector<bool> empty;
                values(e, at + 1, v, empty);
                if (obj == kNone32 || v.empty()) {
                  runTimeWarning(in.node, "SDF: no port `" + dst + "` below `" + scopes[scope].path + "` (IEEE 1364-2005 16.2.2)");
                  continue;
                }
                for (ContAssign& a : assigns) {
                  if (!a.isPort || lvals[a.lval].obj == kNone32 || rep(lvals[a.lval].obj) != obj) continue;
                  uint64_t t3[3];
                  for (int k = 0; k < 3; ++k) {
                    size_t idx = v.size() == 1 ? 0 : v.size() == 2 ? (k == 2 ? 0 : k) : std::min<size_t>(k, v.size() - 1);
                    int64_t cur = a.sdfDelay ? static_cast<int64_t>(a.sdfTicks[k]) : 0;
                    int64_t nv = empty[idx] ? cur : increment ? cur + v[idx] : v[idx];
                    t3[k] = static_cast<uint64_t>(std::max<int64_t>(nv, 0));
                  }
                  if (v.size() == 2) t3[2] = std::min(t3[0], t3[1]);
                  a.sdfDelay = true;
                  for (int k = 0; k < 3; ++k) a.sdfTicks[k] = t3[k];
                }
              }
            }
          }
        } else if (kind == "TIMINGCHECK") {
          for (const SNode& e : sec.kids) {
            std::string ek = upper(e.head());
            using K = sim::TimingCheckKind;
            K k;
            bool dataFirst = true;   // SDF: (SETUP data ref v), (HOLD data ref v), (SETUPHOLD data ref s h)
            if (ek == "SETUP") k = K::Setup;
            else if (ek == "HOLD") k = K::Hold;
            else if (ek == "SETUPHOLD") k = K::Setuphold;
            else if (ek == "RECOVERY") k = K::Recovery;
            else if (ek == "REMOVAL") k = K::Removal;
            else if (ek == "RECREM") k = K::Recrem;
            else if (ek == "SKEW") k = K::Skew, dataFirst = false;
            else if (ek == "WIDTH") k = K::Width;
            else if (ek == "PERIOD") k = K::Period;
            else continue;
            bool one = k == K::Width || k == K::Period;
            if (e.kids.size() < (one ? 3u : 4u)) continue;
            std::string first = portName(e.kids[1]), second = one ? std::string() : portName(e.kids[2]);
            std::vector<int64_t> v;
            std::vector<bool> empty;
            values(e, one ? 2 : 3, v, empty);
            if (v.empty()) continue;
            for (TimingCheckRt& t : timingChecks) {
              if (t.scope != scope || t.check.spec().kind != k) continue;
              auto nameOf = [&](uint32_t o) { return o == kNone32 ? std::string() : std::string(symText(objects[o].name)); };
              std::string ref = nameOf(t.refSig), data = nameOf(t.dataSig);
              bool match = one ? ref == first : dataFirst ? (data == first && ref == second) : (ref == first && data == second);
              if (!match) continue;
              sim::TimingCheckSpec spec = t.check.spec();
              if (!empty[0]) spec.limit = static_cast<uint64_t>(std::max<int64_t>(v[0], 0));
              if (v.size() > 1 && !empty[1]) spec.limit2 = static_cast<uint64_t>(std::max<int64_t>(v[1], 0));
              t.check = sim::TimingCheck(spec);
            }
          }
        }
      }
    }
  }
}

}  // namespace vams::dig
