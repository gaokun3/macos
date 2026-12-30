# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run ADSP board tests against the pinned sheng and Gaokun3 R35 code."""
from pathlib import Path
import sys
import subprocess as sp
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/_lib"))
import adsp
from platform_a690 import MMU

def hosts(work):
    native = ROOT / "board/gaokun3/native"
    flags = ["-O1", "-g", "-Wall", "-Wextra", "-Werror",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
    def cc(src, *opts):
        obj = work / (src.stem+".o")
        sp.run(["xcrun", "clang", "-std=c11", *flags, *opts, "-c", src, "-o", obj], check=True)
        return obj
    sp.run(["xcrun", "clang", "-std=c11", *flags, ROOT/"tests/adsp_efi_host.c",
            "-o", work/"efi"], check=True)
    sp.run([work/"efi"], check=True)
    stubs = work / "efi_stubs"
    stubs.mkdir(exist_ok=True)
    for hdr in ("efi.h", "efilib.h", "UniXNULoader.h", "qebspil.h"):
        (stubs / hdr).write_text("/* host test mock provided by adsp_trial_host.c */\n")
    for tag, ha, hs, hn in (
        ("adsp", 1, 0, 0),
        ("slpi", 0, 1, 0),
        ("nsp0", 0, 0, 1),
        ("adsp_slpi", 1, 1, 0),
        ("adsp_nsp0", 1, 0, 1),
        ("slpi_nsp0", 0, 1, 1),
        ("all3", 1, 1, 1),
    ):
        exe = work / f"trial_{tag}"
        sp.run(["xcrun", "clang", "-std=c11", "-fshort-wchar", *flags,
                f"-DGK_HAS_ADSP={ha}", f"-DGK_HAS_SLPI={hs}", f"-DGK_HAS_NSP0={hn}",
                "-I", stubs, "-I", ROOT/"efi/adsp",
                ROOT/"tests/adsp_trial_host.c", "-o", exe], check=True)
        sp.run([exe], check=True)
    sources, includes = adsp.sources(work)
    adsp.output_service(work)
    objs = [cc(path) for path in sources]
    smmu = [cc(MMU / ("ArmSmmu4K"+k+".c")) for k in ("", "Context", "Program")]
    smmu_live = [*smmu, cc(MMU / "ArmSmmu4KLive.c")]
    smmu.append(cc(native/"IrisStreams.c", "-I", MMU))
    for name, extra in (("adsp_board_host", []), ("adsp_routes_host", []), ("adsp_swr_host", []),
                        ("adsp_dma_host", smmu), ("slpi_dma_host", smmu), ("gaokun_slpi_transport_host", []),
                        ("cdsp_dma_host", smmu_live), ("gaokun_cdsp_transport_host", [])):
        sp.run(["xcrun", "clang++", "-std=c++17", *flags, "-I", native, "-I", MMU,
                *includes, ROOT/"tests"/(name+".cpp"), *objs, *extra, "-o", work/name], check=True)
        sp.run([work/name], check=True)

if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        hosts(Path(tmp))
