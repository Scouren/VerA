// Flat expressions (src/dig/flat_expr.cpp) have the value of the tree they are made from (src/elab/eval.cpp), for
// every operator, with x and z anywhere.
#include <format>
#include <random>

#include "../src/run/digital_sim.h"
#include "helpers.h"

using namespace vams;
using namespace vams::dig;

namespace {
const char* const kOperators[] = {"a & b",
                                  "a | b",
                                  "a ^ b",
                                  "a ~^ b",
                                  "~a",
                                  "-a",
                                  "a + b",
                                  "a - b",
                                  "a * b",
                                  "a / b",
                                  "&a",
                                  "|a",
                                  "^a",
                                  "~&a",
                                  "~|a",
                                  "~^a",
                                  "!a",
                                  "a && b",
                                  "a || c",
                                  "a < b",
                                  "a <= b",
                                  "a > b",
                                  "a >= b",
                                  "a == b",
                                  "a != b",
                                  "a === b",
                                  "a !== b",
                                  "c ? a : b",
                                  "s < t",
                                  "s >= t",
                                  "s >>> c",
                                  "a >>> c",
                                  "a << c",
                                  "a >> c",
                                  "{a, c}",
                                  "{c, b}",
                                  "{3{c}}",
                                  "s",
                                  "c",
                                  "$signed(c) + s",
                                  "wide[70:62]",
                                  "wide[99]",
                                  "wide[63:0]",
                                  "a[0]",
                                  "m[2]",
                                  "m[c]",
                                  "a[c]",
                                  "~&{a, c} | ^wide",
                                  "(a ^ b) & (c ? ~a : s)"};

LogicVec anything(std::mt19937_64& random, uint32_t width) {
  LogicVec v(width);
  const bool known = random() % 2;
  for (uint32_t i = 0; i < v.words(); ++i) {
    v.a()[i] = random() % 8 ? random() : random() % 3;
    v.b()[i] = known ? 0 : random() & random() & random();
  }
  v.normalize();
  return v;
}
}  // namespace

TEST(flat_expressions_have_the_value_of_the_tree) {
  std::mt19937_64 random(1);
  for (const uint32_t width : {1u, 2u, 7u, 32u, 63u, 64u}) {
    std::string text = std::format(
        "module t; reg [{0}:0] a, b; reg signed [{0}:0] s, t; reg [2:0] c; reg [129:0] wide; reg [{0}:0] m [0:4];\n",
        width - 1);
    size_t n = 0;
    for (const char* e : kOperators)
      if (width > 1 || (!std::string_view(e).contains("a[")))
        text += std::format("wire [{0}:0] y{1}; assign #1 y{1} = {2};\n", width - 1, n++, e);
    auto c = compileText(text + "endmodule", {"--stop-after=parse"}, "test.v");
    resolveTokens(c->tokens, c->sm, c->strings, c->pool, c->tokenValues);
    std::string out;
    DigitalRunOptions options;
    options.inputs = {"test.v"};
    Sim sim(c->ast, c->tokens, c->sm, c->strings, c->tokenValues, options, c->diags, out, {});
    CHECK(sim.elaborate());
    sim.start();
    CHECK(sim.netlist.elements.size() >= n);
    std::vector<uint32_t> operations;
    for (const ContAssign& a : sim.assigns) operations.push_back(sim.flat.compile(sim, a.expr));
    size_t flat = 0;
    for (int round = 0; round < 300; ++round) {
      for (LogicVec& v : sim.vals) v = anything(random, v.width());
      for (const Element& e : sim.netlist.elements) {
        if (e.id == kNone32 || operations[e.id] == kNone32) continue;
        ++flat;
        const Planes got = sim.evalFlat(operations[e.id]);
        const LogicVec want = sim.evalVec(sim.assigns[e.id].expr);
        if (got.a != want.a()[0] || got.b != want.b()[0]) std::printf("width %u: %s\n", width, kOperators[e.id]);
        CHECK(got.a == want.a()[0] && got.b == want.b()[0]);
      }
    }
    CHECK(flat >= 300 * (n - 6));  // (but for `/`, selects at a varying place, and what has over 64 bits on the way)
  }
}
