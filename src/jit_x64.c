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
    size_t n, cap, common;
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

/* r12=tape, r13=dp, r14=tapeSize and r15=fp are callee-saved caches that the
 * entry prologue installs. Every exit stores the mutated cache state first and
 * restores the caller's registers, so the VM can resume with exact state.
 * A single epilogue is placed before the instruction stream; exits jump back
 * to it, which keeps PRINTC-heavy programs small and patch-free. */
static void jit_common_return(JitBuffer *b)
{
    JIT_BYTES(b, 0x45, 0x89, 0x9a); jit_u32(b, (uint32_t)offsetof(VM, sp));
    JIT_BYTES(b, 0x45, 0x89, 0xaa); jit_u32(b, (uint32_t)offsetof(VM, dp));
    JIT_BYTES(b, 0x41, 0x5f, 0x41, 0x5e, 0x41, 0x5d, 0x41, 0x5c);
#ifdef _WIN32
    JIT_BYTES(b, 0x5f, 0x5e); /* rdi, rsi are nonvolatile on Win64 */
#endif
    JIT_BYTES(b, 0x5b); /* rbx */
    JIT_BYTES(b, 0xc3);
}
static void jit_exit(JitBuffer *b, int pc)
{
    JIT_BYTES(b, 0xb8); jit_u32(b, (uint32_t)pc);
    {
        int64_t delta = (int64_t)b->common - (int64_t)(b->n + 5);
        if (delta < INT32_MIN || delta > INT32_MAX) { b->failed = 1; return; }
        JIT_BYTES(b, 0xe9); jit_u32(b, (uint32_t)(int32_t)delta);
    }
}

static void jit_guard(JitBuffer *b, int success, int pc, int error)
{
    size_t at;
    JIT_BYTES(b, 0x0f, success); at = b->n; jit_u32(b, 0);
    JIT_BYTES(b, 0x41, 0xc7, 0x82); jit_u32(b, (uint32_t)offsetof(VM, jitError));
    jit_u32(b, (uint32_t)error);
    jit_exit(b, -pc - 1);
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
    JIT_BYTES(b, 0x44, 0x89, 0xf8); /* mov eax, r15d (cached fp) */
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

/* A block keeps up to three top values in registers and its entry sp in r11d.
 * The tape base, data pointer, tape size and frame pointer live in r12-r15,
 * so straight-line code no longer reloads them from the VM per instruction.
 * Guards run before the matching mutation; a failed guard exits with exact
 * state and resumes the original VM at that instruction. */
static void jit_tape(JitBuffer *b, Insn *in, int pc);
static int block_op(int op)
{
    return op == OP_PUSH || op == OP_DUP || op == OP_POP ||
           op == OP_LOADG || op == OP_STOREG || op == OP_LOADL || op == OP_STOREL ||
           op == OP_LOADGIDX || op == OP_STOREGIDX || op == OP_LOADLIDX || op == OP_STORELIDX ||
           (op >= OP_VADD && op <= OP_CGE && op != OP_VDIV && op != OP_VMOD) ||
           op == OP_TADD || op == OP_TSHIFT || op == OP_TSET || op == OP_TMULADD ||
           op == OP_TJZ || op == OP_JMP || op == OP_JZ || op == OP_JNZ;
}
static void block_stack(JitBuffer *b, int store, int rel)
{
    JIT_BYTES(b, 0x43, store ? 0x89 : 0x8b, 0x84, 0x99);
    jit_u32(b, (uint32_t)((rel - 1) * 4));
}
static void block_stack_reg(JitBuffer *b, int reg, int rel)
{
    JIT_BYTES(b, 0x43, 0x8b, (unsigned char)(0x84 | (reg << 3)), 0x99);
    jit_u32(b, (uint32_t)((rel - 1) * 4));
}
static void block_stack_store_reg(JitBuffer *b, int reg, int rel)
{
    JIT_BYTES(b, 0x43, 0x89, (unsigned char)(0x84 | (reg << 3)), 0x99);
    jit_u32(b, (uint32_t)((rel - 1) * 4));
}
/* Local offsets are relative to the cached frame pointer in r15d. */
static void block_local(JitBuffer *b, Insn *in, int pc)
{
    JIT_BYTES(b, 0x44, 0x89, 0xf9); /* mov ecx, r15d */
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
/* Branch condition for "a <op> b is true", with a in edx and b in eax. */
static int block_compare_cc(int op)
{
    switch (op) {
    case OP_CEQ: return 0x84;
    case OP_CNE: return 0x85;
    case OP_CLT: return 0x82;
    case OP_CLE: return 0x86;
    case OP_CGT: return 0x87;
    case OP_CGE: return 0x83;
    default: return 0;
    }
}
/* The top three value-stack entries stay in eax (top), edx (second) and ecx
 * (third); deeper entries live in vstk relative to r11. This removes most
 * store/load traffic from straight-line expression code. r11 always means
 * entry_sp + base. */
typedef struct {
    int depth, base, regs;
} BlockStack;
static void bs_flush(JitBuffer *b, BlockStack *s)
{
    if (s->regs == 3) block_stack_store_reg(b, 1, s->depth - 2 - s->base);
    if (s->regs >= 2) block_stack_store_reg(b, 2, s->depth - 1 - s->base);
    if (s->regs >= 1) block_stack(b, 1, s->depth - s->base);
    s->regs = 0;
}
static void bs_sync(JitBuffer *b, BlockStack *s)
{
    if (s->depth != s->base) {
        JIT_BYTES(b, 0x41, 0x81, 0xc3);
        jit_u32(b, (uint32_t)(s->depth - s->base));
        s->base = s->depth;
    }
}
/* Make room for a new top value without writing it yet. */
static void bs_push_shift(JitBuffer *b, BlockStack *s)
{
    if (s->regs == 3) {
        block_stack_store_reg(b, 1, s->depth - 2 - s->base);
        JIT_BYTES(b, 0x89, 0xd1); /* mov ecx, edx */
        JIT_BYTES(b, 0x89, 0xc2); /* mov edx, eax */
    } else if (s->regs == 2) {
        JIT_BYTES(b, 0x89, 0xd1);
        JIT_BYTES(b, 0x89, 0xc2);
        s->regs = 3;
    } else if (s->regs == 1) {
        JIT_BYTES(b, 0x89, 0xc2);
        s->regs = 2;
    } else {
        s->regs = 1;
    }
    s->depth++;
}
static void bs_pop(JitBuffer *b, BlockStack *s)
{
    if (s->regs == 3) {
        JIT_BYTES(b, 0x89, 0xd0); /* mov eax, edx */
        JIT_BYTES(b, 0x89, 0xca); /* mov edx, ecx */
        s->regs = 2;
    } else if (s->regs == 2) {
        JIT_BYTES(b, 0x89, 0xd0);
        s->regs = 1;
    } else if (s->regs == 1) {
        s->regs = 0;
    }
    s->depth--;
}
static void bs_binary(JitBuffer *b, BlockStack *s, int op)
{
    if (s->regs == 3) {
        JIT_BYTES(b, 0x92);       /* xchg eax, edx */
        block_binary(b, op);
        JIT_BYTES(b, 0x89, 0xca); /* mov edx, ecx (old third) */
        s->regs = 2;
    } else if (s->regs == 2) {
        JIT_BYTES(b, 0x92);
        block_binary(b, op);
        s->regs = 1;
    } else if (s->regs == 1) {
        JIT_BYTES(b, 0x89, 0xc2);
        block_stack(b, 0, s->depth - 1 - s->base);
        block_binary(b, op);
    } else {
        block_stack_reg(b, 2, s->depth - s->base);
        block_stack(b, 0, s->depth - 1 - s->base);
        block_binary(b, op);
        s->regs = 1;
    }
    s->depth--;
}
/* Forward branch taken when the previous unsigned compare succeeded. On the
 * rare failure path it spills the register-held stack so the VM sees exactly
 * the same value stack before it re-executes the original instruction. */
static void block_branch_guard(JitBuffer *b, int pc, BlockStack *s)
{
    size_t at;
    JIT_BYTES(b, 0x0f, 0x82); at = b->n; jit_u32(b, 0);
    if (s->regs == 3) block_stack_store_reg(b, 1, s->depth - 2 - s->base);
    if (s->regs >= 2) block_stack_store_reg(b, 2, s->depth - 1 - s->base);
    if (s->regs >= 1) block_stack(b, 1, s->depth - s->base);
    if (s->depth != s->base) {
        JIT_BYTES(b, 0x41, 0x81, 0xc3);
        jit_u32(b, (uint32_t)(s->depth - s->base));
    }
    JIT_BYTES(b, 0x41, 0xc7, 0x82); jit_u32(b, (uint32_t)offsetof(VM, jitError));
    jit_u32(b, 0);
    jit_exit(b, pc);
    jit_patch(b, at, b->n);
}
/* A scalar block may keep one frequently updated global in esi and write it
 * back once at the block exits. Blocks touching locals, arrays or the tape
 * never use this cache, so no mid-block guard can observe stale memory. */
static void cache_flush(JitBuffer *b, int *addr, int *dirty)
{
    if (*dirty) {
        JIT_BYTES(b, 0x41, 0x88, 0xb0); jit_u32(b, (uint32_t)*addr);
        *dirty = 0;
    }
}
static int jit_block(JitBuffer *b, Program *p, const unsigned char *heads, int pc, int stats)
{
    int end = pc, depth = 0, need = 0, peak = 0, i;
    int scalar = 1, ca = -1, cdirty = 0;
    BlockStack s;
    while (end < p->ncode && end - pc < 128 && (end == pc || !heads[end]) && block_op(p->code[end].op)) {
        int op = p->code[end].op, required = 0, change = 0;
        if (op == OP_LOADL || op == OP_STOREL ||
            op == OP_LOADGIDX || op == OP_STOREGIDX || op == OP_LOADLIDX || op == OP_STORELIDX ||
            op == OP_TADD || op == OP_TSHIFT || op == OP_TSET || op == OP_TMULADD || op == OP_TJZ)
            scalar = 0;
        if (op == OP_PUSH || op == OP_LOADG || op == OP_LOADL) change = 1;
        else if (op == OP_DUP) { required = 1; change = 1; }
        else if (op == OP_STOREG || op == OP_STOREL || op == OP_POP || op == OP_JZ || op == OP_JNZ) { required = 1; change = -1; }
        else if (op == OP_STOREGIDX || op == OP_STORELIDX) { required = 2; change = -2; }
        else if (op == OP_LOADGIDX || op == OP_LOADLIDX) required = 1;
        else if (execution_binary(op)) { required = 2; change = -1; }
        else if (op == OP_VNEG || op == OP_VNOT) required = 1;
        if (required - depth > need) need = required - depth;
        depth += change;
        if (depth > peak) peak = depth;
        end++;
        if (op == OP_JMP || op == OP_JZ || op == OP_JNZ || op == OP_TJZ) break;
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
    s.depth = s.base = s.regs = 0;
    for (i = pc; i < end; i++) {
        Insn *in = &p->code[i];
        int op = in->op;
        if ((op == OP_LOADG || op == OP_LOADL) && s.regs == 0 && i + 2 < end &&
            (in[1].op == OP_PUSH || in[1].op == OP_LOADG || in[1].op == OP_LOADL) &&
            execution_binary(in[2].op) && in[2].op != OP_VDIV && in[2].op != OP_VMOD) {
            int store = i + 3 < end && in[3].a == in->a &&
                        in[3].op == (op == OP_LOADG ? OP_STOREG : OP_STOREL);
            int bin = in[2].op, immediate = in[1].op == OP_PUSH;
            int branch = i + 3 < end && !store && block_compare_cc(bin) &&
                         (in[3].op == OP_JZ || in[3].op == OP_JNZ);
            bs_flush(b, &s);
            if (op == OP_LOADL) { bs_sync(b, &s); block_local(b, in, i); }
            if (store && immediate && (bin == OP_VADD || bin == OP_VSUB)) {
                int delta = in[1].a & 255;
                int cacheable = scalar && i + 4 < end && p->code[i + 4].op == OP_LOADG &&
                                p->code[i + 4].a == in->a;
                if (bin == OP_VSUB) delta = -delta;
                if (op == OP_LOADL) JIT_BYTES(b, 0x41, 0x80, 0x04, 0x08, (unsigned char)delta);
                else if (scalar && ca == in->a) {
                    JIT_BYTES(b, 0x40, 0x80, 0xc6, (unsigned char)delta); /* add sil, delta */
                    cdirty = 1;
                } else if (cacheable) {
                    cache_flush(b, &ca, &cdirty);
                    JIT_BYTES(b, 0x41, 0x0f, 0xb6, 0xb0); jit_u32(b, (uint32_t)in->a);
                    JIT_BYTES(b, 0x40, 0x80, 0xc6, (unsigned char)delta); /* add sil, delta */
                    ca = in->a;
                    cdirty = 1;
                } else {
                    JIT_BYTES(b, 0x41, 0x80, 0x80); jit_u32(b, (uint32_t)in->a); JIT_BYTES(b, (unsigned char)delta);
                }
            } else {
                if (op == OP_LOADL) JIT_BYTES(b, 0x41, 0x0f, 0xb6, 0x04, 0x08);
                else if (scalar && ca == in->a) JIT_BYTES(b, 0x89, 0xf0); /* mov eax, esi */
                else { JIT_BYTES(b, 0x41, 0x0f, 0xb6, 0x80); jit_u32(b, (uint32_t)in->a); }
                if (immediate) { JIT_BYTES(b, 0xba); jit_u32(b, (uint32_t)(in[1].a & 255)); }
                else if (in[1].op == OP_LOADG) {
                    if (scalar && ca == in[1].a) JIT_BYTES(b, 0x89, 0xf2); /* mov edx, esi */
                    else { JIT_BYTES(b, 0x41, 0x0f, 0xb6, 0x90); jit_u32(b, (uint32_t)in[1].a); }
                }
                else { bs_sync(b, &s); block_local(b, in + 1, i + 1); JIT_BYTES(b, 0x41, 0x0f, 0xb6, 0x14, 0x08); }
                if (branch) {
                    /* The comparison only feeds a jump: branch on flags and
                     * drop both operands instead of materializing 0/1. JZ exits
                     * when the predicate is false, JNZ when it is true. Count
                     * and sp updates must precede the flag-setting compare. */
                    int cc = block_compare_cc(bin);
                    bs_sync(b, &s);
                    cache_flush(b, &ca, &cdirty);
                    jit_count(b, stats, end - pc);
                    JIT_BYTES(b, 0x39, 0xd0);
                    jit_branch(b, in[3].op == OP_JZ ? (cc ^ 1) : cc, in[3].a);
                    jit_branch(b, 0, end);
                    return 1;
                }
                block_binary(b, bin);
                if (store) {
                    if (op == OP_LOADL) { block_local(b, in, i); JIT_BYTES(b, 0x41, 0x88, 0x04, 0x08); }
                    else if (scalar) {
                        cache_flush(b, &ca, &cdirty);
                        JIT_BYTES(b, 0x0f, 0xb6, 0xf0); /* movzx esi, al */
                        ca = in->a;
                        cdirty = 1;
                    } else { JIT_BYTES(b, 0x41, 0x88, 0x80); jit_u32(b, (uint32_t)in->a); }
                }
            }
            if (!store) { s.regs = 1; s.depth++; }
            i += store ? 3 : 2;
        } else if (op == OP_DUP) {
            if (s.regs == 3) {
                block_stack_store_reg(b, 1, s.depth - 2 - s.base);
                JIT_BYTES(b, 0x89, 0xd1);
                JIT_BYTES(b, 0x89, 0xc2);
            } else if (s.regs == 2) {
                JIT_BYTES(b, 0x89, 0xd1);
                JIT_BYTES(b, 0x89, 0xc2);
                s.regs = 3;
            } else if (s.regs == 1) {
                JIT_BYTES(b, 0x89, 0xc2);
                s.regs = 2;
            } else {
                block_stack(b, 0, s.depth - s.base);
                JIT_BYTES(b, 0x89, 0xc2);
                s.regs = 2;
            }
            s.depth++;
        } else if (op == OP_PUSH || op == OP_LOADG) {
            bs_push_shift(b, &s);
            if (op == OP_PUSH) { JIT_BYTES(b, 0xb8); jit_u32(b, (uint32_t)(in->a & 255)); }
            else if (scalar && ca == in->a) JIT_BYTES(b, 0x89, 0xf0); /* mov eax, esi */
            else { JIT_BYTES(b, 0x41, 0x0f, 0xb6, 0x80); jit_u32(b, (uint32_t)in->a); }
        } else if (op == OP_LOADL) {
            bs_flush(b, &s);
            bs_sync(b, &s);
            block_local(b, in, i);
            JIT_BYTES(b, 0x41, 0x0f, 0xb6, 0x04, 0x08);
            s.regs = 1;
            s.depth++;
        } else if (op == OP_POP) {
            bs_pop(b, &s);
        } else if (op == OP_STOREG) {
            if (s.regs == 0) block_stack(b, 0, s.depth - s.base);
            if (scalar && ca == in->a) { JIT_BYTES(b, 0x0f, 0xb6, 0xf0); cdirty = 1; } /* movzx esi, al */
            else { JIT_BYTES(b, 0x41, 0x88, 0x80); jit_u32(b, (uint32_t)in->a); }
            bs_pop(b, &s);
        } else if (op == OP_STOREL) {
            bs_flush(b, &s);
            if (s.depth - 1 != s.base) {
                JIT_BYTES(b, 0x41, 0x81, 0xc3);
                jit_u32(b, (uint32_t)(s.depth - 1 - s.base));
                s.base = s.depth - 1;
            }
            block_stack(b, 0, s.depth - s.base);
            block_local(b, in, i);
            JIT_BYTES(b, 0x41, 0x88, 0x04, 0x08);
            s.depth--;
            s.regs = 0;
        } else if (op == OP_LOADGIDX || op == OP_STOREGIDX || op == OP_LOADLIDX || op == OP_STORELIDX) {
            int store = op == OP_STOREGIDX || op == OP_STORELIDX;
            int local = op == OP_LOADLIDX || op == OP_STORELIDX;
            if (store) {
                if (s.regs >= 2) JIT_BYTES(b, 0x89, 0xd6);            /* mov esi, edx */
                else if (s.regs == 1) block_stack_reg(b, 6, s.depth - 1 - s.base);
                else {
                    block_stack(b, 0, s.depth - s.base);
                    block_stack_reg(b, 6, s.depth - 1 - s.base);
                }
            } else {
                if (s.regs == 0) block_stack(b, 0, s.depth - s.base);
                JIT_BYTES(b, 0x89, 0xc6);                             /* mov esi, eax */
            }
            JIT_BYTES(b, 0x81, 0xfe); jit_u32(b, (uint32_t)in->b);
            block_branch_guard(b, i, &s);
            if (local) {
                /* esi/edi are volatile scratches the rest of the JIT leaves
                 * alone, so eax/edx/ecx keep the register-held values. */
                JIT_BYTES(b, 0x44, 0x89, 0xff);                       /* mov edi, r15d */
                JIT_BYTES(b, 0x81, 0xc7); jit_u32(b, (uint32_t)in->a);
                JIT_BYTES(b, 0x01, 0xf7);                             /* add edi, esi */
                JIT_BYTES(b, 0x81, 0xff); jit_u32(b, MAX_CELLS);
                block_branch_guard(b, i, &s);
            } else {
                JIT_BYTES(b, 0x81, 0xc6); jit_u32(b, (uint32_t)in->a);
            }
            if (store) {
                JIT_BYTES(b, 0x41, 0x88, 0x04, local ? 0x38 : 0x30);
                if (s.regs == 3) { JIT_BYTES(b, 0x89, 0xc8); s.regs = 1; }
                else s.regs = 0;
                s.depth -= 2;
            } else {
                JIT_BYTES(b, 0x41, 0x0f, 0xb6, 0x04, local ? 0x38 : 0x30);
                if (s.regs == 0) s.regs = 1;
            }
        } else if (execution_binary(op)) {
            if (i + 1 < end && (in[1].op == OP_JZ || in[1].op == OP_JNZ) &&
                block_compare_cc(op)) {
                int cc = block_compare_cc(op);
                bs_flush(b, &s);
                block_stack(b, 0, s.depth - s.base);
                block_stack_reg(b, 2, s.depth - 1 - s.base);
                s.depth -= 2;
                s.regs = 0;
                bs_sync(b, &s);
                cache_flush(b, &ca, &cdirty);
                jit_count(b, stats, end - pc);
                JIT_BYTES(b, 0x39, 0xc2);
                jit_branch(b, in[1].op == OP_JZ ? (cc ^ 1) : cc, in[1].a);
                jit_branch(b, 0, end);
                return 1;
            }
            bs_binary(b, &s, op);
        } else if (op == OP_TADD || op == OP_TSET || op == OP_TSHIFT || op == OP_TMULADD || op == OP_TJZ) {
            bs_flush(b, &s);
            bs_sync(b, &s);
            if (op == OP_TJZ) {
                /* Terminates the block: count before the branch so both
                 * successor edges observe the same step total. */
                cache_flush(b, &ca, &cdirty);
                jit_count(b, stats, end - pc);
                JIT_BYTES(b, 0x43, 0x80, 0x3c, 0x2c, 0x00);
                jit_branch(b, 0x84, in->a);
                jit_branch(b, 0, end);
                return 1;
            }
            jit_tape(b, in, i);
        } else if (op == OP_VNEG || op == OP_VNOT) {
            if (s.regs == 0) { block_stack(b, 0, s.depth - s.base); s.regs = 1; }
            if (op == OP_VNEG) JIT_BYTES(b, 0xf7, 0xd8, 0x0f, 0xb6, 0xc0);
            else JIT_BYTES(b, 0x85, 0xc0, 0x0f, 0x94, 0xc0, 0x0f, 0xb6, 0xc0);
        } else {
            bs_flush(b, &s);
            if (op != OP_JMP) {
                block_stack(b, 0, s.depth - s.base);
                s.depth--;
            }
            bs_sync(b, &s);
            cache_flush(b, &ca, &cdirty);
            jit_count(b, stats, end - pc);
            if (op == OP_JMP) jit_branch(b, 0, in->a);
            else {
                JIT_BYTES(b, 0x85, 0xc0);
                jit_branch(b, op == OP_JZ ? 0x84 : 0x85, in->a);
                jit_branch(b, 0, i + 1);
            }
            return 1;
        }
    }
    bs_flush(b, &s);
    bs_sync(b, &s);
    cache_flush(b, &ca, &cdirty);
    jit_count(b, stats, end - pc);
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
    JIT_BYTES(b, 0xc7, 0x03); jit_u32(b, (uint32_t)(pc + 1)); /* [rbx] = return pc */
    JIT_BYTES(b, 0x44, 0x89, 0xf9); /* mov ecx, r15d (cached fp) */
    JIT_BYTES(b, 0x89, 0x4b, 0x04, 0x89, 0x43, 0x08);
    JIT_BYTES(b, 0x48, 0x83, 0xc3, 0x0c); /* add rbx, 12 */
    JIT_BYTES(b, 0x41, 0xff, 0x82); jit_u32(b, (uint32_t)offsetof(VM, csp));
    JIT_BYTES(b, 0x41, 0x89, 0x82); jit_u32(b, (uint32_t)offsetof(VM, fp));
    JIT_BYTES(b, 0x41, 0x89, 0xc7); /* mov r15d, eax (new frame pointer) */
    JIT_BYTES(b, 0x89, 0xc1, 0x81, 0xc1); jit_u32(b, (uint32_t)f->frameSize);
    JIT_BYTES(b, 0x41, 0x89, 0x8a); jit_u32(b, (uint32_t)offsetof(VM, frameTop));
    if (f->argc == 1) {
        JIT_BYTES(b, 0x43, 0x8b, 0x54, 0x99, 0xfc); /* mov edx, [r9+r11*4-4] */
        JIT_BYTES(b, 0x41, 0x88, 0x14, 0x00);       /* mov [r8+rax], dl */
        JIT_BYTES(b, 0xff, 0xc0);                   /* inc eax */
        JIT_BYTES(b, 0x41, 0xff, 0xcb);             /* dec r11d */
    } else if (f->argc) {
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
    JIT_BYTES(b, 0x48, 0x83, 0xeb, 0x0c); /* sub rbx, 12 */
    JIT_BYTES(b, 0x8b, 0x53, 0x04, 0x41, 0x89, 0x92); jit_u32(b, (uint32_t)offsetof(VM, fp));
    JIT_BYTES(b, 0x41, 0x89, 0xd7); /* mov r15d, edx (restored fp) */
    JIT_BYTES(b, 0x8b, 0x53, 0x08, 0x41, 0x89, 0x92); jit_u32(b, (uint32_t)offsetof(VM, frameTop));
    JIT_BYTES(b, 0x8b, 0x0b, 0x49, 0x8b, 0x82); jit_u32(b, (uint32_t)offsetof(VM, jitTargets));
    JIT_BYTES(b, 0xff, 0x24, 0xc8); /* jmp targets[return_pc], no native recursion */
}
/* Tape operations use the cached tape base (r12), data pointer (r13) and tape
 * size (r14). A shift or TMULADD probes its destination in rcx first, so a
 * failed bounds guard leaves both the VM data pointer and cell contents
 * untouched for the deoptimized original instruction. */
static void jit_tape_unchecked(JitBuffer *b, Insn *in)
{
    switch (in->op) {
    case OP_TADD:
        JIT_BYTES(b, 0x43, 0x80, 0x04, 0x2c, (unsigned char)in->a);
        break;
    case OP_TSET:
        JIT_BYTES(b, 0x43, 0xc6, 0x04, 0x2c, (unsigned char)in->a);
        break;
    case OP_TSHIFT:
        JIT_BYTES(b, 0x49, 0x81, 0xc5); jit_u32(b, (uint32_t)in->a);
        break;
    case OP_TMULADD:
        JIT_BYTES(b, 0x4c, 0x89, 0xe9);
        JIT_BYTES(b, 0x48, 0x81, 0xc1); jit_u32(b, (uint32_t)in->a);
        JIT_BYTES(b, 0x43, 0x0f, 0xb6, 0x04, 0x2c);
        JIT_BYTES(b, 0x69, 0xc0); jit_u32(b, (uint32_t)(in->b & 255));
        JIT_BYTES(b, 0x41, 0x00, 0x04, 0x0c);
        break;
    }
}
static void jit_jmp_back(JitBuffer *b, size_t target)
{
    int64_t delta = (int64_t)target - (int64_t)(b->n + 2);
    if (delta >= INT8_MIN && delta <= INT8_MAX) {
        JIT_BYTES(b, 0xeb, (unsigned char)(int8_t)delta);
    } else {
        delta = (int64_t)target - (int64_t)(b->n + 5);
        if (delta < INT32_MIN || delta > INT32_MAX) { b->failed = 1; return; }
        JIT_BYTES(b, 0xe9); jit_u32(b, (uint32_t)(int32_t)delta);
    }
}
/* A BF loop whose body has no inner control flow and returns the data pointer
 * to its start can be rotated: one hoisted window check, then a bottom test
 * and check-free tape updates on every iteration. Other entries into the body
 * keep using the per-instruction fallback emitted by the driver loop. */
static int jit_bf_loop(JitBuffer *b, Program *p, const unsigned char *heads, int pc, int stats)
{
    Insn *code = p->code;
    int end = code[pc].a, i;
    long long pos = 0, lo = 0, hi = 0;
    size_t test;
    if (end <= pc + 1 || end > p->ncode) return 0;
    if (code[end - 1].op != OP_JMP || code[end - 1].a != pc) return 0;
    for (i = pc + 2; i < end - 1; i++)
        if (heads[i]) return 0;
    for (i = pc + 1; i < end - 1; i++) {
        Insn *in = &code[i];
        switch (in->op) {
        case OP_TADD: case OP_TSET:
            break;
        case OP_TSHIFT:
            pos += in->a;
            if (pos < lo) lo = pos;
            if (pos > hi) hi = pos;
            break;
        case OP_TMULADD:
            if (in->a < lo) lo = in->a;
            if (in->a > hi) hi = in->a;
            break;
        default:
            return 0;
        }
    }
    if (pos != 0 || lo < INT32_MIN || hi > INT32_MAX) return 0;
    if (lo < 0) {
        JIT_BYTES(b, 0x49, 0x8d, 0x8d); jit_u32(b, (uint32_t)(int32_t)lo);
        JIT_BYTES(b, 0x4c, 0x39, 0xf1);
        jit_guard(b, 0x82, pc, 0);
    }
    if (hi > 0) {
        JIT_BYTES(b, 0x49, 0x8d, 0x8d); jit_u32(b, (uint32_t)(int32_t)hi);
        JIT_BYTES(b, 0x4c, 0x39, 0xf1);
        jit_guard(b, 0x82, pc, 0);
    }
    test = b->n;
    jit_count(b, stats, end - pc);
    JIT_BYTES(b, 0x43, 0x80, 0x3c, 0x2c, 0x00); /* cmp byte [r12+r13],0 */
    jit_branch(b, 0x84, end);
    for (i = pc + 1; i < end - 1; i++)
        jit_tape_unchecked(b, &code[i]);
    jit_jmp_back(b, test);
    return 1;
}
static void jit_tape(JitBuffer *b, Insn *in, int pc)
{
    switch (in->op) {
    case OP_TADD:
        JIT_BYTES(b, 0x43, 0x80, 0x04, 0x2c, (unsigned char)in->a);
        break;
    case OP_TSET:
        JIT_BYTES(b, 0x43, 0xc6, 0x04, 0x2c, (unsigned char)in->a);
        break;
    case OP_TSHIFT:
        JIT_BYTES(b, 0x49, 0x8d, 0x8d); jit_u32(b, (uint32_t)in->a);
        JIT_BYTES(b, 0x4c, 0x39, 0xf1);
        jit_guard(b, 0x82, pc, 0);
        JIT_BYTES(b, 0x49, 0x89, 0xcd);
        break;
    case OP_TMULADD:
        JIT_BYTES(b, 0x4c, 0x89, 0xe9);
        JIT_BYTES(b, 0x48, 0x81, 0xc1); jit_u32(b, (uint32_t)in->a);
        JIT_BYTES(b, 0x4c, 0x39, 0xf1);
        jit_guard(b, 0x82, pc, 0);
        JIT_BYTES(b, 0x43, 0x0f, 0xb6, 0x04, 0x2c);
        JIT_BYTES(b, 0x69, 0xc0); jit_u32(b, (uint32_t)(in->b & 255));
        JIT_BYTES(b, 0x41, 0x00, 0x04, 0x0c);
        break;
    case OP_TJZ:
        JIT_BYTES(b, 0x43, 0x80, 0x3c, 0x2c, 0x00);
        jit_branch(b, 0x84, in->a);
        break;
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
        JIT_BYTES(b, 0x44, 0x89, 0xfa); /* mov edx, r15d (cached fp) */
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
    if (!jit_can_emit(p, pc)) { jit_exit(b, pc); return; }
    if (heads[pc] && in->op == OP_TJZ && jit_bf_loop(b, p, heads, pc, stats)) return;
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
        if ((!block_op(op) || op == OP_JMP || op == OP_JZ || op == OP_JNZ || op == OP_TJZ) && i + 1 < cg->ncode)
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
    /* Callee-saved machine state caches; every exit path restores them. */
    JIT_BYTES(&b, 0x53); /* rbx = current call frame pointer */
#ifdef _WIN32
    JIT_BYTES(&b, 0x56, 0x57); /* rsi/rdi are used as array scratches */
#endif
    JIT_BYTES(&b, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57);
    JIT_BYTES(&b, 0x4d, 0x8b, 0xa2); jit_u32(&b, (uint32_t)offsetof(VM, tape));
    JIT_BYTES(&b, 0x45, 0x8b, 0xaa); jit_u32(&b, (uint32_t)offsetof(VM, dp));
    JIT_BYTES(&b, 0x45, 0x8b, 0xb2); jit_u32(&b, (uint32_t)offsetof(VM, tapeSize));
    JIT_BYTES(&b, 0x45, 0x8b, 0xba); jit_u32(&b, (uint32_t)offsetof(VM, fp));
    JIT_BYTES(&b, 0x41, 0x8b, 0x9a); jit_u32(&b, (uint32_t)offsetof(VM, csp));
    JIT_BYTES(&b, 0x6b, 0xdb, 0x0c); /* imul ebx, ebx, 12 */
    JIT_BYTES(&b, 0x49, 0x03, 0x9a); jit_u32(&b, (uint32_t)offsetof(VM, cstk));
#ifdef _WIN32
    JIT_BYTES(&b, 0xff, 0xe2); /* jmp rdx (entry) */
#else
    JIT_BYTES(&b, 0xff, 0xe6); /* jmp rsi (entry) */
#endif
    b.common = b.n;
    jit_common_return(&b);
    for (i = 0; i < cg->ncode && !b.failed; i++) {
        p.labels[i] = b.n;
        jit_instruction(&b, cg, heads, i, stats);
    }
    p.labels[cg->ncode] = b.n;
    JIT_BYTES(&b, 0xf3, 0x0f, 0x1e, 0xfa);
    jit_exit(&b, cg->ncode); /* Invalid fallthrough still reaches the VM check. */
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
