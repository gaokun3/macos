"""Build the macOS GOP and software AES drivers without the sheng board-specific probes."""

import os
import sys
from pathlib import Path

root = Path(os.environ["UNIXNU_DEVICE"]).resolve().parents[1]
sys.path.insert(0, str(root / "tools/_lib"))
from kernel_board import display

display(Path.cwd())
