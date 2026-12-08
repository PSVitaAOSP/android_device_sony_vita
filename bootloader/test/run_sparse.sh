#!/bin/bash
set -u
T=$(cd "$(dirname "$0")" && pwd)
S=${WORK:?run through run.sh}
fail=0
head -c 3000000 /dev/urandom > "$S/r1.bin"
# a 24 MiB image: random, zero, and repeated-word regions, ending off a block
python3 - "$S/img.raw" <<'PY'
import os, sys, struct
b = bytearray()
b += os.urandom(3 << 20)
b += bytes(5 << 20)
b += struct.pack('<I', 0x12345678) * ((2 << 20) // 4)
b += os.urandom(6 << 20)
b += bytes(4 << 20)
b += os.urandom((4 << 20) - 1000)
open(sys.argv[1], 'wb').write(b)
PY
python3 -c "import sys;b=open(sys.argv[1],'rb').read();open(sys.argv[2],'wb').write(b+bytes(-len(b)%4096))" "$S/img.raw" "$S/img.pad"
"$IMG2SIMG" "$S/img.pad" "$S/img.simg" 4096
rm -f "$S"/piece.simg*; "$SIMG2SIMG" "$S/img.simg" "$S/piece.simg" 8388608
pieces=$(ls "$S"/piece.simg* | sort -V)
echo "pieces: $(echo $pieces | wc -w)"
verify() {  # CARD EXPECTED
    local out
    if [ -f "$1.inactive" ] && [ "$(python3 "$T/cardtool.py" inactive "$1")" != "$(cat "$1.inactive")" ]; then echo "  FAIL: the inactive FAT or bitmap changed"; fail=1; fi
    out=$(python3 "$T/cardtool.py" check "$1" | tail -1); [ "${out##*, }" = "0 problems" ] || { echo "  FAIL check: $out"; fail=1; }
    if [ "$(python3 -c "b=open('$1','rb').read();print(b[0x800000+0x6e])")" = 1 ]; then
        python3 "$T/cardtool.py" vol "$1" "$S/fsck.img"
        "$FSCK_EXFAT" "$S/fsck.img" 2>&1 | grep -q "No errors found" || { echo "  FAIL fsck"; fail=1; }
    fi
    rm -f "$S/got.bin"; python3 "$T/cardtool.py" get "$1" data/android/system.img "$S/got.bin" > /dev/null
    python3 "$T/sparsecheck.py" "$S/got.bin" "$2" || fail=1
}
for twofat in 0 1; do
    spc=64; [ $twofat = 1 ] && spc=256
    C="$S/s$twofat.img"; rm -f "$S/vs.img" "$C"; truncate -s 256M "$S/vs.img"; "$MKFS_EXFAT" -s $spc "$S/vs.img" > /dev/null
    "$S/exfat_put" "$S/vs.img" mkdir /data mkdir /data/android put /data/android/system.img "$S/r1.bin"
    python3 "$T/cardtool.py" make "$C" "$S/vs.img"; [ $twofat = 1 ] && { python3 "$T/cardtool.py" twofat "$C" && python3 "$T/cardtool.py" inactive "$C" > "$C.inactive"; }
    echo "== two FATs: $twofat"
    echo "whole sparse image:"; "$S/sparse_test" "$C" data/android/system.img 33554432 "$S/img.simg" || fail=1; verify "$C" "$S/img.raw"
    echo "pieces:"; "$S/sparse_test" "$C" data/android/system.img 33554432 $pieces || fail=1; verify "$C" "$S/img.raw"
    echo "raw download:"; "$S/sparse_test" "$C" data/android/system.img 33554432 "$S/img.raw" || fail=1; verify "$C" "$S/img.raw"
    echo "pieces again, after the raw one:"; "$S/sparse_test" "$C" data/android/system.img 33554432 $pieces || fail=1; verify "$C" "$S/img.raw"
done
echo "fail=$fail"
