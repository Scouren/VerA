# Published compact models, openvaf-r and ngspice 47 (branch real-models)

What happens when the models people use go through vamsc: do they compile, are they the same device as
OpenVAF-reloaded's, do they run in ngspice. `tools/real_models.py` does the whole comparison;
`tools/osdi_compare.c` is the neutral OSDI host it uses.

    tools/real_models.py --vamsc build/vamsc --ext /home/claude/ext --tsv out.tsv      # everything
    tools/real_models.py --models psp103,bsim4 --stages compile,devices,ngspice
    tools/real_models.py --from-tsv out.tsv                                           # the table below
    cc -O2 -Iruntime tools/osdi_compare.c -ldl -lm -o osdi_compare
    ./osdi_compare --at 1,1,0,0 --verbose A.osdi B.osdi                               # one bias, op-vars that differ

The programs and models are outside the tree and stay there (`--ext`: `openvaf04/`, `openvaf05/`,
`ngspice/`, `ngspice-47/`; `--openvaf-src`: the checkout with `integration_tests/`). No model source is in
our tree; the reduced sources in `tests/` and `unittests/test_osdi.cpp` are our own.

## Results

48 of the 49 sources (openvaf-r's 47 integration tests, ngspice's EKV 2.6 and noise resistor) compile
without a flag. The other one, `vams2023_event_funs.va`, calls `absdelta` in an analog block, which LRM
5.10.3.4 allows in an `initial` or `always` block only (VA0318). openvaf-r 0.5 (the binary here) refuses
five of the `vams2023_*` sources that vamsc takes. Of OpenVAF's 97 further test sources vamsc refuses
two that the binary accepts, both outside the LRM: arithmetic on the left of an indirect assignment's `==`
(A.6.10) and `real [0:1] a;`.

How to read the table. `=`: no deviation beyond rounding (1e-8 relative, and what rounding of the
matrix leaves). Device columns: `osdi_compare` at the default card, ngspice's test cards, 6 cards with every
parameter varied by up to 25 %, every integer parameter at 0 .. 3, 27, -40 and 125 C; I, T: terminal currents,
static and of a time step; Y: admittances at 1 kHz and 1 GHz; N: noise correlation matrix. ngspice columns:
the largest deviation of a curve relative to its range, over op, dc sweeps (output, transfer, inverter),
ac and noise of an amplifier, transients (amplifier, five inverters, five-stage ring by its period), with
reltol 1e-6. Iterations: Newton iterations of all these runs.

| Model | compiles | warnings | I, T | Y | N | wrong Jacobians (ours : theirs) of points | op | dc | ac | noise | tran | iterations (ours : theirs) |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| asmhemt | ok | 1 | = | = | = | 0 | 1.4e-16 | 8.3e-16 | 1.3e-15 | 1.0e-13 | 6.5e-10 | 1889 : 1889 |
| bsim3 | ok | 50 | = | = | = | 0 | 0.0e+00 | 1.4e-13 | 1.0e-27 | 0.0e+00 | 2.8e-09 | 5526 : 5526 |
| bsim4 | ok | 219 | = | 2 | 0.47 | 4 : 179 of 2419 | 4.1e-16 | 1.2e-14 | 8.5e-16 | 3.5e-16 | 5.1e-02 | 14712 : 14658 |
| bsim6 | ok | 107 | = | = | 1 | 0 | 0.0e+00 | 5.6e-08 | 1.6e-10 | 8.3e-11 | 3.7e-05 | 11491 : 11239 |
| bsimbulk | ok | 2 | = | 0.019 | 0.02 | 0 | 3.8e-16 | 1.6e-14 | 6.3e-16 | 1.9e-16 | 2.7e-10 | 9284 : 9272 |
| bsimcmg | ok | 0 | 0.1 | 0.083 | 0.15 | 0 | 0.0e+00 | 6.4e-08 | 3.5e-12 | 5.3e-12 | 3.0e-04 | 45816 : 45762 |
| bsimimg | ok | 0 | = | = | = | 0 | 1.8e-09 | 1.5e-08 | 2.0e-11 | 3.6e-11 | 9.0e-07 | 81565 : 81939 |
| bsimsoi | ok | 0 | 2.2e-08 | 1.5 | 0.21 | 0 | 0.0e+00 | 1.3e-07, vamsc stops | 1.6e-11 | 5.9e-10 | 2.9e-02 | 47918 : 46449 |
| ekv | ok | 11 | = | = | = | 0 | 1.1e-15 | 9.1e-15 | 2.9e-16 | 0.0e+00 | 2.8e-04 | 18190 : 18022 |
| ekv_longchannel | ok | 1 | = | = | - | 0 | 0.0e+00 | 6.7e-16 | 5.4e-16 | 5.3e-16 | 9.3e-16 | 1610 : 1610 |
| hisim2 | ok | 0 | = | 6.7e-06 | = | 0 | 4.7e-16 | 1.7e-14 | 0.0e+00 | 0.0e+00 | 1.7e-05 | 20956 : 21026 |
| hisimhv | ok | 1 | 0.0002 | 1.9 | 0.00052 | 0 : 1374 of 1938 | 0.0e+00 | 4.3e-08 | 2.0e-15 | 1.6e-15 | only vamsc, reference stops | 2244 : 2325 |
| hisimhv_n4 | ok | 1 | 0.01 | 1.9 | = | 0 : 1393 of 1943 | 2.5e-15 | 4.3e-08 | 2.0e-15 | 1.6e-15 | only vamsc, reference stops | 2244 : 2325 |
| hisimhv_n5 | ok | 1 | 1 | 1.9 | = | 0 : 1352 of 1938 | 0.0e+00 | 4.3e-08 | 2.0e-15 | 1.6e-15 | only vamsc, reference stops | 2244 : 2325 |
| hisimsotb | ok | 0 | = | = | = | 0 | 0.0e+00 | 6.2e-13 | 9.8e-16 | 7.8e-16 | 6.6e-05 | 11799 : 11786 |
| mvsg_cmc | ok | 0 | = | 2 | = | 0 | 1.9e-15 | 1.0e-13 | 1.8e-15 | 9.2e-13 | 8.1e-10 | 3048 : 3048 |
| psp102 | ok | 10 | = | 0.00062 | = | 0 | 0.0e+00 | 1.0e-14 | 1.2e-15 | 6.2e-16 | 7.8e-07 | 16503 : 16512 |
| psp102b | ok | 10 | = | 0.0016 | = | 0 | 0.0e+00 | 2.7e-14 | 5.0e-16 | 3.2e-16 | 3.0e-08 | 12961 : 12961 |
| psp102e | ok | 10 | = | 0.0016 | = | 0 | 0.0e+00 | 2.7e-14 | 5.0e-16 | 3.2e-16 | 3.0e-08 | 12961 : 12961 |
| psp102_nqs | ok | 11 | = | = | = | 0 | 0.0e+00 | 3.1e-08 | 1.1e-09 | 3.1e-10 | 6.6e-06 | 31669 : 31872 |
| psp103 | ok | 3 | = | = | = | 0 : 8 of 1115 | 0.0e+00 | 3.6e-14 | 6.4e-16 | 2.1e-16 | 9.1e-06 | 72940 : 72986 |
| psp103t | ok | 3 | = | 1.4e-06 | = | 0 : 7 of 923 | 0.0e+00 | 3.6e-14 | 1.1e-15 | 5.3e-16 | 6.8e-06 | 73124 : 72876 |
| psp103_nqs | ok | 4 | 3.6e-08 | = | = | 0 : 7 of 991 | 0.0e+00 | 2.9e-07 | 1.4e-15 | 2.1e-16 | 4.3e-08, - | 16844 : 16897 |
| juncap200 | ok | 3 | = | = | = | 0 | 0.0e+00 | 1.1e-14 | 0.0e+00 | 0.0e+00 | 5.3e-10 | 3857 : 3857 |
| diode | ok | 1 | = | = | = | 0 | 0.0e+00 | 5.4e-16 | 0.0e+00 | 0.0e+00 | 2.8e-11 | 3775 : 3775 |
| diode_cmc | ok | 0 | = | = | = | 0 | 0.0e+00 | 0.0e+00 | 3.3e-16 | 0.0e+00 | 4.3e-11 | 3741 : 3741 |
| hicuml2 | ok | 0 | = | = | = | 0 | 4.6e-15 | 1.4e-14 | 0.0e+00 | 1.9e-23 | 6.1e-10, only vamsc | 1983 : 1983 |
| bjt505 | ok | 0 | = | 1.2e-05 | 1.6e-05 | 0 | 1.3e-11 | 2.2e-07 | 6.0e-13 | 3.3e-13 | 2.8e-05 | 5024 : 4218 |
| bjtd505 | ok | 0 | = | 4e-08 | = | 0 | 1.7e-13 | 5.5e-13 | 1.0e-13 | 6.2e-14 | 8.4e-12 | 4424 : 5366 |
| bjtd505t | ok | 0 | = | 0.0091 | 6.9e-06 | 0 | 6.5e-11 | 5.4e-13 | 1.4e-12 | 5.7e-13 | 1.5e-11 | 3885 : 4981 |
| mextram | ok | 0 | = | = | = | 0 | 1.3e-11 | 3.4e-13 | 1.8e-12 | 1.0e-12 | 2.9e-05 | 5359 : 5999 |
| ekv26_mod | ok | 11 | = | = | = | 0 | 1.1e-15 | 9.1e-15 | 2.9e-16 | 0.0e+00 | 2.8e-04 | 18190 : 18022 |
| resistor_noise | ok | 0 | = | = | = | 0 | 0.0e+00 | 0.0e+00 | 0.0e+00 | 0.0e+00 | 0.0e+00 | 1939 : 1939 |
| amplifier | ok | 0 | - | - | - | 0 | - | - | - | - | - | - |
| cccs | ok | 0 | = | = | - | 0 | - | - | - | - | - | - |
| vccs | ok | 0 | = | = | - | 0 | - | - | - | - | - | - |
| current_source | ok | 0 | = | = | - | 0 | - | - | - | - | - | - |
| resistor | ok | 0 | = | = | - | 0 | 0.0e+00 | 0.0e+00 | 0.0e+00 | 0.0e+00 | 0.0e+00 | 1939 : 1939 |
| math_intrinsics | ok | 0 | = | = | - | 35 : 0 of 252 | - | - | - | - | - | - |
| strings | ok | 0 | = | = | - | 0 | - | - | - | - | - | - |
| vams2023_events | ok | 0 | - | - | - | - | - | - | - | - | - | - |
| vams2023_event_funs | FAIL | 0 | - | - | - | - | - | - | - | - | - | - |
| vams2023_math | ok | 0 | = | = | - | 0 | - | - | - | - | - | - |
| vams2023_rtoi | ok | 0 | - | - | - | - | - | - | - | - | - | - |
| vams2023_string_fun | ok | 0 | - | - | - | - | - | - | - | - | - | - |
| vams2023_transition_tol | ok | 0 | - | - | - | - | - | - | - | - | - | - |

`-`: no such run (language tests, or the simulation fails with both libraries). `only vamsc`, `reference stops`: ngspice gets
through with vamsc's library only. Transients whose time points differ are compared by interpolation, which
leaves 1e-5 to 5e-2 at the edges of the inverter chain; the circuits are the same (compare the iterations).

### What the deviations are

Checked against the model's equations or, for Jacobians, against differences of the library's own residual
(`osdi_compare` does that itself wherever Y differs and counts such points under "wrong Jacobians").
openvaf-r's side:

| Model | openvaf-r | How it was decided |
|---|---|---|
| HiSIM2, HiSIM_HV | `x + y - 0.5e0 * (2.0e0 * a + b)` loses the subtraction: drain current 3 to 27 times too large | the quantity computed by hand from openvaf-r's own op-vars; written as `x + y - (a + 0.5e0 * b)` it agrees |
| HiSIM_HV | capacitances of the drift region 0 or wrong | its charges by differences; ours agree to 3e-11 |
| HiSIM_HV | the defaults of DDLTSLP and DDLTICT are taken for subversion 0 instead of 5 (`VERSION * 10 % 10`, VERSION = 2.5) | LRM 4.2.4; the comparison sets both |
| BSIM4 (ngspice's card, weak inversion) | drain conductances off by 1e-5 .. 1e-1 of the row | 1.38721e-9 against 1.38720e-9 by differences, ours 1.38720e-9; in full cutoff see below |
| BSIM6 (TNOIMOD=1) | the reactive entries of the noise net are dropped: no induced gate noise | the matrices, entry by entry |
| EKV, BSIM6 | `$vt` has k and q of 2010 | 1e-6 .. 8e-6; the constants of 2018 are in the standard's `constants.vams` |
| diode, HICUM | `limexp` is linear above its limit, ours is the exponential of LRM 4.5.13 | only far outside the operating range |
| MEXTRAM, HICUM | an op-var that is a port's current is 0 | `ic = I(<c>)` |
| all with a noise network | the noise net's equation is missing from the residual (its value is 0) | harmless |
| BSIM-CMG and others | a model parameter whose default is an instance parameter follows the model card's value, not the instance's | LRM 3.4, 6.3; ours follows the instance |

`real_models.py` gives openvaf-r rewritten copies of the sources for the first, `$vt` and `limexp`, so that
the rest of these models is compared too.

What is nobody's error, or both's:

* **MVSG, trapselect=1**: the trap's conductance has a kink at V(d,g) = 0 (slopes 9.9e-5 and -1.008e-4); each
  library takes another side. At +-1 mV they are equal.
* **BSIM4 in full cutoff** (Vgsteff 1e-16 V): the gate-to-drain tunnelling conductance multiplies the rounding of
  Vdseff's tangent by Pigcd, of the order of 1e35. Both libraries' value is off by up to 10 % (1e-8 S), each by
  another amount; the currents are right.
* **BSIM4, rbodymod 1 or 2**: this source contributes `V(bi, sbulk) <+ white_noise(...)` after the resistors'
  flows, which makes the five branches a loop of 0 V sources (LRM 5.6.1.3): no solution with either library.
  ngspice's test cards set rbodymod=1; they are compared with rbodymod=0.
* **PSP102** divides by zero in its noise network where a transistor is off, **BSIM6** with RGEOMOD 2 and 3: NaN in both.
* **BSIM-SOI, inverter dc sweep**: neither library gets through (floating body; ours stops at 0.26 V, openvaf-r's at
  0.32 V). HiSIM_HV's transients stop with openvaf-r's library (its capacitances) and run through with ours.
* What is left in the table: BSIM-CMG differs with CGEOMOD=2 only, by the dependent defaults above (with L and
  TFIN on the card instead of the instance nothing differs); BSIM6's N is TNOIMOD=1. The remaining small
  entries are rounding in cutoff or in small resistances: BSIM-SOI, BSIM-BULK (1e-37 A^2/Hz), PSP102, PSP103T,
  HiSIM2, MEXTRAM at 1 kHz (1e-17 F, 1e-14 S), HiSIM_HV's currents (1e-16 A).
* `math_intrinsics` at 0 V: slopes that are infinite there; ours takes 0, openvaf-r's NaN.

Op-vars: a variable that the bias point did not assign shows its last value (LRM 3.2), with openvaf-r 0.

### Defects found in vamsc, all fixed

| Defect | Seen in | Test |
|---|---|---|
| the 0.4 descriptor was 360 bytes, the official one is 352: a library with two modules could not be read | header | test_backend |
| shorts in a chain (d - dm - di) were merged wrongly | ASMHEMT | `ochain`, test_osdi |
| a noise contribution made a potential source a flow source | BSIM4 | `ochain` |
| one noise call in two branches lost its correlation | PSP103, BSIM-BULK | `ocorrelated` |
| `idt` had no small signal in OSDI | PSP nqs | `ointegral` |
| a `ddt` whose contribution depends on the bias became a node charge | EKV | `oswing` |
| states were committed at every iterate (ngspice sets `CALC_OP` always and passes one state vector) | ngspice | life 3 of test_osdi |
| a thermal terminal tied to ground made the matrix singular | HICUM, BSIM-CMG | `ochain` |
| descriptions, units and output variables were lost when a module reads `$mfactor` or has ports in its header | HiSIM2 | `attributes` |
| a card could not set a parameter nothing reads (`LEVEL=69`) | PSP103's card in ngspice | `attributes`, contract_events |
| hundreds of op-vars that are none; aliases, units, natures missing in the descriptor | all | test_backend |
| variables assigned and read under the same condition, or in a loop, were kept in memory | BSIM4, HiSIM | amir/guarded_variables, loops |
| flow unknowns of card-dependent shorts stayed | all | `ochain` (with osdi-speed) |
| parameter defaults shown for an instance were the model's | BSIM-CMG | `dependent` |
| a module with indirect assignments only was "nothing to generate code for" | opamp of OpenVAF's tests | `opamp`, test_osdi |

## Source dialect

Built-in headers answer to `discipline(s)` and `constant(s)` with `.h`, `.va`, `.vh`, `.vams`, `.inc`; a file
of the user's by the written name comes first. `%` takes real operands in constant expressions (LRM 4.2.4)
of Verilog-A(MS). Analog named events work in Verilog-A. What the LRM forbids and every compiler
takes is a warning of the group `lrm`: a string continued with backslash-newline (VA0005), a sign on a
signed operand (`-`NOT_GIVEN` with `-1.0e21`) and a null statement in a block (VA0208). `--strict-lrm` makes
them errors (with main's groups `contribution-net` and `portability`).

## The header

`runtime/osdi_0_4.h` was compared, value by value and offset by offset, with the headers of openvaf-r's tags
osdi_0.4 and osdi_0.4_final, its header of 0.5 and ngspice 47's `src/osdi/osdi.h`. Of the 34 values marked
UNCONFIRMED all were right but two: `LOG_LVL_MASK` is 7, and the descriptor ends with `module_flags` at 344
(352 bytes). No mark is left.

* **ngspice 47 has the header of 0.3.** It loads a library without `OSDI_DESCRIPTOR_SIZE` if that says
  exactly 0.3, and any with the symbol from 0.4 on, of which it uses the members of 0.3 only. Libraries of all
  three versions run in it.
* `--osdi-version=0.3|0.4|0.5`; the default is **0.4**: ngspice 44 and later take it and, by openvaf-r's
  documentation, every VACASK since 0.2 (0.5 only after 0.3.3). VACASK itself was not here to test.
* 0.5 adds natures, `accept`, absdelay and transition tables, `$limit` descriptions, Jacobian values. Ours
  fills natures, inputs, `accept` and Jacobian values.

## What ngspice does

* `CALC_OP` and `CALC_NOISE` are set in every evaluation, `prev_state` and `next_state` are the same vector.
  **When a point is accepted**, therefore: in a transient when the time moves on; a static analysis commits
  nothing; a 0.5 host says so with `accept`. State lives in the instance, `num_states` counts `$limit`
  cells only. (`vamsc`'s own testbench keeps its rule, `docs/notes/backend-lib.md`.)
* `.op`, `.ac` and `.noise` end with an evaluation that asks for the Jacobian without the residual:
  there the text of `$strobe` is printed, once.
* It never merges two connected terminals, or one with ground. A short between them stays a branch; it
  has 1 pOhm in an OSDI library, so that a terminal tied to ground leaves no empty equation.
* It provides `pnjlim`, `limvds`, `fetlim`, `limitlog`; adds `m` for `$mfactor`; handles `dt` and `temp`.
  Unconnected trailing terminals make `num_terminals` of `setup_instance` smaller.
* With `abstol` below what rounding leaves next to a series resistance of milliohms (1e-14 A) convergence is luck,
  for either library: BSIM-CMG's first sweep took 3508 iterations with ours and 482 with openvaf-r's. At
  the default 1e-12 the counts are the same.

## Where to change what

| | |
|---|---|
| a net for correlated noise and `idt` | `src/ir/osdi_nets.cpp` (not with `--testbench-device`: a testbench knows the source's unknowns) |
| what the card alone decides | `CardOnly`, `src/backend/cfg_kernel.cpp` (also variables set under `@(initial_step)`) |
| which variables need memory | `src/lower/assigned.h` |
| the parameters whose value shaped the module | `HParam::compileTime`, `Compilation::shapedByParams` |
| merging, acceptance, text | `runtime/vams_osdi.c`; the same rules in `src/backend/osdi.cpp` (`Direct::eval`) |

## Open

* Sources from the CMC, the BSIM group and VACASK's device library: the user has approved downloads of yosys,
  ngspice and openvaf-r only, so none was fetched.
* absdelay, laplace and zi functions keep their large-signal partials in an OSDI ac analysis (the interface is
  G + j w C); `transition` likewise.
* A port's current in an op-var (MEXTRAM, HICUM) costs an unknown with a full row each.
* `%` on reals in a digital process, and a port range in only one of its two declarations (LRM 6.5.2.2), are with
  the language work.
