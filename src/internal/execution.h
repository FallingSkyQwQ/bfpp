#ifndef BFPP_EXECUTION_H
#define BFPP_EXECUTION_H
#include "bfpp/bytecode.h"
#ifndef EXEC_MAX_BYTES
#define EXEC_MAX_BYTES (64u * 1024u * 1024u)
#endif
enum { EX_GADDI = OP__COUNT, EX_LADDI, EX_GLOADADD, EX_LLOADADD,
       EX_GLTI, EX_LLTI, EX_GBINARY, EX_LBINARY };
typedef struct {
    Insn *code;
    unsigned char *literal;
    int *literalEnd;
    size_t bytes;
} ExecutionPlan;
ExecutionPlan execution_prepare(Program *program);
void execution_destroy(ExecutionPlan *plan, Program *program);
int execution_binary(int op);
int execution_eval_binary(int value, int rhs, int op, int line);
#endif
