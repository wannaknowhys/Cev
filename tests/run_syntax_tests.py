#!/usr/bin/env python3
"""Run positive and negative syntax tests for cevc --dump-ast."""
from __future__ import annotations

import subprocess
import sys
from pathlib import Path


def run_cevc(cevc_path: Path, file_path: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [str(cevc_path), "--dump-ast", str(file_path)],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )


def extract_expected_error(file_path: Path) -> str:
    for line in file_path.read_text(encoding="utf-8").splitlines():
        prefix = "// EXPECT-ERROR:"
        if line.startswith(prefix):
            return line[len(prefix) :].strip()
    raise ValueError(f"Missing '// EXPECT-ERROR:' header in {file_path}")


def main() -> int:
    if len(sys.argv) != 2:
        print("Usage: run_syntax_tests.py <path-to-cevc>", file=sys.stderr)
        return 2

    cevc_path = Path(sys.argv[1]).resolve()
    if not cevc_path.is_file():
        print(f"cevc executable not found: {cevc_path}", file=sys.stderr)
        return 2

    repo_root = Path(__file__).resolve().parent.parent
    pass_files = [repo_root / "examples" / "hello.cev"] + sorted(
        (repo_root / "tests" / "syntax" / "pass").glob("*.cev")
    )
    fail_files = sorted((repo_root / "tests" / "syntax" / "fail").glob("*.cev"))

    failures = 0

    for f in pass_files:
        proc = run_cevc(cevc_path, f)
        rel = f.relative_to(repo_root)
        if proc.returncode != 0 or not proc.stdout.strip():
            print(f"[FAIL] pass case {rel} failed (rc={proc.returncode})")
            if proc.stderr:
                print(proc.stderr.rstrip())
            failures += 1
        else:
            print(f"[PASS] {rel}")

    for f in fail_files:
        expected = extract_expected_error(f)
        proc = run_cevc(cevc_path, f)
        rel = f.relative_to(repo_root)
        if proc.returncode == 0:
            print(f"[FAIL] negative case {rel} unexpectedly succeeded")
            failures += 1
        elif expected not in proc.stderr:
            print(
                f"[FAIL] negative case {rel} stderr mismatch\n"
                f"  expected substring: {expected!r}\n"
                f"  actual stderr:      {proc.stderr.strip()!r}"
            )
            failures += 1
        else:
            print(f"[PASS] {rel} (rejected as expected)")

    total = len(pass_files) + len(fail_files)
    print(f"\nSummary: {total - failures}/{total} syntax tests passed")
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
