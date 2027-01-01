// A program that takes VPI applications: `vera --emit=exe --vpi=app.so design.v` (--vpi-access=full).
//
// An application may ask for anything of the source, at any time, so the program carries the
// source and the command line (VpiProgram) and does what `vera --run` does with them: it
// elaborates the design again, with the application loaded, through the same dig::Sim and the
// same VPI host. The compiled bodies of a digital design are then used in place of the
// interpreter's, once a hash says that the tables are the ones they were made for. Its files:
// everything in libvamsvpi.a, the compiler without its back end.
//
//   the compiler   src/backend/vpi_exe.cpp: elaborates as --run does, records the files (vams/source/file_table.h)
//   the program    main -> vams_vpi_main, or vams_vpi_analog_main of a design with an analog part (interpreted whole)
#pragma once
#include <functional>
#include <string>
#include <vector>

#include "vams/driver/options.h"
#include "vams/source/file_table.h"

namespace vams {

struct VpiProgram {
  std::vector<std::string> args;          // Options::args
  std::vector<std::string> applications;  // the ones it was compiled with, unless it is given others
  uint64_t hash = 0;                      // dig::hashTables of a digital design
  bool ordinary = false;                  // it has the ordinary program of the design, too: none of `tasks`, which the
  std::vector<std::string> tasks;         // applications had registered when it was compiled, is called in it
  std::string write(const FileTable& files) const;
  void read(const char* blob, FileTable& files);
};
// The program's whole run. `run`: runDigital or runInputs, with the options that --run would have.
int runVpiProgram(const char* blob, int argc, char** argv,
                  const std::function<int(const Options&, const VpiProgram&, std::string& out, std::string& err,
                                          bool terminal)>& run);

}  // namespace vams

// What the program's main calls. Its arguments: --vpi=LIB.so (instead of the ones it was compiled with),
// +PLUSARG, --protect-key and its like (a program does not carry keys), --param and --tolerance of a testbench.
namespace vams::dig {
extern "C" struct vd_program;
}
extern "C" int vams_vpi_main(const vams::dig::vd_program* program, const vams::dig::vd_program* ordinary,
                             const char* blob, int argc, char** argv);
extern "C" int vams_vpi_analog_main(const vams::dig::vd_program* none, const vams::dig::vd_program* noOther,
                                    const char* blob, int argc, char** argv);
