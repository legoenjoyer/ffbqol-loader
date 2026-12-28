/* Force-included into Lua's io/os/auxlib/loadlib sources on Windows (loadlib since 1.0.7: require looks for its files with it): file names from Lua are UTF-8, so open them with the
 * wide-character CRT calls (fopen would read them in the ANSI code page: non-ASCII install paths would fail). */
#ifndef FFW_UTF8IO_H
#define FFW_UTF8IO_H
#include <stdio.h>
#include <stdlib.h>
FILE *ffw_fopen(const char *path, const char *mode);
FILE *ffw_freopen(const char *path, const char *mode, FILE *f);
int ffw_remove(const char *path);
int ffw_rename(const char *from, const char *to);
#define fopen ffw_fopen
#define freopen ffw_freopen
#define remove ffw_remove
#define rename ffw_rename
#endif
