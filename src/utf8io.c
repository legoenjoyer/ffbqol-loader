/* UTF-8 file names for Lua's io/os functions on Windows (see utf8io.h). */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <wchar.h>

static int widen(const char *s, wchar_t *w, int cap) {
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w, cap);
    if (!n) n = MultiByteToWideChar(CP_ACP, 0, s, -1, w, cap); /* not UTF-8: take it as the ANSI code page */
    return n;
}
FILE *ffw_fopen(const char *path, const char *mode) {
    wchar_t wp[1024], wm[16];
    if (!widen(path, wp, 1024) || !widen(mode, wm, 16)) return NULL;
    return _wfopen(wp, wm);
}
FILE *ffw_freopen(const char *path, const char *mode, FILE *f) {
    wchar_t wp[1024], wm[16];
    if (!path) return NULL;
    if (!widen(path, wp, 1024) || !widen(mode, wm, 16)) return NULL;
    return _wfreopen(wp, wm, f);
}
int ffw_remove(const char *path) {
    wchar_t wp[1024];
    if (!widen(path, wp, 1024)) return -1;
    return _wremove(wp);
}
int ffw_rename(const char *from, const char *to) {
    wchar_t a[1024], b[1024];
    if (!widen(from, a, 1024) || !widen(to, b, 1024)) return -1;
    return _wrename(a, b);
}
