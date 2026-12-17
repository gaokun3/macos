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
    d30.require(
        d30.digest(path) == d30.HASH[d30.KERNEL], "unknown kernel, no symbol comparison"
    )
    defs, _ = symbols(path)
    data = {}
    # Both archives are force-loaded by the same XNU link. The CP adapter
    # now calls startKit and the PAS verifier from the platform archive.
    archives = {
        name: symbols(X / "build/arm64e" / name)
        for name in ("libGaokunA690Platform.a", "libGaokunA690Ring.a")
    }
    provided = set().union(*(ours for ours, _ in archives.values()))
    for name, (_, deps) in archives.items():
        wanted = deps - provided
        d30.require(
            wanted and wanted <= defs,
            "unresolved imports " + repr(sorted(wanted - defs)),
        )
        data[name] = sorted(wanted)
    return {"kernel_sha256": d30.HASH[d30.KERNEL], "matching_names_only": data}


if __name__ == "__main__":
    import json

    print(json.dumps(audit(), indent=2))
