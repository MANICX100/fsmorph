#include "fsmorph.h"

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <uuid/uuid.h>

const char *format_name(const char *type)
{
    static const char *const types[] = {
        "xfs", "zfs", "ext4", "btrfs", "fat12", "fat16", "fat32",
        "ntfs", "exfat", "hfsplus", "apfs", "ext2", "ext3", "f2fs", NULL
    };
    for (int i = 0; types[i]; i++)
        if (!strcasecmp(type, types[i])) return types[i];
    if (!strcasecmp(type, "hfs+")) return "hfsplus";
    if (!strcmp(type, "ntfs3")) return "ntfs";
    return NULL;
}

bool is_fat(const char *type)
{
    return !strcmp(type, "fat12") || !strcmp(type, "fat16") ||
           !strcmp(type, "fat32") || !strcmp(type, "vfat");
}

bool is_ext(const char *type)
{
    return !strncmp(type, "ext", 3);
}

const char *mount_type(const char *type)
{
    if (is_fat(type)) return "vfat";
    return !strcmp(type, "ntfs") ? "ntfs3" : type;
}

bool limited_metadata(const char *type)
{
    return is_fat(type) || !strcmp(type, "exfat") || !strcmp(type, "ntfs");
}

bool supports_cluster_size(const char *type)
{
    return limited_metadata(type) || !strcmp(type, "hfsplus") || !strcmp(type, "apfs");
}

bool valid_id(const char *type, const char *id)
{
    const char *hex = "0123456789abcdefABCDEF";
    if (is_fat(type) || !strcmp(type, "exfat"))
        return strlen(id) == 9 && strspn(id, hex) == 4 && id[4] == '-' &&
               strspn(id+5, hex) == 4 && strcmp(id, "0000-0000");
    if (!strcmp(type, "ntfs"))
        return strlen(id) == 16 && strspn(id, hex) == 16 && strcmp(id, "0000000000000000");
    uuid_t uuid;
    return !uuid_parse(id, uuid) && !uuid_is_null(uuid);
}

// GPT entries have a UUID. MBR entries, including logical partitions, use the
// disk signature and partition number. A zero signature identifies nothing.
bool valid_partuuid(const char *id)
{
    const char *hex = "0123456789abcdef";
    size_t n = strlen(id);
    uuid_t uuid;
    if (n == 36) return !uuid_parse(id, uuid) && !uuid_is_null(uuid);
    return (n == 11 || n == 12) && strspn(id, hex) == 8 && id[8] == '-' &&
           strspn(id+9, hex) == n-9 && strncmp(id, "00000000", 8);
}

int cluster_size(const char *arg, uint64_t *size)
{
    char *end;
    errno = 0;
    unsigned long long n = strtoull(arg, &end, 10);
    uint64_t unit = 1;
    if (!strcasecmp(end, "k") || !strcasecmp(end, "kib")) unit = 1024;
    else if (!strcasecmp(end, "m") || !strcasecmp(end, "mib")) unit = 1024*1024;
    else if (*end && strcasecmp(end, "b")) return fail("use bytes, KiB or MiB for cluster size");
    if (*arg < '0' || *arg > '9' || errno || !n || n > UINT64_MAX / unit)
        return fail("invalid cluster size");
    *size = n * unit;
    return 0;
}

int geometry(const struct job *j, bool warn)
{
    const char *type = j->dst.type;
    uint64_t size = j->cluster;
    if (size && (j->inplace != REWRITE || !supports_cluster_size(type)))
        return fail("--cluster-size requires a new FAT, exFAT, NTFS, HFS+ or APFS image");
    if (size && ((size % 512) || (j->src.sector && size % j->src.sector) ||
                 (j->src.bytes && size >= j->src.bytes)))
        return fail("a cluster must fit alongside metadata and contain whole logical sectors");
    if (!warn) return 0;
    if (size && ((size & (size-1)) || size > 32768 ||
                 (!strcmp(type, "apfs") && size != 4096)))
        fprintf(stderr, "Warning: %" PRIu64 " byte clusters may be unsupported by the formatter, "
                "driver or other systems. No size will be substituted.\n", size);
    if (!strcmp(type, "fat32") && j->src.bytes > (UINT64_C(32) << 30))
        fputs("Warning: FAT32 beyond 32 GiB may be incompatible with some tools.\n", stderr);
    if (limited_metadata(type))
        fputs("Warning: ownership, permissions, ACLs, xattrs, hard links and timestamp precision "
              "may be lost. Unsupported files or names can stop the copy.\n", stderr);
    if (!strcmp(type, "hfsplus") || !strcmp(j->src.type, "hfsplus") || !strcmp(j->src.type, "ntfs"))
        fputs("Warning: extended attributes and ACLs will not be copied.\n", stderr);
    if (!strcmp(type, "apfs") || !strcmp(j->src.type, "apfs"))
        fputs("Warning: Linux APFS writes are experimental and may corrupt data. "
              "Snapshots are not copied.\n", stderr);
    return 0;
}

// Only a new loop image or a verified blank disk is passed to the builder. The
// FAT and NTFS flags permit a device without partitions. Let it decide which
// nonstandard layouts it can encode, and verify the result before transfer.
int format_image(const struct volume *v, uint64_t cluster)
{
    char *path = (char *)v->path;
    char size[32];
    snprintf(size, sizeof size, "%" PRIu64, cluster);
    if (is_fat(v->type)) {
        char sector[16];
        unsigned int logical = v->sector;
        if (!logical) return fail("unknown sector size");
        // FAT can use a larger logical sector than the underlying device.
        // Its BPB has 32 bits for sector count and one byte for cluster sectors.
        uint64_t max_sectors = UINT32_MAX;
        if (!cluster && !strcmp(v->type, "fat12")) max_sectors = 4084 * 128;
        if (!cluster && !strcmp(v->type, "fat16")) max_sectors = 65524 * 128;
        while (logical < 32768 && (v->bytes / logical > max_sectors ||
               cluster / logical > 128) && !(cluster % (2*logical)))
            logical *= 2;
        snprintf(sector, sizeof sector, "%u", logical);
        snprintf(size, sizeof size, "%" PRIu64, cluster / logical);
        char *bits = (char *)v->type + 3;
        // Newer builders add an MBR to a whole disk unless told otherwise. Older
        // ones reject the option before opening the device.
        if (!(cluster ? run("mkfs.fat", "--mbr=n", "-I", "-F", bits, "-S", sector, "-s", size, path) :
                        run("mkfs.fat", "--mbr=n", "-I", "-F", bits, "-S", sector, path))) return 0;
        return cluster ? run("mkfs.fat", "-I", "-F", bits, "-S", sector, "-s", size, path) :
                         run("mkfs.fat", "-I", "-F", bits, "-S", sector, path);
    }
    if (!strcmp(v->type, "exfat") &&
        !(cluster ? run("mkfs.exfat", "-P", "none", "-c", size, path) :
                    run("mkfs.exfat", "-P", "none", path))) return 0;
    if (!strcmp(v->type, "exfat"))
        return cluster ? run("mkfs.exfat", "-c", size, path) : run("mkfs.exfat", path);
    if (!strcmp(v->type, "ntfs"))
        return cluster ? run("mkfs.ntfs", "-F", "-Q", "-c", size, path) :
                         run("mkfs.ntfs", "-F", "-Q", path);
    if (!strcmp(v->type, "hfsplus"))
        return cluster ? run("mkfs.hfsplus", "-b", size, path) : run("mkfs.hfsplus", path);
    if (!strcmp(v->type, "apfs"))
        return run("mkapfs", "-U", (char *)v->spec+5, path);
    return fail("unknown target format");
}
