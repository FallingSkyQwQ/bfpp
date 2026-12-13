#ifndef BFPP_BYTECODE_H
#define BFPP_BYTECODE_H

#include "common.h"

enum {
    OP_HALT = 0, OP_TADD, OP_TSHIFT, OP_TSET, OP_TMULADD, OP_OUT, OP_IN,
    OP_PUSH, OP_DUP, OP_POP,
    OP_LOADG, OP_STOREG, OP_LOADGIDX, OP_STOREGIDX,
    OP_LOADL, OP_STOREL, OP_LOADLIDX, OP_STORELIDX,
    OP_VADD, OP_VSUB, OP_VMUL, OP_VDIV, OP_VMOD, OP_VNEG, OP_VNOT,
    OP_CEQ, OP_CNE, OP_CLT, OP_CLE, OP_CGT, OP_CGE,
    OP_JMP, OP_JZ, OP_JNZ, OP_TJZ,
    OP_CALL, OP_CALLBI, OP_RET, OP_PRINTC,
    OP__COUNT
};

typedef struct {
    uint8_t op;
    int32_t a, b;
    int32_t line;
} Insn;

typedef struct {
    char *name;
    int argc;
    int frameSize;
    int entry;
} Func;

typedef struct {
    Insn *code;
    int ncode;
    Func *funcs;
    int nfuncs;
    int globalSize;
} Program;

const char *op_name(int op);
void program_destroy(Program *program);
void save_bfc(Program *program, const char *path);
Program *load_bfc(const char *path);
int is_bfc_file(const char *path);
void disassemble(Program *program);

#endif
