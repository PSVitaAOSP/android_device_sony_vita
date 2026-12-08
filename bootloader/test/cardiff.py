#!/usr/bin/env python3
"""cardiff.py BEFORE AFTER: the 512-byte sectors that differ between two whole-card images,
grouped into runs and named: outside ux0, ux0's boot region, FAT 0/1, or the cluster heap by the
file (in AFTER, else in BEFORE) that holds the cluster, or "no file" (free or leaked)."""
import sys, collections
sys.path.insert(0, __import__('os').path.dirname(__file__))
import cardtool

SECTOR = 512
STEP = 1 << 20


def owners(path):
    v = cardtool.Vol(path)
    problems, files = [], []
    root = v.chain_eoc(v.root)
    files.append(('/<root>', root, 0))
    v.walk(root, '', files, problems)
    own = {}
    for name, cl, _ in files:
        for c in cl:
            own.setdefault(c, name)
    return v, own


va, own_after = owners(sys.argv[2])
_, own_before = owners(sys.argv[1])
fa, fb = open(sys.argv[1], 'rb'), open(sys.argv[2], 'rb')
runs = []
pos = 0
while True:
    a, b = fa.read(STEP), fb.read(STEP)
    if not a and not b:
        break
    if a != b:
        for s in range(0, max(len(a), len(b)), SECTOR):
            if a[s:s + SECTOR] != b[s:s + SECTOR]:
                sec = (pos + s) // SECTOR
                if runs and runs[-1][1] == sec:
                    runs[-1][1] = sec + 1
                else:
                    runs.append([sec, sec + 1])
    pos += max(len(a), len(b))


def name(sec):
    v = va
    if sec < v.start:
        return 'outside ux0 (master block, media ID)'
    if sec < v.fatoff:
        return 'ux0 boot region'
    for k in range(v.nfats):
        if v.fatoff + k * v.fatlen <= sec < v.fatoff + (k + 1) * v.fatlen:
            return f'FAT {k}' + (' (active)' if k == v.active else ' (inactive)')
    if sec < v.heap:
        return 'between the FATs and the heap'
    c = 2 + ((sec - v.heap) >> v.cs)
    return own_after.get(c) or own_before.get(c) or f'no file (cluster {c})'


by = collections.defaultdict(int)
for s, e in runs:
    for sec in range(s, e):
        by[name(sec)] += 1
print(f'{sum(e - s for s, e in runs)} sectors differ in {len(runs)} runs')
for n, k in sorted(by.items(), key=lambda x: -x[1]):
    print(f'{k:9} sectors  {n}')
