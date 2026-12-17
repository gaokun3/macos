#!/bin/bash
# Local, isolated Data template only. Never contact the tablet.
set -euo pipefail
umask 077
project="$(cd "$(dirname "$0")/.." && pwd)"
cd "$project"
u="$project/.build/src/UniXNU"
base="$project/.build/gaokun3"
dest="$base/storage/data"
os="$base/ipsw/26C5035r/141-22233-021.dmg"
mkdir -p "$dest"
[[ "$(git -C "$u" rev-parse HEAD)" = 46e733132a52b16fb92f12802cfbe244814e6f2b ]]
[[ "$(git -C "$u/drivers/DarwinBoot" rev-parse HEAD)" = "$(git -C "$u" rev-parse HEAD:drivers/DarwinBoot)" ]]
[[ -z "$(git -C "$u" status --porcelain -- scripts)" ]]
[[ -z "$(git -C "$u/drivers/DarwinBoot" status --porcelain -- Test)" ]]
[[ ! -e "$dest/Data.dbr" && ! -L "$dest/Data.dbr" ]] || { echo "Data.dbr already exists. Stopped."; exit 1; }
printf 'Gaokun3 • Local VM only\nVerifying the original System image...\n'
/opt/homebrew/bin/python3 -B -I -c 'import hashlib,sys
with open(sys.argv[1],"rb") as f:
 if hashlib.file_digest(f,"sha256").hexdigest()!="40d8282eb8650da9b4d7437a981764c48d47ee4bdc5b8b362248f25ecbce0e70":sys.exit("Wrong System image")' "$os"
echo "Create a 3 GiB local Data image from the read-only template. No tablet access."
/usr/bin/sudo /opt/homebrew/bin/python3 -B -E -s "$u/scripts/make-macos-data-seed.py" "$os" "$dest/Data.dbr" --gib 3 --volume-uuid 6AA92349-6415-46AE-9328-4F1217FF1F60
echo "Local Data image created."
