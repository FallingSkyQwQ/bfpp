#!/usr/bin/env bash
# BF++ regression tests.
set -u

cd "$(dirname "$0")/.."

BIN=${BIN:-./bfpp}
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

pass=0
fail=0

ok()  { pass=$((pass + 1)); printf 'ok   %s\n' "$1"; }
bad() { fail=$((fail + 1)); printf 'FAIL %s\n' "$1"; }

if [ ! -x "$BIN" ]; then
    echo "bfpp binary not found; run make first" >&2
    exit 1
fi

run_case() {
    local name=$1
    shift
    if "$BIN" run "examples/$name.bfpp" "$@" >"$TMP/out" 2>"$TMP/err"; then
        if diff -u "tests/expected/$name.txt" "$TMP/out" >"$TMP/diff" 2>&1; then
            ok "$name $*"
        else
            bad "$name $*"
            cat "$TMP/diff"
        fi
    else
        bad "$name $* (non-zero exit)"
        cat "$TMP/err"
    fi
}

for f in hello fib fizzbuzz arrays loop chars bf-hello; do
    run_case "$f"
    run_case "$f" -O0
done

# bytecode build/exec round trip
if "$BIN" build examples/fib.bfpp -o "$TMP/fib.bfc" >/dev/null 2>"$TMP/err" &&
   "$BIN" exec "$TMP/fib.bfc" >"$TMP/out" 2>>"$TMP/err"; then
    if diff -u tests/expected/fib.txt "$TMP/out" >"$TMP/diff" 2>&1; then
        ok "build + exec fib.bfc"
    else
        bad "build + exec fib.bfc"
        cat "$TMP/diff"
    fi
else
    bad "build + exec fib.bfc"
    cat "$TMP/err"
fi

# stdin builtin
if printf '65\n' | "$BIN" run tests/cases/read.bfpp >"$TMP/out" 2>"$TMP/err"; then
    if [ "$(cat "$TMP/out")" = "A" ]; then
        ok "readint + putchar"
    else
        bad "readint + putchar"
    fi
else
    bad "readint + putchar"
    cat "$TMP/err"
fi

check_error() {
    local name=$1 want=$2 pattern=$3 file=$4
    shift 4
    "$BIN" run "$file" "$@" >"$TMP/out" 2>"$TMP/err"
    local st=$?
    if [ "$st" -ne "$want" ]; then
        bad "$name (exit $st, want $want)"
        cat "$TMP/err"
        return
    fi
    if ! grep -qF "$pattern" "$TMP/err"; then
        bad "$name (missing message: $pattern)"
        cat "$TMP/err"
        return
    fi
    ok "$name"
}

check_error "unknown variable"   1 "unknown variable 'y'"   tests/cases/unknown_var.bfpp
check_error "division by zero"   2 "division by zero"       tests/cases/divzero.bfpp
check_error "array bounds"       2 "out of bounds"          tests/cases/bounds.bfpp
check_error "syntax error"       1 "expected expression"    tests/cases/syntax.bfpp
check_error "break outside loop" 1 "break outside of a loop" tests/cases/break_outside.bfpp
check_error "function arity"     1 "expects 1 argument"     tests/cases/arity.bfpp
check_error "nested function"    1 "only allowed at top level" tests/cases/nested_func.bfpp
check_error "tape bounds"        2 "out of bounds"          examples/bf-hello.bfpp --tape 1
check_error "step limit"         2 "step limit exceeded"     tests/cases/forever.bfpp --max-steps 100

# disassembler smoke test
if "$BIN" disasm examples/fib.bfpp >"$TMP/dis" 2>"$TMP/err" &&
   grep -q "CALL" "$TMP/dis" && grep -q "RET" "$TMP/dis" &&
   "$BIN" disasm "$TMP/fib.bfc" >"$TMP/dis2" 2>>"$TMP/err" &&
   grep -q "PUSH" "$TMP/dis2"; then
    ok "disassembler"
else
    bad "disassembler"
    cat "$TMP/err"
fi

echo
echo "passed: $pass, failed: $fail"
[ "$fail" -eq 0 ]
