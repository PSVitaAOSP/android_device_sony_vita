#!/bin/bash
# the exFAT writer's scenarios over test cards; each step checked three ways
set -u
T=$(cd "$(dirname "$0")" && pwd)
S=${WORK:?run through run.sh}
fail=0
head -c 3000000 /dev/urandom > "$S/r1.bin"
check() {   # CARD PATH EXPECTED
    local out
    if [ -f "$1.inactive" ] && [ "$(python3 "$T/cardtool.py" inactive "$1")" != "$(cat "$1.inactive")" ]; then echo "  FAIL: the inactive FAT or bitmap changed"; fail=1; fi
    out=$(python3 "$T/cardtool.py" check "$1" | tail -1)
    [ "${out##*, }" = "0 problems" ] || { echo "  FAIL check: $(python3 "$T/cardtool.py" check "$1" | head -3)"; fail=1; }
    if [ "$(python3 -c "import struct;b=open('$1','rb').read();print(b[0x800000+0x6e])")" = 1 ]; then
        python3 "$T/cardtool.py" vol "$1" "$S/fsck.img"
        "$FSCK_EXFAT" "$S/fsck.img" 2>&1 | grep -q "No errors found" || { echo "  FAIL fsck: $("$FSCK_EXFAT" "$S/fsck.img" 2>&1 | tail -3)"; fail=1; }
    fi
    rm -f "$S/got.bin"
    python3 "$T/cardtool.py" get "$1" "$2" "$S/got.bin" > /dev/null && cmp -s "$S/got.bin" "$3" || { echo "  FAIL content of $2"; fail=1; }
}
newcard() {  # CARD SPC TWOFAT
    rm -f "$S/vt.img" "$1"
    truncate -s 256M "$S/vt.img"
    "$MKFS_EXFAT" -s "$2" "$S/vt.img" > /dev/null
    "$S/exfat_put" "$S/vt.img" mkdir /data mkdir /data/android put /data/android/system.img "$S/r1.bin" put /data/android/boot.img "$S/r1.bin"
    python3 "$T/cardtool.py" make "$1" "$S/vt.img"
    [ "$3" = 1 ] && { python3 "$T/cardtool.py" twofat "$1" && python3 "$T/cardtool.py" inactive "$1" > "$1.inactive"; }
}
head -c 5242880 /dev/urandom > "$S/r5.bin"
head -c 1048576 /dev/urandom > "$S/r1m.bin"
head -c 40000000 /dev/urandom > "$S/r40.bin"
cat "$S/r5.bin" "$S/r1m.bin" > "$S/r6.bin"
for twofat in 0 1; do
    spc=64; [ $twofat = 1 ] && spc=256
    C="$S/t$twofat.img"
    echo "== two FATs: $twofat"
    newcard "$C" $spc $twofat
    echo "replace:"; "$S/exfat_test" "$C" replace data/android/system.img "$S/r5.bin"; check "$C" data/android/system.img "$S/r5.bin"
    check "$C" data/android/boot.img "$S/r1.bin"
    echo "append:"; "$S/exfat_test" "$C" append data/android/system.img "$S/r1m.bin"; check "$C" data/android/system.img "$S/r6.bin"
    echo "replace again (old clusters freed):"; "$S/exfat_test" "$C" replace data/android/system.img "$S/r1m.bin"; check "$C" data/android/system.img "$S/r1m.bin"
    # fragmented free space: small files, every other removed
    args=(); for i in $(seq 1 120); do head -c 1000 /dev/urandom > "$S/s$i.bin"; args+=(put "/f$i" "$S/s$i.bin"); done
    python3 "$T/cardtool.py" vol "$C" "$S/vt.img" 2>/dev/null
    echo "fragment (fill most of the volume)"
done
exit $fail
