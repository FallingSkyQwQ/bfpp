#ifndef BFPP_ARENA_H
#define BFPP_ARENA_H
#include "bfpp/common.h"
typedef struct ArenaChunk ArenaChunk;
typedef struct { ArenaChunk *head; } Arena;
void *arena_alloc(Arena *arena, size_t size);
void arena_destroy(Arena *arena);
#endif
