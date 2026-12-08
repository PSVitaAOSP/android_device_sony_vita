#!/bin/bash
# fragmented free space (FAT chains) and an append blocked by a used neighbour
set -u
T=$(cd "$(dirname "$0")" && pwd)
S=${WORK:?run through run.sh}
. <(sed -n '/^check()/,/^}/p' "$T/run_tests.sh")
fail=0
head -c 1048576 /dev/urandom > "$S/r1m.bin"
head -c 3145728 /dev/urandom > "$S/r3m.bin"
fill() {  # VOLIMG SPC TWOFAT CARD KEEP: system.img, then one-cluster files over all but KEEP clusters
    local csize=$(( $2 * 512 )) free n args
    head -c $csize /dev/urandom > "$S/c1.bin"
    rm -f "$1" "$4"; truncate -s 64M "$1"; "$MKFS_EXFAT" -s $2 "$1" > /dev/null
    "$S/exfat_put" "$1" mkdir /data mkdir /data/android put /data/android/system.img "$S/r1m.bin" mkdir /fill
    python3 "$T/cardtool.py" make "$4" "$1"
    free=$(python3 "$T/cardtool.py" free "$4")
    n=$(( free - $5 - 4 ))
    args=(); for i in $(seq 1 $n); do args+=(put "/fill/f$i" "$S/c1.bin"); done
    "$S/exfat_put" "$1" "${args[@]}" || echo "fill failed"
    echo "$n"
}
for twofat in 0 1; do
    spc=64; [ $twofat = 1 ] && spc=256
    C="$S/f$twofat.img"
    n=$(fill "$S/vf.img" $spc $twofat "$C" 0 | tail -1)
    args=(); for i in $(seq 1 2 $n); do args+=(rm "/fill/f$i"); done
    "$S/exfat_put" "$S/vf.img" "${args[@]}" || echo "rm failed"
    python3 "$T/cardtool.py" make "$C" "$S/vf.img"
    [ $twofat = 1 ] && { python3 "$T/cardtool.py" twofat "$C" && python3 "$T/cardtool.py" inactive "$C" > "$C.inactive"; }
    echo "== two FATs: $twofat, $n one-cluster files, every other removed; $(python3 "$T/cardtool.py" free "$C") free"
    echo "replace into holes:"; "$S/exfat_test" "$C" replace data/android/system.img "$S/r3m.bin"; check "$C" data/android/system.img "$S/r3m.bin"
    cat "$S/r3m.bin" "$S/r1m.bin" > "$S/big2.bin"
    echo "append to a chain:"; "$S/exfat_test" "$C" append data/android/system.img "$S/r1m.bin"; check "$C" data/android/system.img "$S/big2.bin"
    check "$C" fill/f2 "$S/c1.bin"
done
# an append whose next clusters are taken: a contiguous file, the volume filled, room freed elsewhere
for twofat in 0 1; do
    spc=64; [ $twofat = 1 ] && spc=256
    C="$S/b$twofat.img"
    n=$(fill "$S/vb.img" $spc $twofat "$C" 0 | tail -1)
    args=(); for i in $(seq 1 3 $n); do args+=(rm "/fill/f$i"); done
    "$S/exfat_put" "$S/vb.img" "${args[@]}"
    python3 "$T/cardtool.py" make "$C" "$S/vb.img"
    [ $twofat = 1 ] && { python3 "$T/cardtool.py" twofat "$C" && python3 "$T/cardtool.py" inactive "$C" > "$C.inactive"; }
    echo "== blocked append, two FATs: $twofat"
    "$S/exfat_test" "$C" append data/android/system.img "$S/r1m.bin"; cat "$S/r1m.bin" "$S/r1m.bin" > "$S/r2m.bin"; check "$C" data/android/system.img "$S/r2m.bin"; check "$C" fill/f2 "$S/c1.bin"
done
exit $fail
