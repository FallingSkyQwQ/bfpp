#!/usr/bin/env python3
"""Build isolated correctness/fallback variants; optionally run GCC sanitizers."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import subprocess
import sys

ROOT = Path(__file__).resolve().parent.parent


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default="gcc")
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    out = ROOT / ".cache" / ("verify-" + platform.system().lower())
    out.mkdir(parents=True, exist_ok=True)
    common = [args.cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-pedantic", "-Iinclude", "-Isrc"]
    sources = [str(p.relative_to(ROOT)) for p in sorted((ROOT / "src").glob("*.c"))]
    variants = {"normal": [], "no-jit": ["-DBFPP_NO_JIT"],
                "reference": ["-DBFPP_NO_JIT", "-DBFPP_REFERENCE_VM"],
                "budget": ["-DEXEC_MAX_BYTES=0", "-DJIT_MAX_BYTES=0"],
                "allocation-failure": ["-DBFPP_OPT_ALLOC_FAIL"],
                "executable-memory-failure": ["-DBFPP_JIT_MEMORY_FAIL"]}
    if args.sanitize:
        variants["sanitizers"] = ["-DBFPP_NO_JIT", "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-no-pie"]
    results = {}
    for name, flags in variants.items():
        binary = out / (name + (".exe" if os.name == "nt" else ""))
        cmd = [*common, *flags, *sources, "-o", str(binary)]
        subprocess.run(cmd, cwd=ROOT, check=True)
        env = dict(os.environ)
        if name != "normal": env["BFPP_EXPECT_NO_JIT"] = "1"
        if name == "sanitizers":
            # Expected compile/runtime failures intentionally exit without unwinding.
            env["ASAN_OPTIONS"] = "detect_leaks=0:halt_on_error=1"
            env["UBSAN_OPTIONS"] = "halt_on_error=1:print_stacktrace=1"
        modes = [[], ["--no-jit"], ["--jit"]] if name == "normal" else [[]]
        for mode in modes:
            r = subprocess.run([sys.executable, "tests/run_tests.py", str(binary), *mode], cwd=ROOT,
                               env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            label = name + (mode[0] if mode else "")
            (out / (label + ".log")).write_bytes(r.stdout)
            print(label + ": " + ("PASS" if r.returncode == 0 else "FAIL"), flush=True)
            if r.returncode:
                print(r.stdout.decode(errors="replace"))
                raise SystemExit(r.returncode)
        if name == "sanitizers":
            env["ASAN_OPTIONS"] = "detect_leaks=1:halt_on_error=1"
            for source in sorted((ROOT / "examples").glob("*.bfpp")):
                subprocess.run([str(binary), str(source)], cwd=ROOT, env=env, stdout=subprocess.DEVNULL, check=True)
        if name in ("normal", "sanitizers"):
            core = out / ("core-" + name + (".exe" if os.name == "nt" else ""))
            subprocess.run([*common, *flags, "tests/core_tests.c", *[p for p in sources if Path(p).name != "cli.c"], "-o", str(core)], cwd=ROOT, check=True)
            subprocess.run([str(core)], cwd=ROOT, env=env, check=True)
            print("core-" + name + ": PASS", flush=True)
        results[name] = {"command": cmd, "sha256": hashlib.sha256(binary.read_bytes()).hexdigest()}
    (out / "results.json").write_text(json.dumps(results, indent=2), encoding="utf-8")


if __name__ == "__main__":
    main()
