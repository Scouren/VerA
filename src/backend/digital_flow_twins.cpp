// Equal parts of a component's program (digital_flow.h, Twins): a design that has one module many times over, with wires between the
// instances, is one component, and LLVM's time for 256 routers is not to be 256 times that for one.
//
// `findWholes` cuts the component along its instances, where many of them repeat. `findTwins` finds which parts are equal: the text of a part
// (Shape, which the lanes compare components with) without what it reads from a place in the state. The functions are made for the first of
// them. Wherever they name a place, `moved` looks up how far on it is for each of the others: registers, logic and shadows of a part lie in one
// order in all of them (layout), so that a part needs a distance for itself and one for each neighbour. Those are the columns of a table,
// with the marks it makes and the constants that differ; the function gets its row.
#include <algorithm>
#include <bit>

#include "digital_flow.h"

namespace vams::be::cyc {

namespace {
uint32_t scopeOf(const Kernel& k, uint32_t u) {
  const Plan::Unit& un = k.plan.units[u];
  return un.proc ? k.processes[un.id].second : k.assigns[un.id].scope;
}
bool same(const std::vector<uint64_t>& values) {
  return std::ranges::all_of(values, [&](uint64_t v) { return v == values[0]; });
}
}  // namespace

// ---- which parts ----

void Flow::findWholes(const std::vector<uint32_t>& units) {
  constexpr uint64_t kFrom =
      30000;  // (cost, as all of these) smaller: one part, or those of joinBusy, are faster and soon compiled
  constexpr uint64_t kMost = 8000;  // of one part
  constexpr uint64_t kLeast = 400;  // ... on the average: a part has its price (kPart)
  wholes.clear();
  const bool always = test == '6';
  if (!mayShare || (test && !always) || (!k.seen && !always) || d.settles || k.plan.wide() || !viewed.empty()) return;
  if (std::ranges::any_of(units,
                          [&](uint32_t u) { return d.holds(u) || d.sticks(u) || d.listed(u) || clocking.count(u); }))
    return;
  const size_t n = k.scopes.size();
  std::vector<uint64_t> own(n, 0);
  uint64_t total = 0;
  for (auto& [pi, g] : c.procs) own[k.processes[pi].second] += cost(d.codeOf(pi));
  for (uint32_t u : units) own[scopeOf(k, u)] += unitCost(u);
  for (uint64_t o : own) total += o;
  if (total < kFrom && !always) return;
  std::vector<uint64_t> sum = own;
  for (size_t s = n; s-- > 1;) {
    const uint32_t up = k.scopes[s].parent;
    if (up == kNone32) continue;
    if (up >= s) return;
    sum[up] += sum[s];
  }
  const uint64_t most = always ? std::max<uint64_t>(total / 4, 20) : kMost;
  std::vector<uint32_t> root(n);
  for (uint32_t s = 0; s < n; ++s) {
    const uint32_t up = k.scopes[s].parent;
    root[s] = up != kNone32 && sum[up] <= most ? root[up] : s;
  }
  std::map<uint32_t, std::pair<uint64_t, uint64_t>>
      kinds;  // by the text of the instance: the cost of all, of the largest
  std::set<uint32_t> used;
  for (auto& [pi, g] : c.procs) used.insert(root[k.processes[pi].second]);
  for (uint32_t s : used) {
    auto& [all, largest] = kinds[k.scopes[s].defNode];
    const uint64_t mine = sum[s] <= most ? sum[s] : own[s];
    all += mine, largest = std::max(largest, mine);
  }
  uint64_t again = 0;
  for (auto& [node, of] : kinds) again += of.first - of.second;
  if (testSwitch("VERA_DIG_STATS") >= '3')
    std::fprintf(stderr, "vera digital: %zu instances cost %llu, %llu of it again\n", used.size(),
                 static_cast<unsigned long long>(total), static_cast<unsigned long long>(again));
  if (!always && (again * 2 < total || total < kLeast * used.size())) return;
  wholes = std::move(root);
}

std::vector<Part> Flow::logicOfWholes(const std::vector<uint32_t>& chosen,
                                      const std::function<std::set<uint32_t>&(uint32_t)>& below) const {
  const std::set<uint32_t> kept(chosen.begin(), chosen.end());
  std::map<uint32_t, uint32_t> levels;  // how many of the chosen ones come before it, one after the other
  auto level = [&](uint32_t u, auto&& self) -> uint32_t {
    if (auto it = levels.find(u); it != levels.end()) return it->second;
    levels[u] = 0;  // (a loop: found when the functions are made)
    uint32_t most = 0;
    for (uint32_t v : below(u)) most = std::max(most, self(v, self) + uint32_t(kept.contains(v)));
    return levels[u] = most;
  };
  std::map<std::pair<uint32_t, uint32_t>, std::vector<std::pair<std::pair<bool, uint32_t>, uint32_t>>> groups;
  for (uint32_t u : chosen)
    groups[{level(u, level), wholes[scopeOf(k, u)]}].push_back({{k.plan.units[u].proc, k.plan.units[u].id}, u});
  std::vector<Part> logic;
  for (auto& [at, us] : groups) {
    std::ranges::sort(us);  // in the order of the text, which is that of every instance
    bool fresh = true;
    for (auto& [id, u] : us) {
      if (std::exchange(fresh, false) || logic.back().cost > 100) logic.emplace_back();
      logic.back().units.push_back(u);
      logic.back().cost += unitCost(u) + 1;
    }
  }
  return logic;
}

void Flow::findTwins() {
  twins.clear();
  twinOf.assign(parts.size(), {kNone32, 0});
  if (wholes.empty()) return;
  std::vector<uint8_t> closed(k.plan.units.size(), 0);
  for (uint32_t i = 0; i < numLogic; ++i)
    for (uint32_t u : parts[i].units) closed[u] = 1;
  std::map<std::string, std::vector<std::pair<uint32_t, Shape>>> alike;
  for (uint32_t i = 0; i < parts.size(); ++i) {
    const Part& p = parts[i];
    if (std::ranges::any_of(p.procs, [&](uint32_t pi) {
          return std::ranges::any_of(d.codeOf(pi).ins, [](const Instr& in) { return in.op == SOp::SysTask; });
        }))
      continue;
    Shape s(d, &closed);
    s.u32(p.group), s.u32(static_cast<uint32_t>(p.units.size()));
    for (uint32_t u : p.units) s.unitN.try_emplace(u, static_cast<uint32_t>(s.unitN.size())), s.units.push_back(u);
    for (uint32_t u : p.units) s.u32(0xFFFF0020u), s.body(u);
    for (uint32_t pi : p.procs) s.u32(0xFFFF0021u), s.code(d.codeOf(pi));
    for (uint32_t u : s.units) {
      if (!closed[u]) continue;
      s.u32(0xFFFF0022u), s.u32(s.unitN.at(u));
      for (const Driver& r : given(u)) s.ref(k.rep(r.obj), r.elem), s.u32(static_cast<uint32_t>(r.lo)), s.u32(r.width);
    }
    alike[keyOf(s)].emplace_back(i, std::move(s));
  }
  for (auto& [key, all] : alike) {
    if (all.size() < 2) continue;
    for (uint32_t m = 0; m < all.size(); ++m) twinOf[all[m].first] = {static_cast<uint32_t>(twins.size()), m};
    twins.push_back(twinsOf(all));
  }
}

// Views whose nets hang on the same logic, each on its own places. (Not where a unit may keep its value: that one has places of its own.)
void Flow::findEqualViews() {
  equalViews.clear();
  if (!mayShare) return;
  const std::vector<uint8_t> closed(k.plan.units.size(), 0);
  std::map<std::string, std::vector<std::pair<uint32_t, Shape>>> alike;
  for (uint32_t v = 0; v < views.size(); ++v) {
    Shape s(d, &closed);
    s.lent = [&](const Ref& r) {
      return lentTo(r, ranks[v]) != nullptr;
    };
    s.u32(rests[v]);
    for (uint32_t j : views[v]) {
      const Ref& r = c.refs[c.outs[j]];
      s.net(r.obj, r.elem, 0, k.objects[r.obj].width);
    }
    if (std::ranges::any_of(s.units, [&](uint32_t u) { return d.holds(u) || d.sticks(u) || d.listed(u); })) continue;
    alike[keyOf(s)].emplace_back(v, std::move(s));
  }
  for (auto& [key, all] : alike)
    if (all.size() > 1) equalViews.push_back(twinsOf(all));
}

// The text of `s`, with the constants that are more than values.
std::string Flow::keyOf(Shape& s) {
  for (size_t n = 0; n < s.consts.size(); ++n)
    if (!s.plain[n]) s.u32(static_cast<uint32_t>(n)), s.u64(s.consts[n]);
  return std::move(s.key);
}

Flow::Twins Flow::twinsOf(const std::vector<std::pair<uint32_t, Shape>>& all) const {
  Twins t;
  for (auto& [i, s] : all) {
    t.members.push_back(i);
    std::vector<uint32_t> refs;
    for (const Ref& r : s.refs) {
      const auto at = c.refN.find(r);
      refs.push_back(at == c.refN.end() ? kNone32 : at->second);
    }
    t.refs.push_back(std::move(refs)), t.units.push_back(s.units), t.consts.push_back(s.consts);
  }
  for (uint32_t n = 0; n < t.refs[0].size(); ++n)
    if (t.refs[0][n] != kNone32) t.refN[t.refs[0][n]] = n;
  for (uint32_t n = 0; n < t.units[0].size(); ++n) t.unitN[t.units[0][n]] = n;
  for (auto& [id, n] : all[0].second.constN)
    if (std::ranges::any_of(t.consts, [&, n = n](const auto& of) { return of[n] != t.consts[0][n]; })) t.constN[id] = n;
  return t;
}

// ---- from the first to the others ----

void Flow::shareTrial() {
  for (Twins& t : twins) {
    const Part& p = parts[t.members[0]];
    for (uint32_t m = 1; m < t.members.size(); ++m) {
      Part& q = parts[t.members[m]];
      auto refOfIt = [&](uint32_t ref) {
        return t.refs[m][t.refN.at(ref)];
      };
      auto regsOf = [&](const std::set<uint32_t>& from, std::set<uint32_t>& into) {
        into.clear();
        for (uint32_t r : from) into.insert(regOf[refOfIt(regs[r].ref)]);
      };
      auto unitsOf = [&](const std::set<uint32_t>& from, std::set<uint32_t>& into) {
        into.clear();
        for (uint32_t u : from) into.insert(t.units[m][t.unitN.at(u)]);
      };
      regsOf(p.reads.regs, q.reads.regs), regsOf(p.insideRegs, q.insideRegs);
      unitsOf(p.reads.wires, q.reads.wires), unitsOf(p.insideWires, q.insideWires);
      q.reads.mems.clear(), q.reads.inputs.clear();
      for (uint32_t x1 : p.reads.mems) q.reads.mems.insert(memOf[refOfIt(mems[x1].ref)]);
      for (uint32_t u : p.reads.inputs) {
        const auto base = std::prev(t.inputs.upper_bound(u));
        q.reads.inputs.insert(base->second[m] + (u - base->first));
      }
      q.stops[0] = p.stops[0], q.stops[1] = p.stops[1];
      q.guard = p.guard, q.guarded = p.guarded;
    }
  }
}

void Flow::shareShadows() {
  for (Twins& t : twins) {
    std::set<uint32_t> waits, late1;  // by their number in `refs`
    std::vector<std::map<uint32_t, uint32_t>> number(t.members.size());
    for (uint32_t m = 0; m < t.members.size(); ++m) {
      for (uint32_t n = 0; n < t.refs[m].size(); ++n)
        if (t.refs[m][n] != kNone32) number[m][t.refs[m][n]] = n;
      for (uint32_t r : parts[t.members[m]].shadows) waits.insert(number[m].at(regs[r].ref));
      for (uint32_t x1 : parts[t.members[m]].late) late1.insert(number[m].at(mems[x1].ref));
    }
    for (uint32_t m = 0; m < t.members.size(); ++m) {
      Part& q = parts[t.members[m]];
      q.shadows.clear(), q.late.clear();
      for (uint32_t r : q.regs)
        if (waits.contains(number[m].at(regs[r].ref))) q.shadows.push_back(r);
      for (uint32_t n : late1) q.late.insert(memOf[t.refs[m][n]]);
    }
  }
}

void Flow::span(Twins& t, uint32_t from, uint32_t bytes, const std::function<uint64_t(uint32_t)>& of) {
  std::vector<uint64_t> by;
  for (uint32_t m = 0; m < t.members.size(); ++m) by.push_back(of(m) - from);
  const uint32_t n = t.moves.try_emplace(std::move(by), static_cast<uint32_t>(t.moves.size())).first->second;
  t.spans[from] = {from + bytes, n};
}

void Flow::seatRefs(Twins& t) {
  for (uint32_t n = 0; n < t.refs[0].size(); ++n) {
    const uint32_t ref = t.refs[0][n];
    if (ref == kNone32) continue;
    if (regOf[ref] != kNone32) {
      const Reg& r = regs[regOf[ref]];
      span(t, r.at, cellBytes(r.w), [&](uint32_t m) { return regs[regOf[t.refs[m][n]]].at; });
      span(t, r.plane, cellBytes(r.w), [&](uint32_t m) { return regs[regOf[t.refs[m][n]]].plane; });
    }
    if (memOf[ref] != kNone32) {
      const Mem& x1 = mems[memOf[ref]];
      const uint32_t bytes = x1.stride * x1.depth;
      span(t, static_cast<uint32_t>(x1.at), bytes, [&](uint32_t m) { return mems[memOf[t.refs[m][n]]].at; });
      span(t, static_cast<uint32_t>(x1.plane), bytes, [&](uint32_t m) { return mems[memOf[t.refs[m][n]]].plane; });
    }
  }
}

void Flow::seatTwins(Twins& t) {
  const Part& p = parts[t.members[0]];
  seatRefs(t);
  for (uint32_t n = 0; n < t.units[0].size(); ++n) {
    const auto at = wires.find(t.units[0][n]);
    if (at == wires.end()) continue;
    const std::vector<Driver> all = given(at->first);
    for (size_t i = 0; i < all.size(); ++i)
      for (uint32_t plane : {0u, wirePlanes})
        span(t, at->second[i] + plane, cellBytes(all[i].width),
             [&](uint32_t m) { return wires.at(t.units[m][n])[i] + plane; });
  }
  // Its registers, as one piece (the copy of a part that can give up) and with its shadows, lie in the same order.
  for (uint32_t m : t.members) {
    const Part& q = parts[m];
    bool even = q.to - q.from == p.to - p.from && q.regs.size() == p.regs.size();
    for (size_t i = 0; even && i < q.regs.size(); ++i)
      even = regs[q.regs[i]].at - q.from == regs[p.regs[i]].at - p.from;
    if (!even) throw Refuse{"equal parts whose registers lie in another order"};
  }
  if (!p.shadows.empty()) span(t, p.shadowAt, 2 * span(p), [&](uint32_t m) { return parts[t.members[m]].shadowAt; });
}

// ---- the function for all of them ----

void Flow::share(Twins* t, bool isTrial) {
  shared = t;
  columnHere.clear(), moveHere.clear();
  d.loose.clear();
  moved = nullptr, sameInput = nullptr, movedInput = nullptr, looseValue = nullptr;
  if (!t) return;
  for (auto& [id, n] : t->constN) d.loose.insert(id);
  looseValue = [this](uint32_t id) {
    return column([&](uint32_t m) { return shared->consts[m][shared->constN.at(id)]; });
  };
  sameInput = [this](uint32_t o, uint32_t elem, uint32_t first1) {
    auto [it, isNew] = shared->inputs.try_emplace(first1);
    if (!isNew) return;
    const uint32_t n = shared->refN.at(refOf(o, elem)), w = k.objects[o].width;
    for (const std::vector<uint32_t>& refs : shared->refs) {
      const Ref& r = c.refs[refs[n]];
      const uint32_t u = uniforms.of(k.objRt[r.obj].slot + r.elem, r.obj, w, body ? body->where : InNet);
      for (uint32_t i = 0; i < wordsOf(w); ++i) {
        out.reads.insert(u + i);
        if (!inView) uniforms.hard.insert(u + i);
      }
      it->second.push_back(u);
    }
  };
  movedInput = [this](uint32_t u, bool plane) {
    const auto base = std::prev(shared->inputs.upper_bound(u));
    return column([&](uint32_t m) {
      const uint64_t at = base->second[m] + (u - base->first);
      return plane ? ~at : at;
    });
  };
  if (isTrial) return;
  moved = [this](uint64_t at) {
    auto it = shared->spans.upper_bound(static_cast<uint32_t>(at));
    if (it == shared->spans.begin() || (--it)->second.to <= at) throw Refuse{"equal parts that share a place"};
    const uint32_t by = it->second.by;
    if (moveHere.size() <= by) moveHere.resize(by + 1, nullptr);
    if (!moveHere[by]) {
      const auto& far = *std::ranges::find(shared->moves, by, [](const auto& x1) { return x1.second; });
      LLVMBasicBlockRef was = LLVMGetInsertBlock(B());
      to(allocas);  // (everything sees it there)
      moveHere[by] = same(far.first) && !far.first[0] ? st : farPtr(column(far.first));
      to(was);
    }
    LLVMValueRef i = x.ci64(at);
    return LLVMBuildGEP2(B(), x.i8, moveHere[by], &i, 1, "");
  };
}

LLVMValueRef Flow::column(const std::function<uint64_t(uint32_t)>& of) {
  std::vector<uint64_t> values;
  for (uint32_t m = 0; m < shared->members.size(); ++m) values.push_back(of(m));
  return column(values);
}

LLVMValueRef Flow::column(const std::vector<uint64_t>& values) {
  if (same(values)) return x.ci64(values[0]);
  const uint32_t n = shared->columns.try_emplace(values, static_cast<uint32_t>(shared->columns.size())).first->second;
  if (columnHere.size() <= n) columnHere.resize(n + 1, nullptr);
  if (!columnHere[n]) {
    LLVMBasicBlockRef was = LLVMGetInsertBlock(B());
    to(allocas);
    LLVMValueRef i = x.ci64(n);
    columnHere[n] = load(x.i64, LLVMBuildInBoundsGEP2(B(), x.i64, LLVMGetParam(fn, 2), &i, 1, ""));
    to(was);
  }
  return columnHere[n];
}

// One function for equal views, and for each of them what the run time calls: that function with its row.
bool Flow::viewFunctions(Twins& t) {
  seatRefs(t);
  span(t, 0, kInputsWere, [](uint32_t) { return 0; });
  const std::vector<uint32_t>& first1 = views[t.members[0]];
  for (size_t i = 0; i < 2 * first1.size(); ++i) {
    const Field& f = out.fields[viewFields[t.members[0]] + i];
    span(t, f.offset, f.bytes, [&](uint32_t m) { return out.fields[viewFields[t.members[m]] + i].offset; });
  }
  for (uint32_t n = 0; n < t.refs[0].size(); ++n) {
    auto of = [&](uint32_t m) {
      return t.refs[m][n] == kNone32 ? nullptr : lentTo(c.refs[t.refs[m][n]], ranks[t.members[m]]);
    };
    const Lent* l = of(0);
    if (!l) continue;
    const uint32_t bytes = cellBytes(k.objects[c.refs[t.refs[0][n]].obj].width);
    span(t, l->at, bytes, [&](uint32_t m) { return of(m)->at; });
    span(t, l->plane, bytes, [&](uint32_t m) { return of(m)->plane; });
  }
  // Called with a row, each load of which is one instruction more than the view has by itself: not worth it for a small one.
  constexpr uint64_t kPriceOfEntry = 8;
  uint64_t price = 0;
  for (uint32_t u : t.units[0]) price += unitCost(u);
  if (price < kPriceOfEntry * (t.moves.size() + t.constN.size())) return false;
  share(&t, false);
  LLVMValueRef all = viewFunction(t.members[0]);
  share(nullptr, false);
  for (uint32_t m = 0; m < t.members.size(); ++m) {
    std::vector<LLVMValueRef> row(t.columns.size());
    for (auto& [values, n] : t.columns) row[n] = x.ci64(values[m]);
    LLVMValueRef mine = x.privateConstant(LLVMConstArray2(x.i64, row.data(), row.size()), (name + "_view_row").c_str());
    begin(std::format("{}_view_{}", name, t.members[m]), x.i64, {x.i64, x.i64, x.i32});
    LLVMBuildRet(B(), call(all, {mine}));
    out.views[t.members[m]] = endView();
  }
  return true;
}

LLVMValueRef Flow::rowTable() {
  if (rowsGlobal) return rowsGlobal;
  std::vector<LLVMValueRef> rows, places(actWords() * size_t(64), LLVMConstNull(x.ptr));
  std::vector<size_t> begins;
  for (const Twins& t : twins) {
    begins.push_back(rows.size());
    std::vector<const std::vector<uint64_t>*> columns(t.columns.size());
    for (auto& [values, n] : t.columns) columns[n] = &values;
    for (uint32_t m = 0; m < t.members.size(); ++m)
      for (const auto* values : columns) rows.push_back(x.ci64((*values)[m]));
  }
  rows.push_back(x.ci64(0));
  LLVMTypeRef type = LLVMArrayType2(x.i64, rows.size());
  LLVMValueRef all = x.privateConstant(LLVMConstArray2(x.i64, rows.data(), rows.size()), (name + "_rows").c_str());
  for (uint32_t i = 0; i < parts.size(); ++i) {
    const auto [t, m] = twinOf[i];
    if (t == kNone32) continue;
    LLVMValueRef at[] = {x.ci64(0), x.ci64(begins[t] + uint64_t(m) * twins[t].columns.size())};
    places[parts[i].place] = LLVMConstInBoundsGEP2(type, all, at, 2);
  }
  return rowsGlobal = x.privateConstant(LLVMConstArray2(x.ptr, places.data(), places.size()), (name + "_row").c_str());
}

uint32_t Flow::moreOfEach(uint32_t bytes, uint32_t align) {
  if (!shared) return more(bytes, align);
  std::vector<uint64_t> at;
  for (size_t m = 0; m < shared->members.size(); ++m) at.push_back(more(bytes, align));
  span(*shared, static_cast<uint32_t>(at[0]), bytes, [&](uint32_t m) { return at[m]; });
  return static_cast<uint32_t>(at[0]);
}

void Flow::logOfEach(const Part::Log& l) {
  for (uint32_t m = 1; m < shared->members.size(); ++m) {
    auto at = [&](uint32_t of) {
      const uint32_t by = shared->spans.at(of).by;
      const auto& far = *std::ranges::find(shared->moves, by, [](const auto& x1) { return x1.second; });
      return static_cast<uint32_t>(of + far.first[m]);
    };
    parts[shared->members[m]].log.push_back(
        {memOf[shared->refs[m][shared->refN.at(mems[l.mem].ref)]], at(l.on), at(l.at), at(l.a), at(l.b), at(l.bits)});
  }
}

// ---- marks ----

std::vector<Flow::Readers> Flow::whoReads(Kind kind, uint32_t id) {
  auto one = [&](uint32_t which) {
    return kind == Kind::Reg   ? regReaders[which]
           : kind == Kind::Mem ? Readers{memReaders[which], {}}
                               : wireReaders[which];
  };
  if (!shared) return {one(id)};
  std::vector<Readers> who;
  const uint32_t n =
      kind == Kind::Wire ? shared->unitN.at(id) : shared->refN.at(kind == Kind::Reg ? regs[id].ref : mems[id].ref);
  for (uint32_t m = 0; m < shared->members.size(); ++m)
    who.push_back(one(kind == Kind::Wire  ? shared->units[m][n]
                      : kind == Kind::Reg ? regOf[shared->refs[m][n]]
                                          : memOf[shared->refs[m][n]]));
  return who;
}

void Flow::markMem(uint32_t mem) {
  if (!shared) return mark(memReaders[mem]);
  markWords(whoReads(Kind::Mem, mem), num(1, 1), actAt, false);
}

void Flow::markFor() {
  for (auto& [who, acc] : accs)
    markWords(who, LLVMIsConstant(acc) ? num(1, 1) : nonzero(load(x.i64, acc)), actAt, true);
  for (auto& [who, acc] : dims) when(nonzero(load(x.i64, acc)), [&] { markWords(who, num(1, 1), dimAt, false); });
  accs.clear(), dims.clear();
}

// Where `some`: the bits of those who read it, in each of the parts other words and bits. `guarded`: who reads it behind
// its guard alone is marked only if it came there.
void Flow::markWords(const std::vector<Readers>& who, LLVMValueRef some, uint32_t base, bool guarded) {
  struct Word {
    uint64_t at = 0, always = 0, open = 0;
  };
  std::vector<std::vector<Word>> words(who.size());
  size_t most = 0;
  for (size_t m = 0; m < who.size(); ++m) {
    const Readers& r = who[m];
    for (uint64_t w = 0; w < std::max(r.always.size(), r.open.size()); ++w)
      if (const Word one{w, w < r.always.size() ? r.always[w] : 0, w < r.open.size() ? r.open[w] : 0};
          one.always || one.open)
        words[m].push_back(one);
    most = std::max(most, words[m].size());
  }
  for (size_t i = 0; i < most; ++i) {
    auto of = [&](uint32_t m) {
      return i < words[m].size() ? words[m][i] : Word{};
    };
    LLVMValueRef m = guarded ? column([&](uint32_t j) { return of(j).always; })
                             : column([&](uint32_t j) { return of(j).always | of(j).open; });
    if (guarded)
      if (LLVMValueRef open1 = column([&](uint32_t j) { return of(j).open; }); !zero(open1))
        m = Or(And(load(x.i64, farPtr(column([&](uint32_t j) { return openAt + 8 * of(j).at; }))), open1), m);
    LLVMValueRef q = farPtr(column([&](uint32_t j) { return base + 8 * of(j).at; }));
    store(Or(load(x.i64, q), sel(some, m, x.ci64(0))), q);
  }
}

}  // namespace vams::be::cyc
