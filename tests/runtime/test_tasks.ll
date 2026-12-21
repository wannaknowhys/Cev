; tests/runtime/test_tasks.ll -- preserve_nonecc task suite for runtime verification

%CevSqe = type { i16, i16, i16, i16, i64, i64, i64, [4 x i64] }
%CevCqe = type { i64, i32, i16, i16, [2 x i64] }
%CevFrameHdr = type { ptr, ptr, ptr, i32, i8, i8, i16, %CevCqe }
%CevWorker = type { ptr, i32, i32, [6 x ptr], i32, i32, i64, i64, i64, i64, i64, i64, i64, %CevSqe, %CevCqe, i64, i64, i64, i64 }

declare preserve_nonecc void @cev_sq_submit_new(ptr, ptr)
declare preserve_nonecc void @cev_frame_complete(ptr, ptr, i32, i64, i64)
declare preserve_nonecc void @cev_fast_call_sqe(ptr, ptr)
declare preserve_nonecc void @cev_fast_ret_cqe(ptr, ptr)
declare preserve_nonecc void @cev_fast_yield(ptr, ptr)
declare preserve_nonecc void @cev_worker_next(ptr, ptr)
declare void @cev_os_offload_sqe(ptr)
declare void @cev_os_offload_thunk(ptr, ptr, ptr, ptr)
declare void @test_blk_thunk_cb(ptr, ptr, ptr)

; ---------------------------------------------------------------------------
; Helper getters returning task function addresses as i64 for ISO C11 tests
; ---------------------------------------------------------------------------

define i64 @test_get_fact_fn() {
  %a = ptrtoint ptr @task_fact_step to i64
  ret i64 %a
}

define i64 @test_get_await_dual_fn() {
  %a = ptrtoint ptr @task_await_dual_step to i64
  ret i64 %a
}

define i64 @test_get_stress_fn() {
  %a = ptrtoint ptr @task_stress_pingpong_step to i64
  ret i64 %a
}

define i64 @test_get_fast_fib_fn() {
  %a = ptrtoint ptr @task_fast_fib_step to i64
  ret i64 %a
}

define i64 @test_get_yield_loop_fn() {
  %a = ptrtoint ptr @task_yield_loop_step to i64
  ret i64 %a
}

define i64 @test_get_offload_mix_fn() {
  %a = ptrtoint ptr @task_offload_mix_step to i64
  ret i64 %a
}

; ---------------------------------------------------------------------------
; Recursive heap-frame factorial: args[0] = n
; ---------------------------------------------------------------------------

define preserve_nonecc void @task_fact_step(ptr %w, ptr %frame) {
entry:
  %ip_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 3
  %ip = load i32, ptr %ip_p, align 8
  %is_init = icmp eq i32 %ip, 0
  br i1 %is_init, label %state0, label %state1

state0:
  %n_p0 = getelementptr inbounds i8, ptr %frame, i64 64
  %n0 = load i64, ptr %n_p0, align 8
  %is_base = icmp ule i64 %n0, 1
  br i1 %is_base, label %finish_base, label %spawn_child

finish_base:
  call preserve_nonecc void @cev_frame_complete(ptr %w, ptr %frame, i32 0, i64 1, i64 0)
  musttail call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)
  ret void

spawn_child:
  store i32 1, ptr %ip_p, align 8
  %sqe = alloca %CevSqe, align 8
  %op_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 0
  store i16 1, ptr %op_p, align 8
  %fl_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 1
  store i16 0, ptr %fl_p, align 2
  %sl_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 2
  store i16 0, ptr %sl_p, align 4
  %kd_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 3
  store i16 0, ptr %kd_p, align 2
  %tg_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 4
  %fn_i = ptrtoint ptr @task_fact_step to i64
  store i64 %fn_i, ptr %tg_p, align 8
  %ud_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 5
  %f_i = ptrtoint ptr %frame to i64
  store i64 %f_i, ptr %ud_p, align 8
  %ax_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 6
  store i64 128, ptr %ax_p, align 8
  %a0_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 7, i32 0
  %nm1 = sub i64 %n0, 1
  store i64 %nm1, ptr %a0_p, align 8
  %a1_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 7, i32 1
  store i64 0, ptr %a1_p, align 8
  %a2_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 7, i32 2
  store i64 0, ptr %a2_p, align 8
  %a3_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 7, i32 3
  store i64 0, ptr %a3_p, align 8
  call preserve_nonecc void @cev_sq_submit_new(ptr %w, ptr %sqe)
  musttail call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)
  ret void

state1:
  %n_p1 = getelementptr inbounds i8, ptr %frame, i64 64
  %n1 = load i64, ptr %n_p1, align 8
  %cr_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 7, i32 4, i32 0
  %cr = load i64, ptr %cr_p, align 8
  %prod = mul i64 %n1, %cr
  call preserve_nonecc void @cev_frame_complete(ptr %w, ptr %frame, i32 0, i64 %prod, i64 0)
  musttail call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)
  ret void
}

; ---------------------------------------------------------------------------
; 32B CQE dual-u64 payload & error-number tag test
; ---------------------------------------------------------------------------

define preserve_nonecc void @task_dual_child_step(ptr %w, ptr %frame) {
entry:
  %err_p = getelementptr inbounds i8, ptr %frame, i64 64
  %err = load i64, ptr %err_p, align 8
  %is_ok = icmp eq i64 %err, 0
  br i1 %is_ok, label %ok_case, label %err_case

ok_case:
  %v0_p = getelementptr inbounds i8, ptr %frame, i64 72
  %v0 = load i64, ptr %v0_p, align 8
  %v1_p = getelementptr inbounds i8, ptr %frame, i64 80
  %v1 = load i64, ptr %v1_p, align 8
  %o0 = xor i64 %v0, 1234605616436508552   ; 0x1122334455667788
  %o1 = xor i64 %v1, -7373874951294615808  ; 0x99AABBCCDDEEFF00
  call preserve_nonecc void @cev_frame_complete(ptr %w, ptr %frame, i32 0, i64 %o0, i64 %o1)
  musttail call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)
  ret void

err_case:
  %tag = trunc i64 %err to i32
  call preserve_nonecc void @cev_frame_complete(ptr %w, ptr %frame, i32 %tag, i64 3735879681, i64 3203334146)
  ; p0 = 0xDEAD0001, p1 = 0xBEEF0002
  musttail call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)
  ret void
}

define preserve_nonecc void @task_await_dual_step(ptr %w, ptr %frame) {
entry:
  %ip_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 3
  %ip = load i32, ptr %ip_p, align 8
  %is_init = icmp eq i32 %ip, 0
  br i1 %is_init, label %state0, label %state1

state0:
  store i32 1, ptr %ip_p, align 8
  %err_p = getelementptr inbounds i8, ptr %frame, i64 64
  %err = load i64, ptr %err_p, align 8
  %v0_p = getelementptr inbounds i8, ptr %frame, i64 72
  %v0 = load i64, ptr %v0_p, align 8
  %v1_p = getelementptr inbounds i8, ptr %frame, i64 80
  %v1 = load i64, ptr %v1_p, align 8

  %sqe = alloca %CevSqe, align 8
  %op_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 0
  store i16 1, ptr %op_p, align 8
  %fl_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 1
  store i16 0, ptr %fl_p, align 2
  %sl_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 2
  store i16 7, ptr %sl_p, align 4
  %kd_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 3
  store i16 0, ptr %kd_p, align 2
  %tg_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 4
  %fn_i = ptrtoint ptr @task_dual_child_step to i64
  store i64 %fn_i, ptr %tg_p, align 8
  %ud_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 5
  %f_i = ptrtoint ptr %frame to i64
  store i64 %f_i, ptr %ud_p, align 8
  %ax_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 6
  store i64 128, ptr %ax_p, align 8
  %sa0 = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 7, i32 0
  store i64 %err, ptr %sa0, align 8
  %sa1 = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 7, i32 1
  store i64 %v0, ptr %sa1, align 8
  %sa2 = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 7, i32 2
  store i64 %v1, ptr %sa2, align 8
  %sa3 = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 7, i32 3
  store i64 0, ptr %sa3, align 8
  call preserve_nonecc void @cev_sq_submit_new(ptr %w, ptr %sqe)
  musttail call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)
  ret void

state1:
  %sl_in_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 7, i32 3
  %sl_in = load i16, ptr %sl_in_p, align 2
  %slot_ok = icmp eq i16 %sl_in, 7
  br i1 %slot_ok, label %forward, label %bad_slot

bad_slot:
  call preserve_nonecc void @cev_frame_complete(ptr %w, ptr %frame, i32 9999, i64 0, i64 0)
  musttail call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)
  ret void

forward:
  %tag_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 7, i32 1
  %tag = load i32, ptr %tag_p, align 8
  %p0_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 7, i32 4, i32 0
  %p0 = load i64, ptr %p0_p, align 8
  %p1_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 7, i32 4, i32 1
  %p1 = load i64, ptr %p1_p, align 8
  call preserve_nonecc void @cev_frame_complete(ptr %w, ptr %frame, i32 %tag, i64 %p0, i64 %p1)
  musttail call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)
  ret void
}

; ---------------------------------------------------------------------------
; Multi-hop stress task: args[0] = atomic u64* acc, args[1] = hops, args[2] = delta
; ---------------------------------------------------------------------------

define preserve_nonecc void @task_stress_pingpong_step(ptr %w, ptr %frame) {
entry:
  %ip_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 3
  %ip = load i32, ptr %ip_p, align 8
  %is_init = icmp eq i32 %ip, 0
  br i1 %is_init, label %state0, label %state1

state0:
  %acc_i_p = getelementptr inbounds i8, ptr %frame, i64 64
  %acc_i = load i64, ptr %acc_i_p, align 8
  %acc_p = inttoptr i64 %acc_i to ptr
  %hops_p = getelementptr inbounds i8, ptr %frame, i64 72
  %hops = load i64, ptr %hops_p, align 8
  %delta_p = getelementptr inbounds i8, ptr %frame, i64 80
  %delta = load i64, ptr %delta_p, align 8

  %old = atomicrmw add ptr %acc_p, i64 %delta seq_cst, align 8

  %more = icmp sgt i64 %hops, 0
  br i1 %more, label %spawn_next, label %done_leaf

done_leaf:
  call preserve_nonecc void @cev_frame_complete(ptr %w, ptr %frame, i32 0, i64 1, i64 0)
  musttail call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)
  ret void

spawn_next:
  store i32 1, ptr %ip_p, align 8
  %sqe = alloca %CevSqe, align 8
  %op_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 0
  store i16 1, ptr %op_p, align 8
  %fl_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 1
  store i16 0, ptr %fl_p, align 2
  %sl_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 2
  store i16 0, ptr %sl_p, align 4
  %kd_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 3
  store i16 0, ptr %kd_p, align 2
  %tg_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 4
  %fn_i = ptrtoint ptr @task_stress_pingpong_step to i64
  store i64 %fn_i, ptr %tg_p, align 8
  %ud_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 5
  %f_i = ptrtoint ptr %frame to i64
  store i64 %f_i, ptr %ud_p, align 8
  %ax_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 6
  store i64 128, ptr %ax_p, align 8
  %sa0 = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 7, i32 0
  store i64 %acc_i, ptr %sa0, align 8
  %sa1 = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 7, i32 1
  %hm1 = sub i64 %hops, 1
  store i64 %hm1, ptr %sa1, align 8
  %sa2 = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 7, i32 2
  store i64 %delta, ptr %sa2, align 8
  %sa3 = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 7, i32 3
  store i64 0, ptr %sa3, align 8
  call preserve_nonecc void @cev_sq_submit_new(ptr %w, ptr %sqe)
  musttail call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)
  ret void

state1:
  %c_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 7, i32 4, i32 0
  %c = load i64, ptr %c_p, align 8
  %c1 = add i64 %c, 1
  call preserve_nonecc void @cev_frame_complete(ptr %w, ptr %frame, i32 0, i64 %c1, i64 0)
  musttail call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)
  ret void
}

; ---------------------------------------------------------------------------
; Fast-path recursive Fibonacci using w->scratch_sqe / w->scratch_cqe
; args[0] (off 64) = n, saved fib(n-1) at off 72
; ---------------------------------------------------------------------------

define preserve_nonecc void @task_fast_fib_step(ptr %w, ptr %frame) {
entry:
  %ip_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 3
  %ip = load i32, ptr %ip_p, align 8
  switch i32 %ip, label %bad [
    i32 0, label %state0
    i32 1, label %state1
    i32 2, label %state2
  ]

bad:
  unreachable

state0:
  %n_p0 = getelementptr inbounds i8, ptr %frame, i64 64
  %n0 = load i64, ptr %n_p0, align 8
  %is_base = icmp ule i64 %n0, 1
  br i1 %is_base, label %ret_base, label %call_left

ret_base:
  %cqe_b = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 14
  %bt_p = getelementptr inbounds %CevCqe, ptr %cqe_b, i32 0, i32 1
  store i32 0, ptr %bt_p, align 8
  %bp0_p = getelementptr inbounds %CevCqe, ptr %cqe_b, i32 0, i32 4, i32 0
  store i64 %n0, ptr %bp0_p, align 8
  %bp1_p = getelementptr inbounds %CevCqe, ptr %cqe_b, i32 0, i32 4, i32 1
  store i64 0, ptr %bp1_p, align 8
  musttail call preserve_nonecc void @cev_fast_ret_cqe(ptr %w, ptr %frame)
  ret void

call_left:
  store i32 1, ptr %ip_p, align 8
  %sqe_l = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 13
  %lop_p = getelementptr inbounds %CevSqe, ptr %sqe_l, i32 0, i32 0
  store i16 1, ptr %lop_p, align 8
  %lfl_p = getelementptr inbounds %CevSqe, ptr %sqe_l, i32 0, i32 1
  store i16 0, ptr %lfl_p, align 2
  %lsl_p = getelementptr inbounds %CevSqe, ptr %sqe_l, i32 0, i32 2
  store i16 0, ptr %lsl_p, align 4
  %lkd_p = getelementptr inbounds %CevSqe, ptr %sqe_l, i32 0, i32 3
  store i16 0, ptr %lkd_p, align 2
  %ltg_p = getelementptr inbounds %CevSqe, ptr %sqe_l, i32 0, i32 4
  %lfn_i = ptrtoint ptr @task_fast_fib_step to i64
  store i64 %lfn_i, ptr %ltg_p, align 8
  %lud_p = getelementptr inbounds %CevSqe, ptr %sqe_l, i32 0, i32 5
  %lf_i = ptrtoint ptr %frame to i64
  store i64 %lf_i, ptr %lud_p, align 8
  %lax_p = getelementptr inbounds %CevSqe, ptr %sqe_l, i32 0, i32 6
  store i64 128, ptr %lax_p, align 8
  %la0_p = getelementptr inbounds %CevSqe, ptr %sqe_l, i32 0, i32 7, i32 0
  %nm1 = sub i64 %n0, 1
  store i64 %nm1, ptr %la0_p, align 8
  %la1_p = getelementptr inbounds %CevSqe, ptr %sqe_l, i32 0, i32 7, i32 1
  store i64 0, ptr %la1_p, align 8
  %la2_p = getelementptr inbounds %CevSqe, ptr %sqe_l, i32 0, i32 7, i32 2
  store i64 0, ptr %la2_p, align 8
  %la3_p = getelementptr inbounds %CevSqe, ptr %sqe_l, i32 0, i32 7, i32 3
  store i64 0, ptr %la3_p, align 8
  musttail call preserve_nonecc void @cev_fast_call_sqe(ptr %w, ptr null)
  ret void

state1:
  ; Save fib(n - 1) into frame offset 72 before issuing fib(n - 2).
  %r1_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 7, i32 4, i32 0
  %r1 = load i64, ptr %r1_p, align 8
  %save_p = getelementptr inbounds i8, ptr %frame, i64 72
  store i64 %r1, ptr %save_p, align 8

  %n_p1 = getelementptr inbounds i8, ptr %frame, i64 64
  %n1 = load i64, ptr %n_p1, align 8
  store i32 2, ptr %ip_p, align 8

  %sqe_r = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 13
  %rop_p = getelementptr inbounds %CevSqe, ptr %sqe_r, i32 0, i32 0
  store i16 1, ptr %rop_p, align 8
  %rfl_p = getelementptr inbounds %CevSqe, ptr %sqe_r, i32 0, i32 1
  store i16 0, ptr %rfl_p, align 2
  %rsl_p = getelementptr inbounds %CevSqe, ptr %sqe_r, i32 0, i32 2
  store i16 0, ptr %rsl_p, align 4
  %rkd_p = getelementptr inbounds %CevSqe, ptr %sqe_r, i32 0, i32 3
  store i16 0, ptr %rkd_p, align 2
  %rtg_p = getelementptr inbounds %CevSqe, ptr %sqe_r, i32 0, i32 4
  %rfn_i = ptrtoint ptr @task_fast_fib_step to i64
  store i64 %rfn_i, ptr %rtg_p, align 8
  %rud_p = getelementptr inbounds %CevSqe, ptr %sqe_r, i32 0, i32 5
  %rf_i = ptrtoint ptr %frame to i64
  store i64 %rf_i, ptr %rud_p, align 8
  %rax_p = getelementptr inbounds %CevSqe, ptr %sqe_r, i32 0, i32 6
  store i64 128, ptr %rax_p, align 8
  %ra0_p = getelementptr inbounds %CevSqe, ptr %sqe_r, i32 0, i32 7, i32 0
  %nm2 = sub i64 %n1, 2
  store i64 %nm2, ptr %ra0_p, align 8
  %ra1_p = getelementptr inbounds %CevSqe, ptr %sqe_r, i32 0, i32 7, i32 1
  store i64 0, ptr %ra1_p, align 8
  %ra2_p = getelementptr inbounds %CevSqe, ptr %sqe_r, i32 0, i32 7, i32 2
  store i64 0, ptr %ra2_p, align 8
  %ra3_p = getelementptr inbounds %CevSqe, ptr %sqe_r, i32 0, i32 7, i32 3
  store i64 0, ptr %ra3_p, align 8
  musttail call preserve_nonecc void @cev_fast_call_sqe(ptr %w, ptr null)
  ret void

state2:
  %left_p = getelementptr inbounds i8, ptr %frame, i64 72
  %left = load i64, ptr %left_p, align 8
  %right_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 7, i32 4, i32 0
  %right = load i64, ptr %right_p, align 8
  %sum = add i64 %left, %right

  %cqe_s = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 14
  %st_p = getelementptr inbounds %CevCqe, ptr %cqe_s, i32 0, i32 1
  store i32 0, ptr %st_p, align 8
  %sp0_p = getelementptr inbounds %CevCqe, ptr %cqe_s, i32 0, i32 4, i32 0
  store i64 %sum, ptr %sp0_p, align 8
  %sp1_p = getelementptr inbounds %CevCqe, ptr %cqe_s, i32 0, i32 4, i32 1
  store i64 0, ptr %sp1_p, align 8
  musttail call preserve_nonecc void @cev_fast_ret_cqe(ptr %w, ptr %frame)
  ret void
}

; ---------------------------------------------------------------------------
; Cooperative @yield() loop: args[0] = atomic u64* acc, args[1] = remaining iters
; ---------------------------------------------------------------------------

define preserve_nonecc void @task_yield_loop_step(ptr %w, ptr %frame) {
entry:
  %acc_i_p = getelementptr inbounds i8, ptr %frame, i64 64
  %acc_i = load i64, ptr %acc_i_p, align 8
  %acc_p = inttoptr i64 %acc_i to ptr
  %rem_p = getelementptr inbounds i8, ptr %frame, i64 72
  %rem = load i64, ptr %rem_p, align 8
  %has_more = icmp ugt i64 %rem, 0
  br i1 %has_more, label %step, label %done

step:
  %old = atomicrmw add ptr %acc_p, i64 1 seq_cst, align 8
  %rem1 = sub i64 %rem, 1
  store i64 %rem1, ptr %rem_p, align 8
  musttail call preserve_nonecc void @cev_fast_yield(ptr %w, ptr %frame)
  ret void

done:
  %cqe_d = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 14
  %dt_p = getelementptr inbounds %CevCqe, ptr %cqe_d, i32 0, i32 1
  store i32 0, ptr %dt_p, align 8
  %dp0_p = getelementptr inbounds %CevCqe, ptr %cqe_d, i32 0, i32 4, i32 0
  store i64 1, ptr %dp0_p, align 8
  %dp1_p = getelementptr inbounds %CevCqe, ptr %cqe_d, i32 0, i32 4, i32 1
  store i64 0, ptr %dp1_p, align 8
  musttail call preserve_nonecc void @cev_fast_ret_cqe(ptr %w, ptr %frame)
  ret void
}

; ---------------------------------------------------------------------------
; Dedicated offload verification: args[0] = atomic u64* acc
; Offloads a child SQE (@task_check_ded_step) + a thunk (@test_blk_thunk_cb).
; ---------------------------------------------------------------------------

define preserve_nonecc void @task_check_ded_step(ptr %w, ptr %frame) {
entry:
  %ded_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 5
  %ded = load i32, ptr %ded_p, align 4
  %ok = icmp ne i32 %ded, 0
  %val = select i1 %ok, i64 720, i64 0
  %cqe_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 14
  %t_p = getelementptr inbounds %CevCqe, ptr %cqe_p, i32 0, i32 1
  store i32 0, ptr %t_p, align 8
  %p0_p = getelementptr inbounds %CevCqe, ptr %cqe_p, i32 0, i32 4, i32 0
  store i64 %val, ptr %p0_p, align 8
  %p1_p = getelementptr inbounds %CevCqe, ptr %cqe_p, i32 0, i32 4, i32 1
  store i64 0, ptr %p1_p, align 8
  musttail call preserve_nonecc void @cev_fast_ret_cqe(ptr %w, ptr %frame)
  ret void
}

define preserve_nonecc void @task_offload_mix_step(ptr %w, ptr %frame) {
entry:
  %ip_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 3
  %ip = load i32, ptr %ip_p, align 8
  switch i32 %ip, label %bad [
    i32 0, label %s0
    i32 1, label %s1
    i32 2, label %s2
  ]
bad:
  unreachable

s0:
  store i32 1, ptr %ip_p, align 8
  %sqe_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 13
  %op_p = getelementptr inbounds %CevSqe, ptr %sqe_p, i32 0, i32 0
  store i16 1, ptr %op_p, align 8
  %fl_p = getelementptr inbounds %CevSqe, ptr %sqe_p, i32 0, i32 1
  store i16 0, ptr %fl_p, align 2
  %sl_p = getelementptr inbounds %CevSqe, ptr %sqe_p, i32 0, i32 2
  store i16 0, ptr %sl_p, align 4
  %kd_p = getelementptr inbounds %CevSqe, ptr %sqe_p, i32 0, i32 3
  store i16 0, ptr %kd_p, align 2
  %tg_p = getelementptr inbounds %CevSqe, ptr %sqe_p, i32 0, i32 4
  %fn_i = ptrtoint ptr @task_check_ded_step to i64
  store i64 %fn_i, ptr %tg_p, align 8
  %ud_p = getelementptr inbounds %CevSqe, ptr %sqe_p, i32 0, i32 5
  %fr_i = ptrtoint ptr %frame to i64
  store i64 %fr_i, ptr %ud_p, align 8
  %ax_p = getelementptr inbounds %CevSqe, ptr %sqe_p, i32 0, i32 6
  store i64 128, ptr %ax_p, align 8
  call void @cev_os_offload_sqe(ptr %w)
  musttail call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)
  ret void

s1:
  %in0_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 7, i32 4, i32 0
  %in0 = load i64, ptr %in0_p, align 8
  %saved_p = getelementptr inbounds i8, ptr %frame, i64 72
  store i64 %in0, ptr %saved_p, align 8
  store i32 2, ptr %ip_p, align 8
  call void @cev_os_offload_thunk(ptr %w, ptr %frame, ptr @test_blk_thunk_cb, ptr null)
  musttail call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)
  ret void

s2:
  %acc_i_p = getelementptr inbounds i8, ptr %frame, i64 64
  %acc_i = load i64, ptr %acc_i_p, align 8
  %acc_p = inttoptr i64 %acc_i to ptr
  %s0_p = getelementptr inbounds i8, ptr %frame, i64 72
  %s0_v = load i64, ptr %s0_p, align 8
  %in1_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 7, i32 4, i32 0
  %in1 = load i64, ptr %in1_p, align 8
  %tot = add i64 %s0_v, %in1
  %old = atomicrmw add ptr %acc_p, i64 %tot seq_cst, align 8

  %cqe_d = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 14
  %dt_p = getelementptr inbounds %CevCqe, ptr %cqe_d, i32 0, i32 1
  store i32 0, ptr %dt_p, align 8
  %dp0_p = getelementptr inbounds %CevCqe, ptr %cqe_d, i32 0, i32 4, i32 0
  store i64 %tot, ptr %dp0_p, align 8
  %dp1_p = getelementptr inbounds %CevCqe, ptr %cqe_d, i32 0, i32 4, i32 1
  store i64 0, ptr %dp1_p, align 8
  musttail call preserve_nonecc void @cev_fast_ret_cqe(ptr %w, ptr %frame)
  ret void
}
