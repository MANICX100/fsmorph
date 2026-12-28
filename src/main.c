#include "fsmorph.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/magic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>
#include <uuid/uuid.h>

static const char usage[] =
    "fsmorph " VERSION "  UNSAFE - may cause permanent data loss or boot failure.\n"
    "  fsmorph TYPE PARTITION|DISK [--cluster-size SIZE] [--workspace MOUNT]\n"
    "  fsmorph plan MOUNT TYPE [DEST] [--cluster-size SIZE] [--fstab FILE]\n"
    "  fsmorph schedule MOUNT TYPE [DEST] [--cluster-size SIZE] --accept-data-loss\n"
    "  fsmorph check [TYPE] [--workspace MOUNT]\n"
    "  fsmorph status | cancel\n"
    "PARTITION is a /dev path, UUID=, LABEL=, PARTUUID= or PARTLABEL=.\n"
    "DISK with a mounted filesystem or a single partition is converted on reboot.\n"
    "DISK without partitions or data is formatted at once.\n"
    "TYPE is xfs, zfs, ext2, ext3, ext4, btrfs, f2fs, fat12, fat16, fat32, ntfs, exfat,\n"
    "hfsplus or apfs.\n"
    "The system partition converts between ext2, ext3, ext4, xfs, btrfs, f2fs and zfs.\n"
    "check reports which of them this computer could start from and changes nothing.\n"
    "MOUNT is another ext4 or xfs partition that holds the copy when memory is too small.\n"
    "SIZE is bytes, KiB or MiB for a new FAT, NTFS, exFAT, HFS+ or APFS image.\n"
    "DEST is an existing empty UUID=<uuid>\n"
    "or legacy pool/dataset for a separate copy. Only ext2, ext3 or\n"
    "ext4 to btrfs uses a direct conversion. Other same-partition routes rewrite the partition.\n"
    "Plans only read fstab. Scheduling queues one dracut reboot shutdown job.\n";

static void describe(const struct job *j)
{
    printf("%s: %s (%s) -> %s (%s) at %s\n",
           j->inplace == REWRITE ? "FULL REWRITE" : j->inplace ? "IN PLACE" : "Copy and verify",
           j->src.spec, j->src.type,
           j->dst.spec, j->dst.type, j->point);
    if (j->cluster) printf("Requested cluster size: %" PRIu64 " bytes\n", j->cluster);
    if (j->inplace == REWRITE && supports_cluster_size(j->dst.type) && strcmp(j->dst.type, "apfs"))
        puts("Preview UUID only. The verified image's UUID will be used in fstab.");
}

static bool memory_fs(const char *dir)
{
    struct statfs fs;
    return !statfs(dir, &fs) && (fs.f_type == TMPFS_MAGIC || fs.f_type == RAMFS_MAGIC);
}

static int ready(const struct job *j)
{
    char modules[16384];
    if (run("systemctl", "is-active", "--quiet", "dracut-shutdown.service") ||
        capture(modules, "lsinitrd", "-m") || !strstr(modules, "\nfsmorph\n") ||
        (j->inplace == REWRITE && !strstr(modules, "\nfsmorphimage\n")) ||
        ((!strcmp(j->src.type, "zfs") || !strcmp(j->dst.type, "zfs") || !strcmp(j->root.type, "zfs")) &&
         !strstr(modules, "\nfsmorphzfs\n")))
        return fail("required dracut shutdown modules or service unavailable");
    return 0;
}

static bool valid_job(const struct job *j)
{
    const struct volume *vols[] = {&j->root, &j->src, &j->dst};
    for (int i = 0; i < 3; i++) {
        const struct volume *v = vols[i];
        if (!memchr(v->type, 0, sizeof v->type) || !memchr(v->spec, 0, SPEC) ||
            !memchr(v->path, 0, SPEC) || !memchr(v->uuid, 0, sizeof v->uuid) ||
            !memchr(v->pool_id, 0, sizeof v->pool_id) ||
            !memchr(v->partuuid, 0, sizeof v->partuuid) ||
            !memchr(v->scheme, 0, sizeof v->scheme) || !memchr(v->ptype, 0, sizeof v->ptype))
            return false;
    }
    if (!memchr(j->point, 0, SPEC) || !memchr(j->before, 0, MAX_TABLE) ||
        !memchr(j->after, 0, MAX_TABLE) || j->inplace > REWRITE || j->unlisted > 1 ||
        j->sysroot > 1 || j->grub > 1 ||
        (!(j->sysroot && !*j->root.type) && !system_type(j->root.type)))
        return false;
    struct job check = {.sysroot = j->sysroot};
    strcpy(check.before, j->before);
    int rc = j->inplace == REWRITE ?
             prepare_same(&check, j->point, j->dst.type, j->dst.spec) :
             prepare(&check, j->point, j->dst.type, j->inplace ? NULL : j->dst.spec);
    return !rc && !geometry(j, false) && check.inplace == j->inplace &&
           !strcmp(check.src.type, j->src.type) && !strcmp(check.src.spec, j->src.spec) &&
           !strcmp(check.dst.spec, j->dst.spec) && !strcmp(check.after, j->after);
}

int schedule(struct job *j)
{
    struct stat st;
    if (geteuid() || !memory_fs("/run/initramfs") ||
        lstat("/run/initramfs", &st) || !S_ISDIR(st.st_mode) || st.st_uid ||
        (st.st_mode & 0022) || lstat("/etc/fstab", &st) || !S_ISREG(st.st_mode) ||
        st.st_nlink != 1 || st.st_uid || (st.st_mode & 0022) ||
        (!j->unlisted && (!lstat("/etc/" BACKUP, &st) || errno != ENOENT)))
        return fail("need root, trusted fstab without a prior backup and a RAM shutdown directory");
    if (ready(j) || (!j->src.dev && (pin_devices(j) || geometry(j, true)))) return -1;
    strcpy(j->version, VERSION);
    int marker = open("/run/initramfs/.need_shutdown",
                      O_WRONLY | O_NOFOLLOW | O_CREAT | O_CLOEXEC, 0600);
    if (marker < 0) return fail("cannot request dracut shutdown: %m");
    close(marker);
    char tmp[] = QUEUE ".XXXXXX";
    int fd = mkstemp(tmp);
    if (fd < 0) return fail("cannot create job: %m");
    int rc = write(fd, j, sizeof *j) != sizeof *j || fsync(fd) || link(tmp, QUEUE);
    if (rc) fail("cannot queue job (already scheduled?): %m");
    close(fd);
    unlink(tmp);
    if (rc) return -1;
    puts("Queued for the next clean reboot. Use fsmorph cancel to disarm.");
    return 0;
}

static int interactive(struct job *j)
{
    const char *path = j->src.path;
    describe(j);
    printf("Selected device: %s, %" PRIu64 " bytes at sector %" PRIu64 " (%s type %s)\n"
           "Nothing outside this device is changed.\n",
           path, j->src.bytes, j->src.start, j->src.scheme, j->src.ptype);
    const char *record = j->after + j->preview;
    if (j->unlisted) {
        printf("Mounted without an fstab entry, so fstab will not change. New source: %s\n", j->dst.spec);
        if (!strcmp(j->dst.type, "zfs"))
            printf("After reboot, run fsmorph _import %.*s to import the pool.\n",
                   (int)strcspn(j->dst.spec, "/"), j->dst.spec);
    } else printf("Proposed fstab entry\n%.*s\n", (int)strcspn(record, "\n"), record);
    if (j->sysroot)
        printf("THIS IS YOUR SYSTEM PARTITION. If the overwrite is interrupted, this computer will not\n"
               "boot. Have rescue media and a tested backup ready. Do not turn it off.\n"
               "The copy is built in %s. Boot settings, initramfs%s checked.\n",
               *j->root.spec ? j->root.spec : "memory", j->grub ? " and GRUB" : "");
    if (j->inplace == REWRITE && !j->sysroot)
        puts("This builds a new filesystem in RAM or on the root filesystem, then\n"
             "overwrites the original data. An interruption can destroy all data.");
    puts("Use at your own risk. The authors accept no responsibility for data loss\n"
         "or damage to your computer. Verify your backup first.");
    char answer[64];
    if (boot_pending()) {
        printf("This computer cannot start from %s yet. Setup would do the following now.\n", j->dst.type);
        boot_describe(j->dst.type);
        printf("Type CONFIGURE to set this up, or press Enter to cancel: ");
        fflush(stdout);
        if (!fgets(answer, sizeof answer, stdin) || strcmp(answer, "CONFIGURE\n")) {
            puts("Cancelled. Nothing changed.");
            return 0;
        }
        if (boot_setup(j)) return -1;
        puts("Setup finished and checked.");
    }
    printf("Type CONVERT to queue %s, or press Enter to cancel: ", path);
    fflush(stdout);
    if (!fgets(answer, sizeof answer, stdin) || strcmp(answer, "CONVERT\n")) {
        puts("Cancelled. No job queued.");
        return 0;
    }
    if (schedule(j)) return -1;
    printf("Reboot now or later? [now/Later] ");
    fflush(stdout);
    if (fgets(answer, sizeof answer, stdin) && !strcmp(answer, "now\n"))
        return run("systemctl", "reboot");
    puts("Reboot deferred.");
    return 0;
}

// A blank disk has nothing to migrate, so build the filesystem immediately.
static int format_disk(struct job *j, const char *type, const char *name)
{
    struct volume v = {0};
    bool zfs = !strcmp(type, "zfs");
    if (blank_disk(&v, name, false)) return -1;
    strcpy(v.type, type);
    strcpy(j->dst.type, type);
    j->src.bytes = v.bytes;
    j->src.sector = v.sector;
    j->inplace = REWRITE;
    if (geometry(j, true)) return -1;
    printf("%s (%" PRIu64 " bytes) has no partitions or recognized data.\n"
           "Type FORMAT to create %s on the whole disk, or press Enter to cancel: ",
           v.path, v.bytes, type);
    fflush(stdout);
    char answer[16], spec[SPEC], id[37], pool[SPEC] = "";
    if (!fgets(answer, sizeof answer, stdin) || strcmp(answer, "FORMAT\n")) {
        puts("Cancelled. Nothing changed.");
        return 0;
    }
    uuid_t uuid;
    uuid_generate_random(uuid);
    uuid_unparse_lower(uuid, id);
    snprintf(v.spec, sizeof v.spec, zfs ? POOL_PREFIX "%s/data" : "UUID=%s", id);
    if (blank_disk(&v, name, true)) return -1;
    if (make_target(&v, pool, j->cluster, false)) {
        if (*pool) run("zpool", "export", pool);
        return -1;
    }
    if (zfs) {
        printf("Created pool %s on %s. To mount it now, run\nmount -t zfs %s MOUNTPOINT\n"
               "To mount it at boot, add\n%s MOUNTPOINT zfs "
               "defaults,x-systemd.requires=fsmorph-import@%s.service 0 0\n",
               pool, v.path, v.spec, v.spec, pool);
        return 0;
    }
    if (built(v.path, type, j->cluster, spec) || check_fs(&v)) return -1;
    printf("Created and checked %s on %s. To mount it at boot, add\n%s MOUNTPOINT %s defaults%s 0 %d\n",
           type, v.path, spec, mount_type(type), !strcmp(type, "apfs") ? ",readwrite" : "",
           is_ext(type) ? 2 : 0);
    return 0;
}

// Report which filesystems the system partition could use, without changes.
static int check_system(const char *only, const char *workspace)
{
    static const char *const types[] = {"ext2", "ext3", "ext4", "xfs", "btrfs", "f2fs", "zfs", NULL};
    char device[SPEC], current[SPEC], reason[2*SPEC];
    if (geteuid()) return fail("check needs root to read boot images");
    if (system_device(device, current)) return -1;
    printf("System partition %s uses %s\n", device, current);
    int rc = -1;
    for (int i = 0; types[i]; i++) {
        if ((only && strcmp(only, types[i])) || !strcmp(types[i], current)) continue;
        struct job *j = calloc(1, sizeof *j);
        if (!j) return -1;
        strcpy(j->root.spec, workspace);
        *reason = 0;
        first_failure = reason;
        int bad = device_plan(j, types[i], device);
        first_failure = NULL;
        free(j);
        if (bad) printf("%-6s no. %s\n", types[i], *reason ? reason : "The layout is not supported");
        else {
            printf("%-6s %s\n", types[i], boot_pending() ? "yes, after setup that fsmorph can do" : "yes, ready");
            boot_describe(types[i]);
            rc = 0;
        }
    }
    return rc;
}

int queue_command(const char *cmd)
{
    bool worker = !strcmp(cmd, "_shutdown");
    const char *path = worker ? "/fsmorph.job" : QUEUE;
    if (worker && (geteuid() || !memory_fs("/") || access("/shutdown", X_OK)))
        return fail("worker requires a shutdown initramfs");
    if (!strcmp(cmd, "cancel")) {
        if (geteuid() || unlink(path)) return fail("could not cancel pending job");
        puts("Cancelled.");
        return 0;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (!worker && errno == ENOENT) {
            puts("No pending conversion.");
            return 0;
        }
        return fail("cannot open queue: %m");
    }
    struct stat st;
    struct job j;
    bool ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == 0 &&
              !(st.st_mode & 0077) && st.st_size == sizeof j &&
              read(fd, &j, sizeof j) == sizeof j &&
              !memcmp(j.version, VERSION, sizeof VERSION);
    close(fd);
    if (!ok || !valid_job(&j)) return fail("invalid or incompatible job");
    describe(&j);
    if (!worker) return 0;
    if (unlink(path)) return fail("cannot consume job: %m");
    return execute(&j);
}

int main(int argc, char **argv)
{
    if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
        fputs(usage, stdout);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--version")) {
        puts(VERSION);
        return 0;
    }
    if (clearenv() || setenv("PATH", "/usr/sbin:/usr/bin:/sbin:/bin", 1))
        return 1;
    if (argc == 2 && (!strcmp(argv[1], "status") || !strcmp(argv[1], "cancel") ||
                      !strcmp(argv[1], "_shutdown")))
        return queue_command(argv[1]) != 0;
    if (argc == 3 && !strcmp(argv[1], "_import"))
        return import_pool(argv[2]) != 0;
    if (argc == 2 && !strcmp(argv[1], "_boot")) return boot_refresh() != 0;
    if (argc > 1 && !strcmp(argv[1], "check")) {
        const char *only = NULL, *workspace = "";
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "--workspace") && i+1 < argc && argv[i+1][0] == '/' &&
                strlen(argv[i+1]) < SPEC) workspace = argv[++i];
            else if (only || !(only = format_name(argv[i]))) goto bad;
        }
        if (only && !system_type(only))
            return fail("%s cannot hold a Linux system", only) != 0;
        return check_system(only, workspace) != 0;
    }
    struct job j = {0};
    bool plan = argc > 1 && !strcmp(argv[1], "plan");
    bool scheduled = argc > 1 && !strcmp(argv[1], "schedule");
    const char *file = "/etc/fstab";
    bool accepted = false, custom = false;
    bool device = !plan && !scheduled;
    int start = device ? 3 : 4;
    const char *type = argc >= start ? format_name(argv[device ? 1 : 3]) : NULL;
    if (!type) goto bad;
    const char *dest = NULL;
    if (!device && argc > start && argv[start][0] != '-') dest = argv[start++];
    for (int i = start; i < argc; i++) {
        if (plan && !custom && !strcmp(argv[i], "--fstab") && i+1 < argc) {
            file = argv[++i];
            custom = true;
        } else if (scheduled && !accepted && !strcmp(argv[i], "--accept-data-loss")) {
            accepted = true;
        } else if (device && !*j.root.spec && !strcmp(argv[i], "--workspace") && i+1 < argc &&
                   argv[i+1][0] == '/' && strlen(argv[i+1]) < SPEC) {
            strcpy(j.root.spec, argv[++i]);
        } else if (!j.cluster && !strcmp(argv[i], "--cluster-size") && i+1 < argc) {
            if (cluster_size(argv[++i], &j.cluster)) return 2;
        } else if (!j.cluster && !strncmp(argv[i], "--cluster-size=", 15)) {
            if (cluster_size(argv[i]+15, &j.cluster)) return 2;
        } else goto bad;
    }
    if (scheduled && !accepted) goto bad;
    if (device) {
        if (geteuid()) return fail("run as root to stage a conversion") != 0;
        char path[SPEC];
        int blank = select_target(argv[2], path);
        if (blank) return blank < 0 || format_disk(&j, type, path);
        return device_plan(&j, type, path) || geometry(&j, true) || interactive(&j);
    }
    if (read_table(file, j.before) ||
        (!dest && (plan || supports_cluster_size(type)) ? prepare_same(&j, argv[2], type, NULL) :
         prepare(&j, argv[2], type, dest)) || geometry(&j, plan)) return 1;
    fputs("UNSAFE: permanent data loss or boot failure possible. Verify an independent backup.\n",
          stderr);
    if (plan) {
        describe(&j);
        puts("Proposed fstab entry (preview only, hardware not checked)");
        const char *record = j.after + j.preview;
        printf("%.*s\n", (int)strcspn(record, "\n"), record);
        return 0;
    }
    describe(&j);
    return schedule(&j) != 0;
bad:
    fputs(usage, stderr);
    return 2;
}
