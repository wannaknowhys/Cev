; runtime/cev_rt.ll -- Platform-independent Cev runtime core (preserve_nonecc)
;
; Matches runtime/cev_rt.h byte-for-byte (verified by _Static_assert in cev_os.c).
; No target datalayout or triple is hardcoded so Clang compiles this file cleanly
; for both Windows x86_64 and Linux x86_64.

%CevSqe = type { i16, i16, i16, i16, i64, i64, i64, [4 x i64] }
; 0: opcode, 1: flags, 2: slot, 3: kind, 4: target, 5: user_data, 6: aux, 7: args[4] (64 bytes)

%CevCqe = type { i64, i32, i16, i16, [2 x i64] }
; 0: user_data, 1: tag (0 = Ok, nonzero = errno), 2: flags, 3: slot, 4: payload[2] (32 bytes)

%CevFrameHdr = type { ptr, ptr, ptr, i32, i8, i8, i16, %CevCqe }
%CevMboxNode = type { ptr, i64, ptr, i32, i8, i8, i16, %CevCqe }
%CevReentrantHdr = type { ptr, ptr, [2 x i64] }
; 0: step_fn, 1: parent, 2: next_ready, 3: ip, 4: size_class, 5: flags, 6: parent_slot, 7: inbox (64 bytes)

%CevRing = type { ptr, ptr, i64, i64, i64, [3 x i64], i64, [7 x i64] }
; 0: slots, 1: seqs, 2: mask, 3: elem_size, 4: enqueue_pos, 6: dequeue_pos (128 bytes)

%CevWorker = type { ptr, i32, i32, [6 x ptr], i32, i32, i64, i64, i64, i64, i64, i64, i64, %CevSqe, %CevCqe, i64, i64, i64, i64 }
; 0: rt, 1: worker_id, 2: cq_budget_rem, 3: freelists[6],
; 4: slice_budget, 5: is_dedicated, 6: deadline_ticks,
; 7: frames_allocated, 8: frames_freed, 9: steps_executed,
; 10: sqes_pushed, 11: cqes_pushed, 12: preemptions,
; 13: scratch_sqe (64B), 14: scratch_cqe (32B),
; 15: fast_calls, 16: fast_returns, 17: fast_yields, 18: pad_tail (256 bytes)

%CevRt = type { %CevRing, %CevRing, i64, i32, i32, i32, i32, ptr, ptr, i64, [2 x i64], %CevCqe, [4 x i64] }
; 0: sq, 1: cq, 2: active_tasks, 3: parked_workers, 4: shutdown, 5: overflow_count,
; 6: num_workers, 7: workers, 8: os_state, 9: root_done, 10: [slice_ticks, pad], 11: root_cqe (384 bytes)

declare void @llvm.memcpy.p0.p0.i64(ptr noalias writeonly, ptr noalias readonly, i64, i1 immarg)

; Compile-time stats toggle (driver flips `true` -> `false` when stats are disabled).
; Public %CevWorker layout remains 100% invariant regardless of this flag.
@cev_rt_stats_compiled = internal constant i1 true

; Single-writer monotonic increment: compiles to plain load+add+store (no lock prefix)
; when enabled, and folds to 0 instructions under -O2/-O3/-Os when disabled.
define internal void @cev_stat_inc(ptr %p) alwaysinline {
entry:
  %on = load i1, ptr @cev_rt_stats_compiled
  br i1 %on, label %inc, label %done
inc:
  %v = load atomic i64, ptr %p monotonic, align 8
  %v1 = add i64 %v, 1
  store atomic i64 %v1, ptr %p monotonic, align 8
  br label %done
done:
  ret void
}

; Slow-path OS helpers in runtime/cev_os.c (ccc).
declare ptr @cev_os_slab_refill(ptr, i32)
declare ptr @cev_os_oversize_alloc(ptr, i64)
declare void @cev_os_oversize_free(ptr, ptr)
declare void @cev_os_overflow_push(ptr, ptr)
declare ptr @cev_os_overflow_pop(ptr)
declare void @cev_os_wake_one(ptr)
declare void @cev_os_wake_all(ptr)
declare void @cev_os_timer_arm(ptr, ptr, i64)
declare void @cev_os_worker_park(ptr)
declare i32 @cev_os_check_timeslice(ptr)
declare void @cev_os_ded_arm(ptr, ptr)
declare void @cev_os_ded_deliver(ptr, ptr, ptr)
declare ptr @cev_os_ded_wait(ptr)

; ---------------------------------------------------------------------------
; 1-cycle amortized timeslice check
; ---------------------------------------------------------------------------

define internal preserve_nonecc i1 @cev_check_slice_expired(ptr %w) {
entry:
  %ded_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 5
  %ded = load i32, ptr %ded_p, align 4
  %is_ded = icmp ne i32 %ded, 0
  br i1 %is_ded, label %ok, label %check_budget

check_budget:
  %sb_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 4
  %sb = load i32, ptr %sb_p, align 4
  %sb1 = sub i32 %sb, 1
  store i32 %sb1, ptr %sb_p, align 4
  %expired_budget = icmp sle i32 %sb1, 0
  br i1 %expired_budget, label %slow_clock, label %ok

slow_clock:
  %res = call i32 @cev_os_check_timeslice(ptr %w)
  %hit = icmp ne i32 %res, 0
  ret i1 %hit

ok:
  ret i1 false
}

; ---------------------------------------------------------------------------
; Lock-free Vyukov bounded MPMC inline ring operations
; ---------------------------------------------------------------------------

define internal preserve_nonecc i1 @cev_ring_try_push(ptr %ring, ptr %elem, i64 %elem_bytes) {
entry:
  %slots_p = getelementptr inbounds %CevRing, ptr %ring, i32 0, i32 0
  %slots = load ptr, ptr %slots_p, align 8
  %seqs_p = getelementptr inbounds %CevRing, ptr %ring, i32 0, i32 1
  %seqs = load ptr, ptr %seqs_p, align 8
  %mask_p = getelementptr inbounds %CevRing, ptr %ring, i32 0, i32 2
  %mask = load i64, ptr %mask_p, align 8
  %enq_p = getelementptr inbounds %CevRing, ptr %ring, i32 0, i32 4
  %pos0 = load atomic i64, ptr %enq_p monotonic, align 8
  br label %loop

loop:
  %pos = phi i64 [ %pos0, %entry ], [ %pos_next, %retry ]
  %idx = and i64 %pos, %mask
  %seq_p = getelementptr inbounds i64, ptr %seqs, i64 %idx
  %seq = load atomic i64, ptr %seq_p acquire, align 8
  %diff = sub i64 %seq, %pos
  %is_free = icmp eq i64 %diff, 0
  br i1 %is_free, label %try_claim, label %check_full

check_full:
  %is_full = icmp slt i64 %diff, 0
  br i1 %is_full, label %fail, label %reload

reload:
  %pos_r = load atomic i64, ptr %enq_p monotonic, align 8
  br label %retry

try_claim:
  %pos_inc = add i64 %pos, 1
  %cas = cmpxchg weak ptr %enq_p, i64 %pos, i64 %pos_inc monotonic monotonic, align 8
  %ok = extractvalue { i64, i1 } %cas, 1
  br i1 %ok, label %write_slot, label %cas_fail

cas_fail:
  %pos_c = extractvalue { i64, i1 } %cas, 0
  br label %retry

retry:
  %pos_next = phi i64 [ %pos_r, %reload ], [ %pos_c, %cas_fail ]
  br label %loop

write_slot:
  %byte_off = mul i64 %idx, %elem_bytes
  %dst = getelementptr inbounds i8, ptr %slots, i64 %byte_off
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %dst, ptr align 8 %elem, i64 %elem_bytes, i1 false)
  store atomic i64 %pos_inc, ptr %seq_p release, align 8
  ret i1 true

fail:
  ret i1 false
}

define internal preserve_nonecc i1 @cev_ring_try_pop(ptr %ring, ptr %out_elem, i64 %elem_bytes) {
entry:
  %slots_p = getelementptr inbounds %CevRing, ptr %ring, i32 0, i32 0
  %slots = load ptr, ptr %slots_p, align 8
  %seqs_p = getelementptr inbounds %CevRing, ptr %ring, i32 0, i32 1
  %seqs = load ptr, ptr %seqs_p, align 8
  %mask_p = getelementptr inbounds %CevRing, ptr %ring, i32 0, i32 2
  %mask = load i64, ptr %mask_p, align 8
  %deq_p = getelementptr inbounds %CevRing, ptr %ring, i32 0, i32 6
  %pos0 = load atomic i64, ptr %deq_p monotonic, align 8
  br label %loop

loop:
  %pos = phi i64 [ %pos0, %entry ], [ %pos_next, %retry ]
  %idx = and i64 %pos, %mask
  %seq_p = getelementptr inbounds i64, ptr %seqs, i64 %idx
  %seq = load atomic i64, ptr %seq_p acquire, align 8
  %expected = add i64 %pos, 1
  %diff = sub i64 %seq, %expected
  %is_ready = icmp eq i64 %diff, 0
  br i1 %is_ready, label %try_claim, label %check_empty

check_empty:
  %is_empty = icmp slt i64 %diff, 0
  br i1 %is_empty, label %fail, label %reload

reload:
  %pos_r = load atomic i64, ptr %deq_p monotonic, align 8
  br label %retry

try_claim:
  %cas = cmpxchg weak ptr %deq_p, i64 %pos, i64 %expected monotonic monotonic, align 8
  %ok = extractvalue { i64, i1 } %cas, 1
  br i1 %ok, label %read_slot, label %cas_fail

cas_fail:
  %pos_c = extractvalue { i64, i1 } %cas, 0
  br label %retry

retry:
  %pos_next = phi i64 [ %pos_r, %reload ], [ %pos_c, %cas_fail ]
  br label %loop

read_slot:
  %byte_off = mul i64 %idx, %elem_bytes
  %src = getelementptr inbounds i8, ptr %slots, i64 %byte_off
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %out_elem, ptr align 8 %src, i64 %elem_bytes, i1 false)
  %cap = add i64 %mask, 1
  %next_seq = add i64 %pos, %cap
  store atomic i64 %next_seq, ptr %seq_p release, align 8
  ret i1 true

fail:
  ret i1 false
}

; ---------------------------------------------------------------------------
; Per-worker size-class frame allocator (64, 128, 256, 512, 1024, 2048 bytes)
; ---------------------------------------------------------------------------

define preserve_nonecc ptr @cev_frame_alloc(ptr %w, i64 %bytes) {
entry:
  %fa_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 7
  call void @cev_stat_inc(ptr %fa_p)

  %c0 = icmp ule i64 %bytes, 64
  br i1 %c0, label %cls_sel, label %chk1
chk1:
  %c1 = icmp ule i64 %bytes, 128
  br i1 %c1, label %cls_sel, label %chk2
chk2:
  %c2 = icmp ule i64 %bytes, 256
  br i1 %c2, label %cls_sel, label %chk3
chk3:
  %c3 = icmp ule i64 %bytes, 512
  br i1 %c3, label %cls_sel, label %chk4
chk4:
  %c4 = icmp ule i64 %bytes, 1024
  br i1 %c4, label %cls_sel, label %chk5
chk5:
  %c5 = icmp ule i64 %bytes, 2048
  br i1 %c5, label %cls_sel, label %oversize

cls_sel:
  %cls = phi i32 [ 0, %entry ], [ 1, %chk1 ], [ 2, %chk2 ], [ 3, %chk3 ], [ 4, %chk4 ], [ 5, %chk5 ]
  %fl_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 3, i32 %cls
  %head = load ptr, ptr %fl_p, align 8
  %has_head = icmp ne ptr %head, null
  br i1 %has_head, label %pop_fast, label %refill

pop_fast:
  %next_p = getelementptr inbounds %CevFrameHdr, ptr %head, i32 0, i32 2
  %next = load ptr, ptr %next_p, align 8
  store ptr %next, ptr %fl_p, align 8
  %cls_i8_f = trunc i32 %cls to i8
  br label %init_hdr

refill:
  %fresh = call ptr @cev_os_slab_refill(ptr %w, i32 %cls)
  %cls_i8_r = trunc i32 %cls to i8
  br label %init_hdr

oversize:
  %big = call ptr @cev_os_oversize_alloc(ptr %w, i64 %bytes)
  br label %init_hdr

init_hdr:
  %frame = phi ptr [ %head, %pop_fast ], [ %fresh, %refill ], [ %big, %oversize ]
  %sc_val = phi i8 [ %cls_i8_f, %pop_fast ], [ %cls_i8_r, %refill ], [ -1, %oversize ]
  %nr_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 2
  store ptr null, ptr %nr_p, align 8
  %ip_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 3
  store i32 0, ptr %ip_p, align 8
  %sc_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 4
  store i8 %sc_val, ptr %sc_p, align 4
  %flgs_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 5
  store i8 0, ptr %flgs_p, align 1
  %ps_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 6
  store i16 0, ptr %ps_p, align 2
  ret ptr %frame
}

define preserve_nonecc void @cev_frame_free(ptr %w, ptr %frame) {
entry:
  %ff_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 8
  call void @cev_stat_inc(ptr %ff_p)

  %sc_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 4
  %sc = load i8, ptr %sc_p, align 4
  %is_slab = icmp ult i8 %sc, 6
  br i1 %is_slab, label %push_slab, label %free_big

push_slab:
  %cls = zext i8 %sc to i32
  %fl_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 3, i32 %cls
  %head = load ptr, ptr %fl_p, align 8
  %nr_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 2
  store ptr %head, ptr %nr_p, align 8
  store ptr %frame, ptr %fl_p, align 8
  ret void

free_big:
  call void @cev_os_oversize_free(ptr %w, ptr %frame)
  ret void
}

; ---------------------------------------------------------------------------
; SQE materialization & submission
; ---------------------------------------------------------------------------

define internal preserve_nonecc ptr @cev_materialize_sqe(ptr %w, ptr %sqe, i1 %is_counted) {
entry:
  %op_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 0
  %op = load i16, ptr %op_p, align 8
  %target_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 4
  %target_i = load i64, ptr %target_p, align 8
  %target_ptr = inttoptr i64 %target_i to ptr
  %is_resume = icmp eq i16 %op, 2
  br i1 %is_resume, label %resume_existing, label %call_new

resume_existing:
  ret ptr %target_ptr

call_new:
  ; Clamp frame size >= 128 so 32-byte inline args always fit at offset 64..96.
  %aux_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 6
  %aux = load i64, ptr %aux_p, align 8
  %lt128 = icmp ult i64 %aux, 128
  %alloc_bytes = select i1 %lt128, i64 128, i64 %aux
  %frame = call preserve_nonecc ptr @cev_frame_alloc(ptr %w, i64 %alloc_bytes)

  %fn_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 0
  store ptr %target_ptr, ptr %fn_p, align 8

  %ud_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 5
  %ud_i = load i64, ptr %ud_p, align 8
  %parent_ptr = inttoptr i64 %ud_i to ptr
  %par_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 1
  store ptr %parent_ptr, ptr %par_p, align 8

  %sflags_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 1
  %sflags = load i16, ptr %sflags_p, align 2
  %is_root = and i16 %sflags, 32
  %is_det = and i16 %sflags, 16
  %root_b = icmp ne i16 %is_root, 0
  %det_b = icmp ne i16 %is_det, 0
  %ff0 = select i1 %root_b, i8 1, i8 0
  %ff1 = select i1 %det_b, i8 2, i8 0
  %ff_cnt = select i1 %is_counted, i8 16, i8 0
  %ff_a = or i8 %ff0, %ff1
  %fflags = or i8 %ff_a, %ff_cnt
  %ffl_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 5
  store i8 %fflags, ptr %ffl_p, align 1

  %slot_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 2
  %slot = load i16, ptr %slot_p, align 4
  %ps_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 6
  store i16 %slot, ptr %ps_p, align 2

  %args_src = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 7
  %args_dst = getelementptr inbounds i8, ptr %frame, i64 64
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %args_dst, ptr align 8 %args_src, i64 32, i1 false)
  ret ptr %frame
}

define preserve_nonecc void @cev_sq_schedule_frame(ptr %w, ptr %frame) {
entry:
  %sqe = alloca %CevSqe, align 8
  %rt_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 0
  %rt = load ptr, ptr %rt_p, align 8
  %sp_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 10
  call void @cev_stat_inc(ptr %sp_p)

  %op_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 0
  store i16 2, ptr %op_p, align 8
  %fl_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 1
  store i16 0, ptr %fl_p, align 2
  %sl_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 2
  store i16 0, ptr %sl_p, align 4
  %kd_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 3
  store i16 0, ptr %kd_p, align 2
  %tg_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 4
  %f_i = ptrtoint ptr %frame to i64
  store i64 %f_i, ptr %tg_p, align 8
  %ud_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 5
  store i64 0, ptr %ud_p, align 8
  %ax_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 6
  store i64 0, ptr %ax_p, align 8

  %sq_ring = getelementptr inbounds %CevRt, ptr %rt, i32 0, i32 0
  %pushed = call preserve_nonecc i1 @cev_ring_try_push(ptr %sq_ring, ptr %sqe, i64 64)
  br i1 %pushed, label %maybe_wake, label %overflow

maybe_wake:
  fence seq_cst
  %pk_p = getelementptr inbounds %CevRt, ptr %rt, i32 0, i32 3
  %pk = load atomic i32, ptr %pk_p seq_cst, align 8
  %any_parked = icmp sgt i32 %pk, 0
  br i1 %any_parked, label %wake, label %done

wake:
  call void @cev_os_wake_one(ptr %rt)
  ret void

overflow:
  call void @cev_os_overflow_push(ptr %rt, ptr %frame)
  ret void

done:
  ret void
}

define preserve_nonecc void @cev_spawn_frame(ptr %w, ptr %child_frame) {
entry:
  %rt_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 0
  %rt = load ptr, ptr %rt_p, align 8
  %fl_p = getelementptr inbounds %CevFrameHdr, ptr %child_frame, i32 0, i32 5
  %fl = load i8, ptr %fl_p, align 1
  %fl_c = or i8 %fl, 16
  store i8 %fl_c, ptr %fl_p, align 1
  %act_p = getelementptr inbounds %CevRt, ptr %rt, i32 0, i32 2
  %old = atomicrmw add ptr %act_p, i64 1 seq_cst, align 8
  call preserve_nonecc void @cev_sq_schedule_frame(ptr %w, ptr %child_frame)
  ret void
}

define preserve_nonecc void @cev_sq_submit_new(ptr %w, ptr %sqe) {
entry:
  %rt_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 0
  %rt = load ptr, ptr %rt_p, align 8
  %act_p = getelementptr inbounds %CevRt, ptr %rt, i32 0, i32 2
  %old = atomicrmw add ptr %act_p, i64 1 seq_cst, align 8

  %sp_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 10
  call void @cev_stat_inc(ptr %sp_p)

  %sq_ring = getelementptr inbounds %CevRt, ptr %rt, i32 0, i32 0
  %pushed = call preserve_nonecc i1 @cev_ring_try_push(ptr %sq_ring, ptr %sqe, i64 64)
  br i1 %pushed, label %maybe_wake, label %overflow

maybe_wake:
  fence seq_cst
  %pk_p = getelementptr inbounds %CevRt, ptr %rt, i32 0, i32 3
  %pk = load atomic i32, ptr %pk_p seq_cst, align 8
  %any_parked = icmp sgt i32 %pk, 0
  br i1 %any_parked, label %wake, label %done

wake:
  call void @cev_os_wake_one(ptr %rt)
  ret void

overflow:
  %frame = call preserve_nonecc ptr @cev_materialize_sqe(ptr %w, ptr %sqe, i1 true)
  call void @cev_os_overflow_push(ptr %rt, ptr %frame)
  ret void

done:
  ret void
}

; ---------------------------------------------------------------------------
; ---------------------------------------------------------------------------
; Reentrant frame lock-free MPSC mailbox & single-owner serialized dispatch
;
; CevReentrantHdr at frame + 64:
;   mbox_head (atomic ptr):
;     NULL (0)      = IDLE (unowned, empty)
;     SENTINEL (1)  = ACTIVE (owned/scheduled, MPSC stack empty)
;     ptr           = ACTIVE (owned/scheduled, Treiber stack of CevMboxNode)
;   local_queue (ptr): consumer-private FIFO drain list (reversed stack)
; ---------------------------------------------------------------------------

define preserve_nonecc void @cev_reentrant_post(ptr %w, ptr %target, ptr %cqe_src) {
entry:
  %node = call preserve_nonecc ptr @cev_frame_alloc(ptr %w, i64 64)
  %dst_cqe = getelementptr inbounds %CevMboxNode, ptr %node, i32 0, i32 7
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %dst_cqe, ptr align 8 %cqe_src, i64 32, i1 false)
  %rh = getelementptr inbounds i8, ptr %target, i64 64
  %head_p = getelementptr inbounds %CevReentrantHdr, ptr %rh, i32 0, i32 0
  %sentinel = inttoptr i64 1 to ptr
  %old0 = load atomic ptr, ptr %head_p monotonic, align 8
  br label %cas_loop

cas_loop:
  %old = phi ptr [ %old0, %entry ], [ %fail_val, %cas_retry ]
  %was_idle = icmp eq ptr %old, null
  %nxt_val = select i1 %was_idle, ptr %sentinel, ptr %old
  store ptr %nxt_val, ptr %node, align 8
  %res = cmpxchg ptr %head_p, ptr %old, ptr %node acq_rel monotonic, align 8
  %ok = extractvalue { ptr, i1 } %res, 1
  br i1 %ok, label %cas_ok, label %cas_retry

cas_retry:
  %fail_val = extractvalue { ptr, i1 } %res, 0
  br label %cas_loop

cas_ok:
  br i1 %was_idle, label %schedule, label %done

schedule:
  call preserve_nonecc void @cev_sq_schedule_frame(ptr %w, ptr %target)
  ret void

done:
  ret void
}

define internal preserve_nonecc i1 @cev_reentrant_pop(ptr %w, ptr %frame) {
entry:
  %rh = getelementptr inbounds i8, ptr %frame, i64 64
  %head_p = getelementptr inbounds %CevReentrantHdr, ptr %rh, i32 0, i32 0
  %lq_p = getelementptr inbounds %CevReentrantHdr, ptr %rh, i32 0, i32 1
  %sentinel = inttoptr i64 1 to ptr
  %lq0 = load ptr, ptr %lq_p, align 8
  %has_lq = icmp ne ptr %lq0, null
  br i1 %has_lq, label %pop_local, label %drain_head

pop_local:
  %node = phi ptr [ %lq0, %entry ], [ %rev_head, %rev_done ]
  %next = load ptr, ptr %node, align 8
  store ptr %next, ptr %lq_p, align 8
  %src_cqe = getelementptr inbounds %CevMboxNode, ptr %node, i32 0, i32 7
  %dst_inbox = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 7
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %dst_inbox, ptr align 8 %src_cqe, i64 32, i1 false)
  call preserve_nonecc void @cev_frame_free(ptr %w, ptr %node)
  ret i1 true

drain_head:
  %stack = atomicrmw xchg ptr %head_p, ptr %sentinel acq_rel, align 8
  %is_sent = icmp eq ptr %stack, %sentinel
  %is_null = icmp eq ptr %stack, null
  %empty = or i1 %is_sent, %is_null
  br i1 %empty, label %try_idle, label %rev_loop

rev_loop:
  %cur = phi ptr [ %stack, %drain_head ], [ %nxt, %rev_cont ]
  %prev = phi ptr [ null, %drain_head ], [ %cur, %rev_cont ]
  %nxt = load ptr, ptr %cur, align 8
  store ptr %prev, ptr %cur, align 8
  %end_s = icmp eq ptr %nxt, %sentinel
  %end_n = icmp eq ptr %nxt, null
  %is_end = or i1 %end_s, %end_n
  br i1 %is_end, label %rev_done, label %rev_cont

rev_cont:
  br label %rev_loop

rev_done:
  %rev_head = phi ptr [ %cur, %rev_loop ]
  br label %pop_local

try_idle:
  %idle_res = cmpxchg ptr %head_p, ptr %sentinel, ptr null acq_rel acquire, align 8
  %went_idle = extractvalue { ptr, i1 } %idle_res, 1
  br i1 %went_idle, label %ret_false, label %drain_head

ret_false:
  ret i1 false
}

define preserve_nonecc void @cev_reentrant_enter(ptr %w, ptr %frame) {
entry:
  %got = call preserve_nonecc i1 @cev_reentrant_pop(ptr %w, ptr %frame)
  br i1 %got, label %run_step, label %idle

run_step:
  %st_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 9
  call void @cev_stat_inc(ptr %st_p)
  %fn_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 0
  %fn = load ptr, ptr %fn_p, align 8
  musttail call preserve_nonecc void %fn(ptr %w, ptr %frame)
  ret void

idle:
  musttail call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)
  ret void
}

define preserve_nonecc void @cev_reentrant_yield(ptr %w, ptr %frame) {
entry:
  %expired = call preserve_nonecc i1 @cev_check_slice_expired(ptr %w)
  br i1 %expired, label %preempt, label %continue_drain

continue_drain:
  musttail call preserve_nonecc void @cev_reentrant_enter(ptr %w, ptr %frame)
  ret void

preempt:
  %pr_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 12
  call void @cev_stat_inc(ptr %pr_p)
  call preserve_nonecc void @cev_sq_schedule_frame(ptr %w, ptr %frame)
  musttail call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)
  ret void
}

define preserve_nonecc void @cev_deliver_cqe(ptr %w, ptr %parent, i32 %tag, i16 %slot, i64 %p0, i64 %p1) {
entry:
  %cqe = alloca %CevCqe, align 8
  %has_p = icmp ne ptr %parent, null
  br i1 %has_p, label %build, label %done

build:
  %rt_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 0
  %rt = load ptr, ptr %rt_p, align 8
  %c_ud_p = getelementptr inbounds %CevCqe, ptr %cqe, i32 0, i32 0
  %parent_i = ptrtoint ptr %parent to i64
  store i64 %parent_i, ptr %c_ud_p, align 8
  %c_tag_p = getelementptr inbounds %CevCqe, ptr %cqe, i32 0, i32 1
  store i32 %tag, ptr %c_tag_p, align 8
  %c_fl_p = getelementptr inbounds %CevCqe, ptr %cqe, i32 0, i32 2
  store i16 0, ptr %c_fl_p, align 4
  %c_sl_p = getelementptr inbounds %CevCqe, ptr %cqe, i32 0, i32 3
  store i16 %slot, ptr %c_sl_p, align 2
  %c_p0 = getelementptr inbounds %CevCqe, ptr %cqe, i32 0, i32 4, i32 0
  store i64 %p0, ptr %c_p0, align 8
  %c_p1 = getelementptr inbounds %CevCqe, ptr %cqe, i32 0, i32 4, i32 1
  store i64 %p1, ptr %c_p1, align 8

  %pfl_p = getelementptr inbounds %CevFrameHdr, ptr %parent, i32 0, i32 5
  %pfl = load i8, ptr %pfl_p, align 1
  %is_re_b = and i8 %pfl, 4
  %is_re = icmp ne i8 %is_re_b, 0
  br i1 %is_re, label %post_reentrant, label %check_ded_parent

post_reentrant:
  call preserve_nonecc void @cev_reentrant_post(ptr %w, ptr %parent, ptr %cqe)
  ret void

check_ded_parent:
  %is_ded_b = and i8 %pfl, 32
  %is_ded_p = icmp ne i8 %is_ded_b, 0
  br i1 %is_ded_p, label %deliver_ded, label %push_cq

deliver_ded:
  call void @cev_os_ded_deliver(ptr %rt, ptr %parent, ptr %cqe)
  ret void

push_cq:
  %cq_ring = getelementptr inbounds %CevRt, ptr %rt, i32 0, i32 1
  %pushed = call preserve_nonecc i1 @cev_ring_try_push(ptr %cq_ring, ptr %cqe, i64 32)
  br i1 %pushed, label %maybe_wake, label %overflow

maybe_wake:
  fence seq_cst
  %pk_p = getelementptr inbounds %CevRt, ptr %rt, i32 0, i32 3
  %pk = load atomic i32, ptr %pk_p seq_cst, align 8
  %any_parked = icmp sgt i32 %pk, 0
  br i1 %any_parked, label %wake_one, label %done

wake_one:
  call void @cev_os_wake_one(ptr %rt)
  ret void

overflow:
  %inbox_p = getelementptr inbounds %CevFrameHdr, ptr %parent, i32 0, i32 7
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %inbox_p, ptr align 8 %cqe, i64 32, i1 false)
  call void @cev_os_overflow_push(ptr %rt, ptr %parent)
  ret void

done:
  ret void
}

; ---------------------------------------------------------------------------
; Callee self-free completion delivery (zero loss on CQ saturation)
; ---------------------------------------------------------------------------

define preserve_nonecc void @cev_frame_complete(ptr %w, ptr %frame, i32 %tag, i64 %p0, i64 %p1) {
entry:
  %cqe = alloca %CevCqe, align 8
  %rt_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 0
  %rt = load ptr, ptr %rt_p, align 8

  ; Read header metadata BEFORE freeing the frame.
  %par_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 1
  %parent = load ptr, ptr %par_p, align 8
  %fl_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 5
  %flags = load i8, ptr %fl_p, align 1
  %ps_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 6
  %slot = load i16, ptr %ps_p, align 2

  call preserve_nonecc void @cev_frame_free(ptr %w, ptr %frame)

  %cp_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 11
  call void @cev_stat_inc(ptr %cp_p)

  %c_ud_p = getelementptr inbounds %CevCqe, ptr %cqe, i32 0, i32 0
  %parent_i = ptrtoint ptr %parent to i64
  store i64 %parent_i, ptr %c_ud_p, align 8
  %c_tag_p = getelementptr inbounds %CevCqe, ptr %cqe, i32 0, i32 1
  store i32 %tag, ptr %c_tag_p, align 8
  %c_fl_p = getelementptr inbounds %CevCqe, ptr %cqe, i32 0, i32 2
  %c_sl_p = getelementptr inbounds %CevCqe, ptr %cqe, i32 0, i32 3
  store i16 %slot, ptr %c_sl_p, align 2
  %c_p0 = getelementptr inbounds %CevCqe, ptr %cqe, i32 0, i32 4, i32 0
  store i64 %p0, ptr %c_p0, align 8
  %c_p1 = getelementptr inbounds %CevCqe, ptr %cqe, i32 0, i32 4, i32 1
  store i64 %p1, ptr %c_p1, align 8

  %cq_ring = getelementptr inbounds %CevRt, ptr %rt, i32 0, i32 1
  %is_root_b = and i8 %flags, 1
  %is_root = icmp ne i8 %is_root_b, 0
  br i1 %is_root, label %complete_root, label %check_detached

complete_root:
  store i16 32, ptr %c_fl_p, align 4
  %rc_p = getelementptr inbounds %CevRt, ptr %rt, i32 0, i32 11
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %rc_p, ptr align 8 %cqe, i64 32, i1 false)
  %rd_p = getelementptr inbounds %CevRt, ptr %rt, i32 0, i32 9
  store atomic i64 1, ptr %rd_p release, align 8
  %ignored_r = call preserve_nonecc i1 @cev_ring_try_push(ptr %cq_ring, ptr %cqe, i64 32)
  br label %finish_active

check_detached:
  %is_det_b = and i8 %flags, 2
  %is_det = icmp ne i8 %is_det_b, 0
  br i1 %is_det, label %complete_detached, label %check_parent

complete_detached:
  store i16 16, ptr %c_fl_p, align 4
  %ignored_d = call preserve_nonecc i1 @cev_ring_try_push(ptr %cq_ring, ptr %cqe, i64 32)
  br label %finish_active

check_parent:
  %has_parent = icmp ne ptr %parent, null
  br i1 %has_parent, label %complete_child, label %finish_active

complete_child:
  store i16 0, ptr %c_fl_p, align 4
  %pfl_p = getelementptr inbounds %CevFrameHdr, ptr %parent, i32 0, i32 5
  %pfl = load i8, ptr %pfl_p, align 1
  %is_re_b = and i8 %pfl, 4
  %is_re = icmp ne i8 %is_re_b, 0
  br i1 %is_re, label %complete_reentrant, label %complete_check_ded

complete_reentrant:
  call preserve_nonecc void @cev_reentrant_post(ptr %w, ptr %parent, ptr %cqe)
  br label %finish_active

complete_check_ded:
  %is_ded_b = and i8 %pfl, 32
  %is_ded_p = icmp ne i8 %is_ded_b, 0
  br i1 %is_ded_p, label %complete_ded, label %complete_child_cq

complete_ded:
  call void @cev_os_ded_deliver(ptr %rt, ptr %parent, ptr %cqe)
  br label %finish_active

complete_child_cq:
  %pushed = call preserve_nonecc i1 @cev_ring_try_push(ptr %cq_ring, ptr %cqe, i64 32)
  br i1 %pushed, label %maybe_wake, label %child_overflow

maybe_wake:
  fence seq_cst
  %pk_p = getelementptr inbounds %CevRt, ptr %rt, i32 0, i32 3
  %pk = load atomic i32, ptr %pk_p seq_cst, align 8
  %any_parked = icmp sgt i32 %pk, 0
  br i1 %any_parked, label %wake_one, label %finish_active

wake_one:
  call void @cev_os_wake_one(ptr %rt)
  br label %finish_active

child_overflow:
  ; Deliver directly into parent->inbox and enqueue parent intrusively (zero malloc).
  %inbox_p = getelementptr inbounds %CevFrameHdr, ptr %parent, i32 0, i32 7
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %inbox_p, ptr align 8 %cqe, i64 32, i1 false)
  call void @cev_os_overflow_push(ptr %rt, ptr %parent)
  br label %finish_active

finish_active:
  %cnt_b = and i8 %flags, 16
  %is_counted = icmp ne i8 %cnt_b, 0
  br i1 %is_counted, label %dec_active, label %done

dec_active:
  %act_p = getelementptr inbounds %CevRt, ptr %rt, i32 0, i32 2
  %prev = atomicrmw sub ptr %act_p, i64 1 seq_cst, align 8
  %was_last = icmp eq i64 %prev, 1
  br i1 %was_last, label %wake_all, label %done

wake_all:
  call void @cev_os_wake_all(ptr %rt)
  ret void

done:
  ret void
}

; ---------------------------------------------------------------------------
; Per-worker scratch_sqe / scratch_cqe fast-path musttail hops
; ---------------------------------------------------------------------------

define preserve_nonecc void @cev_fast_call_sqe(ptr %w, ptr %unused) {
entry:
  %sqe_copy = alloca %CevSqe, align 8
  %expired = call preserve_nonecc i1 @cev_check_slice_expired(ptr %w)
  br i1 %expired, label %preempt, label %fast_hop

fast_hop:
  %fc_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 15
  call void @cev_stat_inc(ptr %fc_p)

  %st_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 9
  call void @cev_stat_inc(ptr %st_p)

  %sqe_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 13
  %callee = call preserve_nonecc ptr @cev_materialize_sqe(ptr %w, ptr %sqe_p, i1 false)
  %fn_p = getelementptr inbounds %CevFrameHdr, ptr %callee, i32 0, i32 0
  %fn = load ptr, ptr %fn_p, align 8
  musttail call preserve_nonecc void %fn(ptr %w, ptr %callee)
  ret void

preempt:
  %pr_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 12
  call void @cev_stat_inc(ptr %pr_p)

  %sqe_src = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 13
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %sqe_copy, ptr align 8 %sqe_src, i64 64, i1 false)
  call preserve_nonecc void @cev_sq_submit_new(ptr %w, ptr %sqe_copy)
  musttail call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)
  ret void
}

define preserve_nonecc void @cev_fast_ret_cqe(ptr %w, ptr %frame) {
entry:
  %cqe_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 14
  %tag_p = getelementptr inbounds %CevCqe, ptr %cqe_p, i32 0, i32 1
  %tag = load i32, ptr %tag_p, align 8
  %p0_p = getelementptr inbounds %CevCqe, ptr %cqe_p, i32 0, i32 4, i32 0
  %p0 = load i64, ptr %p0_p, align 8
  %p1_p = getelementptr inbounds %CevCqe, ptr %cqe_p, i32 0, i32 4, i32 1
  %p1 = load i64, ptr %p1_p, align 8

  %par_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 1
  %parent = load ptr, ptr %par_p, align 8
  %fl_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 5
  %flags = load i8, ptr %fl_p, align 1
  %ps_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 6
  %slot = load i16, ptr %ps_p, align 2

  ; Only uncounted child frames (flags & (ROOT|DETACHED|COUNTED) == 0) take the zero-atomic return.
  %slow_bits = and i8 %flags, 19
  %is_fast_elig = icmp eq i8 %slow_bits, 0
  %has_parent = icmp ne ptr %parent, null
  %can_fast0 = and i1 %is_fast_elig, %has_parent
  br i1 %can_fast0, label %check_parent_re, label %slow_complete

check_parent_re:
  %pfl_fr_p = getelementptr inbounds %CevFrameHdr, ptr %parent, i32 0, i32 5
  %pfl_fr = load i8, ptr %pfl_fr_p, align 1
  %p_re_b = and i8 %pfl_fr, 4
  %p_not_re = icmp eq i8 %p_re_b, 0
  br i1 %p_not_re, label %check_slice, label %slow_complete

check_slice:
  %expired = call preserve_nonecc i1 @cev_check_slice_expired(ptr %w)
  br i1 %expired, label %preempt, label %fast_ret

fast_ret:
  call preserve_nonecc void @cev_frame_free(ptr %w, ptr %frame)

  %c_ud_p = getelementptr inbounds %CevCqe, ptr %cqe_p, i32 0, i32 0
  %parent_i = ptrtoint ptr %parent to i64
  store i64 %parent_i, ptr %c_ud_p, align 8
  %c_fl_p = getelementptr inbounds %CevCqe, ptr %cqe_p, i32 0, i32 2
  store i16 0, ptr %c_fl_p, align 4
  %c_sl_p = getelementptr inbounds %CevCqe, ptr %cqe_p, i32 0, i32 3
  store i16 %slot, ptr %c_sl_p, align 2

  %inbox_p = getelementptr inbounds %CevFrameHdr, ptr %parent, i32 0, i32 7
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %inbox_p, ptr align 8 %cqe_p, i64 32, i1 false)

  %fr_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 16
  call void @cev_stat_inc(ptr %fr_p)

  %st_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 9
  call void @cev_stat_inc(ptr %st_p)

  %pfn_p = getelementptr inbounds %CevFrameHdr, ptr %parent, i32 0, i32 0
  %pfn = load ptr, ptr %pfn_p, align 8
  musttail call preserve_nonecc void %pfn(ptr %w, ptr %parent)
  ret void

preempt:
  %pr_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 12
  call void @cev_stat_inc(ptr %pr_p)
  br label %slow_complete

slow_complete:
  call preserve_nonecc void @cev_frame_complete(ptr %w, ptr %frame, i32 %tag, i64 %p0, i64 %p1)
  %ded_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 5
  %ded = load i32, ptr %ded_p, align 4
  %is_ded = icmp ne i32 %ded, 0
  br i1 %is_ded, label %ded_done, label %next_async

ded_done:
  ret void

next_async:
  musttail call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)
  ret void
}

define preserve_nonecc void @cev_fast_yield(ptr %w, ptr %frame) {
entry:
  %expired = call preserve_nonecc i1 @cev_check_slice_expired(ptr %w)
  br i1 %expired, label %preempt, label %keep_going

keep_going:
  %fy_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 17
  call void @cev_stat_inc(ptr %fy_p)

  %fn_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 0
  %fn = load ptr, ptr %fn_p, align 8
  musttail call preserve_nonecc void %fn(ptr %w, ptr %frame)
  ret void

preempt:
  %pr_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 12
  call void @cev_stat_inc(ptr %pr_p)

  call preserve_nonecc void @cev_sq_schedule_frame(ptr %w, ptr %frame)
  musttail call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)
  ret void
}

; ---------------------------------------------------------------------------
; Main preserve_nonecc worker dispatch loop (musttail ring)
; ---------------------------------------------------------------------------

define preserve_nonecc void @cev_worker_next(ptr %w, ptr %unused) {
entry:
  %sqe_buf = alloca %CevSqe, align 8
  %cqe_buf = alloca %CevCqe, align 8
  %wn_ded_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 5
  %wn_ded = load i32, ptr %wn_ded_p, align 4
  %wn_is_ded = icmp ne i32 %wn_ded, 0
  br i1 %wn_is_ded, label %ded_wait, label %core_entry

ded_wait:
  %ded_frame = call ptr @cev_os_ded_wait(ptr %w)
  %ded_has = icmp ne ptr %ded_frame, null
  br i1 %ded_has, label %ded_resume, label %exit

ded_resume:
  %st_ded_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 9
  call void @cev_stat_inc(ptr %st_ded_p)
  %fn_ded_p = getelementptr inbounds %CevFrameHdr, ptr %ded_frame, i32 0, i32 0
  %fn_ded = load ptr, ptr %fn_ded_p, align 8
  musttail call preserve_nonecc void %fn_ded(ptr %w, ptr %ded_frame)
  ret void

core_entry:
  %rt_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 0
  %rt = load ptr, ptr %rt_p, align 8
  %sd_p = getelementptr inbounds %CevRt, ptr %rt, i32 0, i32 4
  %sd = load atomic i32, ptr %sd_p seq_cst, align 4
  %is_sd = icmp ne i32 %sd, 0
  br i1 %is_sd, label %exit, label %check_budget

check_budget:
  %sq_ring = getelementptr inbounds %CevRt, ptr %rt, i32 0, i32 0
  %cq_ring = getelementptr inbounds %CevRt, ptr %rt, i32 0, i32 1

  %bud_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 2
  %bud = load i32, ptr %bud_p, align 4
  %need_sq = icmp eq i32 %bud, 0
  br i1 %need_sq, label %try_sq_forced, label %cq_loop

try_sq_forced:
  store i32 32, ptr %bud_p, align 4
  %f_ovc_p = getelementptr inbounds %CevRt, ptr %rt, i32 0, i32 5
  %f_ovc = load atomic i32, ptr %f_ovc_p monotonic, align 4
  %f_has_ov = icmp sgt i32 %f_ovc, 0
  br i1 %f_has_ov, label %pop_overflow_forced, label %try_sq_forced_pop

pop_overflow_forced:
  %ov_ff = call ptr @cev_os_overflow_pop(ptr %rt)
  %got_ov_ff = icmp ne ptr %ov_ff, null
  br i1 %got_ov_ff, label %dispatch_ov, label %try_sq_forced_pop

try_sq_forced_pop:
  %got_sq_f = call preserve_nonecc i1 @cev_ring_try_pop(ptr %sq_ring, ptr %sqe_buf, i64 64)
  br i1 %got_sq_f, label %dispatch_sq, label %cq_loop

cq_loop:
  %rem = load i32, ptr %bud_p, align 4
  %rem_zero = icmp eq i32 %rem, 0
  br i1 %rem_zero, label %try_sq, label %cq_pop

cq_pop:
  %got_cq = call preserve_nonecc i1 @cev_ring_try_pop(ptr %cq_ring, ptr %cqe_buf, i64 32)
  br i1 %got_cq, label %inspect_cq, label %cq_empty

cq_empty:
  %ce_ovc_p = getelementptr inbounds %CevRt, ptr %rt, i32 0, i32 5
  %ce_ovc = load atomic i32, ptr %ce_ovc_p monotonic, align 4
  %ce_no_ov = icmp sle i32 %ce_ovc, 0
  br i1 %ce_no_ov, label %cq_empty_reset, label %try_sq

cq_empty_reset:
  store i32 32, ptr %bud_p, align 4
  br label %try_sq

inspect_cq:
  %rem1 = sub i32 %rem, 1
  store i32 %rem1, ptr %bud_p, align 4
  %c_fl_p = getelementptr inbounds %CevCqe, ptr %cqe_buf, i32 0, i32 2
  %c_fl = load i16, ptr %c_fl_p, align 4
  %non_child = and i16 %c_fl, 48
  %is_disc = icmp ne i16 %non_child, 0
  br i1 %is_disc, label %cq_loop, label %chk_parent_ud

chk_parent_ud:
  %c_ud_p = getelementptr inbounds %CevCqe, ptr %cqe_buf, i32 0, i32 0
  %c_ud = load i64, ptr %c_ud_p, align 8
  %ud_null = icmp eq i64 %c_ud, 0
  br i1 %ud_null, label %cq_loop, label %dispatch_cq

dispatch_cq:
  %parent = inttoptr i64 %c_ud to ptr
  %dcq_fl_p = getelementptr inbounds %CevFrameHdr, ptr %parent, i32 0, i32 5
  %dcq_fl = load i8, ptr %dcq_fl_p, align 1
  %dcq_re_b = and i8 %dcq_fl, 4
  %dcq_re = icmp ne i8 %dcq_re_b, 0
  br i1 %dcq_re, label %dispatch_cq_re, label %dispatch_cq_norm

dispatch_cq_re:
  call preserve_nonecc void @cev_reentrant_post(ptr %w, ptr %parent, ptr %cqe_buf)
  br label %cq_loop

dispatch_cq_norm:
  %inbox_p = getelementptr inbounds %CevFrameHdr, ptr %parent, i32 0, i32 7
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %inbox_p, ptr align 8 %cqe_buf, i64 32, i1 false)
  %st_cq_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 9
  call void @cev_stat_inc(ptr %st_cq_p)
  %fn_cq_p = getelementptr inbounds %CevFrameHdr, ptr %parent, i32 0, i32 0
  %fn_cq = load ptr, ptr %fn_cq_p, align 8
  musttail call preserve_nonecc void %fn_cq(ptr %w, ptr %parent)
  ret void

try_sq:
  %sq_ovc_p = getelementptr inbounds %CevRt, ptr %rt, i32 0, i32 5
  %sq_ovc = load atomic i32, ptr %sq_ovc_p monotonic, align 4
  %sq_has_ov = icmp sgt i32 %sq_ovc, 0
  br i1 %sq_has_ov, label %try_sq_ov_fair, label %try_sq_pop

try_sq_ov_fair:
  %ov_rem = load i32, ptr %bud_p, align 4
  %ov_rem1 = sub i32 %ov_rem, 1
  %ov_hit = icmp sle i32 %ov_rem1, 0
  %ov_next = select i1 %ov_hit, i32 8, i32 %ov_rem1
  store i32 %ov_next, ptr %bud_p, align 4
  br i1 %ov_hit, label %pop_overflow_fair, label %try_sq_pop

pop_overflow_fair:
  %ov_fair_frame = call ptr @cev_os_overflow_pop(ptr %rt)
  %got_ov_fair = icmp ne ptr %ov_fair_frame, null
  br i1 %got_ov_fair, label %dispatch_ov, label %try_sq_pop

try_sq_pop:
  %got_sq = call preserve_nonecc i1 @cev_ring_try_pop(ptr %sq_ring, ptr %sqe_buf, i64 64)
  br i1 %got_sq, label %dispatch_sq, label %try_overflow

dispatch_sq:
  %frame_sq = call preserve_nonecc ptr @cev_materialize_sqe(ptr %w, ptr %sqe_buf, i1 true)
  %sq_fl_p = getelementptr inbounds %CevFrameHdr, ptr %frame_sq, i32 0, i32 5
  %sq_fl = load i8, ptr %sq_fl_p, align 1
  %sq_re_b = and i8 %sq_fl, 4
  %sq_re = icmp ne i8 %sq_re_b, 0
  br i1 %sq_re, label %dispatch_sq_re, label %dispatch_sq_norm

dispatch_sq_re:
  musttail call preserve_nonecc void @cev_reentrant_enter(ptr %w, ptr %frame_sq)
  ret void

dispatch_sq_norm:
  %st_sq_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 9
  call void @cev_stat_inc(ptr %st_sq_p)
  %fn_sq_p = getelementptr inbounds %CevFrameHdr, ptr %frame_sq, i32 0, i32 0
  %fn_sq = load ptr, ptr %fn_sq_p, align 8
  musttail call preserve_nonecc void %fn_sq(ptr %w, ptr %frame_sq)
  ret void

try_overflow:
  %ovc_p = getelementptr inbounds %CevRt, ptr %rt, i32 0, i32 5
  %ovc = load atomic i32, ptr %ovc_p acquire, align 8
  %has_ov = icmp sgt i32 %ovc, 0
  br i1 %has_ov, label %pop_overflow, label %check_exit

pop_overflow:
  %ov_idle_frame = call ptr @cev_os_overflow_pop(ptr %rt)
  %got_ov = icmp ne ptr %ov_idle_frame, null
  br i1 %got_ov, label %dispatch_ov, label %check_exit

dispatch_ov:
  %ov_frame = phi ptr [ %ov_idle_frame, %pop_overflow ], [ %ov_fair_frame, %pop_overflow_fair ], [ %ov_ff, %pop_overflow_forced ]
  %ov_fl_p = getelementptr inbounds %CevFrameHdr, ptr %ov_frame, i32 0, i32 5
  %ov_fl = load i8, ptr %ov_fl_p, align 1
  %ov_re_b = and i8 %ov_fl, 4
  %ov_re = icmp ne i8 %ov_re_b, 0
  br i1 %ov_re, label %dispatch_ov_re, label %dispatch_ov_norm

dispatch_ov_re:
  musttail call preserve_nonecc void @cev_reentrant_enter(ptr %w, ptr %ov_frame)
  ret void

dispatch_ov_norm:
  %st_ov_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 9
  call void @cev_stat_inc(ptr %st_ov_p)
  %fn_ov_p = getelementptr inbounds %CevFrameHdr, ptr %ov_frame, i32 0, i32 0
  %fn_ov = load ptr, ptr %fn_ov_p, align 8
  musttail call preserve_nonecc void %fn_ov(ptr %w, ptr %ov_frame)
  ret void

check_exit:
  %act_p = getelementptr inbounds %CevRt, ptr %rt, i32 0, i32 2
  %act = load atomic i64, ptr %act_p seq_cst, align 8
  %done_tasks = icmp sle i64 %act, 0
  br i1 %done_tasks, label %exit, label %park

park:
  call void @cev_os_worker_park(ptr %w)
  musttail call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)
  ret void

exit:
  ret void
}

; ---------------------------------------------------------------------------
; C ABI (ccc) entry bridges invoked once per worker thread / host submit
; ---------------------------------------------------------------------------

define void @cev_rt_worker_enter(ptr %w) {
entry:
  call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)
  ret void
}

define i32 @cev_rt_host_try_push_sq(ptr %rt, ptr %sqe) {
entry:
  %act_p = getelementptr inbounds %CevRt, ptr %rt, i32 0, i32 2
  %old = atomicrmw add ptr %act_p, i64 1 seq_cst, align 8
  %sq_ring = getelementptr inbounds %CevRt, ptr %rt, i32 0, i32 0
  %pushed = call preserve_nonecc i1 @cev_ring_try_push(ptr %sq_ring, ptr %sqe, i64 64)
  br i1 %pushed, label %ok, label %rollback

ok:
  fence seq_cst
  %pk_p = getelementptr inbounds %CevRt, ptr %rt, i32 0, i32 3
  %pk = load atomic i32, ptr %pk_p seq_cst, align 8
  %any_parked = icmp sgt i32 %pk, 0
  br i1 %any_parked, label %wake, label %ret_ok

wake:
  call void @cev_os_wake_one(ptr %rt)
  br label %ret_ok

ret_ok:
  ret i32 1

rollback:
  %rb = atomicrmw sub ptr %act_p, i64 1 seq_cst, align 8
  ret i32 0
}

; ---------------------------------------------------------------------------
; Dedicated blocking-pool C ABI (ccc) bridges
; ---------------------------------------------------------------------------

define void @cev_rt_dedicated_run_sqe(ptr %w, ptr %sqe) {
entry:
  %frame = call preserve_nonecc ptr @cev_materialize_sqe(ptr %w, ptr %sqe, i1 true)
  %st_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 9
  call void @cev_stat_inc(ptr %st_p)
  %fn_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 0
  %fn = load ptr, ptr %fn_p, align 8
  call preserve_nonecc void %fn(ptr %w, ptr %frame)
  ret void
}

define void @cev_rt_dedicated_complete_thunk(ptr %w, ptr %parent, i32 %tag, i64 %p0, i64 %p1) {
entry:
  %cqe = alloca %CevCqe, align 8
  %rt_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 0
  %rt = load ptr, ptr %rt_p, align 8
  %cp_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 11
  call void @cev_stat_inc(ptr %cp_p)

  %has_parent = icmp ne ptr %parent, null
  br i1 %has_parent, label %deliver, label %dec_active

deliver:
  %c_ud_p = getelementptr inbounds %CevCqe, ptr %cqe, i32 0, i32 0
  %parent_i = ptrtoint ptr %parent to i64
  store i64 %parent_i, ptr %c_ud_p, align 8
  %c_tag_p = getelementptr inbounds %CevCqe, ptr %cqe, i32 0, i32 1
  store i32 %tag, ptr %c_tag_p, align 8
  %c_fl_p = getelementptr inbounds %CevCqe, ptr %cqe, i32 0, i32 2
  store i16 0, ptr %c_fl_p, align 4
  %c_sl_p = getelementptr inbounds %CevCqe, ptr %cqe, i32 0, i32 3
  store i16 0, ptr %c_sl_p, align 2
  %c_p0 = getelementptr inbounds %CevCqe, ptr %cqe, i32 0, i32 4, i32 0
  store i64 %p0, ptr %c_p0, align 8
  %c_p1 = getelementptr inbounds %CevCqe, ptr %cqe, i32 0, i32 4, i32 1
  store i64 %p1, ptr %c_p1, align 8

  %dt_pfl_p = getelementptr inbounds %CevFrameHdr, ptr %parent, i32 0, i32 5
  %dt_pfl = load i8, ptr %dt_pfl_p, align 1
  %dt_ded_b = and i8 %dt_pfl, 32
  %dt_is_ded = icmp ne i8 %dt_ded_b, 0
  br i1 %dt_is_ded, label %deliver_ded, label %deliver_cq

deliver_ded:
  call void @cev_os_ded_deliver(ptr %rt, ptr %parent, ptr %cqe)
  br label %dec_active

deliver_cq:
  %cq_ring = getelementptr inbounds %CevRt, ptr %rt, i32 0, i32 1
  %pushed = call preserve_nonecc i1 @cev_ring_try_push(ptr %cq_ring, ptr %cqe, i64 32)
  br i1 %pushed, label %maybe_wake, label %overflow

maybe_wake:
  fence seq_cst
  %pk_p = getelementptr inbounds %CevRt, ptr %rt, i32 0, i32 3
  %pk = load atomic i32, ptr %pk_p seq_cst, align 8
  %any_parked = icmp sgt i32 %pk, 0
  br i1 %any_parked, label %wake_one, label %dec_active

wake_one:
  call void @cev_os_wake_one(ptr %rt)
  br label %dec_active

overflow:
  %inbox_p = getelementptr inbounds %CevFrameHdr, ptr %parent, i32 0, i32 7
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %inbox_p, ptr align 8 %cqe, i64 32, i1 false)
  call void @cev_os_overflow_push(ptr %rt, ptr %parent)
  br label %dec_active

dec_active:
  %act_p = getelementptr inbounds %CevRt, ptr %rt, i32 0, i32 2
  %prev = atomicrmw sub ptr %act_p, i64 1 seq_cst, align 8
  %was_last = icmp eq i64 %prev, 1
  br i1 %was_last, label %wake_all, label %done

wake_all:
  call void @cev_os_wake_all(ptr %rt)
  ret void

done:
  ret void
}

; ---------------------------------------------------------------------------
; Structured concurrency combinators: await.all / await.any (reentrant frames)
;
; CevAwaitAllFrame (128B):
;   [0..63]   CevFrameHdr     (flags = REENTRANT | COUNTED = 20)
;   [64..95]  CevReentrantHdr (mbox_head = SENTINEL(1), local_queue = null)
;   [96..103] remaining: i64
;   [104..111] results_ptr: ptr (nullable; [N x {i64, i64}] in caller frame)
;
; CevAwaitAnyFrame (144B + N * sret_stride):
;   [0..63]   CevFrameHdr     (flags = REENTRANT | ANY | COUNTED = 28)
;   [64..95]  CevReentrantHdr (mbox_head = SENTINEL(1), local_queue = null)
;   [96..103] remaining: i64
;   [104..111] won: i64
;   [112..119] caller_sret: ptr (nullable; >16B destination in caller frame)
;   [120..127] sret_size: i64
;   [128..135] sret_stride: i64
;   [144..]   per-child private sret staging slots (slot * sret_stride)
; ---------------------------------------------------------------------------

define preserve_nonecc ptr @cev_await_all_alloc(ptr %w, ptr %parent, i64 %count, ptr %results_ptr) {
entry:
  %af = call preserve_nonecc ptr @cev_frame_alloc(ptr %w, i64 128)
  %fn_p = getelementptr inbounds %CevFrameHdr, ptr %af, i32 0, i32 0
  store ptr @cev_await_all_step, ptr %fn_p, align 8
  %par_p = getelementptr inbounds %CevFrameHdr, ptr %af, i32 0, i32 1
  store ptr %parent, ptr %par_p, align 8
  %ip_p = getelementptr inbounds %CevFrameHdr, ptr %af, i32 0, i32 3
  store i32 0, ptr %ip_p, align 4
  %fl_p = getelementptr inbounds %CevFrameHdr, ptr %af, i32 0, i32 5
  store i8 20, ptr %fl_p, align 1
  %ps_p = getelementptr inbounds %CevFrameHdr, ptr %af, i32 0, i32 6
  store i16 0, ptr %ps_p, align 2

  %re = getelementptr inbounds i8, ptr %af, i64 64
  %mh_p = getelementptr inbounds %CevReentrantHdr, ptr %re, i32 0, i32 0
  %sent = inttoptr i64 1 to ptr
  store ptr %sent, ptr %mh_p, align 8
  %lq_p = getelementptr inbounds %CevReentrantHdr, ptr %re, i32 0, i32 1
  store ptr null, ptr %lq_p, align 8

  %rem_p = getelementptr inbounds i8, ptr %af, i64 96
  store i64 %count, ptr %rem_p, align 8
  %res_p = getelementptr inbounds i8, ptr %af, i64 104
  store ptr %results_ptr, ptr %res_p, align 8

  %rt_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 0
  %rt = load ptr, ptr %rt_p, align 8
  %act_p = getelementptr inbounds %CevRt, ptr %rt, i32 0, i32 2
  %old = atomicrmw add ptr %act_p, i64 1 seq_cst, align 8
  %aa_ded_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 5
  %aa_ded = load i32, ptr %aa_ded_p, align 4
  %aa_is_ded = icmp ne i32 %aa_ded, 0
  %aa_has_p = icmp ne ptr %parent, null
  %aa_arm = and i1 %aa_is_ded, %aa_has_p
  br i1 %aa_arm, label %arm_ded, label %ret_af

arm_ded:
  call void @cev_os_ded_arm(ptr %w, ptr %parent)
  br label %ret_af

ret_af:
  ret ptr %af
}

define preserve_nonecc void @cev_await_all_step(ptr %w, ptr %frame) {
entry:
  %res_pp = getelementptr inbounds i8, ptr %frame, i64 104
  %res_ptr = load ptr, ptr %res_pp, align 8
  %has_res = icmp ne ptr %res_ptr, null
  br i1 %has_res, label %store_res, label %dec_rem

store_res:
  %sl_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 7, i32 3
  %slot16 = load i16, ptr %sl_p, align 2
  %slot = zext i16 %slot16 to i64
  %tag_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 7, i32 1
  %tag = load i32, ptr %tag_p, align 4
  %p0_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 7, i32 4, i32 0
  %p1_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 7, i32 4, i32 1
  %p0 = load i64, ptr %p0_p, align 8
  %p1 = load i64, ptr %p1_p, align 8
  %off = shl i64 %slot, 5
  %dst_base = getelementptr inbounds i8, ptr %res_ptr, i64 %off
  store i32 %tag, ptr %dst_base, align 4
  %dst0 = getelementptr inbounds i8, ptr %dst_base, i64 8
  store i64 %p0, ptr %dst0, align 8
  %dst1 = getelementptr inbounds i8, ptr %dst_base, i64 16
  store i64 %p1, ptr %dst1, align 8
  br label %dec_rem

dec_rem:
  %rem_p = getelementptr inbounds i8, ptr %frame, i64 96
  %rem = load i64, ptr %rem_p, align 8
  %rem2 = sub i64 %rem, 1
  store i64 %rem2, ptr %rem_p, align 8
  %done = icmp eq i64 %rem2, 0
  br i1 %done, label %all_done, label %more

all_done:
  call preserve_nonecc void @cev_frame_complete(ptr %w, ptr %frame, i32 0, i64 0, i64 0)
  musttail call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)
  ret void

more:
  musttail call preserve_nonecc void @cev_reentrant_yield(ptr %w, ptr %frame)
  ret void
}

define preserve_nonecc ptr @cev_await_any_alloc(ptr %w, ptr %parent, i64 %count, ptr %caller_sret, i64 %sret_size, i64 %sret_stride) {
entry:
  %extra = mul i64 %count, %sret_stride
  %total = add i64 144, %extra
  %af = call preserve_nonecc ptr @cev_frame_alloc(ptr %w, i64 %total)
  %fn_p = getelementptr inbounds %CevFrameHdr, ptr %af, i32 0, i32 0
  store ptr @cev_await_any_step, ptr %fn_p, align 8
  %par_p = getelementptr inbounds %CevFrameHdr, ptr %af, i32 0, i32 1
  store ptr %parent, ptr %par_p, align 8
  %ip_p = getelementptr inbounds %CevFrameHdr, ptr %af, i32 0, i32 3
  store i32 0, ptr %ip_p, align 4
  %fl_p = getelementptr inbounds %CevFrameHdr, ptr %af, i32 0, i32 5
  store i8 28, ptr %fl_p, align 1
  %ps_p = getelementptr inbounds %CevFrameHdr, ptr %af, i32 0, i32 6
  store i16 0, ptr %ps_p, align 2

  %re = getelementptr inbounds i8, ptr %af, i64 64
  %mh_p = getelementptr inbounds %CevReentrantHdr, ptr %re, i32 0, i32 0
  %sent = inttoptr i64 1 to ptr
  store ptr %sent, ptr %mh_p, align 8
  %lq_p = getelementptr inbounds %CevReentrantHdr, ptr %re, i32 0, i32 1
  store ptr null, ptr %lq_p, align 8

  %rem_p = getelementptr inbounds i8, ptr %af, i64 96
  store i64 %count, ptr %rem_p, align 8
  %won_p = getelementptr inbounds i8, ptr %af, i64 104
  store i64 0, ptr %won_p, align 8
  %cs_p = getelementptr inbounds i8, ptr %af, i64 112
  store ptr %caller_sret, ptr %cs_p, align 8
  %ssz_p = getelementptr inbounds i8, ptr %af, i64 120
  store i64 %sret_size, ptr %ssz_p, align 8
  %sst_p = getelementptr inbounds i8, ptr %af, i64 128
  store i64 %sret_stride, ptr %sst_p, align 8

  %rt_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 0
  %rt = load ptr, ptr %rt_p, align 8
  %act_p = getelementptr inbounds %CevRt, ptr %rt, i32 0, i32 2
  %old = atomicrmw add ptr %act_p, i64 1 seq_cst, align 8
  %an_ded_p = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 5
  %an_ded = load i32, ptr %an_ded_p, align 4
  %an_is_ded = icmp ne i32 %an_ded, 0
  %an_has_p = icmp ne ptr %parent, null
  %an_arm = and i1 %an_is_ded, %an_has_p
  br i1 %an_arm, label %arm_ded, label %ret_af

arm_ded:
  call void @cev_os_ded_arm(ptr %w, ptr %parent)
  br label %ret_af

ret_af:
  ret ptr %af
}

define preserve_nonecc void @cev_await_any_step(ptr %w, ptr %frame) {
entry:
  %won_p = getelementptr inbounds i8, ptr %frame, i64 104
  %won = load i64, ptr %won_p, align 8
  %is_first = icmp eq i64 %won, 0
  br i1 %is_first, label %on_winner, label %dec_rem

on_winner:
  store i64 1, ptr %won_p, align 8
  %cs_p = getelementptr inbounds i8, ptr %frame, i64 112
  %caller_sret = load ptr, ptr %cs_p, align 8
  %has_sret = icmp ne ptr %caller_sret, null
  br i1 %has_sret, label %copy_sret, label %deliver

copy_sret:
  %sl_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 7, i32 3
  %slot16 = load i16, ptr %sl_p, align 2
  %slot = zext i16 %slot16 to i64
  %ssz_p = getelementptr inbounds i8, ptr %frame, i64 120
  %sret_sz = load i64, ptr %ssz_p, align 8
  %sst_p = getelementptr inbounds i8, ptr %frame, i64 128
  %sret_st = load i64, ptr %sst_p, align 8
  %off0 = mul i64 %slot, %sret_st
  %off = add i64 144, %off0
  %src = getelementptr inbounds i8, ptr %frame, i64 %off
  call void @llvm.memcpy.p0.p0.i64(ptr align 1 %caller_sret, ptr align 1 %src, i64 %sret_sz, i1 false)
  store ptr null, ptr %cs_p, align 8
  br label %deliver

deliver:
  %tag_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 7, i32 1
  %tag = load i32, ptr %tag_p, align 4
  %p0_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 7, i32 4, i32 0
  %p1_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 7, i32 4, i32 1
  %p0 = load i64, ptr %p0_p, align 8
  %p1 = load i64, ptr %p1_p, align 8
  %par_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 1
  %parent = load ptr, ptr %par_p, align 8
  %ps_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 6
  %pslot = load i16, ptr %ps_p, align 2
  store ptr null, ptr %par_p, align 8
  call preserve_nonecc void @cev_deliver_cqe(ptr %w, ptr %parent, i32 %tag, i16 %pslot, i64 %p0, i64 %p1)
  br label %dec_rem

dec_rem:
  %rem_p = getelementptr inbounds i8, ptr %frame, i64 96
  %rem = load i64, ptr %rem_p, align 8
  %rem2 = sub i64 %rem, 1
  store i64 %rem2, ptr %rem_p, align 8
  %done = icmp eq i64 %rem2, 0
  br i1 %done, label %all_done, label %more

all_done:
  call preserve_nonecc void @cev_frame_complete(ptr %w, ptr %frame, i32 0, i64 0, i64 0)
  musttail call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)
  ret void

more:
  musttail call preserve_nonecc void @cev_reentrant_yield(ptr %w, ptr %frame)
  ret void
}

; ----------------------------------------------------------------------
; Minimal async timer (@__sleep_ms) backed by rt-machine CQE delivery.
; ----------------------------------------------------------------------

define void @cev_rt_timer_fire(ptr %w_timer, ptr %frame) {
entry:
  call preserve_nonecc void @cev_deliver_cqe(ptr %w_timer, ptr %frame, i32 0, i16 0, i64 0, i64 0)
  ret void
}

