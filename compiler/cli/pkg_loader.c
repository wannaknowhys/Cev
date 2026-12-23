#if defined(_WIN32) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS
#endif

#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#endif

#include "pkg_loader.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dirent.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

static char *dup_cstr(const char *s) {
    if (s == NULL) return NULL;
    size_t n = strlen(s);
    char *p = malloc(n + 1u);
    if (p == NULL) return NULL;
    memcpy(p, s, n + 1u);
    return p;
}

static char *read_file_bytes(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (f == NULL) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long sz = ftell(f);
    if (sz < 0) {
        fclose(f);
        return NULL;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    char *buf = malloc((size_t)sz + 1u);
    if (buf == NULL) {
        fclose(f);
        return NULL;
    }
    size_t got = (sz > 0) ? fread(buf, 1u, (size_t)sz, f) : 0u;
    fclose(f);
    if (got != (size_t)sz) {
        free(buf);
        return NULL;
    }
    buf[got] = '\0';
    *out_len = got;
    return buf;
}

bool cev_pkg_is_dir(const char *path) {
    if (path == NULL || path[0] == '\0') return false;
#if defined(_WIN32)
    DWORD attr = GetFileAttributesA(path);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0u;
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

bool cev_pkg_file_exists(const char *path) {
    if (path == NULL || path[0] == '\0') return false;
#if defined(_WIN32)
    DWORD attr = GetFileAttributesA(path);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0u;
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
#endif
}

bool cev_pkg_canonical_dir(const char *path, char *out, size_t out_cap) {
    if (path == NULL || out == NULL || out_cap == 0u) return false;
#if defined(_WIN32)
    char tmp[4096];
    DWORD n = GetFullPathNameA(path, (DWORD)sizeof(tmp), tmp, NULL);
    if (n == 0u || n >= sizeof(tmp)) return false;
    for (DWORD i = 0u; i < n; i++) {
        if (tmp[i] == '\\') tmp[i] = '/';
    }
    if (n >= 2u && tmp[1] == ':') {
        tmp[0] = (char)tolower((unsigned char)tmp[0]);
    }
    while (n > 1u && tmp[n - 1u] == '/' && !(n == 3u && tmp[1] == ':')) {
        tmp[--n] = '\0';
    }
    if ((size_t)n + 1u > out_cap) return false;
    memcpy(out, tmp, (size_t)n + 1u);
    return true;
#else
    char resolved[PATH_MAX];
    if (realpath(path, resolved) == NULL) return false;
    size_t n = strlen(resolved);
    if (n + 1u > out_cap) return false;
    memcpy(out, resolved, n + 1u);
    return true;
#endif
}

bool cev_pkg_dirname(const char *path, char *out, size_t out_cap) {
    if (path == NULL || out == NULL || out_cap == 0u) return false;
    const char *last_sep = NULL;
    for (const char *p = path; *p != '\0'; p++) {
        if (*p == '/' || *p == '\\') last_sep = p;
    }
    char dir_buf[4096];
    if (last_sep == NULL) {
        snprintf(dir_buf, sizeof(dir_buf), ".");
    } else if (last_sep == path) {
        snprintf(dir_buf, sizeof(dir_buf), "/");
    } else {
        size_t len = (size_t)(last_sep - path);
        if (len >= sizeof(dir_buf)) return false;
        memcpy(dir_buf, path, len);
        dir_buf[len] = '\0';
    }
    if (cev_pkg_canonical_dir(dir_buf, out, out_cap)) {
        return true;
    }
    size_t len = strlen(dir_buf);
    if (len + 1u > out_cap) return false;
    memcpy(out, dir_buf, len + 1u);
    return true;
}

static bool has_suffix(const char *str, size_t len, const char *suf) {
    size_t slen = strlen(suf);
    if (len < slen) return false;
    return memcmp(str + len - slen, suf, slen) == 0;
}

static bool file_matches_host_platform(const char *filename) {
    size_t len = strlen(filename);
    if (len <= 4u || !has_suffix(filename, len, ".cev")) {
        return false;
    }
    size_t stem_len = len - 4u;

    if (has_suffix(filename, stem_len, "_linux")) {
#if defined(__linux__)
        return true;
#else
        return false;
#endif
    }
    if (has_suffix(filename, stem_len, "_win32")) {
#if defined(_WIN32)
        return true;
#else
        return false;
#endif
    }
    if (has_suffix(filename, stem_len, "_posix")) {
#if !defined(_WIN32)
        return true;
#else
        return false;
#endif
    }
    if (has_suffix(filename, stem_len, "_macos") || has_suffix(filename, stem_len, "_darwin")) {
#if defined(__APPLE__)
        return true;
#else
        return false;
#endif
    }
    return true;
}

static int cmp_cstr_ptr(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

static bool parse_cev_pkg_manifest(const char *manifest_path,
                                   char *out_name,
                                   size_t name_cap,
                                   char *err_buf,
                                   size_t err_cap) {
    size_t len = 0u;
    char *text = read_file_bytes(manifest_path, &len);
    if (text == NULL) {
        snprintf(err_buf, err_cap, "missing 'cev.pkg' manifest at '%s'", manifest_path);
        return false;
    }

    bool found_name = false;
    size_t pos = 0u;
    unsigned line_no = 1u;
    while (pos < len) {
        size_t line_start = pos;
        while (pos < len && text[pos] != '\n') pos++;
        size_t line_end = pos;
        if (pos < len && text[pos] == '\n') pos++;
        if (line_end > line_start && text[line_end - 1u] == '\r') line_end--;

        const char *p = text + line_start;
        const char *end = text + line_end;
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        if (p == end || *p == '#' || (p + 1 < end && p[0] == '/' && p[1] == '/')) {
            line_no++;
            continue;
        }

        const char *kstart = p;
        while (p < end && (isalnum((unsigned char)*p) || *p == '_' || *p == '-')) p++;
        size_t klen = (size_t)(p - kstart);
        if (klen == 0u) {
            snprintf(err_buf, err_cap, "invalid syntax in '%s' line %u: expected key", manifest_path, line_no);
            free(text);
            return false;
        }
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        if (p >= end || *p != '=') {
            snprintf(err_buf, err_cap, "invalid syntax in '%s' line %u: expected '='", manifest_path, line_no);
            free(text);
            return false;
        }
        p++;
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        if (p >= end || *p != '"') {
            snprintf(err_buf, err_cap, "invalid syntax in '%s' line %u: expected quoted string value", manifest_path, line_no);
            free(text);
            return false;
        }
        p++;
        const char *vstart = p;
        while (p < end && *p != '"') p++;
        if (p >= end || *p != '"') {
            snprintf(err_buf, err_cap, "invalid syntax in '%s' line %u: unterminated string", manifest_path, line_no);
            free(text);
            return false;
        }
        size_t vlen = (size_t)(p - vstart);
        p++;
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        if (p < end && *p != '#' && !(p + 1 < end && p[0] == '/' && p[1] == '/')) {
            snprintf(err_buf, err_cap, "invalid syntax in '%s' line %u: unexpected trailing characters", manifest_path, line_no);
            free(text);
            return false;
        }

        if (klen == 4u && memcmp(kstart, "name", 4u) == 0) {
            if (vlen == 0u) {
                snprintf(err_buf, err_cap, "invalid 'cev.pkg': 'name' cannot be empty");
                free(text);
                return false;
            }
            if (vlen + 1u > name_cap) {
                snprintf(err_buf, err_cap, "invalid 'cev.pkg': 'name' too long");
                free(text);
                return false;
            }
            memcpy(out_name, vstart, vlen);
            out_name[vlen] = '\0';
            found_name = true;
        }
        line_no++;
    }

    free(text);
    if (!found_name) {
        snprintf(err_buf, err_cap, "invalid '%s': missing required 'name = \"...\"' field", manifest_path);
        return false;
    }
    return true;
}

void cev_owned_pkg_free(CevOwnedPkg *pkg) {
    if (pkg == NULL) return;
    free(pkg->pkg_name);
    free(pkg->canonical_dir);
    for (size_t i = 0u; i < pkg->file_count; i++) {
        free(pkg->files[i].filename);
        free(pkg->files[i].src);
    }
    free(pkg->files);
    memset(pkg, 0, sizeof(*pkg));
}

bool cev_pkg_load_dir(const char *dir_path,
                      CevOwnedPkg *out_pkg,
                      char *err_buf,
                      size_t err_cap) {
    memset(out_pkg, 0, sizeof(*out_pkg));
    if (!cev_pkg_is_dir(dir_path)) {
        snprintf(err_buf, err_cap, "package directory not found: '%s'", dir_path);
        return false;
    }

    char canon[4096];
    if (!cev_pkg_canonical_dir(dir_path, canon, sizeof(canon))) {
        snprintf(err_buf, err_cap, "failed to canonicalize directory '%s'", dir_path);
        return false;
    }

    char manifest_path[4096];
    snprintf(manifest_path, sizeof(manifest_path), "%s/cev.pkg", canon);
    char pkg_name[256];
    if (!parse_cev_pkg_manifest(manifest_path, pkg_name, sizeof(pkg_name), err_buf, err_cap)) {
        return false;
    }

    char **names = NULL;
    size_t name_count = 0u;
    size_t name_cap = 0u;

#if defined(_WIN32)
    char pattern[4096];
    snprintf(pattern, sizeof(pattern), "%s/*.cev", canon);
    WIN32_FIND_DATAA fdata;
    HANDLE h = FindFirstFileA(pattern, &fdata);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if ((fdata.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u) continue;
            if (!file_matches_host_platform(fdata.cFileName)) continue;
            if (name_count == name_cap) {
                size_t nc = name_cap == 0u ? 8u : name_cap * 2u;
                char **nn = realloc(names, nc * sizeof(char *));
                if (nn == NULL) {
                    FindClose(h);
                    goto oom;
                }
                names = nn;
                name_cap = nc;
            }
            names[name_count] = dup_cstr(fdata.cFileName);
            if (names[name_count] == NULL) {
                FindClose(h);
                goto oom;
            }
            name_count++;
        } while (FindNextFileA(h, &fdata));
        FindClose(h);
    }
#else
    DIR *dp = opendir(canon);
    if (dp == NULL) {
        snprintf(err_buf, err_cap, "failed to open package directory '%s'", canon);
        return false;
    }
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (!file_matches_host_platform(de->d_name)) continue;
        char full[4096];
        snprintf(full, sizeof(full), "%s/%s", canon, de->d_name);
        if (!cev_pkg_file_exists(full)) continue;
        if (name_count == name_cap) {
            size_t nc = name_cap == 0u ? 8u : name_cap * 2u;
            char **nn = realloc(names, nc * sizeof(char *));
            if (nn == NULL) {
                closedir(dp);
                goto oom;
            }
            names = nn;
            name_cap = nc;
        }
        names[name_count] = dup_cstr(de->d_name);
        if (names[name_count] == NULL) {
            closedir(dp);
            goto oom;
        }
        name_count++;
    }
    closedir(dp);
#endif

    if (name_count > 1u) {
        qsort(names, name_count, sizeof(char *), cmp_cstr_ptr);
    }

    out_pkg->pkg_name = dup_cstr(pkg_name);
    out_pkg->canonical_dir = dup_cstr(canon);
    if (out_pkg->pkg_name == NULL || out_pkg->canonical_dir == NULL) {
        goto oom;
    }

    if (name_count > 0u) {
        out_pkg->files = calloc(name_count, sizeof(CevOwnedSourceFile));
        if (out_pkg->files == NULL) goto oom;
        for (size_t i = 0u; i < name_count; i++) {
            char full[4096];
            snprintf(full, sizeof(full), "%s/%s", canon, names[i]);
            size_t flen = 0u;
            char *fsrc = read_file_bytes(full, &flen);
            if (fsrc == NULL) {
                snprintf(err_buf, err_cap, "failed to read source file '%s'", full);
                for (size_t j = 0u; j < name_count; j++) free(names[j]);
                free(names);
                cev_owned_pkg_free(out_pkg);
                return false;
            }
            out_pkg->files[i].filename = dup_cstr(full);
            out_pkg->files[i].src = fsrc;
            out_pkg->files[i].src_len = flen;
            out_pkg->file_count++;
            if (out_pkg->files[i].filename == NULL) goto oom;
        }
    }

    for (size_t j = 0u; j < name_count; j++) free(names[j]);
    free(names);
    return true;

oom:
    for (size_t j = 0u; j < name_count; j++) free(names[j]);
    free(names);
    cev_owned_pkg_free(out_pkg);
    snprintf(err_buf, err_cap, "out of memory while loading package");
    return false;
}

void cev_pkg_loader_init(CevPkgLoaderCtx *ctx, const char *argv0, const char *std_dir_override) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->argv0 = argv0;
    ctx->std_dir_override = std_dir_override;
}

void cev_pkg_loader_destroy(CevPkgLoaderCtx *ctx) {
    if (ctx == NULL) return;
    cev_owned_pkg_free(&ctx->scratch);
    free(ctx->scratch_views);
    ctx->scratch_views = NULL;
}

bool cev_pkg_loader_cb(void *vctx,
                       const char *from_dir,
                       CevStr spec,
                       CevLoadedPkg *out_pkg,
                       char *err_buf,
                       size_t err_cap) {
    CevPkgLoaderCtx *ctx = (CevPkgLoaderCtx *)vctx;
    cev_owned_pkg_free(&ctx->scratch);
    free(ctx->scratch_views);
    ctx->scratch_views = NULL;

    char spec_cstr[1024];
    if (spec.len == 0u || spec.len >= sizeof(spec_cstr)) {
        snprintf(err_buf, err_cap, "invalid import specifier length");
        return false;
    }
    memcpy(spec_cstr, spec.ptr, spec.len);
    spec_cstr[spec.len] = '\0';

    char target_dir[4096];
    target_dir[0] = '\0';

    if (strncmp(spec_cstr, "./", 2u) == 0 || strncmp(spec_cstr, "../", 3u) == 0) {
        if (from_dir == NULL || from_dir[0] == '\0') {
            snprintf(err_buf, err_cap, "cannot resolve relative import '%s' without base directory", spec_cstr);
            return false;
        }
        snprintf(target_dir, sizeof(target_dir), "%s/%s", from_dir, spec_cstr);
    } else if (strncmp(spec_cstr, "std/", 4u) == 0) {
        const char *sub = spec_cstr + 4;
        char cand[4096];
        bool found = false;
        if (ctx->std_dir_override != NULL && ctx->std_dir_override[0] != '\0') {
            snprintf(cand, sizeof(cand), "%s/%s", ctx->std_dir_override, sub);
            if (cev_pkg_is_dir(cand)) {
                snprintf(target_dir, sizeof(target_dir), "%s", cand);
                found = true;
            }
        }
        if (!found) {
            snprintf(cand, sizeof(cand), "std/%s", sub);
            if (cev_pkg_is_dir(cand)) {
                snprintf(target_dir, sizeof(target_dir), "%s", cand);
                found = true;
            }
        }
        if (!found && ctx->argv0 != NULL && ctx->argv0[0] != '\0') {
            char exe_dir[4096];
            if (cev_pkg_dirname(ctx->argv0, exe_dir, sizeof(exe_dir))) {
                snprintf(cand, sizeof(cand), "%s/../std/%s", exe_dir, sub);
                if (cev_pkg_is_dir(cand)) {
                    snprintf(target_dir, sizeof(target_dir), "%s", cand);
                    found = true;
                }
                if (!found) {
                    snprintf(cand, sizeof(cand), "%s/std/%s", exe_dir, sub);
                    if (cev_pkg_is_dir(cand)) {
                        snprintf(target_dir, sizeof(target_dir), "%s", cand);
                        found = true;
                    }
                }
            }
        }
        if (!found) {
            snprintf(err_buf, err_cap, "standard library package '%s' not found", spec_cstr);
            return false;
        }
    } else {
        snprintf(err_buf, err_cap,
                 "unsupported import specifier '%s' (expected './...', '../...', or 'std/...')",
                 spec_cstr);
        return false;
    }

    if (!cev_pkg_load_dir(target_dir, &ctx->scratch, err_buf, err_cap)) {
        return false;
    }

    if (ctx->scratch.file_count > 0u) {
        ctx->scratch_views = calloc(ctx->scratch.file_count, sizeof(CevPkgSourceFile));
        if (ctx->scratch_views == NULL) {
            snprintf(err_buf, err_cap, "out of memory");
            cev_owned_pkg_free(&ctx->scratch);
            return false;
        }
        for (size_t i = 0u; i < ctx->scratch.file_count; i++) {
            ctx->scratch_views[i].filename = ctx->scratch.files[i].filename;
            ctx->scratch_views[i].src = ctx->scratch.files[i].src;
            ctx->scratch_views[i].src_len = ctx->scratch.files[i].src_len;
        }
    }

    out_pkg->pkg_name = ctx->scratch.pkg_name;
    out_pkg->canonical_dir = ctx->scratch.canonical_dir;
    out_pkg->files = ctx->scratch_views;
    out_pkg->file_count = ctx->scratch.file_count;
    return true;
}
