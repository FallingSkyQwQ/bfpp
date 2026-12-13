#ifndef BFPP_LEXER_H
#define BFPP_LEXER_H

#include "common.h"

typedef enum {
    T_EOF = 0, T_IDENT, T_INT, T_STR, T_CHAR,
    T_PLUS, T_MINUS, T_LT, T_GT, T_DOT, T_COMMA,
    T_LBRACK, T_RBRACK, T_LBRACE, T_RBRACE, T_LPAREN, T_RPAREN,
    T_SEMI, T_COLON, T_QUESTION, T_HASH, T_AT, T_BANG, T_TILDE,
    T_AMP, T_CARET, T_PIPE, T_DOLLAR,
    T_ASSIGN, T_PLUSEQ, T_MINUSEQ, T_STAREQ, T_SLASHEQ, T_PERCENTEQ,
    T_EQ, T_NE, T_LE, T_GE, T_ANDAND, T_OROR,
    T_STAR, T_SLASH, T_PERCENT, T_ARROW
} TokType;

typedef struct {
    TokType type;
    int line, col;
    long long ival;
    char *s;
    int slen;
} Token;

typedef struct {
    const char *src;
    size_t pos;
    int line, col;
    Token *toks;
    int n, cap;
} Lexer;

void lex_all(Lexer *lexer);
void lexer_destroy(Lexer *lexer);

#endif
