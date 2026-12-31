#!/usr/bin/env python3
"""Convert an ext4 system-as-root image into a Hybrid EROFS image.

    mkerofs.py out/target/product/vita/system.img system.erofs.img

Uses ext4tree.py to extract every inode (mode, uid, gid, mtime, symlinks,
security.selinux, security.capability) into a PAX tar stream and feeds it
to mkfs.erofs --tar=f with tools/compress-hints.txt (LZ4HC for VitaChromium
and cold assets; uncompressed for boot/framework/SystemUI).
"""

import argparse
import os
import shutil
import stat
import subprocess
import sys
import tarfile
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ext4tree                    # noqa: E402
from ext4tree import fail          # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_HINTS = os.path.join(HERE, 'compress-hints.txt')


def find_tool(name):
    for candidate in (
        shutil.which(name),
        os.path.join('/tmp/erofs-tools/usr/bin', name),
    ):
        if candidate and os.path.isfile(candidate) and os.access(candidate, os.X_OK):
            return candidate
    fail(f'{name} not found; install erofs-utils')


def write_pax_tar(tar_path, work, tree):
    entries = sorted((p, node) for node in tree.values() for p in node.paths)
    with tarfile.open(tar_path, 'w', format=tarfile.PAX_FORMAT,
                      encoding='utf-8', errors='surrogateescape') as tf:
        for path, node in entries:
            name = os.fsdecode(path) if path else '.'
            ti = tarfile.TarInfo(name)
            ti.mode = node.mode & 0o7777
            ti.uid = node.uid
            ti.gid = node.gid
            ti.mtime = node.mtime
            pax = {}
            for k, v in node.xattrs.items():
                if k == b'security.selinux':
                    v = v.rstrip(b'\0')
                pax['SCHILY.xattr.' + k.decode('ascii')] = v.decode('utf-8', 'surrogateescape')
            if pax:
                ti.pax_headers = pax

            kind = stat.S_IFMT(node.mode)
            if kind == stat.S_IFDIR:
                ti.type = tarfile.DIRTYPE
                tf.addfile(ti)
            elif kind == stat.S_IFLNK:
                ti.type = tarfile.SYMTYPE
                ti.linkname = os.fsdecode(node.target)
                tf.addfile(ti)
            elif kind == stat.S_IFREG:
                ti.type = tarfile.REGTYPE
                data_path = os.path.join(work, 'data', str(node.ino))
                ti.size = os.path.getsize(data_path)
                with open(data_path, 'rb') as f:
                    tf.addfile(ti, f)
            else:
                fail(f'{name!r}: unsupported inode mode {node.mode:o}')


def main():
    p = argparse.ArgumentParser(description='Convert an ext4 image to Hybrid EROFS.')
    p.add_argument('src', help='ext4 input image (e.g. out/target/product/vita/system.img)')
    p.add_argument('dst', help='EROFS output image (e.g. system.erofs.img)')
    p.add_argument('--hints', default=DEFAULT_HINTS, help='compress-hints file')
    p.add_argument('--replace', action='append', default=[], metavar='PATH=FILE')
    p.add_argument('--add', action='append', default=[], metavar='PATH=FILE')
    args = p.parse_args()

    mkfs = find_tool('mkfs.erofs')
    fsck = find_tool('fsck.erofs')

    with tempfile.TemporaryDirectory(prefix='mkerofs.') as work:
        tree = ext4tree.read_tree(args.src, work)
        ext4tree.dump(args.src, work, tree)
        ext4tree.replace(work, tree, args.replace)
        ext4tree.add(work, tree, args.add)

        tar_path = os.path.join(work, 'tree.tar')
        write_pax_tar(tar_path, work, tree)

        if os.path.exists(args.dst):
            os.unlink(args.dst)
        cmd = [
            mkfs,
            '-zlz4hc,9',
            '-C32768',
            f'--compress-hints={args.hints}',
            # Avoid mkfs.erofs 1.7.1 --tar=f leaving st_mtim.tv_nsec uninitialized
            # on extended inodes (negative tv_nsec breaks Java StructTimespec).
            '--ignore-mtime',
            '--tar=f',
            args.dst,
            tar_path,
        ]
        subprocess.run(cmd, check=True)
        subprocess.run([fsck, args.dst], check=True)


if __name__ == '__main__':
    main()
