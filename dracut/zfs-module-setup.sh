#!/bin/bash
check() {
    require_binaries zfs mount.zfs zpool || return 1
    return 255
}
depends() {
    echo fsmorph
}
install() {
    inst_multiple zfs mount.zfs zpool
}
