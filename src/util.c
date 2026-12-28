/* Logging, timing, safe reads, small hash maps. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "rt.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
static HANDLE g_log = INVALID_HANDLE_VALUE;
static LARGE_INTEGER g_qpf, g_qp0;

void rt_log_open(const char *file_name) {
    wchar_t path[MAX_PATH], *slash;
    int i;
    QueryPerformanceFrequency(&g_qpf);
    QueryPerformanceCounter(&g_qp0);
    if (!GetModuleFileNameW(NULL, path, MAX_PATH - 64)) return;
    slash = wcsrchr(path, L'\\');
    if (!slash) return;
    for (i = 0; file_name[i] && i < 60; i++) slash[1 + i] = (wchar_t)file_name[i];
    slash[1 + i] = 0;
    { /* the last session's log kept as <name>_prev.log (how it ended survives the next start) */
        wchar_t prev[MAX_PATH], *dot;
        lstrcpyW(prev, path);
        dot = wcsrchr(prev, L'.');
        if (dot && dot > wcsrchr(prev, L'\\') && (size_t)(dot - prev) + 10 < MAX_PATH) {
            lstrcpyW(dot, L"_prev.log");
            MoveFileExW(path, prev, MOVEFILE_REPLACE_EXISTING);
        }
    }
    g_log = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
}
uint64_t rt_ticks(void) {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (uint64_t)c.QuadPart;
}
double rt_ticks_to_us(uint64_t t) { return (double)t * 1e6 / (double)g_qpf.QuadPart; }
double rt_ms(void) { return (double)(rt_ticks() - (uint64_t)g_qp0.QuadPart) * 1000.0 / (double)g_qpf.QuadPart; }
static void log_write(const char *s, size_t n) {
    DWORD w;
    if (g_log != INVALID_HANDLE_VALUE) WriteFile(g_log, s, (DWORD)n, &w, NULL);
}
int safe_read(uintptr_t a, void *out, size_t n) {
    SIZE_T got = 0;
    if (a < 0x10000 || a >= 0x7FFFFFFFFFF0ull) return 0;
    return ReadProcessMemory(GetCurrentProcess(), (LPCVOID)a, out, n, &got) && got == n;
}

void rt_log(const char *fmt, ...) {
    char buf[2048];
    va_list ap;
    int k = snprintf(buf, sizeof buf, "[%9.1f] ", rt_ms()), n;
    va_start(ap, fmt);
    n = vsnprintf(buf + k, sizeof buf - (size_t)k - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    n += k;
    if (n > (int)sizeof buf - 3) n = (int)sizeof buf - 3;
    buf[n++] = '\r';
    buf[n++] = '\n';
    log_write(buf, (size_t)n);
}

uintptr_t safe_ptr(uintptr_t a) {
    uintptr_t v = 0;
    return safe_read(a, &v, 8) ? v : 0;
}

/* ---- pmap: open addressing with linear probing and backward-shift delete. Key 0 is reserved. ---- */
static void pmap_grow(pmap *m) {
    uint32_t oc = m->cap, i, nc = oc ? oc * 2 : 64;
    uintptr_t *ok = m->keys;
    void **ov = m->vals;
    m->keys = (uintptr_t *)calloc(nc, sizeof *m->keys);
    m->vals = (void **)calloc(nc, sizeof *m->vals);
    if (!m->keys || !m->vals) abort();
    m->cap = nc;
    m->n = 0;
    for (i = 0; i < oc; i++)
        if (ok[i]) pmap_put(m, ok[i], ov[i]);
    free(ok);
    free(ov);
}
void *pmap_get(const pmap *m, uintptr_t k) {
    uint32_t i, mask;
    if (!m->cap || !k) return NULL;
    mask = m->cap - 1;
    for (i = hash_ptr(k) & mask; m->keys[i]; i = (i + 1) & mask)
        if (m->keys[i] == k) return m->vals[i];
    return NULL;
}
void pmap_put(pmap *m, uintptr_t k, void *v) {
    uint32_t i, mask;
    if (!k) return;
    if ((m->n + 1) * 4 >= m->cap * 3) pmap_grow(m);
    mask = m->cap - 1;
    for (i = hash_ptr(k) & mask; m->keys[i]; i = (i + 1) & mask)
        if (m->keys[i] == k) { m->vals[i] = v; return; }
    m->keys[i] = k;
    m->vals[i] = v;
    m->n++;
}
void pmap_del(pmap *m, uintptr_t k) {
    uint32_t i, j, mask;
    if (!m->cap || !k) return;
    mask = m->cap - 1;
    for (i = hash_ptr(k) & mask; m->keys[i]; i = (i + 1) & mask)
        if (m->keys[i] == k) break;
    if (!m->keys[i]) return;
    m->keys[i] = 0;
    m->vals[i] = NULL;
    m->n--;
    for (j = (i + 1) & mask; m->keys[j]; j = (j + 1) & mask) { /* re-place followers */
        uintptr_t kk = m->keys[j];
        void *vv = m->vals[j];
        m->keys[j] = 0;
        m->vals[j] = NULL;
        m->n--;
        pmap_put(m, kk, vv);
    }
}

uint32_t hash_str(const char *s, size_t n) { /* FNV-1a */
    uint32_t h = 2166136261u;
    size_t i;
    for (i = 0; i < n; i++) h = (h ^ (uint8_t)s[i]) * 16777619u;
    return h;
}
