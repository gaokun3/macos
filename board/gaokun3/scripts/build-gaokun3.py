"""Stage the verified A690 startup libraries in the current UniXNU build tree."""

import os
import sys
from pathlib import Path

root = Path(os.environ["UNIXNU_DEVICE"]).resolve().parents[1]
sys.path.insert(0, str(root / "tools/_lib"))
from kernel_board import entry

entry(Path.cwd())
