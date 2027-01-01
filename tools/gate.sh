#!/bin/sh
# The full gate before a change goes to main: build, every check, conformance, published models, speed.
#   VAMS_SUITE=~/src/vams-conformance-suite VAMS_MODELS=~/src/openvaf-reloaded/integration_tests JOBS=16 sh tools/gate.sh
# Run it in the VerA checkout. VAMS_LLVM=/usr/lib/llvm-23/lib/libLLVM.so.1 chooses an LLVM.
# The conformance suite's VPI applications (C code of the suite) are compiled and loaded only with VAMS_VPI_APPS=1.
set -u
JOBS=${JOBS:-$(nproc)}; B=${BUILD:-build}; LOG=${LOG:-$B/gate}
set -- -DCMAKE_BUILD_TYPE=Release
[ -n "${VAMS_LLVM:-}" ] && set -- "$@" "-DVAMS_LLVM_LIBRARY=$VAMS_LLVM"
command -v ccache >/dev/null && set -- "$@" -DCMAKE_CXX_COMPILER_LAUNCHER=ccache
cmake -S . -B "$B" -G Ninja "$@" >/dev/null && cmake --build "$B" -j"$JOBS" || { echo "GATE build failed"; exit 1; }
mkdir -p "$LOG"; rc=0
VAMS_RESUME=1 VAMS_JOBS=$JOBS VAMS_BUILD_DIR=$B ./check.sh > "$LOG/check.log" 2>&1 || rc=1
grep -E "^FAIL|failed|same,|worse|WORSE|REGRESSION|checks passed" "$LOG/check.log" | tail -12
if [ -n "${VAMS_SUITE:-}" ]; then
  python3 tools/conformance/run.py --vera "$B/vera" --suite "$VAMS_SUITE" ${VAMS_VPI_APPS:+--vpi-apps} --jobs "$JOBS" \
    --tsv "$LOG/conformance.tsv" --compare docs/conformance/baseline.tsv > "$LOG/conformance.log" 2>&1
  grep -E "regressed|REGRESSED" "$LOG/conformance.log"; grep -q " 0 regressed" "$LOG/conformance.log" || rc=1
fi
if [ -n "${VAMS_MODELS:-}" ]; then   # 45 compile; vams2023_event_funs.va is refused by design
  n=0; bad=""
  for f in $(find "$VAMS_MODELS" -name '*.va' | sort); do
    grep -q "^ *module\|^ *(\*.*module" "$f" || continue
    "$B/vera" -w --no-cache --emit=osdi -o "$LOG/model.osdi" "$f" >/dev/null 2>&1 && n=$((n+1)) || bad="$bad $(basename "$f")"
  done
  echo "models: $n compile, refused:$bad"
fi
[ $rc = 0 ] && echo "GATE passed" || echo "GATE FAILED (see $LOG)"
exit $rc
