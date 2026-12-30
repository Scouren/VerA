#!/bin/sh
# Every kind of design that tools/digital_against.py knows, by an old and a new build of vamsc:
#   tools/digital_kinds.sh OLD/vamsc NEW/vamsc FROM TO [--exe] [--dump] [--keep DIR]
# FROM and TO are seeds. Fails when a design differs.
old=$1 new=$2 from=$3 to=$4
shift 4
status=0
for kind in events delays designs benches constructs buses habits functions lists moments instances races formats exprs \
  clocks blocks; do
  python3 "$(dirname "$0")/digital_against.py" --ref "$old" --new "$new" "$@" "$kind" "$from" "$to" || status=1
done
exit $status
