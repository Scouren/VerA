# The Verilog kernels, polished and audited

Goes on from `digital3.md`; how the kernels work is in `digital-dod.md` and `digital-cover.md`, which file has what below.

## Wrong results found

| rule (IEEE 1364-2005) | what happened | test |
|---|---|---|
| 11.3: a `<=` writes after all that is active | logic that writes with `<=` and is read by a latch, by logic whose list leaves something out, or by a function that reads more than its arguments: these took the new value (`--run` and programs). Such logic runs by events (`Planner::staysLate`) | `digital_nba_in_logic_kept` |
| 5.1.10, 5.2.2: `0 & x` is 0; only an index that is x writes nothing | a flow's fast form has one flag for "some bit may be unknown". A write at such an index was lost, though the index was known in the end. Now the slow form decides (`FlowBody::offset`, `Use::Write`) | `digital_index_may_be_x` |
| | a clocked block that nobody sees anything of, but with variables of its own, crashed the compiler: a kernel without a field | `digital_kernel_without_registers` |
| 11.4.2 (both orders are legal) | a fused bench woke who waits for a register of the design before who waits for a variable that a clocked block of the bench writes; `--run` has it the other way round | `digital_fused_member_before_cycle` |

## Two questions that have one place now

* **May this logic be evaluated now?** What a unit keeps from its last run is one property of the plan, `Plan::Keep` (nothing, while a selector is
  unknown, a latch, a list that leaves something out). Whoever wants its value although nothing that it waits for has changed asks
  `Kernel::whenWanted`: evaluate it, recall what the component holds, or leave it. `sweepAnew` evaluates all that may be. The kernels ask `Design::keep`'s
  kin (`holds`, `latch`, `listed`, `sticks`).
* **In which order do the logic, the groups and the cycle run?** `include/vams/dig/step_order.h`: `logicSettles`, `groupRuns`, `cycleRuns`, `clashes`. The event
  queue carries them out (`KernelStep`, `src/dig/steps.cpp`), a loop of a bench (`ExpressStep`) and a bench that is one function (`Fuse`) make code
  of them. The fourth bug above was the difference between two of these copies.

## Where what is

| | |
|---|---|
| `src/dig/planner.h` | what the planner knows, and the order of its files: `plan_rewrite`, `plan_nets`, `plan_reads`, `plan_modes`, `plan` (who may share a variable), `plan_order` |
| `src/dig/planrun.cpp`, `steps.cpp`, `cycle.cpp`, `ondemand.cpp`, `fuse.cpp` | running the plan: marks and the sweep; a time step; components in and out; cells on demand; a fused bench |
| `src/backend/digital_cycle.cpp` | which components there are and in which form (`Components`), and the tables for the run time (`Tables`) |
| `digital_lanes.h`, `digital_flow.h` | the two forms of a kernel, each with its files |
| `digital_code.h` | bodies and expressions; `digital_fuse.h`: a bench as one function; `digital_batch.h`: a library's batch |

## `--kind moments`

`tools/digital_moments.py` puts all that ordinary Verilog has side by side and still knows that the standard leaves one result. For every signal it
keeps the moments at which it may change (a phase of the period, a level within the time step), and no process reads what may change when it
wakes. So the event queue alone judges the plan, and `--run` the programs. It found the first three bugs within 1,300 seeds.

## Speed

`tools/digital_speed.py`, Dev: 58 counts, none worse. `obs-rom` start had grown by 9 %: bits of a ROM that nobody reads made an expression of each of its
constants (`Planner::dropDead`); now they are cleared in the constant. The checks in every cycle of a quiet stretch are one mask (`CycleRun::quick`).

**Parity** (`src/backend/parity.h`): `x[3] ^ x[5] ^ ...`, or a loop over the bits of a word, was a test, a flag and an exclusive or for each bit. Now it is one mask
and one count of bits, from five bits of a word on. LLVM's vectorisers tear such tests apart, so a module that has much of it is rewritten before them.
`eccmem` 1,771 -> 977 instructions a cycle; kernels with nothing but such trees 37 to 46 % fewer. What is left of `eccmem` is its corrector, 64 comparisons with one bit
written behind each.

## Left

* Long functions that are still one: the operators of the three code generators (a `switch` with a case per operator), `Gen::body`, `Planner::lowerTristates` and
  `splitVectors`, `Kernel::fuse`, `clockWindow`, `makeRecipe`.
* A first value in a declaration races with an `always` that begins at time 0 (11.4.1): `reg a = 1; wire b = a; always @* y = b;` may leave y at x. The event queue
  and the schedule can differ there; both are legal.
* The lost designs of `digital3.md`, but `eccmem` (above). `obs-tri:32` (2,671 instructions a cycle) spends them in flags of single drivers that LLVM packs and unpacks
  (684 phi, shuffles of `<4 x i1>`); `obs-latch:64` 2,700 of 10,500 in the function that looks for edges.
