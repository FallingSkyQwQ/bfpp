#include "bfpp/compiler.h"
#include "bfpp/parser.h"
#include "bfpp/source.h"
#include "bfpp/platform.h"
#include "bfpp/vm.h"
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

static Program *compile_file(const char *path, int opt)
{
    char *src;
    Lexer L;
    Parser P;
    StmtVec prog;
    Program *cg;

    g_file = path;
    src = read_source(path);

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
    lexer_destroy(&L);
    ast_destroy(&prog);
    return cg;
}

static void usage(FILE *out)
{
    fprintf(out, "bfpp %s - Brainfuck++ compiler and bytecode VM\n\n",
            BFPP_VERSION);
    fputs("usage:\n"
          "  bfpp [run] <file.bfpp|-> [-t] [--tape N] [--max-steps N] [-O0] [--stats] [--no-jit]\n"
          "  bfpp check <file.bfpp|-> [-O0] [--stats]\n"
          "  bfpp build <file.bfpp|-> [-o out.bfc|-] [-O0] [--stats]\n"
          "  bfpp exec <file.bfc> [-t] [--tape N] [--max-steps N] [--stats] [--no-jit]\n"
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
          "  --jit         enable x86-64 JIT (default; VM fallback)\n"
          "  --no-jit      use the bytecode interpreter\n"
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
    int tapeSize = DEFAULT_TAPE, trace = 0, opt = 1, stats = 0, jit = 1;
    int i, first = 1, positional = 0, runtimeOpts = 0;
    long long maxSteps = 0;
    Program *cg;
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
        } else if (!positional && !strcmp(a, "--jit")) {
            jit = 1;
            runtimeOpts = 1;
        } else if (!positional && !strcmp(a, "--no-jit")) {
            jit = 0;
            runtimeOpts = 1;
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
        set_binary_mode(stdin);
        set_binary_mode(stdout);
        start = stats ? now_seconds() : 0;
        steps = vm_run(cg, tapeSize, trace, maxSteps, stats, jit);
        if (stats)
            fprintf(stderr, "stats: run_ms=%.3f steps=%lld\n",
                    (now_seconds() - start) * 1000, steps);
    }
    program_destroy(cg);
    return 0;
}
