#!/usr/bin/env python3
"""Compile and execute Cev runtime baseline tests (C11 OS PAL + preserve_nonecc IR)."""
from __future__ import annotations

import argparse
import os
import sys
import time
from pathlib import Path

from _test_common import (
    DEFAULT_TIMEOUT_SEC,
    detect_clang,
    is_crash_rc,
    run_cmd,
    write_json_report,
)


def run_build_step(label: str, cmd: list[str], timeout_sec: float) -> int:
    res = run_cmd(cmd, timeout_sec=timeout_sec)
    if res.timed_out:
        print(f"[TIMEOUT] {label} exceeded {timeout_sec:.1f}s", file=sys.stderr)
        return 124
    if res.returncode != 0:
        print(f"[FAIL] {label} (rc={res.returncode})", file=sys.stderr)
        if res.stdout:
            print(res.stdout.rstrip(), file=sys.stderr)
        if res.stderr:
            print(res.stderr.rstrip(), file=sys.stderr)
        return res.returncode
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Compile and execute Cev runtime baseline tests.")
    ap.add_argument("clang", nargs="?", default=None, help="Optional path to clang")
    ap.add_argument("--sanitize", default=None, help="Comma-separated Clang sanitizers (e.g. address,undefined)")
    ap.add_argument("--timeout", type=float, default=DEFAULT_TIMEOUT_SEC, help="Per-case execution timeout in seconds")
    ap.add_argument("--json-out", type=Path, default=None, help="Optional path to write JSON test report")
    args = ap.parse_args()

    if args.timeout <= 0:
        print("--timeout must be > 0", file=sys.stderr)
        return 2

    clang = detect_clang(args.clang)
    if not clang:
        print("clang not found; pass path explicitly or set CC", file=sys.stderr)
        return 2

    t0 = time.monotonic()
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

    san_c_flags: list[str] = []
    san_link_flags: list[str] = []
    run_env: dict[str, str] | None = None
    if args.sanitize:
        san_c_flags = [f"-fsanitize={args.sanitize}", "-fno-omit-frame-pointer", "-fno-sanitize-recover=all", "-g"]
        san_link_flags = [f"-fsanitize={args.sanitize}"]
        run_env = dict(os.environ)
        run_env.setdefault("ASAN_OPTIONS", "halt_on_error=1:exitcode=42")
        run_env.setdefault("UBSAN_OPTIONS", "print_stacktrace=1:halt_on_error=1")

    c_flags = ["-c", "-std=c11", "-Wall", "-Wextra", "-Werror", "-pedantic", "-O2", *san_c_flags, f"-I{rt_dir}"]
    ll_flags = ["-c", "-Wno-override-module", "-O2", *san_c_flags]

    tasks_ll_path = test_dir / "test_tasks.ll"
    if args.sanitize:
        san_tokens = [tok.strip() for tok in args.sanitize.split(",") if tok.strip()]
        san_ir_attrs: list[str] = []
        if "address" in san_tokens:
            san_ir_attrs.append("sanitize_address")
        if "thread" in san_tokens:
            san_ir_attrs.append("sanitize_thread")
        if "memory" in san_tokens:
            san_ir_attrs.append("sanitize_memory")
        if san_ir_attrs:
            attr_str = " ".join(san_ir_attrs)
            raw_ll = tasks_ll_path.read_text(encoding="utf-8")
            patched_lines: list[str] = []
            for ln in raw_ll.splitlines(keepends=True):
                if ln.startswith("define ") and ") {" in ln:
                    ln = ln.replace(") {", f") {attr_str} {{", 1)
                patched_lines.append(ln)
            tasks_ll_path = out_dir / "test_tasks_san.ll"
            tasks_ll_path.write_text("".join(patched_lines), encoding="utf-8")

    build_timeout = max(60.0, args.timeout)
    steps = [
        ("compile cev_os.c", [clang, *c_flags, str(rt_dir / "cev_os.c"), "-o", str(obj_os)]),
        ("compile cev_alloc.c", [clang, *c_flags, str(rt_dir / "cev_alloc.c"), "-o", str(obj_alloc)]),
        ("compile cev_rt.c", [clang, *c_flags, str(rt_dir / "cev_rt.c"), "-o", str(obj_rt)]),
        ("compile test_tasks.ll", [clang, *ll_flags, str(tasks_ll_path), "-o", str(obj_tasks)]),
        ("compile test_rt_mpmc.c", [clang, *c_flags, str(test_dir / "test_rt_mpmc.c"), "-o", str(obj_test)]),
    ]
    for label, cmd in steps:
        rc = run_build_step(label, cmd, build_timeout)
        if rc != 0:
            return rc

    link_cmd = [clang, "-O2", *san_link_flags, str(obj_os), str(obj_alloc), str(obj_rt), str(obj_tasks), str(obj_test), "-o", str(exe)]
    if os.name != "nt":
        link_cmd.append("-pthread")
    rc = run_build_step("link test_rt_mpmc", link_cmd, build_timeout)
    if rc != 0:
        return rc

    lst = run_cmd([str(exe), "--list"], timeout_sec=10.0, env=run_env)
    if lst.timed_out or lst.returncode != 0:
        print(f"[FAIL] test_rt_mpmc --list failed (rc={lst.returncode}, timed_out={lst.timed_out})", file=sys.stderr)
        if lst.stderr:
            print(lst.stderr.rstrip(), file=sys.stderr)
        return 1

    cases = [ln.strip() for ln in lst.stdout.splitlines() if ln.strip()]
    if not cases:
        print("[FAIL] test_rt_mpmc --list returned 0 cases", file=sys.stderr)
        return 1

    passed = 0
    failed = 0
    crashed = 0
    timed_out = 0
    records: list[dict[str, object]] = []

    for name in cases:
        res = run_cmd([str(exe), "--case", name], timeout_sec=args.timeout, env=run_env)
        if res.timed_out:
            print(f"[TIMEOUT] runtime case {name} exceeded {args.timeout:.1f}s")
            timed_out += 1
            records.append({"name": name, "status": "timeout", "rc": res.returncode, "elapsed_s": round(res.elapsed_s, 3)})
        elif is_crash_rc(res.returncode, res.stderr):
            print(f"[CRASH] runtime case {name} crashed (rc={res.returncode})")
            if res.stdout:
                print(res.stdout.rstrip())
            if res.stderr:
                print(res.stderr.rstrip(), file=sys.stderr)
            crashed += 1
            records.append({"name": name, "status": "crash", "rc": res.returncode, "elapsed_s": round(res.elapsed_s, 3)})
        elif res.returncode != 0:
            if res.stdout:
                print(res.stdout.rstrip())
            if res.stderr:
                print(res.stderr.rstrip(), file=sys.stderr)
            else:
                print(f"[FAIL] runtime case {name} (rc={res.returncode})", file=sys.stderr)
            failed += 1
            records.append({"name": name, "status": "fail", "rc": res.returncode, "elapsed_s": round(res.elapsed_s, 3)})
        else:
            if res.stdout:
                print(res.stdout.rstrip())
            else:
                print(f"[PASS] {name}")
            passed += 1
            records.append({"name": name, "status": "pass", "rc": res.returncode, "elapsed_s": round(res.elapsed_s, 3)})

    total = len(cases)
    bad = failed + crashed + timed_out
    print(f"\nSummary: {passed}/{total} runtime tests passed ({failed} failed, {crashed} crashed, {timed_out} timed_out)")
    write_json_report(
        args.json_out,
        {
            "suite": "runtime",
            "total": total,
            "passed": passed,
            "failed": failed,
            "crashed": crashed,
            "timed_out": timed_out,
            "elapsed_s": round(time.monotonic() - t0, 3),
            "cases": records,
        },
    )
    return 0 if bad == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
