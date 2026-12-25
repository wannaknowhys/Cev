#if defined(_WIN32)
#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <windows.h>
#else
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif

#include "proc.h"

#include <stdlib.h>
#include <string.h>

void cev_argv_init(CevArgv *v) {
    v->items = NULL;
    v->count = 0u;
    v->cap = 0u;
    v->oom = false;
}

void cev_argv_free(CevArgv *v) {
    if (v->items != NULL) {
        for (size_t i = 0u; i < v->count; i++) {
            free(v->items[i]);
        }
        free(v->items);
    }
    v->items = NULL;
    v->count = 0u;
    v->cap = 0u;
    v->oom = false;
}

static bool cev_argv_reserve(CevArgv *v, size_t need_slots) {
    if (v->oom) {
        return false;
    }
    if (need_slots <= v->cap) {
        return true;
    }
    size_t next_cap = v->cap == 0u ? 16u : v->cap;
    while (next_cap < need_slots) {
        if (next_cap > ((size_t)-1) / 2u) {
            v->oom = true;
            return false;
        }
        next_cap *= 2u;
    }
    char **grown = (char **)realloc(v->items, next_cap * sizeof(char *));
    if (grown == NULL) {
        v->oom = true;
        return false;
    }
    v->items = grown;
    v->cap = next_cap;
    return true;
}

bool cev_argv_push_n(CevArgv *v, const char *arg, size_t len) {
    if (v == NULL || arg == NULL || v->oom) {
        if (v != NULL) {
            v->oom = true;
        }
        return false;
    }
    /* Reserve space for the new entry plus trailing NULL terminator for posix_spawnp. */
    if (!cev_argv_reserve(v, v->count + 2u)) {
        return false;
    }
    char *copy = (char *)malloc(len + 1u);
    if (copy == NULL) {
        v->oom = true;
        return false;
    }
    if (len > 0u) {
        memcpy(copy, arg, len);
    }
    copy[len] = '\0';
    v->items[v->count++] = copy;
    v->items[v->count] = NULL;
    return true;
}

bool cev_argv_push(CevArgv *v, const char *arg) {
    if (arg == NULL) {
        if (v != NULL) {
            v->oom = true;
        }
        return false;
    }
    return cev_argv_push_n(v, arg, strlen(arg));
}

bool cev_argv_push_join(CevArgv *v, const char *a, const char *b) {
    if (v == NULL || a == NULL || b == NULL || v->oom) {
        if (v != NULL) {
            v->oom = true;
        }
        return false;
    }
    size_t la = strlen(a);
    size_t lb = strlen(b);
    if (!cev_argv_reserve(v, v->count + 2u)) {
        return false;
    }
    char *copy = (char *)malloc(la + lb + 1u);
    if (copy == NULL) {
        v->oom = true;
        return false;
    }
    if (la > 0u) {
        memcpy(copy, a, la);
    }
    if (lb > 0u) {
        memcpy(copy + la, b, lb);
    }
    copy[la + lb] = '\0';
    v->items[v->count++] = copy;
    v->items[v->count] = NULL;
    return true;
}

#if defined(_WIN32)
static wchar_t *utf8_to_wide(const char *s) {
    if (s == NULL) {
        return NULL;
    }
    int need = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (need <= 0) {
        return NULL;
    }
    wchar_t *w = (wchar_t *)malloc((size_t)need * sizeof(wchar_t));
    if (w == NULL) {
        return NULL;
    }
    if (MultiByteToWideChar(CP_UTF8, 0, s, -1, w, need) <= 0) {
        free(w);
        return NULL;
    }
    return w;
}
#endif

bool cev_proc_file_exists_utf8(const char *path) {
    if (path == NULL || path[0] == '\0') {
        return false;
    }
#if defined(_WIN32)
    wchar_t *wpath = utf8_to_wide(path);
    if (wpath == NULL) {
        return false;
    }
    DWORD attr = GetFileAttributesW(wpath);
    free(wpath);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
#endif
}

static bool cc_spec_is_existing_exe(const char *spec) {
    if (cev_proc_file_exists_utf8(spec)) {
        return true;
    }
#if defined(_WIN32)
    size_t len = strlen(spec);
    bool has_exe = (len >= 4u &&
                    spec[len - 4u] == '.' &&
                    (spec[len - 3u] == 'e' || spec[len - 3u] == 'E') &&
                    (spec[len - 2u] == 'x' || spec[len - 2u] == 'X') &&
                    (spec[len - 1u] == 'e' || spec[len - 1u] == 'E'));
    if (!has_exe) {
        char *with_exe = (char *)malloc(len + 5u);
        if (with_exe != NULL) {
            memcpy(with_exe, spec, len);
            memcpy(with_exe + len, ".exe", 5u);
            bool ok = cev_proc_file_exists_utf8(with_exe);
            free(with_exe);
            return ok;
        }
    }
#endif
    return false;
}

bool cev_argv_push_cc_spec(CevArgv *v, const char *cc_spec) {
    if (v == NULL || cc_spec == NULL || cc_spec[0] == '\0' || v->oom) {
        return false;
    }
    /* Preserve unquoted full paths containing spaces (e.g. C:\Program Files\LLVM\bin\clang.exe). */
    if (cc_spec_is_existing_exe(cc_spec)) {
        return cev_argv_push(v, cc_spec);
    }

    const char *p = cc_spec;
    bool pushed_any = false;
    while (*p != '\0') {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        const char *start = p;
        const char *end = p;
        if (*p == '"' || *p == '\'') {
            char q = *p++;
            start = p;
            while (*p != '\0' && *p != q) {
                p++;
            }
            end = p;
            if (*p == q) {
                p++;
            }
        } else {
            while (*p != '\0' && *p != ' ' && *p != '\t') {
                p++;
            }
            end = p;
        }
        if (!cev_argv_push_n(v, start, (size_t)(end - start))) {
            return false;
        }
        pushed_any = true;
    }
    return pushed_any && !v->oom;
}

#if defined(_WIN32)

typedef struct WideBuf {
    wchar_t *data;
    size_t len;
    size_t cap;
    bool oom;
} WideBuf;

static void wbuf_init(WideBuf *wb) {
    wb->data = NULL;
    wb->len = 0u;
    wb->cap = 0u;
    wb->oom = false;
}

static void wbuf_free(WideBuf *wb) {
    free(wb->data);
    wb->data = NULL;
    wb->len = 0u;
    wb->cap = 0u;
    wb->oom = false;
}

static bool wbuf_push(WideBuf *wb, wchar_t ch) {
    if (wb->oom) {
        return false;
    }
    if (wb->len + 2u > wb->cap) {
        size_t next_cap = wb->cap == 0u ? 128u : wb->cap * 2u;
        while (next_cap < wb->len + 2u) {
            if (next_cap > ((size_t)-1) / 2u) {
                wb->oom = true;
                return false;
            }
            next_cap *= 2u;
        }
        wchar_t *grown = (wchar_t *)realloc(wb->data, next_cap * sizeof(wchar_t));
        if (grown == NULL) {
            wb->oom = true;
            return false;
        }
        wb->data = grown;
        wb->cap = next_cap;
    }
    wb->data[wb->len++] = ch;
    wb->data[wb->len] = L'\0';
    return true;
}

static void wbuf_append_win32_arg(WideBuf *wb, const wchar_t *arg) {
    bool need_quote = (arg[0] == L'\0');
    for (const wchar_t *p = arg; *p != L'\0'; p++) {
        if (*p == L' ' || *p == L'\t' || *p == L'\n' || *p == L'\v' || *p == L'"') {
            need_quote = true;
            break;
        }
    }
    if (!need_quote) {
        for (const wchar_t *p = arg; *p != L'\0'; p++) {
            (void)wbuf_push(wb, *p);
        }
        return;
    }
    (void)wbuf_push(wb, L'"');
    const wchar_t *p = arg;
    while (*p != L'\0') {
        size_t bs = 0u;
        while (*p == L'\\') {
            bs++;
            p++;
        }
        if (*p == L'\0') {
            for (size_t i = 0u; i < bs * 2u; i++) {
                (void)wbuf_push(wb, L'\\');
            }
            break;
        }
        if (*p == L'"') {
            for (size_t i = 0u; i < bs * 2u + 1u; i++) {
                (void)wbuf_push(wb, L'\\');
            }
            (void)wbuf_push(wb, L'"');
            p++;
        } else {
            for (size_t i = 0u; i < bs; i++) {
                (void)wbuf_push(wb, L'\\');
            }
            (void)wbuf_push(wb, *p);
            p++;
        }
    }
    (void)wbuf_push(wb, L'"');
}

static wchar_t *build_win32_cmdline(const CevArgv *argv) {
    WideBuf wb;
    wbuf_init(&wb);
    for (size_t i = 0u; i < argv->count; i++) {
        if (i > 0u) {
            (void)wbuf_push(&wb, L' ');
        }
        wchar_t *warg = utf8_to_wide(argv->items[i]);
        if (warg == NULL) {
            wbuf_free(&wb);
            return NULL;
        }
        wbuf_append_win32_arg(&wb, warg);
        free(warg);
        if (wb.oom) {
            wbuf_free(&wb);
            return NULL;
        }
    }
    return wb.data;
}

static HANDLE open_win32_nul_write(void) {
    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    return CreateFileW(L"NUL",
                       GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE,
                       &sa,
                       OPEN_EXISTING,
                       FILE_ATTRIBUTE_NORMAL,
                       NULL);
}

bool cev_proc_run(const CevArgv *argv, const CevProcOpts *opts) {
    if (argv == NULL || argv->oom || argv->count == 0u) {
        return false;
    }
    wchar_t *cmdline = build_win32_cmdline(argv);
    if (cmdline == NULL) {
        return false;
    }

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);

    HANDLE h_nul = INVALID_HANDLE_VALUE;
    bool quiet = (opts != NULL && opts->quiet);
    if (quiet) {
        h_nul = open_win32_nul_write();
        if (h_nul == INVALID_HANDLE_VALUE) {
            free(cmdline);
            return false;
        }
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        si.hStdOutput = h_nul;
        si.hStdError = h_nul;
    }

    BOOL ok = CreateProcessW(NULL,
                             cmdline,
                             NULL,
                             NULL,
                             TRUE,
                             0,
                             NULL,
                             NULL,
                             &si,
                             &pi);
    free(cmdline);
    if (h_nul != INVALID_HANDLE_VALUE) {
        CloseHandle(h_nul);
    }
    if (!ok) {
        return false;
    }

    DWORD wait_rc = WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exit_code = 1u;
    bool got_code = (wait_rc == WAIT_OBJECT_0) && GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return got_code && exit_code == 0u;
}

bool cev_proc_capture_stdout(const CevArgv *argv, char *out_buf, size_t out_cap) {
    if (out_buf != NULL && out_cap > 0u) {
        out_buf[0] = '\0';
    }
    if (argv == NULL || argv->oom || argv->count == 0u || out_buf == NULL || out_cap == 0u) {
        return false;
    }
    wchar_t *cmdline = build_win32_cmdline(argv);
    if (cmdline == NULL) {
        return false;
    }

    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE h_read = NULL;
    HANDLE h_write = NULL;
    if (!CreatePipe(&h_read, &h_write, &sa, 0u)) {
        free(cmdline);
        return false;
    }
    (void)SetHandleInformation(h_read, HANDLE_FLAG_INHERIT, 0u);

    HANDLE h_nul = open_win32_nul_write();
    if (h_nul == INVALID_HANDLE_VALUE) {
        CloseHandle(h_read);
        CloseHandle(h_write);
        free(cmdline);
        return false;
    }

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = h_write;
    si.hStdError = h_nul;

    BOOL ok = CreateProcessW(NULL,
                             cmdline,
                             NULL,
                             NULL,
                             TRUE,
                             0,
                             NULL,
                             NULL,
                             &si,
                             &pi);
    free(cmdline);
    CloseHandle(h_write);
    CloseHandle(h_nul);
    if (!ok) {
        CloseHandle(h_read);
        return false;
    }

    size_t pos = 0u;
    char tmp[256];
    DWORD got = 0u;
    while (ReadFile(h_read, tmp, (DWORD)sizeof(tmp), &got, NULL) && got > 0u) {
        if (pos + 1u < out_cap) {
            size_t avail = out_cap - 1u - pos;
            size_t take = (size_t)got < avail ? (size_t)got : avail;
            memcpy(out_buf + pos, tmp, take);
            pos += take;
        }
    }
    out_buf[pos] = '\0';
    CloseHandle(h_read);

    DWORD wait_rc = WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exit_code = 1u;
    bool got_code = (wait_rc == WAIT_OBJECT_0) && GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return got_code && exit_code == 0u;
}

#else

bool cev_proc_run(const CevArgv *argv, const CevProcOpts *opts) {
    if (argv == NULL || argv->oom || argv->count == 0u) {
        return false;
    }
    bool quiet = (opts != NULL && opts->quiet);
    posix_spawn_file_actions_t actions;
    if (quiet) {
        if (posix_spawn_file_actions_init(&actions) != 0) {
            return false;
        }
        if (posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0) != 0 ||
            posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0) != 0) {
            (void)posix_spawn_file_actions_destroy(&actions);
            return false;
        }
    }

    pid_t pid = 0;
    int rc = posix_spawnp(&pid,
                          argv->items[0],
                          quiet ? &actions : NULL,
                          NULL,
                          argv->items,
                          environ);
    if (quiet) {
        (void)posix_spawn_file_actions_destroy(&actions);
    }
    if (rc != 0) {
        return false;
    }

    int status = 0;
    pid_t w;
    do {
        w = waitpid(pid, &status, 0);
    } while (w < 0 && errno == EINTR);
    return w == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

bool cev_proc_capture_stdout(const CevArgv *argv, char *out_buf, size_t out_cap) {
    if (out_buf != NULL && out_cap > 0u) {
        out_buf[0] = '\0';
    }
    if (argv == NULL || argv->oom || argv->count == 0u || out_buf == NULL || out_cap == 0u) {
        return false;
    }

    int pipefd[2];
    if (pipe(pipefd) != 0) {
        return false;
    }

    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return false;
    }
    if (posix_spawn_file_actions_addclose(&actions, pipefd[0]) != 0 ||
        posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO) != 0 ||
        posix_spawn_file_actions_addclose(&actions, pipefd[1]) != 0 ||
        posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0) != 0) {
        (void)posix_spawn_file_actions_destroy(&actions);
        close(pipefd[0]);
        close(pipefd[1]);
        return false;
    }

    pid_t pid = 0;
    int rc = posix_spawnp(&pid, argv->items[0], &actions, NULL, argv->items, environ);
    (void)posix_spawn_file_actions_destroy(&actions);
    close(pipefd[1]);
    if (rc != 0) {
        close(pipefd[0]);
        return false;
    }

    size_t pos = 0u;
    char tmp[256];
    for (;;) {
        ssize_t n = read(pipefd[0], tmp, sizeof(tmp));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
        if (pos + 1u < out_cap) {
            size_t avail = out_cap - 1u - pos;
            size_t take = (size_t)n < avail ? (size_t)n : avail;
            memcpy(out_buf + pos, tmp, take);
            pos += take;
        }
    }
    out_buf[pos] = '\0';
    close(pipefd[0]);

    int status = 0;
    pid_t w;
    do {
        w = waitpid(pid, &status, 0);
    } while (w < 0 && errno == EINTR);
    return w == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

#endif
