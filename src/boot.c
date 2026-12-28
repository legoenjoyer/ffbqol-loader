/* version.dll proxy, boot thread, runtime start on the game thread. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdio.h>
#include <string.h>

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"
#include "lua_int.h"

#define RT_BUILD "FFBQOL Loader 1.0.8"

/* ---- version.dll forwarding ---- */
void *g_real[17] __attribute__((used));
static const char *const k_exports[17] = {
    "GetFileVersionInfoA", "GetFileVersionInfoByHandle", "GetFileVersionInfoExA", "GetFileVersionInfoExW",
    "GetFileVersionInfoSizeA", "GetFileVersionInfoSizeExA", "GetFileVersionInfoSizeExW", "GetFileVersionInfoSizeW",
    "GetFileVersionInfoW", "VerFindFileA", "VerFindFileW", "VerInstallFileA", "VerInstallFileW", "VerLanguageNameA",
    "VerLanguageNameW", "VerQueryValueA", "VerQueryValueW"};
#define STUB(i, n)                                                                                                     \
    __asm__(".text\n.globl proxy_" #n "\n.def proxy_" #n "\n.scl 2\n.type 32\n.endef\n.p2align 4\nproxy_" #n           \
            ":\n\tjmp *g_real+8*" #i "(%rip)\n");
STUB(0, GetFileVersionInfoA)
STUB(1, GetFileVersionInfoByHandle)
STUB(2, GetFileVersionInfoExA)
STUB(3, GetFileVersionInfoExW)
STUB(4, GetFileVersionInfoSizeA)
STUB(5, GetFileVersionInfoSizeExA)
STUB(6, GetFileVersionInfoSizeExW)
STUB(7, GetFileVersionInfoSizeW)
STUB(8, GetFileVersionInfoW)
STUB(9, VerFindFileA)
STUB(10, VerFindFileW)
STUB(11, VerInstallFileA)
STUB(12, VerInstallFileW)
STUB(13, VerLanguageNameA)
STUB(14, VerLanguageNameW)
STUB(15, VerQueryValueA)
STUB(16, VerQueryValueW)
static uintptr_t WINAPI not_found_stub(void) {
    SetLastError(ERROR_PROC_NOT_FOUND);
    return 0;
}
static int g_real_ok;
static void resolve_real(void) {
    wchar_t path[MAX_PATH];
    HMODULE real = NULL;
    UINT n = GetSystemDirectoryW(path, MAX_PATH - 20);
    int i;
    if (n && n < MAX_PATH - 20) {
        lstrcatW(path, L"\\version.dll");
        real = LoadLibraryW(path);
    }
    for (i = 0; i < 17; i++) {
        FARPROC p = real ? GetProcAddress(real, k_exports[i]) : NULL;
        g_real[i] = p ? (void *)p : (void *)not_found_stub;
        g_real_ok += p != NULL;
    }
}

/* ---- paths (UTF-8, so non-ASCII install paths work) ---- */
static char g_dir[MAX_PATH * 3]; /* <game>\Binaries\Win64\FFWLoader\ */
static void init_dir(void) {
    wchar_t w[MAX_PATH];
    char *slash;
    DWORD n = GetModuleFileNameW(NULL, w, MAX_PATH - 40);
    if (!n || n >= MAX_PATH - 40) return;
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, g_dir, (int)sizeof g_dir - 16, NULL, NULL)) { g_dir[0] = 0; return; }
    slash = strrchr(g_dir, '\\');
    if (slash) strcpy(slash + 1, "FFWLoader\\");
}
const char *rt_dir(void) { return g_dir; }

/* ---- game thread ---- */
static lua_State *g_L;
static int g_state; /* 0 not started, 1 running, -1 off */
static int g_ue4ss;
void find_init(void);
void find_drain(void);
int listeners_install(void);
void listeners_remove(void);
void hooks_open(lua_State *L);
void hooks_frame(lua_State *L);
void engine_extra_init(void);

static int traceback(lua_State *L) {
    const char *msg = lua_tostring(L, 1);
    luaL_traceback(L, L, msg ? msg : "(error object)", 1);
    return 1;
}
int rt_pcall(lua_State *L, int nargs, int nres) { /* every Lua entry from engine context goes through here */
    int base = lua_gettop(L) - nargs, r;
    lua_pushcfunction(L, traceback);
    lua_insert(L, base);
    r = lua_pcall(L, nargs, nres, base);
    if (r != LUA_OK) {
        rt_log("lua error: %s", lua_tostring(L, -1));
        lua_pop(L, 1);
    }
    lua_remove(L, base);
    return r;
}
static int panic(lua_State *L) { /* last resort: an error outside any protected call */
    rt_log("lua panic (the game will close): %s", lua_tostring(L, -1));
    return 0;
}

static int init_protected(lua_State *L) { /* memory errors here are caught instead of aborting the game */
    luaL_openlibs(L);
    lua_ue_open(L);
    hooks_open(L);
    fast_open(L);
    ahead_open(L);
    lua_pushboolean(L, g_ue4ss);
    lua_setglobal(L, "FFW_UE4SS");
    lua_pushstring(L, RT_BUILD);
    lua_setglobal(L, "FFW_VERSION");
    lua_gc(L, LUA_GCGEN, 5, 300); /* small minor steps, so collections don't land as long frames */
    return 0;
}
static int frame_protected(lua_State *L) {
    lua_actions_frame(L);
    hooks_frame(L);
    return 0;
}


/* A player's install is version.dll plus the FFWQoLPack folder, both in Binaries\Win64. The pack starts from FFWQoLPack\
 * next to the exe, or from its old UE4SS place (ue4ss\Mods\FFWQoLPack, only with its enabled.txt, as UE4SS starts it)
 * when it hasn't been moved yet. The pack's copy under UE4SS stays off by itself while this version.dll is here. */
static int exists_utf8(const char *path) {
    wchar_t w[MAX_PATH * 2];
    DWORD a;
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, w, MAX_PATH * 2)) return 0;
    a = GetFileAttributesW(w);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
/* Where the pack is, looked up once on the boot thread. g_scripts: its Scripts folder, a backslash at the end */
enum { PACK_WIN64, PACK_UE4SS, PACK_OFF, PACK_NONE };
static int g_pack = PACK_NONE;
static char g_scripts[MAX_PATH * 3 + 64];
static void pack_find(void) {
    static const char *const PLACE[2] = {"FFWQoLPack\\", "ue4ss\\Mods\\FFWQoLPack\\"};
    char p[sizeof g_scripts + 16];
    int i, n = (int)strlen(g_dir);
    if (n >= 10 && !strcmp(g_dir + n - 10, "FFWLoader\\")) n -= 10; /* Win64 */
    for (i = 0; i < 2; i++) {
        snprintf(g_scripts, sizeof g_scripts, "%.*s%sScripts\\", n, g_dir, PLACE[i]);
        snprintf(p, sizeof p, "%smain.lua", g_scripts);
        if (!exists_utf8(p)) continue;
        snprintf(p, sizeof p, "%.*s%senabled.txt", n, g_dir, PLACE[i]);
        g_pack = i && !exists_utf8(p) ? PACK_OFF : i;
        return;
    }
}
static void start_scripts(void) {
    char p[sizeof g_scripts + 16];
    double t0 = rt_ms();
    if (g_pack == PACK_NONE) { rt_log("QOL pack: not found next to the game (Binaries\\Win64\\FFWQoLPack): nothing to start"); return; }
    if (g_pack == PACK_OFF) { rt_log("QOL pack: ue4ss\\Mods\\FFWQoLPack has no enabled.txt (turned off there): not started"); return; }
    rt_log("QOL pack: starting from %s%s", g_pack == PACK_UE4SS ? "ue4ss\\Mods\\FFWQoLPack\\ (its old UE4SS place: it can move into Win64)" : "FFWQoLPack\\",
           g_ue4ss ? " (UE4SS is loaded too: its copy stays off)" : "");
    snprintf(p, sizeof p, "%smain.lua", g_scripts);
    if (!ahead_load(g_L, "main", p) && luaL_loadfile(g_L, p) != LUA_OK) { /* chunk name "@<absolute path>", like UE4SS */
        rt_log("QOL pack: can't load it: %s", lua_tostring(g_L, -1));
        lua_pop(g_L, 1);
        return;
    }
    if (rt_pcall(g_L, 0, 0) == LUA_OK) rt_log("QOL pack started in %.0f ms (it worked)", rt_ms() - t0);
    else rt_log("QOL pack: its main.lua stopped with an error (above)");
}

static void runtime_start(void) {
    double t0 = rt_ms();
    int listeners;
    g_ue4ss = GetModuleHandleW(L"UE4SS.dll") != NULL; /* checked on the game thread's first tick: surely loaded by now */
    if (!engine_core_classes()) { g_state = -1; return; }
    listeners = listeners_install(); /* before the scan: nothing created in between is missed */
    find_init();
    g_L = lua_newstate(rt_lua_alloc, NULL);
    if (!g_L) { rt_log("lua: no state"); listeners_remove(); g_state = -1; return; }
    lua_atpanic(g_L, panic);
    lua_pushcfunction(g_L, init_protected);
    if (lua_pcall(g_L, 0, 0, 0) != LUA_OK) {
        rt_log("lua: setup failed: %s", lua_tostring(g_L, -1));
        lua_close(g_L);
        g_L = NULL;
        listeners_remove();
        g_state = -1;
        return;
    }
    rt_log("runtime started in %.1f ms (Lua %s, listeners %s)", rt_ms() - t0, LUA_RELEASE, listeners ? "on" : "off");
    g_state = 1;
    start_scripts();
}

static volatile double g_last_frame_ms = -1; /* for the exit line (a hang before the exit shows as a long gap) */
void rt_frame(double dt) {
    (void)dt;
    g_last_frame_ms = rt_ms();
    if (g_state == 0) {
        int n;
        runtime_start();
        if ((n = ahead_end()) != 0) rt_log("read ahead: %d files came from memory (it worked)", n);
    }
    if (g_state != 1) return;
    find_drain();
    lua_pushcfunction(g_L, frame_protected);
    if (lua_pcall(g_L, 0, 0, 0) != LUA_OK) {
        rt_log("lua: frame error: %s", lua_tostring(g_L, -1));
        lua_pop(g_L, 1);
    }
}

/* ---- boot thread ---- */
static DWORD WINAPI boot_thread(LPVOID unused) {
    int pack, ue4ss;
    (void)unused;
    init_dir();
    rt_log_open("ffw_loader.log");
    rt_log("%s. version.dll forwarding: %d of 17 exports.", RT_BUILD, g_real_ok);
    if ((ue4ss = GetModuleHandleW(L"UE4SS.dll") != NULL)) rt_log("UE4SS is loaded too. Our hooks chain on top of its own where both hook the same function.");
    pack_find();
    if ((pack = g_pack == PACK_WIN64 || g_pack == PACK_UE4SS)) ahead_start(g_scripts);
    if (engine_find()) {
        engine_extra_init();
        if (pack && !ue4ss) notify_install(); /* the pack always needs it, and it has to stop the game's threads (detour.c): here the game's own doesn't wait for it. With UE4SS at its first use, on top of UE4SS's */
        if (sched_install()) return 0;
    }
    rt_log("runtime off (see above)");
    ahead_end();
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID reserved) {
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        HANDLE t;
        DisableThreadLibraryCalls(h);
        resolve_real();
        t = CreateThread(NULL, 0, boot_thread, NULL, 0, NULL);
        if (t) CloseHandle(t);
    } else if (reason == DLL_PROCESS_DETACH && reserved) {
        /* the process ending through ExitProcess (the game's own exit). A crash, a kill from Task Manager or
         * Steam, or TerminateProcess never gets here, so a log without this line didn't end normally. */
        uint64_t frames = sched_frame_no();
        double last = g_last_frame_ms;
        if (last >= 0) rt_log("process exit: the game closed normally (%llu frames; the last one %.1f s before)", (unsigned long long)frames, (rt_ms() - last) / 1000.0);
        else rt_log("process exit: the game closed normally (before the first frame)");
    }
    return TRUE;
}
