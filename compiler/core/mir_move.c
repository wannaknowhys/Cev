#include "mir.h"
#include "sema.h"

#include <stdint.h>
#include <string.h>

typedef enum {
    MOVE_UNINIT      = 0,
    MOVE_LIVE        = 1,
    MOVE_MOVED       = 2,
    MOVE_MAYBE_MOVED = 3
} MoveState;

typedef struct {
    const MirFn *fn;
    CevDiagList *diags;
    uint8_t *tracked;       /* 1 if local has noncopyable/must_consume ownership */
    uint32_t local_count;
} MoveCtx;

static bool is_tracked(const MoveCtx *ctx, MirLocalId lid) {
    return lid < ctx->local_count && ctx->tracked[lid] != 0u;
}

static bool is_user_local(const MoveCtx *ctx, MirLocalId lid) {
    if (lid >= ctx->local_count) return false;
    MirLocalKind k = ctx->fn->locals[lid].kind;
    return k == MIR_LOCAL_USER || k == MIR_LOCAL_PARAM;
}

static uint8_t join_state(uint8_t a, uint8_t b) {
    if (a == b) return a;
    return (uint8_t)MOVE_MAYBE_MOVED;
}

static const char *local_display_name(const MoveCtx *ctx, MirLocalId lid, int *out_len) {
    if (lid < ctx->local_count && ctx->fn->locals[lid].name.len > 0u) {
        *out_len = (int)ctx->fn->locals[lid].name.len;
        return ctx->fn->locals[lid].name.ptr;
    }
    *out_len = 5;
    return "<val>";
}

static void check_live_for_borrow(const MoveCtx *ctx,
                                  const uint8_t *st,
                                  MirLocalId lid,
                                  CevSpan span,
                                  bool emit_diags) {
    if (!is_tracked(ctx, lid)) return;
    if (!emit_diags) return;
    if (st[lid] == (uint8_t)MOVE_MOVED) {
        int nlen = 0;
        const char *name = local_display_name(ctx, lid, &nlen);
        cev_diag_errorf(ctx->diags, span,
                        "use of moved value '%.*s'", nlen, name);
    } else if (st[lid] == (uint8_t)MOVE_MAYBE_MOVED) {
        int nlen = 0;
        const char *name = local_display_name(ctx, lid, &nlen);
        cev_diag_errorf(ctx->diags, span,
                        "use of possibly moved value '%.*s'", nlen, name);
    }
}

static void consume_operand(const MoveCtx *ctx,
                            uint8_t *st,
                            const MirOperand *op,
                            CevSpan span,
                            bool emit_diags) {
    if (op == NULL || op->kind != MIR_OP_LOCAL) return;
    MirLocalId lid = op->as.local;
    if (!is_tracked(ctx, lid)) return;

    if (st[lid] == (uint8_t)MOVE_MOVED) {
        if (emit_diags) {
            int nlen = 0;
            const char *name = local_display_name(ctx, lid, &nlen);
            cev_diag_errorf(ctx->diags, span,
                            "use of moved value '%.*s'", nlen, name);
        }
        return;
    }
    if (st[lid] == (uint8_t)MOVE_MAYBE_MOVED) {
        if (emit_diags) {
            int nlen = 0;
            const char *name = local_display_name(ctx, lid, &nlen);
            cev_diag_errorf(ctx->diags, span,
                            "use of possibly moved value '%.*s'", nlen, name);
        }
        st[lid] = (uint8_t)MOVE_MOVED;
        return;
    }

    if (is_user_local(ctx, lid)) {
        if (emit_diags) {
            int nlen = 0;
            const char *name = local_display_name(ctx, lid, &nlen);
            cev_diag_errorf(ctx->diags, span,
                            "cannot implicitly copy noncopyable value '%.*s'; use 'move %.*s' to transfer ownership",
                            nlen, name, nlen, name);
        }
        st[lid] = (uint8_t)MOVE_MOVED;
        return;
    }

    /* Compiler temp (rvalue): consuming transfers ownership and marks temp moved. */
    st[lid] = (uint8_t)MOVE_MOVED;
}

static bool place_has_deref(const MirPlace *pl) {
    for (uint32_t i = 0u; i < pl->proj_count; i++) {
        if (pl->projs[i].kind == MIR_PROJ_DEREF) return true;
    }
    return false;
}

static void check_place_base_live(const MoveCtx *ctx,
                                  const uint8_t *st,
                                  const MirPlace *pl,
                                  CevSpan span,
                                  bool emit_diags) {
    if (pl == NULL) return;
    if (is_tracked(ctx, pl->base)) {
        check_live_for_borrow(ctx, st, pl->base, span, emit_diags);
    }
}

static void define_local(const MoveCtx *ctx, uint8_t *st, MirLocalId lid) {
    if (lid != MIR_LOCAL_NONE && is_tracked(ctx, lid)) {
        st[lid] = (uint8_t)MOVE_LIVE;
    }
}

static void transfer_inst(const MoveCtx *ctx,
                          uint8_t *st,
                          const MirInst *in,
                          bool emit_diags) {
    switch (in->kind) {
    case MIR_INST_ASSIGN: {
        consume_operand(ctx, st, &in->as.assign.src, in->span, emit_diags);
        if (in->as.assign.dst.proj_count == 0u) {
            define_local(ctx, st, in->as.assign.dst.base);
        } else {
            check_place_base_live(ctx, st, &in->as.assign.dst, in->span, emit_diags);
        }
        break;
    }
    case MIR_INST_MOVE: {
        MirLocalId src = in->as.move_op.src;
        if (is_tracked(ctx, src)) {
            if (st[src] == (uint8_t)MOVE_MOVED) {
                if (emit_diags) {
                    int nlen = 0;
                    const char *name = local_display_name(ctx, src, &nlen);
                    cev_diag_errorf(ctx->diags, in->span,
                                    "use of moved value '%.*s'", nlen, name);
                }
            } else if (st[src] == (uint8_t)MOVE_MAYBE_MOVED) {
                if (emit_diags) {
                    int nlen = 0;
                    const char *name = local_display_name(ctx, src, &nlen);
                    cev_diag_errorf(ctx->diags, in->span,
                                    "use of possibly moved value '%.*s'", nlen, name);
                }
            }
            st[src] = (uint8_t)MOVE_MOVED;
        }
        define_local(ctx, st, in->as.move_op.dst);
        break;
    }
    case MIR_INST_LOAD: {
        const MirPlace *src = &in->as.load.src;
        if (in->as.load.is_borrow) {
            /* Metadata/tag/null inspection borrow: check liveness without consuming src. */
            check_place_base_live(ctx, st, src, in->span, emit_diags);
            define_local(ctx, st, in->as.load.dst);
            break;
        }
        bool dst_tracked = is_tracked(ctx, in->as.load.dst);
        if (!dst_tracked) {
            /* Loading a copyable field/element out of a noncopyable container is a borrow. */
            check_place_base_live(ctx, st, src, in->span, emit_diags);
            break;
        }
        if (src->proj_count == 0u) {
            MirOperand op;
            memset(&op, 0, sizeof(op));
            op.kind = MIR_OP_LOCAL;
            op.as.local = src->base;
            consume_operand(ctx, st, &op, in->span, emit_diags);
        } else {
            check_place_base_live(ctx, st, src, in->span, emit_diags);
            bool has_deref = place_has_deref(src);
            if (has_deref || is_user_local(ctx, src->base)) {
                if (emit_diags) {
                    cev_diag_errorf(
                        ctx->diags, in->span,
                        "cannot implicitly copy noncopyable value out of a field, element, or pointer; use '@replace' or whole-aggregate destructuring with 'move'");
                }
            }
        }
        define_local(ctx, st, in->as.load.dst);
        break;
    }
    case MIR_INST_ADDR_OF: {
        check_place_base_live(ctx, st, &in->as.addr_of.src, in->span, emit_diags);
        break;
    }
    case MIR_INST_UNARY:
        consume_operand(ctx, st, &in->as.unary.src, in->span, emit_diags);
        define_local(ctx, st, in->as.unary.dst);
        break;
    case MIR_INST_BINARY:
        consume_operand(ctx, st, &in->as.binary.lhs, in->span, emit_diags);
        consume_operand(ctx, st, &in->as.binary.rhs, in->span, emit_diags);
        define_local(ctx, st, in->as.binary.dst);
        break;
    case MIR_INST_CAST:
        consume_operand(ctx, st, &in->as.cast.src, in->span, emit_diags);
        define_local(ctx, st, in->as.cast.dst);
        break;
    case MIR_INST_STRUCT_INIT:
        for (uint32_t k = 0u; k < in->as.struct_init.field_count; k++) {
            consume_operand(ctx, st, &in->as.struct_init.fields[k], in->span, emit_diags);
        }
        define_local(ctx, st, in->as.struct_init.dst);
        break;
    case MIR_INST_ARRAY_INIT:
    case MIR_INST_TUPLE_INIT:
        for (uint32_t k = 0u; k < in->as.array_init.elem_count; k++) {
            consume_operand(ctx, st, &in->as.array_init.elems[k], in->span, emit_diags);
        }
        define_local(ctx, st, in->as.array_init.dst);
        break;
    case MIR_INST_SLICE:
        consume_operand(ctx, st, &in->as.slice.base, in->span, emit_diags);
        if (in->as.slice.has_lo) consume_operand(ctx, st, &in->as.slice.lo, in->span, emit_diags);
        if (in->as.slice.has_hi) consume_operand(ctx, st, &in->as.slice.hi, in->span, emit_diags);
        define_local(ctx, st, in->as.slice.dst);
        break;
    case MIR_INST_ENUM_INIT:
        if (in->as.enum_init.has_payload) {
            consume_operand(ctx, st, &in->as.enum_init.payload, in->span, emit_diags);
        }
        define_local(ctx, st, in->as.enum_init.dst);
        break;
    case MIR_INST_ENUM_TAG:
        /* Tag inspection is a borrow, not a move. */
        if (in->as.enum_tag.src.kind == MIR_OP_LOCAL) {
            check_live_for_borrow(ctx, st, in->as.enum_tag.src.as.local, in->span, emit_diags);
        }
        break;
    case MIR_INST_RESULT_CONV:
        consume_operand(ctx, st, &in->as.result_conv.src, in->span, emit_diags);
        define_local(ctx, st, in->as.result_conv.dst);
        break;
    case MIR_INST_OPT_IS_NULL:
        /* Null check is a borrow, not a move. */
        if (in->as.opt_op.src.kind == MIR_OP_LOCAL) {
            check_live_for_borrow(ctx, st, in->as.opt_op.src.as.local, in->span, emit_diags);
        }
        break;
    case MIR_INST_OPT_UNWRAP:
        consume_operand(ctx, st, &in->as.opt_op.src, in->span, emit_diags);
        define_local(ctx, st, in->as.opt_op.dst);
        break;
    case MIR_INST_CALL_SYNC:
        for (uint32_t k = 0u; k < in->as.call_sync.arg_count; k++) {
            consume_operand(ctx, st, &in->as.call_sync.args[k], in->span, emit_diags);
        }
        define_local(ctx, st, in->as.call_sync.dst);
        break;
    case MIR_INST_SPAWN:
        for (uint32_t k = 0u; k < in->as.spawn.arg_count; k++) {
            consume_operand(ctx, st, &in->as.spawn.args[k], in->span, emit_diags);
        }
        break;
    case MIR_INST_REENTRANT_REPLY:
        if (in->as.reply.has_val) {
            consume_operand(ctx, st, &in->as.reply.val, in->span, emit_diags);
        }
        break;
    case MIR_INST_BUILTIN:
        for (uint32_t k = 0u; k < in->as.builtin.arg_count; k++) {
            consume_operand(ctx, st, &in->as.builtin.args[k], in->span, emit_diags);
        }
        define_local(ctx, st, in->as.builtin.dst);
        break;
    }
}

static void transfer_term(const MoveCtx *ctx,
                          uint8_t *st,
                          const MirTerm *term,
                          bool emit_diags) {
    switch (term->kind) {
    case MIR_TERM_NONE:
    case MIR_TERM_BR:
    case MIR_TERM_TRAP:
    case MIR_TERM_YIELD:
    case MIR_TERM_REENTRANT_EXIT:
        break;
    case MIR_TERM_COND_BR:
        consume_operand(ctx, st, &term->as.cond_br.cond, term->span, emit_diags);
        break;
    case MIR_TERM_SWITCH_INT:
        consume_operand(ctx, st, &term->as.switch_int.discr, term->span, emit_diags);
        break;
    case MIR_TERM_RETURN:
        if (term->as.ret.has_val) {
            consume_operand(ctx, st, &term->as.ret.val, term->span, emit_diags);
        }
        break;
    case MIR_TERM_SLEEP_MS:
        consume_operand(ctx, st, &term->as.sleep_ms.ms, term->span, emit_diags);
        break;
    case MIR_TERM_IO_SUBMIT:
        consume_operand(ctx, st, &term->as.io_submit.op, term->span, emit_diags);
        consume_operand(ctx, st, &term->as.io_submit.handle, term->span, emit_diags);
        consume_operand(ctx, st, &term->as.io_submit.buf, term->span, emit_diags);
        consume_operand(ctx, st, &term->as.io_submit.len, term->span, emit_diags);
        consume_operand(ctx, st, &term->as.io_submit.offset, term->span, emit_diags);
        define_local(ctx, st, term->as.io_submit.dst);
        break;
    case MIR_TERM_CALL_SUSPEND:
        for (uint32_t k = 0u; k < term->as.call_suspend.arg_count; k++) {
            consume_operand(ctx, st, &term->as.call_suspend.args[k], term->span, emit_diags);
        }
        define_local(ctx, st, term->as.call_suspend.dst);
        break;
    case MIR_TERM_AWAIT_GROUP:
        for (uint32_t bi = 0u; bi < term->as.await_group.branch_count; bi++) {
            const MirAwaitBranch *br = &term->as.await_group.branches[bi];
            for (uint32_t k = 0u; k < br->arg_count; k++) {
                consume_operand(ctx, st, &br->args[k], term->span, emit_diags);
            }
        }
        if (term->as.await_group.is_destruct) {
            for (uint32_t bi = 0u; bi < term->as.await_group.branch_count; bi++) {
                define_local(ctx, st, term->as.await_group.destruct_dsts[bi]);
            }
        } else {
            define_local(ctx, st, term->as.await_group.dst);
        }
        break;
    case MIR_TERM_REENTRANT_RECV:
        define_local(ctx, st, term->as.reentrant_recv.dst);
        break;
    }
}

static void propagate_edge(MirBlockId succ,
                           uint32_t block_count,
                           uint32_t local_count,
                           const uint8_t *out_st,
                           uint8_t *in_states,
                           uint8_t *visited,
                           bool *changed) {
    if (succ >= block_count) return;
    uint8_t *succ_in = in_states + (size_t)succ * (size_t)local_count;
    if (!visited[succ]) {
        memcpy(succ_in, out_st, local_count);
        visited[succ] = 1u;
        *changed = true;
    } else {
        for (uint32_t l = 0u; l < local_count; l++) {
            uint8_t joined = join_state(succ_in[l], out_st[l]);
            if (joined != succ_in[l]) {
                succ_in[l] = joined;
                *changed = true;
            }
        }
    }
}

static void propagate_succs(const MirTerm *term,
                            uint32_t block_count,
                            uint32_t local_count,
                            const uint8_t *out_st,
                            uint8_t *in_states,
                            uint8_t *visited,
                            bool *changed) {
    switch (term->kind) {
    case MIR_TERM_BR:
        propagate_edge(term->as.br.target, block_count, local_count, out_st, in_states, visited, changed);
        break;
    case MIR_TERM_COND_BR:
        propagate_edge(term->as.cond_br.true_bb, block_count, local_count, out_st, in_states, visited, changed);
        propagate_edge(term->as.cond_br.false_bb, block_count, local_count, out_st, in_states, visited, changed);
        break;
    case MIR_TERM_SWITCH_INT:
        for (uint32_t ci = 0u; ci < term->as.switch_int.case_count; ci++) {
            propagate_edge(term->as.switch_int.cases[ci].target_bb, block_count, local_count, out_st, in_states, visited, changed);
        }
        propagate_edge(term->as.switch_int.default_bb, block_count, local_count, out_st, in_states, visited, changed);
        break;
    case MIR_TERM_YIELD:
        propagate_edge(term->as.yield_term.resume_bb, block_count, local_count, out_st, in_states, visited, changed);
        break;
    case MIR_TERM_SLEEP_MS:
        propagate_edge(term->as.sleep_ms.resume_bb, block_count, local_count, out_st, in_states, visited, changed);
        break;
    case MIR_TERM_IO_SUBMIT:
        propagate_edge(term->as.io_submit.resume_bb, block_count, local_count, out_st, in_states, visited, changed);
        break;
    case MIR_TERM_CALL_SUSPEND:
        propagate_edge(term->as.call_suspend.resume_bb, block_count, local_count, out_st, in_states, visited, changed);
        break;
    case MIR_TERM_AWAIT_GROUP:
        propagate_edge(term->as.await_group.resume_bb, block_count, local_count, out_st, in_states, visited, changed);
        break;
    case MIR_TERM_REENTRANT_RECV:
        propagate_edge(term->as.reentrant_recv.resume_bb, block_count, local_count, out_st, in_states, visited, changed);
        break;
    case MIR_TERM_NONE:
    case MIR_TERM_RETURN:
    case MIR_TERM_TRAP:
    case MIR_TERM_REENTRANT_EXIT:
        break;
    }
}

bool cev_mir_check_fn_moves(const MirFn *fn,
                            CevArena *arena,
                            CevDiagList *diags) {
    if (fn == NULL || fn->block_count == 0u || fn->local_count == 0u) {
        return true;
    }

    uint32_t lc = fn->local_count;
    uint32_t bc = fn->block_count;

    uint8_t *tracked = cev_arena_alloc(arena, lc, 1u);
    if (tracked == NULL) {
        diags->oom = true;
        return false;
    }
    bool any_tracked = false;
    for (uint32_t l = 0u; l < lc; l++) {
        if (fn->locals[l].type != NULL && cev_type_ownership(fn->locals[l].type) > CEV_OWN_COPYABLE) {
            tracked[l] = 1u;
            any_tracked = true;
        }
    }
    if (!any_tracked) {
        return true;
    }

    size_t table_sz = (size_t)bc * (size_t)lc;
    uint8_t *in_states = cev_arena_alloc(arena, table_sz, 1u);
    uint8_t *visited = cev_arena_alloc(arena, bc, 1u);
    uint8_t *cur_st = cev_arena_alloc(arena, lc, 1u);
    if (in_states == NULL || visited == NULL || cur_st == NULL) {
        diags->oom = true;
        return false;
    }

    MoveCtx ctx;
    ctx.fn = fn;
    ctx.diags = diags;
    ctx.tracked = tracked;
    ctx.local_count = lc;

    /* Initialize entry block (bb 0): params are LIVE, all other locals are UNINIT. */
    visited[0] = 1u;
    for (uint32_t l = 0u; l < lc; l++) {
        if (tracked[l] && fn->locals[l].kind == MIR_LOCAL_PARAM) {
            in_states[l] = (uint8_t)MOVE_LIVE;
        } else {
            in_states[l] = (uint8_t)MOVE_UNINIT;
        }
    }

    /* Fixpoint iteration until convergence. */
    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t bi = 0u; bi < bc; bi++) {
            if (!visited[bi]) continue;
            memcpy(cur_st, in_states + (size_t)bi * (size_t)lc, lc);
            const MirBlock *bb = &fn->blocks[bi];
            for (uint32_t ii = 0u; ii < bb->inst_count; ii++) {
                transfer_inst(&ctx, cur_st, &bb->insts[ii], false);
            }
            transfer_term(&ctx, cur_st, &bb->term, false);
            propagate_succs(&bb->term, bc, lc, cur_st, in_states, visited, &changed);
        }
    }

    /* Single diagnostic pass over all reachable blocks. */
    size_t errs_before = diags->error_count;
    for (uint32_t bi = 0u; bi < bc; bi++) {
        if (!visited[bi]) continue;
        memcpy(cur_st, in_states + (size_t)bi * (size_t)lc, lc);
        const MirBlock *bb = &fn->blocks[bi];
        for (uint32_t ii = 0u; ii < bb->inst_count; ii++) {
            transfer_inst(&ctx, cur_st, &bb->insts[ii], true);
        }
        transfer_term(&ctx, cur_st, &bb->term, true);
    }

    return diags->error_count == errs_before && !diags->oom;
}

bool cev_mir_check_program_moves(const CevProgram *prog,
                                 CevArena *arena,
                                 CevDiagList *diags) {
    if (prog == NULL) return true;
    bool ok = true;
    for (size_t i = 0u; i < prog->fn_count && !diags->oom; i++) {
        const CevFnDecl *fn = prog->fns[i];
        if (fn->body == NULL || fn->is_inline || fn->is_comptime ||
            fn->is_poly_template || !fn->uses_ownership_check) {
            continue;
        }
        MirFn mfn;
        memset(&mfn, 0, sizeof(mfn));
        if (!cev_mir_lower_fn(fn, arena, diags, &mfn)) {
            ok = false;
            continue;
        }
        if (!cev_mir_check_fn_moves(&mfn, arena, diags)) {
            ok = false;
        }
    }
    return ok && !diags->oom;
}
