#!/usr/bin/env python3
"""dump_diff.py OLD.dump NEW.dump: two `OSDI_HOST_DUMP=1 osdi_host` dumps of one device compared entry
by entry, each number keyed by what it is, not where it sits: a residual by node name, a Jacobian
entry by its (row, column) names (`write_jacobian_array_*` by the entries carrying that part, in
entry order), a noise density by source name and nodes. So two builds whose patterns or noise
orders differ still compare. Prints the pattern entries one side lacks, then every differing
number (a key one side lacks reads 0), then `differ N`. Exit 0 always: it reports, it does not judge.
"""
import re, struct, sys


def parse(path):
    nodes, jac, noise, vals = {}, {}, {}, {}
    part = {'resist': [], 'react': []}
    point = lab = ''
    for line in open(path):
        line = line.rstrip('\n')
        if m := re.match(r'# node (\d+) (\S+)$', line):
            nodes[int(m[1])] = m[2]
        elif m := re.match(r'# noise source (\d+) (\S+) \((\d+),(\d+)\)', line):
            noise[int(m[1])] = (m[2], nodes[int(m[3])], nodes.get(int(m[4]), 'gnd'))
        elif m := re.match(r'# jacobian entry (\d+) \((\d+),(\d+)\) flags 0x([0-9a-f]+)', line):
            k, pair, flags = int(m[1]), (nodes[int(m[2])], nodes[int(m[3])]), int(m[4], 16)
            jac[k] = pair
            if flags & 4: part['resist'].append(pair)
            if flags & 8: part['react'].append(pair)
        elif line.startswith(('# card', '# default', '# param')):
            point = lab = line[2:]
        elif line.startswith('# '):
            lab = line[2:]
        elif line.startswith('  '):
            i, v = line.split()
            i = int(i)
            if lab.startswith('write_jacobian_array_'):
                w = part[lab.rsplit('_', 1)[1]]
                key = w[i] if i < len(w) else ('pad', i)
            elif lab == 'load_noise':
                key = noise.get(i, ('pad', i))
            elif 'jacobian' in lab:
                key = jac.get(i, ('pad', i))
            elif lab.startswith('load_'):
                key = nodes.get(i, ('pad', i))
            else:
                key = i
            vals[(point, lab, key)] = v
    return vals, set(jac.values())


def ordered(s):
    b = struct.unpack('<q', struct.pack('<d', float(s)))[0]
    return b if b >= 0 else -(b & 0x7fffffffffffffff)


a, pa = parse(sys.argv[1])
b, pb = parse(sys.argv[2])
print('pattern old-only', sorted(pa - pb), 'new-only', sorted(pb - pa))
n = 0
for k in sorted(a.keys() | b.keys(), key=str):
    va, vb = a.get(k, '0e0'), b.get(k, '0e0')
    if va == vb:
        continue
    n += 1
    print(f'{k[0]} | {k[1]} {k[2]} old {va} new {vb} ulps {abs(ordered(va) - ordered(vb))}')
print('differ', n)
