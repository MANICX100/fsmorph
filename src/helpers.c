#include "fsmorph.h"

#include <fts.h>
#include <limits.h>
#include <sys/xattr.h>
#include <dirent.h>
#include <stdarg.h>
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

// Use fixed executable names and argument vectors. Always drain and reap the child.
int command(char *out, size_t size, char *const args[])
{
    int fd[2];
    if (out && pipe2(fd, O_CLOEXEC))
        return fail("pipe: %m");
    pid_t child;
    posix_spawn_file_actions_t actions;
    int err = posix_spawn_file_actions_init(&actions);
    if (!err) {
        if (out)
            err = posix_spawn_file_actions_adddup2(&actions, fd[1], STDOUT_FILENO);
        if (!err)
            err = posix_spawnp(&child, args[0], &actions, NULL, args, environ);
        posix_spawn_file_actions_destroy(&actions);
    }
    if (out) close(fd[1]);
    if (err) {
        if (out) close(fd[0]);
        return fail("cannot start %s: %s", args[0], strerror(err));
    }
    bool error = false;
    if (out) {
        char chunk[4096];
        size_t used = 0;
        for (;;) {
            ssize_t n = read(fd[0], chunk, sizeof chunk);
            if (n < 0 && errno == EINTR) continue;
            if (!n) break;
            if (n < 0) {
                error = true;
                break;
            }
            if (used + n >= size) {
                error = true;
                continue;
            }
            memcpy(out+used, chunk, n);
            used += n;
        }
        close(fd[0]);
        out[used] = 0;
    }
    int status;
    while (waitpid(child, &status, 0) < 0)
        if (errno != EINTR) return fail("waitpid: %m");
    if (error || !WIFEXITED(status) || WEXITSTATUS(status))
        return fail("%s failed or produced unexpected output", args[0]);
    return 0;
}

static bool empty(int fd, bool allow_lost)
{
    if (fd < 0) return false;
    DIR *dir = fdopendir(fd);
    if (!dir) {
        close(fd);
        return false;
    }
    bool ok = false;
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(dir);
        if (!e) {
            ok = !errno;
            break;
        }
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (allow_lost && !strcmp(e->d_name, "lost+found") &&
            empty(openat(fd, e->d_name, O_DIRECTORY | O_NOFOLLOW), false)) continue;
        break;
    }
    closedir(dir);
    return ok;
}

// XFS exposes internal ACL storage as trusted attributes. Transfer the
// portable ACL with -A, never the redundant XFS-specific representation.
#define COPY_ARGS "rsync", flags, "--numeric-ids", \
                  limited ? "--modify-window=2" : "--modify-window=0", \
                  "--filter=-x system.*", "--filter=-x trusted.SGI_ACL_FILE", \
                  extra

static bool selinux_active(void)
{
    char line[128];
    bool found = false;
    FILE *f = fopen("/proc/filesystems", "re");
    while (f && !found && fgets(line, sizeof line, f))
        found = strstr(line, "selinuxfs");
    if (f) fclose(f);
    return found;
}

// SELinux never allows a label to be removed, so rsync cannot reproduce an
// unlabelled file such as lost+found. Copy or compare the labels that exist.
static int labels(const char *source, const char *dest, bool set)
{
    char *roots[] = {(char *)source, NULL};
    size_t skip = strlen(source);
    FTS *tree = fts_open(roots, FTS_PHYSICAL | FTS_XDEV | FTS_NOCHDIR, NULL);
    if (!tree) return fail("cannot read labels: %m");
    int rc = 0;
    FTSENT *e;
    while (!rc && (errno = 0, e = fts_read(tree))) {
        char path[PATH_MAX], names[4096], want[1024], have[1024];
        if (e->fts_info == FTS_DP) continue;
        if (e->fts_info == FTS_DNR || e->fts_info == FTS_ERR || e->fts_info == FTS_NS) {
            errno = e->fts_errno;
            rc = fail("cannot read %s: %m", e->fts_path);
            break;
        }
        ssize_t n = llistxattr(e->fts_path, names, sizeof names);
        bool labelled = n < 0 && errno == ERANGE;
        for (char *p = names; n > 0 && p < names + n; p += strlen(p) + 1)
            labelled |= !strcmp(p, "security.selinux");
        if (!labelled) {
            if (n < 0 && errno != ENOTSUP) rc = fail("labels of %s: %m", e->fts_path);
            continue;
        }
        n = lgetxattr(e->fts_path, "security.selinux", want, sizeof want);
        if (n < 0 && errno == ENODATA) continue;
        if (n < 0 || snprintf(path, sizeof path, "%s/%s", dest, e->fts_path + skip) >= (int)sizeof path) {
            rc = fail("cannot read the label of %s", e->fts_path);
            break;
        }
        ssize_t m = lgetxattr(path, "security.selinux", have, sizeof have);
        if (m == n && !memcmp(want, have, n)) continue;
        if (!set || lsetxattr(path, "security.selinux", want, n, 0))
            rc = fail("label of %s was not reproduced", e->fts_path);
    }
    if (!rc && errno) rc = fail("cannot read labels: %m");
    fts_close(tree);
    return rc;
}

int copy_files(const char *source, const char *dest, const struct job *job)
{
    bool limited = job && limited_metadata(job->dst.type);
    bool no_xattrs = job && (!strcmp(job->src.type, "hfsplus") ||
                             !strcmp(job->dst.type, "hfsplus") || !strcmp(job->src.type, "ntfs"));
    char *flags = limited ? "-rltDxO" : no_xattrs ? "-aHSx" : "-aHAXSx";
    bool relabel = !limited && !no_xattrs && selinux_active();
    char *extra = relabel ? "--filter=-x security.selinux" : "--filter=-x trusted.SGI_ACL_DEFAULT";
    if (!empty(open(dest, O_DIRECTORY | O_NOFOLLOW), true))
        return fail("destination must be empty");
    if (run(COPY_ARGS, "--", (char *)source, (char *)dest) ||
        (relabel && labels(source, dest, true)))
        return -1;
    int fd = open(dest, O_DIRECTORY | O_NOFOLLOW);
    if (fd < 0) return fail("destination: %m");
    int rc = syncfs(fd);
    close(fd);
    if (rc) return fail("destination sync failed");
    char changes[4096] = "";
    if (capture(changes, COPY_ARGS, "--dry-run",
                "--checksum", "--itemize-changes", "--", (char *)source, (char *)dest)
        || *changes) {
        fprintf(stderr, "Differences found by rsync\n%s", changes);
        return fail("copy verification failed. Keeping original fstab");
    }
    if (relabel && labels(source, dest, false)) return -1;
    // Two distinct names can resolve to one file on a case-insensitive
    // destination, even when both checksums agree. Compare names in reverse
    // against the original directory entries. This is always a dry run.
    if (job && supports_cluster_size(job->dst.type) &&
        (capture(changes, "rsync", "--dry-run", "-rlDx", "--delete", "--ignore-existing",
                 "--itemize-changes", "--", (char *)dest, (char *)source) || *changes))
        return fail("destination cannot reproduce the original file names");
    return 0;
}

int copy_tree(const char *source, const char *dest)
{
    return copy_files(source, dest, NULL);
}

char *first_failure;

int fail(const char *fmt, ...)
{
    int saved = errno;
    va_list ap;
    va_start(ap, fmt);
    if (first_failure) {
        if (!*first_failure) vsnprintf(first_failure, 2*SPEC, fmt, ap);
        va_end(ap);
        return -1;
    }
    fputs("fsmorph: ", stderr);
    errno = saved;
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    return -1;
}

bool empty_directory(const char *path)
{
    return empty(open(path, O_DIRECTORY | O_NOFOLLOW), false);
}
