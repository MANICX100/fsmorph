#include "fsmorph.h"

#include <blkid/blkid.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/loop.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysinfo.h>
#include <unistd.h>

#define RAM "/fsmorph-ram"
#define IMAGE "/.fsmorph-recovery.img"
#define MIB (1024UL * 1024)

static void pool_name(const struct volume *v, char name[SPEC])
{
    snprintf(name, SPEC, "%.*s", (int)strcspn(v->spec, "/"), v->spec);
}

int import_pool(const char *name)
{
    if (geteuid() || strncmp(name, POOL_PREFIX, strlen(POOL_PREFIX)) ||
        !valid_partuuid(name + strlen(POOL_PREFIX)))
        return fail("invalid fsmorph pool");
    char pools[8192];
    if (capture(pools, "zpool", "list", "-H", "-o", "name")) return -1;
    char *p = pools;
    while (p)
        if (!strcmp(strsep(&p, "\n"), name)) return 0;
    char path[96];
    snprintf(path, sizeof path, "/dev/disk/by-partuuid/%.36s", name + strlen(POOL_PREFIX));
    // A pool on a whole disk has no partition named after it. Find its label.
    char label[SPEC], *disk = NULL;
    snprintf(label, sizeof label, "LABEL=%s", name);
    if (access(path, F_OK) && !(disk = blkid_evaluate_spec(label, NULL)))
        return fail("cannot find a device for pool %s", name);
    int rc = run("zpool", "import", "-N", "-d", disk ? disk : path, "-o", "cachefile=none",
                 (char *)name);
    free(disk);
    return rc;
}

// Refuse an anonymous ZFS root with files hidden outside the selected dataset.
static int pool_empty(const char *pool)
{
    if (run("mount", "-n", "-t", "zfs", "-o", "zfsutil,ro,nosuid,nodev,noexec",
            (char *)pool, DST)) return -1;
    bool empty = empty_directory(DST);
    if (detach(DST)) return -1;
    return empty ? 0 : fail("ZFS pool root contains other data");
}

// LOOP_CONFIGURE atomically binds a fresh, exclusive file to a free loop.
// Keep the descriptor open until every helper has exited and the pool is exported.
static int loop_open(int image, char path[SPEC], unsigned int sector)
{
    if (access("/dev/loop-control", F_OK) && run("modprobe", "loop")) return -1;
    int ctl = open("/dev/loop-control", O_RDWR | O_CLOEXEC);
    if (ctl < 0) return fail("loop driver unavailable: %m");
    int n = ioctl(ctl, LOOP_CTL_GET_FREE);
    close(ctl);
    if (n < 0) return fail("no free loop device: %m");
    snprintf(path, SPEC, "/dev/loop%d", n);
    int loop = open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    struct loop_config cfg = {.fd = image, .block_size = sector,
                              .info.lo_flags = LO_FLAGS_AUTOCLEAR};
    if (loop < 0 || ioctl(loop, LOOP_CONFIGURE, &cfg)) {
        if (loop >= 0) close(loop);
        return fail("cannot attach staging image: %m");
    }
    return loop;
}

int make_target(struct volume *v, char *pool, uint64_t cluster, bool boot)
{
    char *id = v->spec + 5;
    if (is_ext(v->type)) {
        char builder[16];
        snprintf(builder, sizeof builder, "mkfs.%s", v->type);
        return run(builder, "-q", "-U", id, v->path);
    }
    if (!strcmp(v->type, "f2fs"))
        return run("mkfs.f2fs", "-q", "-U", id, v->path);
    if (!strcmp(v->type, "btrfs"))
        return run("mkfs.btrfs", "-q", "-U", id, v->path);
    if (!strcmp(v->type, "xfs")) {
        char opt[64];
        snprintf(opt, sizeof opt, "uuid=%.36s", id);
        return run("mkfs.xfs", "-q", "-m", opt, v->path);
    }
    if (strcmp(v->type, "zfs")) return format_image(v, cluster);
    char name[SPEC];
    pool_name(v, name);
    // GRUB reads only pools limited to the features it knows.
    if (boot ? run("zpool", "create", "-m", "none", "-o", "cachefile=none", "-o",
                   "compatibility=grub2", "-o", "ashift=12", name, v->path) :
               run("zpool", "create", "-m", "none", "-o", "cachefile=none",
                   "-o", "ashift=12", name, v->path)) return -1;
    strcpy(pool, name);
    return run("zfs", "create", "-o", "mountpoint=legacy", "-o", "acltype=posix",
               "-o", "xattr=sa", v->spec);
}

static int build_image(struct job *j, int image)
{
    struct volume v = j->dst;
    v.sector = j->src.sector;
    v.bytes = j->src.bytes;
    char pool[SPEC] = "";
    if (ftruncate(image, j->src.bytes)) return fail("cannot size image: %m");
    int loop = loop_open(image, v.path, j->src.sector);
    if (loop < 0) return -1;
    int rc = -1;
    // The new root keeps its UUID, but mkfs.btrfs refuses one it can see on
    // another device. Hide the source node from it in this private namespace.
    bool hide = j->sysroot && !strcmp(v.type, "btrfs");
    if (hide && mount("/dev/null", j->src.path, NULL, MS_BIND, NULL)) {
        close(loop);
        return fail("cannot hide the source device: %m");
    }
    bool made = !make_target(&v, pool, j->cluster, j->sysroot);
    if (hide && detach(j->src.path)) made = false;
    if (made &&
        (!supports_cluster_size(v.type) || !staged_identity(j, v.path)) &&
        !attach(&v, DST, false)) {
        rc = copy_files(SRC "/", DST "/", j);
        if (!rc && j->sysroot) rc = commit_table(DST "/etc", j) || boot_entries(DST, j) ? -1 : 0;
        if (detach(DST)) rc = -1;
    }
    if (*pool && run("zpool", "export", pool)) rc = -1;
    // Probes such as udev can cache blocks through the device while the mounted
    // filesystem writes around that cache. Check through a new loop device,
    // which starts without any cached blocks.
    if (fsync(loop)) rc = -1;
    if (close(loop) || fsync(image)) rc = -1;
    if (rc) return rc;
    loop = loop_open(image, v.path, j->src.sector);
    if (loop < 0) return -1;
    if (check_fs(&v) || (supports_cluster_size(v.type) && staged_identity(j, v.path)) ||
        (j->grub && grub_reads(v.path, SRC, j))) rc = -1;
    if (close(loop) || fsync(image)) rc = -1;
    return rc;
}

// Write every byte, including holes, to prevent stale signatures or disclosure
// of old file contents. Verify again after flushing the partition.
int transfer_image(int image, int device, uint64_t bytes)
{
    struct stat st;
    if (!bytes || fstat(image, &st) || !S_ISREG(st.st_mode) ||
        (uint64_t)st.st_size != bytes) return fail("invalid staging image size");
    unsigned char *buf = malloc(2*MIB);
    if (!buf) return fail("cannot allocate transfer buffers");
    int rc = -1;
    const char *step = "";
    uint64_t pos = 0;
    for (int verify = 0; verify < 2; verify++) {
        for (pos = 0; pos < bytes;) {
            errno = 0;
            step = "reading the new image";
            ssize_t n = bytes-pos < MIB ? bytes-pos : MIB;
            if (pread(image, buf, n, pos) != n) goto done;
            step = verify ? "readback" : "writing";
            if (verify) {
                if (pread(device, buf+MIB, n, pos) != n || memcmp(buf, buf+MIB, n))
                    goto done;
            } else if (pwrite(device, buf, n, pos) != n) goto done;
            pos += n;
        }
        step = "flushing";
        if (!verify && (fsync(device) || fstat(device, &st) ||
            (S_ISBLK(st.st_mode) && ioctl(device, BLKFLSBUF)))) goto done;
    }
    rc = 0;
done:
    if (rc) fail("%s failed at byte %llu: %s", step, (unsigned long long)pos,
                 errno ? strerror(errno) : "short transfer or different data");
    free(buf);
    if (rc) return fail("partition write or readback failed. Recovery required");
    return 0;
}

static int verify_target(const struct job *j)
{
    struct volume v = j->dst;
    strcpy(v.path, j->src.path);
    v.dev = j->src.dev;
    v.seq = j->src.seq;
    v.bytes = j->src.bytes;
    v.sector = j->src.sector;
    v.start = j->src.start;
    strcpy(v.partuuid, j->src.partuuid);
    if (strcmp(v.type, "zfs")) {
        strcpy(v.uuid, v.spec+5);
        return check_identity(&v) || check_fs(&v) ? -1 : 0;
    }
    char pool[SPEC], path[SPEC];
    pool_name(&v, pool);
    if (run("zpool", "import", "-N", "-d", v.path, "-o", "cachefile=none", pool)) return -1;
    int rc = pool_partition(&v, path) || strcmp(path, v.path) ? -1 : 0;
    if (run("zpool", "export", pool)) rc = -1;
    return rc;
}

static int staging_space(const struct job *j, bool *ram, uint64_t *used)
{
    struct statvfs fs;
    struct sysinfo info;
    if (statvfs(SRC, &fs) || sysinfo(&info)) return fail("cannot estimate staging space");
    *used = (fs.f_blocks - fs.f_bfree) * (uint64_t)fs.f_frsize;
    uint64_t budget = (uint64_t)info.freeram * info.mem_unit / 2;
    // A chosen workspace also keeps a recovery copy if the overwrite is interrupted.
    *ram = !(j->sysroot && *j->root.type) && budget > 256*MIB && *used < budget - 256*MIB;
    if (*ram) {
        char opt[64];
        snprintf(opt, sizeof opt, "size=%llu,mode=0700", (unsigned long long)budget);
        if (mkdir(RAM, 0700)) return fail("cannot create RAM mount point");
        if (mount("tmpfs", RAM, "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, opt)) {
            rmdir(RAM);
            return fail("cannot mount staging tmpfs");
        }
    }
    return 0;
}

int rewrite(struct job *j)
{
    char pool[SPEC] = "";
    if (!strcmp(j->src.type, "zfs")) {
        pool_name(&j->src, pool);
        if (pool_empty(pool)) return -1;
    }
    if (attach(&j->src, SRC, true)) return -1;
    bool ram = false, mounted = false, started = false;
    uint64_t used = 0;
    int image = -1, rc = -1;
    const char *path = NULL;
    if (simple_tree(&j->src, SRC) && !staging_space(j, &ram, &used)) {
        if (!ram && !*j->root.type) {
            fail("not enough free memory. Choose another partition with --workspace");
            goto release_source;
        }
        mounted = ram || (!check_identity(&j->root) && !attach(&j->root, ROOT, false));
        path = ram ? RAM IMAGE : ROOT IMAGE;
        if (mounted) {
            struct statvfs space;
            if (!ram && (statvfs(ROOT, &space) ||
                (uint64_t)space.f_bavail * space.f_frsize < used + 128*MIB)) {
                fail("insufficient estimated staging space");
                goto release_source;
            }
            printf("Building sparse image in %s\n", ram ? "RAM" : j->sysroot ? "the workspace" : "root filesystem");
            image = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
            if (image < 0) fail("cannot reserve staging file: %m");
            else rc = build_image(j, image);
        }
    }
release_source:
    if (detach(SRC)) rc = -1;
    if (rc) goto done;
    if (*pool && (check_identity(&j->src) || run("zpool", "export", pool))) {
        rc = -1;
        goto done;
    }
    int device = open_source(&j->src);
    if (device < 0) { rc = -1; goto done; }
    started = true;
    // The original is gone once writing starts, so a transient error deserves
    // another attempt. Never give up the only copy of a system held in memory.
    for (int tries = 1; (rc = transfer_image(image, device, j->src.bytes)); tries++) {
        if (tries >= 3 && !(ram && j->sysroot)) break;
        fprintf(stderr, "Retrying in 10 seconds. Do not turn this computer off.\n");
        sleep(10);
    }
    if (close(device)) rc = -1;
    if (!rc) rc = verify_target(j);
done:
    if (image >= 0) {
        close(image);
        if (!ram && started && rc)
            fail("recovery image left on the staging filesystem at " IMAGE);
        else if (unlink(path)) rc = fail("staging cleanup failed: %m");
    }
    if (mounted && detach(ram ? RAM : ROOT)) rc = -1;
    if (ram && rmdir(RAM)) rc = -1;
    if (rc) return fail("rewrite aborted. Inspect the partition before use");
    if (root_table(j, true)) return fail("partition rewritten but fstab needs manual inspection");
    puts(j->unlisted || j->sysroot ? "fsmorph: rewrite verified" : "fsmorph: rewrite verified and fstab updated");
    return 0;
}
