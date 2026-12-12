#if defined(_WIN32) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "driver.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool run_shell_quiet_probe(const char *cc) {
    char cmd[512];
#ifdef _WIN32
    int n = snprintf(cmd, sizeof(cmd), "%s --version >nul 2>nul", cc);
#else
    int n = snprintf(cmd, sizeof(cmd), "%s --version >/dev/null 2>&1", cc);
#endif
    if (n < 0 || (size_t)n >= sizeof(cmd)) {
        return false;
    }
    return system(cmd) == 0;
}

static const char *resolve_cc(const char *cc_override) {
    if (cc_override != NULL && cc_override[0] != '\0') {
        return cc_override;
    }
    const char *env_cc = getenv("CC");
    if (env_cc != NULL && env_cc[0] != '\0') {
        return env_cc;
    }
    static const char *const candidates[] = {
        "clang",
        "cc",
        "gcc",
        "zig cc"
    };
    for (size_t i = 0u; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        if (run_shell_quiet_probe(candidates[i])) {
            return candidates[i];
        }
    }
    return NULL;
}

static bool needs_quoting(const char *s) {
    for (size_t i = 0u; s[i] != '\0'; i++) {
        if (s[i] == ' ' || s[i] == '\t') {
            return true;
        }
    }
    return false;
}

static void append_arg(char *buf, size_t cap, size_t *pos, const char *arg, bool allow_raw_multiword) {
    bool quote = needs_quoting(arg);
    if (allow_raw_multiword && strcmp(arg, "zig cc") == 0) {
        quote = false;
    }
    int n = 0;
    if (quote) {
        n = snprintf(buf + *pos, cap - *pos, "\"%s\"", arg);
    } else {
        n = snprintf(buf + *pos, cap - *pos, "%s", arg);
    }
    if (n > 0 && *pos + (size_t)n < cap) {
        *pos += (size_t)n;
    } else {
        *pos = cap;
    }
}

bool cev_driver_compile_c(const char *c_path,
                          const char *exe_path,
                          const char *cc_override) {
    if (c_path == NULL || exe_path == NULL) {
        return false;
    }

    const char *cc = resolve_cc(cc_override);
    if (cc == NULL) {
        fprintf(stderr,
                "cevc: no C compiler found (set --cc, CC env var, or add clang/cc/gcc/zig to PATH)\n");
        return false;
    }

    char inner[2048];
    size_t pos = 0u;
    inner[0] = '\0';

    append_arg(inner, sizeof(inner), &pos, cc, true);
    if (pos >= sizeof(inner)) {
        fprintf(stderr, "cevc: compiler command line too long\n");
        return false;
    }
    int n = snprintf(inner + pos, sizeof(inner) - pos, " -std=c11 -O1 ");
    if (n < 0 || pos + (size_t)n >= sizeof(inner)) {
        fprintf(stderr, "cevc: compiler command line too long\n");
        return false;
    }
    pos += (size_t)n;

    append_arg(inner, sizeof(inner), &pos, c_path, false);
    if (pos >= sizeof(inner)) {
        fprintf(stderr, "cevc: compiler command line too long\n");
        return false;
    }

    n = snprintf(inner + pos, sizeof(inner) - pos, " -o ");
    if (n < 0 || pos + (size_t)n >= sizeof(inner)) {
        fprintf(stderr, "cevc: compiler command line too long\n");
        return false;
    }
    pos += (size_t)n;

    append_arg(inner, sizeof(inner) - pos, &pos, exe_path, false);
    if (pos >= sizeof(inner)) {
        fprintf(stderr, "cevc: compiler command line too long\n");
        return false;
    }

#ifdef _WIN32
    /* Wrap in outer quotes for cmd.exe when inner arguments contain quotes */
    char cmd[2060];
    if (strchr(inner, '"') != NULL) {
        snprintf(cmd, sizeof(cmd), "\"%s\"", inner);
        int rc = system(cmd);
        return rc == 0;
    }
#endif
    int rc = system(inner);
    return rc == 0;
}
