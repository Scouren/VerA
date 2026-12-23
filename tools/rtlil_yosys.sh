#!/bin/sh
# Hands our RTLIL to Yosys and proves it equal to Yosys' own reading of the source:
#   VAMSC=build/vamsc YOSYS=yosys tools/rtlil_yosys.sh design.v [--top m]
# Without Yosys it says so and succeeds. The work: tools/rtlil_yosys.py.
exec python3 -I "$(dirname "$0")/rtlil_yosys.py" --vamsc "${VAMSC:-build/vamsc}" --yosys "${YOSYS:-yosys}" "$@"
