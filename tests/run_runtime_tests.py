#!/usr/bin/env python3
"""Compile and execute Cev runtime baseline tests (C11 OS PAL + preserve_nonecc IR)."""
from __future__ import annotations

import os
import shutil
import subprocess
import sys
from pathlib import Path


def resolve_clang(cli_arg: str | None) -> str | None:
    if cli_arg:
        return cli_arg
    env_cc = os.environ.get("CC")
    if env_cc:
        return env_cc
    return shutil.which("clang")


def run_step(label: str, cmd: list[str]) -> int:
    proc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if proc.returncode != 0:
        print(f"[FAIL] {label} (rc={proc.returncode})", file=sys.stderr)
        if proc.stdout:
            print(proc.stdout.rstrip(), file=sys.stderr)
        if proc.stderr:
            print(proc.stderr.rstrip(), file=sys.stderr)
        return proc.returncode
    return 0


def main() -> int:
    if len(sys.argv) > 2:
        print("Usage: run_runtime_tests.py [path-to-clang]", file=sys.stderr)
        return 2

    clang = resolve_clang(sys.argv[1] if len(sys.argv) == 2 else None)
    if not clang:
        print("clang not found; pass path explicitly or set CC", file=sys.stderr)
        return 2

    repo_root = Path(__file__).resolve().parent.parent
    rt_dir = repo_root / "runtime"
    test_dir = repo_root / "tests" / "runtime"
    out_dir = repo_root / "temp" / "runtime"
    out_dir.mkdir(parents=True, exist_ok=True)
    exe_ext = ".exe" if os.name == "nt" else ""

    obj_os = out_dir / "cev_os.o"
    obj_alloc = out_dir / "cev_alloc.o"
    obj_rt = out_dir / "cev_rt.o"
    obj_tasks = out_dir / "test_tasks.o"
    obj_test = out_dir / "test_rt_mpmc.o"
    exe = out_dir / f"test_rt_mpmc{exe_ext}"

    c_flags = ["-c", "-std=c11", "-Wall", "-Wextra", "-Werror", "-pedantic", "-O2", f"-I{rt_dir}"]
    ll_flags = ["-c", "-Wno-override-module", "-O2"]

    steps = [
        ("compile cev_os.c", [clang, *c_flags, str(rt_dir / "cev_os.c"), "-o", str(obj_os)]),
        ("compile cev_alloc.c", [clang, *c_flags, str(rt_dir / "cev_alloc.c"), "-o", str(obj_alloc)]),
        ("compile cev_rt.ll", [clang, *ll_flags, str(rt_dir / "cev_rt.ll"), "-o", str(obj_rt)]),
        ("compile test_tasks.ll", [clang, *ll_flags, str(test_dir / "test_tasks.ll"), "-o", str(obj_tasks)]),
        ("compile test_rt_mpmc.c", [clang, *c_flags, str(test_dir / "test_rt_mpmc.c"), "-o", str(obj_test)]),
    ]
    for label, cmd in steps:
        rc = run_step(label, cmd)
        if rc != 0:
            return rc

    link_cmd = [clang, "-O2", str(obj_os), str(obj_alloc), str(obj_rt), str(obj_tasks), str(obj_test), "-o", str(exe)]
    if os.name != "nt":
        link_cmd.append("-pthread")
    rc = run_step("link test_rt_mpmc", link_cmd)
    if rc != 0:
        return rc

    run = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8", errors="replace")
    if run.stdout:
        print(run.stdout.rstrip())
    if run.stderr:
        print(run.stderr.rstrip(), file=sys.stderr)
    return run.returncode


if __name__ == "__main__":
    raise SystemExit(main())
