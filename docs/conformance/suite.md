# The conformance suite's own harness, and the tests of other compilers

[README.md](README.md) judges the suite with a runner of our own, which also asks for the right reason of a refusal. This page is the other view: the harness of
[Scouren/Conformance-Suite](https://github.com/Scouren/Conformance-Suite) as it is, over its own tests and over the sources it takes from six other projects.

    SUITE=/path/to/Conformance-Suite sh tools/conformance/suite.sh build/vera out.tsv tests/verilog tests/verilog-a tests/verilog-ams tests/spice
    SUITE=/path/to/Conformance-Suite sh tools/conformance/suite.sh build/vera out.tsv external/ivtest.manifest

| Tests | Pass | Fail | Skipped |
|---|---:|---:|---:|
| the suite's own: Verilog | 1,273 | | |
| ... Verilog-A | 2,049 | 1 | |
| ... Verilog-AMS | 646 | | |
| ... netlists | 84 | | 20 |
| Icarus Verilog (ivtest) | 1,816 | 17 | |
| sv-tests, the Verilog part | 130 | | |
| ISP RAS, 1364-2005 | 325 | 2 | |
| OpenVAF | 65 | | |
| gnucap-modelgen | 195 | | |
| VA-Models | 92 | | |
| **all 6,715** | **6,675** | **20** | **20** |

(VerA 0.24.0, December 31, 2026; the suite after `0e39405`, without the tests that asked for what no clause asks: "What was wrong in the suite" below.)

None of the 20 is a fault: 18 want one of several answers that the standard allows, 2 are examples of the standard that break its own rule. What VerA does there, and what the standard says, is in
[standard.md](../standard.md). `suite.tsv` is the list, to compare a later run with.

| Tests | They want | VerA |
|---|---|---|
| ivtest `pr243`, `pr1002a`, `pr3064375`, `br991a`, `pr1662508` | Icarus' order of the processes at time 0, or of two that wake at one moment | Verilator's; it prints what we print for `pr1002a`, `pr3064375` and `br991a` |
| ivtest `cast_int` | x for an integer of an infinity | 0 |
| ivtest `array_index_real_fail` | a real index of an array refused | rounded |
| ivtest `queue_stat` | x for a statistic of a queue that has no value yet | 0 |
| ivtest `readmem-error` | exit status 0 after a file with bad contents | 3 |
| ivtest `monitor4`, `fmonitor2` | a line of the old `$monitor` and one of the new in the same time step | the new one's |
| ivtest `fscanf_u`, `fscanf_u_warn`, `fscanf_z`, `fscanf_z_warn` | `%16u` as 16 bits; -1 where a file ends in the middle of a variable | the width says nothing; what is there, the rest 0 |
| ivtest `br_gh127c`, `br_gh127f` | a port that is driven from the wrong side as an `inout` | a warning, the other way the standard has |
| `integer_conversion_saturates` | more than 32 bits in an `integer` | 2147483647 |
| ispras `test_12_03_07_1`, `test_17_08_00_1` | `output net_r;` beside `wire [64:1] net_r` | refused, as 12.3.3 has it |
| 20 skipped | decks of a netlist language (13), a testbench line that `--run` has not (7) | not ours to run, and ours to build |

## What was wrong in the suite

| Tests | What they asked for | Now |
|---|---|---|
| `timer_changed_effectful_*` (5), `numeric_string_*width_rejected` (4), `reject_clog2_wide_*` (4), `rng_count_range_rejected`, `native_wide_index_bound_limit`, `prim_connect_vector_terminal_rejected`, `probe_in_continuous_assign_refused` | the refusal of legal source: by their own headers a limit of VerA 0.23 | deleted |
| `display_argument_runs` | `$sformat` with several format strings; it takes one (LRM 9.5.3) | deleted |
| `user_declared_electrical` | `electrical` declared by the source, beside the one of an included file | one line added |
| `bit_conversions` | 64 bits in an `integer` | without the variable |
| ivtest `always3.1.*` (15), `br1000` | the text of an error of VerA 0.23 | any error |
| ivtest, 20 tests | Icarus' way to print a real without a format or with `%d`; rules of SystemVerilog in a source that is run as 1364-2005 | left out, each with the clause that is silent |
| ivtest `scanf4` | `?` in a number read as x | as z (1364-2005 3.5.1) |
| ivtest pv_wr_fn_vec4; VA-Models `bsim6`, `bsimbulk*`, OpenVAF `bsimbulk`; OpenVAF `begin_keywords`; gnucap `dump_disciplines.0` | illegal source accepted: `function reg`; a string over the end of a line; a discipline nobody declares | a refusal |
| gnucap dump_evt | a net without a discipline in Verilog-A | run as Verilog-AMS, which has them |
| sv-tests `5.6.4--compiler-directives-pragma` | `pragma protect end` without a `begin` | left out |
