#ifndef BFPP_EXECUTION_H
#define BFPP_EXECUTION_H
#include "bfpp/bytecode.h"
#ifndef EXEC_MAX_BYTES
#define EXEC_MAX_BYTES (64u * 1024u * 1024u)
#endif
enum { EX_GBINARY = OP__COUNT, EX_LBINARY };
typedef struct {
    Insn *code;
    unsigned char *literal;
    int *literalEnd;
    size_t bytes;
} ExecutionPlan;
ExecutionPlan execution_prepare(Program *program);
void execution_destroy(ExecutionPlan *plan, Program *program);
int execution_binary(int op);
#endif
