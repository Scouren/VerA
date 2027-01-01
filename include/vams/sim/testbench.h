// The testbench a source file carries in its `//!` comment lines: the operating points
// at which `vera --run` evaluates the model. The vocabulary is that of the VAMS
// Conformance Suite (docs/conformance/README.md, "How the suite says what it expects").
//
// A directive is a line that, after trimming blanks, starts with `//!`. Lines are read
// from the raw text of the root source file, before preprocessing. The first word is
// the keyword; an unknown keyword is an error, so a typo cannot silently test nothing.
//
// Part of `vamssim`: the standard library only. The parsed Testbench is plain data, so a
// program that carries its testbench in another form can fill one in directly.
#pragma once
#include <cmath>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

#include "vams/sim/device.h"
#include "vams/sim/step_control.h"

namespace vams {

// An unknown named by a directive: `a`, `V(a)`, `x[a]` (the potential of a net),
// `I(a,b)`, `I(a)` (the flow of a branch) or `I(<p>)` (the flow into a port).
struct TbUnknown {
  enum Kind : uint8_t { Potential, Flow, PortFlow } kind = Potential;
  std::string a, b;  // b is empty for one-argument forms
  std::string text;  // as written, for messages
};
struct TbBinding {
  TbUnknown unknown;
  std::vector<double> values;  // bias: one value; sweep, wave: a list
  uint32_t line = 0;
};
struct TbParam {
  std::string name;
  std::vector<double> values;  // param: one value; psweep: a list
  uint32_t line = 0;
};
enum class TbPrint : uint8_t { Residual, None };
// `acdyn (row,col) f= re= im= [tol=]`: the frequency-dependent part of the small-signal
// admittance d residual[row] / d x[col] at f (what ddt, idt, absdelay, laplace and zi add to
// the static linearization). `acsol (x[,y]) f= re= im= [tol=]`: the small-signal solution
// x (or x - y) at f; it implies `frequencies f` (ours, not VerA 0.23's). `acstim (row,col) [name=] [mag=] [phase=]`: an
// ac_stim source on the branch (row, col): its phasor enters the residual of row, and leaves that of col.
struct TbAcRow {
  std::string row, col, head, text, name = "ac", fText;
  double f = 0.0, re = 0.0, im = 0.0, tol = 0.0, mag = 1.0, phase = 0.0;
  bool tolGiven = false;
  uint32_t line = 0;
};

// `noisesol V(p[,n]) [input=UNKNOWN] [f=F psd=S [inpsd=S]] [total=V] [rtol=R]`: the noise at an output, solved
// from all generators at each frequency (`analysis noise`), referred to an input, and integrated over the sweep.
struct TbNoiseSol {
  std::string head;         // as written, up to the first blank
  std::string p, n, input;  // unknowns; n empty: against ground
  double f = NAN, psd = NAN, inpsd = NAN, total = NAN, rtol = 1e-6;
  std::string fText;
  uint32_t line = 0;
};

// `noise kind(row,col)#source [name=] [white=] [flicker=] [ef=] [corr=k:v]... [rtol=]`: one
// noise generator the device exports at the operating point (VerA 0.23's form, in its order); `noise
// none`: there is none. The runner checks each one against Device::noise.
struct TbNoise {
  std::string text;
  uint32_t line = 0;
};

struct Testbench {
  std::vector<TbParam> params, psweeps;
  std::vector<TbBinding> biases, sweeps, waves;
  // The sweep columns in source order (`sweep` and `psweep` interleaved). The last one varies fastest.
  struct SweepColumn {
    bool parameter;  // of psweeps, else of sweeps
    uint32_t index;
  };
  std::vector<SweepColumn> sweepOrder;
  const std::vector<double>& valuesOf(SweepColumn c) const {
    return c.parameter ? psweeps[c.index].values : sweeps[c.index].values;
  }
  const std::string& nameOf(SweepColumn c) const {
    return c.parameter ? psweeps[c.index].name : sweeps[c.index].unknown.text;
  }
  bool solve = false;
  std::vector<double> times;  // empty: one point at t = 0
  // `//! frequencies f1, f2, ...` with `analysis ac`: after each operating point (solved as
  // the ac analysis's operating point, ac_stim 0) the small-signal solution at each frequency.
  std::vector<double> frequencies;  // (also `//! acsweep dec|oct|lin N F1 F2`, as SPICE's .ac)
  std::vector<TbAcRow> acdyn, acstim, acsol;
  std::vector<TbNoise> noise;
  std::vector<TbNoiseSol> noiseSols;
  // `//! abstol NAME = v, ...`: the tolerance the device publishes for an unknown (LRM
  // 3.6.1.2) or a ddt() output `ddt$k` (4.5.3); one `abstol[NAME]` verdict each.
  std::vector<std::pair<std::string, double>> abstols;
  // `//! meta KIND NAME [desc="..."] [units="..."]` / `//! meta none`: the rows the device
  // publishes (LRM 2.9.2); metaNamed when any meta line was given.
  std::vector<std::string> meta;
  bool metaNamed = false;
  // `//! limit [UNKNOWN = v, ...] -> [UNKNOWN = v, ...][, converged = 0|1]`: the iterate the
  // runner goes on from when `old` (the bias with the entries before `->`) was evaluated last
  // and the bias is proposed next, and whether the model let `old` be the solution
  // ($discontinuity(-1), LRM 9.17.1). One verdict per entry after `->`.
  struct Limit {
    std::vector<TbBinding> old, want;
    int converged = -1;  // -1: not asked
  };
  std::vector<Limit> limits;
  std::vector<TbBinding> seeds;  // `//! seed`: where a cold start begins
  double temperature = 300.15;
  bool analysisSet = false;
  AnalysisKind analysis = AnalysisKind::Dc;
  std::string analysisName;
  std::vector<std::string> plusargs;
  TbPrint print = TbPrint::Residual;
  StepOptions step;  // `//! tolerance`: the time step follows the error (sim/step_control.h)
  // Directives the runner does not implement yet (`noise`, `acdyn`, ...): each asserts
  // something about the model, so a run that skipped one must not count as a pass.
  std::vector<std::string> unsupported;
  bool any = false;  // the file has at least one testbench directive
};

struct TbError {
  uint32_t line = 0;
  std::string message;
};

// `source` is the text of the root file. Harness-only directives (`lrm`, `checks`,
// `reject`, ...) are accepted and ignored.
std::expected<Testbench, TbError> parseTestbench(std::string_view source);

// "1.5", "1e-4", "2k", "100n": a C floating literal, or digits followed by one scale
// factor of LRM 2.6.2 (T G M K k m u n p f a).
bool parseTbNumber(std::string_view text, double& out);
// A noise_table file (LRM 4.6.4.3): (frequency, power) pairs. False: `why` names what is wrong.
bool readNoiseTable(const std::string& file, std::vector<std::pair<double, double>>& points, std::string& why);

// Appends the `//! abstol` and `//! meta` verdicts of `tb` about `device` to `out`. False
// with `why` when the device cannot publish what a directive asks.
bool publishedChecks(const Device& device, const Testbench& tb, std::string& out, std::string& why);

// `//! param NAME__ = v` sets simulation parameter NAME (LRM 9.15) in `table`.
// The table of kPublishedSimParams (sim/device.h) for a run of `module`.
std::vector<SimParam> publishedSimParams(double timeUnit, double timePrecision, const std::string& module);
void applySimParamOverrides(const Testbench& tb, std::vector<SimParam>& table);
inline bool isSimParamOverride(const std::string& name) {
  return name.size() > 2 && name.ends_with("__");
}

}  // namespace vams
