#include "bfpp/ast.h"
#include "internal/arena.h"
#include <stdlib.h>
#include <string.h>

static void expr_destroy(Expr *e, int pooled)
{
    int i;
    if (!e) return;
    expr_destroy(e->a, pooled);
    expr_destroy(e->b, pooled);
    for (i = 0; i < e->nargs; i++) expr_destroy(e->args[i], pooled);
    free(e->args);
    free(e->name);
    if (!pooled) free(e);
}

static void stmt_destroy(Stmt *s, int pooled)
{
    int i;
    if (!s) return;
    expr_destroy(s->e1, pooled);
    expr_destroy(s->e2, pooled);
    stmt_destroy(s->body, pooled);
    stmt_destroy(s->els, pooled);
    for (i = 0; i < s->list.n; i++) stmt_destroy(s->list.v[i], pooled);
    for (i = 0; i < s->nparams; i++) free(s->params[i]);
    free(s->params);
    free(s->list.v);
    free(s->name);
    free(s->str);
    if (!pooled) free(s);
}

void ast_destroy(StmtVec *program)
{
    int i;
    for (i = 0; i < program->n; i++) stmt_destroy(program->v[i], program->arena != NULL);
    free(program->v);
    if (program->arena) { arena_destroy(program->arena); free(program->arena); }
    memset(program, 0, sizeof(*program));
}
