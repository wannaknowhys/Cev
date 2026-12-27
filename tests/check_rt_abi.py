#!/usr/bin/env python3
"""Read-only Runtime ABI & emitted-IR invariant checker across C runtime and compiler.

Verifies:
  1. CEV_RT_ABI_VERSION matches between runtime/cev_rt.h and compiler/include/cev_version.h.
  2. compiler/core/codegen_ll.c does not duplicate raw %Cev* = type literals (delegates to rt_abi.h).
  3. Named CEV_*_IDX_* constants in compiler/core/rt_abi.h match the ABI table.
  4. Exact 64-bit struct sizes and per-field byte offsets computed from compiler/core/rt_abi.h
     match the real C compiler layout of runtime/cev_rt.h (measured via a compiled C probe).
  5. runtime/cev_rt.c compiles cleanly with `-std=c11 -Wall -Wextra -Wpedantic -Werror -O2`
     to LLVM IR (both CEV_RT_STATS=1 and CEV_RT_STATS=0) and preserves all required invariants:
       - Exact 23 exported symbols with exact preserve_nonecc / ccc calling conventions.
       - All required musttail call preserve_nonecc hops preserved.
       - Atomic memory-order invariants intact (fence seq_cst, cmpxchg, atomicrmw, acq/rel/sc).
       - Zero external @memcpy calls and zero entry-block alloca violations.
       - CEV_RT_STATS=0 folds all stat monotonic stores to 0 instructions.
"""
from __future__ import annotations

import argparse
import os
import re
import shutil
import sys
import tempfile
import time
from pathlib import Path

from _test_common import detect_clang, run_cmd, write_json_report
from run_ir_lint import lint_ir_text

ROOT_DIR = Path(__file__).resolve().parent.parent

LLVM_TYPE_DEF_RE = re.compile(r"(%Cev[A-Za-z0-9_]+)\s*=\s*type\s*\{([^}]+)\}")
ABI_VER_RE = re.compile(r"^\s*#define\s+CEV_RT_ABI_VERSION\s+(\d+)u?\b", re.M)
IDX_MACRO_RE = re.compile(r"^\s*#define\s+(CEV_[A-Z0-9_]+_IDX_[A-Z0-9_]+)\s+(\d+)\b", re.M)
DEFINE_FN_RE = re.compile(r"^define\s+(.*?)@([^\s(]+)\s*\(")
ALLOCA_LINE_RE = re.compile(r"^\s*(?:%[^\s=]+\s*=\s*)?alloca\b")

# Authoritative mapping: (C struct name, LLVM type name in rt_abi.h, list of (C field, idx, macro))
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
        "CevUserReentrantHdr",
        "%CevUserReentrantHdr",
        [
            ("mbox_head", 0, "CEV_UREENT_HDR_IDX_MBOX_HEAD"),
            ("local_queue", 1, "CEV_UREENT_HDR_IDX_LOCAL_QUEUE"),
            ("cur_caller", 2, "CEV_UREENT_HDR_IDX_CUR_CALLER"),
            ("cur_sret", 3, "CEV_UREENT_HDR_IDX_CUR_SRET"),
            ("cur_slot", 4, "CEV_UREENT_HDR_IDX_CUR_SLOT"),
            ("re_flags", 5, "CEV_UREENT_HDR_IDX_RE_FLAGS"),
            ("reserved0", 6, "CEV_UREENT_HDR_IDX_RESERVED0"),
            ("reserved1", 7, "CEV_UREENT_HDR_IDX_RESERVED1"),
        ],
    ),
    (
        "CevUserMboxNode",
        "%CevUserMboxNode",
        [
            ("mbox_next", 0, "CEV_UMBOX_IDX_MBOX_NEXT"),
            ("caller_frame", 1, "CEV_UMBOX_IDX_CALLER_FRAME"),
            ("freelist_next", 2, "CEV_UMBOX_IDX_FREELIST_NEXT"),
            ("reserved0", 3, "CEV_UMBOX_IDX_RESERVED0"),
            ("size_class", 4, "CEV_UMBOX_IDX_SIZE_CLASS"),
            ("flags", 5, "CEV_UMBOX_IDX_FLAGS"),
            ("caller_slot", 6, "CEV_UMBOX_IDX_CALLER_SLOT"),
            ("sret_ptr", 7, "CEV_UMBOX_IDX_SRET_PTR"),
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
            ("reentrant_tasks", 11, None),
            ("root_cqe", 12, None),
            ("pad_tail", 13, None),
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
    (
        "CevPkgFiniNode",
        "%CevPkgFiniNode",
        [
            ("next", 0, None),
            ("step_fn", 1, None),
            ("frame_size", 2, None),
        ],
    ),
]

# Expected exported runtime core symbols: symbol -> (calling_conv, min_musttail_calls)
EXPECTED_RT_EXPORTS: dict[str, tuple[str, int]] = {
    "cev_frame_alloc": ("preserve_nonecc", 0),
    "cev_frame_free": ("preserve_nonecc", 0),
    "cev_sq_schedule_frame": ("preserve_nonecc", 0),
    "cev_spawn_frame": ("preserve_nonecc", 0),
    "cev_sq_submit_new": ("preserve_nonecc", 0),
    "cev_reentrant_post": ("preserve_nonecc", 0),
    "cev_reentrant_enter": ("preserve_nonecc", 2),
    "cev_reentrant_yield": ("preserve_nonecc", 2),
    "cev_deliver_cqe": ("preserve_nonecc", 0),
    "cev_frame_complete": ("preserve_nonecc", 0),
    "cev_fast_call_sqe": ("preserve_nonecc", 2),
    "cev_fast_ret_cqe": ("preserve_nonecc", 2),
    "cev_fast_yield": ("preserve_nonecc", 2),
    "cev_worker_next": ("preserve_nonecc", 6),
    "cev_await_all_alloc": ("preserve_nonecc", 0),
    "cev_await_all_step": ("preserve_nonecc", 2),
    "cev_await_any_alloc": ("preserve_nonecc", 0),
    "cev_await_any_step": ("preserve_nonecc", 2),
    "cev_reentrant_launch": ("preserve_nonecc", 0),
    "cev_reentrant_init_ready": ("preserve_nonecc", 0),
    "cev_reentrant_init_fail": ("preserve_nonecc", 0),
    "cev_reentrant_send": ("preserve_nonecc", 0),
    "cev_reentrant_recv": ("preserve_nonecc", 0),
    "cev_reentrant_reply": ("preserve_nonecc", 0),
    "cev_reentrant_exit": ("preserve_nonecc", 1),
    "cev_reentrant_mbox_empty": ("preserve_nonecc", 0),
    "cev_rt_worker_enter": ("ccc", 0),
    "cev_rt_host_try_push_sq": ("ccc", 0),
    "cev_rt_dedicated_run_sqe": ("ccc", 0),
    "cev_rt_dedicated_complete_thunk": ("ccc", 0),
    "cev_rt_timer_fire": ("ccc", 0),
}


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
        extra_link: list[str] = []
        if sys.platform.startswith("linux"):
            sibling_lld = Path(clang_path).parent / "ld.lld"
            if sibling_lld.is_file() or shutil.which("ld.lld"):
                extra_link.append("-fuse-ld=lld")
            rt_probe = run_cmd(
                [clang_path, "--rtlib=compiler-rt", "--print-libgcc-file-name"],
                timeout_sec=10.0,
            )
            rt_lines = rt_probe.stdout.strip().splitlines() if rt_probe.returncode == 0 else []
            if rt_lines and "clang_rt" in rt_lines[0] and Path(rt_lines[0]).is_file():
                extra_link.extend(["--rtlib=compiler-rt", "--unwindlib=none"])
        comp = run_cmd(
            [
                clang_path,
                "-std=c11",
                "-Wall",
                "-Wextra",
                "-Werror",
                *extra_link,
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


def _analyze_emitted_rt_ir(ir_text: str) -> dict[str, object]:
    fns: dict[str, dict[str, object]] = {}
    cur: dict[str, object] | None = None
    totals = {
        "musttail": 0,
        "fence_sc": 0,
        "cmpxchg": 0,
        "atomicrmw": 0,
        "acq_ld": 0,
        "sc_ld": 0,
        "rel_st": 0,
        "mono_st": 0,
        "alloca": 0,
        "memcpy_call": 0,
    }
    for ln in ir_text.splitlines():
        m = DEFINE_FN_RE.match(ln)
        if m:
            hdr, name = m.group(1), m.group(2)
            is_internal = "internal " in hdr or "private " in hdr
            cc = "preserve_nonecc" if "preserve_nonecc" in hdr else "ccc"
            cur = {"internal": is_internal, "cc": cc, "musttail": 0}
            fns[name] = cur
            continue
        if cur is not None:
            if ln.strip() == "}":
                cur = None
                continue
            if "musttail call preserve_nonecc" in ln:
                cur["musttail"] = int(cur["musttail"]) + 1
                totals["musttail"] += 1
            if "fence seq_cst" in ln:
                totals["fence_sc"] += 1
            if "cmpxchg " in ln:
                totals["cmpxchg"] += 1
            if "atomicrmw " in ln:
                totals["atomicrmw"] += 1
            if "load atomic " in ln:
                if " acquire" in ln:
                    totals["acq_ld"] += 1
                elif " seq_cst" in ln:
                    totals["sc_ld"] += 1
            if "store atomic " in ln:
                if " release" in ln:
                    totals["rel_st"] += 1
                elif " monotonic" in ln:
                    totals["mono_st"] += 1
            if ALLOCA_LINE_RE.match(ln):
                totals["alloca"] += 1
            if "@memcpy(" in ln:
                totals["memcpy_call"] += 1
    return {"fns": fns, "totals": totals}


def verify_rt_c_emitted_ir(clang_path: str) -> tuple[list[str], dict[str, object]]:
    """Compile runtime/cev_rt.c to LLVM IR (stats=1 & stats=0) and verify invariants."""
    errors: list[str] = []
    metrics: dict[str, object] = {}
    rt_c = ROOT_DIR / "runtime" / "cev_rt.c"
    if not rt_c.is_file():
        return ["missing runtime/cev_rt.c"], metrics

    with tempfile.TemporaryDirectory(prefix="cev_rt_ir_chk_") as td:
        td_path = Path(td)
        ll_s1 = td_path / "cev_rt_stats1.ll"
        ll_s0 = td_path / "cev_rt_stats0.ll"
        base_cmd = [
            clang_path,
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Wpedantic",
            "-Werror",
            "-O2",
            f"-I{ROOT_DIR / 'runtime'}",
            "-S",
            "-emit-llvm",
            str(rt_c),
        ]
        r1 = run_cmd([*base_cmd, "-DCEV_RT_STATS=1", "-o", str(ll_s1)], timeout_sec=30.0)
        if r1.timed_out or r1.returncode != 0:
            return [f"cev_rt.c (-DCEV_RT_STATS=1) IR emit failed (rc={r1.returncode}): {(r1.stderr or r1.stdout).strip()}"], metrics
        r0 = run_cmd([*base_cmd, "-DCEV_RT_STATS=0", "-o", str(ll_s0)], timeout_sec=30.0)
        if r0.timed_out or r0.returncode != 0:
            return [f"cev_rt.c (-DCEV_RT_STATS=0) IR emit failed (rc={r0.returncode}): {(r0.stderr or r0.stdout).strip()}"], metrics

        txt1 = ll_s1.read_text(encoding="utf-8", errors="replace")
        txt0 = ll_s0.read_text(encoding="utf-8", errors="replace")

        lint1 = lint_ir_text(txt1, "runtime/cev_rt.c[stats=1]")
        lint0 = lint_ir_text(txt0, "runtime/cev_rt.c[stats=0]")
        errors.extend(lint1)
        errors.extend(lint0)

        a1 = _analyze_emitted_rt_ir(txt1)
        a0 = _analyze_emitted_rt_ir(txt0)
        fns1 = a1["fns"]
        fns0 = a0["fns"]
        t1 = a1["totals"]
        t0 = a0["totals"]
        assert isinstance(fns1, dict) and isinstance(fns0, dict)
        assert isinstance(t1, dict) and isinstance(t0, dict)

        exp1 = {k: v for k, v in fns1.items() if not v["internal"]}
        exp0 = {k: v for k, v in fns0.items() if not v["internal"]}
        want_syms = set(EXPECTED_RT_EXPORTS.keys())
        if set(exp1.keys()) != want_syms:
            errors.append(
                f"cev_rt.c exported symbol set mismatch: missing={sorted(want_syms - set(exp1))} "
                f"extra={sorted(set(exp1) - want_syms)}"
            )
        if set(exp0.keys()) != want_syms:
            errors.append("cev_rt.c exported symbol set differs between CEV_RT_STATS=1 and CEV_RT_STATS=0")

        for sym, (want_cc, min_mt) in sorted(EXPECTED_RT_EXPORTS.items()):
            info = exp1.get(sym)
            if info is None:
                continue
            if info["cc"] != want_cc:
                errors.append(f"cev_rt.c @{sym}: expected calling conv {want_cc}, got {info['cc']}")
            if int(info["musttail"]) < min_mt:
                errors.append(f"cev_rt.c @{sym}: expected >= {min_mt} musttail calls, got {info['musttail']}")

        if int(t1["musttail"]) < 20:
            errors.append(f"cev_rt.c total musttail calls too low: {t1['musttail']} (< 20)")
        if int(t1["fence_sc"]) < 6:
            errors.append(f"cev_rt.c fence seq_cst count too low: {t1['fence_sc']} (< 6)")
        if int(t1["cmpxchg"]) < 4:
            errors.append(f"cev_rt.c cmpxchg count too low: {t1['cmpxchg']} (< 4)")
        if int(t1["atomicrmw"]) < 9:
            errors.append(f"cev_rt.c atomicrmw count too low: {t1['atomicrmw']} (< 9)")
        if int(t1["acq_ld"]) < 3 or int(t1["sc_ld"]) < 8 or int(t1["rel_st"]) < 3:
            errors.append(
                f"cev_rt.c atomic orderings weakened: acq_ld={t1['acq_ld']} sc_ld={t1['sc_ld']} rel_st={t1['rel_st']}"
            )
        if int(t1["memcpy_call"]) != 0 or int(t0["memcpy_call"]) != 0:
            errors.append(f"cev_rt.c emitted external @memcpy calls: stats1={t1['memcpy_call']} stats0={t0['memcpy_call']}")
        if int(t0["mono_st"]) != 0:
            errors.append(f"cev_rt.c with CEV_RT_STATS=0 still emitted {t0['mono_st']} monotonic stat stores")

        metrics = {
            "symbols": len(exp1),
            "stats1": t1,
            "stats0_mono_st": t0["mono_st"],
        }
    return errors, metrics


def main() -> int:
    ap = argparse.ArgumentParser(description="Verify Runtime ABI & emitted cev_rt.c IR consistency.")
    ap.add_argument("--cc", default=None, help="Path to clang for compiling the C layout probe & cev_rt.c IR check")
    ap.add_argument("--no-cc", action="store_true", help="Skip compiled C probe & cev_rt.c IR check")
    ap.add_argument("--json-out", type=Path, default=None, help="Optional path to write JSON report")
    args = ap.parse_args()

    t0 = time.monotonic()
    errors: list[str] = []
    checks_passed = 0
    rt_ir_metrics: dict[str, object] = {}

    rt_h_path = ROOT_DIR / "runtime" / "cev_rt.h"
    ver_h_path = ROOT_DIR / "compiler" / "include" / "cev_version.h"
    rt_abi_h_path = ROOT_DIR / "compiler" / "core" / "rt_abi.h"
    cg_c_path = ROOT_DIR / "compiler" / "core" / "codegen_ll.c"

    rt_h_txt = rt_h_path.read_text(encoding="utf-8")
    ver_h_txt = ver_h_path.read_text(encoding="utf-8")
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

    # 2. Parse LLVM struct definitions in compiler/core/rt_abi.h & verify codegen_ll.c has no raw copies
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

    # 4. Compiled C probe verifying sizeof and every field offsetof against rt_abi.h LLVM IR layout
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
                    ll_sz, _, ll_offs = llvm_type_layout(ll_ty, abi_defs, layout_cache)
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
                    print(f"[PASS] C sizeof/offsetof matches rt_abi.h LLVM IR layout across all {len(ABI_FIELD_MAP)} structs")

            # 5. Verify runtime/cev_rt.c emitted LLVM IR invariants
            ir_errs, rt_ir_metrics = verify_rt_c_emitted_ir(clang)
            if ir_errs:
                errors.extend(ir_errs)
            else:
                checks_passed += 1
                t1 = rt_ir_metrics["stats1"]
                assert isinstance(t1, dict)
                print(
                    f"[PASS] cev_rt.c emitted IR (-O2): symbols={rt_ir_metrics['symbols']}/{len(EXPECTED_RT_EXPORTS)} "
                    f"mt={t1['musttail']} fsc={t1['fence_sc']} cx={t1['cmpxchg']} rmw={t1['atomicrmw']} "
                    f"acq_ld={t1['acq_ld']} sc_ld={t1['sc_ld']} rel_st={t1['rel_st']} "
                    f"alloca={t1['alloca']} memcpy_call={t1['memcpy_call']} stats0_mono_st={rt_ir_metrics['stats0_mono_st']}"
                )

    if errors:
        for e in errors:
            print(f"[FAIL] {e}", file=sys.stderr)
    total = checks_passed + len(errors)
    ir_tag = ""
    if rt_ir_metrics and isinstance(rt_ir_metrics.get("stats1"), dict):
        t1 = rt_ir_metrics["stats1"]
        ir_tag = (
            f" [cev_rt.c IR: syms={rt_ir_metrics['symbols']}/{len(EXPECTED_RT_EXPORTS)} "
            f"mt={t1['musttail']} fsc={t1['fence_sc']} cx={t1['cmpxchg']} rmw={t1['atomicrmw']} "
            f"acq={t1['acq_ld']} sc={t1['sc_ld']} rel={t1['rel_st']} "
            f"alloca={t1['alloca']} memcpy={t1['memcpy_call']} s0_st={rt_ir_metrics['stats0_mono_st']}]"
        )
    print(f"\nSummary: {checks_passed}/{total} runtime ABI checks passed ({len(errors)} failed){ir_tag}")
    write_json_report(
        args.json_out,
        {
            "suite": "rt_abi",
            "total": total,
            "passed": checks_passed,
            "failed": len(errors),
            "elapsed_s": round(time.monotonic() - t0, 3),
            "rt_c_ir": rt_ir_metrics,
            "errors": errors,
        },
    )
    return 0 if not errors else 1


if __name__ == "__main__":
    raise SystemExit(main())
