#include "internal/execution.h"
#include "internal/optional_alloc.h"
#include <stdlib.h>
#include <string.h>
int execution_binary(int op)
{
    return (op >= OP_VADD && op <= OP_VMOD) || (op >= OP_CEQ && op <= OP_CGE);
}
ExecutionPlan execution_prepare(Program *p)
{
    ExecutionPlan plan = { p->code, NULL, NULL, 0 };
#ifndef BFPP_REFERENCE_VM
    size_t count = (size_t)p->ncode;
    int i, prints = 0, fuse = 0, repeated = 0;
    if (count > EXEC_MAX_BYTES / (sizeof(Insn) + sizeof(int) + 1)) return plan;
    for (i = 0; i < p->ncode; i++) {
        Insn *in = &p->code[i];
        prints += in->op == OP_PRINTC;
        if (in->op == OP_JMP && in->a <= i) repeated = 1;
        if (i + 2 < p->ncode && (in->op == OP_LOADG || in->op == OP_LOADL) &&
            in[1].op == OP_PUSH && execution_binary(in[2].op)) fuse = 1;
    }
    if (fuse) {
        plan.code = optional_malloc(count * sizeof(Insn));
        if (!plan.code) { plan.code = p->code; return plan; }
        memcpy(plan.code, p->code, count * sizeof(Insn));
        plan.bytes += count * sizeof(Insn);
        for (i = 0; i + 2 < p->ncode; i++) {
            Insn *in = &p->code[i];
            if ((in->op == OP_LOADG || in->op == OP_LOADL) && in[1].op == OP_PUSH && execution_binary(in[2].op)) {
                int store = i + 3 < p->ncode && in[3].a == in->a &&
                            in[3].op == (in->op == OP_LOADG ? OP_STOREG : OP_STOREL);
                plan.code[i].op = in->op == OP_LOADG ? EX_GBINARY : EX_LBINARY;
                plan.code[i].b = (in[1].a & 255) | (in[2].op << 8) | (store << 16);
            }
        }
    }
    /* One-shot output uses the original bounded batching path: preparing a
     * cache only pays off for code that can revisit a literal. */
    if (prints >= 64 && repeated) {
        plan.literal = optional_malloc(count);
        plan.literalEnd = optional_malloc(count * sizeof(int));
        if (!plan.literal || !plan.literalEnd) {
            free(plan.literal); free(plan.literalEnd);
            plan.literal = NULL; plan.literalEnd = NULL;
        } else {
            int end = p->ncode;
            plan.bytes += count * (sizeof(int) + 1);
            for (i = p->ncode - 1; i >= 0; i--) {
                if (p->code[i].op != OP_PRINTC) { end = i; continue; }
                plan.literal[i] = (unsigned char)p->code[i].a;
                plan.literalEnd[i] = end;
            }
        }
    }
#endif
    return plan;
}
void execution_destroy(ExecutionPlan *plan, Program *p)
{
    if (plan->code != p->code) free(plan->code);
    free(plan->literal); free(plan->literalEnd);
    memset(plan, 0, sizeof(*plan));
}
