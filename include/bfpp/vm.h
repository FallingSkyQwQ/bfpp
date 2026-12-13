#ifndef BFPP_VM_H
#define BFPP_VM_H

#include "bytecode.h"

long long vm_run(Program *program, int tapeSize, int trace, long long maxSteps,
                 int stats, int jitRequested);

#endif
