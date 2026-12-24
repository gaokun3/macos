"""Build only the pinned Galaxy Tab S8 ath11k core for Gaokun3. No kext or device writes.

Upstream: Jakjjeong/UniXNU-gts8wifi, scripts/build-gts8-wifi.py and drivers/Ath11kWifi
(BSD-2-Clause-Patent). Linux and the other upstream components retain their licenses.
All exported sources, dependency checkouts and artifacts stay in the ignored build tree.
"""
import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import subprocess as sp
import sys
from tempfile import TemporaryDirectory

if __package__:
    from .upstream import GTS, GTS_REV, ROOT, export
else:
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
    from upstream import GTS, GTS_REV, ROOT, export

OUT = ROOT / ".build/wifi"
MODULE = OUT / "Ath12kWifi"
MODULE_REV = "61c3fac122ccfdc54c4adc70eae93c545918928c"
RECIPE_HASH = "ae0eea910e60a9d0feddf1b8c78fc090021592b2b9063182b9f2ba9ca620bbb0"
TARGET = "arm64e-apple-ios27.0"


def require(ok, reason):
    if not ok:
        raise SystemExit(reason)


def output(*cmd):
    return sp.check_output(cmd, text=True).strip()


def recipe(gts, temp):
    # Use the exact upstream object list, per-source flags and symbol namespacing.
    # Leave out the SM8450 PCIe, MMIO, MSI, firmware and en0 implementations.
    src = gts / "scripts/build-gts8-wifi.py"
    require(hashlib.sha256(src.read_bytes()).hexdigest() == RECIPE_HASH, "Review upstream build recipe first")
    text = src.read_text()
    imports = text[text.index("import hashlib"):text.index("from kernel_target")]
    build = text[text.index("clang = subprocess.check_output"):text.index("for name in ('Gts8WifiStack'")]
    # Remove this run's private scratch path from the driver's __FILE__ strings.
    build = build.replace("jobs = []", "flags.append('-ffile-prefix-map=' + str(OUT) + '=.')\njobs = []", 1)
    script = temp / "compile.py"
    script.write_text(imports + f"""
TRIPLE = {TARGET!r}
OUT = Path(__file__).parent
module = OUT / 'module'
objects = []
def require(ok, reason):
    if not ok:
        raise SystemExit(reason)
""" + build)
    sp.run([sys.executable, "-B", script], check=True)


def check(temp):
    native = ROOT / ".build/native"
    cand = native / "candidate"
    objects = sorted((temp / "driver").glob("*.o"))
    require(len(objects) == 110, "Unexpected number of upstream objects")
    joined = temp / "core.o"
    sp.run(["xcrun", "ld", "-arch", "arm64e", "-r", "-platform_version", "ios",
            "27.0", "27.0", "-o", joined, *objects], check=True)
    nm = Path(output("brew", "--prefix", "llvm")) / "bin/llvm-nm"
    def defined(path):
        return set(output(nm, "-gj", "--defined-only", path).splitlines())
    core = defined(joined)
    needed = set(output(nm, "-uj", joined).splitlines()) - core
    if cand.is_file():
        sha = cand.read_text().strip()
        kernel = native / sha / "kernel.macho"
        require(hashlib.sha256(kernel.read_bytes()).hexdigest() == sha, "Native candidate digest mismatch")
        have = defined(kernel)
        require(not needed - have, f"Missing imports: {sorted(needed - have)}")
        require(not core & have or "_gaokun_ath_report" in have, "Unexpected core symbols in kernel")
    else:
        sha = "bootstrap"
    for api in ("start", "step", "scan", "connect", "tx_packet", "poll", "stop"):
        require("_nw_wifi_" + api in core, f"Missing upstream API {api}")
    archive = temp / "libAth11kCore.a"
    sp.run(["xcrun", "ar", "rcs", archive, *objects], check=True, env=dict(os.environ, ZERO_AR_DATE="1"))
    identity = json.loads((temp / "module/out/source-identity.json").read_text())
    report = dict(scope="host-only, no board owner or final link", target=TARGET, kernel=sha,
                  gts8wifi=GTS_REV, module=MODULE_REV, source_lock=identity["source_lock_sha256"],
                  sha256=hashlib.sha256(archive.read_bytes()).hexdigest(), objects=len(objects),
                  imports=sorted(needed), unresolved=[], collisions=[])
    result = temp / "ath11k.json"
    result.write_text(json.dumps(report, indent=2) + "\n")
    for file in (archive, result):
        file.replace(OUT / file.name)
    print(f"ath11k core: {len(objects)} objects, {len(needed)} imports, 0 unresolved, 0 collisions. Host only.")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--fetch", action="store_true", help="only prepare the pinned source cache")
    args = ap.parse_args()
    OUT.mkdir(exist_ok=True, parents=True)
    lock = (OUT / "build.lock").open("a")
    fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    with TemporaryDirectory(dir=OUT) as directory:
        temp = Path(directory)
        gts = temp / "gts"
        export(GTS, GTS_REV, gts, "drivers/Ath11kWifi", "scripts/build-gts8-wifi.py")
        overlay = gts / "drivers/Ath11kWifi"
        if MODULE.exists():
            require(output("git", "-C", MODULE, "rev-parse", "HEAD") == MODULE_REV and
                    not output("git", "-C", MODULE, "status", "--porcelain"), "Preserve modified source cache")
        if args.fetch:
            sp.run([sys.executable, "-B", overlay / "fetch.py", MODULE], check=True)
            return
        require(MODULE.is_dir(), "Run make ath11k-fetch first")
        mod = temp / "module"
        export(MODULE, MODULE_REV, mod)
        (mod / "deps").symlink_to(MODULE / "deps", target_is_directory=True)
        sp.run([sys.executable, "-B", "tools/fetch-sources.py", "--check"], cwd=mod, check=True)
        sp.run(["bash", "tools/prepare.sh"], cwd=mod, check=True)
        sp.run([sys.executable, "-B", overlay / "setup.py", mod, "--prepare"], check=True)
        recipe(gts, temp)
        check(temp)


if __name__ == "__main__":
    main()
