/* Lua allocator: size-class slabs for blocks up to 512 bytes (most Lua objects), a private heap above that.
 * Lua tells us the old size on every free/realloc, so blocks carry no header. Game thread only. */
#include <stdlib.h>

#include "rt.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
static HANDLE g_heap;
static void *big_alloc(size_t n) {
    if (!g_heap) g_heap = HeapCreate(HEAP_NO_SERIALIZE, 1 << 20, 0);
    return HeapAlloc(g_heap, HEAP_NO_SERIALIZE, n);
}
static void *big_realloc(void *p, size_t n) { return HeapReAlloc(g_heap, HEAP_NO_SERIALIZE, p, n); }
static void big_free(void *p) { HeapFree(g_heap, HEAP_NO_SERIALIZE, p); }

#define NCLASS 16
#define SLAB_BYTES (64u * 1024u)
static const uint16_t CLS_SIZE[NCLASS] = {16, 32, 48, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 448, 512};
static uint8_t g_cls_of[33]; /* (size + 15) / 16 -> class */
static void *g_free[NCLASS];
static size_t g_bytes, g_blocks, g_slabs;

static void init_classes(void) {
    int c = 0;
    uint32_t q;
    for (q = 0; q <= 32; q++) {
        while (CLS_SIZE[c] < q * 16) c++;
        g_cls_of[q] = (uint8_t)c;
    }
}

static void refill(int c) {
    uint8_t *slab = (uint8_t *)big_alloc(SLAB_BYTES);
    uint32_t sz = CLS_SIZE[c], n, i;
    if (!slab) return;
    n = SLAB_BYTES / sz;
    for (i = 0; i < n; i++) { /* thread the free list through the new blocks */
        void **b = (void **)(slab + (size_t)i * sz);
        *b = (i + 1 < n) ? (void *)(slab + (size_t)(i + 1) * sz) : g_free[c];
    }
    g_free[c] = slab;
    g_slabs++;
}

static inline void *small_alloc(int c) {
    void **b = (void **)g_free[c];
    if (!b) { refill(c); b = (void **)g_free[c]; if (!b) return NULL; }
    g_free[c] = *b;
    return b;
}
static inline void small_free(void *p, int c) {
    *(void **)p = g_free[c];
    g_free[c] = p;
}

void *rt_lua_alloc(void *ud, void *ptr, size_t osize, size_t nsize) {
    (void)ud;
    if (!g_cls_of[32]) init_classes();
    if (!ptr) osize = 0; /* Lua passes a type tag in osize for new blocks */
    if (nsize == 0) {
        if (ptr) {
            if (osize <= 512) small_free(ptr, g_cls_of[(osize + 15) >> 4]);
            else big_free(ptr);
            g_bytes -= osize;
            g_blocks--;
        }
        return NULL;
    }
    if (!ptr) {
        void *p = nsize <= 512 ? small_alloc(g_cls_of[(nsize + 15) >> 4]) : big_alloc(nsize);
        if (p) { g_bytes += nsize; g_blocks++; }
        return p;
    }
    if (osize <= 512 && nsize <= 512) {
        int oc = g_cls_of[(osize + 15) >> 4], nc = g_cls_of[(nsize + 15) >> 4];
        void *p;
        if (oc == nc) { g_bytes += nsize - osize; return ptr; }
        p = small_alloc(nc);
        if (!p) return NULL;
        memcpy(p, ptr, osize < nsize ? osize : nsize);
        small_free(ptr, oc);
        g_bytes += nsize - osize;
        return p;
    }
    if (osize > 512 && nsize > 512) {
        void *p = big_realloc(ptr, nsize);
        if (p) g_bytes += nsize - osize;
        return p;
    }
    { /* crossing the 512 line */
        void *p = nsize <= 512 ? small_alloc(g_cls_of[(nsize + 15) >> 4]) : big_alloc(nsize);
        if (!p) return NULL;
        memcpy(p, ptr, osize < nsize ? osize : nsize);
        if (osize <= 512) small_free(ptr, g_cls_of[(osize + 15) >> 4]);
        else big_free(ptr);
        g_bytes += nsize - osize;
        return p;
    }
}

void rt_alloc_stats(size_t *bytes, size_t *blocks, size_t *slabs) {
    *bytes = g_bytes;
    *blocks = g_blocks;
    *slabs = g_slabs;
}
