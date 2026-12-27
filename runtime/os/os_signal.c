/* Two-stage process-level emergency signal handling (Win32 console ctrl & POSIX). */

/*
 * Process-level two-stage emergency signal handling (DESIGN.md section 19.3).
 * Stage 1 (first SIGINT/SIGTERM or Windows console ctrl): atomically records
 * emergency_exit_code and sets rt->shutdown = 1 so workers unwind promptly,
 * skipping drain, package fini, and on_exit.
 * Stage 2 (second signal during teardown): immediate hard exit without waiting.
 */
static _Atomic(CevRt *) g_active_rt = NULL;
static _Atomic int32_t g_emergency_stage = 0;
static _Atomic uint32_t g_emergency_grace_ms = CEV_EMERGENCY_GRACE_DEFAULT_MS;

static void cev_rt_request_emergency_shutdown_signal_safe(CevRt *rt, int exit_code) {
    if (rt == NULL || rt->os_state == NULL) {
        return;
    }
    int32_t code = (exit_code != 0) ? (int32_t)exit_code : 130;
    CevOsState *os = (CevOsState *)rt->os_state;
    int32_t expected = 0;
    atomic_compare_exchange_strong_explicit(
        (_Atomic int32_t *)&os->emergency_exit_code, &expected, code,
        memory_order_seq_cst, memory_order_relaxed);
    atomic_store_explicit((_Atomic int32_t *)&rt->shutdown, 1, memory_order_seq_cst);
}

void cev_rt_request_emergency_shutdown(CevRt *rt, int exit_code) {
    if (rt == NULL || rt->os_state == NULL) {
        return;
    }
    cev_rt_request_emergency_shutdown_signal_safe(rt, exit_code);
    cev_os_wake_all(rt);
}

int cev_rt_emergency_exit_code(const CevRt *rt) {
    if (rt == NULL || rt->os_state == NULL) {
        return 0;
    }
    const CevOsState *os = (const CevOsState *)rt->os_state;
    return (int)atomic_load_explicit(
        (const _Atomic int32_t *)&os->emergency_exit_code, memory_order_acquire);
}

void cev_rt_emergency_exit_now(int code) {
#if defined(_WIN32)
    TerminateProcess(GetCurrentProcess(), (UINT)code);
    ExitProcess((UINT)code);
#else
    _exit(code);
#endif
}

#if defined(_WIN32)
static BOOL WINAPI cev_console_ctrl_handler(DWORD ctrl_type) {
    int code = 0;
    if (ctrl_type == CTRL_C_EVENT) {
        code = 130;
    } else if (ctrl_type == CTRL_BREAK_EVENT || ctrl_type == CTRL_CLOSE_EVENT) {
        code = 143;
    } else {
        return FALSE;
    }
    int32_t prev = atomic_fetch_add_explicit(&g_emergency_stage, 1, memory_order_seq_cst);
    if (prev >= 1) {
        /* Second signal during grace: immediate hard exit with second signal's code. */
        TerminateProcess(GetCurrentProcess(), (UINT)code);
        return TRUE;
    }
    uint32_t grace = atomic_load_explicit(&g_emergency_grace_ms, memory_order_acquire);
    if (grace == CEV_EMERGENCY_GRACE_IMMEDIATE) {
        TerminateProcess(GetCurrentProcess(), (UINT)code);
        return TRUE;
    }
    CevRt *rt = atomic_load_explicit(&g_active_rt, memory_order_acquire);
    if (rt != NULL) {
        cev_rt_request_emergency_shutdown(rt, code);
    }
    /* Console control handler runs on an OS-spawned thread; hard-exit after grace if workers hang. */
    Sleep(grace);
    TerminateProcess(GetCurrentProcess(), (UINT)code);
    return TRUE;
}

static void cev_signal_handlers_install(CevRt *rt) {
    CevOsState *os = (CevOsState *)rt->os_state;
    atomic_store_explicit(&g_emergency_stage, 0, memory_order_seq_cst);
    atomic_store_explicit(&g_emergency_grace_ms, os->emergency_grace_ms, memory_order_release);
    atomic_store_explicit(&g_active_rt, rt, memory_order_release);
    SetConsoleCtrlHandler(cev_console_ctrl_handler, TRUE);
}

static void cev_signal_handlers_uninstall(CevRt *rt) {
    CevRt *expected = rt;
    if (atomic_compare_exchange_strong_explicit(
            &g_active_rt, &expected, NULL, memory_order_acq_rel, memory_order_relaxed)) {
        SetConsoleCtrlHandler(cev_console_ctrl_handler, FALSE);
    }
}
#else
static struct sigaction g_prev_sigint;
static struct sigaction g_prev_sigterm;
static struct sigaction g_prev_sigpipe;
static int g_sigint_installed = 0;
static int g_sigterm_installed = 0;
static int g_sigpipe_installed = 0;
static _Atomic int g_sig_wake_fd = -1;

static void *cev_posix_sig_watcher_proc(void *arg) {
    CevRt *rt = (CevRt *)arg;
    CevOsState *os = (CevOsState *)rt->os_state;
    uint8_t sig_byte = 0u;
    for (;;) {
        ssize_t r = read(os->sig_pipe[0], &sig_byte, 1u);
        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r <= 0 || sig_byte == 0u) {
            /* Clean normal-exit shutdown signal from cev_signal_handlers_uninstall. */
            return NULL;
        }
        break;
    }
    int exit_code = (int)sig_byte;
    if (os->emergency_grace_ms == CEV_EMERGENCY_GRACE_IMMEDIATE) {
        _exit(exit_code);
    }
    /* Wake all parked workers outside the async-signal handler context. */
    cev_os_wake_all(rt);
    uint64_t start_ns = cev_os_now_ticks();
    uint64_t grace_ns = (uint64_t)os->emergency_grace_ms * 1000000ull;
    for (;;) {
        uint64_t now_ns = cev_os_now_ticks();
        uint64_t elapsed = (now_ns >= start_ns) ? (now_ns - start_ns) : 0ull;
        if (elapsed >= grace_ns) {
            _exit(exit_code);
        }
        uint64_t rem_ms = (grace_ns - elapsed + 999999ull) / 1000000ull;
        if (rem_ms > 1000ull) {
            rem_ms = 1000ull;
        }
        struct pollfd pfd;
        pfd.fd = os->sig_pipe[0];
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, (int)rem_ms);
        if (pr > 0) {
            uint8_t next_b = 0u;
            ssize_t r2 = read(os->sig_pipe[0], &next_b, 1u);
            if (r2 <= 0 || next_b == 0u) {
                return NULL;
            }
            _exit((int)next_b);
        }
    }
}

static void cev_posix_signal_handler(int sig) {
    int code = 128 + sig;
    int32_t prev = atomic_fetch_add_explicit(&g_emergency_stage, 1, memory_order_seq_cst);
    if (prev >= 1) {
        /* Second signal during grace: immediate hard exit with second signal's code. */
        _exit(code);
    }
    uint32_t grace = atomic_load_explicit(&g_emergency_grace_ms, memory_order_acquire);
    if (grace == CEV_EMERGENCY_GRACE_IMMEDIATE) {
        _exit(code);
    }
    CevRt *rt = atomic_load_explicit(&g_active_rt, memory_order_acquire);
    if (rt != NULL) {
        cev_rt_request_emergency_shutdown_signal_safe(rt, code);
    }
    int wfd = atomic_load_explicit(&g_sig_wake_fd, memory_order_acquire);
    if (wfd >= 0) {
        uint8_t b = (uint8_t)(code & 0xFF);
        ssize_t r = write(wfd, &b, 1u);
        (void)r;
    }
}

static void cev_signal_handlers_install(CevRt *rt) {
    CevOsState *os = (CevOsState *)rt->os_state;
    os->sig_pipe[0] = -1;
    os->sig_pipe[1] = -1;
    os->sig_watcher_started = 0;
    if (pipe(os->sig_pipe) == 0) {
        (void)fcntl(os->sig_pipe[0], F_SETFD, FD_CLOEXEC);
        (void)fcntl(os->sig_pipe[1], F_SETFD, FD_CLOEXEC);
        (void)fcntl(os->sig_pipe[1], F_SETFL, O_NONBLOCK);
        if (cev_thread_spawn(&os->sig_watcher_thread, cev_posix_sig_watcher_proc, rt, 256u * 1024u)) {
            os->sig_watcher_started = 1;
        } else {
            close(os->sig_pipe[0]);
            close(os->sig_pipe[1]);
            os->sig_pipe[0] = -1;
            os->sig_pipe[1] = -1;
        }
    }
    atomic_store_explicit(&g_emergency_stage, 0, memory_order_seq_cst);
    atomic_store_explicit(&g_emergency_grace_ms, os->emergency_grace_ms, memory_order_release);
    atomic_store_explicit(&g_sig_wake_fd, os->sig_pipe[1], memory_order_release);
    atomic_store_explicit(&g_active_rt, rt, memory_order_release);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = cev_posix_signal_handler;
    sigemptyset(&sa.sa_mask);
    /* Intentionally omit SA_RESTART so SIGINT/SIGTERM interrupt blocking syscalls (EINTR) for prompt emergency unwind. */
    sa.sa_flags = 0;
    g_sigint_installed = (sigaction(SIGINT, &sa, &g_prev_sigint) == 0);
    g_sigterm_installed = (sigaction(SIGTERM, &sa, &g_prev_sigterm) == 0);
    struct sigaction sp;
    memset(&sp, 0, sizeof(sp));
    sp.sa_handler = SIG_IGN;
    sigemptyset(&sp.sa_mask);
    sp.sa_flags = 0;
    g_sigpipe_installed = (sigaction(SIGPIPE, &sp, &g_prev_sigpipe) == 0);
}

static void cev_signal_handlers_uninstall(CevRt *rt) {
    CevOsState *os = (CevOsState *)rt->os_state;
    CevRt *expected = rt;
    if (atomic_compare_exchange_strong_explicit(
            &g_active_rt, &expected, NULL, memory_order_acq_rel, memory_order_relaxed)) {
        if (g_sigint_installed) {
            sigaction(SIGINT, &g_prev_sigint, NULL);
            g_sigint_installed = 0;
        }
        if (g_sigterm_installed) {
            sigaction(SIGTERM, &g_prev_sigterm, NULL);
            g_sigterm_installed = 0;
        }
        if (g_sigpipe_installed) {
            sigaction(SIGPIPE, &g_prev_sigpipe, NULL);
            g_sigpipe_installed = 0;
        }
        atomic_store_explicit(&g_sig_wake_fd, -1, memory_order_release);
    }
    if (os->sig_watcher_started) {
        if (os->sig_pipe[1] >= 0) {
            uint8_t stop = 0u;
            ssize_t r = write(os->sig_pipe[1], &stop, 1u);
            (void)r;
        }
        cev_thread_join(os->sig_watcher_thread);
        os->sig_watcher_started = 0;
    }
    if (os->sig_pipe[0] >= 0) {
        close(os->sig_pipe[0]);
        os->sig_pipe[0] = -1;
    }
    if (os->sig_pipe[1] >= 0) {
        close(os->sig_pipe[1]);
        os->sig_pipe[1] = -1;
    }
}
#endif
