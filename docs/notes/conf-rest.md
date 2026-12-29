# conf-rest: the entries the audits left open

* **Digital values in analog blocks**: `struct Read` in `src/mixed/splitter.h` (read in `discrete_reads.cpp`) says what a read is and what its cells are named;
  `mixedValue`, `mixedBits`, `planes` in `src/sema/four_state.cpp` give the calls it writes (`$mx$known`, `$mx$bit`, `$mx$word`) their
  meaning. A value is always two planes; `===` and `case` compare them, every other use is an error with x or z in it. Table 7-1
  is taken literally: a signed vector is read as its bits, sign bit 0; only an `integer` keeps its sign.
* A digital port without a discipline is digital (F.2.1 step 4.a) and needs a connect rule on a continuous net. The mixed source of
  `vamsc-bench` was such a design: its loads were connected to nothing. Its counts (`mixed/*`) rose because it now has its 200 connect modules (`hier` 38.0M to 268.2M
  instructions); finding the drivers of each net on demand (`src/dig/driver_access.cpp`) took that to 69.4M, about 0.35M per pair from 200 to
  2,000 pairs. `insertConnectModules` itself is linear (about 92,000 per pair). `mixed800/*` in the gate shows growth. Only the Dev counts are recorded.
* VA0640 (`port-range`, in `kLrmRuleGroups`), VA0641: `src/sema/port_ranges.cpp`, on the source before it is split or flattened.
* Real `%`: `EOp::Mod` with `EF_Real` operands exists only with `elab::Options::analogMath`; compiled code leaves it to the kernel (`vd_eval`).
* Concatenations: 33 to 64 bits are a `Long`; more is VA0902 except as the value of an integer variable. An operand of a replication that
  has an effect is evaluated once (1364 5.1.14).
* **Top-level modules**: `designTops`, `testbenchTop` (`src/hier/design_tops.cpp`). A run joins every top into the flat module of the one its testbench
  lines are of (`Flattener::joinDesign`); the others keep their full path as prefix. In a mixed design the link plan does the same (`joinedTops`).
* **Left limit**: `Mixed::leftLimit`, `solveAgain`, `restart` (`src/sim/mixed_runner.cpp`). At a digital event the point `kRestart` of the step
  before it is solved with the old values and accepted without output; the event's own time follows as a short step. Waveform filters
  (`transition`, `slew`) commit their states apart from the rest (`VAMS_STATE_COMMIT_WAVEFORMS`). An OSDI instance is 16 bytes larger.
* **Scopes in the analog VPI**: `AnalogHost::insts_` has module instances, generate blocks and named blocks alike; everything keyed by an instance
  (prefix of the flat names, declarations) works for all three. `Compilation::flatOrigins` says which scope an analog block of the flat module
  is from. In a mixed design a module or generate block is the digital half's object; named blocks of analog blocks come from the analog half.
* **Frames**: `Frame::caller` is set only when an application is loaded. A variable of a frame is `Obj::frame` + the variable; while it is read or
  written the kernel's `curFrames` is that frame alone (`InFrame`).
* **Save and restart, what it costs** (not built): the kernel image (`src/dig/image.cpp`, 350 lines) describes the design, not the run. The state of a run is
  about thirty more structures: values, waiters, threads with their frames (shared between forked threads), the event queue, forces, monitors,
  timing checks, module path and switch state, the plan's marks and the components' tiles, files with their positions, VPI objects and callbacks
  by number. Estimate: 600 to 800 lines and a test per structure for digital `--run`; compiled programs can use the same if both have the same
  layout version. A mixed run also needs the analog states, solver history and breakpoints: about half as much again. An application's own data
  can only be saved by it (`vpi_put_data`). Annex C is informative, so this waits for a user who needs it.
* **Lint groups**: `kQuietGroups` (`include/vams/diag/diagnostic.h`). Ask `diags.asks(id)` before working a warning out.
