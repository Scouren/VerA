#!/bin/sh
# Interestingness test for C-Vise / C-Reduce: shrinks an input that makes the compiler
# misbehave down to a minimal reproducer.
#
#   cp failing.va reduce.va
#   VAMSC=build/vamsc PATTERN='internal compiler error' cvise tools/reduce/interesting.sh reduce.va
#
# The reducer keeps a candidate when this script exits 0, i.e. when the compiler still
# shows the behaviour described by PATTERN (a regular expression matched against
# everything it prints). Typical patterns:
#   'internal compiler error'      a crash in the compiler
#   'VA0901'                       IR that fails verification after some pass
#   'error\[VA0302\].*`gain`'      one specific diagnostic
# ARGS adds compiler flags, e.g. ARGS='--verify-each -x verilog-a'.
VAMSC=${VAMSC:-vamsc}
PATTERN=${PATTERN:-internal compiler error}
INPUT=${1:-reduce.va}
timeout 10 "$VAMSC" ${ARGS:---verify-each} "$INPUT" 2>&1 | grep -E -q "$PATTERN"
