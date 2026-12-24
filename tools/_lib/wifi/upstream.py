# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Pinned upstream export helpers for the Wi-Fi build modules."""

from __future__ import annotations

import subprocess as sp
from pathlib import Path

from paths import ROOT, upstream_repo

GTS = upstream_repo("UniXNU-gts8wifi")
GTS_REV = "61fc5800ab343ad02a863445f16d7fd04456113b"
ONEPLUS = upstream_repo("onepluspad-2pro-macos")
ONEPLUS_REV = "190aa67ffd3069f0e4b33e0123f2e9b8c246e615"


def export(repo: Path, rev: str, dest: Path, *paths: str) -> None:
    """Export pinned paths from an upstream repository into dest without mutating checkout state."""
    dest.mkdir(parents=True, exist_ok=True)
    data = sp.check_output(["git", "--no-replace-objects", "-C", str(repo), "archive", rev, *paths])
    sp.run(["tar", "-xf", "-", "-C", str(dest)], input=data, check=True)
