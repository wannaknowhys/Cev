#!/usr/bin/env python3
"""Run semantic tests for cevc --emit-ll."""
from __future__ import annotations

import argparse
import sys
import time
from pathlib import Path

from _test_common import (
    DEFAULT_TIMEOUT_SEC,
    is_crash_rc,
    is_expected_diag_exit,
    run_cmd,
    write_json_report,
)


def extract_expected_checks(file_path: Path) -> tuple[str, list[str], list[str]]:
    expected = ""
    extra: list[str] = []
    forbid: list[str] = []
    for line in file_path.read_text(encoding="utf-8").splitlines():
        if line.startswith("// EXPECT-ERROR:") and not expected:
            expected = line[len("// EXPECT-ERROR:") :].strip()
        elif line.startswith("// EXPECT-STDERR:"):
            extra.append(line[len("// EXPECT-STDERR:") :].strip())
        elif line.startswith("// FORBID-STDERR:"):
            forbid.append(line[len("// FORBID-STDERR:") :].strip())
    if not expected:
        raise ValueError(f"Missing '// EXPECT-ERROR:' header in {file_path}")
    return expected, extra, forbid


def main() -> int:
    ap = argparse.ArgumentParser(description="Run semantic tests for cevc --emit-ll.")
    ap.add_argument("cevc", type=Path, help="Path to cevc executable")
    ap.add_argument("--timeout", type=float, default=DEFAULT_TIMEOUT_SEC, help="Per-case timeout in seconds")
    ap.add_argument("-q", "--quiet", action="store_true", help="Suppress per-case [PASS] lines")
    ap.add_argument("--json-out", type=Path, default=None, help="Optional path to write JSON test report")
    args = ap.parse_args()

    if args.timeout <= 0:
        print("--timeout must be > 0", file=sys.stderr)
        return 2

    cevc_path = args.cevc.resolve()
    if not cevc_path.is_file():
        print(f"cevc executable not found: {cevc_path}", file=sys.stderr)
        return 2

    repo_root = Path(__file__).resolve().parent.parent
    pass_dir = repo_root / "tests" / "sema" / "pass"
    pass_files = sorted(pass_dir.glob("*.cev")) if pass_dir.is_dir() else []
    fail_files = sorted((repo_root / "tests" / "sema" / "fail").glob("*.cev"))

    t0 = time.monotonic()
    passed = 0
    failed = 0
    crashed = 0
    timed_out = 0
    records: list[dict[str, object]] = []

    for f in pass_files:
        proc = run_cmd([str(cevc_path), "--emit-ll", str(f)], timeout_sec=args.timeout)
        rel = f.relative_to(repo_root).as_posix()
        if proc.timed_out:
            print(f"[TIMEOUT] sema positive case {rel} exceeded {args.timeout:.1f}s")
            timed_out += 1
            records.append({"name": rel, "kind": "pass", "status": "timeout", "rc": proc.returncode})
        elif is_crash_rc(proc.returncode, proc.stderr):
            print(f"[CRASH] sema positive case {rel} crashed (rc={proc.returncode})")
            if proc.stderr:
                print(proc.stderr.rstrip())
            crashed += 1
            records.append({"name": rel, "kind": "pass", "status": "crash", "rc": proc.returncode})
        elif proc.returncode != 0 or not proc.stdout.strip():
            print(f"[FAIL] sema positive case {rel} failed (rc={proc.returncode})")
            if proc.stderr:
                print(proc.stderr.rstrip())
            failed += 1
            records.append({"name": rel, "kind": "pass", "status": "fail", "rc": proc.returncode})
        else:
            if not args.quiet:
                print(f"[PASS] {rel}")
            passed += 1
            records.append({"name": rel, "kind": "pass", "status": "pass", "rc": proc.returncode})

    for f in fail_files:
        expected, extra_expect, forbid_stderr = extract_expected_checks(f)
        proc = run_cmd([str(cevc_path), "--emit-ll", str(f)], timeout_sec=args.timeout)
        rel = f.relative_to(repo_root).as_posix()
        ok_exit, kind = is_expected_diag_exit(proc, allowed_rcs=(1,))
        missing_sub = next((s for s in [expected, *extra_expect] if s not in proc.stderr), None)
        forbidden_hit = next((s for s in forbid_stderr if s in proc.stderr), None)
        if not ok_exit:
            if kind == "timeout":
                print(f"[TIMEOUT] sema negative case {rel} exceeded {args.timeout:.1f}s")
                timed_out += 1
                records.append({"name": rel, "kind": "fail", "status": "timeout", "rc": proc.returncode})
            elif kind == "crash":
                print(f"[CRASH] sema negative case {rel} crashed (rc={proc.returncode})")
                if proc.stderr:
                    print(proc.stderr.rstrip())
                crashed += 1
                records.append({"name": rel, "kind": "fail", "status": "crash", "rc": proc.returncode})
            else:
                print(f"[FAIL] sema negative case {rel} bad exit ({kind}, rc={proc.returncode})")
                if proc.stderr:
                    print(proc.stderr.rstrip())
                failed += 1
                records.append({"name": rel, "kind": "fail", "status": "fail", "rc": proc.returncode})
        elif missing_sub is not None:
            print(
                f"[FAIL] sema negative case {rel} stderr mismatch\n"
                f"  expected substring: {missing_sub!r}\n"
                f"  actual stderr:      {proc.stderr.strip()!r}"
            )
            failed += 1
            records.append({"name": rel, "kind": "fail", "status": "fail", "rc": proc.returncode})
        elif forbidden_hit is not None:
            print(
                f"[FAIL] sema negative case {rel} unexpected forbidden stderr\n"
                f"  forbidden substring: {forbidden_hit!r}\n"
                f"  actual stderr:       {proc.stderr.strip()!r}"
            )
            failed += 1
            records.append({"name": rel, "kind": "fail", "status": "fail", "rc": proc.returncode})
        else:
            if not args.quiet:
                print(f"[PASS] {rel} (rejected as expected)")
            passed += 1
            records.append({"name": rel, "kind": "fail", "status": "pass", "rc": proc.returncode})

    total = len(pass_files) + len(fail_files)
    bad = failed + crashed + timed_out
    print(f"\nSummary: {passed}/{total} sema tests passed ({failed} failed, {crashed} crashed, {timed_out} timed_out)")
    write_json_report(
        args.json_out,
        {
            "suite": "sema",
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
