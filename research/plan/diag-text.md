# Plan: diag-text (TODO L13) and the leftovers of `comp.xfail`

Planner: plan-diag-text, 2026-12-03, tree `cand7` @ 60db6428. No build was run. Every
"measured" number is from the two ready binaries (`vera`, `vera-next`), one fixture at a time,
`--lint` and `--emit-zig -o` (neither spawns zig), compared block by block the way
`tests/differential/comp/judge.zig` compares stderr; the old side's `--run` text was read from
the old-side memo (`~/.cache/zig-*/vera-comp-memo/old`). DRAFT IN PROGRESS below §2's first
cards.

Scope: all 1392 lines of `tests/differential/comp.xfail`. This plan owns the lines whose
difference is diagnostic text, label, note or location, and every line no other plan owns.

Two facts every card relies on:

- **A `--run` stream is transcript first, diagnostics last** (memo entry of
  `spice/limit_fet.va`: `=== limit_fet ===`, the points, then `warning[W0650]`). So a comp line
  whose first difference is inside a diagnostic has an equal transcript, and a line whose
  first difference is a transcript line may hide diagnostic differences behind it.
- `--emit-zig` prints the same diagnostics `--run` does for a `.va` (the codegen-stage codes
  too), so a card's "measured" block comparison holds for the `--run` line. It does not for
  `spice/*.va` (the run compiles the deck's instances): those are routed by the line's own text.

## 1. Coverage

(to be filled by the script; totals so far: diag-text 872, lower-codes 269, vpi 114, drivers 69,
lower-numbers 53, digital 11, lower-digital 4 = 1392)

## 2. Task cards

Order: refused runs and wrong numbers first (D*), then the judge card that clears the most
(Z1), then missing diagnostics (C*, F1, S1), then text (T1-T3).

(cards being written)

## 3. File-conflict order

(to be filled)

## 4. Open questions

(to be filled)
