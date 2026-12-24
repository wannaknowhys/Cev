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
declare preserve_nonecc void @cev_reentrant_enter(ptr, ptr)
declare preserve_nonecc void @cev_reentrant_yield(ptr, ptr)
declare preserve_nonecc void @cev_deliver_cqe(ptr, ptr, i32, i16, i64, i64)
declare preserve_nonecc ptr @cev_frame_alloc(ptr, i64)
declare void @cev_os_offload_sqe(ptr)
declare void @cev_os_offload_thunk(ptr, ptr, ptr, ptr)
declare void @cev_os_timer_arm(ptr, ptr, i64)
declare void @test_blk_thunk_cb(ptr, ptr, ptr)
declare i64 @test_current_tid()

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

define i64 @test_get_offload_sleep_loop_fn() {
  %a = ptrtoint ptr @task_offload_sleep_loop_step to i64
  ret i64 %a
}

; ---------------------------------------------------------------------------
; Recursive heap-frame factorial: args[0] = n
; ---------------------------------------------------------------------------

define preserve_nonecc void @task_fact_step(ptr %w, ptr %frame) {
entry:
  %sqe = alloca %CevSqe, align 8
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
  %sqe = alloca %CevSqe, align 8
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
  %sqe = alloca %CevSqe, align 8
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

; ---------------------------------------------------------------------------
; Reentrant frame MPSC mailbox & any-frame lifecycle tests
; ---------------------------------------------------------------------------

define preserve_nonecc void @task_reentrant_child_step(ptr %w, ptr %frame) {
entry:
  %ip_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 3
  %ip = load i32, ptr %ip_p, align 8
  %is0 = icmp eq i32 %ip, 0
  br i1 %is0, label %s0, label %s1

s0:
  store i32 1, ptr %ip_p, align 8
  musttail call preserve_nonecc void @cev_fast_yield(ptr %w, ptr %frame)
  ret void

s1:
  %val_p = getelementptr inbounds i8, ptr %frame, i64 64
  %val = load i64, ptr %val_p, align 8
  %cqe_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 14
  %tag_p = getelementptr inbounds %CevCqe, ptr %cqe_p, i32 0, i32 1
  store i32 0, ptr %tag_p, align 8
  %p0_p = getelementptr inbounds %CevCqe, ptr %cqe_p, i32 0, i32 4, i32 0
  store i64 %val, ptr %p0_p, align 8
  %p1_p = getelementptr inbounds %CevCqe, ptr %cqe_p, i32 0, i32 4, i32 1
  store i64 0, ptr %p1_p, align 8
  musttail call preserve_nonecc void @cev_fast_ret_cqe(ptr %w, ptr %frame)
  ret void
}

define preserve_nonecc void @task_reentrant_any_step(ptr %w, ptr %frame) {
entry:
  ; Assert single-owner mutual exclusion via atomic in_flight counter at +120.
  %if_p = getelementptr inbounds i8, ptr %frame, i64 120
  %old_if = atomicrmw add ptr %if_p, i64 1 seq_cst, align 8
  %had_race = icmp ne i64 %old_if, 0
  br i1 %had_race, label %rec_race, label %process

rec_race:
  %rp_p = getelementptr inbounds i8, ptr %frame, i64 128
  %rp = load ptr, ptr %rp_p, align 8
  %r_ign = atomicrmw add ptr %rp, i64 1 seq_cst, align 8
  br label %process

process:
  %in0_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 7, i32 4, i32 0
  %val = load i64, ptr %in0_p, align 8

  %tot_p = getelementptr inbounds i8, ptr %frame, i64 96
  %tot = load i64, ptr %tot_p, align 8
  %cmp_p = getelementptr inbounds i8, ptr %frame, i64 104
  %cmp0 = load i64, ptr %cmp_p, align 8
  %cmp1 = add i64 %cmp0, 1
  store i64 %cmp1, ptr %cmp_p, align 8
  %sum_p = getelementptr inbounds i8, ptr %frame, i64 112
  %sum0 = load i64, ptr %sum_p, align 8
  %sum1 = add i64 %sum0, %val
  store i64 %sum1, ptr %sum_p, align 8

  %mode_p = getelementptr inbounds i8, ptr %frame, i64 136
  %mode = load i64, ptr %mode_p, align 8
  %is_any = icmp eq i64 %mode, 1
  br i1 %is_any, label %handle_any, label %after_mode

handle_any:
  %del_p = getelementptr inbounds i8, ptr %frame, i64 144
  %del = load i64, ptr %del_p, align 8
  %is_first = icmp eq i64 %del, 0
  br i1 %is_first, label %any_win, label %any_loser

any_win:
  store i64 1, ptr %del_p, align 8
  %par_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 1
  %par = load ptr, ptr %par_p, align 8
  %ps_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 6
  %ps = load i16, ptr %ps_p, align 2
  store ptr null, ptr %par_p, align 8
  %fl_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 5
  %fl0 = load i8, ptr %fl_p, align 1
  %fl1 = or i8 %fl0, 2
  store i8 %fl1, ptr %fl_p, align 1
  call preserve_nonecc void @cev_deliver_cqe(ptr %w, ptr %par, i32 0, i16 %ps, i64 %val, i64 0)
  br label %after_mode

any_loser:
  %lp_p = getelementptr inbounds i8, ptr %frame, i64 152
  %lp = load ptr, ptr %lp_p, align 8
  %l_ign = atomicrmw add ptr %lp, i64 1 seq_cst, align 8
  br label %after_mode

after_mode:
  %dec_if = atomicrmw sub ptr %if_p, i64 1 seq_cst, align 8
  %all_done = icmp eq i64 %cmp1, %tot
  br i1 %all_done, label %finish, label %keep_alive

finish:
  br i1 %is_any, label %finish_any, label %finish_all

finish_all:
  call preserve_nonecc void @cev_frame_complete(ptr %w, ptr %frame, i32 0, i64 %sum1, i64 %cmp1)
  musttail call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)
  ret void

finish_any:
  call preserve_nonecc void @cev_frame_complete(ptr %w, ptr %frame, i32 0, i64 0, i64 0)
  musttail call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)
  ret void

keep_alive:
  musttail call preserve_nonecc void @cev_reentrant_yield(ptr %w, ptr %frame)
  ret void
}

define preserve_nonecc void @task_reentrant_driver_step(ptr %w, ptr %frame) {
entry:
  %sqe = alloca %CevSqe, align 8
  %ip_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 3
  %ip = load i32, ptr %ip_p, align 8
  %is0 = icmp eq i32 %ip, 0
  br i1 %is0, label %s0, label %s1

s0:
  %n_p = getelementptr inbounds i8, ptr %frame, i64 64
  %n = load i64, ptr %n_p, align 8
  %mode_p = getelementptr inbounds i8, ptr %frame, i64 72
  %mode = load i64, ptr %mode_p, align 8
  %rp_p = getelementptr inbounds i8, ptr %frame, i64 80
  %rp = load ptr, ptr %rp_p, align 8
  %lp_p = getelementptr inbounds i8, ptr %frame, i64 88
  %lp = load ptr, ptr %lp_p, align 8

  %af = call preserve_nonecc ptr @cev_frame_alloc(ptr %w, i64 256)
  %af_fn = getelementptr inbounds %CevFrameHdr, ptr %af, i32 0, i32 0
  store ptr @task_reentrant_any_step, ptr %af_fn, align 8
  %af_par = getelementptr inbounds %CevFrameHdr, ptr %af, i32 0, i32 1
  store ptr %frame, ptr %af_par, align 8
  %af_fl = getelementptr inbounds %CevFrameHdr, ptr %af, i32 0, i32 5
  store i8 28, ptr %af_fl, align 1
  %af_ps = getelementptr inbounds %CevFrameHdr, ptr %af, i32 0, i32 6
  store i16 0, ptr %af_ps, align 2

  ; Hold ownership (mbox_head = SENTINEL = 1) while spawning children.
  %af_mh = getelementptr inbounds i8, ptr %af, i64 64
  %sent = inttoptr i64 1 to ptr
  store ptr %sent, ptr %af_mh, align 8
  %af_lq = getelementptr inbounds i8, ptr %af, i64 72
  store ptr null, ptr %af_lq, align 8

  %af_tot = getelementptr inbounds i8, ptr %af, i64 96
  store i64 %n, ptr %af_tot, align 8
  %af_cmp = getelementptr inbounds i8, ptr %af, i64 104
  store i64 0, ptr %af_cmp, align 8
  %af_sum = getelementptr inbounds i8, ptr %af, i64 112
  store i64 0, ptr %af_sum, align 8
  %af_if = getelementptr inbounds i8, ptr %af, i64 120
  store i64 0, ptr %af_if, align 8
  %af_rp = getelementptr inbounds i8, ptr %af, i64 128
  store ptr %rp, ptr %af_rp, align 8
  %af_md = getelementptr inbounds i8, ptr %af, i64 136
  store i64 %mode, ptr %af_md, align 8
  %af_dl = getelementptr inbounds i8, ptr %af, i64 144
  store i64 0, ptr %af_dl, align 8
  %af_lp = getelementptr inbounds i8, ptr %af, i64 152
  store ptr %lp, ptr %af_lp, align 8

  ; Count any-frame in rt->active_tasks (CEV_FRM_F_COUNTED).
  %rt_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 0
  %rt = load ptr, ptr %rt_p, align 8
  %act_p = getelementptr inbounds i8, ptr %rt, i64 256
  %act_ign = atomicrmw add ptr %act_p, i64 1 seq_cst, align 8

  %op_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 0
  %fl_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 1
  %sl_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 2
  %kd_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 3
  %tg_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 4
  %ud_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 5
  %ax_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 6
  %a0_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 7, i32 0
  %fn_i = ptrtoint ptr @task_reentrant_child_step to i64
  %af_i = ptrtoint ptr %af to i64
  br label %spawn_loop

spawn_loop:
  %i = phi i64 [ 1, %s0 ], [ %i1, %spawn_loop ]
  store i16 1, ptr %op_p, align 8
  store i16 0, ptr %fl_p, align 2
  %i16 = trunc i64 %i to i16
  store i16 %i16, ptr %sl_p, align 4
  store i16 0, ptr %kd_p, align 2
  store i64 %fn_i, ptr %tg_p, align 8
  store i64 %af_i, ptr %ud_p, align 8
  store i64 128, ptr %ax_p, align 8
  store i64 %i, ptr %a0_p, align 8
  call preserve_nonecc void @cev_sq_submit_new(ptr %w, ptr %sqe)
  %i1 = add i64 %i, 1
  %more = icmp sle i64 %i1, %n
  br i1 %more, label %spawn_loop, label %suspend

suspend:
  store i32 1, ptr %ip_p, align 8
  musttail call preserve_nonecc void @cev_reentrant_enter(ptr %w, ptr %af)
  ret void

s1:
  %in0_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 7, i32 4, i32 0
  %in0 = load i64, ptr %in0_p, align 8
  %in1_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 7, i32 4, i32 1
  %in1 = load i64, ptr %in1_p, align 8
  %cqe_d = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 14
  %dt_p = getelementptr inbounds %CevCqe, ptr %cqe_d, i32 0, i32 1
  store i32 0, ptr %dt_p, align 8
  %dp0_p = getelementptr inbounds %CevCqe, ptr %cqe_d, i32 0, i32 4, i32 0
  store i64 %in0, ptr %dp0_p, align 8
  %dp1_p = getelementptr inbounds %CevCqe, ptr %cqe_d, i32 0, i32 4, i32 1
  store i64 %in1, ptr %dp1_p, align 8
  musttail call preserve_nonecc void @cev_fast_ret_cqe(ptr %w, ptr %frame)
  ret void
}

define i64 @test_get_reentrant_driver_fn() {
entry:
  %a = ptrtoint ptr @task_reentrant_driver_step to i64
  ret i64 %a
}

; ---------------------------------------------------------------------------
; C2 (P1-2): @offload single-slot mailbox affinity + 1000x stress + shutdown
; ---------------------------------------------------------------------------

; Dedicated offload leaf task:
;   frame+64: sleep_ms (i64)
;   frame+72: tid_before (i64)
; Returns p0 = tid_before, p1 = tid_after via cev_fast_ret_cqe.
define preserve_nonecc void @task_offload_sleep_step(ptr %w, ptr %frame) {
entry:
  %ip_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 3
  %ip = load i32, ptr %ip_p, align 8
  %is0 = icmp eq i32 %ip, 0
  br i1 %is0, label %s0, label %s1

s0:
  %tid0 = call i64 @test_current_tid()
  %t0_p = getelementptr inbounds i8, ptr %frame, i64 72
  store i64 %tid0, ptr %t0_p, align 8
  %ms_p = getelementptr inbounds i8, ptr %frame, i64 64
  %ms = load i64, ptr %ms_p, align 8
  store i32 1, ptr %ip_p, align 8
  call void @cev_os_timer_arm(ptr %w, ptr %frame, i64 %ms)
  musttail call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)
  ret void

s1:
  %t0_p1 = getelementptr inbounds i8, ptr %frame, i64 72
  %tid0_v = load i64, ptr %t0_p1, align 8
  %tid1 = call i64 @test_current_tid()
  %cqe_d = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 14
  %dt_p = getelementptr inbounds %CevCqe, ptr %cqe_d, i32 0, i32 1
  store i32 0, ptr %dt_p, align 8
  %dp0_p = getelementptr inbounds %CevCqe, ptr %cqe_d, i32 0, i32 4, i32 0
  store i64 %tid0_v, ptr %dp0_p, align 8
  %dp1_p = getelementptr inbounds %CevCqe, ptr %cqe_d, i32 0, i32 4, i32 1
  store i64 %tid1, ptr %dp1_p, align 8
  musttail call preserve_nonecc void @cev_fast_ret_cqe(ptr %w, ptr %frame)
  ret void
}

; Core-worker driver task:
;   frame+64: remaining iterations (i64)
;   frame+72: sleep_ms per iteration (i64)
;   frame+80: first_tid (i64, initialized to 0)
;   frame+88: mismatch_count (i64, initialized to 0)
; Returns p0 = first_tid, p1 = mismatch_count.
define preserve_nonecc void @task_offload_sleep_loop_step(ptr %w, ptr %frame) {
entry:
  %ip_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 3
  %ip = load i32, ptr %ip_p, align 8
  %is0 = icmp eq i32 %ip, 0
  br i1 %is0, label %s0, label %s1

s0:
  %ft_p0 = getelementptr inbounds i8, ptr %frame, i64 80
  store i64 0, ptr %ft_p0, align 8
  %mm_p0 = getelementptr inbounds i8, ptr %frame, i64 88
  store i64 0, ptr %mm_p0, align 8
  br label %dispatch

s1:
  %in0_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 7, i32 4, i32 0
  %in1_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 7, i32 4, i32 1
  %t0 = load i64, ptr %in0_p, align 8
  %t1 = load i64, ptr %in1_p, align 8
  %same_in_call = icmp eq i64 %t0, %t1
  %nonzero = icmp ne i64 %t0, 0
  %ok_call = and i1 %same_in_call, %nonzero

  %ft_p = getelementptr inbounds i8, ptr %frame, i64 80
  %ft = load i64, ptr %ft_p, align 8
  %ft_unset = icmp eq i64 %ft, 0
  %ft_new = select i1 %ft_unset, i64 %t0, i64 %ft
  store i64 %ft_new, ptr %ft_p, align 8
  %same_pool = icmp eq i64 %t0, %ft_new
  %all_ok = and i1 %ok_call, %same_pool

  %mm_p = getelementptr inbounds i8, ptr %frame, i64 88
  %mm = load i64, ptr %mm_p, align 8
  %mm_inc = add i64 %mm, 1
  %mm_next = select i1 %all_ok, i64 %mm, i64 %mm_inc
  store i64 %mm_next, ptr %mm_p, align 8

  %rem_p1 = getelementptr inbounds i8, ptr %frame, i64 64
  %rem1 = load i64, ptr %rem_p1, align 8
  %rem_dec = sub i64 %rem1, 1
  store i64 %rem_dec, ptr %rem_p1, align 8
  br label %dispatch

dispatch:
  %rem_p = getelementptr inbounds i8, ptr %frame, i64 64
  %rem = load i64, ptr %rem_p, align 8
  %done = icmp sle i64 %rem, 0
  br i1 %done, label %finish, label %submit_next

submit_next:
  %ms_p = getelementptr inbounds i8, ptr %frame, i64 72
  %ms = load i64, ptr %ms_p, align 8
  %sqe = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 13
  %op_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 0
  store i16 1, ptr %op_p, align 8
  %fl_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 1
  store i16 0, ptr %fl_p, align 2
  %sl_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 2
  store i16 0, ptr %sl_p, align 4
  %kd_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 3
  store i16 0, ptr %kd_p, align 2
  %tg_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 4
  %fn_i = ptrtoint ptr @task_offload_sleep_step to i64
  store i64 %fn_i, ptr %tg_p, align 8
  %ud_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 5
  %f_i = ptrtoint ptr %frame to i64
  store i64 %f_i, ptr %ud_p, align 8
  %ax_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 6
  store i64 128, ptr %ax_p, align 8
  %a0_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 7, i32 0
  store i64 %ms, ptr %a0_p, align 8
  store i32 1, ptr %ip_p, align 8
  call void @cev_os_offload_sqe(ptr %w)
  musttail call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)
  ret void

finish:
  %ft_fin_p = getelementptr inbounds i8, ptr %frame, i64 80
  %ft_fin = load i64, ptr %ft_fin_p, align 8
  %mm_fin_p = getelementptr inbounds i8, ptr %frame, i64 88
  %mm_fin = load i64, ptr %mm_fin_p, align 8
  call preserve_nonecc void @cev_frame_complete(ptr %w, ptr %frame, i32 0, i64 %ft_fin, i64 %mm_fin)
  musttail call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)
  ret void
}
