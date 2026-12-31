#!/bin/sh
# suite.sh VERA OUT.tsv PATH...: the harness of the VAMS Conformance Suite ($SUITE) with this compiler; PATH in the suite: tests/verilog, external/ivtest.manifest
# (its submodules must be there for those). The harness is built once, in $TMPDIR. JOBS: how many at a time.
set -e
[ -n "$SUITE" ] && [ $# -ge 3 ] || { sed -n 2,3p "$0"; exit 2; }
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../.." && pwd)
VERA=$(realpath "$1"); OUT=$(realpath -m "$2"); shift 2
VERA_STDLIB=$ROOT/stdlib VERA_VPI=$ROOT/include/vams/vpi; export SUITE VERA VERA_STDLIB VERA_VPI
WORK=${TMPDIR:-/tmp}/vera-suite-$(id -u); mkdir -p "$WORK"
[ "$WORK/conform" -nt "$SUITE/harness/conform.c" ] || ${CC:-cc} -O2 -o "$WORK/conform" "$SUITE/harness/conform.c" -lm
cd "$SUITE"; exec "$WORK/conform" -t "$HERE/suite.conf" -j "${JOBS:-8}" -o "$OUT" "$@"
