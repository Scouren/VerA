# The conformance suite's own harness, and the tests of other compilers

[README.md](README.md) judges the suite with a runner of our own, which also asks for the right reason of a refusal. This page is the other view: the harness of
[Scouren/Conformance-Suite](https://github.com/Scouren/Conformance-Suite) (`0e39405`) as it is, over its own tests and over the sources it takes from six other projects.

    SUITE=/path/to/Conformance-Suite sh tools/conformance/suite.sh build/vera out.tsv tests/verilog tests/verilog-a tests/verilog-ams tests/spice
    SUITE=/path/to/Conformance-Suite sh tools/conformance/suite.sh build/vera out.tsv external/ivtest.manifest

| Tests | Pass | Fail | Skipped |
|---|---:|---:|---:|
| the suite's own: Verilog | 1,273 | 1 | |
| ... Verilog-A | 2,049 | 16 | |
| ... Verilog-AMS | 646 | 2 | |
| ... netlists | 84 | | 20 |
| Icarus Verilog (ivtest) | 1,795 | 58 | |
| sv-tests, the Verilog part | 130 | 1 | |
| ISP RAS, 1364-2005 | 325 | 2 | |
| OpenVAF | 63 | 2 | |
| gnucap-modelgen | 193 | 2 | |
| VA-Models | 88 | 4 | |
| **all 6,754** | **6,646** | **88** | **20** |

(VerA 0.24.0, December 31, 2026.) Of the 88 one is ours to mend, `gate_instance_hierarchy_shadow_fail`, and one a choice of ours, `begin_keywords`. The others ask for more than the standard or
for something else, or for one of several ways that it leaves open.

`suite.tsv` is the list of the 88, to compare a later run with.

A failure is not a fault by itself: a test can want more than the standard says, or something else. Every one that is left was looked into; the lists say who is right and why.

## The suite's own tests

| Tests | They want | Verdict |
|---|---|---|
| `timer_changed_effectful_*` (5), `numeric_string_*width_rejected` (4), `reject_clog2_wide_*` (3), `native_wide_index_bound_limit`, `prim_connect_vector_terminal_rejected`, `probe_in_continuous_assign_refused` | a refusal | **The test**: legal source. Their own headers name the refusal a limit of VerA 0.23, not a rule |
| `integer_conversion_saturates` | that 1e300 becomes the largest integer | **Open by the standard**, as its own header says: ours gives another value |
| `bit_conversions` | 64 bits in an `integer` | **The test**: `$realtobits` gives 64 bits (LRM 9.11), an `integer` holds 32 |
| `user_declared_electrical` | `electrical` declared by the source itself | **The test**: its `check.vh` includes `disciplines.vams` unless `DISCIPLINES_VAMS` is defined first, which the test forgets. With that line it passes |
| `display_argument_runs` | `$sformat` with several format strings in one list | **The test**: `$sformat` takes one format string (LRM 9.5.3: "only its second argument"); only `$display` and its like take more |
| 20 skipped | decks of a netlist language (13), a testbench line that `--run` has not (7) | not ours to run, and ours to build |

## Sources of other projects

| Tests | They want | Verdict |
|---|---|---|
| ivtest `always3.1.*` (15), `br1000` | the text `E1100` of VerA 0.23 for a loop that never lets time go on | **The test**: we refuse them as well, as `VA1202` |
| ivtest `br960a` to `d`, `br1029a`, `b`, `delay_var`, `localparam_type`, `parameter_type`, `pr1701890`, `pr584`, `pr1985582`, `pr1703120`, `pr2792897`, `br_gh1591a` to `c` | Icarus' way to print a number: `1.00000` for a real without a format, `-0` or `inf` for `%d` of a real, 600 digits | **The test**: the standard gives `%g` and leaves the rest open (1364-2005 17.1.1) |
| ivtest `decl_before_use1`, `3`, `5`, `no_timescale_in_module`, `pv_wr_fn_vec4` | rules of SystemVerilog | **The test**: it is run as 1364-2005 |
| ivtest `pr243`, `pr1002a`, `pr3064375`, `br991a`, `pr1662508` | Icarus' order of the processes at time 0, or of two that wake at one moment | **Open by the standard** (11.4.2: any order). Ours is Verilator's ([digital.md](../digital.md), time 0), which prints what we print for `pr1002a`, `pr3064375` and `br991a`; `pr1662508` counts on `clk = 0` at time 0 being no `negedge`, which by Table 9-2 it is |
| ivtest `cast_int`, `queue_stat`, `array_index_real_fail`, `readmem-error`, `monitor4`, `fmonitor2` | x for an integer of an infinity; x for a statistic without a value; a real index refused; exit status 0 after a file with bad contents; a second line of a `$monitor` | **Open by the standard**: ours gives 0, 0, rounds the index, ends with status 3, prints one line a time step |
| ivtest `scanf4`, `fscanf_u*`, `fscanf_z*`, `fread` | `?` read as x; unformatted data in units of another width; the bits of a register that `$fread` does not reach | **The test** for `?`, which is z (1364-2005 3.5.1); else open by the standard |
| ivtest `br_gh127c`, `f` | a port that is written from the wrong side, turned into an `inout` | **Open by the standard** (12.3.8: turned, or a warning): ours warns |
| ivtest `gate_instance_hierarchy_shadow_fail` | that the name of a gate hides a module instance from `i.p` | **Ours**: accepted with the outer instance; nobody writes it |
| ispras `test_12_03_07_1`, `test_17_08_00_1` | the standard's own example of 12.3.7, signed on one side only | **The standard contradicts itself** (12.3.3); refused |
| sv-tests `5.6.4--compiler-directives-pragma` | `pragma protect end` without a `begin` | **The test**: no envelope begins there (clause 28) |
| VA-Models `bsim6`, `bsimbulk*` (4), OpenVAF `bsimbulk` | a string that goes on over the end of a line | **The test**: refused by LRM 2.6 (1364-2005 3.6), by which the suite itself refuses BSIM3 and BSIM4. Only with `-Werror=lrm`; else it is a warning |
| OpenVAF `begin_keywords` | that `` `begin_keywords "1364-…"`` frees the analog keywords in a `.va` file | **Ours, on purpose**: such a file would lose `analog` |
| gnucap `dump_disciplines.0`, `dump_evt` | nets of a discipline that nobody declared, or of none | **The test**: refused by LRM 3.6 |
