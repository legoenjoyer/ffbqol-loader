/* Files: ffw.files, and the pack's modules read ahead. */
#include "lua_int.h"
#include "lualib.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

/* ============================================================ ffw.files ==== */
/* ffw.files(dir) -> { {name=, dir=bool, size=, mtime=unix seconds}, ... } or nil, why (1.0.1: for the crash report,
 * which looks for the game's crash folder from the crash's time). Read only: one folder, not its subfolders, "." and ".."
 * left out, at most FILES_MAX entries. UTF-8 names both ways. */
#define FILES_MAX 4096
static void file_entry(lua_State *L, const char *name, int dir, long long size, long long mtime, int k) {
    lua_createtable(L, 0, 4);
    lua_pushstring(L, name); lua_setfield(L, -2, "name");
    lua_pushboolean(L, dir); lua_setfield(L, -2, "dir");
    lua_pushinteger(L, (lua_Integer)size); lua_setfield(L, -2, "size");
    lua_pushinteger(L, (lua_Integer)mtime); lua_setfield(L, -2, "mtime");
    lua_rawseti(L, -2, k);
}
int lua_files(lua_State *L) {
    size_t n;
    const char *dir = luaL_checklstring(L, 1, &n);
    int k = 0;
    wchar_t w[1040];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    int m;
    if (n == 0 || n > 1000 || (m = MultiByteToWideChar(CP_UTF8, 0, dir, (int)n, w, 1030)) <= 0) {
        lua_pushnil(L);
        lua_pushstring(L, "not a usable folder name");
        return 2;
    }
    if (w[m - 1] != L'\\' && w[m - 1] != L'/') w[m++] = L'\\';
    w[m++] = L'*';
    w[m] = 0;
    h = FindFirstFileW(w, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        lua_pushnil(L);
        lua_pushfstring(L, "can't list it (Windows error %d)", (int)GetLastError());
        return 2;
    }
    lua_createtable(L, 16, 0);
    do {
        char name[1024];
        unsigned long long t, sz;
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if (!WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, name, (int)sizeof name, NULL, NULL)) continue;
        t = ((unsigned long long)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime;
        sz = ((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        file_entry(L, name, (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0, (long long)sz,
                   (long long)(t / 10000000ULL) - 11644473600LL, ++k);
    } while (k < FILES_MAX && FindNextFileW(h, &fd));
    FindClose(h);
    return 1;
}

/* =========================================================== read ahead ==== */
/* The pack's modules, read and compiled ahead.
 * The first time a new file is opened took ~8 ms on one PC (its virus scanner, by all signs), on the game's own thread:
 * the pack's first start after an update held the game for 0.8 s instead of 0.2. Compiling 2 MB of Lua is part of every start.
 * The game takes ~7 s to its first frame. Meanwhile a thread of ours opens and compiles every file under Scripts, in a Lua
 * state of its own, and require() then gets the compiled code from memory: string.dump's, with every name and line, under the
 * chunk name the file has. What isn't in it (a file with an error, or one that couldn't be opened) goes the usual way, with the
 * usual messages. Only the pack's own Lua files: never one the player's settings are in. */
static HANDLE g_thread;
static const char WORK[] =
    "local files, dir, sep = ...\n"
    "local code, n = {}, 0\n"
    "local function walk(rel)\n"
    "  for _, f in ipairs(files(dir .. rel) or {}) do\n"
    "    local path = rel .. f.name\n"
    "    if f.dir then walk(path .. sep)\n"
    "    elseif path:find('%.lua$') then\n"
    "      local fn = loadfile(dir .. path, 't')\n"
    "      if fn then code[path:sub(1, -5):gsub('%' .. sep, '.')], n = string.dump(fn), n + 1 end\n"
    "    end\n"
    "  end\n"
    "end\n"
    "walk('')\n"
    "collectgarbage()\n" /* closing the state is the game's thread's: only the code left in it */
    "return code, n\n";

static lua_State *g_A;   /* the thread's own; when it's done, on its stack: { ["qol.core"] = the compiled code } */
static const char *g_scripts;
static int g_used;

static int work(lua_State *L) {
    luaL_openlibs(L);
    if (luaL_loadstring(L, WORK) != LUA_OK) return lua_error(L);
    lua_pushcfunction(L, lua_files);
    lua_pushstring(L, g_scripts);
    lua_pushliteral(L, LUA_DIRSEP);
    lua_call(L, 3, 2);
    return 2;
}
static DWORD WINAPI ahead_thread(LPVOID state) {
    lua_State *L = (lua_State *)state;
    double t0 = rt_ms();
    lua_pushcfunction(L, work);
    if (lua_pcall(L, 0, 2, 0) == LUA_OK)
        rt_log("read ahead: %d files of the pack compiled in %.0f ms, beside the game's loading", (int)lua_tointeger(L, 2), rt_ms() - t0);
    else rt_log("read ahead: stopped: %s", lua_tostring(L, 1));
    lua_settop(L, 1);
    return 0;
}
void ahead_start(const char *scripts) { /* boot thread. scripts: the pack's Scripts folder, its separator at the end; kept */
    g_scripts = scripts;
    if (!(g_A = luaL_newstate())) return;
    if ((g_thread = CreateThread(NULL, 0, ahead_thread, g_A, 0, NULL))) return;
    lua_close(g_A);
    g_A = NULL;
}
static int ready(void) { /* the thread is done (long since, but for a very slow disk: it's given 2 s) and g_A is ours */
    if (g_thread) {
        DWORD w = WaitForSingleObject(g_thread, 2000);
        CloseHandle(g_thread);
        g_thread = NULL;
        if (w != WAIT_OBJECT_0) { /* its state stays with it */
            rt_log("read ahead: not done yet: the pack's files are opened the usual way");
            g_A = NULL;
        }
    }
    return g_A != NULL;
}
int ahead_load(lua_State *L, const char *name, const char *file) { /* -> 1 and the module's function on the stack, or 0 */
    const char *code;
    size_t n;
    int ok;
    if (!ready() || !lua_istable(g_A, 1)) return 0;
    lua_getfield(g_A, 1, name);
    code = lua_tolstring(g_A, -1, &n);
    ok = code && luaL_loadbufferx(L, code, n, file, "b") == LUA_OK;
    if (code && !ok) lua_pop(L, 1);
    lua_settop(g_A, 1);
    g_used += ok;
    return ok;
}
/* In package.searchers, in front of the one that looks along package.path: the pack's own modules, from memory, else from their file. The
 * same two answers and the same errors. (That one is lost in a folder with a ";" in its name: package.path is cut there) */
static int searcher(lua_State *L) {
    const char *name = luaL_checkstring(L, 1);
    const char *file = lua_pushfstring(L, "%s%s.lua", g_scripts, luaL_gsub(L, name, ".", LUA_DIRSEP));
    if (!ahead_load(L, name, file)) {
        int r = luaL_loadfile(L, file);
        if (r == LUA_ERRFILE) return 0;
        if (r != LUA_OK) return luaL_error(L, "error loading module '%s' from file '%s':\n\t%s", name, file, lua_tostring(L, -1));
    }
    lua_pushstring(L, file);
    return 2;
}
void ahead_open(lua_State *L) {
    lua_Integer i;
    if (!g_scripts) return; /* no pack to start */
    lua_getglobal(L, "package");
    lua_getfield(L, -1, "searchers");
    for (i = (lua_Integer)lua_rawlen(L, -1); i >= 2; i--) {
        lua_rawgeti(L, -1, i);
        lua_rawseti(L, -2, i + 1);
    }
    lua_pushcfunction(L, searcher);
    lua_rawseti(L, -2, 2);
    lua_pop(L, 2);
}
int ahead_end(void) { /* the pack is up: the memory goes -> how many files came from it */
    int n = g_used;
    if (ready()) lua_close(g_A);
    g_A = NULL;
    g_used = 0;
    return n;
}
