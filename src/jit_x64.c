#include "internal/jit.h"
#include "internal/jit_memory.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>

int jit_supported(int op)
{
    return op == OP_PUSH || op == OP_DUP || op == OP_POP ||
           op == OP_LOADG || op == OP_STOREG || op == OP_LOADL || op == OP_STOREL ||
           (op >= OP_VADD && op <= OP_CGE && op != OP_VDIV && op != OP_VMOD) ||
           op == OP_JMP || op == OP_JZ || op == OP_JNZ;
}

void jit_destroy(JitProgram *p)
{
    if (p->memory) jit_memory_free(p->memory, p->bytes);
    free(p->labels);
    free(p->entries);
    memset(p, 0, sizeof(*p));
}

#if BFPP_JIT_X64
/* Leaf ABI: only volatile registers; r10=VM, r8=vars, r9=vstk, r11d=sp.
 * No native calls or native stack frames, including recursive BF++ code. */
typedef struct {
    unsigned char *v;
    size_t n, cap;
    int failed, oom;
    size_t *patches;
    int *targets;
    int npatches, patchcap;
} JitBuffer;

static void jit_bytes(JitBuffer *b, const unsigned char *v, size_t n)
{
    size_t cap;
    if (b->failed) return;
    if (n > JIT_MAX_BYTES - b->n) { b->failed = 1; return; }
    if (b->n + n > b->cap) {
        cap = b->cap ? b->cap * 2 : 4096;
        while (cap < b->n + n) cap *= 2;
        if (cap > JIT_MAX_BYTES) cap = JIT_MAX_BYTES;
        unsigned char *next = realloc(b->v, cap);
        if (!next) { b->failed = b->oom = 1; return; }
        b->v = next;
        b->cap = cap;
    }
    memcpy(b->v + b->n, v, n);
    b->n += n;
}

#define JIT_BYTES(b, ...) do { \
    const unsigned char bytes_[] = { __VA_ARGS__ }; \
    jit_bytes((b), bytes_, sizeof(bytes_)); \
} while (0)

static void jit_u32(JitBuffer *b, uint32_t value)
{
    unsigned char v[4] = { (unsigned char)value, (unsigned char)(value >> 8),
                          (unsigned char)(value >> 16), (unsigned char)(value >> 24) };
    jit_bytes(b, v, sizeof(v));
}

static void jit_patch(JitBuffer *b, size_t at, size_t target)
{
    int64_t delta = (int64_t)target - (int64_t)at - 4;
    uint32_t value;
    int i;
    if (b->failed) return;
    if (at + 4 > b->n || delta < INT32_MIN || delta > INT32_MAX) {
        b->failed = 1;
        return;
    }
    value = (uint32_t)(int32_t)delta;
    for (i = 0; i < 4; i++) b->v[at + (size_t)i] = (unsigned char)(value >> (i * 8));
}

static void jit_branch(JitBuffer *b, int condition, int target)
{
    if (condition) JIT_BYTES(b, 0x0f, condition);
    else JIT_BYTES(b, 0xe9);
    if (b->npatches == b->patchcap) {
        int cap = b->patchcap ? b->patchcap * 2 : 64;
        size_t *patches = malloc((size_t)cap * sizeof(size_t));
        int *targets = malloc((size_t)cap * sizeof(int));
        if (!patches || !targets) {
            free(patches); free(targets);
            b->failed = b->oom = 1;
            return;
        }
        if (b->npatches) {
            memcpy(patches, b->patches, (size_t)b->npatches * sizeof(size_t));
            memcpy(targets, b->targets, (size_t)b->npatches * sizeof(int));
        }
        free(b->patches); free(b->targets);
        b->patches = patches; b->targets = targets; b->patchcap = cap;
    }
    b->patches[b->npatches] = b->n;
    b->targets[b->npatches++] = target;
    jit_u32(b, 0);
}

static void jit_return(JitBuffer *b, int pc)
{
    JIT_BYTES(b, 0x45, 0x89, 0x9a); jit_u32(b, (uint32_t)offsetof(VM, sp));
    JIT_BYTES(b, 0xb8); jit_u32(b, (uint32_t)pc);
    JIT_BYTES(b, 0xc3);
}

static void jit_guard(JitBuffer *b, int success, int pc, int error)
{
    size_t at;
    JIT_BYTES(b, 0x0f, success); at = b->n; jit_u32(b, 0);
    JIT_BYTES(b, 0x41, 0xc7, 0x82); jit_u32(b, (uint32_t)offsetof(VM, jitError));
    jit_u32(b, (uint32_t)error);
    jit_return(b, -pc - 1);
    jit_patch(b, at, b->n);
}

static void jit_underflow(JitBuffer *b, int pc, int n)
{
    JIT_BYTES(b, 0x41, 0x83, 0xfb, n); /* cmp r11d,n; jae */
    jit_guard(b, 0x83, pc, 1);
}

static void jit_overflow(JitBuffer *b, int pc)
{
    JIT_BYTES(b, 0x41, 0x81, 0xfb); jit_u32(b, MAX_VSTACK);
    jit_guard(b, 0x82, pc, 2);
}

static void jit_push_eax(JitBuffer *b)
{
    JIT_BYTES(b, 0x43, 0x89, 0x04, 0x99, 0x41, 0xff, 0xc3);
}

static void jit_pop_eax(JitBuffer *b)
{
    JIT_BYTES(b, 0x41, 0xff, 0xcb, 0x43, 0x8b, 0x04, 0x99);
}

static void jit_local_address(JitBuffer *b, Insn *in, int pc)
{
    JIT_BYTES(b, 0x41, 0x8b, 0x82); jit_u32(b, (uint32_t)offsetof(VM, fp));
    JIT_BYTES(b, 0x05); jit_u32(b, (uint32_t)in->a);
    JIT_BYTES(b, 0x3d); jit_u32(b, MAX_CELLS);
    jit_guard(b, 0x82, pc, 3);
}

static void jit_count(JitBuffer *b, int stats, int n)
{
    if (!stats) return;
    JIT_BYTES(b, 0x49, 0x83, 0x82); jit_u32(b, (uint32_t)offsetof(VM, jitSteps));
    JIT_BYTES(b, n);
}

/* Keep interior entry labels intact while bypassing a proven immediate
 * add/sub sequence. The original two PUSH overflow checks are retained. */
static int jit_fused(JitBuffer *b, Insn *code, int count, int pc, int stats)
{
    Insn *in = &code[pc];
    int local, store, width, delta;
    if (pc + 2 >= count || (in->op != OP_LOADG && in->op != OP_LOADL) ||
        in[1].op != OP_PUSH || (in[2].op != OP_VADD && in[2].op != OP_VSUB)) return 0;
    local = in->op == OP_LOADL;
    store = pc + 3 < count && in[3].a == in->a &&
            in[3].op == (local ? OP_STOREL : OP_STOREG);
    width = store ? 4 : 3;
    delta = in[1].a & 255;
    if (in[2].op == OP_VSUB) delta = -delta;
    jit_count(b, stats, width);
    if (local) jit_local_address(b, in, pc);
    jit_overflow(b, pc);
    JIT_BYTES(b, 0x41, 0x81, 0xfb); jit_u32(b, MAX_VSTACK - 1);
    jit_guard(b, 0x82, pc + 1, 2);
    if (store) {
        if (local) JIT_BYTES(b, 0x41, 0x80, 0x04, 0x00, (unsigned char)delta);
        else {
            JIT_BYTES(b, 0x41, 0x80, 0x80); jit_u32(b, (uint32_t)in->a);
            JIT_BYTES(b, (unsigned char)delta);
        }
    } else {
        if (local) JIT_BYTES(b, 0x41, 0x0f, 0xb6, 0x04, 0x00);
        else {
            JIT_BYTES(b, 0x41, 0x0f, 0xb6, 0x80); jit_u32(b, (uint32_t)in->a);
        }
        JIT_BYTES(b, 0x04, (unsigned char)delta);
        jit_push_eax(b);
    }
    jit_branch(b, 0, pc + width);
    return 1;
}

static void jit_instruction(JitBuffer *b, Insn *code, int count, int pc, int stats)
{
    Insn *in = &code[pc];
    int condition = 0;
    JIT_BYTES(b, 0xf3, 0x0f, 0x1e, 0xfa); /* ENDBR64: indirect-entry safe. */
    if (!jit_supported(in->op)) { jit_return(b, pc); return; }
    if (jit_fused(b, code, count, pc, stats)) return;
    jit_count(b, stats, 1);
    switch (in->op) {
    case OP_PUSH:
        jit_overflow(b, pc);
        JIT_BYTES(b, 0x43, 0xc7, 0x04, 0x99); jit_u32(b, (uint32_t)(in->a & 255));
        JIT_BYTES(b, 0x41, 0xff, 0xc3);
        break;
    case OP_DUP:
        jit_underflow(b, pc, 1); jit_overflow(b, pc);
        JIT_BYTES(b, 0x43, 0x8b, 0x44, 0x99, 0xfc);
        jit_push_eax(b);
        break;
    case OP_POP:
        jit_underflow(b, pc, 1);
        JIT_BYTES(b, 0x41, 0xff, 0xcb);
        break;
    case OP_LOADG:
        jit_overflow(b, pc);
        JIT_BYTES(b, 0x41, 0x0f, 0xb6, 0x80); jit_u32(b, (uint32_t)in->a);
        jit_push_eax(b);
        break;
    case OP_STOREG:
        jit_underflow(b, pc, 1); jit_pop_eax(b);
        JIT_BYTES(b, 0x41, 0x88, 0x80); jit_u32(b, (uint32_t)in->a);
        break;
    case OP_LOADL:
        jit_local_address(b, in, pc); jit_overflow(b, pc);
        JIT_BYTES(b, 0x41, 0x0f, 0xb6, 0x04, 0x00);
        jit_push_eax(b);
        break;
    case OP_STOREL:
        jit_underflow(b, pc, 1);
        JIT_BYTES(b, 0x41, 0xff, 0xcb, 0x43, 0x8b, 0x14, 0x99);
        jit_local_address(b, in, pc);
        JIT_BYTES(b, 0x41, 0x88, 0x14, 0x00);
        break;
    case OP_VNEG: case OP_VNOT:
        jit_underflow(b, pc, 1);
        JIT_BYTES(b, 0x43, 0x8b, 0x44, 0x99, 0xfc);
        if (in->op == OP_VNEG) JIT_BYTES(b, 0xf7, 0xd8, 0x25, 0xff, 0x00, 0x00, 0x00);
        else JIT_BYTES(b, 0x85, 0xc0, 0x0f, 0x94, 0xc0, 0x0f, 0xb6, 0xc0);
        JIT_BYTES(b, 0x43, 0x89, 0x44, 0x99, 0xfc);
        break;
    case OP_JMP:
        jit_branch(b, 0, in->a);
        break;
    case OP_JZ: case OP_JNZ:
        jit_underflow(b, pc, 1); jit_pop_eax(b);
        JIT_BYTES(b, 0x85, 0xc0);
        jit_branch(b, in->op == OP_JZ ? 0x84 : 0x85, in->a);
        break;
    default:
        jit_underflow(b, pc, 2);
        JIT_BYTES(b, 0x41, 0xff, 0xcb, 0x43, 0x8b, 0x14, 0x99,
                     0x43, 0x8b, 0x44, 0x99, 0xfc);
        switch (in->op) {
        case OP_VADD: JIT_BYTES(b, 0x01, 0xd0); break;
        case OP_VSUB: JIT_BYTES(b, 0x29, 0xd0); break;
        case OP_VMUL: JIT_BYTES(b, 0x0f, 0xaf, 0xc2); break;
        case OP_CEQ: condition = 0x94; break;
        case OP_CNE: condition = 0x95; break;
        case OP_CLT: condition = 0x92; break;
        case OP_CLE: condition = 0x96; break;
        case OP_CGT: condition = 0x97; break;
        case OP_CGE: condition = 0x93; break;
        default: b->failed = 1; return;
        }
        if (condition) JIT_BYTES(b, 0x39, 0xd0, 0x0f, condition, 0xc0, 0x0f, 0xb6, 0xc0);
        else JIT_BYTES(b, 0x25, 0xff, 0x00, 0x00, 0x00);
        JIT_BYTES(b, 0x43, 0x89, 0x44, 0x99, 0xfc);
        break;
    }
}
#endif

JitProgram jit_prepare(Program *cg, int stats)
{
    JitProgram p;
    memset(&p, 0, sizeof(p));
    p.reason = "unsupported-platform";
#if BFPP_JIT_X64
    JitBuffer b;
    int i, backward = 0, scalar = 0;
    if (cg->ncode > JIT_MAX_INSNS) { p.reason = "code-budget"; return p; }
    for (i = 0; i < cg->ncode; i++) {
        if (jit_supported(cg->code[i].op)) {
            p.emitted++;
            if (cg->code[i].op != OP_JMP && cg->code[i].op != OP_JZ && cg->code[i].op != OP_JNZ)
                scalar = 1;
        }
        if (cg->code[i].op == OP_JMP && cg->code[i].a <= i) backward = 1;
    }
    if (!scalar || (!backward && cg->ncode > 1024)) {
        p.reason = "no-hot-code";
        return p;
    }
    p.entries = malloc((size_t)cg->ncode);
    p.labels = malloc(((size_t)cg->ncode + 1) * sizeof(size_t));
    if (!p.entries || !p.labels) {
        jit_destroy(&p); p.reason = "allocation-failed"; return p;
    }
    /* Avoid a native/VM bridge for tiny post-call fragments that the VM's
     * own superinstructions already handle cheaply. Native jumps may still
     * flow through any supported instruction; this only gates VM entry. */
    {
        int span = 0, entries = 0;
        for (i = cg->ncode - 1; i >= 0; i--) {
            span = jit_supported(cg->code[i].op) ? span + 1 : 0;
            p.entries[i] = (unsigned char)(span >= 4);
            entries += p.entries[i] != 0;
        }
        if (!entries) { jit_destroy(&p); p.reason = "no-hot-code"; return p; }
    }
    memset(&b, 0, sizeof(b));
    JIT_BYTES(&b, 0xf3, 0x0f, 0x1e, 0xfa);
#ifdef _WIN32
    JIT_BYTES(&b, 0x49, 0x89, 0xca); /* mov r10,rcx */
#else
    JIT_BYTES(&b, 0x49, 0x89, 0xfa); /* mov r10,rdi */
#endif
    JIT_BYTES(&b, 0x4d, 0x8b, 0x82); jit_u32(&b, (uint32_t)offsetof(VM, vars));
    JIT_BYTES(&b, 0x4d, 0x8b, 0x8a); jit_u32(&b, (uint32_t)offsetof(VM, vstk));
    JIT_BYTES(&b, 0x45, 0x8b, 0x9a); jit_u32(&b, (uint32_t)offsetof(VM, sp));
#ifdef _WIN32
    JIT_BYTES(&b, 0xff, 0xe2); /* jmp rdx (entry) */
#else
    JIT_BYTES(&b, 0xff, 0xe6); /* jmp rsi (entry) */
#endif
    for (i = 0; i < cg->ncode && !b.failed; i++) {
        p.labels[i] = b.n;
        jit_instruction(&b, cg->code, cg->ncode, i, stats);
    }
    p.labels[cg->ncode] = b.n;
    jit_return(&b, cg->ncode); /* Invalid fallthrough still reaches the VM check. */
    for (i = 0; i < b.npatches && !b.failed; i++) {
        if (b.targets[i] < 0 || b.targets[i] > cg->ncode) b.failed = 1;
        else jit_patch(&b, b.patches[i], p.labels[b.targets[i]]);
    }
    p.reason = b.oom ? "allocation-failed" : "code-budget";
    if (!b.failed) {
        p.bytes = b.n;
        p.reason = "executable-memory-unavailable";
        p.memory = jit_memory_create(b.v, p.bytes);
        p.active = p.memory != NULL;
    }
    free(b.v); free(b.patches); free(b.targets);
    if (p.active) {
        _Static_assert(sizeof(p.enter) == sizeof(p.memory), "x64 JIT pointer size");
        memcpy(&p.enter, &p.memory, sizeof(p.enter));
        p.reason = "active";
    } else {
        const char *reason = p.reason;
        jit_destroy(&p);
        p.reason = reason;
    }
#else
    (void)cg; (void)stats;
#endif
    return p;
}
