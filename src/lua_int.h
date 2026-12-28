/* Shared between the Lua-side files (lua_ue.c, lua_glob.c, hooks.c). Game thread only. */
#ifndef FFW_LUA_INT_H
#define FFW_LUA_INT_H

#include "lauxlib.h"
#include "lua.h"
#include "rt.h"

/* An object handle: one userdata per object incarnation (index + serial), reused. */
typedef struct { objref r; uint32_t kind; } uobj;
enum { K_STRUCT = 1, K_CLASS = 2, K_FUNCTION = 4, K_SSTRUCT = 8, K_DATATABLE = 16, K_ACTOR = 32, K_ENUM = 64 };

/* A param (UE4SS RemoteUnrealParam): points at memory owned by someone else (a hook frame, an array element, a map
 * value). get()/set() go through the property. Cleared (mode PM_NONE) when that memory stops being valid. */
enum { PM_NONE, PM_VALUE, PM_CTX, PM_LAZY }; /* PM_LAZY: a Blueprint call's argument, evaluated on first use (ctx = the firing) */
typedef struct { uintptr_t addr; const prop *p; objref owner; uintptr_t ctx; uint8_t mode; } uparam;

extern const void *g_mt_obj, *g_mt_param, *g_mt_struct, *g_mt_array, *g_mt_map;
int rt_pcall(lua_State *L, int nargs, int nres);
const char *rt_dir(void);

/* our userdata of a given metatable at stack index i, else NULL (by metatable address) */
static inline void *lua_test_mt(lua_State *L, int i, const void *mt) {
    const void *m;
    if (lua_type(L, i) != LUA_TUSERDATA || !lua_getmetatable(L, i)) return NULL;
    m = lua_topointer(L, -1);
    lua_settop(L, -2);
    return m == mt ? lua_touserdata(L, i) : NULL;
}
void lua_push_obj(lua_State *L, uintptr_t o);        /* the handle, or the invalid object for 0 / dead */
uintptr_t lua_to_obj(lua_State *L, int i);           /* the live object of a handle at i, else 0 */
void lua_push_invalid(lua_State *L);
void lua_push_trivial(lua_State *L);
void lua_push_name(lua_State *L, FName n);           /* names are Lua strings, cached */
/* Value conversions: Get = live views, Local = copies (returns, out params) */
void lua_push_get(lua_State *L, uintptr_t a, const prop *p, const objref *owner);
void lua_push_local(lua_State *L, uintptr_t a, const prop *p, int elem);
const char *lua_set_value(lua_State *L, uintptr_t a, const prop *p, int i); /* NULL = done, else why not */
uparam *lua_new_param(lua_State *L);                 /* pushes an unpointed param */
/* Engine value lifetime: the engine's own property code when available, else ours */
void val_init(const prop *p, uintptr_t a);
void val_destroy(const prop *p, uintptr_t a);
const char *val_copy(const prop *p, uintptr_t dst, uintptr_t src); /* assignment: dst already initialized */
/* UFunction calls */
int lua_call_ufunction(lua_State *L, uintptr_t ctx, uintptr_t fn, int a0);
/* class from an argument: handle, full path or short name */
int lua_classes_arg(lua_State *L, int i, uintptr_t *out, int cap);
/* timers / actions (lua_glob.c) */
void lua_actions_frame(lua_State *L);
void lua_glob_open(lua_State *L);
/* fast.c (1.0.2): ffw.keys, ffw.discard, ffw.camaim */
void fast_open(lua_State *L);
int lua_is_discard(lua_State *L, int i); /* the argument at i is ffw.discard: an out value neither read nor written back */
void lua_handles_sweep(void);
void notify_dispatch_queued(lua_State *L);
int notify_install(void);                /* the detour NotifyOnNewObject needs -> 1 when it's in */
int mh_detour(void *target, void *detour, void **orig, const char *what, int mine); /* detour.c */
/* files.c: ffw.files, and (1.0.8) the pack's modules read and compiled while the game loads */
int lua_files(lua_State *L);
void ahead_start(const char *scripts);
int ahead_load(lua_State *L, const char *name, const char *file);
void ahead_open(lua_State *L);
int ahead_end(void);

/* engine_extra.c */
int text_ready(void);
int text_from_utf8(void *ftext, const char *s, size_t n);
int text_to_utf8(const void *ftext, char *out, size_t cap);
void text_release(void *ftext);
void text_copy(void *dst, const void *src);
uintptr_t text_data(const void *ftext);
void gc_barrier(uintptr_t obj);
int construct_ready(void);
uintptr_t construct_object(uintptr_t cls, uintptr_t outer, FName name, uint32_t flags);
int load_ready(void);
uintptr_t load_object(uintptr_t cls, const char *path, size_t n);
void *gm_realloc(void *p, size_t n, uint32_t align);
int propv_ready(void);                                /* engine property virtuals (init/copy/destroy) */
void propv_init(uintptr_t fp, uintptr_t a);
void propv_destroy(uintptr_t fp, uintptr_t a);
void propv_copy(uintptr_t fp, uintptr_t dst, uintptr_t src);
int map_ready(void);                                  /* engine map helpers */
int map_supported(uintptr_t mapprop);
void map_add(uintptr_t map, uintptr_t mapprop, const void *key, const void *val);
int map_remove(uintptr_t map, uintptr_t mapprop, const void *key);
void map_clear(uintptr_t map, uintptr_t mapprop);
/* hooks.c: a hook param read lazily from a Blueprint call's arguments (PM_LAZY): evaluates them, 0 = unreadable */
int hooks_param_lazy(lua_State *L, uintptr_t firing);
#endif
