#ifndef BFPP_OPTIONAL_ALLOC_H
#define BFPP_OPTIONAL_ALLOC_H
#include <stdlib.h>
static inline void *optional_malloc(size_t n)
{
#ifdef BFPP_OPT_ALLOC_FAIL
    (void)n; return NULL;
#else
    return malloc(n);
#endif
}
static inline void *optional_calloc(size_t n, size_t size)
{
#ifdef BFPP_OPT_ALLOC_FAIL
    (void)n; (void)size; return NULL;
#else
    return calloc(n, size);
#endif
}
static inline void *optional_realloc(void *p, size_t n)
{
#ifdef BFPP_OPT_ALLOC_FAIL
    (void)p; (void)n; return NULL;
#else
    return realloc(p, n);
#endif
}
#endif
