#!/usr/bin/env python3
"""Verify a packaged Cev release archive (.tar.gz or .zip) outside the repository.

Checks performed:
  1. Unpacks the archive into an isolated temp directory whose path contains spaces.
  2. Invokes bare `cevc` via PATH from an external working directory (outside repo & bundle).
  3. Verifies `cevc --version` (version, git sha, rt-abi marker).
  4. Verifies `cevc --print-runtime-dir` and `cevc --print-std-dir` resolve to the unpacked bundle.
  5. Compiles and runs `examples/hello.cev` and `examples/arena.cev` (std/mem) to executables
     in a spaced path, asserting exit codes and stdout.
"""
from __future__ import annotations

import argparse
import os
import sys
import tarfile
import tempfile
import zipfile
from pathlib import Path

from _test_common import run_cmd


def _invoke_via_path(
    args: list[str],
    env: dict[str, str],
    cwd: Path,
    timeout_sec: float = 60.0,
):
    if os.name == "nt":
        # CreateProcessW resolves lpApplicationName against parent PATH; cmd /c resolves via child PATH.
        return run_cmd(["cmd", "/c", "cevc", *args], timeout_sec=timeout_sec, env=env, cwd=cwd)
    return run_cmd(["cevc", *args], timeout_sec=timeout_sec, env=env, cwd=cwd)


def _unpack_archive(archive: Path, dest: Path) -> Path:
    dest.mkdir(parents=True, exist_ok=True)
    name = archive.name.lower()
    if name.endswith(".tar.gz") or name.endswith(".tgz"):
        with tarfile.open(archive, "r:gz") as tf:
            if sys.version_info >= (3, 12):
                tf.extractall(dest, filter="data")
            else:
                tf.extractall(dest)
    elif name.endswith(".zip"):
        with zipfile.ZipFile(archive, "r") as zf:
            zf.extractall(dest)
    else:
        raise ValueError(f"Unsupported archive format: {archive}")

    entries = [p for p in dest.iterdir() if p.is_dir()]
    if len(entries) != 1:
        raise ValueError(f"Expected single top-level directory in archive, found: {[p.name for p in entries]}")
    return entries[0]


def main() -> int:
    ap = argparse.ArgumentParser(description="Verify an unpacked Cev release archive out-of-repo.")
    ap.add_argument("archive", type=Path, help="Path to release .tar.gz or .zip archive")
    ap.add_argument("--expect-version", default=None, help="Expected version string (e.g. 0.1.0)")
    ap.add_argument("--expect-sha", default=None, help="Expected short git SHA")
    ap.add_argument("--expect-rt-abi", type=int, default=None, help="Expected rt-abi integer version")
    ap.add_argument("--cc", default=None, help="Optional explicit --cc to pass to cevc")
    args = ap.parse_args()

    archive = args.archive.resolve()
    if not archive.is_file():
        print(f"error: archive not found: {archive}", file=sys.stderr)
        return 2

    exe_ext = ".exe" if os.name == "nt" else ""
    with tempfile.TemporaryDirectory(prefix="cev_rel_check_") as td:
        root = Path(td)
        unpack_dir = root / "cev bundle space"
        work_dir = root / "work space"
        work_dir.mkdir(parents=True, exist_ok=True)

        bundle_dir = _unpack_archive(archive, unpack_dir).resolve()
        cevc_bin = bundle_dir / f"cevc{exe_ext}"
        if not cevc_bin.is_file():
            print(f"[FAIL] missing {cevc_bin.name} inside unpacked bundle {bundle_dir}", file=sys.stderr)
            return 1
        if os.name != "nt":
            cevc_bin.chmod(cevc_bin.stat().st_mode | 0o111)

        env = dict(os.environ)
        env["PATH"] = str(bundle_dir) + os.pathsep + env.get("PATH", "")

        # 1. --version
        r_ver = _invoke_via_path(["--version"], env=env, cwd=work_dir)
        ver_out = r_ver.stdout.strip()
        if r_ver.returncode != 0 or not ver_out.startswith("cevc "):
            print(f"[FAIL] cevc --version failed (rc={r_ver.returncode}): {ver_out!r} {r_ver.stderr.strip()!r}", file=sys.stderr)
            return 1
        if args.expect_version and args.expect_sha:
            needle = f"cevc {args.expect_version}+{args.expect_sha} ("
            if needle not in ver_out:
                print(f"[FAIL] --version mismatch: expected {needle!r} in {ver_out!r}", file=sys.stderr)
                return 1
        elif args.expect_version and f"cevc {args.expect_version}" not in ver_out:
            print(f"[FAIL] --version mismatch: expected version {args.expect_version!r} in {ver_out!r}", file=sys.stderr)
            return 1
        if args.expect_rt_abi is not None and f"rt-abi {args.expect_rt_abi}" not in ver_out:
            print(f"[FAIL] --version missing rt-abi {args.expect_rt_abi}: {ver_out!r}", file=sys.stderr)
            return 1
        print(f"[PASS] version: {ver_out}")

        # 2. --print-runtime-dir & --print-std-dir
        want_rt = (bundle_dir / "runtime").resolve()
        want_std = (bundle_dir / "std").resolve()
        r_rt = _invoke_via_path(["--print-runtime-dir"], env=env, cwd=work_dir)
        r_std = _invoke_via_path(["--print-std-dir"], env=env, cwd=work_dir)
        got_rt = Path(r_rt.stdout.strip()).resolve() if r_rt.returncode == 0 and r_rt.stdout.strip() else None
        got_std = Path(r_std.stdout.strip()).resolve() if r_std.returncode == 0 and r_std.stdout.strip() else None
        if got_rt != want_rt:
            print(f"[FAIL] --print-runtime-dir mismatch: got={got_rt} want={want_rt} (rc={r_rt.returncode}, err={r_rt.stderr.strip()!r})", file=sys.stderr)
            return 1
        if got_std != want_std:
            print(f"[FAIL] --print-std-dir mismatch: got={got_std} want={want_std} (rc={r_std.returncode}, err={r_std.stderr.strip()!r})", file=sys.stderr)
            return 1
        print(f"[PASS] paths: runtime={got_rt} std={got_std}")

        cc_flags = ["--cc", args.cc] if args.cc else []

        # 3. Compile & run examples/hello.cev in spaced output path
        hello_src = bundle_dir / "examples" / "hello.cev"
        hello_exe = work_dir / f"hello out{exe_ext}"
        r_hb = _invoke_via_path([*cc_flags, str(hello_src), "-o", str(hello_exe)], env=env, cwd=work_dir)
        if r_hb.returncode != 0 or not hello_exe.is_file():
            print(f"[FAIL] build hello.cev failed (rc={r_hb.returncode}): {r_hb.stderr.strip()!r}", file=sys.stderr)
            return 1
        r_hr = run_cmd([str(hello_exe)], timeout_sec=30.0, cwd=work_dir)
        if r_hr.returncode != 0 or r_hr.stdout != "Hello, Cev!\n":
            print(f"[FAIL] run hello failed (rc={r_hr.returncode}, stdout={r_hr.stdout!r}, stderr={r_hr.stderr!r})", file=sys.stderr)
            return 1
        print("[PASS] hello.cev built & ran cleanly via PATH in spaced dir")

        # 4. Compile & run examples/arena.cev (imports std/mem)
        arena_src = bundle_dir / "examples" / "arena.cev"
        arena_exe = work_dir / f"arena out{exe_ext}"
        r_ab = _invoke_via_path([*cc_flags, str(arena_src), "-o", str(arena_exe)], env=env, cwd=work_dir)
        if r_ab.returncode != 0 or not arena_exe.is_file():
            print(f"[FAIL] build arena.cev failed (rc={r_ab.returncode}): {r_ab.stderr.strip()!r}", file=sys.stderr)
            return 1
        r_ar = run_cmd([str(arena_exe)], timeout_sec=30.0, cwd=work_dir)
        if r_ar.returncode != 42 or r_ar.stdout != "5050\n":
            print(f"[FAIL] run arena failed (rc={r_ar.returncode}, stdout={r_ar.stdout!r}, stderr={r_ar.stderr!r})", file=sys.stderr)
            return 1
        print("[PASS] arena.cev (std/mem) built & ran cleanly via PATH in spaced dir")

    print(f"\nSummary: release bundle {archive.name} verified (4/4 checks passed)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
