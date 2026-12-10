#!/usr/bin/env python3
"""Convert an ext4 partition image (system-as-root, vendor) into an f2fs image.

    mkf2fs.py out/target/product/vita/system.img system.f2fs.img -t /
    mkf2fs.py vendor.img vendor.f2fs.img -t /vendor --replace lib/libgallium_dri.so=NEW.so

The image is uncompressed, of the ext4 image's (the partition's) size. Android mounts system
and vendor read-only; on the card they are sparse images whose holes read as zeros and
cannot be written, so nothing may ever mount them read-write (/system's writes go to the
overlay on /data). EROFS was dropped for this: its LZ4 clusters cost the Cortex-A9 a
decompression at every page-cache miss, 50 s of CPU in two minutes of app starts on the
DevKit (perfetto/README.md).

ext4tree.py reads the ext4 image; the tree is staged in a work directory and the build's
make_f2fs and sload_f2fs (f2fs-tools 1.11 with build-env/patches/external_f2fs-tools: the
root's owner, capabilities, system-as-root paths) write the image. Owner, mode and
capabilities come from a canned fs_config made from the ext4 inodes; SELinux labels from the
build's file_contexts, the lookup that labelled the ext4 image. sload's debug output, every
file's label, owner, mode and capabilities as written, is checked against the ext4 inodes,
and fsck.f2fs checks the result. mtimes keep their seconds. Hard links, device nodes, FIFOs
and sockets, and xattrs other than security.selinux and security.capability stop the run
(sload makes none of them; neither image has any).

--replace PATH=FILE (repeatable) puts FILE's contents in place of the image's PATH, as
ext4tree.replace. --add PATH=FILE (repeatable) adds a file the image does not have yet, root's,
0644, labelled as the files beside it (ext4tree.add).
"""

import argparse
import os
import platform
import re
import shutil
import stat
import struct
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ext4tree                    # noqa: E402
from ext4tree import fail          # noqa: E402

TOP = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '../../../..'))
HOST_ARCH = 'linux-arm64' if platform.machine() in ('aarch64', 'arm64') else 'linux-x86'
TOOLS = os.path.join(TOP, 'out/soong/host', HOST_ARCH, 'bin')
FILE_CONTEXTS = 'obj/ETC/file_contexts.bin_intermediates/file_contexts.bin'
XATTRS = {b'security.selinux', b'security.capability'}
VFS_CAP_REVISION_2_EFFECTIVE = 0x02000001
PERMS = re.compile(r'(\S*) -> mode = 0x([0-9a-f]+), uid = 0x([0-9a-f]+), gid = 0x([0-9a-f]+), '
                   r'capabilities = 0x([0-9a-f]+)')
LABEL = re.compile(r'(\S*) \((\d+)\) -> SELinux context = (\S+)')


def capabilities(node):
    """fs_config's capabilities of a security.capability value e2fsdroid wrote, or 0."""
    value = node.xattrs.get(b'security.capability')
    if value is None:
        return 0
    if len(value) != 20:
        fail(f'{node.paths[0]!r}: security.capability of {len(value)} bytes')
    magic, perm0, inh0, perm1, inh1 = struct.unpack('<5I', value)
    if magic != VFS_CAP_REVISION_2_EFFECTIVE or inh0 or inh1 or not (perm0 or perm1):
        fail(f'{node.paths[0]!r}: security.capability {value.hex()} is not the form sload writes')
    return perm0 | perm1 << 32


def device_path(mount, path):
    """The file's path on the device: path is relative to the image's root (b'' for it)."""
    if not path:
        return mount
    return (mount.rstrip('/') + '/' + os.fsdecode(path))


def stage(work, tree):
    """The tree under work/root: files linked from work/data, mtimes from the ext4 inodes."""
    root = os.path.join(work, 'root')
    entries = sorted((p, node) for node in tree.values() for p in node.paths)
    for path, node in entries:
        dest = os.path.join(root, os.fsdecode(path))
        kind = stat.S_IFMT(node.mode)
        if kind == stat.S_IFDIR:
            os.mkdir(dest)
        elif kind == stat.S_IFREG:
            os.link(os.path.join(work, 'data', str(node.ino)), dest)
        else:
            os.symlink(node.target, dest)
    # deepest first, so a directory's mtime is set after its entries were made
    for path, node in sorted(entries, key=lambda e: -e[0].count(b'/')):
        ns = node.mtime * 1000000000 + node.nsec
        os.utime(os.path.join(root, os.fsdecode(path)), ns=(ns, ns), follow_symlinks=False)
    return root


def canned_fs_config(work, tree, mount):
    path = os.path.join(work, 'fs_config')
    lines = []
    for node in tree.values():
        for p in node.paths:
            if not p:
                continue
            key = device_path(mount, p).lstrip('/')
            lines.append(f'{key} {node.uid} {node.gid} {node.mode & 0o7777:o} '
                         f'capabilities={capabilities(node):#x}\n')
    with open(path, 'w') as f:
        f.writelines(sorted(lines))
    return path


def check_tree(tree):
    for node in tree.values():
        kind = stat.S_IFMT(node.mode)
        if kind not in (stat.S_IFREG, stat.S_IFDIR, stat.S_IFLNK):
            fail(f'{node.paths[0]!r}: mode {node.mode:o} (sload makes files, directories and '
                 f'symlinks only)')
        if len(node.paths) > 1:
            fail(f'{node.paths[0]!r} is hard-linked as {node.paths[1:]!r} (sload makes none)')
        if any(c in node.paths[0] for c in b' \n\t'):
            fail(f'{node.paths[0]!r}: white space (the canned fs_config splits on it)')
        extra = set(node.xattrs) - XATTRS
        if extra:
            fail(f'{node.paths[0]!r}: xattrs {sorted(extra)!r} (only {sorted(XATTRS)!r})')
        if b'security.selinux' not in node.xattrs:
            fail(f'{node.paths[0]!r} has no SELinux label')
    root = tree[2]
    if root.mode != stat.S_IFDIR | 0o755:
        fail(f'the root is {root.mode:o}; make_f2fs makes it 40755')


def check_sload(output, tree, mount):
    """Every inode's label, owner, mode and capabilities as sload wrote them."""
    perms, labels = {}, {}
    for line in output.splitlines():
        m = PERMS.fullmatch(line.strip())
        if m:
            if m.group(1) in perms:
                fail(f'sload set {m.group(1)} twice')
            perms[m.group(1)] = tuple(int(g, 16) for g in m.groups()[1:])
            continue
        m = LABEL.fullmatch(line.strip())
        if m:
            if m.group(1) in labels:
                fail(f'sload labelled {m.group(1)} twice')
            labels[m.group(1)] = m.group(3)
    bad = 0
    for node in tree.values():
        path = device_path(mount, node.paths[0])
        want = node.xattrs[b'security.selinux'].rstrip(b'\0').decode()
        if labels.pop(path, None) != want:
            print(f'{path}: label not {want}', file=sys.stderr)
            bad += 1
        if not node.paths[0]:
            continue
        got = perms.pop(path, None)
        if got != (node.mode, node.uid, node.gid, capabilities(node)):
            print(f'{path}: sload set {got}, the ext4 inode has '
                  f'{(node.mode, node.uid, node.gid, capabilities(node))}', file=sys.stderr)
            bad += 1
    for path in list(perms) + list(labels):
        print(f'{path}: set by sload, not in the ext4 image', file=sys.stderr)
        bad += 1
    if bad:
        fail(f'{bad} differences between sload and the ext4 image')


def run(cmd, **kw):
    print(' '.join(cmd), flush=True)
    return subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, universal_newlines=True,
                          errors='replace', **kw)


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('ext4', help='raw ext4 image (system.img, vendor.img), only read')
    parser.add_argument('output', help='f2fs image to write')
    parser.add_argument('-t', '--mount-point', required=True,
                        help='where Android mounts it: / (system as root) or /vendor')
    parser.add_argument('--file-contexts', help='the build\'s file_contexts.bin (default '
                        f'{FILE_CONTEXTS} next to the ext4 image)')
    parser.add_argument('--f2fs-tools', default=TOOLS,
                        help=f'make_f2fs, sload_f2fs and fsck.f2fs (default {TOOLS})')
    parser.add_argument('--work-dir', help='for the staged tree (default OUTPUT.work, '
                        'removed on success)')
    parser.add_argument('--replace', action='append', default=[], metavar='PATH=FILE',
                        help="FILE's contents in place of the image's PATH (repeatable)")
    parser.add_argument('--add', action='append', default=[], metavar='PATH=FILE',
                        help="FILE as the image's new PATH (repeatable)")
    parser.add_argument('--remove', action='append', default=[], metavar='PATH',
                        help="the image's PATH left out, a directory with all under it "
                        "(repeatable)")
    args = parser.parse_args()

    mount = args.mount_point
    if not mount.startswith('/') or (mount != '/' and mount.endswith('/')):
        fail(f'mount point {mount}: / or /NAME')
    if not shutil.which('debugfs'):
        fail('debugfs not found: install e2fsprogs')
    image = os.path.abspath(args.ext4)
    output = os.path.abspath(args.output)
    contexts = os.path.abspath(args.file_contexts or
                               os.path.join(os.path.dirname(image), FILE_CONTEXTS))
    if not os.path.isfile(contexts):
        fail(f'{contexts} is missing: pass --file-contexts')
    tools = {t: os.path.join(args.f2fs_tools, t) for t in ('make_f2fs', 'sload_f2fs', 'fsck.f2fs')}
    for path in tools.values():
        if not os.access(path, os.X_OK):
            fail(f'{path} is missing: build it (build-env/README, external/f2fs-tools)')
    ext4tree.ext4_uuid(image)
    size = os.path.getsize(image)
    work = os.path.abspath(args.work_dir or output + '.work')
    try:
        os.makedirs(work)
    except FileExistsError:
        fail(f'{work} exists (left by an earlier run?): remove it or pass another --work-dir')

    tree = ext4tree.read_tree(image, work)
    check_tree(tree)
    ext4tree.dump(image, work, tree)
    ext4tree.replace(work, tree, args.replace)
    ext4tree.add(work, tree, args.add)
    ext4tree.remove(tree, args.remove)
    root = stage(work, tree)
    config = canned_fs_config(work, tree, mount)

    partial = output + '.partial'
    with open(partial, 'wb') as f:
        f.truncate(size)
    label = 'system' if mount == '/' else mount.strip('/')
    r = run([tools['make_f2fs'], '-f', '-l', label, '-R', f'{tree[2].uid}:{tree[2].gid}', partial])
    if r.returncode != 0:
        fail(f'make_f2fs failed ({r.returncode}):\n{r.stdout}{r.stderr}')
    r = run([tools['sload_f2fs'], '-d', '2', '-f', root, '-t', mount, '-C', config,
             '-s', contexts, partial])
    if r.returncode != 0:
        fail(f'sload_f2fs failed ({r.returncode}):\n{r.stderr}{r.stdout[-4000:]}')
    check_sload(r.stdout, tree, mount)
    r = run([tools['fsck.f2fs'], '-f', partial])
    if r.returncode != 0 or re.search(r'\[Fail\]|Fail ', r.stdout):
        fail(f'fsck.f2fs found errors ({r.returncode}):\n{r.stdout[-4000:]}{r.stderr}')
    os.replace(partial, output)

    used = sum(node.size for node in tree.values() if stat.S_ISREG(node.mode))
    print(f'{output}: {size} bytes, {len(tree)} inodes, {used} bytes of files; '
          'labels, owners, modes and capabilities as the ext4 image')
    shutil.rmtree(work)


if __name__ == '__main__':
    main()
