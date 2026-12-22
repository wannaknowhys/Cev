#!/usr/bin/env python3
"""Compile and execute Cev end-to-end tests via cevc."""
from __future__ import annotations

import os
import subprocess
import sys
from pathlib import Path


def main() -> int:
    if len(sys.argv) < 2 or len(sys.argv) > 3:
        print("Usage: run_e2e_tests.py <path-to-cevc> [cc-path]", file=sys.stderr)
        return 2

    cevc_path = Path(sys.argv[1]).resolve()
    cc_path = sys.argv[2] if len(sys.argv) == 3 else None
    if not cevc_path.is_file():
        print(f"cevc executable not found: {cevc_path}", file=sys.stderr)
        return 2

    repo_root = Path(__file__).resolve().parent.parent
    out_dir = repo_root / "temp" / "e2e"
    out_dir.mkdir(parents=True, exist_ok=True)
    exe_ext = ".exe" if os.name == "nt" else ""

    cases = [
        {
            "file": repo_root / "examples" / "hello.cev",
            "expect_rc": 0,
            "expect_stdout": "Hello, Cev!\n",
        },
        {
            "file": repo_root / "tests" / "e2e" / "01_fn_arith_control.cev",
            "expect_rc": 0,
            "expect_stdout": (
                "wrap_u: 4 sat_u: 255 sat_sub: 0\n"
                "wrap_i: -128 sat_mul: 127\n"
                "acc: 6 picked: 100 neg: -100 bnot0: -1 sz: 4\n"
            ),
        },
        {
            "file": repo_root / "tests" / "e2e" / "02_pointers_arrays_const.cev",
            "expect_rc": 0,
            "expect_stdout": (
                "arr: 11 22\n"
                "x: 42 read_const: 42\n"
                "read_pp: 42\n"
            ),
        },
        {
            "file": repo_root / "tests" / "e2e" / "03_defer_order.cev",
            "expect_rc": 0,
            "expect_stdout": (
                "blk-body\n"
                "blk-defer-2\n"
                "blk-defer-1\n"
                "fn-defer-1\n"
                "fn-defer-2\n"
                "ret: 77 after: 99\n"
            ),
        },
        {
            "file": repo_root / "tests" / "e2e" / "04_main_exit_code.cev",
            "expect_rc": 42,
            "expect_stdout": "exit42\n",
        },
        {
            "file": repo_root / "tests" / "e2e" / "05_overflow_trap.cev",
            "expect_nonzero": True,
            "expect_stderr_sub": "integer overflow",
        },
        {
            "file": repo_root / "tests" / "e2e" / "06_struct_const_and_typedef.cev",
            "expect_rc": 0,
            "expect_stdout": (
                "vec: 8 10\n"
                "nodes: 1 99\n"
            ),
        },
        {
            "file": repo_root / "tests" / "e2e" / "07_array_lit_and_len.cev",
            "expect_rc": 0,
            "expect_stdout": (
                "bytes: 1 3 len: 3\n"
                "nums: 40 60 lit_len: 4\n"
                "str_len: 5 6\n"
            ),
        },
        {
            "file": repo_root / "tests" / "e2e" / "08_labels_break_continue_defer.cev",
            "expect_rc": 0,
            "expect_stdout": (
                "dddd\n"
                "blk-defer\n"
                "sum: 4 rc: 1 2 picked: 104\n"
            ),
        },
        {
            "file": repo_root / "tests" / "e2e" / "09_null_char_escapes_radix_ptr.cev",
            "expect_rc": 0,
            "expect_stdout": (
                "null_chk: true true true true\n"
                "chars: 65 1 10 65 true\n"
                "str: AB 3 97 0 98 0\n"
                "radix: 165 493\n"
                "ptr: 77 8\n"
            ),
        },
        {
            "file": repo_root / "tests" / "e2e" / "10_compound_assign_single_eval.cev",
            "expect_rc": 0,
            "expect_stdout": (
                "single: 1 11 2\n"
                "ops: 1 5\n"
                "wrap_sat_f: 4 255 0 4\n"
            ),
        },
        {
            "file": repo_root / "tests" / "e2e" / "11_enum_tagged_union_switch.cev",
            "expect_rc": 0,
            "expect_stdout": (
                "color: true true 2 1\n"
                "shape: 48 75 40 10 1 1\n"
            ),
        },
        {
            "file": repo_root / "tests" / "e2e" / "12_switch_int_char_loop_break.cev",
            "expect_rc": 0,
            "expect_stdout": (
                "ch: 1 2 3\n"
                "int: 99 10 0\n"
                "stop-defer acc: 6 i: 3\n"
            ),
        },
        {
            "file": repo_root / "tests" / "e2e" / "13_sync_fn_yield_and_fastpath.cev",
            "expect_rc": 0,
            "expect_stdout": (
                "sync: 55 42 42\n"
                "track2: 55 5 35 cev-ir\n"
                "order:12 sum: 30 fp: 13\n"
                "yield: 5000\n"
            ),
        },
        {
            "name": "05_overflow_trap (ReleaseSafe)",
            "file": repo_root / "tests" / "e2e" / "05_overflow_trap.cev",
            "extra_args": ["-O", "ReleaseSafe"],
            "expect_nonzero": True,
            "expect_stderr_sub": "integer overflow",
        },
        {
            "name": "14_c_ffi_offload_and_qsort",
            "file": repo_root / "tests" / "e2e" / "14_c_ffi_offload_and_qsort.cev",
            "extra_args": ["--link-libc", "--c-src", str(repo_root / "tests" / "e2e" / "14_ffi_helpers.c")],
            "expect_rc": 0,
            "expect_stdout": (
                "ffi: 7 5 42 100\n"
                "sorted: -4 -2 0 1 3 5 7 9\n"
            ),
        },
        {
            "name": "15_mode_require_fnptr (Debug)",
            "file": repo_root / "tests" / "e2e" / "15_mode_require_fnptr_modes.cev",
            "extra_args": ["-O", "Debug"],
            "expect_nonzero": True,
            "expect_stderr_sub": "function requires '@offload' mode",
        },
        {
            "name": "15_mode_require_fnptr (ReleaseSafe)",
            "file": repo_root / "tests" / "e2e" / "15_mode_require_fnptr_modes.cev",
            "extra_args": ["-O", "ReleaseSafe"],
            "expect_nonzero": True,
            "expect_stderr_sub": "function requires '@offload' mode",
        },
        {
            "name": "15_mode_require_fnptr (ReleaseFast)",
            "file": repo_root / "tests" / "e2e" / "15_mode_require_fnptr_modes.cev",
            "extra_args": ["-O", "ReleaseFast"],
            "expect_rc": 0,
            "expect_stdout": "val: 77\n",
        },
        {
            "name": "15_mode_require_fnptr (ReleaseSmall)",
            "file": repo_root / "tests" / "e2e" / "15_mode_require_fnptr_modes.cev",
            "extra_args": ["-O", "ReleaseSmall"],
            "expect_rc": 0,
            "expect_stdout": "val: 77\n",
        },
        {
            "name": "16_track2_frame_shadow_and_compact (Debug)",
            "file": repo_root / "tests" / "e2e" / "16_track2_frame_shadow_and_compact.cev",
            "extra_args": ["-O", "Debug", "--link-libc", "--c-src", str(repo_root / "tests" / "e2e" / "14_ffi_helpers.c")],
            "expect_rc": 0,
            "expect_stdout": (
                "defer: 7\n"
                "phased: 53 61 363 ret: 63\n"
                "check: 174 25 37 100 72 196 173 15 1434 1234 539 939\n"
            ),
        },
        {
            "name": "16_track2_frame_shadow_and_compact (ReleaseSafe)",
            "file": repo_root / "tests" / "e2e" / "16_track2_frame_shadow_and_compact.cev",
            "extra_args": ["-O", "ReleaseSafe", "--link-libc", "--c-src", str(repo_root / "tests" / "e2e" / "14_ffi_helpers.c")],
            "expect_rc": 0,
            "expect_stdout": (
                "defer: 7\n"
                "phased: 53 61 363 ret: 63\n"
                "check: 174 25 37 100 72 196 173 15 1434 1234 539 939\n"
            ),
        },
        {
            "name": "16_track2_frame_shadow_and_compact (ReleaseFast)",
            "file": repo_root / "tests" / "e2e" / "16_track2_frame_shadow_and_compact.cev",
            "extra_args": ["-O", "ReleaseFast", "--link-libc", "--c-src", str(repo_root / "tests" / "e2e" / "14_ffi_helpers.c")],
            "expect_rc": 0,
            "expect_stdout": (
                "defer: 7\n"
                "phased: 53 61 363 ret: 63\n"
                "check: 174 25 37 100 72 196 173 15 1434 1234 539 939\n"
            ),
        },
        {
            "name": "16_track2_frame_shadow_and_compact (ReleaseSmall)",
            "file": repo_root / "tests" / "e2e" / "16_track2_frame_shadow_and_compact.cev",
            "extra_args": ["-O", "ReleaseSmall", "--link-libc", "--c-src", str(repo_root / "tests" / "e2e" / "14_ffi_helpers.c")],
            "expect_rc": 0,
            "expect_stdout": (
                "defer: 7\n"
                "phased: 53 61 363 ret: 63\n"
                "check: 174 25 37 100 72 196 173 15 1434 1234 539 939\n"
            ),
        },
        {
            "name": "17_mir_cfg_edge_and_budget (Debug)",
            "file": repo_root / "tests" / "e2e" / "17_mir_cfg_edge_and_budget.cev",
            "expect_rc": 0,
            "expect_stdout": "mir_edge: 12352 35 42\n",
        },
        {
            "name": "17_mir_cfg_edge_and_budget (ReleaseFast)",
            "file": repo_root / "tests" / "e2e" / "17_mir_cfg_edge_and_budget.cev",
            "extra_args": ["-O", "ReleaseFast"],
            "expect_rc": 0,
            "expect_stdout": "mir_edge: 12352 35 42\n",
        },
        {
            "name": "19_spawn_concurrency (Debug)",
            "file": repo_root / "tests" / "e2e" / "19_spawn_concurrency.cev",
            "expect_rc": 0,
            "expect_stdout_chars_sorted": "BLLLLLLLLMT",
        },
        {
            "name": "19_spawn_concurrency (ReleaseFast)",
            "file": repo_root / "tests" / "e2e" / "19_spawn_concurrency.cev",
            "extra_args": ["-O", "ReleaseFast"],
            "expect_rc": 0,
            "expect_stdout_chars_sorted": "BLLLLLLLLMT",
        },
        {
            "name": "20_spawn_stress_1000 (Debug)",
            "file": repo_root / "tests" / "e2e" / "20_spawn_stress_1000.cev",
            "expect_rc": 0,
            "expect_stdout": "STRESS_OK\n",
        },
        {
            "name": "20_spawn_stress_1000 (ReleaseFast)",
            "file": repo_root / "tests" / "e2e" / "20_spawn_stress_1000.cev",
            "extra_args": ["-O", "ReleaseFast"],
            "expect_rc": 0,
            "expect_stdout": "STRESS_OK\n",
        },
        {
            "name": "21_await_all_and_any (Debug)",
            "file": repo_root / "tests" / "e2e" / "21_await_all_and_any.cev",
            "expect_rc": 0,
            "expect_stdout": "AWAIT_BASIC_OK\n",
        },
        {
            "name": "21_await_all_and_any (ReleaseFast)",
            "file": repo_root / "tests" / "e2e" / "21_await_all_and_any.cev",
            "extra_args": ["-O", "ReleaseFast"],
            "expect_rc": 0,
            "expect_stdout": "AWAIT_BASIC_OK\n",
        },
        {
            "name": "22_await_all_fib_stress (Debug)",
            "file": repo_root / "tests" / "e2e" / "22_await_all_fib_stress.cev",
            "expect_rc": 0,
            "expect_stdout": "AWAIT_ALL_FIB_OK\n",
        },
        {
            "name": "22_await_all_fib_stress (ReleaseFast)",
            "file": repo_root / "tests" / "e2e" / "22_await_all_fib_stress.cev",
            "extra_args": ["-O", "ReleaseFast"],
            "expect_rc": 0,
            "expect_stdout": "AWAIT_ALL_FIB_OK\n",
        },
        {
            "name": "23_await_any_race_stress (Debug)",
            "file": repo_root / "tests" / "e2e" / "23_await_any_race_stress.cev",
            "expect_rc": 0,
            "expect_stdout": "AWAIT_ANY_RACE_OK\n",
        },
        {
            "name": "23_await_any_race_stress (ReleaseFast)",
            "file": repo_root / "tests" / "e2e" / "23_await_any_race_stress.cev",
            "extra_args": ["-O", "ReleaseFast"],
            "expect_rc": 0,
            "expect_stdout": "AWAIT_ANY_RACE_OK\n",
        },
        {
            "name": "24_sleep_ms_and_timeout_race (Debug)",
            "file": repo_root / "tests" / "e2e" / "24_sleep_ms_and_timeout_race.cev",
            "expect_rc": 0,
            "expect_stdout": "SLEEP_TIMEOUT_OK\n",
        },
        {
            "name": "24_sleep_ms_and_timeout_race (ReleaseFast)",
            "file": repo_root / "tests" / "e2e" / "24_sleep_ms_and_timeout_race.cev",
            "extra_args": ["-O", "ReleaseFast"],
            "expect_rc": 0,
            "expect_stdout": "SLEEP_TIMEOUT_OK\n",
        },
    ]

    failures = 0
    for idx, c in enumerate(cases):
        src_file: Path = c["file"]
        label = c.get("name", str(src_file.relative_to(repo_root)))
        exe_file = out_dir / f"{idx:02d}_{src_file.stem}{exe_ext}"

        cmd = [str(cevc_path), str(src_file), "-o", str(exe_file)]
        cmd += c.get("extra_args", [])
        if cc_path:
            cmd += ["--cc", cc_path]
        comp = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
        if comp.returncode != 0:
            print(f"[FAIL] compile {label} (rc={comp.returncode})")
            if comp.stderr:
                print(comp.stderr.rstrip())
            failures += 1
            continue

        run = subprocess.run([str(exe_file)], capture_output=True, text=True, encoding="utf-8", errors="replace")
        stdout_norm = run.stdout.replace("\r\n", "\n")

        if c.get("expect_nonzero"):
            sub = c["expect_stderr_sub"]
            if run.returncode == 0 or sub not in run.stderr:
                print(
                    f"[FAIL] runtime trap {label}: rc={run.returncode}, "
                    f"stderr={run.stderr.strip()!r}"
                )
                failures += 1
            else:
                print(f"[PASS] {label} (trapped as expected)")
            continue

        if "expect_stdout_chars_sorted" in c:
            got_sorted = "".join(sorted(stdout_norm))
            if run.returncode != c["expect_rc"] or got_sorted != c["expect_stdout_chars_sorted"]:
                print(
                    f"[FAIL] runtime {label}\n"
                    f"  expected rc={c['expect_rc']}, sorted_stdout={c['expect_stdout_chars_sorted']!r}\n"
                    f"  actual   rc={run.returncode}, sorted_stdout={got_sorted!r} (raw={stdout_norm!r})\n"
                    f"  stderr={run.stderr.strip()!r}"
                )
                failures += 1
            else:
                print(f"[PASS] {label}")
            continue

        if run.returncode != c["expect_rc"] or stdout_norm != c["expect_stdout"]:
            print(
                f"[FAIL] runtime {label}\n"
                f"  expected rc={c['expect_rc']}, stdout={c['expect_stdout']!r}\n"
                f"  actual   rc={run.returncode}, stdout={stdout_norm!r}\n"
                f"  stderr={run.stderr.strip()!r}"
            )
            failures += 1
        else:
            print(f"[PASS] {label}")

    # Verify Track 2 IR compaction & entry alloca shadow layout on 16_track2_frame_shadow_and_compact.cev.
    ir_src = repo_root / "tests" / "e2e" / "16_track2_frame_shadow_and_compact.cev"
    ir_proc = subprocess.run(
        [str(cevc_path), "--emit-ll", str(ir_src)],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    ir_ok = (
        ir_proc.returncode == 0
        and "%Frame_phased_reuse = type { %CevFrameHdr, [4 x i64], [2 x i64] }" in ir_proc.stdout
        and "define preserve_nonecc void @cev_fn_phased_reuse_step(ptr %w, ptr %frame) {\nentry:\n  %slot_"
        in ir_proc.stdout
    )
    cl_start = ir_proc.stdout.find("define preserve_nonecc void @cev_fn_cold_loop_step(")
    cl_end = ir_proc.stdout.find("\n}\n", cl_start) if cl_start >= 0 else -1
    cl_ir = ir_proc.stdout[cl_start:cl_end] if (cl_start >= 0 and cl_end > cl_start) else ""
    body_start = cl_ir.find("\nbb_2:\n")
    yield_pos = cl_ir.find("@cev_fast_yield", body_start) if body_start >= 0 else -1
    resume_pos = cl_ir.find("\nresume_1:\n", yield_pos) if yield_pos >= 0 else -1
    cont_pos = cl_ir.find("\n  br label %bb_", resume_pos) if resume_pos >= 0 else -1
    cl_body_spill = cl_ir[body_start:yield_pos] if (body_start >= 0 and yield_pos > body_start) else ""
    cl_resume_reload = cl_ir[resume_pos:cont_pos] if (resume_pos >= 0 and cont_pos > resume_pos) else ""
    cl_ok = (
        bool(cl_body_spill)
        and bool(cl_resume_reload)
        and "ptr %slot_0," not in cl_body_spill
        and "ptr %slot_1," not in cl_body_spill
        and "ptr %slot_2," not in cl_body_spill
        and "ptr %slot_3," in cl_body_spill
        and "ptr %slot_4," in cl_body_spill
        and "ptr %slot_1," not in cl_resume_reload
        and "ptr %slot_2," not in cl_resume_reload
        and "ptr %slot_0," in cl_resume_reload
        and "ptr %slot_3," in cl_resume_reload
        and "ptr %slot_4," in cl_resume_reload
    )
    ir17_src = repo_root / "tests" / "e2e" / "17_mir_cfg_edge_and_budget.cev"
    ir17_proc = subprocess.run(
        [str(cevc_path), "--emit-ll", str(ir17_src)],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    frame_ok_line = next(
        (ln for ln in ir17_proc.stdout.splitlines() if ln.startswith("%Frame_large_alloca_ok = ")),
        "",
    )
    frame_huge_line = next(
        (ln for ln in ir17_proc.stdout.splitlines() if ln.startswith("%Frame_huge_local_frame = ")),
        "",
    )
    budget_ok = (
        ir17_proc.returncode == 0
        and bool(frame_ok_line)
        and "[16 x i64]" not in frame_ok_line
        and bool(frame_huge_line)
        and "%cev_s_Huge36K" in frame_huge_line
    )
    align_ok = (
        "load i32, ptr %slot_3, align 4" in cl_body_spill
        and "load i64, ptr %slot_4, align 8" in cl_body_spill
        and "store i32" in cl_resume_reload
        and "ptr %slot_0, align 4" in cl_resume_reload
        and "ptr %slot_4, align 8" in cl_resume_reload
    )
    # Verify --freestanding / --runtime=none guardrails on 18_freestanding_bare_metal.cev.
    fs_src = repo_root / "tests" / "e2e" / "18_freestanding_bare_metal.cev"
    fs_dbg = subprocess.run(
        [str(cevc_path), "--freestanding", "--emit-ll", "-O", "Debug", str(fs_src)],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    fs_small = subprocess.run(
        [str(cevc_path), "--runtime=none", "--emit-ll", "-O", "ReleaseSmall", str(fs_src)],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    forbidden_syms = ("@cev_rt_", "@cev_os_", "@cev_fast_", "@cev_worker_next", "define i32 @main(")
    fs_ir_ok = (
        fs_dbg.returncode == 0
        and fs_small.returncode == 0
        and all(sym not in fs_dbg.stdout for sym in forbidden_syms)
        and all(sym not in fs_small.stdout for sym in forbidden_syms)
        and "call void @llvm.trap()" in fs_dbg.stdout
        and "define i32 @kmain(" in fs_dbg.stdout
    )

    fs_obj = out_dir / "18_freestanding_bare_metal.o"
    fs_obj_cmd = [
        str(cevc_path),
        "--freestanding",
        "-c",
        "-O",
        "ReleaseSmall",
        str(fs_src),
        "-o",
        str(fs_obj),
    ]
    if cc_path:
        fs_obj_cmd += ["--cc", cc_path]
    fs_obj_proc = subprocess.run(
        fs_obj_cmd,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    fs_undef_syms: list[str] = []
    fs_nm_ok = False
    if fs_obj_proc.returncode == 0 and fs_obj.is_file():
        nm_exe = "llvm-nm"
        if cc_path:
            cand = Path(cc_path).resolve().parent / ("llvm-nm.exe" if os.name == "nt" else "llvm-nm")
            if cand.is_file():
                nm_exe = str(cand)
        nm_proc = subprocess.run(
            [nm_exe, "-u", str(fs_obj)],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        if nm_proc.returncode == 0:
            fs_undef_syms = [ln.strip() for ln in nm_proc.stdout.splitlines() if ln.strip()]
            fs_nm_ok = len(fs_undef_syms) == 0

    fs_neg_proc = subprocess.run(
        [str(cevc_path), "--freestanding", "--emit-ll", str(repo_root / "examples" / "hello.cev")],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    fs_neg_ok = (
        fs_neg_proc.returncode != 0
        and "--freestanding" in fs_neg_proc.stderr
    )

    # Tier 1: hosted C harness linking freestanding .o and calling kmain().
    harness_c = repo_root / "tests" / "e2e" / "18_freestanding_harness.c"
    harness_exe = out_dir / f"18_freestanding_harness{exe_ext}"
    harness_cc = cc_path if cc_path else "clang"
    fs_harness_ok = False
    fs_harness_msg = ""
    if fs_obj_proc.returncode == 0 and fs_obj.is_file():
        link_proc = subprocess.run(
            [harness_cc, "-O2", str(harness_c), str(fs_obj), "-o", str(harness_exe)],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        if link_proc.returncode == 0:
            hrun = subprocess.run(
                [str(harness_exe)],
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
            )
            hout = hrun.stdout.replace("\r\n", "\n")
            if hrun.returncode == 0 and hout == "bare_ok: 1080005003 1080005031\n":
                fs_harness_ok = True
            else:
                fs_harness_msg = f"rc={hrun.returncode}, stdout={hout!r}, stderr={hrun.stderr.strip()!r}"
        else:
            fs_harness_msg = f"link rc={link_proc.returncode}, stderr={link_proc.stderr.strip()!r}"

    # Tier 2: cross-triple bare-metal object compilation + zero undefined symbols check.
    cross_targets = ("x86_64-unknown-none-elf", "aarch64-unknown-none-elf")
    cross_ok = True
    cross_err = ""
    nm_exe = "llvm-nm"
    if cc_path:
        cand = Path(cc_path).resolve().parent / ("llvm-nm.exe" if os.name == "nt" else "llvm-nm")
        if cand.is_file():
            nm_exe = str(cand)
    for triple in cross_targets:
        c_obj = out_dir / f"18_freestanding_{triple}.o"
        c_cmd = [
            str(cevc_path),
            "--freestanding",
            "-c",
            "-O",
            "ReleaseSmall",
            "--target",
            triple,
            str(fs_src),
            "-o",
            str(c_obj),
        ]
        if cc_path:
            c_cmd += ["--cc", cc_path]
        c_proc = subprocess.run(
            c_cmd,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        if c_proc.returncode != 0 or not c_obj.is_file():
            cross_ok = False
            cross_err = f"{triple}: compile rc={c_proc.returncode}, stderr={c_proc.stderr.strip()!r}"
            break
        cnm = subprocess.run(
            [nm_exe, "-u", str(c_obj)],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        c_undef = [ln.strip() for ln in cnm.stdout.splitlines() if ln.strip()]
        if cnm.returncode != 0 or len(c_undef) != 0:
            cross_ok = False
            cross_err = f"{triple}: nm rc={cnm.returncode}, undef={c_undef}"
            break

    ir_total = 9
    if ir_ok:
        print("[PASS] IR layout: phased_reuse compacted to [2 x i64] with entry alloca shadows")
    else:
        print(f"[FAIL] IR layout check failed (rc={ir_proc.returncode})")
        for line in ir_proc.stdout.splitlines():
            if "Frame_phased_reuse" in line or "cev_fn_phased_reuse_step" in line:
                print("  ", line)
        if ir_proc.stderr:
            print(ir_proc.stderr.rstrip())
        failures += 1
    if cl_ok:
        print("[PASS] IR loop hoist: cold_loop spills n/cold1/cold2 once and skips cold reloads per iteration")
    else:
        print("[FAIL] IR loop hoist check failed for cold_loop")
        if cl_body_spill:
            print("--- body_spill ---\n" + cl_body_spill)
        if cl_resume_reload:
            print("--- resume_reload ---\n" + cl_resume_reload)
        failures += 1

    if budget_ok:
        print("[PASS] IR budget: 128B non-cut local stays ALLOCA_ONLY; 36KiB falls back to FRAME_ONLY")
    else:
        print("[FAIL] IR budget check failed")
        print("  frame_ok_line:", frame_ok_line)
        print("  frame_huge_line:", frame_huge_line)
        failures += 1
    if align_ok:
        print("[PASS] IR align: shadow spills/reloads use min(align, 8) natural alignment")
    else:
        print("[FAIL] IR align check failed")
        failures += 1
    if fs_ir_ok:
        print("[PASS] Freestanding IR: zero @cev_rt_/@cev_os_ symbols; traps lower to @llvm.trap()")
    else:
        print(f"[FAIL] Freestanding IR check failed (dbg_rc={fs_dbg.returncode}, small_rc={fs_small.returncode})")
        if fs_dbg.stderr:
            print(fs_dbg.stderr.rstrip())
        if fs_small.stderr:
            print(fs_small.stderr.rstrip())
        failures += 1
    if fs_obj_proc.returncode == 0 and fs_nm_ok:
        print("[PASS] Freestanding obj: compiles via -c -ffreestanding with 0 undefined symbols")
    else:
        print(f"[FAIL] Freestanding obj check failed (rc={fs_obj_proc.returncode}, undef={fs_undef_syms})")
        if fs_obj_proc.stderr:
            print(fs_obj_proc.stderr.rstrip())
        failures += 1
    if fs_neg_ok:
        print("[PASS] Freestanding guardrail: rejects async fn / @println under --freestanding")
    else:
        print(f"[FAIL] Freestanding negative guardrail failed (rc={fs_neg_proc.returncode}, stderr={fs_neg_proc.stderr.strip()!r})")
        failures += 1
    if fs_harness_ok:
        print("[PASS] Freestanding harness: hosted C linked freestanding .o and verified kmain() result")
    else:
        print(f"[FAIL] Freestanding harness failed ({fs_harness_msg})")
        failures += 1
    if cross_ok:
        print("[PASS] Freestanding cross-triple: x86_64-unknown-none-elf & aarch64-unknown-none-elf have 0 undefined symbols")
    else:
        print(f"[FAIL] Freestanding cross-triple failed ({cross_err})")
        failures += 1

    total = len(cases) + ir_total
    print(f"\nSummary: {total - failures}/{total} e2e tests passed")
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
