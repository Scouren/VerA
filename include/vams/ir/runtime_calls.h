// How AMIR's interpreter-only ops map onto the run-time library (runtime/vams_sim.h):
// which C function gives a `callop`, a `calln` or a `systask` its meaning. The reference
// interpreter calls through these tables; the back end emits calls to the same symbols,
// so a new operator or task is implemented once, in src/sim/.
//
// EXTEND(builtin, systask): a new row that needs run-time support gets its function in
// runtime/vams_sim.h + src/sim/ and a case here.
#pragma once
#include "vams/sema/builtins.h"
#include "vams/sema/systasks.h"
#include "vams_sim.h"

namespace vams {

// An analog operator or event function with numeric arguments: `callop`, state slot c.
struct RuntimeOp {
  const char* symbol = nullptr;
  vams_op_fn* fn = nullptr;
};
inline RuntimeOp runtimeOp(Builtin b) {
  switch (b) {
    case Builtin::Idt: return {"vams_op_idt", vams_op_idt};
    case Builtin::Idtmod: return {"vams_op_idtmod", vams_op_idtmod};
    case Builtin::Absdelay: return {"vams_op_absdelay", vams_op_absdelay};
    case Builtin::Transition: return {"vams_op_transition", vams_op_transition};
    case Builtin::Slew: return {"vams_op_slew", vams_op_slew};
    case Builtin::LastCrossing: return {"vams_op_last_crossing", vams_op_last_crossing};
    case Builtin::Limit: return {"vams_op_limit", vams_op_limit};
    case Builtin::Cross: return {"vams_op_cross", vams_op_cross};
    case Builtin::Above: return {"vams_op_above", vams_op_above};
    case Builtin::Timer: return {"vams_op_timer", vams_op_timer};
    case Builtin::Absdelta: return {"vams_op_absdelta", vams_op_absdelta};
    case Builtin::LaplaceZp: return {"vams_op_laplace_zp", vams_op_laplace_zp};
    case Builtin::LaplaceZd: return {"vams_op_laplace_zd", vams_op_laplace_zd};
    case Builtin::LaplaceNp: return {"vams_op_laplace_np", vams_op_laplace_np};
    case Builtin::LaplaceNd: return {"vams_op_laplace_nd", vams_op_laplace_nd};
    case Builtin::ZiZp: return {"vams_op_zi_zp", vams_op_zi_zp};
    case Builtin::ZiZd: return {"vams_op_zi_zd", vams_op_zi_zd};
    case Builtin::ZiNp: return {"vams_op_zi_np", vams_op_zi_np};
    case Builtin::ZiNd: return {"vams_op_zi_nd", vams_op_zi_nd};
    default: return {};
  }
}

// A function with an effect (class Impure): `callop` whose arguments are tagged cells.
// Exactly one of fn (a number) and strFn (a string) is set.
struct RuntimeFn {
  const char* symbol = nullptr;
  vams_sys_fn* fn = nullptr;
  vams_sys_str_fn* strFn = nullptr;
};
inline RuntimeFn runtimeFn(Builtin b) {
  switch (b) {
    case Builtin::SFormat: return {"vams_sys_sformat", nullptr, vams_sys_sformat};
    case Builtin::SWrite: return {"vams_sys_swrite", nullptr, vams_sys_swrite};
    case Builtin::SScanf: return {"vams_sys_sscanf", vams_sys_sscanf, nullptr};
    case Builtin::Fopen: return {"vams_sys_fopen", vams_sys_fopen, nullptr};
    case Builtin::Fgets: return {"vams_sys_fgets", vams_sys_fgets, nullptr};
    case Builtin::Fscanf: return {"vams_sys_fscanf", vams_sys_fscanf, nullptr};
    case Builtin::Feof: return {"vams_sys_feof", vams_sys_feof, nullptr};
    case Builtin::Ftell: return {"vams_sys_ftell", vams_sys_ftell, nullptr};
    case Builtin::Fseek: return {"vams_sys_fseek", vams_sys_fseek, nullptr};
    case Builtin::Rewind: return {"vams_sys_rewind", vams_sys_rewind, nullptr};
    case Builtin::Ferror: return {"vams_sys_ferror", vams_sys_ferror, nullptr};
    case Builtin::Random:
    case Builtin::Arandom: return {"vams_sys_random", vams_sys_random, nullptr};
    case Builtin::RdistUniform: return {"vams_sys_rdist_uniform", vams_sys_rdist_uniform, nullptr};
    case Builtin::RdistNormal: return {"vams_sys_rdist_normal", vams_sys_rdist_normal, nullptr};
    case Builtin::RdistExponential: return {"vams_sys_rdist_exponential", vams_sys_rdist_exponential, nullptr};
    case Builtin::RdistPoisson: return {"vams_sys_rdist_poisson", vams_sys_rdist_poisson, nullptr};
    case Builtin::RdistChiSquare: return {"vams_sys_rdist_chi_square", vams_sys_rdist_chi_square, nullptr};
    case Builtin::RdistT: return {"vams_sys_rdist_t", vams_sys_rdist_t, nullptr};
    case Builtin::RdistErlang: return {"vams_sys_rdist_erlang", vams_sys_rdist_erlang, nullptr};
    case Builtin::DistUniform: return {"vams_sys_dist_uniform", vams_sys_dist_uniform, nullptr};
    case Builtin::DistNormal: return {"vams_sys_dist_normal", vams_sys_dist_normal, nullptr};
    case Builtin::DistExponential: return {"vams_sys_dist_exponential", vams_sys_dist_exponential, nullptr};
    case Builtin::DistPoisson: return {"vams_sys_dist_poisson", vams_sys_dist_poisson, nullptr};
    case Builtin::DistChiSquare: return {"vams_sys_dist_chi_square", vams_sys_dist_chi_square, nullptr};
    case Builtin::DistT: return {"vams_sys_dist_t", vams_sys_dist_t, nullptr};
    case Builtin::DistErlang: return {"vams_sys_dist_erlang", vams_sys_dist_erlang, nullptr};
    case Builtin::Simparam: return {"vams_sys_simparam", vams_sys_simparam, nullptr};
    case Builtin::TestPlusargs: return {"vams_sys_test_plusargs", vams_sys_test_plusargs, nullptr};
    case Builtin::ValuePlusargs: return {"vams_sys_value_plusargs", vams_sys_value_plusargs, nullptr};
    case Builtin::SimparamStr: return {"vams_sys_simparam_str", nullptr, vams_sys_simparam_str};
    case Builtin::StrRepeat: return {"vams_sys_str_repeat", nullptr, vams_sys_str_repeat};
    default: return {};
  }
}

// A system task: `systask`. `what` is the second argument of the group's function.
struct RuntimeTask {
  const char* symbol = nullptr;
  vams_sys_task_fn* fn = nullptr;
  uint32_t what = 0;
};
inline RuntimeTask runtimeTask(SysTask t) {
  const SysTaskInfo& ti = info(t);
  // The variant of a display task, by row; the radix comes from the table.
  auto variant = [&]() -> uint32_t {
    switch (t) {
      case SysTask::Write:
      case SysTask::WriteB:
      case SysTask::WriteO:
      case SysTask::WriteH:
      case SysTask::Fwrite: return VAMS_WRITE;
      case SysTask::Strobe:
      case SysTask::StrobeB:
      case SysTask::StrobeO:
      case SysTask::StrobeH:
      case SysTask::Fstrobe: return VAMS_STROBE;
      case SysTask::Monitor:
      case SysTask::MonitorB:
      case SysTask::MonitorO:
      case SysTask::MonitorH:
      case SysTask::Fmonitor: return VAMS_MONITOR;
      case SysTask::Debug:
      case SysTask::Fdebug: return VAMS_DEBUG;
      default: return VAMS_DISPLAY;
    }
  };
  uint32_t radix = static_cast<uint32_t>(static_cast<unsigned char>(ti.radix)) << 8;
  switch (ti.kind) {
    case SysTaskKind::Display: return {"vams_sys_display", vams_sys_display, variant() | radix};
    case SysTaskKind::FileDisplay: return {"vams_sys_fdisplay", vams_sys_fdisplay, variant() | radix};
    case SysTaskKind::Severity:
      return {"vams_sys_severity", vams_sys_severity,
              t == SysTask::Fatal     ? VAMS_FATAL
              : t == SysTask::Error   ? VAMS_ERROR
              : t == SysTask::Warning ? VAMS_WARNING
                                      : VAMS_INFO};
    case SysTaskKind::Control:
      return {"vams_sys_control", vams_sys_control, t == SysTask::Stop ? VAMS_STOP : VAMS_FINISH};
    case SysTaskKind::FileControl:
      return {"vams_sys_file", vams_sys_file, t == SysTask::Fflush ? VAMS_FFLUSH : VAMS_FCLOSE};
    case SysTaskKind::Solver:
      return {"vams_sys_solver", vams_sys_solver, t == SysTask::BoundStep ? VAMS_BOUND_STEP : VAMS_DISCONTINUITY};
  }
  return {};
}

}  // namespace vams
