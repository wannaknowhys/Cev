#include "type_layout.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

static void *layout_alloc(const CevAllocator *alloc, size_t size) {
    if (alloc != NULL && alloc->alloc != NULL) {
        return alloc->alloc(alloc->ctx, size);
    }
    return malloc(size);
}

static void layout_free(const CevAllocator *alloc, void *ptr) {
    if (ptr == NULL) return;
    if (alloc != NULL && alloc->free != NULL) {
        alloc->free(alloc->ctx, ptr);
        return;
    }
    free(ptr);
}

static bool checked_add_u64(uint64_t a, uint64_t b, uint64_t *out) {
    if (a > (uint64_t)INT64_MAX || b > (uint64_t)INT64_MAX - a) return false;
    *out = a + b;
    return true;
}

static bool checked_mul_u64(uint64_t a, uint64_t b, uint64_t *out) {
    if (a == 0u || b == 0u) {
        *out = 0u;
        return true;
    }
    if (a > (uint64_t)INT64_MAX / b) return false;
    *out = a * b;
    return true;
}

static bool checked_align_up_u64(uint64_t v, uint64_t a, uint64_t *out) {
    if (a <= 1u) {
        if (v > (uint64_t)INT64_MAX) return false;
        *out = v;
        return true;
    }
    uint64_t rem = v % a;
    if (rem == 0u) {
        if (v > (uint64_t)INT64_MAX) return false;
        *out = v;
        return true;
    }
    return checked_add_u64(v, a - rem, out);
}

typedef struct {
    const SemaType *type;
    size_t step;
    uint64_t acc_size;
    uint64_t acc_align;
    uint64_t tag_size;
    uint64_t pay_align;
    bool child_custom;
    bool pad_applied_for_step;
} LayoutFrame;

typedef struct {
    const CevAllocator *alloc;
    LayoutFrame *items;
    size_t count;
    size_t cap;
    LayoutFrame inline_buf[64];
} LayoutStack;

static void layout_stack_init(LayoutStack *st, const CevAllocator *alloc) {
    st->alloc = alloc;
    st->items = st->inline_buf;
    st->count = 0u;
    st->cap = 64u;
}

static void layout_stack_free(LayoutStack *st) {
    if (st->items != NULL && st->items != st->inline_buf) {
        layout_free(st->alloc, st->items);
    }
    st->items = NULL;
    st->count = 0u;
    st->cap = 0u;
}

static bool layout_stack_push(LayoutStack *st, LayoutFrame f) {
    if (st->count == st->cap) {
        if (st->cap > (SIZE_MAX / 2u) / sizeof(LayoutFrame)) {
            return false;
        }
        size_t new_cap = st->cap * 2u;
        LayoutFrame *nb = (LayoutFrame *)layout_alloc(st->alloc, new_cap * sizeof(LayoutFrame));
        if (nb == NULL) {
            return false;
        }
        memcpy(nb, st->items, st->count * sizeof(LayoutFrame));
        if (st->items != st->inline_buf) {
            layout_free(st->alloc, st->items);
        }
        st->items = nb;
        st->cap = new_cap;
    }
    st->items[st->count++] = f;
    return true;
}

/*
 * Fast-path evaluation for leaf types and already-cached/visiting declarations.
 * Returns true if fully resolved (check *out_status), or false if a compound
 * frame must be pushed onto the explicit DFS stack.
 */
static bool try_eval_immediate(const SemaType *t,
                               CevTypeLayout *out,
                               CevLayoutStatus *out_status) {
    while (t != NULL && t->kind == STY_OPT) {
        t = t->as.opt.inner;
    }
    if (t == NULL) {
        *out_status = CEV_LAYOUT_ERR_INVALID;
        return true;
    }
    switch (t->kind) {
    case STY_TYPE:
    case STY_ERROR:
    case STY_ANYOPAQUE:
        *out_status = CEV_LAYOUT_ERR_INVALID;
        return true;
    case STY_VOID:
        out->size = 0u;
        out->align = 1u;
        *out_status = CEV_LAYOUT_OK;
        return true;
    case STY_BOOL:
        out->size = 1u;
        out->align = 1u;
        *out_status = CEV_LAYOUT_OK;
        return true;
    case STY_INT:
        if (t->as.int_ty.is_size) {
            out->size = 8u;
            out->align = 8u;
            *out_status = CEV_LAYOUT_OK;
            return true;
        }
        if (t->as.int_ty.bits == 8u || t->as.int_ty.bits == 16u ||
            t->as.int_ty.bits == 32u || t->as.int_ty.bits == 64u) {
            uint64_t sz = (uint64_t)(t->as.int_ty.bits / 8u);
            out->size = sz;
            out->align = sz;
            *out_status = CEV_LAYOUT_OK;
            return true;
        }
        *out_status = CEV_LAYOUT_ERR_INVALID;
        return true;
    case STY_FLOAT:
        if (t->as.float_ty.bits == 32u) {
            out->size = 4u;
            out->align = 4u;
            *out_status = CEV_LAYOUT_OK;
            return true;
        }
        if (t->as.float_ty.bits == 64u) {
            out->size = 8u;
            out->align = 8u;
            *out_status = CEV_LAYOUT_OK;
            return true;
        }
        *out_status = CEV_LAYOUT_ERR_INVALID;
        return true;
    case STY_PTR:
    case STY_FN:
    case STY_REENTRANT:
    case STY_NULL:
    case STY_UNTYPED_DOT_VARIANT:
    case STY_UNTYPED_INT:
    case STY_UNTYPED_CHAR:
    case STY_UNTYPED_FLOAT:
        out->size = 8u;
        out->align = 8u;
        *out_status = CEV_LAYOUT_OK;
        return true;
    case STY_STR:
    case STY_SLICE:
    case STY_UNTYPED_EMPTY_SLICE:
        out->size = 16u;
        out->align = 8u;
        *out_status = CEV_LAYOUT_OK;
        return true;
    case STY_ARRAY:
        if (t->as.array.elem == NULL) {
            *out_status = CEV_LAYOUT_ERR_INVALID;
            return true;
        }
        return false;
    case STY_TUPLE:
        if (t->as.tuple.elem_count == 0u) {
            out->size = 0u;
            out->align = 1u;
            *out_status = CEV_LAYOUT_OK;
            return true;
        }
        return false;
    case STY_STRUCT: {
        CevStructDecl *sd = t->as.strct.decl;
        if (sd == NULL) {
            *out_status = CEV_LAYOUT_ERR_INVALID;
            return true;
        }
        if (sd->layout_state == 2u) {
            out->size = sd->layout_size;
            out->align = sd->layout_align;
            *out_status = CEV_LAYOUT_OK;
            return true;
        }
        if (sd->layout_state == 3u) {
            *out_status = (CevLayoutStatus)sd->layout_err;
            return true;
        }
        if (sd->layout_state == 1u) {
            *out_status = CEV_LAYOUT_ERR_CYCLE;
            return true;
        }
        if (sd->field_count == 0u && sd->padding_count == 0u) {
            uint64_t al = sd->explicit_align > 0u ? sd->explicit_align : 1u;
            sd->ll_is_packed_repr = sd->is_packed || (sd->explicit_align > 0u);
            sd->layout_state = 2u;
            sd->layout_size = 0u;
            sd->layout_align = al;
            out->size = 0u;
            out->align = al;
            *out_status = CEV_LAYOUT_OK;
            return true;
        }
        return false;
    }
    case STY_ENUM: {
        CevEnumDecl *ed = t->as.enm.decl;
        if (ed == NULL || ed->resolved_tag_type == NULL) {
            *out_status = CEV_LAYOUT_ERR_INVALID;
            return true;
        }
        if (ed->layout_state == 2u) {
            out->size = ed->layout_size;
            out->align = ed->layout_align;
            *out_status = CEV_LAYOUT_OK;
            return true;
        }
        if (ed->layout_state == 3u) {
            *out_status = (CevLayoutStatus)ed->layout_err;
            return true;
        }
        if (ed->layout_state == 1u) {
            *out_status = CEV_LAYOUT_ERR_CYCLE;
            return true;
        }
        return false;
    }
    case STY_OPT:
        /* Unwrapped at entry above. */
        *out_status = CEV_LAYOUT_ERR_INVALID;
        return true;
    }
    *out_status = CEV_LAYOUT_ERR_INVALID;
    return true;
}

static bool push_compound_type(LayoutStack *st, const SemaType *t) {
    while (t != NULL && t->kind == STY_OPT) {
        t = t->as.opt.inner;
    }
    LayoutFrame f;
    memset(&f, 0, sizeof(f));
    f.type = t;
    f.acc_align = 1u;
    f.pay_align = 1u;
    if (t->kind == STY_STRUCT) {
        t->as.strct.decl->layout_state = 1u;
    } else if (t->kind == STY_ENUM) {
        t->as.enm.decl->layout_state = 1u;
    }
    if (!layout_stack_push(st, f)) {
        if (t->kind == STY_STRUCT) {
            t->as.strct.decl->layout_state = 0u;
        } else if (t->kind == STY_ENUM) {
            t->as.enm.decl->layout_state = 0u;
        }
        return false;
    }
    return true;
}

static void unwind_on_error(LayoutStack *st, CevLayoutStatus err) {
    for (size_t i = 0u; i < st->count; i++) {
        const SemaType *t = st->items[i].type;
        if (t->kind == STY_STRUCT && t->as.strct.decl != NULL) {
            CevStructDecl *sd = t->as.strct.decl;
            if (err == CEV_LAYOUT_ERR_OOM) {
                sd->layout_state = 0u;
            } else {
                sd->layout_state = 3u;
                sd->layout_err = (uint8_t)err;
            }
        } else if (t->kind == STY_ENUM && t->as.enm.decl != NULL) {
            CevEnumDecl *ed = t->as.enm.decl;
            if (err == CEV_LAYOUT_ERR_OOM) {
                ed->layout_state = 0u;
            } else {
                ed->layout_state = 3u;
                ed->layout_err = (uint8_t)err;
            }
        }
    }
}

CevLayoutStatus cev_type_layout(const SemaType *t,
                                const CevAllocator *alloc,
                                CevTypeLayout *out) {
    CevTypeLayout imm = { 0u, 1u };
    CevLayoutStatus status = CEV_LAYOUT_OK;
    if (try_eval_immediate(t, &imm, &status)) {
        if (status == CEV_LAYOUT_OK && out != NULL) {
            *out = imm;
        }
        return status;
    }

    LayoutStack st;
    layout_stack_init(&st, alloc);
    if (!push_compound_type(&st, t)) {
        layout_stack_free(&st);
        return CEV_LAYOUT_ERR_OOM;
    }

    bool has_child = false;
    CevTypeLayout child_res = { 0u, 1u };
    bool child_custom_flag = false;

    while (st.count > 0u) {
        LayoutFrame *cur = &st.items[st.count - 1u];
        const SemaType *ct = cur->type;

        if (ct->kind == STY_ARRAY) {
            if (!has_child) {
                const SemaType *elem = ct->as.array.elem;
                if (try_eval_immediate(elem, &child_res, &status)) {
                    if (status != CEV_LAYOUT_OK) {
                        unwind_on_error(&st, status);
                        layout_stack_free(&st);
                        return status;
                    }
                    child_custom_flag = cev_type_has_custom_layout(elem);
                    has_child = true;
                    continue;
                }
                if (!push_compound_type(&st, elem)) {
                    unwind_on_error(&st, CEV_LAYOUT_ERR_OOM);
                    layout_stack_free(&st);
                    return CEV_LAYOUT_ERR_OOM;
                }
                continue;
            }
            uint64_t stride = 0u;
            uint64_t total = 0u;
            if (!checked_align_up_u64(child_res.size, child_res.align, &stride) ||
                !checked_mul_u64(stride, ct->as.array.len, &total)) {
                unwind_on_error(&st, CEV_LAYOUT_ERR_OVERFLOW);
                layout_stack_free(&st);
                return CEV_LAYOUT_ERR_OVERFLOW;
            }
            child_res.size = total;
            /* child_res.align and child_custom_flag preserved from element */
            st.count--;
            has_child = true;
            continue;
        }

        if (ct->kind == STY_TUPLE) {
            if (has_child) {
                if (child_custom_flag || (child_res.size == 0u && child_res.align > 1u)) {
                    cur->child_custom = true;
                }
                if (child_res.align > cur->acc_align) {
                    cur->acc_align = child_res.align;
                }
                if (!checked_align_up_u64(cur->acc_size, child_res.align, &cur->acc_size) ||
                    !checked_add_u64(cur->acc_size, child_res.size, &cur->acc_size)) {
                    unwind_on_error(&st, CEV_LAYOUT_ERR_OVERFLOW);
                    layout_stack_free(&st);
                    return CEV_LAYOUT_ERR_OVERFLOW;
                }
                cur->step++;
                has_child = false;
            }
            if (cur->step < ct->as.tuple.elem_count) {
                const SemaType *et = ct->as.tuple.elems[cur->step];
                if (et == NULL) {
                    unwind_on_error(&st, CEV_LAYOUT_ERR_INVALID);
                    layout_stack_free(&st);
                    return CEV_LAYOUT_ERR_INVALID;
                }
                if (try_eval_immediate(et, &child_res, &status)) {
                    if (status != CEV_LAYOUT_OK) {
                        unwind_on_error(&st, status);
                        layout_stack_free(&st);
                        return status;
                    }
                    child_custom_flag = cev_type_has_custom_layout(et);
                    has_child = true;
                    continue;
                }
                if (!push_compound_type(&st, et)) {
                    unwind_on_error(&st, CEV_LAYOUT_ERR_OOM);
                    layout_stack_free(&st);
                    return CEV_LAYOUT_ERR_OOM;
                }
                continue;
            }
            uint64_t final_size = 0u;
            if (!checked_align_up_u64(cur->acc_size, cur->acc_align, &final_size)) {
                unwind_on_error(&st, CEV_LAYOUT_ERR_OVERFLOW);
                layout_stack_free(&st);
                return CEV_LAYOUT_ERR_OVERFLOW;
            }
            child_res.size = final_size;
            child_res.align = cur->acc_align;
            child_custom_flag = cur->child_custom;
            st.count--;
            has_child = true;
            continue;
        }

        if (ct->kind == STY_STRUCT) {
            CevStructDecl *sd = ct->as.strct.decl;
            if (has_child) {
                if (child_custom_flag) cur->child_custom = true;
                if (sd->is_packed) {
                    sd->fields[cur->step].layout_offset = cur->acc_size;
                    if (!checked_add_u64(cur->acc_size, child_res.size, &cur->acc_size)) {
                        unwind_on_error(&st, CEV_LAYOUT_ERR_OVERFLOW);
                        layout_stack_free(&st);
                        return CEV_LAYOUT_ERR_OVERFLOW;
                    }
                } else {
                    if (child_res.size == 0u && child_res.align > 1u) {
                        cur->child_custom = true;
                    }
                    if (child_res.align > cur->acc_align) {
                        cur->acc_align = child_res.align;
                    }
                    if (!checked_align_up_u64(cur->acc_size, child_res.align, &cur->acc_size)) {
                        unwind_on_error(&st, CEV_LAYOUT_ERR_OVERFLOW);
                        layout_stack_free(&st);
                        return CEV_LAYOUT_ERR_OVERFLOW;
                    }
                    sd->fields[cur->step].layout_offset = cur->acc_size;
                    if (!checked_add_u64(cur->acc_size, child_res.size, &cur->acc_size)) {
                        unwind_on_error(&st, CEV_LAYOUT_ERR_OVERFLOW);
                        layout_stack_free(&st);
                        return CEV_LAYOUT_ERR_OVERFLOW;
                    }
                }
                cur->step++;
                cur->pad_applied_for_step = false;
                has_child = false;
            }
            if (!cur->pad_applied_for_step) {
                for (size_t pi = 0u; pi < sd->padding_count; pi++) {
                    if (sd->paddings[pi].before_field == cur->step) {
                        if (!checked_add_u64(cur->acc_size, sd->paddings[pi].resolved_bytes, &cur->acc_size)) {
                            unwind_on_error(&st, CEV_LAYOUT_ERR_OVERFLOW);
                            layout_stack_free(&st);
                            return CEV_LAYOUT_ERR_OVERFLOW;
                        }
                    }
                }
                cur->pad_applied_for_step = true;
            }
            if (cur->step < sd->field_count) {
                const SemaType *ft = sd->fields[cur->step].resolved_type;
                if (ft == NULL) {
                    unwind_on_error(&st, CEV_LAYOUT_ERR_INVALID);
                    layout_stack_free(&st);
                    return CEV_LAYOUT_ERR_INVALID;
                }
                if (try_eval_immediate(ft, &child_res, &status)) {
                    if (status != CEV_LAYOUT_OK) {
                        unwind_on_error(&st, status);
                        layout_stack_free(&st);
                        return status;
                    }
                    child_custom_flag = cev_type_has_custom_layout(ft);
                    has_child = true;
                    continue;
                }
                if (!push_compound_type(&st, ft)) {
                    unwind_on_error(&st, CEV_LAYOUT_ERR_OOM);
                    layout_stack_free(&st);
                    return CEV_LAYOUT_ERR_OOM;
                }
                continue;
            }
            uint64_t final_align = cur->acc_align;
            if (sd->explicit_align > 0u) {
                if (sd->explicit_align < final_align) {
                    sd->layout_align = final_align;
                    unwind_on_error(&st, CEV_LAYOUT_ERR_ALIGN_TOO_SMALL);
                    layout_stack_free(&st);
                    return CEV_LAYOUT_ERR_ALIGN_TOO_SMALL;
                }
                final_align = sd->explicit_align;
            }
            uint64_t final_size = 0u;
            if (!checked_align_up_u64(cur->acc_size, final_align, &final_size)) {
                unwind_on_error(&st, CEV_LAYOUT_ERR_OVERFLOW);
                layout_stack_free(&st);
                return CEV_LAYOUT_ERR_OVERFLOW;
            }
            sd->ll_is_packed_repr = sd->is_packed || (sd->explicit_align > 0u) || cur->child_custom;
            sd->layout_state = 2u;
            sd->layout_size = final_size;
            sd->layout_align = final_align;
            child_res.size = final_size;
            child_res.align = final_align;
            child_custom_flag = sd->ll_is_packed_repr;
            st.count--;
            has_child = true;
            continue;
        }

        if (ct->kind == STY_ENUM) {
            CevEnumDecl *ed = ct->as.enm.decl;
            if (cur->step == 0u) {
                if (!has_child) {
                    const SemaType *tt = ed->resolved_tag_type;
                    if (try_eval_immediate(tt, &child_res, &status)) {
                        if (status != CEV_LAYOUT_OK) {
                            unwind_on_error(&st, status);
                            layout_stack_free(&st);
                            return status;
                        }
                        child_custom_flag = false;
                        has_child = true;
                        continue;
                    }
                    if (!push_compound_type(&st, tt)) {
                        unwind_on_error(&st, CEV_LAYOUT_ERR_OOM);
                        layout_stack_free(&st);
                        return CEV_LAYOUT_ERR_OOM;
                    }
                    continue;
                }
                cur->tag_size = child_res.size;
                cur->acc_align = child_res.align;
                has_child = false;
                if (!ed->has_payload) {
                    ed->ll_is_packed_repr = false;
                    ed->payload_offset = 0u;
                    ed->layout_state = 2u;
                    ed->layout_size = cur->tag_size;
                    ed->layout_align = cur->acc_align;
                    child_res.size = cur->tag_size;
                    child_res.align = cur->acc_align;
                    child_custom_flag = false;
                    st.count--;
                    has_child = true;
                    continue;
                }
                cur->acc_size = 0u;
                cur->pay_align = 1u;
                cur->step = 1u;
            } else if (has_child) {
                if (child_custom_flag) cur->child_custom = true;
                if (child_res.size > cur->acc_size) {
                    cur->acc_size = child_res.size;
                }
                if (child_res.align > cur->pay_align) {
                    cur->pay_align = child_res.align;
                }
                if (child_res.align > cur->acc_align) {
                    cur->acc_align = child_res.align;
                }
                cur->step++;
                has_child = false;
            }

            while (cur->step <= ed->variant_count &&
                   ed->variants[cur->step - 1u].resolved_payload == NULL) {
                cur->step++;
            }

            if (cur->step <= ed->variant_count) {
                const SemaType *pt = ed->variants[cur->step - 1u].resolved_payload;
                if (try_eval_immediate(pt, &child_res, &status)) {
                    if (status != CEV_LAYOUT_OK) {
                        unwind_on_error(&st, status);
                        layout_stack_free(&st);
                        return status;
                    }
                    child_custom_flag = cev_type_has_custom_layout(pt);
                    has_child = true;
                    continue;
                }
                if (!push_compound_type(&st, pt)) {
                    unwind_on_error(&st, CEV_LAYOUT_ERR_OOM);
                    layout_stack_free(&st);
                    return CEV_LAYOUT_ERR_OOM;
                }
                continue;
            }

            uint64_t pay_bytes = 0u;
            uint64_t pay_off = 0u;
            uint64_t tot = 0u;
            uint64_t final_size = 0u;
            if (!checked_align_up_u64(cur->acc_size, cur->pay_align, &pay_bytes) ||
                !checked_align_up_u64(cur->tag_size, cur->pay_align, &pay_off) ||
                !checked_add_u64(pay_off, pay_bytes, &tot) ||
                !checked_align_up_u64(tot, cur->acc_align, &final_size)) {
                unwind_on_error(&st, CEV_LAYOUT_ERR_OVERFLOW);
                layout_stack_free(&st);
                return CEV_LAYOUT_ERR_OVERFLOW;
            }
            ed->ll_is_packed_repr = cur->child_custom || (cur->pay_align > 8u) ||
                                    (cur->acc_size == 0u && final_size > cur->tag_size);
            ed->payload_offset = pay_off;
            ed->layout_state = 2u;
            ed->layout_size = final_size;
            ed->layout_align = cur->acc_align;
            child_res.size = final_size;
            child_res.align = cur->acc_align;
            child_custom_flag = ed->ll_is_packed_repr;
            st.count--;
            has_child = true;
            continue;
        }

        unwind_on_error(&st, CEV_LAYOUT_ERR_INVALID);
        layout_stack_free(&st);
        return CEV_LAYOUT_ERR_INVALID;
    }

    layout_stack_free(&st);
    if (out != NULL) {
        *out = child_res;
    }
    return CEV_LAYOUT_OK;
}

/* =========================================================================
 * Iterative value-containment check (error-path cycle attribution, O(|V|+|E|))
 * ========================================================================= */

typedef struct {
    const CevAllocator *alloc;
    const void **items;
    size_t count;
    size_t cap;
    bool oom;
    const void *inline_buf[64];
} TypePtrStack;

static void type_ptr_stack_init(TypePtrStack *st, const CevAllocator *alloc) {
    st->alloc = alloc;
    st->items = st->inline_buf;
    st->count = 0u;
    st->cap = 64u;
    st->oom = false;
}

static void type_ptr_stack_free(TypePtrStack *st) {
    if (st->items != NULL && st->items != st->inline_buf) {
        layout_free(st->alloc, (void *)st->items);
    }
    st->items = NULL;
    st->count = 0u;
    st->cap = 0u;
}

static bool type_ptr_stack_push(TypePtrStack *st, const void *p) {
    if (p == NULL) return true;
    if (st->oom) return false;
    if (st->count == st->cap) {
        if (st->cap > (SIZE_MAX / 2u) / sizeof(const void *)) {
            st->oom = true;
            return false;
        }
        size_t new_cap = st->cap * 2u;
        const void **nb = (const void **)layout_alloc(st->alloc, new_cap * sizeof(const void *));
        if (nb == NULL) {
            st->oom = true;
            return false;
        }
        memcpy((void *)nb, (const void *)st->items, st->count * sizeof(const void *));
        if (st->items != st->inline_buf) {
            layout_free(st->alloc, (void *)st->items);
        }
        st->items = nb;
        st->cap = new_cap;
    }
    st->items[st->count++] = p;
    return true;
}

typedef struct {
    const CevAllocator *alloc;
    const void **slots;
    size_t count;
    size_t cap;
    bool oom;
    const void *inline_slots[128];
} DeclVisitedSet;

static void decl_visited_init(DeclVisitedSet *hs, const CevAllocator *alloc) {
    hs->alloc = alloc;
    hs->slots = hs->inline_slots;
    hs->count = 0u;
    hs->cap = 128u;
    hs->oom = false;
    memset((void *)hs->inline_slots, 0, sizeof(hs->inline_slots));
}

static void decl_visited_free(DeclVisitedSet *hs) {
    if (hs->slots != NULL && hs->slots != hs->inline_slots) {
        layout_free(hs->alloc, (void *)hs->slots);
    }
    hs->slots = NULL;
    hs->count = 0u;
    hs->cap = 0u;
}

static size_t decl_ptr_hash(const void *p, size_t mask) {
    uint64_t h = (uint64_t)(uintptr_t)p;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return (size_t)(h & (uint64_t)mask);
}

static bool decl_visited_insert(DeclVisitedSet *hs, const void *key) {
    if (key == NULL || hs->oom) return false;
    if ((hs->count + 1u) * 2u > hs->cap) {
        if (hs->cap > (SIZE_MAX / 2u) / sizeof(const void *)) {
            hs->oom = true;
            return false;
        }
        size_t new_cap = hs->cap * 2u;
        const void **ns = (const void **)layout_alloc(hs->alloc, new_cap * sizeof(const void *));
        if (ns == NULL) {
            hs->oom = true;
            return false;
        }
        memset((void *)ns, 0, new_cap * sizeof(const void *));
        size_t nmask = new_cap - 1u;
        for (size_t i = 0u; i < hs->cap; i++) {
            const void *k = hs->slots[i];
            if (k == NULL) continue;
            size_t idx = decl_ptr_hash(k, nmask);
            while (ns[idx] != NULL) {
                idx = (idx + 1u) & nmask;
            }
            ns[idx] = k;
        }
        if (hs->slots != hs->inline_slots) {
            layout_free(hs->alloc, (void *)hs->slots);
        }
        hs->slots = ns;
        hs->cap = new_cap;
    }
    size_t mask = hs->cap - 1u;
    size_t idx = decl_ptr_hash(key, mask);
    while (hs->slots[idx] != NULL) {
        if (hs->slots[idx] == key) return false;
        idx = (idx + 1u) & mask;
    }
    hs->slots[idx] = key;
    hs->count++;
    return true;
}

bool cev_type_contains_by_value(const SemaType *root,
                                SemaTypeKind target_kind,
                                const void *target_decl,
                                const CevAllocator *alloc,
                                bool *out_oom) {
    if (out_oom != NULL) *out_oom = false;
    if (root == NULL) return false;

    TypePtrStack work;
    DeclVisitedSet visited;
    type_ptr_stack_init(&work, alloc);
    decl_visited_init(&visited, alloc);

    bool found = false;
    (void)type_ptr_stack_push(&work, root);

    while (!found && !work.oom && !visited.oom && work.count > 0u) {
        const SemaType *t = (const SemaType *)work.items[--work.count];
        if (t == NULL) continue;
        if (t->kind == STY_OPT) {
            (void)type_ptr_stack_push(&work, t->as.opt.inner);
        } else if (t->kind == STY_ARRAY) {
            (void)type_ptr_stack_push(&work, t->as.array.elem);
        } else if (t->kind == STY_TUPLE) {
            for (size_t i = 0u; i < t->as.tuple.elem_count; i++) {
                (void)type_ptr_stack_push(&work, t->as.tuple.elems[i]);
            }
        } else if (t->kind == STY_STRUCT) {
            const CevStructDecl *sd = t->as.strct.decl;
            if (sd == NULL) continue;
            if (target_kind == STY_STRUCT && sd == target_decl) {
                found = true;
                break;
            }
            if (!decl_visited_insert(&visited, sd)) continue;
            for (size_t i = 0u; i < sd->field_count; i++) {
                (void)type_ptr_stack_push(&work, sd->fields[i].resolved_type);
            }
        } else if (t->kind == STY_ENUM) {
            const CevEnumDecl *ed = t->as.enm.decl;
            if (ed == NULL) continue;
            if (target_kind == STY_ENUM && ed == target_decl) {
                found = true;
                break;
            }
            if (!decl_visited_insert(&visited, ed)) continue;
            for (size_t i = 0u; i < ed->variant_count; i++) {
                (void)type_ptr_stack_push(&work, ed->variants[i].resolved_payload);
            }
        }
    }

    if ((work.oom || visited.oom) && out_oom != NULL) {
        *out_oom = true;
    }
    decl_visited_free(&visited);
    type_ptr_stack_free(&work);
    return found;
}

bool cev_type_has_custom_layout(const SemaType *t) {
    while (t != NULL && t->kind == STY_OPT) {
        t = t->as.opt.inner;
    }
    if (t == NULL) return false;
    switch (t->kind) {
    case STY_STRUCT:
        if (t->as.strct.decl == NULL) return false;
        if (t->as.strct.decl->layout_state != 2u) {
            CevTypeLayout lo = { 0u, 1u };
            (void)cev_type_layout(t, NULL, &lo);
        }
        return t->as.strct.decl->ll_is_packed_repr;
    case STY_ENUM:
        if (t->as.enm.decl == NULL) return false;
        if (t->as.enm.decl->layout_state != 2u) {
            CevTypeLayout lo = { 0u, 1u };
            (void)cev_type_layout(t, NULL, &lo);
        }
        return t->as.enm.decl->ll_is_packed_repr;
    case STY_ARRAY:
        return cev_type_has_custom_layout(t->as.array.elem);
    case STY_TUPLE:
        for (size_t i = 0u; i < t->as.tuple.elem_count; i++) {
            const SemaType *et = t->as.tuple.elems[i];
            if (cev_type_has_custom_layout(et)) return true;
            CevTypeLayout elo = { 0u, 1u };
            if (cev_type_layout(et, NULL, &elo) == CEV_LAYOUT_OK &&
                elo.size == 0u && elo.align > 1u) {
                return true;
            }
        }
        return false;
    default:
        return false;
    }
}

uint64_t cev_struct_field_offset(const CevStructDecl *sd, size_t field_idx) {
    if (sd == NULL || field_idx >= sd->field_count) return 0u;
    if (sd->layout_state != 2u) {
        SemaType tmp;
        memset(&tmp, 0, sizeof(tmp));
        tmp.kind = STY_STRUCT;
        tmp.as.strct.decl = (CevStructDecl *)sd;
        CevTypeLayout lo = { 0u, 1u };
        (void)cev_type_layout(&tmp, NULL, &lo);
    }
    return sd->fields[field_idx].layout_offset;
}

uint64_t cev_tuple_elem_offset(const SemaType *tup_ty, size_t idx) {
    if (tup_ty == NULL || tup_ty->kind != STY_TUPLE || idx >= tup_ty->as.tuple.elem_count) {
        return 0u;
    }
    uint64_t off = 0u;
    for (size_t i = 0u; i <= idx; i++) {
        CevTypeLayout el = { 0u, 1u };
        (void)cev_type_layout(tup_ty->as.tuple.elems[i], NULL, &el);
        uint64_t aligned = off;
        (void)checked_align_up_u64(off, el.align, &aligned);
        if (i == idx) return aligned;
        off = aligned + el.size;
    }
    return off;
}

uint64_t cev_enum_payload_offset(const CevEnumDecl *ed) {
    if (ed == NULL || !ed->has_payload) return 0u;
    if (ed->layout_state != 2u) {
        SemaType tmp;
        memset(&tmp, 0, sizeof(tmp));
        tmp.kind = STY_ENUM;
        tmp.as.enm.decl = (CevEnumDecl *)ed;
        CevTypeLayout lo = { 0u, 1u };
        (void)cev_type_layout(&tmp, NULL, &lo);
    }
    return ed->payload_offset;
}

bool cev_type_is_zst(const SemaType *t) {
    if (t == NULL) return true;
    switch (t->kind) {
    case STY_VOID:
        return true;
    case STY_TUPLE:
        for (size_t i = 0u; i < t->as.tuple.elem_count; i++) {
            if (!cev_type_is_zst(t->as.tuple.elems[i])) return false;
        }
        return true;
    case STY_ARRAY:
        return cev_type_is_zst(t->as.array.elem);
    case STY_STRUCT: {
        CevStructDecl *sd = t->as.strct.decl;
        if (sd == NULL) return false;
        if (sd->layout_state == 2u) return sd->layout_size == 0u;
        if (sd->layout_state == 1u || sd->layout_state == 3u) return false;
        CevTypeLayout lo = { 0u, 1u };
        if (cev_type_layout(t, NULL, &lo) == CEV_LAYOUT_OK) {
            return lo.size == 0u;
        }
        return false;
    }
    default:
        return false;
    }
}

const char *cev_layout_status_name(CevLayoutStatus st) {
    switch (st) {
    case CEV_LAYOUT_OK: return "ok";
    case CEV_LAYOUT_ERR_INVALID: return "invalid/unresolved type";
    case CEV_LAYOUT_ERR_CYCLE: return "recursive value cycle";
    case CEV_LAYOUT_ERR_OVERFLOW: return "size overflow";
    case CEV_LAYOUT_ERR_OOM: return "out of memory";
    case CEV_LAYOUT_ERR_ALIGN_TOO_SMALL: return "explicit alignment smaller than natural alignment";
    }
    return "unknown";
}
