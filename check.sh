#!/bin/sh
# Build everything and run every test suite. Run this after every change to the compiler.
#
#   ./check.sh              release build, all suites
#   ./check.sh --sanitize   the same under AddressSanitizer + UndefinedBehaviorSanitizer
#   ./check.sh --dev        a faster-to-build -O1 compiler in build-dev/ (for iterating)
#   ./check.sh --bless      also rewrite the expectation files from the current output
#                           (then review `git diff tests/` like any other change)
#   VAMS_BUILD_DIR=build-clang CC=clang CXX=clang++ ./check.sh
#                           another compiler, in a build directory of its own
set -e
cd "$(dirname "$0")"
dir=${VAMS_BUILD_DIR:-build}
cmake_args="-DCMAKE_BUILD_TYPE=Release"
bless=""
for arg in "$@"; do
  case "$arg" in
    --dev) dir=${VAMS_BUILD_DIR:-build-dev}; cmake_args="-DCMAKE_BUILD_TYPE=Dev" ;;
    --sanitize) dir=${VAMS_BUILD_DIR:-build-sanitize}; cmake_args="-DCMAKE_BUILD_TYPE=Debug -DVAMS_SANITIZE=ON" ;;
    --bless) bless="--bless" ;;
    *) echo "usage: ./check.sh [--dev] [--sanitize] [--bless]"; exit 2 ;;
  esac
done
# The object cache of the compilers the checks run (docs/notes/objcache.md): in the build
# directory, not the user's. A second run compiles only what changed.
export VAMSC_CACHE_DIR="${VAMSC_CACHE_DIR:-$PWD/$dir/vamsc-cache}"
jobs=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)

echo "== build ($dir)"
# Ninja when it is installed (faster scheduling and no-op checks); a build directory keeps
# the generator it was made with.
gen=""
if [ ! -f "$dir/CMakeCache.txt" ] && command -v ninja > /dev/null 2>&1; then gen="-G Ninja"; fi
cmake -S . -B "$dir" $gen $cmake_args > /dev/null
cmake --build "$dir" -j "$jobs" | grep -E "warning|error|Error" || true

echo "== unit tests (unittests/)"
"$dir/vamsc-unittests"

echo "== test suites (tests/)"
"$dir/vamsc-test" --root . $bless

echo "== compiled programs and libraries against the interpreter (vamsc-test --exe-vs-run)"
# One digital kernel, one set of analog operators: every source that runs prints the same
# through `vamsc --emit=exe` as through `vamsc --run`; an analog testbench also through the
# contract library and the OSDI library of the same source (`./model --device=lib|osdi:...`).
"$dir/vamsc-test" --exe-vs-run --root .

echo "== RTLIL output (tests/rtlil/, tools/rtlil_check.py)"
# Yosys is the real judge of an RTLIL file; without it, a second reader checks the
# structure of every golden output and co-simulates it, and 60 random designs, with
# the compiled digital model.
if command -v python3 > /dev/null 2>&1; then
  python3 -I tools/rtlil_check.py --suite tests/rtlil --vamsc "$dir/vamsc" --fuzz 60
else
  echo "skipped: no python3"
fi

echo "== fuzz smoke (tests/fuzz/)"
"$dir/vamsc-fuzz-smoke" --root . --iterations 3000

echo "== benchmark (tests/bench/)"
if [ -f tests/bench/baseline.txt ]; then
  "$dir/vamsc-bench" --lines 20000 --repeat 3 -j "$jobs" --check tests/bench/baseline.txt --max-regression 25 | grep -E "lex\.\.opt|baseline|LLVM|-O"
else
  "$dir/vamsc-bench" --lines 20000 --repeat 3 -j "$jobs" | grep -E "lex\+pp\+parse|lex\.\.opt|LLVM|-O"
fi
echo "== all checks passed"
