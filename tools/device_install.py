"""Maintain one verified native boot entry on the identified p5. No automatic reboot."""

import argparse
import getpass
import hashlib
import json
import os
import re
import shlex
import shutil
import subprocess as sp
import sys
import tempfile
import tomllib
from pathlib import Path

import osk
from collect import READ
from d30 import HASH, KERNEL, MENU, R, digest, require
from device import OUT
from device_package import (
    BACKUP,
    D31,
    GPU_FENCE,
    GPU_STATS,
    GPU_DCVS,
    GPU_CACHE,
    WIFI_PROBE,
    GPU_PREFLIGHT,
    TOUCH_SPI,
    SE6_PROBE,
    MP_AUDIT,
    MP_CB,
    MP_CHECK,
    MP_POOL,
    MP_PROOF,
    MP_S2,
    MP_SWITCHES,
    OSK,
    OSK_FIX,
    OSK_LOCK,
    PMAP_SLICE,
    menu,
    options,
    package,
    requires_mp_probe,
    validate_mp_update,
)
from journal import MARK, records
from native_releases import VARIANTS
from probe import GUARD, ssh

# Fixed filenames, no archive extraction, no change to the EFI variables.
# This program is transmitted directly over the existing pinned SSH channel.
REMOTE = r"""
import hashlib,json,os,shutil,stat,struct,subprocess as sp,sys,tempfile
from pathlib import Path
mode,stage,old,new,menu,extra,log,mark,retired=json.loads(sys.argv[1])
device="/dev/nvme0n1p5"
def check(v,label):
    if not v:
        raise RuntimeError(label)
def read(*a):
    return sp.check_output(a,text=True).strip()
def digest(p):
    with p.open("rb") as f:
        return hashlib.file_digest(f,"sha256").hexdigest()
def layout():
    check(read('findmnt','-no','SOURCE','/')=='/dev/nvme0n1p12','wrong Ubuntu')
    check(read('lsblk','-ndo','PARTUUID',device)=='2064b796-031c-422d-bafc-a331e5832d5c','wrong partition')
    check(read('lsblk','-ndo','LABEL',device)=='MAC27EFI','wrong label')
    check(read('lsblk','-ndo','FSTYPE',device)=='vfat','wrong filesystem')
    check(read('lsblk','-ndo','START',device)=='732555264','p5 moved')
    check(read('blockdev','--getsz',device)=='2097152','p5 resized')
    check(not read('lsblk','-ndo','MOUNTPOINTS',device),'p5 mounted')
    with open(device,'rb',buffering=0) as f:
        get=lambda length,offset:os.pread(f.fileno(),length,offset)
        b=get(512,0)
        check([struct.unpack_from('<I',b,n)[0] for n in (11,17,32,36,40,44,67)]==
             [0x20080200,0,2097152,2048,0,2,0x9865fa98] and b[71:90]==b'MAC27EFI   FAT32   '
             and b[510:512]==b'\x55\xaa' and b[16]==2,'journal BPB')
        root=get(4096,4128*512)
        hits=[]
        for i in range(0,len(root),32):
            if not root[i]: break
            if root[i:i+11]==b'GK3LOG  BIN':
                hits.append((root[i+11],struct.unpack_from('<H',root,i+20)[0]<<16 |
                    struct.unpack_from('<H',root,i+26)[0],struct.unpack_from('<I',root,i+28)[0]))
        check(hits==[(32,172780,4194304)],'journal entry')
        for which in (0,1):
            fat=get(4*173804,512*(32+2048*which))
            check(struct.unpack_from('<I',fat,4)[0]&0xc000000==0xc000000 and
                  struct.unpack_from('<I',fat,8)[0]>=0xffffff8 and
                  struct.unpack_from('<1023I',fat,4*172780)==tuple(range(172781,173804)) and
                  0xffffff8<=struct.unpack_from('<I',fat,4*173803)[0]<=0xfffffff,'journal chain')
        check(get(32,512*(4128+172778*8)).hex()==mark,'journal marker')
def verify_files(root,values):
    for name,value in values.items():
        check(digest(root/name)==value,'digest '+name)
def verify(root,expected):
    verify_files(root,expected)
    check(extra in expected or not (root/extra).exists(),'unexpected addon')
    check(digest(root/'GK3LOG.BIN')==log,'journal changed')
    print('verified',len(expected),'files, journal identical, free',shutil.disk_usage(root).free,flush=True)
def switch(root):
    uploads=[n for n in new if n not in old]+[menu]
    check(all(n==menu or n not in old or old[n]==h for n,h in new.items()),'overlapping payload')
    check(set(old)-set(new)==set(retired),'retirement set')
    temp=menu+'.incoming'
    check(not (root/temp).exists(),'pending menu')
    held=Path(stage)
    owner=int(os.environ.get('SUDO_UID','-1'))
    st=held.lstat()
    check(stat.S_ISDIR(st.st_mode) and st.st_uid==owner and not st.st_mode & 0o077,'stage owner')
    created=[]
    files={}
    saved=(root/menu).read_bytes()
    def put(n,src,h):
        path=root/n
        with path.open('xb') as out:
            created.append(path)
            if isinstance(src,bytes): out.write(src)
            else: shutil.copyfileobj(src,out,1<<20)
            out.flush()
            os.fsync(out.fileno())
        check(digest(path)==h,'write verification '+n)
    try:
        for i,n in enumerate(uploads):
            fd=os.open(held/str(i),os.O_RDONLY|os.O_NONBLOCK|os.O_NOFOLLOW)
            f=files[n]=os.fdopen(fd,'rb')
            st=os.fstat(fd)
            check(stat.S_ISREG(st.st_mode) and st.st_uid==owner and 0<st.st_size<=200*1024**2,'bad transfer')
            check(hashlib.file_digest(f,'sha256').hexdigest()==new[n],'transfer '+n)
            f.seek(0)
        check(shutil.disk_usage(root).free>sum(os.fstat(f.fileno()).st_size for f in files.values())+1048576,'space')
        for n in uploads[:-1]:
            put(n,files[n],new[n])
        put(temp,files[menu],new[menu])
        os.sync()
        check(digest(root/menu)==old[menu],'old menu changed')
        os.replace(root/temp,root/menu)
        os.sync()
        verify(root,new)
    except BaseException:
        if digest(root/menu)!=old[menu]:
            put(temp,saved,old[menu])
            os.replace(root/temp,root/menu)
            os.sync()
        check(digest(root/menu)==old[menu],'rollback')
        for path in created: path.unlink(missing_ok=True)
        os.sync()
        raise
    finally:
        for f in files.values(): f.close()
check(mode in ['preflight','single','verify','update'],'mode')
layout()
with tempfile.TemporaryDirectory(dir='/tmp') as td:
    root=Path(td)
    def visit(action):
        opts=('rw' if action in ('switch','retire') else 'ro')+',nosuid,nodev,noexec,umask=0077'
        sp.run(['mount','-t','vfat','-o',opts,device,td],check=True)
        try:
            check(read('findmnt','-no','SOURCE','-M',td)==device,'mount')
            verify(root,old if action in ('before','switch') else new)
            if action=='switch': switch(root)
            if action=='retire':
                verify_files(root,{n:old[n] for n in retired})
                for n in retired:
                    check(n not in new and n!=menu,'live file')
                    (root/n).unlink()
                os.sync()
            if action=='after':
                check(all(not (root/n).exists() for n in retired),'old payload remains')
        finally:
            sp.run(['umount',td],check=True)
    visit('before')
    if mode in ('single','update'):
        visit('switch')
        visit('readback')
        visit('retire')
        visit('after')
layout()
print('p5 unmounted. No reboot.')
"""


def sudo_password():
    env_pw = os.environ.get("GK3_UBUNTU_PASS")
    if env_pw:
        return (env_pw.rstrip("\r\n") + "\n").encode()
    pw_file = Path(os.environ.get("GK3_UBUNTU_PASS_FILE", str(R / ".local/ubuntu-sudo-pass")))
    if pw_file.is_file():
        st = pw_file.lstat()
        require(not st.st_mode & 0o077, f"{pw_file} must be chmod 600")
        val = pw_file.read_text().strip()
        if val:
            return (val + "\n").encode()
    return (getpass.getpass("Ubuntu sudo: ") + "\n").encode()


def privileged(ip, script, password, *args, output=None):
    cmd = GUARD + shlex.join(
        [
            "sudo",
            "-k",
            "-S",
            "-p",
            "",
            "--",
            "/usr/bin/unshare",
            "-m",
            "--propagation",
            "private",
            "--",
            *script,
            *args,
        ]
    )
    sp.run(ssh(ip) + [cmd], input=password, stdout=output, timeout=240, check=True)


def pull(ip, password):
    out = R / ".local/journal"
    out.mkdir(parents=True, exist_ok=True)
    script = READ.split("tar -C")[0] + "cat /mnt/GK3LOG.BIN"
    with tempfile.TemporaryDirectory(dir=out) as tmp:
        file = Path(tmp) / "journal"
        with file.open("xb") as f:
            privileged(ip, ["/bin/sh", "-c", script], password, output=f)
        boots, _ = records(file.read_bytes())
        require(boots, "empty journal")
        dest = out / (digest(file) + ".bin")
        if dest.exists():
            require(digest(dest) == digest(file), "local journal mismatch")
        else:
            file.rename(dest)
        print("Last boot", max(boots), boots[max(boots)][0][4][:72], flush=True)
        return dest


ALT = D31.replace("kernel-d31", "kernel-d32")
SLOT = OUT / "installed-slot"
COMMON = {p: h for p, h in HASH.items() if p != MENU and not p.startswith(KERNEL)}


def deployment(slot, *, installed, reference=None, flags=""):
    state = OUT / "installed-options.json"
    if installed and state.exists():
        settings = json.loads(state.read_text())
        require(
            settings["sha256"] == (OUT / "installed").read_text().strip(),
            "option marker mismatch",
        )
        flags = settings["flags"]
    require(slot in (D31, ALT), "unknown boot slot")
    if not installed:
        validate_mp_update(options(flags))
    root, m = package(installed=installed, reference=reference)
    keyboard = options(flags).get(OSK)
    for key, marker in ((GPU_PREFLIGHT,b"PF take="), (SE6_PROBE,b"SPI6 end="),
                        (TOUCH_SPI,b"GK3Touch: SPI fallback to I2C")):
        if key in options(flags):
            image = (root / D31).read_bytes()
            require(key.encode()+b"\0" in image and marker in image, "selected image lacks " + key)
    folder = OUT / m[D31]
    if WIFI_PROBE in options(flags):
        image = (root / D31).read_bytes()
        require(
            WIFI_PROBE.encode() + b"\0" in image and b"WIFI1 end=" in image
            and b"WIFI1 bhi=" in image,
            "selected image lacks Wi-Fi W1",
        )
    if GPU_CACHE in options(flags):
        image = (root / D31).read_bytes()
        require(
            GPU_CACHE.encode() + b"\0" in image and b"A2B req=" in image
            and b"A2B acqKiB=" in image,
            "selected image lacks A2b cache controls",
        )
    if GPU_DCVS in options(flags):
        image = (root / D31).read_bytes()
        require(
            GPU_DCVS.encode() + b"\0" in image and b"DCVS state=" in image
            and b"DCVS retire=" in image,
            "selected image lacks DCVS and shutdown retirement",
        )
    if GPU_STATS in options(flags):
        image = (root / D31).read_bytes()
        require(
            GPU_STATS.encode() + b"\0" in image and b"A1 xo=" in image,
            "selected image predates A1 GPU telemetry",
        )
    if GPU_FENCE in options(flags):
        image = (root / D31).read_bytes()
        require(
            GPU_FENCE.encode() + b"\0" in image and b"A2 hit=" in image,
            "selected image predates A2a fence rechecks",
        )
    if OSK_LOCK in options(flags):
        image = (root / D31).read_bytes()
        require(
            OSK_LOCK.encode() + b"\0" in image
            and bytes.fromhex(osk.UUID_EXE) in image
            and b"gaokun-osk-lock=\0" in (folder / osk.EXE).read_bytes(),
            "image lacks lock handling or the #7829 exact replacement check",
        )
    if OSK_FIX in options(flags):
        require(
            OSK_FIX.encode() + b"\0" in (root / D31).read_bytes(),
            "image lacks the #7713 OSK repair",
        )
    if keyboard in ("1", "2"):
        require(
            (folder / osk.TRUST).is_file() and osk.MARKER in (root / D31).read_bytes(),
            "selected image lacks native OSK",
        )
    if requires_mp_probe(options(flags)):
        image = (root / D31).read_bytes()
        require(
            b"cover isolated=1 stage=4 host=0" in image
            and all(x.encode() + b"\0" in image for x in MP_SWITCHES),
            "selected image predates isolated MP and WC allocation",
        )
        if MP_CHECK in options(flags):
            require(
                MP_CHECK.encode() + b"\0" in image
                and all(
                    marker in image
                    for marker in (b"MPAUDIT active=", b"MPTEST db=", b"MPGATE host=")
                ),
                "selected image lacks the MP route and No-Op guard",
            )
        if MP_CB in options(flags):
            require(
                MP_CB.encode() + b"\0" in image
                and all(
                    marker in image
                    for marker in (b"MPCBA cb=", b"MPCBPOST cb=", b"MPCBLIVE enabled=")
                ),
                "selected image lacks the MP context guard",
            )
        if MP_S2 in options(flags):
            require(
                MP_S2.encode() + b"\0" in image
                and all(
                    m in image
                    for m in (
                        b"MPS2LINK index=",
                        b"MPS2ATTR valid=",
                        b"MPS2 valid=",
                        b"MPS2POST stable=",
                        b"MPS2LIVE enabled=",
                    )
                ),
                "selected image lacks nested MP qualification",
            )
        if MP_AUDIT in options(flags):
            require(
                MP_AUDIT.encode() + b"\0" in image
                and all(
                    m in image
                    for m in (
                        b"MPDOMAIN begin=",
                        b"MPSTREAM active=",
                        b"MPREF cb6links=",
                        b"MPBANK cb=",
                        b"MPPT rc=",
                        b"MPPLAN refs=",
                    )
                ),
                "selected image lacks isolated MP domain audit",
            )
        if MP_PROOF in options(flags):
            require(
                MP_PROOF.encode() + b"\0" in image
                and all(
                    m in image
                    for m in (
                        b"MPONE isolated=1 host=0 pages=1 limit=1",
                        b"MPFMT bits=",
                        b"MPPAGE rc=",
                        b"gfsr=%x intact=%u",
                    )
                ),
                "selected image lacks isolated one-page MP verification",
            )
        if MP_POOL in options(flags):
            require(
                MP_POOL.encode() + b"\0" in image
                and all(
                    m in image
                    for m in (
                        b"MPPEER matches=",
                        b"MPPOOL s1=",
                        b"MPBAND phase=",
                        b"MPRESULT checked=",
                    )
                ),
                "selected image lacks bounded MP pool inspection",
            )
    if PMAP_SLICE in options(flags):
        image = (root / D31).read_bytes()
        require(
            PMAP_SLICE.encode() + b"\0" in image and b"PMAP batches=" in image,
            "selected image predates the pmap slice switch",
        )
    prior = tomllib.loads((root / MENU).read_text())["entry"][-1]
    release = prior["title"].split(" - ")[1].split()[0]
    body = menu(release, single=True, flags=flags).replace(
        D31.split("/")[-1].encode(), slot.split("/")[-1].encode()
    )
    cfg = tomllib.loads(body.decode())
    args = dict(a.partition("=")[::2] for a in prior["args"].split())
    args.update(options(flags))
    actual = cfg["entry"][0]["args"].split()
    require(
        len(cfg["entry"]) == 1
        and len(actual) == len(args)
        and dict(a.partition("=")[::2] for a in actual) == args
        and "EFI/UniXNU/" + cfg["entry"][0]["path"] == slot
        and cfg["boot"]["default"] == prior["id"],
        "bad boot target",
    )
    sources = {p.replace(D31, slot): root / p for p in m if p != MENU}
    if keyboard == "1":
        sources[slot + ".trustcache"] = folder / osk.TRUST
        m = dict(m)
        m[D31 + ".trustcache"] = digest(folder / osk.TRUST)
    backup = (
        R
        / ".local/backups"
        / (
            "Native-"
            + m[D31][:16]
            + "-"
            + slot.split("/")[-1]
            + ("-osk" if keyboard == "1" else "")
        )
    )
    backup.mkdir(parents=True, exist_ok=True)
    for name, path in sources.items():
        dst = backup / name
        dst.parent.mkdir(parents=True, exist_ok=True)
        if not dst.exists():
            shutil.copyfile(path, dst)
        require(digest(dst) == m[name.replace(slot, D31)], "native backup mismatch")
    original_menu = menu(release, single=True).replace(
        D31.split("/")[-1].encode(), slot.split("/")[-1].encode()
    )
    menu_path = backup / MENU
    if body != original_menu:
        menu_path = backup / ("unixnu-" + hashlib.sha256(body).hexdigest() + ".toml")
    if not menu_path.exists():
        with menu_path.open("xb") as output:
            output.write(body)
    require(menu_path.read_bytes() == body, "menu backup mismatch")
    sources[MENU] = menu_path
    hashes = {**COMMON, **{n: digest(path) for n, path in sources.items()}}
    return hashes, sources


def main():
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ip")
    restore = parser.add_mutually_exclusive_group()
    restore.add_argument(
        "--restore-d334",
        action="store_true",
        help="Restore the exact D33.4 kernel from boot 3265",
    )
    restore.add_argument(
        "--restore-desktop",
        action="store_true",
        help="Install the verified D31.1 desktop in the single slot",
    )
    parser.add_argument(
        "mode",
        choices=("preflight", "single", "verify", "logs", "update"),
        default="preflight",
        nargs="?",
    )
    restore.add_argument(
        "--restore-d34",
        action="store_true",
        help="Restore the verified D34 hardware desktop from boot 3378",
    )
    restore.add_argument(
        "--restore-d341",
        action="store_true",
        help="Restore the D34.1 package from boot 3512",
    )
    restore.add_argument(
        "--restore-d342",
        action="store_true",
        help="Restore the ASID-corrected D34.2 used on boot 3853",
    )
    restore.add_argument(
        "--restore-d343",
        action="store_true",
        help="Restore the D34.3 package from boot 4378, without the USB survey",
    )
    restore.add_argument(
        "--restore-d361",
        action="store_true",
        help="Restore the exact D36.1 kernel used on boots 4477 and 4571",
    )
    restore.add_argument(
        "--variant",
        choices=tuple(VARIANTS),
        help="Select one already-built local kernel profile for update",
    )
    restore.add_argument(
        "--restore-d363",
        action="store_true",
        help="Restore the original #4679 kernel and menu",
    )
    restore.add_argument(
        "--restore-d37",
        action="store_true",
        help="Restore D37 with #5331 digitizer, EC and buttons, without CA triple buffering",
    )
    restore.add_argument(
        "--boot-args",
        default="",
        help="Complete set of runtime board options for the mainline kernel",
    )
    args = parser.parse_args()
    options(args.boot_args)
    ip = args.ip
    require(
        not (
            args.variant
            or args.restore_desktop
            or args.restore_d334
            or args.restore_d34
            or args.restore_d341
            or args.restore_d342
            or args.restore_d343
            or args.restore_d361
            or args.restore_d363
            or args.restore_d37
            or args.boot_args
        )
        or args.mode == "update",
        "restoration requires update mode",
    )
    sp.run(
        ssh(ip) + [GUARD + 'test -z "$(lsblk -ndo MOUNTPOINTS /dev/nvme0n1p5)"'],
        check=True,
        timeout=18,
    )
    if args.mode == "logs":
        password = sudo_password()
        journal = pull(ip, password)
        boundary = OUT / "journal-before"
        # Only new boots after this deployment can use the installed symbol
        # table. A locally rebuilt candidate may have the same release name.
        installed = OUT / "installed"
        symbols = (
            ["--kernel-sha256", installed.read_text().strip()]
            if boundary.is_file() and installed.is_file()
            else []
        )
        raise SystemExit(
            sp.call(
                [
                    sys.executable,
                    "-B",
                    str(R / "tools/journal.py"),
                    str(journal),
                    "--d31",
                    "--after",
                    boundary.read_text().strip() if boundary.is_file() else "2280",
                    *symbols,
                ]
            )
        )
    slot = SLOT.read_text().strip() if SLOT.exists() else D31
    current, files = deployment(slot, installed=True)
    if not SLOT.exists():
        _, m = package(installed=True)
        old = {**HASH, **m, BACKUP: HASH[MENU]}
        require(args.mode != "update", "convert menu first")
    else:
        old = current
        require(args.mode != "single", "already a single entry")
    new = old
    if args.mode == "single":
        new = current
        require(
            set(old) - set(new) == {p for p in HASH if p.startswith(KERNEL)} | {BACKUP},
            "unexpected D30 files",
        )
    if args.mode == "update":
        slot = ALT if slot == D31 else D31
        ref = None
        if args.variant:
            marker = (
                "candidate" if args.variant == "stable" else "candidate-" + args.variant
            )
            ref = (OUT / marker).read_text().strip()
        if args.restore_d37:
            baseline = json.loads((R / "evidence/d37.json").read_text())
            ref = baseline["kernel"]["sha256"]
            observed = next(b for b in baseline["physical"] if b["boot"] == 5331)
            args.boot_args = " ".join(observed["selected_options"])
            require(
                options(args.boot_args)
                == {"gaokun-digitizer": "1", "gaokun-ec": "1", "gaokun-buttons": "1"},
                "D37 baseline switches changed",
            )
        if args.restore_d363:
            ref = json.loads((R / "evidence/d36.3.json").read_text())[
                "installed_readback"
            ][D31]
        if args.restore_d361:
            ref = json.loads((R / "evidence/d36.1.json").read_text())[
                "installed_readback"
            ][ALT]
        if args.restore_d343:
            ref = json.loads((R / "evidence/d34.3.json").read_text())[
                "installed_readback"
            ][ALT]
        if args.restore_d342:
            ref = json.loads((R / "evidence/d34.2.json").read_text())[
                "installed_readback"
            ][D31]
        if args.restore_d341:
            ref = json.loads((R / "evidence/d34.1.json").read_text())[
                "installed_readback"
            ][ALT]
        if args.restore_d34:
            ref = json.loads((R / "evidence/d34.json").read_text())[
                "installed_readback"
            ][D31]
        if args.restore_d334:
            ref = json.loads((R / "evidence/d33.4.json").read_text())[
                "installed_kernel_sha256"
            ]
        if args.restore_desktop:
            ref = json.loads((R / "evidence/d31.1.json").read_text())["current"][
                "installed_readback"
            ][D31]
        ref = ref or (OUT / "candidate").read_text().strip()
        # Reusing this exact payload only requires an atomic menu switch.
        if ref == (OUT / "installed").read_text().strip() and (
            old[SLOT.read_text().strip() + ".trustcache"]
            == digest(
                OUT
                / ref
                / (
                    osk.TRUST
                    if options(args.boot_args).get(OSK) == "1"
                    else "Desktop.trustcache"
                )
            )
            if (OUT / ref / osk.TRUST).is_file()
            else True
        ):
            slot = SLOT.read_text().strip()
        new, files = deployment(
            slot, installed=False, reference=ref, flags=args.boot_args
        )
        if args.restore_d37 and slot == ALT:
            require(new[MENU] == observed["menu_sha256"], "D37 rollback menu mismatch")
        if args.variant:
            title = tomllib.loads(files[MENU].read_text())["entry"][0]["title"]
            require(
                " - " + VARIANTS[args.variant] + " " in title, "variant pointer changed"
            )
        require(new != old, "already installed")
    retired = sorted(set(old) - set(new))
    uploads = (
        [p for p in new if p not in old] + [MENU]
        if args.mode in ("single", "update")
        else []
    )
    password = sudo_password()
    journal = pull(ip, password)
    stage = ""
    try:
        if uploads:
            cmd = (
                GUARD
                + 'test "$(findmnt -T /tmp -no FSTYPE)" = tmpfs\numask 077\nmktemp -d /tmp/gaokun.XXXXXXXXXXXX'
            )
            name = sp.check_output(ssh(ip) + [cmd], timeout=20, text=True).strip()
            require(re.fullmatch("/tmp/gaokun[.][A-Za-z0-9]{12}", name), "staging path")
            stage = name
            for i, n in enumerate(uploads):
                with files[n].open("rb") as f:
                    sp.run(
                        ssh(ip) + [GUARD + f"umask 077; set -C; cat > {stage}/{i}"],
                        stdin=f,
                        timeout=240,
                        check=True,
                    )
        settings = json.dumps(
            [
                args.mode,
                stage,
                old,
                new,
                MENU,
                slot + ".gpuaddon",
                digest(journal),
                MARK.hex(),
                retired,
            ]
        )
        privileged(ip, ["/usr/bin/python3", "-I", "-c", REMOTE], password, settings)
        if uploads:
            for dest, value in [(OUT / "installed", new[slot]), (SLOT, slot)]:
                tmp = dest.with_suffix(".new")
                tmp.write_text(value + "\n")
                tmp.replace(dest)
            if args.mode == "update":
                state = OUT / "installed-options.json"
                tmp = state.with_suffix(".new")
                tmp.write_text(
                    json.dumps({"sha256": new[slot], "flags": args.boot_args}) + "\n"
                )
                tmp.replace(state)
                (OUT / "journal-before").write_text(
                    str(max(records(journal.read_bytes())[0])) + "\n"
                )
    finally:
        if stage:
            names = [f"{stage}/{i}" for i in range(len(uploads))]
            sp.run(
                ssh(ip)
                + [GUARD + shlex.join(["rm", "-f", "--", *names]) + "\nrmdir " + stage],
                timeout=30,
                check=True,
            )


if __name__ == "__main__":
    main()
