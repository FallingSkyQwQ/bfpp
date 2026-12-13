#ifndef BFPP_PARSER_H
#define BFPP_PARSER_H

#include "lexer.h"
#include "ast.h"

typedef struct {
    Token *toks;
    int ntoks;
    int pos;
    void *arena;
} Parser;

void parse_program(Parser *parser, StmtVec *program);

#endif
