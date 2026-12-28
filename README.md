# fsmorph

[![Release](https://img.shields.io/github/v/release/MANICX100/fsmorph?include_prereleases)](https://github.com/MANICX100/fsmorph/releases)
[![Checks](https://github.com/MANICX100/fsmorph/actions/workflows/check.yml/badge.svg)](https://github.com/MANICX100/fsmorph/actions/workflows/check.yml)
[![Downloads](https://img.shields.io/github/downloads/MANICX100/fsmorph/total)](https://github.com/MANICX100/fsmorph/releases)
![Linux](https://img.shields.io/badge/platform-Linux-blue)
![C11](https://img.shields.io/badge/toolchain-C11-blue)
![License unspecified](https://img.shields.io/badge/license-unspecified-lightgrey)

**fsmorph** changes the filesystem on a mounted Linux partition or disk during a reboot, including the system partition, and formats blank disks on the spot. It supports **XFS, ZFS, ext2, ext3, ext4, Btrfs, F2FS, FAT12, FAT16, FAT32, NTFS, exFAT, HFS+ and APFS**. Give it the filesystem you want and the partition or disk you use today. It detects the current filesystem, keeps the mount point and updates `/etc/fstab`.

> [!CAUTION]
> **fsmorph is experimental and inherently dangerous.** You're welcome to use it at your own risk. The authors accept no responsibility for lost data, damage to your computer or an unbootable system. Keep an independent, tested backup. An interrupted rewrite can destroy the entire partition.

## Install

```sh
git clone --depth=2 --branch v0.7.0 https://github.com/MANICX100/fsmorph.git && make -C fsmorph && doas make -C fsmorph install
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
doas fsmorph f2fs PARTUUID=1234abcd-05   # Select by tag, here an MBR logical partition
doas fsmorph ext3 "PARTLABEL=my data"    # LABEL= and UUID= work too
doas fsmorph status             # Show the pending job
doas fsmorph cancel             # Cancel before shutdown
```

These are independent examples. Only one job can be pending. To try the planner without opening a device, run `./fsmorph plan /data zfs --fstab tests/example.fstab` from the checkout.

### Partitions and whole disks

**Any GPT or MBR partition** can be selected, including MBR logical partitions. fsmorph writes only inside the selected partition. The partition table, its type codes and every other partition stay as they are. Separate boot, EFI and Windows recovery partitions are refused, and so are overlapping partitions, partitions that moved after scheduling and partitions named by a second fstab entry.

**Whole disks** work too. fsmorph picks the action from what the disk holds:

| Disk | Result |
|---|---|
| Mounted filesystem directly on the disk | Conversion scheduled for the next reboot, files kept |
| One usable partition | That partition is selected and its conversion scheduled |
| Several partitions | Lists them so you can choose one |
| Blank, or an empty partition table | Formatted immediately after you type `FORMAT`, using `zpool create` for ZFS and mkfs otherwise |
| Unmounted filesystem or ZFS pool | Left alone. Mount it first |
| Swap, LVM, RAID or encryption | Left alone. There are no files to convert |

```sh
doas fsmorph ext4 /dev/sdb
```

Partitions of 8 MiB or less, such as the ZFS reserved area, don't count as usable. Data without a signature libblkid recognizes cannot be detected, so check the device name before typing `FORMAT`.

**An fstab entry is optional.** Without one, as with removable media on a desktop, the mounted filesystem is still converted and fstab stays unchanged. A new ZFS pool then needs importing after the reboot, using the command fsmorph prints.

### System partition

The partition mounted at `/` can be converted between **ext2, ext3, ext4, XFS, Btrfs, F2FS and ZFS**. Start by asking what this computer can boot from. The check changes nothing.

```sh
doas fsmorph check                                    # Every type, or name one: fsmorph check zfs
doas fsmorph f2fs /dev/nvme0n1p2 --workspace /home    # Build the copy on another partition
```

If something is missing, fsmorph lists what it would do and waits for you to type `CONFIGURE`. It can install packages with dnf, rebuild initramfs images and, for ZFS, add a second GRUB as its own EFI boot entry. **Your existing boot entry and GRUB files are never edited.** The new entry also starts the current system, so cancelling after setup is safe.

> [!WARNING]
> **If the overwrite is interrupted, the computer will not boot.** The new copy is built in memory unless `--workspace` names a mounted ext4 or XFS partition with enough free space. Prefer a workspace: it keeps a recovery image if power fails. A copy held in memory is lost with the power.

| Target | Needs |
|---|---|
| ext2, ext3, ext4, XFS, Btrfs, F2FS | A driver in every installed kernel, and in GRUB when `/boot` is on the system partition |
| ZFS | OpenZFS for the running kernel, 64-bit x86 EFI, Secure Boot off, `/boot` on the system partition |

**With ZFS, kernel updates need care.** OpenZFS is separate from the kernel and can lag behind new versions. The ZFS boot menu lists only kernels that have a ZFS module and is refreshed when kernels are installed or removed. Keep at least one such kernel installed.

FAT, exFAT, NTFS, HFS+ and APFS cannot hold a Linux system. EFI partitions, separate `/boot` partitions, Btrfs subvolumes and BIOS GRUB with `/boot` on the system partition are not supported. [Requirements and recovery](SETUP.md#system-partition).

## Cluster sizes and compatibility

These examples read only the sample fstab. They never queue a job.

```sh
./fsmorph plan /data fat32 --cluster-size 64KiB --fstab tests/example.fstab
./fsmorph plan /data exfat --cluster-size 128K --fstab tests/example.fstab
./fsmorph plan /data HFS+ --fstab tests/example.fstab
```

**FAT32 has no 32 GiB cutoff in fsmorph.** A larger partition triggers a compatibility warning when its size is known. For a new `fat12`, `fat16`, `fat32`, `ntfs`, `exfat`, `hfsplus` or `apfs` filesystem, append `--cluster-size SIZE` to a plan, device command or same-partition schedule. Use bytes, K/KiB or M/MiB. Omit it for the formatter default. For HFS+ and APFS the size refers to the allocation block.

Unusual sizes get a warning. A cluster must occupy whole logical sectors and leave space for metadata. The installed formatter and driver determine what can actually be created and mounted. A failed format, different on-disk cluster size or failed verification stops the job before the original partition is overwritten. An existing destination retains its layout.

**Check metadata requirements first.** FAT, exFAT and NTFS targets can lose permissions, ownership, links, timestamps, ACLs and extended attributes. HFS+ transfers and NTFS sources omit ACLs and extended attributes. Linux APFS writes are experimental and risk corruption. Use a single unencrypted volume without snapshots. See [required drivers, helpers and limitations](SETUP.md#additional-filesystems).

## How it works

**ext2, ext3 or ext4 → Btrfs** uses `btrfs-convert` directly and keeps the filesystem UUID. It needs 4 KiB blocks. Smaller blocks, common on small partitions, use the rewrite below.

**Other same-partition routes** replace the contents. fsmorph creates the new filesystem in a sparse image, copies the files and verifies them before overwriting the source. It reads the partition back to check the result. The temporary image uses RAM by default and falls back to free space on the root filesystem when memory is tight. A mostly empty 1 TB partition can need much less than 1 TB of staging space, but the rewrite and readback still cover 1 TB each.

**Separate destination** mode keeps the original data intact. For example, `doas fsmorph schedule /data zfs tank/data --accept-data-loss` queues a copy to an existing empty legacy dataset.

Supported sources are mounted data filesystems on one partition or disk. Separate boot partitions, RAID, LVM, encrypted mappings, nested mounts, Btrfs subvolumes and ZFS pools with snapshots or additional datasets are outside the same-partition workflow. A ZFS target on a partition needs a GPT partition UUID or a unique MBR disk signature.

## Benchmarks

The table shows version 0.2.0 timings in seconds on a 512 MiB virtual partition, including filesystem checks, verification and the fstab update. Each cell is one run with an 8 MiB random file, hard links, a symlink, a POSIX ACL and a user xattr. See [verification](VERIFY.md) for the additional formats.

| From ↓ / To → | XFS | ZFS | ext4 | Btrfs |
|---|---:|---:|---:|---:|
| **XFS** | — | 11.54 | 6.27 | 7.95 |
| **ZFS** | 8.29 | — | 6.98 | 7.00 |
| **ext4** | 7.48 | 11.07 | — | 0.94 |
| **Btrfs** | 7.34 | 14.55 | 6.46 | — |

QEMU 11.1.3 emulated three x86-64 CPUs with 3 GiB RAM and a RAM-backed virtual disk. These timings exclude boot and vary with host load. They do not predict physical disk performance.

With **704 MiB of guest RAM**, XFS → ZFS on a 1 GiB partition took 17.52 s using a sparse RAM image. A separate 512 MiB test with less free memory used disk staging and took 13.97 s.

[Testing and limitations](VERIFY.md) · [Releases](https://github.com/MANICX100/fsmorph/releases)
