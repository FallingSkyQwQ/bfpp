#include "internal/jit_memory.h"
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#elif defined(__unix__) || defined(__APPLE__)
#include <sys/mman.h>
#if !defined(MAP_ANONYMOUS) && defined(MAP_ANON)
#define MAP_ANONYMOUS MAP_ANON
#endif
#endif

void jit_memory_free(void *memory, size_t bytes)
{
#ifdef _WIN32
    (void)bytes;
    VirtualFree(memory, 0, MEM_RELEASE);
#elif defined(__unix__) || defined(__APPLE__)
    munmap(memory, bytes);
#else
    (void)memory; (void)bytes;
#endif
}

void *jit_memory_create(const unsigned char *code, size_t bytes)
{
#ifdef BFPP_JIT_MEMORY_FAIL
    (void)code; (void)bytes; return NULL;
#endif
    void *memory = NULL;
#ifdef _WIN32
    DWORD oldProtect;
    memory = VirtualAlloc(NULL, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!memory) return NULL;
    memcpy(memory, code, bytes);
    if (VirtualProtect(memory, bytes, PAGE_EXECUTE_READ, &oldProtect) &&
        FlushInstructionCache(GetCurrentProcess(), memory, bytes)) return memory;
#elif (defined(__unix__) || defined(__APPLE__)) && defined(MAP_ANONYMOUS)
    memory = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED) return NULL;
    memcpy(memory, code, bytes);
    if (mprotect(memory, bytes, PROT_READ | PROT_EXEC) == 0) {
        __builtin___clear_cache((char *)memory, (char *)memory + bytes);
        return memory;
    }
#else
    (void)code; (void)bytes;
    return NULL;
#endif
    jit_memory_free(memory, bytes);
    return NULL;
}
