# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the daemon path in a developer-supplied Gaokun3 launchd plist."""
import argparse
import plistlib
from pathlib import Path
from xml.parsers.expat import ExpatError

DAEMON = "/usr/sbin/bluetoothd"


def check_job(job):
    if not isinstance(job, dict):
        raise ValueError("expected a launchd job dictionary")
    # launchd gives Program precedence over the first argument.
    if "Program" in job and job["Program"] != DAEMON:
        raise ValueError(f"Program must be {DAEMON}")
    if "ProgramArguments" in job:
        args = job["ProgramArguments"]
        if not isinstance(args, list) or not args or not all(isinstance(a, str) for a in args):
            raise ValueError("expected a nonempty ProgramArguments array of strings")
        if args[0] != DAEMON:
            raise ValueError(f"this profile expects ProgramArguments[0] to be {DAEMON}")
    elif "Program" not in job:
        raise ValueError("missing Program and ProgramArguments")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("plist", type=Path)
    args = parser.parse_args()
    try:
        with args.plist.open("rb") as stream:
            check_job(plistlib.load(stream))
    except (OSError, ValueError, ExpatError, plistlib.InvalidFileException) as error:
        parser.error(str(error))
    print(f"Configured Bluetooth daemon path matches {DAEMON}")


if __name__ == "__main__":
    main()
