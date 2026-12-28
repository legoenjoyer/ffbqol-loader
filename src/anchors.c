/* The anchors (where the engine's functions and globals sit in the game's exe), found by the loader
 * itself after a game update, then remembered.
 *  - The build the loader was made for (EXE_TIMESTAMP and EXE_SIZEOFIMAGE in rt.h): its built-in values, nothing looked for.
 *  - Another build: ffbqol_anchors.txt beside the log, when it was written for this build (its TimeDateStamp and
 *    SizeOfImage), each of its entries checked where it says (its signature compared there, no search): used.
 *  - Else one pass over the exe's .text for every signature at once (anchors_gen.h: made from the known build
 *    and checked to find every anchor in the build before it too). A code anchor counts when its
 *    signature (up to 384 bytes of the function, calls and RIP displacements left out) is found exactly once; a global, or
 *    a function the game has two identical copies of, through windows around the instructions that use it, each found once,
 *    their rel32 / RIP targets all agreeing. Every anchor found and in its section: used, and written to the file so the next
 *    start reads it. Any missing: the loader stays off, naming what wasn't found (the game changed that code).
 * The prologue checks after this (ProcessEvent's, each engine_extra entry's) still run on whatever was found. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include "rt.h"
#include "anchors_gen.h"

uint32_t g_rva[A_N];
int g_anchor_source; /* 0 built in, 1 remembered, 2 found now */

/* where the file goes when it isn't beside the exe, and a search counter: both for tests */
const char *g_anchor_dir_test;
int g_anchor_searches;

static int sig_at(const uint8_t *p, int i) {
    const sigdef *s = &SIGS[i];
    const uint8_t *b = SIG_BYTES + s->off, *m = SIG_MASK + s->moff;
    int k;
    for (k = 0; k < s->len; k++)
        if (((m[k >> 3] >> (k & 7)) & 1) && p[k] != b[k]) return 0;
    return 1;
}

typedef struct { uint32_t va, size; } section;
static int exe_text(uintptr_t base, section *text) {
    uint32_t pe, nsec, optsz, i;
    memcpy(&pe, (const void *)(base + 0x3C), 4);
    memcpy(&nsec, (const void *)(base + pe + 6), 2); nsec &= 0xFFFF;
    memcpy(&optsz, (const void *)(base + pe + 20), 2); optsz &= 0xFFFF;
    for (i = 0; i < nsec && i < 96; i++) {
        const uint8_t *h = (const uint8_t *)(base + pe + 24 + optsz + 40 * i);
        if (!memcmp(h, ".text\0\0\0", 8)) { memcpy(&text->size, h + 8, 4); memcpy(&text->va, h + 12, 4); return text->size > 0; }
    }
    return 0;
}

/* hits[i]: how often signature i was found (2 = more than once), at[i]: its RVA when once */
static uint8_t g_hits[NSIGS];
static uint32_t g_at[NSIGS];

static void scan(uintptr_t base, const section *t) {
    static uint8_t bloom[8192]; /* 65536 bits: a signature's key hashed to 16 bits */
    const uint8_t *text = (const uint8_t *)(base + t->va);
    uint32_t p, n = t->size;
    int i;
    memset(bloom, 0, sizeof bloom);
    for (i = 0; i < NSIGS; i++) { uint32_t h = (SIGS[i].key * 0x9E3779B1u) >> 16; bloom[h >> 3] |= (uint8_t)(1u << (h & 7)); }
    for (p = 0; p + 4 <= n; p++) {
        uint32_t w, h;
        memcpy(&w, text + p, 4);
        h = (w * 0x9E3779B1u) >> 16;
        if (!((bloom[h >> 3] >> (h & 7)) & 1)) continue;
        for (i = 0; i < NSIGS; i++) {
            const sigdef *s = &SIGS[i];
            uint32_t st;
            if (s->key != w || p < s->key_at) continue;
            st = p - s->key_at;
            if (st + s->len > n || !sig_at(text + st, i)) continue;
            if (g_hits[i] == 0) g_at[i] = t->va + st;
            if (g_hits[i] < 2) g_hits[i]++;
        }
    }
}

/* the anchors from the signatures found once; -> how many missing, their names in miss */
static int resolve(uintptr_t base, const section *t, uint32_t soi, uint32_t *out, char *miss, size_t missn) {
    int a, i, missing = 0;
    size_t used = 0;
    miss[0] = 0;
    for (a = 0; a < A_N; a++) {
        uint32_t v = 0;
        int found = 0, clash = 0;
        for (i = 0; i < NSIGS; i++) {
            const sigdef *s = &SIGS[i];
            uint32_t x;
            if (s->anchor != a || g_hits[i] != 1) continue;
            if (s->kind == 0) x = g_at[i];
            else { int32_t rel; memcpy(&rel, (const void *)(base + g_at[i] + s->disp_at), 4); x = g_at[i] + s->end_at + (uint32_t)rel; }
            if (!found) { v = x; found = 1; } else if (x != v) clash = 1;
        }
        if (found && !clash) { /* in its section: code in .text, a global past it, inside the image */
            int in_text = v >= t->va && v < t->va + t->size;
            if (ANCHOR_IN_TEXT[a] ? !in_text : (in_text || v >= soi)) found = 0;
        }
        if (!found || clash) {
            missing++;
            if (used + 32 < missn) used += (size_t)snprintf(miss + used, missn - used, "%s%s%s", used ? ", " : "", ANCHOR_NAME[a], clash ? " (its references disagree)" : "");
        } else out[a] = v;
    }
    return missing;
}

static void cache_path(char *path, size_t n) {
    wchar_t w[MAX_PATH], *slash;
    path[0] = 0;
    if (!GetModuleFileNameW(NULL, w, MAX_PATH - 32)) return;
    slash = wcsrchr(w, L'\\');
    if (!slash) return;
    lstrcpyW(slash + 1, L"ffbqol_anchors.txt");
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, path, (int)n, NULL, NULL)) path[0] = 0;
}
static FILE *cache_open(const char *path, int write) {
    wchar_t w[MAX_PATH];
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, w, MAX_PATH)) return NULL;
    return _wfopen(w, write ? L"wb" : L"rb");
}

/* the file written for this build: each signature checked where it says; -> 1 when every anchor came out of it */
static int cache_read(const char *path, uintptr_t base, const section *t, uint32_t ts, uint32_t soi, uint32_t *out, int *checked) {
    char line[160], miss[8];
    unsigned fts = 0, fsoi = 0;
    int have = 0;
    FILE *f = cache_open(path, 0);
    *checked = 0;
    if (!f) return 0;
    memset(g_hits, 0, sizeof g_hits);
    while (fgets(line, sizeof line, f)) {
        unsigned idx, at;
        if (sscanf(line, "build 0x%x 0x%x", &fts, &fsoi) == 2) { have = fts == ts && fsoi == soi; if (!have) break; continue; }
        if (!have || sscanf(line, "sig %u 0x%x", &idx, &at) != 2) continue;
        /* the bounds are taken without a sum that could wrap */
        if (idx >= NSIGS || at < t->va || at - t->va > t->size || SIGS[idx].len > t->size - (at - t->va)
            || !sig_at((const uint8_t *)(base + at), (int)idx)) { have = 0; break; }
        g_hits[idx] = 1; g_at[idx] = at; (*checked)++;
    }
    fclose(f);
    return have && *checked > 0 && resolve(base, t, soi, out, miss, sizeof miss) == 0;
}

static void cache_write(const char *path, uint32_t ts, uint32_t soi, const uint32_t *v) {
    int i;
    FILE *f = cache_open(path, 1);
    if (!f) { rt_log("engine: anchors: %s couldn't be written: they'll be looked for again next start", path); return; }
    fprintf(f, "FFBQOL Loader anchors, found by the loader in this build of the game. Delete this file to have them looked for again.\n");
    fprintf(f, "build 0x%08X 0x%X\n", ts, soi);
    for (i = 0; i < NSIGS; i++) if (g_hits[i] == 1) fprintf(f, "sig %d 0x%X\n", i, g_at[i]);
    for (i = 0; i < A_N; i++) fprintf(f, "# %s 0x%X\n", ANCHOR_NAME[i], v[i]);
    fclose(f);
}

int anchors_resolve(uintptr_t base, uint32_t ts, uint32_t soi) {
    char path[MAX_PATH * 3 + 32], miss[512];
    uint32_t v[A_N];
    section t;
    int checked, missing;
    double t0, ms;
    if (ts == EXE_TIMESTAMP && soi == EXE_SIZEOFIMAGE) {
        memcpy(g_rva, ANCHOR_BUILTIN, sizeof g_rva);
        g_anchor_source = 0;
        rt_log("engine: anchors: the game build this loader was made for (%s): built in", EXE_BUILD);
        return 1;
    }
    if (!exe_text(base, &t)) { rt_log("engine: anchors: the exe's .text section wasn't found. Staying off."); return 0; }
    cache_path(path, sizeof path);
    if (path[0] && cache_read(path, base, &t, ts, soi, v, &checked)) {
        memcpy(g_rva, v, sizeof g_rva);
        g_anchor_source = 1;
        rt_log("engine: anchors: this game build's (0x%08X, 0x%X), remembered in ffbqol_anchors.txt: %d checked where it says (it worked)", ts, soi, checked);
        return 1;
    }
    g_anchor_searches++;
    t0 = rt_ms();
    memset(g_hits, 0, sizeof g_hits);
    scan(base, &t);
    missing = resolve(base, &t, soi, v, miss, sizeof miss);
    ms = rt_ms() - t0;
    if (missing) {
        rt_log("engine: anchors: a game build this loader wasn't made for (0x%08X, 0x%X; made for %s, 0x%08X): looked for in the exe "
               "(%.0f ms), %d of %d not found: %s. The game changed them: the loader needs an update. Staying off.",
               ts, soi, EXE_BUILD, EXE_TIMESTAMP, ms, missing, A_N, miss);
        return 0;
    }
    memcpy(g_rva, v, sizeof g_rva);
    g_anchor_source = 2;
    if (path[0]) cache_write(path, ts, soi, v);
    rt_log("engine: anchors: a game build this loader wasn't made for (0x%08X, 0x%X; made for %s): all %d found in the exe (%.0f ms), "
           "remembered in ffbqol_anchors.txt for the next start (it worked)", ts, soi, EXE_BUILD, A_N, ms);
    return 1;
}
