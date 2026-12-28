/* Function hooks.
 *  - Native functions: UFunction::Func swapped to one of 64 fixed thunks (no executable memory allocated). Pre
 *    callbacks run before the original with (Context, p1..pn), post callbacks after with (Context, [ReturnValue],
 *    p1..pn); a non-nil return replaces the return value (the pre's after the original ran, then the post's).
 *  - Blueprint functions: one inline detour on ProcessLocalScriptFunction, like UE4SS's Blueprint hooks: after the
 *    body ran, callback(Context, p1..pn), RegisterHook's 3rd argument ignored. Matched by a fixed-size pointer set
 *    (a few ns per Blueprint call). If the detour can't be installed, the Func swap is used for them instead.
 *    Blueprint functions never get both (that fired them twice).
 *  - Hooks follow their function across class reloads (a map change): a dead hook is re-armed by path, like UE4SS
 *    matches Blueprint hooks by path (the pack registers its hooks once per session).
 * Params:
 *  - The function's own frame (ProcessEvent, Blueprint frames): Locals, and out params through the frame's OutParms
 *    (the caller's variables), like UE4SS's FindOutParamValueAddress.
 *  - A native called from Blueprint bytecode: the caller's frame still holds the argument
 *    expressions the native's P_GET code would evaluate. On the first param access (lazily, so a callback that reads
 *    nothing costs nothing) each argument is evaluated once with the engine's FFrame::Step into a parms-layout buffer
 *    (out params: the caller's variable, one FOutParmRec each, as ProcessScriptFunction builds them). The original
 *    then runs on the caller's frame switched to the ProcessEvent shape (Code null, Locals = the buffer, OutParms
 *    ours, PropertyChainForCompiledIn = the params, CurrentNativeFunction = it), and the frame is put back with Code
 *    past EX_EndFunctionParms. Arguments are evaluated once, and a pre callback's param:set() reaches the native, as
 *    with UE4SS. Const references are copies (a set() never reaches the caller's variable). Wildcard libraries
 *    (CustomThunks that read the caller's property types), argument variables whose type doesn't match the param, and
 *    array elements passed by reference are left alone: nil, the call runs as usual. A nested hook's callback can't
 *    start a second evaluation of a call that is being evaluated (it reads nil).
 * Event hooks (1.0.1, ffw.hookevent): a Blueprint function's Func swapped to its slot's thunk, so the calls the engine
 * makes through ProcessEvent fire it (input action events, BeginPlay, montage / timer callbacks, delegates). On this
 * build ProcessEvent calls Func (ProcessInternal, the bytecode loop inlined) and never reaches the PLSF detour, so RegisterHook never sees those. An event hook has a slot of its own: a
 * RegisterHook on the same function keeps its Blueprint-to-Blueprint calls, each path fires only its own callbacks.
 * ffw.hookpause(path, true) skips a hook's callbacks in C (no Lua entered) until ffw.hookpause(path, false).
 * Callbacks run on the game thread only, inside one protected call per hook firing (each callback in its own
 * pcall too). Context and params are reused param userdata, cleared after each firing. A hook's callbacks
 * never re-enter themselves: a call of the same function from inside its own callback (or from an argument evaluated
 * for it) runs without Lua (counted as reentered). */
#include <stdio.h>
#include <stdlib.h>

#include "lua_int.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
static unsigned long cur_tid(void) { return GetCurrentThreadId(); }

#define MAX_HOOKS 128 /* (1.0.1: 64 before; event hooks take slots of their own) */
#define MAX_CB 16
/* FFrame (ProcessEvent's frame build at 0x1277B32) */
#define FR_NODE 0x10
#define FR_OBJECT 0x18
#define FR_CODE 0x20
#define FR_LOCALS 0x28
#define FR_MRP 0x30        /* MostRecentProperty */
#define FR_MRPA 0x38       /* MostRecentPropertyAddress */
#define FR_MRPC 0x40       /* MostRecentPropertyContainer */
#define FR_OUTPARMS 0x80
#define FR_PCFCI 0x88      /* PropertyChainForCompiledIn */
#define FR_CURNATIVE 0x90  /* CurrentNativeFunction */
#define FR_ARRAYFAILED 0xA0
#define FR_ABORTING 0xA1
#define EX_ENDFUNCTIONPARMS 0x16
#define RDP(a) (*(uintptr_t *)(a))
#define WRP(a, v) (*(uintptr_t *)(a) = (uintptr_t)(v))
typedef struct outrec { uintptr_t prop, addr; struct outrec *next; } outrec; /* FOutParmRec (execLocalOutVariable 0x127E080) */

typedef void (*native_fn)(void *ctx, void *stack, void *result);
typedef struct hook {
    uintptr_t fn;
    objref fnref;
    int is_bp, swapped, armed;
    native_fn orig;
    const fninfo *fi;
    int pre[MAX_CB], post[MAX_CB], npre, npost;
    int wrap_ref;      /* Lua table: [1] context, [2..np+1] params, [np+2] return value */
    int nwrap;
    uint8_t bc_ok;     /* a Blueprint call's arguments may be evaluated for it (not a wildcard library) */
    uint8_t want_pre, want_post; /* some callback takes params (vararg or 2+ params) */
    uint8_t depth, bc_logged;
    uint8_t events;    /* 1.0.1: ffw.hookevent's slot: Func swapped for a Blueprint function too, never in the PLSF set */
    uint8_t paused;    /* 1.0.1: ffw.hookpause: callbacks skipped before Lua is entered */
    uint64_t calls, offthread, lua_us; /* lua_us: a firing's time, the callbacks' included (always 0 in this build) */
    uint64_t bc_calls, bc_skip, bc_off, reentered; /* Blueprint calls: params read / not asked for / unreadable */
    char path[200];
} hook;

static hook H[MAX_HOOKS];
static int NH;
static lua_State *g_L;
static unsigned long g_game_tid;
#define SET_N 256
#define TOMB ((uintptr_t)1)
static uintptr_t g_set[SET_N];   /* hooked Blueprint UFunctions, probed from any thread */
static uint8_t g_setidx[SET_N];
static native_fn g_plsf_orig;
static int g_plsf_on;
/* Param buffers for Blueprint calls: a stack-disciplined arena (game thread only), so nested hooked calls nest. */
#define ARENA_SIZE (1u << 16)
static uint8_t g_arena[ARENA_SIZE] __attribute__((aligned(16)));
static uint32_t g_atop;
static int g_bc_on = 1; /* ffw.bcparams(false): Blueprint calls' params nil again */

static inline hook *hook_of_fn(uintptr_t fn) {
    uint32_t i = hash_ptr(fn) & (SET_N - 1), k;
    for (k = 0; k < SET_N; k++, i = (i + 1) & (SET_N - 1)) {
        uintptr_t v = g_set[i];
        if (!v) return NULL;
        if (v == fn) return &H[g_setidx[i]];
    }
    return NULL;
}
static void set_add(uintptr_t fn, int slot) {
    uint32_t i = hash_ptr(fn) & (SET_N - 1), k, tomb = SET_N;
    for (k = 0; k < SET_N; k++, i = (i + 1) & (SET_N - 1)) {
        if (g_set[i] == fn) { g_setidx[i] = (uint8_t)slot; return; }
        if (g_set[i] == TOMB && tomb == SET_N) tomb = i;
        if (!g_set[i]) break;
    }
    if (tomb != SET_N) i = tomb;
    g_setidx[i] = (uint8_t)slot; /* index first: a reader that sees the pointer sees the right slot */
    g_set[i] = fn;
}
static void set_remove(uintptr_t fn) {
    uint32_t i = hash_ptr(fn) & (SET_N - 1), k;
    for (k = 0; k < SET_N; k++, i = (i + 1) & (SET_N - 1)) {
        if (!g_set[i]) return;
        if (g_set[i] == fn) { g_set[i] = TOMB; return; }
    }
}

/* ------------------------------------------------------------- dispatch ---- */
enum { PH_PRE, PH_POST, PH_BP };
typedef struct firing {
    hook *h;
    uintptr_t ctx, locals, result, stack;
    int phase, pre_ret;
    uint8_t bc, bc_done, bc_bad; /* a Blueprint call's arguments: available / evaluated / not this function's call */
    uint8_t bc_busy;             /* being evaluated */
    uint32_t atop;               /* the arena's top before this firing's buffer (given back at the end) */
    uint8_t *buf;                /* parms layout */
    uintptr_t *paddr;            /* each param's address (0: unreadable) */
    outrec *outs, *outhead;
    uintptr_t code_after, mrp, mrpa, mrpc;
} firing;
#define MAX_ACTIVE 32
static firing *g_active[MAX_ACTIVE]; /* firings whose callbacks are running (innermost last) */
static int g_nactive;
/* An out param of the function's own frame: the address its FOutParmRec names (the caller's variable), else Locals. */
static uintptr_t out_addr(uintptr_t stack, const prop *p, uintptr_t locals) {
    uintptr_t r = stack ? RDP(stack + FR_OUTPARMS) : 0;
    int k;
    for (k = 0; r && k < 64; k++, r = (uintptr_t)((outrec *)r)->next)
        if (((outrec *)r)->prop == p->fp) return ((outrec *)r)->addr ? ((outrec *)r)->addr : locals + p->offset;
    return locals + p->offset;
}
static uparam *wrap_at(lua_State *L, int t, int i) {
    uparam *w;
    lua_rawgeti(L, t, i);
    w = (uparam *)lua_touserdata(L, -1);
    lua_pop(L, 1);
    return w;
}
static int fire_protected(lua_State *L) {
    firing *f = (firing *)lua_touserdata(L, 1);
    hook *h = f->h;
    const fninfo *fi = h->fi;
    int t, i, j, ncb, *cbs, with_ret;
    lua_rawgeti(L, LUA_REGISTRYINDEX, h->wrap_ref);
    t = lua_gettop(L);
    { /* point the wrappers at this call */
        uparam *w = wrap_at(L, t, 1);
        w->mode = PM_CTX;
        w->ctx = f->ctx;
        for (i = 0; i < fi->nparams; i++) {
            const prop *p = fi->params[i];
            w = wrap_at(L, t, i + 2);
            w->p = p;
            w->ctx = 0;
            if (f->bc && f->bc_done) { w->addr = f->paddr[i]; w->mode = w->addr ? PM_VALUE : PM_NONE; }
            else if (f->bc && !f->bc_bad && f->phase == PH_PRE) { w->addr = 0; w->ctx = (uintptr_t)f; w->mode = PM_LAZY; }
            else if (f->locals) { w->addr = (p->flags & CPF_OUTPARM) ? out_addr(f->stack, p, f->locals) : f->locals + p->offset; w->mode = PM_VALUE; }
            else { w->addr = 0; w->mode = PM_NONE; }
        }
        if (fi->has_ret) {
            w = wrap_at(L, t, fi->nparams + 2);
            w->p = fi->ret;
            w->addr = f->result;
            w->mode = f->result && f->phase != PH_PRE ? PM_VALUE : PM_NONE;
        }
    }
    with_ret = f->phase == PH_POST && fi->has_ret;
    cbs = f->phase == PH_POST ? h->post : h->pre;
    ncb = f->phase == PH_POST ? h->npost : h->npre;
    luaL_checkstack(L, fi->nparams + 8, NULL);
    if (f->phase == PH_POST && f->pre_ret) { /* the pre callback's value replaces the original result first */
        lua_rawgeti(L, LUA_REGISTRYINDEX, f->pre_ret);
        if (fi->has_ret && f->result) lua_set_value(L, f->result, fi->ret, -1);
        lua_pop(L, 1);
        luaL_unref(L, LUA_REGISTRYINDEX, f->pre_ret);
        f->pre_ret = 0;
    }
    for (j = 0; j < ncb; j++) {
        int n = 1;
        lua_rawgeti(L, LUA_REGISTRYINDEX, cbs[j]);
        lua_rawgeti(L, t, 1);
        if (with_ret) { lua_rawgeti(L, t, fi->nparams + 2); n++; }
        for (i = 0; i < fi->nparams; i++) { lua_rawgeti(L, t, i + 2); n++; }
        if (rt_pcall(L, n, 1) == LUA_OK) {
            if (!lua_isnil(L, -1) && fi->has_ret && f->result) {
                if (f->phase == PH_PRE) { /* applied after the original ran (UE4SS) */
                    if (f->pre_ret) luaL_unref(L, LUA_REGISTRYINDEX, f->pre_ret);
                    f->pre_ret = luaL_ref(L, LUA_REGISTRYINDEX);
                    continue;
                }
                lua_set_value(L, f->result, fi->ret, -1);
            }
            lua_pop(L, 1);
        }
    }
    for (i = 1; i <= h->nwrap; i++) { uparam *w = wrap_at(L, t, i); w->mode = PM_NONE; w->addr = w->ctx = 0; }
    return 0;
}
static void fire(firing *f) {
    lua_State *L = g_L;
    hook *h = f->h;
    int top;
    if (!L) return;
    if (cur_tid() != g_game_tid) { h->offthread++; return; }
    if (!h->armed || !objref_get(&h->fnref)) return;
    if ((f->phase == PH_POST ? h->npost : h->npre) == 0 && !f->pre_ret) return;
    if (h->depth) { h->reentered++; return; } /* called again from its own callback (or an argument evaluated for it) */
    if (g_nactive == MAX_ACTIVE || !lua_checkstack(L, 8)) return; /* never raise here */
    top = lua_gettop(L);
    h->depth++;
    g_active[g_nactive++] = f;
    lua_pushcfunction(L, fire_protected);
    lua_pushlightuserdata(L, f);
    if (lua_pcall(L, 1, 0, 0) != LUA_OK) { /* raised outside a callback's own pcall: the params never get pointed at
                                            * this call's memory again */
        int i;
        rt_log("hooks: %s: %s", h->path, lua_tostring(L, -1));
        lua_settop(L, top);
        lua_rawgeti(L, LUA_REGISTRYINDEX, h->wrap_ref);
        for (i = 1; i <= h->nwrap; i++) {
            uparam *w;
            lua_rawgeti(L, -1, i);
            w = (uparam *)lua_touserdata(L, -1);
            if (w) { w->mode = PM_NONE; w->addr = w->ctx = 0; }
            lua_pop(L, 1);
        }
    }
    g_nactive--;
    h->depth--;
    lua_settop(L, top);
    h->calls++;
}

/* ---- PLSF detour: Blueprint-to-Blueprint calls ---- */
static __attribute__((noinline)) void plsf_look(void *ctx, void *stack, void *result) {
    hook *h = hook_of_fn(RDP((uintptr_t)stack + FR_NODE));
    g_plsf_orig(ctx, stack, result);
    if (h && !h->paused) {
        firing f;
        memset(&f, 0, sizeof f);
        f.h = h;
        f.ctx = (uintptr_t)ctx;
        f.stack = (uintptr_t)stack;
        f.locals = RDP((uintptr_t)stack + FR_LOCALS);
        f.result = (uintptr_t)result;
        f.phase = PH_BP;
        fire(&f);
    }
}
/* Every such call of the game comes through here and nearly none is hooked: with nothing at its place in the set it jumps
 * straight on, without a stack frame of ours (these calls nest). */
static void plsf_detour(void *ctx, void *stack, void *result) {
    if (g_set[hash_ptr(RDP((uintptr_t)stack + FR_NODE)) & (SET_N - 1)]) plsf_look(ctx, stack, result);
    else g_plsf_orig(ctx, stack, result);
}

/* ---- a Blueprint call's arguments (see the header) ---- */
static void bc_setup(firing *f) { /* room for the params: only on the game thread, with Lua up and the call in bytecode */
    hook *h = f->h;
    const fninfo *fi = h->fi;
    step_fn step = frame_step();
    uint32_t bufsz, need;
    if (!g_bc_on || !h->bc_ok || !step || !g_L || !fi || !fi->nparams || cur_tid() != g_game_tid || !RDP(f->stack + FR_CODE)) return;
    bufsz = ((uint32_t)fi->parms_size + 64u + 15u) & ~15u;
    need = (bufsz + (uint32_t)fi->nparams * (uint32_t)sizeof(uintptr_t) + ((uint32_t)fi->nparams + 1u) * (uint32_t)sizeof(outrec) + 15u) & ~15u;
    if (need > ARENA_SIZE - g_atop) { h->bc_off++; return; }
    f->atop = g_atop;
    f->buf = g_arena + g_atop;
    f->paddr = (uintptr_t *)(f->buf + bufsz);
    f->outs = (outrec *)(f->paddr + fi->nparams);
    g_atop += need;
    f->bc = 1;
}
static int bc_is_var(uint8_t op) { /* Local / Instance / Default / LocalOut / ClassSparseData variable: an address, no copy */
    return op == 0x00 || op == 0x01 || op == 0x02 || op == 0x48 || op == 0x6C;
}
/* The argument variable's property against the param's. Bytes and enums of one size
 * take each other's variables (TEnumAsByte). */
static int same_shape(const prop *a, const prop *b, int depth) {
    if (!a || !b || depth > 4) return 0;
    if (a->size * (a->dim ? a->dim : 1) != b->size * (b->dim ? b->dim : 1)) return 0;
    if (a->kind != b->kind) return (a->kind == PK_U8 || a->kind == PK_ENUM) && (b->kind == PK_U8 || b->kind == PK_ENUM);
    switch (a->kind) {
    case PK_STRUCT: return a->x0 == b->x0;
    case PK_ARRAY: case PK_SET: return same_shape(a->inner, b->inner, depth + 1);
    case PK_MAP: return same_shape(a->inner, b->inner, depth + 1) && same_shape(a->inner2, b->inner2, depth + 1);
    default: return 1;
    }
}
static void bc_eval(firing *f) { /* each argument once, the way the native's P_GET code would */
    hook *h = f->h;
    const fninfo *fi = h->fi;
    step_fn step = frame_step();
    uintptr_t st = f->stack, obj = RDP(st + FR_OBJECT), code0 = RDP(st + FR_CODE), code;
    uintptr_t mrp0 = RDP(st + FR_MRP), mrpa0 = RDP(st + FR_MRPA), mrpc0 = RDP(st + FR_MRPC);
    uint8_t af0 = *(uint8_t *)(st + FR_ARRAYFAILED), ab0 = *(uint8_t *)(st + FR_ABORTING);
    outrec **link = &f->outhead;
    int i, n = 0;
    const char *why = NULL;
    if (!f->bc || f->bc_done || f->bc_bad || f->bc_busy) return;
    f->bc_busy = 1;
    memset(f->buf, 0, (size_t)fi->parms_size + 64);
    for (i = 0; i < fi->nparams; i++) val_init(fi->params[i], (uintptr_t)f->buf + fi->params[i]->offset);
    f->outhead = NULL;
    for (i = 0; i < fi->nparams; i++) {
        const prop *p = fi->params[i];
        uintptr_t slot = (uintptr_t)f->buf + p->offset, at = RDP(st + FR_CODE);
        uint8_t op = *(uint8_t *)at;
        /* a real output: the native writes the caller's variable. A const reference is read only: copied, so a
         * callback's set() can't change the caller's variable, as with ProcessEvent's Parms copy. */
        int out = (p->flags & CPF_OUTPARM) && !(p->flags & CPF_CONSTPARM);
        if (op == EX_ENDFUNCTIONPARMS) break; /* arguments left out: their defaults, as execEndFunctionParms gives */
        if (bc_is_var(op)) {
            uintptr_t src;
            memcpy(&src, (void *)(at + 1), sizeof src);
            if (!same_shape(p, prop_of_field(src), 0)) { why = "an argument's type doesn't match its param, maybe a wildcard function"; break; }
        } else if (out && op == 0x6B) { why = "an array element passed by reference"; break; } /* its address can move */
        if (out) { /* by reference: the caller's variable (StepCompiledInRef) */
            uintptr_t addr;
            WRP(st + FR_MRPA, 0);
            WRP(st + FR_MRPC, 0);
            step((void *)st, (void *)obj, bc_is_var(op) ? NULL : (void *)slot);
            addr = RDP(st + FR_MRPA);
            f->paddr[i] = addr ? addr : slot;
        } else if (p->kind == PK_BOOL) { /* the script VM writes bools wider than the slot may be (P_GET_UBOOL) */
            uint64_t t[2] = {0, 0};
            step((void *)st, (void *)obj, t);
            if (t[0]) *(uint8_t *)(slot + p->booloff) |= p->boolset;
            f->paddr[i] = slot;
        } else {
            step((void *)st, (void *)obj, (void *)slot);
            f->paddr[i] = slot;
        }
    }
    if (!why) {
        for (; i < fi->nparams; i++) f->paddr[i] = (uintptr_t)f->buf + fi->params[i]->offset;
        code = RDP(st + FR_CODE);
        if (!code || *(uint8_t *)code != EX_ENDFUNCTIONPARMS) why = "its arguments didn't match its params";
    }
    if (why) { /* put everything back: the native evaluates its own arguments as usual */
        for (i = 0; i < fi->nparams; i++) val_destroy(fi->params[i], (uintptr_t)f->buf + fi->params[i]->offset);
        WRP(st + FR_CODE, code0);
        WRP(st + FR_MRP, mrp0);
        WRP(st + FR_MRPA, mrpa0);
        WRP(st + FR_MRPC, mrpc0);
        *(uint8_t *)(st + FR_ARRAYFAILED) = af0;
        *(uint8_t *)(st + FR_ABORTING) = ab0;
        f->bc_bad = 1;
        f->bc_busy = 0;
        h->bc_off++;
        if (!(h->bc_logged & 2)) { h->bc_logged |= 2; rt_log("hooks: %s: a call from Blueprint whose params came through as nil (%s); the call ran as usual", h->path, why); }
        return;
    }
    for (i = 0; i < fi->nparams; i++) /* every out param gets a record: the native looks each one up (no null check) */
        if (fi->params[i]->flags & CPF_OUTPARM) {
            f->outs[n].prop = fi->params[i]->fp;
            f->outs[n].addr = f->paddr[i];
            f->outs[n].next = NULL;
            *link = &f->outs[n];
            link = &f->outs[n].next;
            n++;
        }
    if (fi->has_ret && (fi->ret->flags & CPF_OUTPARM)) { /* the return value too, like ProcessEvent's list */
        f->outs[n].prop = fi->ret->fp;
        f->outs[n].addr = f->result ? f->result : (uintptr_t)f->buf + fi->ret->offset;
        f->outs[n].next = NULL;
        *link = &f->outs[n];
    }
    f->code_after = code + 1;
    f->mrp = RDP(st + FR_MRP);
    f->mrpa = RDP(st + FR_MRPA);
    f->mrpc = RDP(st + FR_MRPC);
    { /* never leave the caller pointing into our buffer */
        uintptr_t b0 = (uintptr_t)f->buf, b1 = b0 + fi->parms_size + 64;
        if (f->mrpa >= b0 && f->mrpa < b1) f->mrpa = 0;
        if (f->mrpc >= b0 && f->mrpc < b1) f->mrpc = 0;
    }
    f->bc_done = 1;
    f->bc_busy = 0;
    h->bc_calls++;
    if (!(h->bc_logged & 1)) { h->bc_logged |= 1; rt_log("hooks: %s: params of a call from Blueprint read (it worked)", h->path); }
}
static void bc_replay(firing *f) { /* the original on the caller's frame in the ProcessEvent shape, then the frame put back */
    hook *h = f->h;
    uintptr_t st = f->stack;
    uintptr_t locals = RDP(st + FR_LOCALS), outs = RDP(st + FR_OUTPARMS), chain = RDP(st + FR_PCFCI), cur = RDP(st + FR_CURNATIVE);
    WRP(st + FR_CODE, 0);
    WRP(st + FR_LOCALS, f->buf);
    WRP(st + FR_OUTPARMS, f->outhead);
    WRP(st + FR_PCFCI, RDP(h->fn + US_CPROPS));
    WRP(st + FR_CURNATIVE, h->fn);
    WRP(st + FR_MRP, 0);
    WRP(st + FR_MRPA, 0);
    WRP(st + FR_MRPC, 0);
    h->orig((void *)f->ctx, (void *)st, (void *)f->result);
    WRP(st + FR_CODE, f->code_after);
    WRP(st + FR_LOCALS, locals);
    WRP(st + FR_OUTPARMS, outs);
    WRP(st + FR_PCFCI, chain);
    WRP(st + FR_CURNATIVE, cur);
    WRP(st + FR_MRP, f->mrp);
    WRP(st + FR_MRPA, f->mrpa);
    WRP(st + FR_MRPC, f->mrpc);
}
static void bc_release(firing *f) {
    const fninfo *fi = f->h->fi;
    int i;
    for (i = 0; i < fi->nparams; i++) val_destroy(fi->params[i], (uintptr_t)f->buf + fi->params[i]->offset);
}
/* A PM_LAZY param was read or set: the arguments evaluated, every param of that firing pointed at them. */
int hooks_param_lazy(lua_State *L, uintptr_t fp) {
    firing *f = (firing *)fp;
    int i, t, k;
    for (k = g_nactive - 1; k >= 0 && g_active[k] != f; k--) {}
    if (k < 0 || !f->bc || f->phase != PH_PRE || f->bc_busy) return 0; /* busy: read from inside its own evaluation */
    bc_eval(f);
    lua_rawgeti(L, LUA_REGISTRYINDEX, f->h->wrap_ref);
    t = lua_gettop(L);
    for (i = 0; i < f->h->fi->nparams; i++) {
        uparam *w = wrap_at(L, t, i + 2);
        w->ctx = 0;
        w->addr = f->bc_done ? f->paddr[i] : 0;
        w->mode = w->addr ? PM_VALUE : PM_NONE;
    }
    lua_pop(L, 1);
    return f->bc_done;
}

/* ---- Func thunks: MAX_HOOKS fixed entry points, each knows its slot ---- */
static void thunk_common(int slot, void *ctx, void *stack, void *result) {
    hook *h = &H[slot];
    uintptr_t st = (uintptr_t)stack;
    firing f;
    if (h->paused) { h->orig(ctx, stack, result); return; } /* 1.0.1: ffw.hookpause: the original only */
    memset(&f, 0, sizeof f);
    f.h = h;
    f.ctx = (uintptr_t)ctx;
    f.stack = st;
    f.result = (uintptr_t)result;
    f.phase = PH_PRE;
    if (RDP(st + FR_NODE) == h->fn) f.locals = RDP(st + FR_LOCALS); /* its own frame (ProcessEvent and the like) */
    else if (!h->is_bp && (h->want_pre || h->want_post)) bc_setup(&f); /* called from Blueprint bytecode */
    if (!h->is_bp && h->npre) fire(&f);
    if (f.bc && !f.bc_done && h->want_post && h->npost) bc_eval(&f); /* a post callback takes params: read them first */
    if (f.bc_done) bc_replay(&f);
    else {
        if (f.bc && !f.bc_bad) h->bc_skip++; /* nobody asked for them: the call ran untouched */
        h->orig(ctx, stack, result);
    }
    f.phase = h->is_bp ? PH_BP : PH_POST;
    fire(&f);
    if (f.bc_done) bc_release(&f);
    if (f.bc) g_atop = f.atop; /* only the game thread ever takes arena room (bc_setup) */
}
#define T(n) static void thunk_##n(void *c, void *s, void *r) { thunk_common(n, c, s, r); }
T(0) T(1) T(2) T(3) T(4) T(5) T(6) T(7) T(8) T(9) T(10) T(11) T(12) T(13) T(14) T(15)
T(16) T(17) T(18) T(19) T(20) T(21) T(22) T(23) T(24) T(25) T(26) T(27) T(28) T(29) T(30) T(31)
T(32) T(33) T(34) T(35) T(36) T(37) T(38) T(39) T(40) T(41) T(42) T(43) T(44) T(45) T(46) T(47)
T(48) T(49) T(50) T(51) T(52) T(53) T(54) T(55) T(56) T(57) T(58) T(59) T(60) T(61) T(62) T(63)
T(64) T(65) T(66) T(67) T(68) T(69) T(70) T(71) T(72) T(73) T(74) T(75) T(76) T(77) T(78) T(79)
T(80) T(81) T(82) T(83) T(84) T(85) T(86) T(87) T(88) T(89) T(90) T(91) T(92) T(93) T(94) T(95)
T(96) T(97) T(98) T(99) T(100) T(101) T(102) T(103) T(104) T(105) T(106) T(107) T(108) T(109) T(110) T(111)
T(112) T(113) T(114) T(115) T(116) T(117) T(118) T(119) T(120) T(121) T(122) T(123) T(124) T(125) T(126) T(127)
#undef T
#define T(n) thunk_##n,
static const native_fn THUNKS[MAX_HOOKS] = {T(0) T(1) T(2) T(3) T(4) T(5) T(6) T(7) T(8) T(9) T(10) T(11) T(12) T(13)
    T(14) T(15) T(16) T(17) T(18) T(19) T(20) T(21) T(22) T(23) T(24) T(25) T(26) T(27) T(28) T(29) T(30) T(31) T(32)
    T(33) T(34) T(35) T(36) T(37) T(38) T(39) T(40) T(41) T(42) T(43) T(44) T(45) T(46) T(47) T(48) T(49) T(50) T(51)
    T(52) T(53) T(54) T(55) T(56) T(57) T(58) T(59) T(60) T(61) T(62) T(63) T(64) T(65) T(66) T(67) T(68) T(69) T(70)
    T(71) T(72) T(73) T(74) T(75) T(76) T(77) T(78) T(79) T(80) T(81) T(82) T(83) T(84) T(85) T(86) T(87) T(88) T(89)
    T(90) T(91) T(92) T(93) T(94) T(95) T(96) T(97) T(98) T(99) T(100) T(101) T(102) T(103) T(104) T(105) T(106)
    T(107) T(108) T(109) T(110) T(111) T(112) T(113) T(114) T(115) T(116) T(117) T(118) T(119) T(120) T(121) T(122)
    T(123) T(124) T(125) T(126) T(127)};
#undef T

static int plsf_install(void) {
    static const uint8_t want[12] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x55, 0x56, 0x57, 0x48, 0x83, 0xEC, 0x70};
    static int tried;
    uint8_t b[16];
    void *target = (void *)(E.base + RVA_PLSF);
    if (g_plsf_on || tried) return g_plsf_on;
    tried = 1;
    if (!safe_read((uintptr_t)target, b, 16)) return 0;
    if (memcmp(b, want, 12) && b[0] != 0xE9 && !(b[0] == 0xFF && b[1] == 0x25)) {
        rt_log("hooks: ProcessLocalScriptFunction bytes are unexpected: Blueprint hooks use the Func swap instead");
        return 0;
    }
    if (b[0] == 0xE9 || b[0] == 0xFF) rt_log("hooks: ProcessLocalScriptFunction is already hooked by another tool (UE4SS?): chaining on top");
    g_plsf_on = mh_detour(target, (void *)&plsf_detour, (void **)&g_plsf_orig, "ProcessLocalScriptFunction", 0);
    return g_plsf_on;
}


/* CustomThunk wildcard functions step their arguments with the caller's property types (Stack.MostRecentProperty);
 * evaluating those with the declared placeholder types isn't safe, so their params stay nil from Blueprint calls. */
static int wildcard_fn(uintptr_t fn) {
    static const char *const LIBS[] = {"KismetArrayLibrary", "BlueprintSetLibrary", "BlueprintMapLibrary",
        "DataTableFunctionLibrary", "BlueprintInstancedStructLibrary", "StructUtilsFunctionLibrary",
        "JsonBlueprintFunctionLibrary", "PropertyAccessLibrary", NULL};
    char b[128];
    int i;
    name_to_utf8(uo_name(uo_outer(fn)), b, sizeof b);
    for (i = 0; LIBS[i]; i++)
        if (!strcmp(b, LIBS[i])) return 1;
    name_to_utf8(uo_name(fn), b, sizeof b);
    return strstr(b, "PropertyByName") != NULL;
}
/* does any callback take params (a vararg function, or 2+ params with the context)? */
static int cb_wants_params(lua_State *L, int ref) {
    lua_Debug ar;
    lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
    if (!lua_getinfo(L, ">u", &ar)) return 1;
    return ar.isvararg || ar.nparams >= 2;
}
static void update_wants(lua_State *L, hook *h) {
    int j;
    h->want_pre = h->want_post = 0;
    for (j = 0; j < h->npre; j++) h->want_pre |= (uint8_t)cb_wants_params(L, h->pre[j]);
    for (j = 0; j < h->npost; j++) h->want_post |= (uint8_t)cb_wants_params(L, h->post[j]);
}

/* (Re)arm slot h on function fn: weak ref, call info, param wrappers, pointer set or Func swap. */
static int arm(lua_State *L, hook *h, uintptr_t fn) {
    uint32_t flags = *(uint32_t *)(fn + UFN_FLAGS);
    native_fn cur = *(native_fn *)(fn + UFN_FUNC);
    int i, np, slot = (int)(h - H);
    const fninfo *fi = fn_info(fn);
    if (!fi) return 0;
    if (h->armed && h->fn) { /* the old function: drop it from the set, give back its Func if it's still ours */
        if (!h->events) set_remove(h->fn); /* (1.0.1: an event slot was never in it: the entry is RegisterHook's) */
        if (h->swapped && objref_get(&h->fnref) == h->fn && *(native_fn *)(h->fn + UFN_FUNC) == THUNKS[slot]) *(native_fn *)(h->fn + UFN_FUNC) = h->orig;
    }
    h->fn = fn;
    objref_make(fn, &h->fnref);
    h->fi = fi;
    h->is_bp = !(flags & FUNC_NATIVE);
    h->swapped = 0;
    h->bc_ok = !h->is_bp && frame_step() && !wildcard_fn(fn);
    np = fi->nparams + (fi->has_ret ? 1 : 0);
    if (h->wrap_ref) luaL_unref(L, LUA_REGISTRYINDEX, h->wrap_ref);
    lua_createtable(L, np + 1, 0);
    for (i = 0; i <= np; i++) { lua_new_param(L); lua_rawseti(L, -2, i + 1); }
    h->wrap_ref = luaL_ref(L, LUA_REGISTRYINDEX);
    h->nwrap = np + 1;
    if (h->is_bp && !h->events && plsf_install()) set_add(fn, slot);
    else if (cur) {
        if (cur == THUNKS[slot]) cur = h->orig; /* already ours (re-arm on the same object) */
        h->orig = cur;
        *(native_fn *)(fn + UFN_FUNC) = THUNKS[slot];
        h->swapped = 1;
    } else return 0;
    h->armed = 1;
    return 1;
}

/* RegisterHook(path, pre [, post]) -> preId, postId */
static int l_registerhook(lua_State *L) {
    size_t n;
    const char *path;
    uintptr_t fn;
    hook *h = NULL;
    int i, pre_id = 0, post_id = 0;
    if (lua_type(L, 1) != LUA_TSTRING || lua_type(L, 2) != LUA_TFUNCTION)
        return luaL_error(L, "No overload found for function 'RegisterHook'. Overloads: (string UFunctionName, function Callback [, function PostCallback])");
    path = lua_tolstring(L, 1, &n);
    if (n > 9 && !memcmp(path, "Function ", 9)) { path += 9; n -= 9; }
    fn = find_path(path, n);
    if (!fn || !is_a(fn, E.cls_function)) /* the pack walks fallback paths on this error */
        return luaL_error(L, "Tried to register a hook with Lua function 'RegisterHook' but no UFunction with the specified name was found.\nFunction Name: %s", path);
    for (i = 0; i < NH; i++)
        if (!H[i].events && (H[i].fn == fn || (n < sizeof H[i].path && !strncmp(H[i].path, path, n) && !H[i].path[n]))) { h = &H[i]; break; }
    if (!h) {
        if (NH == MAX_HOOKS) return luaL_error(L, "RegisterHook: too many hooked functions (%d)", MAX_HOOKS);
        h = &H[NH];
        memset(h, 0, sizeof *h);
        snprintf(h->path, sizeof h->path, "%.*s", (int)n, path);
        if (!arm(L, h, fn)) return luaL_error(L, "Was unable to register a hook with Lua function 'RegisterHook', information: %s can't be hooked", path);
        NH++;
        rt_log("hooks: %s hooked (%s, %d params%s)", h->path, h->is_bp ? "Blueprint" : "native", h->fi->nparams,
               h->is_bp ? (h->swapped ? ", through its Func: also engine-called events" : ", Blueprint-to-Blueprint calls")
               : !h->fi->nparams || h->bc_ok ? "" : !frame_step() ? ", params of calls from Blueprint off: engine check failed"
               : ", params of calls from Blueprint stay nil: a wildcard function");
    } else if (h->fn != fn || !objref_get(&h->fnref) || !h->armed) { /* reloaded (or disarmed by UnregisterHook) */
        if (!arm(L, h, fn)) return luaL_error(L, "Was unable to register a hook with Lua function 'RegisterHook', information: %s can't be hooked", path);
    }
    if (h->npre >= MAX_CB) return luaL_error(L, "RegisterHook: too many callbacks on %s", path);
    lua_pushvalue(L, 2);
    pre_id = h->pre[h->npre++] = luaL_ref(L, LUA_REGISTRYINDEX);
    if (!h->is_bp && lua_isfunction(L, 3)) {
        if (h->npost >= MAX_CB) return luaL_error(L, "RegisterHook: too many callbacks on %s", path);
        lua_pushvalue(L, 3);
        post_id = h->post[h->npost++] = luaL_ref(L, LUA_REGISTRYINDEX);
    }
    update_wants(L, h);
    lua_pushinteger(L, pre_id);
    lua_pushinteger(L, h->is_bp ? pre_id : post_id);
    return 2;
}

/* ffw.hookevent(path, callback) -> id (1.0.1): a Blueprint function hooked through its Func (see the header): after
 * the body, callback(Context, p1..pn) for the calls the engine makes (ProcessEvent). UnregisterHook(path, id) drops it. */
static int l_hookevent(lua_State *L) {
    size_t n;
    const char *path = luaL_checklstring(L, 1, &n);
    uintptr_t fn;
    hook *h = NULL;
    int i, id;
    luaL_checktype(L, 2, LUA_TFUNCTION);
    if (n > 9 && !memcmp(path, "Function ", 9)) { path += 9; n -= 9; }
    fn = find_path(path, n);
    if (!fn || !is_a(fn, E.cls_function)) return luaL_error(L, "ffw.hookevent: no UFunction named %s", path);
    if (*(uint32_t *)(fn + UFN_FLAGS) & FUNC_NATIVE) return luaL_error(L, "ffw.hookevent: %s is native (RegisterHook sees its engine calls)", path);
    for (i = 0; i < NH; i++)
        if (H[i].events && (H[i].fn == fn || (n < sizeof H[i].path && !strncmp(H[i].path, path, n) && !H[i].path[n]))) { h = &H[i]; break; }
    if (!h) {
        if (NH == MAX_HOOKS) return luaL_error(L, "ffw.hookevent: too many hooked functions (%d)", MAX_HOOKS);
        h = &H[NH];
        memset(h, 0, sizeof *h);
        h->events = 1;
        snprintf(h->path, sizeof h->path, "%.*s", (int)n, path);
        if (!arm(L, h, fn)) return luaL_error(L, "ffw.hookevent: %s can't be hooked", path);
        NH++;
        rt_log("hooks: %s hooked as an event (Blueprint, %d params, the engine's calls through its Func)", h->path, h->fi->nparams);
    } else if (h->fn != fn || !objref_get(&h->fnref) || !h->armed) {
        if (!arm(L, h, fn)) return luaL_error(L, "ffw.hookevent: %s can't be hooked", path);
    }
    if (h->npre >= MAX_CB) return luaL_error(L, "ffw.hookevent: too many callbacks on %s", path);
    lua_pushvalue(L, 2);
    id = h->pre[h->npre++] = luaL_ref(L, LUA_REGISTRYINDEX);
    update_wants(L, h);
    lua_pushinteger(L, id);
    return 1;
}
/* ffw.hookpause(path, paused) -> hooks changed (1.0.1): every hook on that path (RegisterHook's and the event one) skips
 * its callbacks in C while paused; the function runs as usual. */
static int l_hookpause(lua_State *L) {
    size_t n;
    const char *path = luaL_checklstring(L, 1, &n);
    int paused = lua_toboolean(L, 2), i, k = 0;
    if (n > 9 && !memcmp(path, "Function ", 9)) { path += 9; n -= 9; }
    for (i = 0; i < NH; i++)
        if (n < sizeof H[i].path && !strncmp(H[i].path, path, n) && !H[i].path[n]) { H[i].paused = (uint8_t)(paused != 0); k++; }
    lua_pushinteger(L, k);
    return 1;
}

/* The last callback gone: the function gets its own Func back (or leaves the Blueprint set), so a hook used for a
 * moment costs nothing afterwards. RegisterHook arms it again. */
static void disarm(hook *h) {
    int slot = (int)(h - H);
    if (!h->armed) return;
    if (h->is_bp && !h->events) set_remove(h->fn); /* (1.0.1: an event slot's function stays RegisterHook's in the set) */
    if (h->swapped && objref_get(&h->fnref) == h->fn && *(native_fn *)(h->fn + UFN_FUNC) == THUNKS[slot]) *(native_fn *)(h->fn + UFN_FUNC) = h->orig;
    h->swapped = 0;
    h->armed = 0;
}
/* UnregisterHook(path, preId, postId): drops those callbacks; with none left the function is unhooked. */
static int l_unregisterhook(lua_State *L) {
    size_t n;
    const char *path = luaL_checklstring(L, 1, &n);
    lua_Integer a = luaL_optinteger(L, 2, 0), b = luaL_optinteger(L, 3, 0);
    int i, j;
    if (n > 9 && !memcmp(path, "Function ", 9)) { path += 9; n -= 9; }
    for (i = 0; i < NH; i++) {
        hook *h = &H[i];
        if (strncmp(h->path, path, n) || h->path[n]) continue;
        for (j = 0; j < h->npre; j++)
            if (a && h->pre[j] == a) { luaL_unref(L, LUA_REGISTRYINDEX, (int)a); memmove(&h->pre[j], &h->pre[j + 1], sizeof(int) * (size_t)(h->npre - j - 1)); h->npre--; j--; }
        for (j = 0; j < h->npost; j++)
            if (b && h->post[j] == b) { luaL_unref(L, LUA_REGISTRYINDEX, (int)b); memmove(&h->post[j], &h->post[j + 1], sizeof(int) * (size_t)(h->npost - j - 1)); h->npost--; j--; }
        update_wants(L, h);
        if (!h->npre && !h->npost) disarm(h);
    }
    return 0;
}

/* Every 30 frames: hooks whose function died (class unloaded) are re-armed on the reloaded function by path. */
void hooks_frame(lua_State *L) {
    static uint32_t tick;
    int i;
    if (++tick % 30) return;
    for (i = 0; i < NH; i++) {
        hook *h = &H[i];
        uintptr_t fn;
        if (!h->armed || objref_get(&h->fnref)) continue;
        if (h->is_bp && !h->events) set_remove(h->fn); /* its address may come back as another function */
        fn = find_path(h->path, strlen(h->path));
        if (fn && is_a(fn, E.cls_function) && arm(L, h, fn)) rt_log("hooks: %s reloaded: hook re-armed (it worked)", h->path);
        else h->armed = 0, h->fn = 0;
    }
}

static int l_hookstats(lua_State *L) { /* ffw.hooks() -> { {path, calls, offthread, lua_us, bp, armed, event, paused, bc, bc_skip, bc_off, reentered}, ... } */
    int i;
    lua_createtable(L, NH, 0);
    for (i = 0; i < NH; i++) {
        lua_createtable(L, 0, 12);
        lua_pushinteger(L, (lua_Integer)H[i].bc_calls); lua_setfield(L, -2, "bc");
        lua_pushinteger(L, (lua_Integer)H[i].bc_skip); lua_setfield(L, -2, "bc_skip");
        lua_pushinteger(L, (lua_Integer)H[i].bc_off); lua_setfield(L, -2, "bc_off");
        lua_pushinteger(L, (lua_Integer)H[i].reentered); lua_setfield(L, -2, "reentered");
        lua_pushstring(L, H[i].path); lua_setfield(L, -2, "path");
        lua_pushinteger(L, (lua_Integer)H[i].calls); lua_setfield(L, -2, "calls");
        lua_pushinteger(L, (lua_Integer)H[i].offthread); lua_setfield(L, -2, "offthread");
        lua_pushinteger(L, (lua_Integer)H[i].lua_us); lua_setfield(L, -2, "lua_us");
        lua_pushboolean(L, H[i].is_bp); lua_setfield(L, -2, "bp");
        lua_pushboolean(L, H[i].armed); lua_setfield(L, -2, "armed");
        lua_pushboolean(L, H[i].events); lua_setfield(L, -2, "event");
        lua_pushboolean(L, H[i].paused); lua_setfield(L, -2, "paused");
        lua_rawseti(L, -2, i + 1);
    }
    return 1;
}

static int l_bcparams(lua_State *L) { /* ffw.bcparams([on]) -> was on */
    int was = g_bc_on;
    if (lua_gettop(L) >= 1) {
        g_bc_on = lua_toboolean(L, 1);
        if (was && !g_bc_on) rt_log("hooks: params of natives called from Blueprint turned off: they come through as nil");
    }
    lua_pushboolean(L, was);
    return 1;
}

void hooks_open(lua_State *L) {
    g_L = L;
    g_game_tid = cur_tid();
    lua_register(L, "RegisterHook", l_registerhook);
    lua_register(L, "UnregisterHook", l_unregisterhook);
    lua_getglobal(L, "ffw");
    lua_pushcfunction(L, l_hookstats);
    lua_setfield(L, -2, "hooks");
    lua_pushcfunction(L, l_bcparams);
    lua_setfield(L, -2, "bcparams");
    lua_pushcfunction(L, l_hookevent);
    lua_setfield(L, -2, "hookevent");
    lua_pushcfunction(L, l_hookpause);
    lua_setfield(L, -2, "hookpause");
    lua_pop(L, 1);
}
