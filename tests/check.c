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
    const char *types[] = {"xfs", "zfs", "ext4", "btrfs"};
    struct job j = {0};
    for (int i = 0; i < 4; i++)
        for (int k = 0; k < 4; k++) {
            if (i == k) continue;
            const char *src = i == 1 ? "old/data" : A;
            const char *dst = k == 1 ? "tank/data" : B;
            snprintf(j.before, MAX_TABLE, "# keep\n%s  /data\t%s nodev,noexec 0 0 # end\n",
                     src, types[i]);
            assert(!prepare(&j, "/data", types[k], dst));
            char expected[1024];
            snprintf(expected, sizeof expected, "# keep\n%s  /data\t%s nodev,noexec%s 0 %d # end\n",
                     dst, types[k], k == 1 ? ",x-systemd.requires=zfs-import.target" : "",
                     k == 2 ? 2 : 0);
            assert(!strcmp(j.after, expected));
            assert(!prepare_same(&j, "/data", types[k], NULL));
            if (i == 2 && k == 3) {
                assert(j.inplace == DIRECT && !strcmp(j.dst.spec, A));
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
        "LABEL=ambiguous /data xfs defaults 0 0", "bad", "", NULL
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
    puts("12 routes, in-place plan, refusal, atomic update, copy and cleanup checks passed");
}
