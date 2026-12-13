#ifndef BFPP_VM_STATE_H
#define BFPP_VM_STATE_H
#include "bfpp/common.h"

typedef struct {
    int pc, fp, frameTop;
} CallFrame;

typedef struct {
    uint8_t *tape;
    int tapeSize;
    int dp;
    uint8_t *vars;
    int fp;
    int frameTop;
    int *vstk;
    int sp;
    CallFrame *cstk;
    int csp;
    const void *const *jitTargets;
    int jitError;
    long long jitSteps, jitCalls;
} VM;
#endif
