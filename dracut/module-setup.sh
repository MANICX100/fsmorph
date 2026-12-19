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
}
install() {
    inst_multiple /usr/bin/fsmorph rsync mount modprobe btrfs btrfs-convert e2fsck xfs_repair
    # shellcheck disable=SC2154 # dracut supplies moddir
    inst_hook shutdown 01 "$moddir/fsmorph.sh"
}
