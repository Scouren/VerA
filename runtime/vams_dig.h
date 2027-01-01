// A compiled digital design (`vera --emit=exe design.v`) at run time: generated code
// (src/backend/digital_codegen.cpp) plus libvamsdig.a, whose kernel (vams/dig/kernel.h)
// is the one `vera --run` runs. The program reads the image the compiler wrote
// (vams/dig/image.h) into a ProgramKernel, which answers the kernel's questions about the
// syntax from what the compiler recorded, and runs it with the generated code.
#pragma once
#include <string>
#include <vector>

#include "vams/dig/image.h"
#include "vams/dig/kernel.h"

namespace vams::dig {

struct ProgramStore {  // what a ProgramKernel's Kernel refers to (constructed first)
  elab::Design designStore;
  StringInterner stringStore;
  std::string outStore;
};

struct ProgramKernel final : ProgramStore, Kernel {
  ProgramKernel() : Kernel(designStore, stringStore, outStore) { elaborating = true; }
  ProgramInfo info;
  // Run-time diagnostics; several runs (a mixed design's analyses) may share one list.
  struct DiagList {
    std::vector<CompiledDiag> diags;
    uint32_t errors = 0, warnings = 0;
  };
  DiagList ownDiags;
  DiagList* diagList = &ownDiags;
  void reportElaboration();  // a run of a mixed design's digital half starts with its elaboration's diagnostics

  void report(Severity s, uint32_t node, const std::string& what) override;
  void reportNoProgress(uint32_t node) override;
  bool isStringLiteral(uint32_t node) override { return info.stringLiterals.count(node) != 0; }
  std::string nodeText(uint32_t node) override;
  // recorded for the scopes a `$list` may show
  std::string scopeText(uint32_t scope) override { return nodeText(scopes[scope].defNode); }
  bool printtimescaleName(uint32_t scope, uint32_t node, uint32_t& found, std::string& name) override;
  bool ensureCompiled(uint32_t routine, uint32_t node) override;

 private:
  void add(uint32_t node, int severity, std::string text);
};

// The design of `program` (its image read), or null when the image is damaged.
ProgramKernel* makeKernel(const vd_program* program);
// What the program prints to standard error after its run.
std::string renderAll(const ProgramKernel& k);
// Diagnostics as src/mixed/run.cpp prints the digital half's: sorted by place, no summary.
std::string renderSorted(std::vector<CompiledDiag> ds);

}  // namespace vams::dig

// A program that takes VPI applications (src/run/program_vpi.cpp) and has none that is called: the channels 2 and 4 of its files are the
// standard error and the log file, as beside one that is (IEEE 1364-2005 27.22). Set before the run.
extern "C" bool vams_dig_vpi_channels;
