#!/usr/bin/env bash
# The edit loop's tier (TESTING.md): `check`, the tests of the modules an edit touched, and the
# fixture runner (`suite -- ams` for a .va/.vams, `suite -- devices` for a .v) on each fixture it
# touched, through the slots.
#
# The edit is `git diff --name-only <base>` plus untracked files, `base` by default the merge base
# with the branch's upstream, else with main: pass the commit a topic branch left from. A changed file's modules are the module roots that reach it by relative `@import` or
# `@embedFile` (build/common.zig's module_specs, plus the other test roots below); each runs as
# `test-<module>`. The fixtures run only when every changed file is a fixture source under
# tests/conformance: then the fixtures an edit can change are the edited ones and, for a header,
# every fixture that includes it, and the suite runs each (its filter is one substring). A change
# anywhere else can change any fixture, so its fixtures are the gate's (tools/gate.sh). The tests of modules that
# import a touched one, and test-unit's module namespaces, are `test`'s.
#
# Usage: tools/quick.sh [<worktree>] [<base>]   (default: this checkout; the merge base above)
#        tools/quick.sh plan [<worktree>] [<base>]   prints the build arguments, runs nothing
set -u
plan=0
[ "${1:-}" = plan ] && { plan=1; shift; }
wt=$(readlink -f "${1:-$(dirname "$(readlink -f "$0")")/..}")
here=$(dirname "$(readlink -f "$0")")
slot=${VERA_QUICK_SLOT:-$here/build-slot.sh} # tools/gate.sh's VERA_GATE_SLOT, for a wrapper lock
cd "$wt" || exit 2
base=${2:-$(git merge-base HEAD "$(git rev-parse --abbrev-ref '@{upstream}' 2>/dev/null || echo main)")} || exit 2
args=$(git diff --name-only "$base"; git ls-files --others --exclude-standard)
pin=$(git ls-tree "$base" tests/conformance | awk '{print $3}')
fixtures=$([ -n "$pin" ] && git -C tests/conformance diff --name-only "$pin" 2>/dev/null; git -C tests/conformance ls-files --others --exclude-standard 2>/dev/null)
# shellcheck disable=SC2086 # one changed path per word
steps=$(python3 -I - "$wt" $args <<'EOF'
import pathlib, re, sys
root = pathlib.Path(sys.argv[1])
specs = re.findall(r'\.name = "(\w+)", \.path = "([^"]+)"', (root / "build/common.zig").read_text())
# The test roots outside module_specs, by their `test-<name>` step (build/unit.zig, build/runs.zig).
specs += [("cli", "src/main.zig"), ("osdi_dyn", "lib/osdi_dyn.zig"), ("unit", "tests/unit.zig"),
          ("suite", "tests/suite.zig"), ("generators", "tests/generators.zig"),
          ("printf", "tests/printf_reference.zig"), ("probe", "tests/codegen_probe.zig"),
          ("argv", "tests/argv.zig"), ("runners", "tests/runners.zig")]
LINK = re.compile(r'@(?:import|embedFile)\("([^"]+)"\)')
owners = {}
for name, path in specs:
    todo, seen = [root / path], set()
    while todo:
        f = todo.pop().resolve()
        if f in seen or not f.is_file():
            continue
        seen.add(f)
        if f.suffix == ".zig":
            todo += [f.parent / m for m in LINK.findall(f.read_text(errors="replace")) if "/" in m or "." in m]
    for f in seen:
        owners.setdefault(f, set()).add(name)
out = set()
for path in sys.argv[2:]:
    out |= owners.get((root / path).resolve(), set())
print(" ".join(f"test-{n}" for n in sorted(out)))
EOF
)
# The fixtures an edit can change, when it changed nothing but fixture sources.
filter=
only_fixtures=1
for f in $args; do [ "$f" = tests/conformance ] || only_fixtures=0; done
if [ $only_fixtures = 1 ] && [ -n "$fixtures" ]; then
  names=
  hs=
  for f in $fixtures; do
    case $f in
      tests/*.va | tests/*.vams | tests/*.v | tests/*.vh | tests/*.h) names="$names ${f#tests/}" hs="$hs $(basename "$f")" ;;
      *) only_fixtures=0 ;;
    esac
  done
  # Every fixture that includes a changed file, through other included files too (matched by
  # basename on the `include line, any quoting), and every fixture whose `include is a macro.
  [ -n "$hs" ] && names="$names $(grep -rlE '^[[:space:]]*`include[[:space:]]+`' tests/conformance/tests | sed 's|^tests/conformance/tests/||')"
  n=0
  while [ -n "$hs" ] && [ $n -lt 64 ]; do
    pat=$(printf '%s\n' $hs | sort -u | sed 's/[.]/[.]/g' | paste -sd'|')
    hits=$(grep -rlE "^[[:space:]]*\`include[[:space:]].*(^|[\"</[:space:]])($pat)([\">[:space:]]|$)" tests/conformance/tests | sed 's|^tests/conformance/tests/||')
    hs=$(printf '%s\n' $hits | xargs -rn1 basename | sort -u | grep -vxF -f <(printf '%s\n' $names | xargs -rn1 basename) || true)
    names="$names $hits" n=$((n + 1))
  done
  [ -z "$hs" ] || only_fixtures=0 # the walk hit its bound: not decided
  [ $only_fixtures = 1 ] && filter=$(printf '%s\n' $names | sort -u)
fi
# One suite run per fixture: `ams` for an analog one, `devices` for a .v (a header is no fixture).
runs=$(for f in $filter; do
  case $f in
    *.va | *.vams) echo "suite -- ams $f" ;;
    *.v) echo "suite -- devices $f" ;;
  esac
done)
if [ $plan = 1 ]; then
  echo "check $steps"
  [ -z "$runs" ] || printf '%s\n' "$runs"
  [ -n "$filter" ] || echo "# fixtures: the gate's (a change outside the fixture sources can change any fixture)"
  exit 0
fi
"$slot" "$wt" check $steps -j4 || exit $?
# shellcheck disable=SC2086 # each line is one build's words
[ -z "$runs" ] || while read -r line; do "$slot" "$wt" $line || exit $?; done <<<"$runs"
[ -n "$filter" ] || echo "quick: fixtures left to the gate (a change outside the fixture sources can change any fixture)"
