#!/usr/bin/env python3
"""cardtool.py: test cards for the boot loader's exFAT writer.

  make CARD VOL          a card: SCE master block, ux0 (code 8, type 7) at sector 0x4000 = VOL
  vol CARD VOL           copies ux0 out of CARD into VOL (for fsck.exfat)
  twofat CARD            gives ux0 a second FAT and a second bitmap (TexFAT's layout, as Sony's)
  free CARD              ux0's free clusters
  get CARD PATH OUT      copies ux0's file PATH out
  inactive CARD          sha256 of the inactive FAT and bitmap (two-FAT cards)
  check CARD             walks ux0: every file's clusters marked in the active bitmap and no
                         others, no cluster in two files, every entry set's checksum, VolumeDirty
                         clear (the inactive FAT and bitmap are not kept: see inactive)
"""
import struct, sys

SECTOR = 512
UX0 = 0x4000


def u16(b, o): return struct.unpack_from('<H', b, o)[0]
def u32(b, o): return struct.unpack_from('<I', b, o)[0]
def u64(b, o): return struct.unpack_from('<Q', b, o)[0]


def checksum(entries, boot=False):
    s = 0
    for i, v in enumerate(entries):
        if boot:
            if i in (106, 107, 112):
                continue
            s = (((s >> 1) | ((s & 1) << 31)) + v) & 0xffffffff
        else:
            if i in (2, 3):
                continue
            s = (((s >> 1) | ((s & 1) << 15)) + v) & 0xffff
    return s


class Vol:
    def __init__(self, path, write=False):
        self.f = open(path, 'r+b' if write else 'rb')
        self.lengths = {}
        mb = self.read(0)
        assert mb[:32] == b'Sony Computer Entertainment Inc.' and u16(mb, 510) == 0xaa55
        self.start = None
        for i in range(16):
            p = 0x50 + i * 17
            if mb[p + 8] == 8 and mb[p + 9] == 7:
                self.start = u32(mb, p)
        b = self.read(self.start)
        assert b[3:11] == b'EXFAT   ' and b[0x6c] == 9
        self.cs = b[0x6d]
        self.nfats = b[0x6e]
        self.active = (u16(b, 0x6a) & 1) if self.nfats == 2 else 0
        self.fatoff = self.start + u32(b, 0x50)
        self.fatlen = u32(b, 0x54)
        self.heap = self.start + u32(b, 0x58)
        self.clusters = u32(b, 0x5c)
        self.root = u32(b, 0x60)

    def read(self, sector, n=1):
        self.f.seek(sector * SECTOR)
        return self.f.read(n * SECTOR)

    def write(self, sector, data):
        self.f.seek(sector * SECTOR)
        self.f.write(data)

    def csec(self, c):
        return self.heap + ((c - 2) << self.cs)

    def fat(self, which=None):
        which = self.active if which is None else which
        return self.read(self.fatoff + which * self.fatlen, self.fatlen)

    def chain(self, first, length, nofat, fat=None):
        fat = fat if fat is not None else self.fat()
        n = (length + (SECTOR << self.cs) - 1) // (SECTOR << self.cs)
        out, c = [], first
        for i in range(n):
            assert 2 <= c < self.clusters + 2, f'cluster {c} out of range'
            out.append(c)
            c = c + 1 if nofat else u32(fat, c * 4)
        return out

    def chain_eoc(self, first, fat=None):
        fat = fat if fat is not None else self.fat()
        out, c = [], first
        while 2 <= c < self.clusters + 2:
            out.append(c)
            c = u32(fat, c * 4)
        return out

    def data(self, clusters):
        return b''.join(self.read(self.csec(c), 1 << self.cs) for c in clusters)

    def entries(self, clusters):
        d = self.data(clusters)
        return [d[i:i + 32] for i in range(0, len(d), 32)]

    def walk(self, clusters, path, files, problems):
        es = self.entries(clusters)
        i = 0
        while i < len(es):
            e = es[i]
            if e[0] == 0:
                break
            if e[0] == 0x85:
                n = e[1]
                group = es[i:i + 1 + n]
                if checksum(b''.join(group)) != u16(e, 2):
                    problems.append(f'{path}: entry set at {i} checksum')
                st = group[1]
                assert st[0] == 0xc0
                nl = st[3]
                name = ''.join(g[2:32].decode('utf-16-le') for g in group[2:])[:nl]
                attr = u16(e, 4)
                first, length, vlen, nofat = u32(st, 20), u64(st, 24), u64(st, 8), st[1] & 2
                if vlen != length:
                    problems.append(f'{path}/{name}: valid length {vlen} of {length}')
                cl = self.chain(first, length, nofat) if length else []
                files.append((f'{path}/{name}', cl, nofat))
                self.lengths[f'{path}/{name}'] = length
                if attr & 0x10:
                    self.walk(cl, f'{path}/{name}', files, problems)
                i += 1 + n
                continue
            if e[0] in (0x81, 0x82):
                first, length = u32(e, 20), u64(e, 24)
                files.append((f'{path}/<0x{e[0]:x}:{e[1] & 1}>', self.chain_eoc(first), 0))
            i += 1

    def check(self):
        problems, files = [], []
        root = self.chain_eoc(self.root)
        files.append(('/<root>', root, 0))
        self.walk(root, '', files, problems)
        used = {}
        for name, cl, nofat in files:
            for c in cl:
                if c in used:
                    problems.append(f'cluster {c} in {used[c]} and {name}')
                used[c] = name
        # the active bitmap against the files (Sony keeps only the active pair)
        active = [(n, cl) for n, cl, _ in files if n == f'/<0x81:{self.active}>']
        for name, cl in active:
            bm = self.data(cl)
            for c in range(2, self.clusters + 2):
                bit = bm[(c - 2) // 8] >> ((c - 2) % 8) & 1
                if bit != (c in used):
                    problems.append(f'{name}: cluster {c} marked {bit}, used {c in used}')
                    if len(problems) > 40:
                        return problems, files
        flags = u16(self.read(self.start), 0x6a)
        if flags & 2:
            problems.append('VolumeDirty set')
        return problems, files

    def lookup(self, path):
        _, files = self.check()
        for name, cl, nofat in files:
            if name == path:
                return cl
        return None


def make(card, vol):
    v = open(vol, 'rb').read()
    mb = bytearray(SECTOR)
    mb[:32] = b'Sony Computer Entertainment Inc.'
    struct.pack_into('<IIBBBIH', mb, 0x50, UX0, len(v) // SECTOR, 8, 7, 0, 0, 0)
    struct.pack_into('<H', mb, 510, 0xaa55)
    with open(card, 'wb') as f:
        f.write(mb)
        f.seek(UX0 * SECTOR)
        f.write(v)


def twofat(card):
    v = Vol(card, write=True)
    b = bytearray(v.read(v.start, 12))
    assert v.nfats == 1
    heapoff = u32(b, 0x58)
    need = ((v.clusters + 2) * 4 + SECTOR - 1) // SECTOR
    if u32(b, 0x50) + 2 * v.fatlen > heapoff:
        # mkfs rounds the FAT region up to clusters: two FATs in it, if each still fits
        assert v.fatlen >= 2 * need, 'no room for a second FAT'
        v.fatlen //= 2
        struct.pack_into('<I', b, 0x54, v.fatlen)
    fat = v.fat(0)
    v.write(v.fatoff + v.fatlen, fat)
    # a second bitmap in a free cluster, its entry in a free root slot
    _, files = v.check()
    used = {c for _, cl, _ in files for c in cl}
    bm_entry = None
    root = v.chain_eoc(v.root)
    es = v.entries(root)
    for e in es:
        if e[0] == 0x81:
            bm_entry = bytearray(e)
    bm_clusters = v.chain_eoc(u32(bm_entry, 20))
    bm = v.data(bm_clusters)
    free = [c for c in range(2, v.clusters + 2) if c not in used][:len(bm_clusters)]
    fatb = bytearray(fat)
    for k, c in enumerate(free):
        struct.pack_into('<I', fatb, c * 4, free[k + 1] if k + 1 < len(free) else 0xffffffff)
    bm = bytearray(bm)
    for c in free:
        bm[(c - 2) // 8] |= 1 << ((c - 2) % 8)
    for k, c in enumerate(free):
        v.write(v.csec(c), bm[k * (SECTOR << v.cs):(k + 1) * (SECTOR << v.cs)])
    for k, c in enumerate(bm_clusters):
        v.write(v.csec(c), bm[k * (SECTOR << v.cs):(k + 1) * (SECTOR << v.cs)])
    v.write(v.fatoff, bytes(fatb))
    v.write(v.fatoff + v.fatlen, bytes(fatb))
    e2 = bytearray(bm_entry)
    e2[1] = 1
    struct.pack_into('<I', e2, 20, free[0])
    rd = bytearray(v.data(root))
    for i in range(0, len(rd), 32):
        if rd[i] == 0:
            rd[i:i + 32] = e2
            break
    for k, c in enumerate(root):
        v.write(v.csec(c), bytes(rd[k * (SECTOR << v.cs):(k + 1) * (SECTOR << v.cs)]))
    b[0x6e] = 2
    s = checksum(bytes(b[:11 * SECTOR]), boot=True)
    b[11 * SECTOR:12 * SECTOR] = struct.pack('<I', s) * (SECTOR // 4)
    v.write(v.start, bytes(b))


def main():
    op = sys.argv[1]
    if op == 'make':
        make(sys.argv[2], sys.argv[3])
    elif op == 'vol':
        v = Vol(sys.argv[2])
        v.f.seek(v.start * SECTOR)
        open(sys.argv[3], 'wb').write(v.f.read())
    elif op == 'twofat':
        twofat(sys.argv[2])
    elif op == 'free':
        v = Vol(sys.argv[2])
        _, files = v.check()
        used = {c for _, cl, _ in files for c in cl}
        print(v.clusters - len(used))
    elif op == 'get':
        v = Vol(sys.argv[2])
        files = []
        v.walk(v.chain_eoc(v.root), '', files, [])
        want = '/' + sys.argv[3].strip('/')
        cl = [c for n, c, _ in files if n == want]
        if not cl:
            sys.exit(f'{sys.argv[3]}: not on the card')
        open(sys.argv[4], 'wb').write(v.data(cl[0])[:v.lengths[want]])
    elif op == 'inactive':
        import hashlib
        v = Vol(sys.argv[2])
        if v.nfats == 1:
            print('one FAT')
        else:
            _, files = v.check()
            other = 1 - v.active
            bm = [cl for n, cl, _ in files if n == f'/<0x81:{other}>'][0]
            print(hashlib.sha256(v.fat(other) + v.data(bm)).hexdigest())
    elif op == 'check':
        problems, files = Vol(sys.argv[2]).check()
        for p in problems:
            print(p)
        print(f'{len(files)} entries, {len(problems)} problems')
        sys.exit(1 if problems else 0)


if __name__ == '__main__':
    main()
