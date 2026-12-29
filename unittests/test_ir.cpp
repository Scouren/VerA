// ir/: the shared core (builder, verifier, dominators, DCE) and the AMIR passes.
#include <bit>
#include <cmath>
#include <functional>
#include <limits>
#include <random>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include "helpers.h"

using namespace vams;

static uint8_t op(AOp o) {
  return static_cast<uint8_t>(o);
}

// entry -> (then | else) -> merge
static ir::Body diamond() {
  ir::Body body;
  ir::Builder b(body, kAmirDialect, true);
  uint32_t c = b.emit(op(AOp::Param), Type::Real, 0);
  uint32_t br = b.emit(op(AOp::CondBr), Type::Void, c, 0, 0);
  body.insts[br].b = b.startBlock(0);
  uint32_t x = b.emit(op(AOp::Neg), Type::Real, c);
  uint32_t t = b.emit(op(AOp::Br), Type::Void, 0);
  body.insts[br].c = b.startBlock(0);
  uint32_t y = b.emit(op(AOp::Add), Type::Real, c, c);
  uint32_t e = b.emit(op(AOp::Br), Type::Void, 0);
  uint32_t merge = b.startBlock(1, 2);
  body.insts[t].a = body.insts[e].a = merge;
  uint32_t phi = b.emit(op(AOp::Phi), Type::Real, x, y);
  b.emit(op(AOp::ContribFlow), Type::Void, 0, kNone32, phi);
  b.emit(op(AOp::Ret), Type::Void);
  return body;
}
static ir::DialectHooks noHooks() {
  return {};
}

TEST(ir_instruction_is_16_bytes) {
  CHECK_EQ(sizeof(ir::Inst), size_t(16));
}

TEST(builder_merges_identical_pure_instructions) {
  ir::Body body;
  ir::Builder b(body, kAmirDialect, true);
  uint32_t p = b.emit(op(AOp::Param), Type::Real, 0);
  CHECK_EQ(b.emit(op(AOp::Param), Type::Real, 0), p);
  uint32_t s1 = b.emit(op(AOp::Add), Type::Real, p, p), s2 = b.emit(op(AOp::Add), Type::Real, p, p);
  CHECK_EQ(s1, s2);
  uint32_t e1 = b.emit(op(AOp::ContribFlow), Type::Void, 0, 1, s1),
           e2 = b.emit(op(AOp::ContribFlow), Type::Void, 0, 1, s1);
  CHECK(e1 != e2);  // effects are never merged
}

TEST(verifier_accepts_a_well_formed_cfg) {
  CHECK(ir::verify(diamond(), kAmirDialect, noHooks()).has_value());
}

TEST(verifier_rejects_broken_ir) {
  {  // a use that its definition does not dominate: the else block reads a then-block value
    ir::Body b = diamond();
    b.insts[b.blocks[2].first].a = b.blocks[1].first;
    auto r = ir::verify(b, kAmirDialect, noHooks());
    CHECK(!r.has_value() && r.error().find("dominated") != std::string::npos);
  }
  {  // a block without a terminator
    ir::Body b = diamond();
    b.insts.back().op = op(AOp::Neg);
    CHECK(!ir::verify(b, kAmirDialect, noHooks()).has_value());
  }
  {  // an operand that is not a value
    ir::Body b = diamond();
    b.insts[b.blocks[3].first + 1].c = b.blocks[1].first + 1;  // points at a `br`
    CHECK(!ir::verify(b, kAmirDialect, noHooks()).has_value());
  }
  {  // a branch to a block that does not list it as predecessor
    ir::Body b = diamond();
    b.blocks[3].pred[0] = 0;
    CHECK(!ir::verify(b, kAmirDialect, noHooks()).has_value());
  }
}

// The definition: a dominates b if b cannot be reached from the root without it.
static std::vector<std::vector<uint8_t>> dominatesByDefinition(const ir::Body& b, bool reverse) {
  const uint32_t nb = static_cast<uint32_t>(b.blocks.size()), n = nb + reverse, root = reverse ? nb : 0;
  std::vector<std::vector<uint32_t>> next(n);
  for (uint32_t k = 0; k < nb; ++k) {
    uint32_t s[2];
    const int count = ir::successors(b, k, s);
    for (int i = 0; i < count; ++i) reverse ? next[s[i]].push_back(k) : next[k].push_back(s[i]);
    if (count == 0 && reverse) next[nb].push_back(k);
  }
  auto reached = [&](uint32_t without) {
    std::vector<uint8_t> seen(n, 0);
    std::vector<uint32_t> work;
    if (root != without) work.push_back(root), seen[root] = 1;
    while (!work.empty()) {
      const uint32_t v = work.back();
      work.pop_back();
      for (uint32_t w : next[v])
        if (w != without && !seen[w]) seen[w] = 1, work.push_back(w);
    }
    return seen;
  };
  const std::vector<uint8_t> all = reached(kNone32);
  std::vector<std::vector<uint8_t>> dom(n, std::vector<uint8_t>(n, 0));
  for (uint32_t a = 0; a < n; ++a) {
    const std::vector<uint8_t> left = reached(a);
    for (uint32_t v = 0; v < n; ++v) dom[a][v] = a == v || (all[a] && all[v] && !left[v]);
  }
  return dom;
}

// Bodies as lowering lays them out: `if`s, short circuits (an arm that leaves for a shared block) and loops, nested.
TEST(dominators_are_what_the_definition_says) {
  std::mt19937 random(7);
  for (int round = 0; round < 200; ++round) {
    ir::Body b;
    ir::Builder make(b, kAmirDialect, false);
    const uint32_t cond = make.emit(op(AOp::Param), Type::Real, 0);
    auto to = [&](uint32_t target) {
      return make.emit(op(AOp::Br), Type::Void, target);
    };
    auto branch = [&] {
      return make.emit(op(AOp::CondBr), Type::Void, cond, 0, 0);
    };
    std::function<void(int)> statement = [&](int depth) {
      if (depth == 0) return;
      const uint32_t from = make.currentBlock(), kind = random() % 3;
      if (kind == 2) {  // a loop
        const uint32_t enter = to(0), header = make.startBlock(from);
        b.insts[enter].a = header;
        const uint32_t br = branch(), body = make.startBlock(header);
        statement(depth - 1);
        b.blocks[header].pred[1] = make.currentBlock();
        to(header);
        const uint32_t exit = make.startBlock(header);
        b.insts[br].b = body, b.insts[br].c = exit;
      } else {
        const uint32_t br = branch(), yes = make.startBlock(from);
        if (random() % 2) statement(depth - 1);
        const uint32_t end = make.currentBlock(), leave = to(0);
        uint32_t other = from, otherBr = kNone32;
        if (kind == 1) {
          b.insts[br].c = make.startBlock(from);
          if (random() % 2) statement(depth - 1);
          other = make.currentBlock(), otherBr = to(0);
        }
        const uint32_t merge = make.startBlock(end, other);
        b.insts[br].b = yes, b.insts[leave].a = merge;
        if (kind == 1)
          b.insts[otherBr].a = merge;
        else
          b.insts[br].c = merge;
      }
      if (random() % 2) statement(depth - 1);
    };
    statement(1 + round % 5);
    make.emit(op(AOp::Ret), Type::Void);
    if (round % 7 == 0) make.startBlock(), make.emit(op(AOp::Ret), Type::Void);  // nothing leads to it
    for (bool reverse : {false, true}) {
      const ir::Dominators dom(b, reverse);
      const auto want = dominatesByDefinition(b, reverse);
      bool same = true;
      for (uint32_t x = 0; x < want.size(); ++x)
        for (uint32_t y = 0; y < want.size(); ++y) same = same && dom.dominates(x, y) == (want[x][y] != 0);
      CHECK(same);
    }
  }
}

TEST(dead_code_elimination_compacts_and_renumbers) {
  ir::Body b;
  ir::Builder tail(b, kAmirDialect, false);  // a tiny body with one dead value
  uint32_t live = tail.emit(op(AOp::Param), Type::Real, 0);
  tail.emit(op(AOp::Neg), Type::Real, live);  // dead
  tail.emit(op(AOp::ContribFlow), Type::Void, 0, kNone32, live);
  tail.emit(op(AOp::Ret), Type::Void);
  CHECK_EQ(ir::removeDeadCode(b, kAmirDialect), 1u);
  CHECK_EQ(b.insts.size(), size_t(3));
  CHECK(ir::verify(b, kAmirDialect, noHooks()).has_value());
}

// ---- AMIR end to end ---------------------------------------------------------------------------
static std::unique_ptr<Compilation> lowerModel(const std::string& body, std::vector<std::string> args = {}) {
  args.push_back("--stop-after=opt");
  args.push_back("--verify-each");
  return compileText(
      std::string(kPrelude) +
          "module m(a, b); inout a, b; electrical a, b;\n parameter real g = 2;\n real x;\n analog begin\n" + body +
          "\n end\nendmodule\n",
      args, "m.va");
}
static EvalInput at(double va, double vb) {
  EvalInput in;
  in.netPotentials = {va, vb};
  return in;
}

TEST(simplify_folds_constants) {
  auto c = lowerModel("I(a, b) <+ (2 * 3 + 1) * V(a, b) * 1 + 0;", {"--passes=simplify,dce"});
  CHECK(!c->diags.hasErrors());
  const AmirModule& m = c->amir.modules[0];
  size_t muls = 0;
  for (const ir::Inst& i : m.body.insts) muls += static_cast<AOp>(i.op) == AOp::Mul;
  CHECK_EQ(muls, size_t(1));  // 7 * V(a,b): the rest folded away
  EvalOutput out;
  evaluate(m, at(1.0, 0.0), out);
  CHECK_EQ(out.contributions[0].value, 7.0);
}

TEST(lowering_builds_ssa_for_conditionals) {
  auto c = lowerModel("x = 1; if (V(a, b) > 0) x = V(a, b) * g; else x = -V(a, b);\n I(a, b) <+ x;", {"--passes=none"});
  CHECK(!c->diags.hasErrors());
  const AmirModule& m = c->amir.modules[0];
  CHECK_EQ(m.body.blocks.size(), size_t(4));
  CHECK(std::ranges::any_of(m.body.insts, [](const ir::Inst& i) { return i.op == ir::kOpPhi; }));
  EvalOutput pos, neg;
  evaluate(m, at(3.0, 0.0), pos);
  evaluate(m, at(-3.0, 0.0), neg);
  CHECK_EQ(pos.contributions[0].value, 6.0);
  CHECK_EQ(neg.contributions[0].value, 3.0);
}

TEST(autodiff_matches_finite_differences) {
  for (const char* body :
       {"I(a, b) <+ g * V(a, b) * V(a, b) + exp(V(a) / 3) - sqrt(V(b) + 4);",
        "I(a, b) <+ pow(V(a, b), 3) / (1 + V(a) * V(a));",
        "x = tanh(V(a, b)); if (V(a) > V(b)) x = x * g; I(a, b) <+ x + ddt(g * V(a, b) * V(a, b));",
        "I(a, b) <+ min(V(a), V(b)) * max(V(a), 0.5) + abs(V(b)) + (V(a) > 0 ? sin(V(a)) : cos(V(b)));"}) {
    auto c = lowerModel(body);
    CHECK(!c->diags.hasErrors());
    std::string report;
    bool ok = checkJacobian(c->amir.modules[0], at(0.7, 0.2), 1e-5, report);
    CHECK(ok);
    if (!ok) std::fputs(report.c_str(), stdout);
  }
}

TEST(ddt_goes_to_the_reactive_jacobian) {
  auto c = lowerModel("I(a, b) <+ ddt(g * V(a, b));");
  EvalOutput out;
  evaluate(c->amir.modules[0], at(1.0, 0.0), out);
  double reactA = 0, resist = 0;
  for (const auto& j : out.jacobian) (j.reactive ? reactA : resist) += j.net == 0 ? j.value : 0.0;
  CHECK_EQ(reactA, 2.0);  // d(g*V)/dV(a) = g
  CHECK_EQ(resist, 0.0);
}

// ---- the simplifier is exact -------------------------------------------------------------------
// Random straight-line programs over two parameters and a few awkward constants are
// built twice, with and without the simplifier, and evaluated by the interpreter at
// inputs that include infinities, NaN and both zeros. Under FpModel::Exact every result
// must have the same bits (any NaN equals any NaN).
namespace {
struct RandomProgram {
  uint64_t state;
  uint32_t next(uint32_t n) {
    state = state * 6364136223846793005ull + 1442695040888963407ull;
    return static_cast<uint32_t>((state >> 33) % n);
  }
  // Emits the same program into `m` through a builder with the given settings.
  void build(AmirModule& m, bool simplify, FpModel fp, uint64_t seed, size_t* count = nullptr) {
    static const double kConsts[] = {0.0,
                                     -0.0,
                                     1.0,
                                     -1.0,
                                     2.0,
                                     0.5,
                                     -3.0,
                                     std::numeric_limits<double>::infinity(),
                                     std::numeric_limits<double>::quiet_NaN()};
    static const AOp kBinary[] = {AOp::Add,   AOp::Sub,   AOp::Mul,    AOp::Div,    AOp::Pow,   AOp::Mod,
                                  AOp::CmpLt, AOp::CmpEq, AOp::CmpNe,  AOp::LogAnd, AOp::LogOr, AOp::Add,
                                  AOp::Sub,   AOp::Mul,   AOp::BitAnd, AOp::BitOr,  AOp::BitXor};
    static const AOp kUnary[] = {AOp::Neg, AOp::LogNot, AOp::IntToReal, AOp::RealToInt, AOp::BitNot};
    static const Builtin kCalls[] = {Builtin::Abs, Builtin::Exp, Builtin::Sqrt, Builtin::Ln,
                                     Builtin::Min, Builtin::Max, Builtin::Pow};
    state = seed;
    m = AmirModule();
    m.params = {Symbol(0), Symbol(0)};
    m.paramDefaults = {0.0, 0.0};
    AmirBuilder b(m, simplify, fp);
    std::vector<uint32_t> values{b.value(AOp::Param, Type::Real, 0), b.value(AOp::Param, Type::Real, 1)};
    auto operand = [&] {
      return next(3) == 0 ? b.constant(kConsts[next(std::size(kConsts))])
                          : values[next(static_cast<uint32_t>(values.size()))];
    };
    for (int step = 0; step < 12; ++step) {
      uint32_t kind = next(10), x = operand(), y = operand(), z = operand();
      uint32_t v;
      if (kind < 6) {
        AOp op = kBinary[next(std::size(kBinary))];
        bool logical = op == AOp::LogAnd || op == AOp::LogOr || op == AOp::CmpLt || op == AOp::CmpEq ||
                       op == AOp::CmpNe || op == AOp::BitAnd || op == AOp::BitOr || op == AOp::BitXor;
        v = b.value(op, logical || (op == AOp::Div && next(8) == 0) ? Type::Integer : Type::Real, x, y);
      } else if (kind < 7) {
        v = b.value(kUnary[next(std::size(kUnary))], Type::Real, x);
      } else if (kind < 9) {
        v = b.value(AOp::Select, next(2) ? Type::Integer : Type::Real, x, y, z);
      } else {
        Builtin f = kCalls[next(std::size(kCalls))];
        v = b.value(AOp::Call, Type::Real, static_cast<uint32_t>(f), x, info(f).maxArgs == 2 ? y : kNone32);
      }
      values.push_back(v);
      b.effect(AOp::ContribFlow, kNone32, kNone32, v);
    }
    b.effect(AOp::Ret);
    if (count) *count = m.body.insts.size();
  }
};
bool sameBits(double x, double y) {
  return (std::isnan(x) && std::isnan(y)) || std::bit_cast<uint64_t>(x) == std::bit_cast<uint64_t>(y);
}
}  // namespace

TEST(simplifier_is_exact_for_infinities_nan_and_signed_zeros) {
  const double inf = std::numeric_limits<double>::infinity(), nan = std::numeric_limits<double>::quiet_NaN();
  const double inputs[] = {0.0, -0.0, 1.0, -1.0, 2.5, -0.75, inf, -inf, nan, 1e308, -1e308, 5e-324};
  RandomProgram gen{};
  size_t smaller = 0, failures = 0;
  for (uint64_t seed = 1; seed <= 3000; ++seed) {
    AmirModule plain, simplified;
    size_t plainCount = 0, simplifiedCount = 0;
    gen.build(plain, false, FpModel::Exact, seed, &plainCount);
    gen.build(simplified, true, FpModel::Exact, seed, &simplifiedCount);
    CHECK(verifyAmir(simplified).has_value());
    smaller += simplifiedCount < plainCount;
    for (size_t i = 0; i < std::size(inputs) && failures < 5; ++i)
      for (size_t j = 0; j < std::size(inputs) && failures < 5; j += 1 + (seed + i) % 3) {
        EvalInput in;
        in.params = {inputs[i], inputs[j]};
        EvalOutput want, got;
        evaluate(plain, in, want);
        evaluate(simplified, in, got);
        CHECK_EQ(want.contributions.size(), got.contributions.size());
        for (size_t c = 0; c < want.contributions.size(); ++c)
          if (!sameBits(want.contributions[c].value, got.contributions[c].value)) {
            ++failures;
            std::printf("  seed %llu, inputs (%g, %g), contribution %zu: %g without the simplifier, %g with it\n",
                        static_cast<unsigned long long>(seed), inputs[i], inputs[j], c, want.contributions[c].value,
                        got.contributions[c].value);
          }
      }
  }
  CHECK_EQ(failures, size_t(0));
  CHECK(smaller > 1500);  // and it does simplify: most of these programs get smaller
}

// One instruction `x op k` (or `k op x`) over a parameter, through the simplifier.
static uint32_t foldOf(AmirModule& m, FpModel fp, AOp op, double k, bool constantFirst, uint32_t* operand = nullptr) {
  m = AmirModule();
  m.paramDefaults = {0.0};
  AmirBuilder b(m, true, fp);
  uint32_t x = b.value(AOp::Param, Type::Real, 0), c = b.constant(k);
  if (operand) *operand = x;
  return constantFirst ? b.value(op, Type::Real, c, x) : b.value(op, Type::Real, x, c);
}

TEST(simplifier_keeps_what_is_not_exact_and_folds_what_is) {
  AmirModule m;
  uint32_t x = 0;
  auto op = [&](uint32_t id) {
    return static_cast<AOp>(m.body.insts[id].op);
  };
  // Exact for every x: gone.
  CHECK_EQ(foldOf(m, FpModel::Exact, AOp::Mul, 1.0, false, &x), x);
  CHECK_EQ(foldOf(m, FpModel::Exact, AOp::Mul, 1.0, true, &x), x);
  CHECK_EQ(foldOf(m, FpModel::Exact, AOp::Div, 1.0, false, &x), x);
  CHECK_EQ(foldOf(m, FpModel::Exact, AOp::Pow, 1.0, false, &x), x);
  CHECK_EQ(foldOf(m, FpModel::Exact, AOp::Sub, 0.0, false, &x), x);   // x - 0
  CHECK_EQ(foldOf(m, FpModel::Exact, AOp::Add, -0.0, false, &x), x);  // x + -0
  CHECK_EQ(foldOf(m, FpModel::Exact, AOp::Add, -0.0, true, &x), x);   // -0 + x
  CHECK(op(foldOf(m, FpModel::Exact, AOp::Mul, -1.0, false)) == AOp::Neg);
  CHECK(op(foldOf(m, FpModel::Exact, AOp::Div, -1.0, false)) == AOp::Neg);
  // Not exact (-0 + 0 is +0, inf * 0 is NaN, -1 * 0 is -0): kept.
  CHECK(op(foldOf(m, FpModel::Exact, AOp::Add, 0.0, false)) == AOp::Add);
  CHECK(op(foldOf(m, FpModel::Exact, AOp::Add, 0.0, true)) == AOp::Add);
  CHECK(op(foldOf(m, FpModel::Exact, AOp::Sub, -0.0, false)) == AOp::Sub);
  CHECK(op(foldOf(m, FpModel::Exact, AOp::Mul, 0.0, false)) == AOp::Mul);
  CHECK(op(foldOf(m, FpModel::Exact, AOp::Mul, 0.0, true)) == AOp::Mul);
  CHECK(op(foldOf(m, FpModel::Exact, AOp::Sub, 0.0, true)) == AOp::Sub);  // 0 - x is not -x at x = 0
  CHECK(op(foldOf(m, FpModel::Exact, AOp::Div, 0.0, true)) == AOp::Div);  // 0 / x
  // The fast-math permission (no NaN, no infinity, sign of zero irrelevant) allows them.
  CHECK_EQ(foldOf(m, FpModel::Fast, AOp::Add, 0.0, false, &x), x);
  CHECK_EQ(foldOf(m, FpModel::Fast, AOp::Add, 0.0, true, &x), x);
  CHECK_EQ(foldOf(m, FpModel::Fast, AOp::Sub, -0.0, false, &x), x);
  uint32_t product = foldOf(m, FpModel::Fast, AOp::Mul, 0.0, false);
  CHECK(op(product) == AOp::Const && m.consts[m.body.insts[product].a] == 0.0);
}

TEST(simplifier_folds_with_a_structural_proof) {
  AmirModule m;
  m.paramDefaults = {0.0, 0.0};
  AmirBuilder b(m, true);
  uint32_t x = b.value(AOp::Param, Type::Real, 0), y = b.value(AOp::Param, Type::Real, 1);
  uint32_t magnitude = b.value(AOp::Call, Type::Real, static_cast<uint32_t>(Builtin::Abs), x);
  uint32_t less = b.value(AOp::CmpLt, Type::Integer, x, y);
  uint32_t square = b.value(AOp::Mul, Type::Real, x, x);
  // facts(): what holds for every input.
  CHECK((b.facts(x) & AmirBuilder::kNotNegZero) == 0);
  CHECK((b.facts(magnitude) & AmirBuilder::kNotNegZero) != 0 && (b.facts(magnitude) & AmirBuilder::kFinite) == 0);
  CHECK((b.facts(less) & AmirBuilder::kBoolean) != 0 && (b.facts(less) & AmirBuilder::kFinite) != 0);
  CHECK((b.facts(square) & AmirBuilder::kSignClear) != 0);
  // |x| + 0 is |x| (it cannot be -0); (x < y) * 0 is 0 (finite and not negative).
  CHECK_EQ(b.value(AOp::Add, Type::Real, magnitude, b.zero()), magnitude);
  CHECK_EQ(b.value(AOp::Add, Type::Real, square, b.zero()), square);
  double k = 1.0;
  CHECK(b.isConst(b.value(AOp::Mul, Type::Real, less, b.zero()), &k) && k == 0.0 && !std::signbit(k));
  // |x| * 0 is not folded: |inf| * 0 is NaN. x + 0 is not folded: x may be -0.
  CHECK(!b.isConst(b.value(AOp::Mul, Type::Real, magnitude, b.zero())));
  CHECK(b.value(AOp::Add, Type::Real, x, b.zero()) != x);
  // Logic: `c ? flag : 0` is `c && flag`, `c ? 1 : flag` is `c || flag`, and `v != 0` under a logic op is v.
  uint32_t one = b.constant(1.0, Type::Integer);
  uint32_t both = b.value(AOp::Select, Type::Integer, x, less, b.zero());
  CHECK(static_cast<AOp>(m.body.insts[both].op) == AOp::LogAnd && m.body.insts[both].a == x &&
        m.body.insts[both].b == less);
  uint32_t either = b.value(AOp::Select, Type::Integer, x, one, less);
  CHECK(static_cast<AOp>(m.body.insts[either].op) == AOp::LogOr);
  uint32_t nonzero = b.value(AOp::CmpNe, Type::Integer, y, b.zero());
  uint32_t stripped = b.value(AOp::LogAnd, Type::Integer, less, nonzero);
  CHECK_EQ(m.body.insts[stripped].b, y);
  CHECK_EQ(b.value(AOp::LogOr, Type::Integer, less, b.zero()), less);                  // false || flag
  CHECK(b.isConst(b.value(AOp::LogAnd, Type::Integer, x, b.zero()), &k) && k == 0.0);  // x && false, even for NaN
}

TEST(simplify_pass_is_exact_unless_given_the_fast_math_permission) {
  auto c = lowerModel("I(a, b) <+ V(a, b) * 0.0 + 0.0 + g;", {"--passes=none"});
  CHECK(!c->diags.hasErrors());
  auto count = [](const AmirModule& m, AOp what) {
    size_t n = 0;
    for (const ir::Inst& i : m.body.insts) n += static_cast<AOp>(i.op) == what;
    return n;
  };
  DiagSink sink;
  AmirModule exact = c->amir.modules[0], fast = c->amir.modules[0];
  PassContext strict{sink};
  runSimplify(exact, strict);
  runDce(exact, strict);
  CHECK_EQ(count(exact, AOp::Mul), size_t(1));  // V * 0 stays: it is NaN for an infinite V and -0 for a negative one
  CHECK_EQ(count(exact, AOp::Add), size_t(2));
  PassContext permitted{sink, FpModel::Fast};
  runSimplify(fast, permitted);
  runDce(fast, permitted);
  CHECK_EQ(count(fast, AOp::Mul) + count(fast, AOp::Add) + count(fast, AOp::Potential), size_t(0));  // only `g` is left
  // The exact form equals the unsimplified model at an infinite bias; the fast form does not.
  EvalOutput reference, kept, dropped;
  EvalInput in = at(std::numeric_limits<double>::infinity(), 0.0);
  evaluate(c->amir.modules[0], in, reference);
  evaluate(exact, in, kept);
  evaluate(fast, in, dropped);
  CHECK(std::isnan(reference.contributions[0].value) && std::isnan(kept.contributions[0].value));
  CHECK_EQ(dropped.contributions[0].value, 2.0);
}

TEST(an_operation_on_constants_is_a_constant_whatever_it_yields) {
  // The folded bits are the bits the interpreter computes: the simplifier and the
  // interpreter share evalArith and evalBuiltin. Nothing that is known at compile time
  // is left as an instruction (the back end relies on that), infinities and NaN included.
  AmirModule m;
  AmirBuilder b(m, true);
  uint32_t one = b.constant(1.0), minusOne = b.constant(-1.0), big = b.constant(1e308), ten = b.constant(10.0);
  double v = 0;
  CHECK(b.isConst(b.value(AOp::Div, Type::Real, one, b.zero()), &v) &&
        v == std::numeric_limits<double>::infinity());  // 1 / 0
  CHECK(b.isConst(b.value(AOp::Div, Type::Real, minusOne, b.zero()), &v) &&
        v == -std::numeric_limits<double>::infinity());
  CHECK(b.isConst(b.value(AOp::Mod, Type::Real, one, b.zero()), &v) && std::isnan(v));  // 1 % 0
  CHECK(b.isConst(b.value(AOp::Mul, Type::Real, big, ten), &v) && std::isinf(v));       // overflow
  CHECK(b.isConst(b.value(AOp::Call, Type::Real, static_cast<uint32_t>(Builtin::Ln), minusOne), &v) &&
        std::isnan(v));  // domain error
  CHECK(b.isConst(b.value(AOp::Call, Type::Real, static_cast<uint32_t>(Builtin::Exp), big), &v) &&
        std::isinf(v));  // range error
  CHECK(b.isConst(b.value(AOp::Call, Type::Real, static_cast<uint32_t>(Builtin::Sqrt), b.constant(16.0)), &v) &&
        v == 4.0);
  CHECK(b.isConst(b.value(AOp::Div, Type::Real, one, ten), &v) && v == 0.1);
  CHECK(b.isConst(b.value(AOp::Div, Type::Integer, b.constant(7.5), b.constant(2.0)), &v) &&
        v == 3.0);  // an Integer division truncates
  uint32_t inf = b.constant(std::numeric_limits<double>::infinity());
  CHECK(b.isConst(b.value(AOp::Sub, Type::Real, inf, inf), &v) && std::isnan(v));
}

TEST(constant_table_is_keyed_by_bit_pattern_at_any_size) {
  AmirModule m;
  AmirBuilder b(m, true);
  std::vector<uint32_t> first;
  for (int i = 0; i < 300; ++i) first.push_back(b.constant(i * 0.25 - 7.0));  // well past the scan limit
  uint32_t negZero = b.constant(-0.0), nan = b.constant(std::numeric_limits<double>::quiet_NaN());
  size_t size = m.consts.size();
  for (int i = 0; i < 300; ++i) CHECK_EQ(b.constant(i * 0.25 - 7.0), first[static_cast<size_t>(i)]);
  CHECK_EQ(b.constant(-0.0), negZero);
  CHECK_EQ(b.constant(std::numeric_limits<double>::quiet_NaN()), nan);
  CHECK(negZero != b.zero());  // -0.0 is not 0.0
  CHECK_EQ(b.constant(0.0), b.zero());
  CHECK_EQ(m.consts.size(), size);  // nothing was added twice
  CHECK(std::signbit(m.consts[m.body.insts[negZero].a]));
}

// ---- tangents ------------------------------------------------------------------------------------
TEST(value_numbering_keeps_the_tangent_flag_only_if_every_request_is_a_tangent) {
  ir::Body body;
  ir::Builder b(body, kAmirDialect, true);
  uint32_t p = b.emit(op(AOp::Param), Type::Real, 0);
  uint32_t t = b.emit(op(AOp::Mul), Type::Real, p, p, kNone32, 0, ir::kTangent);
  CHECK((body.insts[t].flags & ir::kTangent) != 0);
  CHECK_EQ(b.emit(op(AOp::Mul), Type::Real, p, p, kNone32, 0, ir::kTangent), t);
  CHECK((body.insts[t].flags & ir::kTangent) != 0);  // tangent again: still a tangent
  CHECK_EQ(b.emit(op(AOp::Mul), Type::Real, p, p), t);
  CHECK((body.insts[t].flags & ir::kTangent) == 0);  // the model computes it too: exact from now on
  uint32_t u = b.emit(op(AOp::Add), Type::Real, p, p);
  CHECK_EQ(b.emit(op(AOp::Add), Type::Real, p, p, kNone32, 0, ir::kTangent), u);
  CHECK((body.insts[u].flags & ir::kTangent) == 0);  // a model value never becomes a tangent
}

TEST(autodiff_marks_tangents_and_never_a_model_value) {
  // g*V*V: the tangent g*V + V*g... reuses the model's own g*V, which must stay unflagged.
  auto c = lowerModel(
      "x = g * V(a, b); I(a, b) <+ x * V(a, b) + tanh(V(a)) / (1 + V(b) * V(b)) + ddt(x * x) + V(b, a) / g + min(V(a), "
      "V(b) * V(b));");
  CHECK(!c->diags.hasErrors());
  const AmirModule& m = c->amir.modules[0];
  const std::vector<ir::Inst>& insts = m.body.insts;
  // Everything a contribution's value is computed from is a model value.
  std::vector<uint8_t> model(insts.size(), 0);
  std::vector<uint32_t> work;
  for (const ir::Inst& i : insts)
    if (static_cast<AOp>(i.op) == AOp::ContribFlow) work.push_back(i.c);
  while (!work.empty()) {
    uint32_t id = work.back();
    work.pop_back();
    if (model[id]) continue;
    model[id] = 1;
    const ir::OpInfo& oi = kAmirOps[insts[id].op];
    for (auto [kind, v] : {std::pair{oi.a, insts[id].a}, std::pair{oi.b, insts[id].b}, std::pair{oi.c, insts[id].c}})
      if ((kind == ir::Operand::V || kind == ir::Operand::O) && v != kNone32) work.push_back(v);
  }
  size_t tangents = 0, fusable = 0;
  for (uint32_t i = 0; i < insts.size(); ++i) {
    bool tangent = (insts[i].flags & ir::kTangent) != 0;
    CHECK(!(tangent && model[i]));
    tangents += tangent;
    AOp o = static_cast<AOp>(insts[i].op);
    if (tangent && (o == AOp::Add || o == AOp::Sub))  // a tangent sum of a tangent product: one fused multiply-add
      for (uint32_t v : {insts[i].a, insts[i].b})
        fusable += static_cast<AOp>(insts[v].op) == AOp::Mul && (insts[v].flags & ir::kTangent) != 0;
  }
  CHECK(tangents > 5);
  CHECK(fusable > 0);
  // Everything that is not a model value, a leaf or an effect is a tangent: the pass
  // marks all it creates, including what the simplifier makes of it (`t * -1` -> `neg t`).
  for (uint32_t i = 0; i < insts.size(); ++i) {
    AOp o = static_cast<AOp>(insts[i].op);
    bool leaf = o == AOp::Const || o == AOp::Param || o == AOp::Potential || o == AOp::SysQuery;
    if ((kAmirOps[insts[i].op].flags & ir::Pure) && !leaf && !model[i]) CHECK((insts[i].flags & ir::kTangent) != 0);
  }
  // The flag survives a rebuild and dead-code elimination.
  AmirModule again = m;
  DiagSink sink;
  PassContext ctx{sink};
  runSimplify(again, ctx);
  runDce(again, ctx);
  size_t kept = 0;
  for (const ir::Inst& i : again.body.insts) kept += (i.flags & ir::kTangent) != 0;
  CHECK_EQ(kept, tangents);
}

TEST(autodiff_calls_pow_once_and_divides_once_per_division) {
  auto c = lowerModel("I(a, b) <+ pow(V(a, b), g) + (V(a) + 2 * V(b)) / (1 + V(a, b) * V(a, b));");
  CHECK(!c->diags.hasErrors());
  const AmirModule& m = c->amir.modules[0];
  size_t pows = 0, divs = 0;
  for (const ir::Inst& i : m.body.insts) {
    pows += static_cast<AOp>(i.op) == AOp::Pow ||
            (static_cast<AOp>(i.op) == AOp::Call && static_cast<Builtin>(i.a) == Builtin::Pow);
    divs += static_cast<AOp>(i.op) == AOp::Div;
  }
  CHECK_EQ(pows, size_t(1));  // the derivative reuses the power: g * pow / x
  CHECK_EQ(divs, size_t(3));  // that quotient, the model's division, and one reciprocal for both unknowns
  std::string report;
  CHECK(checkJacobian(m, at(0.7, 0.2), 1e-5, report));
  CHECK(checkJacobian(m, at(-0.3, 0.9), 1e-5, report));
}

TEST(guarded_slopes_keep_the_jacobian_finite) {
  // sqrt at 0 (slope 0.5 / 0), pow(0, 0.5) (slope not finite), pow(x, y) at x = 0 with a moving exponent (ln(0)).
  auto c = lowerModel("I(a, b) <+ sqrt(V(a)) + pow(V(b), 0.5) + pow(V(a), 2 + V(b)) + pow(V(a, b), g - 1);");
  CHECK(!c->diags.hasErrors());
  EvalOutput out;
  evaluate(c->amir.modules[0], at(0.0, 0.0), out);
  CHECK(!out.jacobian.empty());
  double towardA = 0;
  for (const EvalOutput::JacEntry& j : out.jacobian) {
    CHECK(std::isfinite(j.value));
    if (j.net == 0) towardA += j.value;
  }
  CHECK_EQ(towardA, 1.0);  // only pow(V(a, b), 1) has a slope at 0: exactly 1, not 0 / 0
}

// ---- lowering ------------------------------------------------------------------------------------
static std::unique_ptr<Compilation> lowerTwoVariables(const std::string& body, std::vector<std::string> args = {}) {
  args.push_back("--stop-after=opt");
  args.push_back("--verify-each");
  return compileText(std::string(kPrelude) +
                         "module m(a, b); inout a, b; electrical a, b;\n real x, y, z;\n analog begin\n" + body +
                         "\n end\nendmodule\n",
                     args, "m.va");
}

TEST(lowering_merges_exactly_the_variables_an_if_assigned) {
  // Nested conditionals; x and y are assigned on some paths, z on none. The undo log
  // must give every path the values a copy of all variables would.
  const char* body =
      "x = 1; y = 2; z = 9;\n"
      "if (V(a, b) > 0) begin\n"
      "  x = 3;\n"
      "  if (V(a, b) > 1) begin y = 5; x = x + 1; end else y = y;\n"
      "end else begin\n"
      "  if (V(a, b) < -1) y = 7;\n"
      "  x = x;\n"
      "end\n"
      "I(a, b) <+ x * 100 + y * 10 + z;";
  for (const char* passes : {"--passes=none", "--passes=simplify,autodiff,dce"}) {
    auto c = lowerTwoVariables(body, {passes});
    CHECK(!c->diags.hasErrors());
    const AmirModule& m = c->amir.modules[0];
    for (auto [v, expected] :
         {std::pair{2.0, 459.0}, std::pair{0.5, 329.0}, std::pair{-0.5, 129.0}, std::pair{-2.0, 179.0}}) {
      EvalOutput out;
      evaluate(m, at(v, 0.0), out);
      CHECK_EQ(out.contributions[0].value, expected);
    }
    if (std::string_view(passes) == "--passes=none") {
      size_t phis = 0;
      for (const ir::Inst& i : m.body.insts) phis += i.op == ir::kOpPhi;
      CHECK_EQ(phis, size_t(5));  // inner if: x, y; inner else-if: y; outer: x, y. Never z.
    }
  }
}

TEST(conditional_operators_evaluate_only_the_selected_operand) {
  auto c = lowerTwoVariables(
      "x = V(a, b) > 0 ? ln(V(a, b)) : 0.0;\n y = V(a, b) > 0.5 && sqrt(V(a, b) - 0.5) < 1;\n z = V(a, b) < 0 || "
      "exp(V(a, b)) > 3;\n"
      "I(a, b) <+ x + y + z;",
      {"--passes=none"});
  CHECK(!c->diags.hasErrors());
  const AmirModule& m = c->amir.modules[0];
  auto executedCalls = [&](double v, double* value) {
    EvalOutput out;
    evaluate(m, at(v, 0.0), out);
    *value = out.contributions[0].value;
    std::string names;
    for (uint32_t i = 0; i < m.body.insts.size(); ++i)
      if (static_cast<AOp>(m.body.insts[i].op) == AOp::Call && out.executed[i])
        names += std::string(info(static_cast<Builtin>(m.body.insts[i].a)).spelling) + " ";
    return names;
  };
  double value = 0;
  CHECK_EQ(executedCalls(-1.0, &value), std::string(""));  // nothing: ln and sqrt are outside their domain here
  CHECK_EQ(value, 1.0);                                    // x = 0, y = 0, z = 1
  CHECK_EQ(executedCalls(0.25, &value), std::string("ln exp "));
  CHECK_EQ(value, std::log(0.25));
  CHECK_EQ(executedCalls(2.0, &value), std::string("ln sqrt exp "));
  CHECK_EQ(value, std::log(2.0) + 0.0 + 1.0);  // sqrt(1.5) < 1 is false; exp(2) > 3
  // The default pipeline gives the same values, and its if-converted form too.
  auto d = lowerTwoVariables(
      "x = V(a, b) > 0 ? ln(V(a, b)) : 0.0;\n y = V(a, b) > 0.5 && sqrt(V(a, b) - 0.5) < 1;\n z = V(a, b) < 0 || "
      "exp(V(a, b)) > 3;\n"
      "I(a, b) <+ x + y + z;");
  AmirModule flat = d->amir.modules[0];
  DiagSink sink;
  PassContext ctx{sink};
  runIfConvert(flat, ctx);
  CHECK_EQ(flat.body.blocks.size(), size_t(1));
  for (double v : {-1.0, 0.25, 0.9, 2.0}) {
    EvalOutput cfg, straight;
    evaluate(d->amir.modules[0], at(v, 0.0), cfg);
    evaluate(flat, at(v, 0.0), straight);
    CHECK_EQ(cfg.contributions[0].value, straight.contributions[0].value);
    std::string report;
    CHECK(checkJacobian(d->amir.modules[0], at(v, 0.0), 1e-5, report));
  }
}

TEST(ddx_of_a_flow_that_is_no_unknown_is_zero) {
  // The derivative with respect to the flow of a flow source: that flow is not an unknown of
  // the system, so nothing depends on it as a variable (LRM 4.5.6); it used to be refused.
  auto c = lowerModel("I(a, b) <+ V(a, b); $strobe(\"%g\", ddx(V(a, b), I(a, b)));");
  CHECK(!hasDiag(*c, DiagId::Unimplemented));
}

// The tangents of a flattened design are few per instruction, however many unknowns the
// design has: 5,000 cells must not need memory for every (instruction, unknown) pair (4 GB).
#if !defined(__SANITIZE_ADDRESS__)  // reserves more address space than the limit by itself
TEST(autodiff_memory_follows_the_tangents_not_the_system) {
  constexpr int kCells = 5000;
  std::string src = std::string(kPrelude) +
                    "module cell_(a, b);\n inout a, b; electrical a, b;\n parameter real r = 1k;\n"
                    " analog begin I(a, b) <+ V(a, b) / r; I(b) <+ exp(V(b)) + ddt(1p * V(b)); end\nendmodule\n"
                    "module top(a);\n inout a; electrical a;\n electrical [0:" +
                    std::to_string(kCells) +
                    "] n;\n genvar i;\n"
                    " generate for (i = 0; i < " +
                    std::to_string(kCells) +
                    "; i = i + 1) begin : g cell_ u(n[i], n[i + 1]); end endgenerate\n"
                    " analog V(a, n[0]) <+ 0;\nendmodule\n";
  pid_t child = fork();
  CHECK(child >= 0);
  if (child == 0) {
    rlimit limit{rlim_t(3) << 29, rlim_t(3) << 29};  // 1.5 GB of address space
    if (setrlimit(RLIMIT_AS, &limit) != 0) _exit(3);
    auto c = compileText(src, {"--stop-after=opt"});
    size_t jacobian = 0;
    for (const AmirModule& m : c->amir.modules)
      for (const ir::Inst& i : m.body.insts) jacobian += i.op == op(AOp::JacResist) || i.op == op(AOp::JacReact);
    _exit(!c->diags.hasErrors() && jacobian >= 4 * size_t(kCells) ? 0 : 2);
  }
  int status = 0;
  CHECK_EQ(waitpid(child, &status, 0), child);
  CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}
#endif
