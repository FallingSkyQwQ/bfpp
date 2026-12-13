#include "bfpp/vm.h"
#include "internal/vm_state.h"
#include "internal/jit.h"
#include "internal/execution.h"
#include "bfpp/platform.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#ifdef BFPP_PROFILE
extern double bfpp_prepare_seconds, bfpp_execute_seconds;
#endif

static int vm_pop(VM *vm, int line)
{
    if (vm->sp <= 0)
        runtime_error(line, "value stack underflow");
    return vm->vstk[--vm->sp];
}

static void vm_push(VM *vm, int v, int line)
{
    if (vm->sp >= MAX_VSTACK)
        runtime_error(line, "value stack overflow");
    vm->vstk[vm->sp++] = v & 255;
}

static int read_int_builtin(void)
{
    int c, v = 0, sign = 1, any = 0;
    do {
        c = getchar();
    } while (c != EOF && isspace((unsigned char)c));
    if (c == '-') {
        sign = -1;
        c = getchar();
    } else if (c == '+') {
        c = getchar();
    }
    while (c != EOF && isdigit((unsigned char)c)) {
        v = (v * 10 + (c - '0')) & 255;
        any = 1;
        c = getchar();
    }
    if (c != EOF) ungetc(c, stdin);
    if (!any)
        return 0;
    return (uint8_t)(v * sign);
}


/* Pin the interpreter entry to a cache line so unrelated code growth cannot
 * shift the hot dispatch loop and change its performance. */
#if defined(__GNUC__)
#define VM_ALIGN __attribute__((aligned(64)))
#else
#define VM_ALIGN
#endif

#define VM_NAME vm_general
#define VM_PLAIN 0
#include "internal/vm_loop.h"
#undef VM_NAME
#undef VM_PLAIN
#define VM_NAME vm_plain
#define VM_PLAIN 1
#include "internal/vm_loop.h"
#undef VM_NAME
#undef VM_PLAIN

long long vm_run(Program *cg, int tapeSize, int trace, long long maxSteps,
                 int stats, int jitRequested)
{
    if (!trace && !maxSteps && !stats && !jitRequested) return vm_plain(cg, tapeSize);
    return vm_general(cg, tapeSize, trace, maxSteps, stats, jitRequested);
}
