/*
 * bfpp.c - Brainfuck++ (BF++) compiler and bytecode virtual machine.
 *
 * BF++ extends Brainfuck with symbol-based syntax:
 *   $x / $a[n]            named variables and arrays
 *   ? cond { } : { }      if / else
 *   # cond { }            while
 *   @ $i = a -> b { }     range for
 *   ^;  |;                break / continue
 *   !f($a, $b) { }        function definition
 *   ~ expr;               return
 *   &f(args)              function call
 *   ."text";             print a string
 *   expressions           + - * / %  == != < <= > >=  && || !  ( )
 *
 * Raw Brainfuck commands (+ - < > . , [ ]) keep their original meaning and
 * operate on the classic tape, independently from named variables.
 *
 * Build:  make
 * Usage:  bfpp run|build|exec|disasm <file> [options]
 */

#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#endif

#define BFPP_VERSION "1.0.0"
#define DEFAULT_TAPE 65536
#define MAX_CELLS 65536
#define MAX_VSTACK 8192
#define MAX_CALLSTACK 8192
#define MAX_SOURCE_BYTES (64u * 1024u * 1024u)

static const char *g_file = "<input>";

/* ------------------------------------------------------------------ */
/* utilities                                                          */
/* ------------------------------------------------------------------ */

static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) {
        fputs("bfpp: out of memory\n", stderr);
        exit(1);
    }
    return p;
}

static void *xcalloc(size_t n, size_t sz)
{
    void *p = calloc(n ? n : 1, sz ? sz : 1);
    if (!p) {
        fputs("bfpp: out of memory\n", stderr);
        exit(1);
    }
    return p;
}

static void *xrealloc(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1);
    if (!q) {
        fputs("bfpp: out of memory\n", stderr);
        exit(1);
    }
    return q;
}

static char *xstrndup(const char *s, size_t n)
{
    char *p = xmalloc(n + 1);
    memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

static char *xstrdup(const char *s)
{
    return xstrndup(s, strlen(s));
}

static void compile_error(int line, const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "%s:%d: error: ", g_file, line);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

static void lex_error(int line, int col, const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "%s:%d:%d: error: ", g_file, line, col);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

static void runtime_error(int line, const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "%s:%d: runtime error: ", g_file, line);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(2);
}

/* ------------------------------------------------------------------ */
/* lexer                                                              */
/* ------------------------------------------------------------------ */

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

static Token *lex_push(Lexer *L, TokType t, int line, int col)
{
    if (L->n == L->cap) {
        L->cap = L->cap ? L->cap * 2 : 128;
        L->toks = xrealloc(L->toks, (size_t)L->cap * sizeof(Token));
    }
    Token *tk = &L->toks[L->n++];
    memset(tk, 0, sizeof(*tk));
    tk->type = t;
    tk->line = line;
    tk->col = col;
    return tk;
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Reads a quoted literal starting at L->pos (the opening quote). */
static char *lex_quoted(Lexer *L, char quote, int *outlen)
{
    int start_line = L->line, start_col = L->col;
    size_t cap = 16, len = 0;
    char *buf = xmalloc(cap);

    L->pos++;
    L->col++;
    for (;;) {
        char c = L->src[L->pos];
        if (!c || c == '\n')
            lex_error(start_line, start_col, "unterminated %s literal",
                      quote == '"' ? "string" : "character");
        if (c == quote) {
            L->pos++;
            L->col++;
            break;
        }
        if (c == '\\') {
            int v;
            char e;
            L->pos++;
            L->col++;
            e = L->src[L->pos];
            if (!e)
                lex_error(start_line, start_col, "unterminated escape sequence");
            switch (e) {
            case 'n': v = '\n'; break;
            case 't': v = '\t'; break;
            case 'r': v = '\r'; break;
            case '0': v = 0; break;
            case '\\': v = '\\'; break;
            case '\'': v = '\''; break;
            case '"': v = '"'; break;
            case 'x': {
                int h1 = L->src[L->pos + 1];
                int h2 = h1 ? L->src[L->pos + 2] : 0;
                if (hexval(h1) < 0 || hexval(h2) < 0)
                    lex_error(L->line, L->col, "invalid \\x escape");
                v = hexval(h1) * 16 + hexval(h2);
                L->pos += 2;
                L->col += 2;
                break;
            }
            default:
                lex_error(L->line, L->col, "unknown escape '\\%c'", e);
            }
            L->pos++;
            L->col++;
            if (len + 1 >= cap) {
                cap *= 2;
                buf = xrealloc(buf, cap);
            }
            buf[len++] = (char)v;
        } else {
            if (len + 1 >= cap) {
                cap *= 2;
                buf = xrealloc(buf, cap);
            }
            buf[len++] = c;
            L->pos++;
            L->col++;
        }
    }
    buf[len] = '\0';
    *outlen = (int)len;
    return buf;
}

static void lex_all(Lexer *L)
{
    const char *s = L->src;

    for (;;) {
        int line, col;
        char c;

        /* whitespace and comments */
        for (;;) {
            c = s[L->pos];
            if (c == '\n') {
                L->pos++;
                L->line++;
                L->col = 1;
            } else if (c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f') {
                L->pos++;
                L->col++;
            } else if (c == '/' && s[L->pos + 1] == '/') {
                while (s[L->pos] && s[L->pos] != '\n') {
                    L->pos++;
                    L->col++;
                }
            } else if (c == '/' && s[L->pos + 1] == '*') {
                int sl = L->line, sc = L->col;
                L->pos += 2;
                L->col += 2;
                while (s[L->pos] && !(s[L->pos] == '*' && s[L->pos + 1] == '/')) {
                    if (s[L->pos] == '\n') {
                        L->line++;
                        L->col = 1;
                    } else {
                        L->col++;
                    }
                    L->pos++;
                }
                if (!s[L->pos])
                    lex_error(sl, sc, "unterminated block comment");
                L->pos += 2;
                L->col += 2;
            } else {
                break;
            }
        }

        if (!s[L->pos]) {
            lex_push(L, T_EOF, L->line, L->col);
            return;
        }

        line = L->line;
        col = L->col;
        c = s[L->pos];

        if (isalpha((unsigned char)c) || c == '_') {
            size_t start = L->pos;
            while (isalnum((unsigned char)s[L->pos]) || s[L->pos] == '_') {
                L->pos++;
                L->col++;
            }
            Token *tk = lex_push(L, T_IDENT, line, col);
            tk->s = xstrndup(s + start, L->pos - start);
            tk->slen = (int)(L->pos - start);
            continue;
        }

        if (isdigit((unsigned char)c)) {
            long long v = 0;
            while (isdigit((unsigned char)s[L->pos])) {
                v = v * 10 + (s[L->pos] - '0');
                if (v > 1000000000LL)
                    lex_error(line, col, "integer literal too large");
                L->pos++;
                L->col++;
            }
            Token *tk = lex_push(L, T_INT, line, col);
            tk->ival = v;
            continue;
        }

        if (c == '"') {
            int len = 0;
            char *str = lex_quoted(L, '"', &len);
            Token *tk = lex_push(L, T_STR, line, col);
            tk->s = str;
            tk->slen = len;
            continue;
        }

        if (c == '\'') {
            int len = 0;
            char *str = lex_quoted(L, '\'', &len);
            if (len != 1) {
                free(str);
                lex_error(line, col, "character literal must contain exactly one byte");
            }
            Token *tk = lex_push(L, T_CHAR, line, col);
            tk->ival = (unsigned char)str[0];
            free(str);
            continue;
        }

        /* two-character operators */
        if (c == '-' && s[L->pos + 1] == '>') {
            lex_push(L, T_ARROW, line, col);
            L->pos += 2; L->col += 2; continue;
        }
        if (c == '=' && s[L->pos + 1] == '=') {
            lex_push(L, T_EQ, line, col);
            L->pos += 2; L->col += 2; continue;
        }
        if (c == '!' && s[L->pos + 1] == '=') {
            lex_push(L, T_NE, line, col);
            L->pos += 2; L->col += 2; continue;
        }
        if (c == '<' && s[L->pos + 1] == '=') {
            lex_push(L, T_LE, line, col);
            L->pos += 2; L->col += 2; continue;
        }
        if (c == '>' && s[L->pos + 1] == '=') {
            lex_push(L, T_GE, line, col);
            L->pos += 2; L->col += 2; continue;
        }
        if (c == '&' && s[L->pos + 1] == '&') {
            lex_push(L, T_ANDAND, line, col);
            L->pos += 2; L->col += 2; continue;
        }
        if (c == '|' && s[L->pos + 1] == '|') {
            lex_push(L, T_OROR, line, col);
            L->pos += 2; L->col += 2; continue;
        }
        if (c == '+' && s[L->pos + 1] == '=') {
            lex_push(L, T_PLUSEQ, line, col);
            L->pos += 2; L->col += 2; continue;
        }
        if (c == '-' && s[L->pos + 1] == '=') {
            lex_push(L, T_MINUSEQ, line, col);
            L->pos += 2; L->col += 2; continue;
        }
        if (c == '*' && s[L->pos + 1] == '=') {
            lex_push(L, T_STAREQ, line, col);
            L->pos += 2; L->col += 2; continue;
        }
        if (c == '/' && s[L->pos + 1] == '=') {
            lex_push(L, T_SLASHEQ, line, col);
            L->pos += 2; L->col += 2; continue;
        }
        if (c == '%' && s[L->pos + 1] == '=') {
            lex_push(L, T_PERCENTEQ, line, col);
            L->pos += 2; L->col += 2; continue;
        }

        /* single-character tokens */
        {
            TokType t;
            switch (c) {
            case '+': t = T_PLUS; break;
            case '-': t = T_MINUS; break;
            case '<': t = T_LT; break;
            case '>': t = T_GT; break;
            case '.': t = T_DOT; break;
            case ',': t = T_COMMA; break;
            case '[': t = T_LBRACK; break;
            case ']': t = T_RBRACK; break;
            case '{': t = T_LBRACE; break;
            case '}': t = T_RBRACE; break;
            case '(': t = T_LPAREN; break;
            case ')': t = T_RPAREN; break;
            case ';': t = T_SEMI; break;
            case ':': t = T_COLON; break;
            case '?': t = T_QUESTION; break;
            case '#': t = T_HASH; break;
            case '@': t = T_AT; break;
            case '!': t = T_BANG; break;
            case '~': t = T_TILDE; break;
            case '&': t = T_AMP; break;
            case '^': t = T_CARET; break;
            case '|': t = T_PIPE; break;
            case '$': t = T_DOLLAR; break;
            case '=': t = T_ASSIGN; break;
            case '*': t = T_STAR; break;
            case '/': t = T_SLASH; break;
            case '%': t = T_PERCENT; break;
            default:
                lex_error(line, col, "unexpected character '%c' (0x%02x)",
                          isprint((unsigned char)c) ? c : '?', (unsigned char)c);
            }
            lex_push(L, t, line, col);
            L->pos++;
            L->col++;
        }
    }
}

/* ------------------------------------------------------------------ */
/* AST                                                                */
/* ------------------------------------------------------------------ */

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

typedef struct Stmt Stmt;

typedef struct {
    Stmt **v;
    int n, cap;
} StmtVec;

struct Stmt {
    StmtKind kind;
    int line;
    int op;             /* assignment operator */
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

static void vec_push(StmtVec *v, Stmt *s)
{
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 8;
        v->v = xrealloc(v->v, (size_t)v->cap * sizeof(Stmt *));
    }
    v->v[v->n++] = s;
}

static Stmt *stmt_new(StmtKind k, int line)
{
    Stmt *s = xcalloc(1, sizeof(*s));
    s->kind = k;
    s->line = line;
    s->arraySize = -1;
    return s;
}

static Expr *expr_new(ExprKind k, int line)
{
    Expr *e = xcalloc(1, sizeof(*e));
    e->kind = k;
    e->line = line;
    return e;
}

static void expr_arg_push(Expr *call, Expr *arg)
{
    if (call->nargs == call->argcap) {
        call->argcap = call->argcap ? call->argcap * 2 : 4;
        call->args = xrealloc(call->args, (size_t)call->argcap * sizeof(Expr *));
    }
    call->args[call->nargs++] = arg;
}

static void param_push(Stmt *f, char *name)
{
    if (f->nparams == f->paramcap) {
        f->paramcap = f->paramcap ? f->paramcap * 2 : 4;
        f->params = xrealloc(f->params, (size_t)f->paramcap * sizeof(char *));
    }
    f->params[f->nparams++] = name;
}

/* ------------------------------------------------------------------ */
/* parser                                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    Token *toks;
    int ntoks;
    int pos;
} Parser;

static Token *tok_at(Parser *P, int off)
{
    int i = P->pos + off;
    if (i >= P->ntoks) i = P->ntoks - 1;
    if (i < 0) i = 0;
    return &P->toks[i];
}

static Token *cur(Parser *P) { return tok_at(P, 0); }
static void advance(Parser *P)
{
    if (P->toks[P->pos].type != T_EOF)
        P->pos++;
}

static void parse_error(Parser *P, const char *fmt, ...)
{
    va_list ap;
    Token *t = cur(P);
    fprintf(stderr, "%s:%d:%d: error: ", g_file, t->line, t->col);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

static int check(Parser *P, TokType t) { return cur(P)->type == t; }

static int match(Parser *P, TokType t)
{
    if (check(P, t)) {
        advance(P);
        return 1;
    }
    return 0;
}

static Token *expect(Parser *P, TokType t, const char *what)
{
    Token *r;
    if (!check(P, t))
        parse_error(P, "expected %s", what);
    r = cur(P);
    advance(P);
    return r;
}

static Expr *parse_expr(Parser *P);
static Stmt *parse_stmt(Parser *P, int topLevel);
static Stmt *parse_block(Parser *P);

static Expr *parse_primary(Parser *P)
{
    Token *t = cur(P);

    if (t->type == T_INT || t->type == T_CHAR) {
        Expr *e = expr_new(E_NUM, t->line);
        e->num = t->ival;
        advance(P);
        return e;
    }

    if (t->type == T_DOLLAR) {
        Expr *e;
        advance(P);
        t = expect(P, T_IDENT, "variable name");
        e = expr_new(E_VAR, t->line);
        e->name = xstrdup(t->s);
        if (match(P, T_LBRACK)) {
            e->a = parse_expr(P);
            expect(P, T_RBRACK, "']'");
        }
        return e;
    }

    if (t->type == T_AMP) {
        Expr *e;
        advance(P);
        t = expect(P, T_IDENT, "function name");
        e = expr_new(E_CALL, t->line);
        e->name = xstrdup(t->s);
        expect(P, T_LPAREN, "'('");
        if (!check(P, T_RPAREN)) {
            for (;;) {
                expr_arg_push(e, parse_expr(P));
                if (match(P, T_COMMA))
                    continue;
                break;
            }
        }
        expect(P, T_RPAREN, "')'");
        return e;
    }

    if (t->type == T_LPAREN) {
        Expr *e;
        advance(P);
        e = parse_expr(P);
        expect(P, T_RPAREN, "')'");
        return e;
    }

    parse_error(P, "expected expression");
    return NULL;
}

static Expr *parse_unary(Parser *P)
{
    if (match(P, T_MINUS)) {
        Expr *e = expr_new(E_UNARY, P->toks[P->pos - 1].line);
        e->op = OP_NEG;
        e->a = parse_unary(P);
        return e;
    }
    if (match(P, T_BANG)) {
        Expr *e = expr_new(E_UNARY, P->toks[P->pos - 1].line);
        e->op = OP_NOT;
        e->a = parse_unary(P);
        return e;
    }
    return parse_primary(P);
}

static Expr *parse_mul(Parser *P)
{
    Expr *l = parse_unary(P);
    for (;;) {
        int op;
        Token *t = cur(P);
        if (t->type == T_STAR) op = OP_MUL;
        else if (t->type == T_SLASH) op = OP_DIV;
        else if (t->type == T_PERCENT) op = OP_MOD;
        else break;
        advance(P);
        Expr *e = expr_new(E_BIN, t->line);
        e->op = op;
        e->a = l;
        e->b = parse_unary(P);
        l = e;
    }
    return l;
}

static Expr *parse_add(Parser *P)
{
    Expr *l = parse_mul(P);
    for (;;) {
        int op;
        Token *t = cur(P);
        if (t->type == T_PLUS) op = OP_ADD;
        else if (t->type == T_MINUS) op = OP_SUB;
        else break;
        advance(P);
        Expr *e = expr_new(E_BIN, t->line);
        e->op = op;
        e->a = l;
        e->b = parse_mul(P);
        l = e;
    }
    return l;
}

static Expr *parse_rel(Parser *P)
{
    Expr *l = parse_add(P);
    for (;;) {
        int op;
        Token *t = cur(P);
        if (t->type == T_LT) op = OP_LT;
        else if (t->type == T_LE) op = OP_LE;
        else if (t->type == T_GT) op = OP_GT;
        else if (t->type == T_GE) op = OP_GE;
        else break;
        advance(P);
        Expr *e = expr_new(E_BIN, t->line);
        e->op = op;
        e->a = l;
        e->b = parse_add(P);
        l = e;
    }
    return l;
}

static Expr *parse_eq(Parser *P)
{
    Expr *l = parse_rel(P);
    for (;;) {
        int op;
        Token *t = cur(P);
        if (t->type == T_EQ) op = OP_EQ;
        else if (t->type == T_NE) op = OP_NE;
        else break;
        advance(P);
        Expr *e = expr_new(E_BIN, t->line);
        e->op = op;
        e->a = l;
        e->b = parse_rel(P);
        l = e;
    }
    return l;
}

static Expr *parse_and(Parser *P)
{
    Expr *l = parse_eq(P);
    while (check(P, T_ANDAND)) {
        Token *t = cur(P);
        advance(P);
        Expr *e = expr_new(E_BIN, t->line);
        e->op = OP_LAND;
        e->a = l;
        e->b = parse_eq(P);
        l = e;
    }
    return l;
}

static Expr *parse_expr(Parser *P)
{
    Expr *l = parse_and(P);
    while (check(P, T_OROR)) {
        Token *t = cur(P);
        advance(P);
        Expr *e = expr_new(E_BIN, t->line);
        e->op = OP_LOR;
        e->a = l;
        e->b = parse_and(P);
        l = e;
    }
    return l;
}

static int assign_op(TokType t)
{
    return t == T_ASSIGN || t == T_PLUSEQ || t == T_MINUSEQ ||
           t == T_STAREQ || t == T_SLASHEQ || t == T_PERCENTEQ;
}

static int is_bf_char(TokType t)
{
    return t == T_PLUS || t == T_MINUS || t == T_LT || t == T_GT ||
           t == T_DOT || t == T_COMMA;
}

/* '->' is lexed as one token for for-loops, but inside raw BF it means '-' '>'. */
static int is_bf_start(TokType t)
{
    return is_bf_char(t) || t == T_ARROW;
}

static char bf_char_of(TokType t)
{
    switch (t) {
    case T_PLUS: return '+';
    case T_MINUS: return '-';
    case T_LT: return '<';
    case T_GT: return '>';
    case T_DOT: return '.';
    case T_COMMA: return ',';
    default: return 0;
    }
}

static Stmt *parse_bf_run(Parser *P)
{
    int line = cur(P)->line;
    size_t cap = 32, len = 0;
    char *buf = xmalloc(cap);

    while (is_bf_start(cur(P)->type)) {
        if (len + 2 >= cap) {
            cap *= 2;
            buf = xrealloc(buf, cap);
        }
        if (cur(P)->type == T_ARROW) {
            buf[len++] = '-';
            buf[len++] = '>';
            advance(P);
            continue;
        }
        buf[len++] = bf_char_of(cur(P)->type);
        advance(P);
    }
    buf[len] = '\0';
    Stmt *s = stmt_new(S_BF, line);
    s->str = buf;
    s->slen = (int)len;
    return s;
}

static Stmt *parse_bf_loop(Parser *P)
{
    int line = cur(P)->line;
    Stmt *loop = stmt_new(S_BFLOOP, line);
    expect(P, T_LBRACK, "'['");

    while (!check(P, T_RBRACK)) {
        if (check(P, T_EOF))
            parse_error(P, "unterminated BF loop, expected ']'");
        if (check(P, T_LBRACK)) {
            vec_push(&loop->list, parse_bf_loop(P));
        } else if (is_bf_start(cur(P)->type)) {
            vec_push(&loop->list, parse_bf_run(P));
        } else {
            parse_error(P, "only Brainfuck commands are allowed inside '[' ']'");
        }
    }
    expect(P, T_RBRACK, "']'");
    return loop;
}

static Stmt *parse_block(Parser *P)
{
    int line = cur(P)->line;
    Stmt *b = stmt_new(S_BLOCK, line);
    expect(P, T_LBRACE, "'{'");

    while (!check(P, T_RBRACE)) {
        Stmt *s;
        if (check(P, T_EOF))
            parse_error(P, "unterminated block, expected '}'");
        s = parse_stmt(P, 0);
        if (s)
            vec_push(&b->list, s);
    }
    expect(P, T_RBRACE, "'}'");
    return b;
}

static Stmt *parse_func(Parser *P)
{
    int line = cur(P)->line;
    Stmt *f;
    Token *nt;

    advance(P); /* '!' */
    nt = expect(P, T_IDENT, "function name");
    f = stmt_new(S_FUNC, line);
    f->name = xstrdup(nt->s);

    expect(P, T_LPAREN, "'('");
    if (!check(P, T_RPAREN)) {
        for (;;) {
            Token *pt;
            expect(P, T_DOLLAR, "'$' before parameter name");
            pt = expect(P, T_IDENT, "parameter name");
            param_push(f, xstrdup(pt->s));
            if (match(P, T_COMMA))
                continue;
            break;
        }
    }
    expect(P, T_RPAREN, "')'");
    f->body = parse_block(P);
    return f;
}

static Stmt *parse_dollar_stmt(Parser *P)
{
    int line = cur(P)->line;
    Token *nt;
    Stmt *s;

    advance(P); /* '$' */
    nt = expect(P, T_IDENT, "variable name");

    if (match(P, T_LBRACK)) {
        Expr *idx = parse_expr(P);
        expect(P, T_RBRACK, "']'");
        if (check(P, T_SEMI)) {
            advance(P);
            /* constant folding is done later by eval_const */
            s = stmt_new(S_DECL, line);
            s->name = xstrdup(nt->s);
            s->e1 = idx;
            s->arraySize = -2; /* marker: size expression in e1 */
            return s;
        }
        if (!assign_op(cur(P)->type))
            parse_error(P, "expected assignment after array element");
        s = stmt_new(S_ASSIGN, line);
        s->name = xstrdup(nt->s);
        s->op = cur(P)->type;
        advance(P);
        s->e1 = idx;
        s->e2 = parse_expr(P);
        expect(P, T_SEMI, "';'");
        return s;
    }

    if (check(P, T_ASSIGN)) {
        advance(P);
        s = stmt_new(S_DECL, line);
        s->name = xstrdup(nt->s);
        s->hasInit = 1;
        s->e1 = parse_expr(P);
        expect(P, T_SEMI, "';'");
        return s;
    }

    if (check(P, T_PLUSEQ) || check(P, T_MINUSEQ) || check(P, T_STAREQ) ||
        check(P, T_SLASHEQ) || check(P, T_PERCENTEQ)) {
        s = stmt_new(S_ASSIGN, line);
        s->name = xstrdup(nt->s);
        s->op = cur(P)->type;
        advance(P);
        s->e2 = parse_expr(P);
        expect(P, T_SEMI, "';'");
        return s;
    }

    expect(P, T_SEMI, "';'");
    s = stmt_new(S_DECL, line);
    s->name = xstrdup(nt->s);
    return s;
}

static Stmt *parse_stmt(Parser *P, int topLevel)
{
    int line = cur(P)->line;
    Token *t = cur(P);

    if (t->type == T_SEMI) {
        advance(P);
        return NULL;
    }
    if (t->type == T_LBRACE)
        return parse_block(P);

    if (t->type == T_QUESTION) {
        Stmt *s = stmt_new(S_IF, line);
        advance(P);
        s->e1 = parse_expr(P);
        s->body = parse_block(P);
        if (match(P, T_COLON))
            s->els = parse_block(P);
        return s;
    }

    if (t->type == T_HASH) {
        Stmt *s = stmt_new(S_WHILE, line);
        advance(P);
        s->e1 = parse_expr(P);
        s->body = parse_block(P);
        return s;
    }

    if (t->type == T_AT) {
        Stmt *s = stmt_new(S_FOR, line);
        Token *nt;
        advance(P);
        expect(P, T_DOLLAR, "'$' before loop variable");
        nt = expect(P, T_IDENT, "loop variable name");
        s->name = xstrdup(nt->s);
        expect(P, T_ASSIGN, "'='");
        s->e1 = parse_expr(P);
        expect(P, T_ARROW, "'->'");
        s->e2 = parse_expr(P);
        s->body = parse_block(P);
        return s;
    }

    if (t->type == T_BANG) {
        if (tok_at(P, 1)->type == T_IDENT && tok_at(P, 2)->type == T_LPAREN) {
            if (!topLevel)
                parse_error(P, "function definitions are only allowed at top level");
            return parse_func(P);
        }
        /* otherwise: unary not expression statement */
    }

    if (t->type == T_TILDE) {
        Stmt *s = stmt_new(S_RET, line);
        advance(P);
        if (!check(P, T_SEMI))
            s->e1 = parse_expr(P);
        expect(P, T_SEMI, "';'");
        return s;
    }

    if (t->type == T_CARET) {
        Stmt *s = stmt_new(S_BREAK, line);
        advance(P);
        expect(P, T_SEMI, "';'");
        return s;
    }

    if (t->type == T_PIPE) {
        Stmt *s = stmt_new(S_CONT, line);
        advance(P);
        expect(P, T_SEMI, "';'");
        return s;
    }

    if (t->type == T_DOLLAR)
        return parse_dollar_stmt(P);

    if (t->type == T_DOT && tok_at(P, 1)->type == T_STR) {
        Stmt *s = stmt_new(S_PRINT, line);
        Token *st;
        advance(P);
        st = expect(P, T_STR, "string literal");
        s->str = st->s;
        s->slen = st->slen;
        expect(P, T_SEMI, "';'");
        return s;
    }

    if (t->type == T_LBRACK)
        return parse_bf_loop(P);

    if (is_bf_start(t->type))
        return parse_bf_run(P);

    /* expression statement */
    {
        Stmt *s = stmt_new(S_EXPR, line);
        s->e1 = parse_expr(P);
        expect(P, T_SEMI, "';'");
        return s;
    }
}

static void parse_program(Parser *P, StmtVec *out)
{
    while (!check(P, T_EOF)) {
        Stmt *s = parse_stmt(P, 1);
        if (s)
            vec_push(out, s);
    }
}

/* ------------------------------------------------------------------ */
/* bytecode and code generator                                        */
/* ------------------------------------------------------------------ */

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
    Stmt *def;
} Func;

typedef struct Sym {
    char *name;
    int isArray;
    int arraySize;
    int offset;
    int isGlobal;
    uint32_t hash;
    int next;
} Sym;

typedef struct Scope {
    Sym *items;
    int n, cap;
    int *buckets;
    int nbuckets;
    struct Scope *parent;
    int isFunc;
} Scope;

typedef struct {
    int *v;
    int n, cap;
} IList;

typedef struct LoopCtx {
    IList breaks, conts;
    struct LoopCtx *prev;
} LoopCtx;

typedef struct {
    Insn *code;
    int ncode, codecap;
    Func *funcs;
    int nfuncs, funccap;
    int globalSize;
    int globalSlots;
    int localSlots;
    int inFunc;
    int opt;
    Scope *globals;
    Scope *scope;
    LoopCtx *loop;
} CG;

static CG *cg_new(int opt)
{
    CG *cg = xcalloc(1, sizeof(*cg));
    cg->opt = opt;
    cg->globals = xcalloc(1, sizeof(Scope));
    cg->globals->isFunc = 0;
    cg->scope = cg->globals;
    return cg;
}

static int cg_emit(CG *cg, int op, int a, int b, int line)
{
    if (cg->ncode == cg->codecap) {
        cg->codecap = cg->codecap ? cg->codecap * 2 : 256;
        cg->code = xrealloc(cg->code, (size_t)cg->codecap * sizeof(Insn));
    }
    Insn *in = &cg->code[cg->ncode];
    in->op = (uint8_t)op;
    in->a = a;
    in->b = b;
    in->line = line;
    return cg->ncode++;
}

static void ilist_add(IList *l, int v)
{
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 8;
        l->v = xrealloc(l->v, (size_t)l->cap * sizeof(int));
    }
    l->v[l->n++] = v;
}

static Scope *scope_new(Scope *parent, int isFunc)
{
    Scope *s = xcalloc(1, sizeof(*s));
    s->parent = parent;
    s->isFunc = isFunc;
    return s;
}

static void scope_free(Scope *s)
{
    int i;
    for (i = 0; i < s->n; i++) free(s->items[i].name);
    free(s->items);
    free(s->buckets);
    free(s);
}

static uint32_t name_hash(const char *name)
{
    uint32_t h = 2166136261u;
    while (*name) {
        h ^= (unsigned char)*name++;
        h *= 16777619u;
    }
    return h;
}

static void scope_rehash(Scope *s, int nbuckets)
{
    int i;
    free(s->buckets);
    s->buckets = xmalloc((size_t)nbuckets * sizeof(int));
    s->nbuckets = nbuckets;
    for (i = 0; i < nbuckets; i++)
        s->buckets[i] = -1;
    for (i = 0; i < s->n; i++) {
        int bucket = (int)(s->items[i].hash & (uint32_t)(nbuckets - 1));
        s->items[i].next = s->buckets[bucket];
        s->buckets[bucket] = i;
    }
}

static Sym *scope_find_here(Scope *s, const char *name)
{
    uint32_t hash = name_hash(name);
    int i;
    if (!s->nbuckets)
        return NULL;
    for (i = s->buckets[hash & (uint32_t)(s->nbuckets - 1)];
         i >= 0; i = s->items[i].next)
        if (s->items[i].hash == hash && strcmp(s->items[i].name, name) == 0)
            return &s->items[i];
    return NULL;
}

static Sym *scope_find(Scope *s, const char *name)
{
    for (; s; s = s->parent) {
        Sym *x = scope_find_here(s, name);
        if (x)
            return x;
    }
    return NULL;
}

static Sym *scope_add(Scope *s, const char *name, int isArray, int arraySize,
                      int offset, int isGlobal)
{
    if (s->n == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 8;
        s->items = xrealloc(s->items, (size_t)s->cap * sizeof(Sym));
    }
    if (!s->nbuckets || s->n >= s->nbuckets * 3 / 4)
        scope_rehash(s, s->nbuckets ? s->nbuckets * 2 : 16);
    Sym *x = &s->items[s->n];
    x->hash = name_hash(name);
    {
        int bucket = (int)(x->hash & (uint32_t)(s->nbuckets - 1));
        x->next = s->buckets[bucket];
        s->buckets[bucket] = s->n++;
    }
    x->name = xstrdup(name);
    x->isArray = isArray;
    x->arraySize = arraySize;
    x->offset = offset;
    x->isGlobal = isGlobal;
    return x;
}

static int cg_alloc(CG *cg, int size, int line)
{
    int off;
    if (cg->inFunc) {
        off = cg->localSlots;
        cg->localSlots += size;
        if (cg->localSlots > MAX_CELLS)
            compile_error(line, "function local storage exceeds %d cells", MAX_CELLS);
    } else {
        off = cg->globalSlots;
        cg->globalSlots += size;
        if (cg->globalSlots > MAX_CELLS)
            compile_error(line, "global storage exceeds %d cells", MAX_CELLS);
    }
    return off;
}

static Sym *cg_declare(CG *cg, const char *name, int isArray, int arraySize, int line)
{
    Sym *existing = scope_find_here(cg->scope, name);
    int off;
    if (existing)
        compile_error(line, "'%s' is already declared in this scope", name);
    off = cg_alloc(cg, isArray ? arraySize : 1, line);
    return scope_add(cg->scope, name, isArray, isArray ? arraySize : 1, off,
                     !cg->inFunc);
}

static int func_index(CG *cg, const char *name)
{
    int i;
    for (i = 0; i < cg->nfuncs; i++)
        if (strcmp(cg->funcs[i].name, name) == 0)
            return i;
    return -1;
}

static int builtin_id(const char *name)
{
    if (!strcmp(name, "putint")) return 0;
    if (!strcmp(name, "readint")) return 1;
    if (!strcmp(name, "putchar")) return 2;
    if (!strcmp(name, "getchar")) return 3;
    return -1;
}

static int builtin_arity(int id)
{
    return (id == 0 || id == 2) ? 1 : 0;
}

/* constant folding; returns 1 if the expression is fully constant.
 * wrap=1 applies uint8 semantics (used for runtime expressions);
 * wrap=0 keeps plain integers (used for array sizes). */
static int eval_const_ex(Expr *e, long long *out, int wrap)
{
    long long a, b;
    switch (e->kind) {
    case E_NUM:
        *out = wrap ? (e->num & 255) : e->num;
        return 1;
    case E_VAR:
    case E_CALL:
        return 0;
    case E_UNARY:
        if (!eval_const_ex(e->a, &a, wrap))
            return 0;
        if (e->op == OP_NEG) {
            if (!wrap && a == LLONG_MIN) return 0;
            *out = wrap ? ((-a) & 255) : -a;
        } else {
            *out = !a;
        }
        return 1;
    case E_BIN:
        if (!eval_const_ex(e->a, &a, wrap) || !eval_const_ex(e->b, &b, wrap))
            return 0;
        switch (e->op) {
        case OP_ADD:
            if (!wrap && ((b > 0 && a > LLONG_MAX - b) ||
                          (b < 0 && a < LLONG_MIN - b))) return 0;
            *out = a + b; break;
        case OP_SUB:
            if (!wrap && ((b < 0 && a > LLONG_MAX + b) ||
                          (b > 0 && a < LLONG_MIN + b))) return 0;
            *out = a - b; break;
        case OP_MUL:
            if (!wrap && ((a > 0 && b > 0 && a > LLONG_MAX / b) ||
                          (a > 0 && b < 0 && b < LLONG_MIN / a) ||
                          (a < 0 && b > 0 && a < LLONG_MIN / b) ||
                          (a < 0 && b < 0 && a < LLONG_MAX / b))) return 0;
            *out = a * b; break;
        case OP_DIV:
            if (b == 0 || (a == LLONG_MIN && b == -1)) return 0;
            *out = a / b; break;
        case OP_MOD:
            if (b == 0 || (a == LLONG_MIN && b == -1)) return 0;
            *out = a % b; break;
        case OP_EQ: *out = (a == b); break;
        case OP_NE: *out = (a != b); break;
        case OP_LT: *out = (a < b); break;
        case OP_LE: *out = (a <= b); break;
        case OP_GT: *out = (a > b); break;
        case OP_GE: *out = (a >= b); break;
        case OP_LAND: *out = (a && b); break;
        case OP_LOR: *out = (a || b); break;
        default: return 0;
        }
        if (wrap)
            *out &= 255;
        return 1;
    }
    return 0;
}

static int eval_const(Expr *e, long long *out)
{
    return eval_const_ex(e, out, 1);
}

static int eval_const_size(Expr *e, long long *out)
{
    return eval_const_ex(e, out, 0);
}

static void emit_load_sym(CG *cg, Sym *sym, int line)
{
    cg_emit(cg, sym->isGlobal ? OP_LOADG : OP_LOADL, sym->offset, 0, line);
}

static void emit_store_sym(CG *cg, Sym *sym, int line)
{
    cg_emit(cg, sym->isGlobal ? OP_STOREG : OP_STOREL, sym->offset, 0, line);
}

static void emit_load_idx(CG *cg, Sym *sym, int line)
{
    cg_emit(cg, sym->isGlobal ? OP_LOADGIDX : OP_LOADLIDX, sym->offset,
            sym->arraySize, line);
}

static void emit_store_idx(CG *cg, Sym *sym, int line)
{
    cg_emit(cg, sym->isGlobal ? OP_STOREGIDX : OP_STORELIDX, sym->offset,
            sym->arraySize, line);
}

static int vop_for_assign(int tok)
{
    switch (tok) {
    case T_PLUSEQ: return OP_VADD;
    case T_MINUSEQ: return OP_VSUB;
    case T_STAREQ: return OP_VMUL;
    case T_SLASHEQ: return OP_VDIV;
    case T_PERCENTEQ: return OP_VMOD;
    default: return -1;
    }
}

static void compile_expr(CG *cg, Expr *e);

static void compile_call(CG *cg, Expr *e)
{
    int fi = func_index(cg, e->name);
    int i;
    if (fi >= 0) {
        if (e->nargs != cg->funcs[fi].argc)
            compile_error(e->line, "function '%s' expects %d argument(s), got %d",
                          e->name, cg->funcs[fi].argc, e->nargs);
        for (i = 0; i < e->nargs; i++)
            compile_expr(cg, e->args[i]);
        cg_emit(cg, OP_CALL, fi, 0, e->line);
        return;
    }
    {
        int bi = builtin_id(e->name);
        if (bi < 0)
            compile_error(e->line, "unknown function '%s'", e->name);
        if (e->nargs != builtin_arity(bi))
            compile_error(e->line, "builtin '%s' expects %d argument(s), got %d",
                          e->name, builtin_arity(bi), e->nargs);
        for (i = 0; i < e->nargs; i++)
            compile_expr(cg, e->args[i]);
        cg_emit(cg, OP_CALLBI, bi, 0, e->line);
    }
}

static void compile_expr(CG *cg, Expr *e)
{
    long long cv;

    if (eval_const(e, &cv)) {
        cg_emit(cg, OP_PUSH, (int)(cv & 255), 0, e->line);
        return;
    }

    switch (e->kind) {
    case E_NUM:
        cg_emit(cg, OP_PUSH, (int)(e->num & 255), 0, e->line);
        break;

    case E_VAR: {
        Sym *sym = scope_find(cg->scope, e->name);
        if (!sym)
            compile_error(e->line, "unknown variable '%s'", e->name);
        if (e->a) {
            if (!sym->isArray)
                compile_error(e->line, "'%s' is not an array", e->name);
            compile_expr(cg, e->a);
            emit_load_idx(cg, sym, e->line);
        } else {
            if (sym->isArray)
                compile_error(e->line, "array '%s' used as a scalar", e->name);
            emit_load_sym(cg, sym, e->line);
        }
        break;
    }

    case E_CALL:
        compile_call(cg, e);
        break;

    case E_UNARY:
        compile_expr(cg, e->a);
        cg_emit(cg, e->op == OP_NEG ? OP_VNEG : OP_VNOT, 0, 0, e->line);
        break;

    case E_BIN:
        if (e->op == OP_LAND) {
            int j1, j2, j3;
            compile_expr(cg, e->a);
            j1 = cg_emit(cg, OP_JZ, 0, 0, e->line);
            compile_expr(cg, e->b);
            j2 = cg_emit(cg, OP_JZ, 0, 0, e->line);
            cg_emit(cg, OP_PUSH, 1, 0, e->line);
            j3 = cg_emit(cg, OP_JMP, 0, 0, e->line);
            cg->code[j1].a = cg->ncode;
            cg->code[j2].a = cg->ncode;
            cg_emit(cg, OP_PUSH, 0, 0, e->line);
            cg->code[j3].a = cg->ncode;
        } else if (e->op == OP_LOR) {
            int j1, j2, j3;
            compile_expr(cg, e->a);
            j1 = cg_emit(cg, OP_JNZ, 0, 0, e->line);
            compile_expr(cg, e->b);
            j2 = cg_emit(cg, OP_JNZ, 0, 0, e->line);
            cg_emit(cg, OP_PUSH, 0, 0, e->line);
            j3 = cg_emit(cg, OP_JMP, 0, 0, e->line);
            cg->code[j1].a = cg->ncode;
            cg->code[j2].a = cg->ncode;
            cg_emit(cg, OP_PUSH, 1, 0, e->line);
            cg->code[j3].a = cg->ncode;
        } else {
            int op;
            compile_expr(cg, e->a);
            compile_expr(cg, e->b);
            switch (e->op) {
            case OP_ADD: op = OP_VADD; break;
            case OP_SUB: op = OP_VSUB; break;
            case OP_MUL: op = OP_VMUL; break;
            case OP_DIV: op = OP_VDIV; break;
            case OP_MOD: op = OP_VMOD; break;
            case OP_EQ: op = OP_CEQ; break;
            case OP_NE: op = OP_CNE; break;
            case OP_LT: op = OP_CLT; break;
            case OP_LE: op = OP_CLE; break;
            case OP_GT: op = OP_CGT; break;
            case OP_GE: op = OP_CGE; break;
            default: op = OP_VADD; break;
            }
            cg_emit(cg, op, 0, 0, e->line);
        }
        break;
    }
}

static void compile_bf_string(CG *cg, const char *s, int line)
{
    int i = 0;
    while (s[i]) {
        if (s[i] == '+' || s[i] == '-') {
            int d = 0;
            while (s[i] == '+' || s[i] == '-') {
                d += (s[i] == '+') ? 1 : -1;
                i++;
            }
            d &= 255;
            if (d || !cg->opt)
                cg_emit(cg, OP_TADD, d, 0, line);
        } else if (s[i] == '>' || s[i] == '<') {
            int d = 0;
            char dir = s[i];
            /* Only combine monotonic runs: >< must still check the edge. */
            while (s[i] == dir) {
                d += (dir == '>') ? 1 : -1;
                i++;
            }
            cg_emit(cg, OP_TSHIFT, d, 0, line);
        } else if (s[i] == '.') {
            cg_emit(cg, OP_OUT, 0, 0, line);
            i++;
        } else if (s[i] == ',') {
            cg_emit(cg, OP_IN, 0, 0, line);
            i++;
        } else {
            i++;
        }
    }
}

static int bf_fac_add(int *offs, int *facs, int *cnt, int off, int delta)
{
    int i;
    for (i = 0; i < *cnt; i++) {
        if (offs[i] == off) {
            facs[i] += delta;
            return 1;
        }
    }
    if (*cnt >= 128)
        return 0;
    offs[*cnt] = off;
    facs[*cnt] = delta;
    (*cnt)++;
    return 1;
}

static void bf_analyze_stmt(Stmt *st, int *pos, int *lo, int *hi,
                            int *offs, int *facs, int *cnt, int *ok)
{
    int i;
    if (!*ok)
        return;
    if (st->kind == S_BFLOOP) {
        *ok = 0;
        return;
    }
    if (st->kind != S_BF) {
        *ok = 0;
        return;
    }
    for (i = 0; i < st->slen && *ok; i++) {
        switch (st->str[i]) {
        case '+': *ok = bf_fac_add(offs, facs, cnt, *pos, 1); break;
        case '-': *ok = bf_fac_add(offs, facs, cnt, *pos, -1); break;
        case '>': (*pos)++; if (*pos > *hi) *hi = *pos; break;
        case '<': (*pos)--; if (*pos < *lo) *lo = *pos; break;
        default: *ok = 0; break;
        }
    }
}

static void compile_bf_list(CG *cg, StmtVec *list);

static void compile_bf_loop(CG *cg, Stmt *s)
{
    int offs[128], facs[128], cnt = 0, pos = 0, ok = 1;
    int i, f0 = 0, lo = 0, hi = 0;

    if (cg->opt) {
        for (i = 0; i < s->list.n; i++)
            bf_analyze_stmt(s->list.v[i], &pos, &lo, &hi, offs, facs, &cnt, &ok);
        if (ok && pos == 0) {
            for (i = 0; i < cnt; i++)
                if (offs[i] == 0)
                    f0 = facs[i];
            if (f0 & 1) {
                int inverse, jz = -1;
                /* An odd increment is invertible modulo 256. The number of
                 * iterations is -cell * inverse, including [+] transfers. */
                for (inverse = 1; inverse < 256; inverse += 2)
                    if (((f0 & 255) * inverse & 255) == 1)
                        break;
                if (lo || hi) {
                    jz = cg_emit(cg, OP_TJZ, 0, 0, s->line);
                    /* Preserve bounds checks for every visited cell, even
                     * cells whose net coefficient cancels to zero. */
                    if (lo) cg_emit(cg, OP_TSHIFT, lo, 0, s->line);
                    cg_emit(cg, OP_TSHIFT, hi - lo, 0, s->line);
                    if (hi) cg_emit(cg, OP_TSHIFT, -hi, 0, s->line);
                }
                for (i = 0; i < cnt; i++) {
                    int factor = (-inverse * (facs[i] & 255)) & 255;
                    if (offs[i] != 0 && factor)
                        cg_emit(cg, OP_TMULADD, offs[i], factor, s->line);
                }
                cg_emit(cg, OP_TSET, 0, 0, s->line);
                if (jz >= 0) cg->code[jz].a = cg->ncode;
                return;
            }
        }
    }

    {
        int start = cg->ncode;
        int jz = cg_emit(cg, OP_TJZ, 0, 0, s->line);
        compile_bf_list(cg, &s->list);
        cg_emit(cg, OP_JMP, start, 0, s->line);
        cg->code[jz].a = cg->ncode;
    }
}

static void compile_bf_list(CG *cg, StmtVec *list)
{
    int i;
    for (i = 0; i < list->n; i++) {
        Stmt *s = list->v[i];
        if (s->kind == S_BF)
            compile_bf_string(cg, s->str, s->line);
        else if (s->kind == S_BFLOOP)
            compile_bf_loop(cg, s);
    }
}

static void compile_stmt(CG *cg, Stmt *s);

static void compile_block(CG *cg, Stmt *block)
{
    Scope *outer = cg->scope;
    cg->scope = scope_new(outer, 0);
    {
        int i;
        for (i = 0; i < block->list.n; i++)
            compile_stmt(cg, block->list.v[i]);
    }
    scope_free(cg->scope);
    cg->scope = outer;
}

static void compile_decl(CG *cg, Stmt *s)
{
    int isArr = s->arraySize > 0;
    int size = isArr ? s->arraySize : 1;

    if (s->arraySize == -2) {
        /* array size expression, folded at compile time */
        long long v;
        if (!eval_const_size(s->e1, &v))
            compile_error(s->line, "array size must be a constant expression");
        if (v < 1 || v > MAX_CELLS)
            compile_error(s->line, "array size %lld out of range", v);
        isArr = 1;
        size = (int)v;
    }

    if (s->isPredeclared) {
        if (s->predeclAssign) {
            if (isArr)
                compile_error(s->line, "array '%s' cannot be reassigned", s->name);
            compile_expr(cg, s->e1);
            cg_emit(cg, OP_STOREG, s->resolvedOffset, 0, s->line);
            return;
        }
        if (isArr && s->hasInit)
            compile_error(s->line, "arrays cannot have an initializer");
        if (s->hasInit) {
            compile_expr(cg, s->e1);
            cg_emit(cg, OP_STOREG, s->resolvedOffset, 0, s->line);
        }
        return;
    }

    if (s->hasInit) {
        Sym *found;
        if (isArr)
            compile_error(s->line, "arrays cannot have an initializer");
        found = scope_find(cg->scope, s->name);
        if (found) {
            if (found->isArray)
                compile_error(s->line, "cannot assign a scalar to array '%s'",
                              s->name);
            compile_expr(cg, s->e1);
            emit_store_sym(cg, found, s->line);
            return;
        }
    }

    {
        Sym *sym = cg_declare(cg, s->name, isArr, size, s->line);
        if (s->hasInit) {
            compile_expr(cg, s->e1);
            emit_store_sym(cg, sym, s->line);
        }
    }
}

static void compile_assign(CG *cg, Stmt *s)
{
    Sym *sym = scope_find(cg->scope, s->name);

    if (!sym) {
        if (!s->e1 && s->op == T_ASSIGN) {
            Sym *n = cg_declare(cg, s->name, 0, 1, s->line);
            compile_expr(cg, s->e2);
            emit_store_sym(cg, n, s->line);
            return;
        }
        compile_error(s->line, "unknown variable '%s'", s->name);
    }

    if (s->e1) {
        if (!sym->isArray)
            compile_error(s->line, "'%s' is not an array", s->name);
        compile_expr(cg, s->e1);
        if (s->op != T_ASSIGN) {
            cg_emit(cg, OP_DUP, 0, 0, s->line);
            emit_load_idx(cg, sym, s->line);
        }
        compile_expr(cg, s->e2);
        if (s->op != T_ASSIGN)
            cg_emit(cg, vop_for_assign(s->op), 0, 0, s->line);
        emit_store_idx(cg, sym, s->line);
    } else {
        if (sym->isArray)
            compile_error(s->line, "array '%s' requires an index", s->name);
        if (s->op == T_ASSIGN) {
            compile_expr(cg, s->e2);
        } else {
            emit_load_sym(cg, sym, s->line);
            compile_expr(cg, s->e2);
            cg_emit(cg, vop_for_assign(s->op), 0, 0, s->line);
        }
        emit_store_sym(cg, sym, s->line);
    }
}

static void compile_stmt(CG *cg, Stmt *s)
{
    switch (s->kind) {
    case S_BF:
        compile_bf_string(cg, s->str, s->line);
        break;

    case S_BFLOOP:
        compile_bf_loop(cg, s);
        break;

    case S_BLOCK:
        compile_block(cg, s);
        break;

    case S_DECL:
        compile_decl(cg, s);
        break;

    case S_ASSIGN:
        compile_assign(cg, s);
        break;

    case S_IF: {
        int jz, jend = -1;
        compile_expr(cg, s->e1);
        jz = cg_emit(cg, OP_JZ, 0, 0, s->line);
        compile_stmt(cg, s->body);
        if (s->els) {
            jend = cg_emit(cg, OP_JMP, 0, 0, s->line);
            cg->code[jz].a = cg->ncode;
            compile_stmt(cg, s->els);
            cg->code[jend].a = cg->ncode;
        } else {
            cg->code[jz].a = cg->ncode;
        }
        break;
    }

    case S_WHILE: {
        int start = cg->ncode;
        int jz;
        LoopCtx ctx;
        memset(&ctx, 0, sizeof(ctx));
        compile_expr(cg, s->e1);
        jz = cg_emit(cg, OP_JZ, 0, 0, s->line);
        ctx.prev = cg->loop;
        cg->loop = &ctx;
        compile_stmt(cg, s->body);
        cg->loop = ctx.prev;
        cg_emit(cg, OP_JMP, start, 0, s->line);
        cg->code[jz].a = cg->ncode;
        {
            int i;
            for (i = 0; i < ctx.breaks.n; i++)
                cg->code[ctx.breaks.v[i]].a = cg->ncode;
            for (i = 0; i < ctx.conts.n; i++)
                cg->code[ctx.conts.v[i]].a = start;
        }
        free(ctx.breaks.v);
        free(ctx.conts.v);
        break;
    }

    case S_FOR: {
        Scope *outer = cg->scope;
        Sym *sym;
        int off, isGlobal;
        int start, jz;
        LoopCtx ctx;

        cg->scope = scope_new(outer, 0);
        sym = cg_declare(cg, s->name, 0, 1, s->line);
        off = sym->offset;
        isGlobal = sym->isGlobal;

        compile_expr(cg, s->e1);
        cg_emit(cg, isGlobal ? OP_STOREG : OP_STOREL, off, 0, s->line);

        start = cg->ncode;
        cg_emit(cg, isGlobal ? OP_LOADG : OP_LOADL, off, 0, s->line);
        compile_expr(cg, s->e2);
        cg_emit(cg, OP_CLT, 0, 0, s->line);
        jz = cg_emit(cg, OP_JZ, 0, 0, s->line);

        memset(&ctx, 0, sizeof(ctx));
        ctx.prev = cg->loop;
        cg->loop = &ctx;
        compile_stmt(cg, s->body);
        cg->loop = ctx.prev;

        {
            int i;
            for (i = 0; i < ctx.conts.n; i++)
                cg->code[ctx.conts.v[i]].a = cg->ncode;
        }
        cg_emit(cg, isGlobal ? OP_LOADG : OP_LOADL, off, 0, s->line);
        cg_emit(cg, OP_PUSH, 1, 0, s->line);
        cg_emit(cg, OP_VADD, 0, 0, s->line);
        cg_emit(cg, isGlobal ? OP_STOREG : OP_STOREL, off, 0, s->line);
        cg_emit(cg, OP_JMP, start, 0, s->line);

        cg->code[jz].a = cg->ncode;
        {
            int i;
            for (i = 0; i < ctx.breaks.n; i++)
                cg->code[ctx.breaks.v[i]].a = cg->ncode;
        }
        free(ctx.breaks.v);
        free(ctx.conts.v);
        scope_free(cg->scope);
        cg->scope = outer;
        break;
    }

    case S_FUNC:
        /* compiled separately */
        break;

    case S_RET:
        if (!cg->inFunc)
            compile_error(s->line, "return outside of a function");
        if (s->e1)
            compile_expr(cg, s->e1);
        else
            cg_emit(cg, OP_PUSH, 0, 0, s->line);
        cg_emit(cg, OP_RET, 0, 0, s->line);
        break;

    case S_BREAK:
        if (!cg->loop)
            compile_error(s->line, "break outside of a loop");
        ilist_add(&cg->loop->breaks, cg_emit(cg, OP_JMP, 0, 0, s->line));
        break;

    case S_CONT:
        if (!cg->loop)
            compile_error(s->line, "continue outside of a loop");
        ilist_add(&cg->loop->conts, cg_emit(cg, OP_JMP, 0, 0, s->line));
        break;

    case S_EXPR:
        compile_expr(cg, s->e1);
        cg_emit(cg, OP_POP, 0, 0, s->line);
        break;

    case S_PRINT: {
        int i;
        for (i = 0; i < s->slen; i++)
            cg_emit(cg, OP_PRINTC, (unsigned char)s->str[i], 0, s->line);
        break;
    }
    }
}

static void collect_funcs(CG *cg, StmtVec *prog)
{
    int i;
    for (i = 0; i < prog->n; i++) {
        Stmt *s = prog->v[i];
        if (s->kind != S_FUNC)
            continue;
        if (func_index(cg, s->name) >= 0)
            compile_error(s->line, "function '%s' already defined", s->name);
        if (cg->nfuncs == cg->funccap) {
            cg->funccap = cg->funccap ? cg->funccap * 2 : 8;
            cg->funcs = xrealloc(cg->funcs, (size_t)cg->funccap * sizeof(Func));
        }
        {
            Func *f = &cg->funcs[cg->nfuncs++];
            memset(f, 0, sizeof(*f));
            f->name = s->name;
            f->argc = s->nparams;
            f->entry = -1;
            f->def = s;
        }
    }
}

static void predeclare_globals(CG *cg, StmtVec *prog)
{
    int i;
    cg->scope = cg->globals;
    cg->inFunc = 0;

    for (i = 0; i < prog->n; i++) {
        Stmt *s = prog->v[i];
        int isArr, size;
        Sym *existing;
        if (s->kind != S_DECL)
            continue;

        isArr = s->arraySize > 0 || s->arraySize == -2;
        size = 1;
        if (s->arraySize == -2) {
            long long v;
            if (!eval_const_size(s->e1, &v))
                compile_error(s->line, "array size must be a constant expression");
            if (v < 1 || v > MAX_CELLS)
                compile_error(s->line, "array size %lld out of range", v);
            size = (int)v;
        } else if (s->arraySize > 0) {
            size = s->arraySize;
        }

        existing = scope_find_here(cg->globals, s->name);
        if (existing) {
            if (!s->hasInit)
                compile_error(s->line, "'%s' is already declared", s->name);
            if (isArr)
                compile_error(s->line, "array '%s' cannot be redeclared", s->name);
            if (existing->isArray)
                compile_error(s->line, "cannot assign a scalar to array '%s'",
                              s->name);
            s->isPredeclared = 1;
            s->predeclAssign = 1;
            s->resolvedOffset = existing->offset;
            s->resolvedGlobal = 1;
            s->resolvedArraySize = 1;
            continue;
        }

        {
            int off = cg_alloc(cg, isArr ? size : 1, s->line);
            scope_add(cg->globals, s->name, isArr, isArr ? size : 1, off, 1);
            s->isPredeclared = 1;
            s->resolvedOffset = off;
            s->resolvedGlobal = 1;
            s->resolvedArraySize = isArr ? size : 1;
        }
    }
}

static void compile_func(CG *cg, int idx)
{
    Func *f = &cg->funcs[idx];
    Stmt *def = f->def;
    Scope *fs;
    int i;

    if (def->nparams > MAX_CELLS)
        compile_error(def->line, "function parameters exceed %d cells", MAX_CELLS);
    f->entry = cg->ncode;
    fs = scope_new(cg->globals, 1);
    cg->scope = fs;
    cg->inFunc = 1;
    cg->localSlots = 0;
    cg->loop = NULL;

    for (i = 0; i < def->nparams; i++) {
        char *pname = def->params[i];
        int off;
        if (scope_find_here(fs, pname))
            compile_error(def->line, "duplicate parameter name '%s'", pname);
        off = cg->localSlots++;
        scope_add(fs, pname, 0, 1, off, 0);
    }

    compile_stmt(cg, def->body);
    cg_emit(cg, OP_PUSH, 0, 0, def->line);
    cg_emit(cg, OP_RET, 0, 0, def->line);

    f->frameSize = cg->localSlots;
    scope_free(fs);
    cg->scope = cg->globals;
    cg->inFunc = 0;
    cg->localSlots = 0;
    cg->loop = NULL;
}

static CG *compile_program(StmtVec *prog, int opt)
{
    CG *cg = cg_new(opt);
    int i;

    collect_funcs(cg, prog);
    predeclare_globals(cg, prog);

    cg->scope = cg->globals;
    cg->inFunc = 0;
    cg->localSlots = 0;
    cg->loop = NULL;

    for (i = 0; i < prog->n; i++)
        compile_stmt(cg, prog->v[i]);
    cg_emit(cg, OP_HALT, 0, 0, 0);
    cg->globalSize = cg->globalSlots;

    for (i = 0; i < cg->nfuncs; i++)
        compile_func(cg, i);

    scope_free(cg->globals);
    cg->globals = cg->scope = NULL;
    return cg;
}

/* ------------------------------------------------------------------ */
/* virtual machine                                                    */
/* ------------------------------------------------------------------ */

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
} VM;

static int vm_pop(VM *vm, int line)
{
    if (vm->sp <= 0)
        runtime_error(line, "value stack underflow");
    return vm->vstk[--vm->sp];
}

static void vm_push(VM *vm, int v, int line)
{
    if (vm->sp >= MAX_VSTACK)
        runtime_error(line, "value stack overflow");
    vm->vstk[vm->sp++] = v & 255;
}

static int read_int_builtin(void)
{
    int c, v = 0, sign = 1, any = 0;
    do {
        c = getchar();
    } while (c != EOF && isspace((unsigned char)c));
    if (c == '-') {
        sign = -1;
        c = getchar();
    } else if (c == '+') {
        c = getchar();
    }
    while (c != EOF && isdigit((unsigned char)c)) {
        v = (v * 10 + (c - '0')) & 255;
        any = 1;
        c = getchar();
    }
    if (c != EOF) ungetc(c, stdin);
    if (!any)
        return 0;
    return (uint8_t)(v * sign);
}

static const char *op_name(int op)
{
    switch (op) {
    case OP_HALT: return "HALT";
    case OP_TADD: return "TADD";
    case OP_TSHIFT: return "TSHIFT";
    case OP_TSET: return "TSET";
    case OP_TMULADD: return "TMULADD";
    case OP_OUT: return "OUT";
    case OP_IN: return "IN";
    case OP_PUSH: return "PUSH";
    case OP_DUP: return "DUP";
    case OP_POP: return "POP";
    case OP_LOADG: return "LOADG";
    case OP_STOREG: return "STOREG";
    case OP_LOADGIDX: return "LOADGIDX";
    case OP_STOREGIDX: return "STOREGIDX";
    case OP_LOADL: return "LOADL";
    case OP_STOREL: return "STOREL";
    case OP_LOADLIDX: return "LOADLIDX";
    case OP_STORELIDX: return "STORELIDX";
    case OP_VADD: return "VADD";
    case OP_VSUB: return "VSUB";
    case OP_VMUL: return "VMUL";
    case OP_VDIV: return "VDIV";
    case OP_VMOD: return "VMOD";
    case OP_VNEG: return "VNEG";
    case OP_VNOT: return "VNOT";
    case OP_CEQ: return "EQ";
    case OP_CNE: return "NE";
    case OP_CLT: return "LT";
    case OP_CLE: return "LE";
    case OP_CGT: return "GT";
    case OP_CGE: return "GE";
    case OP_JMP: return "JMP";
    case OP_JZ: return "JZ";
    case OP_JNZ: return "JNZ";
    case OP_TJZ: return "TJZ";
    case OP_CALL: return "CALL";
    case OP_CALLBI: return "CALLBI";
    case OP_RET: return "RET";
    case OP_PRINTC: return "PRINTC";
    default: return "???";
    }
}

/* Execution-only superinstructions. Disk bytecode and jump indices stay v1.
 * Only the first instruction is replaced; jumps into a sequence's interior
 * therefore retain their original behavior. Tracing and limits use plain code. */
enum {
    VM_GADDI = OP__COUNT, VM_LADDI, VM_GLOADADD, VM_LLOADADD
};

static Insn *vm_prepare(CG *cg)
{
    Insn *code = cg->code;
    int i;
    for (i = 0; i + 2 < cg->ncode; i++) {
        Insn *a = &cg->code[i], *b = a + 1, *c = a + 2;
        int op, delta;
        if ((a->op != OP_LOADG && a->op != OP_LOADL) ||
            b->op != OP_PUSH || (c->op != OP_VADD && c->op != OP_VSUB))
            continue;
        delta = b->a & 255;
        if (c->op == OP_VSUB) delta = -delta;
        op = a->op == OP_LOADG ? VM_GLOADADD : VM_LLOADADD;
        if (i + 3 < cg->ncode && a[3].a == a->a &&
            a[3].op == (a->op == OP_LOADG ? OP_STOREG : OP_STOREL))
            op = a->op == OP_LOADG ? VM_GADDI : VM_LADDI;
        if (code == cg->code) {
            code = xmalloc((size_t)cg->ncode * sizeof(Insn));
            memcpy(code, cg->code, (size_t)cg->ncode * sizeof(Insn));
        }
        code[i].op = (uint8_t)op;
        code[i].b = delta;
    }
    return code;
}

static long long vm_run(CG *cg, int tapeSize, int trace, long long maxSteps,
                        int stats)
{
    VM vm;
    int pc = 0;
    long long steps = 0;
    int countSteps = maxSteps != 0 || stats;
    Insn *code = !trace && !maxSteps ? vm_prepare(cg) : cg->code;

    memset(&vm, 0, sizeof(vm));
    vm.tape = xcalloc((size_t)tapeSize, 1);
    vm.tapeSize = tapeSize;
    vm.vars = xcalloc(MAX_CELLS, 1);
    vm.vstk = xmalloc((size_t)MAX_VSTACK * sizeof(int));
    vm.cstk = xmalloc((size_t)MAX_CALLSTACK * sizeof(CallFrame));
    vm.fp = 0;
    vm.frameTop = cg->globalSize;
    vm.sp = 0;
    vm.csp = 0;

    for (;;) {
        Insn in;
        if (pc < 0 || pc >= cg->ncode)
            runtime_error(0, "program counter out of range");
        in = code[pc];

        if (trace)
            fprintf(stderr, "%04d %-8s a=%-5d b=%-5d dp=%-6d cell=%u sp=%d\n",
                    pc, op_name(in.op), in.a, in.b, vm.dp, vm.tape[vm.dp], vm.sp);

        if (countSteps) {
            if (maxSteps && steps >= maxSteps)
                runtime_error(in.line, "step limit exceeded (%lld)", maxSteps);
            steps++;
        }

        switch (in.op) {
        case OP_HALT:
            if (ferror(stdout) || fflush(stdout) == EOF)
                runtime_error(in.line, "cannot write stdout");
            free(vm.tape);
            free(vm.vars);
            free(vm.vstk);
            free(vm.cstk);
            if (code != cg->code) free(code);
            return steps;

        case OP_TADD:
            vm.tape[vm.dp] = (uint8_t)(vm.tape[vm.dp] + (in.a & 255));
            pc++;
            break;

        case OP_TSHIFT: {
            int64_t dst = (int64_t)vm.dp + in.a;
            if (dst < 0 || dst >= vm.tapeSize)
                runtime_error(in.line,
                              "data pointer out of bounds (dp=%lld, tape=%d)",
                              (long long)dst, vm.tapeSize);
            vm.dp = (int)dst;
            pc++;
            break;
        }

        case OP_TSET:
            vm.tape[vm.dp] = (uint8_t)in.a;
            pc++;
            break;

        case OP_TMULADD: {
            int64_t dst = (int64_t)vm.dp + in.a;
            if (dst < 0 || dst >= vm.tapeSize)
                runtime_error(in.line,
                              "data pointer out of bounds (dp=%lld, tape=%d)",
                              (long long)dst, vm.tapeSize);
            vm.tape[dst] = (uint8_t)(vm.tape[dst] + vm.tape[vm.dp] * (in.b & 255));
            pc++;
            break;
        }

        case OP_OUT:
            putchar(vm.tape[vm.dp]);
            pc++;
            break;

        case OP_IN: {
            int c;
            fflush(stdout);
            c = getchar();
            vm.tape[vm.dp] = (c == EOF) ? 0 : (uint8_t)c;
            pc++;
            break;
        }

        case OP_PUSH:
            vm_push(&vm, in.a, in.line);
            pc++;
            break;

        case OP_DUP:
            if (vm.sp <= 0)
                runtime_error(in.line, "value stack underflow");
            vm_push(&vm, vm.vstk[vm.sp - 1], in.line);
            pc++;
            break;

        case OP_POP:
            (void)vm_pop(&vm, in.line);
            pc++;
            break;

        case VM_GADDI: case VM_LADDI:
        case VM_GLOADADD: case VM_LLOADADD: {
            int local = in.op == VM_LADDI || in.op == VM_LLOADADD;
            int store = in.op == VM_GADDI || in.op == VM_LADDI;
            int addr = in.a + (local ? vm.fp : 0);
            if (addr < (local ? vm.fp : 0) || addr >= MAX_CELLS)
                runtime_error(in.line, "%s variable address out of range",
                              local ? "local" : "global");
            /* Preserve the two original PUSH operations' overflow checks. */
            if (vm.sp >= MAX_VSTACK - 1)
                runtime_error(code[pc + (vm.sp < MAX_VSTACK)].line,
                              "value stack overflow");
            if (store) {
                vm.vars[addr] = (uint8_t)(vm.vars[addr] + in.b);
                pc += 4;
                if (stats) steps += 3;
            } else {
                vm_push(&vm, vm.vars[addr] + in.b, in.line);
                pc += 3;
                if (stats) steps += 2;
            }
            break;
        }

        case OP_LOADG:
            if (in.a < 0 || in.a >= MAX_CELLS)
                runtime_error(in.line, "global variable address out of range");
            vm_push(&vm, vm.vars[in.a], in.line);
            pc++;
            break;

        case OP_STOREG:
            if (in.a < 0 || in.a >= MAX_CELLS)
                runtime_error(in.line, "global variable address out of range");
            vm.vars[in.a] = (uint8_t)vm_pop(&vm, in.line);
            pc++;
            break;

        case OP_LOADGIDX: {
            int idx = vm_pop(&vm, in.line);
            if (in.a < 0 || in.a >= MAX_CELLS || in.b < 0 ||
                idx < 0 || idx >= in.b || in.a + idx >= MAX_CELLS)
                runtime_error(in.line, "array index %d out of bounds (size %d)",
                              idx, in.b);
            vm_push(&vm, vm.vars[in.a + idx], in.line);
            pc++;
            break;
        }

        case OP_STOREGIDX: {
            /* stack: [index, value], value on top */
            int val = vm_pop(&vm, in.line);
            int idx = vm_pop(&vm, in.line);
            if (in.a < 0 || in.a >= MAX_CELLS || in.b < 0 ||
                idx < 0 || idx >= in.b || in.a + idx >= MAX_CELLS)
                runtime_error(in.line, "array index %d out of bounds (size %d)",
                              idx, in.b);
            vm.vars[in.a + idx] = (uint8_t)val;
            pc++;
            break;
        }

        case OP_LOADL: {
            int addr = vm.fp + in.a;
            if (addr < vm.fp || addr >= MAX_CELLS)
                runtime_error(in.line, "local variable address out of range");
            vm_push(&vm, vm.vars[addr], in.line);
            pc++;
            break;
        }

        case OP_STOREL: {
            int addr = vm.fp + in.a;
            int v = vm_pop(&vm, in.line);
            if (addr < vm.fp || addr >= MAX_CELLS)
                runtime_error(in.line, "local variable address out of range");
            vm.vars[addr] = (uint8_t)v;
            pc++;
            break;
        }

        case OP_LOADLIDX: {
            int idx = vm_pop(&vm, in.line);
            int addr = vm.fp + in.a + idx;
            if (idx < 0 || idx >= in.b)
                runtime_error(in.line, "array index %d out of bounds (size %d)",
                              idx, in.b);
            if (addr < vm.fp || addr >= MAX_CELLS)
                runtime_error(in.line, "local variable address out of range");
            vm_push(&vm, vm.vars[addr], in.line);
            pc++;
            break;
        }

        case OP_STORELIDX: {
            int val = vm_pop(&vm, in.line);
            int idx = vm_pop(&vm, in.line);
            int addr = vm.fp + in.a + idx;
            if (idx < 0 || idx >= in.b)
                runtime_error(in.line, "array index %d out of bounds (size %d)",
                              idx, in.b);
            if (addr < vm.fp || addr >= MAX_CELLS)
                runtime_error(in.line, "local variable address out of range");
            vm.vars[addr] = (uint8_t)val;
            pc++;
            break;
        }

        case OP_VADD: {
            int a, b;
            if (vm.sp < 2)
                runtime_error(in.line, "value stack underflow");
            b = vm.vstk[vm.sp - 1];
            a = vm.vstk[vm.sp - 2];
            vm.sp--;
            vm.vstk[vm.sp - 1] = (a + b) & 255;
            pc++;
            break;
        }
        case OP_VSUB: {
            int a, b;
            if (vm.sp < 2)
                runtime_error(in.line, "value stack underflow");
            b = vm.vstk[vm.sp - 1];
            a = vm.vstk[vm.sp - 2];
            vm.sp--;
            vm.vstk[vm.sp - 1] = (a - b) & 255;
            pc++;
            break;
        }
        case OP_VMUL: {
            int a, b;
            if (vm.sp < 2)
                runtime_error(in.line, "value stack underflow");
            b = vm.vstk[vm.sp - 1];
            a = vm.vstk[vm.sp - 2];
            vm.sp--;
            vm.vstk[vm.sp - 1] = (a * b) & 255;
            pc++;
            break;
        }
        case OP_VDIV: {
            int a, b;
            if (vm.sp < 2)
                runtime_error(in.line, "value stack underflow");
            b = vm.vstk[vm.sp - 1];
            a = vm.vstk[vm.sp - 2];
            if (!b) runtime_error(in.line, "division by zero");
            vm.sp--;
            vm.vstk[vm.sp - 1] = (a / b) & 255;
            pc++;
            break;
        }
        case OP_VMOD: {
            int a, b;
            if (vm.sp < 2)
                runtime_error(in.line, "value stack underflow");
            b = vm.vstk[vm.sp - 1];
            a = vm.vstk[vm.sp - 2];
            if (!b) runtime_error(in.line, "division by zero (modulo)");
            vm.sp--;
            vm.vstk[vm.sp - 1] = (a % b) & 255;
            pc++;
            break;
        }
        case OP_CEQ: {
            int a, b;
            if (vm.sp < 2)
                runtime_error(in.line, "value stack underflow");
            b = vm.vstk[vm.sp - 1];
            a = vm.vstk[vm.sp - 2];
            vm.sp--;
            vm.vstk[vm.sp - 1] = (a == b) & 255;
            pc++;
            break;
        }
        case OP_CNE: {
            int a, b;
            if (vm.sp < 2)
                runtime_error(in.line, "value stack underflow");
            b = vm.vstk[vm.sp - 1];
            a = vm.vstk[vm.sp - 2];
            vm.sp--;
            vm.vstk[vm.sp - 1] = (a != b) & 255;
            pc++;
            break;
        }
        case OP_CLT: {
            int a, b;
            if (vm.sp < 2)
                runtime_error(in.line, "value stack underflow");
            b = vm.vstk[vm.sp - 1];
            a = vm.vstk[vm.sp - 2];
            vm.sp--;
            vm.vstk[vm.sp - 1] = (a < b) & 255;
            pc++;
            break;
        }
        case OP_CLE: {
            int a, b;
            if (vm.sp < 2)
                runtime_error(in.line, "value stack underflow");
            b = vm.vstk[vm.sp - 1];
            a = vm.vstk[vm.sp - 2];
            vm.sp--;
            vm.vstk[vm.sp - 1] = (a <= b) & 255;
            pc++;
            break;
        }
        case OP_CGT: {
            int a, b;
            if (vm.sp < 2)
                runtime_error(in.line, "value stack underflow");
            b = vm.vstk[vm.sp - 1];
            a = vm.vstk[vm.sp - 2];
            vm.sp--;
            vm.vstk[vm.sp - 1] = (a > b) & 255;
            pc++;
            break;
        }
        case OP_CGE: {
            int a, b;
            if (vm.sp < 2)
                runtime_error(in.line, "value stack underflow");
            b = vm.vstk[vm.sp - 1];
            a = vm.vstk[vm.sp - 2];
            vm.sp--;
            vm.vstk[vm.sp - 1] = (a >= b) & 255;
            pc++;
            break;
        }
        case OP_VNEG:
            if (!vm.sp) runtime_error(in.line, "value stack underflow");
            vm.vstk[vm.sp - 1] = (-vm.vstk[vm.sp - 1]) & 255;
            pc++;
            break;
        case OP_VNOT:
            if (!vm.sp) runtime_error(in.line, "value stack underflow");
            vm.vstk[vm.sp - 1] = !vm.vstk[vm.sp - 1];
            pc++;
            break;

        case OP_JMP:
            pc = in.a;
            break;

        case OP_JZ: {
            int v = vm_pop(&vm, in.line);
            pc = v ? pc + 1 : in.a;
            break;
        }

        case OP_JNZ: {
            int v = vm_pop(&vm, in.line);
            pc = v ? in.a : pc + 1;
            break;
        }

        case OP_TJZ:
            pc = vm.tape[vm.dp] ? pc + 1 : in.a;
            break;

        case OP_CALL: {
            Func *f;
            int i;
            if (in.a < 0 || in.a >= cg->nfuncs)
                runtime_error(in.line, "invalid function index");
            f = &cg->funcs[in.a];
            if (vm.sp < f->argc)
                runtime_error(in.line, "stack underflow in call");
            if (vm.csp >= MAX_CALLSTACK)
                runtime_error(in.line, "call stack overflow");
            if (f->entry < 0 || f->entry >= cg->ncode)
                runtime_error(in.line, "function '%s' has no body", f->name);
            {
                int newFp = vm.frameTop;
                if (newFp + f->frameSize > MAX_CELLS)
                    runtime_error(in.line,
                                  "variable memory exhausted (recursion too deep?)");
                vm.cstk[vm.csp].pc = pc + 1;
                vm.cstk[vm.csp].fp = vm.fp;
                vm.cstk[vm.csp].frameTop = vm.frameTop;
                vm.csp++;
                for (i = 0; i < f->argc; i++)
                    vm.vars[newFp + i] =
                        (uint8_t)vm.vstk[vm.sp - f->argc + i];
                vm.sp -= f->argc;
                if (f->frameSize > f->argc)
                    memset(vm.vars + newFp + f->argc, 0,
                           (size_t)(f->frameSize - f->argc));
                vm.fp = newFp;
                vm.frameTop = newFp + f->frameSize;
                pc = f->entry;
            }
            break;
        }

        case OP_CALLBI:
            switch (in.a) {
            case 0: { /* putint */
                int v = vm_pop(&vm, in.line);
                printf("%d", v);
                vm_push(&vm, 0, in.line);
                break;
            }
            case 1: /* readint */
                fflush(stdout);
                vm_push(&vm, read_int_builtin(), in.line);
                break;
            case 2: /* putchar */
                putchar(vm_pop(&vm, in.line));
                vm_push(&vm, 0, in.line);
                break;
            case 3: { /* getchar */
                int c;
                fflush(stdout);
                c = getchar();
                vm_push(&vm, (c == EOF) ? 0 : c, in.line);
                break;
            }
            default:
                runtime_error(in.line, "invalid builtin id %d", in.a);
            }
            pc++;
            break;

        case OP_RET: {
            int v = vm_pop(&vm, in.line);
            if (vm.csp <= 0)
                runtime_error(in.line, "return outside of a function");
            vm.csp--;
            pc = vm.cstk[vm.csp].pc;
            vm.fp = vm.cstk[vm.csp].fp;
            vm.frameTop = vm.cstk[vm.csp].frameTop;
            vm_push(&vm, v, in.line);
            break;
        }

        case OP_PRINTC:
            if (!trace && !maxSteps) {
                unsigned char buf[1024];
                int n = 0;
                do {
                    buf[n++] = (unsigned char)cg->code[pc++].a;
                } while (n < (int)sizeof(buf) && pc < cg->ncode &&
                         cg->code[pc].op == OP_PRINTC);
                if (fwrite(buf, 1, (size_t)n, stdout) != (size_t)n)
                    runtime_error(in.line, "cannot write stdout");
                if (stats) steps += n - 1;
            } else {
                putchar(in.a & 255);
                pc++;
            }
            break;

        default:
            runtime_error(in.line, "unknown opcode %d", in.op);
        }
    }
}

/* ------------------------------------------------------------------ */
/* bytecode file I/O and disassembler                                 */
/* ------------------------------------------------------------------ */

static void put_u16(FILE *f, unsigned v)
{
    unsigned char b[2];
    b[0] = (unsigned char)(v & 255);
    b[1] = (unsigned char)((v >> 8) & 255);
    (void)fwrite(b, 1, 2, f);
}

static void put_u32(FILE *f, uint32_t v)
{
    unsigned char b[4];
    b[0] = (unsigned char)(v & 255);
    b[1] = (unsigned char)((v >> 8) & 255);
    b[2] = (unsigned char)((v >> 16) & 255);
    b[3] = (unsigned char)((v >> 24) & 255);
    (void)fwrite(b, 1, 4, f);
}

static void put_i32(FILE *f, int32_t v)
{
    put_u32(f, (uint32_t)v);
}

static void save_bfc(CG *cg, const char *path)
{
    FILE *f = !strcmp(path, "-") ? stdout : fopen(path, "wb");
    int i, failed;
#ifdef _WIN32
    if (f == stdout) _setmode(_fileno(stdout), _O_BINARY);
#endif

    if (!f) {
        fprintf(stderr, "bfpp: cannot write '%s': %s\n", path, strerror(errno));
        exit(1);
    }

    (void)fwrite("BFPP", 1, 4, f);
    put_u16(f, 1); /* version */
    put_u16(f, 0);
    put_u32(f, (uint32_t)cg->globalSize);
    put_u32(f, (uint32_t)cg->nfuncs);
    put_u32(f, (uint32_t)cg->ncode);

    for (i = 0; i < cg->nfuncs; i++) {
        Func *fn = &cg->funcs[i];
        size_t len = strlen(fn->name);
        if (len > 65535)
            len = 65535;
        put_u16(f, (unsigned)len);
        (void)fwrite(fn->name, 1, len, f);
        put_u32(f, (uint32_t)fn->argc);
        put_u32(f, (uint32_t)fn->frameSize);
        put_u32(f, (uint32_t)fn->entry);
    }

    for (i = 0; i < cg->ncode; i++) {
        unsigned char op = cg->code[i].op;
        (void)fwrite(&op, 1, 1, f);
        put_i32(f, cg->code[i].a);
        put_i32(f, cg->code[i].b);
        put_i32(f, cg->code[i].line);
    }

    failed = ferror(f);
    if (f == stdout) {
        if (fflush(f) == EOF) failed = 1;
    } else if (fclose(f) == EOF) {
        failed = 1;
    }
    if (failed) {
        fprintf(stderr, "bfpp: write error on '%s'\n", path);
        exit(1);
    }
}

typedef struct {
    FILE *f;
    const char *path;
} Reader;

static int rd_bytes(Reader *r, void *buf, size_t n)
{
    if (fread(buf, 1, n, r->f) != n) {
        fprintf(stderr, "bfpp: '%s' is truncated or invalid\n", r->path);
        exit(1);
    }
    return 1;
}

static unsigned rd_u16(Reader *r)
{
    unsigned char b[2];
    rd_bytes(r, b, 2);
    return (unsigned)b[0] | ((unsigned)b[1] << 8);
}

static uint32_t rd_u32(Reader *r)
{
    unsigned char b[4];
    rd_bytes(r, b, 4);
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
           ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static int32_t rd_i32(Reader *r)
{
    return (int32_t)rd_u32(r);
}

static void invalid_bfc(const char *path, const char *detail)
{
    fprintf(stderr, "bfpp: '%s' has invalid bytecode: %s\n", path, detail);
    exit(1);
}

static void validate_bfc(CG *cg, const char *path)
{
    int i;
    for (i = 0; i < cg->nfuncs; i++)
        if (cg->funcs[i].entry < 0 || cg->funcs[i].entry >= cg->ncode)
            invalid_bfc(path, "function entry out of range");
    for (i = 0; i < cg->ncode; i++) {
        Insn *in = &cg->code[i];
        if (in->line < 0) invalid_bfc(path, "negative source line");
        switch (in->op) {
        case OP_JMP: case OP_JZ: case OP_JNZ: case OP_TJZ:
            if (in->a < 0 || in->a >= cg->ncode)
                invalid_bfc(path, "jump target out of range");
            break;
        case OP_CALL:
            if (in->a < 0 || in->a >= cg->nfuncs)
                invalid_bfc(path, "function index out of range");
            break;
        case OP_CALLBI:
            if (in->a < 0 || in->a > 3)
                invalid_bfc(path, "builtin id out of range");
            break;
        case OP_LOADG: case OP_STOREG:
            if (in->a < 0 || in->a >= cg->globalSize)
                invalid_bfc(path, "global address out of range");
            break;
        case OP_LOADGIDX: case OP_STOREGIDX:
            if (in->a < 0 || in->a >= cg->globalSize || in->b <= 0 ||
                in->b > cg->globalSize - in->a)
                invalid_bfc(path, "global array out of range");
            break;
        case OP_LOADL: case OP_STOREL:
            if (in->a < 0 || in->a >= MAX_CELLS)
                invalid_bfc(path, "local address out of range");
            break;
        case OP_LOADLIDX: case OP_STORELIDX:
            if (in->a < 0 || in->a >= MAX_CELLS || in->b <= 0 ||
                in->b > MAX_CELLS - in->a)
                invalid_bfc(path, "local array out of range");
            break;
        default: break;
        }
    }
}

static CG *load_bfc(const char *path)
{
    Reader r;
    char magic[4];
    unsigned ver;
    uint32_t globalSize, nfuncs, ncode, i;
    CG *cg;

    r.f = fopen(path, "rb");
    r.path = path;
    if (!r.f) {
        fprintf(stderr, "bfpp: cannot open '%s': %s\n", path, strerror(errno));
        exit(1);
    }

    rd_bytes(&r, magic, 4);
    if (memcmp(magic, "BFPP", 4) != 0) {
        fprintf(stderr, "bfpp: '%s' is not a BFPP bytecode file\n", path);
        fclose(r.f);
        exit(1);
    }
    ver = rd_u16(&r);
    (void)rd_u16(&r);
    if (ver != 1) {
        fprintf(stderr, "bfpp: unsupported bytecode version %u\n", ver);
        fclose(r.f);
        exit(1);
    }

    globalSize = rd_u32(&r);
    nfuncs = rd_u32(&r);
    ncode = rd_u32(&r);

    if (globalSize > MAX_CELLS || nfuncs > 1000000 ||
        ncode == 0 || ncode > 100000000) {
        fprintf(stderr, "bfpp: '%s' has unreasonable header values\n", path);
        fclose(r.f);
        exit(1);
    }

    /* Check the minimum encoded size before allocating from untrusted counts. */
    {
        long size;
        if (fseek(r.f, 0, SEEK_END) != 0 || (size = ftell(r.f)) < 20 ||
            (uint64_t)nfuncs * 14 + (uint64_t)ncode * 13 > (uint64_t)size - 20)
            invalid_bfc(path, "truncated payload");
        if (fseek(r.f, 20, SEEK_SET) != 0)
            invalid_bfc(path, "cannot seek payload");
    }

    cg = cg_new(1);
    cg->globalSize = (int)globalSize;
    cg->nfuncs = (int)nfuncs;
    cg->funcs = xcalloc(nfuncs ? nfuncs : 1, sizeof(Func));

    for (i = 0; i < nfuncs; i++) {
        unsigned len = rd_u16(&r);
        char *name = xmalloc(len + 1);
        rd_bytes(&r, name, len);
        name[len] = '\0';
        if (!len || memchr(name, '\0', len))
            invalid_bfc(path, "invalid function name");
        cg->funcs[i].name = name;
        cg->funcs[i].argc = (int)rd_u32(&r);
        cg->funcs[i].frameSize = (int)rd_u32(&r);
        cg->funcs[i].entry = (int)rd_u32(&r);
        cg->funcs[i].def = NULL;
        if (cg->funcs[i].argc < 0 || cg->funcs[i].frameSize < 0 ||
            cg->funcs[i].argc > cg->funcs[i].frameSize ||
            cg->funcs[i].frameSize > MAX_CELLS)
            {
                fprintf(stderr, "bfpp: '%s' has invalid function metadata\n", path);
                fclose(r.f);
                exit(1);
            }
    }

    cg->ncode = (int)ncode;
    cg->code = xcalloc(ncode ? ncode : 1, sizeof(Insn));
    for (i = 0; i < ncode; i++) {
        unsigned char op;
        rd_bytes(&r, &op, 1);
        if (op >= OP__COUNT) {
            fprintf(stderr, "bfpp: '%s' has unknown opcode %u\n", path, op);
            fclose(r.f);
            exit(1);
        }
        cg->code[i].op = op;
        cg->code[i].a = rd_i32(&r);
        cg->code[i].b = rd_i32(&r);
        cg->code[i].line = rd_i32(&r);
    }

    if (fgetc(r.f) != EOF || ferror(r.f))
        invalid_bfc(path, "trailing data or read error");
    fclose(r.f);
    validate_bfc(cg, path);
    return cg;
}

static void disassemble(CG *cg)
{
    int i;
    printf("; BFPP bytecode v1\n");
    printf("; globals=%d cells, code=%d insns, functions=%d\n",
           cg->globalSize, cg->ncode, cg->nfuncs);
    for (i = 0; i < cg->nfuncs; i++) {
        Func *f = &cg->funcs[i];
        printf("; !%s argc=%d frame=%d entry=%d\n",
               f->name, f->argc, f->frameSize, f->entry);
    }
    for (i = 0; i < cg->ncode; i++) {
        Insn *in = &cg->code[i];
        if (in->op == OP_JMP || in->op == OP_JZ || in->op == OP_JNZ ||
            in->op == OP_TJZ) {
            printf("%04d  %-8s %d\n", i, op_name(in->op), in->a);
        } else if (in->op == OP_CALL) {
            printf("%04d  %-8s func=%d\n", i, op_name(in->op), in->a);
        } else if (in->op == OP_CALLBI) {
            printf("%04d  %-8s builtin=%d\n", i, op_name(in->op), in->a);
        } else if (in->op == OP_TADD || in->op == OP_TSHIFT ||
                   in->op == OP_TSET || in->op == OP_PRINTC ||
                   in->op == OP_PUSH) {
            printf("%04d  %-8s %d\n", i, op_name(in->op), in->a);
        } else if (in->op == OP_TMULADD) {
            printf("%04d  %-8s offset=%d factor=%d\n", i, op_name(in->op),
                   in->a, in->b);
        } else if (in->op == OP_LOADG || in->op == OP_STOREG ||
                   in->op == OP_LOADL || in->op == OP_STOREL) {
            printf("%04d  %-8s %d\n", i, op_name(in->op), in->a);
        } else if (in->op == OP_LOADGIDX || in->op == OP_STOREGIDX ||
                   in->op == OP_LOADLIDX || in->op == OP_STORELIDX) {
            printf("%04d  %-8s offset=%d size=%d\n", i, op_name(in->op),
                   in->a, in->b);
        } else {
            printf("%04d  %-8s\n", i, op_name(in->op));
        }
    }
}

/* ------------------------------------------------------------------ */
/* driver                                                             */
/* ------------------------------------------------------------------ */

static char *read_file(const char *path)
{
    FILE *f = !strcmp(path, "-") ? stdin : fopen(path, "rb");
    size_t n = 0, cap = 8192;
    char *buf;
    if (!f) {
        fprintf(stderr, "bfpp: cannot open '%s': %s\n", path, strerror(errno));
        exit(1);
    }
#ifdef _WIN32
    if (f == stdin) _setmode(_fileno(stdin), _O_BINARY);
#endif
    buf = xmalloc(cap + 1);
    for (;;) {
        size_t got = fread(buf + n, 1, cap - n, f);
        n += got;
        if (ferror(f)) {
            fprintf(stderr, "bfpp: read error on '%s'\n", path);
            exit(1);
        }
        if (feof(f)) break;
        if (n == cap) {
            if (cap >= MAX_SOURCE_BYTES) {
                /* Exactly 64 MiB is allowed, but not a byte more. */
                int extra = fgetc(f);
                if (extra == EOF && !ferror(f)) break;
                fprintf(stderr, "bfpp: source exceeds %u bytes\n", MAX_SOURCE_BYTES);
                exit(1);
            }
            cap *= 2;
            buf = xrealloc(buf, cap + 1);
        }
    }
    if (f != stdin) fclose(f);
    if (memchr(buf, '\0', n))
        compile_error(1, "NUL byte in source (use \\0 inside a string literal)");
    if (n >= 3 && (unsigned char)buf[0] == 0xef &&
        (unsigned char)buf[1] == 0xbb && (unsigned char)buf[2] == 0xbf) {
        n -= 3;
        memmove(buf, buf + 3, n);
    }
    buf[n] = '\0';
    return buf;
}

static int is_bfc_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    char magic[4];
    int ok;

    if (!f)
        return 0;
    ok = fread(magic, 1, 4, f) == 4 && memcmp(magic, "BFPP", 4) == 0;
    fclose(f);
    return ok;
}

static CG *compile_file(const char *path, int opt)
{
    char *src;
    Lexer L;
    Parser P;
    StmtVec prog;
    CG *cg;

    g_file = path;
    src = read_file(path);

    memset(&L, 0, sizeof(L));
    L.src = src;
    L.line = 1;
    L.col = 1;
    lex_all(&L);

    memset(&P, 0, sizeof(P));
    P.toks = L.toks;
    P.ntoks = L.n;
    P.pos = 0;

    memset(&prog, 0, sizeof(prog));
    parse_program(&P, &prog);

    cg = compile_program(&prog, opt);
    free(src);
    free(L.toks);
    return cg;
}

static int same_file(const char *a, const char *b)
{
    if (!strcmp(a, b)) return 1;
#ifdef _WIN32
    HANDLE ha = CreateFileA(a, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    HANDLE hb = CreateFileA(b, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    BY_HANDLE_FILE_INFORMATION ia, ib;
    int same = ha != INVALID_HANDLE_VALUE && hb != INVALID_HANDLE_VALUE &&
               GetFileInformationByHandle(ha, &ia) && GetFileInformationByHandle(hb, &ib) &&
               ia.dwVolumeSerialNumber == ib.dwVolumeSerialNumber &&
               ia.nFileIndexHigh == ib.nFileIndexHigh && ia.nFileIndexLow == ib.nFileIndexLow;
    if (ha != INVALID_HANDLE_VALUE) CloseHandle(ha);
    if (hb != INVALID_HANDLE_VALUE) CloseHandle(hb);
    return same;
#else
    struct stat sa, sb;
    return stat(a, &sa) == 0 && stat(b, &sb) == 0 &&
           sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
#endif
}

static double now_seconds(void)
{
    struct timespec ts;
#ifdef _WIN32
    LARGE_INTEGER counter, frequency;
    if (QueryPerformanceFrequency(&frequency) && QueryPerformanceCounter(&counter))
        return (double)counter.QuadPart / (double)frequency.QuadPart;
#elif defined(CLOCK_MONOTONIC)
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
        return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
#endif
    if (timespec_get(&ts, TIME_UTC) != TIME_UTC) return 0.0;
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
}

static void usage(FILE *out)
{
    fprintf(out, "bfpp %s - Brainfuck++ compiler and bytecode VM\n\n",
            BFPP_VERSION);
    fputs("usage:\n"
          "  bfpp [run] <file.bfpp|-> [-t] [--tape N] [--max-steps N] [-O0] [--stats]\n"
          "  bfpp check <file.bfpp|-> [-O0] [--stats]\n"
          "  bfpp build <file.bfpp|-> [-o out.bfc|-] [-O0] [--stats]\n"
          "  bfpp exec <file.bfc> [-t] [--tape N] [--max-steps N] [--stats]\n"
          "  bfpp disasm <file.bfpp|file.bfc|-> [-O0]\n"
          "  bfpp -h | --help | -v | --version\n\n"
          "options:\n"
          "  -t, --trace   trace executed instructions to stderr\n", out);
    fprintf(out, "  --tape N      tape size: 1..%d cells (default %d)\n",
            INT_MAX, DEFAULT_TAPE);
    fputs("  --max-steps N stop after N VM instructions, including HALT (0 = unlimited)\n"
          "  -O0           disable BF loop and no-op optimizations\n"
          "  -o FILE       output path for build (- = binary stdout)\n"
          "  --stats       compilation/load and execution statistics on stderr\n"
          "  --            treat remaining arguments as filenames\n"
          "  -             read source from stdin (runtime input then reaches EOF)\n", out);
}

static int parse_int_opt(const char *s, long long *out)
{
    char *end;
    long long v;
    const char *p = s;
    if (!*p) return 0;
    while (*p) {
        if (*p < '0' || *p > '9') return 0;
        p++;
    }
    errno = 0;
    v = strtoll(s, &end, 10);
    if (errno || *end) return 0;
    *out = v;
    return 1;
}

int main(int argc, char **argv)
{
    const char *cmd = "run", *file = NULL, *out = NULL;
    int tapeSize = DEFAULT_TAPE, trace = 0, opt = 1, stats = 0;
    int i, first = 1, positional = 0, runtimeOpts = 0;
    long long maxSteps = 0;
    CG *cg;
    double start, elapsed;

    if (argc < 2) {
        usage(stderr);
        return 1;
    }
    if (!strcmp(argv[1], "-v") || !strcmp(argv[1], "--version")) {
        printf("bfpp %s\n", BFPP_VERSION);
        return 0;
    }
    if (!strcmp(argv[1], "run") || !strcmp(argv[1], "build") ||
        !strcmp(argv[1], "exec") || !strcmp(argv[1], "disasm") ||
        !strcmp(argv[1], "check")) {
        cmd = argv[1];
        first = 2;
    }
    for (i = first; i < argc; i++) {
        const char *a = argv[i];
        if (!positional && (!strcmp(a, "-h") || !strcmp(a, "--help"))) {
            usage(stdout);
            return 0;
        } else if (!positional && !strcmp(a, "--")) {
            positional = 1;
        } else if (!positional && (!strcmp(a, "-t") || !strcmp(a, "--trace"))) {
            trace = 1;
            runtimeOpts = 1;
        } else if (!positional && !strcmp(a, "-O0")) {
            opt = 0;
        } else if (!positional && !strcmp(a, "--stats")) {
            stats = 1;
        } else if (!positional && !strcmp(a, "-o")) {
            if (i + 1 >= argc || out) {
                fputs("bfpp: -o requires a single output path\n", stderr);
                return 1;
            }
            out = argv[++i];
        } else if (!positional && (!strcmp(a, "--tape") || !strncmp(a, "--tape=", 7))) {
            const char *value = a[6] == '=' ? a + 7 : (i + 1 < argc ? argv[++i] : "");
            long long v;
            if (!parse_int_opt(value, &v) || v < 1 || v > INT_MAX) {
                fprintf(stderr, "bfpp: --tape requires an integer in 1..%d\n", INT_MAX);
                return 1;
            }
            tapeSize = (int)v;
            runtimeOpts = 1;
        } else if (!positional && (!strcmp(a, "--max-steps") || !strncmp(a, "--max-steps=", 12))) {
            const char *value = a[11] == '=' ? a + 12 : (i + 1 < argc ? argv[++i] : "");
            if (!parse_int_opt(value, &maxSteps)) {
                fputs("bfpp: --max-steps requires a non-negative 64-bit integer\n", stderr);
                return 1;
            }
            runtimeOpts = 1;
        } else if (!positional && a[0] == '-' && a[1]) {
            fprintf(stderr, "bfpp: unknown option '%s'\n", a);
            return 1;
        } else if (!file) {
            file = a;
        } else {
            fputs("bfpp: multiple input files given\n", stderr);
            return 1;
        }
    }
    if (!file) {
        fputs("bfpp: missing input file\n", stderr);
        usage(stderr);
        return 1;
    }
    if ((out && strcmp(cmd, "build")) ||
        (runtimeOpts && strcmp(cmd, "run") && strcmp(cmd, "exec")) ||
        (!opt && !strcmp(cmd, "exec")) || (stats && !strcmp(cmd, "disasm"))) {
        fprintf(stderr, "bfpp: option is not supported by '%s' (see --help)\n", cmd);
        return 1;
    }
    if (!strcmp(cmd, "exec") && !strcmp(file, "-")) {
        fputs("bfpp: exec requires a bytecode file; '-' reads source only\n", stderr);
        return 1;
    }
    if (!strcmp(cmd, "build") && !strcmp(file, "-") && !out) {
        fputs("bfpp: building stdin requires -o FILE (or -o -)\n", stderr);
        return 1;
    }
    g_file = file;
    start = stats ? now_seconds() : 0;
    if (!strcmp(cmd, "exec") ||
        (!strcmp(cmd, "disasm") && strcmp(file, "-") && is_bfc_file(file))) {
        cg = load_bfc(file);
    } else {
        cg = compile_file(file, opt);
    }
    elapsed = stats ? now_seconds() - start : 0;
    if (stats)
        fprintf(stderr, "stats: %s_ms=%.3f instructions=%d functions=%d globals=%d\n",
                !strcmp(cmd, "exec") ? "load" : "compile", elapsed * 1000,
                cg->ncode, cg->nfuncs, cg->globalSize);

    if (!strcmp(cmd, "check")) {
        fprintf(stdout, "checked %s (%d insns, %d functions, %d global cells)\n",
                file, cg->ncode, cg->nfuncs, cg->globalSize);
    } else if (!strcmp(cmd, "build")) {
        if (!out) {
            size_t n = strlen(file);
            char *p = xmalloc(n + 5);
            memcpy(p, file, n);
            if (n >= 5 && !strcmp(file + n - 5, ".bfpp"))
                memcpy(p + n - 5, ".bfc", 5);
            else
                memcpy(p + n, ".bfc", 5);
            out = p;
        }
        if (strcmp(out, "-") && strcmp(file, "-") && same_file(out, file)) {
            fputs("bfpp: output must not overwrite the source file\n", stderr);
            return 1;
        }
        save_bfc(cg, out);
        fprintf(!strcmp(out, "-") ? stderr : stdout,
                "compiled %s -> %s (%d insns, %d functions, %d global cells)\n",
                file, out, cg->ncode, cg->nfuncs, cg->globalSize);
    } else if (!strcmp(cmd, "disasm")) {
        disassemble(cg);
    } else {
        long long steps;
#ifdef _WIN32
        _setmode(_fileno(stdin), _O_BINARY);
        _setmode(_fileno(stdout), _O_BINARY);
#endif
        start = stats ? now_seconds() : 0;
        steps = vm_run(cg, tapeSize, trace, maxSteps, stats);
        if (stats)
            fprintf(stderr, "stats: run_ms=%.3f steps=%lld\n",
                    (now_seconds() - start) * 1000, steps);
    }
    return 0;
}
