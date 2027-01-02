// Events, $bound_step and the operators that remember a waveform, for a device of --emit=core (docs/core.md, "Events"): written in the
// module's own instructions over variables that keep a value, so that every kernel has them, with their derivatives.
//
// The simulator owns the time and the steps. So the device never rejects a step; it says what it waits for, in variables that the entry
// `watch` evaluates alone (AmirModule::Core::watches): a number that reaches 0 from below where an event is, the next time it wants a
// point, the longest step. And it has no event inside an iteration: `fires` is true in `accept` (and where text is made), which moves the
// state; `linearize` sees what the last accepted point has left. Before the first accepted point there is no side to come from: `above`
// and `@(initial_step)` are asked at every iterate.
//
// What an operator does is what runtime/vams_sim.h's does (src/sim/analog_ops.cpp), which `vera --run` calls.
#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <memory>
#include <optional>

#include "amir_rebuild.h"
#include "from_card.h"
#include "vams/ir/control_deps.h"
#include "vams/sim/testbench.h"
#include "vams_sim.h"

namespace vams {
namespace {

constexpr double kNever = std::numeric_limits<double>::infinity();
constexpr uint32_t kRamps = 8;        // of a transition with a delay, under way and to come
constexpr uint32_t kLandedBits = 52;  // sites in one field `$landed`

bool isCall(const ir::Inst& in, AOp op, Builtin b) {
  return static_cast<AOp>(in.op) == op && static_cast<Builtin>(in.a) == b;
}
bool isTask(const ir::Inst& in, SysTask t) {
  return static_cast<AOp>(in.op) == AOp::SysTask && static_cast<SysTask>(in.a) == t;
}

}  // namespace

bool asksForAnalysis(const AmirModule& m, const ir::Inst& call) {
  return std::ranges::any_of(argCellsOf(m, call), [&](uint32_t cell) {
    const std::string name = constantText(m, cell).value_or("");
    return name != "noise" && name != kStaticField && name != kFiresField;
  });
}

namespace {

// The variables, fields and places of the watch that a module gets, by name: made when they are first asked for.
struct Places {
  AmirModule& m;
  const std::function<Symbol(std::string_view)>& intern;
  uint32_t variable(const std::string& name, double init, bool kept = true) {
    const Symbol s = intern(name);
    for (uint32_t k = 0; k < m.memory.size(); ++k)
      if (m.memory[k].name == s) return k;
    m.memory.push_back({s, Type::Real, m.memoryCells(), 1, {init}, kept});
    return static_cast<uint32_t>(m.memory.size() - 1);
  }
  uint32_t field(const std::string& name, double standard) {  // its place among the numbers of an instance
    auto& fields = m.core.fields;
    for (uint32_t k = 0; k < fields.size(); ++k)
      if (fields[k].name == name) return kCoreFields + k;
    fields.push_back({name, standard});
    return kCoreFields + static_cast<uint32_t>(fields.size() - 1);
  }
  // `site`: 255 for what all of its kind share.
  uint32_t watch(uint8_t kind, uint32_t site, double standard) {
    for (const AmirModule::Core::Watch& w : m.core.watches)
      if (w.kind == kind && w.site == site) return w.memory;
    const uint32_t v = variable("$watch" + std::to_string(m.core.watches.size()), standard, false);
    m.core.watches.push_back({kind, static_cast<uint8_t>(site), v, standard});
    return v;
  }
};

// Instructions in the new body, for one call of the old one.
struct Writer {
  AmirBuilder& nb;
  uint32_t origin;
  uint32_t op(AOp o, uint32_t a, uint32_t b = kNone32, uint32_t c = kNone32, Type type = Type::Real) {
    return nb.value(o, type, a, b, c, origin);
  }
  uint32_t real(double v) { return nb.constant(v); }
  uint32_t add(uint32_t a, uint32_t b) { return op(AOp::Add, a, b); }
  uint32_t sub(uint32_t a, uint32_t b) { return op(AOp::Sub, a, b); }
  uint32_t mul(uint32_t a, uint32_t b) { return op(AOp::Mul, a, b); }
  uint32_t div(uint32_t a, uint32_t b) { return op(AOp::Div, a, b); }
  uint32_t neg(uint32_t a) { return op(AOp::Neg, a); }
  uint32_t is(AOp o, uint32_t a, uint32_t b) { return op(o, a, b, kNone32, Type::Integer); }
  uint32_t both(uint32_t a, uint32_t b) { return is(AOp::LogAnd, a, b); }
  uint32_t either(uint32_t a, uint32_t b) { return is(AOp::LogOr, a, b); }
  uint32_t no(uint32_t a) { return op(AOp::LogNot, a, kNone32, kNone32, Type::Integer); }
  uint32_t choose(uint32_t c, uint32_t a, uint32_t b) { return op(AOp::Select, c, a, b); }
  uint32_t call(Builtin b, uint32_t x, uint32_t y = kNone32) { return op(AOp::Call, static_cast<uint32_t>(b), x, y); }
  uint32_t load(uint32_t variable) { return op(AOp::Load, variable); }
  void store(uint32_t variable, uint32_t v) { nb.effect(AOp::Store, variable, kNone32, v, origin); }
  // A call over one argument that is a constant: a text, or a number.
  uint32_t asked(Builtin b, uint32_t constant, Type type) {
    const uint32_t list = op(AOp::Arg, constant, kNone32, argclass::kLiteral, nb.inst(constant).type),
                   id = nb.effect(AOp::CallN, static_cast<uint32_t>(b), list, kNone32, origin);
    nb.inst(id).type = type;
    return id;
  }
  uint32_t field(uint32_t place) { return asked(Builtin::Mfactor, real(place), Type::Real); }
};

class Operators {
 public:
  Operators(AmirModule& module, const std::function<Symbol(std::string_view)>& intern, const CoreOperators& which)
      : m(module), places{module, intern}, which_(which) {}

  bool run();

 private:
  enum class What : uint8_t {
    None,
    Cross,
    Above,
    LastCrossing,
    Timer,
    QuietTimer,
    Transition,
    Slew,
    Delay,
    First,
    Last,
    Longest,
    Table,
    Analysis,
    Zi
  };
  What whatOf(uint32_t i);
  bool idle(uint32_t timer);
  // A noise_table's knots: instructions of the old body, or the numbers of its file. Nothing: none that the card decides.
  struct Knots {
    std::vector<uint32_t> values;
    std::vector<double> numbers;
  };
  std::optional<Knots> knotsOf(const ir::Inst& call) const;
  // The vectors of a Z filter: places in its list of arguments, from `first` and `second` on; the sampling period stands at `rest`. Nothing:
  // the card does not decide them.
  struct Coefficients {
    size_t first = 0, firsts = 0, second = 0, seconds = 0, rest = 0;
  };
  std::optional<Coefficients> coefficientsOf(const ir::Inst& call) const;

  uint32_t write(Writer& w, What what, const ir::Inst& call, const std::vector<uint32_t>& args);
  uint32_t level(Writer& w, uint32_t site, const std::vector<uint32_t>& args, size_t tolerances, uint32_t value);
  uint32_t landed(Writer& w, uint32_t site);
  void jump(Writer& w, uint32_t when) {
    const uint32_t v = m.core.jumped = places.variable("$jumped", 0.0);
    w.store(v, w.choose(when, w.real(1.0), w.load(v)));
  }
  uint32_t cross(Writer& w, const std::vector<uint32_t>& args);
  uint32_t above(Writer& w, const std::vector<uint32_t>& args);
  uint32_t lastCrossing(Writer& w, const std::vector<uint32_t>& args);
  uint32_t timer(Writer& w, const std::vector<uint32_t>& args, bool quiet);
  uint32_t transition(Writer& w, const std::vector<uint32_t>& args);
  uint32_t slew(Writer& w, const std::vector<uint32_t>& args);
  uint32_t delay(Writer& w, const std::vector<uint32_t>& args);
  uint32_t mixedLevel(Writer& w, const std::string& name, uint32_t x, uint32_t on, uint32_t ups, uint32_t downs,
                      const std::vector<uint32_t>& args, size_t tolerances);
  // The time of the value that a waveform's variables hold: of the last accepted point, and in a mixed device of the first solution of this
  // time, from which they go on (docs/core-mixed.md, `carried`).
  uint32_t since(Writer& w) { return m.core.mixed ? w.choose(again_, now_, before_) : before_; }
  uint32_t zi(Writer& w, const ir::Inst& call, const std::vector<uint32_t>& args);
  // Whether the analysis, two numbers of the instance, is one of those that the call names; the first of them.
  uint32_t analysis(Writer& w, const ir::Inst& call);
  uint32_t kind(Writer& w);
  void until(Writer& w, uint32_t t) { atMost(w, places.watch(kCoreUntil, 255, kNever), t); }
  static void atMost(Writer& w, uint32_t variable, uint32_t v) {
    const uint32_t was = w.load(variable);
    w.store(variable, w.choose(w.is(AOp::CmpLt, v, was), v, was));
  }
  std::string own(const char* name) { return "$" + std::string(name) + std::to_string(count_++); }

  AmirModule& m;
  Places places;
  const CoreOperators& which_;
  uint32_t count_ = 0, sites_ = 0, firstNet_ = 0;
  std::unique_ptr<ControlDeps> on_;  // of the body before, for idle()
  std::vector<uint8_t> elsewhere_;
  double still_ = 0.0, noise_ = 0.0;  // texts of the module: kStaticField, "noise"
  // In the new body: the time, that of the last accepted point (-infinity: none yet), whether there is one, whether time runs since then
  // and whether it has gone on, and whether this evaluation moves the state.
  uint32_t now_ = kNone32, before_ = kNone32, some_ = kNone32, runs_ = kNone32, moving_ = kNone32, fires_ = kNone32;
  // ... for the output of a waveform: in a small signal around a point it follows its input (LRM 4.5.8, 4.5.9), as where time stands still.
  uint32_t waves_ = kNone32;
  uint32_t again_ = kNone32;  // of a mixed device: whether this is no longer the first solution of its time
};

Operators::What Operators::whatOf(uint32_t i) {
  const ir::Inst& in = m.body.insts[i];
  if (isCall(in, AOp::CallN, Builtin::AnalogInitial)) return which_.initial ? What::First : What::None;
  if (isCall(in, AOp::CallOp, Builtin::InitialStep) && in.b == kNone32)
    return which_.initial ? What::First : What::None;
  if (which_.analysis && isCall(in, AOp::CallN, Builtin::Analysis) &&
      (asksForAnalysis(m, in) || constantText(m, argCellsOf(m, in)[0]) == "noise"))
    return What::Analysis;
  if (!which_.others) return What::None;
  if (isCall(in, AOp::CallOp, Builtin::InitialStep)) return What::First;
  if (isTask(in, SysTask::BoundStep)) return What::Longest;
  if (isCall(in, AOp::CallN, Builtin::NoiseTable) || isCall(in, AOp::CallN, Builtin::NoiseTableLog))
    return knotsOf(in) ? What::Table : What::None;
  if (static_cast<AOp>(in.op) != AOp::CallOp) return What::None;
  switch (static_cast<Builtin>(in.a)) {
    case Builtin::Cross: return What::Cross;
    case Builtin::Above: return What::Above;
    case Builtin::LastCrossing: return What::LastCrossing;
    case Builtin::Timer: return idle(i) ? What::QuietTimer : What::Timer;
    case Builtin::Transition: return What::Transition;
    case Builtin::Slew: return What::Slew;
    case Builtin::Absdelay: return What::Delay;
    case Builtin::FinalStep: return What::Last;
    case Builtin::ZiZp:
    case Builtin::ZiZd:
    case Builtin::ZiNp:
    case Builtin::ZiNd: return coefficientsOf(in) ? What::Zi : What::None;
    default: return What::None;
  }
}

// Whether nothing runs by a timer: it asks for points alone.
bool Operators::idle(uint32_t timer) {
  if (!on_) on_ = std::make_unique<ControlDeps>(m.body), elsewhere_ = readElsewhere(m);
  if (elsewhere_[timer]) return false;
  const Decided what = decidedBy(m, *on_, timer);
  return what.effects.empty() && what.texts.empty() && what.phis.empty();
}

// (name, file | f0, p0, f1, p1, ...)
std::optional<Operators::Knots> Operators::knotsOf(const ir::Inst& call) const {
  const std::vector<uint32_t> cells = argCellsOf(m, call);
  Knots k;
  if (cells.size() == 2) {
    const std::optional<std::string> file = constantText(m, cells[1]);
    std::vector<std::pair<double, double>> points;
    std::string why;
    if (!file || !readNoiseTable(*file, points, why)) return std::nullopt;
    if (which_.read) which_.read(*file);
    for (const auto& [f, p] : points) k.numbers.push_back(f), k.numbers.push_back(p);
  } else {
    FromCard fromCard{m};
    for (size_t c = 1; c < cells.size(); ++c) {
      const uint32_t v = m.body.insts[cells[c]].a;
      if (v == kNone32 || !fromCard(v)) return std::nullopt;
      k.values.push_back(v);
    }
  }
  return k;
}

std::optional<Operators::Coefficients> Operators::coefficientsOf(const ir::Inst& call) const {
  std::vector<uint32_t> args, first, second;
  for (const uint32_t cell : argCellsOf(m, call)) args.push_back(m.body.insts[cell].a);
  FromCard fromCard{m};
  Coefficients c;
  c.rest = filterVectors(m, args, fromCard, first, second);
  if (c.rest == 0 || c.rest >= args.size()) return std::nullopt;
  c.firsts = first.size(), c.seconds = second.size();
  c.first = 2, c.second = 3 + c.firsts;
  return c;
}

// ---- events ------------------------------------------------------------------------------------

// Whether the simulator has sent the step to this site: a bit of a field.
uint32_t Operators::landed(Writer& w, uint32_t site) {
  const uint32_t part = site / kLandedBits;
  const uint32_t all = w.field(places.field(part ? "$landed" + std::to_string(part) : std::string("$landed"), 0.0));
  const uint32_t from =
      w.call(Builtin::Floor, w.mul(all, w.real(std::ldexp(1.0, -static_cast<int>(site % kLandedBits)))));
  return w.is(AOp::CmpNe, from, w.mul(w.real(2.0), w.call(Builtin::Floor, w.mul(from, w.real(0.5)))));
}

// A level that the step has to end at, with the tolerances that the source names, and whether it is reached.
uint32_t Operators::level(Writer& w, uint32_t site, const std::vector<uint32_t>& args, size_t tolerances,
                          uint32_t value) {
  w.store(places.watch(kCoreLevel, site, -kNever), value);
  for (const size_t k : {size_t(0), size_t(1)})
    if (tolerances + k < args.size() && args[tolerances + k] != kNone32)
      w.store(places.watch(k ? kCoreValueTolerance : kCoreTimeTolerance, site, 0.0), args[tolerances + k]);
  return w.either(w.is(AOp::CmpGe, value, w.real(0.0)), landed(w, site));
}

// A level in a mixed device, where a time can have several solutions (docs/core-mixed.md), from below (`ups`) and from above. `side`: where the
// value was at the last point, 0 on the level. Of the first solution of this time, which goes on to the others (`carried`): `first`, where that
// one has it, for a digital value can make it jump from there; `hair`, how far beside the level it still counts as there, 0 if it does not.
// What has been reached stays so, by its bit in `$landed`.
uint32_t Operators::mixedLevel(Writer& w, const std::string& name, uint32_t x, uint32_t on, uint32_t ups,
                               uint32_t downs, const std::vector<uint32_t>& args, size_t tolerances) {
  const uint32_t side = places.variable(name, 0.0), first = places.variable(name + "first", 0.0),
                 hair = places.variable(name + "hair", 0.0), zero = w.real(0.0);
  for (const uint32_t v : {first, hair}) m.core.carried.push_back(v);
  auto size = [&](uint32_t v) {
    return w.call(Builtin::Abs, v);
  };
  const uint32_t was = w.load(side), from = w.choose(again_, w.load(first), zero), beside = w.load(hair);
  const uint32_t up = w.both(ups, w.is(AOp::CmpLt, was, zero)), down = w.both(downs, w.is(AOp::CmpGt, was, zero)),
                 value = w.choose(up, x, w.choose(down, w.neg(x), w.real(-kNever)));
  const uint32_t jumps = w.either(w.both(w.both(ups, w.is(AOp::CmpLt, from, zero)), w.is(AOp::CmpGe, x, zero)),
                                  w.both(w.both(downs, w.is(AOp::CmpGt, from, zero)), w.is(AOp::CmpLe, x, zero)));
  const uint32_t asked = w.choose(on, w.choose(jumps, size(x), value), w.real(-kNever)),
                 hit = w.both(on, level(w, sites_++, args, tolerances, asked));
  // At the level the value is on no side until it has left it. A simulator puts the point a little before the level or behind it: within a
  // hundredth of the way, short of it. A later solution is at the level if the first one was, and no farther away; on both sides, for
  // where the digital half has answered the way may turn. All else has gone, and the way back is a crossing of its own.
  const uint32_t stood = w.is(AOp::CmpEq, was, zero),
                 within = w.choose(again_, w.add(beside, w.mul(w.real(1e-5), size(was))),
                                   w.choose(stood, beside, w.mul(w.real(0.01), size(was)))),
                 shortOf = w.no(w.is(AOp::CmpGt, value, zero)),
                 at =
                     w.both(w.is(AOp::CmpLe, size(x), within), w.either(stood, w.both(hit, w.either(shortOf, again_)))),
                 left = w.choose(at, zero, x);
  // (The first solution may be behind the level by as much, which the later ones have to know.)
  const uint32_t near = w.either(at, w.both(hit, w.is(AOp::CmpLe, size(x), w.mul(w.real(0.01), size(was)))));
  w.store(side, left), w.store(first, w.choose(near, zero, x)),
      w.store(hair, w.choose(near, w.mul(w.real(1.01), size(x)), zero));
  const uint32_t fire = w.both(fires_, hit);
  jump(w, fire);
  return fire;
}

// cross(x, dir, time_tol, expr_tol, enable)
uint32_t Operators::cross(Writer& w, const std::vector<uint32_t>& args) {
  if (m.core.mixed) {
    const uint32_t x = args[0], zero = w.real(0.0), yes = w.nb.constant(1.0, Type::Integer);
    uint32_t on = w.both(some_, moving_), ups = yes, downs = yes;
    if (args.size() > 4 && args[4] != kNone32) on = w.both(on, w.is(AOp::CmpNe, args[4], zero));
    if (args.size() > 1 && args[1] != kNone32) {
      const uint32_t any = w.is(AOp::CmpEq, args[1], zero);
      ups = w.either(any, w.is(AOp::CmpEq, args[1], w.real(1.0)));
      downs = w.either(any, w.is(AOp::CmpEq, args[1], w.real(-1.0)));
    }
    return mixedLevel(w, own("cross"), x, on, ups, downs, args, 2);
  }
  const uint32_t side = places.variable(own("cross"), 0.0), was = w.load(side), x = args[0], zero = w.real(0.0);
  uint32_t on = some_, up = w.is(AOp::CmpLt, was, zero), down = w.is(AOp::CmpGt, was, zero);
  if (args.size() > 4 && args[4] != kNone32) on = w.both(on, w.is(AOp::CmpNe, args[4], zero));
  if (args.size() > 1 && args[1] != kNone32) {  // another direction than -1, 0 and 1: never (LRM 5.10.3.1)
    const uint32_t any = w.is(AOp::CmpEq, args[1], zero);
    up = w.both(up, w.either(any, w.is(AOp::CmpEq, args[1], w.real(1.0))));
    down = w.both(down, w.either(any, w.is(AOp::CmpEq, args[1], w.real(-1.0))));
  }
  const uint32_t value = w.choose(w.both(on, up), x, w.choose(w.both(on, down), w.neg(x), w.real(-kNever)));
  const uint32_t comes = w.both(on, w.either(up, down)),
                 hit = w.both(w.both(moving_, comes), level(w, sites_++, args, 2, value));
  // On the level, or sent there and a little short of it: on no side, until a point is accepted elsewhere.
  w.store(side, w.choose(w.both(hit, w.no(w.is(AOp::CmpGt, value, zero))), zero, x));
  const uint32_t fire = w.both(fires_, hit);
  jump(w, fire);
  return fire;
}

// above(x, time_tol, expr_tol, enable)
uint32_t Operators::above(Writer& w, const std::vector<uint32_t>& args) {
  if (m.core.mixed) {
    const uint32_t x = args[0], yes = w.nb.constant(1.0, Type::Integer);
    const uint32_t enabled = args.size() > 3 && args[3] != kNone32 ? w.is(AOp::CmpNe, args[3], w.real(0.0)) : yes;
    const uint32_t at = w.both(w.both(w.no(some_), enabled), w.is(AOp::CmpGe, x, w.real(0.0)));
    return w.either(
        mixedLevel(w, own("above"), x, w.both(some_, enabled), yes, w.nb.constant(0.0, Type::Integer), args, 1), at);
  }
  const uint32_t side = places.variable(own("above"), 0.0), was = w.load(side), x = args[0], zero = w.real(0.0);
  uint32_t comes = w.both(some_, w.is(AOp::CmpLt, was, zero)), first = w.both(w.no(some_), w.is(AOp::CmpGe, x, zero));
  if (args.size() > 3 && args[3] != kNone32) {
    const uint32_t on = w.is(AOp::CmpNe, args[3], zero);
    comes = w.both(comes, on), first = w.both(first, on);
  }
  const uint32_t value = w.choose(comes, x, w.real(-kNever)), hit = w.both(comes, level(w, sites_++, args, 1, value));
  w.store(side, w.choose(w.both(hit, w.no(w.is(AOp::CmpGt, x, zero))), zero, x));
  const uint32_t fire = w.both(fires_, hit);
  jump(w, fire);
  return w.either(fire, first);
}

// last_crossing(x, dir): of the accepted points, and in `accept` of the step that ends there.
uint32_t Operators::lastCrossing(Writer& w, const std::vector<uint32_t>& args) {
  const std::string name = own("crossed");
  const uint32_t side = places.variable(name, 0.0), when = places.variable(name + "at", -1.0), was = w.load(side),
                 x = args[0], zero = w.real(0.0), old = w.load(when);
  uint32_t up = w.both(w.is(AOp::CmpLt, was, zero), w.is(AOp::CmpGe, x, zero)),
           down = w.both(w.is(AOp::CmpGt, was, zero), w.is(AOp::CmpLe, x, zero));
  if (args.size() > 1 && args[1] != kNone32) {
    const uint32_t any = w.is(AOp::CmpEq, args[1], zero);
    up = w.both(up, w.either(any, w.is(AOp::CmpEq, args[1], w.real(1.0))));
    down = w.both(down, w.either(any, w.is(AOp::CmpEq, args[1], w.real(-1.0))));
  }
  const uint32_t hit = w.both(w.both(fires_, moving_), w.either(up, down));
  const uint32_t from = since(w);
  const uint32_t at = w.add(from, w.mul(w.sub(now_, from), w.div(w.sub(zero, was), w.sub(x, was))));
  const uint32_t y = w.choose(hit, at, old);
  w.store(side, x), w.store(when, y);
  for (const uint32_t v : {side, when}) m.core.carried.push_back(v);
  jump(w, hit);
  return y;
}

// timer(start, period, time_tol, enable). `quiet`: nothing runs by it, it only asks for points.
uint32_t Operators::timer(Writer& w, const std::vector<uint32_t>& args, bool quiet) {
  const uint32_t start = args[0], zero = w.real(0.0);
  const bool repeats = args.size() > 1 && args[1] != kNone32;
  const uint32_t period = repeats ? args[1] : zero, again = w.is(AOp::CmpGt, period, zero);
  auto size = [&](uint32_t v) {
    return w.call(Builtin::Abs, v);
  };
  auto rounding = [&](uint32_t t) {
    return w.mul(w.real(1e-12), w.call(Builtin::Max, size(start), size(t)));
  };
  auto early = [&](uint32_t t) {
    return w.is(AOp::CmpLt, t, w.sub(start, rounding(t)));
  };
  auto upTo = [&](uint32_t t) {  // the events up to t
    uint32_t n = w.real(1.0);
    if (repeats)
      n = w.choose(again, w.add(w.call(Builtin::Floor, w.add(w.div(w.sub(t, start), period), w.real(1e-9))), n), n);
    return w.choose(early(t), zero, n);
  };
  const uint32_t passed = upTo(now_);
  uint32_t next = w.real(kNever);
  if (repeats) next = w.choose(again, w.add(start, w.mul(passed, period)), next);
  until(w, w.choose(early(now_), start, next));
  if (quiet) return w.nb.constant(0.0, Type::Integer);
  // Before the first accepted point there is no step to look back over: an event is at this very time.
  const uint32_t any = w.is(AOp::CmpGt, passed, zero);
  uint32_t last = start;
  if (repeats) last = w.choose(w.both(again, any), w.add(start, w.mul(w.sub(passed, w.real(1.0)), period)), start);
  uint32_t first = w.both(w.no(some_), w.both(any, w.is(AOp::CmpLe, size(w.sub(now_, last)), rounding(now_)))),
           hit = w.both(w.both(fires_, moving_), w.is(AOp::CmpGt, passed, upTo(before_)));
  if (args.size() > 3 && args[3] != kNone32) {
    const uint32_t on = w.is(AOp::CmpNe, args[3], zero);
    first = w.both(first, on), hit = w.both(hit, on);
  }
  jump(w, hit);
  return w.either(hit, first);
}

// What the simulator has written in `$analysis`; the entry `noise` is a noise analysis's.
uint32_t Operators::kind(Writer& w) {
  const uint32_t noise = w.asked(Builtin::Analysis, w.nb.constant(noise_, Type::String), Type::Integer);
  return w.choose(noise, w.real(VAMS_ANALYSIS_NOISE), w.field(places.field("$analysis", VAMS_ANALYSIS_DC)));
}

uint32_t Operators::analysis(Writer& w, const ir::Inst& call) {
  uint32_t is = w.nb.constant(0.0, Type::Integer), which = kNone32;
  for (const uint32_t cell : argCellsOf(m, call)) {
    const std::string name = constantText(m, cell).value_or("");
    const auto still = [&] {
      return w.asked(Builtin::Analysis, w.nb.constant(still_, Type::String), Type::Integer);
    };
    if (name == "static") {
      is = w.either(is, still());
      continue;
    }
    const vams_str text{name.data(), name.size()};
    for (uint8_t k = VAMS_ANALYSIS_STATIC; k <= VAMS_ANALYSIS_NOISE_OP; ++k) {
      vams_step at{};
      at.analysis = k;
      if (!vams_sys_analysis(&at, &text, 1)) continue;
      if (which == kNone32) which = kind(w);
      is = w.either(is, w.is(AOp::CmpEq, which, w.real(k)));
    }
    // The point that a transient starts from: the two say it together.
    if (name == "ic") is = w.either(is, w.both(still(), w.is(AOp::CmpEq, which, w.real(VAMS_ANALYSIS_TRAN))));
  }
  return is;
}

// ---- waveforms ---------------------------------------------------------------------------------

// slew(x, max_pos_rate, max_neg_rate)
uint32_t Operators::slew(Writer& w, const std::vector<uint32_t>& args) {
  const std::string name = own("slew");
  const uint32_t out = places.variable(name, 0.0), was = w.load(out), x = args[0], zero = w.real(0.0),
                 dt = w.sub(now_, since(w));
  const bool up = args.size() > 1 && args[1] != kNone32, down = args.size() > 2 && args[2] != kNone32;
  uint32_t y = x;
  // (a rate of 0, or an infinite one: no limit)
  auto bound = [&](uint32_t rate, bool above) {
    const uint32_t way = w.mul(dt, w.call(Builtin::Abs, rate)), edge = above ? w.add(was, way) : w.sub(was, way);
    const uint32_t finite =
        w.both(w.is(AOp::CmpNe, rate, zero), w.is(AOp::CmpLt, w.call(Builtin::Abs, rate), w.real(kNever)));
    y = w.choose(w.both(w.both(waves_, finite), w.is(above ? AOp::CmpGt : AOp::CmpLt, y, edge)), edge, y);
  };
  if (up) bound(args[1], true);
  if (down || up) bound(down ? args[2] : args[1], false);
  w.store(out, y);
  m.core.carried.push_back(out);
  return y;
}

// transition(x, td, rise, fall, time_tol): the input that was seen last, the value before the ramps, and the ramps (start, end, target) in
// the order of their starts; one that does not exist starts at no time.
uint32_t Operators::transition(Writer& w, const std::vector<uint32_t>& args) {
  const uint32_t zero = w.real(0.0), x = args[0], never = w.real(kNever);
  auto time = [&](size_t k, uint32_t otherwise) {
    return k < args.size() && args[k] != kNone32 ? w.call(Builtin::Max, zero, args[k]) : otherwise;
  };
  const uint32_t td = time(1, zero), rise = time(2, zero), fall = time(3, rise);
  double constant = 1.0;
  const uint32_t n = w.nb.isConst(td, &constant) && constant == 0.0 ? 1 : kRamps;
  const std::string name = own("ramp");
  const uint32_t input = places.variable(name + "in", 0.0), base = places.variable(name + "from", 0.0);
  for (const uint32_t v : {input, base}) m.core.carried.push_back(v);
  struct Ramp {
    uint32_t start, end, target;
  };
  std::vector<Ramp> held, ramps;  // the variables; their values
  for (uint32_t k = 0; k < n; ++k) {
    const std::string of = name + "_" + std::to_string(k);
    held.push_back(
        {places.variable(of + "s", kNever), places.variable(of + "e", kNever), places.variable(of + "v", 0.0)});
    for (const uint32_t v : {held[k].start, held[k].end, held[k].target}) m.core.carried.push_back(v);
    ramps.push_back({w.load(held[k].start), w.load(held[k].end), w.load(held[k].target)});
  }
  const uint32_t from = w.load(base);
  // The output at time t; `before`: per ramp what it was where the ramp starts.
  auto at = [&](const std::vector<Ramp>& of, uint32_t t, std::vector<uint32_t>* before = nullptr) {
    uint32_t y = from;
    for (const Ramp& r : of) {
      if (before) before->push_back(y);
      const uint32_t over = w.either(w.is(AOp::CmpGe, t, r.end), w.is(AOp::CmpLe, r.end, r.start)),
                     way = w.div(w.mul(w.sub(r.target, y), w.sub(t, r.start)), w.sub(r.end, r.start));
      y = w.choose(w.is(AOp::CmpGe, t, r.start), w.choose(over, r.target, w.add(y, way)), y);
    }
    return y;
  };
  for (const Ramp& r : ramps)
    for (const uint32_t corner : {r.start, r.end}) until(w, w.choose(w.is(AOp::CmpGt, corner, now_), corner, never));
  const uint32_t y = at(ramps, now_);

  // What `accept` leaves. A change of the input starts a ramp td later; those that would start after it are cancelled, and one that is
  // still running then is interrupted there: the new one goes on with the slope of LRM 4.5.8 (figures 4-7 to 4-12).
  const uint32_t changed = w.both(moving_, w.is(AOp::CmpNe, x, w.load(input))), t0 = w.add(now_, td);
  std::vector<Ramp> next(ramps);
  for (Ramp& r : next) {
    const uint32_t stays = w.is(AOp::CmpLt, r.start, t0);
    r = {w.choose(stays, r.start, never), w.choose(stays, r.end, never), w.choose(stays, r.target, zero)};
  }
  std::vector<uint32_t> before;
  const uint32_t vi = at(next, t0, &before), further = w.is(AOp::CmpGt, x, vi), below = w.is(AOp::CmpLt, x, vi);
  const uint32_t whole = w.choose(further, rise, fall);
  uint32_t duration = whole;
  for (uint32_t k = 0; k < n; ++k) {
    Ramp& r = next[k];
    const uint32_t cut = w.both(w.is(AOp::CmpLt, r.start, t0), w.is(AOp::CmpGt, r.end, t0));
    const uint32_t rising = w.is(AOp::CmpGt, r.target, before[k]),
                   onward = w.either(w.both(rising, further), w.both(w.no(rising), below)),
                   slope = w.div(w.sub(x, w.choose(onward, before[k], r.target)), whole),
                   left = w.call(Builtin::Max, zero, w.div(w.sub(x, vi), slope));
    const uint32_t steady =
        w.both(w.is(AOp::CmpGt, whole, zero),
               w.both(w.is(AOp::CmpNe, slope, zero), w.is(AOp::CmpLt, w.call(Builtin::Abs, slope), never)));
    duration = w.choose(cut, w.choose(steady, left, zero), duration);
    r.end = w.choose(cut, t0, r.end), r.target = w.choose(cut, vi, r.target);
  }
  // The new one behind those that stay. (More than there is room for: no waveform at all is better than a wrong one.)
  next.push_back({never, never, zero});
  uint32_t placed = w.no(changed);
  for (uint32_t k = 0; k <= n; ++k) {
    Ramp& r = next[k];
    const uint32_t here = w.both(w.no(placed), w.is(AOp::CmpEq, r.start, never));
    r = {w.choose(here, t0, r.start), w.choose(here, w.add(t0, duration), r.end), w.choose(here, x, r.target)};
    placed = w.either(placed, here);
  }
  // (Without a change they are as they were.)
  for (uint32_t k = 0; k < n; ++k)
    next[k] = {w.choose(changed, next[k].start, ramps[k].start), w.choose(changed, next[k].end, ramps[k].end),
               w.choose(changed, next[k].target, ramps[k].target)};
  // A ramp that is over is only the value the output goes on from.
  uint32_t level1 = from;
  for (uint32_t round = 0; round <= n; ++round) {
    const uint32_t over = w.is(AOp::CmpLe, next[0].end, now_);
    level1 = w.choose(over, next[0].target, level1);
    for (uint32_t k = 0; k <= n; ++k) {
      const Ramp behind = k < n ? next[k + 1] : Ramp{never, never, zero};
      next[k] = {w.choose(over, behind.start, next[k].start), w.choose(over, behind.end, next[k].end),
                 w.choose(over, behind.target, next[k].target)};
    }
  }
  if (n > 1) {
    const uint32_t fault = m.core.fault = places.variable("$fault", 0.0);
    w.store(fault, w.choose(w.both(w.both(fires_, some_), w.is(AOp::CmpLt, next[n].start, never)), w.real(1.0),
                            w.load(fault)));
  }
  // (Where time stands still the output is the input, and a run begins there.)
  w.store(input, x), w.store(base, w.choose(runs_, level1, x));
  for (uint32_t k = 0; k < n; ++k)
    w.store(held[k].start, w.choose(runs_, next[k].start, never)),
        w.store(held[k].end, w.choose(runs_, next[k].end, never)), w.store(held[k].target, next[k].target);
  jump(w, w.both(w.both(fires_, changed), w.is(AOp::CmpLe, t0, now_)));
  return w.choose(waves_, y, x);
}

// absdelay(x, td, maxdelay): the simulator has the waveform. `$delayed` and `$ahead` say what the input was, and how much of that is the
// present one.
uint32_t Operators::delay(Writer& w, const std::vector<uint32_t>& args) {
  const uint32_t site = static_cast<uint32_t>(m.core.delays.size()), zero = w.real(0.0);
  const uint32_t given = args.size() > 1 && args[1] != kNone32 ? w.call(Builtin::Max, zero, args[1]) : zero;
  const std::string name = own("delay");
  uint32_t td = given;
  if (args.size() > 2 && args[2] != kNone32) {  // as it was at the start of the analysis (LRM 4.5.14)
    const uint32_t most = places.variable(name, 0.0),
                   limit = w.choose(some_, w.load(most), w.call(Builtin::Max, zero, args[2]));
    w.store(most, limit);
    td = w.call(Builtin::Min, given, limit);
  } else if (!w.nb.isConst(given)) {
    const uint32_t first = places.variable(name, 0.0);
    td = w.choose(some_, w.load(first), given);
    w.store(first, td);
  }
  const uint32_t number = site;
  const uint32_t then = places.field("$delayed" + std::to_string(number), 0.0),
                 share = places.field("$ahead" + std::to_string(number), 1.0);
  w.store(places.watch(kCoreDelayed, number, 0.0), args[0]);
  w.store(places.watch(kCoreDelay, number, 0.0), td);
  const uint32_t y = w.add(w.field(then), w.mul(w.field(share), args[0]));
  m.core.delays.push_back({which_.nets ? firstNet_ + number : kNone32, then, share});
  if (!which_.nets) return y;
  w.nb.effect(AOp::ContribFlow, firstNet_ + number, kNone32, w.neg(y), w.origin);  // (the row has the unknown already)
  return w.op(AOp::Potential, firstNet_ + number);
}

// The product of (1 - r X) over the (re, im) pairs, X = 1/z: ascending powers of X.
static std::vector<uint32_t> fromRoots(Writer& w, const std::vector<uint32_t>& pairs) {
  struct Complex {
    uint32_t re, im;
  };
  const uint32_t zero = w.real(0.0);
  std::vector<Complex> p{{w.real(1.0), zero}};
  for (size_t k = 0; k + 1 < pairs.size(); k += 2) {
    std::vector<Complex> q(p);
    q.push_back({zero, zero});
    for (size_t i = 0; i < p.size(); ++i) {
      const uint32_t re = w.sub(w.mul(p[i].re, pairs[k]), w.mul(p[i].im, pairs[k + 1])),
                     im = w.add(w.mul(p[i].re, pairs[k + 1]), w.mul(p[i].im, pairs[k]));
      q[i + 1] = {w.sub(q[i + 1].re, re), w.sub(q[i + 1].im, im)};
    }
    p.swap(q);
  }
  std::vector<uint32_t> out;
  for (const Complex& c : p) out.push_back(c.re);  // conjugate pairs: the imaginary parts cancel
  return out;
}

// zi_*(x, n.., d.., T, tau, t0 [, level]): samples of x at t0 + k T, and the output held, or on a ramp of tau, between them. A sample is taken
// where a step ends at its time (or a little short of it), and its output is there at once. State: the next sample's number, the ramp, the
// samples before.
uint32_t Operators::zi(Writer& w, const ir::Inst& call, const std::vector<uint32_t>& args) {
  const Coefficients c = *coefficientsOf(call);
  const Builtin b = static_cast<Builtin>(call.a);
  const uint32_t zero = w.real(0.0), one = w.real(1.0), never = w.real(kNever), x = args[0];
  std::vector<uint32_t> num(args.begin() + static_cast<ptrdiff_t>(c.first),
                            args.begin() + static_cast<ptrdiff_t>(c.first + c.firsts)),
      den(args.begin() + static_cast<ptrdiff_t>(c.second), args.begin() + static_cast<ptrdiff_t>(c.second + c.seconds));
  if (b == Builtin::ZiZp || b == Builtin::ZiZd) num = fromRoots(w, num);
  if (b == Builtin::ZiZp || b == Builtin::ZiNp) den = fromRoots(w, den);
  if (num.empty()) num = {zero};
  auto given = [&](size_t k, uint32_t otherwise) {
    return c.rest + k < args.size() && args[c.rest + k] != kNone32 ? args[c.rest + k] : otherwise;
  };
  const uint32_t period = given(0, zero), tau = given(1, zero), t0 = given(2, zero), level = given(3, kNone32);
  const uint32_t valid = w.both(w.is(AOp::CmpGt, period, zero), w.is(AOp::CmpNe, den[0], zero)),
                 eps = w.mul(w.real(1e-9), period), reached = w.add(now_, eps);

  // Time stands still: H at z = 1, after the factors (1 - X) that both have. With a pole left there, x = 0 and any level.
  auto atOne = [&](const std::vector<uint32_t>& p, uint32_t& none) {
    uint32_t sum = zero, size = zero;
    for (const uint32_t v : p) sum = w.add(sum, v), size = w.add(size, w.call(Builtin::Abs, v));
    none =
        w.is(AOp::CmpLe, w.call(Builtin::Abs, sum), w.mul(w.real(16 * std::numeric_limits<double>::epsilon()), size));
    return sum;
  };
  std::vector<uint32_t> n1(num), d1(den);
  uint32_t noneN = zero, noneD = zero, atN = atOne(n1, noneN), atD = atOne(d1, noneD);
  for (size_t round = 1; round < num.size() && round < den.size(); ++round) {
    const uint32_t common = w.both(noneN, noneD);
    for (std::vector<uint32_t>* p : {&n1, &d1}) {
      uint32_t sum = zero;
      for (size_t k = 0; k < p->size(); ++k) {
        sum = w.add(sum, (*p)[k]);
        (*p)[k] = w.choose(common, k + 1 < p->size() ? sum : zero, (*p)[k]);
      }
    }
    atN = atOne(n1, noneN), atD = atOne(d1, noneD);
  }
  const uint32_t flat = w.is(AOp::CmpEq, atD, zero);
  const uint32_t pole = w.both(w.no(noneN), level != kNone32 ? w.either(flat, noneD) : flat);
  const uint32_t plain = w.mul(w.choose(flat, zero, w.div(atN, w.choose(flat, one, atD))), x),
                 steady = w.choose(pole, level != kNone32 ? w.add(level, x) : w.real(std::nan("")), plain),
                 stands = level != kNone32 ? w.choose(pole, level, plain) : steady;

  m.core.sampled = true;
  const std::string name = own("zi");
  const uint32_t nextAt = places.variable(name + "next", 0.0), fromAt = places.variable(name + "from", 0.0),
                 toAt = places.variable(name + "to", 0.0), startAt = places.variable(name + "start", -1.0);
  std::vector<uint32_t> inAt, outAt;
  for (size_t k = 1; k < num.size(); ++k) inAt.push_back(places.variable(name + "x" + std::to_string(k), 0.0));
  for (size_t k = 1; k < den.size(); ++k) outAt.push_back(places.variable(name + "y" + std::to_string(k), 0.0));
  const uint32_t next = w.load(nextAt), from = w.load(fromAt), to = w.load(toAt), start = w.load(startAt);
  auto output = [&](uint32_t t, uint32_t f, uint32_t g, uint32_t s) {
    const uint32_t under =
        w.both(w.is(AOp::CmpGt, tau, zero), w.both(w.is(AOp::CmpGe, s, zero), w.is(AOp::CmpLt, t, w.add(s, tau))));
    const uint32_t way = w.div(w.mul(w.sub(g, f), w.call(Builtin::Max, zero, w.sub(t, s))), w.choose(under, tau, one));
    return w.choose(under, w.add(f, way), g);
  };
  const uint32_t at = w.add(t0, w.mul(next, period)), due = w.is(AOp::CmpLe, at, reached);
  uint32_t sample = w.mul(num[0], x);
  for (size_t k = 1; k < num.size(); ++k) sample = w.add(sample, w.mul(num[k], w.load(inAt[k - 1])));
  for (size_t k = 1; k < den.size(); ++k) sample = w.sub(sample, w.mul(den[k], w.load(outAt[k - 1])));
  sample = w.div(sample, den[0]);
  const uint32_t from1 = w.choose(due, output(at, from, to, start), from), to1 = w.choose(due, sample, to),
                 start1 = w.choose(due, at, start), next1 = w.choose(due, w.add(next, one), next);
  const uint32_t y = w.choose(runs_, output(now_, from1, to1, start1), steady);

  const uint32_t first =
      w.choose(w.is(AOp::CmpGe, reached, t0),
               w.add(w.call(Builtin::Floor, w.div(w.sub(reached, t0), w.choose(valid, period, one))), one), zero);
  const uint32_t number = w.choose(runs_, next1, first), then = w.add(t0, w.mul(number, period)),
                 end = w.add(start1, tau),
                 ramp = w.both(w.both(runs_, w.is(AOp::CmpGt, tau, zero)),
                               w.both(w.is(AOp::CmpGe, start1, zero), w.is(AOp::CmpGt, end, reached)));
  until(w, w.choose(w.both(valid, w.is(AOp::CmpGt, then, reached)), then, never));
  until(w, w.choose(w.both(valid, ramp), end, never));
  // A step over more than one sample: the samples between were never seen.
  const uint32_t fault = m.core.fault = places.variable("$fault", 0.0);
  w.store(fault,
          w.choose(w.both(w.both(w.both(fires_, runs_), valid), w.is(AOp::CmpLe, then, reached)), one, w.load(fault)));
  auto shift = [&](const std::vector<uint32_t>& line, uint32_t now, uint32_t still) {
    for (size_t k = line.size(); k-- > 0;)
      w.store(line[k], w.choose(runs_, w.choose(due, k ? w.load(line[k - 1]) : now, w.load(line[k])), still));
  };
  shift(inAt, x, x), shift(outAt, sample, stands);
  w.store(nextAt, number), w.store(fromAt, w.choose(runs_, from1, stands)), w.store(toAt, w.choose(runs_, to1, stands)),
      w.store(startAt, w.choose(runs_, start1, w.real(-1.0)));
  jump(w, w.both(w.both(fires_, runs_), w.both(valid, due)));
  return w.choose(valid, y, zero);
}

uint32_t Operators::write(Writer& w, What what, const ir::Inst& call, const std::vector<uint32_t>& args) {
  switch (what) {
    case What::Cross: return cross(w, args);
    case What::Above: return above(w, args);
    case What::LastCrossing: return lastCrossing(w, args);
    case What::Timer: return timer(w, args, false);
    case What::QuietTimer: return timer(w, args, true);
    case What::Transition: return transition(w, args);
    case What::Slew: return slew(w, args);
    case What::Delay: return delay(w, args);
    case What::Zi: return zi(w, call, args);
    case What::First: return call.b == kNone32 ? w.no(some_) : w.both(w.no(some_), analysis(w, call));
    case What::Analysis: return analysis(w, call);
    case What::Last: {
      uint32_t is = w.both(fires_, w.is(AOp::CmpNe, w.field(places.field("$final", 0.0)), w.real(0.0)));
      if (call.b != kNone32) is = w.both(is, analysis(w, call));
      jump(w, is);
      return is;
    }
    case What::Longest: {
      const uint32_t longest = places.watch(kCoreLongest, 255, kNever), v = args.empty() ? w.real(kNever) : args[0];
      atMost(w, longest, w.choose(w.is(AOp::CmpGt, v, w.real(0.0)), v, w.real(kNever)));
      return w.nb.zero();
    }
    case What::Table:
    case What::None: break;
  }
  return kNone32;
}

bool Operators::run() {
  const uint32_t n = static_cast<uint32_t>(m.body.insts.size());
  std::vector<What> what(n, What::None);
  bool any = false, timed = false, remembers = false, waves = false;
  for (uint32_t i = 0; i < n; ++i) {
    what[i] = whatOf(i);
    any = any || what[i] != What::None;
    waves = waves || what[i] == What::Transition || what[i] == What::Slew;
    const bool byTime =
        what[i] != What::None && what[i] != What::Longest && what[i] != What::Table && what[i] != What::Analysis;
    timed = timed || byTime, remembers = remembers || (byTime && what[i] != What::QuietTimer);
  }
  if (!any) return false;
  if (m.strings.empty()) m.strings.emplace_back();  // (a rebuild keeps the table: the text must be in it already)
  auto textOf = [&](std::string_view s) {
    const size_t k = static_cast<size_t>(std::ranges::find(m.strings, s) - m.strings.begin());
    if (k == m.strings.size()) m.strings.emplace_back(s);
    return static_cast<double>(k);
  };
  const double fires = textOf(kFiresField), still = textOf(kStaticField);
  still_ = still, noise_ = textOf("noise");
  firstNet_ = static_cast<uint32_t>(m.nets.size());
  const std::vector<uint8_t> unknownCell = unknownCells(m);
  const uint32_t added = which_.nets ? static_cast<uint32_t>(std::ranges::count(what, What::Delay)) : 0;
  for (uint32_t k = 0; k < added; ++k) m.nets.push_back(places.intern("absdelay" + std::to_string(k)));
  for (AmirModule& s : m.setup) s.nets = m.nets;
  const size_t variables = m.memory.size();
  const uint32_t last = remembers ? places.variable("$last", -kNever) : kNone32;
  const uint32_t solved = m.core.mixed && remembers && which_.others ? places.variable("$solved", -kNever) : kNone32;
  if (solved != kNone32) m.core.carried.push_back(solved);
  const bool ours = m.memory.size() != variables;  // (else the first of the two runs over a module has its store)
  auto after = [&](AmirBuilder& nb, const AmirModule&, uint32_t i, uint32_t, const uint32_t*) {
    if (i != 0) return;
    Writer w{nb, 0};
    for (uint32_t k = 0; k < added; ++k)  // (the row of a call that is not reached: V = 0)
      nb.effect(AOp::ContribFlow, firstNet_ + k, kNone32, w.op(AOp::Potential, firstNet_ + k));
    if (timed) now_ = w.op(AOp::SysQuery, static_cast<uint32_t>(Builtin::Abstime));
    if (!remembers) return;
    before_ = w.load(last);
    some_ = w.is(AOp::CmpGt, before_, w.real(-kNever));
    if (!which_.others) return void(ours ? w.store(last, now_) : void());
    runs_ = w.both(some_, w.no(w.asked(Builtin::Analysis, nb.constant(still, Type::String), Type::Integer)));
    moving_ = w.both(runs_, w.is(AOp::CmpGt, now_, before_));
    if (waves) {
      const uint32_t which = kind(w);
      waves_ = w.both(runs_, w.no(w.either(w.is(AOp::CmpEq, which, w.real(VAMS_ANALYSIS_AC)),
                                           w.is(AOp::CmpEq, which, w.real(VAMS_ANALYSIS_NOISE)))));
    }
    fires_ = w.asked(Builtin::Analysis, nb.constant(fires, Type::String), Type::Integer);
    if (m.core.mixed) again_ = w.is(AOp::CmpEq, w.load(solved), now_), w.store(solved, now_);
    w.store(last, now_);
  };
  uint32_t noises = 0;
  std::vector<uint32_t> now(n, kNone32);  // per old instruction: its number in the new body
  auto tell = [&](AmirBuilder& nb, const AmirModule& was, uint32_t i, uint32_t id, const uint32_t* remap) {
    now[i] = id;
    after(nb, was, i, id, remap);
  };
  auto replace = [&](AmirBuilder& nb, const AmirModule& was, uint32_t i, uint32_t, uint32_t b, uint32_t c) -> uint32_t {
    if (isCall(was.body.insts[i], AOp::CallN, Builtin::WhiteNoise) ||
        isCall(was.body.insts[i], AOp::CallN, Builtin::FlickerNoise))
      ++noises;
    if (added && unknownCell[i]) return shifted(nb, was, i, b, c, firstNet_, added);
    if (what[i] == What::None) return kNone32;
    Writer w{nb, was.body.origin[i]};
    if (what[i] == What::Table) {
      const Knots k = *knotsOf(was.body.insts[i]);
      const uint32_t count = static_cast<uint32_t>(std::max(k.values.size(), k.numbers.size()));
      const std::string name = own("knot");
      AmirModule::Core::Table table{noises++, static_cast<Builtin>(was.body.insts[i].a) == Builtin::NoiseTableLog, 0,
                                    count};
      for (uint32_t v = 0; v < count; ++v) {
        const uint32_t variable = places.variable(name + "_" + std::to_string(v), 0.0, false);
        if (v == 0) table.first = variable;
        uint32_t knot = k.values.empty() ? w.real(k.numbers[v]) : now[k.values[v]];
        if (nb.inst(knot).type == Type::Integer) knot = w.op(AOp::IntToReal, knot);
        w.store(variable, knot);
      }
      m.core.tables.push_back(table);
      const uint32_t label = nb.inst(b).a, last1 = w.op(AOp::Arg, label, kNone32, argclass::kLiteral, Type::String),
                     list = w.op(AOp::Arg, w.real(1.0), last1),
                     id = nb.effect(AOp::CallN, static_cast<uint32_t>(Builtin::WhiteNoise), list, kNone32, w.origin);
      nb.inst(id).type = was.body.insts[i].type;
      return id;
    }
    std::vector<uint32_t> args;  // numbers, kNone32 for one that is not there or is a text
    for (uint32_t cell = b; cell != kNone32; cell = nb.inst(cell).b) {
      const ir::Inst arg = nb.inst(cell);
      const bool none = arg.a == kNone32 || arg.type == Type::String || (arg.c != kNone32 && (arg.c & argclass::kNull));
      args.push_back(none ? kNone32 : nb.inst(arg.a).type == Type::Integer ? w.op(AOp::IntToReal, arg.a) : arg.a);
    }
    uint32_t y = write(w, what[i], was.body.insts[i], args);
    const Type type = was.body.insts[i].type;
    if (type == Type::Real && nb.inst(y).type == Type::Integer) y = w.op(AOp::IntToReal, y);
    return y;
  };
  rebuildAmir(m, tell, replace, FpModel::Exact, size_t(n) + 64);
  // Where a statement is not reached its place in the watch has nothing to say, and nothing has jumped.
  auto standards = [&](AmirBuilder& nb, const AmirModule&, uint32_t i, uint32_t, const uint32_t*) {
    if (i != 0) return;
    Writer w{nb, 0};
    for (const AmirModule::Core::Watch& k : m.core.watches) w.store(k.memory, w.real(k.standard));
    if (m.core.jumped != kNone32) w.store(m.core.jumped, w.real(0.0));
  };
  if (which_.others && (!m.core.watches.empty() || m.core.jumped != kNone32)) rebuildAmir(m, standards, kNoReplacement);
  return true;
}

}  // namespace

bool coreOperators(AmirModule& m, const std::function<Symbol(std::string_view)>& intern, const CoreOperators& which) {
  return Operators(m, intern, which).run();
}

void coreGiven(AmirModule& m, const std::vector<CoreGiven>& cells) {
  for (const CoreGiven& g : cells) {
    m.core.given.emplace_back(m.memory[g.variable].first + g.element,
                              kCoreFields + static_cast<uint32_t>(m.core.fields.size()));
    m.core.fields.push_back({g.name, g.standard});
  }
  const size_t first = m.core.given.size() - cells.size();
  auto after = [&](AmirBuilder& nb, const AmirModule&, uint32_t i, uint32_t, const uint32_t*) {
    if (i != 0) return;
    Writer w{nb, 0};
    for (size_t k = 0; k < cells.size(); ++k) {
      const AmirModule::MemoryVar& v = m.memory[cells[k].variable];
      uint32_t value = w.field(m.core.given[first + k].second);
      if (v.type == Type::Integer) value = nb.value(AOp::RealToInt, Type::Integer, value);
      nb.effect(AOp::Store, cells[k].variable, v.count > 1 ? nb.constant(cells[k].element, Type::Integer) : kNone32,
                value, 0);
    }
  };
  if (!cells.empty()) rebuildAmir(m, after, kNoReplacement);
}

}  // namespace vams
