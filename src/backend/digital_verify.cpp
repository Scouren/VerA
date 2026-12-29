// The verifier of the clocked components (digital_design.h), under --verify-each. The plan they
// are made from has its own: src/dig/verify.cpp.
#include <format>
#include <map>

#include "digital_design.h"

namespace vams::be::cyc {

std::string verifyComponents(const Design& d, const std::vector<const std::vector<Shape*>*>& kinds) {
  const Kernel& k = d.k;
  const Plan& p = d.p;
  auto name = [&](uint32_t o) {
    return std::string(k.symText(k.objects[o].name));
  };
  // The classes, from the plan again: logic of the sweep makes nets, processes outside the
  // components make neither them nor what a component keeps.
  std::vector<uint8_t> inside(k.processes.size(), 0);
  for (const auto* lanes : kinds)
    for (const Shape* s : *lanes)
      for (auto& [pi, g] : s->procs) {
        if (inside[pi]++) return std::format("process {} is in two components", pi);
        if (d.out.count(pi) || d.place[pi] >= p.members.size() || p.members[d.place[pi]] != pi)
          return std::format("process {} is not one a component may run", pi);
        const auto& bs = p.groups[g].batches;
        if (d.place[pi] < bs.front().first || d.place[pi] >= bs.back().first + bs.back().count)
          return std::format("process {} is not of group {}", pi, g);
      }
  std::string bad;
  auto wrong = [&](uint32_t o, const char* what) {
    if (bad.empty()) bad = std::format("`{}`: {}", name(o), what);
  };
  for (uint32_t u = p.queuedUnits; u < p.units.size(); ++u) {
    if (p.units[u].id == kNone32) continue;
    auto made = [&](uint32_t o) {
      if (d.cls[o] == Class::Local)
        return;  // a loop variable, that clocked processes use too: each writes it before it reads it
      if (d.cls[o] != Class::Net)
        wrong(o, "the sweep makes it, and it counts as outside input");
      else if (std::find(d.drivers[o].begin(), d.drivers[o].end(), u) == d.drivers[o].end())
        wrong(o, "a unit that drives it is not among its drivers");
    };
    if (p.units[u].proc) {
      for (const Instr& in : k.codes[k.processes[p.units[u].id].first].ins)
        if (in.op == SOp::Assign) d.leaves(in.a, [&](const LVal& l) { made(k.rep(l.obj)); });
    } else {
      for (uint32_t x : k.assigns[p.units[u].id].drivers) made(k.rep(k.drivers[x].obj));
    }
  }
  std::map<uint32_t, const Shape*> holder;  // a variable a component keeps: which
  for (uint32_t i = 0; i < k.processes.size(); ++i)
    for (const Instr& in : k.codes[k.processes[i].first].ins)
      if (in.op == SOp::Assign || in.op == SOp::AssignNB || in.op == SOp::AssignTemp)
        d.leaves(in.a, [&](const LVal& l) {
          if (l.obj == kNone32) return;
          const uint32_t o = k.rep(l.obj);
          if (inside[i] && d.cls[o] != Class::State && d.cls[o] != Class::Local)
            wrong(o, "a component writes it, and does not keep it");
          if (inside[i] && d.rom[o]) wrong(o, "a component writes it, and it counts as constant");
          // (what a thread writes there reaches the component through Kernel::touch)
          if (!inside[i] && d.cls[o] == Class::State && !d.rom[o] &&
              (p.mode[i] == Plan::Mode::Group || p.mode[i] == Plan::Mode::Exact))
            holder.emplace(o, nullptr);
        });
  for (const auto* lanes : kinds) {
    const Shape& first = *lanes->front();
    for (const Shape* s : *lanes) {
      if (s->key != first.key || s->refs.size() != first.refs.size() || s->consts.size() != first.consts.size() ||
          s->outs != first.outs || s->groups != first.groups || s->procs.size() != first.procs.size())
        return "the lanes of a kind differ in shape";
      for (size_t r = 0; r < s->refs.size(); ++r) {
        const uint32_t o = s->refs[r].obj, o1 = first.refs[r].obj;
        const Object &x = k.objects[o], &y = k.objects[o1];
        if (d.cls[o] != d.cls[o1] || d.memory[o] != d.memory[o1] || d.rom[o] != d.rom[o1] || x.width != y.width ||
            (s->refs[r].elem == kNone32) != (first.refs[r].elem == kNone32))
          return std::format("the lanes of a kind differ in what `{}` and `{}` are", name(o1), name(o));
        if (d.memory[o]) {
          bool same = x.count == y.count && x.dims.size() == y.dims.size();
          for (size_t i = 0; same && i < x.dims.size(); ++i)
            same = x.dims[i].left == y.dims[i].left && x.dims[i].right == y.dims[i].right;
          if (!same)
            return std::format("the memories `{}` and `{}` of one kind differ in their dimensions", name(o1), name(o));
        }
        if (d.cls[o] != Class::State || d.rom[o]) continue;
        auto [it, isNew] = holder.try_emplace(o, s);
        if (!isNew && it->second != s)
          wrong(o, it->second ? "two components keep it" : "a component keeps it, and an `always` outside writes it");
      }
      // Where the bits of a target with a variable index are counted from.
      for (size_t i = 0; i < s->procs.size(); ++i) {
        const Code &a = k.codes[k.processes[s->procs[i].first].first],
                   &b = k.codes[k.processes[first.procs[i].first].first];
        for (size_t pc = 0; pc < a.ins.size() && pc < b.ins.size(); ++pc) {
          if (a.ins[pc].op != SOp::Assign && a.ins[pc].op != SOp::AssignNB) continue;
          std::vector<LVal> la, lb;
          d.leaves(a.ins[pc].a, [&](const LVal& l) { la.push_back(l); }),
              d.leaves(b.ins[pc].a, [&](const LVal& l) { lb.push_back(l); });
          for (size_t t = 0; t < la.size() && t < lb.size(); ++t) {
            const Dim &x = k.objects[k.rep(la[t].obj)].range, &y = k.objects[k.rep(lb[t].obj)].range;
            if ((la[t].op == LOp::Bit || la[t].op == LOp::IdxPart) && (x.left != y.left || x.right != y.right))
              return std::format("the lanes of a kind write `{}` and `{}`, of other ranges, by index",
                                 name(k.rep(lb[t].obj)), name(k.rep(la[t].obj)));
          }
        }
      }
    }
  }
  return bad;
}

}  // namespace vams::be::cyc
