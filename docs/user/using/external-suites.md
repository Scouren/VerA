# External accuracy suites

VerA's own tests check VerA against values derived by hand from the
standards. The external suites check it against other people's tests and
other people's tools. Where VerA and a reference disagree, one of them is
wrong, or the standard allows both, and the case is listed by name so that
someone can find out which.

Everything here runs from a checkout of the repository, with `build/vera` as
the compiler ([Installing](install.md)). None of these tools is needed to use
VerA.

## The conformance suite

The [VAMS Conformance Suite](https://github.com/Scouren/Conformance-Suite)
holds Verilog, Verilog-A, Verilog-AMS and Annex E tests by clause of the two
standards, and lists of the tests of six other projects. Its harness,
`conform`, runs each test through a tool's command line and judges the exit
status and the transcript. `tools/conformance/suite.sh` runs it with VerA:

```sh
SUITE=/path/to/Conformance-Suite
export SUITE
sh tools/conformance/suite.sh build/vera out.tsv tests/verilog tests/verilog-a tests/verilog-ams tests/spice
sh tools/conformance/suite.sh build/vera out.tsv external/ivtest.manifest
```

The tests of the other projects are git submodules of the suite, and have to
be there for the second form. The file that it writes has a line per test
with its verdict and, where it did not pass, the reason.

| Tests | Pass | Fail | Skipped |
|---|---:|---:|---:|
| the suite's own: Verilog | 1,280 | | |
| ... Verilog-A | 2,056 | 1 | |
| ... Verilog-AMS | 650 | | |
| ... netlists and their devices | 91 | | 13 |
| Icarus Verilog (ivtest) | 1,816 | 17 | |
| sv-tests, the IEEE 1364-2005 part | 130 | | |
| ISP RAS, the examples of IEEE 1364-2005 | 325 | 2 | |
| OpenVAF | 65 | | |
| gnucap-modelgen | 195 | | |
| VA-Models | 92 | | |
| **all 6,733** | **6,700** | **20** | **13** |

(VerA 0.30.0, December 31, 2026, the suite at `2325298`.)

Of the 20, 18 want one of several answers that the standard allows: another
order of the processes at time 0, `x` for an infinity in an integer, exit
status 0 after a memory file with bad contents. What VerA answers there is in
[Implementation-defined choices](implementation.md). The other 2 are examples
of IEEE 1364-2005 that break the standard's own rule on port ranges. The 13
skipped ones are netlists for a circuit simulator, which a compiler does not
read. Each test and its reason:
[`docs/conformance/suite.md`](https://github.com/Scouren/VerA/blob/main/docs/conformance/suite.md).

### A stricter judge

The suite's harness counts every refusal of illegal source as a pass,
whatever the reason. `tools/conformance/run.py` also asks for the reason: the
legal twin of the source, which differs by the mistake alone, must be
accepted, and the first diagnostic must not be "not implemented":

```sh
python3 tools/conformance/run.py --vera build/vera --suite $SUITE --tsv out.tsv \
        --compare docs/conformance/baseline.tsv
```

`--compare` lists the tests whose verdict changed, by name, and the status is
1 if one got worse. [Conformance and performance](../conformance.md) has the
score.

## OSDI libraries in ngspice

```sh
python3 tools/osdi_ac.py --vera build/vera --ngspice ngspice
```

compiles a model with a Laplace filter, a delay or an integral per case, runs
`ac` from 1 kHz to 100 MHz and a transient step in ngspice, and compares them
with the closed forms. The status is 1 if something is off.

`vera-osdi-host`, built with VerA, is a host in C that uses the interface
alone. It shows and evaluates a library without a simulator:

```sh
vera-osdi-host model.osdi --describe
vera-osdi-host model.osdi a=0.9 --limit 3 --noise 1000
```

## Published compact models, beside OpenVAF

`tools/real_models.py` compiles published models (BSIM3, 4, 6, BULK, CMG, IMG
and SOI, PSP102 and 103, HICUM/L2, MEXTRAM, HiSIM2, HV and SOTB, ASM-HEMT,
MVSG, EKV, JUNCAP and diodes) with VerA and with OpenVAF-reloaded 0.4. It
compares the currents, charges, admittances and noise of the two libraries at
thousands of bias points, and runs both in the same ngspice circuits. The
models are not part of the repository.

Of the 49 sources 48 compile; the other uses `absdelta` in an analog block,
which LRM §5.10.3.4 forbids. For most of them nothing differs beyond
rounding. Where something does, it was decided by hand, by differences of the
model's own charges, or by the standard, which model is right; the cases are
in [`docs/osdi.md`](https://github.com/Scouren/VerA/blob/main/docs/osdi.md).

## Netlists in Yosys

```sh
python3 tools/rtlil_yosys.py --vera build/vera --suite tests/rtlil
python3 tools/rtlil_yosys.py --vera build/vera design.v
```

reads what `--emit=rtlil` writes, synthesises it, and proves it equal to what
Yosys' own `read_verilog` makes of the same source. Of 100 random designs all
synthesise; 96 were proven equal, and 4 ran out of time. Without Yosys,
`tools/rtlil_check.py` simulates the netlist beside `vera --run` with a reader
of its own.

## Compiled Verilog beside Verilator

`tools/digital_race.py` runs a design compiled by VerA and by Verilator,
requires the same checksum of both, and compares their speed. The results are
in [Conformance and performance](../conformance.md#speed).

## Reading a FAIL

A FAIL is a question, not a verdict. The reference can be wrong, or two
readings of the standard can both be legal. When you compare two runs,
compare the FAIL *names*, not their count: a count can stay the same while
one case is fixed and another breaks.
