#ifndef BFPP_AST_H
#define BFPP_AST_H

#include "common.h"

typedef enum {
    OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_MOD,
    OP_EQ, OP_NE, OP_LT, OP_LE, OP_GT, OP_GE,
    OP_LAND, OP_LOR, OP_NEG, OP_NOT
} OpKind;

typedef enum { E_NUM, E_VAR, E_CALL, E_BIN, E_UNARY } ExprKind;

typedef struct Expr Expr;
struct Expr {
    ExprKind kind;
    int op;
    long long num;
    char *name;
    Expr *a, *b;      /* E_BIN: a,b; E_VAR: a = index; E_UNARY: a */
    Expr **args;
    int nargs, argcap;
    int line;
};

typedef enum {
    S_BF, S_BFLOOP, S_BLOCK, S_DECL, S_ASSIGN, S_IF, S_WHILE, S_FOR,
    S_FUNC, S_RET, S_BREAK, S_CONT, S_EXPR, S_PRINT
} StmtKind;

typedef enum {
    ASSIGN_SET, ASSIGN_ADD, ASSIGN_SUB, ASSIGN_MUL, ASSIGN_DIV, ASSIGN_MOD
} AssignKind;

typedef struct Stmt Stmt;

typedef struct {
    Stmt **v;
    int n, cap;
    void *arena; /* Root owns pooled nodes; nested vectors leave this NULL. */
} StmtVec;

struct Stmt {
    StmtKind kind;
    int line;
    AssignKind op;      /* independent of lexer tokens */
    int hasInit;
    int arraySize;      /* > 0 for array declaration */
    char *name;
    Expr *e1, *e2;      /* condition / init / end / index / value */
    Stmt *body, *els;
    StmtVec list;       /* block / BF loop body */
    char *str;
    int slen;
    char **params;
    int nparams, paramcap;

    /* resolution results */
    int resolvedOffset;
    int resolvedGlobal;
    int resolvedArraySize;
    int isPredeclared;
    int predeclAssign;
};

void ast_destroy(StmtVec *program);

#endif
