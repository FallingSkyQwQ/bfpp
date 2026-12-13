#include "internal/optimizer.h"
#include <limits.h>
#include <string.h>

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

int eval_const(Expr *e, long long *out)
{
    return eval_const_ex(e, out, 1);
}

int eval_const_size(Expr *e, long long *out)
{
    return eval_const_ex(e, out, 0);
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

int bf_analyze_loop(Stmt *loop, BfLoopAnalysis *analysis)
{
    int i, pos = 0, ok = 1;
    memset(analysis, 0, sizeof(*analysis));
    for (i = 0; i < loop->list.n; i++)
        bf_analyze_stmt(loop->list.v[i], &pos, &analysis->lo, &analysis->hi,
                        analysis->offsets, analysis->factors, &analysis->count, &ok);
    if (!ok || pos != 0) return 0;
    for (i = 0; i < analysis->count; i++)
        if (!analysis->offsets[i]) analysis->sourceDelta = analysis->factors[i];
    return 1;
}
