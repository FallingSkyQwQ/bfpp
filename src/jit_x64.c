#include "internal/jit.h"
#include "internal/jit_memory.h"
#include "internal/execution.h"
#include <limits.h>
#include "internal/optional_alloc.h"
#include <stdlib.h>
#include <string.h>

int jit_supported(int op)
{
    return op == OP_PUSH || op == OP_DUP || op == OP_POP ||
           (op >= OP_LOADG && op <= OP_CGE) ||
           op == OP_TADD || op == OP_TSHIFT || op == OP_TSET || op == OP_TMULADD || op == OP_TJZ ||
           op == OP_JMP || op == OP_JZ || op == OP_JNZ || op == OP_CALL || op == OP_RET;
}

void jit_destroy(JitProgram *p)
{
    if (p->memory) jit_memory_free(p->memory, p->bytes);
    free(p->labels);
    free(p->entries);
    free(p->targets);
    memset(p, 0, sizeof(*p));
}

#if BFPP_JIT_X64
/* Large frames use the VM's optimized libc memset. A generated scalar/vector
 * clear is slower for these calls; their bodies and returns may still be native. */
static int jit_can_emit(Program *p, int pc)
{
    Insn *in = &p->code[pc];
    if (!jit_supported(in->op)) return 0;
    if (in->op == OP_CALL) {
        Func *f = &p->funcs[in->a];
        if (f->frameSize - f->argc >= 256) return 0;
    }
    return 1;
}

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
        unsigned char *next = optional_realloc(b->v, cap);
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
        size_t *patches = optional_malloc((size_t)cap * sizeof(size_t));
        int *targets = optional_malloc((size_t)cap * sizeof(int));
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
    JIT_BYTES(b, 0x49, 0x81, 0x82); jit_u32(b, (uint32_t)offsetof(VM, jitSteps));
    jit_u32(b, (uint32_t)n);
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

/* A block keeps its top value in eax and its entry sp in r11d. Guards run
 * before any mutation; a failed whole-block proof resumes the original VM.
 * Interior labels are still generated independently for arbitrary v1 jumps. */
static int block_op(int op)
{
    return op == OP_PUSH || op == OP_DUP || op == OP_POP ||
           op == OP_LOADG || op == OP_STOREG || op == OP_LOADL || op == OP_STOREL ||
           (op >= OP_VADD && op <= OP_CGE && op != OP_VDIV && op != OP_VMOD) ||
           op == OP_JMP || op == OP_JZ || op == OP_JNZ;
}
/* Array indexing joins blocks when its static extent is provably in range,
 * so the runtime check reduces to the index bound alone. */
static int block_insn(Program *p, int i)
{
    int op = p->code[i].op;
    if (op == OP_LOADGIDX || op == OP_STOREGIDX || op == OP_LOADLIDX || op == OP_STORELIDX) {
        int64_t extent = (int64_t)p->code[i].a + (int64_t)p->code[i].b;
        return p->code[i].a >= 0 && p->code[i].b > 0 && extent <= MAX_CELLS;
    }
    return block_op(op);
}
static int leaf_op(int op)
{
    return op == OP_PUSH || op == OP_LOADG || op == OP_LOADL;
}
/* [load/imm, load/imm, compare, JZ/JNZ] leaves no value behind and branches
 * directly on the compare flags, skipping the boolean round trip. */
static int compare_branch(Insn *in)
{
    return leaf_op(in[0].op) && leaf_op(in[1].op) &&
           in[2].op >= OP_CEQ && in[2].op <= OP_CGE &&
           (in[3].op == OP_JZ || in[3].op == OP_JNZ);
}
static int branch_condition(int compare, int taken)
{
    switch (compare) {
    case OP_CEQ: return taken ? 0x84 : 0x85;
    case OP_CNE: return taken ? 0x85 : 0x84;
    case OP_CLT: return taken ? 0x8c : 0x8d;
    case OP_CLE: return taken ? 0x8e : 0x8f;
    case OP_CGT: return taken ? 0x8f : 0x8e;
    default:     return taken ? 0x8d : 0x8c; /* OP_CGE */
    }
}
static void block_stack(JitBuffer *b, int store, int depth)
{
    JIT_BYTES(b, 0x43, store ? 0x89 : 0x8b, 0x84, 0x99);
    jit_u32(b, (uint32_t)((depth - 1) * 4));
}
static void block_local(JitBuffer *b, Insn *in, int pc)
{
    JIT_BYTES(b, 0x41, 0x8b, 0x8a); jit_u32(b, (uint32_t)offsetof(VM, fp));
    JIT_BYTES(b, 0x81, 0xc1); jit_u32(b, (uint32_t)in->a);
    JIT_BYTES(b, 0x81, 0xf9); jit_u32(b, MAX_CELLS);
    jit_guard(b, 0x82, pc, 3);
}
static void block_binary(JitBuffer *b, int op)
{
    int condition = 0;
    switch (op) {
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
    else JIT_BYTES(b, 0x0f, 0xb6, 0xc0);
}
/* Load one operand into eax, reusing a value forwarded by the previous
 * in-block store when it provably still matches. */
static void block_load_eax(JitBuffer *b, Insn *in, int pc, int fwdKind, int fwdA)
{
    if (in->op == OP_PUSH) { JIT_BYTES(b, 0xb8); jit_u32(b, (uint32_t)(in->a & 255)); return; }
    if (in->op == OP_LOADG) {
        if (fwdKind == 1 && fwdA == in->a) return;
        JIT_BYTES(b, 0x41, 0x0f, 0xb6, 0x80); jit_u32(b, (uint32_t)in->a);
        return;
    }
    if (fwdKind == 2 && fwdA == in->a) return;
    JIT_BYTES(b, 0x41, 0x8b, 0x8a); jit_u32(b, (uint32_t)offsetof(VM, fp));
    JIT_BYTES(b, 0x81, 0xc1); jit_u32(b, (uint32_t)in->a);
    JIT_BYTES(b, 0x81, 0xf9); jit_u32(b, MAX_CELLS);
    jit_guard(b, 0x82, pc, 3);
    JIT_BYTES(b, 0x41, 0x0f, 0xb6, 0x04, 0x08);
}
static void block_compare(JitBuffer *b, Insn *in, int pc, int fwdKind, int fwdA, int stats)
{
    block_load_eax(b, &in[0], pc, fwdKind, fwdA);
    if (in[1].op == OP_PUSH) { JIT_BYTES(b, 0x3d); jit_u32(b, (uint32_t)(in[1].a & 255)); }
    else if (in[1].op == OP_LOADG) {
        JIT_BYTES(b, 0x41, 0x0f, 0xb6, 0x90); jit_u32(b, (uint32_t)in[1].a);
        JIT_BYTES(b, 0x39, 0xd0);
    } else {
        JIT_BYTES(b, 0x41, 0x8b, 0x92); jit_u32(b, (uint32_t)offsetof(VM, fp));
        JIT_BYTES(b, 0x81, 0xc2); jit_u32(b, (uint32_t)in[1].a);
        JIT_BYTES(b, 0x81, 0xfa); jit_u32(b, MAX_CELLS);
        jit_guard(b, 0x82, pc, 3);
        JIT_BYTES(b, 0x41, 0x0f, 0xb6, 0x14, 0x10);
        JIT_BYTES(b, 0x39, 0xd0);
    }
    jit_count(b, stats, 4);
    jit_branch(b, branch_condition(in[2].op, in[3].op == OP_JNZ), in[3].a);
}
/* Shallow expression trees evaluate straight into registers: leaves load
 * into the target register and fold immediates into the combining op. */
#define TREE_MAX 5
typedef struct { int op, a, l, r; } TNode;
static int tree_match(Insn *code, int i, int end, TNode nodes[TREE_MAX], int *tlen, int *store)
{
    int stack[TREE_MAX], ns = 0, nn = 0, j = i;
    while (j < end && j - i < TREE_MAX) {
        int op = code[j].op;
        if (leaf_op(op)) {
            if (nn >= TREE_MAX) return 0;
            nodes[nn].op = op; nodes[nn].a = code[j].a;
            nodes[nn].l = nodes[nn].r = -1;
            stack[ns++] = nn++;
        } else if ((op >= OP_VADD && op <= OP_VMUL) || (op >= OP_CEQ && op <= OP_CGE)) {
            int l, r;
            if (ns < 2 || nn >= TREE_MAX) return 0;
            r = stack[--ns]; l = stack[--ns];
            nodes[nn].op = op; nodes[nn].a = 0;
            nodes[nn].l = l; nodes[nn].r = r;
            stack[ns++] = nn++;
        } else break;
        j++;
    }
    if (ns != 1 || j - i < 3) return 0;
    *tlen = j - i;
    *store = 0;
    if (j < end && (code[j].op == OP_STOREG || code[j].op == OP_STOREL)) *store = 1;
    return 1;
}
/* Register slots used by tree evaluation: eax, edx, ecx. Inner nodes only
 * target eax or edx; ecx holds at most a right-most leaf. */
static int other_reg(int reg)
{
    return reg == 0 ? 1 : 2;
}
static int tree_eval(JitBuffer *b, TNode *nodes, int idx, int reg, int pc, int fwdKind, int fwdA);

static int tree_leaf(JitBuffer *b, TNode *n, int reg, int pc, int fwdKind, int fwdA)
{
    if (n->op == OP_PUSH) {
        JIT_BYTES(b, reg == 0 ? 0xb8 : reg == 1 ? 0xba : 0xb9);
        jit_u32(b, (uint32_t)(n->a & 255));
    } else if (n->op == OP_LOADG) {
        if (reg == 0) { JIT_BYTES(b, 0x41, 0x0f, 0xb6, 0x80); jit_u32(b, (uint32_t)n->a); }
        else if (reg == 1) { JIT_BYTES(b, 0x41, 0x0f, 0xb6, 0x90); jit_u32(b, (uint32_t)n->a); }
        else { JIT_BYTES(b, 0x41, 0x0f, 0xb6, 0x88); jit_u32(b, (uint32_t)n->a); }
    } else { /* OP_LOADL: fp-relative; needs ecx as the address register */
        if (reg != 0 && reg != 1) return 0;
        if (reg == 0) {
            if (fwdKind == 2 && fwdA == n->a) return 1;
            block_local(b, n, pc);
            JIT_BYTES(b, 0x41, 0x0f, 0xb6, 0x04, 0x08); /* movzx eax,[r8+rcx] */
        } else {
            JIT_BYTES(b, 0x41, 0x8b, 0x8a); jit_u32(b, (uint32_t)offsetof(VM, fp));
            JIT_BYTES(b, 0x81, 0xc1); jit_u32(b, (uint32_t)n->a);
            JIT_BYTES(b, 0x81, 0xf9); jit_u32(b, MAX_CELLS);
            jit_guard(b, 0x82, pc, 3);
            JIT_BYTES(b, 0x41, 0x0f, 0xb6, 0x14, 0x08); /* movzx edx,[r8+rcx] */
        }
    }
    return 1;
}
static int tree_eval(JitBuffer *b, TNode *nodes, int idx, int reg, int pc, int fwdKind, int fwdA)
{
    TNode *n = &nodes[idx];
    int other, condition = 0, immfold;
    if (n->l < 0) return tree_leaf(b, n, reg, pc, fwdKind, fwdA);
    if (reg == 2) return 0; /* inner nodes stay in eax/edx */
    if (!tree_eval(b, nodes, n->l, reg, pc, fwdKind, fwdA)) return 0;
    other = other_reg(reg);
    immfold = nodes[n->r].l < 0 && nodes[n->r].op == OP_PUSH;
    if (immfold) {
        unsigned char imm = (unsigned char)(nodes[n->r].a & 255);
        switch (n->op) {
        case OP_VADD: JIT_BYTES(b, 0x83, reg == 0 ? 0xc0 : 0xc2, imm); break;
        case OP_VSUB: JIT_BYTES(b, 0x83, reg == 0 ? 0xe8 : 0xea, imm); break;
        case OP_VMUL: JIT_BYTES(b, 0x6b, reg == 0 ? 0xc0 : 0xd2, imm); break;
        default:
            if (reg == 0) { JIT_BYTES(b, 0x3d); jit_u32(b, (unsigned)imm); }
            else { JIT_BYTES(b, 0x81, 0xfa); jit_u32(b, (unsigned)imm); }
            break;
        }
    } else {
        if (!tree_eval(b, nodes, n->r, other, pc, 0, 0)) return 0;
        switch (n->op) {
        case OP_VADD: JIT_BYTES(b, 0x01, reg == 0 ? 0xd0 : 0xca); break;
        case OP_VSUB: JIT_BYTES(b, 0x29, reg == 0 ? 0xd0 : 0xca); break;
        case OP_VMUL: JIT_BYTES(b, 0x0f, 0xaf, reg == 0 ? 0xc2 : 0xca); break;
        default: break; /* compares emit cmp below */
        }
    }
    switch (n->op) {
    case OP_CEQ: condition = 0x94; break;
    case OP_CNE: condition = 0x95; break;
    case OP_CLT: condition = 0x9c; break;
    case OP_CLE: condition = 0x9e; break;
    case OP_CGT: condition = 0x9f; break;
    case OP_CGE: condition = 0x9d; break;
    }
    if (condition) {
        if (!immfold) JIT_BYTES(b, 0x39, reg == 0 ? 0xd0 : 0xca);
        JIT_BYTES(b, 0x0f, condition, reg == 0 ? 0xc0 : 0xc2);
    }
    JIT_BYTES(b, 0x0f, 0xb6, reg == 0 ? 0xc0 : 0xd2);
    return 1;
}
/* In-block emission state: depth is the net stack delta since entry, cached
 * marks the top value held in eax, and fwd* forward the value most recently
 * stored to vars so the matching reload (or rotated loop check) is free. */
typedef struct {
    JitBuffer *b;
    Program *p;
    int stats;
    int depth, cached, fwdKind, fwdA, pending;
} Emit;

static int tree_check(TNode *nodes, int idx, int reg)
{
    TNode *n = &nodes[idx];
    if (n->l < 0) return n->op != OP_LOADL || reg == 0 || reg == 1;
    if (reg == 2) return 0;
    return tree_check(nodes, n->l, reg) && tree_check(nodes, n->r, other_reg(reg));
}

static void emit_array_load(Emit *e, Insn *in, int i)
{
    JitBuffer *b = e->b;
    if (!e->cached) block_stack(b, 0, e->depth);        /* index -> eax */
    JIT_BYTES(b, 0x3d); jit_u32(b, (uint32_t)in->b);     /* cmp eax, size */
    jit_guard(b, 0x82, i, 0);
    if (in->op == OP_LOADGIDX) {
        JIT_BYTES(b, 0x41, 0x0f, 0xb6, 0x84, 0x00); jit_u32(b, (uint32_t)in->a);
    } else {
        JIT_BYTES(b, 0x41, 0x8b, 0x92); jit_u32(b, (uint32_t)offsetof(VM, fp));
        JIT_BYTES(b, 0x81, 0xc2); jit_u32(b, (uint32_t)in->a);
        JIT_BYTES(b, 0x01, 0xc2);                        /* add edx, eax */
        JIT_BYTES(b, 0x81, 0xfa); jit_u32(b, MAX_CELLS);
        jit_guard(b, 0x82, i, 3);
        JIT_BYTES(b, 0x41, 0x0f, 0xb6, 0x04, 0x10);      /* movzx eax,[r8+rdx] */
    }
    e->cached = 1;
}
static void emit_array_store(Emit *e, Insn *in, int i)
{
    JitBuffer *b = e->b;
    if (!e->cached) block_stack(b, 0, e->depth);         /* value -> eax */
    JIT_BYTES(b, 0x43, 0x8b, 0x94, 0x99); jit_u32(b, (uint32_t)((e->depth - 2) * 4)); /* index -> edx */
    JIT_BYTES(b, 0x3d); jit_u32(b, (uint32_t)in->b);     /* cmp edx, size */
    jit_guard(b, 0x82, i, 0);
    if (in->op == OP_STOREGIDX) {
        JIT_BYTES(b, 0x41, 0x88, 0x84, 0x10); jit_u32(b, (uint32_t)in->a);
    } else {
        JIT_BYTES(b, 0x41, 0x03, 0x92); jit_u32(b, (uint32_t)offsetof(VM, fp));
        JIT_BYTES(b, 0x81, 0xc2); jit_u32(b, (uint32_t)in->a);
        JIT_BYTES(b, 0x81, 0xfa); jit_u32(b, MAX_CELLS);
        jit_guard(b, 0x82, i, 3);
        JIT_BYTES(b, 0x41, 0x88, 0x04, 0x10);            /* mov [r8+rdx],al */
    }
    e->depth -= 2;
    e->cached = 0;
    e->fwdKind = 0;
}

/* Emit the block insns in [from, to); terminator jumps are handled by the
 * caller. keepTail lets the final simple store keep its value in eax for the
 * rotated loop check that follows. */
static void emit_range(Emit *e, int from, int to, int keepTail)
{
    JitBuffer *b = e->b;
    Insn *code = e->p->code;
    int i;
    for (i = from; i < to; i++) {
        Insn *in = &code[i];
        int op = in->op;
        int fwdK = e->fwdKind, fwdA = e->fwdA;
        e->fwdKind = 0;
        if (i + 3 < to && compare_branch(in)) {
            if (e->cached) block_stack(b, 1, e->depth);
            jit_count(b, e->stats, e->pending);
            e->pending = 0;
            block_compare(b, in, i, fwdK, fwdA, e->stats);
            i += 3;
            continue;
        }
        {
            TNode nodes[TREE_MAX];
            int tlen = 0, store = 0, nn = 0;
            if (i + 2 < to && tree_match(code, i, to, nodes, &tlen, &store, &nn) &&
                tree_check(nodes, nn - 1, 0)) {
                int storeOp = store ? code[i + tlen].op : 0;
                int storeA = store ? code[i + tlen].a : 0;
                int simple = store && tlen == 3 &&
                             (nodes[2].op == OP_VADD || nodes[2].op == OP_VSUB) &&
                             nodes[1].op == OP_PUSH && nodes[0].a == storeA &&
                             ((nodes[0].op == OP_LOADG && storeOp == OP_STOREG) ||
                              (nodes[0].op == OP_LOADL && storeOp == OP_STOREL));
                if (simple) {
                    int consumer = keepTail ||
                        (i + 4 < to && (code[i + 4].op == OP_LOADG || code[i + 4].op == OP_LOADL) &&
                         code[i + 4].a == storeA);
                    if (consumer) {
                        if (e->cached) block_stack(b, 1, e->depth);
                        if (nodes[0].op == OP_LOADG) {
                            if (!(fwdK == 1 && fwdA == storeA)) {
                                JIT_BYTES(b, 0x41, 0x0f, 0xb6, 0x80); jit_u32(b, (uint32_t)storeA);
                            }
                            JIT_BYTES(b, nodes[2].op == OP_VSUB ? 0x83 : 0x83,
                                      nodes[2].op == OP_VSUB ? 0xe8 : 0xc0,
                                      (unsigned char)(nodes[1].a & 255));
                            JIT_BYTES(b, 0x41, 0x88, 0x80); jit_u32(b, (uint32_t)storeA);
                            e->fwdKind = 1;
                        } else {
                            if (!(fwdK == 2 && fwdA == storeA)) {
                                block_local(b, in, i);
                                JIT_BYTES(b, 0x41, 0x0f, 0xb6, 0x04, 0x08);
                            }
                            JIT_BYTES(b, 0x83, nodes[2].op == OP_VSUB ? 0xe8 : 0xc0,
                                      (unsigned char)(nodes[1].a & 255));
                            block_local(b, &code[i + tlen], i);
                            JIT_BYTES(b, 0x41, 0x88, 0x04, 0x08);
                            e->fwdKind = 2;
                        }
                        e->fwdA = storeA;
                    } else {
                        int delta = nodes[1].a & 255;
                        if (nodes[2].op == OP_VSUB) delta = -delta;
                        if (storeOp == OP_STOREL) {
                            block_local(b, in, i);
                            JIT_BYTES(b, 0x41, 0x80, 0x04, 0x08, (unsigned char)delta);
                        } else {
                            JIT_BYTES(b, 0x41, 0x80, 0x80); jit_u32(b, (uint32_t)storeA);
                            JIT_BYTES(b, (unsigned char)delta);
                        }
                    }
                    e->pending += 4;
                    i += 3;
                    continue;
                }
                if (e->cached) block_stack(b, 1, e->depth);
                tree_eval(b, nodes, nn - 1, 0, i, fwdK, fwdA);
                if (store) {
                    if (storeOp == OP_STOREG) {
                        JIT_BYTES(b, 0x41, 0x88, 0x80); jit_u32(b, (uint32_t)storeA);
                        e->fwdKind = 1;
                    } else {
                        block_local(b, &code[i + tlen], i);
                        JIT_BYTES(b, 0x41, 0x88, 0x04, 0x08);
                        e->fwdKind = 2;
                    }
                    e->fwdA = storeA;
                } else { e->cached = 1; e->depth++; }
                e->pending += tlen + store;
                i += tlen + store - 1;
                continue;
            }
        }
        if (op == OP_PUSH || op == OP_LOADG || op == OP_LOADL || op == OP_DUP) {
            if (e->cached) block_stack(b, 1, e->depth);
            if (op == OP_PUSH) { JIT_BYTES(b, 0xb8); jit_u32(b, (uint32_t)(in->a & 255)); }
            else if (op == OP_LOADG) {
                if (!(fwdK == 1 && fwdA == in->a)) {
                    JIT_BYTES(b, 0x41, 0x0f, 0xb6, 0x80); jit_u32(b, (uint32_t)in->a);
                }
            } else if (op == OP_LOADL) {
                if (!(fwdK == 2 && fwdA == in->a)) {
                    block_local(b, in, i);
                    JIT_BYTES(b, 0x41, 0x0f, 0xb6, 0x04, 0x08);
                }
            } else if (!e->cached) block_stack(b, 0, e->depth);
            e->depth++; e->cached = 1; e->pending++;
        } else if (op == OP_POP) { e->depth--; e->cached = 0; e->pending++; }
        else if (op == OP_STOREG || op == OP_STOREL) {
            if (!e->cached) block_stack(b, 0, e->depth);
            if (op == OP_STOREG) { JIT_BYTES(b, 0x41, 0x88, 0x80); jit_u32(b, (uint32_t)in->a); e->fwdKind = 1; }
            else { block_local(b, in, i); JIT_BYTES(b, 0x41, 0x88, 0x04, 0x08); e->fwdKind = 2; }
            e->fwdA = in->a;
            e->depth--; e->cached = 0; e->pending++;
        } else if (op == OP_LOADGIDX || op == OP_LOADLIDX) {
            emit_array_load(e, in, i);
            e->pending++;
        } else if (op == OP_STOREGIDX || op == OP_STORELIDX) {
            emit_array_store(e, in, i);
            e->pending++;
        } else if (execution_binary(op)) {
            if (!e->cached) block_stack(b, 0, e->depth);
            JIT_BYTES(b, 0x89, 0xc2);
            block_stack(b, 0, e->depth - 1);
            block_binary(b, op);
            e->depth--; e->cached = 1; e->pending++;
        } else if (op == OP_VNEG || op == OP_VNOT) {
            if (!e->cached) block_stack(b, 0, e->depth);
            if (op == OP_VNEG) JIT_BYTES(b, 0xf7, 0xd8, 0x0f, 0xb6, 0xc0);
            else JIT_BYTES(b, 0x85, 0xc0, 0x0f, 0x94, 0xc0, 0x0f, 0xb6, 0xc0);
            e->cached = 1; e->pending++;
        }
    }
}

static int jit_block(JitBuffer *b, Program *p, const unsigned char *heads, int pc, int stats)
{
    int end = pc, depth = 0, need = 0, peak = 0;
    Emit e;
    while (end < p->ncode && end - pc < 128 && (end == pc || !heads[end]) && block_insn(p, end)) {
        int op = p->code[end].op, required = 0, change = 0;
        if (op == OP_PUSH || op == OP_LOADG || op == OP_LOADL) change = 1;
        else if (op == OP_DUP) { required = 1; change = 1; }
        else if (op == OP_STOREG || op == OP_STOREL || op == OP_POP || op == OP_JZ || op == OP_JNZ) { required = 1; change = -1; }
        else if (op == OP_LOADGIDX || op == OP_LOADLIDX) required = 1;
        else if (op == OP_STOREGIDX || op == OP_STORELIDX) { required = 2; change = -2; }
        else if (execution_binary(op)) { required = 2; change = -1; }
        else if (op == OP_VNEG || op == OP_VNOT) required = 1;
        if (required - depth > need) need = required - depth;
        depth += change;
        if (depth > peak) peak = depth;
        end++;
        if (op == OP_JMP) break;
        if ((op == OP_JZ || op == OP_JNZ) &&
            !(end >= 4 && end - 4 >= pc && compare_branch(p->code + end - 4)))
            break;
    }
    if (end - pc < 4) return 0;
    if (need) {
        JIT_BYTES(b, 0x41, 0x81, 0xfb); jit_u32(b, (uint32_t)need);
        jit_guard(b, 0x83, pc, 0);
    }
    if (peak) {
        JIT_BYTES(b, 0x41, 0x81, 0xfb); jit_u32(b, (uint32_t)(MAX_VSTACK - peak + 1));
        jit_guard(b, 0x82, pc, 0);
    }
    e.b = b; e.p = p; e.stats = stats;
    e.depth = 0; e.cached = 0; e.fwdKind = 0; e.fwdA = 0; e.pending = 0;
    /* Self-loop rotation: [check; body; JMP back] becomes an entry copy
     * followed by a peeled [check; body; back] copy with no re-guarding.
     * A zero net stack delta keeps the peeled copy guard-free. */
    if (end - pc >= 6 && p->code[end - 1].op == OP_JMP && p->code[end - 1].a == pc &&
        depth == 0 && compare_branch(p->code + pc)) {
        size_t rotStart, at;
        int backTaken = p->code[pc + 3].op == OP_JZ;
        block_compare(b, p->code + pc, pc, 0, 0, stats);
        e.pending = 0;
        emit_range(&e, pc + 4, end - 1, 1);
        jit_count(b, stats, e.pending + 1);
        rotStart = b->n;
        block_compare(b, p->code + pc, pc, e.fwdKind, e.fwdA, stats);
        e.pending = 0; e.depth = 0; e.cached = 0; e.fwdKind = 0;
        emit_range(&e, pc + 4, end - 1, 1);
        jit_count(b, stats, e.pending + 1);
        JIT_BYTES(b, 0x0f, branch_condition(p->code[pc + 2].op, backTaken));
        at = b->n; jit_u32(b, 0);
        jit_patch(b, at, rotStart);
        return 1;
    }
    if (p->code[end - 1].op == OP_JMP || p->code[end - 1].op == OP_JZ || p->code[end - 1].op == OP_JNZ) {
        Insn *in = &p->code[end - 1];
        int op = in->op;
        emit_range(&e, pc, end - 1, 0);
        if (op != OP_JMP) {
            if (!e.cached) block_stack(b, 0, e.depth);
            e.depth--; e.cached = 0;
        }
        if (e.cached) block_stack(b, 1, e.depth);
        if (e.depth) { JIT_BYTES(b, 0x41, 0x81, 0xc3); jit_u32(b, (uint32_t)e.depth); }
        jit_count(b, stats, e.pending + 1);
        if (op == OP_JMP) jit_branch(b, 0, in->a);
        else {
            JIT_BYTES(b, 0x85, 0xc0);
            jit_branch(b, op == OP_JZ ? 0x84 : 0x85, in->a);
            jit_branch(b, 0, end);
        }
        return 1;
    }
    emit_range(&e, pc, end, 0);
    if (e.cached) block_stack(b, 1, e.depth);
    if (e.depth) { JIT_BYTES(b, 0x41, 0x81, 0xc3); jit_u32(b, (uint32_t)e.depth); }
    jit_count(b, stats, e.pending);
    jit_branch(b, 0, end);
    return 1;
}

static void jit_call(JitBuffer *b, Program *p, int pc)
{
    Func *f = &p->funcs[p->code[pc].a];
    size_t loop, at;
    _Static_assert(sizeof(CallFrame) == 12 && offsetof(CallFrame, fp) == 4 && offsetof(CallFrame, frameTop) == 8, "x64 call frame layout");
    JIT_BYTES(b, 0x41, 0x81, 0xfb); jit_u32(b, (uint32_t)f->argc);
    jit_guard(b, 0x83, pc, 0);
    JIT_BYTES(b, 0x41, 0x8b, 0x8a); jit_u32(b, (uint32_t)offsetof(VM, csp));
    JIT_BYTES(b, 0x81, 0xf9); jit_u32(b, MAX_CALLSTACK);
    jit_guard(b, 0x82, pc, 0);
    JIT_BYTES(b, 0x41, 0x8b, 0x82); jit_u32(b, (uint32_t)offsetof(VM, frameTop));
    JIT_BYTES(b, 0x3d); jit_u32(b, (uint32_t)(MAX_CELLS - f->frameSize + 1));
    jit_guard(b, 0x82, pc, 0);
    JIT_BYTES(b, 0x6b, 0xc9, 0x0c); /* ecx = csp * sizeof(CallFrame) */
    JIT_BYTES(b, 0x49, 0x8b, 0x92); jit_u32(b, (uint32_t)offsetof(VM, cstk));
    JIT_BYTES(b, 0x48, 0x01, 0xca, 0xc7, 0x02); jit_u32(b, (uint32_t)(pc + 1));
    JIT_BYTES(b, 0x41, 0x8b, 0x8a); jit_u32(b, (uint32_t)offsetof(VM, fp));
    JIT_BYTES(b, 0x89, 0x4a, 0x04, 0x89, 0x42, 0x08);
    JIT_BYTES(b, 0x41, 0xff, 0x82); jit_u32(b, (uint32_t)offsetof(VM, csp));
    JIT_BYTES(b, 0x41, 0x89, 0x82); jit_u32(b, (uint32_t)offsetof(VM, fp));
    JIT_BYTES(b, 0x89, 0xc1, 0x81, 0xc1); jit_u32(b, (uint32_t)f->frameSize);
    JIT_BYTES(b, 0x41, 0x89, 0x8a); jit_u32(b, (uint32_t)offsetof(VM, frameTop));
    if (f->argc) {
        JIT_BYTES(b, 0x31, 0xc9); loop = b->n;
        JIT_BYTES(b, 0x44, 0x89, 0xda, 0x81, 0xea); jit_u32(b, (uint32_t)f->argc);
        JIT_BYTES(b, 0x01, 0xca, 0x41, 0x8b, 0x14, 0x91, 0x41, 0x88, 0x14, 0x00,
                     0xff, 0xc0, 0xff, 0xc1, 0x81, 0xf9); jit_u32(b, (uint32_t)f->argc);
        JIT_BYTES(b, 0x0f, 0x82); at = b->n; jit_u32(b, 0); jit_patch(b, at, loop);
        JIT_BYTES(b, 0x41, 0x81, 0xeb); jit_u32(b, (uint32_t)f->argc);
    }
    if (f->frameSize > f->argc) {
        int bytes = f->frameSize - f->argc, tail = bytes % 64, offset = 0, j;
        /* SSE2 is part of the x64 baseline; xmm0 is volatile on both ABIs.
         * Clear only the validated frame, without a native memset call. */
        if (bytes >= 16) JIT_BYTES(b, 0x66, 0x0f, 0xef, 0xc0);
        if (bytes >= 64) {
            JIT_BYTES(b, 0x31, 0xc9); loop = b->n;
            JIT_BYTES(b, 0xf3, 0x41, 0x0f, 0x7f, 0x04, 0x00);
            for (j = 16; j < 64; j += 16) JIT_BYTES(b, 0xf3, 0x41, 0x0f, 0x7f, 0x44, 0x00, j);
            JIT_BYTES(b, 0x83, 0xc0, 0x40, 0xff, 0xc1, 0x81, 0xf9); jit_u32(b, (uint32_t)(bytes / 64));
            JIT_BYTES(b, 0x0f, 0x82); at = b->n; jit_u32(b, 0); jit_patch(b, at, loop);
        }
        while (tail >= 16) {
            JIT_BYTES(b, 0xf3, 0x41, 0x0f, 0x7f, 0x44, 0x00, offset);
            offset += 16; tail -= 16;
        }
        if (tail >= 8) {
            JIT_BYTES(b, 0x49, 0xc7, 0x44, 0x00, offset); jit_u32(b, 0);
            offset += 8; tail -= 8;
        }
        while (tail--) JIT_BYTES(b, 0x41, 0xc6, 0x44, 0x00, offset++, 0x00);
    }

    jit_branch(b, 0, f->entry);
}
static void jit_ret(JitBuffer *b, int pc)
{
    jit_underflow(b, pc, 1);
    JIT_BYTES(b, 0x41, 0x8b, 0x8a); jit_u32(b, (uint32_t)offsetof(VM, csp));
    JIT_BYTES(b, 0x85, 0xc9); jit_guard(b, 0x85, pc, 0);
    JIT_BYTES(b, 0xff, 0xc9, 0x41, 0x89, 0x8a); jit_u32(b, (uint32_t)offsetof(VM, csp));
    JIT_BYTES(b, 0x6b, 0xc9, 0x0c, 0x49, 0x8b, 0x82); jit_u32(b, (uint32_t)offsetof(VM, cstk));
    JIT_BYTES(b, 0x48, 0x01, 0xc8, 0x8b, 0x50, 0x04, 0x41, 0x89, 0x92); jit_u32(b, (uint32_t)offsetof(VM, fp));
    JIT_BYTES(b, 0x8b, 0x50, 0x08, 0x41, 0x89, 0x92); jit_u32(b, (uint32_t)offsetof(VM, frameTop));
    JIT_BYTES(b, 0x8b, 0x08, 0x49, 0x8b, 0x82); jit_u32(b, (uint32_t)offsetof(VM, jitTargets));
    JIT_BYTES(b, 0xff, 0x24, 0xc8); /* jmp targets[return_pc], no native recursion */
}
static void jit_tape(JitBuffer *b, Insn *in, int pc)
{
    JIT_BYTES(b, 0x49, 0x8b, 0x82); jit_u32(b, (uint32_t)offsetof(VM, tape));
    JIT_BYTES(b, 0x41, 0x8b, 0x8a); jit_u32(b, (uint32_t)offsetof(VM, dp));
    if (in->op == OP_TADD) JIT_BYTES(b, 0x80, 0x04, 0x08, (unsigned char)in->a);
    else if (in->op == OP_TSET) JIT_BYTES(b, 0xc6, 0x04, 0x08, (unsigned char)in->a);
    else if (in->op == OP_TJZ) {
        JIT_BYTES(b, 0x80, 0x3c, 0x08, 0x00); jit_branch(b, 0x84, in->a);
    } else {
        JIT_BYTES(b, 0x48, 0xc7, 0xc2); jit_u32(b, (uint32_t)in->a);
        JIT_BYTES(b, 0x48, 0x01, 0xd1, 0x41, 0x8b, 0x92); jit_u32(b, (uint32_t)offsetof(VM, tapeSize));
        JIT_BYTES(b, 0x48, 0x39, 0xd1); jit_guard(b, 0x82, pc, 0);
        if (in->op == OP_TSHIFT) { JIT_BYTES(b, 0x41, 0x89, 0x8a); jit_u32(b, (uint32_t)offsetof(VM, dp)); }
        else {
            JIT_BYTES(b, 0x41, 0x8b, 0x92); jit_u32(b, (uint32_t)offsetof(VM, dp));
            JIT_BYTES(b, 0x0f, 0xb6, 0x14, 0x10, 0x69, 0xd2); jit_u32(b, (uint32_t)(in->b & 255));
            JIT_BYTES(b, 0x00, 0x14, 0x08);
        }
    }
}
static void jit_array(JitBuffer *b, Insn *in, int pc)
{
    int store = in->op == OP_STOREGIDX || in->op == OP_STORELIDX;
    int local = in->op == OP_LOADLIDX || in->op == OP_STORELIDX;
    jit_underflow(b, pc, store ? 2 : 1);
    JIT_BYTES(b, 0x43, 0x8b, 0x4c, 0x99, store ? 0xf8 : 0xfc);
    JIT_BYTES(b, 0x81, 0xf9); jit_u32(b, (uint32_t)in->b);
    jit_guard(b, 0x82, pc, 0);
    if (local) {
        JIT_BYTES(b, 0x41, 0x8b, 0x92); jit_u32(b, (uint32_t)offsetof(VM, fp));
        JIT_BYTES(b, 0x81, 0xc2); jit_u32(b, (uint32_t)in->a);
        JIT_BYTES(b, 0x01, 0xca, 0x81, 0xfa); jit_u32(b, MAX_CELLS);
        jit_guard(b, 0x82, pc, 0);
    } else { JIT_BYTES(b, 0x81, 0xc1); jit_u32(b, (uint32_t)in->a); }
    if (store) {
        JIT_BYTES(b, 0x43, 0x8b, 0x44, 0x99, 0xfc, 0x41, 0x88, 0x04, local ? 0x10 : 0x08,
                     0x41, 0x83, 0xeb, 0x02);
    } else {
        JIT_BYTES(b, 0x41, 0x0f, 0xb6, 0x04, local ? 0x10 : 0x08,
                     0x43, 0x89, 0x44, 0x99, 0xfc);
    }
}

static void jit_instruction(JitBuffer *b, Program *p, const unsigned char *heads, int pc, int stats)
{
    Insn *code = p->code;
    int count = p->ncode;
    Insn *in = &code[pc];
    int condition = 0;
    JIT_BYTES(b, 0xf3, 0x0f, 0x1e, 0xfa); /* ENDBR64: indirect-entry safe. */
    if (!jit_can_emit(p, pc)) { jit_return(b, pc); return; }
    if (heads[pc] && jit_block(b, p, heads, pc, stats)) return;
    if (jit_fused(b, code, count, pc, stats)) return;
    jit_count(b, stats, 1);
    switch (in->op) {
    case OP_CALL: jit_call(b, p, pc); break;
    case OP_RET: jit_ret(b, pc); break;
    case OP_TADD: case OP_TSHIFT: case OP_TSET: case OP_TMULADD: case OP_TJZ:
        jit_tape(b, in, pc); break;
    case OP_LOADGIDX: case OP_STOREGIDX: case OP_LOADLIDX: case OP_STORELIDX:
        jit_array(b, in, pc); break;
    case OP_VDIV: case OP_VMOD:
        jit_underflow(b, pc, 2);
        JIT_BYTES(b, 0x43, 0x8b, 0x4c, 0x99, 0xfc, 0x85, 0xc9);
        jit_guard(b, 0x85, pc, 0);
        JIT_BYTES(b, 0x43, 0x8b, 0x44, 0x99, 0xf8, 0x31, 0xd2, 0xf7, 0xf1);
        if (in->op == OP_VMOD) JIT_BYTES(b, 0x89, 0xd0);
        JIT_BYTES(b, 0x41, 0xff, 0xcb, 0x43, 0x89, 0x44, 0x99, 0xfc);
        break;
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
    unsigned char *heads;
    int i, backward = 0, scalar = 0;
    if (cg->ncode <= 0) { p.reason = "no-hot-code"; return p; }
    if (cg->ncode > JIT_MAX_INSNS) { p.reason = "code-budget"; return p; }
    for (i = 0; i < cg->nfuncs; i++) {
        Func *f = &cg->funcs[i];
        if (f->entry < 0 || f->entry >= cg->ncode || f->argc < 0 ||
            f->frameSize < f->argc || f->frameSize > MAX_CELLS) {
            p.reason = "invalid-program"; return p;
        }
    }
    for (i = 0; i < cg->ncode; i++) {
        Insn *in = &cg->code[i];
        if (((in->op == OP_JMP || in->op == OP_JZ || in->op == OP_JNZ || in->op == OP_TJZ) &&
             (in->a < 0 || in->a > cg->ncode)) ||
            (in->op == OP_CALL && (in->a < 0 || in->a >= cg->nfuncs))) {
            p.reason = "invalid-program"; return p;
        }
        if (jit_can_emit(cg, i)) {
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
    p.entries = optional_malloc((size_t)cg->ncode);
    p.labels = optional_malloc(((size_t)cg->ncode + 1) * sizeof(size_t));
    p.targets = optional_malloc(((size_t)cg->ncode + 1) * sizeof(*p.targets));
    if (!p.entries || !p.labels || !p.targets) {
        jit_destroy(&p); p.reason = "allocation-failed"; return p;
    }
    /* Avoid a native/VM bridge for tiny post-call fragments that the VM's
     * own superinstructions already handle cheaply. Native jumps may still
     * flow through any supported instruction; this only gates VM entry. */
    {
        int span = 0, entries = 0;
        for (i = cg->ncode - 1; i >= 0; i--) {
            span = jit_can_emit(cg, i) ? span + 1 : 0;
            p.entries[i] = (unsigned char)(span >= 4);
            entries += p.entries[i] != 0;
        }
        if (!entries) { jit_destroy(&p); p.reason = "no-hot-code"; return p; }
    }
    heads = optional_calloc((size_t)cg->ncode, 1);
    if (!heads) { jit_destroy(&p); p.reason = "allocation-failed"; return p; }
    heads[0] = 1;
    for (i = 0; i < cg->ncode; i++) {
        int op = cg->code[i].op;
        if (op == OP_JMP || op == OP_JZ || op == OP_JNZ || op == OP_TJZ)
            if (cg->code[i].a < cg->ncode) heads[cg->code[i].a] = 1;
        if ((!block_op(op) || op == OP_JMP || op == OP_JZ || op == OP_JNZ) && i + 1 < cg->ncode)
            heads[i + 1] = 1;
    }
    for (i = 0; i < cg->nfuncs; i++) heads[cg->funcs[i].entry] = 1;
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
        jit_instruction(&b, cg, heads, i, stats);
    }
    p.labels[cg->ncode] = b.n;
    JIT_BYTES(&b, 0xf3, 0x0f, 0x1e, 0xfa);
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
    free(b.v); free(b.patches); free(b.targets); free(heads);
    if (p.active) {
        _Static_assert(sizeof(p.enter) == sizeof(p.memory), "x64 JIT pointer size");
        memcpy(&p.enter, &p.memory, sizeof(p.enter));
        for (i = 0; i <= cg->ncode; i++)
            p.targets[i] = (unsigned char *)p.memory + p.labels[i];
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
