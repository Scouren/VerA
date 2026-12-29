// The compiler's short run of a design (src/run/digital_trial.cpp): what it finds, that it ends, and that it leaves
// nothing.
#include <filesystem>

#include "../src/run/digital_trial.h"
#include "helpers.h"

using namespace vams;
using namespace vams::dig;

namespace {
struct Tried {
  std::unique_ptr<Compilation> c;
  DigitalRunOptions ro;
  elab::Options eo;
  std::unique_ptr<TrialRun> seen;
  std::unique_ptr<Sim> sim;  // the same design, to look its objects up
  std::string out;
  explicit Tried(const std::string& text) {
    c = compileText(text, {"--stop-after=parse"}, "test.v");
    resolveTokens(c->tokens, c->sm, c->strings, c->pool, c->tokenValues);
    ro.elaborateOnly = true;
    ro.inputs = {"test.v"};
    seen = tryDesign(c->ast, c->tokens, c->sm, c->strings, c->tokenValues, ro, eo);
    sim = std::make_unique<Sim>(c->ast, c->tokens, c->sm, c->strings, c->tokenValues, ro, c->diags, out, eo);
    CHECK(sim->elaborate());
  }
  uint32_t object(std::string_view name) {
    for (uint32_t i = 0; i < sim->design.objects.size(); ++i)
      if (sim->symText(sim->design.objects[i].name) == name) return i;
    return kNone32;
  }
  double share(std::string_view name) {  // of the cycles of `clk` in which it changes
    std::vector<uint64_t> moves(seen->words);
    seen->add(moves, object(name));
    const auto [all, with] = seen->share(seen->edges(object("clk"), 1), moves);
    return all ? double(with) / all : -1;
  }
};
const std::string kCounter =
    "reg clk = 0; reg [7:0] n = 0, slow = 0; always @(posedge clk) begin n <= n + 1; if (n[2:0] == 0) slow <= slow + "
    "1; end\n";
}  // namespace

TEST(digital_trial_shares) {
  Tried t("module t; " + kCounter + "always #5 clk = ~clk; initial #100000 $finish; endmodule");
  CHECK(t.seen != nullptr);
  CHECK(t.share("n") == 1.0);
  CHECK(t.share("slow") > 0.1 && t.share("slow") < 0.15);
}

TEST(digital_trial_ends) {
  // Loops without time in a process, between processes and in a call: the budget ends each, and the compiler goes on.
  for (const char* text : {"initial begin repeat (40) #5 clk = ~clk; while (1) n = n + 1; end", "always #0 clk = ~clk;",
                           "function automatic integer f(input integer i); f = f(i + 1) + 1; endfunction initial begin "
                           "repeat (40) #5 clk = ~clk; n = f(0); end"})
    Tried t("module t; " + kCounter + text + " endmodule");
}

TEST(digital_trial_leaves_nothing) {
  const std::filesystem::path made = std::filesystem::temp_directory_path() / "vamsc_trial_made.txt";
  std::filesystem::remove(made);
  Tried t("module t; " + kCounter + "integer f; initial begin f = $fopen(\"" + made.string() +
          "\", \"w\"); $fdisplay(f, \"x\"); $dumpfile(\"" + made.string() +
          "\"); $dumpvars; repeat (40) #5 clk = ~clk; end endmodule");
  CHECK(!std::filesystem::exists(made));
  CHECK(t.seen != nullptr);
}
