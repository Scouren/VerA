# Analog optimisations and exactness (branch `analog-opts`)

README-ready notes for the work on `src/ir`, `src/lower` and their tests. Six items from
the research report `optimizations.md` (its sections 2.1, 2.2, 3 + 2.12, 2.5, 2.11 and
the front half of 2.6). Everything below was measured on the shared 2-core build
machine (AVX-512 Xeon, GCC 13 `-O2`, LLVM 18), baseline and new binaries run
alternately in the same session, best of several runs. Other agents' builds and fuzz
runs loaded the machine for most of the session (load average 4 to 7 on 2 cores), so
each table says when it was taken, and timings taken under load are not reported as
results.

## What changed

| # | Change | Where | Tests |
|---|---|---|---|
| 1 | The derivative of `pow(x, y)` reuses the power: `y * pow(x, y) / x`. One call to `pow` per power in the source instead of two. | `Tangents::powSlopeBase`, `powSlopeExponent` in `src/ir/autodiff.cpp` | `tests/autodiff/pow.va` (numeric), `pow_kernel.va` (backend), `tests/amir/pow_one_call.va` (FileCheck), unit test `autodiff_calls_pow_once_and_divides_once_per_division` |
| 2 | The tangents of `a / b` share one reciprocal: `(da - db * v) * (1 / b)`. The value stays the IEEE quotient. | `Tangents::of`, case `Div` | `tests/amir/div_reciprocal.va`, `tests/autodiff/division.va`, `division_kernel.va` |
| 3 | The simplifier is exact. `x * 0` and `x + 0` are no longer folded unless a structural proof or the fast-math permission allows it. | `AmirBuilder::simplified`, `AmirBuilder::facts` in `src/ir/amir.cpp`; `FpModel` in `include/vams/ir/amir.h` | unit tests `simplifier_is_exact_for_infinities_nan_and_signed_zeros` (3,000 random programs, with and without the simplifier, at inf, NaN and both zeros), `simplifier_keeps_what_is_not_exact_and_folds_what_is`, `simplifier_folds_with_a_structural_proof`, `simplify_pass_is_exact_unless_given_the_fast_math_permission`, `an_operation_on_constants_is_a_constant_whatever_it_yields`; `tests/amir/simplify.va` |
| 4 | Compile speed: the constant table is hashed past 16 entries; lowering keeps an undo log of assignments instead of copying every variable at every `if`; the value-numbering table of a block releases its memory after a large block. | `AmirBuilder::constant`; `Lowering::assign`, `leaveArm` in `src/lower/lower_amir.cpp`; `ir::Builder::startBlock` in `src/ir/ir_core.cpp` | unit tests `constant_table_is_keyed_by_bit_pattern_at_any_size`, `lowering_merges_exactly_the_variables_an_if_assigned`; numbers below |
| 5 | `?:`, `&&` and `\|\|` evaluate only the selected operand: lowered to control flow like an `if`. | `Lowering::expr`, `Lowering::diamond` | `tests/amir/short_circuit.va`, `tests/autodiff/short_circuit.va`, `short_circuit_kernel.va`, unit test `conditional_operators_evaluate_only_the_selected_operand` |
| 6 | Tangent instructions carry `ir::kTangent` (they may be contracted into fused multiply-adds; the back-end half is described below). Guarded slopes: `sqrt` has slope 0 unless its value is positive; a `pow` slope that is not finite is dropped. | `ir::kTangent` in `include/vams/ir/ir_core.h`, `ir::Builder::emit`, `Tangents::tv`; `Tangents::builtinDerivative`, `finiteOrZero` | unit tests `value_numbering_keeps_the_tangent_flag_only_if_every_request_is_a_tangent`, `autodiff_marks_tangents_and_never_a_model_value`, `guarded_slopes_keep_the_jacobian_finite`; `tests/autodiff/guarded_slopes.va` (golden), `guarded_slopes_kernel.va` (backend) |

Also fixed on the way, each with a test:

* **The derivative of `a % b` ignored `b`.** It is now `da - db * trunc(a / b)`. The
  baseline fails the new `tests/autodiff/division.va` (`autodiff -1, finite difference
  -0.98`).
* **A constant division by zero crashed code generation** (`I(a) <+ 1.0 / 0.0` gave
  "an AMIR value is used before it was emitted" in the baseline). The old simplifier
  left `x / 0` unfolded, and the back end assumes that a value known at compile time is
  a `const`. Every operation on constants is now folded, with the bits the interpreter
  computes (`1 / 0` is `inf`). Pinned by `tests/amir/simplify.va` and
  `an_operation_on_constants_is_a_constant_whatever_it_yields`.
* `RealToInt` in the interpreter and the folder is `std::round`, the same function as
  `llvm.round` in generated code. It was `llround`, which is unspecified for NaN and
  out-of-range values and returned `+0` where generated code returns `-0`.
* Bitwise ops in the interpreter and the folder are defined for every double (NaN is 0,
  large values saturate), so folding `~x` can no longer be undefined behaviour inside
  the compiler.
* `min`/`max` tangents are now the conditional form (`x < y ? dx : dy`), one `select`
  per unknown instead of two multiplies by 0/1 and an add.

Golden files re-blessed after reading the diff: `tests/backend/kernel_plan.{profitable,
all,off}.kernel.golden`. The changes are exactly: `mul -1, x` is `neg x` (and the
`const -1` is gone), the three set-up-time divides by `$vt` are one reciprocal plus a
`neg` and a `mul`, the tangent of `x / 4.0` is `mul x', 0.25`; 62 instructions before
and after, the same binding-time counts, the same packs up to numbering in
`profitable`, 24 of 33 candidates in 8 packs before and after in `all`.
`tests/amir/simplify.va` was rewritten on purpose: it asserted the two folds that are
not exact.

## Exactness rules (for the README, replacing the limit "the simplifier applies x * 0 → 0")

**Values.** The simplifier never changes the bits of a model value. A rewrite is made
only if it gives the bits the interpreter computes for the unsimplified instruction for
every input, infinities, NaN and `-0.0` included (any NaN counts as equal to any NaN).

| Rewrite | Status |
|---|---|
| operation on constants | always folded, with `evalArith` / `evalBuiltin`, which the interpreter uses too |
| `x * 1`, `1 * x`, `x / 1`, `pow(x, 1)` → `x`; `x * -1`, `x / -1` → `neg x`; `neg(neg x)` → `x` | always |
| `x - 0`, `x + -0`, `-0 + x` → `x` | always |
| `select` on a constant; `select` and `phi` with equal arms | always |
| `c ? flag : 0` → `c && flag`, `c ? 1 : flag` → `c \|\| flag` (flag is a comparison or logic result); `x && false`, `x \|\| true`, `x && x`; `v != 0` under a logic op or as a select condition → `v` | always |
| `x + 0`, `0 + x`, `x - -0` → `x` | only with a proof that `x` is not `-0.0` (`-0 + 0` is `+0`), or `FpModel::Fast` |
| `x * 0` → `0` | only with a proof that `x` is finite and not negative (`inf * 0` and `NaN * 0` are NaN, `-1 * 0` is `-0`), or `FpModel::Fast` |
| `x - x`, `x / x`, `0 / x`, `0 - x`, `x == x` | never |

The prover is `AmirBuilder::facts(id)`: a few structural facts (finite, sign bit clear,
not `-0.0`, boolean) for constants, comparisons, logic, bitwise ops, `abs`, `exp`,
squares, sums and products of such values, and `select`/`phi`/`min`/`max` of them. It
is the place where a later range analysis (report 2.12, 2.13) plugs in.

`FpModel::Fast` is a permission, not a default: `PassContext::fp` and the third
constructor argument of `AmirBuilder`. Nothing sets it today (see "Wanted from other
owners").

**Tangents.** A derivative follows one fixed formula per operation (table at the top of
`src/ir/autodiff.cpp`). A tangent that is structurally zero is not an instruction at all
(`kNone32`), so no fold of `t * 0` or `t + 0` is needed: the instruction counts below
confirm it. Two rules keep it that way: the tangent follows the value where the
simplifier replaced an instruction by a constant or by one of its operands, and a
tangent that folds to the constant 0 becomes "no dependence".

| | Formula | Guard |
|---|---|---|
| `a / b = v` | `(da - db * v) * (1 / b)` | |
| `a % b` | `da - db * trunc(a / b)` | |
| `pow(x, y) = v`, d/dx | `y * v / x`; `2 * x` for the constant exponent 2 | at `x == 0`: 1 if `y == 1`, else 0; a slope that is not finite is 0 |
| `pow(x, y) = v`, d/dy | `v * ln(x)` | 0 unless `x > 0` and the slope is finite; only emitted when `y` depends on the bias |
| `sqrt(x) = v` | `0.5 / v` | 0 unless `v > 0` |
| `min`, `max` | the tangent of the operand the value came from | same comparison as the value |

These are VerA's lane rules (report section 3). One deliberate difference: for the
constant exponent 2 the slope is `2 * x`, not `2 * x * x / x`; it is exact, cheaper, and
does not overflow where `x * x` does.

**What is still not exact**, and where:

* A folded math function uses the host's libm; `eval_batch` uses libmvec. They can
  differ in the last bit (report 2.16).
* `--fast-math` still marks every LLVM instruction with all fast-math flags (back end).
  Under it the guards above are not guaranteed: `nnan`/`ninf` make a discarded `0.5 / 0`
  poison.
* A constant domain error (`ln(-1.0)`) folds silently to NaN. VerA makes it an error.
  That needs a row in `diagnostics.def` and a diagnostic sink in the builder; neither
  file is in this branch's scope.
* Real-to-integer conversion rounds but does not saturate, and NaN stays NaN (VerA:
  saturate, NaN gives 0). Changing it means `evalArith` and `KernelFn::inst` together.

## Where to change what (additions for the README section of that name)

* **The derivative of a built-in**: still `builtinDerivative` in `src/ir/autodiff.cpp`.
  It returns the slope the argument's tangent is multiplied by; `builtinTangent` calls
  it once per instruction and argument (not once per unknown). A function whose slope
  can be infinite or NaN at a point of its domain needs a guard there (`sqrt` is the
  model; `finiteOrZero` is the helper). Create instructions with `tv`, `test` and
  `call`, which set `ir::kTangent`, and keep one builder call per statement.
* **The derivative of an op**: `Tangents::of`. Something that is the same for every
  unknown (a reciprocal, a slope) goes through `once(slot, ...)`.
* **A folding rule**: `AmirBuilder::simplified` in `src/ir/amir.cpp` (README line "Folding
  rules, if any, in `AmirBuilder::value`" should name it). The rule must be exact for
  every input, or ask `facts()` or `fp_`. A rule that fires without a constant operand
  also needs its op in `kRuleWithoutConstant` in `AmirBuilder::value`, which is the fast
  path. Then run `unittests`: `simplifier_is_exact_...` builds 3,000 random programs
  with and without the simplifier and fails with the seed and the inputs if a rule is
  wrong. Add a new op to `kBinary` / `kUnary` there.
* **A fact for the prover**: `AmirBuilder::facts`. Only what holds for every input.
* **An operator that must not evaluate an operand**: `Lowering::diamond` in
  `src/lower/lower_amir.cpp` builds the blocks; `HOp::Select` is the model.
* **A statement that assigns variables conditionally** (a loop, a `case`): assign
  through `Lowering::assign` and close each arm with `leaveArm`; never copy `vars`.
* **A pass that rebuilds a module**: `rebuildAmir` carries `kTangent` over and takes the
  `FpModel`; a pass that emits through its own `AmirBuilder` must pass
  `inst.flags & ir::kTangent` to `value` itself.

## Measured: the compiler

Wide models (generator below): one module with N parameters, N variables, N distinct
literals and N/6 `if`s. `vamsc wide.va -w --time --stop-after=opt`, best of 3,
milliseconds, taken before other builds started on the machine.

| N | lower, before | lower, now | opt, before | opt, now |
|---|---|---|---|---|
| 800 | 0.47 | 0.23 | 1.13 | 0.94 |
| 1,600 | 1.39 | 0.43 | 2.92 | 1.73 |
| 3,200 | 4.93 | 0.88 | 9.03 | 3.73 |
| 6,400 | 21.3 | 1.99 | 37.3 | 8.57 |
| 12,800 | 72.4 | 3.69 | 112 | 16.5 |
| 25,600 | 312 | 7.00 | 472 | 32.3 |

Before, both stages grew about 4x for every doubling (quadratic); now about 2x
(linear). At N = 25,600: lowering 45x faster, the passes 15x. The AMIR that lowering
produces (`--passes=none --dump=amir`) is byte-identical to the baseline's for N = 800
and N = 6,400. The table was taken while the machine was quiet, with the branch before
its last refinements; the final binary, re-run under load, gave the same picture
(N = 25,600: lowering 17 ms against 673 ms, the passes 65 ms against 966 ms in the same
minute) and the same identical dumps.

A second shape, one block of N statements followed by N/6 `if`s, is what the
block-table reset is for (`clear()` of the value-numbering table costs its capacity, so
every later block paid for the first one): at N = 25,600 lowering takes 18 ms with the
reset and 49 ms without, the passes 66 ms and 236 ms (baseline: 307 ms and 635 ms). On
the first shape the reset makes no difference.

The standard benchmark (`vamsc-bench --lines 100000 --repeat 5 --codegen-lines 0`,
5,000 small modules) must not get slower for this, and it did not:

| | before | now | how taken |
|---|---|---|---|
| instructions executed, whole run at `--lines 4000 --repeat 1` (callgrind; independent of machine load) | 77.85 M | 78.17 M (+0.4 %) | final binary |
| the same, summed over the lowering, builder, simplifier, autodiff and DCE functions | 28.2 M | 28.5 M (+1 %) | final binary |
| lower, ms (three alternating runs, quiet machine) | 9.4, 10.3, 9.8 | 8.7, 10.6, 9.4 | branch state before the last two refinements (`Tangents::once`, flags through the simplifier) |
| opt, ms (same runs) | 45.7, 40.0, 42.0 | 39.4, 41.5, 41.6 | same |

Wall-clock runs of the final binary were all taken under load (both binaries read 60
to 100 ms for `opt` in the same minute) and say nothing either way; the instruction
counts are the comparison to trust.

The first version of these changes was 15 to 20 % slower on it (a hash table per
builder for five constants, a simplifier call that no longer inlined, slopes rebuilt
through the builder for every unknown). Hence the scan below 16 constants, the fast
path in `AmirBuilder::value`, and `Tangents::once`.

Generator for the wide model:

```python
import sys
n = int(sys.argv[1])
out = ['nature Current; units = "A"; access = I; abstol = 1e-12; endnature',
       'nature Voltage; units = "V"; access = V; abstol = 1e-6; endnature',
       'discipline electrical; potential Voltage; flow Current; enddiscipline',
       'module wide(a, b);', '  inout a, b;', '  electrical a, b;']
for i in range(n):
    out.append(f'  parameter real p{i} = {1 + i % 97}.{i % 10}{i % 7};')
for i in range(0, n, 8):
    out.append('  real ' + ', '.join(f'v{j}' for j in range(i, min(n, i + 8))) + ';')
out.append('  analog begin')
for i in range(n):
    prev = f' + v{i - 1} * 1e-3' if i else ''
    out.append(f'    v{i} = p{i} * V(a, b) + {i}.{(i * 7919) % 1000:03d}e-3{prev};')
    if i % 6 == 5:
        out.append(f'    if (v{i - 1} > {i}.5e-3) v{i} = v{i} + v{i - 2} * {i}.25e-6; else v{i - 3} = v{i - 4} - {i}.75e-6;')
out.append(f'    I(a, b) <+ v{n - 1} + v{n - 4};')
out += ['  end', 'endmodule']
print('\n'.join(out))
```

## Measured: the generated code

Instruction counts, which do not depend on the machine. Over the 22 analog test models
that existed before (kernels as the back end sees them, `--dump=kernel`):

| | before | now |
|---|---|---|
| instructions | 999 | 1,004 |
| `div` | 77 | 57 |
| `pow` | 9 | 5 |

So making the simplifier exact cost nothing in the tangents; the five extra
instructions are the new guards on `sqrt` and `pow`.

Two more models, written for this measurement. `junction`: a depletion charge and two
more powers whose exponents are parameters (`pow(1 - v/pj, 1 - mj)`), two unknowns.
`quotients`: mobility-style quotients with bias-dependent denominators, four unknowns.

| | before | now |
|---|---|---|
| `junction`: calls to `pow` in the kernel | 6 | 3 |
| `quotients`: `div` in the AMIR kernel | 32 | 14 |
| `quotients`: `fdiv` in optimised LLVM IR, `eval` / `eval_batch` | 17 / 32 | 7 / 14 |

Run time, `./model --bench 3000000`, nanoseconds per instance, best of 6, baseline and
new alternating. Taken in the one quiet stretch of the session, with executables built
from the branch before its last compile-speed refinements (the derivative formulas have
not changed since). Timings move by 10 to 20 % between runs on this machine even when
it is quiet.

| Model, options | scalar `eval`, before | now | `eval_batch` (8 lanes), before | now |
|---|---|---|---|---|
| `junction`, default | 43.9 | 47.8 | 17.7 | 14.8 |
| `junction`, `--no-vector-math` | 86.2 | 48.5 | 116 | 73.2 |
| `junction`, `--pack=off` | 84.4 | 43.5 | (27.5) | (10.9) |
| `junction`, `-O0` | 48.6 | 41.4 | 17.0 | 12.7 |
| `quotients`, default | 31.0 | 30.0 | 16.9 | 17.0 |

What this says, including the parts that are not flattering:

* The one-pow derivative halves the time wherever each `pow` is a call of its own:
  without vector math, without packing, and (less) in the batch kernel.
* In the default scalar kernel it measured 9 % slower on this model. The packer had put
  the six powers of the old form into two libmvec calls (4 + 2 lanes); the three powers
  of the new form are one 2-lane call and one scalar call, the same number of calls,
  and each power now carries a divide and a few guard instructions. See "Limits".
* The two `--pack=off` batch figures are in brackets because the batch kernel does not
  depend on `--pack`, yet the baseline read 27.5 there against 17.7 in the default
  build: that pair was disturbed and should not be quoted.
* Fewer than half the divides made no measurable difference on `quotients`, in either
  kernel. The instruction count is the same (200 before, 203 now: 18 divides became
  multiplies and negations), and on this CPU the kernel is not bound by the divider.
  The README's own diode measurement found the 8-lane kernel "dominated by divisions";
  this model does not confirm that for 14 against 32.
* Later attempts to repeat these runs, with the final binaries, were made under a load
  average of 5 to 7 and read two to four times higher for both binaries; they are not
  reported. The README diode table was not re-measured.

## The back-end half of the fused multiply-add (not done here: `src/backend` and `src/ir/codegen_prep.cpp` belong to another branch)

`ir::kTangent` is set by the autodiff pass, survives `simplify`, `dce` and every
`rebuildAmir`, and is cleared when value numbering merges a tangent with an instruction
the model also computes. Two places have to pick it up.

1. `runIfConvert` (`src/ir/codegen_prep.cpp`) re-emits every instruction through its own
   builder and drops the flag. Pass it on in the two re-emitting lines:

       else if (op == AOp::Phi) remap[i] = firstEdge == kNone32 ? a : nb.value(AOp::Select, inst.type, firstEdge, a, bb, origin, inst.flags & ir::kTangent);
       ...
       else if (oi.flags & ir::Pure) remap[i] = nb.value(op, inst.type, a, bb, c, origin, inst.flags & ir::kTangent);

2. `Unit::fp` and `KernelFn::inst` (`src/backend/llvm_codegen.cpp`): give flagged
   `fmul`/`fadd`/`fsub` LLVM's `contract` flag, independent of `--fast-math`
   (`LLVMFastMathAllowContract` is already declared in `backend/llvm_c.h`):

       LLVMValueRef fp(LLVMValueRef v, bool tangent = false) const {
         if (!LLVMCanValueUseFastMathFlags(v)) return v;
         if (opt.fastMath) LLVMSetFastMathFlags(v, LLVMFastMathAll);
         else if (tangent) LLVMSetFastMathFlags(v, LLVMFastMathAllowContract);
         return v;
       }
       auto arith = [&](Build build) { num_[id] = x.fp(build(b, num(in.a), num(in.b), ""), (in.flags & ir::kTangent) != 0); };

   In `KernelFn::pack` a pack is a tangent only if every lane is flagged.

LLVM fuses only when both the multiply and the add carry `contract` and the target has
FMA (`x86-64-v3` and up), so a model value is never fused: it does not carry the flag,
and a tangent `add` whose operand is a model's own product is not fused either. Test to
add with it: FileCheck on `--dump=llvm` that `fmul contract` appears and that the
model's own `fmul` has no flag. The `check: backend` tests compare at 1e-9 relative, so
the one-rounding difference between a fused tangent and the interpreter passes.
`reciprocalDivisors` already keeps the flag (it uses `rebuildAmir`).

## Limits

* **The one-pow derivative and the packer.** Inside one instance the packer puts pairs
  of `pow` calls into one libmvec call, so in the scalar `eval` kernel two powers
  already cost about one; there the saving is small or negative for a model with one or
  two powers, because the guarded quotient adds a divide and three cheap instructions
  per power (numbers above). The batch kernel and every configuration without vector
  math gain. The packer's cost model (`planPacks`, back end) does not know that the
  quotient's `div` pack is worth less than it costs; `--pack=off` was faster than the
  default on the junction model.
* **More blocks.** Each short-circuit operator with something to skip adds three blocks.
  Value numbering works per block (plus the leaves of the entry block), so the CFG form
  repeats values that if-conversion merges again; the kernel is the same as before.
  `ir::dominators` keeps one bit set per block per block (quadratic in blocks); it runs
  in `--verify-each` and in if-conversion.
* **Short circuit is in the analog lowering only.** `lower_dmir.cpp` is unchanged
  (Verilog-2005 allows either). The generated kernels are still branch-free: the
  unselected operand is computed and discarded by a `select`, as for `if`. What changed
  is the IR and the interpreter, which is what report 2.8 (keeping branches) needs.
* **The tangent table is dense**: two tables of unknowns × instructions. The wide model
  has two unknowns; a model that is wide in nets will show it.
* `abs` has slope +1 at 0 (VerA `main`: -1; its newest branch agrees with vamsc on the
  value).
* `./check.sh --sanitize` and the CMake-free `./build.sh` were not run for this branch.
  Clang 18 compiles the changed files without warnings, and a Clang-built `vamsc`
  produces byte-identical output for `--dump=amir` and `--dump=kernel` on all 34 analog
  test sources (68 dumps; instruction numbering does not depend on the C++ compiler).

## Wanted from other owners

1. Back end: the two changes above (FMA).
2. Driver or pass manager: set `PassContext::fp = FpModel::Fast` when `--fast-math` is
   given, if `--fast-math` should also allow `x * 0 → 0` and `x + 0 → x` in AMIR. One
   line in `src/pass/pass_manager.cpp` and one in `compileModels`. Without it
   `--fast-math` affects LLVM only, which is the more conservative reading.
3. Diagnostics: a code for "constant expression outside the domain of a function" /
   "non-finite constant", reported from the constant fold (report 2.12). Needs
   `diagnostics.def`, `docs/diag/` and a `DiagSink` for `AmirBuilder`.
4. README: the limit "The simplifier applies `x * 0 → 0`" is gone; "Folding rules, if
   any, in `AmirBuilder::value`" is now `AmirBuilder::simplified`; the test counts
   (94 unit tests, 136 data-driven tests).
5. Packer: cost the `div` that follows a packed `pow`, or treat `select` and
   comparisons as packable, so that the guarded slopes pack with their powers.
