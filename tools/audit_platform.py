"""Offline kernel-symbol audit against the exact D30 Screen file. Not a kext link or load test."""

import d30
from stack import R, X, read

TOOL = "/opt/homebrew/opt/llvm/bin/llvm-nm"


def symbols(path):
    defs, refs = set(), set()
    for line in read(TOOL, str(path)).splitlines():
        parts = line.split()
        if len(parts) < 2:
            continue
        if parts[-2] == "U":
            refs.add(parts[-1])
        elif len(parts[-2]) == 1 and parts[-2].isalpha():
            defs.add(parts[-1])
    return defs, refs


def audit():
    base = R / ".local/backups"
    kernels = sorted(base.glob("D30-Screen-*/" + d30.KERNEL))
    if not kernels:
        raise FileNotFoundError("No local D30 Screen backup")
    path = kernels[-1]
    d30.require(d30.digest(path) == d30.HASH[d30.KERNEL], "unknown kernel, no symbol comparison")
    defs, _ = symbols(path)
    data = {}
    for name in ["libGaokunA690Platform.a", "libGaokunA690Ring.a"]:
        lib = X / "build/arm64e" / name
        ours, deps = symbols(lib)
        wanted = deps - ours
        d30.require(wanted and wanted <= defs, "unresolved imports " + repr(sorted(wanted - defs)))
        data[name] = sorted(wanted)
    return {"kernel_sha256": d30.HASH[d30.KERNEL], "matching_names_only": data}


if __name__ == "__main__":
    import json

    print(json.dumps(audit(), indent=2))
