# Reboot jobs

**A same-partition rewrite can cause total data loss.** Use disposable systems and keep recovery media, an independent backup and a working boot entry. Console access matters because a large job can run for hours with normal services stopped.

## Linux requirements

fsmorph runs on systemd systems with dracut shutdown support. The build needs Linux headers with BLKGETDISKSEQ and LOOP_CONFIGURE. On Fedora the library development packages are libblkid-devel, libmount-devel and libuuid-devel.

| Component | Purpose |
|---|---|
| util-linux, kmod, rsync with ACL and xattr support | Mounts, drivers, file copy and checksum verification |
| e2fsprogs, xfsprogs, btrfs-progs | Filesystem checks, image creation and direct ext conversion |
| f2fs-tools | Required for F2FS routes |
| OpenZFS kernel module, zfs, zpool, mount.zfs | Required for ZFS routes |
| dracut-shutdown.service | Restores the shutdown environment before systemd releases the original root |

Installation adds the CLI, the optional dracut modules and a systemd template for importing pools created by fsmorph. The running kernel's active initramfs must contain the matching worker. The following example rebuilds the current boot image on a system using standard dracut image paths. **It replaces a boot image.** Keep a bootable recovery entry first. Use the distribution's deployment procedure for custom layouts.

```sh
doas dracut --force --add 'fsmorph fsmorphimage fsmorphzfs' --kver "$(uname -r)"
```

Omit `fsmorphzfs` for installations without OpenZFS. Check `lsinitrd -m` and `systemctl is-active dracut-shutdown.service`. Rebuild after upgrades or kernel changes. The scheduler checks module names. A stale or missing shutdown image can still prevent execution.

## Additional filesystems

Install the tools for both ends of the conversion before building the shutdown image. The dracut modules include these helpers if available. Check the full `lsinitrd` listing for the required programs and kernel modules. A missing helper or driver can stop the job at shutdown.

| CLI name | Linux mount type | Builder | Read-only checks | Identifier in fstab |
|---|---|---|---|---|
| `fat12`, `fat16`, `fat32` | `vfat` | [mkfs.fat](https://github.com/dosfstools/dosfstools/blob/master/src/mkfs.fat.c) | `fsck.fat -n` | `UUID=ABCD-1234` |
| `exfat` | `exfat` | [mkfs.exfat](https://github.com/exfatprogs/exfatprogs/blob/master/manpages/mkfs.exfat.8) | `fsck.exfat -n` | `UUID=ABCD-1234` |
| `ntfs` | `ntfs3` | [mkfs.ntfs](https://manpages.debian.org/bookworm/ntfs-3g/mkntfs.8.en.html) | `ntfsfix -n` | `UUID=0123456789ABCDEF` |
| `hfsplus` or `HFS+` | [hfsplus](https://docs.kernel.org/6.2/filesystems/hfsplus.html) | `mkfs.hfsplus` | `fsck.hfsplus -fn` | 36-character filesystem UUID |
| `apfs` | [apfs](https://github.com/linux-apfs/linux-apfs-rw) | [mkapfs](https://github.com/linux-apfs/apfsprogs) | `apfs-label`, `apfsck` | 36-character container UUID |

The planner cannot distinguish FAT variants from a `vfat` entry alone. Device checks use the on-disk FAT version. The preview shows a provisional UUID when the builder chooses its own serial number. The worker reads the actual UUID from the staging image, checks it against the original fstab and builds the final record before the rewrite.

For FAT, fsmorph translates bytes to whole sectors per cluster and can increase the filesystem sector size to accommodate a larger layout. A FAT32 volume over 32 GiB or a cluster over 32 KiB can be valid. Compatibility varies by operating system and device. An individual FAT file cannot exceed 4 GiB minus one byte. The worker reads back the allocation size from the formatted image, including the two shift fields in the [exFAT boot sector](https://learn.microsoft.com/windows/win32/fileio/exfat-specification).

FAT, exFAT and NTFS targets receive file contents and representable file times. Ownership, permissions, ACLs, extended attributes, directory times and hard-link relationships are omitted. Hard links become independent files. Symlinks, special files, unsupported names and timestamp ranges can stop copying. The worker verifies checksums and compares names in reverse to catch case collisions. HFS+ transfers and NTFS sources omit ACLs and extended attributes. Resource forks, alternate data streams and other metadata outside the Linux file view can be lost.

The NTFS check is limited. Resolve dirty or hibernated volumes in Windows first. New HFS+ volumes are non-journaled. fsmorph never forces a journaled HFS+ mount writable. APFS requires the experimental Linux driver and apfsprogs. Use one unencrypted volume at index zero without snapshots or Fusion storage. APFS writes require `readwrite`, which fsmorph includes for writable mounts. The tested `mkapfs` creates 4 KiB blocks. A different requested size warns and fails image verification if the builder cannot produce it. Never use this workflow for a macOS system container.

## System partition

Converting `/` needs more preparation than a data partition. `fsmorph check` reports it, and `CONFIGURE` performs it.

- **Initramfs.** Every installed kernel needs an initramfs with the new filesystem's driver and no recorded setting that conflicts with it. The running kernel's image also needs the fsmorph modules. Setup rebuilds the images that fall short. **It replaces those boot images**, so keep another way to boot.
- **Kernel command line.** Except for ZFS targets, `root=` must identify the partition by UUID, PARTUUID or device path. `rootflags=` and a conflicting `rootfstype=` are refused.
- **Bootloader.** With `/boot` on the system partition, GRUB must read the new filesystem. Fedora's image reads ext2, ext3, ext4, XFS, Btrfs and F2FS. Before the overwrite, GRUB's own reader checks every boot file in the new copy.
- **ZFS.** Install OpenZFS and its dracut module first, following the [OpenZFS instructions](https://openzfs.github.io/openzfs-docs/Getting%20Started/). fsmorph does not add package repositories. Check that your kernel is within the range the release supports.

For ZFS, setup writes `EFI/fsmorph/grubx64.efi` and `EFI/fsmorph/grub.cfg` to the EFI partition and registers the boot entry `fsmorph` ahead of the others. It needs 16 MiB free there. The pool is limited to the features GRUB reads, so **never run `zpool upgrade` on it**. Snapshots and extra datasets are fine for daily use, but have to be removed before converting back.

The entry stays useful after converting back, because it hands over to the regular menu. To remove it while the system is not on ZFS, find its number with `efibootmgr`, run `doas efibootmgr -b NUMBER -B` and delete `EFI/fsmorph`.

- **Workspace.** `--workspace MOUNT` takes another mounted ext4 or XFS partition. Without it the copy must fit in memory.

If the overwrite is interrupted and you used a workspace, boot rescue media, mount the workspace and write the image back. Check both names first, because this replaces the whole partition:

```sh
doas e2fsck -fn /mnt/work/.fsmorph-recovery.img    # Use the matching checker. Skip this for ZFS
doas dd if=/mnt/work/.fsmorph-recovery.img of=/dev/SYSTEM_PARTITION bs=4M conv=fsync status=progress
```

If writing fails, the worker retries. While the only copy of a system is in memory it keeps retrying until the write succeeds, so do not switch the computer off. Once the new system boots, check it before removing `/etc/fstab.fsmorph.bak`.

## Storage layouts

- For data conversions the operating system lives on a separate partition of any system type above. A data partition or disk must be mounted once. The `plan` and `schedule` commands also need a single six-field fstab entry, which can use `UUID=`, `LABEL=`, `PARTUUID=`, `PARTLABEL=`, a `/dev` path or a legacy ZFS dataset name. A rewrite replaces it with the new `UUID=`. Unsupported options, nested mounts and duplicate source records stop the plan.
- A ZFS source needs one online partition, an empty pool root with `mountpoint=none` and one unencrypted dataset with `mountpoint=legacy`, POSIX ACLs and xattrs. The pool must stay imported until the shutdown worker runs. The worker checks the pool and exports it before writing. No forced import is used.
- The partition table on disk must match the one the kernel is using. Mapped devices such as LVM, RAID, LUKS and loop devices are unsupported.
- F2FS filesystems that span several devices are refused.
- A new ZFS pool uses the partition UUID in its name. MBR partitions use the disk signature and partition number, such as `1234abcd-05`. Pools on whole disks use a random UUID and are found by pool label at boot. Its legacy dataset is `fsmorph_<partition-uuid>/data`. The fstab dependency starts an import service for that pool during boot. The service uses the partition UUID link if the pool is absent. Existing datasets used for separate copies need normal boot import configured.
- A separate destination must be unmounted and empty. An empty lost+found directory is allowed. A block destination is specified by UUID, for example `fsmorph plan /data ext4 UUID=168181e3-82ee-49e1-9df1-b5692f468721`. The plan command reads fstab only and uses illustrative new identifiers for rewrites. The device command resolves the actual partition and shows the proposed record before confirmation.
- Space estimates use source filesystem usage. Compression, sparse files, metadata and sharing can make actual needs differ. The worker uses a tmpfs capped at half of free memory if the estimate plus 256 MiB fits. Otherwise it checks for the estimate plus 128 MiB on root. A failed staging or verification step aborts before the rewrite. A disk-backed image can temporarily fill root and can leave sensitive data in its free space.
- Between XFS, ext2, ext3, ext4, Btrfs, F2FS and ZFS, [rsync](https://download.samba.org/pub/rsync/rsync.1) preserves numeric ownership, permissions, hard links, symbolic links, POSIX ACLs and supported extended attributes. Snapshots, quotas, reflink sharing, project IDs and filesystem-specific properties do not transfer. With SELinux active, existing labels are copied and verified separately. Review custom mount units and references to the old UUID outside fstab.

## Shutdown and recovery

The one-shot queue lives in RAM under `/run/initramfs`. Poweroff and reset discard it. The [dracut shutdown hook](https://github.com/dracut-ng/dracut-ng/blob/main/modules.d/86shutdown/shutdown.sh) runs only on reboot after old-root teardown. It checks for remaining storage mounts, validates the captured identities and fstab, and mounts only the filesystems it needs in a private namespace. Filesystem builders receive a new loop-backed staging image. The same-partition rewrite opens the original partition exclusively and checks its identity again before replacing its contents.

After verification the worker backs up the original file to `/etc/fstab.fsmorph.bak` and atomically replaces fstab. An existing backup blocks another job. The absence of a pending job says nothing about the result. After reboot, check the mounted device, filesystem type, files and permissions before removing any backup.

A failed job can leave a partially written partition or a converted filesystem with stale fstab. Inspect the shutdown console and use rescue media before retrying. A failed disk-backed rewrite may leave `/.fsmorph-recovery.img` on the operating system's root filesystem. Preserve that image. A RAM image disappears at reboot. Restoring fstab alone cannot restore overwritten data. For a separate copy, the original entry can point back to the intact source. For [direct ext4 conversion](https://btrfs.readthedocs.io/en/latest/btrfs-convert.html), retain the saved image and avoid balancing Btrfs if rollback might be needed.
