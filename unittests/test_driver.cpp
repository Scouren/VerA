// driver/: option parsing, language selection, exit codes, threads, incremental sessions.
#include "helpers.h"

using namespace vams;

static Options parse(std::vector<std::string> args, std::string_view argv0 = "vamsc") {
  auto o = parseArgs(args, argv0);
  CHECK(o.has_value());
  return o ? *o : Options{};
}

TEST(language_comes_from_extension_x_flag_or_alias) {
  CHECK(languageFor(parse({"a.v"}), "a.v") == Language::Verilog);
  CHECK(languageFor(parse({"a.va"}), "a.va") == Language::VerilogA);
  CHECK(languageFor(parse({"a.vams"}), "a.vams") == Language::VerilogAMS);
  CHECK(languageFor(parse({"a.txt"}), "a.txt") == Language::VerilogAMS);   // unknown: the superset
  CHECK(languageFor(parse({"-x", "verilog", "a.vams"}), "a.vams") == Language::Verilog);   // -x wins
  CHECK(languageFor(parse({"-xverilog-a", "a.v"}), "a.v") == Language::VerilogA);
  CHECK(languageFor(parse({"a.vams"}, "/usr/bin/vlogc"), "a.vams") == Language::Verilog);   // gcc/g++-style alias
  CHECK(languageFor(parse({"a.vams"}, "vac"), "a.vams") == Language::VerilogA);
  CHECK(!parseArgs(std::vector<std::string>{"-x", "vhdl", "a.v"}).has_value());
}

TEST(options_parse_in_every_spelling) {
  Options o = parse({"-Iinc", "-I", "inc2", "-DA=1", "-D", "B", "--dump=ast", "--error-format", "json", "-j4", "--passes=simplify,dce", "f.va"});
  CHECK_EQ(o.includeDirs.size(), size_t(2));
  CHECK_EQ(o.defines[0], std::string("A=1"));
  CHECK(o.stopAfter == Stage::Parse);   // --dump implies the stage
  CHECK(o.errorFormat == ErrorFormat::Json);
  CHECK_EQ(o.jobs, 4u);
  CHECK_EQ(o.passes.passes.size(), size_t(2));
  for (const char* bad : {"--dump=nope", "--stop-after=nope", "--passes=nope", "--color=pink", "--frobnicate", "-I"})
    CHECK(!parseArgs(std::vector<std::string>{bad}).has_value());
}

static int run(std::vector<std::string> args, const std::string& text, std::string* out = nullptr, std::string* err = nullptr) {
  Options o = parse(std::move(args));
  o.hasSourceText = true;
  o.sourceText = text;
  std::string so, se;
  int code = runCompiler(o, so, se);
  if (out) *out = so;
  if (err) *err = se;
  return code;
}

TEST(exit_codes) {
  CHECK_EQ(run({"ok.v"}, "module m; endmodule\n"), 0);
  CHECK_EQ(run({"bad.v"}, "module m; real x endmodule\n"), 1);
  std::string out, err;
  Options none;
  CHECK_EQ(runCompiler(none, out, err), 2);   // no input
  Options missing = parse({"/no/such/file.va"});
  CHECK_EQ(runCompiler(missing, out, err), 1);
  CHECK(err.find("VA1001") != std::string::npos);
}

TEST(explain_and_help) {
  std::string out, err;
  CHECK_EQ(runCompiler(parse({"--explain", "VA0310"}), out, err), 0);
  CHECK(out.find("analog operator") != std::string::npos);
  CHECK_EQ(runCompiler(parse({"--explain=VA0000"}), out, err), 2);
  out.clear();
  CHECK_EQ(runCompiler(parse({"--help"}), out, err), 0);
  for (const DumpInfo& d : kDumps) CHECK(out.find(d.name) != std::string::npos);   // help is generated from the tables
}

TEST(output_is_identical_for_any_thread_count) {
  std::string src = kPrelude;
  for (int i = 0; i < 40; ++i)
    src += "module m" + std::to_string(i) + "(a, b); inout a, b; electrical a, b; real unused" + std::to_string(i) +
           ";\n analog I(a, b) <+ " + std::to_string(i + 1) + " * V(a, b) + exp(V(a) / " + std::to_string(i + 2) + ");\nendmodule\n";
  std::string out1, err1, out8, err8;
  CHECK_EQ(run({"--dump=amir", "-j1", "many.va"}, src, &out1, &err1), 0);
  CHECK_EQ(run({"--dump=amir", "-j8", "many.va"}, src, &out8, &err8), 0);
  CHECK(out1 == out8);
  CHECK(err1 == err8);   // 40 warnings, in the same order
  CHECK(!out1.empty() && err1.find("VA0315") != std::string::npos);
}

// ---- incremental session -------------------------------------------------------------------------
static const std::string kTwoModules = std::string(kPrelude) +
    "module first(a, b); inout a, b; electrical a, b;\n analog I(a, b) <+ 1.0 * V(a, b);\nendmodule\n"
    "module second(a, b); inout a, b; electrical a, b;\n analog I(a, b) <+ 2.0 * V(a, b);\nendmodule\n";

static IncrementalSession makeSession(const std::string& text, std::vector<std::string> args = {"--dump=amir"}) {
  args.push_back("unit.va");
  Options o = parse(std::move(args));
  o.hasSourceText = true;
  o.sourceText = text;
  return IncrementalSession(o);
}

TEST(session_matches_the_batch_compiler) {
  IncrementalSession s = makeSession(kTwoModules);
  BuildResult r = s.build({});
  std::string batch;
  run({"--dump=amir", "unit.va"}, kTwoModules, &batch);
  CHECK_EQ(r.errors, 0u);
  CHECK(r.output == batch);   // same functions, same result
}

TEST(session_rebuilds_nothing_without_a_change) {
  IncrementalSession s = makeSession(kTwoModules);
  s.build({});
  BuildResult again = s.build({});
  CHECK_EQ(again.totalExecuted(), 0u);
}

TEST(session_recompiles_only_the_edited_module) {
  IncrementalSession s = makeSession(kTwoModules);
  BuildResult first = s.build({});
  CHECK_EQ(first.executed(QueryKind::ModuleAmir), 2u);
  std::string edited = kTwoModules;
  edited.replace(edited.find("2.0"), 3, "5.0");   // an edit inside the body of `second`
  s.setSource("unit.va", edited);
  BuildResult r = s.build({});
  CHECK_EQ(r.errors, 0u);
  CHECK_EQ(r.executed(QueryKind::ModuleAmir), 1u);   // `first` was shielded by early cut-off
  CHECK_EQ(r.executed(QueryKind::Elaborate), 0u);    // the item tree did not change
  CHECK(r.output.find("const 5") != std::string::npos && r.output.find("const 2\n") == std::string::npos);
}

TEST(session_skips_the_parser_for_a_comment_edit) {
  const std::string a = "// version one\nmodule m; endmodule\n", b = "// version two\nmodule m; endmodule\n";
  IncrementalSession s = makeSession(a, {"--stop-after=sema"});
  s.build({});
  s.setSource("unit.va", b);
  BuildResult r = s.build({});
  CHECK_EQ(r.executed(QueryKind::Tokens), 1u);        // re-lexed...
  CHECK_EQ(r.executed(QueryKind::Preprocessed), 0u);  // ...but the tokens are identical
  CHECK_EQ(r.executed(QueryKind::Ast), 0u);
}

TEST(session_replays_diagnostics_from_reused_results) {
  IncrementalSession s = makeSession("module m; real unused; endmodule\n", {"--stop-after=sema"});
  BuildResult first = s.build({});
  BuildResult second = s.build({});
  CHECK_EQ(first.warnings, 1u);
  CHECK_EQ(second.warnings, 1u);
  CHECK(first.diagnostics == second.diagnostics);
}

TEST(session_diagnostics_follow_the_text_when_lines_move) {
  IncrementalSession s = makeSession("module m;\n  real unused;\nendmodule\n", {"--stop-after=sema"});
  BuildResult before = s.build({ErrorFormat::Short, false});
  s.setSource("unit.va", "\n\nmodule m;\n  real unused;\nendmodule\n");
  BuildResult after = s.build({ErrorFormat::Short, false});
  CHECK(before.diagnostics.starts_with("unit.va:2:8:"));
  CHECK(after.diagnostics.starts_with("unit.va:4:8:"));
}

TEST(session_exposes_the_cache_serialisation_hook) {
  IncrementalSession s = makeSession(kTwoModules);
  s.build({});
  std::string bytes;
  CHECK(s.serializeAst(bytes));
  Ast ast;
  CHECK(ast.deserialize(bytes) && ast.size() > 10);
}
