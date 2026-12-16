#include "bfpp/bytecode.h"
#include "bfpp/platform.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

const char *op_name(int op)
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

static void encode_u32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16); p[3] = (unsigned char)(v >> 24);
}

void save_bfc(Program *cg, const char *path)
{
    FILE *f = !strcmp(path, "-") ? stdout : fopen(path, "wb");
    int i, failed;
    if (f == stdout) set_binary_mode(stdout);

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

    {
        unsigned char block[13 * 2048];
        for (i = 0; i < cg->ncode;) {
            int j, n = cg->ncode - i;
            if (n > 2048) n = 2048;
            for (j = 0; j < n; j++) {
                Insn *in = &cg->code[i + j];
                unsigned char *p = block + 13 * j;
                p[0] = in->op;
                encode_u32(p + 1, (uint32_t)in->a);
                encode_u32(p + 5, (uint32_t)in->b);
                encode_u32(p + 9, (uint32_t)in->line);
            }
            (void)fwrite(block, 13, (size_t)n, f);
            i += n;
        }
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
    unsigned char data[32768];
    size_t pos, length;
} Reader;

static int rd_bytes(Reader *r, void *buf, size_t n)
{
    unsigned char *out = buf;
    while (n) {
        size_t available = r->length - r->pos;
        if (!available) {
            r->length = fread(r->data, 1, sizeof(r->data), r->f);
            r->pos = 0;
            available = r->length;
            if (!available) {
                fprintf(stderr, "bfpp: '%s' is truncated or invalid\n", r->path);
                exit(1);
            }
        }
        if (available > n) available = n;
        memcpy(out, r->data + r->pos, available);
        out += available; r->pos += available; n -= available;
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

static void decode_insn(const unsigned char *p, Insn *in)
{
    in->op = p[0];
    in->a = (int32_t)((uint32_t)p[1] | ((uint32_t)p[2] << 8) |
                      ((uint32_t)p[3] << 16) | ((uint32_t)p[4] << 24));
    in->b = (int32_t)((uint32_t)p[5] | ((uint32_t)p[6] << 8) |
                      ((uint32_t)p[7] << 16) | ((uint32_t)p[8] << 24));
    in->line = (int32_t)((uint32_t)p[9] | ((uint32_t)p[10] << 8) |
                         ((uint32_t)p[11] << 16) | ((uint32_t)p[12] << 24));
}

/* Decode straight from the read buffer when a full record is available; this
 * avoids four library calls per instruction on large bytecode files. */
static void rd_insn(Reader *r, Insn *in)
{
    if (r->length - r->pos >= 13) {
        decode_insn(r->data + r->pos, in);
        r->pos += 13;
    } else {
        unsigned char record[13];
        rd_bytes(r, record, 13);
        decode_insn(record, in);
    }
}

static void invalid_bfc(const char *path, const char *detail)
{
    fprintf(stderr, "bfpp: '%s' has invalid bytecode: %s\n", path, detail);
    exit(1);
}

static void validate_bfc(Program *cg, const char *path)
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

Program *load_bfc(const char *path)
{
    Reader r;
    char magic[4];
    unsigned ver;
    uint32_t globalSize, nfuncs, ncode, i;
    Program *cg;

    r.f = fopen(path, "rb");
    r.path = path;
    r.pos = r.length = 0;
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
        r.pos = r.length = 0;
    }

    cg = xcalloc(1, sizeof(*cg));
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
    cg->code = xmalloc(ncode ? ncode * sizeof(Insn) : sizeof(Insn));
    for (i = 0; i < ncode; i++) {
        Insn *in = &cg->code[i];
        rd_insn(&r, in);
        if (in->op >= OP__COUNT) {
            fprintf(stderr, "bfpp: '%s' has unknown opcode %u\n", path, in->op);
            fclose(r.f);
            exit(1);
        }
    }

    if (r.pos != r.length || fgetc(r.f) != EOF || ferror(r.f))
        invalid_bfc(path, "trailing data or read error");
    fclose(r.f);
    validate_bfc(cg, path);
    return cg;
}

void disassemble(Program *cg)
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

int is_bfc_file(const char *path)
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

void program_destroy(Program *program)
{
    int i;
    if (!program) return;
    for (i = 0; i < program->nfuncs; i++) free(program->funcs[i].name);
    free(program->funcs);
    free(program->code);
    free(program);
}
