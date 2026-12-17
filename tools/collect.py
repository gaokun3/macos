"""Read only the six D30 Screen files and GK3LOG from a private, read-only mount on p12."""

import argparse
import getpass
import os
import shlex
import shutil
import subprocess as sp
import tarfile
import tempfile
from pathlib import Path

from d30 import HASH, R, capture, check, require
from probe import GUARD, ssh

FILES = [*HASH, "GK3LOG.BIN"]
READ = """set -eu
dev=/dev/nvme0n1p5
test "$(findmnt -no SOURCE /)" = /dev/nvme0n1p12
test "$(lsblk -ndo PARTUUID "$dev")" = 2064b796-031c-422d-bafc-a331e5832d5c
test "$(lsblk -ndo LABEL "$dev")" = MAC27EFI
test "$(lsblk -ndo FSTYPE "$dev")" = vfat
test -z "$(lsblk -ndo MOUNTPOINTS "$dev")"
mount -t vfat -o ro,nosuid,nodev,noexec,umask=0077 "$dev" /mnt
trap 'umount /mnt' EXIT
test "$(findmnt -no SOURCE -M /mnt)" = "$dev"
findmnt -no OPTIONS -M /mnt | tr , '\\n' | grep -qx ro
test "$(stat -c %s /mnt/GK3LOG.BIN)" = 4194304
tar -C /mnt -cf - -- """ + shlex.join(FILES)


def unpack(archive, dest):
    pending = set(FILES)
    with tarfile.open(archive, "r:") as stream:
        for item in stream:
            require(item.name in pending and item.isfile(), "unexpected entry")
            require(0 < item.size <= 256 * 1024**2, "unexpected size")
            pending.remove(item.name)
            file = dest / item.name
            file.parent.mkdir(parents=True, exist_ok=True)
            with stream.extractfile(item) as src, file.open("xb") as dst:
                shutil.copyfileobj(src, dst, 1 << 20)
    require(not pending, "incomplete export")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("ip")
    args = ap.parse_args()
    os.umask(0o077)
    check()
    command = GUARD + shlex.join(
        [
            "sudo",
            "-S",
            "-p",
            "",
            "--",
            "/usr/bin/unshare",
            "-m",
            "--propagation",
            "private",
            "--",
            "/bin/sh",
            "-c",
            READ,
        ]
    )
    local = R / ".local"
    local.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=local) as tmp:
        root = Path(tmp)
        path = root / "transfer.tar"
        with path.open("xb") as archive:
            sp.run(
                [*ssh(args.ip), command],
                input=(getpass.getpass("Ubuntu sudo: ") + "\n").encode(),
                stdout=archive,
                check=True,
                timeout=240,
            )
        unpack(path, root)
        capture(root)


if __name__ == "__main__":
    main()
