#!/system/bin/sh
# /system as TWRP shows it once something was installed into it there (GApps): an overlayfs
# of the read-only f2fs image's /system whose upper layer TWRP keeps on /data (recovery/root/etc/twrp.fstab)
dir=/data/overlayfs/system
[ -n "$(ls -A $dir/upper 2>/dev/null)" ] || exit 0
mount -t overlay -o ro,lowerdir=/system,upperdir=$dir/upper,workdir=$dir/work overlay /system ||
    log -p e -t overlayfs "mounting $dir over /system failed"
