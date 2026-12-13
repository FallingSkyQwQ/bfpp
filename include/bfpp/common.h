#ifndef BFPP_COMMON_H
#define BFPP_COMMON_H

#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#define BFPP_VERSION "1.0.0"
#define DEFAULT_TAPE 65536
#define MAX_CELLS 65536
#define MAX_VSTACK 8192
#define MAX_CALLSTACK 8192
#define MAX_SOURCE_BYTES (64u * 1024u * 1024u)
extern const char *g_file;
void *xmalloc(size_t n);
void *xcalloc(size_t n, size_t sz);
void *xrealloc(void *p, size_t n);
char *xstrndup(const char *s, size_t n);
char *xstrdup(const char *s);
_Noreturn void compile_error(int line, const char *fmt, ...);
_Noreturn void lex_error(int line, int col, const char *fmt, ...);
_Noreturn void runtime_error(int line, const char *fmt, ...);

#endif
