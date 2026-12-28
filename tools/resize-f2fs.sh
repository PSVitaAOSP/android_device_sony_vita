#!/bin/bash
# tools/resize-f2fs.sh IMAGE SIZE: grows the f2fs image IMAGE (a pulled userdata) to SIZE bytes in
# place with resize.f2fs, then checks it with fsck.f2fs. The tree's f2fs-tools build fsck.f2fs
# without WITH_RESIZE, so this builds a host fsck.f2fs from external/f2fs-tools' sources with it
# (out/host-tools/f2fs-resize/); resize.f2fs is fsck.f2fs run by that name. Run from the top of
# the tree. Only growing is supported (f2fs-tools 1.11).
set -e
IMAGE=$1 SIZE=$2
[ -f "$IMAGE" ] && [ -n "$SIZE" ] || { echo "usage: $0 IMAGE SIZE"; exit 2; }
SRC=external/f2fs-tools
OUT=out/host-tools/f2fs-resize
if [ ! -x $OUT/fsck.f2fs ]; then
    mkdir -p $OUT/inc
    cat > $OUT/inc/config.h <<'EOF'
#define HAVE_LINUX_TYPES_H 1
#define HAVE_BYTESWAP_H 1
#define HAVE_LINUX_HDREG_H 1
#define HAVE_LINUX_LIMITS_H 1
#define HAVE_SYS_IOCTL_H 1
#define HAVE_SYS_MOUNT_H 1
#define HAVE_SYS_SYSMACROS_H 1
#define HAVE_MNTENT_H 1
#define HAVE_LINUX_FS_H 1
#define HAVE_SETMNTENT 1
#define HAVE_UUID_UUID_H 1
#define HAVE_SCSI_SG_H 1
#define HAVE_LSEEK64 1
#define HAVE_FALLOCATE 1
#define F2FS_TOOLS_VERSION "1.11.0"
#define F2FS_TOOLS_DATE "2018-07-10"
#define F2FS_MAJOR_VERSION 1
#define F2FS_MINOR_VERSION 11
EOF
    # main.c refers to f2fs_sload whatever the build; resize never loads files
    printf '%s\n' 'struct f2fs_sb_info;' \
        'int f2fs_sload(struct f2fs_sb_info *sbi) { (void)sbi; return -1; }' > $OUT/sload_stub.c
    gcc -O1 -w -DHAVE_CONFIG_H -DWITH_RESIZE -DWITH_DUMP -DWITH_DEFRAG -D_FILE_OFFSET_BITS=64 \
        -I $OUT/inc -I $SRC/include -I $SRC/fsck -I $SRC/lib \
        $SRC/fsck/{main,fsck,dump,mount,defrag,resize,dir,dict,mkquota,quotaio,quotaio_tree,quotaio_v2,node,segment,xattr}.c \
        $SRC/lib/libf2fs.c $SRC/lib/libf2fs_io.c $SRC/lib/libf2fs_zoned.c $OUT/sload_stub.c \
        -o $OUT/fsck.f2fs -luuid
    ln -sf fsck.f2fs $OUT/resize.f2fs
fi
truncate -s "$SIZE" "$IMAGE"
$OUT/resize.f2fs "$IMAGE"
$OUT/fsck.f2fs "$IMAGE" | grep -E "total FS sectors|\[FSCK\] other"
