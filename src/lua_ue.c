/* Lua side, part 1: object handles, values, views, function calls. UE4SS-compatible, as far
 * as the pack needs it.
 *  - One handle per object incarnation (index + serial) in a C-side map with strong refs, swept a little each frame.
 *  - obj.key: methods by key address, then a (class, key address) cache: one probe for a property or function.
 *  - Names, strings and texts come back as Lua strings (cached for names and texts: repeats make no garbage).
 *  - Struct and array properties come back as live views (cached per address), struct returns as tables.
 *  - Missing members give the TrivialObject, null objects the invalid object, like UE4SS (the mod relies on both).
 * Everything here runs on the game thread. Every engine-to-Lua entry goes through rt_pcall. */
#include <stdio.h>
#include <stdlib.h>

#include "lua_int.h"

#define MT_OBJ "UObject"
#define MT_TRIVIAL "TrivialObject"
#define MT_STRUCT "UScriptStruct"
#define MT_ARRAY "TArray"
#define MT_MAP "TMap"
#define MT_PARAM "RemoteUnrealParam"
#define MT_WEAK "FWeakObjectPtr"
#define MT_SOFT "TSoftObjectPtrUserdata"
#define MT_BOX "LocalUnrealParam"
#define MT_PROPW "Property"
#define MT_FCLASS "FieldClass"
#define MT_ELEMT "FFW.ElementTable"

const void *g_mt_obj, *g_mt_param, *g_mt_struct, *g_mt_array, *g_mt_map;
static const void *g_mt_weak, *g_mt_soft, *g_mt_box, *g_mt_propw, *g_mt_fclass, *g_mt_trivial;
static int r_mt_obj = LUA_NOREF, r_mt_struct, r_mt_array, r_mt_map, r_mt_param, r_mt_weak, r_mt_soft, r_mt_box,
           r_mt_propw, r_mt_fclass, r_mt_elemt;
static int r_invalid = LUA_NOREF, r_trivial = LUA_NOREF;
static uint64_t g_calls, g_reads, g_writes;
static objref g_last; /* the object of the last obj.Func lookup: the context of a dot call */
static char g_err[512];

static void set_mt(lua_State *L, int ref) { lua_rawgeti(L, LUA_REGISTRYINDEX, ref); lua_setmetatable(L, -2); }
static const char *errf(const char *fmt, const char *a) { snprintf(g_err, sizeof g_err, fmt, a); return g_err; }

/* ============================================================== handles ==== */
/* object address -> handle. Strong refs: no weak table to rehash. A handle goes when the engine deletes
 * its object (lua_handle_gone); Lua then collects the userdata unless the mod still holds it. */
typedef struct { uintptr_t key; uint32_t index, serial; int ref; uint32_t kind; } hent;
static hent *g_h;
static uint32_t g_hcap, g_hn, g_hsweep;
static lua_State *g_L; /* for what runs without a state at hand (game thread only) */

static uint32_t kind_of(uintptr_t o) {
    uintptr_t c = uo_class(o);
    uint32_t k = 0;
    if (struct_is_child_of(c, E.cls_struct)) {
        k |= K_STRUCT;
        if (struct_is_child_of(c, E.cls_class)) k |= K_CLASS;
        else if (struct_is_child_of(c, E.cls_function)) k |= K_FUNCTION;
        else if (E.cls_scriptstruct && struct_is_child_of(c, E.cls_scriptstruct)) k |= K_SSTRUCT;
    } else if (E.cls_actor && struct_is_child_of(c, E.cls_actor)) k |= K_ACTOR;
    else if (E.cls_datatable && struct_is_child_of(c, E.cls_datatable)) k |= K_DATATABLE;
    else if (E.cls_enum && struct_is_child_of(c, E.cls_enum)) k |= K_ENUM;
    return k;
}
static hent *h_find(uintptr_t k) {
    uint32_t i, mask;
    if (!g_hcap) return NULL;
    mask = g_hcap - 1;
    for (i = hash_ptr(k) & mask; g_h[i].key; i = (i + 1) & mask)
        if (g_h[i].key == k) return &g_h[i];
    return NULL;
}
static hent *h_insert(uintptr_t k) {
    uint32_t i, mask;
    if ((g_hn + 1) * 2 > g_hcap) {
        hent *old = g_h;
        uint32_t oc = g_hcap, j;
        g_hcap = oc ? oc * 2 : 4096;
        g_h = (hent *)calloc(g_hcap, sizeof *g_h);
        if (!g_h) abort();
        for (j = 0; j < oc; j++)
            if (old[j].key) {
                for (i = hash_ptr(old[j].key) & (g_hcap - 1); g_h[i].key; i = (i + 1) & (g_hcap - 1)) {}
                g_h[i] = old[j];
            }
        free(old);
    }
    mask = g_hcap - 1;
    for (i = hash_ptr(k) & mask; g_h[i].key; i = (i + 1) & mask) {}
    g_h[i].key = k;
    g_hn++;
    return &g_h[i];
}
static void h_delete(hent *e) { /* backward-shift delete */
    uint32_t mask = g_hcap - 1, i = (uint32_t)(e - g_h), j;
    e->key = 0;
    g_hn--;
    for (j = (i + 1) & mask; g_h[j].key; j = (j + 1) & mask) {
        hent t = g_h[j];
        uint32_t s;
        g_h[j].key = 0;
        for (s = hash_ptr(t.key) & mask; g_h[s].key; s = (s + 1) & mask) {}
        g_h[s] = t;
    }
}
static int h_alive(const hent *e) {
    uintptr_t it;
    if (e->index >= obj_count()) return 0;
    it = item_of(e->index);
    return *(uintptr_t *)(it + ITEM_OBJ) == e->key && *(uint32_t *)(it + ITEM_SERIAL) == e->serial &&
           !(*(uint32_t *)(it + ITEM_FLAGS) & dead_iflags()) &&
           !(*(uint32_t *)(e->key + UO_FLAGS) & (RF_BEGINDESTROYED | RF_FINISHDESTROYED));
}
static void h_drop(hent *e) {
    luaL_unref(g_L, LUA_REGISTRYINDEX, e->ref);
    find_held(e->index, -1);
    h_delete(e);
}
void lua_push_invalid(lua_State *L) { lua_rawgeti(L, LUA_REGISTRYINDEX, r_invalid); }
void lua_push_trivial(lua_State *L) { lua_rawgeti(L, LUA_REGISTRYINDEX, r_trivial); }
void lua_push_obj(lua_State *L, uintptr_t o) {
    hent *e;
    uobj *u;
    int ref;
    if (!o) { lua_push_invalid(L); return; }
    e = h_find(o);
    if (e) {
        if (h_alive(e)) { lua_rawgeti(L, LUA_REGISTRYINDEX, e->ref); return; }
        h_drop(e); /* another incarnation at this address, or dying */
    }
    if (!obj_alive(o)) { lua_push_invalid(L); return; }
    u = (uobj *)lua_newuserdatauv(L, sizeof *u, 0);
    memset(u, 0, sizeof *u);
    set_mt(L, r_mt_obj);
    if (!objref_make(o, &u->r)) { lua_pop(L, 1); lua_push_invalid(L); return; }
    u->kind = kind_of(o);
    lua_pushvalue(L, -1);
    ref = luaL_ref(L, LUA_REGISTRYINDEX);
    e = h_insert(o);
    e->index = u->r.index;
    e->serial = u->r.serial;
    e->ref = ref;
    e->kind = u->kind;
    find_held(e->index, 1);
}
/* find_drain: the engine deleted o, from a slot with a handle. The entry can already belong to a new object at the same address: alive, it stays */
void lua_handle_gone(uintptr_t o) {
    hent *e = h_find(o);
    if (e && !h_alive(e)) h_drop(e);
}
void lua_handles_sweep(void) { /* only without the engine's listeners: 512 entries a frame */
    uint32_t n, k;
    if (find_listening() || !g_hcap) return;
    n = g_hcap < 512 ? g_hcap : 512;
    for (k = 0; k < n; k++) {
        hent *e = &g_h[g_hsweep++ & (g_hcap - 1)];
        if (e->key && !h_alive(e)) h_drop(e);
    }
}
static inline uobj *test_obj(lua_State *L, int i) { return (uobj *)lua_test_mt(L, i, g_mt_obj); }
uintptr_t lua_to_obj(lua_State *L, int i) { uobj *u = test_obj(L, i); return u ? objref_get(&u->r) : 0; }

/* ================================================================ names ==== */
/* FName -> its Lua string, direct-mapped. The pool only appends: nothing to invalidate. */
#define NC_SLOTS 4096u
static uint64_t g_nc_key[NC_SLOTS];
static int g_nc_ref[NC_SLOTS];
void lua_push_name(lua_State *L, FName n) {
    uint64_t key = (((uint64_t)n.num << 32) | n.cmp) + 1;
    uint32_t s = (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> 52) & (NC_SLOTS - 1);
    char b[1100];
    int k;
    if (g_nc_key[s] == key) { lua_rawgeti(L, LUA_REGISTRYINDEX, g_nc_ref[s]); return; }
    k = name_to_utf8(n, b, sizeof b);
    lua_pushlstring(L, b, (size_t)k);
    lua_pushvalue(L, -1);
    if (!g_nc_ref[s]) g_nc_ref[s] = luaL_ref(L, LUA_REGISTRYINDEX);
    else lua_rawseti(L, LUA_REGISTRYINDEX, g_nc_ref[s]);
    g_nc_key[s] = key;
}
static FName name_of_lua(lua_State *L, int i, int add) { /* string (or number) -> FName; cmp ~0 when unknown */
    size_t n;
    const char *s = lua_tolstring(L, i, &n);
    FName z = {0xFFFFFFFFu, 0};
    if (!s) return z;
    return name_find(s, n, add);
}

/* ============================================================== strings ==== */
static void push_fstring(lua_State *L, const FString *s) {
    char buf[1024], *out = buf;
    int32_t n = s->num > 0 ? s->num - 1 : 0, i, k = 0;
    size_t cap = sizeof buf;
    if (!s->data || n <= 0) { lua_pushliteral(L, ""); return; }
    if ((size_t)n * 3 + 1 > cap) { cap = (size_t)n * 3 + 1; out = (char *)malloc(cap); if (!out) { lua_pushliteral(L, ""); return; } }
    for (i = 0; i < n; i++) {
        uint32_t c = s->data[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n) c = 0x10000 + ((c - 0xD800) << 10) + (s->data[++i] - 0xDC00);
        if (c < 0x80) out[k++] = (char)c;
        else if (c < 0x800) { out[k++] = (char)(0xC0 | c >> 6); out[k++] = (char)(0x80 | (c & 63)); }
        else if (c < 0x10000) { out[k++] = (char)(0xE0 | c >> 12); out[k++] = (char)(0x80 | ((c >> 6) & 63)); out[k++] = (char)(0x80 | (c & 63)); }
        else { out[k++] = (char)(0xF0 | c >> 18); out[k++] = (char)(0x80 | ((c >> 12) & 63)); out[k++] = (char)(0x80 | ((c >> 6) & 63)); out[k++] = (char)(0x80 | (c & 63)); }
    }
    lua_pushlstring(L, out, (size_t)k);
    if (out != buf) free(out);
}
/* UTF-8 -> an engine-allocated FString (the engine may free or grow it later) */
static int make_fstring(FString *s, const char *u, size_t n) {
    uint16_t *w;
    int k;
    s->data = NULL;
    s->num = s->max = 0;
    if (!n) return 1;
    if (!gm_ready()) return 0;
    w = (uint16_t *)gm_malloc((n + 1) * 2, 0);
    if (!w) return 0;
    k = utf8_to_utf16(u, n, w, n + 1);
    if (k < 0) { gm_free(w); return 0; }
    w[k++] = 0;
    s->data = w;
    s->num = s->max = k;
    return 1;
}
static int fstring_eq_ci(const FString *a, const FString *b) { /* TMap<FString,...> keys compare case-insensitively */
    int32_t n = a->num > 0 ? a->num - 1 : 0, m = b->num > 0 ? b->num - 1 : 0, i;
    if (n != m) return 0;
    for (i = 0; i < n; i++) {
        uint16_t x = a->data[i], y = b->data[i];
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return 0;
    }
    return 1;
}

/* ================================================================ texts ==== */
/* FText -> string, cached by text data pointer. Each slot holds a copy of the FText (a reference), so the pointer
 * can't be freed and reused while it's a key. */
#define TCO_SLOTS 256u
static struct { uintptr_t key; uint8_t ft[16]; int ref; } g_tco[TCO_SLOTS];
static void push_text(lua_State *L, const void *ft) {
    uintptr_t d = text_data(ft);
    uint32_t s;
    char b[4096];
    int k;
    if (!d || !text_ready()) { lua_pushliteral(L, ""); return; }
    s = hash_ptr(d) & (TCO_SLOTS - 1);
    if (g_tco[s].key == d) { lua_rawgeti(L, LUA_REGISTRYINDEX, g_tco[s].ref); return; }
    k = text_to_utf8(ft, b, sizeof b);
    lua_pushlstring(L, b, k > 0 ? (size_t)k : 0);
    if (g_tco[s].key) text_release(g_tco[s].ft);
    text_copy(g_tco[s].ft, ft);
    g_tco[s].key = d;
    lua_pushvalue(L, -1);
    if (!g_tco[s].ref) g_tco[s].ref = luaL_ref(L, LUA_REGISTRYINDEX);
    else lua_rawseti(L, LUA_REGISTRYINDEX, g_tco[s].ref);
}
/* string -> FText, cached by content: SetText with the same string hands the widget the same text data, so Slate
 * sees an identical text and skips the relayout (FText::IdenticalTo). dst is raw memory: copy-constructed. */
#define TCI_SLOTS 512u
static struct { uint32_t h, len; char *s; uint8_t ft[16]; uint8_t used; } g_tci[TCI_SLOTS];
static void text_from_lua(const char *s, size_t n, void *dst) {
    uint32_t h = hash_str(s, n);
    uint32_t slot = h & (TCI_SLOTS - 1);
    if (g_tci[slot].used && g_tci[slot].h == h && g_tci[slot].len == n && !memcmp(g_tci[slot].s, s, n)) {
        text_copy(dst, g_tci[slot].ft);
        return;
    }
    if (n > 2048) { text_from_utf8(dst, s, n); return; }
    if (g_tci[slot].used) { text_release(g_tci[slot].ft); free(g_tci[slot].s); g_tci[slot].used = 0; }
    g_tci[slot].s = (char *)malloc(n + 1);
    if (!g_tci[slot].s) { text_from_utf8(dst, s, n); return; }
    memcpy(g_tci[slot].s, s, n);
    g_tci[slot].h = h;
    g_tci[slot].len = (uint32_t)n;
    text_from_utf8(g_tci[slot].ft, s, n);
    g_tci[slot].used = 1;
    text_copy(dst, g_tci[slot].ft);
}

/* ===================================================== struct descriptors ==== */
/* Per UScriptStruct: its fields (own and inherited) with their name strings kept in the registry, built once and
 * checked by the struct's weak ref. */
typedef struct { const prop *p; int nameref; } sfield_d;
typedef struct { objref ref; int n, owns, texts; sfield_d f[]; } sdesc;
static pmap g_sdesc;
static const sdesc *sdesc_of(lua_State *L, uintptr_t st) {
    sdesc *d = (sdesc *)pmap_get(&g_sdesc, st);
    uintptr_t s, f;
    int n = 0, depth, i;
    if (d && objref_get(&d->ref) == st) return d;
    if (d) { /* another struct at this address now */
        for (i = 0; i < d->n; i++) luaL_unref(L, LUA_REGISTRYINDEX, d->f[i].nameref);
        pmap_del(&g_sdesc, st);
        free(d);
    }
    for (s = st, depth = 0; s && depth < 16; s = *(uintptr_t *)(s + US_SUPER), depth++)
        for (f = *(uintptr_t *)(s + US_CPROPS); f; f = *(uintptr_t *)(f + FF_NEXT)) n++;
    d = (sdesc *)calloc(1, sizeof *d + (size_t)n * sizeof d->f[0]);
    if (!d) return NULL;
    for (s = st, depth = 0; s && depth < 16; s = *(uintptr_t *)(s + US_SUPER), depth++)
        for (f = *(uintptr_t *)(s + US_CPROPS); f; f = *(uintptr_t *)(f + FF_NEXT)) {
            const prop *p = prop_of_field(f);
            if (!p || d->n >= n) continue;
            lua_push_name(L, p->name);
            d->f[d->n].p = p;
            d->f[d->n].nameref = luaL_ref(L, LUA_REGISTRYINDEX);
            if (p->kind == PK_STR || p->kind == PK_TEXT || p->kind == PK_ARRAY || p->kind == PK_MAP || p->kind == PK_SET)
                d->owns = 1;
            if (p->kind == PK_TEXT) d->texts = 1;
            if (p->kind == PK_STRUCT && p->x0 && p->x0 != st) {
                const sdesc *in = sdesc_of(L, p->x0);
                if (!in || in->owns) d->owns = 1;
                if (!in || in->texts) d->texts = 1;
            }
            d->n++;
        }
    objref_make(st, &d->ref);
    pmap_put(&g_sdesc, st, d);
    return d;
}

/* ========================================================= value lifetime ==== */
/* The engine's own InitializeValue / CopyCompleteValue / DestroyValue when its property code passed its checks
 * (handles every type, non-reflected members included). Otherwise ours, which covers the reflected kinds. */
static void our_init_texts(const prop *p, uintptr_t a) {
    uint32_t d, dims = p->dim ? p->dim : 1;
    for (d = 0; d < dims; d++, a += p->size) {
        if (p->kind == PK_TEXT) { if (text_ready()) text_from_utf8((void *)a, "", 0); }
        else if (p->kind == PK_STRUCT && p->x0) {
            const sdesc *sd = sdesc_of(g_L, p->x0);
            int i;
            if (sd && sd->texts)
                for (i = 0; i < sd->n; i++) our_init_texts(sd->f[i].p, a + sd->f[i].p->offset);
        }
    }
}
void val_init(const prop *p, uintptr_t a) {
    size_t n = (size_t)p->size * (p->dim ? p->dim : 1);
    if (propv_ready()) {
        if (p->zeroctor) memset((void *)a, 0, n);
        else propv_init(p->fp, a);
        return;
    }
    memset((void *)a, 0, n);
    our_init_texts(p, a); /* an FText must never be zero */
}
static void our_destroy(const prop *p, uintptr_t a) {
    uint32_t d, dims = p->dim ? p->dim : 1;
    for (d = 0; d < dims; d++, a += p->size) {
        switch (p->kind) {
        case PK_STR: { FString *s = (FString *)a; if (s->data && gm_ready()) gm_free(s->data); s->data = NULL; s->num = s->max = 0; break; }
        case PK_TEXT: if (text_ready() && text_data((void *)a)) text_release((void *)a); break;
        case PK_ARRAY: {
            TArray *t = (TArray *)a;
            int32_t i;
            if (t->data && p->inner && p->inner->kind != PK_BOOL && !p->inner->nodtor)
                for (i = 0; i < t->num; i++) our_destroy(p->inner, (uintptr_t)t->data + (uintptr_t)i * p->inner->size);
            if (t->data && gm_ready()) gm_free(t->data);
            t->data = NULL;
            t->num = t->max = 0;
            break;
        }
        case PK_STRUCT: {
            const sdesc *sd = p->x0 ? sdesc_of(g_L, p->x0) : NULL;
            int i;
            if (sd && sd->owns)
                for (i = 0; i < sd->n; i++) if (!sd->f[i].p->nodtor) our_destroy(sd->f[i].p, a + sd->f[i].p->offset);
            break;
        }
        default: break; /* maps, sets, soft pointers: left as they are without the engine's code (a leak, never a crash) */
        }
    }
}
void val_destroy(const prop *p, uintptr_t a) {
    if (p->nodtor) return;
    if (propv_ready()) { propv_destroy(p->fp, a); return; }
    our_destroy(p, a);
}
static const char *our_copy(const prop *p, uintptr_t dst, uintptr_t src);
static const char *our_copy_one(const prop *p, uintptr_t dst, uintptr_t src) {
    switch (p->kind) {
    case PK_BOOL: { uint8_t *b = (uint8_t *)(dst + p->booloff); *b = (uint8_t)((*b & ~p->boolmask) | (*(uint8_t *)(src + p->booloff) & p->boolmask)); return NULL; }
    case PK_STR: {
        const FString *s = (const FString *)src;
        FString *d = (FString *)dst, nw = {NULL, 0, 0};
        if (s->data && s->num > 0) {
            if (!gm_ready() || !(nw.data = (uint16_t *)gm_malloc((size_t)s->num * 2, 0))) return "engine allocator not ready";
            memcpy(nw.data, s->data, (size_t)s->num * 2);
            nw.num = nw.max = s->num;
        }
        if (d->data && gm_ready()) gm_free(d->data);
        *d = nw;
        return NULL;
    }
    case PK_TEXT:
        if (!text_ready()) return "texts aren't available on this build";
        if (text_data((void *)dst)) text_release((void *)dst);
        if (text_data((void *)src)) text_copy((void *)dst, (const void *)src);
        else text_from_utf8((void *)dst, "", 0);
        return NULL;
    case PK_ARRAY: {
        const TArray *s = (const TArray *)src;
        TArray *d = (TArray *)dst;
        const prop *in = p->inner;
        int32_t i;
        if (!in) return "array without an element type";
        our_destroy(p, dst);
        if (s->num > 0 && s->data) {
            d->data = gm_ready() ? gm_realloc(NULL, (size_t)s->num * in->size, 0) : NULL;
            if (!d->data) return "engine allocator not ready";
            d->max = d->num = s->num;
            for (i = 0; i < s->num; i++) {
                const char *e;
                uintptr_t de = (uintptr_t)d->data + (uintptr_t)i * in->size;
                memset((void *)de, 0, in->size);
                our_init_texts(in, de);
                if ((e = our_copy(in, de, (uintptr_t)s->data + (uintptr_t)i * in->size)) != NULL) return e;
            }
        }
        return NULL;
    }
    case PK_STRUCT: {
        const sdesc *sd = p->x0 ? sdesc_of(g_L, p->x0) : NULL;
        int i;
        if (!sd) return "struct without a description";
        if (!sd->owns) { memcpy((void *)dst, (const void *)src, p->size); return NULL; }
        for (i = 0; i < sd->n; i++) {
            const char *e = our_copy(sd->f[i].p, dst + sd->f[i].p->offset, src + sd->f[i].p->offset);
            if (e) return e;
        }
        return NULL;
    }
    case PK_MAP: case PK_SET: case PK_SOFTOBJ: case PK_SOFTCLASS: case PK_MCDELEGATE: case PK_FIELDPATH: case PK_OTHER:
        return errf("copying %s values needs the engine's property code (off on this build)", pkind_name(p->kind));
    default: memcpy((void *)dst, (const void *)src, p->size); return NULL;
    }
}
static const char *our_copy(const prop *p, uintptr_t dst, uintptr_t src) {
    uint32_t d, dims = p->dim ? p->dim : 1;
    for (d = 0; d < dims; d++) {
        const char *e = our_copy_one(p, dst + (uintptr_t)d * p->size, src + (uintptr_t)d * p->size);
        if (e) return e;
    }
    return NULL;
}
const char *val_copy(const prop *p, uintptr_t dst, uintptr_t src) {
    if (dst == src) return NULL;
    if (propv_ready() && p->kind != PK_BOOL) {
        if (p->pod) memcpy((void *)dst, (const void *)src, (size_t)p->size * (p->dim ? p->dim : 1));
        else propv_copy(p->fp, dst, src);
        return NULL;
    }
    return our_copy(p, dst, src);
}
static uint32_t prop_align(const prop *p) {
    switch (p->kind) {
    case PK_BOOL: case PK_I8: case PK_U8: return 1;
    case PK_I16: case PK_U16: return 2;
    case PK_I32: case PK_U32: case PK_F32: case PK_NAME: case PK_WEAKOBJ: return 4;
    case PK_ENUM: return p->enumsize ? p->enumsize : 1;
    case PK_STRUCT: {
        /* UStruct::MinAlignment is an int16 on this engine (UE 5.8), StructStateFlags right after it. Read as
         * 32 bits it gave 0x10004 = 65540 with a flag set, and growing an array of structs asked the engine allocator for
         * that alignment: a fatal error (FMallocBinned3 "alignment was too large for OS"; the pack's weapon skins load).
         * Anything but a power of two up to 4096 falls back to 8. */
        uint32_t a = p->x0 ? (uint32_t)*(const uint16_t *)(p->x0 + US_MINALIGN) : 8;
        if (a == 0 || (a & (a - 1)) || a > 4096) a = 8;
        return a;
    }
    default: return 8;
    }
}

/* ================================================================= views ==== */
/* A struct, array or map in someone's memory. owner set: every access checks the owner is still alive. ELEM: a
 * struct element of an array, found again by index on each access (the array may have moved its storage). */
enum { VM_DIRECT, VM_ELEM };
typedef struct { objref owner; uintptr_t addr, st; const prop *p; int32_t idx; uint8_t mode; } uview;
static uintptr_t view_addr(const uview *v) {
    if (v->owner.ptr && !objref_get(&v->owner)) return 0;
    if (v->mode == VM_ELEM) {
        const TArray *t = (const TArray *)v->addr;
        if (v->idx < 0 || v->idx >= t->num || !t->data) return 0;
        return (uintptr_t)t->data + (uintptr_t)v->idx * v->p->size;
    }
    return v->addr;
}
/* One view userdata per (where, what), reused: reading obj.Brush every frame makes no garbage. */
#define VC_SLOTS 2048u
static struct { uintptr_t addr, st; const prop *p; uintptr_t optr; uint32_t oser; int32_t idx; uint8_t mode, kind; int ref; } g_vc[VC_SLOTS];
static void push_view(lua_State *L, int kind, const objref *owner, uintptr_t addr, uintptr_t st, const prop *p, int32_t idx, int mode) {
    uintptr_t optr = owner ? owner->ptr : 0;
    uint32_t oser = owner ? owner->serial : 0;
    uint32_t s = (uint32_t)(((addr ^ (st * 31u) ^ ((uintptr_t)p * 17u) ^ ((uintptr_t)(uint32_t)idx * 0x9E3779B9u)) * 0x9E3779B97F4A7C15ull) >> 40) & (VC_SLOTS - 1);
    uview *v;
    if (g_vc[s].ref && g_vc[s].addr == addr && g_vc[s].st == st && g_vc[s].p == p && g_vc[s].idx == idx &&
        g_vc[s].mode == mode && g_vc[s].kind == kind && g_vc[s].optr == optr && g_vc[s].oser == oser) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, g_vc[s].ref);
        return;
    }
    v = (uview *)lua_newuserdatauv(L, sizeof *v, 0);
    memset(v, 0, sizeof *v);
    if (owner) v->owner = *owner;
    v->addr = addr;
    v->st = st;
    v->p = p;
    v->idx = idx;
    v->mode = (uint8_t)mode;
    set_mt(L, kind == 0 ? r_mt_struct : kind == 1 ? r_mt_array : r_mt_map);
    lua_pushvalue(L, -1);
    if (!g_vc[s].ref) g_vc[s].ref = luaL_ref(L, LUA_REGISTRYINDEX);
    else lua_rawseti(L, LUA_REGISTRYINDEX, g_vc[s].ref);
    g_vc[s].addr = addr; g_vc[s].st = st; g_vc[s].p = p; g_vc[s].idx = idx;
    g_vc[s].mode = (uint8_t)mode; g_vc[s].kind = (uint8_t)kind; g_vc[s].optr = optr; g_vc[s].oser = oser;
}
#define VK_STRUCT 0
#define VK_ARRAY 1
#define VK_MAP 2

/* ======================================================= small userdata ==== */
uparam *lua_new_param(lua_State *L) {
    uparam *w = (uparam *)lua_newuserdatauv(L, sizeof *w, 0);
    memset(w, 0, sizeof *w);
    set_mt(L, r_mt_param);
    return w;
}
static void push_weak(lua_State *L, int32_t idx, int32_t ser) {
    objref *r = (objref *)lua_newuserdatauv(L, sizeof *r, 0);
    uintptr_t o = 0;
    memset(r, 0, sizeof *r);
    if (idx >= 0 && (uint32_t)idx < obj_count() && ser) {
        uintptr_t it = item_of((uint32_t)idx);
        if (*(int32_t *)(it + ITEM_SERIAL) == ser) o = *(uintptr_t *)(it + ITEM_OBJ);
    }
    if (o) { r->ptr = o; r->index = (uint32_t)idx; r->serial = (uint32_t)ser; }
    set_mt(L, r_mt_weak);
}
typedef struct { int32_t idx, ser; FName pkg, asset; } usoft;
static void push_soft(lua_State *L, uintptr_t a) {
    usoft *s = (usoft *)lua_newuserdatauv(L, sizeof *s, 0);
    s->idx = *(int32_t *)a;     /* TPersistentObjectPtr: FWeakObjectPtr first */
    s->ser = *(int32_t *)(a + 4);
    s->pkg = *(FName *)(a + 8); /* FSoftObjectPath: FTopLevelAssetPath {PackageName, AssetName}, SubPathString */
    s->asset = *(FName *)(a + 16);
    set_mt(L, r_mt_soft);
}
static void push_box(lua_State *L) { /* the value on top becomes a box's user value */
    lua_newuserdatauv(L, 1, 1);
    set_mt(L, r_mt_box);
    lua_insert(L, -2);
    lua_setiuservalue(L, -2, 1);
}

/* ============================================================ Get / Local ==== */
static void push_enum(lua_State *L, uintptr_t a, const prop *p) {
    int k = p->inner ? p->inner->kind : PK_U8;
    switch (k) {
    case PK_I8: lua_pushinteger(L, *(int8_t *)a); break;
    case PK_I16: lua_pushinteger(L, *(int16_t *)a); break;
    case PK_U16: lua_pushinteger(L, *(uint16_t *)a); break;
    case PK_I32: lua_pushinteger(L, *(int32_t *)a); break;
    case PK_U32: lua_pushinteger(L, *(uint32_t *)a); break;
    case PK_I64: case PK_U64: lua_pushinteger(L, *(int64_t *)a); break;
    default: lua_pushinteger(L, *(uint8_t *)a); break;
    }
}
static int push_scalar(lua_State *L, uintptr_t a, const prop *p) { /* 1 if p is a plain number or bool */
    switch (p->kind) {
    case PK_BOOL: lua_pushboolean(L, (*(uint8_t *)(a + p->booloff) & p->boolmask) != 0); return 1;
    case PK_I8: lua_pushinteger(L, *(int8_t *)a); return 1;
    case PK_U8: lua_pushinteger(L, *(uint8_t *)a); return 1;
    case PK_I16: lua_pushinteger(L, *(int16_t *)a); return 1;
    case PK_U16: lua_pushinteger(L, *(uint16_t *)a); return 1;
    case PK_I32: lua_pushinteger(L, *(int32_t *)a); return 1;
    case PK_U32: lua_pushinteger(L, *(uint32_t *)a); return 1;
    case PK_I64: case PK_U64: lua_pushinteger(L, *(int64_t *)a); return 1;
    case PK_F32: lua_pushnumber(L, *(float *)a); return 1;
    case PK_F64: lua_pushnumber(L, *(double *)a); return 1;
    case PK_ENUM: push_enum(L, a, p); return 1;
    default: return 0;
    }
}
static void push_delegate(lua_State *L, uintptr_t a) { /* FScriptDelegate {FWeakObjectPtr Object; FName FunctionName} */
    int32_t idx = *(int32_t *)a, ser = *(int32_t *)(a + 4);
    uintptr_t o = 0;
    if (idx >= 0 && (uint32_t)idx < obj_count() && ser) {
        uintptr_t it = item_of((uint32_t)idx);
        if (*(int32_t *)(it + ITEM_SERIAL) == ser) o = *(uintptr_t *)(it + ITEM_OBJ);
    }
    lua_createtable(L, 0, 2);
    lua_push_obj(L, o && obj_alive(o) ? o : 0);
    lua_setfield(L, -2, "Object");
    lua_push_name(L, *(FName *)(a + 8));
    lua_setfield(L, -2, "FunctionName");
}
static void unsupported(lua_State *L, const prop *p) {
    char nb[64];
    name_to_utf8(*(FName *)(p->fc + FFC_NAME), nb, sizeof nb);
    luaL_error(L, "[handle_unreal_property_value] Tried accessing unreal property without a registered handler. "
                  "Property type '%s' not supported.", nb);
}
void lua_push_get(lua_State *L, uintptr_t a, const prop *p, const objref *owner) {
    if (push_scalar(L, a, p)) return;
    switch (p->kind) {
    case PK_NAME: lua_push_name(L, *(FName *)a); break;
    case PK_STR: push_fstring(L, (const FString *)a); break;
    case PK_TEXT: push_text(L, (const void *)a); break;
    case PK_OBJ: case PK_CLASS: case PK_INTERFACE: lua_push_obj(L, *(uintptr_t *)a); break;
    case PK_WEAKOBJ: push_weak(L, *(int32_t *)a, *(int32_t *)(a + 4)); break;
    case PK_SOFTOBJ: case PK_SOFTCLASS: push_soft(L, a); break;
    case PK_STRUCT: push_view(L, VK_STRUCT, owner, a, p->x0, NULL, 0, VM_DIRECT); break;
    case PK_ARRAY: push_view(L, VK_ARRAY, owner, a, 0, p, 0, VM_DIRECT); break;
    case PK_MAP: push_view(L, VK_MAP, owner, a, 0, p, 0, VM_DIRECT); break;
    case PK_DELEGATE: push_delegate(L, a); break;
    case PK_SET: case PK_MCDELEGATE: lua_pushnil(L); break; /* never used by the pack */
    default: unsupported(L, p);
    }
}
static void push_struct_table(lua_State *L, uintptr_t a, uintptr_t st, int elem) {
    const sdesc *d = sdesc_of(L, st);
    int i;
    luaL_checkstack(L, 4, NULL);
    lua_createtable(L, 0, d ? d->n : 0);
    if (d)
        for (i = 0; i < d->n; i++) {
            const prop *fp = d->f[i].p;
            if (fp->kind == PK_OTHER || fp->kind == PK_FIELDPATH) continue; /* unsupported fields are skipped (UE4SS) */
            lua_rawgeti(L, LUA_REGISTRYINDEX, d->f[i].nameref);
            lua_push_local(L, a + fp->offset, fp, 0);
            lua_rawset(L, -3);
        }
    if (elem) set_mt(L, r_mt_elemt); /* el:get() gives the table itself */
}
static void push_array_table(lua_State *L, uintptr_t a, const prop *ap) {
    const TArray *t = (const TArray *)a;
    int32_t i;
    luaL_checkstack(L, 4, NULL);
    lua_createtable(L, t->num > 0 ? t->num : 0, 0);
    if (!ap->inner || !t->data) return;
    for (i = 0; i < t->num; i++) {
        lua_push_local(L, (uintptr_t)t->data + (uintptr_t)i * ap->inner->size, ap->inner, 1);
        lua_rawseti(L, -2, i + 1);
    }
}
/* TMap storage (UE 5.8): TSparseArray {TArray Data; TBitArray AllocationFlags (inline 4 x u32, secondary ptr,
 * NumBits, MaxBits); FirstFreeIndex; NumFreeIndices} then the hash; elements are {key, value, HashNextId,
 * HashIndex} laid out like FScriptMap::GetScriptLayout. */
typedef struct { uint32_t voff, stride; } maplay;
static maplay map_layout(const prop *mp) { /* the engine's FScriptMapLayout in the FMapProperty, else computed the same way */
    maplay m;
    uint32_t ka, va, pa, pairsz, hn, ea;
    m.voff = *(uint32_t *)(mp->fp + 0x80);    /* ValueOffset */
    m.stride = *(uint32_t *)(mp->fp + 0x94);  /* SparseArrayLayout.Size */
    if (m.stride && m.voff && m.stride < 0x10000 && m.voff < m.stride) return m;
    ka = prop_align(mp->inner); va = prop_align(mp->inner2); pa = ka > va ? ka : va;
    m.voff = (mp->inner->size + va - 1) / va * va;
    pairsz = (m.voff + mp->inner2->size + pa - 1) / pa * pa;
    hn = (pairsz + 3) & ~3u;
    ea = pa > 4 ? pa : 4;
    m.stride = (hn + 8 + ea - 1) / ea * ea;
    if (m.stride < 8) m.stride = 8;
    return m;
}
static int map_slot_used(uintptr_t map, int32_t i) {
    uintptr_t sec = *(uintptr_t *)(map + 32);
    const uint32_t *bits = sec ? (const uint32_t *)sec : (const uint32_t *)(map + 16);
    return (bits[i >> 5] >> (i & 31)) & 1;
}
static int32_t map_count(uintptr_t map) { return ((TArray *)map)->num - *(int32_t *)(map + 52); }
static void push_map_table(lua_State *L, uintptr_t a, const prop *mp) {
    const TArray *d = (const TArray *)a;
    maplay ml;
    int32_t i;
    luaL_checkstack(L, 4, NULL);
    lua_newtable(L);
    if (!mp->inner || !mp->inner2 || !d->data) return;
    ml = map_layout(mp);
    for (i = 0; i < d->num; i++) {
        uintptr_t e;
        if (!map_slot_used(a, i)) continue;
        e = (uintptr_t)d->data + (uintptr_t)i * ml.stride;
        lua_push_local(L, e, mp->inner, 0);
        lua_push_local(L, e + ml.voff, mp->inner2, 0);
        lua_rawset(L, -3);
    }
}
void lua_push_local(lua_State *L, uintptr_t a, const prop *p, int elem) {
    if (push_scalar(L, a, p)) { if (elem) push_box(L); return; }
    switch (p->kind) {
    case PK_STRUCT: push_struct_table(L, a, p->x0, elem); break;
    case PK_ARRAY: push_array_table(L, a, p); break;
    case PK_MAP: push_map_table(L, a, p); break;
    default: lua_push_get(L, a, p, NULL); break; /* objects, names, strings, texts, weak and soft pointers */
    }
}

/* ===================================================================== Set ==== */
static const char *set_struct_table(lua_State *L, uintptr_t a, uintptr_t st, int i) {
    const sdesc *d = sdesc_of(L, st);
    int k;
    if (!d) return "struct without a description";
    luaL_checkstack(L, 4, NULL);
    for (k = 0; k < d->n; k++) {
        const char *e = NULL;
        lua_rawgeti(L, LUA_REGISTRYINDEX, d->f[k].nameref);
        if (lua_rawget(L, i) != LUA_TNIL) e = lua_set_value(L, a + d->f[k].p->offset, d->f[k].p, lua_gettop(L));
        lua_pop(L, 1);
        if (e) return e;
    }
    return NULL;
}
static const char *arr_resize(TArray *t, const prop *in, int32_t n) {
    if (n > t->max) {
        int32_t nm = t->max + t->max / 2;
        uint32_t al = prop_align(in);
        void *nd;
        if (nm < n) nm = n;
        if (nm < 4) nm = 4;
        if (!gm_ready()) return "engine allocator not ready";
        nd = gm_realloc(t->data, (size_t)nm * in->size, al > 16 && al <= 4096 && !(al & (al - 1)) ? al : 0); /* (0: the engine's default) */
        if (!nd) return "out of engine memory";
        t->data = nd;
        t->max = nm;
    }
    while (t->num < n) { val_init(in, (uintptr_t)t->data + (uintptr_t)t->num * in->size); t->num++; }
    return NULL;
}
static void arr_empty(TArray *t, const prop *in) {
    int32_t i;
    if (t->data && in && !in->nodtor)
        for (i = 0; i < t->num; i++) val_destroy(in, (uintptr_t)t->data + (uintptr_t)i * in->size);
    if (t->data && gm_ready()) gm_free(t->data);
    t->data = NULL;
    t->num = t->max = 0;
}
static const char *set_array_from(lua_State *L, TArray *t, const prop *ap, int i) {
    const prop *in = ap->inner;
    uview *v;
    int32_t n, k;
    const char *e;
    if (!in) return "array without an element type";
    if (lua_isnil(L, i)) { arr_empty(t, in); return NULL; }
    if ((v = (uview *)lua_test_mt(L, i, g_mt_array)) != NULL) {
        uintptr_t sa = view_addr(v);
        const TArray *s;
        if (!sa) return "the source array's owner is gone";
        if (!v->p->inner || v->p->inner->fc != in->fc || v->p->inner->size != in->size) return "the arrays hold different types";
        s = (const TArray *)sa;
        if (s == t) return NULL;
        arr_empty(t, in);
        if ((e = arr_resize(t, in, s->num)) != NULL) return e;
        for (k = 0; k < s->num; k++)
            if ((e = val_copy(in, (uintptr_t)t->data + (uintptr_t)k * in->size, (uintptr_t)s->data + (uintptr_t)k * in->size)) != NULL) return e;
        return NULL;
    }
    if (!lua_istable(L, i)) return "Parameter must be of type 'ArrayProperty' or table";
    n = (int32_t)lua_rawlen(L, i);
    arr_empty(t, in);
    if ((e = arr_resize(t, in, n)) != NULL) return e;
    luaL_checkstack(L, 2, NULL);
    for (k = 0; k < n; k++) {
        lua_rawgeti(L, i, k + 1);
        e = lua_set_value(L, (uintptr_t)t->data + (uintptr_t)k * in->size, in, lua_gettop(L));
        lua_pop(L, 1);
        if (e) return e;
    }
    return NULL;
}
static const char *map_set_from(lua_State *L, uintptr_t map, const prop *mp, int i);
/* UE4SS writes any object into an object property. Refusing other classes broke the pack's map markers
 * (a UImage into the map's pingableObjects keys, which the game declares for another widget class): now allowed like
 * UE4SS, noted once per property and class (32 notes at most). Non-objects and non-classes are still refused. */
static void wrong_class_note(const prop *p, uintptr_t cls, uintptr_t want) { /* cls: the object's class, or the class written */
    static pmap seen;
    static int notes;
    uintptr_t k = (p->fp ^ (cls * 0x9E3779B1u)) | 1;
    char pn[96], cn[96], wn[96];
    if (notes >= 32 || pmap_get(&seen, k)) return;
    pmap_put(&seen, k, (void *)1);
    notes++;
    name_to_utf8(p->name, pn, sizeof pn);
    name_to_utf8(uo_name(cls), cn, sizeof cn);
    name_to_utf8(uo_name(want), wn, sizeof wn);
    rt_log("note: a %s written into %s, which is declared for %s (allowed, like UE4SS)", cn, pn, wn);
}
const char *lua_set_value(lua_State *L, uintptr_t a, const prop *p, int i) {
    int t;
    i = lua_absindex(L, i);
    t = lua_type(L, i);
    switch (p->kind) {
    case PK_BOOL: {
        uint8_t *b = (uint8_t *)(a + p->booloff);
        *b = (uint8_t)((*b & ~p->boolmask) | (lua_toboolean(L, i) ? p->boolset : 0));
        return NULL;
    }
    case PK_I8: case PK_U8: case PK_I16: case PK_U16: case PK_I32: case PK_U32: case PK_I64: case PK_U64: case PK_ENUM: {
        int isnum;
        lua_Integer v = lua_tointegerx(L, i, &isnum); /* UE4SS: 1.5 or a non-number gives 0, no error */
        uint32_t sz = p->kind == PK_ENUM ? p->enumsize : p->size;
        if (!isnum) v = 0;
        if (sz == 1) *(uint8_t *)a = (uint8_t)v;
        else if (sz == 2) *(uint16_t *)a = (uint16_t)v;
        else if (sz == 4) *(uint32_t *)a = (uint32_t)v;
        else *(int64_t *)a = (int64_t)v;
        return NULL;
    }
    case PK_F32: *(float *)a = (float)lua_tonumberx(L, i, NULL); return NULL;
    case PK_F64: *(double *)a = lua_tonumberx(L, i, NULL); return NULL;
    case PK_NAME: {
        FName n;
        if (t != LUA_TSTRING && t != LUA_TNUMBER) return "a name property needs a string (or FName)";
        n = name_of_lua(L, i, 1);
        if (n.cmp == 0xFFFFFFFFu) n.cmp = n.num = 0;
        *(FName *)a = n;
        return NULL;
    }
    case PK_STR: {
        size_t n;
        const char *s;
        FString nw;
        if (t != LUA_TSTRING && t != LUA_TNUMBER) return "StrProperty can only be set to a string or FString";
        s = lua_tolstring(L, i, &n);
        if (!make_fstring(&nw, s, n)) return "engine allocator not ready for strings";
        if (((FString *)a)->data && gm_ready()) gm_free(((FString *)a)->data);
        *(FString *)a = nw;
        return NULL;
    }
    case PK_TEXT: {
        size_t n;
        const char *s;
        if (t != LUA_TSTRING && t != LUA_TNUMBER) return "a text property needs a string (or FText)";
        if (!text_ready()) return "texts aren't available on this build";
        s = lua_tolstring(L, i, &n);
        if (text_data((void *)a)) text_release((void *)a);
        text_from_lua(s, n, (void *)a);
        return NULL;
    }
    case PK_OBJ: case PK_INTERFACE: {
        uintptr_t o = 0;
        if (t == LUA_TUSERDATA) {
            uobj *u = test_obj(L, i);
            if (u) o = objref_get(&u->r);
            else if (!lua_test_mt(L, i, g_mt_trivial)) return "Value must be UObject or nil";
        } else if (t != LUA_TNIL) return "Value must be UObject or nil";
        if (p->kind == PK_INTERFACE && o) return "writing interface properties isn't supported";
        if (o && p->x0 && !is_a(o, p->x0)) wrong_class_note(p, uo_class(o), p->x0);
        *(uintptr_t *)a = o;
        gc_barrier(o); /* incremental GC must see the new reference */
        return NULL;
    }
    case PK_CLASS: {
        uintptr_t o = 0;
        uobj *u;
        if (t == LUA_TNIL) return NULL; /* UE4SS: nil leaves a class property as it was */
        if (!(u = test_obj(L, i))) return "Value must be UClass or nil";
        o = objref_get(&u->r);
        if (o && !is_a(o, E.cls_class)) return "the value isn't a class";
        if (o && p->x1 && !struct_is_child_of(o, p->x1)) wrong_class_note(p, o, p->x1); /* was refused */
        *(uintptr_t *)a = o;
        gc_barrier(o);
        return NULL;
    }
    case PK_WEAKOBJ: {
        objref r;
        uobj *u;
        objref *w;
        if (t == LUA_TNIL) { memset((void *)a, 0, 8); return NULL; }
        if ((u = test_obj(L, i)) != NULL) {
            uintptr_t o = objref_get(&u->r);
            if (o && p->x0 && !is_a(o, p->x0)) wrong_class_note(p, uo_class(o), p->x0);
            if (!o || !objref_make(o, &r)) { memset((void *)a, 0, 8); return NULL; }
            ((int32_t *)a)[0] = (int32_t)r.index;
            ((int32_t *)a)[1] = (int32_t)r.serial;
            return NULL;
        }
        if ((w = (objref *)lua_test_mt(L, i, g_mt_weak)) != NULL) {
            ((int32_t *)a)[0] = (int32_t)w->index;
            ((int32_t *)a)[1] = (int32_t)w->serial;
            return NULL;
        }
        return "a weak object property needs an object, FWeakObjectPtr or nil";
    }
    case PK_STRUCT: {
        uview *v;
        if (t == LUA_TNIL) return NULL;
        if (t == LUA_TTABLE) return set_struct_table(L, a, p->x0, i);
        if ((v = (uview *)lua_test_mt(L, i, g_mt_struct)) != NULL) {
            uintptr_t s = view_addr(v);
            if (!s) return "the source struct's owner is gone";
            if (v->st != p->x0) return "the struct is a different type";
            return val_copy(p, a, s);
        }
        return "Parameter must be of type 'StructProperty' or table";
    }
    case PK_ARRAY: return set_array_from(L, (TArray *)a, p, i);
    case PK_MAP: return map_set_from(L, a, p, i);
    case PK_DELEGATE: {
        uintptr_t o;
        objref r;
        FName fn;
        if (t == LUA_TNIL) { memset((void *)a, 0, 16); return NULL; }
        if (t != LUA_TTABLE) return "a delegate needs a table {Object = ..., FunctionName = ...} or nil";
        lua_getfield(L, i, "Object");
        o = lua_to_obj(L, -1);
        lua_pop(L, 1);
        lua_getfield(L, i, "FunctionName");
        fn = name_of_lua(L, -1, 1);
        lua_pop(L, 1);
        if (!o || fn.cmp == 0xFFFFFFFFu || !objref_make(o, &r)) return "the delegate's object or function name isn't valid";
        ((int32_t *)a)[0] = (int32_t)r.index;
        ((int32_t *)a)[1] = (int32_t)r.serial;
        *(FName *)(a + 8) = fn;
        return NULL;
    }
    default: return errf("writing %s properties isn't supported", pkind_name(p->kind));
    }
}

/* ================================================================= maps ==== */
static int key_eq(const prop *k, uintptr_t a, uintptr_t b) {
    switch (k->kind) {
    case PK_NAME: return ((FName *)a)->cmp == ((FName *)b)->cmp && ((FName *)a)->num == ((FName *)b)->num;
    case PK_STR: return fstring_eq_ci((const FString *)a, (const FString *)b);
    case PK_TEXT: return text_data((void *)a) == text_data((void *)b);
    case PK_BOOL: return ((*(uint8_t *)(a + k->booloff) ^ *(uint8_t *)(b + k->booloff)) & k->boolmask) == 0;
    default: return !memcmp((void *)a, (void *)b, k->size);
    }
}
/* the element slot whose key equals the key in kbuf, or -1 */
static int32_t map_find(uintptr_t map, const prop *mp, const void *kbuf, const maplay *ml) {
    const TArray *d = (const TArray *)map;
    int32_t i;
    for (i = 0; i < d->num; i++)
        if (map_slot_used(map, i) && key_eq(mp->inner, (uintptr_t)d->data + (uintptr_t)i * ml->stride, (uintptr_t)kbuf)) return i;
    return -1;
}
typedef struct { uint8_t b[256]; } scratch; /* key/value temporaries (aligned enough for any key type) */
static const char *map_add_lua(lua_State *L, uintptr_t map, const prop *mp, int ki, int vi) {
    scratch kb, vb;
    maplay ml;
    int32_t s;
    const char *e;
    if (!mp->inner || !mp->inner2) return "map without key or value types";
    if (mp->inner->size > sizeof kb.b || mp->inner2->size > sizeof vb.b) return "map key or value too large";
    ml = map_layout(mp);
    val_init(mp->inner, (uintptr_t)kb.b);
    if ((e = lua_set_value(L, (uintptr_t)kb.b, mp->inner, ki)) != NULL) { val_destroy(mp->inner, (uintptr_t)kb.b); return e; }
    s = map_find(map, mp, kb.b, &ml);
    if (s >= 0) { /* existing key: the value in place */
        e = lua_set_value(L, (uintptr_t)((TArray *)map)->data + (uintptr_t)s * ml.stride + ml.voff, mp->inner2, vi);
        val_destroy(mp->inner, (uintptr_t)kb.b);
        return e;
    }
    if (!map_ready() || !map_supported(mp->fp)) { val_destroy(mp->inner, (uintptr_t)kb.b); return "adding a new key to this map needs the engine's map code (off on this build)"; }
    val_init(mp->inner2, (uintptr_t)vb.b);
    if ((e = lua_set_value(L, (uintptr_t)vb.b, mp->inner2, vi)) == NULL) map_add(map, mp->fp, kb.b, vb.b); /* copies both */
    val_destroy(mp->inner2, (uintptr_t)vb.b);
    val_destroy(mp->inner, (uintptr_t)kb.b);
    return e;
}
static const char *map_set_from(lua_State *L, uintptr_t map, const prop *mp, int i) {
    uview *v;
    const char *e;
    if (!map_ready() || !map_supported(mp->fp)) return "writing a whole map needs the engine's map code (off on this build)";
    if (lua_isnil(L, i)) { map_clear(map, mp->fp); return NULL; }
    if ((v = (uview *)lua_test_mt(L, i, g_mt_map)) != NULL) {
        uintptr_t s = view_addr(v);
        if (!s) return "the source map's owner is gone";
        if (s == map) return NULL;
        if (v->p->fp != mp->fp && (v->p->inner->fc != mp->inner->fc || v->p->inner2->fc != mp->inner2->fc)) return "the maps hold different types";
        map_clear(map, mp->fp);
        {
            const TArray *d = (const TArray *)s;
            maplay ml = map_layout(mp);
            int32_t k;
            for (k = 0; k < d->num; k++)
                if (map_slot_used(s, k)) {
                    uintptr_t el = (uintptr_t)d->data + (uintptr_t)k * ml.stride;
                    map_add(map, mp->fp, (void *)el, (void *)(el + ml.voff));
                }
        }
        return NULL;
    }
    if (!lua_istable(L, i)) return "Parameter must be of type 'MapProperty' or table";
    map_clear(map, mp->fp);
    luaL_checkstack(L, 4, NULL);
    lua_pushnil(L);
    while (lua_next(L, i)) {
        e = map_add_lua(L, map, mp, lua_gettop(L) - 1, lua_gettop(L));
        lua_pop(L, 1);
        if (e) { lua_pop(L, 1); return e; }
    }
    return NULL;
}

/* =========================================================== member cache ==== */
/* (struct, key address) -> what the key means, one probe. Keys are short interned Lua strings,
 * anchored in a registry table so an address can't come back as another string. The struct is checked by serial. */
enum { KC_MISS = 1, KC_PROP, KC_FUNC, KC_NONAME };
enum { KCM_OBJ = 0, KCM_STRUCT = 1 };
typedef struct { uintptr_t cls; const char *key; uint32_t serial; uint8_t kind, mode, logged; union { const prop *p; lua_Integer ref; } u; } kentry;
static kentry *g_kc;
static uint32_t g_kccap, g_kcn;
static int r_anchor = LUA_NOREF;
#define KC_MAX (1u << 18)
static inline uint32_t kc_hash(uintptr_t cls, const char *k) {
    return (uint32_t)((((uint64_t)cls >> 4) ^ ((uint64_t)(uintptr_t)k << 9)) * 0x9E3779B97F4A7C15ull >> 40);
}
static inline uint32_t cls_serial(uintptr_t cls) { return *(uint32_t *)(item_of(uo_index(cls)) + ITEM_SERIAL); }
static inline kentry *kc_get(uintptr_t cls, const char *k, int mode) {
    uint32_t mask = g_kccap - 1, i;
    for (i = kc_hash(cls, k) & mask; g_kc[i].kind; i = (i + 1) & mask)
        if (g_kc[i].key == k && g_kc[i].cls == cls && g_kc[i].mode == mode) return &g_kc[i];
    return NULL;
}
static kentry *kc_new(uintptr_t cls, const char *k) { /* no Lua allocation in here */
    uint32_t mask, i;
    if ((g_kcn + 1) * 2 > g_kccap) {
        kentry *old = g_kc;
        uint32_t oc = g_kccap, j;
        g_kccap = oc ? oc * 2 : 1024;
        g_kc = (kentry *)calloc(g_kccap, sizeof *g_kc);
        if (!g_kc) abort();
        for (j = 0; j < oc; j++)
            if (old[j].kind) {
                for (i = kc_hash(old[j].cls, old[j].key) & (g_kccap - 1); g_kc[i].kind; i = (i + 1) & (g_kccap - 1)) {}
                g_kc[i] = old[j];
            }
        free(old);
    }
    mask = g_kccap - 1;
    for (i = kc_hash(cls, k) & mask; g_kc[i].kind; i = (i + 1) & mask) {}
    g_kc[i].cls = cls;
    g_kc[i].key = k;
    g_kcn++;
    return &g_kc[i];
}
static void push_fn_closure(lua_State *L, uintptr_t fn);
/* Key at stack index 2. All Lua work before an entry pointer is taken (a GC step could run Lua). */
static kentry *kc_resolve(lua_State *L, uintptr_t cls, const char *k, size_t n, int mode) {
    objref cr;
    FName nm;
    uintptr_t fn = 0;
    uint32_t kind, i;
    const prop *p = NULL;
    lua_Integer ref = 0;
    kentry *e;
    if (!objref_make(cls, &cr)) return NULL;
    nm = name_find(k, n, 0);
    if (nm.cmp == 0xFFFFFFFFu) kind = mode == KCM_OBJ ? KC_MISS : KC_NONAME;
    else if ((p = prop_find_name(cls, nm)) != NULL) kind = KC_PROP;
    else if (mode == KCM_OBJ && (fn = fn_find_name(cls, nm)) != 0) {
        push_fn_closure(L, fn);
        ref = luaL_ref(L, LUA_REGISTRYINDEX);
        kind = KC_FUNC;
    } else kind = KC_MISS;
    if (g_kcn >= KC_MAX) { /* runaway keys: start over */
        for (i = 0; i < g_kccap; i++) if (g_kc[i].kind == KC_FUNC) luaL_unref(L, LUA_REGISTRYINDEX, (int)g_kc[i].u.ref);
        memset(g_kc, 0, g_kccap * sizeof *g_kc);
        g_kcn = 0;
        lua_newtable(L);
        lua_rawseti(L, LUA_REGISTRYINDEX, r_anchor);
    }
    lua_rawgeti(L, LUA_REGISTRYINDEX, r_anchor);
    lua_pushvalue(L, 2);
    lua_pushboolean(L, 1);
    lua_rawset(L, -3);
    lua_pop(L, 1);
    e = kc_get(cls, k, mode);
    if (e && e->kind == KC_FUNC) luaL_unref(L, LUA_REGISTRYINDEX, (int)e->u.ref);
    if (!e) e = kc_new(cls, k);
    e->serial = cr.serial;
    e->kind = (uint8_t)kind;
    e->mode = (uint8_t)mode;
    e->logged = 0;
    if (kind == KC_PROP) e->u.p = p;
    else if (kind == KC_FUNC) e->u.ref = ref;
    else e->u.p = NULL;
    return e;
}
/* the entry for (cls, key at index 2), resolved if needed; NULL for keys over 40 bytes (not interned) */
static kentry *kc_lookup(lua_State *L, uintptr_t cls, const char *k, size_t n, int mode) {
    kentry *e;
    if (n > 40) return NULL;
    e = kc_get(cls, k, mode);
    if (!e || e->serial != cls_serial(cls)) e = kc_resolve(L, cls, k, n, mode);
    return e;
}

/* method names by key address: methods win over properties, need no object lookup. mask: object kinds it applies to */
#define MK_SLOTS 128u
static const char *g_mkey[MK_SLOTS];
static lua_CFunction g_mfn[MK_SLOTS];
static uint32_t g_mmask[MK_SLOTS];
static inline uint32_t mk_slot(const char *k) { return (uint32_t)(((uintptr_t)k * 0x9E3779B97F4A7C15ull) >> 57); }
static inline lua_CFunction method_of(const char *k, uint32_t *mask) {
    uint32_t i;
    for (i = mk_slot(k); g_mkey[i]; i = (i + 1) & (MK_SLOTS - 1))
        if (g_mkey[i] == k) { *mask = g_mmask[i]; return g_mfn[i]; }
    return NULL;
}

/* ========================================================= UObject meta ==== */
static uintptr_t self_obj(lua_State *L) { uobj *u = test_obj(L, 1); return u ? objref_get(&u->r) : 0; }
static int obj_index(lua_State *L) {
    uobj *u = (uobj *)lua_touserdata(L, 1); /* __index of MT_OBJ: arg 1 is ours (__metatable hides the metatable) */
    uintptr_t o, cls, fn;
    size_t n;
    const char *k;
    lua_CFunction m;
    uint32_t mask;
    kentry *e;
    const prop *p;
    o = objref_get(&u->r);
    if (lua_type(L, 2) != LUA_TSTRING) { if (o) lua_push_trivial(L); else lua_push_invalid(L); return 1; }
    k = lua_tolstring(L, 2, &n);
    if ((m = method_of(k, &mask)) != NULL && (!mask || (u->kind & mask))) { lua_pushcfunction(L, m); return 1; }
    if (!o) { lua_push_invalid(L); return 1; } /* a.b.c:IsValid() chains */
    cls = uo_class(o);
    if ((e = kc_lookup(L, cls, k, n, KCM_OBJ)) != NULL) {
        switch (e->kind) {
        case KC_PROP: g_reads++; lua_push_get(L, o + e->u.p->offset, e->u.p, &u->r); return 1;
        case KC_FUNC: g_last = u->r; lua_rawgeti(L, LUA_REGISTRYINDEX, (int)e->u.ref); return 1;
        default: lua_push_trivial(L); return 1;
        }
    }
    if ((p = prop_find(cls, k, n)) != NULL) { g_reads++; lua_push_get(L, o + p->offset, p, &u->r); return 1; } /* long keys */
    if ((fn = fn_find(cls, k, n)) != 0) { g_last = u->r; push_fn_closure(L, fn); return 1; }
    lua_push_trivial(L);
    return 1;
}
static int obj_newindex(lua_State *L) {
    uobj *u = (uobj *)lua_touserdata(L, 1);
    uintptr_t o = objref_get(&u->r), cls;
    size_t n;
    const char *k, *err;
    const prop *p = NULL;
    kentry *e = NULL;
    if (lua_type(L, 2) != LUA_TSTRING) return 0;
    k = lua_tolstring(L, 2, &n);
    if (!o) { /* UE4SS logs this and writes nothing */
        static int told;
        if (told++ < 20) rt_log("lua: tried setting member variable '%s' but the UObject instance is nullptr", k);
        return 0;
    }
    cls = uo_class(o);
    if ((e = kc_lookup(L, cls, k, n, KCM_OBJ)) != NULL) { if (e->kind == KC_PROP) p = e->u.p; }
    else p = prop_find(cls, k, n);
    if (!p) { /* no such property: nothing written, no error (UE4SS); logged once per class and key */
        if (e && !e->logged) {
            char cb[128];
            e->logged = 1;
            name_to_utf8(uo_name(cls), cb, sizeof cb);
            rt_log("lua: write to %s.%s ignored: no such property", cb, k);
        }
        return 0;
    }
    g_writes++;
    if ((err = lua_set_value(L, o + p->offset, p, 3)) != NULL) return luaL_error(L, "%s", err);
    return 0;
}
static int obj_eq(lua_State *L) {
    uobj *a = test_obj(L, 1), *b = test_obj(L, 2);
    lua_pushboolean(L, a && b && objref_get(&a->r) == objref_get(&b->r));
    return 1;
}
static int obj_call(lua_State *L) {
    uobj *u = (uobj *)lua_touserdata(L, 1);
    uintptr_t o = objref_get(&u->r), ctx;
    if (!o) return luaL_error(L, "Tried calling a member function but the UObject instance is nullptr");
    if (!(u->kind & K_FUNCTION)) return 0;
    if (!(ctx = lua_to_obj(L, 2))) /* unbound UFunction: F(obj, ...) */
        return luaL_error(L, "[UFunction::call_ufunction_from_lua] Tried calling function without both UFunction and calling context");
    return lua_call_ufunction(L, ctx, o, 3);
}
static int dt_rows(uintptr_t dt, uintptr_t *map);
static int obj_len(lua_State *L) {
    uobj *u = (uobj *)lua_touserdata(L, 1);
    uintptr_t o = objref_get(&u->r), map;
    if (o && (u->kind & K_DATATABLE) && dt_rows(o, &map)) { lua_pushinteger(L, map_count(map)); return 1; }
    return luaL_error(L, "attempt to get length of a UObject value");
}
static int obj_tostring(lua_State *L) {
    uobj *u = (uobj *)lua_touserdata(L, 1);
    uintptr_t o = objref_get(&u->r);
    char a[256], b[256];
    if (!o) { lua_pushliteral(L, "UObject: nullptr"); return 1; }
    name_to_utf8(uo_name(uo_class(o)), a, sizeof a);
    name_to_utf8(uo_name(o), b, sizeof b);
    lua_pushfstring(L, "UObject: %p %s %s", (void *)o, a, b);
    return 1;
}

/* ===================================================== UObject methods ==== */
static int m_isvalid(lua_State *L) { lua_pushboolean(L, self_obj(L) != 0); return 1; }
static int m_getaddress(lua_State *L) {
    uobj *u = test_obj(L, 1);
    if (!u) return luaL_error(L, "[process_lua_function] A function requiring userdata as param #1 was called without userdata at param #1");
    lua_pushinteger(L, (lua_Integer)u->r.ptr); /* the real address, also after the object died (identity key) */
    return 1;
}
static int m_getfullname(lua_State *L) {
    uintptr_t o = self_obj(L);
    char b[1100];
    int k;
    if (!o) { lua_pushnil(L); return 1; }
    k = name_to_utf8(uo_name(uo_class(o)), b, 256);
    b[k++] = ' ';
    obj_path(o, b + k, sizeof b - (size_t)k);
    lua_pushstring(L, b);
    return 1;
}
static int m_getfname(lua_State *L) { uintptr_t o = self_obj(L); FName z = {0, 0}; lua_push_name(L, o ? uo_name(o) : z); return 1; }
static int m_getclass(lua_State *L) { uintptr_t o = self_obj(L); lua_push_obj(L, o ? uo_class(o) : 0); return 1; }
static int m_getouter(lua_State *L) { uintptr_t o = self_obj(L); lua_push_obj(L, o ? uo_outer(o) : 0); return 1; }
static int m_isa(lua_State *L) {
    uintptr_t o = self_obj(L), c = 0;
    if (lua_type(L, 2) == LUA_TSTRING) { size_t n; const char *s = lua_tolstring(L, 2, &n); c = find_path(s, n); }
    else if (lua_type(L, 2) == LUA_TUSERDATA) c = lua_to_obj(L, 2);
    else return luaL_error(L, "No overload found for function 'IsA'");
    lua_pushboolean(L, o && c && is_a(c, E.cls_struct) && is_a(o, c));
    return 1;
}
static int m_self(lua_State *L) { lua_settop(L, 1); return 1; } /* get()/Get(): out-array elements unwrap like params */
static int m_type(lua_State *L) {
    uobj *u = test_obj(L, 1);
    uint32_t k = u ? u->kind : 0;
    lua_pushstring(L, k & K_CLASS ? "UClass" : k & K_FUNCTION ? "UFunction" : k & K_SSTRUCT ? "UScriptStruct" :
                      k & K_STRUCT ? "UStruct" : k & K_ACTOR ? "AActor" : k & K_DATATABLE ? "UDataTable" :
                      k & K_ENUM ? "UEnum" : "UObject");
    return 1;
}
static int m_hasanyflags(lua_State *L) { uintptr_t o = self_obj(L); lua_pushboolean(L, o && (*(uint32_t *)(o + UO_FLAGS) & (uint32_t)luaL_checkinteger(L, 2))); return 1; }
static int m_hasallflags(lua_State *L) {
    uintptr_t o = self_obj(L);
    uint32_t f = (uint32_t)luaL_checkinteger(L, 2);
    lua_pushboolean(L, o && (*(uint32_t *)(o + UO_FLAGS) & f) == f);
    return 1;
}
static int m_getworld(lua_State *L) {
    uintptr_t o = self_obj(L);
    int k;
    for (k = 0; o && k < 32; k++, o = uo_outer(o))
        if (E.cls_world && is_a(o, E.cls_world)) { lua_push_obj(L, o); return 1; }
    lua_push_invalid(L);
    return 1;
}
/* UStruct */
static int m_getsuper(lua_State *L) { uintptr_t o = self_obj(L); lua_push_obj(L, o && is_a(o, E.cls_struct) ? *(uintptr_t *)(o + US_SUPER) : 0); return 1; }
static void push_propw(lua_State *L, uintptr_t owner, uintptr_t fp);
static int m_foreachprop(lua_State *L) { /* own properties only, declaration order; true stops */
    uintptr_t o = self_obj(L), f;
    luaL_checktype(L, 2, LUA_TFUNCTION);
    if (!o || !is_a(o, E.cls_struct)) return 0;
    for (f = *(uintptr_t *)(o + US_CPROPS); f; f = *(uintptr_t *)(f + FF_NEXT)) {
        lua_pushvalue(L, 2);
        push_propw(L, o, f);
        lua_call(L, 1, 1);
        if (lua_isboolean(L, -1) && lua_toboolean(L, -1)) { lua_pop(L, 1); break; }
        lua_pop(L, 1);
        if (!objref_get(&((uobj *)lua_touserdata(L, 1))->r)) break;
    }
    return 0;
}
static int m_foreachfunc(lua_State *L) {
    uintptr_t o = self_obj(L), f;
    luaL_checktype(L, 2, LUA_TFUNCTION);
    if (!o || !is_a(o, E.cls_struct)) return 0;
    for (f = *(uintptr_t *)(o + US_CHILDREN); f; f = *(uintptr_t *)(f + UFLD_NEXT)) {
        if (!is_a(f, E.cls_function)) continue;
        lua_pushvalue(L, 2);
        lua_push_obj(L, f);
        lua_pushvalue(L, 1);
        lua_call(L, 2, 1);
        if (lua_isboolean(L, -1) && lua_toboolean(L, -1)) { lua_pop(L, 1); break; }
        lua_pop(L, 1);
        if (!objref_get(&((uobj *)lua_touserdata(L, 1))->r)) break;
    }
    return 0;
}
/* UClass */
static int m_getcdo(lua_State *L) { uintptr_t o = self_obj(L); lua_push_obj(L, o && is_a(o, E.cls_class) ? *(uintptr_t *)(o + UC_CDO) : 0); return 1; }
static int m_ischildof(lua_State *L) {
    uintptr_t o = self_obj(L), c = lua_to_obj(L, 2);
    lua_pushboolean(L, o && c && is_a(c, E.cls_struct) && struct_is_child_of(o, c));
    return 1;
}
/* UFunction */
static int m_getfnflags(lua_State *L) { uintptr_t o = self_obj(L); lua_pushinteger(L, o ? *(uint32_t *)(o + UFN_FLAGS) : 0); return 1; }
static int m_setfnflags(lua_State *L) { uintptr_t o = self_obj(L); if (o) *(uint32_t *)(o + UFN_FLAGS) = (uint32_t)luaL_checkinteger(L, 2); return 0; }
/* UDataTable: RowMap (TMap<FName, uint8*>) right after RowStruct, checked before use */
static int dt_rows(uintptr_t dt, uintptr_t *mapout) {
    static const prop *rs;
    static objref rsref;
    uintptr_t map;
    const TArray *d;
    if (!rs || !objref_get(&rsref)) {
        if (!E.cls_datatable || !(rs = prop_find(E.cls_datatable, "RowStruct", 9))) return 0;
        objref_make(E.cls_datatable, &rsref);
    }
    map = dt + rs->offset + 8;
    d = (const TArray *)map;
    if (d->num < 0 || d->num > d->max || *(int32_t *)(map + 52) < 0 || *(int32_t *)(map + 52) > d->num ||
        *(int32_t *)(map + 40) < d->num || (d->num && !d->data)) return 0;
    *mapout = map;
    return 1;
}
static int m_foreachrow(lua_State *L) { /* fn(rowName as a string, row view); true stops */
    uintptr_t dt = self_obj(L), map, st;
    objref owner;
    int32_t i;
    luaL_checktype(L, 2, LUA_TFUNCTION);
    if (!dt) return luaL_error(L, "DataTable is null");
    st = *(uintptr_t *)(dt + 0x28);
    if (!st || !obj_alive(st)) return luaL_error(L, "DataTable has no RowStruct specified");
    if (!dt_rows(dt, &map)) return luaL_error(L, "DataTable rows can't be read on this build");
    objref_make(dt, &owner);
    for (i = 0; i < ((const TArray *)map)->num; i++) {
        uintptr_t e;
        if (!objref_get(&owner) || i >= ((const TArray *)map)->num) break;
        if (!map_slot_used(map, i)) continue;
        e = (uintptr_t)((const TArray *)map)->data + (uintptr_t)i * 24;
        lua_pushvalue(L, 2);
        lua_push_name(L, *(FName *)e);
        push_view(L, VK_STRUCT, &owner, *(uintptr_t *)(e + 8), st, NULL, 0, VM_DIRECT);
        lua_call(L, 2, 1);
        if (lua_isboolean(L, -1) && lua_toboolean(L, -1)) { lua_pop(L, 1); break; }
        lua_pop(L, 1);
    }
    return 0;
}

/* ======================================================== struct views ==== */
static uview *check_view(lua_State *L, int i, const void *mt, const char *what) {
    uview *v = (uview *)lua_test_mt(L, i, mt);
    if (!v) luaL_error(L, "[process_lua_function] A function requiring userdata as param #1 was called without %s at param #1", what);
    return v;
}
static int sv_isvalid(lua_State *L) {
    uview *v = check_view(L, 1, g_mt_struct, "a struct");
    lua_pushboolean(L, obj_alive(v->st) && view_addr(v) != 0);
    return 1;
}
static int sv_addr(lua_State *L) { uview *v = check_view(L, 1, g_mt_struct, "a struct"); lua_pushinteger(L, (lua_Integer)view_addr(v)); return 1; }
static int sv_typeaddr(lua_State *L) { uview *v = check_view(L, 1, g_mt_struct, "a struct"); lua_pushinteger(L, (lua_Integer)v->st); return 1; }
static int sv_fullname(lua_State *L) {
    uview *v = check_view(L, 1, g_mt_struct, "a struct");
    char b[1100];
    int k;
    if (!obj_alive(v->st)) { lua_pushnil(L); return 1; }
    k = name_to_utf8(uo_name(uo_class(v->st)), b, 256);
    b[k++] = ' ';
    obj_path(v->st, b + k, sizeof b - (size_t)k);
    lua_pushstring(L, b);
    return 1;
}
static int sv_fname(lua_State *L) { uview *v = check_view(L, 1, g_mt_struct, "a struct"); FName z = {0, 0}; lua_push_name(L, obj_alive(v->st) ? uo_name(v->st) : z); return 1; }
static int sv_type(lua_State *L) { lua_pushliteral(L, "UScriptStruct"); return 1; }
static int sv_foreachprop(lua_State *L) {
    uview *v = check_view(L, 1, g_mt_struct, "a struct");
    uintptr_t f;
    luaL_checktype(L, 2, LUA_TFUNCTION);
    if (!obj_alive(v->st)) return 0;
    for (f = *(uintptr_t *)(v->st + US_CPROPS); f; f = *(uintptr_t *)(f + FF_NEXT)) {
        lua_pushvalue(L, 2);
        push_propw(L, v->st, f);
        lua_call(L, 1, 1);
        if (lua_isboolean(L, -1) && lua_toboolean(L, -1)) { lua_pop(L, 1); break; }
        lua_pop(L, 1);
    }
    return 0;
}
static int sv_super(lua_State *L) { uview *v = check_view(L, 1, g_mt_struct, "a struct"); lua_push_obj(L, obj_alive(v->st) ? *(uintptr_t *)(v->st + US_SUPER) : 0); return 1; }
static int r_sv_methods;
static const prop *view_field(lua_State *L, uview *v, int raise) {
    size_t n;
    const char *k = lua_tolstring(L, 2, &n);
    kentry *e;
    const prop *p;
    if (!obj_alive(v->st)) { if (raise) luaL_error(L, "the struct type of this view is gone"); return NULL; }
    if ((e = kc_lookup(L, v->st, k, n, KCM_STRUCT)) != NULL) {
        if (e->kind == KC_PROP) return e->u.p;
        if (e->kind == KC_NONAME) return NULL;
        p = NULL;
    } else {
        FName nm = name_find(k, n, 0);
        if (nm.cmp == 0xFFFFFFFFu) return NULL;
        p = prop_find(v->st, k, n);
        if (p) return p;
    }
    if (raise) {
        char sb[512];
        obj_path(v->st, sb, sizeof sb);
        luaL_error(L, "[handle_unreal_property_value]: Was unable to retrieve property '%s' mapped to 'ScriptStruct %s'", k, sb);
    }
    return NULL;
}
static int sv_index(lua_State *L) {
    uview *v = (uview *)lua_touserdata(L, 1);
    const prop *p;
    uintptr_t a;
    if (lua_type(L, 2) != LUA_TSTRING) return 0;
    lua_rawgeti(L, LUA_REGISTRYINDEX, r_sv_methods);
    lua_pushvalue(L, 2);
    if (lua_rawget(L, -2) != LUA_TNIL) return 1;
    lua_pop(L, 2);
    if (!(p = view_field(L, v, 1))) { lua_pushnil(L); return 1; } /* a never-seen name: nil */
    if (!(a = view_addr(v))) return luaL_error(L, "the struct's owner is gone");
    lua_push_get(L, a + p->offset, p, v->owner.ptr ? &v->owner : NULL);
    return 1;
}
static int sv_newindex(lua_State *L) {
    uview *v = (uview *)lua_touserdata(L, 1);
    const prop *p;
    uintptr_t a;
    const char *err;
    if (lua_type(L, 2) != LUA_TSTRING) return luaL_error(L, "struct fields are named by strings");
    if (!(p = view_field(L, v, 1))) return luaL_error(L, "[handle_unreal_property_value]: no property '%s' in this struct", lua_tostring(L, 2));
    if (!(a = view_addr(v))) return luaL_error(L, "the struct's owner is gone");
    if ((err = lua_set_value(L, a + p->offset, p, 3)) != NULL) return luaL_error(L, "%s", err);
    return 0;
}
static int sv_tostring(lua_State *L) {
    uview *v = (uview *)lua_touserdata(L, 1);
    char b[256] = "?";
    if (obj_alive(v->st)) name_to_utf8(uo_name(v->st), b, sizeof b);
    lua_pushfstring(L, "UScriptStruct: %s at %p", b, (void *)view_addr(v));
    return 1;
}

/* ============================================================= TArrays ==== */
static TArray *arr_of(lua_State *L, uview *v) {
    uintptr_t a = view_addr(v);
    if (!a) luaL_error(L, "the TArray's owner is gone");
    return (TArray *)a;
}
static int ta_num(lua_State *L) { uview *v = check_view(L, 1, g_mt_array, "a TArray"); lua_pushinteger(L, arr_of(L, v)->num); return 1; }
static int ta_max(lua_State *L) { uview *v = check_view(L, 1, g_mt_array, "a TArray"); lua_pushinteger(L, arr_of(L, v)->max); return 1; }
static int ta_addr(lua_State *L) { uview *v = check_view(L, 1, g_mt_array, "a TArray"); lua_pushinteger(L, (lua_Integer)view_addr(v)); return 1; }
static int ta_data(lua_State *L) { uview *v = check_view(L, 1, g_mt_array, "a TArray"); lua_pushinteger(L, (lua_Integer)(uintptr_t)arr_of(L, v)->data); return 1; }
static int ta_isvalid(lua_State *L) { uview *v = check_view(L, 1, g_mt_array, "a TArray"); lua_pushboolean(L, view_addr(v) != 0); return 1; }
static int ta_type(lua_State *L) { lua_pushliteral(L, "TArray"); return 1; }
static int ta_empty(lua_State *L) { uview *v = check_view(L, 1, g_mt_array, "a TArray"); arr_empty(arr_of(L, v), v->p->inner); return 0; }
static void push_elem_param(lua_State *L, uparam *w, uview *v, int32_t i) {
    TArray *t = (TArray *)view_addr(v);
    w->mode = t ? PM_VALUE : PM_NONE;
    w->p = v->p->inner;
    w->addr = t ? (uintptr_t)t->data + (uintptr_t)i * v->p->inner->size : 0;
    w->owner = v->owner;
}
static int ta_foreach(lua_State *L) { /* fn(index, element param); true stops. One param, re-pointed per element. */
    uview *v = check_view(L, 1, g_mt_array, "a TArray");
    TArray *t = arr_of(L, v);
    int32_t n = t->num, i;
    uparam *w;
    luaL_checktype(L, 2, LUA_TFUNCTION);
    if (!v->p->inner) return 0;
    w = lua_new_param(L); /* index 3 */
    for (i = 0; i < n; i++) {
        t = (TArray *)view_addr(v);
        if (!t || i >= t->num) break; /* the callback shrank the array or the owner died */
        push_elem_param(L, w, v, i);
        lua_pushvalue(L, 2);
        lua_pushinteger(L, i + 1);
        lua_pushvalue(L, 3);
        lua_call(L, 2, 1);
        if (lua_isboolean(L, -1) && lua_toboolean(L, -1)) { lua_pop(L, 1); break; }
        lua_pop(L, 1);
    }
    w->mode = PM_NONE;
    return 0;
}
static int r_ta_methods;
static int ta_index(lua_State *L) {
    uview *v = (uview *)lua_touserdata(L, 1);
    TArray *t;
    lua_Integer i;
    int isnum;
    if (lua_type(L, 2) == LUA_TSTRING) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, r_ta_methods);
        lua_pushvalue(L, 2);
        if (lua_rawget(L, -2) != LUA_TNIL) return 1;
        lua_pop(L, 2);
    }
    i = lua_tointegerx(L, 2, &isnum);
    if (!isnum || i < 1 || i > 0x7FFFFFFF) return luaL_error(L, "TArray index out of range.");
    t = arr_of(L, v);
    if (!v->p->inner || i > t->num) { lua_pushnil(L); return 1; } /* UE4SS grows the array here; we don't on reads */
    if (v->p->inner->kind == PK_STRUCT) push_view(L, VK_STRUCT, v->owner.ptr ? &v->owner : NULL, view_addr(v), v->p->inner->x0, v->p->inner, (int32_t)i - 1, VM_ELEM);
    else lua_push_get(L, (uintptr_t)t->data + (uintptr_t)(i - 1) * v->p->inner->size, v->p->inner, v->owner.ptr ? &v->owner : NULL);
    return 1;
}
static int ta_newindex(lua_State *L) {
    uview *v = (uview *)lua_touserdata(L, 1);
    TArray *t = arr_of(L, v);
    lua_Integer i;
    int isnum;
    const char *err;
    i = lua_tointegerx(L, 2, &isnum);
    if (!isnum || i < 1 || i > 0x7FFFFFF) return luaL_error(L, "TArray index out of range.");
    if (!v->p->inner) return luaL_error(L, "array without an element type");
    if (i > t->num && (err = arr_resize(t, v->p->inner, (int32_t)i)) != NULL) return luaL_error(L, "%s", err); /* writes grow it */
    if ((err = lua_set_value(L, (uintptr_t)t->data + (uintptr_t)(i - 1) * v->p->inner->size, v->p->inner, 3)) != NULL) return luaL_error(L, "%s", err);
    return 0;
}
static int ta_len(lua_State *L) { uview *v = (uview *)lua_touserdata(L, 1); lua_pushinteger(L, arr_of(L, v)->num); return 1; }

/* ================================================================ TMaps ==== */
static uintptr_t map_of(lua_State *L, uview *v) {
    uintptr_t a = view_addr(v);
    if (!a) luaL_error(L, "the TMap's owner is gone");
    if (!v->p->inner || !v->p->inner2) luaL_error(L, "map without key or value types");
    return a;
}
static int32_t map_find_lua(lua_State *L, uview *v, uintptr_t map, int ki, maplay *ml) {
    scratch kb;
    int32_t s;
    const char *e;
    *ml = map_layout(v->p);
    if (v->p->inner->size > sizeof kb.b) luaL_error(L, "map key too large");
    val_init(v->p->inner, (uintptr_t)kb.b);
    if ((e = lua_set_value(L, (uintptr_t)kb.b, v->p->inner, ki)) != NULL) { val_destroy(v->p->inner, (uintptr_t)kb.b); luaL_error(L, "%s", e); }
    s = map_find(map, v->p, kb.b, ml);
    val_destroy(v->p->inner, (uintptr_t)kb.b);
    return s;
}
static int tm_find(lua_State *L) {
    uview *v = check_view(L, 1, g_mt_map, "a TMap");
    uintptr_t map = map_of(L, v);
    maplay ml;
    int32_t s = map_find_lua(L, v, map, 2, &ml);
    uparam *w;
    if (s < 0) return luaL_error(L, "Map key not found.");
    w = lua_new_param(L);
    w->mode = PM_VALUE;
    w->p = v->p->inner2;
    w->addr = (uintptr_t)((TArray *)map)->data + (uintptr_t)s * ml.stride + ml.voff;
    w->owner = v->owner;
    return 1;
}
static int tm_contains(lua_State *L) {
    uview *v = check_view(L, 1, g_mt_map, "a TMap");
    maplay ml;
    lua_pushboolean(L, map_find_lua(L, v, map_of(L, v), 2, &ml) >= 0);
    return 1;
}
static int tm_add(lua_State *L) {
    uview *v = check_view(L, 1, g_mt_map, "a TMap");
    const char *e = map_add_lua(L, map_of(L, v), v->p, 2, 3);
    if (e) return luaL_error(L, "%s", e);
    return 0;
}
static int tm_remove(lua_State *L) {
    uview *v = check_view(L, 1, g_mt_map, "a TMap");
    uintptr_t map = map_of(L, v);
    scratch kb;
    const char *e;
    if (!map_ready() || !map_supported(v->p->fp)) return luaL_error(L, "removing a map key needs the engine's map code (off on this build)");
    if (v->p->inner->size > sizeof kb.b) return luaL_error(L, "map key too large");
    val_init(v->p->inner, (uintptr_t)kb.b);
    if ((e = lua_set_value(L, (uintptr_t)kb.b, v->p->inner, 2)) == NULL) map_remove(map, v->p->fp, kb.b);
    val_destroy(v->p->inner, (uintptr_t)kb.b);
    if (e) return luaL_error(L, "%s", e);
    return 0;
}
static int tm_empty(lua_State *L) {
    uview *v = check_view(L, 1, g_mt_map, "a TMap");
    uintptr_t map = map_of(L, v);
    if (!map_ready() || !map_supported(v->p->fp)) return luaL_error(L, "emptying a map needs the engine's map code (off on this build)");
    map_clear(map, v->p->fp);
    return 0;
}
static int tm_isvalid(lua_State *L) { uview *v = check_view(L, 1, g_mt_map, "a TMap"); lua_pushboolean(L, view_addr(v) != 0); return 1; }
static int tm_type(lua_State *L) { lua_pushliteral(L, "TMap"); return 1; }
static int tm_foreach(lua_State *L) { /* fn(key param, value param); true stops */
    uview *v = check_view(L, 1, g_mt_map, "a TMap");
    uintptr_t map = map_of(L, v);
    maplay ml = map_layout(v->p);
    int32_t n = ((TArray *)map)->num, i;
    uparam *kw, *vw;
    luaL_checktype(L, 2, LUA_TFUNCTION);
    kw = lua_new_param(L); /* 3 */
    vw = lua_new_param(L); /* 4 */
    for (i = 0; i < n; i++) {
        uintptr_t e;
        if (!(map = view_addr(v)) || i >= ((TArray *)map)->num) break;
        if (!map_slot_used(map, i)) continue;
        e = (uintptr_t)((TArray *)map)->data + (uintptr_t)i * ml.stride;
        kw->mode = vw->mode = PM_VALUE;
        kw->p = v->p->inner;
        vw->p = v->p->inner2;
        kw->addr = e;
        vw->addr = e + ml.voff;
        kw->owner = vw->owner = v->owner;
        lua_pushvalue(L, 2);
        lua_pushvalue(L, 3);
        lua_pushvalue(L, 4);
        lua_call(L, 2, 1);
        if (lua_isboolean(L, -1) && lua_toboolean(L, -1)) { lua_pop(L, 1); break; }
        lua_pop(L, 1);
    }
    kw->mode = vw->mode = PM_NONE;
    return 0;
}
static int tm_len(lua_State *L) { uview *v = (uview *)lua_touserdata(L, 1); lua_pushinteger(L, map_count(map_of(L, v))); return 1; }

/* ======================================================= params and boxes ==== */
static int pa_get(lua_State *L) {
    uparam *w = (uparam *)lua_test_mt(L, 1, g_mt_param);
    if (!w) return luaL_error(L, "get: not a param");
    if (w->mode == PM_CTX) { lua_push_obj(L, w->ctx); return 1; }
    if (w->mode == PM_LAZY) hooks_param_lazy(L, w->ctx); /* a Blueprint call's argument: evaluated now (hooks.c) */
    if (w->mode != PM_VALUE || (w->owner.ptr && !objref_get(&w->owner))) { lua_pushnil(L); return 1; }
    lua_push_get(L, w->addr, w->p, w->owner.ptr ? &w->owner : NULL);
    return 1;
}
static int pa_set(lua_State *L) {
    uparam *w = (uparam *)lua_test_mt(L, 1, g_mt_param);
    const char *e;
    if (!w) return luaL_error(L, "set: not a param");
    if (w->mode == PM_LAZY) hooks_param_lazy(L, w->ctx);
    if (w->mode != PM_VALUE) return luaL_error(L, "this param can't be set (it's a context or no longer valid)");
    if (w->owner.ptr && !objref_get(&w->owner)) return luaL_error(L, "this param's owner is gone");
    if ((e = lua_set_value(L, w->addr, w->p, 2)) != NULL) return luaL_error(L, "%s", e);
    return 0;
}
static int pa_type(lua_State *L) { lua_pushliteral(L, "RemoteUnrealParam"); return 1; }
static int wk_get(lua_State *L) {
    objref *r = (objref *)lua_test_mt(L, 1, g_mt_weak);
    lua_push_obj(L, r ? objref_get(r) : 0);
    return 1;
}
static int wk_type(lua_State *L) { lua_pushliteral(L, "FWeakObjectPtr"); return 1; }
static int sp_weak(lua_State *L) { usoft *s = (usoft *)lua_test_mt(L, 1, g_mt_soft); if (!s) return 0; push_weak(L, s->idx, s->ser); return 1; }
static int sp_tag(lua_State *L) { lua_pushinteger(L, 0); return 1; }
static int sp_id(lua_State *L) {
    usoft *s = (usoft *)lua_test_mt(L, 1, g_mt_soft);
    char b[1100];
    int k;
    if (!s) return 0;
    k = name_to_utf8(s->pkg, b, 512);
    b[k++] = '.';
    name_to_utf8(s->asset, b + k, sizeof b - (size_t)k);
    lua_pushstring(L, b);
    return 1;
}
static int sp_type(lua_State *L) { lua_pushliteral(L, "TSoftObjectPtr"); return 1; }
static int bx_get(lua_State *L) { if (!lua_test_mt(L, 1, g_mt_box)) return 0; lua_getiuservalue(L, 1, 1); return 1; }
static int bx_set(lua_State *L) { if (!lua_test_mt(L, 1, g_mt_box)) return 0; lua_settop(L, 2); lua_setiuservalue(L, 1, 1); return 0; }
static int bx_type(lua_State *L) { lua_pushliteral(L, "LocalUnrealParam"); return 1; }

/* ===================================================== property wrappers ==== */
typedef struct { objref owner; uintptr_t fp; } upropw;
static void push_propw(lua_State *L, uintptr_t owner, uintptr_t fp) {
    upropw *w = (upropw *)lua_newuserdatauv(L, sizeof *w, 0);
    objref_make(owner, &w->owner);
    w->fp = fp;
    set_mt(L, r_mt_propw);
}
static upropw *check_propw(lua_State *L) {
    upropw *w = (upropw *)lua_test_mt(L, 1, g_mt_propw);
    if (!w) luaL_error(L, "not a property");
    if (!objref_get(&w->owner)) luaL_error(L, "the property's struct is gone");
    return w;
}
static int pw_fname(lua_State *L) { upropw *w = check_propw(L); lua_push_name(L, *(FName *)(w->fp + FF_NAME)); return 1; }
static int pw_class(lua_State *L) {
    upropw *w = check_propw(L);
    uintptr_t *u = (uintptr_t *)lua_newuserdatauv(L, sizeof(uintptr_t), 0);
    *u = *(uintptr_t *)(w->fp + FF_CLASS);
    set_mt(L, r_mt_fclass);
    return 1;
}
static int pw_fullname(lua_State *L) {
    upropw *w = check_propw(L);
    char b[1400];
    int k = name_to_utf8(*(FName *)(*(uintptr_t *)(w->fp + FF_CLASS) + FFC_NAME), b, 128);
    b[k++] = ' ';
    k += obj_path(w->owner.ptr, b + k, 1100);
    b[k++] = ':';
    name_to_utf8(*(FName *)(w->fp + FF_NAME), b + k, sizeof b - (size_t)k);
    lua_pushstring(L, b);
    return 1;
}
static int pw_offset(lua_State *L) { upropw *w = check_propw(L); lua_pushinteger(L, *(int32_t *)(w->fp + FP_OFFSET)); return 1; }
static int pw_inner(lua_State *L) {
    upropw *w = check_propw(L);
    const prop *p = prop_of_field(w->fp);
    if (!p || (p->kind != PK_ARRAY && p->kind != PK_SET) || !p->x0) { lua_pushnil(L); return 1; }
    push_propw(L, w->owner.ptr, p->x0);
    return 1;
}
static int pw_struct(lua_State *L) {
    upropw *w = check_propw(L);
    const prop *p = prop_of_field(w->fp);
    lua_push_obj(L, p && p->kind == PK_STRUCT ? p->x0 : 0);
    return 1;
}
static int pw_propclass(lua_State *L) {
    upropw *w = check_propw(L);
    const prop *p = prop_of_field(w->fp);
    lua_push_obj(L, p && (p->kind == PK_OBJ || p->kind == PK_CLASS || p->kind == PK_WEAKOBJ || p->kind == PK_SOFTOBJ) ? p->x0 : 0);
    return 1;
}
static int pw_enum(lua_State *L) {
    upropw *w = check_propw(L);
    const prop *p = prop_of_field(w->fp);
    lua_push_obj(L, p && p->kind == PK_ENUM ? p->x1 : p && p->kind == PK_U8 ? p->x0 : 0);
    return 1;
}
static int pw_isvalid(lua_State *L) { upropw *w = (upropw *)lua_test_mt(L, 1, g_mt_propw); lua_pushboolean(L, w && objref_get(&w->owner)); return 1; }
static int pw_type(lua_State *L) { lua_pushliteral(L, "Property"); return 1; }
static int fc_fname(lua_State *L) { uintptr_t *u = (uintptr_t *)lua_test_mt(L, 1, g_mt_fclass); FName z = {0, 0}; lua_push_name(L, u ? *(FName *)(*u + FFC_NAME) : z); return 1; }
static int fc_type(lua_State *L) { lua_pushliteral(L, "FieldClass"); return 1; }

/* ======================================================== function calls ==== */
/* Arity, params, out tables and results as with UE4SS. Every param is constructed with the engine's
 * InitializeValue (or ours: FTexts never zero) and destroyed after the call, also on errors. */
static void destroy_params(const fninfo *fi, uint8_t *buf, int upto) {
    int i;
    for (i = 0; i < upto; i++) val_destroy(fi->params[i], (uintptr_t)buf + fi->params[i]->offset);
    if (fi->ret) val_destroy(fi->ret, (uintptr_t)buf + fi->ret->offset);
}
static void write_out(lua_State *L, const prop *p, uintptr_t a, int t) { /* the caller's table gets the out value */
    if (p->kind == PK_STRUCT) { /* fields written into the table itself */
        const sdesc *d = sdesc_of(L, p->x0);
        int i;
        if (!d) return;
        for (i = 0; i < d->n; i++) {
            const prop *fp = d->f[i].p;
            if (fp->kind == PK_OTHER || fp->kind == PK_FIELDPATH) continue;
            lua_rawgeti(L, LUA_REGISTRYINDEX, d->f[i].nameref);
            lua_push_local(L, a + fp->offset, fp, 0);
            lua_rawset(L, t);
        }
    } else if (p->kind == PK_ARRAY) { /* t[1..n] (higher old entries are left, like UE4SS) */
        const TArray *arr = (const TArray *)a;
        int32_t i;
        if (!p->inner || !arr->data) return;
        for (i = 0; i < arr->num; i++) {
            lua_push_local(L, (uintptr_t)arr->data + (uintptr_t)i * p->inner->size, p->inner, 1);
            lua_rawseti(L, t, i + 1);
        }
    } else {
        lua_push_name(L, p->name);
        lua_push_local(L, a, p, 0);
        lua_rawset(L, t);
    }
}
static int call_fi(lua_State *L, uintptr_t ctx, uintptr_t fn, const fninfo *fi, int a0, int into);
int lua_call_ufunction(lua_State *L, uintptr_t ctx, uintptr_t fn, int a0) { return call_fi(L, ctx, fn, fn_info(fn), a0, 0); }
/* into: 0, or the absolute stack index (below a0) of a table the struct answer is written into (ffw.into) */
static int call_fi(lua_State *L, uintptr_t ctx, uintptr_t fn, const fninfo *fi, int a0, int into) {
    uint8_t stackbuf[1024] __attribute__((aligned(16)));
    uint8_t *buf = stackbuf;
    int nargs = lua_gettop(L) - a0 + 1, i, nret = 0;
    uintptr_t owner_cls;
    if (!fi) return luaL_error(L, "out of memory");
    if (nargs < 0) nargs = 0;
    if ((fi->nparams || fi->has_ret) && nargs != fi->nparams) /* the mod relies on this error */
        return luaL_error(L, "[UFunction::setup_metamethods -> __call] UFunction expected %d parameters, received %d", fi->nparams, nargs);
    owner_cls = uo_outer(fn);
    if (!is_a(ctx, owner_cls)) { /* never a function on an object of another class */
        if (fi->is_static && obj_alive(owner_cls) && is_a(owner_cls, E.cls_class) && *(uintptr_t *)(owner_cls + UC_CDO))
            ctx = *(uintptr_t *)(owner_cls + UC_CDO); /* static: its class's default object is the context */
        else {
            char a[128], b[128], c[128];
            name_to_utf8(uo_name(fn), a, sizeof a);
            name_to_utf8(uo_name(owner_cls), b, sizeof b);
            name_to_utf8(uo_name(uo_class(ctx)), c, sizeof c);
            return luaL_error(L, "%s belongs to %s and can't be called on a %s", a, b, c);
        }
    }
    luaL_checkstack(L, fi->nparams + 8, NULL); /* before anything is allocated */
    if (!text_ready() && !propv_ready()) /* an FText must never reach the engine as zeros */
        for (i = 0; i <= fi->nparams; i++) {
            const prop *p = i < fi->nparams ? fi->params[i] : fi->ret;
            const sdesc *sd;
            if (!p) continue;
            if (p->kind == PK_TEXT || (p->kind == PK_STRUCT && p->x0 && (!(sd = sdesc_of(L, p->x0)) || sd->texts)))
                return luaL_error(L, "this function takes a text, and texts aren't available on this build");
        }
    for (i = 0; i < fi->nparams; i++)
        if (fi->is_out[i] && !lua_istable(L, a0 + i))
            return luaL_error(L, "Tried storing reference to a Lua table for an 'Out' parameter when calling a UFunction "
                                 "but no table was on the stack");
    if (fi->parms_size > sizeof stackbuf) {
        buf = (uint8_t *)lua_newuserdatauv(L, fi->parms_size, 0); /* collected even if we raise */
        lua_insert(L, a0); /* keep the argument positions: shift a0 */
        a0++;
    }
    for (i = 0; i < fi->nparams; i++) val_init(fi->params[i], (uintptr_t)buf + fi->params[i]->offset);
    if (fi->ret) val_init(fi->ret, (uintptr_t)buf + fi->ret->offset);
    for (i = 0; i < fi->nparams; i++) {
        const prop *p = fi->params[i];
        const char *e;
        int a = a0 + i;
        if (fi->is_out[i] && p->kind != PK_STRUCT && p->kind != PK_ARRAY) continue; /* out-only: not read */
        if (fi->is_out[i] && lua_is_discard(L, a)) continue; /* 1.0.2 ffw.discard: left at its default */
        if (lua_isnil(L, a)) continue; /* the default value */
        if ((e = lua_set_value(L, (uintptr_t)buf + p->offset, p, a)) != NULL) {
            char pn[128];
            destroy_params(fi, buf, fi->nparams);
            name_to_utf8(p->name, pn, sizeof pn);
            return luaL_error(L, "parameter %s: %s", pn, e);
        }
    }
    if (!(ctx = obj_alive(ctx) ? ctx : 0)) { destroy_params(fi, buf, fi->nparams); return luaL_error(L, "the object died during argument conversion"); }
    call_pe(ctx, fn, buf);
    g_calls++;
    for (i = 0; i < fi->nparams; i++)
        if (fi->is_out[i] && !lua_is_discard(L, a0 + i)) write_out(L, fi->params[i], (uintptr_t)buf + fi->params[i]->offset, a0 + i);
    if (fi->has_ret) {
        if (into && fi->ret->kind == PK_STRUCT) { write_out(L, fi->ret, (uintptr_t)buf + fi->ret->offset, into); lua_pushvalue(L, into); }
        else lua_push_local(L, (uintptr_t)buf + fi->ret->offset, fi->ret, 0);
        nret = 1;
    }
    destroy_params(fi, buf, fi->nparams);
    return nret;
}
/* ffw.into(fn, out, obj, ...): fn(obj, ...) with its struct answer written into the table out (returned), no new table
 * (a position, direction or rotation read every frame made a fresh table each
 * time, ~180 bytes). Same checks as a call (arity, the object's class, a static function's default object); a function
 * that doesn't return a struct is an error. The table is passed down (no global flag), so a call nested inside the game
 * function (a hook calling back into Lua) can't write into it. */
static int f_into(lua_State *L) {
    uobj *u = test_obj(L, 1);
    uintptr_t fn = u ? objref_get(&u->r) : 0, ctx;
    const fninfo *fi;
    if (!fn || !(u->kind & K_FUNCTION)) return luaL_error(L, "ffw.into: the first argument isn't a function");
    luaL_checktype(L, 2, LUA_TTABLE);
    if (!(ctx = lua_to_obj(L, 3))) return luaL_error(L, "ffw.into: the object isn't valid");
    if (!(fi = fn_info(fn))) return luaL_error(L, "out of memory");
    if (!fi->has_ret || !fi->ret || fi->ret->kind != PK_STRUCT) return luaL_error(L, "ffw.into: the function doesn't return a struct");
    return call_fi(L, ctx, fn, fi, 4, 2);
}
/* obj.Func: one closure per function, called as obj:Func(...) or obj.Func(...) (then the last looked-up object) */
typedef struct { objref fnref; const fninfo *fi; } ufn; /* fi is valid while fnref is */
static int fn_closure(lua_State *L) {
    ufn *f = (ufn *)lua_touserdata(L, lua_upvalueindex(1));
    uintptr_t fn = objref_get(&f->fnref), ctx;
    uobj *u;
    int a0;
    if (!fn) return luaL_error(L, "this function's class was unloaded");
    if ((u = test_obj(L, 1)) != NULL) { /* obj:Func(...) */
        if (!(ctx = objref_get(&u->r))) return luaL_error(L, "Tried calling a member function but the UObject instance is nullptr");
        a0 = 2;
    } else { /* obj.Func(...): any other userdata first is dropped as self (UE4SS) */
        if (!(ctx = objref_get(&g_last))) return luaL_error(L, "Tried calling a member function but the UObject instance is nullptr");
        a0 = lua_type(L, 1) == LUA_TUSERDATA ? 2 : 1;
    }
    if (!f->fi) f->fi = fn_info(fn);
    return call_fi(L, ctx, fn, f->fi, a0, 0);
}
static void push_fn_closure(lua_State *L, uintptr_t fn) {
    ufn *f = (ufn *)lua_newuserdatauv(L, sizeof *f, 0);
    objref_make(fn, &f->fnref);
    f->fi = fn_info(fn);
    lua_pushcclosure(L, fn_closure, 1);
}

/* ==================================================== classes by argument ==== */
int find_by_name(const char *s, size_t n, uintptr_t *out, int cap);
int lua_classes_arg(lua_State *L, int i, uintptr_t *out, int cap) { /* handle, full path, or short name (every match) */
    if (lua_type(L, i) == LUA_TSTRING) {
        size_t n;
        const char *s = lua_tolstring(L, i, &n);
        uintptr_t all[64];
        int m, j, k = 0;
        if (memchr(s, '/', n)) { uintptr_t c = find_path(s, n); if (c && is_a(c, E.cls_class) && cap) { out[0] = c; return 1; } return 0; }
        m = find_by_name(s, n, all, 64);
        for (j = 0; j < m && k < cap; j++)
            if (is_a(all[j], E.cls_class)) out[k++] = all[j];
        return k;
    }
    {
        uintptr_t c = lua_to_obj(L, i);
        if (c && is_a(c, E.cls_class) && cap) { out[0] = c; return 1; }
    }
    return 0;
}

/* ================================================================= ffw.* ==== */
static uintptr_t g_listbuf[65536];
static int f_now(lua_State *L) { lua_pushnumber(L, rt_ticks_to_us(rt_ticks())); return 1; }
static int f_find(lua_State *L) { size_t n; const char *s = luaL_checklstring(L, 1, &n); uintptr_t o = find_path(s, n); if (o) lua_push_obj(L, o); else lua_pushnil(L); return 1; }
static int f_list(lua_State *L) { /* ffw.list(class, derived [, t]) -> live objects; t given: refilled, no garbage */
    uintptr_t cls[8];
    int nc = lua_classes_arg(L, 1, cls, 8), n = 0, i, c, old = 0, derived = lua_toboolean(L, 2);
    if (lua_istable(L, 3)) { lua_settop(L, 3); old = (int)lua_rawlen(L, 3); }
    else { lua_settop(L, 2); lua_createtable(L, 0, 0); }
    for (c = 0; c < nc; c++) {
        int m = find_all_of(cls[c], derived, g_listbuf, 65536);
        for (i = 0; i < m; i++) { lua_push_obj(L, g_listbuf[i]); lua_rawseti(L, -2, ++n); }
    }
    for (i = n + 1; i <= old; i++) { lua_pushnil(L); lua_rawseti(L, -2, i); }
    return 1;
}
static int f_fill(lua_State *L) { /* ffw.fill(obj, "StructProp", t) -> t with the struct's fields: no garbage */
    uintptr_t o = lua_to_obj(L, 1);
    size_t n;
    const char *k = luaL_checklstring(L, 2, &n);
    const prop *p;
    const sdesc *d;
    int i;
    luaL_checktype(L, 3, LUA_TTABLE);
    lua_settop(L, 3);
    if (!o || !(p = prop_find(uo_class(o), k, n)) || p->kind != PK_STRUCT || !(d = sdesc_of(L, p->x0))) return 0;
    for (i = 0; i < d->n; i++) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, d->f[i].nameref);
        lua_push_local(L, o + p->offset + d->f[i].p->offset, d->f[i].p, 0);
        lua_rawset(L, 3);
    }
    return 1;
}
void find_stats(uint64_t *created, uint64_t *deleted, uint32_t *indexed_slots);
static int f_stats(lua_State *L) {
    uint64_t cr, de;
    uint32_t ix;
    size_t ab, abl, as;
    find_stats(&cr, &de, &ix);
    rt_alloc_stats(&ab, &abl, &as);
    lua_createtable(L, 0, 16);
    lua_pushinteger(L, obj_count()); lua_setfield(L, -2, "objects");
    lua_pushinteger(L, name_count()); lua_setfield(L, -2, "names");
    lua_pushinteger(L, find_walks()); lua_setfield(L, -2, "walks");
    lua_pushinteger(L, (lua_Integer)cr); lua_setfield(L, -2, "created");
    lua_pushinteger(L, (lua_Integer)de); lua_setfield(L, -2, "deleted");
    lua_pushinteger(L, (lua_Integer)g_calls); lua_setfield(L, -2, "calls");
    lua_pushinteger(L, (lua_Integer)g_reads); lua_setfield(L, -2, "reads");
    lua_pushinteger(L, (lua_Integer)g_writes); lua_setfield(L, -2, "writes");
    lua_pushinteger(L, (lua_Integer)g_hn); lua_setfield(L, -2, "handles");
    lua_pushinteger(L, (lua_Integer)g_kcn); lua_setfield(L, -2, "members");
    lua_pushinteger(L, (lua_Integer)ab); lua_setfield(L, -2, "lua_bytes");
    lua_pushinteger(L, (lua_Integer)as); lua_setfield(L, -2, "lua_slabs");
    lua_pushinteger(L, (lua_Integer)sched_frame_no()); lua_setfield(L, -2, "frame");
    return 1;
}
static int f_props(lua_State *L) { /* ffw.props(obj or class) -> { {name, type, offset, size}, ... } (own + inherited) */
    uintptr_t o = lua_to_obj(L, 1), s, f;
    int k = 0, depth;
    lua_createtable(L, 0, 0);
    if (!o) return 1;
    if (!is_a(o, E.cls_struct)) o = uo_class(o);
    for (s = o, depth = 0; s && depth < 64; s = *(uintptr_t *)(s + US_SUPER), depth++)
        for (f = *(uintptr_t *)(s + US_CPROPS); f; f = *(uintptr_t *)(f + FF_NEXT)) {
            const prop *p = prop_of_field(f);
            if (!p) continue;
            lua_createtable(L, 4, 0);
            lua_push_name(L, p->name); lua_rawseti(L, -2, 1);
            lua_pushstring(L, pkind_name(p->kind)); lua_rawseti(L, -2, 2);
            lua_pushinteger(L, p->offset); lua_rawseti(L, -2, 3);
            lua_pushinteger(L, p->size); lua_rawseti(L, -2, 4);
            lua_rawseti(L, -2, ++k);
        }
    return 1;
}
static int f_path(lua_State *L) { uintptr_t o = lua_to_obj(L, 1); char b[1100]; if (!o) return 0; obj_path(o, b, sizeof b); lua_pushstring(L, b); return 1; }
static int f_dir(lua_State *L) { lua_pushstring(L, rt_dir()); return 1; }
static int f_counts(lua_State *L) { /* ffw.counts() -> calls, reads, writes so far (1.0.1: no table, so a section can be timed) */
    lua_pushinteger(L, (lua_Integer)g_calls);
    lua_pushinteger(L, (lua_Integer)g_reads);
    lua_pushinteger(L, (lua_Integer)g_writes);
    return 3;
}
static int f_engine(lua_State *L) { lua_push_obj(L, *E.gengine); return 1; }
static int f_world(lua_State *L) { lua_push_obj(L, *E.gworld); return 1; }
static int f_class(lua_State *L) { uintptr_t o = lua_to_obj(L, 1); if (!o) return 0; lua_push_name(L, uo_name(uo_class(o))); return 1; }
/* ---- a Blueprint function's bytecode and its operands (read only) ---- */
/* A name read that can't run off the pool: the entry has to start and end inside a written block (blocks are 128 KB). */
static int name_safe(FName n, char *out, size_t cap) {
    uint32_t cur = *(uint32_t *)(E.pool + 0x8), cursor = *(uint32_t *)(E.pool + 0xC), blk = n.cmp >> 16, off = (n.cmp & 0xFFFFu) * 2u, end;
    uint16_t h;
    if (blk > cur) return 0;
    end = blk < cur ? 0x20000u : cursor;
    if (off + 2 > end) return 0;
    memcpy(&h, (const void *)(((uintptr_t *)(E.pool + 0x10))[blk] + off), 2);
    if (!(h >> 6) || off + 2 + (h >> 6) * ((h & 1) + 1u) > end) return 0;
    name_to_utf8(n, out, cap);
    return 1;
}
static int f_script(lua_State *L) { /* ffw.script(fn) -> its bytecode as a string ("" for natives) */
    uintptr_t f = lua_to_obj(L, 1);
    const TArray *sc;
    if (!f || !is_a(f, E.cls_function)) return 0;
    sc = (const TArray *)(f + US_SCRIPT);
    if (!sc->data || sc->num <= 0 || sc->num > (1 << 24)) { lua_pushliteral(L, ""); return 1; }
    lua_pushlstring(L, (const char *)sc->data, (size_t)sc->num);
    return 1;
}
static int f_nameof(lua_State *L) { /* ffw.nameof(comparisonIndex [, number]) -> the name, or nil */
    lua_Integer c = luaL_checkinteger(L, 1), num = luaL_optinteger(L, 2, 0);
    FName n;
    char b[1100];
    if (c < 0 || c > 0xFFFFFFFFll || num < 0 || num > 0xFFFFFFFFll) return 0;
    n.cmp = (uint32_t)c;
    n.num = (uint32_t)num;
    if (!name_safe(n, b, sizeof b)) return 0;
    lua_pushstring(L, b);
    return 1;
}
static int live_object(uintptr_t a) {
    uint32_t idx;
    return a >= 0x10000 && !(a & 7) && safe_read(a + UO_INDEX, &idx, 4) && idx < obj_count() && obj_at(idx) == a;
}
static int f_ptrname(lua_State *L) { /* ffw.ptrname(address) -> "Class path" of a live UObject, "FieldClass Owner.Name" of a property, or nil */
    uintptr_t a = (uintptr_t)luaL_checkinteger(L, 1), fcls = 0, owner = 0;
    FName fcn, nm;
    char b[1100], c[200], o[300];
    size_t k;
    if (live_object(a)) {
        obj_path(a, b, sizeof b);
        name_to_utf8(uo_name(uo_class(a)), c, sizeof c);
        lua_pushfstring(L, "%s %s", c, b);
        return 1;
    }
    if (a < 0x10000 || (a & 7) || !safe_read(a + FF_CLASS, &fcls, 8) || !safe_read(fcls + FFC_NAME, &fcn, 8) || !name_safe(fcn, c, sizeof c))
        return 0;
    k = strlen(c);
    if (k < 8 || strcmp(c + k - 8, "Property") || !safe_read(a + FF_NAME, &nm, 8) || !name_safe(nm, b, sizeof b)) return 0;
    o[0] = 0;
    if (safe_read(a + FF_OWNER, &owner, 8) && (owner & 1) && live_object(owner & ~(uintptr_t)1)) /* FFieldVariant: bit 0 marks a UObject */
        name_to_utf8(uo_name(owner & ~(uintptr_t)1), o, sizeof o);
    lua_pushfstring(L, "%s %s%s%s", c, o, o[0] ? "." : "", b);
    return 1;
}
static int f_valid(lua_State *L) { /* ffw.valid(x): true for a live object or a live view, no method lookup */
    uview *v;
    if (lua_to_obj(L, 1)) { lua_pushboolean(L, 1); return 1; }
    if ((v = (uview *)lua_test_mt(L, 1, g_mt_struct)) || (v = (uview *)lua_test_mt(L, 1, g_mt_array)) || (v = (uview *)lua_test_mt(L, 1, g_mt_map))) {
        lua_pushboolean(L, view_addr(v) != 0);
        return 1;
    }
    lua_pushboolean(L, 0);
    return 1;
}

/* ================================================================== open ==== */
static void new_mt(lua_State *L, const char *name, const void **addr, int *ref) {
    luaL_newmetatable(L, name); /* sets __name: Lua's own errors say "attempt to call a TrivialObject value" */
    if (addr) *addr = lua_topointer(L, -1);
    lua_pushvalue(L, -1);
    *ref = luaL_ref(L, LUA_REGISTRYINDEX);
    lua_pushboolean(L, 0);
    lua_setfield(L, -2, "__metatable"); /* getmetatable() gives false, like UE4SS; __index can trust argument 1 */
}
static int methods_ref(lua_State *L, const luaL_Reg *r) { lua_newtable(L); luaL_setfuncs(L, r, 0); return luaL_ref(L, LUA_REGISTRYINDEX); }
static void reg_methods(lua_State *L, const luaL_Reg *r, uint32_t mask) {
    for (; r->name; r++) {
        const char *k;
        uint32_t i;
        lua_pushstring(L, r->name); /* interned: the same address as any key with this text */
        k = lua_tostring(L, -1);
        lua_rawgeti(L, LUA_REGISTRYINDEX, r_anchor);
        lua_pushvalue(L, -2);
        lua_pushboolean(L, 1);
        lua_rawset(L, -3);
        lua_pop(L, 2);
        for (i = mk_slot(k); g_mkey[i] && g_mkey[i] != k; i = (i + 1) & (MK_SLOTS - 1)) {}
        g_mkey[i] = k;
        g_mfn[i] = r->func;
        g_mmask[i] = mask;
    }
}
/* TrivialObject: what a missing member gives. GetAddress -4097, IsValid false, any other key gives the
 * TrivialObject itself, writes are ignored, and calling it raises Lua's own "attempt to call a TrivialObject value". */
static int tr_addr(lua_State *L) { lua_pushinteger(L, (lua_Integer)(int64_t)-4097); return 1; }
static int tr_false(lua_State *L) { lua_pushboolean(L, 0); return 1; }
static int tr_index(lua_State *L) {
    const char *k = lua_type(L, 2) == LUA_TSTRING ? lua_tostring(L, 2) : NULL;
    if (k && !strcmp(k, "GetAddress")) { lua_pushcfunction(L, tr_addr); return 1; }
    if (k && (!strcmp(k, "IsValid") || !strcmp(k, "IsValidField"))) { lua_pushcfunction(L, tr_false); return 1; }
    lua_settop(L, 1);
    return 1;
}
static int tr_newindex(lua_State *L) { (void)L; return 0; }
static int tr_tostring(lua_State *L) { lua_pushliteral(L, "TrivialObject"); return 1; }

static void mt_methods(lua_State *L, int mtref, const luaL_Reg *r, lua_CFunction tostring) {
    lua_rawgeti(L, LUA_REGISTRYINDEX, mtref);
    lua_newtable(L);
    luaL_setfuncs(L, r, 0);
    lua_setfield(L, -2, "__index");
    if (tostring) { lua_pushcfunction(L, tostring); lua_setfield(L, -2, "__tostring"); }
    lua_pop(L, 1);
}

int lua_ue_open(lua_State *L) {
    static const luaL_Reg obj_m[] = {
        {"IsValid", m_isvalid}, {"GetAddress", m_getaddress}, {"GetFullName", m_getfullname}, {"GetFName", m_getfname},
        {"GetClass", m_getclass}, {"GetOuter", m_getouter}, {"IsA", m_isa}, {"type", m_type}, {"get", m_self},
        {"Get", m_self}, {"HasAnyFlags", m_hasanyflags}, {"HasAllFlags", m_hasallflags}, {"GetWorld", m_getworld},
        {NULL, NULL}};
    static const luaL_Reg struct_m[] = {{"GetSuperStruct", m_getsuper}, {"ForEachProperty", m_foreachprop},
        {"ForEachFunction", m_foreachfunc}, {NULL, NULL}};
    static const luaL_Reg class_m[] = {{"GetCDO", m_getcdo}, {"IsChildOf", m_ischildof}, {NULL, NULL}};
    static const luaL_Reg func_m[] = {{"GetFunctionFlags", m_getfnflags}, {"SetFunctionFlags", m_setfnflags}, {NULL, NULL}};
    static const luaL_Reg dt_m[] = {{"ForEachRow", m_foreachrow}, {NULL, NULL}};
    static const luaL_Reg sv_m[] = {{"IsValid", sv_isvalid}, {"GetStructAddress", sv_addr}, {"GetAddress", sv_typeaddr},
        {"GetFullName", sv_fullname}, {"GetFName", sv_fname}, {"type", sv_type}, {"ForEachProperty", sv_foreachprop},
        {"GetSuperStruct", sv_super}, {"get", m_self}, {"Get", m_self}, {NULL, NULL}};
    static const luaL_Reg ta_m[] = {{"GetArrayNum", ta_num}, {"GetArrayMax", ta_max}, {"GetArrayAddress", ta_addr},
        {"GetArrayDataAddress", ta_data}, {"IsValid", ta_isvalid}, {"Empty", ta_empty}, {"ForEach", ta_foreach},
        {"type", ta_type}, {NULL, NULL}};
    static const luaL_Reg tm_m[] = {{"Find", tm_find}, {"Add", tm_add}, {"Contains", tm_contains}, {"Remove", tm_remove},
        {"Empty", tm_empty}, {"ForEach", tm_foreach}, {"IsValid", tm_isvalid}, {"type", tm_type}, {NULL, NULL}};
    static const luaL_Reg pa_m[] = {{"get", pa_get}, {"Get", pa_get}, {"set", pa_set}, {"Set", pa_set}, {"type", pa_type}, {NULL, NULL}};
    static const luaL_Reg wk_m[] = {{"get", wk_get}, {"Get", wk_get}, {"type", wk_type}, {NULL, NULL}};
    static const luaL_Reg sp_m[] = {{"GetWeakPtr", sp_weak}, {"GetTagAtLastTest", sp_tag}, {"GetObjectID", sp_id},
        {"type", sp_type}, {NULL, NULL}};
    static const luaL_Reg bx_m[] = {{"get", bx_get}, {"Get", bx_get}, {"set", bx_set}, {"Set", bx_set}, {"type", bx_type}, {NULL, NULL}};
    static const luaL_Reg pw_m[] = {{"GetFName", pw_fname}, {"GetClass", pw_class}, {"GetFullName", pw_fullname},
        {"GetOffset_Internal", pw_offset}, {"GetInner", pw_inner}, {"GetStruct", pw_struct},
        {"GetPropertyClass", pw_propclass}, {"GetEnum", pw_enum}, {"IsValid", pw_isvalid}, {"type", pw_type}, {NULL, NULL}};
    static const luaL_Reg fc_m[] = {{"GetFName", fc_fname}, {"type", fc_type}, {NULL, NULL}};
    static const luaL_Reg el_m[] = {{"get", m_self}, {"Get", m_self}, {NULL, NULL}};
    static const luaL_Reg ffw[] = {{"now", f_now}, {"find", f_find}, {"list", f_list}, {"stats", f_stats},
        {"props", f_props}, {"path", f_path}, {"dir", f_dir}, {"engine", f_engine}, {"world", f_world},
        {"class", f_class}, {"fill", f_fill}, {"valid", f_valid}, {"script", f_script}, {"nameof", f_nameof},
        {"ptrname", f_ptrname}, {"into", f_into}, {"counts", f_counts}, {NULL, NULL}};

    g_L = L;
    if (!g_kc) { g_kccap = 1024; g_kc = (kentry *)calloc(g_kccap, sizeof *g_kc); }
    lua_newtable(L);
    r_anchor = luaL_ref(L, LUA_REGISTRYINDEX);
    reg_methods(L, obj_m, 0);
    reg_methods(L, struct_m, K_STRUCT);
    reg_methods(L, class_m, K_CLASS);
    reg_methods(L, func_m, K_FUNCTION);
    reg_methods(L, dt_m, K_DATATABLE);

    new_mt(L, MT_OBJ, &g_mt_obj, &r_mt_obj);
    lua_pushcfunction(L, obj_index); lua_setfield(L, -2, "__index");
    lua_pushcfunction(L, obj_newindex); lua_setfield(L, -2, "__newindex");
    lua_pushcfunction(L, obj_eq); lua_setfield(L, -2, "__eq");
    lua_pushcfunction(L, obj_call); lua_setfield(L, -2, "__call");
    lua_pushcfunction(L, obj_len); lua_setfield(L, -2, "__len");
    lua_pushcfunction(L, obj_tostring); lua_setfield(L, -2, "__tostring");
    lua_pop(L, 1);

    new_mt(L, MT_TRIVIAL, &g_mt_trivial, &r_trivial);
    lua_pushcfunction(L, tr_index); lua_setfield(L, -2, "__index");
    lua_pushcfunction(L, tr_newindex); lua_setfield(L, -2, "__newindex");
    lua_pushcfunction(L, tr_tostring); lua_setfield(L, -2, "__tostring");
    lua_pop(L, 1);
    luaL_unref(L, LUA_REGISTRYINDEX, r_trivial); /* the ref above was the metatable: keep the singleton instead */
    lua_newuserdatauv(L, 1, 0);
    luaL_setmetatable(L, MT_TRIVIAL);
    r_trivial = luaL_ref(L, LUA_REGISTRYINDEX);

    new_mt(L, MT_STRUCT, &g_mt_struct, &r_mt_struct);
    lua_pushcfunction(L, sv_index); lua_setfield(L, -2, "__index");
    lua_pushcfunction(L, sv_newindex); lua_setfield(L, -2, "__newindex");
    lua_pushcfunction(L, sv_tostring); lua_setfield(L, -2, "__tostring");
    lua_pop(L, 1);
    r_sv_methods = methods_ref(L, sv_m);

    new_mt(L, MT_ARRAY, &g_mt_array, &r_mt_array);
    lua_pushcfunction(L, ta_index); lua_setfield(L, -2, "__index");
    lua_pushcfunction(L, ta_newindex); lua_setfield(L, -2, "__newindex");
    lua_pushcfunction(L, ta_len); lua_setfield(L, -2, "__len");
    lua_pop(L, 1);
    r_ta_methods = methods_ref(L, ta_m);

    new_mt(L, MT_MAP, &g_mt_map, &r_mt_map);
    lua_pushcfunction(L, tm_len); lua_setfield(L, -2, "__len");
    lua_pop(L, 1);
    mt_methods(L, r_mt_map, tm_m, NULL);

    new_mt(L, MT_PARAM, &g_mt_param, &r_mt_param); lua_pop(L, 1); mt_methods(L, r_mt_param, pa_m, NULL);
    new_mt(L, MT_WEAK, &g_mt_weak, &r_mt_weak); lua_pop(L, 1); mt_methods(L, r_mt_weak, wk_m, NULL);
    new_mt(L, MT_SOFT, &g_mt_soft, &r_mt_soft); lua_pop(L, 1); mt_methods(L, r_mt_soft, sp_m, NULL);
    new_mt(L, MT_BOX, &g_mt_box, &r_mt_box); lua_pop(L, 1); mt_methods(L, r_mt_box, bx_m, NULL);
    new_mt(L, MT_PROPW, &g_mt_propw, &r_mt_propw); lua_pop(L, 1); mt_methods(L, r_mt_propw, pw_m, NULL);
    new_mt(L, MT_FCLASS, &g_mt_fclass, &r_mt_fclass); lua_pop(L, 1); mt_methods(L, r_mt_fclass, fc_m, NULL);
    new_mt(L, MT_ELEMT, NULL, &r_mt_elemt); lua_pop(L, 1); mt_methods(L, r_mt_elemt, el_m, NULL);

    lua_newuserdatauv(L, sizeof(uobj), 0); /* the invalid object: a UObject handle holding nullptr */
    memset(lua_touserdata(L, -1), 0, sizeof(uobj));
    set_mt(L, r_mt_obj);
    r_invalid = luaL_ref(L, LUA_REGISTRYINDEX);

    /* strings answer :ToString() and :get(): names, FStrings and FTexts come back as Lua strings */
    lua_pushliteral(L, "");
    lua_getmetatable(L, -1);
    lua_getfield(L, -1, "__index");
    lua_pushcfunction(L, m_self); lua_setfield(L, -2, "ToString");
    lua_pushcfunction(L, m_self); lua_setfield(L, -2, "get");
    lua_pushcfunction(L, m_self); lua_setfield(L, -2, "Get");
    lua_pop(L, 3);

    luaL_newlib(L, ffw);
    lua_setglobal(L, "ffw");
    lua_pushboolean(L, 1);
    lua_setglobal(L, "FFW_RUNTIME");
    lua_glob_open(L);
    return 0;
}
