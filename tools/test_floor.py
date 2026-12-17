"""Exercise the same patched floor in a disposable copy without changing the source pin or shader identity."""

import os
import tempfile
from pathlib import Path

from stack import Q, R, X, run, toolchain

os.umask(0o077)
toolchain()
with tempfile.TemporaryDirectory(dir=X) as d:
    work = Path(d) / "test"
    run("cp", "-cR", Q, work)
    p = work / "crates/metal2vulkan-runtime/src/tests/floor.rs"
    p.write_text(p.read_text() + (R / "tests/feature_contract.rs").read_text())
    run(
        "cargo",
        "+1.98.0",
        "test",
        "--manifest-path",
        work / "Cargo.toml",
        "--lib",
        "-p",
        "metal2vulkan-runtime",
        "a690_",
        cwd=X,
        env={**os.environ, "CARGO_TARGET_DIR": str(X / "tests-target")},
    )
