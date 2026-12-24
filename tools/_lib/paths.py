# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Shared workspace paths and source pins for macos-gaokun3.

Unifies all upstream checkouts under `.build/upstream/` (override via
GK3_UPSTREAM_DIR), hardware firmware blobs under `firmware/` (override via
GK3_FIRMWARE_DIR), and pinned commits in `pins/sources.lock.toml`.
"""

from __future__ import annotations

from functools import lru_cache
import os
from pathlib import Path
import tomllib

ROOT = Path(__file__).resolve().parents[2]
BUILD = ROOT / ".build"
SOURCES_LOCK = ROOT / "pins/sources.lock.toml"


@lru_cache(maxsize=1)
def kernel_src_pins() -> dict[str, str]:
    """Return pinned kernel/driver source commits from pins/sources.lock.toml."""
    data = tomllib.loads(SOURCES_LOCK.read_text(encoding="utf-8"))
    return {name: entry["commit"] for name, entry in data["kernel_src"].items()}


def upstream_root() -> Path:
    env = os.environ.get("GK3_UPSTREAM_DIR")
    if env:
        return Path(env).expanduser().resolve()
    primary = BUILD / "upstream"
    legacy = ROOT / ".local/refs"
    if primary.exists() or not legacy.exists():
        return primary
    return legacy


def upstream_repo(name: str) -> Path:
    base = upstream_root()
    cand = base / name
    if cand.exists():
        return cand
    legacy = ROOT / ".local/refs" / name
    if legacy.exists():
        return legacy
    return cand


def firmware_root() -> Path:
    env = os.environ.get("GK3_FIRMWARE_DIR")
    if env:
        return Path(env).expanduser().resolve()
    primary = ROOT / "firmware"
    legacy = ROOT / ".local/firmware"
    if primary.exists() or not legacy.exists():
        return primary
    return legacy


def firmware_file(rel: str) -> Path:
    return firmware_root() / rel


def runtime_dir(name: str) -> Path:
    p = BUILD / name
    p.mkdir(parents=True, exist_ok=True)
    return p


def optional_d30_backup() -> Path | None:
    for parent in (BUILD / "backups", ROOT / ".local/backups"):
        if parent.is_dir():
            matches = sorted(parent.glob("D30-Screen-*"))
            if matches:
                return matches[-1]
    return None
