#include "fsmorph.h"

#include <blkid/blkid.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <libmount/libmount.h>
#include <linux/fs.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

static bool zfs(const struct volume *v)
{
    return !strcmp(v->type, "zfs");
}

static int identify(struct volume *v, bool exclusive)
{
    int fd = open(v->path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | (exclusive ? O_EXCL : 0));
    if (fd < 0)
        return fail("cannot open %s: %m", v->path);
    int rc = -1;
    blkid_probe p = blkid_new_probe();
    struct stat st;
    const char *uuid, *type;
    if (!p || fstat(fd, &st) || !S_ISBLK(st.st_mode)) goto done;
    v->dev = st.st_rdev;
    char part[128];
    snprintf(part, sizeof part, "/sys/dev/block/%u:%u/partition", major(v->dev), minor(v->dev));
    if (access(part, F_OK) || ioctl(fd, BLKGETDISKSEQ, &v->seq) ||
        ioctl(fd, BLKGETSIZE64, &v->bytes) || blkid_probe_set_device(p, fd, 0, 0) ||
        blkid_probe_enable_partitions(p, 1) || blkid_do_safeprobe(p) ||
        blkid_probe_has_value(p, "PTTYPE") ||
        blkid_probe_lookup_value(p, "TYPE", &type, NULL) ||
        blkid_probe_lookup_value(p, "UUID", &uuid, NULL) ||
        strlen(uuid) != 36 || strcmp(v->type, type) ||
        (*v->spec && strcasecmp(v->spec + 5, uuid))) goto done;
    if (!strcmp(type, "btrfs")) {
        // num_devices in the primary on-disk Btrfs superblock.
        uint64_t devices;
        if (pread(fd, &devices, 8, 65536+136) != 8 || le64toh(devices) != 1) goto done;
    }
    strcpy(v->uuid, uuid);
    rc = 0;
done:
    if (p) blkid_free_probe(p);
    close(fd);
    if (rc) return fail("%s must be an unambiguous, matching, single-device partition", v->path);
    return 0;
}

static int dataset(struct volume *v, bool offline)
{
    char values[512], names[512], guid[32], mounted[8], xattr[8];
    if (capture(values, "zfs", "get", "-Hp", "-o", "value",
                "guid,mountpoint,acltype,mounted,xattr", v->spec) ||
        sscanf(values, "%31[0-9]\nlegacy\nposix\n%7s\n%7s", guid, mounted, xattr) != 3 ||
        (offline && strcmp(mounted, "no")) || !strcmp(xattr, "off") ||
        capture(names, "zfs", "list", "-Hr", "-o", "name", v->spec) ||
        strcspn(names, "\n") != strlen(v->spec) || strlen(names) != strlen(v->spec)+1)
        return fail("need an imported legacy ZFS leaf dataset with POSIX ACLs and xattrs");
    strcpy(v->uuid, guid);
    return 0;
}

static int pin(struct volume *v, bool offline)
{
    if (zfs(v)) return dataset(v, offline);
    char by_uuid[sizeof v->spec+32], resolved[PATH_MAX];
    snprintf(by_uuid, sizeof by_uuid, "/dev/disk/by-uuid/%s", v->spec+5);
    if (!realpath(by_uuid, resolved) || strlen(resolved) >= sizeof v->path)
        return fail("cannot resolve %s", by_uuid);
    strcpy(v->path, resolved);
    return identify(v, offline);
}

static int check_identity(const struct volume *v)
{
    struct volume now = *v;
    if (zfs(v)) {
        if (dataset(&now, true)) return -1;
    } else if (identify(&now, true)) return -1;
    if (strcmp(now.uuid, v->uuid) || now.dev != v->dev ||
        now.seq != v->seq || now.bytes != v->bytes)
        return fail("volume identity changed");
    return 0;
}

static bool has_child(struct libmnt_table *table, const char *point)
{
    struct libmnt_iter *iter = mnt_new_iter(MNT_ITER_FORWARD);
    if (!iter) return true;
    struct libmnt_fs *fs;
    size_t n = strlen(point);
    int rc;
    while (!(rc = mnt_table_next_fs(table, iter, &fs))) {
        const char *s = mnt_fs_get_target(fs);
        if (!strncmp(s, point, n) && s[n] == '/') break;
    }
    mnt_free_iter(iter);
    return rc != 1;
}

int pin_devices(struct job *j)
{
    struct libmnt_table *table = mnt_new_table_from_file("/proc/self/mountinfo");
    if (!table) return fail("cannot read mount table");
    int rc = -1;
    struct libmnt_fs *root = mnt_table_find_target(table, "/", MNT_ITER_BACKWARD);
    struct libmnt_fs *src = mnt_table_find_target(table, j->point, MNT_ITER_BACKWARD);
    char path[PATH_MAX];
    if (!root || !src || has_child(table, j->point) ||
        (strcmp(mnt_fs_get_fstype(root), "ext4") && strcmp(mnt_fs_get_fstype(root), "xfs")) ||
        !realpath(mnt_fs_get_source(root), path) || strlen(path) >= SPEC ||
        strcmp(mnt_fs_get_root(root), "/") || strcmp(mnt_fs_get_root(src), "/") ||
        strcmp(mnt_fs_get_fstype(src), j->src.type)) goto done;
    strcpy(j->root.type, mnt_fs_get_fstype(root));
    strcpy(j->root.path, path);
    if (identify(&j->root, false) || j->root.dev != mnt_fs_get_devno(root) ||
        pin(&j->src, false)) goto done;
    if (zfs(&j->src)) {
        if (strcmp(mnt_fs_get_source(src), j->src.spec)) goto done;
    } else {
        struct stat st;
        if (stat(mnt_fs_get_source(src), &st) || st.st_rdev != j->src.dev ||
            j->src.dev == j->root.dev) goto done;
    }
    if (!j->inplace && (pin(&j->dst, true) ||
        j->dst.dev == j->root.dev || j->dst.dev == j->src.dev)) goto done;
    rc = 0;
done:
    mnt_free_table(table);
    if (rc) return fail("check data mount, partition identities, nested mounts and root layout");
    return 0;
}

static int offline(void)
{
    struct libmnt_table *t = mnt_new_table_from_file("/proc/self/mountinfo");
    struct libmnt_iter *it = mnt_new_iter(MNT_ITER_FORWARD);
    struct libmnt_fs *fs;
    int rc = -1;
    if (t && it && mnt_table_find_target(t, "/", MNT_ITER_FORWARD)) {
        while (!(rc = mnt_table_next_fs(t, it, &fs))) {
            if (major(mnt_fs_get_devno(fs)) ||
                (!mnt_fs_is_pseudofs(fs) && strcmp(mnt_fs_get_fstype(fs), "rootfs"))) {
                fprintf(stderr, "still mounted: %s\n", mnt_fs_get_target(fs));
                break;
            }
        }
    }
    if (t) mnt_free_table(t);
    if (it) mnt_free_iter(it);
    return rc == 1 ? 0 : fail("storage still mounted or mount state unknown");
}

static int check_fs(const struct volume *v)
{
    char *path = (char *)v->path;
    if (!strcmp(v->type, "xfs")) return run("xfs_repair", "-n", path);
    if (!strcmp(v->type, "ext4")) return run("e2fsck", "-fn", path);
    if (!strcmp(v->type, "btrfs")) return run("btrfs", "check", "--readonly", path);
    return 0;
}

static int attach(const struct volume *v, char *dir, bool ro)
{
    char *mode = ro ? "ro,nodev,nosuid,noexec" : "rw,nodev,nosuid,noexec";
    if (zfs(v))
        return run("mount", "-n", "-t", "zfs", "-o", mode, (char *)v->spec, dir);
    unsigned long flags = MS_NODEV | MS_NOSUID | MS_NOEXEC | (ro ? MS_RDONLY : 0);
    const char *opts = NULL;
    if (ro) {
        if (!strcmp(v->type, "ext4")) opts = "noload";
        if (!strcmp(v->type, "xfs")) opts = "norecovery";
        if (!strcmp(v->type, "btrfs")) opts = "nologreplay";
    }
    if (mount(v->path, dir, v->type, flags, opts))
        return fail("mount %s: %m", v->path);
    return 0;
}

static int detach(const char *dir)
{
    if (umount(dir)) return fail("unmount %s: %m", dir);
    return 0;
}

#define ROOT "/fsmorph-root"
#define SRC "/fsmorph-source"
#define DST "/fsmorph-destination"

static int root_table(const struct job *j, bool commit)
{
    if (check_identity(&j->root) || attach(&j->root, ROOT, !commit)) return -1;
    char buf[MAX_TABLE];
    struct stat st;
    int rc = -1;
    if (lstat(ROOT "/etc", &st) || !S_ISDIR(st.st_mode) ||
        lstat(ROOT "/etc/fstab", &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1 ||
        !lstat(ROOT "/etc/" BACKUP, &st) || errno != ENOENT ||
        read_table(ROOT "/etc/fstab", buf) || strcmp(buf, j->before))
        fail("fstab changed, unsafe, or backup exists");
    else
        rc = commit ? commit_table(ROOT "/etc", j) : 0;
    if (detach(ROOT)) return -1;
    return rc;
}

static bool simple_tree(const struct volume *v, char *dir)
{
    if (strcmp(v->type, "btrfs")) return true;
    char list[256];
    if (capture(list, "btrfs", "subvolume", "list", dir) || *list ||
        capture(list, "btrfs", "subvolume", "get-default", dir) ||
        strncmp(list, "ID 5 ", 5)) {
        fail("Btrfs must use the top-level volume without subvolumes");
        return false;
    }
    return true;
}

static int migrate(const struct job *j)
{
    if (check_fs(&j->dst) || attach(&j->src, SRC, true)) return -1;
    int rc = -1;
    if (simple_tree(&j->src, SRC) && !attach(&j->dst, DST, false)) {
        if (simple_tree(&j->dst, DST))
            rc = copy_tree(SRC "/", DST "/");
        if (detach(DST)) rc = -1;
    }
    if (detach(SRC)) rc = -1;
    return rc;
}

static int convert(const struct job *j)
{
    if (offline() || root_table(j, false) || check_identity(&j->src) ||
        (!j->inplace && check_identity(&j->dst)) || check_fs(&j->src))
        return -1;
    if (j->inplace) {
        struct volume converted = j->src;
        strcpy(converted.type, "btrfs");
        if (run("btrfs-convert", "--uuid", "copy", "-L", (char *)j->src.path) ||
            check_identity(&converted) || check_fs(&converted))
            return fail("in-place conversion failed. Inspect the partition before mounting");
    } else if (migrate(j))
        return -1;
    if (offline() || root_table(j, true))
        return fail("conversion finished but fstab needs manual inspection");
    puts("fsmorph: conversion verified and fstab updated");
    return 0;
}

int execute(const struct job *j)
{
    if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL))
        return fail("cannot isolate shutdown worker: %m");
    const char *dirs[] = {ROOT, SRC, DST};
    size_t n = 0;
    int rc = -1;
    for (; n < sizeof dirs / sizeof dirs[0]; n++) {
        if (mkdir(dirs[n], 0700)) {
            fail("cannot create private mount points: %m");
            goto cleanup;
        }
    }
    rc = convert(j);
cleanup:
    while (n)
        if (rmdir(dirs[--n])) rc = fail("mount point cleanup failed: %m");
    return rc;
}
