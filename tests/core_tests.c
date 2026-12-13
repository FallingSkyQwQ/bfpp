#include "bfpp/parser.h"
#include "bfpp/compiler.h"
#include "internal/arena.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
static void parse_append(StmtVec *ast, const char *source)
{
    Lexer lexer; Parser parser;
    memset(&lexer, 0, sizeof(lexer)); lexer.src = source; lexer.line = lexer.col = 1;
    lex_all(&lexer);
    memset(&parser, 0, sizeof(parser)); parser.toks = lexer.toks; parser.ntoks = lexer.n;
    parse_program(&parser, ast);
    lexer_destroy(&lexer);
}
int main(void)
{
    Arena arena = { NULL };
    StmtVec ast;
    unsigned char *saved[300];
    size_t i, j;
    for (i = 0; i < 300; i++) {
        saved[i] = arena_alloc(&arena, i + 1);
        assert((uintptr_t)saved[i] % _Alignof(max_align_t) == 0);
        for (j = 0; j <= i; j++) assert(saved[i][j] == 0);
        memset(saved[i], (int)(i & 255), i + 1);
    }
    (void)arena_alloc(&arena, 200000);
    for (i = 0; i < 300; i++) for (j = 0; j <= i; j++) assert(saved[i][j] == (i & 255));
    arena_destroy(&arena); assert(arena.head == NULL);
    memset(&ast, 0, sizeof(ast));
    parse_append(&ast, "$a=1;");
    void *owner = ast.arena;
    parse_append(&ast, "$a+=2;");
    assert(ast.n == 2 && ast.arena == owner);
    Program *program = compile_program(&ast, 1);
    assert(program->globalSize == 1);
    program_destroy(program); ast_destroy(&ast);
    assert(!ast.v && !ast.arena && !ast.n);
    return 0;
}
