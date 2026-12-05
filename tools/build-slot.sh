#!/usr/bin/env bash
# Run `zig build` for one worktree under the machine-wide build slots (AGENTS.md, Building with
# many agents). Three classes, by the arguments:
#   light     `check`, `check-<module>` and `test-<module>` (1-2 GB): run at once, no lock.
#   filtered  any call with `-D<x>-filter=<something>` (peak 0.55 GB measured): one of two small
#             locks, never a heavy slot, so a filtered diff never waits behind a whole corpus.
#   heavy     a whole corpus step (diff-*, rewrite, test-comp, test-unit, bench-*, suite, ...):
#             near 7.5 GB, one of two heavy slots, at -j2 unless the caller passes -j. `test`
#             alone takes a heavy slot at -j8: its peak there, from a cold cache, was 1.6 GB
#             (2026-12-04), and at -j2 its 40-odd test runs queued behind each other.
# Waiters of one class take turns through that class's queue lock: only its holder polls for a
# slot, so the first to wait is the first to run (flock wakes its waiters in arrival order).
# Usage: tools/build-slot.sh <worktree> <zig build args...>
#        tools/build-slot.sh selftest   (the script's own oracle, in `test`)
set -u
# Heavy slots: one per ~8 GB above 6 GB of RAM, 2 to 6 (a corpus step peaks near 7.5 GB);
# VERA_HEAVY_SLOTS overrides. cache-budget.sh computes the same count.
heavy_slots=${VERA_HEAVY_SLOTS:-$(awk '/MemTotal/{n=int(($2/1048576-6)/8); print (n<2?2:(n>6?6:n))}' /proc/meminfo)}
if [ "${1:-}" = selftest ]; then
  export VERA_HEAVY_SLOTS=2 heavy_slots=2
  # Scratch HOME (the locks), a scratch worktree whose tests/conformance matches its pin, and
  # stubs on PATH: `nix develop -c` runs its command, `zig` logs its start and sleeps.
  T=$(mktemp -d) || exit 1
  fail=0
  mkdir -p "$T/bin" "$T/.cache" "$T/wt/tools" "$T/sub"
  : > "$T/started"
  printf '#!/bin/sh\nshift 2\nexec "$@"\n' > "$T/bin/nix"
  printf '#!/bin/sh\necho "$TAG" >> "%s/started"\necho "$TAG $*" >> "%s/args"\nsleep "${NAP:-0}"\n' "$T" "$T" > "$T/bin/zig"
  printf '#!/bin/sh\nexit 0\n' > "$T/wt/tools/cache-budget.sh"
  chmod +x "$T/bin/nix" "$T/bin/zig" "$T/wt/tools/cache-budget.sh"
  g() { git -c user.name=t -c user.email=t@t -c init.defaultBranch=main "$@" > /dev/null 2>&1; }
  g -C "$T/sub" init && g -C "$T/sub" commit --allow-empty -m s && g -C "$T/wt" init
  g -C "$T/wt" update-index --add --cacheinfo "160000,$(git -C "$T/sub" rev-parse HEAD),tests/conformance"
  g -C "$T/wt" commit -m w
  mkdir -p "$T/wt/tests" && ln -s "$T/sub" "$T/wt/tests/conformance"
  slot() { TAG=$1 NAP=$2 HOME=$T PATH="$T/bin:$PATH" bash "$0" "$T/wt" "${@:3}"; }
  # Both heavy slots held by other processes until a file says so (never a fixed time: a loaded
  # machine stretches every step): a filtered call still runs while both are held, and three heavy
  # calls arriving in turn start in that order once slot 0 is free. Each polls once a second, so
  # without the queue the last to arrive polls first after the release and runs first. Slot 1
  # stays held, so each waiter starts only once the one before has finished: with two free at
  # once, the stub of the first to take one could log after the second's.
  hold() { (exec {h}>"$T/.cache/vera-heavy.$1.lock" && flock "$h" && touch "$T/held.$1" && until [ -e "$T/release.$1" ]; do sleep 0.1; done) & }
  hold 0 && hold 1
  until [ -e "$T/held.0" ] && [ -e "$T/held.1" ]; do sleep 0.05; done
  # Bounded: a filtered call that waits for a heavy slot would wait for ever here.
  TAG=f NAP=0 HOME=$T PATH="$T/bin:$PATH" timeout 60 bash "$0" "$T/wt" diff-codegen -Dcodegen-filter=x || fail=1
  [ "$(cat "$T/started" 2>/dev/null)" = f ] || { echo "FAIL: a filtered call waited for a heavy slot" >&2; fail=1; }
  # Arrival order is the order each waiter reaches the queue lock, not the order the shell forks
  # it: on a loaded machine a fork can take longer than any fixed gap. So each waiter starts only
  # once the one before it is on the queue lock (holding or blocked: a line for the lock's inode in
  # /proc/locks) or has already started.
  touch "$T/.cache/vera-heavy.queue.lock"
  ino=$(stat -c %i "$T/.cache/vera-heavy.queue.lock")
  k=0 waiters=
  for w in a b c; do
    slot "$w" 0.5 diff-parse &
    waiters="$waiters $!"
    k=$((k + 1)); n=0
    until [ $(( $(grep -c ":$ino " /proc/locks) + $(wc -l < "$T/started") - 1 )) -ge $k ] || [ $n -ge 400 ]; do sleep 0.05; n=$((n + 1)); done
  done
  touch "$T/release.0"
  wait $waiters
  touch "$T/release.1"
  wait
  [ "$(tr -d '\n' < "$T/started")" = fabc ] || { echo "FAIL: heavy waiters ran out of arrival order: $(tr '\n' ' ' < "$T/started")" >&2; fail=1; }
  # `test` alone runs at -j8; with a corpus step beside it, or a value its flags take, at -j2.
  slot t 0 test --summary all && slot u 0 test diff-comp && slot v 0 test -j3 || fail=1
  [ "$(grep -E '^(t|u|v) ' "$T/args" | tr '\n' ';')" = "t build -j8 test --summary all;u build -j2 test diff-comp;v build test -j3;" ] || { echo "FAIL: test's -j: $(tr '\n' ';' < "$T/args")" >&2; fail=1; }
  rm -rf "$T"
  exit $fail
fi
wt=$1; shift
cd "$wt" || exit 2
light=1 filtered=0 jobs=-j2 corpus=0
for a in "$@"; do
  case $a in
    -j*) jobs= ;;
    -D*-filter=?*) filtered=1 ;;
    -*|check|check-*|test-sema|test-vams|test-air|test-std_sim|test-std_kernels|test-intern_pool|test-link|test-codegen) ;;
    test|all|none|failures|new) light=0 ;; # the last four: `--summary`'s values
    *) light=0 corpus=1 ;;
  esac
done
[ $corpus = 0 ] && [ -n "$jobs" ] && jobs=-j8
if [ $light = 1 ]; then nix develop -c zig build "$@"; exit $?; fi
# A corpus step reads tests/conformance, which a worktree symlinks to the main checkout's: a list
# graded against any other suite commit than the one HEAD pins is graded against other fixtures.
read -r mode _ pin _ < <(git ls-tree HEAD tests/conformance)
have=$(git -C tests/conformance rev-parse HEAD 2>/dev/null)
if [ "${mode:-}" != 160000 ] || [ "${pin:-}" != "$have" ]; then
  echo "build-slot: tests/conformance is at ${have:-nothing}, HEAD pins ${pin:-no submodule} (mode ${mode:-none})" >&2
  exit 2
fi
kind=heavy; [ $filtered = 1 ] && kind=small
exec {q}>"$HOME/.cache/vera-$kind.queue.lock"
flock "$q"
while true; do
  n=2; [ $kind = heavy ] && n=$heavy_slots
  for s in $(seq 0 $((n - 1))); do
    exec {fd}>"$HOME/.cache/vera-$kind.$s.lock"
    if flock -n "$fd"; then
      exec {q}>&-
      nix develop -c zig build $jobs "$@"
      code=$?
      if [ $kind = heavy ]; then
        # R6 (research/builds.md): checked after each slot run, while this
        # slot is still held, so cache-budget.sh can try the other one for a
        # stop-the-world rotation. gcache empty (no nix develop, or the
        # variable unset) just skips the global cache and vera-codegen.
        gcache=$(nix develop -c sh -c 'printf %s "$ZIG_GLOBAL_CACHE_DIR"' 2>/dev/null)
        tools/cache-budget.sh "$s" "$HOME/.cache" "$(readlink -f .zig-cache 2>/dev/null || printf %s .zig-cache)" "$gcache"
      fi
      exit $code
    fi
    exec {fd}>&-
  done
  sleep 1
done
