/* Engine discovery, self-checks, names, objects, paths. */
#include <stdio.h>
#include <stdlib.h>

#include "rt.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

rt_engine E;

/* ---------------------------------------------------------------- names ---- */
/* Pool layout (FName::ToString on this exe): blocks at pool+0x10, CurrentBlock +0x8, cursor +0xC,
 * entry = u16 header (Len << 6 | hash << 1 | wide) + chars, id = block << 16 | offset / 2. */
static inline const uint8_t *name_entry(uint32_t cmp) {
    uintptr_t blk = ((uintptr_t *)(E.pool + 0x10))[cmp >> 16];
    return (const uint8_t *)(blk + (uintptr_t)(cmp & 0xFFFFu) * 2u);
}
const char *name_str(uint32_t cmp, uint32_t *len, int *wide) {
    const uint8_t *e = name_entry(cmp);
    uint16_t h;
    memcpy(&h, e, 2);
    *len = h >> 6;
    *wide = h & 1;
    return (const char *)(e + 2);
}
int name_to_utf8(FName n, char *out, size_t cap) {
    uint32_t len, i;
    int wide, k = 0;
    const char *s = name_str(n.cmp, &len, &wide);
    if (!cap) return 0;
    if (!wide) {
        if (len >= cap) len = (uint32_t)cap - 1;
        memcpy(out, s, len);
        k = (int)len;
    } else {
        const uint16_t *w = (const uint16_t *)s;
        for (i = 0; i < len && (size_t)k + 4 < cap; i++) {
            uint32_t c = w[i];
            if (c >= 0xD800 && c < 0xDC00 && i + 1 < len) c = 0x10000 + ((c - 0xD800) << 10) + (w[++i] - 0xDC00);
            if (c < 0x80) out[k++] = (char)c;
            else if (c < 0x800) { out[k++] = (char)(0xC0 | c >> 6); out[k++] = (char)(0x80 | (c & 63)); }
            else if (c < 0x10000) { out[k++] = (char)(0xE0 | c >> 12); out[k++] = (char)(0x80 | ((c >> 6) & 63)); out[k++] = (char)(0x80 | (c & 63)); }
            else { out[k++] = (char)(0xF0 | c >> 18); out[k++] = (char)(0x80 | ((c >> 12) & 63)); out[k++] = (char)(0x80 | ((c >> 6) & 63)); out[k++] = (char)(0x80 | (c & 63)); }
        }
    }
    if (n.num && (size_t)k + 12 < cap) k += snprintf(out + k, cap - (size_t)k, "_%u", n.num - 1);
    out[k < (int)cap ? k : (int)cap - 1] = 0;
    return k;
}
static inline int lc(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
int name_eq_ascii(uint32_t cmp, const char *s, size_t len) { /* FNames compare case-insensitively */
    uint32_t n, i;
    int wide;
    const char *e = name_str(cmp, &n, &wide);
    if (n != len) return 0;
    if (!wide) {
        for (i = 0; i < n; i++)
            if (lc((uint8_t)e[i]) != lc((uint8_t)s[i])) return 0;
    } else {
        const uint16_t *w = (const uint16_t *)e;
        for (i = 0; i < n; i++)
            if (w[i] > 0x7F || lc(w[i]) != lc((uint8_t)s[i])) return 0;
    }
    return 1;
}

/* Our own case-insensitive string -> id index over the pool, for a game build whose FName(view, EFindName) wasn't found: the
 * other constructor always adds. The pool only appends, so new entries are read from where we stopped. (1.0.8: only then. It
 * was 4 MB, and the ~26,000 names the game makes between the boot thread's look and the first tick went in at the first name
 * it didn't have: ~4 ms of every start.) names: how many entries were read (ffw.stats). */
static struct { uint32_t *ids; uint32_t cap, n, blk, off, names; } NI;
static uint32_t name_hash_lc(const char *s, size_t n, int wide) {
    uint32_t h = 2166136261u;
    size_t i;
    for (i = 0; i < n; i++) {
        uint32_t c = wide ? ((const uint16_t *)s)[i] : (uint8_t)s[i];
        h = (h ^ (uint32_t)lc((int)(c < 0x80 ? c : (c & 0xFF) | 0x80))) * 16777619u;
    }
    return h ? h : 1;
}
static void ni_insert(uint32_t id, uint32_t h);
static void ni_grow(void) {
    uint32_t oc = NI.cap, i;
    uint32_t *old = NI.ids;
    NI.cap = oc ? oc * 2 : (1u << 18);
    NI.ids = (uint32_t *)calloc(NI.cap * 2u, 4); /* pairs: hash, id+1 */
    NI.n = 0;
    for (i = 0; i < oc; i++)
        if (old[2 * i + 1]) ni_insert(old[2 * i + 1] - 1, old[2 * i]);
    free(old);
}
static void ni_insert(uint32_t id, uint32_t h) {
    uint32_t i, mask;
    if ((NI.n + 1) * 2 >= NI.cap) ni_grow();
    mask = NI.cap - 1;
    for (i = h & mask; NI.ids[2 * i + 1]; i = (i + 1) & mask) {}
    NI.ids[2 * i] = h;
    NI.ids[2 * i + 1] = id + 1;
    NI.n++;
}
static void ni_update(void) {
    uint32_t cur = *(uint32_t *)(E.pool + 0x8), cursor = *(uint32_t *)(E.pool + 0xC);
    while (NI.blk < cur || (NI.blk == cur && NI.off < cursor)) {
        uint32_t end = NI.blk < cur ? 0x20000u : cursor;
        uintptr_t blk = ((uintptr_t *)(E.pool + 0x10))[NI.blk];
        while (NI.off + 2 <= end) {
            uint16_t h;
            uint32_t len, bytes;
            memcpy(&h, (void *)(blk + NI.off), 2);
            len = h >> 6;
            if (!len) break;
            bytes = (h & 1) ? len * 2 : len;
            if (!E.fname_view) ni_insert((NI.blk << 16) | (NI.off >> 1), name_hash_lc((const char *)(blk + NI.off + 2), len, h & 1));
            NI.names++;
            NI.off += (2 + bytes + 1) & ~1u;
        }
        if (NI.blk == cur) break;
        NI.blk++;
        NI.off = 0;
    }
}
static uint32_t ni_lookup(const char *s, size_t n) {
    uint32_t h = name_hash_lc(s, n, 0), i, mask;
    int pass;
    for (pass = 0; pass < 2; pass++) {
        if (NI.cap) {
            mask = NI.cap - 1;
            for (i = h & mask; NI.ids[2 * i + 1]; i = (i + 1) & mask)
                if (NI.ids[2 * i] == h && name_eq_ascii(NI.ids[2 * i + 1] - 1, s, n)) return NI.ids[2 * i + 1] - 1;
        }
        if (pass == 0) ni_update(); /* maybe it was added since */
    }
    return 0xFFFFFFFFu;
}
uint32_t name_count(void) { ni_update(); return NI.names; }

/* "Foo_12" -> base "Foo", number 13 (UE's rule: digits after the last '_', no leading zero unless "0"). */
static size_t split_number(const char *s, size_t n, uint32_t *num) {
    size_t i = n, d;
    uint64_t v = 0;
    *num = 0;
    while (i > 0 && s[i - 1] >= '0' && s[i - 1] <= '9') i--;
    d = n - i;
    if (!d || i < 2 || s[i - 1] != '_' || d > 10 || (d > 1 && s[i] == '0')) return n; /* up to 10 digits */
    for (; i < n; i++) v = v * 10 + (uint64_t)(s[i] - '0');
    if (v >= 0x7FFFFFFF) return n;
    *num = (uint32_t)v + 1;
    return n - d - 1;
}

/* UTF-8 -> UTF-16 (no terminator added). Returns the number of UTF-16 units, or -1 if it doesn't fit. */
int utf8_to_utf16(const char *s, size_t n, uint16_t *w, size_t cap) {
    size_t i = 0, k = 0;
    while (i < n) {
        uint32_t c = (uint8_t)s[i++];
        if (c >= 0xF0 && i + 2 < n + 1) { c = ((c & 7) << 18) | ((s[i] & 63u) << 12) | ((s[i + 1] & 63u) << 6) | (s[i + 2] & 63u); i += 3; }
        else if (c >= 0xE0 && i + 1 < n + 1) { c = ((c & 15) << 12) | ((s[i] & 63u) << 6) | (s[i + 1] & 63u); i += 2; }
        else if (c >= 0xC0 && i < n) { c = ((c & 31) << 6) | (s[i] & 63u); i += 1; }
        if (k + 2 > cap) return -1;
        if (c >= 0x10000) { c -= 0x10000; w[k++] = (uint16_t)(0xD800 + (c >> 10)); w[k++] = (uint16_t)(0xDC00 + (c & 1023)); }
        else w[k++] = (uint16_t)c;
    }
    return (int)k;
}

/* The engine's FName ctor. The view ctor honors FNAME_Find (never adds); the WIDECHAR* one always adds. */
static FName engine_fname(const char *s, size_t len, int add) {
    FName r = {0, 0};
    uint16_t w[1025];
    int k = len <= 1000 ? utf8_to_utf16(s, len, w, 1024) : -1;
    if (k < 0) { r.cmp = 0xFFFFFFFFu; return r; }
    w[k] = 0;
    if (E.fname_view) {
        struct { const uint16_t *data; int32_t len; } v = {w, k};
        E.fname_view(&r, &v, add ? 1 : 0);
    } else if (add && E.fname_ctor) E.fname_ctor(&r, w, 1);
    else r.cmp = 0xFFFFFFFFu;
    return r;
}

FName name_find(const char *s, size_t len, int add) { /* cmp 0xFFFFFFFF: no such name */
    FName r = {0, 0};
    if (len == 4 && name_eq_ascii(0, s, 4)) return r; /* "None" */
    if (!E.fname_view) {
        size_t base = split_number(s, len, &r.num);
        if ((r.cmp = ni_lookup(s, base)) != 0xFFFFFFFFu) return r;
    }
    r = engine_fname(s, len, add);
    if (!r.cmp && !add) r.cmp = 0xFFFFFFFFu;
    return r;
}

/* -------------------------------------------------------------- objects ---- */
int obj_alive(uintptr_t o) {
    uint32_t idx;
    uintptr_t it;
    if (!o) return 0;
    idx = uo_index(o);
    if (idx >= obj_count()) return 0;
    it = item_of(idx);
    if (*(uintptr_t *)(it + ITEM_OBJ) != o) return 0;
    if (*(uint32_t *)(it + ITEM_FLAGS) & dead_iflags()) return 0;
    return !(*(uint32_t *)(o + UO_FLAGS) & (RF_BEGINDESTROYED | RF_FINISHDESTROYED));
}

int obj_findable(uintptr_t o) {
    return obj_alive(o) && !(*(uint32_t *)(item_of(uo_index(o)) + ITEM_FLAGS) & E.find_excl);
}

int objref_make(uintptr_t o, objref *r) {
    uintptr_t it;
    volatile int32_t *ser;
    int32_t s;
    r->ptr = 0;
    r->index = r->serial = 0;
    if (!obj_alive(o)) return 0;
    r->index = uo_index(o);
    it = item_of(r->index);
    ser = (volatile int32_t *)(it + ITEM_SERIAL);
    s = *ser;
    if (!s) { /* same as FUObjectArray::AllocateSerialNumber */
        volatile int32_t *prim = (volatile int32_t *)(E.guoa + OA_SERIAL);
        int32_t ns = InterlockedIncrement((volatile LONG *)prim);
        int32_t was = InterlockedCompareExchange((volatile LONG *)ser, ns, 0);
        s = was ? was : ns;
    }
    r->ptr = o;
    r->serial = (uint32_t)s;
    return 1;
}

/* FStructBaseChain (seen in execClassIsChildOf): UStruct+0x30 = array of chain pointers, +0x38 = depth. O(1). */
int struct_is_child_of(uintptr_t s, uintptr_t base) {
    int32_t nb, ns;
    uintptr_t arr;
    if (!s || !base) return 0;
    if (s == base) return 1;
    nb = *(int32_t *)(base + 0x38);
    ns = *(int32_t *)(s + 0x38);
    arr = *(uintptr_t *)(s + 0x30);
    if (arr && nb >= 0 && nb <= ns && ns < 64) return ((uintptr_t *)arr)[nb] == base + 0x30;
    { int k; for (k = 0; s && k < 64; k++, s = *(uintptr_t *)(s + US_SUPER)) if (s == base) return 1; }
    return 0;
}
int is_a(uintptr_t obj, uintptr_t cls) { return obj && cls && struct_is_child_of(uo_class(obj), cls); }

static int is_package(uintptr_t o) { return E.cls_package ? uo_class(o) == E.cls_package : !uo_outer(o); }
/* UE's GetPathName: ':' before an object whose outer isn't a package while the outer's outer is, '.' otherwise. */
int obj_path(uintptr_t o, char *out, size_t cap) {
    uintptr_t chain[32];
    int n = 0, j, k = 0;
    if (!cap) return 0;
    while (o && n < 32) { chain[n++] = o; o = uo_outer(o); }
    out[0] = 0;
    for (j = n - 1; j >= 0 && (size_t)k + 2 < cap; j--) {
        if (j != n - 1) out[k++] = (j + 2 <= n - 1 && !is_package(chain[j + 1]) && is_package(chain[j + 2])) ? ':' : '.';
        k += name_to_utf8(uo_name(chain[j]), out + k, cap - (size_t)k);
    }
    if ((size_t)k >= cap) k = (int)cap - 1;
    out[k] = 0;
    return k;
}

/* ---------------------------------------------------------- discovery ---- */
static const uint8_t PE_PROLOGUE[16] = {0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x81, 0xEC, 0x50};
static const uint8_t CTOR_PROLOGUE[16] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0xD9, 0x48, 0x8B, 0xC2, 0x48, 0x85, 0xD2, 0x74};

static int safe_name_is(uint32_t cmp, const char *z) {
    uintptr_t blk = safe_ptr(E.pool + 0x10 + 8ull * (cmp >> 16));
    uint8_t buf[66];
    uint16_t h;
    size_t n = strlen(z);
    if (!blk || n > 64 || !safe_read(blk + (cmp & 0xFFFFu) * 2u, buf, 2 + n)) return 0;
    memcpy(&h, buf, 2);
    return (h >> 6) == n && !(h & 1) && !memcmp(buf + 2, z, n);
}

/* Boot thread. Everything read here goes through safe_read until it's proven. */
int engine_find(void) {
    uint8_t hdr[0x400], b[16];
    uint32_t pe, ts, soi;
    int waited;
    E.base = (uintptr_t)GetModuleHandleW(NULL);
    if (!safe_read(E.base, hdr, sizeof hdr) || hdr[0] != 'M' || hdr[1] != 'Z') { rt_log("engine: exe header unreadable"); return 0; }
    memcpy(&pe, hdr + 0x3C, 4);
    if (pe > 0x300) { rt_log("engine: bad PE header"); return 0; }
    memcpy(&ts, hdr + pe + 8, 4);
    memcpy(&soi, hdr + pe + 24 + 56, 4);
    rt_log("engine: exe base 0x%llX, TimeDateStamp 0x%08X, SizeOfImage 0x%X", (unsigned long long)E.base, ts, soi);
    /* the build it was made for: built in; another: found in the exe once, remembered in ffbqol_anchors.txt (anchors.c) */
    if (!anchors_resolve(E.base, ts, soi)) return 0;
    E.image_size = soi;
    E.dead_static = EIF_GARBAGE | EIF_PENDINGCONSTRUCTION; /* engine_extra adds the async-loading flags */
    E.guoa = E.base + RVA_GUOA;
    E.pool = E.base + RVA_NAMEPOOL;
    E.gengine = (uintptr_t *)(E.base + RVA_GENGINE);
    E.gworld = (uintptr_t *)(E.base + RVA_GWORLD);
    E.gmalloc = (uintptr_t *)(E.base + RVA_GMALLOC);
    E.process_internal = E.base + RVA_PROCESSINTERNAL;
    if (!safe_read(E.base + RVA_PROCESSEVENT, b, 16) || memcmp(b, PE_PROLOGUE, 16)) { rt_log("engine: ProcessEvent bytes differ, staying off"); return 0; }
    E.process_event = (void (*)(void *, void *, void *))(E.base + RVA_PROCESSEVENT);
    if (safe_read(E.base + RVA_FNAME_CTOR, b, 16) && !memcmp(b, CTOR_PROLOGUE, 16))
        E.fname_ctor = (void (*)(FName *, const uint16_t *, int))(E.base + RVA_FNAME_CTOR);
    else rt_log("engine: FName ctor bytes differ (hooked?), FName() from Lua will only find existing names");

    /* wait for the engine: name pool built, object array filled, GEngine set */
    for (waited = 0; waited < 600; waited++) {
        uint8_t init = 0;
        uint32_t num = 0;
        uintptr_t eng;
        safe_read(E.base + RVA_NAMEPOOL_INIT, &init, 1);
        safe_read(E.guoa + OA_NUM, &num, 4);
        eng = safe_ptr((uintptr_t)E.gengine);
        if (init == 1 && num > 30000 && eng && safe_ptr(E.guoa)) break;
        Sleep(500);
    }
    if (!safe_name_is(0, "None") || !safe_name_is(3, "ByteProperty")) { rt_log("engine: name pool check failed, staying off"); return 0; }
    rt_log("engine: name pool ok. Objects: %u. GEngine 0x%llX", *(uint32_t *)(E.guoa + OA_NUM), (unsigned long long)*E.gengine);
    E.ok = 1;
    return 1;
}

static uintptr_t find_top(const char *pkg, const char *name, const char *cls_name) {
    char path[256];
    snprintf(path, sizeof path, "%s.%s", pkg, name);
    (void)cls_name;
    return find_path(path, strlen(path));
}

/* Game thread, once: core classes and the ProcessEvent slot, with self-checks. */
int engine_core_classes(void) {
    uintptr_t vt, f, fc;
    int k;
    char nb[64];
    E.cls_object = find_top("/Script/CoreUObject", "Object", "Class");
    E.cls_class = find_top("/Script/CoreUObject", "Class", "Class");
    E.cls_function = find_top("/Script/CoreUObject", "Function", "Class");
    E.cls_package = find_top("/Script/CoreUObject", "Package", "Class");
    E.cls_scriptstruct = find_top("/Script/CoreUObject", "ScriptStruct", "Class");
    E.cls_struct = find_top("/Script/CoreUObject", "Struct", "Class");
    E.cls_datatable = find_top("/Script/Engine", "DataTable", "Class");
    E.cls_enum = find_top("/Script/CoreUObject", "Enum", "Class");
    E.cls_actor = find_top("/Script/Engine", "Actor", "Class");
    E.cls_world = find_top("/Script/Engine", "World", "Class");
    E.cls_bpgc = find_top("/Script/Engine", "BlueprintGeneratedClass", "Class");
    E.cls_wbpgc = find_top("/Script/UMG", "WidgetBlueprintGeneratedClass", "Class");
    if (!E.cls_object || !E.cls_class || !E.cls_function || !E.cls_actor || !E.cls_struct) { rt_log("core classes: not found, staying off"); return 0; }
    if (uo_class(E.cls_object) != E.cls_class) { rt_log("core classes: Object's class is not Class, staying off"); return 0; }
    vt = *(uintptr_t *)E.cls_object;
    E.pe_slot = -1;
    for (k = 0; k < 400; k++)
        if (safe_ptr(vt + 8ull * k) == E.base + RVA_PROCESSEVENT) { E.pe_slot = k; break; }
    if (E.pe_slot < 0) { rt_log("ProcessEvent: not in the UClass vtable, staying off"); return 0; }
    /* FFieldClass name at +0x8 (5.8: vtable at +0x0): Actor's first property type must read "...Property" */
    f = *(uintptr_t *)(E.cls_actor + US_CPROPS);
    fc = f ? *(uintptr_t *)(f + FF_CLASS) : 0;
    if (!fc) { rt_log("FField check: Actor has no properties, staying off"); return 0; }
    name_to_utf8(*(FName *)(fc + FFC_NAME), nb, sizeof nb);
    if (strlen(nb) < 8 || strcmp(nb + strlen(nb) - 8, "Property")) { rt_log("FField check: type name reads \"%s\", staying off", nb); return 0; }
    rt_log("core classes ok: ProcessEvent slot %d, first Actor property type %s (it worked)", E.pe_slot, nb);
    return 1;
}
