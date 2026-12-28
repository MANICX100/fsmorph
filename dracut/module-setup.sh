#!/bin/bash
check() {
    require_binaries /usr/bin/fsmorph rsync mount btrfs btrfs-convert e2fsck xfs_repair || return 1
    return 255
}
depends() {
    echo shutdown
}
installkernel() {
    hostonly='' instmods ext4 xfs btrfs
    hostonly='' instmods ext2 ext3 f2fs vfat exfat ntfs3 hfsplus apfs nls_cp437 nls_ascii nls_iso8859-1 nls_utf8
}
install() {
    inst_multiple /usr/bin/fsmorph rsync mount modprobe btrfs btrfs-convert e2fsck xfs_repair
    inst_multiple -o fsck.f2fs fsck.fat fsck.exfat ntfsfix fsck.hfsplus apfsck apfs-label
    # shellcheck disable=SC2154 # dracut supplies moddir
    inst_hook shutdown 01 "$moddir/fsmorph.sh"
}
