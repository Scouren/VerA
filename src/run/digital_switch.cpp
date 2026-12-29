// The digital simulator: bidirectional pass switches (IEEE 1364-2005 7.6, 7.7, 7.12, 7.13).
//
// tran, rtran, tranif0/1 and rtranif0/1 join net bits into one node while they conduct.
// The nets a conducting switch joins are resolved together (switch processing, 11.6.4):
// each bit starts with what its own drivers and its net type give it, then the values
// flow through the switches until nothing changes (a resistive switch lowers the
// strength it passes, 7.12; a switch whose control is x or z passes a value that may
// also be high impedance, 7.13).
#include <algorithm>

#include "digital_sim.h"

namespace vams::dig {

void Sim::bindSwitch(uint32_t scope, uint32_t node, TK kw) {
  bool enable = kw == TK::KwTranif0 || kw == TK::KwTranif1 || kw == TK::KwRtranif0 || kw == TK::KwRtranif1;
  bool resistive = kw == TK::KwRtran || kw == TK::KwRtranif0 || kw == TK::KwRtranif1;
  bool activeHigh = kw == TK::KwTranif1 || kw == TK::KwRtranif1;
  std::string kwText(tokText(ast.mainToken(NodeId(node))));
  uint32_t delay[3] = {kNone32, kNone32, kNone32};
  uint8_t nDelays = 0;
  bool saved = implicitNetsAllowed;
  implicitNetsAllowed = true;
  for (uint32_t c : ast.list(NodeId(node))) {
    if (kind(c) == NodeKind::Strength) {
      err(DiagId::DigNotAllowed, c)
          .arg("a drive strength")
          .arg("on `" + kwText + "`: a pass switch has none (IEEE 1364-2005 7.1)");
      continue;
    }
    if (kind(c) == NodeKind::Delay) {
      if (!enable) {
        err(DiagId::DigNotAllowed, c)
            .arg("a delay")
            .arg("on `" + kwText + "`: tran and rtran take no delay (IEEE 1364-2005 7.14)");
        continue;
      }
      nDelays = static_cast<uint8_t>(delayExprs(scope, c, delay));
      if (nDelays > 2)
        err(DiagId::DigNotAllowed, c)
            .arg("a third delay")
            .arg("on `" + kwText + "`: it takes turn-on and turn-off delays (IEEE 1364-2005 7.14)");
      continue;
    }
    if (kind(c) != NodeKind::InstanceBody) continue;
    std::vector<uint32_t> terms;
    uint32_t rangeNode = 0;
    for (uint32_t t : ast.list(NodeId(c))) {
      if (kind(t) == NodeKind::Range)
        rangeNode = t;
      else
        terms.push_back(t);
    }
    size_t want = enable ? 3 : 2;
    bool blank = false;
    for (uint32_t t : terms) blank = blank || kind(t) == NodeKind::EmptyArg || kind(t) == NodeKind::PortConn;
    if (terms.size() != want || blank) {
      err(DiagId::DigInstanceRule, c)
          .arg(kwText)
          .arg("`" + kwText + "` has " + std::to_string(want) +
               " terminals, connected by position (IEEE 1364-2005 7.6, 7.7)");
      continue;
    }
    uint32_t count = 1;
    if (rangeNode) {
      Dim r;
      if (!evalRange(scope, rangeNode, r)) continue;
      count = r.size();
    }
    uint32_t la = bindLval(scope, terms[0], true, false), lb = bindLval(scope, terms[1], true, false);
    if (lvals[la].obj == kNone32 || lvals[lb].obj == kNone32) continue;
    uint32_t ctl = kNone32;
    if (enable) {
      uint32_t e = noString(bindSelf(scope, terms[2], false), "as a number");
      if (exprs[e].isReal()) {
        err(DiagId::DigRealOperand, terms[2]).arg(kwText).label("a switch terminal cannot be a real");
        continue;
      }
      ctl = finish(e);
    }
    const std::vector<Terminal> ta = lvalBits(la), tb = lvalBits(lb);  // names, selects, concatenations of nets
    auto net = [](const Terminal& t) {
      return t.obj != kNone32;
    };
    if (ta.empty() || tb.empty() || !std::all_of(ta.begin(), ta.end(), net) ||
        !std::all_of(tb.begin(), tb.end(), net)) {
      err(DiagId::DigInstanceRule, c)
          .arg(kwText)
          .arg("the inout terminals of a pass switch are nets or constant selects of nets (IEEE 1364-2005 A.3.3)");
      continue;
    }
    uint32_t wa = static_cast<uint32_t>(ta.size()), wb = static_cast<uint32_t>(tb.size());
    if (count > 1 && ((wa != 1 && wa != count) || (wb != 1 && wb != count))) {
      err(DiagId::DigInstanceRule, c)
          .arg(kwText)
          .arg("an inout terminal of an array of switches is one bit, or one per switch (IEEE 1364-2005 7.1.6)");
      continue;
    }
    if (count == 1 && (wa != 1 || wb != 1) && wa != wb) {
      err(DiagId::DigInstanceRule, c).arg(kwText).arg("the two inout terminals have different widths");
      continue;
    }
    uint32_t bits = count > 1 ? count : std::max(wa, wb);
    for (uint32_t k = 0; k < bits; ++k) {
      SwitchRt sw;
      sw.scope = scope;
      sw.node = c;
      sw.resistive = resistive;
      sw.enable = enable;
      sw.activeHigh = activeHigh;
      sw.a = ta[wa > 1 ? k : 0];
      sw.b = tb[wb > 1 ? k : 0];
      if (ctl != kNone32) {
        uint32_t e = ctl;
        if (exprs[ctl].width > 1) {  // an array of switches takes its bit of the control
          Expr part;
          part.op = EOp::PartSel;
          part.width = 1;
          part.a = ctl;
          part.b = count > 1 && exprs[ctl].width == count ? k : 0;
          part.node = terms[2];
          e = addExpr(part);
        }
        sw.ctl = e;
        sw.delays = nDelays;
        for (int i = 0; i < 3; ++i) sw.delay[i] = delay[i];
      }
      uint32_t id = static_cast<uint32_t>(switches.size());
      switches.push_back(sw);
      for (uint32_t o : {sw.a.obj, sw.b.obj}) {
        if (objSwitches.size() <= o) objSwitches.resize(objects.size());
        objSwitches[o].push_back(id);
      }
      if (sw.ctl != kNone32) {
        std::vector<uint32_t> objs;
        collectReads(sw.ctl, objs);
        std::sort(objs.begin(), objs.end());
        objs.erase(std::unique(objs.begin(), objs.end()), objs.end());
        for (uint32_t o : objs) watch(o, Watch{Watch::Switch, id});
      }
    }
  }
  implicitNetsAllowed = saved;
}

}  // namespace vams::dig
