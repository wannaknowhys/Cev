#if defined(_WIN32)
#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <windows.h>
#else
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif
#include <dirent.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#endif

#include "paths.h"
#include "proc.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32)
static char *dup_cstr(const char *s) {
    if (s == NULL) return NULL;
    size_t n = strlen(s);
    char *p = (char *)malloc(n + 1u);
    if (p == NULL) return NULL;
    memcpy(p, s, n + 1u);
    return p;
}
#endif

static char *join2_alloc(const char *a, const char *b) {
    size_t la = strlen(a);
    size_t lb = strlen(b);
    bool has_sep = (la > 0u && (a[la - 1u] == '/' || a[la - 1u] == '\\'));
    size_t need = la + (has_sep ? 0u : 1u) + lb + 1u;
    char *out = (char *)malloc(need);
    if (out == NULL) return NULL;
    memcpy(out, a, la);
    size_t pos = la;
    if (!has_sep) {
        out[pos++] = '/';
    }
    memcpy(out + pos, b, lb + 1u);
    return out;
}

#if defined(_WIN32)
static wchar_t *utf8_to_wide_alloc(const char *s) {
    if (s == NULL) return NULL;
    int needed = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (needed <= 0) return NULL;
    wchar_t *w = (wchar_t *)malloc((size_t)needed * sizeof(wchar_t));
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
    char *s = (char *)malloc((size_t)needed);
    if (s == NULL) return NULL;
    if (WideCharToMultiByte(CP_UTF8, 0, w, -1, s, needed, NULL, NULL) <= 0) {
        free(s);
        return NULL;
    }
    return s;
}
#endif

static bool is_dir_utf8(const char *path) {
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

static char *canonical_path_alloc(const char *path) {
    if (path == NULL || path[0] == '\0') return NULL;
#if defined(_WIN32)
    wchar_t *wpath = utf8_to_wide_alloc(path);
    if (wpath == NULL) return NULL;
    DWORD needed = GetFullPathNameW(wpath, 0u, NULL, NULL);
    if (needed == 0u) {
        free(wpath);
        return NULL;
    }
    wchar_t *wfull = (wchar_t *)malloc((size_t)needed * sizeof(wchar_t));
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
    return realpath(path, NULL);
#endif
}

static bool has_runtime_files(const char *dir) {
    if (!is_dir_utf8(dir)) return false;
    char *rt_ll = join2_alloc(dir, "cev_rt.ll");
    char *rt_os = join2_alloc(dir, "cev_os.c");
    if (rt_ll == NULL || rt_os == NULL) {
        free(rt_ll);
        free(rt_os);
        return false;
    }
    bool ok = cev_proc_file_exists_utf8(rt_ll) && cev_proc_file_exists_utf8(rt_os);
    free(rt_ll);
    free(rt_os);
    return ok;
}

/* Auto-discovered std/ root must be a directory containing at least one
 * immediate `<pkg>/cev.pkg` manifest so empty or unrelated `std/` directories
 * are not accidentally matched. */
static bool is_auto_std_root(const char *dir) {
    if (!is_dir_utf8(dir)) return false;
#if defined(_WIN32)
    char *pat = join2_alloc(dir, "*");
    if (pat == NULL) return false;
    wchar_t *wpat = utf8_to_wide_alloc(pat);
    free(pat);
    if (wpat == NULL) return false;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(wpat, &fd);
    free(wpat);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool found = false;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0u) continue;
        if (fd.cFileName[0] == L'.') continue;
        char *name = wide_to_utf8_alloc(fd.cFileName);
        if (name == NULL) continue;
        char *sub = join2_alloc(dir, name);
        free(name);
        if (sub == NULL) continue;
        char *manifest = join2_alloc(sub, "cev.pkg");
        free(sub);
        if (manifest != NULL) {
            if (cev_proc_file_exists_utf8(manifest)) {
                found = true;
            }
            free(manifest);
        }
    } while (!found && FindNextFileW(h, &fd));
    FindClose(h);
    return found;
#else
    DIR *dp = opendir(dir);
    if (dp == NULL) return false;
    bool found = false;
    struct dirent *de;
    while (!found && (de = readdir(dp)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char *sub = join2_alloc(dir, de->d_name);
        if (sub == NULL) continue;
        if (is_dir_utf8(sub)) {
            char *manifest = join2_alloc(sub, "cev.pkg");
            if (manifest != NULL) {
                if (cev_proc_file_exists_utf8(manifest)) {
                    found = true;
                }
                free(manifest);
            }
        }
        free(sub);
    }
    closedir(dp);
    return found;
#endif
}

char *cev_paths_get_self_exe_alloc(const char *argv0) {
#if defined(_WIN32)
    (void)argv0;
    DWORD cap = 512u;
    while (cap <= 32768u) {
        wchar_t *wbuf = (wchar_t *)malloc((size_t)cap * sizeof(wchar_t));
        if (wbuf == NULL) return NULL;
        DWORD len = GetModuleFileNameW(NULL, wbuf, cap);
        if (len == 0u) {
            free(wbuf);
            return NULL;
        }
        if (len < cap) {
            char *u8 = wide_to_utf8_alloc(wbuf);
            free(wbuf);
            if (u8 == NULL) return NULL;
            char *canon = canonical_path_alloc(u8);
            if (canon != NULL) {
                free(u8);
                return canon;
            }
            return u8;
        }
        free(wbuf);
        cap *= 2u;
    }
    return NULL;
#elif defined(__APPLE__)
    uint32_t sz = 0u;
    (void)_NSGetExecutablePath(NULL, &sz);
    if (sz > 0u) {
        char *raw = (char *)malloc((size_t)sz + 1u);
        if (raw != NULL) {
            if (_NSGetExecutablePath(raw, &sz) == 0) {
                char *canon = canonical_path_alloc(raw);
                if (canon != NULL) {
                    free(raw);
                    return canon;
                }
                return raw;
            }
            free(raw);
        }
    }
#elif defined(__linux__)
    size_t cap = 512u;
    while (cap <= 65536u) {
        char *buf = (char *)malloc(cap);
        if (buf == NULL) break;
        ssize_t len = readlink("/proc/self/exe", buf, cap - 1u);
        if (len < 0) {
            free(buf);
            break;
        }
        if ((size_t)len < cap - 1u) {
            buf[len] = '\0';
            char *canon = canonical_path_alloc(buf);
            if (canon != NULL) {
                free(buf);
                return canon;
            }
            return buf;
        }
        free(buf);
        cap *= 2u;
    }
#endif

#if !defined(_WIN32)
    /* Fallback for non-Linux/non-macOS POSIX or restricted /proc environments. */
    if (argv0 != NULL && argv0[0] != '\0') {
        if (strchr(argv0, '/') != NULL) {
            char *canon = canonical_path_alloc(argv0);
            return canon != NULL ? canon : dup_cstr(argv0);
        }
        const char *path_env = getenv("PATH");
        if (path_env != NULL) {
            const char *p = path_env;
            while (*p != '\0') {
                const char *colon = strchr(p, ':');
                size_t dlen = (colon != NULL) ? (size_t)(colon - p) : strlen(p);
                char *dir = NULL;
                if (dlen == 0u) {
                    dir = dup_cstr(".");
                } else {
                    dir = (char *)malloc(dlen + 1u);
                    if (dir != NULL) {
                        memcpy(dir, p, dlen);
                        dir[dlen] = '\0';
                    }
                }
                if (dir != NULL) {
                    char *cand = join2_alloc(dir, argv0);
                    free(dir);
                    if (cand != NULL) {
                        if (access(cand, X_OK) == 0) {
                            char *canon = canonical_path_alloc(cand);
                            if (canon != NULL) {
                                free(cand);
                                return canon;
                            }
                            return cand;
                        }
                        free(cand);
                    }
                }
                if (colon == NULL) break;
                p = colon + 1;
            }
        }
    }
    return NULL;
#endif
}

static bool strip_last_sep(char *path) {
    size_t len = strlen(path);
    while (len > 1u && (path[len - 1u] == '/' || path[len - 1u] == '\\')) {
        if (len == 3u && path[1] == ':') {
            return false;
        }
        path[--len] = '\0';
    }
    while (len > 0u) {
        if (path[len - 1u] == '/' || path[len - 1u] == '\\') {
            if (len == 1u) {
                /* Root '/' reached; keep '/' once, then stop on next call. */
                if (path[1] == '\0') return false;
                path[1] = '\0';
                return true;
            }
            if (len == 3u && path[1] == ':') {
                if (path[3] == '\0') return false;
                path[3] = '\0';
                return true;
            }
            path[len - 1u] = '\0';
            return true;
        }
        len--;
    }
    return false;
}

static bool copy_canonical_to_out(const char *path,
                                  char *out,
                                  size_t out_cap,
                                  char *err_buf,
                                  size_t err_cap) {
    char *canon = canonical_path_alloc(path);
    const char *src = (canon != NULL) ? canon : path;
    size_t n = strlen(src);
    if (n + 1u > out_cap) {
        free(canon);
        if (err_buf != NULL && err_cap > 0u) {
            snprintf(err_buf, err_cap, "resolved directory path too long: '%s'", path);
        }
        return false;
    }
    memcpy(out, src, n + 1u);
    free(canon);
    return true;
}

static bool search_exe_ancestors(const char *argv0,
                                 const char *subdir_name,
                                 bool (*pred)(const char *),
                                 char *out,
                                 size_t out_cap,
                                 char *err_buf,
                                 size_t err_cap) {
    char *self_exe = cev_paths_get_self_exe_alloc(argv0);
    if (self_exe == NULL) {
        return false;
    }

    bool found = false;
    char *probe = self_exe;
    for (int depth = 0; depth < 5; depth++) {
        if (!strip_last_sep(probe)) {
            break;
        }
        char *cand = join2_alloc(probe, subdir_name);
        if (cand != NULL) {
            if (pred(cand)) {
                found = copy_canonical_to_out(cand, out, out_cap, err_buf, err_cap);
                free(cand);
                free(self_exe);
                return found;
            }
            free(cand);
        }
        char *share_base = join2_alloc(probe, "share/cev");
        if (share_base != NULL) {
            char *share_cand = join2_alloc(share_base, subdir_name);
            free(share_base);
            if (share_cand != NULL) {
                if (pred(share_cand)) {
                    found = copy_canonical_to_out(share_cand, out, out_cap, err_buf, err_cap);
                    free(share_cand);
                    free(self_exe);
                    return found;
                }
                free(share_cand);
            }
        }
    }

    free(self_exe);
    return false;
}

bool cev_paths_resolve_runtime_dir(const char *override,
                                   const char *argv0,
                                   char *out,
                                   size_t out_cap,
                                   char *err_buf,
                                   size_t err_cap) {
    if (override != NULL) {
        if (override[0] != '\0' && has_runtime_files(override)) {
            return copy_canonical_to_out(override, out, out_cap, err_buf, err_cap);
        }
        if (err_buf != NULL && err_cap > 0u) {
            snprintf(err_buf, err_cap,
                     "runtime files (cev_rt.ll, cev_os.c) not found in '%s'",
                     override);
        }
        return false;
    }

    if (search_exe_ancestors(argv0, "runtime", has_runtime_files, out, out_cap, err_buf, err_cap)) {
        return true;
    }

    if (has_runtime_files("runtime")) {
        return copy_canonical_to_out("runtime", out, out_cap, err_buf, err_cap);
    }

    if (err_buf != NULL && err_cap > 0u) {
        snprintf(err_buf, err_cap,
                 "failed to locate runtime/ relative to cevc executable or working directory (pass --runtime-dir)");
    }
    return false;
}

bool cev_paths_resolve_std_dir(const char *override,
                               const char *argv0,
                               char *out,
                               size_t out_cap,
                               char *err_buf,
                               size_t err_cap) {
    if (override != NULL) {
        if (override[0] != '\0' && is_dir_utf8(override)) {
            return copy_canonical_to_out(override, out, out_cap, err_buf, err_cap);
        }
        if (err_buf != NULL && err_cap > 0u) {
            snprintf(err_buf, err_cap,
                     "standard library directory not found at '%s'",
                     override);
        }
        return false;
    }

    if (search_exe_ancestors(argv0, "std", is_auto_std_root, out, out_cap, err_buf, err_cap)) {
        return true;
    }

    if (is_auto_std_root("std")) {
        return copy_canonical_to_out("std", out, out_cap, err_buf, err_cap);
    }

    if (err_buf != NULL && err_cap > 0u) {
        snprintf(err_buf, err_cap,
                 "failed to locate std/ relative to cevc executable or working directory (pass --std-dir)");
    }
    return false;
}
