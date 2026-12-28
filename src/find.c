/* Objects by path and live lists by class, without repeated whole-game walks.
 * - Name index: every object slot is chained under its FName id (doubly linked, so slot reuse unlinks cleanly).
 *   find_path resolves each path segment to a name id with our pool index (no name creation), walks that one
 *   chain and checks the outer chain. A hit or a miss costs a few hundred ns. Results are cached as weak refs.
 * - Lists by class come from the engine's own per-class hash (GetObjectsOfClass): no walk, and the engine skips
 *   objects that are unreachable or still loading. A whole-array walk is only the fallback if that entry point fails
 *   its check (then results are cached for the frame).
 * - The engine's create/delete listeners feed a locked event queue (any thread); the game thread drains it before
 *   each lookup and every frame. With them on, a miss is answered from the index alone: nothing walks the whole game
 *   after the startup scan. Without them a miss may rescan everything, at most every 5 s, and never for a
 *   path whose names don't exist at all. */
#include <stdio.h>
#include <stdlib.h>

#include "rt.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#define XCHG(p, v) InterlockedExchange((volatile LONG *)(p), (v))
#define PAUSE() YieldProcessor()

int objects_of_class_ready(void);
int objects_of_class(uintptr_t cls, int derived, uintptr_t *out, int cap);
void lua_handle_gone(uintptr_t o);

/* ---------------------------------------------------------------- name index ---- */
typedef struct {             /* one object slot, together: an event reads one place in memory, not three */
    int32_t next, prev;
    uint32_t name;           /* cmp id the slot is chained under, or ~0 */
    uint32_t held;           /* how many Lua handles there are of its objects, this one and deleted ones (find_held) */
} oslot;
static struct {
    oslot *s;
    uint32_t cap;
    pmap heads;              /* cmp+1 -> head slot+1 */
    uint32_t scanned;        /* slots [0, scanned) were seen by a walk */
    uint32_t walks;
    double last_full;
    int listeners;           /* 1 when the engine notifies us */
    int miss_told;           /* the first miss with listeners on logged */
} X;

static void ox_reserve(uint32_t n) {
    uint32_t nc = X.cap ? X.cap : 1u << 17, i;
    if (n <= X.cap) return;
    while (nc < n) nc *= 2;
    X.s = (oslot *)realloc(X.s, (size_t)nc * sizeof *X.s);
    if (!X.s) abort();
    for (i = X.cap; i < nc; i++) X.s[i] = (oslot){-1, -1, 0xFFFFFFFFu, 0};
    X.cap = nc;
}
static void ox_unlink(uint32_t i) {
    oslot *s = &X.s[i];
    if (s->name == 0xFFFFFFFFu) return;
    if (s->prev >= 0) X.s[s->prev].next = s->next;
    else if (s->next >= 0) pmap_put(&X.heads, (uintptr_t)s->name + 1, (void *)(uintptr_t)(s->next + 1));
    else pmap_del(&X.heads, (uintptr_t)s->name + 1);
    if (s->next >= 0) X.s[s->next].prev = s->prev;
    s->next = s->prev = -1;
    s->name = 0xFFFFFFFFu;
}
static void ox_index(uint32_t i) {
    uintptr_t o;
    uint32_t nm;
    int32_t head;
    if (i >= X.cap) ox_reserve(i + 1);
    o = obj_at(i);
    if (!o) { ox_unlink(i); return; }
    nm = uo_name(o).cmp;
    if (X.s[i].name == nm) return;
    ox_unlink(i);
    head = (int32_t)(uintptr_t)pmap_get(&X.heads, (uintptr_t)nm + 1) - 1;
    X.s[i].next = head;
    if (head >= 0) X.s[head].prev = (int32_t)i;
    pmap_put(&X.heads, (uintptr_t)nm + 1, (void *)(uintptr_t)(i + 1));
    X.s[i].name = nm;
}
static void ox_scan(uint32_t from, uint32_t to) {
    uint32_t i;
    ox_reserve(to);
    for (i = from; i < to; i++) ox_index(i);
    if (to > X.scanned) X.scanned = to;
}
void find_held(uint32_t i, int by) { /* a deletion in a slot without one never looks for a handle */
    if (i >= X.cap) ox_reserve(i + 1);
    X.s[i].held += (uint32_t)by;
}

/* ---------------------------------------------------------- event queue ---- */
typedef struct { uintptr_t obj; int32_t idx; int32_t del; } oevent;
static volatile long g_qlock;
static oevent *g_q;
static uint32_t g_qn, g_qcap;
static uint64_t g_created, g_deleted;

void find_on_event(uintptr_t obj, int32_t idx, int del) { /* any thread */
    while (XCHG(&g_qlock, 1)) PAUSE();
    if (g_qn == g_qcap) {
        uint32_t nc = g_qcap ? g_qcap * 2 : 4096;
        oevent *nq = (oevent *)realloc(g_q, nc * sizeof *nq);
        if (!nq) { XCHG(&g_qlock, 0); return; }
        g_q = nq;
        g_qcap = nc;
    }
    g_q[g_qn].obj = obj;
    g_q[g_qn].idx = idx;
    g_q[g_qn].del = del;
    g_qn++;
    XCHG(&g_qlock, 0);
}
void find_set_listeners(int on) { X.listeners = on; }
int find_listening(void) { return X.listeners; }

static oevent *g_drain;
static uint32_t g_draincap;
void find_drain(void) { /* game thread */
    uint32_t n, i;
    if (!g_qn) return;
    while (XCHG(&g_qlock, 1)) PAUSE();
    n = g_qn;
    if (n > g_draincap) {
        oevent *nd = (oevent *)realloc(g_drain, n * sizeof *nd);
        if (nd) { g_drain = nd; g_draincap = n; } else n = g_draincap;
    }
    memcpy(g_drain, g_q, n * sizeof *g_q);
    memmove(g_q, g_q + n, (g_qn - n) * sizeof *g_q);
    g_qn -= n;
    XCHG(&g_qlock, 0);
    for (i = 0; i < n; i++) {
        uint32_t idx = (uint32_t)g_drain[i].idx;
        if (idx >= X.cap) ox_reserve(idx + 1);
        if (g_drain[i].del) {
            g_deleted++;
            if (X.s[idx].name != 0xFFFFFFFFu && !obj_at(idx)) ox_unlink(idx);
            if (X.s[idx].held) lua_handle_gone(g_drain[i].obj);
        } else {
            g_created++;
            ox_index(idx);
        }
    }
}

/* ---------------------------------------------------------------- paths ---- */
typedef struct { uint32_t h, len; char *path; objref ref; FName last; } pcache;
static pcache *g_pc;
static uint32_t g_pccap, g_pcn;

static pcache *pc_slot(const char *p, size_t n, uint32_t h, int create) {
    uint32_t i, mask;
    if (!g_pccap) {
        if (!create) return NULL;
        g_pccap = 1024;
        g_pc = (pcache *)calloc(g_pccap, sizeof *g_pc);
    }
    if (create && (g_pcn + 1) * 2 >= g_pccap) { /* grow */
        pcache *old = g_pc;
        uint32_t oc = g_pccap, j;
        g_pccap *= 2;
        g_pc = (pcache *)calloc(g_pccap, sizeof *g_pc);
        g_pcn = 0;
        for (j = 0; j < oc; j++)
            if (old[j].path) { pcache *s = pc_slot(old[j].path, old[j].len, old[j].h, 1); *s = old[j]; g_pcn++; }
        free(old);
    }
    mask = g_pccap - 1;
    for (i = h & mask; g_pc[i].path; i = (i + 1) & mask)
        if (g_pc[i].h == h && g_pc[i].len == n && !memcmp(g_pc[i].path, p, n)) return &g_pc[i];
    if (!create) return NULL;
    return &g_pc[i];
}

/* Split "/Pkg/Name.Obj:Sub" into segments. Returns the count, or -1 for more than 16. */
#define MAXSEG 16
static int split_path(const char *p, size_t n, const char *seg[MAXSEG], size_t slen[MAXSEG]) {
    size_t i, start = 0;
    int k = 0, first = 1;
    for (i = 0; i <= n; i++) {
        if (i == n || ((p[i] == '.' || p[i] == ':') && (!first || i > 0))) {
            if (i > start) {
                if (k == MAXSEG) return -1;
                seg[k] = p + start;
                slen[k] = i - start;
                k++;
            }
            start = i + 1;
            first = 0;
        }
    }
    return k;
}

/* 0 = not found; *nonames = 1 when a segment's name doesn't exist at all (nothing by that path can be loaded, so a
 * rescan can't help). */
static uintptr_t resolve(const char *p, size_t n, int *nonames, FName *last) {
    const char *seg[MAXSEG];
    size_t slen[MAXSEG];
    FName id[MAXSEG];
    int k = split_path(p, n, seg, slen), j;
    int32_t i;
    *nonames = 0;
    if (k <= 0) { *nonames = 1; return 0; }
    for (j = 0; j < k; j++) {
        id[j] = name_find(seg[j], slen[j], 0);
        if (id[j].cmp == 0xFFFFFFFFu) { *nonames = 1; return 0; }
    }
    *last = id[k - 1];
    for (i = (int32_t)(uintptr_t)pmap_get(&X.heads, (uintptr_t)id[k - 1].cmp + 1) - 1; i >= 0; i = X.s[i].next) {
        uintptr_t o = obj_at((uint32_t)i), q;
        FName nm;
        if (!o) continue;
        nm = uo_name(o);
        if (nm.cmp != id[k - 1].cmp || nm.num != id[k - 1].num) continue;
        q = uo_outer(o);
        for (j = k - 2; j >= 0 && q; j--, q = uo_outer(q)) {
            FName qn = uo_name(q);
            if (qn.cmp != id[j].cmp || qn.num != id[j].num) break;
        }
        if (j < 0 && !q && obj_findable(o)) return o;
    }
    return 0;
}

/* With the listeners
 * on, every object is indexed as it's created and unlinked as it's deleted, so a miss means it isn't loaded. Only a
 * rename sends no event, and paths name assets and classes, which a shipped game doesn't rename: no rescan. Without listeners: every 5 s. */
static int rescan_allowed(void) {
    if (X.listeners) return 0;
    if (X.last_full == 0.0) return 1; /* the first one is always allowed */
    return rt_ms() - X.last_full > 5000.0;
}
static void rescan_all(void) {
    X.last_full = rt_ms();
    X.walks++;
    ox_scan(0, obj_count());
}

uintptr_t find_path(const char *p, size_t n) {
    uint32_t h = hash_str(p, n);
    pcache *c;
    uintptr_t o;
    int nonames;
    FName last = {0, 0};
    find_drain();
    c = pc_slot(p, n, h, 0);
    if (c && (o = objref_get(&c->ref)) != 0) {
        FName nm = uo_name(o);
        if (nm.cmp == c->last.cmp && nm.num == c->last.num) return o; /* not renamed since */
    }
    if (X.scanned < obj_count() && !X.listeners) ox_scan(X.scanned, obj_count()); /* new slots since last time */
    o = resolve(p, n, &nonames, &last);
    if (!o && !nonames && rescan_allowed()) { /* renames send no event; reused slots without listeners */
        uint64_t t0 = rt_ticks();
        rescan_all();
        o = resolve(p, n, &nonames, &last);
        rt_log("find: rescanned all %u objects for %.*s in %.1f ms (%s). At most every 5 s (the engine's listeners are off).",
               obj_count(), (int)n, p, rt_ticks_to_us(rt_ticks() - t0) / 1000.0, o ? "found" : "still missing");
    } else if (!o && !nonames && X.listeners && !X.miss_told) {
        X.miss_told = 1;
        rt_log("find: first miss (%.*s: not loaded) answered from the live index, no whole-game rescan (it worked)", (int)n, p);
    }
    if (o) {
        if (!c) {
            c = pc_slot(p, n, h, 1);
            c->h = h;
            c->len = (uint32_t)n;
            c->path = (char *)malloc(n + 1);
            memcpy(c->path, p, n);
            c->path[n] = 0;
            g_pcn++;
        }
        objref_make(o, &c->ref);
        c->last = last;
    }
    return o;
}

void find_reset(void) {
    uint32_t i;
    for (i = 0; i < g_pccap; i++) memset(&g_pc[i].ref, 0, sizeof g_pc[i].ref);
}

/* ------------------------------------------------------------- lists by class ---- */
uint32_t find_walks(void) { return X.walks; }
static struct { uintptr_t cls; int derived; uint64_t frame; uintptr_t *it; int n; } g_walkc[8]; /* fallback cache */

/* Live, non-CDO objects of cls (and subclasses when derived). The engine's per-class hash when available. */
int find_all_of(uintptr_t cls, int derived, uintptr_t *out, int cap) {
    int k = 0, s;
    uint32_t i, n;
    uint64_t fr = sched_frame_no();
    if (!cls || !obj_alive(cls)) return 0;
    if (objects_of_class_ready()) return objects_of_class(cls, derived, out, cap);
    for (s = 0; s < 8; s++) /* fallback: a whole-array walk, at most once per class per frame */
        if (g_walkc[s].cls == cls && g_walkc[s].derived == derived && g_walkc[s].frame == fr && g_walkc[s].it) {
            for (i = 0; i < (uint32_t)g_walkc[s].n && k < cap; i++)
                if (obj_findable(g_walkc[s].it[i])) out[k++] = g_walkc[s].it[i];
            return k;
        }
    X.walks++;
    n = obj_count();
    for (i = 0; i < n && k < cap; i++) {
        uintptr_t o = obj_at(i);
        if (!o || (*(uint32_t *)(o + UO_FLAGS) & RF_CLASSDEFAULTOBJECT) || !obj_findable(o)) continue;
        if (derived ? struct_is_child_of(uo_class(o), cls) : uo_class(o) == cls) out[k++] = o;
    }
    s = (int)(X.walks & 7);
    free(g_walkc[s].it);
    g_walkc[s].it = (uintptr_t *)malloc((size_t)(k ? k : 1) * sizeof(uintptr_t));
    if (g_walkc[s].it) memcpy(g_walkc[s].it, out, (size_t)k * sizeof(uintptr_t));
    g_walkc[s].cls = cls;
    g_walkc[s].derived = derived;
    g_walkc[s].frame = fr;
    g_walkc[s].n = k;
    if (X.walks <= 3) rt_log("find: walked all %u objects for a class list (the engine's class hash is off)", n);
    return k;
}

void find_stats(uint64_t *created, uint64_t *deleted, uint32_t *indexed_slots) {
    *created = g_created;
    *deleted = g_deleted;
    *indexed_slots = X.scanned;
}
void find_init(void) { /* game thread, once, after the listeners are installed */
    double t0 = rt_ms();
    ox_scan(0, obj_count());
    rt_log("find: indexed %u objects by name in %.1f ms", X.scanned, rt_ms() - t0);
}

/* All live objects named exactly s (any outer). For short class names. A miss rescans like find_path. */
int find_by_name(const char *s, size_t n, uintptr_t *out, int cap) {
    FName id;
    int32_t i;
    int k = 0, pass;
    find_drain();
    if (X.scanned < obj_count() && !X.listeners) ox_scan(X.scanned, obj_count());
    id = name_find(s, n, 0);
    if (id.cmp == 0xFFFFFFFFu) return 0;
    for (pass = 0; pass < 2 && !k; pass++) {
        if (pass) {
            if (!rescan_allowed()) break;
            rescan_all();
        }
        for (i = (int32_t)(uintptr_t)pmap_get(&X.heads, (uintptr_t)id.cmp + 1) - 1; i >= 0 && k < cap; i = X.s[i].next) {
            uintptr_t o = obj_at((uint32_t)i);
            FName nm;
            if (!o) continue;
            nm = uo_name(o);
            if (nm.cmp == id.cmp && nm.num == id.num && obj_findable(o)) out[k++] = o;
        }
    }
    return k;
}
