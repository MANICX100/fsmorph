#include "fsmorph.h"

#include <blkid/blkid.h>
#include <dirent.h>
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
#include <sys/statvfs.h>
#include <sys/sysinfo.h>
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

int built(const char *path, const char *type, uint64_t cluster, char spec[SPEC])
{
    blkid_probe p = blkid_new_probe_from_filename(path);
    const char *uuid;
    bool ok = p && !blkid_probe_set_superblocks_flags(p, BLKID_SUBLKS_DEFAULT | BLKID_SUBLKS_VERSION) &&
              !blkid_probe_enable_partitions(p, 1) && !blkid_do_safeprobe(p) &&
              signature(p, type, &uuid) &&
              (!cluster || allocation_unit(blkid_probe_get_fd(p), type) == cluster);
    if (ok) snprintf(spec, SPEC, "UUID=%s", uuid);
    if (p) blkid_free_probe(p);
    return ok ? 0 : fail("new filesystem, UUID or cluster size does not match the request");
}

int staged_identity(struct job *j, const char *path)
{
    char spec[SPEC], point[SPEC];
    if (built(path, j->dst.type, j->cluster, spec)) return -1;
    strcpy(point, j->point);
    return prepare_same(j, point, j->dst.type, spec);
}

static int sysfs_number(int dir, const char *name, uint64_t *value)
{
    char text[32];
    int fd = openat(dir, name, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, text, sizeof text - 1);
    close(fd);
    if (n <= 0) return -1;
    text[n] = 0;
    char *end;
    errno = 0;
    *value = strtoull(text, &end, 10);
    return errno || end == text || (*end && *end != '\n') ? -1 : 0;
}

// Count partitions of a disk. Tiny ones, such as an extended MBR stub or the
// ZFS reserved area, count in all but are never offered as a target.
static int partitions(dev_t disk, int *all, char path[SPEC], char list[1024])
{
    char sys[64];
    snprintf(sys, sizeof sys, "/sys/dev/block/%u:%u", major(disk), minor(disk));
    DIR *dir = opendir(sys);
    if (!dir) return -1;
    int usable = 0;
    size_t used = 0;
    struct dirent *e;
    *all = 0;
    *list = 0;
    while ((errno = 0, e = readdir(dir))) {
        if (*e->d_name == '.') continue;
        int fd = openat(dirfd(dir), e->d_name, O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        uint64_t size;
        if (fd < 0) continue;
        if (!faccessat(fd, "partition", F_OK, 0)) {
            ++*all;
            if (sysfs_number(fd, "size", &size) || size > 16384) {
                usable++;
                snprintf(path, SPEC, "/dev/%.200s", e->d_name);
                if (used < 1024) used += snprintf(list+used, 1024-used, " %s", path);
            }
        }
        close(fd);
    }
    bool ok = !errno;
    closedir(dir);
    return ok ? usable : -1;
}

// The kernel confines writes to the extent it holds for this device. Make
// sure no sibling shares any of that extent. An extended MBR partition is
// exposed as a tiny stub, so ordinary logical partitions never overlap it.
static int placement(struct volume *v)
{
    char link[64], node[PATH_MAX], name[PATH_MAX+16];
    snprintf(link, sizeof link, "/sys/dev/block/%u:%u", major(v->dev), minor(v->dev));
    if (!realpath(link, node)) return fail("cannot inspect partition layout: %m");
    snprintf(name, sizeof name, "%s/partition", node);
    v->scheme[0] = 0;
    if (access(name, F_OK)) {
        // A filesystem directly on a disk owns all of it.
        char path[SPEC], list[1024];
        int all;
        snprintf(name, sizeof name, "%s/device", node);
        if (access(name, F_OK)) return fail("mapped and pseudo devices are unsupported");
        if (partitions(v->dev, &all, path, list) || all)
            return fail("disk has partitions. Select one of them instead");
        strcpy(v->scheme, "none");
        v->start = 0;
        return 0;
    }
    char *self = strrchr(node, '/');
    *self++ = 0;
    DIR *disk = opendir(node);
    if (!disk) return fail("cannot inspect partition layout: %m");
    uint64_t number, size, other, length;
    int fd = openat(dirfd(disk), self, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    bool ok = fd >= 0 && !sysfs_number(fd, "partition", &number) &&
              !sysfs_number(fd, "start", &v->start) && !sysfs_number(fd, "size", &size) &&
              size == v->bytes / 512;
    if (fd >= 0) close(fd);
    while (ok) {
        errno = 0;
        struct dirent *e = readdir(disk);
        if (!e) {
            ok = !errno;
            break;
        }
        if (*e->d_name == '.' || !strcmp(e->d_name, self)) continue;
        fd = openat(dirfd(disk), e->d_name, O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) {
            ok = errno == ENOTDIR || errno == ELOOP;
            continue;
        }
        if (!faccessat(fd, "partition", F_OK, 0))
            ok = !sysfs_number(fd, "start", &other) && !sysfs_number(fd, "size", &length) &&
                 (other >= v->start + size || v->start >= other + length);
        close(fd);
    }
    closedir(disk);
    return ok ? 0 : fail("partition overlaps another or its layout is unreadable");
}

// These hold boot code or recovery images even when they contain an ordinary
// filesystem mounted at a data path.
static bool protected_type(const struct volume *v)
{
    static const char *const types[] = {
        "c12a7328-f81f-11d2-ba4b-00a0c93ec93b", "0xef", // EFI system
        "bc13c2ff-59e6-4262-a352-b275fd6f7172", "0xea", // extended boot loader
        "21686148-6449-6e6f-744e-656564454649",         // BIOS boot
        "e3c9e316-0b5c-4db8-817d-f92df00215ae",         // Microsoft reserved
        "de94bba4-06d1-4d40-a16a-bfd50179d6ac", "0x27", // Windows recovery
        NULL
    };
    for (int i = 0; types[i]; i++)
        if (!strcasecmp(v->ptype, types[i])) {
            fail("%s is a boot or recovery partition and will not be changed", v->path);
            return true;
        }
    return false;
}

static int probe(struct volume *v, int fd)
{
    int rc = -1;
    blkid_probe p = blkid_new_probe();
    struct stat st;
    const char *uuid, *type, *partid, *scheme, *ptype, *offset;
    if (!p || fstat(fd, &st) || !S_ISBLK(st.st_mode)) goto done;
    v->dev = st.st_rdev;
    if (ioctl(fd, BLKGETDISKSEQ, &v->seq) || ioctl(fd, BLKGETSIZE64, &v->bytes) ||
        placement(v) || ioctl(fd, BLKSSZGET, &v->sector) ||
        blkid_probe_set_device(p, fd, 0, 0) || blkid_probe_enable_partitions(p, 1) ||
        blkid_probe_set_superblocks_flags(p, BLKID_SUBLKS_DEFAULT | BLKID_SUBLKS_VERSION) ||
        blkid_probe_set_partitions_flags(p, BLKID_PARTS_ENTRY_DETAILS) || blkid_do_safeprobe(p) ||
        blkid_probe_has_value(p, "PTTYPE") ||
        blkid_probe_lookup_value(p, "TYPE", &type, NULL) ||
        blkid_probe_lookup_value(p, "UUID", &uuid, NULL)) goto done;
    scheme = ptype = "none";
    // Read from the table on disk. A mismatch means the kernel still uses
    // an older table and this node may cover a different partition.
    if (strcmp(v->scheme, "none") &&
        (blkid_probe_lookup_value(p, "PART_ENTRY_OFFSET", &offset, NULL) ||
        strtoull(offset, NULL, 10) != v->start ||
        blkid_probe_lookup_value(p, "PART_ENTRY_SCHEME", &scheme, NULL) ||
        blkid_probe_lookup_value(p, "PART_ENTRY_TYPE", &ptype, NULL) ||
        strlen(scheme) >= sizeof v->scheme || strlen(ptype) >= sizeof v->ptype)) goto done;
    strcpy(v->scheme, scheme);
    strcpy(v->ptype, ptype);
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
        (!strncmp(v->spec, "UUID=", 5) && strcasecmp(v->spec + 5, uuid))) goto done;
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
    if (!strcmp(type, "f2fs")) {
        // The first entry of the superblock's device list is empty unless the
        // filesystem spans several devices.
        char member;
        if (pread(fd, &member, 1, 1024+2201) != 1 || member) goto done;
    }
    strcpy(v->uuid, uuid);
    rc = 0;
done:
    if (p) blkid_free_probe(p);
    if (rc) return fail("%s must be an unambiguous, matching, single-device filesystem", v->path);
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
    return a->dev == b->dev && a->seq == b->seq && a->bytes == b->bytes && a->start == b->start &&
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
        capture(devices, "zpool", "list", "-H", "-v", "-P", "-L", pool))
        return fail("ZFS rewrite requires one unencrypted dataset and no snapshots or other volumes");
    char *line = strchr(devices, '\n');
    char *end = line ? strchr(line + 1, '\n') : NULL, *state;
    if (!end || end[1] || strncmp(line, "\n\t/dev/", 7) ||
        !(state = strstr(line, "\tONLINE")) || !strchr("\t\n", state[7]) ||
        sscanf(line+2, "%255s", path) != 1)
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

static bool realpath_spec(const char *name, char path[SPEC])
{
    char resolved[PATH_MAX];
    if (!realpath(name, resolved) || strlen(resolved) >= SPEC) return false;
    strcpy(path, resolved);
    return true;
}

static int resolve(const char *spec, char path[SPEC])
{
    char *dev = blkid_evaluate_spec(spec, NULL);
    bool ok = dev && realpath_spec(dev, path);
    free(dev);
    return ok ? 0 : fail("cannot resolve %s", spec);
}

static int pin(struct volume *v, bool offline)
{
    if (zfs(v)) return dataset(v, offline);
    // Decode fstab escapes here only. The decoder stops at a literal space, so
    // it would truncate a label given on the command line.
    char *plain = mnt_unmangle(v->spec);
    int rc = plain ? resolve(plain, v->path) : -1;
    free(plain);
    if (rc) return -1;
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

// Different names can refer to one partition. A leftover record would mount it
// with the wrong type after conversion.
static bool aliased(const struct job *j)
{
    struct libmnt_table *table = mnt_new_table();
    struct libmnt_iter *iter = mnt_new_iter(MNT_ITER_FORWARD);
    FILE *f = fmemopen((char *)j->before, strlen(j->before), "r");
    struct libmnt_fs *fs;
    int rc = -1;
    if (table && iter && f && !mnt_table_parse_stream(table, f, "fstab"))
        while (!(rc = mnt_table_next_fs(table, iter, &fs))) {
            const char *source = mnt_fs_get_source(fs), *target = mnt_fs_get_target(fs);
            if (!source || (target && !strcmp(target, j->point))) continue;
            if (!strcmp(source, j->src.spec)) break;
            char *dev = blkid_evaluate_spec(source, NULL);
            struct stat st;
            bool same = dev && !stat(dev, &st) && S_ISBLK(st.st_mode) &&
                        (st.st_rdev == j->src.dev || st.st_rdev == j->dst.dev);
            free(dev);
            if (same) break;
        }
    if (f) fclose(f);
    if (iter) mnt_free_iter(iter);
    if (table) mnt_free_table(table);
    if (rc == 1) return false;
    fail("another fstab entry uses the selected partition or fstab is unreadable");
    return true;
}

// btrfs-convert only accepts 4 KiB blocks. Small ext filesystems often use 1 KiB.
static int direct_or_rewrite(struct job *j)
{
    uint32_t shift;
    int fd = open(j->src.path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return fail("cannot open %s: %m", j->src.path);
    ssize_t n = pread(fd, &shift, sizeof shift, 1024+24);
    close(fd);
    if (n != sizeof shift) return fail("cannot read ext block size");
    if (le32toh(shift) == 2) return 0;
    char point[SPEC], spec[SPEC], id[37];
    uuid_t uuid;
    uuid_generate_random(uuid);
    uuid_unparse_lower(uuid, id);
    snprintf(spec, sizeof spec, "UUID=%s", id);
    strcpy(point, j->point);
    puts("Direct conversion needs 4 KiB blocks. Using a full rewrite instead.");
    return prepare_same(j, point, "btrfs", spec);
}

// The system partition cannot hold its own staging image, so that needs memory
// or a separate workspace, pinned in place of the usual root volume.
static int pin_system(struct job *j)
{
    struct libmnt_table *table = mnt_new_table_from_file("/proc/self/mountinfo");
    struct libmnt_fs *root = table ? mnt_table_find_target(table, "/", MNT_ITER_BACKWARD) : NULL;
    struct statvfs used, space;
    struct sysinfo info;
    struct stat st;
    int rc = -1;
    if (!root || strcmp(mnt_fs_get_root(root), "/") ||
        !matches(j->src.type, mnt_fs_get_fstype(root)) || pin(&j->src, false) ||
        (zfs(&j->src) ? strcmp(mnt_fs_get_source(root), j->src.spec) ||
                        pool_partition(&j->src, j->src.path) || identify(&j->src, false) :
                        stat(mnt_fs_get_source(root), &st) || st.st_rdev != j->src.dev)) {
        fail("root must be a plain filesystem on one partition, without subvolumes or overlays");
        goto done;
    }
    if (protected_type(&j->src) || aliased(j) || !simple_tree(&j->src, "/") ||
        statvfs("/", &used) || sysinfo(&info) || boot_ready(j)) goto done;
    uint64_t need = (used.f_blocks - used.f_bfree) * (uint64_t)used.f_frsize;
    if (*j->root.spec) {
        struct libmnt_fs *fs = mnt_table_find_target(table, j->root.spec, MNT_ITER_BACKWARD);
        if (!fs || (strcmp(mnt_fs_get_fstype(fs), "ext4") && strcmp(mnt_fs_get_fstype(fs), "xfs")) ||
            strcmp(mnt_fs_get_root(fs), "/") || !realpath_spec(mnt_fs_get_source(fs), j->root.path)) {
            fail("the workspace must be the mount point of an ext4 or XFS partition");
            goto done;
        }
        strcpy(j->root.type, mnt_fs_get_fstype(fs));
        if (identify(&j->root, false) || j->root.dev != mnt_fs_get_devno(fs) ||
            j->root.dev == j->src.dev || statvfs(j->root.spec, &space)) goto done;
        if ((uint64_t)space.f_bavail * space.f_frsize < need + need/8 + 256*1024*1024) {
            fail("the workspace is too small for a copy of root");
            goto done;
        }
    } else if ((uint64_t)info.totalram * info.mem_unit / 2 < need + need/8 + UINT64_C(768)*1024*1024) {
        fail("root is too large to stage in memory. Choose another partition with --workspace MOUNT");
        goto done;
    }
    rc = 0;
done:
    if (table) mnt_free_table(table);
    return rc ? fail("the system partition was not scheduled") : 0;
}

int pin_devices(struct job *j)
{
    if (j->sysroot) return pin_system(j);
    struct libmnt_table *table = mnt_new_table_from_file("/proc/self/mountinfo");
    if (!table) return fail("cannot read mount table");
    int rc = -1;
    struct libmnt_fs *root = mnt_table_find_target(table, "/", MNT_ITER_BACKWARD);
    struct libmnt_fs *src = mnt_table_find_target(table, j->point, MNT_ITER_BACKWARD);
    if (!root || !src || has_child(table, j->point) ||
        !system_type(mnt_fs_get_fstype(root)) || strlen(mnt_fs_get_source(root)) >= SPEC ||
        strcmp(mnt_fs_get_root(root), "/") || strcmp(mnt_fs_get_root(src), "/") ||
        !matches(j->src.type, mnt_fs_get_fstype(src))) goto done;
    strcpy(j->root.type, mnt_fs_get_fstype(root));
    if (zfs(&j->root)) {
        strcpy(j->root.spec, mnt_fs_get_source(root));
        if (dataset(&j->root, false) || pool_partition(&j->root, j->root.path) ||
            identify(&j->root, false)) goto done;
    } else {
        struct stat st;
        if (!realpath_spec(mnt_fs_get_source(root), j->root.path) || identify(&j->root, false) ||
            stat("/", &st) || (strcmp(j->root.type, "btrfs") && st.st_dev != j->root.dev)) goto done;
    }
    if (pin(&j->src, false)) goto done;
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
    if (protected_type(&j->src) || protected_type(&j->dst) || aliased(j) ||
        (j->inplace == DIRECT && direct_or_rewrite(j))) goto done;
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
    if (is_ext(v->type)) return run("e2fsck", "-fn", path);
    if (!strcmp(v->type, "f2fs")) return run("fsck.f2fs", "--dry-run", path);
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
        if (!strcmp(v->type, "ext4") || !strcmp(v->type, "ext3")) opts = "noload";
        if (!strcmp(v->type, "xfs")) opts = "norecovery";
        if (!strcmp(v->type, "btrfs")) opts = "rescue=nologreplay";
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
    // A rewritten system partition already contains its new fstab.
    if (j->unlisted || j->sysroot) return 0;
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
    puts(j->unlisted ? "fsmorph: conversion verified" :
                       "fsmorph: conversion verified and fstab updated");
    return 0;
}

// The kernel cannot request drivers by itself once the shutdown image is root.
// Load them first. A driver that is really missing fails at its first use.
static void load_drivers(const struct job *j)
{
    const struct volume *vols[] = {&j->root, &j->src, &j->dst};
    char *args[12] = {"modprobe", "-q", "-a"};
    int n = 3;
    bool names = false;
    if (j->inplace == REWRITE) args[n++] = "loop";
    for (int i = 0; i < 3; i++) {
        const char *type = vols[i]->type;
        if (*type && strcmp(type, "zfs")) args[n++] = (char *)mount_type(type);
        names |= supports_cluster_size(type);
    }
    if (names) {
        args[n++] = "nls_cp437";
        args[n++] = "nls_iso8859-1";
        args[n++] = "nls_ascii";
        args[n++] = "nls_utf8";
    }
    command(NULL, 0, args);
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
    load_drivers(j);
    rc = convert(j);
cleanup:
    while (n)
        if (rmdir(dirs[--n])) rc = fail("mount point cleanup failed: %m");
    return rc;
}

int system_device(char device[SPEC], char type[SPEC])
{
    struct libmnt_table *table = mnt_new_table_from_file("/proc/self/mountinfo");
    struct libmnt_fs *root = table ? mnt_table_find_target(table, "/", MNT_ITER_BACKWARD) : NULL;
    struct volume v = {0};
    int rc = -1;
    if (root && strlen(mnt_fs_get_source(root)) < SPEC && strlen(mnt_fs_get_fstype(root)) < sizeof v.type) {
        strcpy(type, mnt_fs_get_fstype(root));
        strcpy(v.type, type);
        strcpy(v.spec, mnt_fs_get_source(root));
        rc = zfs(&v) ? pool_partition(&v, device) : realpath_spec(v.spec, device) ? 0 : -1;
    }
    if (table) mnt_free_table(table);
    return rc ? fail("cannot find the system partition") : 0;
}

// Turn a partition or disk into something to convert (0) or format (1).
int select_target(const char *name, char path[SPEC])
{
    struct stat st;
    char part[64], only[SPEC], list[1024];
    if ((strncmp(name, "/dev/", 5) && !strchr(name, '=')) || resolve(name, path) ||
        stat(path, &st) || !S_ISBLK(st.st_mode))
        return fail("expected a partition, disk or tag");
    snprintf(part, sizeof part, "/sys/dev/block/%u:%u/partition",
             major(st.st_rdev), minor(st.st_rdev));
    if (!access(part, F_OK)) return 0;
    int all, usable = partitions(st.st_rdev, &all, only, list);
    if (usable == 1) {
        printf("%s has one usable partition. Selecting %s.\n", path, only);
        strcpy(path, only);
        return 0;
    }
    if (usable > 1) return fail("%s has several partitions. Choose one:%s", path, list);
    blkid_probe p = blkid_new_probe_from_filename(path);
    const char *type;
    if (!p) return fail("cannot read %s: %m", path);
    // Only a disk without a known filesystem can be formatted. Everything else
    // goes through conversion, which preserves the files.
    bool convert = !blkid_do_safeprobe(p) && !blkid_probe_lookup_value(p, "TYPE", &type, NULL) &&
                   (is_fat(type) || format_name(type) || !strcmp(type, "zfs_member"));
    blkid_free_probe(p);
    return !convert;
}

// Accept only an unused physical or virtual disk with no partitions and no
// recognized contents. An empty partition table is cleared when requested.
int blank_disk(struct volume *v, const char *name, bool clear)
{
    struct stat st;
    char link[80], only[SPEC], list[1024];
    int all;
    if (!realpath_spec(name, v->path)) return fail("cannot resolve %s", name);
    // The exclusive claim fails for mounts, swap, RAID, LVM and other holders,
    // including those on a partition of this disk.
    int fd = open(v->path, O_RDWR | O_EXCL | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return fail("%s has no filesystem to convert and is in use or not writable: %m", v->path);
    int rc = -1;
    uint64_t seq;
    blkid_probe p = blkid_new_probe();
    if (!p || fstat(fd, &st) || !S_ISBLK(st.st_mode)) goto done;
    snprintf(link, sizeof link, "/sys/dev/block/%u:%u/device", major(st.st_rdev), minor(st.st_rdev));
    if (access(link, F_OK)) {
        fail("mapped and pseudo devices are unsupported");
        goto done;
    }
    if (ioctl(fd, BLKGETDISKSEQ, &seq) || ioctl(fd, BLKGETSIZE64, &v->bytes) ||
        ioctl(fd, BLKSSZGET, &v->sector) || v->bytes < 4*1024*1024 ||
        (v->dev && (v->dev != st.st_rdev || v->seq != seq))) goto done;
    v->dev = st.st_rdev;
    v->seq = seq;
    if (partitions(st.st_rdev, &all, only, list) || all) {
        fail("disk has partitions. Select one of them instead");
        goto done;
    }
    if (blkid_probe_set_device(p, fd, 0, 0) || blkid_probe_enable_partitions(p, 1))
        goto done;
    int found = blkid_do_safeprobe(p);
    if (found == 1) {
        rc = 0;
        goto done;
    }
    // Reading the partition list discards the probed values, so check them first.
    bool table = !found && !blkid_probe_has_value(p, "TYPE") && blkid_probe_has_value(p, "PTTYPE");
    blkid_partlist parts = table ? blkid_probe_get_partitions(p) : NULL;
    if (!parts || blkid_partlist_numof_partitions(parts)) {
        fail("disk already contains a filesystem, partitions or other recognized data");
        goto done;
    }
    rc = 0;
    if (clear) {
        // Clear both copies of the empty table. Builders refuse to replace it.
        static char zero[1024*1024];
        if (pwrite(fd, zero, sizeof zero, 0) != sizeof zero ||
            pwrite(fd, zero, sizeof zero, v->bytes - sizeof zero) != sizeof zero ||
            fsync(fd)) rc = -1;
    }
done:
    if (p) blkid_free_probe(p);
    if (close(fd)) rc = -1;
    return rc ? fail("%s was not formatted", v->path) : 0;
}

// Removable media are often mounted without an fstab entry. Plan them from an
// equivalent private record. The real file is then never read or changed again.
static int unlisted(struct job *j, const char *source, const char *point, const char *type,
                    dev_t dev)
{
    struct libmnt_table *t = mnt_new_table();
    FILE *f = fmemopen(j->before, strlen(j->before), "r");
    bool parsed = t && f && !mnt_table_parse_stream(t, f, "fstab");
    bool listed = parsed && mnt_table_find_target(t, point, MNT_ITER_FORWARD);
    if (f) fclose(f);
    if (t) mnt_free_table(t);
    if (!parsed) return fail("cannot read fstab");
    if (listed) return 0;
    if (strlen(source) >= SPEC || strlen(point) >= SPEC) return fail("mount name too long");
    j->unlisted = 1;
    j->src.dev = dev;
    strcpy(j->src.spec, source);
    strcpy(j->point, point);
    if (aliased(j)) return -1;
    char *mangled = mnt_mangle(point);
    if (!mangled) return -1;
    snprintf(j->before, MAX_TABLE, "%s %s %s defaults 0 0\n", source, mangled, type);
    free(mangled);
    return 0;
}

// Match the requested device to exactly one live filesystem, then cross-check
// its fstab record and the pinned identity. A ZFS mount names a dataset.
int device_plan(struct job *j, const char *type, const char *name)
{
    struct stat st;
    char path[SPEC];
    if (!realpath_spec(name, path) || stat(path, &st) || !S_ISBLK(st.st_mode))
        return fail("expected a block device");
    char part[128];
    snprintf(part, sizeof part, "/sys/dev/block/%u:%u/partition", major(st.st_rdev), minor(st.st_rdev));
    bool whole = access(part, F_OK);
    blkid_probe p = blkid_new_probe_from_filename(path);
    struct libmnt_table *t = mnt_new_table_from_file("/proc/self/mountinfo");
    struct libmnt_iter *it = mnt_new_iter(MNT_ITER_FORWARD);
    const char *detected, *uuid, *pool = NULL, *point = NULL, *partid = NULL, *source = NULL;
    char target[SPEC], tag[SPEC];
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
        if (point) {
            fail("%s is mounted in several places. Leave one mount and retry", path);
            goto done;
        }
        point = mnt_fs_get_target(fs);
        source = src;
    }
    if (next == 1 && !point) {
        fail("%s contains %s. Mount it first so its files can be converted", path, detected);
        goto done;
    }
    if (!strcmp(type, "zfs") && !whole) {
        // Boot import finds the pool through this link. Cloned disks can share
        // an identifier, so it must lead back to the selected partition.
        struct stat linked;
        char by_id[96];
        if (blkid_probe_lookup_value(p, "PART_ENTRY_UUID", &partid, NULL) ||
            !valid_partuuid(partid) ||
            snprintf(by_id, sizeof by_id, "/dev/disk/by-partuuid/%s", partid) >= (int)sizeof by_id ||
            stat(by_id, &linked) || linked.st_rdev != st.st_rdev) {
            fail("creating ZFS requires a unique partition UUID or MBR disk signature");
            goto done;
        }
        snprintf(target, sizeof target, POOL_PREFIX "%.36s/data", partid);
    }
    if (!pool) {
        if (blkid_probe_lookup_value(p, "UUID", &uuid, NULL) ||
            snprintf(tag, sizeof tag, "UUID=%s", uuid) >= (int)sizeof tag) goto done;
        source = tag;
    }
    j->sysroot = next == 1 && !strcmp(point, "/");
    if (*j->root.spec && !j->sysroot) {
        fail("--workspace only applies to the system partition");
        goto done;
    }
    if (j->sysroot && (!system_type(type) || !system_type(detected))) {
        fail("%s cannot hold a Linux system. Use ext2, ext3, ext4, XFS, Btrfs, F2FS or ZFS", type);
        goto done;
    }
    if (j->sysroot && pool) {
        char old[37];
        if (saved_uuid(old)) goto done;
        snprintf(tag, sizeof tag, "UUID=%s", old);
    }
    if (next != 1 || read_table("/etc/fstab", j->before) ||
        unlisted(j, source, point, detected, st.st_rdev) ||
        (j->sysroot && j->unlisted) ||
        prepare_same(j, point, type, partid ? target : j->sysroot ? tag : NULL) ||
        !matches(j->src.type, detected) ||
        pin_devices(j) || j->src.dev != st.st_rdev ||
        (partid && strcmp(partid, j->src.partuuid))) goto done;
    rc = 0;
done:
    if (t) mnt_free_table(t);
    if (it) mnt_free_iter(it);
    if (p) blkid_free_probe(p);
    if (rc) return fail("need one matching mounted data filesystem");
    return 0;
}
