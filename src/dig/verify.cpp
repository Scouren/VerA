// The verifier of a bound digital design and of its static schedule (dig/plan.h), under
// --verify-each: the invariants that the kernel (planrun.cpp, ondemand.cpp, cycle.cpp) and the code
// generators (src/backend/digital_*.cpp) take for granted. It computes what it can from the bound
// tables again, not from what the planner kept. The components are verified where they are
// made: verifyComponents, src/backend/digital_design.h.
#include <algorithm>
#include <format>
#include <map>

#include "vams/dig/canon.h"
#include "vams/dig/operands.h"

namespace vams::dig {
namespace {

struct Bad {  // thrown: what does not hold
  std::string what;
};
template <class... A>
void need(bool good, std::format_string<A...> text, A&&... args) {
  if (!good) throw Bad{std::format(text, std::forward<A>(args)...)};
}

struct Tables {
  const Kernel& k;

  uint32_t at(uint32_t i) const {
    need(i < k.extra.size(), "word {} of `extra`, which has {}", i, k.extra.size());
    return k.extra[i];
  }
  void list(uint32_t from, uint32_t step, size_t limit, const char* what) const {  // [n, id...], every `step`th an id
    const uint32_t n = at(from);
    for (uint32_t i = 0; i < n; i += step) need(at(from + 1 + i) < limit, "{} {} of {}", what, at(from + 1 + i), limit);
  }
  // `size`: of the body it is in.
  void arg(Arg kind, uint32_t v, const Code* body) const {
    auto id = [&](size_t limit, const char* what) {
      need(v < limit, "{} {} of {}", what, v, limit);
    };
    auto pc = [&](uint32_t to) {
      need(body && to <= body->ins.size(), "a jump to {} in a body of {}", to, body ? body->ins.size() : 0);
    };
    switch (kind) {
      case Arg::None:
      case Arg::Number:
      case Arg::Node:
      case Arg::System: return;
      case Arg::Expr: return id(k.exprs.size(), "expression");
      case Arg::LVal: return id(k.lvals.size(), "lvalue");
      case Arg::Object: return id(k.objects.size(), "variable");
      case Arg::Scope: return id(k.scopes.size(), "scope");
      case Arg::Routine: return id(k.routines.size(), "routine");
      case Arg::Event: return id(k.eventControls.size(), "event control");
      case Arg::Const: return id(k.consts.size(), "constant");
      case Arg::Real: return id(k.realConsts.size(), "real constant");
      case Arg::Message: return id(k.messages.size(), "message");
      case Arg::Pc: return pc(v);
      case Arg::Exprs: return list(v, 1, k.exprs.size(), "expression");
      case Arg::LVals: return list(v, 1, k.lvals.size(), "lvalue");
      case Arg::Dim: at(v + 3); return;
      case Arg::DimDown: need(at(v + 4) <= 1, "a direction {}", at(v + 4)); return;
      case Arg::Items:
        need(at(v) % 2 == 0, "a case of {} words", at(v));
        list(v, 2, k.exprs.size(), "expression");
        for (uint32_t i = 0; i < at(v); i += 2) pc(at(v + 2 + i));
        return;
      case Arg::Timing:
        if (v != kNone32) at(v + 3);
        return;
      case Arg::Call: {
        const uint32_t n = at(v), m = v + 1 + 2 * n;
        for (uint32_t i = 0; i < n; ++i)
          need(at(v + 1 + 2 * i) < k.objects.size() && at(v + 2 + 2 * i) < k.exprs.size(), "an argument of a task");
        for (uint32_t i = 0; i < at(m); ++i)
          need(at(m + 1 + 2 * i) < k.objects.size() && at(m + 2 + 2 * i) < k.lvals.size(), "an output of a task");
        return;
      }
      case Arg::Entries:
        for (uint32_t i = 0; i < at(v); ++i) pc(at(v + 1 + i));
        return;
    }
  }
  void expr(uint32_t id) const {
    const Expr& e = k.exprs[id];
    const Args as = argsOf(e.op);
    arg(as[0], e.a, nullptr), arg(as[1], e.b, nullptr), arg(as[2], e.c, nullptr);
    if (e.op != EOp::Read && e.op != EOp::ReadElem) return;
    const Object& o = k.objects[k.rep(e.a)];
    need((o.kind != ObjKind::Net && o.kind != ObjKind::Var) || o.width == e.width || e.isReal(),
         "a read of {} bits of `{}`, which has {}", e.width, k.symText(o.name), o.width);
  }
  void lval(uint32_t id) const {
    const LVal& l = k.lvals[id];
    const auto as = argsOf(l.op);
    arg(as[0], l.a, nullptr), arg(as[1], l.b, nullptr);
    if (l.op == LOp::Concat) return;
    if (l.obj != kNone32) arg(Arg::Object, l.obj, nullptr);
    if (l.index != kNone32) arg(Arg::Exprs, l.index, nullptr);
  }
  void run() const {
    auto each = [&](const char* what, size_t n, auto&& one) {
      for (uint32_t i = 0; i < n; ++i) try {
          one(i);
        } catch (const Bad& b) {
          throw Bad{std::format("{} {}: {}", what, i, b.what)};
        }
    };
    each("expression", k.exprs.size(), [&](uint32_t i) { expr(i); });
    each("lvalue", k.lvals.size(), [&](uint32_t i) { lval(i); });
    each("body", k.codes.size(), [&](uint32_t c) {
      for (const Instr& in : k.codes[c].ins) {
        const Args as = argsOf(in.op);
        arg(as[0], in.a, &k.codes[c]), arg(as[1], in.b, &k.codes[c]), arg(as[2], in.c, &k.codes[c]);
        arg(Arg::Scope, in.scope, nullptr);
      }
    });
    each("event control", k.eventControls.size(), [&](uint32_t i) {
      const EventControl& c = k.eventControls[i];
      need(c.items.size() == c.deps.size(), "{} items, {} lists of what they read", c.items.size(), c.deps.size());
      for (const EventItem& it : c.items)
        arg(Arg::Expr, it.expr, nullptr), need(it.edge <= 2 || it.edge == 4, "edge {}", it.edge);
      for (const auto& ds : c.deps)
        for (uint32_t o : ds) arg(Arg::Object, o, nullptr);
    });
    each("assignment", k.assigns.size(), [&](uint32_t i) {
      const ContAssign& a = k.assigns[i];
      arg(Arg::LVal, a.lval, nullptr), arg(Arg::Expr, a.expr, nullptr), arg(Arg::Scope, a.scope, nullptr);
      if (a.collapsed) return;
      uint64_t bits = 0;
      for (uint32_t d : a.drivers) {
        need(d < k.drivers.size(), "driver {} of {}", d, k.drivers.size());
        bits += k.drivers[d].width;
      }
      need(a.isReal || bits == k.lvals[a.lval].width, "drivers of {} bits for a target of {}", bits,
           k.lvals[a.lval].width);
    });
    each("driver", k.drivers.size(), [&](uint32_t i) {
      if (k.drivers[i].obj != kNone32) arg(Arg::Object, k.drivers[i].obj, nullptr);
    });
    each("process", k.processes.size(), [&](uint32_t i) {
      need(k.processes[i].first < k.codes.size(), "body {} of {}", k.processes[i].first, k.codes.size());
      arg(Arg::Scope, k.processes[i].second, nullptr);
    });
  }
};

struct PlanCheck {
  const Kernel& k;
  const Plan& p;
  const uint32_t nObj, nUnits;
  std::vector<uint32_t> ownerOf;  // per driver: its assignment

  explicit PlanCheck(const Kernel& kernel)
      : k(kernel),
        p(kernel.plan),
        nObj(static_cast<uint32_t>(kernel.objects.size())),
        nUnits(static_cast<uint32_t>(kernel.plan.units.size())),
        ownerOf(kernel.drivers.size(), kNone32) {
    for (uint32_t i = 0; i < k.assigns.size(); ++i)
      for (uint32_t d : k.assigns[i].drivers) ownerOf[d] = i;
  }

  std::string_view name(uint32_t o) const { return k.symText(k.objects[o].name); }
  // The bits of a variable as a change of it and a reader of it name them (Plan::Fan).
  uint64_t mask(uint32_t o, int64_t lo, uint32_t w) const {
    const int64_t width = k.objects[o].width, grain = (width + 63) / 64, from = std::max<int64_t>(lo, 0),
                  to = std::min<int64_t>(lo + int64_t(w), width);
    if (to <= from) return 0;
    const int64_t first = from / grain, n = (to - 1) / grain - first + 1;
    return (n >= 64 ? ~uint64_t(0) : (uint64_t(1) << n) - 1) << first;
  }
  const Code& body(uint32_t proc) const { return k.codes[k.processes[proc].first]; }

  template <class T>
  void rows(const Rows<T>& r, size_t n, const char* what) const {
    need(r.start.size() == n + 1 && r.start.front() == 0 && r.start.back() == r.list.size() &&
             std::is_sorted(r.start.begin(), r.start.end()),
         "{}: {} rows for {}, {} entries", what, r.start.size(), n, r.list.size());
  }
  template <class Fn>
  void leaves(uint32_t lval, Fn&& fn) const {
    const LVal& l = k.lvals[lval];
    if (l.op != LOp::Concat) return fn(l);
    for (uint32_t i = 0; i < k.extra[l.a]; ++i) leaves(k.extra[l.a + 1 + i], fn);
  }
  // What unit `u` writes: fn(object, element, mask, first bit, bits).
  template <class Fn>
  void writes(uint32_t u, Fn&& fn) const {
    if (p.units[u].proc) {
      for (const Instr& in : body(p.units[u].id).ins)
        if (in.op == SOp::Assign)
          leaves(in.a, [&](const LVal& l) {
            const uint32_t o = k.rep(l.obj);
            const Object& d = k.objects[o];
            Kernel& of = const_cast<Kernel&>(k);
            bool constant = l.index != kNone32;
            for (uint32_t i = 0; constant && i < k.extra[l.index]; ++i)
              constant = readsNothing(k.extra[l.index + 1 + i]);
            uint32_t elem;
            if (!constant || !of.elemIndex(d, l.index, elem)) elem = kNone32;
            int64_t lo = 0;
            uint32_t w = d.width;
            if (l.op == LOp::Part)
              lo = static_cast<int32_t>(l.a), w = l.width;
            else if (elab::I128 at = 0; l.op == LOp::Bit && readsNothing(l.a) && of.evalIndex(l.a, at))
              lo = d.range.offset(at), w = 1;
            fn(o, elem, mask(o, lo, w), lo, w);
          });
    } else {
      for (uint32_t d : k.assigns[p.units[u].id].drivers) {
        const Driver& r = k.drivers[d];
        fn(k.rep(r.obj), r.elem, mask(k.rep(r.obj), r.lo, r.width), int64_t(r.lo), r.width);
      }
    }
  }
  bool readsNothing(uint32_t id) const {
    std::vector<uint32_t> objs;
    k.collectReads(id, objs);
    return objs.empty();
  }
  // What an expression reads when the bits [lo, lo + w) of it matter: fn(object, element or kNone32, mask, first bit,
  // bits).
  template <class Fn>
  void reads(uint32_t id, int64_t lo, uint32_t w, Fn&& fn) const {
    const Expr& e = k.exprs[id];
    auto all = [&](uint32_t x) {
      reads(x, 0, k.exprs[x].width, fn);
    };
    auto direct = [&](uint32_t x) {
      return k.exprs[x].op == EOp::Read || k.exprs[x].op == EOp::ReadElem;
    };
    if (e.op == EOp::Read) return fn(k.rep(e.a), 0u, mask(k.rep(e.a), lo, w), lo, w);
    if (e.op == EOp::ReadElem) {
      bool constant = true;
      for (uint32_t i = 0; i < k.extra[e.b]; ++i) constant = constant && readsNothing(k.extra[e.b + 1 + i]);
      uint32_t elem;
      if (constant)
        return const_cast<Kernel&>(k).elemIndex(k.objects[k.rep(e.a)], e.b, elem)
                   ? fn(k.rep(e.a), elem, mask(k.rep(e.a), lo, w), lo, w)
                   : void();
      fn(k.rep(e.a), kNone32, mask(k.rep(e.a), lo, w), lo, w);
      for (uint32_t i = 0; i < k.extra[e.b]; ++i) all(k.extra[e.b + 1 + i]);
      return;
    }
    if (e.op == EOp::PartSel && direct(e.a)) return reads(e.a, static_cast<int32_t>(e.b), e.width, fn);
    if (elab::I128 at = 0; e.op == EOp::BitSel && direct(e.a) && readsNothing(e.b))
      return const_cast<Kernel&>(k).evalIndex(e.b, at) ? reads(e.a, elab::dimAt(k.extra, e.c).offset(at), 1, fn)
                                                       : void();
    const Args as = argsOf(e.op);
    const uint32_t v[] = {e.a, e.b, e.c};
    for (int i = 0; i < 3; ++i)
      if (as[i] == Arg::Expr)
        all(v[i]);
      else if (as[i] == Arg::Exprs)
        for (uint32_t j = 0; j < k.extra[v[i]]; ++j) all(k.extra[v[i] + 1 + j]);
  }
  // The variables and edges the event control at the head of a process waits for.
  std::vector<std::pair<uint32_t, uint8_t>> waitsFor(uint32_t proc) const {
    std::vector<std::pair<uint32_t, uint8_t>> s;
    const Code& c = body(proc);
    need(c.ins.size() >= 2 && c.ins[0].op == SOp::WaitEvent && c.ins.back().op == SOp::Jump && c.ins.back().a == 0,
         "process {} is no `always @(...)`", proc);
    for (const EventItem& it : k.eventControls[c.ins[0].a].items) {
      need(k.exprs[it.expr].op == EOp::Read, "process {} waits for an expression", proc);
      const uint32_t o = k.rep(k.exprs[it.expr].a);
      const uint8_t edge = it.edge == 1 || it.edge == 2 ? it.edge : uint8_t(0);
      s.emplace_back(edge && p.delays.on ? k.passedOn(ownerOf, o) : o, edge);
    }
    std::sort(s.begin(), s.end());
    s.erase(std::unique(s.begin(), s.end()), s.end());
    return s;
  }

  void units() const {
    need(p.queuedUnits % 64 == 0 && p.queuedUnits <= nUnits, "{} units with an event of their own, of {}",
         p.queuedUnits, nUnits);
    std::vector<uint8_t> assigned(k.assigns.size(), 0), covered(nUnits, 0);
    std::vector<uint32_t> proc(k.processes.size(), 0);
    for (uint32_t u = 0; u < nUnits; ++u) {
      const Plan::Unit& x = p.units[u];
      if (x.id == kNone32) continue;
      if (x.proc)
        need(x.id < proc.size() && p.mode[x.id] == Plan::Mode::Sweep && p.placeOf[x.id] == u && !proc[x.id]++,
             "unit {}: process {}", u, x.id);
      else
        need(x.id < assigned.size() && p.swept[x.id] && !assigned[x.id]++, "unit {}: assignment {}", u, x.id);
    }
    for (uint32_t i = 0; i < assigned.size(); ++i)
      need(assigned[i] == p.swept[i], "assignment {} is swept, but no unit", i);
    for (uint32_t i = 0; i < proc.size(); ++i)
      need(proc[i] == (p.mode[i] == Plan::Mode::Sweep), "process {} is swept, but no unit", i);
    for (const Plan::Batch& b : p.batches) {
      need(b.count && uint64_t(b.first) + b.count <= nUnits &&
               (b.first >= p.queuedUnits || b.first + b.count <= p.queuedUnits),
           "a batch of units [{}, +{})", b.first, b.count);
      std::string shape;
      for (uint32_t u = b.first; u < b.first + b.count; ++u) {
        need(p.units[u].id != kNone32 && !covered[u]++, "unit {} in two batches, or none", u);
        if (b.constant) {
          need(!p.units[u].proc, "a constant process");
          const uint32_t e = k.assigns[p.units[u].id].expr;
          reads(e, 0, k.exprs[e].width, [&](uint32_t o, uint32_t, uint64_t m, int64_t, uint32_t) {
            need(!m, "constant unit {} reads `{}`", u, name(o));
          });
          continue;
        }
        Canon c(k, false);
        if (p.units[u].proc)
          c.code(k.processes[p.units[u].id].first);
        else
          c.expr(k.assigns[p.units[u].id].expr);
        if (u == b.first)
          shape = std::move(c.key);
        else
          need(c.key == shape, "units {} and {} of one batch differ in shape", b.first, u);
      }
    }
    for (uint32_t u = 0; u < nUnits; ++u) need(covered[u] == (p.units[u].id != kNone32), "unit {} is in no batch", u);
  }

  // Every reader is marked by every change of what it reads; nothing outside an event of its own
  // reaches a variable somebody waits for; a variable is evaluated on one side of queuedUnits only.
  void fans() const {
    rows(p.objFan, nObj, "readers of variables");
    uint64_t cells = 0;
    need(p.cellBase.size() == nObj, "readers of elements: {} variables", p.cellBase.size());
    for (uint32_t o = 0; o < nObj; ++o)
      if (p.cellBase[o] != kNone32)
        cells += k.objects[o].count,
            need(uint64_t(p.cellBase[o]) + k.objects[o].count < p.cellFan.start.size(), "elements of `{}`", name(o));
    rows(p.cellFan, cells, "readers of elements");
    auto fan = [&](const Rows<Plan::Fan>& r, uint32_t row, uint32_t u) {
      uint64_t m = 0;
      for (const Plan::Fan *f =
               std::lower_bound(r.begin(row), r.end(row), u, [](const Plan::Fan& x, uint32_t v) { return x.unit < v; });
           f != r.end(row) && f->unit == u; ++f)
        m |= f->mask;
      return m;
    };
    for (const Rows<Plan::Fan>* r : {&p.objFan, &p.cellFan})
      for (uint32_t row = 0; row + 1 < r->start.size(); ++row)
        for (const Plan::Fan* f = r->begin(row); f != r->end(row); ++f)
          need(f->unit < nUnits && p.units[f->unit].id != kNone32 && f->mask &&
                   (f == r->begin(row) || f[-1].unit <= f->unit),
               "reader {} in row {}", f->unit, row);
    struct Writer {
      uint32_t unit, elem;
      uint64_t mask;
      int64_t lo;
      uint32_t w;
    };
    std::vector<std::vector<Writer>> writers(nObj);
    std::vector<uint8_t> constant(nUnits, 0);
    for (const Plan::Batch& b : p.batches)
      for (uint32_t u = b.first; u < b.first + b.count; ++u) constant[u] = b.constant;
    for (uint32_t u = 0; u < nUnits; ++u)
      if (p.units[u].id != kNone32)
        writes(u, [&](uint32_t o, uint32_t elem, uint64_t m, int64_t lo, uint32_t w) {
          writers[o].push_back({u, elem, m, lo, w});
          need(p.observed[o] != 1 || u < p.queuedUnits,
               "unit {} writes `{}`, which somebody waits for, without an event of its own", u, name(o));
        });
    for (uint32_t o = 0; o < nObj; ++o) {
      bool queued = false, settled = false;
      for (const Writer& w : writers[o]) (w.unit < p.queuedUnits ? queued : settled) |= !constant[w.unit];
      need(!(queued && settled), "`{}` is evaluated by events in part, and in part in the sweep", name(o));
    }
    // Who reads what, and the order: an edge back is a loop of the design.
    std::vector<std::vector<uint32_t>> next(nUnits);
    std::vector<uint32_t> before(nUnits, 0);
    uint32_t back = kNone32;
    auto reader = [&](uint32_t u, uint32_t o, uint32_t elem, uint64_t m, int64_t lo, uint32_t bits) {
      const uint64_t direct = fan(p.objFan, o, u),
                     cell = elem != kNone32 && p.cellBase[o] != kNone32 ? fan(p.cellFan, p.cellBase[o] + elem, u) : 0;
      need(!(m & ~(direct | cell)), "unit {} reads `{}`, but not every change marks it", u, name(o));
      for (const Writer& w : writers[o]) {
        if (w.unit == u || !(w.mask & m) || lo >= w.lo + w.w || w.lo >= lo + bits ||
            (w.elem != elem && w.elem != kNone32 && elem != kNone32))
          continue;
        need(u >= p.queuedUnits || constant[w.unit] || w.unit < p.queuedUnits,
             "unit {} has an event of its own and reads `{}`, which the sweep makes", u, name(o));
        if (constant[w.unit] || (u < p.queuedUnits) != (w.unit < p.queuedUnits)) continue;
        if (u >= p.queuedUnits) next[w.unit].push_back(u), ++before[u];
        if (u >= p.queuedUnits && w.unit > u) back = u;
      }
    };
    for (uint32_t u = 0; u < nUnits; ++u) {
      const Plan::Unit& x = p.units[u];
      if (x.id == kNone32) continue;
      if (!x.proc) {
        reads(k.assigns[x.id].expr, 0, k.exprs[k.assigns[x.id].expr].width,
              [&](uint32_t o, uint32_t elem, uint64_t m, int64_t lo, uint32_t w) {
                if (m) reader(u, o, elem, m, lo, w);
              });
        continue;
      }
      std::vector<uint32_t> own;
      writes(u, [&](uint32_t o, uint32_t, uint64_t, int64_t, uint32_t) { own.push_back(o); });
      auto mine = [&](uint32_t o) {
        return std::find(own.begin(), own.end(), o) != own.end();
      };
      const auto list = waitsFor(x.id);
      for (auto& [o, edge] : list) {
        need(!edge, "swept process {} waits for an edge", x.id);
        if (mine(o)) continue;
        std::vector<uint32_t> elems;  // of an array those it reads, if every index is a constant and the plan made the
                                      // process (another one first runs at any change)
        auto element = [&](uint32_t r, uint32_t elem) {
          if (r == o) elems.push_back(k.objects[o].count == 1 ? kNone32 : elem);
        };
        for (const Instr& in : body(x.id).ins) {
          const Args as = argsOf(in.op);
          if (in.op == SOp::WaitEvent || in.op == SOp::Show) continue;
          if (as[0] == Arg::Expr) eachRead(k, in.a, element, [](const Expr&) {});
          if (as[1] == Arg::Expr) eachRead(k, in.b, element, [](const Expr&) {});
        }
        if (x.id < p.made || elems.empty() || std::find(elems.begin(), elems.end(), kNone32) != elems.end())
          elems.assign(1, kNone32);
        for (uint32_t elem : elems) reader(u, o, elem, ~uint64_t(0), 0, k.objects[o].width);
      }
      // (An index outside a variable names it and reads nothing: what is assigned to it may then be gone,
      // Planner::dropDead.)
      auto unread = [&](uint32_t o) {
        return std::ranges::any_of(p.unseen, [&](const auto& v) {
          return v.first == o &&
                 v.second == (k.objects[o].width > 63 ? ~uint64_t(0) : (uint64_t(1) << k.objects[o].width) - 1);
        });
      };
      auto named = [&](uint32_t o, uint32_t) {
        need(p.keep(u) == Plan::Keep::Listed || mine(o) || unread(o) ||
                 std::binary_search(list.begin(), list.end(), std::pair<uint32_t, uint8_t>{o, 0}),
             "swept process {} reads `{}`, and does not wait for it", x.id, name(o));
      };
      for (const Instr& in : body(x.id).ins) {
        const Args as = argsOf(in.op);
        need(in.op != SOp::AssignNB && as[2] != Arg::Timing, "swept process {} assigns with `<=`", x.id);
        if (in.op == SOp::WaitEvent || in.op == SOp::Show) continue;
        if (as[0] == Arg::Expr) eachRead(k, in.a, named, [](const Expr&) {});
        if (as[1] == Arg::Expr) eachRead(k, in.b, named, [](const Expr&) {});
      }
      if (p.keep(u) != Plan::Keep::Listed || u < p.queuedUnits)
        continue;  // what it does not wait for comes before it too, if that goes
      auto also = [&](uint32_t o, uint32_t) {
        if (mine(o) || std::binary_search(list.begin(), list.end(), std::pair<uint32_t, uint8_t>{o, 0})) return;
        for (const Writer& w : writers[o])
          if (w.unit != u && w.unit >= p.queuedUnits && !constant[w.unit]) next[w.unit].push_back(u), ++before[u];
      };
      for (const Instr& in : body(x.id).ins) {
        const Args as = argsOf(in.op);
        if (in.op == SOp::WaitEvent || in.op == SOp::Show) continue;
        if (as[0] == Arg::Expr) eachRead(k, in.a, also, [](const Expr&) {});
        if (as[1] == Arg::Expr) eachRead(k, in.b, also, [](const Expr&) {});
      }
    }
    if (back == kNone32) return;
    std::vector<uint32_t> ready;
    uint32_t left = 0;
    for (uint32_t u = p.queuedUnits; u < nUnits; ++u)
      if (p.units[u].id != kNone32) before[u] ? ++left : (ready.push_back(u), 0u);
    while (!ready.empty()) {
      const uint32_t u = ready.back();
      ready.pop_back();
      for (uint32_t v : next[u])
        if (--before[v] == 0) ready.push_back(v), --left;
    }
    need(left, "unit {} comes before what it reads, and the design has no loop", back);
  }

  void processes() const {
    std::vector<std::vector<std::pair<uint32_t, uint8_t>>> list(p.groups.size() +
                                                                p.exact.size());  // by target, as the senses have it
    rows(p.senses, nObj, "senses");
    for (uint32_t o = 0; o < nObj; ++o)
      for (const Plan::Sense* s = p.senses.begin(o); s != p.senses.end(o); ++s) {
        need(s->target < list.size() && s->edge <= 2, "`{}` wakes {} of {}", name(o), s->target, list.size());
        list[s->target].emplace_back(o, s->edge);
        need(p.observed[o] == 1 || (p.observed[o] == 2 && s->target < p.groups.size()),
             "`{}` wakes a process, and its changes are not told", name(o));
      }
    for (auto& l : list) std::sort(l.begin(), l.end());
    std::vector<uint8_t> made(nObj, 0);  // by the plan's own processes and logic
    for (uint32_t u = 0; u < nUnits; ++u)
      if (p.units[u].id != kNone32) writes(u, [&](uint32_t o, uint32_t, uint64_t, int64_t, uint32_t) { made[o] = 1; });
    std::vector<uint8_t> seen(k.processes.size(), 0);
    auto member = [&](uint32_t proc, Plan::Mode mode, uint32_t place, uint32_t target) {
      need(proc < k.processes.size() && p.mode[proc] == mode && p.placeOf[proc] == place && !seen[proc]++,
           "process {} at place {}", proc, place);
      need(waitsFor(proc) == list[target], "process {} does not wait for what wakes it", proc);
    };
    uint32_t next = 0;
    for (uint32_t g = 0; g < p.groups.size(); ++g) {
      need(!p.groups[g].batches.empty() && !list[g].empty(), "group {} is empty", g);
      for (const Plan::Batch& b : p.groups[g].batches) {
        need(b.first == next && b.count && (!b.alone || b.count == 1), "group {}: members [{}, +{})", g, b.first,
             b.count);  // one after the other: Kernel::fire
        next += b.count;
        need(next <= p.members.size(), "group {}: {} members of {}", g, next, p.members.size());
        std::string shape;
        for (uint32_t m = b.first; m < next; ++m) {
          member(p.members[m], Plan::Mode::Group, m, g);
          Canon c(k, false);
          c.code(k.processes[p.members[m]].first);
          if (m == b.first)
            shape = std::move(c.key);
          else
            need(c.key == shape, "processes {} and {} of one batch differ in shape", p.members[b.first], p.members[m]);
          for (const Instr& in : body(p.members[m]).ins)
            if (in.op == SOp::Assign || in.op == SOp::AssignNB)
              leaves(in.a, [&](const LVal& l) {
                made[k.rep(l.obj)] = 1;
                need(in.op == SOp::AssignNB || p.observed[k.rep(l.obj)] != 1,
                     "process {} writes `{}` with `=`, and somebody waits for it", p.members[m], name(k.rep(l.obj)));
                need(b.alone || p.observed[k.rep(l.obj)] != 1, "process {} wakes somebody by `{}`, from a batch",
                     p.members[m], name(k.rep(l.obj)));
              });
        }
      }
    }
    need(next == p.members.size(), "{} members, {} in groups", p.members.size(), next);
    for (uint32_t x = 0; x < p.exact.size(); ++x)
      member(p.exact[x], Plan::Mode::Exact, x, static_cast<uint32_t>(p.groups.size()) + x);
    for (uint32_t i = 0; i < seen.size(); ++i)
      need(seen[i] == (p.mode[i] == Plan::Mode::Group || p.mode[i] == Plan::Mode::Exact), "process {} is in no list",
           i);
    // What a process that is never run waits for: nobody who runs writes it, and no logic but such as reads nothing
    // that is written.
    std::vector<uint8_t> moves(nObj, 0);
    // (Logic of the plan's own is an assignment: it runs at time 0, and then if something that it waits for changes.)
    std::vector<uint8_t> never(k.codes.size(), 0);
    auto own = [&](uint32_t i) {
      return i >= p.made && p.mode[i] == Plan::Mode::Sweep;
    };
    for (uint32_t i = 0; i < p.mode.size(); ++i) never[k.processes[i].first] = !Plan::runs(p.mode[i]) || own(i);
    auto runs = [&](uint32_t code) {
      never[code] = 0;
      for (const Instr& in : k.codes[code].ins)
        if (writesTo(in.op))
          leaves(in.a, [&](const LVal& l) {
            if (l.obj != kNone32) moves[k.rep(l.obj)] = 1;
          });
    };
    for (uint32_t i = 0; i < k.codes.size(); ++i)
      if (!never[i]) runs(i);
    for (bool again = true; again;) {
      again = false;
      for (uint32_t i = p.made; i < p.mode.size(); ++i)
        if (const uint32_t code = k.processes[i].first;
            own(i) && never[code] &&
            std::ranges::any_of(waitsFor(i), [&](const auto& s) { return moves[s.first] != 0; }))
          runs(code), again = true;
      for (const ContAssign& a : k.assigns) {
        bool some = false;
        if (!a.collapsed)
          eachRead(k, a.expr, [&](uint32_t o, uint32_t) { some = some || moves[k.rep(o)]; }, [](const Expr&) {});
        for (uint32_t x : a.drivers)
          if (const uint32_t o = k.drivers[x].obj; some && o != kNone32)
            again = again || !moves[k.rep(o)], moves[k.rep(o)] = 1;
      }
    }
    for (uint32_t i = 0; i < p.mode.size(); ++i)
      if (p.mode[i] == Plan::Mode::Never && std::ranges::any_of(k.codes[k.processes[i].first].ins, [](const Instr& in) {
            return writesTo(in.op) || in.op == SOp::SysTask;
          }))  // (or it has nothing to do)
        for (auto& [o, edge] : waitsFor(i))
          need(!moves[o], "process {} never runs, and waits for `{}`, which changes", i, name(o));
    for (uint32_t g = 0; g < p.groups.size(); ++g) {
      bool derived = false;
      for (auto& [o, edge] : list[g]) derived = derived || made[o];
      need(derived == p.groups[g].derived, "group {}: whether the plan makes its clock", g);
    }
  }

  // Whoever waits outside the plan is told of every change.
  void watched() const {
    auto told = [&](uint32_t o) {
      need(p.observed[k.rep(o)], "somebody waits for `{}`, and its changes are not told", name(k.rep(o)));
    };
    for (uint32_t o = 0; o < nObj && o < k.watchers.size(); ++o)
      for (const Watch& w : k.watchers[o])
        if (w.kind != Watch::Assign || !p.swept[w.id]) told(o);
    for (uint32_t i = 0; i < k.processes.size(); ++i) {
      if (p.mode[i] != Plan::Mode::Thread) continue;
      for (const Instr& in : body(i).ins)
        if (in.op == SOp::WaitEvent)
          for (const auto& ds : k.eventControls[in.a].deps)
            for (uint32_t o : ds) told(o);
        else if (in.op == SOp::WaitCond)
          eachRead(k, in.b, [&](uint32_t o, uint32_t) { told(o); }, [](const Expr&) {});
        else if (in.op == SOp::Assign || in.op == SOp::AssignNB || in.op == SOp::JumpIfNot || in.op == SOp::Eval ||
                 in.op == SOp::Delay || in.op == SOp::RepeatBegin)
          eachRead(
              k, in.b,
              [&](uint32_t o, uint32_t) {
                need(p.threadReads[o], "process {} reads `{}`, and threadReads does not say so", i, name(o));
              },
              [](const Expr&) {});
    }
    for (const Plan::Clock& c : p.clocks) {
      need(c.code < k.codes.size() && c.obj < nObj && !c.steps.empty() &&
               c.head + c.counted + 2 * c.steps.size() < k.codes[c.code].ins.size(),
           "a clock in body {}", c.code);
      const Instr& end = k.codes[c.code].ins[c.head + c.counted + 2 * c.steps.size()];
      need(end.op == SOp::Jump && end.a == c.head, "the clock `{}` is no loop", name(c.obj));
      for (const Plan::Sense* s = p.senses.begin(c.obj); s != p.senses.end(c.obj); ++s)
        need(s->target < p.groups.size() && s->target < 32 && s->edge, "the clock `{}` wakes more than groups",
             name(c.obj));
    }
  }

  void run() const {
    if (!p.on) {
      need(p.units.empty() && p.members.empty() && p.exact.empty() && p.clocks.empty(),
           "a plan that is off, and not empty");
      return;
    }
    need(p.mode.size() == k.processes.size() && p.placeOf.size() == k.processes.size() &&
             p.swept.size() == k.assigns.size() && p.observed.size() == nObj && p.threadReads.size() == nObj,
         "a table of another size than the design");
    units();
    fans();
    processes();
    watched();
  }
};

template <class Check>
std::string verdict(const Check& c) {
  try {
    c.run();
  } catch (const Bad& b) {
    return b.what;
  }
  return {};
}

}  // namespace

std::string verifyTables(const Kernel& k) {
  return verdict(Tables{k});
}
std::string verifyPlan(const Kernel& k) {
  return verdict(PlanCheck(k));
}

void verifyOrEnd(const Kernel& k) {
  std::string why = verifyTables(k);
  if (why.empty()) why = verifyPlan(k);
  if (why.empty()) return;
  std::fprintf(stderr, "vera: internal error: digital plan: %s\n", why.c_str());
  std::abort();
}

}  // namespace vams::dig
