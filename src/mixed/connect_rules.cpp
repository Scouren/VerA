// Reading and checking the connect rules of a design (connect_rules.h).
#include "connect_rules.h"

#include <algorithm>

namespace vams::mixed {

void ConnectRules::read() {
  for (uint32_t it : list(0)) {
    uint32_t n = unwrap(it);
    switch (kind(n)) {
      case NodeKind::NatureDecl: {
        std::string units, parent;
        uint32_t nameTok = mainTok(n);
        if (nameTok + 2 < ts.size() && ts.kind(nameTok + 1) == TK::Colon) parent = text(nameTok + 2);
        for (uint32_t a : list(n))
          if (kind(a) == NodeKind::NatureAttr && text(mainTok(a)) == "units" && lhs(a)) {
            std::string u = text(mainTok(lhs(a)));
            if (u.size() >= 2 && u.front() == '"') u = u.substr(1, u.size() - 2);
            units = u;
          }
        natures[text(nameTok)] = {units, parent};
        break;
      }
      case NodeKind::DisciplineDecl: {
        DiscInfo d;
        bool natures = false;
        for (uint32_t a : list(n)) {
          if (kind(a) != NodeKind::DisciplineItem) continue;
          TK k = ts.kind(mainTok(a));
          if (k == TK::KwDomain)
            d.dom = ts.kind(lhs(a)) == TK::KwDiscrete ? Dom::Disc : Dom::Cont;
          else if (k == TK::KwPotential)
            d.pot = text(lhs(a)), natures = true;
          else if (k == TK::KwFlow)
            d.flow = text(lhs(a)), natures = true;
        }
        if (d.dom == Dom::None && natures) d.dom = Dom::Cont;
        discs[text(mainTok(n))] = d;
        break;
      }
      case NodeKind::Module: {
        bool connect = mainTok(n) > 0 && ts.kind(mainTok(n) - 1) == TK::KwConnectmodule;
        if (!connect) {
          modules.insert(text(mainTok(n)));
          for (uint32_t ch : list(n))
            if (kind(unwrap(ch)) == NodeKind::Instance) any = true;
          break;
        }
        readConnectModule(n);
        break;
      }
      case NodeKind::ConnectRules: any = true; break;
      default: break;
    }
  }
  for (uint32_t it : list(0)) {
    uint32_t n = unwrap(it);
    if (kind(n) != NodeKind::ConnectRules) continue;
    for (uint32_t item : list(n)) {
      if (kind(item) == NodeKind::ConnectInsert)
        readInsert(item);
      else if (kind(item) == NodeKind::ConnectResolve)
        readResolve(item);
    }
  }
  checkResolutions();
}

void ConnectRules::readConnectModule(uint32_t n) {
  ConnectModule cm;
  cm.node = n;
  std::vector<std::string> order;
  std::unordered_map<std::string, CmPort> info;
  auto note = [&](const std::string& name) -> CmPort& {
    CmPort& p = info[name];
    p.name = name;
    return p;
  };
  auto readPortDecl = [&](uint32_t d) {
    TK k = ts.kind(mainTok(d));
    int dir = k == TK::KwInput ? DIn : k == TK::KwOutput ? DOut : DInout;
    std::string disc;
    for (uint32_t ch : list(d))
      if (kind(ch) == NodeKind::Modifier && ts.kind(mainTok(ch)) == TK::Identifier) disc = text(mainTok(ch));
    for (uint32_t ch : list(d))
      if (kind(ch) == NodeKind::Ident || kind(ch) == NodeKind::Declarator) {
        CmPort& p = note(text(mainTok(ch)));
        p.dir = dir;
        if (!disc.empty()) p.disc = disc;
      }
  };
  for (uint32_t ch0 : list(n)) {
    uint32_t ch = unwrap(ch0);
    switch (kind(ch)) {
      case NodeKind::PortList:
        for (uint32_t p : list(ch)) {
          uint32_t pu = unwrap(p);
          if (kind(pu) == NodeKind::PortDecl) {
            readPortDecl(pu);
            for (uint32_t g : list(pu))
              if (kind(g) == NodeKind::Ident || kind(g) == NodeKind::Declarator) order.push_back(text(mainTok(g)));
          } else if (kind(pu) == NodeKind::Ident) {
            order.push_back(text(mainTok(pu)));
          }
        }
        break;
      case NodeKind::PortDecl: readPortDecl(ch); break;
      case NodeKind::NetDecl:
        for (uint32_t g : list(ch))
          if ((kind(g) == NodeKind::Ident || kind(g) == NodeKind::Declarator) && info.count(text(mainTok(g))))
            info[text(mainTok(g))].disc = text(mainTok(ch));
        break;
      case NodeKind::ParamGroup:
      case NodeKind::ParamPortList:
        for (uint32_t g : list(ch)) {
          uint32_t gu = unwrap(g);
          if (kind(gu) == NodeKind::ParamDecl) cm.params.insert(text(mainTok(gu)));
          if (kind(gu) == NodeKind::ParamGroup)
            for (uint32_t pd : list(gu))
              if (kind(pd) == NodeKind::ParamDecl) cm.params.insert(text(mainTok(pd)));
        }
        break;
      default: break;
    }
  }
  for (const std::string& p : order) cm.ports.push_back(info[p]);
  cms[text(mainTok(n))] = std::move(cm);
}

void ConnectRules::readInsert(uint32_t item) {
  Rule r;
  r.node = item;
  std::vector<uint32_t> ports;
  uint32_t nameTok = 0;
  for (uint32_t ch : list(item)) {
    switch (kind(ch)) {
      case NodeKind::Ident: nameTok = mainTok(ch); break;
      case NodeKind::Modifier: r.split = ts.kind(mainTok(ch)) == TK::KwSplit; break;
      case NodeKind::ParamAssigns: r.params = ch; break;
      case NodeKind::ConnectPort: ports.push_back(ch); break;
      default: break;
    }
  }
  r.module = text(nameTok);
  auto it = cms.find(r.module);
  if (it == cms.end()) {
    if (modules.count(r.module))
      errorTok(nameTok, "the connect statement names `" + r.module +
                            "`, an ordinary module: a connect statement inserts a `connectmodule` (LRM 7.7.1)");
    else
      errorTok(nameTok,
               "the connect statement names `" + r.module + "`, which is no connect module of the design (LRM 7.7.1)");
    return;
  }
  const ConnectModule& cm = it->second;
  if (cm.ports.size() != 2) {
    errorTok(nameTok, "connect module `" + r.module + "` has " + std::to_string(cm.ports.size()) +
                          " ports; a connect module has two (LRM 7.6)");
    return;
  }
  const CmPort* contP = nullptr;
  const CmPort* discP = nullptr;
  for (const CmPort& p : cm.ports) {
    if (dom(p.disc) == Dom::Cont)
      contP = &p;
    else if (dom(p.disc) == Dom::Disc)
      discP = &p;
  }
  if ((contP && discP && contP == discP) || (cm.ports[0].disc == cm.ports[1].disc && !cm.ports[0].disc.empty())) {
    errorTok(nameTok, "connect module `" + r.module +
                          "` needs one port of a continuous and one of a discrete discipline (LRM 7.6)");
    return;
  }
  // A port without a discipline is the other side (the statement may name its discipline).
  if (!contP && discP) contP = &cm.ports[&cm.ports[0] == discP ? 1 : 0];
  if (!discP && contP) discP = &cm.ports[&cm.ports[0] == contP ? 1 : 0];
  if (!contP || !discP) return;  // no disciplines: a statement that never matches
  r.cont = *contP;
  r.disc = *discP;
  if (ports.size() == 2) {
    for (uint32_t pn : ports) {
      std::string d = text(mainTok(pn));
      int dir = static_cast<int>(lhs(pn));
      if (!discs.count(d)) {
        errorTok(mainTok(pn), "`" + d + "` in the connect statement is no discipline (LRM 7.7.1)");
        return;
      }
      CmPort& side = dom(d) == Dom::Cont ? r.cont : r.disc;
      const CmPort& own = dom(d) == Dom::Cont ? *contP : *discP;
      if (dom(d) == Dom::None || (!own.disc.empty() && !compatible(d, own.disc))) {
        errorTok(mainTok(pn), "discipline `" + d + "` in the connect statement is not compatible with discipline `" +
                                  own.disc + "` of port `" + own.name + "` of connect module `" + r.module +
                                  "` (LRM 7.7.1)");
        return;
      }
      side.disc = d;
      if (dir != DNone) side.dir = dir;
    }
    if (dom(text(mainTok(ports[0]))) == dom(text(mainTok(ports[1])))) {
      errorTok(mainTok(ports[1]),
               "the two disciplines of a connect statement are one discrete and one continuous (LRM 7.8)");
      return;
    }
  }
  if (!tableDirs(r.cont.dir, r.disc.dir)) {
    errorTok(nameTok, std::string("connect module `") + r.module + "` has the port directions " + dirName(r.cont.dir) +
                          " and " + dirName(r.disc.dir) +
                          ": Table 7-2 allows input/output, output/input and inout/inout (LRM 7.6)");
    return;
  }
  if (r.params)
    for (uint32_t pa : list(r.params))
      if (kind(pa) == NodeKind::ParamAssign && !cm.params.count(text(mainTok(pa)))) {
        errorTok(mainTok(pa),
                 "`" + text(mainTok(pa)) + "` is not a parameter of connect module `" + r.module + "` (LRM 7.7.3)");
        return;
      }
  r.ok = !r.cont.disc.empty() && !r.disc.disc.empty() && dom(r.cont.disc) == Dom::Cont && dom(r.disc.disc) == Dom::Disc;
  rules.push_back(r);
}

void ConnectRules::readResolve(uint32_t item) {
  Resolution r;
  r.node = item;
  for (uint32_t ch : list(item)) {
    std::string d = text(mainTok(ch));
    if (!discs.count(d)) {
      errorTok(mainTok(ch), "`" + d + "` in the connect statement is no discipline (LRM 7.7.2)");
      return;
    }
    r.discs.push_back(d);
  }
  if (ts.kind(mainTok(item)) == TK::KwExclude) {
    r.exclude = true;
  } else {
    r.result = text(mainTok(item));
    if (!discs.count(r.result)) {
      errorTok(mainTok(item), "`" + r.result + "` (the result of resolveto) is no discipline (LRM 7.7.2)");
      return;
    }
  }
  std::sort(r.discs.begin(), r.discs.end());
  r.discs.erase(std::unique(r.discs.begin(), r.discs.end()), r.discs.end());
  resolutions.push_back(r);
}

void ConnectRules::checkResolutions() {
  for (size_t i = 0; i < resolutions.size(); ++i)
    for (size_t j = 0; j < i; ++j)
      if (resolutions[i].discs == resolutions[j].discs)
        c.diags.report(DiagId::MixedWarning, tokenSpan(ast, NodeId(resolutions[i].node)))
            .arg("a second `resolveto` rule for the same disciplines; the first one decides (LRM 7.7.2)");
}

// LRM 3.11.1: disciplines of one domain; continuous ones with the same natures (or none).
bool ConnectRules::compatible(const std::string& a, const std::string& b) const {
  if (a == b) return true;
  // 3.11.1 Natureless Discipline Rule
  if (a == "$discrete" || b == "$discrete") return dom(a) == Dom::Disc && dom(b) == Dom::Disc;
  auto ia = discs.find(a), ib = discs.find(b);
  if (ia == discs.end() || ib == discs.end()) return false;
  if (ia->second.dom != ib->second.dom) return ia->second.dom == Dom::None || ib->second.dom == Dom::None;
  if (ia->second.dom == Dom::Disc) return true;
  // continuous: the Units Value Rule, for the natures both bind
  auto same = [&](const std::string& x, const std::string& y) {
    return x.empty() || y.empty() || x == y || unitsOf(x) == unitsOf(y);
  };
  return same(ia->second.pot, ib->second.pot) && same(ia->second.flow, ib->second.flow);
}

bool ConnectRules::resolveSet(std::vector<std::string> set, std::string& out, std::string& why, bool& excluded) {
  excluded = false;
  std::sort(set.begin(), set.end());
  set.erase(std::unique(set.begin(), set.end()), set.end());
  if (set.size() == 1) return out = set[0], true;
  for (const Resolution& r : resolutions)
    if (r.discs == set) {
      if (r.exclude) return excluded = true, false;
      return out = r.result, true;
    }
  for (const Resolution& r : resolutions)
    if (std::includes(r.discs.begin(), r.discs.end(), set.begin(), set.end())) {
      if (r.exclude) return excluded = true, false;
      return out = r.result, true;
    }
  if (dom(set[0]) == Dom::Disc) return out = set[0], true;  // discrete disciplines join without a rule
  why = "";
  for (const std::string& d : set) why += (why.empty() ? "`" : ", `") + d + "`";
  return false;
}

std::vector<const Rule*> ConnectRules::candidates(const std::string& low, int dir, const std::string& up, bool exact) {
  std::vector<const Rule*> out;
  for (const Rule& r : rules) {
    if (!r.ok) continue;
    const CmPort& lowSide = dom(low) == Dom::Cont ? r.cont : r.disc;
    const CmPort& upSide = dom(low) == Dom::Cont ? r.disc : r.cont;
    bool discOk = exact ? (lowSide.disc == low && upSide.disc == up)
                        : (compatible(lowSide.disc, low) && compatible(upSide.disc, up));
    if (!discOk) continue;
    // An output port drives the connect module: its side of the module is an input.
    int want = dir == DOut ? DIn : dir == DIn ? DOut : DInout;
    if (lowSide.dir != want && !(lowSide.dir == DInout && upSide.dir == DInout)) continue;
    out.push_back(&r);
  }
  return out;
}

std::string ConnectRules::unitsOf(const std::string& nature, int depth) const {
  auto it = natures.find(nature);
  if (it == natures.end() || depth > 16) return std::string();
  if (!it->second.first.empty()) return it->second.first;
  return unitsOf(it->second.second, depth + 1);
}

}  // namespace vams::mixed
