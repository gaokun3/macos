# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile SC8280XP CDSP0 (remoteproc_nsp0) attach-only kernel driver & late IOService."""
from __future__ import annotations

from pathlib import Path
from stack import read, run

LLVM = Path("/opt/homebrew/opt/llvm/bin")


def objects(tree: Path, out: Path, cc, includes: list[str], adsp_incs: list[str], source: Path) -> list[Path]:
    """Build GaokunCdsp.o (transport/FastRPC) and GaokunCdspService.late.o (IOService/UserClient)."""
    cdsp_obj = out / "GaokunCdsp.o"
    cc(tree, source / "GaokunCdsp.cpp", cdsp_obj, [*includes, *adsp_incs])

    svc_raw = out / "GaokunCdspService.o"
    cc(tree, source / "GaokunCdspService.cpp", svc_raw, includes)
    svc_late = out / "GaokunCdspService.late.o"
    run(
        LLVM / "llvm-objcopy",
        "--remove-section=__DATA,__mod_init_func",
        "--globalize-symbol=__GLOBAL__sub_I_GaokunCdspService.cpp",
        svc_raw,
        svc_late,
    )
    return [cdsp_obj, svc_late]


def verify_symbols(syms: str) -> None:
    """Confirm CDSP attach-only transport, sysctls, and IOService classes linked cleanly."""
    from d30 import require

    for name in (
        "_gaokun_cdsp_start",
        "_gaokun_cdsp_info_read",
        "_gaokun_cdsp_probe_now",
        "_gaokun_cdsp_service_publish",
        "GaokunCdsp",
        "GaokunCdspUserClient",
    ):
        require(name in syms, "missing CDSP linkage " + name)
