#include "fsmorph.h"

#include <dirent.h>
#include <fcntl.h>
#include <glob.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

#define LISTING (16*1024*1024)

bool system_type(const char *type)
{
    return !strcmp(type, "ext4") || !strcmp(type, "xfs") || !strcmp(type, "btrfs");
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

// The rewritten root keeps its UUID, so these ways of naming it stay valid.
static int check_arguments(char *text, const struct job *j, const char *where)
{
    for (char *arg; (arg = strsep(&text, " \t\n"));) {
        if (!strncmp(arg, "root=", 5)) {
            const char *root = arg+5;
            if ((strncmp(root, "UUID=", 5) || strcasecmp(root+5, j->src.uuid)) &&
                strncmp(root, "PARTUUID=", 9) && strncmp(root, "/dev/", 5))
                return fail("%s must name root by UUID, PARTUUID or device, not %s", where, arg);
        } else if (!strncmp(arg, "rootflags=", 10) ||
                   (!strncmp(arg, "rootfstype=", 11) && strcmp(arg+11, j->dst.type))) {
            return fail("%s contains %s, which prevents booting from %s", where, arg, j->dst.type);
        }
    }
    return 0;
}

// Check the image that boots this kernel for the new driver and for arguments
// that dracut recorded about the old filesystem.
static int check_image(const struct job *j, const char *kernel, char *list, bool running)
{
    char path[SPEC+64], driver[32], text[8192];
    snprintf(driver, sizeof driver, "/%s.ko", j->dst.type);
    snprintf(path, sizeof path, "/lib/modules/%s/modules.builtin", kernel);
    bool found = load(path, list, LISTING) >= 0 && strstr(list, driver);
    int rc = command(list, LISTING, (char *const[]){"lsinitrd", "-k", (char *)kernel, NULL});
    if (!rc && !found && !strstr(list, driver)) rc = fail("no %s driver for %s", j->dst.type, kernel);
    if (!rc && running && j->grub && !strstr(list, "-fstest"))
        rc = fail("grub2-fstest is missing from the initramfs of %s", kernel);
    for (char *p = list; !rc && (p = strstr(p, "etc/cmdline.d/"));) {
        size_t n = strcspn(p, " \n");
        if (n > 14 && n < SPEC) {
            char name[SPEC];
            snprintf(name, sizeof name, "%.*s", (int)n, p);
            rc = capture(text, "lsinitrd", "-k", (char *)kernel, "-f", name) ||
                 check_arguments(text, j, name) ? -1 : 0;
        }
        p += n;
    }
    if (rc)
        return fail("kernel %s could not boot from %s. Prepare its initramfs, then retry:\n"
                    "  dracut --force --no-hostonly-cmdline --add-drivers %s "
                    "--add 'fsmorph fsmorphimage' --kver %s",
                    kernel, j->dst.type, j->dst.type, kernel);
    return 0;
}

static int check_kernels(const struct job *j)
{
    struct utsname host;
    glob_t found = {0};
    char *list = malloc(LISTING);
    bool running = false;
    int rc = !list || uname(&host) || glob("/lib/modules/*/modules.builtin", 0, NULL, &found) ? -1 : 0;
    for (size_t i = 0; !rc && i < found.gl_pathc; i++) {
        char kernel[SPEC], vmlinuz[SPEC+32], boot[SPEC+32];
        const char *start = found.gl_pathv[i] + strlen("/lib/modules/");
        snprintf(kernel, sizeof kernel, "%.*s", (int)strcspn(start, "/"), start);
        bool current = !strcmp(kernel, host.release);
        snprintf(vmlinuz, sizeof vmlinuz, "/lib/modules/%s/vmlinuz", kernel);
        snprintf(boot, sizeof boot, "/boot/vmlinuz-%s", kernel);
        // Leftover module directories without a kernel can never boot.
        if (!current && access(vmlinuz, F_OK) && access(boot, F_OK)) continue;
        running |= current;
        rc = check_image(j, kernel, list, current);
    }
    globfree(&found);
    free(list);
    if (!rc && !running) rc = fail("the running kernel is no longer installed. Reboot first");
    return rc;
}

// With kernels on the root filesystem the boot loader has to read it. GRUB's
// signed EFI image carries a fixed set of drivers. BIOS images embed only the
// driver of the filesystem they were installed on.
static int check_loader(struct job *j)
{
    struct stat root, boot;
    glob_t found = {0};
    if (stat("/", &root) || stat("/boot", &boot)) return fail("cannot inspect /boot: %m");
    bool kernels = !glob("/boot/vmlinuz-*", 0, NULL, &found);
    globfree(&found);
    if (root.st_dev != boot.st_dev || !kernels) return 0;
    if (access("/sys/firmware/efi", F_OK))
        return fail("/boot is on root and BIOS GRUB cannot be verified. Use a separate /boot");
    const char *marker = !strcmp(j->dst.type, "ext4") ? "not an ext2 filesystem" :
                         !strcmp(j->dst.type, "xfs") ? "not a XFS filesystem" :
                                                       "not a Btrfs filesystem";
    memset(&found, 0, sizeof found);
    glob("/boot/efi/EFI/*/grub*.efi", 0, NULL, &found);
    glob("/efi/EFI/*/grub*.efi", GLOB_APPEND, NULL, &found);
    char *image = malloc(LISTING);
    int rc = 0;
    if (!image || !found.gl_pathc) rc = fail("no GRUB EFI image found. Mount the EFI partition");
    for (size_t i = 0; image && !rc && i < found.gl_pathc; i++) {
        ssize_t n = load(found.gl_pathv[i], image, LISTING);
        if (n <= 0 || !memmem(image, n, marker, strlen(marker)))
            rc = fail("%s has no %s driver", found.gl_pathv[i], j->dst.type);
    }
    free(image);
    globfree(&found);
    j->grub = 1;
    return rc;
}

int boot_ready(struct job *j)
{
    char text[8192];
    if (load("/proc/cmdline", text, sizeof text) < 0) return fail("cannot read kernel command line");
    return check_arguments(text, j, "the kernel command line") || check_loader(j) ||
           check_kernels(j) ? -1 : 0;
}

// Read every boot file from the finished image with GRUB's own drivers.
int grub_reads(const char *device, const char *source)
{
    static const char *const names[] = {"vmlinuz-*", "initramfs-*", "initrd*", "grub2/grub.cfg",
                                        "grub/grub.cfg", "loader/entries/*.conf", NULL};
    char *tool = access("/usr/bin/grub2-fstest", X_OK) ? "grub-fstest" : "grub2-fstest";
    char root[32], pattern[SPEC];
    snprintf(root, sizeof root, "%s", strrchr(device, '/')+1);
    glob_t found = {0};
    for (int i = 0; names[i]; i++) {
        snprintf(pattern, sizeof pattern, "%s/boot/%s", source, names[i]);
        glob(pattern, i ? GLOB_APPEND : 0, NULL, &found);
    }
    int rc = found.gl_pathc ? 0 : fail("no boot files to verify");
    for (size_t i = 0; !rc && i < found.gl_pathc; i++) {
        struct stat st;
        char *path = found.gl_pathv[i], output[4096];
        if (lstat(path, &st)) rc = -1;
        else if (S_ISREG(st.st_mode))
            rc = capture(output, tool, "-r", root, (char *)device, "cmp", path+strlen(source), path);
    }
    globfree(&found);
    return rc ? fail("GRUB cannot read the boot files from the new filesystem") : 0;
}
