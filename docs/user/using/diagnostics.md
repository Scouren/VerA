# Diagnostics

Every problem that VerA finds in a source has a **code**: `VA` and four
digits. The first two name the stage that found it:

| Codes | Stage | Codes | Stage |
|---|---|---|---|
| `VA00` | lexical (characters, numbers, strings) | `VA09` | internal forms and the outputs |
| `VA01` | preprocessing (macros, `` `include ``) | `VA10` | files |
| `VA02` | syntax | `VA11` | compiler directives |
| `VA03` | names, types, disciplines, declarations | `VA12` | a Verilog design while it runs |
| `VA04` | constant expressions, parameter values | `VA13` | analog hierarchy, SPICE primitives |
| `VA05` | modules and instances | `VA14` | mixed signal, connect modules |
| `VA06` | analog operators, events, system tasks | `VA15` | protected envelopes |
| `VA08` | elaboration of Verilog (IEEE 1364) | `VA16` | netlists for synthesis |

Codes are stable. A code is never renumbered or reused, so scripts and this
book can name one.

## Reading one

```verilog
{{#include ../examples/using/undeclared.va}}
```

```console
{{#include ../examples/using/undeclared.out}}
```

The first line is the code and what is wrong, then come the location and the
source line with the span underlined. `help:` lines suggest a fix, here a
name that is nearly the same, and the last line names the command that prints
the long form. A message may underline a second place, such as an earlier
declaration, and one inside a macro or an included file says how it got
there.

VerA does not stop at the first error, and it reports one mistake once. Where
it knows the repair it offers it as a **fix-it**:

```console
{{#include ../examples/using/fixit.out}}
```

What a *run* of an analog model finds, such as the square root of a negative
number at a solution, has no code: it is a line of the transcript that names
the clause of the LRM, and the exit status is 1. A Verilog design reports
VA1200 (an error, status 3) and VA1201 (a warning) while it runs.

## `--explain`

`vera --explain CODE` prints the rule, an example, and how to fix it:

```console
{{#include ../examples/using/explain.out}}
```

The same texts are files of the repository, in
[`docs/diag/`](https://github.com/Scouren/VerA/tree/main/docs/diag).

## Warnings, and making them errors

A warning does not fail the compilation. The one you will meet first is
VA0315, which finds a misspelled or a forgotten variable:

```verilog
{{#include ../examples/using/unused.va}}
```

```console
{{#include ../examples/using/warn.out}}
```

Every warning belongs to a **group**, and the options name the groups
([below](#the-groups)):

| Option | Effect |
|---|---|
| `-Wno-GROUP` | do not report the group |
| `-Werror=GROUP` | report it as an error |
| `-WGROUP` | report it: for the groups that are off by default, and to undo one of the others |
| `-w` | no warnings |
| `-Werror` | all warnings are errors |
| `-Wextra` | switch on every group that is off by default |
| `--strict-lrm` | `-Werror=` for the four groups about what the standard forbids |

```console
{{#include ../examples/using/deny.out}}
```

`-Wno-GROUP` wins over `-Werror`, and over `-Werror=GROUP` in either order.
An error cannot be switched off: it is a statement about the program, not a
preference.

### The groups

| Group | Codes | What it is about |
|---|---|---|
| `unused` | VA0315 | a variable that is never read |
| `unregistered-systf` | VA0636 | a `$name` that no standard defines and no VPI application registered: it reads 0, or does nothing. An error with `--emit=core` |
| `macro-redefined` | VA0109 | a second `` `define `` of a name |
| `no-top` | VA0505 | nothing to elaborate |
| `hierarchy`, `mixed`, `digital` | VA1304, VA1403, VA0815 | doubtful instances, connections and declarations of analog hierarchies, mixed designs, Verilog |
| `run` | VA1201 | a warning of a Verilog run, such as a file that cannot be opened |
| `limit` | VA0909 | a `$limit` that limits nothing in a device of `--emit=core` ([`$limit`](limit.md)) |
| `core-fixed` | VA0912 | a question to the simulator (`$port_connected`, `$simprobe`, `$xposition` ...) that a device of `--emit=core` answers by itself |
| `discontinuity` | VA0913 | a `$discontinuity` that the simulator of a device of `--emit=core` does not get to know of, because it runs by no event |
| `osdi-ac` | VA0907 | an operator whose small signal OSDI cannot say |
| `gpu` | VA0906 | a module that has no kernel for a graphics card |
| `synth-ignored`, `synth-mismatch`, `synth-latch`, `synth-blackbox` | VA1601 to VA1604 | `--emit=rtlil`: what is left out, where netlist and simulation can differ, a latch, a module without a definition |

Four groups are about source that the standard forbids and that VerA, like
most tools, accepts. `--strict-lrm` makes them errors:

| Group | Codes | What it is about |
|---|---|---|
| `lrm` | VA0005, VA0208 | a string over the end of a line; syntax that the LRM does not have |
| `contribution-net` | VA0639 | a contribution to a net without a discipline |
| `port-range` | VA0640 | a port's range in one of its two declarations only |
| `portability` | VA1101 | something that the chosen standard does not have |

```console
{{#include ../examples/using/strict.out}}
```

A `-WGROUP` after `--strict-lrm` makes that group a warning again.

Six groups are off by default. The standards suggest them ("may issue a
warning"), and good source can trigger them:

| Group | Codes | What it is about |
|---|---|---|
| `input-contribution` | VA0642 | a contribution to a port that is declared `input` |
| `primitive-shadow` | VA0643 | a module that replaces a SPICE primitive |
| `truncation` | VA0819 | a wider value assigned to fewer bits |
| `keyword-region` | VA0112 | a `` `begin_keywords `` that is never closed |
| `undef` | VA0113 | an `` `undef `` of a macro that is not defined |
| `predefined-macro` | VA0114 | a `` `define `` or `` `undef `` of a predefined macro, which has no effect |

## For programs: JSON and one line each

`--error-format=json` prints one JSON object per diagnostic and line, for
editors and scripts, and `--error-format=short` the location, the code and
the message:

```console
{{#include ../examples/using/json.out}}
```

| Field | Content |
|---|---|
| `code`, `severity`, `stage`, `message` | what the first line of the long form says; `severity` is `error` or `warning` |
| `spans` | the places, each with `file`, `line`, `column`, `end_line`, `end_column`, `primary` and `label`. Lines and columns count from 1, and the end is the column after the last character |
| `notes` | the `note` and `help` lines: `kind`, `message`, and a place where they have one |
| `fixits` | a place, the `replacement` text for it, and `applicability`: `machine-applicable` or `maybe-incorrect` |
| `expansion` | the macro calls that the place came out of, innermost first |

New fields may be added; those that are there keep their meaning. All
diagnostics go to standard error in every format.

## Exit status

| Status | |
|---|---|
| 0 | no error; there may be warnings |
| 1 | an error |
| 2 | the options are wrong: a line `vera: ...`, without a code |

[The command line](cli.md#exit-status) has the whole list, with those of a
run. `--error-limit=N` (default 500) is how many errors are kept; the count
at the end is of all.
