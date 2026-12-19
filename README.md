# fsmorph

> [!CAUTION]
> **UNSAFE. This experimental program may permanently destroy data or leave Linux unable to boot.**
> Use a disposable VM. Keep an independent backup and test restoring it before considering any conversion. A retained source, a snapshot, or an fstab backup cannot replace that backup.

[![Release](https://img.shields.io/github/v/release/MANICX100/fsmorph?include_prereleases)](https://github.com/MANICX100/fsmorph/releases)
[![Checks](https://github.com/MANICX100/fsmorph/actions/workflows/check.yml/badge.svg)](https://github.com/MANICX100/fsmorph/actions/workflows/check.yml)
[![Downloads](https://img.shields.io/github/downloads/MANICX100/fsmorph/total)](https://github.com/MANICX100/fsmorph/releases)
![Linux](https://img.shields.io/badge/platform-Linux-blue)
![C11](https://img.shields.io/badge/toolchain-C11-blue)
![License unspecified](https://img.shields.io/badge/license-unspecified-lightgrey)

`fsmorph` is a native Linux CLI for moving a data mount to a different filesystem without formatting a partition. It never runs a formatter, creates pools, partitions disks, erases the old source, or requests a reboot.

| Source ↓ / target → | XFS | ZFS | ext4 | Btrfs |
|---|---|---|---|---|
| XFS | — | Copy | Copy | Copy |
| ZFS | Copy | — | Copy | Copy |
| ext4 | Copy | Copy | — | Copy or in place |
| Btrfs | Copy | Copy | Copy | — |

**Copy** needs a separate, empty, already formatted filesystem or legacy ZFS dataset with enough space. The source stays intact. The destination takes over the original mount point after verification. For example, XFS to ZFS requires an existing dataset. Creating a pool on the XFS partition would overwrite filesystem metadata.

**In place** changes ext4 metadata on the same partition using [btrfs-convert](https://btrfs.readthedocs.io/en/latest/btrfs-convert.html). It needs free space, compatible features and a clean filesystem. Power loss, unsupported features or a failed conversion can leave the only copy unusable. The saved ext4 image is left alone. Do not balance the filesystem if you might need rollback.

## Preview XFS to ZFS

Previewing a fixture only reads the named file. No privilege, devices or OpenZFS installation are needed.

```sh
make
./fsmorph plan /data zfs tank/data --fstab tests/example.fstab
```

The proposed record keeps the original mount point and security restrictions, drops XFS-only options and orders the [legacy ZFS mount](https://openzfs.github.io/openzfs-docs/man/master/8/mount.zfs.8.html) after pool import.

```fstab
tank/data /data zfs defaults,nodev,nosuid,x-systemd.requires=zfs-import.target 0 0
```

Without `--fstab FILE`, plans read `/etc/fstab`. A successful plan checks syntax and routing only. Other examples assume the named mount has the indicated source type.

```sh
# Existing ZFS mount to a separate XFS partition
fsmorph plan /data xfs UUID=168181e3-82ee-49e1-9df1-b5692f468721
# Existing ext4 mount to Btrfs in place
fsmorph plan /data btrfs
```

## Build and install on a Linux test guest

Use a C11 compiler, make, Linux headers with BLKGETDISKSEQ, and development packages for libblkid, libmount and libuuid. Tests also need rsync with ACL and xattr support. On Fedora the development packages are libblkid-devel, libmount-devel and libuuid-devel.

```sh
make && make test && doas make install
```

The equivalent install step with sudo is `sudo make install`. A staged install uses `make install DESTDIR="$(mktemp -d)"`. Installation adds the CLI and optional dracut modules. It leaves boot images and the queue alone.

The reboot path needs systemd, dracut with shutdown support, util-linux mount, kmod, e2fsprogs, xfsprogs, btrfs-progs and rsync. For ZFS it also needs an already working OpenZFS setup, zfs, mount.zfs and automatic pool import on the next boot. Include `fsmorph` and, for ZFS, `fsmorphzfs` in the running kernel's dracut image. Use the distribution's image deployment procedure and retain a working recovery entry. To build a **separate test image** in a new directory without replacing a boot image, run the following in a disposable guest.

```sh
out=$(mktemp -d) && doas dracut --add 'fsmorph fsmorphzfs' "$out/test.img" "$(uname -r)"
```

A separate image alone does not arm scheduling. The active image inspected by `lsinitrd -m` and restored by dracut at shutdown must contain the modules and matching binary. Rebuild after updates. A missing restore, wrong image, disabled service or unclean shutdown can skip the job.

## Reboot jobs

**These commands can commit real writes on the next reboot.** Use only on a disposable system with a tested recovery path. Review the preview, pool health, capacity, boot import, watchdog timeouts and backups first. A job can take hours.

```text
fsmorph schedule MOUNT TYPE [DEST] --accept-data-loss
fsmorph status
fsmorph cancel
```

Use root for queue operations. For XFS to ZFS the arguments are `/data zfs tank/data`. For an in-place ext4 conversion they are `/data btrfs`. Only omit DEST for that one route. The CLI refuses to replace an existing job. Cancel before starting shutdown. The queue lives in RAM under `/run/initramfs` and disappears on poweroff or reset.

1. Scheduling checks the mounted source, destination identity, root layout and shutdown prerequisites. It captures the current fstab and pins partition UUID, size, disk sequence and device number or the ZFS dataset GUID.
2. On a clean reboot, the [dracut shutdown hook](https://github.com/dracut-ng/dracut-ng/blob/main/modules.d/86shutdown/shutdown.sh) consumes the job once after old-root teardown. It refuses remaining storage mounts. In a private mount namespace it briefly mounts root read-only to recheck fstab, then unmounts it.
3. For a copy, the worker checks filesystems, mounts the source read-only and destination writable, runs [rsync](https://download.samba.org/pub/rsync/rsync.1) with numeric ownership, hard links, ACLs, sparse files and extended attributes, syncs and verifies with a checksum dry run. For in-place work it runs a read-only ext4 check, converts with the original UUID and label, then checks Btrfs.
4. After verification and unmounting, it temporarily mounts root writable. It rechecks fstab, preserves the original at `/etc/fstab.fsmorph.bak`, then atomically replaces the file. It retains unrelated records and comments, sets dump to zero and filesystem check order to 2 for ext4 or 0 otherwise. An existing backup blocks another job.

## Limits and recovery

- Only single-device data mounts with one six-field fstab record are supported. Use `UUID=...` for plain partitions or `pool/dataset` for ZFS. Root must be a separate plain ext4 or XFS partition. Root conversion, encrypted mappings, LVM, RAID, nested mounts, Btrfs subvolumes and multi-device Btrfs are outside this release.
- ZFS requires an imported leaf dataset with `mountpoint=legacy`, POSIX ACLs and xattrs enabled. It must remain imported but unmounted at the hook. fsmorph never forces an import. Configure boot import separately. A host exporting the pool before this hook cannot run that job.
- Use an unmounted, empty destination. An empty ext4 lost+found directory is allowed. No snapshots, clones, quotas, project IDs, reflink layout, encryption policies or filesystem-specific properties are transferred. Check security labels, services, custom mount units, backups and any references to the old volume outside fstab yourself. Unknown mount options stop the plan.
- Watch the shutdown console. A failed job can leave partial files or a converted partition with stale fstab. A missing queue means only that no job is pending. A reboot may proceed after failure. Use rescue media to inspect actual filesystem types and both fstab files before mounting or retrying. For a copy, the old record can point back to the intact source. After an in-place change, restoring the old record alone may prevent boot.
- After boot, verify the mounted source, type, data and permissions. Retain the original data and fstab backup. See [verification notes](VERIFY.md) for the tested scope.
