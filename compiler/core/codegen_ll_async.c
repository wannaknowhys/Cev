#include "codegen_ll_internal.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

static void emit_shadow_spill_one(LlCg *cg, size_t u) {
    const LlSlotInfo *sl = &cg->slots[u];
    const char *dst = cev_llcg_shadow_frame_ptr(cg, u);
    const char *src = cev_llcg_slot_ptr(cg, u);
    if (sl->size <= 8u) {
        uint64_t al = (sl->align > 8u) ? 8u : (sl->align > 0u ? sl->align : 1u);
        const char *v = cev_llcg_fresh_tmp(cg);
        cev_ll_load(&cg->body_buf, v, sl->ll_ty, src, (uint64_t)((unsigned long long)al));
        cev_ll_store(&cg->body_buf, sl->ll_ty, v, dst, (uint64_t)((unsigned long long)al));
    } else {
        cev_llcg_emit_memcpy_bytes(cg, dst, src, sl->size);
    }
}

static void emit_shadow_reload_one(LlCg *cg, size_t u) {
    const LlSlotInfo *sl = &cg->slots[u];
    const char *src = cev_llcg_shadow_frame_ptr(cg, u);
    const char *dst = cev_llcg_slot_ptr(cg, u);
    if (sl->size <= 8u) {
        uint64_t al = (sl->align > 8u) ? 8u : (sl->align > 0u ? sl->align : 1u);
        const char *v = cev_llcg_fresh_tmp(cg);
        cev_ll_load(&cg->body_buf, v, sl->ll_ty, src, (uint64_t)((unsigned long long)al));
        cev_ll_store(&cg->body_buf, sl->ll_ty, v, dst, (uint64_t)((unsigned long long)al));
    } else {
        cev_llcg_emit_memcpy_bytes(cg, dst, src, sl->size);
    }
}

static void emit_shadow_bitset_spills(LlCg *cg, const uint64_t *bits) {
    if (bits == NULL) return;
    size_t lc = cg->frame_plan.local_count;
    size_t wc = cg->frame_plan.word_count;
    for (size_t w = 0u; w < wc; w++) {
        uint64_t word = bits[w];
        if (word == 0u) continue;
        size_t base = w * 64u;
        size_t limit = (base + 64u < lc) ? 64u : (lc - base);
        for (size_t bit = 0u; bit < limit; bit++) {
            if ((word & (UINT64_C(1) << bit)) != 0u) {
                emit_shadow_spill_one(cg, base + bit);
            }
        }
    }
}

static void emit_shadow_bitset_reloads(LlCg *cg, const uint64_t *bits) {
    if (bits == NULL) return;
    size_t lc = cg->frame_plan.local_count;
    size_t wc = cg->frame_plan.word_count;
    for (size_t w = 0u; w < wc; w++) {
        uint64_t word = bits[w];
        if (word == 0u) continue;
        size_t base = w * 64u;
        size_t limit = (base + 64u < lc) ? 64u : (lc - base);
        for (size_t bit = 0u; bit < limit; bit++) {
            if ((word & (UINT64_C(1) << bit)) != 0u) {
                emit_shadow_reload_one(cg, base + bit);
            }
        }
    }
}

static bool bitset_any(const uint64_t *bits, size_t wc) {
    if (bits == NULL) return false;
    for (size_t w = 0u; w < wc; w++) {
        if (bits[w] != 0u) return true;
    }
    return false;
}

static void emit_cut_spills(LlCg *cg, size_t cut_idx) {
    if (!cg->is_frame_fn || cg->terminated) return;
    if (cg->frame_plan.spill_bits == NULL || cut_idx >= cg->frame_plan.cut_count) return;
    emit_shadow_bitset_spills(
        cg, &cg->frame_plan.spill_bits[cut_idx * cg->frame_plan.word_count]);
}

static void emit_cut_reloads(LlCg *cg, size_t cut_idx) {
    if (!cg->is_frame_fn) return;
    if (cg->frame_plan.reload_bits == NULL || cut_idx >= cg->frame_plan.cut_count) return;
    emit_shadow_bitset_reloads(
        cg, &cg->frame_plan.reload_bits[cut_idx * cg->frame_plan.word_count]);
}

/*
 * Return the LLVM branch target label for CFG edge (from_bb -> to_bb).
 * If frame_plan attached edge spills or reloads to this edge (e.g. loop
 * preheader spill or loop exit / labeled-break reload), emit a lightweight
 * trampoline block into cg->edge_buf and return its label.
 */
static const char *emit_edge_target(LlCg *cg, MirBlockId from_bb, MirBlockId to_bb) {
    if (!cg->is_frame_fn) {
        return cev_llcg_mir_bb_lbl(cg, to_bb);
    }
    const uint64_t *sp_bits = cev_frame_plan_edge_spill_bits(&cg->frame_plan, from_bb, to_bb);
    const uint64_t *rl_bits = cev_frame_plan_edge_reload_bits(&cg->frame_plan, from_bb, to_bb);
    if (!bitset_any(sp_bits, cg->frame_plan.word_count) &&
        !bitset_any(rl_bits, cg->frame_plan.word_count)) {
        return cev_llcg_mir_bb_lbl(cg, to_bb);
    }

    char prefix[48];
    snprintf(prefix, sizeof(prefix), "edge_%u_%u", (unsigned)from_bb, (unsigned)to_bb);
    const char *tramp = cev_llcg_fresh_lbl(cg, prefix);

    CevBuf saved_body = cg->body_buf;
    bool saved_term = cg->terminated;
    cg->body_buf = cg->edge_buf;
    cg->terminated = false;

    cev_llcg_emit_label(cg, tramp);
    emit_shadow_bitset_spills(cg, sp_bits);
    emit_shadow_bitset_reloads(cg, rl_bits);
    cev_llcg_emit_br(cg, cev_llcg_mir_bb_lbl(cg, to_bb));

    cg->edge_buf = cg->body_buf;
    cg->body_buf = saved_body;
    cg->terminated = saved_term;
    return tramp;
}


static void emit_pack_value_to_cqe_regs(LlCg *cg,
                                        const SemaType *ty,
                                        bool has_val,
                                        const MirOperand *val_op,
                                        const char *sret_ptr,
                                        const char **out_tag,
                                        const char **out_p0,
                                        const char **out_p1) {
    *out_tag = "0";
    *out_p0 = "0";
    *out_p1 = "0";
    if (!has_val || ty == NULL || cev_type_is_zst(ty) || val_op == NULL) {
        return;
    }
    if (cev_llcg_is_result_type(ty)) {
        const CevEnumDecl *ed = ty->as.enm.decl;
        if (!ed->has_payload) {
            *out_tag = cev_llcg_emit_mir_operand(cg, val_op);
            return;
        }
        if (cev_llcg_ret_type_uses_sret(ty) && cev_llcg_is_large_aggregate(ty) &&
            (val_op->kind == MIR_OP_LOCAL || val_op->kind == MIR_OP_COMPTIME_VAL)) {
            const char *src_p = (val_op->kind == MIR_OP_LOCAL)
                                    ? cev_llcg_slot_ptr(cg, val_op->as.local)
                                    : cev_llcg_emit_comptime_val_global(cg, val_op->as.comptime_val);
            const char *tv = cev_llcg_fresh_tmp(cg);
            cev_ll_load(&cg->body_buf, tv, "i32", src_p, 1u);
            *out_tag = tv;
            if (sret_ptr != NULL && strcmp(sret_ptr, "null") != 0) {
                const char *is_nn = cev_llcg_fresh_tmp(cg);
                const char *st_lbl = cev_llcg_fresh_lbl(cg, "rsret_st");
                const char *sk_lbl = cev_llcg_fresh_lbl(cg, "rsret_sk");
                cev_ll_icmp(&cg->body_buf, is_nn, "ne", "ptr", sret_ptr, "null");
                cev_llcg_emit_cond_br(cg, is_nn, st_lbl, sk_lbl);
                cev_llcg_emit_label(cg, st_lbl);
                cev_llcg_emit_memmove_bytes(cg, sret_ptr, src_p, cev_ll_type_layout(ty).size);
                cev_llcg_emit_br(cg, sk_lbl);
                cev_llcg_emit_label(cg, sk_lbl);
            }
            return;
        }
        const char *val = cev_llcg_emit_mir_operand(cg, val_op);
        CevStr en = cev_ll_enum_sym(ed);
        const char *tv = cev_llcg_fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = extractvalue %%cev_e_%.*s %s, 0\n",
                       tv, (int)en.len, en.ptr, val);
        *out_tag = tv;
        if (cev_llcg_ret_type_uses_sret(ty)) {
            if (sret_ptr != NULL && strcmp(sret_ptr, "null") != 0) {
                const char *is_nn = cev_llcg_fresh_tmp(cg);
                const char *st_lbl = cev_llcg_fresh_lbl(cg, "rsret_st");
                const char *sk_lbl = cev_llcg_fresh_lbl(cg, "rsret_sk");
                cev_ll_icmp(&cg->body_buf, is_nn, "ne", "ptr", sret_ptr, "null");
                cev_llcg_emit_cond_br(cg, is_nn, st_lbl, sk_lbl);
                cev_llcg_emit_label(cg, st_lbl);
                cev_llcg_emit_store_val(cg, sret_ptr, ty, val);
                cev_llcg_emit_br(cg, sk_lbl);
                cev_llcg_emit_label(cg, sk_lbl);
            }
            return;
        }
        if (cev_llcg_enum_payload_size_bytes(ed) == 0u) {
            return;
        }
        uint32_t pay_ll_idx = cev_llcg_enum_payload_ll_idx(ed);
        const char *pay_ll_ty = cev_llcg_enum_payload_ll_ty(cg, ed);
        const char *pv = cev_llcg_fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = extractvalue %%cev_e_%.*s %s, %u\n",
                       pv, (int)en.len, en.ptr, val, (unsigned)pay_ll_idx);
        size_t tmp_slot = cev_llcg_alloc_alloca_slot_ll(cg, "[2 x i64]", 16u, 8u);
        const char *tmp_p = cev_llcg_slot_ptr(cg, tmp_slot);
        cev_buf_printf(&cg->body_buf, "  store [2 x i64] zeroinitializer, ptr %s, align 8\n", tmp_p);
        cev_buf_printf(&cg->body_buf, "  store %s %s, ptr %s, align 1\n",
                       pay_ll_ty, pv, tmp_p);
        const char *p0_p = cev_llcg_fresh_tmp(cg);
        const char *p1_p = cev_llcg_fresh_tmp(cg);
        const char *p0 = cev_llcg_fresh_tmp(cg);
        const char *p1 = cev_llcg_fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds [2 x i64], ptr %s, i32 0, i32 0\n", p0_p, tmp_p);
        cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds [2 x i64], ptr %s, i32 0, i32 1\n", p1_p, tmp_p);
        cev_ll_load(&cg->body_buf, p0, "i64", p0_p, 8u);
        cev_ll_load(&cg->body_buf, p1, "i64", p1_p, 8u);
        *out_p0 = p0;
        *out_p1 = p1;
        return;
    }

    if (cev_llcg_ret_type_uses_sret(ty)) {
        if (sret_ptr != NULL && strcmp(sret_ptr, "null") != 0) {
            const char *is_nn = cev_llcg_fresh_tmp(cg);
            const char *st_lbl = cev_llcg_fresh_lbl(cg, "rsret_st");
            const char *sk_lbl = cev_llcg_fresh_lbl(cg, "rsret_sk");
            cev_ll_icmp(&cg->body_buf, is_nn, "ne", "ptr", sret_ptr, "null");
            cev_llcg_emit_cond_br(cg, is_nn, st_lbl, sk_lbl);
            cev_llcg_emit_label(cg, st_lbl);
            if (cev_llcg_is_large_aggregate(ty)) {
                cev_llcg_emit_copy_operand_to_ptr(cg, sret_ptr, ty, val_op);
            } else {
                const char *val = cev_llcg_emit_mir_operand(cg, val_op);
                cev_llcg_emit_store_val(cg, sret_ptr, ty, val);
            }
            cev_llcg_emit_br(cg, sk_lbl);
            cev_llcg_emit_label(cg, sk_lbl);
        }
        return;
    }

    const char *val = cev_llcg_emit_mir_operand(cg, val_op);
    size_t tmp_slot = cev_llcg_alloc_alloca_slot_ll(cg, "[2 x i64]", 16u, 8u);
    const char *tmp_p = cev_llcg_slot_ptr(cg, tmp_slot);
    cev_buf_printf(&cg->body_buf, "  store [2 x i64] zeroinitializer, ptr %s, align 8\n", tmp_p);
    cev_llcg_emit_store_val(cg, tmp_p, ty, val);
    const char *p0_p = cev_llcg_fresh_tmp(cg);
    const char *p1_p = cev_llcg_fresh_tmp(cg);
    const char *p0 = cev_llcg_fresh_tmp(cg);
    const char *p1 = cev_llcg_fresh_tmp(cg);
    cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds [2 x i64], ptr %s, i32 0, i32 0\n", p0_p, tmp_p);
    cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds [2 x i64], ptr %s, i32 0, i32 1\n", p1_p, tmp_p);
    cev_ll_load(&cg->body_buf, p0, "i64", p0_p, 8u);
    cev_ll_load(&cg->body_buf, p1, "i64", p1_p, 8u);
    *out_p0 = p0;
    *out_p1 = p1;
}

void cev_llcg_emit_reentrant_reply(LlCg *cg, const MirInst *in) {
    if (cg->terminated) return;
    const SemaType *reply_ty = (cg->cur_fn != NULL) ? cg->cur_fn->resolved_reply_type : NULL;
    bool has_val = in->as.reply.has_val && reply_ty != NULL && !cev_type_is_zst(reply_ty);
    const char *sret_ptr = "null";
    if (has_val && cev_llcg_ret_type_uses_sret(reply_ty)) {
        const char *uh_p = cev_llcg_fresh_tmp(cg);
        const char *sp_p = cev_llcg_fresh_tmp(cg);
        const char *sp_v = cev_llcg_fresh_tmp(cg);
        CevStr fs = cev_ll_fn_sym(cg->cur_fn);
        cev_ll_gep_named(&cg->body_buf, uh_p, "%Frame_", fs, "%frame", 1u);
        cev_ll_gep_struct(&cg->body_buf, sp_p, "%CevUserReentrantHdr", uh_p, CEV_UREENT_HDR_IDX_CUR_SRET);
        cev_ll_load(&cg->body_buf, sp_v, "ptr", sp_p, 8u);
        sret_ptr = sp_v;
    }
    const char *tv = NULL, *p0 = NULL, *p1 = NULL;
    emit_pack_value_to_cqe_regs(cg, reply_ty, has_val, has_val ? &in->as.reply.val : NULL, sret_ptr, &tv, &p0, &p1);
    cev_buf_printf(&cg->body_buf,
                   "  call preserve_nonecc void @cev_reentrant_reply(ptr %%w, ptr %%frame, i32 %s, i64 %s, i64 %s)\n",
                   tv, p0, p1);
}

void cev_llcg_emit_reentrant_send(LlCg *cg,
                                  const char *w_ptr,
                                  const char *caller_ptr,
                                  const MirOperand *callee_op,
                                  const SemaType *re_ty,
                                  const MirOperand *arg_op_or_null,
                                  uint32_t caller_slot,
                                  const char *sret_ptr,
                                  bool suspend_caller,
                                  uint32_t cut_id,
                                  size_t nip) {
    const SemaType *qe_ty = re_ty->as.reentrant.qe_type;
    const char *target_v = cev_llcg_emit_mir_operand(cg, callee_op);
    const char *arg_v = NULL;
    bool has_qe = (arg_op_or_null != NULL && qe_ty != NULL && !cev_type_is_zst(qe_ty));
    bool large_qe = has_qe && cev_llcg_is_large_aggregate(qe_ty);
    if (has_qe && !large_qe) {
        arg_v = cev_llcg_emit_mir_operand(cg, arg_op_or_null);
    }

    uint64_t node_sz = 64u;
    uint64_t qe_off = cev_llcg_reentrant_qe_offset(qe_ty, &node_sz);
    const char *node = cev_llcg_fresh_tmp(cg);
    cev_buf_printf(&cg->body_buf,
                   "  %s = call preserve_nonecc ptr @cev_frame_alloc(ptr %s, i64 %llu)\n",
                   node, w_ptr, (unsigned long long)node_sz);
    if (has_qe) {
        const char *qp = cev_llcg_fresh_tmp(cg);
        cev_ll_gep_byte(&cg->body_buf, qp, node, qe_off);
        if (large_qe) {
            cev_llcg_emit_copy_operand_to_ptr(cg, qp, qe_ty, arg_op_or_null);
        } else {
            cev_llcg_emit_store_val(cg, qp, qe_ty, arg_v);
        }
    }

    if (suspend_caller) {
        emit_cut_spills(cg, cut_id);
        const char *ip_p = cev_llcg_fresh_tmp(cg);
        cev_ll_gep_struct(&cg->body_buf, ip_p, "%CevFrameHdr", "%frame", CEV_FRAME_HDR_IDX_IP);
        cev_buf_printf(&cg->body_buf, "  store i32 %zu, ptr %s, align 8\n", nip, ip_p);
    }
    cev_buf_printf(&cg->body_buf,
                   "  call preserve_nonecc void @cev_reentrant_send(ptr %s, ptr %s, ptr %s, ptr %s, i64 %u, ptr %s)\n",
                   w_ptr, caller_ptr, target_v, node, (unsigned)caller_slot, sret_ptr);
    if (suspend_caller) {
        cev_ll_musttail_step(&cg->body_buf, "@cev_worker_next", "null");
    }
}

static void emit_reentrant_launch(LlCg *cg,
                                  const char *parent_ptr,
                                  const CevFnDecl *decl,
                                  const SemaType *ft,
                                  const MirOperand *args,
                                  uint32_t argc,
                                  uint32_t parent_slot,
                                  const char *sret_ptr,
                                  bool suspend_caller,
                                  uint32_t cut_id,
                                  size_t nip) {
    bool uses_sret = false;
    uint64_t abytes = cev_llcg_fn_args_layout_size(ft, &uses_sret);
    const char *args_ll = cev_llcg_build_args_ll_type(cg, ft);
    CevStr fs = cev_ll_fn_sym(decl);

    const char **arg_vals = NULL;
    if (argc > 0u) {
        arg_vals = cev_arena_alloc(cg->arena, (size_t)argc * sizeof(const char *), sizeof(void *));
        if (arg_vals == NULL) { cg->diags->oom = true; return; }
        for (uint32_t i = 0u; i < argc; i++) {
            if (cev_llcg_is_large_aggregate(ft->as.fn.param_types[i])) {
                arg_vals[i] = NULL;
            } else {
                arg_vals[i] = cev_llcg_emit_mir_operand(cg, &args[i]);
            }
        }
    }

    const char *fsz = cev_llcg_fresh_tmp(cg);
    cev_buf_printf(&cg->body_buf,
                   "  %s = ptrtoint ptr getelementptr (%%Frame_%.*s, ptr null, i32 1) to i64\n",
                   fsz, (int)fs.len, fs.ptr);
    const char *alloc_sz = fsz;
    if (abytes > 32u) {
        const char *tot = cev_llcg_fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = add i64 %s, %llu\n",
                       tot, fsz, (unsigned long long)abytes);
        alloc_sz = tot;
    }

    const char *child = cev_llcg_fresh_tmp(cg);
    cev_buf_printf(&cg->body_buf,
                   "  %s = call preserve_nonecc ptr @cev_frame_alloc(ptr %%w, i64 %s)\n",
                   child, alloc_sz);
    const char *fn_p = cev_llcg_fresh_tmp(cg);
    const char *par_p = cev_llcg_fresh_tmp(cg);
    const char *ps_p = cev_llcg_fresh_tmp(cg);
    cev_ll_gep_struct(&cg->body_buf, fn_p, "%CevFrameHdr", child, CEV_FRAME_HDR_IDX_STEP_FN);
    cev_buf_printf(&cg->body_buf, "  store ptr @cev_fn_%.*s_step, ptr %s, align 8\n",
                   (int)fs.len, fs.ptr, fn_p);
    cev_ll_gep_struct(&cg->body_buf, par_p, "%CevFrameHdr", child, CEV_FRAME_HDR_IDX_PARENT);
    cev_ll_store(&cg->body_buf, "ptr", parent_ptr, par_p, 8u);
    cev_ll_gep_struct(&cg->body_buf, ps_p, "%CevFrameHdr", child, CEV_FRAME_HDR_IDX_PARENT_SLOT);
    cev_buf_printf(&cg->body_buf, "  store i16 %u, ptr %s, align 2\n", (unsigned)parent_slot, ps_p);

    const char *args_slot = cev_llcg_fresh_tmp(cg);
    cev_ll_gep_named(&cg->body_buf, args_slot, "%Frame_", fs, child, 2u);
    const char *pack_dst = args_slot;
    if (abytes > 32u) {
        pack_dst = cev_llcg_fresh_tmp(cg);
        cev_ll_gep_elem(&cg->body_buf, pack_dst, "i8", child, "i64", fsz);
        cev_llcg_emit_memset_zero(cg, pack_dst, abytes);
        const char *pi = cev_llcg_fresh_tmp(cg);
        cev_ll_cast(&cg->body_buf, pi, "ptrtoint", "ptr", pack_dst, "i64");
        cev_ll_store(&cg->body_buf, "i64", pi, args_slot, 8u);
    } else if (uses_sret || argc > 0u) {
        cev_llcg_emit_memset_zero(cg, args_slot, 32u);
    }

    size_t field_idx = 0u;
    if (uses_sret) {
        const char *fp = cev_llcg_fresh_tmp(cg);
        cev_ll_gep_struct(&cg->body_buf, fp, args_ll, pack_dst, (size_t)(field_idx++));
        cev_ll_store(&cg->body_buf, "ptr", sret_ptr, fp, 1u);
    }
    for (uint32_t i = 0u; i < argc; i++) {
        if (cev_type_is_zst(ft->as.fn.param_types[i])) {
            field_idx++;
            continue;
        }
        const char *fp = cev_llcg_fresh_tmp(cg);
        cev_ll_gep_struct(&cg->body_buf, fp, args_ll, pack_dst, (size_t)(field_idx++));
        if (arg_vals[i] == NULL) {
            cev_llcg_emit_copy_operand_to_ptr(cg, fp, ft->as.fn.param_types[i], &args[i]);
        } else {
            cev_llcg_emit_store_val(cg, fp, ft->as.fn.param_types[i], arg_vals[i]);
        }
    }

    if (suspend_caller) {
        emit_cut_spills(cg, cut_id);
        const char *ip_p = cev_llcg_fresh_tmp(cg);
        cev_ll_gep_struct(&cg->body_buf, ip_p, "%CevFrameHdr", "%frame", CEV_FRAME_HDR_IDX_IP);
        cev_buf_printf(&cg->body_buf, "  store i32 %zu, ptr %s, align 8\n", nip, ip_p);
    }
    cev_buf_printf(&cg->body_buf,
                   "  call preserve_nonecc void @cev_reentrant_launch(ptr %%w, ptr %s)\n", child);
    if (suspend_caller) {
        cev_ll_musttail_step(&cg->body_buf, "@cev_worker_next", "null");
    }
}

static const SemaType *await_branch_ret_type(const SemaType *ft) {
    if (ft == NULL) return NULL;
    if (ft->kind == STY_REENTRANT) return ft->as.reentrant.reply_type;
    return ft->as.fn.ret_type;
}

static void emit_fn_return_val(LlCg *cg, bool has_val, const MirOperand *val_op) {
    if (cg->terminated) return;
    if (!cg->is_frame_fn) {
        if (!has_val || cg->cur_ret_type == NULL || cev_type_is_zst(cg->cur_ret_type) || val_op == NULL) {
            cev_buf_puts(&cg->body_buf, "  ret void\n");
        } else {
            const char *rv = cev_llcg_emit_mir_operand(cg, val_op);
            cev_ll_ret(&cg->body_buf, cev_llcg_ll_type(cg, cg->cur_ret_type), rv);
        }
        cg->terminated = true;
        return;
    }
    if (cg->cur_fn != NULL && cg->cur_fn->is_reentrant) {
        const char *sret_ptr = "null";
        if (cg->ret_uses_sret) {
            SemaType ptr_ty;
            memset(&ptr_ty, 0, sizeof(ptr_ty));
            ptr_ty.kind = STY_PTR;
            sret_ptr = cev_llcg_emit_load_val(cg, cev_llcg_slot_ptr(cg, cg->sret_slot), &ptr_ty);
        }
        const char *tv = NULL, *p0 = NULL, *p1 = NULL;
        emit_pack_value_to_cqe_regs(cg, cg->cur_ret_type, has_val, val_op, sret_ptr, &tv, &p0, &p1);
        cev_buf_printf(&cg->body_buf,
                       "  call preserve_nonecc void @cev_reentrant_init_fail(ptr %%w, ptr %%frame, i32 %s, i64 %s, i64 %s)\n",
                       tv, p0, p1);
        cev_ll_musttail_step(&cg->body_buf, "@cev_worker_next", "null");
        cg->terminated = true;
        return;
    }

    const char *cqe_p = cev_llcg_fresh_tmp(cg);
    const char *tag_p = cev_llcg_fresh_tmp(cg);
    const char *p0_p = cev_llcg_fresh_tmp(cg);
    const char *p1_p = cev_llcg_fresh_tmp(cg);
    cev_ll_gep_struct(&cg->body_buf, cqe_p, "%CevWorker", "%w", CEV_WORKER_IDX_SCRATCH_CQE);
    cev_ll_gep_struct(&cg->body_buf, tag_p, "%CevCqe", cqe_p, CEV_CQE_IDX_TAG);
    cev_ll_gep_struct2(&cg->body_buf, p0_p, "%CevCqe", cqe_p, CEV_CQE_IDX_PAYLOAD, 0u);
    cev_ll_gep_struct2(&cg->body_buf, p1_p, "%CevCqe", cqe_p, CEV_CQE_IDX_PAYLOAD, 1u);
    cev_ll_store(&cg->body_buf, "i32", "0", tag_p, 8u);
    cev_ll_store(&cg->body_buf, "i64", "0", p0_p, 8u);
    cev_ll_store(&cg->body_buf, "i64", "0", p1_p, 8u);

    if (has_val && cg->cur_ret_type != NULL && !cev_type_is_zst(cg->cur_ret_type) && val_op != NULL) {
        if (cev_llcg_is_result_type(cg->cur_ret_type)) {
            const CevEnumDecl *ed = cg->cur_ret_type->as.enm.decl;
            if (!ed->has_payload) {
                const char *rv = cev_llcg_emit_mir_operand(cg, val_op);
                cev_ll_store(&cg->body_buf, "i32", rv, tag_p, 4u);
            } else if (cev_llcg_ret_type_uses_sret(cg->cur_ret_type) &&
                       cev_llcg_is_large_aggregate(cg->cur_ret_type) &&
                       (val_op->kind == MIR_OP_LOCAL || val_op->kind == MIR_OP_COMPTIME_VAL)) {
                const char *src_p = (val_op->kind == MIR_OP_LOCAL)
                                        ? cev_llcg_slot_ptr(cg, val_op->as.local)
                                        : cev_llcg_emit_comptime_val_global(cg, val_op->as.comptime_val);
                const char *tv = cev_llcg_fresh_tmp(cg);
                cev_ll_load(&cg->body_buf, tv, "i32", src_p, 1u);
                cev_ll_store(&cg->body_buf, "i32", tv, tag_p, 4u);
                SemaType ptr_ty;
                memset(&ptr_ty, 0, sizeof(ptr_ty));
                ptr_ty.kind = STY_PTR;
                const char *sret_p = cev_llcg_emit_load_val(cg, cev_llcg_slot_ptr(cg, cg->sret_slot), &ptr_ty);
                const char *is_nn = cev_llcg_fresh_tmp(cg);
                const char *st_lbl = cev_llcg_fresh_lbl(cg, "sret_st");
                const char *sk_lbl = cev_llcg_fresh_lbl(cg, "sret_sk");
                cev_ll_icmp(&cg->body_buf, is_nn, "ne", "ptr", sret_p, "null");
                cev_llcg_emit_cond_br(cg, is_nn, st_lbl, sk_lbl);
                cev_llcg_emit_label(cg, st_lbl);
                cev_llcg_emit_memmove_bytes(cg, sret_p, src_p, cev_ll_type_layout(cg->cur_ret_type).size);
                cev_llcg_emit_br(cg, sk_lbl);
                cev_llcg_emit_label(cg, sk_lbl);
            } else {
                const char *rv = cev_llcg_emit_mir_operand(cg, val_op);
                CevStr en = cev_ll_enum_sym(ed);
                const char *tv = cev_llcg_fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = extractvalue %%cev_e_%.*s %s, 0\n",
                               tv, (int)en.len, en.ptr, rv);
                cev_ll_store(&cg->body_buf, "i32", tv, tag_p, 4u);
                if (!cev_llcg_ret_type_uses_sret(cg->cur_ret_type)) {
                    if (cev_llcg_enum_payload_size_bytes(ed) > 0u) {
                        uint32_t pay_ll_idx = cev_llcg_enum_payload_ll_idx(ed);
                        const char *pay_ll_ty = cev_llcg_enum_payload_ll_ty(cg, ed);
                        const char *pv = cev_llcg_fresh_tmp(cg);
                        cev_buf_printf(&cg->body_buf, "  %s = extractvalue %%cev_e_%.*s %s, %u\n",
                                       pv, (int)en.len, en.ptr, rv, (unsigned)pay_ll_idx);
                        cev_buf_printf(&cg->body_buf, "  store %s %s, ptr %s, align 1\n",
                                       pay_ll_ty, pv, p0_p);
                    }
                } else {
                    SemaType ptr_ty;
                    memset(&ptr_ty, 0, sizeof(ptr_ty));
                    ptr_ty.kind = STY_PTR;
                    const char *sret_p = cev_llcg_emit_load_val(cg, cev_llcg_slot_ptr(cg, cg->sret_slot), &ptr_ty);
                    const char *is_nn = cev_llcg_fresh_tmp(cg);
                    const char *st_lbl = cev_llcg_fresh_lbl(cg, "sret_st");
                    const char *sk_lbl = cev_llcg_fresh_lbl(cg, "sret_sk");
                    cev_ll_icmp(&cg->body_buf, is_nn, "ne", "ptr", sret_p, "null");
                    cev_llcg_emit_cond_br(cg, is_nn, st_lbl, sk_lbl);
                    cev_llcg_emit_label(cg, st_lbl);
                    cev_llcg_emit_store_val(cg, sret_p, cg->cur_ret_type, rv);
                    cev_llcg_emit_br(cg, sk_lbl);
                    cev_llcg_emit_label(cg, sk_lbl);
                }
            }
        } else if (!cev_llcg_ret_type_uses_sret(cg->cur_ret_type)) {
            const char *rv = cev_llcg_emit_mir_operand(cg, val_op);
            cev_llcg_emit_store_val(cg, p0_p, cg->cur_ret_type, rv);
        } else {
            SemaType ptr_ty;
            memset(&ptr_ty, 0, sizeof(ptr_ty));
            ptr_ty.kind = STY_PTR;
            const char *sret_p = cev_llcg_emit_load_val(cg, cev_llcg_slot_ptr(cg, cg->sret_slot), &ptr_ty);
            const char *is_nn = cev_llcg_fresh_tmp(cg);
            const char *st_lbl = cev_llcg_fresh_lbl(cg, "sret_st");
            const char *sk_lbl = cev_llcg_fresh_lbl(cg, "sret_sk");
            cev_ll_icmp(&cg->body_buf, is_nn, "ne", "ptr", sret_p, "null");
            cev_llcg_emit_cond_br(cg, is_nn, st_lbl, sk_lbl);
            cev_llcg_emit_label(cg, st_lbl);
            if (cev_llcg_is_large_aggregate(cg->cur_ret_type)) {
                cev_llcg_emit_copy_operand_to_ptr(cg, sret_p, cg->cur_ret_type, val_op);
            } else {
                const char *rv = cev_llcg_emit_mir_operand(cg, val_op);
                cev_llcg_emit_store_val(cg, sret_p, cg->cur_ret_type, rv);
            }
            cev_llcg_emit_br(cg, sk_lbl);
            cev_llcg_emit_label(cg, sk_lbl);
        }
    }

    cev_ll_musttail_step(&cg->body_buf, "@cev_fast_ret_cqe", "%frame");
    cg->terminated = true;
}

static void emit_unpack_cqe_to_ptr(LlCg *cg, const char *dst_ptr, const SemaType *rt,
                                   const char *tag_p, const char *p0_p) {
    if (cev_llcg_is_result_type(rt)) {
        const CevEnumDecl *ed = rt->as.enm.decl;
        const char *tv = cev_llcg_fresh_tmp(cg);
        cev_ll_load(&cg->body_buf, tv, "i32", tag_p, 4u);
        if (!ed->has_payload) {
            cev_ll_store(&cg->body_buf, "i32", tv, dst_ptr, 1u);
        } else {
            cev_llcg_emit_memset_zero(cg, dst_ptr, cev_ll_type_layout(rt).size);
            CevStr en = cev_ll_enum_sym(ed);
            const char *dtp = cev_llcg_fresh_tmp(cg);
            cev_ll_gep_named(&cg->body_buf, dtp, "%cev_e_", en, dst_ptr, 0u);
            cev_ll_store(&cg->body_buf, "i32", tv, dtp, 1u);
            if (cev_llcg_enum_payload_size_bytes(ed) > 0u) {
                const char *pay_ll_ty = cev_llcg_enum_payload_ll_ty(cg, ed);
                const char *pv = cev_llcg_fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = load %s, ptr %s, align 1\n",
                               pv, pay_ll_ty, p0_p);
                const char *dpp = cev_llcg_emit_enum_payload_ptr(cg, ed, dst_ptr);
                cev_buf_printf(&cg->body_buf, "  store %s %s, ptr %s, align 1\n",
                               pay_ll_ty, pv, dpp);
            }
        }
    } else {
        const char *rv = cev_llcg_emit_load_val(cg, p0_p, rt);
        cev_llcg_emit_store_val(cg, dst_ptr, rt, rv);
    }
}


size_t cev_llcg_emit_offload_thunk(LlCg *cg,
                                 const SemaType *ft,
                                 const char *fn_ref,
                                 bool is_direct,
                                 bool is_extern,
                                 const char *args_ll,
                                 bool uses_sret,
                                 char *out_tname,
                                 size_t out_tcap) {
    uint32_t argc = (uint32_t)ft->as.fn.param_count;
    const SemaType *ret_ty = ft->as.fn.ret_type;
    bool has_ret = (ret_ty != NULL && !cev_type_is_zst(ret_ty));
    size_t tid = cg->thunk_id++;
    snprintf(out_tname, out_tcap, "@__cev_blk_thunk_%zu", tid);
    cev_buf_printf(&cg->thunks_buf,
                   "define internal void %s(ptr %%w_ded, ptr %%ap, ptr %%cqe_p) %s{\nentry:\n",
                   out_tname, cg->fn_san_attrs);
    size_t tfi = 0u;
    const char *tcal = fn_ref;
    if (!is_direct) {
        cev_buf_printf(&cg->thunks_buf,
                       "  %%t_cfp = getelementptr inbounds %s, ptr %%ap, i32 0, i32 %zu\n"
                       "  %%t_cal = load ptr, ptr %%t_cfp, align 8\n",
                       args_ll, tfi++);
        tcal = "%t_cal";
    }
    if (uses_sret) {
        cev_buf_printf(&cg->thunks_buf,
                       "  %%t_sfp = getelementptr inbounds %s, ptr %%ap, i32 0, i32 %zu\n"
                       "  %%t_sret = load ptr, ptr %%t_sfp, align 8\n",
                       args_ll, tfi++);
    }
    for (uint32_t i = 0u; i < argc; i++) {
        size_t cur_fi = tfi++;
        if (cev_type_is_zst(ft->as.fn.param_types[i])) continue;
        const char *pty = cev_llcg_ll_type(cg, ft->as.fn.param_types[i]);
        cev_buf_printf(&cg->thunks_buf,
                       "  %%t_afp_%u = getelementptr inbounds %s, ptr %%ap, i32 0, i32 %zu\n"
                       "  %%t_a_%u = load %s, ptr %%t_afp_%u, align 1\n",
                       (unsigned)i, args_ll, cur_fi, (unsigned)i, pty, (unsigned)i);
    }
    const char *rty = has_ret ? cev_llcg_ll_type(cg, ret_ty) : "void";
    if (is_extern) {
        if (!has_ret) cev_buf_printf(&cg->thunks_buf, "  call void %s(", tcal);
        else cev_buf_printf(&cg->thunks_buf, "  %%t_rv = call %s %s(", rty, tcal);
        for (uint32_t i = 0u; i < argc; i++) {
            if (i > 0u) cev_buf_puts(&cg->thunks_buf, ", ");
            cev_buf_printf(&cg->thunks_buf, "%s %%t_a_%u",
                           cev_llcg_ll_type(cg, ft->as.fn.param_types[i]), (unsigned)i);
        }
        cev_buf_puts(&cg->thunks_buf, ")\n");
    } else {
        if (!has_ret) cev_buf_printf(&cg->thunks_buf, "  call preserve_nonecc void %s(ptr %%w_ded", tcal);
        else cev_buf_printf(&cg->thunks_buf, "  %%t_rv = call preserve_nonecc %s %s(ptr %%w_ded", rty, tcal);
        for (uint32_t i = 0u; i < argc; i++) {
            if (cev_type_is_zst(ft->as.fn.param_types[i])) continue;
            cev_buf_printf(&cg->thunks_buf, ", %s %%t_a_%u",
                           cev_llcg_ll_type(cg, ft->as.fn.param_types[i]), (unsigned)i);
        }
        cev_buf_puts(&cg->thunks_buf, ")\n");
    }
    if (has_ret) {
        if (cev_llcg_is_result_type(ret_ty)) {
            const CevEnumDecl *ed = ret_ty->as.enm.decl;
            cev_buf_puts(&cg->thunks_buf,
                         "  %t_tagp = getelementptr inbounds %CevCqe, ptr %cqe_p, i32 0, i32 " CEV_ABI_STR(CEV_CQE_IDX_TAG) "\n");
            if (!ed->has_payload) {
                cev_buf_puts(&cg->thunks_buf, "  store i32 %t_rv, ptr %t_tagp, align 4\n");
            } else {
                CevStr en = cev_ll_enum_sym(ed);
                cev_buf_printf(&cg->thunks_buf, "  %%t_tag = extractvalue %%cev_e_%.*s %%t_rv, 0\n",
                               (int)en.len, en.ptr);
                cev_buf_puts(&cg->thunks_buf, "  store i32 %t_tag, ptr %t_tagp, align 4\n");
                if (uses_sret) {
                    cev_ll_store(&cg->thunks_buf, rty, "%t_rv", "%t_sret", 1u);
                } else if (cev_llcg_enum_payload_size_bytes(ed) > 0u) {
                    uint32_t pay_ll_idx = cev_llcg_enum_payload_ll_idx(ed);
                    const char *pay_ll_ty = cev_llcg_enum_payload_ll_ty(cg, ed);
                    cev_buf_printf(&cg->thunks_buf, "  %%t_pay = extractvalue %%cev_e_%.*s %%t_rv, %u\n",
                                   (int)en.len, en.ptr, (unsigned)pay_ll_idx);
                    cev_buf_puts(&cg->thunks_buf,
                                 "  %t_p0 = getelementptr inbounds %CevCqe, ptr %cqe_p, i32 0, i32 " CEV_ABI_STR(CEV_CQE_IDX_PAYLOAD) ", i32 0\n");
                    cev_buf_printf(&cg->thunks_buf, "  store %s %%t_pay, ptr %%t_p0, align 1\n",
                                   pay_ll_ty);
                }
            }
        } else if (uses_sret) {
            cev_ll_store(&cg->thunks_buf, rty, "%t_rv", "%t_sret", 1u);
        } else {
            cev_buf_puts(&cg->thunks_buf,
                         "  %t_p0 = getelementptr inbounds %CevCqe, ptr %cqe_p, i32 0, i32 " CEV_ABI_STR(CEV_CQE_IDX_PAYLOAD) ", i32 0\n");
            cev_ll_store(&cg->thunks_buf, rty, "%t_rv", "%t_p0", 1u);
        }
    }
    cev_buf_puts(&cg->thunks_buf, "  ret void\n}\n\n");
    return tid;
}

void cev_llcg_emit_extern_await_step_wrapper(LlCg *cg,
                                           const SemaType *ft,
                                           const CevFnDecl *direct_decl,
                                           char *out_step_name,
                                           size_t out_step_cap,
                                           const char **out_args_ll,
                                           uint64_t *out_abytes,
                                           bool *out_uses_sret) {
    bool is_direct = (direct_decl != NULL);
    uint32_t argc = (uint32_t)ft->as.fn.param_count;
    const SemaType *ret_ty = ft->as.fn.ret_type;
    bool uses_sret = cev_llcg_ret_type_uses_sret(ret_ty);
    *out_uses_sret = uses_sret;

    CevBuf tb;
    cev_buf_init(&tb, cg->arena);
    cev_buf_puts(&tb, "{ ");
    size_t fcount = 0u;
    uint64_t off = 0u;
    if (!is_direct) {
        cev_buf_puts(&tb, "ptr");
        off = cev_llcg_align_up(off, 8u) + 8u;
        fcount++;
    }
    if (uses_sret) {
        if (fcount > 0u) cev_buf_puts(&tb, ", ");
        cev_buf_puts(&tb, "ptr");
        off = cev_llcg_align_up(off, 8u) + 8u;
        fcount++;
    }
    for (uint32_t i = 0u; i < argc; i++) {
        if (fcount > 0u) cev_buf_puts(&tb, ", ");
        cev_ll_emit_value_type_to(&tb, ft->as.fn.param_types[i]);
        CevLlLayout ly = cev_ll_type_layout(ft->as.fn.param_types[i]);
        uint64_t al = ly.align > 0u ? ly.align : 1u;
        off = cev_llcg_align_up(off, al) + ly.size;
        fcount++;
    }
    if (fcount == 0u) {
        cev_buf_puts(&tb, "i8");
        off = 1u;
    }
    cev_buf_puts(&tb, " }");
    const char *args_ll = tb.data != NULL ? tb.data : "{ i8 }";
    uint64_t abytes = cev_llcg_align_up(off, 8u);
    *out_args_ll = args_ll;
    *out_abytes = abytes;

    const char *direct_ref = NULL;
    if (is_direct) {
        CevBuf cb;
        cev_buf_init(&cb, cg->arena);
        cev_buf_printf(&cb, "@%.*s", (int)direct_decl->name.len, direct_decl->name.ptr);
        direct_ref = cb.data != NULL ? cb.data : "";
    }
    char tname[64];
    size_t tid = cev_llcg_emit_offload_thunk(cg, ft, direct_ref, is_direct, true, args_ll, uses_sret,
                                    tname, sizeof(tname));
    snprintf(out_step_name, out_step_cap, "@__cev_ext_step_%zu", tid);

    /* 2) Synthesized 2-state preserve_nonecc step function (frame size = 96B). */
    cev_buf_printf(&cg->thunks_buf,
                   "define internal preserve_nonecc void %s(ptr %%w, ptr %%frame) %s{\n"
                   "entry:\n"
                   "  %%ip_p = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_IP) "\n"
                   "  %%ip = load i32, ptr %%ip_p, align 8\n"
                   "  %%is0 = icmp eq i32 %%ip, 0\n"
                   "  br i1 %%is0, label %%s0, label %%s1\n"
                   "s0:\n"
                   "  store i32 1, ptr %%ip_p, align 8\n"
                   "  %%args_slot = getelementptr inbounds i8, ptr %%frame, i64 64\n",
                   out_step_name, cg->fn_san_attrs);
    if (abytes > 32u) {
        cev_buf_puts(&cg->thunks_buf,
                     "  %ap_i = load i64, ptr %args_slot, align 8\n"
                     "  %ap_ptr = inttoptr i64 %ap_i to ptr\n");
    } else {
        cev_buf_puts(&cg->thunks_buf,
                     "  %ap_ptr = getelementptr inbounds i8, ptr %args_slot, i64 0\n");
    }
    cev_buf_printf(&cg->thunks_buf,
                   "  call void @cev_os_offload_thunk(ptr %%w, ptr %%frame, ptr %s, ptr %%ap_ptr)\n"
                   "  musttail call preserve_nonecc void @cev_worker_next(ptr %%w, ptr null)\n"
                   "  ret void\n"
                   "s1:\n"
                   "  %%src_cqe = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_INBOX) "\n"
                   "  %%dst_cqe = getelementptr inbounds %%CevWorker, ptr %%w, i32 0, i32 " CEV_ABI_STR(CEV_WORKER_IDX_SCRATCH_CQE) "\n"
                   "  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %%dst_cqe, ptr align 8 %%src_cqe, i64 32, i1 false)\n"
                   "  musttail call preserve_nonecc void @cev_fast_ret_cqe(ptr %%w, ptr %%frame)\n"
                   "  ret void\n"
                   "}\n\n",
                   tname);
}


static void emit_call_suspend(LlCg *cg, MirBlockId from_bb, const MirTerm *term) {
    uint32_t cut_id = term->as.call_suspend.cut_id;
    size_t nip = (size_t)cut_id + 1u;
    cev_llcg_record_resume_ip(cg, nip);

    MirSuspendKind sk = term->as.call_suspend.susp_kind;
    const SemaType *ft = term->as.call_suspend.fn_type;
    const SemaType *ret_ty = (ft->kind == STY_REENTRANT) ? ft->as.reentrant.reply_type : ft->as.fn.ret_type;
    bool has_ret = (ret_ty != NULL && !cev_type_is_zst(ret_ty));
    bool is_extern = term->as.call_suspend.is_extern;
    bool is_direct = term->as.call_suspend.is_direct;
    uint32_t argc = term->as.call_suspend.arg_count;
    MirLocalId dst = term->as.call_suspend.dst;
    const char *next_lbl = emit_edge_target(cg, from_bb, term->as.call_suspend.resume_bb);

    if (ft->kind == STY_REENTRANT) {
        bool uses_sret = has_ret && cev_llcg_ret_type_uses_sret(ret_ty);
        size_t ret_slot = uses_sret ? cev_llcg_alloc_frame_fixed_slot(cg, ret_ty) : 0u;
        const char *sret_ptr = uses_sret ? cev_llcg_slot_ptr(cg, ret_slot) : "null";
        const MirOperand *arg_op = (argc > 0u) ? &term->as.call_suspend.args[0] : NULL;
        cev_llcg_emit_reentrant_send(cg, "%w", "%frame", &term->as.call_suspend.callee, ft,
                                     arg_op, 0u, sret_ptr, true, cut_id, nip);
        char rlbl[32];
        snprintf(rlbl, sizeof(rlbl), "resume_%zu", nip);
        cev_llcg_emit_label(cg, rlbl);
        emit_cut_reloads(cg, cut_id);
        if (has_ret && dst != MIR_LOCAL_NONE) {
            if (uses_sret) {
                if (cev_llcg_is_large_aggregate(ret_ty)) {
                    cev_llcg_emit_memcpy_bytes(cg, cev_llcg_slot_ptr(cg, dst),
                                               cev_llcg_slot_ptr(cg, ret_slot),
                                               cev_ll_type_layout(ret_ty).size);
                } else {
                    const char *rv = cev_llcg_emit_load_val(cg, cev_llcg_slot_ptr(cg, ret_slot), ret_ty);
                    cev_llcg_emit_store_val(cg, cev_llcg_slot_ptr(cg, dst), ret_ty, rv);
                }
            } else {
                const char *in_tag = cev_llcg_fresh_tmp(cg);
                const char *in_p = cev_llcg_fresh_tmp(cg);
                cev_ll_gep_struct2(&cg->body_buf, in_tag, "%CevFrameHdr", "%frame", CEV_FRAME_HDR_IDX_INBOX, CEV_CQE_IDX_TAG);
                cev_buf_printf(&cg->body_buf,
                               "  %s = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_INBOX) ", i32 " CEV_ABI_STR(CEV_CQE_IDX_PAYLOAD) ", i32 0\n",
                               in_p);
                emit_unpack_cqe_to_ptr(cg, cev_llcg_slot_ptr(cg, dst), ret_ty, in_tag, in_p);
            }
        }
        cev_llcg_emit_br(cg, next_lbl);
        return;
    }

    if (is_direct && term->as.call_suspend.callee.as.fn_decl != NULL &&
        term->as.call_suspend.callee.as.fn_decl->is_reentrant) {
        bool uses_sret = has_ret && cev_llcg_ret_type_uses_sret(ret_ty);
        size_t ret_slot = uses_sret ? cev_llcg_alloc_frame_fixed_slot(cg, ret_ty) : 0u;
        const char *sret_ptr = uses_sret ? cev_llcg_slot_ptr(cg, ret_slot) : "null";
        emit_reentrant_launch(cg, "%frame", term->as.call_suspend.callee.as.fn_decl, ft,
                              term->as.call_suspend.args, argc, 0u, sret_ptr, true, cut_id, nip);
        char rlbl[32];
        snprintf(rlbl, sizeof(rlbl), "resume_%zu", nip);
        cev_llcg_emit_label(cg, rlbl);
        emit_cut_reloads(cg, cut_id);
        if (has_ret && dst != MIR_LOCAL_NONE) {
            if (uses_sret) {
                if (cev_llcg_is_large_aggregate(ret_ty)) {
                    cev_llcg_emit_memcpy_bytes(cg, cev_llcg_slot_ptr(cg, dst),
                                               cev_llcg_slot_ptr(cg, ret_slot),
                                               cev_ll_type_layout(ret_ty).size);
                } else {
                    const char *rv = cev_llcg_emit_load_val(cg, cev_llcg_slot_ptr(cg, ret_slot), ret_ty);
                    cev_llcg_emit_store_val(cg, cev_llcg_slot_ptr(cg, dst), ret_ty, rv);
                }
            } else {
                const char *in_tag = cev_llcg_fresh_tmp(cg);
                const char *in_p = cev_llcg_fresh_tmp(cg);
                cev_ll_gep_struct2(&cg->body_buf, in_tag, "%CevFrameHdr", "%frame", CEV_FRAME_HDR_IDX_INBOX, CEV_CQE_IDX_TAG);
                cev_buf_printf(&cg->body_buf,
                               "  %s = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_INBOX) ", i32 " CEV_ABI_STR(CEV_CQE_IDX_PAYLOAD) ", i32 0\n",
                               in_p);
                emit_unpack_cqe_to_ptr(cg, cev_llcg_slot_ptr(cg, dst), ret_ty, in_tag, in_p);
            }
        }
        cev_llcg_emit_br(cg, next_lbl);
        return;
    }

    if (sk == MIR_SUSP_OFFLOAD_THUNK) {
        /* Path C2: offloaded extern or Track 1 call via dedicated blocking-pool thunk. */
        bool uses_sret = has_ret && cev_llcg_ret_type_uses_sret(ret_ty);
        size_t res_slot = uses_sret ? cev_llcg_alloc_frame_fixed_slot(cg, ret_ty) : 0u;

        const char *fn_ref = NULL;
        if (is_direct) {
            const CevFnDecl *decl = term->as.call_suspend.callee.as.fn_decl;
            CevBuf fb;
            cev_buf_init(&fb, cg->arena);
            if (is_extern) {
                cev_buf_putc(&fb, '@');
                cev_buf_put_str(&fb, decl->name);
            } else {
                cev_buf_puts(&fb, "@cev_fn_");
                cev_buf_put_str(&fb, cev_ll_fn_sym(decl));
            }
            fn_ref = cev_llcg_arena_dup_buf(cg, &fb);
        }

        const char *ded_p = cev_llcg_fresh_tmp(cg);
        const char *ded_v = cev_llcg_fresh_tmp(cg);
        const char *is_ded = cev_llcg_fresh_tmp(cg);
        const char *ded_lbl = cev_llcg_fresh_lbl(cg, "blk_inline");
        const char *off_lbl = cev_llcg_fresh_lbl(cg, "blk_offload");
        cev_ll_gep_struct(&cg->body_buf, ded_p, "%CevWorker", "%w", CEV_WORKER_IDX_IS_DEDICATED);
        cev_ll_load(&cg->body_buf, ded_v, "i32", ded_p, 4u);
        cev_ll_icmp(&cg->body_buf, is_ded, "ne", "i32", ded_v, "0");
        cev_llcg_emit_cond_br(cg, is_ded, ded_lbl, off_lbl);

        /* Fast inline execution when already on a dedicated blocking thread. */
        cev_llcg_emit_label(cg, ded_lbl);
        {
            const char *cal_use = is_direct ? fn_ref : cev_llcg_emit_mir_operand(cg, &term->as.call_suspend.callee);
            const char **dargs = NULL;
            if (argc > 0u) {
                dargs = cev_arena_alloc(cg->arena, (size_t)argc * sizeof(const char *), sizeof(void *));
                if (dargs == NULL) { cg->diags->oom = true; return; }
                for (uint32_t i = 0u; i < argc; i++) {
                    dargs[i] = cev_llcg_emit_mir_operand(cg, &term->as.call_suspend.args[i]);
                }
            }
            const char *rty = cev_llcg_ll_type(cg, ret_ty);
            const char *dv = NULL;
            if (is_extern) {
                if (!has_ret) cev_buf_printf(&cg->body_buf, "  call void %s(", cal_use);
                else {
                    dv = cev_llcg_fresh_tmp(cg);
                    cev_buf_printf(&cg->body_buf, "  %s = call %s %s(", dv, rty, cal_use);
                }
                for (uint32_t i = 0u; i < argc; i++) {
                    if (i > 0u) cev_buf_puts(&cg->body_buf, ", ");
                    cev_buf_printf(&cg->body_buf, "%s %s",
                                   cev_llcg_ll_type(cg, ft->as.fn.param_types[i]), dargs[i]);
                }
                cev_buf_puts(&cg->body_buf, ")\n");
            } else {
                if (!has_ret) {
                    cev_buf_printf(&cg->body_buf, "  call preserve_nonecc void %s(ptr %%w", cal_use);
                } else {
                    dv = cev_llcg_fresh_tmp(cg);
                    cev_buf_printf(&cg->body_buf, "  %s = call preserve_nonecc %s %s(ptr %%w",
                                   dv, rty, cal_use);
                }
                for (uint32_t i = 0u; i < argc; i++) {
                    if (cev_type_is_zst(ft->as.fn.param_types[i])) continue;
                    cev_buf_printf(&cg->body_buf, ", %s %s",
                                   cev_llcg_ll_type(cg, ft->as.fn.param_types[i]), dargs[i]);
                }
                cev_buf_puts(&cg->body_buf, ")\n");
            }
            if (has_ret && dst != MIR_LOCAL_NONE) {
                cev_llcg_emit_store_val(cg, cev_llcg_slot_ptr(cg, dst), ret_ty, dv);
            }
            cev_llcg_emit_br(cg, next_lbl);
        }

        /* Offload to the instance-shared dedicated blocking pool via thunk. */
        cev_llcg_emit_label(cg, off_lbl);
        {
            CevBuf aty;
            cev_buf_init(&aty, cg->arena);
            cev_buf_puts(&aty, "{ ");
            bool first_f = true;
            uint64_t blk_sz = 0u;
            if (!is_direct) {
                cev_buf_puts(&aty, "ptr");
                blk_sz = 8u;
                first_f = false;
            }
            if (uses_sret) {
                if (!first_f) cev_buf_puts(&aty, ", ");
                cev_buf_puts(&aty, "ptr");
                blk_sz = cev_llcg_align_up(blk_sz, 8u) + 8u;
                first_f = false;
            }
            for (uint32_t i = 0u; i < argc; i++) {
                if (!first_f) cev_buf_puts(&aty, ", ");
                CevLlLayout pl = cev_ll_type_layout(ft->as.fn.param_types[i]);
                blk_sz = cev_llcg_align_up(blk_sz, pl.align) + pl.size;
                cev_ll_emit_value_type_to(&aty, ft->as.fn.param_types[i]);
                first_f = false;
            }
            if (first_f) {
                cev_buf_puts(&aty, "i8");
                blk_sz = 1u;
            } else if (blk_sz == 0u) {
                blk_sz = 1u;
            }
            cev_buf_puts(&aty, " }");
            const char *blk_args_ll = cev_llcg_arena_dup_buf(cg, &aty);

            /* Escaping parameter packet read asynchronously by dedicated OS thread. */
            size_t blk_args_slot = cev_llcg_alloc_frame_fixed_slot_ll(cg, blk_args_ll, blk_sz, 8u);
            const char *ap_ptr = cev_llcg_slot_ptr(cg, blk_args_slot);
            size_t fi = 0u;
            if (!is_direct) {
                const char *cv = cev_llcg_emit_mir_operand(cg, &term->as.call_suspend.callee);
                const char *fp = cev_llcg_fresh_tmp(cg);
                cev_ll_gep_struct(&cg->body_buf, fp, blk_args_ll, ap_ptr, (size_t)(fi++));
                cev_ll_store(&cg->body_buf, "ptr", cv, fp, 8u);
            }
            if (uses_sret) {
                const char *fp = cev_llcg_fresh_tmp(cg);
                cev_ll_gep_struct(&cg->body_buf, fp, blk_args_ll, ap_ptr, (size_t)(fi++));
                cev_ll_store(&cg->body_buf, "ptr", cev_llcg_slot_ptr(cg, res_slot), fp, 8u);
            }
            for (uint32_t i = 0u; i < argc; i++) {
                const char *fp = cev_llcg_fresh_tmp(cg);
                cev_ll_gep_struct(&cg->body_buf, fp, blk_args_ll, ap_ptr, (size_t)(fi++));
                if (cev_llcg_is_large_aggregate(ft->as.fn.param_types[i])) {
                    cev_llcg_emit_copy_operand_to_ptr(cg, fp, ft->as.fn.param_types[i], &term->as.call_suspend.args[i]);
                } else {
                    const char *av = cev_llcg_emit_mir_operand(cg, &term->as.call_suspend.args[i]);
                    cev_llcg_emit_store_val(cg, fp, ft->as.fn.param_types[i], av);
                }
            }

            char tname[64];
            (void)cev_llcg_emit_offload_thunk(cg, ft, fn_ref, is_direct, is_extern, blk_args_ll, uses_sret,
                                     tname, sizeof(tname));

            emit_cut_spills(cg, cut_id);
            const char *ip_p = cev_llcg_fresh_tmp(cg);
            cev_ll_gep_struct(&cg->body_buf, ip_p, "%CevFrameHdr", "%frame", CEV_FRAME_HDR_IDX_IP);
            cev_buf_printf(&cg->body_buf, "  store i32 %zu, ptr %s, align 8\n", nip, ip_p);
            cev_buf_printf(&cg->body_buf,
                           "  call void @cev_os_offload_thunk(ptr %%w, ptr %%frame, ptr %s, ptr %s)\n",
                           tname, ap_ptr);
            cev_ll_musttail_step(&cg->body_buf, "@cev_worker_next", "null");
            char rlbl[32];
            snprintf(rlbl, sizeof(rlbl), "resume_%zu", nip);
            cev_llcg_emit_label(cg, rlbl);
            emit_cut_reloads(cg, cut_id);
            if (has_ret && dst != MIR_LOCAL_NONE) {
                if (uses_sret) {
                    if (cev_llcg_is_large_aggregate(ret_ty)) {
                        cev_llcg_emit_memcpy_bytes(cg, cev_llcg_slot_ptr(cg, dst),
                                                   cev_llcg_slot_ptr(cg, res_slot),
                                                   cev_ll_type_layout(ret_ty).size);
                    } else {
                        const char *rv = cev_llcg_emit_load_val(cg, cev_llcg_slot_ptr(cg, res_slot), ret_ty);
                        cev_llcg_emit_store_val(cg, cev_llcg_slot_ptr(cg, dst), ret_ty, rv);
                    }
                } else {
                    const char *in_tag = cev_llcg_fresh_tmp(cg);
                    const char *in_p = cev_llcg_fresh_tmp(cg);
                    cev_ll_gep_struct2(&cg->body_buf, in_tag, "%CevFrameHdr", "%frame", CEV_FRAME_HDR_IDX_INBOX, CEV_CQE_IDX_TAG);
                    cev_buf_printf(&cg->body_buf,
                                   "  %s = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_INBOX) ", i32 " CEV_ABI_STR(CEV_CQE_IDX_PAYLOAD) ", i32 0\n",
                                   in_p);
                    emit_unpack_cqe_to_ptr(cg, cev_llcg_slot_ptr(cg, dst), ret_ty, in_tag, in_p);
                }
            }
            cev_llcg_emit_br(cg, next_lbl);
        }
        return;
    }

    /* Path B & C1: Track 2 Heap Frame call via w->scratch_sqe (fast-path or @offload SQE). */
    bool uses_sret = false;
    uint64_t abytes = cev_llcg_fn_args_layout_size(ft, &uses_sret);
    const char *args_ll = cev_llcg_build_args_ll_type(cg, ft);
    size_t ret_slot = uses_sret ? cev_llcg_alloc_frame_fixed_slot(cg, ret_ty) : 0u;

    const char *sqe_p = cev_llcg_fresh_tmp(cg);
    cev_ll_gep_struct(&cg->body_buf, sqe_p, "%CevWorker", "%w", CEV_WORKER_IDX_SCRATCH_SQE);
    const char *sqe_args_p = cev_llcg_fresh_tmp(cg);
    cev_ll_gep_struct(&cg->body_buf, sqe_args_p, "%CevSqe", sqe_p, CEV_SQE_IDX_ARGS);
    cev_llcg_emit_memset_zero(cg, sqe_args_p, 32u);

    const char *pack_dst = sqe_args_p;
    if (abytes > 32u) {
        size_t out_args_slot = cev_llcg_alloc_frame_fixed_slot_ll(cg, args_ll, abytes, 8u);
        pack_dst = cev_llcg_slot_ptr(cg, out_args_slot);
        cev_llcg_emit_memset_zero(cg, pack_dst, abytes);
        const char *ap_i = cev_llcg_fresh_tmp(cg);
        cev_ll_cast(&cg->body_buf, ap_i, "ptrtoint", "ptr", pack_dst, "i64");
        cev_ll_store(&cg->body_buf, "i64", ap_i, sqe_args_p, 8u);
    }

    size_t field_idx = 0u;
    if (uses_sret) {
        const char *srp = cev_llcg_slot_ptr(cg, ret_slot);
        const char *fp = cev_llcg_fresh_tmp(cg);
        cev_ll_gep_struct(&cg->body_buf, fp, args_ll, pack_dst, (size_t)(field_idx++));
        cev_ll_store(&cg->body_buf, "ptr", srp, fp, 1u);
    }
    for (uint32_t i = 0u; i < argc; i++) {
        const char *fp = cev_llcg_fresh_tmp(cg);
        cev_ll_gep_struct(&cg->body_buf, fp, args_ll, pack_dst, (size_t)(field_idx++));
        if (cev_llcg_is_large_aggregate(ft->as.fn.param_types[i])) {
            cev_llcg_emit_copy_operand_to_ptr(cg, fp, ft->as.fn.param_types[i], &term->as.call_suspend.args[i]);
        } else {
            const char *av = cev_llcg_emit_mir_operand(cg, &term->as.call_suspend.args[i]);
            cev_llcg_emit_store_val(cg, fp, ft->as.fn.param_types[i], av);
        }
    }

    const char *op_p = cev_llcg_fresh_tmp(cg);
    const char *fl_p = cev_llcg_fresh_tmp(cg);
    const char *sl_p = cev_llcg_fresh_tmp(cg);
    const char *kd_p = cev_llcg_fresh_tmp(cg);
    const char *tg_p = cev_llcg_fresh_tmp(cg);
    const char *ud_p = cev_llcg_fresh_tmp(cg);
    const char *ax_p = cev_llcg_fresh_tmp(cg);
    cev_ll_gep_struct(&cg->body_buf, op_p, "%CevSqe", sqe_p, CEV_SQE_IDX_OPCODE);
    cev_ll_store(&cg->body_buf, "i16", "1", op_p, 8u);
    cev_ll_gep_struct(&cg->body_buf, fl_p, "%CevSqe", sqe_p, CEV_SQE_IDX_FLAGS);
    cev_ll_store(&cg->body_buf, "i16", "0", fl_p, 2u);
    cev_ll_gep_struct(&cg->body_buf, sl_p, "%CevSqe", sqe_p, CEV_SQE_IDX_SLOT);
    cev_ll_store(&cg->body_buf, "i16", "0", sl_p, 4u);
    cev_ll_gep_struct(&cg->body_buf, kd_p, "%CevSqe", sqe_p, CEV_SQE_IDX_KIND);
    cev_ll_store(&cg->body_buf, "i16", "0", kd_p, 2u);

    const char *tg_val = cev_llcg_fresh_tmp(cg);
    const char *indirect_fsz = NULL;
    if (is_direct) {
        const CevFnDecl *decl = term->as.call_suspend.callee.as.fn_decl;
        CevStr fs = cev_ll_fn_sym(decl);
        cev_buf_printf(&cg->body_buf, "  %s = ptrtoint ptr @cev_fn_%.*s_step to i64\n",
                       tg_val, (int)fs.len, fs.ptr);
    } else {
        const char *cv = cev_llcg_emit_mir_operand(cg, &term->as.call_suspend.callee);
        const char *step_p = cev_llcg_fresh_tmp(cg);
        const char *step_fn = cev_llcg_fresh_tmp(cg);
        const char *fsz_p = cev_llcg_fresh_tmp(cg);
        indirect_fsz = cev_llcg_fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf,
                       "  %s = getelementptr inbounds %%CevAsyncFnDesc, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_ASYNC_FN_DESC_IDX_STEP_FN) "\n"
                       "  %s = load ptr, ptr %s, align 8\n"
                       "  %s = ptrtoint ptr %s to i64\n"
                       "  %s = getelementptr inbounds %%CevAsyncFnDesc, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_ASYNC_FN_DESC_IDX_FRAME_SIZE) "\n"
                       "  %s = load i64, ptr %s, align 8\n",
                       step_p, cv, step_fn, step_p, tg_val, step_fn, fsz_p, cv, indirect_fsz, fsz_p);
    }
    cev_ll_gep_struct(&cg->body_buf, tg_p, "%CevSqe", sqe_p, CEV_SQE_IDX_TARGET);
    cev_ll_store(&cg->body_buf, "i64", tg_val, tg_p, 8u);

    const char *ud_val = cev_llcg_fresh_tmp(cg);
    cev_buf_printf(&cg->body_buf, "  %s = ptrtoint ptr %%frame to i64\n", ud_val);
    cev_ll_gep_struct(&cg->body_buf, ud_p, "%CevSqe", sqe_p, CEV_SQE_IDX_USER_DATA);
    cev_ll_store(&cg->body_buf, "i64", ud_val, ud_p, 8u);

    cev_ll_gep_struct(&cg->body_buf, ax_p, "%CevSqe", sqe_p, CEV_SQE_IDX_AUX);
    if (is_direct) {
        const CevFnDecl *decl = term->as.call_suspend.callee.as.fn_decl;
        CevStr fs = cev_ll_fn_sym(decl);
        const char *fsz = cev_llcg_fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf,
                       "  %s = ptrtoint ptr getelementptr (%%Frame_%.*s, ptr null, i32 1) to i64\n",
                       fsz, (int)fs.len, fs.ptr);
        cev_ll_store(&cg->body_buf, "i64", fsz, ax_p, 8u);
    } else {
        cev_ll_store(&cg->body_buf, "i64", indirect_fsz, ax_p, 8u);
    }

    emit_cut_spills(cg, cut_id);
    const char *ip_p = cev_llcg_fresh_tmp(cg);
    cev_ll_gep_struct(&cg->body_buf, ip_p, "%CevFrameHdr", "%frame", CEV_FRAME_HDR_IDX_IP);
    cev_buf_printf(&cg->body_buf, "  store i32 %zu, ptr %s, align 8\n", nip, ip_p);
    if (sk == MIR_SUSP_OFFLOAD_FRAME) {
        const char *ded_p = cev_llcg_fresh_tmp(cg);
        const char *ded_v = cev_llcg_fresh_tmp(cg);
        const char *is_ded = cev_llcg_fresh_tmp(cg);
        const char *ded_lbl = cev_llcg_fresh_lbl(cg, "off_inline");
        const char *pool_lbl = cev_llcg_fresh_lbl(cg, "off_pool");
        cev_ll_gep_struct(&cg->body_buf, ded_p, "%CevWorker", "%w", CEV_WORKER_IDX_IS_DEDICATED);
        cev_ll_load(&cg->body_buf, ded_v, "i32", ded_p, 4u);
        cev_ll_icmp(&cg->body_buf, is_ded, "ne", "i32", ded_v, "0");
        cev_llcg_emit_cond_br(cg, is_ded, ded_lbl, pool_lbl);
        cev_llcg_emit_label(cg, ded_lbl);
        cev_ll_musttail_step(&cg->body_buf, "@cev_fast_call_sqe", "null");
        cev_llcg_emit_label(cg, pool_lbl);
        cev_buf_puts(&cg->body_buf,
                     "  call void @cev_os_offload_sqe(ptr %w)\n"
                     "  musttail call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)\n"
                     "  ret void\n");
    } else {
        cev_ll_musttail_step(&cg->body_buf, "@cev_fast_call_sqe", "null");
    }

    char rlbl[32];
    snprintf(rlbl, sizeof(rlbl), "resume_%zu", nip);
    cev_llcg_emit_label(cg, rlbl);
    emit_cut_reloads(cg, cut_id);
    if (has_ret && dst != MIR_LOCAL_NONE) {
        if (uses_sret) {
            const char *rv = cev_llcg_emit_load_val(cg, cev_llcg_slot_ptr(cg, ret_slot), ret_ty);
            cev_llcg_emit_store_val(cg, cev_llcg_slot_ptr(cg, dst), ret_ty, rv);
        } else {
            const char *in_tag = cev_llcg_fresh_tmp(cg);
            const char *in_p = cev_llcg_fresh_tmp(cg);
            cev_ll_gep_struct2(&cg->body_buf, in_tag, "%CevFrameHdr", "%frame", CEV_FRAME_HDR_IDX_INBOX, CEV_CQE_IDX_TAG);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_INBOX) ", i32 " CEV_ABI_STR(CEV_CQE_IDX_PAYLOAD) ", i32 0\n",
                           in_p);
            emit_unpack_cqe_to_ptr(cg, cev_llcg_slot_ptr(cg, dst), ret_ty, in_tag, in_p);
        }
    }
    cev_llcg_emit_br(cg, next_lbl);
}

static void emit_await_group(LlCg *cg, MirBlockId bb_id, const MirTerm *term) {
    uint32_t cut_id = term->as.await_group.cut_id;
    bool is_any = term->as.await_group.is_any;
    bool is_destruct = term->as.await_group.is_destruct;
    MirLocalId dst = term->as.await_group.dst;
    MirLocalId *destruct_dsts = term->as.await_group.destruct_dsts;
    MirLocalId rbuf = term->as.await_group.results_buf_local;
    const MirAwaitBranch *branches = term->as.await_group.branches;
    uint32_t n = term->as.await_group.branch_count;

    size_t nip = (size_t)cut_id + 1u;
    cev_llcg_record_resume_ip(cg, nip);
    const char *next_lbl = emit_edge_target(cg, bb_id, term->as.await_group.resume_bb);

    const SemaType *any_ret_ty = is_any ? await_branch_ret_type(branches[0].fn_type) : NULL;
    uint64_t any_rsz = (is_any && any_ret_ty != NULL && !cev_type_is_zst(any_ret_ty))
                           ? cev_ll_type_layout(any_ret_ty).size
                           : 0u;
    bool any_sret = cev_llcg_ret_type_uses_sret(any_ret_ty);
    uint64_t any_sret_stride = any_sret ? ((any_rsz + 7u) & ~7ull) : 0u;

    /* Allocate the reentrant any-frame (starts owned with mbox_head = SENTINEL). */
    const char *af = cev_llcg_fresh_tmp(cg);
    if (!is_any) {
        const char *rptr = (rbuf != MIR_LOCAL_NONE) ? cev_llcg_slot_ptr(cg, rbuf) : "null";
        cev_buf_printf(&cg->body_buf,
                       "  %s = call preserve_nonecc ptr @cev_await_all_alloc(ptr %%w, ptr %%frame, i64 %u, ptr %s)\n",
                       af, n, rptr);
    } else {
        const char *csret = (any_sret && dst != MIR_LOCAL_NONE) ? cev_llcg_slot_ptr(cg, dst) : "null";
        cev_buf_printf(&cg->body_buf,
                       "  %s = call preserve_nonecc ptr @cev_await_any_alloc(ptr %%w, ptr %%frame, i64 %u, ptr %s, i64 %llu, i64 %llu)\n",
                       af, n, csret, (unsigned long long)any_rsz, (unsigned long long)any_sret_stride);
    }

    const char *af_i = cev_llcg_fresh_tmp(cg);
    cev_ll_cast(&cg->body_buf, af_i, "ptrtoint", "ptr", af, "i64");

    /* Submit every branch as a child task with parent = af, parent_slot = bi. */
    for (uint32_t bi = 0u; bi < n; bi++) {
        const MirAwaitBranch *br = &branches[bi];
        const SemaType *ft = br->fn_type;
        bool is_direct = br->is_direct;
        uint32_t argc = br->arg_count;

        if (ft->kind == STY_REENTRANT ||
            (is_direct && br->callee.as.fn_decl != NULL && br->callee.as.fn_decl->is_reentrant)) {
            const SemaType *br_rt = await_branch_ret_type(ft);
            bool br_sret = cev_llcg_ret_type_uses_sret(br_rt);
            const char *sret_ptr = "null";
            if (br_sret) {
                if (is_any) {
                    uint64_t off = 144u + (uint64_t)bi * any_sret_stride;
                    const char *sp = cev_llcg_fresh_tmp(cg);
                    cev_ll_gep_byte(&cg->body_buf, sp, af, (uint64_t)((unsigned long long)off));
                    sret_ptr = sp;
                } else if (is_destruct) {
                    sret_ptr = cev_llcg_slot_ptr(cg, destruct_dsts[bi]);
                } else if (dst != MIR_LOCAL_NONE) {
                    sret_ptr = cev_llcg_emit_tuple_elem_ptr(cg, cg->mir_fn->locals[dst].type,
                                                            cev_llcg_slot_ptr(cg, dst), (size_t)bi);
                }
            }
            if (ft->kind == STY_REENTRANT) {
                const MirOperand *arg_op = (argc > 0u) ? &br->args[0] : NULL;
                cev_llcg_emit_reentrant_send(cg, "%w", af, &br->callee, ft,
                                             arg_op, bi, sret_ptr, false, 0u, 0u);
            } else {
                emit_reentrant_launch(cg, af, br->callee.as.fn_decl, ft,
                                      br->args, argc, bi, sret_ptr, false, 0u, 0u);
            }
            continue;
        }

        bool is_ext_await = (ft->as.fn.is_extern && !ft->as.fn.is_sync);
        bool uses_sret = false;
        uint64_t abytes = 0u;
        const char *args_ll = NULL;
        const char *indirect_ext_fn = NULL;

        const char *tg_val = cev_llcg_fresh_tmp(cg);
        const char *fsz;
        if (is_ext_await) {
            char step_sym[64];
            const CevFnDecl *decl = is_direct ? br->callee.as.fn_decl : NULL;
            if (!is_direct) {
                indirect_ext_fn = cev_llcg_emit_mir_operand(cg, &br->callee);
            }
            cev_llcg_emit_extern_await_step_wrapper(cg, ft, decl, step_sym, sizeof(step_sym),
                                           &args_ll, &abytes, &uses_sret);
            cev_ll_cast(&cg->body_buf, tg_val, "ptrtoint", "ptr", step_sym, "i64");
            fsz = "96";
        } else {
            abytes = cev_llcg_fn_args_layout_size(ft, &uses_sret);
            args_ll = cev_llcg_build_args_ll_type(cg, ft);
            if (is_direct) {
                const CevFnDecl *decl = br->callee.as.fn_decl;
                CevStr fs = cev_ll_fn_sym(decl);
                cev_buf_printf(&cg->body_buf, "  %s = ptrtoint ptr @cev_fn_%.*s_step to i64\n",
                               tg_val, (int)fs.len, fs.ptr);
                fsz = cev_llcg_fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf,
                               "  %s = ptrtoint ptr getelementptr (%%Frame_%.*s, ptr null, i32 1) to i64\n",
                               fsz, (int)fs.len, fs.ptr);
            } else {
                const char *cv = cev_llcg_emit_mir_operand(cg, &br->callee);
                const char *step_p = cev_llcg_fresh_tmp(cg);
                const char *step_fn = cev_llcg_fresh_tmp(cg);
                const char *fsz_p = cev_llcg_fresh_tmp(cg);
                fsz = cev_llcg_fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf,
                               "  %s = getelementptr inbounds %%CevAsyncFnDesc, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_ASYNC_FN_DESC_IDX_STEP_FN) "\n"
                               "  %s = load ptr, ptr %s, align 8\n"
                               "  %s = ptrtoint ptr %s to i64\n"
                               "  %s = getelementptr inbounds %%CevAsyncFnDesc, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_ASYNC_FN_DESC_IDX_FRAME_SIZE) "\n"
                               "  %s = load i64, ptr %s, align 8\n",
                               step_p, cv, step_fn, step_p, tg_val, step_fn, fsz_p, cv, fsz, fsz_p);
            }
        }

        const char *sret_ptr = "null";
        if (uses_sret) {
            if (is_any) {
                uint64_t off = 144u + (uint64_t)bi * any_sret_stride;
                const char *sp = cev_llcg_fresh_tmp(cg);
                cev_ll_gep_byte(&cg->body_buf, sp, af, (uint64_t)((unsigned long long)off));
                sret_ptr = sp;
            } else if (is_destruct) {
                sret_ptr = cev_llcg_slot_ptr(cg, destruct_dsts[bi]);
            } else if (dst != MIR_LOCAL_NONE) {
                sret_ptr = cev_llcg_emit_tuple_elem_ptr(cg, cg->mir_fn->locals[dst].type,
                                                        cev_llcg_slot_ptr(cg, dst), (size_t)bi);
            }
        }

        if (abytes <= 32u) {
            const char *sqe_p = cev_llcg_fresh_tmp(cg);
            cev_ll_gep_struct(&cg->body_buf, sqe_p, "%CevWorker", "%w", CEV_WORKER_IDX_SCRATCH_SQE);
            const char *sqe_args_p = cev_llcg_fresh_tmp(cg);
            cev_ll_gep_struct(&cg->body_buf, sqe_args_p, "%CevSqe", sqe_p, CEV_SQE_IDX_ARGS);
            cev_llcg_emit_memset_zero(cg, sqe_args_p, 32u);

            size_t field_idx = 0u;
            if (indirect_ext_fn != NULL) {
                const char *fp = cev_llcg_fresh_tmp(cg);
                cev_ll_gep_struct(&cg->body_buf, fp, args_ll, sqe_args_p, (size_t)(field_idx++));
                cev_ll_store(&cg->body_buf, "ptr", indirect_ext_fn, fp, 1u);
            }
            if (uses_sret) {
                const char *fp = cev_llcg_fresh_tmp(cg);
                cev_ll_gep_struct(&cg->body_buf, fp, args_ll, sqe_args_p, (size_t)(field_idx++));
                cev_ll_store(&cg->body_buf, "ptr", sret_ptr, fp, 1u);
            }
            for (uint32_t i = 0u; i < argc; i++) {
                const char *av = cev_llcg_emit_mir_operand(cg, &br->args[i]);
                const char *fp = cev_llcg_fresh_tmp(cg);
                cev_ll_gep_struct(&cg->body_buf, fp, args_ll, sqe_args_p, (size_t)(field_idx++));
                cev_llcg_emit_store_val(cg, fp, ft->as.fn.param_types[i], av);
            }

            const char *op_p = cev_llcg_fresh_tmp(cg);
            const char *fl_p = cev_llcg_fresh_tmp(cg);
            const char *sl_p = cev_llcg_fresh_tmp(cg);
            const char *kd_p = cev_llcg_fresh_tmp(cg);
            const char *tg_p = cev_llcg_fresh_tmp(cg);
            const char *ud_p = cev_llcg_fresh_tmp(cg);
            const char *ax_p = cev_llcg_fresh_tmp(cg);
            cev_ll_gep_struct(&cg->body_buf, op_p, "%CevSqe", sqe_p, CEV_SQE_IDX_OPCODE);
            cev_ll_store(&cg->body_buf, "i16", "1", op_p, 8u);
            cev_ll_gep_struct(&cg->body_buf, fl_p, "%CevSqe", sqe_p, CEV_SQE_IDX_FLAGS);
            cev_ll_store(&cg->body_buf, "i16", "0", fl_p, 2u);
            cev_ll_gep_struct(&cg->body_buf, sl_p, "%CevSqe", sqe_p, CEV_SQE_IDX_SLOT);
            cev_buf_printf(&cg->body_buf, "  store i16 %u, ptr %s, align 4\n", bi, sl_p);
            cev_ll_gep_struct(&cg->body_buf, kd_p, "%CevSqe", sqe_p, CEV_SQE_IDX_KIND);
            cev_ll_store(&cg->body_buf, "i16", "0", kd_p, 2u);
            cev_ll_gep_struct(&cg->body_buf, tg_p, "%CevSqe", sqe_p, CEV_SQE_IDX_TARGET);
            cev_ll_store(&cg->body_buf, "i64", tg_val, tg_p, 8u);
            cev_ll_gep_struct(&cg->body_buf, ud_p, "%CevSqe", sqe_p, CEV_SQE_IDX_USER_DATA);
            cev_ll_store(&cg->body_buf, "i64", af_i, ud_p, 8u);
            cev_ll_gep_struct(&cg->body_buf, ax_p, "%CevSqe", sqe_p, CEV_SQE_IDX_AUX);
            cev_ll_store(&cg->body_buf, "i64", fsz, ax_p, 8u);
            cev_buf_printf(&cg->body_buf,
                           "  call preserve_nonecc void @cev_sq_submit_new(ptr %%w, ptr %s)\n", sqe_p);
        } else {
            const char *total = cev_llcg_fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = add i64 %s, %llu\n",
                           total, fsz, (unsigned long long)abytes);
            const char *child = cev_llcg_fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = call preserve_nonecc ptr @cev_frame_alloc(ptr %%w, i64 %s)\n",
                           child, total);
            const char *fn_ptr = cev_llcg_fresh_tmp(cg);
            const char *fn_p = cev_llcg_fresh_tmp(cg);
            const char *par_p = cev_llcg_fresh_tmp(cg);
            const char *fl_p = cev_llcg_fresh_tmp(cg);
            const char *ps_p = cev_llcg_fresh_tmp(cg);
            cev_ll_cast(&cg->body_buf, fn_ptr, "inttoptr", "i64", tg_val, "ptr");
            cev_ll_gep_struct(&cg->body_buf, fn_p, "%CevFrameHdr", child, CEV_FRAME_HDR_IDX_STEP_FN);
            cev_ll_store(&cg->body_buf, "ptr", fn_ptr, fn_p, 8u);
            cev_ll_gep_struct(&cg->body_buf, par_p, "%CevFrameHdr", child, CEV_FRAME_HDR_IDX_PARENT);
            cev_ll_store(&cg->body_buf, "ptr", af, par_p, 8u);
            cev_ll_gep_struct(&cg->body_buf, fl_p, "%CevFrameHdr", child, CEV_FRAME_HDR_IDX_FLAGS);
            cev_ll_store(&cg->body_buf, "i8", "0", fl_p, 1u);
            cev_ll_gep_struct(&cg->body_buf, ps_p, "%CevFrameHdr", child, CEV_FRAME_HDR_IDX_PARENT_SLOT);
            cev_buf_printf(&cg->body_buf, "  store i16 %u, ptr %s, align 2\n", bi, ps_p);

            const char *pack_dst = cev_llcg_fresh_tmp(cg);
            cev_ll_gep_elem(&cg->body_buf, pack_dst, "i8", child, "i64", fsz);
            cev_llcg_emit_memset_zero(cg, pack_dst, abytes);

            size_t field_idx = 0u;
            if (indirect_ext_fn != NULL) {
                const char *fp = cev_llcg_fresh_tmp(cg);
                cev_ll_gep_struct(&cg->body_buf, fp, args_ll, pack_dst, (size_t)(field_idx++));
                cev_ll_store(&cg->body_buf, "ptr", indirect_ext_fn, fp, 1u);
            }
            if (uses_sret) {
                const char *fp = cev_llcg_fresh_tmp(cg);
                cev_ll_gep_struct(&cg->body_buf, fp, args_ll, pack_dst, (size_t)(field_idx++));
                cev_ll_store(&cg->body_buf, "ptr", sret_ptr, fp, 1u);
            }
            for (uint32_t i = 0u; i < argc; i++) {
                const char *fp = cev_llcg_fresh_tmp(cg);
                cev_ll_gep_struct(&cg->body_buf, fp, args_ll, pack_dst, (size_t)(field_idx++));
                if (cev_llcg_is_large_aggregate(ft->as.fn.param_types[i])) {
                    cev_llcg_emit_copy_operand_to_ptr(cg, fp, ft->as.fn.param_types[i], &br->args[i]);
                } else {
                    const char *av = cev_llcg_emit_mir_operand(cg, &br->args[i]);
                    cev_llcg_emit_store_val(cg, fp, ft->as.fn.param_types[i], av);
                }
            }

            const char *args_slot = cev_llcg_fresh_tmp(cg);
            const char *pack_i = cev_llcg_fresh_tmp(cg);
            cev_ll_gep_byte(&cg->body_buf, args_slot, child, 64u);
            cev_ll_cast(&cg->body_buf, pack_i, "ptrtoint", "ptr", pack_dst, "i64");
            cev_ll_store(&cg->body_buf, "i64", pack_i, args_slot, 8u);
            cev_buf_printf(&cg->body_buf,
                           "  call preserve_nonecc void @cev_spawn_frame(ptr %%w, ptr %s)\n", child);
        }
    }

    emit_cut_spills(cg, cut_id);
    const char *ip_p = cev_llcg_fresh_tmp(cg);
    cev_ll_gep_struct(&cg->body_buf, ip_p, "%CevFrameHdr", "%frame", CEV_FRAME_HDR_IDX_IP);
    cev_buf_printf(&cg->body_buf, "  store i32 %zu, ptr %s, align 8\n", nip, ip_p);
    cev_ll_musttail_step(&cg->body_buf, "@cev_reentrant_enter", af);

    char rlbl[32];
    snprintf(rlbl, sizeof(rlbl), "resume_%zu", nip);
    cev_llcg_emit_label(cg, rlbl);
    emit_cut_reloads(cg, cut_id);

    if (is_any) {
        if (dst != MIR_LOCAL_NONE && !any_sret && any_ret_ty != NULL && !cev_type_is_zst(any_ret_ty)) {
            const char *in_tag = cev_llcg_fresh_tmp(cg);
            const char *in_p = cev_llcg_fresh_tmp(cg);
            cev_ll_gep_struct2(&cg->body_buf, in_tag, "%CevFrameHdr", "%frame", CEV_FRAME_HDR_IDX_INBOX, CEV_CQE_IDX_TAG);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_INBOX) ", i32 " CEV_ABI_STR(CEV_CQE_IDX_PAYLOAD) ", i32 0\n",
                           in_p);
            emit_unpack_cqe_to_ptr(cg, cev_llcg_slot_ptr(cg, dst), any_ret_ty, in_tag, in_p);
        }
    } else {
        for (uint32_t bi = 0u; bi < n; bi++) {
            const SemaType *rt = await_branch_ret_type(branches[bi].fn_type);
            if (rt == NULL || cev_type_is_zst(rt)) continue;
            if (cev_llcg_ret_type_uses_sret(rt)) continue;
            const char *rtag = cev_llcg_fresh_tmp(cg);
            const char *rp = cev_llcg_fresh_tmp(cg);
            cev_ll_gep_byte(&cg->body_buf, rtag, cev_llcg_slot_ptr(cg, rbuf), (uint64_t)((unsigned long long)bi * 32u));
            cev_ll_gep_byte(&cg->body_buf, rp, cev_llcg_slot_ptr(cg, rbuf), (uint64_t)((unsigned long long)bi * 32u + 8u));
            if (is_destruct) {
                emit_unpack_cqe_to_ptr(cg, cev_llcg_slot_ptr(cg, destruct_dsts[bi]), rt, rtag, rp);
            } else if (dst != MIR_LOCAL_NONE) {
                const char *ep = cev_llcg_emit_tuple_elem_ptr(cg, cg->mir_fn->locals[dst].type,
                                                              cev_llcg_slot_ptr(cg, dst), (size_t)bi);
                emit_unpack_cqe_to_ptr(cg, ep, rt, rtag, rp);
            }
        }
    }
    cev_llcg_emit_br(cg, next_lbl);
}

static void emit_mir_term(LlCg *cg, const MirBlock *bb) {
    if (cg->terminated) return;
    const MirTerm *term = &bb->term;
    switch (term->kind) {
    case MIR_TERM_NONE:
        emit_fn_return_val(cg, false, NULL);
        break;
    case MIR_TERM_BR: {
        const char *tgt = emit_edge_target(cg, bb->id, term->as.br.target);
        cev_llcg_emit_br(cg, tgt);
        break;
    }
    case MIR_TERM_COND_BR: {
        const char *cv = cev_llcg_emit_mir_operand(cg, &term->as.cond_br.cond);
        const char *c1 = cev_llcg_fresh_tmp(cg);
        cev_ll_icmp(&cg->body_buf, c1, "ne", "i8", cv, "0");
        const char *t_lbl = emit_edge_target(cg, bb->id, term->as.cond_br.true_bb);
        const char *f_lbl = emit_edge_target(cg, bb->id, term->as.cond_br.false_bb);
        cev_llcg_emit_cond_br(cg, c1, t_lbl, f_lbl);
        break;
    }
    case MIR_TERM_SWITCH_INT: {
        const char *dv = cev_llcg_emit_mir_operand(cg, &term->as.switch_int.discr);
        const SemaType *dt = term->as.switch_int.discr.type;
        const char *dty = cev_llcg_ll_type(cg, dt);
        const char *def_lbl = emit_edge_target(cg, bb->id, term->as.switch_int.default_bb);
        uint32_t cc = term->as.switch_int.case_count;
        const char **case_lbls = NULL;
        if (cc > 0u) {
            case_lbls = cev_arena_alloc(cg->arena, (size_t)cc * sizeof(const char *), sizeof(void *));
            if (case_lbls == NULL) { cg->diags->oom = true; return; }
            for (uint32_t i = 0u; i < cc; i++) {
                case_lbls[i] = emit_edge_target(cg, bb->id, term->as.switch_int.cases[i].target_bb);
            }
        }
        cev_ll_switch_begin(&cg->body_buf, dty, dv, def_lbl);
        for (uint32_t i = 0u; i < cc; i++) {
            const MirSwitchCase *sc = &term->as.switch_int.cases[i];
            if (sc->is_signed) {
                cev_buf_printf(&cg->body_buf, "    %s %lld, label %%%s\n",
                               dty, (long long)sc->s_val, case_lbls[i]);
            } else {
                cev_buf_printf(&cg->body_buf, "    %s %llu, label %%%s\n",
                               dty, (unsigned long long)sc->u_val, case_lbls[i]);
            }
        }
        cev_buf_puts(&cg->body_buf, "  ]\n");
        cg->terminated = true;
        break;
    }
    case MIR_TERM_RETURN: {
        if (!term->as.ret.has_val || cg->cur_ret_type == NULL || cev_type_is_zst(cg->cur_ret_type)) {
            emit_fn_return_val(cg, false, NULL);
        } else {
            emit_fn_return_val(cg, true, &term->as.ret.val);
        }
        break;
    }
    case MIR_TERM_TRAP:
        if (term->as.trap.trap_sym != NULL) {
            cev_llcg_emit_trap_bb(cg, term->as.trap.trap_sym);
        } else {
            cev_buf_puts(&cg->body_buf, "  unreachable\n");
            cg->terminated = true;
        }
        break;
    case MIR_TERM_YIELD: {
        uint32_t cut_id = term->as.yield_term.cut_id;
        size_t nip = (size_t)cut_id + 1u;
        cev_llcg_record_resume_ip(cg, nip);
        emit_cut_spills(cg, cut_id);
        const char *ip_p = cev_llcg_fresh_tmp(cg);
        cev_ll_gep_struct(&cg->body_buf, ip_p, "%CevFrameHdr", "%frame", CEV_FRAME_HDR_IDX_IP);
        cev_buf_printf(&cg->body_buf, "  store i32 %zu, ptr %s, align 8\n", nip, ip_p);
        cev_ll_musttail_step(&cg->body_buf, "@cev_fast_yield", "%frame");
        char rlbl[32];
        snprintf(rlbl, sizeof(rlbl), "resume_%zu", nip);
        cev_llcg_emit_label(cg, rlbl);
        emit_cut_reloads(cg, cut_id);
        cev_llcg_emit_br(cg, emit_edge_target(cg, bb->id, term->as.yield_term.resume_bb));
        break;
    }
    case MIR_TERM_SLEEP_MS: {
        uint32_t cut_id = term->as.sleep_ms.cut_id;
        size_t nip = (size_t)cut_id + 1u;
        cev_llcg_record_resume_ip(cg, nip);
        const char *ms_val = cev_llcg_emit_mir_operand(cg, &term->as.sleep_ms.ms);
        emit_cut_spills(cg, cut_id);
        const char *ip_p = cev_llcg_fresh_tmp(cg);
        cev_ll_gep_struct(&cg->body_buf, ip_p, "%CevFrameHdr", "%frame", CEV_FRAME_HDR_IDX_IP);
        cev_buf_printf(&cg->body_buf, "  store i32 %zu, ptr %s, align 8\n", nip, ip_p);
        const char *is_zero = cev_llcg_fresh_tmp(cg);
        const char *z_lbl = cev_llcg_fresh_lbl(cg, "sleep_zero");
        const char *a_lbl = cev_llcg_fresh_lbl(cg, "sleep_arm");
        cev_ll_icmp(&cg->body_buf, is_zero, "eq", "i64", ms_val, "0");
        cev_ll_cond_br(&cg->body_buf, is_zero, z_lbl, a_lbl);
        cev_llcg_emit_label(cg, z_lbl);
        cev_ll_musttail_step(&cg->body_buf, "@cev_fast_yield", "%frame");
        cev_llcg_emit_label(cg, a_lbl);
        cev_buf_printf(&cg->body_buf,
                       "  call void @cev_os_timer_arm(ptr %%w, ptr %%frame, i64 %s)\n"
                       "  musttail call preserve_nonecc void @cev_worker_next(ptr %%w, ptr null)\n"
                       "  ret void\n", ms_val);
        char rlbl[32];
        snprintf(rlbl, sizeof(rlbl), "resume_%zu", nip);
        cev_llcg_emit_label(cg, rlbl);
        emit_cut_reloads(cg, cut_id);
        cev_llcg_emit_br(cg, emit_edge_target(cg, bb->id, term->as.sleep_ms.resume_bb));
        break;
    }
    case MIR_TERM_IO_SUBMIT: {
        uint32_t cut_id = term->as.io_submit.cut_id;
        size_t nip = (size_t)cut_id + 1u;
        cev_llcg_record_resume_ip(cg, nip);
        const char *op_v = cev_llcg_emit_mir_operand(cg, &term->as.io_submit.op);
        const char *h_v = cev_llcg_emit_mir_operand(cg, &term->as.io_submit.handle);
        const char *buf_v = cev_llcg_emit_mir_operand(cg, &term->as.io_submit.buf);
        const char *len_v = cev_llcg_emit_mir_operand(cg, &term->as.io_submit.len);
        const char *off_v = cev_llcg_emit_mir_operand(cg, &term->as.io_submit.offset);
        emit_cut_spills(cg, cut_id);
        const char *ip_p = cev_llcg_fresh_tmp(cg);
        cev_ll_gep_struct(&cg->body_buf, ip_p, "%CevFrameHdr", "%frame", CEV_FRAME_HDR_IDX_IP);
        cev_buf_printf(&cg->body_buf, "  store i32 %zu, ptr %s, align 8\n", nip, ip_p);
        cev_buf_printf(&cg->body_buf,
                       "  call void @cev_os_io_submit(ptr %%w, ptr %%frame, i32 %s, i64 %s, ptr %s, i64 %s, i64 %s)\n"
                       "  musttail call preserve_nonecc void @cev_worker_next(ptr %%w, ptr null)\n"
                       "  ret void\n",
                       op_v, h_v, buf_v, len_v, off_v);
        char rlbl[32];
        snprintf(rlbl, sizeof(rlbl), "resume_%zu", nip);
        cev_llcg_emit_label(cg, rlbl);
        emit_cut_reloads(cg, cut_id);
        if (term->as.io_submit.dst != MIR_LOCAL_NONE) {
            const char *in_p = cev_llcg_fresh_tmp(cg);
            const char *res_v = cev_llcg_fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_INBOX) ", i32 " CEV_ABI_STR(CEV_CQE_IDX_PAYLOAD) ", i32 0\n"
                           "  %s = load i64, ptr %s, align 8\n"
                           "  store i64 %s, ptr %s, align 8\n",
                           in_p, res_v, in_p, res_v, cev_llcg_slot_ptr(cg, term->as.io_submit.dst));
        }
        cev_llcg_emit_br(cg, emit_edge_target(cg, bb->id, term->as.io_submit.resume_bb));
        break;
    }
    case MIR_TERM_CALL_SUSPEND:
        emit_call_suspend(cg, bb->id, term);
        break;
    case MIR_TERM_AWAIT_GROUP:
        emit_await_group(cg, bb->id, term);
        break;
    case MIR_TERM_REENTRANT_RECV: {
        uint32_t cut_id = term->as.reentrant_recv.cut_id;
        size_t nip = (size_t)cut_id + 1u;
        cev_llcg_record_resume_ip(cg, nip);
        const char *next_lbl = emit_edge_target(cg, bb->id, term->as.reentrant_recv.resume_bb);

        /* First receive in a reentrant fn delivers the live handle to the creator. */
        const char *uh_p = cev_llcg_fresh_tmp(cg);
        const char *rf_p = cev_llcg_fresh_tmp(cg);
        const char *rf_v = cev_llcg_fresh_tmp(cg);
        const char *rf_bit = cev_llcg_fresh_tmp(cg);
        const char *need_init = cev_llcg_fresh_tmp(cg);
        const char *init_lbl = cev_llcg_fresh_lbl(cg, "re_init_rdy");
        const char *try_lbl = cev_llcg_fresh_lbl(cg, "re_recv_try");
        const char *park_lbl = cev_llcg_fresh_lbl(cg, "re_recv_park");
        const char *got_lbl = cev_llcg_fresh_lbl(cg, "re_recv_got");
        CevStr fs = cev_ll_fn_sym(cg->cur_fn);
        cev_ll_gep_named(&cg->body_buf, uh_p, "%Frame_", fs, "%frame", 1u);
        cev_ll_gep_struct(&cg->body_buf, rf_p, "%CevUserReentrantHdr", uh_p, CEV_UREENT_HDR_IDX_RE_FLAGS);
        cev_ll_load(&cg->body_buf, rf_v, "i16", rf_p, 2u);
        cev_ll_binop(&cg->body_buf, rf_bit, "and", "i16", rf_v, "1");
        cev_ll_icmp(&cg->body_buf, need_init, "eq", "i16", rf_bit, "0");
        cev_llcg_emit_cond_br(cg, need_init, init_lbl, try_lbl);

        cev_llcg_emit_label(cg, init_lbl);
        if (!cg->ret_uses_sret) {
            const char *fi = cev_llcg_fresh_tmp(cg);
            cev_ll_cast(&cg->body_buf, fi, "ptrtoint", "ptr", "%frame", "i64");
            cev_buf_printf(&cg->body_buf,
                           "  call preserve_nonecc void @cev_reentrant_init_ready(ptr %%w, ptr %%frame, i32 0, i64 %s, i64 0)\n",
                           fi);
        } else {
            SemaType ptr_ty;
            memset(&ptr_ty, 0, sizeof(ptr_ty));
            ptr_ty.kind = STY_PTR;
            const char *sret_p = cev_llcg_emit_load_val(cg, cev_llcg_slot_ptr(cg, cg->sret_slot), &ptr_ty);
            const char *is_nn = cev_llcg_fresh_tmp(cg);
            const char *st_lbl = cev_llcg_fresh_lbl(cg, "re_isret_st");
            const char *sk_lbl = cev_llcg_fresh_lbl(cg, "re_isret_sk");
            cev_ll_icmp(&cg->body_buf, is_nn, "ne", "ptr", sret_p, "null");
            cev_llcg_emit_cond_br(cg, is_nn, st_lbl, sk_lbl);
            cev_llcg_emit_label(cg, st_lbl);
            const CevEnumDecl *ed = cg->cur_ret_type->as.enm.decl;
            CevStr en = cev_ll_enum_sym(ed);
            cev_llcg_emit_memset_zero(cg, sret_p, cev_ll_type_layout(cg->cur_ret_type).size);
            const char *dtp = cev_llcg_fresh_tmp(cg);
            cev_ll_gep_named(&cg->body_buf, dtp, "%cev_e_", en, sret_p, 0u);
            cev_ll_store(&cg->body_buf, "i32", "0", dtp, 1u);
            const char *dpp = cev_llcg_emit_enum_payload_ptr(cg, ed, sret_p);
            cev_ll_store(&cg->body_buf, "ptr", "%frame", dpp, 1u);
            cev_llcg_emit_br(cg, sk_lbl);
            cev_llcg_emit_label(cg, sk_lbl);
            cev_buf_puts(&cg->body_buf,
                         "  call preserve_nonecc void @cev_reentrant_init_ready(ptr %w, ptr %frame, i32 0, i64 0, i64 0)\n");
        }
        cev_llcg_emit_br(cg, try_lbl);

        /* Spill shadow locals & set resume IP BEFORE cev_reentrant_recv may park IDLE. */
        cev_llcg_emit_label(cg, try_lbl);
        emit_cut_spills(cg, cut_id);
        const char *ip_p = cev_llcg_fresh_tmp(cg);
        cev_ll_gep_struct(&cg->body_buf, ip_p, "%CevFrameHdr", "%frame", CEV_FRAME_HDR_IDX_IP);
        cev_buf_printf(&cg->body_buf, "  store i32 %zu, ptr %s, align 8\n", nip, ip_p);
        const char *node_fast = cev_llcg_fresh_tmp(cg);
        const char *is_idle = cev_llcg_fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf,
                       "  %s = call preserve_nonecc ptr @cev_reentrant_recv(ptr %%w, ptr %%frame)\n",
                       node_fast);
        cev_ll_icmp(&cg->body_buf, is_idle, "eq", "ptr", node_fast, "null");
        cev_llcg_emit_cond_br(cg, is_idle, park_lbl, got_lbl);

        cev_llcg_emit_label(cg, park_lbl);
        cev_ll_musttail_step(&cg->body_buf, "@cev_worker_next", "null");

        char rlbl[32];
        snprintf(rlbl, sizeof(rlbl), "resume_%zu", nip);
        cev_llcg_emit_label(cg, rlbl);
        emit_cut_reloads(cg, cut_id);
        const char *node_wake = cev_llcg_fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf,
                       "  %s = call preserve_nonecc ptr @cev_reentrant_recv(ptr %%w, ptr %%frame)\n",
                       node_wake);
        cev_llcg_emit_br(cg, got_lbl);

        cev_llcg_emit_label(cg, got_lbl);
        const char *node = cev_llcg_fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf,
                       "  %s = phi ptr [ %s, %%%s ], [ %s, %%%s ]\n",
                       node, node_fast, try_lbl, node_wake, rlbl);
        const SemaType *qe_ty = (cg->cur_fn != NULL) ? cg->cur_fn->resolved_qe_type : NULL;
        if (term->as.reentrant_recv.dst != MIR_LOCAL_NONE &&
            qe_ty != NULL && !cev_type_is_zst(qe_ty)) {
            uint64_t qe_off = cev_llcg_reentrant_qe_offset(qe_ty, NULL);
            const char *qp = cev_llcg_fresh_tmp(cg);
            cev_ll_gep_byte(&cg->body_buf, qp, node, qe_off);
            if (cev_llcg_is_large_aggregate(qe_ty)) {
                cev_llcg_emit_memcpy_bytes(cg, cev_llcg_slot_ptr(cg, term->as.reentrant_recv.dst),
                                           qp, cev_ll_type_layout(qe_ty).size);
            } else {
                const char *qv = cev_llcg_emit_load_val(cg, qp, qe_ty);
                cev_llcg_emit_store_val(cg, cev_llcg_slot_ptr(cg, term->as.reentrant_recv.dst), qe_ty, qv);
            }
        }
        cev_buf_printf(&cg->body_buf,
                       "  call preserve_nonecc void @cev_frame_free(ptr %%w, ptr %s)\n", node);
        cev_llcg_emit_br(cg, next_lbl);
        break;
    }
    case MIR_TERM_REENTRANT_EXIT:
        cev_ll_musttail_step(&cg->body_buf, "@cev_reentrant_exit", "%frame");
        cg->terminated = true;
        break;
    }
}

void cev_llcg_emit_mir_blocks(LlCg *cg) {
    for (uint32_t i = 0u; i < cg->mir_fn->block_count; i++) {
        const MirBlock *bb = &cg->mir_fn->blocks[i];
        cev_llcg_emit_label(cg, cev_llcg_mir_bb_lbl(cg, bb->id));
        for (uint32_t j = 0u; j < bb->inst_count; j++) {
            cev_llcg_emit_mir_inst(cg, &bb->insts[j]);
            if (cg->diags->oom) return;
        }
        emit_mir_term(cg, bb);
        if (cg->diags->oom) return;
    }
}

