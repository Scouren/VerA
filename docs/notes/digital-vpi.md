# VPI and the last Verilog gaps (branch `digital-vpi`)

Notes of the `digital-vpi` branch, written to be merged into README.md: what was added,
where to change what, the limits, and what the other tracks need to know.

## M1: the remaining Verilog gaps

| What | Where |
|---|---|
| `--std=1364-1995\|1364-2001\|1364-2001-noconfig\|1364-2005\|VAMS-2023`. A 1364 standard makes the input Verilog (`languageFor`), makes its keyword set the default one (as if the file began with `` `begin_keywords "<std>" ``), and refuses a `` `begin_keywords `` set newer than it (VA0111, IEEE 1364-2005 19.11). Without it (or with VAMS-2023) the Verilog-AMS rules for the digital subset apply. | `src/driver/options.cpp`, `PpOptions::std`, `Preprocessor::keywordSetRank` |
| The macro text forms of IEEE 1800-2017 22.5.1: `` `" `` (a string whose formals are substituted), `` `\`" `` (`\"` inside it), ` `` ` (token join). Read under every standard; under `--std=1364-*` warning VA1101 (group `portability`). New tokens `MacroQuote`, `MacroEscQuote`, `MacroPaste`; the text they make is lexed from a virtual file. | `defs/tokens.def`, `src/lex/lexer.cpp`, `Preprocessor::expandCall`, `lexText`, `joinPasted` |
| `__VAMS_ENABLE__` is defined in Verilog-A and Verilog-AMS (LRM 10.5); `` `undef `` leaves it (10.4); `` `define X __VAMS_... `` is refused (10.4, VA1100). It is not a table entry: `isDefined()` and `expandCall` know it, so no file is lexed for it. | `src/pp/preprocessor.cpp` |
| Verilog-AMS 6.5.7.1: a net port joined to a whole net of another size is an error (VA0808) unless `--std=1364-*` (then 12.3.9.2 pads or truncates). | `Sim::bindPortConnections` |
| IEEE 1364-2005 12.8.2: every defparam is resolved again once the hierarchy is complete; a name that now resolves elsewhere (a generate block appeared on its path) is an error (VA0812). | `Elaborator::defparamPath`, `defparamsSeen` |
| `tools/conformance/run.py`: `//@ std` becomes `--std=`, for every language (a `verilog-ams/` fixture under a 1364 standard is run as Verilog). | `at_options`, `std_options` |

Conformance (`--filter verilog/`): 1142 of 1274 pass (+2), and the two refusals without a named
legal twin (`port_width_mismatch_vams_rejected`, `begin_keywords_2005_under_2001_rejected`)
are now `rejected-unverified` instead of `fail`. Also +6 in `ch10_directives` and
`annex_c_analog_subset` (`__VAMS_ENABLE__`), +3 in `verilog-ams/digital` (`--std`).

### Protected envelopes (clause 28): still refused

`` `pragma protect begin_protected `` is reported as unsupported (VA0800)
and the envelope is skipped. To decrypt the suite's ten fixtures
(`verilog/28_protected_envelopes/`, profile in its `known_keys.json`) a tool needs:

* `--protect-keys <file.json>` (run.py: `//@ protect-keys`): the key file's `keys` by
  `key_keyowner`/`key_keyname`, and its `profile` (DES-CBC, IV `1234567890abcdef`,
  PKCS#7 padding, ciphertext without the IV);
* decoders: base64 (`line_length`, `bytes`), historical uuencode (lines plus a zero-length
  terminator, no begin/end), raw;
* DES-CBC (for `data_method` and the session-key `key_method`), and the profile's
  `x-caesar` test method; MD5 and SHA-1 for `digest_block` (over the decrypted bytes);
* key blocks: a session key DES-encrypted under a known key, then the data block under the
  session key; nesting (eight envelopes inside each other); `` `pragma protect reset ``
  restoring the defaults;
* the decrypted text fed to the preprocessor as a virtual file at the envelope's place
  (macros from outside it expand inside it), with source protection: no diagnostic, dump or
  VPI string shows protected text, and objects declared there have `vpiIsProtected` TRUE;
* `viewport` (an object named visible from a protected region), cleartext metadata
  (`author`, `encrypt_agent`, `comment`, ...: accepted and ignored);
* refusals: a decryption or encryption envelope that is malformed, an unlicensed
  `decrypt_license`/`runtime_license` (the license callbacks of 28.3), a key that is not
  in the key file (kept apart from a failed digest).

No cryptographic library is linked today; DES, MD5 and SHA-1 are short enough to write
in-tree (no new dependency), RSA key blocks are not needed by these fixtures.

## M2-M3: the VPI (IEEE 1364-2005 clauses 26, 27; Verilog-AMS clauses 11, 12)

A VPI application is C code built as a shared library and loaded into `vamsc --run`:

    cc -shared -fPIC -I include/vams/vpi app.c -o app.so
    vamsc --run design.v --vpi=./app.so            # repeatable
    vamsc --run design.va --vpi=./app.so --vpi-testbench=app.c

`vlog_startup_routines` (26.2.4) run before elaboration, so the system tasks and functions
they register are known to the elaborator. With an application the transcript is written
to standard output as it happens (interleaved with the application's own `printf`), and
an analog run's transcript goes to standard error (the application owns standard output).

| Layer | File | What |
|---|---|---|
| header | `include/vams/vpi/vpi_user.h` | Annex G: every constant (441, the numbers checked against the suite's `b_G_vpi_user.c` table), the structures, every routine; Verilog-AMS: `s_vpi_analog_value`, `s_vpi_analog_systf_data`, `s_vpi_stf_partials` (`derivative_wrt` and `derivative_to`), `acb*` reasons, `vpiAnalogTime`, `vpiExpStrVal`, the analog object types. Numbers Verilog-AMS leaves open are in the 700s and equal VerA's, so the suite's `p03_vpi_analog.h` redefinitions are identical |
| core | `src/vpi/vpi.h`, `vpi.cpp` | the C entry points (exported from `vamsc` and `vamsc-test` with `--dynamic-list=src/vpi/vpi.dynlist`), `dlopen` of the applications, handles (`vpi::Obj`: a type and three numbers the host gives meaning to), the error status of `vpi_chk_error` (reset by every routine but itself; state `vpiPLI`, a code and a message; `cbPLIError`), the separate string buffers of 27.12/27.14, callback and system task registration, iterators, mcd and printing, user data (of system task and function calls only, 27.13/27.31); `vpi_put_data`/`vpi_get_data` refuse outside save/restart callbacks, which never happen |
| digital host | `src/run/digital_vpi.cpp` | `Sim::VpiHost`: the object model of 26.6 over the elaborated design, values, scheduled puts, the simulator's callbacks |
| analog host | `src/vpi/analog_host.cpp` | the reference runner seen through `RunObserver` (`include/vams/sim/run_observer.h`): nets and branch flows, `vpi_get_analog_value`, the analog time routines, `vpi_get_real(vpiStartTime ...)`, `acbInitialStep`, `acbAcceptedPoint`, `acbFinalStep`, `acbAbsTime`/`acbElapsedTime` (they insert a point into the time grid) |
| tests | `tests/vpi/` | `check: vpi`: `//@ run: app.c` names the applications; vamsc-test builds each with `cc -shared`, runs the `vamsc` binary in a scratch directory and compares standard output (then `--- stderr ---` and standard error) with `<name>.out.golden`. `check.h` is their self-check |

### The digital object model (what `Sim::VpiHost` answers)

* Scopes: module, module array (by name, by index, `vpiLeftRange`/`vpiRightRange`,
  `vpiExpr` as a `vpiListOp`), named begin/fork, task, function, generate scope; full
  names are the design's paths. Time unit and precision; `vpi_get(vpiTimePrecision, NULL)`
  is the simulation's.
* Declarations: `vpiNet`, `vpiReg`, `vpiIntegerVar`, `vpiTimeVar`, `vpiRealVar`,
  `vpiNamedEvent`; arrays as `vpiNetArray`, `vpiRegArray` (also through `vpiMemory`),
  `vpiNamedEventArray`, and integer/time/real arrays as their variable type with
  `vpiArray` TRUE whose elements are `vpiVarSelect`; elements by index and multi-index,
  bits (`vpiNetBit`, `vpiRegBit`) by index, name (`top.bus[3]`) or `vpiBit`. Size,
  vector/scalar, signed, net type, direction, implicit, charge strength, line and file.
* Parameters and specparams (value, local, size), ports and port bits (`vpiLowConn`,
  `vpiHighConn`, index, direction), primitives (`vpiGate`, `vpiSwitch`, `vpiUdp`, terminals,
  `vpiPrimType`, strengths, definition name, delays), continuous assignments (lhs, rhs,
  delays), processes (`vpiInitial`, `vpiAlways`), module paths and timing checks
  (type only).
* Statements on the syntax tree (26.6.27-26.6.38): blocks (`vpiStmt` iteration), assignments
  (`vpiBlocking`, `vpiLhs`, `vpiRhs`, intra-assignment `vpiDelayControl`/`vpiEventControl`),
  if/if-else, case and case items, for (init, condition, increment), while, repeat,
  forever, delay and event controls (the condition: the expression, a `vpiPosedgeOp`/
  `vpiNegedgeOp` operation or a `vpiEventOrOp` list), repeat controls of an
  intra-assignment timing control, wait, event trigger, disable, procedural assign,
  force, release, task calls. A handle is interned: one pointer per object. Expressions are bound on demand: a name is its object; else
  `vpiConstant` (with `vpiConstType`), `vpiOperation` (`vpiOpType`, `vpiOperand`),
  part/bit selects, function calls; `vpiDecompile` is the source text.
* System task and function calls: a call site per (scope, syntax node), so a module
  instantiated twice has two; `vpi_handle(vpiSysTfCall, NULL)` inside compiletf and calltf;
  `vpiArgument` (an empty argument is a `vpiNullOp` operation); arguments are evaluated
  only when read (26.6.19); `vpi_put_value` on a function call sets its value;
  `vpiUserSystf` leads to the registration. compiletf runs once per call site before
  `cbEndOfCompile`; sizetf once per function; a user name takes precedence over a built-in
  (20.4); a task used as a function is an elaboration error (20.3). Built-in system task
  enables are statements of type `vpiSysTaskCall` (with `vpiArgument`), iterated per scope;
  `vpi_handle(vpiActiveTimeFormat, NULL)` is the last `$timeformat` run.

Values (27.14, 27.32): every format (`vpiObjTypeVal` picks int, time, scalar, real or
vector); x/z read as 0 in `vpiIntVal`/`vpiRealVal`; a real to an integer rounds away from
zero; `vpi_put_value` to a variable writes it, to a net overrides the resolved value until
a driver changes, to a named event toggles it; delays `vpiInertialDelay` (removes the
object's other scheduled puts), `vpiTransportDelay` (removes later ones),
`vpiPureTransportDelay`; `vpiReturnEvent` returns a `vpiSchedEvent` (`vpiScheduled`,
`vpiCancelEvent`, freeing the handle keeps the event); `vpiForceFlag`/`vpiReleaseFlag`
through the simulator's force machinery. Refused: a parameter, `vpiStringVal` onto a real,
`vpiStrengthVal` onto a vector.

Callbacks (27.33): `cbStmt` on a statement, a named block or a module (every statement in
it; the start of each statement is recorded at compile time, `Code::starts`), `cbEndOfCompile`, `cbStartOfSimulation`, `cbEndOfSimulation`,
`cbError`, `cbPLIError` (and the other simulator actions, which never happen);
`cbValueChange` on a net, variable, bit, element, array (index = the element) or named
event, with the registered time and value formats; `cbAtStartOfSimTime` (absolute),
`cbAfterDelay`, `cbReadWriteSynch`, `cbReadOnlySynch` (relative), `cbNextSimTime`. Time
callbacks need `vpiSimTime` or `vpiScaledRealTime`. `vpi_remove_cb`, `vpi_get_cb_info`.
The scheduler (`sim/scheduler.h`) has an optional read-write hook for this: read-write
synchronisation is an inactive event (Verilog-AMS 8.5.1), so it runs once Active and
Inactive are empty, before the non-blocking updates. Read-only callbacks run after
`$monitor`, at the end of the slot.

Files (27.22-27.26, Verilog-AMS 12.24): mcd 1 is standard output, 2 standard error, 4 the
log file `vamsc.log` (opened on first write); `$fopen` gives out neither 2 nor 4 when an
application is loaded; `vpi_mcd_open` of a file the HDL opened returns the HDL's mcd;
`vpi_mcd_printf` to a file descriptor writes nothing. `vpi_control(vpiFinish|vpiStop)`
ends the run after the current event.

### Limits

* Not implemented (refused with an error, never ignored): `cbForce`,
  `cbRelease`, `cbAssign`, `cbDeassign`, `cbDisable`, `cbTchkViolation`; `vpi_put_delays`
  of module paths and timing checks; frames (`vpiFrame`), `vpiTimeQueue`, `vpiDriver`/
  `vpiLoad` beyond continuous assignments and gate outputs, UDP definitions and table
  entries, attributes, `vpiInterModPath`, `vpi_control(vpiReset)`, save/restart.
* Analog: an analog block cannot call a system function registered with
  `vpi_register_analog_systf` (analog semantic analysis has no rule for it: the analog
  track's sema would bind such a call and the AMIR machine would call out to
  `Vpi::get().systfs()`; derivtf supplies the partials for the Jacobian);
  `acbConvergenceTest` and `vpiRejectTransientStep` (the reference runner has a fixed
  grid and cannot back up); AC frequency; the mixed-signal runner (`src/mixed/run.cpp`)
  has no VPI host; the VerA banner syntax `*! analysis tran 0 5m` is not the reference
  runner's (`//! analysis tran` + `//! time ...`), and `*! external`, `*! instances`,
  `*! library` have no equivalent.

### Running the suite's VPI applications (not done: needs the user's approval)

The suite's `.c` fixtures are untrusted code: running one means executing it inside
`vamsc`. `tools/conformance/run.py` would have to, per fixture of language `vpi` (a `.c`
file, or a design whose same-stem `.c` names it with `//! design`, which then runs as the
`.c`):

1. Read the `.c`'s `//!` and `//@` lines: `//! design <path>` (relative to the `.c`),
   the verdict lines (`stdout`, `exit`, `reject-run`, `diagnostic`), and the gold files
   `<stem>.expected.txt` (equal to standard output) and `<stem>.expected.stderr.txt`
   (contained in standard error).
2. Build: `cc -std=c99 -shared -fPIC -I <vamsc>/include/vams/vpi -I <fixture dir> <stem>.c
   -o <scratch>/<stem>.so` (the suite's helper headers `p02_check.h`, `b_check.h`,
   `p03_vpi_analog.h` are found beside the source; a build failure is a FAIL, as in
   vera.conf's `compile.vpi`).
3. Run in a scratch directory holding links to the data files the `.c` and the design
   name (as `Runner.run` does today), standard output and standard error kept apart:
   * a `.v` design: `vamsc -x verilog -I <include> -I <dir> --run --vpi=<scratch>/<stem>.so
     [the design's and the .c's //@ options, e.g. --std, --negative-timing] <design>`;
   * a `.va`/`.vams` design: `vamsc -x verilog-a|verilog-ams -I <include> -I <dir>
     -I <stdlib> --run --vpi=<so> --vpi-testbench=<stem>.c <design>` (the ` *! ` banner
     lines of the `.c` become the testbench; `design`, `expect`, `library`, `instances`,
     `external` are dropped).
4. Judge as `judge_output` does for other runs: exit 0 (or `//! exit`), standard output
   equal to `.expected.txt` when there is one, every `//! stdout` text present,
   `.expected.stderr.txt` contained in standard error, `reject-run` = an exit of 1-125.
5. Keep the time and memory limits of other runs; a signal or a timeout is a FAIL. The
   applications call `exit(1)` on their first failed check, so a FAIL's standard error
   names the check.

## For the other tracks

* **Analog / mixed.** `RunOptions::observer` (`sim/runner.h`) sees every accepted point;
  `src/vpi/analog_host.cpp` is the VPI's observer. The mixed-signal runner could pass the
  digital `Sim::VpiHost` and an analog observer the same way. A user analog system
  function needs: sema to accept a `$name` that `Vpi::get().findSystf(name, true)`
  knows (its `sysfunctype` gives the result type), AMIR to call it (an opcode holding the
  registration index and the argument values), and the machine to call `calltf` with a
  `p_cb_data` whose `user_data` is the registration's, read the value put on the call,
  and ask `derivtf` for the partials.
* **Elaborator.** `Elaborator::userSystf` / `userCallSite` (virtual): a client that knows
  registered system tasks and functions binds them as `EOp::SysCall` with
  `a = kUserSys | index`.
* **Driver.** `Options::std`, `Options::vpi`, `Options::vpiTestbench` (`--std`, `--vpi`,
  `--vpi-testbench`).
