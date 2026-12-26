#!/usr/bin/env python3
"""Lightweight compiler + runtime benchmark suite for Cev (manual/on-demand).

Measures:
  1. Compiler frontend & end-to-end compile latency + peak child RSS:
     - examples/hello.cev (--emit-ll, full warm cache, full --no-cache)
     - examples/arena.cev (--emit-ll)
     - synthetic frame_plan stress (~1,500+ basic blocks with loops & @yield())
  2. Runtime & stdlib micro-benchmarks (tests/bench/bench_runtime.cev):
     - sync call, async fast-path recursion, spawn throughput,
       await.all 8-way, await.any 4-way, std/mem Arena & MiAllocator,
       std/fs 4 KiB async read/write.

Peak child RSS measurement (zero third-party dependencies):
  - Windows: GetProcessMemoryInfo (psapi.dll) on the child process HANDLE
             after wait() and before closing the handle (PeakWorkingSetSize).
  - Linux/macOS: os.wait4(pid, 0) per-child rusage.ru_maxrss.
"""
from __future__ import annotations

import argparse
import ctypes
import json
import os
import platform
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT_DIR = Path(__file__).resolve().parent.parent
BENCH_DIR = ROOT_DIR / "tests" / "bench"


def _win32_peak_rss_bytes(handle: int) -> int | None:
    class PROCESS_MEMORY_COUNTERS(ctypes.Structure):
        _fields_ = [
            ("cb", ctypes.c_uint32),
            ("PageFaultCount", ctypes.c_uint32),
            ("PeakWorkingSetSize", ctypes.c_size_t),
            ("WorkingSetSize", ctypes.c_size_t),
            ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
            ("QuotaPagedPoolUsage", ctypes.c_size_t),
            ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
            ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
            ("PagefileUsage", ctypes.c_size_t),
            ("PeakPagefileUsage", ctypes.c_size_t),
        ]

    pmc = PROCESS_MEMORY_COUNTERS()
    pmc.cb = ctypes.sizeof(PROCESS_MEMORY_COUNTERS)
    psapi = ctypes.WinDLL("psapi.dll", use_last_error=True)
    ok = psapi.GetProcessMemoryInfo(
        ctypes.c_void_p(handle),
        ctypes.byref(pmc),
        pmc.cb,
    )
    if not ok:
        return None
    return int(pmc.PeakWorkingSetSize)


def run_measured(
    cmd: list[str],
    cwd: Path = ROOT_DIR,
    timeout_sec: float = 120.0,
) -> tuple[int, str, str, float, int | None]:
    """Run command and return (rc, stdout, stderr, elapsed_ms, peak_rss_bytes)."""
    t0 = time.perf_counter()
    if os.name == "nt":
        proc = subprocess.Popen(
            cmd,
            cwd=cwd,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        try:
            out_b, err_b = proc.communicate(timeout=timeout_sec)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.communicate()
            return 124, "", "timeout", (time.perf_counter() - t0) * 1000.0, None
        elapsed_ms = (time.perf_counter() - t0) * 1000.0
        peak_rss: int | None = None
        handle = getattr(proc, "_handle", None)
        if handle is not None:
            try:
                peak_rss = _win32_peak_rss_bytes(int(handle))
            except Exception:
                peak_rss = None
        return (
            proc.returncode,
            out_b.decode("utf-8", errors="replace"),
            err_b.decode("utf-8", errors="replace"),
            elapsed_ms,
            peak_rss,
        )

    # POSIX: use os.wait4 for accurate per-child ru_maxrss.
    with tempfile.TemporaryFile() as out_f, tempfile.TemporaryFile() as err_f:
        proc = subprocess.Popen(cmd, cwd=cwd, stdout=out_f, stderr=err_f)
        _, status, rusage = os.wait4(proc.pid, 0)
        elapsed_ms = (time.perf_counter() - t0) * 1000.0
        rc = os.waitstatus_to_exitcode(status)
        out_f.seek(0)
        err_f.seek(0)
        out_s = out_f.read().decode("utf-8", errors="replace")
        err_s = err_f.read().decode("utf-8", errors="replace")
        # Linux reports ru_maxrss in KiB; macOS reports bytes.
        rss = int(rusage.ru_maxrss)
        peak_rss = rss if sys.platform == "darwin" else rss * 1024
        return rc, out_s, err_s, elapsed_ms, peak_rss


def generate_frame_plan_stress_cev(dst: Path, diamonds: int = 450) -> int:
    """Generate a deterministic Track 2 function with ~3*diamonds+10 basic blocks,
    a loop, and @yield() cut-points across 16 live locals to stress frame_plan."""
    lines = [
        "// Synthetic frame_plan CFG/dominator/liveness stress fixture.",
        "fn stress_cfg(seed: i64) i64 {",
    ]
    for v in range(16):
        lines.append(f"    var v{v}: i64 = seed +% {v + 1};")
    lines.append("    var iter: i64 = 0;")
    lines.append("    while (iter < 2) {")
    for d in range(diamonds):
        a = d % 16
        b = (d + 5) % 16
        c = (d + 11) % 16
        lines.append(f"        if (((v{a} ^ {d}) & 1) == 0) {{")
        lines.append(f"            v{b} = v{b} +% v{c} +% {d + 1};")
        if d % 25 == 0:
            lines.append("            @yield();")
        lines.append("        } else {")
        lines.append(f"            v{c} = v{c} +% v{a} +% {d + 2};")
        lines.append("        }")
    lines.append("        iter += 1;")
    lines.append("    }")
    sum_expr = " +% ".join(f"v{v}" for v in range(16))
    lines.append(f"    return {sum_expr};")
    lines.append("}")
    lines.append("fn main() i32 {")
    lines.append("    const r: i64 = stress_cfg(7);")
    lines.append("    if (r == 0) { return 1; }")
    lines.append("    return 0;")
    lines.append("}")
    dst.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
    return diamonds * 3 + 10


def generate_frame_plan_loopless_cev(dst: Path, diamonds: int = 2000) -> int:
    """Generate a deterministic loopless Track 2 DAG function with ~3*diamonds+10
    basic blocks and periodic @yield() cut-points across 16 live locals."""
    lines = [
        "// Synthetic loopless frame_plan DAG/liveness stress fixture.",
        "fn stress_loopless(seed: i64) i64 {",
    ]
    for v in range(16):
        lines.append(f"    var v{v}: i64 = seed +% {v + 1};")
    for d in range(diamonds):
        a = d % 16
        b = (d + 5) % 16
        c = (d + 11) % 16
        lines.append(f"    if (v{a} == {d}) {{")
        lines.append(f"        v{b} = v{c};")
        if d % 100 == 0:
            lines.append("        @yield();")
        lines.append("    } else {")
        lines.append(f"        v{c} = v{a};")
        lines.append("    }")
    sum_expr = " +% ".join(f"v{v}" for v in range(16))
    lines.append(f"    return {sum_expr};")
    lines.append("}")
    lines.append("fn main() i32 {")
    lines.append("    const r: i64 = stress_loopless(7);")
    lines.append("    if (r == 0) { return 1; }")
    lines.append("    return 0;")
    lines.append("}")
    dst.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
    return diamonds * 3 + 10


def bench_compile_case(
    name: str,
    cmd: list[str],
    runs: int,
    warmup: bool = True,
) -> dict[str, object]:
    if warmup:
        rc, _, err, _, _ = run_measured(cmd)
        if rc != 0:
            raise RuntimeError(f"{name} warmup failed (rc={rc}): {err.strip()[:300]}")
    ms_samples: list[float] = []
    rss_samples: list[int] = []
    for _ in range(runs):
        rc, _, err, ms, rss = run_measured(cmd)
        if rc != 0:
            raise RuntimeError(f"{name} failed (rc={rc}): {err.strip()[:300]}")
        ms_samples.append(ms)
        if rss is not None:
            rss_samples.append(rss)
    med_ms = statistics.median(ms_samples)
    peak_mib = (max(rss_samples) / (1024.0 * 1024.0)) if rss_samples else None
    return {
        "kind": "compile",
        "median_ms": round(med_ms, 2),
        "min_ms": round(min(ms_samples), 2),
        "peak_rss_mib": round(peak_mib, 2) if peak_mib is not None else None,
        "runs": runs,
    }


def bench_runtime_suite(cevc: Path, runs: int, tmp_dir: Path) -> dict[str, dict[str, object]]:
    exe_ext = ".exe" if os.name == "nt" else ""
    exe_path = tmp_dir / f"bench_runtime{exe_ext}"
    src = BENCH_DIR / "bench_runtime.cev"
    rc, _, err, _, _ = run_measured([str(cevc), "-O", "ReleaseFast", str(src), "-o", str(exe_path)])
    if rc != 0:
        raise RuntimeError(f"failed to compile {src} (rc={rc}): {err.strip()[:400]}")

    (ROOT_DIR / "temp").mkdir(parents=True, exist_ok=True)
    # Warmup run
    rc, _, err, _, _ = run_measured([str(exe_path)])
    if rc != 0:
        raise RuntimeError(f"bench_runtime warmup failed (rc={rc}): {err.strip()[:300]}")

    samples: dict[str, list[tuple[int, int]]] = {}
    for _ in range(runs):
        rc, out, err, _, _ = run_measured([str(exe_path)])
        if rc != 0:
            raise RuntimeError(f"bench_runtime failed (rc={rc}): {err.strip()[:300]}")
        for ln in out.splitlines():
            parts = ln.strip().split()
            if len(parts) == 4 and parts[0] == "BENCH":
                bname = parts[1]
                ops = int(parts[2])
                ns = int(parts[3])
                samples.setdefault(bname, []).append((ops, ns))

    io_tmp = ROOT_DIR / "temp" / "bench_io_4k.bin"
    if io_tmp.is_file():
        try:
            io_tmp.unlink()
        except OSError:
            pass

    out_map: dict[str, dict[str, object]] = {}
    for bname, vals in samples.items():
        ops = vals[0][0]
        med_ns = statistics.median(v[1] for v in vals)
        ns_per_op = med_ns / max(1, ops)
        ops_per_sec = (ops * 1e9 / med_ns) if med_ns > 0 else 0.0
        out_map[bname] = {
            "kind": "runtime",
            "ops": ops,
            "median_ms": round(med_ns / 1e6, 3),
            "ns_per_op": round(ns_per_op, 2),
            "ops_per_sec": round(ops_per_sec, 1),
            "runs": runs,
        }
    return out_map


def print_results(results: dict[str, dict[str, object]], baseline: dict[str, dict[str, object]] | None) -> None:
    print(f"{'Benchmark':34s} {'Metric':>16s} {'Peak RSS':>10s} {'Delta vs Base':>16s}")
    print("-" * 80)
    for name, rec in results.items():
        if rec["kind"] == "compile":
            metric = f"{rec['median_ms']:.2f} ms"
            rss_s = f"{rec['peak_rss_mib']:.2f} MiB" if rec.get("peak_rss_mib") is not None else "n/a"
            delta_s = ""
            if baseline and name in baseline:
                bval = float(baseline[name]["median_ms"])
                cval = float(rec["median_ms"])
                pct = ((cval - bval) / bval * 100.0) if bval > 0 else 0.0
                delta_s = f"{pct:+.1f}% ms"
        else:
            metric = f"{rec['ns_per_op']:.1f} ns/op"
            rss_s = "-"
            delta_s = ""
            if baseline and name in baseline:
                bval = float(baseline[name]["ns_per_op"])
                cval = float(rec["ns_per_op"])
                pct = ((cval - bval) / bval * 100.0) if bval > 0 else 0.0
                delta_s = f"{pct:+.1f}% ns/op"
        print(f"{name:34s} {metric:>16s} {rss_s:>10s} {delta_s:>16s}")


def main() -> int:
    ap = argparse.ArgumentParser(description="Run Cev compiler & runtime benchmarks.")
    ap.add_argument("cevc", type=Path, help="Path to cevc executable")
    ap.add_argument("--runs", type=int, default=3, help="Measured repetitions per benchmark (default: 3)")
    ap.add_argument("--compile-only", action="store_true", help="Run compiler benchmarks only")
    ap.add_argument("--json-out", type=Path, default=None, help="Write JSON results to file")
    ap.add_argument("--compare", type=Path, default=None, help="Compare against a baseline JSON file")
    args = ap.parse_args()

    cevc = args.cevc.resolve()
    if not cevc.is_file():
        print(f"cevc not found: {cevc}", file=sys.stderr)
        return 2
    if args.runs < 1:
        print("--runs must be >= 1", file=sys.stderr)
        return 2

    baseline: dict[str, dict[str, object]] | None = None
    if args.compare is not None:
        raw = json.loads(args.compare.read_text(encoding="utf-8"))
        baseline = raw.get("benchmarks", raw)

    results: dict[str, dict[str, object]] = {}
    exe_ext = ".exe" if os.name == "nt" else ""
    with tempfile.TemporaryDirectory(prefix="cev_bench_") as td:
        tmp_dir = Path(td)
        stress_cev = tmp_dir / "frame_plan_stress.cev"
        est_bbs = generate_frame_plan_stress_cev(stress_cev, diamonds=450)
        stress_loop_6k = tmp_dir / "frame_plan_stress_6k_loop.cev"
        est_bbs_6k_loop = generate_frame_plan_stress_cev(stress_loop_6k, diamonds=2000)
        stress_dag_6k = tmp_dir / "frame_plan_stress_6k_loopless.cev"
        est_bbs_6k_dag = generate_frame_plan_loopless_cev(stress_dag_6k, diamonds=2000)
        out_ll = tmp_dir / "out.ll"
        out_exe = tmp_dir / f"hello_bench{exe_ext}"

        compile_cases = [
            ("compile_hello_emit_ll", [str(cevc), "--emit-ll", "examples/hello.cev", "-o", str(out_ll)], True),
            ("compile_arena_emit_ll", [str(cevc), "--emit-ll", "examples/arena.cev", "-o", str(out_ll)], True),
            (f"compile_frame_plan_{est_bbs}bb", [str(cevc), "--emit-ll", "-O", "ReleaseFast", str(stress_cev), "-o", str(out_ll)], True),
            (f"compile_frame_plan_{est_bbs_6k_loop}bb_loop", [str(cevc), "--emit-ll", "-O", "ReleaseFast", str(stress_loop_6k), "-o", str(out_ll)], True),
            (f"compile_frame_plan_{est_bbs_6k_dag}bb_loopless", [str(cevc), "--emit-ll", "-O", "ReleaseFast", str(stress_dag_6k), "-o", str(out_ll)], True),
            ("compile_hello_full_warm", [str(cevc), "-O", "ReleaseFast", "examples/hello.cev", "-o", str(out_exe)], True),
            ("compile_hello_full_nocache", [str(cevc), "-O", "ReleaseFast", "--no-cache", "examples/hello.cev", "-o", str(out_exe)], False),
        ]
        for name, cmd, warm in compile_cases:
            results[name] = bench_compile_case(name, cmd, args.runs, warmup=warm)

        if not args.compile_only:
            rt_res = bench_runtime_suite(cevc, args.runs, tmp_dir)
            results.update(rt_res)

    print_results(results, baseline)
    if args.json_out is not None:
        args.json_out.parent.mkdir(parents=True, exist_ok=True)
        git_sha = subprocess.check_output(["git", "rev-parse", "--short", "HEAD"], cwd=ROOT_DIR, text=True).strip()
        payload = {
            "git_sha": git_sha,
            "platform": platform.platform(),
            "machine": platform.machine(),
            "benchmarks": results,
        }
        args.json_out.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8", newline="\n")
        print(f"\nWrote benchmark baseline to {args.json_out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
