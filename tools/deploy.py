#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Deploy, verify, or pull boot logs from the Gaokun3 tablet (p5 ESP).

Usage:
    python3 tools/deploy.py --ip <TABLET_IP> preflight    # check p5 state without writing
    python3 tools/deploy.py --ip <TABLET_IP> update       # deploy built candidate to p5
    python3 tools/deploy.py --ip <TABLET_IP> verify       # verify installed p5 checksums
    python3 tools/deploy.py --ip <TABLET_IP> logs         # pull and decode GK3LOG.BIN
    python3 tools/deploy.py --help                        # show all deploy options
"""

from __future__ import annotations

import os
import subprocess
import sys
from pathlib import Path

_ROOT = Path(__file__).resolve().parents[1]
_LIB = Path(__file__).resolve().parent / "_lib"


def main() -> None:
    env = dict(os.environ)
    pp = env.get("PYTHONPATH", "")
    env["PYTHONPATH"] = f"{_LIB}:{pp}" if pp else str(_LIB)
    raise SystemExit(
        subprocess.call(
            [sys.executable, "-B", str(_LIB / "device_install.py"), *sys.argv[1:]],
            cwd=_ROOT,
            env=env,
        )
    )


if __name__ == "__main__":
    main()
