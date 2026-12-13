#include "bfpp/vm.h"
#include "internal/vm_state.h"
#include "internal/jit.h"
#include "internal/execution.h"
#include "bfpp/platform.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#ifdef BFPP_PROFILE
extern double bfpp_prepare_seconds, bfpp_execute_seconds;
#endif

static int vm_pop(VM *vm, int line)
{
    if (vm->sp <= 0)
        runtime_error(line, "value stack underflow");
    return vm->vstk[--vm->sp];
}

static void vm_push(VM *vm, int v, int line)
{
    if (vm->sp >= MAX_VSTACK)
        runtime_error(line, "value stack overflow");
    vm->vstk[vm->sp++] = v & 255;
}

static int read_int_builtin(void)
{
    int c, v = 0, sign = 1, any = 0;
    do {
        c = getchar();
    } while (c != EOF && isspace((unsigned char)c));
    if (c == '-') {
        sign = -1;
        c = getchar();
    } else if (c == '+') {
        c = getchar();
    }
    while (c != EOF && isdigit((unsigned char)c)) {
        v = (v * 10 + (c - '0')) & 255;
        any = 1;
        c = getchar();
    }
    if (c != EOF) ungetc(c, stdin);
    if (!any)
        return 0;
    return (uint8_t)(v * sign);
}


long long vm_run(Program *cg, int tapeSize, int trace, long long maxSteps,
                        int stats, int jitRequested)
{
#ifdef BFPP_PROFILE
    double profileStart = now_seconds(), executionStart;
#endif
    VM vm;
    JitProgram jit;
    memset(&jit, 0, sizeof(jit));
    jit.reason = trace ? "trace" : maxSteps ? "step-limit" : "not-requested";
    double prepareStart = stats ? now_seconds() : 0;
    if (jitRequested && !trace && !maxSteps) jit = jit_prepare(cg, stats);
    int pc = 0;
    long long steps = 0;
    int countSteps = maxSteps != 0 || stats;
    int fast = !trace && !maxSteps;
#ifdef BFPP_REFERENCE_VM
    fast = 0;
#endif
    ExecutionPlan plan = { cg->code, NULL, NULL, 0 };
    if (fast) plan = execution_prepare(cg);
    Insn *code = plan.code;
    if (stats) fprintf(stderr, "stats: prepare_ms=%.3f plan_bytes=%zu\n",
                       (now_seconds() - prepareStart) * 1000, plan.bytes);

    memset(&vm, 0, sizeof(vm));
    vm.tape = xcalloc((size_t)tapeSize, 1);
    vm.tapeSize = tapeSize;
    vm.vars = xcalloc(MAX_CELLS, 1);
    vm.vstk = xmalloc((size_t)MAX_VSTACK * sizeof(int));
    vm.cstk = xmalloc((size_t)MAX_CALLSTACK * sizeof(CallFrame));
    vm.fp = 0;
    vm.frameTop = cg->globalSize;
    vm.sp = 0;
    vm.csp = 0;
    vm.jitTargets = jit.targets;

#ifdef BFPP_PROFILE
    executionStart = now_seconds();
    bfpp_prepare_seconds = executionStart - profileStart;
#endif
    for (;;) {
        Insn in;
        if (pc < 0 || pc >= cg->ncode)
            runtime_error(0, "program counter out of range");
        if (jit.active && jit.entries[pc]) {
            int next = jit.enter(&vm, (const unsigned char *)jit.memory + jit.labels[pc]);
            vm.jitCalls++;
            if (next < 0 && vm.jitError) {
                const char *errors[] = { "invalid JIT exit", "value stack underflow",
                                         "value stack overflow", "local variable address out of range" };
                runtime_error(cg->code[-next - 1].line,
                              "%s", errors[vm.jitError >= 1 && vm.jitError <= 3 ? vm.jitError : 0]);
            }
            if (next >= 0) { pc = next; continue; }
            /* Deoptimization executes one original instruction, never a fused
             * instruction and never immediately re-enters the failing block. */
            pc = -next - 1;
            in = cg->code[pc];
        } else in = code[pc];

        if (trace)
            fprintf(stderr, "%04d %-8s a=%-5d b=%-5d dp=%-6d cell=%u sp=%d\n",
                    pc, op_name(in.op), in.a, in.b, vm.dp, vm.tape[vm.dp], vm.sp);

        if (countSteps) {
            if (maxSteps && steps >= maxSteps)
                runtime_error(in.line, "step limit exceeded (%lld)", maxSteps);
            steps++;
        }

        switch (in.op) {
        case OP_HALT:
            if (ferror(stdout) || fflush(stdout) == EOF)
                runtime_error(in.line, "cannot write stdout");
#ifdef BFPP_PROFILE
            bfpp_execute_seconds = now_seconds() - executionStart;
#endif
            if (stats && jitRequested)
                fprintf(stderr, "stats: jit=%s reason=%s native_bytes=%zu native_instructions=%d calls=%lld native_steps=%lld\n",
                        jit.active ? "on" : "off", jit.reason, jit.bytes,
                        jit.emitted, vm.jitCalls, vm.jitSteps);
            steps += vm.jitSteps;
            jit_destroy(&jit);
            free(vm.tape);
            free(vm.vars);
            free(vm.vstk);
            free(vm.cstk);
            execution_destroy(&plan, cg);
            return steps;

        case OP_TADD:
            vm.tape[vm.dp] = (uint8_t)(vm.tape[vm.dp] + (in.a & 255));
            pc++;
            break;

        case OP_TSHIFT: {
            int64_t dst = (int64_t)vm.dp + in.a;
            if (dst < 0 || dst >= vm.tapeSize)
                runtime_error(in.line,
                              "data pointer out of bounds (dp=%lld, tape=%d)",
                              (long long)dst, vm.tapeSize);
            vm.dp = (int)dst;
            pc++;
            break;
        }

        case OP_TSET:
            vm.tape[vm.dp] = (uint8_t)in.a;
            pc++;
            break;

        case OP_TMULADD: {
            int64_t dst = (int64_t)vm.dp + in.a;
            if (dst < 0 || dst >= vm.tapeSize)
                runtime_error(in.line,
                              "data pointer out of bounds (dp=%lld, tape=%d)",
                              (long long)dst, vm.tapeSize);
            vm.tape[dst] = (uint8_t)(vm.tape[dst] + vm.tape[vm.dp] * (in.b & 255));
            pc++;
            break;
        }

        case OP_OUT:
            putchar(vm.tape[vm.dp]);
            pc++;
            break;

        case OP_IN: {
            int c;
            fflush(stdout);
            c = getchar();
            vm.tape[vm.dp] = (c == EOF) ? 0 : (uint8_t)c;
            pc++;
            break;
        }

        case OP_PUSH:
            vm_push(&vm, in.a, in.line);
            pc++;
            break;

        case OP_DUP:
            if (vm.sp <= 0)
                runtime_error(in.line, "value stack underflow");
            vm_push(&vm, vm.vstk[vm.sp - 1], in.line);
            pc++;
            break;

        case OP_POP:
            (void)vm_pop(&vm, in.line);
            pc++;
            break;

        case EX_GBINARY: case EX_LBINARY: {
            int local = in.op == EX_LBINARY;
            int store = (in.b >> 16) & 1, op = (in.b >> 8) & 255;
            int addr = in.a + (local ? vm.fp : 0), value, rhs = in.b & 255;
            if (addr < (local ? vm.fp : 0) || addr >= MAX_CELLS)
                runtime_error(in.line, "%s variable address out of range", local ? "local" : "global");
            if (vm.sp >= MAX_VSTACK - 1)
                runtime_error(cg->code[pc + (vm.sp < MAX_VSTACK)].line, "value stack overflow");
            value = vm.vars[addr];
            switch (op) {
            case OP_VADD: value += rhs; break;
            case OP_VSUB: value -= rhs; break;
            case OP_VMUL: value *= rhs; break;
            case OP_VDIV: case OP_VMOD:
                if (!rhs) runtime_error(cg->code[pc + 2].line,
                                        op == OP_VDIV ? "division by zero" : "division by zero (modulo)");
                value = op == OP_VDIV ? value / rhs : value % rhs; break;
            case OP_CEQ: value = value == rhs; break;
            case OP_CNE: value = value != rhs; break;
            case OP_CLT: value = value < rhs; break;
            case OP_CLE: value = value <= rhs; break;
            case OP_CGT: value = value > rhs; break;
            case OP_CGE: value = value >= rhs; break;
            default: runtime_error(in.line, "invalid execution instruction");
            }
            if (store) vm.vars[addr] = (uint8_t)value;
            else vm_push(&vm, value, in.line);
            pc += store ? 4 : 3;
            if (stats) steps += store ? 3 : 2;
            break;
        }

        case OP_LOADG:
            if (in.a < 0 || in.a >= MAX_CELLS)
                runtime_error(in.line, "global variable address out of range");
            vm_push(&vm, vm.vars[in.a], in.line);
            pc++;
            break;

        case OP_STOREG:
            if (in.a < 0 || in.a >= MAX_CELLS)
                runtime_error(in.line, "global variable address out of range");
            vm.vars[in.a] = (uint8_t)vm_pop(&vm, in.line);
            pc++;
            break;

        case OP_LOADGIDX: {
            int idx = vm_pop(&vm, in.line);
            if (in.a < 0 || in.a >= MAX_CELLS || in.b < 0 ||
                idx < 0 || idx >= in.b || in.a + idx >= MAX_CELLS)
                runtime_error(in.line, "array index %d out of bounds (size %d)",
                              idx, in.b);
            vm_push(&vm, vm.vars[in.a + idx], in.line);
            pc++;
            break;
        }

        case OP_STOREGIDX: {
            /* stack: [index, value], value on top */
            int val = vm_pop(&vm, in.line);
            int idx = vm_pop(&vm, in.line);
            if (in.a < 0 || in.a >= MAX_CELLS || in.b < 0 ||
                idx < 0 || idx >= in.b || in.a + idx >= MAX_CELLS)
                runtime_error(in.line, "array index %d out of bounds (size %d)",
                              idx, in.b);
            vm.vars[in.a + idx] = (uint8_t)val;
            pc++;
            break;
        }

        case OP_LOADL: {
            int addr = vm.fp + in.a;
            if (addr < vm.fp || addr >= MAX_CELLS)
                runtime_error(in.line, "local variable address out of range");
            vm_push(&vm, vm.vars[addr], in.line);
            pc++;
            break;
        }

        case OP_STOREL: {
            int addr = vm.fp + in.a;
            int v = vm_pop(&vm, in.line);
            if (addr < vm.fp || addr >= MAX_CELLS)
                runtime_error(in.line, "local variable address out of range");
            vm.vars[addr] = (uint8_t)v;
            pc++;
            break;
        }

        case OP_LOADLIDX: {
            int idx = vm_pop(&vm, in.line);
            int addr = vm.fp + in.a + idx;
            if (idx < 0 || idx >= in.b)
                runtime_error(in.line, "array index %d out of bounds (size %d)",
                              idx, in.b);
            if (addr < vm.fp || addr >= MAX_CELLS)
                runtime_error(in.line, "local variable address out of range");
            vm_push(&vm, vm.vars[addr], in.line);
            pc++;
            break;
        }

        case OP_STORELIDX: {
            int val = vm_pop(&vm, in.line);
            int idx = vm_pop(&vm, in.line);
            int addr = vm.fp + in.a + idx;
            if (idx < 0 || idx >= in.b)
                runtime_error(in.line, "array index %d out of bounds (size %d)",
                              idx, in.b);
            if (addr < vm.fp || addr >= MAX_CELLS)
                runtime_error(in.line, "local variable address out of range");
            vm.vars[addr] = (uint8_t)val;
            pc++;
            break;
        }

        case OP_VADD: {
            int a, b;
            if (vm.sp < 2)
                runtime_error(in.line, "value stack underflow");
            b = vm.vstk[vm.sp - 1];
            a = vm.vstk[vm.sp - 2];
            vm.sp--;
            vm.vstk[vm.sp - 1] = (a + b) & 255;
            pc++;
            break;
        }
        case OP_VSUB: {
            int a, b;
            if (vm.sp < 2)
                runtime_error(in.line, "value stack underflow");
            b = vm.vstk[vm.sp - 1];
            a = vm.vstk[vm.sp - 2];
            vm.sp--;
            vm.vstk[vm.sp - 1] = (a - b) & 255;
            pc++;
            break;
        }
        case OP_VMUL: {
            int a, b;
            if (vm.sp < 2)
                runtime_error(in.line, "value stack underflow");
            b = vm.vstk[vm.sp - 1];
            a = vm.vstk[vm.sp - 2];
            vm.sp--;
            vm.vstk[vm.sp - 1] = (a * b) & 255;
            pc++;
            break;
        }
        case OP_VDIV: {
            int a, b;
            if (vm.sp < 2)
                runtime_error(in.line, "value stack underflow");
            b = vm.vstk[vm.sp - 1];
            a = vm.vstk[vm.sp - 2];
            if (!b) runtime_error(in.line, "division by zero");
            vm.sp--;
            vm.vstk[vm.sp - 1] = (a / b) & 255;
            pc++;
            break;
        }
        case OP_VMOD: {
            int a, b;
            if (vm.sp < 2)
                runtime_error(in.line, "value stack underflow");
            b = vm.vstk[vm.sp - 1];
            a = vm.vstk[vm.sp - 2];
            if (!b) runtime_error(in.line, "division by zero (modulo)");
            vm.sp--;
            vm.vstk[vm.sp - 1] = (a % b) & 255;
            pc++;
            break;
        }
        case OP_CEQ: {
            int a, b;
            if (vm.sp < 2)
                runtime_error(in.line, "value stack underflow");
            b = vm.vstk[vm.sp - 1];
            a = vm.vstk[vm.sp - 2];
            vm.sp--;
            vm.vstk[vm.sp - 1] = (a == b) & 255;
            pc++;
            break;
        }
        case OP_CNE: {
            int a, b;
            if (vm.sp < 2)
                runtime_error(in.line, "value stack underflow");
            b = vm.vstk[vm.sp - 1];
            a = vm.vstk[vm.sp - 2];
            vm.sp--;
            vm.vstk[vm.sp - 1] = (a != b) & 255;
            pc++;
            break;
        }
        case OP_CLT: {
            int a, b;
            if (vm.sp < 2)
                runtime_error(in.line, "value stack underflow");
            b = vm.vstk[vm.sp - 1];
            a = vm.vstk[vm.sp - 2];
            vm.sp--;
            vm.vstk[vm.sp - 1] = (a < b) & 255;
            pc++;
            break;
        }
        case OP_CLE: {
            int a, b;
            if (vm.sp < 2)
                runtime_error(in.line, "value stack underflow");
            b = vm.vstk[vm.sp - 1];
            a = vm.vstk[vm.sp - 2];
            vm.sp--;
            vm.vstk[vm.sp - 1] = (a <= b) & 255;
            pc++;
            break;
        }
        case OP_CGT: {
            int a, b;
            if (vm.sp < 2)
                runtime_error(in.line, "value stack underflow");
            b = vm.vstk[vm.sp - 1];
            a = vm.vstk[vm.sp - 2];
            vm.sp--;
            vm.vstk[vm.sp - 1] = (a > b) & 255;
            pc++;
            break;
        }
        case OP_CGE: {
            int a, b;
            if (vm.sp < 2)
                runtime_error(in.line, "value stack underflow");
            b = vm.vstk[vm.sp - 1];
            a = vm.vstk[vm.sp - 2];
            vm.sp--;
            vm.vstk[vm.sp - 1] = (a >= b) & 255;
            pc++;
            break;
        }
        case OP_VNEG:
            if (!vm.sp) runtime_error(in.line, "value stack underflow");
            vm.vstk[vm.sp - 1] = (-vm.vstk[vm.sp - 1]) & 255;
            pc++;
            break;
        case OP_VNOT:
            if (!vm.sp) runtime_error(in.line, "value stack underflow");
            vm.vstk[vm.sp - 1] = !vm.vstk[vm.sp - 1];
            pc++;
            break;

        case OP_JMP:
            pc = in.a;
            break;

        case OP_JZ: {
            int v = vm_pop(&vm, in.line);
            pc = v ? pc + 1 : in.a;
            break;
        }

        case OP_JNZ: {
            int v = vm_pop(&vm, in.line);
            pc = v ? in.a : pc + 1;
            break;
        }

        case OP_TJZ:
            pc = vm.tape[vm.dp] ? pc + 1 : in.a;
            break;

        case OP_CALL: {
            Func *f;
            int i;
            if (in.a < 0 || in.a >= cg->nfuncs)
                runtime_error(in.line, "invalid function index");
            f = &cg->funcs[in.a];
            if (vm.sp < f->argc)
                runtime_error(in.line, "stack underflow in call");
            if (vm.csp >= MAX_CALLSTACK)
                runtime_error(in.line, "call stack overflow");
            if (f->entry < 0 || f->entry >= cg->ncode)
                runtime_error(in.line, "function '%s' has no body", f->name);
            {
                int newFp = vm.frameTop;
                if (newFp + f->frameSize > MAX_CELLS)
                    runtime_error(in.line,
                                  "variable memory exhausted (recursion too deep?)");
                vm.cstk[vm.csp].pc = pc + 1;
                vm.cstk[vm.csp].fp = vm.fp;
                vm.cstk[vm.csp].frameTop = vm.frameTop;
                vm.csp++;
                for (i = 0; i < f->argc; i++)
                    vm.vars[newFp + i] =
                        (uint8_t)vm.vstk[vm.sp - f->argc + i];
                vm.sp -= f->argc;
                if (f->frameSize > f->argc)
                    memset(vm.vars + newFp + f->argc, 0,
                           (size_t)(f->frameSize - f->argc));
                vm.fp = newFp;
                vm.frameTop = newFp + f->frameSize;
                pc = f->entry;
            }
            break;
        }

        case OP_CALLBI:
            switch (in.a) {
            case 0: { /* putint */
                int v = vm_pop(&vm, in.line);
                printf("%d", v);
                vm_push(&vm, 0, in.line);
                break;
            }
            case 1: /* readint */
                fflush(stdout);
                vm_push(&vm, read_int_builtin(), in.line);
                break;
            case 2: /* putchar */
                putchar(vm_pop(&vm, in.line));
                vm_push(&vm, 0, in.line);
                break;
            case 3: { /* getchar */
                int c;
                fflush(stdout);
                c = getchar();
                vm_push(&vm, (c == EOF) ? 0 : c, in.line);
                break;
            }
            default:
                runtime_error(in.line, "invalid builtin id %d", in.a);
            }
            pc++;
            break;

        case OP_RET: {
            int v = vm_pop(&vm, in.line);
            if (vm.csp <= 0)
                runtime_error(in.line, "return outside of a function");
            vm.csp--;
            pc = vm.cstk[vm.csp].pc;
            vm.fp = vm.cstk[vm.csp].fp;
            vm.frameTop = vm.cstk[vm.csp].frameTop;
            vm_push(&vm, v, in.line);
            break;
        }

        case OP_PRINTC:
            if (fast && plan.literal) {
                int n = plan.literalEnd[pc] - pc;
                if (n > 1024) n = 1024;
                if (fwrite(plan.literal + pc, 1, (size_t)n, stdout) != (size_t)n)
                    runtime_error(in.line, "cannot write stdout");
                pc += n;
                if (stats) steps += n - 1;
            } else if (fast) {
                unsigned char buf[1024];
                int n = 0;
                do {
                    buf[n++] = (unsigned char)cg->code[pc++].a;
                } while (n < (int)sizeof(buf) && pc < cg->ncode &&
                         cg->code[pc].op == OP_PRINTC);
                if (fwrite(buf, 1, (size_t)n, stdout) != (size_t)n)
                    runtime_error(in.line, "cannot write stdout");
                if (stats) steps += n - 1;
            } else {
                putchar(in.a & 255);
                pc++;
            }
            break;

        default:
            runtime_error(in.line, "unknown opcode %d", in.op);
        }
    }
}
