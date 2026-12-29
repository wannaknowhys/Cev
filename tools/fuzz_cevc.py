#!/usr/bin/env python3
"""Mutation fuzzer for cevc (compiler crash / sanitizer / hang oracle).

Runs three complementary mutation strategies against single-file compilable .cev
corpus sources from tests/, examples/, and std/:
  - byte:   random byte/token/nesting corruption (targets lexer & parser robustness)
  - B_span: same-class token substitution (targets sema & type/pattern checking)
  - C_span: statement splicing across function bodies (targets MIR/frame_plan/codegen)

Oracle:
  - Exit code 0, 1, or 2 (clean compile or structured diagnostic) -> PASS.
  - Any crash, ASan/UBSan trap (rc=42/43), signal, or timeout -> FAIL (reproducer saved).
"""

from __future__ import annotations

import argparse
import concurrent.futures
import datetime
import os
import random
import re
import shutil
import subprocess
import sys
from collections import Counter
from pathlib import Path

TOKEN_RE = re.compile(
    r"""
    //.*?$ | /\*.*?\*/ | "(?:\\.|[^"\\])*" | '(?:\\.|[^'\\])*'
  | [A-Za-z_][A-Za-z0-9_]* | [0-9][0-9A-Za-z_.]*
  | ==|!=|<=|>=|&&|\|\||<<|>>|\+=|-=|\*=|/=|%=|\.\.=|\.\.|\.\&|\.\*|\.\@|\.\?
  | \S
    """,
    re.X | re.M | re.S,
)

KEYWORDS = set(
    "fn sync inline comptime reentrant struct enum global var const if else "
    "while for in switch case return break continue defer errdefer spawn await "
    "receive reply pub extern import handler typedef true false null void bool "
    "i8 i16 i32 i64 isize u8 u16 u32 u64 usize f32 f64 str type".split()
)

TOKENS = [
    b"await", b"spawn", b"fn", b"inline", b"comptime", b"struct", b"enum",
    b"switch", b"case", b"return", b"@", b".&", b".*", b".?", b"..", b"..=",
    b"999999999999999999999", b"0x", b"1e999", b'"', b"/*", b"*/",
    b"{", b"}", b"(", b")", b"[", b"]", b"\x00", b"\xff",
    b"(" * 200, b"{" * 200,
]

DIAG_RE = re.compile(r":\d+:\d+: error: (.*)")


def tok_class(t: str) -> str:
    if t in KEYWORDS:
        return "kw"
    if re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", t):
        return "ident"
    if re.match(r"[0-9]", t):
        return "num"
    if t.startswith('"'):
        return "str"
    return "punct"


def spans_of(text: str) -> list[tuple[int, int, str]]:
    return [
        (m.start(), m.end(), m.group(0))
        for m in TOKEN_RE.finditer(text)
        if not m.group(0).startswith("//") and not m.group(0).startswith("/*")
    ]


def collect_corpus(cevc: Path, root: Path, scratch_dir: Path) -> list[tuple[str, list[tuple[int, int, str]]]]:
    corpus: list[tuple[str, list[tuple[int, int, str]]]] = []
    base_ll = scratch_dir / "corpus_probe.ll"
    scan_dirs = [root / "tests", root / "examples", root / "std"]
    candidates: list[Path] = []
    for d in scan_dirs:
        if d.is_dir():
            for p in sorted(d.rglob("*.cev")):
                if "temp" in p.parts:
                    continue
                candidates.append(p)
    for p in candidates:
        try:
            r = subprocess.run(
                [str(cevc), "--emit-ll", str(p), "-o", str(base_ll)],
                capture_output=True,
                cwd=str(root),
                timeout=5.0,
            )
        except subprocess.TimeoutExpired:
            continue
        if r.returncode != 0:
            continue
        text = p.read_text(encoding="utf-8", errors="replace")
        sp = spans_of(text)
        if sp:
            corpus.append((text, sp))
    try:
        base_ll.unlink()
    except OSError:
        pass
    return corpus


def mut_byte(
    rng: random.Random,
    corpus: list[tuple[str, list[tuple[int, int, str]]]],
    _by_class: dict[str, list[str]],
) -> str:
    text, _ = corpus[rng.randrange(len(corpus))]
    data = bytearray(text.encode("utf-8", errors="replace"))
    for _ in range(rng.randint(1, 8)):
        if not data:
            break
        i = rng.randrange(len(data))
        op = rng.randint(0, 6)
        if op == 0:
            data[i] = rng.randrange(256)
        elif op == 1:
            del data[i : i + rng.randint(1, 64)]
        elif op == 2:
            data[i:i] = rng.choice(TOKENS)
        elif op == 3:
            j = rng.randrange(len(data))
            data[i:i] = data[j : j + rng.randint(1, 128)]
        elif op == 4:
            data = data[:i]
        elif op == 5:
            j = rng.randrange(len(data))
            data[i], data[j] = data[j], data[i]
        else:
            data[i:i] = bytes([rng.randrange(256)] * rng.randint(1, 32))
    return data.decode("utf-8", errors="replace")


def mut_b(
    rng: random.Random,
    corpus: list[tuple[str, list[tuple[int, int, str]]]],
    by_class: dict[str, list[str]],
) -> str:
    text, sp = corpus[rng.randrange(len(corpus))]
    spots = [x for x in sp if tok_class(x[2]) in ("ident", "num", "str")]
    if not spots:
        return text
    local = sorted({t for _, _, t in sp if tok_class(t) == "ident"})
    chosen = rng.sample(spots, min(len(spots), rng.randint(1, 8)))
    edits = []
    for s, e, t in chosen:
        cls = tok_class(t)
        rep = rng.choice(local) if cls == "ident" and local else rng.choice(by_class[cls])
        edits.append((s, e, rep))
    out: list[str] = []
    last = 0
    for s, e, rep in sorted(edits):
        out.append(text[last:s])
        out.append(rep)
        last = e
    out.append(text[last:])
    return "".join(out)


def fn_bounds(sp: list[tuple[int, int, str]]) -> list[tuple[int, int]]:
    depth = 0
    bounds: list[tuple[int, int]] = []
    for s, e, t in sp:
        if t == "{":
            depth += 1
        elif t == "}":
            depth -= 1
        elif t == ";" and depth >= 2:
            bounds.append((s, e))
    return bounds


def mut_c(
    rng: random.Random,
    corpus: list[tuple[str, list[tuple[int, int, str]]]],
    _by_class: dict[str, list[str]],
) -> str:
    text, sp = corpus[rng.randrange(len(corpus))]
    bounds = [e for _s, e in fn_bounds(sp)]
    stext, ssp = corpus[rng.randrange(len(corpus))]
    sb = fn_bounds(ssp)
    if not bounds or len(sb) < 2:
        return text
    j = rng.randrange(len(sb) - 1)
    end_idx = min(len(sb) - 1, j + rng.randint(1, 3))
    stmt = stext[sb[j][1] : sb[end_idx][1]]
    pos = rng.choice(bounds)
    return text[:pos] + stmt + text[pos:]


MUTATORS = {"byte": mut_byte, "B_span": mut_b, "C_span": mut_c}


def main() -> int:
    parser = argparse.ArgumentParser(description="Mutation fuzzer for cevc")
    parser.add_argument("--cevc", required=True, help="Path to cevc binary (preferably ASan+UBSan)")
    parser.add_argument(
        "--root",
        default=str(Path(__file__).resolve().parent.parent),
        help="Repository root directory",
    )
    parser.add_argument("--iters", type=int, default=1500, help="Iterations per mutation mode")
    parser.add_argument("--seed", type=int, default=0, help="Base RNG seed")
    parser.add_argument(
        "--daily-seed",
        action="store_true",
        help="Mix UTC YYYYMMDD into the base RNG seed for nightly variety",
    )
    parser.add_argument("--workers", type=int, default=min(6, os.cpu_count() or 2), help="Worker threads")
    parser.add_argument("--timeout", type=float, default=5.0, help="Per-invocation timeout in seconds")
    parser.add_argument("--repro-dir", default=None, help="Directory to save crashing/timed-out .cev reproducers")
    parser.add_argument("--modes", default="byte,B_span,C_span", help="Comma-separated mutation modes")
    args = parser.parse_args()

    root = Path(args.root).resolve()
    cevc = Path(args.cevc).resolve()
    if not cevc.is_file():
        print(f"error: cevc binary not found: {cevc}", file=sys.stderr)
        return 2

    modes = [m.strip() for m in args.modes.split(",") if m.strip()]
    for m in modes:
        if m not in MUTATORS:
            print(f"error: unknown mode '{m}' (valid: {', '.join(MUTATORS)})", file=sys.stderr)
            return 2

    base_seed = args.seed
    if args.daily_seed:
        today = int(datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%d"))
        base_seed ^= today * 1009

    scratch_dir = root / "temp" / f"fuzz_{os.getpid()}"
    scratch_dir.mkdir(parents=True, exist_ok=True)
    repro_dir = Path(args.repro_dir).resolve() if args.repro_dir else None
    if repro_dir is not None:
        repro_dir.mkdir(parents=True, exist_ok=True)

    try:
        corpus = collect_corpus(cevc, root, scratch_dir)
        if not corpus:
            print("error: empty compilable corpus", file=sys.stderr)
            return 2
        print(
            f"[fuzz] corpus={len(corpus)} files, modes={modes}, iters={args.iters}/mode, "
            f"total={len(modes) * args.iters}, seed={base_seed}, workers={args.workers}",
            flush=True,
        )

        by_class_sets: dict[str, set[str]] = {}
        for _, sp in corpus:
            for _, _, t in sp:
                by_class_sets.setdefault(tok_class(t), set()).add(t)
        by_class = {k: sorted(v) for k, v in by_class_sets.items()}

        env = dict(
            os.environ,
            ASAN_OPTIONS="halt_on_error=1:exitcode=42:detect_leaks=0",
            UBSAN_OPTIONS="halt_on_error=1:exitcode=43:print_stacktrace=1",
        )

        def run_one(job: tuple[int, str]) -> tuple[str, str, str, str | None]:
            idx, mode = job
            rng = random.Random(base_seed + idx * 131 + len(mode) * 17)
            text = MUTATORS[mode](rng, corpus, by_class)
            tmp_cev = scratch_dir / f"{mode}_{idx}.cev"
            tmp_ll = scratch_dir / f"{mode}_{idx}.ll"
            tmp_cev.write_text(text, encoding="utf-8", errors="replace")
            try:
                r = subprocess.run(
                    [str(cevc), "--emit-ll", str(tmp_cev), "-o", str(tmp_ll)],
                    capture_output=True,
                    timeout=args.timeout,
                    env=env,
                    cwd=str(root),
                )
            except subprocess.TimeoutExpired:
                repro_path = None
                if repro_dir is not None:
                    rp = repro_dir / f"timeout_{mode}_{idx}.cev"
                    rp.write_text(text, encoding="utf-8", errors="replace")
                    repro_path = str(rp)
                return (mode, "timeout", "", repro_path)
            finally:
                for f in (tmp_cev, tmp_ll):
                    try:
                        f.unlink()
                    except OSError:
                        pass

            if r.returncode == 0:
                return (mode, "compile_ok", "", None)
            if r.returncode in (1, 2):
                err = r.stderr.decode("utf-8", errors="replace")
                m = DIAG_RE.search(err)
                first = m.group(1).strip() if m else err[:120].strip()
                cls = (
                    "syntax_err"
                    if re.search(r"expected|unexpected|unterminated|invalid character|syntax", first, re.I)
                    else "sema_err"
                )
                return (mode, cls, first, None)

            err_snip = r.stderr.decode("utf-8", errors="replace")[:800]
            repro_path = None
            if repro_dir is not None:
                rp = repro_dir / f"crash_rc{r.returncode}_{mode}_{idx}.cev"
                rp.write_text(text, encoding="utf-8", errors="replace")
                repro_path = str(rp)
            return (mode, f"crash_rc{r.returncode}", err_snip, repro_path)

        jobs = [(i, m) for m in modes for i in range(args.iters)]
        counts: Counter[tuple[str, str]] = Counter()
        failures: list[tuple[str, str, str, str | None]] = []

        with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.workers)) as ex:
            for mode, cls, detail, repro in ex.map(run_one, jobs):
                counts[(mode, cls)] += 1
                if cls == "timeout" or cls.startswith("crash"):
                    failures.append((mode, cls, detail, repro))

        for mode in modes:
            ok_map = {
                c: counts[(mode, c)]
                for c in ("compile_ok", "sema_err", "syntax_err", "timeout")
                if counts[(mode, c)]
            }
            crash_map = {c: v for (m, c), v in counts.items() if m == mode and c.startswith("crash")}
            print(f"[fuzz] {mode:6s}: {ok_map} crashes={crash_map}")

        if failures:
            print(f"\n[FAIL] {len(failures)} crash/timeout findings:", file=sys.stderr)
            for mode, cls, detail, repro in failures[:20]:
                print(f"  - [{mode}] {cls} repro={repro}\n    {detail}", file=sys.stderr)
            return 1

        print(f"[PASS] {len(jobs)}/{len(jobs)} fuzz mutations completed with 0 crashes and 0 timeouts")
        return 0
    finally:
        shutil.rmtree(scratch_dir, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
