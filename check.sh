#!/bin/sh
# Build everything and run every test suite. Run this after every change to the compiler.
#
#   ./check.sh              release build, all suites
#   ./check.sh --sanitize   the same under AddressSanitizer + UndefinedBehaviorSanitizer
#   ./check.sh --sanitize-quick   two minutes of it (and the build): for a change to src/dig, src/run,
#                           src/pp, src/elab, src/vpi or runtime
#   ./check.sh --dev        a faster-to-build -O1 compiler in build-dev/ (for iterating)
#   ./check.sh --bless      also rewrite the expectation files from the current output
#                           (then review `git diff tests/` like any other change)
#   VAMS_BUILD_DIR=build-clang CC=clang CXX=clang++ ./check.sh
#                           another compiler, in a build directory of its own
#   VAMS_RESUME=1 ./check.sh   leave out what passed already with these binaries, tests and
#                           tools (after an interruption)
set -e
cd "$(dirname "$0")"
dir=${VAMS_BUILD_DIR:-build}
cmake_args="-DCMAKE_BUILD_TYPE=Release"
bless=""
quick=""
sanitized=""
for arg in "$@"; do
  case "$arg" in
    --dev) dir=${VAMS_BUILD_DIR:-build-dev}; cmake_args="-DCMAKE_BUILD_TYPE=Dev" ;;
    --sanitize | --sanitize-quick)
      dir=${VAMS_BUILD_DIR:-build-sanitize}; cmake_args="-DCMAKE_BUILD_TYPE=Debug -DVAMS_SANITIZE=ON"
      sanitized="--sanitized"
      [ "$arg" = --sanitize ] || quick=yes ;;
    --bless) bless="--bless" ;;
    *) echo "usage: ./check.sh [--dev] [--sanitize] [--sanitize-quick] [--bless]"; exit 2 ;;
  esac
done
# The object cache of the compilers the checks run (docs/backend.md): in the build
# directory, not the user's. A second run compiles only what changed.
export VERA_CACHE_DIR="${VERA_CACHE_DIR:-$PWD/$dir/vera-cache}"
# With --sanitize: undefined behaviour ends the program, so that a check fails on it.
export UBSAN_OPTIONS="${UBSAN_OPTIONS:-halt_on_error=1:print_stacktrace=1}"
export ASAN_OPTIONS="${ASAN_OPTIONS:-quarantine_size_mb=32:detect_stack_use_after_return=1:strict_string_checks=1:check_initialization_order=1}"
jobs=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)

echo "== build ($dir)"
# Ninja when it is installed (faster scheduling and no-op checks); a build directory keeps
# the generator it was made with.
gen=""
if [ ! -f "$dir/CMakeCache.txt" ] && command -v ninja > /dev/null 2>&1; then gen="-G Ninja"; fi
cmake -S . -B "$dir" $gen $cmake_args > /dev/null
# A build that fails ends the check: the suites below would test the programs of the build before.
if ! cmake --build "$dir" -j "${VAMS_JOBS:-$jobs}" > "$dir/check-build.log" 2>&1; then
  grep -E "error|Error|FAILED" "$dir/check-build.log" | head -40
  echo "== the build failed ($dir/check-build.log)"
  exit 1
fi
grep -E "warning" "$dir/check-build.log" || true

# `t command...` runs one check and, when it passed, notes it in $dir/check-passed, and its seconds
# in $dir/check-times. `py script...` is the same for a Python tool; without python3 it says so.
t() {
  if [ -n "$VAMS_RESUME" ] && grep -qxF "$key $*" "$dir/check-passed" 2>/dev/null; then echo "passed before: $*"; return 0; fi
  began=$(date +%s)
  "$@"
  echo "$(($(date +%s) - began)) $*" >> "$dir/check-times"
  echo "$key $*" >> "$dir/check-passed"
}
py() {
  if command -v python3 > /dev/null 2>&1; then t python3 "$@"; else echo "skipped, no python3: $1"; fi
}
finish() {
  echo "== slowest checks (seconds; all in $dir/check-times)"
  sort -rn "$dir/check-times" 2>/dev/null | head -"$1" | cut -c1-110
  echo "== all checks passed"
}
key=$({ cksum "$dir"/vera* "$dir"/lib*.a 2>/dev/null; find tests tools unittests -type f ! -path "*/__pycache__/*" -exec cksum {} + | sort; } | cksum | tr ' ' -)
if [ -z "$VAMS_RESUME" ]; then rm -f "$dir/check-passed" "$dir/check-times"; fi

if [ -n "$quick" ]; then
  # The parts that come to the simulator's kernel, the preprocessor and the VPI, and inputs that
  # nobody writes. The seeds change with every commit.
  seed=$(git rev-list --count HEAD 2>/dev/null || echo 1)
  echo "== quick sanitizer run"
  for part in pool_ arena_ grow_only; do t env VAMS_POOL_JOBS=1000000 "$dir/vera-unittests" "$part"; done
  for part in preproc parser hier incremental vpi/ lexer consteval driver mixed run/digital_ run/ieee1364_ run/force run/stdin; do
    t "$dir/vera-test" --root . --filter "tests/$part"
  done
  # (a minute each under the sanitizers: ./check.sh --sanitize has them)
  py tools/hostile.py --vera "$dir/vera" --sanitized --skip "macro_doubles|generate_endless"
  for kind in exprs clocks races formats benches functions instances designs blocks buses habits lists; do
    py tools/digital_fuzz.py --vera "$dir/vera" --kind "$kind" --seeds "$seed..$seed" --no-programs
  done
  py tools/mutate.py --vera "$dir/vera" --seeds "$((seed * 40))..$((seed * 40 + 39))" -j "$jobs"
  finish 5
  exit 0
fi

echo "== sources and documents (tools/llvm_decls.py, tools/check_docs.py)"
# A build without LLVM's headers takes the declarations from our own (include/vams/backend/llvm_c.h).
py tools/llvm_decls.py
# Files, functions and options that README.md and docs/ name exist; the examples of the README run.
py tools/check_docs.py --vera "$dir/vera"

echo "== unit tests (unittests/)"
t "$dir/vera-unittests"

echo "== test suites (tests/)"
t "$dir/vera-test" --root . $bless

echo "== compiled programs and libraries against the interpreter (vera-test --exe-vs-run)"
# Every source that runs prints the same through `vera --emit=exe` as through `vera --run`; an
# analog testbench also through the contract library and the OSDI library of the same source
# (`./model --device=lib|osdi:...`).
t "$dir/vera-test" --exe-vs-run --root .
# The programs of tests/lrm/ (each checks itself) through the same routes.
for route in exe lib osdi; do t "$dir/vera-test" --cases $route --root .; done
t "$dir/vera-test" --cases static --filter lrm/03_strings --root .   # archives, of mixed designs too

echo "== legal and illegal forms of the grammar (tests/lrm/inputs/grammar_forms.py)"
py tests/lrm/inputs/grammar_forms.py "$dir/vera"

echo "== sources made to break the compiler (tools/hostile.py)"
py tools/hostile.py --vera "$dir/vera" --programs $sanitized

# (ngspice does not load a sanitized library.)
if [ -z "$sanitized" ] && command -v "${NGSPICE:-ngspice}" > /dev/null 2>&1; then
  echo "== OSDI filters and delays in ngspice against closed forms (tools/osdi_ac.py; NGSPICE=... names it)"
  py tools/osdi_ac.py --vera "$dir/vera" --ngspice "${NGSPICE:-ngspice}"
fi

echo "== RTLIL output (tests/rtlil/, tools/rtlil_check.py)"
# A second reader checks the structure of every golden output and simulates it, and 60 random
# designs, beside `vera --run`. Where Yosys is installed (YOSYS=... names it) it has the
# last word: synthesis, and a proof that our netlist is the one its own front end reads.
py tools/rtlil_check.py --suite tests/rtlil --vera "$dir/vera" --fuzz 60
py tools/rtlil_check.py --vera "$dir/vera" --cosim --steps 1500 tests/bench/rtl/rv32_soc.v
if command -v "${YOSYS:-yosys}" > /dev/null 2>&1; then
  py tools/rtlil_yosys.py --yosys "${YOSYS:-yosys}" --suite tests/rtlil --vera "$dir/vera"
fi

echo "== random designs (tools/*_fuzz.py)"
# Digital designs against the standard's rules (tools/verilog_model.py); designs and blocks are large
# clocked ones, which reach the kernels.
for kind in exprs clocks races formats benches functions instances designs blocks buses lists; do
  py tools/digital_fuzz.py --vera "$dir/vera" --kind "$kind" --seeds 1..12 -j "$jobs"
done
py tools/expression_fuzz.py --vera "$dir/vera" --seeds 1..40 -j "$jobs"   # analog against digital
py tools/kernel_fuzz.py --vera-test "$dir/vera-test" --seeds 1..12     # kernels against the interpreter, at the edges
py tools/analog_fuzz.py --vera "$dir/vera" --seeds 1..8                # compiled circuits against --run
if command -v clang-23 > /dev/null; then   # (it reads the text that LLVM 23 writes)
  py tools/mixed_fuzz.py --vera "$dir/vera" --cc clang-23 --seeds 1..24 -j "$jobs"   # devices of mixed designs in a simulator of their own
fi

echo "== fuzz smoke (tests/fuzz/)"
t "$dir/vera-fuzz-smoke" --root . --iterations 3000

echo "== the judge of the conformance suite (tools/conformance/selftest.py)"
py tools/conformance/selftest.py

echo "== speed gate (tests/bench/, tools/vera-bench/gate.h)"
# Instructions and allocations per pipeline stage, LLVM instructions per kernel: counts, so
# neither the machine nor its load matters. After a change that is meant to cost something:
# "$dir/vera-bench" --write-baseline tests/bench
t "$dir/vera-bench" --check tests/bench
# Compiled digital programs: tools/digital_speed.py --build "$dir" --write-baseline
py tools/digital_speed.py --build "$dir"

finish 12
