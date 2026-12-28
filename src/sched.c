/* Per-frame entry: we give the GEngine object its own copy of its vtable with UGameEngine::Tick replaced.
 * No code is patched, so UE4SS's inline hook on the same function keeps working (we call the original pointer,
 * which leads into UE4SS's detour when it's installed). One pointer write, done once on the boot thread. */
#include <stdlib.h>

#include "rt.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#define VT_COPY 640
typedef void (*tick_fn)(void *self, float dt, unsigned char idle);
static tick_fn g_orig_tick;
static uintptr_t *g_vt_copy;
static int g_tick_slot = -1;
static uint64_t g_frame;
static volatile int g_in_tick;

void rt_frame(double dt);      /* boot.c: runtime start on the first call, then the frame work */

/* Our frame work runs before the engine's tick, like UE4SS's EngineTick pre-callback: the pack's
 * per-frame writes were tuned for that order. */
static void tick_hook(void *self, float dt, unsigned char idle) {
    if (!g_in_tick) { /* never re-enter */
        g_in_tick = 1;
        g_frame++;
        rt_frame((double)dt);
        g_in_tick = 0;
    }
    g_orig_tick(self, dt, idle);
}

uint64_t sched_frame_no(void) { return g_frame; }

int sched_install(void) {
    uintptr_t eng = safe_ptr((uintptr_t)E.gengine), vt, want = E.base + RVA_GAMEENGINE_TICK;
    int k;
    if (!eng || !(vt = safe_ptr(eng))) { rt_log("sched: GEngine not ready"); return 0; }
    for (k = 0; k < VT_COPY - 8; k++)
        if (safe_ptr(vt + 8ull * k) == want) { g_tick_slot = k; break; }
    if (g_tick_slot < 0) { rt_log("sched: UGameEngine::Tick not found in GEngine's vtable, staying off"); return 0; }
    g_vt_copy = (uintptr_t *)malloc(VT_COPY * sizeof(uintptr_t));
    if (!g_vt_copy) return 0;
    for (k = 0; k < VT_COPY; k++)
        if (!safe_read(vt + 8ull * k, &g_vt_copy[k], 8)) g_vt_copy[k] = 0; /* past the end: never called */
    g_orig_tick = (tick_fn)g_vt_copy[g_tick_slot];
    g_vt_copy[g_tick_slot] = (uintptr_t)&tick_hook;
    InterlockedExchangePointer((PVOID volatile *)eng, (PVOID)g_vt_copy);
    rt_log("sched: frame hook on (GEngine vtable copy, Tick slot %d) (it worked)", g_tick_slot);
    return 1;
}
