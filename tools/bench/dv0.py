#!/usr/bin/env python3
"""dv0.py: the DV0 harness. vera-next's OSDI devices, their size, build time, iterate time and checksum.

The devices: tests/bench/*.va, gen_models.py's wide 64, 256, 1600, inst 1000 and card 256, and
EKV 2.6 and PSP103 from the external checkout (`absent` without it). Each is built
with `vera-next --emit-osdi` in a fresh work directory (the global zig cache warm: build ms is the
device's own compile) and driven by osdi_host.zig, which prints the time of one transient iterate
(eval + load_spice_rhs_tran + load_jacobian_tran, the least of 5 timed loops over two cards) and
one checksum over every number the library hands back.

Measurement (K2). One osdi_host run is one sample. A round runs every device of every build once
at each of four stack alignments (the environment's size, padded so that argv plus environment
is the same length for every device and moves in steps of 16 bytes), the builds interleaved
device by device: A, B, A, B, so drift on a shared machine lands on both. `iter_ns_min` is the
least sample, `iter_ns_median` the median; the eval-only column is the same for d.eval alone.
Every sample of a device must print the same checksum, or the run fails (a nondeterminism).

TSV columns: name, osdi_bytes, build_ms, iter_ns_min, iter_ns_median, eval_ns_min,
eval_ns_median, samples, checksum. A device codegen refuses is a row with checksum `refused`; one
whose build or osdi_host run fails is a row with checksum `failed` (the reason on stderr), and
`run` writes every row and then exits 1.

Gate: `gate BASE.tsv NEW.tsv` compares by device name (a `#` line is a provenance header:
tests/baseline/dv0-old.tsv, the old driver's rows frozen by B1, is a BASE). It fails, naming each device, when one is
missing or added, when its checksum changed, or when its iter_ns_min is more than TOL (default
0.30) slower than the baseline's, plus a floor of FLOOR_NS (default 3 ns, the resolution osdi_host
reports in), or when its osdi_bytes is past BYTES_BUDGET. TOL follows the measured spread: two runs of the same builds on this shared 4-core
machine moved one device's min by 22% (wide64: 1637 vs 1992 ns) and the smallest by 3 ns.

Usage (inside `nix develop -c`, holding a build slot: `flock ~/.cache/vera-heavy.1.lock ...`):
  dv0.py run VERA_NEXT OUT.tsv [--work DIR] [--rounds N] [--only a,b]
  dv0.py gate BASE.tsv NEW.tsv [--tol 0.30] [--floor-ns 3]   e.g. BASE = tests/baseline/dv0-old.tsv
  dv0.py selftest VERA_NEXT [--work DIR]   the gate's oracle, red then green (see `selftest`)
  dv0.py versions VERA_NEXT OUT.tsv [--work DIR] [--rounds N] [--tol 0.10] [--floor-ns 1]
                                                 CP6: tests/bench/*.va versioned against --strict-units
  dv0.py census VERA_NEXT OUT.tsv [--work DIR]   DV-C: zig_shim + origin_census over wide 800,
                                                 1600, 3200 and inst 1000 (needs BENCH_RTIME)
  dv0.py cells VERA_NEXT [--work DIR]   a metamorphic relation: chain N's every cell stamps what
                                        chain 1's one cell stamps (N = 4, 62; `cmd_cells`)
`zig build bench-dv0-selftest` runs `selftest` (minutes: it builds and times devices, so it is not
part of `test`); `zig build test` runs `gate-selftest`, the gate's logic on planted rows (< 1 s).
"""
import argparse, os, re, shutil, statistics, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
COLS = ['name', 'osdi_bytes', 'build_ms', 'iter_ns_min', 'iter_ns_median', 'eval_ns_min', 'eval_ns_median', 'samples', 'checksum']
ALIGNMENTS = (0, 16, 32, 48)  # bytes added to the environment: four 16-byte stack offsets in one cache line
HOST_LINE = re.compile(r'iterate_ns (\d+) \(eval (\d+) rhs_tran \d+ jac_tran \d+\) checksum ([0-9a-f]+)')
# inst 1000 is refused by codegen/zig at this commit (inst 62 is the largest it emits: 63 cells, 64
# nodes), so it stays as a `refused` row (its name is compared like any other) and inst62 is measured.
GENERATED = (('wide64', 'wide', 64), ('wide256', 'wide', 256), ('wide1600', 'wide', 1600), ('inst1000', 'inst', 1000),
             ('inst62', 'inst', 62), ('card256', 'card', 256))
# Real models with card-only arithmetic, noise and sparse Jacobians (research/plan/codegen-perf.md
# CP4, open question 1), from the conformance suite's external checkout. Without it a row reads
# `absent`, compared by name like `refused`: a baseline taken with the models fails a run without.
EXTERNAL = (('ekv26', 'tests/conformance/external/VA-Models/code/ekv/vacode/ekv26.va'),
            ('psp103', 'tests/conformance/external/VA-Models/code/psp103/vacode/psp103.va'))
# osdi_bytes ceilings, by device. absdelay: 330,768 B while W1051 went through std.debug.print,
# 150,784 B without (CP9), 35,984 B once `setup_instance` stopped copying a 114,824 B zero
# Instance template (CP10).
BYTES_BUDGET = {'absdelay': 40 * 1024}
CENSUS = (('wide800', 'wide', 800), ('wide1600', 'wide', 1600), ('wide3200', 'wide', 3200), ('inst1000', 'inst', 1000),
          ('inst62', 'inst', 62))


def die(msg):
    sys.exit('dv0: ' + msg)


def models(work, generated):
    """name -> .va path: tests/bench/*.va by file stem, then the generated models."""
    out = {}
    bench = os.path.join(ROOT, 'tests', 'bench')
    for f in sorted(os.listdir(bench)):
        if f.endswith('.va'):
            out[f[:-3]] = os.path.join(bench, f)
    gdir = os.path.join(work, 'models')
    os.makedirs(gdir, exist_ok=True)
    for name, kind, n in generated:
        path = os.path.join(gdir, name + '.va')
        r = subprocess.run([sys.executable, '-I', os.path.join(HERE, 'gen_models.py'), kind, str(n), path])
        if r.returncode != 0:
            die(f'gen_models.py {kind} {n} failed')
        out[name] = path
    for name, rel in EXTERNAL:
        path = os.path.join(ROOT, rel)
        out[name] = path if os.path.isfile(path) else None
    return out


def build_host(work):
    host = os.path.join(work, 'osdi_host')
    args = ['zig', 'build-exe', '-OReleaseFast', '-lc', '--dep', 'abi', '-Mroot=' + os.path.join(HERE, 'osdi_host.zig'),
            '-Mabi=' + os.path.join(ROOT, 'lib', 'std', 'osdi', 'abi.zig'), '--cache-dir', os.path.join(work, 'zc-host'),
            '-femit-bin=' + host]
    r = subprocess.run(args)
    if r.returncode != 0:
        die('building osdi_host failed')
    return host


NOT_BUILT = 'is not built in vera-next yet'
REFUSED = 'codegen refused a construct'  # the new side declines the model: a row, not a crash


def shim_rows(log):
    return [l.rstrip('\n').split('\t') for l in open(log) if l.strip()]


def build_device(vera, va, out_dir, name, extra=()):
    """A device's .osdi and its build ms (vera-next's wall time, zig included), in a fresh work
    directory, every zig process logged by zig_shim.py in <wd>/zig.tsv (the census reads it) through
    dv0_zig.py.
    `vera-next --emit-osdi`; while vera-next refuses that (its OSDI backend is not built), the route
    --emit-osdi resolves to (src/next/main.zig `contractTree`): --emit-so under the work tree's own
    lib/std/osdi.zig, the library copied to <name>.osdi. Returns (osdi, ms, None), or (None, ms,
    'refused') for a model codegen refuses, or (None, ms, 'failed') for a build that fails."""
    wd = os.path.join(out_dir, name)
    shutil.rmtree(wd, ignore_errors=True)
    os.makedirs(wd)
    osdi = os.path.join(out_dir, name + '.osdi')
    zig = ['--zig', os.path.join(HERE, 'dv0_zig.py')]
    env = dict(os.environ, ZIG_SHIM_LOG=os.path.join(wd, 'zig.tsv'), ZIG_SHIM_REAL=shutil.which('zig'))
    t0 = time.perf_counter()
    r = subprocess.run([vera, '--emit-osdi', va, '-o', osdi, '--work-dir', wd] + list(extra) + zig, env=env, capture_output=True, text=True)
    if r.returncode == 0 and os.path.exists(osdi):
        return osdi, (time.perf_counter() - t0) * 1000, None
    if REFUSED in r.stderr:
        return None, (time.perf_counter() - t0) * 1000, 'refused'
    if NOT_BUILT not in r.stderr:
        return failed(f'{name}: vera-next --emit-osdi failed (exit {r.returncode}):\n{r.stderr[-2000:]}', (time.perf_counter() - t0) * 1000)
    shutil.rmtree(wd)
    os.makedirs(wd)
    t0 = time.perf_counter()
    r = subprocess.run([vera, '--emit-so', va, '--work-dir', wd, '--dyn', os.path.join(wd, 'vera-src', 'lib', 'std', 'osdi.zig')] + list(extra) + zig,
                       env=env, capture_output=True, text=True)
    ms = (time.perf_counter() - t0) * 1000
    if REFUSED in r.stderr:
        return None, ms, 'refused'
    lib = r.stdout.strip().splitlines()[-1] if r.stdout.strip() else ''
    if r.returncode != 0 or not os.path.isfile(lib):
        return failed(f'{name}: vera-next --emit-so failed (exit {r.returncode}):\n{r.stderr[-2000:]}', ms)
    shutil.copyfile(lib, osdi)
    return osdi, ms, None


def failed(msg, ms):
    """A device whose build failed: its reason on stderr, and a `failed` row instead of an abort."""
    print('dv0: FAILED ' + msg, file=sys.stderr, flush=True)
    return None, ms, 'failed'


def sample(host, osdi, pad):
    """One osdi_host run; the environment holds only the pad, so its size sets the stack's offset.
    None when the run fails (its reason on stderr)."""
    r = subprocess.run([host, osdi], env={'DV0_PAD': 'x' * pad}, capture_output=True, text=True)
    m = HOST_LINE.search(r.stderr)
    if r.returncode != 0 or not m:
        print(f'dv0: FAILED osdi_host {osdi} (exit {r.returncode}): {r.stderr[-800:]}', file=sys.stderr, flush=True)
        return None
    return int(m.group(1)), int(m.group(2)), m.group(3)


def measure(host, builds, rounds):
    """builds: list of {name: (osdi, build_ms, why)} over the same names (`build_device`). Interleaved
    rounds; returns rows per build. A device with no library, or one osdi_host run that failed, is a
    row whose checksum is `why` or `failed`; a failed device is not run again."""
    names = sorted(builds[0])
    for b in builds:
        if sorted(b) != names:
            die('interleaved builds name different devices')
    longest = max((len(osdi) for b in builds for osdi, _, _ in b.values() if osdi), default=0)
    dead = [set() for _ in builds]
    samples = [{n: [] for n in names} for _ in builds]
    for _ in range(rounds):
        for align in ALIGNMENTS:
            for n in names:
                for k, b in enumerate(builds):
                    osdi = b[n][0]
                    if osdi is None or n in dead[k]:
                        continue
                    # argv plus environment the same length for every device: only `align` moves the stack.
                    got = sample(host, osdi, longest - len(osdi) + align)
                    if got is None:
                        dead[k].add(n)
                    else:
                        samples[k][n].append(got)
    tables = []
    for k, b in enumerate(builds):
        rows = []
        for n in names:
            s = samples[k][n]
            if b[n][0] is None or n in dead[k]:
                rows.append(dict({c: '-' for c in COLS}, name=n, osdi_bytes=0, build_ms=round(b[n][1]), samples=0, checksum=b[n][2] or 'failed'))
                continue
            sums = {c for _, _, c in s}
            if len(sums) != 1:
                die(f'{n}: osdi_host printed {len(sums)} checksums over {len(s)} runs: {sorted(sums)}')
            it = [x for x, _, _ in s]
            ev = [x for _, x, _ in s]
            rows.append({'name': n, 'osdi_bytes': os.path.getsize(b[n][0]), 'build_ms': round(b[n][1]),
                         'iter_ns_min': min(it), 'iter_ns_median': statistics.median(it), 'eval_ns_min': min(ev),
                         'eval_ns_median': statistics.median(ev), 'samples': len(s), 'checksum': sums.pop()})
        tables.append(rows)
    return tables


def write_tsv(path, rows):
    with open(path, 'w') as fh:
        fh.write('\t'.join(COLS) + '\n')
        for r in rows:
            fh.write('\t'.join(str(r[c]) for c in COLS) + '\n')


def read_tsv(path):
    lines = [l for l in open(path).read().splitlines() if not l.startswith('#')]
    if not lines or lines[0].split('\t') != COLS:
        die(f'{path}: not a dv0 TSV (header {lines[:1]})')
    out = {}
    for line in lines[1:]:
        r = dict(zip(COLS, line.split('\t')))
        if r['name'] in out:
            die(f'{path}: device {r["name"]} twice')
        out[r['name']] = r
    return out


def gate(base, new, tol, floor_ns):
    """The failures, one line per device, by name; empty when the gate passes."""
    fails = []
    for n in sorted(set(base) - set(new)):
        fails.append(f'{n}: missing (in the baseline, not measured)')
    for n in sorted(set(new) - set(base)):
        fails.append(f'{n}: added (measured, not in the baseline)')
    for n in sorted(set(base) & set(new)):
        b, x = base[n], new[n]
        if b['checksum'] != x['checksum']:
            fails.append(f'{n}: checksum {b["checksum"]} -> {x["checksum"]}')
        if n in BYTES_BUDGET and int(x['osdi_bytes']) > BYTES_BUDGET[n]:
            fails.append(f'{n}: osdi_bytes {x["osdi_bytes"]} past its budget {BYTES_BUDGET[n]}')
        if {'refused', 'failed', 'absent'} & {b['checksum'], x['checksum']}:
            continue  # a refusal, failure or absence on one side is a checksum change above; on both, nothing to time
        bt, xt = float(b['iter_ns_min']), float(x['iter_ns_min'])
        if xt > bt * (1 + tol) + floor_ns:
            fails.append(f'{n}: iter_ns_min {bt:g} -> {xt:g} ({xt / bt:.2f}x; allowed {1 + tol:.2f}x + {floor_ns:g} ns)')
    return fails


def run_gate(base, new, tol, floor_ns):
    fails = gate(read_tsv(base), read_tsv(new), tol, floor_ns)
    for f in fails:
        print('dv0 gate: FAIL ' + f)
    print(f'dv0 gate: {"FAIL" if fails else "ok"} ({len(fails)} failure(s); tol {tol:g}, floor {floor_ns:g} ns)')
    return 1 if fails else 0


def build_set(vera, srcs, out_dir, extra=()):
    os.makedirs(out_dir, exist_ok=True)
    built = {}
    for n, va in srcs.items():
        if va is None:
            built[n] = (None, 0.0, 'absent')
            print(f'dv0: absent {n}', file=sys.stderr, flush=True)
            continue
        built[n] = build_device(vera, va, out_dir, n, extra)
        print(f'dv0: {"built" if built[n][0] else {"refused": "REFUSED by codegen:", "failed": "FAILED:"}[built[n][2]]} {n} in {built[n][1]:.0f} ms', file=sys.stderr, flush=True)
    return built


def pick(srcs, only):
    if not only:
        return srcs
    want = only.split(',')
    missing = [w for w in want if w not in srcs]
    if missing:
        die(f'--only names no device: {missing}')
    return {n: srcs[n] for n in want}


def cmd_run(a):
    srcs = pick(models(a.work, GENERATED), a.only)
    host = build_host(a.work)
    built = build_set(a.vera, srcs, os.path.join(a.work, 'a'))
    rows, = measure(host, [built], a.rounds)
    write_tsv(a.out, rows)
    sys.stdout.write(open(a.out).read())
    return any_failed(rows)


def versions_gate(versioned, strict, tol, floor_ns):
    """CP6 (research/plan/codegen-perf.md F6): the devices whose versioned eval_ns_min is above
    their `--strict-units` one by more than TOL plus FLOOR_NS, one line each, by name."""
    fails = []
    for n in sorted(versioned):
        v, s = versioned[n], strict[n]
        sums = (v['checksum'], s['checksum'])
        if 'failed' in sums:
            fails.append(f'{n}: failed ({sums[0]} / {sums[1]})')
            continue
        if sums[0] != sums[1] and {'refused', 'absent'} & set(sums):
            fails.append(f'{n}: refused on one side ({sums[0]} / {sums[1]})')
            continue
        if {'refused', 'absent'} & set(sums):
            continue
        vt, st = float(v['eval_ns_min']), float(s['eval_ns_min'])
        if vt > st * (1 + tol) + floor_ns:
            fails.append(f'{n}: versioned eval_ns_min {vt:g} > strict {st:g} ({vt / st:.2f}x; allowed {1 + tol:.2f}x + {floor_ns:g} ns)')
    return fails


def cmd_versions(a):
    """tests/bench/*.va built twice, versioned (the default) and `--strict-units`, interleaved; the
    TSV holds both (`<name>` and `<name>.strict`); exit 1 naming each device the versions slow."""
    srcs = {n: p for n, p in models(a.work, ()).items() if p and os.path.dirname(p) == os.path.join(ROOT, 'tests', 'bench')}
    srcs = pick(srcs, a.only)
    host = build_host(a.work)
    bv = build_set(a.vera, srcs, os.path.join(a.work, 'versioned'))
    bs = build_set(a.vera, srcs, os.path.join(a.work, 'strict'), ('--strict-units',))
    rv, rs = measure(host, [bv, bs], a.rounds)
    write_tsv(a.out, rv + [dict(r, name=r['name'] + '.strict') for r in rs])
    sys.stdout.write(open(a.out).read())
    fails = versions_gate({r['name']: r for r in rv}, {r['name']: r for r in rs}, a.tol, a.floor_ns)
    for f in fails:
        print('dv0 versions: FAIL ' + f)
    print('dv0 versions:', 'FAIL' if fails else 'ok')
    return 1 if fails else 0


def any_failed(rows):
    """1 when a row failed (each named on stderr), after every row is written."""
    names = [r['name'] for r in rows if r['checksum'] == 'failed']
    for n in names:
        print(f'dv0: {n}: failed (its row says so)', file=sys.stderr)
    return 1 if names else 0


# The planted slowdown: diode.va with a chain of `reps` exps of the junction voltage, each fed by the
# last, compared once against a constant and never added (a select of 0.0): every output number and
# the descriptor stay the same and only the time moves. Each exp's argument is <= 0, so the chain is
# in (0, 1] and the comparison with a point inside that range cannot be decided at compile time.
SLOW_DECL = '  real vd, vt, id;\n'
SLOW_BODY = '    id = is * (exp(vd / vt) - 1.0) + gmin * vd;\n'


def plant_slow(src, reps):
    text = open(src).read()
    assert SLOW_DECL in text and SLOW_BODY in text, 'diode.va changed: update the planted copies'
    chain = ['    s0 = exp(-vd * vd / vt);\n'] + \
        [f'    s{k} = exp(-(vd * vd + {k}.0e-3) * (1.0 + s{k - 1}) / vt);\n' for k in range(1, reps)]
    names = [f's{k}' for k in range(reps)]
    text = text.replace(SLOW_DECL, '  real vd, vt, id, ' + ', '.join(names) + ';\n')
    return text.replace(SLOW_BODY, SLOW_BODY + ''.join(chain) + f'    id = id + (({" + ".join(names)}) == 0.123456789 ? 1.0 : 0.0);\n')


def cmd_selftest(a):
    """The gate's oracle on real builds: baseline (abs, diode), a planted no-op (a comment in diode)
    and a planted slow diode, measured interleaved. Green only when the no-op passes and the slow one
    fails naming diode alone, on time, with its checksum unchanged."""
    bench = os.path.join(ROOT, 'tests', 'bench')
    pdir = os.path.join(a.work, 'planted')
    os.makedirs(pdir, exist_ok=True)
    diode = os.path.join(bench, 'diode.va')
    noop = os.path.join(pdir, 'diode_noop.va')
    slow = os.path.join(pdir, 'diode_slow.va')
    open(noop, 'w').write(open(diode).read().replace('analog begin', 'analog begin // dv0: a planted no-op', 1))
    open(slow, 'w').write(plant_slow(diode, a.reps))
    host = build_host(a.work)
    base = build_set(a.vera, {'abs': os.path.join(bench, 'abs.va'), 'diode': diode}, os.path.join(a.work, 'base'))
    nb = build_set(a.vera, {'abs': os.path.join(bench, 'abs.va'), 'diode': noop}, os.path.join(a.work, 'noop'))
    sb = build_set(a.vera, {'abs': os.path.join(bench, 'abs.va'), 'diode': slow}, os.path.join(a.work, 'slow'))
    rb, rn, rs = measure(host, [base, nb, sb], a.rounds)
    paths = {}
    for tag, rows in (('base', rb), ('noop', rn), ('slow', rs)):
        paths[tag] = os.path.join(a.work, tag + '.tsv')
        write_tsv(paths[tag], rows)
        for r in rows:
            print(f'dv0 selftest: {tag:4} {r["name"]:6} iter_ns_min {r["iter_ns_min"]:>6} median {r["iter_ns_median"]:>7} checksum {r["checksum"]}')
    base_t, noop_t, slow_t = (read_tsv(paths[t]) for t in ('base', 'noop', 'slow'))
    f_noop = gate(base_t, noop_t, a.tol, a.floor_ns)
    f_slow = gate(base_t, slow_t, a.tol, a.floor_ns)
    print('dv0 selftest: noop gate ->', f_noop or 'pass')
    print('dv0 selftest: slow gate ->', f_slow or 'pass')
    ok = not f_noop and len(f_slow) == 1 and f_slow[0].startswith('diode: iter_ns_min')
    print('dv0 selftest:', 'ok' if ok else 'FAILED: want the no-op to pass and the slow diode alone to fail on time')
    return 0 if ok else 1


def gate_selftest():
    """The gate's logic on planted rows (cheap; part of `zig build test`)."""
    def row(n, t, c='aa', size=0):
        return {'name': n, 'iter_ns_min': str(t), 'checksum': c, 'osdi_bytes': str(size)}
    base = {'a': row('a', 100), 'b': row('b', 10), 'c': row('c', 50)}
    cases = [
        ({'a': row('a', 100), 'b': row('b', 10), 'c': row('c', 50)}, []),
        ({'a': row('a', 115), 'b': row('b', 13), 'c': row('c', 40)}, []),
        ({'a': row('a', 200), 'b': row('b', 10), 'c': row('c', 50)}, ['a: iter_ns_min']),
        ({'a': row('a', 100), 'b': row('b', 10, 'bb'), 'c': row('c', 50)}, ['b: checksum']),
        ({'a': row('a', 100), 'b': row('b', 10), 'd': row('d', 50)}, ['c: missing', 'd: added']),
        ({'a': row('a', '-', 'refused'), 'b': row('b', 10), 'c': row('c', 50)}, ['a: checksum aa -> refused']),
        ({'a': row('a', '-', 'absent'), 'b': row('b', 10), 'c': row('c', 50)}, ['a: checksum aa -> absent']),
        ({'a': row('a', '-', 'failed'), 'b': row('b', 10), 'c': row('c', 50)}, ['a: checksum aa -> failed']),
    ]
    budget = BYTES_BUDGET['absdelay']
    base['absdelay'] = row('absdelay', 10, size=budget)
    for new, want in cases:
        new['absdelay'] = row('absdelay', 10, size=budget)
    cases.append((dict(base, absdelay=row('absdelay', 10, size=budget + 1)), ['absdelay: osdi_bytes']))
    bad = 0
    for new, want in cases:
        got = gate(base, new, 0.20, 3)
        if len(got) != len(want) or not all(g.startswith(w) for g, w in zip(got, want)):
            print(f'dv0 gate-selftest: FAIL {sorted(new)}: want {want}, got {got}')
            bad += 1
    # CP6's versions gate: a versioned eval_ns_min past strict by tol + floor fails, by name.
    def ev(n, t, c='aa'):
        return {'name': n, 'eval_ns_min': str(t), 'checksum': c}
    strict = {'d': ev('d', 9), 'm': ev('m', 30)}
    vcases = [
        ({'d': ev('d', 10), 'm': ev('m', 25)}, []),
        ({'d': ev('d', 13), 'm': ev('m', 30)}, ['d: versioned eval_ns_min 13']),
        ({'d': ev('d', '-', 'refused'), 'm': ev('m', 30)}, ['d: refused on one side']),
        ({'d': ev('d', '-', 'failed'), 'm': ev('m', 30)}, ['d: failed']),
    ]
    for v, want in vcases:
        got = versions_gate(v, strict, 0.10, 1)
        if len(got) != len(want) or not all(g.startswith(w) for g, w in zip(got, want)):
            print(f'dv0 gate-selftest: FAIL versions {sorted(v)}: want {want}, got {got}')
            bad += 1
    cases += vcases
    # A failed device is a row, not an abort: one whose build failed (no library) and one whose
    # osdi_host run fails (`false` stands in for the host).
    rows, = measure(shutil.which('false'), [{'x': (None, 1.0, 'failed'), 'y': ('y.osdi', 2.0, None), 'z': (None, 3.0, 'refused')}], 1)
    got = [(r['name'], r['checksum']) for r in rows]
    if got != [('x', 'failed'), ('y', 'failed'), ('z', 'refused')]:
        print(f'dv0 gate-selftest: FAIL failed devices: want x, y failed and z refused, got {got}')
        bad += 1
    # A frozen baseline's `#` provenance line is no row.
    with tempfile.NamedTemporaryFile('w', suffix='.tsv', delete=False) as fh:
        fh.write('# dv0-old commit x\n' + '\t'.join(COLS) + '\n' + '\t'.join(['a'] + ['1'] * (len(COLS) - 2) + ['aa']) + '\n')
    if list(read_tsv(fh.name)) != ['a']:
        print('dv0 gate-selftest: FAIL a `#` header line is read as a row')
        bad += 1
    os.unlink(fh.name)
    # The cells relation's judge (`cells_check`) on planted dumps.
    bad += cells_selftest()
    print(f'dv0 gate-selftest: {"FAIL" if bad else "ok"} ({len(cases) + 3} cases)')
    return 1 if bad else 0


# The relation `cells` checks (research/plan/transition.md §2, relation 2: a device that honours
# state it must not, the class d1510e92 fixed): gen_models.py's `chain N`, N copies of one cell in
# series, each at its defaults, biased so every cell sees the same branch voltage, stamps at each
# node what `chain 1`'s one cell stamps: n0 its `a` side, nN its `b` side, an interior node the sum
# of both, which cancels to 0 in the rows and is the two sides' sum on the Jacobian's diagonal.
# Each bias step is a multiple of a power of two, so every node voltage and every branch voltage is
# exact and the stamps compare bit for bit. Over osdi_host's two cards (card 1 writes every 7th real
# parameter, here the cells' own rows, which no host may change).
CELLS = (4, 62)
CELL_BIASES = (0.25, 0.75)  # one below the cell's 0.7 V knee, one above it
CELL_ROWS = ('load_residual_resist', 'load_residual_react')
CELL_JACS = ('load_jacobian_resist', 'load_jacobian_react')


def parse_dump(text):
    """An `OSDI_HOST_DUMP` stream: node names by index, each Jacobian entry's (row, column) names,
    and every number by (point, call)."""
    nodes, pairs, vals = {}, {}, {}
    point = call = ''
    for line in text.splitlines():
        if m := re.match(r'# node (\d+) (\S+)$', line):
            nodes[int(m[1])] = m[2]
        elif m := re.match(r'# jacobian entry (\d+) \((\d+),(\d+)\)', line):
            pairs[int(m[1])] = (int(m[2]), int(m[3]))
        elif line.startswith('# card'):
            point = call = line[2:]
        elif line.startswith('# '):
            call = line[2:]
        elif line.startswith('  '):
            vals.setdefault((point, call), []).append(float(line.split()[1]))
    return nodes, {k: (nodes[r], nodes[c]) for k, (r, c) in pairs.items()}, vals


def same(a, b):
    """Equal values, NaN as NaN; a zero's sign is not compared (a cancelled interior row may be
    -0 or +0). Each dump prints a double's shortest round trip, so equal is bit for bit."""
    return a == b or (a != a and b != b)


def cells_check(ref, got, k):
    """The failures of `got` (chain k's dump, parsed) against `ref` (chain 1's), one line each."""
    rn, rj, rv = ref
    gn, gj, gv = got
    at = {name: i for i, name in gn.items()}
    rat = {name: i for i, name in rn.items()}
    fails = []
    keys = sorted(key for key in gv if key[1] in CELL_ROWS + CELL_JACS)
    if not keys or keys != sorted(key for key in rv if key[1] in CELL_ROWS + CELL_JACS):
        return [f'chain {k}: the dump has other points or loads than chain 1\'s']
    for point, call in keys:
        vs = gv[(point, call)]
        ref_vs = rv[(point, call)]
        if call in CELL_ROWS:
            a, b = ref_vs[rat['n0']], ref_vs[rat['n1']]
            for j in range(k + 1):
                want = a if j == 0 else b if j == k else 0.0
                v = vs[at[f'n{j}']]
                if not same(want, v):
                    fails.append(f'chain {k}: {point}: {call} n{j} = {v!r}, chain 1 gives {want!r}')
        elif call in CELL_JACS:
            r = {pair: ref_vs[e] for e, pair in rj.items()}
            for e, (row, col) in gj.items():
                i, j = int(row[1:]), int(col[1:])
                if i == j:
                    want = r[('n0', 'n0')] if i == 0 else r[('n1', 'n1')] if i == k else r[('n1', 'n1')] + r[('n0', 'n0')]
                else:
                    want = r[('n0', 'n1')] if j == i + 1 else r[('n1', 'n0')] if i == j + 1 else 0.0
                if not same(want, vs[e]):
                    fails.append(f'chain {k}: {point}: {call} ({row},{col}) = {vs[e]!r}, chain 1 gives {want!r}')
    return fails


def cmd_cells(a):
    """`chain 1` and each of `CELLS` built with VERA_NEXT's --emit-osdi and dumped at each of
    `CELL_BIASES`; exit 1 naming every node and entry that breaks the relation."""
    host = build_host(a.work)
    gdir = os.path.join(a.work, 'models')
    os.makedirs(gdir, exist_ok=True)
    fails = []
    dumps = {}
    for k in (1,) + CELLS:
        va = os.path.join(gdir, f'chain{k}.va')
        if subprocess.run([sys.executable, '-I', os.path.join(HERE, 'gen_models.py'), 'chain', str(k), va]).returncode != 0:
            die(f'gen_models.py chain {k} failed')
        osdi, _, why = build_device(a.vera, va, os.path.join(a.work, 'cells'), f'chain{k}')
        if osdi is None:
            die(f'chain {k}: {why}')
        names = parse_dump(subprocess.run([host, osdi], env={'OSDI_HOST_DUMP': '1'}, capture_output=True, text=True).stderr)[0]
        for bias in CELL_BIASES:
            # Node nj at -j * bias: every cell's V(a, b) is `bias`, exactly.
            xs = [-bias * int(names[i][1:]) if re.fullmatch(r'n\d+', names[i]) else 0.0 for i in range(len(names))]
            r = subprocess.run([host, osdi], env={'OSDI_HOST_DUMP': '1', 'OSDI_HOST_X': ','.join(repr(x) for x in xs)}, capture_output=True, text=True)
            if r.returncode != 0:
                die(f'chain {k}: osdi_host failed (exit {r.returncode}): {r.stderr[-800:]}')
            dumps[(k, bias)] = parse_dump(r.stderr)
    for k in CELLS:
        for bias in CELL_BIASES:
            fails += [f'bias {bias} V: ' + f for f in cells_check(dumps[(1, bias)], dumps[(k, bias)], k)]
    for f in fails[:40]:
        print('dv0 cells: FAIL ' + f)
    print(f'dv0 cells: {"FAIL" if fails else "ok"} ({len(fails)} failure(s); chains {", ".join(map(str, CELLS))} against chain 1 at {", ".join(map(str, CELL_BIASES))} V)')
    return 1 if fails else 0


def cells_selftest():
    """`cells_check` on hand-made dumps: chain 2 built from chain 1's numbers passes, and one
    planted wrong number in a row and one in an entry each fail by name."""
    def dump(names, pairs, rows, jac):
        out = [f'# node {i} {n}' for i, n in enumerate(names)]
        out += [f'# jacobian entry {k} ({r},{c}) flags 0x4' for k, (r, c) in enumerate(pairs)]
        out += ['# card 0 point 0 flags 0x1', '# load_residual_resist'] + [f'  {i} {v!r}' for i, v in enumerate(rows)]
        out += ['# load_jacobian_resist'] + [f'  {i} {v!r}' for i, v in enumerate(jac)]
        return parse_dump('\n'.join(out))
    f, g = 1.5, 0.375
    one = dump(['n0', 'n1'], [(0, 0), (0, 1), (1, 0), (1, 1)], [f, -f], [g, -g, -g, g])
    good = dump(['n0', 'n2', 'n1'], [(0, 0), (0, 2), (2, 0), (2, 2), (2, 1), (1, 2), (1, 1)], [f, -f, 0.0], [g, -g, -g, 2 * g, -g, -g, g])
    bad_row = dump(['n0', 'n2', 'n1'], [(0, 0), (0, 2), (2, 0), (2, 2), (2, 1), (1, 2), (1, 1)], [f, -f, 1e-3], [g, -g, -g, 2 * g, -g, -g, g])
    bad_jac = dump(['n0', 'n2', 'n1'], [(0, 0), (0, 2), (2, 0), (2, 2), (2, 1), (1, 2), (1, 1)], [f, -f, 0.0], [g, -g, -g, g, -g, -g, g])
    bad = 0
    for name, got, want in (('good', good, 0), ('row', bad_row, 1), ('entry', bad_jac, 1)):
        fails = cells_check(one, got, 2)
        if len(fails) != want:
            print(f'dv0 gate-selftest: FAIL cells {name}: want {want} failure(s), got {fails}')
            bad += 1
    return bad


def summed_peak(log):
    """The largest sum of peak MiB over zig processes alive at one moment (an upper bound)."""
    rows = [tuple(map(float, l.split('\t')[:4])) for l in open(log) if l.strip()]
    best = 0.0
    for t0, _, _, _ in rows:
        best = max(best, sum(mib for s, e, _, mib in rows if s <= t0 < e))
    return best, len(rows)


def cmd_census(a):
    if 'BENCH_RTIME' not in os.environ:
        die('census needs BENCH_RTIME: zig cc -O2 -o rtime tools/bench/rtime.c')
    srcs = pick(models(a.work, CENSUS), a.only)
    srcs = {n: srcs[n] for n, _, _ in CENSUS if n in srcs}
    out_dir = os.path.join(a.work, 'census')
    os.makedirs(out_dir, exist_ok=True)
    dirs = []
    peaks = []
    for n, va in srcs.items():
        log = os.path.join(out_dir, n, 'zig.tsv')
        wd = os.path.join(out_dir, n)
        osdi, ms, why = build_device(a.vera, va, out_dir, n)
        if osdi is None:
            peaks.append((n, ms, 0, why))
            print(f'dv0 census: {n} {why} ({ms:.0f} ms)', file=sys.stderr, flush=True)
            continue
        peak, procs = summed_peak(log)
        peaks.append((n, ms, procs, peak))
        print(f'dv0 census: {n} build {ms:.0f} ms, {procs} zig processes, summed peak {peak:.0f} MiB', file=sys.stderr, flush=True)
        dirs.append(wd)
    r = subprocess.run([sys.executable, '-I', os.path.join(HERE, 'origin_census.py'), a.out] + dirs)
    with open(a.out, 'a') as fh:
        for n, ms, procs, peak in peaks:
            fh.write(f'{n}\tsplit build: wall ms / zig processes / summed peak MiB\t' +
                     (f'{ms:.0f} / {procs} / {peak:.0f}\n' if procs else f'{peak}\n'))
    return r.returncode


def main():
    p = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    sub = p.add_subparsers(dest='cmd', required=True)
    def common(s, rounds=True):
        s.add_argument('--work', default=None)
        s.add_argument('--only', default='')
        if rounds:
            s.add_argument('--rounds', type=int, default=5)
    s = sub.add_parser('run'); s.add_argument('vera'); s.add_argument('out'); common(s)
    s = sub.add_parser('gate'); s.add_argument('base'); s.add_argument('new')
    s.add_argument('--tol', type=float, default=0.30); s.add_argument('--floor-ns', type=float, default=3)
    s = sub.add_parser('selftest'); s.add_argument('vera'); common(s)
    s.add_argument('--tol', type=float, default=0.30); s.add_argument('--floor-ns', type=float, default=3)
    s.add_argument('--reps', type=int, default=3, help='exp chains planted in the slow diode')
    sub.add_parser('gate-selftest')
    s = sub.add_parser('versions'); s.add_argument('vera'); s.add_argument('out'); common(s)
    s.add_argument('--tol', type=float, default=0.10); s.add_argument('--floor-ns', type=float, default=1)
    s = sub.add_parser('census'); s.add_argument('vera'); s.add_argument('out'); common(s, rounds=False)
    s = sub.add_parser('cells'); s.add_argument('vera'); common(s, rounds=False)
    a = p.parse_args()
    if a.cmd == 'gate':
        return run_gate(a.base, a.new, a.tol, a.floor_ns)
    if a.cmd == 'gate-selftest':
        return gate_selftest()
    a.work = os.path.abspath(a.work or tempfile.mkdtemp(prefix='dv0-'))
    os.makedirs(a.work, exist_ok=True)
    if hasattr(a, 'vera'):
        a.vera = os.path.abspath(a.vera)
    return {'run': cmd_run, 'selftest': cmd_selftest, 'census': cmd_census, 'versions': cmd_versions, 'cells': cmd_cells}[a.cmd](a)


if __name__ == '__main__':
    sys.exit(main())
