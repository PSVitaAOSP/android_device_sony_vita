#!/bin/bash
# The exFAT writer's and the sparse store's host tests: test cards made with exfatprogs and
# libexfat, each step checked with cardtool.py, fsck.exfat and the files' contents.
# mkfs.exfat and fsck.exfat are fuse-exfat's (external/exfat: mkfs -s, fsck's "No errors
# found"), built here with its libexfat. Needs img2simg and simg2simg (libsparse: Debian's
# android-sdk-libsparse-utils); MKFS_EXFAT, FSCK_EXFAT, IMG2SIMG and SIMG2SIMG override them.
# WORK: the directory for the test cards (a new temporary one by default).
set -u
T=$(cd "$(dirname "$0")" && pwd)
B=$T/..
X=$B/../../../../external/exfat
# the exFAT writer and the sparse store are U-Boot's (its fastboot); the boot loader had them first
U=$B/../../../../bootable/u-boot/board/sony/vita
export WORK=${WORK:-$(mktemp -d)}
export MKFS_EXFAT=${MKFS_EXFAT:-$WORK/mkfs.exfat} FSCK_EXFAT=${FSCK_EXFAT:-$WORK/fsck.exfat}
export IMG2SIMG=${IMG2SIMG:-img2simg} SIMG2SIMG=${SIMG2SIMG:-simg2simg}
CC=${CC:-cc}
F="-O1 -g -Wall -Wextra -Wno-unused-parameter -fsanitize=address,undefined -I $U"
$CC $F "$T/exfat_test.c" "$U/exfat.c" -o "$WORK/exfat_test" &&
$CC $F "$T/sparse_test.c" "$U/sparse_store.c" "$U/exfat.c" -o "$WORK/sparse_test" &&
$CC $F "$T/card_replay.c" "$U/sparse_store.c" "$U/exfat.c" -o "$WORK/card_replay" &&
mkdir -p "$WORK/inc" && echo '#include "android_config.h"' > "$WORK/inc/config.h" &&
$CC -O1 -w -D_FILE_OFFSET_BITS=64 -I "$WORK/inc" -I "$X/libexfat" \
    "$X"/libexfat/*.c "$T/exfat_put.c" -o "$WORK/exfat_put" &&
$CC -O1 -w -D_FILE_OFFSET_BITS=64 -I "$WORK/inc" -I "$X/libexfat" \
    "$X"/libexfat/*.c "$X"/mkfs/*.c -o "$WORK/mkfs.exfat" &&
$CC -O1 -w -D_FILE_OFFSET_BITS=64 -I "$WORK/inc" -I "$X/libexfat" \
    "$X"/libexfat/*.c "$X"/fsck/*.c -o "$WORK/fsck.exfat" || exit 2
echo "work: $WORK"
fail=0
for t in run_tests.sh run_frag.sh run_sparse.sh; do
    echo "=== $t"
    bash "$T/$t" || fail=1
done
echo "fail=$fail"
exit $fail
