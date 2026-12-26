#!/usr/bin/env python3
"""Read-only Runtime ABI consistency checker across C header, LLVM IR runtime, and compiler.

Verifies:
  1. CEV_RT_ABI_VERSION matches between runtime/cev_rt.h and compiler/include/cev_version.h.
  2. %Cev* LLVM IR struct type declarations match verbatim between runtime/cev_rt.ll and
     compiler/core/rt_abi.h, and compiler/core/codegen_ll.c does not duplicate raw %Cev* = type
     literals.
  3. Exact 64-bit struct sizes and per-field byte offsets computed from LLVM IR types match
     the real C compiler layout of runtime/cev_rt.h (measured via a compiled C probe).
  4. Named CEV_*_IDX_* constants in compiler/core/rt_abi.h match the corresponding C struct
     field offsets.
  5. Every `getelementptr inbounds %Cev...` field index in runtime/cev_rt.ll is in bounds.
"""
from __future__ import annotations

import argparse
import os
import re
import sys
import tempfile
import time
from pathlib import Path

from _test_common import detect_clang, run_cmd, write_json_report

ROOT_DIR = Path(__file__).resolve().parent.parent

LLVM_TYPE_DEF_RE = re.compile(r"(%Cev[A-Za-z0-9_]+)\s*=\s*type\s*\{([^}]+)\}")
ABI_VER_RE = re.compile(r"^\s*#define\s+CEV_RT_ABI_VERSION\s+(\d+)u?\b", re.M)
IDX_MACRO_RE = re.compile(r"^\s*#define\s+(CEV_[A-Z0-9_]+_IDX_[A-Z0-9_]+)\s+(\d+)\b", re.M)
GEP_RE = re.compile(
    r"getelementptr\s+inbounds\s+(%Cev[A-Za-z0-9_]+)\s*,\s*ptr\s+[^,]+,\s*i32\s+0((?:\s*,\s*i32\s+\d+)+)"
)

# Authoritative mapping: (C struct name, LLVM type name, list of (C field name, LLVM field idx, optional rt_abi.h macro))
ABI_FIELD_MAP: list[tuple[str, str, list[tuple[str, int, str | None]]]] = [
    (
        "CevSqe",
        "%CevSqe",
        [
            ("opcode", 0, "CEV_SQE_IDX_OPCODE"),
            ("flags", 1, "CEV_SQE_IDX_FLAGS"),
            ("slot", 2, "CEV_SQE_IDX_SLOT"),
            ("kind", 3, "CEV_SQE_IDX_KIND"),
            ("target", 4, "CEV_SQE_IDX_TARGET"),
            ("user_data", 5, "CEV_SQE_IDX_USER_DATA"),
            ("aux", 6, "CEV_SQE_IDX_AUX"),
            ("args", 7, "CEV_SQE_IDX_ARGS"),
        ],
    ),
    (
        "CevCqe",
        "%CevCqe",
        [
            ("user_data", 0, "CEV_CQE_IDX_USER_DATA"),
            ("tag", 1, "CEV_CQE_IDX_TAG"),
            ("flags", 2, "CEV_CQE_IDX_FLAGS"),
            ("slot", 3, "CEV_CQE_IDX_SLOT"),
            ("payload", 4, "CEV_CQE_IDX_PAYLOAD"),
        ],
    ),
    (
        "CevFrameHdr",
        "%CevFrameHdr",
        [
            ("step_fn", 0, "CEV_FRAME_HDR_IDX_STEP_FN"),
            ("parent", 1, "CEV_FRAME_HDR_IDX_PARENT"),
            ("next_ready", 2, "CEV_FRAME_HDR_IDX_NEXT_READY"),
            ("ip", 3, "CEV_FRAME_HDR_IDX_IP"),
            ("size_class", 4, "CEV_FRAME_HDR_IDX_SIZE_CLASS"),
            ("flags", 5, "CEV_FRAME_HDR_IDX_FLAGS"),
            ("parent_slot", 6, "CEV_FRAME_HDR_IDX_PARENT_SLOT"),
            ("inbox", 7, "CEV_FRAME_HDR_IDX_INBOX"),
        ],
    ),
    (
        "CevMboxNode",
        "%CevMboxNode",
        [
            ("mbox_next", 0, None),
            ("reserved0", 1, None),
            ("freelist_next", 2, None),
            ("reserved1", 3, None),
            ("size_class", 4, None),
            ("flags", 5, None),
            ("reserved2", 6, None),
            ("cqe", 7, None),
        ],
    ),
    (
        "CevReentrantHdr",
        "%CevReentrantHdr",
        [
            ("mbox_head", 0, None),
            ("local_queue", 1, None),
            ("reserved", 2, None),
        ],
    ),
    (
        "CevRing",
        "%CevRing",
        [
            ("slots", 0, None),
            ("seqs", 1, None),
            ("mask", 2, None),
            ("elem_size", 3, None),
            ("enqueue_pos", 4, None),
            ("pad0", 5, None),
            ("dequeue_pos", 6, None),
            ("pad1", 7, None),
        ],
    ),
    (
        "CevWorker",
        "%CevWorker",
        [
            ("rt", 0, "CEV_WORKER_IDX_RT"),
            ("worker_id", 1, "CEV_WORKER_IDX_WORKER_ID"),
            ("cq_budget_rem", 2, "CEV_WORKER_IDX_CQ_BUDGET_REM"),
            ("freelists", 3, "CEV_WORKER_IDX_FREELISTS"),
            ("slice_budget", 4, "CEV_WORKER_IDX_SLICE_BUDGET"),
            ("is_dedicated", 5, "CEV_WORKER_IDX_IS_DEDICATED"),
            ("deadline_ticks", 6, "CEV_WORKER_IDX_DEADLINE_TICKS"),
            ("frames_allocated", 7, "CEV_WORKER_IDX_FRAMES_ALLOCATED"),
            ("frames_freed", 8, "CEV_WORKER_IDX_FRAMES_FREED"),
            ("steps_executed", 9, "CEV_WORKER_IDX_STEPS_EXECUTED"),
            ("sqes_pushed", 10, "CEV_WORKER_IDX_SQES_PUSHED"),
            ("cqes_pushed", 11, "CEV_WORKER_IDX_CQES_PUSHED"),
            ("preemptions", 12, "CEV_WORKER_IDX_PREEMPTIONS"),
            ("scratch_sqe", 13, "CEV_WORKER_IDX_SCRATCH_SQE"),
            ("scratch_cqe", 14, "CEV_WORKER_IDX_SCRATCH_CQE"),
            ("fast_calls", 15, "CEV_WORKER_IDX_FAST_CALLS"),
            ("fast_returns", 16, "CEV_WORKER_IDX_FAST_RETURNS"),
            ("fast_yields", 17, "CEV_WORKER_IDX_FAST_YIELDS"),
            ("pad_tail", 18, "CEV_WORKER_IDX_PAD_TAIL"),
        ],
    ),
    (
        "CevRt",
        "%CevRt",
        [
            ("sq", 0, None),
            ("cq", 1, None),
            ("active_tasks", 2, None),
            ("parked_workers", 3, None),
            ("shutdown", 4, None),
            ("overflow_count", 5, None),
            ("num_workers", 6, None),
            ("workers", 7, None),
            ("os_state", 8, None),
            ("root_done", 9, None),
            ("slice_ticks", 10, None),
            ("root_cqe", 11, None),
            ("pad_tail", 12, None),
        ],
    ),
    (
        "CevRtConfig",
        "%CevRtConfig",
        [
            ("num_workers", 0, "CEV_RT_CFG_IDX_NUM_WORKERS"),
            ("sq_capacity", 1, "CEV_RT_CFG_IDX_SQ_CAPACITY"),
            ("cq_capacity", 2, "CEV_RT_CFG_IDX_CQ_CAPACITY"),
            ("timeslice_us", 3, "CEV_RT_CFG_IDX_TIMESLICE_US"),
            ("max_blocking_threads", 4, "CEV_RT_CFG_IDX_MAX_BLOCKING_THREADS"),
            ("worker_stack_size", 5, "CEV_RT_CFG_IDX_WORKER_STACK_SIZE"),
            ("blocking_stack_size", 6, "CEV_RT_CFG_IDX_BLOCKING_STACK_SIZE"),
            ("install_signal_handlers", 7, "CEV_RT_CFG_IDX_INSTALL_SIGNAL_HANDLERS"),
            ("emergency_grace_ms", 8, "CEV_RT_CFG_IDX_EMERGENCY_GRACE_MS"),
            ("max_blocking_hard_cap", 9, "CEV_RT_CFG_IDX_MAX_BLOCKING_HARD_CAP"),
            ("blocking_idle_timeout_ms", 10, "CEV_RT_CFG_IDX_BLOCKING_IDLE_TIMEOUT_MS"),
        ],
    ),
]


def parse_llvm_type_defs(text: str) -> dict[str, list[str]]:
    defs: dict[str, list[str]] = {}
    for m in LLVM_TYPE_DEF_RE.finditer(text):
        name = m.group(1)
        fields = [f.strip() for f in m.group(2).split(",") if f.strip()]
        defs[name] = fields
    return defs


def align_up(v: int, a: int) -> int:
    return (v + a - 1) & ~(a - 1)


def llvm_type_layout(
    ty: str,
    type_defs: dict[str, list[str]],
    cache: dict[str, tuple[int, int, list[int]]],
) -> tuple[int, int, list[int]]:
    """Return (size, align, field_offsets) for a 64-bit LLVM IR type."""
    ty = ty.strip()
    if ty == "ptr":
        return 8, 8, []
    if ty == "i8":
        return 1, 1, []
    if ty == "i16":
        return 2, 2, []
    if ty == "i32":
        return 4, 4, []
    if ty == "i64":
        return 8, 8, []
    arr_m = re.fullmatch(r"\[\s*(\d+)\s*x\s*(.+)\s*\]", ty)
    if arr_m:
        count = int(arr_m.group(1))
        esz, eal, _ = llvm_type_layout(arr_m.group(2), type_defs, cache)
        stride = align_up(esz, eal)
        return stride * count, eal, [i * stride for i in range(count)]
    if ty.startswith("%"):
        if ty in cache:
            return cache[ty]
        if ty not in type_defs:
            raise ValueError(f"Unknown LLVM struct type {ty}")
        offset = 0
        max_align = 1
        offsets: list[int] = []
        for fty in type_defs[ty]:
            fsz, fal, _ = llvm_type_layout(fty, type_defs, cache)
            offset = align_up(offset, fal)
            offsets.append(offset)
            offset += fsz
            if fal > max_align:
                max_align = fal
        total = align_up(offset, max_align)
        cache[ty] = (total, max_align, offsets)
        return cache[ty]
    raise ValueError(f"Unsupported LLVM IR field type: {ty!r}")


def run_c_layout_probe(clang_path: str) -> tuple[dict[str, tuple[int, dict[str, int]]] | None, str | None]:
    """Compile and execute a tiny C11 probe against runtime/cev_rt.h."""
    lines = [
        "#include <stddef.h>",
        "#include <stdio.h>",
        '#include "cev_rt.h"',
        "int main(void) {",
    ]
    for c_struct, _, fields in ABI_FIELD_MAP:
        lines.append(f'    printf("SIZE {c_struct} %zu\\n", sizeof({c_struct}));')
        for c_field, _, _ in fields:
            lines.append(f'    printf("OFF {c_struct} {c_field} %zu\\n", offsetof({c_struct}, {c_field}));')
    lines.append("    return 0;")
    lines.append("}")
    src = "\n".join(lines) + "\n"

    exe_ext = ".exe" if os.name == "nt" else ""
    with tempfile.TemporaryDirectory(prefix="cev_abi_probe_") as td:
        td_path = Path(td)
        c_file = td_path / "probe.c"
        exe_file = td_path / f"probe{exe_ext}"
        c_file.write_text(src, encoding="utf-8", newline="\n")
        comp = run_cmd(
            [
                clang_path,
                "-std=c11",
                "-Wall",
                "-Wextra",
                "-Werror",
                f"-I{ROOT_DIR / 'runtime'}",
                str(c_file),
                "-o",
                str(exe_file),
            ],
            timeout_sec=30.0,
        )
        if comp.timed_out or comp.returncode != 0:
            return None, f"ABI probe compile failed (rc={comp.returncode}): {(comp.stderr or comp.stdout).strip()}"
        run = run_cmd([str(exe_file)], timeout_sec=10.0)
        if run.timed_out or run.returncode != 0:
            return None, f"ABI probe execution failed (rc={run.returncode}): {(run.stderr or run.stdout).strip()}"

        out: dict[str, tuple[int, dict[str, int]]] = {}
        for ln in run.stdout.splitlines():
            parts = ln.strip().split()
            if len(parts) == 3 and parts[0] == "SIZE":
                out[parts[1]] = (int(parts[2]), {})
            elif len(parts) == 4 and parts[0] == "OFF":
                sz, fdict = out[parts[1]]
                fdict[parts[2]] = int(parts[3])
                out[parts[1]] = (sz, fdict)
        return out, None


def check_gep_bounds(ll_text: str, ll_defs: dict[str, list[str]], label: str) -> list[str]:
    errors: list[str] = []
    for lineno, raw in enumerate(ll_text.splitlines(), start=1):
        line = raw.split(";", 1)[0]
        for m in GEP_RE.finditer(line):
            cur_ty = m.group(1)
            idx_strs = re.findall(r"i32\s+(\d+)", m.group(2))
            for idx_s in idx_strs:
                idx = int(idx_s)
                if cur_ty.startswith("%"):
                    fields = ll_defs.get(cur_ty)
                    if fields is None:
                        errors.append(f"{label}:{lineno}: GEP into unknown struct {cur_ty}")
                        break
                    if idx < 0 or idx >= len(fields):
                        errors.append(
                            f"{label}:{lineno}: GEP index {idx} out of bounds for {cur_ty} (len={len(fields)})"
                        )
                        break
                    cur_ty = fields[idx].strip()
                else:
                    arr_m = re.fullmatch(r"\[\s*(\d+)\s*x\s*(.+)\s*\]", cur_ty)
                    if arr_m:
                        bound = int(arr_m.group(1))
                        if idx < 0 or idx >= bound:
                            errors.append(
                                f"{label}:{lineno}: GEP array index {idx} out of bounds for {cur_ty}"
                            )
                            break
                        cur_ty = arr_m.group(2).strip()
                    else:
                        errors.append(
                            f"{label}:{lineno}: GEP indexes into non-aggregate type {cur_ty} with index {idx}"
                        )
                        break
    return errors


def main() -> int:
    ap = argparse.ArgumentParser(description="Verify Runtime ABI consistency across C, LLVM IR, and compiler.")
    ap.add_argument("--cc", default=None, help="Path to clang for compiling the C layout probe")
    ap.add_argument("--no-cc", action="store_true", help="Skip compiled C probe (check static definitions only)")
    ap.add_argument("--json-out", type=Path, default=None, help="Optional path to write JSON report")
    args = ap.parse_args()

    t0 = time.monotonic()
    errors: list[str] = []
    checks_passed = 0

    rt_h_path = ROOT_DIR / "runtime" / "cev_rt.h"
    ver_h_path = ROOT_DIR / "compiler" / "include" / "cev_version.h"
    rt_ll_path = ROOT_DIR / "runtime" / "cev_rt.ll"
    rt_abi_h_path = ROOT_DIR / "compiler" / "core" / "rt_abi.h"
    cg_c_path = ROOT_DIR / "compiler" / "core" / "codegen_ll.c"

    rt_h_txt = rt_h_path.read_text(encoding="utf-8")
    ver_h_txt = ver_h_path.read_text(encoding="utf-8")
    rt_ll_txt = rt_ll_path.read_text(encoding="utf-8")
    rt_abi_h_txt = rt_abi_h_path.read_text(encoding="utf-8")
    cg_c_txt = cg_c_path.read_text(encoding="utf-8")

    # 1. CEV_RT_ABI_VERSION match
    m_rt = ABI_VER_RE.search(rt_h_txt)
    m_ver = ABI_VER_RE.search(ver_h_txt)
    if not m_rt or not m_ver:
        errors.append("Missing CEV_RT_ABI_VERSION in runtime/cev_rt.h or compiler/include/cev_version.h")
    elif int(m_rt.group(1)) != int(m_ver.group(1)):
        errors.append(
            f"CEV_RT_ABI_VERSION mismatch: runtime/cev_rt.h={m_rt.group(1)} vs cev_version.h={m_ver.group(1)}"
        )
    else:
        checks_passed += 1
        print(f"[PASS] CEV_RT_ABI_VERSION == {m_rt.group(1)} across runtime/cev_rt.h and compiler/include/cev_version.h")

    # 2. Parse LLVM struct definitions in runtime/cev_rt.ll and compiler/core/rt_abi.h
    ll_defs = parse_llvm_type_defs(rt_ll_txt)
    abi_defs = parse_llvm_type_defs(rt_abi_h_txt)
    cg_raw_defs = parse_llvm_type_defs(cg_c_txt)
    if cg_raw_defs:
        errors.append(
            f"compiler/core/codegen_ll.c contains raw %Cev* = type literals ({sorted(cg_raw_defs.keys())}); "
            "must use CEV_RT_LLVM_TYPES_IR from compiler/core/rt_abi.h"
        )
    else:
        checks_passed += 1
        print("[PASS] codegen_ll.c delegates %Cev* LLVM types to compiler/core/rt_abi.h")

    shared_types = sorted(set(ll_defs.keys()) & set(abi_defs.keys()))
    if len(shared_types) < 6:
        errors.append(f"Expected >= 6 shared %Cev* types between cev_rt.ll and rt_abi.h, found {shared_types}")
    for ty in shared_types:
        if ll_defs[ty] != abi_defs[ty]:
            errors.append(
                f"LLVM type definition mismatch for {ty}:\n"
                f"  runtime/cev_rt.ll:      {ll_defs[ty]}\n"
                f"  compiler/core/rt_abi.h: {abi_defs[ty]}"
            )
        else:
            checks_passed += 1
    if not any("LLVM type definition mismatch" in e for e in errors):
        print(f"[PASS] {len(shared_types)} shared LLVM %Cev* struct definitions match between cev_rt.ll and rt_abi.h")

    # Merge definitions (rt_abi.h has %CevRtConfig, cev_rt.ll has %CevMboxNode & %CevReentrantHdr)
    merged_defs = dict(ll_defs)
    merged_defs.update(abi_defs)

    # 3. Verify named index macros in compiler/core/rt_abi.h
    macros = {m.group(1): int(m.group(2)) for m in IDX_MACRO_RE.finditer(rt_abi_h_txt)}
    macro_ok = True
    for _, ll_ty, fields in ABI_FIELD_MAP:
        for c_field, want_idx, macro_name in fields:
            if macro_name is None:
                continue
            got = macros.get(macro_name)
            if got != want_idx:
                errors.append(f"rt_abi.h macro {macro_name} expected {want_idx} ({ll_ty}.{c_field}), got {got}")
                macro_ok = False
            else:
                checks_passed += 1
    if macro_ok:
        print(f"[PASS] All {len(macros)} CEV_*_IDX_* macros in compiler/core/rt_abi.h match ABI table")

    # 4. Compiled C probe verifying sizeof and every field offsetof against LLVM IR layout
    if not args.no_cc:
        clang = detect_clang(args.cc)
        if not clang:
            errors.append("clang not found for C ABI layout probe; pass --cc <clang> or --no-cc")
        else:
            probe_data, probe_err = run_c_layout_probe(clang)
            if probe_err is not None or probe_data is None:
                errors.append(probe_err or "ABI probe returned empty data")
            else:
                layout_cache: dict[str, tuple[int, int, list[int]]] = {}
                probe_ok = True
                for c_struct, ll_ty, fields in ABI_FIELD_MAP:
                    ll_sz, _, ll_offs = llvm_type_layout(ll_ty, merged_defs, layout_cache)
                    c_sz, c_offs = probe_data[c_struct]
                    if ll_sz != c_sz:
                        errors.append(f"sizeof mismatch for {c_struct}/{ll_ty}: C={c_sz} vs LLVM={ll_sz}")
                        probe_ok = False
                    else:
                        checks_passed += 1
                    for c_field, idx, _ in fields:
                        if idx >= len(ll_offs):
                            errors.append(f"{ll_ty} missing field index {idx} for C field {c_struct}.{c_field}")
                            probe_ok = False
                            continue
                        if ll_offs[idx] != c_offs[c_field]:
                            errors.append(
                                f"offset mismatch for {c_struct}.{c_field} ({ll_ty}[{idx}]): "
                                f"C={c_offs[c_field]} vs LLVM={ll_offs[idx]}"
                            )
                            probe_ok = False
                        else:
                            checks_passed += 1
                if probe_ok:
                    print(f"[PASS] C sizeof/offsetof matches LLVM IR layout across all {len(ABI_FIELD_MAP)} runtime ABI structs")

    # 5. GEP index bounds check in runtime/cev_rt.ll
    gep_errs = check_gep_bounds(rt_ll_txt, ll_defs, "runtime/cev_rt.ll")
    if gep_errs:
        errors.extend(gep_errs)
    else:
        checks_passed += 1
        print("[PASS] All %Cev* GEP field indices in runtime/cev_rt.ll are in bounds")

    if errors:
        for e in errors:
            print(f"[FAIL] {e}", file=sys.stderr)
    total = checks_passed + len(errors)
    print(f"\nSummary: {checks_passed}/{total} runtime ABI checks passed ({len(errors)} failed)")
    write_json_report(
        args.json_out,
        {
            "suite": "rt_abi",
            "total": total,
            "passed": checks_passed,
            "failed": len(errors),
            "elapsed_s": round(time.monotonic() - t0, 3),
            "errors": errors,
        },
    )
    return 0 if not errors else 1


if __name__ == "__main__":
    raise SystemExit(main())
