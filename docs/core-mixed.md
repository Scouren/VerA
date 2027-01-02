# Digital files: `--emit=core --digital`

A digital design for a circuit simulator that links its devices from LLVM IR text ([core.md](core.md)): an object of its own, with a record of its pins and three entries. The simulator has the time and the circuit; it calls
the digital half at its accepted points, and that runs as in `vera --run`.

A Verilog design is such a file alone. The digital half of a Verilog-AMS design is one too, beside the device that its analog half is: [the second part of this page](#the-digital-half-of-a-mixed-design).

    vera --emit=core --digital --name=adder -o adder.ll adder.v
    zig cc -O2 -c adder.ll
    zig cc ... adder.o <prefix>/lib/vera/libvamscore.a

`runtime/vams_core.h` has the interface in C: the record `vams_core_digital`, a call `vams_core_turn`, and the names `vera_v16_<name>__digital`, `__open`, `__turn`, `__close`. Three hosts in C are examples:
`tests/host/turn_host.c` (four designs behind bridges in small circuits, 2,000 instances on 8 threads), `tests/host/turn_run.c` (a design without a circuit, which prints what `vera --run` prints) and
`tests/host/mixed_host.c` (a small simulator for a mixed design, with the rounds of one time).

## A Verilog design

* `open(path)` makes an instance before time 0; `path` is what `%m` says for the top module, or null. It returns null where there is no memory. `close` ends it. `instance_bytes` of the record says roughly what one takes.
* **`in` and `out` are the pins**: the ports in their order, a vector from its left bound to its right, a bit each: `a b cin s[1] s[0]`. A bit is 0, 1, 2 for z and 3 for x; a `real` port is one number. `in_names`, `in_kinds` and
  their likes say so. What a voltage is as a bit, and a bit as a voltage, is the simulator's.
* **The first call** is at time 0, with the pins as they are then. They have their values before any block runs, so a 1 there is no rising edge. Later a pin changes at the tick at or before `time`, all of a vector at once.
* **After each call** all of `out` is written, and `next` is the time in seconds at which something digital happens next, infinity if nothing will. The next call is at `next` at the latest, or at a point where a pin has changed.
  Calls at other points do nothing.

## What `turn` promises

It is called at an accepted point, never for a refused step, and never on the ladder of `gmin` or of the sources, so nothing digital is ever taken back. It runs everything digital up to `time`.

* **CHANGED**: an `out` is another one than the caller has. The digital half stands still in the middle of its time step (LRM 8.5.1, region 3b). Solve this time again with `out`, and call again at the same `time`. Without CHANGED the time step
  is over, and `$strobe` and `$monitor` have seen the last solution. The bound on rounds is the caller's (100, say); the names of the pins that still change are in `out_names`.
* **Time.** A `time` counts as the tick at or before it. One that is short of a tick by no more than 1e-12 of itself is that tick, but never by more than half a tick. `next` is the number of ticks divided by the ticks of a
  second: 27 ns is 27e-9, to the bit.
* **The same time again** is always allowed. While a time step stands still it goes on. When it is over, an `in` that is another one runs it once more; with the same `in` nothing happens.
* **FINISH, STOP**: `$finish` or `$stop` has run. Every further call answers the same, and `next` is infinity.
* **FAILED**: an error of the design at run time, or a fault of the caller: a `time` later than `next`, or earlier than that of the last call. Then nothing digital is run and the text says which it was. Such an instance can
  only be closed. So with **no memory** left: the call says it in its text, for which it needs none, and `close` gives everything back. No exception leaves the three entries. It has to come through the code of the
  text for that, by the unwinder's tables (`.eh_frame`) that every LLVM writes for it and a linker joins. Code that a JIT compiler puts into memory the library finds no tables of: there the end of memory is the end of the program.
* **Text.** Nothing is printed. `text` has what `$display` and its kin print as records until the next call: a kind, a length (both 32 bits, at any address), the bytes. The kind `TOLD` is a warning or an error of the run, or what `$finish` says.
* **Threads**: different instances from any threads at once; one from one at a time, not always the same. A recursion deeper than the caller's stack allows ends with FAILED, not with a crash.
* **Races.** Where the source leaves an order open (IEEE 1364-2005 11.4.2), the order can be another one than that of `vera --run`, for here somebody outside may write into the design.

Refused by name (`VA0902`): `inout` ports, `$fopen` and what reads files but `$readmemh` and `$readmemb`, `$dumpvars` and its kin, `$save`, `$restart`, `$reset`, `$sdf_annotate`.

**Speed.** The processes are compiled, but a digital file has not the kernels for clocked logic that a whole program has, for somebody outside may look at every step. A clock cycle of a RISC-V system of 430 lines costs about
4 µs, of sixteen small processors together 15 µs (Ryzen 9 3950X).

## The library

The digital kernel is C++. `libvamscore.a` is one object with the kernel, the C++ library and the unwinder in it (`tools/core_library.cmake`), in which only the names that the text calls can be seen. So every C compiler links
it, also one whose own C++ library is another one: `zig cc`, `gcc`, `clang`. A simulator in C++ keeps its own C++ library beside it (`tests/host/turn_cxx.cpp`), and no exception comes out of `open`. For a program that g++ links with
`-static`, add `-Wl,--eh-frame-hdr`: GCC leaves it out there, and without it the library's own exception ends the program. A linker alone will do as well, and so a simulator can make
a shared library of a digital file, open it and close it: `ld.lld -shared --eh-frame-hdr` with the object, `libvamscore.a`, and the `libc.so.6`, `libm.so.6` and loader that the simulator has loaded itself. It needs the C library and its `libm`: glibc 2.35 or later that
of a release, for a library that VerA is built with elsewhere the one of that system. It does not go with musl: nine names are missing there. The text is for LLVM 15 or later, as every text of `--emit=core` is.

An analog device needs no library, and its text is not touched by any of this.

## The digital half of a mixed design

    vera --emit=core --name=adc -o adc.ll adc.vams                      the device
    vera --emit=core --digital --name=adc -o adc_digital.ll adc.vams    its digital half

The device is the analog half of the split ([mixed.md](mixed.md)). Its layout stays as it is: what the digital half gives it are fields, what the digital half reads of it are states, and the lists that say which stand in
the record: `in_states[k]` is the state that `in[k]` is after `accept`, `out_fields[k]` the field that `out[k]` goes into. Such a device has the interface version 16, all others stay as they are.

* **D2A** (a digital value in an analog block): fields. A real number is one. Bits are two fields, their planes (kind 2: 1 or x; kind 3: x or z), each a signed number of 32 bits; a longer vector is cut into pieces of 31. The
  name has the bits that are in it, as they are declared: `top.u.d[30:0]`, whose last one is bit 0 of the number.
* **x and z**: that a *solution* uses one is an error (LRM 7.3.2), unless the source asks with `===` or `case`: every `accept` of such a device writes the state `no_value`, 1 or 0. Read it when a time is over: in the first round
  at time 0 everything is still x. (An evaluation goes on with the plane of the ones.) `VAMS_CORE_NO_STATE`: no solution can.
* **A digital event in an analog block** (`@(posedge clk) s`): a field that is 1 in every further round of its time, and 0 in the `out` of the last call. The device runs `s` where it is 1.
* **A2D** (`V(a)` or an analog variable in a digital process): a state. Where the digital half reads a probe at a tick before the point, `turn` takes the straight line from the point of its last call (LRM 7.3.6.3), as `--run` does.
* **An analog event in a digital process** (`@(cross(...))`): a state that counts. A count that is higher is the event, once, however many rounds repeat it. One that is lower than in the last call is a fault of the caller. It reaches
  the digital half at the tick nearest to the point; if that is later than the point, `next` says so.

### Within one time

The rounds of one time look back at the same step, so `accept` starts from the state **before the point** each time. Chained, `n = n + 1` in an analog block would count the rounds. So what a statement of the source assigns is repeated, and the last solution of
the time is the one that it samples (`if (...) held = V(a)`, a sample of `zi_*`). Two lists say what goes on from a round all the same:

* **`carried`**, after the first round of a time: copy these states from after it to before it. They are the states that hold what a **waveform was** at the last point. That waveform has gone as far as this time with the old fields, and goes on from there over a step that
  vanishes: of `c * ddt(v)` both numbers, the charge and the voltage at which it was last worked out; `slew`, `transition`, `idt` (its `$offset` with a reset), `last_crossing`; the time of that solution, from which they go on (the time of the last point
  itself is not in the list: an event of this time has to happen in every round); and for a `cross` or `above` where that solution has its value, for a digital value that makes it jump over the level from there makes an event. Laplace filters are nets
  and have none.
  Without the list a charge `q = q_before + c (v - v_before)` is wrong if `c` changes: at a constant current into `c * ddt(v)`, where a digital value doubles `c`, v falls back from 10.0 V to 9.5 V. `--run`, which solves once just before the jump, has 10.0 V.
* **`kept`**, with KEEP beside CHANGED: two digital events of one time step want the same analog statement (region 1b). Copy these states from after this round to before it. They are variables that the statement assigns, never one that holds a charge: the compiler
  checks that no state is in both lists.

**What has happened at a time stays happened.** A D2A of round 2 may take away what made an event in round 1, or throw another voltage over another level and take it back in round 3. So after every round, each level of `watch` that is at 0 or above counts as landed for the
rounds that follow: leave its bit in `$landed` set until the time is over. `accept` goes by the bit alone then, each event is there once in the end, in both halves, and a count never falls within one time. `--run` does the same. Put a point at the
level or a little behind it, not before it: a value that hardly moves on from there is before it at the next point, too, and would come to the level once more.

The charges of the rows are the simulator's. The first solution of a time, with the old fields, is accepted for them; each further round goes on from there over a vanishing step.

### Who calls what

| | |
|---|---|
| **time 0**, of every analysis and every point of a `.dc` | `open`. Solve with the fields as the layout gives them, `accept`, `turn` at 0: that runs the initial blocks and the static pass. While CHANGED: again. `next` is later than 0 then |
| **`.op`, `.dc`** | that is all. What waits for a later time never happens. A next point of the sweep is a new instance |
| **into `.tran`** | the instance of the operating point goes on; nobody opens another, or calls `turn` at 0 once more. With `uic`: `open`, then the rounds at 0 with the given start |
| **`.tran`** | the step ends at `next` at the latest. Solve, `watch`, maybe refuse: the digital half knows nothing of it. `accept`, `turn`, rounds while CHANGED. If a round finds no solution, go on from a shorter step behind this time, or end the run. After a round integrate as after `jumped`. With `in_count` 0 calls at `next` are enough |
| **`.ac`, `.noise`** | after the operating point nobody calls `turn`, and the fields stay. A digital value has no small signal |
| **periodic analyses** | refuse a device with a digital half |
| **FINISH, STOP** | this point is the last one: `$final`, as with flag 8 of an evaluation |

An A/D/A loop is rounds at one time. If a D2A change would fall on a step that is refused, nothing has happened yet: `next` is still the same.

Refused by name: a string that goes from one half to the other, more fields than a layout can count (255), a kernel (`--shape`) of such a device. A parameter that the digital half reads is fixed by the compiler (`--param`); `set` answers another value with `VAMS_CORE_STRUCTURE`.

### Held to

`vera-test --exe-vs-run`, route `rounds:`: the device, the digital file and the messages of the designs in `tests/mixed` that have a line `// rounds:`, in the small simulator of `tests/host/mixed_host.c`, print what `vera --run` prints.
`tools/mixed_fuzz.py` writes random designs for the same comparison: ramps into capacitances that change, `slew`, `transition`, levels that digital blocks answer, digital events, timers. Of the seeds 1 to 2000 one differs, in which a crossing lies
10 fs to either side of a tick.
