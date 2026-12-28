"""Read an ext4 partition image (system-as-root, vendor) as an ordinary user, nothing mounted.

debugfs reads the image (read-only) in three runs of one script each: `ls -p` of every
directory for the tree, `stat` of every inode for its type, mode, uid, gid, size, links,
mtime and xattrs, and `dump` of every file (plus `ea_get` of the xattr values stat leaves
out, those of 40 bytes and more). Anything debugfs prints that is not parsed here stops
the run. mkf2fs.py builds the partition's f2fs image from it.

replace() puts a file's contents in place of the image's PATH (relative to the image's
root), keeping its mode, owner, xattrs and mtime: a rebuilt library goes into an existing
image without rebuilding it.
"""

import os
import re
import shutil
import stat
import struct
import subprocess
import sys
import time
import uuid

TYPES = {
    b'regular': stat.S_IFREG, b'directory': stat.S_IFDIR, b'symlink': stat.S_IFLNK,
    b'character special': stat.S_IFCHR, b'block special': stat.S_IFBLK, b'FIFO': stat.S_IFIFO,
    b'socket': stat.S_IFSOCK,
}
# Large inodes (256 bytes) carry a project id, nanoseconds, crtime and the extra
# fields' size; small ones (128 bytes, the vendor image) none of them.
TIME = rb'0x[0-9a-f]{8}(?::[0-9a-f]{8})? -- [^\n]*\n'
STAT = re.compile(
    rb'Inode: (\d+)   Type: ([A-Za-z ]+?)    Mode:  0([0-7]{3,4})   Flags: 0x([0-9a-f]+)\n'
    rb'Generation: \d+    Version: 0x[0-9a-f]{8}(?::[0-9a-f]{8})?\n'
    rb'User: +(\d+)   Group: +(\d+)(?:   Project: +\d+)?   Size: (\d+)\n'
    rb'File ACL: \d+\n'
    rb'Links: (\d+)   Blockcount: \d+\n'
    rb'Fragment:  Address: \d+    Number: \d+    Size: \d+\n'
    rb' ?ctime: ' + TIME + rb' ?atime: ' + TIME +
    rb' ?mtime: 0x([0-9a-f]{8})(?::([0-9a-f]{8}))? -- [^\n]*\n'
    rb'(?:crtime: ' + TIME + rb')?'
    rb'(?:Size of extra inode fields: \d+\n)?'
    rb'(?:Extended attributes:\n((?:  [^\n]*\n)+))?')
XATTR = re.compile(rb'  ([A-Za-z0-9._-]+) \((\d+)\)(?: = ([ -~]*))?')
LS = re.compile(rb'/(\d+)/([0-7]{6})/(\d+)/(\d+)/([^/\n]+)/(\d*)/')
DEVICE = re.compile(rb'(?:\(New-style\) )?Device major/minor number: (\d+):(\d+) '
                    rb'\(hex [0-9a-f]+:[0-9a-f]+\)\n')
BLOCKS = re.compile(rb'(?:EXTENTS|BLOCKS):\n[ -~\n]*')
ESCAPES = {ord('a'): 7, ord('b'): 8, ord('f'): 12, ord('n'): 10, ord('t'): 9, ord('v'): 11,
           ord('\\'): 92, ord("'"): 39, ord('"'): 34}
EXT4_INLINE_DATA_FL = 0x10000000


def fail(msg):
    sys.exit(f'error: {msg}')


class Inode:
    def __init__(self, ino, mode, uid, gid, size, links, mtime, nsec, xattrs):
        self.ino, self.mode, self.uid, self.gid = ino, mode, uid, gid
        self.size, self.links, self.mtime, self.nsec = size, links, mtime, nsec
        self.xattrs = xattrs          # name -> bytes, or None until ea_get fetched it
        self.target = None
        self.rdev = None
        self.paths = []


def debugfs(image, work, commands):
    """Runs commands in one debugfs script; returns each command's output (bytes)."""
    image = os.path.abspath(image)
    script = os.path.join(work, 'debugfs.cmd')
    with open(script, 'wb') as f:
        f.write(b''.join(c + b'\n' for c in commands))
    env = dict(os.environ, LC_ALL='C', DEBUGFS_PAGER='__none__', PAGER='__none__')
    r = subprocess.run(['debugfs', '-f', script, image], cwd=work, env=env,
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    err = re.sub(rb'^debugfs [0-9.]+ \([^)]*\)\n', b'', r.stderr)
    if r.returncode != 0 or err:
        fail(f'debugfs failed ({r.returncode}):\n{err.decode(errors="replace")}')
    out, pos, outputs = r.stdout, 0, []
    for i, cmd in enumerate(commands):
        marker = b'debugfs: ' + cmd + b'\n'
        if not out.startswith(marker, pos):
            fail(f'debugfs output out of step at "{cmd.decode()}"')
        pos += len(marker)
        if i + 1 < len(commands):
            end = out.find(b'debugfs: ' + commands[i + 1] + b'\n', pos)
            if end < 0:
                fail(f'debugfs output out of step after "{cmd.decode()}"')
        else:
            end = len(out)
        outputs.append(out[pos:end])
        pos = end
    return outputs


def c_string(text):
    """Reverses debugfs print_c_string."""
    out, i = bytearray(), 0
    while i < len(text):
        ch = text[i]
        if ch == ord('"'):
            fail(f'unescaped quote in xattr value {text!r}')
        if ch != ord('\\'):
            out.append(ch)
            i += 1
        elif re.fullmatch(rb'[0-7]{3}', text[i + 1:i + 4]):
            out.append(int(text[i + 1:i + 4], 8))
            i += 4
        elif i + 1 < len(text) and text[i + 1] in ESCAPES:
            out.append(ESCAPES[text[i + 1]])
            i += 2
        else:
            fail(f'unknown escape in xattr value {text!r}')
    return bytes(out)


def parse_xattrs(block, ino):
    xattrs = {}
    for line in block.splitlines():
        m = XATTR.fullmatch(line)
        if not m:
            fail(f'inode {ino}: unparsed xattr line {line!r}')
        name, length, value = m.group(1), int(m.group(2)), m.group(3)
        if name in xattrs:
            fail(f'inode {ino}: xattr {name.decode()} twice')
        if not name.startswith((b'security.', b'trusted.', b'user.')):
            fail(f'inode {ino}: xattr {name.decode()} (debugfs translates system.* '
                 f'values; not handled here)')
        if value is None:
            if length and length < 40:
                fail(f'inode {ino}: xattr {name.decode()} ({length}) without a value')
            data = b'' if length == 0 else None
        elif value.startswith(b'"'):
            if len(value) < 2 or not value.endswith(b'"'):
                fail(f'inode {ino}: unparsed xattr value {value!r}')
            data = c_string(value[1:-1])
        elif re.fullmatch(rb'(?:[0-9a-f]{2} )+', value):
            data = bytes.fromhex(value.decode())
        else:
            fail(f'inode {ino}: unparsed xattr value {value!r}')
        if data is not None and len(data) != length:
            fail(f'inode {ino}: xattr {name.decode()} is {len(data)} bytes, debugfs says {length}')
        xattrs[name] = data if data is not None else length
    return xattrs


def parse_stat(text, ino):
    m = STAT.match(text)
    if not m or int(m.group(1)) != ino:
        fail(f'inode {ino}: unparsed stat output:\n{text.decode(errors="replace")}')
    kind = TYPES.get(m.group(2))
    if kind is None:
        fail(f'inode {ino}: unknown type {m.group(2).decode()}')
    if int(m.group(4), 16) & EXT4_INLINE_DATA_FL:
        fail(f'inode {ino}: inline data is not handled here')
    extra = int(m.group(10), 16) if m.group(10) else 0
    mtime = struct.unpack('<i', struct.pack('<I', int(m.group(9), 16)))[0] + ((extra & 3) << 32)
    node = Inode(ino, kind | int(m.group(3), 8), int(m.group(5)), int(m.group(6)),
                 int(m.group(7)), int(m.group(8)), mtime, extra >> 2,
                 parse_xattrs(m.group(11) or b'', ino))
    tail = re.sub(rb'^Inode checksum: 0x[0-9a-f]{8}\n', b'', text[m.end():])
    if kind == stat.S_IFLNK and tail.startswith(b'Fast link dest: "'):
        target = tail[17:17 + node.size]
        if len(target) != node.size or tail[17 + node.size:] != b'"\n':
            fail(f'inode {ino}: fast symlink target is not {node.size} bytes')
        node.target = target
    elif kind in (stat.S_IFCHR, stat.S_IFBLK):
        d = DEVICE.fullmatch(tail)
        if not d:
            fail(f'inode {ino}: unparsed device line {tail!r}')
        node.rdev = (int(d.group(1)), int(d.group(2)))
    elif not BLOCKS.fullmatch(tail):
        fail(f'inode {ino}: unparsed stat tail {tail!r}')
    return node


def read_tree(image, work):
    """Returns {ino: Inode} with every path (bytes, b'' for the root) in Inode.paths."""
    inodes = {}
    listed = {}                       # ino -> (mode, uid, gid) as ls -p shows it
    level = [(b'', 2)]
    listed[2] = None
    while level:
        outputs = debugfs(image, work, [b'ls -p <%d>' % ino for _, ino in level])
        nxt = []
        for (path, dino), out in zip(level, outputs):
            seen = set()
            if not out.endswith(b'\n\n'):
                fail(f'ls -p output of {path!r} does not end in a blank line')
            for line in out[:-2].split(b'\n'):
                if line == b'/0/000000/0/0//0/':     # an empty directory block
                    continue
                m = LS.fullmatch(line)
                if not m:
                    fail(f'unparsed ls -p line {line!r} in {path.decode(errors="replace") or "/"}')
                ino, mode, uid, gid = (int(m.group(1)), int(m.group(2), 8), int(m.group(3)),
                                       int(m.group(4)))
                name = m.group(5)
                if name in seen:
                    fail(f'{name!r} twice in {path!r}')
                seen.add(name)
                if name in (b'.', b'..'):
                    if name == b'.' and ino != dino:
                        fail(f'{path!r}: "." is inode {ino}')
                    continue
                child = path + b'/' + name if path else name
                if ino in listed and listed[ino] != (mode, uid, gid):
                    fail(f'inode {ino} listed with two modes')
                if stat.S_ISDIR(mode):
                    if ino in listed:
                        fail(f'directory inode {ino} has two names')
                    nxt.append((child, ino))
                listed[ino] = (mode, uid, gid)
                inodes.setdefault(ino, []).append(child)
            if not {b'.', b'..'} <= seen:
                fail(f'{path!r}: "." or ".." missing')
        level = nxt
    inodes.setdefault(2, []).insert(0, b'')

    order = sorted(inodes)
    stats = debugfs(image, work, [b'stat <%d>' % ino for ino in order])
    tree = {}
    for ino, text in zip(order, stats):
        node = parse_stat(text, ino)
        node.paths = inodes[ino]
        if listed[ino] is not None and listed[ino] != (node.mode, node.uid, node.gid):
            fail(f'inode {ino}: ls -p and stat disagree')
        if not stat.S_ISDIR(node.mode) and node.links != len(node.paths):
            fail(f'inode {ino} has {node.links} links but {len(node.paths)} names in the tree')
        tree[ino] = node
    return tree


def dump(image, work, tree):
    os.mkdir(os.path.join(work, 'data'))
    os.mkdir(os.path.join(work, 'xattr'))
    cmds, xattr_files = [], []
    for ino, node in tree.items():
        if stat.S_ISREG(node.mode) or (stat.S_ISLNK(node.mode) and node.target is None):
            cmds.append(b'dump <%d> data/%d' % (ino, ino))
        for k, (name, value) in enumerate(node.xattrs.items()):
            if isinstance(value, int):
                cmds.append(b'ea_get -f xattr/%d.%d <%d> %s' % (ino, k, ino, name))
                xattr_files.append((node, name, os.path.join(work, 'xattr', f'{ino}.{k}')))
    for out in debugfs(image, work, cmds):
        if out:
            fail(f'debugfs dump printed {out!r}')
    for node, name, path in xattr_files:
        with open(path, 'rb') as f:
            value = f.read()
        if len(value) != node.xattrs[name]:
            fail(f'inode {node.ino}: ea_get gave {len(value)} bytes of {name.decode()}, '
                 f'stat says {node.xattrs[name]}')
        node.xattrs[name] = value
    for ino, node in tree.items():
        path = os.path.join(work, 'data', str(ino))
        if stat.S_ISREG(node.mode) or stat.S_ISLNK(node.mode) and node.target is None:
            if not os.path.exists(path) or os.path.getsize(path) != node.size:
                fail(f'inode {ino} ({node.paths[0]!r}): dump did not give {node.size} bytes')
        if stat.S_ISLNK(node.mode):
            if node.target is None:
                with open(path, 'rb') as f:
                    node.target = f.read()
            if not node.target or b'\0' in node.target:
                fail(f'inode {ino}: symlink target {node.target!r}')


def replace(work, tree, pairs):
    """Puts each FILE in place of the image's PATH (PATH=FILE)."""
    by_path = {p: node for node in tree.values() for p in node.paths}
    for pair in pairs:
        path, sep, src = pair.partition('=')
        node = by_path.get(os.fsencode(path.strip('/')))
        if not sep or not src:
            fail(f'--replace {pair}: PATH=FILE')
        if node is None or not stat.S_ISREG(node.mode):
            fail(f'--replace {pair}: {path} is not a regular file in the image')
        shutil.copyfile(src, os.path.join(work, 'data', str(node.ino)))
        node.size = os.path.getsize(src)


def add(work, tree, pairs):
    """Adds FILE as the image's new PATH (PATH=FILE): root's, 0644, labelled as the files beside
    it (or nearest), missing directories with it (sload's check then holds those labels against
    file_contexts)."""
    by_path = {p: node for node in tree.values() for p in node.paths}
    for pair in pairs:
        path, sep, src = pair.partition('=')
        rel = os.fsencode(path.strip('/'))
        parent = rel.rpartition(b'/')[0]
        if not sep or not src or not os.path.isfile(src):
            fail(f'--add {pair}: PATH=FILE, FILE a file')
        if rel in by_path:
            fail(f'--add {pair}: {path} is in the image already (--replace)')
        # missing directories: root's, 0755, labelled as the nearest one there
        missing = []
        while parent not in by_path:
            missing.append(parent)
            parent = parent.rpartition(b'/')[0]
        if not stat.S_ISDIR(by_path[parent].mode):
            fail(f'--add {pair}: {parent.decode()} is not a directory')
        label = by_path[parent].xattrs[b'security.selinux']
        for d in reversed(missing):
            node = Inode(max(tree) + 1, stat.S_IFDIR | 0o755, 0, 0, 0, 2, int(time.time()), 0,
                         {b'security.selinux': label})
            node.paths = [d]
            tree[node.ino] = node
            by_path[d] = node
        parent = rel.rpartition(b'/')[0]
        siblings = [n for p, n in by_path.items()
                    if p.rpartition(b'/')[0] == parent and stat.S_ISREG(n.mode)]
        if not siblings:
            # the nearest files' label, from the directory that has some
            up = parent
            while up and not siblings:
                up = up.rpartition(b'/')[0]
                siblings = [n for p, n in by_path.items()
                            if p.rpartition(b'/')[0] == up and stat.S_ISREG(n.mode)]
        if not siblings:
            fail(f'--add {pair}: no file near it to take a label from')
        ino = max(tree) + 1
        st = os.stat(src)
        node = Inode(ino, stat.S_IFREG | 0o644, 0, 0, st.st_size, 1, int(st.st_mtime), 0,
                     {b'security.selinux': siblings[0].xattrs[b'security.selinux']})
        node.paths = [rel]
        shutil.copyfile(src, os.path.join(work, 'data', str(ino)))
        tree[ino] = node
        by_path[rel] = node


def remove(tree, paths):
    """Drops the image's PATHs, a directory with everything under it."""
    for path in paths:
        rel = os.fsencode(path.strip('/'))
        found = False
        for ino in list(tree):
            node = tree[ino]
            keep = [p for p in node.paths if p != rel and not p.startswith(rel + b'/')]
            if len(keep) != len(node.paths):
                found = True
                node.paths = keep
                if not keep:
                    del tree[ino]
        if not found:
            fail(f'--remove {path}: not in the image')


def ext4_uuid(image):
    with open(image, 'rb') as f:
        f.seek(1024)
        sb = f.read(1024)
    if struct.unpack_from('<H', sb, 56)[0] != 0xEF53:
        fail(f'{image} is not an ext4 image (a sparse image needs simg2img first)')
    return uuid.UUID(bytes=sb[104:120])

