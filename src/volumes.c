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
#include <uuid/uuid.h>

static bool zfs(const struct volume *v)
{
    return !strcmp(v->type, "zfs");
}

static bool matches(const char *expected, const char *detected)
{
    return !strcmp(mount_type(expected), mount_type(detected)) ||
           (!strcmp(expected, "ntfs") && !strcmp(detected, "fuseblk"));
}

static bool signature(blkid_probe p, const char *expected, const char **uuid)
{
    const char *type, *version;
    if (blkid_probe_has_value(p, "PTTYPE") ||
        blkid_probe_lookup_value(p, "TYPE", &type, NULL) || !matches(expected, type) ||
        blkid_probe_lookup_value(p, "UUID", uuid, NULL) || !valid_id(expected, *uuid))
        return false;
    return !is_fat(expected) || !strcmp(expected, "vfat") ||
           (!blkid_probe_lookup_value(p, "VERSION", &version, NULL) && !strcasecmp(version, expected));
}

// Read the on-disk allocation unit. Older libblkid versions don't expose
// FSBLOCKSIZE, and for exFAT it can describe sectors instead of clusters.
static uint64_t allocation_unit(int fd, const char *type)
{
    unsigned char boot[1536];
    if (pread(fd, boot, sizeof boot, 0) != sizeof boot) return 0;
    if (!strcmp(type, "exfat")) {
        unsigned shift = boot[108] + boot[109];
        return shift < 64 ? UINT64_C(1) << shift : 0;
    }
    if (!strcmp(type, "apfs") || !strcmp(type, "hfsplus")) {
        uint32_t n;
        bool apfs = !strcmp(type, "apfs");
        memcpy(&n, boot + (apfs ? 36 : 1024+40), sizeof n);
        return apfs ? le32toh(n) : be32toh(n);
    }
    uint64_t sector = boot[11] + 256u * boot[12];
    if (!strcmp(type, "ntfs") && boot[13] > 128) {
        unsigned shift = 256 - boot[13];
        return shift < 32 ? sector << shift : 0;
    }
    return sector * boot[13];
}

int staged_identity(struct job *j, const char *path)
{
    blkid_probe p = blkid_new_probe_from_filename(path);
    const char *uuid;
    char spec[SPEC], point[SPEC];
    bool ok = p && !blkid_probe_set_superblocks_flags(p, BLKID_SUBLKS_DEFAULT | BLKID_SUBLKS_VERSION) &&
              !blkid_probe_enable_partitions(p, 1) && !blkid_do_safeprobe(p) &&
              signature(p, j->dst.type, &uuid) &&
              (!j->cluster || allocation_unit(blkid_probe_get_fd(p), j->dst.type) == j->cluster);
    if (ok) snprintf(spec, sizeof spec, "UUID=%s", uuid);
    if (p) blkid_free_probe(p);
    if (!ok) return fail("staged filesystem, UUID or cluster size does not match the request");
    strcpy(point, j->point);
    return prepare_same(j, point, j->dst.type, spec);
}

static int probe(struct volume *v, int fd)
{
    int rc = -1;
    blkid_probe p = blkid_new_probe();
    struct stat st;
    const char *uuid, *type, *partid;
    if (!p || fstat(fd, &st) || !S_ISBLK(st.st_mode)) goto done;
    v->dev = st.st_rdev;
    char part[128];
    snprintf(part, sizeof part, "/sys/dev/block/%u:%u/partition", major(v->dev), minor(v->dev));
    if (access(part, F_OK) || ioctl(fd, BLKGETDISKSEQ, &v->seq) ||
        ioctl(fd, BLKGETSIZE64, &v->bytes) || ioctl(fd, BLKSSZGET, &v->sector) ||
        blkid_probe_set_device(p, fd, 0, 0) || blkid_probe_enable_partitions(p, 1) ||
        blkid_probe_set_superblocks_flags(p, BLKID_SUBLKS_DEFAULT | BLKID_SUBLKS_VERSION) ||
        blkid_probe_set_partitions_flags(p, BLKID_PARTS_ENTRY_DETAILS) || blkid_do_safeprobe(p) ||
        blkid_probe_has_value(p, "PTTYPE") ||
        blkid_probe_lookup_value(p, "TYPE", &type, NULL) ||
        blkid_probe_lookup_value(p, "UUID", &uuid, NULL)) goto done;
    v->partuuid[0] = 0;
    if (!blkid_probe_lookup_value(p, "PART_ENTRY_UUID", &partid, NULL)) {
        if (strlen(partid) >= sizeof v->partuuid) goto done;
        strcpy(v->partuuid, partid);
    }
    if (zfs(v)) {
        const char *label;
        if (strcmp(type, "zfs_member") || strlen(uuid) >= sizeof v->pool_id ||
            blkid_probe_lookup_value(p, "LABEL", &label, NULL) ||
            strlen(label) != strcspn(v->spec, "/") || strncmp(label, v->spec, strlen(label)))
            goto done;
        strcpy(v->pool_id, uuid);
        rc = 0;
        goto done;
    }
    if (!signature(p, v->type, &uuid) ||
        (*v->spec && strcasecmp(v->spec + 5, uuid))) goto done;
    if (!strcmp(v->type, "vfat")) {
        const char *version;
        if (blkid_probe_lookup_value(p, "VERSION", &version, NULL)) goto done;
        v->fat_bits = !strcmp(version, "FAT12") ? 12 : !strcmp(version, "FAT16") ? 16 :
                      !strcmp(version, "FAT32") ? 32 : 0;
        if (!v->fat_bits) goto done;
    }
    if (!strcmp(type, "btrfs")) {
        // num_devices in the primary on-disk Btrfs superblock.
        uint64_t devices;
        if (pread(fd, &devices, 8, 65536+136) != 8 || le64toh(devices) != 1) goto done;
    }
    strcpy(v->uuid, uuid);
    rc = 0;
done:
    if (p) blkid_free_probe(p);
    if (rc) return fail("%s must be an unambiguous, matching, single-device partition", v->path);
    return 0;
}

static int identify(struct volume *v, bool exclusive)
{
    int fd = open(v->path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | (exclusive ? O_EXCL : 0));
    if (fd < 0) return fail("cannot open %s: %m", v->path);
    int rc = probe(v, fd);
    close(fd);
    return rc;
}

static bool same_volume(const struct volume *a, const struct volume *b)
{
    return a->dev == b->dev && a->seq == b->seq && a->bytes == b->bytes &&
           a->sector == b->sector && a->fat_bits == b->fat_bits && !strcmp(a->partuuid, b->partuuid) &&
           !strcmp(a->uuid, b->uuid) && !strcmp(a->pool_id, b->pool_id);
}

// Probe the exclusive descriptor that will actually receive the image.
int open_source(const struct volume *v)
{
    struct volume now = *v;
    int fd = open(v->path, O_RDWR | O_EXCL | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return fail("cannot claim original partition: %m");
    if (probe(&now, fd) || !same_volume(v, &now)) {
        close(fd);
        return fail("partition changed before rewrite");
    }
    return fd;
}

int pool_partition(const struct volume *v, char *path)
{
    char pool[SPEC], devices[2048], names[1024], expected[2*SPEC+8];
    snprintf(pool, sizeof pool, "%.*s", (int)strcspn(v->spec, "/"), v->spec);
    snprintf(expected, sizeof expected, "%s\n%s\n", pool, v->spec);
    if (capture(names, "zfs", "list", "-H", "-r", "-t", "all", "-o", "name", pool) ||
        strcmp(names, expected) ||
        capture(names, "zfs", "get", "-Hp", "-o", "value", "mountpoint,encryption", pool) ||
        strcmp(names, "none\noff\n") ||
        capture(names, "zfs", "get", "-Hp", "-o", "value", "encryption", (char *)v->spec) ||
        strcmp(names, "off\n") ||
        capture(devices, "zpool", "list", "-H", "-v", "-P", "-L", "-o", "name", pool))
        return fail("ZFS rewrite requires one unencrypted dataset and no snapshots or other volumes");
    char *line = strchr(devices, '\n');
    char *end = line ? strchr(line + 1, '\n') : NULL;
    if (!end || end[1] || strncmp(line, "\n\t/dev/", 7) ||
        !strstr(line, "\tONLINE\n") || sscanf(line+2, "%255s", path) != 1)
        return fail("need exactly one online ZFS partition");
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

int check_identity(const struct volume *v)
{
    struct volume now = *v;
    if (zfs(v)) {
        if (dataset(&now, true)) return -1;
        if (*v->path && (pool_partition(v, now.path) || strcmp(v->path, now.path) ||
                         identify(&now, false))) return -1;
    } else if (identify(&now, true)) return -1;
    if (!same_volume(&now, v))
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
        !matches(j->src.type, mnt_fs_get_fstype(src))) goto done;
    strcpy(j->root.type, mnt_fs_get_fstype(root));
    strcpy(j->root.path, path);
    if (identify(&j->root, false) || j->root.dev != mnt_fs_get_devno(root) ||
        pin(&j->src, false)) goto done;
    if (j->src.fat_bits && is_fat(j->dst.type) && j->src.fat_bits == atoi(j->dst.type+3)) {
        fail("source and destination FAT variants must differ");
        goto done;
    }
    if (!strcmp(j->src.type, "apfs") &&
        (!mnt_fs_get_option(src, "snap", NULL, NULL) || !mnt_fs_get_option(src, "tier2", NULL, NULL)))
        goto done;
    if (zfs(&j->src)) {
        if (strcmp(mnt_fs_get_source(src), j->src.spec)) goto done;
        if (j->inplace == REWRITE && (pool_partition(&j->src, j->src.path) ||
            identify(&j->src, false) || j->src.dev == j->root.dev)) goto done;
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

int check_fs(const struct volume *v)
{
    char *path = (char *)v->path;
    if (!strcmp(v->type, "xfs")) return run("xfs_repair", "-n", path);
    if (!strcmp(v->type, "ext4")) return run("e2fsck", "-fn", path);
    if (!strcmp(v->type, "btrfs")) return run("btrfs", "check", "--readonly", path);
    if (is_fat(v->type)) return run("fsck.fat", "-n", path);
    if (!strcmp(v->type, "exfat")) return run("fsck.exfat", "-n", path);
    if (!strcmp(v->type, "ntfs")) return run("ntfsfix", "-n", path);
    if (!strcmp(v->type, "hfsplus")) return run("fsck.hfsplus", "-fn", path);
    if (!strcmp(v->type, "apfs")) {
        char volumes[512];
        if (capture(volumes, "apfs-label", path) || strncmp(volumes, "0\t", 2) ||
            strcspn(volumes, "\n")+1 != strlen(volumes))
            return fail("APFS needs a single volume at index zero");
        return run("apfsck", path);
    }
    return 0;
}

int attach(const struct volume *v, char *dir, bool ro)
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
    if (!ro && !strcmp(v->type, "apfs")) opts = "readwrite";
    if (mount(v->path, dir, mount_type(v->type), flags, opts))
        return fail("mount %s: %m", v->path);
    return 0;
}

int detach(const char *dir)
{
    if (umount(dir)) return fail("unmount %s: %m", dir);
    return 0;
}

int root_table(const struct job *j, bool commit)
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

bool simple_tree(const struct volume *v, char *dir)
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
            rc = copy_files(SRC "/", DST "/", j);
        if (detach(DST)) rc = -1;
    }
    if (detach(SRC)) rc = -1;
    return rc;
}

static int convert(struct job *j)
{
    if (offline() || root_table(j, false) || check_identity(&j->src) ||
        (!j->inplace && check_identity(&j->dst)) || check_fs(&j->src))
        return -1;
    if (j->inplace == REWRITE)
        return rewrite(j);
    if (j->inplace == DIRECT) {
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

int execute(struct job *j)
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

// Match the requested partition to exactly one live filesystem, then cross-check
// its fstab record and the pinned identity. A ZFS mount names a dataset.
int device_plan(struct job *j, const char *type, const char *path)
{
    struct stat st;
    if (strncmp(path, "/dev/", 5) || stat(path, &st) || !S_ISBLK(st.st_mode))
        return fail("expected a mounted data partition under /dev");
    char part[128];
    snprintf(part, sizeof part, "/sys/dev/block/%u:%u/partition", major(st.st_rdev), minor(st.st_rdev));
    if (access(part, F_OK)) return fail("whole disks and mapped devices are unsupported");
    blkid_probe p = blkid_new_probe_from_filename(path);
    struct libmnt_table *t = mnt_new_table_from_file("/proc/self/mountinfo");
    struct libmnt_iter *it = mnt_new_iter(MNT_ITER_FORWARD);
    const char *detected, *pool = NULL, *point = NULL, *partid = NULL;
    char target[SPEC];
    int rc = -1;
    if (!p || !t || !it || blkid_probe_enable_partitions(p, 1) ||
        blkid_probe_set_partitions_flags(p, BLKID_PARTS_ENTRY_DETAILS) ||
        blkid_do_safeprobe(p) ||
        blkid_probe_lookup_value(p, "TYPE", &detected, NULL)) goto done;
    if (!strcmp(detected, "zfs_member")) {
        if (blkid_probe_lookup_value(p, "LABEL", &pool, NULL)) goto done;
        detected = "zfs";
    }
    struct libmnt_fs *fs;
    int next;
    while (!(next = mnt_table_next_fs(t, it, &fs))) {
        const char *src = mnt_fs_get_source(fs);
        if (!src || !matches(detected, mnt_fs_get_fstype(fs))) continue;
        if (pool) {
            if (strcspn(src, "/") != strlen(pool) || strncmp(src, pool, strlen(pool))) continue;
        } else {
            struct stat live;
            if (stat(src, &live) || live.st_rdev != st.st_rdev) continue;
        }
        if (point) goto done;
        point = mnt_fs_get_target(fs);
    }
    if (!strcmp(type, "zfs")) {
        uuid_t id;
        if (blkid_probe_lookup_value(p, "PART_ENTRY_UUID", &partid, NULL) ||
            uuid_parse(partid, id) || uuid_is_null(id)) {
            fail("creating ZFS requires a GPT partition UUID for boot import");
            goto done;
        }
        snprintf(target, sizeof target, POOL_PREFIX "%.36s/data", partid);
    }
    if (next != 1 || !point || read_table("/etc/fstab", j->before) ||
        prepare_same(j, point, type, !strcmp(type, "zfs") ? target : NULL) ||
        !matches(j->src.type, detected) ||
        pin_devices(j) || j->src.dev != st.st_rdev ||
        (partid && strcmp(partid, j->src.partuuid))) goto done;
    rc = 0;
done:
    if (t) mnt_free_table(t);
    if (it) mnt_free_iter(it);
    if (p) blkid_free_probe(p);
    if (rc) return fail("need one matching mounted data partition and fstab entry");
    return 0;
}
