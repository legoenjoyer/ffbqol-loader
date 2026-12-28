/* Property descriptors (one per FProperty, revalidated on every lookup) and name lookups cached per (struct, name).
 * Subtype fields on this build: object/class/interface/fieldpath class 0x70,
 * class/softclass MetaClass 0x78, struct 0x70, array Inner 0x78 (ArrayFlags 0x70), map key 0x70 value 0x78,
 * set element 0x70, byte enum 0x70, enum underlying 0x70 + enum 0x78, bool FieldSize/ByteOffset/ByteMask/FieldMask
 * 0x70-0x73, delegate signature 0x70.
 * FProperties of unloaded Blueprint classes are freed and their addresses come back for other properties,
 * so a descriptor found by address is checked against the fields it was built from and rebuilt when they differ. The
 * old one is never freed (another cache may still point at it until it revalidates). */
#include <stdlib.h>

#include "rt.h"

static const struct { const char *n; uint8_t k; } KINDS[] = {
    {"BoolProperty", PK_BOOL}, {"ByteProperty", PK_U8}, {"Int8Property", PK_I8}, {"Int16Property", PK_I16},
    {"UInt16Property", PK_U16}, {"IntProperty", PK_I32}, {"UInt32Property", PK_U32}, {"Int64Property", PK_I64},
    {"UInt64Property", PK_U64}, {"FloatProperty", PK_F32}, {"DoubleProperty", PK_F64}, {"NameProperty", PK_NAME},
    {"StrProperty", PK_STR}, {"TextProperty", PK_TEXT}, {"ObjectProperty", PK_OBJ}, {"ObjectPtrProperty", PK_OBJ},
    {"ClassProperty", PK_CLASS}, {"ClassPtrProperty", PK_CLASS}, {"WeakObjectProperty", PK_WEAKOBJ},
    {"LazyObjectProperty", PK_OTHER}, {"SoftObjectProperty", PK_SOFTOBJ}, {"SoftClassProperty", PK_SOFTCLASS},
    {"InterfaceProperty", PK_INTERFACE}, {"StructProperty", PK_STRUCT}, {"ArrayProperty", PK_ARRAY},
    {"MapProperty", PK_MAP}, {"SetProperty", PK_SET}, {"EnumProperty", PK_ENUM}, {"DelegateProperty", PK_DELEGATE},
    {"MulticastDelegateProperty", PK_MCDELEGATE}, {"MulticastInlineDelegateProperty", PK_MCDELEGATE},
    {"MulticastSparseDelegateProperty", PK_MCDELEGATE}, {"FieldPathProperty", PK_FIELDPATH},
};
static const char *const KNAMES[] = {"none", "bool", "int8", "uint8", "int16", "uint16", "int32", "uint32", "int64",
    "uint64", "float", "double", "name", "string", "text", "object", "class", "weak object", "soft object",
    "soft class", "struct", "array", "map", "set", "enum", "delegate", "multicast delegate", "interface",
    "field path", "other"};
const char *pkind_name(int k) { return (k >= 0 && k <= PK_OTHER) ? KNAMES[k] : "?"; }

static pmap g_kind_by_fc;   /* FFieldClass* -> kind + 1 (FFieldClasses are static: never freed) */
static pmap g_prop_by_fp;   /* FProperty* -> prop* (revalidated) */

static int kind_of_fc(uintptr_t fc) {
    void *c = pmap_get(&g_kind_by_fc, fc);
    char nb[64];
    size_t i;
    int k = PK_OTHER;
    if (c) return (int)(uintptr_t)c - 1;
    name_to_utf8(*(FName *)(fc + FFC_NAME), nb, sizeof nb);
    for (i = 0; i < sizeof KINDS / sizeof KINDS[0]; i++)
        if (!strcmp(nb, KINDS[i].n)) { k = KINDS[i].k; break; }
    if (k == PK_OTHER) rt_log("props: property type %s isn't supported (reads raise an error, like UE4SS)", nb);
    pmap_put(&g_kind_by_fc, fc, (void *)(uintptr_t)(k + 1));
    return k;
}

static int still_same(const prop *p, uintptr_t fp) {
    if (*(uintptr_t *)(fp + FF_CLASS) != p->fc || *(uint32_t *)(fp + FP_OFFSET) != p->offset ||
        *(uint32_t *)(fp + FP_ELEMSIZE) != p->size || *(uint64_t *)(fp + FP_PFLAGS) != p->flags ||
        ((FName *)(fp + FF_NAME))->cmp != p->name.cmp || ((FName *)(fp + FF_NAME))->num != p->name.num)
        return 0;
    switch (p->kind) {
    case PK_ARRAY: return *(uintptr_t *)(fp + FP_X1) == p->x0 && (!p->inner || still_same(p->inner, p->x0));
    case PK_MAP:
        return *(uintptr_t *)(fp + FP_X0) == p->x0 && *(uintptr_t *)(fp + FP_X1) == p->x1 &&
               (!p->inner || still_same(p->inner, p->x0)) && (!p->inner2 || still_same(p->inner2, p->x1));
    case PK_SET: return *(uintptr_t *)(fp + FP_X0) == p->x0 && (!p->inner || still_same(p->inner, p->x0));
    case PK_ENUM: return *(uintptr_t *)(fp + FP_X0) == p->x0 && *(uintptr_t *)(fp + FP_X1) == p->x1;
    case PK_CLASS: case PK_SOFTCLASS: return *(uintptr_t *)(fp + FP_X0) == p->x0 && *(uintptr_t *)(fp + FP_X1) == p->x1;
    case PK_OBJ: case PK_WEAKOBJ: case PK_SOFTOBJ: case PK_INTERFACE: case PK_STRUCT: case PK_U8: case PK_DELEGATE:
        return *(uintptr_t *)(fp + FP_X0) == p->x0;
    case PK_BOOL: return *(uint8_t *)(fp + FP_X0 + 1) == p->booloff && *(uint8_t *)(fp + FP_X0 + 3) == p->boolmask;
    default: return 1;
    }
}

const prop *prop_of_field(uintptr_t fp) {
    prop *p = (prop *)pmap_get(&g_prop_by_fp, fp);
    if (p && still_same(p, fp)) return p;
    p = (prop *)calloc(1, sizeof *p);
    if (!p) return NULL;
    p->fp = fp;
    p->fc = *(uintptr_t *)(fp + FF_CLASS);
    p->name = *(FName *)(fp + FF_NAME);
    p->offset = *(uint32_t *)(fp + FP_OFFSET);
    p->size = *(uint32_t *)(fp + FP_ELEMSIZE);
    p->dim = *(uint32_t *)(fp + FP_ARRAYDIM);
    p->flags = *(uint64_t *)(fp + FP_PFLAGS);
    p->pod = (p->flags & CPF_ISPLAINOLDDATA) != 0;
    p->zeroctor = (p->flags & CPF_ZEROCONSTRUCTOR) != 0;
    p->nodtor = (p->flags & CPF_NODESTRUCTOR) != 0;
    p->kind = (uint8_t)kind_of_fc(p->fc);
    switch (p->kind) {
    case PK_BOOL:
        p->booloff = *(uint8_t *)(fp + FP_X0 + 1);
        p->boolset = *(uint8_t *)(fp + FP_X0 + 2);  /* ByteMask */
        p->boolmask = *(uint8_t *)(fp + FP_X0 + 3); /* FieldMask: 0xFF for a native bool, the bit for a bitfield */
        break;
    case PK_U8: case PK_DELEGATE: p->x0 = *(uintptr_t *)(fp + FP_X0); break; /* optional UEnum / signature */
    case PK_OBJ: case PK_WEAKOBJ: case PK_SOFTOBJ: case PK_INTERFACE: p->x0 = *(uintptr_t *)(fp + FP_X0); break;
    case PK_CLASS: case PK_SOFTCLASS: p->x0 = *(uintptr_t *)(fp + FP_X0); p->x1 = *(uintptr_t *)(fp + FP_X1); break;
    case PK_STRUCT: p->x0 = *(uintptr_t *)(fp + FP_X0); break;
    case PK_ARRAY: p->x0 = *(uintptr_t *)(fp + FP_X1); p->inner = p->x0 ? (prop *)prop_of_field(p->x0) : NULL; break;
    case PK_SET: p->x0 = *(uintptr_t *)(fp + FP_X0); p->inner = p->x0 ? (prop *)prop_of_field(p->x0) : NULL; break;
    case PK_MAP:
        p->x0 = *(uintptr_t *)(fp + FP_X0);
        p->x1 = *(uintptr_t *)(fp + FP_X1);
        p->inner = p->x0 ? (prop *)prop_of_field(p->x0) : NULL;
        p->inner2 = p->x1 ? (prop *)prop_of_field(p->x1) : NULL;
        break;
    case PK_ENUM:
        p->x0 = *(uintptr_t *)(fp + FP_X0);
        p->x1 = *(uintptr_t *)(fp + FP_X1);
        p->inner = p->x0 ? (prop *)prop_of_field(p->x0) : NULL;
        p->enumsize = p->inner ? (uint8_t)p->inner->size : 1;
        break;
    default: break;
    }
    pmap_put(&g_prop_by_fp, fp, p);
    return p;
}

/* (struct, name) cache. The struct is checked by its weak ref, so a reloaded class at the same address can't hit. */
typedef struct { uintptr_t st; objref ref; uint32_t h; uint8_t len; char name[47]; const prop *p; } pentry;
static pentry *g_pe;
static uint32_t g_pecap, g_pen;

static pentry *pe_find(uintptr_t st, const char *name, size_t len, uint32_t h, int create) {
    uint32_t i, mask;
    if (len > 46) return NULL;
    if (!g_pecap) { g_pecap = 4096; g_pe = (pentry *)calloc(g_pecap, sizeof *g_pe); }
    if (create && (g_pen + 1) * 2 >= g_pecap) {
        pentry *old = g_pe;
        uint32_t oc = g_pecap, j;
        g_pecap *= 2;
        g_pe = (pentry *)calloc(g_pecap, sizeof *g_pe);
        g_pen = 0;
        for (j = 0; j < oc; j++)
            if (old[j].st) { pentry *s = pe_find(old[j].st, old[j].name, old[j].len, old[j].h, 1); *s = old[j]; g_pen++; }
        free(old);
    }
    mask = g_pecap - 1;
    for (i = (h ^ hash_ptr(st)) & mask; g_pe[i].st; i = (i + 1) & mask)
        if (g_pe[i].st == st && g_pe[i].h == h && g_pe[i].len == len && !memcmp(g_pe[i].name, name, len)) return &g_pe[i];
    return create ? &g_pe[i] : NULL;
}

/* By FName: names compare by (index, number), case-insensitively like the engine ("Health_0" is
 * {Health, 1}). Own properties first, then the super chain. */
const prop *prop_find_name(uintptr_t st, FName n) {
    uintptr_t s, f;
    int depth;
    if (n.cmp == 0xFFFFFFFFu) return NULL;
    for (s = st, depth = 0; s && depth < 64; s = *(uintptr_t *)(s + US_SUPER), depth++)
        for (f = *(uintptr_t *)(s + US_CPROPS); f; f = *(uintptr_t *)(f + FF_NEXT)) {
            FName fn = *(FName *)(f + FF_NAME);
            if (fn.cmp == n.cmp && fn.num == n.num) return prop_of_field(f);
        }
    return NULL;
}

const prop *prop_find(uintptr_t st, const char *name, size_t len) {
    uint32_t h = hash_str(name, len);
    pentry *e = pe_find(st, name, len, h, 0);
    const prop *found;
    if (e && objref_get(&e->ref) == st) {
        if (!e->p) return NULL;
        return prop_of_field(e->p->fp) == e->p ? e->p : (e->p = prop_of_field(e->p->fp));
    }
    found = prop_find_name(st, name_find(name, len, 0));
    if (len <= 46) {
        if (!e) { e = pe_find(st, name, len, h, 1); g_pen++; }
        e->st = st;
        objref_make(st, &e->ref);
        e->h = h;
        e->len = (uint8_t)len;
        memcpy(e->name, name, len);
        e->p = found;
    }
    return found;
}
