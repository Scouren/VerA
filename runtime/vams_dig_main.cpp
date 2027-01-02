// The kernel of a compiled digital design, made from its image, and its diagnostics (its entry:
// vams_dig_program.cpp). The functions generated
// code calls (`vd_*`) are the kernel's (src/dig/compiled.cpp).
#include <algorithm>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <memory>

#include "vams_dig.h"

bool vams_dig_vpi_channels = false;

namespace vams::dig {

// ---- diagnostics: as `vera --run` renders them (src/driver/compilation.cpp,
// renderCompilationDiagnostics): sorted by place, then by the order they were reported.
namespace {
void substitute(std::string& text, char mark, const std::string& with) {
  for (size_t at = text.find(mark); at != std::string::npos; at = text.find(mark, at + with.size()))
    text.replace(at, 1, with);
}
}  // namespace

void ProgramKernel::add(uint32_t node, int severity, std::string text) {
  DiagList& list = *diagList;
  if (severity >= 2) {
    ++list.errors;
    if (info.compiledErrors + list.errors > info.errorLimit) return;  // counted, not stored (DiagSink::commit)
  } else if (severity == 1) {
    ++list.warnings;
  }
  auto it = node ? info.diagSites.find(node) : info.diagSites.end();
  const DiagSite& site = it != info.diagSites.end() ? it->second : info.noSite;
  CompiledDiag d;
  d.file = site.file;
  d.offset = site.offset;
  d.seq = static_cast<uint32_t>(0x40000000u + list.diags.size());
  d.severity = static_cast<uint8_t>(severity);
  d.text = std::move(text);
  list.diags.push_back(std::move(d));
}

void ProgramKernel::report(Severity s, uint32_t node, const std::string& what) {
  auto it = node ? info.diagSites.find(node) : info.diagSites.end();
  const DiagSite& site = it != info.diagSites.end() ? it->second : info.noSite;
  if (s != Severity::Error && site.warning.empty()) return;  // compiled with -w
  std::string text = s == Severity::Error ? site.error : site.warning;
  substitute(text, '\x01', what);
  add(node, s == Severity::Error ? 2 : 1, std::move(text));
}

void ProgramKernel::reportNoProgress(uint32_t node) {
  auto it = node ? info.diagSites.find(node) : info.diagSites.end();
  const DiagSite& site = it != info.diagSites.end() ? it->second : info.noSite;
  std::string text = site.noProgress;
  substitute(text, '\x01', std::to_string(eventBudget));
  substitute(text, '\x02', std::to_string(now));
  add(node, 2, std::move(text));
}

std::string ProgramKernel::nodeText(uint32_t node) {
  auto it = info.nodeText.find(node);
  return it != info.nodeText.end() ? it->second : std::string();
}

bool ProgramKernel::printtimescaleName(uint32_t, uint32_t node, uint32_t& found, std::string& name) {
  auto it = info.printTimescale.find(node);
  if (it == info.printTimescale.end()) return false;
  found = it->second.first;
  name = it->second.second;
  return true;
}

// The compiler bound every routine.
bool ProgramKernel::ensureCompiled(uint32_t routine, uint32_t) {
  return rrt(routine).compiled;
}

// A run of a mixed design's digital half starts with its elaboration's diagnostics.
void ProgramKernel::reportElaboration() {
  for (const CompiledDiag& c : info.compiled) {
    CompiledDiag d = c;
    d.seq = static_cast<uint32_t>(0x40000000u + diagList->diags.size());
    if (d.severity >= 2)
      ++diagList->errors;
    else if (d.severity == 1)
      ++diagList->warnings;
    diagList->diags.push_back(std::move(d));
  }
}

// The digital half's diagnostics as src/mixed/run.cpp prints them: sorted, no summary.
std::string renderSorted(std::vector<CompiledDiag> ds) {
  std::stable_sort(ds.begin(), ds.end(), [](const CompiledDiag& a, const CompiledDiag& b) {
    if (a.file != b.file) return a.file < b.file;
    if (a.offset != b.offset) return a.offset < b.offset;
    return a.seq < b.seq;
  });
  std::string err;
  for (const CompiledDiag& d : ds) err += d.text;
  return err;
}

std::string renderAll(const ProgramKernel& k) {
  const ProgramInfo& info = k.info;
  if (info.mixed) return info.prefix + renderSorted(k.diagList->diags);
  std::vector<const CompiledDiag*> all;
  for (const CompiledDiag& d : info.compiled) all.push_back(&d);
  for (const CompiledDiag& d : k.diagList->diags) all.push_back(&d);
  std::stable_sort(all.begin(), all.end(), [](const CompiledDiag* a, const CompiledDiag* b) {
    if (a->file != b->file) return a->file < b->file;
    if (a->offset != b->offset) return a->offset < b->offset;
    return a->seq < b->seq;
  });
  std::string err;
  for (const CompiledDiag* d : all) err += d->text;
  uint32_t errors = info.compiledErrors + k.diagList->errors, warnings = info.compiledWarnings + k.diagList->warnings;
  if (errors == 0 && warnings == 0) return err;
  auto plural = [](uint32_t n, const char* word) {
    return std::to_string(n) + " " + word + (n == 1 ? "" : "s");
  };
  if (errors) {
    err += "error: `" + info.inputName + "`: " + plural(errors, "error") +
           (warnings ? ", " + plural(warnings, "warning") : "") + "\n";
    if (info.errorLimit < errors)
      err += "note: only the first " + std::to_string(info.errorLimit) + " errors are shown (--error-limit)\n";
    for (const CompiledDiag* d : all)
      if (d->severity >= 2) {
        size_t a = d->text.find('['), b = d->text.find(']');
        if (a != std::string::npos && b != std::string::npos && b > a)
          err += "note: run `vera --explain " + d->text.substr(a + 1, b - a - 1) +
                 "` for a detailed explanation of the first error\n";
        break;
      }
  } else {
    err += "warning: `" + info.inputName + "`: " + plural(warnings, "warning") + "\n";
  }
  return err;
}
ProgramKernel* makeKernel(const vd_program* program) {
  if (program->layout != programLayout()) {  // (linked statically it does not get here: ProgramAbi)
    std::fputs(
        "vera program: compiled for another version of the run-time library (libvamsdig): build both with one vera\n",
        stderr);
    return nullptr;
  }
  auto k = std::make_unique<ProgramKernel>();
  if (!readImage(program->image, program->imageSize, *k, k->info)) return nullptr;
  k->program = program;
  k->fio.vpiChannels = vams_dig_vpi_channels;
  for (PathRt& p : k->paths) p.srcLast.resize(p.srcExprs.size());
  return k.release();
}

}  // namespace vams::dig
