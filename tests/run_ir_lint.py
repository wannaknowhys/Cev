#!/usr/bin/env python3
"""Static LLVM IR hygiene lint for Cev.

Enforces the entry-block alloca invariant across:
  1. Hand-written runtime/test IR files (runtime/*.ll, tests/runtime/*.ll).
  2. Generated IR from `cevc --emit-ll` across all 4 optimization modes
     (Debug, ReleaseSafe, ReleaseFast, ReleaseSmall) on:
       - tests/e2e/lang/*.cev
       - tests/e2e/compiler/*.cev
       - positive tests/e2e/pkg/* packages
       - examples/*.cev
       - std/* packages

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

OPT_MODES = ("Debug", "ReleaseSafe", "ReleaseFast", "ReleaseSmall")
PER_CALL_TIMEOUT_S = 30.0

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
    """Return a list of violation strings for a single LLVM IR text."""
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


def check_target_mode(
    cevc_bin: Path, target: str, extra: list[str], opt_mode: str, tmp_dir: Path
) -> tuple[str, list[str]]:
    label = f"{target} [{opt_mode}]"
    safe_name = target.replace("/", "__").replace("\\", "__")
    out_ll = tmp_dir / f"{safe_name}__{opt_mode}.ll"
    cmd = [str(cevc_bin), "--emit-ll", *extra, "-O", opt_mode, target, "-o", str(out_ll)]
    try:
        res = subprocess.run(
            cmd,
            cwd=ROOT_DIR,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=PER_CALL_TIMEOUT_S,
        )
    except subprocess.TimeoutExpired:
        return label, [f"{label}: cevc --emit-ll timed out after {PER_CALL_TIMEOUT_S:.0f}s"]
    if res.returncode != 0:
        err = (res.stderr or res.stdout).strip().splitlines()[:3]
        return label, [f"{label}: cevc --emit-ll failed (rc={res.returncode}): {' | '.join(err)}"]
    text = out_ll.read_text(encoding="utf-8", errors="replace")
    return label, lint_ir_text(text, label)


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

    # 2. Generated IR across full positive corpus x all 4 opt modes
    if cevc_bin is not None:
        targets = discover_ir_targets()
        jobs = max(2, min(8, os.cpu_count() or 4))
        with tempfile.TemporaryDirectory(prefix="cev_ir_lint_") as td:
            tmp_dir = Path(td)
            with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
                futs = [
                    pool.submit(check_target_mode, cevc_bin, tgt, extra, mode, tmp_dir)
                    for tgt, extra in targets
                    for mode in OPT_MODES
                ]
                for fut in futs:
                    total += 1
                    label, errs = fut.result()
                    if errs:
                        print(f"[FAIL] {label}")
                        for e in errs:
                            print(f"  {e}")
                        all_failures.extend(errs)
                    else:
                        passed += 1

    print(f"\nSummary: {passed}/{total} IR lint checks passed")
    return 0 if not all_failures else 1


if __name__ == "__main__":
    raise SystemExit(main())
