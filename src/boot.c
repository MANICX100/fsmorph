#include "fsmorph.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <libmount/libmount.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <sys/utsname.h>
#include <unistd.h>

#define LISTING (16*1024*1024)
#define GRUB_MODULES "/usr/lib/grub/x86_64-efi/"
#define ENTRY "fsmorph"
#define MAX_KERNELS 64

// What this computer still needs before it can boot from the target.
static struct {
    char packages[512];
    char kernels[MAX_KERNELS][SPEC];
    int count;
    bool loader;
} todo;

bool system_type(const char *type)
{
    return is_ext(type) || !strcmp(type, "xfs") || !strcmp(type, "btrfs") ||
           !strcmp(type, "f2fs") || !strcmp(type, "zfs");
}

static bool is_zfs(const char *type)
{
    return !strcmp(type, "zfs");
}

static ssize_t load(const char *path, char *buf, size_t size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t used = 0;
    ssize_t n;
    while (used < size-1 && (n = read(fd, buf+used, size-1-used)) > 0) used += n;
    close(fd);
    buf[used] = 0;
    return used == size-1 ? -1 : (ssize_t)used;
}

static bool contains(const char *path, const char *text, char *buf)
{
    ssize_t n = load(path, buf, LISTING);
    return n > 0 && memmem(buf, n, text, strlen(text));
}

// One driver serves ext2, ext3 and ext4 in Linux and in GRUB.
static const char *driver(const char *type)
{
    return is_ext(type) ? "ext4" : type;
}

static const char *grub_marker(const char *type)
{
    return is_ext(type) ? "not an ext2 filesystem" :
           !strcmp(type, "xfs") ? "not a XFS filesystem" :
           !strcmp(type, "btrfs") ? "not a Btrfs filesystem" :
           !strcmp(type, "f2fs") ? "not a F2FS filesystem" : "couldn't find a valid label";
}

static bool names_dataset(const char *root, const char *dataset)
{
    return (!strncmp(root, "zfs:", 4) || !strncmp(root, "ZFS=", 4)) && !strcmp(root+4, dataset);
}

// A rewritten root keeps its UUID, so these ways of naming it stay valid. ZFS
// has its own boot entry, which replaces every argument about the root.
static int check_arguments(char *text, const struct job *j, const char *where, bool recorded)
{
    for (char *arg; (arg = strsep(&text, " \t\n"));) {
        if (is_zfs(j->dst.type)) {
            if (recorded && !strncmp(arg, "root", 4)) return fail("%s contains %s", where, arg);
        } else if (!strncmp(arg, "root=", 5)) {
            const char *root = arg+5;
            if (is_zfs(j->src.type) ? !recorded && names_dataset(root, j->src.spec) :
                (!strncmp(root, "UUID=", 5) && !strcasecmp(root+5, j->src.uuid)) ||
                !strncmp(root, "PARTUUID=", 9) || !strncmp(root, "/dev/", 5)) continue;
            return fail("%s names root as %s, which cannot be kept", where, arg);
        } else if (!strncmp(arg, "rootflags=", 10) ||
                   (!strncmp(arg, "rootfstype=", 11) && strcmp(arg+11, j->dst.type))) {
            return fail("%s contains %s, which prevents booting from %s", where, arg, j->dst.type);
        }
    }
    return 0;
}

static bool has_module(const char *kernel, const char *type, char *buf)
{
    char path[2*SPEC], name[32];
    snprintf(name, sizeof name, "/%s.ko", driver(type));
    snprintf(path, sizeof path, "/lib/modules/%.255s/modules.builtin", kernel);
    if (contains(path, name, buf)) return true;
    snprintf(path, sizeof path, "/lib/modules/%.255s/modules.dep", kernel);
    return contains(path, name, buf);
}

static bool image_ready(const struct job *j, const char *kernel, char *list, bool running)
{
    char path[2*SPEC], name[32], text[8192];
    snprintf(name, sizeof name, "/%s.ko", driver(j->dst.type));
    snprintf(path, sizeof path, "/lib/modules/%.255s/modules.builtin", kernel);
    bool found = contains(path, name, list);
    if (command(list, LISTING, (char *const[]){"lsinitrd", "-k", (char *)kernel, NULL})) return false;
    if ((!found && !strstr(list, name)) || (is_zfs(j->dst.type) && !strstr(list, "\nzfs\n"))) return false;
    if (running) {
        snprintf(name, sizeof name, "/mkfs.%s", j->dst.type);
        bool any_zfs = is_zfs(j->src.type) || is_zfs(j->dst.type);
        if (!strstr(list, "\nfsmorph\n") || !strstr(list, "\nfsmorphimage\n") ||
            (any_zfs && !strstr(list, "\nfsmorphzfs\n")) || (j->grub && !strstr(list, "-fstest")) ||
            !strstr(list, is_zfs(j->dst.type) ? "compatibility.d/grub2" : name)) return false;
    }
    bool good = true;
    for (char *p = list; good && (p = strstr(p, "etc/cmdline.d/"));) {
        size_t n = strcspn(p, " \n");
        if (n > 14 && n < SPEC) {
            char file[SPEC];
            snprintf(file, sizeof file, "%.*s", (int)n, p);
            good = !capture(text, "lsinitrd", "-k", (char *)kernel, "-f", file) &&
                   !check_arguments(text, j, file, true);
        }
        p += n;
    }
    return good;
}

static int newest_first(const void *a, const void *b)
{
    return strverscmp(b, a);
}

// Installed kernels. Leftover module directories without a kernel never boot.
static int kernels(char names[MAX_KERNELS][SPEC])
{
    glob_t found = {0};
    int n = 0;
    if (glob("/lib/modules/*/modules.builtin", 0, NULL, &found)) return 0;
    for (size_t i = 0; i < found.gl_pathc && n < MAX_KERNELS; i++) {
        char path[2*SPEC];
        const char *start = found.gl_pathv[i] + strlen("/lib/modules/");
        size_t len = strcspn(start, "/");
        if (len >= SPEC) continue;
        memcpy(names[n], start, len);
        names[n][len] = 0;
        snprintf(path, sizeof path, "/boot/vmlinuz-%.255s", names[n]);
        if (access(path, F_OK)) {
            snprintf(path, sizeof path, "/lib/modules/%.255s/vmlinuz", names[n]);
            if (access(path, F_OK)) continue;
        }
        n++;
    }
    globfree(&found);
    qsort(names, n, SPEC, newest_first);
    return n;
}

static int check_kernels(const struct job *j)
{
    struct utsname host;
    static char names[MAX_KERNELS][SPEC];
    char *list = malloc(LISTING);
    if (!list || uname(&host)) {
        free(list);
        return -1;
    }
    bool running = false;
    int rc = 0, n = kernels(names);
    for (int i = 0; !rc && i < n; i++) {
        bool current = !strcmp(names[i], host.release);
        if (!has_module(names[i], j->dst.type, list)) {
            // The ZFS menu lists only kernels that can mount the pool. Other
            // targets keep the existing menu, so every kernel in it must work.
            if (!is_zfs(j->dst.type)) {
                rc = fail("kernel %s has no %s module", names[i], j->dst.type);
                break;
            }
            fprintf(stderr, "Note: kernel %s has no ZFS module and will be left out of the ZFS boot menu.\n",
                    names[i]);
            continue;
        }
        running |= current;
        if (!image_ready(j, names[i], list, current)) strcpy(todo.kernels[todo.count++], names[i]);
    }
    free(list);
    if (!rc && !running) rc = fail("the running kernel is no longer installed. Reboot first");
    return rc;
}

static const char *esp(void)
{
    return !access("/boot/efi/EFI", F_OK) ? "/boot/efi" : !access("/efi/EFI", F_OK) ? "/efi" : NULL;
}

static bool secure_boot(void)
{
    unsigned char state[5] = {0};
    int fd = open("/sys/firmware/efi/efivars/SecureBoot-8be4df61-93ca-11d2-aa0d-00e098032b8c",
                  O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    bool on = read(fd, state, 5) == 5 && state[4];
    close(fd);
    return on;
}

// The filesystem UUID that the regular boot configuration looks for. It is
// recorded when a system moves to ZFS, which has no such UUID.
int saved_uuid(char uuid[37])
{
    char path[SPEC], text[MAX_TABLE], *line;
    const char *dir = esp();
    snprintf(path, sizeof path, "%s/EFI/" ENTRY "/grub.cfg", dir ? dir : "");
    if (!dir || load(path, text, sizeof text) < 0 || !(line = strstr(text, "\n# uuid ")) ||
        sscanf(line, "\n# uuid %36s", uuid) != 1 || !valid_id("ext4", uuid))
        return fail("this ZFS system has no fsmorph boot entry to convert back from");
    return 0;
}

// This menu starts the ZFS system when its pool exists and otherwise passes
// control to the regular menu, so it works before, during and after a job.
int boot_menu(FILE *f, const char *uuid, const char *dataset, const char *args,
              char (*names)[SPEC], int count, const char *grub_dir)
{
    fprintf(f, "# Written by fsmorph. Changes are lost when kernels are installed or removed.\n"
               "# uuid %s\nset timeout=5\n", uuid);
    if (dataset) {
        const char *name = strchr(dataset, '/');
        if (!name || !count) return fail("no kernel can start the ZFS system");
        fprintf(f, "if search --no-floppy --label --set=root %.*s; then\n  set default=0\n",
                (int)(name-dataset), dataset);
        for (int i = 0; i < count; i++)
            fprintf(f, "  menuentry 'Linux %s on ZFS' {\n    linux %s@/boot/vmlinuz-%s root=zfs:%s ro%s\n"
                       "    initrd %s@/boot/initramfs-%s.img\n  }\n",
                    names[i], name, names[i], dataset, args, name, names[i]);
        fputs("else\n", f);
    }
    fprintf(f, "  search --no-floppy --fs-uuid --set=root %s\n  set prefix=($root)%s\n"
               "  export prefix\n  configfile $prefix/grub.cfg\n%s", uuid, grub_dir, dataset ? "fi\n" : "");
    return ferror(f) ? -1 : 0;
}

// Carry over the running system's arguments, except those about the old root.
static int menu_arguments(char out[8192])
{
    char text[4096], *p = text;
    if (load("/proc/cmdline", text, sizeof text) < 0) return fail("cannot read kernel command line");
    if (strpbrk(text, "\"'\\")) return fail("quoted kernel arguments cannot be copied to a new boot entry");
    *out = 0;
    for (char *arg; (arg = strsep(&p, " \n"));) {
        if (!*arg || !strcmp(arg, "ro") || !strcmp(arg, "rw") || !strncmp(arg, "root=", 5) ||
            !strncmp(arg, "rootflags=", 10) || !strncmp(arg, "rootfstype=", 11) ||
            !strncmp(arg, "BOOT_IMAGE=", 11) || !strncmp(arg, "initrd=", 7)) continue;
        sprintf(out+strlen(out), " '%s'", arg);
    }
    return 0;
}

static int render(char text[MAX_TABLE], const char *uuid, const char *dataset)
{
    static char names[MAX_KERNELS][SPEC];
    char args[8192], path[2*SPEC], *buf = malloc(LISTING);
    int n = 0;
    if (!buf || menu_arguments(args)) {
        free(buf);
        return -1;
    }
    if (dataset) {
        int all = kernels(names);
        for (int i = 0; i < all; i++) {
            snprintf(path, sizeof path, "/boot/initramfs-%.255s.img", names[i]);
            if (!access(path, F_OK) && has_module(names[i], "zfs", buf)) {
                if (i != n) strcpy(names[n], names[i]);
                n++;
            }
        }
    }
    free(buf);
    FILE *f = fmemopen(text, MAX_TABLE, "w");
    if (!f) return -1;
    int rc = boot_menu(f, uuid, dataset, args, names, n,
                       access("/boot/grub2", F_OK) ? "/boot/grub" : "/boot/grub2");
    return fclose(f) || rc ? -1 : 0;
}

static int job_menu(const struct job *j, char text[MAX_TABLE])
{
    return is_zfs(j->src.type) ? render(text, j->dst.spec+5, j->src.spec) :
           render(text, j->src.uuid, is_zfs(j->dst.type) ? j->dst.spec : NULL);
}

// The boot number of our entry, and whether the firmware tries it first.
static bool boot_entry(char id[5], char order[1024])
{
    char text[32768], *line;
    *id = *order = 0;
    if (capture(text, "efibootmgr")) return false;
    if ((line = strstr(text, "\nBootOrder: "))) sscanf(line, "\nBootOrder: %1023[0-9A-F,]", order);
    for (line = text; line; line = strchr(line, '\n')) {
        line += *line == '\n';
        if (!strncmp(line, "Boot", 4) && strspn(line+4, "0123456789ABCDEF") == 4 &&
            !strncmp(line+8, "* " ENTRY, sizeof ENTRY+1) && strchr("\t\n ", line[9+sizeof ENTRY])) {
            snprintf(id, 5, "%.4s", line+4);
            break;
        }
    }
    return *id && !strncmp(order, id, 4);
}

static bool loader_installed(const struct job *j, char *buf)
{
    char path[SPEC], want[MAX_TABLE], have[MAX_TABLE], id[5], order[1024];
    snprintf(path, sizeof path, "%s/EFI/" ENTRY "/grubx64.efi", esp());
    if (!contains(path, grub_marker(j->src.type), buf) || !contains(path, grub_marker(j->dst.type), buf))
        return false;
    snprintf(path, sizeof path, "%s/EFI/" ENTRY "/grub.cfg", esp());
    return !job_menu(j, want) && load(path, have, sizeof have) >= 0 && !strcmp(want, have) &&
           boot_entry(id, order);
}

static void need(const char *file, const char *package)
{
    if (!access(file, F_OK) || strstr(todo.packages, package)) return;
    size_t n = strlen(todo.packages);
    snprintf(todo.packages+n, sizeof todo.packages-n, " %s", package);
}

// With kernels on the root filesystem GRUB has to read it. Distribution images
// carry a fixed set of drivers, so other targets need an additional image. BIOS
// images embed only the driver of the filesystem they were installed on.
static int check_loader(struct job *j)
{
    struct stat root, boot;
    glob_t found = {0};
    if (stat("/", &root) || stat("/boot", &boot)) return fail("cannot inspect /boot: %m");
    bool present = !glob("/boot/vmlinuz-*", 0, NULL, &found);
    globfree(&found);
    bool any_zfs = is_zfs(j->src.type) || is_zfs(j->dst.type);
    if (root.st_dev != boot.st_dev || !present) {
        if (any_zfs) return fail("booting ZFS needs /boot on the system partition, with its kernels");
        return 0;
    }
    if (access("/sys/firmware/efi", F_OK))
        return fail("/boot is on root and BIOS GRUB cannot be verified. Use a separate /boot");
    const char *dir = esp();
    if (!dir) return fail("no EFI partition found at /boot/efi or /efi");
    j->grub = 1;
    char pattern[SPEC], *buf = malloc(LISTING);
    if (!buf) return -1;
    snprintf(pattern, sizeof pattern, "%s/EFI/*/grubx64.efi", dir);
    memset(&found, 0, sizeof found);
    glob(pattern, 0, NULL, &found);
    int regular = 0;
    bool readable = true;
    for (size_t i = 0; i < found.gl_pathc; i++) {
        if (strstr(found.gl_pathv[i], "/EFI/" ENTRY "/")) continue;
        regular++;
        readable &= contains(found.gl_pathv[i], grub_marker(j->dst.type), buf);
    }
    globfree(&found);
    int rc = 0;
    if (!regular) rc = fail("no GRUB EFI image found. Only GRUB is supported with /boot on root");
    else if ((any_zfs || !readable) && !loader_installed(j, buf)) {
        struct utsname host;
        struct statvfs fs;
        uint64_t bits = 0;
        char size[8];
        if (load("/sys/firmware/efi/fw_platform_size", size, sizeof size) > 0) bits = strtoul(size, NULL, 10);
        if (uname(&host) || strcmp(host.machine, "x86_64") || bits != 64)
            rc = fail("GRUB has no %s driver and one can only be added on 64-bit x86 EFI", j->dst.type);
        else if (secure_boot())
            rc = fail("GRUB has no %s driver and Secure Boot would reject a new image", j->dst.type);
        else if (statvfs(dir, &fs) || (uint64_t)fs.f_bavail * fs.f_frsize < 16*1024*1024)
            rc = fail("the EFI partition needs 16 MiB free for a second GRUB");
        else {
            char text[MAX_TABLE];
            rc = job_menu(j, text);
            todo.loader = true;
            need("/usr/bin/grub2-mkimage", "grub2-tools");
            need(GRUB_MODULES "f2fs.mod", "grub2-efi-x64-modules");
            need("/usr/sbin/efibootmgr", "efibootmgr");
        }
    }
    free(buf);
    if (access("/usr/bin/grub-fstest", F_OK)) need("/usr/bin/grub2-fstest", "grub2-tools-extra");
    return rc;
}

static int check_tools(const struct job *j)
{
    const char *type = j->dst.type;
    if (is_zfs(type)) {
        struct utsname host;
        char *buf = malloc(LISTING);
        bool usable = buf && !uname(&host) && has_module(host.release, type, buf);
        free(buf);
        if (!usable) return fail("the running kernel has no ZFS module. Install OpenZFS for it "
                                 "or boot a kernel that has it");
        if (access("/usr/bin/zpool", F_OK) && access("/usr/sbin/zpool", F_OK))
            return fail("OpenZFS is not installed. See https://openzfs.github.io/openzfs-docs/Getting%%20Started/");
        if (access("/usr/share/zfs/compatibility.d/grub2", F_OK))
            return fail("this OpenZFS version cannot create a pool that GRUB reads");
        glob_t found = {0};
        int missing = glob("/usr/lib/dracut/modules.d/*zfs/mount-zfs.sh", 0, NULL, &found);
        globfree(&found);
        if (missing) return fail("the OpenZFS dracut module is missing. Install zfs-dracut");
    } else {
        char tool[64];
        snprintf(tool, sizeof tool, "/usr/sbin/mkfs.%s", type);
        need(tool, is_ext(type) ? "e2fsprogs" : !strcmp(type, "xfs") ? "xfsprogs" :
                   !strcmp(type, "btrfs") ? "btrfs-progs" : "f2fs-tools");
    }
    return 0;
}

// Work out whether this computer can start from the target. Problems that
// setup can solve are recorded for boot_setup. Nothing is changed here.
int boot_ready(struct job *j)
{
    char text[8192];
    memset(&todo, 0, sizeof todo);
    if (load("/proc/cmdline", text, sizeof text) < 0) return fail("cannot read kernel command line");
    if (check_arguments(text, j, "the kernel command line", false) || check_tools(j) ||
        check_loader(j) || check_kernels(j)) return -1;
    if (*todo.packages && access("/usr/bin/dnf", X_OK))
        return fail("install these packages or their equivalents first:%s", todo.packages);
    return 0;
}

bool boot_pending(void)
{
    return *todo.packages || todo.count || todo.loader;
}

void boot_describe(const char *type)
{
    if (*todo.packages) printf("  - Install packages:%s\n", todo.packages);
    if (todo.loader)
        printf("  - Add a second GRUB with a %s driver as EFI boot entry \"" ENTRY "\", tried first.\n"
               "    It also starts the current system. Existing boot entries and files stay as they are\n", type);
    for (int i = 0; i < todo.count; i++)
        printf("  - Rebuild the initramfs of kernel %s\n", todo.kernels[i]);
}

static int write_file(const char *path, const char *text)
{
    char fresh[SPEC+8];
    snprintf(fresh, sizeof fresh, "%s.new", path);
    int fd = open(fresh, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return fail("cannot write %s: %m", fresh);
    ssize_t n = strlen(text);
    int rc = write(fd, text, n) != n || fsync(fd) ? -1 : 0;
    if (close(fd)) rc = -1;
    if (rc || rename(fresh, path)) {
        rc = fail("cannot write %s: %m", path);
        unlink(fresh);
    }
    return rc;
}

static int register_entry(const char *dir)
{
    char id[5], order[1024], path[SPEC], real[PATH_MAX], disk[SPEC], number[16];
    if (boot_entry(id, order)) return 0;
    if (*id) {
        char fresh[1100], *p = order;
        strcpy(fresh, id);
        for (char *one; (one = strsep(&p, ","));)
            if (*one && strcmp(one, id)) sprintf(fresh+strlen(fresh), ",%s", one);
        return run("efibootmgr", "-q", "-o", fresh);
    }
    struct stat st;
    if (stat(dir, &st)) return -1;
    snprintf(path, sizeof path, "/sys/dev/block/%u:%u", major(st.st_dev), minor(st.st_dev));
    if (!realpath(path, real)) return fail("cannot find the EFI disk: %m");
    snprintf(path, sizeof path, "/sys/dev/block/%u:%u/partition", major(st.st_dev), minor(st.st_dev));
    if (load(path, number, sizeof number) <= 0) return fail("the EFI filesystem is not on a partition");
    number[strcspn(number, "\n")] = 0;
    *strrchr(real, '/') = 0;
    snprintf(disk, sizeof disk, "/dev/%s", strrchr(real, '/')+1);
    if (run("efibootmgr", "-q", "-c", "-d", disk, "-p", number, "-L", ENTRY,
            "-l", "\\EFI\\" ENTRY "\\grubx64.efi") || !boot_entry(id, order))
        return fail("the firmware did not accept the new boot entry");
    return 0;
}

static int install_loader(const struct job *j)
{
    static const char *const wanted[] = {
        "all_video", "blscfg", "boot", "btrfs", "cat", "chain", "configfile", "cryptodisk", "echo",
        "efifwsetup", "efi_gop", "ext2", "f2fs", "fat", "font", "gfxmenu", "gfxterm", "gzio", "halt",
        "increment", "jpeg", "linux", "loadenv", "loopback", "ls", "lvm", "lzopio", "mdraid09",
        "mdraid1x", "minicmd", "normal", "part_gpt", "part_msdos", "png", "probe", "reboot", "regexp",
        "search", "search_fs_file", "search_fs_uuid", "search_label", "serial", "sleep", "terminal",
        "test", "true", "version", "video", "xfs", "zfs", "zstd", NULL
    };
    char dir[SPEC], image[SPEC+32], fresh[SPEC+40], config[SPEC+32], module[SPEC], text[MAX_TABLE];
    char *args[80] = {"grub2-mkimage", "-O", "x86_64-efi", "-p", "/EFI/" ENTRY, "-o", fresh};
    int n = 7;
    for (int i = 0; wanted[i]; i++) {
        snprintf(module, sizeof module, GRUB_MODULES "%s.mod", wanted[i]);
        if (!access(module, F_OK)) args[n++] = (char *)wanted[i];
    }
    const char *root = esp();
    if (!root || job_menu(j, text)) return -1;
    snprintf(dir, sizeof dir, "%s/EFI/" ENTRY, root);
    snprintf(image, sizeof image, "%s/grubx64.efi", dir);
    snprintf(fresh, sizeof fresh, "%s.new", image);
    snprintf(config, sizeof config, "%s/grub.cfg", dir);
    if (mkdir(dir, 0700) && errno != EEXIST) return fail("cannot create %s: %m", dir);
    char *buf = malloc(LISTING);
    if (!buf) return -1;
    int rc = command(NULL, 0, args);
    if (!rc && (!contains(fresh, grub_marker(j->src.type), buf) ||
                !contains(fresh, grub_marker(j->dst.type), buf))) rc = -1;
    free(buf);
    if (rc || rename(fresh, image)) {
        unlink(fresh);
        return fail("cannot build GRUB with the required drivers. Existing boot files are unchanged");
    }
    // Register last. Until then the firmware ignores the new files.
    if (write_file(config, text)) return -1;
    sync();
    return register_entry(root);
}

int boot_setup(struct job *j)
{
    if (*todo.packages) {
        char *args[24] = {"dnf", "install", "-y"}, *p = todo.packages+1;
        for (int n = 3; n < 23 && (args[n] = strsep(&p, " ")); n++);
        if (command(NULL, 0, args)) return fail("package installation failed. Nothing else was changed");
        // New tools have to be included in the images too.
        if (boot_ready(j)) return -1;
        if (*todo.packages) return fail("still missing:%s", todo.packages);
    }
    struct statvfs fs;
    glob_t found = {0};
    struct stat st;
    uint64_t largest = 0;
    glob("/boot/initramfs-*.img", 0, NULL, &found);
    for (size_t i = 0; i < found.gl_pathc; i++)
        if (!strstr(found.gl_pathv[i], "rescue") && !stat(found.gl_pathv[i], &st) &&
            (uint64_t)st.st_size > largest) largest = st.st_size;
    globfree(&found);
    // dracut writes the new image beside the old one before replacing it.
    if (todo.count && (statvfs("/boot", &fs) ||
        (uint64_t)fs.f_bavail * fs.f_frsize < 2*largest + 64*1024*1024))
        return fail("/boot has too little free space to rebuild the initramfs");
    bool any_zfs = is_zfs(j->src.type) || is_zfs(j->dst.type);
    for (int i = 0; i < todo.count; i++)
        if (run("dracut", "--force", "--no-hostonly-cmdline", "--add-drivers", (char *)driver(j->dst.type),
                "--add", is_zfs(j->dst.type) ? "fsmorph fsmorphimage fsmorphzfs zfs" :
                         any_zfs ? "fsmorph fsmorphimage fsmorphzfs" : "fsmorph fsmorphimage",
                "--kver", todo.kernels[i]))
            return fail("the initramfs of %s could not be rebuilt", todo.kernels[i]);
    if (todo.loader && install_loader(j)) return -1;
    sync();
    if (boot_ready(j)) return -1;
    if (boot_pending()) {
        boot_describe(j->dst.type);
        return fail("setup ran but this computer is still not ready");
    }
    return 0;
}

// Kernel packages call this after adding or removing a kernel.
int boot_refresh(void)
{
    char uuid[37], text[MAX_TABLE], path[SPEC], source[SPEC] = "";
    struct libmnt_table *table = mnt_new_table_from_file("/proc/self/mountinfo");
    struct libmnt_fs *root = table ? mnt_table_find_target(table, "/", MNT_ITER_BACKWARD) : NULL;
    if (root && is_zfs(mnt_fs_get_fstype(root)))
        snprintf(source, sizeof source, "%s", mnt_fs_get_source(root));
    if (table) mnt_free_table(table);
    const char *dir = esp();
    snprintf(path, sizeof path, "%s/EFI/" ENTRY "/grub.cfg", dir ? dir : "");
    if (!*source || !dir || access(path, F_OK)) return 0;
    if (saved_uuid(uuid) || render(text, uuid, source)) return fail("the ZFS boot menu was not updated");
    return write_file(path, text);
}

// Entries written while the system ran from ZFS name a pool that no longer
// exists. Point them at the new filesystem inside the finished copy.
int boot_entries(const char *root, const struct job *j)
{
    if (!is_zfs(j->src.type)) return 0;
    char pattern[SPEC], text[MAX_TABLE], fixed[MAX_TABLE];
    glob_t found = {0};
    snprintf(pattern, sizeof pattern, "%s/boot/loader/entries/*.conf", root);
    glob(pattern, 0, NULL, &found);
    snprintf(pattern, sizeof pattern, "%s/etc/kernel/cmdline", root);
    glob(pattern, GLOB_APPEND, NULL, &found);
    int rc = 0;
    for (size_t i = 0; !rc && i < found.gl_pathc; i++) {
        size_t used = 0;
        bool changed = false;
        if (load(found.gl_pathv[i], text, sizeof text) < 0) rc = -1;
        for (char *p = text; !rc && *p;) {
            size_t n = strcspn(p, " \t\n");
            char token[2*SPEC];
            snprintf(token, sizeof token, "%.*s", (int)(n < sizeof token ? n : sizeof token-1), p);
            bool stale = !strncmp(token, "root=", 5) && names_dataset(token+5, j->src.spec);
            const char *piece = p;
            size_t len = n;
            if (stale) {
                snprintf(token, sizeof token, "root=%s", j->dst.spec);
                piece = token;
                len = strlen(token);
                changed = true;
            }
            if (used + len + 2 >= sizeof fixed) rc = -1;
            else {
                memcpy(fixed+used, piece, len);
                used += len;
                p += n;
                if (*p) fixed[used++] = *p++;
            }
        }
        fixed[used] = 0;
        if (!rc && changed) {
            int fd = open(found.gl_pathv[i], O_WRONLY | O_TRUNC | O_NOFOLLOW | O_CLOEXEC);
            rc = fd < 0 || write(fd, fixed, used) != (ssize_t)used || fsync(fd) ? -1 : 0;
            if (fd >= 0) close(fd);
        }
    }
    globfree(&found);
    return rc ? fail("cannot update the boot entries in the copy") : 0;
}

// Read every boot file from the finished image with GRUB's own drivers.
int grub_reads(const char *device, const char *source, const struct job *j)
{
    static const char *const names[] = {"vmlinuz-*", "initramfs-*", "initrd*", "grub2/grub.cfg",
                                        "grub/grub.cfg", "loader/entries/*.conf", NULL};
    char *tool = access("/usr/bin/grub2-fstest", X_OK) ? "grub-fstest" : "grub2-fstest";
    char root[32], pattern[SPEC];
    snprintf(root, sizeof root, "%s", strrchr(device, '/')+1);
    glob_t found = {0};
    for (int i = 0; names[i]; i++) {
        // These may differ from the source on the way back from ZFS.
        if (is_zfs(j->src.type) && !strncmp(names[i], "loader/", 7)) continue;
        snprintf(pattern, sizeof pattern, "%s/boot/%s", source, names[i]);
        glob(pattern, i ? GLOB_APPEND : 0, NULL, &found);
    }
    int rc = found.gl_pathc ? 0 : fail("no boot files to verify");
    for (size_t i = 0; !rc && i < found.gl_pathc; i++) {
        struct stat st;
        char *path = found.gl_pathv[i], output[4096], inside[PATH_MAX];
        // GRUB addresses files in a ZFS dataset as /dataset@/path.
        snprintf(inside, sizeof inside, "%s%s%s", is_zfs(j->dst.type) ? strchr(j->dst.spec, '/') : "",
                 is_zfs(j->dst.type) ? "@" : "", path+strlen(source));
        if (lstat(path, &st)) rc = -1;
        else if (S_ISREG(st.st_mode))
            rc = capture(output, tool, "-r", root, (char *)device, "cmp", inside, path);
    }
    globfree(&found);
    return rc ? fail("GRUB cannot read the boot files from the new filesystem") : 0;
}
