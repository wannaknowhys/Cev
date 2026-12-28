/* UTF-8 path validation, synchronous IO fallback, FS open/close, and error mapping. */

/*
 * ===========================================================================
 * Async IO Channel (CevIoReq) + Hosted std/fs Open/Close & Error Mapping
 * ===========================================================================
 */
static int cev_validate_utf8_no_nul(const uint8_t *p, uint64_t len) {
    if (p == NULL || len == 0u) {
        return 0;
    }
    uint64_t i = 0u;
    while (i < len) {
        uint8_t c = p[i];
        if (c == 0u) {
            return 0; /* Embedded NUL rejected */
        }
        if (c < 0x80u) {
            i += 1u;
        } else if ((c & 0xE0u) == 0xC0u) {
            if (i + 1u >= len) return 0;
            uint8_t c1 = p[i + 1u];
            if ((c1 & 0xC0u) != 0x80u) return 0;
            uint32_t cp = ((uint32_t)(c & 0x1Fu) << 6u) | (uint32_t)(c1 & 0x3Fu);
            if (cp < 0x80u) return 0; /* Overlong */
            i += 2u;
        } else if ((c & 0xF0u) == 0xE0u) {
            if (i + 2u >= len) return 0;
            uint8_t c1 = p[i + 1u];
            uint8_t c2 = p[i + 2u];
            if ((c1 & 0xC0u) != 0x80u || (c2 & 0xC0u) != 0x80u) return 0;
            uint32_t cp = ((uint32_t)(c & 0x0Fu) << 12u) |
                          ((uint32_t)(c1 & 0x3Fu) << 6u) |
                          (uint32_t)(c2 & 0x3Fu);
            if (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu)) return 0; /* Overlong / surrogate */
            i += 3u;
        } else if ((c & 0xF8u) == 0xF0u) {
            if (i + 3u >= len) return 0;
            uint8_t c1 = p[i + 1u];
            uint8_t c2 = p[i + 2u];
            uint8_t c3 = p[i + 3u];
            if ((c1 & 0xC0u) != 0x80u || (c2 & 0xC0u) != 0x80u || (c3 & 0xC0u) != 0x80u) return 0;
            uint32_t cp = ((uint32_t)(c & 0x07u) << 18u) |
                          ((uint32_t)(c1 & 0x3Fu) << 12u) |
                          ((uint32_t)(c2 & 0x3Fu) << 6u) |
                          (uint32_t)(c3 & 0x3Fu);
            if (cp < 0x10000u || cp > 0x10FFFFu) return 0;
            i += 4u;
        } else {
            return 0;
        }
    }
    return 1;
}

static void cev_os_io_exec_sync(const CevIoReq *req, CevCqe *out_cqe) {
    memset(out_cqe, 0, sizeof(*out_cqe));
#if defined(_WIN32)
    HANDLE h = (HANDLE)(uintptr_t)req->handle;
    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    ov.Offset = (DWORD)(req->offset & 0xFFFFFFFFULL);
    ov.OffsetHigh = (DWORD)(req->offset >> 32u);
    DWORD done = 0u;
    BOOL ok = FALSE;
    if (req->op == (uint32_t)CEV_IO_OP_READ_AT) {
        ok = ReadFile(h, req->buf, (DWORD)req->len, &done, &ov);
        if (!ok && GetLastError() == ERROR_HANDLE_EOF) {
            out_cqe->tag = 0u;
            out_cqe->payload[0] = 0u;
            return;
        }
    } else if (req->op == (uint32_t)CEV_IO_OP_WRITE_AT) {
        ok = WriteFile(h, req->buf, (DWORD)req->len, &done, &ov);
    } else {
        DWORD e = ERROR_INVALID_PARAMETER;
        out_cqe->tag = (uint32_t)e;
        out_cqe->payload[0] = (uint64_t)(-(int64_t)e);
        return;
    }
    if (!ok) {
        DWORD e = GetLastError();
        if (e == 0u) e = ERROR_GEN_FAILURE;
        out_cqe->tag = (uint32_t)e;
        out_cqe->payload[0] = (uint64_t)(-(int64_t)e);
        return;
    }
    out_cqe->tag = 0u;
    out_cqe->payload[0] = (uint64_t)done;
#else
    int fd = (int)req->handle;
    ssize_t n = -1;
    if (req->op == (uint32_t)CEV_IO_OP_READ_AT) {
        do {
            n = pread(fd, req->buf, (size_t)req->len, (off_t)req->offset);
        } while (n < 0 && errno == EINTR);
    } else if (req->op == (uint32_t)CEV_IO_OP_WRITE_AT) {
        do {
            n = pwrite(fd, req->buf, (size_t)req->len, (off_t)req->offset);
        } while (n < 0 && errno == EINTR);
    } else {
        int32_t e = EINVAL;
        out_cqe->tag = (uint32_t)e;
        out_cqe->payload[0] = (uint64_t)(-(int64_t)e);
        return;
    }
    if (n < 0) {
        int32_t e = (errno > 0) ? errno : EIO;
        out_cqe->tag = (uint32_t)e;
        out_cqe->payload[0] = (uint64_t)(-(int64_t)e);
        return;
    }
    out_cqe->tag = 0u;
    out_cqe->payload[0] = (uint64_t)n;
#endif
}

int32_t cev_os_fs_open(const uint8_t *path_ptr,
                       uint64_t path_len,
                       uint32_t access,
                       uint32_t disposition,
                       uint32_t perm,
                       uint32_t flags,
                       int64_t *out_handle) {
    if (out_handle == NULL || !cev_validate_utf8_no_nul(path_ptr, path_len)) {
        return -1;
    }
    if (access > 2u || disposition > 4u) {
        return -1;
    }
    /* ReadOnly + CreateAlways or TruncateExisting is invalid/truncating across platforms. */
    if (access == 0u && (disposition == 1u || disposition == 4u)) {
        return -1;
    }
    *out_handle = -1;
#if defined(_WIN32)
    (void)perm;
    if (path_len > (uint64_t)INT_MAX) {
        return -1;
    }
    int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                   (LPCCH)path_ptr, (int)path_len, NULL, 0);
    if (wlen <= 0) {
        return -1;
    }
    wchar_t stack_buf[512];
    wchar_t *wpath = stack_buf;
    if ((size_t)wlen + 1u > sizeof(stack_buf) / sizeof(stack_buf[0])) {
        wpath = (wchar_t *)cev_heap_alloc(((size_t)wlen + 1u) * sizeof(wchar_t));
        if (wpath == NULL) {
            return (int32_t)ERROR_OUTOFMEMORY;
        }
    }
    int conv = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                   (LPCCH)path_ptr, (int)path_len, wpath, wlen);
    if (conv <= 0) {
        if (wpath != stack_buf) cev_heap_free(wpath);
        return -1;
    }
    wpath[wlen] = L'\0';

    DWORD win_access = 0u;
    if (access == 0u) {
        win_access = GENERIC_READ;
    } else if (access == 1u) {
        win_access = GENERIC_WRITE;
    } else {
        win_access = GENERIC_READ | GENERIC_WRITE;
    }

    DWORD disp = OPEN_EXISTING;
    if (disposition == 0u) {
        disp = OPEN_EXISTING;
    } else if (disposition == 1u) {
        disp = CREATE_ALWAYS;
    } else if (disposition == 2u) {
        disp = OPEN_ALWAYS;
    } else if (disposition == 3u) {
        disp = CREATE_NEW;
    } else {
        disp = TRUNCATE_EXISTING;
    }

    int use_iocp = 0;
    HANDLE iocp_port = NULL;
    CevWorker *cur_w = cev_tls_get_worker();
    if (cur_w != NULL && cur_w->rt != NULL && cur_w->rt->os_state != NULL) {
        CevOsState *os = (CevOsState *)cur_w->rt->os_state;
        if (os->io_engine_active == (uint32_t)CEV_IO_ACTIVE_IOCP && os->iocp_handle != NULL) {
            use_iocp = 1;
            iocp_port = os->iocp_handle;
        }
    }

    DWORD attr = FILE_ATTRIBUTE_NORMAL;
    if (use_iocp) {
        attr |= FILE_FLAG_OVERLAPPED;
    }
    if ((flags & 1u) != 0u) {
        attr |= FILE_FLAG_NO_BUFFERING;
    }
    if ((flags & 2u) != 0u) {
        attr |= FILE_FLAG_WRITE_THROUGH;
    }

    DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    HANDLE h = CreateFileW(wpath, win_access, share, NULL, disp, attr, NULL);
    if (wpath != stack_buf) {
        cev_heap_free(wpath);
    }
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        return (e != 0u) ? (int32_t)e : (int32_t)ERROR_GEN_FAILURE;
    }
    if (use_iocp) {
        if (CreateIoCompletionPort(h, iocp_port, (ULONG_PTR)1u, 0u) == NULL) {
            DWORD e = GetLastError();
            CloseHandle(h);
            return (e != 0u) ? (int32_t)e : (int32_t)ERROR_GEN_FAILURE;
        }
    }
    *out_handle = (int64_t)(uintptr_t)h;
    return 0;
#else
    char stack_buf[1024];
    char *cpath = stack_buf;
    if (path_len + 1u > sizeof(stack_buf)) {
        cpath = (char *)cev_heap_alloc((size_t)path_len + 1u);
        if (cpath == NULL) {
            return ENOMEM;
        }
    }
    memcpy(cpath, path_ptr, (size_t)path_len);
    cpath[path_len] = '\0';

    int oflags = O_CLOEXEC;
    if (access == 0u) {
        oflags |= O_RDONLY;
    } else if (access == 1u) {
        oflags |= O_WRONLY;
    } else {
        oflags |= O_RDWR;
    }

    if (disposition == 1u) {
        oflags |= O_CREAT | O_TRUNC;
    } else if (disposition == 2u) {
        oflags |= O_CREAT;
    } else if (disposition == 3u) {
        oflags |= O_CREAT | O_EXCL;
    } else if (disposition == 4u) {
        oflags |= O_TRUNC;
    }

    if ((flags & 1u) != 0u) {
#if defined(O_DIRECT)
        oflags |= O_DIRECT;
#endif
    }
    if ((flags & 2u) != 0u) {
#if defined(O_DSYNC)
        oflags |= O_DSYNC;
#else
        oflags |= O_SYNC;
#endif
    }

    mode_t mode_bits = (perm == 0u) ? (mode_t)0666 : (mode_t)(perm & 07777u);
    int fd = -1;
    do {
        fd = open(cpath, oflags, mode_bits);
    } while (fd < 0 && errno == EINTR);
    int saved_err = errno;
    if (cpath != stack_buf) {
        cev_heap_free(cpath);
    }
    if (fd < 0) {
        return (saved_err > 0) ? (int32_t)saved_err : (int32_t)EIO;
    }
#if !defined(O_DIRECT) && defined(F_NOCACHE)
    if ((flags & 1u) != 0u) {
        if (fcntl(fd, F_NOCACHE, 1) != 0) {
            int fe = errno;
            close(fd);
            return (fe > 0) ? (int32_t)fe : (int32_t)EINVAL;
        }
    }
#endif
    *out_handle = (int64_t)fd;
    return 0;
#endif
}

int32_t cev_os_fs_close(int64_t handle) {
    if (handle < 0) {
        return -1;
    }
#if defined(_WIN32)
    if (!CloseHandle((HANDLE)(uintptr_t)handle)) {
        DWORD e = GetLastError();
        return (e != 0u) ? (int32_t)e : (int32_t)ERROR_GEN_FAILURE;
    }
    return 0;
#else
    if (close((int)handle) != 0) {
        int e = errno;
        return (e > 0) ? (int32_t)e : (int32_t)EIO;
    }
    return 0;
#endif
}

int32_t cev_os_fs_size(int64_t handle, uint64_t *out_size) {
    if (out_size == NULL) {
        return -1;
    }
    *out_size = 0u;
    if (handle < 0) {
        return -1;
    }
#if defined(_WIN32)
    LARGE_INTEGER li;
    li.QuadPart = 0;
    if (!GetFileSizeEx((HANDLE)(uintptr_t)handle, &li)) {
        DWORD e = GetLastError();
        return (e != 0u) ? (int32_t)e : (int32_t)ERROR_GEN_FAILURE;
    }
    if (li.QuadPart < 0) {
        return (int32_t)ERROR_INVALID_PARAMETER;
    }
    *out_size = (uint64_t)li.QuadPart;
    return 0;
#else
    struct stat st;
    if (fstat((int)handle, &st) != 0) {
        int e = errno;
        return (e > 0) ? (int32_t)e : (int32_t)EIO;
    }
    if (st.st_size < 0) {
        return (int32_t)EINVAL;
    }
    *out_size = (uint64_t)st.st_size;
    return 0;
#endif
}

#if defined(_WIN32)
/* Transparent UTF-8 console write/read helpers for Windows interactive TTYs.
 * Never mutates global console codepage (SetConsoleOutputCP / SetConsoleCP),
 * so parent cmd/pwsh codepages remain untouched even on trap or os.exit(). */
static volatile LONG g_cev_win_con_lock = 0;
static uint8_t g_cev_win_con_carry[2][4];
static uint8_t g_cev_win_con_carry_len[2] = {0u, 0u};

static uint8_t g_cev_win_in_pending[1024];
static size_t g_cev_win_in_pos = 0u;
static size_t g_cev_win_in_len = 0u;

static void cev_win_con_lock_acquire(void) {
    while (InterlockedCompareExchange(&g_cev_win_con_lock, 1, 0) != 0) {
        SwitchToThread();
    }
}

static void cev_win_con_lock_release(void) {
    InterlockedExchange(&g_cev_win_con_lock, 0);
}

/* Return number of trailing bytes (0..3) that start an incomplete UTF-8 sequence. */
static size_t cev_utf8_incomplete_tail(const uint8_t *p, size_t len) {
    if (len == 0u) {
        return 0u;
    }
    size_t check = (len < 3u) ? len : 3u;
    for (size_t back = 1u; back <= check; ++back) {
        uint8_t b = p[len - back];
        if (b < 0x80u) {
            return 0u; /* ASCII ends cleanly */
        }
        if ((b & 0xC0u) != 0x80u) {
            /* Found leading byte of a multi-byte sequence */
            size_t expected = 0u;
            if ((b & 0xE0u) == 0xC0u) expected = 2u;
            else if ((b & 0xF0u) == 0xE0u) expected = 3u;
            else if ((b & 0xF8u) == 0xF0u) expected = 4u;
            else return 0u; /* Invalid lead byte: let converter emit U+FFFD */
            return (back < expected) ? back : 0u;
        }
    }
    return 0u;
}

static int32_t cev_win_write_utf8_chunk_wide(HANDLE h, const uint8_t *p, size_t len) {
    size_t off = 0u;
    wchar_t wbuf[1024];
    while (off < len) {
        size_t take = len - off;
        if (take > 512u) {
            take = 512u;
            /* Avoid splitting a multi-byte UTF-8 sequence across internal 512B chunks. */
            size_t tail = cev_utf8_incomplete_tail(p + off, take);
            if (tail > 0u && tail < take) {
                take -= tail;
            }
        }
        int wlen = MultiByteToWideChar(CP_UTF8, 0, (LPCCH)(p + off), (int)take,
                                       wbuf, (int)(sizeof(wbuf) / sizeof(wbuf[0])));
        if (wlen > 0) {
            DWORD woff = 0u;
            while (woff < (DWORD)wlen) {
                DWORD wrote = 0u;
                if (!WriteConsoleW(h, wbuf + woff, (DWORD)wlen - woff, &wrote, NULL)) {
                    DWORD e = GetLastError();
                    return (e != 0u) ? (int32_t)e : (int32_t)ERROR_GEN_FAILURE;
                }
                if (wrote == 0u) {
                    break;
                }
                woff += wrote;
            }
        }
        off += take;
    }
    return 0;
}

static int32_t cev_win_console_write_utf8(HANDLE h, uint32_t stream_idx,
                                          const uint8_t *buf, size_t len) {
    if (len == 0u) {
        return 0;
    }
    cev_win_con_lock_acquire();
    int32_t rc = 0;
    uint8_t clen = g_cev_win_con_carry_len[stream_idx];
    size_t pos = 0u;
    if (clen > 0u) {
        uint8_t lead = g_cev_win_con_carry[stream_idx][0];
        size_t expected = 1u;
        if ((lead & 0xE0u) == 0xC0u) expected = 2u;
        else if ((lead & 0xF0u) == 0xE0u) expected = 3u;
        else if ((lead & 0xF8u) == 0xF0u) expected = 4u;
        while ((size_t)clen < expected && pos < len && (buf[pos] & 0xC0u) == 0x80u) {
            g_cev_win_con_carry[stream_idx][clen++] = buf[pos++];
        }
        if ((size_t)clen == expected || (pos < len && (buf[pos] & 0xC0u) != 0x80u)) {
            rc = cev_win_write_utf8_chunk_wide(h, g_cev_win_con_carry[stream_idx], (size_t)clen);
            g_cev_win_con_carry_len[stream_idx] = 0u;
            if (rc != 0) {
                cev_win_con_lock_release();
                return rc;
            }
        } else {
            g_cev_win_con_carry_len[stream_idx] = clen;
            cev_win_con_lock_release();
            return 0;
        }
    }
    size_t rem = len - pos;
    if (rem > 0u) {
        size_t tail = cev_utf8_incomplete_tail(buf + pos, rem);
        size_t main_len = rem - tail;
        if (main_len > 0u) {
            rc = cev_win_write_utf8_chunk_wide(h, buf + pos, main_len);
            if (rc != 0) {
                cev_win_con_lock_release();
                return rc;
            }
        }
        if (tail > 0u) {
            memcpy(g_cev_win_con_carry[stream_idx], buf + pos + main_len, tail);
            g_cev_win_con_carry_len[stream_idx] = (uint8_t)tail;
        }
    }
    cev_win_con_lock_release();
    return 0;
}

static int32_t cev_win_console_read_utf8(HANDLE h, uint8_t *buf, size_t len, uint64_t *out_read) {
    if (g_cev_win_in_pos < g_cev_win_in_len) {
        size_t avail = g_cev_win_in_len - g_cev_win_in_pos;
        size_t take = (len < avail) ? len : avail;
        memcpy(buf, g_cev_win_in_pending + g_cev_win_in_pos, take);
        g_cev_win_in_pos += take;
        if (g_cev_win_in_pos >= g_cev_win_in_len) {
            g_cev_win_in_pos = 0u;
            g_cev_win_in_len = 0u;
        }
        *out_read = (uint64_t)take;
        return 0;
    }
    wchar_t wbuf[257];
    DWORD got = 0u;
    if (!ReadConsoleW(h, wbuf, 256u, &got, NULL)) {
        DWORD e = GetLastError();
        return (e != 0u) ? (int32_t)e : (int32_t)ERROR_GEN_FAILURE;
    }
    if (got == 0u) {
        *out_read = 0u;
        return 0;
    }
    if (got > 0u && wbuf[got - 1u] >= 0xD800u && wbuf[got - 1u] <= 0xDBFFu) {
        DWORD extra = 0u;
        if (ReadConsoleW(h, wbuf + got, 1u, &extra, NULL) && extra == 1u) {
            got += 1u;
        }
    }
    int u8len = WideCharToMultiByte(CP_UTF8, 0, wbuf, (int)got,
                                    (LPSTR)g_cev_win_in_pending,
                                    (int)sizeof(g_cev_win_in_pending), NULL, NULL);
    if (u8len <= 0) {
        *out_read = 0u;
        return 0;
    }
    g_cev_win_in_pos = 0u;
    g_cev_win_in_len = (size_t)u8len;
    size_t take = (len < g_cev_win_in_len) ? len : g_cev_win_in_len;
    memcpy(buf, g_cev_win_in_pending, take);
    g_cev_win_in_pos = take;
    if (g_cev_win_in_pos >= g_cev_win_in_len) {
        g_cev_win_in_pos = 0u;
        g_cev_win_in_len = 0u;
    }
    *out_read = (uint64_t)take;
    return 0;
}
#endif

int32_t cev_os_stdio_is_tty(uint32_t stream_id) {
#if defined(_WIN32)
    DWORD std_id = 0u;
    if (stream_id == 0u) std_id = STD_INPUT_HANDLE;
    else if (stream_id == 1u) std_id = STD_OUTPUT_HANDLE;
    else if (stream_id == 2u) std_id = STD_ERROR_HANDLE;
    else return 0;
    HANDLE h = GetStdHandle(std_id);
    if (h == NULL || h == INVALID_HANDLE_VALUE) {
        return 0;
    }
    DWORD mode = 0u;
    return GetConsoleMode(h, &mode) ? 1 : 0;
#else
    if (stream_id > 2u) {
        return 0;
    }
    return isatty((int)stream_id) ? 1 : 0;
#endif
}

int32_t cev_os_stdio_write(uint32_t stream_id, const uint8_t *buf, uint64_t len, uint64_t *out_written) {
    if (out_written == NULL) {
        return -1;
    }
    *out_written = 0u;
    if (stream_id != 1u && stream_id != 2u) {
        return -1;
    }
    if (len == 0u) {
        return 0;
    }
    if (buf == NULL) {
        return -1;
    }
    uint64_t chunk = (len > 0x7FFFF000ull) ? 0x7FFFF000ull : len;
#if defined(_WIN32)
    DWORD std_id = (stream_id == 1u) ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE;
    HANDLE h = GetStdHandle(std_id);
    if (h == NULL || h == INVALID_HANDLE_VALUE) {
        return (int32_t)ERROR_INVALID_HANDLE;
    }
    DWORD mode = 0u;
    if (GetConsoleMode(h, &mode)) {
        int32_t rc = cev_win_console_write_utf8(h, (stream_id == 1u) ? 0u : 1u, buf, (size_t)chunk);
        if (rc != 0) {
            return rc;
        }
        *out_written = chunk;
        return 0;
    }
    DWORD done = 0u;
    if (!WriteFile(h, buf, (DWORD)chunk, &done, NULL)) {
        DWORD e = GetLastError();
        return (e != 0u) ? (int32_t)e : (int32_t)ERROR_GEN_FAILURE;
    }
    *out_written = (uint64_t)done;
    return 0;
#else
    int fd = (stream_id == 1u) ? 1 : 2;
    ssize_t n = -1;
    do {
        n = write(fd, buf, (size_t)chunk);
    } while (n < 0 && errno == EINTR);
    if (n < 0) {
        int e = errno;
        return (e > 0) ? (int32_t)e : (int32_t)EIO;
    }
    *out_written = (uint64_t)n;
    return 0;
#endif
}

int32_t cev_os_stdio_read(uint8_t *buf, uint64_t len, uint64_t *out_read) {
    if (out_read == NULL) {
        return -1;
    }
    *out_read = 0u;
    if (len == 0u) {
        return 0;
    }
    if (buf == NULL) {
        return -1;
    }
    uint64_t chunk = (len > 0x7FFFF000ull) ? 0x7FFFF000ull : len;
#if defined(_WIN32)
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    if (h == NULL || h == INVALID_HANDLE_VALUE) {
        return (int32_t)ERROR_INVALID_HANDLE;
    }
    DWORD mode = 0u;
    if (GetConsoleMode(h, &mode)) {
        return cev_win_console_read_utf8(h, buf, (size_t)chunk, out_read);
    }
    DWORD got = 0u;
    if (!ReadFile(h, buf, (DWORD)chunk, &got, NULL)) {
        DWORD e = GetLastError();
        if (e == ERROR_BROKEN_PIPE || e == ERROR_HANDLE_EOF) {
            *out_read = 0u;
            return 0;
        }
        return (e != 0u) ? (int32_t)e : (int32_t)ERROR_GEN_FAILURE;
    }
    *out_read = (uint64_t)got;
    return 0;
#else
    ssize_t n = -1;
    do {
        n = read(0, buf, (size_t)chunk);
    } while (n < 0 && errno == EINTR);
    if (n < 0) {
        int e = errno;
        return (e > 0) ? (int32_t)e : (int32_t)EIO;
    }
    *out_read = (uint64_t)n;
    return 0;
#endif
}

void cev_os_stderr_write_sync(const uint8_t *buf, uint64_t len) {
    if (buf == NULL || len == 0u) {
        return;
    }
    uint64_t off = 0u;
    while (off < len) {
        uint64_t written = 0u;
        int32_t rc = cev_os_stdio_write(2u, buf + off, len - off, &written);
        if (rc != 0 || written == 0u) {
            break;
        }
        off += written;
    }
}

/* Map platform OS error code to IoError variant kind: 1=NotFound, 2=Permission, 3=Busy, 4=Invalid, 5=Other, 6=AlreadyExists, 7=BrokenPipe. */
int32_t cev_os_io_err_kind(int32_t os_err) {
#if defined(_WIN32)
    switch ((DWORD)os_err) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_BAD_PATHNAME:
        return 1;
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
        return 2;
    case ERROR_BUSY:
    case ERROR_DEVICE_IN_USE:
        return 3;
    case ERROR_INVALID_PARAMETER:
    case ERROR_INVALID_HANDLE:
    case ERROR_INVALID_NAME:
    case ERROR_NEGATIVE_SEEK:
        return 4;
    case ERROR_FILE_EXISTS:
    case ERROR_ALREADY_EXISTS:
        return 6;
    case ERROR_BROKEN_PIPE:
    case ERROR_NO_DATA:
        return 7;
    default:
        return 5;
    }
#else
    switch (os_err) {
    case ENOENT:
    case ENOTDIR:
        return 1;
    case EACCES:
    case EPERM:
    case EROFS:
        return 2;
    case EBUSY:
#ifdef ETXTBSY
    case ETXTBSY:
#endif
        return 3;
    case EINVAL:
    case EBADF:
    case EISDIR:
    case ENAMETOOLONG:
    case EFAULT:
        return 4;
    case EEXIST:
        return 6;
    case EPIPE:
        return 7;
    default:
        return 5;
    }
#endif
}

void cev_os_io_stats_snapshot(uint32_t *out_engine,
                              uint64_t *out_offload_ops,
                              uint64_t *out_uring_ops,
                              uint64_t *out_iocp_ops) {
    CevWorker *w = cev_os_current_worker();
    CevRtStats st;
    cev_rt_get_stats(w->rt, &st);
    if (out_engine != NULL) *out_engine = st.io_engine_active;
    if (out_offload_ops != NULL) *out_offload_ops = st.io_offload_ops;
    if (out_uring_ops != NULL) *out_uring_ops = st.io_uring_ops;
    if (out_iocp_ops != NULL) *out_iocp_ops = st.io_iocp_ops;
}
