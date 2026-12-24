#!/usr/bin/env python3
"""Unified local and CI verification runner for Cev.

Reads machine-local compiler and remote target configuration from
`tools/ci-local/ci.json` (gitignored; see `tools/ci.example.json` for schema),
or from `--config <path>`. Missing config or unknown schema keys fail loudly.

Pipeline per machine:
  1. Build `cevc` with every compiler in `compilers[]` (strict warnings / -Werror).
  2. Stage 1 differential check (when >= 2 compilers):
     - Emit LLVM IR across positive corpus (e2e lang/compiler/pkg, examples, std)
       x opt_modes and verify byte-for-byte identical `.ll` output against the
       explicitly marked `"baseline": true` compiler.
     - Verify identical exit codes and diagnostics on syntax pass/fail and sema fail.
  3. Stage 2 full runtime verification (once per platform, on compilers with
     `"run_e2e": true`): run syntax, sema, runtime, and e2e test suites.

When `targets[]` is non-empty and `--local-only` is not set, local and remote
targets execute in parallel. Source sync explicitly excludes `tools/ci-local/`
so remote machine configs are never overwritten.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import difflib
import io
import json
import os
import platform
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any


ROOT_DIR = Path(__file__).resolve().parent.parent
DEFAULT_CONFIG = ROOT_DIR / "tools" / "ci-local" / "ci.json"
EXAMPLE_CONFIG = ROOT_DIR / "tools" / "ci.example.json"

ALLOWED_TOP_KEYS = {"opt_modes", "compilers", "targets"}
ALLOWED_COMPILER_KEYS = {"name", "driver", "generator", "cc", "flags", "baseline", "run_e2e"}
ALLOWED_TARGET_KEYS = {"name", "ssh", "remote_dir", "python"}
ALLOWED_DRIVERS = {"cmake", "direct"}
ALLOWED_OPT_MODES = {"Debug", "ReleaseSafe", "ReleaseFast", "ReleaseSmall"}
SYNC_CLEAN_DIRS = ["compiler", "examples", "runtime", "std", "tests"]

SYNC_PATHS = [
    "CMakeLists.txt",
    "README.md",
    "build.bat",
    "build.sh",
    "compiler",
    "examples",
    "runtime",
    "std",
    "tests",
    "tools/ci.py",
    "tools/ci.example.json",
]


@dataclass
class BuildResult:
    name: str
    bin_path: Path | None
    ok: bool
    elapsed_s: float
    error: str = ""


@dataclass
class DiffFailure:
    label: str
    ref_compiler: str
    other_compiler: str
    detail: str


@dataclass
class Stage1Summary:
    ir_comparisons: int = 0
    neg_comparisons: int = 0
    failures: list[DiffFailure] = field(default_factory=list)
    elapsed_s: float = 0.0


@dataclass
class SuiteResult:
    name: str
    ok: bool
    summary_line: str
    elapsed_s: float
    output: str = ""


def is_windows() -> bool:
    return os.name == "nt"


def exe_suffix() -> str:
    return ".exe" if is_windows() else ""


def run_utf8(cmd: list[str], *, cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        cmd,
        cwd=cwd,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )


def validate_config(data: Any, path: Path) -> dict[str, Any]:
    if not isinstance(data, dict):
        raise SystemExit(f"error: {path}: top-level JSON value must be an object")

    unknown_top = set(data.keys()) - ALLOWED_TOP_KEYS
    if unknown_top:
        raise SystemExit(f"error: {path}: unknown top-level key(s): {sorted(unknown_top)}")

    opt_modes = data.get("opt_modes")
    if not isinstance(opt_modes, list) or not opt_modes or not all(isinstance(m, str) and m for m in opt_modes):
        raise SystemExit(f"error: {path}: 'opt_modes' must be a non-empty list of strings")
    unknown_modes = [m for m in opt_modes if m not in ALLOWED_OPT_MODES]
    if unknown_modes:
        raise SystemExit(f"error: {path}: unknown opt_modes {unknown_modes}; allowed: {sorted(ALLOWED_OPT_MODES)}")
    if len(set(opt_modes)) != len(opt_modes):
        raise SystemExit(f"error: {path}: duplicate entries in 'opt_modes': {opt_modes}")

    compilers = data.get("compilers")
    if not isinstance(compilers, list) or not compilers:
        raise SystemExit(f"error: {path}: 'compilers' must be a non-empty list")

    seen_names: set[str] = set()
    baseline_count = 0
    e2e_count = 0
    for idx, comp in enumerate(compilers):
        if not isinstance(comp, dict):
            raise SystemExit(f"error: {path}: compilers[{idx}] must be an object")
        unknown_c = set(comp.keys()) - ALLOWED_COMPILER_KEYS
        if unknown_c:
            raise SystemExit(f"error: {path}: compilers[{idx}] unknown key(s): {sorted(unknown_c)}")

        name = comp.get("name")
        if not isinstance(name, str) or not name.strip():
            raise SystemExit(f"error: {path}: compilers[{idx}].name must be a non-empty string")
        if name in seen_names:
            raise SystemExit(f"error: {path}: duplicate compiler name '{name}'")
        seen_names.add(name)

        driver = comp.get("driver")
        if driver not in ALLOWED_DRIVERS:
            raise SystemExit(f"error: {path}: compilers[{idx}].driver must be one of {sorted(ALLOWED_DRIVERS)}")

        if "generator" in comp and not isinstance(comp["generator"], str):
            raise SystemExit(f"error: {path}: compilers[{idx}].generator must be a string")
        if "cc" in comp and not isinstance(comp["cc"], str):
            raise SystemExit(f"error: {path}: compilers[{idx}].cc must be a string")
        if driver == "direct" and not comp.get("cc"):
            raise SystemExit(f"error: {path}: compilers[{idx}] ('{name}') with driver='direct' requires non-empty 'cc'")

        flags = comp.get("flags", [])
        if not isinstance(flags, list) or not all(isinstance(f, str) for f in flags):
            raise SystemExit(f"error: {path}: compilers[{idx}].flags must be a list of strings")

        if "baseline" not in comp or not isinstance(comp["baseline"], bool):
            raise SystemExit(f"error: {path}: compilers[{idx}] ('{name}') must explicitly set boolean 'baseline'")
        if comp["baseline"]:
            baseline_count += 1

        if "run_e2e" not in comp or not isinstance(comp["run_e2e"], bool):
            raise SystemExit(f"error: {path}: compilers[{idx}] ('{name}') must explicitly set boolean 'run_e2e'")
        if comp["run_e2e"]:
            e2e_count += 1

    if baseline_count != 1:
        raise SystemExit(f"error: {path}: exactly 1 compiler must have 'baseline': true (found {baseline_count})")
    if e2e_count < 1:
        raise SystemExit(f"error: {path}: at least 1 compiler must have 'run_e2e': true")

    targets = data.get("targets", [])
    if not isinstance(targets, list):
        raise SystemExit(f"error: {path}: 'targets' must be a list")

    seen_targets: set[str] = set()
    for idx, tgt in enumerate(targets):
        if not isinstance(tgt, dict):
            raise SystemExit(f"error: {path}: targets[{idx}] must be an object")
        unknown_t = set(tgt.keys()) - ALLOWED_TARGET_KEYS
        if unknown_t:
            raise SystemExit(f"error: {path}: targets[{idx}] unknown key(s): {sorted(unknown_t)}")
        for req in ("name", "ssh", "remote_dir"):
            if not isinstance(tgt.get(req), str) or not tgt[req].strip():
                raise SystemExit(f"error: {path}: targets[{idx}].{req} must be a non-empty string")
        if tgt["remote_dir"].strip() in {"/", ".", "~"}:
            raise SystemExit(f"error: {path}: targets[{idx}].remote_dir must not be '/', '.' or '~' (remote sync deletes synced dirs under it)")
        if "python" in tgt and (not isinstance(tgt["python"], str) or not tgt["python"].strip()):
            raise SystemExit(f"error: {path}: targets[{idx}].python must be a non-empty string")
        if tgt["name"] in seen_targets:
            raise SystemExit(f"error: {path}: duplicate target name '{tgt['name']}'")
        seen_targets.add(tgt["name"])

    return data


def load_config(config_path: Path | None) -> tuple[dict[str, Any], str]:
    path = config_path if config_path is not None else DEFAULT_CONFIG
    if not path.exists():
        raise SystemExit(
            f"error: CI config not found: {path}\n"
            f"Copy {EXAMPLE_CONFIG.relative_to(ROOT_DIR)} to {DEFAULT_CONFIG.relative_to(ROOT_DIR)} "
            f"(or pass --config <path>) and configure this machine's compilers explicitly."
        )
    try:
        raw = json.loads(path.read_text(encoding="utf-8"))
    except json.JSONDecodeError as exc:
        raise SystemExit(f"error: invalid JSON in {path}: {exc}") from exc
    return validate_config(raw, path), str(path)


def compiler_sources() -> list[str]:
    core = sorted((ROOT_DIR / "compiler" / "core").glob("*.c"))
    cli = sorted((ROOT_DIR / "compiler" / "cli").glob("*.c"))
    return [str(p) for p in core + cli]


def build_compiler(spec: dict[str, Any], work_dir: Path) -> BuildResult:
    name = spec["name"]
    driver = spec["driver"]
    cc = spec.get("cc", "")
    flags = list(spec.get("flags", []))
    t0 = time.monotonic()

    if driver == "cmake":
        bdir = work_dir / f"build-{name}"
        if bdir.exists():
            shutil.rmtree(bdir)
        cfg_cmd = ["cmake", "-S", str(ROOT_DIR / "compiler"), "-B", str(bdir)]
        gen = spec.get("generator", "")
        if gen:
            cfg_cmd += ["-G", gen]
        if cc:
            cfg_cmd += [f"-DCMAKE_C_COMPILER={cc}"]
        if flags:
            cfg_cmd += [f"-DCMAKE_C_FLAGS={' '.join(flags)}"]
        cfg_cmd += ["-DCMAKE_BUILD_TYPE=Release"]

        r = run_utf8(cfg_cmd, cwd=ROOT_DIR)
        if r.returncode != 0:
            return BuildResult(name, None, False, time.monotonic() - t0, r.stdout + r.stderr)

        bld_cmd = ["cmake", "--build", str(bdir), "--config", "Release"]
        r2 = run_utf8(bld_cmd, cwd=ROOT_DIR)
        if r2.returncode != 0:
            return BuildResult(name, None, False, time.monotonic() - t0, r2.stdout + r2.stderr)

        candidates = [
            bdir / f"cevc{exe_suffix()}",
            bdir / "Release" / f"cevc{exe_suffix()}",
        ]
        found = next((c for c in candidates if c.exists()), None)
        if found is None:
            return BuildResult(
                name, None, False, time.monotonic() - t0,
                f"cevc binary not found in {candidates}",
            )
        return BuildResult(name, found, True, time.monotonic() - t0)

    if driver == "direct":
        out_bin = work_dir / f"cevc_{name}{exe_suffix()}"
        cmd = [
            cc,
            *flags,
            f"-I{ROOT_DIR / 'compiler' / 'include'}",
            f"-I{ROOT_DIR / 'compiler' / 'core'}",
            f"-I{ROOT_DIR / 'compiler' / 'cli'}",
            *compiler_sources(),
            "-o", str(out_bin),
        ]
        r = run_utf8(cmd, cwd=ROOT_DIR)
        if r.returncode != 0:
            return BuildResult(name, None, False, time.monotonic() - t0, r.stdout + r.stderr)
        return BuildResult(name, out_bin, True, time.monotonic() - t0)

    return BuildResult(name, None, False, 0.0, f"unknown build driver: {driver}")


def collect_ir_corpus() -> list[tuple[str, list[str]]]:
    """Return list of (relative_target, extra_cli_flags) for --emit-ll diffing."""
    items: list[tuple[str, list[str]]] = []

    for p in sorted((ROOT_DIR / "tests" / "e2e" / "lang").glob("*.cev")):
        items.append((p.relative_to(ROOT_DIR).as_posix(), []))

    for p in sorted((ROOT_DIR / "tests" / "e2e" / "compiler").glob("*.cev")):
        extra = ["--freestanding"] if "freestanding" in p.name else []
        items.append((p.relative_to(ROOT_DIR).as_posix(), extra))

    for p in sorted((ROOT_DIR / "tests" / "e2e" / "pkg").iterdir()):
        if p.is_dir():
            items.append((p.relative_to(ROOT_DIR).as_posix(), []))

    for p in sorted((ROOT_DIR / "examples").glob("*.cev")):
        items.append((p.relative_to(ROOT_DIR).as_posix(), []))

    std_dir = ROOT_DIR / "std"
    if std_dir.exists():
        for pkg in sorted(std_dir.iterdir()):
            if pkg.is_dir() and (pkg / "cev.pkg").exists():
                items.append((pkg.relative_to(ROOT_DIR).as_posix(), []))

    return items


def collect_diag_corpus() -> list[tuple[str, list[str]]]:
    """Return list of (relative_target, cli_flags) for exit-code + diag parity."""
    items: list[tuple[str, list[str]]] = []
    for p in sorted((ROOT_DIR / "tests" / "syntax" / "pass").glob("*.cev")):
        items.append((p.relative_to(ROOT_DIR).as_posix(), ["--dump-ast"]))
    for p in sorted((ROOT_DIR / "tests" / "syntax" / "fail").glob("*.cev")):
        items.append((p.relative_to(ROOT_DIR).as_posix(), ["--dump-ast"]))
    for p in sorted((ROOT_DIR / "tests" / "sema" / "fail").glob("*.cev")):
        items.append((p.relative_to(ROOT_DIR).as_posix(), ["--emit-ll"]))
    return items


def norm_text(s: str) -> str:
    return s.replace("\r\n", "\n")


def run_ir_one(
    cevc_bin: Path, target: str, extra: list[str], opt_mode: str, out_dir: Path, tag: str
) -> tuple[int, bytes, str]:
    ll_path = out_dir / f"{tag}.ll"
    cmd = [str(cevc_bin), "--emit-ll", *extra, "-O", opt_mode, target, "-o", str(ll_path)]
    r = run_utf8(cmd, cwd=ROOT_DIR)
    ll_bytes = ll_path.read_bytes() if (r.returncode == 0 and ll_path.exists()) else b""
    if ll_path.exists():
        ll_path.unlink()
    return r.returncode, ll_bytes, norm_text(r.stderr)


def run_diag_one(cevc_bin: Path, target: str, flags: list[str]) -> tuple[int, str, str]:
    cmd = [str(cevc_bin), *flags, target]
    r = run_utf8(cmd, cwd=ROOT_DIR)
    return r.returncode, norm_text(r.stdout), norm_text(r.stderr)


def run_stage1_diff(
    ref: BuildResult, others: list[BuildResult], opt_modes: list[str], jobs: int
) -> Stage1Summary:
    t0 = time.monotonic()
    summary = Stage1Summary()
    if not others:
        summary.elapsed_s = time.monotonic() - t0
        return summary

    ir_corpus = collect_ir_corpus()
    diag_corpus = collect_diag_corpus()

    with tempfile.TemporaryDirectory(prefix="cev_ci_diff_") as tmp:
        tmp_path = Path(tmp)

        def check_ir_item(idx: int, target: str, extra: list[str], mode: str) -> tuple[int, list[DiffFailure]]:
            fails: list[DiffFailure] = []
            ref_rc, ref_ll, ref_err = run_ir_one(ref.bin_path, target, extra, mode, tmp_path, f"r_{idx}")
            comps = 0
            for j, oth in enumerate(others):
                comps += 1
                oth_rc, oth_ll, oth_err = run_ir_one(oth.bin_path, target, extra, mode, tmp_path, f"o_{idx}_{j}")
                if ref_rc != oth_rc:
                    fails.append(DiffFailure(
                        f"{target} [-O {mode}]", ref.name, oth.name,
                        f"exit code mismatch: {ref.name}={ref_rc} vs {oth.name}={oth_rc}",
                    ))
                elif ref_rc == 0 and ref_ll != oth_ll:
                    diff_lines = list(difflib.unified_diff(
                        ref_ll.decode("utf-8", errors="replace").splitlines(),
                        oth_ll.decode("utf-8", errors="replace").splitlines(),
                        fromfile=ref.name, tofile=oth.name, n=2,
                    ))
                    snippet = "\n".join(diff_lines[:24])
                    fails.append(DiffFailure(
                        f"{target} [-O {mode}]", ref.name, oth.name,
                        f"IR byte mismatch ({len(ref_ll)}B vs {len(oth_ll)}B):\n{snippet}",
                    ))
                elif ref_rc != 0 and ref_err != oth_err:
                    fails.append(DiffFailure(
                        f"{target} [-O {mode}]", ref.name, oth.name,
                        f"stderr mismatch on rc={ref_rc}",
                    ))
            return comps, fails

        def check_diag_item(target: str, flags: list[str]) -> tuple[int, list[DiffFailure]]:
            fails: list[DiffFailure] = []
            ref_rc, ref_out, ref_err = run_diag_one(ref.bin_path, target, flags)
            comps = 0
            for oth in others:
                comps += 1
                oth_rc, oth_out, oth_err = run_diag_one(oth.bin_path, target, flags)
                if ref_rc != oth_rc or ref_err != oth_err or (ref_rc == 0 and ref_out != oth_out):
                    fails.append(DiffFailure(
                        f"{target} ({' '.join(flags)})", ref.name, oth.name,
                        f"rc {ref_rc} vs {oth_rc}; stderr equal={ref_err == oth_err}; stdout equal={ref_out == oth_out}",
                    ))
            return comps, fails

        with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
            ir_futs = []
            idx = 0
            for target, extra in ir_corpus:
                for mode in opt_modes:
                    ir_futs.append(pool.submit(check_ir_item, idx, target, extra, mode))
                    idx += 1
            diag_futs = [pool.submit(check_diag_item, t, fl) for t, fl in diag_corpus]

            for fut in ir_futs:
                c, fl = fut.result()
                summary.ir_comparisons += c
                summary.failures.extend(fl)
            for fut in diag_futs:
                c, fl = fut.result()
                summary.neg_comparisons += c
                summary.failures.extend(fl)

    summary.elapsed_s = time.monotonic() - t0
    return summary


def run_stage2_suites(cevc_bin: Path) -> list[SuiteResult]:
    py = sys.executable
    suites = [
        ("syntax", [py, "tests/run_syntax_tests.py", str(cevc_bin)]),
        ("sema", [py, "tests/run_sema_tests.py", str(cevc_bin)]),
        ("runtime", [py, "tests/run_runtime_tests.py"]),
        ("e2e", [py, "tests/run_e2e_tests.py", str(cevc_bin)]),
    ]
    results: list[SuiteResult] = []
    for name, cmd in suites:
        t0 = time.monotonic()
        r = run_utf8(cmd, cwd=ROOT_DIR)
        out = r.stdout + r.stderr
        summary_line = ""
        for line in reversed(out.splitlines()):
            if "Summary:" in line:
                summary_line = line.strip()
                break
        if not summary_line:
            summary_line = f"rc={r.returncode}"
        results.append(SuiteResult(
            name=name,
            ok=(r.returncode == 0),
            summary_line=summary_line,
            elapsed_s=time.monotonic() - t0,
            output=out if r.returncode != 0 else "",
        ))
    return results


def build_sync_tar() -> bytes:
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w:gz") as tf:
        for rel in SYNC_PATHS:
            p = ROOT_DIR / rel
            if not p.exists():
                continue

            def _filter(ti: tarfile.TarInfo) -> tarfile.TarInfo | None:
                parts = Path(ti.name).parts
                if "__pycache__" in parts or "ci-local" in parts:
                    return None
                return ti

            tf.add(p, arcname=rel, filter=_filter)
    return buf.getvalue()


def run_remote_target(target: dict[str, Any], tar_bytes: bytes, ir_only: bool) -> tuple[str, bool, str, float]:
    name = target["name"]
    ssh_host = target["ssh"]
    remote_dir = target["remote_dir"]
    py = target.get("python", "python3")
    t0 = time.monotonic()

    sync_err = ""
    for _ in range(4):
        p = subprocess.run(
            ["ssh", "-o", "ConnectTimeout=10", ssh_host, f"mkdir -p {remote_dir} && cd {remote_dir} && rm -rf {' '.join(SYNC_CLEAN_DIRS)} && tar -xzf - -C ."],
            input=tar_bytes,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
        )
        if p.returncode == 0:
            break
        sync_err = p.stdout.decode("utf-8", errors="replace").strip()
        time.sleep(2)
    else:
        return name, False, f"SSH sync failed after 4 attempts: {sync_err}", time.monotonic() - t0

    flags = "--local-only" + (" --ir-only" if ir_only else "")
    remote_cmd = f"cd {remote_dir} && {py} tools/ci.py {flags}"
    p2 = run_utf8(["ssh", "-o", "ConnectTimeout=10", ssh_host, remote_cmd])
    out = (p2.stdout + ("\n" + p2.stderr if p2.stderr else "")).strip()
    return name, (p2.returncode == 0), out, time.monotonic() - t0


def run_local(cfg: dict[str, Any], cfg_src: str, ir_only: bool, jobs: int) -> tuple[bool, str]:
    t0 = time.monotonic()
    lines: list[str] = []
    host_label = f"{platform.system()} ({platform.machine()})"
    lines.append(f"=== LOCAL CI [{host_label}] config={cfg_src} ===")

    compilers = cfg["compilers"]
    work_dir = ROOT_DIR / "temp" / "ci"
    work_dir.mkdir(parents=True, exist_ok=True)

    built_by_name: dict[str, BuildResult] = {}
    all_ok = True
    for spec in compilers:
        br = build_compiler(spec, work_dir)
        built_by_name[spec["name"]] = br
        status = "OK" if br.ok else "FAIL"
        tags = []
        if spec["baseline"]:
            tags.append("baseline")
        if spec["run_e2e"]:
            tags.append("e2e")
        tag_str = f" [{','.join(tags)}]" if tags else ""
        lines.append(f"  [BUILD {status}] {br.name}{tag_str} ({br.elapsed_s:.1f}s)")
        if not br.ok:
            all_ok = False
            lines.append(br.error.strip()[:1200])

    if not all_ok:
        lines.append(f"=== LOCAL CI FAILED ({time.monotonic() - t0:.1f}s) ===")
        return False, "\n".join(lines)

    ref_spec = next(s for s in compilers if s["baseline"])
    ref_br = built_by_name[ref_spec["name"]]
    other_brs = [built_by_name[s["name"]] for s in compilers if not s["baseline"]]

    s1 = run_stage1_diff(ref_br, other_brs, cfg["opt_modes"], jobs)
    if other_brs:
        other_names = ",".join(b.name for b in other_brs)
        s1_status = "PASS" if not s1.failures else "FAIL"
        lines.append(
            f"  [STAGE1 {s1_status}] baseline={ref_br.name} vs {other_names}: "
            f"IR={s1.ir_comparisons} comparisons, diag={s1.neg_comparisons} comparisons, "
            f"diffs={len(s1.failures)} ({s1.elapsed_s:.1f}s)"
        )
        for fail in s1.failures[:5]:
            lines.append(f"    DIFF {fail.label} ({fail.ref_compiler} vs {fail.other_compiler}): {fail.detail}")
        if s1.failures:
            all_ok = False
    else:
        lines.append("  [STAGE1 SKIP] only 1 compiler configured")

    if all_ok and not ir_only:
        for spec in compilers:
            if not spec["run_e2e"]:
                continue
            br = built_by_name[spec["name"]]
            lines.append(f"  [STAGE2] running full suites with cevc({br.name})")
            for sr in run_stage2_suites(br.bin_path):
                st = "PASS" if sr.ok else "FAIL"
                lines.append(f"    [{st}] {sr.name:8s} {sr.summary_line} ({sr.elapsed_s:.1f}s)")
                if not sr.ok:
                    all_ok = False
                    lines.append(sr.output[-1200:])

    verdict = "PASSED" if all_ok else "FAILED"
    lines.append(f"=== LOCAL CI {verdict} ({time.monotonic() - t0:.1f}s) ===")
    return all_ok, "\n".join(lines)


def main() -> int:
    ap = argparse.ArgumentParser(description="Cev multi-compiler IR diff and full CI runner.")
    ap.add_argument("--config", type=Path, default=None, help="Path to CI JSON config (default: tools/ci-local/ci.json)")
    ap.add_argument("--local-only", action="store_true", help="Run only on the local machine (ignore targets[])")
    ap.add_argument("--ir-only", action="store_true", help="Run only builds + Stage 1 IR/diag diff (skip Stage 2 E2E)")
    ap.add_argument("--jobs", type=int, default=max(2, min(8, os.cpu_count() or 4)), help="Parallel jobs for Stage 1 diff")
    args = ap.parse_args()

    cfg, cfg_src = load_config(args.config)
    targets = [] if args.local_only else list(cfg.get("targets", []))

    t_all = time.monotonic()
    overall_ok = True

    if not targets:
        ok, report = run_local(cfg, cfg_src, args.ir_only, args.jobs)
        print(report)
        return 0 if ok else 1

    tar_bytes = build_sync_tar()
    with concurrent.futures.ThreadPoolExecutor(max_workers=1 + len(targets)) as pool:
        local_fut = pool.submit(run_local, cfg, cfg_src, args.ir_only, args.jobs)
        remote_futs = [
            pool.submit(run_remote_target, tgt, tar_bytes, args.ir_only)
            for tgt in targets
        ]

        local_ok, local_report = local_fut.result()
        print(local_report)
        print()
        if not local_ok:
            overall_ok = False

        for fut in remote_futs:
            rname, rok, rout, rdt = fut.result()
            print(f"--- REMOTE TARGET [{rname}] ({rdt:.1f}s) ---")
            print(rout)
            print()
            if not rok:
                overall_ok = False

    print(f"=== OVERALL CI {'PASSED' if overall_ok else 'FAILED'} ({time.monotonic() - t_all:.1f}s) ===")
    return 0 if overall_ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
