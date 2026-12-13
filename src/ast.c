#include "bfpp/ast.h"
#include <stdlib.h>
#include <string.h>

static void expr_destroy(Expr *e)
{
    int i;
    if (!e) return;
    expr_destroy(e->a);
    expr_destroy(e->b);
    for (i = 0; i < e->nargs; i++) expr_destroy(e->args[i]);
    free(e->args);
    free(e->name);
    free(e);
}

static void stmt_destroy(Stmt *s)
{
    int i;
    if (!s) return;
    expr_destroy(s->e1);
    expr_destroy(s->e2);
    stmt_destroy(s->body);
    stmt_destroy(s->els);
    for (i = 0; i < s->list.n; i++) stmt_destroy(s->list.v[i]);
    for (i = 0; i < s->nparams; i++) free(s->params[i]);
    free(s->params);
    free(s->list.v);
    free(s->name);
    free(s->str);
    free(s);
}

void ast_destroy(StmtVec *program)
{
    int i;
    for (i = 0; i < program->n; i++) stmt_destroy(program->v[i]);
    free(program->v);
    memset(program, 0, sizeof(*program));
}
