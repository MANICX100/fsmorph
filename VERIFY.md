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
