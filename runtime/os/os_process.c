/*
 * Hosted process primitives for std/os:
 *   - Process arguments (Windows GetCommandLineW pure C11 parser, POSIX argc/argv)
 *   - Environment variables (get / enumerate / set / unset)
 *   - Working directory (cwd / set_cwd)
 *   - Process identity & immediate termination (pid / exit / abort)
 *
 * Zero shell32.dll dependency on Windows (kernel32.dll only, -nostdlib compatible).
 */

#if !defined(_WIN32)
extern char **environ;
static int32_t g_cev_proc_argc = 0;
static char **g_cev_proc_argv = NULL;

static char **cev_posix_environ(void) {
#if defined(__APPLE__)
    char ***ep = _NSGetEnviron();
    return (ep != NULL) ? *ep : NULL;
#else
    return environ;
#endif
}
#endif

void cev_os_set_process_args(int32_t argc, char **argv) {
#if defined(_WIN32)
    (void)argc;
    (void)argv;
#else
    g_cev_proc_argc = (argc > 0 && argv != NULL) ? argc : 0;
    g_cev_proc_argv = argv;
#endif
}

#if defined(_WIN32)

/* Convert UTF-8 (no NUL) into heap/stack NUL-terminated UTF-16LE buffer.
 * Returns 1 on success, 0 on invalid UTF-8 / embedded NUL, -1 on OOM. */
static int cev_win_utf8_to_wide_allow_empty(const uint8_t *src,
                                            uint64_t len,
                                            wchar_t *stack_buf,
                                            size_t stack_cap,
                                            wchar_t **out_w) {
    *out_w = NULL;
    if (len == 0u) {
        stack_buf[0] = L'\0';
        *out_w = stack_buf;
        return 1;
    }
    if (src == NULL || len > (uint64_t)INT_MAX || !cev_validate_utf8_no_nul(src, len)) {
        return 0;
    }
    int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                   (LPCCH)src, (int)len, NULL, 0);
    if (wlen <= 0) {
        return 0;
    }
    wchar_t *wbuf = stack_buf;
    if ((size_t)wlen + 1u > stack_cap) {
        wbuf = (wchar_t *)cev_heap_alloc(((size_t)wlen + 1u) * sizeof(wchar_t));
        if (wbuf == NULL) {
            return -1;
        }
    }
    int conv = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                   (LPCCH)src, (int)len, wbuf, wlen);
    if (conv <= 0) {
        if (wbuf != stack_buf) cev_heap_free(wbuf);
        return 0;
    }
    wbuf[wlen] = L'\0';
    *out_w = wbuf;
    return 1;
}

/* Append a UTF-16LE slice as UTF-8 + NUL into out_buf (if write_out && fits),
 * always advancing *pos by exact UTF-8 byte count + 1.
 * Returns 1 on success, 0 on invalid UTF-16. */
static int cev_win_pack_wide_as_utf8_nul(const wchar_t *wsrc,
                                         int wlen,
                                         uint8_t *out_buf,
                                         uint64_t cap,
                                         uint64_t *pos) {
    int u8len = 0;
    if (wlen > 0) {
        u8len = WideCharToMultiByte(CP_UTF8, 0, wsrc, wlen, NULL, 0, NULL, NULL);
        if (u8len <= 0) {
            return 0;
        }
    }
    uint64_t need = (uint64_t)u8len + 1u;
    if (out_buf != NULL && (*pos + need) <= cap) {
        if (u8len > 0) {
            int got = WideCharToMultiByte(CP_UTF8, 0, wsrc, wlen,
                                          (LPSTR)(out_buf + *pos), u8len, NULL, NULL);
            if (got <= 0) {
                return 0;
            }
        }
        out_buf[*pos + (uint64_t)u8len] = 0u;
    }
    *pos += need;
    return 1;
}

/* Pure-C11 Win32 MSVC command-line parser (no shell32.dll dependency).
 * Follows standard Microsoft CRT parse_cmdline rules for argv[0] and argv[1..]. */
static int32_t cev_win_pack_cmdline(uint8_t *out_buf,
                                    uint64_t cap,
                                    uint64_t *out_needed,
                                    uint64_t *out_count) {
    LPCWSTR cmd = GetCommandLineW();
    if (cmd == NULL) {
        *out_needed = 0u;
        *out_count = 0u;
        return 0;
    }
    size_t cmd_len = 0u;
    while (cmd[cmd_len] != L'\0') {
        cmd_len++;
    }
    wchar_t stack_arg[512];
    wchar_t *arg_buf = stack_arg;
    size_t arg_cap = sizeof(stack_arg) / sizeof(stack_arg[0]);
    if (cmd_len + 1u > arg_cap) {
        arg_buf = (wchar_t *)cev_heap_alloc((cmd_len + 1u) * sizeof(wchar_t));
        if (arg_buf == NULL) {
            return (int32_t)ERROR_OUTOFMEMORY;
        }
        arg_cap = cmd_len + 1u;
    }

    uint64_t pos = 0u;
    uint64_t count = 0u;
    const wchar_t *p = cmd;

    /* Skip leading whitespace before argv[0]. */
    while (*p == L' ' || *p == L'\t') {
        p++;
    }
    if (*p != L'\0') {
        /* Parse argv[0]: quotes toggle whitespace splitting, backslashes are literal. */
        size_t alen = 0u;
        int in_quote = 0;
        while (*p != L'\0') {
            if (*p == L'"') {
                in_quote = !in_quote;
                p++;
                continue;
            }
            if (!in_quote && (*p == L' ' || *p == L'\t')) {
                break;
            }
            if (alen < arg_cap) {
                arg_buf[alen++] = *p;
            }
            p++;
        }
        if (!cev_win_pack_wide_as_utf8_nul(arg_buf, (int)alen, out_buf, cap, &pos)) {
            if (arg_buf != stack_arg) cev_heap_free(arg_buf);
            return -5;
        }
        count++;
    }

    /* Parse argv[1..]: MSVC backslash-before-quote escaping rules. */
    for (;;) {
        while (*p == L' ' || *p == L'\t') {
            p++;
        }
        if (*p == L'\0') {
            break;
        }
        size_t alen = 0u;
        int in_quote = 0;
        while (*p != L'\0') {
            if (!in_quote && (*p == L' ' || *p == L'\t')) {
                break;
            }
            if (*p == L'\\') {
                size_t bs = 0u;
                while (*p == L'\\') {
                    bs++;
                    p++;
                }
                if (*p == L'"') {
                    for (size_t k = 0u; k < (bs / 2u); ++k) {
                        if (alen < arg_cap) arg_buf[alen++] = L'\\';
                    }
                    if ((bs & 1u) != 0u) {
                        if (alen < arg_cap) arg_buf[alen++] = L'"';
                        p++;
                    } else {
                        /* Even backslashes followed by quote: quote toggles/escapes. */
                        if (in_quote && p[1] == L'"') {
                            if (alen < arg_cap) arg_buf[alen++] = L'"';
                            p += 2;
                        } else {
                            in_quote = !in_quote;
                            p++;
                        }
                    }
                } else {
                    for (size_t k = 0u; k < bs; ++k) {
                        if (alen < arg_cap) arg_buf[alen++] = L'\\';
                    }
                }
            } else if (*p == L'"') {
                if (in_quote && p[1] == L'"') {
                    if (alen < arg_cap) arg_buf[alen++] = L'"';
                    p += 2;
                } else {
                    in_quote = !in_quote;
                    p++;
                }
            } else {
                if (alen < arg_cap) arg_buf[alen++] = *p;
                p++;
            }
        }
        if (!cev_win_pack_wide_as_utf8_nul(arg_buf, (int)alen, out_buf, cap, &pos)) {
            if (arg_buf != stack_arg) cev_heap_free(arg_buf);
            return -5;
        }
        count++;
    }

    if (arg_buf != stack_arg) {
        cev_heap_free(arg_buf);
    }
    *out_needed = pos;
    *out_count = count;
    if (pos > cap) {
        return -2; /* Buffer too small */
    }
    return 0;
}

#endif /* _WIN32 */

/*
 * Return codes for cev_os_args_pack / cev_os_env_* / cev_os_cwd_*:
 *   0  : success
 *  -1  : not found
 *  -2  : buffer too small (*out_needed updated with exact required bytes)
 *  -4  : invalid argument
 *  -5  : invalid UTF-8
 *  -6  : out of memory
 *  >0  : platform OS error code
 */

int32_t cev_os_args_pack(uint8_t *out_buf,
                         uint64_t cap,
                         uint64_t *out_needed,
                         uint64_t *out_count) {
    if (out_needed == NULL || out_count == NULL) {
        return -4;
    }
    *out_needed = 0u;
    *out_count = 0u;
#if defined(_WIN32)
    return cev_win_pack_cmdline(out_buf, cap, out_needed, out_count);
#else
    uint64_t total = 0u;
    int32_t argc = g_cev_proc_argc;
    char **argv = g_cev_proc_argv;
    for (int32_t i = 0; i < argc; ++i) {
        const char *s = (argv != NULL && argv[i] != NULL) ? argv[i] : "";
        size_t slen = strlen(s);
        if (out_buf != NULL && (total + (uint64_t)slen + 1u) <= cap) {
            if (slen > 0u) {
                memcpy(out_buf + total, s, slen);
            }
            out_buf[total + (uint64_t)slen] = 0u;
        }
        total += (uint64_t)slen + 1u;
    }
    *out_needed = total;
    *out_count = (uint64_t)argc;
    if (total > cap) {
        return -2;
    }
    return 0;
#endif
}

static int cev_env_name_valid(const uint8_t *name, uint64_t len) {
    if (name == NULL || len == 0u) {
        return 0;
    }
    if (!cev_validate_utf8_no_nul(name, len)) {
        return 0;
    }
    for (uint64_t i = 0u; i < len; ++i) {
        if (name[i] == (uint8_t)'=') {
            return 0;
        }
    }
    return 1;
}

int32_t cev_os_env_get(const uint8_t *name,
                       uint64_t name_len,
                       uint8_t *out_buf,
                       uint64_t cap,
                       uint64_t *out_needed) {
    if (out_needed == NULL || !cev_env_name_valid(name, name_len)) {
        return -4;
    }
    *out_needed = 0u;
#if defined(_WIN32)
    wchar_t wname_stack[256];
    wchar_t *wname = NULL;
    int conv_ok = cev_win_utf8_to_wide_allow_empty(
        name, name_len, wname_stack, sizeof(wname_stack) / sizeof(wname_stack[0]), &wname);
    if (conv_ok <= 0) {
        return (conv_ok < 0) ? -6 : -4;
    }
    SetLastError(0u);
    DWORD wneed = GetEnvironmentVariableW(wname, NULL, 0u);
    if (wneed == 0u) {
        DWORD e = GetLastError();
        if (wname != wname_stack) cev_heap_free(wname);
        if (e == ERROR_ENVVAR_NOT_FOUND) {
            return -1;
        }
        if (e == 0u) {
            *out_needed = 0u;
            return 0; /* Exists with empty value */
        }
        return (int32_t)e;
    }
    wchar_t wval_stack[512];
    wchar_t *wval = wval_stack;
    if ((size_t)wneed > sizeof(wval_stack) / sizeof(wval_stack[0])) {
        wval = (wchar_t *)cev_heap_alloc((size_t)wneed * sizeof(wchar_t));
        if (wval == NULL) {
            if (wname != wname_stack) cev_heap_free(wname);
            return -6;
        }
    }
    DWORD got = GetEnvironmentVariableW(wname, wval, wneed);
    if (wname != wname_stack) cev_heap_free(wname);
    if (got == 0u) {
        DWORD e = GetLastError();
        if (wval != wval_stack) cev_heap_free(wval);
        if (e == ERROR_ENVVAR_NOT_FOUND) {
            return -1;
        }
        *out_needed = 0u;
        return 0;
    }
    int u8len = WideCharToMultiByte(CP_UTF8, 0, wval, (int)got, NULL, 0, NULL, NULL);
    if (u8len < 0) {
        if (wval != wval_stack) cev_heap_free(wval);
        return -5;
    }
    *out_needed = (uint64_t)u8len;
    if ((uint64_t)u8len > cap) {
        if (wval != wval_stack) cev_heap_free(wval);
        return -2;
    }
    if (u8len > 0 && out_buf != NULL) {
        int written = WideCharToMultiByte(CP_UTF8, 0, wval, (int)got,
                                          (LPSTR)out_buf, u8len, NULL, NULL);
        if (written <= 0) {
            if (wval != wval_stack) cev_heap_free(wval);
            return -5;
        }
    }
    if (wval != wval_stack) cev_heap_free(wval);
    return 0;
#else
    char **envp = cev_posix_environ();
    if (envp == NULL) {
        return -1;
    }
    for (size_t i = 0u; envp[i] != NULL; ++i) {
        const char *entry = envp[i];
        if (strncmp(entry, (const char *)name, (size_t)name_len) == 0 &&
            entry[name_len] == '=') {
            const char *val = entry + name_len + 1u;
            size_t vlen = strlen(val);
            *out_needed = (uint64_t)vlen;
            if ((uint64_t)vlen > cap) {
                return -2;
            }
            if (vlen > 0u && out_buf != NULL) {
                memcpy(out_buf, val, vlen);
            }
            return 0;
        }
    }
    return -1;
#endif
}

int32_t cev_os_env_pack_all(uint8_t *out_buf,
                            uint64_t cap,
                            uint64_t *out_needed,
                            uint64_t *out_count) {
    if (out_needed == NULL || out_count == NULL) {
        return -4;
    }
    *out_needed = 0u;
    *out_count = 0u;
#if defined(_WIN32)
    LPWCH block = GetEnvironmentStringsW();
    if (block == NULL) {
        DWORD e = GetLastError();
        return (e != 0u) ? (int32_t)e : (int32_t)ERROR_GEN_FAILURE;
    }
    uint64_t pos = 0u;
    uint64_t count = 0u;
    const wchar_t *p = block;
    while (*p != L'\0') {
        size_t len = 0u;
        while (p[len] != L'\0') {
            len++;
        }
        /* Skip Windows internal drive-cwd entries starting with '=' (e.g. "=C:=C:\..."). */
        if (len > 0u && p[0] != L'=') {
            size_t eq = 0u;
            while (eq < len && p[eq] != L'=') {
                eq++;
            }
            if (eq > 0u && eq < len) {
                if (!cev_win_pack_wide_as_utf8_nul(p, (int)eq, out_buf, cap, &pos) ||
                    !cev_win_pack_wide_as_utf8_nul(p + eq + 1u, (int)(len - eq - 1u), out_buf, cap, &pos)) {
                    FreeEnvironmentStringsW(block);
                    return -5;
                }
                count++;
            }
        }
        p += len + 1u;
    }
    FreeEnvironmentStringsW(block);
    *out_needed = pos;
    *out_count = count;
    if (pos > cap) {
        return -2;
    }
    return 0;
#else
    char **envp = cev_posix_environ();
    uint64_t pos = 0u;
    uint64_t count = 0u;
    if (envp != NULL) {
        for (size_t i = 0u; envp[i] != NULL; ++i) {
            const char *entry = envp[i];
            const char *eq = strchr(entry, '=');
            if (eq == NULL || eq == entry) {
                continue;
            }
            size_t klen = (size_t)(eq - entry);
            const char *val = eq + 1;
            size_t vlen = strlen(val);
            if (out_buf != NULL && (pos + (uint64_t)klen + 1u + (uint64_t)vlen + 1u) <= cap) {
                memcpy(out_buf + pos, entry, klen);
                out_buf[pos + (uint64_t)klen] = 0u;
                if (vlen > 0u) {
                    memcpy(out_buf + pos + (uint64_t)klen + 1u, val, vlen);
                }
                out_buf[pos + (uint64_t)klen + 1u + (uint64_t)vlen] = 0u;
            }
            pos += (uint64_t)klen + 1u + (uint64_t)vlen + 1u;
            count++;
        }
    }
    *out_needed = pos;
    *out_count = count;
    if (pos > cap) {
        return -2;
    }
    return 0;
#endif
}

int32_t cev_os_env_set(const uint8_t *name,
                       uint64_t name_len,
                       const uint8_t *val,
                       uint64_t val_len) {
    if (!cev_env_name_valid(name, name_len)) {
        return -4;
    }
    if (val_len > 0u && (val == NULL || !cev_validate_utf8_no_nul(val, val_len))) {
        return -4;
    }
#if defined(_WIN32)
    wchar_t wname_stack[256];
    wchar_t wval_stack[512];
    wchar_t *wname = NULL;
    wchar_t *wval = NULL;
    int ok1 = cev_win_utf8_to_wide_allow_empty(
        name, name_len, wname_stack, sizeof(wname_stack) / sizeof(wname_stack[0]), &wname);
    if (ok1 <= 0) {
        return (ok1 < 0) ? (int32_t)ERROR_OUTOFMEMORY : -4;
    }
    int ok2 = cev_win_utf8_to_wide_allow_empty(
        val, val_len, wval_stack, sizeof(wval_stack) / sizeof(wval_stack[0]), &wval);
    if (ok2 <= 0) {
        if (wname != wname_stack) cev_heap_free(wname);
        return (ok2 < 0) ? (int32_t)ERROR_OUTOFMEMORY : -4;
    }
    BOOL ok = SetEnvironmentVariableW(wname, wval);
    DWORD err = ok ? 0u : GetLastError();
    if (wval != wval_stack) cev_heap_free(wval);
    if (wname != wname_stack) cev_heap_free(wname);
    return ok ? 0 : (err != 0u ? (int32_t)err : (int32_t)ERROR_GEN_FAILURE);
#else
    char nstack[256];
    char vstack[512];
    char *cname = nstack;
    char *cval = vstack;
    if (name_len + 1u > sizeof(nstack)) {
        cname = (char *)cev_heap_alloc((size_t)name_len + 1u);
        if (cname == NULL) return (int32_t)ENOMEM;
    }
    if (val_len + 1u > sizeof(vstack)) {
        cval = (char *)cev_heap_alloc((size_t)val_len + 1u);
        if (cval == NULL) {
            if (cname != nstack) cev_heap_free(cname);
            return (int32_t)ENOMEM;
        }
    }
    memcpy(cname, name, (size_t)name_len);
    cname[name_len] = '\0';
    if (val_len > 0u) {
        memcpy(cval, val, (size_t)val_len);
    }
    cval[val_len] = '\0';
    int rc = setenv(cname, cval, 1);
    int e = (rc != 0) ? errno : 0;
    if (cval != vstack) cev_heap_free(cval);
    if (cname != nstack) cev_heap_free(cname);
    return (rc == 0) ? 0 : (e > 0 ? (int32_t)e : (int32_t)EINVAL);
#endif
}

int32_t cev_os_env_unset(const uint8_t *name, uint64_t name_len) {
    if (!cev_env_name_valid(name, name_len)) {
        return -4;
    }
#if defined(_WIN32)
    wchar_t wname_stack[256];
    wchar_t *wname = NULL;
    int ok1 = cev_win_utf8_to_wide_allow_empty(
        name, name_len, wname_stack, sizeof(wname_stack) / sizeof(wname_stack[0]), &wname);
    if (ok1 <= 0) {
        return (ok1 < 0) ? (int32_t)ERROR_OUTOFMEMORY : -4;
    }
    BOOL ok = SetEnvironmentVariableW(wname, NULL);
    DWORD err = ok ? 0u : GetLastError();
    if (wname != wname_stack) cev_heap_free(wname);
    if (!ok && err == ERROR_ENVVAR_NOT_FOUND) {
        return 0; /* Idempotent unset, matching POSIX unsetenv */
    }
    return ok ? 0 : (err != 0u ? (int32_t)err : (int32_t)ERROR_GEN_FAILURE);
#else
    char nstack[256];
    char *cname = nstack;
    if (name_len + 1u > sizeof(nstack)) {
        cname = (char *)cev_heap_alloc((size_t)name_len + 1u);
        if (cname == NULL) return (int32_t)ENOMEM;
    }
    memcpy(cname, name, (size_t)name_len);
    cname[name_len] = '\0';
    int rc = unsetenv(cname);
    int e = (rc != 0) ? errno : 0;
    if (cname != nstack) cev_heap_free(cname);
    return (rc == 0) ? 0 : (e > 0 ? (int32_t)e : (int32_t)EINVAL);
#endif
}

int32_t cev_os_cwd_get(uint8_t *out_buf, uint64_t cap, uint64_t *out_needed) {
    if (out_needed == NULL) {
        return -4;
    }
    *out_needed = 0u;
#if defined(_WIN32)
    DWORD wneed = GetCurrentDirectoryW(0u, NULL);
    if (wneed == 0u) {
        DWORD e = GetLastError();
        return (e != 0u) ? (int32_t)e : (int32_t)ERROR_GEN_FAILURE;
    }
    wchar_t wstack[512];
    wchar_t *wbuf = wstack;
    if ((size_t)wneed > sizeof(wstack) / sizeof(wstack[0])) {
        wbuf = (wchar_t *)cev_heap_alloc((size_t)wneed * sizeof(wchar_t));
        if (wbuf == NULL) {
            return (int32_t)ERROR_OUTOFMEMORY;
        }
    }
    DWORD got = GetCurrentDirectoryW(wneed, wbuf);
    if (got == 0u || got >= wneed) {
        DWORD e = GetLastError();
        if (wbuf != wstack) cev_heap_free(wbuf);
        return (e != 0u) ? (int32_t)e : (int32_t)ERROR_GEN_FAILURE;
    }
    int u8len = WideCharToMultiByte(CP_UTF8, 0, wbuf, (int)got, NULL, 0, NULL, NULL);
    if (u8len < 0) {
        if (wbuf != wstack) cev_heap_free(wbuf);
        return -5;
    }
    *out_needed = (uint64_t)u8len;
    if ((uint64_t)u8len > cap) {
        if (wbuf != wstack) cev_heap_free(wbuf);
        return -2;
    }
    if (u8len > 0 && out_buf != NULL) {
        int written = WideCharToMultiByte(CP_UTF8, 0, wbuf, (int)got,
                                          (LPSTR)out_buf, u8len, NULL, NULL);
        if (written <= 0) {
            if (wbuf != wstack) cev_heap_free(wbuf);
            return -5;
        }
    }
    if (wbuf != wstack) cev_heap_free(wbuf);
    return 0;
#else
    char stack_buf[1024];
    char *tmp = stack_buf;
    size_t tmp_cap = sizeof(stack_buf);
    for (;;) {
        if (getcwd(tmp, tmp_cap) != NULL) {
            size_t len = strlen(tmp);
            *out_needed = (uint64_t)len;
            if ((uint64_t)len > cap) {
                if (tmp != stack_buf) cev_heap_free(tmp);
                return -2;
            }
            if (len > 0u && out_buf != NULL) {
                memcpy(out_buf, tmp, len);
            }
            if (tmp != stack_buf) cev_heap_free(tmp);
            return 0;
        }
        int e = errno;
        if (e != ERANGE || tmp_cap >= (1u << 20)) {
            if (tmp != stack_buf) cev_heap_free(tmp);
            return (e > 0) ? (int32_t)e : (int32_t)EIO;
        }
        size_t next_cap = tmp_cap * 2u;
        char *next_buf = (char *)cev_heap_alloc(next_cap);
        if (tmp != stack_buf) cev_heap_free(tmp);
        if (next_buf == NULL) {
            return (int32_t)ENOMEM;
        }
        tmp = next_buf;
        tmp_cap = next_cap;
    }
#endif
}

int32_t cev_os_cwd_set(const uint8_t *dir, uint64_t dir_len) {
    if (dir == NULL || dir_len == 0u || !cev_validate_utf8_no_nul(dir, dir_len)) {
        return -4;
    }
#if defined(_WIN32)
    wchar_t wstack[512];
    wchar_t *wdir = NULL;
    int ok_conv = cev_win_utf8_to_wide_allow_empty(
        dir, dir_len, wstack, sizeof(wstack) / sizeof(wstack[0]), &wdir);
    if (ok_conv <= 0) {
        return (ok_conv < 0) ? (int32_t)ERROR_OUTOFMEMORY : -4;
    }
    BOOL ok = SetCurrentDirectoryW(wdir);
    DWORD err = ok ? 0u : GetLastError();
    if (wdir != wstack) cev_heap_free(wdir);
    return ok ? 0 : (err != 0u ? (int32_t)err : (int32_t)ERROR_GEN_FAILURE);
#else
    char stack_buf[512];
    char *cdir = stack_buf;
    if (dir_len + 1u > sizeof(stack_buf)) {
        cdir = (char *)cev_heap_alloc((size_t)dir_len + 1u);
        if (cdir == NULL) return (int32_t)ENOMEM;
    }
    memcpy(cdir, dir, (size_t)dir_len);
    cdir[dir_len] = '\0';
    int rc = chdir(cdir);
    int e = (rc != 0) ? errno : 0;
    if (cdir != stack_buf) cev_heap_free(cdir);
    return (rc == 0) ? 0 : (e > 0 ? (int32_t)e : (int32_t)EINVAL);
#endif
}

uint32_t cev_os_pid(void) {
#if defined(_WIN32)
    return (uint32_t)GetCurrentProcessId();
#else
    return (uint32_t)getpid();
#endif
}

void cev_os_exit_now(int32_t code) {
#if defined(_WIN32)
    ExitProcess((UINT)code);
#else
    _exit((int)code);
#endif
}

void cev_os_abort_now(void) {
#if defined(_WIN32)
    TerminateProcess(GetCurrentProcess(), 3u);
    for (;;) {
    }
#else
    abort();
#endif
}
