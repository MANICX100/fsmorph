#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

#define VERSION "0.1.0"
#define MAX_TABLE 65536
#define SPEC 256
#define QUEUE "/run/initramfs/fsmorph.job"
#define BACKUP "fstab.fsmorph.bak"

struct volume {
    char type[8], spec[SPEC], path[SPEC], uuid[37];
    uint64_t seq, bytes;
    dev_t dev;
};

struct job {
    char version[16], point[SPEC];
    struct volume root, src, dst;
    uint8_t inplace;
    size_t preview;
    char before[MAX_TABLE], after[MAX_TABLE];
};

int fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define run(...) command(NULL, 0, (char *const[]){__VA_ARGS__, NULL})
#define capture(buf, ...) command(buf, sizeof(buf), (char *const[]){__VA_ARGS__, NULL})
int command(char *out, size_t size, char *const args[]);
int read_table(const char *path, char *buf);
int prepare(struct job *job, const char *point, const char *type, const char *spec);
int commit_table(const char *dir, const struct job *job);
int copy_tree(const char *source, const char *dest);
int pin_devices(struct job *job);
int execute(const struct job *job);
int schedule(struct job *job);
int queue_command(const char *cmd);
