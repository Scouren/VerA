# conf-rest: the entries the audits left open

* **Digital values in analog blocks**: `struct Read` in `src/mixed/split.cpp` says what a read is and what its cells are named;
  `mixedValue`, `mixedBits`, `planes` in `src/sema/sema.cpp` give the calls it writes (`$mx$known`, `$mx$bit`, `$mx$word`) their
  meaning. A value is always two planes; `===` and `case` compare them, every other use is an error with x or z in it. Table 7-1
  is taken literally: a signed vector is read as its bits, sign bit 0; only an `integer` keeps its sign.
* A digital port without a discipline is digital (F.2.1 step 4.a) and needs a connect rule on a continuous net. The mixed source of
  `vamsc-bench` was such a design: its loads were connected to nothing. Its counts (`mixed/*`) rise because it now has its 200 connect modules.
* VA0640 (`port-range`, in `kLrmRuleGroups`), VA0641: `src/sema/port_ranges.cpp`, on the source before it is split or flattened.
* Real `%`: `EOp::Mod` with `EF_Real` operands exists only with `elab::Options::analogMath`; compiled code leaves it to the kernel (`vd_eval`).
* Concatenations: 33 to 64 bits are a `Long`; more is VA0902 except as the value of an integer variable. An operand of a replication that
  has an effect is evaluated once (1364 5.1.14).
