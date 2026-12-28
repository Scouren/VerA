// Preprocessor, parser, item tree, sema, const-eval, elaboration, diagnostics.
#include "helpers.h"

using namespace vams;

static const std::string kResistor =
    std::string(kPrelude) +
    "module res(a, b);\n  inout a, b;\n  electrical a, b;\n  parameter real r = 1k from (0:inf);\n"
    "  analog I(a, b) <+ V(a, b) / r;\nendmodule\n";

TEST(macro_tokens_carry_their_call_site) {
  auto c = compileText("`define TWO (1 + 1)\nmodule m; parameter real p = `TWO; endmodule\n", {"--stop-after=pp"});
  bool sawExpansion = false;
  for (uint32_t i = 0; i < c->tokens.size(); ++i) {
    const ExpansionInfo* e = c->sm.expansion(c->tokens.loc(i));
    if (!e) continue;
    sawExpansion = true;
    CHECK_EQ(c->sm.lineCol(c->tokens.loc(i)).line, 1u);  // spelled in the `define
    CHECK_EQ(c->sm.lineCol(e->callBegin).line, 2u);      // expanded on line 2
  }
  CHECK(sawExpansion);
  CHECK(!c->diags.hasErrors());
}

TEST(marks_stay_at_their_token_when_numbers_are_joined) {
  auto c = compileText("8'h\nff `resetall 4'b/**/1 `celldefine x\n", {"--stop-after=pp"});
  const TokenStream& ts = c->tokens;
  CHECK_EQ(ts.size(), 6u);  // 8 'hff 4 'b1 x, and the end
  CHECK_EQ(tokenText(ts, c->sm, 1), std::string_view("'hff"));
  CHECK_EQ(tokenText(ts, c->sm, 3), std::string_view("'b1"));
  CHECK(ts.marks.size() == 2 && ts.marks[0].token == 2 && ts.marks[1].token == 4);
}

TEST(conditionals_and_command_line_defines) {
  const char* src = "`ifdef FAST\nmodule fast; endmodule\n`else\nmodule slow; endmodule\n`endif\n";
  auto slow = compileText(src, {"--stop-after=items"});
  auto fast = compileText(src, {"--stop-after=items", "-D", "FAST"});
  CHECK_EQ(slow->strings.str(slow->items.items[0].name), std::string_view("slow"));
  CHECK_EQ(fast->strings.str(fast->items.items[0].name), std::string_view("fast"));
}

TEST(parser_always_produces_a_valid_tree) {
  // Broken inputs: the tree must still satisfy every structural invariant.
  for (const char* src :
       {"module", "module m(; endmodule", "module m; analog begin x = ; end endmodule", "module m; if ( endmodule",
        ")))(((", "", "module m; analog begin I(a) <+ ((((1; end endmodule module n; endmodule"}) {
    auto c = compileText(src, {"--stop-after=parse"});
    CHECK(verifyAst(c->ast, c->tokens.size()).has_value());
    CHECK(c->ast.kind(NodeId(0)) == NodeKind::Root);
  }
}

TEST(parser_reports_every_error_in_one_run) {
  auto c = compileText("module a; real x endmodule\nmodule b; real y endmodule\nmodule c; real z; endmodule\n",
                       {"--stop-after=parse"});
  CHECK_EQ(c->diags.errorCount(), 2u);  // one per broken module; the third still parses
  CHECK_EQ(c->ast.list(NodeId(0)).size(), size_t(3));
}

TEST(ast_serialises_as_flat_arrays) {
  auto c = compileText(kResistor, {"--stop-after=parse"});
  std::string bytes;
  c->ast.serialize(bytes);
  Ast copy;
  CHECK(copy.deserialize(bytes));
  CHECK_EQ(copy.fingerprint(), c->ast.fingerprint());
  CHECK_EQ(bytes.size(), size_t(4 + c->ast.size() * 13 + 4 + c->ast.extra.size() * 4));
}

TEST(visitor_needs_no_base_class) {
  auto c = compileText(kResistor, {"--stop-after=parse"});
  struct Counter {  // a visitor is any object with visit<Kind> members
    const Ast& ast;
    int idents = 0, contributions = 0;
    void visitIdent(NodeId) { ++idents; }
    void visitContribution(NodeId n) {
      ++contributions;
      ast.forEachChild(n, [&](NodeId child) { visitAst(ast, child, *this); });
    }
  } counter{c->ast};
  visitAst(c->ast, NodeId(0), counter);
  CHECK_EQ(counter.contributions, 1);
  CHECK(counter.idents >= 8);
}

TEST(item_ids_do_not_depend_on_position) {
  auto a = compileText("module x; endmodule\nmodule y; endmodule\n", {"--stop-after=items"});
  auto b = compileText("module y; endmodule\n\n\nmodule x; real pad; endmodule\n", {"--stop-after=items"});
  auto idOf = [](const Compilation& c, std::string_view name) {
    for (const Item& it : c.items.items)
      if (c.strings.str(it.name) == name) return it.stableId;
    return uint64_t(0);
  };
  CHECK_EQ(idOf(*a, "x"), idOf(*b, "x"));
  CHECK_EQ(idOf(*a, "y"), idOf(*b, "y"));
  CHECK(idOf(*a, "x") != idOf(*a, "y"));
  CHECK_EQ(a->items.sigOf(idOf(*a, "x"))->hash,
           b->items.sigOf(idOf(*b, "x"))->hash);  // a body edit keeps the signature
}

TEST(sema_resolves_and_types) {
  auto c = compileText(kResistor, {"--stop-after=sema"});
  CHECK(!c->diags.hasErrors());
  const HModule& m = c->hir.modules[0];
  CHECK_EQ(m.nets.size(), size_t(2));
  CHECK(m.nets[0].discipline == m.nets[1].discipline);  // interned: compatibility is id equality
  CHECK_EQ(m.params[0].value.r, 1000.0);
  CHECK(m.params[0].range.present && !m.params[0].range.contains(0.0) && m.params[0].range.contains(5.0));
}

TEST(sema_poisons_instead_of_cascading) {
  auto c = compileText(
      std::string(kPrelude) +
          "module m(a); inout a; electrical a; real x;\n analog begin x = nope + 1; I(a) <+ x * x + x; end endmodule\n",
      {"--stop-after=sema"});
  CHECK_EQ(c->diags.errorCount(), 1u);  // one unknown name, not one error per use
  CHECK(hasDiag(*c, DiagId::SemaUnknownName));
}

TEST(const_eval_follows_parameter_dependencies) {
  auto c = compileText(
      "module m; parameter real a = 2; parameter real b = a * 3 + 1; parameter integer n = 7 / 2; endmodule\n",
      {"--stop-after=sema"});
  const HModule& m = c->hir.modules[0];
  CHECK_EQ(m.params[1].value.r, 7.0);
  CHECK_EQ(m.params[2].value.i, int64_t(3));  // integer division
  StringInterner& s = c->strings;
  ParamOverride o[] = {{s.intern("a"), ConstValue::real(10)}};
  std::vector<ConstValue> values;
  std::vector<ParamIssue> issues;
  evalModuleParams(m, c->pool, o, values, issues);
  CHECK_EQ(values[1].r, 31.0);  // b re-evaluated under the override
  CHECK(issues.empty());
}

TEST(const_eval_reports_division_by_zero) {
  auto c = compileText("module m; parameter real bad = 1 / 0.0; endmodule\n", {"--stop-after=sema"});
  CHECK(hasDiag(*c, DiagId::ConstDivByZero));
  // Through a parameter, the default is computed where it is used: a card may set either.
  auto d =
      compileText("module m; parameter real z = 0; parameter real bad = 1 / z; endmodule\n", {"--stop-after=sema"});
  CHECK(!hasDiag(*d, DiagId::ConstDivByZero));
}

TEST(elaboration_applies_overrides_per_instance) {
  auto c = compileText(
      kResistor +
          "module top(p, n); inout p, n; electrical p, n, m;\n res #(.r(2k)) r1 (p, m);\n res r2 (m, n);\nendmodule\n",
      {"--stop-after=elab"});
  CHECK(!c->diags.hasErrors());
  // The hierarchy is flattened (src/hier/): one module, each instance's parameter under its path.
  CHECK_EQ(c->hir.modules.size(), size_t(1));
  const HModule& m = c->hir.modules[0];
  double r1 = 0, r2 = 0;
  for (const HParam& p : m.params) {
    if (c->strings.str(p.name) == "r1.r") r1 = p.value.r;
    if (c->strings.str(p.name) == "r2.r") r2 = p.value.r;
  }
  CHECK_EQ(r1, 2000.0);
  CHECK_EQ(r2, 1000.0);
}

TEST(elaboration_checks_overrides_against_ranges) {
  auto c =
      compileText(kResistor + "module top(p, n); inout p, n; electrical p, n;\n res #(.r(-5)) r1 (p, n);\nendmodule\n",
                  {"--stop-after=elab"});
  CHECK(hasDiag(*c, DiagId::ConstOutOfRange));
}

// ---- language modes: one front end, three languages --------------------------------------------
TEST(analog_keywords_are_identifiers_in_verilog) {
  const char* src = "module m; wire analog; wire branch; assign analog = branch; endmodule\n";
  CHECK(!compileText(src, {"-x", "verilog"}, "m.v")->diags.hasErrors());
  CHECK(compileText(src, {"-x", "verilog-ams"}, "m.vams")->diags.hasErrors());  // reserved words there
}

TEST(each_language_rejects_the_other_subset) {
  const std::string analog =
      std::string(kPrelude) + "module m(a); inout a; electrical a; analog I(a) <+ V(a); endmodule\n";
  const char* digital = "module m(clk, q); input clk; output q; reg q; always @(posedge clk) q <= ~q; endmodule\n";
  CHECK(!compileText(analog, {}, "m.va")->diags.hasErrors());
  CHECK(!compileText(digital, {}, "m.v")->diags.hasErrors());
  CHECK(hasDiag(*compileText(digital, {}, "m.va"), DiagId::ParseNotInLanguage));
  CHECK(compileText(analog, {}, "m.v")->diags.hasErrors());
  CHECK(!compileText(analog, {}, "m.vams")->diags.hasErrors());  // the superset takes both
  CHECK(!compileText(digital, {}, "m.vams")->diags.hasErrors());
}

TEST(begin_keywords_switches_the_reserved_words) {
  // In a Verilog-AMS file an IEEE 1364 set frees the Verilog-AMS function names (`sin`)
  // and keeps the analog constructs (LRM 10.6: the directives do not affect the tokens).
  const char* src = "`begin_keywords \"1364-2005\"\nmodule m; real sin; analog sin = 1; endmodule\n`end_keywords\n";
  CHECK(!compileText(src, {}, "m.vams")->diags.hasErrors());
  const char* again = "module m; real sin; analog sin = 1; endmodule\n";
  CHECK(compileText(again, {}, "m.vams")->diags.hasErrors());
  const char* verilog = "`begin_keywords \"1364-2005\"\nmodule m; wire analog; endmodule\n`end_keywords\n";
  CHECK(!compileText(verilog, {}, "m.v")->diags.hasErrors());
}

// ---- diagnostics -------------------------------------------------------------------------------
TEST(every_diagnostic_has_an_explanation) {
  for (const DiagInfo& d : kDiagInfo) {
    std::string_view text = explainDiagnostic(d.code);
    CHECK(text.size() > 40);
    CHECK(text.starts_with(d.code));
    CHECK(diagFromCode(d.code) != DiagId::Count_);
  }
  CHECK(explainDiagnostic("VA9999").empty());
}

TEST(diagnostics_render_in_three_formats) {
  auto c = compileText("module m;\n  real x\nendmodule\n", {"--stop-after=parse"});
  DiagContext ctx{c->sm, &c->tokens};
  std::string human, json, brief;
  renderDiagnostics(c->diags.all(), ctx, {ErrorFormat::Human, false}, human);
  renderDiagnostics(c->diags.all(), ctx, {ErrorFormat::Json, false}, json);
  renderDiagnostics(c->diags.all(), ctx, {ErrorFormat::Short, false}, brief);
  CHECK(human.find("error[VA0201]") != std::string::npos && human.find("  real x") != std::string::npos &&
        human.find('^') != std::string::npos);
  CHECK(json.starts_with("{\"code\":\"VA0201\"") && json.find("\"fixits\":[{") != std::string::npos &&
        json.back() == '\n');
  CHECK(brief.starts_with("test.vams:2:9: error[VA0201]"));
  std::string coloured;
  renderDiagnostics(c->diags.all(), ctx, {ErrorFormat::Human, true}, coloured);
  CHECK(coloured.find("\x1b[1;31m") != std::string::npos);
}

TEST(diagnostics_sort_by_position_not_emission_order) {
  auto c = compileText("module m;\n  real a\n  real b\nendmodule\n", {"--stop-after=parse"});
  std::vector<Diagnostic> ds = c->diags.all();
  std::ranges::reverse(ds);
  DiagContext ctx{c->sm, &c->tokens};
  sortDiagnostics(ds, ctx);
  CHECK(resolveSpan(ds[0].primary.span, ctx).range.begin.raw < resolveSpan(ds[1].primary.span, ctx).range.begin.raw);
}

TEST(warning_groups_can_be_disabled_or_promoted) {
  const std::string src = "module m; real unused; endmodule\n";
  CHECK_EQ(compileText(src, {"--stop-after=sema"})->diags.warningCount(), 1u);
  CHECK_EQ(compileText(src, {"--stop-after=sema", "-Wno-unused"})->diags.warningCount(), 0u);
  CHECK_EQ(compileText(src, {"--stop-after=sema", "-Werror=unused"})->diags.errorCount(), 1u);
  CHECK_EQ(compileText(src, {"--stop-after=sema", "-w"})->diags.all().size(), size_t(0));
  CHECK(!parseArgs(std::vector<std::string>{"-Wno-nonsense", "x.va"}).has_value());
}
