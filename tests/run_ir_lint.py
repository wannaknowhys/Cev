#!/usr/bin/env python3
"""Static LLVM IR hygiene lint for Cev.

Enforces the entry-block alloca invariant across:
  1. Hand-written runtime/test IR files (runtime/*.ll, tests/runtime/*.ll).
  2. Generated IR from `cevc --emit-ll` on tests/e2e/lang/*.cev and examples/*.cev.

Rules checked inside every `define ... @fn(...) { ... }` function:
  - No `alloca` instruction in any basic block other than the function's entry block.
  - All `alloca` instructions in the entry block must appear at the top, before any
    non-alloca instruction.
"""

from __future__ import annotations

import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT_DIR = Path(__file__).resolve().parent.parent

DEFINE_RE = re.compile(r"^\s*define\b.*@([^\s(]+)\s*\(")
LABEL_RE = re.compile(r"^([A-Za-z0-9_.$][A-Za-z0-9_.$-]*):\s*(?:;.*)?$")
ALLOCA_RE = re.compile(r"^\s*(?:%[^\s=]+\s*=\s*)?alloca\b")


def lint_ir_text(text: str, label: str) -> list[str]:
    """Return a list of violation strings for a single LLVM IR text."""
    errors: list[str] = []
    in_fn = False
    fn_name = ""
    block_idx = 0
    block_name = "entry"
    seen_non_alloca_in_entry = False

    for lineno, raw_line in enumerate(text.splitlines(), start=1):
        # Strip LLVM line comments outside string literals (alloca/labels/define never need quoted ';')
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


def discover_static_ll_files() -> list[Path]:
    files: list[Path] = []
    for rel_dir in ("runtime", "tests/runtime"):
        d = ROOT_DIR / rel_dir
        if d.is_dir():
            files.extend(sorted(d.glob("*.ll")))
    return files


def discover_cev_files() -> list[Path]:
    files: list[Path] = []
    for rel_dir in ("tests/e2e/lang", "examples"):
        d = ROOT_DIR / rel_dir
        if d.is_dir():
            files.extend(sorted(d.glob("*.cev")))
    return files


def check_cev_file(cevc_bin: Path, cev_path: Path, tmp_dir: Path) -> tuple[str, list[str]]:
    rel = cev_path.relative_to(ROOT_DIR).as_posix()
    out_ll = tmp_dir / (rel.replace("/", "__") + ".ll")
    cmd = [str(cevc_bin), "--emit-ll", str(cev_path), "-o", str(out_ll)]
    res = subprocess.run(cmd, cwd=ROOT_DIR, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if res.returncode != 0:
        err = (res.stderr or res.stdout).strip().splitlines()[:3]
        return rel, [f"{rel}: cevc --emit-ll failed (rc={res.returncode}): {' | '.join(err)}"]
    text = out_ll.read_text(encoding="utf-8", errors="replace")
    return rel, lint_ir_text(text, rel)


def main() -> int:
    if len(sys.argv) < 2 or sys.argv[1] in ("-h", "--help"):
        print("Usage: run_ir_lint.py <path-to-cevc|--ll-only>", file=sys.stderr)
        return 2

    ll_only = sys.argv[1] == "--ll-only"
    cevc_bin: Path | None = None
    if not ll_only:
        cevc_bin = Path(sys.argv[1])
        if not cevc_bin.is_file():
            print(f"cevc executable not found: {cevc_bin}", file=sys.stderr)
            return 2

    total = 0
    passed = 0
    all_failures: list[str] = []

    # 1. Static hand-written .ll files
    for ll_path in discover_static_ll_files():
        total += 1
        rel = ll_path.relative_to(ROOT_DIR).as_posix()
        errs = lint_ir_text(ll_path.read_text(encoding="utf-8", errors="replace"), rel)
        if errs:
            print(f"[FAIL] {rel}")
            for e in errs:
                print(f"  {e}")
            all_failures.extend(errs)
        else:
            passed += 1

    # 2. Generated IR from tests/e2e/lang/*.cev and examples/*.cev
    if cevc_bin is not None:
        cev_files = discover_cev_files()
        jobs = max(2, min(8, os.cpu_count() or 4))
        with tempfile.TemporaryDirectory(prefix="cev_ir_lint_") as td:
            tmp_dir = Path(td)
            with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
                futs = [pool.submit(check_cev_file, cevc_bin, p, tmp_dir) for p in cev_files]
                for fut in futs:
                    total += 1
                    rel, errs = fut.result()
                    if errs:
                        print(f"[FAIL] {rel}")
                        for e in errs:
                            print(f"  {e}")
                        all_failures.extend(errs)
                    else:
                        passed += 1

    print(f"\nSummary: {passed}/{total} IR lint checks passed")
    return 0 if not all_failures else 1


if __name__ == "__main__":
    raise SystemExit(main())
