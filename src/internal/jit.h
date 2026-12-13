#ifndef BFPP_JIT_H
#define BFPP_JIT_H
#include "bfpp/bytecode.h"
#include "vm_state.h"

#if !defined(BFPP_NO_JIT) && (defined(__x86_64__) || defined(_M_X64)) && \
    (defined(_WIN32) || defined(__unix__) || defined(__APPLE__))
#define BFPP_JIT_X64 1
#else
#define BFPP_JIT_X64 0
#endif

#define JIT_MAX_BYTES (16u * 1024u * 1024u)
#define JIT_MAX_INSNS 65536

typedef int (*JitFn)(VM *, const void *);
typedef struct {
    void *memory;
    size_t bytes, *labels;
    unsigned char *entries;
    JitFn enter;
    int active, emitted;
    const char *reason;
} JitProgram;
int jit_supported(int op);
JitProgram jit_prepare(Program *program, int stats);
void jit_destroy(JitProgram *program);
#endif
