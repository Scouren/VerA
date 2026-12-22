# conf-ams: audit against the Verilog-AMS LRM

Results: docs/conformance/vams-audit.md. Design changes are in the notes of their area (mixed.md,
analog3.md). For README.md:

* `tests/lrm/`: programs per LRM clause, run by `vamsc-test` (check `cases`) and through every
  compiled route in `check.sh` (`--cases exe|lib|osdi`).
* In a mixed design, `//! acdyn`, `//! acstim`, `//! noise` and `//! frequencies` work, and an analog
  block may read digital objects by hierarchical name.

Additions to the contract (`runtime/vams_model.h`; the layout is unchanged): status bits
`VAMS_STATUS_UNKNOWN`, `VAMS_STATUS_NO_RUN` and `VAMS_STATUS_DOMAIN`.

Rule for the mixed split: a digital value reaches the analog program only through a cell the link
plan names. A form the split does not know must end in a diagnostic. Dropping it, or reading the
low 32 bits, gives a plausible wrong number, and the bugs of this audit were mostly of that kind.
