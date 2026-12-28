/* A function of the game's led to one of ours. MinHook builds the copy that still runs the original, and a
 * way to our function from close to the game's.
 * MinHook's own way to write the jump there stops every thread of the game, and goes through every thread of the PC to find them:
 * 23 to 48 ms of the game's thread each time, two of them in the middle of play (measured). It's only needed
 * where a thread could stand inside the 5 bytes the jump takes. None can where they are one instruction, or where nothing but the
 * game's thread runs that function and this is the game's thread (mine). There the jump goes in with one store of the 8 bytes
 * around it: whoever comes by runs the old instruction or the jump, never half of each. */
#include "rt.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "MinHook.h"
#include "buffer.h"
#include "trampoline.h"

static int jump_store(const TRAMPOLINE *t, void **orig) {
    uintptr_t target = (uintptr_t)t->pTarget;
    volatile LONG64 *at = (volatile LONG64 *)(target & ~(uintptr_t)7);
    int32_t rel = (int32_t)((uintptr_t)t->pRelay - target - 5);
    int k = (int)(target & 7), ok;
    LONG64 was, now;
    DWORD prot;
    if (!VirtualProtect((void *)at, 8, PAGE_EXECUTE_READWRITE, &prot)) return 0;
    now = was = *at;
    ((uint8_t *)&now)[k] = 0xE9;
    memcpy((uint8_t *)&now + k + 1, &rel, 4);
    *orig = t->pTrampoline; /* before the jump: another thread may take it at once */
    ok = InterlockedCompareExchange64(at, now, was) == was;
    VirtualProtect((void *)at, 8, prot, &prot);
    FlushInstructionCache(GetCurrentProcess(), (void *)at, 8);
    return ok;
}
/* target's first bytes are the caller's to check -> 1 and *orig, or 0. mine: see above */
int mh_detour(void *target, void *detour, void **orig, const char *what, int mine) {
    static int on;
    TRAMPOLINE t = {.pTarget = target, .pDetour = detour};
    MH_STATUS s;
    if (!on && (s = MH_Initialize()) != MH_OK && s != MH_ERROR_ALREADY_INITIALIZED) {
        rt_log("hooks: MinHook failed to start (%d)", (int)s);
        return 0;
    }
    on = 1;
    if (((uintptr_t)target & 7) <= 8 - sizeof(JMP_REL) && (t.pTrampoline = AllocateBuffer(target)) != NULL) {
        if (CreateTrampolineFunction(&t) && !t.patchAbove && (mine || t.nIP < 2 || t.oldIPs[1] >= sizeof(JMP_REL)) && jump_store(&t, orig)) {
            rt_log("hooks: %s detoured, no thread stopped for it (it worked)", what);
            return 1;
        }
        FreeBuffer(t.pTrampoline);
    }
    if ((s = MH_CreateHook(target, detour, orig)) != MH_OK || (s = MH_EnableHook(target)) != MH_OK) {
        rt_log("hooks: couldn't detour %s (%d)", what, (int)s);
        return 0;
    }
    rt_log("hooks: %s detoured (it worked)", what);
    return 1;
}
