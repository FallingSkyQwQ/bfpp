#!/usr/bin/env python3
"""Reproducible end-to-end/VM benchmarks; timing includes process startup.
Usage: python tests/benchmark.py ./bfpp [--baseline /path/to/old/bfpp] [--repeat 5] [--jit]
"""
import argparse
from pathlib import Path
import statistics
import subprocess
import tempfile
import time


def run(binary, args, capture=False):
    start = time.perf_counter()
    r = subprocess.run([str(binary), *map(str, args)], stdout=subprocess.PIPE if capture else subprocess.DEVNULL,
                       stderr=subprocess.PIPE, timeout=120)
    if r.returncode:
        raise RuntimeError(r.stderr.decode(errors="replace"))
    return time.perf_counter() - start, r.stdout


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--baseline", type=Path)
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--jit", action="store_true", help="compare candidate JIT against baseline VM")
    modes.add_argument("--no-jit", action="store_true", help="benchmark the interpreter")
    parser.add_argument("--warmup", type=int, default=3)
    parser.add_argument("--json", type=Path, help="save all samples and binary identities")
    parser.add_argument("--repeat", type=int, default=21)
    args = parser.parse_args()
    if args.repeat < 1:
        parser.error("--repeat must be positive")
    binaries = {"candidate": args.binary.resolve()}
    if args.baseline:
        binaries = {"baseline": args.baseline.resolve(), **binaries}
    supports_no_jit = {label: b"--no-jit" in run(binary, ("--help",), capture=True)[1]
                       for label, binary in binaries.items()}
    from workloads import WORKLOADS
    workloads = WORKLOADS
    import hashlib, json, platform
    report = {"platform": platform.platform(), "binaries": {k: {"path": str(v), "sha256": hashlib.sha256(v.read_bytes()).hexdigest()} for k, v in binaries.items()}, "cases": {}}
    with tempfile.TemporaryDirectory(prefix="bfpp-bench-") as tmp:
        tmp = Path(tmp)
        for index, (name, (command, source)) in enumerate(workloads.items()):
            path = tmp / f"case{index}.bfpp"
            path.write_text(source, encoding="utf-8")
            commands, outputs = {}, {}
            for label, binary in binaries.items():
                target = path
                if command == "exec":
                    target = tmp / f"case{index}-{label}.bfc"
                    run(binary, ("build", path, "-o", target))
                flags = ()
                if label == "candidate" and args.jit: flags = ("--jit",)
                elif args.no_jit or (label == "baseline" and args.jit):
                    if supports_no_jit[label]: flags = ("--no-jit",)
                commands[label] = (command, target, *flags)
                _, outputs[label] = run(binary, commands[label], capture=True)
            if len(set(outputs.values())) != 1:
                raise RuntimeError(f"{name}: baseline/candidate output mismatch")
            for _ in range(args.warmup):
                for label in binaries: run(binaries[label], commands[label])
            samples = {label: [] for label in binaries}
            # Alternate order to reduce systematic warm-cache/order bias.
            for repeat in range(args.repeat):
                labels = list(binaries)
                if repeat % 2:
                    labels.reverse()
                for label in labels:
                    elapsed, _ = run(binaries[label], commands[label])
                    samples[label].append(elapsed * 1000)
            medians = {label: statistics.median(values) for label, values in samples.items()}
            text = "  ".join(f"{label}={value:.2f} ms" for label, value in medians.items())
            if "baseline" in medians:
                text += f"  speedup={medians['baseline'] / medians['candidate']:.2f}x"
            report["cases"][name] = {"samples_ms": samples, "medians_ms": medians, "output_sha256": hashlib.sha256(next(iter(outputs.values()))).hexdigest(), "commands": {k: list(map(str, v)) for k, v in commands.items()}}
            print(f"{name:32} {text}", flush=True)

    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps(report, indent=2), encoding="utf-8")


if __name__ == "__main__":
    main()
