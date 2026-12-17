Benchmarks are generated, not stored: `vamsc-bench` writes synthetic Verilog-A of the
requested size in memory and times every pipeline stage on it.

    build/vamsc-bench --lines 1000 --lines 100000        # report
    build/vamsc-bench --write-baseline tests/bench/baseline.txt
    build/vamsc-bench --check tests/bench/baseline.txt --max-regression 25

A baseline is specific to the machine that recorded it, so `baseline.txt` is not part of
the repository: record one on the CI machine. When it exists, `check.sh` compares
against it and fails on a slowdown of more than 25 %.
