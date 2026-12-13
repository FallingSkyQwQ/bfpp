#include "bfpp/compiler.h"
#include "internal/symbols.h"
#include "internal/optimizer.h"
#include <stdlib.h>
#include <string.h>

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
    Stmt **definitions;
    int nfuncs, funccap;
    int globalSize;
    int globalSlots;
    int localSlots;
    int inFunc;
    int opt;
    Scope *globals;
    Scope *functions;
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
    cg->functions = xcalloc(1, sizeof(Scope));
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
    Sym *function = scope_find_here(cg->functions, name);
    return function ? function->offset : -1;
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
    case ASSIGN_ADD: return OP_VADD;
    case ASSIGN_SUB: return OP_VSUB;
    case ASSIGN_MUL: return OP_VMUL;
    case ASSIGN_DIV: return OP_VDIV;
    case ASSIGN_MOD: return OP_VMOD;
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

static void compile_bf_list(CG *cg, StmtVec *list);

static void compile_bf_loop(CG *cg, Stmt *s)
{
    BfLoopAnalysis analysis;
    int i;
    if (cg->opt && bf_analyze_loop(s, &analysis)) {
        int *offs = analysis.offsets, *facs = analysis.factors;
        int cnt = analysis.count, f0 = analysis.sourceDelta;
        int lo = analysis.lo, hi = analysis.hi;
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
        if (!s->e1 && s->op == ASSIGN_SET) {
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
        if (s->op != ASSIGN_SET) {
            cg_emit(cg, OP_DUP, 0, 0, s->line);
            emit_load_idx(cg, sym, s->line);
        }
        compile_expr(cg, s->e2);
        if (s->op != ASSIGN_SET)
            cg_emit(cg, vop_for_assign(s->op), 0, 0, s->line);
        emit_store_idx(cg, sym, s->line);
    } else {
        if (sym->isArray)
            compile_error(s->line, "array '%s' requires an index", s->name);
        if (s->op == ASSIGN_SET) {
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
            cg->definitions = xrealloc(cg->definitions, (size_t)cg->funccap * sizeof(Stmt *));
        }
        {
            Func *f = &cg->funcs[cg->nfuncs++];
            memset(f, 0, sizeof(*f));
            f->name = xstrdup(s->name);
            scope_add(cg->functions, s->name, 0, 1, cg->nfuncs - 1, 0);
            f->argc = s->nparams;
            f->entry = -1;
            cg->definitions[cg->nfuncs - 1] = s;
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
    Stmt *def = cg->definitions[idx];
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

Program *compile_program(StmtVec *prog, int opt)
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
    scope_free(cg->functions);
    {
        Program *program = xmalloc(sizeof(*program));
        program->code = cg->code;
        program->ncode = cg->ncode;
        program->funcs = cg->funcs;
        program->nfuncs = cg->nfuncs;
        program->globalSize = cg->globalSize;
        free(cg->definitions);
        free(cg);
        return program;
    }
}
