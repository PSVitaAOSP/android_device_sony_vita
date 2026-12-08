#!/usr/bin/env python3
"""Split emmc.img (mkemmc.py) into one file per partition, for ux0:data/android.

The loader maps <dir>/emmc.img when it exists, otherwise the files that
<dir>/emmc.parts lists, one after another, as the same disk: Linux and the
boot loader see no difference.  Updating the kernel then means copying the
32 MiB boot.img rather than 4 GiB, and userdata.img (Android's /data) can
stay on the card across updates.

    gpt.bin         protective MBR and primary GPT, up to the first partition
    <name>.img      each partition at its full size (boot.img, system.img, ...)
    gpt-backup.bin  backup GPT after the last partition
    emmc.parts      those file names in disk order

A partition file must keep its size: the next one starts where it ends.
The GPT gets new partition GUIDs from every mkemmc.py run, so gpt.bin and
gpt-backup.bin go along with any partition from a new build (they are small).
Zero blocks are skipped with seek, so the files are sparse on the host; copy
them to the card in full (the loader refuses a file whose exFAT valid data
length is short).

With --sparse, the partitions Android only reads (boot, system, vendor,
recovery) are written as Android sparse images (the name stays), leaving out
their zero blocks: far less to copy and to keep on the card.  The loader
maps them in place: each raw chunk's data as card sectors, each gap as a hole
that reads as zeros and holds nothing on the card.  The file and chunk headers are 512
bytes (the format's file_hdr_sz and chunk_hdr_sz; libsparse, simg2img and
fastboot read them), so every chunk's data starts on a card sector.
userdata, cache and misc are written to and stay full images.
"""

import argparse
import os
import struct
import sys

SECTOR = 512
BLOCK = 1 << 20


def read_gpt(f):
    f.seek(SECTOR)
    hdr = f.read(92)
    if hdr[:8] != b'EFI PART':
        sys.exit('no GPT at sector 1')
    last_usable, = struct.unpack_from('<Q', hdr, 48)
    entries_lba, count, size = struct.unpack_from('<QII', hdr, 72)
    f.seek(entries_lba * SECTOR)
    parts = []
    for i in range(count):
        e = f.read(size)
        if e[:16] == bytes(16):
            continue
        first, last = struct.unpack_from('<QQ', e, 32)
        name = e[56:128].decode('utf-16-le').rstrip('\0')
        parts.append((first, last, name))
    parts.sort()
    return parts, last_usable


def copy_range(src, dst_path, start, count):
    """Writes count sectors of src from sector start to dst_path, sparse."""
    zero = bytes(BLOCK)
    with open(dst_path, 'wb') as out:
        out.truncate(count * SECTOR)
        src.seek(start * SECTOR)
        left = count * SECTOR
        pos = 0
        while left:
            data = src.read(min(BLOCK, left))
            if not data:
                sys.exit(f'{dst_path}: input ends early')
            if data != zero[:len(data)]:
                out.seek(pos)
                out.write(data)
            pos += len(data)
            left -= len(data)


SPARSE_BLOCK = 4096
# A hole is an extent of the handoff's VITA_HANDOFF_MAX_EXTENTS (256) for all the files:
# zero runs shorter than this stay data. An f2fs image's metadata areas and logs leave
# many short ones (vendor: 70 holes for 24 MiB; 10 at this size, 1 MiB more on the card).
MIN_HOLE = (1 << 20) // SPARSE_BLOCK
SPARSE_MAGIC = 0xed26ff3a
SPARSE_HEADER = 512             # file_hdr_sz and chunk_hdr_sz: data on card sectors
CHUNK_RAW, CHUNK_DONT_CARE = 0xcac1, 0xcac3
READ_ONLY = {'boot.img', 'system.img', 'vendor.img', 'recovery.img'}


def header(fmt, *values):
    data = struct.pack(fmt, *values)
    return data + bytes(SPARSE_HEADER - len(data))


def write_sparse(src, dst_path, start, count):
    """Writes count sectors of src from sector start to dst_path as a sparse image."""
    size = count * SECTOR
    if size % SPARSE_BLOCK:
        sys.exit(f'{dst_path}: {size} bytes is not a whole number of {SPARSE_BLOCK} byte blocks')
    zero = bytes(SPARSE_BLOCK)

    def blocks():
        src.seek(start * SECTOR)
        left = size
        while left:
            data = src.read(min(BLOCK, left))
            if not data or len(data) % SPARSE_BLOCK:
                sys.exit(f'{dst_path}: input ends early')
            left -= len(data)
            for off in range(0, len(data), SPARSE_BLOCK):
                yield data[off:off + SPARSE_BLOCK]

    zeros = []                  # [zero?, blocks], from a first pass
    for block in blocks():
        z = block == zero
        if zeros and zeros[-1][0] == z:
            zeros[-1][1] += 1
        else:
            zeros.append([z, 1])
    runs = []                   # [raw?, blocks]: the chunks
    for z, n in zeros:
        raw = not z or n < MIN_HOLE
        if runs and runs[-1][0] == raw:
            runs[-1][1] += n
        else:
            runs.append([raw, n])
    data = blocks()
    with open(dst_path, 'wb') as out:
        out.write(header('<IHHHHIIII', SPARSE_MAGIC, 1, 0, SPARSE_HEADER, SPARSE_HEADER,
                         SPARSE_BLOCK, size // SPARSE_BLOCK, len(runs), 0))
        for raw, n in runs:
            if raw:
                out.write(header('<HHII', CHUNK_RAW, 0, n, SPARSE_HEADER + n * SPARSE_BLOCK))
                for _ in range(n):
                    out.write(next(data))
            else:
                out.write(header('<HHII', CHUNK_DONT_CARE, 0, n, SPARSE_HEADER))
                for _ in range(n):
                    next(data)
        return out.tell()


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('emmc', help='emmc.img from mkemmc.py')
    parser.add_argument('outdir', help='directory for the pieces and emmc.parts')
    parser.add_argument('--sparse', action='store_true',
                        help='write boot, system, vendor and recovery as Android sparse images')
    args = parser.parse_args()

    total = os.path.getsize(args.emmc) // SECTOR
    os.makedirs(args.outdir, exist_ok=True)
    with open(args.emmc, 'rb') as f:
        parts, last_usable = read_gpt(f)
        pieces = [('gpt.bin', 0, parts[0][0])]
        pos = parts[0][0]
        for first, last, name in parts:
            if first != pos:
                sys.exit(f'{name} starts at sector {first}, not {pos}: a gap')
            pieces.append((f'{name}.img', first, last - first + 1))
            pos = last + 1
        pieces.append(('gpt-backup.bin', pos, total - pos))

        for name, start, count in pieces:
            path = os.path.join(args.outdir, name)
            if args.sparse and name in READ_ONLY:
                n = write_sparse(f, path, start, count)
                print(f'{name:15} {start * SECTOR >> 20:6} MiB  {count * SECTOR:11} bytes'
                      f', sparse {n:11} bytes')
            else:
                copy_range(f, path, start, count)
                print(f'{name:15} {start * SECTOR >> 20:6} MiB  {count * SECTOR:11} bytes')
    with open(os.path.join(args.outdir, 'emmc.parts'), 'w') as m:
        m.write(''.join(name + '\n' for name, _, _ in pieces))
    print(f'{args.outdir}/emmc.parts: {len(pieces)} files, {total * SECTOR >> 20} MiB')


if __name__ == '__main__':
    main()
