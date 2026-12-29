// The first half of the pipeline, source text to syntax tree: all that a digital design needs
// before its elaboration. (A program with VPI applications has it too: src/run/program_vpi.cpp.)
#include "stage_timer.h"
#include "vams/lex/lexer.h"

namespace vams {

bool parseInput(Compilation& c, ThreadPool* threads) {
  const Options& o = c.options;
  auto wants = [&](Stage s) {
    return static_cast<int>(s) <= static_cast<int>(o.stopAfter);
  };
  if (o.inputs.empty()) return false;
  const std::string& path = o.inputs[0];
  c.language = languageFor(o, path);

  // ---- load ---------------------------------------------------------------------------
  if (o.hasSourceText) {
    c.root = c.sm.addVirtualFile(path, o.sourceText);
  } else {
    auto loaded = c.sm.loadFile(path);
    if (!loaded) {
      c.diags.report(DiagId::DriverCannotOpen).arg(path).arg(loaded.error());
      return false;
    }
    c.root = *loaded;
  }
  auto rawFor = [&](FileId f) -> const RawTokens& {
    std::unique_ptr<RawTokens>& slot = c.rawTokens[f.v];
    if (!slot) {
      slot = std::make_unique<RawTokens>();
      lex(c.sm, f, c.diags, *slot, threads);
    }
    return *slot;
  };

  // ---- lex ----------------------------------------------------------------------------
  {
    StageTimer t(c, Stage::Lex);
    const RawTokens& raw = rawFor(c.root);
    if (dumping(c, "tokens")) dumpRawTokens(raw, c.sm, c.output);
  }
  if (!wants(Stage::Preprocess)) return false;

  // ---- preprocess ---------------------------------------------------------------------
  {
    StageTimer t(c, Stage::Preprocess);
    PpOptions pp;
    pp.language = c.language;
    pp.includeDirs = o.includeDirs;
    pp.fileIncludeDirs = o.fileIncludeDirs;
    pp.defines = o.defines;
    pp.std = o.std;
    pp.protectKeyFiles = o.protectKeyFiles;
    pp.protectKeys = o.protectKeys;
    pp.protectIv = o.protectIv;
    pp.licenseLibraries = o.licenseLibraries;
    pp.runs = o.run;
    PpHost host;
    host.tokens = rawFor;
    host.openFile = [&](const std::string& p) {
      return c.sm.loadFile(p).value_or(FileId());
    };
    preprocess(c.sm, c.root, pp, host, c.diags, c.tokens);
    // Text decrypted from a protected envelope is not printed (IEEE 1364-2005 clause 28);
    // --dump=tokens shows the root file's raw tokens, which hold only the ciphertext.
    if (c.sm.hasProtectedText() && ((!o.dump.empty() && o.dump != "tokens") || !o.passes.dumpAfter.empty())) {
      c.diags.report(DiagId::ProtectNoDump)
          .arg(!o.dump.empty() ? "--dump=" + o.dump : "--dump-after=" + o.passes.dumpAfter);
      return false;
    }
    if (dumping(c, "pp")) dumpTokenStream(c.tokens, c.sm, c.output);
  }
  if (!wants(Stage::Parse)) return false;

  // ---- parse --------------------------------------------------------------------------
  {
    StageTimer t(c, Stage::Parse);
    parse(c.tokens, c.sm, c.language, c.diags, c.ast, threads);
    if (o.passes.verifyEach)
      if (auto ok = verifyAst(c.ast, c.tokens.size()); !ok)
        c.diags.report(DiagId::IrVerifyFailed).arg("the syntax tree").arg("parse").arg(ok.error());
    if (dumping(c, "ast")) dumpAst(c.ast, c.tokens, c.sm, c.output);
  }
  return wants(Stage::Hier);
}

void renderCompilationDiagnostics(Compilation& c, const RenderOptions& render, bool summary, std::string& err) {
  std::vector<Diagnostic> ds = c.diags.all();
  DiagContext ctx{c.sm, &c.tokens};
  sortDiagnostics(ds, ctx);  // deterministic order, whatever produced them
  renderDiagnostics(ds, ctx, render, err);
  if (!summary || render.format != ErrorFormat::Human) return;
  uint32_t errors = c.diags.errorCount(), warnings = c.diags.warningCount();
  if (errors == 0 && warnings == 0) return;
  auto plural = [](uint32_t n, const char* word) {
    return std::to_string(n) + " " + word + (n == 1 ? "" : "s");
  };
  const std::string& name = c.options.inputs.empty() ? std::string("<input>") : c.options.inputs[0];
  auto paint = [&](const char* code, const std::string& s) {
    return render.color ? std::string(code) + s + "\x1b[0m" : s;
  };
  if (errors) {
    err += paint("\x1b[1;31m", "error") + ": `" + name + "`: " + plural(errors, "error") +
           (warnings ? ", " + plural(warnings, "warning") : "") + "\n";
    if (c.options.diag.errorLimit < errors)
      err +=
          "note: only the first " + std::to_string(c.options.diag.errorLimit) + " errors are shown (--error-limit)\n";
    for (const Diagnostic& d : ds)
      if (d.severity == Severity::Error) {
        err += "note: run `vamsc --explain " + std::string(info(d.id).code) +
               "` for a detailed explanation of the first error\n";
        break;
      }
  } else {
    err += paint("\x1b[1;33m", "warning") + ": `" + name + "`: " + plural(warnings, "warning") + "\n";
  }
}

}  // namespace vams
