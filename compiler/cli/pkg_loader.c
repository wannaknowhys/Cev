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

static char *join_path2(const char *a, const char *b) {
    size_t la = strlen(a);
    size_t lb = strlen(b);
    char *out = malloc(la + 1u + lb + 1u);
    if (out == NULL) return NULL;
    memcpy(out, a, la);
    out[la] = '/';
    memcpy(out + la + 1u, b, lb + 1u);
    return out;
}

static char *join_path3(const char *a, const char *b, const char *c) {
    size_t la = strlen(a);
    size_t lb = strlen(b);
    size_t lc = strlen(c);
    char *out = malloc(la + lb + lc + 1u);
    if (out == NULL) return NULL;
    memcpy(out, a, la);
    memcpy(out + la, b, lb);
    memcpy(out + la + lb, c, lc + 1u);
    return out;
}

#if defined(_WIN32)
static wchar_t *utf8_to_wide_alloc(const char *s) {
    if (s == NULL) return NULL;
    int needed = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (needed <= 0) return NULL;
    wchar_t *w = malloc((size_t)needed * sizeof(wchar_t));
    if (w == NULL) return NULL;
    if (MultiByteToWideChar(CP_UTF8, 0, s, -1, w, needed) <= 0) {
        free(w);
        return NULL;
    }
    return w;
}

static char *wide_to_utf8_alloc(const wchar_t *w) {
    if (w == NULL) return NULL;
    int needed = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (needed <= 0) return NULL;
    char *s = malloc((size_t)needed);
    if (s == NULL) return NULL;
    if (WideCharToMultiByte(CP_UTF8, 0, w, -1, s, needed, NULL, NULL) <= 0) {
        free(s);
        return NULL;
    }
    return s;
}
#endif

static char *read_file_bytes(const char *path, size_t *out_len) {
#if defined(_WIN32)
    wchar_t *wpath = utf8_to_wide_alloc(path);
    if (wpath == NULL) return NULL;
    FILE *f = _wfopen(wpath, L"rb");
    free(wpath);
#else
    FILE *f = fopen(path, "rb");
#endif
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
    wchar_t *wpath = utf8_to_wide_alloc(path);
    if (wpath == NULL) return false;
    DWORD attr = GetFileAttributesW(wpath);
    free(wpath);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0u;
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

bool cev_pkg_file_exists(const char *path) {
    if (path == NULL || path[0] == '\0') return false;
#if defined(_WIN32)
    wchar_t *wpath = utf8_to_wide_alloc(path);
    if (wpath == NULL) return false;
    DWORD attr = GetFileAttributesW(wpath);
    free(wpath);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0u;
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
#endif
}

static char *canonical_dir_alloc(const char *path) {
    if (path == NULL || path[0] == '\0') return NULL;
#if defined(_WIN32)
    wchar_t *wpath = utf8_to_wide_alloc(path);
    if (wpath == NULL) return NULL;
    DWORD needed = GetFullPathNameW(wpath, 0u, NULL, NULL);
    if (needed == 0u) {
        free(wpath);
        return NULL;
    }
    wchar_t *wfull = malloc((size_t)needed * sizeof(wchar_t));
    if (wfull == NULL) {
        free(wpath);
        return NULL;
    }
    DWORD got = GetFullPathNameW(wpath, needed, wfull, NULL);
    free(wpath);
    if (got == 0u || got >= needed) {
        free(wfull);
        return NULL;
    }
    char *u8 = wide_to_utf8_alloc(wfull);
    free(wfull);
    if (u8 == NULL) return NULL;
    size_t n = strlen(u8);
    for (size_t i = 0u; i < n; i++) {
        if (u8[i] == '\\') u8[i] = '/';
    }
    if (n >= 2u && u8[1] == ':') {
        u8[0] = (char)tolower((unsigned char)u8[0]);
    }
    while (n > 1u && u8[n - 1u] == '/' && !(n == 3u && u8[1] == ':')) {
        u8[--n] = '\0';
    }
    return u8;
#else
    char *resolved = realpath(path, NULL);
    return resolved;
#endif
}

bool cev_pkg_canonical_dir(const char *path, char *out, size_t out_cap) {
    if (path == NULL || out == NULL || out_cap == 0u) return false;
    char *canon = canonical_dir_alloc(path);
    if (canon == NULL) return false;
    size_t n = strlen(canon);
    if (n + 1u > out_cap) {
        free(canon);
        return false;
    }
    memcpy(out, canon, n + 1u);
    free(canon);
    return true;
}

static char *dirname_alloc(const char *path) {
    if (path == NULL) return NULL;
    const char *last_sep = NULL;
    for (const char *p = path; *p != '\0'; p++) {
        if (*p == '/' || *p == '\\') last_sep = p;
    }
    char *raw = NULL;
    if (last_sep == NULL) {
        raw = dup_cstr(".");
    } else if (last_sep == path) {
        raw = dup_cstr("/");
    } else {
        size_t len = (size_t)(last_sep - path);
        raw = malloc(len + 1u);
        if (raw != NULL) {
            memcpy(raw, path, len);
            raw[len] = '\0';
        }
    }
    if (raw == NULL) return NULL;
    char *canon = canonical_dir_alloc(raw);
    if (canon != NULL) {
        free(raw);
        return canon;
    }
    return raw;
}

bool cev_pkg_dirname(const char *path, char *out, size_t out_cap) {
    if (path == NULL || out == NULL || out_cap == 0u) return false;
    char *d = dirname_alloc(path);
    if (d == NULL) return false;
    size_t n = strlen(d);
    if (n + 1u > out_cap) {
        free(d);
        return false;
    }
    memcpy(out, d, n + 1u);
    free(d);
    return true;
}

static bool contains_ci(const char *hay, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0u) return true;
    for (const char *p = hay; *p != '\0'; p++) {
        size_t i = 0u;
        while (i < nlen && p[i] != '\0' &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

CevTargetOs cev_pkg_host_os(void) {
#if defined(_WIN32)
    return CEV_TARGET_OS_WIN32;
#elif defined(__linux__)
    return CEV_TARGET_OS_LINUX;
#elif defined(__APPLE__)
    return CEV_TARGET_OS_MACOS;
#else
    return CEV_TARGET_OS_NONE;
#endif
}

CevTargetOs cev_pkg_resolve_target_os(const char *target_triple, CevRuntimeMode runtime_mode) {
    if (target_triple != NULL && target_triple[0] != '\0') {
        if (contains_ci(target_triple, "windows") ||
            contains_ci(target_triple, "win32") ||
            contains_ci(target_triple, "mingw") ||
            contains_ci(target_triple, "msvc")) {
            return CEV_TARGET_OS_WIN32;
        }
        if (contains_ci(target_triple, "linux")) {
            return CEV_TARGET_OS_LINUX;
        }
        if (contains_ci(target_triple, "darwin") ||
            contains_ci(target_triple, "macos")) {
            return CEV_TARGET_OS_MACOS;
        }
        if (contains_ci(target_triple, "none") ||
            contains_ci(target_triple, "freestanding") ||
            contains_ci(target_triple, "wasm") ||
            contains_ci(target_triple, "uefi") ||
            contains_ci(target_triple, "-elf") ||
            contains_ci(target_triple, "-eabi")) {
            return CEV_TARGET_OS_NONE;
        }
        return CEV_TARGET_OS_UNKNOWN;
    }
    if (runtime_mode == CEV_RT_NONE) {
        return CEV_TARGET_OS_NONE;
    }
    return cev_pkg_host_os();
}

typedef enum {
    SUF_NONE = 0,
    SUF_WIN32,
    SUF_LINUX,
    SUF_MACOS,
    SUF_POSIX,
    SUF_UNSUPPORTED
} PlatSuffix;

static bool has_suffix(const char *str, size_t len, const char *suf) {
    size_t slen = strlen(suf);
    if (len < slen) return false;
    return memcmp(str + len - slen, suf, slen) == 0;
}

static bool classify_cev_file(const char *filename, size_t *out_base_len, PlatSuffix *out_suf) {
    size_t len = strlen(filename);
    if (len <= 4u || !has_suffix(filename, len, ".cev")) {
        return false;
    }
    size_t stem_len = len - 4u;
    if (has_suffix(filename, stem_len, "_linux")) {
        *out_base_len = stem_len - 6u;
        *out_suf = SUF_LINUX;
        return true;
    }
    if (has_suffix(filename, stem_len, "_win32")) {
        *out_base_len = stem_len - 6u;
        *out_suf = SUF_WIN32;
        return true;
    }
    if (has_suffix(filename, stem_len, "_posix")) {
        *out_base_len = stem_len - 6u;
        *out_suf = SUF_POSIX;
        return true;
    }
    if (has_suffix(filename, stem_len, "_macos")) {
        *out_base_len = stem_len - 6u;
        *out_suf = SUF_MACOS;
        return true;
    }
    if (has_suffix(filename, stem_len, "_darwin")) {
        *out_base_len = stem_len - 7u;
        *out_suf = SUF_MACOS;
        return true;
    }
    {
        static const char *const unsupported[] = {
            "_freebsd", "_openbsd", "_netbsd", "_dragonfly",
            "_solaris", "_android", "_ios", "_wasm", "_wasi", "_windows"
        };
        for (size_t i = 0u; i < sizeof(unsupported) / sizeof(unsupported[0]); i++) {
            if (has_suffix(filename, stem_len, unsupported[i])) {
                *out_base_len = stem_len - strlen(unsupported[i]);
                *out_suf = SUF_UNSUPPORTED;
                return true;
            }
        }
    }
    *out_base_len = stem_len;
    *out_suf = SUF_NONE;
    return true;
}

static bool has_specific_override(char *const *all_names,
                                  size_t all_count,
                                  const char *posix_name,
                                  size_t base_len,
                                  PlatSuffix want_suf) {
    for (size_t i = 0u; i < all_count; i++) {
        size_t blen = 0u;
        PlatSuffix suf = SUF_NONE;
        if (!classify_cev_file(all_names[i], &blen, &suf)) continue;
        if (suf == want_suf && blen == base_len &&
            memcmp(all_names[i], posix_name, base_len) == 0) {
            return true;
        }
    }
    return false;
}

static bool file_selected_for_target(const char *filename,
                                     CevTargetOs target_os,
                                     char *const *all_names,
                                     size_t all_count) {
    size_t base_len = 0u;
    PlatSuffix suf = SUF_NONE;
    if (!classify_cev_file(filename, &base_len, &suf)) {
        return false;
    }
    if (suf == SUF_NONE) {
        return true;
    }
    if (suf == SUF_UNSUPPORTED) {
        return false;
    }
    switch (target_os) {
    case CEV_TARGET_OS_NONE:
    case CEV_TARGET_OS_UNKNOWN:
        return false;
    case CEV_TARGET_OS_WIN32:
        return suf == SUF_WIN32;
    case CEV_TARGET_OS_LINUX:
        if (suf == SUF_LINUX) return true;
        if (suf == SUF_POSIX) {
            return !has_specific_override(all_names, all_count, filename, base_len, SUF_LINUX);
        }
        return false;
    case CEV_TARGET_OS_MACOS:
        if (suf == SUF_MACOS) return true;
        if (suf == SUF_POSIX) {
            return !has_specific_override(all_names, all_count, filename, base_len, SUF_MACOS);
        }
        return false;
    }
    return false;
}

bool cev_pkg_file_matches_target(const char *path, CevTargetOs target_os) {
    if (path == NULL) return false;
    const char *base = path;
    for (const char *p = path; *p != '\0'; p++) {
        if (*p == '/' || *p == '\\') {
            base = p + 1;
        }
    }
    size_t blen = 0u;
    PlatSuffix suf = SUF_NONE;
    if (!classify_cev_file(base, &blen, &suf)) {
        return true;
    }
    if (suf == SUF_NONE) return true;
    if (suf == SUF_UNSUPPORTED) return false;
    switch (target_os) {
    case CEV_TARGET_OS_NONE:
    case CEV_TARGET_OS_UNKNOWN:
        return false;
    case CEV_TARGET_OS_WIN32:
        return suf == SUF_WIN32;
    case CEV_TARGET_OS_LINUX:
        return suf == SUF_LINUX || suf == SUF_POSIX;
    case CEV_TARGET_OS_MACOS:
        return suf == SUF_MACOS || suf == SUF_POSIX;
    }
    return false;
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
            if (found_name) {
                snprintf(err_buf, err_cap, "invalid '%s' line %u: duplicate 'name' key",
                         manifest_path, line_no);
                free(text);
                return false;
            }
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
        } else {
            snprintf(err_buf, err_cap, "invalid '%s' line %u: unknown key '%.*s'",
                     manifest_path, line_no, (int)klen, kstart);
            free(text);
            return false;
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

typedef struct {
    char **dirs;
    size_t count;
    size_t cap;
} VisitedDirs;

static void visited_dirs_free(VisitedDirs *v) {
    for (size_t i = 0u; i < v->count; i++) free(v->dirs[i]);
    free(v->dirs);
    v->dirs = NULL;
    v->count = 0u;
    v->cap = 0u;
}

static bool visited_dirs_enter(VisitedDirs *v, const char *dir_path, bool *out_oom) {
    char *canon = canonical_dir_alloc(dir_path);
    if (canon == NULL) {
        return false; /* unreadable or dangling symlink: skip safely */
    }
    for (size_t i = 0u; i < v->count; i++) {
        if (strcmp(v->dirs[i], canon) == 0) {
            free(canon);
            return false; /* already visited (symlink/junction cycle or alias) */
        }
    }
    if (v->count == v->cap) {
        size_t nc = v->cap == 0u ? 16u : v->cap * 2u;
        char **nd = realloc(v->dirs, nc * sizeof(char *));
        if (nd == NULL) {
            free(canon);
            *out_oom = true;
            return false;
        }
        v->dirs = nd;
        v->cap = nc;
    }
    v->dirs[v->count++] = canon;
    return true;
}

static bool collect_pkg_cev_files_rec(const char *root_dir,
                                      const char *rel_prefix,
                                      VisitedDirs *visited,
                                      size_t depth,
                                      char ***out_names,
                                      size_t *out_count,
                                      size_t *out_cap,
                                      bool *out_oom) {
    if (depth > 64u) {
        return true;
    }
    char *cur_dir = (rel_prefix == NULL || rel_prefix[0] == '\0')
                        ? dup_cstr(root_dir)
                        : join_path2(root_dir, rel_prefix);
    if (cur_dir == NULL) {
        *out_oom = true;
        return false;
    }
    if (!visited_dirs_enter(visited, cur_dir, out_oom)) {
        free(cur_dir);
        return !(*out_oom);
    }

#if defined(_WIN32)
    char *pattern = join_path2(cur_dir, "*");
    if (pattern == NULL) {
        free(cur_dir);
        *out_oom = true;
        return false;
    }
    wchar_t *wpat = utf8_to_wide_alloc(pattern);
    free(pattern);
    if (wpat == NULL) {
        free(cur_dir);
        *out_oom = true;
        return false;
    }

    WIN32_FIND_DATAW fdata;
    HANDLE h = FindFirstFileW(wpat, &fdata);
    free(wpat);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            char *u8name = wide_to_utf8_alloc(fdata.cFileName);
            if (u8name == NULL) {
                FindClose(h);
                free(cur_dir);
                *out_oom = true;
                return false;
            }
            if (u8name[0] == '.') {
                free(u8name);
                continue;
            }
            char *rel_entry = (rel_prefix == NULL || rel_prefix[0] == '\0')
                                  ? dup_cstr(u8name)
                                  : join_path2(rel_prefix, u8name);
            free(u8name);
            if (rel_entry == NULL) {
                FindClose(h);
                free(cur_dir);
                *out_oom = true;
                return false;
            }
            if ((fdata.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
                char *sub_full = join_path2(root_dir, rel_entry);
                if (sub_full == NULL) {
                    free(rel_entry);
                    FindClose(h);
                    free(cur_dir);
                    *out_oom = true;
                    return false;
                }
                char *sub_manifest = join_path2(sub_full, "cev.pkg");
                free(sub_full);
                if (sub_manifest == NULL) {
                    free(rel_entry);
                    FindClose(h);
                    free(cur_dir);
                    *out_oom = true;
                    return false;
                }
                bool is_subpkg = cev_pkg_file_exists(sub_manifest);
                free(sub_manifest);
                if (!is_subpkg) {
                    if (!collect_pkg_cev_files_rec(root_dir, rel_entry, visited, depth + 1u, out_names, out_count, out_cap, out_oom)) {
                        free(rel_entry);
                        FindClose(h);
                        free(cur_dir);
                        return false;
                    }
                }
                free(rel_entry);
                continue;
            }
            size_t dummy_len = 0u;
            PlatSuffix dummy_suf = SUF_NONE;
            if (!classify_cev_file(rel_entry, &dummy_len, &dummy_suf)) {
                free(rel_entry);
                continue;
            }
            if (*out_count == *out_cap) {
                size_t nc = *out_cap == 0u ? 8u : (*out_cap * 2u);
                char **nn = realloc(*out_names, nc * sizeof(char *));
                if (nn == NULL) {
                    free(rel_entry);
                    FindClose(h);
                    free(cur_dir);
                    *out_oom = true;
                    return false;
                }
                *out_names = nn;
                *out_cap = nc;
            }
            (*out_names)[(*out_count)++] = rel_entry;
        } while (FindNextFileW(h, &fdata));
        FindClose(h);
    }
#else
    DIR *dp = opendir(cur_dir);
    if (dp == NULL) {
        free(cur_dir);
        return true;
    }
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char *rel_entry = (rel_prefix == NULL || rel_prefix[0] == '\0')
                              ? dup_cstr(de->d_name)
                              : join_path2(rel_prefix, de->d_name);
        if (rel_entry == NULL) {
            closedir(dp);
            free(cur_dir);
            *out_oom = true;
            return false;
        }
        char *full = join_path2(root_dir, rel_entry);
        if (full == NULL) {
            free(rel_entry);
            closedir(dp);
            free(cur_dir);
            *out_oom = true;
            return false;
        }
        if (cev_pkg_is_dir(full)) {
            char *sub_manifest = join_path2(full, "cev.pkg");
            free(full);
            if (sub_manifest == NULL) {
                free(rel_entry);
                closedir(dp);
                free(cur_dir);
                *out_oom = true;
                return false;
            }
            bool is_subpkg = cev_pkg_file_exists(sub_manifest);
            free(sub_manifest);
            if (!is_subpkg) {
                if (!collect_pkg_cev_files_rec(root_dir, rel_entry, visited, depth + 1u, out_names, out_count, out_cap, out_oom)) {
                    free(rel_entry);
                    closedir(dp);
                    free(cur_dir);
                    return false;
                }
            }
            free(rel_entry);
            continue;
        }
        bool is_reg = cev_pkg_file_exists(full);
        free(full);
        size_t dummy_len = 0u;
        PlatSuffix dummy_suf = SUF_NONE;
        if (!is_reg || !classify_cev_file(rel_entry, &dummy_len, &dummy_suf)) {
            free(rel_entry);
            continue;
        }
        if (*out_count == *out_cap) {
            size_t nc = *out_cap == 0u ? 8u : (*out_cap * 2u);
            char **nn = realloc(*out_names, nc * sizeof(char *));
            if (nn == NULL) {
                free(rel_entry);
                closedir(dp);
                free(cur_dir);
                *out_oom = true;
                return false;
            }
            *out_names = nn;
            *out_cap = nc;
        }
        (*out_names)[(*out_count)++] = rel_entry;
    }
    closedir(dp);
#endif

    free(cur_dir);
    return true;
}

bool cev_pkg_load_dir(const char *dir_path,
                      CevTargetOs target_os,
                      CevOwnedPkg *out_pkg,
                      char *err_buf,
                      size_t err_cap) {
    memset(out_pkg, 0, sizeof(*out_pkg));
    if (!cev_pkg_is_dir(dir_path)) {
        snprintf(err_buf, err_cap, "package directory not found: '%s'", dir_path);
        return false;
    }

    char *canon = canonical_dir_alloc(dir_path);
    if (canon == NULL) {
        snprintf(err_buf, err_cap, "failed to canonicalize directory '%s'", dir_path);
        return false;
    }

    char *manifest_path = join_path2(canon, "cev.pkg");
    if (manifest_path == NULL) {
        free(canon);
        snprintf(err_buf, err_cap, "out of memory");
        return false;
    }
    char pkg_name[256];
    bool m_ok = parse_cev_pkg_manifest(manifest_path, pkg_name, sizeof(pkg_name), err_buf, err_cap);
    free(manifest_path);
    if (!m_ok) {
        free(canon);
        return false;
    }

    char **all_names = NULL;
    size_t all_count = 0u;
    size_t all_cap = 0u;

    char **names = NULL;
    size_t name_count = 0u;

    VisitedDirs visited;
    memset(&visited, 0, sizeof(visited));
    bool rec_oom = false;
    bool rec_ok = collect_pkg_cev_files_rec(canon, NULL, &visited, 0u, &all_names, &all_count, &all_cap, &rec_oom);
    visited_dirs_free(&visited);
    if (!rec_ok) {
        if (rec_oom) goto oom;
        snprintf(err_buf, err_cap, "failed to scan package directory '%s'", canon);
        free(canon);
        for (size_t k = 0u; k < all_count; k++) free(all_names[k]);
        free(all_names);
        return false;
    }
    if (all_count > 1u) {
        qsort(all_names, all_count, sizeof(char *), cmp_cstr_ptr);
        for (size_t i = 0u; i < all_count; i++) {
            size_t bi = 0u;
            PlatSuffix si = SUF_NONE;
            if (!classify_cev_file(all_names[i], &bi, &si) || si != SUF_MACOS) continue;
            for (size_t j = i + 1u; j < all_count; j++) {
                size_t bj = 0u;
                PlatSuffix sj = SUF_NONE;
                if (!classify_cev_file(all_names[j], &bj, &sj) || sj != SUF_MACOS) continue;
                if (bi == bj && memcmp(all_names[i], all_names[j], bi) == 0) {
                    snprintf(err_buf, err_cap,
                             "conflicting macOS platform files in package '%s': '%s' and '%s' map to the same target",
                             pkg_name, all_names[i], all_names[j]);
                    free(canon);
                    for (size_t k = 0u; k < all_count; k++) free(all_names[k]);
                    free(all_names);
                    return false;
                }
            }
        }
    }

    if (all_count > 0u) {
        names = malloc(all_count * sizeof(char *));
        if (names == NULL) goto oom;
        for (size_t i = 0u; i < all_count; i++) {
            if (file_selected_for_target(all_names[i], target_os, all_names, all_count)) {
                names[name_count++] = all_names[i];
            }
        }
    }

    if (name_count == 0u) {
        snprintf(err_buf, err_cap,
                 "package '%s' in '%s' has no '.cev' source files selected for target",
                 pkg_name, dir_path);
        free(names);
        free(canon);
        for (size_t k = 0u; k < all_count; k++) free(all_names[k]);
        free(all_names);
        return false;
    }

    if (name_count > 1u) {
        qsort(names, name_count, sizeof(char *), cmp_cstr_ptr);
    }

    out_pkg->pkg_name = dup_cstr(pkg_name);
    out_pkg->canonical_dir = canon;
    canon = NULL;
    if (out_pkg->pkg_name == NULL) {
        goto oom;
    }

    if (name_count > 0u) {
        out_pkg->files = calloc(name_count, sizeof(CevOwnedSourceFile));
        if (out_pkg->files == NULL) goto oom;
        for (size_t i = 0u; i < name_count; i++) {
            char *full = join_path2(out_pkg->canonical_dir, names[i]);
            if (full == NULL) goto oom;
            size_t flen = 0u;
            char *fsrc = read_file_bytes(full, &flen);
            if (fsrc == NULL) {
                snprintf(err_buf, err_cap, "failed to read source file '%s'", full);
                free(full);
                free(names);
                for (size_t j = 0u; j < all_count; j++) free(all_names[j]);
                free(all_names);
                cev_owned_pkg_free(out_pkg);
                return false;
            }
            out_pkg->files[i].filename = full;
            out_pkg->files[i].src = fsrc;
            out_pkg->files[i].src_len = flen;
            out_pkg->file_count++;
        }
    }

    free(names);
    for (size_t j = 0u; j < all_count; j++) free(all_names[j]);
    free(all_names);
    return true;

oom:
    free(canon);
    free(names);
    for (size_t j = 0u; j < all_count; j++) free(all_names[j]);
    free(all_names);
    cev_owned_pkg_free(out_pkg);
    snprintf(err_buf, err_cap, "out of memory while loading package");
    return false;
}

void cev_pkg_loader_init(CevPkgLoaderCtx *ctx,
                         const char *argv0,
                         const char *std_dir_override,
                         CevTargetOs target_os) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->argv0 = argv0;
    ctx->std_dir_override = std_dir_override;
    ctx->target_os = target_os;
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

    if (spec.len == 0u) {
        snprintf(err_buf, err_cap, "invalid empty import specifier");
        return false;
    }
    char *spec_cstr = malloc(spec.len + 1u);
    if (spec_cstr == NULL) {
        snprintf(err_buf, err_cap, "out of memory");
        return false;
    }
    memcpy(spec_cstr, spec.ptr, spec.len);
    spec_cstr[spec.len] = '\0';

    char *target_dir = NULL;

    if (strncmp(spec_cstr, "./", 2u) == 0 || strncmp(spec_cstr, "../", 3u) == 0) {
        if (from_dir == NULL || from_dir[0] == '\0') {
            snprintf(err_buf, err_cap, "cannot resolve relative import '%s' without base directory", spec_cstr);
            free(spec_cstr);
            return false;
        }
        target_dir = join_path2(from_dir, spec_cstr);
    } else if (strncmp(spec_cstr, "std/", 4u) == 0) {
        const char *sub = spec_cstr + 4;
        if (ctx->std_dir_override != NULL && ctx->std_dir_override[0] != '\0') {
            char *cand = join_path2(ctx->std_dir_override, sub);
            if (cand != NULL && cev_pkg_is_dir(cand)) {
                target_dir = cand;
            } else {
                free(cand);
            }
        }
        if (target_dir == NULL) {
            char *cand = join_path2("std", sub);
            if (cand != NULL && cev_pkg_is_dir(cand)) {
                target_dir = cand;
            } else {
                free(cand);
            }
        }
        if (target_dir == NULL && ctx->argv0 != NULL && ctx->argv0[0] != '\0') {
            char *exe_dir = dirname_alloc(ctx->argv0);
            if (exe_dir != NULL) {
                char *cand1 = join_path3(exe_dir, "/../std/", sub);
                if (cand1 != NULL && cev_pkg_is_dir(cand1)) {
                    target_dir = cand1;
                } else {
                    free(cand1);
                    char *cand2 = join_path3(exe_dir, "/std/", sub);
                    if (cand2 != NULL && cev_pkg_is_dir(cand2)) {
                        target_dir = cand2;
                    } else {
                        free(cand2);
                    }
                }
                free(exe_dir);
            }
        }
        if (target_dir == NULL) {
            snprintf(err_buf, err_cap, "standard library package '%s' not found", spec_cstr);
            free(spec_cstr);
            return false;
        }
    } else {
        snprintf(err_buf, err_cap,
                 "unsupported import specifier '%s' (expected './...', '../...', or 'std/...')",
                 spec_cstr);
        free(spec_cstr);
        return false;
    }

    free(spec_cstr);
    if (target_dir == NULL) {
        snprintf(err_buf, err_cap, "out of memory");
        return false;
    }

    bool ok = cev_pkg_load_dir(target_dir, ctx->target_os, &ctx->scratch, err_buf, err_cap);
    free(target_dir);
    if (!ok) {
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
