#!/usr/bin/env python3
"""bootrepack.py OLD.img ZIMAGE NEW.img: OLD's header, ramdisk and second stage, ZIMAGE as the kernel (v0 header)."""
import hashlib, struct, sys

old, zimg, new = sys.argv[1:4]
b = open(old, 'rb').read()
assert b[:8] == b'ANDROID!'
f = list(struct.unpack_from('<10I', b, 8))
ksz, rsz, ssz, page = f[0], f[2], f[4], f[7]
pad = lambda n: (n + page - 1) // page * page
koff = page
roff = koff + pad(ksz)
soff = roff + pad(rsz)
ramdisk, second = b[roff:roff + rsz], b[soff:soff + ssz]
kernel = open(zimg, 'rb').read()
f[0] = len(kernel)
h = bytearray(b[:page])
struct.pack_into('<10I', h, 8, *f)
sha = hashlib.sha1()
for blob in (kernel, ramdisk, second):
    sha.update(blob)
    sha.update(struct.pack('<I', len(blob)))
sha.update(struct.pack('<I', 0))    # Lineage 15.1's mkbootimg: the empty dt
h[576:608] = sha.digest().ljust(32, b'\0')
out = bytes(h) + kernel.ljust(pad(len(kernel)), b'\0') + ramdisk.ljust(pad(rsz), b'\0') + second.ljust(pad(ssz), b'\0')
open(new, 'wb').write(out)
print('kernel', ksz, '->', len(kernel), 'ramdisk', rsz, 'second', ssz, 'size', len(out))
