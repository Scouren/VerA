/* vams_sim.h: the run-time semantics of Verilog-A(MS) that are not arithmetic.
 *
 * One implementation, two callers. The reference interpreter (src/ir/amir_eval.cpp)
 * and code compiled by the LLVM back end call exactly these functions, so a model
 * prints, integrates, delays and reads files the same way however it is executed.
 * They live in the static library `vamssim` (src/sim/), which depends on the C and C++
 * standard libraries only.
 *
 * Conventions
 *   - C linkage, plain data: no C++ types cross this interface.
 *   - A string is a pointer and a length (vams_str). Strings the library returns belong
 *     to the context and stay valid until vams_ctx_reset or vams_ctx_free.
 *   - A variadic argument list (the `arg` chain of AMIR) is an array of tagged cells
 *     (vams_arg), in source order.
 *   - State is passed by pointer. Nothing here is global: two instances, or two threads
 *     with their own contexts and states, do not interact.
 *
 * Who commits state. A simulator evaluates a model several times per time point (Newton
 * iterations, rejected steps) and accepts one of them. Every function below therefore
 * reads the state of the last ACCEPTED point and writes the state this evaluation would
 * leave; the caller makes the second become the first when it accepts the point:
 *   - analog operators: `acc` (read) and `next` (written); on accept the caller copies
 *     next to acc with vams_op_state_copy, per call site.
 *   - everything behind a vams_ctx (files, the random sequence, the text printed):
 *     vams_ctx_begin discards what the previous evaluation did, vams_ctx_accept commits.
 */
#ifndef VAMS_SIM_H
#define VAMS_SIM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- plain data --------------------------------------------------------------------------- */

typedef struct vams_str {
  const char* ptr; /* not NUL-terminated */
  size_t len;
} vams_str;

enum vams_arg_kind {
  VAMS_ARG_REAL = 0,
  VAMS_ARG_INTEGER = 1,
  VAMS_ARG_STRING = 2,
  VAMS_ARG_NULL = 3 /* an omitted argument: `$display(a, , b)` */
};
enum {
  VAMS_ARG_SIGNED = 1,  /* integer: signed (an `integer` variable, 'sd5); unset for 8'hFF */
  VAMS_ARG_LITERAL = 2, /* string: written as a literal, so a display task reads it as a format */
  VAMS_ARG_TIME = 4,    /* $abstime / $realtime: a $monitor does not report a change of it alone (LRM 9.4.1) */
  VAMS_ARG_MORE = 8     /* integer: the next 64 bits of the argument before it, whose `bits` are more than 64 */
};

/* One argument of a system task or function. */
typedef struct vams_arg {
  uint8_t kind;  /* vams_arg_kind */
  uint8_t flags; /* VAMS_ARG_SIGNED | ... */
  uint16_t bits; /* integer: its width in bits (sizes the default field of %d, %h, %o, %b) */
  uint32_t reserved;
  double real;     /* VAMS_ARG_REAL; for VAMS_ARG_INTEGER the same number as a double */
  int64_t integer; /* VAMS_ARG_INTEGER */
  vams_str string; /* VAMS_ARG_STRING */
} vams_arg;

/* VAMS_ANALYSIS_AC_OP: the operating point of an ac analysis ("ac" and "static"; ac_stim 0); VAMS_ANALYSIS_NOISE_OP: of a noise analysis. */
enum vams_analysis {
  VAMS_ANALYSIS_STATIC = 0,
  VAMS_ANALYSIS_IC,
  VAMS_ANALYSIS_NODESET,
  VAMS_ANALYSIS_DC,
  VAMS_ANALYSIS_TRAN,
  VAMS_ANALYSIS_AC,
  VAMS_ANALYSIS_NOISE,
  VAMS_ANALYSIS_AC_OP,
  VAMS_ANALYSIS_NOISE_OP
};

/* Where an evaluation is. Read-only for the model. */
typedef struct vams_step {
  double abstime;       /* $abstime of this evaluation, seconds */
  double dt;            /* step from the last accepted point; 0: a static solve (no d/dt, no history) */
  double t_accepted;    /* time of the last accepted point */
  double temperature;   /* kelvin */
  uint8_t has_accepted; /* there is an accepted point since the last reset */
  uint8_t initial_step; /* first point of the analysis */
  uint8_t final_step;   /* last point of the analysis */
  uint8_t analysis;     /* vams_analysis */
  int32_t iteration;    /* Newton iteration of this evaluation, from 1 ($simparam("iteration")) */
  /* A restart at a discontinuity (LRM 8.4.5): not 0 where the operators that integrate or remember
   * (VAMS_OP_DYNAMIC) hold the state just before it, and `dt` is the short step from there. The event
   * functions still look back over the whole step from t_accepted: this is it. */
  double event_dt;
  /* A simulator with step control (vams/sim/step_control.h). int_dt: what idt and idtmod integrate over, from the
   * value `a` it has put into their accepted state (0: dt). event_tol: the time tolerance of an event function that
   * has none of its own (0: such an event happens at the point that finds it). afresh: the step is backward Euler's,
   * after a discontinuity at the accepted point or by choice: what an operand was there does not count. */
  double int_dt, event_tol;
  uint32_t afresh, reserved;
} vams_step;

/* ---- analog operators and event functions (LRM 4.5, 5.10) --------------------------------- */

/* The state of one call site of an operator. Zero-initialise it; free it with
 * vams_op_state_free. `a`, `b` and `hist` mean what the operator says they mean. */
typedef struct vams_op_state {
  uint8_t valid; /* the site was evaluated at the point this state belongs to */
  /* VAMS_OP_RETRY | VAMS_OP_BREAKPOINT: requests of this evaluation; the caller sets it to 0 before the call */
  uint8_t flags;
  double a, b;
  double retry_at;   /* VAMS_OP_RETRY: an event lies inside the step; accept a point at this time first */
  double breakpoint; /* VAMS_OP_BREAKPOINT: the next time after this evaluation at which the site changes course */
  double* hist;      /* absdelay: (time, value) pairs; transition: (start, end, target) triples */
  uint32_t hist_len; /* number of doubles in use */
  uint32_t hist_cap;
} vams_op_state;
enum {
  VAMS_OP_RETRY = 1,      /* cross() with its own tolerances found its event outside them (LRM 5.10.3.1) */
  VAMS_OP_BREAKPOINT = 2, /* timer() event or transition() corner ahead (LRM 5.10.3.3, 4.5.8) */
  VAMS_OP_RESET = 8,      /* idt: held at its initial condition by its assert */
  VAMS_OP_EVENT = 16,     /* cross(), above(), timer(), absdelta(): the event is at the point of this evaluation */
  /* ... in the accepted state: it came to be in an earlier solution of this time, and stays (vams_op_keep_event) */
  VAMS_OP_HAPPENED = 32,
  VAMS_OP_CROSSING = 64, /* the site waits for a value to come somewhere: cross(), above(), absdelta() */
  /* cross(), above(), in the accepted state: `b` is the value of the first solution of this time, which a digital value has changed since */
  VAMS_OP_LEFT = 128,
  /* the site's state is of a waveform (idt, idtmod, absdelay, transition, slew, laplace_*, last_crossing), not of events */
  VAMS_OP_DYNAMIC = 4
};
void vams_op_state_copy(vams_op_state* to, const vams_op_state* from);
void vams_op_state_free(vams_op_state* state);
/* A point is to be solved again at the same time, for the digital half has answered (LRM 8.4.5): what has happened at a
 * time stays happened. An event of the solution `next` is one in every further evaluation until the point is accepted. */
static inline void vams_op_keep_event(vams_op_state* accepted, const vams_op_state* next) {
  if (next->flags & VAMS_OP_EVENT) accepted->flags |= VAMS_OP_HAPPENED;
  if ((next->flags & VAMS_OP_CROSSING) && !next->hist_len &&
      !(accepted->flags & VAMS_OP_LEFT)) { /* (absdelta() has a history) */
    accepted->b = next->a;
    accepted->flags |= VAMS_OP_LEFT;
  }
}
/* The point is given up. */
static inline void vams_op_forget_event(vams_op_state* accepted) {
  accepted->flags &= (uint8_t)~(VAMS_OP_HAPPENED | VAMS_OP_LEFT);
}

/* Every operator has this shape.
 *   step      where the evaluation is
 *   acc       the site's state at the last accepted point (acc->valid == 0: there is none)
 *   next      the state this evaluation leaves; the caller copies it to acc on accept
 *   args      the numeric arguments in source order; nargs is how many were written.
 *             An omitted argument (`cross(x, , , , en)`) is passed as NaN.
 *   partials  out, nargs entries: d(result)/d(args[k]). The caller forms the derivative of
 *             the result as the sum of partials[k] * d(args[k]). May be NULL.
 * The result of an event function is 1.0 if the event occurs at this evaluation, else 0.0.
 * Requests to the simulator (next->flags, retry_at, breakpoint) concern this evaluation
 * only: the caller collects them over all sites after the evaluation (the earliest wins). */
typedef double vams_op_fn(const vams_step* step, const vams_op_state* acc, vams_op_state* next, const double* args,
                          uint32_t nargs, double* partials);

/* idt(x [, ic [, assert [, abstol]]])                state: a = the integral, b = x */
vams_op_fn vams_op_idt;
/* idtmod(x [, ic [, modulus [, offset [, abstol]]]]) state: a = the integral, wrapped, b = x */
vams_op_fn vams_op_idtmod;
/* absdelay(x, td [, maxdelay])                       state: hist = (time, x) of every accepted point, b = td frozen
 * at the first evaluation; under step control retry_at of the accepted state = x just after it */
vams_op_fn vams_op_absdelay;
/* transition(x [, td [, rise [, fall [, ttol]]]])    state: a = input last seen, b = output before the first ramp,
 * hist = ramps */
vams_op_fn vams_op_transition;
vams_op_fn vams_op_slew; /* slew(x [, max_pos_rate [, max_neg_rate]])          state: a = the output */
/* last_crossing(x [, dir])                           state: a = x, b = time of the last crossing (-1: none yet) */
vams_op_fn vams_op_last_crossing;
vams_op_fn vams_op_limit; /* $limit(access, ...): the access itself; limiting is left to the solver */
vams_op_fn vams_op_cross; /* cross(x [, dir [, time_tol [, expr_tol [, enable]]]])  state: a = x */
vams_op_fn vams_op_above; /* above(x [, time_tol [, expr_tol [, enable]]])          state: a = x */
vams_op_fn vams_op_timer; /* timer(start [, period [, time_tol [, enable]]])        no state: reads step */
/* absdelta(x, delta [, time_tol [, expr_tol [, enable]]]): a digital process's event, run by the analog half
 * (src/sim/analog_ops.cpp) */
vams_op_fn vams_op_absdelta;
/* Laplace filters (LRM 4.5.11) and Z filters (4.5.12): x, then the two vectors, each as its
 * length followed by its elements (a null vector: length 0), then laplace: eps; zi: T [, tau
 * [, t0]]. zp: zeros, poles as (re, im) pairs; zd: zeros, denominator; np: numerator, poles;
 * nd: numerator, denominator (ascending powers of s, or of 1/z). The coefficients are
 * sampled at the first point (acc->valid == 0); state: hist = the sampled transfer function
 * and the filter's state (src/sim/filters.cpp). Laplace: trapezoidal steps of continuous
 * states, steady state at a static solve. A filter with a pole at DC (s = 0, z = 1) has one more argument,
 * the level y it stands at: a static solve returns y + x, and the caller's equation is y = the result. Z: samples at t0 + kT taken at the first
 * evaluation at or after them, output held (or ramped over tau). */
vams_op_fn vams_op_laplace_zp, vams_op_laplace_zd, vams_op_laplace_np, vams_op_laplace_nd;
vams_op_fn vams_op_zi_zp, vams_op_zi_zd, vams_op_zi_np, vams_op_zi_nd;

/* initial_step, final_step: 1 if this is that point and one of `names` is an analysis
 * that is running (nnames == 0: any analysis). analysis("name", ...): LRM table 4-18. */
int vams_op_initial_step(const vams_step* step, const vams_str* names, uint32_t nnames);
int vams_op_final_step(const vams_step* step, const vams_str* names, uint32_t nnames);
int vams_sys_analysis(const vams_step* step, const vams_str* names, uint32_t nnames);

/* Small-signal sources: 0 in every large-signal analysis (LRM 4.6.3, 4.6.4).
 * ac_stim([analysis [, mag [, phase]]]): in the small-signal analysis `analysis` names
 * ("ac" if empty), mag * cos(phase); else 0. args = (mag, phase), NaN if omitted. */
double vams_op_ac_stim(const vams_step* step, vams_str analysis, const double* args, uint32_t nargs);
/* Small signal (an ac analysis at angular frequency omega): the phasor of ac_stim (1 if it
 * is active in `step`'s analysis: re + j im = mag e^(j phase)), and the frequency response of
 * an operator whose small-signal transfer is not its large-signal partial: d(out) = (re + j
 * im) d(argument 0). `op` is a vams_ac_op; `args` as the operator's own call (`acc`: the
 * site's state at the operating point). omega < 0 asks for the static part only (0 + j0
 * for every such operator). Returns 0 where the operator's partials stand (VAMS_AC_NONE,
 * an idt at omega 0). idt, idtmod: 1/(j omega); absdelay: e^(-j omega td) (td frozen at the
 * first point); laplace_*: H(j omega); zi_*: H(z) at z = e^(j omega T), no hold factor. */
enum vams_ac_op {
  VAMS_AC_NONE = 0,
  VAMS_AC_IDT,
  VAMS_AC_ABSDELAY,
  VAMS_AC_LAPLACE_ZP,
  VAMS_AC_LAPLACE_ZD,
  VAMS_AC_LAPLACE_NP,
  VAMS_AC_LAPLACE_ND,
  VAMS_AC_ZI_ZP,
  VAMS_AC_ZI_ZD,
  VAMS_AC_ZI_NP,
  VAMS_AC_ZI_ND,
  VAMS_AC_IDTMOD
};
int vams_op_ac_phasor(const vams_step* step, vams_str analysis, const double* args, uint32_t nargs, double* re,
                      double* im);
int vams_op_ac_gain(const vams_step* step, uint32_t op, const vams_op_state* acc, const double* args, uint32_t nargs,
                    double omega, double* re, double* im);
double vams_op_white_noise(const vams_step* step, const double* args, uint32_t nargs);
double vams_op_flicker_noise(const vams_step* step, const double* args, uint32_t nargs);

/* $vt(temperature): k T / q. */
double vams_sys_vt(double temperature);

/* ---- the context: what a model does to the world ------------------------------------------- */

typedef struct vams_ctx vams_ctx; /* C++ callers see its fields in vams/sim/context.h */

vams_ctx* vams_ctx_new(void);
void vams_ctx_free(vams_ctx* ctx);
/* The instance as it is before the first point of an analysis: no files, no text, the random sequence restarted. */
void vams_ctx_reset(vams_ctx* ctx);
/* Start of an evaluation at `step`: whatever the previous evaluation printed, wrote or drew
 * since the last accept is discarded. */
void vams_ctx_begin(vams_ctx* ctx, const vams_step* step);
/* End of an evaluation: what $strobe and $fstrobe queued is appended after everything else. */
void vams_ctx_end(vams_ctx* ctx);
/* Begin and end of an evaluation that did nothing but ask for `bound_step` (runtime/vams_batch.c). */
void vams_ctx_quiet(vams_ctx* ctx, const vams_step* step, double bound_step);
/* The evaluation is the solution of its point: files are written to disk, the state is committed. */
void vams_ctx_accept(vams_ctx* ctx);

/* What the simulator tells the model. Strings are copied. */
void vams_ctx_set_names(vams_ctx* ctx, vams_str hier_name, vams_str library_cell); /* %m, %l */
/* "t = 1e-09": named by $finish and the severity tasks */
void vams_ctx_set_report_at(vams_ctx* ctx, vams_str where);
void vams_ctx_set_analysis_name(vams_ctx* ctx, vams_str name);
void vams_ctx_clear_simparams(vams_ctx* ctx);
/* 1, or 0: the simulator told of none */
int vams_ctx_get_simparam(const vams_ctx* ctx, const char* name, double* value);
/* A 64-bit hash of the numeric parameters: contexts that were told the same, in the same order, have the same one. */
uint64_t vams_ctx_simparams_id(const vams_ctx* ctx);
void vams_ctx_set_simparam(vams_ctx* ctx, vams_str name, double value);       /* $simparam */
void vams_ctx_set_simparam_str(vams_ctx* ctx, vams_str name, vams_str value); /* $simparam$str */

/* What the evaluation produced. */
typedef struct vams_outcome {
  /* $finish, $stop were called; fatal: $fatal's exit status (1, or 2 for $fatal(2, ...)), 0 if not called */
  uint8_t finish, stop, fatal;
  uint8_t discontinuity; /* $discontinuity was called */
  uint8_t veto;          /* $discontinuity with a negative degree: this iterate is not a solution */
  uint8_t unknown;       /* a digital value with x or z bits was used (LRM 7.3.2) */
  /* the failure is a function outside its domain: no error at an iterate that is no solution (LRM 4.3.2) */
  uint8_t outside_domain;
  uint8_t no_run;    /* finish was called in an analog initial block (LRM 9.7.1) */
  uint32_t errors;   /* number of $error calls */
  double bound_step; /* smallest $bound_step argument; +inf if none */
} vams_outcome;
vams_outcome vams_ctx_outcome(const vams_ctx* ctx);
vams_str vams_ctx_text(const vams_ctx* ctx);       /* display output, in order; strobes last (after vams_ctx_end) */
vams_str vams_ctx_debug_text(const vams_ctx* ctx); /* $debug output: wanted for every iteration */
vams_str vams_ctx_failure(const vams_ctx* ctx);    /* not empty: the evaluation cannot be used (and why) */
uint32_t vams_ctx_message_count(const vams_ctx* ctx);
vams_str vams_ctx_message(const vams_ctx* ctx, uint32_t index); /* run-time warnings */

/* ---- system tasks: the `systask` op -------------------------------------------------------- */

/* Every task has this shape. `what` selects the variant within the group. */
typedef void vams_sys_task_fn(vams_ctx* ctx, uint32_t what, const vams_arg* args, uint32_t nargs);

/* what = variant | radix << 8, radix one of 'd' 'b' 'o' 'h' (0 is 'd'): $displayb is VAMS_DISPLAY | 'b' << 8. */
enum vams_display_variant { VAMS_DISPLAY = 0, VAMS_WRITE = 1, VAMS_STROBE = 2, VAMS_MONITOR = 3, VAMS_DEBUG = 4 };
/* VAMS_MONITOR with a site number in bits 16..31 of `what` (nonzero): the monitor's check at the
 * end of an evaluation. It prints only when an argument other than a time (VAMS_ARG_TIME)
 * differs from what this site printed last (accepted points only); $monitor's text comes
 * with the strobes. Without a site number, $monitor prints like $display. */
/* What vams_sys_display adds for a constant text without a `%`, already with its line end. */
void vams_ctx_line(vams_ctx* ctx, uint32_t variant, const char* text, uint32_t length);
/* 1: the text call `site` (from 1) added the line it made at the evaluation before: its arguments follow
 * from the card alone. 0: vams_sys_display has to be called next. */
void vams_ctx_new_card(vams_ctx* ctx); /* what the card alone decides may be different from here on */
int vams_ctx_again(vams_ctx* ctx, uint32_t variant, uint32_t site);
vams_sys_task_fn vams_sys_display; /* $display $write $strobe $monitor $debug and their b/o/h forms (LRM 9.4) */
/* $fdisplay $fwrite $fstrobe $fmonitor $fdebug: args[0] is the descriptor (LRM 9.5.2) */
vams_sys_task_fn vams_sys_fdisplay;
enum vams_severity { VAMS_INFO = 0, VAMS_WARNING = 1, VAMS_ERROR = 2, VAMS_FATAL = 3 };
vams_sys_task_fn vams_sys_severity; /* what = vams_severity; for $fatal args[0] is the finish number (LRM 9.7.3) */
enum vams_control { VAMS_FINISH = 0, VAMS_STOP = 1 };
vams_sys_task_fn vams_sys_control; /* what = vams_control; args[0], if given, is what to print (LRM 9.7.1) */
enum vams_file_control { VAMS_FCLOSE = 0, VAMS_FFLUSH = 1 };
vams_sys_task_fn vams_sys_file; /* what = vams_file_control; args[0] is the descriptor */
enum vams_solver { VAMS_DISCONTINUITY = 0, VAMS_BOUND_STEP = 1 };
vams_sys_task_fn vams_sys_solver; /* what = vams_solver (LRM 9.17.1, 9.17.2) */

/* Domain errors (LRM 4.2.4, 4.3.2): a math function outside its domain or a modulus by
 * zero. Returns 1 (and sets the context's failure, which ends the run) if (x, y) is outside
 * the domain of `fn`, else 0. Called before the operation by every evaluation a runner
 * makes (`vera --run`, an emitted testbench executable); not by OSDI or device-library
 * evaluations, which compute values there. */
/* A system task of an analog initial block (LRM 5.2.1, 9.7.1, 9.7.3): calls fn with the
 * report naming "initialization" in place of the time; a $finish, $stop or $fatal, or an
 * $error, it makes is recorded, and vams_ctx_end then drops the evaluation's strobes (no
 * simulation follows) and makes an $error a failure (fatal). */
void vams_sys_initial_task(vams_ctx* ctx, vams_sys_task_fn* fn, uint32_t what, const vams_arg* args, uint32_t nargs);

enum vams_domain_fn {
  VAMS_DOMAIN_SQRT = 0,
  VAMS_DOMAIN_LN,
  VAMS_DOMAIN_LOG,
  VAMS_DOMAIN_LN1P,
  VAMS_DOMAIN_POW,
  VAMS_DOMAIN_ASIN,
  VAMS_DOMAIN_ACOS,
  VAMS_DOMAIN_ACOSH,
  VAMS_DOMAIN_ATANH,
  VAMS_DOMAIN_MOD,
  VAMS_DOMAIN_UNKNOWN /* y: the x and z bits of the discrete value x; an error of a solution, not of an iteration */
};
int vams_sys_domain_error(vams_ctx* ctx, uint32_t fn, double x, double y);

/* $table_model (LRM 9.21): args = (N, mode, M, the N inputs, then mode 0: the file name;
 * mode 1: M arrays, each as its length and elements; last: the control string, "" if
 * omitted). The data source is captured in `next->hist` at the first executed call;
 * partials[3 + k] = d/d input k. A run-time error (a missing file, a bad sample, error
 * extrapolation, a conflicting duplicate point) sets the context's failure. */
double vams_op_table_model(vams_ctx* ctx, const vams_step* step, const vams_op_state* acc, vams_op_state* next,
                           const vams_arg* args, uint32_t nargs, double* partials);

/* ---- system functions with an effect or with string results: the `callop` op of class Impure */

typedef double vams_sys_fn(vams_ctx* ctx, const vams_arg* args, uint32_t nargs);
typedef vams_str vams_sys_str_fn(vams_ctx* ctx, const vams_arg* args, uint32_t nargs);

vams_sys_str_fn vams_sys_sformat; /* $sformat: args[0] is the format, the rest its operands; the text */
vams_sys_str_fn vams_sys_swrite;  /* $swrite: the text $write would print for args */
vams_sys_fn vams_sys_sscanf;      /* args = (input, format): the number of items read; they wait in the context */
vams_sys_fn vams_sys_fopen;       /* args = (name [, mode]): the descriptor, 0 if the file cannot be opened */
vams_sys_fn vams_sys_fgets;       /* args = (descriptor): characters read (the line is item 0), 0 at the end */
vams_sys_fn vams_sys_fscanf;      /* args = (descriptor, format): items read, -1 at the end of the file */
vams_sys_fn vams_sys_feof;
vams_sys_fn vams_sys_ftell;
vams_sys_fn vams_sys_fseek; /* args = (descriptor, offset, whence) */
vams_sys_fn vams_sys_rewind;
vams_sys_fn vams_sys_ferror;            /* args = (descriptor): the error code (the message is item 0) */
vams_sys_fn vams_sys_random;            /* $random, $arandom: a signed 32-bit value. args[0], an integer, is the seed:
                                     the advanced seed is item 0 of the scan list (vams_sys_scan_integer) */
vams_sys_fn vams_sys_rdist_uniform;     /* args = (seed, lo, hi) */
vams_sys_fn vams_sys_rdist_normal;      /* args = (seed, mean, deviation) */
vams_sys_fn vams_sys_rdist_exponential; /* args = (seed, mean) */
vams_sys_fn vams_sys_rdist_poisson;     /* args = (seed, mean); the IEEE 1364 17.9.3 listing's doubles (Table 9-26) */
vams_sys_fn vams_sys_rdist_chi_square;  /* args = (seed, degrees) */
vams_sys_fn vams_sys_rdist_t;           /* args = (seed, degrees) */
vams_sys_fn vams_sys_rdist_erlang;      /* args = (seed, k, mean) */
vams_sys_fn vams_sys_dist_uniform;      /* $dist_* (integer results, IEEE 1364 17.9.2): args = (seed, start, end) */
vams_sys_fn vams_sys_dist_normal;       /* args = (seed, mean, deviation) */
vams_sys_fn vams_sys_dist_exponential;  /* args = (seed, mean) */
vams_sys_fn vams_sys_dist_poisson;      /* args = (seed, mean) */
vams_sys_fn vams_sys_dist_chi_square;   /* args = (seed, degrees) */
vams_sys_fn vams_sys_dist_t;            /* args = (seed, degrees) */
/* args = (seed, k, mean). Every distribution: a mean or count outside its domain (LRM 9.13.2) or an unrepresentable
 * integer draw fails the evaluation */
vams_sys_fn vams_sys_dist_erlang;
vams_sys_fn vams_sys_simparam; /* args = (name [, default]); no such parameter and no default: a failure */
/* args = (name): 1 if a plusarg (simparam string "$plusargs", one per line) starts with it */
vams_sys_fn vams_sys_test_plusargs;
/* args = (format): 1 and the converted rest as item 0 of the scan list, or 0 and no item */
vams_sys_fn vams_sys_value_plusargs;
vams_sys_str_fn vams_sys_simparam_str; /* args = (name) */
/* args = (string, count): the string count times, "" if count <= 0 ({n{s}}, LRM 4.2.13) */
vams_sys_str_fn vams_sys_str_repeat;

/* Item `index` of what the last scan ($sscanf, $fscanf, $fgets, $ferror) read, converted
 * to the type of the variable it is assigned to. Out of range: 0 / "". */
double vams_sys_scan_real(vams_ctx* ctx, uint32_t index);
int64_t vams_sys_scan_integer(vams_ctx* ctx, uint32_t index);
vams_str vams_sys_scan_string(vams_ctx* ctx, uint32_t index);

#ifdef __cplusplus
} /* extern "C" */
#endif
#endif /* VAMS_SIM_H */
