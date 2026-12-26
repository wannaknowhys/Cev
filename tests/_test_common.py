#!/usr/bin/env python3
"""Shared subprocess, exit-code classification, Clang detection, and JSON reporting helpers."""
from __future__ import annotations

import json
import os
import re
import shlex
import shutil
import signal
import subprocess
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Any

DEFAULT_TIMEOUT_SEC = 30.0

_SANITIZER_MARKERS = (
    "ERROR: AddressSanitizer:",
    "ERROR: LeakSanitizer:",
    "ERROR: ThreadSanitizer:",
    "SUMMARY: AddressSanitizer:",
    "SUMMARY: UndefinedBehaviorSanitizer:",
    ": runtime error:",
)


@dataclass
class CmdResult:
    returncode: int
    stdout: str
    stderr: str
    timed_out: bool = False
    elapsed_s: float = 0.0


def kill_process_tree(proc: subprocess.Popen[Any]) -> None:
    try:
        if os.name == "nt":
            subprocess.run(
                ["taskkill", "/F", "/T", "/PID", str(proc.pid)],
                stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                timeout=5.0,
            )
        else:
            os.killpg(proc.pid, signal.SIGKILL)
    except Exception:
        try:
            proc.kill()
        except Exception:
            pass


def run_cmd(
    cmd: list[str],
    timeout_sec: float | None = DEFAULT_TIMEOUT_SEC,
    env: dict[str, str] | None = None,
    cwd: Path | str | None = None,
) -> CmdResult:
    t0 = time.monotonic()
    popen_kwargs: dict[str, Any] = {
        "stdout": subprocess.PIPE,
        "stderr": subprocess.PIPE,
    }
    if env is not None:
        popen_kwargs["env"] = env
    if cwd is not None:
        popen_kwargs["cwd"] = str(cwd)
    if os.name == "nt":
        popen_kwargs["creationflags"] = subprocess.CREATE_NEW_PROCESS_GROUP
    else:
        popen_kwargs["start_new_session"] = True
    try:
        proc = subprocess.Popen(cmd, **popen_kwargs)
    except OSError as exc:
        return CmdResult(
            127,
            "",
            f"failed to launch {cmd[0]!r}: {exc}",
            False,
            time.monotonic() - t0,
        )
    try:
        out_b, err_b = proc.communicate(timeout=timeout_sec)
        return CmdResult(
            proc.returncode if proc.returncode is not None else 1,
            out_b.decode("utf-8", errors="replace").replace("\r\n", "\n"),
            err_b.decode("utf-8", errors="replace").replace("\r\n", "\n"),
            False,
            time.monotonic() - t0,
        )
    except subprocess.TimeoutExpired:
        kill_process_tree(proc)
        try:
            out_b, err_b = proc.communicate(timeout=5.0)
        except Exception:
            out_b, err_b = b"", b""
        err_text = err_b.decode("utf-8", errors="replace").replace("\r\n", "\n")
        note = f"timed out after {timeout_sec:.1f}s" if timeout_sec is not None else "timed out"
        err_text = f"{err_text.rstrip()}\n{note}" if err_text.strip() else note
        return CmdResult(
            124,
            out_b.decode("utf-8", errors="replace").replace("\r\n", "\n"),
            err_text,
            True,
            time.monotonic() - t0,
        )


def has_sanitizer_error(stderr: str) -> bool:
    return any(marker in stderr for marker in _SANITIZER_MARKERS)


def is_crash_rc(returncode: int, stderr: str = "") -> bool:
    """Return True if process exit indicates a signal, abort, NTSTATUS fault, or sanitizer error."""
    if has_sanitizer_error(stderr):
        return True
    if returncode < 0:
        return True
    if os.name == "nt":
        # Windows NTSTATUS exception codes (0xC0000005, 0xC0000409, ...) or UCRT abort() (3).
        if returncode >= 0x80000000 or returncode == 3:
            return True
    else:
        # POSIX shell signal encoding (128 + signo) or high unexpected fatal code.
        if returncode >= 128:
            return True
    return False


def is_expected_diag_exit(
    res: CmdResult,
    allowed_rcs: tuple[int, ...] = (1,),
) -> tuple[bool, str]:
    """Check that a negative compiler invocation exited cleanly with an allowed diagnostic code."""
    if res.timed_out:
        return False, "timeout"
    if is_crash_rc(res.returncode, res.stderr):
        return False, "crash"
    if res.returncode == 0:
        return False, "unexpected_ok"
    if res.returncode not in allowed_rcs:
        return False, f"unexpected_rc({res.returncode})"
    return True, "ok"


def _is_llvm_ir_cc(cc_spec: str) -> bool:
    try:
        tokens = [t.strip('"').strip("'") for t in shlex.split(cc_spec, posix=(os.name != "nt"))]
    except ValueError:
        tokens = cc_spec.strip().split()
    while tokens and Path(tokens[0]).stem.lower() in ("ccache", "sccache", "distcc"):
        tokens = tokens[1:]
    if not tokens:
        return False
    stem = Path(tokens[0]).stem.lower()
    if stem == "clang" or re.fullmatch(r"clang-\d+", stem):
        return True
    if stem == "zig" and len(tokens) >= 2 and tokens[1] == "cc":
        return True
    return False


def find_highest_versioned_tool(prefix: str) -> str | None:
    pattern = re.compile(rf"^{re.escape(prefix)}-(\d+)(\.exe)?$", re.IGNORECASE)
    best_ver = -1
    best_path: str | None = None
    seen_dirs: set[str] = set()
    for raw_dir in os.environ.get("PATH", "").split(os.pathsep):
        if not raw_dir or raw_dir in seen_dirs:
            continue
        seen_dirs.add(raw_dir)
        d = Path(raw_dir)
        if not d.is_dir():
            continue
        try:
            entries = list(d.iterdir())
        except OSError:
            continue
        for entry in entries:
            m = pattern.fullmatch(entry.name)
            if not m:
                continue
            if os.name == "nt" and not entry.name.lower().endswith(".exe"):
                continue
            if not entry.is_file() or not os.access(entry, os.X_OK):
                continue
            ver = int(m.group(1))
            if ver > best_ver:
                best_ver = ver
                best_path = str(entry)
    return best_path


def detect_clang(explicit_cc: str | None = None) -> str | None:
    if explicit_cc:
        return explicit_cc
    env_cc = os.environ.get("CC")
    if env_cc and _is_llvm_ir_cc(env_cc):
        return env_cc
    found_clang = shutil.which("clang")
    if found_clang:
        return found_clang
    ver_clang = find_highest_versioned_tool("clang")
    if ver_clang:
        return ver_clang
    candidates = (
        [
            Path(r"C:\Program Files\LLVM\bin\clang.exe"),
            Path(r"C:\LLVM\bin\clang.exe"),
        ]
        if os.name == "nt"
        else [
            Path("/usr/bin/clang"),
            Path("/usr/local/bin/clang"),
            Path("/opt/homebrew/opt/llvm/bin/clang"),
        ]
    )
    for cand in candidates:
        if cand.is_file():
            return str(cand)
    return None


def write_json_report(path: Path | None, payload: dict[str, Any]) -> None:
    if path is None:
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(payload, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
