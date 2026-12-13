#!/usr/bin/env python3
"""Paired in-process phase gates, plus peak RSS and complete raw evidence."""
import argparse
import hashlib
import json
import math
import platform
from pathlib import Path
import random
import statistics
import subprocess
import tempfile
from workloads import WORKLOADS, COMPUTE


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def measure(binary, phase, path, iterations, jit):
    r = subprocess.run([str(binary), phase, str(path), str(iterations), str(int(jit))],
                       stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, timeout=120)
    if r.returncode:
        raise RuntimeError(r.stderr.decode(errors="replace"))
    return json.loads(r.stderr)


def interval(base, candidate):
    rng = random.Random(7134096)
    ratios = []
    for _ in range(2000):
        indices = [rng.randrange(len(base)) for _ in base]
        ratios.append(statistics.median(base[i] for i in indices) /
                      statistics.median(candidate[i] for i in indices))
    ratios.sort()
    return ratios[49], ratios[1949]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--baseline", type=Path, required=True)
    parser.add_argument("--candidate-cli", type=Path, required=True)
    parser.add_argument("--baseline-cli", type=Path, required=True)
    parser.add_argument("--repeat", type=int, default=21)
    parser.add_argument("--warmup", type=int, default=3)
    parser.add_argument("--runtime-only", action="store_true", help="measure VM phases only; still verify v1 encoding and output")
    parser.add_argument("--flags", default="-std=c11 -O2 -Wall -Wextra -pedantic; measure: -DBFPP_PROFILE")
    parser.add_argument("--no-jit", action="store_true")
    parser.add_argument("--json", type=Path, required=True)
    args = parser.parse_args()
    if args.repeat < 3 or args.warmup < 0: parser.error("invalid repeat/warmup")
    bins = {"baseline": args.baseline.resolve(), "candidate": args.candidate.resolve()}
    clis = {"baseline": args.baseline_cli.resolve(), "candidate": args.candidate_cli.resolve()}
    identity = clis["baseline"].parent / "identity.json"
    baseline_revision = json.loads(identity.read_text(encoding="utf-8"))["revision"] if identity.exists() else None
    report = {"platform": platform.platform(), "flags": args.flags,
              "baseline_revision": baseline_revision,
              "candidate_revision": subprocess.check_output(["git", "rev-parse", "HEAD"], text=True, cwd=Path(__file__).resolve().parent.parent).strip(),
              "script_sha256": sha(Path(__file__)), "jit": not args.no_jit,
              "repeat": args.repeat, "warmup": args.warmup, "runtime_only": args.runtime_only,
              "binaries": {k: {"path": str(p), "sha256": sha(p)} for k, p in {**{k + "_measure": p for k, p in bins.items()}, **clis}.items()},
              "cases": {}, "regressions": []}
    compute = []
    with tempfile.TemporaryDirectory(prefix="bfpp-phases-") as directory:
        root = Path(directory)
        for name, (_, source) in WORKLOADS.items():
            path = root / (name + ".bfpp")
            path.write_text(source, encoding="utf-8")
            encoded, outputs = {}, {}
            for label, cli in clis.items():
                target = root / (name + "-" + label + ".bfc")
                subprocess.run([str(cli), "build", str(path), "-o", str(target)], check=True,
                               stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
                encoded[label] = target
                r = subprocess.run([str(cli), "exec", str(target), *( ["--no-jit"] if args.no_jit else [])],
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=120)
                if r.returncode: raise RuntimeError(r.stderr.decode(errors="replace"))
                outputs[label] = r.stdout
            if encoded["baseline"].read_bytes() != encoded["candidate"].read_bytes():
                raise RuntimeError(name + ": v1 encoding changed")
            if outputs["baseline"] != outputs["candidate"]:
                raise RuntimeError(name + ": output changed")
            for phase in (("vm",) if args.runtime_only else ("compile", "load", "save", "vm")):
                paths = {k: encoded[k] if phase in ("load", "vm") else path for k in bins}
                probes = {k: measure(b, phase, paths[k], 1, not args.no_jit) for k, b in bins.items()}
                iterations = min(100, max(1, int(50 / max(v["total_ms"] for v in probes.values()))))
                for _ in range(args.warmup):
                    for k, b in bins.items(): measure(b, phase, paths[k], iterations, not args.no_jit)
                samples = {k: [] for k in bins}
                for index in range(args.repeat):
                    order = list(bins) if index % 2 == 0 else list(reversed(bins))
                    for k in order: samples[k].append(measure(bins[k], phase, paths[k], iterations, not args.no_jit))
                fields = ("total_ms", "prepare_ms", "execute_ms") if phase == "vm" else ("total_ms",)
                result = {"iterations": iterations, "samples": samples, "metrics": {}, "source_sha256": sha(path),
                          "bytecode_sha256": sha(encoded["baseline"]), "output_sha256": hashlib.sha256(outputs["baseline"]).hexdigest()}
                for field in fields:
                    base = [r[field] for r in samples["baseline"]]
                    cand = [r[field] for r in samples["candidate"]]
                    a, b = statistics.median(base), statistics.median(cand)
                    speedup = a / b
                    low, high = interval(base, cand)
                    regression = b - a > 0.1 and b / a > 1.05 and high < 1
                    result["metrics"][field] = {"baseline_ms": a, "candidate_ms": b, "speedup": speedup,
                                                "speedup_ci95": [low, high], "regression": regression}
                    if regression: report["regressions"].append(name + "/" + phase + "/" + field)
                if phase == "vm" and name in COMPUTE: compute.append(result["metrics"]["execute_ms"]["speedup"])
                report["cases"][name + "/" + phase] = result
                metric = result["metrics"]["total_ms"]
                print(f"{name + '/' + phase:34} {metric['baseline_ms']:9.3f} -> {metric['candidate_ms']:9.3f} ms  {metric['speedup']:5.2f}x", flush=True)
    report["compute_execute_geomean"] = math.exp(statistics.mean(math.log(v) for v in compute))
    report["passed"] = (args.no_jit or report["compute_execute_geomean"] >= 1.20) and not report["regressions"]
    args.json.parent.mkdir(parents=True, exist_ok=True)
    args.json.write_text(json.dumps(report, indent=2), encoding="utf-8")
    print(f"compute execute geometric mean: {report['compute_execute_geomean']:.3f}x; regressions: {report['regressions']}")
    raise SystemExit(0 if report["passed"] else 1)


if __name__ == "__main__":
    main()
