#!/usr/bin/env python3
"""Run positive and negative syntax tests for cevc --dump-ast."""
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


def extract_expected_error(file_path: Path) -> str:
    for line in file_path.read_text(encoding="utf-8").splitlines():
        prefix = "// EXPECT-ERROR:"
        if line.startswith(prefix):
            return line[len(prefix) :].strip()
    raise ValueError(f"Missing '// EXPECT-ERROR:' header in {file_path}")


def main() -> int:
    ap = argparse.ArgumentParser(description="Run positive and negative syntax tests for cevc --dump-ast.")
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
    pass_files = [repo_root / "examples" / "hello.cev"] + sorted(
        (repo_root / "tests" / "syntax" / "pass").glob("*.cev")
    )
    fail_files = sorted((repo_root / "tests" / "syntax" / "fail").glob("*.cev"))

    t0 = time.monotonic()
    passed = 0
    failed = 0
    crashed = 0
    timed_out = 0
    records: list[dict[str, object]] = []

    for f in pass_files:
        proc = run_cmd([str(cevc_path), "--dump-ast", str(f)], timeout_sec=args.timeout)
        rel = f.relative_to(repo_root).as_posix()
        if proc.timed_out:
            print(f"[TIMEOUT] pass case {rel} exceeded {args.timeout:.1f}s")
            timed_out += 1
            records.append({"name": rel, "kind": "pass", "status": "timeout", "rc": proc.returncode})
        elif is_crash_rc(proc.returncode, proc.stderr):
            print(f"[CRASH] pass case {rel} crashed (rc={proc.returncode})")
            if proc.stderr:
                print(proc.stderr.rstrip())
            crashed += 1
            records.append({"name": rel, "kind": "pass", "status": "crash", "rc": proc.returncode})
        elif proc.returncode != 0 or not proc.stdout.strip():
            print(f"[FAIL] pass case {rel} failed (rc={proc.returncode})")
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
        expected = extract_expected_error(f)
        proc = run_cmd([str(cevc_path), "--dump-ast", str(f)], timeout_sec=args.timeout)
        rel = f.relative_to(repo_root).as_posix()
        ok_exit, kind = is_expected_diag_exit(proc, allowed_rcs=(1,))
        if not ok_exit:
            if kind == "timeout":
                print(f"[TIMEOUT] negative case {rel} exceeded {args.timeout:.1f}s")
                timed_out += 1
                records.append({"name": rel, "kind": "fail", "status": "timeout", "rc": proc.returncode})
            elif kind == "crash":
                print(f"[CRASH] negative case {rel} crashed (rc={proc.returncode})")
                if proc.stderr:
                    print(proc.stderr.rstrip())
                crashed += 1
                records.append({"name": rel, "kind": "fail", "status": "crash", "rc": proc.returncode})
            else:
                print(f"[FAIL] negative case {rel} bad exit ({kind}, rc={proc.returncode})")
                if proc.stderr:
                    print(proc.stderr.rstrip())
                failed += 1
                records.append({"name": rel, "kind": "fail", "status": "fail", "rc": proc.returncode})
        elif expected not in proc.stderr:
            print(
                f"[FAIL] negative case {rel} stderr mismatch\n"
                f"  expected substring: {expected!r}\n"
                f"  actual stderr:      {proc.stderr.strip()!r}"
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
    print(f"\nSummary: {passed}/{total} syntax tests passed ({failed} failed, {crashed} crashed, {timed_out} timed_out)")
    write_json_report(
        args.json_out,
        {
            "suite": "syntax",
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
