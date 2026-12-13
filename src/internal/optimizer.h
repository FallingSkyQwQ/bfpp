#ifndef BFPP_OPTIMIZER_H
#define BFPP_OPTIMIZER_H
#include "bfpp/ast.h"

typedef struct {
    int offsets[128], factors[128], count;
    int lo, hi, sourceDelta;
} BfLoopAnalysis;
int eval_const(Expr *expr, long long *value);
int eval_const_size(Expr *expr, long long *value);
int bf_analyze_loop(Stmt *loop, BfLoopAnalysis *analysis);
#endif
