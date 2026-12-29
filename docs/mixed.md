# Verilog-AMS: mixed-signal designs

A design with digital behaviour is split right after parsing into an analog and a digital program (`mixed::split`, `src/mixed`; `splitter.h`
says which file has what). Each half goes the way of its language, and a runner lets them exchange values and events.
`VAMS_MIXED_DUMP=1 vamsc x.vams` prints both programs.

```
            connect modules inserted            ┌─ analog program ──> src/hier, src/sema, ... ──> vams::Device ──┐
 syntax ──> src/mixed/connect.cpp ──> split ────┤                                                                ├── src/sim/mixed_runner.cpp
            (7.4 to 7.8, Annex F)               └─ digital program ─> src/elab, src/dig ────────> DigitalHalf ───┘
```

**Why two programs** and not one intermediate form: both kernels exist, each with the rules of its standard, and the split is the one place
that knows about both. A `.vams` file without digital content is not split.

## The links

New tokens stand in a source file of their own, `<mixed>`; every name contains `$`.

| Analog program | Digital program | |
|---|---|---|
| `d$mxd` where `d` is read | `d` | a discrete value in an analog block (D2A) |
| `d$mxa`, `d$mxb` | the two planes of `d` | under `===`, `!==` and in case selectors |
| `if (mx$f<k>) s` for `@(posedge d) s` | `always @(posedge d) mx$n<k> = mx$n<k> + 1;` | a digital event in an analog block |
| `mx$p<k> = V(a);` | `mx$v<k>`, a real | an access function in a digital process (A2D) |
| `@(cross(...)) mx$c<k> = mx$c<k> + 1;` | `mx$a<k>`, an event | an analog event in a digital process |

The analog cells are memory variables of AMIR. The link plan (`MixedLinks`, `include/vams/sim/mixed.h`) is made once by `src/mixed/run.cpp`
and serves `--run`, programs and contract libraries. A discrete value with x or z that a *solution* uses is a run error (7.3.2).

## Disciplines and connect modules (`src/mixed/connect.cpp`)

Bottom-up, a net without a discipline takes one from its lower connections: a continuous one wins; several of one domain need a `resolveto`
rule; `//! discipline-resolution detail` also pushes a continuous discipline down (7.4.4.2). A net used by digital behaviour of its module resolves to a
discrete one. A port whose two sides are of different domains gets the connect module of the unique matching statement: one per parent scope
and net (`merged`) or one per port (`split`), written into the source as an instance. A `wreal` net is a 64-bit net that carries the bits of the real.

## The runner

* An analog solution is **tentative** until the analog time moves on: digital activity at the same time solves the point again from the same
  accepted state. It becomes final (printed, accepted, its values handed over) when the next solve is later, or when it prints, writes or ends the run.
* The analog half solves at the declared times, at every digital change it reads, at its own breakpoints and located events; if a digital
  process reads analog values, also before each digital event.
* The solve that a time slot causes runs inside the slot (8.5.1, region 3b): after its non-blocking updates, before its `$strobe` and `$monitor`.
* An analog event is delivered at the tick nearest its solution, once. No digital state is ever taken back.
* One table owns the files of both halves (9.5.1). An analog evaluation notes what it did to files, and acceptance plays the notes.
* With `//! tolerance` the analog half may refuse its own solution before it tells the digital half. `tests/mixed/tol_relax.vams`: largest relative
  error of the crossing times 1.6e-3 at reltol 1e-3 (180 points), 1.2e-4 at 1e-5 (404).

The driver access functions and receiver segregation (9.22) are in `src/dig/driver_access.cpp` and `src/run/digital_driver_access.cpp`.

## Limits

* An out-of-context declaration that asks for a connect module in one instance of a module and not in another: `VA1402`.
* In an analog block: a hierarchical name for a word or run-time bits of a digital variable whose range depends on a parameter: `VA1400`, `VA1402`.
* `//! sweep` ends with status 77; a sweep of a parameter the structure depends on is refused (run it once per value).
* Gate arrays get no connect module per element. No OSDI library: an OSDI device is analog only.
