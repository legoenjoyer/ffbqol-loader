/* UFunction lookup (cached per class + name, weak-checked) and call info (params in declaration order).
 * call info is checked against the function it was built for and rebuilt when the address now holds
 * another function (Blueprint UFunctions are same-size blocks, reused after a map change). */
#include <stdlib.h>

#include "rt.h"

static pmap g_fninfo; /* UFunction* -> fninfo* */

static int owns_memory(const prop *p) {
    if (!p) return 0;
    switch (p->kind) {
    case PK_STR: case PK_TEXT: case PK_ARRAY: case PK_MAP: case PK_SET: case PK_SOFTOBJ: case PK_SOFTCLASS:
    case PK_MCDELEGATE: case PK_FIELDPATH: case PK_OTHER: return 1;
    case PK_STRUCT: return !p->nodtor; /* CPF_NoDestructor: nothing to free */
    default: return 0;
    }
}

const fninfo *fn_info(uintptr_t fn) {
    fninfo *fi = (fninfo *)pmap_get(&g_fninfo, fn);
    uintptr_t f;
    uint16_t n = 0;
    if (fi && objref_get(&fi->ref) == fn) return fi; /* the same function incarnation: its params are unchanged */
    if (fi) { /* another function at this address now. Holders of the old record check their own weak ref of the
               * function before using it, so nothing touches it after this. */
        pmap_del(&g_fninfo, fn);
        free(fi->params);
        free(fi->is_out);
        free(fi);
    }
    fi = (fninfo *)calloc(1, sizeof *fi);
    if (!fi) return NULL;
    for (f = *(uintptr_t *)(fn + US_CPROPS); f; f = *(uintptr_t *)(f + FF_NEXT)) n++;
    fi->params = (const prop **)calloc(n ? n : 1, sizeof *fi->params);
    fi->is_out = (uint8_t *)calloc(n ? n : 1, 1);
    if (!fi->params || !fi->is_out) { free(fi->params); free(fi->is_out); free(fi); return NULL; }
    fi->fn = fn;
    objref_make(fn, &fi->ref);
    fi->parms_size = *(uint16_t *)(fn + UFN_PARMSSIZE);
    fi->ret_off = *(uint16_t *)(fn + UFN_RETOFF);
    fi->fflags = *(uint32_t *)(fn + UFN_FLAGS);
    fi->is_static = (fi->fflags & FUNC_STATIC) != 0;
    for (f = *(uintptr_t *)(fn + US_CPROPS); f; f = *(uintptr_t *)(f + FF_NEXT)) {
        const prop *p = prop_of_field(f);
        if (!p || !(p->flags & CPF_PARM)) continue;
        if (p->flags & CPF_RETURNPARM) { fi->ret = p; fi->has_ret = 1; fi->owns |= owns_memory(p); continue; }
        fi->is_out[fi->nparams] = (p->flags & CPF_OUTPARM) && !(p->flags & CPF_CONSTPARM);
        fi->has_out |= fi->is_out[fi->nparams];
        fi->owns |= owns_memory(p);
        fi->params[fi->nparams++] = p;
    }
    pmap_put(&g_fninfo, fn, fi);
    return fi;
}

/* (class, name) -> UFunction, weak-checked like props. Walks Children (UField::Next) up the super chain. */
typedef struct { uintptr_t cls; objref ref; uint32_t h; uint8_t len; char name[47]; uintptr_t fn; objref fnref; } fentry;
static fentry *g_fe;
static uint32_t g_fecap, g_fen;

static fentry *fe_slot(uintptr_t cls, const char *name, size_t len, uint32_t h, int create) {
    uint32_t i, mask;
    if (len > 46) return NULL;
    if (!g_fecap) { g_fecap = 2048; g_fe = (fentry *)calloc(g_fecap, sizeof *g_fe); }
    if (create && (g_fen + 1) * 2 >= g_fecap) {
        fentry *old = g_fe;
        uint32_t oc = g_fecap, j;
        g_fecap *= 2;
        g_fe = (fentry *)calloc(g_fecap, sizeof *g_fe);
        g_fen = 0;
        for (j = 0; j < oc; j++)
            if (old[j].cls) { fentry *s = fe_slot(old[j].cls, old[j].name, old[j].len, old[j].h, 1); *s = old[j]; g_fen++; }
        free(old);
    }
    mask = g_fecap - 1;
    for (i = (h ^ hash_ptr(cls)) & mask; g_fe[i].cls; i = (i + 1) & mask)
        if (g_fe[i].cls == cls && g_fe[i].h == h && g_fe[i].len == len && !memcmp(g_fe[i].name, name, len)) return &g_fe[i];
    return create ? &g_fe[i] : NULL;
}

uintptr_t fn_find_name(uintptr_t cls, FName n) {
    uintptr_t s, f;
    int depth;
    if (n.cmp == 0xFFFFFFFFu || (!n.cmp && !n.num)) return 0;
    for (s = cls, depth = 0; s && depth < 64; s = *(uintptr_t *)(s + US_SUPER), depth++)
        for (f = *(uintptr_t *)(s + US_CHILDREN); f; f = *(uintptr_t *)(f + UFLD_NEXT)) {
            FName fnm = uo_name(f);
            if (fnm.cmp == n.cmp && fnm.num == n.num && uo_class(f) && is_a(f, E.cls_function)) return f;
        }
    return 0;
}

uintptr_t fn_find(uintptr_t cls, const char *name, size_t len) {
    uint32_t h = hash_str(name, len);
    fentry *e = fe_slot(cls, name, len, h, 0);
    uintptr_t found;
    if (e && objref_get(&e->ref) == cls && (!e->fn || objref_get(&e->fnref) == e->fn)) return e->fn;
    found = fn_find_name(cls, name_find(name, len, 0));
    if (len <= 46) {
        if (!e) { e = fe_slot(cls, name, len, h, 1); g_fen++; }
        e->cls = cls;
        objref_make(cls, &e->ref);
        e->h = h;
        e->len = (uint8_t)len;
        memcpy(e->name, name, len);
        e->fn = found;
        memset(&e->fnref, 0, sizeof e->fnref);
        if (found) objref_make(found, &e->fnref);
    }
    return found;
}

void call_pe(uintptr_t obj, uintptr_t fn, void *parms) {
    typedef void (*pe_t)(void *, void *, void *);
    pe_t pe = (pe_t)(*(uintptr_t **)obj)[E.pe_slot];
    pe((void *)obj, (void *)fn, parms);
}
