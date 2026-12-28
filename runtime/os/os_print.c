/* Hosted runtime print and trap helpers invoked from compiled Cev LLVM IR. */

/* Runtime print and trap helpers invoked from compiled Cev LLVM IR (ccc). */
#if defined(_WIN32)

static void cev_win_write_std(DWORD std_handle_id, const char *ptr, size_t len) {
    if (ptr == NULL || len == 0u) {
        return;
    }
    HANDLE h = GetStdHandle(std_handle_id);
    if (h == NULL || h == INVALID_HANDLE_VALUE) {
        return;
    }
    DWORD mode = 0u;
    if (GetConsoleMode(h, &mode)) {
        uint32_t sidx = (std_handle_id == STD_ERROR_HANDLE) ? 1u : 0u;
        (void)cev_win_console_write_utf8(h, sidx, (const uint8_t *)ptr, len);
        return;
    }
    size_t off = 0u;
    while (off < len) {
        size_t rem = len - off;
        DWORD chunk = rem > 0x40000000u ? 0x40000000u : (DWORD)rem;
        DWORD written = 0u;
        if (!WriteFile(h, ptr + off, chunk, &written, NULL) || written == 0u) {
            break;
        }
        off += (size_t)written;
    }
}

static size_t cev_cstr_len(const char *s) {
    size_t n = 0u;
    while (s[n] != '\0') {
        n++;
    }
    return n;
}

void cev_rt_print_str(const char *ptr, uint64_t len) {
    if (ptr != NULL && len > 0u) {
        cev_win_write_std(STD_OUTPUT_HANDLE, ptr, (size_t)len);
    }
}

void cev_rt_print_u64(uint64_t v) {
    char buf[24];
    size_t i = sizeof(buf);
    if (v == 0u) {
        buf[--i] = '0';
    } else {
        while (v != 0u) {
            buf[--i] = (char)('0' + (v % 10u));
            v /= 10u;
        }
    }
    cev_win_write_std(STD_OUTPUT_HANDLE, buf + i, sizeof(buf) - i);
}

void cev_rt_print_i64(int64_t v) {
    if (v < 0) {
        char minus = '-';
        cev_win_write_std(STD_OUTPUT_HANDLE, &minus, 1u);
        uint64_t mag = (uint64_t)(-(v + 1)) + 1u;
        cev_rt_print_u64(mag);
    } else {
        cev_rt_print_u64((uint64_t)v);
    }
}

void cev_rt_print_f64(double v) {
    /* Zero-CRT %g-style formatter (6 significant digits, strips trailing zeros). */
    uint64_t bits = 0u;
    memcpy(&bits, &v, sizeof(bits));
    uint64_t sign = bits >> 63u;
    uint64_t exp_bits = (bits >> 52u) & 0x7FFu;
    uint64_t frac_bits = bits & 0x000FFFFFFFFFFFFFu;

    if (exp_bits == 0x7FFu) {
        if (frac_bits != 0u) {
            cev_win_write_std(STD_OUTPUT_HANDLE, "nan", 3u);
        } else if (sign != 0u) {
            cev_win_write_std(STD_OUTPUT_HANDLE, "-inf", 4u);
        } else {
            cev_win_write_std(STD_OUTPUT_HANDLE, "inf", 3u);
        }
        return;
    }

    char out[64];
    size_t pos = 0u;
    if (sign != 0u) {
        out[pos++] = '-';
        v = -v;
    }
    if (v == 0.0) {
        out[pos++] = '0';
        cev_win_write_std(STD_OUTPUT_HANDLE, out, pos);
        return;
    }

    int exp10 = 0;
    double norm = v;
    while (norm >= 10.0) {
        norm *= 0.1;
        exp10++;
    }
    while (norm < 1.0) {
        norm *= 10.0;
        exp10--;
    }

    /* Extract 6 rounded significant decimal digits. */
    uint64_t scaled = (uint64_t)(norm * 100000.0 + 0.5);
    if (scaled >= 1000000u) {
        scaled /= 10u;
        exp10++;
    }
    char digits[6];
    for (int k = 5; k >= 0; --k) {
        digits[k] = (char)('0' + (scaled % 10u));
        scaled /= 10u;
    }
    int sig = 6;
    while (sig > 1 && digits[sig - 1] == '0') {
        sig--;
    }

    if (exp10 >= -4 && exp10 < 6) {
        if (exp10 < 0) {
            out[pos++] = '0';
            out[pos++] = '.';
            for (int z = -1; z > exp10; --z) {
                out[pos++] = '0';
            }
            for (int k = 0; k < sig; ++k) {
                out[pos++] = digits[k];
            }
        } else {
            int int_digits = exp10 + 1;
            for (int k = 0; k < int_digits; ++k) {
                out[pos++] = (k < sig) ? digits[k] : '0';
            }
            if (sig > int_digits) {
                out[pos++] = '.';
                for (int k = int_digits; k < sig; ++k) {
                    out[pos++] = digits[k];
                }
            }
        }
    } else {
        out[pos++] = digits[0];
        if (sig > 1) {
            out[pos++] = '.';
            for (int k = 1; k < sig; ++k) {
                out[pos++] = digits[k];
            }
        }
        out[pos++] = 'e';
        if (exp10 < 0) {
            out[pos++] = '-';
            exp10 = -exp10;
        } else {
            out[pos++] = '+';
        }
        if (exp10 >= 100) {
            out[pos++] = (char)('0' + (exp10 / 100));
            exp10 %= 100;
        }
        out[pos++] = (char)('0' + (exp10 / 10));
        out[pos++] = (char)('0' + (exp10 % 10));
    }

    cev_win_write_std(STD_OUTPUT_HANDLE, out, pos);
}

void cev_rt_print_bool(int32_t v) {
    if (v != 0) {
        cev_win_write_std(STD_OUTPUT_HANDLE, "true", 4u);
    } else {
        cev_win_write_std(STD_OUTPUT_HANDLE, "false", 5u);
    }
}

void cev_rt_print_ptr(const void *p) {
    static const char k_hex[] = "0123456789ABCDEF";
    uintptr_t val = (uintptr_t)p;
    char buf[18];
    buf[0] = '0';
    buf[1] = 'x';
    for (int i = 0; i < 16; ++i) {
        unsigned shift = (unsigned)((15 - i) * 4);
        buf[2 + i] = k_hex[(val >> shift) & 0xFu];
    }
    cev_win_write_std(STD_OUTPUT_HANDLE, buf, sizeof(buf));
}

void cev_rt_print_byte(int32_t ch) {
    char c = (char)ch;
    cev_win_write_std(STD_OUTPUT_HANDLE, &c, 1u);
}

void cev_rt_trap(const char *msg) {
    const char *text = msg != NULL ? msg : "trap";
    cev_win_write_std(STD_ERROR_HANDLE, "cev runtime error: ", 19u);
    cev_win_write_std(STD_ERROR_HANDLE, text, cev_cstr_len(text));
    cev_win_write_std(STD_ERROR_HANDLE, "\n", 1u);
    TerminateProcess(GetCurrentProcess(), 3u);
    for (;;) {
    }
}

#else

static void cev_posix_write_fd(int fd, const char *buf, size_t len) {
    size_t off = 0u;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n > 0) {
            off += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
}

void cev_rt_print_str(const char *ptr, uint64_t len) {
    if (ptr != NULL && len > 0u) {
        cev_posix_write_fd(STDOUT_FILENO, ptr, (size_t)len);
    }
}

void cev_rt_print_i64(int64_t v) {
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%lld", (long long)v);
    if (n > 0) {
        size_t len = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1u;
        cev_posix_write_fd(STDOUT_FILENO, buf, len);
    }
}

void cev_rt_print_u64(uint64_t v) {
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%llu", (unsigned long long)v);
    if (n > 0) {
        size_t len = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1u;
        cev_posix_write_fd(STDOUT_FILENO, buf, len);
    }
}

void cev_rt_print_f64(double v) {
    char buf[64];
    int n = snprintf(buf, sizeof(buf), "%g", v);
    if (n > 0) {
        size_t len = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1u;
        cev_posix_write_fd(STDOUT_FILENO, buf, len);
    }
}

void cev_rt_print_bool(int32_t v) {
    if (v != 0) {
        cev_posix_write_fd(STDOUT_FILENO, "true", 4u);
    } else {
        cev_posix_write_fd(STDOUT_FILENO, "false", 5u);
    }
}

void cev_rt_print_ptr(const void *p) {
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%p", p);
    if (n > 0) {
        size_t len = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1u;
        cev_posix_write_fd(STDOUT_FILENO, buf, len);
    }
}

void cev_rt_print_byte(int32_t ch) {
    char c = (char)ch;
    cev_posix_write_fd(STDOUT_FILENO, &c, 1u);
}

void cev_rt_trap(const char *msg) {
    const char *text = msg != NULL ? msg : "trap";
    cev_posix_write_fd(STDERR_FILENO, "cev runtime error: ", 19u);
    cev_posix_write_fd(STDERR_FILENO, text, strlen(text));
    cev_posix_write_fd(STDERR_FILENO, "\n", 1u);
    abort();
}

#endif
