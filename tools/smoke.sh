#!/bin/sh
# The install smoke (research/plan/switch.md P9+P10): what a packager ships
# is enough for a host. $1 is `vera`, $2 its `share/vera`; $ZIG the zig a
# host builds with. Every relative import of every shipped root resolves
# beside it, and a resistor's device type-checks against the shipped
# modules as a host compiles it. Run by `zig build install-smoke` and the
# flake's `smoke` check.
set -eu
vera=$1
share=$(cd "$2" && pwd)
zig=${ZIG:-zig}
"$vera" --help > /dev/null
test -s "$share/contract.zig"
find "$share" -name '*.zig' | while read -r f; do
  for i in $(sed -n 's|.*@import("\([^"]*\.zig\)").*|\1|p' "$f"); do
    test -s "$(dirname "$f")/$i" || { echo "smoke: $f imports $i, which is not shipped" >&2; exit 1; }
  done
done
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
cat > r.va <<'VA'
`include "disciplines.vams"
module r(p, n);
  inout p, n;
  electrical p, n;
  parameter real R = 1k;
  analog I(p, n) <+ V(p, n) / R;
endmodule
VA
"$vera" --emit-zig r.va > r.zig
grep -q . r.zig
# ponytail: a device of the old driver imports only `contract`, and a
# release's own zig is not ours to pick; the new one imports `std_kernels`.
if grep -q '@import("std_kernels")' r.zig; then
  "$zig" build-obj -fno-emit-bin --dep contract --dep std_kernels -Mroot=r.zig \
    --dep contract --dep gompute_math -Mstd_kernels="$share/kernels.zig" \
    --dep gompute_math -Mcontract="$share/contract.zig" -Mgompute_math="$share/gompute/math.zig"
fi
"$vera" --check r.va
