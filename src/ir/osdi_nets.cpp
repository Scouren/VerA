// What an interface with a resistive and a reactive Jacobian and independent noise sources (OSDI)
// cannot take as it is gets a net of its own:
//
// Correlated noise. Every entry of the noise table is a generator of its own between two nodes, so a
// noise call that reaches several branches (`I(a) <+ n; I(b) <+ c * n;`, LRM 4.6.4.4) would lose the
// correlation. I(N) <+ V(N) - n, and what read the call reads V(N). In the large signal V(N) is 0, as
// the call is.
//
// idt(x, ic) (LRM 4.5.4). Its small-signal transfer 1 / (j w) is neither a conductance nor a
// capacitance, and the simulator integrates better than the operator's own state could.
// I(N) <+ ddt(V(N)) - x; in a static analysis with an initial condition V(N) - ic instead.
//
// laplace_*(x, ...) (LRM 4.5.11): H(s) = N(s) / D(s), an ordinary system of linear equations in nets. With
// z_0 the input filtered by 1 / D and z_k = t^k (d/dt)^k z_0:
//   z_(k+1) = t ddt(z_k),   sum of d_k z_k = x,   the result: sum of n_k z_k
// d_k and n_k are the coefficients divided by t^k and by the first one of D that is not 0. t, from the card
// like them, is the geometric mean of the poles' time constants: every net is of the size of the input. Nothing is divided
// by the last coefficient, so a numerator of higher degree and a coefficient that is 0 on some card are no
// special cases. A strictly proper filter does without the last net: ddt(z_(M-1)) stands in the sum. Right in
// every analysis, exact in ac; in a transient the simulator integrates it, with its own step control. Only for
// coefficients the card decides: others are those of the first point of the analysis (LRM 4.5.14), which a
// set of equations cannot hold. As the operator in runtime/vams_sim.h has it, common factors s cancel, and a
// static analysis of a filter with a pole at 0 has z_0 = 0.
//
// absdelay(x, td): only if asked for (--osdi-absdelay=pade), as the all-pass of order n that agrees with
// e^(-s td) in 2n derivatives: a filter as above.
#include <algorithm>
#include <map>
#include <optional>

#include "amir_rebuild.h"

namespace vams {

namespace {
// A call of ddx left in the module names its unknown by number: a branch flow's follows the nets. The
// cells that hold such a number, and the cell with `added` nets more.
std::vector<uint8_t> unknownCells(const AmirModule& m) {
  const std::vector<ir::Inst>& insts = m.body.insts;
  const uint32_t n = static_cast<uint32_t>(insts.size());
  std::vector<uint8_t> is(n, 0);
  for (const ir::Inst& in : insts)
    if (static_cast<AOp>(in.op) == AOp::CallOp && static_cast<Builtin>(in.a) == Builtin::Ddx && in.b < n &&
        insts[in.b].b < n)
      is[insts[in.b].b] = 1;
  return is;
}
uint32_t shifted(AmirBuilder& nb, const AmirModule& old, uint32_t i, uint32_t b, uint32_t c, uint32_t first,
                 uint32_t added) {
  const ir::Inst& cell = old.body.insts[i];
  if (cell.a >= old.body.insts.size()) return kNone32;
  const ir::Inst& number = old.body.insts[cell.a];
  if (static_cast<AOp>(number.op) != AOp::Const || old.consts[number.a] < first) return kNone32;
  return nb.value(AOp::Arg, cell.type, nb.constant(old.consts[number.a] + added, number.type), b, c,
                  old.body.origin[i]);
}

uint32_t idtNets(AmirModule& m, const std::function<Symbol(std::string_view)>& intern) {
  const std::vector<ir::Inst>& insts = m.body.insts;
  const uint32_t n = static_cast<uint32_t>(insts.size()), first = static_cast<uint32_t>(m.nets.size());
  std::vector<uint32_t> netOf(n, kNone32), state;
  for (uint32_t i = 0; i < n; ++i) {
    if (static_cast<AOp>(insts[i].op) != AOp::CallOp || static_cast<Builtin>(insts[i].a) != Builtin::Idt ||
        insts[i].b >= n)
      continue;
    netOf[i] = static_cast<uint32_t>(m.nets.size());
    m.nets.push_back(intern("idt" + std::to_string(state.size())));
    state.push_back(m.numStates++);
  }
  const uint32_t added = static_cast<uint32_t>(state.size());
  if (added == 0) return 0;
  if (m.strings.empty()) m.strings.emplace_back();  // (a rebuild keeps the table: the text must be in it already)
  size_t text = std::ranges::find(m.strings, "static") - m.strings.begin();
  if (text == m.strings.size()) m.strings.emplace_back("static");
  const std::vector<uint8_t> unknownCell = unknownCells(m);
  auto after = [&](AmirBuilder& nb, const AmirModule&, uint32_t i, uint32_t, const uint32_t*) {
    if (i != 0) return;  // a call that is not reached: the row is V(N) = 0
    for (uint32_t net = first; net < first + added; ++net)
      nb.effect(AOp::ContribFlow, net, kNone32, nb.value(AOp::Potential, Type::Real, net, kNone32));
  };
  auto replace = [&](AmirBuilder& nb, const AmirModule& old, uint32_t i, uint32_t, uint32_t b, uint32_t c) -> uint32_t {
    if (unknownCell[i]) return shifted(nb, old, i, b, c, first, added);
    if (netOf[i] == kNone32) return kNone32;
    const uint32_t net = netOf[i], origin = old.body.origin[i];
    auto value = [&](AOp op, uint32_t x, uint32_t y = kNone32, uint32_t z = kNone32, Type type = Type::Real) {
      return nb.value(op, type, x, y, z, origin);
    };
    uint32_t arg[3] = {kNone32, kNone32, kNone32};  // the operand, the initial condition, the reset
    Type types[3] = {Type::Real, Type::Real, Type::Real};
    uint32_t cell = b;
    for (uint32_t k = 0; k < 3 && cell != kNone32; ++k, cell = nb.inst(cell).b) {
      arg[k] = nb.inst(cell).a;
      if (arg[k] != kNone32) types[k] = nb.inst(arg[k]).type;
    }
    const uint32_t v = value(AOp::Potential, net);
    uint32_t rate = value(AOp::Neg, arg[0]);
    if (arg[1] != kNone32) {
      const uint32_t name = nb.constant(static_cast<double>(text), Type::String),
                     list = value(AOp::Arg, name, kNone32, argclass::kLiteral, Type::String);
      uint32_t held = nb.effect(AOp::CallN, static_cast<uint32_t>(Builtin::Analysis), list, kNone32, origin);
      nb.inst(held).type = Type::Integer;
      if (arg[2] != kNone32)
        held = value(AOp::LogOr, held, value(AOp::CmpNe, arg[2], nb.constant(0.0, types[2]), kNone32, Type::Integer),
                     kNone32, Type::Integer);
      rate = value(AOp::Select, held, value(AOp::Sub, v, arg[1]), rate);
    }
    nb.effect(AOp::ContribFlow, net, kNone32, value(AOp::Neg, v), origin);
    nb.effect(AOp::ContribFlow, net, kNone32, value(AOp::Ddt, v, state[net - first]), origin);
    nb.effect(AOp::ContribFlow, net, kNone32, rate, origin);
    return v;
  };
  rebuildAmir(m, after, replace, FpModel::Exact, size_t(n) + 16 * added);
  return added;
}

// What the card alone decides, without a look at branches or variables in memory.
struct FromCard {
  const AmirModule& m;
  std::vector<int8_t> memo = std::vector<int8_t>(m.body.insts.size(), -1);
  bool operator()(uint32_t i) {
    if (i >= memo.size()) return false;
    if (memo[i] >= 0) return memo[i] != 0;
    memo[i] = 0;
    const ir::Inst& in = m.body.insts[i];
    const uint32_t traits = kAmirTraits[in.op];
    const AOp op = static_cast<AOp>(in.op);
    bool ok = op == AOp::Const || op == AOp::Param;
    if (op == AOp::SysQuery)
      ok = static_cast<Builtin>(in.a) == Builtin::Temperature || static_cast<Builtin>(in.a) == Builtin::Vt;
    else if (op == AOp::CallN) {
      ok = isPureMath(static_cast<Builtin>(in.a)) || static_cast<Builtin>(in.a) == Builtin::ParamGiven;
      for (uint32_t c = in.b; c != kNone32 && ok; c = m.body.insts[c].b)
        ok = m.body.insts[c].a == kNone32 || (*this)(m.body.insts[c].a);
    } else if (!ok && op != AOp::Phi && op != AOp::Potential && !(traits & (ir::kRoot | ir::kLeaf))) {
      ok = (!(traits & ir::kRefA) || in.a == kNone32 || (*this)(in.a)) &&
           (!(traits & ir::kRefB) || in.b == kNone32 || (*this)(in.b)) &&
           (!(traits & ir::kRefC) || in.c == kNone32 || (*this)(in.c));
    }
    memo[i] = ok;
    return ok;
  }
};

// A filter call: which cells of its argument list hold the vectors, and how many nets it takes.
struct Filter {
  bool firstRoots = false, secondRoots = false;
  std::vector<uint32_t> first, second;  // instructions of the old body
  uint32_t input = kNone32, delay = kNone32;
  uint32_t numDegree = 0, denDegree = 0;
  uint32_t top() const { return std::max(numDegree, denDegree); }
  uint32_t nets() const { return top() == 0 ? 0 : numDegree < denDegree ? top() : top() + 1; }
};
constexpr uint32_t kMostFilterNets = 64;
std::vector<uint32_t> argumentsOf(const AmirModule& m, const ir::Inst& call) {
  std::vector<uint32_t> out;
  for (uint32_t c = call.b; c < m.body.insts.size(); c = m.body.insts[c].b) out.push_back(m.body.insts[c].a);
  return out;
}
bool isLaplace(const ir::Inst& in) {
  if (static_cast<AOp>(in.op) != AOp::CallOp) return false;
  const Builtin b = static_cast<Builtin>(in.a);
  return b == Builtin::LaplaceZp || b == Builtin::LaplaceZd || b == Builtin::LaplaceNp || b == Builtin::LaplaceNd;
}
std::optional<Filter> filterOf(const AmirModule& m, const ir::Inst& call, FromCard& fromCard, uint32_t padeOrder) {
  const std::vector<uint32_t> args = argumentsOf(m, call);
  if (args.empty() || args[0] == kNone32) return std::nullopt;
  Filter f;
  f.input = args[0];
  if (static_cast<AOp>(call.op) == AOp::CallOp && static_cast<Builtin>(call.a) == Builtin::Absdelay) {
    if (padeOrder == 0 || args.size() < 2 || !fromCard(args[1])) return std::nullopt;
    f.delay = args[1];
    f.numDegree = f.denDegree = padeOrder;
    return f;
  }
  if (!isLaplace(call)) return std::nullopt;
  const Builtin b = static_cast<Builtin>(call.a);
  f.firstRoots = b == Builtin::LaplaceZp || b == Builtin::LaplaceZd;
  f.secondRoots = b == Builtin::LaplaceZp || b == Builtin::LaplaceNp;
  size_t at = 1;
  for (std::vector<uint32_t>* v : {&f.first, &f.second}) {
    if (at >= args.size() || args[at] >= m.body.insts.size()) return std::nullopt;
    uint32_t counted = args[at++];
    if (static_cast<AOp>(m.body.insts[counted].op) == AOp::IntToReal)
      counted = m.body.insts[counted].a;  // (before the passes)
    const ir::Inst& length = m.body.insts[counted];
    if (static_cast<AOp>(length.op) != AOp::Const) return std::nullopt;
    const size_t n = static_cast<size_t>(m.consts[length.a]);
    if (at + n > args.size()) return std::nullopt;
    for (size_t k = 0; k < n; ++k, ++at) {
      if (!fromCard(args[at])) return std::nullopt;
      v->push_back(args[at]);
    }
  }
  if ((f.firstRoots && f.first.size() % 2) || (f.secondRoots && f.second.size() % 2) ||
      (!f.secondRoots && f.second.empty()))
    return std::nullopt;
  f.numDegree = static_cast<uint32_t>(f.firstRoots ? f.first.size() / 2 : f.first.empty() ? 0 : f.first.size() - 1);
  f.denDegree = static_cast<uint32_t>(f.secondRoots ? f.second.size() / 2 : f.second.size() - 1);
  if (f.nets() > kMostFilterNets) return std::nullopt;
  return f;
}

// The equations of a filter, written at its call.
struct FilterWriter {
  AmirBuilder& nb;
  uint32_t origin;
  uint32_t value(AOp op, uint32_t x, uint32_t y = kNone32, uint32_t z = kNone32, Type type = Type::Real) {
    return nb.value(op, type, x, y, z, origin);
  }
  uint32_t real(double v) { return nb.constant(v); }
  uint32_t mul(uint32_t a, uint32_t b) { return value(AOp::Mul, a, b); }
  uint32_t nonZero(uint32_t a) { return value(AOp::CmpNe, a, real(0.0), kNone32, Type::Integer); }
  uint32_t both(uint32_t a, uint32_t b) { return value(AOp::LogAnd, a, b, kNone32, Type::Integer); }
  uint32_t choose(uint32_t c, uint32_t a, uint32_t b) { return value(AOp::Select, c, a, b); }

  // The product of (1 - s / r), or s for r = 0, over the (re, im) pairs: ascending powers of s.
  std::vector<uint32_t> fromRoots(const std::vector<uint32_t>& pairs) {
    struct Complex {
      uint32_t re, im;
    };
    std::vector<Complex> p{{real(1.0), real(0.0)}};
    for (size_t k = 0; k + 1 < pairs.size(); k += 2) {
      const uint32_t re = pairs[k], im = pairs[k + 1], size = value(AOp::Add, mul(re, re), mul(im, im)),
                     away = nonZero(size);
      const uint32_t f0 = choose(away, real(1.0), real(0.0));
      const Complex f1{choose(away, value(AOp::Neg, value(AOp::Div, re, size)), real(1.0)),
                       choose(away, value(AOp::Div, im, size), real(0.0))};
      std::vector<Complex> q(p.size() + 1, {real(0.0), real(0.0)});
      for (size_t i = 0; i < p.size(); ++i) {
        q[i] = {value(AOp::Add, q[i].re, mul(p[i].re, f0)), value(AOp::Add, q[i].im, mul(p[i].im, f0))};
        q[i + 1] = {value(AOp::Sub, mul(p[i].re, f1.re), mul(p[i].im, f1.im)),
                    value(AOp::Add, mul(p[i].re, f1.im), mul(p[i].im, f1.re))};
      }
      p.swap(q);
    }
    std::vector<uint32_t> out;
    for (const Complex& c : p) out.push_back(c.re);  // conjugate pairs: the imaginary parts cancel
    return out;
  }
  // num, den: ascending powers of s. net: the first of the filter's; state: its first ddt.
  uint32_t write(std::vector<uint32_t> num, std::vector<uint32_t> den, uint32_t x, uint32_t net, uint32_t state,
                 uint32_t staticName) {
    const size_t n = num.size() - 1, d = den.size() - 1, top = std::max(n, d);
    for (size_t round = 0; round < std::min(n, d); ++round) {  // common factors s
      const uint32_t none = both(value(AOp::LogNot, nonZero(num[0]), kNone32, kNone32, Type::Integer),
                                 value(AOp::LogNot, nonZero(den[0]), kNone32, kNone32, Type::Integer));
      for (std::vector<uint32_t>* v : {&num, &den})
        for (size_t k = 0; k < v->size(); ++k)
          (*v)[k] = choose(none, k + 1 < v->size() ? (*v)[k + 1] : real(0.0), (*v)[k]);
    }
    if (top == 0) return mul(x, value(AOp::Div, num[0], den[0]));
    // t from the outermost coefficients that are there, the unit of the sum from the lowest one: the last choice stands.
    const std::vector<uint32_t>& of = d ? den : num;
    uint32_t t = real(1.0);
    for (size_t high = 1; high < of.size(); ++high)
      for (size_t low = high; low-- > 0;) {
        const uint32_t size = nb.value(AOp::Call, Type::Real, static_cast<uint32_t>(Builtin::Abs),
                                       value(AOp::Div, of[high], of[low]), kNone32, origin);
        t = choose(both(nonZero(of[low]), nonZero(of[high])),
                   value(AOp::Pow, size, real(1.0 / static_cast<double>(high - low))), t);
      }
    std::vector<uint32_t> power{real(1.0)};
    for (size_t k = 1; k <= top; ++k) power.push_back(mul(power.back(), t));
    uint32_t unit = real(1.0);
    for (size_t k = den.size(); k-- > 0;) unit = choose(nonZero(den[k]), value(AOp::Div, den[k], power[k]), unit);
    auto scaled = [&](uint32_t c, size_t k) {
      return value(AOp::Div, c, mul(power[k], unit));
    };
    const bool last = n < d;  // the highest derivative stands in the sum itself
    std::vector<uint32_t> z, rate;
    for (size_t k = 0; k < (last ? top : top + 1); ++k)
      z.push_back(value(AOp::Potential, net + static_cast<uint32_t>(k)));
    for (size_t k = 0; k < top; ++k) rate.push_back(mul(t, value(AOp::Ddt, z[k], state + static_cast<uint32_t>(k))));
    for (size_t k = 1; k < z.size(); ++k)
      nb.effect(AOp::ContribFlow, net + static_cast<uint32_t>(k), kNone32, value(AOp::Neg, rate[k - 1]), origin);
    auto term = [&](size_t k) {
      return k < z.size() ? z[k] : rate[k - 1];
    };
    // Row 0 holds z_0 already (a call that is not reached: z_0 = 0).
    const uint32_t first = nonZero(den[0]);
    uint32_t rest = value(AOp::Sub, mul(z[0], choose(first, real(0.0), real(-1.0))), x);
    double known = 0;
    if (!nb.isConst(first, &known) || known == 0.0) {  // a pole at 0: a static analysis has z_0 = 0
      const uint32_t name = nb.constant(static_cast<double>(staticName), Type::String),
                     list = nb.value(AOp::Arg, Type::String, name, kNone32, argclass::kLiteral, origin);
      const uint32_t still = nb.effect(AOp::CallN, static_cast<uint32_t>(Builtin::Analysis), list, kNone32, origin);
      nb.inst(still).type = Type::Integer;
      rest = choose(both(still, value(AOp::LogNot, first, kNone32, kNone32, Type::Integer)), real(0.0), rest);
    }
    nb.effect(AOp::ContribFlow, net, kNone32, rest, origin);
    for (size_t k = 1; k <= d; ++k) nb.effect(AOp::ContribFlow, net, kNone32, mul(term(k), scaled(den[k], k)), origin);
    uint32_t y = mul(z[0], scaled(num[0], 0));
    for (size_t k = 1; k <= n; ++k) y = value(AOp::Add, y, mul(term(k), scaled(num[k], k)));
    return y;
  }
};

uint32_t filterNets(AmirModule& m, const std::function<Symbol(std::string_view)>& intern, uint32_t padeOrder) {
  const uint32_t n = static_cast<uint32_t>(m.body.insts.size()), first = static_cast<uint32_t>(m.nets.size());
  std::vector<std::optional<Filter>> filter(n);
  std::vector<uint32_t> netOf(n, 0), stateOf(n, 0);
  uint32_t added = 0, count = 0;
  bool any = false;
  FromCard fromCard{m};
  for (uint32_t i = 0; i < n; ++i) {
    if (static_cast<AOp>(m.body.insts[i].op) != AOp::CallOp ||
        !(filter[i] = filterOf(m, m.body.insts[i], fromCard, padeOrder)))
      continue;
    any = true;
    netOf[i] = first + added, stateOf[i] = m.numStates;
    const std::string name = (filter[i]->delay != kNone32 ? "absdelay" : "laplace") + std::to_string(count++) + "_";
    for (uint32_t k = 0; k < filter[i]->nets(); ++k) m.nets.push_back(intern(name + std::to_string(k)));
    added += filter[i]->nets();
    m.numStates += filter[i]->top();
  }
  if (!any) return 0;
  if (m.strings.empty()) m.strings.emplace_back();
  const size_t text = std::ranges::find(m.strings, "static") - m.strings.begin();
  if (text == m.strings.size()) m.strings.emplace_back("static");
  const std::vector<uint8_t> unknownCell = unknownCells(m);
  std::vector<uint32_t> now(n, kNone32);  // per old instruction: its number in the new body
  auto after = [&](AmirBuilder& nb, const AmirModule&, uint32_t i, uint32_t id, const uint32_t*) {
    now[i] = id;
    if (i != 0) return;
    for (uint32_t net = first; net < first + added; ++net)
      nb.effect(AOp::ContribFlow, net, kNone32, nb.value(AOp::Potential, Type::Real, net, kNone32));
  };
  auto replace = [&](AmirBuilder& nb, const AmirModule& old, uint32_t i, uint32_t, uint32_t b, uint32_t c) -> uint32_t {
    if (unknownCell[i]) return shifted(nb, old, i, b, c, first, added);
    if (!filter[i]) return kNone32;
    const Filter& f = *filter[i];
    FilterWriter w{nb, old.body.origin[i]};
    auto moved = [&](const std::vector<uint32_t>& v) {
      std::vector<uint32_t> out;
      for (uint32_t k : v)
        out.push_back(old.body.insts[k].type == Type::Integer ? w.value(AOp::IntToReal, now[k]) : now[k]);
      return out;
    };
    std::vector<uint32_t> num, den;
    if (f.delay !=
        kNone32) {  // Pade: c_k (-td)^k and c_k td^k with c_0 = 1, c_(k+1) = c_k (n - k) / ((2n - k) (k + 1))
      const uint32_t td =
          old.body.insts[f.delay].type == Type::Integer ? w.value(AOp::IntToReal, now[f.delay]) : now[f.delay];
      uint32_t power = w.real(1.0);
      double coefficient = 1.0;
      for (uint32_t k = 0; k <= f.denDegree; ++k) {
        den.push_back(w.mul(w.real(coefficient), power));
        num.push_back(k % 2 ? w.value(AOp::Neg, den.back()) : den.back());
        power = w.mul(power, td);
        coefficient *= double(f.denDegree - k) / (double(2 * f.denDegree - k) * double(k + 1));
      }
    } else {
      num = f.firstRoots ? w.fromRoots(moved(f.first)) : moved(f.first);
      den = f.secondRoots ? w.fromRoots(moved(f.second)) : moved(f.second);
      if (num.empty()) num.push_back(w.real(0.0));
    }
    const uint32_t x =
        old.body.insts[f.input].type == Type::Integer ? w.value(AOp::IntToReal, now[f.input]) : now[f.input];
    return w.write(std::move(num), std::move(den), x, netOf[i], stateOf[i], static_cast<uint32_t>(text));
  };
  rebuildAmir(m, after, replace, FpModel::Exact, size_t(n) + 32 * added);
  return added;
}

// Per value (and one more, for none) the calls of `calls` it may depend on, a bit each: through variables in memory and
// flows read back, too.
std::vector<uint64_t> reachOf(const AmirModule& m, const std::vector<uint32_t>& calls) {
  const std::vector<ir::Inst>& insts = m.body.insts;
  const uint32_t n = static_cast<uint32_t>(insts.size());
  std::vector<uint64_t> on(size_t(n) + 1, 0), memory(m.memory.size(), 0), keyed(m.keyed.size(), 0);
  std::map<std::pair<uint32_t, uint32_t>, uint64_t> branch;  // by its nets, the lower first
  for (size_t k = 0; k < calls.size(); ++k) on[calls[k]] = uint64_t(1) << k;
  bool changed = true;
  auto grow = [&](uint64_t& to, uint64_t bits) {
    if ((to | bits) != to) to |= bits, changed = true;
  };
  while (changed) {
    changed = false;
    for (uint32_t i = 0; i < n; ++i) {
      const ir::Inst& in = insts[i];
      const uint32_t traits = kAmirTraits[in.op];
      uint64_t bits = 0;
      if (traits & ir::kRefA) bits |= on[std::min(in.a, n)];
      if (traits & ir::kRefB) bits |= on[std::min(in.b, n)];
      if (traits & ir::kRefC) bits |= on[std::min(in.c, n)];
      switch (static_cast<AOp>(in.op)) {
        case AOp::Load: bits |= memory[in.a]; break;
        case AOp::Store: grow(memory[in.a], bits); break;
        case AOp::FlowProbe:
          if (auto it = branch.find(std::minmax(in.a, in.b)); it != branch.end()) bits |= it->second;
          break;
        case AOp::FlowProbeKeyed: bits |= keyed[in.a]; break;
        case AOp::ContribFlow:
          if (bits) grow(branch[std::minmax(in.a, in.b)], bits);
          break;
        case AOp::ContribKeyed: grow(keyed[in.a], bits); break;
        default: break;
      }
      grow(on[i], bits);
    }
  }
  return on;
}

// How many places each call reaches: a pair of nets for a flow, a branch equation otherwise.
std::vector<size_t> placesReached(const AmirModule& m, const std::vector<uint32_t>& calls) {
  const std::vector<uint64_t> on = reachOf(m, calls);
  std::vector<std::vector<uint64_t>> places(calls.size());
  for (uint32_t i = 0; i < m.body.insts.size(); ++i) {
    const ir::Inst& in = m.body.insts[i];
    uint32_t a = in.a, b = in.b;
    uint64_t equation = 0;
    switch (static_cast<AOp>(in.op)) {
      case AOp::ContribFlow: break;
      case AOp::ContribPotential:
      case AOp::ContribIndirect: equation = 1; break;
      case AOp::ContribKeyed: equation = in.b ? 0 : 1, a = m.keyed[in.a].pos, b = m.keyed[in.a].neg; break;
      default: continue;
    }
    const auto [low, high] = std::minmax(a, b);
    const uint64_t place = equation << 63 | uint64_t(low + 1) << 32 | (high + 1);
    for (size_t k = 0; k < calls.size(); ++k)
      if ((on[i] >> k & 1) && !std::ranges::contains(places[k], place)) places[k].push_back(place);
  }
  std::vector<size_t> count;
  for (const auto& list : places) count.push_back(list.size());
  return count;
}

// The name a noise call gives itself (its last argument), or `fallback`.
std::string noiseLabel(const AmirModule& m, const ir::Inst& call, std::string fallback) {
  const std::vector<ir::Inst>& insts = m.body.insts;
  const size_t n = insts.size();
  uint32_t cell = call.b;
  for (int skip = static_cast<Builtin>(call.a) == Builtin::FlickerNoise ? 2 : 1; skip > 0 && cell < n; --skip)
    cell = insts[cell].b;
  if (cell >= n || insts[cell].a >= n) return fallback;
  const ir::Inst& text = insts[insts[cell].a];
  if (static_cast<AOp>(text.op) != AOp::Const || text.type != Type::String) return fallback;
  return m.strings[static_cast<size_t>(m.consts[text.a])];
}

uint32_t noiseNets(AmirModule& m, const std::function<Symbol(std::string_view)>& intern) {
  constexpr size_t kMostCalls = 64;  // bits of reachOf
  const uint32_t n = static_cast<uint32_t>(m.body.insts.size());
  std::vector<uint32_t> calls;
  for (uint32_t i = 0; i < n; ++i) {
    const Builtin b = static_cast<Builtin>(m.body.insts[i].a);
    if (static_cast<AOp>(m.body.insts[i].op) == AOp::CallN && (b == Builtin::WhiteNoise || b == Builtin::FlickerNoise))
      calls.push_back(i);
  }
  if (calls.empty() || calls.size() > kMostCalls) return 0;
  const std::vector<size_t> places = placesReached(m, calls);
  std::vector<uint32_t> netOf(n, kNone32);
  uint32_t added = 0;
  for (size_t k = 0; k < calls.size(); ++k) {
    if (places[k] < 2) continue;
    netOf[calls[k]] = static_cast<uint32_t>(m.nets.size());
    m.nets.push_back(intern("noise(" + noiseLabel(m, m.body.insts[calls[k]], std::to_string(k)) + ")"));
    ++added;
  }
  if (added == 0) return 0;
  const uint32_t first = static_cast<uint32_t>(m.nets.size()) - added;
  const std::vector<uint8_t> unknownCell = unknownCells(m);
  auto after = [&](AmirBuilder& nb, const AmirModule&, uint32_t i, uint32_t, const uint32_t*) {
    if (i != 0) return;
    for (uint32_t net = first; net < first + added; ++net)
      nb.effect(AOp::ContribFlow, net, kNone32, nb.value(AOp::Potential, Type::Real, net, kNone32));
  };
  auto replace = [&](AmirBuilder& nb, const AmirModule& old, uint32_t i, uint32_t a, uint32_t b,
                     uint32_t c) -> uint32_t {
    if (unknownCell[i]) return shifted(nb, old, i, b, c, first, added);
    if (netOf[i] == kNone32) return kNone32;
    const ir::Inst call = old.body.insts[i];
    const uint32_t origin = old.body.origin[i], id = nb.effect(AOp::CallN, a, b, c, origin);
    nb.inst(id).type = call.type;
    nb.inst(id).flags = call.flags;
    nb.effect(AOp::ContribFlow, netOf[i], kNone32, nb.value(AOp::Neg, Type::Real, id, kNone32, kNone32, origin),
              origin);
    return nb.value(AOp::Potential, Type::Real, netOf[i], kNone32, kNone32, origin);
  };
  rebuildAmir(m, after, replace, FpModel::Exact, size_t(n) + 8 * added);
  return added;
}
}  // namespace

uint32_t osdiNets(AmirModule& m, const std::function<Symbol(std::string_view)>& intern, uint32_t padeOrder) {
  const uint32_t added = idtNets(m, intern) + filterNets(m, intern, padeOrder) + noiseNets(m, intern);
  if (added)
    for (AmirModule& s : m.setup) s.nets = m.nets;
  return added;
}

std::vector<uint32_t> osdiWithoutSmallSignal(const AmirModule& m) {
  std::vector<uint32_t> out;
  for (uint32_t i = 0; i < m.body.insts.size(); ++i) {
    const ir::Inst& in = m.body.insts[i];
    if (static_cast<AOp>(in.op) == AOp::CallN && static_cast<Builtin>(in.a) == Builtin::AcStim) out.push_back(i);
    if (static_cast<AOp>(in.op) != AOp::CallOp) continue;
    switch (static_cast<Builtin>(in.a)) {
      case Builtin::Absdelay:
      case Builtin::Idtmod:
      case Builtin::LaplaceZp:
      case Builtin::LaplaceZd:
      case Builtin::LaplaceNp:
      case Builtin::LaplaceNd:
      case Builtin::ZiZp:
      case Builtin::ZiZd:
      case Builtin::ZiNp:
      case Builtin::ZiNd: out.push_back(i); break;
      default: break;
    }
  }
  return out;
}

}  // namespace vams
