# Verification for 0.1.0

**Experimental and unsafe. No host storage was converted.** The repository was empty when work began. There was no previous build, benchmark suite, development branch, pull request or issue to compare against.

## Repeatable file-only checks

```sh
make -B CFLAGS='-O2 -g -Werror' test
shellcheck dracut/*.sh tests/*.sh
make -B CC=clang CFLAGS='-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -Werror' test
make -B CFLAGS='-O2 -g -Werror' test
valgrind --leak-check=full --track-fds=yes --error-exitcode=80 ./tests/check
hyperfine --shell=none --warmup 10 --runs 150 './fsmorph plan /data zfs tank/data --fstab tests/example.fstab' './fsmorph --help'
```

The tests exercise all twelve directed migration plans, the ext4 in-place plan, ambiguous records, unsupported mount options, backup collisions, changed configuration, hard links, nonempty targets, helper failures, output overflow and child cleanup. Test state is confined to fresh temporary directories. The CLI tests use a fixture. They never submit a valid job.

GCC with `-fanalyzer`, Clang AddressSanitizer and UndefinedBehaviorSanitizer, ShellCheck, the tests and two staged installs passed. File descriptors return to the initial count after 2,000 table read/plan iterations and repeated subprocess successes and failures. The test checks that there are no unreaped children. Valgrind 3.28.1 reported zero errors, 6,123 allocations and matching frees for the C tests, with only the three inherited descriptors open on exit. A single XFS-to-ZFS plan had 64 allocations with matching frees and 14,944 bytes allocated in total.

C11 uses [libblkid safe probing](https://www.kernel.org/pub/linux/utils/util-linux/v2.37/libblkid-docs/libblkid-Low-level-tags.html) for device signatures and [libmount](https://www.kernel.org/pub/linux/utils/util-linux/v2.37/libmount-docs/) for kernel mount records. They avoid parsing human-readable subprocess output for those checks. The build and shutdown image need util-linux libraries. The worker uses synchronous helpers with bounded output capture and waits for each child. It has no background daemon, sockets, timers or worker threads. The private mount namespace is discarded on exit.

## VM integration results

A QEMU 11.1.3 guest used an isolated, newly created sparse virtual disk in RAM, no host block devices and no network. The guest used Linux 6.8.0-31, OpenZFS 2.2.2, rsync 3.5.2 and a minimal initramfs. Each route had a new ext4 root fixture and separate new source and destination fixtures, except for the in-place case. Systemctl and lsinitrd readiness replies were simulated inside the guest. The guest ran the real scheduler, then unmounted its filesystems, transferred the queue into the simulated shutdown root and sourced the actual dracut hook.

| From | Tested destinations | Result |
|---|---|---|
| XFS | ZFS, ext4, Btrfs | 3 passed |
| ZFS | XFS, ext4, Btrfs | 3 passed |
| ext4 | XFS, ZFS, Btrfs | 3 passed |
| Btrfs | XFS, ZFS, ext4 | 3 passed |
| ext4 in place | Btrfs | 1 passed |

The guest checked a 4 MiB random file by SHA-256, a small file, hard-link identity, a symlink, a named POSIX ACL entry, a user xattr, the changed fstab type and the presence of the backup. Each copied source was remounted read-only and its small file read back. The in-place test remounted the converted partition. Duplicate scheduling, cancellation, poweroff exclusion, mounted storage, changed fstab and nonempty destination checks passed. A reverse migration initially found XFS private ACL attributes during verification. The final build transfers POSIX ACLs through rsync's ACL support and excludes the redundant XFS representations from xattr handling.

An unprivileged dracut 111 staging build with the binary path redirected into a temporary installation included the worker, shutdown hook and filesystem helpers. It emitted an ldconfig warning about chroot privileges. This image omitted kernel modules and ZFS and was inspected with lsinitrd only.

## Baseline and gaps

On the x86-64 Fedora development host the unstripped GCC build was 103,904 bytes. The sample plan reached 3,400 KiB peak RSS in one GNU time run. Hyperfine measured a mean of 1.5 ms with 0.8 ms standard deviation for planning, roughly 670 sequential invocations per second, and 2.0 ms with 0.8 ms standard deviation for help. Startup measurements were noisy. These establish an initial CLI baseline only.

The performance and resource audit is incomplete. There is no prior version for regression comparisons. Large-volume throughput, peak memory of external tools, interruption during writes, full disks, power loss, hardware watchdogs, SELinux enforcement, pool export/import timing, a distribution's complete systemd-to-dracut reboot sequence and recovery on real hardware remain unverified. A successful VM run is no assurance of data safety.
