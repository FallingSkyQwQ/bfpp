#include "bfpp/parser.h"
#include "internal/arena.h"
#include <stdarg.h>
#include <stdlib.h>

/* Tokens hand off string ownership to the AST; neither layer duplicates it. */
static char *take_text(Token *token)
{
    char *text = token->s;
    token->s = NULL;
    return text;
}

static void vec_push(StmtVec *v, Stmt *s)
{
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 8;
        v->v = xrealloc(v->v, (size_t)v->cap * sizeof(Stmt *));
    }
    v->v[v->n++] = s;
}

static Stmt *stmt_new(Parser *P, StmtKind k, int line)
{
    Stmt *s = arena_alloc(P->arena, sizeof(*s));
    s->kind = k;
    s->line = line;
    s->arraySize = -1;
    return s;
}

static Expr *expr_new(Parser *P, ExprKind k, int line)
{
    Expr *e = arena_alloc(P->arena, sizeof(*e));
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
        Expr *e = expr_new(P, E_NUM, t->line);
        e->num = t->ival;
        advance(P);
        return e;
    }

    if (t->type == T_DOLLAR) {
        Expr *e;
        advance(P);
        t = expect(P, T_IDENT, "variable name");
        e = expr_new(P, E_VAR, t->line);
        e->name = take_text(t);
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
        e = expr_new(P, E_CALL, t->line);
        e->name = take_text(t);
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
        Expr *e = expr_new(P, E_UNARY, P->toks[P->pos - 1].line);
        e->op = OP_NEG;
        e->a = parse_unary(P);
        return e;
    }
    if (match(P, T_BANG)) {
        Expr *e = expr_new(P, E_UNARY, P->toks[P->pos - 1].line);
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
        Expr *e = expr_new(P, E_BIN, t->line);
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
        Expr *e = expr_new(P, E_BIN, t->line);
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
        Expr *e = expr_new(P, E_BIN, t->line);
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
        Expr *e = expr_new(P, E_BIN, t->line);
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
        Expr *e = expr_new(P, E_BIN, t->line);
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
        Expr *e = expr_new(P, E_BIN, t->line);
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

static AssignKind assignment_kind(Token *token)
{
    switch (token->type) {
    case T_ASSIGN: return ASSIGN_SET;
    case T_PLUSEQ: return ASSIGN_ADD;
    case T_MINUSEQ: return ASSIGN_SUB;
    case T_STAREQ: return ASSIGN_MUL;
    case T_SLASHEQ: return ASSIGN_DIV;
    case T_PERCENTEQ: return ASSIGN_MOD;
    default: compile_error(token->line, "invalid assignment operator");
    }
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
    Stmt *s = stmt_new(P, S_BF, line);
    s->str = buf;
    s->slen = (int)len;
    return s;
}

static Stmt *parse_bf_loop(Parser *P)
{
    int line = cur(P)->line;
    Stmt *loop = stmt_new(P, S_BFLOOP, line);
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
    Stmt *b = stmt_new(P, S_BLOCK, line);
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
    f = stmt_new(P, S_FUNC, line);
    f->name = take_text(nt);

    expect(P, T_LPAREN, "'('");
    if (!check(P, T_RPAREN)) {
        for (;;) {
            Token *pt;
            expect(P, T_DOLLAR, "'$' before parameter name");
            pt = expect(P, T_IDENT, "parameter name");
            param_push(f, take_text(pt));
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
            s = stmt_new(P, S_DECL, line);
            s->name = take_text(nt);
            s->e1 = idx;
            s->arraySize = -2; /* marker: size expression in e1 */
            return s;
        }
        if (!assign_op(cur(P)->type))
            parse_error(P, "expected assignment after array element");
        s = stmt_new(P, S_ASSIGN, line);
        s->name = take_text(nt);
        s->op = assignment_kind(cur(P));
        advance(P);
        s->e1 = idx;
        s->e2 = parse_expr(P);
        expect(P, T_SEMI, "';'");
        return s;
    }

    if (check(P, T_ASSIGN)) {
        advance(P);
        s = stmt_new(P, S_DECL, line);
        s->name = take_text(nt);
        s->hasInit = 1;
        s->e1 = parse_expr(P);
        expect(P, T_SEMI, "';'");
        return s;
    }

    if (check(P, T_PLUSEQ) || check(P, T_MINUSEQ) || check(P, T_STAREQ) ||
        check(P, T_SLASHEQ) || check(P, T_PERCENTEQ)) {
        s = stmt_new(P, S_ASSIGN, line);
        s->name = take_text(nt);
        s->op = assignment_kind(cur(P));
        advance(P);
        s->e2 = parse_expr(P);
        expect(P, T_SEMI, "';'");
        return s;
    }

    expect(P, T_SEMI, "';'");
    s = stmt_new(P, S_DECL, line);
    s->name = take_text(nt);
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
        Stmt *s = stmt_new(P, S_IF, line);
        advance(P);
        s->e1 = parse_expr(P);
        s->body = parse_block(P);
        if (match(P, T_COLON))
            s->els = parse_block(P);
        return s;
    }

    if (t->type == T_HASH) {
        Stmt *s = stmt_new(P, S_WHILE, line);
        advance(P);
        s->e1 = parse_expr(P);
        s->body = parse_block(P);
        return s;
    }

    if (t->type == T_AT) {
        Stmt *s = stmt_new(P, S_FOR, line);
        Token *nt;
        advance(P);
        expect(P, T_DOLLAR, "'$' before loop variable");
        nt = expect(P, T_IDENT, "loop variable name");
        s->name = take_text(nt);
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
        Stmt *s = stmt_new(P, S_RET, line);
        advance(P);
        if (!check(P, T_SEMI))
            s->e1 = parse_expr(P);
        expect(P, T_SEMI, "';'");
        return s;
    }

    if (t->type == T_CARET) {
        Stmt *s = stmt_new(P, S_BREAK, line);
        advance(P);
        expect(P, T_SEMI, "';'");
        return s;
    }

    if (t->type == T_PIPE) {
        Stmt *s = stmt_new(P, S_CONT, line);
        advance(P);
        expect(P, T_SEMI, "';'");
        return s;
    }

    if (t->type == T_DOLLAR)
        return parse_dollar_stmt(P);

    if (t->type == T_DOT && tok_at(P, 1)->type == T_STR) {
        Stmt *s = stmt_new(P, S_PRINT, line);
        Token *st;
        advance(P);
        st = expect(P, T_STR, "string literal");
        s->str = take_text(st);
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
        Stmt *s = stmt_new(P, S_EXPR, line);
        s->e1 = parse_expr(P);
        expect(P, T_SEMI, "';'");
        return s;
    }
}

void parse_program(Parser *P, StmtVec *out)
{
    if (!out->arena) out->arena = xcalloc(1, sizeof(Arena));
    P->arena = out->arena;
    while (!check(P, T_EOF)) {
        Stmt *s = parse_stmt(P, 1);
        if (s)
            vec_push(out, s);
    }
}
