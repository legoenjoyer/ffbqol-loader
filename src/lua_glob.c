/* Lua side, part 2: the UE4SS global functions the QOL pack uses, the game-thread action list
 * (frame loop, delays) and NotifyOnNewObject (a detour on StaticConstructObject_Internal, like UE4SS). */
#include <stdio.h>
#include <stdlib.h>

#include "lua_int.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wchar.h>
static unsigned long cur_tid(void) { return GetCurrentThreadId(); }
#define XCHG(p, v) InterlockedExchange((volatile LONG *)(p), (v))
#define PAUSE() YieldProcessor()

static unsigned long g_game_tid;
static lua_State *g_L;

/* ================================================================ print ==== */
static int g_print(lua_State *L) { /* "[Lua] " + args joined by tabs, into our log (one line) */
    luaL_Buffer b;
    int i, n = lua_gettop(L);
    size_t len;
    const char *s;
    luaL_buffinit(L, &b);
    for (i = 1; i <= n; i++) {
        if (i > 1) luaL_addstring(&b, "\t\t");
        luaL_tolstring(L, i, NULL);
        luaL_addvalue(&b);
    }
    luaL_pushresult(&b);
    s = lua_tolstring(L, -1, &len);
    while (len && (s[len - 1] == '\n' || s[len - 1] == '\r')) len--;
    rt_log("[Lua] %.*s", (int)len, s);
    return 0;
}

/* ============================================================== finders ==== */
static int g_staticfind(lua_State *L) { /* always a handle: the invalid object on a miss */
    size_t n;
    const char *s;
    if (lua_gettop(L) == 0) return luaL_error(L, "Function 'StaticFindObject' cannot be called with 0 parameters.");
    if (lua_type(L, 1) != LUA_TSTRING) {
        if (lua_gettop(L) >= 3 && lua_type(L, 3) == LUA_TSTRING) { s = lua_tolstring(L, 3, &n); lua_push_obj(L, find_path(s, n)); return 1; }
        return luaL_error(L, "No overload found for function 'StaticFindObject'. Overloads: (string ObjectName) or "
                             "(UClass|nil, UObject|nil, string ObjectName [, bool ExactClass])");
    }
    s = lua_tolstring(L, 1, &n);
    lua_push_obj(L, find_path(s, n));
    return 1;
}
static uintptr_t g_buf[65536]; /* game thread only */
static int class_arg(lua_State *L, const char *fname, uintptr_t *cls) {
    if (lua_gettop(L) == 0) return luaL_error(L, "Function '%s' cannot be called with 0 parameters.", fname);
    if (lua_type(L, 1) != LUA_TSTRING) return luaL_error(L, "No overload found for function '%s'. Overloads: (string ClassName)", fname);
    return lua_classes_arg(L, 1, cls, 8);
}
static int g_findallof(lua_State *L) { /* a new table, or nil when nothing matched; subclasses count */
    uintptr_t cls[8];
    int nc = class_arg(L, "FindAllOf", cls), c, i, k = 0;
    for (c = 0; c < nc; c++) {
        int m = find_all_of(cls[c], 1, g_buf, 65536);
        if (m && !k) lua_createtable(L, m, 0);
        for (i = 0; i < m; i++) { lua_push_obj(L, g_buf[i]); lua_rawseti(L, -2, ++k); }
    }
    if (!k) lua_pushnil(L);
    return 1;
}
static int g_findfirstof(lua_State *L) { /* the first live instance, else the invalid object */
    uintptr_t cls[8];
    int nc = class_arg(L, "FindFirstOf", cls), c;
    for (c = 0; c < nc; c++)
        if (find_all_of(cls[c], 1, g_buf, 1) >= 1) { lua_push_obj(L, g_buf[0]); return 1; }
    lua_push_invalid(L);
    return 1;
}
static int g_invalid(lua_State *L) { lua_push_invalid(L); return 1; }

/* ======================================================== construction ==== */
static int g_construct(lua_State *L) { /* StaticConstructObject(Class, Outer [, Name, Flags, ...]) */
    uintptr_t cls = lua_to_obj(L, 1), outer = lua_to_obj(L, 2), o;
    FName name = {0, 0};
    uint32_t flags = 0;
    if (lua_type(L, 1) != LUA_TUSERDATA || lua_type(L, 2) != LUA_TUSERDATA)
        return luaL_error(L, "No overload found for function 'StaticConstructObject'. Overloads: (UClass Class, UObject Outer "
                             "[, FName Name, EObjectFlags Flags, ...])");
    if (!cls || !is_a(cls, E.cls_class)) return luaL_error(L, "StaticConstructObject: the class isn't valid");
    if (!outer) return luaL_error(L, "StaticConstructObject: the outer isn't valid");
    if (!construct_ready()) return luaL_error(L, "StaticConstructObject isn't available on this build");
    if (lua_type(L, 3) == LUA_TSTRING) {
        size_t n;
        const char *s = lua_tolstring(L, 3, &n);
        name = name_find(s, n, 1);
        if (name.cmp == 0xFFFFFFFFu) name.cmp = name.num = 0;
    }
    if (lua_isinteger(L, 4)) flags = (uint32_t)lua_tointeger(L, 4);
    o = construct_object(cls, outer, name, flags);
    lua_push_obj(L, o);
    return 1;
}
static int g_loadasset(lua_State *L) { /* LoadAsset(path) -> object or invalid, wasFound, didLoad */
    size_t n;
    const char *s;
    uintptr_t o;
    if (cur_tid() != g_game_tid) return luaL_error(L, "Function 'LoadAsset' can only be called from within the game thread");
    if (lua_type(L, 1) != LUA_TSTRING) return luaL_error(L, "No overload found for function 'LoadAsset'. Overloads: (string AssetPath)");
    s = lua_tolstring(L, 1, &n);
    if ((o = find_path(s, n)) != 0) { lua_push_obj(L, o); lua_pushboolean(L, 1); lua_pushboolean(L, 0); return 3; }
    if (!load_ready()) return luaL_error(L, "LoadAsset isn't available on this build");
    o = load_object(0, s, n);
    lua_push_obj(L, o);
    lua_pushboolean(L, o != 0);
    lua_pushboolean(L, o != 0);
    return 3;
}

/* ====================================================== names and texts ==== */
static int g_fname(lua_State *L) { /* FName(s) -> the name's own string (created, FNAME_Add); names are strings here */
    FName r;
    if (lua_type(L, 1) == LUA_TSTRING) {
        size_t n;
        const char *s = lua_tolstring(L, 1, &n);
        r = name_find(s, n, 1);
        if (r.cmp == 0xFFFFFFFFu) r.cmp = r.num = 0;
        lua_push_name(L, r);
        return 1;
    }
    if (lua_isinteger(L, 1)) {
        lua_Integer v = lua_tointeger(L, 1);
        if (v < 0 || v > 0xFFFFFFFFll) return luaL_error(L, "FName: comparison index out of range");
        r.cmp = (uint32_t)v;
        r.num = 0;
        lua_push_name(L, r);
        return 1;
    }
    return luaL_error(L, "No overload found for function 'FName'.");
}
static int g_ftext(lua_State *L) { /* FText(s) -> s: texts are strings here, made into engine texts when written */
    if (lua_type(L, 1) != LUA_TSTRING && lua_type(L, 1) != LUA_TNUMBER) return luaL_error(L, "No overload found for function 'FText'.");
    lua_tostring(L, 1);
    lua_settop(L, 1);
    return 1;
}

/* ============================================================== actions ==== */
/* UE4SS's game-thread action list, run once per engine tick before the engine ticks.
 * Actions added while the list runs start next tick. LoopAsync/ExecuteWithDelay run here too (game thread, no locks). */
enum { AT_FRAMES, AT_TIME };
typedef struct { lua_Integer id; int ref; uint8_t type, loop, dead, stop_on_true; int64_t frames, remaining; double due, every; } action;
static action *g_act, *g_pend;
static int g_actn, g_actcap, g_pendn, g_pendcap, g_running;
static lua_Integer g_next_id = 1;
static action *new_action(void) {
    action **arr = g_running ? &g_pend : &g_act;
    int *n = g_running ? &g_pendn : &g_actn, *cap = g_running ? &g_pendcap : &g_actcap;
    if (*n == *cap) {
        int nc = *cap ? *cap * 2 : 64;
        action *na = (action *)realloc(*arr, (size_t)nc * sizeof *na);
        if (!na) return NULL;
        *arr = na;
        *cap = nc;
    }
    memset(&(*arr)[*n], 0, sizeof **arr);
    return &(*arr)[(*n)++];
}
static int int_arg(lua_State *L, int i, const char *fname, lua_Integer *out) {
    int isnum;
    *out = lua_tointegerx(L, i, &isnum);
    if (!isnum) luaL_error(L, "No overload found for function '%s'.", fname);
    return 1;
}
static lua_Integer add_action(lua_State *L, int fnidx, int type, lua_Integer amount, int loop, int stop_on_true, lua_Integer id) {
    action *a;
    int ref;
    luaL_checktype(L, fnidx, LUA_TFUNCTION);
    lua_pushvalue(L, fnidx);
    ref = luaL_ref(L, LUA_REGISTRYINDEX);
    if (!(a = new_action())) { luaL_unref(L, LUA_REGISTRYINDEX, ref); luaL_error(L, "out of memory"); }
    a->id = id ? id : g_next_id++;
    a->ref = ref;
    a->type = (uint8_t)type;
    a->loop = (uint8_t)loop;
    a->stop_on_true = (uint8_t)stop_on_true;
    if (type == AT_FRAMES) a->frames = a->remaining = amount < 1 ? 1 : amount;
    else { a->every = (double)(amount < 0 ? 0 : amount); a->due = rt_ms() + a->every; }
    return a->id;
}
static int g_loop_frames(lua_State *L) { lua_Integer n; int_arg(L, 1, "LoopInGameThreadAfterFrames", &n); lua_pushinteger(L, add_action(L, 2, AT_FRAMES, n, 1, 0, 0)); return 1; }
static int g_exec_frames(lua_State *L) { lua_Integer n; int_arg(L, 1, "ExecuteInGameThreadAfterFrames", &n); lua_pushinteger(L, add_action(L, 2, AT_FRAMES, n, 0, 0, 0)); return 1; }
static int g_loop_delay(lua_State *L) { lua_Integer ms; int_arg(L, 1, "LoopInGameThreadWithDelay", &ms); lua_pushinteger(L, add_action(L, 2, AT_TIME, ms, 1, 0, 0)); return 1; }
static int find_action(lua_Integer id, action **out) {
    int i;
    for (i = 0; i < g_actn; i++) if (g_act[i].id == id && !g_act[i].dead) { *out = &g_act[i]; return 1; }
    for (i = 0; i < g_pendn; i++) if (g_pend[i].id == id && !g_pend[i].dead) { *out = &g_pend[i]; return 1; }
    return 0;
}
static int g_exec_delay(lua_State *L) { /* (ms, fn) -> handle, or (handle, ms, fn): only if that handle isn't active */
    lua_Integer ms, h;
    action *a;
    if (lua_type(L, 3) == LUA_TFUNCTION) {
        int_arg(L, 1, "ExecuteInGameThreadWithDelay", &h);
        int_arg(L, 2, "ExecuteInGameThreadWithDelay", &ms);
        if (!find_action(h, &a)) add_action(L, 3, AT_TIME, ms, 0, 0, h);
        return 0;
    }
    int_arg(L, 1, "ExecuteInGameThreadWithDelay", &ms);
    lua_pushinteger(L, add_action(L, 2, AT_TIME, ms, 0, 0, 0));
    return 1;
}
static int g_exec_gt(lua_State *L) { add_action(L, 1, AT_FRAMES, 1, 0, 0, 0); return 0; }
static int g_exec_withdelay(lua_State *L) { lua_Integer ms; int_arg(L, 1, "ExecuteWithDelay", &ms); add_action(L, 2, AT_TIME, ms, 0, 0, 0); return 0; }
static int g_loop_async(lua_State *L) { lua_Integer ms; int_arg(L, 1, "LoopAsync", &ms); add_action(L, 2, AT_TIME, ms, 1, 1, 0); return 0; }
static int g_cancel(lua_State *L) {
    lua_Integer id;
    action *a;
    int_arg(L, 1, "CancelDelayedAction", &id);
    if (find_action(id, &a)) { a->dead = 1; lua_pushboolean(L, 1); }
    else lua_pushboolean(L, 0);
    return 1;
}
static int g_isvalid_action(lua_State *L) { lua_Integer id; action *a; int_arg(L, 1, "IsValidDelayedActionHandle", &id); lua_pushboolean(L, find_action(id, &a)); return 1; }
void lua_actions_frame(lua_State *L) {
    double now = rt_ms();
    int i, n, k;
    notify_dispatch_queued(L);
    g_running = 1;
    n = g_actn;
    for (i = 0; i < n; i++) {
        action *a = &g_act[i]; /* stable: new actions go to the pending list while running */
        int r;
        if (a->dead) continue;
        if (a->type == AT_FRAMES) { if (--a->remaining > 0) continue; }
        else if (now < a->due) continue;
        lua_rawgeti(L, LUA_REGISTRYINDEX, a->ref);
        r = rt_pcall(L, 0, 1);
        a = &g_act[i];
        if (r != LUA_OK) { if (a->stop_on_true) a->dead = 1; } /* errors are logged; loops go on (LoopAsync stops) */
        else {
            if (a->stop_on_true && lua_isboolean(L, -1) && lua_toboolean(L, -1)) a->dead = 1;
            lua_pop(L, 1);
        }
        if (!a->loop) a->dead = 1;
        else if (a->type == AT_FRAMES) a->remaining = a->frames;
        else a->due = rt_ms() + a->every;
    }
    g_running = 0;
    for (i = k = 0; i < g_actn; i++) { /* compact, then bring in what was added meanwhile */
        if (g_act[i].dead) { luaL_unref(L, LUA_REGISTRYINDEX, g_act[i].ref); continue; }
        g_act[k++] = g_act[i];
    }
    g_actn = k;
    for (i = 0; i < g_pendn; i++) {
        action *a;
        if (g_pend[i].dead) { luaL_unref(L, LUA_REGISTRYINDEX, g_pend[i].ref); continue; }
        if (!(a = new_action())) { luaL_unref(L, LUA_REGISTRYINDEX, g_pend[i].ref); continue; }
        *a = g_pend[i];
    }
    g_pendn = 0;
    lua_handles_sweep();
}

/* ===================================================== NotifyOnNewObject ==== */
/* Registered by "Pkg.Class" path: class name = the last part, package = the first part (names created, so the class
 * need not exist yet). Fired right after StaticConstructObject_Internal returns, on the game thread, for the class and
 * every super class, in registration order (before BeginPlay / Construct). A callback returning true has ended: never
 * called again, and let go of at the next tick (its function and what that holds can be collected).
 * Objects built on other threads (async loading) are queued and fired at the next tick if still alive. */
typedef struct { FName cls, pkg; int ref; uint8_t dead; } notifyreg;
static notifyreg *g_nr;
static int g_nrn, g_nrcap, g_nrended; /* g_nrended: some have ended and are still in the list */
static volatile int g_nron;   /* registrations exist: the detour does nothing else when 0 */
static uint8_t g_nrbloom[32]; /* class name ids & 255 */
static uintptr_t (*g_sco_orig)(const void *);
static int g_sco_hooked, g_nr_depth;
static volatile long g_nqlock;
static objref *g_nq;
static uint16_t *g_nqage;
static int g_nqn, g_nqcap;
static uint64_t g_notify_fired, g_notify_queued;

static void notify_fire(lua_State *L, uintptr_t o) {
    uintptr_t c;
    int depth, i, n;
    if (!L || g_nr_depth > 16) return;
    g_nr_depth++;
    for (c = uo_class(o), depth = 0; c && depth < 32; c = *(uintptr_t *)(c + US_SUPER), depth++) {
        FName cn = uo_name(c), pn;
        uintptr_t outer;
        if (!(g_nrbloom[(cn.cmp & 255) >> 3] & (1u << (cn.cmp & 7)))) continue;
        outer = uo_outer(c);
        pn = outer ? uo_name(outer) : cn;
        n = g_nrn; /* callbacks may register more: those start with the next object */
        for (i = 0; i < n; i++) {
            notifyreg *r = &g_nr[i];
            if (r->dead || r->cls.cmp != cn.cmp || r->cls.num != cn.num || r->pkg.cmp != pn.cmp || r->pkg.num != pn.num) continue;
            if (!lua_checkstack(L, 4)) break;
            lua_rawgeti(L, LUA_REGISTRYINDEX, r->ref);
            lua_push_obj(L, o);
            g_notify_fired++;
            if (rt_pcall(L, 1, 1) == LUA_OK) {
                if (lua_isboolean(L, -1) && lua_toboolean(L, -1)) g_nr[i].dead = g_nrended = 1;
                lua_pop(L, 1);
            }
            if (!obj_alive(o)) { g_nr_depth--; return; }
        }
    }
    g_nr_depth--;
}
static void notify_constructed(uintptr_t o) { /* any thread */
    objref r;
    if (cur_tid() == g_game_tid) {
        if (g_L) notify_fire(g_L, o); /* nested in the construction call, like UE4SS */
        return;
    }
    if (!objref_make(o, &r)) return; /* dying already */
    while (XCHG(&g_nqlock, 1)) PAUSE();
    if (g_nqn == g_nqcap) {
        int nc = g_nqcap ? g_nqcap * 2 : 256;
        objref *nq = (objref *)realloc(g_nq, (size_t)nc * sizeof *nq);
        uint16_t *na = (uint16_t *)realloc(g_nqage, (size_t)nc * sizeof *na);
        if (nq) g_nq = nq;
        if (na) g_nqage = na;
        if (nq && na) g_nqcap = nc;
    }
    if (g_nqn < g_nqcap) { g_nq[g_nqn] = r; g_nqage[g_nqn++] = 0; }
    g_notify_queued++;
    XCHG(&g_nqlock, 0);
}
static void nr_bloom(const notifyreg *r) { g_nrbloom[(r->cls.cmp & 255) >> 3] |= (uint8_t)(1u << (r->cls.cmp & 7)); }
static void notify_compact(lua_State *L) { /* the ended ones out (between ticks: notify_fire isn't walking the list) */
    int i, k = 0;
    memset(g_nrbloom, 0, sizeof g_nrbloom);
    for (i = 0; i < g_nrn; i++) {
        if (g_nr[i].dead) { luaL_unref(L, LUA_REGISTRYINDEX, g_nr[i].ref); continue; }
        nr_bloom(&g_nr[i]);
        g_nr[k++] = g_nr[i];
    }
    g_nrn = k;
    g_nron = k > 0;
    g_nrended = 0;
}
/* Objects built on the loading thread aren't loaded yet when the construction returns: they wait here until their
 * async-loading flags clear, then fire like the rest. Dead ones are dropped. */
#define ASYNC_FLAGS 0x0C400000u /* AsyncLoadingPhase1 | AsyncLoadingPhase2 | Async */
void notify_dispatch_queued(lua_State *L) {
    objref local[256], again[256];
    uint16_t ages[256], aage[256];
    int n, i, na = 0;
    if (g_nrended && !g_nr_depth) notify_compact(L);
    if (!g_nqn) return;
    while (XCHG(&g_nqlock, 1)) PAUSE();
    n = g_nqn < 256 ? g_nqn : 256;
    memcpy(local, g_nq, (size_t)n * sizeof *local);
    memcpy(ages, g_nqage, (size_t)n * sizeof *ages);
    memmove(g_nq, g_nq + n, (size_t)(g_nqn - n) * sizeof *g_nq);
    memmove(g_nqage, g_nqage + n, (size_t)(g_nqn - n) * sizeof *g_nqage);
    g_nqn -= n;
    XCHG(&g_nqlock, 0);
    for (i = 0; i < n; i++) {
        uintptr_t o = local[i].serial ? objref_get(&local[i]) : 0;
        if (!o) continue;
        if ((*(uint32_t *)(item_of(local[i].index) + ITEM_FLAGS) & ASYNC_FLAGS) && ages[i] < 3600) { /* still loading */
            again[na] = local[i];
            aage[na++] = (uint16_t)(ages[i] + 1);
            continue;
        }
        notify_fire(L, o);
    }
    if (na) {
        while (XCHG(&g_nqlock, 1)) PAUSE();
        for (i = 0; i < na && g_nqn < g_nqcap; i++) { g_nq[g_nqn] = again[i]; g_nqage[g_nqn++] = aage[i]; }
        XCHG(&g_nqlock, 0);
    }
}
static uintptr_t sco_detour(const void *params) {
    uintptr_t o = g_sco_orig(params);
    if (o && g_nron) notify_constructed(o);
    return o;
}
int notify_install(void) {
    if (!g_sco_hooked) {
        g_sco_hooked = -1;
        if (construct_ready() && mh_detour((void *)(E.base + RVA_SCO), (void *)&sco_detour, (void **)&g_sco_orig, "StaticConstructObject_Internal", 0))
            g_sco_hooked = 1;
    }
    return g_sco_hooked == 1;
}
static int g_notify(lua_State *L) {
    size_t n;
    const char *s, *dot, *last;
    notifyreg *r;
    FName cn, pn;
    if (lua_type(L, 1) != LUA_TSTRING || lua_type(L, 2) != LUA_TFUNCTION)
        return luaL_error(L, "No overload found for function 'NotifyOnNewObject'. Overloads: (string ClassPath, function Callback)");
    s = lua_tolstring(L, 1, &n);
    if (memchr(s, ' ', n) || !(dot = (const char *)memchr(s, '.', n)))
        return luaL_error(L, "NotifyOnNewObject: the class path must contain '.' and no spaces (\"/Pkg/Path.ClassName\")");
    for (last = s + n - 1; last > s && *last != '.'; last--) {}
    pn = name_find(s, (size_t)(dot - s), 1);
    cn = name_find(last + 1, (size_t)(s + n - last - 1), 1);
    if (pn.cmp == 0xFFFFFFFFu || cn.cmp == 0xFFFFFFFFu) return luaL_error(L, "NotifyOnNewObject: couldn't make the names of %s", s);
    if (!notify_install()) return luaL_error(L, "NotifyOnNewObject isn't available on this build (StaticConstructObject check failed)");
    if (g_nrn == g_nrcap) {
        int nc = g_nrcap ? g_nrcap * 2 : 64;
        notifyreg *na = (notifyreg *)realloc(g_nr, (size_t)nc * sizeof *na);
        if (!na) return luaL_error(L, "out of memory");
        g_nr = na;
        g_nrcap = nc;
    }
    r = &g_nr[g_nrn];
    r->cls = cn;
    r->pkg = pn;
    r->dead = 0;
    lua_pushvalue(L, 2);
    r->ref = luaL_ref(L, LUA_REGISTRYINDEX);
    g_nrn++;
    nr_bloom(r);
    g_nron = 1;
    return 0;
}

/* ======================================================= console commands ==== */
/* RegisterConsoleCommandHandler(name, fn) / RegisterConsoleCommandGlobalHandler(name, fn): accepted and kept, never
 * called. The shipping game has no console of its own (UE4SS's console enabler adds one), and this loader hooks no
 * console code, so nothing can clash with UE4SS's console bar. With UE4SS running, the pack runs on UE4SS and its
 * console as before. */
static int g_console(lua_State *L) {
    static int noted;
    luaL_checkstring(L, 1);
    luaL_checktype(L, 2, LUA_TFUNCTION);
    if (!noted) { noted = 1; rt_log("console: command '%s' kept, not hooked: no in-game console without UE4SS", lua_tostring(L, 1)); }
    lua_getfield(L, LUA_REGISTRYINDEX, "ffw.console");
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushvalue(L, -1);
        lua_setfield(L, LUA_REGISTRYINDEX, "ffw.console");
    }
    lua_pushvalue(L, 1);
    lua_pushvalue(L, 2);
    lua_rawset(L, -3);
    lua_pop(L, 1);
    return 0;
}

/* ================================================================= open ==== */
static int f_runtime(lua_State *L) { /* ffw.runtime() -> counters */
    lua_createtable(L, 0, 6);
    lua_pushinteger(L, g_actn); lua_setfield(L, -2, "actions");
    lua_pushinteger(L, g_nrn); lua_setfield(L, -2, "notify_registrations");
    lua_pushinteger(L, (lua_Integer)g_notify_fired); lua_setfield(L, -2, "notify_fired");
    lua_pushinteger(L, (lua_Integer)g_notify_queued); lua_setfield(L, -2, "notify_queued");
    lua_pushboolean(L, g_sco_hooked == 1); lua_setfield(L, -2, "notify_hooked");
    return 1;
}

void lua_glob_open(lua_State *L) {
    g_L = L;
    g_game_tid = cur_tid();
    lua_register(L, "print", g_print);
    lua_register(L, "StaticFindObject", g_staticfind);
    lua_register(L, "FindAllOf", g_findallof);
    lua_register(L, "FindFirstOf", g_findfirstof);
    lua_register(L, "CreateInvalidObject", g_invalid);
    lua_register(L, "StaticConstructObject", g_construct);
    lua_register(L, "LoadAsset", g_loadasset);
    lua_register(L, "FName", g_fname);
    lua_register(L, "FText", g_ftext);
    lua_pushliteral(L, "None");
    lua_setglobal(L, "NAME_None");
    lua_register(L, "NotifyOnNewObject", g_notify);
    lua_register(L, "LoopInGameThreadAfterFrames", g_loop_frames);
    lua_register(L, "ExecuteInGameThreadAfterFrames", g_exec_frames);
    lua_register(L, "LoopInGameThreadWithDelay", g_loop_delay);
    lua_register(L, "ExecuteInGameThreadWithDelay", g_exec_delay);
    lua_register(L, "ExecuteInGameThread", g_exec_gt);
    lua_register(L, "ExecuteWithDelay", g_exec_withdelay);
    lua_register(L, "LoopAsync", g_loop_async);
    lua_register(L, "CancelDelayedAction", g_cancel);
    lua_register(L, "IsValidDelayedActionHandle", g_isvalid_action);
    lua_register(L, "RegisterConsoleCommandHandler", g_console);
    lua_register(L, "RegisterConsoleCommandGlobalHandler", g_console);
    lua_getglobal(L, "ffw");
    lua_pushcfunction(L, f_runtime);
    lua_setfield(L, -2, "runtime");
    lua_pushcfunction(L, lua_files);
    lua_setfield(L, -2, "files");
    lua_pop(L, 1);
}
