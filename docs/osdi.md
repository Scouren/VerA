# OSDI libraries

`vera model.va --emit=osdi` writes a shared library that ngspice, VACASK and other simulators load. This file: how it is made, what a
simulator sees, what the interface cannot say, and how it compares with OpenVAF-reloaded.

    vera a.va b.va --emit=osdi -o lib.osdi             # one descriptor per analog module
    vera-osdi-host lib.osdi --describe                 # a C host that uses the interface alone
    vera-osdi-host model.osdi a=0.9 --limit 3 --noise 1000

## Layers

| | |
|---|---|
| `runtime/osdi_0_4.h` | the structs and constants, compared value by value with the headers of openvaf-r (0.4, 0.5) and ngspice 47 (0.3) |
| `runtime/vams_osdi.h` | how a model lies behind OSDI: a blob for the card, one for the instance (`vams_osdi_layout_of`) |
| `runtime/vams_osdi.c` | the callbacks once in C, over the device contract (`runtime/vams_device.c`) |
| `src/backend/osdi.cpp` and its neighbours `osdi_callbacks.cpp`, `osdi_registry.cpp` | per module: the tables, and `eval` and `load_*` as code of that module; per library: the exported symbols |

A library exports OSDI's symbols and nothing else. `--osdi-version=0.3|0.4|0.5` (default 0.4: ngspice 44 and later and every VACASK
since 0.2 take it). An OSDI callback is not told which descriptor it belongs to, so each module has its own.

## What a simulator should know

* **When a point is accepted.** OSDI has no call for it, except `accept` in 0.5. In a transient a point is accepted when the time moves on; a static analysis
  commits nothing. ngspice sets `CALC_OP` in every evaluation, so that flag says nothing there.
* **Text** (`$strobe`) goes to `osdi_log` for accepted points.
* **`num_states`** counts the cells of `$limit` only; other state lives in the instance.
* **`$limit`** calls the simulator's `pnjlim`, `fetlim`, `limvds` and `limitlog`. A sign behind the function's own arguments turns the voltages into its frame before the call and the result back, for the
  simulators' functions know NMOS and NPN devices only: without it `limvds` holds a PMOS transistor at -0.5 V for good. Then may follow the value that a cold start begins at. `pnjlimds` and `fetlimds`, the
  names that `--emit=core` has for the legs of a transistor ([core.md](core.md)), are the same functions here, each leg for itself. A name that nobody knows limits nothing.
* **A card or instance value the structure depends on** is refused, with the `--param` that builds the other library.
* **Parameter ids**: 0 to n-1 the parameters per instance, n `$mfactor`, then the parameters per model, then op-variables.
* **Instances share** what card, geometry and temperature decide (equal blocks are found by content and counted). OSDI has no call that
  ends an instance; an instance ends when another is set up in its memory.

## What OSDI cannot say

| | |
|---|---|
| event location (`cross`, `above`, `timer`) | a device cannot reject a step and name the time; only `bound_step` |
| `$final_step`, the analysis' name, `(at t = ...)` in messages | no field |
| domain errors | the evaluation gives NaN, as SPICE devices do |
| small signals | G + jωC only. `ddt`, `idt` and `laplace_*` with the card's coefficients are exact (nets of their own, `src/ir/osdi_nets.cpp`); `absdelay`, `zi_*`, `idtmod`, `ac_stim` are not and warn (`VA0907`). `--osdi-absdelay=pade[:n]` replaces the delay by an all-pass of order n |
| digital nets | refused (`VA0902`): a device is analog only |

`vera-test --exe-vs-run` runs every testbench of `tests/` through such a library; the ones that differ for these reasons are listed in
`tests/exe_vs_run.known`. `tools/osdi_ac.py` compares ngspice's ac and transient answers with closed forms.

## Published models: VerA and openvaf-r 0.4

`tools/real_models.py` compiles the models with both compilers, compares currents, charges, admittances and noise at thousands of bias points
(`tools/osdi_compare.c`), and runs op, dc, ac, noise and transient circuits in ngspice 47. The sources are not in this repository.

48 of 49 sources compile (BSIM3, 4, 6, BULK, CMG, IMG, SOI, PSP102, 103, HICUM/L2, MEXTRAM, HiSIM2, HV, SOTB, ASM-HEMT, MVSG, EKV, JUNCAP, diodes); the
other uses `absdelta` in an analog block, which LRM 5.10.3.4 forbids. For most of them nothing differs beyond rounding. Where
something does:

| Model | openvaf-r | VerA, and how it was decided |
|---|---|---|
| HiSIM2, HiSIM_HV | the simplifier loses a subtraction: drain current 3 to 27 times too large | by hand from openvaf-r's own op-variables |
| HiSIM_HV | capacitances of the drift region 0 or wrong; transients stop | ours agree with differences of its charges to 3e-11 |
| BSIM4, weak inversion | drain conductances off by 1e-5 to 1e-1 of the row | differences |
| BSIM6, TNOIMOD=1 | no induced gate noise | the matrices, entry by entry |
| EKV, BSIM6 | `$vt` with the constants of 2010 | the standard's `constants.vams` has those of 2018 |
| diode, HICUM | `limexp` linear above a limit | LRM 4.5.13: the exponential |
| BSIM-CMG | a model default that reads an instance parameter follows the card | LRM 3.4, 6.3: the instance |
| BSIM4 full cutoff, MVSG trap, PSP102 noise when off | both libraries are off or give NaN | the source's own cancellation, kink or 0/0 |

Newton iterations of the ngspice runs agree within a few percent; speed is in [performance.md](performance.md).

Not tested: VACASK itself, other simulators, sources from the CMC and the BSIM group beyond openvaf-r's test set.
