#ifndef CEV_CLI_PROC_H
#define CEV_CLI_PROC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

typedef struct CevArgv {
    char **items;
    size_t count;
    size_t cap;
    bool oom;
} CevArgv;

typedef struct CevProcOpts {
    bool quiet; /* Redirect stdout and stderr to NUL / /dev/null. */
} CevProcOpts;

typedef struct CevTempDir {
    char *dir_path;
    char **files;
    size_t file_count;
    size_t file_cap;
    bool active;
} CevTempDir;

void cev_argv_init(CevArgv *v);
void cev_argv_free(CevArgv *v);
bool cev_argv_push(CevArgv *v, const char *arg);
bool cev_argv_push_n(CevArgv *v, const char *arg, size_t len);
bool cev_argv_push_join(CevArgv *v, const char *a, const char *b);
bool cev_argv_push_cc_spec(CevArgv *v, const char *cc_spec);

bool cev_proc_file_exists_utf8(const char *path);
FILE *cev_proc_fopen_utf8(const char *path, const char *mode);
bool cev_proc_write_file_utf8(const char *path, const void *data, size_t len);
bool cev_proc_copy_file_utf8(const char *src_path, const char *dst_path);

void cev_temp_dir_init(CevTempDir *td);
bool cev_temp_dir_create(CevTempDir *td, const char *prefix);
const char *cev_temp_dir_add_file(CevTempDir *td, const char *filename);
void cev_temp_dir_cleanup(CevTempDir *td);

/* Execute argv directly without invoking a shell.
 * Returns true iff the child spawned, exited normally, and exited with code 0. */
bool cev_proc_run(const CevArgv *argv, const CevProcOpts *opts);

/* Execute argv directly without invoking a shell, capturing up to out_cap - 1 bytes
 * of stdout into out_buf (always NUL-terminated when out_cap > 0) and discarding stderr.
 * Returns true iff the child spawned, exited normally, and exited with code 0. */
bool cev_proc_capture_stdout(const CevArgv *argv, char *out_buf, size_t out_cap);

#endif
