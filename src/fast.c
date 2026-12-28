/* Fast paths for what the pack does every frame: the keys, the third person aim. Game thread only.
 *  - ffw.keys(list) -> mask, infront: keyboard and mouse keys read from Windows (GetAsyncKeyState, ~0.05 us a key instead
 *    of an engine call each), only while the game's window is in front (else 0, false). list holds Windows virtual-key
 *    codes, at most 63: bit i-1 of mask is list[i]. Swapped mouse buttons (left-handed) follow Windows' setting, as the
 *    game's own input does. The pack still asks the engine once when a key goes down, so menus and text boxes decide.
 *  - ffw.discard: a table to pass for an out value nobody reads: neither read nor written back (a hit result came back as
 *    ~2 KB of new Lua objects every call: the holster placing screen's 84 KB a second).
 *  - ffw.camaim(cm, t [, target]) -> true | false, why: third person's aim done inside the engine's camera update.
 *    APlayerCameraManager::UpdateViewTarget (vtable +0x870) ends every frame by moving the camera manager onto the view it
 *    just worked out ("Synchronize the actor with the view target results"); right after it the camera manager is slid t cm
 *    forward along that view (the crosshair's line, shakes included) facing along it, with K2_TeleportTo (as the pack's
 *    Lua aim did each frame). Only for the camera manager cm, only while the view is target's (when given), and only while
 *    the pack keeps asking (a call at least every BEAT_MS: it stops on its own when the pack stops aiming). Only on this
 *    build's function (its address and first bytes checked): anything else answers false and why, and the aim stays in Lua.
 *    ffw.camaim(false) stops it. ffw.camaim() -> placed, x, y, z, pitch, yaw, lastok, skip: how many times it placed it,
 *    the last place, whether the latest view update placed it, and why the last one that didn't was skipped. */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "lua_int.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

/* ================================================================== ffw.keys ==== */
/* ~25 keys read one at a time with GetAsyncKeyState cost ~28 us a frame (measured). So the keyboard is read in one call: GetKeyboardState, the game thread's own
   state as its window's messages left it. The mouse buttons one at a time (Windows' own: raw mouse input can leave the
   window's state behind). Every 64th read the list's keys and W A S D, space and left shift are compared with Windows'
   own: one Windows has down that the window's state shows up, in 3 checks in a row, and every key is read one at a time
   from then on (logged once). */
static int game_in_front(void) {
    HWND w = GetForegroundWindow();
    DWORD pid = 0;
    if (!w) return 0;
    GetWindowThreadProcessId(w, &pid);
    return pid == GetCurrentProcessId();
}
static int vk_down(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }
static int buttons_swapped(void) { return GetSystemMetrics(SM_SWAPBUTTON) != 0; }
static int kb_read(unsigned char *ks) { return GetKeyboardState(ks) != 0; }
static struct { int async; unsigned n, miss; } KB; /* async: one key at a time from now on; n: reads; miss: checks in a row that differed */
static const unsigned char KB_ALSO[] = { 0x57, 0x41, 0x53, 0x44, 0x20, 0xA0 }; /* W A S D, space, left shift: held most of the time you play */
static int is_mouse(int vk) { return vk == 1 || vk == 2 || (vk >= 4 && vk <= 6); } /* left, right, middle, the two side buttons */
static int f_keys(lua_State *L) {
    lua_Integer mask = 0;
    unsigned char ks[256];
    int n, i, swap, sync, check, differ = 0;
    luaL_checktype(L, 1, LUA_TTABLE);
    if (!game_in_front()) { lua_pushinteger(L, 0); lua_pushboolean(L, 0); return 2; }
    swap = buttons_swapped();
    sync = !KB.async && kb_read(ks);
    check = sync && (++KB.n & 63u) == 0;
    n = (int)lua_rawlen(L, 1);
    if (n > 63) n = 63;
    for (i = 1; i <= n; i++) {
        int vk = lua_rawgeti(L, 1, i) == LUA_TNUMBER ? (int)lua_tointeger(L, -1) : 0, down;
        lua_settop(L, -2);
        if (vk <= 0 || vk >= 256) continue;
        if (is_mouse(vk)) down = vk_down(swap && vk <= 2 ? vk ^ 3 : vk); /* VK_LBUTTON <-> VK_RBUTTON: Windows reports the physical buttons */
        else if (sync) { down = (ks[vk] & 0x80) != 0; if (check && !down && vk_down(vk)) differ = 1; }
        else down = vk_down(vk);
        if (down) mask |= (lua_Integer)1 << (i - 1);
    }
    if (check) {
        for (i = 0; i < (int)sizeof KB_ALSO; i++) if (!(ks[KB_ALSO[i]] & 0x80) && vk_down(KB_ALSO[i])) differ = 1;
        KB.miss = differ ? KB.miss + 1 : 0;
        if (KB.miss >= 3) {
            KB.async = 1;
            rt_log("keys: the window's own key state lagged Windows' 3 checks in a row: every key read one at a time from now on");
        }
    }
    lua_pushinteger(L, mask);
    lua_pushboolean(L, 1);
    return 2;
}

/* =============================================================== ffw.discard ==== */
static const void *g_discard; /* kept alive by a registry reference: Lua tables don't move */
int lua_is_discard(lua_State *L, int i) { return g_discard && lua_type(L, i) == LUA_TTABLE && lua_topointer(L, i) == g_discard; }

/* ================================================================ ffw.camaim ==== */
#define RVA_UVT (g_rva[A_UVT]) /* APlayerCameraManager::UpdateViewTarget (built in for 0.4.0.1, else found by anchors.c) */
#define VT_UVT 0x870u      /* its vtable offset (DoUpdateCamera 0x114941C calls [vtable+0x870]) */
#define BEAT_MS 250.0      /* the pack asks every 0.1 s while it aims */
typedef void (*uvt_fn)(void *self, void *outvt, float dt);
static uvt_fn g_uvt_orig;
static struct {
    int state;            /* 0 not tried, 1 hooked, -1 refused (why) */
    int active, lastok;
    const char *why, *skip;
    objref cm, target, tpref;
    int has_target;
    double t, beat;
    uint32_t vt_target, pov, loc, rot; /* FTViewTarget.Target / .POV, FMinimalViewInfo.Location / .Rotation */
    uintptr_t tp;                      /* Actor:K2_TeleportTo */
    uint32_t tp_size, tp_loc, tp_rot;
    double last[5];
    lua_Integer placed;
    uintptr_t skip_for;   /* the view target the skip text names */
    char skipbuf[160];
} CA;

/* where the camera manager goes: t along the view from its place, facing along it (pitch -180..180, yaw; no roll) */
void camaim_point(const double *loc, const double *rot, double t, double *out_loc, double *out_rot) {
    const double D2R = 3.14159265358979323846 / 180.0;
    double p = rot[0] * D2R, y = rot[1] * D2R, cp = cos(p);
    out_loc[0] = loc[0] + cp * cos(y) * t;
    out_loc[1] = loc[1] + cp * sin(y) * t;
    out_loc[2] = loc[2] + sin(p) * t;
    out_rot[0] = rot[0] > 180.0 ? rot[0] - 360.0 : rot[0];
    out_rot[1] = rot[1];
    out_rot[2] = 0;
}
static void skip_why(const char *s) { CA.skip = s; CA.lastok = 0; }
void camaim_after(void *self, void *outvt) { /* right after the engine's own UpdateViewTarget */
    uint8_t buf[256] __attribute__((aligned(16)));
    uintptr_t cm, want, vt;
    double *dl, *dr;
    if (!CA.active || !outvt) return;
    cm = objref_get(&CA.cm);
    if (!cm) { CA.active = 0; skip_why("the camera manager is gone"); return; }
    if (cm != (uintptr_t)self) return; /* another camera manager's view */
    if (rt_ms() - CA.beat > BEAT_MS) { CA.active = 0; skip_why("the pack stopped asking"); return; }
    if (CA.has_target) {
        want = objref_get(&CA.target);
        vt = *(uintptr_t *)((uintptr_t)outvt + CA.vt_target);
        if (!want) { CA.active = 0; skip_why("your character is gone"); return; }
        if (vt != want) {
            if (CA.skip_for != vt || CA.skip != CA.skipbuf) { /* named once per view target, not every frame */
                char n[96] = "nothing";
                if (vt && obj_alive(vt)) name_to_utf8(uo_name(uo_class(vt)), n, sizeof n);
                snprintf(CA.skipbuf, sizeof CA.skipbuf, "the view is from %s, not your character", n);
                CA.skip_for = vt;
            }
            skip_why(CA.skipbuf);
            return;
        }
    }
    if (objref_get(&CA.tpref) != CA.tp || CA.tp_size > sizeof buf) { CA.active = 0; skip_why("K2_TeleportTo is gone"); return; }
    memset(buf, 0, CA.tp_size);
    dl = (double *)(buf + CA.tp_loc);
    dr = (double *)(buf + CA.tp_rot);
    camaim_point((const double *)((uintptr_t)outvt + CA.pov + CA.loc), (const double *)((uintptr_t)outvt + CA.pov + CA.rot), CA.t, dl, dr);
    call_pe(cm, CA.tp, buf);
    memcpy(CA.last, dl, 3 * sizeof(double));
    CA.last[3] = dr[0];
    CA.last[4] = dr[1];
    CA.lastok = 1;
    if (CA.placed++ == 0) rt_log("camera aim: placed in the engine's view update for the first time (it worked)");
}
static void uvt_detour(void *self, void *outvt, float dt) {
    g_uvt_orig(self, outvt, dt);
    camaim_after(self, outvt);
}
static int camaim_install(uintptr_t cm) {
    uintptr_t st;
    const prop *pt, *pp, *pl, *pr;
    const fninfo *fi;
    static const uint8_t want[16] = {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x20, 0x55, 0x56, 0x57, 0x41, 0x55, 0x41, 0x56, 0x48, 0x8D};
    uintptr_t vt = 0, fn = 0;
    uint8_t b[16];
    if (!safe_read(cm, &vt, 8) || !safe_read(vt + VT_UVT, &fn, 8)) { CA.why = "its view update couldn't be read"; return 0; }
    if (fn != E.base + RVA_UVT) { CA.why = "its view update isn't the one this loader knows (a game update?)"; return 0; }
    if (!safe_read(fn, b, 16) || memcmp(b, want, 16)) { CA.why = "its view update's first bytes aren't the known ones"; return 0; }
    st = find_path("/Script/Engine.TViewTarget", 26);
    pt = st ? prop_find(st, "Target", 6) : NULL;
    pp = st ? prop_find(st, "POV", 3) : NULL;
    st = find_path("/Script/Engine.MinimalViewInfo", 30);
    pl = st ? prop_find(st, "Location", 8) : NULL;
    pr = st ? prop_find(st, "Rotation", 8) : NULL;
    if (!pt || !pp || !pl || !pr || pt->size != 8 || pl->size != 24 || pr->size != 24) { CA.why = "the view's layout wasn't found"; return 0; }
    CA.vt_target = pt->offset; CA.pov = pp->offset; CA.loc = pl->offset; CA.rot = pr->offset;
    CA.tp = fn_find(uo_class(cm), "K2_TeleportTo", 13);
    fi = CA.tp ? fn_info(CA.tp) : NULL;
    if (!fi || fi->nparams < 2 || fi->params[0]->size != 24 || fi->params[1]->size != 24 || fi->parms_size > 256) { CA.why = "K2_TeleportTo wasn't found"; return 0; }
    CA.tp_size = fi->parms_size; CA.tp_loc = fi->params[0]->offset; CA.tp_rot = fi->params[1]->offset;
    objref_make(CA.tp, &CA.tpref);
    if (!mh_detour((void *)fn, (void *)uvt_detour, (void **)&g_uvt_orig, "PlayerCameraManager::UpdateViewTarget", 1)) { CA.why = "the detour couldn't be put in"; return 0; }
    return 1;
}
static int f_camaim(lua_State *L) {
    uintptr_t cm, target = 0;
    if (lua_gettop(L) == 0) {
        int i;
        lua_pushinteger(L, CA.placed);
        for (i = 0; i < 5; i++) lua_pushnumber(L, CA.last[i]);
        lua_pushboolean(L, CA.active && CA.lastok);
        if (CA.skip) lua_pushstring(L, CA.skip); else lua_pushnil(L);
        return 8;
    }
    if (!lua_toboolean(L, 1)) { CA.active = CA.lastok = 0; lua_pushboolean(L, 1); return 1; }
    cm = lua_to_obj(L, 1);
    if (!cm || !fn_find(uo_class(cm), "K2_TeleportTo", 13)) { lua_pushboolean(L, 0); lua_pushliteral(L, "that isn't a valid camera manager"); return 2; }
    if (!lua_isnoneornil(L, 3) && !(target = lua_to_obj(L, 3))) { lua_pushboolean(L, 0); lua_pushliteral(L, "the view's target isn't valid"); return 2; }
    if (CA.state == 0) {
        CA.state = camaim_install(cm) ? 1 : -1;
        if (CA.state < 0) rt_log("camera aim: %s: the aim stays with the pack", CA.why);
        else rt_log("camera aim: done in the engine's view update from now on (hooked)");
    }
    if (CA.state < 0) { lua_pushboolean(L, 0); lua_pushstring(L, CA.why); return 2; }
    if (CA.cm.ptr != cm) CA.lastok = 0;
    objref_make(cm, &CA.cm);
    CA.has_target = target != 0;
    if (target) objref_make(target, &CA.target);
    CA.t = luaL_checknumber(L, 2);
    CA.beat = rt_ms();
    CA.active = 1;
    lua_pushboolean(L, 1);
    return 1;
}

void fast_open(lua_State *L) {
    lua_getglobal(L, "ffw");
    lua_pushcfunction(L, f_keys);
    lua_setfield(L, -2, "keys");
    lua_pushcfunction(L, f_camaim);
    lua_setfield(L, -2, "camaim");
    lua_newtable(L);
    g_discard = lua_topointer(L, -1);
    lua_pushvalue(L, -1);
    luaL_ref(L, LUA_REGISTRYINDEX);
    lua_setfield(L, -2, "discard");
    lua_settop(L, -2);
}
