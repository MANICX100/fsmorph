#include "fsmorph.h"

#include <errno.h>
#include <fcntl.h>
#include <libmount/libmount.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>
#include <uuid/uuid.h>

int read_table(const char *path, char *buf)
{
    FILE *f = fopen(path, "re");
    if (!f)
        return fail("cannot read %s: %m", path);
    size_t n = fread(buf, 1, MAX_TABLE, f);
    bool ok = !ferror(f) && n && n < MAX_TABLE && !memchr(buf, 0, n);
    fclose(f);
    if (!ok)
        return fail("empty, invalid or oversized fstab");
    buf[n] = 0;
    return 0;
}

static bool valid_spec(const char *type, const char *spec)
{
    if (!spec || strlen(spec) >= SPEC)
        return false;
    if (!strcmp(type, "zfs"))
        return strspn(spec, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
                            "0123456789_./-") == strlen(spec) &&
               spec[0] != '-' && spec[0] != '/' && strchr(spec, '/') &&
               spec[strlen(spec)-1] != '/' && !strstr(spec, "//");
    return !strncmp(spec, "UUID=", 5) && valid_id(type, spec + 5);
}

// The source may use any stable or device name. It is resolved and pinned to
// one mounted partition before scheduling.
static bool valid_source(const char *type, const char *spec)
{
    static const char *const tags[] = {"LABEL=", "PARTUUID=", "PARTLABEL=", "/dev/", NULL};
    if (strcmp(type, "zfs") && strlen(spec) < SPEC)
        for (int i = 0; tags[i]; i++)
            if (!strncmp(spec, tags[i], strlen(tags[i])))
                return spec[strlen(tags[i])] && !strpbrk(spec, "\"'");
    return valid_spec(type, spec);
}

static bool data_path(const char *s)
{
    static const char *const protected[] = {
        "/boot", "/dev", "/etc", "/usr", "/var", "/proc", "/sys", "/run",
        "/bin", "/sbin", "/lib", "/lib64", "/root", "/tmp", "/efi", NULL
    };
    if (!s || *s != '/' || strlen(s) >= SPEC || s[strlen(s)-1] == '/' ||
        strstr(s, "//") || strstr(s, "/.") || strpbrk(s, "\r\n\t"))
        return false;
    // Desktop sessions mount removable media here.
    if (!strncmp(s, "/run/media/", 11)) return true;
    for (int i = 0; protected[i]; i++) {
        size_t n = strlen(protected[i]);
        if (!strncmp(s, protected[i], n) && (!s[n] || s[n] == '/'))
            return false;
    }
    return true;
}

static bool generated_dataset(const char *spec)
{
    const size_t n = strlen(POOL_PREFIX);
    if (!spec || strncmp(spec, POOL_PREFIX, n)) return false;
    char id[37];
    size_t len = strcspn(spec+n, "/");
    if (len >= sizeof id || strcmp(spec+n+len, "/data")) return false;
    memcpy(id, spec+n, len);
    id[len] = 0;
    return valid_partuuid(id);
}

static int options(char *out, size_t size, char *opts, const char *from, const char *to,
                   const char *old, const char *dest, bool sysroot)
{
    char dependency[SPEC+64];
    snprintf(dependency, sizeof dependency, "x-systemd.requires=fsmorph-import@%.*s.service",
             (int)strcspn(old, "/"), old);
    const char *keep = ",defaults,rw,ro,nosuid,nodev,noexec,relatime,noatime,"
                       "strictatime,nodiratime,sync,dirsync,nofail,noauto,";
    out[0] = 0;
    while (opts) {
        char *opt = strsep(&opts, ",");
        char token[128];
        if (!*opt || snprintf(token, sizeof token, ",%s,", opt) >= (int)sizeof token)
            return fail("invalid mount option");
        if (!strcmp(from, "xfs") && (!strcmp(opt, "inode64") || !strcmp(opt, "attr2")))
            continue;
        if (!strcmp(from, "apfs") && !strcmp(opt, "readwrite")) continue;
        if (is_ext(from) && !is_ext(to) && !strcmp(opt, "errors=remount-ro")) continue;
        if (!strcmp(from, "zfs") && (!strcmp(opt, "x-systemd.requires=zfs-import.target") ||
                                     !strcmp(opt, dependency)))
            continue;
        if (!strstr(keep, token))
            return fail("review unsupported mount options before migrating");
        if (strlen(out) + strlen(opt) + 2 > size)
            return fail("options too long");
        if (*out)
            strcat(out, ",");
        strcat(out, opt);
    }
    if (!*out)
        strcpy(out, "defaults");
    if (!strcmp(to, "apfs") && mnt_optstr_get_option(out, "ro", NULL, NULL)) {
        if (strlen(out) + sizeof ",readwrite" > size) return fail("options too long");
        strcat(out, ",readwrite");
    }
    // The initramfs imports the pool of a system partition.
    if (!strcmp(to, "zfs") && !sysroot) {
        const char *dep = ",x-systemd.requires=zfs-import.target";
        if (generated_dataset(dest)) {
            snprintf(dependency, sizeof dependency, ",x-systemd.requires=fsmorph-import@%.*s.service",
                     (int)strcspn(dest, "/"), dest);
            dep = dependency;
        }
        if (strlen(out) + strlen(dep) >= size)
            return fail("options too long");
        strcat(out, dep);
    }
    return 0;
}

// Change just one record, retaining whitespace, comments and unrelated bytes.
int prepare(struct job *j, const char *point, const char *type, const char *spec)
{
    bool sysroot = j->sysroot && !strcmp(point, "/");
    if (!sysroot && !data_path(point))
        return fail("expected an absolute, non-system data mount point");
    if (!spec && strcmp(type, "btrfs"))
        return fail("in place only supports ext2, ext3 or ext4 to btrfs. Supply an existing destination");
    type = format_name(type);
    if (!type || (spec && !valid_spec(type, spec)))
        return fail("expected a supported filesystem and matching UUID or ZFS dataset");
    strcpy(j->point, point);
    j->inplace = !spec;
    char copy[MAX_TABLE], opts[1024], *cursor = copy, *fields[6] = {0};
    const char *from = NULL;
    strcpy(copy, j->before);
    size_t matches = 0;
    while (cursor) {
        char *p = strsep(&cursor, "\n");
        char *v[6];
        int n = 0;
        for (; n < 6; n++) {
            p += strspn(p, " \t");
            if (!*p || *p == '#')
                break;
            bool last = !p[strcspn(p, " \t")];
            v[n] = strsep(&p, " \t");
            if (last) {
                n++;
                break;
            }
        }
        if (!n)
            continue;
        if (n < 4)
            return fail("malformed fstab record");
        char *mp = mnt_unmangle(v[1]);
        if (!mp)
            return fail("invalid mount point");
        bool match = !strcmp(mp, point);
        bool nested = !strncmp(mp, point, strlen(point)) && mp[strlen(point)] == '/';
        free(mp);
        if (nested || (spec && !strcasecmp(v[0], spec) && !(match && sysroot)))
            return fail("nested mount or destination already in fstab");
        if (!match)
            continue;
        from = !strcmp(v[2], "vfat") ? "vfat" : format_name(v[2]);
        if (!from || n != 6 || (p && p[strspn(p, " \t")] && p[strspn(p, " \t")] != '#') ||
            !valid_source(from, v[0]) || strspn(v[4], "0123456789") != strlen(v[4]) ||
            strspn(v[5], "0123456789") != strlen(v[5]))
            return fail("need a six-field partition or legacy ZFS data mount");
        memcpy(fields, v, sizeof fields);
        matches++;
    }
    if (matches != 1)
        return fail("expected exactly one matching fstab mount");
    // A second record using the same UUID could mount the old volume again
    // or keep its now-invalid filesystem type after an in-place conversion.
    for (const char *p = j->before; *p;) {
        p += strspn(p, " \t");
        size_t len = strcspn(p, " \t\n");
        if (p - j->before != fields[0] - copy && len == strlen(fields[0]) &&
            !strncasecmp(p, fields[0], len))
            return fail("multiple fstab entries for the source");
        p += strcspn(p, "\n");
        if (*p) p++;
    }
    if (!strcmp(from, type))
        return fail("source and destination types must differ");
    if (!spec && !is_ext(from))
        return fail("in place only supports ext2, ext3 or ext4 to btrfs. Supply an existing destination");
    if (options(opts, sizeof opts, fields[3], from, type, fields[0], spec, sysroot))
        return -1;
    strcpy(j->src.spec, fields[0]);
    strcpy(j->src.type, from);
    strcpy(j->dst.spec, spec ? spec : fields[0]);
    strcpy(j->dst.type, type);
    j->preview = fields[0] - copy;

    const char *replacement[] = { j->dst.spec, fields[1], mount_type(type), opts, "0",
                                  !is_ext(type) ? "0" : sysroot ? "1" : "2" };
    size_t prev = 0, used = 0;
    for (int i = 0; i < 6; i++) {
        size_t pos = fields[i] - copy, len = strlen(replacement[i]);
        if (used + pos - prev + len >= MAX_TABLE)
            return fail("new fstab too long");
        memcpy(j->after + used, j->before + prev, pos - prev);
        used += pos - prev;
        memcpy(j->after + used, replacement[i], len);
        used += len;
        prev = pos + strcspn(j->before + pos, " \t\n");
    }
    if (used + strlen(j->before + prev) >= MAX_TABLE)
        return fail("new fstab too long");
    strcpy(j->after + used, j->before + prev);
    return 0;
}

// Some builders choose the final identifier. Re-render from the original
// fstab once the staged image has been probed, before touching the source.
int prepare_same(struct job *j, const char *point, const char *type, const char *saved)
{
    char spec[SPEC];
    bool direct = !saved;
    type = format_name(type);
    if (!type) return fail("unknown target format");
    if (!saved) {
        uuid_t id;
        char s[37];
        uuid_generate_random(id);
        uuid_unparse_lower(id, s);
        if (is_fat(type) || !strcmp(type, "exfat"))
            snprintf(spec, sizeof spec, "UUID=%.4s-%.4s", s, s+4);
        else if (!strcmp(type, "ntfs"))
            snprintf(spec, sizeof spec, "UUID=%.8s%.4s%.4s", s, s+9, s+14);
        else
            snprintf(spec, sizeof spec, !strcmp(type, "zfs") ? POOL_PREFIX "%s/data" : "UUID=%s", s);
        saved = spec;
    }
    if (prepare(j, point, type, saved)) return -1;
    if (!strcmp(type, "zfs") && !generated_dataset(saved))
        return fail("expected a partition-specific ZFS pool name");
    if (direct && is_ext(j->src.type) && !strcmp(type, "btrfs"))
        return prepare(j, point, type, NULL);
    j->inplace = REWRITE;
    return 0;
}

static int attributes(int old, int fresh, const struct stat *st)
{
    if (fchown(fresh, st->st_uid, st->st_gid) || fchmod(fresh, st->st_mode & 07777))
        return -1;
    char names[65536], value[65536];
    ssize_t n = flistxattr(old, names, sizeof names);
    if (n < 0)
        return -1;
    for (char *p = names; p < names+n; p += strlen(p)+1) {
        ssize_t len = fgetxattr(old, p, value, sizeof value);
        if (len < 0 || fsetxattr(fresh, p, value, len, 0))
            return -1;
    }
    return 0;
}

int commit_table(const char *dir, const struct job *j)
{
    int d = open(dir, O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    int old = openat(d, "fstab", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    struct stat st;
    char buf[MAX_TABLE];
    int fresh = -1, rc = -1;
    const char *tmp = ".fstab.fsmorph.new";
    if (old < 0 || fstat(old, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1 ||
        read(old, buf, sizeof buf) != (ssize_t)strlen(j->before) ||
        memcmp(buf, j->before, strlen(j->before))) {
        fail("fstab changed or unsafe. Refusing replacement");
        goto done;
    }
    fresh = openat(d, tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    size_t n = strlen(j->after);
    if (fresh < 0 || write(fresh, j->after, n) != (ssize_t)n ||
        attributes(old, fresh, &st) || fsync(fresh) ||
        linkat(d, "fstab", d, BACKUP, 0) || fsync(d) ||
        renameat(d, tmp, d, "fstab") || fsync(d)) {
        fail("fstab update failed: %m. Inspect fstab and " BACKUP);
        if (fresh >= 0)
            unlinkat(d, tmp, 0);
        goto done;
    }
    rc = 0;
done:
    if (fresh >= 0) close(fresh);
    if (old >= 0) close(old);
    if (d >= 0) close(d);
    return rc;
}
