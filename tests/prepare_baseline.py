#!/usr/bin/env python3
"""Build a pinned baseline and timing-only harness from Git, outside tracked files."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parent.parent


def below(path, parent):
    try:
        path.relative_to(parent)
        return True
    except ValueError:
        return False


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ref", default="ff3736d")
    parser.add_argument("--out", type=Path, default=Path(".cache/baseline"))
    parser.add_argument("--cc", default="gcc")
    args = parser.parse_args()
    out = args.out.resolve()
    if not any(below(out, ROOT / name) for name in (".cache", "build")):
        parser.error("output must be a new directory below this workspace's .cache or build")
    if out.exists() and any(out.iterdir()): parser.error("output directory must be empty")
    revision = subprocess.check_output(["git", "rev-parse", args.ref], cwd=ROOT, text=True).strip()
    files = subprocess.check_output(["git", "ls-tree", "-r", "--name-only", revision], cwd=ROOT, text=True).splitlines()
    for name in files:
        path = out / name
        if not below(path.resolve(), out): parser.error("invalid Git tree path")
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(subprocess.check_output(["git", "show", revision + ":" + name], cwd=ROOT))
    vm = out / "src/vm.c"
    original_sha = hashlib.sha256(vm.read_bytes()).hexdigest()
    source = vm.read_text()
    markers = ("    VM vm;", "    for (;;) {\n        Insn in;", "            if (stats && jitRequested)")
    if any(source.count(marker) != 1 for marker in markers):
        parser.error("baseline VM shape is unsupported by the timing-only instrumentation")
    source = source.replace('#include <string.h>', '#include <string.h>\n#include "bfpp/platform.h"\n#ifdef BFPP_PROFILE\nextern double bfpp_prepare_seconds, bfpp_execute_seconds;\n#endif')
    source = source.replace(markers[0], '#ifdef BFPP_PROFILE\n    double profileStart = now_seconds(), executionStart;\n#endif\n    VM vm;')
    source = source.replace(markers[1], '#ifdef BFPP_PROFILE\n    executionStart = now_seconds();\n    bfpp_prepare_seconds = executionStart - profileStart;\n#endif\n' + markers[1])
    source = source.replace(markers[2], '#ifdef BFPP_PROFILE\n            bfpp_execute_seconds = now_seconds() - executionStart;\n#endif\n' + markers[2])
    vm.write_text(source, encoding="utf-8")
    common = [args.cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-pedantic", "-I" + str(out / "include"), "-I" + str(out / "src")]
    sources = [str(p) for p in sorted((out / "src").glob("*.c"))]
    suffix = ".exe" if os.name == "nt" else ""
    cli = [*common, *sources, "-o", str(out / ("bfpp" + suffix))]
    measure = [*common, "-DBFPP_PROFILE", str(ROOT / "tests/measure.c"), *[p for p in sources if Path(p).name != "cli.c"],
               "-o", str(out / ("measure" + suffix)), *(["-lpsapi"] if os.name == "nt" else [])]
    for command in (cli, measure): subprocess.run(command, cwd=ROOT, check=True)
    metadata = {"revision": revision, "original_vm_sha256": original_sha,
                "instrumented_vm_sha256": hashlib.sha256(vm.read_bytes()).hexdigest(), "commands": [cli, measure]}
    (out / "identity.json").write_text(json.dumps(metadata, indent=2), encoding="utf-8")
    print(str(out))


if __name__ == "__main__":
    main()
