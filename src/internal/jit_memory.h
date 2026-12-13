#ifndef BFPP_JIT_MEMORY_H
#define BFPP_JIT_MEMORY_H
#include "bfpp/common.h"
void *jit_memory_create(const unsigned char *code, size_t bytes);
void jit_memory_free(void *memory, size_t bytes);
#endif
