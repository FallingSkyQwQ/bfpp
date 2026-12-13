#ifndef BFPP_SYMBOLS_H
#define BFPP_SYMBOLS_H
#include "bfpp/common.h"

typedef struct Sym {
    const char *name; /* Borrowed from AST until compilation completes. */
    int isArray;
    int arraySize;
    int offset;
    int isGlobal;
    uint32_t hash;
    int next;
} Sym;

typedef struct Scope {
    Sym *items;
    int n, cap;
    int *buckets;
    int nbuckets;
    struct Scope *parent;
    int isFunc;
} Scope;
Scope *scope_new(Scope *parent, int isFunc);
void scope_free(Scope *scope);
Sym *scope_find_here(Scope *scope, const char *name);
Sym *scope_find(Scope *scope, const char *name);
Sym *scope_add(Scope *scope, const char *name, int isArray, int arraySize,
               int offset, int isGlobal);
#endif
