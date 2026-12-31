The speed gate, the last step of `./check.sh` (tools/vera-bench/gate.h): counts that are the
same whatever else the machine is doing.

| File | Counts |
|---|---|
| `counts-<build type>-<compiler>.txt` | per pipeline stage and kind of design: instructions executed (callgrind; skipped without valgrind) and allocations |
| `digital-<build type>-llvm<version>.txt` | instructions of compiled digital programs, start and 2000 cycles, of 50 steps of the designs in `events/` on the event queue alone, and of small transients, start and 2000 points (tools/digital_speed.py, which takes the file of the build's type and LLVM version and says when there is none) |
| `osdi-<build type>-llvm<version>.txt` | instructions per dc and per transient iterate (eval, `load_*`) of each model in `ir/` through its OSDI library |
| `ir-llvm<version>.txt` | per function of the models in `ir/` and of a ladder of 200 cells: LLVM instructions as emitted, and after LLVM's passes |

    build/vera-bench --check tests/bench              # fails when a count grew by more than 4 %
    build/vera-bench --write-baseline tests/bench     # after a change that is worth its cost: review the diff

The designs are generated (tools/vera-bench/sources.h; `vera-bench --source ladder:500` prints
one). Times are measured by `vera-bench` without these options, and compared by hand:

    build/vera-bench --lines 1000 --lines 100000 -j 2
