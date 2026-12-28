# Verification for 0.7.0

All conversions ran in virtual machines without network cards, on newly created disk images. No host partition, boot image, firmware setting or shutdown job was used.

## System partition

A Fedora 45 guest (Linux 7.2.11, dracut, SELinux enforcing, OpenZFS 2.4.5 built from source) booted through UEFI firmware and GRUB with `/boot` inside a 4.7 GiB system partition. Every conversion used the real setup, scheduler, reboot, dracut shutdown environment and a normal boot afterwards. The image left out firmware, network and graphics drivers and some documentation.

| Case | Result |
|---|---|
| In memory, 6 GiB RAM | XFS → ZFS → ext4 → ZFS → XFS |
| In memory, 6 GiB RAM | XFS → ext2 → F2FS → Btrfs → ZFS → F2FS → ext3 |
| In memory, 6 GiB RAM, final source | XFS → F2FS → ZFS → Btrfs |
| `--workspace`, 2.6 GiB RAM | XFS → ZFS → Btrfs |
| Data partition | ext4 → XFS → ZFS on a ZFS system, then ZFS → F2FS on a Btrfs system |
| Setup, then cancel | The new boot entry started the unchanged system |
| Kernel added and removed on ZFS | The menu listed the new kernel first, left out one without ZFS and returned to its previous contents |
| Power cut while writing ZFS | Partition left half written. The workspace image was written back and the system booted |
| Missing package | Installed during setup. `dnf` was replaced by a stand-in because the guest had no network |
| Refusals | Running kernel without ZFS, another kernel without F2FS, Secure Boot (simulated variable), full EFI partition, too little memory, NTFS, exFAT |

After each boot the root type and a manifest of 29,536 lines were compared. It covers `/usr`, `/opt`, `/srv` and `/home`: file hashes, ownership, modes, timestamps, hard-link counts, SELinux labels and capabilities, plus hashes of `/etc`. Every manifest matched. The regular GRUB files and boot entries on disk hashed the same before and after setup.

## Data partitions

The 0.6.0 suite was repeated on Linux 7.4.0, and Ubuntu's 6.8.0-31 with OpenZFS 2.2.2. All 72 checks passed, including 39 conversions. A hash of all data disks outside the selected device matched before and after every conversion.

GCC, Clang address and undefined behaviour sanitizers, GCC's analyzer, ShellCheck and two identical staged installs passed. Valgrind reported 6,892 allocations and frees, zero errors and three inherited descriptors.

## Fixes to existing behaviour

- **ZFS sources were refused with OpenZFS 2.4.5**, which leaves the state out of the listing fsmorph used. Both layouts are now read.
- Data conversions were refused when the system partition was not ext4 or XFS. Every system type now works.

## Performance

Ten interleaved runs per build on a 340 MiB partition, in milliseconds. Ranges overlap on every route.

| Route | 0.6.0 median (range) | 0.7.0 median (range) |
|---|---:|---:|
| ext4 → XFS | 351 (340–400) | 367 (338–392) |
| ext4 → exFAT | 357.5 (342–381) | 360.5 (339–371) |
| Direct ext4 → Btrfs | 33.5 (31–45) | 32 (30–36) |

The sample ZFS plan took 458 and 459 µs before and 458 and 459 µs after, with 64 allocations totalling 14,944 bytes in both. Peak RSS was 3,184–3,284 KiB before and 3,272–3,500 KiB after. The unstripped build grew from 261,976 to 324,400 bytes.

**Audit incomplete.** Physical hardware and firmware, distributions other than Fedora, packaged OpenZFS builds, real package installation, real kernel package updates on ZFS, firmware with Secure Boot, large systems, 4 KiB-sector disks, a power cut during an in-memory conversion, APFS, external helper memory and kernel memory were not tested. These samples cannot exclude small regressions.

# Verification for 0.6.0

All conversions ran in virtual machines without network cards, on newly created disk images. No host partition, boot image or shutdown job was used.

## System partition

A Fedora 45 guest (Linux 7.2.11, dracut, SELinux enforcing) booted through UEFI firmware and GRUB from a 4.2 GiB system partition with `/boot` inside it. **Every conversion used the real scheduler, a real reboot, the real dracut shutdown environment and a normal boot afterwards.** To save space the image left out firmware, network and graphics drivers and some documentation.

| Case | Result |
|---|---|
| In memory, 5 GiB RAM | XFS → ext4 → Btrfs → XFS |
| `--workspace`, 2.3 GiB RAM | XFS → ext4 → Btrfs, alternating with ext4 → XFS → Btrfs on a data partition in the same guest |
| Power cut during the overwrite | Partition left half written. The workspace image passed `e2fsck`, was written back and the system booted |
| Failing disk | The first flush returned an I/O error in three runs because the host's temporary storage was full. The retry completed each job |
| Refusals | Unprepared initramfs, second kernel without an initramfs, recorded `rootfstype=`, GRUB without the driver, too little memory, NTFS, F2FS, whole system disk, EFI partition, FAT workspace, the partition as its own workspace |

After each boot the root type, UUID and a manifest of 27,455 lines were compared. The manifest covers `/usr`, `/opt`, `/srv` and `/home`: file hashes, ownership, modes, timestamps, hard-link counts, SELinux labels and capabilities, plus hashes of `/etc`. Every manifest matched and no service failed.

## Data partitions

The full 0.5.0 suite was repeated on Linux 7.4.0, and Ubuntu's 6.8.0-31 with OpenZFS 2.2.2. All 72 checks passed, including 39 conversions. A hash of all data disks outside the selected device matched before and after every conversion.

GCC, Clang address and undefined behaviour sanitizers, GCC's analyzer, ShellCheck and two identical staged installs passed. Valgrind reported 6,873 allocations and frees, zero errors and three inherited descriptors.

## Fixes to existing behaviour

These affected data conversions too, and earlier releases did not catch them because their tests simulated the shutdown handoff with SELinux off.

- **Conversions that rewrite the partition stopped at a real reboot** if the loop driver was a module not already loaded. The original was untouched. The worker now loads the drivers it needs.
- With SELinux enforcing, a source containing an unlabelled file failed to copy or verify. Labels are now copied and compared separately.
- Write failures report the step, position and cause, and are retried.

## Performance

Ten interleaved runs per build on a 340 MiB partition, in milliseconds. Ranges overlap on every route.

| Route | 0.5.0 median (range) | 0.6.0 median (range) |
|---|---:|---:|
| ext4 → XFS | 360 (302–382) | 347.5 (318–383) |
| ext4 → exFAT | 345.5 (328–364) | 350.5 (324–373) |
| Direct ext4 → Btrfs | 36.5 (30–45) | 31 (30–47) |

The sample ZFS plan took 454 and 457 µs before and 457 and 457 µs after, with 64 allocations totalling 14,944 bytes in both. Peak RSS was 3,340–3,380 KiB before and 3,164–3,296 KiB after. The unstripped build grew from 221,720 to 261,944 bytes.

**Audit incomplete.** Physical hardware, distributions other than Fedora, systemd-boot, Secure Boot, large systems, 4 KiB-sector disks, a power cut during an in-memory conversion, APFS, external helper memory and kernel memory were not tested. These samples cannot exclude small regressions.

# Verification for 0.5.0

Virtual machines received only newly created disk images. No host partition, boot image or shutdown job was used.

## Coverage

QEMU with KVM ran Linux 7.4.0, and Ubuntu's 6.8.0-31 with OpenZFS 2.2.2 for the ZFS routes. Guests ran real udev. Service readiness, initramfs listings and the queue handoff were simulated. All 72 checks passed on the final source, including 39 conversions.

| Area | Result |
|---|---|
| Mounted whole disks | 11 conversions among ext3, ext4, XFS, Btrfs, F2FS, exFAT, NTFS, FAT32 and HFS+, including direct ext4 → Btrfs |
| No fstab entry | Whole disk and GPT partition mounted at a desktop path with a space. fstab stayed identical |
| Disk with one partition | The partition was selected and converted |
| ZFS | `zpool create` on blank disks and empty tables, export, boot import and remount. Whole disk, MBR and GPT conversions in both directions |
| Blank disks | 11 other filesystems created and mounted, with no partitions added |
| Refusals | Several partitions, system disk, unmounted filesystem or pool, active and idle swap, loop, extended, EFI, aliased, overlapping |

**Every conversion compared a hash of all data disks outside the selected device before and after. The hashes always matched.** Refusals hashed all data disks in full. Payloads were compared by SHA-256.

GCC, Clang address and undefined behaviour sanitizers, GCC's analyzer, ShellCheck and two identical staged installs passed. Valgrind reported 6,866 allocations and frees, zero errors and three inherited descriptors.

## Fix to existing behaviour

An HFS+ target occasionally failed its check with stale counts, in two of roughly 125 runs, and the job stopped before the source was written. The likely cause is another process, such as udev, caching blocks of the staging device during the copy. The image is now checked through a fresh loop device. It passed 270 consecutive HFS+ runs with a competing prober. The previous release passed all 90 control runs, so the failure is rare and the cause is inferred.

## Performance

Ten interleaved runs per build on a 340 MiB partition, in milliseconds. Ranges overlap on every route.

| Route | 0.4.0 median (range) | 0.5.0 median (range) |
|---|---:|---:|
| ext4 → XFS | 358.5 (317–385) | 358 (317–391) |
| ext4 → exFAT | 359 (324–393) | 348.5 (341–374) |
| Direct ext4 → Btrfs | 33 (31–49) | 39 (29–46) |

The sample ZFS plan took 465 and 473 µs before and 468 and 470 µs after, with 64 allocations totalling 14,944 bytes in both. The unstripped build grew from 210,640 to 221,688 bytes.

**Audit incomplete.** Physical hardware, a real dracut reboot, power loss, large datasets, 4 KiB-sector disks, APFS, external helper memory and kernel memory were not tested. These samples cannot exclude small regressions.

# Verification for 0.4.0

Virtual machines received only newly created disk images. No host partition, boot image or shutdown job was used.

## Coverage

QEMU 11.1.4 with KVM ran Linux 7.4.0, and Ubuntu's 6.8.0-31 with OpenZFS 2.2.2 for the ZFS routes. Each guest ran the interactive CLI, unmounted its root and ran the shutdown worker. Service readiness, initramfs listings, udev links and the queue handoff were simulated. All 72 checks passed on the final source.

| Area | Result |
|---|---|
| MBR logical partition | 12 conversions among ext2, ext3, ext4, F2FS, XFS and Btrfs, including direct ext2 and ext3 → Btrfs |
| GPT partition | 6 conversions through exFAT, NTFS, FAT32, HFS+, F2FS and ext4 |
| ZFS on MBR and GPT | 6 conversions to and from ZFS, including boot import by MBR identifier |
| Selection | `/dev` paths, `LABEL=`, `PARTUUID=` and `PARTLABEL=` with a space, on the command line and in fstab |
| Refusals | Disks with partitions, system disk, root, extended, EFI, aliased, overlapping, moved and unmounted partitions, stale tables, cloned MBR signatures |
| Blank disks | 11 filesystems created, checked, mounted and written. Empty MBR and GPT tables replaced |
| Occupied disks | All 11 whole-disk filesystems plus swap, mounted and loop devices refused |

**Every conversion hashed the entire disk outside the selected partition before and after, including the partition table, gaps and randomly filled neighbours. The hashes always matched.** Refusals were checked the same way over the whole disk, and the other three disks stayed byte-identical while blank disks were formatted. Payloads were compared by SHA-256. Routes between Linux filesystems also checked hard links, symlinks, ownership, POSIX ACLs and xattrs.

GCC, Clang address and undefined behaviour sanitizers, GCC's analyzer, ShellCheck and two identical staged installs passed. Valgrind reported 6,865 allocations and frees, zero errors and three inherited descriptors.

## Fixes to existing behaviour

- Btrfs sources failed to mount on Linux 7.4 because `nologreplay` was removed. `rescue=nologreplay` replaces it.
- ext4 → Btrfs failed at shutdown when the source had 1 KiB blocks. These now use the verified rewrite.

## Performance

Twelve interleaved runs per build on a 340 MiB partition, in milliseconds. Ranges overlap on every route.

| Route | 0.3.0 median (range) | 0.4.0 median (range) |
|---|---:|---:|
| ext4 → XFS | 345.5 (292–403) | 341.5 (290–372) |
| ext4 → exFAT | 318 (301–323) | 329 (305–353) |
| Direct ext4 → Btrfs | 34 (30–48) | 33.5 (32–46) |

The sample ZFS plan took 471 and 473 µs before and 473 and 473 µs after, with 64 allocations totalling 14,944 bytes in both. Peak RSS was 3,184–3,228 KiB before and 3,280–3,472 KiB after. The unstripped build grew from 183,016 to 210,608 bytes.

**Audit incomplete.** Physical hardware, a real dracut reboot, power loss, large datasets, partition tables other than GPT and MBR, 4 KiB-sector disks, external helper memory and kernel memory were not tested. APFS was not retested. These samples cannot exclude small regressions.

# Verification for 0.3.0

The tests used private regular files and isolated virtual machines. The guests received only new virtual disks. No host partitions, boot images or shutdown jobs were used for conversion.

## Coverage

```sh
FSMORPH_TEST_FAT=1 make -B CFLAGS='-O2 -g -Werror' test
shellcheck dracut/*.sh tests/*.sh
FSMORPH_TEST_FAT=1 make -B CC=clang CFLAGS='-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -Werror' test
make -B CFLAGS='-O2 -g -fanalyzer -Werror'
make -B CFLAGS='-O2 -g -Werror' test
FSMORPH_TEST_FAT=1 valgrind --leak-check=full --track-fds=yes --error-exitcode=80 ./tests/check
```

The planner tests cover 110 ordered pairs, including reconstruction of rewrite plans, short volume IDs, Linux mount names, options and invalid sizes. The optional dosfstools test formats a sparse 40 GiB regular file as FAT32 with 64 KiB clusters. It checks the filesystem, reads back the size and rejects mismatched sizes and FAT variants. It does not transfer 40 GiB of data.

GCC, Clang sanitizers, ShellCheck, two identical staged installs and systemd unit verification passed. GCC's analyzer flagged a potential null dereference in the existing ZFS output parser. The preceding output check already implied a newline. An explicit check now makes that dependency clear and the analyzer passes.

The worker stays in C11. [libblkid superblock tags](https://cdn.kernel.org/pub/linux/utils/util-linux/v2.31/libblkid-docs/libblkid-Superblocks-probing.html) provide the FAT version, type and UUID through the existing library. One bounded header read verifies a requested allocation unit without a new library or helper process. Builders and drivers remain external dependencies listed in [setup](SETUP.md#additional-filesystems).

## Virtual disks

QEMU software emulation used three CPUs, 2 GiB RAM, Linux 6.18.69, [apfsprogs b9c4cb4](https://github.com/linux-apfs/apfsprogs/commit/b9c4cb4) and [linux-apfs-rw ddaa3d8](https://github.com/linux-apfs/linux-apfs-rw/commit/ddaa3d8). The guest ran the interactive CLI, confirmed the job, unmounted the guest root and ran the shutdown worker. Service readiness, initramfs module listings and the queue handoff were simulated. Each leg remounted the result with the new fstab type and options, compared the UUID with blkid and verified an 8 MiB random file by SHA-256.

All seven round trips passed on repeated runs. These elapsed seconds are from the final run, with the guests running concurrently. FAT12 used a 64 MiB partition and the others used 512 MiB each. The timings include checks, copying, the full rewrite, readback and fstab replacement. They are unsuitable for ranking filesystems.

| Format | Requested size | From ext4 (s) | Back to ext4 (s) | Higher peak RSS (KiB) |
|---|---:|---:|---:|---:|
| FAT12 | 32 KiB | 1.58 | 1.68 | 6,876 |
| FAT16 | 16 KiB | 8.82 | 5.35 | 6,688 |
| FAT32 | 64 KiB | 6.17 | 5.64 | 6,768 |
| NTFS | 64 KiB | 9.27 | 5.73 | 6,676 |
| exFAT | 128 KiB | 6.21 | 5.54 | 6,844 |
| HFS+ | 4 KiB | 7.96 | 5.74 | 35,084 |
| APFS | 4 KiB | 6.26 | 5.65 | 6,712 |

A separate ext4 → FAT32 copy passed in 0.68 s. Both volumes retained the payload. Three failure cases exercised a case collision with equal file contents, an 8 KiB APFS request against a 4 KiB builder and a 1,536-byte FAT12 request rejected by the formatter. Every failed job left the entire virtual source partition byte-identical by SHA-256.

## Resource and performance audit

The review covered the CLI, queue, fstab replacement, helper processes, device probes, mount lifecycle, staging, transfer, boot scripts and service. The existing stress tests compare descriptor counts over 2,000 plans and repeated helper failures, check that children were reaped and exercise failed transfers and backup conflicts. Valgrind reported 6,626 allocations and frees in the expanded test process, zero errors and three inherited descriptors at exit. The 0.2.0 baseline had 6,150 allocations and frees.

The unstripped GCC build grew from 149,672 to 182,984 bytes. The sample ZFS copy plan used 64 allocations totaling 14,944 bytes in both builds. Three peak RSS samples ranged from 3,188 to 3,392 KiB before and 3,284 to 3,512 KiB after. The expanded file suite took 137.7 ± 17.5 ms versus 131.1 ± 21.8 ms for the original suite over 15 runs with the optional FAT test disabled.

Unpinned CLI measurements showed substantial scheduling noise. Two runs of `taskset -c 6 hyperfine -N -w 50 -r 500` in opposite orders measured the sample ZFS copy plan at 454 and 456 µs before and 457 and 453 µs after, roughly 2,200 plans/s for both. Help took 416 and 409 µs before and 426 and 409 µs after. The 64 KiB FAT32 plan averaged 474 µs.

The same guest ran both builds against fresh 512 MiB fixtures. Direct ext4 → Btrfs took 0.55 and 0.55 s before, 0.59 and 0.53 s after. For ext4 → XFS the first comparison took 5.12 and 5.15 s before, 8.58 and 5.43 s after. Reversing the order gave 5.50 and 8.49 s before, 5.53 and 5.38 s after. Both builds showed a slow outlier. Median throughput based on partition size was approximately 96 and 93 MiB/s respectively. These samples cannot resolve small performance differences.

**Audit incomplete.** Physical hardware, a full dracut reboot, power loss, sustained load, external helper allocations, kernel memory, unusual sector sizes, multi-volume Apple layouts and the full legacy ZFS matrix were not exercised in this run. File-level verification cannot validate metadata the target cannot store. No claim of zero regressions across all workloads is made.

# Verification for 0.2.0

**Experimental and unsafe.** The integration tests used fresh virtual disks in isolated QEMU guests. No host disks were attached to the guests. The host did not receive a conversion job or boot changes.

## Local tests

```sh
make -B CFLAGS='-O2 -g -Werror' test
shellcheck dracut/*.sh tests/*.sh
make -B CC=clang CFLAGS='-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -Werror' test
make -B CFLAGS='-O2 -g -Werror' test
valgrind --leak-check=full --track-fds=yes --error-exitcode=80 ./tests/check
hyperfine --shell=none --warmup 20 --runs 300 './fsmorph plan /data zfs tank/data --fstab tests/example.fstab' './fsmorph --help'
```

The C and shell tests cover all ordered pairs for same-partition and separate-destination plans, queue plan reconstruction, rejection of ambiguous or incompatible records, sparse image transfers, wrong image sizes, changed configuration, backup collisions, hard links and failed helpers. They use temporary files and a sample fstab. No successful scheduling or device access is required for these tests.

GCC's static analyzer, Clang AddressSanitizer and UndefinedBehaviorSanitizer, ShellCheck, the tests, two staged installs and systemd unit verification passed. Valgrind 3.28.1 reported 6,150 allocations with matching frees in the test process, zero errors and only three inherited descriptors left open. The tests check descriptor counts across 2,000 plan iterations and repeated helper failures, and verify no child processes remain.

The C11 worker uses [libmount](https://www.kernel.org/pub/linux/utils/util-linux/v2.38/libmount-docs/libmount-Table-of-filesystems.html) for mount records and [libblkid](https://www.kernel.org/pub/linux/utils/util-linux/v2.37/libblkid-docs/libblkid-Low-level-tags.html) for signatures. Both ship with util-linux. [LOOP_CONFIGURE](https://man7.org/linux/man-pages/man4/loop.4.html) attaches a new sparse file with automatic loop cleanup. The worker waits for helpers, bounds captured output, closes staging descriptors and confines temporary mounts to a private namespace. Failed disk writes retain the recovery image when possible.

## Virtual machine results

The guest used QEMU 11.1.3 with software CPU emulation, Linux 6.8.0-31, OpenZFS 2.2.2, rsync 3.5.2 and an isolated initramfs. The scheduling phase ran inside a guest root with a fresh ext4 system partition. For each route, the harness made new data partitions and mounted the source. It ran the CLI, unmounted the guest filesystems, transferred the queue into the shutdown environment, then timed the actual worker with GNU time. Systemctl and lsinitrd readiness responses and the handoff to the worker were simulated. No automatic reboot was issued outside the guest simulation.

All 12 same-partition routes passed, including the ZFS import helper. Each target was remounted and checked for the SHA-256 digest of an 8 MiB random file, small file contents, hard-link identity, symlink destination, POSIX ACL, user xattr, changed fstab type and original fstab backup. The worker rejected whole disks, system mounts, same-type requests and a ZFS snapshot fixture. Enter cancelled, explicit confirmation queued the job and only the explicit now response triggered the simulated reboot.

[Same-partition timings](README.md#benchmarks) include one final run per route. A preceding run of each also passed. Separate low-memory runs demonstrated both staging paths. The 1 GiB XFS → ZFS case completed in a 704 MiB guest using sparse RAM staging. Allocated data and metadata, rather than nominal size alone, determine the space requirement.

### Existing operations

The same 512 MiB fixture layout and 8 MiB payload were used for the previous release and this one. The table shows seconds for separate-destination copies and the existing direct conversion. The updated guest used Ubuntu's XFS image builder to match its kernel. Measurements include emulator and host scheduling noise, with some other tests running concurrently.

| Route | 0.1.0 | 0.2.0 | Repeat 0.1.0 | Repeat 0.2.0 |
|---|---:|---:|---:|---:|
| XFS → ZFS | 0.84 | 0.76 | 0.83 | 0.82 |
| XFS → ext4 | 0.56 | 0.57 | 0.53 | 0.54 |
| XFS → Btrfs | 0.67 | 0.71 | 0.71 | 0.66 |
| ZFS → XFS | 0.66 | 0.65 | 0.63 | 0.62 |
| ZFS → ext4 | 0.63 | 0.57 | 0.64 | 0.65 |
| ZFS → Btrfs | 0.80 | 0.63 | 0.71 | 0.63 |
| ext4 → XFS | 0.51 | 0.57 | 0.53 | 0.52 |
| ext4 → ZFS | 0.71 | 0.79 | 0.63 | 0.63 |
| ext4 → Btrfs | 0.61 | 0.59 | 0.57 | 0.56 |
| Btrfs → XFS | 0.54 | 0.54 | 0.56 | 0.53 |
| Btrfs → ZFS | 0.65 | 0.63 | 0.66 | 0.68 |
| Btrfs → ext4 | 0.51 | 0.54 | 0.55 | 0.50 |
| Direct ext4 → Btrfs | 0.91 | 0.95 | 0.91 | 0.94 |

The repeats ran sequentially with the same guest tools. The largest initial delay, 80 ms for ext4 → ZFS, disappeared on repeat. Direct conversion took 30–40 ms longer and XFS → ext4 took 10 ms longer in both comparisons. Two runs cannot establish whether these small differences persist.

On x86-64 Fedora, 300 Hyperfine launches per command measured the old and new sample copy plan at 663 ± 24 and 665 ± 23 microseconds respectively, about 1,500 plans per second. Help took 608 ± 24 and 596 ± 19 microseconds. The plan used 64 allocations totaling 14,944 bytes in both versions. Single-run peak RSS was 3,212 and 3,276 KiB. The unstripped GCC build grew from 103,904 to 149,672 bytes with the new image engine.

## Gaps

A dracut 111 staging build included the CLI, image tools, base module and shutdown hook. It used a redirected installation path, omitted the kernel and ZFS module and emitted an ldconfig warning about chroot privileges. It was inspected with lsinitrd. A complete distribution reboot, automatic systemd pool import, physical hardware, SELinux, watchdogs, power loss and recovery from interrupted writes remain unverified.

The resource and performance audit remains incomplete. Single VM measurements cannot distinguish small regressions from timing noise. External tool memory, kernel caches and allocations, staging exhaustion, sustained throughput and performance on large datasets have not been characterized. The new rewrite routes have no comparable previous implementation.
