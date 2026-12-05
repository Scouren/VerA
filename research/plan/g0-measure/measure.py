#!/usr/bin/env python3
"""F5-F7 stand-in for the missing `measure` step (P4): each input through both
drivers' --emit-zig, old then new back to back in one job; peak RSS (wait4
ru_maxrss), wall, CPU (user+sys) and the device text's bytes.
measure.py OLD NEW ROOT OUT.tsv JOBS LIST   (LIST: lines `kind<TAB>path<TAB>args...`)"""
import os, sys, time, subprocess, tempfile, concurrent.futures as cf
old, new, root, out, jobs, lst = sys.argv[1:7]
RSS = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'rss')
rows = [l.rstrip('\n').split('\t') for l in open(lst) if l.strip()]

def one(drv, args, tmp):
    o = os.path.join(tmp, 'd.zig')
    if os.path.exists(o): os.remove(o)
    t0 = time.perf_counter()
    rf = os.path.join(tmp, 'rss.txt')
    p = subprocess.run([RSS, drv, '--emit-zig', '-o', o] + args, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, cwd=tmp, env=dict(os.environ, RSS_OUT=rf))
    wall = time.perf_counter() - t0
    code = p.returncode
    kb, cpu = open(rf).read().split()
    size = os.path.getsize(o) if code == 0 and os.path.exists(o) else -1
    return code, int(kb), wall * 1e3, float(cpu), size

def job(r):
    kind, path, args = r[0], r[1], r[2:]
    with tempfile.TemporaryDirectory() as tmp:
        a = one(old, args, tmp); b = one(new, args, tmp)
    return [kind, path] + [str(round(x, 1)) if isinstance(x, float) else str(x) for x in a + b]

with open(out, 'w') as f, cf.ThreadPoolExecutor(int(jobs)) as ex:
    f.write('kind\tpath\told_exit\told_rss_kb\told_wall_ms\told_cpu_ms\told_bytes\tnew_exit\tnew_rss_kb\tnew_wall_ms\tnew_cpu_ms\tnew_bytes\n')
    for res in ex.map(job, rows):
        f.write('\t'.join(res) + '\n'); f.flush()
