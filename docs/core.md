# The device output: `--emit=core`

A model as LLVM IR text for a circuit simulator that has an LLVM of its own (for the first one: the LLVM 22 inside Zig 0.17.1). Numbers in, numbers out: no library to link but
`fma` where the processor has none, no `malloc`, no thread, no file, no global that is written. It is to replace the contract library ([outputs.md](outputs.md)).

    vamsc --emit=core --name=diode -o diode.ll diode.va
    zig cc -Wno-override-module -target x86_64-linux-gnu.2.17 -mcpu=x86_64_v3 -O3 -c diode.ll

The object has the symbols `vera_v14_<name>__<entry>` and no other. `runtime/vams_core.h` is the interface in C. The text names no machine, no path and no date; the same source
gives the same bytes. Vectors are of 4 doubles at most, which every target splits as it must; `fma` is called by that name, so ask for a processor that has it.

## The entries

| Entry | |
|---|---|
| `layout` | constant data: how many unknowns, rows, charge sites, state cells; the order of `linearize`'s outputs; the noise generators; which unknowns are flows |
| `initialize`, `set`, `set_simparam`, `finish` | a card: doubles without a pointer, copied by `memcpy`. `finish` computes dependent defaults and what the card and temperature decide, and checks ranges; finished again it is the same |
| `value`, `same`, `instance` | a parameter as the model uses it; whether two cards are one; an instance's field by name (`mfactor`) |
| `collapse` | per unknown the lowest one that this card's shorts join it with; a bit for each at ground |
| `dc_pattern` | per row the unknowns its current can depend on, and what the card joins them with |
| `linearize`, `linearize_static` | currents, partials, charges and theirs, times `mfactor`; at an `iterate` the currents carried there. `_static`: the first two |
| `accept` | the state after a point. Nothing else changes it |
| `noise` | per generator its density at 1 Hz, then its exponent |
| `seed`, `limit` | nothing yet: a model with `$limit` is refused |

The evaluating entries return flags: 1 an output is not finite, 2 `$fatal` or an evaluation that failed (its outputs are NaN), 4 limited, 8 `$finish` or `$stop`.

* **Unknowns**: the ports, the internal nets, one per branch flow that is an unknown, one per `ddt` that is no charge of a node. The flow of a branch that the card alone
  switches between a short and a current is none (`directBranches`, as in OSDI libraries).
* **A row has a current** only if something but a charge adds to it. **Charge sites** are the rows' charges; one whose charge is another's with the sign turned shares its site.
* **State** is what a variable keeps from one point to the next and somebody reads there, not each variable that is assigned.
* **Set by name**, letters of any case: `set` parameters and their aliases; `set_simparam` what `$simparam` reads, also in a parameter's default, and `$temperature` in kelvin. Status 1 there: the
  model does not ask for it. Before the simulator says otherwise: 300.15 K, `gmin` 1e-12, `tnom` 27, `reltol` 1e-3, `abstol` 1e-12, `vntol` 1e-6.
* **Every evaluation is a DC analysis's** (`analysis("dc")`), that of `noise` a noise analysis's. Every port counts as connected.
* **Text is dropped**: `$strobe` and its kind say nothing. A card at which the model calls `$fatal` or `$error` with every unknown at 0 is refused by `finish`.
* **Refused by name** (`VA0908`): what needs the run-time library, and `$abstime`, `@(initial_step)`, `@(final_step)`, `analog initial`, `$bound_step`, `ac_stim`, string parameters. An
  unknown `$name` is an error here (`VA0636`), also with `-w`: elsewhere it reads 0.

## How it is made

`src/backend/core.cpp`. The kernels are those a GPU's thread has (`emitGpuLaneKernels`: no run-time library), made by LLVM's builder and printed. The entries are written by hand as IR over
tables (`core_entries.h`), once for every model. `portable` takes out of the print what names a machine or what LLVM 22 does not read (`f0x...`, `+inf`). The whole is
parsed again, verified, and searched for calls without a body.

## Held to

* `vamsc-test --exe-vs-run`: every testbench of `tests/` whose module this output takes, driven through it (`./model --device=core:...`), has the numbers of `--run`.
* `tools/core_compare.py MODEL.va OURS.so THEIRS.so`: a device beside another compiler's on random cards, points and iterates, along accepted points. Against VerA 0.23.0, 200 cards of 20 points:
  `resistor`, `capacitor`, `inductor`, `kinduc`, the four controlled sources and the ideal switch have the same bits; noise differs by 2e-16. On 30 milder cards of 8 points: the currents of
  BSIM-CMG, BSIM-IMG, BSIMSOI DD and FD, HICUM/L2, MEXTRAM, PSP 103 and 104 (also with self-heating), JUNCAP, MOSVAR, ASM-ESD, R2 and R3 agree to 2e-13, L-UTSOI's to 4e-10. Small
  partials differ more (cancellation; not looked into one by one).
