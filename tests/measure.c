/* In-process phase measurements. Program output goes to the parent's null
 * sink; exactly one JSON record is written to stderr. No VM step counting. */
#include "bfpp/compiler.h"
#include "bfpp/parser.h"
#include "bfpp/source.h"
#include "bfpp/platform.h"
#include "bfpp/vm.h"
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#endif
double bfpp_prepare_seconds, bfpp_execute_seconds;
static Program *compile_file(const char *path)
{
    char *src = read_source(path);
    Lexer l; Parser parser; StmtVec ast;
    Program *p;
    memset(&l, 0, sizeof(l)); l.src = src; l.line = l.col = 1; lex_all(&l);
    memset(&parser, 0, sizeof(parser)); parser.toks = l.toks; parser.ntoks = l.n;
    memset(&ast, 0, sizeof(ast)); parse_program(&parser, &ast);
    p = compile_program(&ast, 1);
    free(src); lexer_destroy(&l); ast_destroy(&ast);
    return p;
}
static size_t peak_rss(void)
{
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS info;
    if (GetProcessMemoryInfo(GetCurrentProcess(), &info, sizeof(info))) return info.PeakWorkingSetSize;
    return 0;
#else
    struct rusage info;
    return getrusage(RUSAGE_SELF, &info) == 0 ? (size_t)info.ru_maxrss * 1024 : 0;
#endif
}
int main(int argc, char **argv)
{
    Program *p = NULL;
    double total = 0, prepare = 0, execute = 0;
    int i, iterations, jit;
    if (argc != 5) return 1;
    iterations = atoi(argv[3]); jit = atoi(argv[4]);
    if (iterations < 1 || iterations > 10000) return 1;
    g_file = argv[2];
    set_binary_mode(stdout); set_binary_mode(stdin);
    if (!strcmp(argv[1], "vm")) p = load_bfc(argv[2]);
    else if (!strcmp(argv[1], "save")) p = compile_file(argv[2]);
    else if (strcmp(argv[1], "compile") && strcmp(argv[1], "load")) return 1;
    for (i = 0; i < iterations; i++) {
        double start = now_seconds();
        if (!strcmp(argv[1], "vm")) {
            (void)vm_run(p, DEFAULT_TAPE, 0, 0, 0, jit);
            prepare += bfpp_prepare_seconds; execute += bfpp_execute_seconds;
        } else if (!strcmp(argv[1], "save")) {
            size_t n = strlen(argv[2]);
            char *out = xmalloc(n + 13);
            memcpy(out, argv[2], n); memcpy(out + n, ".measure.bfc", 13);
            save_bfc(p, out); free(out);
        } else {
            Program *next = !strcmp(argv[1], "load") ? load_bfc(argv[2]) : compile_file(argv[2]);
            program_destroy(next);
        }
        total += now_seconds() - start;
    }
    program_destroy(p);
    fprintf(stderr, "{\"total_ms\":%.9f,\"prepare_ms\":%.9f,\"execute_ms\":%.9f,\"peak_rss_bytes\":%zu}\n",
            total * 1000 / iterations, prepare * 1000 / iterations,
            execute * 1000 / iterations, peak_rss());
    return 0;
}
