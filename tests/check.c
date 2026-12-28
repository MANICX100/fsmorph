#include "fsmorph.h"

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define A "UUID=e19dc586-210e-4e57-ba5f-617377d13299"
#define B "UUID=168181e3-82ee-49e1-9df1-b5692f468721"
#define RECORD A " /data xfs defaults 0 2\n"

static int descriptors(void)
{
    DIR *dir = opendir("/proc/self/fd");
    assert(dir);
    int count = 0;
    while (readdir(dir)) count++;
    closedir(dir);
    return count;
}

static void matrix(void)
{
    const char *types[] = {"xfs", "zfs", "ext4", "btrfs", "fat12", "fat16", "fat32",
                           "exfat", "ntfs", "hfsplus", "apfs", "ext2", "ext3", "f2fs"};
    const char *mounts[] = {"xfs", "zfs", "ext4", "btrfs", "vfat", "vfat", "vfat",
                            "exfat", "ntfs3", "hfsplus", "apfs", "ext2", "ext3", "f2fs"};
    const int count = sizeof types / sizeof types[0];
    struct job j = {0};
    for (int i = 0; i < count; i++)
        for (int k = 0; k < count; k++) {
            if (i == k) continue;
            const char *src = i == 1 ? "old/data" : i >= 4 && i <= 7 ? "UUID=ABCD-1234" :
                              i == 8 ? "UUID=0123456789ABCDEF" : A;
            const char *dst = k == 1 ? "tank/data" : k >= 4 && k <= 7 ? "UUID=DEAD-BEEF" :
                              k == 8 ? "UUID=FEDCBA9876543210" : B;
            snprintf(j.before, MAX_TABLE, "# keep\n%s  /data\t%s nodev,noexec 0 0 # end\n",
                     src, mounts[i]);
            assert(!prepare(&j, "/data", types[k], dst));
            char expected[1024];
            snprintf(expected, sizeof expected, "# keep\n%s  /data\t%s nodev,noexec%s 0 %d # end\n",
                     dst, mounts[k], k == 1 ? ",x-systemd.requires=zfs-import.target" :
                                     k == 10 ? ",readwrite" : "",
                     is_ext(types[k]) ? 2 : 0);
            assert(!strcmp(j.after, expected));
            assert(!prepare_same(&j, "/data", types[k], NULL));
            if (is_ext(types[i]) && k == 3) {
                assert(j.inplace == DIRECT && !strcmp(j.dst.spec, A));
                assert(!prepare_same(&j, "/data", "btrfs", B));
                assert(j.inplace == REWRITE && !strcmp(j.dst.spec, B));
            } else {
                assert(j.inplace == REWRITE && strcmp(j.dst.spec, src));
                struct job replay = {0};
                strcpy(replay.before, j.before);
                assert(!prepare_same(&replay, "/data", types[k], j.dst.spec));
                assert(!strcmp(j.after, replay.after));
                if (k == 1)
                    assert(strstr(j.after, "x-systemd.requires=fsmorph-import@fsmorph_"));
            }
        }
    strcpy(j.before, A " /my\\040disk ext4 defaults 1 2");
    assert(!prepare(&j, "/my disk", "btrfs", NULL) && j.inplace);
    assert(!strcmp(j.after, A " /my\\040disk btrfs defaults 0 0"));
    const char *bad[] = {
        RECORD RECORD, RECORD A " /other xfs defaults 0 0\n",
        RECORD "tank/data /old zfs defaults 0 0\n",
        RECORD "tmpfs /data/sub tmpfs defaults 0 0\n",
        A " /data xfs logdev=/dev/unknown 0 2", A " /data xfs rw 0",
        "LABEL= /data xfs defaults 0 0", "LABEL=\"x /data xfs defaults 0 0",
        "ID=ata-disk-part1 /data xfs defaults 0 0", "bad", "", NULL
    };
    for (int i = 0; bad[i]; i++) {
        strcpy(j.before, bad[i]);
        assert(prepare(&j, "/data", "zfs", "tank/data"));
    }
    strcpy(j.before, RECORD);
    assert(prepare(&j, "/data", "zfs", "pool/a;echo"));
    assert(prepare(&j, "/data", "zfs", NULL));
    assert(prepare(&j, "/data", "xfs", B));
    assert(prepare(&j, "/data", "btrfs", NULL));
    assert(prepare(&j, "/data", "ext4", A));
    assert(prepare(&j, "/", "zfs", "tank/data"));
}

// The menu must reach the old system when the pool is absent. Converting back
// must point the copied entries at the new filesystem and nothing else.
static void boot_files(void)
{
    char text[4096] = "", names[2][SPEC] = {"7.2.0", "6.18.1"};
    const char *id = &B[5];
    FILE *f = fmemopen(text, sizeof text, "w");
    assert(f && !boot_menu(f, id, "fsmorph_x/data", " 'quiet'", names, 2, "/boot/grub2") && !fclose(f));
    char *pool = strstr(text, "if search --no-floppy --label --set=root fsmorph_x; then\n");
    char *first = strstr(text, "linux /data@/boot/vmlinuz-7.2.0 root=zfs:fsmorph_x/data ro 'quiet'\n");
    char *second = strstr(text, "initrd /data@/boot/initramfs-6.18.1.img\n");
    char *old = strstr(text, "else\n  search --no-floppy --fs-uuid --set=root ");
    assert(pool && first > pool && second > first && old > second && strstr(old, id));
    assert(strstr(old, "configfile $prefix/grub.cfg\nfi\n"));
    f = fmemopen(text, sizeof text, "w");
    assert(f && !boot_menu(f, id, NULL, "", names, 0, "/boot/grub") && !fclose(f));
    assert(!strstr(text, "zfs") && !strstr(text, "\nif ") && !strstr(text, "fi\n"));
    f = fmemopen(text, sizeof text, "w");
    assert(f && boot_menu(f, id, "fsmorph_x/data", "", names, 0, "/boot/grub2") && !fclose(f));

    assert(!mkdir("copy", 0700) && !mkdir("copy/boot", 0700) && !mkdir("copy/boot/loader", 0700) &&
           !mkdir("copy/boot/loader/entries", 0700));
    const char *entry = "copy/boot/loader/entries/a.conf";
    f = fopen(entry, "w");
    assert(f && fputs("title A\noptions root=zfs:fsmorph_x/data ro root=zfs:other/data\n", f) >= 0 && !fclose(f));
    struct job back = {.src = {.type = "zfs", .spec = "fsmorph_x/data"}, .dst = {.type = "xfs", .spec = B}};
    assert(!boot_entries("copy", &back));
    f = fopen(entry, "r");
    size_t n = f ? fread(text, 1, sizeof text-1, f) : 0;
    text[n] = 0;
    assert(f && !fclose(f) && !strcmp(text, "title A\noptions root=" B " ro root=zfs:other/data\n"));
    assert(!unlink(entry) && !rmdir("copy/boot/loader/entries") && !rmdir("copy/boot/loader") &&
           !rmdir("copy/boot") && !rmdir("copy"));
}

static void partitions(void)
{
    const char *sources[] = {"LABEL=my\\040disk", "PARTUUID=1234abcd-05", "PARTLABEL=data",
                             "/dev/sdz5", "/dev/disk/by-id/ata-disk-part5", NULL};
    struct job j = {0};
    for (int i = 0; sources[i]; i++) {
        snprintf(j.before, MAX_TABLE, "%s /data ext3 defaults 0 2\n", sources[i]);
        assert(!prepare_same(&j, "/data", "f2fs", NULL) && j.inplace == REWRITE);
        assert(!strncmp(j.after, "UUID=", 5) && !strcmp(j.src.spec, sources[i]));
        assert(!prepare_same(&j, "/data", "btrfs", NULL) && j.inplace == DIRECT);
        assert(!strncmp(j.after, sources[i], strlen(sources[i])));
    }
    strcpy(j.before, A " /run/media/me/My\\040Stick xfs defaults 0 0\n");
    assert(!prepare_same(&j, "/run/media/me/My Stick", "ext4", NULL));
    assert(prepare_same(&j, "/run/data", "ext4", NULL) && prepare_same(&j, "/run/media", "ext4", NULL));
    strcpy(j.before, "PARTUUID=1234abcd-05 /data ext3 defaults 0 2\n");
    // Only an explicit system job may use the root mount. It keeps its UUID.
    struct job sys = {.before = "LABEL=os / ext4 errors=remount-ro 0 1\nUUID=ABCD-1234 /boot/efi vfat umask=0077 0 2\n"};
    assert(prepare_same(&sys, "/", "btrfs", B));
    sys.sysroot = 1;
    assert(!prepare_same(&sys, "/", "btrfs", B) && sys.inplace == REWRITE);
    assert(!strcmp(sys.after, B " / btrfs defaults 0 0\nUUID=ABCD-1234 /boot/efi vfat umask=0077 0 2\n"));
    strcpy(sys.before, B " / xfs defaults 0 0\n");
    assert(!prepare_same(&sys, "/", "ext4", B) && !strcmp(sys.after, B " / ext4 defaults 0 1\n"));
    assert(prepare_same(&sys, "/boot", "ext4", B));
    // The initramfs imports a system pool, so fstab names no import service.
    assert(!prepare_same(&sys, "/", "zfs", "fsmorph_1234abcd-05/data"));
    assert(!strcmp(sys.after, "fsmorph_1234abcd-05/data / zfs defaults 0 0\n"));
    strcpy(sys.before, sys.after);
    assert(!prepare_same(&sys, "/", "ext3", B) && !strcmp(sys.after, B " / ext3 defaults 0 1\n"));
    boot_files();
    // Destinations still need an unambiguous filesystem UUID.
    assert(prepare(&j, "/data", "xfs", "LABEL=data") && prepare(&j, "/data", "xfs", "/dev/sdz6"));
    assert(!prepare_same(&j, "/data", "zfs", "fsmorph_1234abcd-05/data"));
    assert(strstr(j.after, "x-systemd.requires=fsmorph-import@fsmorph_1234abcd-05.service"));
    assert(prepare_same(&j, "/data", "zfs", "fsmorph_00000000-05/data"));
    assert(prepare_same(&j, "/data", "zfs", "fsmorph_1234abcd-05/data/x"));
    const char *bad[] = {"", "1234abcd", "1234abcd-", "1234abcd-5", "1234abcg-05", "1234abcd-0/5",
                         "../../1234-05", "00000000-0000-0000-0000-000000000000", NULL};
    for (int i = 0; bad[i]; i++) assert(!valid_partuuid(bad[i]));
    assert(valid_partuuid("1234abcd-0a") && valid_partuuid(&A[5]));
}

static void formats(void)
{
    struct job j = {.before = RECORD};
    assert(!prepare_same(&j, "/data", "FAT32", NULL));
    j.src.bytes = UINT64_C(40) << 30;
    j.src.sector = 512;
    assert(!geometry(&j, true));
    assert(!cluster_size("64KiB", &j.cluster) && j.cluster == 65536 && !geometry(&j, true));
    assert(!cluster_size("1536", &j.cluster) && !geometry(&j, true));
    j.src.sector = 4096;
    assert(geometry(&j, false));
    j.cluster = j.src.bytes;
    assert(geometry(&j, false));
    assert(!cluster_size("2M", &j.cluster) && j.cluster == 2097152);
    assert(!prepare(&j, "/data", "exfat", "UUID=BEEF-ABCD") && geometry(&j, false));
    assert(prepare(&j, "/data", "exfat", "UUID=ABCD-XXXX"));
    assert(prepare(&j, "/data", "ntfs", "UUID=0123456789ABCDE"));
    assert(prepare(&j, "/data", "fat16", B));
    strcpy(j.before, A " /data apfs defaults,readwrite 0 0");
    assert(!prepare_same(&j, "/data", "HFS+", NULL) && !strstr(j.after, "readwrite"));
    strcpy(j.before, A " /data hfsplus ro 0 0");
    assert(!prepare_same(&j, "/data", "apfs", NULL) && !strstr(j.after, "readwrite"));
    strcpy(j.before, "UUID=ABCD-1234 /data vfat defaults 0 0");
    assert(!prepare_same(&j, "/data", "ntfs", NULL) && strstr(j.after, " ntfs3 "));
}

// Exercise the real formatter and probe on a private sparse regular file.
// The 40 GiB logical size is intentional. Only FAT metadata occupies space.
static void large_fat(void)
{
    struct job j = {.before = RECORD, .cluster = 65536};
    assert(!prepare_same(&j, "/data", "fat32", NULL));
    struct volume v = j.dst;
    strcpy(v.path, "image");
    v.sector = 512;
    v.bytes = UINT64_C(40) << 30;
    int fd = open(v.path, O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(fd >= 0 && !ftruncate(fd, v.bytes) && !close(fd));
    assert(!format_image(&v, j.cluster));
    assert(!staged_identity(&j, v.path) && strstr(j.after, j.dst.spec));
    assert(!check_fs(&v));
    j.cluster /= 2;
    assert(staged_identity(&j, v.path));
    j.cluster = 0;
    assert(!prepare_same(&j, "/data", "fat16", NULL));
    assert(staged_identity(&j, v.path));
    assert(!unlink(v.path));
}

// Exercise the destructive transfer only against private anonymous files.
static void image_test(void)
{
    FILE *image = tmpfile(), *disk = tmpfile();
    assert(image && disk);
    int in = fileno(image), out = fileno(disk);
    off_t len = 2097165;
    assert(pwrite(in, "end", 3, len-3) == 3);
    assert(pwrite(out, "old", 3, 1048576) == 3);
    assert(transfer_image(in, out, len+1));
    char buf[3];
    assert(pread(out, buf, 3, 1048576) == 3 && !memcmp(buf, "old", 3));
    assert(!transfer_image(in, out, len));
    assert(pread(out, buf, 3, 1048576) == 3 && !memcmp(buf, "\0\0\0", 3));
    assert(pread(out, buf, 3, len-3) == 3 && !memcmp(buf, "end", 3));
    assert(!fclose(image) && !fclose(disk));
}

static void fixture(const char *text)
{
    FILE *f = fopen("fstab", "w");
    assert(f && fputs(text, f) >= 0 && !fclose(f));
}

int main(void)
{
    char tmp[] = "/tmp/fsmorph.XXXXXXXX";
    assert(mkdtemp(tmp) && !chdir(tmp));
    matrix();
    struct job j = {0};
    char buf[MAX_TABLE];
    fixture(RECORD);
    int count = descriptors();
    partitions();
    formats();
    if (getenv("FSMORPH_TEST_FAT")) large_fat();
    image_test();
    for (int i = 0; i < 2000; i++) {
        assert(!read_table("fstab", j.before));
        assert(!prepare(&j, "/data", "zfs", "tank/data"));
    }
    fixture("# changed\n" RECORD);
    assert(commit_table(".", &j));
    assert(access(BACKUP, F_OK));
    fixture(RECORD);
    assert(!chmod("fstab", 0640));
    assert(!commit_table(".", &j));
    assert(!read_table(BACKUP, buf) && !strcmp(buf, j.before));
    assert(!read_table("fstab", buf) && !strcmp(buf, j.after));
    struct stat st;
    assert(!stat("fstab", &st) && (st.st_mode & 0777) == 0640);
    strcpy(j.before, j.after);
    assert(commit_table(".", &j)); // never overwrite backup
    assert(!access(BACKUP, F_OK) && access(".fstab.fsmorph.new", F_OK));
    assert(!mkdir("src", 0700) && !mkdir("dst", 0700));
    assert(!link("fstab", "src/item") && !link("src/item", "src/second"));
    assert(!symlink("item", "src/link"));
    assert(!copy_tree("src/", "dst/"));
    assert(copy_tree("src/", "dst/"));
    for (int i = 0; i < 20; i++) {
        assert(!capture(buf, "true"));
        assert(run("false"));
    }
    assert(!capture(buf, "printf", "%s", "done") && !strcmp(buf, "done"));
    char tiny[2];
    assert(capture(tiny, "printf", "%s", "too big"));
    assert(waitpid(-1, NULL, WNOHANG) < 0 && errno == ECHILD);
    assert(count == descriptors());
    const char *files[] = {"src/item","src/second","src/link","dst/item","dst/second",
                           "dst/link","fstab",BACKUP,NULL};
    for (int i = 0; files[i]; i++) assert(!unlink(files[i]));
    assert(!rmdir("src") && !rmdir("dst") && !chdir("/") && !rmdir(tmp));
    puts("182 routes, partition names, cluster sizes, refusal, atomic update, copy and cleanup checks passed");
}
