/* Engine allocator (GMalloc), FText, object listeners, object construction, per-class object lists, GC write barrier.
 * Addresses and layouts come from reading the 0.4.0.0 exe offline. 0.4.0.1 has the same code at other addresses. Every entry
 * point is checked against its first bytes (or a jump, when another tool hooked it) before use. A feature whose check
 * fails stays off and logs why. The rest of the runtime works without it. */
#include <stdio.h>
#include <stdlib.h>

#include "rt.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#define RVA_FTEXT_FROMVIEW (g_rva[A_FTEXT_FROMVIEW])
#define RVA_FTEXT_TOSTRING (g_rva[A_FTEXT_TOSTRING])
#define RVA_FTEXT_DTOR (g_rva[A_FTEXT_DTOR])
#define RVA_FTEXT_COPY (g_rva[A_FTEXT_COPY])
#define RVA_FNAME_VIEW (g_rva[A_FNAME_VIEW])
#define RVA_STATICLOADOBJECT (g_rva[A_STATICLOADOBJECT])
#define RVA_COPYCOMPLETE (g_rva[A_COPYCOMPLETE])   /* FProperty::CopyCompleteValue(this, Dest, Src) */
#define RVA_INITVALUE (g_rva[A_INITVALUE])      /* FProperty::InitializeValue(this, Dest) */
#define RVA_DESTROYVALUE (g_rva[A_DESTROYVALUE])   /* FProperty::DestroyValue(this, Dest) */
#define RVA_INTPROP_VT (g_rva[A_INTPROP_VT])     /* FIntProperty's vtable: the self-check of the slot layout the wrappers use */
#define RVA_MAP_ADD (g_rva[A_MAP_ADD])        /* UBlueprintMapLibrary::GenericMap_Add(Map, MapProperty, Key, Value) */
#define RVA_MAP_REMOVEPAIR (g_rva[A_MAP_REMOVEPAIR]) /* FScriptMapHelper::RemovePair(Helper, Key) */
#define RVA_MAP_EMPTY (g_rva[A_MAP_EMPTY])      /* FScriptMapHelper::EmptyValues(Helper, Slack) */
#define RVA_ADD_DEL_LISTENER (g_rva[A_ADD_DEL_LISTENER])
#define RVA_REM_DEL_LISTENER (g_rva[A_REM_DEL_LISTENER])
#define RVA_GET_OBJECTS_OF_CLASS (g_rva[A_GET_OBJECTS_OF_CLASS])
#define RVA_MARK_REACHABLE (g_rva[A_MARK_REACHABLE])
#define RVA_GC_REACH_PENDING (g_rva[A_GC_REACH_PENDING])   /* GIsIncrementalReachabilityPending (byte) */
#define RVA_GTRANSIENTPKG (g_rva[A_GTRANSIENTPKG])
#define RVA_GGAMETHREADID (g_rva[A_GGAMETHREADID])
#define RVA_FRAME_STEP (g_rva[A_FRAME_STEP])     /* FFrame::Step(this, Context, Result): GNatives[*Code++](Context, *this, Result) */
#define GMALLOC_SLOT_MALLOC 5
#define GMALLOC_SLOT_REALLOC 7
#define GMALLOC_SLOT_FREE 9

static const uint8_t B_FROMVIEW[10] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x50};
static const uint8_t B_TOSTRING[10] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9, 0xE8};
static const uint8_t B_FTDTOR[10] = {0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x09, 0x48, 0x85, 0xC9};
static const uint8_t B_FTCOPY[10] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20};
static const uint8_t B_FNVIEW[12] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x44, 0x8B, 0x52, 0x08, 0x48, 0x8B};
static const uint8_t B_SLO[12] = {0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0xAC};
static const uint8_t B_COPYC[16] = {0x49, 0x3B, 0xD0, 0x74, 0x38, 0x53, 0x56, 0x57, 0x48, 0x83, 0xEC, 0x40, 0x8B, 0x41, 0x38, 0x49};
static const uint8_t B_INITV[16] = {0x40, 0x56, 0x48, 0x83, 0xEC, 0x40, 0x8B, 0x41, 0x38, 0x48, 0x8B, 0xF2, 0x48, 0x0F, 0xBA, 0xE0};
static const uint8_t B_DESTV[16] = {0x40, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0xB8, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00};
static const uint8_t B_MAPADD[16] = {0x48, 0x85, 0xC9, 0x0F, 0x84, 0xCD, 0x00, 0x00, 0x00, 0x53, 0x48, 0x81, 0xEC, 0xB0, 0x00, 0x00};
static const uint8_t B_MAPREM[16] = {0x48, 0x83, 0xEC, 0x48, 0x48, 0x8B, 0x01, 0x48, 0x89, 0x54, 0x24, 0x28, 0x48, 0x8D, 0x54, 0x24};
static const uint8_t B_MAPEMPTY[16] = {0x40, 0x55, 0x56, 0x57, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x38, 0x8B, 0xEA, 0x48, 0x8B, 0xF1, 0x0F};
static const uint8_t B_ADDDEL[9] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8D, 0x0D}; /* up to its lea's displacement, which moves */
static const uint8_t B_REMDEL[10] = {0x48, 0x89, 0x54, 0x24, 0x10, 0x48, 0x83, 0xEC, 0x28, 0x48};
static const uint8_t B_GOOC[10] = {0x48, 0x83, 0xEC, 0x48, 0x48, 0x8D, 0x44, 0x24, 0x58, 0x48};
static const uint8_t B_MARK[10] = {0x48, 0x83, 0xEC, 0x28, 0x8B, 0x51, 0x0C, 0x48, 0x8D, 0x0D};
static const uint8_t B_SCO[10] = {0x4C, 0x8B, 0xDC, 0x55, 0x53, 0x49, 0x8D, 0xAB, 0xF8, 0xFD};
static const uint8_t B_STEP[16] = {0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0x6C};

/* The function at rva if its first bytes match, or it starts with a jump (hooked by another tool). */
static void *entry(uint32_t rva, const uint8_t *want, size_t n, const char *what) {
    uint8_t b[16];
    if (!safe_read(E.base + rva, b, n)) { rt_log("engine: %s unreadable", what); return NULL; }
    if (!memcmp(b, want, n) || b[0] == 0xE9 || (b[0] == 0xFF && b[1] == 0x25)) return (void *)(E.base + rva);
    rt_log("engine: %s bytes differ, that feature stays off", what);
    return NULL;
}

/* ------------------------------------------------------------ GMalloc ---- */
typedef void *(*fm_malloc)(void *self, size_t n, uint32_t align);
typedef void *(*fm_realloc)(void *self, void *p, size_t n, uint32_t align);
typedef void (*fm_free)(void *self, void *p);
static int g_gm_ok;

int gm_ready(void) { return g_gm_ok; }
void *gm_malloc(size_t n, uint32_t align) {
    void *m = (void *)*E.gmalloc;
    return ((fm_malloc)(*(uintptr_t **)m)[GMALLOC_SLOT_MALLOC])(m, n, align);
}
void *gm_realloc(void *p, size_t n, uint32_t align) {
    void *m = (void *)*E.gmalloc;
    return ((fm_realloc)(*(uintptr_t **)m)[GMALLOC_SLOT_REALLOC])(m, p, n, align);
}
void gm_free(void *p) {
    void *m = (void *)*E.gmalloc;
    if (p) ((fm_free)(*(uintptr_t **)m)[GMALLOC_SLOT_FREE])(m, p);
}

/* ---------------------------------------------------------------- FText ---- */
/* FText = { ITextData* (intrusive refcount at +0x8); uint32 Flags } = 0x10 bytes. */
typedef struct { const uint16_t *data; int32_t len; } fstringview;
typedef void *(*ft_fromview)(void *out, const fstringview *v);
typedef const FString *(*ft_tostring)(const void *text);
typedef void (*ft_dtor)(void *text);
typedef void *(*ft_copy)(void *dst, const void *src);
static ft_fromview g_ft_fromview;
static ft_tostring g_ft_tostring;
static ft_dtor g_ft_dtor;
static ft_copy g_ft_copy;

int text_ready(void) { return g_ft_fromview && g_ft_tostring && g_ft_dtor && g_ft_copy; }
/* Copy-constructs dst (raw memory) from src: shares the text data (a reference count), no allocation. */
void text_copy(void *dst, const void *src) { g_ft_copy(dst, src); }
/* The text data pointer: the same pointer means the same text (FText::IdenticalTo). */
uintptr_t text_data(const void *ftext) { return *(const uintptr_t *)ftext; }
int text_from_utf8(void *ftext, const char *s, size_t n) {
    uint16_t stackw[512], *w = stackw;
    size_t i = 0, k = 0;
    fstringview v;
    if (n + 1 > 512) { w = (uint16_t *)malloc((n + 1) * 2); if (!w) return 0; }
    while (i < n) {
        uint32_t c = (uint8_t)s[i++];
        if (c >= 0xF0 && i + 2 < n + 1) { c = ((c & 7) << 18) | ((s[i] & 63) << 12) | ((s[i + 1] & 63) << 6) | (s[i + 2] & 63); i += 3; }
        else if (c >= 0xE0 && i + 1 < n + 1) { c = ((c & 15) << 12) | ((s[i] & 63) << 6) | (s[i + 1] & 63); i += 2; }
        else if (c >= 0xC0 && i < n) { c = ((c & 31) << 6) | (s[i] & 63); i += 1; }
        if (c >= 0x10000) { c -= 0x10000; w[k++] = (uint16_t)(0xD800 + (c >> 10)); w[k++] = (uint16_t)(0xDC00 + (c & 1023)); }
        else w[k++] = (uint16_t)c;
    }
    v.data = w;
    v.len = (int32_t)k;
    g_ft_fromview(ftext, &v); /* constructs into ftext (copies the chars) */
    if (w != stackw) free(w);
    return 1;
}
int text_to_utf8(const void *ftext, char *out, size_t cap) {
    const FString *s;
    int32_t n, i;
    size_t k = 0;
    if (!*(const uintptr_t *)ftext) return 0;
    s = g_ft_tostring(ftext);
    if (!s || !s->data) return 0;
    n = s->num > 0 ? s->num - 1 : 0;
    for (i = 0; i < n && k + 4 < cap; i++) {
        uint32_t c = s->data[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n) c = 0x10000 + ((c - 0xD800) << 10) + (s->data[++i] - 0xDC00);
        if (c < 0x80) out[k++] = (char)c;
        else if (c < 0x800) { out[k++] = (char)(0xC0 | c >> 6); out[k++] = (char)(0x80 | (c & 63)); }
        else if (c < 0x10000) { out[k++] = (char)(0xE0 | c >> 12); out[k++] = (char)(0x80 | ((c >> 6) & 63)); out[k++] = (char)(0x80 | (c & 63)); }
        else { out[k++] = (char)(0xF0 | c >> 18); out[k++] = (char)(0x80 | ((c >> 12) & 63)); out[k++] = (char)(0x80 | ((c >> 6) & 63)); out[k++] = (char)(0x80 | (c & 63)); }
    }
    return (int)k;
}
void text_release(void *ftext) {
    if (*(uintptr_t *)ftext) g_ft_dtor(ftext);
    memset(ftext, 0, 0x10);
}

/* ------------------------------------------------- object construction ---- */
typedef uintptr_t (*sco_fn)(const void *params);
static sco_fn g_sco;
uintptr_t engine_transient_package(void) { return *(uintptr_t *)(E.base + RVA_GTRANSIENTPKG); }
int construct_ready(void) { return g_sco != NULL; }
/* StaticConstructObject_Internal with the 0x80-byte FStaticConstructObjectParameters, all zero but these. */
uintptr_t construct_object(uintptr_t cls, uintptr_t outer, FName name, uint32_t flags) {
    uint8_t p[0x80] __attribute__((aligned(16)));
    memset(p, 0, sizeof p);
    *(uintptr_t *)(p + 0x00) = cls;
    *(uintptr_t *)(p + 0x08) = outer ? outer : engine_transient_package();
    *(FName *)(p + 0x10) = name;
    *(uint32_t *)(p + 0x18) = flags;
    return g_sco(p);
}

/* ------------------------------------------------------- loading assets ---- */
/* StaticLoadObject(UClass*, UObject* Outer, const FStringView* Name, const FStringView* Filename (must point to an
 * empty view), uint32 LoadFlags, UPackageMap*, bool bAllowReconcile, const FLinkerInstancingContext*). Game thread. */
typedef uintptr_t (*slo_fn)(uintptr_t cls, uintptr_t outer, const fstringview *name, const fstringview *file,
                            uint32_t flags, void *sandbox, unsigned char reconcile, const void *ctx);
static slo_fn g_slo;
int load_ready(void) { return g_slo != NULL; }
uintptr_t load_object(uintptr_t cls, const char *path, size_t n) {
    uint16_t w[1025];
    int k = n <= 1000 ? utf8_to_utf16(path, n, w, 1024) : -1;
    fstringview nv, fv = {NULL, 0};
    if (k < 0 || !g_slo) return 0;
    w[k] = 0;
    nv.data = w;
    nv.len = k;
    return g_slo(cls ? cls : E.cls_object, 0, &nv, &fv, 0x00002000u /* LOAD_NoWarn */, NULL, 1, NULL);
}

/* ------------------------------------------------ per-class object lists ---- */
typedef void (*gooc_fn)(uintptr_t cls, TArray *out, unsigned char derived, uint32_t excl, uint32_t excl_internal);
static gooc_fn g_gooc;
int objects_of_class_ready(void) { return g_gooc && g_gm_ok; }
/* The engine's own per-class hash (no walk). Fills out (cap) and returns the count; CDOs excluded. */
int objects_of_class(uintptr_t cls, int derived, uintptr_t *out, int cap) {
    TArray r = {NULL, 0, 0};
    int i, k = 0;
    g_gooc(cls, &r, (unsigned char)(derived != 0), RF_CLASSDEFAULTOBJECT, 0);
    for (i = 0; i < r.num && k < cap; i++) out[k++] = ((uintptr_t *)r.data)[i];
    if (r.data) gm_free(r.data);
    return k;
}

/* ------------------------------------------------------- GC write barrier ---- */
typedef void (*mark_fn)(uintptr_t obj);
static mark_fn g_mark;
/* Call after writing a UObject* into a reachable object: during incremental reachability the GC must see it. */
void gc_barrier(uintptr_t obj) {
    if (obj && g_mark && *(volatile uint8_t *)(E.base + RVA_GC_REACH_PENDING)) g_mark(obj);
}

uint32_t engine_game_thread_id(void) { return *(uint32_t *)(E.base + RVA_GGAMETHREADID); }

/* --------------------------------------------------------- listeners ---- */
void find_on_event(uintptr_t obj, int32_t idx, int del);
void find_set_listeners(int on);
typedef struct { const void *const *vt; } listener;
typedef void (*dl_fn)(uintptr_t guoa, listener *l);
static dl_fn g_add_del, g_rem_del;
static listener g_create, g_delete;
static int g_create_on, g_delete_on;

static void create_remove_locked(void) { /* +0x80 lock held by the caller */
    TArray *t = (TArray *)(E.guoa + OA_CREATEL);
    int32_t i;
    for (i = 0; i < t->num; i++)
        if (((void **)t->data)[i] == &g_create) {
            memmove((void **)t->data + i, (void **)t->data + i + 1, sizeof(void *) * (size_t)(t->num - i - 1));
            t->num--;
            break;
        }
}
static void *l_dtor(listener *self, unsigned flags) { (void)flags; return self; }
static void l_created(listener *self, uintptr_t obj, int32_t idx) { (void)self; find_on_event(obj, idx, 0); }
static void l_deleted(listener *self, uintptr_t obj, int32_t idx) { (void)self; find_on_event(obj, idx, 1); }
static void l_create_shutdown(listener *self) { /* called under the +0x80 lock: remove ourselves or exit is fatal */
    (void)self;
    find_set_listeners(0);
    if (g_create_on) { create_remove_locked(); g_create_on = 0; }
}
static void l_delete_shutdown(listener *self) {
    find_set_listeners(0);
    if (g_delete_on && g_rem_del) { g_rem_del(E.guoa, self); g_delete_on = 0; }
}
static size_t l_size(const listener *self) { (void)self; return 0; }
static const void *const VT_CREATE[3] = {(const void *)l_dtor, (const void *)l_created, (const void *)l_create_shutdown};
static const void *const VT_DELETE[4] = {(const void *)l_dtor, (const void *)l_deleted, (const void *)l_delete_shutdown, (const void *)l_size};

int listeners_install(void) {
    CRITICAL_SECTION *cs = (CRITICAL_SECTION *)(E.guoa + 0x80);
    TArray *t = (TArray *)(E.guoa + OA_CREATEL);
    if (!g_add_del || !g_rem_del || !g_gm_ok) { rt_log("listeners: off (an entry point check failed). Lists fall back to rate-limited rescans."); return 0; }
    g_create.vt = VT_CREATE;
    g_delete.vt = VT_DELETE;
    g_add_del(E.guoa, &g_delete);
    g_delete_on = 1;
    EnterCriticalSection(cs); /* create listeners: no engine add function exists on this build, add by hand */
    if (t->num == t->max) { /* grow into a new block and leave the old one alone: a notify loop on another thread
                              * may still be reading it (a few bytes, once) */
        int32_t nmax = t->max ? t->max * 2 : 4;
        void *nd = gm_malloc(sizeof(void *) * (size_t)nmax, 0);
        if (nd) {
            if (t->num) memcpy(nd, t->data, sizeof(void *) * (size_t)t->num);
            MemoryBarrier();
            t->data = nd;
            t->max = nmax;
        }
    }
    if (t->num < t->max) {
        ((void **)t->data)[t->num] = &g_create;
        MemoryBarrier();
        t->num++;
        g_create_on = 1;
    }
    LeaveCriticalSection(cs);
    find_set_listeners(g_create_on && g_delete_on);
    rt_log("listeners: delete on, create %s%s", g_create_on ? "on" : "off", g_create_on ? " (it worked: lists stay live, no rescans)" : "");
    return g_create_on;
}
/* Not needed for a normal exit (OnUObjectArrayShutdown removes us), but here for completeness. */
void listeners_remove(void) {
    if (g_create_on) {
        EnterCriticalSection((CRITICAL_SECTION *)(E.guoa + 0x80));
        create_remove_locked();
        LeaveCriticalSection((CRITICAL_SECTION *)(E.guoa + 0x80));
        g_create_on = 0;
    }
    if (g_delete_on) { g_rem_del(E.guoa, &g_delete); g_delete_on = 0; }
    find_set_listeners(0);
}

/* ------------------------------------------------- engine property code ---- */
/* The engine's own InitializeValue / CopyCompleteValue / DestroyValue (each checks the property flags itself:
 * ZeroConstructor, IsPlainOldData, NoDestructor). Off unless all three pass their byte checks and FIntProperty's vtable
 * has the slot layout they call into. */
typedef void (*pv_copy_t)(uintptr_t fp, uintptr_t dst, uintptr_t src);
typedef void (*pv_one_t)(uintptr_t fp, uintptr_t a);
static pv_copy_t g_pv_copy;
static pv_one_t g_pv_init, g_pv_destroy;
static int g_pv_ok;
int propv_ready(void) { return g_pv_ok; }
void propv_init(uintptr_t fp, uintptr_t a) { g_pv_init(fp, a); }
void propv_destroy(uintptr_t fp, uintptr_t a) { g_pv_destroy(fp, a); }
void propv_copy(uintptr_t fp, uintptr_t dst, uintptr_t src) { g_pv_copy(fp, dst, src); }

/* ------------------------------------------------------------ map helpers ---- */
/* GenericMap_Add (adds or overwrites; copies key and value), FScriptMapHelper::RemovePair and ::EmptyValues with a
 * hand-built 0x38-byte helper: {KeyProp, ValueProp, FScriptMap*, FScriptMapLayout (24 bytes from MapProperty+0x80),
 * MapFlags (byte from +0x98)}. Maps using the memory-image allocator (MapFlags & 1) are refused. */
typedef void (*map_add_t)(uintptr_t map, uintptr_t mapprop, const void *key, const void *val);
typedef unsigned char (*map_rem_t)(void *helper, const void *key);
typedef void (*map_empty_t)(void *helper, int32_t slack);
static map_add_t g_map_add;
static map_rem_t g_map_rem;
static map_empty_t g_map_empty;
int map_ready(void) { return g_map_add && g_map_rem && g_map_empty; }
int map_supported(uintptr_t mapprop) { return !(*(uint8_t *)(mapprop + 0x98) & 1); }
static void map_helper(uint8_t h[0x38], uintptr_t map, uintptr_t mapprop) {
    memset(h, 0, 0x38);
    *(uintptr_t *)(h + 0x00) = *(uintptr_t *)(mapprop + 0x70);
    *(uintptr_t *)(h + 0x08) = *(uintptr_t *)(mapprop + 0x78);
    *(uintptr_t *)(h + 0x10) = map;
    memcpy(h + 0x18, (const void *)(mapprop + 0x80), 24);
    h[0x30] = *(uint8_t *)(mapprop + 0x98);
}
void map_add(uintptr_t map, uintptr_t mapprop, const void *key, const void *val) { g_map_add(map, mapprop, key, val); }
int map_remove(uintptr_t map, uintptr_t mapprop, const void *key) {
    uint8_t h[0x38] __attribute__((aligned(16)));
    map_helper(h, map, mapprop);
    return g_map_rem(h, key) != 0;
}
void map_clear(uintptr_t map, uintptr_t mapprop) {
    uint8_t h[0x38] __attribute__((aligned(16)));
    map_helper(h, map, mapprop);
    g_map_empty(h, 0);
}


/* FFrame::Step: evaluates one script expression of a frame (hooks.c reads a Blueprint call's arguments with it). */
static step_fn g_step;
step_fn frame_step(void) { return g_step; }

/* ---------------------------------------------------------- start-up ---- */
void engine_extra_init(void) { /* boot thread, after engine_find */
    uintptr_t m = safe_ptr((uintptr_t)E.gmalloc), vt = m ? safe_ptr(m) : 0;
    uintptr_t s5 = vt ? safe_ptr(vt + 8 * GMALLOC_SLOT_MALLOC) : 0, s7 = vt ? safe_ptr(vt + 8 * GMALLOC_SLOT_REALLOC) : 0;
    uintptr_t s9 = vt ? safe_ptr(vt + 8 * GMALLOC_SLOT_FREE) : 0, lo = E.base, hi = E.base + E.image_size;
    g_gm_ok = s5 >= lo && s5 < hi && s7 >= lo && s7 < hi && s9 >= lo && s9 < hi;
    rt_log("engine: GMalloc %s", g_gm_ok ? "ok (slots 5, 7, 9 point into the exe)" : "check failed: strings we create stay off");
    g_ft_fromview = (ft_fromview)entry(RVA_FTEXT_FROMVIEW, B_FROMVIEW, 10, "FText::FromStringView");
    g_ft_tostring = (ft_tostring)entry(RVA_FTEXT_TOSTRING, B_TOSTRING, 10, "FText::ToString");
    g_ft_dtor = (ft_dtor)entry(RVA_FTEXT_DTOR, B_FTDTOR, 10, "FText::~FText");
    g_ft_copy = (ft_copy)entry(RVA_FTEXT_COPY, B_FTCOPY, 10, "FText copy");
    E.fname_view = (void (*)(FName *, const void *, int))entry(RVA_FNAME_VIEW, B_FNVIEW, 12, "FName(view, EFindName)");
    if (!E.fname_view) name_count(); /* our own index of the names instead: made here, not on the game's thread */
    g_slo = (slo_fn)entry(RVA_STATICLOADOBJECT, B_SLO, 12, "StaticLoadObject");
    g_pv_copy = (pv_copy_t)entry(RVA_COPYCOMPLETE, B_COPYC, 16, "FProperty::CopyCompleteValue");
    g_pv_init = (pv_one_t)entry(RVA_INITVALUE, B_INITV, 16, "FProperty::InitializeValue");
    g_pv_destroy = (pv_one_t)entry(RVA_DESTROYVALUE, B_DESTV, 16, "FProperty::DestroyValue");
    {
        static const uint8_t hash[3] = {0x8B, 0x02, 0xC3}, clear[7] = {0xC7, 0x02, 0x00, 0x00, 0x00, 0x00, 0xC3};
        uint8_t b[8];
        uintptr_t vt = E.base + RVA_INTPROP_VT, s31 = safe_ptr(vt + 31 * 8), s38 = safe_ptr(vt + 38 * 8);
        int slots = s31 && s38 && safe_read(s31, b, 3) && !memcmp(b, hash, 3) && safe_read(s38, b, 7) && !memcmp(b, clear, 7);
        if (!slots) rt_log("engine: FProperty vtable layout check failed: the engine's property code stays off");
        g_pv_ok = slots && g_pv_copy && g_pv_init && g_pv_destroy;
    }
    g_map_add = (map_add_t)entry(RVA_MAP_ADD, B_MAPADD, 16, "GenericMap_Add");
    g_map_rem = (map_rem_t)entry(RVA_MAP_REMOVEPAIR, B_MAPREM, 16, "FScriptMapHelper::RemovePair");
    g_map_empty = (map_empty_t)entry(RVA_MAP_EMPTY, B_MAPEMPTY, 16, "FScriptMapHelper::EmptyValues");
    /* GC flags: Unreachable is the fixed bit 0x10000000 on this build. Handles
     * die with Garbage|PendingConstruction|Unreachable|bit17 (0x90220000, what FWeakObjectPtr and ProcessEvent treat as
     * dead, plus PendingConstruction); finds also skip objects still loading (0x08400000), like the engine's lookups. */
    E.dead_static = EIF_GARBAGE | EIF_PENDINGCONSTRUCTION | 0x10000000u | 0x00020000u;
    E.find_excl = 0x08400000u;
    g_add_del = (dl_fn)entry(RVA_ADD_DEL_LISTENER, B_ADDDEL, sizeof B_ADDDEL, "AddUObjectDeleteListener");
    g_rem_del = (dl_fn)entry(RVA_REM_DEL_LISTENER, B_REMDEL, 10, "RemoveUObjectDeleteListener");
    g_gooc = (gooc_fn)entry(RVA_GET_OBJECTS_OF_CLASS, B_GOOC, 10, "GetObjectsOfClass");
    g_mark = (mark_fn)entry(RVA_MARK_REACHABLE, B_MARK, 10, "GC MarkAsReachable");
    g_sco = (sco_fn)entry(RVA_SCO, B_SCO, 10, "StaticConstructObject_Internal");
    { /* FFrame::Step, plus its read of Code at +0x20 (the offset hooks.c uses) */
        static const uint8_t code_rd[4] = {0x48, 0x8B, 0x41, 0x20};
        uint8_t b[4];
        g_step = (step_fn)entry(RVA_FRAME_STEP, B_STEP, 16, "FFrame::Step");
        if (g_step && (!safe_read(E.base + RVA_FRAME_STEP + 0x19, b, 4) || memcmp(b, code_rd, 4))) {
            rt_log("engine: FFrame::Step doesn't read Code at +0x20 here: Blueprint-call params stay off");
            g_step = NULL;
        }
    }
    rt_log("engine: FText %s, listeners %s, per-class lists %s, GC barrier %s, object construction %s, asset loading %s, "
           "name finds %s, property code %s, map helpers %s, Blueprint-call params %s", text_ready() ? "ok" : "off",
           g_add_del && g_rem_del ? "ok" : "off", g_gooc ? "ok" : "off", g_mark ? "ok" : "off", g_sco ? "ok" : "off",
           g_slo ? "ok" : "off", E.fname_view ? "ok" : "off", g_pv_ok ? "ok" : "off", map_ready() ? "ok" : "off",
           g_step ? "ok" : "off");
}
