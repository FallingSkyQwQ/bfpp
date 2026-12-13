#!/usr/bin/env python3
"""Run the pinned languages3 workload and its C/Python references locally.
Never truncate byte-sized values; benchmark exit codes and output are checked.
Timings include startup/input/load/JIT, not ahead-of-time bytecode compilation.
"""
import argparse
import hashlib
import json
import platform
from pathlib import Path
import random
import re
import statistics
import subprocess
import sys
import time
import urllib.request
from levenshtein_support import UPSTREAM_REVISION, encode_input, expected_output, oracle
ROOT = Path(__file__).resolve().parent.parent
ASSET_SHA256 = {
    "input.txt": "206de246aad282fe46b4837225d511ac40a6c2af4bb8b6789da32e7d9ec7e733",
    "reference.c": "1cafa8b6c8c8fa943db03ec70ac7a79c3fe347c1b1f52d1f3dfb7428c0432d85",
    "reference.py": "8d29e0c68f858c487d7ebd6eea8894c871c7f63b0c9dae65f8cc67beb89850c9",
}
BASE = "https://raw.githubusercontent.com/bddicken/languages/" + UPSTREAM_REVISION + "/"

def digest(data):
    return hashlib.sha256(data).hexdigest()

def fetch(directory, remote, name):
    path = directory / name
    if not path.exists():
        request = urllib.request.Request(BASE + remote, headers={"User-Agent": "bfpp-benchmark"})
        path.write_bytes(urllib.request.urlopen(request, timeout=30).read())
    if digest(path.read_bytes()) != ASSET_SHA256[name]:
        raise RuntimeError("cached upstream asset does not match the pinned snapshot: " + str(path))
    return path

def execute(command, stdin=b"", timeout=180):
    start = time.perf_counter()
    result = subprocess.run(list(map(str, command)), input=stdin, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=timeout, cwd=ROOT)
    elapsed = (time.perf_counter() - start) * 1000
    if result.returncode:
        raise RuntimeError(f"{command}: exit {result.returncode}: {result.stderr.decode(errors='replace')}")
    return elapsed, result

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--cc", default="gcc")
    parser.add_argument("--repeat", type=int, default=7)
    parser.add_argument("--warmup", type=int, default=2)
    parser.add_argument("--out", type=Path, default=ROOT / ".cache/levenshtein")
    parser.add_argument("--measure", type=Path, help="optional BFPP_PROFILE harness, one execution per process")
    args = parser.parse_args()
    if args.repeat < 2 or args.warmup < 0: parser.error("invalid repeat/warmup")
    binary, out = args.binary.resolve(), args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    input_path = fetch(out, "levenshtein/input.txt", "input.txt")
    c_path = fetch(out, "levenshtein/c/code.c", "reference.c")
    python_path = fetch(out, "levenshtein/py/code.py", "reference.py")
    words = input_path.read_text(encoding="ascii").split()
    data = encode_input(words)
    expected = oracle(words)
    output = expected_output(expected)
    (out / "stdin.bin").write_bytes(data)
    (out / "stdin-verify.bin").write_bytes(encode_input(words, True))
    (out / "expected-output.txt").write_bytes(output)
    bytecode = out / "program.bfc"
    execute([binary, "build", ROOT / "examples/levenshtein.bfpp", "-o", bytecode])
    c_binary = out / ("reference.exe" if platform.system() == "Windows" else "reference")
    compile_command = [args.cc, "-std=c11", "-O3", "-Wall", "-Wextra", "-pedantic", str(c_path), "-o", str(c_binary)]
    subprocess.run(compile_command, check=True, cwd=ROOT)
    verification = {}
    for mode in ("--jit", "--no-jit"):
        _, r = execute([binary, "exec", bytecode, mode], encode_input(words, True))
        lines = r.stdout.splitlines()
        actual = [int(high) * 256 + int(low) for high, low in (line.split() for line in lines[:-2])]
        if actual != expected or b"\n".join(lines[-2:]) + b"\n" != output:
            raise RuntimeError(mode + ": full pairwise verification failed")
        verification[mode] = {"pairs": len(actual), "maximum": max(actual), "sum": sum(actual), "distance_sha256": digest(b"".join(n.to_bytes(2, "little") for n in actual))}
    _, stats = execute([binary, "exec", bytecode, "--jit", "--stats"], data)
    if stats.stdout != output: raise RuntimeError("stats changed output")
    jit = re.search(rb"stats: jit=(on|off) reason=([^ ]+)", stats.stderr)
    commands = {
        "C reference -O3": ([c_binary, *words], b""),
        "Python reference": ([sys.executable, python_path, *words], b""),
        "bfpp bytecode JIT": ([binary, "exec", bytecode, "--jit"], data),
        "bfpp bytecode VM": ([binary, "exec", bytecode, "--no-jit"], data),
        "bfpp source JIT": ([binary, "run", ROOT / "examples/levenshtein.bfpp", "--jit"], data),
    }
    samples = {name: [] for name in commands}
    for _ in range(args.warmup):
        for command, stdin in commands.values():
            _, r = execute(command, stdin)
            if r.stdout.replace(b"\r\n", b"\n") != output: raise RuntimeError("reference/output mismatch")
    rng = random.Random(20261213)
    for _ in range(args.repeat):
        order = list(commands); rng.shuffle(order)
        for name in order:
            elapsed, r = execute(*commands[name])
            if r.stdout.replace(b"\r\n", b"\n") != output: raise RuntimeError(name + ": incorrect output")
            samples[name].append(elapsed)
    cpu = platform.processor()
    if Path("/proc/cpuinfo").exists():
        cpu = next((line.split(":", 1)[1].strip() for line in Path("/proc/cpuinfo").read_text().splitlines() if line.startswith("model name")), cpu)
    report = {
        "upstream_revision": UPSTREAM_REVISION, "platform": platform.platform(), "cpu": cpu,
        "bfpp_revision": subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip(),
        "python_version": sys.version, "compiler": subprocess.check_output([args.cc, "--version"], text=True).splitlines()[0],
        "reference_compile_command": compile_command, "repeat": args.repeat, "warmup": args.warmup,
        "input": {"count": len(words), "lengths": list(map(len, words)), "pairs": len(expected), "dp_cells": sum(len(a) * len(b) for i, a in enumerate(words) for j, b in enumerate(words) if i != j), "min_distance": min(expected), "max_distance": max(expected), "distance_sum": sum(expected)},
        "hashes": {"input": digest(input_path.read_bytes()), "reference_c_source": digest(c_path.read_bytes()), "reference_python_source": digest(python_path.read_bytes()), "bfpp_source": digest((ROOT / "examples/levenshtein.bfpp").read_bytes()), "bfpp_bytecode": digest(bytecode.read_bytes()), "bfpp_binary": digest(binary.read_bytes()), "reference_binary": digest(c_binary.read_bytes()), "expected_output": digest(output)},
        "verification": verification, "jit": {"active": bool(jit and jit[1] == b"on"), "stats": stats.stderr.decode(errors="replace")},
        "interface_difference": "C/Python use argv; BFPP uses validated byte-length-prefixed stdin and copies the selected strings into byte-array scratch buffers. Distances/counters are multi-byte, not modulo 256.",
        "results": {},
    }
    for name, values in samples.items():
        result = {"mean_ms": statistics.mean(values), "stdev_ms": statistics.stdev(values), "median_ms": statistics.median(values), "min_ms": min(values), "max_ms": max(values), "samples_ms": values, "command": list(map(str, commands[name][0]))}
        report["results"][name] = result
        print(f"{name:23} {result['mean_ms']:9.2f} +/- {result['stdev_ms']:6.2f} ms  median={result['median_ms']:.2f}", flush=True)
    if args.measure:
        report["profiles"] = {}
        for name, requested in (("jit", "1"), ("vm", "0")):
            values = []
            for _ in range(args.repeat):
                _, r = execute([args.measure.resolve(), "vm", bytecode, "1", requested], data)
                if r.stdout != output: raise RuntimeError("profile output mismatch")
                values.append(json.loads(r.stderr))
            report["profiles"][name] = {key: statistics.median(v[key] for v in values) for key in values[0]}
            report["profiles"][name]["samples"] = values
    filename = "windows.json" if platform.system() == "Windows" else "linux.json"
    (out / filename).write_text(json.dumps(report, indent=2), encoding="utf-8")
    print(output.decode(), end="")
    print("All ordered pairwise distances verified in both backends; report: " + str(out / filename))

if __name__ == "__main__":
    main()
