// ir/: the shared core (builder, verifier, dataflow, DCE) and the AMIR passes.
#include <cmath>

#include "helpers.h"
#include "vams/ir/dataflow.h"

using namespace vams;

static uint8_t op(AOp o) { return static_cast<uint8_t>(o); }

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
static ir::DialectHooks noHooks() { return {}; }

TEST(ir_instruction_is_16_bytes) { CHECK_EQ(sizeof(ir::Inst), size_t(16)); }

TEST(builder_merges_identical_pure_instructions) {
  ir::Body body;
  ir::Builder b(body, kAmirDialect, true);
  uint32_t p = b.emit(op(AOp::Param), Type::Real, 0);
  CHECK_EQ(b.emit(op(AOp::Param), Type::Real, 0), p);
  uint32_t s1 = b.emit(op(AOp::Add), Type::Real, p, p), s2 = b.emit(op(AOp::Add), Type::Real, p, p);
  CHECK_EQ(s1, s2);
  uint32_t e1 = b.emit(op(AOp::ContribFlow), Type::Void, 0, 1, s1), e2 = b.emit(op(AOp::ContribFlow), Type::Void, 0, 1, s1);
  CHECK(e1 != e2);   // effects are never merged
}

TEST(verifier_accepts_a_well_formed_cfg) { CHECK(ir::verify(diamond(), kAmirDialect, noHooks()).has_value()); }

TEST(verifier_rejects_broken_ir) {
  {   // a use that its definition does not dominate: the else block reads a then-block value
    ir::Body b = diamond();
    b.insts[b.blocks[2].first].a = b.blocks[1].first;
    auto r = ir::verify(b, kAmirDialect, noHooks());
    CHECK(!r.has_value() && r.error().find("dominated") != std::string::npos);
  }
  {   // a block without a terminator
    ir::Body b = diamond();
    b.insts.back().op = op(AOp::Neg);
    CHECK(!ir::verify(b, kAmirDialect, noHooks()).has_value());
  }
  {   // an operand that is not a value
    ir::Body b = diamond();
    b.insts[b.blocks[3].first + 1].c = b.blocks[1].first + 1;   // points at a `br`
    CHECK(!ir::verify(b, kAmirDialect, noHooks()).has_value());
  }
  {   // a branch to a block that does not list it as predecessor
    ir::Body b = diamond();
    b.blocks[3].pred[0] = 0;
    CHECK(!ir::verify(b, kAmirDialect, noHooks()).has_value());
  }
}

TEST(dominators_via_the_dataflow_solver) {
  ir::Body b = diamond();
  auto dom = ir::dominators(b);
  auto has = [&](uint32_t block, uint32_t d) { return (dom[block][0] >> d) & 1; };
  CHECK(has(3, 0) && has(3, 3));      // entry dominates the merge
  CHECK(!has(3, 1) && !has(3, 2));    // neither arm does
  CHECK(has(1, 0) && has(2, 0));
}

// A second client of the framework, backward this time: "can an effect be reached?"
struct ReachesEffect {
  using Fact = bool;
  const ir::Body& body;
  Fact boundary() { return false; }
  Fact top() { return false; }
  void meet(Fact& into, const Fact& from) { into = into || from; }
  void transfer(uint32_t block, Fact& f) {
    const ir::Block& blk = body.blocks[block];
    for (uint32_t i = blk.first; i < blk.first + blk.count; ++i) f = f || static_cast<AOp>(body.insts[i].op) == AOp::ContribFlow;
  }
};
static_assert(ir::DataflowAnalysis<ReachesEffect>);

TEST(backward_dataflow) {
  ir::Body b = diamond();
  ReachesEffect a{b};
  std::vector<bool> in = ir::solveBackward(b, a);
  CHECK(in[0] && in[1] && in[2] && in[3]);   // every block leads to the contribution
}

TEST(dead_code_elimination_compacts_and_renumbers) {
  ir::Body b;
  ir::Builder tail(b, kAmirDialect, false);   // a tiny body with one dead value
  uint32_t live = tail.emit(op(AOp::Param), Type::Real, 0);
  tail.emit(op(AOp::Neg), Type::Real, live);   // dead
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
  return compileText(std::string(kPrelude) + "module m(a, b); inout a, b; electrical a, b;\n parameter real g = 2;\n real x;\n analog begin\n" + body + "\n end\nendmodule\n", args, "m.va");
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
  CHECK_EQ(muls, size_t(1));   // 7 * V(a,b): the rest folded away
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
  for (const char* body : {"I(a, b) <+ g * V(a, b) * V(a, b) + exp(V(a) / 3) - sqrt(V(b) + 4);", "I(a, b) <+ pow(V(a, b), 3) / (1 + V(a) * V(a));",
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
  CHECK_EQ(reactA, 2.0);   // d(g*V)/dV(a) = g
  CHECK_EQ(resist, 0.0);
}

TEST(digital_lowering_verifies) {
  auto c = compileText("module t(clk, rst, q); input clk, rst; output q; reg q;\n always @(posedge clk) if (rst) q <= 0; else q <= ~q;\nendmodule\n", {"--stop-after=opt", "--verify-each"}, "t.v");
  CHECK(!c->diags.hasErrors());
  const DmirModule& m = c->dmir.modules[0];
  CHECK_EQ(m.processes.size(), size_t(1));
  CHECK(m.processes[0].events[0].edge == Edge::Pos);
  CHECK(verifyDmir(m).has_value());
  CHECK(c->amir.modules.empty());   // Verilog: no analog IR at all
}

TEST(unimplemented_constructs_are_reported_not_miscompiled) {
  // The derivative with respect to the flow of a flow source: that flow is not an unknown of the system.
  auto c = lowerModel("I(a, b) <+ V(a, b) + ddx(V(a, b), I(a, b));");
  CHECK(hasDiag(*c, DiagId::Unimplemented));
}
