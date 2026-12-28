#!/usr/bin/env python3
"""sparsecheck.py FILE EXPECTED_RAW: FILE (a card-set sparse file) under the loader's rules
(512-byte headers, RAW and DONT_CARE only, chunks summing to the image, ending at the file's
end), expanded and compared with EXPECTED_RAW (holes as zeros; EXPECTED_RAW padded with
zeros to the image's size)."""
import struct, sys
f = open(sys.argv[1], 'rb').read()
exp = open(sys.argv[2], 'rb').read()
magic, major, minor, fh, ch, blk, total, chunks, _ = struct.unpack_from('<IHHHHIIII', f, 0)
assert magic == 0xED26FF3A and fh == 512 and ch == 512, (hex(magic), fh, ch)
pos, out = fh, bytearray()
for i in range(chunks):
    t, _, n, tot = struct.unpack_from('<HHII', f, pos)
    if t == 0xCAC1:
        assert tot == ch + n * blk, f'chunk {i}: {tot} for {n} blocks'
        out += f[pos + ch:pos + tot]
    elif t == 0xCAC3:
        assert tot == ch, f'chunk {i}: hole of {tot} bytes'
        out += bytes(n * blk)
    else:
        raise AssertionError(f'chunk {i}: type {t:#x}')
    pos += tot
assert len(out) == total * blk, f'{len(out) // blk} of {total} blocks'
assert pos == len(f), f'{len(f) - pos} bytes after the last chunk'
exp = exp + bytes(len(out) - len(exp))
assert out == exp, 'content differs at %d' % next(i for i in range(len(out)) if out[i] != exp[i])
print(f'{sys.argv[1]}: {chunks} chunks, {total} blocks, matches')
