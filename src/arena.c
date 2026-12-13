#include "internal/arena.h"
#include <stdlib.h>
#include <string.h>
struct ArenaChunk {
    ArenaChunk *next;
    size_t used, capacity;
    max_align_t data[];
};
void *arena_alloc(Arena *arena, size_t size)
{
    const size_t alignment = _Alignof(max_align_t);
    ArenaChunk *c = arena->head;
    size_t padded = (size + alignment - 1) / alignment * alignment;
    if (size > SIZE_MAX - alignment || padded > SIZE_MAX - sizeof(*c))
        compile_error(0, "AST allocation too large");
    if (!c || padded > c->capacity - c->used) {
        size_t capacity = padded > 65536 ? padded : 65536;
        c = xmalloc(sizeof(*c) + capacity);
        c->next = arena->head; c->used = 0; c->capacity = capacity;
        arena->head = c;
    }
    void *p = (unsigned char *)c->data + c->used;
    c->used += padded;
    memset(p, 0, size);
    return p;
}
void arena_destroy(Arena *arena)
{
    ArenaChunk *c = arena->head;
    while (c) { ArenaChunk *next = c->next; free(c); c = next; }
    arena->head = NULL;
}
