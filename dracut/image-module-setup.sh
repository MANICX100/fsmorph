#!/bin/bash
check() {
    require_binaries mkfs.ext4 mkfs.xfs mkfs.btrfs || return 1
    return 255
}
depends() {
    echo fsmorph
}
installkernel() {
    hostonly='' instmods loop
}
install() {
    inst_multiple mkfs.ext4 mkfs.xfs mkfs.btrfs
    inst_multiple -o mkfs.ext2 mkfs.ext3 mkfs.f2fs mkfs.fat mkfs.exfat mkfs.ntfs mkfs.hfsplus mkapfs grub2-fstest grub-fstest
}
