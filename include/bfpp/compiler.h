#ifndef BFPP_COMPILER_H
#define BFPP_COMPILER_H

#include "ast.h"
#include "bytecode.h"

Program *compile_program(StmtVec *program, int optimize);

#endif
