#include "mir.h"

#include <inttypes.h>

static void dump_type(CevBuf *out, const SemaType *t) {
    if (t == NULL) {
        cev_buf_puts(out, "<null>");
        return;
    }
    if (t->is_const) {
        cev_buf_puts(out, "const ");
    }
    switch (t->kind) {
    case STY_VOID: cev_buf_puts(out, "void"); break;
    case STY_ANYOPAQUE: cev_buf_puts(out, "anyopaque"); break;
    case STY_BOOL: cev_buf_puts(out, "bool"); break;
    case STY_STR:  cev_buf_puts(out, "str"); break;
    case STY_UNTYPED_EMPTY_SLICE: cev_buf_puts(out, "empty-slice"); break;
    case STY_SLICE:
        cev_buf_puts(out, "[] ");
        dump_type(out, t->as.slice.elem);
        break;
    case STY_INT:
        if (t->as.int_ty.is_size) {
            cev_buf_puts(out, t->as.int_ty.is_signed ? "isize" : "usize");
        } else {
            cev_buf_printf(out, "%c%u", t->as.int_ty.is_signed ? 'i' : 'u',
                           (unsigned)t->as.int_ty.bits);
        }
        break;
    case STY_FLOAT:
        cev_buf_printf(out, "f%u", (unsigned)t->as.float_ty.bits);
        break;
    case STY_PTR:
        cev_buf_putc(out, '*');
        dump_type(out, t->as.ptr.inner);
        break;
    case STY_ARRAY:
        cev_buf_printf(out, "[%" PRIu64 "]", t->as.array.len);
        dump_type(out, t->as.array.elem);
        break;
    case STY_STRUCT:
        cev_buf_put_str(out, t->as.strct.decl->name);
        break;
    case STY_ENUM:
        cev_buf_put_str(out, t->as.enm.decl->name);
        break;
    case STY_FN:
        if (t->as.fn.is_extern) cev_buf_puts(out, "extern ");
        if (t->as.fn.is_sync) cev_buf_puts(out, "sync ");
        cev_buf_puts(out, "fn(...)");
        break;
    case STY_REENTRANT:
        cev_buf_puts(out, "reentrant(...)");
        break;
    case STY_OPT:
        cev_buf_putc(out, '?');
        dump_type(out, t->as.opt.inner);
        break;
    case STY_TUPLE:
        cev_buf_putc(out, '(');
        for (size_t i = 0u; i < t->as.tuple.elem_count; i++) {
            if (i > 0u) cev_buf_puts(out, ", ");
            dump_type(out, t->as.tuple.elems[i]);
        }
        if (t->as.tuple.elem_count == 1u) cev_buf_putc(out, ',');
        cev_buf_putc(out, ')');
        break;
    case STY_UNTYPED_INT:   cev_buf_puts(out, "untyped_int"); break;
    case STY_UNTYPED_CHAR:  cev_buf_puts(out, "untyped_char"); break;
    case STY_UNTYPED_FLOAT: cev_buf_puts(out, "untyped_float"); break;
    case STY_NULL:          cev_buf_puts(out, "null"); break;
    case STY_UNTYPED_DOT_VARIANT: cev_buf_puts(out, "dot_variant"); break;
    case STY_TYPE:          cev_buf_puts(out, "type"); break;
    case STY_ERROR:         cev_buf_puts(out, "<error>"); break;
    }
}

static void dump_place(CevBuf *out, const MirPlace *p) {
    cev_buf_printf(out, "_%u", p->base);
    for (uint32_t i = 0u; i < p->proj_count; i++) {
        const MirProj *pr = &p->projs[i];
        switch (pr->kind) {
        case MIR_PROJ_DEREF:
            cev_buf_puts(out, ".*");
            break;
        case MIR_PROJ_FIELD:
            cev_buf_printf(out, ".#%u", pr->as.field_idx);
            break;
        case MIR_PROJ_INDEX:
            cev_buf_printf(out, "[_%u]", pr->as.index_local);
            break;
        case MIR_PROJ_ENUM_PAYLOAD:
            cev_buf_printf(out, ".payload#%u", pr->as.variant_idx);
            break;
        }
    }
}

static void dump_operand(CevBuf *out, const MirOperand *op) {
    switch (op->kind) {
    case MIR_OP_LOCAL:
        cev_buf_printf(out, "_%u", op->as.local);
        break;
    case MIR_OP_CONST_INT:
        cev_buf_printf(out, "%" PRId64, op->as.i64_val);
        break;
    case MIR_OP_CONST_UINT:
        if (op->num_is_neg) cev_buf_putc(out, '-');
        cev_buf_printf(out, "%" PRIu64, op->as.u64_val);
        break;
    case MIR_OP_CONST_FLOAT:
        if (op->num_is_neg) cev_buf_putc(out, '-');
        cev_buf_put_str(out, op->as.num_text);
        break;
    case MIR_OP_CONST_BOOL:
        cev_buf_puts(out, op->as.bool_val ? "true" : "false");
        break;
    case MIR_OP_CONST_NULL:
        cev_buf_puts(out, "null");
        break;
    case MIR_OP_CONST_STR:
        cev_buf_put_str(out, op->as.str_val.raw_text);
        break;
    case MIR_OP_CONST_FN:
        cev_buf_putc(out, '@');
        cev_buf_put_str(out, op->as.fn_decl->name);
        break;
    case MIR_OP_GLOBAL_ADDR:
        cev_buf_puts(out, "&@");
        cev_buf_put_str(out, op->as.global_decl->name);
        break;
    case MIR_OP_CONST_UNIT:
        cev_buf_puts(out, "()");
        break;
    case MIR_OP_TYPE_INFO:
        cev_buf_puts(out, "@type_node(");
        dump_type(out, op->as.type_info_target);
        cev_buf_putc(out, ')');
        break;
    case MIR_OP_COMPTIME_VAL:
        cev_buf_puts(out, "@comptime(...)");
        break;
    }
}

static const char *unop_name(MirUnopKind op) {
    switch (op) {
    case MIR_UNOP_NOT:  return "@not";
    case MIR_UNOP_NEG:  return "@neg";
    case MIR_UNOP_BNOT: return "@bnot";
    }
    return "@unop";
}

static const char *builtin_name(MirBuiltinKind k) {
    switch (k) {
    case MIR_BUILTIN_PRINT:        return "@print";
    case MIR_BUILTIN_PRINTLN:      return "@println";
    case MIR_BUILTIN_MODE_REQUIRE: return "@mode_require";
    case MIR_BUILTIN_SIZEOF:           return "@size";
    case MIR_BUILTIN_ALIGNOF:          return "@align";
    case MIR_BUILTIN_ATOMIC_LOAD:      return "@atomic_load";
    case MIR_BUILTIN_READ_CYCLE_COUNTER: return "@__read_cycle_counter";
    case MIR_BUILTIN_ATOMIC_STORE:     return "@atomic_store";
    case MIR_BUILTIN_ATOMIC_FETCH_ADD: return "@atomic_fetch_add";
    case MIR_BUILTIN_ATOMIC_FETCH_SUB: return "@atomic_fetch_sub";
    case MIR_BUILTIN_ATOMIC_SWAP:      return "@atomic_swap";
    case MIR_BUILTIN_ATOMIC_CAS:       return "@atomic_cas";
    case MIR_BUILTIN_MEMCPY:           return "@memcpy";
    case MIR_BUILTIN_MEMMOVE:          return "@memmove";
    case MIR_BUILTIN_MEMSET:           return "@memset";
    case MIR_BUILTIN_MBOX_EMPTY:       return "@mbox_empty";
    case MIR_BUILTIN_REPLACE:          return "@replace";
    case MIR_BUILTIN_FORGET:           return "@forget";
    }
    return "@builtin";
}

static const char *susp_kind_name(MirSuspendKind k) {
    switch (k) {
    case MIR_SUSP_FRAME_CALL:    return "frame";
    case MIR_SUSP_OFFLOAD_FRAME: return "offload_frame";
    case MIR_SUSP_OFFLOAD_THUNK: return "offload_thunk";
    }
    return "suspend";
}

static void dump_inst(CevBuf *out, const MirInst *in) {
    cev_buf_puts(out, "    ");
    switch (in->kind) {
    case MIR_INST_ASSIGN:
        dump_place(out, &in->as.assign.dst);
        cev_buf_puts(out, " = ");
        dump_operand(out, &in->as.assign.src);
        break;
    case MIR_INST_MOVE:
        cev_buf_printf(out, "_%u = move _%u", in->as.move_op.dst, in->as.move_op.src);
        break;
    case MIR_INST_LOAD:
        cev_buf_printf(out, "_%u = %s ", in->as.load.dst,
                       in->as.load.is_borrow ? "load.borrow" : "load");
        dump_place(out, &in->as.load.src);
        break;
    case MIR_INST_ADDR_OF:
        cev_buf_printf(out, "_%u = &", in->as.addr_of.dst);
        dump_place(out, &in->as.addr_of.src);
        break;
    case MIR_INST_UNARY:
        cev_buf_printf(out, "_%u = %s ", in->as.unary.dst, unop_name(in->as.unary.op));
        dump_operand(out, &in->as.unary.src);
        break;
    case MIR_INST_BINARY:
        cev_buf_printf(out, "_%u = %s ", in->as.binary.dst,
                       cev_token_kind_name(in->as.binary.op));
        dump_operand(out, &in->as.binary.lhs);
        cev_buf_puts(out, ", ");
        dump_operand(out, &in->as.binary.rhs);
        break;
    case MIR_INST_CAST:
        cev_buf_printf(out, "_%u = cast ", in->as.cast.dst);
        dump_operand(out, &in->as.cast.src);
        cev_buf_puts(out, " as ");
        dump_type(out, in->as.cast.to_type);
        break;
    case MIR_INST_STRUCT_INIT:
        cev_buf_printf(out, "_%u = ", in->as.struct_init.dst);
        cev_buf_put_str(out, in->as.struct_init.decl->name);
        cev_buf_puts(out, "{ ");
        for (uint32_t i = 0u; i < in->as.struct_init.field_count; i++) {
            if (i > 0u) cev_buf_puts(out, ", ");
            dump_operand(out, &in->as.struct_init.fields[i]);
        }
        cev_buf_puts(out, " }");
        break;
    case MIR_INST_ARRAY_INIT:
        cev_buf_printf(out, "_%u = [", in->as.array_init.dst);
        for (uint32_t i = 0u; i < in->as.array_init.elem_count; i++) {
            if (i > 0u) cev_buf_puts(out, ", ");
            dump_operand(out, &in->as.array_init.elems[i]);
        }
        cev_buf_putc(out, ']');
        break;
    case MIR_INST_TUPLE_INIT:
        cev_buf_printf(out, "_%u = (", in->as.array_init.dst);
        for (uint32_t i = 0u; i < in->as.array_init.elem_count; i++) {
            if (i > 0u) cev_buf_puts(out, ", ");
            dump_operand(out, &in->as.array_init.elems[i]);
        }
        if (in->as.array_init.elem_count == 1u) cev_buf_putc(out, ',');
        cev_buf_putc(out, ')');
        break;
    case MIR_INST_SLICE:
        cev_buf_printf(out, "_%u = slice(", in->as.slice.dst);
        dump_operand(out, &in->as.slice.base);
        cev_buf_puts(out, ", ");
        if (in->as.slice.has_lo) dump_operand(out, &in->as.slice.lo); else cev_buf_puts(out, "0");
        cev_buf_puts(out, "..");
        if (in->as.slice.has_hi) dump_operand(out, &in->as.slice.hi); else cev_buf_puts(out, "len");
        cev_buf_putc(out, ')');
        break;
    case MIR_INST_ENUM_INIT:
        cev_buf_printf(out, "_%u = ", in->as.enum_init.dst);
        cev_buf_put_str(out, in->as.enum_init.decl->name);
        cev_buf_printf(out, "::#%u", in->as.enum_init.variant_idx);
        if (in->as.enum_init.has_payload) {
            cev_buf_putc(out, '(');
            dump_operand(out, &in->as.enum_init.payload);
            cev_buf_putc(out, ')');
        }
        break;
    case MIR_INST_ENUM_TAG:
        cev_buf_printf(out, "_%u = @tag ", in->as.enum_tag.dst);
        dump_operand(out, &in->as.enum_tag.src);
        break;
    case MIR_INST_RESULT_CONV:
        cev_buf_printf(out, "_%u = result_conv ", in->as.result_conv.dst);
        dump_operand(out, &in->as.result_conv.src);
        break;
    case MIR_INST_OPT_IS_NULL:
        cev_buf_printf(out, "_%u = opt_is_null ", in->as.opt_op.dst);
        dump_operand(out, &in->as.opt_op.src);
        break;
    case MIR_INST_OPT_UNWRAP:
        cev_buf_printf(out, "_%u = opt_unwrap ", in->as.opt_op.dst);
        dump_operand(out, &in->as.opt_op.src);
        break;
    case MIR_INST_CALL_SYNC:
        if (in->as.call_sync.dst != MIR_LOCAL_NONE) {
            cev_buf_printf(out, "_%u = ", in->as.call_sync.dst);
        }
        cev_buf_puts(out, in->as.call_sync.is_extern ? "call_extern_sync " : "call_sync ");
        dump_operand(out, &in->as.call_sync.callee);
        cev_buf_putc(out, '(');
        for (uint32_t i = 0u; i < in->as.call_sync.arg_count; i++) {
            if (i > 0u) cev_buf_puts(out, ", ");
            dump_operand(out, &in->as.call_sync.args[i]);
        }
        cev_buf_putc(out, ')');
        break;
    case MIR_INST_SPAWN:
        cev_buf_puts(out, "spawn ");
        dump_operand(out, &in->as.spawn.callee);
        cev_buf_putc(out, '(');
        for (uint32_t i = 0u; i < in->as.spawn.arg_count; i++) {
            if (i > 0u) cev_buf_puts(out, ", ");
            dump_operand(out, &in->as.spawn.args[i]);
        }
        cev_buf_putc(out, ')');
        break;
    case MIR_INST_REENTRANT_REPLY:
        cev_buf_puts(out, "reply");
        if (in->as.reply.has_val) {
            cev_buf_putc(out, ' ');
            dump_operand(out, &in->as.reply.val);
        }
        break;
    case MIR_INST_BUILTIN:
        if (in->as.builtin.dst != MIR_LOCAL_NONE) {
            cev_buf_printf(out, "_%u = ", in->as.builtin.dst);
        }
        cev_buf_puts(out, builtin_name(in->as.builtin.kind));
        cev_buf_putc(out, '(');
        if (in->as.builtin.kind == MIR_BUILTIN_SIZEOF) {
            dump_type(out, in->as.builtin.target_type);
        } else {
            for (uint32_t i = 0u; i < in->as.builtin.arg_count; i++) {
                if (i > 0u) cev_buf_puts(out, ", ");
                dump_operand(out, &in->as.builtin.args[i]);
            }
        }
        cev_buf_putc(out, ')');
        break;
    }
    cev_buf_putc(out, '\n');
}

static void dump_term(CevBuf *out, const MirTerm *t) {
    cev_buf_puts(out, "    ");
    switch (t->kind) {
    case MIR_TERM_REENTRANT_RECV:
        if (t->as.reentrant_recv.dst != MIR_LOCAL_NONE) {
            cev_buf_printf(out, "_%u = ", t->as.reentrant_recv.dst);
        }
        cev_buf_printf(out, "receive [cut=%u] -> bb%u",
                       t->as.reentrant_recv.cut_id, t->as.reentrant_recv.resume_bb);
        break;
    case MIR_TERM_REENTRANT_EXIT:
        cev_buf_puts(out, "reentrant_exit");
        break;
    case MIR_TERM_NONE:
        cev_buf_puts(out, "<unterminated>");
        break;
    case MIR_TERM_BR:
        cev_buf_printf(out, "br bb%u", t->as.br.target);
        break;
    case MIR_TERM_COND_BR:
        cev_buf_puts(out, "cond_br ");
        dump_operand(out, &t->as.cond_br.cond);
        cev_buf_printf(out, " ? bb%u : bb%u",
                       t->as.cond_br.true_bb, t->as.cond_br.false_bb);
        break;
    case MIR_TERM_SWITCH_INT:
        cev_buf_puts(out, "switch ");
        dump_operand(out, &t->as.switch_int.discr);
        cev_buf_puts(out, " [");
        for (uint32_t i = 0u; i < t->as.switch_int.case_count; i++) {
            const MirSwitchCase *c = &t->as.switch_int.cases[i];
            if (i > 0u) cev_buf_puts(out, ", ");
            if (c->is_signed) {
                cev_buf_printf(out, "%" PRId64 " => bb%u", c->s_val, c->target_bb);
            } else {
                cev_buf_printf(out, "%" PRIu64 " => bb%u", c->u_val, c->target_bb);
            }
        }
        cev_buf_printf(out, "] else bb%u", t->as.switch_int.default_bb);
        break;
    case MIR_TERM_RETURN:
        cev_buf_puts(out, "ret");
        if (t->as.ret.has_val) {
            cev_buf_putc(out, ' ');
            dump_operand(out, &t->as.ret.val);
        }
        break;
    case MIR_TERM_TRAP:
        cev_buf_puts(out, "trap");
        break;
    case MIR_TERM_YIELD:
        cev_buf_printf(out, "yield cut#%u -> bb%u",
                       t->as.yield_term.cut_id, t->as.yield_term.resume_bb);
        break;
    case MIR_TERM_SLEEP_MS:
        cev_buf_puts(out, "sleep_ms ");
        dump_operand(out, &t->as.sleep_ms.ms);
        cev_buf_printf(out, " cut#%u -> bb%u",
                       t->as.sleep_ms.cut_id, t->as.sleep_ms.resume_bb);
        break;
    case MIR_TERM_IO_SUBMIT:
        if (t->as.io_submit.dst != MIR_LOCAL_NONE) {
            cev_buf_printf(out, "_%u = ", t->as.io_submit.dst);
        }
        cev_buf_puts(out, "io_submit(");
        dump_operand(out, &t->as.io_submit.op);
        cev_buf_puts(out, ", ");
        dump_operand(out, &t->as.io_submit.handle);
        cev_buf_puts(out, ", ");
        dump_operand(out, &t->as.io_submit.buf);
        cev_buf_puts(out, ", ");
        dump_operand(out, &t->as.io_submit.len);
        cev_buf_puts(out, ", ");
        dump_operand(out, &t->as.io_submit.offset);
        cev_buf_printf(out, ") cut#%u -> bb%u",
                       t->as.io_submit.cut_id, t->as.io_submit.resume_bb);
        break;
    case MIR_TERM_CALL_SUSPEND:
        if (t->as.call_suspend.dst != MIR_LOCAL_NONE) {
            cev_buf_printf(out, "_%u = ", t->as.call_suspend.dst);
        }
        cev_buf_printf(out, "call_suspend(%s, cut#%u) ",
                       susp_kind_name(t->as.call_suspend.susp_kind),
                       t->as.call_suspend.cut_id);
        dump_operand(out, &t->as.call_suspend.callee);
        cev_buf_putc(out, '(');
        for (uint32_t i = 0u; i < t->as.call_suspend.arg_count; i++) {
            if (i > 0u) cev_buf_puts(out, ", ");
            dump_operand(out, &t->as.call_suspend.args[i]);
        }
        cev_buf_printf(out, ") -> bb%u", t->as.call_suspend.resume_bb);
        break;
    case MIR_TERM_AWAIT_GROUP:
        if (t->as.await_group.is_destruct) {
            cev_buf_putc(out, '(');
            for (uint32_t i = 0u; i < t->as.await_group.branch_count; i++) {
                if (i > 0u) cev_buf_puts(out, ", ");
                cev_buf_printf(out, "_%u", t->as.await_group.destruct_dsts[i]);
            }
            cev_buf_puts(out, ") = ");
        } else if (t->as.await_group.dst != MIR_LOCAL_NONE) {
            cev_buf_printf(out, "_%u = ", t->as.await_group.dst);
        }
        cev_buf_printf(out, "await.%s(cut#%u, n=%u) -> bb%u",
                       t->as.await_group.is_any ? "any" : "all",
                       t->as.await_group.cut_id,
                       t->as.await_group.branch_count,
                       t->as.await_group.resume_bb);
        break;
    }
    cev_buf_putc(out, '\n');
}

void cev_mir_dump_buf(const MirProgram *mir, CevBuf *out) {
    if (mir == NULL || out == NULL) {
        return;
    }
    for (uint32_t fi = 0u; fi < mir->fn_count; fi++) {
        const MirFn *fn = &mir->fns[fi];
        const char *track = fn->is_extern_ccc ? "extern_ccc"
                                              : (fn->is_frame_fn ? "track2" : "track1");
        cev_buf_printf(out, "fn @%.*s() -> ",
                       (int)fn->decl->name.len, fn->decl->name.ptr);
        dump_type(out, fn->decl->resolved_ret_type);
        cev_buf_printf(out, " [%s, cuts=%u, locals=%u, bbs=%u] {\n",
                       track, fn->cut_count, fn->local_count, fn->block_count);

        for (uint32_t li = 0u; li < fn->local_count; li++) {
            const MirLocal *loc = &fn->locals[li];
            const char *k = (loc->kind == MIR_LOCAL_PARAM) ? "param"
                            : (loc->kind == MIR_LOCAL_USER ? "user" : "temp");
            cev_buf_printf(out, "  local _%u: ", loc->id);
            dump_type(out, loc->type);
            cev_buf_printf(out, " ; %s", k);
            if (loc->name.len > 0u) {
                cev_buf_printf(out, " '%.*s'", (int)loc->name.len, loc->name.ptr);
            }
            if ((loc->flags & MIR_LOCAL_FLAG_ADDR_TAKEN) != 0u) {
                cev_buf_puts(out, " [addr_taken]");
            }
            cev_buf_putc(out, '\n');
        }

        for (uint32_t bi = 0u; bi < fn->block_count; bi++) {
            const MirBlock *bb = &fn->blocks[bi];
            cev_buf_printf(out, "  bb%u:\n", bb->id);
            for (uint32_t ii = 0u; ii < bb->inst_count; ii++) {
                dump_inst(out, &bb->insts[ii]);
            }
            dump_term(out, &bb->term);
        }
        cev_buf_puts(out, "}\n\n");
    }
}
