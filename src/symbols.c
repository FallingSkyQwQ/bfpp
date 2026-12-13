#include "internal/symbols.h"
#include <stdlib.h>
#include <string.h>

Scope *scope_new(Scope *parent, int isFunc)
{
    Scope *s = xcalloc(1, sizeof(*s));
    s->parent = parent;
    s->isFunc = isFunc;
    return s;
}

void scope_free(Scope *s)
{
    free(s->items);
    free(s->buckets);
    free(s);
}

static uint32_t name_hash(const char *name)
{
    uint32_t h = 2166136261u;
    while (*name) {
        h ^= (unsigned char)*name++;
        h *= 16777619u;
    }
    return h;
}

static void scope_rehash(Scope *s, int nbuckets)
{
    int i;
    free(s->buckets);
    s->buckets = xmalloc((size_t)nbuckets * sizeof(int));
    s->nbuckets = nbuckets;
    for (i = 0; i < nbuckets; i++)
        s->buckets[i] = -1;
    for (i = 0; i < s->n; i++) {
        int bucket = (int)(s->items[i].hash & (uint32_t)(nbuckets - 1));
        s->items[i].next = s->buckets[bucket];
        s->buckets[bucket] = i;
    }
}

static Sym *scope_find_hash(Scope *s, const char *name, uint32_t hash)
{
    int i;
    if (!s->nbuckets) return NULL;
    for (i = s->buckets[hash & (uint32_t)(s->nbuckets - 1)]; i >= 0; i = s->items[i].next)
        if (s->items[i].hash == hash && strcmp(s->items[i].name, name) == 0)
            return &s->items[i];
    return NULL;
}
Sym *scope_find_here(Scope *s, const char *name)
{
    return scope_find_hash(s, name, name_hash(name));
}
Sym *scope_find(Scope *s, const char *name)
{
    uint32_t hash = name_hash(name);
    for (; s; s = s->parent) {
        Sym *x = scope_find_hash(s, name, hash);
        if (x) return x;
    }
    return NULL;
}

Sym *scope_add(Scope *s, const char *name, int isArray, int arraySize,
                      int offset, int isGlobal)
{
    if (s->n == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 8;
        s->items = xrealloc(s->items, (size_t)s->cap * sizeof(Sym));
    }
    if (!s->nbuckets || s->n >= s->nbuckets * 3 / 4)
        scope_rehash(s, s->nbuckets ? s->nbuckets * 2 : 16);
    Sym *x = &s->items[s->n];
    x->hash = name_hash(name);
    {
        int bucket = (int)(x->hash & (uint32_t)(s->nbuckets - 1));
        x->next = s->buckets[bucket];
        s->buckets[bucket] = s->n++;
    }
    x->name = name;
    x->isArray = isArray;
    x->arraySize = arraySize;
    x->offset = offset;
    x->isGlobal = isGlobal;
    return x;
}
