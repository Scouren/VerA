// `vera --emit=exe --vpi=app.so design`: a program that takes VPI applications (src/run/program_vpi.h):
// the compiled bodies of a digital design, the source text, the command line, and libvamsvpi.a.
#include <unistd.h>

#include <cstdio>
#include <filesystem>

#include "../run/program_vpi.h"
#include "../vpi/analog_host.h"
#include "digital_gen.h"
#include "llvm_unit.h"
#include "vams/driver/compilation.h"
#include "vams/run/digital_run.h"
#include "vams/run/runner.h"

namespace vams {
namespace {

// `main`: calls `entry` with the code (null of an interpreted design), the ordinary program (or null), `blob` and its own arguments.
ObjectCode compileMain(const char* entry, bool code, bool ordinary, const std::string& blob,
                       const CodegenOptions& options, const TargetInfo& target) {
  be::initLlvm();
  be::Unit x(options, target);
  x.tag = "vpi_main";
  LLVMTypeRef mainParams[] = {x.i32, x.ptr}, params[] = {x.ptr, x.ptr, x.ptr, x.i32, x.ptr};
  LLVMTypeRef entryTy = LLVMFunctionType(x.i32, params, 5, 0);
  LLVMValueRef mainFn = LLVMAddFunction(x.mod, "main", LLVMFunctionType(x.i32, mainParams, 2, 0));
  LLVMPositionBuilderAtEnd(x.b, LLVMAppendBasicBlockInContext(x.c, mainFn, "entry"));
  LLVMValueRef args[] = {
      code ? LLVMAddGlobal(x.mod, x.i8, "vd_vpi_program") : LLVMConstNull(x.ptr),
      ordinary ? LLVMAddGlobal(x.mod, x.i8, be::kOrdinaryProgram) : LLVMConstNull(x.ptr),
      x.privateConstant(LLVMConstStringInContext(x.c, blob.data(), static_cast<unsigned>(blob.size()), 1),
                        "vpi_source"),
      LLVMGetParam(mainFn, 0), LLVMGetParam(mainFn, 1)};
  LLVMBuildRet(x.b, LLVMBuildCall2(x.b, entryTy, LLVMAddFunction(x.mod, entry, entryTy), args, 5, ""));
  return be::finish(x, IrDump::None, true);
}

// Compiles the analog or mixed design as `--run` does before it runs, for its diagnostics and its files.
int compileAnalog(const Options& options, ThreadPool* pool, std::string& out, std::string& err, bool stderrIsTerminal) {
  Options run = options;
  run.emit = EmitKind::None, run.run = true, run.stopAfter = Stage::Opt;
  int status = runInputs(run, pool, out, err, stderrIsTerminal);
  if (options.vpiTestbench.empty()) return status;
  std::string why;
  for (const std::string& lib : vpi::bannerExternalHost(readSource(options.vpiTestbench).value_or(""), why).libraries) {
    run.inputs = {vpi::externalLibraryPath(options.vpiTestbench, lib)};
    status = std::max(status, runInputs(run, pool, out, err, stderrIsTerminal));
  }
  return status;
}

}  // namespace

int buildVpiProgram(const Options& options, ThreadPool* pool, std::string& out, std::string& err,
                    bool stderrIsTerminal) {
  // Every file the front end reads from here on is recorded. What the applications print when they are
  // loaded is the program's to print, which loads them again.
  struct Recording {
    FileTable files;
    int standardOutput = (std::fflush(stdout), dup(1));
    Recording() {
      files.dir = std::filesystem::current_path().string();
      fileTable = &files;
      dup2(2, 1);
    }
    ~Recording() {
      fileTable = nullptr;
      std::fflush(stdout);
      dup2(standardOutput, 1);
      close(standardOutput);
    }
  } recording;
  const bool digital = languageFor(options, options.inputs[0]) == Language::Verilog;
  VpiProgram program{.args = options.args, .applications = {}, .tasks = {}};
  for (const std::string& lib : options.vpi) program.applications.push_back(absolutePath(lib).string());
  std::vector<std::string> objects;
  if (int status = digital ? compileForVpi(options, program, objects, out, err, stderrIsTerminal)
                           : compileAnalog(options, pool, out, err, stderrIsTerminal))
    return status;
  auto fail = [&](const std::string& why) {
    err += "vera: " + why + "\n";
    return 1;
  };
  auto target = resolveTarget(options.codegen);
  if (!target) return fail(target.error());
  ObjectCode entry = compileMain(digital ? "vams_vpi_main" : "vams_vpi_analog_main", digital, program.ordinary,
                                 program.write(recording.files), options.codegen, *target);
  if (std::string error = compileDeferred(entry, options.codegen, objects); !error.empty()) return fail(error);
  auto linked = be::linkDigitalProgram(
      objects, options.output.empty() ? defaultOutputName(EmitKind::Executable, options.inputs[0]) : options.output,
      options.codegen, *target, true);
  return linked ? 0 : fail(linked.error());
}

}  // namespace vams
