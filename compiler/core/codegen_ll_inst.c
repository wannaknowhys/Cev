#include "codegen_ll_internal.h"

#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

static void emit_int_minmax(LlCg *cg, const SemaType *ty, int64_t *out_min, int64_t *out_max) {
    uint8_t bits = ty->as.int_ty.is_size ? 64u : ty->as.int_ty.bits;
    (void)cg;
    if (bits == 8u) { *out_min = INT8_MIN; *out_max = INT8_MAX; }
    else if (bits == 16u) { *out_min = INT16_MIN; *out_max = INT16_MAX; }
    else if (bits == 32u) { *out_min = INT32_MIN; *out_max = INT32_MAX; }
    else { *out_min = INT64_MIN; *out_max = INT64_MAX; }
}

static const char *emit_int_binop(LlCg *cg,
                                  CevTokenKind op,
                                  const SemaType *ty,
                                  const char *lv,
                                  const char *rv) {
    bool is_signed = ty->as.int_ty.is_signed;
    const char *lty = cev_llcg_ll_type(cg, ty);

    switch (op) {
    case TOK_PLUS:
    case TOK_MINUS:
    case TOK_STAR: {
        if (!cg->safety_checks) {
            const char *ins = (op == TOK_PLUS) ? "add" : (op == TOK_MINUS ? "sub" : "mul");
            const char *flag = is_signed ? "nsw" : "nuw";
            const char *res = cev_llcg_fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = %s %s %s %s, %s\n",
                           res, ins, flag, lty, lv, rv);
            return res;
        }
        const char *intr = NULL;
        if (op == TOK_PLUS) intr = is_signed ? "sadd" : "uadd";
        else if (op == TOK_MINUS) intr = is_signed ? "ssub" : "usub";
        else intr = is_signed ? "smul" : "umul";
        const char *pair = cev_llcg_fresh_tmp(cg);
        const char *val = cev_llcg_fresh_tmp(cg);
        const char *ovf = cev_llcg_fresh_tmp(cg);
        const char *trap_bb = cev_llcg_fresh_lbl(cg, "ovf_trap");
        const char *ok_bb = cev_llcg_fresh_lbl(cg, "ovf_ok");
        cev_buf_printf(&cg->body_buf,
                       "  %s = call { %s, i1 } @llvm.%s.with.overflow.%s(%s %s, %s %s)\n",
                       pair, lty, intr, lty, lty, lv, lty, rv);
        cev_buf_printf(&cg->body_buf, "  %s = extractvalue { %s, i1 } %s, 0\n", val, lty, pair);
        cev_buf_printf(&cg->body_buf, "  %s = extractvalue { %s, i1 } %s, 1\n", ovf, lty, pair);
        cev_llcg_emit_cond_br(cg, ovf, trap_bb, ok_bb);
        cev_llcg_emit_label(cg, trap_bb);
        cev_llcg_emit_trap_bb(cg, "@.trap.ovf");
        cev_llcg_emit_label(cg, ok_bb);
        return val;
    }
    case TOK_SLASH:
    case TOK_PERCENT: {
        if (!cg->safety_checks) {
            const char *res = cev_llcg_fresh_tmp(cg);
            const char *ins = (op == TOK_SLASH) ? (is_signed ? "sdiv" : "udiv")
                                                : (is_signed ? "srem" : "urem");
            cev_ll_binop(&cg->body_buf, res, ins, lty, lv, rv);
            return res;
        }
        const char *is_zero = cev_llcg_fresh_tmp(cg);
        const char *trap_bb = cev_llcg_fresh_lbl(cg, "div_trap");
        const char *chk_ok = cev_llcg_fresh_lbl(cg, "div_ok");
        cev_ll_icmp(&cg->body_buf, is_zero, "eq", lty, rv, "0");
        if (is_signed) {
            int64_t mn = 0, mx = 0;
            emit_int_minmax(cg, ty, &mn, &mx);
            const char *is_min = cev_llcg_fresh_tmp(cg);
            const char *is_neg1 = cev_llcg_fresh_tmp(cg);
            const char *min_ovf = cev_llcg_fresh_tmp(cg);
            const char *bad = cev_llcg_fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = icmp eq %s %s, %lld\n", is_min, lty, lv, (long long)mn);
            cev_ll_icmp(&cg->body_buf, is_neg1, "eq", lty, rv, "-1");
            cev_ll_binop(&cg->body_buf, min_ovf, "and", "i1", is_min, is_neg1);
            cev_ll_binop(&cg->body_buf, bad, "or", "i1", is_zero, min_ovf);
            cev_llcg_emit_cond_br(cg, bad, trap_bb, chk_ok);
        } else {
            cev_llcg_emit_cond_br(cg, is_zero, trap_bb, chk_ok);
        }
        cev_llcg_emit_label(cg, trap_bb);
        cev_llcg_emit_trap_bb(cg, op == TOK_SLASH ? "@.trap.div" : "@.trap.mod");
        cev_llcg_emit_label(cg, chk_ok);
        const char *res = cev_llcg_fresh_tmp(cg);
        const char *ins = (op == TOK_SLASH) ? (is_signed ? "sdiv" : "udiv")
                                            : (is_signed ? "srem" : "urem");
        cev_ll_binop(&cg->body_buf, res, ins, lty, lv, rv);
        return res;
    }
    case TOK_PLUS_WRAP: {
        const char *res = cev_llcg_fresh_tmp(cg);
        cev_ll_binop(&cg->body_buf, res, "add", lty, lv, rv);
        return res;
    }
    case TOK_MINUS_WRAP: {
        const char *res = cev_llcg_fresh_tmp(cg);
        cev_ll_binop(&cg->body_buf, res, "sub", lty, lv, rv);
        return res;
    }
    case TOK_STAR_WRAP: {
        const char *res = cev_llcg_fresh_tmp(cg);
        cev_ll_binop(&cg->body_buf, res, "mul", lty, lv, rv);
        return res;
    }
    case TOK_PLUS_SAT:
    case TOK_MINUS_SAT: {
        const char *intr = (op == TOK_PLUS_SAT) ? (is_signed ? "sadd" : "uadd")
                                                : (is_signed ? "ssub" : "usub");
        const char *res = cev_llcg_fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = call %s @llvm.%s.sat.%s(%s %s, %s %s)\n",
                       res, lty, intr, lty, lty, lv, lty, rv);
        return res;
    }
    case TOK_STAR_SAT: {
        const char *pair = cev_llcg_fresh_tmp(cg);
        const char *val = cev_llcg_fresh_tmp(cg);
        const char *ovf = cev_llcg_fresh_tmp(cg);
        const char *res = cev_llcg_fresh_tmp(cg);
        if (!is_signed) {
            cev_buf_printf(&cg->body_buf,
                           "  %s = call { %s, i1 } @llvm.umul.with.overflow.%s(%s %s, %s %s)\n",
                           pair, lty, lty, lty, lv, lty, rv);
            cev_buf_printf(&cg->body_buf, "  %s = extractvalue { %s, i1 } %s, 0\n", val, lty, pair);
            cev_buf_printf(&cg->body_buf, "  %s = extractvalue { %s, i1 } %s, 1\n", ovf, lty, pair);
            cev_ll_select(&cg->body_buf, res, ovf, lty, "-1", val);
            return res;
        }
        int64_t mn = 0, mx = 0;
        emit_int_minmax(cg, ty, &mn, &mx);
        const char *x = cev_llcg_fresh_tmp(cg);
        const char *neg = cev_llcg_fresh_tmp(cg);
        const char *clamp = cev_llcg_fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf,
                       "  %s = call { %s, i1 } @llvm.smul.with.overflow.%s(%s %s, %s %s)\n",
                       pair, lty, lty, lty, lv, lty, rv);
        cev_buf_printf(&cg->body_buf, "  %s = extractvalue { %s, i1 } %s, 0\n", val, lty, pair);
        cev_buf_printf(&cg->body_buf, "  %s = extractvalue { %s, i1 } %s, 1\n", ovf, lty, pair);
        cev_ll_binop(&cg->body_buf, x, "xor", lty, lv, rv);
        cev_ll_icmp(&cg->body_buf, neg, "slt", lty, x, "0");
        cev_buf_printf(&cg->body_buf, "  %s = select i1 %s, %s %lld, %s %lld\n",
                       clamp, neg, lty, (long long)mn, lty, (long long)mx);
        cev_ll_select(&cg->body_buf, res, ovf, lty, clamp, val);
        return res;
    }
    case TOK_AMP: {
        const char *r = cev_llcg_fresh_tmp(cg);
        cev_ll_binop(&cg->body_buf, r, "and", lty, lv, rv);
        return r;
    }
    case TOK_PIPE: {
        const char *r = cev_llcg_fresh_tmp(cg);
        cev_ll_binop(&cg->body_buf, r, "or", lty, lv, rv);
        return r;
    }
    case TOK_CARET: {
        const char *r = cev_llcg_fresh_tmp(cg);
        cev_ll_binop(&cg->body_buf, r, "xor", lty, lv, rv);
        return r;
    }
    case TOK_SHL:
    case TOK_SHR: {
        const char *r = cev_llcg_fresh_tmp(cg);
        const char *ins = (op == TOK_SHL) ? "shl" : (is_signed ? "ashr" : "lshr");
        cev_ll_binop(&cg->body_buf, r, ins, lty, lv, rv);
        return r;
    }
    default:
        return lv;
    }
}

static const char *emit_int_matches_enum_variant_i1(LlCg *cg,
                                                    const SemaType *src_ty,
                                                    const char *src_val,
                                                    const CevEnumDecl *ed) {
    bool src_signed = src_ty->as.int_ty.is_signed;
    uint8_t sb = src_ty->as.int_ty.is_size ? 64u : src_ty->as.int_ty.bits;
    const char *slty = cev_llcg_ll_type(cg, src_ty);
    const char *v64 = src_val;
    if (sb < 64u) {
        const char *ext = cev_llcg_fresh_tmp(cg);
        cev_ll_cast(&cg->body_buf, ext, src_signed ? "sext" : "zext", slty, src_val, "i64");
        v64 = ext;
    }

    if (cev_llcg_enum_has_sequential_zero_tags(ed) && ed->variant_count > 0u) {
        const char *ok = cev_llcg_fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = icmp ult i64 %s, %zu\n",
                       ok, v64, ed->variant_count);
        return ok;
    }

    bool tag_signed = ed->resolved_tag_type->as.int_ty.is_signed;
    const char *acc = NULL;
    for (size_t i = 0u; i < ed->variant_count; i++) {
        const CevEnumVariant *v = &ed->variants[i];
        if (!src_signed && tag_signed && v->tag_signed < 0) continue;
        if (src_signed && !tag_signed && v->tag_unsigned > (uint64_t)INT64_MAX) continue;
        const char *cmp = cev_llcg_fresh_tmp(cg);
        if (tag_signed) {
            cev_buf_printf(&cg->body_buf, "  %s = icmp eq i64 %s, %lld\n",
                           cmp, v64, (long long)v->tag_signed);
        } else {
            cev_buf_printf(&cg->body_buf, "  %s = icmp eq i64 %s, %llu\n",
                           cmp, v64, (unsigned long long)v->tag_unsigned);
        }
        if (acc == NULL) {
            acc = cmp;
        } else {
            const char *ored = cev_llcg_fresh_tmp(cg);
            cev_ll_binop(&cg->body_buf, ored, "or", "i1", acc, cmp);
            acc = ored;
        }
    }
    return acc != NULL ? acc : "false";
}

static void emit_opt_enum_check_tag_valid(LlCg *cg, const CevEnumDecl *ed, const char *tag_val) {
    if (!cg->safety_checks) return;
    const char *tag_ll = cev_llcg_ll_type(cg, ed->resolved_tag_type);
    const char *is_null = cev_llcg_fresh_tmp(cg);
    cev_ll_icmp(&cg->body_buf, is_null, "eq", tag_ll, tag_val, "-1");
    const char *is_var = emit_int_matches_enum_variant_i1(cg, ed->resolved_tag_type, tag_val, ed);
    const char *valid = cev_llcg_fresh_tmp(cg);
    cev_ll_binop(&cg->body_buf, valid, "or", "i1", is_null, is_var);
    const char *ok_bb = cev_llcg_fresh_lbl(cg, "opt_tag_ok");
    const char *trap_bb = cev_llcg_fresh_lbl(cg, "opt_tag_trap");
    cev_llcg_emit_cond_br(cg, valid, ok_bb, trap_bb);
    cev_llcg_emit_label(cg, trap_bb);
    cev_llcg_emit_trap_bb(cg, "@.trap.opt_tag");
    cev_llcg_emit_label(cg, ok_bb);
}

static const char *emit_opt_is_null_i1(LlCg *cg, const SemaType *opt_ty, const char *val) {
    const SemaType *inner = opt_ty->as.opt.inner;
    if (inner->kind == STY_PTR || inner->kind == STY_FN || inner->kind == STY_REENTRANT) {
        const char *res = cev_llcg_fresh_tmp(cg);
        cev_ll_icmp(&cg->body_buf, res, "eq", "ptr", val, "null");
        return res;
    }
    const CevEnumDecl *ed = inner->as.enm.decl;
    const char *tag_ll = cev_llcg_ll_type(cg, ed->resolved_tag_type);
    const char *tag_val = val;
    if (ed->has_payload) {
        const char *ev = cev_llcg_fresh_tmp(cg);
        cev_ll_extractvalue(&cg->body_buf, ev, cev_llcg_ll_type(cg, inner), val, 0u);
        tag_val = ev;
    }
    emit_opt_enum_check_tag_valid(cg, ed, tag_val);
    const char *res = cev_llcg_fresh_tmp(cg);
    cev_ll_icmp(&cg->body_buf, res, "eq", tag_ll, tag_val, "-1");
    return res;
}

static const char *emit_cast_val(LlCg *cg,
                                 const SemaType *src_ty,
                                 const SemaType *dst_ty,
                                 const char *val) {
    if (src_ty == NULL || dst_ty == NULL || val == NULL) return val;

    /* Optional <-> non-optional bit-identity conversions (niche representation). */
    if (dst_ty->kind == STY_OPT) {
        const SemaType *din = dst_ty->as.opt.inner;
        if (src_ty->kind == STY_OPT) {
            if (src_ty->as.opt.inner->kind == STY_PTR && din->kind == STY_PTR) return val;
            if (src_ty->as.opt.inner->kind == STY_FN && din->kind == STY_FN) return val;
            if (src_ty->as.opt.inner->kind == STY_REENTRANT && din->kind == STY_REENTRANT) return val;
            if (src_ty->as.opt.inner->kind == STY_ENUM && din->kind == STY_ENUM) return val;
        }
        if (src_ty->kind == STY_PTR && din->kind == STY_PTR) return val;
        if (src_ty->kind == STY_FN && din->kind == STY_FN) return val;
        if (src_ty->kind == STY_REENTRANT && din->kind == STY_REENTRANT) return val;
        if (src_ty->kind == STY_ENUM && din->kind == STY_ENUM) return val;
        if (src_ty->kind == STY_NULL) {
            if (din->kind == STY_PTR || din->kind == STY_FN || din->kind == STY_REENTRANT) return "null";
            if (din->kind == STY_ENUM) {
                const CevEnumDecl *ed = din->as.enm.decl;
                if (!ed->has_payload) return "-1";
                const char *r = cev_llcg_fresh_tmp(cg);
                cev_ll_insertvalue(&cg->body_buf, r, cev_llcg_ll_type(cg, din), "undef",
                                   cev_llcg_ll_type(cg, ed->resolved_tag_type), "-1", 0u);
                return r;
            }
        }
        if (src_ty->kind == STY_INT && din->kind == STY_PTR) {
            /* int -> ?.* T: 0 becomes null, all 64-bit addresses valid, zero runtime check. */
            const char *slty = cev_llcg_ll_type(cg, src_ty);
            uint8_t sb = src_ty->as.int_ty.is_size ? 64u : src_ty->as.int_ty.bits;
            const char *i64v = val;
            if (sb < 64u) {
                const char *ext = cev_llcg_fresh_tmp(cg);
                cev_ll_cast(&cg->body_buf, ext, src_ty->as.int_ty.is_signed ? "sext" : "zext", slty, val, "i64");
                i64v = ext;
            }
            const char *r = cev_llcg_fresh_tmp(cg);
            cev_ll_cast(&cg->body_buf, r, "inttoptr", "i64", i64v, "ptr");
            return r;
        }
        if (src_ty->kind == STY_INT && din->kind == STY_ENUM && !din->as.enm.decl->has_payload) {
            /* int -> ?Enum: preserve defined variants, fold undefined integers to canonical null (-1). */
            const CevEnumDecl *ed = din->as.enm.decl;
            const char *matches = emit_int_matches_enum_variant_i1(cg, src_ty, val, ed);
            const SemaType *tag_ty = ed->resolved_tag_type;
            const char *conv = emit_cast_val(cg, src_ty, tag_ty, val);
            const char *tag_ll = cev_llcg_ll_type(cg, tag_ty);
            const char *res = cev_llcg_fresh_tmp(cg);
            cev_ll_select(&cg->body_buf, res, matches, tag_ll, conv, "-1");
            return res;
        }
    }
    if (src_ty->kind == STY_OPT) {
        const SemaType *sin = src_ty->as.opt.inner;
        if (sin->kind == STY_PTR && dst_ty->kind == STY_INT) {
            return emit_cast_val(cg, sin, dst_ty, val);
        }
        if (sin->kind == dst_ty->kind) {
            return val;
        }
    }

    /* Checked int -> non-null pure Enum cast (Debug/ReleaseSafe trap, ReleaseFast/Small contract). */
    if (src_ty->kind == STY_INT && dst_ty->kind == STY_ENUM && !dst_ty->as.enm.decl->has_payload) {
        const CevEnumDecl *ed = dst_ty->as.enm.decl;
        if (cg->safety_checks) {
            const char *matches = emit_int_matches_enum_variant_i1(cg, src_ty, val, ed);
            const char *ok_bb = cev_llcg_fresh_lbl(cg, "enum_cast_ok");
            const char *trap_bb = cev_llcg_fresh_lbl(cg, "enum_cast_trap");
            cev_llcg_emit_cond_br(cg, matches, ok_bb, trap_bb);
            cev_llcg_emit_label(cg, trap_bb);
            cev_llcg_emit_trap_bb(cg, "@.trap.enum_cast");
            cev_llcg_emit_label(cg, ok_bb);
        }
        dst_ty = ed->resolved_tag_type;
    }

    if (src_ty->kind == STY_ENUM && !src_ty->as.enm.decl->has_payload) {
        src_ty = src_ty->as.enm.decl->resolved_tag_type;
    }
    if (dst_ty->kind == STY_ENUM && !dst_ty->as.enm.decl->has_payload) {
        dst_ty = dst_ty->as.enm.decl->resolved_tag_type;
    }

    const char *slty = cev_llcg_ll_type(cg, src_ty);
    const char *dlty = cev_llcg_ll_type(cg, dst_ty);

    if (src_ty->kind == STY_PTR && dst_ty->kind == STY_PTR) return val;
    if (src_ty->kind == STY_FN && dst_ty->kind == STY_FN) return val;
    if (src_ty->kind == STY_REENTRANT && dst_ty->kind == STY_REENTRANT) return val;
    if ((src_ty->kind == STY_STR && dst_ty->kind == STY_SLICE) ||
        (src_ty->kind == STY_SLICE && dst_ty->kind == STY_STR)) return val;
    if (src_ty->kind == STY_NULL && dst_ty->kind == STY_PTR) return "null";

    if (src_ty->kind == STY_BOOL && dst_ty->kind == STY_INT) {
        uint8_t db = dst_ty->as.int_ty.is_size ? 64u : dst_ty->as.int_ty.bits;
        if (db == 8u) return val;
        const char *r = cev_llcg_fresh_tmp(cg);
        cev_ll_cast(&cg->body_buf, r, "zext", "i8", val, dlty);
        return r;
    }
    if (src_ty->kind == STY_INT && dst_ty->kind == STY_INT) {
        uint8_t sb = src_ty->as.int_ty.is_size ? 64u : src_ty->as.int_ty.bits;
        uint8_t db = dst_ty->as.int_ty.is_size ? 64u : dst_ty->as.int_ty.bits;
        if (sb == db) return val;
        const char *r = cev_llcg_fresh_tmp(cg);
        if (db < sb) {
            cev_ll_cast(&cg->body_buf, r, "trunc", slty, val, dlty);
        } else if (src_ty->as.int_ty.is_signed) {
            cev_ll_cast(&cg->body_buf, r, "sext", slty, val, dlty);
        } else {
            cev_ll_cast(&cg->body_buf, r, "zext", slty, val, dlty);
        }
        return r;
    }
    if (src_ty->kind == STY_INT && dst_ty->kind == STY_FLOAT) {
        const char *r = cev_llcg_fresh_tmp(cg);
        const char *ins = src_ty->as.int_ty.is_signed ? "sitofp" : "uitofp";
        cev_ll_cast(&cg->body_buf, r, ins, slty, val, dlty);
        return r;
    }
    if (src_ty->kind == STY_FLOAT && dst_ty->kind == STY_INT) {
        const char *r = cev_llcg_fresh_tmp(cg);
        const char *ins = dst_ty->as.int_ty.is_signed ? "fptosi" : "fptoui";
        cev_ll_cast(&cg->body_buf, r, ins, slty, val, dlty);
        return r;
    }
    if (src_ty->kind == STY_FLOAT && dst_ty->kind == STY_FLOAT) {
        if (src_ty->as.float_ty.bits == dst_ty->as.float_ty.bits) return val;
        const char *r = cev_llcg_fresh_tmp(cg);
        const char *ins = (dst_ty->as.float_ty.bits > src_ty->as.float_ty.bits) ? "fpext" : "fptrunc";
        cev_ll_cast(&cg->body_buf, r, ins, slty, val, dlty);
        return r;
    }
    if (src_ty->kind == STY_PTR && dst_ty->kind == STY_INT) {
        const char *i64v = cev_llcg_fresh_tmp(cg);
        cev_ll_cast(&cg->body_buf, i64v, "ptrtoint", "ptr", val, "i64");
        uint8_t db = dst_ty->as.int_ty.is_size ? 64u : dst_ty->as.int_ty.bits;
        if (db == 64u) return i64v;
        const char *r = cev_llcg_fresh_tmp(cg);
        cev_ll_cast(&cg->body_buf, r, "trunc", "i64", i64v, dlty);
        return r;
    }
    if (src_ty->kind == STY_INT && dst_ty->kind == STY_PTR) {
        uint8_t sb = src_ty->as.int_ty.is_size ? 64u : src_ty->as.int_ty.bits;
        const char *i64v = val;
        if (sb < 64u) {
            const char *ext = cev_llcg_fresh_tmp(cg);
            cev_ll_cast(&cg->body_buf, ext, src_ty->as.int_ty.is_signed ? "sext" : "zext", slty, val, "i64");
            i64v = ext;
        }
        if (cg->safety_checks) {
            const char *is_z = cev_llcg_fresh_tmp(cg);
            const char *trap_bb = cev_llcg_fresh_lbl(cg, "null_cast_trap");
            const char *ok_bb = cev_llcg_fresh_lbl(cg, "null_cast_ok");
            cev_ll_icmp(&cg->body_buf, is_z, "eq", "i64", i64v, "0");
            cev_llcg_emit_cond_br(cg, is_z, trap_bb, ok_bb);
            cev_llcg_emit_label(cg, trap_bb);
            cev_llcg_emit_trap_bb(cg, "@.trap.null_cast");
            cev_llcg_emit_label(cg, ok_bb);
        }
        const char *r = cev_llcg_fresh_tmp(cg);
        cev_ll_cast(&cg->body_buf, r, "inttoptr", "i64", i64v, "ptr");
        return r;
    }
    return val;
}


const char *cev_llcg_emit_mir_operand(LlCg *cg, const MirOperand *op) {
    if (op == NULL || cg->terminated) return NULL;
    switch (op->kind) {
    case MIR_OP_LOCAL:
        return cev_llcg_emit_load_val(cg, cev_llcg_slot_ptr(cg, op->as.local), cg->mir_fn->locals[op->as.local].type);
    case MIR_OP_CONST_INT:
        if (op->type != NULL && op->type->kind == STY_FLOAT) {
            return cev_ll_format_double_hex(cg->arena, cg->diags, (double)op->as.i64_val, op->type->as.float_ty.bits == 32u);
        }
        return cev_ll_format_int_imm(cg->arena, cg->diags, op->type, op->as.i64_val, (uint64_t)op->as.i64_val);
    case MIR_OP_CONST_UINT:
        if (op->type != NULL && op->type->kind == STY_FLOAT) {
            double dv = op->num_is_neg ? -(double)op->as.u64_val : (double)op->as.u64_val;
            return cev_ll_format_double_hex(cg->arena, cg->diags, dv, op->type->as.float_ty.bits == 32u);
        }
        return cev_ll_format_int_imm(cg->arena, cg->diags, op->type, (int64_t)op->as.u64_val, op->as.u64_val);
    case MIR_OP_CONST_FLOAT:
        return cev_ll_emit_float_hex(cg->arena, cg->diags, op->as.num_text, op->num_is_neg,
                              op->type != NULL && op->type->as.float_ty.bits == 32u);
    case MIR_OP_CONST_BOOL:
        return op->as.bool_val ? "1" : "0";
    case MIR_OP_CONST_NULL:
        if (op->type != NULL && op->type->kind == STY_OPT &&
            op->type->as.opt.inner != NULL && op->type->as.opt.inner->kind == STY_ENUM) {
            const CevEnumDecl *ed = op->type->as.opt.inner->as.enm.decl;
            if (!ed->has_payload) {
                return "-1";
            }
            const char *r = cev_llcg_fresh_tmp(cg);
            cev_ll_insertvalue(&cg->body_buf, r, cev_llcg_ll_type(cg, op->type->as.opt.inner), "undef",
                               cev_llcg_ll_type(cg, ed->resolved_tag_type), "-1", 0u);
            return r;
        }
        return "null";
    case MIR_OP_CONST_STR: {
        const char *g = cev_llcg_intern_cstr(cg, op->as.str_val.bytes, op->as.str_val.byte_len);
        const char *s0 = cev_llcg_fresh_tmp(cg);
        const char *s1 = cev_llcg_fresh_tmp(cg);
        cev_ll_insertvalue(&cg->body_buf, s0, "%cev_str", "undef", "ptr", g, 0u);
        cev_buf_printf(&cg->body_buf, "  %s = insertvalue %%cev_str %s, i64 %zu, 1\n",
                       s1, s0, op->as.str_val.byte_len);
        return s1;
    }
    case MIR_OP_CONST_FN: {
        const CevFnDecl *d = op->as.fn_decl;
        if (d == NULL) return "null";
        CevBuf b;
        cev_buf_init(&b, cg->arena);
        if (d->is_extern) {
            cev_buf_putc(&b, '@');
            cev_buf_put_str(&b, d->name);
        } else if (d->lower_as_frame) {
            cev_buf_puts(&b, "@cev_fn_desc_");
            cev_buf_put_str(&b, cev_ll_fn_sym(d));
        } else {
            cev_buf_puts(&b, "@cev_fn_");
            cev_buf_put_str(&b, cev_ll_fn_sym(d));
        }
        return cev_llcg_arena_dup_buf(cg, &b);
    }
    case MIR_OP_GLOBAL_ADDR: {
        const CevGlobalDecl *gd = op->as.global_decl;
        if (gd == NULL) return "null";
        if (cev_type_is_zst(gd->resolved_type)) {
            uint64_t al = cev_ll_type_layout(gd->resolved_type).align;
            if (al == 0u) al = 1u;
            char sbuf[48];
            snprintf(sbuf, sizeof(sbuf), "inttoptr (i64 %" PRIu64 " to ptr)", al);
            return cev_llcg_arena_strdup(cg, sbuf);
        }
        CevBuf b;
        cev_buf_init(&b, cg->arena);
        cev_buf_puts(&b, "@cev_g_");
        cev_buf_put_str(&b, cev_ll_global_sym(gd));
        return cev_llcg_arena_dup_buf(cg, &b);
    }
    case MIR_OP_CONST_UNIT:
        return "zeroinitializer";
    case MIR_OP_TYPE_INFO:
        return cev_llcg_intern_type_node(cg, op->as.type_info_target);
    case MIR_OP_COMPTIME_VAL: {
        if (op->type == NULL || cev_type_is_zst(op->type)) {
            return "zeroinitializer";
        }
        const char *gsym = cev_llcg_emit_comptime_val_global(cg, op->as.comptime_val);
        return cev_llcg_emit_load_val(cg, gsym, op->type);
    }
    }
    return "0";
}

const char *cev_llcg_emit_mir_place_ptr(LlCg *cg, const MirPlace *p) {
    const char *ptr = cev_llcg_slot_ptr(cg, p->base);
    const SemaType *cur_ty = cg->mir_fn->locals[p->base].type;

    for (uint32_t i = 0u; i < p->proj_count; i++) {
        const MirProj *pr = &p->projs[i];
        switch (pr->kind) {
        case MIR_PROJ_DEREF:
            ptr = cev_llcg_emit_load_val(cg, ptr, cur_ty);
            cur_ty = pr->result_type;
            break;
        case MIR_PROJ_FIELD: {
            const char *fp = ptr;
            if (cur_ty->kind == STY_STRUCT) {
                const CevStructDecl *sd = cur_ty->as.strct.decl;
                uint64_t foff = cev_struct_field_offset(sd, pr->as.field_idx);
                if (cev_type_is_zst(pr->result_type) || sd->ll_is_packed_repr) {
                    if (foff > 0u) {
                        fp = cev_llcg_fresh_tmp(cg);
                        cev_ll_gep_byte(&cg->body_buf, fp, ptr, foff);
                    }
                } else {
                    fp = cev_llcg_fresh_tmp(cg);
                    CevStr sn = cev_ll_struct_sym(sd);
                    size_t ll_idx = (size_t)sd->fields[pr->as.field_idx].ll_field_idx;
                    cev_ll_gep_named(&cg->body_buf, fp, "%cev_s_", sn, ptr, ll_idx);
                }
            } else if (cur_ty->kind == STY_TUPLE) {
                if (cev_type_is_zst(pr->result_type)) {
                    uint64_t toff = cev_tuple_elem_offset(cur_ty, (size_t)((unsigned)pr->as.field_idx));
                    if (toff > 0u) {
                        fp = cev_llcg_fresh_tmp(cg);
                        cev_ll_gep_byte(&cg->body_buf, fp, ptr, toff);
                    }
                } else {
                    fp = cev_llcg_emit_tuple_elem_ptr(cg, cur_ty, ptr, (size_t)((unsigned)pr->as.field_idx));
                }
            } else {
                /* STY_STR: field 0 = ptr, field 1 = len */
                fp = cev_llcg_fresh_tmp(cg);
                cev_ll_gep_struct(&cg->body_buf, fp, "%cev_str", ptr, (size_t)((unsigned)pr->as.field_idx));
            }
            ptr = fp;
            cur_ty = pr->result_type;
            break;
        }
        case MIR_PROJ_INDEX: {
            const SemaType *idx_ty = cg->mir_fn->locals[pr->as.index_local].type;
            const char *iv = cev_llcg_emit_load_val(cg, cev_llcg_slot_ptr(cg, pr->as.index_local), idx_ty);
            const char *i64_v = iv;
            bool idx_signed = (idx_ty->kind == STY_INT && idx_ty->as.int_ty.is_signed);
            if (idx_ty->kind == STY_INT) {
                uint8_t bits = idx_ty->as.int_ty.is_size ? 64u : idx_ty->as.int_ty.bits;
                if (bits < 64u) {
                    const char *ext = cev_llcg_fresh_tmp(cg);
                    cev_ll_cast(&cg->body_buf, ext, idx_signed ? "sext" : "zext", cev_llcg_ll_type(cg, idx_ty), iv, "i64");
                    i64_v = ext;
                }
            }
            if (cur_ty->kind == STY_SLICE || cur_ty->kind == STY_STR) {
                const char *fp_ptr = cev_llcg_fresh_tmp(cg);
                const char *base_p = cev_llcg_fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf,
                               "  %s = getelementptr inbounds %%cev_str, ptr %s, i32 0, i32 0\n"
                               "  %s = load ptr, ptr %s\n",
                               fp_ptr, ptr, base_p, fp_ptr);
                if (cg->safety_checks) {
                    const char *fp_len = cev_llcg_fresh_tmp(cg);
                    const char *len_v = cev_llcg_fresh_tmp(cg);
                    const char *oob = cev_llcg_fresh_tmp(cg);
                    cev_buf_printf(&cg->body_buf,
                                   "  %s = getelementptr inbounds %%cev_str, ptr %s, i32 0, i32 1\n"
                                   "  %s = load i64, ptr %s\n"
                                   "  %s = icmp uge i64 %s, %s\n",
                                   fp_len, ptr, len_v, fp_len, oob, i64_v, len_v);
                    const char *bad = oob;
                    if (idx_signed) {
                        const char *neg = cev_llcg_fresh_tmp(cg);
                        const char *comb = cev_llcg_fresh_tmp(cg);
                        cev_buf_printf(&cg->body_buf,
                                       "  %s = icmp slt i64 %s, 0\n"
                                       "  %s = or i1 %s, %s\n",
                                       neg, i64_v, comb, neg, oob);
                        bad = comb;
                    }
                    const char *trap_bb = cev_llcg_fresh_lbl(cg, "oob_trap");
                    const char *ok_bb = cev_llcg_fresh_lbl(cg, "oob_ok");
                    cev_ll_cond_br(&cg->body_buf, bad, trap_bb, ok_bb);
                    cev_llcg_emit_label(cg, trap_bb);
                    cev_llcg_emit_trap_bb(cg, "@.trap.oob");
                    cev_llcg_emit_label(cg, ok_bb);
                }
                if (cev_type_is_zst(pr->result_type)) {
                    ptr = base_p;
                } else {
                    const char *ep = cev_llcg_fresh_tmp(cg);
                    cev_ll_gep_elem(&cg->body_buf, ep, cev_llcg_ll_val_type(cg, pr->result_type), base_p, "i64", i64_v);
                    ptr = ep;
                }
                cur_ty = pr->result_type;
                break;
            }
            if (cur_ty->kind == STY_ARRAY && cg->safety_checks) {
                const char *oob = cev_llcg_fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = icmp uge i64 %s, %llu\n",
                               oob, i64_v, (unsigned long long)cur_ty->as.array.len);
                const char *bad = oob;
                if (idx_signed) {
                    const char *neg = cev_llcg_fresh_tmp(cg);
                    const char *comb = cev_llcg_fresh_tmp(cg);
                    cev_buf_printf(&cg->body_buf,
                                   "  %s = icmp slt i64 %s, 0\n"
                                   "  %s = or i1 %s, %s\n",
                                   neg, i64_v, comb, neg, oob);
                    bad = comb;
                }
                const char *trap_bb = cev_llcg_fresh_lbl(cg, "oob_trap");
                const char *ok_bb = cev_llcg_fresh_lbl(cg, "oob_ok");
                cev_ll_cond_br(&cg->body_buf, bad, trap_bb, ok_bb);
                cev_llcg_emit_label(cg, trap_bb);
                cev_llcg_emit_trap_bb(cg, "@.trap.oob");
                cev_llcg_emit_label(cg, ok_bb);
            }
            if (cev_type_is_zst(pr->result_type)) {
                if (cur_ty->kind == STY_PTR) {
                    ptr = cev_llcg_emit_load_val(cg, ptr, cur_ty);
                }
                cur_ty = pr->result_type;
                break;
            }
            const char *ep = cev_llcg_fresh_tmp(cg);
            if (cur_ty->kind == STY_PTR) {
                const char *base_p = cev_llcg_emit_load_val(cg, ptr, cur_ty);
                cev_ll_gep_elem(&cg->body_buf, ep, cev_llcg_ll_val_type(cg, pr->result_type), base_p, "i64", i64_v);
            } else {
                cev_buf_printf(&cg->body_buf,
                               "  %s = getelementptr inbounds %s, ptr %s, i64 0, i64 %s\n",
                               ep, cev_llcg_ll_type(cg, cur_ty), ptr, i64_v);
            }
            ptr = ep;
            cur_ty = pr->result_type;
            break;
        }
        case MIR_PROJ_ENUM_PAYLOAD: {
            const CevEnumDecl *ed = cur_ty->as.enm.decl;
            ptr = cev_llcg_emit_enum_payload_ptr(cg, ed, ptr);
            cur_ty = pr->result_type;
            break;
        }
        }
    }
    return ptr;
}


static void emit_mir_print(LlCg *cg, const MirOperand *args, uint32_t argc, bool newline) {
    for (uint32_t i = 0u; i < argc; i++) {
        if (i > 0u) {
            cev_buf_puts(&cg->body_buf, "  call void @cev_rt_print_byte(i32 32)\n");
        }
        const SemaType *at = args[i].type;
        const char *av = cev_llcg_emit_mir_operand(cg, &args[i]);
        if (cg->terminated || at == NULL) return;
        if (at->kind == STY_STR) {
            const char *sp = cev_llcg_fresh_tmp(cg);
            const char *sl = cev_llcg_fresh_tmp(cg);
            cev_ll_extractvalue(&cg->body_buf, sp, "%cev_str", av, 0u);
            cev_ll_extractvalue(&cg->body_buf, sl, "%cev_str", av, 1u);
            cev_buf_printf(&cg->body_buf, "  call void @cev_rt_print_str(ptr %s, i64 %s)\n", sp, sl);
        } else if (at->kind == STY_BOOL) {
            const char *bv = cev_llcg_fresh_tmp(cg);
            cev_ll_cast(&cg->body_buf, bv, "zext", "i8", av, "i32");
            cev_buf_printf(&cg->body_buf, "  call void @cev_rt_print_bool(i32 %s)\n", bv);
        } else if (at->kind == STY_INT) {
            uint8_t bits = at->as.int_ty.is_size ? 64u : at->as.int_ty.bits;
            const char *v64 = av;
            if (bits < 64u) {
                const char *ext = cev_llcg_fresh_tmp(cg);
                cev_ll_cast(&cg->body_buf, ext, at->as.int_ty.is_signed ? "sext" : "zext", cev_llcg_ll_type(cg, at), av, "i64");
                v64 = ext;
            }
            if (at->as.int_ty.is_signed) {
                cev_buf_printf(&cg->body_buf, "  call void @cev_rt_print_i64(i64 %s)\n", v64);
            } else {
                cev_buf_printf(&cg->body_buf, "  call void @cev_rt_print_u64(i64 %s)\n", v64);
            }
        } else if (at->kind == STY_FLOAT) {
            const char *dv = av;
            if (at->as.float_ty.bits == 32u) {
                const char *ext = cev_llcg_fresh_tmp(cg);
                cev_ll_cast(&cg->body_buf, ext, "fpext", "float", av, "double");
                dv = ext;
            }
            cev_buf_printf(&cg->body_buf, "  call void @cev_rt_print_f64(double %s)\n", dv);
        } else if (at->kind == STY_PTR ||
                   (at->kind == STY_OPT && at->as.opt.inner != NULL && at->as.opt.inner->kind == STY_PTR)) {
            cev_buf_printf(&cg->body_buf, "  call void @cev_rt_print_ptr(ptr %s)\n", av);
        }
    }
    if (newline) {
        cev_buf_puts(&cg->body_buf, "  call void @cev_rt_print_byte(i32 10)\n");
    }
}



void cev_llcg_emit_mir_inst(LlCg *cg, const MirInst *in) {
    if (cg->terminated) return;
    switch (in->kind) {
    case MIR_INST_ASSIGN: {
        if (in->as.assign.dst.type == NULL || cev_type_is_zst(in->as.assign.dst.type)) {
            if (in->as.assign.dst.proj_count > 0u) {
                (void)cev_llcg_emit_mir_place_ptr(cg, &in->as.assign.dst);
            }
            return;
        }
        if (cev_llcg_is_large_aggregate(in->as.assign.dst.type) &&
            (in->as.assign.src.kind == MIR_OP_LOCAL || in->as.assign.src.kind == MIR_OP_COMPTIME_VAL)) {
            const char *dst_p = cev_llcg_emit_mir_place_ptr(cg, &in->as.assign.dst);
            cev_llcg_emit_copy_operand_to_ptr(cg, dst_p, in->as.assign.dst.type, &in->as.assign.src);
            break;
        }
        const char *val = cev_llcg_emit_mir_operand(cg, &in->as.assign.src);
        const char *dst_p = cev_llcg_emit_mir_place_ptr(cg, &in->as.assign.dst);
        cev_llcg_emit_store_val(cg, dst_p, in->as.assign.dst.type, val);
        break;
    }
    case MIR_INST_MOVE: {
        const SemaType *dst_ty = cg->mir_fn->locals[in->as.move_op.dst].type;
        if (dst_ty == NULL || cev_type_is_zst(dst_ty)) {
            break;
        }
        const SemaType *src_ty = cg->mir_fn->locals[in->as.move_op.src].type;
        const char *src_p = cev_llcg_slot_ptr(cg, in->as.move_op.src);
        const char *dst_p = cev_llcg_slot_ptr(cg, in->as.move_op.dst);
        if (cev_llcg_is_large_aggregate(dst_ty)) {
            cev_llcg_emit_memmove_bytes(cg, dst_p, src_p, cev_ll_type_layout(dst_ty).size);
            break;
        }
        const char *v = cev_llcg_emit_load_val(cg, src_p, src_ty != NULL ? src_ty : dst_ty);
        cev_llcg_emit_store_val(cg, dst_p, dst_ty, v);
        break;
    }
    case MIR_INST_LOAD: {
        const SemaType *dst_ty = cg->mir_fn->locals[in->as.load.dst].type;
        if (dst_ty == NULL || cev_type_is_zst(dst_ty)) {
            if (in->as.load.src.proj_count > 0u) {
                (void)cev_llcg_emit_mir_place_ptr(cg, &in->as.load.src);
            }
            return;
        }
        const char *src_p = cev_llcg_emit_mir_place_ptr(cg, &in->as.load.src);
        const char *dst_p = cev_llcg_slot_ptr(cg, in->as.load.dst);
        if (cev_llcg_is_large_aggregate(dst_ty)) {
            cev_llcg_emit_memmove_bytes(cg, dst_p, src_p, cev_ll_type_layout(dst_ty).size);
            break;
        }
        const char *v = cev_llcg_emit_load_val(cg, src_p, in->as.load.src.type);
        cev_llcg_emit_store_val(cg, dst_p, dst_ty, v);
        break;
    }
    case MIR_INST_ADDR_OF: {
        const SemaType *dst_ty = cg->mir_fn->locals[in->as.addr_of.dst].type;
        const char *p = cev_llcg_emit_mir_place_ptr(cg, &in->as.addr_of.src);
        cev_llcg_emit_store_val(cg, cev_llcg_slot_ptr(cg, in->as.addr_of.dst), dst_ty, p);
        break;
    }
    case MIR_INST_UNARY: {
        const SemaType *dst_ty = cg->mir_fn->locals[in->as.unary.dst].type;
        const char *av = cev_llcg_emit_mir_operand(cg, &in->as.unary.src);
        const char *res = NULL;
        if (in->as.unary.op == MIR_UNOP_NOT) {
            res = cev_llcg_fresh_tmp(cg);
            cev_ll_binop(&cg->body_buf, res, "xor", "i8", av, "1");
        } else if (in->as.unary.op == MIR_UNOP_NEG) {
            if (dst_ty->kind == STY_FLOAT) {
                res = cev_llcg_fresh_tmp(cg);
                cev_ll_fneg(&cg->body_buf, res, cev_llcg_ll_type(cg, dst_ty), av);
            } else if (!cg->safety_checks) {
                res = cev_llcg_fresh_tmp(cg);
                cev_ll_binop(&cg->body_buf, res, "sub nsw", cev_llcg_ll_type(cg, dst_ty), "0", av);
            } else {
                int64_t mn = 0, mx = 0;
                emit_int_minmax(cg, dst_ty, &mn, &mx);
                const char *lty = cev_llcg_ll_type(cg, dst_ty);
                const char *is_min = cev_llcg_fresh_tmp(cg);
                const char *trap_bb = cev_llcg_fresh_lbl(cg, "neg_trap");
                const char *ok_bb = cev_llcg_fresh_lbl(cg, "neg_ok");
                cev_buf_printf(&cg->body_buf, "  %s = icmp eq %s %s, %lld\n",
                               is_min, lty, av, (long long)mn);
                cev_llcg_emit_cond_br(cg, is_min, trap_bb, ok_bb);
                cev_llcg_emit_label(cg, trap_bb);
                cev_llcg_emit_trap_bb(cg, "@.trap.ovf");
                cev_llcg_emit_label(cg, ok_bb);
                res = cev_llcg_fresh_tmp(cg);
                cev_ll_binop(&cg->body_buf, res, "sub", lty, "0", av);
            }
        } else {
            res = cev_llcg_fresh_tmp(cg);
            cev_ll_binop(&cg->body_buf, res, "xor", cev_llcg_ll_type(cg, dst_ty), av, "-1");
        }
        cev_llcg_emit_store_val(cg, cev_llcg_slot_ptr(cg, in->as.unary.dst), dst_ty, res);
        break;
    }
    case MIR_INST_BINARY: {
        const SemaType *dst_ty = cg->mir_fn->locals[in->as.binary.dst].type;
        const SemaType *lt = in->as.binary.lhs.type;
        const char *lv = cev_llcg_emit_mir_operand(cg, &in->as.binary.lhs);
        const char *rv = cev_llcg_emit_mir_operand(cg, &in->as.binary.rhs);
        CevTokenKind op = in->as.binary.op;
        const char *res = NULL;

        if (op == TOK_EQ_EQ || op == TOK_NEQ || op == TOK_LT ||
            op == TOK_LE || op == TOK_GT || op == TOK_GE) {
            const char *cmp = cev_llcg_fresh_tmp(cg);
            const char *z = cev_llcg_fresh_tmp(cg);
            const char *lty = cev_llcg_ll_type(cg, lt);
            if (lt->kind == STY_FLOAT) {
                const char *pred = "oeq";
                if (op == TOK_NEQ) pred = "une";
                else if (op == TOK_LT) pred = "olt";
                else if (op == TOK_LE) pred = "ole";
                else if (op == TOK_GT) pred = "ogt";
                else if (op == TOK_GE) pred = "oge";
                cev_ll_fcmp(&cg->body_buf, cmp, pred, lty, lv, rv);
            } else {
                if ((op == TOK_EQ_EQ || op == TOK_NEQ) &&
                    lt->kind == STY_OPT && lt->as.opt.inner != NULL &&
                    lt->as.opt.inner->kind == STY_ENUM &&
                    !lt->as.opt.inner->as.enm.decl->has_payload) {
                    emit_opt_enum_check_tag_valid(cg, lt->as.opt.inner->as.enm.decl, lv);
                    emit_opt_enum_check_tag_valid(cg, lt->as.opt.inner->as.enm.decl, rv);
                }
                bool is_s = (lt->kind == STY_INT && lt->as.int_ty.is_signed) ||
                            (lt->kind == STY_ENUM && lt->as.enm.decl->resolved_tag_type->as.int_ty.is_signed);
                const char *pred = "eq";
                if (op == TOK_NEQ) pred = "ne";
                else if (op == TOK_LT) pred = is_s ? "slt" : "ult";
                else if (op == TOK_LE) pred = is_s ? "sle" : "ule";
                else if (op == TOK_GT) pred = is_s ? "sgt" : "ugt";
                else if (op == TOK_GE) pred = is_s ? "sge" : "uge";
                cev_ll_icmp(&cg->body_buf, cmp, pred, lty, lv, rv);
            }
            cev_ll_cast(&cg->body_buf, z, "zext", "i1", cmp, "i8");
            res = z;
        } else if (lt->kind == STY_FLOAT) {
            const char *r = cev_llcg_fresh_tmp(cg);
            const char *ins = "fadd";
            if (op == TOK_MINUS) ins = "fsub";
            else if (op == TOK_STAR) ins = "fmul";
            else if (op == TOK_SLASH) ins = "fdiv";
            else if (op == TOK_PERCENT) ins = "frem";
            cev_ll_binop(&cg->body_buf, r, ins, cev_llcg_ll_type(cg, lt), lv, rv);
            res = r;
        } else {
            res = emit_int_binop(cg, op, lt, lv, rv);
        }
        cev_llcg_emit_store_val(cg, cev_llcg_slot_ptr(cg, in->as.binary.dst), dst_ty, res);
        break;
    }
    case MIR_INST_CAST: {
        const char *sv = cev_llcg_emit_mir_operand(cg, &in->as.cast.src);
        const char *cv = emit_cast_val(cg, in->as.cast.from_type, in->as.cast.to_type, sv);
        cev_llcg_emit_store_val(cg, cev_llcg_slot_ptr(cg, in->as.cast.dst), in->as.cast.to_type, cv);
        break;
    }
    case MIR_INST_STRUCT_INIT: {
        const CevStructDecl *sd = in->as.struct_init.decl;
        const SemaType *dst_ty = cg->mir_fn->locals[in->as.struct_init.dst].type;
        if (dst_ty == NULL || cev_type_is_zst(dst_ty)) break;
        const char *sp = cev_llcg_slot_ptr(cg, in->as.struct_init.dst);
        cev_llcg_emit_memset_zero(cg, sp, cev_ll_type_layout(dst_ty).size);
        for (uint32_t i = 0u; i < in->as.struct_init.field_count; i++) {
            const SemaType *ft = sd->fields[i].resolved_type;
            if (cev_type_is_zst(ft)) continue;
            const char *fp = cev_llcg_fresh_tmp(cg);
            CevStr sn = cev_ll_struct_sym(sd);
            size_t ll_idx = (size_t)sd->fields[i].ll_field_idx;
            cev_ll_gep_named(&cg->body_buf, fp, "%cev_s_", sn, sp, ll_idx);
            cev_llcg_emit_copy_operand_to_ptr(cg, fp, ft, &in->as.struct_init.fields[i]);
        }
        break;
    }
    case MIR_INST_ARRAY_INIT: {
        const SemaType *dst_ty = cg->mir_fn->locals[in->as.array_init.dst].type;
        if (dst_ty != NULL && dst_ty->kind != STY_SLICE && cev_type_is_zst(dst_ty)) break;
        const char *ap = cev_llcg_slot_ptr(cg, in->as.array_init.dst);
        if (dst_ty->kind == STY_SLICE) {
            uint64_t ealign = cev_ll_type_layout(dst_ty->as.slice.elem).align;
            if (ealign == 0u) ealign = 1u;
            const char *p0 = cev_llcg_fresh_tmp(cg);
            const char *p1 = cev_llcg_fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %%cev_str, ptr %s, i32 0, i32 0\n"
                           "  store ptr inttoptr (i64 %llu to ptr), ptr %s\n"
                           "  %s = getelementptr inbounds %%cev_str, ptr %s, i32 0, i32 1\n"
                           "  store i64 0, ptr %s\n",
                           p0, ap, (unsigned long long)ealign, p0, p1, ap, p1);
            break;
        }
        const char *alty = cev_llcg_ll_type(cg, dst_ty);
        for (uint32_t i = 0u; i < in->as.array_init.elem_count; i++) {
            const char *ep = cev_llcg_fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %s, ptr %s, i64 0, i64 %u\n",
                           ep, alty, ap, (unsigned)i);
            cev_llcg_emit_copy_operand_to_ptr(cg, ep, dst_ty->as.array.elem, &in->as.array_init.elems[i]);
        }
        break;
    }
    case MIR_INST_TUPLE_INIT: {
        const SemaType *dst_ty = cg->mir_fn->locals[in->as.array_init.dst].type;
        if (dst_ty == NULL || cev_type_is_zst(dst_ty)) break;
        const char *tp = cev_llcg_slot_ptr(cg, in->as.array_init.dst);
        cev_llcg_emit_memset_zero(cg, tp, cev_ll_type_layout(dst_ty).size);
        for (uint32_t i = 0u; i < in->as.array_init.elem_count; i++) {
            const SemaType *et = dst_ty->as.tuple.elems[i];
            if (cev_type_is_zst(et)) continue;
            const char *ep = cev_llcg_emit_tuple_elem_ptr(cg, dst_ty, tp, (size_t)i);
            cev_llcg_emit_copy_operand_to_ptr(cg, ep, et, &in->as.array_init.elems[i]);
        }
        break;
    }
    case MIR_INST_SLICE: {
        const char *bv = cev_llcg_emit_mir_operand(cg, &in->as.slice.base);
        const char *base_p = bv;
        const char *base_len = NULL;
        bool has_base_len = false;
        if (in->as.slice.base_kind == 0u) {
            char lbuf[32];
            snprintf(lbuf, sizeof(lbuf), "%llu", (unsigned long long)in->as.slice.arr_len);
            CevBuf b; cev_buf_init(&b, cg->arena); cev_buf_puts(&b, lbuf);
            base_len = cev_llcg_arena_dup_buf(cg, &b);
            has_base_len = true;
        } else if (in->as.slice.base_kind == 1u) {
            const char *bp = cev_llcg_fresh_tmp(cg);
            const char *bl = cev_llcg_fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = extractvalue %%cev_str %s, 0\n"
                           "  %s = extractvalue %%cev_str %s, 1\n",
                           bp, bv, bl, bv);
            base_p = bp;
            base_len = bl;
            has_base_len = true;
        }
        const char *lo64 = "0";
        bool lo_signed = false;
        if (in->as.slice.has_lo) {
            const char *lv = cev_llcg_emit_mir_operand(cg, &in->as.slice.lo);
            lo64 = lv;
            const SemaType *lt = in->as.slice.lo_type;
            if (lt != NULL && lt->kind == STY_INT) {
                lo_signed = lt->as.int_ty.is_signed;
                uint8_t bits = lt->as.int_ty.is_size ? 64u : lt->as.int_ty.bits;
                if (bits < 64u) {
                    const char *ext = cev_llcg_fresh_tmp(cg);
                    cev_ll_cast(&cg->body_buf, ext, lo_signed ? "sext" : "zext", cev_llcg_ll_type(cg, lt), lv, "i64");
                    lo64 = ext;
                }
            }
        }
        const char *hi64 = base_len;
        bool hi_signed = false;
        if (in->as.slice.has_hi) {
            const char *hv = cev_llcg_emit_mir_operand(cg, &in->as.slice.hi);
            hi64 = hv;
            const SemaType *ht = in->as.slice.hi_type;
            if (ht != NULL && ht->kind == STY_INT) {
                hi_signed = ht->as.int_ty.is_signed;
                uint8_t bits = ht->as.int_ty.is_size ? 64u : ht->as.int_ty.bits;
                if (bits < 64u) {
                    const char *ext = cev_llcg_fresh_tmp(cg);
                    cev_ll_cast(&cg->body_buf, ext, hi_signed ? "sext" : "zext", cev_llcg_ll_type(cg, ht), hv, "i64");
                    hi64 = ext;
                }
            }
        }
        if (cg->safety_checks) {
            const char *bad = cev_llcg_fresh_tmp(cg);
            cev_ll_icmp(&cg->body_buf, bad, "ugt", "i64", lo64, hi64);
            if (lo_signed) {
                const char *neg = cev_llcg_fresh_tmp(cg);
                const char *c = cev_llcg_fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = icmp slt i64 %s, 0\n  %s = or i1 %s, %s\n",
                               neg, lo64, c, bad, neg);
                bad = c;
            }
            if (hi_signed) {
                const char *neg = cev_llcg_fresh_tmp(cg);
                const char *c = cev_llcg_fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = icmp slt i64 %s, 0\n  %s = or i1 %s, %s\n",
                               neg, hi64, c, bad, neg);
                bad = c;
            }
            if (has_base_len && in->as.slice.has_hi) {
                const char *ov = cev_llcg_fresh_tmp(cg);
                const char *c = cev_llcg_fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = icmp ugt i64 %s, %s\n  %s = or i1 %s, %s\n",
                               ov, hi64, base_len, c, bad, ov);
                bad = c;
            }
            const char *trap_bb = cev_llcg_fresh_lbl(cg, "slice_trap");
            const char *ok_bb = cev_llcg_fresh_lbl(cg, "slice_ok");
            cev_ll_cond_br(&cg->body_buf, bad, trap_bb, ok_bb);
            cev_llcg_emit_label(cg, trap_bb);
            cev_llcg_emit_trap_bb(cg, "@.trap.oob");
            cev_llcg_emit_label(cg, ok_bb);
        }
        /* IMPORTANT: never emit 'inbounds' on sub-slice GEP so empty-slice sentinel
         * pointers (inttoptr(align_of(T))) sliced with [0..0] cannot become poison. */
        const char *elem_ll = (in->as.slice.elem_type != NULL) ? cev_llcg_ll_val_type(cg, in->as.slice.elem_type) : "i8";
        const char *new_p = cev_llcg_fresh_tmp(cg);
        const char *new_len = cev_llcg_fresh_tmp(cg);
        const char *dp = cev_llcg_slot_ptr(cg, in->as.slice.dst);
        const char *d0 = cev_llcg_fresh_tmp(cg);
        const char *d1 = cev_llcg_fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf,
                       "  %s = getelementptr %s, ptr %s, i64 %s\n"
                       "  %s = sub i64 %s, %s\n"
                       "  %s = getelementptr inbounds %%cev_str, ptr %s, i32 0, i32 0\n"
                       "  store ptr %s, ptr %s\n"
                       "  %s = getelementptr inbounds %%cev_str, ptr %s, i32 0, i32 1\n"
                       "  store i64 %s, ptr %s\n",
                       new_p, elem_ll, base_p, lo64,
                       new_len, hi64, lo64,
                       d0, dp, new_p, d0,
                       d1, dp, new_len, d1);
        break;
    }
    case MIR_INST_ENUM_INIT: {
        const CevEnumDecl *ed = in->as.enum_init.decl;
        const SemaType *dst_ty = cg->mir_fn->locals[in->as.enum_init.dst].type;
        const char *ep = cev_llcg_slot_ptr(cg, in->as.enum_init.dst);
        if (!ed->has_payload) {
            const char *tv = cev_ll_format_enum_tag_imm(cg->arena, cg->diags, ed, in->as.enum_init.variant_idx);
            cev_llcg_emit_store_val(cg, ep, dst_ty, tv);
            break;
        }
        cev_llcg_emit_memset_zero(cg, ep, cev_ll_type_layout(dst_ty).size);
        CevStr en = cev_ll_enum_sym(ed);
        const char *tp = cev_llcg_fresh_tmp(cg);
        cev_ll_gep_named(&cg->body_buf, tp, "%cev_e_", en, ep, 0u);
        cev_ll_store(&cg->body_buf, cev_llcg_ll_type(cg, ed->resolved_tag_type), cev_ll_format_enum_tag_imm(cg->arena, cg->diags, ed, in->as.enum_init.variant_idx), tp, 1u);
        if (in->as.enum_init.has_payload) {
            const CevEnumVariant *v = &ed->variants[in->as.enum_init.variant_idx];
            if (!cev_type_is_zst(v->resolved_payload)) {
                const char *pp = cev_llcg_emit_enum_payload_ptr(cg, ed, ep);
                cev_llcg_emit_copy_operand_to_ptr(cg, pp, v->resolved_payload, &in->as.enum_init.payload);
            }
        }
        break;
    }
    case MIR_INST_ENUM_TAG: {
        const CevEnumDecl *ed = in->as.enum_tag.decl;
        const SemaType *dst_ty = cg->mir_fn->locals[in->as.enum_tag.dst].type;
        if (!ed->has_payload) {
            const char *v = cev_llcg_emit_mir_operand(cg, &in->as.enum_tag.src);
            cev_llcg_emit_store_val(cg, cev_llcg_slot_ptr(cg, in->as.enum_tag.dst), dst_ty, v);
        } else if (in->as.enum_tag.src.kind == MIR_OP_LOCAL) {
            const char *ep = cev_llcg_slot_ptr(cg, in->as.enum_tag.src.as.local);
            const char *tp = cev_llcg_fresh_tmp(cg);
            CevStr en = cev_ll_enum_sym(ed);
            cev_ll_gep_named(&cg->body_buf, tp, "%cev_e_", en, ep, 0u);
            const char *tv = cev_llcg_emit_load_val(cg, tp, ed->resolved_tag_type);
            cev_llcg_emit_store_val(cg, cev_llcg_slot_ptr(cg, in->as.enum_tag.dst), dst_ty, tv);
        } else {
            CevStr en = cev_ll_enum_sym(ed);
            const char *ev = cev_llcg_emit_mir_operand(cg, &in->as.enum_tag.src);
            const char *tv = cev_llcg_fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = extractvalue %%cev_e_%.*s %s, 0\n",
                           tv, (int)en.len, en.ptr, ev);
            cev_llcg_emit_store_val(cg, cev_llcg_slot_ptr(cg, in->as.enum_tag.dst), dst_ty, tv);
        }
        break;
    }
    case MIR_INST_RESULT_CONV: {
        const SemaType *src_ty = in->as.result_conv.src_type;
        const SemaType *dst_ty = in->as.result_conv.dst_type;
        const CevEnumDecl *src_ed = src_ty->as.enm.decl;
        const CevEnumDecl *dst_ed = dst_ty->as.enm.decl;
        const char *src_ptr = cev_llcg_slot_ptr(cg, in->as.result_conv.src.as.local);
        const char *dst_ptr = cev_llcg_slot_ptr(cg, in->as.result_conv.dst);

        /* Step 1: Load src_tag */
        const char *src_tag = NULL;
        if (!src_ed->has_payload) {
            src_tag = cev_llcg_emit_load_val(cg, src_ptr, src_ed->resolved_tag_type);
        } else {
            CevStr sen = cev_ll_enum_sym(src_ed);
            const char *stp = cev_llcg_fresh_tmp(cg);
            cev_ll_gep_named(&cg->body_buf, stp, "%cev_e_", sen, src_ptr, 0u);
            src_tag = cev_llcg_emit_load_val(cg, stp, src_ed->resolved_tag_type);
        }

        /* Step 2: Map src_tag -> dst_tag */
        const char *dst_tag = NULL;
        if (src_ed->is_result && dst_ed->is_result) {
            dst_tag = src_tag;
        } else if (!src_ed->is_result && dst_ed->is_result) {
            /* Lift E -> T ! E */
            if (cev_llcg_enum_has_sequential_zero_tags(src_ed)) {
                unsigned sbits = src_ed->resolved_tag_type->as.int_ty.bits;
                const char *wtag = src_tag;
                if (sbits < 32u) {
                    wtag = cev_llcg_fresh_tmp(cg);
                    cev_ll_cast(&cg->body_buf, wtag, "zext", cev_llcg_ll_type(cg, src_ed->resolved_tag_type), src_tag, "i32");
                } else if (sbits > 32u) {
                    wtag = cev_llcg_fresh_tmp(cg);
                    cev_ll_cast(&cg->body_buf, wtag, "trunc", cev_llcg_ll_type(cg, src_ed->resolved_tag_type), src_tag, "i32");
                }
                dst_tag = cev_llcg_fresh_tmp(cg);
                cev_ll_binop(&cg->body_buf, dst_tag, "add", "i32", wtag, "1");
            } else {
                const char *cur_v = "1";
                const char *st_ll = cev_llcg_ll_type(cg, src_ed->resolved_tag_type);
                for (size_t k = 0u; k < src_ed->variant_count; k++) {
                    const char *cmp = cev_llcg_fresh_tmp(cg);
                    const char *sel = cev_llcg_fresh_tmp(cg);
                    cev_ll_icmp(&cg->body_buf, cmp, "eq", st_ll, src_tag, cev_ll_format_enum_tag_imm(cg->arena, cg->diags, src_ed, k));
                    cev_buf_printf(&cg->body_buf, "  %s = select i1 %s, i32 %zu, i32 %s\n",
                                   sel, cmp, k + 1u, cur_v);
                    cur_v = sel;
                }
                dst_tag = cur_v;
            }
        } else {
            /* Unlift T ! E -> E */
            const char *dt_ll = cev_llcg_ll_type(cg, dst_ed->resolved_tag_type);
            if (cev_llcg_enum_has_sequential_zero_tags(dst_ed)) {
                const char *subv = cev_llcg_fresh_tmp(cg);
                cev_ll_binop(&cg->body_buf, subv, "sub", "i32", src_tag, "1");
                unsigned dbits = dst_ed->resolved_tag_type->as.int_ty.bits;
                if (dbits < 32u) {
                    dst_tag = cev_llcg_fresh_tmp(cg);
                    cev_ll_cast(&cg->body_buf, dst_tag, "trunc", "i32", subv, dt_ll);
                } else if (dbits > 32u) {
                    dst_tag = cev_llcg_fresh_tmp(cg);
                    cev_ll_cast(&cg->body_buf, dst_tag, "zext", "i32", subv, dt_ll);
                } else {
                    dst_tag = subv;
                }
            } else {
                const char *cur_v = cev_ll_format_enum_tag_imm(cg->arena, cg->diags, dst_ed, 0u);
                for (size_t k = 0u; k < dst_ed->variant_count; k++) {
                    const char *cmp = cev_llcg_fresh_tmp(cg);
                    const char *sel = cev_llcg_fresh_tmp(cg);
                    cev_buf_printf(&cg->body_buf, "  %s = icmp eq i32 %s, %zu\n", cmp, src_tag, k + 1u);
                    cev_ll_select(&cg->body_buf, sel, cmp, dt_ll, cev_ll_format_enum_tag_imm(cg->arena, cg->diags, dst_ed, k), cur_v);
                    cur_v = sel;
                }
                dst_tag = cur_v;
            }
        }

        /* Step 3: Write dst_tag + error payload bytes */
        if (!dst_ed->has_payload) {
            cev_llcg_emit_store_val(cg, dst_ptr, dst_ed->resolved_tag_type, dst_tag);
        } else {
            cev_llcg_emit_memset_zero(cg, dst_ptr, cev_ll_type_layout(dst_ty).size);
            CevStr den = cev_ll_enum_sym(dst_ed);
            const char *dtp = cev_llcg_fresh_tmp(cg);
            cev_ll_gep_named(&cg->body_buf, dtp, "%cev_e_", den, dst_ptr, 0u);
            cev_ll_store(&cg->body_buf, cev_llcg_ll_type(cg, dst_ed->resolved_tag_type), dst_tag, dtp, 1u);
            const CevEnumDecl *err_ed = !src_ed->is_result
                                            ? src_ed
                                            : (!dst_ed->is_result ? dst_ed : src_ed->result_err_type->as.enm.decl);
            uint64_t copy_sz = cev_llcg_enum_payload_size_bytes(err_ed);
            if (copy_sz > 0u && src_ed->has_payload) {
                const char *spp = cev_llcg_emit_enum_payload_ptr(cg, src_ed, src_ptr);
                const char *dpp = cev_llcg_emit_enum_payload_ptr(cg, dst_ed, dst_ptr);
                cev_buf_printf(&cg->body_buf,
                               "  call void @llvm.memcpy.p0.p0.i64(ptr align 1 %s, ptr align 1 %s, i64 %llu, i1 false)\n",
                               dpp, spp, (unsigned long long)copy_sz);
            }
        }
        break;
    }
    case MIR_INST_OPT_IS_NULL: {
        const char *sv = cev_llcg_emit_mir_operand(cg, &in->as.opt_op.src);
        const char *is_n = emit_opt_is_null_i1(cg, in->as.opt_op.opt_type, sv);
        const char *z = cev_llcg_fresh_tmp(cg);
        cev_ll_cast(&cg->body_buf, z, "zext", "i1", is_n, "i8");
        cev_llcg_emit_store_val(cg, cev_llcg_slot_ptr(cg, in->as.opt_op.dst),
                                cg->mir_fn->locals[in->as.opt_op.dst].type, z);
        break;
    }
    case MIR_INST_OPT_UNWRAP: {
        const char *sv = cev_llcg_emit_mir_operand(cg, &in->as.opt_op.src);
        const SemaType *opt_ty = in->as.opt_op.opt_type;
        if (cg->safety_checks) {
            const char *is_n = emit_opt_is_null_i1(cg, opt_ty, sv);
            const char *trap_bb = cev_llcg_fresh_lbl(cg, "opt_unwrap_trap");
            const char *ok_bb = cev_llcg_fresh_lbl(cg, "opt_unwrap_ok");
            cev_llcg_emit_cond_br(cg, is_n, trap_bb, ok_bb);
            cev_llcg_emit_label(cg, trap_bb);
            cev_llcg_emit_trap_bb(cg, "@.trap.null_unwrap");
            cev_llcg_emit_label(cg, ok_bb);
        }
        cev_llcg_emit_store_val(cg, cev_llcg_slot_ptr(cg, in->as.opt_op.dst),
                                cg->mir_fn->locals[in->as.opt_op.dst].type, sv);
        break;
    }
    case MIR_INST_CALL_SYNC: {
        const SemaType *ft = in->as.call_sync.fn_type;
        bool is_extern = in->as.call_sync.is_extern;
        bool is_direct = in->as.call_sync.is_direct;
        const char *fn_ref = NULL;
        if (is_direct) {
            const CevFnDecl *decl = in->as.call_sync.callee.as.fn_decl;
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
        } else {
            fn_ref = cev_llcg_emit_mir_operand(cg, &in->as.call_sync.callee);
        }

        uint32_t argc = in->as.call_sync.arg_count;
        const char **final_args = NULL;
        if (argc > 0u) {
            final_args = cev_arena_alloc(cg->arena, (size_t)argc * sizeof(const char *), sizeof(void *));
            if (final_args == NULL) { cg->diags->oom = true; return; }
            for (uint32_t i = 0u; i < argc; i++) {
                final_args[i] = cev_llcg_emit_mir_operand(cg, &in->as.call_sync.args[i]);
            }
        }

        bool has_ret = (ft->as.fn.ret_type != NULL && !cev_type_is_zst(ft->as.fn.ret_type));
        const char *rty = has_ret ? cev_llcg_ll_type(cg, ft->as.fn.ret_type) : "void";
        const char *res = NULL;
        if (is_extern) {
            if (ft->as.fn.is_c_variadic) {
                if (!has_ret) {
                    cev_buf_puts(&cg->body_buf, "  call void (");
                } else {
                    res = cev_llcg_fresh_tmp(cg);
                    cev_buf_printf(&cg->body_buf, "  %s = call %s (", res, rty);
                }
                for (size_t j = 0u; j < ft->as.fn.param_count; j++) {
                    if (j > 0u) cev_buf_puts(&cg->body_buf, ", ");
                    cev_ll_emit_type_to(&cg->body_buf, ft->as.fn.param_types[j]);
                }
                if (ft->as.fn.param_count > 0u) cev_buf_puts(&cg->body_buf, ", ");
                cev_buf_printf(&cg->body_buf, "...) %s(", fn_ref);
                for (uint32_t i = 0u; i < argc; i++) {
                    if (i > 0u) cev_buf_puts(&cg->body_buf, ", ");
                    const SemaType *aty = ((size_t)i < ft->as.fn.param_count)
                                              ? ft->as.fn.param_types[i]
                                              : in->as.call_sync.args[i].type;
                    cev_buf_printf(&cg->body_buf, "%s %s",
                                   cev_llcg_ll_type(cg, aty), final_args[i]);
                }
                cev_buf_puts(&cg->body_buf, ")\n");
            } else {
                if (!has_ret) {
                    cev_buf_printf(&cg->body_buf, "  call void %s(", fn_ref);
                } else {
                    res = cev_llcg_fresh_tmp(cg);
                    cev_buf_printf(&cg->body_buf, "  %s = call %s %s(", res, rty, fn_ref);
                }
                for (uint32_t i = 0u; i < argc; i++) {
                    if (i > 0u) cev_buf_puts(&cg->body_buf, ", ");
                    cev_buf_printf(&cg->body_buf, "%s %s",
                                   cev_llcg_ll_type(cg, ft->as.fn.param_types[i]), final_args[i]);
                }
                cev_buf_puts(&cg->body_buf, ")\n");
            }
        } else {
            const char *w_arg = cg->in_extern_ccc_fn ? "null" : "%w";
            if (!has_ret) {
                cev_buf_printf(&cg->body_buf, "  call preserve_nonecc void %s(ptr %s", fn_ref, w_arg);
            } else {
                res = cev_llcg_fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = call preserve_nonecc %s %s(ptr %s",
                               res, rty, fn_ref, w_arg);
            }
            for (uint32_t i = 0u; i < argc; i++) {
                if (cev_type_is_zst(ft->as.fn.param_types[i])) continue;
                cev_buf_printf(&cg->body_buf, ", %s %s",
                               cev_llcg_ll_type(cg, ft->as.fn.param_types[i]), final_args[i]);
            }
            cev_buf_puts(&cg->body_buf, ")\n");
        }

        if (has_ret && in->as.call_sync.dst != MIR_LOCAL_NONE) {
            cev_llcg_emit_store_val(cg, cev_llcg_slot_ptr(cg, in->as.call_sync.dst), ft->as.fn.ret_type, res);
        }
        break;
    }
    case MIR_INST_SPAWN: {
        const SemaType *ft = in->as.spawn.fn_type;
        if (ft != NULL && ft->kind == STY_REENTRANT) {
            const char *w_ptr = "%w";
            if (cg->cur_fn != NULL && cg->cur_fn->is_sync) {
                w_ptr = cev_llcg_fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = call ptr @cev_os_current_worker()\n", w_ptr);
            }
            const MirOperand *arg_op = (in->as.spawn.arg_count > 0u) ? &in->as.spawn.args[0] : NULL;
            cev_llcg_emit_reentrant_send(cg, w_ptr, "null", &in->as.spawn.callee, ft,
                                         arg_op, 0u, "null", false, 0u, 0u);
            break;
        }
        bool is_direct = in->as.spawn.is_direct;
        bool is_ext_await = (ft->as.fn.is_extern && !ft->as.fn.is_sync);
        uint32_t argc = in->as.spawn.arg_count;
        bool uses_sret = false;
        uint64_t abytes = 0u;
        const char *args_ll = NULL;
        const char *indirect_ext_fn = NULL;

        const char *w_ptr = "%w";
        if (cg->cur_fn != NULL && cg->cur_fn->is_sync) {
            w_ptr = cev_llcg_fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = call ptr @cev_os_current_worker()\n", w_ptr);
        }

        const char *tg_val = cev_llcg_fresh_tmp(cg);
        const char *fsz;
        if (is_ext_await) {
            char step_sym[64];
            const CevFnDecl *decl = is_direct ? in->as.spawn.callee.as.fn_decl : NULL;
            if (!is_direct) {
                indirect_ext_fn = cev_llcg_emit_mir_operand(cg, &in->as.spawn.callee);
            }
            cev_llcg_emit_extern_await_step_wrapper(cg, ft, decl, step_sym, sizeof(step_sym),
                                           &args_ll, &abytes, &uses_sret);
            cev_ll_cast(&cg->body_buf, tg_val, "ptrtoint", "ptr", step_sym, "i64");
            fsz = "96";
        } else {
            abytes = cev_llcg_fn_args_layout_size(ft, &uses_sret);
            args_ll = cev_llcg_build_args_ll_type(cg, ft);
            if (is_direct) {
                const CevFnDecl *decl = in->as.spawn.callee.as.fn_decl;
                CevStr fs = cev_ll_fn_sym(decl);
                cev_buf_printf(&cg->body_buf, "  %s = ptrtoint ptr @cev_fn_%.*s_step to i64\n",
                               tg_val, (int)fs.len, fs.ptr);
                fsz = cev_llcg_fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf,
                               "  %s = ptrtoint ptr getelementptr (%%Frame_%.*s, ptr null, i32 1) to i64\n",
                               fsz, (int)fs.len, fs.ptr);
            } else {
                const char *cv = cev_llcg_emit_mir_operand(cg, &in->as.spawn.callee);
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

        if (abytes <= 32u) {
            const char *sqe_p = cev_llcg_fresh_tmp(cg);
            cev_ll_gep_struct(&cg->body_buf, sqe_p, "%CevWorker", w_ptr, CEV_WORKER_IDX_SCRATCH_SQE);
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
                cev_ll_store(&cg->body_buf, "ptr", "null", fp, 1u);
            }
            for (uint32_t i = 0u; i < argc; i++) {
                const char *av = cev_llcg_emit_mir_operand(cg, &in->as.spawn.args[i]);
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
            cev_ll_store(&cg->body_buf, "i16", "16", fl_p, 2u);
            cev_ll_gep_struct(&cg->body_buf, sl_p, "%CevSqe", sqe_p, CEV_SQE_IDX_SLOT);
            cev_ll_store(&cg->body_buf, "i16", "0", sl_p, 4u);
            cev_ll_gep_struct(&cg->body_buf, kd_p, "%CevSqe", sqe_p, CEV_SQE_IDX_KIND);
            cev_ll_store(&cg->body_buf, "i16", "0", kd_p, 2u);
            cev_ll_gep_struct(&cg->body_buf, tg_p, "%CevSqe", sqe_p, CEV_SQE_IDX_TARGET);
            cev_ll_store(&cg->body_buf, "i64", tg_val, tg_p, 8u);
            cev_ll_gep_struct(&cg->body_buf, ud_p, "%CevSqe", sqe_p, CEV_SQE_IDX_USER_DATA);
            cev_ll_store(&cg->body_buf, "i64", "0", ud_p, 8u);
            cev_ll_gep_struct(&cg->body_buf, ax_p, "%CevSqe", sqe_p, CEV_SQE_IDX_AUX);
            cev_ll_store(&cg->body_buf, "i64", fsz, ax_p, 8u);
            cev_buf_printf(&cg->body_buf,
                           "  call preserve_nonecc void @cev_sq_submit_new(ptr %s, ptr %s)\n", w_ptr, sqe_p);
        } else {
            const char *total = cev_llcg_fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = add i64 %s, %llu\n",
                           total, fsz, (unsigned long long)abytes);
            const char *child = cev_llcg_fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = call preserve_nonecc ptr @cev_frame_alloc(ptr %s, i64 %s)\n",
                           child, w_ptr, total);
            const char *fn_ptr = cev_llcg_fresh_tmp(cg);
            const char *fn_p = cev_llcg_fresh_tmp(cg);
            const char *par_p = cev_llcg_fresh_tmp(cg);
            const char *fl_p = cev_llcg_fresh_tmp(cg);
            cev_ll_cast(&cg->body_buf, fn_ptr, "inttoptr", "i64", tg_val, "ptr");
            cev_ll_gep_struct(&cg->body_buf, fn_p, "%CevFrameHdr", child, CEV_FRAME_HDR_IDX_STEP_FN);
            cev_ll_store(&cg->body_buf, "ptr", fn_ptr, fn_p, 8u);
            cev_ll_gep_struct(&cg->body_buf, par_p, "%CevFrameHdr", child, CEV_FRAME_HDR_IDX_PARENT);
            cev_ll_store(&cg->body_buf, "ptr", "null", par_p, 8u);
            cev_ll_gep_struct(&cg->body_buf, fl_p, "%CevFrameHdr", child, CEV_FRAME_HDR_IDX_FLAGS);
            cev_ll_store(&cg->body_buf, "i8", "2", fl_p, 1u);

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
                cev_ll_store(&cg->body_buf, "ptr", "null", fp, 1u);
            }
            for (uint32_t i = 0u; i < argc; i++) {
                const char *fp = cev_llcg_fresh_tmp(cg);
                cev_ll_gep_struct(&cg->body_buf, fp, args_ll, pack_dst, (size_t)(field_idx++));
                cev_llcg_emit_copy_operand_to_ptr(cg, fp, ft->as.fn.param_types[i], &in->as.spawn.args[i]);
            }

            const char *args_slot = cev_llcg_fresh_tmp(cg);
            const char *pack_i = cev_llcg_fresh_tmp(cg);
            cev_ll_gep_byte(&cg->body_buf, args_slot, child, 64u);
            cev_ll_cast(&cg->body_buf, pack_i, "ptrtoint", "ptr", pack_dst, "i64");
            cev_ll_store(&cg->body_buf, "i64", pack_i, args_slot, 8u);
            cev_buf_printf(&cg->body_buf,
                           "  call preserve_nonecc void @cev_spawn_frame(ptr %s, ptr %s)\n", w_ptr, child);
        }
        break;
    }
    case MIR_INST_BUILTIN: {
        switch (in->as.builtin.kind) {
        case MIR_BUILTIN_PRINT:
            emit_mir_print(cg, in->as.builtin.args, in->as.builtin.arg_count, false);
            break;
        case MIR_BUILTIN_PRINTLN:
            emit_mir_print(cg, in->as.builtin.args, in->as.builtin.arg_count, true);
            break;
        case MIR_BUILTIN_MODE_REQUIRE: {
            if (!cg->safety_checks) break;
            const char *w_null = cev_llcg_fresh_tmp(cg);
            const char *chk_bb = cev_llcg_fresh_lbl(cg, "mode_chk");
            const char *trap_bb = cev_llcg_fresh_lbl(cg, "mode_trap");
            const char *ok_bb = cev_llcg_fresh_lbl(cg, "mode_ok");
            cev_buf_printf(&cg->body_buf, "  %s = icmp eq ptr %%w, null\n", w_null);
            cev_llcg_emit_cond_br(cg, w_null, trap_bb, chk_bb);
            cev_llcg_emit_label(cg, chk_bb);
            const char *ded_p = cev_llcg_fresh_tmp(cg);
            const char *ded_v = cev_llcg_fresh_tmp(cg);
            const char *is_ded = cev_llcg_fresh_tmp(cg);
            cev_ll_gep_struct(&cg->body_buf, ded_p, "%CevWorker", "%w", CEV_WORKER_IDX_IS_DEDICATED);
            cev_ll_load(&cg->body_buf, ded_v, "i32", ded_p, 4u);
            cev_ll_icmp(&cg->body_buf, is_ded, "ne", "i32", ded_v, "0");
            cev_llcg_emit_cond_br(cg, is_ded, ok_bb, trap_bb);
            cev_llcg_emit_label(cg, trap_bb);
            cev_llcg_emit_trap_bb(cg, "@.trap.mode_offload");
            cev_llcg_emit_label(cg, ok_bb);
            break;
        }
        case MIR_BUILTIN_SIZEOF:
        case MIR_BUILTIN_ALIGNOF: {
            const SemaType *dst_ty = cg->mir_fn->locals[in->as.builtin.dst].type;
            CevLlLayout lo = cev_ll_type_layout(in->as.builtin.target_type);
            uint64_t val = (in->as.builtin.kind == MIR_BUILTIN_ALIGNOF) ? lo.align : lo.size;
            char buf[32];
            snprintf(buf, sizeof(buf), "%llu", (unsigned long long)val);
            cev_llcg_emit_store_val(cg, cev_llcg_slot_ptr(cg, in->as.builtin.dst), dst_ty, buf);
            break;
        }
        case MIR_BUILTIN_READ_CYCLE_COUNTER: {
            const SemaType *dst_ty = cg->mir_fn->locals[in->as.builtin.dst].type;
            const char *r = cev_llcg_fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = call i64 @llvm.readcyclecounter()\n", r);
            cev_llcg_emit_store_val(cg, cev_llcg_slot_ptr(cg, in->as.builtin.dst), dst_ty, r);
            break;
        }
        case MIR_BUILTIN_ATOMIC_LOAD: {
            const SemaType *elem_ty = in->as.builtin.target_type;
            const SemaType *dst_ty = cg->mir_fn->locals[in->as.builtin.dst].type;
            const char *lty = cev_llcg_ll_type(cg, elem_ty);
            uint64_t al = cev_ll_type_layout(elem_ty).align;
            const char *p = cev_llcg_emit_mir_operand(cg, &in->as.builtin.args[0]);
            const char *r = cev_llcg_fresh_tmp(cg);
            cev_ll_load_atomic(&cg->body_buf, r, lty, p, "acquire", al);
            cev_llcg_emit_store_val(cg, cev_llcg_slot_ptr(cg, in->as.builtin.dst), dst_ty, r);
            break;
        }
        case MIR_BUILTIN_ATOMIC_STORE: {
            const SemaType *elem_ty = in->as.builtin.target_type;
            const char *lty = cev_llcg_ll_type(cg, elem_ty);
            uint64_t al = cev_ll_type_layout(elem_ty).align;
            const char *p = cev_llcg_emit_mir_operand(cg, &in->as.builtin.args[0]);
            const char *v = cev_llcg_emit_mir_operand(cg, &in->as.builtin.args[1]);
            cev_ll_store_atomic(&cg->body_buf, lty, v, p, "release", al);
            break;
        }
        case MIR_BUILTIN_ATOMIC_FETCH_ADD:
        case MIR_BUILTIN_ATOMIC_FETCH_SUB: {
            const SemaType *elem_ty = in->as.builtin.target_type;
            const SemaType *dst_ty = cg->mir_fn->locals[in->as.builtin.dst].type;
            const char *lty = cev_llcg_ll_type(cg, elem_ty);
            uint64_t al = cev_ll_type_layout(elem_ty).align;
            const char *op = (in->as.builtin.kind == MIR_BUILTIN_ATOMIC_FETCH_ADD) ? "add" : "sub";
            const char *p = cev_llcg_emit_mir_operand(cg, &in->as.builtin.args[0]);
            const char *v = cev_llcg_emit_mir_operand(cg, &in->as.builtin.args[1]);
            const char *r = cev_llcg_fresh_tmp(cg);
            cev_ll_atomicrmw(&cg->body_buf, r, op, p, lty, v, "acq_rel", al);
            cev_llcg_emit_store_val(cg, cev_llcg_slot_ptr(cg, in->as.builtin.dst), dst_ty, r);
            break;
        }
        case MIR_BUILTIN_ATOMIC_SWAP: {
            const SemaType *elem_ty = in->as.builtin.target_type;
            const SemaType *dst_ty = cg->mir_fn->locals[in->as.builtin.dst].type;
            const char *p = cev_llcg_emit_mir_operand(cg, &in->as.builtin.args[0]);
            const char *v = cev_llcg_emit_mir_operand(cg, &in->as.builtin.args[1]);
            if (elem_ty->kind == STY_PTR ||
                (elem_ty->kind == STY_OPT && elem_ty->as.opt.inner != NULL &&
                 elem_ty->as.opt.inner->kind == STY_PTR)) {
                const char *vi = cev_llcg_fresh_tmp(cg);
                const char *ri = cev_llcg_fresh_tmp(cg);
                const char *r = cev_llcg_fresh_tmp(cg);
                cev_ll_cast(&cg->body_buf, vi, "ptrtoint", "ptr", v, "i64");
                cev_ll_atomicrmw(&cg->body_buf, ri, "xchg", p, "i64", vi, "acq_rel", 8u);
                cev_ll_cast(&cg->body_buf, r, "inttoptr", "i64", ri, "ptr");
                cev_llcg_emit_store_val(cg, cev_llcg_slot_ptr(cg, in->as.builtin.dst), dst_ty, r);
            } else {
                const char *lty = cev_llcg_ll_type(cg, elem_ty);
                uint64_t al = cev_ll_type_layout(elem_ty).align;
                const char *r = cev_llcg_fresh_tmp(cg);
                cev_ll_atomicrmw(&cg->body_buf, r, "xchg", p, lty, v, "acq_rel", al);
                cev_llcg_emit_store_val(cg, cev_llcg_slot_ptr(cg, in->as.builtin.dst), dst_ty, r);
            }
            break;
        }
        case MIR_BUILTIN_ATOMIC_CAS: {
            const SemaType *elem_ty = in->as.builtin.target_type;
            const SemaType *dst_ty = cg->mir_fn->locals[in->as.builtin.dst].type;
            const char *p = cev_llcg_emit_mir_operand(cg, &in->as.builtin.args[0]);
            const char *ev = cev_llcg_emit_mir_operand(cg, &in->as.builtin.args[1]);
            const char *dv = cev_llcg_emit_mir_operand(cg, &in->as.builtin.args[2]);
            const char *res = cev_llcg_fresh_tmp(cg);
            const char *ok1 = cev_llcg_fresh_tmp(cg);
            const char *ok8 = cev_llcg_fresh_tmp(cg);
            if (elem_ty->kind == STY_PTR ||
                (elem_ty->kind == STY_OPT && elem_ty->as.opt.inner != NULL &&
                 elem_ty->as.opt.inner->kind == STY_PTR)) {
                const char *ei = cev_llcg_fresh_tmp(cg);
                const char *di = cev_llcg_fresh_tmp(cg);
                cev_ll_cast(&cg->body_buf, ei, "ptrtoint", "ptr", ev, "i64");
                cev_ll_cast(&cg->body_buf, di, "ptrtoint", "ptr", dv, "i64");
                cev_ll_cmpxchg(&cg->body_buf, res, p, "i64", ei, di, "acq_rel", "acquire", 8u);
                cev_ll_extractvalue(&cg->body_buf, ok1, "{ i64, i1 }", res, 1u);
            } else {
                const char *lty = cev_llcg_ll_type(cg, elem_ty);
                uint64_t al = cev_ll_type_layout(elem_ty).align;
                cev_ll_cmpxchg(&cg->body_buf, res, p, lty, ev, dv, "acq_rel", "acquire", al);
                cev_buf_printf(&cg->body_buf,
                               "  %s = extractvalue { %s, i1 } %s, 1\n", ok1, lty, res);
            }
            cev_ll_cast(&cg->body_buf, ok8, "zext", "i1", ok1, "i8");
            cev_llcg_emit_store_val(cg, cev_llcg_slot_ptr(cg, in->as.builtin.dst), dst_ty, ok8);
            break;
        }
        case MIR_BUILTIN_MEMCPY:
        case MIR_BUILTIN_MEMMOVE: {
            bool is_memcpy = (in->as.builtin.kind == MIR_BUILTIN_MEMCPY);
            const char *dst_p = cev_llcg_emit_mir_operand(cg, &in->as.builtin.args[0]);
            const char *src_p = cev_llcg_emit_mir_operand(cg, &in->as.builtin.args[1]);
            const char *len_v = cev_llcg_emit_mir_operand(cg, &in->as.builtin.args[2]);

            /* Guard len == 0 (empty-slice sentinel) and dst == src (self-copy) in all opt modes. */
            const char *is_zero = cev_llcg_fresh_tmp(cg);
            const char *is_same = cev_llcg_fresh_tmp(cg);
            const char *skip = cev_llcg_fresh_tmp(cg);
            const char *work_bb = cev_llcg_fresh_lbl(cg, is_memcpy ? "memcpy_work" : "memmove_work");
            const char *done_bb = cev_llcg_fresh_lbl(cg, is_memcpy ? "memcpy_done" : "memmove_done");
            cev_ll_icmp(&cg->body_buf, is_zero, "eq", "i64", len_v, "0");
            cev_ll_icmp(&cg->body_buf, is_same, "eq", "ptr", dst_p, src_p);
            cev_ll_binop(&cg->body_buf, skip, "or", "i1", is_zero, is_same);
            cev_llcg_emit_cond_br(cg, skip, done_bb, work_bb);

            cev_llcg_emit_label(cg, work_bb);
            if (is_memcpy && cg->safety_checks) {
                /* O(1) overlap check: |dst - src| < len traps (adjacency |dst - src| == len is valid). */
                const char *da = cev_llcg_fresh_tmp(cg);
                const char *sa = cev_llcg_fresh_tmp(cg);
                const char *d_gt_s = cev_llcg_fresh_tmp(cg);
                const char *d_sub_s = cev_llcg_fresh_tmp(cg);
                const char *s_sub_d = cev_llcg_fresh_tmp(cg);
                const char *dist = cev_llcg_fresh_tmp(cg);
                const char *ov = cev_llcg_fresh_tmp(cg);
                const char *trap_bb = cev_llcg_fresh_lbl(cg, "memcpy_trap");
                const char *copy_bb = cev_llcg_fresh_lbl(cg, "memcpy_copy");
                cev_ll_cast(&cg->body_buf, da, "ptrtoint", "ptr", dst_p, "i64");
                cev_ll_cast(&cg->body_buf, sa, "ptrtoint", "ptr", src_p, "i64");
                cev_ll_icmp(&cg->body_buf, d_gt_s, "ugt", "i64", da, sa);
                cev_ll_binop(&cg->body_buf, d_sub_s, "sub", "i64", da, sa);
                cev_ll_binop(&cg->body_buf, s_sub_d, "sub", "i64", sa, da);
                cev_buf_printf(&cg->body_buf,
                               "  %s = select i1 %s, i64 %s, i64 %s\n",
                               dist, d_gt_s, d_sub_s, s_sub_d);
                cev_ll_icmp(&cg->body_buf, ov, "ult", "i64", dist, len_v);
                cev_llcg_emit_cond_br(cg, ov, trap_bb, copy_bb);

                cev_llcg_emit_label(cg, trap_bb);
                cev_llcg_emit_trap_bb(cg, "@.trap.memcpy_alias");

                cev_llcg_emit_label(cg, copy_bb);
            }
            if (is_memcpy) {
                cev_buf_printf(&cg->body_buf,
                               "  call void @llvm.memcpy.p0.p0.i64(ptr align 1 %s, ptr align 1 %s, i64 %s, i1 false)\n",
                               dst_p, src_p, len_v);
            } else {
                cev_buf_printf(&cg->body_buf,
                               "  call void @llvm.memmove.p0.p0.i64(ptr align 1 %s, ptr align 1 %s, i64 %s, i1 false)\n",
                               dst_p, src_p, len_v);
            }
            cev_llcg_emit_br(cg, done_bb);
            cev_llcg_emit_label(cg, done_bb);
            break;
        }
        case MIR_BUILTIN_MEMSET: {
            const char *dst_p = cev_llcg_emit_mir_operand(cg, &in->as.builtin.args[0]);
            const char *val_v = cev_llcg_emit_mir_operand(cg, &in->as.builtin.args[1]);
            const char *len_v = cev_llcg_emit_mir_operand(cg, &in->as.builtin.args[2]);

            /* Guard len == 0 (empty-slice sentinel) in all opt modes. */
            const char *is_zero = cev_llcg_fresh_tmp(cg);
            const char *work_bb = cev_llcg_fresh_lbl(cg, "memset_work");
            const char *done_bb = cev_llcg_fresh_lbl(cg, "memset_done");
            cev_ll_icmp(&cg->body_buf, is_zero, "eq", "i64", len_v, "0");
            cev_llcg_emit_cond_br(cg, is_zero, done_bb, work_bb);

            cev_llcg_emit_label(cg, work_bb);
            cev_buf_printf(&cg->body_buf,
                           "  call void @llvm.memset.p0.i64(ptr align 1 %s, i8 %s, i64 %s, i1 false)\n",
                           dst_p, val_v, len_v);
            cev_llcg_emit_br(cg, done_bb);
            cev_llcg_emit_label(cg, done_bb);
            break;
        }

        case MIR_BUILTIN_MBOX_EMPTY: {
            const SemaType *dst_ty = cg->mir_fn->locals[in->as.builtin.dst].type;
            const char *v32 = cev_llcg_fresh_tmp(cg);
            const char *b1 = cev_llcg_fresh_tmp(cg);
            const char *b8 = cev_llcg_fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = call preserve_nonecc i32 @cev_reentrant_mbox_empty(ptr %%frame)\n",
                           v32);
            cev_ll_icmp(&cg->body_buf, b1, "ne", "i32", v32, "0");
            cev_ll_cast(&cg->body_buf, b8, "zext", "i1", b1, "i8");
            cev_llcg_emit_store_val(cg, cev_llcg_slot_ptr(cg, in->as.builtin.dst), dst_ty, b8);
            break;
        }
        case MIR_BUILTIN_REPLACE: {
            const SemaType *elem_ty = in->as.builtin.target_type;
            if (elem_ty == NULL || cev_type_is_zst(elem_ty)) {
                break;
            }
            const SemaType *dst_ty = cg->mir_fn->locals[in->as.builtin.dst].type;
            const char *p = cev_llcg_emit_mir_operand(cg, &in->as.builtin.args[0]);
            const char *dst_p = cev_llcg_slot_ptr(cg, in->as.builtin.dst);
            if (cev_llcg_is_large_aggregate(elem_ty)) {
                cev_llcg_emit_memmove_bytes(cg, dst_p, p, cev_ll_type_layout(elem_ty).size);
                cev_llcg_emit_copy_operand_to_ptr(cg, p, elem_ty, &in->as.builtin.args[1]);
            } else {
                const char *old_v = cev_llcg_emit_load_val(cg, p, elem_ty);
                const char *new_v = cev_llcg_emit_mir_operand(cg, &in->as.builtin.args[1]);
                cev_llcg_emit_store_val(cg, p, elem_ty, new_v);
                cev_llcg_emit_store_val(cg, dst_p, dst_ty, old_v);
            }
            break;
        }
        case MIR_BUILTIN_FORGET:
            break;

        }
        break;
    }
    case MIR_INST_REENTRANT_REPLY:
        cev_llcg_emit_reentrant_reply(cg, in);
        break;
    }
}

