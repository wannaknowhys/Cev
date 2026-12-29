#!/usr/bin/env python3
"""Unified local and CI verification runner for Cev.

Reads machine-local compiler, timeout, and remote target configuration from
`tools/ci-local/ci.json` (gitignored; see `tools/ci.example.json` for schema),
or from `--config <path>`. Missing config or unknown schema keys fail loudly.

Pipeline per machine:
  0. Acquire single-instance concurrency lock (`temp/ci.lock`) and preflight
     all required compiler/SSH executables before starting any work.
  1. Build `cevc` with every compiler in `compilers[]` (strict warnings / -Werror).
  2. Stage 1 differential check (when >= 2 compilers):
     - Emit LLVM IR across positive corpus (e2e lang/compiler/pkg, examples, std)
       x opt_modes and verify byte-for-byte identical `.ll` output against the
       explicitly marked `"baseline": true` compiler.
     - Verify identical exit codes and diagnostics on syntax pass/fail and sema fail.
  3. Stage 2 full runtime verification (once per platform, on compilers with
     `"run_e2e": true`): run syntax, sema, runtime, and e2e test suites.

All subprocesses run with raw-bytes UTF-8 decoding (errors="replace") and
configured timeouts that terminate the entire process tree on expiry.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import ctypes
import difflib
import io
import json
import os
import platform
import shlex
import shutil
import signal
import subprocess
import sys
import tarfile
import tempfile
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any


ROOT_DIR = Path(__file__).resolve().parent.parent
DEFAULT_CONFIG = ROOT_DIR / "tools" / "ci-local" / "ci.json"
EXAMPLE_CONFIG = ROOT_DIR / "tools" / "ci.example.json"
LOCK_FILE = ROOT_DIR / "temp" / "ci.lock"

ALLOWED_TOP_KEYS = {"opt_modes", "compilers", "llvm_backends", "targets", "timeouts"}
ALLOWED_COMPILER_KEYS = {"name", "driver", "generator", "cc", "flags", "baseline", "run_e2e"}
ALLOWED_LLVM_BACKEND_KEYS = {"name", "cc"}
ALLOWED_TARGET_KEYS = {"name", "ssh", "remote_dir", "python"}
ALLOWED_TIMEOUT_KEYS = {"build_s", "stage1_s", "suite_s", "remote_s"}
ALLOWED_DRIVERS = {"cmake", "direct"}
ALLOWED_OPT_MODES = {"Debug", "ReleaseSafe", "ReleaseFast", "ReleaseSmall"}
DEFAULT_TIMEOUTS = {
    "build_s": 600,
    "stage1_s": 60,
    "suite_s": 1800,
    "remote_s": 1800,
}

SYNC_CLEAN_DIRS = ["compiler", "examples", "runtime", "std", "tests"]
SYNC_PATHS = [
    "CMakeLists.txt",
    "README.md",
    "build.bat",
    "build.sh",
    "compiler",
    "examples",
    "runtime",
    "std",
    "tests",
    "tools/ci.py",
    "tools/ci.example.json",
]


@dataclass
class CmdResult:
    returncode: int
    stdout: str
    stderr: str
    timed_out: bool = False


@dataclass
class BuildResult:
    name: str
    bin_path: Path | None
    ok: bool
    elapsed_s: float
    error: str = ""
    timed_out: bool = False


@dataclass
class DiffFailure:
    label: str
    ref_compiler: str
    other_compiler: str
    detail: str


@dataclass
class Stage1Summary:
    ir_comparisons: int = 0
    neg_comparisons: int = 0
    failures: list[DiffFailure] = field(default_factory=list)
    elapsed_s: float = 0.0


@dataclass
class SuiteResult:
    name: str
    ok: bool
    summary_line: str
    elapsed_s: float
    output: str = ""
    timed_out: bool = False
    skipped_line: str = ""


def is_windows() -> bool:
    return os.name == "nt"


def exe_suffix() -> str:
    return ".exe" if is_windows() else ""


def configure_stdio_utf8() -> None:
    for stream in (sys.stdout, sys.stderr):
        reconf = getattr(stream, "reconfigure", None)
        if callable(reconf):
            try:
                reconf(encoding="utf-8", errors="replace")
            except Exception:
                pass


def kill_process_tree(proc: subprocess.Popen[bytes]) -> None:
    """Terminate proc and all of its descendants across Windows and POSIX."""
    if proc.poll() is not None:
        return
    if is_windows():
        try:
            subprocess.run(
                ["taskkill", "/PID", str(proc.pid), "/T", "/F"],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                timeout=15,
            )
        except Exception:
            try:
                proc.kill()
            except Exception:
                pass
    else:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        except Exception:
            try:
                proc.kill()
            except Exception:
                pass
    try:
        proc.wait(timeout=10)
    except Exception:
        pass


def run_cmd(
    cmd: list[str],
    *,
    cwd: Path | None = None,
    timeout_s: float | None = None,
    input_bytes: bytes | None = None,
) -> CmdResult:
    """Run a command with raw-bytes UTF-8 decoding, OSError handling, and process-tree timeout."""
    popen_kwargs: dict[str, Any] = {
        "cwd": cwd,
        "stdin": subprocess.PIPE if input_bytes is not None else subprocess.DEVNULL,
        "stdout": subprocess.PIPE,
        "stderr": subprocess.PIPE,
    }
    if is_windows():
        popen_kwargs["creationflags"] = getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0)
    else:
        popen_kwargs["start_new_session"] = True

    try:
        proc = subprocess.Popen(cmd, **popen_kwargs)
    except OSError as exc:
        exe = cmd[0] if cmd else "<empty>"
        return CmdResult(
            returncode=127,
            stdout="",
            stderr=f"executable not found or failed to launch: '{exe}' ({exc})",
            timed_out=False,
        )

    try:
        out_b, err_b = proc.communicate(input=input_bytes, timeout=timeout_s)
        return CmdResult(
            returncode=proc.returncode,
            stdout=(out_b or b"").decode("utf-8", errors="replace"),
            stderr=(err_b or b"").decode("utf-8", errors="replace"),
            timed_out=False,
        )
    except subprocess.TimeoutExpired as exc:
        kill_process_tree(proc)
        partial_out = (exc.stdout or b"").decode("utf-8", errors="replace") if isinstance(exc.stdout, bytes) else ""
        partial_err = (exc.stderr or b"").decode("utf-8", errors="replace") if isinstance(exc.stderr, bytes) else ""
        cmd_preview = " ".join(cmd[:6]) + (" ..." if len(cmd) > 6 else "")
        msg = f"[TIMEOUT] exceeded {timeout_s}s limit: {cmd_preview}"
        if partial_err.strip():
            msg += "\n" + partial_err.strip()
        return CmdResult(
            returncode=124,
            stdout=partial_out,
            stderr=msg,
            timed_out=True,
        )


def is_pid_alive(pid: int) -> bool:
    if pid <= 0:
        return False
    if is_windows():
        PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
        STILL_ACTIVE = 259
        kernel32 = ctypes.windll.kernel32
        handle = kernel32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, int(pid))
        if not handle:
            return False
        try:
            exit_code = ctypes.c_ulong(0)
            if not kernel32.GetExitCodeProcess(handle, ctypes.byref(exit_code)):
                return False
            return exit_code.value == STILL_ACTIVE
        finally:
            kernel32.CloseHandle(handle)
    else:
        try:
            os.kill(pid, 0)
            return True
        except ProcessLookupError:
            return False
        except PermissionError:
            return True


class InstanceLock:
    """Atomic O_EXCL local lock file with stale-PID takeover."""

    def __init__(self, lock_path: Path) -> None:
        self.lock_path = lock_path
        self.acquired = False

    def acquire(self) -> None:
        self.lock_path.parent.mkdir(parents=True, exist_ok=True)
        payload = json.dumps({"pid": os.getpid(), "started_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())}) + "\n"
        for _ in range(3):
            try:
                fd = os.open(str(self.lock_path), os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o644)
                try:
                    os.write(fd, payload.encode("utf-8"))
                finally:
                    os.close(fd)
                self.acquired = True
                return
            except FileExistsError:
                holder_pid = self._read_pid()
                if holder_pid is not None and is_pid_alive(holder_pid):
                    raise SystemExit(
                        f"error: another ci.py instance is already running (pid={holder_pid}, lock={self.lock_path})"
                    )
                print(
                    f"[LOCK] taking over stale lock {self.lock_path} (dead pid={holder_pid})",
                    file=sys.stderr,
                )
                try:
                    self.lock_path.unlink()
                except FileNotFoundError:
                    pass
                except OSError as exc:
                    raise SystemExit(f"error: failed to remove stale lock {self.lock_path}: {exc}") from exc
        raise SystemExit(f"error: could not acquire lock {self.lock_path} after retries")

    def _read_pid(self) -> int | None:
        try:
            raw = self.lock_path.read_text(encoding="utf-8", errors="replace").strip()
            if not raw:
                return None
            data = json.loads(raw)
            pid = data.get("pid")
            return int(pid) if isinstance(pid, int) else None
        except Exception:
            return None

    def release(self) -> None:
        if not self.acquired:
            return
        self.acquired = False
        try:
            if self._read_pid() == os.getpid():
                self.lock_path.unlink(missing_ok=True)
        except Exception:
            pass


def validate_config(data: Any, path: Path) -> dict[str, Any]:
    if not isinstance(data, dict):
        raise SystemExit(f"error: {path}: top-level JSON value must be an object")

    unknown_top = set(data.keys()) - ALLOWED_TOP_KEYS
    if unknown_top:
        raise SystemExit(f"error: {path}: unknown top-level key(s): {sorted(unknown_top)}")

    opt_modes = data.get("opt_modes")
    if not isinstance(opt_modes, list) or not opt_modes or not all(isinstance(m, str) and m for m in opt_modes):
        raise SystemExit(f"error: {path}: 'opt_modes' must be a non-empty list of strings")
    unknown_modes = [m for m in opt_modes if m not in ALLOWED_OPT_MODES]
    if unknown_modes:
        raise SystemExit(f"error: {path}: unknown opt_modes {unknown_modes}; allowed: {sorted(ALLOWED_OPT_MODES)}")
    if len(set(opt_modes)) != len(opt_modes):
        raise SystemExit(f"error: {path}: duplicate entries in 'opt_modes': {opt_modes}")

    timeouts = dict(DEFAULT_TIMEOUTS)
    if "timeouts" in data:
        raw_t = data["timeouts"]
        if not isinstance(raw_t, dict):
            raise SystemExit(f"error: {path}: 'timeouts' must be an object")
        unknown_to = set(raw_t.keys()) - ALLOWED_TIMEOUT_KEYS
        if unknown_to:
            raise SystemExit(f"error: {path}: 'timeouts' unknown key(s): {sorted(unknown_to)}")
        for k, v in raw_t.items():
            if isinstance(v, bool) or not isinstance(v, (int, float)) or v <= 0:
                raise SystemExit(f"error: {path}: timeouts.{k} must be a positive number (got {v!r})")
            timeouts[k] = float(v)
    data["timeouts"] = timeouts

    compilers = data.get("compilers")
    if not isinstance(compilers, list) or not compilers:
        raise SystemExit(f"error: {path}: 'compilers' must be a non-empty list")

    seen_names: set[str] = set()
    baseline_count = 0
    e2e_count = 0
    for idx, comp in enumerate(compilers):
        if not isinstance(comp, dict):
            raise SystemExit(f"error: {path}: compilers[{idx}] must be an object")
        unknown_c = set(comp.keys()) - ALLOWED_COMPILER_KEYS
        if unknown_c:
            raise SystemExit(f"error: {path}: compilers[{idx}] unknown key(s): {sorted(unknown_c)}")

        name = comp.get("name")
        if not isinstance(name, str) or not name.strip():
            raise SystemExit(f"error: {path}: compilers[{idx}].name must be a non-empty string")
        if name in seen_names:
            raise SystemExit(f"error: {path}: duplicate compiler name '{name}'")
        seen_names.add(name)

        driver = comp.get("driver")
        if driver not in ALLOWED_DRIVERS:
            raise SystemExit(f"error: {path}: compilers[{idx}].driver must be one of {sorted(ALLOWED_DRIVERS)}")

        if "generator" in comp and not isinstance(comp["generator"], str):
            raise SystemExit(f"error: {path}: compilers[{idx}].generator must be a string")
        if "cc" in comp and not isinstance(comp["cc"], str):
            raise SystemExit(f"error: {path}: compilers[{idx}].cc must be a string")
        if driver == "direct" and not comp.get("cc"):
            raise SystemExit(f"error: {path}: compilers[{idx}] ('{name}') with driver='direct' requires non-empty 'cc'")

        flags = comp.get("flags", [])
        if not isinstance(flags, list) or not all(isinstance(f, str) for f in flags):
            raise SystemExit(f"error: {path}: compilers[{idx}].flags must be a list of strings")

        if "baseline" not in comp or not isinstance(comp["baseline"], bool):
            raise SystemExit(f"error: {path}: compilers[{idx}] ('{name}') must explicitly set boolean 'baseline'")
        if comp["baseline"]:
            baseline_count += 1

        if "run_e2e" not in comp or not isinstance(comp["run_e2e"], bool):
            raise SystemExit(f"error: {path}: compilers[{idx}] ('{name}') must explicitly set boolean 'run_e2e'")
        if comp["run_e2e"]:
            e2e_count += 1

    if baseline_count != 1:
        raise SystemExit(f"error: {path}: exactly 1 compiler must have 'baseline': true (found {baseline_count})")
    if e2e_count < 1:
        raise SystemExit(f"error: {path}: at least 1 compiler must have 'run_e2e': true")

    llvm_backends = data.get("llvm_backends", [])
    if not isinstance(llvm_backends, list):
        raise SystemExit(f"error: {path}: 'llvm_backends' must be a list")
    seen_backends: set[str] = set()
    for idx, be in enumerate(llvm_backends):
        if not isinstance(be, dict):
            raise SystemExit(f"error: {path}: llvm_backends[{idx}] must be an object")
        unknown_b = set(be.keys()) - ALLOWED_LLVM_BACKEND_KEYS
        if unknown_b:
            raise SystemExit(f"error: {path}: llvm_backends[{idx}] unknown key(s): {sorted(unknown_b)}")
        for req in ("name", "cc"):
            if not isinstance(be.get(req), str) or not be[req].strip():
                raise SystemExit(f"error: {path}: llvm_backends[{idx}].{req} must be a non-empty string")
        if be["name"] in seen_backends:
            raise SystemExit(f"error: {path}: duplicate llvm_backend name '{be['name']}'")
        seen_backends.add(be["name"])
    data["llvm_backends"] = llvm_backends

    targets = data.get("targets", [])
    if not isinstance(targets, list):
        raise SystemExit(f"error: {path}: 'targets' must be a list")

    seen_targets: set[str] = set()
    for idx, tgt in enumerate(targets):
        if not isinstance(tgt, dict):
            raise SystemExit(f"error: {path}: targets[{idx}] must be an object")
        unknown_t = set(tgt.keys()) - ALLOWED_TARGET_KEYS
        if unknown_t:
            raise SystemExit(f"error: {path}: targets[{idx}] unknown key(s): {sorted(unknown_t)}")
        for req in ("name", "ssh", "remote_dir"):
            if not isinstance(tgt.get(req), str) or not tgt[req].strip():
                raise SystemExit(f"error: {path}: targets[{idx}].{req} must be a non-empty string")
        rdir = tgt["remote_dir"]
        if (
            any(c in rdir for c in " \t\n;'\"`$|&<>")
            or not rdir.startswith("/")
            or rdir.rstrip("/") == ""
            or ".." in rdir.split("/")
        ):
            raise SystemExit(
                f"error: {path}: targets[{idx}].remote_dir must be a safe absolute path without '..': {rdir!r}"
            )
        if "python" in tgt and (not isinstance(tgt["python"], str) or not tgt["python"].strip()):
            raise SystemExit(f"error: {path}: targets[{idx}].python must be a non-empty string")
        if tgt["name"] in seen_targets:
            raise SystemExit(f"error: {path}: duplicate target name '{tgt['name']}'")
        seen_targets.add(tgt["name"])

    return data


def load_config(config_path: Path | None) -> tuple[dict[str, Any], str]:
    path = config_path if config_path is not None else DEFAULT_CONFIG
    if not path.exists():
        raise SystemExit(
            f"error: CI config not found: {path}\n"
            f"Copy {EXAMPLE_CONFIG.relative_to(ROOT_DIR)} to {DEFAULT_CONFIG.relative_to(ROOT_DIR)} "
            f"(or pass --config <path>) and configure this machine's compilers explicitly."
        )
    try:
        raw = json.loads(path.read_text(encoding="utf-8"))
    except json.JSONDecodeError as exc:
        raise SystemExit(f"error: invalid JSON in {path}: {exc}") from exc
    return validate_config(raw, path), str(path)


def preflight_executables(
    compilers: list[dict[str, Any]],
    targets: list[dict[str, Any]],
    llvm_backends: list[dict[str, Any]] | None = None,
) -> list[str]:
    """Check all required executables up front before building anything."""
    missing: list[str] = []
    seen: set[str] = set()

    def check_exe(exe: str, context: str) -> None:
        if not exe:
            return
        key = f"{exe}|{context}"
        if key in seen:
            return
        seen.add(key)
        if shutil.which(exe) is None and not Path(exe).is_file():
            missing.append(f"'{exe}' (required by {context})")

    for spec in compilers:
        name = spec["name"]
        if spec["driver"] == "cmake":
            check_exe("cmake", f"compiler '{name}' [cmake]")
            if spec.get("cc"):
                check_exe(spec["cc"], f"compiler '{name}' [cc]")
        else:
            check_exe(spec["cc"], f"compiler '{name}' [direct]")

    for be in (llvm_backends or []):
        check_exe(be["cc"], f"llvm_backend '{be['name']}'")

    if targets:
        check_exe("ssh", "remote targets[]")

    return missing


def compiler_sources() -> list[str]:
    core = sorted((ROOT_DIR / "compiler" / "core").glob("*.c"))
    cli = sorted((ROOT_DIR / "compiler" / "cli").glob("*.c"))
    return [str(p) for p in core + cli]


def build_compiler(spec: dict[str, Any], work_dir: Path, timeout_s: float) -> BuildResult:
    name = spec["name"]
    driver = spec["driver"]
    cc = spec.get("cc", "")
    flags = list(spec.get("flags", []))
    t0 = time.monotonic()

    if driver == "cmake":
        bdir = work_dir / f"build-{name}"
        if bdir.exists():
            shutil.rmtree(bdir)
        cfg_cmd = ["cmake", "-S", str(ROOT_DIR), "-B", str(bdir)]
        gen = spec.get("generator", "")
        if gen:
            cfg_cmd += ["-G", gen]
        if cc:
            cfg_cmd += [f"-DCMAKE_C_COMPILER={cc}"]
        if flags:
            cfg_cmd += [f"-DCMAKE_C_FLAGS={' '.join(flags)}"]
        cfg_cmd += ["-DCMAKE_BUILD_TYPE=Release"]

        r = run_cmd(cfg_cmd, cwd=ROOT_DIR, timeout_s=timeout_s)
        if r.returncode != 0:
            return BuildResult(name, None, False, time.monotonic() - t0, (r.stdout + "\n" + r.stderr).strip(), r.timed_out)

        rem = max(1.0, timeout_s - (time.monotonic() - t0))
        bld_cmd = ["cmake", "--build", str(bdir), "--config", "Release"]
        r2 = run_cmd(bld_cmd, cwd=ROOT_DIR, timeout_s=rem)
        if r2.returncode != 0:
            return BuildResult(name, None, False, time.monotonic() - t0, (r2.stdout + "\n" + r2.stderr).strip(), r2.timed_out)

        candidates = [
            bdir / f"cevc{exe_suffix()}",
            bdir / "Release" / f"cevc{exe_suffix()}",
        ]
        found = next((c for c in candidates if c.exists()), None)
        if found is None:
            return BuildResult(
                name, None, False, time.monotonic() - t0,
                f"cevc binary not found in {candidates}",
            )
        return BuildResult(name, found, True, time.monotonic() - t0)

    if driver == "direct":
        out_bin = work_dir / f"cevc_{name}{exe_suffix()}"
        win_link_flags = ["-Wl,/stack:8388608"] if is_windows() else []
        cmd = [
            cc,
            *flags,
            f"-I{ROOT_DIR / 'compiler' / 'include'}",
            f"-I{ROOT_DIR / 'compiler' / 'core'}",
            f"-I{ROOT_DIR / 'compiler' / 'cli'}",
            *compiler_sources(),
            *win_link_flags,
            "-o", str(out_bin),
        ]
        r = run_cmd(cmd, cwd=ROOT_DIR, timeout_s=timeout_s)
        if r.returncode != 0:
            return BuildResult(name, None, False, time.monotonic() - t0, (r.stdout + "\n" + r.stderr).strip(), r.timed_out)
        return BuildResult(name, out_bin, True, time.monotonic() - t0)

    return BuildResult(name, None, False, 0.0, f"unknown build driver: {driver}")


NEG_PKG_DIRS = {
    "empty_pkg",
    "plat_macos_conflict",
    "std_user",
    "std_root",
}


def is_crash_rc(returncode: int) -> bool:
    if returncode < 0:
        return True
    if is_windows():
        return returncode >= 0x80000000 or returncode == 3
    return returncode >= 128


def collect_ir_corpus() -> list[tuple[str, list[str], bool]]:
    """Return (target, extra_flags, expect_ok) tuples for Stage 1 IR differential checks."""
    items: list[tuple[str, list[str], bool]] = []

    for p in sorted((ROOT_DIR / "tests" / "e2e" / "lang").glob("*.cev")):
        items.append((p.relative_to(ROOT_DIR).as_posix(), [], True))

    for p in sorted((ROOT_DIR / "tests" / "e2e" / "compiler").glob("*.cev")):
        extra = ["--freestanding"] if "freestanding" in p.name else []
        items.append((p.relative_to(ROOT_DIR).as_posix(), extra, True))

    for p in sorted((ROOT_DIR / "tests" / "e2e" / "pkg").iterdir()):
        if p.is_dir():
            expect_ok = p.name not in NEG_PKG_DIRS
            items.append((p.relative_to(ROOT_DIR).as_posix(), [], expect_ok))

    for p in sorted((ROOT_DIR / "examples").glob("*.cev")):
        items.append((p.relative_to(ROOT_DIR).as_posix(), [], True))

    std_dir = ROOT_DIR / "std"
    if std_dir.exists():
        for pkg in sorted(std_dir.iterdir()):
            if pkg.is_dir() and (pkg / "cev.pkg").exists():
                items.append((pkg.relative_to(ROOT_DIR).as_posix(), [], True))

    return items


def collect_diag_corpus() -> list[tuple[str, list[str], bool]]:
    """Return (target, flags, expect_ok) tuples for Stage 1 AST/diagnostic differential checks."""
    items: list[tuple[str, list[str], bool]] = []
    for p in sorted((ROOT_DIR / "tests" / "syntax" / "pass").glob("*.cev")):
        items.append((p.relative_to(ROOT_DIR).as_posix(), ["--dump-ast"], True))
    for p in sorted((ROOT_DIR / "tests" / "syntax" / "fail").glob("*.cev")):
        items.append((p.relative_to(ROOT_DIR).as_posix(), ["--dump-ast"], False))
    sema_pass = ROOT_DIR / "tests" / "sema" / "pass"
    if sema_pass.is_dir():
        for p in sorted(sema_pass.glob("*.cev")):
            items.append((p.relative_to(ROOT_DIR).as_posix(), ["--emit-ll"], True))
    for p in sorted((ROOT_DIR / "tests" / "sema" / "fail").glob("*.cev")):
        items.append((p.relative_to(ROOT_DIR).as_posix(), ["--emit-ll"], False))
    return items


def norm_text(s: str) -> str:
    return s.replace("\r\n", "\n")


def run_ir_one(
    cevc_bin: Path, target: str, extra: list[str], opt_mode: str, out_dir: Path, tag: str, timeout_s: float
) -> tuple[int, bytes, str, bool]:
    ll_path = out_dir / f"{tag}.ll"
    cmd = [str(cevc_bin), "--emit-ll", *extra, "-O", opt_mode, target, "-o", str(ll_path)]
    r = run_cmd(cmd, cwd=ROOT_DIR, timeout_s=timeout_s)
    ll_bytes = ll_path.read_bytes() if (r.returncode == 0 and ll_path.exists()) else b""
    if ll_path.exists():
        ll_path.unlink()
    return r.returncode, ll_bytes, norm_text(r.stderr), r.timed_out


def run_diag_one(cevc_bin: Path, target: str, flags: list[str], timeout_s: float) -> tuple[int, str, str, bool]:
    cmd = [str(cevc_bin), *flags, target]
    r = run_cmd(cmd, cwd=ROOT_DIR, timeout_s=timeout_s)
    return r.returncode, norm_text(r.stdout), norm_text(r.stderr), r.timed_out


def _check_expected_rc(compiler_name: str, rc: int, expect_ok: bool) -> str | None:
    if is_crash_rc(rc):
        return f"{compiler_name} crashed (rc={rc})"
    if expect_ok and rc != 0:
        return f"{compiler_name} unexpectedly failed positive case (rc={rc})"
    if not expect_ok and rc != 1:
        return f"{compiler_name} returned unexpected rc={rc} on negative case (expected 1)"
    return None


def run_stage1_diff(
    ref: BuildResult, others: list[BuildResult], opt_modes: list[str], jobs: int, timeout_s: float
) -> Stage1Summary:
    t0 = time.monotonic()
    summary = Stage1Summary()
    if not others:
        summary.elapsed_s = time.monotonic() - t0
        return summary

    ir_corpus = collect_ir_corpus()
    diag_corpus = collect_diag_corpus()

    with tempfile.TemporaryDirectory(prefix="cev_ci_diff_") as tmp:
        tmp_path = Path(tmp)

        def check_ir_item(
            idx: int, target: str, extra: list[str], expect_ok: bool, mode: str
        ) -> tuple[int, list[DiffFailure]]:
            fails: list[DiffFailure] = []
            ref_rc, ref_ll, ref_err, ref_to = run_ir_one(ref.bin_path, target, extra, mode, tmp_path, f"r_{idx}", timeout_s)
            comps = 0
            for j, oth in enumerate(others):
                comps += 1
                oth_rc, oth_ll, oth_err, oth_to = run_ir_one(oth.bin_path, target, extra, mode, tmp_path, f"o_{idx}_{j}", timeout_s)
                if ref_to or oth_to:
                    fails.append(DiffFailure(
                        f"{target} [-O {mode}]", ref.name, oth.name,
                        ref_err if ref_to else oth_err,
                    ))
                    continue
                ref_bad = _check_expected_rc(ref.name, ref_rc, expect_ok)
                oth_bad = _check_expected_rc(oth.name, oth_rc, expect_ok)
                if ref_bad or oth_bad:
                    detail = "; ".join(x for x in (ref_bad, oth_bad) if x)
                    fails.append(DiffFailure(f"{target} [-O {mode}]", ref.name, oth.name, detail))
                elif ref_rc != oth_rc:
                    fails.append(DiffFailure(
                        f"{target} [-O {mode}]", ref.name, oth.name,
                        f"exit code mismatch: {ref.name}={ref_rc} vs {oth.name}={oth_rc}",
                    ))
                elif ref_rc == 0 and ref_ll != oth_ll:
                    diff_lines = list(difflib.unified_diff(
                        ref_ll.decode("utf-8", errors="replace").splitlines(),
                        oth_ll.decode("utf-8", errors="replace").splitlines(),
                        fromfile=ref.name, tofile=oth.name, n=2,
                    ))
                    snippet = "\n".join(diff_lines[:24])
                    fails.append(DiffFailure(
                        f"{target} [-O {mode}]", ref.name, oth.name,
                        f"IR byte mismatch ({len(ref_ll)}B vs {len(oth_ll)}B):\n{snippet}",
                    ))
                elif ref_rc != 0 and ref_err != oth_err:
                    fails.append(DiffFailure(
                        f"{target} [-O {mode}]", ref.name, oth.name,
                        f"stderr mismatch on rc={ref_rc}",
                    ))
            return comps, fails

        def check_diag_item(target: str, flags: list[str], expect_ok: bool) -> tuple[int, list[DiffFailure]]:
            fails: list[DiffFailure] = []
            ref_rc, ref_out, ref_err, ref_to = run_diag_one(ref.bin_path, target, flags, timeout_s)
            comps = 0
            for oth in others:
                comps += 1
                oth_rc, oth_out, oth_err, oth_to = run_diag_one(oth.bin_path, target, flags, timeout_s)
                if ref_to or oth_to:
                    fails.append(DiffFailure(
                        f"{target} ({' '.join(flags)})", ref.name, oth.name,
                        ref_err if ref_to else oth_err,
                    ))
                    continue
                ref_bad = _check_expected_rc(ref.name, ref_rc, expect_ok)
                oth_bad = _check_expected_rc(oth.name, oth_rc, expect_ok)
                if ref_bad or oth_bad:
                    detail = "; ".join(x for x in (ref_bad, oth_bad) if x)
                    fails.append(DiffFailure(f"{target} ({' '.join(flags)})", ref.name, oth.name, detail))
                elif ref_rc != oth_rc or ref_err != oth_err or (ref_rc == 0 and ref_out != oth_out):
                    fails.append(DiffFailure(
                        f"{target} ({' '.join(flags)})", ref.name, oth.name,
                        f"rc {ref_rc} vs {oth_rc}; stderr equal={ref_err == oth_err}; stdout equal={ref_out == oth_out}",
                    ))
            return comps, fails

        with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
            ir_futs = []
            idx = 0
            for target, extra, expect_ok in ir_corpus:
                for mode in opt_modes:
                    ir_futs.append(pool.submit(check_ir_item, idx, target, extra, expect_ok, mode))
                    idx += 1
            diag_futs = [pool.submit(check_diag_item, t, fl, exp) for t, fl, exp in diag_corpus]

            for fut in ir_futs:
                c, fl = fut.result()
                summary.ir_comparisons += c
                summary.failures.extend(fl)
            for fut in diag_futs:
                c, fl = fut.result()
                summary.neg_comparisons += c
                summary.failures.extend(fl)

    summary.elapsed_s = time.monotonic() - t0
    return summary


def run_rt_abi_check(timeout_s: float, clang_cc: str | None = None) -> SuiteResult:
    py = sys.executable
    t0 = time.monotonic()
    cmd = [py, "tests/check_rt_abi.py"]
    if clang_cc:
        cmd += ["--cc", clang_cc]
    r = run_cmd(cmd, cwd=ROOT_DIR, timeout_s=timeout_s)
    out = (r.stdout + ("\n" + r.stderr if r.stderr else "")).strip()
    summary_line = ""
    if r.timed_out:
        summary_line = f"[TIMEOUT] exceeded {timeout_s}s"
    else:
        for line in reversed(out.splitlines()):
            if "Summary:" in line:
                summary_line = line.strip()
                break
        if not summary_line:
            summary_line = f"rc={r.returncode}"
    return SuiteResult(
        name="rt_abi",
        ok=(r.returncode == 0 and not r.timed_out),
        summary_line=summary_line,
        elapsed_s=time.monotonic() - t0,
        output=out if (r.returncode != 0 or r.timed_out) else "",
        timed_out=r.timed_out,
    )


def run_ir_lint(cevc_bin: Path, timeout_s: float, clang_cc: str | None = None) -> SuiteResult:
    py = sys.executable
    t0 = time.monotonic()
    cmd = [py, "tests/run_ir_lint.py", str(cevc_bin)]
    if clang_cc:
        cmd += ["--cc", clang_cc]
    r = run_cmd(cmd, cwd=ROOT_DIR, timeout_s=timeout_s)
    out = (r.stdout + ("\n" + r.stderr if r.stderr else "")).strip()
    summary_line = ""
    if r.timed_out:
        summary_line = f"[TIMEOUT] exceeded {timeout_s}s"
    else:
        for line in reversed(out.splitlines()):
            if "Summary:" in line:
                summary_line = line.strip()
                break
        if not summary_line:
            summary_line = f"rc={r.returncode}"
    return SuiteResult(
        name="ir_lint",
        ok=(r.returncode == 0 and not r.timed_out),
        summary_line=summary_line,
        elapsed_s=time.monotonic() - t0,
        output=out if (r.returncode != 0 or r.timed_out) else "",
        timed_out=r.timed_out,
    )


def run_stage2_suites(
    cevc_bin: Path,
    suite_timeout_s: float,
    llvm_backends: list[dict[str, Any]] | None = None,
    require_io_uring: bool = False,
) -> list[SuiteResult]:
    py = sys.executable
    e2e_extra = ["--require-io-uring"] if require_io_uring else []
    suites: list[tuple[str, list[str]]] = [
        ("syntax", [py, "tests/run_syntax_tests.py", str(cevc_bin)]),
        ("sema", [py, "tests/run_sema_tests.py", str(cevc_bin)]),
    ]
    if llvm_backends:
        for be in llvm_backends:
            bname = be["name"]
            bcc = be["cc"]
            suites.append((f"runtime[{bname}]", [py, "tests/run_runtime_tests.py", bcc, *e2e_extra]))
            suites.append((f"e2e[{bname}]", [py, "tests/run_e2e_tests.py", str(cevc_bin), bcc, *e2e_extra]))
    else:
        suites.append(("runtime", [py, "tests/run_runtime_tests.py", *e2e_extra]))
        suites.append(("e2e", [py, "tests/run_e2e_tests.py", str(cevc_bin), *e2e_extra]))
    results: list[SuiteResult] = []
    for name, cmd in suites:
        t0 = time.monotonic()
        r = run_cmd(cmd, cwd=ROOT_DIR, timeout_s=suite_timeout_s)
        out = (r.stdout + ("\n" + r.stderr if r.stderr else "")).strip()
        summary_line = ""
        skipped_line = ""
        if r.timed_out:
            summary_line = f"[TIMEOUT] exceeded {suite_timeout_s}s"
        else:
            for line in reversed(out.splitlines()):
                stripped = line.strip()
                if not skipped_line and stripped.startswith("Skipped:"):
                    skipped_line = stripped
                if not summary_line and "Summary:" in stripped:
                    summary_line = stripped
                if summary_line and skipped_line:
                    break
            if not summary_line:
                summary_line = f"rc={r.returncode}"
        results.append(SuiteResult(
            name=name,
            ok=(r.returncode == 0 and not r.timed_out),
            summary_line=summary_line,
            elapsed_s=time.monotonic() - t0,
            output=out if (r.returncode != 0 or r.timed_out) else "",
            timed_out=r.timed_out,
            skipped_line=skipped_line,
        ))
    return results


def build_sync_tar() -> bytes:
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w:gz") as tf:
        for rel in SYNC_PATHS:
            p = ROOT_DIR / rel
            if not p.exists():
                continue

            def _filter(ti: tarfile.TarInfo) -> tarfile.TarInfo | None:
                parts = Path(ti.name).parts
                if "__pycache__" in parts or "ci-local" in parts:
                    return None
                return ti

            tf.add(p, arcname=rel, filter=_filter)
    return buf.getvalue()


def run_remote_target(
    target: dict[str, Any],
    tar_bytes: bytes,
    ir_only: bool,
    remote_timeout_s: float,
    require_io_uring: bool = False,
    adopt_remote: bool = False,
) -> tuple[str, bool, str, float]:
    name = target["name"]
    ssh_host = target["ssh"]
    remote_dir = target["remote_dir"]
    py = target.get("python", "python3")
    t0 = time.monotonic()

    flags = "--local-only" + (" --ir-only" if ir_only else "") + (" --require-io-uring" if require_io_uring else "")
    q_dir = shlex.quote(remote_dir)
    q_py = shlex.quote(py)
    clean_dirs = " ".join(SYNC_CLEAN_DIRS)
    adopt_flag = "1" if adopt_remote else "0"
    # Verify remote_dir identity BEFORE touching or creating any subdirectory inside it.
    # Exit 98 if remote_dir is unsafe or non-empty without .cev-ci-remote (unless --adopt-remote).
    # Exit 99 if another ci.py instance holds the remote flock.
    verify_script = (
        f"d={q_dir}; "
        f"write_m() {{ "
        f"if [ -L \"$d/.cev-ci-remote\" ] || [ -d \"$d/.cev-ci-remote\" ]; then exit 98; fi; "
        f"t=\"$d/.cev-ci-remote.tmp.$$\"; "
        f"if [ -L \"$t\" ] || [ -e \"$t\" ]; then exit 98; fi; "
        f"( set -C; printf 'cev-ci-remote-v1\\n' > \"$t\" ) && mv -f -- \"$t\" \"$d/.cev-ci-remote\"; "
        f"}}; "
        f"if [ -L \"$d\" ] || [ \"$d\" = \"/\" ] || [ \"$d\" = \"${{HOME:-}}\" ]; then exit 98; fi; "
        f"if [ ! -e \"$d\" ]; then mkdir -p \"$d\" && write_m; "
        f"elif [ ! -d \"$d\" ]; then exit 98; "
        f"elif [ -L \"$d/.cev-ci-remote\" ] || [ -d \"$d/.cev-ci-remote\" ]; then exit 98; "
        f"elif [ -f \"$d/.cev-ci-remote\" ]; then :; "
        f"elif [ -z \"$(ls -A \"$d\" 2>/dev/null)\" ] || [ {adopt_flag} = 1 ]; then write_m; "
        f"else exit 98; fi"
    )
    inner_script = (
        f"cd {q_dir} && "
        f"rm -rf {clean_dirs} && "
        f"tar -xzf - -C . && "
        f"{q_py} tools/ci.py {flags}"
    )
    # Use FD-based flock for BusyBox and util-linux portability (BusyBox flock lacks -E).
    remote_cmd = (
        f"sh -c {shlex.quote(verify_script)} && "
        f"mkdir -p {q_dir}/temp && "
        f"{{ flock -n 9 || exit 99; sh -c {shlex.quote(inner_script)}; }} "
        f"9>{q_dir}/temp/ci.remote.lock"
    )

    ssh_cmd = ["ssh", "-o", "ConnectTimeout=10", "-o", "BatchMode=yes", ssh_host, remote_cmd]
    last_res: CmdResult | None = None
    for attempt in range(4):
        rem = max(1.0, remote_timeout_s - (time.monotonic() - t0))
        res = run_cmd(ssh_cmd, timeout_s=rem, input_bytes=tar_bytes)
        last_res = res
        if res.timed_out:
            return name, False, res.stderr.strip(), time.monotonic() - t0
        if res.returncode == 98:
            return (
                name,
                False,
                f"[REMOTE REFUSED] remote_dir '{remote_dir}' on '{name}' is unsafe or non-empty without .cev-ci-remote marker (pass --adopt-remote once to adopt explicitly)",
                time.monotonic() - t0,
            )
        if res.returncode == 99:
            return (
                name,
                False,
                f"[REMOTE BUSY] another ci.py instance holds {remote_dir}/temp/ci.remote.lock on '{name}'",
                time.monotonic() - t0,
            )
        # Retry only on transient SSH connection failure (rc=255) before remote command ran
        if res.returncode == 255 and attempt < 3:
            time.sleep(2)
            continue
        break

    assert last_res is not None
    out = (last_res.stdout + ("\n" + last_res.stderr if last_res.stderr else "")).strip()
    return name, (last_res.returncode == 0), out, time.monotonic() - t0


def append_github_step_summary(
    host_label: str,
    suite_rows: list[tuple[str, SuiteResult]],
    all_ok: bool,
) -> None:
    summary_path = os.environ.get("GITHUB_STEP_SUMMARY")
    if not summary_path:
        return
    try:
        md_lines = [
            f"### Cev CI Summary ({host_label}) — {'PASSED' if all_ok else 'FAILED'}",
            "",
            "| Compiler / Suite | Status | Summary | Skipped | Time |",
            "| :--- | :--- | :--- | :--- | ---: |",
        ]
        for label, sr in suite_rows:
            st = "TIMEOUT" if sr.timed_out else ("PASS" if sr.ok else "FAIL")
            s_cell = sr.summary_line.replace("|", "\\|")
            sk_cell = sr.skipped_line[len("Skipped:"):].strip().replace("|", "\\|") if sr.skipped_line else "-"
            md_lines.append(f"| `{label}` | {st} | {s_cell} | {sk_cell} | {sr.elapsed_s:.1f}s |")
        md_lines.append("")
        with open(summary_path, "a", encoding="utf-8", newline="\n") as fp:
            fp.write("\n".join(md_lines))
    except OSError as exc:
        print(f"warning: failed to append GITHUB_STEP_SUMMARY ({summary_path}): {exc}", file=sys.stderr)


FAILURE_LINE_MARKERS = ("[FAIL]", "[TIMEOUT]", "[CRASH]", "FAIL:")


def format_suite_failure(output: str, max_lines: int = 80) -> str:
    """Extract failure blocks ([FAIL]/[TIMEOUT]/[CRASH] + indented detail lines), silencing [PASS]."""
    raw_lines = output.splitlines()
    picked: list[str] = []
    in_detail = False

    for line in raw_lines:
        stripped = line.lstrip()
        is_fail = any(m in line for m in FAILURE_LINE_MARKERS)
        if is_fail:
            picked.append(line)
            in_detail = True
            continue
        if in_detail:
            if line and (line[0] == " " or line[0] == "\t") and not stripped.startswith(("[PASS]", "[SKIP]")):
                picked.append(line)
                continue
            in_detail = False

    if not picked:
        # Fallback (e.g. Python traceback or unhandled runner error): drop [PASS]/[SKIP] noise and show tail.
        non_pass = [ln for ln in raw_lines if not ln.lstrip().startswith(("[PASS]", "[SKIP]"))]
        if len(non_pass) > max_lines:
            omitted = len(non_pass) - max_lines
            return f"      ... ({omitted} earlier lines omitted)\n" + "\n".join(non_pass[-max_lines:])
        return "\n".join(non_pass)

    if len(picked) > max_lines:
        omitted = len(picked) - max_lines
        return "\n".join(picked[:max_lines]) + f"\n      ... ({omitted} more failure lines omitted)"
    return "\n".join(picked)


def run_local(
    cfg: dict[str, Any],
    cfg_src: str,
    ir_only: bool,
    jobs: int,
    require_io_uring: bool = False,
    json_out: Path | None = None,
) -> tuple[bool, str]:
    t0 = time.monotonic()
    lines: list[str] = []
    host_label = f"{platform.system()} ({platform.machine()})"
    lines.append(f"=== LOCAL CI [{host_label}] config={cfg_src} ===")

    compilers = cfg["compilers"]
    timeouts = cfg["timeouts"]
    work_dir = ROOT_DIR / "temp" / "ci"
    work_dir.mkdir(parents=True, exist_ok=True)

    built_by_name: dict[str, BuildResult] = {}
    all_ok = True
    for spec in compilers:
        br = build_compiler(spec, work_dir, timeouts["build_s"])
        built_by_name[spec["name"]] = br
        status = "TIMEOUT" if br.timed_out else ("OK" if br.ok else "FAIL")
        tags = []
        if spec["baseline"]:
            tags.append("baseline")
        if spec["run_e2e"]:
            tags.append("e2e")
        tag_str = f" [{','.join(tags)}]" if tags else ""
        lines.append(f"  [BUILD {status}] {br.name}{tag_str} ({br.elapsed_s:.1f}s)")
        if not br.ok:
            all_ok = False
            lines.append(br.error.strip()[:1200])

    if not all_ok:
        lines.append(f"=== LOCAL CI FAILED ({time.monotonic() - t0:.1f}s) ===")
        return False, "\n".join(lines)

    ref_spec = next(s for s in compilers if s["baseline"])
    ref_br = built_by_name[ref_spec["name"]]
    other_brs = [built_by_name[s["name"]] for s in compilers if not s["baseline"]]

    llvm_backends = cfg.get("llvm_backends") or []
    ir_lint_cc = llvm_backends[0]["cc"] if llvm_backends else None

    all_suite_rows: list[tuple[str, SuiteResult]] = []
    abi_res = run_rt_abi_check(timeouts["suite_s"], clang_cc=ir_lint_cc)
    all_suite_rows.append(("rt_abi", abi_res))
    abi_st = "TIMEOUT" if abi_res.timed_out else ("PASS" if abi_res.ok else "FAIL")
    lines.append(f"  [RT ABI  {abi_st}] {abi_res.summary_line} ({abi_res.elapsed_s:.1f}s)")
    if not abi_res.ok:
        all_ok = False
        lines.append(format_suite_failure(abi_res.output))

    lint_res = run_ir_lint(ref_br.bin_path, timeouts["suite_s"], clang_cc=ir_lint_cc)
    all_suite_rows.append((f"{ref_br.name}/ir_lint", lint_res))
    lint_st = "TIMEOUT" if lint_res.timed_out else ("PASS" if lint_res.ok else "FAIL")
    lines.append(f"  [IR LINT {lint_st}] {lint_res.summary_line} ({lint_res.elapsed_s:.1f}s)")
    if not lint_res.ok:
        all_ok = False
        lines.append(format_suite_failure(lint_res.output))

    s1 = run_stage1_diff(ref_br, other_brs, cfg["opt_modes"], jobs, timeouts["stage1_s"])
    if other_brs:
        other_names = ",".join(b.name for b in other_brs)
        s1_status = "PASS" if not s1.failures else "FAIL"
        lines.append(
            f"  [STAGE1 {s1_status}] baseline={ref_br.name} vs {other_names}: "
            f"IR={s1.ir_comparisons} comparisons, diag={s1.neg_comparisons} comparisons, "
            f"diffs={len(s1.failures)} ({s1.elapsed_s:.1f}s)"
        )
        for fail in s1.failures[:5]:
            lines.append(f"    DIFF {fail.label} ({fail.ref_compiler} vs {fail.other_compiler}): {fail.detail}")
        if s1.failures:
            all_ok = False
    else:
        lines.append("  [STAGE1 SKIP] only 1 compiler configured")

    if all_ok and not ir_only:
        for spec in compilers:
            if not spec["run_e2e"]:
                continue
            br = built_by_name[spec["name"]]
            lines.append(f"  [STAGE2] running full suites with cevc({br.name})")
            for sr in run_stage2_suites(
                br.bin_path,
                timeouts["suite_s"],
                cfg.get("llvm_backends"),
                require_io_uring=require_io_uring,
            ):
                all_suite_rows.append((f"{br.name}/{sr.name}", sr))
                st = "TIMEOUT" if sr.timed_out else ("PASS" if sr.ok else "FAIL")
                lines.append(f"    [{st}] {sr.name:18s} {sr.summary_line} ({sr.elapsed_s:.1f}s)")
                if sr.skipped_line:
                    lines.append(f"           {sr.skipped_line}")
                if not sr.ok:
                    all_ok = False
                    lines.append(format_suite_failure(sr.output))

    append_github_step_summary(host_label, all_suite_rows, all_ok)
    if json_out is not None:
        json_out.parent.mkdir(parents=True, exist_ok=True)
        payload = {
            "host": host_label,
            "ok": all_ok,
            "elapsed_s": round(time.monotonic() - t0, 3),
            "builds": [
                {"name": b.name, "ok": b.ok, "timed_out": b.timed_out, "elapsed_s": round(b.elapsed_s, 3)}
                for b in built_by_name.values()
            ],
            "stage1": {
                "ir_comparisons": s1.ir_comparisons,
                "diag_comparisons": s1.neg_comparisons,
                "diffs": len(s1.failures),
                "elapsed_s": round(s1.elapsed_s, 3),
            },
            "suites": [
                {
                    "label": lbl,
                    "ok": sr.ok,
                    "timed_out": sr.timed_out,
                    "summary": sr.summary_line,
                    "skipped": sr.skipped_line,
                    "elapsed_s": round(sr.elapsed_s, 3),
                }
                for lbl, sr in all_suite_rows
            ],
        }
        json_out.write_text(json.dumps(payload, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    verdict = "PASSED" if all_ok else "FAILED"
    lines.append(f"=== LOCAL CI {verdict} ({time.monotonic() - t0:.1f}s) ===")
    return all_ok, "\n".join(lines)


def main() -> int:
    configure_stdio_utf8()

    ap = argparse.ArgumentParser(description="Cev multi-compiler IR diff and full CI runner.")
    ap.add_argument("--config", type=Path, default=None, help="Path to CI JSON config (default: tools/ci-local/ci.json)")
    ap.add_argument("--local-only", action="store_true", help="Run only on the local machine (ignore targets[])")
    ap.add_argument("--ir-only", action="store_true", help="Run only builds + Stage 1 IR/diag diff (skip Stage 2 E2E)")
    ap.add_argument("--require-io-uring", action="store_true", help="Fail e2e tests instead of skipping if io_uring is unavailable")
    ap.add_argument("--adopt-remote", action="store_true", help="Explicitly write .cev-ci-remote into an existing non-empty remote_dir once")
    ap.add_argument("--json-out", type=Path, default=None, help="Optional path to write machine-readable local CI JSON summary")
    ap.add_argument("--jobs", type=int, default=max(2, min(8, os.cpu_count() or 4)), help="Parallel jobs for Stage 1 diff")
    args = ap.parse_args()

    cfg, cfg_src = load_config(args.config)
    targets = [] if args.local_only else list(cfg.get("targets", []))

    missing = preflight_executables(cfg["compilers"], targets, cfg.get("llvm_backends"))
    if missing:
        print("error: preflight check failed — missing required executable(s) in PATH:", file=sys.stderr)
        for item in missing:
            print(f"  - {item}", file=sys.stderr)
        return 1

    lock = InstanceLock(LOCK_FILE)
    lock.acquire()
    try:
        t_all = time.monotonic()
        overall_ok = True

        if not targets:
            ok, report = run_local(
                cfg,
                cfg_src,
                args.ir_only,
                args.jobs,
                require_io_uring=args.require_io_uring,
                json_out=args.json_out,
            )
            print(report)
            return 0 if ok else 1

        tar_bytes = build_sync_tar()
        remote_timeout_s = cfg["timeouts"]["remote_s"]
        with concurrent.futures.ThreadPoolExecutor(max_workers=1 + len(targets)) as pool:
            local_fut = pool.submit(run_local, cfg, cfg_src, args.ir_only, args.jobs, args.require_io_uring)
            remote_futs = [
                pool.submit(
                    run_remote_target,
                    tgt,
                    tar_bytes,
                    args.ir_only,
                    remote_timeout_s,
                    args.require_io_uring,
                    args.adopt_remote,
                )
                for tgt in targets
            ]

            local_ok, local_report = local_fut.result()
            print(local_report)
            print()
            if not local_ok:
                overall_ok = False

            for fut in remote_futs:
                rname, rok, rout, rdt = fut.result()
                print(f"--- REMOTE TARGET [{rname}] ({rdt:.1f}s) ---")
                print(rout)
                print()
                if not rok:
                    overall_ok = False

        print(f"=== OVERALL CI {'PASSED' if overall_ok else 'FAILED'} ({time.monotonic() - t_all:.1f}s) ===")
        return 0 if overall_ok else 1
    finally:
        lock.release()


if __name__ == "__main__":
    raise SystemExit(main())
