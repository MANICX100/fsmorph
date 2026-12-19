# fsmorph

[![Release](https://img.shields.io/github/v/release/MANICX100/fsmorph?include_prereleases)](https://github.com/MANICX100/fsmorph/releases)
[![Checks](https://github.com/MANICX100/fsmorph/actions/workflows/check.yml/badge.svg)](https://github.com/MANICX100/fsmorph/actions/workflows/check.yml)
[![Downloads](https://img.shields.io/github/downloads/MANICX100/fsmorph/total)](https://github.com/MANICX100/fsmorph/releases)
![Linux](https://img.shields.io/badge/platform-Linux-blue)
![C11](https://img.shields.io/badge/toolchain-C11-blue)
![License unspecified](https://img.shields.io/badge/license-unspecified-lightgrey)

**fsmorph** changes the filesystem on a Linux data partition during a reboot. It supports all 12 directions between **XFS, ZFS, ext4 and Btrfs**. Give it the filesystem you want and the partition you use today. It detects the current filesystem, keeps the mount point and updates `/etc/fstab`.

> [!CAUTION]
> **fsmorph is experimental and inherently dangerous.** You're welcome to use it at your own risk. The authors accept no responsibility for lost data, damage to your computer or an unbootable system. Keep an independent, tested backup. An interrupted rewrite can destroy the entire partition.

## Install

```sh
git clone --depth=2 --branch v0.2.0 https://github.com/MANICX100/fsmorph.git && make -C fsmorph && doas make -C fsmorph install
```

The build uses a C11 compiler, Make and development headers for libblkid, libmount and libuuid. `sudo` also works in place of `doas`. Reboot jobs need systemd and dracut. [One-time setup and recovery](SETUP.md) covers the filesystem tools and shutdown image.

## Usage

```sh
doas fsmorph zfs /dev/nvme1n1p1
```

If the partition contains XFS, fsmorph shows the XFS → ZFS conversion and the proposed fstab entry. Typing `CONVERT` queues the job. Pressing Enter cancels it. After confirmation, `now` requests a reboot and Enter leaves the job queued for the next clean reboot.

```sh
doas fsmorph btrfs /dev/sdb1    # Change a data partition to Btrfs
doas fsmorph ext4 /dev/sdc2     # Change a data partition to ext4
doas fsmorph xfs /dev/sdd1      # Change a data partition to XFS
doas fsmorph status             # Show the pending job
doas fsmorph cancel             # Cancel before shutdown
```

These are independent examples. Only one job can be pending. To try the planner without opening a device, run `./fsmorph plan /data zfs --fstab tests/example.fstab` from the checkout.

## How it works

**ext4 → Btrfs** uses `btrfs-convert` directly and keeps the filesystem UUID.

**The other 11 routes** keep the partition and replace its contents. fsmorph creates the new filesystem in a sparse image, copies the files and verifies them before overwriting the source. It reads the partition back to check the result. The temporary image uses RAM by default and falls back to free space on the root filesystem when memory is tight. A mostly empty 1 TB partition can need much less than 1 TB of staging space, but the rewrite and readback still cover 1 TB each.

**Separate destination** mode keeps the original data intact. For example, `doas fsmorph schedule /data zfs tank/data --accept-data-loss` queues a copy to an existing empty legacy dataset.

Supported sources are mounted, single-partition data filesystems with a matching fstab entry. Root, boot, RAID, LVM, encrypted mappings, nested mounts, Btrfs subvolumes and ZFS pools with snapshots or additional datasets are outside the same-partition workflow. ZFS targets need GPT.

## Benchmarks

Elapsed seconds for a complete conversion on the same 512 MiB virtual partition, including filesystem checks, verification and the fstab update. Each cell is one run with an 8 MiB random file, hard links, a symlink, a POSIX ACL and a user xattr.

| From ↓ / To → | XFS | ZFS | ext4 | Btrfs |
|---|---:|---:|---:|---:|
| **XFS** | — | 11.54 | 6.27 | 7.95 |
| **ZFS** | 8.29 | — | 6.98 | 7.00 |
| **ext4** | 7.48 | 11.07 | — | 0.94 |
| **Btrfs** | 7.34 | 14.55 | 6.46 | — |

QEMU 11.1.3 emulated three x86-64 CPUs with 3 GiB RAM and a RAM-backed virtual disk. These timings exclude boot and vary with host load. They do not predict physical disk performance.

With **704 MiB of guest RAM**, XFS → ZFS on a 1 GiB partition took 17.52 s using a sparse RAM image. A separate 512 MiB test with less free memory used disk staging and took 13.97 s.

[Testing and limitations](VERIFY.md) · [Releases](https://github.com/MANICX100/fsmorph/releases)
