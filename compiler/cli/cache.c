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
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "cache.h"
#include "proc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- SHA-256 (FIPS 180-4) ---- */

static const uint32_t k_sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static uint32_t rotr32(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32u - n));
}

static void sha256_transform(CevSha256 *ctx, const uint8_t block[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)block[i * 4] << 24) |
               ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8) |
               ((uint32_t)block[i * 4 + 3]);
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i - 15], 7u) ^ rotr32(w[i - 15], 18u) ^ (w[i - 15] >> 3u);
        uint32_t s1 = rotr32(w[i - 2], 17u) ^ rotr32(w[i - 2], 19u) ^ (w[i - 2] >> 10u);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = ctx->state[0];
    uint32_t b = ctx->state[1];
    uint32_t c = ctx->state[2];
    uint32_t d = ctx->state[3];
    uint32_t e = ctx->state[4];
    uint32_t f = ctx->state[5];
    uint32_t g = ctx->state[6];
    uint32_t h = ctx->state[7];

    for (int i = 0; i < 64; i++) {
        uint32_t S1 = rotr32(e, 6u) ^ rotr32(e, 11u) ^ rotr32(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t temp1 = h + S1 + ch + k_sha256_k[i] + w[i];
        uint32_t S0 = rotr32(a, 2u) ^ rotr32(a, 13u) ^ rotr32(a, 22u);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = S0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;
}

void cev_sha256_init(CevSha256 *ctx) {
    ctx->state[0] = 0x6a09e667u;
    ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u;
    ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu;
    ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu;
    ctx->state[7] = 0x5be0cd19u;
    ctx->bit_len = 0u;
    ctx->buf_len = 0u;
}

void cev_sha256_update(CevSha256 *ctx, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    if (len == 0u || p == NULL) return;
    ctx->bit_len += (uint64_t)len * 8u;

    if (ctx->buf_len > 0u) {
        size_t take = 64u - ctx->buf_len;
        if (take > len) take = len;
        memcpy(ctx->buf + ctx->buf_len, p, take);
        ctx->buf_len += take;
        p += take;
        len -= take;
        if (ctx->buf_len == 64u) {
            sha256_transform(ctx, ctx->buf);
            ctx->buf_len = 0u;
        }
    }
    while (len >= 64u) {
        sha256_transform(ctx, p);
        p += 64u;
        len -= 64u;
    }
    if (len > 0u) {
        memcpy(ctx->buf, p, len);
        ctx->buf_len = len;
    }
}

void cev_sha256_update_u64(CevSha256 *ctx, uint64_t val) {
    uint8_t le[8];
    for (int i = 0; i < 8; i++) {
        le[i] = (uint8_t)((val >> (i * 8)) & 0xFFu);
    }
    cev_sha256_update(ctx, le, sizeof(le));
}

void cev_sha256_update_str(CevSha256 *ctx, const char *s) {
    if (s == NULL) {
        cev_sha256_update_u64(ctx, UINT64_MAX);
        return;
    }
    size_t len = strlen(s);
    cev_sha256_update_u64(ctx, (uint64_t)len);
    cev_sha256_update(ctx, s, len);
}

bool cev_sha256_update_file(CevSha256 *ctx, const char *path) {
    if (path == NULL) return false;
    FILE *fp = cev_proc_fopen_utf8(path, "rb");
    if (fp == NULL) return false;
    uint8_t chunk[8192];
    uint64_t total = 0u;
    for (;;) {
        size_t got = fread(chunk, 1u, sizeof(chunk), fp);
        if (got > 0u) {
            cev_sha256_update(ctx, chunk, got);
            total += (uint64_t)got;
        }
        if (got < sizeof(chunk)) {
            if (ferror(fp)) {
                fclose(fp);
                return false;
            }
            break;
        }
    }
    fclose(fp);
    /* Mix total length at end as a frame terminator. */
    cev_sha256_update_u64(ctx, total);
    return true;
}

void cev_sha256_final_hex(CevSha256 *ctx, char out_hex[65]) {
    uint64_t total_bits = ctx->bit_len;
    uint8_t pad = 0x80u;
    cev_sha256_update(ctx, &pad, 1u);
    uint8_t zero = 0u;
    while (ctx->buf_len != 56u) {
        cev_sha256_update(ctx, &zero, 1u);
    }
    uint8_t be_len[8];
    for (int i = 0; i < 8; i++) {
        be_len[7 - i] = (uint8_t)((total_bits >> (i * 8)) & 0xFFu);
    }
    /* Append final 8 bytes directly without altering bit_len semantics. */
    memcpy(ctx->buf + 56u, be_len, 8u);
    sha256_transform(ctx, ctx->buf);
    ctx->buf_len = 0u;

    static const char k_hex[] = "0123456789abcdef";
    for (int i = 0; i < 8; i++) {
        uint32_t v = ctx->state[i];
        out_hex[i * 8 + 0] = k_hex[(v >> 28) & 0xFu];
        out_hex[i * 8 + 1] = k_hex[(v >> 24) & 0xFu];
        out_hex[i * 8 + 2] = k_hex[(v >> 20) & 0xFu];
        out_hex[i * 8 + 3] = k_hex[(v >> 16) & 0xFu];
        out_hex[i * 8 + 4] = k_hex[(v >> 12) & 0xFu];
        out_hex[i * 8 + 5] = k_hex[(v >> 8) & 0xFu];
        out_hex[i * 8 + 6] = k_hex[(v >> 4) & 0xFu];
        out_hex[i * 8 + 7] = k_hex[v & 0xFu];
    }
    out_hex[64] = '\0';
}

/* ---- Platform Helpers ---- */

static char *dup_cstr(const char *s) {
    if (s == NULL) return NULL;
    size_t n = strlen(s);
    char *p = (char *)malloc(n + 1u);
    if (p == NULL) return NULL;
    memcpy(p, s, n + 1u);
    return p;
}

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

static char *get_env_utf8_alloc(const wchar_t *name) {
    DWORD needed = GetEnvironmentVariableW(name, NULL, 0u);
    if (needed == 0u) return NULL;
    wchar_t *wbuf = (wchar_t *)malloc((size_t)needed * sizeof(wchar_t));
    if (wbuf == NULL) return NULL;
    DWORD got = GetEnvironmentVariableW(name, wbuf, needed);
    if (got == 0u || got >= needed) {
        free(wbuf);
        return NULL;
    }
    char *u8 = wide_to_utf8_alloc(wbuf);
    free(wbuf);
    return u8;
}
#endif

static int cmp_cstr_ptr(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

static bool ends_with_h(const char *name) {
    size_t n = strlen(name);
    return n > 2u && name[n - 2u] == '.' && name[n - 1u] == 'h';
}

static bool ends_with_c_or_h(const char *name) {
    size_t n = strlen(name);
    return n > 2u && name[n - 2u] == '.' && (name[n - 1u] == 'h' || name[n - 1u] == 'c');
}

static bool sha256_update_dir_filtered(CevSha256 *ctx, const char *dir, bool include_c) {
    if (ctx == NULL || dir == NULL) return false;
    char **names = NULL;
    size_t count = 0u;
    size_t cap = 0u;
    bool ok = true;

#if defined(_WIN32)
    wchar_t *wdir = utf8_to_wide_alloc(dir);
    if (wdir == NULL) return false;
    DWORD attr = GetFileAttributesW(wdir);
    free(wdir);
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
        return false;
    }

    char *pat = join2_alloc(dir, include_c ? "*" : "*.h");
    if (pat == NULL) return false;
    wchar_t *wpat = utf8_to_wide_alloc(pat);
    free(pat);
    if (wpat == NULL) return false;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(wpat, &fd);
    free(wpat);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u) continue;
            char *u8 = wide_to_utf8_alloc(fd.cFileName);
            if (u8 == NULL) {
                ok = false;
                break;
            }
            bool match = include_c ? ends_with_c_or_h(u8) : ends_with_h(u8);
            if (!match) {
                free(u8);
                continue;
            }
            if (count == cap) {
                size_t nc = cap == 0u ? 8u : cap * 2u;
                char **nn = (char **)realloc(names, nc * sizeof(char *));
                if (nn == NULL) {
                    free(u8);
                    ok = false;
                    break;
                }
                names = nn;
                cap = nc;
            }
            names[count++] = u8;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
#else
    DIR *dp = opendir(dir);
    if (dp == NULL) return false;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (de->d_name[0] == '.') continue;
        bool match = include_c ? ends_with_c_or_h(de->d_name) : ends_with_h(de->d_name);
        if (!match) continue;
        char *copy = dup_cstr(de->d_name);
        if (copy == NULL) {
            ok = false;
            break;
        }
        if (count == cap) {
            size_t nc = cap == 0u ? 8u : cap * 2u;
            char **nn = (char **)realloc(names, nc * sizeof(char *));
            if (nn == NULL) {
                free(copy);
                ok = false;
                break;
            }
            names = nn;
            cap = nc;
        }
        names[count++] = copy;
    }
    closedir(dp);
#endif

    if (ok && count > 1u) {
        qsort(names, count, sizeof(char *), cmp_cstr_ptr);
    }
    cev_sha256_update_u64(ctx, (uint64_t)count);
    for (size_t i = 0u; ok && i < count; i++) {
        cev_sha256_update_str(ctx, names[i]);
        char *full = join2_alloc(dir, names[i]);
        if (full == NULL || !cev_sha256_update_file(ctx, full)) {
            ok = false;
        }
        free(full);
    }

    for (size_t i = 0u; i < count; i++) {
        free(names[i]);
    }
    free(names);
    return ok;
}

bool cev_sha256_update_dir_headers(CevSha256 *ctx, const char *dir) {
    return sha256_update_dir_filtered(ctx, dir, false);
}

bool cev_sha256_update_dir_sources(CevSha256 *ctx, const char *dir) {
    return sha256_update_dir_filtered(ctx, dir, true);
}

/* ---- Cache Directory & Atomic Publish ---- */

static char *resolve_default_cache_root_alloc(void) {
#if defined(_WIN32)
    char *local_app = get_env_utf8_alloc(L"LOCALAPPDATA");
    if (local_app != NULL && local_app[0] != '\0') {
        char *out = join2_alloc(local_app, "cev/cache");
        free(local_app);
        return out;
    }
    free(local_app);
    char *tmp = get_env_utf8_alloc(L"TEMP");
    if (tmp != NULL && tmp[0] != '\0') {
        char *out = join2_alloc(tmp, "cev-cache");
        free(tmp);
        return out;
    }
    free(tmp);
    return NULL;
#elif defined(__APPLE__)
    const char *home = getenv("HOME");
    if (home != NULL && home[0] != '\0') {
        return join2_alloc(home, "Library/Caches/cev");
    }
    const char *tmp = getenv("TMPDIR");
    if (tmp != NULL && tmp[0] != '\0') {
        return join2_alloc(tmp, "cev-cache");
    }
    return dup_cstr("/tmp/cev-cache");
#else
    const char *xdg = getenv("XDG_CACHE_HOME");
    if (xdg != NULL && xdg[0] != '\0') {
        return join2_alloc(xdg, "cev");
    }
    const char *home = getenv("HOME");
    if (home != NULL && home[0] != '\0') {
        return join2_alloc(home, ".cache/cev");
    }
    const char *tmp = getenv("TMPDIR");
    if (tmp != NULL && tmp[0] != '\0') {
        return join2_alloc(tmp, "cev-cache");
    }
    return dup_cstr("/tmp/cev-cache");
#endif
}

static bool is_valid_cached_file(const char *path) {
    if (path == NULL || path[0] == '\0') return false;
#if defined(_WIN32)
    wchar_t *wpath = utf8_to_wide_alloc(path);
    if (wpath == NULL) return false;
    WIN32_FILE_ATTRIBUTE_DATA data;
    BOOL ok = GetFileAttributesExW(wpath, GetFileExInfoStandard, &data);
    free(wpath);
    if (!ok) return false;
    if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u) return false;
    if ((data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) return false;
    return data.nFileSizeHigh > 0u || data.nFileSizeLow > 0u;
#else
    struct stat st;
    if (lstat(path, &st) != 0) return false;
    return S_ISREG(st.st_mode) && st.st_size > 0;
#endif
}

static bool mkdir_single_utf8(const char *path) {
#if defined(_WIN32)
    wchar_t *wpath = utf8_to_wide_alloc(path);
    if (wpath == NULL) return false;
    BOOL ok = CreateDirectoryW(wpath, NULL);
    if (!ok) {
        DWORD err = GetLastError();
        if (err == ERROR_ALREADY_EXISTS) {
            DWORD attr = GetFileAttributesW(wpath);
            free(wpath);
            return attr != INVALID_FILE_ATTRIBUTES &&
                   (attr & FILE_ATTRIBUTE_DIRECTORY) != 0u &&
                   (attr & FILE_ATTRIBUTE_REPARSE_POINT) == 0u;
        }
        free(wpath);
        return false;
    }
    free(wpath);
    return true;
#else
    if (mkdir(path, 0755) == 0) {
        return true;
    }
    if (errno == EEXIST) {
        struct stat st;
        return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
    }
    return false;
#endif
}

static bool mkdir_p_utf8(const char *path) {
    if (path == NULL || path[0] == '\0') return false;
    char *copy = dup_cstr(path);
    if (copy == NULL) return false;
    size_t len = strlen(copy);
    for (size_t i = 0u; i < len; i++) {
        if (copy[i] == '\\') copy[i] = '/';
    }
    while (len > 1u && copy[len - 1u] == '/' && !(len == 3u && copy[1] == ':')) {
        copy[--len] = '\0';
    }

    size_t start = 0u;
    if (len >= 2u && copy[1] == ':') {
        start = (len >= 3u && copy[2] == '/') ? 3u : 2u;
    } else if (copy[0] == '/') {
        start = 1u;
    }

    bool ok = true;
    for (size_t i = start; i <= len; i++) {
        if (copy[i] == '/' || copy[i] == '\0') {
            char saved = copy[i];
            copy[i] = '\0';
            if (copy[0] != '\0' && !mkdir_single_utf8(copy)) {
                ok = false;
                break;
            }
            copy[i] = saved;
        }
    }
    free(copy);
    return ok;
}

static bool build_entry_paths(const CevArtifactCache *cache,
                              const char *ns,
                              const char hex_key[65],
                              const char *ext,
                              char *dir_out,
                              size_t dir_cap,
                              char *file_out,
                              size_t file_cap) {
    if (cache == NULL || !cache->enabled || cache->root_dir == NULL ||
        ns == NULL || ns[0] == '\0' || hex_key == NULL || strlen(hex_key) != 64u ||
        ext == NULL) {
        return false;
    }
    int dn = snprintf(dir_out, dir_cap, "%s/%s/%c%c",
                      cache->root_dir, ns, hex_key[0], hex_key[1]);
    if (dn < 0 || (size_t)dn >= dir_cap) {
        return false;
    }
    int fn = snprintf(file_out, file_cap, "%s/%s%s", dir_out, hex_key, ext);
    if (fn < 0 || (size_t)fn >= file_cap) {
        return false;
    }
    return true;
}

void cev_cache_init(CevArtifactCache *cache, const char *dir_override, bool disabled) {
    if (cache == NULL) return;
    cache->root_dir = NULL;
    cache->enabled = false;
    if (disabled) {
        return;
    }
    if (dir_override != NULL && dir_override[0] != '\0') {
        cache->root_dir = dup_cstr(dir_override);
    } else {
        cache->root_dir = resolve_default_cache_root_alloc();
    }
    cache->enabled = (cache->root_dir != NULL && cache->root_dir[0] != '\0');
}

void cev_cache_destroy(CevArtifactCache *cache) {
    if (cache == NULL) return;
    free(cache->root_dir);
    cache->root_dir = NULL;
    cache->enabled = false;
}

bool cev_cache_lookup(const CevArtifactCache *cache,
                      const char *ns,
                      const char hex_key[65],
                      const char *ext,
                      char *out_path,
                      size_t out_cap) {
    char dir_buf[2048];
    if (!build_entry_paths(cache, ns, hex_key, ext, dir_buf, sizeof(dir_buf), out_path, out_cap)) {
        return false;
    }
    return is_valid_cached_file(out_path);
}

bool cev_cache_publish(const CevArtifactCache *cache,
                       const char *ns,
                       const char hex_key[65],
                       const char *ext,
                       const char *src_file) {
    if (src_file == NULL) return false;
    char dir_buf[2048];
    char dst_buf[2200];
    if (!build_entry_paths(cache, ns, hex_key, ext,
                           dir_buf, sizeof(dir_buf),
                           dst_buf, sizeof(dst_buf))) {
        return false;
    }
    if (is_valid_cached_file(dst_buf)) {
        return true;
    }
    if (!mkdir_p_utf8(dir_buf)) {
        return false;
    }

    static unsigned long s_seq = 0ul;
    s_seq++;
#if defined(_WIN32)
    unsigned long pid = (unsigned long)GetCurrentProcessId();
    unsigned long tick = (unsigned long)GetTickCount();
#else
    unsigned long pid = (unsigned long)getpid();
    unsigned long tick = (unsigned long)s_seq * 2654435761ul;
#endif

    char tmp_buf[2300];
    int tn = snprintf(tmp_buf, sizeof(tmp_buf), "%s.tmp.%lu.%lu.%lu",
                      dst_buf, pid, tick, s_seq);
    if (tn < 0 || (size_t)tn >= sizeof(tmp_buf)) {
        return false;
    }

    FILE *in = cev_proc_fopen_utf8(src_file, "rb");
    if (in == NULL) {
        return false;
    }

    bool wrote_ok = true;
#if defined(_WIN32)
    wchar_t *wtmp = utf8_to_wide_alloc(tmp_buf);
    if (wtmp == NULL) {
        fclose(in);
        return false;
    }
    HANDLE h = CreateFileW(wtmp, GENERIC_WRITE, 0u, NULL, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        free(wtmp);
        fclose(in);
        return false;
    }
    uint8_t buf[8192];
    for (;;) {
        size_t got = fread(buf, 1u, sizeof(buf), in);
        if (got > 0u) {
            DWORD written = 0u;
            if (!WriteFile(h, buf, (DWORD)got, &written, NULL) || written != (DWORD)got) {
                wrote_ok = false;
                break;
            }
        }
        if (got < sizeof(buf)) {
            if (ferror(in)) wrote_ok = false;
            break;
        }
    }
    CloseHandle(h);
    fclose(in);
    if (!wrote_ok) {
        DeleteFileW(wtmp);
        free(wtmp);
        return false;
    }
    wchar_t *wdst = utf8_to_wide_alloc(dst_buf);
    if (wdst == NULL) {
        DeleteFileW(wtmp);
        free(wtmp);
        return false;
    }
    /* Immutable publish without MOVEFILE_REPLACE_EXISTING so concurrent linkers
     * reading an already-published dst are never disturbed. */
    BOOL moved = MoveFileExW(wtmp, wdst, 0u);
    if (!moved) {
        DeleteFileW(wtmp);
        free(wtmp);
        free(wdst);
        return is_valid_cached_file(dst_buf);
    }
    free(wtmp);
    free(wdst);
    return true;
#else
    int fd = open(tmp_buf, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0) {
        fclose(in);
        return false;
    }
    uint8_t buf[8192];
    for (;;) {
        size_t got = fread(buf, 1u, sizeof(buf), in);
        size_t off = 0u;
        while (off < got) {
            ssize_t w = write(fd, buf + off, got - off);
            if (w <= 0) {
                wrote_ok = false;
                break;
            }
            off += (size_t)w;
        }
        if (!wrote_ok) break;
        if (got < sizeof(buf)) {
            if (ferror(in)) wrote_ok = false;
            break;
        }
    }
    if (close(fd) != 0) wrote_ok = false;
    fclose(in);
    if (!wrote_ok) {
        (void)unlink(tmp_buf);
        return false;
    }
    /* Prefer link(2) for immutable publish without replacing an existing reader's inode;
     * fall back to rename(2) on filesystems without hardlink support. */
    if (link(tmp_buf, dst_buf) == 0) {
        (void)unlink(tmp_buf);
        return true;
    }
    int err = errno;
    if (err == EEXIST) {
        (void)unlink(tmp_buf);
        return is_valid_cached_file(dst_buf);
    }
    if (err == EPERM || err == EACCES || err == ENOSYS || err == EOPNOTSUPP || err == EXDEV) {
        if (rename(tmp_buf, dst_buf) == 0) {
            return true;
        }
    }
    (void)unlink(tmp_buf);
    return is_valid_cached_file(dst_buf);
#endif
}
