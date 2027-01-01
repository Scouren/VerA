# Conformance and performance

VerA is measured against the
[VAMS Conformance Suite](https://github.com/Scouren/Conformance-Suite). The
suite is tool-neutral: it holds Verilog, Verilog-A, Verilog-AMS and Annex E
tests by language and chapter, and lists of the tests of other projects
(Icarus Verilog, sv-tests' IEEE 1364-2005 subset, the ISP RAS examples,
OpenVAF, gnucap-modelgen, VA-Models).

## Conformance

By the suite's own harness, with the tests of the other projects, **6,700 of
6,733** tests pass, 20 fail and 13 are skipped (VerA 0.30.0, December 31,
2026). [External accuracy suites](using/external-suites.md#the-conformance-suite)
has the table by project, what the 20 want, and the commands.

A judge of VerA's own is stricter. It also asks for the right reason of a
refusal: the legal twin of an illegal source must be accepted. With the suite
at `c7be64c`:

| Language | Tests | Pass |
|---|---:|---:|
| Verilog (IEEE 1364-2005) | 1,274 | 1,273 |
| Verilog-A | 2,065 | 2,044 |
| Verilog-AMS, with Annex E | 739 | 730 |

316 of these passes rest on a table that VerA's authors wrote, because the
suite names no legal twin for the source; the report counts them apart.

Both reports are in the repository, with every test that does not pass and
the reason:
[the suite's view](https://github.com/Scouren/VerA/blob/main/docs/conformance/suite.md)
and [the stricter one](https://github.com/Scouren/VerA/blob/main/docs/conformance/README.md),
with the score by chapter. Two audits go through
[IEEE 1364-2005](https://github.com/Scouren/VerA/blob/main/docs/conformance/ieee1364-audit.md)
and [the LRM](https://github.com/Scouren/VerA/blob/main/docs/conformance/vams-audit.md)
clause by clause.

A test passes when its transcript is right, not when it compiles: `vera
--run` runs the testbench in the source. Compiled programs and libraries are
held to `--run` in turn, byte for byte, by VerA's own tests, which list the
few that differ with the reason.

Compare two runs by test *name*, not by count: a count can stay the same
while one case is fixed and another breaks.

## Speed

All figures are of December 2026, with LLVM 23.1, on two cores of a shared
2.1 GHz Xeon with AVX-512. Times on that machine move by 10 to 20 %. The
conditions, the other tables and how to measure again are in
[`docs/performance.md`](https://github.com/Scouren/VerA/blob/main/docs/performance.md).

### Compiled Verilog

On 119 designs, most of which VerA was not tuned for, with one thread and the
output read in every cycle, VerA is faster than Verilator 5.054 on 100 and
slower on 19; the geometric mean of the ratios is 2.52. On 17 designs that
nobody had tuned for it was 1.15 at first sight, and 1.51 after general
fixes.

It loses on state that stays `x` for ever, a hand-written `clog2`, a ripple
of clocks, value change dumps, a mesh of routers and parity over wide words,
and on designs with delays that have to go through the event queue.

Building a program takes 0.1 to 33 s, mostly under 1 s.

### Compact models

The time of one evaluation of a finished OSDI library over that of
OpenVAF-reloaded 0.4, dc and transient (below 1 VerA is faster):

| Model | one instance | 1,024 instances of one card |
|---|---:|---:|
| HiSIM2 | 0.39 / 0.39 | 0.40 / 0.40 |
| BSIM-CMG | 0.61 / 0.58 | 0.62 / 0.63 |
| PSP103 | 0.74 / 0.71 | 0.67 / 0.66 |
| BSIM-BULK | 0.70 / 0.66 | 0.72 / 0.70 |
| HICUM/L2 | 0.65 / 0.63 | 0.73 / 0.78 |
| BSIM4 | 0.73 / 0.68 | 0.81 / 0.77 |
| BSIM3 | 0.78 / 0.76 | 0.86 / 0.84 |
| CMC diode | 0.83 / 0.81 | 0.98 / 0.96 |
| small diode | 0.45 / 0.89 | 0.72 / 0.96 |

With a card of its own for each of the 1,024 instances the CMC diode is
slower, at 1.1.

Compiling BSIM4 takes 3.5 s of processor time, where OpenVAF-reloaded takes
9.4. 200 small models compile in 5.2 s with two threads, in 0.15 s when
nothing changed and in 0.31 s after an edit of one: the
[object cache](using/cli.md#builds-make-threads-the-cache) keeps the rest.

## What nobody has checked

- No AMD card has run an image of `--gpu`. NVIDIA's have run on one card, an RTX
  3070, with the processor's numbers to the last bit.
- No simulator but ngspice has loaded an OSDI library of VerA's.
- The releases are for Linux on x86-64 and on 64-bit ARM. Every number on this
  page is from x86-64 machines.
