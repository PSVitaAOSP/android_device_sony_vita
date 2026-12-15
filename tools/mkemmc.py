#!/usr/bin/env python3
"""Build ux0:data/android/emmc.img (and optionally ux0:data/android/sdcard) for the Vita.

emmc.img is a GPT disk with the partitions the boot chain and Android look
for by name:

    boot      boot.img: the kernel and the DTBs (the loader reads it)
    system    system.f2fs.img, mounted read-only as / (root=PARTLABEL=system): the
              build's system.img as f2fs (tools/mkf2fs.py)
    vendor    vendor.f2fs.img, mounted read-only by the first stage (device tree
              fstab): the build's vendor.img as f2fs (tools/mkf2fs.py)
    userdata  userdata.img, /data
    cache     cache.img, /cache
    recovery  recovery.img: the recovery's kernel, ramdisk and DTBs
    misc      misc.img: the bootloader message (BCB) Android writes

recovery and misc come after cache, so the others keep their offsets.
The images must be raw (TARGET_USERIMAGES_SPARSE_EXT_DISABLED). A missing
cache.img, userdata.img, recovery.img or misc.img leaves an empty partition
(zeros) of the given size; fs_mgr formats cache and userdata on first boot
("formattable"). Runs of zeros are skipped with seek, so the output is
sparse on the host.

The boot loader maps the file to the disk vitaemmc through its extents on
the memory card; nothing here depends on where the file lands.

sdcard, the external storage, is a FAT32 file system without a partition
table (vold takes the whole disk then), made with mkfs.vfat.
"""

import argparse
import binascii
import os
import shutil
import struct
import subprocess
import sys
import uuid

SECTOR = 512
ALIGN = 4 << 20                 # partitions start on 4 MiB SD AU boundaries
ENTRIES = 128
ENTRY_SIZE = 128

LINUX_FS = uuid.UUID('0fc63daf-8483-4772-8e79-3d69d8477de4')
ANDROID_BOOT = uuid.UUID('49a4d17f-93a3-45c1-a0de-f50b2ebe2599')

# name, image, size (BoardConfig.mk), type
PARTITIONS = [
    ('boot', 'boot.img', 32 << 20, ANDROID_BOOT),
    ('system', 'system.erofs.img', 1610612736, LINUX_FS),
    ('vendor', 'vendor.f2fs.img', 268435456, LINUX_FS),
    ('userdata', 'userdata.f2fs.img', 2147483648, LINUX_FS),
    ('cache', 'cache.img', 16777216, LINUX_FS),
    ('recovery', 'recovery.img', 32 << 20, ANDROID_BOOT),
    ('misc', 'misc.img', 1 << 20, LINUX_FS),
]
OPTIONAL = {'userdata', 'cache', 'recovery', 'misc'}


def parse_size(text):
    units = {'K': 1 << 10, 'M': 1 << 20, 'G': 1 << 30}
    if text[-1:].upper() in units:
        return int(text[:-1]) * units[text[-1:].upper()]
    return int(text)


def align(value):
    return (value + ALIGN - 1) // ALIGN * ALIGN


def copy_sparse(src, out, offset):
    """Copies src to out at offset, seeking over zero blocks."""
    block = 1 << 20
    zero = bytes(block)
    with open(src, 'rb') as f:
        pos = offset
        while True:
            data = f.read(block)
            if not data:
                break
            if data != zero[:len(data)]:
                out.seek(pos)
                out.write(data)
            pos += len(data)


def gpt_header(disk_guid, current, backup, first, last, entries_lba, entries_crc):
    fields = struct.pack('<8sIIIIQQQQ16sQIII', b'EFI PART', 0x00010000, 92, 0, 0,
                         current, backup, first, last, disk_guid.bytes_le,
                         entries_lba, ENTRIES, ENTRY_SIZE, entries_crc)
    crc = binascii.crc32(fields) & 0xffffffff
    fields = fields[:16] + struct.pack('<I', crc) + fields[20:]
    return fields + bytes(SECTOR - len(fields))


def find_make_f2fs():
    for candidate in (
        os.path.join(os.environ.get('ANDROID_HOST_OUT', ''), 'bin', 'make_f2fs'),
        shutil.which('make_f2fs'),
        shutil.which('mkfs.f2fs'),
    ):
        if candidate and os.path.isfile(candidate) and os.access(candidate, os.X_OK):
            return candidate
    return None


def make_f2fs_image(path, size):
    tool = find_make_f2fs()
    if not tool:
        sys.exit('make_f2fs not found; run "m make_f2fs" or put mkfs.f2fs on PATH')
    with open(path, 'wb') as f:
        f.truncate(size)
    subprocess.run([tool, '-f', '-l', 'userdata', '-s', '2', path], check=True,
                   stdout=subprocess.DEVNULL)


def build_emmc(product, output):
    layout = []
    lba = align(34 * SECTOR) // SECTOR
    for name, image, size, ptype in PARTITIONS:
        path = os.path.join(product, image)
        if not os.path.exists(path) and name == 'userdata':
            make_f2fs_image(path, size)
        if os.path.exists(path):
            length = os.path.getsize(path)
        elif name in OPTIONAL:
            path, length = None, 0
        else:
            hint = (': tools/mkf2fs.py makes it from {}.img'.format(name)
                    if name in ('system', 'vendor') else '')
            sys.exit('{} is missing{}'.format(path, hint))
        size = align(max(size, length))
        if length > size:
            sys.exit(f'{image} ({length} bytes) does not fit {size}')
        layout.append((name, path, lba, size // SECTOR, ptype))
        lba += size // SECTOR

    last_usable = lba - 1
    total = lba + 33                     # backup entries + header
    entries = bytearray(ENTRIES * ENTRY_SIZE)
    for i, (name, _, start, count, ptype) in enumerate(layout):
        entries[i * ENTRY_SIZE:(i + 1) * ENTRY_SIZE] = struct.pack(
            '<16s16sQQQ72s', ptype.bytes_le, uuid.uuid4().bytes_le, start,
            start + count - 1, 0, name.encode('utf-16-le'))
    entries_crc = binascii.crc32(entries) & 0xffffffff
    disk_guid = uuid.uuid4()
    first_usable = layout[0][2]

    # Protective MBR
    mbr = bytearray(SECTOR)
    mbr[446:462] = struct.pack('<B3sB3sII', 0, b'\x00\x02\x00', 0xee, b'\xff\xff\xff', 1,
                               min(total - 1, 0xffffffff))
    mbr[510:512] = b'\x55\xaa'

    with open(output, 'wb') as out:
        out.truncate(total * SECTOR)
        out.write(mbr)
        out.write(gpt_header(disk_guid, 1, total - 1, first_usable, last_usable, 2,
                             entries_crc))
        out.write(entries)
        for name, path, start, count, _ in layout:
            if path:
                copy_sparse(path, out, start * SECTOR)
            print(f'{name:9} {start * SECTOR >> 20:6} MiB  {count * SECTOR >> 20:5} MiB'
                  f'  {os.path.basename(path) if path else "(empty)"}')
        out.seek((total - 33) * SECTOR)
        out.write(entries)
        out.write(gpt_header(disk_guid, total - 1, 1, first_usable, last_usable,
                             total - 33, entries_crc))
    print(f'{output}: {total * SECTOR >> 20} MiB')


def build_sdcard(output, size):
    with open(output, 'wb') as f:
        f.truncate(size)
    subprocess.run(['mkfs.vfat', '-F', '32', '-n', 'VITA SD', output], check=True,
                   stdout=subprocess.DEVNULL)
    print(f'{output}: {size >> 20} MiB FAT32')


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('product', help='out/target/product/vita')
    parser.add_argument('output', help='emmc.img to write')
    parser.add_argument('--sdcard', help='also write the sdcard image here')
    parser.add_argument('--sdcard-size', default='1G')
    args = parser.parse_args()
    build_emmc(args.product, args.output)
    if args.sdcard:
        build_sdcard(args.sdcard, parse_size(args.sdcard_size))


if __name__ == '__main__':
    main()
