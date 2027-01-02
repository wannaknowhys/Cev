#!/usr/bin/env python3
"""Table-driven Cev end-to-end test runner backed by tests/e2e/manifest.json."""
from __future__ import annotations

import ctypes
import errno
import builtins
import json
import os
import re
import shutil
import signal
import shlex
import subprocess
import sys
import threading
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from _test_common import (
    CmdResult,
    DEFAULT_TIMEOUT_SEC as DEFAULT_CASE_TIMEOUT_SEC,
    detect_clang as detect_cc_path,
    find_highest_versioned_tool as _find_highest_versioned_tool,
    is_crash_rc,
    is_expected_diag_exit,
    run_cmd,
    write_json_report,
)


def resolve_arg(arg: str, repo_root: Path) -> str:
    if arg.startswith("@repo/"):
        return str(repo_root / arg[len("@repo/"):])
    return arg


def find_llvm_nm(cc_path: str | None) -> str:
    env_nm = os.environ.get("LLVM_NM")
    if env_nm:
        resolved = shutil.which(env_nm)
        if resolved:
            return resolved
        if Path(env_nm).is_file():
            return env_nm

    ext = ".exe" if os.name == "nt" else ""
    if cc_path:
        cc_file = Path(cc_path).resolve()
        cc_dir = cc_file.parent
        # Match versioned clang-N -> llvm-nm-N first if present.
        m = re.search(r"-(\d+)$", cc_file.stem)
        if m:
            ver_name = f"llvm-nm-{m.group(1)}{ext}"
            cand_ver = cc_dir / ver_name
            if cand_ver.is_file():
                return str(cand_ver)
            found_ver = shutil.which(ver_name)
            if found_ver:
                return found_ver
        cand = cc_dir / f"llvm-nm{ext}"
        if cand.is_file():
            return str(cand)

    found = shutil.which("llvm-nm")
    if found:
        return found

    ver_nm = _find_highest_versioned_tool("llvm-nm")
    if ver_nm:
        return ver_nm

    fallback_nm = shutil.which("nm")
    if fallback_nm:
        return fallback_nm
    return "llvm-nm"


PROBE_AVAILABLE = "available"
PROBE_UNAVAILABLE_ENV = "unavailable_env"
PROBE_ERROR = "probe_error"

_IO_URING_PROBE_CACHE: tuple[str, str] | None = None


def probe_io_uring_available() -> tuple[str, str]:
    global _IO_URING_PROBE_CACHE
    if _IO_URING_PROBE_CACHE is not None:
        return _IO_URING_PROBE_CACHE
    if not sys.platform.startswith("linux"):
        _IO_URING_PROBE_CACHE = (PROBE_UNAVAILABLE_ENV, "non-linux platform")
        return _IO_URING_PROBE_CACHE
    try:
        libc = ctypes.CDLL(None, use_errno=True)
        syscall_fn = libc.syscall
        syscall_fn.restype = ctypes.c_long
        params = ctypes.create_string_buffer(120)
        ctypes.set_errno(0)
        # __NR_io_uring_setup = 425 (unified across Linux architectures since 5.1)
        fd = syscall_fn(ctypes.c_long(425), ctypes.c_uint(1), ctypes.byref(params))
        if fd >= 0:
            os.close(int(fd))
            _IO_URING_PROBE_CACHE = (PROBE_AVAILABLE, "")
        else:
            e = ctypes.get_errno()
            ename = errno.errorcode.get(e, "UNKNOWN")
            if e in (errno.ENOSYS, errno.EPERM, errno.EACCES):
                _IO_URING_PROBE_CACHE = (PROBE_UNAVAILABLE_ENV, f"io_uring_setup errno={e} ({ename})")
            else:
                _IO_URING_PROBE_CACHE = (PROBE_ERROR, f"unexpected io_uring_setup errno={e} ({ename})")
    except Exception as ex:
        _IO_URING_PROBE_CACHE = (PROBE_ERROR, f"probe error: {ex}")
    return _IO_URING_PROBE_CACHE


def expand_run_cases(
    raw_cases: list[dict[str, Any]],
    require_io_uring: bool = False,
) -> tuple[list[dict[str, Any]], list[tuple[str, str]], int]:
    expanded: list[dict[str, Any]] = []
    skipped: list[tuple[str, str]] = []
    probe_failures = 0
    is_win = (os.name == "nt")
    is_linux = sys.platform.startswith("linux")
    for entry in raw_cases:
        plat = entry.get("platform", "any")
        if plat == "win32" and not is_win:
            continue
        if plat == "posix" and is_win:
            continue
        if plat == "linux" and not is_linux:
            continue

        opt_modes = entry.get("opt_modes")
        if not opt_modes:
            variants = [dict(entry)]
        else:
            base_name = entry.get("name", Path(entry["file"]).stem)
            base_extra = list(entry.get("extra_args", []))
            variants = []
            for mode in opt_modes:
                item = dict(entry)
                item["name"] = f"{base_name} ({mode})"
                item["extra_args"] = ["-O", mode] + base_extra
                variants.append(item)

        if entry.get("requires") == "io_uring":
            status, reason = probe_io_uring_available()
            if status == PROBE_ERROR:
                for item in variants:
                    print(f"[FAIL] {item.get('name', item['file'])} (io_uring probe failure: {reason})")
                    probe_failures += 1
                continue
            if status == PROBE_UNAVAILABLE_ENV:
                if require_io_uring:
                    for item in variants:
                        print(f"[FAIL] {item.get('name', item['file'])} (--require-io-uring set, but {reason})")
                        probe_failures += 1
                else:
                    for item in variants:
                        label = item.get("name", item["file"])
                        print(f"[SKIP] {label} ({reason})")
                        skipped.append((label, reason))
                continue

        expanded.extend(variants)
    return expanded, skipped, probe_failures


def _merge_san_var(env: dict[str, str], var_name: str, extra_opts: list[str]) -> None:
    cur = env.get(var_name, "").strip()
    parts = [p for p in cur.split(":") if p]
    for opt in extra_opts:
        key = opt.split("=", 1)[0]
        parts = [p for p in parts if p.split("=", 1)[0] != key]
        parts.append(opt)
    env[var_name] = ":".join(parts)


def _merge_asan_options(base_env: dict[str, str], extra_opts: list[str]) -> dict[str, str]:
    env = dict(base_env)
    _merge_san_var(env, "ASAN_OPTIONS", extra_opts)
    env.setdefault("UBSAN_OPTIONS", "print_stacktrace=1:halt_on_error=1")
    return env


def run_compile_and_exec_cases(
    cevc_path: Path,
    cc_path: str | None,
    repo_root: Path,
    out_dir: Path,
    exe_ext: str,
    raw_cases: list[dict[str, Any]],
    case_timeout_sec: float = DEFAULT_CASE_TIMEOUT_SEC,
    require_io_uring: bool = False,
    sanitize: str | None = None,
) -> tuple[int, int, list[tuple[str, str]]]:
    cases, skipped, probe_failures = expand_run_cases(raw_cases, require_io_uring=require_io_uring)
    failures = probe_failures

    for idx, c in enumerate(cases):
        src_file = repo_root / c["file"]
        label = c.get("name", c["file"])
        exe_file = out_dir / f"{idx:02d}_{src_file.stem}{exe_ext}"

        cmd = [str(cevc_path), str(src_file), "-o", str(exe_file)]
        extra_args = [resolve_arg(a, repo_root) for a in c.get("extra_args", [])]
        cmd += extra_args
        if sanitize:
            cmd += [f"--sanitize={sanitize}"]
            if os.name == "nt" and "--link-libc" not in extra_args and "-lc" not in extra_args:
                cmd += ["--link-libc"]
        if cc_path:
            cmd += ["--cc", cc_path]

        timeout_s = float(c.get("timeout_sec", case_timeout_sec))
        comp = run_cmd(cmd, timeout_sec=timeout_s)
        if comp.timed_out:
            print(f"[FAIL] compile {label} [TIMEOUT after {timeout_s:.1f}s]")
            failures += 1
            continue
        if comp.returncode != 0:
            print(f"[FAIL] compile {label} (rc={comp.returncode})")
            if comp.stderr:
                print(comp.stderr.rstrip())
            failures += 1
            continue

        run_env: dict[str, str] | None = None
        if sanitize:
            if c.get("expect_nonzero"):
                run_env = _merge_asan_options(os.environ, ["detect_leaks=0", "halt_on_error=1", "exitcode=42"])
            else:
                run_env = _merge_asan_options(os.environ, ["halt_on_error=1", "exitcode=42"])

        # All e2e binaries execute with cwd=repo_root so manifest expect_files /
        # cleanup_files relative paths always resolve identically across local & CI.
        expect_files = c.get("expect_files", [])
        cleanup_paths: list[Path] = []
        for ef in expect_files:
            cleanup_paths.append(repo_root / ef["path"])
        for cp in c.get("cleanup_files", []):
            cleanup_paths.append(repo_root / cp)
        for p in cleanup_paths:
            try:
                p.unlink()
            except OSError:
                pass

        try:
            run_args = [str(x) for x in c.get("run_args", [])]
            run = run_cmd([str(exe_file), *run_args], timeout_sec=timeout_s, env=run_env, cwd=repo_root)
            if run.timed_out:
                print(f"[FAIL] runtime {label} [TIMEOUT after {timeout_s:.1f}s]")
                failures += 1
                continue
            stdout_norm = run.stdout.replace("\r\n", "\n")

            if c.get("expect_nonzero"):
                sub = c["expect_stderr_sub"]
                if run.returncode == 0 or sub not in run.stderr:
                    print(
                        f"[FAIL] runtime trap {label}: rc={run.returncode}, "
                        f"stderr={run.stderr.strip()!r}"
                    )
                    failures += 1
                else:
                    print(f"[PASS] {label} (trapped as expected)")
                continue

            expect_rc = c.get("expect_rc", 0)
            case_err: str | None = None
            if "expect_stdout_chars_sorted" in c:
                got_sorted = "".join(sorted(stdout_norm))
                if run.returncode != expect_rc or got_sorted != c["expect_stdout_chars_sorted"]:
                    case_err = (
                        f"  expected rc={expect_rc}, sorted_stdout={c['expect_stdout_chars_sorted']!r}\n"
                        f"  actual   rc={run.returncode}, sorted_stdout={got_sorted!r} (raw={stdout_norm!r})\n"
                        f"  stderr={run.stderr.strip()!r}"
                    )
            elif run.returncode != expect_rc or stdout_norm != c["expect_stdout"]:
                case_err = (
                    f"  expected rc={expect_rc}, stdout={c['expect_stdout']!r}\n"
                    f"  actual   rc={run.returncode}, stdout={stdout_norm!r}\n"
                    f"  stderr={run.stderr.strip()!r}"
                )

            if case_err is None and "expect_stderr_sub" in c:
                sub = c["expect_stderr_sub"]
                if sub not in run.stderr:
                    case_err = (
                        f"  expected stderr containing {sub!r}\n"
                        f"  actual   stderr={run.stderr!r}"
                    )

            if case_err is None and expect_files:
                for ef in expect_files:
                    ef_path = repo_root / ef["path"]
                    if not ef_path.is_file():
                        case_err = f"  expected output file missing: {ef['path']}"
                        break
                    got_text = ef_path.read_bytes().decode("utf-8", errors="replace")
                    if got_text != ef["expect_text"]:
                        case_err = (
                            f"  output file mismatch: {ef['path']}\n"
                            f"  expected ({len(ef['expect_text'])}B): {ef['expect_text']!r}\n"
                            f"  actual   ({len(got_text)}B): {got_text!r}"
                        )
                        break

            if case_err is not None:
                print(f"[FAIL] runtime {label}\n{case_err}")
                failures += 1
            else:
                print(f"[PASS] {label}")
        finally:
            for p in cleanup_paths:
                try:
                    p.unlink()
                except OSError:
                    pass

    return len(cases) + probe_failures, failures, skipped


def extract_between(text: str, start_anchor: str, end_anchor: str, pos: int = 0) -> tuple[str, int]:
    s = text.find(start_anchor, pos)
    if s < 0:
        return "", -1
    e = text.find(end_anchor, s)
    if e < 0:
        return "", -1
    return text[s:e], e


def run_ir_checks(
    cevc_path: Path,
    repo_root: Path,
    checks: list[dict[str, Any]],
) -> tuple[int, int]:
    ir_cache: dict[tuple[str, tuple[str, ...]], CmdResult] = {}
    failures = 0

    for chk in checks:
        key = (chk["file"], tuple(chk.get("extra_args", [])))
        if key not in ir_cache:
            cmd = [str(cevc_path), "--emit-ll"] + list(key[1]) + [str(repo_root / chk["file"])]
            ir_cache[key] = run_cmd(cmd)
        proc = ir_cache[key]

        ok = proc.returncode == 0
        scope = proc.stdout
        if ok and "within" in chk:
            scope, _ = extract_between(scope, chk["within"]["start"], chk["within"]["end"])
            ok = bool(scope)

        if ok:
            for sub in chk.get("contains", []):
                if sub not in scope:
                    ok = False
                    break
        if ok:
            for sub in chk.get("not_contains", []):
                if sub in scope:
                    ok = False
                    break
        if ok and "slices" in chk:
            cursor = 0
            for sl in chk["slices"]:
                seg, next_pos = extract_between(scope, sl["start"], sl["end"], cursor)
                if not seg:
                    ok = False
                    break
                cursor = next_pos
                if any(s not in seg for s in sl.get("contains", [])):
                    ok = False
                    break
                if any(s in seg for s in sl.get("not_contains", [])):
                    ok = False
                    break
        if ok and "line_checks" in chk:
            lines = scope.splitlines()
            for lc in chk["line_checks"]:
                matched = next((ln for ln in lines if ln.startswith(lc["prefix"])), "")
                if not matched:
                    ok = False
                    break
                if any(s not in matched for s in lc.get("contains", [])):
                    ok = False
                    break
                if any(s in matched for s in lc.get("not_contains", [])):
                    ok = False
                    break
        if ok and "line_rules" in chk:
            lines = scope.splitlines()
            for rule in chk["line_rules"]:
                sel = re.compile(rule["select_regex"])
                req = re.compile(rule["require_regex"])
                min_matches = int(rule.get("min_matches", 1))
                matched_lines = [ln for ln in lines if sel.search(ln)]
                if len(matched_lines) < min_matches:
                    ok = False
                    break
                if any(not req.search(ln) for ln in matched_lines):
                    ok = False
                    break

        if ok:
            print(f"[PASS] {chk['name']}")
        else:
            print(f"[FAIL] {chk['name']} (rc={proc.returncode})")
            if proc.stderr:
                print(proc.stderr.rstrip())
            failures += 1

    return len(checks), failures


def run_freestanding_checks(
    cevc_path: Path,
    cc_path: str | None,
    repo_root: Path,
    out_dir: Path,
    exe_ext: str,
    cfg: dict[str, Any],
) -> tuple[int, int]:
    failures = 0
    fs_src = repo_root / cfg["source"]
    nm_exe = find_llvm_nm(cc_path)

    fs_dbg = run_cmd([str(cevc_path), "--freestanding", "--emit-ll", "-O", "Debug", str(fs_src)])
    fs_small = run_cmd([str(cevc_path), "--runtime=none", "--emit-ll", "-O", "ReleaseSmall", str(fs_src)])
    forbidden = cfg["ir_forbidden_symbols"]
    required_dbg = cfg["ir_required_debug_symbols"]
    fs_ir_ok = (
        fs_dbg.returncode == 0
        and fs_small.returncode == 0
        and all(sym not in fs_dbg.stdout for sym in forbidden)
        and all(sym not in fs_small.stdout for sym in forbidden)
        and all(sym in fs_dbg.stdout for sym in required_dbg)
    )
    if fs_ir_ok:
        print("[PASS] Freestanding IR: zero @cev_rt_/@cev_os_ symbols; traps lower to @llvm.trap()")
    else:
        print(f"[FAIL] Freestanding IR check failed (dbg_rc={fs_dbg.returncode}, small_rc={fs_small.returncode})")
        failures += 1

    fs_obj = out_dir / "18_freestanding_bare_metal.o"
    fs_obj_cmd = [str(cevc_path), "--freestanding", "-c", "-O", "ReleaseSmall", str(fs_src), "-o", str(fs_obj)]
    if cc_path:
        fs_obj_cmd += ["--cc", cc_path]
    fs_obj_proc = run_cmd(fs_obj_cmd)
    fs_undef: list[str] = []
    fs_nm_ok = False
    if fs_obj_proc.returncode == 0 and fs_obj.is_file():
        nm_proc = run_cmd([nm_exe, "-u", str(fs_obj)])
        if nm_proc.returncode == 0:
            fs_undef = [ln.strip() for ln in nm_proc.stdout.splitlines() if ln.strip()]
            fs_nm_ok = len(fs_undef) == 0
    if fs_obj_proc.returncode == 0 and fs_nm_ok:
        print("[PASS] Freestanding obj: compiles via -c -ffreestanding with 0 undefined symbols")
    else:
        print(f"[FAIL] Freestanding obj check failed (rc={fs_obj_proc.returncode}, undef={fs_undef})")
        if fs_obj_proc.stderr:
            print(fs_obj_proc.stderr.rstrip())
        failures += 1

    neg = cfg["negative_guardrail"]
    neg_proc = run_cmd([str(cevc_path), "--freestanding", "--emit-ll", str(repo_root / neg["file"])])
    neg_ok_exit, neg_kind = is_expected_diag_exit(neg_proc, allowed_rcs=(1, 2))
    if neg_ok_exit and neg["expect_stderr_sub"] in neg_proc.stderr:
        print("[PASS] Freestanding guardrail: rejects async fn / @println under --freestanding")
    else:
        print(
            f"[FAIL] Freestanding negative guardrail failed "
            f"(kind={neg_kind}, rc={neg_proc.returncode}, stderr={neg_proc.stderr.strip()!r})"
        )
        failures += 1

    extra_checks = 0
    if "on_exit_negative_guardrail" in cfg:
        extra_checks += 1
        onx = cfg["on_exit_negative_guardrail"]
        onx_proc = run_cmd([str(cevc_path), "--freestanding", "--emit-ll", str(repo_root / onx["file"])])
        onx_ok_exit, onx_kind = is_expected_diag_exit(onx_proc, allowed_rcs=(1, 2))
        if onx_ok_exit and onx["expect_stderr_sub"] in onx_proc.stderr:
            print("[PASS] Freestanding guardrail: rejects lifecycle hook on_exit under --freestanding")
        else:
            print(
                f"[FAIL] Freestanding on_exit guardrail failed "
                f"(kind={onx_kind}, rc={onx_proc.returncode}, stderr={onx_proc.stderr.strip()!r})"
            )
            failures += 1

    harness_c = repo_root / cfg["harness_c"]
    harness_exe = out_dir / f"18_freestanding_harness{exe_ext}"
    harness_cc = cc_path if cc_path else "clang"
    fs_harness_ok = False
    fs_harness_msg = ""
    if fs_obj_proc.returncode == 0 and fs_obj.is_file():
        link_proc = run_cmd([harness_cc, "-O2", str(harness_c), str(fs_obj), "-o", str(harness_exe)])
        if link_proc.returncode == 0:
            hrun = run_cmd([str(harness_exe)])
            hout = hrun.stdout.replace("\r\n", "\n")
            if hrun.returncode == 0 and hout == cfg["harness_expect_stdout"]:
                fs_harness_ok = True
            else:
                fs_harness_msg = f"rc={hrun.returncode}, stdout={hout!r}, stderr={hrun.stderr.strip()!r}"
        else:
            fs_harness_msg = f"link rc={link_proc.returncode}, stderr={link_proc.stderr.strip()!r}"
    if fs_harness_ok:
        print("[PASS] Freestanding harness: hosted C linked freestanding .o and verified kmain() result")
    else:
        print(f"[FAIL] Freestanding harness failed ({fs_harness_msg})")
        failures += 1

    cross_targets = cfg["cross_targets"]
    cross_ok = True
    cross_err = ""
    for triple in cross_targets:
        c_obj = out_dir / f"18_freestanding_{triple}.o"
        c_cmd = [
            str(cevc_path), "--freestanding", "-c", "-O", "ReleaseSmall",
            "--target", triple, str(fs_src), "-o", str(c_obj),
        ]
        if cc_path:
            c_cmd += ["--cc", cc_path]
        c_proc = run_cmd(c_cmd)
        if c_proc.returncode != 0 or not c_obj.is_file():
            cross_ok = False
            cross_err = f"{triple}: compile rc={c_proc.returncode}, stderr={c_proc.stderr.strip()!r}"
            break
        cnm = run_cmd([nm_exe, "-u", str(c_obj)])
        c_undef = [ln.strip() for ln in cnm.stdout.splitlines() if ln.strip()]
        if cnm.returncode != 0 or len(c_undef) != 0:
            cross_ok = False
            cross_err = f"{triple}: nm rc={cnm.returncode}, undef={c_undef}"
            break
    if cross_ok:
        print(f"[PASS] Freestanding cross-triple: {' & '.join(cross_targets)} have 0 undefined symbols")
    else:
        print(f"[FAIL] Freestanding cross-triple failed ({cross_err})")
        failures += 1

    return 5 + extra_checks, failures



def run_emergency_signal_check(
    cevc_path: Path,
    cc_path: str | None,
    repo_root: Path,
    out_dir: Path,
    exe_ext: str,
    cfg: dict[str, Any],
    sanitize: str | None = None,
) -> tuple[int, int]:
    name = cfg["name"]
    src = repo_root / cfg["file"]
    out_exe = out_dir / f"27_emergency_exit_skips_on_exit{exe_ext}"
    cmd = [str(cevc_path), "-O", "Debug", str(src), "-o", str(out_exe)]
    if sanitize:
        cmd += [f"--sanitize={sanitize}"]
        if os.name == "nt":
            cmd += ["--link-libc"]
    if cc_path:
        cmd += ["--cc", cc_path]
    comp = run_cmd(cmd)
    if comp.returncode != 0 or not out_exe.is_file():
        print(f"[FAIL] {name} (compile rc={comp.returncode}, stderr={comp.stderr.strip()!r})")
        return 1, 1

    if os.name == "nt":
        signal_cases = [(name, signal.CTRL_BREAK_EVENT, int(cfg["expect_rc"]))]
    else:
        signal_cases = [
            (f"{name} [SIGTERM]", signal.SIGTERM, int(cfg["expect_rc"])),
            ("Emergency signal: unwinds without draining, skips on_exit, returns 130 [SIGINT]", signal.SIGINT, 130),
        ]

    failures = 0
    for case_name, sig_num, expect_rc in signal_cases:
        popen_kwargs: dict[str, Any] = {
            "stdout": subprocess.PIPE,
            "stderr": subprocess.PIPE,
            "text": True,
            "encoding": "utf-8",
            "errors": "replace",
        }
        if sanitize:
            env = _merge_asan_options(
                os.environ,
                ["handle_sigint=0", "handle_sigterm=0", "detect_leaks=0", "halt_on_error=1", "exitcode=42"],
            )
            # Emergency exit intentionally skips worker join (DESIGN §11.4 invariant 4).
            _merge_san_var(env, "TSAN_OPTIONS", ["report_thread_leaks=0", "halt_on_error=1", "exitcode=42"])
            popen_kwargs["env"] = env
        if os.name == "nt":
            popen_kwargs["creationflags"] = subprocess.CREATE_NEW_PROCESS_GROUP
        else:
            popen_kwargs["start_new_session"] = True

        proc = subprocess.Popen([str(out_exe)], **popen_kwargs)
        try:
            assert proc.stdout is not None
            ready_box: list[str] = []

            def _read_ready() -> None:
                assert proc.stdout is not None
                ready_box.append(proc.stdout.readline())

            reader = threading.Thread(target=_read_ready, daemon=True)
            reader.start()
            ready_timeout = float(cfg.get("ready_timeout_sec", 3.0))
            reader.join(timeout=ready_timeout)
            if reader.is_alive():
                _kill_process_tree(proc)
                proc.communicate(timeout=2.0)
                print(f"[FAIL] {case_name} (did not emit ready line within {ready_timeout}s)")
                failures += 1
                continue
            ready = ready_box[0].strip() if ready_box else ""
            if ready != cfg["ready_line"]:
                _kill_process_tree(proc)
                proc.communicate(timeout=2.0)
                print(f"[FAIL] {case_name} (expected ready line {cfg['ready_line']!r}, got {ready!r})")
                failures += 1
                continue

            t0 = time.monotonic()
            proc.send_signal(sig_num)

            max_sec = float(cfg["max_shutdown_sec"])
            rem_out, rem_err = proc.communicate(timeout=max_sec)
            elapsed = time.monotonic() - t0
        except subprocess.TimeoutExpired:
            _kill_process_tree(proc)
            proc.communicate(timeout=2.0)
            print(f"[FAIL] {case_name} (did not unwind within {cfg['max_shutdown_sec']}s)")
            failures += 1
            continue
        except OSError as exc:
            _kill_process_tree(proc)
            proc.communicate(timeout=2.0)
            print(f"[FAIL] {case_name} (signal delivery error: {exc})")
            failures += 1
            continue

        if proc.returncode != expect_rc:
            print(f"[FAIL] {case_name} (expected rc={expect_rc}, got rc={proc.returncode}, stderr={rem_err.strip()!r})")
            failures += 1
            continue
        if cfg["forbidden_stdout"] in rem_out:
            print(f"[FAIL] {case_name} (on_exit ran during emergency exit: stdout={rem_out!r})")
            failures += 1
            continue

        print(f"[PASS] {case_name} ({elapsed * 1000.0:.0f}ms)")

    return len(signal_cases), failures


_QUIET_PASS = False


def print(*args: Any, **kwargs: Any) -> None:  # noqa: A001
    if _QUIET_PASS and args and isinstance(args[0], str) and args[0].startswith("[PASS]"):
        return
    builtins.print(*args, **kwargs)


def main() -> int:
    global _QUIET_PASS
    if hasattr(sys.stdout, "reconfigure"):
        try:
            sys.stdout.reconfigure(line_buffering=True)
        except Exception:
            pass

    args = sys.argv[1:]
    case_timeout_sec = DEFAULT_CASE_TIMEOUT_SEC
    require_io_uring = False
    _QUIET_PASS = False
    sanitize: str | None = None
    json_out: Path | None = None
    only_cat: str | None = None
    filter_sub: str | None = None
    usage = (
        "Usage: run_e2e_tests.py <path-to-cevc> [cc-path] [--timeout <sec>] "
        "[--require-io-uring] [--sanitize <list>] [--only <lang|compiler|pkg>] "
        "[--filter <substr>] [--json-out <path>] [-q]"
    )
    positional: list[str] = []
    i = 0
    while i < len(args):
        if args[i] == "--timeout":
            if i + 1 >= len(args):
                print(usage, file=sys.stderr)
                return 2
            try:
                case_timeout_sec = float(args[i + 1])
            except ValueError:
                print(f"Invalid --timeout value: {args[i + 1]!r}", file=sys.stderr)
                return 2
            if case_timeout_sec <= 0:
                print("--timeout must be > 0", file=sys.stderr)
                return 2
            i += 2
        elif args[i] == "--require-io-uring":
            require_io_uring = True
            i += 1
        elif args[i] in ("-q", "--quiet"):
            _QUIET_PASS = True
            i += 1
        elif args[i] == "--sanitize":
            if i + 1 >= len(args):
                print(usage, file=sys.stderr)
                return 2
            sanitize = args[i + 1]
            i += 2
        elif args[i].startswith("--sanitize="):
            sanitize = args[i][len("--sanitize="):]
            i += 1
        elif args[i] == "--only":
            if i + 1 >= len(args):
                print(usage, file=sys.stderr)
                return 2
            only_cat = args[i + 1]
            i += 2
        elif args[i].startswith("--only="):
            only_cat = args[i][len("--only="):]
            i += 1
        elif args[i] == "--filter":
            if i + 1 >= len(args):
                print(usage, file=sys.stderr)
                return 2
            filter_sub = args[i + 1]
            i += 2
        elif args[i].startswith("--filter="):
            filter_sub = args[i][len("--filter="):]
            i += 1
        elif args[i] == "--json-out":
            if i + 1 >= len(args):
                print(usage, file=sys.stderr)
                return 2
            json_out = Path(args[i + 1])
            i += 2
        else:
            positional.append(args[i])
            i += 1

    if only_cat is not None and only_cat not in ("lang", "compiler", "pkg"):
        print(f"Invalid --only value: {only_cat!r} (expected lang, compiler, or pkg)", file=sys.stderr)
        return 2

    if len(positional) < 1 or len(positional) > 2:
        print(usage, file=sys.stderr)
        return 2

    t0 = time.monotonic()
    cevc_path = Path(positional[0]).resolve()
    cc_path = detect_cc_path(positional[1] if len(positional) == 2 else None)
    if not cevc_path.is_file():
        print(f"cevc executable not found: {cevc_path}", file=sys.stderr)
        return 2

    repo_root = Path(__file__).resolve().parent.parent
    manifest_path = repo_root / "tests" / "e2e" / "manifest.json"
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))

    out_dir = repo_root / "temp" / "e2e"
    out_dir.mkdir(parents=True, exist_ok=True)
    exe_ext = ".exe" if os.name == "nt" else ""

    def _match_item(item: dict) -> bool:
        file_str = str(item.get("file", item.get("source", ""))).replace("\\", "/")
        name_str = str(item.get("name", ""))
        if only_cat is not None:
            if f"tests/e2e/{only_cat}/" not in file_str:
                return False
        if filter_sub is not None:
            needle = filter_sub.lower()
            if needle not in file_str.lower() and needle not in name_str.lower():
                return False
        return True

    run_cases = [it for it in manifest["run_cases"] if _match_item(it)]
    ir_checks = [it for it in manifest["ir_checks"] if _match_item(it)]

    n1, f1, skipped_items = run_compile_and_exec_cases(
        cevc_path,
        cc_path,
        repo_root,
        out_dir,
        exe_ext,
        run_cases,
        case_timeout_sec,
        require_io_uring=require_io_uring,
        sanitize=sanitize,
    )
    n2, f2 = run_ir_checks(cevc_path, repo_root, ir_checks)
    n3, f3 = (0, 0)
    if "freestanding" in manifest and _match_item(manifest["freestanding"]):
        n3, f3 = run_freestanding_checks(cevc_path, cc_path, repo_root, out_dir, exe_ext, manifest["freestanding"])
    n4, f4 = (0, 0)
    if "emergency_signal" in manifest and _match_item(manifest["emergency_signal"]):
        n4, f4 = run_emergency_signal_check(
            cevc_path, cc_path, repo_root, out_dir, exe_ext, manifest["emergency_signal"],
            sanitize=sanitize,
        )

    n5, f5 = (0, 0)
    if "cli_guardrails" in manifest and only_cat in (None, "compiler"):
        plat = "win32" if os.name == "nt" else "posix"
        for g in manifest["cli_guardrails"]:
            if g.get("platform", "any") not in ("any", plat):
                continue
            if filter_sub is not None and filter_sub.lower() not in g.get("name", "").lower():
                continue
            n5 += 1
            g_args = [
                str(out_dir / a[len("@out/"):]) if a.startswith("@out/") else resolve_arg(a, repo_root)
                for a in g["args"]
            ]
            g_proc = run_cmd([str(cevc_path)] + g_args, timeout_sec=case_timeout_sec)
            g_ok_exit, g_kind = is_expected_diag_exit(g_proc, allowed_rcs=(1, 2))
            if g_ok_exit and g["expect_stderr_sub"] in g_proc.stderr:
                print(f"[PASS] {g['name']}")
            else:
                tag = "TIMEOUT" if g_kind == "timeout" else ("CRASH" if g_kind == "crash" else "FAIL")
                print(f"[{tag}] {g['name']} (kind={g_kind}, rc={g_proc.returncode}, stderr={g_proc.stderr.strip()!r})")
                f5 += 1

    n6, f6 = run_versioning_checks(cevc_path, cc_path, repo_root, out_dir) if (only_cat in (None, "compiler") and filter_sub is None) else (0, 0)
    n7, f7 = run_dead_code_checks(cevc_path, cc_path, repo_root, out_dir) if (only_cat in (None, "compiler") and filter_sub is None) else (0, 0)
    n8, f8 = run_build_script_guard_checks(repo_root, out_dir) if (only_cat in (None, "compiler") and filter_sub is None) else (0, 0)
    n9, f9 = run_pkg_discovery_checks(cevc_path, cc_path, out_dir, exe_ext) if (only_cat in (None, "pkg") and filter_sub is None) else (0, 0)
    n10, f10 = run_diag_flood_checks(cevc_path, out_dir) if (only_cat in (None, "compiler") and filter_sub is None) else (0, 0)

    total = n1 + n2 + n3 + n4 + n5 + n6 + n7 + n8 + n9 + n10
    failures = f1 + f2 + f3 + f4 + f5 + f6 + f7 + f8 + f9 + f10
    skipped_count = len(skipped_items)
    print(f"\nSummary: {total - failures}/{total} e2e tests passed ({failures} failed, {skipped_count} skipped)")
    if skipped_items:
        detail = "; ".join(f"{name} ({reason})" for name, reason in skipped_items)
        print(f"Skipped: {detail}")
    write_json_report(
        json_out,
        {
            "suite": "e2e",
            "total": total,
            "passed": total - failures,
            "failed": failures,
            "skipped": skipped_count,
            "skipped_items": [{"name": n, "reason": r} for n, r in skipped_items],
            "elapsed_s": round(time.monotonic() - t0, 3),
        },
    )
    return 0 if failures == 0 else 1


def run_versioning_checks(cevc_path: Path, cc_path: str | None, repo_root: Path, out_dir: Path) -> tuple[int, int]:
    total = 0
    failures = 0

    # 1. --version and -V output format
    for flag in ("--version", "-V"):
        total += 1
        p = run_cmd([str(cevc_path), flag])
        if p.returncode == 0 and "cevc " in p.stdout and "rt-abi 3" in p.stdout and "llvm-min 19" in p.stdout:
            print(f"[PASS] version_cli_{flag.lstrip('-')}")
        else:
            print(f"[FAIL] version_cli_{flag.lstrip('-')} (rc={p.returncode}, stdout={p.stdout.strip()!r}, stderr={p.stderr.strip()!r})")
            failures += 1

    # 2. --emit-ll header carries cevc version + rt-abi marker
    total += 1
    sample_src = repo_root / "tests" / "e2e" / "lang" / "01_fn_arith_control.cev"
    emit_ll_out = out_dir / "version_header_check.ll"
    p_ll = run_cmd([str(cevc_path), "--emit-ll", str(sample_src), "-o", str(emit_ll_out)])
    ll_head = emit_ll_out.read_text(encoding="utf-8", errors="replace").splitlines()[:3] if emit_ll_out.exists() else []
    if p_ll.returncode == 0 and any("Generated by cevc " in ln and "rt-abi 3" in ln for ln in ll_head):
        print("[PASS] version_emit_ll_header")
    else:
        print(f"[FAIL] version_emit_ll_header (rc={p_ll.returncode}, head={ll_head!r})")
        failures += 1

    # 3. Runtime ABI mismatch handshake fails fast before link
    total += 1
    bad_rt = out_dir / "bad_runtime_abi"
    bad_rt.mkdir(parents=True, exist_ok=True)
    (bad_rt / "cev_rt.c").write_text("/* dummy */\n", encoding="utf-8")
    (bad_rt / "cev_os.c").write_text("/* dummy */\n", encoding="utf-8")
    (bad_rt / "cev_rt.h").write_text("#define CEV_RT_ABI_VERSION 999u\n", encoding="utf-8")
    abi_cmd = [str(cevc_path), "--runtime-dir", str(bad_rt)]
    if cc_path:
        abi_cmd += ["--cc", str(cc_path)]
    abi_cmd += [str(sample_src), "-o", str(out_dir / "bad_abi_out")]
    p_abi = run_cmd(abi_cmd)
    if p_abi.returncode != 0 and "runtime ABI mismatch" in p_abi.stderr and "ABI v999" in p_abi.stderr:
        print("[PASS] version_runtime_abi_mismatch")
    else:
        print(f"[FAIL] version_runtime_abi_mismatch (rc={p_abi.returncode}, stderr={p_abi.stderr.strip()!r})")
        failures += 1

    # 4. On-failure LLVM capability probe reports human-readable LLVM 19+ diagnostic
    total += 1
    if os.name == "nt":
        fake_cc = out_dir / "fake_old_clang.bat"
        fake_cc.write_text("@echo off\r\nexit /b 1\r\n", encoding="utf-8")
    else:
        fake_cc = out_dir / "fake_old_clang.sh"
        fake_cc.write_text("#!/bin/sh\nexit 1\n", encoding="utf-8")
        fake_cc.chmod(0o755)
    p_probe = run_cmd([
        str(cevc_path),
        "-c",
        "--cc", str(fake_cc),
        str(sample_src),
        "-o", str(out_dir / "fake_cc_out.o"),
    ])
    if p_probe.returncode != 0 and "failed the minimal LLVM 19+ IR probe" in p_probe.stderr:
        print("[PASS] version_llvm_capability_probe")
    else:
        print(f"[FAIL] version_llvm_capability_probe (rc={p_probe.returncode}, stderr={p_probe.stderr.strip()!r})")
        failures += 1

    # 5. Driver compiles & links cleanly when source, output, and --runtime-dir contain spaces
    total += 1
    space_root = out_dir / "space path test"
    space_rt = space_root / "rt dir with spaces"
    if space_rt.exists():
        shutil.rmtree(space_rt)
    shutil.copytree(repo_root / "runtime", space_rt)
    space_src = space_root / "hello space.cev"
    shutil.copy2(sample_src, space_src)
    exe_suffix = ".exe" if os.name == "nt" else ""
    space_exe = space_root / f"out prog{exe_suffix}"
    space_cmd = [str(cevc_path), "--runtime-dir", str(space_rt)]
    if cc_path:
        space_cmd += ["--cc", str(cc_path)]
    space_cmd += [str(space_src), "-o", str(space_exe)]
    p_sp_build = run_cmd(space_cmd)
    if p_sp_build.returncode == 0 and space_exe.exists():
        p_sp_run = run_cmd([str(space_exe)])
        if p_sp_run.returncode == 0:
            print("[PASS] driver_paths_with_spaces")
        else:
            print(f"[FAIL] driver_paths_with_spaces (run rc={p_sp_run.returncode}, stderr={p_sp_run.stderr.strip()!r})")
            failures += 1
    else:
        print(f"[FAIL] driver_paths_with_spaces (build rc={p_sp_build.returncode}, stderr={p_sp_build.stderr.strip()!r})")
        failures += 1

    # 6. Concurrent same-directory compilation to distinct outputs leaves zero temp artifacts
    total += 1
    conc_dir = out_dir / "concurrent_tmp_isolation"
    if conc_dir.exists():
        shutil.rmtree(conc_dir)
    conc_dir.mkdir(parents=True, exist_ok=True)
    conc_results: list[tuple[int, CmdResult, Path]] = []
    conc_lock = threading.Lock()

    def _build_one(idx: int) -> None:
        out_exe = conc_dir / f"worker_{idx}{exe_suffix}"
        cmd = [str(cevc_path), str(sample_src), "-o", str(out_exe)]
        if cc_path:
            cmd += ["--cc", str(cc_path)]
        res = run_cmd(cmd)
        with conc_lock:
            conc_results.append((idx, res, out_exe))

    threads = [threading.Thread(target=_build_one, args=(i,)) for i in range(4)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()

    conc_ok = len(conc_results) == 4
    for _, res, out_exe in conc_results:
        if res.returncode != 0 or not out_exe.is_file():
            conc_ok = False
        else:
            r_exec = run_cmd([str(out_exe)])
            if r_exec.returncode != 0:
                conc_ok = False
    leftover_tmps = [p.name for p in conc_dir.iterdir() if ".tmp." in p.name or p.is_dir()]
    if conc_ok and not leftover_tmps:
        print("[PASS] driver_concurrent_temp_isolation")
    else:
        print(f"[FAIL] driver_concurrent_temp_isolation (conc_ok={conc_ok}, leftovers={leftover_tmps})")
        failures += 1
    shutil.rmtree(conc_dir, ignore_errors=True)

    # 7. Non-ASCII UTF-8 TEMP/TMPDIR compiles cleanly in Debug and ReleaseFast (covers prog.ll + rt_nostats.ll)
    total += 1
    utf8_root = out_dir / "utf8_tmp_测试_目录"
    if utf8_root.exists():
        shutil.rmtree(utf8_root)
    utf8_root.mkdir(parents=True, exist_ok=True)
    utf8_env = os.environ.copy()
    utf8_env["TEMP"] = str(utf8_root)
    utf8_env["TMP"] = str(utf8_root)
    utf8_env["TMPDIR"] = str(utf8_root)
    utf8_ok = True
    utf8_err = ""
    for mode_tag in ("Debug", "ReleaseFast"):
        u_exe = out_dir / f"utf8_tmp_out_{mode_tag}{exe_suffix}"
        u_cmd = [str(cevc_path), "-O", mode_tag, str(sample_src), "-o", str(u_exe)]
        if cc_path:
            u_cmd += ["--cc", str(cc_path)]
        u_build = run_cmd(u_cmd, env=utf8_env)
        if u_build.returncode != 0 or not u_exe.is_file():
            utf8_ok = False
            utf8_err = f"{mode_tag} build rc={u_build.returncode}: {u_build.stderr.strip()}"
            break
        u_run = run_cmd([str(u_exe)])
        if u_run.returncode != 0:
            utf8_ok = False
            utf8_err = f"{mode_tag} run rc={u_run.returncode}"
            break
    utf8_leftovers = [p.name for p in utf8_root.iterdir()]
    if utf8_ok and not utf8_leftovers:
        print("[PASS] driver_non_ascii_temp_dir")
    else:
        print(f"[FAIL] driver_non_ascii_temp_dir ({utf8_err}, leftovers={utf8_leftovers})")
        failures += 1
    shutil.rmtree(utf8_root, ignore_errors=True)

    # 8. Float non-zero underflow emits warning while succeeding; pure zero emits no warning
    total += 1
    uf_src = repo_root / "tests" / "e2e" / "compiler" / "53_float_literals_long_and_underflow.cev"
    uf_res = run_cmd([str(cevc_path), "--emit-ll", str(uf_src)])
    zero_src = out_dir / "pure_zero_float.cev"
    zero_src.write_text("fn main() i32 { var a: f32 = 0.0; var b: f64 = -0.0; if (a != 0.0 || b != 0.0) { return 1; } return 0; }\n", encoding="utf-8")
    z_res = run_cmd([str(cevc_path), "--emit-ll", str(zero_src)])
    uf_ok = (
        uf_res.returncode == 0
        and "warning: float literal underflows to zero for 'f32'" in uf_res.stderr
        and z_res.returncode == 0
        and "warning:" not in z_res.stderr
    )
    if uf_ok:
        print("[PASS] float_underflow_warning_and_zero_clean")
    else:
        print(f"[FAIL] float_underflow_warning_and_zero_clean (uf_rc={uf_res.returncode}, uf_err={uf_res.stderr.strip()!r}, z_rc={z_res.returncode}, z_err={z_res.stderr.strip()!r})")
        failures += 1

    # 8b. Package fini-without-init emits warning while succeeding; freestanding rejects init/fini
    total += 1
    lc_app = repo_root / "tests" / "e2e" / "pkg" / "lifecycle_app"
    lc_res = run_cmd([str(cevc_path), "--emit-ll", str(lc_app)])
    fs_init_src = out_dir / "freestanding_init_bad.cev"
    fs_init_src.write_text("sync fn init() {}\n", encoding="utf-8")
    fs_init_res = run_cmd([str(cevc_path), "--freestanding", "--emit-ll", str(fs_init_src)])
    lc_ok = (
        lc_res.returncode == 0
        and "warning: package 'lifecycle_right' defines 'fini()' without 'init()'" in lc_res.stderr
        and fs_init_res.returncode != 0
        and "lifecycle hook 'init' is not allowed with '--runtime=none' / '--freestanding'" in fs_init_res.stderr
    )
    if lc_ok:
        print("[PASS] pkg_fini_without_init_warning_and_freestanding_guardrail")
    else:
        print(f"[FAIL] pkg_fini_without_init_warning_and_freestanding_guardrail (lc_rc={lc_res.returncode}, lc_err={lc_res.stderr.strip()!r}, fs_rc={fs_init_res.returncode}, fs_err={fs_init_res.stderr.strip()!r})")
        failures += 1

    # 8c. Non-extern function returning ?.* T emits warning; extern fn returning ?.* T does not
    total += 1
    opt_warn_src = out_dir / "opt_ptr_ret_warn.cev"
    opt_warn_src.write_text(
        "sync fn maybe_ptr() ?.* i32 { return null; }\n"
        "fn main() i32 { _ = maybe_ptr(); return 0; }\n",
        encoding="utf-8",
    )
    opt_ext_src = out_dir / "opt_ptr_ret_extern_clean.cev"
    opt_ext_src.write_text(
        "extern sync fn ext_maybe_ptr() ?.* anyopaque;\n"
        "fn main() i32 { return 0; }\n",
        encoding="utf-8",
    )
    ow_res = run_cmd([str(cevc_path), "--emit-ll", str(opt_warn_src)])
    oe_res = run_cmd([str(cevc_path), "--emit-ll", str(opt_ext_src)])
    opt_warn_ok = (
        ow_res.returncode == 0
        and "warning: function 'maybe_ptr' returns optional pointer '?.* i32'" in ow_res.stderr
        and oe_res.returncode == 0
        and "warning:" not in oe_res.stderr
    )
    if opt_warn_ok:
        print("[PASS] opt_ptr_return_warning_and_extern_clean")
    else:
        print(f"[FAIL] opt_ptr_return_warning_and_extern_clean (ow={ow_res.returncode}:{ow_res.stderr.strip()!r}, oe={oe_res.returncode}:{oe_res.stderr.strip()!r})")
        failures += 1

    # 8d. Unreachable statement warning after return/break/continue/exhaustive branches; comptime-folded & labeled-block clean
    total += 1
    unreach_warn_src = out_dir / "unreachable_stmt_warn.cev"
    unreach_warn_src.write_text(
        "sync fn f_if(x: i32) i32 {\n"
        "    if (x > 0) { return 1; } else { return 2; }\n"
        "    return 3;\n"
        "}\n"
        "sync fn f_ret() i32 {\n"
        "    return 1;\n"
        "    var a: i32 = 2;\n"
        "    return a;\n"
        "}\n"
        "sync fn f_sw(x: i32) i32 {\n"
        "    switch (x) {\n"
        "        case 0: { return 10; },\n"
        "        else: { return 20; },\n"
        "    }\n"
        "    return 30;\n"
        "}\n"
        "sync fn f_loop(x: i32) i32 {\n"
        "    var i: i32 = 0;\n"
        "    while (i < x) {\n"
        "        if (i == 2) { break; i = 99; }\n"
        "        continue;\n"
        "        i += 1;\n"
        "    }\n"
        "    return i;\n"
        "}\n"
        "fn main() i32 {\n"
        "    return f_if(1) + f_ret() + f_sw(0) + f_loop(3);\n"
        "}\n",
        encoding="utf-8",
    )
    unreach_clean_src = out_dir / "unreachable_stmt_clean.cev"
    unreach_clean_src.write_text(
        "sync fn f_ct() i32 {\n"
        "    if (true) { return 1; }\n"
        "    return 2;\n"
        "}\n"
        "sync fn f_lbl() i32 {\n"
        "    blk: {\n"
        "        break :blk;\n"
        "    }\n"
        "    return 42;\n"
        "}\n"
        "fn main() i32 { return f_ct() + f_lbl(); }\n",
        encoding="utf-8",
    )
    uw_res = run_cmd([str(cevc_path), "--emit-ll", str(unreach_warn_src)])
    uc_res = run_cmd([str(cevc_path), "--emit-ll", str(unreach_clean_src)])
    unreach_ok = (
        uw_res.returncode == 0
        and uw_res.stderr.count("warning: unreachable statement") == 5
        and uc_res.returncode == 0
        and "warning:" not in uc_res.stderr
    )
    if unreach_ok:
        print("[PASS] unreachable_stmt_warning_and_comptime_clean")
    else:
        print(f"[FAIL] unreachable_stmt_warning_and_comptime_clean (uw={uw_res.returncode}:{uw_res.stderr.strip()!r}, uc={uc_res.returncode}:{uc_res.stderr.strip()!r})")
        failures += 1

    # 9. Valid 64-bit little-endian target triples accepted in --emit-ll (including x86_64h, arm64e, bare-metal)
    total += 1
    bm_src = repo_root / "tests" / "e2e" / "compiler" / "18_freestanding_bare_metal.cev"
    valid_targets = [
        ("x86_64h-apple-darwin", sample_src),
        ("arm64e-apple-darwin", sample_src),
        ("x86_64-w64-mingw32", sample_src),
        ("loongarch64-unknown-linux-gnu", sample_src),
        ("aarch64-unknown-none-elf", bm_src),
        ("riscv64-unknown-none-elf", bm_src),
    ]
    tgt_ok = True
    tgt_err = ""
    for triple, src_file in valid_targets:
        tr = run_cmd([str(cevc_path), "--target", triple, "--emit-ll", str(src_file)])
        if tr.returncode != 0:
            tgt_ok = False
            tgt_err = f"{triple} rc={tr.returncode}: {tr.stderr.strip()}"
            break
    if tgt_ok:
        print("[PASS] driver_valid_64bit_le_targets")
    else:
        print(f"[FAIL] driver_valid_64bit_le_targets ({tgt_err})")
        failures += 1

    # 10. --print-runtime-dir / --print-std-dir + fail-closed overrides (P2-05)
    total += 1
    pr_rt = run_cmd([str(cevc_path), "--print-runtime-dir"])
    pr_std = run_cmd([str(cevc_path), "--print-std-dir"])
    empty_std = out_dir / "empty_std_override"
    empty_std.mkdir(parents=True, exist_ok=True)
    time_import_src = out_dir / "std_override_check.cev"
    time_import_src.write_text(
        'const time = import "std/time";\nfn main() i32 { const d: time.Duration = time.from_ms(1); if (time.as_ms(d) == 1) { return 0; } return 1; }\n',
        encoding="utf-8",
    )
    bad_rt_pr = run_cmd([str(cevc_path), "--print-runtime-dir", "--runtime-dir", str(empty_std)])
    bad_std_pr = run_cmd([str(cevc_path), "--print-std-dir", "--std-dir", str(out_dir / "no_such_std_dir")])
    no_fb_std = run_cmd([str(cevc_path), "--std-dir", str(empty_std), "--emit-ll", str(time_import_src)], cwd=repo_root)
    p205_basic_ok = (
        pr_rt.returncode == 0
        and Path(pr_rt.stdout.strip()).is_dir()
        and (Path(pr_rt.stdout.strip()) / "cev_rt.c").is_file()
        and pr_std.returncode == 0
        and Path(pr_std.stdout.strip()).is_dir()
        and (Path(pr_std.stdout.strip()) / "time" / "cev.pkg").is_file()
        and bad_rt_pr.returncode != 0
        and bad_std_pr.returncode != 0
        and no_fb_std.returncode != 0
        and "not found" in no_fb_std.stderr
    )
    if p205_basic_ok:
        print("[PASS] paths_print_dirs_and_fail_closed_overrides")
    else:
        print(
            f"[FAIL] paths_print_dirs_and_fail_closed_overrides "
            f"(rt={pr_rt.returncode}:{pr_rt.stdout.strip()!r}, std={pr_std.returncode}:{pr_std.stdout.strip()!r}, "
            f"bad_rt={bad_rt_pr.returncode}, bad_std={bad_std_pr.returncode}, no_fb={no_fb_std.returncode}:{no_fb_std.stderr.strip()!r})"
        )
        failures += 1

    # 11. Unpacked release-bundle invocation via bare 'cevc' on PATH from an unrelated CWD (P2-05)
    total += 1
    bundle_dir = out_dir / "p205_bundle"
    unrelated_cwd = out_dir / "p205_unrelated_cwd"
    if bundle_dir.exists():
        shutil.rmtree(bundle_dir)
    if unrelated_cwd.exists():
        shutil.rmtree(unrelated_cwd)
    bundle_dir.mkdir(parents=True, exist_ok=True)
    unrelated_cwd.mkdir(parents=True, exist_ok=True)
    bundle_cevc = bundle_dir / f"cevc{exe_suffix}"
    shutil.copy2(cevc_path, bundle_cevc)
    shutil.copytree(repo_root / "runtime", bundle_dir / "runtime")
    shutil.copytree(repo_root / "std", bundle_dir / "std")
    path_env = os.environ.copy()
    path_env["PATH"] = str(bundle_dir) + os.pathsep + path_env.get("PATH", "")
    path_src = unrelated_cwd / "use_std_time.cev"
    path_src.write_text(
        'const time = import "std/time";\n'
        'fn main() i32 {\n'
        '    const ms: u64 = time.as_ms_ceil(time.from_ns(1900000));\n'
        '    if (ms != 2) { return 1; }\n'
        '    @println("PATH_BUNDLE_OK");\n'
        '    return 0;\n'
        '}\n',
        encoding="utf-8",
    )
    path_exe = unrelated_cwd / f"use_std_time{exe_suffix}"
    cevc_path_prefix = ["cmd", "/c", "cevc"] if os.name == "nt" else ["cevc"]
    b_rt = run_cmd(cevc_path_prefix + ["--print-runtime-dir"], cwd=unrelated_cwd, env=path_env)
    b_std = run_cmd(cevc_path_prefix + ["--print-std-dir"], cwd=unrelated_cwd, env=path_env)
    b_cmd = cevc_path_prefix + [str(path_src), "-o", str(path_exe)]
    if cc_path:
        b_cmd += ["--cc", str(cc_path)]
    b_build = run_cmd(b_cmd, cwd=unrelated_cwd, env=path_env)
    b_run = run_cmd([str(path_exe)], cwd=unrelated_cwd) if b_build.returncode == 0 and path_exe.is_file() else None
    p205_path_ok = (
        b_rt.returncode == 0
        and Path(b_rt.stdout.strip()).resolve() == (bundle_dir / "runtime").resolve()
        and b_std.returncode == 0
        and Path(b_std.stdout.strip()).resolve() == (bundle_dir / "std").resolve()
        and b_build.returncode == 0
        and b_run is not None
        and b_run.returncode == 0
        and b_run.stdout.strip() == "PATH_BUNDLE_OK"
    )
    if p205_path_ok:
        print("[PASS] paths_bundle_invocation_via_PATH")
    else:
        print(
            f"[FAIL] paths_bundle_invocation_via_PATH "
            f"(rt={b_rt.returncode}:{b_rt.stdout.strip()!r}, std={b_std.returncode}:{b_std.stdout.strip()!r}, "
            f"build={b_build.returncode}:{b_build.stderr.strip()!r}, run={None if b_run is None else (b_run.returncode, b_run.stdout.strip())})"
        )
        failures += 1
    shutil.rmtree(bundle_dir, ignore_errors=True)
    shutil.rmtree(unrelated_cwd, ignore_errors=True)

    # 12. More than 16 --c-src inputs (P2-06 dynamic array)
    total += 1
    csrc_dir = out_dir / "p206_many_csrc"
    if csrc_dir.exists():
        shutil.rmtree(csrc_dir)
    csrc_dir.mkdir(parents=True, exist_ok=True)
    c_files: list[Path] = []
    extern_decls: list[str] = []
    sum_lines: list[str] = []
    n_csrcs = 20
    for idx in range(n_csrcs):
        cf = csrc_dir / f"part_{idx}.c"
        cf.write_text(f"int cev_csrc_val_{idx}(void) {{ return {idx + 1}; }}\n", encoding="utf-8")
        c_files.append(cf)
        extern_decls.append(f"extern sync fn cev_csrc_val_{idx}() i32;")
        sum_lines.append(f"    total += cev_csrc_val_{idx}();")
    cev_many = csrc_dir / "main_many.cev"
    cev_many.write_text(
        "\n".join(extern_decls)
        + "\nfn main() i32 {\n    var total: i32 = 0;\n"
        + "\n".join(sum_lines)
        + "\n    if (total != 210) { return 1; }\n    @println(\"MANY_CSRC_OK\");\n    return 0;\n}\n",
        encoding="utf-8",
    )
    many_exe = csrc_dir / f"many_csrc{exe_suffix}"
    many_cmd = [str(cevc_path), str(cev_many), "-o", str(many_exe)]
    if cc_path:
        many_cmd += ["--cc", str(cc_path)]
    for cf in c_files:
        many_cmd += ["--c-src", str(cf)]
    many_build = run_cmd(many_cmd)
    many_run = run_cmd([str(many_exe)]) if many_build.returncode == 0 and many_exe.is_file() else None
    if many_build.returncode == 0 and many_run is not None and many_run.returncode == 0 and many_run.stdout.strip() == "MANY_CSRC_OK":
        print("[PASS] driver_dynamic_c_src_over_16")
    else:
        print(
            f"[FAIL] driver_dynamic_c_src_over_16 "
            f"(build={many_build.returncode}:{many_build.stderr.strip()!r}, run={None if many_run is None else (many_run.returncode, many_run.stdout.strip())})"
        )
        failures += 1
    shutil.rmtree(csrc_dir, ignore_errors=True)

    # 13. Content-addressed runtime object cache: cold/warm hit, key invalidation,
    # --no-cache, concurrent cold publish, and unwritable cache graceful fallback (P2-06)
    total += 1
    cache_root = out_dir / "p206_rt_cache"
    if cache_root.exists():
        shutil.rmtree(cache_root)
    cache_root.mkdir(parents=True, exist_ok=True)
    cache_work = out_dir / "p206_cache_work"
    if cache_work.exists():
        shutil.rmtree(cache_work)
    cache_work.mkdir(parents=True, exist_ok=True)

    def _list_cached_objs(root: Path) -> dict[Path, int]:
        rt_ns = root / "rt-v1"
        if not rt_ns.is_dir():
            return {}
        return {p: p.stat().st_mtime_ns for p in rt_ns.rglob("*.o") if p.is_file()}

    expected_rt_objs = 4 if os.name == "nt" else 3
    cache_ok = True
    cache_err = ""

    # 13a. Cold build populates cache; warm build reuses exact files (mtime unchanged)
    c_exe1 = cache_work / f"c1{exe_suffix}"
    c_cmd1 = [str(cevc_path), "--cache-dir", str(cache_root), str(sample_src), "-o", str(c_exe1)]
    if cc_path:
        c_cmd1 += ["--cc", str(cc_path)]
    r_cold = run_cmd(c_cmd1)
    objs_after_cold = _list_cached_objs(cache_root)
    if r_cold.returncode != 0 or len(objs_after_cold) != expected_rt_objs:
        cache_ok = False
        cache_err = f"cold rc={r_cold.returncode} objs={len(objs_after_cold)} (expected {expected_rt_objs}): {r_cold.stderr.strip()}"

    if cache_ok:
        c_exe2 = cache_work / f"c2{exe_suffix}"
        c_cmd2 = [str(cevc_path), "--cache-dir", str(cache_root), str(sample_src), "-o", str(c_exe2)]
        if cc_path:
            c_cmd2 += ["--cc", str(cc_path)]
        r_warm = run_cmd(c_cmd2)
        objs_after_warm = _list_cached_objs(cache_root)
        r_warm_run = run_cmd([str(c_exe2)]) if r_warm.returncode == 0 and c_exe2.is_file() else None
        if (
            r_warm.returncode != 0
            or objs_after_warm != objs_after_cold
            or r_warm_run is None
            or r_warm_run.returncode != 0
        ):
            cache_ok = False
            cache_err = f"warm rc={r_warm.returncode} same_objs={objs_after_warm == objs_after_cold}"

    # 13b. Changing --no-rt-stats / -O ReleaseFast / runtime header content invalidates cache
    if cache_ok:
        c_exe3 = cache_work / f"c3{exe_suffix}"
        c_cmd3 = [str(cevc_path), "--cache-dir", str(cache_root), "-O", "ReleaseFast", str(sample_src), "-o", str(c_exe3)]
        if cc_path:
            c_cmd3 += ["--cc", str(cc_path)]
        r_opt = run_cmd(c_cmd3)
        objs_after_opt = _list_cached_objs(cache_root)
        if r_opt.returncode != 0 or len(objs_after_opt) <= len(objs_after_cold):
            cache_ok = False
            cache_err = f"opt-invalidation rc={r_opt.returncode} objs={len(objs_after_opt)}"

    if cache_ok:
        rt_copy = cache_work / "rt_copy"
        shutil.copytree(repo_root / "runtime", rt_copy)
        hdr = rt_copy / "cev_rt.h"
        hdr.write_text(hdr.read_text(encoding="utf-8") + "\n/* cache invalidation sentinel */\n", encoding="utf-8")
        c_exe4 = cache_work / f"c4{exe_suffix}"
        c_cmd4 = [
            str(cevc_path),
            "--cache-dir", str(cache_root),
            "--runtime-dir", str(rt_copy),
            str(sample_src),
            "-o", str(c_exe4),
        ]
        if cc_path:
            c_cmd4 += ["--cc", str(cc_path)]
        r_hdr = run_cmd(c_cmd4)
        objs_after_hdr = _list_cached_objs(cache_root)
        if r_hdr.returncode != 0 or len(objs_after_hdr) <= len(objs_after_opt):
            cache_ok = False
            cache_err = f"header-invalidation rc={r_hdr.returncode} objs={len(objs_after_hdr)}"
        else:
            os_sub = rt_copy / "os" / "os_print.c"
            os_sub.write_text(os_sub.read_text(encoding="utf-8") + "\n/* os subfile sentinel */\n", encoding="utf-8")
            c_exe4b = cache_work / f"c4b{exe_suffix}"
            c_cmd4b = [
                str(cevc_path),
                "--cache-dir", str(cache_root),
                "--runtime-dir", str(rt_copy),
                str(sample_src),
                "-o", str(c_exe4b),
            ]
            if cc_path:
                c_cmd4b += ["--cc", str(cc_path)]
            r_os_sub = run_cmd(c_cmd4b)
            objs_after_os_sub = _list_cached_objs(cache_root)
            if r_os_sub.returncode != 0 or len(objs_after_os_sub) != len(objs_after_hdr) + 1:
                cache_ok = False
                cache_err = f"os-subfile-invalidation rc={r_os_sub.returncode} objs={len(objs_after_os_sub)} (expected {len(objs_after_hdr) + 1})"

    # 13c. --no-cache neither reads nor writes cache dir
    if cache_ok:
        nocache_dir = cache_work / "nocache_dir"
        c_exe5 = cache_work / f"c5{exe_suffix}"
        c_cmd5 = [str(cevc_path), "--cache-dir", str(nocache_dir), "--no-cache", str(sample_src), "-o", str(c_exe5)]
        if cc_path:
            c_cmd5 += ["--cc", str(cc_path)]
        r_nc = run_cmd(c_cmd5)
        if r_nc.returncode != 0 or nocache_dir.exists():
            cache_ok = False
            cache_err = f"--no-cache rc={r_nc.returncode} dir_created={nocache_dir.exists()}"

    # 13d. 4-way concurrent cold publish into a shared empty cache dir
    if cache_ok:
        conc_cache = cache_work / "conc_cache"
        conc_cache.mkdir(parents=True, exist_ok=True)
        cc_results: list[tuple[int, CmdResult, Path]] = []
        cc_lock = threading.Lock()

        def _build_cached(idx: int) -> None:
            oe = cache_work / f"cc_{idx}{exe_suffix}"
            cmd = [str(cevc_path), "--cache-dir", str(conc_cache), str(sample_src), "-o", str(oe)]
            if cc_path:
                cmd += ["--cc", str(cc_path)]
            res = run_cmd(cmd)
            with cc_lock:
                cc_results.append((idx, res, oe))

        threads = [threading.Thread(target=_build_cached, args=(i,)) for i in range(4)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        leftover_tmps = [p.name for p in conc_cache.rglob("*.tmp.*")]
        conc_objs = _list_cached_objs(conc_cache)
        for _, res, oe in cc_results:
            if res.returncode != 0 or not oe.is_file() or run_cmd([str(oe)]).returncode != 0:
                cache_ok = False
                cache_err = f"concurrent build failed: rc={res.returncode} {res.stderr.strip()}"
                break
        if cache_ok and (leftover_tmps or len(conc_objs) != expected_rt_objs):
            cache_ok = False
            cache_err = f"concurrent cache state bad: tmps={leftover_tmps} objs={len(conc_objs)}"

    # 13e. Unwritable cache path (regular file as --cache-dir) degrades gracefully
    if cache_ok:
        blocker_file = cache_work / "not_a_dir"
        blocker_file.write_text("blocker", encoding="utf-8")
        c_exe6 = cache_work / f"c6{exe_suffix}"
        c_cmd6 = [str(cevc_path), "--cache-dir", str(blocker_file), str(sample_src), "-o", str(c_exe6)]
        if cc_path:
            c_cmd6 += ["--cc", str(cc_path)]
        r_ro = run_cmd(c_cmd6)
        if r_ro.returncode != 0 or not c_exe6.is_file() or run_cmd([str(c_exe6)]).returncode != 0:
            cache_ok = False
            cache_err = f"unwritable-cache fallback failed: rc={r_ro.returncode} {r_ro.stderr.strip()}"

    if cache_ok:
        print("[PASS] driver_rt_object_cache")
    else:
        print(f"[FAIL] driver_rt_object_cache ({cache_err})")
        failures += 1
    shutil.rmtree(cache_root, ignore_errors=True)
    shutil.rmtree(cache_work, ignore_errors=True)

    # 14. _hosted.cev monotonic specialization suffix (std/mem dedup + override + freestanding skip)
    total += 1
    hs_dir = out_dir / "hosted_suffix_check"
    shutil.rmtree(hs_dir, ignore_errors=True)
    hs_dir.mkdir(parents=True, exist_ok=True)
    hs_ok = True
    hs_err = ""

    # 14a. Freestanding import of std/mem succeeds and omits hosted allocator symbols
    fs_ok_src = hs_dir / "fs_mem_ok.cev"
    fs_ok_src.write_text(
        """const mem = import "std/mem";

extern sync fn kmain() i32 {
    if (mem.is_power_of_two(64)) {
        return 0;
    }
    return 1;
}
""",
        encoding="utf-8",
        newline="\n",
    )
    r_fs_ok = run_cmd([str(cevc_path), "--freestanding", "--emit-ll", str(fs_ok_src)])
    if (
        r_fs_ok.returncode != 0
        or "cev_os_page_alloc_aligned" in r_fs_ok.stdout
        or "cev_mi_alloc" in r_fs_ok.stdout
    ):
        hs_ok = False
        hs_err = f"freestanding std/mem ok failed: rc={r_fs_ok.returncode} err={r_fs_ok.stderr.strip()!r}"

    # 14b. Freestanding call to mem.page_allocator() is rejected at sema (os_alloc_hosted.cev skipped)
    if hs_ok:
        fs_bad_src = hs_dir / "fs_mem_bad.cev"
        fs_bad_src.write_text(
            """const mem = import "std/mem";

extern sync fn kmain() i32 {
    const _a = mem.page_allocator();
    return 0;
}
""",
            encoding="utf-8",
            newline="\n",
        )
        r_fs_bad = run_cmd([str(cevc_path), "--freestanding", "--emit-ll", str(fs_bad_src)])
        if r_fs_bad.returncode != 1 or "page_allocator" not in r_fs_bad.stderr:
            hs_ok = False
            hs_err = f"freestanding page_allocator rejection failed: rc={r_fs_bad.returncode} err={r_fs_bad.stderr.strip()!r}"

    # 14c. Direct single-file invocation rejects _hosted.cev under --freestanding
    if hs_ok:
        r_direct_fs = run_cmd([
            str(cevc_path), "--freestanding", "--emit-ll",
            str(repo_root / "std" / "mem" / "os_alloc_hosted.cev"),
        ])
        if r_direct_fs.returncode != 1 or "platform suffix" not in r_direct_fs.stderr:
            hs_ok = False
            hs_err = f"direct _hosted.cev freestanding reject failed: rc={r_direct_fs.returncode} err={r_direct_fs.stderr.strip()!r}"

    # 14d. More-specific OS suffixes (_win32 / _posix) override _hosted for the same stem
    if hs_ok:
        ov_pkg = hs_dir / "ov_pkg"
        ov_pkg.mkdir(parents=True, exist_ok=True)
        (ov_pkg / "cev.pkg").write_text('name = "ov_pkg"\n', encoding="utf-8", newline="\n")
        (ov_pkg / "only_hosted.cev").write_text(
            "pub sync fn hosted_val() i32 {\n    return 10;\n}\n",
            encoding="utf-8",
            newline="\n",
        )
        (ov_pkg / "spec_hosted.cev").write_text(
            "pub sync fn spec_val() i32 {\n    return 1;\n}\n",
            encoding="utf-8",
            newline="\n",
        )
        (ov_pkg / "spec_win32.cev").write_text(
            "pub sync fn spec_val() i32 {\n    return 2;\n}\n",
            encoding="utf-8",
            newline="\n",
        )
        (ov_pkg / "spec_posix.cev").write_text(
            "pub sync fn spec_val() i32 {\n    return 3;\n}\n",
            encoding="utf-8",
            newline="\n",
        )
        (ov_pkg / "main.cev").write_text(
            "fn main() i32 {\n    return hosted_val() + spec_val();\n}\n",
            encoding="utf-8",
            newline="\n",
        )
        ov_exe = hs_dir / f"ov_pkg_bin{exe_suffix}"
        ov_cmd = [str(cevc_path), str(ov_pkg), "-o", str(ov_exe)]
        if cc_path:
            ov_cmd += ["--cc", str(cc_path)]
        r_ov_b = run_cmd(ov_cmd)
        want_rc = 12 if os.name == "nt" else 13
        r_ov_r = run_cmd([str(ov_exe)]) if r_ov_b.returncode == 0 and ov_exe.is_file() else None
        if r_ov_b.returncode != 0 or r_ov_r is None or r_ov_r.returncode != want_rc:
            hs_ok = False
            hs_err = (
                f"override pkg failed: build_rc={r_ov_b.returncode} "
                f"run_rc={r_ov_r.returncode if r_ov_r else None} want={want_rc} err={r_ov_b.stderr.strip()!r}"
            )

    if hs_ok:
        print("[PASS] pkg_hosted_suffix_selection_and_override")
    else:
        print(f"[FAIL] pkg_hosted_suffix_selection_and_override ({hs_err})")
        failures += 1
    shutil.rmtree(hs_dir, ignore_errors=True)

    return total, failures



def run_dead_code_checks(cevc_path: Path, cc_path: str | None, repo_root: Path, out_dir: Path) -> tuple[int, int]:
    total = 0
    failures = 0
    dce_dir = out_dir / "dead_code_checks"
    dce_dir.mkdir(parents=True, exist_ok=True)
    cc_args = ["--cc", str(cc_path)] if cc_path else []
    exe_suffix = ".exe" if os.name == "nt" else ""

    # 1. Sync call chain + global function pointer + extern callback with body all preserved
    total += 1
    src1 = dce_dir / "sync_global_extern.cev"
    src1.write_text(
        """global const CB: sync fn(i32) i32 = global_cb;

sync fn sync_leaf(x: i32) i32 {
    return x + 1;
}

sync fn sync_mid(x: i32) i32 {
    return sync_leaf(x) * 2;
}

sync fn global_cb(x: i32) i32 {
    return x + 10;
}

extern sync fn c_callback(x: i32) i32 {
    return x + 7;
}

fn main() i32 {
    return sync_mid(5) + CB(3);
}
""",
        encoding="utf-8",
        newline="\n",
    )
    exe1 = dce_dir / f"sync_global_extern{exe_suffix}"
    ll1 = Path(f"{exe1}.tmp.ll")
    p1 = run_cmd([str(cevc_path), "--keep-ll", *cc_args, str(src1), "-o", str(exe1)])
    r1 = run_cmd([str(exe1)]) if p1.returncode == 0 and exe1.exists() else None
    ir1 = ll1.read_text(encoding="utf-8", errors="replace") if ll1.exists() else ""
    if (
        p1.returncode == 0
        and r1 is not None
        and r1.returncode == 25
        and "define " in ir1
        and "@cev_fn_sync_leaf(" in ir1
        and "@cev_fn_sync_mid(" in ir1
        and "@cev_fn_global_cb(" in ir1
        and "@c_callback(" in ir1
        and "warning:" not in p1.stderr
    ):
        print("[PASS] dce_sync_chain_global_fnptr_and_extern_cb")
    else:
        print(
            f"[FAIL] dce_sync_chain_global_fnptr_and_extern_cb "
            f"(build_rc={p1.returncode}, run_rc={r1.returncode if r1 else None}, stderr={p1.stderr.strip()!r})"
        )
        failures += 1

    # 2. Dead self-recursion & mutual recursion eliminated together; root private warnings + '_' suppression
    total += 1
    src2 = dce_dir / "dead_recursion.cev"
    src2.write_text(
        """fn dead_self(n: i32) i32 {
    if (n <= 0) {
        return 0;
    }
    return dead_self(n - 1);
}

fn dead_ping(n: i32) i32 {
    if (n <= 0) {
        return 0;
    }
    return dead_pong(n - 1);
}

fn dead_pong(n: i32) i32 {
    if (n <= 0) {
        return 0;
    }
    return dead_ping(n - 1);
}

fn _ignored_helper() i32 {
    return 99;
}

fn main() i32 {
    return 0;
}
""",
        encoding="utf-8",
        newline="\n",
    )
    ll2 = dce_dir / "dead_recursion.ll"
    p2 = run_cmd([str(cevc_path), "--emit-ll", str(src2), "-o", str(ll2)])
    ir2 = ll2.read_text(encoding="utf-8", errors="replace") if ll2.exists() else ""
    if (
        p2.returncode == 0
        and "@cev_fn_dead_self(" not in ir2
        and "@cev_fn_dead_ping(" not in ir2
        and "@cev_fn_dead_pong(" not in ir2
        and "@cev_fn__ignored_helper(" not in ir2
        and "warning:" in p2.stderr
        and "'dead_self'" in p2.stderr
        and "'dead_ping'" in p2.stderr
        and "'dead_pong'" in p2.stderr
        and "_ignored_helper" not in p2.stderr
    ):
        print("[PASS] dce_dead_recursion_and_warnings")
    else:
        print(f"[FAIL] dce_dead_recursion_and_warnings (rc={p2.returncode}, stderr={p2.stderr.strip()!r})")
        failures += 1

    # 3. --emit-ll preserves unused pub fn with zero warnings
    total += 1
    src3 = dce_dir / "pub_api.cev"
    src3.write_text(
        """pub fn exported_api(x: i32) i32 {
    return x + 42;
}

fn main() i32 {
    return 0;
}
""",
        encoding="utf-8",
        newline="\n",
    )
    ll3 = dce_dir / "pub_api.ll"
    p3 = run_cmd([str(cevc_path), "--emit-ll", str(src3), "-o", str(ll3)])
    ir3 = ll3.read_text(encoding="utf-8", errors="replace") if ll3.exists() else ""
    if p3.returncode == 0 and "@cev_fn_exported_api(" in ir3 and "warning:" not in p3.stderr:
        print("[PASS] dce_pub_preserved_in_emit_ll")
    else:
        print(f"[FAIL] dce_pub_preserved_in_emit_ll (rc={p3.returncode}, stderr={p3.stderr.strip()!r})")
        failures += 1

    # 4. -c object mode preserves unused pub fn with zero warnings
    total += 1
    obj4 = dce_dir / "pub_api.o"
    ll4 = Path(f"{obj4}.tmp.ll")
    p4 = run_cmd([str(cevc_path), "-c", "--keep-ll", *cc_args, str(src3), "-o", str(obj4)])
    ir4 = ll4.read_text(encoding="utf-8", errors="replace") if ll4.exists() else ""
    if p4.returncode == 0 and obj4.exists() and "@cev_fn_exported_api(" in ir4 and "warning:" not in p4.stderr:
        print("[PASS] dce_pub_preserved_in_obj")
    else:
        print(f"[FAIL] dce_pub_preserved_in_obj (rc={p4.returncode}, stderr={p4.stderr.strip()!r})")
        failures += 1

    # 5. Whole-program exe mode prunes unused pub fn (including imported std) with zero warnings
    total += 1
    src5 = dce_dir / "exe_prune_pub.cev"
    src5.write_text(
        """const mem = import "std/mem";

pub fn unused_pub() i32 {
    return 123;
}

fn main() i32 {
    var b: [64] u8;
    var fba: mem.FixedBufferAllocator = mem.fixed_buffer_init(b[0..64]);
    const child: mem.Allocator = mem.fixed_buffer_allocator(fba.&);
    var arena: mem.ArenaAllocator = mem.arena_init(child);
    mem.arena_deinit(move arena);
    return 0;
}
""",
        encoding="utf-8",
        newline="\n",
    )
    exe5 = dce_dir / f"exe_prune_pub{exe_suffix}"
    ll5 = Path(f"{exe5}.tmp.ll")
    p5 = run_cmd([str(cevc_path), "--keep-ll", *cc_args, str(src5), "-o", str(exe5)])
    r5 = run_cmd([str(exe5)]) if p5.returncode == 0 and exe5.exists() else None
    ir5 = ll5.read_text(encoding="utf-8", errors="replace") if ll5.exists() else ""
    if (
        p5.returncode == 0
        and r5 is not None
        and r5.returncode == 0
        and "@cev_fn_unused_pub(" not in ir5
        and "define " in ir5
        and "arena_deinit(" in ir5
        and "arena_reset(" not in ir5
        and "warning:" not in p5.stderr
    ):
        print("[PASS] dce_pub_pruned_in_exe_with_std")
    else:
        print(
            f"[FAIL] dce_pub_pruned_in_exe_with_std "
            f"(build_rc={p5.returncode}, run_rc={r5.returncode if r5 else None}, stderr={p5.stderr.strip()!r})"
        )
        failures += 1

    # 6. Freestanding extern entry keeps its callees while pruning dead private fn
    total += 1
    src6 = dce_dir / "freestanding_dce.cev"
    src6.write_text(
        """sync fn helper() i32 {
    return 7;
}

sync fn dead_priv() i32 {
    return 1;
}

extern sync fn kmain() i32 {
    return helper();
}
""",
        encoding="utf-8",
        newline="\n",
    )
    ll6 = dce_dir / "freestanding_dce.ll"
    p6 = run_cmd([
        str(cevc_path),
        "--target", "x86_64-unknown-none-elf",
        "--emit-ll",
        str(src6),
        "-o", str(ll6),
    ])
    ir6 = ll6.read_text(encoding="utf-8", errors="replace") if ll6.exists() else ""
    if (
        p6.returncode == 0
        and "@kmain(" in ir6
        and "@cev_fn_helper(" in ir6
        and "@cev_fn_dead_priv(" not in ir6
        and "warning:" in p6.stderr
        and "'dead_priv'" in p6.stderr
    ):
        print("[PASS] dce_freestanding_extern_root")
    else:
        print(f"[FAIL] dce_freestanding_extern_root (rc={p6.returncode}, stderr={p6.stderr.strip()!r})")
        failures += 1

    # 7. Unused bodyless extern decl omitted from --emit-ll; used extern decl preserved
    total += 1
    src7 = dce_dir / "extern_decl_dce.cev"
    src7.write_text(
        """extern sync fn unused_c_fn(x: i32) i32;
extern sync fn used_c_fn(x: i32) i32;

fn main() i32 {
    return used_c_fn(42);
}
""",
        encoding="utf-8",
        newline="\n",
    )
    ll7 = dce_dir / "extern_decl_dce.ll"
    p7 = run_cmd([str(cevc_path), "--emit-ll", str(src7), "-o", str(ll7)])
    ir7 = ll7.read_text(encoding="utf-8", errors="replace") if ll7.exists() else ""
    if (
        p7.returncode == 0
        and "declare " in ir7
        and "@used_c_fn(" in ir7
        and "@unused_c_fn(" not in ir7
        and "warning:" not in p7.stderr
    ):
        print("[PASS] dce_extern_decl_pruned")
    else:
        print(f"[FAIL] dce_extern_decl_pruned (rc={p7.returncode}, stderr={p7.stderr.strip()!r})")
        failures += 1

    return total, failures


def run_build_script_guard_checks(repo_root: Path, out_dir: Path) -> tuple[int, int]:
    total = 0
    failures = 0
    guard_dir = out_dir / "build_script_guards"
    if guard_dir.exists():
        shutil.rmtree(guard_dir)
    guard_dir.mkdir(parents=True, exist_ok=True)

    def run_build_script(action: str, target_dir: str) -> subprocess.CompletedProcess[str]:
        env = os.environ.copy()
        env["CEV_BUILD_DIR"] = target_dir
        if os.name == "nt":
            cmd = ["cmd", "/c", str(repo_root / "build.bat"), action]
        else:
            cmd = ["sh", str(repo_root / "build.sh"), action]
        return subprocess.run(cmd, cwd=str(repo_root), env=env, capture_output=True, text=True, timeout=15.0)

    # 1. Refuse cleaning repository root
    total += 1
    r1 = run_build_script("clean", str(repo_root))
    if r1.returncode != 0:
        print("[PASS] build_guard_refuses_repo_root")
    else:
        print(f"[FAIL] build_guard_refuses_repo_root (rc={r1.returncode})")
        failures += 1

    # 2. Refuse '..' after non-existent path segment on both build and clean
    total += 1
    ghost_dir = repo_root / "nonexistent_p111_guard_probe"
    if ghost_dir.exists():
        shutil.rmtree(ghost_dir)
    sep = "\\" if os.name == "nt" else "/"
    ghost_up1 = f"{ghost_dir}{sep}.."
    ghost_up2 = f"{ghost_dir}{sep}..{sep}.."
    r_gc1 = run_build_script("clean", ghost_up1)
    r_gb1 = run_build_script("build", ghost_up1)
    r_gc2 = run_build_script("clean", ghost_up2)
    r_gb2 = run_build_script("build", ghost_up2)
    if (
        r_gc1.returncode != 0
        and r_gb1.returncode != 0
        and r_gc2.returncode != 0
        and r_gb2.returncode != 0
        and not ghost_dir.exists()
        and not (repo_root / ".cev-build-dir").exists()
    ):
        print("[PASS] build_guard_refuses_nonexistent_dotdot")
    else:
        print(
            f"[FAIL] build_guard_refuses_nonexistent_dotdot "
            f"(rcs={r_gc1.returncode},{r_gb1.returncode},{r_gc2.returncode},{r_gb2.returncode}, "
            f"ghost={ghost_dir.exists()})"
        )
        failures += 1

    # 3. Refuse cleaning unmarked non-empty directory and preserve its contents
    total += 1
    unmarked = guard_dir / "unmarked"
    unmarked.mkdir(parents=True, exist_ok=True)
    sentinel = unmarked / "keep.txt"
    sentinel.write_text("do not delete\n", encoding="utf-8")
    r2 = run_build_script("clean", str(unmarked))
    if r2.returncode != 0 and sentinel.is_file():
        print("[PASS] build_guard_refuses_unmarked_dir")
    else:
        print(f"[FAIL] build_guard_refuses_unmarked_dir (rc={r2.returncode}, exists={sentinel.is_file()})")
        failures += 1

    # 4. Refuse cleaning directory whose marker belongs to another source root
    total += 1
    wrong = guard_dir / "wrong_root"
    wrong.mkdir(parents=True, exist_ok=True)
    (wrong / ".cev-build-dir").write_text("cev-build-dir-v1\nsource_root=/nonexistent/other/repo\n", encoding="utf-8")
    keep2 = wrong / "keep.txt"
    keep2.write_text("keep\n", encoding="utf-8")
    r3 = run_build_script("clean", str(wrong))
    if r3.returncode != 0 and keep2.is_file():
        print("[PASS] build_guard_refuses_foreign_marker")
    else:
        print(f"[FAIL] build_guard_refuses_foreign_marker (rc={r3.returncode}, exists={keep2.is_file()})")
        failures += 1

    # 5. Refuse symlink marker (never follow/truncate target on build or clean)
    sym_case = guard_dir / "symlink_marker"
    sym_case.mkdir(parents=True, exist_ok=True)
    victim = guard_dir / "victim.txt"
    victim.write_text("UNTOUCHED\n", encoding="utf-8")
    sym_link = sym_case / ".cev-build-dir"
    created_symlink = False
    try:
        os.symlink(str(victim), str(sym_link))
        created_symlink = True
    except OSError:
        created_symlink = False
    if created_symlink:
        total += 1
        rs_clean = run_build_script("clean", str(sym_case))
        rs_build = run_build_script("build", str(sym_case))
        if (
            rs_clean.returncode != 0
            and rs_build.returncode != 0
            and victim.read_text(encoding="utf-8") == "UNTOUCHED\n"
        ):
            print("[PASS] build_guard_refuses_symlink_marker")
        else:
            print(
                f"[FAIL] build_guard_refuses_symlink_marker "
                f"(clean_rc={rs_clean.returncode}, build_rc={rs_build.returncode}, victim={victim.read_text(encoding='utf-8')!r})"
            )
            failures += 1

    # 6. Accept cleaning directory carrying valid marker bound to this repo root
    total += 1
    valid = guard_dir / "valid_marker"
    valid.mkdir(parents=True, exist_ok=True)
    real_root = str(repo_root.resolve())
    (valid / ".cev-build-dir").write_text(f"cev-build-dir-v1\nsource_root={real_root}\n", encoding="utf-8")
    (valid / "artifact.o").write_text("dummy\n", encoding="utf-8")
    r4 = run_build_script("clean", str(valid))
    if r4.returncode == 0 and not valid.exists():
        print("[PASS] build_guard_accepts_valid_marker")
    else:
        print(f"[FAIL] build_guard_accepts_valid_marker (rc={r4.returncode}, exists={valid.exists()}, stderr={r4.stderr.strip()!r})")
        failures += 1

    shutil.rmtree(guard_dir, ignore_errors=True)
    return total, failures


def run_pkg_discovery_checks(
    cevc_path: Path,
    cc_path: str | None,
    out_dir: Path,
    exe_ext: str,
) -> tuple[int, int]:
    """Verify Step B1 downward recursive package discovery and (author?, name) isolation."""
    total = 0
    failures = 0
    disc_root = out_dir / "pkg_discovery_b1"
    if disc_root.exists():
        shutil.rmtree(disc_root)
    disc_root.mkdir(parents=True, exist_ok=True)

    try:
        # Build fixture tree rooted at disc_root/proj
        proj = disc_root / "proj"
        (proj / "lib" / "host").mkdir(parents=True, exist_ok=True)
        (proj / "lib" / "host" / "nested" / "util").mkdir(parents=True, exist_ok=True)
        (proj / "vendor" / "alice_json").mkdir(parents=True, exist_ok=True)
        (proj / "vendor" / "alice_cfg_v1").mkdir(parents=True, exist_ok=True)
        (proj / "vendor" / "alice_cfg_v2").mkdir(parents=True, exist_ok=True)
        (proj / "drafts" / "dup1").mkdir(parents=True, exist_ok=True)
        (proj / "drafts" / "dup2").mkdir(parents=True, exist_ok=True)
        (proj / "drafts" / "broken").mkdir(parents=True, exist_ok=True)
        (proj / "bad_std_author").mkdir(parents=True, exist_ok=True)
        (disc_root / "parent_only").mkdir(parents=True, exist_ok=True)

        (proj / "lib" / "host" / "cev.pkg").write_text('name = "host"\n', encoding="utf-8")
        (proj / "lib" / "host" / "host.cev").write_text(
            'const util = import "util";\npub sync fn val() i32 { return util.base() + 10; }\n',
            encoding="utf-8",
        )
        (proj / "lib" / "host" / "nested" / "util" / "cev.pkg").write_text('name = "util"\n', encoding="utf-8")
        (proj / "lib" / "host" / "nested" / "util" / "util.cev").write_text(
            "pub sync fn base() i32 { return 30; }\n",
            encoding="utf-8",
        )
        (proj / "vendor" / "alice_json" / "cev.pkg").write_text(
            'name = "json"\nauthor = "alice"\nversion = "1.2.3"\n',
            encoding="utf-8",
        )
        (proj / "vendor" / "alice_json" / "json.cev").write_text(
            "pub sync fn tag() i32 { return 2; }\n",
            encoding="utf-8",
        )
        (proj / "vendor" / "alice_cfg_v1" / "cev.pkg").write_text(
            'name = "cfg"\nauthor = "alice"\nversion = "1.0.0"\n',
            encoding="utf-8",
        )
        (proj / "vendor" / "alice_cfg_v1" / "cfg.cev").write_text(
            "pub sync fn v() i32 { return 1; }\n",
            encoding="utf-8",
        )
        (proj / "vendor" / "alice_cfg_v2" / "cev.pkg").write_text(
            'name = "cfg"\nauthor = "alice"\nversion = "2.0.0"\n',
            encoding="utf-8",
        )
        (proj / "vendor" / "alice_cfg_v2" / "cfg.cev").write_text(
            "pub sync fn v() i32 { return 2; }\n",
            encoding="utf-8",
        )
        (proj / "drafts" / "dup1" / "cev.pkg").write_text('name = "unused_dup"\n', encoding="utf-8")
        (proj / "drafts" / "dup1" / "a.cev").write_text("pub sync fn x() i32 { return 1; }\n", encoding="utf-8")
        (proj / "drafts" / "dup2" / "cev.pkg").write_text('name = "unused_dup"\n', encoding="utf-8")
        (proj / "drafts" / "dup2" / "b.cev").write_text("pub sync fn x() i32 { return 2; }\n", encoding="utf-8")
        (proj / "drafts" / "broken" / "cev.pkg").write_text("not a valid manifest\n", encoding="utf-8")
        (proj / "bad_std_author" / "cev.pkg").write_text('name = "foo"\nauthor = "std"\n', encoding="utf-8")
        (proj / "bad_std_author" / "foo.cev").write_text("pub sync fn f() i32 { return 0; }\n", encoding="utf-8")
        (disc_root / "parent_only" / "cev.pkg").write_text('name = "parent_only"\n', encoding="utf-8")
        (disc_root / "parent_only" / "p.cev").write_text("pub sync fn p() i32 { return 9; }\n", encoding="utf-8")

        # 1. Downward bare + nested + sibling + scoped author/name; unimported dup & broken manifest ignored
        total += 1
        src_ok = proj / "main_ok.cev"
        src_ok.write_text(
            'const host = import "host";\n'
            'const js = import "alice/json";\n'
            'fn main() i32 {\n'
            '    if (host.val() + js.tag() != 42) { return 1; }\n'
            '    @println("pkg_discovery_ok");\n'
            '    return 0;\n'
            '}\n',
            encoding="utf-8",
        )
        exe_ok = disc_root / f"pkg_disc_ok{exe_ext}"
        cmd = [str(cevc_path), str(src_ok), "-o", str(exe_ok)]
        if cc_path:
            cmd += ["--cc", cc_path]
        b1 = run_cmd(cmd)
        r1 = run_cmd([str(exe_ok)]) if b1.returncode == 0 and exe_ok.is_file() else None
        if b1.returncode == 0 and r1 is not None and r1.returncode == 0 and r1.stdout == "pkg_discovery_ok\n":
            print("[PASS] pkg_discovery_downward_bare_and_scoped")
        else:
            print(
                f"[FAIL] pkg_discovery_downward_bare_and_scoped "
                f"(build_rc={b1.returncode}, build_err={b1.stderr.strip()!r}, "
                f"run_rc={r1.returncode if r1 else None}, run_out={r1.stdout if r1 else None!r})"
            )
            failures += 1

        # 2. Strict isolation: bare "json" must NOT match author="alice", name="json" (and hints alice/json)
        total += 1
        src_iso = proj / "main_iso.cev"
        src_iso.write_text('const j = import "json";\nfn main() i32 { return j.tag(); }\n', encoding="utf-8")
        r_iso = run_cmd([str(cevc_path), "--emit-ll", str(src_iso)])
        if r_iso.returncode != 0 and "package 'json' not found" in r_iso.stderr and 'alice/json' in r_iso.stderr:
            print("[PASS] pkg_discovery_bare_vs_scoped_isolated")
        else:
            print(f"[FAIL] pkg_discovery_bare_vs_scoped_isolated (rc={r_iso.returncode}, stderr={r_iso.stderr.strip()!r})")
            failures += 1

        # 3. Closure duplicate bare package eager error listing conflicting paths
        total += 1
        src_dup = proj / "main_dup.cev"
        src_dup.write_text('const d = import "unused_dup";\nfn main() i32 { return d.x(); }\n', encoding="utf-8")
        r_dup = run_cmd([str(cevc_path), "--emit-ll", str(src_dup)])
        if (
            r_dup.returncode != 0
            and "ambiguous package 'unused_dup': found 2 definitions" in r_dup.stderr
            and "dup1" in r_dup.stderr
            and "dup2" in r_dup.stderr
        ):
            print("[PASS] pkg_discovery_duplicate_bare_eager_error")
        else:
            print(f"[FAIL] pkg_discovery_duplicate_bare_eager_error (rc={r_dup.returncode}, stderr={r_dup.stderr.strip()!r})")
            failures += 1

        # 4. Same (author, name) with two versions (1.0.0 vs 2.0.0) eager error (never silently picks highest)
        total += 1
        src_ver = proj / "main_ver.cev"
        src_ver.write_text('const c = import "alice/cfg";\nfn main() i32 { return c.v(); }\n', encoding="utf-8")
        r_ver = run_cmd([str(cevc_path), "--emit-ll", str(src_ver)])
        if (
            r_ver.returncode != 0
            and "ambiguous package 'alice/cfg': found 2 definitions" in r_ver.stderr
            and "1.0.0" in r_ver.stderr
            and "2.0.0" in r_ver.stderr
        ):
            print("[PASS] pkg_discovery_multi_version_conflict_no_guess")
        else:
            print(f"[FAIL] pkg_discovery_multi_version_conflict_no_guess (rc={r_ver.returncode}, stderr={r_ver.stderr.strip()!r})")
            failures += 1

        # 5. Never searches upward into parent directory
        total += 1
        src_up = proj / "main_up.cev"
        src_up.write_text('const p = import "parent_only";\nfn main() i32 { return p.p(); }\n', encoding="utf-8")
        r_up = run_cmd([str(cevc_path), "--emit-ll", str(src_up)])
        if r_up.returncode != 0 and "package 'parent_only' not found" in r_up.stderr:
            print("[PASS] pkg_discovery_never_searches_upward")
        else:
            print(f"[FAIL] pkg_discovery_never_searches_upward (rc={r_up.returncode}, stderr={r_up.stderr.strip()!r})")
            failures += 1

        # 6. Reserved author = "std" rejected in cev.pkg
        total += 1
        src_std = proj / "main_std_author.cev"
        src_std.write_text('const f = import "./bad_std_author";\nfn main() i32 { return f.f(); }\n', encoding="utf-8")
        r_std = run_cmd([str(cevc_path), "--emit-ll", str(src_std)])
        if r_std.returncode != 0 and "author 'std' is reserved" in r_std.stderr:
            print("[PASS] pkg_discovery_reserved_std_author_rejected")
        else:
            print(f"[FAIL] pkg_discovery_reserved_std_author_rejected (rc={r_std.returncode}, stderr={r_std.stderr.strip()!r})")
            failures += 1

        # 7. Invalid multi-segment specifier rejected cleanly
        total += 1
        src_inv = proj / "main_inv.cev"
        src_inv.write_text('const x = import "a/b/c";\nfn main() i32 { return 0; }\n', encoding="utf-8")
        r_inv = run_cmd([str(cevc_path), "--emit-ll", str(src_inv)])
        if r_inv.returncode != 0 and "invalid import specifier 'a/b/c'" in r_inv.stderr:
            print("[PASS] pkg_discovery_invalid_specifier_rejected")
        else:
            print(f"[FAIL] pkg_discovery_invalid_specifier_rejected (rc={r_inv.returncode}, stderr={r_inv.stderr.strip()!r})")
            failures += 1
    finally:
        shutil.rmtree(disc_root, ignore_errors=True)

    return total, failures


def run_diag_flood_checks(cevc_path: Path, out_dir: Path) -> tuple[int, int]:
    """Verify diagnostic snippet truncation and error cap on huge single-line malformed inputs."""
    total = 0
    failures = 0
    flood_src = out_dir / "diag_flood_100k.cev"
    try:
        # 100 KB single line of malformed tokens -> previously emitted >10 MB stderr and hung.
        flood_src.write_text("fn main() i32 { " + ("@bad + ; " * 11000) + "}\n", encoding="utf-8")
        total += 1
        r = run_cmd([str(cevc_path), "--dump-ast", str(flood_src)], timeout_sec=5.0)
        stderr_bytes = len(r.stderr.encode("utf-8", errors="replace"))
        if (
            not r.timed_out
            and r.returncode == 1
            and stderr_bytes < 40000
            and "..." in r.stderr
            and "additional diagnostic(s) omitted" in r.stderr
        ):
            print(f"[PASS] diag_flood_bounded_single_line ({stderr_bytes}B in {r.elapsed_s * 1000.0:.1f}ms)")
        else:
            print(
                f"[FAIL] diag_flood_bounded_single_line "
                f"(timed_out={r.timed_out}, rc={r.returncode}, bytes={stderr_bytes}, "
                f"tail={r.stderr[-300:]!r})"
            )
            failures += 1
    finally:
        flood_src.unlink(missing_ok=True)
    return total, failures


if __name__ == "__main__":
    raise SystemExit(main())
