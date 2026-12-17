#!/bin/sh
# Differential test against other Verilog-A compilers.
#
# The in-tree `check: backend` tests compare our LLVM back end with our own interpreter.
# This script is the other half of differential testing: compile the same models with an
# independent compiler and compare. It needs external tools, so it is not part of
# check.sh; it skips cleanly when they are not installed.
#
#   tests/diff/run_external.sh [model.va ...]
#
# Supported today: OpenVAF / OpenVAF-reloaded (`openvaf` on PATH), as a compile-or-reject
# agreement check: both compilers must accept, or both must reject, each model.
# EXTEND: load the produced .osdi in ngspice or VACASK, run an operating point, and
# compare currents and Jacobian entries with `vamsc --eval`.
set -u
cd "$(dirname "$0")/../.." || exit 2
VAMSC=${VAMSC:-build/vamsc}
if ! command -v openvaf >/dev/null 2>&1; then
  echo "skip: openvaf is not installed (https://github.com/OpenVAF/OpenVAF-Reloaded)"
  exit 0
fi
[ $# -eq 0 ] && set -- tests/diff/*.va tests/autodiff/*.va
status=0
tmp=$(mktemp -d)
for model in "$@"; do
  "$VAMSC" -I stdlib --stop-after=opt "$model" >/dev/null 2>&1; ours=$?
  openvaf -I stdlib -o "$tmp/model.osdi" "$model" >/dev/null 2>&1; theirs=$?
  if [ "$ours" -eq 0 ] && [ "$theirs" -eq 0 ]; then echo "agree (accept): $model"
  elif [ "$ours" -ne 0 ] && [ "$theirs" -ne 0 ]; then echo "agree (reject): $model"
  else echo "DISAGREE: $model (vamsc exit $ours, openvaf exit $theirs)"; status=1
  fi
done
rm -rf "$tmp"
exit $status
