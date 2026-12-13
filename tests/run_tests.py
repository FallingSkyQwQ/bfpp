#!/usr/bin/env python3
"""Portable, byte-exact regression tests. Usage: python tests/run_tests.py [binary]."""
import os
import platform
from pathlib import Path
import random
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parent.parent
JIT_MODE = "--jit" in sys.argv
VM_MODE = "--no-jit" in sys.argv
if JIT_MODE: sys.argv.remove("--jit")
if VM_MODE: sys.argv.remove("--no-jit")
if JIT_MODE and VM_MODE: raise SystemExit("choose either --jit or --no-jit")
BIN = Path(sys.argv.pop(1) if len(sys.argv) > 1 else
           os.environ.get("BIN", ROOT / ("bfpp.exe" if os.name == "nt" else "bfpp"))).resolve()


def bytecode(code, globals_=0, functions=()):
    data = struct.pack("<4sHHIII", b"BFPP", 1, 0, globals_, len(functions), len(code))
    for name, argc, frame, entry in functions:
        name = name.encode()
        data += struct.pack("<H", len(name)) + name + struct.pack("<III", argc, frame, entry)
    return data + b"".join(struct.pack("<Biii", *insn) for insn in code)


class Regression(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="bfpp-test-")
        self.addCleanup(self.tmp.cleanup)
        self.dir = Path(self.tmp.name)

    def call(self, *args, input=b"", cwd=ROOT, jit=None):
        runtime = args and str(args[0]) not in ("check", "build", "disasm", "--help", "-h", "--version", "-v")
        if runtime and "--jit" not in args and "--no-jit" not in args:
            mode = "--no-jit" if jit is False or (jit is None and VM_MODE) else \
                   "--jit" if jit is True or JIT_MODE else None
            if mode:
                at = args.index("--") if "--" in args else len(args)
                args = (*args[:at], mode, *args[at:])
        return subprocess.run([str(BIN), *map(str, args)], input=input,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              cwd=cwd, timeout=15)

    def source(self, text):
        p = self.dir / "case.bfpp"
        p.write_bytes(text.encode() if isinstance(text, str) else text)
        return p

    def success(self, result, output=None):
        self.assertEqual(result.returncode, 0, result.stderr.decode(errors="replace"))
        if output is not None:
            self.assertEqual(result.stdout, output)

    def failure(self, result, code=1, message=b""):
        self.assertEqual(result.returncode, code, result.stderr.decode(errors="replace"))
        self.assertIn(message, result.stderr)

    def test_roundtrip(self):
        p = self.dir / "fib.bfc"
        self.success(self.call("build", "examples/fib.bfpp", "-o", p))
        self.success(self.call("exec", p), (ROOT / "tests/expected/fib.txt").read_bytes())

    def test_builtin(self):
        self.success(self.call("run", "tests/cases/read.bfpp", input=b"65\n"), b"A\n")

    def test_disassembler(self):
        p = self.dir / "fib.bfc"
        self.success(self.call("build", "examples/fib.bfpp", "-o", p))
        for source in ("examples/fib.bfpp", p):
            r = self.call("disasm", source)
            self.success(r)
            for op in (b"CALL", b"RET", b"PUSH"):
                self.assertIn(op, r.stdout)

    def test_shorthand_and_option_order(self):
        expected = (ROOT / "tests/expected/hello.txt").read_bytes()
        self.success(self.call("examples/hello.bfpp"), expected)
        self.success(self.call("-O0", "examples/hello.bfpp"), expected)
        self.success(self.call("run", "-O0", "examples/hello.bfpp"), expected)

    def test_check_does_not_execute(self):
        r = self.call("check", self.source('."MUST_NOT_RUN"; &putint(1/0); # 1 {}'))
        self.success(r)
        self.assertIn(b"checked", r.stdout)
        self.assertNotIn(b"MUST_NOT_RUN", r.stdout)
        self.failure(self.call("check", "tests/cases/unknown_var.bfpp"), message=b"unknown variable")

    def test_help(self):
        for cmd in ((), ("run",), ("check",), ("build",), ("exec",), ("disasm",)):
            self.success(self.call(*cmd, "--help"))
        self.success(self.call("--version"))

    def test_stdin_source(self):
        source = b'."stdin\\n";'
        self.success(self.call("run", "-", input=source), b"stdin\n")
        self.success(self.call("-", input=source), b"stdin\n")
        r = self.call("check", "-", input=source)
        self.success(r)
        self.assertIn(b"checked", r.stdout)
        self.success(self.call("disasm", "-", input=source))

    def test_stdin_build_and_stdout_bytecode(self):
        r = self.call("build", "-", "-o", "-", input=b'."stream\\n";')
        self.success(r)
        self.assertTrue(r.stdout.startswith(b"BFPP"))
        self.assertIn(b"compiled", r.stderr)
        p = self.dir / "stream.bfc"
        p.write_bytes(r.stdout)
        self.success(self.call("exec", p), b"stream\n")
        self.failure(self.call("build", "-"), message=b"requires -o")
        self.failure(self.call("exec", "-"), message=b"requires a bytecode file")

    def test_dash_filename(self):
        p = self.dir / "-sample.bfpp"
        p.write_text('."dash";', encoding="utf-8")
        self.success(self.call("run", "--", p.name, cwd=self.dir), b"dash")

    def test_numeric_options(self):
        p = self.source("")
        for flag, invalid in (("--tape", ("", "0", "-1", "2147483648", "1x", " 1", "+1")),
                              ("--max-steps", ("", "-1", "9223372036854775808", "1x", " 1", "+1"))):
            for value in invalid:
                with self.subTest(flag=flag, value=value):
                    self.failure(self.call("run", p, flag + "=" + value), message=flag.encode())
            self.failure(self.call("run", p, flag), message=flag.encode())
        self.success(self.call("run", p, "--max-steps=9223372036854775807"), b"")
        self.success(self.call("run", p, "--tape=1", "--max-steps", "1"), b"")

    def test_unsupported_options(self):
        p = self.source("")
        for cmd, opts in (("run", ("-o", "unused")), ("check", ("-t",)),
                          ("build", ("--tape", "2")), ("exec", ("-O0",)),
                          ("disasm", ("--stats",))):
            self.failure(self.call(cmd, p, *opts), message=b"not supported")
        self.failure(self.call("run", p, "--typo"), message=b"unknown option")
        self.failure(self.call("run", p, p), message=b"multiple input")
        self.failure(self.call("build", p, "-o"), message=b"requires")

    def test_bom_and_crlf(self):
        self.success(self.call("run", self.source(b'\xef\xbb\xbf// comment\r\n."BOM\\n";\r\n')), b"BOM\n")
        self.success(self.call("run", "-", input=b'\xef\xbb\xbf."BOM";'), b"BOM")

    def test_embedded_nul_and_incomplete_escape(self):
        self.failure(self.call("check", self.source(b'."before";\0."hidden";')), message=b"NUL byte")
        for source in (b'."\\x', b'."\\x1', b'."\\xG0";'):
            self.failure(self.call("check", self.source(source)), message=b"invalid \\x escape")

    def test_byte_exact_io(self):
        self.success(self.call("run", self.source('."\\0\\r\\n\\x1a\\xff";')), b"\0\r\n\x1a\xff")
        self.success(self.call("run", self.source(",&putchar(&getchar());."), input=b"\x1a\r"), b"\r\x1a")

    def test_readint_large_values_and_delimiter(self):
        p = self.source("&putint(&readint()); &putchar(&getchar());")
        for digits in ("123456789012345678901234567890", "-123456789012345678901234567890", "256", "+257"):
            self.success(self.call("run", p, input=(digits + "Z").encode()),
                         str(int(digits) % 256).encode() + b"Z")

    def test_stats_preserve_output_and_count(self):
        p = self.source('."ABC";')
        for flags in ((), ("--max-steps=4",), ("-t",)):
            r = self.call("run", p, "--stats", *flags)
            self.success(r, b"ABC")
            self.assertIn(b"compile_ms=", r.stderr)
            self.assertIn(b"run_ms=", r.stderr)
            self.assertIn(b"steps=4", r.stderr)
        self.failure(self.call("run", p, "--max-steps=3", "--stats"), 2, b"step limit exceeded")
        p = self.source('."' + "x" * 2050 + '";')
        r = self.call("run", p, "--stats")
        self.success(r, b"x" * 2050)
        self.assertIn(b"steps=2051", r.stderr)
        bfc = self.dir / "stats.bfc"
        self.success(self.call("build", p, "-o", bfc, "--stats"))
        r = self.call("exec", bfc, "--stats")
        self.success(r, b"x" * 2050)
        self.assertIn(b"load_ms=", r.stderr)

    def test_positive_transfer(self):
        p = self.source("+[+>+<]>.")
        for flags in ((), ("-O0",)):
            self.success(self.call("run", p, *flags), b"\xff")

    def test_all_odd_loop_increments(self):
        rng = random.Random(20261213)
        source, expected = [], bytearray()
        # Every invertible byte step; deterministic independent mathematical oracle.
        for step in range(1, 256, 2):
            initial = rng.randrange(256)
            factor = rng.randrange(-8, 9)
            iterations = (-initial * pow(step, -1, 256)) % 256
            source.append("+" * initial + "[" + "+" * step + ">" +
                          ("+" if factor >= 0 else "-") * abs(factor) + "<]>.[-]<")
            expected.append((iterations * factor) % 256)
        p = self.source("\n".join(source))
        for flags in ((), ("-O0",)):
            self.success(self.call("run", p, *flags), bytes(expected))
        bfc = self.dir / "odd.bfc"
        self.success(self.call("build", p, "-o", bfc))
        self.success(self.call("exec", bfc), bytes(expected))

    def test_randomized_multitarget_loops(self):
        rng = random.Random(713)
        source, expected = [">>"], bytearray()
        for _ in range(96):
            step = rng.choice(list(range(-15, 0, 2)) + list(range(1, 16, 2)))
            initial = rng.randrange(256)
            body = ("+" if step > 0 else "-") * abs(step)
            coefficients, position = {}, 0
            for _ in range(rng.randrange(1, 8)):
                offset = rng.choice((-2, -1, 1, 2))
                delta = rng.randrange(-10, 11)
                move = offset - position
                body += (">" if move > 0 else "<") * abs(move)
                body += ("+" if delta >= 0 else "-") * abs(delta)
                coefficients[offset] = coefficients.get(offset, 0) + delta
                position = offset
            body += ("<" if position > 0 else ">") * abs(position)
            iterations = (-initial * pow(step % 256, -1, 256)) % 256
            expected.extend((coefficients.get(i, 0) * iterations) % 256 for i in range(-2, 3))
            source.append("+" * initial + "[" + body + "]<<.>.>.>.>.[-]<[-]<[-]<[-]<[-]>>")
        p = self.source("\n".join(source))
        for flags in ((), ("-O0",)):
            self.success(self.call("run", p, "--tape=5", *flags), bytes(expected))

    def test_negative_transfer_and_even_step(self):
        p = self.source("++++++[-->+<]>.")
        for flags in ((), ("-O0",)):
            self.success(self.call("run", p, *flags), b"\x03")
        r = self.call("disasm", p)
        self.success(r)
        self.assertNotIn(b"TMULADD", r.stdout)
        p = self.source("+[-->+<]")
        for flags in ((), ("-O0",)):
            self.failure(self.call("run", p, "--max-steps=1000", *flags), 2, b"step limit exceeded")

    def test_zero_loop_skips_bounds_checks(self):
        for source in ("[->+<]", "[->><<]", "[-<+>]", "[+>+<]"):
            p = self.source(source)
            for flags in ((), ("-O0",)):
                self.success(self.call("run", p, "--tape=1", *flags), b"")

    def test_transient_and_cancelled_bounds(self):
        for source, tape in (("><", 1), ("<>", 2), ("+[->><<]", 2),
                             ("+[->+-<]", 1), ("+[-<+>]", 2)):
            p = self.source(source)
            for flags in ((), ("-O0",)):
                self.failure(self.call("run", p, "--tape", tape, *flags), 2, b"out of bounds")

    def test_runtime_location(self):
        p = self.source('// line one\n&putint(1/0);')
        r = self.call("run", p)
        self.failure(r, 2, b"division by zero")
        self.assertIn((str(p) + ":2: runtime error:").encode(), r.stderr)

    def test_symbol_rehash_and_shadowing(self):
        source = "\n".join(f"$v{i} = {i % 256};" for i in range(2500))
        source += '\n$v2499 += 1; &putint($v2499); ." ";'
        source += '? 1 { $v2499; $v2499 = 7; &putint($v2499); ." "; } &putint($v2499);'
        source += '!f($x) { $v2499; $v2499 = $x; ~ $v2499; } ." "; &putint(&f(9));'
        self.success(self.call("run", self.source(source)), b"196 7 196 9")

    def test_arithmetic_and_local_frames(self):
        p = self.source('''!f($a,$b) {
            $arr[3]; $arr[1] = $a; $arr[1] += $b; &putint($arr[1]); ." ";
            &putint($a+$b); ." "; &putint($a-$b); ." "; &putint($a*$b); ." ";
            &putint($a/$b); ." "; &putint($a%$b); ." "; &putint(-$a); ." ";
            &putint(!$a); ." "; &putint($a==$b); &putint($a!=$b); &putint($a<$b);
            &putint($a<=$b); &putint($a>$b); &putint($a>=$b); ."\\n";
        } &f(250,3); &f(3,3);''')
        self.success(self.call("run", p), b"253 253 247 238 83 1 6 0 010011\n6 6 0 9 1 0 253 0 100101\n")

    def test_array_constant_overflow(self):
        for expr in ("1000000000*1000000000*1000000000", "(-1000000000)*1000000000*1000000000"):
            self.failure(self.call("check", self.source(f"$a[{expr}];")), message=b"constant expression")

    def test_source_not_overwritten(self):
        p = self.source('."keep";')
        before = p.read_bytes()
        self.failure(self.call("build", p, "-o", p), message=b"overwrite")
        self.assertEqual(p.read_bytes(), before)
        self.failure(self.call("build", p, "-o", str(p.parent) + "/./case.bfpp"), message=b"overwrite")
        alias = self.dir / "alias.bfpp"
        os.link(p, alias)
        self.failure(self.call("build", p, "-o", alias), message=b"overwrite")
        os.link(p, p.with_suffix(".bfc"))
        self.failure(self.call("build", p), message=b"overwrite")
        self.assertEqual(p.read_bytes(), before)

    def test_superinstructions_preserve_stack_and_jump_entries(self):
        p = self.dir / "fused.bfc"
        # A jump into the PUSH after a fused LOAD must use the original code.
        data = bytecode([(7, 10, 0, 1), (31, 3, 0, 1), (10, 0, 0, 1),
                         (7, 3, 0, 1), (18, 0, 0, 1), (11, 0, 0, 1),
                         (10, 0, 0, 1), (36, 0, 0, 1), (0, 0, 0, 1)], globals_=1)
        p.write_bytes(data)
        for opts in ((), ("-t",), ("--max-steps=100",), ("--stats",)):
            self.success(self.call("exec", p, *opts), b"13")
        # Fusing cannot hide the overflow from the second original PUSH.
        p.write_bytes(bytecode([(7, 0, 0, 1)] * 8191 +
                              [(10, 0, 0, 2), (7, 1, 0, 3), (18, 0, 0, 3),
                               (11, 0, 0, 3), (0, 0, 0, 4)], globals_=1))
        for opts in ((), ("-t",), ("--max-steps=10000",)):
            r = self.call("exec", p, *opts)
            self.failure(r, 2, b"value stack overflow")
            self.assertIn(b":3: runtime error:", r.stderr)
        source = self.source('$x=7; $x+=3; &putint($x+4); !f($v) { $v-=1; ~ $v+2; } &putint(&f(4));')
        results = [self.call("run", source, "--stats", *opts) for opts in
                   ((), ("-t",), ("--max-steps=100",))]
        for r in results: self.success(r, b"145")
        counts = [r.stderr.split(b"steps=")[-1].strip() for r in results]
        self.assertEqual(len(set(counts)), 1)

    def test_jit_is_default_and_can_be_disabled(self):
        p = self.source('$x=0; @ $i=0 -> 3 { $x+=1; } &putint($x);')
        default = subprocess.run([str(BIN), "run", str(p), "--stats"], input=b"",
                                 stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=15)
        self.success(default, b"3")
        self.assertIn(b"stats: jit=", default.stderr)
        off = self.call("run", p, "--no-jit", "--stats")
        self.success(off, b"3")
        self.assertNotIn(b"stats: jit=", off.stderr)
        self.success(self.call("run", p, "--no-jit", "--jit"), b"3")
        last_off = self.call("run", p, "--jit", "--no-jit", "--stats")
        self.success(last_off, b"3")
        self.assertNotIn(b"stats: jit=", last_off.stderr)

    def test_jit_execution_and_stats(self):
        source = self.source('$x=0; @ $i=0 -> 200 { $x+=3; $x*=$i+1; } &putint($x);')
        plain = self.call("run", source, "--stats", jit=False)
        native = self.call("run", source, "--jit", "--stats")
        self.success(plain)
        self.success(native, plain.stdout)
        self.assertEqual(plain.stderr.split(b"steps=")[-1].strip(), native.stderr.split(b"steps=")[-1].strip())
        if platform.machine().lower() in ("amd64", "x86_64") and not os.environ.get("BFPP_EXPECT_NO_JIT"):
            self.assertIn(b"jit=on", native.stderr)
            self.assertRegex(native.stderr, rb"native_steps=[1-9][0-9]*")
        else:
            self.assertIn(b"jit=off", native.stderr)

    def test_jit_debug_and_limit_fallback(self):
        p = self.source('$x=0; @ $i=0 -> 3 { $x+=1; } &putint($x);')
        for flags, reason in ((("-t",), b"trace"), (("--max-steps=1000",), b"step-limit")):
            r = self.call("run", p, "--jit", "--stats", *flags)
            self.success(r, b"3")
            self.assertIn(b"jit=off reason=" + reason, r.stderr)
        for command in ("check", "build", "disasm"):
            self.failure(self.call(command, p, "--jit"), message=b"not supported")

    def test_jit_budget_fallback(self):
        p = self.source('."' + "x" * 70000 + '";')
        r = self.call("run", p, "--jit", "--stats")
        self.success(r, b"x" * 70000)
        self.assertIn(b"jit=off", r.stderr)

    def test_jit_invalid_fallthrough_and_local_address(self):
        p = self.dir / "invalid-native.bfc"
        p.write_bytes(bytecode([(7, 1, 0, 1)]))
        self.failure(self.call("exec", p, "--jit"), 2, b"program counter out of range")
        p.write_bytes(bytecode([(35, 0, 0, 1), (0, 0, 0, 2), (14, 65535, 0, 3), (7, 1, 0, 4), (18, 0, 0, 4), (8, 0, 0, 4), (9, 0, 0, 4), (37, 0, 0, 4)],
                              globals_=1, functions=(("f", 0, 65535, 2),)))
        self.failure(self.call("exec", p, "--jit"), 2, b"local variable address out of range")

    def test_jit_randomized_arithmetic(self):
        rng = random.Random(4096)
        source = ["!f($a,$b) { $value;"]
        expressions = ("$a+$b", "$a-$b", "$a*$b", "-$a", "!$a", "$a==$b", "$a!=$b",
                       "$a<$b", "$a<=$b", "$a>$b", "$a>=$b", "$a&&$b", "$a||$b")
        source += ["$value = " + e + "; &putchar($value);" for e in expressions]
        source += ["}"]
        expected = bytearray()
        for _ in range(100):
            a, b = rng.randrange(256), rng.randrange(256)
            source.append(f"&f({a},{b});")
            expected.extend(v % 256 for v in (a+b,a-b,a*b,-a,not a,a==b,a!=b,a<b,a<=b,a>b,a>=b,bool(a and b),bool(a or b)))
        p = self.source("\n".join(source))
        for flags in ((), ("--jit",)):
            self.success(self.call("run", p, *flags, jit=False), bytes(expected))
        bfc = self.dir / "native.bfc"
        self.success(self.call("build", p, "-o", bfc))
        self.success(self.call("exec", bfc, "--jit"), bytes(expected))

    def test_jit_vm_exit_errors(self):
        cases = (('."prefix"; $i=1; $a[3]; $a[$i+3]=1;', b"out of bounds"),
                 ('$x=1; $y=$x/0;', b"division by zero"),
                 ('!f($x) { $y=$x+1; ~ &f($y); } &f(0);', b"call stack overflow"))
        for source, message in cases:
            p = self.source(source)
            plain = self.call("run", p, jit=False)
            native = self.call("run", p, "--jit")
            self.failure(plain, 2, message)
            self.failure(native, 2, message)
            self.assertEqual(plain.stdout, native.stdout)

    def test_function_index_rehash_and_forward_calls(self):
        source = ["&putint(&f1999());"]
        source += [f"!f{i}() {{ ~ {i % 256}; }}" for i in range(2000)]
        p = self.source("\n".join(source))
        self.success(self.call("run", p), b"207")
        bfc = self.dir / "functions.bfc"
        self.success(self.call("build", p, "-o", bfc))
        self.success(self.call("exec", bfc, "--jit"), b"207")
        self.failure(self.call("check", self.source("!f() {} !f() {}")), message=b"already defined")

    def test_missing_bytecode(self):
        self.failure(self.call("exec", self.dir / "missing.bfc"), message=b"cannot open")

    def test_invalid_bytecode(self):
        # Opcode numbers intentionally pin the existing v1 format.
        cases = [
            (bytecode([]), b"header"),
            (bytecode([(255, 0, 0, 1)]), b"unknown opcode"),
            (bytecode([(31, 99, 0, 1)]), b"jump target"),
            (bytecode([(35, 1, 0, 1)]), b"function index"),
            (bytecode([(36, 9, 0, 1)]), b"builtin id"),
            (bytecode([(10, 1, 0, 1)], globals_=1), b"global address"),
            (bytecode([(12, 0, 2, 1)], globals_=1), b"global array"),
            (bytecode([(14, 2147483647, 0, 1)]), b"local address"),
            (bytecode([(16, 65535, 2, 1)]), b"local array"),
            (bytecode([(0, 0, 0, -1)]), b"negative source line"),
            (bytecode([(0, 0, 0, 1)], functions=(("f", 0, 0, 5),)), b"function entry"),
            (bytecode([(0, 0, 0, 1)]) + b"extra", b"trailing data"),
            (struct.pack("<4sHHIII", b"BFPP", 1, 0, 0, 0, 100000000), b"truncated payload"),
        ]
        p = self.dir / "invalid.bfc"
        for data, message in cases:
            p.write_bytes(data)
            for cmd in ("exec", "disasm"):
                with self.subTest(cmd=cmd, message=message):
                    self.failure(self.call(cmd, p), message=message)

    def test_truncated_bytecode(self):
        data = bytecode([(0, 0, 0, 1)], functions=(("f", 0, 0, 0),))
        p = self.dir / "truncated.bfc"
        for size in range(len(data)):
            p.write_bytes(data[:size])
            with self.subTest(size=size):
                self.failure(self.call("exec", p))

    def test_extreme_pointer_operands(self):
        p = self.dir / "pointer.bfc"
        for op in (2, 4):
            p.write_bytes(bytecode([(2, 1, 0, 1), (op, 2147483647, 2147483647, 2), (0, 0, 0, 3)]))
            self.failure(self.call("exec", p), 2, b"out of bounds")

    def test_v1_compatibility_and_stack_underflow(self):
        p = self.dir / "legacy.bfc"
        p.write_bytes(bytecode([(38, 65, 0, 1), (0, 0, 0, 1)]))
        self.success(self.call("exec", p), b"A")
        for op in range(18, 31):
            p.write_bytes(bytecode([(op, 0, 0, 1), (0, 0, 0, 1)]))
            self.failure(self.call("exec", p), 2, b"value stack underflow")

    def test_differential_control_arrays_and_calls(self):
        rng = random.Random(7134096)
        for case in range(24):
            initial, increment, count = rng.randrange(256), rng.randrange(256), rng.randrange(1, 24)
            source = f"""!f($n) {{ $a[4]; $a[1]=$n; ~ ($a[1]*3+7)%251; }}
                $x={initial}; $a[4]; @ $i=0 -> {count} {{
                    ? $i%2 {{ $x=&f($x); }} : {{ $x+={increment}; }}
                    $a[$i%4]=$x; &putchar($a[$i%4]);
                }} &putint($x);"""
            x, expected = initial, bytearray()
            for j in range(count):
                x = (((x * 3) % 256 + 7) % 256) % 251 if j % 2 else (x + increment) % 256
                expected.append(x)
            expected.extend(str(x).encode())
            p = self.source(source)
            bfc = self.dir / "differential.bfc"
            self.success(self.call("build", p, "-o", bfc))
            for cmd, path in (("run", p), ("exec", bfc)):
                for flags in (("--no-jit",), ("--jit",), ("--no-jit", "--max-steps=100000")):
                    with self.subTest(case=case, cmd=cmd, flags=flags):
                        self.success(self.call(cmd, path, *flags), bytes(expected))

    def test_output_internal_entry_and_native_errors(self):
        p = self.dir / "entries.bfc"
        # Jump directly into a cached literal, including binary bytes.
        p.write_bytes(bytecode([(31, 3, 0, 1), (38, 65, 0, 2), (38, 66, 0, 2)] +
                              [(38, i % 256, 0, 3) for i in range(2050)] + [(0, 0, 0, 4), (31, 0, 0, 5)]))
        for flags in (("--jit",), ("--no-jit",), ("--max-steps=3000",)):
            self.success(self.call("exec", p, *flags), bytes(i % 256 for i in range(2050)))
        for text, error in (("!f($x) { ~ &f($x); } &f(1);", b"overflow"),
                            ('!f() { $a[40000]; ~ &f(); } &f();', b"memory exhausted"),
                            ('!f($x) { ~ $x/0; } ."prefix"; &f(5);', b"division by zero")):
            src = self.source(text)
            results = [self.call("run", src, *flags) for flags in
                       (("--no-jit",), ("--jit",), ("--no-jit", "--max-steps=1000000"))]
            for r in results: self.failure(r, 2, error)
            self.assertEqual(len({(r.stdout, r.stderr) for r in results}), 1)

    def test_native_stack_peak_and_branch_entry(self):
        p = self.dir / "peak.bfc"
        # A block-wide guard must deopt before mutation and preserve the PUSH line.
        prefix = [(7, 0, 0, 1)] * 8191
        p.write_bytes(bytecode(prefix + [(10, 0, 0, 2), (7, 3, 0, 3),
                                         (20, 0, 0, 4), (11, 0, 0, 5), (0, 0, 0, 6)], globals_=1))
        for flags in (("--jit",), ("--no-jit",), ("--max-steps=10000",)):
            r = self.call("exec", p, *flags)
            self.failure(r, 2, b"value stack overflow")
            self.assertIn(b":3: runtime error:", r.stderr)

    def test_exhaustive_byte_arithmetic(self):
        expressions = ("$a+$b", "$a-$b", "$a*$b", "-$a", "!$a", "$a==$b", "$a!=$b",
                       "$a<$b", "$a<=$b", "$a>$b", "$a>=$b", "$a&&$b", "$a||$b")
        source = "!f($a,$b) { " + " ".join("&putchar(" + e + ");" for e in expressions) + " }"
        source += "@ $i=0 -> 255 { @ $j=0 -> 255 { &f($i,$j); } &f($i,255); }"
        source += "@ $j=0 -> 255 { &f(255,$j); } &f(255,255);"
        expected = bytearray()
        for a in range(256):
            for b in range(256):
                expected.extend(v % 256 for v in (a+b,a-b,a*b,-a,not a,a==b,a!=b,a<b,a<=b,a>b,a>=b,bool(a and b),bool(a or b)))
        p = self.source(source)
        for flags in (("--no-jit",), ("--jit",)):
            self.success(self.call("run", p, *flags), bytes(expected))

    def test_recursive_native_stats_and_frame_reset(self):
        p = self.source("""!even($x) { ? $x { ~ &odd($x-1); } ~ 1; }
            !odd($x) { ? $x { ~ &even($x-1); } ~ 0; }
            !f($x) { $a[3]; &putchar($a[0]); $a[0]=99; ~ &even($x); }
            @ $i=0 -> 20 { &putchar(&f($i)); }""")
        results = [self.call("run", p, "--stats", *flags) for flags in
                   (("--no-jit",), ("--jit",), ("--no-jit", "--max-steps=100000"))]
        for r in results: self.success(r, bytes(v for i in range(20) for v in (0, int(i % 2 == 0))))
        self.assertEqual(len({r.stderr.split(b"steps=")[-1].strip() for r in results}), 1)

    def test_native_extreme_operands_and_runtime_locations(self):
        p = self.dir / "native-edges.bfc"
        for op in (2, 4):
            for offset in (-2147483648, -65536, -1, 65536, 2147483647):
                p.write_bytes(bytecode([(7, 0, 0, 1), (9, 0, 0, 1), (op, offset, -2147483648, 3), (0, 0, 0, 4)]))
                results = [self.call("exec", p, flag) for flag in ("--jit", "--no-jit")]
                for r in results: self.failure(r, 2, b"out of bounds")
                self.assertEqual(results[0].stderr, results[1].stderr)
        # Local array index can fit its declaration but exceed remaining frame memory.
        p.write_bytes(bytecode([(35, 0, 0, 1), (0, 0, 0, 2), (7, 1, 0, 3),
                               (16, 65534, 2, 4), (9, 0, 0, 5), (7, 0, 0, 5), (37, 0, 0, 6)],
                              globals_=1, functions=(("f", 0, 65535, 2),)))
        for flag in ("--jit", "--no-jit"):
            r = self.call("exec", p, flag)
            self.failure(r, 2, b"local variable address")
            self.assertIn(b":4: runtime error:", r.stderr)

    def test_native_many_parameters(self):
        names = ",".join(f"$p{i}" for i in range(160))
        values = ",".join(str(i) for i in range(160))
        p = self.source(f"!f({names}) {{ $zero[5]; &putint($zero[4]); ~ $p0+$p79+$p159; }} &putint(&f({values}));")
        for flag in ("--jit", "--no-jit"):
            self.success(self.call("run", p, flag), b"0238")

    @unittest.skipUnless(Path("/dev/full").exists(), "requires /dev/full")
    def test_output_failure(self):
        p = self.source('@ $i=0 -> 10 { ."' + "x" * 3000 + '"; }')
        for flag in ("--jit", "--no-jit"):
            with open("/dev/full", "wb") as sink:
                r = subprocess.run([str(BIN), str(p), flag], stdout=sink, stderr=subprocess.PIPE, timeout=15)
            self.failure(r, 2, b"cannot write stdout")

    def test_native_frame_clear_sizes(self):
        source = []
        for i, size in enumerate((1,7,8,15,16,17,31,32,63,64,65,127,128,129,4096)):
            source.append(f"!f{i}($x) {{ $a[{size}]; &putchar($a[{size-1}]); $a[{size-1}]=$x; ~ $a[{size-1}]; }}")
            source.append(f"&putchar(&f{i}(13)); &putchar(&f{i}(27));")
        p = self.source("\n".join(source))
        for flag in ("--jit", "--no-jit"):
            self.success(self.call("run", p, flag), bytes((0,13,0,27)) * 15)


# Keep every original shell-test case separately visible in the portable suite.
for name in ("hello", "fib", "fizzbuzz", "arrays", "loop", "chars", "bf-hello"):
    for opt in (True, False):
        def example(self, name=name, opt=opt):
            self.success(self.call("run", f"examples/{name}.bfpp", *(() if opt else ("-O0",))),
                         (ROOT / f"tests/expected/{name}.txt").read_bytes())
        setattr(Regression, f"test_example_{name.replace('-', '_')}_{'optimized' if opt else 'O0'}", example)

for name, code, message, path, opts in (
    ("unknown_variable", 1, b"unknown variable 'y'", "tests/cases/unknown_var.bfpp", ()),
    ("division_by_zero", 2, b"division by zero", "tests/cases/divzero.bfpp", ()),
    ("array_bounds", 2, b"out of bounds", "tests/cases/bounds.bfpp", ()),
    ("syntax", 1, b"expected expression", "tests/cases/syntax.bfpp", ()),
    ("break_outside", 1, b"break outside of a loop", "tests/cases/break_outside.bfpp", ()),
    ("arity", 1, b"expects 1 argument", "tests/cases/arity.bfpp", ()),
    ("nested_function", 1, b"only allowed at top level", "tests/cases/nested_func.bfpp", ()),
    ("tape_bounds", 2, b"out of bounds", "examples/bf-hello.bfpp", ("--tape", "1")),
    ("step_limit", 2, b"step limit exceeded", "tests/cases/forever.bfpp", ("--max-steps", "100")),
):
    def error_case(self, code=code, message=message, path=path, opts=opts):
        self.failure(self.call("run", path, *opts), code, message)
    setattr(Regression, "test_error_" + name, error_case)

if __name__ == "__main__":
    unittest.main(verbosity=2)
