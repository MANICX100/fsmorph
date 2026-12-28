#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

#define VERSION "0.7.0"
#define MAX_TABLE 65536
#define SPEC 256
#define QUEUE "/run/initramfs/fsmorph.job"
#define BACKUP "fstab.fsmorph.bak"
#define ROOT "/fsmorph-root"
#define SRC "/fsmorph-source"
#define DST "/fsmorph-destination"
#define POOL_PREFIX "fsmorph_"
enum method { COPY, DIRECT, REWRITE };

struct volume {
    char type[8], spec[SPEC], path[SPEC], uuid[37], pool_id[32], partuuid[37];
    char scheme[16], ptype[40];
    uint64_t seq, bytes, start;
    dev_t dev;
    unsigned int sector;
    uint8_t fat_bits;
};

struct job {
    char version[16], point[SPEC];
    struct volume root, src, dst;
    uint8_t inplace, unlisted, sysroot, grub;
    uint64_t cluster;
    size_t preview;
    char before[MAX_TABLE], after[MAX_TABLE];
};

int fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
// While set, only the first failure is kept here instead of being printed.
extern char *first_failure;
#define run(...) command(NULL, 0, (char *const[]){__VA_ARGS__, NULL})
#define capture(buf, ...) command(buf, sizeof(buf), (char *const[]){__VA_ARGS__, NULL})
int command(char *out, size_t size, char *const args[]);
int read_table(const char *path, char *buf);
int prepare(struct job *job, const char *point, const char *type, const char *spec);
int commit_table(const char *dir, const struct job *job);
int copy_tree(const char *source, const char *dest);
bool empty_directory(const char *path);
int system_device(char device[SPEC], char type[SPEC]);
int select_target(const char *name, char path[SPEC]);
int blank_disk(struct volume *v, const char *name, bool clear);
int built(const char *path, const char *type, uint64_t cluster, char spec[SPEC]);
int make_target(struct volume *v, char *pool, uint64_t cluster, bool boot);
int device_plan(struct job *job, const char *type, const char *path);
int prepare_same(struct job *job, const char *point, const char *type, const char *saved);
int import_pool(const char *name);
int rewrite(struct job *job);
int open_source(const struct volume *v);
int attach(const struct volume *v, char *dir, bool ro);
int detach(const char *dir);
bool simple_tree(const struct volume *v, char *dir);
int check_fs(const struct volume *v);
int check_identity(const struct volume *v);
int root_table(const struct job *j, bool commit);
int pool_partition(const struct volume *v, char *path);
int transfer_image(int image, int device, uint64_t bytes);
int pin_devices(struct job *job);
int execute(struct job *job);
int schedule(struct job *job);
int queue_command(const char *cmd);

bool system_type(const char *type);
int boot_ready(struct job *j);
bool boot_pending(void);
void boot_describe(const char *type);
int boot_setup(struct job *j);
int boot_refresh(void);
int boot_entries(const char *root, const struct job *j);
int boot_menu(FILE *f, const char *uuid, const char *dataset, const char *args,
              char (*names)[SPEC], int count, const char *grub_dir);
int saved_uuid(char uuid[37]);
int grub_reads(const char *device, const char *source, const struct job *j);

const char *format_name(const char *type);
const char *mount_type(const char *type);
bool is_fat(const char *type);
bool is_ext(const char *type);
bool valid_partuuid(const char *id);
bool limited_metadata(const char *type);
bool supports_cluster_size(const char *type);
bool valid_id(const char *type, const char *id);
int cluster_size(const char *arg, uint64_t *size);
int geometry(const struct job *j, bool warn);
int format_image(const struct volume *v, uint64_t cluster);
int staged_identity(struct job *j, const char *path);
int copy_files(const char *source, const char *dest, const struct job *job);
