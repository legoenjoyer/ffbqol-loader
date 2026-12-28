/* FFW Loader runtime: shared declarations.
 * Engine layout for Far Far West 0.4.0.1 (UE 5.8): UE4SS's table of member offsets, plus what
 * was read from the game itself. The 0.4.0.1 patch moved code and data but changed no engine code.
 * Everything that touches game memory runs on the game thread unless marked otherwise. */
#ifndef FFW_RT_H
#define FFW_RT_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* ---- build-specific anchors ----
 * EXE_*: the build this loader was made for (0.4.0.1 "Merry Fishmas" patch): its anchors are built in (anchors_gen.h). On any
 * other build anchors.c finds them in the exe itself, once, and remembers them in ffbqol_anchors.txt.
 * RVA_x reads g_rva[A_x], set before anything else runs (engine_find). */
#define EXE_BUILD "0.4.0.1"
#define EXE_TIMESTAMP 0xC518B7ACu
#define EXE_SIZEOFIMAGE 0x932C000u
#include "anchors_ids.h"
extern uint32_t g_rva[A_N];
extern int g_anchor_source; /* 0 built in, 1 remembered, 2 found now */
int anchors_resolve(uintptr_t base, uint32_t ts, uint32_t soi);
#define RVA_GUOA (g_rva[A_GUOA])
#define RVA_NAMEPOOL (g_rva[A_NAMEPOOL])
#define RVA_NAMEPOOL_INIT (g_rva[A_NAMEPOOL_INIT])
#define RVA_GENGINE (g_rva[A_GENGINE])
#define RVA_GWORLD (g_rva[A_GWORLD])
#define RVA_GMALLOC (g_rva[A_GMALLOC])
#define RVA_PROCESSEVENT (g_rva[A_PROCESSEVENT])
#define RVA_PROCESSINTERNAL (g_rva[A_PROCESSINTERNAL])
#define RVA_PLSF (g_rva[A_PLSF])
#define RVA_FNAME_CTOR (g_rva[A_FNAME_CTOR])
#define RVA_GAMEENGINE_TICK (g_rva[A_GAMEENGINE_TICK])
#define RVA_SCO (g_rva[A_SCO])

/* ---- UObject and reflection layout ---- */
enum {
    UO_VT = 0x00, UO_FLAGS = 0x08, UO_INDEX = 0x0C, UO_CLASS = 0x10, UO_NAME = 0x18, UO_OUTER = 0x20,
    UFLD_NEXT = 0x28,
    US_SUPER = 0x40, US_CHILDREN = 0x48, US_CPROPS = 0x50, US_PSIZE = 0x58, US_MINALIGN = 0x5C, US_SCRIPT = 0x60,
    US_PROPLINK = 0x70, US_DESTRUCTLINK = 0x80,
    USS_STRUCTFLAGS = 0xB0, USS_CPPOPS = 0xB8,
    UC_CLASSFLAGS = 0xD8, UC_CASTFLAGS = 0xE0, UC_CDO = 0x118,
    UFN_FLAGS = 0xB0, UFN_NUMPARMS = 0xB4, UFN_PARMSSIZE = 0xB6, UFN_RETOFF = 0xB8, UFN_FIRSTINIT = 0xC0, UFN_FUNC = 0xD8,
    UEN_NAMES = 0x40,
    FF_CLASS = 0x08, FF_OWNER = 0x10, FF_NEXT = 0x18, FF_NAME = 0x20, FF_FLAGS = 0x28,
    FFC_NAME = 0x08, FFC_ID = 0x18, FFC_CASTFLAGS = 0x20, FFC_SUPER = 0x28,
    FP_ARRAYDIM = 0x30, FP_ELEMSIZE = 0x34, FP_PFLAGS = 0x38, FP_OFFSET = 0x44, FP_PROPLINKNEXT = 0x48,
    FP_X0 = 0x70, FP_X1 = 0x78,     /* subtype fields: see props.c */
    OA_OBJECTS = 0x00, OA_NUM = 0x08, OA_MAX = 0x0C, OA_NUMCHUNKS = 0x10, OA_CREATEL = 0x70, OA_DELETEL = 0xA8,
    OA_SERIAL = 0xE0,
    ITEM_SIZE = 0x18, ITEM_FLAGS = 0x04, ITEM_OBJ = 0x08, ITEM_SERIAL = 0x10,
};

/* Object flags (UObject+0x8) and internal flags (item+0x4) we test. */
#define RF_CLASSDEFAULTOBJECT 0x10u
#define RF_BEGINDESTROYED 0x8000u
#define RF_FINISHDESTROYED 0x10000u
#define EIF_GARBAGE (1u << 21)
#define EIF_PENDINGCONSTRUCTION (1u << 31)
/* Function and property flags. */
#define FUNC_NATIVE 0x400u
#define FUNC_STATIC 0x2000u
#define CPF_PARM 0x80ull
#define CPF_OUTPARM 0x100ull
#define CPF_RETURNPARM 0x400ull
#define CPF_REFERENCEPARM 0x8000000ull
#define CPF_CONSTPARM 0x2ull
#define CPF_ZEROCONSTRUCTOR 0x200ull
#define CPF_ISPLAINOLDDATA 0x40000000ull
#define CPF_NODESTRUCTOR 0x1000000000ull

typedef struct { uint32_t cmp, num; } FName;
typedef struct { uint16_t *data; int32_t num, max; } FString;
typedef struct { void *data; int32_t num, max; } TArray;

/* ---- engine.c ---- */
typedef struct rt_engine {
    uintptr_t base;
    uint32_t image_size;     /* the exe's SizeOfImage (1.0.5: any build) */
    uintptr_t guoa;          /* FUObjectArray */
    uintptr_t pool;          /* FNamePool */
    uintptr_t *gengine;      /* &GEngine */
    uintptr_t *gworld;       /* &GWorld */
    uintptr_t *gmalloc;      /* &GMalloc */
    void (*process_event)(void *obj, void *fn, void *parms);
    void (*fname_ctor)(FName *out, const uint16_t *s, int find_type); /* always adds (EFindName ignored) */
    void (*fname_view)(FName *out, const void *view, int find_type); /* FName(FWideStringView, EFindName): honors Find */
    uintptr_t process_internal;
    int pe_slot;             /* UObject::ProcessEvent vtable slot (-1 until found) */
    uintptr_t cls_object, cls_class, cls_function, cls_package, cls_actor, cls_scriptstruct;
    uintptr_t cls_enum, cls_world, cls_bpgc, cls_wbpgc, cls_struct, cls_datatable;
    uint32_t dead_static;    /* internal flags that make an object untouchable: Garbage, PendingConstruction */
    uint32_t find_excl;      /* more flags that hide an object from finds, like the engine's own lookups (async loading) */
    const volatile uint32_t *unreach_flag; /* the GC's current "unreachable" flag (rotates on UE 5.4+), or NULL */
    int ok;
} rt_engine;
extern rt_engine E;

int engine_find(void);                         /* boot thread: anchors and self-checks, 1 = usable */
int engine_core_classes(void);                 /* game thread: resolve core classes by path */

/* Object array. Valid for any index < NumElements. */
static inline uintptr_t item_of(uint32_t idx) {
    uintptr_t chunks = *(uintptr_t *)(E.guoa + OA_OBJECTS);
    uintptr_t chunk = ((uintptr_t *)chunks)[idx >> 16];
    return chunk + (uintptr_t)(idx & 0xFFFFu) * ITEM_SIZE;
}
static inline uint32_t obj_count(void) { return *(uint32_t *)(E.guoa + OA_NUM); }
static inline uintptr_t obj_at(uint32_t idx) { return *(uintptr_t *)(item_of(idx) + ITEM_OBJ); }
static inline uintptr_t uo_class(uintptr_t o) { return *(uintptr_t *)(o + UO_CLASS); }
static inline uintptr_t uo_outer(uintptr_t o) { return *(uintptr_t *)(o + UO_OUTER); }
static inline FName uo_name(uintptr_t o) { return *(FName *)(o + UO_NAME); }
static inline uint32_t uo_index(uintptr_t o) { return *(uint32_t *)(o + UO_INDEX); }

/* Internal flags (FUObjectItem+0x4) that make an object untouchable right now. */
static inline uint32_t dead_iflags(void) { return E.dead_static | (E.unreach_flag ? *E.unreach_flag : 0u); }
/* Live check of an object pointer we got from the engine (not from Lua): in the array, not dying. */
int obj_alive(uintptr_t o);
int obj_findable(uintptr_t o);  /* alive and not still loading: what finds may return (the engine's lookups agree) */
/* Weak reference: (index, serial). Serial 0 objects get one assigned like FWeakObjectPtr does. */
typedef struct { uintptr_t ptr; uint32_t index, serial; } objref;
int objref_make(uintptr_t o, objref *r);
/* 0 when the object is gone (inline: called on every object access) */
static inline uintptr_t objref_get(const objref *r) {
    uintptr_t it;
    if (!r->ptr || r->index >= obj_count()) return 0;
    it = item_of(r->index);
    if (*(uintptr_t *)(it + ITEM_OBJ) != r->ptr || *(uint32_t *)(it + ITEM_SERIAL) != r->serial) return 0;
    if (*(uint32_t *)(it + ITEM_FLAGS) & dead_iflags()) return 0;
    if (*(uint32_t *)(r->ptr + UO_FLAGS) & (RF_BEGINDESTROYED | RF_FINISHDESTROYED)) return 0;
    return r->ptr;
}

int is_a(uintptr_t obj, uintptr_t cls);        /* class chain walk */
int struct_is_child_of(uintptr_t s, uintptr_t base);

/* Names. */
const char *name_str(uint32_t cmp, uint32_t *len, int *wide); /* raw entry bytes, not terminated */
int name_to_utf8(FName n, char *out, size_t cap);              /* adds _N for numbered names, returns length */
int name_eq_ascii(uint32_t cmp, const char *s, size_t len);
FName name_find(const char *s, size_t len, int add);           /* the engine's own (Find never adds); cmp ~0 = none */
uint32_t name_count(void);                                     /* names in the pool (ffw.stats) */
int utf8_to_utf16(const char *s, size_t n, uint16_t *w, size_t cap);

/* Full path like /Script/Engine.Actor or /Game/X.Y_C:Fn */
int obj_path(uintptr_t o, char *out, size_t cap);

/* ---- find.c: objects by path and live lists by class (no repeated whole-game walks) ---- */
uintptr_t find_path(const char *path, size_t len);            /* 0 if not loaded */
void find_reset(void);
int find_all_of(uintptr_t cls, int derived, uintptr_t *out, int cap); /* uses watched lists; first call walks once */
uint32_t find_walks(void);                                     /* whole-array walks so far (should stay tiny) */
int find_listening(void);                                      /* the engine tells of every object made and deleted */
void find_held(uint32_t slot, int by);                         /* a Lua handle of an object of this slot: 1 made, -1 gone */

/* ---- props.c ---- */
enum pkind {
    PK_NONE, PK_BOOL, PK_I8, PK_U8, PK_I16, PK_U16, PK_I32, PK_U32, PK_I64, PK_U64, PK_F32, PK_F64, PK_NAME, PK_STR,
    PK_TEXT, PK_OBJ, PK_CLASS, PK_WEAKOBJ, PK_SOFTOBJ, PK_SOFTCLASS, PK_STRUCT, PK_ARRAY, PK_MAP, PK_SET, PK_ENUM,
    PK_DELEGATE, PK_MCDELEGATE, PK_INTERFACE, PK_FIELDPATH, PK_OTHER
};
typedef struct prop {
    uintptr_t fp;            /* FProperty* */
    uintptr_t fc;            /* its FFieldClass, kept to revalidate the descriptor */
    uint32_t offset, size, dim;
    uint8_t kind, boolmask, boolset, booloff, enumsize; /* bool: FieldMask (read/clear), ByteMask (set) */
    uint8_t pod, zeroctor, nodtor; /* CPF_IsPlainOldData, CPF_ZeroConstructor, CPF_NoDestructor */
    uint64_t flags;
    uintptr_t x0, x1;        /* class / struct / inner / enum ... */
    struct prop *inner;      /* array inner, set element, enum underlying, map key */
    struct prop *inner2;     /* map value */
    FName name;
} prop;
const prop *prop_of_field(uintptr_t fp);                       /* cached descriptor for an FProperty, revalidated */
const prop *prop_find(uintptr_t ustruct, const char *name, size_t len); /* walks super chain, cached */
const prop *prop_find_name(uintptr_t ustruct, FName n);        /* same, by FName */
const char *pkind_name(int k);

/* ---- call.c ---- */
typedef struct fninfo {
    uintptr_t fn;
    objref ref;              /* the function this was built for */
    uint16_t parms_size, ret_off;
    uint8_t has_ret, has_out, is_static, owns; /* owns: some param or the return owns engine memory */
    uint16_t nparams;        /* params in declaration order, return value excluded */
    uint32_t fflags;
    const prop *ret;
    const prop **params;
    uint8_t *is_out;         /* CPF_OutParm and not CPF_ConstParm: the Lua argument must be a table */
} fninfo;
const fninfo *fn_info(uintptr_t fn);
/* engine_extra.c: FFrame::Step (one script expression of a frame), or NULL when its check failed */
typedef void (*step_fn)(void *frame, void *ctx, void *result);
step_fn frame_step(void);
uintptr_t fn_find(uintptr_t cls, const char *name, size_t len); /* walks class chain, cached */
uintptr_t fn_find_name(uintptr_t cls, FName n);
void call_pe(uintptr_t obj, uintptr_t fn, void *parms);         /* virtual ProcessEvent */

/* ---- memory ---- */
void *gm_malloc(size_t n, uint32_t align);   /* engine allocator (GMalloc), for engine-owned buffers */
void gm_free(void *p);
int gm_ready(void);

/* ---- log.c ---- */
void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void rt_log_open(const char *file_name);
double rt_ms(void);                            /* ms since boot, QPC */
uint64_t rt_ticks(void);
double rt_ticks_to_us(uint64_t t);

/* ---- safe reads for self-checks (ReadProcessMemory on ourselves) ---- */
int safe_read(uintptr_t a, void *out, size_t n);
uintptr_t safe_ptr(uintptr_t a);

/* ---- sched.c ---- */
int sched_install(void);                       /* boot thread: swap GEngine's vtable Tick slot */
void sched_frame(double dt);                   /* game thread, after each engine tick */
uint64_t sched_frame_no(void);

/* ---- lua side ---- */
struct lua_State;
int lua_ue_open(struct lua_State *L);          /* registers the UE4SS-style API and ffw.* */
void lua_actions_frame(struct lua_State *L);   /* runs the game-thread actions (lua_glob.c) */
void *rt_lua_alloc(void *ud, void *ptr, size_t osize, size_t nsize);
void rt_alloc_stats(size_t *bytes, size_t *blocks, size_t *slabs);

/* ---- utility hash map: uintptr keys -> void* values, open addressing, game thread only ---- */
typedef struct { uintptr_t *keys; void **vals; uint32_t cap, n; } pmap;
void *pmap_get(const pmap *m, uintptr_t k);
void pmap_put(pmap *m, uintptr_t k, void *v);
void pmap_del(pmap *m, uintptr_t k);
static inline uint32_t hash_ptr(uintptr_t k) { return (uint32_t)(((uint64_t)k * 0x9E3779B97F4A7C15ull) >> 32); }
uint32_t hash_str(const char *s, size_t n);

#endif
