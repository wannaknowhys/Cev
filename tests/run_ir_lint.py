#!/usr/bin/env python3
"""Static LLVM IR hygiene lint + LLVM ModuleVerifier check for Cev.

Enforces two invariants across:
  1. Hand-written runtime/test IR files (runtime/*.ll, tests/runtime/*.ll).
  2. Generated IR from `cevc --emit-ll` across all 4 optimization modes
     (Debug, ReleaseSafe, ReleaseFast, ReleaseSmall) on:
       - tests/e2e/lang/*.cev
       - tests/e2e/compiler/*.cev
       - positive tests/e2e/pkg/* packages
       - examples/*.cev
       - std/* packages

Checks performed on every IR file:
  - Entry-block alloca hygiene:
      * No `alloca` instruction in any basic block other than the function's entry block.
      * All `alloca` instructions in the entry block appear before any non-alloca instruction.
  - Full LLVM IR verification (unless `--no-verify` is explicitly passed):
      * Runs `clang -x ir -emit-llvm -c -Wno-override-module <file.ll> -o <devnull>`,
        which invokes LLVM's LLParser + ModuleVerifier without backend codegen.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import os
import re
import sys
import tempfile
import time
from pathlib import Path

from _test_common import (
    DEFAULT_TIMEOUT_SEC,
    detect_clang,
    is_crash_rc,
    run_cmd,
    write_json_report,
)

ROOT_DIR = Path(__file__).resolve().parent.parent

OPT_MODES = ("Debug", "ReleaseSafe", "ReleaseFast", "ReleaseSmall")

# Guardrail / special-env fixture packages not directly compilable standalone.
SKIP_PKG_DIRS = {
    "empty_pkg",
    "plat_macos_conflict",
    "std_user",
}

DEFINE_RE = re.compile(r"^\s*define\b.*@([^\s(]+)\s*\(")
LABEL_RE = re.compile(r"^([A-Za-z0-9_.$][A-Za-z0-9_.$-]*):\s*(?:;.*)?$")
ALLOCA_RE = re.compile(r"^\s*(?:%[^\s=]+\s*=\s*)?alloca\b")


def lint_ir_text(text: str, label: str) -> list[str]:
    """Return a list of entry-block alloca violation strings for a single LLVM IR text."""
    errors: list[str] = []
    in_fn = False
    fn_name = ""
    block_idx = 0
    block_name = "entry"
    seen_non_alloca_in_entry = False

    for lineno, raw_line in enumerate(text.splitlines(), start=1):
        line = raw_line.split(";", 1)[0].rstrip()
        stripped = line.strip()
        if not stripped:
            continue

        if not in_fn:
            m = DEFINE_RE.match(line)
            if m and "{" in line:
                in_fn = True
                fn_name = m.group(1)
                block_idx = 0
                block_name = "<entry>"
                seen_non_alloca_in_entry = False
            continue

        if stripped == "}":
            in_fn = False
            continue

        lm = LABEL_RE.match(line)
        if lm:
            lbl = lm.group(1)
            if block_idx == 0 and block_name == "<entry>" and not seen_non_alloca_in_entry:
                block_name = lbl
            else:
                block_idx += 1
                block_name = lbl
            continue

        if ALLOCA_RE.match(line):
            if block_idx > 0:
                errors.append(
                    f"{label}:{lineno} @{fn_name} (block %{block_name}): "
                    f"non-entry alloca: {stripped}"
                )
            elif seen_non_alloca_in_entry:
                errors.append(
                    f"{label}:{lineno} @{fn_name} (block %{block_name}): "
                    f"alloca not hoisted to top of entry block: {stripped}"
                )
        else:
            if block_idx == 0:
                seen_non_alloca_in_entry = True

    return errors


def verify_ir_file(
    clang_path: str,
    ll_path: Path,
    label: str,
    timeout_sec: float,
) -> tuple[str, list[str]]:
    """Verify LLVM IR via clang -x ir -emit-llvm -c -o <devnull>. Returns (status, errors)."""
    cmd = [
        clang_path,
        "-x",
        "ir",
        "-emit-llvm",
        "-c",
        "-Wno-override-module",
        str(ll_path),
        "-o",
        os.devnull,
    ]
    res = run_cmd(cmd, timeout_sec=timeout_sec)
    if res.timed_out:
        return "timeout", [f"{label}: LLVM IR verifier timed out after {timeout_sec:.0f}s"]
    if is_crash_rc(res.returncode, res.stderr):
        err_lines = (res.stderr or res.stdout).strip().splitlines()[:4]
        return "crash", [f"{label}: LLVM IR verifier crashed (rc={res.returncode}): {' | '.join(err_lines)}"]
    if res.returncode != 0:
        err_lines = (res.stderr or res.stdout).strip().splitlines()[:6]
        return "fail", [f"{label}: LLVM IR verifier failed (rc={res.returncode}): {' | '.join(err_lines)}"]
    return "pass", []


def discover_static_ll_files() -> list[Path]:
    files: list[Path] = []
    for rel_dir in ("runtime", "tests/runtime"):
        d = ROOT_DIR / rel_dir
        if d.is_dir():
            files.extend(sorted(d.glob("*.ll")))
    return files


def discover_ir_targets() -> list[tuple[str, list[str]]]:
    items: list[tuple[str, list[str]]] = []

    lang_dir = ROOT_DIR / "tests" / "e2e" / "lang"
    if lang_dir.is_dir():
        for p in sorted(lang_dir.glob("*.cev")):
            items.append((p.relative_to(ROOT_DIR).as_posix(), []))

    comp_dir = ROOT_DIR / "tests" / "e2e" / "compiler"
    if comp_dir.is_dir():
        for p in sorted(comp_dir.glob("*.cev")):
            extra = ["--freestanding"] if "freestanding" in p.name else []
            items.append((p.relative_to(ROOT_DIR).as_posix(), extra))

    pkg_dir = ROOT_DIR / "tests" / "e2e" / "pkg"
    if pkg_dir.is_dir():
        for p in sorted(pkg_dir.iterdir()):
            if p.is_dir() and (p / "cev.pkg").is_file() and p.name not in SKIP_PKG_DIRS:
                items.append((p.relative_to(ROOT_DIR).as_posix(), []))

    ex_dir = ROOT_DIR / "examples"
    if ex_dir.is_dir():
        for p in sorted(ex_dir.glob("*.cev")):
            items.append((p.relative_to(ROOT_DIR).as_posix(), []))

    std_dir = ROOT_DIR / "std"
    if std_dir.is_dir():
        for p in sorted(std_dir.iterdir()):
            if p.is_dir() and (p / "cev.pkg").is_file():
                items.append((p.relative_to(ROOT_DIR).as_posix(), []))

    return items


def check_static_ll(
    ll_path: Path,
    clang_path: str | None,
    timeout_sec: float,
) -> tuple[str, str, list[str]]:
    rel = ll_path.relative_to(ROOT_DIR).as_posix()
    text = ll_path.read_text(encoding="utf-8", errors="replace")
    errs = lint_ir_text(text, rel)
    if errs:
        return rel, "fail", errs
    if clang_path is not None:
        st, verrs = verify_ir_file(clang_path, ll_path, rel, timeout_sec)
        if st != "pass":
            return rel, st, verrs
    return rel, "pass", []


def check_target_mode(
    cevc_bin: Path,
    target: str,
    extra: list[str],
    opt_mode: str,
    tmp_dir: Path,
    clang_path: str | None,
    timeout_sec: float,
) -> tuple[str, str, list[str]]:
    label = f"{target} [{opt_mode}]"
    safe_name = target.replace("/", "__").replace("\\", "__")
    out_ll = tmp_dir / f"{safe_name}__{opt_mode}.ll"
    cmd = [str(cevc_bin), "--emit-ll", *extra, "-O", opt_mode, target, "-o", str(out_ll)]
    res = run_cmd(cmd, timeout_sec=timeout_sec, cwd=ROOT_DIR)
    if res.timed_out:
        return label, "timeout", [f"{label}: cevc --emit-ll timed out after {timeout_sec:.0f}s"]
    if is_crash_rc(res.returncode, res.stderr):
        err = (res.stderr or res.stdout).strip().splitlines()[:4]
        return label, "crash", [f"{label}: cevc --emit-ll crashed (rc={res.returncode}): {' | '.join(err)}"]
    if res.returncode != 0:
        err = (res.stderr or res.stdout).strip().splitlines()[:3]
        return label, "fail", [f"{label}: cevc --emit-ll failed (rc={res.returncode}): {' | '.join(err)}"]

    text = out_ll.read_text(encoding="utf-8", errors="replace")
    errs = lint_ir_text(text, label)
    if errs:
        return label, "fail", errs
    if clang_path is not None:
        st, verrs = verify_ir_file(clang_path, out_ll, label, timeout_sec)
        if st != "pass":
            return label, st, verrs
    return label, "pass", []


def main() -> int:
    ap = argparse.ArgumentParser(description="Static LLVM IR hygiene lint + LLVM verifier for Cev.")
    ap.add_argument("target", help="Path to cevc executable, or '--ll-only' to check static .ll files only")
    ap.add_argument("--cc", default=None, help="Path to clang executable for LLVM IR verification")
    ap.add_argument("--no-verify", action="store_true", help="Skip clang LLVM IR verifier (run alloca lint only)")
    ap.add_argument("--timeout", type=float, default=DEFAULT_TIMEOUT_SEC, help="Per-invocation timeout in seconds")
    ap.add_argument("--json-out", type=Path, default=None, help="Optional path to write JSON report")
    args = ap.parse_args()

    if args.timeout <= 0:
        print("--timeout must be > 0", file=sys.stderr)
        return 2

    ll_only = args.target == "--ll-only"
    cevc_bin: Path | None = None
    if not ll_only:
        cevc_bin = Path(args.target)
        if not cevc_bin.is_file():
            print(f"cevc executable not found: {cevc_bin}", file=sys.stderr)
            return 2

    clang_path: str | None = None
    if not args.no_verify:
        clang_path = detect_clang(args.cc)
        if not clang_path:
            print(
                "error: clang not found for LLVM IR verification; pass --cc <clang> or explicitly pass --no-verify",
                file=sys.stderr,
            )
            return 2

    t0 = time.monotonic()
    total = 0
    passed = 0
    failed = 0
    crashed = 0
    timed_out = 0
    records: list[dict[str, object]] = []
    jobs = max(2, min(8, os.cpu_count() or 4))

    def _record(label: str, st: str, errs: list[str]) -> None:
        nonlocal total, passed, failed, crashed, timed_out
        total += 1
        if st == "pass":
            passed += 1
        else:
            tag = "TIMEOUT" if st == "timeout" else ("CRASH" if st == "crash" else "FAIL")
            print(f"[{tag}] {label}")
            for e in errs:
                print(f"  {e}")
            if st == "timeout":
                timed_out += 1
            elif st == "crash":
                crashed += 1
            else:
                failed += 1
        records.append({"name": label, "status": st})

    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        static_futs = [
            pool.submit(check_static_ll, ll_path, clang_path, args.timeout)
            for ll_path in discover_static_ll_files()
        ]
        for fut in static_futs:
            _record(*fut.result())

        if cevc_bin is not None:
            targets = discover_ir_targets()
            with tempfile.TemporaryDirectory(prefix="cev_ir_lint_") as td:
                tmp_dir = Path(td)
                gen_futs = [
                    pool.submit(
                        check_target_mode,
                        cevc_bin,
                        tgt,
                        extra,
                        mode,
                        tmp_dir,
                        clang_path,
                        args.timeout,
                    )
                    for tgt, extra in targets
                    for mode in OPT_MODES
                ]
                for fut in gen_futs:
                    _record(*fut.result())

    mode_str = "IR lint+verify" if clang_path is not None else "IR lint"
    bad = failed + crashed + timed_out
    print(
        f"\nSummary: {passed}/{total} {mode_str} checks passed "
        f"({failed} failed, {crashed} crashed, {timed_out} timed_out)"
    )
    write_json_report(
        args.json_out,
        {
            "suite": "ir_lint",
            "verify_enabled": clang_path is not None,
            "clang": clang_path,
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
